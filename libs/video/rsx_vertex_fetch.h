/*
 * ps3recomp - RSX guest vertex fetch
 *
 * Reading a vertex out of guest memory is RSX semantics, not host-API
 * semantics: big-endian components, the NV4097 type encodings, the vertex
 * frequency divisor, and the context-DMA bit in the array offset. Nothing
 * about it is specific to D3D12, Metal or anything else.
 *
 * It nevertheless existed twice -- once in rsx_d3d12_backend.c and again in
 * rsx_metal_backend.m, whose header openly said "ported from the D3D12
 * backend's read_vp_vertex" -- and the two copies had already drifted apart in
 * two ways that matter:
 *
 *   - A DISABLED attribute array must feed the constant vertex attribute
 *     register (NV4097_SET_VERTEX_DATA4F_M), exactly like glColor4f with the
 *     colour array switched off. The D3D12 copy learned this the hard way
 *     (defaulting to black multiplied Rubber Ducky's duck texture away); the
 *     Metal copy substituted caller-supplied literals and never read the
 *     register at all.
 *
 *   - A LOCAL (VRAM) array offset must resolve as local. Routing it through
 *     cellGcmResolveOffset lets the IO table win for any offset whose page the
 *     IO window also covers, and the array silently reads from empty main
 *     memory. The D3D12 copy resolves LOCAL explicitly; the Metal copy did
 *     not, which is that bug still sitting there.
 *
 * So this is the D3D12 version, which is the one that has met real games,
 * lifted out to a single definition. A third backend that needs vertices calls
 * this rather than porting the logic a third time.
 */
#ifndef PS3RECOMP_RSX_VERTEX_FETCH_H
#define PS3RECOMP_RSX_VERTEX_FETCH_H

#include "rsx_commands.h"
#include "rsx_vertex_decode_tables.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
#define RSX_VPLAN_F16C 1
#define RSX_VPLAN_SSE41 1
#include <smmintrin.h>
typedef float rsx_vplan_f32x4 __attribute__((vector_size(16)));
#else
#define RSX_VPLAN_F16C 0
#define RSX_VPLAN_SSE41 0
#endif
#if defined(__cplusplus)
#define RSX_VPLAN_TLS thread_local
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define RSX_VPLAN_TLS _Thread_local
#elif defined(_MSC_VER)
#define RSX_VPLAN_TLS __declspec(thread)
#else
#define RSX_VPLAN_TLS __thread
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#define RSX_VPLAN_INLINE __forceinline
#define RSX_VPLAN_NOINLINE __declspec(noinline)
#elif defined(__clang__) || defined(__GNUC__)
#define RSX_VPLAN_INLINE inline __attribute__((always_inline))
#define RSX_VPLAN_NOINLINE __attribute__((noinline))
#else
#define RSX_VPLAN_INLINE inline
#define RSX_VPLAN_NOINLINE
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#define RSX_VPLAN_ALIGN16 __declspec(align(16))
#elif defined(__clang__) || defined(__GNUC__)
#define RSX_VPLAN_ALIGN16 __attribute__((aligned(16)))
#else
#define RSX_VPLAN_ALIGN16
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Guest memory, and the RSX offset -> effective address resolvers.
 *
 * Declared here because every backend that reads guest data needs them, and
 * each one was otherwise carrying its own local `extern` block -- which is how
 * the Metal backend ended up with a use whose declaration lived inside a
 * duplicated fetch routine, and lost it when that duplicate was removed.
 *
 * location: 0 = MAIN (IO-mapped system memory), 1 = LOCAL (VRAM). Resolving
 * LOCAL through cellGcmResolveOffset instead lets the IO table shadow it; see
 * the note on rsx_fetch_attrib below. */
extern u8* vm_base;
u32 cellGcmResolveOffset(u32 offset);
u32 cellGcmResolveLocated(int location, u32 offset);

/* Big-endian scalar reads. Every component in a guest vertex array is stored
 * in the PS3's byte order, so these are the bottom of every fetch path. */
float rsx_rd_bef(const u8* p);      /* 4-byte IEEE float          */
float rsx_rd_half_be(const u8* p);  /* 2-byte IEEE half -> float  */

/* Fetch attribute `idx` (0..15) of vertex `vi` as a float4 into `out`.
 *
 * `out` is always fully written: when the attribute's array is disabled or
 * has a zero stride, it receives the constant vertex attribute register for
 * that slot, which is what the hardware feeds. Components the attribute does
 * not supply (size < 4) keep that register's value.
 *
 * Handles the frequency divisor (instancing) and resolves the array offset
 * through the correct context DMA. Reads guest memory; requires vm_base.
 */
void rsx_fetch_attrib(const rsx_state* st, int idx, u32 vi, float out[4]);

/* A draw owns immutable attribute declarations/current registers while it
 * expands vertices. Prepare those constants, the enabled slots and their
 * array bases once; the guest array bytes remain live for every vertex. The
 * output keeps all sixteen float4 slots and the scalar format/diagnostics.
 * Dense layouts (>8 arrays) retain scalar expansion to avoid redundant
 * constant copying. Reprepare after any declaration/current-register change.
 * No guest vertex data cache.
 *
 * Each active array's declaration (offset, location, stride, size, type,
 * frequency mode) is decoded once here as well, and its offset is resolved
 * once per prepare: cellGcmResolveLocated is linear inside one 1 MiB page
 * (cellGcmSys.c), so an element in the array's first page adds its byte
 * offset to that base and only one past it resolves its own offset, as the
 * scalar path does. An unrecognised type falls back to rsx_fetch_attrib. */
typedef struct rsx_vertex_value { float v[4]; } rsx_vertex_value;

typedef struct rsx_vertex_fetch_slot {
    u32 offset;      /* array offset without the context-DMA bit */
    u32 base;        /* cellGcmResolveLocated(location, offset): element 0's guest address */
    u32 stride;
    u32 frequency;   /* > 1: instanced (divide or modulo) */
    u32 type;        /* preserve unknown types for scalar fallback */
    u8 slot;         /* attribute index 0..15 */
    u8 location;     /* cellGcmResolveLocated location: 1 LOCAL, 0 MAIN */
    u8 n;            /* components read, 1..4 */
    u8 modulo;       /* frequency divider operation bit for this slot */
} rsx_vertex_fetch_slot;

typedef struct rsx_vertex_fetch_batch {
    const rsx_state* state;
    rsx_vertex_value constants[16];
    u8 active[16];
    u32 count;
    rsx_vertex_fetch_slot slots[8];   /* decoded when count <= 8 */
    int nofreq;                       /* VP_NOFREQ instancing kill-switch */
} rsx_vertex_fetch_batch;
void rsx_vertex_fetch_prepare(rsx_vertex_fetch_batch* batch, const rsx_state* st);
void rsx_fetch_vertex_prepared(const rsx_vertex_fetch_batch* batch, u32 vi,
                               rsx_vertex_value out[16]);

/* The same values as rsx_fetch_vertex_prepared, for only the attributes a
 * vertex program reads: out[k] receives attribute slot[k] (k < n), bit for bit
 * what out[slot[k]] of the full fetch holds. index_of[a] is the k that carries
 * attribute a, or -1 if none does; `slot` and `index_of` describe the same
 * set. Arrays nobody reads are not decoded: prepare resolved them once, and
 * the carried ones resolve an element only past their first page, as the
 * full fetch does. Saves copying all sixteen constant registers per vertex
 * when a program reads a few. */
void rsx_fetch_vertex_slots(const rsx_vertex_fetch_batch* batch, u32 vi,
                            const u8* slot, const s8* index_of, u32 n,
                            rsx_vertex_value* out);

/* Inline layout-specialized fetch plan for compact vertex layouts.
 * Decodes only carried attributes directly into output slot order without
 * cross-TU calls, index_of lookups, or redundant constant copies. Produces
 * bit-identical results to rsx_fetch_vertex_slots / rsx_fetch_attrib. */
typedef struct rsx_vertex_fetch_plan_slot {
    const u8* base_ptr;   /* vm_base + resolved base when vm_base != NULL */
    u32 offset;           /* array offset without context-DMA bit */
    u32 page_room;        /* 0x100000u - (offset & 0xFFFFFu); linear bound */
    u32 stride;
    u32 frequency;
    u32 type;             /* 1..7 decoded inline, else rsx_fetch_attrib */
    u8  dst_slot;         /* output index k in 0..layout_count-1 */
    u8  raw_slot;         /* RSX attribute index a in 0..15 */
    u8  location;         /* 1 LOCAL, 0 MAIN */
    u8  n;                /* components read, 1..4 */
    u8  modulo;           /* frequency divider operation bit */
} rsx_vertex_fetch_plan_slot;

typedef struct rsx_vertex_fetch_plan {
    const rsx_state* state;
    u32 count;            /* active carried slots (0..16) */
    u32 disabled_mask;    /* bit k set when carried slot k is disabled/zero-stride */
    u8  has_freq;         /* 1 if any active carried slot has frequency > 1 && !nofreq */
    u8  f16c;             /* cached CPU F16C capability when any active slot is type 3 */
    u8  sse41;            /* cached CPU SSSE3+SSE4.1 capability */
    rsx_vertex_fetch_plan_slot slots[16];
    rsx_vertex_value constants[16]; /* indexed by output slot k */
} rsx_vertex_fetch_plan;

static inline u32 rsx_vplan_ctz(u32 x)
{
#if defined(__clang__) || defined(__GNUC__)
    return (u32)__builtin_ctz(x);
#else
    u32 i = 0;
    while (!(x & 1u)) { x >>= 1; ++i; }
    return i;
#endif
}

static inline u32 rsx_vplan_bswap32(u32 w)
{
#if defined(__clang__) || defined(__GNUC__)
    return __builtin_bswap32(w);
#else
    return ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) |
           ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
#endif
}

static RSX_VPLAN_INLINE float rsx_vplan_rd_bef(const u8* p)
{
    u32 w;
    memcpy(&w, p, 4);
    w = rsx_vplan_bswap32(w);
    float f;
    memcpy(&f, &w, 4);
    return f;
}

static inline float rsx_vplan_rd_half_be(const u8* p)
{
    u16 h = (u16)(((u32)p[0] << 8) | p[1]);
    u32 sgn = (h >> 15) & 1u, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu, f;
    if (exp == 0)       f = sgn << 31;
    else if (exp == 31) f = (sgn << 31) | 0x7F800000u | (man << 13);
    else                f = (sgn << 31) | ((exp - 15u + 127u) << 23) | (man << 13);
    float o;
    memcpy(&o, &f, 4);
    return o;
}

static inline int rsx_vplan_nofreq(void)
{
    static RSX_VPLAN_TLS int vplan_nofreq = -1;
    if (vplan_nofreq < 0) vplan_nofreq = getenv("VP_NOFREQ") ? 1 : 0;
    return vplan_nofreq;
}

static inline int rsx_vplan_f16c(void)
{
    static RSX_VPLAN_TLS int vplan_f16c = -1;
    if (vplan_f16c < 0) {
#if RSX_VPLAN_F16C
        u32 a = 0, b = 0, c = 0, d = 0;
        __asm__("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
        vplan_f16c = 0;
        if (a >= 1u) {
            a = 1u; c = 0;
            __asm__("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
            if ((c & (1u << 29)) && (c & (1u << 27))) {
                u32 lo, hi;
                __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
                vplan_f16c = ((((u64)hi << 32) | lo) & 6u) == 6u;
            }
        }
#else
        vplan_f16c = 0;
#endif
    }
    return vplan_f16c;
}

static inline int rsx_vplan_sse41(void)
{
    static RSX_VPLAN_TLS int vplan_sse41 = -1;
    if (vplan_sse41 < 0) {
#if RSX_VPLAN_SSE41
        u32 a = 0, b = 0, c = 0, d = 0;
        __asm__("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
        vplan_sse41 = 0;
        if (a >= 1u) {
            a = 1u; c = 0;
            __asm__("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
            vplan_sse41 = ((c & ((1u << 9) | (1u << 19))) == ((1u << 9) | (1u << 19))) ? 1 : 0;
        }
#else
        vplan_sse41 = 0;
#endif
    }
    return vplan_sse41;
}

static inline void rsx_vertex_fetch_plan_init(rsx_vertex_fetch_plan* plan,
                                              const rsx_state* st,
                                              const u8* layout_slot,
                                              u32 layout_count)
{
    plan->state = st;
    plan->count = 0;
    plan->disabled_mask = 0;
    plan->has_freq = 0;
    plan->f16c = 0;
    plan->sse41 = (u8)rsx_vplan_sse41();
    const u8* base_mem = vm_base;
    for (u32 k = 0; k < layout_count; ++k) {
        const u32 a = layout_slot[k];
        const rsx_vertex_attrib* att = &st->vertex_attribs[a];
        if (att->enabled && att->stride) {
            u32 n = att->size ? att->size : 4u;
            if (n > 4u) n = 4u;
            const u32 type = att->type;
            if (!base_mem || (n < 4u && type != 6u))
                memcpy(&plan->constants[k], st->vertex_data4f[a], 16);
            const u32 off = att->offset & 0x7FFFFFFFu;
            const u8 loc = (att->offset & 0x80000000u) ? 0u : 1u;
            const u32 resolved = cellGcmResolveLocated(loc, off);
            rsx_vertex_fetch_plan_slot* s = &plan->slots[plan->count++];
            s->base_ptr = base_mem ? (base_mem + resolved) : NULL;
            s->offset = off;
            s->page_room = 0x100000u - (off & 0xFFFFFu);
            s->stride = att->stride;
            s->frequency = att->frequency;
            s->type = type;
            s->dst_slot = (u8)k;
            s->raw_slot = (u8)a;
            s->location = loc;
            s->n = (u8)n;
            s->modulo = (st->frequency_divider_op & (1u << a)) ? 1u : 0u;
            if (att->frequency > 1u && !rsx_vplan_nofreq()) plan->has_freq = 1u;
            if (type == 3u) plan->f16c = (u8)rsx_vplan_f16c();
        } else {
            plan->disabled_mask |= (1u << k);
            memcpy(&plan->constants[k], st->vertex_data4f[a], 16);
        }
    }
}

static RSX_VPLAN_INLINE void rsx_vplan_tail_const(float* o, const float* c, u32 n)
{
    if (n <= 1u) o[1] = c[1];
    if (n <= 2u) o[2] = c[2];
    if (n <= 3u) o[3] = c[3];
}

static RSX_VPLAN_NOINLINE void rsx_vplan_rd_half_be_n(const u8* p, u32 n, float* o)
{
    for (u32 k = 0; k < n; ++k) o[k] = rsx_vplan_rd_half_be(p + k * 2);
}

static RSX_VPLAN_INLINE void rsx_vplan_rd_half_n(const u8* p, u32 n, int use_f16c, float* o)
{
#if RSX_VPLAN_F16C
    if (use_f16c) {
        rsx_vplan_f32x4 v;
        if (n == 4u) {
            u64 x;
            memcpy(&x, p, 8);
            x = ((x >> 8) & 0x00FF00FF00FF00FFull) | ((x & 0x00FF00FF00FF00FFull) << 8);
            __asm__("vmovq %1, %0\n\tvcvtph2ps %0, %0" : "=x"(v) : "r"(x));
            memcpy(o, &v, 16);
        } else if (n == 3u) {
            u32 lo; u16 hi;
            memcpy(&lo, p, 4);
            memcpy(&hi, p + 4, 2);
            lo = ((lo >> 8) & 0x00FF00FFu) | ((lo & 0x00FF00FFu) << 8);
            hi = (u16)((hi >> 8) | (hi << 8));
            u64 x = (u64)lo | ((u64)hi << 32);
            __asm__("vmovq %1, %0\n\tvcvtph2ps %0, %0" : "=x"(v) : "r"(x));
            o[0] = v[0]; o[1] = v[1]; o[2] = v[2];
        } else if (n == 2u) {
            u32 lo;
            memcpy(&lo, p, 4);
            lo = ((lo >> 8) & 0x00FF00FFu) | ((lo & 0x00FF00FFu) << 8);
            __asm__("vmovd %1, %0\n\tvcvtph2ps %0, %0" : "=x"(v) : "r"(lo));
            o[0] = v[0]; o[1] = v[1];
        } else {
            u32 h = ((u32)p[0] << 8) | p[1];
            __asm__("vmovd %1, %0\n\tvcvtph2ps %0, %0" : "=x"(v) : "r"(h));
            o[0] = v[0];
        }
        return;
    }
#else
    (void)use_f16c;
#endif
    rsx_vplan_rd_half_be_n(p, n, o);
}

static RSX_VPLAN_INLINE float rsx_vplan_rd_s16n(const u8* p)
{
    const float v = (float)(s16)(((u32)p[0] << 8) | p[1]);
    return v * 0x1p-15f + v * 0x1.0002p-30f;
}

static RSX_VPLAN_INLINE float rsx_vplan_rd_s16(const u8* p)
{
    return (float)(s16)(((u32)p[0] << 8) | p[1]);
}
static RSX_VPLAN_INLINE void rsx_fetch_vertex_plan(const rsx_vertex_fetch_plan* plan,
                                                   u32 vi, u32 layout_count,
                                                   rsx_vertex_value* out)
{
    if (!vm_base) {
        for (u32 k = 0; k < layout_count; ++k) out[k] = plan->constants[k];
        return;
    }
    if (plan->disabled_mask) {
        for (u32 dm = plan->disabled_mask; dm; dm &= dm - 1u) {
            const u32 k = rsx_vplan_ctz(dm);
            out[k] = plan->constants[k];
        }
    }
    const u32 count = plan->count;
    const int has_freq = plan->has_freq;
    for (u32 i = 0; i < count; ++i) {
        const rsx_vertex_fetch_plan_slot* s = &plan->slots[i];
        const u32 dst = s->dst_slot;
        float* o = out[dst].v;
        const u32 type = s->type;
        if (type < 1u || type > 7u) {
            rsx_fetch_attrib(plan->state, (int)s->raw_slot, vi, o);
            continue;
        }
        u32 ei = vi;
        if (has_freq && s->frequency > 1u)
            ei = s->modulo ? (vi % s->frequency) : (vi / s->frequency);
        const u32 d = ei * s->stride;
        const u8* p = (d < s->page_room)
            ? (s->base_ptr + d)
            : (vm_base + cellGcmResolveLocated(s->location, s->offset + d));
        const u32 n = s->n;
        switch (type) {
        case 2:
            switch (n) {
            case 4:
                o[0] = rsx_vplan_rd_bef(p);
                o[1] = rsx_vplan_rd_bef(p + 4);
                o[2] = rsx_vplan_rd_bef(p + 8);
                o[3] = rsx_vplan_rd_bef(p + 12);
                break;
            case 3:
                o[0] = rsx_vplan_rd_bef(p);
                o[1] = rsx_vplan_rd_bef(p + 4);
                o[2] = rsx_vplan_rd_bef(p + 8);
                o[3] = plan->constants[dst].v[3];
                break;
            case 2:
                o[0] = rsx_vplan_rd_bef(p);
                o[1] = rsx_vplan_rd_bef(p + 4);
                o[2] = plan->constants[dst].v[2];
                o[3] = plan->constants[dst].v[3];
                break;
            default:
                o[0] = rsx_vplan_rd_bef(p);
                o[1] = plan->constants[dst].v[1];
                o[2] = plan->constants[dst].v[2];
                o[3] = plan->constants[dst].v[3];
                break;
            }
            break;
        case 4:
            switch (n) {
            case 4:
                o[0] = rsx_vtx_ub_unorm.f[p[0]];
                o[1] = rsx_vtx_ub_unorm.f[p[1]];
                o[2] = rsx_vtx_ub_unorm.f[p[2]];
                o[3] = rsx_vtx_ub_unorm.f[p[3]];
                break;
            case 3:
                o[0] = rsx_vtx_ub_unorm.f[p[0]];
                o[1] = rsx_vtx_ub_unorm.f[p[1]];
                o[2] = rsx_vtx_ub_unorm.f[p[2]];
                o[3] = plan->constants[dst].v[3];
                break;
            case 2:
                o[0] = rsx_vtx_ub_unorm.f[p[0]];
                o[1] = rsx_vtx_ub_unorm.f[p[1]];
                o[2] = plan->constants[dst].v[2];
                o[3] = plan->constants[dst].v[3];
                break;
            default:
                o[0] = rsx_vtx_ub_unorm.f[p[0]];
                o[1] = plan->constants[dst].v[1];
                o[2] = plan->constants[dst].v[2];
                o[3] = plan->constants[dst].v[3];
                break;
            }
            break;
        case 3:
            if (n < 4u) rsx_vplan_tail_const(o, plan->constants[dst].v, n);
            rsx_vplan_rd_half_n(p, n, plan->f16c, o);
            break;
        case 6: {
            u32 w;
            memcpy(&w, p, 4);
            w = rsx_vplan_bswap32(w);
            o[0] = rsx_vtx_cmp11.f[w & 0x7FFu];
            o[1] = rsx_vtx_cmp11.f[(w >> 11) & 0x7FFu];
            o[2] = rsx_vtx_cmp10.f[(w >> 22) & 0x3FFu];
            o[3] = 1.0f;
            break;
        }
        case 1:
            switch (n) {
            case 4:
                o[0] = rsx_vplan_rd_s16n(p);
                o[1] = rsx_vplan_rd_s16n(p + 2);
                o[2] = rsx_vplan_rd_s16n(p + 4);
                o[3] = rsx_vplan_rd_s16n(p + 6);
                break;
            case 3:
                o[0] = rsx_vplan_rd_s16n(p);
                o[1] = rsx_vplan_rd_s16n(p + 2);
                o[2] = rsx_vplan_rd_s16n(p + 4);
                o[3] = plan->constants[dst].v[3];
                break;
            case 2:
                o[0] = rsx_vplan_rd_s16n(p);
                o[1] = rsx_vplan_rd_s16n(p + 2);
                o[2] = plan->constants[dst].v[2];
                o[3] = plan->constants[dst].v[3];
                break;
            default:
                o[0] = rsx_vplan_rd_s16n(p);
                o[1] = plan->constants[dst].v[1];
                o[2] = plan->constants[dst].v[2];
                o[3] = plan->constants[dst].v[3];
                break;
            }
            break;
        case 5:
            switch (n) {
            case 4:
                o[0] = rsx_vplan_rd_s16(p);
                o[1] = rsx_vplan_rd_s16(p + 2);
                o[2] = rsx_vplan_rd_s16(p + 4);
                o[3] = rsx_vplan_rd_s16(p + 6);
                break;
            case 3:
                o[0] = rsx_vplan_rd_s16(p);
                o[1] = rsx_vplan_rd_s16(p + 2);
                o[2] = rsx_vplan_rd_s16(p + 4);
                o[3] = plan->constants[dst].v[3];
                break;
            case 2:
                o[0] = rsx_vplan_rd_s16(p);
                o[1] = rsx_vplan_rd_s16(p + 2);
                o[2] = plan->constants[dst].v[2];
                o[3] = plan->constants[dst].v[3];
                break;
            default:
                o[0] = rsx_vplan_rd_s16(p);
                o[1] = plan->constants[dst].v[1];
                o[2] = plan->constants[dst].v[2];
                o[3] = plan->constants[dst].v[3];
                break;
            }
            break;
        default: /* 7: UB256 */
            switch (n) {
            case 4:
                o[0] = (float)p[0]; o[1] = (float)p[1]; o[2] = (float)p[2]; o[3] = (float)p[3];
                break;
            case 3:
                o[0] = (float)p[0]; o[1] = (float)p[1]; o[2] = (float)p[2];
                o[3] = plan->constants[dst].v[3];
                break;
            case 2:
                o[0] = (float)p[0]; o[1] = (float)p[1];
                o[2] = plan->constants[dst].v[2]; o[3] = plan->constants[dst].v[3];
                break;
            default:
                o[0] = (float)p[0];
                o[1] = plan->constants[dst].v[1]; o[2] = plan->constants[dst].v[2]; o[3] = plan->constants[dst].v[3];
                break;
            }
            break;
        }
    }
}

#if RSX_VPLAN_SSE41
/* Bit-exact match to rsx_vplan_rd_half_be when F16C is absent: subnormals
 * flush to signed zero and Inf/NaN payloads are preserved verbatim. */
static RSX_VPLAN_INLINE __attribute__((target("sse4.1"))) __m128i
rsx_vplan_f16_bits_sse41(__m128i h)
{
    const __m128i sgn = _mm_slli_epi32(_mm_and_si128(h, _mm_set1_epi32(0x8000)), 16);
    const __m128i exp = _mm_srli_epi32(_mm_and_si128(h, _mm_set1_epi32(0x7C00)), 10);
    const __m128i man = _mm_slli_epi32(_mm_and_si128(h, _mm_set1_epi32(0x03FF)), 13);
    const __m128i is_zero = _mm_cmpeq_epi32(exp, _mm_setzero_si128());
    const __m128i is_inf = _mm_cmpeq_epi32(exp, _mm_set1_epi32(31));
    const __m128i norm = _mm_or_si128(
        _mm_slli_epi32(_mm_add_epi32(exp, _mm_set1_epi32(112)), 23), man);
    const __m128i infn = _mm_or_si128(_mm_set1_epi32(0x7F800000), man);
    __m128i body = _mm_blendv_epi8(norm, infn, is_inf);
    body = _mm_andnot_si128(is_zero, body);
    return _mm_or_si128(sgn, body);
}

#define RSX_VPLAN_SLOT_LOOP(BODY) do {                                      \
    if (linear_p) {                                                         \
        const u8* p = linear_p;                                             \
        for (u32 v = 0; v < tile_n; ++v, p += stride, o += o_stride) {      \
            BODY;                                                           \
        }                                                                   \
    } else {                                                                \
        for (u32 v = 0; v < tile_n; ++v, o += o_stride) {                   \
            const u8* p = ptrs[v];                                          \
            BODY;                                                           \
        }                                                                   \
    }                                                                       \
} while (0)

static RSX_VPLAN_INLINE __attribute__((target("sse4.1"))) void
rsx_vplan_decode_slot_sse41(const rsx_vertex_fetch_plan* plan,
                            const rsx_vertex_fetch_plan_slot* s,
                            const u8* linear_p, const u8* const* ptrs,
                            u32 tile_n, u32 layout_count,
                            rsx_vertex_value* tile)
{
    const u32 dst = s->dst_slot;
    const u32 stride = s->stride;
    const u32 o_stride = layout_count * 4u;
    const u32 n = s->n;
    float* o = tile[dst].v;
    const __m128i ci = _mm_loadu_si128((const __m128i*)plan->constants[dst].v);
    const __m128 cf = _mm_castsi128_ps(ci);

    switch (s->type) {
    case 2: { /* f32 BE */
        const __m128i shuf32 = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4,
                                             11, 10, 9, 8, 15, 14, 13, 12);
        switch (n) {
        case 4:
            RSX_VPLAN_SLOT_LOOP({
                __m128i v = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p), shuf32);
                _mm_storeu_si128((__m128i*)o, v);
            });
            break;
        case 3:
            RSX_VPLAN_SLOT_LOOP({
                u32 w2;
                memcpy(&w2, p + 8, 4);
                __m128i v = _mm_insert_epi32(_mm_loadl_epi64((const __m128i*)p), (int)w2, 2);
                v = _mm_shuffle_epi8(v, shuf32);
                _mm_storeu_si128((__m128i*)o, _mm_blend_epi16(v, ci, 0xC0));
            });
            break;
        case 2:
            RSX_VPLAN_SLOT_LOOP({
                __m128i v = _mm_shuffle_epi8(_mm_loadl_epi64((const __m128i*)p), shuf32);
                _mm_storeu_si128((__m128i*)o, _mm_blend_epi16(v, ci, 0xF0));
            });
            break;
        default:
            RSX_VPLAN_SLOT_LOOP({
                u32 w0;
                memcpy(&w0, p, 4);
                w0 = rsx_vplan_bswap32(w0);
                _mm_storeu_si128((__m128i*)o, _mm_insert_epi32(ci, (int)w0, 0));
            });
            break;
        }
        break;
    }
    case 4: { /* unorm8: bit-exact x / 255.0f */
        const __m128 k_hi = _mm_set1_ps(0x1p-8f);
        const __m128 k_lo = _mm_set1_ps(0x1.010102p-16f);
        switch (n) {
        case 4:
            RSX_VPLAN_SLOT_LOOP({
                u32 raw;
                memcpy(&raw, p, 4);
                __m128 f = _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)raw)));
                f = _mm_add_ps(_mm_mul_ps(f, k_hi), _mm_mul_ps(f, k_lo));
                _mm_storeu_ps(o, f);
            });
            break;
        case 3:
            RSX_VPLAN_SLOT_LOOP({
                u32 raw = (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16);
                __m128 f = _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)raw)));
                f = _mm_add_ps(_mm_mul_ps(f, k_hi), _mm_mul_ps(f, k_lo));
                _mm_storeu_ps(o, _mm_blend_ps(f, cf, 0x8));
            });
            break;
        case 2:
            RSX_VPLAN_SLOT_LOOP({
                u16 raw;
                memcpy(&raw, p, 2);
                __m128 f = _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)raw)));
                f = _mm_add_ps(_mm_mul_ps(f, k_hi), _mm_mul_ps(f, k_lo));
                _mm_storeu_ps(o, _mm_blend_ps(f, cf, 0xC));
            });
            break;
        default:
            RSX_VPLAN_SLOT_LOOP({
                _mm_storeu_ps(o, _mm_blend_ps(_mm_set_ss(rsx_vtx_ub_unorm.f[p[0]]), cf, 0xE));
            });
            break;
        }
        break;
    }
    case 3: { /* f16 BE */
        if (plan->f16c) {
            switch (n) {
            case 4:
                RSX_VPLAN_SLOT_LOOP({
                    u64 x;
                    __m128 v;
                    memcpy(&x, p, 8);
                    x = ((x >> 8) & 0x00FF00FF00FF00FFull) | ((x & 0x00FF00FF00FF00FFull) << 8);
                    __asm__("vmovq %1, %0\n\tvcvtph2ps %0, %0" : "=x"(v) : "r"(x));
                    _mm_storeu_ps(o, v);
                });
                break;
            case 3:
                RSX_VPLAN_SLOT_LOOP({
                    u32 lo; u16 hi;
                    __m128 v;
                    memcpy(&lo, p, 4);
                    memcpy(&hi, p + 4, 2);
                    lo = ((lo >> 8) & 0x00FF00FFu) | ((lo & 0x00FF00FFu) << 8);
                    hi = (u16)((hi >> 8) | (hi << 8));
                    u64 x = (u64)lo | ((u64)hi << 32);
                    __asm__("vmovq %1, %0\n\tvcvtph2ps %0, %0" : "=x"(v) : "r"(x));
                    _mm_storeu_ps(o, _mm_blend_ps(v, cf, 0x8));
                });
                break;
            case 2:
                RSX_VPLAN_SLOT_LOOP({
                    u32 lo;
                    __m128 v;
                    memcpy(&lo, p, 4);
                    lo = ((lo >> 8) & 0x00FF00FFu) | ((lo & 0x00FF00FFu) << 8);
                    __asm__("vmovd %1, %0\n\tvcvtph2ps %0, %0" : "=x"(v) : "r"(lo));
                    _mm_storeu_ps(o, _mm_blend_ps(v, cf, 0xC));
                });
                break;
            default:
                RSX_VPLAN_SLOT_LOOP({
                    u32 h = ((u32)p[0] << 8) | p[1];
                    __m128 v;
                    __asm__("vmovd %1, %0\n\tvcvtph2ps %0, %0" : "=x"(v) : "r"(h));
                    _mm_storeu_ps(o, _mm_blend_ps(v, cf, 0xE));
                });
                break;
            }
        } else {
            const __m128i shuf16 = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6,
                                                 -1, -1, -1, -1, -1, -1, -1, -1);
            switch (n) {
            case 4:
                RSX_VPLAN_SLOT_LOOP({
                    __m128i h = _mm_cvtepu16_epi32(
                        _mm_shuffle_epi8(_mm_loadl_epi64((const __m128i*)p), shuf16));
                    _mm_storeu_si128((__m128i*)o, rsx_vplan_f16_bits_sse41(h));
                });
                break;
            case 3:
                RSX_VPLAN_SLOT_LOOP({
                    u32 lo; u16 hi;
                    memcpy(&lo, p, 4);
                    memcpy(&hi, p + 4, 2);
                    __m128i raw = _mm_insert_epi16(_mm_cvtsi32_si128((int)lo), (int)hi, 2);
                    __m128i h = _mm_cvtepu16_epi32(_mm_shuffle_epi8(raw, shuf16));
                    _mm_storeu_si128((__m128i*)o,
                        _mm_blend_epi16(rsx_vplan_f16_bits_sse41(h), ci, 0xC0));
                });
                break;
            case 2:
                RSX_VPLAN_SLOT_LOOP({
                    u32 lo;
                    memcpy(&lo, p, 4);
                    __m128i h = _mm_cvtepu16_epi32(
                        _mm_shuffle_epi8(_mm_cvtsi32_si128((int)lo), shuf16));
                    _mm_storeu_si128((__m128i*)o,
                        _mm_blend_epi16(rsx_vplan_f16_bits_sse41(h), ci, 0xF0));
                });
                break;
            default:
                RSX_VPLAN_SLOT_LOOP({
                    u32 h = ((u32)p[0] << 8) | p[1];
                    __m128i v = rsx_vplan_f16_bits_sse41(_mm_cvtsi32_si128((int)h));
                    _mm_storeu_si128((__m128i*)o, _mm_blend_epi16(v, ci, 0xFC));
                });
                break;
            }
        }
        break;
    }
    case 6: { /* CMP: signed 11/11/10-bit packed BE word */
        RSX_VPLAN_SLOT_LOOP({
            u32 w;
            memcpy(&w, p, 4);
            w = rsx_vplan_bswap32(w);
            o[0] = rsx_vtx_cmp11.f[w & 0x7FFu];
            o[1] = rsx_vtx_cmp11.f[(w >> 11) & 0x7FFu];
            o[2] = rsx_vtx_cmp10.f[(w >> 22) & 0x3FFu];
            o[3] = 1.0f;
        });
        break;
    }
    case 1: { /* snorm16 BE: bit-exact s / 32767.0f */
        const __m128i shuf16 = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6,
                                             -1, -1, -1, -1, -1, -1, -1, -1);
        const __m128 k_hi = _mm_set1_ps(0x1p-15f);
        const __m128 k_lo = _mm_set1_ps(0x1.0002p-30f);
        switch (n) {
        case 4:
            RSX_VPLAN_SLOT_LOOP({
                __m128i v = _mm_shuffle_epi8(_mm_loadl_epi64((const __m128i*)p), shuf16);
                __m128 f = _mm_cvtepi32_ps(_mm_cvtepi16_epi32(v));
                f = _mm_add_ps(_mm_mul_ps(f, k_hi), _mm_mul_ps(f, k_lo));
                _mm_storeu_ps(o, f);
            });
            break;
        case 3:
            RSX_VPLAN_SLOT_LOOP({
                u32 lo; u16 hi;
                memcpy(&lo, p, 4);
                memcpy(&hi, p + 4, 2);
                __m128i raw = _mm_insert_epi16(_mm_cvtsi32_si128((int)lo), (int)hi, 2);
                __m128 f = _mm_cvtepi32_ps(_mm_cvtepi16_epi32(_mm_shuffle_epi8(raw, shuf16)));
                f = _mm_add_ps(_mm_mul_ps(f, k_hi), _mm_mul_ps(f, k_lo));
                _mm_storeu_ps(o, _mm_blend_ps(f, cf, 0x8));
            });
            break;
        case 2:
            RSX_VPLAN_SLOT_LOOP({
                u32 lo;
                memcpy(&lo, p, 4);
                __m128i raw = _mm_cvtsi32_si128((int)lo);
                __m128 f = _mm_cvtepi32_ps(_mm_cvtepi16_epi32(_mm_shuffle_epi8(raw, shuf16)));
                f = _mm_add_ps(_mm_mul_ps(f, k_hi), _mm_mul_ps(f, k_lo));
                _mm_storeu_ps(o, _mm_blend_ps(f, cf, 0xC));
            });
            break;
        default:
            RSX_VPLAN_SLOT_LOOP({
                _mm_storeu_ps(o, _mm_blend_ps(_mm_set_ss(rsx_vplan_rd_s16n(p)), cf, 0xE));
            });
            break;
        }
        break;
    }
    case 5: { /* sint16 BE */
        const __m128i shuf16 = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6,
                                             -1, -1, -1, -1, -1, -1, -1, -1);
        switch (n) {
        case 4:
            RSX_VPLAN_SLOT_LOOP({
                __m128i v = _mm_shuffle_epi8(_mm_loadl_epi64((const __m128i*)p), shuf16);
                _mm_storeu_ps(o, _mm_cvtepi32_ps(_mm_cvtepi16_epi32(v)));
            });
            break;
        case 3:
            RSX_VPLAN_SLOT_LOOP({
                u32 lo; u16 hi;
                memcpy(&lo, p, 4);
                memcpy(&hi, p + 4, 2);
                __m128i raw = _mm_insert_epi16(_mm_cvtsi32_si128((int)lo), (int)hi, 2);
                __m128 f = _mm_cvtepi32_ps(_mm_cvtepi16_epi32(_mm_shuffle_epi8(raw, shuf16)));
                _mm_storeu_ps(o, _mm_blend_ps(f, cf, 0x8));
            });
            break;
        case 2:
            RSX_VPLAN_SLOT_LOOP({
                u32 lo;
                memcpy(&lo, p, 4);
                __m128 f = _mm_cvtepi32_ps(
                    _mm_cvtepi16_epi32(_mm_shuffle_epi8(_mm_cvtsi32_si128((int)lo), shuf16)));
                _mm_storeu_ps(o, _mm_blend_ps(f, cf, 0xC));
            });
            break;
        default:
            RSX_VPLAN_SLOT_LOOP({
                _mm_storeu_ps(o, _mm_blend_ps(_mm_set_ss(rsx_vplan_rd_s16(p)), cf, 0xE));
            });
            break;
        }
        break;
    }
    default: { /* 7: uint8 unnormalized */
        switch (n) {
        case 4:
            RSX_VPLAN_SLOT_LOOP({
                u32 raw;
                memcpy(&raw, p, 4);
                _mm_storeu_ps(o, _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)raw))));
            });
            break;
        case 3:
            RSX_VPLAN_SLOT_LOOP({
                u32 raw = (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16);
                __m128 f = _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)raw)));
                _mm_storeu_ps(o, _mm_blend_ps(f, cf, 0x8));
            });
            break;
        case 2:
            RSX_VPLAN_SLOT_LOOP({
                u16 raw;
                memcpy(&raw, p, 2);
                __m128 f = _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)raw)));
                _mm_storeu_ps(o, _mm_blend_ps(f, cf, 0xC));
            });
            break;
        default:
            RSX_VPLAN_SLOT_LOOP({
                _mm_storeu_ps(o, _mm_blend_ps(_mm_set_ss((float)p[0]), cf, 0xE));
            });
            break;
        }
        break;
    }
    }
}

#undef RSX_VPLAN_SLOT_LOOP

/* A frequency divider keeps one element for `frequency` vertices: decode each
 * element once and copy it. The caller checked that no index wraps. */
static RSX_VPLAN_NOINLINE __attribute__((target("sse4.1"))) void
rsx_vplan_divide_slot_sse41(const rsx_vertex_fetch_plan* plan,
                            const rsx_vertex_fetch_plan_slot* s,
                            u32 first, u32 tile_n, u32 layout_count,
                            rsx_vertex_value* tile)
{
    const u32 f = s->frequency;
    const u8* ptrs[32];
    u8 run[32];
    u32 n = 0;
    u32 ei = first / f;
    u32 left = f - first % f;
    for (u32 v = 0; v < tile_n; ++n, ++ei) {
        const u32 take = left < tile_n - v ? left : tile_n - v;
        const u32 d = ei * s->stride;
        ptrs[n] = (d < s->page_room)
            ? (s->base_ptr + d)
            : (vm_base + cellGcmResolveLocated(s->location, s->offset + d));
        run[n] = (u8)take;
        v += take;
        left = f;
    }
    RSX_VPLAN_ALIGN16 rsx_vertex_value one[32 + 16];
    rsx_vplan_decode_slot_sse41(plan, s, NULL, ptrs, n, 1u, one);
    rsx_vertex_value* d = tile + s->dst_slot;
    for (u32 i = 0; i < n; ++i) {
        const __m128i c = _mm_loadu_si128((const __m128i*)one[s->dst_slot + i].v);
        for (u32 k = run[i]; k; --k, d += layout_count)
            _mm_storeu_si128((__m128i*)d->v, c);
    }
}

/* A modulo stream starts again after `frequency` elements. Between two starts
 * it is an ordinary linear stream. The caller checked that no index wraps. */
static RSX_VPLAN_NOINLINE __attribute__((target("sse4.1"))) void
rsx_vplan_modulo_slot_sse41(const rsx_vertex_fetch_plan* plan,
                            const rsx_vertex_fetch_plan_slot* s,
                            u32 first, u32 tile_n, u32 layout_count,
                            rsx_vertex_value* tile)
{
    const u32 f = s->frequency;
    const u32 stride = s->stride;
    u32 ei = first % f;
    if (ei + (u64)tile_n <= f && ((u64)ei + tile_n - 1u) * stride < s->page_room) {
        rsx_vplan_decode_slot_sse41(plan, s, s->base_ptr + ei * stride, NULL,
                                    tile_n, layout_count, tile);
        return;
    }
    const u8* ptrs[32];
    for (u32 v = 0; v < tile_n; ++v) {
        const u32 d = ei * stride;
        ptrs[v] = (d < s->page_room)
            ? (s->base_ptr + d)
            : (vm_base + cellGcmResolveLocated(s->location, s->offset + d));
        if (++ei == f) ei = 0;
    }
    rsx_vplan_decode_slot_sse41(plan, s, NULL, ptrs, tile_n, layout_count, tile);
}

/* fresh = 0: the tile still holds the constant slots of the tile before. */
static RSX_VPLAN_NOINLINE __attribute__((target("sse4.1"))) void
rsx_fetch_vertex_plan_tile_range_sse41(const rsx_vertex_fetch_plan* plan,
                                       u32 first, u32 tile_n, u32 layout_count,
                                       rsx_vertex_value* tile, int fresh)
{
    const u8* base_mem = vm_base;
    if (fresh && plan->disabled_mask) {
        for (u32 dm = plan->disabled_mask; dm; dm &= dm - 1u) {
            const u32 k = rsx_vplan_ctz(dm);
            const __m128i c = _mm_loadu_si128((const __m128i*)plan->constants[k].v);
            rsx_vertex_value* d = tile + k;
            for (u32 v = 0; v < tile_n; ++v, d += layout_count)
                _mm_storeu_si128((__m128i*)d->v, c);
        }
    }
    const u32 count = plan->count;
    const int has_freq = plan->has_freq;
    const u8* ptrs[32];
    for (u32 i = 0; i < count; ++i) {
        const rsx_vertex_fetch_plan_slot* s = &plan->slots[i];
        const u32 type = s->type;
        if (type < 1u || type > 7u) {
            rsx_vertex_value* d = tile + s->dst_slot;
            for (u32 v = 0; v < tile_n; ++v, d += layout_count)
                rsx_fetch_attrib(plan->state, (int)s->raw_slot, first + v, d->v);
            continue;
        }
        const int slot_freq = has_freq && s->frequency > 1u;
        const u32 stride = s->stride;
        const u64 d0 = (u64)first * stride;
        const int no_wrap = (tile_n <= 1u) || (first <= 0xFFFFFFFFu - (tile_n - 1u));
        const u64 d_last = no_wrap ? ((u64)(first + tile_n - 1u) * stride) : 0xFFFFFFFFull;
        if (!slot_freq && no_wrap && d_last < (u64)s->page_room && d_last >= d0) {
            rsx_vplan_decode_slot_sse41(plan, s, s->base_ptr + (u32)d0, NULL,
                                        tile_n, layout_count, tile);
        } else if (slot_freq && no_wrap) {
            (s->modulo ? rsx_vplan_modulo_slot_sse41 : rsx_vplan_divide_slot_sse41)(
                plan, s, first, tile_n, layout_count, tile);
        } else {
            for (u32 v = 0; v < tile_n; ++v) {
                const u32 vi = first + v;
                u32 ei = vi;
                if (slot_freq)
                    ei = s->modulo ? (vi % s->frequency) : (vi / s->frequency);
                const u32 d = ei * stride;
                ptrs[v] = (d < s->page_room)
                    ? (s->base_ptr + d)
                    : (base_mem + cellGcmResolveLocated(s->location, s->offset + d));
            }
            rsx_vplan_decode_slot_sse41(plan, s, NULL, ptrs,
                                        tile_n, layout_count, tile);
        }
    }
}

static RSX_VPLAN_NOINLINE __attribute__((target("sse4.1"))) void
rsx_fetch_vertex_plan_tile_idx_sse41(const rsx_vertex_fetch_plan* plan,
                                     const u32* vis, u32 tile_n, u32 layout_count,
                                     rsx_vertex_value* tile, int fresh)
{
    const u8* base_mem = vm_base;
    if (fresh && plan->disabled_mask) {
        for (u32 dm = plan->disabled_mask; dm; dm &= dm - 1u) {
            const u32 k = rsx_vplan_ctz(dm);
            const __m128i c = _mm_loadu_si128((const __m128i*)plan->constants[k].v);
            rsx_vertex_value* d = tile + k;
            for (u32 v = 0; v < tile_n; ++v, d += layout_count)
                _mm_storeu_si128((__m128i*)d->v, c);
        }
    }
    const u32 count = plan->count;
    const int has_freq = plan->has_freq;
    const u8* ptrs[32];
    for (u32 i = 0; i < count; ++i) {
        const rsx_vertex_fetch_plan_slot* s = &plan->slots[i];
        const u32 type = s->type;
        if (type < 1u || type > 7u) {
            rsx_vertex_value* d = tile + s->dst_slot;
            for (u32 v = 0; v < tile_n; ++v, d += layout_count)
                rsx_fetch_attrib(plan->state, (int)s->raw_slot, vis[v], d->v);
            continue;
        }
        const int slot_freq = has_freq && s->frequency > 1u;
        const u32 stride = s->stride;
        for (u32 v = 0; v < tile_n; ++v) {
            const u32 vi = vis[v];
            u32 ei = vi;
            if (slot_freq)
                ei = s->modulo ? (vi % s->frequency) : (vi / s->frequency);
            const u32 d = ei * stride;
            ptrs[v] = (d < s->page_room)
                ? (s->base_ptr + d)
                : (base_mem + cellGcmResolveLocated(s->location, s->offset + d));
        }
        rsx_vplan_decode_slot_sse41(plan, s, NULL, ptrs,
                                    tile_n, layout_count, tile);
    }
}
#endif /* RSX_VPLAN_SSE41 */

enum { RSX_VPLAN_TILE = 32 };

static RSX_VPLAN_INLINE void rsx_vplan_flush_slots(rsx_vertex_value* dst,
                                                   const rsx_vertex_value* src,
                                                   u32 n_slots, int stream)
{
#if RSX_VPLAN_SSE41
    if (stream && (((uintptr_t)dst & 15u) == 0u)) {
        const __m128i* sp = (const __m128i*)src;
        __m128i* dp = (__m128i*)dst;
        u32 i = 0;
        for (; i + 4u <= n_slots; i += 4u) {
            __m128i v0 = _mm_loadu_si128(sp + i);
            __m128i v1 = _mm_loadu_si128(sp + i + 1u);
            __m128i v2 = _mm_loadu_si128(sp + i + 2u);
            __m128i v3 = _mm_loadu_si128(sp + i + 3u);
            _mm_stream_si128(dp + i, v0);
            _mm_stream_si128(dp + i + 1u, v1);
            _mm_stream_si128(dp + i + 2u, v2);
            _mm_stream_si128(dp + i + 3u, v3);
        }
        for (; i < n_slots; ++i)
            _mm_stream_si128(dp + i, _mm_loadu_si128(sp + i));
        return;
    }
#else
    (void)stream;
#endif
    memcpy(dst, src, (size_t)n_slots * sizeof(rsx_vertex_value));
}

static RSX_VPLAN_INLINE void rsx_vplan_stream_fence(int stream)
{
#if RSX_VPLAN_SSE41
    if (stream) _mm_sfence();
#else
    (void)stream;
#endif
}

/* Fetch contiguous vertices [first, first + count) in L1-resident tiles.
 * stream != 0 stages through a stack tile and emits non-temporal streaming
 * stores into write-combined GPU upload memory followed by an sfence. */
static inline void rsx_fetch_vertex_plan_range(const rsx_vertex_fetch_plan* plan,
                                               u32 first, u32 count,
                                               u32 layout_count,
                                               rsx_vertex_value* out,
                                               int stream)
{
    if (!count || !layout_count) return;
    if (!vm_base) {
        for (u32 v = 0; v < count; ++v) {
            rsx_vertex_value* dst = out + (size_t)v * layout_count;
            for (u32 k = 0; k < layout_count; ++k) dst[k] = plan->constants[k];
        }
        return;
    }
    RSX_VPLAN_ALIGN16 rsx_vertex_value tile[RSX_VPLAN_TILE * 16];
    const int use_stream = stream && (((uintptr_t)out & 15u) == 0u);
    for (u32 pos = 0; pos < count; pos += RSX_VPLAN_TILE) {
        const u32 n = (count - pos < RSX_VPLAN_TILE) ? (count - pos) : RSX_VPLAN_TILE;
        rsx_vertex_value* dst = out + (size_t)pos * layout_count;
        rsx_vertex_value* work = use_stream ? tile : dst;
#if RSX_VPLAN_SSE41
        if (plan->sse41) {
            rsx_fetch_vertex_plan_tile_range_sse41(plan, first + pos, n, layout_count, work,
                                                   !use_stream || pos == 0);
        } else
#endif
        {
            for (u32 v = 0; v < n; ++v)
                rsx_fetch_vertex_plan(plan, first + pos + v, layout_count,
                                      work + (size_t)v * layout_count);
        }
        if (use_stream) rsx_vplan_flush_slots(dst, tile, n * layout_count, 1);
    }
    rsx_vplan_stream_fence(use_stream);
}

/* Fetch arbitrary vertex indices[0..count-1] in L1-resident tiles. */
static inline void rsx_fetch_vertex_plan_indices(const rsx_vertex_fetch_plan* plan,
                                                 const u32* indices, u32 count,
                                                 u32 layout_count,
                                                 rsx_vertex_value* out,
                                                 int stream)
{
    if (!count || !layout_count) return;
    if (!vm_base) {
        for (u32 v = 0; v < count; ++v) {
            rsx_vertex_value* dst = out + (size_t)v * layout_count;
            for (u32 k = 0; k < layout_count; ++k) dst[k] = plan->constants[k];
        }
        return;
    }
    RSX_VPLAN_ALIGN16 rsx_vertex_value tile[RSX_VPLAN_TILE * 16];
    const int use_stream = stream && (((uintptr_t)out & 15u) == 0u);
    for (u32 pos = 0; pos < count; pos += RSX_VPLAN_TILE) {
        const u32 n = (count - pos < RSX_VPLAN_TILE) ? (count - pos) : RSX_VPLAN_TILE;
        rsx_vertex_value* dst = out + (size_t)pos * layout_count;
        rsx_vertex_value* work = use_stream ? tile : dst;
#if RSX_VPLAN_SSE41
        if (plan->sse41) {
            rsx_fetch_vertex_plan_tile_idx_sse41(plan, indices + pos, n, layout_count, work,
                                                 !use_stream || pos == 0);
        } else
#endif
        {
            for (u32 v = 0; v < n; ++v)
                rsx_fetch_vertex_plan(plan, indices[pos + v], layout_count,
                                      work + (size_t)v * layout_count);
        }
        if (use_stream) rsx_vplan_flush_slots(dst, tile, n * layout_count, 1);
    }
    rsx_vplan_stream_fence(use_stream);
}

#ifdef __cplusplus
}
#endif
#endif /* PS3RECOMP_RSX_VERTEX_FETCH_H */
