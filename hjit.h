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

#define HJIT_TABLE_BITS        20     /* 1M slots, 32 MB per CPU      */
#define HJIT_TABLE_SIZE        (1u << HJIT_TABLE_BITS)
#define HJIT_HOT_THRESHOLD     1000   /* default visits before compile*/
                                      /* (env HERCULES_JIT_HOT)       */
#define HJIT_HEAT_BITS         16     /* visit counters: 64K x U16,   */
#define HJIT_HEAT_SIZE         (1u << HJIT_HEAT_BITS) /* 128 KB: cache*/
#define HJIT_HEAT_HOT          0xFFFF /* counter value: bucket is hot */
#define HJIT_HEAT_DECAY_BITS   24     /* halve counters after 2^this  */
                                      /* instructions (default; env   */
                                      /* HERCULES_JIT_DECAY = bits)   */
#define HJIT_SLOT_THRESHOLD    16     /* 2nd count in the block table */
                                      /* once the heat bucket is hot  */
#define HJIT_CREDIT_INIT       8      /* a compiled block survives    */
#define HJIT_CREDIT_MAX        64     /* this many colliding visits;  */
                                      /* each run of it earns one back*/
#define HJIT_MAX_BLOCK_INSTS   32     /* instructions per block       */
#define HJIT_NO_OFFSET         ((size_t) -1)

/* Same shape as Hercules' INSTR_FUNC on x86-64 SysV */
typedef void (*HJIT_HANDLER)( unsigned char* inst, void* regs );

/* Compiled code of a block. Not a C function: run it with          */
/* hjit_enter, which returns the number of instructions executed     */
/* (0 = the first instruction no longer matches: block is stale, or  */
/* PER/EX active). Loops and chained blocks go on in machine code,   */
/* but stop once 'budget' (>= 1) or more instructions have run, so   */
/* interrupts are checked on time.                                   */
typedef const struct HJIT_CODE* HJIT_BLOCK;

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
    size_t  off_gr_h;       /* GR_H(0): high fullword of gr[0]       */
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

    /* Stage 4 (inlined register ops and relative branches)          */
    size_t  off_cc;         /* psw.cc (BYTE)                         */
    size_t  off_amode64;    /* byte holding psw 'amode64' bit ...    */
    uint8_t amode64_mask;   /* ... and its mask                      */
    size_t  off_execflag;   /* byte holding the 'execflag' bit ...   */
    uint8_t execflag_mask;  /* ... and its mask                      */
    size_t  off_aip;        /* aip (BYTE*)                           */
    size_t  off_aiv;        /* aiv.D (U64)                           */
    size_t  off_bear;       /* bear (U64)                            */
    size_t  off_progmask;   /* psw.progmask (BYTE)                   */
    uint8_t fo_mask;        /* BIT( PSW_FOBIT ): fixed-pt overflow   */
    size_t  off_psw_ia;     /* psw.ia.D (U64)                        */
    size_t  off_brktrace;   /* byte holding 'breakortrace' ...       */
    uint8_t brktrace_mask;  /* ... and its mask                      */

    /* Stage 8 (BRAS/BRASL/BASR link, BASR branch trace)             */
    size_t  off_amode;      /* byte holding psw 'amode' bit ...      */
    uint8_t amode_mask;     /* ... and its mask                      */
    size_t  off_cr12;       /* CR_G(12) (U64)                        */
    uint64_t cr12_brtrace;  /* CR12_BRTRACE                          */

    /* Stage 10 (MVC / XC: the storage key's reference/change bits)  */
    size_t  off_tlb_storkey;/* tlb.storkey[0] (BYTE*)                */
    int     skey_pair;      /* 1: two key bytes per 4K page (even,   */
                            /* odd; IS_DOUBLE_KEYED_4K_BYTE_BLOCK)   */

    /* Stage 12 (access registers: CPYA SAR LAM STAM, SET_AEA_AR)    */
    size_t  off_ar;         /* ar[0] (U32)                           */
    size_t  off_asc;        /* psw.asc (BYTE)                        */
    uint8_t asc_armode;     /* PSW_ACCESS_REGISTER_MODE              */

    /* ALET cache (feature.h AEA_AR_ALB)                             */
    size_t  off_alb_alet;   /* alb_alet[0] (U32)                     */
    size_t  off_alb_cr2;    /* alb_cr2[0]  (U64)                     */
    size_t  off_alb_cr5;    /* alb_cr5[0]  (U64)                     */
    size_t  off_alb_cr8;    /* alb_cr8[0]  (U64)                     */
    int     cr_alb_offset;  /* CR_ALB_OFFSET                         */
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
#define HJIT_ACC_CHECK         0x01                    /* ACC_CHECK      */
#define HJIT_Z_PSA_SIZE        8192                    /* z/Arch PSA_SIZE */
#define HJIT_SKEY_RC           0x06    /* STORKEY_REF | STORKEY_CHANGE   */
#define HJIT_SKEY_CHANGE       0x02    /* STORKEY_CHANGE                 */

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
    HJIT_OP_STG,            /* E3.24 STG  r1,d2(x2,b2)   8 bytes     */

    /* Stage 4: register ops (fall back on overflow or PER)          */
    HJIT_OP_LR,             /* 18    LR   r1,r2                      */
    HJIT_OP_LTR,            /* 12    LTR  r1,r2                      */
    HJIT_OP_CR,             /* 19    CR   r1,r2                      */
    HJIT_OP_CLR,            /* 15    CLR  r1,r2                      */
    HJIT_OP_AR,             /* 1A    AR   r1,r2                      */
    HJIT_OP_LA,             /* 41    LA   r1,d2(x2,b2)               */
    HJIT_OP_LHI,            /* A7x8  LHI  r1,i2                      */
    HJIT_OP_LGHI,           /* A7x9  LGHI r1,i2                      */
    HJIT_OP_AHI,            /* A7xA  AHI  r1,i2                      */
    HJIT_OP_CHI,            /* A7xE  CHI  r1,i2                      */

    /* Stage 4: relative branches (disp = byte offset, r1 = mask)    */
    HJIT_OP_BRC,            /* A7x4  BRC  m1,ri2                     */
    HJIT_OP_BRCT,           /* A7x6  BRCT r1,ri2                     */
    HJIT_OP_BRCTG,          /* A7x7  BRCTG r1,ri2                    */
    HJIT_OP_BRCL,           /* C0x4  BRCL m1,ri2                     */

    /* Stage 5: more storage operands (same TLB fast path as L/ST)   */
    HJIT_OP_IC,             /* 43    IC   r1,d2(x2,b2)   1 byte      */
    HJIT_OP_STC,            /* 42    STC  r1,d2(x2,b2)   1 byte      */
    HJIT_OP_LH,             /* 48    LH   r1,d2(x2,b2)   2 bytes     */
    HJIT_OP_STH,            /* 40    STH  r1,d2(x2,b2)   2 bytes     */
    HJIT_OP_C,              /* 59    C    r1,d2(x2,b2)   4 bytes     */
    HJIT_OP_CL,             /* 55    CL   r1,d2(x2,b2)               */
    HJIT_OP_A,              /* 5A    A    r1,d2(x2,b2)               */
    HJIT_OP_S,              /* 5B    S    r1,d2(x2,b2)               */
    HJIT_OP_N,              /* 54    N    r1,d2(x2,b2)               */
    HJIT_OP_O,              /* 56    O    r1,d2(x2,b2)               */
    HJIT_OP_X,              /* 57    X    r1,d2(x2,b2)               */
    HJIT_OP_LT,             /* E3.12 LT   r1,d2(x2,b2)   4 bytes     */
    HJIT_OP_LTG,            /* E3.02 LTG  r1,d2(x2,b2)   8 bytes     */
    HJIT_OP_LGF,            /* E3.14 LGF  r1,d2(x2,b2)   4 bytes     */
    HJIT_OP_LLGF,           /* E3.16 LLGF r1,d2(x2,b2)   4 bytes     */
    /* SI: d1(b1),i2 -> b2 = b1, disp = d1, x2 = 0, imm = i2         */
    HJIT_OP_MVI,            /* 92    MVI  d1(b1),i2      1 byte      */
    HJIT_OP_CLI,            /* 95    CLI  d1(b1),i2                  */
    HJIT_OP_TM,             /* 91    TM   d1(b1),i2                  */
    HJIT_OP_NI,             /* 94    NI   d1(b1),i2   (interlocked)  */
    HJIT_OP_OI,             /* 96    OI   d1(b1),i2   (interlocked)  */
    HJIT_OP_XI,             /* 97    XI   d1(b1),i2   (interlocked)  */
    /* RS / RSY: r1, r3 in imm, b2, disp; x2 = 0 (no index)          */
    HJIT_OP_STM,            /* 90    STM  r1,r3,d2(b2)   4 per reg   */
    HJIT_OP_LM,             /* 98    LM   r1,r3,d2(b2)               */
    HJIT_OP_STMG,           /* EB.24 STMG r1,r3,d2(b2)   8 per reg   */
    HJIT_OP_LMG,            /* EB.04 LMG  r1,r3,d2(b2)               */

    /* Stage 7: 64-bit / RXY arithmetic, shifts, RISBG family. The   */
    /* B9/E3/EB/EC ones are only decoded if the opcode table holds   */
    /* their own handler (a disabled facility: not inlined).         */
    /* RR (r2 in x2)                                                 */
    HJIT_OP_SR,  HJIT_OP_NR,  HJIT_OP_OR,  HJIT_OP_XR,
    HJIT_OP_ALR, HJIT_OP_SLR,
    /* RRE B9xx (r2 in x2)                                           */
    HJIT_OP_LGR,  HJIT_OP_LTGR, HJIT_OP_LGFR, HJIT_OP_LLGFR,
    HJIT_OP_AGR,  HJIT_OP_SGR,  HJIT_OP_ALGR, HJIT_OP_SLGR,
    HJIT_OP_MSGR, HJIT_OP_NGR,  HJIT_OP_OGR,  HJIT_OP_XGR,
    HJIT_OP_CGR,  HJIT_OP_CLGR, HJIT_OP_ALCGR, HJIT_OP_SLBGR,
    HJIT_OP_AGFR,
    /* RSY EBxx shifts: r3 in imm, b2, disp                          */
    HJIT_OP_SRLG, HJIT_OP_SLLG, HJIT_OP_SRAG,
    /* RXY E3xx, 4-byte operand into GR_L                            */
    HJIT_OP_AY,  HJIT_OP_SY,  HJIT_OP_ALY, HJIT_OP_SLY,
    HJIT_OP_LY,  HJIT_OP_STY, HJIT_OP_CY,  HJIT_OP_CLY,
    HJIT_OP_NY,  HJIT_OP_OY,  HJIT_OP_XY,
    /* RXY E3xx, 8-byte operand into GR_G                            */
    HJIT_OP_AG,  HJIT_OP_SG,  HJIT_OP_ALG, HJIT_OP_SLG,
    HJIT_OP_CG,  HJIT_OP_CLG, HJIT_OP_NG,  HJIT_OP_OG,  HJIT_OP_XG,
    /* RXY E3xx, 4-byte operand extended into GR_G                   */
    HJIT_OP_AGF, HJIT_OP_SGF, HJIT_OP_ALGF, HJIT_OP_SLGF,
    /* RXY E3xx, high word                                           */
    HJIT_OP_STFH, HJIT_OP_LFH,
    /* RIE-f EC51/54/55/56/57/59/5D: all operands from 'bytes'       */
    HJIT_OP_RXSBG,

    /* Stage 8: compare-and-branch, calls and register branches.     */
    /* RIE-b EC76/64/77/65: r1, r2 in x2, m3 in b2, disp = 2*ri4     */
    HJIT_OP_CRJ,  HJIT_OP_CGRJ,  HJIT_OP_CLRJ,  HJIT_OP_CLGRJ,
    /* RIE-c EC7E/7C/7F/7D: r1, m3 in b2, imm = i2 (sign-extended    */
    /* for CIJ/CGIJ, zero-extended for CLIJ/CLGIJ), disp = 2*ri4     */
    HJIT_OP_CIJ,  HJIT_OP_CGIJ,  HJIT_OP_CLIJ,  HJIT_OP_CLGIJ,
    HJIT_OP_BRAS,           /* A7x5  BRAS  r1,ri2  (disp = 2*ri2)    */
    HJIT_OP_BRASL,          /* C0x5  BRASL r1,ri2  (as BRCL's disp)  */
    HJIT_OP_BASR,           /* 0D    BASR  r1,r2   (r2 in x2, != 0)  */
    HJIT_OP_BCR,            /* 07    BCR   m1,r2   (m1 in r1, both   */
                            /*       != 0; r2 in x2)                 */

    /* Stage 10: storage-to-storage, SS-a d1(l,b1),d2(b2): r1 = b1,  */
    /* imm = d1, b2, disp = d2, x2 = 0; length - 1 = bytes[1]        */
    HJIT_OP_MVC,            /* D2    MVC                             */
    HJIT_OP_CLC,            /* D5    CLC                             */
    HJIT_OP_XC,             /* D7    XC                              */

    /* Stage 11: immediates, 1/2-byte operands, AL/SL, store         */
    /* immediate, 32-bit logical shifts, LARL, BC and BALR. The      */
    /* non-base ones are only decoded with their own handler.        */
    /* RI A7 / RIL C0 C2: r1, imm = i2 (sign-extended)               */
    HJIT_OP_AGHI,  HJIT_OP_CGHI,  HJIT_OP_MHI,   HJIT_OP_MGHI,
    HJIT_OP_LGFI,  HJIT_OP_LLILF, HJIT_OP_IILF,  HJIT_OP_IIHF,
    HJIT_OP_NILF,  HJIT_OP_OILF,  HJIT_OP_XILF,
    HJIT_OP_AFI,   HJIT_OP_AGFI,  HJIT_OP_ALFI,  HJIT_OP_ALGFI,
    HJIT_OP_SLFI,  HJIT_OP_SLGFI, HJIT_OP_CFI,   HJIT_OP_CGFI,
    HJIT_OP_CLFI,  HJIT_OP_CLGFI, HJIT_OP_MSFI,  HJIT_OP_MSGFI,
    /* RRE B9xx (r2 in x2)                                           */
    HJIT_OP_ALCR,  HJIT_OP_SLBR,  HJIT_OP_LLGTR,
    HJIT_OP_LLGCR, HJIT_OP_LLGHR, HJIT_OP_LLCR,  HJIT_OP_LLHR,
    HJIT_OP_LGBR,  HJIT_OP_LGHR,  HJIT_OP_LBR,   HJIT_OP_LHR,
    /* RX 5E/5F, RXY E3xx                                            */
    HJIT_OP_AL,    HJIT_OP_SL,    HJIT_OP_LLGT,
    HJIT_OP_LLGC,  HJIT_OP_LLGH,  HJIT_OP_LLC,   HJIT_OP_LLH,
    HJIT_OP_LGB,   HJIT_OP_LGH,   HJIT_OP_LB,    HJIT_OP_LHY,
    /* SIL E544/E54C/E548 d1(b1),i2: b2 = b1, disp = d1, imm = i2    */
    HJIT_OP_MVHHI, HJIT_OP_MVHI,  HJIT_OP_MVGHI,
    /* RS 88/89 r1,d2(b2) and RSY EBDE/EBDF r1,r3,d2(b2): the source */
    /* register (r1 / r3) in imm, b2, disp; x2 = 0                   */
    HJIT_OP_SRL,   HJIT_OP_SLL,
    HJIT_OP_LARL,           /* C0x0  LARL r1,ri2  (imm = ri2)        */
    HJIT_OP_BC,             /* 47    BC  m1,d2(x2,b2) (m1 in r1 != 0)*/
    HJIT_OP_BALR,           /* 05    BALR r1,r2   (r2 in x2, != 0)   */
    /* Stage 12 */
    HJIT_OP_ICM,            /* BF    ICM  r1,m3,d2(b2)  (imm = m3)   */
    /* RI on a GR halfword: imm = i2 (U16), disp = the halfword's    */
    /* byte offset in gr[r1] (LL 0, LH 2, HL 4, HH 6)                */
    HJIT_OP_TMX,            /* A7x0-3 TMLH TMLL TMHH TMHL            */
    HJIT_OP_NIX,            /* A5x4-7 NIHH NIHL NILH NILL            */
    HJIT_OP_OIX,            /* A5x8-B OIHH OIHL OILH OILL            */
    HJIT_OP_IIX,            /* A5x0-3 IIHH IIHL IILH IILL            */
    HJIT_OP_LLIX,           /* A5xC-F LLIHH LLIHL LLILH LLILL        */
    HJIT_OP_SRDL,           /* 8C    SRDL r1,d2(b2)  (r1 even)       */
    HJIT_OP_SRA,            /* 8A    SRA  r1,d2(b2)                  */
    HJIT_OP_MLR,            /* B996  MLR  r1,r2      (r1 even)       */
    /* Distinct operands: r1 = (GR(b2) op GR(x2)) or (GR(b2) op imm) */
    /* (RRF-a r1,r2,r3: b2 = r2, x2 = r3; RIE-d r1,r3,i2: b2 = r3)   */
    HJIT_OP_ARK,   HJIT_OP_SRK,   HJIT_OP_ALRK,  HJIT_OP_SLRK,
    HJIT_OP_NRK,   HJIT_OP_ORK,   HJIT_OP_XRK,
    HJIT_OP_AGRK,  HJIT_OP_SGRK,  HJIT_OP_ALGRK, HJIT_OP_SLGRK,
    HJIT_OP_NGRK,  HJIT_OP_OGRK,  HJIT_OP_XGRK,
    HJIT_OP_AHIK,  HJIT_OP_AGHIK, HJIT_OP_ALHSIK, HJIT_OP_ALGHSIK,
    HJIT_OP_MS,             /* 71    MS   r1,d2(x2,b2)               */
    HJIT_OP_LOCR,           /* B9F2  LOCR  r1,r2,m3  (imm = m3)      */
    HJIT_OP_LOCGR,          /* B9E2  LOCGR r1,r2,m3                  */
    /* SIL E554-E55D d1(b1),i2: compare storage with an immediate    */
    HJIT_OP_CHHSI, HJIT_OP_CLHHSI, HJIT_OP_CHSI, HJIT_OP_CLFHSI,
    HJIT_OP_CGHSI, HJIT_OP_CLGHSI,
    HJIT_OP_IPM,            /* B222  IPM  r1                         */
    /* Access registers                                              */
    HJIT_OP_CPYA,           /* B24D  CPYA a1,a2   (a2 in x2)         */
    HJIT_OP_SAR,            /* B24E  SAR  a1,r2   (r2 in x2)         */
    HJIT_OP_LAM,            /* 9A    LAM  a1,a3,d2(b2) (imm = a3)    */
    HJIT_OP_STAM,           /* 9B    STAM a1,a3,d2(b2)               */
    HJIT_OP_COUNT
};
#define HJIT_MAX_OPS  256       /* stats.inline_slow_op size        */
#define HJIT_OP_IS_BRANCH( op )  (((op) >= HJIT_OP_BRC && (op) <= HJIT_OP_BRCL) \
                               || ((op) >= HJIT_OP_CRJ && (op) <= HJIT_OP_BCR) \
                               || (op) == HJIT_OP_BC || (op) == HJIT_OP_BALR)

typedef struct HJIT_INLINE
{
    uint8_t   op;           /* HJIT_OP_xxx                           */
    uint8_t   r1, x2, b2;   /* (r2 is in x2 for RR ops)              */
    int32_t   disp;         /* sign-extended displacement, or the    */
                            /* branch offset in bytes                */
    int32_t   imm;          /* sign-extended immediate (RI ops)      */
    uint8_t   bytes[6];     /* the whole instruction as in memory    */
}
HJIT_INLINE;

typedef struct HJIT_ENTRY
{
    const unsigned char*  ip;     /* mainstor address of block start */
    HJIT_BLOCK            fn;     /* compiled code or NULL           */
    const void*           chain;  /* fn's chain entry (or NULL): the */
                                  /* block lookup in generated code  */
                                  /* reads ip and chain (32 bytes)   */
    uint32_t              hits;   /* not compiled: visits so far;    */
                                  /* compiled: credit against        */
                                  /* eviction (see hjit_run)         */
    uint32_t              ninst;  /* instructions in block           */
}
HJIT_ENTRY;

/* Why hjit_run interprets (the run until the next branch counts    */
/* under the reason of its first instruction)                        */
enum
{
    HJIT_WHY_COLD,          /* heat counter below the threshold      */
    HJIT_WHY_COLLIDE,       /* slot held by another, credited block  */
    HJIT_WHY_CLAIM,         /* slot just taken over for this ip      */
    HJIT_WHY_WARM,          /* slot ours, not hot enough to compile  */
    HJIT_WHY_FAIL,          /* compile gave nothing                  */
    HJIT_WHY_STALE,         /* block refused at entry, dropped       */
    HJIT_WHY_COUNT
};

/* Why inline code fell back to the handler (env HERCULES_JIT_SLOWWHY */
/* =1 at start: the fallback stubs then classify each fallback; the  */
/* first check of emit_tlb that fails, in its order)                 */
enum
{
    HJIT_SWHY_CROSS,        /* operand crosses a 4K page             */
    HJIT_SWHY_ALET,         /* aea_ar = 0: AR mode, ALET not resolved*/
    HJIT_SWHY_ASD,          /* TLB entry of another space, not common*/
    HJIT_SWHY_KEY,          /* storage key mismatch, not fetch-ok    */
    HJIT_SWHY_MISS,         /* page / TLB id not in the TLB entry    */
    HJIT_SWHY_ACC,          /* entry lacks this kind of access: it   */
                            /* is read-only though the change bit is */
                            /* on (protection, PER storage alteration*/
                            /* or the key changed since the fill)    */
    HJIT_SWHY_ACCCLEAN,     /* ... read-only, change bit off: first  */
                            /* store to a clean page (inherent)      */
    HJIT_SWHY_ACCLAP,       /* ... store below z/Arch PSA_SIZE (8K): */
                            /* dat.c never gives such entries write  */
    HJIT_SWHY_ACCCHK,       /* ... store to an entry filled by an    */
                            /* ACC_CHECK (MVC etc.): no write bit    */
    HJIT_SWHY_OTHER,        /* memory op, all TLB checks pass (key   */
                            /* ref/change, overflow, overlap ...)    */
    HJIT_SWHY_REG,          /* not a memory op (overflow etc.)       */
    HJIT_SWHY_COUNT
};

typedef struct HJIT_STATS
{
    uint64_t  compiled;       /* blocks compiled                     */
    uint64_t  compiled_insts; /* instructions in compiled blocks     */
    uint64_t  failed;         /* compile failures                    */
    uint64_t  stale;          /* blocks dropped: opcode changed      */
    uint64_t  evicted;        /* blocks dropped: slot reused         */
    uint64_t  collisions;     /* visits refused by a compiled block  */
    uint64_t  links;          /* block exits patched to jump to the  */
                              /* next block directly (chaining)      */
    uint64_t  lookup_hits;    /* branch in generated code found its  */
    uint64_t  lookup_misses;  /* target block (or not: back to C)    */
    uint64_t  far_branches;   /* relative branches to another page   */
    uint64_t  far_slow;       /* ... left to instfetch (TLB miss...) */
    uint64_t  unlinks;        /* links undone (target dropped)       */
    uint64_t  flushes;        /* full flushes                        */
    uint64_t  block_runs;     /* block executions                    */
    uint64_t  block_insts;    /* instructions executed in blocks     */
    uint64_t  interp_insts;   /* instructions interpreted by hjit_run*/
    uint64_t  interp_why [ HJIT_WHY_COUNT ];  /* ... by the reason the */
    uint64_t  interp_runs[ HJIT_WHY_COUNT ];  /* run of interpreted    */
                              /* instructions started (HJIT_WHY_xxx;   */
                              /* runs: how many such runs)             */
    uint64_t  cc_dead;        /* compiled insts whose cc is not set  */
                              /* (overwritten unseen: stage 9)       */
    uint64_t  prof_runs;      /* HERCULES_JIT_REGPROF=1 only: block  */
                              /* instructions executed (from code)   */
    uint64_t  prof_calls;     /* ... of them handler calls           */
    uint64_t  prof_use[16];   /* ... of them inline instructions     */
                              /* that read or write GR r             */
    uint64_t  inlined;        /* instructions compiled inline        */
    uint64_t  inline_slow;    /* inline code fell back to handler    */
    uint64_t  inline_slow_op[ HJIT_MAX_OPS ];  /* ... by HJIT_OP_xxx */
    uint64_t  slow_why[ HJIT_SWHY_COUNT ];     /* ... by HJIT_SWHY_xxx */
}
HJIT_STATS;

typedef struct HJIT_CTX
{
    const void*  oct;         /* opcode table blocks were built for  */
    uint32_t     hot;         /* visits before compiling (< 0xFFFF)  */
    uint32_t     slowwhy;     /* classify inline fallbacks (env)     */
    uint64_t     heat_clock;  /* instructions since the last decay   */
    uint64_t     heat_decay;  /* decay after this many instructions  */
    void*        last_exit;   /* chainable exit the last block left  */
                              /* through (backend data) or NULL      */
    int        (*enter)( void* regs, int budget, HJIT_BLOCK fn );
    void*        glue[3];     /* backend: [0] = block lookup         */
    void*        priv;        /* backend state (asmjit runtime)      */
    HJIT_STATS   stats;
    uint16_t     heat [ HJIT_HEAT_SIZE ];  /* recent visits by hash */
    HJIT_ENTRY   table[ HJIT_TABLE_SIZE ];
}
HJIT_CTX;

HJIT_CTX*  hjit_create ( const HJIT_LAYOUT* layout );

/* Run a compiled block (see HJIT_BLOCK) */
static inline int hjit_enter( HJIT_CTX* ctx, void* regs, int budget, HJIT_BLOCK fn )
{
    return ctx->enter( regs, budget, fn );
}

/* Block chaining: if the block that just ran left through a          */
/* chainable exit (ctx->last_exit) leading to e->ip, patch that exit  */
/* to jump straight into e's code. Always clears ctx->last_exit.      */
void       hjit_link   ( HJIT_CTX* ctx, HJIT_ENTRY* e );

/* The chain entry of a compiled block (for HJIT_ENTRY.chain)        */
const void* hjit_chain_entry( HJIT_CTX* ctx, HJIT_BLOCK fn );
void       hjit_destroy( HJIT_CTX* ctx );

/* Register-use profile (environment HERCULES_JIT_REGPROF=1): every  */
/* compiled instruction counts its executions; hjit_prof_fold adds   */
/* the counts of all live blocks into ctx->stats.prof_* (dropped     */
/* blocks are added when they are dropped).                          */
int        hjit_prof_on( void );
void       hjit_prof_fold( HJIT_CTX* ctx );
/* Handler calls from compiled code by opcode (after hjit_prof_fold):*/
/* the 'max' most frequent, keys as kind<<24 | op<<16 | ext (kind 0: */
/* no extension, 1: byte 1, 2: low nibble of byte 1, 3: byte 5)      */
int        hjit_prof_calls( HJIT_CTX* ctx, uint32_t keys[], uint64_t counts[], int max );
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

static inline uint16_t* hjit_heat( HJIT_CTX* ctx, const unsigned char* ip )
{
    uintptr_t a = (uintptr_t) ip;
    return &ctx->heat[ ((a >> 1) ^ (a >> (1 + HJIT_HEAT_BITS)) ^ (a >> 13))
                       & (HJIT_HEAT_SIZE - 1) ];
}

/* Halve all counters that are not 'hot' (the hot marker stays) */
static inline void hjit_decay( HJIT_CTX* ctx )
{
    uint32_t i;
    for (i = 0; i < HJIT_HEAT_SIZE; i++)
        if (ctx->heat[i] != HJIT_HEAT_HOT)
            ctx->heat[i] >>= 1;
    ctx->heat_clock = 0;
}

#ifdef __cplusplus
}
#endif

#endif /* _HJIT_H_ */
