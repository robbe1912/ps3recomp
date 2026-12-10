/* Authored fixture of spurs_kick_all() of libs/spurs/cellSpurs.c.
 *
 * tools/test_spurs_kick.py writes the statements of the production file into
 * SPURS_KICK_EXTRACT before this file compiles. The argument is "on" or
 * "off": SPURS_KERNEL_NOTIFY is set to that value before the first call.
 *
 * The instance table holds hand-made instances, no guest memory. A
 * coordinator thread waits on the kick condition variable of an instance and
 * counts its wakes. WakeConditionVariable is a macro that counts the calls
 * and tells whether the instance lock was held at the wake, then calls the
 * real function. Real host threads prove that a kick during a pass returns.
 * No game input. No performance measurement. */
#include "../runtime/platform/win32_compat.h"   /* <windows.h> on Windows, the POSIX shims elsewhere */
#undef WakeConditionVariable
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint8_t u8;
typedef void* spu_lifted_entry_fn;

/* The header is included first, so the statements below and this file see
 * the real function. The macro holds only for the included statements. */
static void counting_wake(CONDITION_VARIABLE* c);
#define WakeConditionVariable counting_wake
#include SPURS_KICK_EXTRACT
#undef WakeConditionVariable

static int g_wakes[MAX_SPURS_INST], g_wake_lock_held[MAX_SPURS_INST];
static void counting_wake(CONDITION_VARIABLE* c)
{
    for (int i = 0; i < MAX_SPURS_INST; i++) {
        if (c != &s_inst[i].kick) continue;
        g_wakes[i]++;
        /* The kicker must release the instance lock before the wake. */
        if (!TryAcquireSRWLockExclusive(&s_inst[i].lock)) g_wake_lock_held[i]++;
        else ReleaseSRWLockExclusive(&s_inst[i].lock);
    }
    WakeConditionVariable(c);
}

static int g_fail;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); g_fail = 1; } } while (0)

static DWORD WINAPI waiter(LPVOID p)
{
    struct SpursInst* si = (struct SpursInst*)p;
    AcquireSRWLockExclusive(&si->lock);
    while (__atomic_load_n(&si->kicks, __ATOMIC_ACQUIRE) == 0)
        SleepConditionVariableSRW(&si->kick, &si->lock, 5000, 0);
    ReleaseSRWLockExclusive(&si->lock);
    return 0;
}

static SRWLOCK g_pass_gate = SRWLOCK_INIT;
static CONDITION_VARIABLE g_pass_cv = CONDITION_VARIABLE_INIT;
static int g_pass_state;   /* 0: not started, 1: lock held, 2: release */
static ULONGLONG g_pass_elapsed;

/* A pass of an instance: a thread holds the instance lock until the main
   thread made its kick. */
static DWORD WINAPI pass(LPVOID p)
{
    struct SpursInst* si = (struct SpursInst*)p;
    AcquireSRWLockExclusive(&si->lock);
    AcquireSRWLockExclusive(&g_pass_gate);
    g_pass_state = 1;
    WakeConditionVariable(&g_pass_cv);   /* the macro: the gate is no instance kick */
    while (g_pass_state == 1) SleepConditionVariableSRW(&g_pass_cv, &g_pass_gate, INFINITE, 0);
    ReleaseSRWLockExclusive(&g_pass_gate);
    ReleaseSRWLockExclusive(&si->lock);
    return 0;
}

static DWORD WINAPI kicker(LPVOID p)
{
    (void)p;
    for (int i = 0; i < 100; i++) spurs_kick_all();
    return 0;
}

/* stderr goes to report.txt one time and stays there. The function returns
   the number of lines that the two reports wrote. */
static int report_lines(unsigned long now, unsigned long later)
{
    static FILE* sink;
    if (!sink) {
        sink = freopen("report.txt", "w", stderr);
        if (!sink) return -1;
    }
    fflush(sink);
    const long start = ftell(sink);
    spurs_wait_kick_report(now);
    spurs_wait_kick_report(later);
    fflush(sink);
    const long end = ftell(sink);
    int lines = 0;
    FILE* read = fopen("report.txt", "r");
    if (!read) return -1;
    fseek(read, start, SEEK_SET);
    char buffer[128];
    while (ftell(read) < end && fgets(buffer, sizeof buffer, read)) {
        lines++;
        printf("report: %s", buffer);
    }
    fclose(read);
    return lines;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const char* mode = argc > 1 ? argv[1] : "on";
    const int on = !strcmp(mode, "on");
    if (on) _putenv_s("SPURS_KERNEL_NOTIFY", "1");
    else _putenv_s("SPURS_KERNEL_NOTIFY", "0");
    CHECK(spurs_kernel_notify() == on);
    CHECK(MAX_SPURS_INST <= 4);

    /* No instance: nothing. */
    spurs_kick_all();
    CHECK(__atomic_load_n(&s_spurs_wait_kicks, __ATOMIC_RELAXED) == 0);
    for (int i = 0; i < MAX_SPURS_INST; i++) CHECK(g_wakes[i] == 0);

    /* Two live instances, one dead slot and one free slot. */
    __atomic_store_n(&s_inst[0].ea, 0x40010000u, __ATOMIC_RELEASE);
    s_inst[0].kernel_live = 1;
    __atomic_store_n(&s_inst[1].ea, 0x40020000u, __ATOMIC_RELEASE);
    s_inst[1].kernel_live = 1;
    __atomic_store_n(&s_inst[2].ea, 0x40030000u, __ATOMIC_RELEASE);
    s_inst[2].kernel_live = 0;
    spurs_kick_all();
    CHECK(__atomic_load_n(&s_inst[0].kicks, __ATOMIC_ACQUIRE) == on);
    CHECK(__atomic_load_n(&s_inst[1].kicks, __ATOMIC_ACQUIRE) == on);
    CHECK(__atomic_load_n(&s_inst[2].kicks, __ATOMIC_ACQUIRE) == 0);
    CHECK(__atomic_load_n(&s_inst[3].kicks, __ATOMIC_ACQUIRE) == 0);
    CHECK(g_wakes[0] == on && g_wakes[1] == on && g_wakes[2] == 0 && g_wakes[3] == 0);
    CHECK(g_wake_lock_held[0] == 0 && g_wake_lock_held[1] == 0);
    CHECK(__atomic_load_n(&s_spurs_wait_kicks, __ATOMIC_RELAXED) == (on ? 2 : 0));

    /* A stopping instance and a starting instance get no kick. */
    s_inst[1].stopping = 1;
    s_inst[0].starting = 1;
    spurs_kick_all();
    CHECK(__atomic_load_n(&s_inst[0].kicks, __ATOMIC_ACQUIRE) == on);
    CHECK(__atomic_load_n(&s_inst[1].kicks, __ATOMIC_ACQUIRE) == on);
    s_inst[0].starting = 0;
    s_inst[1].stopping = 0;

    /* A waiter on the kick condition variable of an instance ends its wait. */
    if (on) {
        HANDLE waited = CreateThread(NULL, 0, waiter, &s_inst[1], 0, NULL);
        Sleep(50);
        spurs_kick_all();
        CHECK(WaitForSingleObject(waited, 5000) == WAIT_OBJECT_0);
        CloseHandle(waited);
    } else {
        spurs_kick_all();
    }

    /* The status line: one line for the first kick, none for the same count,
       none before one second, one after it. */
    CHECK(report_lines(10000, 10500) == (on ? 1 : 0));
    CHECK(report_lines(11000, 12000) == 0);
    spurs_kick_all();
    CHECK(report_lines(11000, 12000) == (on ? 1 : 0));
    /* A new count prints no line before one second passed, one after it. */
    spurs_kick_all();
    CHECK(report_lines(11500, 11600) == 0);
    CHECK(report_lines(12500, 12600) == (on ? 1 : 0));
    if (on) {
        const uint64_t kicks = __atomic_load_n(&s_spurs_wait_kicks, __ATOMIC_RELAXED);
        CHECK(kicks == 8);   /* two live instances for each of four kicks */
    }

    /* A kick during a pass of another instance returns when the pass ends
       its hold of the instance lock. */
    HANDLE passing = CreateThread(NULL, 0, pass, &s_inst[0], 0, NULL);
    AcquireSRWLockExclusive(&g_pass_gate);
    while (g_pass_state != 1) SleepConditionVariableSRW(&g_pass_cv, &g_pass_gate, INFINITE, 0);
    ReleaseSRWLockExclusive(&g_pass_gate);
    HANDLE kicking = CreateThread(NULL, 0, kicker, NULL, 0, NULL);
    CHECK(WaitForSingleObject(kicking, 0) == WAIT_TIMEOUT);   /* blocked by the pass */
    g_pass_state = 2;
    AcquireSRWLockExclusive(&g_pass_gate);
    WakeConditionVariable(&g_pass_cv);
    ReleaseSRWLockExclusive(&g_pass_gate);
    CHECK(WaitForSingleObject(kicking, 10000) == WAIT_OBJECT_0);
    CHECK(WaitForSingleObject(passing, 10000) == WAIT_OBJECT_0);
    CloseHandle(kicking);
    CloseHandle(passing);
    (void)g_pass_elapsed;
    if (on) {
        const uint64_t kicks = __atomic_load_n(&s_spurs_wait_kicks, __ATOMIC_RELAXED);
        CHECK(kicks == 8 + 100 * 2);
        CHECK(__atomic_load_n(&s_inst[0].kicks, __ATOMIC_ACQUIRE) == 4 + 100);
        CHECK(g_wakes[0] == 4 + 100 && g_wakes[1] == 4 + 100);
    }
    CHECK(g_wake_lock_held[0] == 0 && g_wake_lock_held[1] == 0);

    /* Many threads kick at the same time: each kick counts one time. */
    HANDLE threads[8];
    for (int i = 0; i < 8; i++) threads[i] = CreateThread(NULL, 0, kicker, NULL, 0, NULL);
    for (int i = 0; i < 8; i++) CHECK(WaitForSingleObject(threads[i], 20000) == WAIT_OBJECT_0);
    for (int i = 0; i < 8; i++) CloseHandle(threads[i]);
    if (on) {
        CHECK(__atomic_load_n(&s_inst[0].kicks, __ATOMIC_ACQUIRE) == 4 + 100 + 800);
        CHECK(g_wakes[0] == 4 + 100 + 800);
    }

    printf("%s\n", g_fail ? "FAIL" : "PASS");
    return g_fail;
}
