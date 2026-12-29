/* RSX_VERTEX_WORKER=1: a helper thread converts the vertices of the larger
 * array draws. Included by rsx_d3d12_backend.c. Off by default.
 *
 * The conversion reads the vertex arrays of the guest and writes the upload
 * ring. The renderer thread queues it and goes on with the next draw. The
 * guest may write its arrays again as soon as it sees that the RSX has passed
 * the draw, so each queued job ends first (vertex_worker_drain):
 *   - before a label, the reference count or GET is written, and before a 2D
 *     engine method can write guest memory (g_rsx_before_progress);
 *   - before the batch that reads the vertices is submitted (render_frame);
 *   - before the upload ring moves (vp_upload_allocate);
 *   - before the renderer thread moves converted vertices (vc_join_run).
 * In a drain the renderer thread runs the jobs that the helper has not begun,
 * so it never waits for more than the one job in work. Only one helper runs:
 * jobs begin in order, and a slot is free when all jobs before it are done. */

#include "rsx_env_once.h"

enum { VW_JOBS = 64, VW_MIN_VERTICES = 48 };
enum { VW_SUBMIT, VW_GROW, VW_READ = 6, VW_SITES = 8 };   /* 2..5: RsxProgress + 2 */

typedef struct {
    rsx_vertex_fetch_plan plan;
    u32 first, count;       /* vertices; a quad job has count / 4 quads */
    u32 nslots;
    int quads;
    rsx_vertex_value* out;
} VertexJob;

static struct {
    VertexJob job[VW_JOBS];
    _Alignas(64) _Atomic u32 tail;      /* jobs queued   */
    _Alignas(64) _Atomic u32 next;      /* jobs begun    */
    _Alignas(64) _Atomic u32 done;      /* jobs finished */
    _Alignas(64) _Atomic u32 sleeping;
    HANDLE wake;
    DWORD thread_id;
    int on;                 /* -1 not read yet */
    u32 spin;               /* polls before the helper sleeps */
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

static void vertex_job_run(const VertexJob* j)
{
    if (j->quads) (void)vp_expand_quads(&j->plan, j->first, j->count / 4u, j->nslots, j->out);
    else rsx_fetch_vertex_plan_range(&j->plan, j->first, j->count, j->nslots, j->out, 1);
}

/* Begins the oldest job that nobody has begun and runs it. */
static int vertex_worker_step(void)
{
    u32 n = atomic_load_explicit(&s_vw.next, memory_order_relaxed);
    while (n != atomic_load_explicit(&s_vw.tail, memory_order_acquire)) {
        if (atomic_compare_exchange_weak_explicit(&s_vw.next, &n, n + 1u, memory_order_acq_rel,
                                                  memory_order_relaxed)) {
            vertex_job_run(&s_vw.job[n % VW_JOBS]);
            atomic_fetch_add_explicit(&s_vw.done, 1u, memory_order_release);
            return 1;
        }
    }
    return 0;
}

static DWORD WINAPI vertex_worker_main(LPVOID unused)
{
    (void)unused;
    for (;;) {
        u32 spin = 0;
        while (vertex_worker_step()) {}
        while (spin++ < s_vw.spin && atomic_load_explicit(&s_vw.tail, memory_order_relaxed)
                                         == atomic_load_explicit(&s_vw.next, memory_order_relaxed))
            _mm_pause();
        if (spin <= s_vw.spin) continue;
        atomic_store(&s_vw.sleeping, 1u);
        if (atomic_load(&s_vw.tail) == atomic_load(&s_vw.next)) WaitForSingleObject(s_vw.wake, INFINITE);
        atomic_store(&s_vw.sleeping, 0u);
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
    double last = start;
    u32 polls = 0;
    while (atomic_load_explicit(&s_vw.done, memory_order_acquire) != tail) {
        _mm_pause();
        if (++polls & 4095u) continue;
        const double now = perf_now();
        if (now - last < 1.0) continue;
        const u32 jobs = tail - atomic_load_explicit(&s_vw.done, memory_order_acquire);
        if (!jobs) break;
        fprintf(stderr, "[vertex-worker] join wait %.0f ms jobs=%u helper=%lu site=%d\n",
                (now - start) * 1000.0, jobs, (unsigned long)s_vw.thread_id, site);
        last = now;
    }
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
        if (e && e[0] == '1' && !e[1] && !rsx_env_once("VTX_DUMP") && !rsx_env_once("RSX_DBG_VTX")) {
            s_vw.spin = spin ? (u32)strtoul(spin, NULL, 10) : 2000u;
            s_vw.wake = CreateEventA(NULL, FALSE, FALSE, NULL);
            HANDLE thread = s_vw.wake ? CreateThread(NULL, 0, vertex_worker_main, NULL, 0, &s_vw.thread_id) : NULL;
            if (thread) {
                CloseHandle(thread);
                g_rsx_before_progress = vertex_worker_progress;
                s_vw.on = 1;
            }
            fprintf(stderr, "[VTXWORKER] %s, from %u vertices, spin %u\n",
                    s_vw.on ? "on" : "no thread, off", (u32)VW_MIN_VERTICES, s_vw.spin);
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
    const u32 tail = atomic_load_explicit(&s_vw.tail, memory_order_relaxed);
    if (tail - atomic_load_explicit(&s_vw.done, memory_order_acquire) >= VW_JOBS) return NULL;
    return &s_vw.job[tail % VW_JOBS];
}

/* Queues the job of vertex_worker_slot(). A plan that needs the live RSX
 * state (an unknown type, a CPU without SSE4.1) runs here. */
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
    atomic_fetch_add(&s_vw.tail, 1u);
    if (atomic_load(&s_vw.sleeping) && atomic_exchange(&s_vw.sleeping, 0u)) {
        s_vw.wakes++;
        SetEvent(s_vw.wake);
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
