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

#include <unistd.h>

using namespace asmjit;

namespace {

struct Backend
{
    JitRuntime   rt;
    HJIT_LAYOUT  layout;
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
    const x86::Gp REGS = x86::rbx;
    const x86::Gp IP   = x86::r12;
    const x86::Gp EA   = x86::rax;
    const x86::Gp CRN  = x86::rcx;
    const x86::Gp IX   = x86::rdx;

    const bool    is_store = (in.op == HJIT_OP_ST || in.op == HJIT_OP_STG);
    const int     len      = (in.op == HJIT_OP_LG || in.op == HJIT_OP_STG) ? 8 : 4;
    const uint8_t acc      = is_store ? HJIT_ACC_WRITE : HJIT_ACC_READ;

    Label asd_ok = a.new_label();
    Label key_ok = a.new_label();

    auto R = [&]( size_t off ) { return (int32_t) off; };

    /* PER active: let the handler do it all */
    a.test( x86::byte_ptr( REGS, R( L.off_permode )), Imm( L.permode_mask ));
    a.jnz( slow );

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

extern "C" void hjit_drop( HJIT_CTX* ctx, HJIT_ENTRY* e )
{
    if (e->fn)
    {
        backend( ctx )->rt.release( e->fn );
        e->fn = nullptr;
    }
    e->hits  = 0;
    e->ninst = 0;
}

extern "C" void hjit_flush( HJIT_CTX* ctx )
{
    for (uint32_t i = 0; i < HJIT_TABLE_SIZE; i++)
        if (ctx->table[i].fn)
            backend( ctx )->rt.release( ctx->table[i].fn );

    std::memset( ctx->table, 0, sizeof( ctx->table ));
    backend( ctx )->rt.reset( ResetPolicy::kHard );
    ctx->stats.flushes++;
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
    Label epilogue = a.new_label();

    const x86::Gp REGS = x86::rbx;
    const x86::Gp IP   = x86::r12;

    a.push( x86::rbx );
    a.push( x86::r12 );
    a.sub ( x86::rsp, 8 );
    a.mov ( REGS, x86::rdi );
    a.mov ( IP, Imm( (uint64_t)(uintptr_t) ips[0] ));

    uint64_t ninlined = 0;

    for (int k = 0; k < n; k++)
    {
        const bool inl_k = L.inline_ok && inl && inl[k].op != HJIT_OP_CALL;
        Label slow = a.new_label();     /* (unused if !inl_k: harmless) */
        Label post = a.new_label();

        if (inl_k)
        {
            /* All instruction bytes unchanged? (operands are baked in) */
            const uint8_t* b = inl[k].bytes;
            int32_t  w0 = (int32_t)( (uint32_t) b[0]        | (uint32_t) b[1] << 8
                                   | (uint32_t) b[2] << 16  | (uint32_t) b[3] << 24 );
            a.cmp( x86::dword_ptr( IP ), Imm( w0 ));
            a.jne( exits[k] );
            if (ilc[k] == 6)
            {
                int16_t w1 = (int16_t)( (uint16_t) b[4] | (uint16_t)( b[5] << 8 ));
                a.cmp( x86::word_ptr( IP, 4 ), Imm( w1 ));
                a.jne( exits[k] );
            }
            emit_inline_mem( a, L, inl[k], ilc[k], slow );
            a.jmp( post );
            a.bind( slow );
            a.mov( x86::rax, Imm( (uint64_t)(uintptr_t) &ctx->stats.inline_slow ));
            a.inc( x86::qword_ptr( x86::rax ));
            ninlined++;
        }
        else
        {
            /* Opcode bytes unchanged? (handler choice depends only on them) */
            a.cmp( x86::word_ptr( IP ), Imm( (int16_t) raw[k] ));
            a.jne( exits[k] );
            a.bind( slow );             /* (unreferenced) */
        }

        /* handler( inst, regs ) */
        a.mov( x86::rdi, IP );
        a.mov( x86::rsi, REGS );
        a.mov( x86::rax, Imm( (uint64_t)(uintptr_t) handlers[k] ));
        a.call( x86::rax );

        /* Continue only exactly as the interpreter's loop would */
        a.lea( IP, x86::ptr( IP, ilc[k] ));
        a.cmp( x86::qword_ptr( REGS, (int32_t) L.off_ip ), IP );
        a.jne( exits[k+1] );
        a.bind( post );
        a.cmp( IP, x86::qword_ptr( REGS, (int32_t) L.off_aie ));
        a.jae( exits[k+1] );
        if (L.off_txf_tnd != HJIT_NO_OFFSET)
        {
            a.cmp( x86::byte_ptr( REGS, (int32_t) L.off_txf_tnd ), 0 );
            a.jne( exits[k+1] );
        }
    }

    for (int k = n; k >= 0; k--)
    {
        a.bind( exits[k] );
        a.mov( x86::eax, k );
        a.jmp( epilogue );
    }

    a.bind( epilogue );
    a.add( x86::rsp, 8 );
    a.pop( x86::r12 );
    a.pop( x86::rbx );
    a.ret();

    if (eh.failed)
    {
        ctx->stats.failed++;
        return nullptr;
    }

    HJIT_BLOCK fn = nullptr;
    if (be->rt.add( &fn, &code ) != Error::kOk)
    {
        ctx->stats.failed++;
        return nullptr;
    }

    ctx->stats.compiled++;
    ctx->stats.compiled_insts += (uint64_t) n;
    ctx->stats.inlined        += ninlined;
    perfmap_add( (const void*) fn, code.code_size(), ips[0], n );
    return fn;
}
