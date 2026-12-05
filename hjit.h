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
}
HJIT_LAYOUT;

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
/* Returns NULL on failure.                                          */
HJIT_BLOCK hjit_compile( HJIT_CTX* ctx, int n,
                         unsigned char* const ips[],
                         const uint16_t       raw[],
                         const HJIT_HANDLER   handlers[],
                         const unsigned char  ilc[] );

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
