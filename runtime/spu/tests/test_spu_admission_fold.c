/* test_spu_admission_fold.c -- test vector of the SPU admission word.
 *
 * tools/test_spu_admission_fold.py compiles this file with the production
 * headers, with the production option readers and spu_task_launch_check of
 * spu_drain.c (launch_block.inc) and with the production ls_arm_now of
 * spu_lockstep.c (lockstep_arm.inc). Counters replace the out-of-line callees.
 * For on, off and mixed switches the file holds:
 *  - spu_native_owned_run_ok gives the result of the retained per-call test
 *    (!spu_native_owned_stop_reason) on each state of the context, and reads
 *    no switch on a call;
 *  - a hop hook (spu_hop_lockstep, spu_hop_launch) has the effect of the call
 *    that it replaces, and makes no call when the admission word permits;
 *  - the word holds no switch that the runtime did not read.
 *  - a job image of SPU_LAUNCH_QUIET_IMAGES skips the LS-0 job end of the
 *    launch check while no trace option is on and no entry is registered;
 * Mode "env": the launch options and the lockstep switch read the environment
 * one time and publish their word.
 * Mode "env-fast": SPU_FAST_DISPATCH=1. The fast path of spu_task_launch_check
 * reads its switch one time and no launch option.
 * Mode "env-quiet": SPU_LAUNCH_QUIET_IMAGES=7 and no other option. The list is
 * read one time. The named job image skips the LS-0 job end, and the other
 * images keep it. A value that is not an image ID 0 to 255 stops the process.
 * Mode "fold": the checks above. SPU_FAST_DISPATCH=1 in the environment puts
 * the same checks on the fast path.
 * Exit 0 with PASS. A difference prints FAIL and exits 1. */
/* The job dump probe is the prototype (not the inline no-op): the fixture
 * defines it below and counts its calls. Every environment read of the code
 * below (the headers, the launch block, ls_arm_now) goes through a counter. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned getenv_calls;
static char* counted_getenv(const char* name) { ++getenv_calls; return getenv(name); }
#define getenv counted_getenv
#define SPU_JOB_DUMP_IMPL 1
#include "spu_native_owned.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

/* The switches, with the count of their reads. The test sets the values. The
 * option words of spu_context.h and spu_native_owned.h and the job dump word
 * of spu_job_dump.h are merged definitions: the test writes them (reset) and
 * does not define them again. */
int g_spu_ls_watch_n = -1;   /* -1: not read */
int g_spu_pm_svc_on;
uint32_t g_pm_flow_buf[8192];
volatile unsigned g_pm_flow_n;

static unsigned probe_calls, tick_calls, tick_work, stack_calls, halt_calls;
static unsigned svc_calls, launch_calls;
static unsigned reader_calls[3];
static int reader_value[3] = {1, 0, 0};   /* SPU_NATIVE_OWNED_JOBS, _OBSERVED, _IMAGE */

void spu_job_dump_probe(const spu_context* ctx, uint32_t pc) { (void)ctx; (void)pc; ++probe_calls; }
/* The three option readers of spu_channels.c, with the count of their calls. */
#define READER(name, word) \
    int spu_native_owned_##name(void) { \
        ++reader_calls[k_##name]; \
        const int stored = spu_owned_word_load(&word); \
        if (stored) return stored - 1; \
        spu_owned_word_store(&word, reader_value[k_##name] + 1); \
        return reader_value[k_##name]; \
    }
enum { k_enabled, k_observed, k_image };
READER(enabled, g_spu_native_owned_mode)
READER(observed, g_spu_native_owned_observed)
READER(image, g_spu_native_owned_image)

/* The policy service: the scope context and one code range. */
int spu_pm_svc_can_run(const spu_context* ctx, uint32_t pc) {
    ++svc_calls;
    return g_spu_svc_scope.ctx == ctx && pc >= 0x300 && pc < 0x310;
}
void spu_pm_svc_drain_done(spu_context* ctx, uint32_t return_pc) { (void)ctx; (void)return_pc; }
/* The lockstep tick: the count of its calls and of the work that the switch permits. */
void yz_lockstep_tick(spu_context* ctx) { (void)ctx; ++tick_calls; if (g_yz_lockstep_on > 0) ++tick_work; }
void spu_check_stack_reset(spu_context* ctx, void (*fn)(spu_context*)) { (void)ctx; (void)fn; ++stack_calls; }
void spu_halt(spu_context* ctx) { (void)ctx; ++halt_calls; }

/* The production option readers and spu_task_launch_check, under inner names. */
#define spu_task_launch_check real_spu_task_launch_check
#include "launch_block.inc"
#define YZ_LOCKSTEP_DEFAULT_QUANTUM 65536ull
static unsigned long long s_quantum;   /* the production value comes from SPU_LOCKSTEP_QUANTUM */
#include "lockstep_arm.inc"            /* ls_arm_now of spu_lockstep.c */
#undef getenv
#undef spu_task_launch_check
void spu_task_launch_check(spu_context* ctx, void* fn) { ++launch_calls; real_spu_task_launch_check(ctx, fn); }

/* The switch set under test. `probes`: 0 none, 1 watch list, 2 low read, 3 smc watch.
 * `quiet_images`: the text of SPU_LAUNCH_QUIET_IMAGES (0 or "": no list). */
typedef struct {
    int lockstep, exittrace, no_ls0_end, steptrace, jobdrain, stack;
    int probes, observed, image, svc, dump;
    const char* quiet_images;
} switches;
static switches S;

/* The model of the list: 1 when the text names the image id. */
static int model_listed(int id) {
    const char* e = S.quiet_images;
    while (e && *e) {
        while (*e == ',' || *e == ' ') e++;
        if (!*e) break;
        char* end;
        const long value = strtol(e, &end, 0);
        if (end == e) break;
        if ((int)value == id) return 1;
        e = end;
    }
    return 0;
}
/* The word that the switch set permits: the model of the reader. Each part
 * holds only a switch that was read. An unread switch keeps no bit. The
 * flags are set by the read functions below. */
static int lockstep_read, launch_read;
static unsigned gate_reads;   /* bit 0: dump, bit 1: probes, bit 2: owned options */
static unsigned model_word(void) {
    unsigned w = 0;
    const int trace = S.exittrace || S.steptrace;
    if (lockstep_read && !S.lockstep) w |= SPU_ADM_NO_LOCKSTEP;
    if (!S.stack) w |= SPU_ADM_NO_STACK_RESET;
    if (launch_read) {
        if (S.no_ls0_end) w |= SPU_ADM_NO_LS0_END;
        if (!(trace || S.jobdrain)) w |= SPU_ADM_LAUNCH_QUIET_POLICY;
        if (!(trace || S.stack) && S.no_ls0_end) w |= SPU_ADM_LAUNCH_QUIET_JOB;
        if (!(trace || S.stack) && S.quiet_images && *S.quiet_images) w |= SPU_ADM_LAUNCH_QUIET_IMAGE;
    }
    if (gate_reads == 7) {
        w |= SPU_ADM_GATE;
        if (S.dump) w |= SPU_ADM_PROBE;
        if (S.probes || S.observed) w |= SPU_ADM_STOP;
        if (S.image) w |= SPU_ADM_IMAGE;
        if (S.svc) w |= SPU_ADM_SVC;
    }
    return w;
}
/* The word that the reader returns: the model, plus SPU_ADM_UNRESOLVED while
 * SPU_ADM_GATE is not read. */
#define MODEL() (model_word() | (gate_reads == 7 ? 0u : SPU_ADM_UNRESOLVED))

/* The state of a fresh process. */
static void reset(void) {
    g_yz_lockstep_on = -1;
    g_spu_launch_options = 0;
    g_spu_ls_watch_n = -1; g_spu_ls_probe = -1; g_spu_smc_watch = -1;
    g_spu_job_dump = 0;                        /* the job dump reads its switch at its first probe */
    g_spu_pm_svc_on = S.svc;                 /* a registration before the job */
    g_spu_stack_reset_n = S.stack;           /* a registration before the job */
    for (unsigned i = 0; i < SPU_LAUNCH_QUIET_MAX / 64; ++i) spu_launch_quiet_store(&g_spu_launch_quiet[i], 0);
    spu_owned_word_store(&g_spu_native_owned_observed, 0);
    spu_owned_word_store(&g_spu_native_owned_image, 0);
    reader_value[k_observed] = S.observed; reader_value[k_image] = S.image;
    reader_calls[k_observed] = reader_calls[k_image] = 0;
    lockstep_read = launch_read = 0; gate_reads = 0;
    spu_admission_retake();
}
/* The reads of the runtime, one per switch group. spu_launch_flags_init and
 * ls_arm_now publish their word and call spu_admission_retake(). This fixture
 * writes the words, then makes the same call. The list goes through the
 * production reader. The option values of the launch block (s_et, s_t, s_from,
 * s_on) follow the switch set, as in spu_launch_flags_init. */
static void read_launch(void) {
    /* The reader of the list runs before the options are published, as in
     * spu_launch_flags_init. */
    const int any = spu_launch_quiet_read(S.quiet_images);
    g_spu_launch_options = SPU_LAUNCH_INIT | (S.exittrace ? SPU_LAUNCH_EXITTRACE : 0) |
                           (S.no_ls0_end ? SPU_LAUNCH_NO_LS0_END : 0) |
                           (S.steptrace ? SPU_LAUNCH_STEPTRACE : 0) |
                           (S.jobdrain ? SPU_LAUNCH_JOBDRAIN : 0) |
                           (any ? SPU_LAUNCH_QUIET_IMAGES : 0);
    s_et = S.exittrace ? 7 : -1;
    s_t = S.steptrace ? 7 : -1;
    s_from = -1;
    s_on = S.jobdrain ? 1 : 0;
    launch_read = 1;
    spu_admission_retake();
}
static void read_lockstep(void) { g_yz_lockstep_on = S.lockstep; lockstep_read = 1; spu_admission_retake(); }
static void read_dump(void) { g_spu_job_dump = S.dump ? 1 : -1; gate_reads |= 1; }   /* the first probe */
static void read_probes(void) {              /* the first local store accessor */
    g_spu_ls_watch_n = S.probes == 1; g_spu_ls_probe = S.probes == 2; g_spu_smc_watch = S.probes == 3;
    gate_reads |= 2;
}
static void read_owned(void) {               /* the first stop list */
    (void)spu_owned_observed(); (void)spu_owned_image();
    gate_reads |= 4;
}
static void read_all(void) { read_launch(); read_lockstep(); read_dump(); read_probes(); read_owned(); }

static spu_context* make_context(void) {
    spu_context* c = (spu_context*)calloc(1, sizeof *c);
    CHECK(c && SPU_LS_SIZE == 0x40000u);
    c->ls = (uint8_t*)calloc(1, SPU_LS_SIZE);
    CHECK(c->ls);
    return c;
}

/* 1. The gate. spu_native_owned_run_ok against the retained stop list, on
 * each owner, scope, interrupt state, local store, image and address. */
static void check_gate(void) {
    static const uint32_t pcs[] = {0, 0x2FC, 0x300, 0x304, 0x400, 0x402, 0x7FC, 0x800, 0x3FFFC,
                                   SPU_LS_SIZE, 0xFFFFFFFCu};
    static const int images[] = {-1, 0, 7};
    static const struct { int id; uint32_t lsa, size; } owners[] = {
        {0, 0, 0}, {7, 0x400, 0x400}, {0, 0x400, 0x400}, {9, 0x400, 0x400}, {7, 0x3FF00, 0x200}, {7, 0x300, 0x10}};
    spu_context* c = make_context(); spu_context* other = make_context();
    uint8_t* ls = c->ls;
    const unsigned readers = reader_calls[k_observed] + reader_calls[k_image];
    (void)spu_admission();                          /* take the word, so that the stage is set */
    const int folded = (g_spu_admission & SPU_ADM_GATE) != 0;
    for (unsigned o = 0; o < 6; ++o) {
        c->resident_code[0].image_id = owners[o].id;
        c->resident_code[0].lsa = owners[o].lsa; c->resident_code[0].size = owners[o].size;
        for (unsigned scope = 0; scope < 3; ++scope) {
            g_spu_svc_scope.ctx = scope == 1 ? c : scope == 2 ? other : 0;
            for (unsigned irq = 0; irq < 16; ++irq) {
                c->irq_frame = (irq & 1) ? (void*)ls : 0; c->irq_saved = (irq >> 1) & 1;
                c->int_enable = (irq >> 2) & 1; c->event_status = 0x10; c->event_mask = (irq & 8) ? 0 : 0x10;
                for (unsigned has_ls = 0; has_ls < 2; ++has_ls) {
                    c->ls = has_ls ? ls : 0;
                    for (unsigned i = 0; i < 3; ++i) {
                        c->image_id = images[i];
                        for (unsigned p = 0; p < sizeof pcs / sizeof pcs[0]; ++p) {
                            const unsigned probes = probe_calls, services = svc_calls;
                            const int want = !spu_native_owned_stop_reason(c, pcs[p]);
                            const unsigned ref_services = svc_calls - services;
                            const int got = spu_native_owned_run_ok(c, pcs[p]);
                            /* the decision of the retained per-call test */
                            CHECK(got == want);
                            /* the probe keeps its own test on each call */
                            CHECK(probe_calls - probes == (g_spu_job_dump >= 0 ? 1u : 0u));
                            /* the service test runs for a scope of this context only */
                            CHECK(svc_calls - services - ref_services == (ref_services && (!folded || g_spu_svc_scope.ctx == c) ? 1u : 0u));
                        }
                    }
                }
            }
        }
    }
    /* With the word taken, a call reads no option. */
    if (folded) CHECK(reader_calls[k_observed] + reader_calls[k_image] == readers);
    g_spu_svc_scope.ctx = 0;
    free(ls); free(other->ls); free(other); free(c);
}

/* 2. The lockstep hop. Its effect is the work of the tick (the switch), and
 * it makes the call only when the word does not hold SPU_ADM_NO_LOCKSTEP. */
static void check_hop_lockstep(void) {
    spu_context* c = make_context();
    const unsigned calls = tick_calls, work = tick_work;
    spu_hop_lockstep(c);                             /* the folded hop */
    CHECK(tick_calls - calls == ((g_spu_admission & SPU_ADM_NO_LOCKSTEP) ? 0u : 1u));
    if (g_yz_lockstep_on >= 0) CHECK(tick_work - work == (S.lockstep ? 1u : 0u));
    free(c->ls); free(c);
}

/* The stack-reset calls that spu_task_launch_check makes for a context. None
 * while the word holds SPU_ADM_NO_STACK_RESET (no entry is registered). Else
 * the slow path makes one on each call, and the fast path
 * (SPU_FAST_DISPATCH=1) only inside a lifted call of a job. */
static unsigned expect_stack_calls(int policy, uint32_t pc, int host_depth, int flow) {
    if (g_spu_admission & SPU_ADM_NO_STACK_RESET) return 0;
    if (s_fast_dispatch == 1 && (pc & SPU_LS_MASK) && !flow) return (!policy && host_depth) ? 1u : 0u;
    return 1u;
}

/* 3. The launch hop against the production spu_task_launch_check, on two
 * equal contexts at host depth 0 and 3. `quiet` is the bit that permits the
 * hook to skip the call. */
static void check_hop_launch(void) {
    static const uint32_t pcs[] = {0, 0x1234};
    static const int images[] = {0, 2, 7, 9};
    spu_context* a = make_context(), *b = make_context();
    uint8_t* ls_a = a->ls, *ls_b = b->ls;
    for (unsigned policy = 0; policy < 2; ++policy)
        for (unsigned p = 0; p < 2; ++p)
            for (unsigned i = 0; i < 4; ++i)
                for (unsigned steps = 0; steps < 2; ++steps)
                    for (unsigned flow = 0; flow < 2; ++flow)
                        for (unsigned depth = 0; depth < 2; ++depth) {
                            memset(a, 0, sizeof *a); memset(b, 0, sizeof *b);
                            a->ls = ls_a; b->ls = ls_b;
                            a->policy_mode = b->policy_mode = (int)policy;
                            a->pc = b->pc = pcs[p];
                            a->image_id = b->image_id = images[i];
                            a->steps = b->steps = steps ? 5u : 0u;
                            a->host_depth = b->host_depth = depth ? 3u : 0u;
                            t_recent_n = 0; g_pm_flow_n = 0;
                            unsigned halts = halt_calls, calls = launch_calls, stacks = stack_calls;
                            g_pm_flow_ctx = flow ? a : 0;
                            spu_task_launch_check(a, 0);         /* the retained call */
                            const unsigned ref_stack = stack_calls - stacks;
                            const uint32_t ref_steps = a->steps, ref_ring = t_recent_n, ref_flow = g_pm_flow_n;
                            const unsigned ref_halts = halt_calls - halts;
                            const uint32_t ref_pc = t_recent_n ? t_recent[(t_recent_n - 1) & 31] : 0;
                            const uint32_t ref_flow_pc = g_pm_flow_n ? g_pm_flow_buf[g_pm_flow_n - 1] : 0;
                            /* the call keeps its test of the context state on each call */
                            CHECK(ref_stack == expect_stack_calls(policy, pcs[p], depth, flow));
                            CHECK(launch_calls - calls == 1);

                            /* the word permits the skip for the context kind, or for a job
                             * image that SPU_LAUNCH_QUIET_IMAGES names (the model of the list) */
                            const unsigned quiet = g_spu_admission &
                                (policy ? SPU_ADM_LAUNCH_QUIET_POLICY
                                        : (SPU_ADM_LAUNCH_QUIET_JOB |
                                           (model_listed(images[i]) ? SPU_ADM_LAUNCH_QUIET_IMAGE : 0)));
                            const int skip = quiet && !flow;      /* the word permits the hop to skip the call */
                            t_recent_n = 0; g_pm_flow_n = 0;
                            halts = halt_calls; calls = launch_calls; stacks = stack_calls;
                            g_pm_flow_ctx = flow ? b : 0;
                            spu_hop_launch(b, 0);                /* the folded hop */
                            /* the call is made only when the word does not permit the skip */
                            CHECK(launch_calls - calls == (skip ? 0u : 1u));
                            CHECK(stack_calls - stacks == (skip ? 0u : ref_stack));
                            if (!skip) {
                                /* the effect of the call: the step count, the exit trace ring, the
                                 * flow record and the LS-0 job end */
                                CHECK(b->steps == ref_steps && t_recent_n == ref_ring && g_pm_flow_n == ref_flow);
                                CHECK(halt_calls - halts == ref_halts);
                                if (t_recent_n) CHECK(t_recent[(t_recent_n - 1) & 31] == ref_pc);
                                if (g_pm_flow_n) CHECK(g_pm_flow_buf[g_pm_flow_n - 1] == ref_flow_pc);
                            } else {
                                /* The effect of the call without the LS-0 job end: the step is
                                 * counted unless SPU_NO_LS0_END is set. Nothing else changes. */
                                CHECK(b->steps == (steps ? 5u : 0u) + ((g_spu_admission & SPU_ADM_NO_LS0_END) ? 0u : 1u));
                                CHECK(t_recent_n == 0 && g_pm_flow_n == 0 && halt_calls - halts == 0);
                                /* The slow path of the call has that effect. (The fast path of
                                 * SPU_FAST_DISPATCH=1 counts the step also with SPU_NO_LS0_END.) The
                                 * only difference is the LS-0 job end: the call ends a job image
                                 * at LS 0 after its first step, unless SPU_NO_LS0_END is set. */
                                if (s_fast_dispatch != 1 || !(pcs[p] & SPU_LS_MASK) || flow) {
                                    CHECK(ref_steps == b->steps && ref_ring == 0 && ref_flow == 0);
                                    CHECK(ref_halts == (!policy && pcs[p] == 0 && steps && images[i] > 0 &&
                                                        !(g_spu_admission & SPU_ADM_NO_LS0_END) ? 1u : 0u));
                                }
                            }
                        }
    g_pm_flow_ctx = 0;
    free(ls_a); free(ls_b); free(a); free(b);
}

/* 4. The stages of a process. Each switch group is read by its own first use.
 * `permutation` is the order of the three gate groups (dump, probes, owned
 * options). `gate_first` reads the gate groups before the hop groups. The
 * reader takes no switch that was not read. At each stage the decisions come
 * first, then the word against its model. */
static void check_hops(void) { check_hop_lockstep(); check_hop_launch(); }
static void read_hop_groups(void) {
    read_launch();
    CHECK(spu_admission() == MODEL() && g_spu_admission == model_word());
    check_hops();                   /* the lockstep switch is not read: the tick stays */
    read_lockstep();
    CHECK(spu_admission() == MODEL() && g_spu_admission == model_word());
    check_hops();
}
static void read_gate_groups(unsigned permutation) {
    static const unsigned orders[6][3] = {{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
    static void (*const reads[3])(void) = {read_dump, read_probes, read_owned};
    for (unsigned step = 0; step < 3; ++step) {
        reads[orders[permutation][step]]();
        if (gate_reads & 4) check_gate();
        if (step < 2) CHECK(spu_admission() == MODEL() && g_spu_admission == model_word());
        /* The reader reads no owned option: the first stop list reads them. */
        if (!(gate_reads & 4)) CHECK(reader_calls[k_observed] + reader_calls[k_image] == 0);
    }
    CHECK(spu_admission() == MODEL() && g_spu_admission == model_word());
}
static void walk(unsigned permutation, int gate_first) {
    /* A fresh process: nothing is read. The hooks call out, as before the fold. */
    reset();
    CHECK(g_spu_admission == 0);
    CHECK(spu_admission() == MODEL() && g_spu_admission == model_word());
    check_hop_lockstep();
    /* The launch options are not read: the launch function reads them at its
     * first call (mode "env" holds that the hop keeps that call). */
    if (!gate_first) read_hop_groups();
    read_gate_groups(permutation);
    if (gate_first) read_hop_groups();
    /* A registration after the take: the word is taken again. */
    g_spu_pm_svc_on = !S.svc; spu_admission_retake();
    CHECK(spu_admission() == (model_word() ^ SPU_ADM_SVC));
    check_gate();
    g_spu_pm_svc_on = S.svc; spu_admission_retake();
    CHECK(spu_admission() == model_word());
    {
        const switches saved = S;
        g_spu_stack_reset_n = !S.stack; spu_admission_retake(); S.stack = !S.stack;
        CHECK(spu_admission() == model_word());
        check_hop_launch();
        S = saved;
    }
    g_spu_stack_reset_n = S.stack; spu_admission_retake();
    CHECK(spu_admission() == model_word());
}

/* 5. Each combination of the gate switches: the four probe states, the owner
 * image, the observed option, the service and the dump. */
static void check_gate_switches(void) {
    for (unsigned bits = 0; bits < 64; ++bits) {
        const switches s = {0, 0, 0, 0, 0, 0, (int)(bits >> 4), (int)(bits & 1), (int)((bits >> 1) & 1),
                            (int)((bits >> 2) & 1), (int)((bits >> 3) & 1)};
        S = s; reset(); read_all();
        check_gate();
        CHECK(spu_admission() == model_word() && g_spu_admission == model_word());
    }
}

/* 6. Each combination of the hop switches: lockstep, exit trace, LS-0 end,
 * step trace, job drain, a stack-reset entry and a list (none, one image, two
 * images). */
static void check_hop_switches(void) {
    static const char* const lists[] = {0, "7", "2,9"};
    for (unsigned l = 0; l < 3; ++l)
        for (unsigned bits = 0; bits < 64; ++bits) {
            const switches s = {(int)(bits & 1), (int)((bits >> 1) & 1), (int)((bits >> 2) & 1),
                                (int)((bits >> 3) & 1), (int)((bits >> 4) & 1), (int)((bits >> 5) & 1), 0, 0, 0, 0, 0,
                                lists[l]};
            S = s;
            reset(); read_launch(); read_lockstep();
            (void)spu_admission();                 /* the hooks read the word: take it first */
            check_hop_lockstep(); check_hop_launch();
            CHECK(spu_admission() == MODEL() && g_spu_admission == model_word());
            read_dump(); read_probes(); read_owned();
            check_hop_lockstep(); check_hop_launch(); check_gate();
            CHECK(spu_admission() == model_word() && g_spu_admission == model_word());
        }
}

/* 7. The list: the production reader and the production lookup against the
 * model of the fixture, on each image id inside and around the range. The
 * flag SPU_LAUNCH_QUIET_IMAGES follows the list. The word holds
 * SPU_ADM_LAUNCH_QUIET_IMAGE only while no trace option is on and no
 * stack-reset entry is registered. */
static void check_quiet_list(const char* list, int stack, int trace) {
    const switches s = {0, trace, 0, 0, 0, stack, 0, 0, 0, 0, 0, list};
    S = s;
    reset(); read_launch();
    (void)spu_admission();
    const int any = list && *list;
    CHECK(((g_spu_launch_options & SPU_LAUNCH_QUIET_IMAGES) != 0) == any);
    CHECK(((g_spu_admission & SPU_ADM_LAUNCH_QUIET_IMAGE) != 0) == (any && !(stack || trace)));
    for (int id = -1; id < SPU_LAUNCH_QUIET_MAX + 2; ++id)
        CHECK(spu_launch_image_quiet(id) == (id >= 0 && id < SPU_LAUNCH_QUIET_MAX ? model_listed(id) : 0));
    check_hop_launch();
}
static void check_quiet_lists(void) {
    static const char* const lists[] = {"", "7", "2,7", " 0 , 9 ", "255,3,3", "128", "70,0", "0x41"};
    for (unsigned i = 0; i < sizeof lists / sizeof lists[0]; ++i)
        for (unsigned k = 0; k < 3; ++k) check_quiet_list(lists[i], k == 1, k == 2);
}

/* Mode "env": the runner sets SPU_EXITTRACE=7, SPU_NO_LS0_END=1,
 * SPU_STEPTRACE=3 and SPU_JOBDRAIN=1, and leaves SPU_FAST_DISPATCH and
 * SPU_LOCKSTEP unset. */
static int check_env(void) {
    CHECK(g_spu_launch_options == 0 && g_yz_lockstep_on == -1 && s_fast_dispatch == -1 && getenv_calls == 0);
    /* The word is taken before the two switches are read. */
    const unsigned before = spu_admission();
    CHECK((before & (SPU_ADM_NO_LOCKSTEP | SPU_ADM_NO_LS0_END | SPU_ADM_LAUNCH_QUIET_POLICY)) == 0);
    /* Before the launch options are read, the hop keeps the call. */
    spu_context* b = make_context();
    b->policy_mode = 1; b->image_id = 7; b->pc = 0x1234;
    spu_hop_launch(b, 0);                        /* the first use of the launch options */
    CHECK(t_recent_n == 1 && t_recent[0] == 0x1234 && b->steps == 0);   /* SPU_NO_LS0_END stops the count */
    free(b->ls); free(b);
    const int flags = spu_launch_flags();
    CHECK(flags == (SPU_LAUNCH_INIT | SPU_LAUNCH_EXITTRACE | SPU_LAUNCH_NO_LS0_END |
                    SPU_LAUNCH_STEPTRACE | SPU_LAUNCH_JOBDRAIN));
    /* SPU_FAST_DISPATCH, its six probes, then the five launch options and the list. */
    CHECK(getenv_calls == 13 && s_fast_dispatch == 0);
    CHECK(s_et == 7 && s_t == 3 && s_from == -1 && s_on == 1);
    for (unsigned i = 0; i < 1000; ++i) CHECK(spu_launch_flags() == flags);
    CHECK(getenv_calls == 13 && g_spu_launch_options == flags);
    /* The publication of the launch options took the word again. */
    CHECK((spu_admission() & (SPU_ADM_NO_LS0_END | SPU_ADM_NO_LOCKSTEP)) == SPU_ADM_NO_LS0_END);
    ls_arm_now();                                /* the first yz_lockstep_enabled */
    CHECK(getenv_calls == 14 && g_yz_lockstep_on == 0);
    /* The publication of the lockstep switch took the word again. */
    const unsigned admission = spu_admission();
    CHECK((admission & (SPU_ADM_NO_LOCKSTEP | SPU_ADM_NO_STACK_RESET | SPU_ADM_NO_LS0_END)) ==
          (SPU_ADM_NO_LOCKSTEP | SPU_ADM_NO_STACK_RESET | SPU_ADM_NO_LS0_END));
    CHECK((admission & (SPU_ADM_LAUNCH_QUIET_POLICY | SPU_ADM_LAUNCH_QUIET_JOB | SPU_ADM_GATE)) == 0);
    CHECK((admission & SPU_ADM_UNRESOLVED) != 0);
    /* No call of the hop reads the environment. */
    spu_context* c = make_context();
    for (unsigned i = 0; i < 1000; ++i) {
        c->policy_mode = (int)(i & 1); c->image_id = (int)(i % 8); c->pc = i & 1 ? 0x1234u : 0u;
        spu_hop_lockstep(c); spu_hop_launch(c, 0); (void)spu_admission(); yz_lockstep_tick(c);
    }
    CHECK(getenv_calls == 14);
    free(c->ls); free(c);
    puts("PASS the launch options, the fast switch and the lockstep switch are read one time and published");
    return 0;
}

/* Mode "env-fast": the runner sets SPU_FAST_DISPATCH=1 and no other option.
 * The fast path of spu_task_launch_check reads its switch one time. It makes
 * no stack-reset call for a policy context, one for a lifted call of a job,
 * counts the steps, and leaves LS 0 to the slow path. It reads no launch
 * option. */
static int check_env_fast(void) {
    CHECK(g_spu_launch_options == 0 && g_yz_lockstep_on == -1 && s_fast_dispatch == -1 && getenv_calls == 0);
    spu_context* b = make_context();
    b->policy_mode = 1; b->image_id = 7; b->pc = 0x1234; b->host_depth = 2;
    unsigned stacks = stack_calls, halts = halt_calls;
    spu_hop_launch(b, 0);                        /* the first use of the fast switch */
    CHECK(s_fast_dispatch == 1 && getenv_calls == 7);
    CHECK(b->steps == 1 && stack_calls - stacks == 0 && t_recent_n == 0);
    b->policy_mode = 0; b->steps = 0;
    spu_task_launch_check(b, 0);
    CHECK(b->steps == 1 && stack_calls - stacks == 1 && halt_calls - halts == 0);
    for (unsigned i = 0; i < 1000; ++i) spu_task_launch_check(b, 0);
    CHECK(b->steps == 1001 && stack_calls - stacks == 1001);
    CHECK(getenv_calls == 7 && g_spu_launch_options == 0);   /* the fast path reads no launch option */
    b->pc = 0;                                   /* LS 0 is not on the fast path: the LS-0 job end stays */
    spu_task_launch_check(b, 0);
    CHECK(b->steps == 1002 && stack_calls - stacks == 1002 && halt_calls - halts == 1);
    CHECK(getenv_calls == 13 && s_fast_dispatch == 1);
    CHECK(spu_launch_flags() == SPU_LAUNCH_INIT && getenv_calls == 13);
    /* The publication of the launch options took the word again. */
    ls_arm_now();                                /* the first yz_lockstep_enabled */
    CHECK(getenv_calls == 14 && g_yz_lockstep_on == 0);
    const unsigned admission = spu_admission();
    CHECK((admission & (SPU_ADM_NO_LOCKSTEP | SPU_ADM_NO_STACK_RESET | SPU_ADM_LAUNCH_QUIET_POLICY |
                        SPU_ADM_LAUNCH_QUIET_JOB)) == (SPU_ADM_NO_LOCKSTEP | SPU_ADM_NO_STACK_RESET | SPU_ADM_LAUNCH_QUIET_POLICY));
    CHECK((admission & SPU_ADM_UNRESOLVED) != 0);
    /* A job context reaches the fast path without a trace option: the hop
     * makes the call. No entry is registered: the call makes no stack-reset
     * scan. With an entry, the scan runs inside a lifted call of a job. */
    CHECK((admission & SPU_ADM_LAUNCH_QUIET_JOB) == 0);
    CHECK((admission & SPU_ADM_NO_STACK_RESET) != 0);
    b->pc = 0x1234;                              /* LS 0 is not on the fast path */
    stacks = stack_calls;
    spu_hop_launch(b, 0);
    CHECK(stack_calls - stacks == 0 && b->steps == 1003);
    g_spu_stack_reset_n = 1; spu_admission_retake();
    CHECK((spu_admission() & SPU_ADM_NO_STACK_RESET) == 0);
    spu_hop_launch(b, 0);
    CHECK(stack_calls - stacks == 1 && b->steps == 1004);
    b->host_depth = 0;
    spu_hop_launch(b, 0);
    CHECK(stack_calls - stacks == 1 && b->steps == 1005);
    g_spu_stack_reset_n = 0; spu_admission_retake();
    CHECK(getenv_calls == 14);
    free(b->ls); free(b);
    puts("PASS the fast switch is read one time and the fast path keeps the LS-0 job end");
    return 0;
}

/* Mode "env-quiet": the runner sets SPU_LAUNCH_QUIET_IMAGES=7 and no other
 * option. The list is read one time, with the launch options. After the word
 * is taken, a hop of the named job image counts its step and makes no call:
 * the LS-0 job end is not tested. An image outside the list keeps the call.
 * The same mode with a value that is not an image ID 0 to 255 stops the
 * process with a message. */
static int check_env_quiet(void) {
    CHECK(g_spu_launch_options == 0 && g_yz_lockstep_on == -1 && s_fast_dispatch == -1 && getenv_calls == 0);
    spu_context* c = make_context();
    c->image_id = 7; c->pc = 0; c->steps = 5;          /* a job image of the list, at LS 0 */
    unsigned halts = halt_calls, calls = launch_calls;
    spu_hop_launch(c, 0);                              /* the first use: the launch options are read */
    /* The word was not taken: the hop makes the call, and the call ends the job. */
    CHECK(launch_calls - calls == 1 && halt_calls - halts == 1 && c->steps == 6);
    /* SPU_FAST_DISPATCH, its six probes, the five launch options and the list. */
    CHECK(getenv_calls == 13 && s_fast_dispatch == 0);
    CHECK(spu_launch_flags() == (SPU_LAUNCH_INIT | SPU_LAUNCH_QUIET_IMAGES));
    CHECK(spu_launch_image_quiet(7) && !spu_launch_image_quiet(9));
    for (unsigned i = 0; i < 1000; ++i) (void)spu_launch_flags();
    CHECK(getenv_calls == 13);
    ls_arm_now();                                      /* the first yz_lockstep_enabled */
    CHECK(getenv_calls == 14 && g_yz_lockstep_on == 0);
    /* The word permits the skip for the named job image. */
    const unsigned admission = spu_admission();
    CHECK((admission & (SPU_ADM_NO_LOCKSTEP | SPU_ADM_NO_STACK_RESET | SPU_ADM_LAUNCH_QUIET_POLICY |
                        SPU_ADM_LAUNCH_QUIET_IMAGE)) ==
          (SPU_ADM_NO_LOCKSTEP | SPU_ADM_NO_STACK_RESET | SPU_ADM_LAUNCH_QUIET_POLICY | SPU_ADM_LAUNCH_QUIET_IMAGE));
    CHECK((admission & (SPU_ADM_LAUNCH_QUIET_JOB | SPU_ADM_NO_LS0_END)) == 0);
    c->steps = 5; halts = halt_calls; calls = launch_calls;
    for (unsigned i = 0; i < 1000; ++i) spu_hop_launch(c, 0);
    CHECK(launch_calls - calls == 0 && halt_calls - halts == 0 && c->steps == 1005);
    /* An image outside the list keeps the call and the LS-0 job end. */
    c->image_id = 9; c->steps = 5; halts = halt_calls; calls = launch_calls;
    spu_hop_launch(c, 0);
    CHECK(launch_calls - calls == 1 && halt_calls - halts == 1 && c->steps == 6);
    /* The flow record of the policy module keeps the call on the named image. */
    c->image_id = 7; c->steps = 5; halts = halt_calls; calls = launch_calls;
    g_pm_flow_ctx = c;
    spu_hop_launch(c, 0);
    g_pm_flow_ctx = 0;
    CHECK(launch_calls - calls == 1 && halt_calls - halts == 1 && c->steps == 6);
    /* No hop reads the environment. */
    CHECK(getenv_calls == 14);
    free(c->ls); free(c);
    puts("PASS SPU_LAUNCH_QUIET_IMAGES is read one time and the named job image skips the LS-0 job end");
    return 0;
}

/* off: every switch is off. on: every switch is on. Then three mixed sets and
 * two sets with a list. */
static const switches SETS[] = {
    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 1, 1, 1, 1, 1, 3, 1, 1, 1, 1},
    {1, 0, 1, 0, 1, 0, 2, 1, 0, 1, 0},
    {0, 1, 0, 1, 0, 1, 1, 0, 1, 0, 1},
    {1, 1, 0, 0, 1, 0, 0, 1, 1, 0, 0},
    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, "7"},
    {1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, "9,2"},
};

int main(int argc, char** argv) {
    CHECK(argc == 2);
    if (!strcmp(argv[1], "env")) return check_env();
    if (!strcmp(argv[1], "env-fast")) return check_env_fast();
    if (!strcmp(argv[1], "env-quiet")) return check_env_quiet();
    CHECK(!strcmp(argv[1], "fold"));
    /* A fresh process. */
    CHECK(g_spu_admission == 0 && g_yz_lockstep_on == -1 && g_spu_launch_options == 0);
    CHECK(g_spu_ls_watch_n == -1 && g_spu_ls_probe == -1 && g_spu_smc_watch == -1);
    CHECK(g_spu_ls_gate == -1 && g_spu_stack_reset_n == 0 && g_spu_pm_svc_on == 0);
    CHECK(reader_calls[0] == 0 && reader_calls[1] == 0 && reader_calls[2] == 0);
    check_gate_switches();
    check_hop_switches();
    check_quiet_lists();
    for (unsigned set = 0; set < sizeof SETS / sizeof SETS[0]; ++set)
        for (unsigned p = 0; p < 6; ++p) { S = SETS[set]; walk(p, 0); walk(p, 1); }
    puts("PASS admission fold: gate and hop decisions equal the per-call decisions for on, off and mixed switches, with the list");
    return 0;
}
