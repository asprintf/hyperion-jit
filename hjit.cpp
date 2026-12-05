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
/* Generated code for a block of n instructions (SysV x86-64):       */
/*                                                                   */
/*     push rbx; push r12; sub rsp,8      ; keep rsp 16-aligned      */
/*     mov  rbx, rdi                      ; rbx = regs               */
/*     mov  r12, ips[0]                   ; r12 = current inst       */
/*   k:                                                              */
/*     cmp  word [r12], raw[k]  ; jne exit_k   (opcode changed)      */
/*     mov  rdi, r12 ; mov rsi, rbx ; mov rax, handler[k] ; call rax */
/*     lea  r12, [r12 + ilc[k]]           ; expected next inst       */
/*     cmp  [rbx+ip], r12       ; jne exit_k+1 (branch, interrupt..) */
/*     cmp  r12, [rbx+aie]      ; jae exit_k+1 (page end, trace..)   */
/*     cmp  byte [rbx+tnd], 0   ; jne exit_k+1 (transaction began)   */
/*   exit_k: mov eax, k ; epilogue ; ret                             */
/*                                                                   */
/* rbx/r12 are callee-saved, so they survive handler calls, and a    */
/* program-check longjmp out of a handler simply discards this frame */
/* (run_cpu's setjmp restores its own callee-saved registers).       */
/*-------------------------------------------------------------------*/

#include "hjit.h"

#include <asmjit/x86.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    uint32_t              chain_off = 0;        /* chain entry offset  */
    int                   nexits    = 0;
    ExitSlot              exits[ HJIT_MAX_BLOCK_INSTS + 1 ];
    std::vector<ExitSlot*> incoming;            /* slots linked to us  */
};

struct Backend
{
    JitRuntime   rt;
    HJIT_LAYOUT  layout;
    std::unordered_map<void*, Block*> blocks;   /* by code address     */
};

class FlagErrorHandler : public ErrorHandler
{
public:
    bool failed = false;
    void handle_error( Error, const char*, BaseEmitter* ) override { failed = true; }
};

inline Backend* backend( HJIT_CTX* ctx ) { return static_cast<Backend*>( ctx->priv ); }

/*-------------------------------------------------------------------*/
/* Optional perf(1) symbol map: with HERCULES_JIT_PERFMAP=<dir> every */
/* block is appended to <dir>/perf-<pid>.map as                      */
/* "<addr> <size> hjit_<mainstor addr>_<ninst>", and the path perf   */
/* looks in, /tmp/perf-<pid>.map, is made a symlink to it. <dir>     */
/* should be on a real disk: /tmp is often RAM (tmpfs). Writing      */
/* stops at PERFMAP_MAX_BYTES. Shared by all CPU threads (mutex).    */
/* (Freed blocks stay in the map; perf only uses it to name code.)   */
/*-------------------------------------------------------------------*/
const long  PERFMAP_MAX_BYTES = 16L * 1024 * 1024;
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
const x86::Gp IP     = x86::r12;    /* current instruction (mainstor) */
const x86::Gp DONE   = x86::r13d;   /* insts done in earlier loop     */
                                    /* passes of this block           */
const x86::Gp BUDGET = x86::r14d;   /* loop while DONE < BUDGET       */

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
/* Leaves IP (r12) advanced to the next instruction.                 */
/*-------------------------------------------------------------------*/
void emit_inline_mem( x86::Assembler& a, const HJIT_LAYOUT& L,
                      const HJIT_INLINE& in, int ilc, Label slow )
{
    const x86::Gp EA   = x86::rax;
    const x86::Gp CRN  = x86::rcx;
    const x86::Gp IX   = x86::rdx;

    const bool    is_store = (in.op == HJIT_OP_ST || in.op == HJIT_OP_STG);
    const int     len      = (in.op == HJIT_OP_LG || in.op == HJIT_OP_STG) ? 8 : 4;
    const uint8_t acc      = is_store ? HJIT_ACC_WRITE : HJIT_ACC_READ;

    Label asd_ok = a.new_label();
    Label key_ok = a.new_label();

    auto R = [&]( size_t off ) { return (int32_t) off; };

    /* Effective address */
    a.mov( EA, Imm( (int64_t) in.disp ));
    if (in.x2)
        a.add( EA, x86::qword_ptr( REGS, R( L.off_gr + 8 * in.x2 )));
    if (in.b2)
        a.add( EA, x86::qword_ptr( REGS, R( L.off_gr + 8 * in.b2 )));
    a.and_( EA, x86::qword_ptr( REGS, R( L.off_amask )));

    /* Crosses a page? */
    a.mov( x86::ecx, x86::eax );
    a.and_( x86::ecx, HJIT_Z_PAGE_BYTEMASK );
    a.cmp( x86::ecx, HJIT_Z_PAGE_BYTEMASK + 1 - len );
    a.ja( slow );

    /* aea_crn = AEA_AR( b2 ) (b2 < USE_ARMODE always) */
    a.movsxd( CRN, x86::dword_ptr( REGS, R( L.off_aea_ar + 4 * (5 + in.b2) )));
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

    /* The access itself (guest storage is big-endian) */
    switch (in.op)
    {
    case HJIT_OP_L:
        a.mov( x86::ecx, x86::dword_ptr( EA ));
        a.bswap( x86::ecx );
        a.mov( x86::dword_ptr( REGS, R( L.off_gr_l + 8 * in.r1 )), x86::ecx );
        break;
    case HJIT_OP_ST:
        a.mov( x86::ecx, x86::dword_ptr( REGS, R( L.off_gr_l + 8 * in.r1 )));
        a.bswap( x86::ecx );
        a.mov( x86::dword_ptr( EA ), x86::ecx );
        break;
    case HJIT_OP_LG:
        a.mov( x86::rcx, x86::qword_ptr( EA ));
        a.bswap( x86::rcx );
        a.mov( x86::qword_ptr( REGS, R( L.off_gr + 8 * in.r1 )), x86::rcx );
        break;
    case HJIT_OP_STG:
        a.mov( x86::rcx, x86::qword_ptr( REGS, R( L.off_gr + 8 * in.r1 )));
        a.bswap( x86::rcx );
        a.mov( x86::qword_ptr( EA ), x86::rcx );
        break;
    }

    /* INST_UPDATE_PSW */
    a.lea( IP, x86::ptr( IP, ilc ));
    a.mov( x86::qword_ptr( REGS, R( L.off_ip )), IP );
    a.mov( x86::byte_ptr( REGS, R( L.off_ilc )), ilc );
}

/*-------------------------------------------------------------------*/
/* psw.cc = (a < b) ? 1 : (a > b) ? 2 : 0, from the flags of the     */
/* preceding cmp/test. Clobbers al, cl.                              */
/*-------------------------------------------------------------------*/
void emit_cc( x86::Assembler& a, const HJIT_LAYOUT& L, bool is_signed )
{
    if (is_signed) { a.setl( x86::al ); a.setg( x86::cl ); }
    else           { a.setb( x86::al ); a.seta( x86::cl ); }
    a.add( x86::cl, x86::cl );
    a.or_( x86::al, x86::cl );
    a.mov( x86::byte_ptr( REGS, (int32_t) L.off_cc ), x86::al );
}

/* INST_UPDATE_PSW( regs, ilc, ilc ) with IP kept in step */
void emit_advance( x86::Assembler& a, const HJIT_LAYOUT& L, int ilc )
{
    a.lea( IP, x86::ptr( IP, ilc ));
    a.mov( x86::qword_ptr( REGS, (int32_t) L.off_ip ), IP );
    a.mov( x86::byte_ptr( REGS, (int32_t) L.off_ilc ), ilc );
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
                      const HJIT_INLINE& in, int ilc, Label slow )
{
    auto GRL = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * r )); };
    auto GRG = [&]( int r ) { return x86::qword_ptr( REGS, (int32_t)( L.off_gr   + 8 * r )); };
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
        a.jmp( done );
        a.bind( ovf );
        a.test( x86::byte_ptr( REGS, (int32_t) L.off_progmask ), Imm( L.fo_mask ));
        a.jnz( slow );
        a.mov( GRL( r1 ), x86::edx );
        a.mov( x86::byte_ptr( REGS, (int32_t) L.off_cc ), 3 );
        a.bind( done );
        break;
    }
    case HJIT_OP_CHI:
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
    default:
        a.jmp( slow );      /* (not reached: decoder only sends the above) */
        return;
    }
    emit_advance( a, L, ilc );
}

/*-------------------------------------------------------------------*/
/* Stage 4: inline relative branches (z/Arch; PER known off).        */
/*   BRC/BRCL: taken if m1 & (8 >> psw.cc); ilc = 4 / 6              */
/*   BRCT/BRCTG: --GR_L(r1) / --GR_G(r1), taken if != 0; ilc = 4     */
/*   not taken: ip += ilc                                            */
/*   taken: SuccessfulRelativeBranch's in-page case only:            */
/*     !execflag, -4096 < offset < 4096, aip <= target < aie,        */
/*     BEAR = (aiv + (ip - aip)) & amask   (Set_BEAR_Reg with ip in  */
/*     the aip page; anything else -> handler), ip = target          */
/* On 'taken' this has stored everything (regs->ip = target) and     */
/* jumps there; not taken it advances IP and jumps to 'next'.        */
/*-------------------------------------------------------------------*/
void emit_inline_branch( x86::Assembler& a, const HJIT_LAYOUT& L,
                         const HJIT_INLINE& in, int ilc,
                         const unsigned char* ip, Label slow,
                         Label taken, Label next )
{
    auto GRL = [&]( int r ) { return x86::dword_ptr( REGS, (int32_t)( L.off_gr_l + 8 * r )); };
    auto GRG = [&]( int r ) { return x86::qword_ptr( REGS, (int32_t)( L.off_gr   + 8 * r )); };
    const unsigned char* target = ip + in.disp;
    Label is_taken  = a.new_label();
    Label not_taken = a.new_label();
    const x86::Gp CNT = x86::r8;    /* new count (BRCT/BRCTG) */

    /* Decide */
    switch (in.op)
    {
    case HJIT_OP_BRC:
    case HJIT_OP_BRCL:
        if (in.r1 == 0)
            a.jmp( not_taken );
        else if (in.r1 == 15)
            a.jmp( is_taken );
        else
        {
            a.movzx( x86::ecx, x86::byte_ptr( REGS, (int32_t) L.off_cc ));
            a.mov( x86::eax, 8 );
            a.shr( x86::eax, x86::cl );
            a.test( x86::eax, Imm( in.r1 ));
            a.jnz( is_taken );
            a.jmp( not_taken );
        }
        break;
    case HJIT_OP_BRCT:
        a.mov( CNT.r32(), GRL( in.r1 ));
        a.sub( CNT.r32(), 1 );
        a.jnz( is_taken );
        a.mov( GRL( in.r1 ), CNT.r32() );
        a.jmp( not_taken );
        break;
    case HJIT_OP_BRCTG:
        a.mov( CNT, GRG( in.r1 ));
        a.sub( CNT, 1 );
        a.jnz( is_taken );
        a.mov( GRG( in.r1 ), CNT );
        a.jmp( not_taken );
        break;
    }

    /* Taken: check the fast case, nothing stored yet */
    a.bind( is_taken );
    if (in.disp <= -4096 || in.disp >= 4096)
        a.jmp( slow );
    else
    {
        a.test( x86::byte_ptr( REGS, (int32_t) L.off_execflag ), Imm( L.execflag_mask ));
        a.jnz( slow );
        a.mov( x86::rsi, x86::qword_ptr( REGS, (int32_t) L.off_aip ));
        a.mov( x86::rdx, Imm( (uint64_t)(uintptr_t) target ));
        a.cmp( x86::rdx, x86::rsi );
        a.jb( slow );
        a.cmp( x86::rdx, x86::qword_ptr( REGS, (int32_t) L.off_aie ));
        a.jae( slow );
        a.mov( x86::rdi, Imm( (uint64_t)(uintptr_t) ip ));
        a.sub( x86::rdi, x86::rsi );
        a.cmp( x86::rdi, HJIT_Z_PAGE_BYTEMASK + 1 );
        a.jae( slow );
        a.add( x86::rdi, x86::qword_ptr( REGS, (int32_t) L.off_aiv ));
        a.and_( x86::rdi, x86::qword_ptr( REGS, (int32_t) L.off_amask ));

        /* Commit */
        if (in.op == HJIT_OP_BRCT)  a.mov( GRL( in.r1 ), CNT.r32() );
        if (in.op == HJIT_OP_BRCTG) a.mov( GRG( in.r1 ), CNT );
        a.mov( x86::qword_ptr( REGS, (int32_t) L.off_bear ), x86::rdi );
        a.mov( x86::qword_ptr( REGS, (int32_t) L.off_ip ), x86::rdx );
        a.mov( x86::byte_ptr( REGS, (int32_t) L.off_ilc ), ilc );
        a.jmp( taken );
    }

    /* Not taken: on to the next instruction */
    a.bind( not_taken );
    emit_advance( a, L, ilc );
    a.jmp( next );
}

/*-------------------------------------------------------------------*/
/* handler( IP, regs ), then continue only exactly as the            */
/* interpreter's loop would: regs->ip == next, next < aie, no TXF.   */
/* Leaves IP = next instruction; any other case -> 'out'.            */
/*-------------------------------------------------------------------*/
void emit_handler_call( x86::Assembler& a, const HJIT_LAYOUT& L,
                        HJIT_HANDLER handler, int ilc, Label out )
{
    a.mov( x86::rdi, IP );
    a.mov( x86::rsi, REGS );
    a.mov( x86::rax, Imm( (uint64_t)(uintptr_t) handler ));
    a.call( x86::rax );
    a.lea( IP, x86::ptr( IP, ilc ));
    a.cmp( x86::qword_ptr( REGS, (int32_t) L.off_ip ), IP );
    a.jne( out );
    a.cmp( IP, x86::qword_ptr( REGS, (int32_t) L.off_aie ));
    a.jae( out );
    if (L.off_txf_tnd != HJIT_NO_OFFSET)
    {
        a.cmp( x86::byte_ptr( REGS, (int32_t) L.off_txf_tnd ), 0 );
        a.jne( out );
    }
}

} // namespace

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
    return ctx;
}

/*-------------------------------------------------------------------*/
/* Point a slot's jmp at 'dest' (patching generated code).           */
/*-------------------------------------------------------------------*/
static bool patch_jmp( Backend* be, ExitSlot* x, const unsigned char* dest )
{
    JitAllocator::Span span;
    if (be->rt.allocator().query( Out( span ), x->owner->code ) != Error::kOk)
        return false;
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
        be->blocks.erase( it );
        delete b;
    }
    be->rt.release( fn );
    ctx->last_exit = nullptr;   /* (it might have pointed into b) */
}

extern "C" void hjit_drop( HJIT_CTX* ctx, HJIT_ENTRY* e )
{
    if (e->fn)
    {
        free_block( ctx, (void*) e->fn );
        e->fn = nullptr;
    }
    e->hits  = 0;
    e->ninst = 0;
}

extern "C" void hjit_flush( HJIT_CTX* ctx )
{
    Backend* be = backend( ctx );
    for (auto& kv : be->blocks)
        delete kv.second;
    be->blocks.clear();
    for (uint32_t i = 0; i < HJIT_TABLE_SIZE; i++)
        if (ctx->table[i].fn)
            be->rt.release( ctx->table[i].fn );

    std::memset( ctx->table, 0, sizeof( ctx->table ));
    std::memset( ctx->heat,  0, sizeof( ctx->heat  ));
    ctx->heat_clock = 0;
    ctx->last_exit  = nullptr;
    be->rt.reset( ResetPolicy::kHard );
    ctx->stats.flushes++;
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
    if (!x || !e->fn || x->linked || x->target != e->ip)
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

    Backend*          be = backend( ctx );
    const HJIT_LAYOUT& L = be->layout;

    FlagErrorHandler eh;
    CodeHolder       code;
    code.init( be->rt.environment(), be->rt.cpu_features() );
    code.set_error_handler( &eh );

    x86::Assembler a( &code );

    Label exits[ HJIT_MAX_BLOCK_INSTS + 1 ];
    for (int k = 0; k <= n; k++)
        exits[k] = a.new_label();
    Label exit_count = a.new_label();   /* return DONE as is */
    Label epilogue   = a.new_label();
    Label top        = a.new_label();

    /* push x4 + sub 8: rsp 16-aligned at the handler calls */
    a.push( x86::rbx );
    a.push( x86::r12 );
    a.push( x86::r13 );
    a.push( x86::r14 );
    a.sub ( x86::rsp, 8 );
    a.mov ( REGS, x86::rdi );
    a.mov ( BUDGET, x86::esi );
    a.xor_( DONE, DONE );

    /* PER on: return 0 (block dropped, interpreter takes over). In  */
    /* practice never true here: setting PER also invalidates 'aie', */
    /* and blocks only run while ip < aie (see cpuint.h SET_IC_*).   */
    /* Inline code relies on PER being off inside the block; a       */
    /* handler turning it on resets 'aie', caught after the call.    */
    if (L.inline_ok)
    {
        a.test( x86::byte_ptr( REGS, (int32_t) L.off_permode ), Imm( L.permode_mask ));
        a.jnz( exits[0] );
    }

    a.mov ( IP, Imm( (uint64_t)(uintptr_t) ips[0] ));
    a.bind( top );
    Label chain_entry = a.new_label();  /* emitted after the body */

    /* Chainable exits: 'add DONE, done; jmp rel32 stub' */
    Block* blk = new (std::nothrow) Block();
    if (!blk)
    {
        ctx->stats.failed++;
        return nullptr;
    }
    Label slot_jmp [ HJIT_MAX_BLOCK_INSTS + 1 ];
    Label slot_stub[ HJIT_MAX_BLOCK_INSTS + 1 ];
    const uintptr_t page = (uintptr_t) ips[0] & ~(uintptr_t) HJIT_Z_PAGE_BYTEMASK;
    auto chainable = [&]( const unsigned char* t )
    {   /* same page and below aie (= page + 4096 - 5) */
        return (uintptr_t) t >= page && (uintptr_t) t < page + HJIT_Z_PAGE_BYTEMASK + 1 - 5;
    };
    auto chain_exit = [&]( int done, const unsigned char* target )
    {
        int i = blk->nexits++;
        blk->exits[i].owner  = blk;
        blk->exits[i].target = target;
        blk->exits[i].linked = nullptr;
        slot_jmp [i] = a.new_label();
        slot_stub[i] = a.new_label();
        a.add ( DONE, done );
        a.bind( slot_jmp[i] );
        a.long_().jmp( slot_stub[i] );
    };

    /*-------------------------------------------------------------*/
    /* Hot path. Inline instructions fall through to the next one: */
    /* they change neither 'aie' nor the TXF depth, so the checks  */
    /* after a handler call are not needed after them. Fallbacks   */
    /* and exits live in the cold section after the hot path.      */
    /*-------------------------------------------------------------*/
    uint64_t ninlined = 0;
    Label inst[ HJIT_MAX_BLOCK_INSTS + 1 ];
    Label slow[ HJIT_MAX_BLOCK_INSTS ];
    bool  is_inl[ HJIT_MAX_BLOCK_INSTS ];
    const unsigned char* fall_off = ips[n-1] + ilc[n-1];
    for (int k = 0; k <= n; k++)
        inst[k] = (k == n && !chainable( fall_off )) ? exits[n] : a.new_label();
    /* (inst[0] is 'top' for loops; inst[n]: all n done, regs->ip =  */
    /* fall_off: a chainable exit if fall_off is in this page)       */

    for (int k = 0; k < n; k++)
    {
        is_inl[k] = L.inline_ok && inl && inl[k].op != HJIT_OP_CALL;
        slow[k]   = a.new_label();
        if (k > 0)
            a.bind( inst[k] );

        if (is_inl[k])
        {
            /* All instruction bytes unchanged? (operands are baked in) */
            const uint8_t* b = inl[k].bytes;
            if (ilc[k] == 2)
            {
                a.cmp( x86::word_ptr( IP ), Imm( (int16_t) raw[k] ));
                a.jne( exits[k] );
            }
            else
            {
                int32_t w0 = (int32_t)( (uint32_t) b[0]        | (uint32_t) b[1] << 8
                                      | (uint32_t) b[2] << 16  | (uint32_t) b[3] << 24 );
                a.cmp( x86::dword_ptr( IP ), Imm( w0 ));
                a.jne( exits[k] );
            }
            if (ilc[k] == 6)
            {
                int16_t w1 = (int16_t)( (uint16_t) b[4] | (uint16_t)( b[5] << 8 ));
                a.cmp( x86::word_ptr( IP, 4 ), Imm( w1 ));
                a.jne( exits[k] );
            }

            switch (inl[k].op)
            {
            case HJIT_OP_L:  case HJIT_OP_ST:
            case HJIT_OP_LG: case HJIT_OP_STG:
                emit_inline_mem( a, L, inl[k], ilc[k], slow[k] );
                break;

            case HJIT_OP_BRC:  case HJIT_OP_BRCT:
            case HJIT_OP_BRCTG: case HJIT_OP_BRCL:
            {
                const unsigned char* target = ips[k] + inl[k].disp;
                Label taken = a.new_label();
                emit_inline_branch( a, L, inl[k], ilc[k], ips[k], slow[k],
                                    taken, inst[k+1] );
                /* (taken: regs->ip = target is stored, IP not yet) */
                a.bind( taken );
                if (target == ips[0])
                {
                    /* Back to the top of this block, within budget */
                    a.add( DONE, k + 1 );
                    a.cmp( DONE, BUDGET );
                    a.jge( exit_count );
                    a.mov( IP, Imm( (uint64_t)(uintptr_t) ips[0] ));
                    a.jmp( top );
                }
                else if (chainable( target ))
                    chain_exit( k + 1, target );
                else
                    a.jmp( exits[k+1] );    /* (never taken inline) */
                break;
            }

            default:
                emit_inline_reg( a, L, inl[k], ilc[k], slow[k] );
                break;
            }
            ninlined++;
            /* falls through to inst[k+1] */
        }
        else
        {
            /* Opcode bytes unchanged? (handler choice depends only on them) */
            a.cmp( x86::word_ptr( IP ), Imm( (int16_t) raw[k] ));
            a.jne( exits[k] );
            emit_handler_call( a, L, handlers[k], ilc[k], exits[k+1] );
        }
    }

    /* Fell off the end: all n done, regs->ip = fall_off */
    if (chainable( fall_off ))
    {
        a.bind( inst[n] );
        chain_exit( n, fall_off );
    }

    /* Chain entry: linked exits of other blocks jump here (see     */
    /* hjit_link), DONE >= 1 and regs->ip = our start. Do what      */
    /* hjit_run does before running a block: stop when the budget   */
    /* is used up (interrupts are checked on time) or ip >= aie.    */
    a.bind( chain_entry );
    a.cmp ( DONE, BUDGET );
    a.jge ( exit_count );
    a.mov ( IP, Imm( (uint64_t)(uintptr_t) ips[0] ));
    a.cmp ( x86::qword_ptr( REGS, (int32_t) L.off_aie ), IP );
    a.jbe ( exit_count );
    a.jmp ( top );

    /*-------------------------------------------------------------*/
    /* Cold section: exits, chain stubs, then inline fallbacks     */
    /*-------------------------------------------------------------*/

    /* exit_k: return DONE + k (exits[n] is also inst[n]) */
    for (int k = n; k >= 0; k--)
    {
        a.bind( exits[k] );
        a.lea( x86::eax, x86::ptr( DONE.r64(), k ));
        a.jmp( epilogue );
    }
    a.bind( exit_count );
    a.mov( x86::eax, DONE );
    a.jmp( epilogue );

    /* Unlinked chain exits: remember the slot, return DONE */
    for (int i = 0; i < blk->nexits; i++)
    {
        a.bind( slot_stub[i] );
        a.mov( x86::rax, Imm( (uint64_t)(uintptr_t) &blk->exits[i] ));
        a.mov( x86::rcx, Imm( (uint64_t)(uintptr_t) &ctx->last_exit ));
        a.mov( x86::qword_ptr( x86::rcx ), x86::rax );
        a.mov( x86::eax, DONE );
        a.jmp( epilogue );
    }

    /* Inline fallback: count it, call the real handler, then the    */
    /* same checks as any handler call, and back to the hot path     */
    for (int k = 0; k < n; k++)
    {
        if (!is_inl[k])
            continue;
        a.bind( slow[k] );
        a.mov( x86::rax, Imm( (uint64_t)(uintptr_t) &ctx->stats.inline_slow ));
        a.inc( x86::qword_ptr( x86::rax ));
        a.mov( x86::rax, Imm( (uint64_t)(uintptr_t) &ctx->stats.inline_slow_op[ inl[k].op & 31 ] ));
        a.inc( x86::qword_ptr( x86::rax ));
        emit_handler_call( a, L, handlers[k], ilc[k], exits[k+1] );
        a.jmp( inst[k+1] );
    }

    a.bind( epilogue );
    a.add( x86::rsp, 8 );
    a.pop( x86::r14 );
    a.pop( x86::r13 );
    a.pop( x86::r12 );
    a.pop( x86::rbx );
    a.ret();

    if (eh.failed)
    {
        delete blk;
        ctx->stats.failed++;
        return nullptr;
    }

    HJIT_BLOCK fn = nullptr;
    if (be->rt.add( &fn, &code ) != Error::kOk)
    {
        delete blk;
        ctx->stats.failed++;
        return nullptr;
    }

    blk->code      = (unsigned char*)(uintptr_t) fn;
    blk->chain_off = (uint32_t) code.label_offset_from_base( chain_entry );
    for (int i = 0; i < blk->nexits; i++)
    {
        blk->exits[i].jmp_off  = (uint32_t) code.label_offset_from_base( slot_jmp [i] );
        blk->exits[i].stub_off = (uint32_t) code.label_offset_from_base( slot_stub[i] );
    }
    be->blocks[ (void*)(uintptr_t) fn ] = blk;

    ctx->stats.compiled++;
    ctx->stats.compiled_insts += (uint64_t) n;
    ctx->stats.inlined        += ninlined;
    perfmap_add( (const void*) fn, code.code_size(), ips[0], n );
    return fn;
}
