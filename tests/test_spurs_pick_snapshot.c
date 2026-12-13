/* The picks of the SPURS snapshot scan and of the old scan against a reference
 * of the old scan. The states are manufactured: no thread starts, and no
 * policy module runs.
 *
 * Usage: fixture <snapshot switch 0|1> [stats|time]
 *   no third argument: the table, then 100000 random states
 *   stats: 512 snapshot passes with SPURS_PICK_STATS=1; one line on stderr
 *   time: the old scan against the snapshot scan, median microseconds */
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define spu_workload_dispatch_async fixture_unbounded_dispatch
#include "../runtime/platform/thread_name.h"
#include "../libs/spurs/cellSpurs.c"
#undef spu_workload_dispatch_async

/* What cellSpurs.c references and what this fixture does not run. An API of
 * another area fails the fixture when a path of this fixture reaches it. */
PPU_THREAD_LOCAL ppu_context* g_active_ctx;
uint8_t* vm_base;
uint32_t ppu_vm_size = 1u << 20;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi, g_barrier_sync_watch;
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
SPU_THREAD_LOCAL volatile unsigned g_spurs_pm_polls, g_spurs_pm_exited, g_wws_batch_gets;
unsigned long long ps3_ms_now(void)
{
    LARGE_INTEGER n, f;
    QueryPerformanceCounter(&n); QueryPerformanceFrequency(&f);
    return (unsigned long long)n.QuadPart * 1000ull / (unsigned long long)f.QuadPart;
}
static void unexpected_api(const char* name)
{
    fprintf(stderr, "FAIL: unexpected out-of-scope API: %s\n", name);
    abort();
}
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
void sys_event_queue_cancel_by_id(u32 id) { (void)id; unexpected_api("queue cancel"); }
void sys_event_queue_uncancel_by_id(u32 id) { (void)id; unexpected_api("queue uncancel"); }
void spurs_taskset_init(uint32_t ea, uint32_t spurs, uint64_t args, uint32_t wid,
                        uint32_t size, uint32_t evf1, uint32_t evf2)
{ (void)ea; (void)spurs; (void)args; (void)wid; (void)size; (void)evf1; (void)evf2; unexpected_api("taskset init"); }
void spurs_taskset_add_task(uint32_t ea, uint32_t id, uint64_t elf, uint64_t context,
                            const uint32_t args[4], const uint32_t pattern[4])
{ (void)ea; (void)id; (void)elf; (void)context; (void)args; (void)pattern; unexpected_api("taskset add task"); }
int sys_event_queue_push_by_id(uint32_t id, uint64_t source, uint64_t a, uint64_t b, uint64_t c)
{ (void)id; (void)source; (void)a; (void)b; (void)c; unexpected_api("job-chain event push"); abort(); }
uint64_t spurs_pm_build_context(uint8_t* ls, uint32_t ea, uint32_t id, uint32_t a, uint32_t b)
{ (void)ls; (void)ea; (void)id; (void)a; (void)b; unexpected_api("taskset context build"); abort(); }
void ydkj_wake_all_event_flags(void) { unexpected_api("unrelated event-flag wake"); }
void spu_indirect_branch(spu_context* c) { (void)c; unexpected_api("indirect branch"); abort(); }
void spu_halt(spu_context* c) { (void)c; unexpected_api("halt"); abort(); }
int fixture_unbounded_dispatch(const uint8_t* pm, uint32_t size, uint32_t data)
{ (void)pm; (void)size; (void)data; unexpected_api("unbounded dispatch"); abort(); }
int spu_run_policy_module(spu_lifted_entry_fn entry, int image_id, const uint8_t* pm_host,
                          uint32_t pm_size, uint64_t wkl_data, uint32_t wid, uint32_t spurs_ea,
                          uint32_t spu_num)
{
    (void)entry; (void)image_id; (void)pm_host; (void)pm_size; (void)wkl_data; (void)wid;
    (void)spurs_ea; (void)spu_num;
    unexpected_api("policy run"); abort();
}
void spurs_policy_release_instance(uint32_t spurs_ea) { (void)spurs_ea; unexpected_api("policy release instance"); }
int spurs_policy_release_workload(uint32_t spurs_ea, uint32_t wid)
{ (void)spurs_ea; (void)wid; unexpected_api("policy release workload"); abort(); }
int spu_run_spurs_job(spu_lifted_entry_fn entry, int image_id, uint32_t job_ea, uint32_t job_desc_size)
{ (void)entry; (void)image_id; (void)job_ea; (void)job_desc_size; unexpected_api("SPURS job run"); abort(); }
int spu_workload_dispatch_job(const uint8_t* image, uint32_t image_size, uint32_t job_ea,
                              uint32_t job_desc_size)
{ (void)image; (void)image_size; (void)job_ea; (void)job_desc_size; unexpected_api("job dispatch"); abort(); }
int spu_elf_load_to_ls(const uint8_t* image, size_t image_size, uint8_t* ls, uint32_t* entry_out)
{ (void)image; (void)image_size; (void)ls; (void)entry_out; unexpected_api("ELF load"); abort(); }
size_t spu_elf_image_size(const uint8_t* image, size_t max_avail)
{ (void)image; (void)max_avail; unexpected_api("ELF size"); abort(); }
int spu_workload_dispatch(const uint8_t* image, uint32_t image_size, uint32_t args_ea)
{ (void)image; (void)image_size; (void)args_ea; unexpected_api("workload dispatch"); abort(); }
int spu_workload_dispatch_task(const uint8_t* image, uint32_t image_size, uint32_t args_ea,
                               const uint32_t* task_arg, uint32_t taskset_ea, uint32_t taskid)
{
    (void)image; (void)image_size; (void)args_ea; (void)task_arg; (void)taskset_ea; (void)taskid;
    unexpected_api("task dispatch"); abort();
}
int spu_workload_dispatch_owned(const uint8_t* image, uint32_t image_size, uint32_t args_ea,
                                const uint32_t* task_arg, const spu_task_owner* owner)
{
    (void)image; (void)image_size; (void)args_ea; (void)task_arg; (void)owner;
    unexpected_api("owned dispatch"); abort();
}
unsigned spu_workload_count(void) { unexpected_api("workload count"); abort(); }

void (*g_spu_line_commit_hook)(uint32_t);   /* the fixture installs no commit hook */
void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId)
{ (void)taskset_ea; (void)taskId; unexpected_api("taskset signal task"); abort(); }
void spu_ef_bits_post(uint32_t obj, uint16_t bits) { (void)obj; (void)bits; unexpected_api("event-flag post"); abort(); }
int spu_taskset_signal_parked_obj(uint32_t taskset_ea, uint32_t wait_obj)
{ (void)taskset_ea; (void)wait_obj; unexpected_api("taskset wake"); abort(); }
void spu_taskset_latch_wake(uint32_t taskset_ea) { (void)taskset_ea; unexpected_api("taskset latch wake"); abort(); }
void spu_task_lifecycle_lock(void) { unexpected_api("task lifecycle lock"); abort(); }
void spu_task_lifecycle_unlock(void) { unexpected_api("task lifecycle unlock"); abort(); }
uint8_t* spu_task_running_locked(uint32_t taskset_ea)
{ (void)taskset_ea; unexpected_api("running task"); abort(); }
SPURS_JOB_TLS uint32_t g_spurs_job_mbox, g_spurs_job_mbox_intr, g_spurs_job_cmd;
SPURS_JOB_TLS int g_spurs_job_mbox_valid;
uint32_t g_spurs_job_ls_handle;

/* The lock-line lock has one user here. No line of the fixture is reserved. */
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
int spu_coh_is_reserved(uint32_t ea) { (void)ea; return 0; }
void spu_coh_notify_write(uint32_t ea) { (void)ea; unexpected_api("reservation lost"); abort(); }

/* The policy modules of the fixture. Workload wid has 16 bytes at PM_EA(wid).
 * A lifted workload has an entry in the table of the lifted images. */
#define WKLS 16
#define LANES 6
#define INST_EA 0x10000u        /* the instance that passes */
#define OTHER_EA 0x20000u       /* another instance of the fixture */
#define PM_SIZE 16u
#define PM_EA(wid) (0x30000u + (u32)(wid) * 0x100u)
#define LIST(wid) (0x40000000ull + (u64)(wid) * 0x1000ull)   /* the job list of workload wid */
static u8 s_lifted[WKLS];       /* 1: the policy module of the workload is lifted */
static u64 s_fingerprint[WKLS];
static void fixture_policy(spu_context* c) { (void)c; unexpected_api("policy entry"); abort(); }
uint64_t spu_workload_fingerprint(const void* data, size_t n)
{
    /* FNV-1a 64-bit over the bytes, as the runtime computes it. */
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= ((const uint8_t*)data)[i]; h *= 1099511628211ull; }
    return h;
}
spu_lifted_entry_fn spu_workload_find_img(uint64_t fingerprint, int* image_id_out)
{
    for (u32 wid = 0; wid < WKLS; wid++)
        if (s_lifted[wid] && s_fingerprint[wid] == fingerprint) {
            *image_id_out = 100 + (int)wid;
            return fixture_policy;
        }
    return NULL;
}

/* The workload registry of the fixture. A workload is in the instance that
 * passes, is in another instance, or is absent. */
enum { ABSENT, HERE, THERE };
static u8 s_where[WKLS];
static u64 s_data[WKLS];        /* the data of the registry entry */

/* The state of one pass: the guest instance, the instance, and the lanes.
 * enabled and signal hold one bit for each workload. */
enum { MODE_FULL, MODE_KICK, MODE_SELF };
typedef struct {
    u32 enabled, signal;
    u8 state[WKLS], maxcont[WKLS], ready[WKLS];
    u8 prio[WKLS][LANES];
    u8 active[WKLS], idle[WKLS], curcont[WKLS];
    u64 arg[WKLS];              /* the workload argument in the guest instance */
    u32 cursor, pass_no, nspus, busy;
    int timed, mode;            /* a timed pass adds one to pass_no */
    u64 list;                   /* the job list that a PPU thread waits on, 0 for none */
} State;

/* What a pass changes. */
typedef struct {
    int pick[LANES];            /* the workload of each lane, -1 for none */
    u32 signal, cursor, pass_no;
    u8 active[WKLS], idle[WKLS], curcont[WKLS];
    u64 waits, jobs;            /* the counters of SPURS_WAIT_PRIORITY */
} Seen;

/* ---- the reference: the old scan on the table ---- */

/* The first workload of the instance whose data is the waited job list. */
static int reference_wanted(u64 list)
{
    if (!list) return -1;
    for (u32 wid = 0; wid < WKLS; wid++)
        if (s_where[wid] == HERE && s_data[wid] == list) return (int)wid;
    return -1;
}

/* The old scan of one free lane, from cellSpurs.c before the snapshot scan.
 * It changes the table as the old scan changes the instance. */
static int reference_scan(State* st, Seen* r, u32 sn, int wanted)
{
    if (wanted >= 0) r->waits++;
    for (u32 checked = 0; checked < SPURS_WAIT_PRIORITY_WORKLOADS + (wanted >= 0); checked++) {
        int at;
        if (wanted >= 0 && !checked) at = wanted;
        else {
            u32 wid = st->cursor;
            st->cursor = (wid + 1) & (WKLS - 1);
            at = (int)wid == wanted ? -1 : (int)wid;
        }
        if (at < 0) continue;
        u32 wid = (u32)at;
        if (!(st->enabled & (1u << wid)) || st->state[wid] != 2 || s_where[wid] != HERE) continue;
        if (!st->prio[wid][sn]) continue;
        u32 maxcont = st->maxcont[wid];
        if (!maxcont || st->active[wid] >= maxcont) continue;
        if (!s_lifted[wid]) continue;
        int kicked = st->ready[wid] || ((st->signal >> wid) & 1u);
        if (kicked) st->idle[wid] = 0;
        if (!kicked && (st->mode == MODE_KICK ||
                        (st->mode == MODE_SELF && st->idle[wid]) ||
                        (st->mode == MODE_FULL && (st->pass_no & ((1u << st->idle[wid]) - 1)))))
            continue;
        /* The lane takes the workload: the count, the contention, and the
         * signal request that the consume clears. */
        st->active[wid]++;
        st->curcont[wid] = st->active[wid];
        st->signal &= ~(1u << wid);
        if ((int)wid == wanted) r->jobs++;
        return (int)wid;
    }
    return -1;
}

/* The pass of the reference: each free lane takes a workload, in lane order. */
static void reference_pass(State* st, Seen* r)
{
    const int wanted = reference_wanted(st->list);
    memset(r, 0, sizeof(*r));
    for (u32 sn = 0; sn < LANES; sn++) r->pick[sn] = -1;
    for (u32 wid = 0; wid < WKLS; wid++) st->curcont[wid] = st->active[wid];
    st->pass_no += (u32)st->timed;
    for (u32 sn = 0; sn < st->nspus; sn++) {
        if ((st->busy >> sn) & 1u) continue;
        r->pick[sn] = reference_scan(st, r, sn, wanted);
    }
    r->signal = st->signal; r->cursor = st->cursor; r->pass_no = st->pass_no;
    memcpy(r->active, st->active, WKLS);
    memcpy(r->idle, st->idle, WKLS);
    memcpy(r->curcont, st->curcont, WKLS);
}

/* ---- the production code on the same state ---- */

static u64 s_wait_list;         /* the job list that the callback of the fixture returns */
static uint64_t fixture_job_list(void* ctx) { (void)ctx; return s_wait_list; }

/* The registry of the table into s_workloads. The writers of the registry in
 * cellSpurs.c change the epoch at the same time. */
static void load_registry(void)
{
    memset(s_workloads, 0, sizeof(s_workloads));
    for (u32 wid = 0; wid < WKLS; wid++) {
        if (!s_where[wid]) continue;
        s_workloads[wid].in_use = 1;
        s_workloads[wid].pm = (const void*)(uintptr_t)PM_EA(wid);
        s_workloads[wid].sizePm = PM_SIZE;
        s_workloads[wid].data = s_data[wid];
        s_workloads[wid].spurs_ea = s_where[wid] == HERE ? INST_EA : OTHER_EA;
    }
    s_workload_registry_epoch++;
}

/* The state into the guest instance, the instance, and the lanes. */
static void load_state(struct SpursInst* si, const State* st)
{
    const u32 ea = si->ea;
    u32 enabled = 0, signal = 0;
    for (u32 wid = 0; wid < WKLS; wid++) {
        if (st->enabled & (1u << wid)) enabled |= 0x80000000u >> wid;
        if (st->signal & (1u << wid)) signal |= 0x8000u >> wid;
        vm_base[ea + SPURS_WKL_STATE1 + wid] = st->state[wid];
        vm_base[ea + SPURS_WKL_MAXCONT + wid] = st->maxcont[wid];
        vm_base[ea + SPURS_WKL_READY1 + wid] = st->ready[wid];
        vm_base[ea + SPURS_WKL_CURCONT + wid] = st->active[wid];
        for (u32 sn = 0; sn < LANES; sn++)
            vm_base[ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 0x18 + sn] = st->prio[wid][sn];
        vm_write64(ea + SPURS_WKL_INFO1 + wid * SPURS_WKL_INFO_SZ + 8, st->arg[wid]);
    }
    vm_write32(ea + SPURS_WKL_ENABLED, enabled);
    vm_write16(ea + SPURS_WKL_SIGNAL1, (u16)signal);
    si->nspus = st->nspus; si->cursor = st->cursor; si->pass_no = st->pass_no;
    memcpy(si->active, st->active, WKLS);
    memcpy(si->idle, st->idle, WKLS);
    for (u32 sn = 0; sn < LANES; sn++) {
        struct SpursPmSlot* slot = &si->slots[sn];
        memset(slot, 0, sizeof(*slot));
        slot->instance = si;
        slot->spu_num = sn;
        slot->busy = (int)((st->busy >> sn) & 1u);
    }
    s_wait_list = st->list;
}

/* The pass of the coordinator with SPURS_PICK_SNAPSHOT=1, as spurs_kernel_thread
 * runs it: one snapshot, the scans without the registry lock, then the consumes. */
static u32 snapshot_pass(struct SpursInst* si, const State* st, int mode)
{
    u32 wake_mask = 0;
    struct SpursPickSnap snap;
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    si->pass_no += (u32)st->timed;
    const int wanted = spurs_wait_priority_workload(spurs_wait_priority_job_list(),
                                                    spurs_wait_priority_data, (void*)(uintptr_t)si->ea);
    const u32 free_lanes = spurs_free_lanes(si);
    if (free_lanes) {
        spurs_snapshot(si, &snap, free_lanes);
        ReleaseSRWLockExclusive(&s_workload_registry_lock);
        for (u32 sn = 0; sn < si->nspus; sn++) {
            struct SpursPmSlot* slot = &si->slots[sn];
            if (slot->busy) continue;
            if (spurs_pick(si, slot, wanted, mode, &snap)) wake_mask |= 1u << sn;
        }
        spurs_pick_pass_end(&snap);
        AcquireSRWLockExclusive(&s_workload_registry_lock);
        for (u32 sn = 0; sn < si->nspus; sn++)
            if (snap.pick[sn] >= 0) spurs_consume_snap(si, &si->slots[sn], &snap, wanted);
    }
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
    return wake_mask;
}

/* The pass through spurs_pick with no snapshot: one complete scan for each
 * free lane under the registry lock. SPURS_PICK_SNAPSHOT selects the scan. */
static u32 wrapper_pass(struct SpursInst* si, const State* st, int mode)
{
    u32 wake_mask = 0;
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    si->pass_no += (u32)st->timed;
    const int wanted = spurs_wait_priority_workload(spurs_wait_priority_job_list(),
                                                    spurs_wait_priority_data, (void*)(uintptr_t)si->ea);
    for (u32 sn = 0; sn < si->nspus; sn++) {
        struct SpursPmSlot* slot = &si->slots[sn];
        if (slot->busy) continue;
        if (spurs_pick(si, slot, wanted, mode, NULL)) wake_mask |= 1u << sn;
    }
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
    return wake_mask;
}

/* The old pass: the scan of the job lists of the header and the old scan, for
 * each free lane. It does not depend on SPURS_PICK_SNAPSHOT. */
static u32 old_pass(struct SpursInst* si, const State* st, int mode)
{
    u32 wake_mask = 0;
    AcquireSRWLockExclusive(&s_workload_registry_lock);
    si->pass_no += (u32)st->timed;
    const int wanted = spurs_wait_priority_workload_scan(spurs_wait_priority_job_list(),
                                                         spurs_wait_priority_data, (void*)(uintptr_t)si->ea);
    for (u32 sn = 0; sn < si->nspus; sn++) {
        struct SpursPmSlot* slot = &si->slots[sn];
        if (slot->busy) continue;
        if (wanted >= 0) spurs_wait_priority_wait();
        if (spurs_pick_legacy(si, slot, wanted, mode)) wake_mask |= 1u << sn;
    }
    ReleaseSRWLockExclusive(&s_workload_registry_lock);
    return wake_mask;
}

typedef u32 (*Pass)(struct SpursInst*, const State*, int);

/* The pass of the production code on the state, then the comparison with the
 * reference. Returns 0 at a difference, after a line on stderr. */
static int check_pass(Pass pass, const State* st, const Seen* expect, const char* what,
                      const char* row)
{
    struct SpursInst* si = &s_inst[0];
    int bad = 0;
    load_state(si, st);
    const u64 waits = s_wait_priority_waits, jobs = s_wait_priority_jobs;
    AcquireSRWLockExclusive(&si->lock);
    const u32 wake_mask = pass(si, st, st->mode);
    ReleaseSRWLockExclusive(&si->lock);
    const u32 ea = si->ea;
    for (u32 sn = 0; sn < LANES; sn++) {
        const struct SpursPmSlot* slot = &si->slots[sn];
        const int pick = ((wake_mask >> sn) & 1u) ? (int)slot->wid : -1;
        if (pick != expect->pick[sn]) {
            fprintf(stderr, "FAIL %s: %s: lane %u takes %d, the old scan takes %d\n",
                    row, what, sn, pick, expect->pick[sn]);
            bad = 1;
        }
        if (pick < 0) continue;
        const u32 wid = (u32)pick;
        if (slot->busy != 1 || slot->wid != wid || slot->ea != ea || slot->fn != fixture_policy ||
            slot->image_id != 100 + (int)wid || slot->pm != vm_base + PM_EA(wid) ||
            slot->pm_size != PM_SIZE || slot->data != st->arg[wid]) {
            fprintf(stderr, "FAIL %s: %s: lane %u has wrong slot fields for workload %u\n",
                    row, what, sn, wid);
            bad = 1;
        }
    }
    u32 signal = 0;
    for (u32 wid = 0; wid < WKLS; wid++) {
        if ((vm_read16(ea + SPURS_WKL_SIGNAL1) >> (15 - wid)) & 1u) signal |= 1u << wid;
        if (si->active[wid] != expect->active[wid] || si->idle[wid] != expect->idle[wid] ||
            vm_base[ea + SPURS_WKL_CURCONT + wid] != expect->curcont[wid]) {
            fprintf(stderr, "FAIL %s: %s: workload %u: active %u/%u idle %u/%u contention %u/%u "
                            "(production/reference)\n", row, what, wid, si->active[wid], expect->active[wid],
                    si->idle[wid], expect->idle[wid], vm_base[ea + SPURS_WKL_CURCONT + wid], expect->curcont[wid]);
            bad = 1;
        }
    }
    if (signal != expect->signal) {
        fprintf(stderr, "FAIL %s: %s: signal 0x%04x, the old scan leaves 0x%04x\n",
                row, what, signal, expect->signal);
        bad = 1;
    }
    if (si->cursor != expect->cursor || si->pass_no != expect->pass_no) {
        fprintf(stderr, "FAIL %s: %s: cursor %u/%u pass %u/%u (production/reference)\n",
                row, what, si->cursor, expect->cursor, si->pass_no, expect->pass_no);
        bad = 1;
    }
    if (s_wait_priority_waits - waits != expect->waits || s_wait_priority_jobs - jobs != expect->jobs) {
        fprintf(stderr, "FAIL %s: %s: waits %llu/%llu jobs %llu/%llu (production/reference)\n",
                row, what, (unsigned long long)(s_wait_priority_waits - waits), (unsigned long long)expect->waits,
                (unsigned long long)(s_wait_priority_jobs - jobs), (unsigned long long)expect->jobs);
        bad = 1;
    }
    return !bad;
}

/* The three production passes against the reference of one state. */
static int check_state(const State* st, const char* row)
{
    State copy = *st;
    Seen expect;
    reference_pass(&copy, &expect);
    return check_pass(snapshot_pass, st, &expect, "snapshot pass", row) &
           check_pass(wrapper_pass, st, &expect, "pass through spurs_pick", row) &
           check_pass(old_pass, st, &expect, "old scan", row);
}

/* ---- the table ---- */

/* Every workload is enabled, runnable, lifted, has a priority byte for each
 * lane and a contention limit of one. Nothing is ready. Six free lanes. A
 * notified pass (kicked workloads only). */
static void base_state(State* st)
{
    memset(st, 0, sizeof(*st));
    st->enabled = 0xFFFF;
    for (u32 wid = 0; wid < WKLS; wid++) {
        st->state[wid] = 2;
        for (u32 sn = 0; sn < LANES; sn++) st->prio[wid][sn] = 1;
        st->maxcont[wid] = 1;
    }
    st->nspus = 6;
    st->mode = MODE_KICK;
}
/* The registry of the table: workload 9 is in the other instance, workload 10
 * is absent, and workload 11 has a policy module that is not lifted. */
static void table_registry(void)
{
    for (u32 wid = 0; wid < WKLS; wid++) {
        s_where[wid] = HERE; s_lifted[wid] = 1; s_data[wid] = LIST(wid);
    }
    s_where[9] = THERE; s_where[10] = ABSENT; s_lifted[11] = 0;
}
/* Idle levels that defer the workload in a self-pick. */
static void idle_not_zero(State* st, u32 except, u8 level)
{
    for (u32 wid = 0; wid < WKLS; wid++) st->idle[wid] = 3;
    st->idle[except] = level;
}

static void r_kick_one_lane(State* st) { base_state(st); st->ready[0] = 1; }
static void r_kick_three_lanes(State* st) { base_state(st); st->ready[0] = 1; st->maxcont[0] = 3; }
static void r_kick_round_robin(State* st)
{ base_state(st); st->ready[1] = st->ready[5] = st->ready[9] = st->ready[12] = 1; }
static void r_kick_cursor_order(State* st)
{ base_state(st); st->cursor = 9; st->ready[3] = st->ready[7] = st->ready[8] = st->ready[14] = 1; }
static void r_signal_one_lane(State* st) { base_state(st); st->signal = 1u << 4; st->maxcont[4] = 2; }
static void r_signal_and_ready(State* st)
{ base_state(st); st->signal = 1u << 2; st->ready[2] = 1; st->maxcont[2] = 2; }
static void r_self_signal(State* st)
{ base_state(st); st->mode = MODE_SELF; idle_not_zero(st, 6, 2); st->signal = 1u << 6; st->maxcont[6] = 2; }
static void r_self_backoff(State* st) { base_state(st); st->mode = MODE_SELF; idle_not_zero(st, 5, 0); }
static void r_self_idle_zero(State* st) { base_state(st); st->mode = MODE_SELF; idle_not_zero(st, 2, 0); }
static void r_full_pass(u32 pass_no, State* st)
{
    base_state(st);
    st->mode = MODE_FULL; st->timed = 1; st->pass_no = pass_no;
    /* Idle 1 defers on every second pass, idle 2 on three of four passes, idle
     * 3 on seven of eight, idle 4 on fifteen of sixteen. Idle 0 defers never. */
    for (u32 wid = 0; wid < WKLS; wid++) st->idle[wid] = 4;
    for (u32 wid = 0; wid < 4; wid++) st->idle[wid] = (u8)(wid + 1);
    st->idle[4] = 0;
}
static void r_full_pass_6(State* st) { r_full_pass(5, st); }    /* the scan sees pass 6 */
static void r_full_pass_7(State* st) { r_full_pass(6, st); }    /* pass 7 */
static void r_full_pass_8(State* st) { r_full_pass(7, st); }    /* pass 8 */
static void r_full_pass_16(State* st) { r_full_pass(15, st); }  /* pass 16 */
static void r_self_wanted_first(State* st)
{ base_state(st); st->mode = MODE_SELF; idle_not_zero(st, 4, 0); st->list = LIST(2); st->ready[2] = 1; }
static void r_priority_zero_lanes(State* st)
{
    base_state(st);
    st->ready[7] = 1; st->maxcont[7] = 6;
    st->prio[7][0] = 1; st->prio[7][1] = 0; st->prio[7][2] = 1; st->prio[7][3] = 0;
    st->prio[7][4] = 1; st->prio[7][5] = 0;
}
static void r_priority_last_lane(State* st)
{
    base_state(st);
    st->ready[8] = 1; st->maxcont[8] = 2;
    for (u32 sn = 0; sn < 5; sn++) st->prio[8][sn] = 0;   /* only lane 5 has a priority byte */
    st->prio[8][5] = 3;
}
static void r_maxcont_zero(State* st) { base_state(st); st->ready[5] = 1; st->maxcont[5] = 0; }
static void r_active_at_limit(State* st) { base_state(st); st->ready[5] = 1; st->maxcont[5] = 2; st->active[5] = 2; }
static void r_disabled(State* st) { base_state(st); st->enabled &= ~(1u << 5); st->ready[5] = st->ready[6] = 1; }
static void r_not_runnable(State* st)
{
    base_state(st);
    st->state[5] = 3; st->state[6] = 1; st->state[7] = 0;
    st->ready[5] = st->ready[6] = st->ready[7] = st->ready[8] = 1;
}
static void r_other_instance(State* st) { base_state(st); st->ready[9] = 1; }
static void r_absent(State* st) { base_state(st); st->ready[10] = 1; }
static void r_not_lifted(State* st) { base_state(st); st->ready[11] = st->ready[13] = 1; }
static void r_busy_lanes(State* st)
{ base_state(st); st->busy = 0x15; st->ready[0] = st->ready[1] = st->ready[2] = 1; }   /* lanes 1, 3, 5 are free */
static void r_cursor_wrap(State* st)
{ base_state(st); st->cursor = 14; st->ready[14] = st->ready[15] = st->ready[0] = st->ready[1] = 1; }
static void r_wanted_first(State* st) { base_state(st); st->list = LIST(7); st->ready[2] = st->ready[7] = 1; }
static void r_wanted_three_lanes(State* st) { base_state(st); st->list = LIST(3); st->ready[3] = 1; st->maxcont[3] = 3; }
static void r_wanted_at_cursor(State* st) { base_state(st); st->list = LIST(0); st->ready[0] = 1; }
static void r_wanted_no_workload(State* st) { base_state(st); st->list = 0x40099999ull; st->ready[4] = 1; st->maxcont[4] = 2; }
static void r_wanted_other_instance(State* st) { base_state(st); st->list = LIST(9); st->ready[1] = 1; }
static void r_wanted_not_lifted(State* st) { base_state(st); st->list = LIST(11); st->ready[2] = 1; }
static void r_two_lanes(State* st) { base_state(st); st->nspus = 2; st->ready[0] = st->ready[1] = st->ready[2] = 1; }

static const struct {
    const char* name;
    void (*set)(State*);
    const int pick[LANES];      /* the workload of each lane after the pass, -1 for none */
    u32 cursor;                 /* the cursor after the pass */
    u32 waits, jobs;            /* the steps of the two counters of SPURS_WAIT_PRIORITY */
} TABLE[] = {
    /* name                         set                         lane 0  1  2  3  4  5   cursor  waits  jobs */
    {"kick-nothing",                base_state,                {-1, -1, -1, -1, -1, -1},     0,     0,    0},
    {"kick-one-lane",               r_kick_one_lane,           { 0, -1, -1, -1, -1, -1},     1,     0,    0},
    {"kick-three-lanes",            r_kick_three_lanes,        { 0,  0,  0, -1, -1, -1},     1,     0,    0},
    {"kick-round-robin",            r_kick_round_robin,        { 1,  5, 12, -1, -1, -1},    13,     0,    0},
    {"kick-cursor-order",           r_kick_cursor_order,       {14,  3,  7,  8, -1, -1},     9,     0,    0},
    {"signal-one-lane",             r_signal_one_lane,         { 4, -1, -1, -1, -1, -1},     5,     0,    0},
    {"signal-and-ready",            r_signal_and_ready,        { 2,  2, -1, -1, -1, -1},     3,     0,    0},
    {"self-signal-then-idle",       r_self_signal,             { 6,  6, -1, -1, -1, -1},     7,     0,    0},
    {"self-backoff",                r_self_backoff,            { 5, -1, -1, -1, -1, -1},     6,     0,    0},
    {"self-idle-zero",              r_self_idle_zero,          { 2, -1, -1, -1, -1, -1},     3,     0,    0},
    {"self-wanted-first",           r_self_wanted_first,       { 2,  4, -1, -1, -1, -1},     5,     6,    1},
    {"full-pass-6",                 r_full_pass_6,             { 0,  4, -1, -1, -1, -1},     5,     0,    0},
    {"full-pass-7",                 r_full_pass_7,             { 4, -1, -1, -1, -1, -1},     5,     0,    0},
    {"full-pass-8",                 r_full_pass_8,             { 0,  1,  2,  4, -1, -1},     5,     0,    0},
    {"full-pass-16",                r_full_pass_16,            { 0,  1,  2,  3,  4,  5},     6,     0,    0},
    {"priority-zero-lanes",         r_priority_zero_lanes,     { 7, -1,  7, -1,  7, -1},     8,     0,    0},
    {"priority-last-lane",          r_priority_last_lane,      {-1, -1, -1, -1, -1,  8},     9,     0,    0},
    {"max-contention-zero",         r_maxcont_zero,            {-1, -1, -1, -1, -1, -1},     0,     0,    0},
    {"active-at-limit",             r_active_at_limit,         {-1, -1, -1, -1, -1, -1},     0,     0,    0},
    {"disabled-workload",           r_disabled,                { 6, -1, -1, -1, -1, -1},     7,     0,    0},
    {"not-runnable",                r_not_runnable,            { 8, -1, -1, -1, -1, -1},     9,     0,    0},
    {"workload-of-other-instance",  r_other_instance,          {-1, -1, -1, -1, -1, -1},     0,     0,    0},
    {"absent-workload",             r_absent,                  {-1, -1, -1, -1, -1, -1},     0,     0,    0},
    {"not-lifted",                  r_not_lifted,              {13, -1, -1, -1, -1, -1},    14,     0,    0},
    {"busy-lanes",                  r_busy_lanes,              {-1,  0, -1,  1, -1,  2},     3,     0,    0},
    {"cursor-wraps",                r_cursor_wrap,             {14, 15,  0,  1, -1, -1},     2,     0,    0},
    {"wanted-first",                r_wanted_first,            { 7,  2, -1, -1, -1, -1},     3,     6,    1},
    {"wanted-three-lanes",          r_wanted_three_lanes,      { 3,  3,  3, -1, -1, -1},     0,     6,    3},
    {"wanted-at-cursor",            r_wanted_at_cursor,        { 0, -1, -1, -1, -1, -1},     0,     6,    1},
    {"wanted-no-workload",          r_wanted_no_workload,      { 4,  4, -1, -1, -1, -1},     5,     0,    0},
    {"wanted-other-instance",       r_wanted_other_instance,   { 1, -1, -1, -1, -1, -1},     2,     0,    0},
    {"wanted-not-lifted",           r_wanted_not_lifted,       { 2, -1, -1, -1, -1, -1},     3,     6,    0},
    {"two-lanes",                   r_two_lanes,               { 0,  1, -1, -1, -1, -1},     2,     0,    0},
};

static int check_table(void)
{
    int ok = 1;
    for (size_t i = 0; i < sizeof(TABLE) / sizeof(TABLE[0]); i++) {
        State st;
        Seen expect;
        TABLE[i].set(&st);
        State first = st;            /* the reference changes the state: it runs on a copy */
        reference_pass(&first, &expect);
        /* The reference against the expectation of the table. */
        int same = expect.cursor == TABLE[i].cursor && expect.waits == TABLE[i].waits &&
                   expect.jobs == TABLE[i].jobs;
        for (u32 sn = 0; sn < LANES; sn++) same &= expect.pick[sn] == TABLE[i].pick[sn];
        if (!same) {
            fprintf(stderr, "FAIL table row %s: the reference gives picks %d %d %d %d %d %d cursor %u "
                            "waits %llu jobs %llu; the table expects picks %d %d %d %d %d %d cursor %u "
                            "waits %u jobs %u\n", TABLE[i].name,
                    expect.pick[0], expect.pick[1], expect.pick[2], expect.pick[3], expect.pick[4], expect.pick[5],
                    expect.cursor, (unsigned long long)expect.waits, (unsigned long long)expect.jobs,
                    TABLE[i].pick[0], TABLE[i].pick[1], TABLE[i].pick[2], TABLE[i].pick[3],
                    TABLE[i].pick[4], TABLE[i].pick[5], TABLE[i].cursor, TABLE[i].waits, TABLE[i].jobs);
            ok = 0;
            continue;
        }
        ok &= check_state(&st, TABLE[i].name);
    }
    if (ok) printf("PASS %u rows of the state table: 16 workloads, 6 lanes\n",
                   (unsigned)(sizeof(TABLE) / sizeof(TABLE[0])));
    return ok;
}

/* ---- random states ---- */

static u64 s_seed = 0x9E3779B97F4A7C15ull;
static u32 rnd(u32 n)
{
    s_seed ^= s_seed << 13; s_seed ^= s_seed >> 7; s_seed ^= s_seed << 17;
    return n ? (u32)(s_seed % n) : 0;
}

static void random_registry(void)
{
    for (u32 wid = 0; wid < WKLS; wid++) {
        const u32 where = rnd(100);
        s_where[wid] = where < 70 ? HERE : where < 85 ? THERE : ABSENT;
        const u32 data = rnd(100);
        s_data[wid] = data < 70 ? LIST(wid) : data < 85 ? LIST(rnd(WKLS)) : 0x41000000ull + (u64)rnd(64) * 0x1000ull;
        s_lifted[wid] = wid != 11;
    }
}

static void random_state(State* st)
{
    base_state(st);
    st->enabled = st->signal = 0;
    for (u32 wid = 0; wid < WKLS; wid++) {
        if (rnd(100) < 85) st->enabled |= 1u << wid;
        if (rnd(100) < 20) st->signal |= 1u << wid;
        const u32 kind = rnd(10);
        st->state[wid] = kind < 8 ? 2 : kind == 8 ? (u8)rnd(2) : 3;
        st->maxcont[wid] = rnd(100) < 5 ? 0 : (u8)(1 + rnd(6));
        st->ready[wid] = rnd(10) < 6 ? 0 : (u8)(1 + rnd(3));
        st->active[wid] = rnd(10) < 7 ? 0 : (u8)(1 + rnd(3));
        st->idle[wid] = (u8)rnd(5);
        st->arg[wid] = 0x50000ull + (u64)rnd(64) * 0x100ull;
        for (u32 sn = 0; sn < LANES; sn++) st->prio[wid][sn] = rnd(100) < 25 ? 0 : (u8)(1 + rnd(16));
    }
    st->cursor = rnd(WKLS);
    st->pass_no = rnd(64);
    st->timed = (int)rnd(2);
    st->mode = st->timed ? MODE_FULL : MODE_KICK;
    st->busy = rnd(64);
    st->nspus = 1 + rnd(LANES);
    /* Seven of ten states wait on the job list of a workload, one on no list,
     * and two on a list that no workload has. The list does not depend on the
     * registry: a list stays across registry changes, and the cache of the
     * wanted workload must not. */
    const u32 kind = rnd(10);
    st->list = kind < 7 ? LIST(rnd(WKLS)) : kind == 7 ? 0 : 0x42000000ull + (u64)rnd(64) * 0x1000ull;
    /* One of four states is the self-pick of one lane. */
    if (rnd(4) == 0) {
        st->mode = MODE_SELF;
        st->busy = 0x3F & ~(1u << rnd(st->nspus));
    }
}

static int check_random(u32 trials)
{
    u32 registry_changes = 0;
    for (u32 i = 0; i < trials; i++) {
        /* One of three states comes with another registry. The cache of the
         * wanted workload must follow each change. */
        if (rnd(3) == 0) { random_registry(); load_registry(); registry_changes++; }
        State st;
        random_state(&st);
        if (!check_state(&st, "random state")) {
            fprintf(stderr, "FAIL random state %u of %u (after %u registry changes)\n", i, trials, registry_changes);
            return 0;
        }
    }
    printf("PASS %u random states with %u registry changes: 3 passes each\n", trials, registry_changes);
    return 1;
}

/* ---- SPURS_PICK_STATS=1 and the time of a pass ---- */

static void idle_state(State* st) { base_state(st); }
static void loaded_state(State* st)
{
    base_state(st);
    for (u32 wid = 0; wid < 6; wid++) st->ready[wid] = 1;   /* each lane takes one workload */
}
static void one_lane_state(State* st)
{ base_state(st); st->busy = 0x3e; st->ready[0] = 1; }   /* lane 0 is free and takes workload 0 */

static int check_stats(void)
{
    /* 512 snapshot passes of six free lanes that find nothing: one line. */
    State st;
    idle_state(&st);
    struct SpursInst* si = &s_inst[0];
    for (u32 i = 0; i < 512; i++) {
        load_state(si, &st);
        snapshot_pass(si, &st, MODE_KICK);
    }
    assert(s_pick_passes == 512 && s_pick_none == 0 && s_pick_picks == 0);   /* the line reset the sums */
    printf("PASS 512 snapshot passes with SPURS_PICK_STATS=1\n");
    return 1;
}

static int compare_i64(const void* a, const void* b)
{
    const long long x = *(const long long*)a, y = *(const long long*)b;
    return x < y ? -1 : x > y ? 1 : 0;
}
enum { SAMPLES = 2001, PASSES = 16 };   /* timing: samples by row, passes by sample */

/* The median of the differences of two samples, in microseconds by pass. A
 * noisy sample of the resets alone can be the slower one, so a difference can
 * be negative. The median does not move with the outliers. */
static double median_us(const u64* resets, const u64* passes, u32 n)
{
    static long long d[SAMPLES];
    for (u32 i = 0; i < n; i++) d[i] = (long long)passes[i] - (long long)resets[i];
    qsort(d, n, sizeof(*d), compare_i64);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (double)d[n / 2] * 1000000.0 / (double)f.QuadPart / (double)PASSES;
}

/* The old pass and the snapshot pass alternate, so a drift of the host moves
 * both. A sample is the time of 16 passes. The clock of the host has a step of
 * 100 ns, and a pass is shorter than that.
 * idle: six free lanes find nothing. The state does not change: no reset.
 * loaded: the free lanes take workloads. Each pass needs a reset of the
 * state before it. A sample is the time of 16 resets and passes less the
 * time of 16 resets. */
static void time_row(const char* what, void (*make)(State*), int reset)
{
    static u64 sample[3][SAMPLES];
    struct SpursInst* si = &s_inst[0];
    State st;
    for (u32 i = 0; i < SAMPLES; i++) {
        /* variant 0: the resets. variant 1: resets and old passes.
         * variant 2: resets and snapshot passes. */
        for (int variant = 0; variant < 3; variant++) {
            make(&st);
            load_state(si, &st);
            LARGE_INTEGER a, b;
            QueryPerformanceCounter(&a);
            for (u32 p = 0; p < PASSES; p++) {
                if (p && reset) load_state(si, &st);
                if (variant == 1) old_pass(si, &st, MODE_KICK);
                if (variant == 2) snapshot_pass(si, &st, MODE_KICK);
            }
            QueryPerformanceCounter(&b);
            sample[variant][i] = (u64)(b.QuadPart - a.QuadPart);
        }
    }
    printf("TIME %s old_us=%.2f snapshot_us=%.2f\n", what,
           median_us(sample[0], sample[1], SAMPLES), median_us(sample[0], sample[2], SAMPLES));
}

int main(int argc, char** argv)
{
    assert(argc >= 2 && argc <= 3);
    const int expected = atoi(argv[1]);
    vm_base = calloc(1u << 20, 1);
    assert(vm_base);
    assert(spurs_wait_priority_on());       /* the fixture counts the waits */
    assert(spurs_pick_snapshot_on() == expected);
    table_registry();
    for (u32 wid = 0; wid < WKLS; wid++) {
        for (u32 i = 0; i < PM_SIZE; i++) vm_base[PM_EA(wid) + i] = (u8)(0xA0 + wid + i);
        s_fingerprint[wid] = spu_workload_fingerprint(vm_base + PM_EA(wid), PM_SIZE);
    }
    load_registry();
    struct SpursInst* si = &s_inst[0];
    si->ea = INST_EA;
    spurs_wait_priority_set(fixture_job_list, NULL);
    int ok;
    if (argc == 3 && !strcmp(argv[2], "stats")) {
        ok = check_stats();
    } else if (argc == 3 && !strcmp(argv[2], "time")) {
        time_row("idle-pass", idle_state, 0);
        time_row("one-free-lane-pass", one_lane_state, 1);
        time_row("loaded-pass", loaded_state, 1);
        ok = 1;
    } else {
        ok = check_table() & check_random(100000);
    }
    spurs_wait_priority_set(NULL, NULL);
    if (!ok) { fprintf(stderr, "FAIL spurs pick snapshot\n"); return 1; }
    printf("PASS spurs pick snapshot: SPURS_PICK_SNAPSHOT switch %d\n", expected);
    return 0;
}
