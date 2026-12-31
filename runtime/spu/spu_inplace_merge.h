/* Optional scheduling workaround. This is not hardware DMA semantics.
 * Allocation reuse and mixed ownership within a 16-byte chunk remain unproven.
 * Keep this opt-in. Shared raw LS and host-published contexts are not eligible. */
#ifndef SPU_INPLACE_MERGE_H
#define SPU_INPLACE_MERGE_H
#include "spu_context.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif
#define SPU_IPM_KEYS 4096u
#define SPU_IPM_RING 64u

typedef struct spu_ipm_record {
    uint32_t ea, lsa, size, cap;
    uint8_t* snap;
    int has;
} spu_ipm_record;
typedef struct spu_ipm_state {
    spu_ipm_record records[SPU_IPM_RING];
    uint64_t active_mask;
    uint32_t next;
} spu_ipm_state;

static inline uint32_t spu_ipm_ctz64(uint64_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctzll(x);
#elif defined(_MSC_VER)
    unsigned long idx = 0;
    _BitScanForward64(&idx, x);
    return (uint32_t)idx;
#else
    uint32_t idx = 0;
    while ((x & 1u) == 0) { x >>= 1; ++idx; }
    return idx;
#endif
}

static inline uint32_t spu_ipm_clz64(uint64_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_clzll(x);
#elif defined(_MSC_VER)
    unsigned long idx = 0;
    _BitScanReverse64(&idx, x);
    return 63u - (uint32_t)idx;
#else
    uint32_t n = 0;
    while ((x & (1ULL << 63)) == 0) { x <<= 1; ++n; }
    return n;
#endif
}

/* The private MFC registry owns this state, including abandoned-stack cleanup.
 * Its single execution owner must stop before release or range cleanup. */
spu_ipm_state* spu_ipm_for(spu_context* spu);
int spu_ipm_on(void);
int spu_ipm_image_allowed(int image_id);
int spu_ipm_learned(uint64_t key, int image_id, int any_image);
void spu_ipm_learn(uint64_t key, int image_id);
extern long long g_spu_ipm_stat[4];

static inline void spu_ipm_release(spu_ipm_state* state)
{
    for (uint32_t i = 0; i < SPU_IPM_RING; ++i)
        free(state->records[i].snap);
    memset(state, 0, sizeof(*state));
}

/* Resident-code spans establish the issuer across staged-job entries.
 * Legacy overlays have no span here. Do not assign their PUTs to the primary
 * image. Image zero is a wildcard and does not establish an issuer. */
static inline int spu_ipm_issuing_image(const spu_context* spu)
{
    uint32_t pc = spu->pc & SPU_LS_MASK;
    for (unsigned r = 0; r < 4; ++r)
        if (spu->resident_code[r].image_id && pc >= spu->resident_code[r].lsa &&
            pc - spu->resident_code[r].lsa < spu->resident_code[r].size)
            return spu->resident_code[r].image_id;
    if (spu->resident_task || spu->resident_ovl || spu->image_id == 0) return -1;
    return spu->image_id;
}

/* One flag per context: can a PUT of this context merge or teach at all?
 * Only an image of SPU_INPLACE_MERGE_IMAGES merges or teaches (see
 * spu_ipm_put_snap_mode). A context keeps the old path when its issuer image
 * can change: a policy module, a persistent module, a resident task, a legacy
 * overlay, image zero, or a resident code span. Any other context keeps its
 * image for its whole run. When that image is not in the filter, its records
 * were filled and cleared without an effect, so the merge helpers leave the
 * context alone. The image part is read once per image of the context. */
static inline int spu_ipm_context_eligible(spu_context* spu)
{
    if (spu->policy_mode || spu->module_img_a00 || spu->resident_task || spu->resident_ovl ||
        spu->image_id == 0)
        return 1;
    for (unsigned r = 0; r < 4; ++r)
        if (spu->resident_code[r].image_id) return 1;
    if (spu->ipm_image != spu->image_id) {
        spu->ipm_image = spu->image_id;
        spu->ipm_image_ok = spu_ipm_image_allowed(spu->image_id);
    }
    return spu->ipm_image_ok;
}

static inline void spu_ipm_invalidate(spu_context* spu, uint32_t lsa, uint32_t size)
{
    if (!spu_ipm_on() || spu->ls != spu->ls_store) return;
    if (!spu_ipm_context_eligible(spu)) return;
    spu_ipm_state* state = spu_ipm_for(spu);
    uint64_t mask = state->active_mask;
    while (mask) {
        uint32_t i = spu_ipm_ctz64(mask);
        mask &= mask - 1u;
        spu_ipm_record* r = &state->records[i];
        if (r->has && lsa < r->lsa + r->size && r->lsa < lsa + size) {
            r->has = 0;
            state->active_mask &= ~(1ULL << i);
        }
    }
}

/* Storage controls have no LS operand. Invalidate EA aliases only. */
static inline void spu_ipm_invalidate_ea(spu_context* spu, uint32_t ea, uint32_t size)
{
    if (!spu_ipm_on() || spu->ls != spu->ls_store) return;
    if (!spu_ipm_context_eligible(spu)) return;
    spu_ipm_state* state = spu_ipm_for(spu);
    uint64_t mask = state->active_mask;
    while (mask) {
        uint32_t i = spu_ipm_ctz64(mask);
        mask &= mask - 1u;
        spu_ipm_record* r = &state->records[i];
        if (r->has && (uint64_t)ea < (uint64_t)r->ea + r->size &&
            (uint64_t)r->ea < (uint64_t)ea + size) {
            r->has = 0;
            state->active_mask &= ~(1ULL << i);
        }
    }
}

/* The code of a job outside of the filter runs. No PUT of its own can merge or
 * teach, and a job does not hand its local store to the next one: the GETs of
 * such a job need no record. The kernel and the policy module fetch input for
 * every job, and their code is in no span, so their GETs keep one. */
static inline int spu_ipm_foreign_job(const spu_context* spu)
{
    const uint32_t pc = spu->pc & SPU_LS_MASK;
    for (unsigned r = 0; r < 4; ++r)
        if (spu->resident_code[r].image_id && pc >= spu->resident_code[r].lsa &&
            pc - spu->resident_code[r].lsa < spu->resident_code[r].size)
            return !spu_ipm_image_allowed(spu->resident_code[r].image_id);
    return 0;
}

/* Capture every issuing image, including a kernel GET before a job PUT.
 * Keep bytes only for ranges learned by at least one permitted image. */
static inline void spu_ipm_note_get(spu_context* spu, uint32_t lsa, uint32_t ea,
                                    uint32_t size, const uint8_t* ls)
{
    if (!spu_ipm_context_eligible(spu)) return;
    spu_ipm_invalidate(spu, lsa, size);
    if (spu_ipm_foreign_job(spu)) return;
    if (!spu_ipm_on() || spu->ls != spu->ls_store || size < 16 || size > 0x10000u ||
        __atomic_load_n(&spu->ipm_ls_exposed, __ATOMIC_ACQUIRE)) return;
    spu_ipm_state* state = spu_ipm_for(spu);
    uint32_t idx = state->next++ & (SPU_IPM_RING - 1u);
    spu_ipm_record* r = &state->records[idx];
    r->ea = ea; r->lsa = lsa; r->size = size; r->has = 1;
    state->active_mask |= (1ULL << idx);
    if (!spu_ipm_learned(((uint64_t)ea << 32) | size, 0, 1)) return;
    if (r->cap < size) {
        free(r->snap);
        uint32_t cap = (size + 0xFFFu) & ~0xFFFu;
        r->snap = (uint8_t*)malloc(cap + cap / 8u);
        r->cap = r->snap ? cap : 0;
    }
    if (r->snap) {
        memcpy(r->snap, ls, size);
        memset(r->snap + r->cap, 0, (size + 7u) / 8u);
        r->has = 2;
    }
}

/* Consume merge eligibility for every written byte until a new GET.
 * A plain PUT also consumes it. A resumed list has no retained issuer, so it
 * must neither merge nor learn from the image that acknowledges the stall. */
static inline uint8_t* spu_ipm_put_snap_mode(spu_context* spu, uint32_t lsa, uint32_t ea,
                                            uint32_t size, int allow_merge)
{
    if (!spu_ipm_on() || spu->ls != spu->ls_store ||
        __atomic_load_n(&spu->ipm_ls_exposed, __ATOMIC_ACQUIRE)) return NULL;
    if (!spu_ipm_context_eligible(spu)) return NULL;
    spu_ipm_state* state = spu_ipm_for(spu);
    uint64_t mask = state->active_mask;
    if (!mask) return NULL;
    int image = allow_merge ? spu_ipm_issuing_image(spu) : -1;
    int allowed = allow_merge && spu_ipm_image_allowed(image);
    uint32_t newest = (state->next - 1u) & (SPU_IPM_RING - 1u);
    uint32_t shift = 63u - newest;
    uint64_t rot = shift ? ((mask << shift) | (mask >> (64u - shift))) : mask;
    spu_ipm_record* match = NULL;
    uint32_t match_idx = 0;
    while (rot) {
        uint32_t k = spu_ipm_clz64(rot);
        rot &= ~(1ULL << (63u - k));
        uint32_t idx = (newest - k) & (SPU_IPM_RING - 1u);
        spu_ipm_record* r = &state->records[idx];
        if (!r->has) {
            state->active_mask &= ~(1ULL << idx);
            continue;
        }
        if (lsa >= r->lsa && lsa + size <= r->lsa + r->size &&
            ea - r->ea == lsa - r->lsa) {
            if (!match) { match = r; match_idx = idx; }
        } else if ((lsa < r->lsa + r->size && r->lsa < lsa + size) ||
                   ((uint64_t)ea < (uint64_t)r->ea + r->size &&
                    (uint64_t)r->ea < (uint64_t)ea + size)) {
            r->has = 0;
            state->active_mask &= ~(1ULL << idx);
        }
    }
    if (match) {
        spu_ipm_record* r = match;
        uint64_t key = ((uint64_t)r->ea << 32) | r->size;
        int learned = allowed && spu_ipm_learned(key, image, 0);
        if (allowed && !learned) spu_ipm_learn(key, image);
        if (r->has == 2) {
            uint32_t offset = lsa - r->lsa, end = offset + size;
            uint8_t* consumed = r->snap + r->cap;
            int overlap = 0;
            for (uint32_t at = offset; at < end;) {
                uint32_t bit = at & 7u, count = 8u - bit;
                if (count > end - at) count = end - at;
                uint8_t mask = (uint8_t)(((1u << count) - 1u) << bit);
                overlap |= consumed[at >> 3] & mask;
                consumed[at >> 3] |= mask;
                at += count;
            }
            if (learned && !overlap) return r->snap + offset;
            memcpy(r->snap + offset, spu->ls + lsa, size);
        } else {
            r->has = 0;
            state->active_mask &= ~(1ULL << match_idx);
        }
        return NULL;
    }
    return NULL;
}

static inline uint8_t* spu_ipm_put_snap(spu_context* spu, uint32_t lsa, uint32_t ea,
                                       uint32_t size)
{
    return spu_ipm_put_snap_mode(spu, lsa, ea, size, 1);
}

/* Compare against GET bytes only while this subrange remains eligible.
 * Advance the written baseline, but do not grant eligibility to a repeated PUT. */
static inline void spu_ipm_copy(uint8_t* dst, const uint8_t* ls, uint32_t size,
                                uint8_t* snap)
{
    if (!snap) { memcpy(dst, ls, size); return; }
    long long skipped = 0;
    uint32_t o = 0;
    for (; o + 16 <= size; o += 16) {
        if (memcmp(ls + o, snap + o, 16)) memcpy(dst + o, ls + o, 16);
        else ++skipped;
    }
    for (; o < size; ++o) if (ls[o] != snap[o]) dst[o] = ls[o];
    memcpy(snap, ls, size);
    long long n = __atomic_add_fetch(&g_spu_ipm_stat[0], 1, __ATOMIC_RELAXED);
    long long total = __atomic_add_fetch(&g_spu_ipm_stat[1], skipped, __ATOMIC_RELAXED);
    if (skipped) {
        long long e = __atomic_add_fetch(&g_spu_ipm_stat[2], 1, __ATOMIC_RELAXED);
        if (e <= 16 || (e & 1023) == 0)
            fprintf(stderr, "[ipm] PUT #%lld size=%u skipped %lld unchanged chunk(s)"
                            " (merged puts=%lld, chunks skipped=%lld)\n", e, size, skipped, n, total);
    }
}
#ifdef __cplusplus
}
#endif
#endif
