/* Manufactured policy modules exercise the real initializer, scheduler and
 * SPU policy execution. No game code, addresses or completion substitutions.
 *
 * A PPU thread that waits on a job list cannot continue until the workload of
 * that job list ran. SPURS_WAIT_PRIORITY=1 tests that workload first on each
 * free lane. SPURS_LANE_HOLD=1 also keeps one lane free for it: while the
 * wait is active, a free lane takes another workload only while the other
 * workloads hold fewer than lanes - 1 lanes. The lane sleeps on its own
 * condition variable until the waited workload has demand.
 */
#include "spurs_scheduler_observer_fixture.h"
int fixture_unbounded_dispatch(const uint8_t* pm,uint32_t size,uint32_t data);
#define spu_workload_dispatch_async fixture_unbounded_dispatch
#include "../libs/spurs/cellSpurs.c"
#undef spu_workload_dispatch_async
/* Keep lock witnesses active for authored policies, whose paired unlock lives
 * in the actual production implementation. */
#include <assert.h>
#include <stdatomic.h>
#include "../runtime/spu/spu_coherency.h"

void spu_indirect_branch(spu_context*);
void spu_halt(spu_context*);
/* g_active_ctx: _cellSpursSendSignal prints the guest lr of the caller. The loader owns it. */
PPU_THREAD_LOCAL ppu_context* g_active_ctx;
uint8_t* vm_base;
uint32_t ppu_vm_size=0x20000;
int g_resv_store_active;
uint32_t g_ww_lo,g_ww_hi,g_barrier_sync_watch;
uint32_t g_spu_image_src_ea,g_spu_image_ls_start,g_spu_image_span;
unsigned long long ps3_ms_now(void)
{
#ifdef _WIN32
    LARGE_INTEGER n,f; QueryPerformanceCounter(&n); QueryPerformanceFrequency(&f);
    return (unsigned long long)(n.QuadPart*1000/f.QuadPart);
#else
    struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
    return (unsigned long long)t.tv_sec*1000u+(unsigned)t.tv_nsec/1000000u;
#endif
}
void ppu_resv_break_store(uint64_t ea) {(void)ea;}
void ps3_ww_report_inline(uint32_t a,uint64_t v,int w){(void)a;(void)v;(void)w;}
static atomic_uint canceled_queues;
void sys_event_queue_cancel_by_id(u32 id) { assert(id==3 || id==4);atomic_fetch_or(&canceled_queues,1u<<id); }
void sys_event_queue_uncancel_by_id(u32 id) {(void)id;}
/* COFF linkers resolve references in unrelated HLE entry points before dead
 * stripping. Those APIs are outside this policy-scheduler fixture: trap if
 * reached, rather than fabricating task or event completion. */
static void unexpected_api(const char* name)
{
    fprintf(stderr,"FAIL: unexpected out-of-scope API: %s\n",name);abort();
}
void spurs_taskset_init(uint32_t ea,uint32_t spurs,uint64_t args,uint32_t wid,
                       uint32_t size,uint32_t evf1,uint32_t evf2)
{ unexpected_api("taskset init"); }
void spurs_taskset_add_task(uint32_t ea,uint32_t id,uint64_t elf,uint64_t context,
                           const uint32_t args[4],const uint32_t pattern[4])
{ unexpected_api("taskset add task"); }
int sys_event_queue_push_by_id(uint32_t id,uint64_t source,uint64_t a,uint64_t b,uint64_t c)
{ unexpected_api("job-chain event push");abort(); }
uint64_t spurs_pm_build_context(uint8_t* ls,uint32_t ea,uint32_t id,uint32_t a,uint32_t b)
{ unexpected_api("taskset context build");abort(); }
void ydkj_wake_all_event_flags(void)
{ unexpected_api("unrelated event-flag wake"); }
/* Observe the legacy bypass without substituting any policy completion. */
int fixture_unbounded_dispatch(const uint8_t* pm,uint32_t size,uint32_t data)
{ (void)pm;(void)size;(void)data;return 0; }

enum { SPURS_EA=0x1000, WID_EA=0x8000, PRIO_EA=0x8020, LIST_EA=0x5000,
       PM_OTHER=0x9000, PM_WAITED=0x9100, PM_THIRD=0x9200,
       OTHER=0, WAITED=1, THIRD=2, JOBS=64, DEADLINE_MS=5000 };

static atomic_uint tickets[16];      /* jobs that a policy can claim: the demand */
static atomic_uint claims[16];       /* jobs that a policy claimed */
static atomic_uint polls[16];        /* runs of a policy that found no demand */
static atomic_uchar gate[16][JOBS];  /* a claimed job ends when its gate is set */
static atomic_uint ended;            /* jobs that ended */
static atomic_uintptr_t waited_list_address;   /* the job list address a PPU thread waits on, or 0 */
static unsigned lane_of[16][JOBS], ended_at_claim[16][JOBS];

/* The callback of SPURS_WAIT_PRIORITY: the job list address of the wait. */
static uint64_t waited_list(void *ctx) { (void)ctx; return atomic_load(&waited_list_address); }

static void leave_policy(spu_context* c) { c->pc=SPURS_PM_EXIT_TO_KERNEL_LS;spu_indirect_branch(c); }

/* One run claims one job of the demand, or is an idle poll without demand.
 * An idle poll ends the demand in the ready byte, so the lane does not run
 * the policy again for that demand. A claimed job cannot be preempted. */
static void job_policy(spu_context* c)
{
    u32 ea=spu_ls_read32(c,0x1C4),wid=spu_ls_read32(c,0x1DC),lane=spu_ls_read32(c,0x1C8);
    struct SpursInst* si=spurs_inst_find(ea);
    assert(ea==SPURS_EA && si && wid<16 && lane<si->nspus);
    AcquireSRWLockExclusive(&si->lock);
    unsigned left=atomic_load(&tickets[wid]);
    if (!left) {
        vm_base[ea+SPURS_WKL_READY1+wid]=0;
        ReleaseSRWLockExclusive(&si->lock);
        atomic_fetch_add(&polls[wid],1);
        leave_policy(c);
        return;
    }
    atomic_store(&tickets[wid],left-1);
    vm_base[ea+SPURS_WKL_READY1+wid]=(u8)(left-1);
    unsigned job=atomic_fetch_add(&claims[wid],1);
    assert(job<JOBS);
    lane_of[wid][job]=lane;
    ended_at_claim[wid][job]=atomic_load(&ended);
    ReleaseSRWLockExclusive(&si->lock);
    while (!atomic_load(&gate[wid][job])) Sleep(1);
    atomic_fetch_add(&ended,1);
    leave_policy(c);
}

/* The marker wait begins and workload wid gets n jobs in one lock section of
 * the instance. It waits until no lane of parked runs a policy: a run that
 * starts without demand reads the demand later, so it can claim a job of the
 * new demand. Such a run is not a lane that the rule gives to other work. */
static void wait_then_publish(u32 wid,unsigned n,u32 parked)
{
    struct SpursInst* si=spurs_inst_find(SPURS_EA);
    for (;;) {
        AcquireSRWLockExclusive(&si->lock);
        unsigned busy=0;
        for (unsigned sn=0;sn<si->nspus;sn++) busy|=(unsigned)(si->slots[sn].busy!=0)<<sn;
        if (!(busy&parked)) break;
        ReleaseSRWLockExclusive(&si->lock);
        Sleep(1);
    }
    atomic_store(&waited_list_address,LIST_EA);          /* the marker wait begins */
    unsigned left=atomic_load(&tickets[wid])+n;
    atomic_store(&tickets[wid],left);
    vm_base[SPURS_EA+SPURS_WKL_READY1+wid]=(u8)left;
    const int kick=left?spurs_kick_mark(si):0;
    ReleaseSRWLockExclusive(&si->lock);
    if (kick) spurs_kick_wake(si);
}

/* The job list of the workload gets n more jobs: the ready byte is the demand. */
static void publish(u32 wid,unsigned n)
{
    struct SpursInst* si=spurs_inst_find(SPURS_EA);
    AcquireSRWLockExclusive(&si->lock);
    unsigned left=atomic_load(&tickets[wid])+n;
    atomic_store(&tickets[wid],left);
    vm_base[SPURS_EA+SPURS_WKL_READY1+wid]=(u8)left;
    const int kick=left?spurs_kick_mark(si):0;
    ReleaseSRWLockExclusive(&si->lock);
    if (kick) spurs_kick_wake(si);
}
static void release(u32 wid,unsigned job) { atomic_store(&gate[wid][job],1); }

static void wait_for(atomic_uint* p,unsigned value,const char* what)
{
    const unsigned long long deadline=ps3_ms_now()+DEADLINE_MS;
    do { if(atomic_load(p)>=value)return;Sleep(1); } while(ps3_ms_now()<deadline);
    fprintf(stderr,"FAIL: %s (value %u, wanted %u)\n",what,atomic_load(p),value);exit(1);
}
/* Waits for n more scans of a free lane while a PPU thread waits on a job list. */
static void wait_scans(unsigned n)
{
    const uint64_t base=s_wait_priority_waits;
    const unsigned long long deadline=ps3_ms_now()+DEADLINE_MS;
    do { if(s_wait_priority_waits>=base+n)return;Sleep(1); } while(ps3_ms_now()<deadline);
    fprintf(stderr,"FAIL: %u scans of the free lane in %d ms (got %llu)\n",
            n,DEADLINE_MS,(unsigned long long)(s_wait_priority_waits-base));
    exit(1);
}
static void finalize(u32 ea)
{
    const unsigned long long deadline=ps3_ms_now()+DEADLINE_MS;
    do {
        s32 rc=cellSpursFinalize((CellSpurs*)(uintptr_t)ea);
        if (!rc) return;
        assert((u32)rc==CELL_SPURS_CORE_ERROR_BUSY);Sleep(1);
    } while(ps3_ms_now()<deadline);
    assert(!"finalize failed to join after real policy return");
}
static void register_pm(unsigned ea,unsigned byte,spu_lifted_entry_fn fn,int image)
{
    memset(vm_base+ea,byte,16);
    spu_workload_register_img(spu_workload_fingerprint(vm_base+ea,16),fn,image,"manufactured lane hold fixture");
}
/* Adds one workload: slot 1 is the workload of the waited job list. */
static u32 add_workload(unsigned slot,const u8* priority,u32 maxcont)
{
    static const u32 pm[3]={PM_OTHER,PM_WAITED,PM_THIRD};
    static const u32 list[3]={0x6000,LIST_EA,0x6002};
    const u32 prio_ea=priority?PRIO_EA+16u*slot:0;
    if (priority) memcpy(vm_base+prio_ea,priority,8);
    assert(cellSpursAddWorkload((CellSpurs*)(uintptr_t)SPURS_EA,(u32*)(uintptr_t)WID_EA,
           (void*)(uintptr_t)pm[slot],16,(u64)list[slot],(const u8*)(uintptr_t)prio_ea,1,maxcont)==0);
    const u32 wid=vm_read32(WID_EA);
    assert(wid==slot);
    return wid;
}
static void end_all(void)
{
    for (u32 wid=0;wid<3;wid++)
        for (unsigned job=0;job<JOBS;job++) atomic_store(&gate[wid][job],1);
    finalize(SPURS_EA);
}

/* No wait is active: every lane takes the other work. */
static void no_wait(void)
{
    u32 p=add_workload(OTHER,NULL,6), w=add_workload(WAITED,NULL,6);
    publish(p,8);
    wait_for(&claims[p],6,"without a wait all six lanes take other work");
    assert(atomic_load(&claims[w])==0);
    end_all();
}

/* SPURS_LANE_HOLD without SPURS_WAIT_PRIORITY: the switch alone holds nothing. */
static void hold_alone(void)
{
    u32 p=add_workload(OTHER,NULL,6), w=add_workload(WAITED,NULL,6);
    publish(p,5);
    wait_for(&claims[p],5,"five lanes did not take the other workload");
    wait_for(&polls[p],1,"the sixth lane did not return its run without demand");
    atomic_store(&waited_list_address,LIST_EA);          /* the marker wait begins */
    publish(p,3);
    wait_for(&claims[p],6,"SPURS_LANE_HOLD without SPURS_WAIT_PRIORITY held a lane");
    atomic_store(&waited_list_address,0);                /* the wait ends */
    end_all();
}

/* Five lanes are busy and one is free. With the rule the free lane stays
 * free and the waited workload starts there. Without the rule the free lane
 * takes other work first. The waited workload then starts when one of the
 * five jobs ends: SPURS_WAIT_PRIORITY tests it first on that lane. */
static void free_lane(int mode)
{
    u32 p=add_workload(OTHER,NULL,6), w=add_workload(WAITED,NULL,6);
    publish(p,5);
    wait_for(&claims[p],5,"five lanes did not take the other workload");
    unsigned used=0;
    for (unsigned job=0;job<5;job++) used|=1u<<lane_of[p][job];
    assert(used!=0x3f);
    const uint64_t holds=s_lane_hold_holds, blocked=s_lane_hold_blocked;
    /* The marker wait begins. The other workload has no demand: its idle
     * polls must not use the free lane. */
    wait_then_publish(p,0,(u32)~used&0x3fu);
    const unsigned polls_before=atomic_load(&polls[p]);
    if (mode) {
        wait_scans(20);                               /* 16 passes cover each poll phase */
        assert(atomic_load(&polls[p])==polls_before && "the held lane ran a poll of the other workload");
    }
    publish(p,3);
    if (mode) {
        wait_scans(12);                                /* a late pass of the coordinator */
        assert(atomic_load(&claims[p])==5 && "the free lane took other work while a PPU thread waited");
        assert(s_lane_hold_holds>holds && "the free lane was not held");
        assert(s_lane_hold_blocked>blocked && "no admission of other work was refused on the held lane");
    } else {
        wait_for(&claims[p],6,"the free lane did not take other work");
        assert(!(used & (1u<<lane_of[p][5])) && "the sixth job of the other workload did not take the free lane");
    }
    publish(w,1);
    if (!mode) {
        Sleep(100);
        assert(atomic_load(&claims[w])==0 && "the waited workload started without a free lane");
        release(p,0);                                    /* the lane runs the waited workload first */
    }
    wait_for(&claims[w],1,"the waited workload did not start");
    if (mode) {
        assert(!(used & (1u<<lane_of[w][0])) && "the waited workload did not start on the free lane");
        assert(ended_at_claim[w][0]==0 && "a job ended before the waited workload started");
    } else {
        assert(lane_of[w][0]==lane_of[p][0] && "the lane that ended its job did not run the waited workload first");
        assert(ended_at_claim[w][0]==1);
    }
    atomic_store(&waited_list_address,0);                /* the wait ends */
    end_all();
}

/* Six lanes are busy with jobs that cannot be preempted. With the rule the
 * lane of the first job that ends is held: the waited workload starts there.
 * Without the rule that lane takes other work, and the waited workload
 * starts when a second job ends. */
static void busy_lanes(int mode)
{
    u32 p=add_workload(OTHER,NULL,6), w=add_workload(WAITED,NULL,6);
    publish(p,8);
    wait_for(&claims[p],6,"six lanes did not take the other workload");
    atomic_store(&waited_list_address,LIST_EA);          /* the marker wait begins: no lane is free */
    Sleep(50);
    assert(atomic_load(&claims[w])==0 && atomic_load(&claims[p])==6 && "a busy lane was preempted");
    const uint64_t holds=s_lane_hold_holds;
    const unsigned first=lane_of[p][0];
    release(p,0);
    wait_for(&ended,1,"the first job did not end");
    if (mode) {
        wait_scans(12);
        assert(atomic_load(&claims[p])==6 && "the lane took other work at the next completion");
        assert(s_lane_hold_holds>holds && "the lane of the first completed job was not held");
        publish(w,1);
        wait_for(&claims[w],1,"the held lane did not run the waited workload");
        assert(lane_of[w][0]==first && "the waited workload did not start on the held lane");
        assert(atomic_load(&ended)==1 && ended_at_claim[w][0]==1 &&
               "a second job ended before the waited workload started");
        assert((u32)cellSpursFinalize((CellSpurs*)SPURS_EA)==CELL_SPURS_CORE_ERROR_BUSY &&
               "five jobs run and one lane is held: shutdown is still refused");
    } else {
        wait_for(&claims[p],7,"the lane did not take other work after the first job ended");
        assert(lane_of[p][6]==first && "the seventh job of the other workload did not take that lane");
        publish(w,1);
        Sleep(100);
        assert(atomic_load(&claims[w])==0 && "the waited workload started without a free lane");
        release(p,1);
        wait_for(&claims[w],1,"the waited workload did not start at the next completion");
        assert(lane_of[w][0]==lane_of[p][1] && "the waited workload did not start on the lane that ended its job");
        assert(ended_at_claim[w][0]==2);
    }
    atomic_store(&waited_list_address,0);                /* the wait ends */
    end_all();
}

/* The wait ends while a lane is held: all lanes take other work again. */
static void cleared_owner(int mode)
{
    u32 p=add_workload(OTHER,NULL,6), w=add_workload(WAITED,NULL,6);
    publish(p,8);
    wait_for(&claims[p],6,"six lanes did not take the other workload");
    atomic_store(&waited_list_address,LIST_EA);          /* the marker wait begins */
    const unsigned first=lane_of[p][0];
    release(p,0);
    wait_for(&ended,1,"the first job did not end");
    if (mode) {
        wait_scans(12);
        assert(atomic_load(&claims[p])==6 && "the lane took other work while a PPU thread waited");
    }
    atomic_store(&waited_list_address,0);                /* the wait ends */
    wait_for(&claims[p],7,"after the wait a free lane did not take other work");
    assert(lane_of[p][6]==first && "the free lane did not take the other work");
    end_all();
}

/* One lane: nothing is held. The lane takes other work while the waited
 * workload has no demand, and runs the waited workload first when it has. */
static void one_lane(void)
{
    u32 p=add_workload(OTHER,NULL,1), w=add_workload(WAITED,NULL,1);
    atomic_store(&waited_list_address,LIST_EA);          /* the marker wait begins */
    publish(p,2);
    wait_for(&claims[p],1,"the only lane did not take other work while the waited workload had no demand");
    publish(w,1);                                        /* demand while the lane is busy */
    release(p,0);
    wait_for(&claims[w],1,"the only lane did not run the waited workload first");
    assert(lane_of[w][0]==0 && ended_at_claim[w][0]==1);
    release(w,0);
    wait_for(&claims[p],2,"the only lane did not take other work after the waited workload");
    assert(ended_at_claim[p][1]==2 && "the second job of the other workload started before the waited workload ended");
    release(p,1);
    wait_for(&ended,3,"a released job did not end");
    publish(w,1);                                        /* demand while the lane is free */
    wait_for(&claims[w],2,"the only lane did not run the waited workload first");
    assert(ended_at_claim[w][1]==3);
    release(w,1);
    wait_for(&ended,4,"a released job did not end");
    atomic_store(&waited_list_address,0);                /* the wait ends */
    end_all();
    assert(s_lane_hold_holds==0 && s_lane_hold_blocked==0 && "one lane was held");
}

/* A lane that cannot run the waited workload is not held for it: the other
 * workload runs there while a PPU thread waits. The other work holds lanes
 * 0 to 4 first (its maximum contention is five), so lane 5 is the free lane. */
static void lane_without_priority(void)
{
    static const u8 prio[8]={1,1,1,1,1,0,1,1};   /* lane 5 has no priority for the waited workload */
    u32 p=add_workload(OTHER,NULL,5);
    publish(p,5);
    wait_for(&claims[p],5,"five lanes did not take the other workload");
    u32 w=add_workload(WAITED,prio,1), t=add_workload(THIRD,NULL,6);
    atomic_store(&waited_list_address,LIST_EA);          /* the marker wait begins */
    const uint64_t holds=s_lane_hold_holds, blocked=s_lane_hold_blocked;
    publish(t,3);
    wait_for(&claims[t],1,"the lane that cannot run the waited workload did not take other work");
    assert(lane_of[t][0]==5 && "the other workload did not start on the free lane 5");
    assert(s_lane_hold_holds==holds && s_lane_hold_blocked==blocked &&
           "a lane was held for a workload that cannot run on it");
    atomic_store(&waited_list_address,0);                /* the wait ends */
    end_all();
}

/* The waited workload runs on one lane and the other work takes the lanes
 * that remain below lanes - 1. */
static void waited_beside_other(void)
{
    u32 p=add_workload(OTHER,NULL,4), w=add_workload(WAITED,NULL,6);
    atomic_store(&waited_list_address,LIST_EA);          /* the marker wait begins */
    publish(p,4);
    wait_for(&claims[p],4,"four lanes did not take the other workload");
    publish(w,1);
    wait_for(&claims[w],1,"the waited workload did not start");
    assert(cellSpursSetMaxContention((CellSpurs*)SPURS_EA,p,6)==0);
    const unsigned waited_lane=lane_of[w][0];
    unsigned used=1u<<waited_lane;
    for (unsigned job=0;job<4;job++) used|=1u<<lane_of[p][job];
    unsigned busy=0;
    for (unsigned lane=0;lane<6;lane++) busy+=(used>>lane)&1u;
    assert(busy==5 && "five lanes are busy: four with other work, one with the waited workload");
    publish(p,1);
    wait_for(&claims[p],5,"the sixth lane did not take other work beside the waited workload");
    assert(!(used & (1u<<lane_of[p][4])) && "the fifth job of the other workload ran on a busy lane");
    atomic_store(&waited_list_address,0);                /* the wait ends */
    end_all();
}

int main(int argc,char** argv)
{
    const char* name=argc>1?argv[1]:"";
    const int mode=argc>2?atoi(argv[2]):0;
    vm_base=calloc(1,ppu_vm_size); assert(vm_base);
    register_pm(PM_OTHER,0x11,job_policy,90);
    register_pm(PM_WAITED,0x22,job_policy,91);
    register_pm(PM_THIRD,0x33,job_policy,92);
    spurs_wait_priority_set(waited_list,NULL);
    assert(cellSpursInitialize((CellSpurs*)SPURS_EA,!strcmp(name,"one")?1:6,0,0,0)==0);
    if (!strcmp(name,"nowait")) no_wait();
    else if (!strcmp(name,"free")) free_lane(mode);
    else if (!strcmp(name,"busy")) busy_lanes(mode);
    else if (!strcmp(name,"cleared")) cleared_owner(mode);
    else if (!strcmp(name,"one")) one_lane();
    else if (!strcmp(name,"priority")) lane_without_priority();
    else if (!strcmp(name,"beside")) waited_beside_other();
    else if (!strcmp(name,"alone")) hold_alone();
    else { fprintf(stderr,"FAIL: unknown case %s\n",name); return 1; }
    printf("lane_hold counters holds=%llu blocked_jobs=%llu\n",
           (unsigned long long)s_lane_hold_holds,(unsigned long long)s_lane_hold_blocked);
    printf("PASS SPURS lane hold %s hold=%d\n",name,mode);
    return 0;
}
