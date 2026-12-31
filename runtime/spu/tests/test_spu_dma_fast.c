/* test_spu_dma_fast.c - value oracle for SPU_DMA_FAST.
 *
 * The lifted Havok job of MotorStorm (image 2) moves its data with
 * cellDmaLargeCmd. That function splits a size into chunks and writes six
 * MFC channels for each chunk, in this order: LSA, EAH, EAL, Size, TagID,
 * Cmd. This fixture issues the same sequence through spu_wrch. The driver
 * (tools/test_spu_dma_fast.py) runs the fixture with the short path off and
 * on.
 *
 * Two checks run.
 * 1. After each case the fixture prints a digest of all state that a DMA can
 *    change: guest memory, both local stores, tag status, list state, engine
 *    fields, counters. The driver compares the digests of the runs.
 * 2. Shadow copies of guest memory and of the local stores receive each
 *    plain command by the rule of the MFC. A byte of the real memory that
 *    differs from its shadow is a model error.
 *
 * Lists, atomics and tag reads are in the sequences too. They never run on
 * the short path. After each of them the shadows take the real bytes.
 *
 * The random cases stay inside two windows of guest memory: EA 0 to 0x180000,
 * and 64 KB on each side of the 4 GB line. A transfer that crosses that line
 * is mapped on each host, so a wrong copy changes bytes and does not crash.
 */
#include <assert.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#if defined(_MSC_VER) && defined(_DEBUG)
#include <crtdbg.h>             /* a failed assert of the debug CRT */
#endif

#define GUEST_WINDOW 0x180000u        /* bytes committed from EA 0 */
#define GUEST_TOP    0x100000000ull   /* the 4 GB line */
#define GUEST_SIDE   0x10000u         /* committed bytes on each side of the line */
#define GUEST_LOW    0x10000u         /* first EA of the data */
#define TAIL         60u              /* stable context bytes after ls_store */
#define DMA_ENTRY    0x1800u          /* pc of the writer inside its code span */

uint8_t* vm_base = NULL;
uint32_t ppu_vm_size;
#include "../spu_channels.c"
#include "../spu_interp.h"

/* A random EA leaves room for the largest size of pick_size, so each chunk
 * of a command stays inside the committed window. */
#define RANGE16      ((GUEST_WINDOW - GUEST_LOW - 0x10000) / 16)
_Static_assert(offsetof(spu_context, event_status) ==
               offsetof(spu_context, ls_store) + SPU_LS_SIZE + TAIL,
               "TAIL ends before event_status, which a DMA command may set");

static spu_context writer, peer;
static uint8_t* guest_base;
static int lax;                  /* SPU_DMA_LAX: the runtime has no form rule */
static uint8_t* shadow_guest;
static uint8_t* shadow_side;
static uint8_t* shadow_ls;
static uint8_t* shadow_pls;
static uint8_t tail_writer[TAIL], tail_peer[TAIL];
static uint64_t h;
static unsigned long long cases, model_errors, halts, hook_n, hook_sum;
static uint32_t rng = 0x12345678u;
static uint32_t last_stat, last_stall, last_atomic;
static int peer_resv;            /* the model: the peer holds a reservation */

static uint32_t rnd(void)
{
    uint32_t x = rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return rng = x;
}
static uint32_t rnd_below(uint32_t n) { return rnd() % n; }

/* ---- digest ---------------------------------------------------------- */
static void mix(const void* p, size_t n)
{
    const uint8_t* b = (const uint8_t*)p;
    size_t i;
    for (i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
}
static void mix_u32(uint32_t v) { mix(&v, sizeof v); }
static void mix_u64(uint64_t v) { mix(&v, sizeof v); }
/* Eight bytes per step for the large spans. */
static void mix_span(const void* p, size_t n)
{
    const uint64_t* w = (const uint64_t*)p;
    uint64_t v;
    size_t i;
    assert(n % 8 == 0);
    for (i = 0; i < n / 8; i++) {
        v = w[i];
        h ^= v * 0x9E3779B97F4A7C15ull;
        h = (h << 31 | h >> 33) * 0xBF58476D1CE4E5B9ull;
        h ^= v >> 29;
    }
}

/* The TAIL bytes after ls_store. The ls pointer is zero: it is an address,
 * and addresses change from one process to the next. */
static void tail_now(const spu_context* ctx, uint8_t out[TAIL])
{
    memcpy(out, ctx->ls_store + SPU_LS_SIZE, TAIL);
    memset(out, 0, sizeof ctx->ls);
}

static void digest_context(spu_context* ctx)
{
    mfc_engine* m = mfc_for(ctx);
    unsigned i;
    uint8_t tail[TAIL];
    mix_span(ctx->ls, SPU_LS_SIZE);
    tail_now(ctx, tail);
    mix(tail, TAIL);
    mix_u32(ctx->mfc_lsa); mix_u32(ctx->mfc_eah); mix_u32(ctx->mfc_eal);
    mix_u32(ctx->mfc_size); mix_u32(ctx->mfc_tag);
    mix_u32(ctx->mfc_tag_mask); mix_u32(ctx->mfc_tag_status);
    mix_u32(ctx->event_status); mix_u32(ctx->event_mask);
    mix_u32(ctx->resv_ea); mix_u32((uint32_t)ctx->resv_valid);
    mix_u32(ctx->atomic_stat); mix_u64(ctx->dbg_getllar);
    mix(ctx->resv_line, sizeof ctx->resv_line);
    mix_u32((uint32_t)ctx->image_id); mix_u32((uint32_t)ctx->policy_mode);
    mix_u32(ctx->list_stall_mask); mix_u32(ctx->list_stall_stat);
    mix(ctx->list_stall_elem_lsa, sizeof ctx->list_stall_elem_lsa);
    mix(ctx->list_stall_remaining, sizeof ctx->list_stall_remaining);
    mix(ctx->list_stall_dest_lsa, sizeof ctx->list_stall_dest_lsa);
    mix(ctx->list_stall_ea_base, sizeof ctx->list_stall_ea_base);
    mix(ctx->list_stall_cmd, sizeof ctx->list_stall_cmd);
    for (i = 0; i < 4; i++) {
        mix_u32(ctx->resident_code[i].lsa); mix_u32(ctx->resident_code[i].size);
        mix_u32(ctx->resident_code[i].source_ea);
        mix_u32((uint32_t)ctx->resident_code[i].image_id);
    }
    mix_u32(m->tag_completed); mix_u32(m->queue_count);
    mix_u64(m->last_ea); mix_u32(m->last_lsa); mix_u32(m->last_size);
    mix_u32(m->last_cmd); mix_u32(m->repeats);
    mix_u32((uint32_t)m->has_last_command);
    mix_u32(m->ipm.next);
    for (i = 0; i < SPU_IPM_RING; i++) {
        const spu_ipm_record* r = &m->ipm.records[i];
        mix_u32(r->ea); mix_u32(r->lsa); mix_u32(r->size); mix_u32(r->cap);
        mix_u32((uint32_t)r->has);
        if (r->has == 2 && r->snap) {
            /* The bytes the GET stored, then the consumed bits of that range. */
            mix(r->snap, r->size);
            mix(r->snap + r->cap, (r->size + 7u) / 8u);
        }
    }
}

static void digest_case(const char* mode, uint32_t index)
{
    unsigned i;
    h = 0xcbf29ce484222325ull;
    mix_span(vm_base, GUEST_WINDOW);
    mix_span(vm_base + (GUEST_TOP - GUEST_SIDE), 2 * GUEST_SIDE);
    digest_context(&writer);
    digest_context(&peer);
    mix_u32(g_wws_batch_gets);
    for (i = 0; i < 4; i++) mix_u64((uint64_t)g_spu_ipm_stat[i]);
    { extern int g_cri_video_dma; mix_u32((uint32_t)g_cri_video_dma); }
    mix_u64(hook_n); mix_u64(hook_sum); mix_u64(halts); mix_u64(model_errors);
    mix_u32(last_stat); mix_u32(last_stall); mix_u32(last_atomic);
    mix_span(s_ipm_keys, sizeof s_ipm_keys);
    cases++;
    printf("CASE %s %u %016llX\n", mode, index, (unsigned long long)h);
    fflush(stdout);          /* a line stays written when a mutant crashes */
}

/* ---- model ----------------------------------------------------------- */
static void report(const char* what, uint64_t at)
{
    if (model_errors < 40)
        printf("MODEL-ERROR %s at=0x%llX\n", what, (unsigned long long)at);
    fflush(stdout);
    model_errors++;
}
static size_t diff_at(const uint8_t* a, const uint8_t* b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) if (a[i] != b[i]) break;
    return i;
}
/* The bytes after ls_store must not change: ls, pc, status, image id. */
static void check_tail(spu_context* ctx, const uint8_t* tail, const char* who)
{
    if (!memcmp(ctx->ls_store + SPU_LS_SIZE, tail, TAIL)) return;
    report(who, diff_at(ctx->ls_store + SPU_LS_SIZE, tail, TAIL));
    memcpy(ctx->ls_store + SPU_LS_SIZE, tail, TAIL);
}
static void check_bytes(const char* what, const uint8_t* real, uint8_t* shadow,
                        size_t n, uint64_t base)
{
    if (!memcmp(real, shadow, n)) return;
    report(what, base + diff_at(real, shadow, n));
    memcpy(shadow, real, n);     /* the next command starts from the real bytes */
}
static void check_model(void)
{
    check_tail(&writer, tail_writer, "writer-tail");
    check_tail(&peer, tail_peer, "peer-tail");
    check_bytes("guest", vm_base, shadow_guest, GUEST_WINDOW, 0);
    check_bytes("guest-side", vm_base + (GUEST_TOP - GUEST_SIDE), shadow_side,
                2 * GUEST_SIDE, GUEST_TOP - GUEST_SIDE);
    check_bytes("writer-ls", writer.ls, shadow_ls, SPU_LS_SIZE, 0);
    check_bytes("peer-ls", peer.ls, shadow_pls, SPU_LS_SIZE, 0);
    if (peer_resv != (peer.resv_valid != 0)) {
        report("peer-resv", peer.resv_ea);
        peer_resv = peer.resv_valid != 0;
    }
}
/* The shadows take the real bytes. */
static void sync_model(void)
{
    memcpy(shadow_guest, vm_base, GUEST_WINDOW);
    memcpy(shadow_side, vm_base + (GUEST_TOP - GUEST_SIDE), 2 * GUEST_SIDE);
    memcpy(shadow_ls, writer.ls, SPU_LS_SIZE);
    memcpy(shadow_pls, peer.ls, SPU_LS_SIZE);
    peer_resv = peer.resv_valid != 0;
}
/* Address of a range of the shadow guest memory, or NULL outside the windows. */
static uint8_t* shadow_ea(uint32_t ea, uint32_t size)
{
    if ((uint64_t)ea + size <= GUEST_WINDOW) return shadow_guest + ea;
    if (ea >= (uint32_t)(GUEST_TOP - GUEST_SIDE) &&
        (uint64_t)ea + size <= GUEST_TOP + GUEST_SIDE)
        return shadow_side + (ea - (uint32_t)(GUEST_TOP - GUEST_SIDE));
    return NULL;
}
/* The rule of the MFC for one plain command: which forms move bytes.
 * SPU_DMA_LAX removes the form rule. */
static int plain_form_ok(uint32_t lsa_in, uint32_t ea32, uint32_t size, int get)
{
    uint32_t lsa = lsa_in & SPU_LS_MASK;
    if (lax) {
        if (size == 0 || size > 0x4000) return 0;
    } else {
        if (size == 0 || size > 0x4000 || (size >= 16 && (size & 15))) return 0;
        if (((lsa_in ^ ea32) & 15) || (!get && ea32 < GUEST_LOW)) return 0;
    }
    if ((uint64_t)lsa + size > SPU_LS_SIZE) return 0;
    if (!vm_base || (uint64_t)ea32 + size > GUEST_TOP) return 0;
    return 1;
}
static void model_plain(uint32_t lsa_in, uint32_t ea32, uint32_t size, int get)
{
    uint32_t lsa = lsa_in & SPU_LS_MASK;
    uint8_t* g = shadow_ea(ea32, size);
    uint8_t* l = shadow_ls + lsa;
    if (!g || !plain_form_ok(lsa_in, ea32, size, get)) return;
    if (get) memcpy(l, g, size);
    else {
        memcpy(g, l, size);
        /* The PUT ends a reservation of the peer on a line it touches. */
        if (peer_resv && (uint64_t)ea32 < (uint64_t)peer.resv_ea + MFC_ATOMIC_LINE &&
            (uint64_t)peer.resv_ea < (uint64_t)ea32 + size)
            peer_resv = 0;
    }
}

/* ---- commands -------------------------------------------------------- */
/* The six writes of row 0xAC18 of the lifted unit, in its order and with its
 * register forms: r8 = {EA high word, EA low word}, EAH = ori(r8, 0),
 * EAL = shlqbyi(r8, 4). */
static void issue(spu_context* ctx, uint32_t lsa, uint64_t ea, uint32_t size,
                  uint32_t tag, uint32_t cmd)
{
    u128 r8;
    memset(&r8, 0, sizeof r8);
    r8._u32[0] = (uint32_t)(ea >> 32);
    r8._u32[1] = (uint32_t)ea;
    spu_wrch(ctx, MFC_LSA, spu_splat_u32(lsa));
    spu_wrch(ctx, MFC_EAH, spu_ori(r8, 0));
    spu_wrch(ctx, MFC_EAL, spu_shlqbyi(r8, 4));
    spu_wrch(ctx, MFC_Size, spu_ori(spu_splat_u32(size), 0));
    spu_wrch(ctx, MFC_TagID, spu_splat_u32(tag));
    spu_wrch(ctx, MFC_Cmd, spu_splat_u32(cmd));
}
/* cellDmaLargeCmd with the chunk rule of row 0xAC18. Returns 1 when the
 * repeat bound halted the writer. */
static int dma_large_cmd(uint32_t lsa, uint64_t ea, uint32_t size, uint32_t tag,
                         uint32_t cmd)
{
    const int get = cmd == MFC_GET_CMD;
    uint32_t chunk, s = size, l = lsa;
    uint64_t e = ea;
    while (s) {
        int halted = 0;
        chunk = s > 16383 ? 16384 : s > 15 ? (s & ~15u) : s > 7 ? 8 : s > 3 ? 4 : s > 1 ? 2 : 1;
        if (setjmp(s_spu_halt_env) == 0) {
            s_spu_halt_armed = 1;
            issue(&writer, l, e, chunk, tag, cmd);
            s_spu_halt_armed = 0;
        } else {
            halted = 1;
            halts++;
        }
        if (!halted) model_plain(l, (uint32_t)e, chunk, get);
        check_tail(&writer, tail_writer, "writer-tail");
        if (halted) return 1;
        l += chunk; e += chunk; s -= chunk;
    }
    return 0;
}
/* Raw register writes before one command: a tag above 31, EAH not 0. */
static void dma_registers(uint32_t lsa, uint32_t eah, uint32_t eal, uint32_t size,
                          uint32_t tag, uint32_t cmd)
{
    spu_wrch(&writer, MFC_TagID, spu_splat_u32(tag));
    spu_wrch(&writer, MFC_LSA, spu_splat_u32(lsa));
    spu_wrch(&writer, MFC_EAL, spu_splat_u32(eal));
    spu_wrch(&writer, MFC_Size, spu_splat_u32(size));
    spu_wrch(&writer, MFC_EAH, spu_splat_u32(eah));
    spu_wrch(&writer, MFC_Cmd, spu_splat_u32(cmd));
    model_plain(lsa, eal, size, cmd == MFC_GET_CMD);
    check_tail(&writer, tail_writer, "writer-tail");
}
static void dma_atomic(spu_context* ctx, uint32_t cmd, uint32_t lsa, uint32_t line)
{
    issue(ctx, lsa, line, MFC_ATOMIC_LINE, 3, cmd);
    last_atomic = spu_rdch(ctx, MFC_RdAtomicStat)._u32[0];
    sync_model();               /* an atomic is not under test */
}
static void dma_list(int get, uint32_t n, int stall_at, uint32_t tag)
{
    const uint32_t lsa = 0x3F000, dest = 0x10000;
    uint32_t i, size, eal, word;
    for (i = 0; i < n; i++) {
        size = 16u * (1 + rnd_below(16));
        eal = GUEST_LOW + 16u * rnd_below((GUEST_WINDOW - GUEST_LOW - 0x8000) / 16);
        word = size | (i == (uint32_t)stall_at ? 0x80000000u : 0u);
        spu_ls_write32(&writer, lsa + 8u * i, word);
        spu_ls_write32(&writer, lsa + 8u * i + 4u, eal);
    }
    memcpy(shadow_ls, writer.ls, SPU_LS_SIZE);   /* the list is new in the local store */
    issue(&writer, dest, lsa, 8u * n, tag, get ? MFC_GETL_CMD : MFC_PUTL_CMD);
    sync_model();               /* a list is not under test */
}
static void dma_tag_wait(uint32_t tag)
{
    spu_wrch(&writer, MFC_WrTagMask, spu_splat_u32(1u << (tag & 0x1F)));
    if (rnd_below(2)) writer.event_mask |= 1u;
    spu_wrch(&writer, MFC_WrTagUpdate, spu_splat_u32(1 + rnd_below(2)));
    last_stat = spu_rdch(&writer, MFC_RdTagStat)._u32[0];
    if (writer.list_stall_stat)
        last_stall = spu_rdch(&writer, MFC_RdListStallStat)._u32[0];
}

/* ---- random parameters inside the ranges of the task ----------------- */
static uint32_t pick_size(void)
{
    static const uint32_t fixed[] = {16, 64, 96, 128, 304, 352};
    switch (rnd_below(20)) {
    case 0: case 1: return 1u << rnd_below(4);        /* 1, 2, 4, 8 */
    case 2: return 12;                                /* not a form of the MFC */
    case 3: return 0;
    case 4: case 5: case 6: case 7: case 8: case 9:
    case 10: case 11: case 12: case 13:
        return fixed[rnd_below(6)];
    case 14: case 15: case 16: case 17: case 18:
        return 16u * (1 + rnd_below(1024));           /* size & -16, size & r3 */
    default: return 16384 + 16u * rnd_below(2500);    /* size << 7: two chunks */
    }
}
static uint32_t pick_lsa(void)
{
    switch (rnd_below(12)) {
    case 0: return SPU_LS_SIZE - 16u * (1 + rnd_below(8));             /* the end */
    case 1: return 0xC00;                                              /* wws probe */
    case 2: return rnd();                                              /* any */
    default: return 0x40 + 16u * rnd_below((SPU_LS_SIZE - 0x80) / 16);  /* aligned */
    }
}
static uint64_t pick_ea(void)
{
    switch (rnd_below(16)) {
    case 0: case 1:                                        /* the 4 GB line */
        return GUEST_TOP - 0x8000 + 16u * rnd_below(0x1000);
    case 2:                                                /* EAH not 0 */
        return ((uint64_t)(1 + rnd_below(3)) << 32) |
               (GUEST_LOW + 16u * rnd_below(RANGE16));
    default:
        return GUEST_LOW + 16u * rnd_below(RANGE16);
    }
}
static uint32_t pick_tag(void)
{
    static const uint32_t tag[] = {0, 1, 2, 7, 14, 31, 32, 33, 47};
    return tag[rnd_below(9)];
}

/* ---- cases ----------------------------------------------------------- */
static void case_random(uint32_t index)
{
    uint32_t n = 1 + rnd_below(3), i;
    for (i = 0; i < n; i++) {
        uint32_t lsa = pick_lsa(), size = pick_size(), tag = pick_tag();
        uint64_t ea = pick_ea();
        int get = rnd_below(25) < 18;             /* 18 GET sites, 7 PUT sites */
        switch (rnd_below(10)) {
        case 0:
            dma_list(rnd_below(2), 1 + rnd_below(4), rnd_below(3) - 1, tag);
            break;
        case 1:
            dma_atomic(&writer, rnd_below(2) ? MFC_GETLLAR_CMD : MFC_PUTLLC_CMD,
                       0x2000, (uint32_t)pick_ea() & ~127u);
            break;
        case 2:
            dma_atomic(&peer, rnd_below(2) ? MFC_GETLLAR_CMD : MFC_PUTLLUC_CMD,
                       0x3000, (uint32_t)pick_ea() & ~127u);
            break;
        default:
            /* One PUT in four meets a line the peer reserved first. */
            if (!get && rnd_below(4) == 0) {
                dma_atomic(&peer, MFC_GETLLAR_CMD, 0x3000, (uint32_t)ea & ~127u);
                dma_large_cmd(lsa, ea, size, tag, MFC_PUT_CMD);
                if (rnd_below(2))
                    dma_atomic(&peer, MFC_PUTLLC_CMD, 0x3000, (uint32_t)ea & ~127u);
            } else {
                if (vm_base && rnd_below(40) == 0) {   /* no guest memory */
                    vm_base = NULL;
                    dma_large_cmd(lsa, ea, size, tag, get ? MFC_GET_CMD : MFC_PUT_CMD);
                    vm_base = guest_base;
                } else {
                    dma_large_cmd(lsa, ea, size, tag, get ? MFC_GET_CMD : MFC_PUT_CMD);
                }
            }
            break;
        }
    }
    if (rnd_below(5) == 0) dma_tag_wait(pick_tag());
    if (peer.resv_valid && rnd_below(3) == 0)
        dma_atomic(&peer, MFC_PUTLLC_CMD, 0x3000, peer.resv_ea);
    check_model();
    digest_case("random", index);
}

static void case_edge(uint32_t index)
{
    /* Static const forms: the first byte of each row is a flag. */
    static const struct { uint32_t lsa, size, tag, cmd, form; uint64_t ea; } c[] = {
        {0x1000, 0, 1, MFC_GET_CMD, 0, 0x20000},            /* size 0: malformed */
        {0x1000, 12, 1, MFC_PUT_CMD, 0, 0x20000},           /* 12: malformed */
        {0x1008, 16, 1, MFC_GET_CMD, 0, 0x20000},           /* LSA not aligned */
        {0x1000, 16, 1, MFC_GET_CMD, 0, 0x20008},           /* EA not aligned */
        {0x1000, 16, 1, MFC_PUT_CMD, 0, 0x8000},            /* PUT below 0x10000 */
        {0x1000, 16, 1, MFC_GET_CMD, 0, 0x8000},            /* GET below 0x10000 */
        {0x3FFF0, 64, 1, MFC_GET_CMD, 0, 0x20000},          /* LS overrun */
        {0x3FFF0, 64, 1, MFC_PUT_CMD, 0, 0x20000},          /* LS overrun */
        {0x40010, 16, 1, MFC_GET_CMD, 0, 0x20000},          /* LSA wraps */
        {0x1000, 0x1000, 1, MFC_GET_CMD, 0, 0xFFFFF800},    /* crosses 4 GB */
        {0x1000, 0x1000, 1, MFC_PUT_CMD, 0, 0xFFFFF800},    /* crosses 4 GB */
        {0x1000, 0x8000, 1, MFC_GET_CMD, 0, 0xFFFF8000},    /* last 32 KB */
        {0x1000, 0x1000, 1, MFC_GET_CMD, 0, 0x100000000ull},/* EAH 1: EA 0 */
        {0x1000, 16, 1, MFC_PUT_CMD, 0, 0x100020000ull},    /* EAH 1: low word */
        {0x1000, 16384, 1, MFC_GET_CMD, 0, 0x20000},        /* one full chunk */
        {0x1000, 16385, 1, MFC_GET_CMD, 0, 0x20000},        /* two chunks */
        {0x1000, 16383, 1, MFC_GET_CMD, 0, 0x20000},        /* 16368, 8, 4, 2, 1 */
        {0x1000, 40000, 1, MFC_PUT_CMD, 0, 0x20000},        /* three chunks */
        {0x1000, 1, 1, MFC_GET_CMD, 0, 0x20001},            /* 1 byte, odd EA */
        {0x1002, 2, 1, MFC_PUT_CMD, 0, 0x20002},            /* 2 bytes */
        {0x1004, 4, 1, MFC_GET_CMD, 0, 0x20004},            /* 4 bytes */
        {0x1008, 8, 1, MFC_PUT_CMD, 0, 0x20008},            /* 8 bytes */
        {0xC00, 16, 1, MFC_GET_CMD, 0, 0x20000},            /* wws probe */
        {0x400C00, 16, 1, MFC_GET_CMD, 0, 0x20000},         /* wws probe, LSA wraps */
        {0xC00, 16, 1, MFC_GET_CMD, 1, 0x20000},            /* no guest memory */
        {0x1000, 16, 0x25, MFC_GET_CMD, 2, 0x20000},        /* raw registers */
        {0x1000, 16, 0, MFC_GET_CMD, 3, 0x20000},           /* under a parked tag */
    };
    const uint32_t i = index % (uint32_t)(sizeof c / sizeof c[0]);
    switch (c[i].form) {
    case 1:
        vm_base = NULL;
        dma_large_cmd(c[i].lsa, c[i].ea, c[i].size, c[i].tag, c[i].cmd);
        vm_base = guest_base;
        break;
    case 2:
        dma_registers(c[i].lsa, (uint32_t)(c[i].ea >> 32), (uint32_t)c[i].ea,
                      c[i].size, c[i].tag, c[i].cmd);
        break;
    case 3:
        dma_list(1, 2, 0, c[i].tag);
        dma_large_cmd(c[i].lsa, c[i].ea, c[i].size, c[i].tag, c[i].cmd);
        dma_tag_wait(c[i].tag);
        spu_wrch(&writer, MFC_WrListStallAck, spu_splat_u32(c[i].tag));
        if (writer.list_stall_stat)
            last_stall = spu_rdch(&writer, MFC_RdListStallStat)._u32[0];
        sync_model();
        break;
    default:
        dma_large_cmd(c[i].lsa, c[i].ea, c[i].size, c[i].tag, c[i].cmd);
        break;
    }
    check_model();
    digest_case("edge", index);
}

static void case_list(uint32_t index)
{
    uint32_t tag = pick_tag();
    int stall = rnd_below(2);
    dma_list(rnd_below(2), 1 + rnd_below(4), stall ? 1 + (int)rnd_below(3) : -1, tag);
    if (stall) {
        if (rnd_below(2)) dma_large_cmd(pick_lsa(), pick_ea(), pick_size(), tag, MFC_GET_CMD);
        if (writer.list_stall_stat)
            last_stall = spu_rdch(&writer, MFC_RdListStallStat)._u32[0];
        dma_tag_wait(tag);
        spu_wrch(&writer, MFC_WrListStallAck, spu_splat_u32(tag));
        sync_model();           /* the rest of the list ran */
    }
    dma_tag_wait(tag);
    check_model();
    digest_case("list", index);
}

static void case_repeat(uint32_t index)
{
    /* The engine starts empty: the limit counts from the first issue. */
    spu_mfc_release(&writer);
    {
        const uint32_t size = 16u * (1 + index % 64u);
        const uint64_t ea = GUEST_LOW + 16u * (index % 4096u);
        const uint32_t cmd = index & 1 ? MFC_GET_CMD : MFC_PUT_CMD;
        uint32_t k;
        for (k = 0; k < 6; k++)
            dma_large_cmd(0x1000, ea, size, 7, cmd);
        spu_mfc_release(&writer);       /* a released engine forgets its last command */
        for (k = 0; k < 2; k++)
            dma_large_cmd(0x1000, ea, size, 7, cmd);
    }
    check_model();
    digest_case("repeat", index);
}

static void case_atomic(uint32_t index)
{
    uint32_t line = (GUEST_LOW + 128u * rnd_below((GUEST_WINDOW - GUEST_LOW) / 128)) & ~127u;
    uint32_t wline = (GUEST_LOW + 128u * rnd_below((GUEST_WINDOW - GUEST_LOW) / 128)) & ~127u;
    dma_atomic(&peer, MFC_GETLLAR_CMD, 0x3000, line);
    if (rnd_below(2)) dma_large_cmd(0x2000, wline, 128, pick_tag(), MFC_GET_CMD);
    dma_atomic(&peer, MFC_PUTLLC_CMD, 0x3000, line);
    dma_atomic(&writer, MFC_GETLLAR_CMD, 0x2000, wline);
    dma_atomic(&peer, MFC_GETLLAR_CMD, 0x3000, line);
    if (rnd_below(2)) dma_large_cmd(0x2000, line, 128, pick_tag(), MFC_PUT_CMD);
    dma_atomic(&peer, MFC_PUTLLC_CMD, 0x3000, line);   /* fails when the PUT ended the reservation */
    dma_atomic(&writer, MFC_PUTLLC_CMD, 0x2000, wline);
    dma_atomic(&peer, MFC_PUTLLUC_CMD, 0x3000, line);
    check_model();
    digest_case("atomic", index);
}

/* ---- setup ----------------------------------------------------------- */
static void map_guest(void)
{
    uint8_t* p;
    p = (uint8_t*)VirtualAlloc(NULL, (SIZE_T)(GUEST_TOP + GUEST_SIDE),
                              MEM_RESERVE, PAGE_NOACCESS);
    assert(p && "VirtualAlloc reserve");
    guest_base = p;
    vm_base = p;
    assert(VirtualAlloc(p, GUEST_WINDOW, MEM_COMMIT, PAGE_READWRITE));
    assert(VirtualAlloc(p + (GUEST_TOP - GUEST_SIDE), 2 * GUEST_SIDE, MEM_COMMIT,
                        PAGE_READWRITE));
}
static void put_hook(uint32_t ea, uint32_t size)
{
    hook_n++;
    hook_sum += (unsigned long long)ea * 131u + size;
}
static void fill_guest(void)
{
    uint32_t i;
    for (i = 0; i < GUEST_WINDOW; i += 4) {
        uint32_t v = rnd();
        memcpy(guest_base + i, &v, 4);
    }
    for (i = 0; i < 2 * GUEST_SIDE; i += 4) {
        uint32_t v = rnd();
        memcpy(guest_base + (GUEST_TOP - GUEST_SIDE) + i, &v, 4);
    }
}
static void fill_ls(void)
{
    uint32_t i;
    for (i = 0; i < SPU_LS_SIZE; i += 4) {
        uint32_t v = rnd();
        memcpy(writer.ls_store + i, &v, 4);
        v = rnd();
        memcpy(peer.ls_store + i, &v, 4);
    }
}

int main(int argc, char** argv)
{
    const char* mode = argc > 1 ? argv[1] : "all";
    const int dump = getenv("SPU_JOB_DUMP") != NULL;
    uint32_t i;
    lax = getenv("SPU_DMA_LAX") != NULL;
#if defined(_MSC_VER) && defined(_DEBUG)
    /* A failed assert of the debug CRT goes to stderr. It opens no dialog. */
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
    map_guest();
    fill_guest();
    spu_context_init(&writer, 0);
    writer.image_id = 2;
    writer.pc = DMA_ENTRY;
    spu_context_init(&peer, 1);
    peer.image_id = 5;
    fill_ls();
    memcpy(tail_writer, writer.ls_store + SPU_LS_SIZE, TAIL);
    memcpy(tail_peer, peer.ls_store + SPU_LS_SIZE, TAIL);
    shadow_guest = (uint8_t*)malloc(GUEST_WINDOW);
    shadow_side = (uint8_t*)malloc(2 * GUEST_SIDE);
    shadow_ls = (uint8_t*)malloc(SPU_LS_SIZE);
    shadow_pls = (uint8_t*)malloc(SPU_LS_SIZE);
    assert(shadow_guest && shadow_side && shadow_ls && shadow_pls);
    sync_model();
    g_spu_put_hook = put_hook;

    if (dump) {
        /* The job dump of image 2 from entry 0x1800, with one resident span. */
        writer.resident_code[0].lsa = 0x1000;
        writer.resident_code[0].size = 0x2000;
        writer.resident_code[0].source_ea = 0x300000;
        writer.resident_code[0].image_id = 2;
        spu_job_dump_probe(&writer, DMA_ENTRY);
    }

    if (!strcmp(mode, "all") || !strcmp(mode, "edge"))
    for (i = 0; i < 3 * 27; i++) case_edge(i);   /* 27 rows in the edge table */
    if (!strcmp(mode, "all") || !strcmp(mode, "random"))
        for (i = 0; i < 400; i++) case_random(i);
    if (!strcmp(mode, "all") || !strcmp(mode, "list"))
        for (i = 0; i < 60; i++) case_list(i);
    if (!strcmp(mode, "all") || !strcmp(mode, "repeat"))
        for (i = 0; i < 12; i++) case_repeat(i);
    if (!strcmp(mode, "all") || !strcmp(mode, "atomic"))
        for (i = 0; i < 30; i++) case_atomic(i);

    if (dump) {
        /* An address outside the span is an exit point. The next entry closes
         * the first job. The exit of the process closes the second. */
        spu_job_dump_probe(&writer, 0x30000);
        spu_job_dump_probe(&writer, DMA_ENTRY);
    }
    spu_mfc_release(&writer);
    spu_mfc_release(&peer);
    printf("SUMMARY cases=%llu model-errors=%llu halts=%llu\n",
           cases, model_errors, halts);
    fflush(stdout);
    if (dump) spu_job_dump_flush();
    return 0;
}

/* Host services that this fixture does not run. */
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
unsigned long long ps3_ms_now(void) { return 0; }
uint32_t g_ww_lo = 0xFFFFFFFFu, g_ww_hi = 0;
int g_resv_store_active = 0;
uint32_t g_barrier_sync_watch = 0;
void (*g_spurs_kernel_hook)(uint32_t) = 0;
uint32_t g_ydkj_spurs_ctx_ea = 0;
uint32_t g_ydkj_real_spurs_ea = 0;
uint32_t g_ydkj_real_taskset_ea = 0;
uint32_t g_ydkj_real_taskid = 0;
void spurs_ef_set_from_spu(uint32_t ea, uint16_t bits) { (void)ea; (void)bits; }
void ydkj_wake_all_event_flags(void) { }
void spurs_pm_build_context(spu_context* c, uint32_t a, uint32_t b, uint32_t d)
{
    (void)c; (void)a; (void)b; (void)d;
}
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
void spu_thread_publish_ctx(uint32_t tid, void* ctx) { (void)tid; (void)ctx; }
