/* Game-free fixture for SPU_INPLACE_MERGE (spu_inplace_merge.h). The merge
 * helpers are the production ones: the driver includes the runtime headers
 * next to the source it is given. This file supplies a minimal context, a
 * guest buffer and the DMA order a job produces: GET into local store, PPU
 * store to guest memory, SPU change in local store, PUT back. It drives the
 * helpers directly, the way mfc_do_transfer and the atomic command path call
 * them. Exit 0 = every case holds; 1 = a case failed.
 *
 * Helper contract this fixture assumes (see tools/test_spu_inplace_merge.py):
 *   spu_ipm_note_get(spu, lsa, ea, size, ls)
 *   spu_ipm_put_snap(spu, lsa, ea, size) -> uint8_t* or NULL
 *   spu_ipm_put_snap_mode(spu, lsa, ea, size, allow_merge)
 *   spu_ipm_copy(dst, ls, size, snap)
 *   spu_ipm_invalidate(spu, lsa, size)
 *   spu_ipm_invalidate_ea(spu, ea, size)
 *   spu_ipm_learned(key, image_id, any_image) / spu_ipm_learn(key, image_id)
 *   spu_ipm_for(spu) -> spu_ipm_state*, one state per context
 */
#ifndef _WIN32
#include <pthread.h>
#endif
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

@IPM_INCLUDES@

/* One private merge state per context, as the production MFC registry owns
 * it. A context and its state live in the same allocation. */
typedef struct job {
    spu_context          ctx;
    spu_ipm_state        ipm;
} job;
/* The fixture counts the lookups: the flag of a filtered image removes them. */
static unsigned g_state_lookups;
spu_ipm_state* spu_ipm_for(spu_context* spu) { g_state_lookups++; return &((job*)spu)->ipm; }

/* External DMA and observation dependencies of spu_dma.h, inert here. */
static uint8_t memory[0x100000];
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
/* Curated-runtime observation hooks do not affect these ordered byte checks. */
uint32_t g_ms_last_lsa, g_ms_last_size;
unsigned g_ms_last_img, g_ms_last_seq;
int g_spu_dma_log;
uint32_t sysmem_spu_alias_fixup(uint32_t ea) { return ea; }
void spu_gread_note(uint32_t ea) { (void)ea; }
void spu_pm_fill_note(spu_context* c, uint32_t lsa, const void* p, const char* why)
{ (void)c; (void)lsa; (void)p; (void)why; }
void spu_pm_store_note(spu_context* c, uint32_t ea, uint32_t lsa, const char* why)
{ (void)c; (void)ea; (void)lsa; (void)why; }
void spu_wp_note(const spu_context* c, uint32_t ea, uint32_t n, const void* p, const char* why)
{ (void)c; (void)ea; (void)n; (void)p; (void)why; }
unsigned mainspin_watch_n(void) { return 0; }
unsigned mainspin_watch_at(int i) { (void)i; return 0; }
void spu_halt(spu_context* c) { (void)c; abort(); }
/* The PS3 guest buffer this fixture writes: EA .. EA + SIZE. All transfers
 * stay inside it, so a plain copy of every byte is a correct result. */
#define EA 0x20000u
#define SIZE 6464u
#define KEY(ea, size) (((uint64_t)(ea) << 32) | (uint64_t)(size))

static int failures;

static void check(int ok, const char* what)
{
    if (!ok) { failures++; fprintf(stderr, "FAIL %s\n", what); }
    else printf("ok %s\n", what);
}
static void fill(uint8_t* p, uint32_t n, uint8_t v) { memset(p, v, n); }
static int all(const uint8_t* p, uint32_t n, uint8_t v)
{
    for (uint32_t i = 0; i < n; i++) if (p[i] != v) return 0;
    return 1;
}
static uint8_t* guest(uint32_t ea) { return vm_base + ea; }

/* A context running staged image `image` at its link base, with the merge
 * state zeroed the way mfc_engine_init does. */
static spu_context* job_new(int image)
{
    job* j = (job*)calloc(1, sizeof *j);
    spu_context_init(&j->ctx, 0);
    j->ctx.resident_code[0].lsa = 0x4000; j->ctx.resident_code[0].size = 0x2400;
    j->ctx.resident_code[0].image_id = image; j->ctx.pc = 0x5A84;
    j->ctx.image_id = image;
    return &j->ctx;
}
static void job_free(spu_context* c)
{
    spu_ipm_release(spu_ipm_for(c));
    free((job*)c);
}

/* A context with no resident code, no resident task, no module and no
 * overlay: it runs its image for its whole run. */
static spu_context* plain_new(int image)
{
    job* j = (job*)calloc(1, sizeof *j);
    spu_context_init(&j->ctx, 0);
    j->ctx.image_id = image;
    return &j->ctx;
}

/* The DMA paths in mfc_do_transfer, reduced to the merge calls. */
static void get(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size)
{
    memcpy(c->ls + lsa, guest(ea), size);
    if (spu_ipm_on()) spu_ipm_note_get(c, lsa, ea, size, c->ls + lsa);
}
static void put(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size)
{
    uint8_t* snap = spu_ipm_on() ? spu_ipm_put_snap(c, lsa, ea, size) : NULL;
    spu_ipm_copy(guest(ea), c->ls + lsa, size, snap);
}
static void put_mode(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size, int allow_merge)
{
    uint8_t* snap = spu_ipm_on() ? spu_ipm_put_snap_mode(c, lsa, ea, size, allow_merge) : NULL;
    spu_ipm_copy(guest(ea), c->ls + lsa, size, snap);
}

/* A GET on a context whose issuer image can change: the old path makes a
 * record and looks the merge state up. */
static int keeps_records(spu_context* c, uint32_t lsa)
{
    unsigned lookups = g_state_lookups;
    get(c, lsa, EA + 0x8000, 512);
    return g_state_lookups > lookups && spu_ipm_for(c)->next == 1;
}
/* An SPU store into local store. */
static void ls_fill(spu_context* c, uint32_t lsa, uint32_t n, uint8_t v) { fill(c->ls + lsa, n, v); }

int main(int argc, char** argv)
{
    memset(g_vm_page_bitmap, 0xFF, sizeof g_vm_page_bitmap);
    if (argc == 2 && strcmp(argv[1], "--off") == 0) {
        spu_context* disabled = job_new(211);
        check(!spu_ipm_on(), "disabled or invalid configuration keeps ordinary DMA");
        fill(guest(EA), SIZE, 0x21);
        get(disabled, 0x6400, EA, SIZE);
        fill(guest(EA), 64, 0xAA);
        put(disabled, 0x6400, EA, SIZE);
        check(all(guest(EA), SIZE, 0x21), "disabled configuration writes every LS byte");
        check(!spu_ipm_learned(KEY(EA, SIZE), 211, 0), "disabled configuration learns nothing");
        job_free(disabled);
        /* The flag of a filtered or disabled image removes bookkeeping only. */
        spu_context* plain = plain_new(211);
        fill(guest(EA), SIZE, 0x31);
        get(plain, 0x6400, EA, SIZE);
        fill(guest(EA), 64, 0xAA);
        put(plain, 0x6400, EA, SIZE);
        check(all(guest(EA), 64, 0x31), "disabled configuration: a plain context writes every LS byte");
        job_free(plain);
        return failures ? 1 : 0;
    }
#ifdef _WIN32
    _putenv("SPU_INPLACE_MERGE=1");
    _putenv("SPU_INPLACE_MERGE_IMAGES=211");
#else
    setenv("SPU_INPLACE_MERGE", "1", 1);
    setenv("SPU_INPLACE_MERGE_IMAGES", "211", 1);
#endif
    const uint32_t LSA = 0x6400u;
    spu_context* c = job_new(211);
    check(spu_ipm_on(), "switch read");

    /* 1. First write-back: nothing learned yet, every byte is stored, and
     * the range is learned from it. */
    fill(guest(EA), SIZE, 0x11); get(c, LSA, EA, SIZE);
    fill(guest(EA), 64, 0xAA);                        /* PPU node-0 store mid-job */
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x11), "unlearned range: plain copy restores the GET bytes");
    check(spu_ipm_learned(KEY(EA, SIZE), 211, 0), "write-back teaches the range");

    /* 2. The race: the PPU stores node 0 between GET and PUT, the job
     * changes node 5. Node 0 keeps the PPU value, node 5 takes the job's. */
    fill(guest(EA), SIZE, 0x22); get(c, LSA, EA, SIZE);
    fill(guest(EA), 64, 0xAA);
    ls_fill(c, LSA + 5 * 64, 64, 0x55);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0xAA), "PPU store made while the job ran survives");
    check(all(guest(EA) + 5 * 64, 64, 0x55), "chunk the job changed is written");
    check(all(guest(EA) + 64, 4 * 64, 0x22) && all(guest(EA) + 6 * 64, SIZE - 6 * 64, 0x22), "untouched chunks unchanged");

    /* 3. Both changed the same chunk: the job's bytes win (it wrote them). */
    fill(guest(EA), SIZE, 0x33); get(c, LSA, EA, SIZE);
    fill(guest(EA) + 7 * 64, 16, 0xAA);
    ls_fill(c, LSA + 7 * 64, 16, 0x66);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA) + 7 * 64, 16, 0x66), "chunk changed by both takes the job's bytes");

    /* 4. Partial write-back of nodes 2..3 lines up with the snapshot
     * (every node holds different bytes, so a misaligned compare shows). */
    for (uint32_t i = 0; i < SIZE; i++) guest(EA)[i] = (uint8_t)(0x40 + i / 64);
    get(c, LSA, EA, SIZE);
    fill(guest(EA) + 2 * 64, 64, 0xAA);
    ls_fill(c, LSA + 3 * 64, 64, 0x77);
    put(c, LSA + 2 * 64, EA + 2 * 64, 128);
    check(all(guest(EA) + 2 * 64, 64, 0xAA) && all(guest(EA) + 3 * 64, 64, 0x77), "partial PUT merges at its offset");

    /* 5. Another GET over the local copy ends the record: the PUT that
     * follows writes what is now in local store, every byte. */
    fill(guest(EA), SIZE, 0x55); get(c, LSA, EA, SIZE);
    memcpy(c->ls + LSA, guest(EA + SIZE), 32);
    spu_ipm_note_get(c, LSA, EA + SIZE, 32, c->ls + LSA);
    ls_fill(c, LSA, 32, 0x99);
    fill(guest(EA), 64, 0xAA);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 32, 0x99) && all(guest(EA) + 32, 32, 0x55), "overwritten local copy is not merged");

    /* 6. Local bytes PUT to another address are not that buffer's write-back. */
    fill(guest(EA), 2 * SIZE, 0x66); get(c, LSA, EA, SIZE);
    fill(guest(EA + SIZE), 64, 0xAA);
    put(c, LSA, EA + SIZE, 64);
    check(all(guest(EA + SIZE), 64, 0x66), "PUT to a different address copies every byte");

    /* 7. Image filter: a write-back by image 214 does not teach its range. */
    const uint32_t ea2 = EA + 0x4000;
    spu_context* x = job_new(214);
    fill(guest(ea2), 512, 0x10); get(x, LSA, ea2, 512); put(x, LSA, ea2, 512);
    check(!spu_ipm_learned(KEY(ea2, 512), 214, 0), "image 214 write-back not learned");
    get(x, LSA, ea2, 512); fill(guest(ea2), 16, 0xAA); put(x, LSA, ea2, 512);
    check(all(guest(ea2), 16, 0x10), "image 214 write-back copies every byte");

    /* 8. Another context running 211 uses the range 211 learned (case 1). */
    spu_context* d = job_new(211);
    fill(guest(EA), SIZE, 0x77); get(d, LSA, EA, SIZE);
    fill(guest(EA), 64, 0xAA);
    put(d, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0xAA), "learned range merges on another context");
    job_free(d);

    /* 9. Cross-image: the range EA..EA+SIZE is learned by 211 (case 1).
     * Image 214 fetches and writes it back at the same offset. Its GET keeps
     * bytes (the key is learned for some image), but its PUT must merge
     * nothing: it writes every byte, so a PPU store is not suppressed. */
    fill(guest(EA), SIZE, 0x88); get(x, LSA, EA, SIZE);
    fill(guest(EA), 64, 0xAA);                        /* PPU store mid-job */
    ls_fill(x, LSA + 9 * 64, 64, 0x44);               /* image 214 changes node 9 */
    put(x, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x88), "cross-image: a 214 PUT of a range 211 learned writes every byte");
    check(all(guest(EA) + 9 * 64, 64, 0x44), "cross-image: changed chunk written");
    check(!spu_ipm_learned(KEY(EA, SIZE), 214, 0), "cross-image: 214 does not learn the 211 range");

    /* 10. Repeated full PUT: first PUT merges. Then a consumer clears node 0
     * in guest memory and the SPU changes node 5 back to its GET value. The
     * second full PUT without a fresh GET must be an ordinary write of every
     * byte: it restores node 0 from LS and writes the reverted node 5. */
    fill(guest(EA), SIZE, 0x99); get(c, LSA, EA, SIZE);
    fill(guest(EA), 64, 0xAA);                        /* PPU store before the first PUT */
    ls_fill(c, LSA + 5 * 64, 64, 0x55);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0xAA) && all(guest(EA) + 5 * 64, 64, 0x55),
          "repeated full PUT: first PUT merges");
    fill(guest(EA), 64, 0x00);                        /* consumer clears node 0 */
    ls_fill(c, LSA + 5 * 64, 64, 0x99);               /* SPU reverts node 5 to GET value */
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x99), "repeated full PUT: second PUT restores LS after consumer clear");
    check(all(guest(EA) + 5 * 64, 64, 0x99), "repeated full PUT: second PUT writes LS changed back");

    /* 11. Repeated partial PUT: the first partial PUT of nodes 2..3 merges.
     * A second partial PUT of nodes 2..3 after consumer EA clear and LS
     * revert is ordinary, while a disjoint partial PUT of node 5 still merges. */
    for (uint32_t i = 0; i < SIZE; i++) guest(EA)[i] = (uint8_t)(0x40 + i / 64);
    get(c, LSA, EA, SIZE);
    fill(guest(EA) + 2 * 64, 64, 0xAA);               /* PPU store into node 2 */
    ls_fill(c, LSA + 3 * 64, 64, 0x77);               /* SPU changes node 3 */
    fill(guest(EA) + 5 * 64, 64, 0xBB);               /* PPU store into node 5 */
    put(c, LSA + 2 * 64, EA + 2 * 64, 128);           /* first PUT of nodes 2..3 */
    check(all(guest(EA) + 2 * 64, 64, 0xAA) && all(guest(EA) + 3 * 64, 64, 0x77),
          "repeated partial PUT: first partial PUT merges");
    fill(guest(EA) + 2 * 64, 64, 0x00);               /* consumer clears node 2 */
    ls_fill(c, LSA + 3 * 64, 64, 0x43);               /* SPU reverts node 3 to GET value */
    put(c, LSA + 2 * 64, EA + 2 * 64, 128);           /* second PUT of nodes 2..3 */
    check(all(guest(EA) + 2 * 64, 64, 0x42), "repeated partial PUT: second PUT restores LS after consumer clear");
    check(all(guest(EA) + 3 * 64, 64, 0x43), "repeated partial PUT: second PUT writes LS changed back");
    put(c, LSA + 5 * 64, EA + 5 * 64, 64);            /* disjoint: first PUT of node 5 */
    check(all(guest(EA) + 5 * 64, 64, 0xBB), "repeated partial PUT: disjoint first PUT still merges");

    /* 12. Overlapping partial PUT: the first PUT of nodes 2..3 merges. A
     * later PUT that overlaps it (nodes 3..4) is ordinary for its whole
     * range, so a PPU store into node 4 before it is overwritten. */
    for (uint32_t i = 0; i < SIZE; i++) guest(EA)[i] = (uint8_t)(0x40 + i / 64);
    get(c, LSA, EA, SIZE);
    put(c, LSA + 2 * 64, EA + 2 * 64, 128);           /* first PUT of nodes 2..3 */
    fill(guest(EA) + 3 * 64, 64, 0x00);               /* consumer clears node 3 */
    fill(guest(EA) + 4 * 64, 64, 0xCC);               /* PPU store into untouched node 4 */
    put(c, LSA + 3 * 64, EA + 3 * 64, 128);           /* overlaps node 3, adds node 4 */
    check(all(guest(EA) + 3 * 64, 64, 0x43) && all(guest(EA) + 4 * 64, 64, 0x44),
          "overlapping partial PUT: whole range is an ordinary write");

    /* 13. A new GET of the range rearms merge eligibility. */
    fill(guest(EA), SIZE, 0x22); get(c, LSA, EA, SIZE);
    fill(guest(EA), 64, 0xAA);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0xAA), "new GET rearms the merge");

    /* 14. A PUT that matches no record but overlaps a recorded LS range
     * or EA range ends that record. A disjoint PUT leaves it. */
    fill(guest(EA), 4 * SIZE, 0x21); get(c, LSA, EA, SIZE);
    put(c, LSA + 64, EA + SIZE + 64, 64);             /* same LS, other EA */
    fill(guest(EA), 64, 0xAA);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x21), "same LS at another EA ends the record");
    fill(guest(EA), 4 * SIZE, 0x21); get(c, LSA, EA, SIZE);
    put(c, LSA + SIZE + 64, EA + 64, 64);             /* same EA, other LS */
    fill(guest(EA), 64, 0xAA);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x21), "same EA at another LS ends the record");
    fill(guest(EA), 4 * SIZE, 0x23); get(c, LSA, EA, SIZE);
    put(c, LSA + SIZE + 64, EA + SIZE + 64, 64);      /* disjoint in both */
    fill(guest(EA), 64, 0xAA);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0xAA), "disjoint PUT leaves the record eligible");

    /* 15. An LS overwrite by a non-GET path invalidates the record. */
    fill(guest(EA), SIZE, 0x31); get(c, LSA, EA, SIZE);
    fill(c->ls + LSA + 16, 16, 0xEE);                 /* kernel writes LS */
    spu_ipm_invalidate(c, LSA + 16, 16);
    fill(guest(EA), 64, 0xAA);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 16, 0x31) && all(guest(EA) + 16, 16, 0xEE) &&
          all(guest(EA) + 32, 32, 0x31), "LS overwrite: the record is not merged");

    /* 16. Exposure: an untracked host pointer to local store disables
     * merging at PUT and prevents snapshot capture at GET. */
    fill(guest(EA), SIZE, 0x71); get(c, LSA, EA, SIZE);
    __atomic_store_n(&c->ipm_ls_exposed, 1, __ATOMIC_RELEASE);
    fill(guest(EA), 64, 0xAA);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x71), "exposed context at PUT: the record is not merged");
    fill(guest(EA), SIZE, 0x72); get(c, LSA, EA, SIZE);
    __atomic_store_n(&c->ipm_ls_exposed, 0, __ATOMIC_RELEASE);
    fill(guest(EA), 64, 0xAA);
    put(c, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x72), "exposed context at GET: no record is created");

    /* 17. Resumed list mode: a PUT with allow_merge = 0 consumes the
     * eligibility of the bytes it writes, does not merge, and leaves a
     * disjoint range eligible. */
    fill(guest(EA), SIZE, 0x81); get(c, LSA, EA, SIZE);
    fill(guest(EA), 128, 0xAA);
    put_mode(c, LSA, EA, 64, 0);
    check(all(guest(EA), 64, 0x81), "mode 0: no merge, every byte written");
    fill(guest(EA), 32, 0x00);                        /* consumer clears bytes 0..31 */
    put_mode(c, LSA, EA, 64, 1);                      /* same bytes: overlap */
    check(all(guest(EA), 32, 0x81), "mode 0: bytes it wrote stay consumed for a later merge PUT");
    put_mode(c, LSA + 64, EA + 64, 64, 1);            /* disjoint: first PUT */
    check(all(guest(EA) + 64, 64, 0xAA), "mode 0: bytes it did not write stay eligible");

    /* 18. An issuer with no resident span (legacy overlay) does not merge a
     * range that 211 learned: its issuer resolves to none, so every byte is
     * written and a PPU store is not suppressed. */
    spu_context* y = job_new(211);
    y->resident_code[0].image_id = 0;                 /* no span: legacy overlay */
    y->resident_task = 1;
    fill(guest(EA), SIZE, 0x91); get(y, LSA, EA, SIZE);
    fill(guest(EA), 64, 0xAA);
    put(y, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x91), "no-span issuer copies every byte of a learned range");
    check(!spu_ipm_learned(KEY(EA, SIZE), -1, 0), "no-span issuer learns nothing");
    job_free(y);
    /* 19. Drive the production list walker and stall acknowledgement.
     * An initial issuer of 214 cannot lend its resumed GET to image 211. */
    spu_context* z = job_new(214);
    mfc_engine list_engine;
    mfc_engine_init(&list_engine);
    fill(guest(EA), SIZE, 0x42); get(z, LSA, EA, SIZE);
    spu_ls_write32(z, 0x1000, 0x80000000u);
    spu_ls_write32(z, 0x1004, 0);
    spu_ls_write32(z, 0x1008, SIZE);
    spu_ls_write32(z, 0x100C, EA);
    check(mfc_run_list(z, 0x1000, 2, LSA, 0, MFC_GET_CMD, 11) == 0 &&
          z->list_stall_mask == (1u << 11), "real list parks at its sentinel");
    z->image_id = z->resident_code[0].image_id = 211;
    check(mfc_list_stall_ack(&list_engine, z, 11) == 0 && !z->list_stall_mask,
          "real list acknowledges and drains its remainder");
    fill(guest(EA), 64, 0xAA);
    put(z, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x42), "resumed GET cannot retain a learned baseline");
    const uint32_t unlearned = 0xE0000;
    fill(guest(unlearned), 128, 0x54);
    spu_ls_write32(z, 0x1008, 128);
    spu_ls_write32(z, 0x100C, unlearned);
    z->image_id = z->resident_code[0].image_id = 214;
    check(mfc_run_list(z, 0x1000, 2, LSA, 0, MFC_GET_CMD, 11) == 0 &&
          z->list_stall_mask == (1u << 11), "unlearned real list parks");
    z->image_id = z->resident_code[0].image_id = 211;
    check(mfc_list_stall_ack(&list_engine, z, 11) == 0, "unlearned real list drains");
    fill(guest(unlearned), 128, 0xAA);
    put(z, LSA, unlearned, 128);
    check(all(guest(unlearned), 128, 0x54) &&
          !spu_ipm_learned(KEY(unlearned, 128), 211, 0),
          "resumed GET cannot train the acknowledging image");
    mfc_engine_destroy(&list_engine);
    job_free(z);

    /* 20. A plain context runs its image for its whole run. Image 214 is not
     * in the filter: its PUT writes every byte, as before, and the merge
     * helpers no longer look its state up. */
    spu_context* p = plain_new(214);
    unsigned lookups = g_state_lookups;
    fill(guest(EA), SIZE, 0xA1); get(p, LSA, EA, SIZE);
    fill(guest(EA), 64, 0xAA);                        /* PPU store mid-job */
    ls_fill(p, LSA + 5 * 64, 64, 0x5A);               /* the job changes node 5 */
    put(p, LSA, EA, SIZE);
    spu_ipm_invalidate(p, LSA, SIZE);
    spu_ipm_invalidate_ea(p, EA, SIZE);
    check(g_state_lookups == lookups, "filtered image: no merge state lookup at GET, PUT or invalidate");
    check(all(guest(EA), 5 * 64, 0xA1) && all(guest(EA) + 5 * 64, 64, 0x5A) &&
          all(guest(EA) + 6 * 64, SIZE - 6 * 64, 0xA1), "filtered image: the PUT writes every byte");
    check(!spu_ipm_learned(KEY(EA, SIZE), 214, 0), "filtered image learns nothing");
    check(spu_ipm_for(p)->next == 0, "filtered image: no record");

    /* 21. The same context now runs image 211. The flag is read again: the
     * GET makes a record and the PUT merges the range 211 learned (case 1). */
    p->image_id = 211;
    fill(guest(EA), SIZE, 0xA2); get(p, LSA, EA, SIZE);
    fill(guest(EA), 64, 0xAA);                        /* PPU store mid-job */
    put(p, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0xAA), "image change: a permitted image merges again");
    check(spu_ipm_for(p)->next == 1, "image change: the GET made a record");
    job_free(p);

    /* 22. The issuer image of these contexts can change: they keep every
     * record of the old path. */
    spu_context* q = plain_new(214); q->policy_mode = 1;
    check(keeps_records(q, LSA), "policy module context keeps its records"); job_free(q);
    q = plain_new(214); q->module_img_a00 = 1;
    check(keeps_records(q, LSA), "persistent module context keeps its records"); job_free(q);
    q = plain_new(214); q->resident_task = 1;
    check(keeps_records(q, LSA), "resident task context keeps its records"); job_free(q);
    q = plain_new(214); q->resident_ovl = 1;
    check(keeps_records(q, LSA), "legacy overlay context keeps its records"); job_free(q);
    q = plain_new(214); q->resident_code[1].image_id = 214;
    check(keeps_records(q, LSA), "resident code span context keeps its records"); job_free(q);
    q = plain_new(0);
    check(keeps_records(q, LSA), "image zero context keeps its records"); job_free(q);

    /* 23. Active-mask ring wrap, newest-first precedence and EA invalidation. */
    spu_context* w = job_new(211);
    spu_ipm_state* ws = spu_ipm_for(w);
    /* Teach (EA + SIZE, SIZE) first so slot 0 has a snapshot baseline after wrap. */
    fill(guest(EA + SIZE), SIZE, 0x60);
    get(w, LSA + SIZE, EA + SIZE, SIZE);
    put(w, LSA + SIZE, EA + SIZE, SIZE);
    spu_ipm_release(ws);
    ws->next = 63u;
    fill(guest(EA), 2 * SIZE, 0x61);
    get(w, LSA, EA, SIZE);                             /* slot 63 */
    get(w, LSA + SIZE, EA + SIZE, SIZE);               /* slot 0 (wrap) */
    check(ws->active_mask == ((1ULL << 63) | 1ULL), "active_mask tracks wrapped slots 63 and 0");
    fill(guest(EA), 64, 0xAA);
    fill(guest(EA + SIZE), 64, 0xBB);
    put(w, LSA, EA, SIZE);
    put(w, LSA + SIZE, EA + SIZE, SIZE);
    check(all(guest(EA), 64, 0xAA), "ring wrap: slot 63 merges");
    check(all(guest(EA + SIZE), 64, 0xBB), "ring wrap: slot 0 merges");
    spu_ipm_invalidate_ea(w, EA + 64, 64);
    check((ws->active_mask & (1ULL << 63)) == 0 && (ws->active_mask & 1ULL) != 0,
          "invalidate_ea clears matching slot bit only");
    fill(guest(EA), 64, 0xCC);
    put(w, LSA, EA, SIZE);
    check(all(guest(EA), 64, 0x61), "invalidate_ea disables merge on cleared slot");
    /* Synthetic newest-first check: two active slots covering the same range
     * with slot 0 older and slot 1 newer (next = 2). put_snap_mode must select
     * the newer slot (slot 1), not slot 0. */
    spu_ipm_release(ws);
    check(ws->active_mask == 0, "release zeroes active_mask");
    uint8_t* snap0 = (uint8_t*)calloc(1, 0x1000 + 0x200);
    uint8_t* snap1 = (uint8_t*)calloc(1, 0x1000 + 0x200);
    ws->records[0].ea = EA; ws->records[0].lsa = LSA; ws->records[0].size = SIZE;
    ws->records[0].cap = 0x1000; ws->records[0].snap = snap0; ws->records[0].has = 2;
    ws->records[1].ea = EA; ws->records[1].lsa = LSA; ws->records[1].size = SIZE;
    ws->records[1].cap = 0x1000; ws->records[1].snap = snap1; ws->records[1].has = 2;
    ws->next = 2u;
    ws->active_mask = 3ULL;
    uint8_t* picked = spu_ipm_put_snap_mode(w, LSA, EA, 64, 1);
    check(picked == snap1, "newest-first active_mask picks slot 1 over slot 0");
    job_free(w);
    job_free(x); job_free(c);
    check(g_spu_ipm_stat[0] >= 4 && g_spu_ipm_stat[1] > 0 && g_spu_ipm_stat[2] >= 1, "counters");
    printf(failures ? "FAILED %d\n" : "PASS\n", failures);
    return failures ? 1 : 0;
}
