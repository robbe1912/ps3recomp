/*
 * ps3recomp - engine of the sampling profiler (PS3_SAMPLE)
 *
 * Windows only. ppu_loader.cpp starts the engine from ps3_sampler_start and
 * adds the guest and report parts through the hooks of ps3_sampler_run.
 *
 * One round samples each thread of the process. The round suspends all the
 * threads, reads the program counter of each and resumes the threads.
 * NtGetNextThread gives the threads of this process only.
 * CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD) walks every thread of the
 * system: 65 to 96 ms per round on a host with 4600 threads. That walk gave
 * the profiler its 50 ms per sample.
 *
 * The rounds follow a fixed grid on the clock of QueryPerformanceCounter:
 * round n starts at start + n * period. A high-resolution waitable timer ends
 * each wait. A round that ends after its due time skips that point of the
 * grid, so the samples of a late round do not burst.
 *
 * PS3_SAMPLE_DUMP=<path> writes one text line per sample to one file:
 *   t_us=<microseconds since process start> tid=<host tid> gt=<guest tid or 0>
 *   pc=0x<address> kind=<guest|host|ntdll|other> name=<function or bucket or ->
 * With PS3_SAMPLE_CHAIN=<frames> a line also holds the callers of the
 * sampled function, the caller of the leaf first:
 *   chain=<name>|<name>|...
 * A name of the chain is the lifted guest function, or the module of the
 * code and the exact offset of the return address in it. The field is absent
 * when the stack of the thread was not available.
 * The file opens once. Its lines reach the disk at each report.
 *
 * scripts/check_sampler_pacing.py builds this header against a fixture.
 */
#ifndef PPU_SAMPLER_H
#define PPU_SAMPLER_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bytes of one name in a record. */
#define PS3_SAMPLER_NAME 64
/* Bytes that hold the path of PS3_SAMPLE_DUMP. */
#define PS3_SAMPLER_PATH 1024
/* Threads that one round samples at most. */
#define PS3_SAMPLER_THREADS 256
/* Callers that one sample names at most: PS3_SAMPLE_CHAIN. */
#define PS3_SAMPLER_CHAIN 32
/* Bytes of the stack of one thread that a round copies while the thread is
 * suspended. The walk of the chain runs after the resume, on the copy. */
#define PS3_SAMPLER_STACK_COPY (32u * 1024u)
/* Bytes of one copy slot: the copy, then zero bytes to the end of the slot.
 * A walk that reads past the copy of a deep stack reads zeros, and a zero
 * return address ends it. */
#define PS3_SAMPLER_STACK_SLOT (64u * 1024u)

/* Class of the program counter of a sample. */
enum ps3_sampler_kind {
    PS3_SAMPLER_GUEST,   /* lifted guest code: a PPU function or an SPU body */
    PS3_SAMPLER_HOST,    /* the main module: the runtime and the backends */
    PS3_SAMPLER_NTDLL,   /* ntdll.dll: a thread in a system call or in a wait */
    PS3_SAMPLER_OTHER    /* any other module, or an address without a module */
};

/* One sample as the dump writes it. */
typedef struct ps3_sampler_sample {
    uint64_t pc;                     /* program counter of the suspended thread */
    uint64_t guest_tid;              /* guest thread id of the thread; 0 when it has none */
    int      kind;                   /* one of ps3_sampler_kind */
    char     name[PS3_SAMPLER_NAME]; /* the guest function, module+0x<bucket>, or "-" */
} ps3_sampler_sample;

/* The switches of the profiler. */
typedef struct ps3_sampler_config {
    unsigned period_us;              /* PS3_SAMPLE in ms; 5000 when the value is 0 */
    int      main_only;              /* PS3_SAMPLE_MAIN is set */
    char     dump_path[PS3_SAMPLER_PATH]; /* PS3_SAMPLE_DUMP; empty when the dump is off */
    unsigned chain_frames;            /* PS3_SAMPLE_CHAIN; 0: the dump has no chain */
} ps3_sampler_config;

/* Reads the switches. Returns 0 when PS3_SAMPLE is not set: the profiler is
 * off and no thread starts. */
static int ps3_sampler_config_load(ps3_sampler_config* config)
{
    const char* sample = getenv("PS3_SAMPLE");
    const char* chain;
    const char* dump;
    unsigned ms;
    memset(config, 0, sizeof *config);
    if (!sample) return 0;
    ms = (unsigned)atoi(sample);
    if (!ms) ms = 5;
    config->period_us = ms * 1000u;
    config->main_only = getenv("PS3_SAMPLE_MAIN") != NULL;
    chain = getenv("PS3_SAMPLE_CHAIN");
    config->chain_frames = chain ? (unsigned)atoi(chain) : 0;
    if (config->chain_frames > PS3_SAMPLER_CHAIN) config->chain_frames = PS3_SAMPLER_CHAIN;
    dump = getenv("PS3_SAMPLE_DUMP");
    if (!dump || !*dump) dump = NULL;
    if (dump && strlen(dump) < sizeof config->dump_path)
        snprintf(config->dump_path, sizeof config->dump_path, "%s", dump);
    else if (dump)
        fprintf(stderr, "[samp] PS3_SAMPLE_DUMP is longer than %u bytes: no dump\n",
                (unsigned)sizeof config->dump_path);
    return 1;
}

/* ---- pacing --------------------------------------------------------------- */

/* The grid of the rounds, on the clock of QueryPerformanceCounter. */
typedef struct ps3_sampler_pacer {
    HANDLE   timer;      /* auto-reset waitable timer; a wait ends at its due time */
    int64_t  frequency;  /* ticks of the clock in one second */
    int64_t  start;      /* tick of the first round */
    int64_t  next;       /* tick of the next due time */
    uint64_t step;       /* whole ticks of one period */
    uint64_t step_rest;  /* rest of one period, in millionths of a tick */
    uint64_t rest;       /* millionths of a tick that the passed rounds left over */
    uint64_t origin_us;  /* microseconds from the process start to the tick in start */
} ps3_sampler_pacer;

static int64_t ps3_sampler_tick(void)
{
    LARGE_INTEGER tick;
    QueryPerformanceCounter(&tick);
    return tick.QuadPart;
}

/* value * num / frequency, to the integer below. Two products keep each one
 * below 64 bits. */
static uint64_t ps3_sampler_scale(uint64_t value, uint64_t frequency, uint64_t num)
{
    return value / frequency * num + value % frequency * num / frequency;
}

/* Makes the grid for a period above zero. Returns 0 when Windows gives no
 * waitable timer. */
static int ps3_sampler_pacer_open(ps3_sampler_pacer* pacer, unsigned period_us)
{
    LARGE_INTEGER frequency;
    FILETIME t_create, t_exit, t_kernel, t_user, t_system;
    ULARGE_INTEGER system, create;
    uint64_t rest;
    memset(pacer, 0, sizeof *pacer);
    /* Windows 10 1803 and later end a wait on the high-resolution timer below
     * the system tick. Older systems give the normal timer. */
    pacer->timer = CreateWaitableTimerExW(NULL, NULL,
        0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!pacer->timer) pacer->timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    if (!pacer->timer) return 0;
    QueryPerformanceFrequency(&frequency);
    pacer->frequency = frequency.QuadPart;
    /* One period in ticks: the whole part and the rest keep the grid exact. */
    rest = (uint64_t)(period_us % 1000000u) * (uint64_t)pacer->frequency;
    pacer->step = (uint64_t)(period_us / 1000000u) * (uint64_t)pacer->frequency
                + rest / 1000000u;
    pacer->step_rest = rest % 1000000u;
    pacer->start = ps3_sampler_tick();
    GetSystemTimePreciseAsFileTime(&t_system);
    /* The clock starts with the process. 0 when Windows does not give the
     * start time. */
    if (GetProcessTimes(GetCurrentProcess(), &t_create, &t_exit, &t_kernel, &t_user)) {
        system.LowPart = t_system.dwLowDateTime; system.HighPart = t_system.dwHighDateTime;
        create.LowPart = t_create.dwLowDateTime; create.HighPart = t_create.dwHighDateTime;
        pacer->origin_us = (system.QuadPart - create.QuadPart) / 10u;
    }
    pacer->next = pacer->start;
    return 1;
}

static void ps3_sampler_pacer_close(ps3_sampler_pacer* pacer)
{
    CloseHandle(pacer->timer);
}

/* Microseconds since the process start. */
static uint64_t ps3_sampler_pacer_time_us(const ps3_sampler_pacer* pacer)
{
    return pacer->origin_us
         + ps3_sampler_scale((uint64_t)(ps3_sampler_tick() - pacer->start),
                             (uint64_t)pacer->frequency, 1000000u);
}

/* Waits until the next due time of the grid. The due time is the first point
 * of the grid after now: a round that ends late skips the points that passed.
 * Returns 0 when the timer does not arm. */
static int ps3_sampler_pacer_wait(ps3_sampler_pacer* pacer)
{
    FILETIME t_system;
    LARGE_INTEGER tick, due;
    uint64_t remaining;
    /* The offset between the two clocks is read at each arming. A step of the
     * system clock then moves one wait at most. */
    GetSystemTimePreciseAsFileTime(&t_system);
    QueryPerformanceCounter(&tick);
    do {
        pacer->rest += pacer->step_rest;
        if (pacer->rest >= 1000000u) { pacer->rest -= 1000000u; pacer->next++; }
        pacer->next += (int64_t)pacer->step;
    } while (pacer->next <= tick.QuadPart);
    remaining = (uint64_t)(pacer->next - tick.QuadPart);
    /* SetWaitableTimer takes an absolute due time in units of 100 ns. */
    due.QuadPart = ((LONGLONG)t_system.dwHighDateTime << 32 | t_system.dwLowDateTime)
                 + (LONGLONG)ps3_sampler_scale(remaining, (uint64_t)pacer->frequency, 10000000u);
    if (!SetWaitableTimer(pacer->timer, &due, 0, NULL, NULL, 0)) return 0;
    WaitForSingleObject(pacer->timer, INFINITE);
    return 1;
}

/* ---- dump ----------------------------------------------------------------- */

/* The dump file. file is NULL when the dump is off. */
typedef struct ps3_sampler_dump {
    FILE* file;
} ps3_sampler_dump;

/* Opens the dump file once. A path that is NULL or empty keeps the dump off:
 * no file opens and no line is written. Returns 1 when the file is open. */
static int ps3_sampler_dump_open(ps3_sampler_dump* dump, const char* path)
{
    dump->file = NULL;
    if (path && *path) dump->file = fopen(path, "wb");
    return dump->file != NULL;
}

/* Writes the lines of the last window to the file. */
static void ps3_sampler_dump_flush(ps3_sampler_dump* dump)
{
    if (dump->file) fflush(dump->file);
}

static void ps3_sampler_dump_close(ps3_sampler_dump* dump)
{
    if (dump->file) fclose(dump->file);
    dump->file = NULL;
}

static const char* const ps3_sampler_kind_name[] = { "guest", "host", "ntdll", "other" };

/* The start of one line of the dump, without the name of the sample:
 * t_us=<microseconds since process start> tid=<host tid> gt=<guest tid or 0>
 * pc=0x<address> kind=<guest|host|ntdll|other> and one space. */
static void ps3_sampler_dump_start(char* text, size_t cap, uint64_t t_us, uint32_t host_tid,
                                   const ps3_sampler_sample* sample)
{
    snprintf(text, cap, "t_us=%llu tid=%lu gt=%llu pc=0x%016llX kind=%s ",
            (unsigned long long)t_us, (unsigned long)host_tid,
            (unsigned long long)sample->guest_tid, (unsigned long long)sample->pc,
            ps3_sampler_kind_name[sample->kind]);
}

/* One sample as one text line: the start, then name=<function or bucket or
 * ->. The line ends with ` chain=<name>|<name>|...` when chain is not NULL. */
static void ps3_sampler_dump_line(ps3_sampler_dump* dump, uint64_t t_us, uint32_t host_tid,
                                  const ps3_sampler_sample* sample, const char* chain)
{
    char start[160];
    if (!dump->file) return;
    ps3_sampler_dump_start(start, sizeof start, t_us, host_tid, sample);
    fputs(start, dump->file);
    fprintf(dump->file, "name=%s", sample->name);
    if (chain) fprintf(dump->file, " chain=%s", chain);
    fputc('\n', dump->file);
}

/* Kind and name of a program counter outside guest code. The main module is
 * `host`, ntdll.dll is `ntdll`, any other module is `other`. The name is the
 * module file and the 16-byte bucket of the program counter in it: the bucket
 * of the `rva` and `nt` lines of the report. The name is `-` when no module
 * owns the address. */
static void ps3_sampler_module_of(ps3_sampler_sample* sample)
{
    HMODULE module = NULL;
    const uint64_t pc = sample->pc;
    char path[MAX_PATH];
    const char* base;
    sample->kind = PS3_SAMPLER_OTHER;
    strcpy(sample->name, "-");
    if (!pc ||
        !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)pc, &module) || !module ||
        !GetModuleFileNameA(module, path, sizeof path)) return;
    base = strrchr(path, '\\');
    base = base ? base + 1 : path;
    if (module == (HMODULE)GetModuleHandleA(NULL)) sample->kind = PS3_SAMPLER_HOST;
    else if (_stricmp(base, "ntdll.dll") == 0) sample->kind = PS3_SAMPLER_NTDLL;
    snprintf(sample->name, sizeof sample->name, "%s+0x%08llX", base,
             (unsigned long long)((pc - (uint64_t)module) & ~(uint64_t)15));
}

/* ---- chain ---------------------------------------------------------------- */

/* NtQueryInformationThread of ntdll gives the basic information of a thread,
 * with the address of its TEB. It has no SDK header here and no import
 * library entry. */
typedef LONG (NTAPI* ps3_sampler_query_thread_t)(HANDLE thread, ULONG information_class,
                                                 PVOID information, ULONG size, PULONG returned);
typedef struct ps3_sampler_thread_basic {
    NTSTATUS  exit_status;
    PVOID     teb;
    PVOID     unique_process, unique_thread;
    ULONG_PTR affinity;
    LONG      priority;
    LONG      base_priority;
} ps3_sampler_thread_basic;

static ps3_sampler_query_thread_t ps3_sampler_query_thread(void)
{
    return (ps3_sampler_query_thread_t)(void*)GetProcAddress(
        GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
}

/* Copies the top of the stack of a suspended thread into one slot. The TEB
 * of the thread gives the limit and the base of the committed stack of the
 * thread. The copy holds at most PS3_SAMPLER_STACK_COPY bytes; the rest of
 * the slot becomes zero. Returns 0 when the stack pointer of the thread is
 * not in its stack, and -1 when a read raised an exception: the memory of a
 * thread that ends can go away under the copy. Runs while the thread is
 * suspended: it takes no lock. */
static int ps3_sampler_stack_copy_body(const char* teb, uint64_t rsp, unsigned char* slot)
{
    /* NT_TIB of x64: ExceptionList, StackBase, StackLimit. */
    const uint64_t base = *(const uint64_t*)(teb + 8);
    const uint64_t limit = *(const uint64_t*)(teb + 16);
    uint64_t size;
    if (rsp < limit || rsp + sizeof(uint64_t) > base) return 0;
    size = base - rsp;
    if (size > PS3_SAMPLER_STACK_COPY) size = PS3_SAMPLER_STACK_COPY;
    memcpy(slot, (const void*)(uintptr_t)rsp, (size_t)size);
    memset(slot + size, 0, (size_t)(PS3_SAMPLER_STACK_SLOT - size));
    return 1;
}

static int ps3_sampler_stack_copy_guarded(const char* teb, uint64_t rsp, unsigned char* slot)
{
    __try {
        return ps3_sampler_stack_copy_body(teb, rsp, slot);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

static int ps3_sampler_stack_copy(ps3_sampler_query_thread_t query, HANDLE thread,
                                  const CONTEXT* context, unsigned char* slot)
{
    ps3_sampler_thread_basic basic;
    basic.teb = NULL;
    if (!query ||
        query(thread, 0 /* ThreadBasicInformation */, &basic, sizeof basic, NULL) != 0 ||
        !basic.teb)
        return 0;
    return ps3_sampler_stack_copy_guarded((const char*)basic.teb, (uint64_t)context->Rsp, slot);
}

/* One unwind step under SEH. RtlVirtualUnwind raises an exception for a
 * return address whose frame does not hold on the copy. Returns 0 then. */
static int ps3_sampler_unwind(DWORD64 image_base, const PRUNTIME_FUNCTION function, CONTEXT* ctx,
                              PVOID* handler_data, DWORD64* establisher)
{
    __try {
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx->Rip, function, ctx, handler_data,
                         establisher, NULL);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

/* Walks the chain of callers of the suspended thread on the copy of its
 * stack. chain takes the return addresses, the caller of the leaf first.
 * The walk reads the copy and the unwind tables of the modules only, so it
 * runs after the resume of the threads: a suspended thread can hold a lock
 * of the loader. A leaf function without unwind information keeps the
 * return address at the top of the stack. Returns the number of entries, or
 * -1 when an unwind step raised an exception. */
static int ps3_sampler_chain_walk(const CONTEXT* context, const unsigned char* slot,
                                  uint64_t* chain, int max_frames)
{
    const uint64_t rsp = (uint64_t)context->Rsp;
    const uint64_t copy = (uint64_t)slot, end = copy + PS3_SAMPLER_STACK_SLOT;
    CONTEXT ctx = *context;
    DWORD64 image_base = 0, establisher;
    PVOID handler_data;
    int n = 0;
    /* Stack addresses of the copied range move into the copy. */
    ctx.Rsp = copy;
    if (ctx.Rbp >= rsp && ctx.Rbp < rsp + PS3_SAMPLER_STACK_COPY) ctx.Rbp = copy + (ctx.Rbp - rsp);
    while (n < max_frames) {
        PRUNTIME_FUNCTION function;
        if (ctx.Rsp < copy || ctx.Rsp + sizeof(uint64_t) > end) break;
        function = RtlLookupFunctionEntry(ctx.Rip, &image_base, NULL);
        if (!function) {
            ctx.Rip = *(const uint64_t*)ctx.Rsp;
            ctx.Rsp += sizeof(uint64_t);
        } else if (!ps3_sampler_unwind(image_base, function, &ctx, &handler_data, &establisher))
            return -1;
        if (!ctx.Rip) break;
        chain[n++] = ctx.Rip;
        /* A frame pointer that the walk restored is an address of the stack
         * of the thread. */
        if (ctx.Rbp >= rsp && ctx.Rbp < rsp + PS3_SAMPLER_STACK_COPY) ctx.Rbp = copy + (ctx.Rbp - rsp);
    }
    return n;
}

/* ---- loop ----------------------------------------------------------------- */

/* The parts of the profiler that the owner of the guest code adds. */
typedef struct ps3_sampler_hooks {
    void*    user;
    void     (*begin)(void* user);                    /* runs before each round */
    /* 1: the profiler samples this host thread. */
    int      (*select)(void* user, uint32_t host_tid);
    /* Runs while the thread is suspended, after its context was read: the
     * only point at which the stack of the thread holds still. */
    void     (*suspended)(void* user, uint32_t host_tid, const CONTEXT* context);
    /* Adds one sample to the report tables. */
    void     (*count)(void* user, uint32_t host_tid, const CONTEXT* context);
    /* 1: a report is due. The dump flushes after the report. */
    int      (*report_due)(void* user);
    void     (*report)(void* user);
    /* 1: the run ends. NULL: the run ends with the process. */
    int      (*stop)(void* user);
    /* The two hooks below run only when the dump is on. */
    /* 0: the thread has no guest context. */
    uint64_t (*guest_tid)(void* user, uint32_t host_tid);
    /* 1 and the function name when the program counter is lifted guest code. */
    int      (*guest)(void* user, uint32_t host_tid, uint64_t pc, char* name, size_t cap);
} ps3_sampler_hooks;

/* The chain of one sample as the dump writes it: the names of the callers,
 * the caller of the leaf first, apart by `|`. A name is the lifted guest
 * function, or the module and the exact offset of the return address. */
static void ps3_sampler_chain_text(const ps3_sampler_hooks* hooks, uint32_t host_tid,
                                   const uint64_t* chain, int count, char* text, size_t cap)
{
    size_t used = 0;
    text[0] = '\0';
    for (int n = 0; n < count; n++) {
        ps3_sampler_sample entry;
        size_t length;
        memset(&entry, 0, sizeof entry);
        if (!hooks->guest(hooks->user, host_tid, chain[n], entry.name, sizeof entry.name)) {
            char* offset;
            entry.pc = chain[n];
            ps3_sampler_module_of(&entry);
            /* The module name ends with the 16-byte bucket. The exact offset
             * adds the low four bits of the address. */
            offset = strstr(entry.name, "+0x");
            if (offset)
                snprintf(offset + 3, sizeof entry.name - (size_t)(offset + 3 - entry.name), "%08llX",
                         (unsigned long long)(strtoull(offset + 3, NULL, 16) | (chain[n] & 15)));
        }
        length = strlen(entry.name);
        if (used + length + 2 > cap) break;
        if (n) text[used++] = '|';
        memcpy(text + used, entry.name, length + 1);
        used += length;
    }
}

/* NtGetNextThread of ntdll gives the next thread of one process, with the
 * access that the caller names. It has no SDK header and no import library. */
typedef LONG (NTAPI* ps3_sampler_next_thread_t)(HANDLE process, HANDLE previous,
                                                ACCESS_MASK access, ULONG attributes,
                                                ULONG flags, HANDLE* thread);

static ps3_sampler_next_thread_t ps3_sampler_next_thread(void)
{
    return (ps3_sampler_next_thread_t)(void*)GetProcAddress(
        GetModuleHandleA("ntdll.dll"), "NtGetNextThread");
}

/* The threads of one round: their handles, then the sample of each thread
 * that the round suspended. The owner of the run allocates the memory one
 * time. */
typedef struct ps3_sampler_work {
    HANDLE  threads[PS3_SAMPLER_THREADS];
    CONTEXT contexts[PS3_SAMPLER_THREADS];
    DWORD   tids[PS3_SAMPLER_THREADS];       /* host thread id; 0: no sample */
    int     suspended[PS3_SAMPLER_THREADS];  /* 1: the last pass resumes the thread */
    /* The chain of the sample, when PS3_SAMPLE_CHAIN is set and the dump is on. */
    uint64_t chain[PS3_SAMPLER_THREADS][PS3_SAMPLER_CHAIN]; /* return addresses, the leaf's caller first */
    int      chain_n[PS3_SAMPLER_THREADS];   /* entries of chain; -1: the stack was not copied or the walk stopped */
    unsigned chain_copy_faults, chain_walk_faults; /* reads and unwind steps that raised an exception */
    __declspec(align(16)) unsigned char stacks[PS3_SAMPLER_THREADS][PS3_SAMPLER_STACK_SLOT]; /* stack tops of pass 2 */
} ps3_sampler_work;

/* One round: each thread of the process that select takes gets one sample.
 * The round takes the handles of the threads first, so one set of threads
 * holds still for the round.
 *
 * The round suspends all the threads before it reads the first context. The
 * suspension of a running thread lands after some time, and GetThreadContext
 * waits for it. With 13 running threads on the host of the measurement, a
 * context read right after the suspension took a mean of 1.6 ms per thread
 * and the round took 26 ms. The three passes took 0.54 ms for 16 threads. */
static void ps3_sampler_round(const ps3_sampler_hooks* hooks, const ps3_sampler_pacer* pacer,
                              ps3_sampler_dump* dump, ps3_sampler_next_thread_t next_thread,
                              ps3_sampler_query_thread_t query_thread, unsigned chain_frames,
                              ps3_sampler_work* work)
{
    HANDLE* threads = work->threads;
    int count = 0, i;
    const DWORD self = GetCurrentThreadId();
    hooks->begin(hooks->user);
    const uint64_t t_us = ps3_sampler_pacer_time_us(pacer);
    while (count < PS3_SAMPLER_THREADS &&
           next_thread(GetCurrentProcess(), count ? threads[count - 1] : NULL,
                       THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                       0, 0, &threads[count]) == 0)
        count++;
    /* Pass 1: suspend the threads that get a sample. */
    for (i = 0; i < count; i++) {
        const DWORD tid = GetThreadId(threads[i]);
        work->tids[i] = 0;
        work->suspended[i] = 0;
        work->chain_n[i] = 0;
        if (tid == self || !hooks->select(hooks->user, tid)) continue;
        work->tids[i] = tid;
        work->suspended[i] = SuspendThread(threads[i]) != (DWORD)-1;
    }
    /* Pass 2: the context of each thread, then the work that needs the stack
     * of the thread at rest. A thread without a context loses its sample. */
    for (i = 0; i < count; i++) {
        CONTEXT* context = &work->contexts[i];
        if (!work->suspended[i]) work->tids[i] = 0;
        if (!work->tids[i]) continue;
        /* The integer registers complete the context that the chain walk
         * unwinds: a frame can hold its base in a register other than Rbp. */
        context->ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(threads[i], context)) {
            hooks->suspended(hooks->user, work->tids[i], context);
            /* The stack holds still here. The chain keeps a copy of its top;
             * the walk runs after the resume. */
            if (chain_frames) {
                const int copied = ps3_sampler_stack_copy(query_thread, threads[i], context,
                                                          work->stacks[i]);
                /* 0: the stack is in the slot and the walk is due. -1: no
                 * copy, so no walk. */
                work->chain_n[i] = copied > 0 ? 0 : -1;
                if (copied < 0) work->chain_copy_faults++;
            }
        } else
            work->tids[i] = 0;
    }
    /* Pass 3: resume. Module lookups and the dump run after the resume: a
     * suspended thread can hold the loader lock. */
    for (i = 0; i < count; i++)
        if (work->suspended[i]) ResumeThread(threads[i]);
    for (i = 0; i < count; i++) {
        CONTEXT* context = &work->contexts[i];
        const DWORD tid = work->tids[i];
        char chain_text[PS3_SAMPLER_CHAIN * (PS3_SAMPLER_NAME + 1) + 1];
        if (!tid) continue;
        if (dump->file) {
            ps3_sampler_sample sample;
            memset(&sample, 0, sizeof sample);
            sample.pc = (uint64_t)context->Rip;
            sample.guest_tid = hooks->guest_tid(hooks->user, tid);
            if (hooks->guest(hooks->user, tid, sample.pc, sample.name, sizeof sample.name))
                sample.kind = PS3_SAMPLER_GUEST;
            else
                ps3_sampler_module_of(&sample);
            chain_text[0] = '\0';
            if (chain_frames && work->chain_n[i] == 0) {
                work->chain_n[i] = ps3_sampler_chain_walk(context, work->stacks[i], work->chain[i],
                                                          chain_frames);
                if (work->chain_n[i] < 0) work->chain_walk_faults++;
            }
            if (work->chain_n[i] > 0)
                ps3_sampler_chain_text(hooks, tid, work->chain[i], work->chain_n[i],
                                       chain_text, sizeof chain_text);
            ps3_sampler_dump_line(dump, t_us, tid, &sample, chain_text[0] ? chain_text : NULL);
        }
        hooks->count(hooks->user, tid, context);
    }
    for (i = 0; i < count; i++) CloseHandle(threads[i]);
}

/* The loop of the profiler thread. Returns 0 when the stop hook ends it, 1
 * when Windows gives no waitable timer or no NtGetNextThread, or when the
 * timer does not arm. */
static int ps3_sampler_run(const ps3_sampler_config* config, const ps3_sampler_hooks* hooks)
{
    ps3_sampler_pacer pacer;
    ps3_sampler_dump dump;
    ps3_sampler_work* work = (ps3_sampler_work*)calloc(1, sizeof(ps3_sampler_work));
    ps3_sampler_next_thread_t next_thread = ps3_sampler_next_thread();
    const unsigned chain_frames = config->chain_frames;
    ps3_sampler_query_thread_t query_thread = chain_frames ? ps3_sampler_query_thread() : NULL;
    int dump_on;
    if (!next_thread) {
        fprintf(stderr, "[samp] NtGetNextThread is not in ntdll: the sampler does not start\n");
        return 1;
    }
    if (chain_frames && !query_thread)
        fprintf(stderr, "[samp] NtQueryInformationThread is not in ntdll: the dump has no chain\n");
    if (!ps3_sampler_pacer_open(&pacer, config->period_us)) {
        fprintf(stderr, "[samp] no waitable timer: the sampler does not start\n");
        return 1;
    }
    if (!work) {
        fprintf(stderr, "[samp] no memory for a round: the sampler does not start\n");
        return 1;
    }
    /* A busy thread of the game must not delay a round: the sampler runs
     * above the threads that it samples. With 13 running threads one level
     * below normal priority, a sampler at normal priority woke a median of
     * 16 ms late. At time-critical priority it woke 0.3 ms late. */
    const int priority = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    dump_on = ps3_sampler_dump_open(&dump, config->dump_path);
    if (config->dump_path[0] && !dump_on)
        fprintf(stderr, "[samp] dump: cannot open %s\n", config->dump_path);
    if (dump_on) fprintf(stderr, "[samp] dump: %s\n", config->dump_path);
    for (;;) {
        ps3_sampler_round(hooks, &pacer, &dump, next_thread, query_thread, chain_frames, work);
        if (!ps3_sampler_pacer_wait(&pacer)) {
            fprintf(stderr, "[samp] the timer does not arm: the sampler stops\n");
            break;
        }
        if (hooks->report_due(hooks->user)) {
            hooks->report(hooks->user);
            ps3_sampler_dump_flush(&dump);
            if (chain_frames)
                fprintf(stderr, "[samp] chain: copy_faults=%lu walk_faults=%lu\n",
                        (unsigned long)work->chain_copy_faults, (unsigned long)work->chain_walk_faults);
        }
        if (hooks->stop && hooks->stop(hooks->user)) break;
    }
    ps3_sampler_dump_close(&dump);
    ps3_sampler_pacer_close(&pacer);
    SetThreadPriority(GetCurrentThread(), priority);
    free(work);
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif
