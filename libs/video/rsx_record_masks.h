/* Masks of the flag arrays of a draw record (issue 333, item 2).
 *
 * A D3D12DrawRecord holds 16 texture units (640 bytes), 16 depth sample
 * views (640 bytes) and 16 render target indices. The walks of render_frame
 * read one flag of each unit and leave most units unset, so the lines of a
 * record meet the cache cold. A u32 mask names the set units; a walk of the
 * mask bits touches the set units only.
 *
 * The flags are the source of truth in both arms. Every writer of a flag
 * writes the mask bit of the unit in the same step: the two writers below,
 * or a zero of the whole array with the zero of its mask.
 *
 * RSX_RECORD_MASKS=0 (the default) keeps the old loops. They read the flags
 * and never use a mask. RSX_RECORD_MASKS=1 makes the loops walk the masks.
 *
 * RSX_RECORD_MASKS_CHECK=1 compares the masks of every draw record with its
 * flags once per batch and prints
 *     [recmask] masks=<0|1> records=<n> differ=<n>
 * differ must be 0 with RSX_RECORD_MASKS=0 and with 1. A nonzero count
 * names a writer that broke the rule above.
 *
 * RSX_RECORD_PREFETCH=1 brings the record RSX_RECORD_PREFETCH_AHEAD draws
 * ahead into the cache at the head of each walk of the records.
 *
 * Bound rule of the prefetch: the address is formed only for an index that
 * is below the count of records and below the capacity of the array. The
 * prefetch reads no value and changes no state. An index at or above either
 * limit returns before an address exists, so the prefetch never names a
 * record outside the array. */
#ifndef RSX_RECORD_MASKS_H
#define RSX_RECORD_MASKS_H
#include <stddef.h>
#include <string.h>

#include "rsx_env_once.h"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

#define RSX_RECORD_UNITS 16u
#define RSX_RECORD_ALL_UNITS 0xFFFFu
#define RSX_RECORD_PREFETCH_AHEAD 8u

static inline int rsx_record_masks_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = rsx_env_once("RSX_RECORD_MASKS"); on = e ? atoi(e) : 0; }
    return on;
}

static inline int rsx_record_masks_check_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = rsx_env_once("RSX_RECORD_MASKS_CHECK"); on = e ? atoi(e) : 0; }
    return on;
}

static inline int rsx_record_prefetch_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = rsx_env_once("RSX_RECORD_PREFETCH"); on = e ? atoi(e) : 0; }
    return on;
}

/* The flag of unit u and its bit of the mask, in one step. */
static inline void rsx_record_flag_write(int* flag, uint32_t* mask, unsigned u, int value)
{
    const uint32_t bit = 1u << u;
    if (value) *mask |= bit;
    else *mask &= ~bit;
    *flag = value != 0;
}

/* A render target index of unit u and its bit of the mask: -1 (and every
 * negative index) is no target. */
static inline void rsx_record_rt_write(int* rt, uint32_t* mask, unsigned u, int value)
{
    const uint32_t bit = 1u << u;
    if (value >= 0) *mask |= bit;
    else *mask &= ~bit;
    *rt = value;
}

/* The enabled flag of a depth sample view of unit u and its bit of the mask.
 * The view itself was filled (value 1) or cleared (value 0) by the caller. */
static inline void rsx_record_depth_write(uint32_t* mask, unsigned u, int value)
{
    const uint32_t bit = 1u << u;
    if (value) *mask |= bit;
    else *mask &= ~bit;
}

/* The mask of n flags (0 = clear) at stride bytes. The reference for a mask
 * that a writer maintains. */
static inline uint32_t rsx_record_flag_mask(const void* flags, size_t stride, unsigned n)
{
    uint32_t mask = 0;
    for (unsigned u = 0; u < n; u++)
        if (*(const int*)((const char*)flags + (size_t)u * stride)) mask |= 1u << u;
    return mask;
}

/* The mask of n render target indices (a negative index is none). */
static inline uint32_t rsx_record_rt_mask(const int* rt, unsigned n)
{
    uint32_t mask = 0;
    for (unsigned u = 0; u < n; u++)
        if (rt[u] >= 0) mask |= 1u << u;
    return mask;
}

/* The three flag arrays and the three masks of one record. tex_set points
 * at the set flag of unit 0 and depth_enabled at the enabled flag of unit
 * 0 (the first uint32_t of the view); the strides are in bytes. */
typedef struct {
    const void* tex_set;
    size_t tex_set_stride;
    const int* tex_rt;
    const void* depth_enabled;
    size_t depth_stride;
    uint32_t tex_set_mask;
    uint32_t tex_rt_mask;
    uint32_t depth_view_mask;
} rsx_record_mask_view;

/* The count of units whose mask bit differs from its flag. 0: the masks name
 * exactly the flags. */
static inline unsigned rsx_record_mask_diff(const rsx_record_mask_view* v)
{
    unsigned differ = 0;
    for (unsigned u = 0; u < RSX_RECORD_UNITS; u++) {
        const uint32_t bit = 1u << u;
        const char* tex_set = (const char*)v->tex_set + (size_t)u * v->tex_set_stride;
        if ((*(const int*)tex_set != 0) != ((v->tex_set_mask & bit) != 0)) differ++;
        if ((v->tex_rt[u] >= 0) != ((v->tex_rt_mask & bit) != 0)) differ++;
        const char* view = (const char*)v->depth_enabled + (size_t)u * v->depth_stride;
        if ((*(const uint32_t*)view != 0) != ((v->depth_view_mask & bit) != 0)) differ++;
    }
    return differ;
}

/* The index of the record to prefetch for the record at index d, or
 * RSX_RECORD_NO_INDEX when the rule above leaves no record. */
#define RSX_RECORD_NO_INDEX 0xFFFFFFFFu
static inline uint32_t rsx_record_prefetch_index(uint32_t d, uint32_t count, uint32_t capacity)
{
    if (d >= capacity) return RSX_RECORD_NO_INDEX;
    const uint32_t at = d + RSX_RECORD_PREFETCH_AHEAD;
    if (at >= count || at >= capacity) return RSX_RECORD_NO_INDEX;
    return at;
}

/* The address of the record to prefetch, or NULL when the bound rule of
 * rsx_record_prefetch_index gives no index. The address is inside the
 * array: its index is below the count of records and below the capacity.
 * count and capacity are in records. */
static inline const void* rsx_record_prefetch_address(const void* records, size_t stride,
                                                      uint32_t count, uint32_t capacity, uint32_t d)
{
    const uint32_t at = rsx_record_prefetch_index(d, count, capacity);
    if (at == RSX_RECORD_NO_INDEX) return NULL;
    return (const char*)records + (size_t)at * stride;
}

/* The prefetch of one record. It reads no value and changes no state. */
static inline void rsx_record_prefetch(const void* records, size_t stride,
                                       uint32_t count, uint32_t capacity, uint32_t d)
{
    const char* address = (const char*)rsx_record_prefetch_address(records, stride, count, capacity, d);
    if (!address) return;
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_prefetch(address, _MM_HINT_T0);
#elif defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(address, 0, 3);
#endif
}

#endif
