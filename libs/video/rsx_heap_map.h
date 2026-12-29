/* The taken 64 KiB units of one graphics heap (rsx_d3d12_heap_pool.inc).
 * Plain C without a device: scripts/check_rsx_heap_pool.py tests it alone. */
#ifndef RSX_HEAP_MAP_H
#define RSX_HEAP_MAP_H
#include <stdint.h>

#define RSX_HEAP_UNIT  65536u                       /* the placement alignment of textures and buffers */
#define RSX_HEAP_UNITS 1024u                        /* the largest heap: 64 MiB */

typedef struct rsx_heap_map {
    uint64_t taken[RSX_HEAP_UNITS / 64u];
    uint32_t units, free_units;                     /* the size of this heap */
} rsx_heap_map;

static inline void rsx_heap_map_init(rsx_heap_map* m, uint32_t units)
{
    for (uint32_t i = 0; i < RSX_HEAP_UNITS / 64u; i++) m->taken[i] = 0;
    m->units = m->free_units = units < RSX_HEAP_UNITS ? units : RSX_HEAP_UNITS;
}
/* The units of a resource, or 0 when it is larger than a heap of `most` units. */
static inline uint32_t rsx_heap_map_units(uint64_t bytes, uint32_t most)
{
    return bytes && bytes <= (uint64_t)most * RSX_HEAP_UNIT ? (uint32_t)((bytes + RSX_HEAP_UNIT - 1u) / RSX_HEAP_UNIT) : 0u;
}
static inline int rsx_heap_map_is_taken(const rsx_heap_map* m, uint32_t unit)
{
    return (int)((m->taken[unit / 64u] >> (unit % 64u)) & 1u);
}
/* The first unit of the lowest free range of `units` units, now taken, or -1. */
static inline int rsx_heap_map_take(rsx_heap_map* m, uint32_t units)
{
    if (!units || units > m->free_units) return -1;
    for (uint32_t at = 0; at + units <= m->units;) {
        uint32_t end = at + units;
        while (end > at && !rsx_heap_map_is_taken(m, end - 1u)) end--;
        if (end > at) { at = end; continue; }       /* unit end-1 is taken: no range starts before it */
        for (uint32_t i = at; i < at + units; i++) m->taken[i / 64u] |= UINT64_C(1) << (i % 64u);
        m->free_units -= units;
        return (int)at;
    }
    return -1;
}
/* 1: the range was taken and is free now. 0: some unit was not taken (nothing changes). */
static inline int rsx_heap_map_give(rsx_heap_map* m, uint32_t first, uint32_t units)
{
    if (!units || first >= m->units || units > m->units - first) return 0;
    for (uint32_t i = first; i < first + units; i++) if (!rsx_heap_map_is_taken(m, i)) return 0;
    for (uint32_t i = first; i < first + units; i++) m->taken[i / 64u] &= ~(UINT64_C(1) << (i % 64u));
    m->free_units += units;
    return 1;
}
#endif
