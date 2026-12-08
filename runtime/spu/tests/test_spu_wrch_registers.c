/* Execute the production channel_is_mfc and spu_wrch_channel of
 * spu_channels.c. tools/test_spu_wrch_registers.py inserts their text at
 * the PRODUCTION placeholder. A write of an MFC parameter channel must latch
 * the value mfc_channel_write latches, must not look the MFC engine up, and
 * must count in the channel history. The command write must still reach the
 * engine. Exit 0 = every case holds; 1 = a case failed. */
#ifndef _WIN32
#include <pthread.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spu_dma.h"
#include "spu_inplace_merge_runtime.inc"
#include "spu_mfc_registry.h"

static uint8_t memory[0x40000];

static SPU_THREAD_LOCAL mfc_engine* active_mfc;
spu_ipm_state* spu_ipm_for(spu_context* ctx) { (void)ctx; return &active_mfc->ipm; }
uint8_t* vm_base = memory;
uint8_t g_vm_page_bitmap[65536 / 8];
int g_cri_video_dma;
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
uint32_t g_barrier_sync_watch;
void (*g_spu_put_hook)(uint32_t, uint32_t);
void* volatile g_sn_defer_ctx;
volatile unsigned g_sn_defer;
unsigned long long ps3_ms_now(void) { return 0; }
unsigned spu_sn_defer_ticks(void) { return 0; }
unsigned* spu_ls_watch_list(int* n) { *n = 0; return NULL; }
void spu_overlay_note_get(spu_context* c, uint32_t ea, const uint8_t* p, uint32_t n)
{ (void)c; (void)ea; (void)p; (void)n; }
int spu_coh_is_reserved(uint32_t ea) { (void)ea; return 0; }
void spu_coh_notify_write(uint32_t ea) { (void)ea; }
void spu_coh_notify_write_except(uint32_t ea, const void* c) { (void)ea; (void)c; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_lockguard_check(spu_context* c, uint32_t ea, const uint8_t* p, uint32_t n, const char* what)
{ (void)c; (void)ea; (void)p; (void)n; (void)what; }
void spu_ch_wake(spu_context* c) { (void)c; }
/* mfc_submit of a plain transfer reads these; the fixture does not halt. The
 * taskset address is a global of cellSpurs.c. The GET counter is defined in
 * spurs_policy.c. */
int g_spu_dma_log;
uint32_t g_ydkj_real_taskset_ea;
SPU_THREAD_LOCAL volatile unsigned g_wws_batch_gets;
void spu_halt(spu_context* c) { (void)c; abort(); }

/* The rest of spu_channels.c is not part of this fixture. */
static uint64_t spu_host_ns(void) { return 0; }
static int spu_mfc_atomic(spu_context* c, uint32_t cmd) { (void)c; (void)cmd; return 0; }
int (*g_spu_user_event_hook)(spu_context*, uint32_t) = NULL;
void (*g_spu_out_mbox_hook)(uint32_t, uint32_t, int, uint32_t) = NULL;

/* Count each lookup of the private MFC engine in the production function. */
static unsigned g_engine_lookups;
#define mfc_for(ctx) (g_engine_lookups++, mfc_for(ctx))
@PRODUCTION@
#undef mfc_for

static const uint32_t PARAM[6] = {MFC_LSA, MFC_EAH, MFC_EAL, MFC_Size, MFC_TagID, MFC_WrTagMask};
static int failures;

static void check(int ok, const char* what)
{
    if (!ok) { failures++; fprintf(stderr, "FAIL %s\n", what); }
    else printf("ok %s\n", what);
}
static void wrch(spu_context* c, uint32_t channel, uint32_t v)
{
    u128 value;
    memset(&value, 0, sizeof value);
    value._u32[0] = v;
    spu_wrch_channel(c, channel, value);
}
static void fields(const spu_context* c, uint32_t out[6])
{
    out[0] = c->mfc_lsa; out[1] = c->mfc_eah; out[2] = c->mfc_eal;
    out[3] = c->mfc_size; out[4] = c->mfc_tag; out[5] = c->mfc_tag_mask;
}
/* The parameter writes of one DMA, in the order a job makes them. */
static void dma_registers(spu_context* c)
{
    wrch(c, MFC_LSA, 0x2000);
    wrch(c, MFC_EAH, 0);
    wrch(c, MFC_EAL, 0x20000);
    wrch(c, MFC_Size, 256);
    wrch(c, MFC_TagID, 5);
    wrch(c, MFC_WrTagMask, 0xFFFFFFFFu);
}

int main(int argc, char** argv)
{
    memset(g_vm_page_bitmap, 0xFF, sizeof g_vm_page_bitmap);
    mfc_engine engine;
    mfc_engine_init(&engine);
    active_mfc = &engine;
    spu_context* c = (spu_context*)calloc(1, sizeof *c);
    spu_context* r = (spu_context*)calloc(1, sizeof *r);
    if (!c || !r) return 1;
    spu_context_init(c, 0);
    spu_context_init(r, 0);
    if (argc == 2 && strcmp(argv[1], "--hist") == 0) {
        dma_registers(c);
        return 0;
    }

    /* 1. Each parameter write latches what mfc_channel_write latches. */
    static const uint32_t values[] = {0, 1, 0x7F, 0x12345678, 0x80000000u, 0xFFFFFFFFu};
    for (unsigned k = 0; k < 6; k++) {
        for (unsigned i = 0; i < 6; i++) {
            mfc_channel_write(&engine, r, PARAM[i], values[k]);
            wrch(c, PARAM[i], values[k]);
        }
        uint32_t got[6], want[6];
        fields(c, got);
        fields(r, want);
        check(memcmp(got, want, sizeof got) == 0, "parameter writes latch the values of mfc_channel_write");
    }
    check(c->mfc_tag == 0x1F, "the tag write keeps the five-bit mask");

    /* 2. The parameter channels do not look the MFC engine up. */
    unsigned lookups = g_engine_lookups;
    dma_registers(c);
    check(g_engine_lookups == lookups, "parameter channels do not look the MFC engine up");
    check(c->mfc_lsa == 0x2000 && c->mfc_eal == 0x20000 && c->mfc_size == 256 && c->mfc_tag == 5 &&
          c->mfc_tag_mask == 0xFFFFFFFFu && c->mfc_eah == 0, "the registers of the DMA are set");

    /* 3. The command write reaches the engine: a GET and a PUT of 256 bytes
     * through the latched registers. A PUT below 0x10000 is a rejected null
     * page DMA, so the DMA uses EA 0x20000. */
    for (uint32_t i = 0; i < 256; i++) memory[0x20000 + i] = (uint8_t)(0x40 + i);
    memset(c->ls + 0x2000, 0, 256);
    lookups = g_engine_lookups;
    wrch(c, MFC_Cmd, MFC_GET_CMD);
    check(memcmp(c->ls + 0x2000, memory + 0x20000, 256) == 0, "GET through the latched registers fills local store");
    check(g_engine_lookups > lookups, "the command write looks the MFC engine up");
    c->ls[0x2000] = 0xEE;
    memset(memory + 0x20000, 0, 256);
    wrch(c, MFC_Cmd, MFC_PUT_CMD);
    check(memory[0x20000] == 0xEE && memcmp(memory + 0x20001, c->ls + 0x2001, 255) == 0,
          "PUT through the latched registers writes guest memory");

    /* 4. A channel that is not an MFC register keeps its own path. */
    wrch(c, SPU_WrEventMask, 0x1234u);
    check(c->event_mask == 0x1234u, "a non-MFC channel write keeps its store");
    wrch(c, SPU_WrEventAck, 0x24u);
    check(c->event_mask == 0x1234u, "WrEventAck does not touch the event mask");

    free(c);
    free(r);
    printf(failures ? "FAILED %d\n" : "PASS\n", failures);
    return failures ? 1 : 0;
}
