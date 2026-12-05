/* HJIT.H      (C) Copyright the Hercules contributors                */
/*              Experimental block JIT for the instruction loop       */
/*                                                                    */
/*   Released under "The Q Public License Version 1"                  */
/*   (http://www.hercules-390.org/herclic.html) as modifications to   */
/*   Hercules.                                                        */

/*-------------------------------------------------------------------*/
/* Stage 1 "call-threaded" JIT.                                      */
/*                                                                   */
/* A block is a run of consecutive instructions in ONE mainstor page */
/* starting at a hot branch target. The generated code calls the     */
/* SAME instruction handlers the interpreter uses, in order, and     */
/* after each one checks exactly what the interpreter's unrolled     */
/* loop checks (regs->ip still where we expect, regs->ip < aie) plus */
/* the TXF nesting depth. Before each call it re-checks the two      */
/* opcode bytes (the only bytes the handler choice depends on), so   */
/* self-modifying code simply exits the block.                       */
/*                                                                   */
/* This header is deliberately free of Hercules types so that the    */
/* C++ backend (hjit.cpp, asmjit) never includes Hercules headers.   */
/*-------------------------------------------------------------------*/

#ifndef _HJIT_H_
#define _HJIT_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HJIT_TABLE_BITS        14
#define HJIT_TABLE_SIZE        (1u << HJIT_TABLE_BITS)
#define HJIT_HOT_THRESHOLD     32     /* visits before compiling      */
#define HJIT_MAX_BLOCK_INSTS   32     /* instructions per block       */
#define HJIT_NO_OFFSET         ((size_t) -1)

/* Same shape as Hercules' INSTR_FUNC on x86-64 SysV */
typedef void (*HJIT_HANDLER)( unsigned char* inst, void* regs );

/* Returns the number of instructions it fully executed (0 = the     */
/* first instruction's opcode no longer matches: block is stale).    */
typedef int  (*HJIT_BLOCK)( void* regs );

typedef struct HJIT_LAYOUT
{
    size_t  off_ip;         /* offsetof( REGS, ip  )                 */
    size_t  off_aie;        /* offsetof( REGS, aie )                 */
    size_t  off_txf_tnd;    /* offsetof( REGS, txf_tnd ) (BYTE) or   */
                            /* HJIT_NO_OFFSET                        */

    /* Stage 3 (inlined loads/stores). Only used if inline_ok != 0.  */
    /* All offsets are from the start of REGS.                       */
    int     inline_ok;
    size_t  off_gr;         /* gr[0] (8-byte DW, .D = GR_G)          */
    size_t  off_gr_l;       /* GR_L(0): low fullword of gr[0]        */
    size_t  off_permode;    /* byte holding the 'permode' bit ...    */
    uint8_t permode_mask;   /* ... and its mask                      */
    size_t  off_amask;      /* psw.amask.D (U64)                     */
    size_t  off_pkey;       /* psw.pkey (BYTE)                       */
    size_t  off_ilc;        /* psw.ilc  (BYTE)                       */
    size_t  off_aea_ar;     /* aea_ar_struct[0] (int, index 5+arn)   */
    size_t  off_aea_common; /* aea_common_struct[0] (BYTE, idx 1+crn)*/
    size_t  off_cr;         /* cr_struct[0] (DW, index 1+crn, .D)    */
    size_t  off_tlbid;      /* tlbID (unsigned int)                  */
    size_t  off_tlb_asd;    /* tlb.asd[0]     (DW, .D)               */
    size_t  off_tlb_vaddr;  /* tlb.vaddr[0]   (DW, .D)               */
    size_t  off_tlb_main;   /* tlb.main[0]    (BYTE*)                */
    size_t  off_tlb_skey;   /* tlb.skey[0]    (BYTE)                 */
    size_t  off_tlb_common; /* tlb.common[0]  (BYTE)                 */
    size_t  off_tlb_acc;    /* tlb.acc[0]     (BYTE)                 */
    size_t  off_tlb_fetchok;/* tlb.fetchok[0] (BYTE)                 */
}
HJIT_LAYOUT;

/* z/Architecture TLB constants the inlined code relies on. cpu.c    */
/* checks them against the real macros at compile time.             */
#define HJIT_Z_TLB_SHIFT       12                      /* TLB_PAGESHIFT  */
#define HJIT_Z_TLB_MASK        0x3FF                   /* TLB_MASK       */
#define HJIT_Z_TLBID_PAGEMASK  0xFFFFFFFFFFC00000ULL   /* TLBID_PAGEMASK */
#define HJIT_Z_PAGE_BYTEMASK   0xFFF                   /* PAGEFRAME_BYTEMASK */
#define HJIT_ACC_WRITE         0x02                    /* ACC_WRITE      */
#define HJIT_ACC_READ          0x04                    /* ACC_READ       */

/* Instructions the backend can generate inline (z/Arch mode only).  */
/* Anything unusual (PER on, page crossing, TLB miss, AEA not set    */
/* up) falls back to calling the normal handler, so the slow path is */
/* always exactly the interpreter.                                   */
enum
{
    HJIT_OP_CALL = 0,       /* just call the handler                 */
    HJIT_OP_L,              /* 58    L    r1,d2(x2,b2)   4 bytes     */
    HJIT_OP_ST,             /* 50    ST   r1,d2(x2,b2)   4 bytes     */
    HJIT_OP_LG,             /* E3.04 LG   r1,d2(x2,b2)   8 bytes     */
    HJIT_OP_STG             /* E3.24 STG  r1,d2(x2,b2)   8 bytes     */
};

typedef struct HJIT_INLINE
{
    uint8_t   op;           /* HJIT_OP_xxx                           */
    uint8_t   r1, x2, b2;
    int32_t   disp;         /* sign-extended displacement            */
    uint8_t   bytes[6];     /* the whole instruction as in memory    */
}
HJIT_INLINE;

typedef struct HJIT_ENTRY
{
    const unsigned char*  ip;     /* mainstor address of block start */
    HJIT_BLOCK            fn;     /* compiled code or NULL           */
    uint32_t              hits;   /* visits while not compiled       */
    uint32_t              ninst;  /* instructions in block           */
}
HJIT_ENTRY;

typedef struct HJIT_STATS
{
    uint64_t  compiled;       /* blocks compiled                     */
    uint64_t  compiled_insts; /* instructions in compiled blocks     */
    uint64_t  failed;         /* compile failures                    */
    uint64_t  stale;          /* blocks dropped: opcode changed      */
    uint64_t  evicted;        /* blocks dropped: slot reused         */
    uint64_t  flushes;        /* full flushes                        */
    uint64_t  block_runs;     /* block executions                    */
    uint64_t  block_insts;    /* instructions executed in blocks     */
    uint64_t  interp_insts;   /* instructions interpreted by hjit_run*/
    uint64_t  inlined;        /* instructions compiled inline        */
    uint64_t  inline_slow;    /* inline code fell back to handler    */
}
HJIT_STATS;

typedef struct HJIT_CTX
{
    const void*  oct;         /* opcode table blocks were built for  */
    void*        priv;        /* backend state (asmjit runtime)      */
    HJIT_STATS   stats;
    HJIT_ENTRY   table[ HJIT_TABLE_SIZE ];
}
HJIT_CTX;

HJIT_CTX*  hjit_create ( const HJIT_LAYOUT* layout );
void       hjit_destroy( HJIT_CTX* ctx );
void       hjit_flush  ( HJIT_CTX* ctx );              /* drop all   */
void       hjit_drop   ( HJIT_CTX* ctx, HJIT_ENTRY* e );/* drop one  */

/* Compile 'n' instructions. ips[i] = mainstor address, raw[i] = the */
/* first two instruction bytes exactly as they sit in memory,        */
/* handlers[i] = handler, ilc[i] = instruction length.               */
/* inl may be NULL; else inl[i].op != HJIT_OP_CALL asks for inline   */
/* code (then ALL instruction bytes are re-checked before it runs).  */
/* Returns NULL on failure.                                          */
HJIT_BLOCK hjit_compile( HJIT_CTX* ctx, int n,
                         unsigned char* const ips[],
                         const uint16_t       raw[],
                         const HJIT_HANDLER   handlers[],
                         const unsigned char  ilc[],
                         const HJIT_INLINE    inl[] );

static inline HJIT_ENTRY* hjit_slot( HJIT_CTX* ctx, const unsigned char* ip )
{
    uintptr_t a = (uintptr_t) ip;
    return &ctx->table[ ((a >> 1) ^ (a >> (1 + HJIT_TABLE_BITS)))
                        & (HJIT_TABLE_SIZE - 1) ];
}

#ifdef __cplusplus
}
#endif

#endif /* _HJIT_H_ */
