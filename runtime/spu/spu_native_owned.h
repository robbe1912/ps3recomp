/* Opt-in compatibility bridge: policy stays interpreted; only existing
 * resident-code owners may execute compiled jobs. The staging loader remains
 * responsible for code identity and invalidating overwritten owners. Configure
 * SPU_NATIVE_OWNED_JOBS=0|1 before workers start; unset preserves the runtime.
 * SPU_NATIVE_OWNED_IMAGE optionally restricts admission to one resident image.
 * SPU_NATIVE_POLICY_PASS=1 admits the lifted policy text outside the
 * kernel-home window of a policy context whose module load proved its text
 * identity. SPU_PM_HOME_PASS=1 admits the module entry and the interrupt
 * glue at the start of that window while each admission proves their bytes. */
#ifndef SPU_NATIVE_OWNED_H
#define SPU_NATIVE_OWNED_H
#include "spu_context.h"
#include "spu_job_dump.h"
#ifdef __cplusplus
extern "C" {
#endif
int spu_native_owned_enabled(void);
int spu_native_owned_image(void); /* zero means unrestricted */
int spu_native_owned_observed(void);
int spu_native_policy_pass_enabled(void);
int spu_pm_home_pass_enabled(void);
/* The option readers run once per process. They store the option value plus
 * one with an atomic exchange into the process-wide words below, and
 * return the option value. */
/* Process-wide option values as plain globals: the hot paths read them with
 * one load and no TLS indirection or call. A word is 0 until the option is
 * read the first time; then it holds the option value plus one, so that 0 is
 * not mistaken for "not read". One merged definition per program, like the
 * gate words in spu_context.h: a target links the readers or it does not,
 * and the words exist in both cases. */
SPU_GATE int g_spu_native_owned_mode = 0;     /* SPU_NATIVE_OWNED_JOBS */
SPU_GATE int g_spu_native_owned_observed = 0; /* an observation option is on */
SPU_GATE int g_spu_native_owned_image = 0;    /* SPU_NATIVE_OWNED_IMAGE */
SPU_GATE int g_spu_native_policy_pass = 0;  /* SPU_NATIVE_POLICY_PASS */
SPU_GATE int g_spu_pm_home_pass = 0;         /* SPU_PM_HOME_PASS */
static inline int spu_owned_word_load(const int* word) {
#if defined(_MSC_VER) && !defined(__clang__)
    return *(const volatile int*)word;
#else
    return __atomic_load_n(word, __ATOMIC_RELAXED);
#endif
}
static inline void spu_owned_word_store(int* word, int value) {
#if defined(_MSC_VER) && !defined(__clang__)
    _InterlockedExchange((volatile long*)word, (long)value);
#else
    __atomic_exchange_n(word, value, __ATOMIC_RELAXED);
#endif
}
static inline int spu_owned_word_claim(int* word, int value) {
#if defined(_MSC_VER) && !defined(__clang__)
    return _InterlockedCompareExchange((volatile long*)word, (long)value, 0) == 0;
#else
    int expected = 0;
    return __atomic_compare_exchange_n(word, &expected, value, 0,
                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED);
#endif
}
static inline int spu_owned_jobs(void) {
    int word = spu_owned_word_load(&g_spu_native_owned_mode);
    return word ? word - 1 : spu_native_owned_enabled();
}
static inline int spu_owned_observed(void) {
    int word = spu_owned_word_load(&g_spu_native_owned_observed);
    return word ? word - 1 : spu_native_owned_observed();
}
static inline int spu_owned_image(void) {
    int word = spu_owned_word_load(&g_spu_native_owned_image);
    return word ? word - 1 : spu_native_owned_image();
}
static inline int spu_owned_policy_pass(void) {
    int word = spu_owned_word_load(&g_spu_native_policy_pass);
    return word ? word - 1 : spu_native_policy_pass_enabled();
}
static inline int spu_owned_pm_home_pass(void) {
    int word = spu_owned_word_load(&g_spu_pm_home_pass);
    return word ? word - 1 : spu_pm_home_pass_enabled();
}
void spu_native_owned_interpret(spu_context* ctx);
/* Bounded native dispatcher call; ordinary stop/budget APIs stay reference. */
uint32_t spu_interp_run_native_call(spu_context* ctx,uint32_t start,uint32_t stop);
extern int g_spu_ls_probe;
/* Native policy-module services (SPU_PM_NATIVE_SVC=1, default off; see
 * spu_channels.c). A title registers the policy image's services once, before
 * SPU workers start: entries compiled job code calls with bisl, and the LS
 * code ranges they reach. Each call runs compiled only while those ranges in
 * LS equal the pristine text, which must hash (FNV-1a, whole registered text:
 * tmpl_len bytes from guest EA tmpl_ea, then zeros) to text_fnv. */
#define SPU_PM_SERVICES_MAX_ENTRIES 8
#define SPU_PM_SERVICES_MAX_RANGES 32
#define SPU_PM_SERVICES_COUNTERS 7  /* native, verify ok/bad/incomplete/overflow, text differs, not a job call */
typedef struct {
    int image_id;
    uint32_t ls_base, text_len;     /* policy text in LS */
    uint32_t tmpl_ea, tmpl_len;     /* pristine text in guest memory */
    uint64_t text_fnv;
    const uint32_t* entries; int nentries;
    const uint32_t (*code)[2]; int ncode;   /* [lo, hi) LS ranges */
} spu_pm_services;
void spu_pm_services_register(const spu_pm_services* services);
void spu_pm_services_counters(uint64_t out[SPU_PM_SERVICES_COUNTERS]);
extern int g_spu_pm_svc_on;
int spu_pm_svc_can_run(const spu_context* ctx, uint32_t pc);
void spu_pm_svc_drain_done(spu_context* ctx, uint32_t return_pc);
/* The bracket a native service was entered from: the caller's context, the
 * job's return pc and the bracket depth (spu_channels.c owns the scope). The
 * admission test reads the context here without a call. */
typedef struct { const spu_context* ctx; uint32_t ret; int depth; } svc_scope;
SPU_GATE SPU_THREAD_LOCAL svc_scope g_spu_svc_scope = {0};

/* Native policy pass (SPU_NATIVE_POLICY_PASS=1, default off). A policy
 * context runs its lifted policy text outside the kernel-home window
 * [img_ls_base, img_ls_base + SPU_PM_POLICY_PASS_HOME) while pm_pass_end
 * holds the exclusive end of its image window. Only the module load sets
 * that end, and only when the loaded window hashes to the registered key of
 * the context's image and the lifts carry LS addresses as their labels
 * (spurs_policy.c). The admission covers pcs, not entries: native policy
 * code starts only where spu_lifted_lookup finds a lifted entry, and every
 * other pc of the window stays interpreted. The stop list, the resident
 * owners, the image scope and the services come first and keep their rules.
 * The admission ends with the image: code above the window, such as a job,
 * still needs a resident owner. */
#define SPU_PM_POLICY_PASS_HOME 0xA00u
static inline int spu_pm_policy_pass_ok(const spu_context* ctx, uint32_t pc) {
    return ctx->pm_pass_end != 0 && pc >= ctx->img_ls_base + SPU_PM_POLICY_PASS_HOME &&
           pc < ctx->pm_pass_end;
}
/* Kernel-home pass (SPU_PM_HOME_PASS=1, default off; it needs the policy
 * pass). The first SPU_PM_HOME_PASS_SPAN bytes of the image window hold the
 * module entry and the interrupt glue of the MotorStorm policy image. The
 * module load stores the hash of these bytes in the context when the policy
 * pass admitted the image and a lifted entry exists at the glue address
 * (spurs_policy.c). An admission at a pc of the span compares the hash of
 * the bytes in LS with the stored hash: the guest can write them. While the
 * context holds the hash, the interrupt frame and the saved register file do
 * not stop the lifted code, so the lifted glue and the lifted code it calls
 * run inside the interrupt of their own context. A job context never holds
 * the hash. */
#define SPU_PM_HOME_PASS_SPAN 0x100u
#define SPU_PM_HOME_PASS_GLUE 0x2Cu    /* image offset of the interrupt glue */
static inline uint64_t spu_pm_home_hash(const uint8_t* ls) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < SPU_PM_HOME_PASS_SPAN; i += sizeof(uint64_t)) {
        uint64_t w;
        memcpy(&w, ls + i, sizeof w);
        h = (h ^ w) * 0x100000001b3ull;
    }
    return h;
}
static inline int spu_pm_home_pass(const spu_context* ctx) {
    return ctx->policy_mode && ctx->pm_home_hash != 0;
}
static inline int spu_pm_home_ok(const spu_context* ctx, uint32_t pc) {
    return spu_pm_home_pass(ctx) && pc >= ctx->img_ls_base &&
           pc < ctx->img_ls_base + SPU_PM_HOME_PASS_SPAN &&
           spu_pm_home_hash(ctx->ls + ctx->img_ls_base) == ctx->pm_home_hash;
}
/* Policy test. The drain loop makes this test one time per iteration and
 * hands the result to spu_native_owned_run_ok. */
static inline int spu_native_owned_policy(const spu_context* ctx) {
    return ctx && ctx->policy_mode && spu_owned_jobs();
}
/* Admission of lifted code at `pc` in a policy context, without the policy
 * test. Each line of the stop list makes the interpreter run the code
 * instead of the lifted function:
 *   image, local store, address range, alignment: no valid lifted code;
 *   irq_frame, irq_saved, a pending interrupt: interrupt paths stay exact,
 *     except the kernel-home pass of the context that holds its hash;
 *   SPU_LS_WATCH, SPU_LS_LOWREAD, SPU_SMC_WATCH: the local store probes and
 *     the watchpoints, with the invalidation of overwritten owners;
 *   an observation option: tracing keeps the interpreter granularity.
 * The job dump probe sees each address that this test examines.
 *
 * The state of the context is read on each call. The switches of the last two
 * items come from the admission word (spu_context.h), which a job takes when
 * it starts. Until the word holds them (without SPU_ADM_GATE), the test is
 * the stop list of spu_native_owned_stop_reason, which reads each switch on
 * the call: the two paths give the same result. */
static inline int spu_native_owned_stop_reason(const spu_context* ctx, uint32_t pc);
/* Takes the admission word from the switches that the runtime has read. The
 * word holds nothing that was not read, and an unread switch keeps the call
 * that reads it. The local store probes are read at their first accessor
 * call, the owner image and the observation option at the first admission.
 * Until then the word has no SPU_ADM_GATE: the test is the stop list of
 * spu_native_owned_stop_reason, which reads each switch on the call, and the
 * next call takes the word again. Each bit is the result of one per-call test:
 *  - SPU_ADM_NO_LOCKSTEP: SPU_LOCKSTEP is off;
 *  - SPU_ADM_NO_STACK_RESET: no stack-reset entry is registered;
 *  - SPU_ADM_NO_LS0_END: SPU_NO_LS0_END is set;
 *  - SPU_ADM_LAUNCH_QUIET_POLICY, SPU_ADM_LAUNCH_QUIET_JOB: the parts of
 *    spu_task_launch_check that can act for a policy context or a job context;
 *  - SPU_ADM_LAUNCH_JOB_STEPS: a job context has only the step count and the
 *    LS-0 job end (no trace option, no stack-reset entry);
 *  - SPU_ADM_LAUNCH_QUIET_IMAGE: SPU_LAUNCH_QUIET_IMAGES names one image or
 *    more, and no trace option and no stack-reset entry can act;
 *  - SPU_ADM_PROBE: the job dump is on (the probe keeps its per-call test);
 *  - SPU_ADM_STOP: the three probes, the watch list or an observation option;
 *  - SPU_ADM_IMAGE, SPU_ADM_SVC: the owner image limit, the native services.
 * The code that reads a switch later (spu_launch_flags_init, ls_arm_now) and
 * a registration call spu_admission_retake(), so that the next call takes
 * the word again. */
static inline __attribute__((noinline, cold)) unsigned spu_admission_read(void)
{
    unsigned admission = 0;
    const int lockstep = g_yz_lockstep_on;
    if (lockstep == 0) admission |= SPU_ADM_NO_LOCKSTEP;
    const int stack = g_spu_stack_reset_n;
    if (!stack) admission |= SPU_ADM_NO_STACK_RESET;
    const int launch = spu_owned_word_load(&g_spu_launch_options);
    if (launch) {
        const int trace = launch & (SPU_LAUNCH_EXITTRACE | SPU_LAUNCH_STEPTRACE);
        if (launch & SPU_LAUNCH_NO_LS0_END) admission |= SPU_ADM_NO_LS0_END;
        if (!(trace | (launch & SPU_LAUNCH_JOBDRAIN))) admission |= SPU_ADM_LAUNCH_QUIET_POLICY;
        if (!(trace | stack) && (launch & SPU_LAUNCH_NO_LS0_END)) admission |= SPU_ADM_LAUNCH_QUIET_JOB;
        if (!(trace | stack)) admission |= SPU_ADM_LAUNCH_JOB_STEPS;
        if (!(trace | stack) && (launch & SPU_LAUNCH_QUIET_IMAGES)) admission |= SPU_ADM_LAUNCH_QUIET_IMAGE;
    }
    if (g_spu_job_dump && g_spu_ls_watch_n >= 0 && g_spu_ls_probe >= 0 && g_spu_smc_watch >= 0 &&
        spu_owned_word_load(&g_spu_native_owned_observed) && spu_owned_word_load(&g_spu_native_owned_image)) {
        admission |= SPU_ADM_GATE;
        if (g_spu_job_dump > 0) admission |= SPU_ADM_PROBE;
        if (g_spu_ls_watch_n > 0 || g_spu_ls_probe > 0 || g_spu_smc_watch > 0 ||
            spu_owned_observed()) admission |= SPU_ADM_STOP;
        if (spu_owned_image()) admission |= SPU_ADM_IMAGE;
        if (g_spu_pm_svc_on) admission |= SPU_ADM_SVC;
    }
    spu_owned_word_store(&g_spu_admission, (int)admission);
    return admission | (admission & SPU_ADM_GATE ? 0 : SPU_ADM_UNRESOLVED);
}
/* The admission word. A job takes it when it starts (spu_run_with_halt). */
static inline unsigned spu_admission(void) {
    int admission = spu_owned_word_load(&g_spu_admission);
    return __builtin_expect(admission & SPU_ADM_GATE, 1) ? (unsigned)admission : spu_admission_read();
}
/* A registration after the word was taken: the next call takes the word again. */
static inline void spu_admission_retake(void) { spu_owned_word_store(&g_spu_admission, 0); }
static inline int spu_native_owned_run_ok(const spu_context* ctx, uint32_t pc) {
    const unsigned admission = spu_admission();
    if (__builtin_expect(admission & (SPU_ADM_UNRESOLVED | SPU_ADM_PROBE), 0)) {
        if (g_spu_job_dump >= 0) spu_job_dump_probe(ctx, pc);
        if (admission & SPU_ADM_UNRESOLVED) return !spu_native_owned_stop_reason(ctx, pc);
    }
    if (ctx->image_id < 0 || !ctx->ls ||
        pc >= SPU_LS_SIZE || (pc & 3) ||
        ((ctx->irq_frame || ctx->irq_saved) && !spu_pm_home_pass(ctx)) ||
        (ctx->int_enable && (ctx->event_status & ctx->event_mask)) ||
        (admission & SPU_ADM_STOP)) return 0;
    const int image = (admission & SPU_ADM_IMAGE) ? spu_owned_image() : 0;
    for (unsigned i=0;i<sizeof(ctx->resident_code)/sizeof(ctx->resident_code[0]);++i) {
        if (!ctx->resident_code[i].image_id) continue;
        uint32_t base=ctx->resident_code[i].lsa, size=ctx->resident_code[i].size;
        if (pc < base || pc-base >= size) continue;
        /* First-containing-owner precedence matches the production resolver. */
        return ctx->resident_code[i].image_id > 0 &&
               (!image || image == ctx->resident_code[i].image_id) &&
               base < SPU_LS_SIZE &&
               size <= SPU_LS_SIZE-base;
    }
    if (image) return 0;
    /* spu_pm_svc_can_run returns 0 without a scope of this context: the scope
     * is read here without the call. */
    return ((admission & SPU_ADM_SVC) && g_spu_svc_scope.ctx == ctx && spu_pm_svc_can_run(ctx,pc)) ||
           spu_pm_policy_pass_ok(ctx,pc) || spu_pm_home_ok(ctx,pc);
}
/* 1 when a call of spu_native_owned_run_ok has an effect that the resolver of a
 * hop does not make again. The drain loop asks this for a hop that names the
 * resolver: the resolver runs the admission of a policy context again
 * (spu_native_owned_miss), so the result of the call decides nothing on that
 * hop. The effects are: the probe of the job dump, the stop list before the
 * admission word holds the switches, and the call of the policy service in a
 * service scope of this context. */
static inline int spu_owned_gate_effects(const spu_context* ctx) {
    const unsigned admission = spu_admission();
    return (admission & (SPU_ADM_UNRESOLVED | SPU_ADM_PROBE)) != 0 ||
           ((admission & SPU_ADM_SVC) && g_spu_svc_scope.ctx == ctx);
}
static inline int spu_native_owned_can_run(const spu_context* ctx, uint32_t pc) {
    return spu_native_owned_policy(ctx) && spu_native_owned_run_ok(ctx, pc);
}
/* The stop list of spu_native_owned_run_ok, as one number. 0: the lifted code
 * may run. The two functions hold the same test in the same order. */
enum {
    SPU_STOP_NO_IMAGE = 1, SPU_STOP_NO_LS, SPU_STOP_PC_RANGE, SPU_STOP_PC_ALIGN,
    SPU_STOP_IRQ_FRAME, SPU_STOP_IRQ_SAVED, SPU_STOP_INT_PENDING,
    SPU_STOP_LS_WATCH, SPU_STOP_LS_LOWREAD, SPU_STOP_SMC_WATCH, SPU_STOP_OBSERVED,
    SPU_STOP_NO_OWNER, SPU_STOP_OWNER_IMAGE, SPU_STOP_OWNER_RANGE,
    SPU_STOP_SVC_REFUSED, SPU_STOP_COUNT
};
static inline int spu_native_owned_stop_reason(const spu_context* ctx, uint32_t pc) {
    if (ctx->image_id < 0) return SPU_STOP_NO_IMAGE;
    if (!ctx->ls) return SPU_STOP_NO_LS;
    if (pc >= SPU_LS_SIZE) return SPU_STOP_PC_RANGE;
    if (pc & 3) return SPU_STOP_PC_ALIGN;
    if (ctx->irq_frame && !spu_pm_home_pass(ctx)) return SPU_STOP_IRQ_FRAME;
    if (ctx->irq_saved && !spu_pm_home_pass(ctx)) return SPU_STOP_IRQ_SAVED;
    if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) return SPU_STOP_INT_PENDING;
    if (g_spu_ls_watch_n > 0) return SPU_STOP_LS_WATCH;
    if (g_spu_ls_probe > 0) return SPU_STOP_LS_LOWREAD;
    if (g_spu_smc_watch > 0) return SPU_STOP_SMC_WATCH;
    if (spu_owned_observed()) return SPU_STOP_OBSERVED;
    const int image = spu_owned_image();
    for (unsigned i=0;i<sizeof(ctx->resident_code)/sizeof(ctx->resident_code[0]);++i) {
        if (!ctx->resident_code[i].image_id) continue;
        uint32_t base=ctx->resident_code[i].lsa, size=ctx->resident_code[i].size;
        if (pc < base || pc-base >= size) continue;
        const unsigned owner = ctx->resident_code[i].image_id;
        if (owner <= 0) return SPU_STOP_NO_OWNER;
        if (image && image != owner) return SPU_STOP_OWNER_IMAGE;
        if (base >= SPU_LS_SIZE || size > SPU_LS_SIZE-base) return SPU_STOP_OWNER_RANGE;
        return 0;
    }
    if (image) return SPU_STOP_OWNER_IMAGE;
    return g_spu_pm_svc_on && spu_pm_svc_can_run(ctx,pc) || spu_pm_policy_pass_ok(ctx,pc) ||
           spu_pm_home_ok(ctx,pc) ? 0 : SPU_STOP_NO_OWNER;
}

/* SPU_NATIVE_OWNED_MISS_LOG=1: count the dispatches that send owned code to
 * the interpreter, by image id and by cause. Default off: one predicted
 * branch on the miss path and nothing on the lifted path. While the switch
 * is on, each lane writes one line per second in which it had a miss:
 *   [spu-miss] lane=<n> img=<id> gate stop <stop reason>=<n> ...
 *            no lifted entry <pc>=<n> | img=<id> ...
 * The numbers are the misses of the last second. The test vector of the
 * counter is spu_miss_count_test.c. */
#include "spu_interp.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include "../platform/win32_compat.h"
#else
#include <time.h>   /* clock_gettime of spu_miss_ms */
#endif
#define SPU_MISS_NO_ENTRY SPU_STOP_COUNT   /* target without a lifted entry */
#define SPU_MISS_CAUSES (SPU_STOP_COUNT + 1)
#define SPU_MISS_IMAGES 8
#define SPU_MISS_PCS 16
#define SPU_MISS_PERIOD_MS 1000
typedef struct {
    int image;
    unsigned long long cause[SPU_MISS_CAUSES];   /* indexed by stop reason */
    struct { uint32_t pc; unsigned long long n; } entry[SPU_MISS_PCS];
    int nentry;
} spu_miss_image;
typedef struct {
    spu_miss_image image[SPU_MISS_IMAGES];
    int nimage;
    unsigned long long last_ms;   /* time of the last line; the first miss prints at once */
    int started;
} spu_miss_state;
SPU_GATE SPU_THREAD_LOCAL spu_miss_state g_spu_miss;
SPU_GATE SPU_THREAD_LOCAL int g_spu_miss_log = -1;  /* SPU_NATIVE_OWNED_MISS_LOG, then 0/1 */
SPU_GATE long g_spu_miss_lanes;

static __attribute__((noinline, cold)) int spu_miss_log_init(void)
{
    const char* e = getenv("SPU_NATIVE_OWNED_MISS_LOG");
    g_spu_miss_log = (e && *e && strcmp(e, "0")) ? 1 : 0;
    return g_spu_miss_log;
}
static inline int spu_miss_log_on(void) {
    return __builtin_expect(g_spu_miss_log >= 0, 1) ? g_spu_miss_log : spu_miss_log_init();
}

/* The lane index: 0, 1, 2 ... in the order in which the lanes count a miss. */
static __attribute__((noinline, cold)) int spu_miss_lane(void)
{
#ifdef _WIN32
    return InterlockedIncrement(&g_spu_miss_lanes) - 1;
#else
    return __atomic_add_fetch(&g_spu_miss_lanes, 1, __ATOMIC_RELAXED) - 1;
#endif
}
static inline unsigned long long spu_miss_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull;
#endif
}
static const char* const spu_miss_stop_names[SPU_STOP_COUNT] = {
    "", "no image", "no ls", "pc range", "pc unaligned", "irq frame", "irq saved",
    "interrupt pending", "ls watch", "ls lowread", "smc watch", "observed",
    "no code owner", "owner image differs", "owner range", "policy svc refused"
};
/* The counters start at zero. The image ids and the pc table stay. */
static inline void spu_miss_image_reset(spu_miss_image* im)
{
    memset(im->cause, 0, sizeof im->cause);
    for (int e = 0; e < im->nentry; ++e) im->entry[e].n = 0;
}
static inline int spu_miss_slot(spu_miss_state* s, int image)
{
    for (int i = 0; i < s->nimage; ++i) if (s->image[i].image == image) return i;
    if (s->nimage >= SPU_MISS_IMAGES) return SPU_MISS_IMAGES - 1;  /* the last slot overflows */
    s->image[s->nimage].image = image;
    return s->nimage++;
}

/* One miss: cause is a stop reason of the gate, or SPU_MISS_NO_ENTRY for a
 * target that has no lifted entry. now_ms is a monotonic time in ms. When
 * SPU_MISS_PERIOD_MS passed since the last line, the line is written and the
 * counters start at zero. The line goes to line (SPU_MISS_LINE bytes).
 * Returns 1 when a line was written. */
#define SPU_MISS_LINE 12288
static __attribute__((noinline)) int spu_miss_count(spu_miss_state* s, int lane, int image,
                                                    int cause, uint32_t pc, unsigned long long now_ms,
                                                    char* line)
{
    spu_miss_image* im = &s->image[spu_miss_slot(s, image)];
    if (cause == SPU_MISS_NO_ENTRY) {
        int e;
        for (e = 0; e < im->nentry && im->entry[e].pc != pc; ++e) {}
        if (e == im->nentry && e < SPU_MISS_PCS) { im->entry[e].pc = pc; im->nentry = e + 1; }
        if (e >= SPU_MISS_PCS) { e = SPU_MISS_PCS - 1; im->entry[e].pc = 0xFFFFFFFFu; }
        ++im->entry[e].n;
    } else {
        ++im->cause[cause < SPU_STOP_COUNT ? cause : 0];
    }
    if (!s->started) { s->started = 1; s->last_ms = now_ms - SPU_MISS_PERIOD_MS; }
    if (now_ms - s->last_ms < SPU_MISS_PERIOD_MS) return 0;
    s->last_ms = now_ms;
    int n = 0, printed = 0;
    n += snprintf(line + n, (size_t)SPU_MISS_LINE - n, "[spu-miss] lane=%d", lane);
    for (int i = 0; i < s->nimage; ++i) {
        const spu_miss_image* m = &s->image[i];
        unsigned long long sum = 0;
        for (int c = 0; c < SPU_MISS_CAUSES; ++c) sum += m->cause[c];
        for (int e = 0; e < m->nentry; ++e) sum += m->entry[e].n;
        if (!sum) continue;   /* an image without a miss in this second prints nothing */
        const int first = !printed; printed = 1;
        n += snprintf(line + n, (size_t)SPU_MISS_LINE - n, "%s img=%d", first ? "" : " |", m->image);
        for (int c = 1; c < SPU_STOP_COUNT; ++c)
            if (m->cause[c])
                n += snprintf(line + n, (size_t)SPU_MISS_LINE - n, " gate stop %s=%llu",
                              spu_miss_stop_names[c], m->cause[c]);
        for (int e = 0; e < m->nentry; ++e)
            if (m->entry[e].n)
                n += snprintf(line + n, (size_t)SPU_MISS_LINE - n, " no lifted entry 0x%05X=%llu",
                              m->entry[e].pc, m->entry[e].n);
    }
    if (n > 0 && (size_t)n >= SPU_MISS_LINE) n = sizeof line - 1;
    line[n] = 0;
    for (int i = 0; i < SPU_MISS_IMAGES; ++i) spu_miss_image_reset(&s->image[i]);
    return 1;
}

static inline void spu_miss_reset(void) { g_spu_miss = (spu_miss_state){0}; }

/* 0: the lifted code of an owned context may run. Else the dispatch goes to
 * the interpreter, and the value says why. */
static inline int spu_native_owned_miss(const spu_context* ctx)
{
    if (!spu_native_owned_can_run(ctx,ctx->pc)) return spu_native_owned_stop_reason(ctx,ctx->pc);
    return spu_lifted_lookup(ctx,ctx->pc) ? 0 : SPU_MISS_NO_ENTRY;
}
/* The call of the dispatch site, on the miss path only. */
static inline void spu_miss_hit(spu_context* ctx, int cause)
{
    if (__builtin_expect(spu_miss_log_on(), 0))
    {
        char line[SPU_MISS_LINE];
        if (spu_miss_count(&g_spu_miss, spu_miss_lane(), ctx->image_id, cause, ctx->pc, spu_miss_ms(), line))
            fprintf(stderr, "%s\n", line);
    }
}
#ifdef __cplusplus
}
#endif
#endif
