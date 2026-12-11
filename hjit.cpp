/* HJIT.CPP    (C) Copyright the Hercules contributors                */
/*              Experimental block JIT backend (asmjit, x86-64)       */
/*                                                                    */
/*   Released under "The Q Public License Version 1"                  */
/*   (http://www.hercules-390.org/herclic.html) as modifications to   */
/*   Hercules.                                                        */

/*-------------------------------------------------------------------*/
/* See hjit.h for the design. This file only knows REGS field        */
/* offsets (passed in at create time), never Hercules headers.       */
/*                                                                   */
/* Generated code (SysV x86-64). Registers, all callee-saved:      */
/*   rbx = REGS*   rbp = mainstor address of the block's first      */
/*   instruction (fixed: instruction k is at [rbp + off_k])          */
/*   r13d = instructions done, r14d = budget, r15 = HJIT_CTX*        */
/*                                                                   */
/* Shared glue, one copy per CPU context (gen_glue):                 */
/*   enter( regs, budget, block ): saves registers, sets them up,    */
/*     returns 0 when PER or EX is active, else 'call block'.        */
/*   lookup, jumped to when a handler branched (r13d = done): the   */
/*     block table entry for regs->ip; if it is compiled and in the  */
/*     current instruction page, jump to its chain entry, else      */
/*     return r13d (back to hjit_run).                               */
/*                                                                   */
/* A block:                                                          */
/*   entry:  rbp = ips[0]; (aip == our page?); jmp top               */
/*   chain:  rbp = ips[0]; budget left? ip < aie?  (linked exits of  */
/*           other blocks jump here; see hjit_link)                  */
/*   top:    instructions; each group of instructions up to one that */
/*           may store starts with a compare of its bytes as         */
/*           compiled (self-modifying code), 8 bytes at a time       */
/*   exits:  'lea eax, [r13 + k]; ret' in the cold section           */
/*                                                                   */
/* regs->ip and psw.ilc are written lazily: inline instructions do   */
/* not touch them; the call helper stores ip before each handler,   */
/* and every exit stores the ip (and ilc) it leaves at. (In          */
/* z/Architecture psw.ilc is only read for program/SVC interrupts,   */
/* after the handler has set it, and for TXF aborts: no transaction  */
/* runs in a block.)                                                 */
/*                                                                   */
/* A program-check longjmp out of a handler discards these frames;  */
/* run_cpu's setjmp restores its own callee-saved registers.         */
/*-------------------------------------------------------------------*/

#include "hjit.h"

#include <asmjit/x86.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

#include <unistd.h>

using namespace asmjit;

namespace {

/*-------------------------------------------------------------------*/
/* Block chaining bookkeeping (see the design note at hjit_link).    */
/*-------------------------------------------------------------------*/
struct Block;

struct ExitSlot
{
    Block*               owner;
    uint32_t             jmp_off;   /* offset of the patchable 5-byte */
                                    /* 'jmp rel32' in owner's code    */
    uint32_t             stub_off;  /* its unlinked target: the stub  */
    const unsigned char* target;    /* guest (mainstor) address the   */
                                    /* exit continues at              */
    Block*               linked;    /* block it jumps to, or nullptr  */
};

struct Block
{
    unsigned char*        code      = nullptr;  /* = the HJIT_BLOCK fn */
    JitAllocator::Span    span;                 /* its memory (patching) */
    bool                  can_patch = false;    /* span valid            */
    uint32_t              chain_off = 0;        /* chain entry offset  */
    int                   nexits    = 0;
    ExitSlot              exits[ HJIT_MAX_BLOCK_INSTS + 1 ];
    std::vector<ExitSlot*> incoming;            /* slots linked to us  */
    std::vector<uint64_t> pcnt;                 /* REGPROF: executions */
    std::vector<uint32_t> pmask;                /* of each instruction,*/
    std::vector<uint32_t> pop;                  /* opcode key (prof_op)*/
                                                /* GRs it uses (bit r),*/
                                                /* PROF_CALL: handler  */
};

struct Backend
{
    JitRuntime   rt;
    HJIT_LAYOUT  layout;
    std::unordered_map<void*, Block*> blocks;   /* by code address     */
    std::unordered_map<uint32_t, uint64_t> op_calls; /* REGPROF: handler */
                                                /* calls by opcode key */
};

class FlagErrorHandler : public ErrorHandler
{
public:
    bool failed = false;
    void handle_error( Error, const char*, BaseEmitter* ) override { failed = true; }
};

inline Backend* backend( HJIT_CTX* ctx ) { return static_cast<Backend*>( ctx->priv ); }

/*-------------------------------------------------------------------*/
/* Register-use profile (HERCULES_JIT_REGPROF=1, to choose guest     */
/* registers worth keeping in host registers, as ES40's JIT_REGPROF).*/
/* Each compiled instruction increments its own counter (after its   */
/* group guard, where rax and the flags are free); the emitters      */
/* record every GR they access (GRREC) into prof_mask while that     */
/* instruction is generated. Counts x masks go to ctx->stats when a  */
/* block is dropped or hjit_prof_fold runs.                          */
/*-------------------------------------------------------------------*/
const uint32_t PROF_CALL = 1u << 16;
thread_local uint32_t prof_mask = 0;
inline int GRREC( int r ) { prof_mask |= 1u << (r & 15); return r; }

bool prof_on()
{
    static const bool on = [] { const char* e = std::getenv( "HERCULES_JIT_REGPROF" );
                                return e && *e && *e != '0'; }();
    return on;
}

/* Opcode key of the instruction at p (length ilc), with the       */
/* extended opcode where z/Architecture has one: kind<<24 | op<<16 |*/
/* ext; kind 0 none, 1 byte 1 (01 B2 B3 B9 E5), 2 low nibble of     */
/* byte 1 (A5 A7 C0 C2 C4 C6 C8 CC), 3 byte 5 (E3 E6 E7 EB EC ED)    */
uint32_t prof_op( const unsigned char* p, int ilc )
{
    const uint32_t b0 = p[0];
    switch (b0)
    {
    case 0x01: case 0xB2: case 0xB3: case 0xB9: case 0xE5:
        return (1u << 24) | (b0 << 16) | p[1];
    case 0xA5: case 0xA7: case 0xC0: case 0xC2: case 0xC4:
    case 0xC6: case 0xC8: case 0xCC:
        return (2u << 24) | (b0 << 16) | (p[1] & 0x0F);
    case 0xE3: case 0xE6: case 0xE7: case 0xEB: case 0xEC: case 0xED:
        if (ilc == 6)
            return (3u << 24) | (b0 << 16) | p[5];
        break;
    }
    return b0 << 16;
}

void prof_fold_block( HJIT_CTX* ctx, Block* b )
{
    for (size_t i = 0; i < b->pcnt.size(); i++)
    {
        const uint64_t c = b->pcnt[i];
        if (!c)
            continue;
        ctx->stats.prof_runs += c;
        if (b->pmask[i] & PROF_CALL)
        {
            ctx->stats.prof_calls += c;
            backend( ctx )->op_calls[ b->pop[i] ] += c;
        }
        for (int r = 0; r < 16; r++)
            if (b->pmask[i] & (1u << r))
                ctx->stats.prof_use[r] += c;
        b->pcnt[i] = 0;
    }
}

/*-------------------------------------------------------------------*/
/* Optional perf(1) symbol map: with HERCULES_JIT_PERFMAP=<dir> every */
/* block is appended to <dir>/perf-<pid>.map as                      */
/* "<addr> <size> hjit_<mainstor addr>_<ninst>", and the path perf   */
/* looks in, /tmp/perf-<pid>.map, is made a symlink to it. <dir>     */
/* should be on a real disk: /tmp is often RAM (tmpfs). Writing      */
/* stops at PERFMAP_MAX_BYTES. Shared by all CPU threads (mutex).    */
/* (Freed blocks stay in the map; perf only uses it to name code.)   */
/*-------------------------------------------------------------------*/
const long  PERFMAP_MAX_BYTES = 128L * 1024 * 1024;
std::mutex  perfmap_lock;
FILE*       perfmap      = nullptr;
int         perfmap_mode = -1;      /* -1 unknown, 0 off, 1 on */
long        perfmap_bytes = 0;

void perfmap_add( const void* code, size_t size, const void* ip, int n )
{
    std::lock_guard<std::mutex> guard( perfmap_lock );
    if (perfmap_mode < 0)
    {
        const char* dir = std::getenv( "HERCULES_JIT_PERFMAP" );
        perfmap_mode = 0;
        if (dir && dir[0] == '/')
        {
            char name[512], link[64];
            std::snprintf( name, sizeof( name ), "%s/perf-%d.map", dir, (int) getpid() );
            std::snprintf( link, sizeof( link ), "/tmp/perf-%d.map", (int) getpid() );
            if ((perfmap = std::fopen( name, "a" )))
            {
                unlink( link );
                if (symlink( name, link ) == 0)
                    perfmap_mode = 1;
                else
                {
                    std::fclose( perfmap );
                    perfmap = nullptr;
                }
            }
        }
    }
    if (perfmap_mode && perfmap_bytes < PERFMAP_MAX_BYTES)
    {
        int len = std::fprintf( perfmap, "%lx %zx hjit_%lx_%d\n",
                                (unsigned long)(uintptr_t) code, size,
                                (unsigned long)(uintptr_t) ip, n );
        if (len > 0)
            perfmap_bytes += len;
        std::fflush( perfmap );
    }
}

/* Registers of the generated code (callee-saved: survive calls)   */
const x86::Gp REGS   = x86::rbx;    /* REGS*                          */
const x86::Gp IP     = x86::rbp;    /* block's first inst (mainstor)  */
const x86::Gp DONE   = x86::r13d;   /* insts done before the current  */
                                    /* pass (loops, chained blocks)   */
const x86::Gp BUDGET = x86::r14d;   /* go on while DONE < BUDGET      */
const x86::Gp CTX    = x86::r15;    /* HJIT_CTX*                      */
const x86::Gp NEXT   = x86::r12;    /* (call helper) expected next ip */

/* Code emitted after the block's hot path */
using ColdList = std::vector< std::function< void() > >;

inline int32_t ctx_off( size_t off ) { return (int32_t) off; }
#define CTXOFF( field )  ctx_off( offsetof( HJIT_CTX, field ))

/*-------------------------------------------------------------------*/
/* psw.cc = (a < b) ? 1 : (a > b) ? 2 : 0, from the flags of the     */
/* preceding cmp/test. Clobbers al, cl.                              */
/*-------------------------------------------------------------------*/
void emit_cc( x86::Assembler& a, const HJIT_LAYOUT& L, bool is_signed );

/* Stage 9: set by hjit_compile while it emits an instruction whose   */
/* condition code is dead (overwritten later in the block before      */
/* anything can see it; see cc_dead there): the emitters then skip    */
/* computing and storing it. Per thread: each CPU compiles its own.   */
thread_local bool cc_skip = false;

/*-------------------------------------------------------------------*/
/* TLB fast path of maddr_l (dat.h), z/Architecture: rax = virtual   */
/* address in, mainstor address out; any miss -> 'slow'. aea_ix =    */
/* 5 + arn (b2 for operands, USE_INST_SPACE (-1) for instructions).  */
/* acc_type: the TLB access bit to test (0: ACC_WRITE if is_store,   */
/* else ACC_READ); is_store: no fetchok shortcut (any non-read).     */
/* Clobbers rcx, rdx, rsi, rdi; rdx = the TLB index on a hit.        */
/*-------------------------------------------------------------------*/
void emit_tlb( x86::Assembler& a, const HJIT_LAYOUT& L, int aea_ix,
               bool is_store, Label slow, uint8_t acc_type = 0 )
{
    const x86::Gp EA   = x86::rax;
    const x86::Gp CRN  = x86::rcx;
    const x86::Gp IX   = x86::rdx;
    const uint8_t acc  = acc_type ? acc_type
                       : is_store ? HJIT_ACC_WRITE : HJIT_ACC_READ;
    Label asd_ok = a.new_label();
    Label key_ok = a.new_label();
    auto R = [&]( size_t off ) { return (int32_t) off; };

    /* aea_crn = aea_ar_struct[ aea_ix ] (= AEA_AR( arn ): 5 + arn) */
    a.movsxd( CRN, x86::dword_ptr( REGS, R( L.off_aea_ar + 4 * aea_ix )));
    a.test( CRN, CRN );
    a.jz( slow );

    /* tlbix */
    a.mov( IX, EA );
    a.shr( IX, HJIT_Z_TLB_SHIFT );
    a.and_( x86::edx, HJIT_Z_TLB_MASK );

    /* Same address space, or a common segment */
    a.mov( x86::rsi, x86::qword_ptr( REGS, CRN, 3, R( L.off_cr + 8 )));
    a.cmp( x86::rsi, x86::qword_ptr( REGS, IX, 3, R( L.off_tlb_asd )));
    a.je( asd_ok );
    a.movzx( x86::esi, x86::byte_ptr( REGS, CRN, 0, R( L.off_aea_common + 1 )));
    a.test( x86::byte_ptr( REGS, IX, 0, R( L.off_tlb_common )), x86::sil );
    a.jz( slow );
    a.bind( asd_ok );

    /* Storage key */
    a.movzx( x86::esi, x86::byte_ptr( REGS, R( L.off_pkey )));
    a.test( x86::esi, x86::esi );
    a.jz( key_ok );
    a.cmp( x86::byte_ptr( REGS, IX, 0, R( L.off_tlb_skey )), x86::sil );
    a.je( key_ok );
    if (!is_store)
    {
        a.cmp( x86::byte_ptr( REGS, IX, 0, R( L.off_tlb_fetchok )), 0 );
        a.jne( key_ok );
    }
    a.jmp( slow );
    a.bind( key_ok );

    /* Page address and TLB id match */
    a.mov( x86::rsi, Imm( (uint64_t) HJIT_Z_TLBID_PAGEMASK ));
    a.and_( x86::rsi, EA );
    a.mov( x86::edi, x86::dword_ptr( REGS, R( L.off_tlbid )));
    a.or_( x86::rsi, x86::rdi );
    a.cmp( x86::rsi, x86::qword_ptr( REGS, IX, 3, R( L.off_tlb_vaddr )));
    a.jne( slow );

    /* Same kind of access as before */
    a.test( x86::byte_ptr( REGS, IX, 0, R( L.off_tlb_acc )), Imm( acc ));
    a.jz( slow );

    /* Host address */
    a.xor_( EA, x86::qword_ptr( REGS, IX, 3, R( L.off_tlb_main )));

}

/*-------------------------------------------------------------------*/
/* Stage 5: the access of the other storage-operand instructions.   */
/* rax = host address of the operand (TLB hit, no page crossing).    */
/* Mirrors the handlers (general1/2.c, esame.c):                     */
/*   IC   GR_LHLCL(r1) = byte          STC  byte = GR_LHLCL(r1)      */
/*   LH   GR_L(r1) = (S16) halfword    STH  halfword = GR_LHL(r1)    */
/*   C/CL signed/unsigned compare GR_L(r1) : word                    */
/*   A/S  add_signed/sub_signed, cc 3 on overflow; overflow with the */
/*        FO mask on -> handler (program check)                     */
/*   N/O/X GR_L(r1) op= word, cc = result != 0                       */
/*   LT/LTG load, cc = sign      LGF/LLGF  GR_G = (S32)/(U32) word   */
/*   MVI  byte = i2              CLI  unsigned compare byte : i2     */
/*   TM   cc 0 all selected bits 0, 3 all 1, else 1                 */
/*   NI/OI/XI H_ATOMIC_OP: interlocked, cc = result != 0             */
/*   STM/LM   GR_L((r1+i)&15) <-> word i, i = 0..(r3-r1)&15          */
/*   STMG/LMG the same with GR_G and doublewords (the whole operand  */
/*        is in one page here; crossing ones go to the handler)      */
/* Nothing is changed before the last check that can go to 'slow'.  */
/*-------------------------------------------------------------------*/
/*-------------------------------------------------------------------*/
/* Stage 12: SET_AEA_AR( regs, arn ) (feature.h) after AR(arn) was   */
/* set to ecx: in AR mode and arn > 0, AEA_AR(arn) = 1 for ALET 0    */
/* (primary), 7 for ALET 1 (secondary), else AEA_AR_ALB: the ALB     */
/* entry CR_ALB_OFFSET + arn if it was made by ART of this ALET with */
/* the same CR2, CR5, CR8, else 0 (ART: the TLB fast path then goes  */
/* to the handler). Clobbers edx.                                    */
/*-------------------------------------------------------------------*/
void emit_set_aea_ar( x86::Assembler& a, const HJIT_LAYOUT& L, int arn )
{
    if (arn == 0)
        return;
    Label done = a.new_label(), st = a.new_label(), zero = a.new_label();
    auto CRG = [&]( int r ) { return x86::qword_ptr( REGS, (int32_t)( L.off_cr + 8 * (1 + r) )); };
    a.cmp( x86::byte_ptr( REGS, (int32_t) L.off_asc ), L.asc_armode );
    a.jne( done );
    a.mov( x86::edx, 1 );
    a.test( x86::ecx, x86::ecx );
    a.jz ( st );
    a.mov( x86::edx, 7 );
    a.cmp( x86::ecx, 1 );
    a.je ( st );
    /* AEA_AR_ALB (ecx != 0 here, so equal means a valid entry) */
    a.cmp( x86::ecx, x86::dword_ptr( REGS, (int32_t)( L.off_alb_alet + 4 * arn )));
    a.jne( zero );
    a.mov( x86::rdx, CRG( 2 ));
    a.cmp( x86::rdx, x86::qword_ptr( REGS, (int32_t)( L.off_alb_cr2 + 8 * arn )));
    a.jne( zero );
    a.mov( x86::rdx, CRG( 5 ));
    a.cmp( x86::rdx, x86::qword_ptr( REGS, (int32_t)( L.off_alb_cr5 + 8 * arn )));
    a.jne( zero );
    a.mov( x86::rdx, CRG( 8 ));
    a.cmp( x86::rdx, x86::qword_ptr( REGS, (int32_t)( L.off_alb_cr8 + 8 * arn )));
    a.jne( zero );
    a.mov( x86::edx, L.cr_alb_offset + arn );
    a.jmp( st );
    a.bind( zero );
    a.xor_( x86::edx, x86::edx );
    a.bind( st );
    a.mov( x86::dword_ptr( REGS, (int32_t)( L.off_aea_ar + 4 * (5 + arn) )), x86::edx );
    a.bind( done );
}

void emit_mem_op( x86::Assembler& a, const HJIT_LAYOUT& L,
                  const HJIT_INLINE& in, Label slow, ColdList& cold )
{
    const x86::Gp EA = x86::rax;
    auto GRL = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r ) )); };
    auto GRG = [&]( int r ) { return x86::qword_ptr( REGS, (int32_t)( L.off_gr   + 8 * GRREC( r ) )); };
    auto GRB = [&]( int r ) { return x86::byte_ptr ( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r ) )); };
    auto CC  = x86::byte_ptr( REGS, (int32_t) L.off_cc );
    const int r1 = in.r1;
    const uint8_t i2 = (uint8_t) in.imm;

    switch (in.op)
    {
    case HJIT_OP_IC:
        a.mov( x86::cl, x86::byte_ptr( EA ));
        a.mov( GRB( r1 ), x86::cl );
        break;
    case HJIT_OP_STC:
        a.mov( x86::cl, GRB( r1 ));
        a.mov( x86::byte_ptr( EA ), x86::cl );
        break;
    case HJIT_OP_LH:
        a.movzx( x86::ecx, x86::word_ptr( EA ));
        a.rol  ( x86::cx, 8 );
        a.movsx( x86::ecx, x86::cx );
        a.mov  ( GRL( r1 ), x86::ecx );
        break;
    case HJIT_OP_STH:
        a.movzx( x86::ecx, x86::word_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r1 ) )));
        a.rol  ( x86::cx, 8 );
        a.mov  ( x86::word_ptr( EA ), x86::cx );
        break;
    case HJIT_OP_C:
    case HJIT_OP_CL:
        a.mov  ( x86::ecx, x86::dword_ptr( EA ));
        a.bswap( x86::ecx );
        a.mov  ( x86::edx, GRL( r1 ));
        a.cmp  ( x86::edx, x86::ecx );
        emit_cc( a, L, in.op == HJIT_OP_C );
        break;
    case HJIT_OP_A:
    case HJIT_OP_S:
    {
        Label ovf = a.new_label(), done = a.new_label();
        a.mov  ( x86::ecx, x86::dword_ptr( EA ));
        a.bswap( x86::ecx );
        a.mov  ( x86::edx, GRL( r1 ));
        if (in.op == HJIT_OP_A) a.add( x86::edx, x86::ecx );
        else                    a.sub( x86::edx, x86::ecx );
        a.jo   ( ovf );
        a.mov  ( GRL( r1 ), x86::edx );
        a.test ( x86::edx, x86::edx );
        emit_cc( a, L, true );
        a.bind ( done );
        cold.push_back( [&a, &L, ovf, done, slow, r1, skip = cc_skip]
        {
            a.bind( ovf );
            a.test( x86::byte_ptr( REGS, (int32_t) L.off_progmask ), Imm( L.fo_mask ));
            a.jnz ( slow );
            a.mov ( x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r1 ) )), x86::edx );
            if (!skip)
                a.mov( x86::byte_ptr( REGS, (int32_t) L.off_cc ), 3 );
            a.jmp ( done );
        });
        break;
    }
    case HJIT_OP_N:
    case HJIT_OP_O:
    case HJIT_OP_X:
        a.mov  ( x86::ecx, x86::dword_ptr( EA ));
        a.bswap( x86::ecx );
        if      (in.op == HJIT_OP_N) a.and_( GRL( r1 ), x86::ecx );
        else if (in.op == HJIT_OP_O) a.or_ ( GRL( r1 ), x86::ecx );
        else                         a.xor_( GRL( r1 ), x86::ecx );
        if (!cc_skip) { a.setnz( x86::cl ); a.mov( CC, x86::cl ); }
        break;
    case HJIT_OP_LT:
        a.mov  ( x86::ecx, x86::dword_ptr( EA ));
        a.bswap( x86::ecx );
        a.mov  ( GRL( r1 ), x86::ecx );
        a.test ( x86::ecx, x86::ecx );
        emit_cc( a, L, true );
        break;
    case HJIT_OP_LTG:
        a.mov  ( x86::rcx, x86::qword_ptr( EA ));
        a.bswap( x86::rcx );
        a.mov  ( GRG( r1 ), x86::rcx );
        a.test ( x86::rcx, x86::rcx );
        emit_cc( a, L, true );
        break;
    case HJIT_OP_LGF:
        a.mov   ( x86::ecx, x86::dword_ptr( EA ));
        a.bswap ( x86::ecx );
        a.movsxd( x86::rcx, x86::ecx );
        a.mov   ( GRG( r1 ), x86::rcx );
        break;
    case HJIT_OP_LLGF:
        a.mov  ( x86::ecx, x86::dword_ptr( EA ));
        a.bswap( x86::ecx );              /* (zero-extends to rcx) */
        a.mov  ( GRG( r1 ), x86::rcx );
        break;
    case HJIT_OP_MVI:
        a.mov( x86::byte_ptr( EA ), i2 );
        break;
    case HJIT_OP_CLI:
        a.cmp( x86::byte_ptr( EA ), i2 );
        emit_cc( a, L, false );
        break;
    case HJIT_OP_TM:
        if (cc_skip)
            ;                           /* (the access checks still ran) */
        else if (i2 == 0)
            a.mov( CC, 0 );             /* (the access checks still ran) */
        else
        {
            a.movzx( x86::ecx, x86::byte_ptr( EA ));
            a.and_ ( x86::ecx, i2 );
            a.setnz( x86::dl );             /* 1 if any selected bit */
            a.movzx( x86::edx, x86::dl );
            a.mov  ( x86::eax, 3 );
            a.cmp  ( x86::ecx, i2 );
            a.cmove( x86::edx, x86::eax );  /* all selected bits: 3 */
            a.mov  ( CC, x86::dl );
        }
        break;
    case HJIT_OP_STM:
    case HJIT_OP_LM:
    case HJIT_OP_STMG:
    case HJIT_OP_LMG:
    {
        const int  cnt = ((in.imm - r1) & 15) + 1;
        const bool g   = (in.op == HJIT_OP_STMG || in.op == HJIT_OP_LMG);
        const bool st  = (in.op == HJIT_OP_STM  || in.op == HJIT_OP_STMG);
        const x86::Gp t = g ? x86::rcx : x86::ecx;
        for (int i = 0; i < cnt; i++)
        {
            const int r = (r1 + i) & 15;
            auto M  = g ? x86::qword_ptr( EA, 8 * i ) : x86::dword_ptr( EA, 4 * i );
            auto GR = g ? GRG( r ) : GRL( r );
            if (st) { a.mov( t, GR ); a.bswap( t ); a.mov( M, t ); }
            else    { a.mov( t, M );  a.bswap( t ); a.mov( GR, t ); }
        }
        break;
    }
    case HJIT_OP_NI:
    case HJIT_OP_OI:
    case HJIT_OP_XI:
        a.lock();
        if      (in.op == HJIT_OP_NI) a.and_( x86::byte_ptr( EA ), i2 );
        else if (in.op == HJIT_OP_OI) a.or_ ( x86::byte_ptr( EA ), i2 );
        else                          a.xor_( x86::byte_ptr( EA ), i2 );
        a.setnz( x86::cl );
        a.mov  ( CC, x86::cl );
        break;

    /* Stage 12 ICM (general1.c): the bytes selected by m3, left to  */
    /* right, into GR_L(r1); cc 0 if all inserted bits are 0 (or m3  */
    /* is 0: one byte was fetched for the access checks only), 1 if  */
    /* the leftmost inserted bit is 1, else 2                        */
    case HJIT_OP_ICM:
    {
        const int m = in.imm & 15;
        if (m == 15)
        {
            a.mov  ( x86::ecx, x86::dword_ptr( EA ));
            a.bswap( x86::ecx );
            a.mov  ( GRL( r1 ), x86::ecx );
            a.test ( x86::ecx, x86::ecx );
            emit_cc( a, L, true );
            break;
        }
        if (m == 0)
        {
            if (!cc_skip)
                a.mov( CC, 0 );
            break;
        }
        uint32_t keep = 0xFFFFFFFF;
        int      j    = 0, top = -1;
        a.xor_( x86::edx, x86::edx );
        for (int bit = 3; bit >= 0; bit--)          /* m3 bit 8 = byte 0 */
        {
            if (!(m & (1 << bit)))
                continue;
            keep &= ~(0xFFu << (8 * bit));
            if (top < 0)
                top = 8 * bit + 7;
            a.movzx( x86::esi, x86::byte_ptr( EA, j++ ));
            if (bit)
                a.shl( x86::esi, 8 * bit );
            a.or_( x86::edx, x86::esi );
        }
        a.mov ( x86::ecx, GRL( r1 ));
        a.and_( x86::ecx, Imm( (int32_t) keep ));
        a.or_ ( x86::ecx, x86::edx );
        a.mov ( GRL( r1 ), x86::ecx );
        if (!cc_skip)
        {
            a.test( x86::edx, x86::edx );
            a.setnz( x86::al );
            a.bt  ( x86::edx, top );
            a.setc( x86::cl );
            a.add ( x86::al, x86::al );
            a.sub ( x86::al, x86::cl );         /* 2 * nonzero - leftmost */
            a.mov ( CC, x86::al );
        }
        break;
    }

    /* Stage 12 CHHSI CLHHSI CHSI CLFHSI CGHSI CLGHSI (general3.c):   */
    /* cc = compare of the storage operand with i2 (in.imm: signed,  */
    /* or the U16 for the logical ones)                              */
    case HJIT_OP_CHHSI: case HJIT_OP_CLHHSI: case HJIT_OP_CHSI:
    case HJIT_OP_CLFHSI: case HJIT_OP_CGHSI: case HJIT_OP_CLGHSI:
    {
        if (cc_skip)
            break;                      /* (the access checks still ran) */
        const bool sgn = in.op == HJIT_OP_CHHSI || in.op == HJIT_OP_CHSI
                      || in.op == HJIT_OP_CGHSI;
        if (in.op == HJIT_OP_CHHSI || in.op == HJIT_OP_CLHHSI)
        {
            a.movzx( x86::ecx, x86::word_ptr( EA ));
            a.rol  ( x86::cx, 8 );
            if (sgn) a.movsx( x86::rcx, x86::cx );
        }
        else if (in.op == HJIT_OP_CHSI || in.op == HJIT_OP_CLFHSI)
        {
            a.mov  ( x86::ecx, x86::dword_ptr( EA ));
            a.bswap( x86::ecx );                       /* (zero-extends) */
            if (sgn) a.movsxd( x86::rcx, x86::ecx );
        }
        else
        {
            a.mov  ( x86::rcx, x86::qword_ptr( EA ));
            a.bswap( x86::rcx );
        }
        a.cmp( x86::rcx, Imm( in.imm ));               /* (imm32 sign-extended) */
        emit_cc( a, L, sgn );
        break;
    }

    /* Stage 12 LAM / STAM (general1.c, general2.c): AR(r1..r3)      */
    /* <-> fullwords; LAM then SET_AEA_AR for each (address          */
    /* fullword-aligned and in one page: emit_inline_mem)           */
    case HJIT_OP_LAM:
    case HJIT_OP_STAM:
    {
        const int cnt = ((in.imm - r1) & 15) + 1;
        auto AR = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_ar + 4 * r )); };
        for (int i = 0; i < cnt; i++)
        {
            const int r = (r1 + i) & 15;
            if (in.op == HJIT_OP_STAM)
            {
                a.mov  ( x86::ecx, AR( r ));
                a.bswap( x86::ecx );
                a.mov  ( x86::dword_ptr( EA, 4 * i ), x86::ecx );
            }
            else
            {
                a.mov  ( x86::ecx, x86::dword_ptr( EA, 4 * i ));
                a.bswap( x86::ecx );
                a.mov  ( AR( r ), x86::ecx );
                emit_set_aea_ar( a, L, r );
            }
        }
        break;
    }
    default:
        a.jmp( slow );      /* (not reached: decoder only sends the above) */
        break;
    }
}

/*-------------------------------------------------------------------*/
/* Stage 7: the arithmetic / logical ops as data. Mirrors esame.c,   */
/* general1-3.c and inline.h:                                        */
/*   ADDS/SUBS  add_signed(_long)/sub_signed(_long): cc 3 on         */
/*              overflow (result still stored), else sign; overflow  */
/*              with the FO mask on -> handler (program check)        */
/*   ADDL/SUBL  add_logical/sub_logical: cc = (carry or no borrow)    */
/*              << 1 | (result != 0)                                  */
/*   ADC/SBB    ALCGR/SLBGR: carry in = cc & 2 (SLBGR: borrow in =    */
/*              !(cc & 2)); same cc as ADDL/SUBL over the whole sum   */
/*   AND/OR/XOR cc = result != 0     CMPS/CMPL  cc 0 =, 1 <, 2 >      */
/*   LOAD       no cc   LTEST  cc = sign   MUL  MSGR: low 64 bits, no */
/*              cc     STORE/STOREH  GR_L/GR_H to storage            */
/*   LOADH      storage to GR_H     STOREI  imm to storage (opw bytes)*/
/* w = width of the r1 operation (32: GR_L, 64: GR_G); opw = operand  */
/* bytes; ext: a narrower operand extended, sign (S) or zero (Z); T:  */
/* 4 bytes & 0x7FFFFFFF (LLGT). imm: the operand is in.imm (stage 11; */
/* 64-bit ops extend it per ext).                                    */
/*-------------------------------------------------------------------*/
enum AluKind { K_NONE, K_LOAD, K_LTEST, K_ADDS, K_SUBS, K_ADDL, K_SUBL, K_ADC, K_SBB,
               K_AND, K_OR, K_XOR, K_CMPS, K_CMPL, K_MUL, K_STORE, K_STOREH, K_LOADH,
               K_STOREI };
enum AluExt  { E_NO, E_S, E_Z, E_T };
struct Alu { AluKind kind; int w; bool mem; int opw; AluExt ext; bool imm;
             bool dist; /* stage 12: first operand GR(b2), result to r1 */ };

Alu alu_info( int op )
{
    switch (op)
    {
    /* RR: GR_L op GR_L */
    case HJIT_OP_SR:    return { K_SUBS,  32, false, 4, E_NO };
    case HJIT_OP_NR:    return { K_AND,   32, false, 4, E_NO };
    case HJIT_OP_OR:    return { K_OR,    32, false, 4, E_NO };
    case HJIT_OP_XR:    return { K_XOR,   32, false, 4, E_NO };
    case HJIT_OP_ALR:   return { K_ADDL,  32, false, 4, E_NO };
    case HJIT_OP_SLR:   return { K_SUBL,  32, false, 4, E_NO };
    /* RRE */
    case HJIT_OP_LGR:   return { K_LOAD,  64, false, 8, E_NO };
    case HJIT_OP_LTGR:  return { K_LTEST, 64, false, 8, E_NO };
    case HJIT_OP_LGFR:  return { K_LOAD,  64, false, 4, E_S  };
    case HJIT_OP_LLGFR: return { K_LOAD,  64, false, 4, E_Z  };
    case HJIT_OP_AGR:   return { K_ADDS,  64, false, 8, E_NO };
    case HJIT_OP_SGR:   return { K_SUBS,  64, false, 8, E_NO };
    case HJIT_OP_ALGR:  return { K_ADDL,  64, false, 8, E_NO };
    case HJIT_OP_SLGR:  return { K_SUBL,  64, false, 8, E_NO };
    case HJIT_OP_MSGR:  return { K_MUL,   64, false, 8, E_NO };
    case HJIT_OP_NGR:   return { K_AND,   64, false, 8, E_NO };
    case HJIT_OP_OGR:   return { K_OR,    64, false, 8, E_NO };
    case HJIT_OP_XGR:   return { K_XOR,   64, false, 8, E_NO };
    case HJIT_OP_CGR:   return { K_CMPS,  64, false, 8, E_NO };
    case HJIT_OP_CLGR:  return { K_CMPL,  64, false, 8, E_NO };
    case HJIT_OP_ALCGR: return { K_ADC,   64, false, 8, E_NO };
    case HJIT_OP_SLBGR: return { K_SBB,   64, false, 8, E_NO };
    case HJIT_OP_AGFR:  return { K_ADDS,  64, false, 4, E_S  };
    /* RXY, 4-byte operand, GR_L */
    case HJIT_OP_AY:    return { K_ADDS,  32, true,  4, E_NO };
    case HJIT_OP_SY:    return { K_SUBS,  32, true,  4, E_NO };
    case HJIT_OP_ALY:   return { K_ADDL,  32, true,  4, E_NO };
    case HJIT_OP_SLY:   return { K_SUBL,  32, true,  4, E_NO };
    case HJIT_OP_LY:    return { K_LOAD,  32, true,  4, E_NO };
    case HJIT_OP_STY:   return { K_STORE, 32, true,  4, E_NO };
    case HJIT_OP_CY:    return { K_CMPS,  32, true,  4, E_NO };
    case HJIT_OP_CLY:   return { K_CMPL,  32, true,  4, E_NO };
    case HJIT_OP_NY:    return { K_AND,   32, true,  4, E_NO };
    case HJIT_OP_OY:    return { K_OR,    32, true,  4, E_NO };
    case HJIT_OP_XY:    return { K_XOR,   32, true,  4, E_NO };
    /* RXY, 8-byte operand, GR_G */
    case HJIT_OP_AG:    return { K_ADDS,  64, true,  8, E_NO };
    case HJIT_OP_SG:    return { K_SUBS,  64, true,  8, E_NO };
    case HJIT_OP_ALG:   return { K_ADDL,  64, true,  8, E_NO };
    case HJIT_OP_SLG:   return { K_SUBL,  64, true,  8, E_NO };
    case HJIT_OP_CG:    return { K_CMPS,  64, true,  8, E_NO };
    case HJIT_OP_CLG:   return { K_CMPL,  64, true,  8, E_NO };
    case HJIT_OP_NG:    return { K_AND,   64, true,  8, E_NO };
    case HJIT_OP_OG:    return { K_OR,    64, true,  8, E_NO };
    case HJIT_OP_XG:    return { K_XOR,   64, true,  8, E_NO };
    /* RXY, 4-byte operand extended to 64 */
    case HJIT_OP_AGF:   return { K_ADDS,  64, true,  4, E_S  };
    case HJIT_OP_SGF:   return { K_SUBS,  64, true,  4, E_S  };
    case HJIT_OP_ALGF:  return { K_ADDL,  64, true,  4, E_Z  };
    case HJIT_OP_SLGF:  return { K_SUBL,  64, true,  4, E_Z  };
    /* RXY, high word */
    case HJIT_OP_STFH:  return { K_STOREH, 32, true, 4, E_NO };
    case HJIT_OP_LFH:   return { K_LOADH,  32, true, 4, E_NO };

    /* Stage 11: immediates */
    case HJIT_OP_AGHI:  return { K_ADDS,  64, false, 4, E_S,  true };
    case HJIT_OP_CGHI:  return { K_CMPS,  64, false, 4, E_S,  true };
    case HJIT_OP_MHI:   return { K_MUL,   32, false, 4, E_NO, true };
    case HJIT_OP_MGHI:  return { K_MUL,   64, false, 4, E_S,  true };
    case HJIT_OP_LGFI:  return { K_LOAD,  64, false, 4, E_S,  true };
    case HJIT_OP_LLILF: return { K_LOAD,  64, false, 4, E_Z,  true };
    case HJIT_OP_IILF:  return { K_LOAD,  32, false, 4, E_NO, true };
    case HJIT_OP_IIHF:  return { K_LOADH, 32, false, 4, E_NO, true };
    case HJIT_OP_NILF:  return { K_AND,   32, false, 4, E_NO, true };
    case HJIT_OP_OILF:  return { K_OR,    32, false, 4, E_NO, true };
    case HJIT_OP_XILF:  return { K_XOR,   32, false, 4, E_NO, true };
    case HJIT_OP_AFI:   return { K_ADDS,  32, false, 4, E_NO, true };
    case HJIT_OP_AGFI:  return { K_ADDS,  64, false, 4, E_S,  true };
    case HJIT_OP_ALFI:  return { K_ADDL,  32, false, 4, E_NO, true };
    case HJIT_OP_ALGFI: return { K_ADDL,  64, false, 4, E_Z,  true };
    case HJIT_OP_SLFI:  return { K_SUBL,  32, false, 4, E_NO, true };
    case HJIT_OP_SLGFI: return { K_SUBL,  64, false, 4, E_Z,  true };
    case HJIT_OP_CFI:   return { K_CMPS,  32, false, 4, E_NO, true };
    case HJIT_OP_CGFI:  return { K_CMPS,  64, false, 4, E_S,  true };
    case HJIT_OP_CLFI:  return { K_CMPL,  32, false, 4, E_NO, true };
    case HJIT_OP_CLGFI: return { K_CMPL,  64, false, 4, E_Z,  true };
    case HJIT_OP_MSFI:  return { K_MUL,   32, false, 4, E_NO, true };
    case HJIT_OP_MSGFI: return { K_MUL,   64, false, 4, E_S,  true };
    /* Stage 11: RRE */
    case HJIT_OP_ALCR:  return { K_ADC,   32, false, 4, E_NO };
    case HJIT_OP_SLBR:  return { K_SBB,   32, false, 4, E_NO };
    case HJIT_OP_LLGTR: return { K_LOAD,  64, false, 4, E_T  };
    case HJIT_OP_LLGCR: return { K_LOAD,  64, false, 1, E_Z  };
    case HJIT_OP_LLGHR: return { K_LOAD,  64, false, 2, E_Z  };
    case HJIT_OP_LLCR:  return { K_LOAD,  32, false, 1, E_Z  };
    case HJIT_OP_LLHR:  return { K_LOAD,  32, false, 2, E_Z  };
    case HJIT_OP_LGBR:  return { K_LOAD,  64, false, 1, E_S  };
    case HJIT_OP_LGHR:  return { K_LOAD,  64, false, 2, E_S  };
    case HJIT_OP_LBR:   return { K_LOAD,  32, false, 1, E_S  };
    case HJIT_OP_LHR:   return { K_LOAD,  32, false, 2, E_S  };
    /* Stage 11: RX / RXY */
    case HJIT_OP_AL:    return { K_ADDL,  32, true,  4, E_NO };
    case HJIT_OP_SL:    return { K_SUBL,  32, true,  4, E_NO };
    case HJIT_OP_LLGT:  return { K_LOAD,  64, true,  4, E_T  };
    case HJIT_OP_LLGC:  return { K_LOAD,  64, true,  1, E_Z  };
    case HJIT_OP_LLGH:  return { K_LOAD,  64, true,  2, E_Z  };
    case HJIT_OP_LLC:   return { K_LOAD,  32, true,  1, E_Z  };
    case HJIT_OP_LLH:   return { K_LOAD,  32, true,  2, E_Z  };
    case HJIT_OP_LGB:   return { K_LOAD,  64, true,  1, E_S  };
    case HJIT_OP_LGH:   return { K_LOAD,  64, true,  2, E_S  };
    case HJIT_OP_LB:    return { K_LOAD,  32, true,  1, E_S  };
    case HJIT_OP_LHY:   return { K_LOAD,  32, true,  2, E_S  };
    /* Stage 11: SIL store immediate */
    case HJIT_OP_MVHHI: return { K_STOREI, 0, true,  2, E_NO, true };
    case HJIT_OP_MVHI:  return { K_STOREI, 0, true,  4, E_NO, true };
    case HJIT_OP_MVGHI: return { K_STOREI, 0, true,  8, E_NO, true };
    /* Stage 12: distinct operands (r1 = GR(b2) op second operand)   */
    case HJIT_OP_ARK:   return { K_ADDS,  32, false, 4, E_NO, false, true };
    case HJIT_OP_SRK:   return { K_SUBS,  32, false, 4, E_NO, false, true };
    case HJIT_OP_ALRK:  return { K_ADDL,  32, false, 4, E_NO, false, true };
    case HJIT_OP_SLRK:  return { K_SUBL,  32, false, 4, E_NO, false, true };
    case HJIT_OP_NRK:   return { K_AND,   32, false, 4, E_NO, false, true };
    case HJIT_OP_ORK:   return { K_OR,    32, false, 4, E_NO, false, true };
    case HJIT_OP_XRK:   return { K_XOR,   32, false, 4, E_NO, false, true };
    case HJIT_OP_AGRK:  return { K_ADDS,  64, false, 8, E_NO, false, true };
    case HJIT_OP_SGRK:  return { K_SUBS,  64, false, 8, E_NO, false, true };
    case HJIT_OP_ALGRK: return { K_ADDL,  64, false, 8, E_NO, false, true };
    case HJIT_OP_SLGRK: return { K_SUBL,  64, false, 8, E_NO, false, true };
    case HJIT_OP_NGRK:  return { K_AND,   64, false, 8, E_NO, false, true };
    case HJIT_OP_OGRK:  return { K_OR,    64, false, 8, E_NO, false, true };
    case HJIT_OP_XGRK:  return { K_XOR,   64, false, 8, E_NO, false, true };
    /* (ALHSIK/ALGHSIK: the handler subtracts -i2 for i2 < 0; the    */
    /* carry of adding the sign-extended i2 is the same as its       */
    /* "no borrow", so the cc is the same)                           */
    case HJIT_OP_AHIK:    return { K_ADDS, 32, false, 4, E_NO, true, true };
    case HJIT_OP_AGHIK:   return { K_ADDS, 64, false, 4, E_S,  true, true };
    case HJIT_OP_ALHSIK:  return { K_ADDL, 32, false, 4, E_NO, true, true };
    case HJIT_OP_ALGHSIK: return { K_ADDL, 64, false, 4, E_S,  true, true };
    case HJIT_OP_MS:    return { K_MUL,   32, true,  4, E_NO };
    default:            return { K_NONE,   0, false, 0, E_NO };
    }
}

/*-------------------------------------------------------------------*/
/* Stage 7: emit one ALU op. Second operand: GR(x2) (register ops)   */
/* or the storage at rax (TLB hit, no page crossing: see             */
/* emit_inline_mem). Only the overflow path can go to 'slow' (FO     */
/* mask on), before anything is stored.                              */
/*-------------------------------------------------------------------*/
void emit_alu( x86::Assembler& a, const HJIT_LAYOUT& L, const HJIT_INLINE& in,
               const Alu& u, Label slow, ColdList& cold )
{
    auto GRL = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r ) )); };
    auto GRG = [&]( int r ) { return x86::qword_ptr( REGS, (int32_t)( L.off_gr   + 8 * GRREC( r ) )); };
    auto GRH = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_gr_h + 8 * GRREC( r ) )); };
    auto CC  = x86::byte_ptr( REGS, (int32_t) L.off_cc );
    const int  r1  = in.r1;
    const bool g   = u.w == 64;
    const x86::Gp C = g ? x86::rcx : x86::ecx;     /* second operand */
    const x86::Gp T = g ? x86::rdx : x86::edx;     /* result         */
    const x86::Mem R1 = g ? GRG( r1 ) : GRL( r1 );
    /* First operand: r1, or (stage 12 distinct ops) GR(b2) */
    const x86::Mem S1 = !u.dist ? R1 : g ? GRG( in.b2 ) : GRL( in.b2 );

    /* Stores: GR to storage, nothing else */
    if (u.kind == K_STORE || u.kind == K_STOREH)
    {
        a.mov  ( x86::ecx, u.kind == K_STORE ? GRL( r1 ) : GRH( r1 ));
        a.bswap( x86::ecx );
        a.mov  ( x86::dword_ptr( x86::rax ), x86::ecx );
        return;
    }
    /* Stage 11 MVHHI / MVHI / MVGHI: the sign-extended i2, big-endian */
    if (u.kind == K_STOREI)
    {
        const uint64_t v = (uint64_t)(int64_t) in.imm;
        if (u.opw == 2)
            a.mov( x86::word_ptr( x86::rax ), Imm( (int16_t) __builtin_bswap16( (uint16_t) v )));
        else if (u.opw == 4)
            a.mov( x86::dword_ptr( x86::rax ), Imm( (int32_t) __builtin_bswap32( (uint32_t) v )));
        else
        {
            a.mov( x86::rcx, Imm( (int64_t) __builtin_bswap64( v )));
            a.mov( x86::qword_ptr( x86::rax ), x86::rcx );
        }
        return;
    }

    /* Second operand into C (sign/zero-extended as needed) */
    if (u.imm)
    {
        if (g && u.ext == E_Z)          a.mov( x86::ecx, Imm( (uint32_t) in.imm ));
        else if (g)                     a.mov( x86::rcx, Imm( (int64_t)  in.imm ));
        else                            a.mov( x86::ecx, Imm( (uint32_t) in.imm ));
    }
    else if (u.mem)
    {
        if (u.opw == 8) { a.mov( x86::rcx, x86::qword_ptr( x86::rax )); a.bswap( x86::rcx ); }
        else if (u.opw == 1)
        {
            if (u.ext == E_S) a.movsx( C, x86::byte_ptr( x86::rax ));
            else              a.movzx( x86::ecx, x86::byte_ptr( x86::rax ));
        }
        else if (u.opw == 2)
        {
            a.movzx( x86::ecx, x86::word_ptr( x86::rax ));
            a.rol  ( x86::cx, 8 );                     /* (bits 16+ stay 0) */
            if (u.ext == E_S)
                a.movsx( C, x86::cx );
        }
        else
        {
            a.mov  ( x86::ecx, x86::dword_ptr( x86::rax ));
            a.bswap( x86::ecx );                       /* (zero-extends) */
            if (g && u.ext == E_S)
                a.movsxd( x86::rcx, x86::ecx );
            else if (u.ext == E_T)
                a.and_( x86::ecx, 0x7FFFFFFF );
        }
    }
    else
    {
        const int r2 = in.x2;
        /* (little-endian host: GR_L's low byte/halfword first) */
        auto GRB = x86::byte_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r2 ) ));
        auto GRW = x86::word_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r2 ) ));
        if      (u.opw == 8)            a.mov   ( x86::rcx, GRG( r2 ));
        else if (u.opw == 1)
        {
            if (u.ext == E_S) a.movsx( C, GRB );
            else              a.movzx( x86::ecx, GRB );
        }
        else if (u.opw == 2)
        {
            if (u.ext == E_S) a.movsx( C, GRW );
            else              a.movzx( x86::ecx, GRW );
        }
        else if (g && u.ext == E_S)     a.movsxd( x86::rcx, GRL( r2 ));
        else
        {
            a.mov( x86::ecx, GRL( r2 ));               /* (zero-extends) */
            if (u.ext == E_T)
                a.and_( x86::ecx, 0x7FFFFFFF );
        }
    }

    /* cc = (al << 1) | cl, al/cl from setcc right after the op */
    auto cc_carry_nz = [&]()
    {
        if (cc_skip)
            return;
        a.add( x86::al, x86::al );
        a.or_( x86::al, x86::cl );
        a.mov( CC, x86::al );
    };

    switch (u.kind)
    {
    case K_LOADH:
        a.mov( GRH( r1 ), x86::ecx );
        break;
    case K_LOAD:
        a.mov( R1, C );
        break;
    case K_LTEST:
        a.mov ( R1, C );
        a.test( C, C );
        emit_cc( a, L, true );
        break;
    case K_ADDS:
    case K_SUBS:
    {
        Label ovf = a.new_label(), done = a.new_label();
        a.mov( T, S1 );
        if (u.kind == K_ADDS) a.add( T, C ); else a.sub( T, C );
        a.jo  ( ovf );
        a.mov ( R1, T );
        a.test( T, T );
        emit_cc( a, L, true );
        a.bind( done );
        cold.push_back( [&a, &L, ovf, done, slow, R1, T, skip = cc_skip]
        {
            a.bind( ovf );      /* (rare: out of the hot path) */
            a.test( x86::byte_ptr( REGS, (int32_t) L.off_progmask ), Imm( L.fo_mask ));
            a.jnz ( slow );
            a.mov ( R1, T );
            if (!skip)
                a.mov( x86::byte_ptr( REGS, (int32_t) L.off_cc ), 3 );
            a.jmp ( done );
        });
        break;
    }
    case K_ADDL:
    case K_SUBL:
        a.mov( T, S1 );
        if (u.kind == K_ADDL) a.add( T, C ); else a.sub( T, C );
        if (!cc_skip)
        {
            if (u.kind == K_ADDL) a.setc( x86::al ); else a.setnc( x86::al );
            a.setnz( x86::cl );
        }
        a.mov  ( R1, T );
        cc_carry_nz();
        break;
    case K_ADC:
    case K_SBB:
        a.movzx( x86::eax, CC );
        a.bt   ( x86::eax, 1 );            /* CF = cc & 2: carry in      */
        if (u.kind == K_SBB)
            a.cmc();                       /* borrow in = !(cc & 2)      */
        a.mov  ( T, R1 );                  /* (mov keeps the flags)      */
        if (u.kind == K_ADC) a.adc( T, C ); else a.sbb( T, C );
        if (!cc_skip)
        {
            if (u.kind == K_ADC) a.setc( x86::al ); else a.setnc( x86::al );
            a.setnz( x86::cl );
        }
        a.mov  ( R1, T );
        cc_carry_nz();
        break;
    case K_AND:
    case K_OR:
    case K_XOR:
        if (u.dist)
        {
            a.mov( T, S1 );
            if      (u.kind == K_AND) a.and_( T, C );
            else if (u.kind == K_OR)  a.or_ ( T, C );
            else                      a.xor_( T, C );
            a.mov( R1, T );                 /* (mov keeps the flags) */
        }
        else if (u.kind == K_AND) a.and_( R1, C );
        else if (u.kind == K_OR)  a.or_ ( R1, C );
        else                      a.xor_( R1, C );
        if (!cc_skip) { a.setnz( x86::cl ); a.mov( CC, x86::cl ); }
        break;
    case K_CMPS:
    case K_CMPL:
        if (cc_skip)
            break;                  /* (only the operand fetch stays) */
        a.mov( T, R1 );
        a.cmp( T, C );
        emit_cc( a, L, u.kind == K_CMPS );
        break;
    case K_MUL:
        a.mov ( T, R1 );
        a.imul( T, C );
        a.mov ( R1, T );
        break;
    default:
        a.jmp( slow );      /* (not reached) */
        break;
    }
}

/*-------------------------------------------------------------------*/
/* Stage 7: SRLG / SLLG / SRAG (esame.c): GR_G(r1) = GR_G(r3) shifted */
/* by (d2 + GR_G(b2)) & 63; SRAG sets cc from the sign. (x86 masks a  */
/* 64-bit shift count to 6 bits; SRAG's n > 62 sign fill = sar 63.)   */
/*-------------------------------------------------------------------*/
void emit_shift( x86::Assembler& a, const HJIT_LAYOUT& L, const HJIT_INLINE& in )
{
    auto GRG = [&]( int r ) { return x86::qword_ptr( REGS, (int32_t)( L.off_gr + 8 * GRREC( r ) )); };
    auto GRL = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r ) )); };
    const int r1 = in.r1, r3 = in.imm;
    if (in.op == HJIT_OP_SLL || in.op == HJIT_OP_SRL)
    {   /* Stage 11 SLL SRL SLLK SRLK (general2.c, general3.c): GR_L(r1) */
        /* = n > 31 ? 0 : GR_L(src) shifted by n = (d2 + GR(b2)) & 63:  */
        /* a 64-bit shift of the zero-extended source does just that   */
        a.mov( x86::edx, GRL( r3 ));                /* (zero-extends) */
        const bool left = in.op == HJIT_OP_SLL;
        if (in.b2)
        {
            a.mov( x86::rcx, GRG( in.b2 ));
            a.add( x86::rcx, Imm( in.disp ));
            if (left) a.shl( x86::rdx, x86::cl ); else a.shr( x86::rdx, x86::cl );
        }
        else if (const int n = in.disp & 63)
        {
            if (left) a.shl( x86::rdx, n ); else a.shr( x86::rdx, n );
        }
        a.mov( GRL( r1 ), x86::edx );
        return;
    }
    a.mov( x86::rdx, GRG( r3 ));
    if (in.b2)
    {
        a.mov( x86::rcx, GRG( in.b2 ));
        a.add( x86::rcx, Imm( in.disp ));
        if      (in.op == HJIT_OP_SRLG) a.shr( x86::rdx, x86::cl );
        else if (in.op == HJIT_OP_SLLG) a.shl( x86::rdx, x86::cl );
        else                            a.sar( x86::rdx, x86::cl );
    }
    else
    {
        const int n = in.disp & 63;
        if (n)
        {
            if      (in.op == HJIT_OP_SRLG) a.shr( x86::rdx, n );
            else if (in.op == HJIT_OP_SLLG) a.shl( x86::rdx, n );
            else                            a.sar( x86::rdx, n );
        }
    }
    a.mov( GRG( r1 ), x86::rdx );
    if (in.op == HJIT_OP_SRAG)
    {
        a.test( x86::rdx, x86::rdx );
        emit_cc( a, L, true );
    }
}

/*-------------------------------------------------------------------*/
/* Stage 7: RISBG RISBGN RISBHG RISBLG RNSBG ROSBG RXSBG, exactly as  */
/* general3.c rotate_then_xxx_selected_bits_long_reg; every operand  */
/* is in the instruction, so the mask is computed here.              */
/*-------------------------------------------------------------------*/
void emit_rxsbg( x86::Assembler& a, const HJIT_LAYOUT& L, const HJIT_INLINE& in )
{
    auto GRL = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r ) )); };
    auto GRG = [&]( int r ) { return x86::qword_ptr( REGS, (int32_t)( L.off_gr   + 8 * GRREC( r ) )); };
    auto GRH = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_gr_h + 8 * GRREC( r ) )); };
    const uint8_t* b = in.bytes;
    const int r1 = b[1] >> 4, r2 = b[1] & 0x0F;
    const uint8_t i3 = b[2], i4 = b[3], i5 = b[4], opcode = b[5];
    int start = i3 & 0x3F, end = i4 & 0x3F;
    const int n = i5 & 0x3F;
    int t_bit = 0, z_bit = 0;
    if ((opcode & 0xFC) == 0x50) { start |= 0x20; end |= 0x20; }    /* Low  */
    if ((opcode & 0xFC) == 0x5C) { start &= 0x1F; end &= 0x1F; }    /* High */
    const bool insert = (opcode & 0x03) == 0x01;
    if (insert) z_bit = i4 >> 7; else t_bit = i3 >> 7;
    uint64_t mask;
    if (start <= end)
    {
        mask   = 0xFFFFFFFFFFFFFFFFull << start;
        mask >>= start;
        mask >>= (63 - end);
        mask <<= (63 - end);
    }
    else
    {
        mask   = 0xFFFFFFFFFFFFFFFFull << (end + 1);
        mask >>= (end + 1);
        mask >>= (64 - start);
        mask <<= (64 - start);
        mask  ^= 0xFFFFFFFFFFFFFFFFull;
    }

    /* rcx = rotated r2 & mask */
    a.mov( x86::rcx, GRG( r2 ));
    if (n)
        a.rol( x86::rcx, n );
    a.mov( x86::rax, Imm( mask ));
    a.and_( x86::rcx, x86::rax );

    if (insert)
    {
        if (z_bit == 0)
        {
            a.mov ( x86::rdx, Imm( ~mask ));
            a.and_( x86::rdx, GRG( r1 ));
            a.or_ ( x86::rdx, x86::rcx );
            a.mov ( GRG( r1 ), x86::rdx );
        }
        else if ((opcode & 0xFC) == 0x50)
            a.mov( GRL( r1 ), x86::ecx );
        else if ((opcode & 0xFC) == 0x5C)
        {
            a.shr( x86::rcx, 32 );
            a.mov( GRH( r1 ), x86::ecx );
        }
        else
            a.mov( GRG( r1 ), x86::rcx );
        if (opcode == 0x55)         /* RISBG: cc = sign of the new r1 */
        {
            a.cmp( GRG( r1 ), 0 );
            emit_cc( a, L, true );
        }
    }
    else
    {
        /* resu = (r1 & mask) op rota; cc = resu != 0 */
        a.and_( x86::rax, GRG( r1 ));
        if      (opcode == 0x54) a.and_( x86::rax, x86::rcx );
        else if (opcode == 0x56) a.or_ ( x86::rax, x86::rcx );
        else                     a.xor_( x86::rax, x86::rcx );
        if (!cc_skip)
        {
            a.setnz( x86::dl );
            a.mov  ( x86::byte_ptr( REGS, (int32_t) L.off_cc ), x86::dl );
        }
        if (t_bit == 0)
        {
            a.mov ( x86::rdx, Imm( ~mask ));
            a.and_( x86::rdx, GRG( r1 ));
            a.or_ ( x86::rdx, x86::rax );
            a.mov ( GRG( r1 ), x86::rdx );
        }
    }
}

/*-------------------------------------------------------------------*/
/* Stage 3: inline L / ST / LG / STG (z/Architecture).               */
/*                                                                   */
/* Mirrors, for the TLB-hit case only, what the handler does:        */
/*   RX/RXY decode: ea = disp + GR_G(x2) + GR_G(b2), & psw.amask     */
/*   PER_ZEROADDR_XCHECK2, PER_GRA_CHECK: nothing when PER is off    */
/*   vfetch4/vstore4/vfetch8/vstore8: page-crossing -> slow path     */
/*   maddr_l( ea, len, arn=b2, regs, READ|WRITE, psw.pkey ):         */
/*     aea_crn = AEA_AR(b2), must be != 0                            */
/*     CR(aea_crn) == tlb.asd[ix] || AEA_COMMON(crn) & tlb.common[ix]*/
/*     pkey == 0 || pkey == tlb.skey[ix] || (READ && tlb.fetchok[ix])*/
/*     ((ea & TLBID_PAGEMASK) | tlbID) == tlb.vaddr[ix]              */
/*     acctype & tlb.acc[ix]                                         */
/*     maddr = tlb.main[ix] ^ ea                                     */
/*     (TXF: the block only runs while txf_tnd == 0, then maddr_l    */
/*      returns maddr unchanged)                                     */
/*   INST_UPDATE_PSW: ip += ilc, psw.ilc = ilc                       */
/* (No interval timer in z/Arch, so no ITIMER_UPDATE/SYNC.)          */
/* Any failed check jumps to 'slow' with nothing changed yet; that   */
/* calls the real handler. Clobbers rax rcx rdx rsi rdi only.        */
/*-------------------------------------------------------------------*/
/*-------------------------------------------------------------------*/
/* Operand length and kind of access of an emit_inline_mem op (as  */
/* the handler's MADDR)                                              */
/*-------------------------------------------------------------------*/
void mem_info( const HJIT_INLINE& in, int& len, bool& is_store )
{
    len      = 4;
    is_store = false;
    switch (in.op)
    {
    case HJIT_OP_LG:  case HJIT_OP_LTG:                  len = 8; break;
    case HJIT_OP_STG:                    is_store = true; len = 8; break;
    case HJIT_OP_ST:                     is_store = true;          break;
    case HJIT_OP_LH:                                      len = 2; break;
    case HJIT_OP_STH:                    is_store = true; len = 2; break;
    case HJIT_OP_IC:  case HJIT_OP_CLI: case HJIT_OP_TM:  len = 1; break;
    case HJIT_OP_STC: case HJIT_OP_MVI:
    case HJIT_OP_NI:  case HJIT_OP_OI:  case HJIT_OP_XI:
                                         is_store = true; len = 1; break;
    case HJIT_OP_STM:  is_store = true; len = 4 * (((in.imm - in.r1) & 15) + 1); break;
    case HJIT_OP_LM:                    len = 4 * (((in.imm - in.r1) & 15) + 1); break;
    case HJIT_OP_STMG: is_store = true; len = 8 * (((in.imm - in.r1) & 15) + 1); break;
    case HJIT_OP_LMG:                   len = 8 * (((in.imm - in.r1) & 15) + 1); break;
    /* Stage 12 */
    case HJIT_OP_ICM:   len = (in.imm & 15) ? __builtin_popcount( in.imm & 15 ) : 1; break;
    case HJIT_OP_CHHSI: case HJIT_OP_CLHHSI:    len = 2; break;
    case HJIT_OP_CHSI:  case HJIT_OP_CLFHSI:    len = 4; break;
    case HJIT_OP_CGHSI: case HJIT_OP_CLGHSI:    len = 8; break;
    case HJIT_OP_LAM:                   len = 4 * (((in.imm - in.r1) & 15) + 1); break;
    case HJIT_OP_STAM: is_store = true; len = 4 * (((in.imm - in.r1) & 15) + 1); break;
    default:
    {
        const Alu u = alu_info( in.op );        /* stage 7 (others: L, */
        if (u.kind != K_NONE)                   /* C, A ... 4 bytes)   */
        {
            len      = u.opw;
            is_store = u.kind == K_STORE || u.kind == K_STOREH || u.kind == K_STOREI;
        }
        break;
    }
    }
}

/*-------------------------------------------------------------------*/
/* HERCULES_JIT_SLOWWHY: classify an inline fallback. Called from    */
/* the fallback stub before the handler, so regs still holds the     */
/* state the inline code saw. Repeats the checks of emit_inline_mem / */
/* emit_ss / emit_tlb in their order; the first that fails counts.   */
/* p1 = op | r1 << 8 | x2 << 16 | b2 << 24 | (U16) imm << 32 |       */
/*      kind << 48 (0 other, 1 emit_inline_mem, 2 emit_ss);          */
/* p2 = (U32) disp | bytes[1] << 32.                                 */
/*-------------------------------------------------------------------*/
int slow_tlb_why( const HJIT_LAYOUT& L, const unsigned char* regs,
                  int b, int x, int32_t disp, int len, bool is_store,
                  uint8_t acc )
{
    auto U64 = [&]( size_t off ) { uint64_t v; std::memcpy( &v, regs + off, 8 ); return v; };
    auto U32 = [&]( size_t off ) { uint32_t v; std::memcpy( &v, regs + off, 4 ); return v; };
    auto I32 = [&]( size_t off ) { int32_t  v; std::memcpy( &v, regs + off, 4 ); return v; };
    auto U8  = [&]( size_t off ) { return regs[ off ]; };

    uint64_t ea = (uint64_t)(int64_t) disp;
    if (x) ea += U64( L.off_gr + 8 * x );
    if (b) ea += U64( L.off_gr + 8 * b );
    ea &= U64( L.off_amask );

    if (len > 1 && (ea & HJIT_Z_PAGE_BYTEMASK) > (uint64_t)(HJIT_Z_PAGE_BYTEMASK + 1 - len))
        return HJIT_SWHY_CROSS;

    const int64_t crn = I32( L.off_aea_ar + 4 * (5 + b) );
    if (!crn)
        return HJIT_SWHY_ALET;

    const size_t ix = (ea >> HJIT_Z_TLB_SHIFT) & HJIT_Z_TLB_MASK;
    if (U64( L.off_cr + 8 + 8 * crn ) != U64( L.off_tlb_asd + 8 * ix )
     && !(U8( L.off_tlb_common + ix ) & U8( L.off_aea_common + 1 + crn )))
        return HJIT_SWHY_ASD;

    const uint8_t pkey = U8( L.off_pkey );
    if (pkey && U8( L.off_tlb_skey + ix ) != pkey
     && (is_store || !U8( L.off_tlb_fetchok + ix )))
        return HJIT_SWHY_KEY;

    if (((ea & HJIT_Z_TLBID_PAGEMASK) | U32( L.off_tlbid )) != U64( L.off_tlb_vaddr + 8 * ix ))
        return HJIT_SWHY_MISS;

    const uint8_t have = U8( L.off_tlb_acc + ix );
    if (!(have & acc))
    {
        if (acc != HJIT_ACC_READ && ea < HJIT_Z_PSA_SIZE)
            return HJIT_SWHY_ACCLAP;
        if (have & HJIT_ACC_CHECK)
            return HJIT_SWHY_ACCCHK;
        const unsigned char* sk;
        std::memcpy( &sk, regs + L.off_tlb_storkey + sizeof( sk ) * ix, sizeof( sk ));
        if (sk && !(*sk & HJIT_SKEY_CHANGE))
            return HJIT_SWHY_ACCCLEAN;
        return HJIT_SWHY_ACC;
    }

    return -1;                  /* this operand would have hit */
}

void hjit_slow_why( HJIT_CTX* ctx, const unsigned char* regs,
                    uint64_t p1, uint64_t p2 )
{
    const HJIT_LAYOUT& L = backend( ctx )->layout;
    HJIT_INLINE in = {};
    in.op       = (uint8_t)  p1;
    in.r1       = (uint8_t) (p1 >> 8);
    in.x2       = (uint8_t) (p1 >> 16);
    in.b2       = (uint8_t) (p1 >> 24);
    in.imm      = (int16_t) (p1 >> 32);
    in.disp     = (int32_t) (uint32_t) p2;
    in.bytes[1] = (uint8_t) (p2 >> 32);
    const int kind = (int)(p1 >> 48) & 0xFF;
    int why = HJIT_SWHY_REG;

    if (kind == 1)
    {
        int  len;
        bool is_store;
        mem_info( in, len, is_store );
        const uint8_t acc = is_store ? HJIT_ACC_WRITE : HJIT_ACC_READ;
        why = slow_tlb_why( L, regs, in.b2, in.x2, in.disp, len, is_store, acc );
    }
    else if (kind == 2)
    {   /* as emit_ss: XC of one address = operand 1 only; else 2, 1 */
        const int  len    = in.bytes[1] + 1;
        const int  b1     = in.r1;
        const int  d1     = in.imm & 0xFFF;
        const bool st1    = in.op != HJIT_OP_CLC;
        const uint8_t wr  = len > 1 ? HJIT_ACC_CHECK : HJIT_ACC_WRITE;
        why = -1;
        if (!(in.op == HJIT_OP_XC && b1 == in.b2 && d1 == in.disp))
            why = slow_tlb_why( L, regs, in.b2, 0, in.disp, len, false, HJIT_ACC_READ );
        if (why < 0)
            why = slow_tlb_why( L, regs, b1, 0, d1, len, st1, st1 ? wr : HJIT_ACC_READ );
    }
    if (why < 0)
        why = HJIT_SWHY_OTHER;
    ctx->stats.slow_why[ why ]++;
}

void emit_inline_mem( x86::Assembler& a, const HJIT_LAYOUT& L,
                      const HJIT_INLINE& in, Label slow, ColdList& cold )
{
    const x86::Gp EA   = x86::rax;

    /* Operand length and kind of access (as the handler's MADDR) */
    int  len;
    bool is_store;
    mem_info( in, len, is_store );


    auto R = [&]( size_t off ) { return (int32_t) off; };

    /* Effective address */
    a.mov( EA, Imm( (int64_t) in.disp ));
    if (in.x2)
        a.add( EA, x86::qword_ptr( REGS, R( L.off_gr + 8 * GRREC( in.x2 ) )));
    if (in.b2)
        a.add( EA, x86::qword_ptr( REGS, R( L.off_gr + 8 * GRREC( in.b2 ) )));
    a.and_( EA, x86::qword_ptr( REGS, R( L.off_amask )));

    /* LAM / STAM: FW_CHECK (specification exception: the handler) */
    if (in.op == HJIT_OP_LAM || in.op == HJIT_OP_STAM)
    {
        a.test( x86::al, 3 );
        a.jnz ( slow );
    }

    /* Crosses a page? (a single byte never does) */
    if (len > 1)
    {
        a.mov( x86::ecx, x86::eax );
        a.and_( x86::ecx, HJIT_Z_PAGE_BYTEMASK );
        a.cmp( x86::ecx, HJIT_Z_PAGE_BYTEMASK + 1 - len );
        a.ja( slow );
    }

    emit_tlb( a, L, 5 + in.b2, is_store, slow );

    /* The access itself (guest storage is big-endian) */
    switch (in.op)
    {
    case HJIT_OP_L:
        a.mov( x86::ecx, x86::dword_ptr( EA ));
        a.bswap( x86::ecx );
        a.mov( x86::dword_ptr( REGS, R( L.off_gr_l + 8 * GRREC( in.r1 ) )), x86::ecx );
        break;
    case HJIT_OP_ST:
        a.mov( x86::ecx, x86::dword_ptr( REGS, R( L.off_gr_l + 8 * GRREC( in.r1 ) )));
        a.bswap( x86::ecx );
        a.mov( x86::dword_ptr( EA ), x86::ecx );
        break;
    case HJIT_OP_LG:
        a.mov( x86::rcx, x86::qword_ptr( EA ));
        a.bswap( x86::rcx );
        a.mov( x86::qword_ptr( REGS, R( L.off_gr + 8 * GRREC( in.r1 ) )), x86::rcx );
        break;
    case HJIT_OP_STG:
        a.mov( x86::rcx, x86::qword_ptr( REGS, R( L.off_gr + 8 * GRREC( in.r1 ) )));
        a.bswap( x86::rcx );
        a.mov( x86::qword_ptr( EA ), x86::rcx );
        break;
    default:
    {
        const Alu u = alu_info( in.op );
        if (u.kind != K_NONE)
            emit_alu( a, L, in, u, slow, cold );
        else
            emit_mem_op( a, L, in, slow, cold );
        break;
    }
    }
    /* (INST_UPDATE_PSW: lazily, see the top of this file) */
}

/*-------------------------------------------------------------------*/
/* Stage 10: AVX2 vectors for MVC / CLC / XC (host check once; the   */
/* environment variable HERCULES_JIT_NOAVX=1 forces the 8/4/2/1-byte */
/* path, to test it on an AVX2 host)                                 */
/*-------------------------------------------------------------------*/
static bool vec_ok()
{
    static const bool ok = CpuInfo::host().features().x86().has_avx2()
                        && !std::getenv( "HERCULES_JIT_NOAVX" );
    return ok;
}

/* Split len bytes into non-overlapping pieces, left to right */
struct SsChunk { int off, w; };
static std::vector< SsChunk > ss_chunks( int len, bool vec )
{
    static const int sizes[] = { 32, 16, 8, 4, 2, 1 };
    std::vector< SsChunk > v;
    int off = 0;
    while (off < len)
        for (int w : sizes)
            if (w <= len - off && (vec || w <= 8))
            {
                v.push_back( { off, w } );
                off += w;
                break;
            }
    return v;
}

/*-------------------------------------------------------------------*/
/* Stage 10: inline MVC / CLC / XC (SS-a, z/Architecture).           */
/*                                                                   */
/* Mirrors, for the case where neither operand crosses a page and    */
/* both hit the TLB, the handlers (general1.c, vstore.h):            */
/*   SS_L: ea = (d + GR_G(b)) & psw.amask, b = 0: d; len = l + 1     */
/*   PER_ZEROADDR_XCHECK2: nothing when PER is off; TXFC_INSTR_CHECK:*/
/*   nothing outside a constrained transaction (txf_tnd == 0 here)   */
/*   MVC  move_chars: MADDRL op2 READ, op1 WRITE_SKP, concpy, then   */
/*        *sk1 |= REF|CHANGE. concpy copies left to right, 8 bytes   */
/*        at a time only when |dst - src| > 7, else byte by byte:    */
/*        the result is always that of a byte-serial copy (MVC       */
/*        1(n,R),0(R) propagates the first byte).                    */
/*   CLC  MADDRL op1, op2 READ; cc = memcmp: 0 equal, 1 op1 low, 2   */
/*   XC   MADDRL op1 WRITE_SKP, op2 READ; same host address: memset  */
/*        0, cc 0; else byte by byte *d++ ^= *s++, cc 1 if any       */
/*        result byte != 0; then the key's REF|CHANGE bits.          */
/* Operand 1 of MVC/XC: length 1 is a plain ACCTYPE_WRITE access   */
/* (MADDR, no key update after); longer ones test the TLB like       */
/* WRITE_SKP (ACC_CHECK) and then need the key's REF and CHANGE bits */
/* already on where the handler ORs them (MVC: the byte              */
/* tlb.storkey[ix]; XC, or_storage_key_by_ptr: both bytes of the     */
/* page when the keys are 2K), so that OR would change nothing; if   */
/* not, the handler runs (and sets them, so the next time is inline).*/
/* The copy runs                                                     */
/* in pieces of 32/16 (AVX2) and 8/4/2/1 bytes, left to right; each  */
/* piece is read before it is written, which equals a byte-serial    */
/* copy unless 0 < dst - src < len: that overlap (cold) fills with   */
/* the byte at src when dst == src + 1 (MVC 1(n,R),0(R), what a      */
/* byte-serial copy gives), else uses rep movsb (byte-serial by      */
/* definition). XC with an overlap other than the                    */
/* same address goes to the handler.                                 */
/* Any check that fails jumps to 'slow' with nothing changed.        */
/* Clobbers rax rcx rdx rsi rdi r8 r9, xmm/ymm 0-1.                  */
/*-------------------------------------------------------------------*/
void emit_ss( x86::Assembler& a, const HJIT_LAYOUT& L,
              const HJIT_INLINE& in, Label slow, ColdList& cold )
{
    const x86::Gp P1  = x86::rax;       /* operand 1 host address  */
    const x86::Gp P2  = x86::r8;        /* operand 2 host address  */
    const x86::Gp ACC = x86::r9;        /* XC: OR of result pieces */
    const int  len  = in.bytes[1] + 1;
    const int  b1   = in.r1;
    const int  d1   = in.imm;
    const bool same = b1 == in.b2 && d1 == in.disp;
    const bool st1  = in.op != HJIT_OP_CLC;
    const auto pieces = ss_chunks( len, vec_ok() );
    bool ymm = false;
    for (const SsChunk& c : pieces)
        ymm |= c.w == 32;
    auto R  = [&]( size_t off ) { return (int32_t) off; };
    auto CC = x86::byte_ptr( REGS, R( L.off_cc ));
    auto V  = [&]( int i, int w ) { return w == 32 ? x86::ymm( i ) : x86::xmm( i ); };
    auto GPw = [&]( x86::Gp r, int w )  /* rcx -> cl/cx/ecx/rcx */
    {
        return w == 1 ? r.r8() : w == 2 ? r.r16() : w == 4 ? r.r32() : r.r64();
    };

    /* Operand 1 access of MVC/XC (see above) */
    const uint8_t wr_acc = len > 1 ? HJIT_ACC_CHECK : HJIT_ACC_WRITE;

    /* After emit_tlb (rdx = TLB index): REF|CHANGE already on in the */
    /* key byte(s) the handler would OR, else -> slow                 */
    auto key_rc = [&]( bool both )
    {
        a.mov( x86::rcx, x86::qword_ptr( REGS, x86::rdx, 3, R( L.off_tlb_storkey )));
        if (both && L.skey_pair)
        {   /* (storkeys is 4K-aligned: the pair is at ptr & ~1) */
            a.and_ ( x86::rcx, -2 );
            a.movzx( x86::ecx, x86::word_ptr( x86::rcx ));
            a.and_ ( x86::ecx, HJIT_SKEY_RC * 0x0101 );
            a.cmp  ( x86::ecx, HJIT_SKEY_RC * 0x0101 );
        }
        else
        {
            a.movzx( x86::ecx, x86::byte_ptr( x86::rcx ));
            a.and_ ( x86::ecx, HJIT_SKEY_RC );
            a.cmp  ( x86::ecx, HJIT_SKEY_RC );
        }
        a.jne( slow );
    };

    /* Effective address into rax, page crossing -> slow */
    auto ea = [&]( int b, int32_t d )
    {
        a.mov( x86::eax, Imm( d ));
        if (b)
            a.add( x86::rax, x86::qword_ptr( REGS, R( L.off_gr + 8 * GRREC( b ) )));
        a.and_( x86::rax, x86::qword_ptr( REGS, R( L.off_amask )));
        if (len > 1)
        {
            a.mov( x86::ecx, x86::eax );
            a.and_( x86::ecx, HJIT_Z_PAGE_BYTEMASK );
            a.cmp( x86::ecx, HJIT_Z_PAGE_BYTEMASK + 1 - len );
            a.ja( slow );
        }
    };

    /* XC d(l,b),d(b) (the usual way to clear storage): one address. */
    /* Its write hit implies the read hit (same entry: acc has READ, */
    /* the key test passes for both).                                */
    if (in.op == HJIT_OP_XC && same)
    {
        ea( b1, d1 );
        emit_tlb( a, L, 5 + b1, true, slow, wr_acc );
        if (len > 1)
            key_rc( true );
        a.xor_( x86::ecx, x86::ecx );
        if (vec_ok() && len >= 16)
            a.vpxor( x86::xmm0, x86::xmm0, x86::xmm0 );
        for (const SsChunk& c : pieces)
        {
            if (c.w >= 16) a.vmovdqu( x86::ptr( P1, c.off ), V( 0, c.w ));
            else           a.mov( x86::ptr( P1, c.off, c.w ), GPw( x86::rcx, c.w ));
        }
        if (ymm)
            a.vzeroupper();
        if (!cc_skip)
            a.mov( CC, 0 );
        return;
    }

    /* Operand 2 (read), then operand 1 */
    ea( in.b2, in.disp );
    emit_tlb( a, L, 5 + in.b2, false, slow );
    a.mov( P2, P1 );
    ea( b1, d1 );
    emit_tlb( a, L, 5 + b1, st1, slow, st1 ? wr_acc : 0 );
    if (st1 && len > 1)
        key_rc( in.op == HJIT_OP_XC );

    switch (in.op)
    {
    case HJIT_OP_MVC:
    {
        if (len > 1)
        {   /* 0 < dst - src < len: byte-serial copy (cold) */
            Label serial = a.new_label(), done = a.new_label();
            a.mov( x86::rcx, P1 );
            a.sub( x86::rcx, P2 );
            a.dec( x86::rcx );
            a.cmp( x86::rcx, len - 1 );
            a.jb ( serial );
            for (const SsChunk& c : pieces)
            {
                if (c.w >= 16)
                {
                    a.vmovdqu( V( 0, c.w ), x86::ptr( P2, c.off ));
                    a.vmovdqu( x86::ptr( P1, c.off ), V( 0, c.w ));
                }
                else
                {
                    a.mov( GPw( x86::rcx, c.w ), x86::ptr( P2, c.off, c.w ));
                    a.mov( x86::ptr( P1, c.off, c.w ), GPw( x86::rcx, c.w ));
                }
            }
            if (ymm)
                a.vzeroupper();
            a.bind( done );
            cold.push_back( [&a, serial, done, len, pieces, ymm, V, GPw]
            {
                /* rcx = dst - src - 1. dst == src + 1 (MVC 1(n,R),0(R)) */
                /* propagates the byte at src: fill with it              */
                Label movsb = a.new_label();
                a.bind( serial );
                a.test( x86::rcx, x86::rcx );
                a.jnz ( movsb );
                a.movzx( x86::ecx, x86::byte_ptr( x86::r8 ));
                bool vec = false, gp = false;
                for (const SsChunk& c : pieces)
                    (c.w >= 16 ? vec : gp) = true;
                if (vec)
                {
                    a.vmovd( x86::xmm0, x86::ecx );
                    a.vpbroadcastb( ymm ? x86::ymm0 : x86::xmm0, x86::xmm0 );
                }
                if (gp)
                {
                    a.mov ( x86::rdx, Imm( (int64_t) 0x0101010101010101LL ));
                    a.imul( x86::rcx, x86::rdx );
                }
                for (const SsChunk& c : pieces)
                {
                    if (c.w >= 16) a.vmovdqu( x86::ptr( x86::rax, c.off ), V( 0, c.w ));
                    else           a.mov( x86::ptr( x86::rax, c.off, c.w ), GPw( x86::rcx, c.w ));
                }
                if (ymm)
                    a.vzeroupper();
                a.jmp( done );
                a.bind( movsb );
                a.mov( x86::rdi, x86::rax );
                a.mov( x86::rsi, x86::r8 );
                a.mov( x86::ecx, len );
                static const uint8_t rep_movsb[] = { 0xF3, 0xA4 };
                a.embed( rep_movsb, sizeof( rep_movsb ));
                a.jmp( done );
            });
        }
        else
        {
            a.mov( x86::cl, x86::byte_ptr( P2 ));
            a.mov( x86::byte_ptr( P1 ), x86::cl );
        }
        break;
    }

    case HJIT_OP_XC:
    {
        if (len > 1)
        {   /* 0 < |dst - src| < len -> handler (byte-serial xor) */
            Label ok = a.new_label();
            a.mov ( x86::rcx, P1 );
            a.sub ( x86::rcx, P2 );
            a.jz  ( ok );
            a.add ( x86::rcx, len - 1 );
            a.cmp ( x86::rcx, 2 * len - 2 );
            a.jbe ( slow );
            a.bind( ok );
        }
        const bool cc = !cc_skip;
        bool vacc = false, gacc = false;
        if (cc)
            for (const SsChunk& c : pieces)
                (c.w >= 16 ? vacc : gacc) = true;
        if (gacc) a.xor_( x86::r9d, x86::r9d );
        if (vacc) a.vpxor( x86::xmm1, x86::xmm1, x86::xmm1 );
        for (const SsChunk& c : pieces)
        {
            if (c.w >= 16)
            {
                a.vmovdqu( V( 0, c.w ), x86::ptr( P2, c.off ));
                a.vpxor  ( V( 0, c.w ), V( 0, c.w ), x86::ptr( P1, c.off ));
                a.vmovdqu( x86::ptr( P1, c.off ), V( 0, c.w ));
                if (cc)
                    a.vpor( V( 1, c.w ), V( 1, c.w ), V( 0, c.w ));
            }
            else
            {
                const x86::Gp t = GPw( x86::rcx, c.w );
                if (c.w < 4) a.movzx( x86::ecx, x86::ptr( P2, c.off, c.w ));
                else         a.mov  ( t, x86::ptr( P2, c.off, c.w ));
                a.xor_( t, x86::ptr( P1, c.off, c.w ));
                a.mov ( x86::ptr( P1, c.off, c.w ), t );
                if (cc)
                    a.or_( ACC, x86::rcx );     /* (rcx zero-extended) */
            }
        }
        if (cc)
        {   /* cc = any result byte != 0 */
            if (vacc && gacc)
            {
                a.vptest( V( 1, ymm ? 32 : 16 ), V( 1, ymm ? 32 : 16 ));
                a.setnz ( x86::cl );
                a.test  ( ACC, ACC );
                a.setnz ( x86::dl );
                a.or_   ( x86::cl, x86::dl );
            }
            else if (vacc)
            {
                a.vptest( V( 1, ymm ? 32 : 16 ), V( 1, ymm ? 32 : 16 ));
                a.setnz ( x86::cl );
            }
            else
            {
                a.test  ( ACC, ACC );
                a.setnz ( x86::cl );
            }
            a.mov( CC, x86::cl );
        }
        if (ymm)
            a.vzeroupper();
        break;
    }

    case HJIT_OP_CLC:
    {
        /* Pieces compared as big-endian unsigned numbers; the first  */
        /* unequal one decides (the flags of its cmp go to emit_cc).  */
        Label fin = a.new_label();
        for (size_t i = 0; i < pieces.size(); i++)
        {
            const SsChunk c = pieces[i];
            const bool last = i + 1 == pieces.size();
            if (c.w >= 16)
            {   /* equal -> mask all ones; else first differing byte */
                Label diff = a.new_label();
                a.vmovdqu  ( V( 0, c.w ), x86::ptr( P1, c.off ));
                a.vpcmpeqb ( V( 0, c.w ), V( 0, c.w ), x86::ptr( P2, c.off ));
                a.vpmovmskb( x86::ecx, V( 0, c.w ));
                a.cmp      ( x86::ecx, c.w == 32 ? -1 : 0xFFFF );
                a.jne      ( diff );        /* (equal: ZF=1 CF=0) */
                cold.push_back( [&a, diff, fin, off = c.off]
                {
                    a.bind( diff );
                    a.not_ ( x86::ecx );
                    a.bsf  ( x86::ecx, x86::ecx );
                    a.movzx( x86::edx, x86::byte_ptr( x86::r8,  x86::rcx, 0, off ));
                    a.movzx( x86::ecx, x86::byte_ptr( x86::rax, x86::rcx, 0, off ));
                    a.cmp  ( x86::ecx, x86::edx );
                    a.jmp  ( fin );
                });
            }
            else
            {
                const x86::Gp t1 = c.w == 8 ? x86::rcx : x86::ecx;
                const x86::Gp t2 = c.w == 8 ? x86::rdx : x86::edx;
                if (c.w < 4)
                {
                    a.movzx( x86::ecx, x86::ptr( P1, c.off, c.w ));
                    a.movzx( x86::edx, x86::ptr( P2, c.off, c.w ));
                    if (c.w == 2) { a.rol( x86::cx, 8 ); a.rol( x86::dx, 8 ); }
                }
                else
                {
                    a.mov  ( t1, x86::ptr( P1, c.off, c.w ));
                    a.mov  ( t2, x86::ptr( P2, c.off, c.w ));
                    a.bswap( t1 );
                    a.bswap( t2 );
                }
                a.cmp( t1, t2 );
                if (!last)
                    a.jne( fin );
            }
        }
        a.bind( fin );
        if (ymm)
            a.vzeroupper();             /* (keeps the flags) */
        emit_cc( a, L, false );
        break;
    }
    }
}

/*-------------------------------------------------------------------*/
/* psw.cc = (a < b) ? 1 : (a > b) ? 2 : 0, from the flags of the     */
/* preceding cmp/test. Clobbers al, cl.                              */
/*-------------------------------------------------------------------*/
void emit_cc( x86::Assembler& a, const HJIT_LAYOUT& L, bool is_signed )
{
    if (cc_skip)
        return;
    if (is_signed) { a.setl( x86::al ); a.setg( x86::cl ); }
    else           { a.setb( x86::al ); a.seta( x86::cl ); }
    a.add( x86::cl, x86::cl );
    a.or_( x86::al, x86::cl );
    a.mov( x86::byte_ptr( REGS, (int32_t) L.off_cc ), x86::al );
}

/*-------------------------------------------------------------------*/
/* Stage 4: inline register ops (z/Arch; PER already known off).     */
/* Mirrors the handlers in general1.c / esame.c:                     */
/*   LR   GR_L(r1) = GR_L(r2)                                        */
/*   LTR  same, cc = signed sign of result                           */
/*   CR   cc = signed compare GR_L(r1) : GR_L(r2)                    */
/*   CLR  cc = unsigned compare                                      */
/*   AR   32-bit signed add, cc from result, cc 3 on overflow; if    */
/*        the FO program-mask bit is on, overflow -> handler (pgm chk)*/
/*   LA   SET_GR_A( r1, ea ): GR_G if psw.amode64, else GR_L         */
/*   LHI  GR_L(r1) = (S16) i2      LGHI  GR_G(r1) = (S16) i2         */
/*   AHI  like AR with (S16) i2    CHI   signed compare with (S16)i2 */
/* RR ops: ip += 2, ilc = 2; RX/RI ops: ip += 4, ilc = 4.            */
/* Nothing is stored before the last check that can go to 'slow'.    */
/*-------------------------------------------------------------------*/
void emit_inline_reg( x86::Assembler& a, const HJIT_LAYOUT& L,
                      const HJIT_INLINE& in, Label slow, ColdList& cold )
{
    auto GRL = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r ) )); };
    auto GRG = [&]( int r ) { return x86::qword_ptr( REGS, (int32_t)( L.off_gr   + 8 * GRREC( r ) )); };
    const int r1 = in.r1, r2 = in.x2;

    switch (in.op)
    {
    case HJIT_OP_LR:
        a.mov( x86::eax, GRL( r2 ));
        a.mov( GRL( r1 ), x86::eax );
        break;
    case HJIT_OP_LTR:
        a.mov( x86::eax, GRL( r2 ));
        a.mov( GRL( r1 ), x86::eax );
        a.test( x86::eax, x86::eax );
        emit_cc( a, L, true );
        break;
    case HJIT_OP_CR:
    case HJIT_OP_CLR:
        if (cc_skip)
            break;
        a.mov( x86::eax, GRL( r1 ));
        a.cmp( x86::eax, GRL( r2 ));
        emit_cc( a, L, in.op == HJIT_OP_CR );
        break;
    case HJIT_OP_AR:
    case HJIT_OP_AHI:
    {
        /* add_signed: cc 3 on overflow, else sign of the result;    */
        /* overflow with the FO program-mask bit on -> handler       */
        /* (program check)                                           */
        Label ovf = a.new_label(), done = a.new_label();
        a.mov( x86::edx, GRL( r1 ));
        if (in.op == HJIT_OP_AR) a.add( x86::edx, GRL( r2 ));
        else                     a.add( x86::edx, Imm( in.imm ));
        a.jo( ovf );
        a.mov( GRL( r1 ), x86::edx );
        a.test( x86::edx, x86::edx );
        emit_cc( a, L, true );
        a.bind( done );
        cold.push_back( [&a, &L, ovf, done, slow, r1, skip = cc_skip]
        {
            a.bind( ovf );      /* (rare: out of the hot path) */
            a.test( x86::byte_ptr( REGS, (int32_t) L.off_progmask ), Imm( L.fo_mask ));
            a.jnz( slow );
            a.mov( x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r1 ) )), x86::edx );
            if (!skip)
                a.mov( x86::byte_ptr( REGS, (int32_t) L.off_cc ), 3 );
            a.jmp( done );
        });
        break;
    }
    case HJIT_OP_CHI:
        if (cc_skip)
            break;
        a.cmp( GRL( r1 ), Imm( in.imm ));
        emit_cc( a, L, true );
        break;
    case HJIT_OP_LHI:
        a.mov( GRL( r1 ), Imm( in.imm ));
        break;
    case HJIT_OP_LGHI:
        a.mov( GRG( r1 ), Imm( in.imm ));   /* imm32 sign-extended */
        break;
    case HJIT_OP_LA:
    {
        Label l32 = a.new_label(), done = a.new_label();
        a.mov( x86::rax, Imm( (int64_t) in.disp ));
        if (in.x2) a.add( x86::rax, GRG( in.x2 ));
        if (in.b2) a.add( x86::rax, GRG( in.b2 ));
        a.and_( x86::rax, x86::qword_ptr( REGS, (int32_t) L.off_amask ));
        a.test( x86::byte_ptr( REGS, (int32_t) L.off_amode64 ), Imm( L.amode64_mask ));
        a.jz( l32 );
        a.mov( GRG( r1 ), x86::rax );
        a.jmp( done );
        a.bind( l32 );
        a.mov( GRL( r1 ), x86::eax );
        a.bind( done );
        break;
    }
    case HJIT_OP_SRLG: case HJIT_OP_SLLG: case HJIT_OP_SRAG:
    case HJIT_OP_SLL:  case HJIT_OP_SRL:
        emit_shift( a, L, in );
        break;
    case HJIT_OP_RXSBG:
        emit_rxsbg( a, L, in );
        break;

    /* Stage 12 ---------------------------------------------------- */
    /* TMLH TMLL TMHH TMHL (general2.c, esame.c): h1 = halfword & i2; */
    /* cc 0 if h1 == 0, 3 if h1 == i2, else 1 / 2 as the leftmost    */
    /* selected bit is 0 / 1                                         */
    case HJIT_OP_TMX:
    {
        if (cc_skip)
            break;
        const uint16_t i2 = (uint16_t) in.imm;
        auto CC = x86::byte_ptr( REGS, (int32_t) L.off_cc );
        if (i2 == 0)
        {
            a.mov( CC, 0 );
            break;
        }
        uint16_t h2 = 0x8000;
        while (!(h2 & i2))
            h2 >>= 1;
        a.movzx( x86::ecx, x86::word_ptr( REGS, (int32_t)( L.off_gr + 8 * GRREC( r1 ) + in.disp )));
        a.and_ ( x86::ecx, i2 );
        a.xor_ ( x86::edx, x86::edx );
        a.test ( x86::ecx, h2 );
        a.setnz( x86::dl );
        a.inc  ( x86::edx );                /* 1: leftmost 0, 2: 1 */
        a.test ( x86::ecx, x86::ecx );
        a.cmovz( x86::edx, x86::ecx );      /* 0: none */
        a.mov  ( x86::eax, 3 );
        a.cmp  ( x86::ecx, i2 );
        a.cmove( x86::edx, x86::eax );      /* 3: all */
        a.mov  ( CC, x86::dl );
        break;
    }
    /* NIxx / OIxx (esame.c): halfword op= i2, cc = result != 0;     */
    /* IIxx: halfword = i2; LLIxx: GR_G = i2 in that halfword        */
    case HJIT_OP_NIX:
    case HJIT_OP_OIX:
    {
        auto H = x86::word_ptr( REGS, (int32_t)( L.off_gr + 8 * GRREC( r1 ) + in.disp ));
        if (in.op == HJIT_OP_NIX) a.and_( H, Imm( (int16_t) in.imm ));
        else                      a.or_ ( H, Imm( (int16_t) in.imm ));
        if (!cc_skip)
        {
            a.setnz( x86::cl );
            a.mov  ( x86::byte_ptr( REGS, (int32_t) L.off_cc ), x86::cl );
        }
        break;
    }
    case HJIT_OP_IIX:
        a.mov( x86::word_ptr( REGS, (int32_t)( L.off_gr + 8 * GRREC( r1 ) + in.disp )),
               Imm( (int16_t) in.imm ));
        break;
    case HJIT_OP_LLIX:
        a.mov( x86::rax, Imm( (int64_t)( (uint64_t)(uint16_t) in.imm << (8 * in.disp) )));
        a.mov( GRG( r1 ), x86::rax );
        break;
    /* SRDL (general2.c): the pair r1:r1+1 (r1 even) shifted right   */
    /* logically by n = (d2 + GR(b2)) & 63; SRA: GR_L(r1) shifted    */
    /* right arithmetically (n > 30: sign fill; a 64-bit sar of the  */
    /* sign-extended value does that), cc = sign of the result       */
    case HJIT_OP_SRDL:
    case HJIT_OP_SRA:
    {
        if (in.op == HJIT_OP_SRDL)
        {
            a.mov( x86::eax, GRL( r1 ));
            a.shl( x86::rax, 32 );
            a.mov( x86::edx, GRL( r1 + 1 ));
            a.or_( x86::rax, x86::rdx );
        }
        else
            a.movsxd( x86::rax, GRL( r1 ));
        const bool sra = in.op == HJIT_OP_SRA;
        if (in.b2)
        {
            a.mov( x86::rcx, GRG( in.b2 ));
            a.add( x86::rcx, Imm( in.disp ));
            if (sra) a.sar( x86::rax, x86::cl ); else a.shr( x86::rax, x86::cl );
        }
        else if (const int n = in.disp & 63)
        {
            if (sra) a.sar( x86::rax, n ); else a.shr( x86::rax, n );
        }
        if (sra)
        {
            a.mov ( GRL( r1 ), x86::eax );
            a.test( x86::eax, x86::eax );
            emit_cc( a, L, true );
        }
        else
        {
            a.mov( GRL( r1 + 1 ), x86::eax );
            a.shr( x86::rax, 32 );
            a.mov( GRL( r1 ), x86::eax );
        }
        break;
    }
    /* MLR (esame.c): r1:r1+1 = GR_L(r1+1) * GR_L(r2), unsigned      */
    case HJIT_OP_MLR:
        a.mov( x86::eax, GRL( r1 + 1 ));
        a.mul( GRL( r2 ));                  /* edx:eax */
        a.mov( GRL( r1 ), x86::edx );
        a.mov( GRL( r1 + 1 ), x86::eax );
        break;
    /* LOCR / LOCGR (general3.c): if m3 & (8 >> cc): r1 = r2         */
    case HJIT_OP_LOCR:
    case HJIT_OP_LOCGR:
    {
        int set = 0;                        /* bit cc: the cc values that load */
        for (int c = 0; c < 4; c++)
            if (in.imm & (8 >> c))
                set |= 1 << c;
        if (set == 0)
            break;
        Label skip = a.new_label();
        if (set != 15)
        {
            a.movzx( x86::eax, x86::byte_ptr( REGS, (int32_t) L.off_cc ));
            a.mov  ( x86::edx, set );
            a.bt   ( x86::edx, x86::eax );
            a.jnc  ( skip );
        }
        if (in.op == HJIT_OP_LOCGR) { a.mov( x86::rax, GRG( r2 )); a.mov( GRG( r1 ), x86::rax ); }
        else                        { a.mov( x86::eax, GRL( r2 )); a.mov( GRL( r1 ), x86::eax ); }
        a.bind( skip );
        break;
    }
    /* IPM (general1.c): GR_LHHCH(r1) = cc << 4 | program mask       */
    case HJIT_OP_IPM:
        a.movzx( x86::eax, x86::byte_ptr( REGS, (int32_t) L.off_cc ));
        a.shl  ( x86::eax, 4 );
        a.or_  ( x86::al, x86::byte_ptr( REGS, (int32_t) L.off_progmask ));
        a.mov  ( x86::byte_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r1 ) + 3 )), x86::al );
        break;
    /* CPYA / SAR (general1.c, general2.c): AR(r1) = AR(r2) / GR_L(r2), */
    /* then SET_AEA_AR                                               */
    case HJIT_OP_CPYA:
    case HJIT_OP_SAR:
        if (in.op == HJIT_OP_CPYA)
            a.mov( x86::ecx, x86::dword_ptr( REGS, (int32_t)( L.off_ar + 4 * r2 )));
        else
            a.mov( x86::ecx, GRL( r2 ));
        a.mov( x86::dword_ptr( REGS, (int32_t)( L.off_ar + 4 * r1 )), x86::ecx );
        emit_set_aea_ar( a, L, r1 );
        break;
    default:
    {
        const Alu u = alu_info( in.op );        /* stage 7 register ops */
        if (u.kind != K_NONE && !u.mem)
            emit_alu( a, L, in, u, slow, cold );
        else
            a.jmp( slow );  /* (not reached: decoder only sends the above) */
        return;
    }
    }
    /* (INST_UPDATE_PSW: lazily, see the top of this file) */
}

/*-------------------------------------------------------------------*/
/* Handler call: regs->ip = inst; handler( inst, regs ); then checks */
/* inline. Goes on only if the interpreter would go on sequentially: */
/* to 'branched' if the handler changed regs->ip, else to 'fail'.    */
/* One direct call per site: a single shared indirect 'call rax'    */
/* (tried before) is predicted badly and cost ~25% on handler-heavy  */
/* code. (asmjit makes 'call imm' rel32, or goes through an address  */
/* table if the target is too far away.)                             */
/*-------------------------------------------------------------------*/
void emit_call( x86::Assembler& a, const HJIT_LAYOUT& L, HJIT_CTX* ctx,
                HJIT_HANDLER handler, int ilc, int32_t inst_off, Label fail,
                Label branched, bool ip_stored, bool may_tbegin )
{
    (void) ctx;
    a.lea ( x86::rdi, x86::ptr( IP, inst_off ));
    if (!ip_stored)
        a.mov( x86::qword_ptr( REGS, (int32_t) L.off_ip ), x86::rdi );
    a.mov ( x86::rsi, REGS );
    a.lea ( NEXT, x86::ptr( IP, inst_off + ilc ));
    a.call( Imm( (uint64_t)(uintptr_t) handler ));
    a.cmp ( x86::qword_ptr( REGS, (int32_t) L.off_ip ), NEXT );
    a.jne ( branched );
    a.cmp ( NEXT, x86::qword_ptr( REGS, (int32_t) L.off_aie ));
    a.jae ( fail );
    /* Only TBEGIN/TBEGINC raise the transaction depth (transact.c:  */
    /* process_tbegin; TEND's increments are followed by an abort,    */
    /* which longjmps)                                                */
    if (may_tbegin && L.off_txf_tnd != HJIT_NO_OFFSET)
    {
        a.cmp( x86::byte_ptr( REGS, (int32_t) L.off_txf_tnd ), 0 );
        a.jne( fail );
    }
}

} // namespace

/* Shared glue for one context: 'enter' and the block lookup       */
/* (again after every hjit_flush: rt.reset frees all code)           */
static bool gen_glue( HJIT_CTX* ctx );

extern "C" HJIT_CTX* hjit_create( const HJIT_LAYOUT* layout )
{
    HJIT_CTX* ctx = static_cast<HJIT_CTX*>( std::calloc( 1, sizeof( HJIT_CTX )));
    if (!ctx)
        return nullptr;

    Backend* be = new (std::nothrow) Backend();
    if (!be)
    {
        std::free( ctx );
        return nullptr;
    }
    be->layout = *layout;
    ctx->priv  = be;
    {
        const char* sw = std::getenv( "HERCULES_JIT_SLOWWHY" );
        ctx->slowwhy = (sw && *sw && *sw != '0') ? 1 : 0;
        ctx->heat_decay = (uint64_t) 1 << HJIT_HEAT_DECAY_BITS;
    }
    if (!gen_glue( ctx ))
    {
        delete be;
        std::free( ctx );
        return nullptr;
    }
    return ctx;
}

/*-------------------------------------------------------------------*/
/* Shared glue (see the top of this file)                            */
/*-------------------------------------------------------------------*/
static int glue_unavailable( void*, int, HJIT_BLOCK ) { return 0; }

static bool gen_glue( HJIT_CTX* ctx )
{
    Backend*           be = backend( ctx );
    const HJIT_LAYOUT& L  = be->layout;

    ctx->enter = glue_unavailable;
    for (int i = 0; i < 3; i++)
        ctx->glue[i] = nullptr;

    FlagErrorHandler eh;
    CodeHolder       code;
    code.init( be->rt.environment(), be->rt.cpu_features() );
    code.set_error_handler( &eh );
    x86::Assembler a( &code );

    /* enter( regs, budget, block ). 6 pushes keep rsp = 8 mod 16,  */
    /* so it is 16-aligned inside the block (after 'call').         */
    Label enter = a.new_label(), out = a.new_label(), ret0 = a.new_label();
    a.bind( enter );
    a.push( x86::rbx );
    a.push( x86::rbp );
    a.push( x86::r12 );
    a.push( x86::r13 );
    a.push( x86::r14 );
    a.push( x86::r15 );
    a.mov ( REGS, x86::rdi );
    a.mov ( BUDGET, x86::esi );
    a.xor_( DONE, DONE );
    a.mov ( CTX, Imm( (uint64_t)(uintptr_t) ctx ));
    if (L.inline_ok)
    {
        /* PER on or an EXecuted instruction: return 0 (block dropped, */
        /* the interpreter takes over). In practice never true here:   */
        /* setting PER invalidates 'aie' and blocks only run while     */
        /* ip < aie; EX turns execflag off again before it returns.    */
        /* Inside the block both stay off: a handler turning PER on    */
        /* resets 'aie', which the call helper sees.                   */
        a.test( x86::byte_ptr( REGS, (int32_t) L.off_permode ), Imm( L.permode_mask ));
        a.jnz ( ret0 );
        a.test( x86::byte_ptr( REGS, (int32_t) L.off_execflag ), Imm( L.execflag_mask ));
        a.jnz ( ret0 );
    }
    a.call( x86::rdx );
    a.bind( out );
    a.pop ( x86::r15 );
    a.pop ( x86::r14 );
    a.pop ( x86::r13 );
    a.pop ( x86::r12 );
    a.pop ( x86::rbp );
    a.pop ( x86::rbx );
    a.ret ();
    a.bind( ret0 );
    a.xor_( x86::eax, x86::eax );
    a.jmp ( out );

    /* lookup (jumped to from a block, r13d = instructions done):   */
    /* regs->ip in the current instruction page (aip) and its slot  */
    /* (hjit_slot's hash) holds a compiled block for exactly that   */
    /* ip: go to its chain entry, which checks budget and ip < aie. */
    /* (A handler that branched out of the page has reset aie or    */
    /* aip: no match then.)                                         */
    static_assert( sizeof( HJIT_ENTRY ) == 32, "lookup: shl 5" );
    Label lookup = a.new_label(), miss = a.new_label();
    const int32_t tab = (int32_t) offsetof( HJIT_CTX, table );
    a.align( AlignMode::kCode, 16 );
    a.bind( lookup );
    a.mov ( x86::rax, x86::qword_ptr( REGS, (int32_t) L.off_ip ));
    a.mov ( x86::rcx, x86::rax );
    a.and_( x86::rcx, Imm( -4096 ));
    a.cmp ( x86::rcx, x86::qword_ptr( REGS, (int32_t) L.off_aip ));
    a.jne ( miss );
    a.mov ( x86::rcx, x86::rax );
    a.shr ( x86::rcx, 1 );
    a.mov ( x86::rdx, x86::rax );
    a.shr ( x86::rdx, 1 + HJIT_TABLE_BITS );
    a.xor_( x86::rcx, x86::rdx );
    a.and_( x86::ecx, HJIT_TABLE_SIZE - 1 );
    a.shl ( x86::rcx, 5 );
    a.cmp ( x86::rax, x86::qword_ptr( CTX, x86::rcx, 0, tab + (int32_t) offsetof( HJIT_ENTRY, ip )));
    a.jne ( miss );
    a.mov ( x86::rcx, x86::qword_ptr( CTX, x86::rcx, 0, tab + (int32_t) offsetof( HJIT_ENTRY, chain )));
    a.test( x86::rcx, x86::rcx );
    a.jz  ( miss );
    a.inc ( x86::qword_ptr( CTX, CTXOFF( stats.lookup_hits )));
    a.jmp ( x86::rcx );
    a.bind( miss );
    a.inc ( x86::qword_ptr( CTX, CTXOFF( stats.lookup_misses )));
    a.mov ( x86::eax, DONE );
    a.ret ();

    if (eh.failed)
        return false;
    void* base = nullptr;
    if (be->rt.add( &base, &code ) != Error::kOk)
        return false;
    unsigned char* b = static_cast<unsigned char*>( base );
    ctx->glue[0] = b + code.label_offset_from_base( lookup );
    ctx->enter = reinterpret_cast<int (*)( void*, int, HJIT_BLOCK )>(
                     b + code.label_offset_from_base( enter ));
    perfmap_add( base, code.code_size(), nullptr, 0 );
    return true;
}

/*-------------------------------------------------------------------*/
/* Point a slot's jmp at 'dest' (patching generated code).           */
/*-------------------------------------------------------------------*/
static bool patch_jmp( Backend* be, ExitSlot* x, const unsigned char* dest )
{
    JitAllocator::Span& span = x->owner->span;    /* (from compile time) */
    int64_t d = (int64_t)( dest - (x->owner->code + x->jmp_off + 5) );
    if (d != (int64_t)(int32_t) d)
        return false;           /* too far for rel32: stay unlinked */
    int32_t rel = (int32_t) d;
    return be->rt.allocator().write( span, x->jmp_off + 1, &rel, 4 ) == Error::kOk;
}

/*-------------------------------------------------------------------*/
/* Free a block's code after undoing every link into and out of it.  */
/*-------------------------------------------------------------------*/
static void free_block( HJIT_CTX* ctx, void* fn )
{
    Backend* be = backend( ctx );
    auto it = be->blocks.find( fn );
    if (it != be->blocks.end())
    {
        Block* b = it->second;

        /* Exits of other blocks that jump into b: back to their stubs */
        for (ExitSlot* x : b->incoming)
        {
            patch_jmp( be, x, x->owner->code + x->stub_off );
            x->linked = nullptr;
            ctx->stats.unlinks++;
        }
        /* b's own links: forget them in their targets' lists */
        for (int i = 0; i < b->nexits; i++)
        {
            ExitSlot* x = &b->exits[i];
            if (x->linked)
            {
                auto& v = x->linked->incoming;
                for (size_t j = 0; j < v.size(); j++)
                    if (v[j] == x) { v[j] = v.back(); v.pop_back(); break; }
            }
        }
        prof_fold_block( ctx, b );
        be->blocks.erase( it );
        delete b;
    }
    be->rt.release( fn );
    ctx->last_exit = nullptr;   /* (it might have pointed into b) */
}

extern "C" const void* hjit_chain_entry( HJIT_CTX* ctx, HJIT_BLOCK fn )
{
    Backend* be = backend( ctx );
    auto it = be->blocks.find( (void*) fn );
    return it == be->blocks.end() ? nullptr
                                  : it->second->code + it->second->chain_off;
}

extern "C" int hjit_prof_on( void ) { return prof_on() ? 1 : 0; }

extern "C" void hjit_prof_fold( HJIT_CTX* ctx )
{
    for (auto& kv : backend( ctx )->blocks)
        prof_fold_block( ctx, kv.second );
}

extern "C" int hjit_prof_calls( HJIT_CTX* ctx, uint32_t keys[], uint64_t counts[], int max )
{
    std::vector< std::pair<uint64_t, uint32_t> > v;
    for (auto& kv : backend( ctx )->op_calls)
        v.push_back( { kv.second, kv.first } );
    std::sort( v.begin(), v.end(), []( const auto& x, const auto& y ) { return x.first > y.first; } );
    int n = 0;
    for (; n < max && n < (int) v.size(); n++)
    {
        keys[n]   = v[n].second;
        counts[n] = v[n].first;
    }
    return n;
}

extern "C" void hjit_drop( HJIT_CTX* ctx, HJIT_ENTRY* e )
{
    if (e->fn)
    {
        free_block( ctx, (void*) e->fn );
        e->fn = nullptr;
    }
    e->chain = nullptr;
    e->hits  = 0;
    e->ninst = 0;
}

extern "C" void hjit_flush( HJIT_CTX* ctx )
{
    Backend* be = backend( ctx );
    for (auto& kv : be->blocks)
    {
        prof_fold_block( ctx, kv.second );
        delete kv.second;
    }
    be->blocks.clear();
    for (uint32_t i = 0; i < HJIT_TABLE_SIZE; i++)
        if (ctx->table[i].fn)
            be->rt.release( (void*) ctx->table[i].fn );

    std::memset( ctx->table, 0, sizeof( ctx->table ));
    std::memset( ctx->heat,  0, sizeof( ctx->heat  ));
    ctx->heat_clock = 0;
    ctx->last_exit  = nullptr;
    be->rt.reset( ResetPolicy::kHard );
    ctx->stats.flushes++;
    if (!gen_glue( ctx ))
        ctx->stats.failed++;    /* (enter is then a 'return 0' stub) */
}

/*-------------------------------------------------------------------*/
/* Block chaining. Design (idea as in QEMU's TCG "goto_tb", our own   */
/* implementation):                                                  */
/*  - An exit whose continuation is a constant guest address in the  */
/*    same page (inline branch taken; falling off the block's end)   */
/*    ends in a 5-byte 'jmp rel32' (its slot). Unlinked, it jumps to */
/*    a stub that stores the slot in ctx->last_exit and returns.     */
/*  - hjit_run, about to run the compiled block at regs->ip, calls   */
/*    hjit_link: if last_exit leads there, the slot's jmp is patched */
/*    to that block's chain entry. Next time no return to C at all.  */
/*  - Chain entry: registers are shared (REGS, DONE, BUDGET), so it  */
/*    only stops when DONE >= BUDGET (returning DONE: the loop still */
/*    checks interrupts every MAX_CPU_LOOPS) and loads IP.           */
/*  - Same page only: blocks are keyed by mainstor address, and a    */
/*    same-page branch target passed the runtime aip/aie checks.     */
/*  - Each block lists the slots linked to it; dropping a block      */
/*    resets them to their stubs before its code is freed.           */
/*  - All per CPU (one ctx per CPU thread): no locking needed.       */
/*-------------------------------------------------------------------*/
extern "C" void hjit_link( HJIT_CTX* ctx, HJIT_ENTRY* e )
{
    ExitSlot* x = static_cast<ExitSlot*>( ctx->last_exit );
    ctx->last_exit = nullptr;
    if (!x || !e->fn || x->linked || x->target != e->ip || !x->owner->can_patch)
        return;

    Backend* be = backend( ctx );
    auto it = be->blocks.find( (void*) e->fn );
    if (it == be->blocks.end() || it->second == x->owner)
        return;
    Block* dst = it->second;
    if (!patch_jmp( be, x, dst->code + dst->chain_off ))
        return;
    x->linked = dst;
    dst->incoming.push_back( x );
    ctx->stats.links++;
}

extern "C" void hjit_destroy( HJIT_CTX* ctx )
{
    if (!ctx)
        return;
    hjit_flush( ctx );
    delete backend( ctx );
    std::free( ctx );
}

extern "C" HJIT_BLOCK hjit_compile( HJIT_CTX* ctx, int n,
                                    unsigned char* const ips[],
                                    const uint16_t       raw[],
                                    const HJIT_HANDLER   handlers[],
                                    const unsigned char  ilc[],
                                    const HJIT_INLINE    inl[] )
{
    if (n < 1 || n > HJIT_MAX_BLOCK_INSTS)
        return nullptr;

    Backend*           be = backend( ctx );
    const HJIT_LAYOUT& L  = be->layout;

    /* All instructions in one page, below where aie can be: they are */
    /* addressed as [rbp + offset] (mainstor is contiguous only       */
    /* within a page). hjit_build only collects such blocks.         */
    const uintptr_t page    = (uintptr_t) ips[0] & ~(uintptr_t) HJIT_Z_PAGE_BYTEMASK;
    const uintptr_t pageend = page + HJIT_Z_PAGE_BYTEMASK + 1 - 5;    /* = aie */
    for (int k = 0; k < n; k++)
        if ((uintptr_t) ips[k] < page || (uintptr_t) ips[k] >= pageend
         || (k > 0 && ips[k] != ips[k-1] + ilc[k-1]))
        {
            ctx->stats.failed++;
            return nullptr;
        }
    const unsigned char* fall_off = ips[n-1] + ilc[n-1];
    auto off    = [&]( const unsigned char* p ) { return (int32_t)( p - ips[0] ); };
    auto inpage = [&]( const unsigned char* t )
    {   /* a target the interpreter would reach without instfetch,   */
        /* given aip == our page and aie valid                       */
        return (uintptr_t) t >= page && (uintptr_t) t < pageend;
    };

    bool is_inl[ HJIT_MAX_BLOCK_INSTS ];
    bool any_branch = false;
    for (int k = 0; k < n; k++)
    {
        is_inl[k] = L.inline_ok && inl && inl[k].op != HJIT_OP_CALL;
        if (is_inl[k] && (HJIT_OP_IS_BRANCH( inl[k].op ) || inl[k].op == HJIT_OP_LARL))
            any_branch = true;      /* (LARL: aiv must match too) */
    }
    /* May instruction k store (into this block's own code)? */
    auto may_store = [&]( int k )
    {
        if (!is_inl[k])
            return true;
        switch (inl[k].op)
        {
        case HJIT_OP_ST:  case HJIT_OP_STG: case HJIT_OP_STC: case HJIT_OP_STH:
        case HJIT_OP_MVI: case HJIT_OP_NI:  case HJIT_OP_OI:  case HJIT_OP_XI:
        case HJIT_OP_STM: case HJIT_OP_STMG: case HJIT_OP_STAM:
        case HJIT_OP_STY: case HJIT_OP_STFH:
        case HJIT_OP_MVC: case HJIT_OP_XC:
            return true;
        default:
        {
            const AluKind kd = alu_info( inl[k].op ).kind;
            return kd == K_STORE || kd == K_STOREH || kd == K_STOREI;
        }
        }
    };

    /*-------------------------------------------------------------*/
    /* Stage 9: condition-code liveness. cc_dead[k]: instruction k   */
    /* (inline) sets the cc, and a later register-only instruction   */
    /* of this block sets it again before anything can see it. Seen  */
    /* by: handler calls, branches and exits (the end of the block,  */
    /* a guard before an instruction after a store), cc readers      */
    /* (BRC, ALCGR...), and storage operands: their TLB miss or      */
    /* fault calls the handler, whose program interrupt saves the cc */
    /* in the old PSW. Register-only ops never leave the block; the  */
    /* ones with a slow path (signed add/subtract overflow, FO mask  */
    /* on) go to their handler, which sets the cc itself.            */
    /*-------------------------------------------------------------*/
    auto is_mem = [&]( int k )
    {
        switch (inl[k].op)
        {
        case HJIT_OP_L:   case HJIT_OP_ST:  case HJIT_OP_LG:  case HJIT_OP_STG:
        case HJIT_OP_IC:  case HJIT_OP_STC: case HJIT_OP_LH:  case HJIT_OP_STH:
        case HJIT_OP_C:   case HJIT_OP_CL:  case HJIT_OP_A:   case HJIT_OP_S:
        case HJIT_OP_N:   case HJIT_OP_O:   case HJIT_OP_X:
        case HJIT_OP_LT:  case HJIT_OP_LTG: case HJIT_OP_LGF: case HJIT_OP_LLGF:
        case HJIT_OP_MVI: case HJIT_OP_CLI: case HJIT_OP_TM:
        case HJIT_OP_NI:  case HJIT_OP_OI:  case HJIT_OP_XI:
        case HJIT_OP_STM: case HJIT_OP_LM:  case HJIT_OP_STMG: case HJIT_OP_LMG:
        case HJIT_OP_MVC: case HJIT_OP_CLC: case HJIT_OP_XC:
        case HJIT_OP_ICM: case HJIT_OP_LAM: case HJIT_OP_STAM:
        case HJIT_OP_CHHSI: case HJIT_OP_CLHHSI: case HJIT_OP_CHSI:
        case HJIT_OP_CLFHSI: case HJIT_OP_CGHSI: case HJIT_OP_CLGHSI:
            return true;
        default:
            return alu_info( inl[k].op ).mem;
        }
    };
    auto cc_reads = [&]( int k )
    {
        const int op = inl[k].op;
        const AluKind kd = alu_info( op ).kind;
        return op == HJIT_OP_BRC || op == HJIT_OP_BRCL || op == HJIT_OP_BCR
            || op == HJIT_OP_BC  || kd == K_ADC || kd == K_SBB
            || op == HJIT_OP_LOCR || op == HJIT_OP_LOCGR || op == HJIT_OP_IPM;
    };
    auto cc_writes = [&]( int k )       /* always, when it completes */
    {
        switch (inl[k].op)
        {
        case HJIT_OP_LTR: case HJIT_OP_CR:  case HJIT_OP_CLR:
        case HJIT_OP_AR:  case HJIT_OP_AHI: case HJIT_OP_CHI:
        case HJIT_OP_C:   case HJIT_OP_CL:  case HJIT_OP_A:   case HJIT_OP_S:
        case HJIT_OP_N:   case HJIT_OP_O:   case HJIT_OP_X:
        case HJIT_OP_LT:  case HJIT_OP_LTG: case HJIT_OP_CLI: case HJIT_OP_TM:
        case HJIT_OP_NI:  case HJIT_OP_OI:  case HJIT_OP_XI:
        case HJIT_OP_SRAG:
        case HJIT_OP_CLC: case HJIT_OP_XC:
        case HJIT_OP_ICM: case HJIT_OP_TMX: case HJIT_OP_NIX: case HJIT_OP_OIX:
        case HJIT_OP_SRA:
        case HJIT_OP_CHHSI: case HJIT_OP_CLHHSI: case HJIT_OP_CHSI:
        case HJIT_OP_CLFHSI: case HJIT_OP_CGHSI: case HJIT_OP_CLGHSI:
            return true;
        case HJIT_OP_RXSBG:             /* RISBG RNSBG ROSBG RXSBG */
            return inl[k].bytes[5] == 0x55 || inl[k].bytes[5] == 0x54
                || inl[k].bytes[5] == 0x56 || inl[k].bytes[5] == 0x57;
        default:
            switch (alu_info( inl[k].op ).kind)
            {
            case K_LTEST: case K_ADDS: case K_SUBS: case K_ADDL: case K_SUBL:
            case K_ADC:   case K_SBB:  case K_AND:  case K_OR:   case K_XOR:
            case K_CMPS:  case K_CMPL:
                return true;
            default:
                return false;
            }
        }
    };
    bool cc_dead[ HJIT_MAX_BLOCK_INSTS ] = {};
    {
        bool over = false;      /* cc overwritten unseen after inst k */
        for (int k = n - 1; k >= 0; k--)
        {
            cc_dead[k] = is_inl[k] && over && cc_writes( k );
            bool before;        /* ... after inst k - 1 */
            if (!is_inl[k] || HJIT_OP_IS_BRANCH( inl[k].op ) || cc_reads( k ) || is_mem( k ))
                before = false;
            else if (cc_writes( k ))
                before = true;
            else
                before = over;
            if (k > 0 && may_store( k - 1 ))
                before = false; /* (guard at k: may exit before it) */
            over = before;
        }
    }

    Block* blk = new (std::nothrow) Block();
    if (!blk)
    {
        ctx->stats.failed++;
        return nullptr;
    }
    if (prof_on())
    {
        blk->pcnt .assign( n, 0 );      /* (never resized: the code */
        blk->pmask.assign( n, 0 );      /*  holds &pcnt[k])         */
        blk->pop  .assign( n, 0 );
    }

    FlagErrorHandler eh;
    CodeHolder       code;
    code.init( be->rt.environment(), be->rt.cpu_features() );
    code.set_error_handler( &eh );
    x86::Assembler a( &code );
    ColdList cold;

    Label xsync[ HJIT_MAX_BLOCK_INSTS + 1 ];  /* store ip(k), return k  */
    Label xraw [ HJIT_MAX_BLOCK_INSTS + 1 ];  /* return k (after calls) */
    Label xlook[ HJIT_MAX_BLOCK_INSTS + 1 ];  /* k done, handler branched */
    void* const glue_lookup = ctx->glue[0];   /* (NULL: glue failed)     */
    Label inst [ HJIT_MAX_BLOCK_INSTS + 1 ];
    Label slow [ HJIT_MAX_BLOCK_INSTS ];
    for (int k = 0; k <= n; k++)
    {
        xsync[k] = a.new_label();
        xraw [k] = a.new_label();
        xlook[k] = a.new_label();
        inst [k] = a.new_label();
        if (k < n)
            slow[k] = a.new_label();
    }
    /* Exits and slow paths are only emitted if something jumps there */
    bool  used_xsync[ HJIT_MAX_BLOCK_INSTS + 1 ] = {};
    bool  used_xraw [ HJIT_MAX_BLOCK_INSTS + 1 ] = {};
    bool  used_xlook[ HJIT_MAX_BLOCK_INSTS + 1 ] = {};
    bool  used_slow [ HJIT_MAX_BLOCK_INSTS ]     = {};
    auto  XSYNC = [&]( int k ) { used_xsync[k] = true; return xsync[k]; };
    auto  XRAW  = [&]( int k ) { used_xraw [k] = true; return xraw [k]; };
    auto  XLOOK = [&]( int k ) { used_xlook[k] = true; return xlook[k]; };
    auto  SLOW  = [&]( int k ) { used_slow [k] = true; return slow [k]; };
    Label xtop        = a.new_label();        /* store ip(0), return  */
    Label top         = inst[0];
    Label chain_entry = a.new_label();

    /* Chainable exit to 'target' after 'done' instructions: patchable */
    /* 'jmp rel32', unlinked: to a stub that stores ip (and ilc) and    */
    /* records the exit for hjit_link                                   */
    Label slot_jmp [ HJIT_MAX_BLOCK_INSTS + 1 ];
    Label slot_stub[ HJIT_MAX_BLOCK_INSTS + 1 ];
    auto chain_exit = [&]( int done, const unsigned char* target, int last )
    {
        int i = blk->nexits++;
        blk->exits[i].owner  = blk;
        blk->exits[i].target = target;
        blk->exits[i].linked = nullptr;
        slot_jmp [i] = a.new_label();
        slot_stub[i] = a.new_label();
        Label stub = slot_stub[i];
        a.add ( DONE, done );
        a.bind( slot_jmp[i] );
        a.long_().jmp( stub );
        ExitSlot* x = &blk->exits[i];
        bool lazy = is_inl[last];   /* else the handler stored ip/ilc */
        int  il   = ilc[last];
        int32_t to = off( target );
        cold.push_back( [&a, &L, stub, x, lazy, il, to]
        {
            a.bind( stub );
            if (lazy)
            {
                a.lea( x86::rax, x86::ptr( IP, to ));
                a.mov( x86::qword_ptr( REGS, (int32_t) L.off_ip ), x86::rax );
                a.mov( x86::byte_ptr ( REGS, (int32_t) L.off_ilc ), il );
            }
            a.mov( x86::rax, Imm( (uint64_t)(uintptr_t) x ));
            a.mov( x86::qword_ptr( CTX, CTXOFF( last_exit )), x86::rax );
            a.mov( x86::eax, DONE );
            a.ret();
        });
    };

    /*-------------------------------------------------------------*/
    /* Entry from hjit_enter (offset 0)                            */
    /*-------------------------------------------------------------*/
    a.mov( IP, Imm( (uint64_t)(uintptr_t) ips[0] ));
    if (any_branch)
    {
        /* Inline branches rely on aip == this page (then ip >= aip  */
        /* and in-page targets need no runtime checks). Normally     */
        /* true whenever ip < aie; not after an instruction that     */
        /* crossed into the next page backed up (then aip is that    */
        /* next page).                                               */
        a.mov ( x86::rax, IP );
        a.and_( x86::rax, -(int32_t)( HJIT_Z_PAGE_BYTEMASK + 1 ));
        a.cmp ( x86::qword_ptr( REGS, (int32_t) L.off_aip ), x86::rax );
        a.jne ( XSYNC( 0 ));
    }
    a.jmp( top );

    /*-------------------------------------------------------------*/
    /* Chain entry: a linked exit of another block in this page    */
    /* jumps here (regs->ip not stored: lazy). Like hjit_run: stop  */
    /* once the budget is used up, or if aie became invalid.       */
    /* (aip stays this page: blocks only link within a page.)      */
    /*-------------------------------------------------------------*/
    a.bind( chain_entry );
    a.mov ( IP, Imm( (uint64_t)(uintptr_t) ips[0] ));
    a.cmp ( DONE, BUDGET );
    a.jge ( xtop );
    a.cmp ( x86::qword_ptr( REGS, (int32_t) L.off_aie ), IP );
    a.jbe ( xtop );

    /*-------------------------------------------------------------*/
    /* Hot path                                                    */
    /*-------------------------------------------------------------*/
    uint64_t ninlined = 0;
    uint64_t ncc_dead = 0;
    bool     ends_taken = false;    /* last inst always branches away */
    bool     jz_to_end  = false;    /* BRCT not taken at the end      */
    /* Taken relative branch k to a target outside this page:        */
    /*   r12 = target = (aiv + (ip - aip) + disp) & amask  (old page) */
    /*   BEAR = branch address, psw.ilc = its length                  */
    /*   TLB hit for an instruction fetch (maddr_l, USE_INST_SPACE)   */
    /*   and no trace/PER: ip, aip, aie = aip + 4096 - 5, aiv as      */
    /*   instfetch sets them; then the block lookup.                  */
    /*   Else (also below 4K: instfetch uses 2K pages there):         */
    /*   psw.IA = target, aie = INVALID_AIE, as the handler, and back */
    /*   to the interpreter, whose instfetch does the rest.           */
    auto Q = [&]( size_t o ) { return x86::qword_ptr( REGS, (int32_t) o ); };
    /* BEAR = (aiv + (ip - aip)) & amask, psw.ilc = ilc (SET_BEAR_REG */
    /* with ip = the branch; aip == this page). Clobbers rax.         */
    auto emit_bear = [&]( int k )
    {
        const int32_t po = (int32_t)( (uintptr_t) ips[k] - page );
        a.mov ( x86::rax, Q( L.off_aiv ));
        if (po)
            a.add( x86::rax, po );
        a.and_( x86::rax, Q( L.off_amask ));
        a.mov ( Q( L.off_bear ), x86::rax );
        a.mov ( x86::byte_ptr( REGS, (int32_t) L.off_ilc ), ilc[k] );
    };
    /* The rest of a taken branch k to NEXT (masked, BEAR set) in    */
    /* another page (see above); odd: NEXT may be odd (register      */
    /* branches: instfetch then raises the specification exception)  */
    auto emit_far_next = [&]( int k, bool odd )
    {
        Label noinst = a.new_label();
        if (L.brktrace_mask)
        {
            a.test( x86::byte_ptr( REGS, (int32_t) L.off_brktrace ), Imm( L.brktrace_mask ));
            a.jnz ( noinst );
        }
        else
            a.jmp ( noinst );
        a.test( x86::byte_ptr( REGS, (int32_t) L.off_permode ), Imm( L.permode_mask ));
        a.jnz ( noinst );
        a.cmp ( NEXT, 0x1000 );
        a.jb  ( noinst );
        if (odd)
        {
            a.test( NEXT.r8(), 1 );
            a.jnz ( noinst );
        }
        a.mov ( x86::rax, NEXT );
        emit_tlb( a, L, 5 - 1, false, noinst );
        a.mov ( Q( L.off_ip ), x86::rax );
        a.and_( x86::rax, Imm( -4096 ));
        a.mov ( Q( L.off_aip ), x86::rax );
        a.add ( x86::rax, 4096 - 5 );
        a.mov ( Q( L.off_aie ), x86::rax );
        a.mov ( x86::rax, NEXT );
        a.and_( x86::rax, Imm( -4096 ));
        a.mov ( Q( L.off_aiv ), x86::rax );
        a.inc ( x86::qword_ptr( CTX, CTXOFF( stats.far_branches )));
        a.add ( DONE, k + 1 );
        a.jmp ( Imm( (uint64_t)(uintptr_t) glue_lookup ));
        a.bind( noinst );
        a.mov ( Q( L.off_psw_ia ), NEXT );
        a.mov ( Q( L.off_aie ), 0 );
        a.inc ( x86::qword_ptr( CTX, CTXOFF( stats.far_slow ))) ;
        a.lea ( x86::eax, x86::ptr( DONE.r64(), k + 1 ));
        a.ret ();
    };
    auto emit_far_taken = [&]( int k, int32_t disp )
    {
        const int32_t po = (int32_t)( (uintptr_t) ips[k] - page );
        a.mov ( NEXT, Q( L.off_aiv ));
        a.add ( NEXT, po + disp );
        a.and_( NEXT, Q( L.off_amask ));
        emit_bear( k );
        emit_far_next( k, false );
    };
    /* BRAS/BRASL/BASR link: the address after instruction k, as     */
    /* PSW_IA64 / 0x80000000 | PSW_IA31 / PSW_IA24 per amode.         */
    /* Clobbers rax.                                                 */
    auto emit_link = [&]( int k, int r1 )
    {
        Label l32 = a.new_label(), l24 = a.new_label(), done = a.new_label();
        const int32_t po = (int32_t)( (uintptr_t) ips[k] - page );
        auto GRL = x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( r1 ) ));
        auto GRG = x86::qword_ptr( REGS, (int32_t)( L.off_gr   + 8 * GRREC( r1 ) ));
        a.mov ( x86::rax, Q( L.off_aiv ));
        a.add ( x86::rax, po + ilc[k] );
        a.test( x86::byte_ptr( REGS, (int32_t) L.off_amode64 ), Imm( L.amode64_mask ));
        a.jz  ( l32 );
        a.mov ( GRG, x86::rax );
        a.jmp ( done );
        a.bind( l32 );
        a.test( x86::byte_ptr( REGS, (int32_t) L.off_amode ), Imm( L.amode_mask ));
        a.jz  ( l24 );
        a.or_ ( x86::eax, Imm( (int32_t) 0x80000000 ));
        a.mov ( GRL, x86::eax );
        a.jmp ( done );
        a.bind( l24 );
        a.and_( x86::eax, 0x00FFFFFF );
        a.mov ( GRL, x86::eax );
        a.bind( done );
    };

    for (int k = 0; k < n; k++)
    {
        a.bind( inst[k] );

        /* Group start: compare the bytes of the instructions up to   */
        /* and including the next one that may store, as compiled.    */
        /* Inline instructions: all bytes (operands are baked in);    */
        /* handler calls: the bytes that chose the handler: the first */
        /* two, all six for E3/E6/E7/EB/EC/ED (byte 5: cpu.c          */
        /* hjit_handler). A handler call ends its group (may_store).  */
        if (k == 0 || may_store( k - 1 ))
        {
            unsigned char buf[ 6 * HJIT_MAX_BLOCK_INSTS ];
            int len = 0;
            for (int j = k; j < n; j++)
            {
                const unsigned char op0 = (unsigned char)( raw[j] & 0xFF );
                const bool two_level = ilc[j] == 6 && inl
                    && (op0 == 0xE3 || op0 == 0xE6 || op0 == 0xE7
                     || op0 == 0xEB || op0 == 0xEC || op0 == 0xED);
                if (is_inl[j] || two_level)
                {
                    std::memcpy( buf + len, inl[j].bytes, ilc[j] );
                    len += ilc[j];
                }
                else
                {
                    std::memcpy( buf + len, &raw[j], 2 );
                    len += 2;
                }
                if (may_store( j ))
                    break;
            }
            const int32_t o = off( ips[k] );
            auto cmp8 = [&]( int at )
            {
                uint64_t v;
                std::memcpy( &v, buf + at, 8 );
                a.mov( x86::rax, Imm( v ));
                a.cmp( x86::qword_ptr( IP, o + at ), x86::rax );
                a.jne( XSYNC( k ));
            };
            int at = 0;
            for (; len - at >= 8; at += 8)
                cmp8( at );
            if (at < len)
            {
                if (len >= 8)
                    cmp8( len - 8 );            /* overlaps the last one */
                else
                {
                    if (len - at >= 4)
                    {
                        uint32_t v;
                        std::memcpy( &v, buf + at, 4 );
                        a.cmp( x86::dword_ptr( IP, o + at ), Imm( (int32_t) v ));
                        a.jne( XSYNC( k ));
                        at += 4;
                    }
                    if (len - at >= 2)
                    {
                        uint16_t v;
                        std::memcpy( &v, buf + at, 2 );
                        a.cmp( x86::word_ptr( IP, o + at ), Imm( (int16_t) v ));
                        a.jne( XSYNC( k ));
                    }
                }
            }
        }

        prof_mask = 0;
        if (prof_on())
        {
            a.mov( x86::rax, Imm( (uint64_t)(uintptr_t) &blk->pcnt[k] ));
            a.inc( x86::qword_ptr( x86::rax ));
            if (!is_inl[k])
            {
                blk->pmask[k] = PROF_CALL;
                blk->pop  [k] = prof_op( ips[k], ilc[k] );
            }
        }

        if (!is_inl[k])
        {
            /* regs->ip is already ips[k] after a handler call (the    */
            /* only way here then); not after inline code or at k = 0 */
            /* (chain entry, loops: lazy)                             */
            const unsigned char b0 = (unsigned char)( raw[k] & 0xFF );   /* (raw: */
            const unsigned char b1 = (unsigned char)( raw[k] >> 8 );     /* bytes */
            emit_call( a, L, ctx, handlers[k], ilc[k], off( ips[k] ), XRAW( k + 1 ),
                       glue_lookup ? XLOOK( k + 1 ) : XRAW( k + 1 ),
                       k > 0 && !is_inl[k-1],                           /* as in */
                       b0 == 0xE5 && (b1 == 0x60 || b1 == 0x61) );      /* mem)  */
            continue;
        }

        ninlined++;
        const HJIT_INLINE& in = inl[k];
        cc_skip = cc_dead[k];
        if (cc_dead[k])
            ncc_dead++;
        switch (in.op)
        {
        case HJIT_OP_L:   case HJIT_OP_ST:  case HJIT_OP_LG:  case HJIT_OP_STG:
        case HJIT_OP_IC:  case HJIT_OP_STC: case HJIT_OP_LH:  case HJIT_OP_STH:
        case HJIT_OP_C:   case HJIT_OP_CL:  case HJIT_OP_A:   case HJIT_OP_S:
        case HJIT_OP_N:   case HJIT_OP_O:   case HJIT_OP_X:
        case HJIT_OP_LT:  case HJIT_OP_LTG: case HJIT_OP_LGF: case HJIT_OP_LLGF:
        case HJIT_OP_MVI: case HJIT_OP_CLI: case HJIT_OP_TM:
        case HJIT_OP_NI:  case HJIT_OP_OI:  case HJIT_OP_XI:
        case HJIT_OP_STM: case HJIT_OP_LM:  case HJIT_OP_STMG: case HJIT_OP_LMG:
        case HJIT_OP_ICM: case HJIT_OP_LAM: case HJIT_OP_STAM:          /* stage 12 */
        case HJIT_OP_CHHSI: case HJIT_OP_CLHHSI: case HJIT_OP_CHSI:
        case HJIT_OP_CLFHSI: case HJIT_OP_CGHSI: case HJIT_OP_CLGHSI:
            emit_inline_mem( a, L, in, SLOW( k ), cold );
            break;

        case HJIT_OP_MVC: case HJIT_OP_CLC: case HJIT_OP_XC:
            emit_ss( a, L, in, SLOW( k ), cold );
            break;

        default:
            if (alu_info( in.op ).mem)          /* stage 7 RXY ops */
                emit_inline_mem( a, L, in, SLOW( k ), cold );
            else
                emit_inline_reg( a, L, in, SLOW( k ), cold );
            break;

        case HJIT_OP_BRC:   case HJIT_OP_BRCL:
        case HJIT_OP_BRCT:  case HJIT_OP_BRCTG:
        case HJIT_OP_CRJ:   case HJIT_OP_CGRJ:  case HJIT_OP_CLRJ:  case HJIT_OP_CLGRJ:
        case HJIT_OP_CIJ:   case HJIT_OP_CGIJ:  case HJIT_OP_CLIJ:  case HJIT_OP_CLGIJ:
        case HJIT_OP_BRAS:  case HJIT_OP_BRASL:
        {
            /* Mirrors SuccessfulRelativeBranch: a target in this page */
            /* (below aie) is taken directly; with aip == this page,  */
            /* !execflag and PER off (see enter) all of its checks    */
            /* hold. Other targets ('far'): the next page is set up   */
            /* as instfetch would on a TLB hit, else psw.IA = target  */
            /* and aie = INVALID_AIE as the handler does (see         */
            /* emit_far_taken). Without the lookup glue: the handler. */
            const unsigned char* target = ips[k] + in.disp;
            const bool fast = inpage( target );
            const bool far  = !fast && glue_lookup && in.disp != 4096;
            auto GRL = x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( in.r1 ) ));
            auto GRG = x86::qword_ptr( REGS, (int32_t)( L.off_gr   + 8 * GRREC( in.r1 ) ));
            Label taken = (fast || far) ? a.new_label() : SLOW( k );
            bool  never = false, always = false;

            if (in.op == HJIT_OP_BRCT || in.op == HJIT_OP_BRCTG)
            {
                /* --r1, taken if != 0 (the handler decrements itself: */
                /* commit here only when not going to it)              */
                const x86::Gp c = (in.op == HJIT_OP_BRCT) ? x86::ecx : x86::rcx;
                if (in.op == HJIT_OP_BRCT) a.mov( c, GRL ); else a.mov( c, GRG );
                a.sub( c, 1 );
                if (fast || far)
                {
                    if (in.op == HJIT_OP_BRCT) a.mov( GRL, c ); else a.mov( GRG, c );
                    a.jz( inst[k+1] );
                    if (k == n - 1)
                        jz_to_end = true;
                    always = true;      /* (falls into the taken path) */
                }
                else
                {
                    a.jnz( taken );
                    if (in.op == HJIT_OP_BRCT) a.mov( GRL, c ); else a.mov( GRG, c );
                    never = true;
                }
            }
            else if (in.op == HJIT_OP_BRAS || in.op == HJIT_OP_BRASL)
            {
                /* Link, then always taken (the handler does both)   */
                if (fast || far)
                {
                    emit_link( k, in.r1 );
                    always = true;
                }
                else
                {
                    a.jmp( SLOW( k ));
                    never = true;
                }
            }
            else if (in.op >= HJIT_OP_CRJ && in.op <= HJIT_OP_CLGIJ)
            {
                /* Compare (psw.cc unchanged), taken if m3 & (8 >> c) */
                /* with c = 0 equal, 1 low, 2 high (never 3)          */
                const bool g   = in.op == HJIT_OP_CGRJ || in.op == HJIT_OP_CLGRJ
                              || in.op == HJIT_OP_CGIJ || in.op == HJIT_OP_CLGIJ;
                const bool sgn = in.op == HJIT_OP_CRJ  || in.op == HJIT_OP_CGRJ
                              || in.op == HJIT_OP_CIJ  || in.op == HJIT_OP_CGIJ;
                if (in.op <= HJIT_OP_CLGRJ)
                {
                    auto R2L = x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( in.x2 ) ));
                    auto R2G = x86::qword_ptr( REGS, (int32_t)( L.off_gr   + 8 * GRREC( in.x2 ) ));
                    if (g) { a.mov( x86::rax, GRG ); a.cmp( x86::rax, R2G ); }
                    else   { a.mov( x86::eax, GRL ); a.cmp( x86::eax, R2L ); }
                }
                else
                {
                    if (g) a.cmp( GRG, Imm( in.imm ));
                    else   a.cmp( GRL, Imm( in.imm ));
                }
                switch (in.b2 & 0xE)
                {
                case 0x0: never  = true; break;
                case 0xE: always = true; break;
                case 0x8: a.je( taken ); break;
                case 0x6: a.jne( taken ); break;
                case 0x4: if (sgn) a.jl ( taken ); else a.jb ( taken ); break;
                case 0x2: if (sgn) a.jg ( taken ); else a.ja ( taken ); break;
                case 0xC: if (sgn) a.jle( taken ); else a.jbe( taken ); break;
                case 0xA: if (sgn) a.jge( taken ); else a.jae( taken ); break;
                }
                if (always && !fast && !far)
                {
                    a.jmp( SLOW( k ));
                    never = true;
                }
            }
            else
            {
                /* taken if m1 & (8 >> cc): the set of cc values */
                unsigned set = 0;
                for (int cc = 0; cc < 4; cc++)
                    if (in.r1 & (8 >> cc))
                        set |= 1u << cc;
                auto CC = x86::byte_ptr( REGS, (int32_t) L.off_cc );
                auto one = [&]( unsigned m ) { int c = 0; while (!(m & 1)) { m >>= 1; c++; } return c; };
                switch (set)
                {
                case 0x0: never  = true; break;
                case 0xF: always = true; break;
                case 0x1: case 0x2: case 0x4: case 0x8:
                    a.cmp( CC, one( set ));        a.je ( taken ); break;
                case 0xE: case 0xD: case 0xB: case 0x7:
                    a.cmp( CC, one( ~set & 0xF )); a.jne( taken ); break;
                case 0x3: a.cmp ( CC, 2 ); a.jb ( taken ); break;
                case 0xC: a.cmp ( CC, 2 ); a.jae( taken ); break;
                case 0x5: a.test( CC, 1 ); a.jz ( taken ); break;
                case 0xA: a.test( CC, 1 ); a.jnz( taken ); break;
                default:        /* {0,3} or {1,2} */
                    a.movzx( x86::eax, CC );
                    a.mov  ( x86::ecx, set );
                    a.bt   ( x86::ecx, x86::eax );
                    a.jc   ( taken );
                    break;
                }
                if (always && !fast && !far)
                {
                    a.jmp( SLOW( k ));
                    never = true;   /* (nothing more inline) */
                }
            }

            if (always && (fast || far))
                ends_taken = (k == n - 1);  /* (nothing falls off) */
            if ((fast || far) && !never)
            {
                /* Taken path, kept inline when unconditional, else   */
                /* in the cold section                                */
                auto emit_taken = [&, k, target, far]()
                {
                    if (far)
                    {
                        emit_far_taken( k, in.disp );
                        return;
                    }
                    /* BEAR = (aiv + (ip - aip)) & amask */
                    a.mov( x86::rax, x86::qword_ptr( REGS, (int32_t) L.off_aiv ));
                    int32_t po = (int32_t)( (uintptr_t) ips[k] - page );
                    if (po)
                        a.add( x86::rax, po );
                    a.and_( x86::rax, x86::qword_ptr( REGS, (int32_t) L.off_amask ));
                    a.mov ( x86::qword_ptr( REGS, (int32_t) L.off_bear ), x86::rax );
                    if (target == ips[0])
                    {
                        /* Back to the top of this block, within budget */
                        a.add( DONE, k + 1 );
                        a.cmp( DONE, BUDGET );
                        a.jge( xtop );
                        a.jmp( top );
                    }
                    else
                        chain_exit( k + 1, target, k );
                };
                if (always)
                    emit_taken();
                else
                {
                    Label t = taken;
                    cold.push_back( [&a, t, emit_taken]() { a.bind( t ); emit_taken(); } );
                }
            }
            break;
        }

        case HJIT_OP_LARL:
        {
            /* Stage 11, esame.c: SET_GR_A( r1, PSW_IA_FROM_IP( -6 +  */
            /* 2*i2 )) = (aiv + (ip - aip) + 2*i2) & amask, GR_G in   */
            /* amode 64 else GR_L (execflag off; aip == this page as  */
            /* for branches: any_branch)                              */
            const int64_t d = (int64_t)( (uintptr_t) ips[k] - page ) + 2 * (int64_t) in.imm;
            Label l32 = a.new_label(), done = a.new_label();
            a.mov( x86::rax, Q( L.off_aiv ));
            if (d >= INT32_MIN && d <= INT32_MAX)
                a.add( x86::rax, Imm( d ));
            else
            {
                a.mov( x86::rcx, Imm( d ));
                a.add( x86::rax, x86::rcx );
            }
            a.and_( x86::rax, Q( L.off_amask ));
            a.test( x86::byte_ptr( REGS, (int32_t) L.off_amode64 ), Imm( L.amode64_mask ));
            a.jz  ( l32 );
            a.mov ( x86::qword_ptr( REGS, (int32_t)( L.off_gr + 8 * GRREC( in.r1 ) )), x86::rax );
            a.jmp ( done );
            a.bind( l32 );
            a.mov ( x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * GRREC( in.r1 ) )), x86::eax );
            a.bind( done );
            break;
        }

        case HJIT_OP_BASR:  case HJIT_OP_BCR:
        case HJIT_OP_BALR:  case HJIT_OP_BC:
        {
            /* Mirrors BASR / BCR + SuccessfulBranch: target GR(r2)  */
            /* (read before the link: r1 may be r2) & amask; same    */
            /* page (and even): ip = aip + (target - aiv), then the  */
            /* block lookup; other page: as a far relative branch;   */
            /* PER/execflag known off. BASR with branch tracing on   */
            /* (CR12): the handler.                                  */
            /* Stage 11: BC as BCR with target d2 + GR(x2) + GR(b2)  */
            /* (any 47xx handler: the same); BALR as BASR, but its   */
            /* 24-bit link (ilc, cc, program mask) is the handler's. */
            if (!glue_lookup)
            {
                a.jmp( SLOW( k ));
                break;
            }
            Label taken  = a.new_label();
            bool  always = true;
            if (in.op == HJIT_OP_BCR || in.op == HJIT_OP_BC)
            {
                unsigned set = 0;
                for (int cc = 0; cc < 4; cc++)
                    if (in.r1 & (8 >> cc))
                        set |= 1u << cc;
                if (set != 0xF)
                {
                    always = false;
                    a.movzx( x86::eax, x86::byte_ptr( REGS, (int32_t) L.off_cc ));
                    a.mov  ( x86::ecx, set );
                    a.bt   ( x86::ecx, x86::eax );
                    a.jc   ( taken );
                }
            }
            auto emit_reg_taken = [&, k]()
            {
                const HJIT_INLINE& ib = inl[k];
                const bool link = ib.op == HJIT_OP_BASR || ib.op == HJIT_OP_BALR;
                if (link)
                {
                    a.mov ( x86::rax, Imm( L.cr12_brtrace ));
                    a.test( Q( L.off_cr12 ), x86::rax );
                    a.jnz ( SLOW( k ));
                }
                if (ib.op == HJIT_OP_BALR)
                {
                    Label ok = a.new_label();
                    a.test( x86::byte_ptr( REGS, (int32_t) L.off_amode64 ), Imm( L.amode64_mask ));
                    a.jnz ( ok );
                    a.test( x86::byte_ptr( REGS, (int32_t) L.off_amode ), Imm( L.amode_mask ));
                    a.jz  ( SLOW( k ));
                    a.bind( ok );
                }
                if (ib.op == HJIT_OP_BC)
                {
                    a.mov( NEXT, Imm( (int64_t) ib.disp ));
                    if (ib.x2) a.add( NEXT, x86::qword_ptr( REGS, (int32_t)( L.off_gr + 8 * GRREC( ib.x2 ) )));
                    if (ib.b2) a.add( NEXT, x86::qword_ptr( REGS, (int32_t)( L.off_gr + 8 * GRREC( ib.b2 ) )));
                }
                else
                    a.mov( NEXT, x86::qword_ptr( REGS, (int32_t)( L.off_gr + 8 * GRREC( ib.x2 ) )));
                if (link)
                    emit_link( k, ib.r1 );
                a.and_( NEXT, Q( L.off_amask ));
                emit_bear( k );
                Label other = a.new_label();
                a.mov ( x86::rax, NEXT );
                a.and_( x86::rax, Imm( -4095 ));        /* page | 1 */
                a.cmp ( x86::rax, Q( L.off_aiv ));
                a.jne ( other );
                a.mov ( x86::rax, NEXT );
                a.sub ( x86::rax, Q( L.off_aiv ));
                a.mov ( x86::rcx, Imm( (uint64_t) page ));
                a.add ( x86::rax, x86::rcx );
                a.mov ( Q( L.off_ip ), x86::rax );
                a.add ( DONE, k + 1 );
                a.jmp ( Imm( (uint64_t)(uintptr_t) glue_lookup ));
                a.bind( other );
                emit_far_next( k, true );
            };
            if (always)
            {
                emit_reg_taken();
                ends_taken = (k == n - 1);
            }
            else
                cold.push_back( [&a, taken, emit_reg_taken]() { a.bind( taken ); emit_reg_taken(); } );
            break;
        }

        }
        cc_skip = false;
        if (prof_on())
        {   /* (BASR/BCR's register target is emitted later, cold) */
            if (in.op == HJIT_OP_BASR || in.op == HJIT_OP_BALR) GRREC( in.r1 ), GRREC( in.x2 );
            if (in.op == HJIT_OP_BCR)  GRREC( in.x2 );
            if (in.op == HJIT_OP_BC)
            {
                if (in.x2) GRREC( in.x2 );
                if (in.b2) GRREC( in.b2 );
            }
            blk->pmask[k] = prof_mask & 0xFFFF;
        }
        /* falls through to inst[k+1] */
    }

    /* Fell off the end: all n done (slow paths and BRCT's not-taken */
    /* case also come here)                                          */
    a.bind( inst[n] );
    if (!ends_taken || jz_to_end || used_slow[n-1])
    {
        if (inpage( fall_off ))
            chain_exit( n, fall_off, n - 1 );
        else
            a.jmp( XSYNC( n ));
    }

    /*-------------------------------------------------------------*/
    /* Cold section                                                */
    /*-------------------------------------------------------------*/
    for (size_t i = 0; i < cold.size(); i++)
    {
        auto f = cold[i];       /* (a copy: chain_exit may grow 'cold') */
        f();
    }

    /* Inline fallback: count it, call the real handler, go on */
    const int32_t s_all = CTXOFF( stats.inline_slow );
    for (int k = 0; k < n; k++)
    {
        if (!is_inl[k] || !used_slow[k])
            continue;
        a.bind( slow[k] );
        a.inc ( x86::qword_ptr( CTX, s_all ));
        a.inc ( x86::qword_ptr( CTX, CTXOFF( stats.inline_slow_op ) + 8 * (inl[k].op & (HJIT_MAX_OPS - 1)) ));
        if (ctx->slowwhy)
        {   /* classify it (hjit_slow_why) before the handler runs */
            const HJIT_INLINE& in = inl[k];
            const uint64_t kind = (in.op == HJIT_OP_MVC || in.op == HJIT_OP_CLC
                                || in.op == HJIT_OP_XC) ? 2 : is_mem( k ) ? 1 : 0;
            const uint64_t p1 = (uint64_t) in.op | (uint64_t) in.r1 << 8
                              | (uint64_t) in.x2 << 16 | (uint64_t) in.b2 << 24
                              | (uint64_t)(uint16_t) in.imm << 32 | kind << 48;
            const uint64_t p2 = (uint64_t)(uint32_t) in.disp
                              | (uint64_t) in.bytes[1] << 32;
            a.mov ( x86::rdi, CTX );
            a.mov ( x86::rsi, REGS );
            a.mov ( x86::rdx, Imm( p1 ));
            a.mov ( x86::rcx, Imm( p2 ));
            a.call( Imm( (uint64_t)(uintptr_t) hjit_slow_why ));
        }
        emit_call( a, L, ctx, handlers[k], ilc[k], off( ips[k] ), XRAW( k + 1 ), XRAW( k + 1 ),
                   false, false );
        a.jmp ( inst[k+1] );
    }

    /* Exits (after everything that may jump to them) */
    /* xsync[k]: state before instruction k; inline instructions    */
    /* left regs->ip (and psw.ilc) behind                           */
    for (int k = 0; k <= n; k++)
    {
        if (!used_xsync[k])
            continue;
        a.bind( xsync[k] );
        a.lea ( x86::rax, x86::ptr( IP, off( k < n ? ips[k] : fall_off )));
        a.mov ( x86::qword_ptr( REGS, (int32_t) L.off_ip ), x86::rax );
        if (k > 0 && is_inl[k-1])
            a.mov( x86::byte_ptr( REGS, (int32_t) L.off_ilc ), ilc[k-1] );
        a.lea ( x86::eax, x86::ptr( DONE.r64(), k ));
        a.ret ();
    }
    /* xraw[k]: after a handler call, regs->ip is the handler's */
    for (int k = 1; k <= n; k++)
    {
        if (!used_xraw[k])
            continue;
        a.bind( xraw[k] );
        a.lea ( x86::eax, x86::ptr( DONE.r64(), k ));
        a.ret ();
    }
    /* xlook[k]: a handler branched: look for the target block */
    for (int k = 1; k <= n; k++)
    {
        if (!used_xlook[k])
            continue;
        a.bind( xlook[k] );
        a.add ( DONE, k );
        a.jmp ( Imm( (uint64_t)(uintptr_t) glue_lookup ));
    }
    a.bind( xtop );
    a.mov ( x86::qword_ptr( REGS, (int32_t) L.off_ip ), IP );
    a.mov ( x86::eax, DONE );
    a.ret ();


    if (eh.failed)
    {
        delete blk;
        ctx->stats.failed++;
        return nullptr;
    }

    void* fnp = nullptr;
    if (be->rt.add( &fnp, &code ) != Error::kOk)
    {
        delete blk;
        ctx->stats.failed++;
        return nullptr;
    }

    blk->code      = static_cast<unsigned char*>( fnp );
    blk->can_patch = blk->nexits == 0
                  || be->rt.allocator().query( Out( blk->span ), fnp ) == Error::kOk;
    blk->chain_off = (uint32_t) code.label_offset_from_base( chain_entry );
    for (int i = 0; i < blk->nexits; i++)
    {
        blk->exits[i].jmp_off  = (uint32_t) code.label_offset_from_base( slot_jmp [i] );
        blk->exits[i].stub_off = (uint32_t) code.label_offset_from_base( slot_stub[i] );
    }
    be->blocks[ fnp ] = blk;

    ctx->stats.compiled++;
    ctx->stats.compiled_insts += (uint64_t) n;
    ctx->stats.inlined        += ninlined;
    ctx->stats.cc_dead        += ncc_dead;
    perfmap_add( fnp, code.code_size(), ips[0], n );
    return static_cast<HJIT_BLOCK>( fnp );
}
