/* RSX_VERTEX_WORKER=<n>: 1 to 4 helper threads convert vertices next to the
 * renderer thread. Included by rsx_d3d12_backend.c. Off by default.
 *
 * The conversion reads the arrays of the guest and writes the upload ring or
 * an arena of the vertex cache. The renderer thread queues the larger array
 * draws and the larger fills of the cache (vc_fill) and goes on with the next
 * draw. The guest may write its arrays again as soon as it sees that the RSX
 * has passed the draw, so each queued job ends first (vertex_worker_drain):
 *   - before a label, the reference count or GET is written, and before a 2D
 *     engine method can write guest memory (g_rsx_before_progress);
 *   - before the batch that reads the vertices is submitted (render_frame);
 *   - before the upload ring moves (vp_upload_allocate) and before the cache
 *     empties an arena (vc_frame);
 *   - before the renderer thread reads converted vertices (vc_join_run,
 *     vc_verify_hit).
 * In a drain the renderer thread runs the jobs that no helper has begun, so
 * it never waits for more than the jobs in work. Jobs begin in order and end
 * in any order: a slot is free when its own job is done. */

#include "rsx_env_once.h"

enum { VW_JOBS = 256, VW_MIN_VERTICES = 48, VW_HELPERS = 4, VW_BACKLOG = 4 };
enum { VW_SUBMIT, VW_GROW, VW_READ = 6, VW_SITES = 8 };   /* 2..5: RsxProgress + 2 */
enum { VW_ARRAY, VW_QUADS, VW_LIST, VW_STRIP, VW_FAN };   /* from VW_LIST on with indices */

typedef struct {
    rsx_vertex_fetch_plan plan;
    u32 first, count;       /* vertices, count / 4 quads, or indices */
    u32 nslots;
    int kind;
    rsx_vertex_value* out;
    const u8* index;        /* the first index in guest memory */
    int index32, restarts;
    u32 restart;            /* the index that ends a strip, with `restarts` */
    rsx_index_strip cursor; /* the strip or fan before the draw */
    _Atomic u32 busy;       /* queued and not done */
} VertexJob;

static struct {
    VertexJob job[VW_JOBS];
    _Alignas(64) _Atomic u32 tail;      /* jobs queued   */
    _Alignas(64) _Atomic u32 next;      /* jobs begun    */
    _Alignas(64) _Atomic u32 done;      /* jobs finished */
    struct { _Alignas(64) _Atomic u32 sleeping; HANDLE wake; } helper[VW_HELPERS];
    u32 helpers;            /* threads that run */
    int on;                 /* -1 not read yet */
    u32 spin;               /* polls before a helper sleeps */
    u64 jobs, vertices, direct, stolen, wakes, waits, drains[VW_SITES];
    u64 second[4];         /* jobs, stolen jobs, waits and drains of the running second */
    double wait_s;
} s_vw = { .on = -1 };

/* A quad list of the guest as a triangle list. */
static u32 vp_expand_quads(const rsx_vertex_fetch_plan* plan, u32 first, u32 quads, u32 nslots,
                           rsx_vertex_value* out)
{
    const size_t vbytes = (size_t)nslots * sizeof(rsx_vertex_value);
    enum { QUADS_PER_TILE = 4 };
    RSX_VPLAN_ALIGN16 rsx_vertex_value vtile[QUADS_PER_TILE * 4 * 16];
    RSX_VPLAN_ALIGN16 rsx_vertex_value otile[QUADS_PER_TILE * 6 * 16];
    const int use_stream = (((uintptr_t)out & 15u) == 0u);
    static const u32 qidx[6] = { 0, 1, 2, 0, 2, 3 };
    u32 o = 0;
    for (u32 q = 0; q < quads; q += QUADS_PER_TILE) {
        const u32 qb = (quads - q < QUADS_PER_TILE) ? (quads - q) : QUADS_PER_TILE;
        rsx_fetch_vertex_plan_range(plan, first + q * 4u, qb * 4u, nslots, vtile, 0);
        u32 ot_v = 0;
        for (u32 qi = 0; qi < qb; ++qi) {
            const rsx_vertex_value* qv = vtile + (size_t)(qi * 4u) * nslots;
            for (u32 t = 0; t < 6u; ++t) {
                memcpy(otile + (size_t)ot_v * nslots, qv + (size_t)qidx[t] * nslots, vbytes);
                ++ot_v;
            }
        }
        rsx_vplan_flush_slots(out + (size_t)o * nslots, otile, ot_v * nslots, use_stream);
        o += ot_v;
    }
    rsx_vplan_stream_fence(use_stream);
    return o;
}

/* Index k at p: big-endian, 16 or 32 bits. */
static inline u32 vp_index_at(const u8* p, u32 k, int index32)
{
    if (!index32) {
        p += (size_t)k * 2u;
        return ((u32)p[0] << 8) | p[1];
    }
    p += (size_t)k * 4u;
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* The number of triangles of an indexed strip or fan. `s` goes on as in the
 * conversion: the next draw of the same BEGIN continues from it. */
static u32 vp_strip_triangles(rsx_index_strip* s, const u8* index, u32 count, int index32,
                              int fan, int restarts, u32 restart)
{
    u32 triangles = 0, unused[3];
    for (u32 k = 0; k < count; k++)
        triangles += (u32)rsx_index_strip_push(s, vp_index_at(index, k, index32), fan, (u32)restarts,
                                               restart, index32, unused);
    return triangles;
}

/* The last converted vertices by index: 32 sets of two, the older one goes.
 * Neighbouring triangles share them. */
typedef struct {
    RSX_VPLAN_ALIGN16 rsx_vertex_value vertex[32][2][16];
    u32 index[32][2];
    u8 state[32];           /* bit w: way w is valid; bit 2: the way to replace */
} VpIndexCache;

static const rsx_vertex_value* vp_index_vertex(VpIndexCache* c, const rsx_vertex_fetch_plan* plan,
                                               u32 vi, u32 nslots)
{
    const u32 set = vi & 31u;
    u32 bits = c->state[set], way;
    if ((bits & 1u) && c->index[set][0] == vi) way = 0;
    else if ((bits & 2u) && c->index[set][1] == vi) way = 1;
    else {
        way = !(bits & 1u) ? 0u : !(bits & 2u) ? 1u : (bits >> 2) & 1u;
        rsx_fetch_vertex_plan(plan, vi, nslots, c->vertex[set][way]);
        c->index[set][way] = vi;
        bits |= 1u << way;
    }
    c->state[set] = (u8)((bits & 3u) | ((way ^ 1u) << 2));
    return c->vertex[set][way];
}

static void vp_convert_indexed(const VertexJob* j)
{
    const u32 nslots = j->nslots;
    rsx_vertex_value* out = j->out;
    rsx_index_strip cursor = j->cursor;
    VpIndexCache cache;
    memset(cache.state, 0, sizeof cache.state);
    for (u32 k = 0; k < j->count; k++) {
        const u32 vi = vp_index_at(j->index, k, j->index32);
        u32 triangle[3] = { vi, 0, 0 }, corners = 1;
        if (j->kind != VW_LIST)
            corners = 3u * (u32)rsx_index_strip_push(&cursor, vi, j->kind == VW_FAN, (u32)j->restarts,
                                                     j->restart, j->index32, triangle);
        for (u32 v = 0; v < corners; v++, out += nslots) {
            const rsx_vertex_value* const from = vp_index_vertex(&cache, &j->plan, triangle[v], nslots);
            for (u32 s = 0; s < nslots; s++) out[s] = from[s];
        }
    }
}

static void vertex_job_run(const VertexJob* j)
{
    if (j->kind >= VW_LIST) vp_convert_indexed(j);
    else if (j->kind == VW_QUADS) (void)vp_expand_quads(&j->plan, j->first, j->count / 4u, j->nslots, j->out);
    else rsx_fetch_vertex_plan_range(&j->plan, j->first, j->count, j->nslots, j->out, 1);
}

/* Begins the oldest job that nobody has begun and runs it. The locked add
 * also empties the write-combining buffers of this thread. */
static int vertex_worker_step(void)
{
    u32 n = atomic_load_explicit(&s_vw.next, memory_order_relaxed);
    while (n != atomic_load_explicit(&s_vw.tail, memory_order_acquire)) {
        if (atomic_compare_exchange_weak_explicit(&s_vw.next, &n, n + 1u, memory_order_acq_rel,
                                                  memory_order_relaxed)) {
            VertexJob* const j = &s_vw.job[n % VW_JOBS];
            vertex_job_run(j);
            atomic_store_explicit(&j->busy, 0u, memory_order_release);
            atomic_fetch_add_explicit(&s_vw.done, 1u, memory_order_release);
            return 1;
        }
    }
    return 0;
}

static DWORD WINAPI vertex_worker_main(LPVOID which)
{
    const u32 me = (u32)(uintptr_t)which;
    const u32 polls = me ? s_vw.spin / 8u : s_vw.spin;   /* the others only help in a rush */
    for (;;) {
        u32 spin = 0;
        while (vertex_worker_step()) {}
        while (spin++ < polls && atomic_load_explicit(&s_vw.tail, memory_order_relaxed)
                                     == atomic_load_explicit(&s_vw.next, memory_order_relaxed))
            _mm_pause();
        if (spin <= polls) continue;
        atomic_store(&s_vw.helper[me].sleeping, 1u);
        if (atomic_load(&s_vw.tail) == atomic_load(&s_vw.next))
            WaitForSingleObject(s_vw.helper[me].wake, INFINITE);
        atomic_store(&s_vw.helper[me].sleeping, 0u);
    }
}

static void vertex_worker_drain(int site)
{
    const u32 tail = atomic_load_explicit(&s_vw.tail, memory_order_relaxed);
    if (atomic_load_explicit(&s_vw.done, memory_order_acquire) == tail) return;
    s_vw.drains[site]++;
    s_vw.second[3]++;
    while (vertex_worker_step()) s_vw.stolen++, s_vw.second[1]++;
    if (atomic_load_explicit(&s_vw.done, memory_order_acquire) == tail) return;
    const double start = perf_now();
    while (atomic_load_explicit(&s_vw.done, memory_order_acquire) != tail) _mm_pause();
    s_vw.waits++;
    s_vw.second[2]++;
    s_vw.wait_s += perf_now() - start;
}

static void vertex_worker_progress(int what)
{
    vertex_worker_drain(what + 2 < VW_SITES ? what + 2 : VW_SITES - 1);
}

static int vertex_worker_on(void)
{
    if (s_vw.on < 0) {
        const char* e = rsx_env_once("RSX_VERTEX_WORKER");
        const char* spin = rsx_env_once("RSX_VERTEX_WORKER_SPIN");
        s_vw.on = 0;
        /* These read the vertices again right after the upload. */
        if (e && e[0] >= '1' && e[0] <= '0' + VW_HELPERS && !e[1] && !rsx_env_once("VTX_DUMP") &&
            !rsx_env_once("RSX_DBG_VTX") && !rsx_env_once("RSX_DBG_TRACK")) {
            s_vw.spin = spin ? (u32)strtoul(spin, NULL, 10) : 2000u;
            while (s_vw.helpers < (u32)(e[0] - '0')) {
                const HANDLE wake = CreateEventA(NULL, FALSE, FALSE, NULL);
                s_vw.helper[s_vw.helpers].wake = wake;
                const HANDLE thread = wake ? CreateThread(NULL, 0, vertex_worker_main,
                                                          (LPVOID)(uintptr_t)s_vw.helpers, 0, NULL) : NULL;
                if (!thread) break;
                CloseHandle(thread);
                s_vw.helpers++;
            }
            if (s_vw.helpers) {
                g_rsx_before_progress = vertex_worker_progress;
                s_vw.on = 1;
            }
            fprintf(stderr, "[VTXWORKER] %s, %u helpers, from %u vertices, spin %u\n",
                    s_vw.on ? "on" : "no thread, off", s_vw.helpers, (u32)VW_MIN_VERTICES, s_vw.spin);
        }
    }
    return s_vw.on;
}

/* The slot of the next job, for the caller to build its plan in, or NULL when
 * the draw is to be converted here. */
static VertexJob* vertex_worker_slot(u32 vertices)
{
    if (!vertex_worker_on()) return NULL;
    if (vertices < VW_MIN_VERTICES) return NULL;
    VertexJob* const j = &s_vw.job[atomic_load_explicit(&s_vw.tail, memory_order_relaxed) % VW_JOBS];
    return atomic_load_explicit(&j->busy, memory_order_acquire) ? NULL : j;
}

/* Queues the job of vertex_worker_slot(). A plan that needs the live RSX
 * state (an unknown type, a CPU without SSE4.1) runs here. The first helper
 * wakes for each job, one more for each VW_BACKLOG jobs that nobody has begun:
 * a car that the game deforms brings hundreds of fills in one frame. */
static void vertex_worker_push(VertexJob* j)
{
    int here = !vm_base || !j->plan.sse41;
    for (u32 i = 0; i < j->plan.count; i++) here |= j->plan.slots[i].type - 1u > 6u;
    if (here) {
        s_vw.direct++;
        vertex_job_run(j);
        return;
    }
    s_vw.jobs++;
    s_vw.second[0]++;
    s_vw.vertices += j->count;
    atomic_store_explicit(&j->busy, 1u, memory_order_relaxed);
    const u32 waiting = atomic_fetch_add(&s_vw.tail, 1u) + 1u - atomic_load(&s_vw.next);
    for (u32 i = 0; i < s_vw.helpers && (!i || waiting > i * VW_BACKLOG); i++) {
        if (!atomic_load(&s_vw.helper[i].sleeping) || !atomic_exchange(&s_vw.helper[i].sleeping, 0u)) continue;
        s_vw.wakes++;
        SetEvent(s_vw.helper[i].wake);
        break;
    }
}

/* Once a present. With the switch on, one line each second of the process clock
 * holds the jobs, the stolen jobs, the waits and the drains of that second. */
static void vertex_worker_report(void)
{
    static u32 presents;
    static double second_at;
    if (s_vw.on != 1) return;
    const double now = perf_now();
    if (second_at == 0.0) second_at = now;
    if (now - second_at >= 1.0) {
        fprintf(stderr, "[VTXWORKER] jobs=%llu stolen=%llu waits=%llu drains=%llu\n",
                (unsigned long long)s_vw.second[0], (unsigned long long)s_vw.second[1],
                (unsigned long long)s_vw.second[2], (unsigned long long)s_vw.second[3]);
        memset(s_vw.second, 0, sizeof s_vw.second);
        second_at = now;
    }
    if (++presents % 1000u) return;
    fprintf(stderr, "[VTXWORKER] per present: jobs=%.1f vertices=%.0f direct=%.1f stolen=%.1f wakes=%.2f"
                    " waits=%.2f wait_us=%.1f drains submit=%.2f grow=%.2f label=%.2f ref=%.2f get=%.2f blit=%.2f read=%.2f\n",
            s_vw.jobs / 1000.0, s_vw.vertices / 1000.0, s_vw.direct / 1000.0, s_vw.stolen / 1000.0,
            s_vw.wakes / 1000.0, s_vw.waits / 1000.0, s_vw.wait_s * 1000.0, s_vw.drains[0] / 1000.0,
            s_vw.drains[1] / 1000.0, s_vw.drains[2] / 1000.0, s_vw.drains[3] / 1000.0,
            s_vw.drains[4] / 1000.0, s_vw.drains[5] / 1000.0, s_vw.drains[VW_READ] / 1000.0);
    s_vw.jobs = s_vw.vertices = s_vw.direct = s_vw.stolen = s_vw.wakes = s_vw.waits = 0;
    s_vw.wait_s = 0.0;
    memset(s_vw.drains, 0, sizeof s_vw.drains);
}
