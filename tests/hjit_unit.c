/* Standalone test of hjit.cpp with a fake REGS and fake handlers. */
#include "hjit.h"
#include <stdio.h>
#include <string.h>
#include <stddef.h>

typedef struct FAKEREGS
{
    unsigned char* ip;
    unsigned char* aie;
    unsigned char  txf_tnd;
    int            log[64];
    int            nlog;
    unsigned char* branch_to;   /* set: next handler "takes a branch"  */
    int            start_txn;   /* set: next handler starts a txn      */
}
FAKEREGS;

static unsigned char page[4096] __attribute__(( aligned( 4096 )));

/* Each fake handler logs its inst offset and advances ip by its ILC, */
/* like INST_UPDATE_PSW, unless a test asks it to branch.            */
static void h_generic( unsigned char* inst, void* r, int ilc, int tag )
{
    FAKEREGS* regs = (FAKEREGS*) r;
    if (inst != regs->ip) { printf( "  !! handler got inst != regs->ip\n" ); }
    regs->log[ regs->nlog++ ] = tag * 10000 + (int)(inst - page);
    if (regs->branch_to) { regs->ip = regs->branch_to; regs->branch_to = NULL; return; }
    if (regs->start_txn) { regs->txf_tnd = 1; regs->start_txn = 0; }
    regs->ip += ilc;
}
static void h2( unsigned char* i, void* r ) { h_generic( i, r, 2, 1 ); }
static void h4( unsigned char* i, void* r ) { h_generic( i, r, 4, 2 ); }
static void h6( unsigned char* i, void* r ) { h_generic( i, r, 6, 3 ); }

static int fails = 0;
#define CHECK( c, msg ) do { if (!(c)) { printf( "  FAIL: %s\n", msg ); fails++; } else printf( "  ok: %s\n", msg ); } while (0)

int main( void )
{
    HJIT_LAYOUT L = { offsetof( FAKEREGS, ip ), offsetof( FAKEREGS, aie ), offsetof( FAKEREGS, txf_tnd ) };
    HJIT_CTX* ctx = hjit_create( &L );
    CHECK( ctx != NULL, "create" );

    /* Block at offset 100: 2-byte, 4-byte, 6-byte, 2-byte instructions */
    unsigned char* ips[4] = { page+100, page+102, page+106, page+112 };
    unsigned char  ilc[4] = { 2, 4, 6, 2 };
    HJIT_HANDLER   hs[4]  = { h2, h4, h6, h2 };
    uint16_t       raw[4];
    page[100]=0x18; page[101]=0x12;     /* LR-ish   */
    page[102]=0x41; page[103]=0x10;     /* LA-ish   */
    page[106]=0xE3; page[107]=0x10;     /* E3-ish   */
    page[112]=0x1A; page[113]=0x12;     /* AR-ish   */
    for (int i = 0; i < 4; i++) memcpy( &raw[i], ips[i], 2 );

    HJIT_BLOCK fn = hjit_compile( ctx, 4, ips, raw, hs, ilc, NULL );
    CHECK( fn != NULL, "compile 4-instruction block" );

    FAKEREGS r;

    printf( "test 1: straight through\n" );
    memset( &r, 0, sizeof r ); r.ip = page+100; r.aie = page + 4096 - 5;
    int k = hjit_enter( ctx, &r, 1000, fn );
    CHECK( k == 4, "returns 4" );
    CHECK( r.ip == page+114, "ip after block = 114" );
    CHECK( r.nlog == 4 && r.log[0] == 10100 && r.log[1] == 20102 && r.log[2] == 30106 && r.log[3] == 10112, "handlers called in order with right inst" );

    printf( "test 2: branch taken in 2nd instruction\n" );
    memset( &r, 0, sizeof r ); r.ip = page+100; r.aie = page + 4096 - 5;
    k = hjit_enter( ctx, &r, 1000, fn );   /* warm */
    memset( &r, 0, sizeof r ); r.ip = page+100; r.aie = page + 4096 - 5;
    /* make handler #2 branch: set branch_to after first call -> use a trick: */
    /* run first instr manually is not possible; instead branch on first    */
    r.branch_to = page + 2000;
    k = hjit_enter( ctx, &r, 1000, fn );
    CHECK( k == 1, "returns 1 (first instruction executed, branched)" );
    CHECK( r.ip == page+2000 && r.nlog == 1, "ip = branch target, only 1 handler ran" );

    printf( "test 3: aie invalidated (NULL) -> stop after first\n" );
    memset( &r, 0, sizeof r ); r.ip = page+100; r.aie = NULL;
    k = hjit_enter( ctx, &r, 1000, fn );
    CHECK( k == 1 && r.nlog == 1, "returns 1 when aie == NULL (first inst runs, caller checked)" );

    printf( "test 4: page end (aie) inside block\n" );
    memset( &r, 0, sizeof r ); r.ip = page+100; r.aie = page+106;
    k = hjit_enter( ctx, &r, 1000, fn );
    CHECK( k == 2 && r.ip == page+106, "stops when next ip >= aie" );

    printf( "test 5: opcode of 3rd instruction modified\n" );
    page[106] = 0xE4;
    memset( &r, 0, sizeof r ); r.ip = page+100; r.aie = page + 4096 - 5;
    k = hjit_enter( ctx, &r, 1000, fn );
    CHECK( k == 2 && r.ip == page+106 && r.nlog == 2, "exits before changed instruction" );
    page[106] = 0xE3;

    printf( "test 6: first opcode modified -> stale (0)\n" );
    page[101] = 0x13;
    memset( &r, 0, sizeof r ); r.ip = page+100; r.aie = page + 4096 - 5;
    k = hjit_enter( ctx, &r, 1000, fn );
    CHECK( k == 0 && r.nlog == 0 && r.ip == page+100, "returns 0, nothing executed" );
    page[101] = 0x12;

    printf( "test 7: transaction started by 2nd... (1st) instruction\n" );
    /* Only TBEGIN (E560) / TBEGINC (E561) can start a transaction, */
    /* so only they are followed by the check: a block at 200 with a  */
    /* TBEGIN (6 bytes) and an LR-ish instruction                     */
    {
        unsigned char* tips[2] = { page+200, page+206 };
        unsigned char  tilc[2] = { 6, 2 };
        HJIT_HANDLER   ths[2]  = { h6, h2 };
        uint16_t       traw[2];
        page[200]=0xE5; page[201]=0x60; page[206]=0x18; page[207]=0x12;
        for (int i = 0; i < 2; i++) memcpy( &traw[i], tips[i], 2 );
        HJIT_BLOCK tfn = hjit_compile( ctx, 2, tips, traw, ths, tilc, NULL );
        memset( &r, 0, sizeof r ); r.ip = page+200; r.aie = page + 4096 - 5; r.start_txn = 1;
        k = tfn ? hjit_enter( ctx, &r, 1000, tfn ) : -1;
        CHECK( k == 1 && r.txf_tnd == 1, "exits after TBEGIN that set txf_tnd" );
    }

    printf( "test 8: slot/drop/flush\n" );
    HJIT_ENTRY* e = hjit_slot( ctx, page+100 );
    e->ip = page+100; e->fn = fn; e->ninst = 4;
    hjit_drop( ctx, e );
    CHECK( e->fn == NULL, "drop releases" );
    fn = hjit_compile( ctx, 4, ips, raw, hs, ilc, NULL );
    e->fn = fn;
    hjit_flush( ctx );
    CHECK( e->fn == NULL && ctx->stats.flushes == 1, "flush clears table" );
    fn = hjit_compile( ctx, 4, ips, raw, hs, ilc, NULL );
    memset( &r, 0, sizeof r ); r.ip = page+100; r.aie = page + 4096 - 5;
    CHECK( fn && hjit_enter( ctx, &r, 1000, fn ) == 4, "compile works again after flush" );

    hjit_destroy( ctx );
    printf( fails ? "FAILED: %d\n" : "ALL PASSED\n", fails );
    return fails != 0;
}
