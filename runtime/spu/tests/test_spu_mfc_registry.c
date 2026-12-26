/* Actual registry, authored opaque contexts/engine payloads. No guest bytes. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32_compat.h"
#ifdef _MSC_VER
#define SPU_THREAD_LOCAL __declspec(thread)
#else
#define SPU_THREAD_LOCAL __thread
#endif
typedef struct { unsigned identity; } spu_context;
typedef struct { unsigned tag_mask, queue_count; } mfc_engine;
static void mfc_engine_init(mfc_engine *e) { memset(e, 0, sizeof(*e)); }
static void mfc_engine_destroy(mfc_engine *e) { (void)e; }
static volatile LONG locks;
static void counted_lock(SRWLOCK *lock) {
    InterlockedIncrement(&locks);
    AcquireSRWLockExclusive(lock);
}
#define AcquireSRWLockExclusive counted_lock
#include "spu_mfc_registry.h"
#undef AcquireSRWLockExclusive
static unsigned checks, failures;
static void check(int ok, const char *name) {
    ++checks;
    if (!ok) { ++failures; fprintf(stderr, "FAIL %s\n", name); }
}
#define TEST_CTX_COUNT (SPU_MAX_CONTEXTS + 8u)
static spu_context contexts[TEST_CTX_COUNT];
static mfc_engine *engines[TEST_CTX_COUNT];
static volatile LONG ready, start;
static DWORD WINAPI claim(void *arg) {
    unsigned i = (unsigned)(uintptr_t)arg;
    InterlockedIncrement(&ready);
    ULONGLONG deadline = GetTickCount64() + 5000;
    while (!InterlockedCompareExchange(&start, 0, 0)) {
        if (GetTickCount64() > deadline) return 1;
        SwitchToThread();
    }
    engines[i] = mfc_for(&contexts[i]);
    return 0;
}
static DWORD WINAPI release_other_thread(void *ctx) {
    spu_mfc_release((spu_context *)ctx); return 0;
}
static int is_inline_engine(const mfc_engine *e) {
    for (unsigned j = 0; j < SPU_MAX_CONTEXTS; ++j)
        if (e == &s_mfc_engines[j].mfc) return 1;
    return 0;
}
int main(void) {
    HANDLE threads[TEST_CTX_COUNT];
    for (unsigned i = 0; i < TEST_CTX_COUNT; ++i) {
        threads[i] = CreateThread(NULL, 0, claim, (void *)(uintptr_t)i, 0, NULL);
        if (!threads[i]) return 2;
    }
    ULONGLONG deadline = GetTickCount64() + 5000;
    while (InterlockedCompareExchange(&ready, 0, 0) != (LONG)TEST_CTX_COUNT) {
        if (GetTickCount64() > deadline) return 2;
        SwitchToThread();
    }
    InterlockedExchange(&start, 1);
    int joined = 1;
    for (unsigned i = 0; i < TEST_CTX_COUNT; ++i) {
        DWORD code = 1;
        if (WaitForSingleObject(threads[i], 10000) != WAIT_OBJECT_0 ||
            !GetExitCodeThread(threads[i], &code) || code) joined = 0;
        CloseHandle(threads[i]);
    }
    check(joined, "concurrent claims complete");
    int unique = 1, fresh = 1;
    unsigned inline_count = 0, overflow_count = 0;
    for (unsigned i = 0; i < TEST_CTX_COUNT; ++i) {
        if (!engines[i]) return 2;
        if (engines[i]->queue_count || engines[i]->tag_mask) fresh = 0;
        for (unsigned j = 0; j < i; ++j) if (engines[i] == engines[j]) unique = 0;
        if (is_inline_engine(engines[i])) ++inline_count;
        else ++overflow_count;
    }
    check(unique, "all retained contexts own distinct engines");
    check(fresh, "new engines start with empty queues and tags");
    check(inline_count == SPU_MAX_CONTEXTS && overflow_count == 8u,
          "32 inline slots filled and 8 overflow contexts retained");
    for (unsigned i = 0; i < TEST_CTX_COUNT; ++i) engines[i]->tag_mask = 0x100 + i;
    int stable = 1, private_ok = 1, warm_locks = 0;
    for (unsigned i = 0; i < TEST_CTX_COUNT; ++i) {
        if (mfc_for(&contexts[i]) != engines[i]) stable = 0; /* warm this host */
        LONG before = locks;
        for (unsigned n = 0; n < 1000; ++n)
            if (mfc_for(&contexts[i]) != engines[i]) stable = 0;
        warm_locks += locks - before;
        if (engines[i]->tag_mask != 0x100 + i) private_ok = 0;
    }
    check(stable, "warm lookups preserve engine identity");
    check(private_ok, "queue and tag ownership stays private");
    check(warm_locks == 0, "warm lookups acquire no registry locks");

    /* Unrelated release bumps generation; all remaining inline owners refresh
     * lock-free via s_mfc_owners[] without taking s_mfc_claim_lock. */
    unsigned victim = TEST_CTX_COUNT;
    for (unsigned i = 0; i < TEST_CTX_COUNT; ++i) {
        if (!is_inline_engine(engines[i])) { victim = i; break; }
    }
    if (victim == TEST_CTX_COUNT) return 2;
    spu_mfc_release(&contexts[victim]);
    LONG before_gen = locks;
    int inline_refresh_ok = 1;
    for (unsigned i = 0; i < TEST_CTX_COUNT; ++i) {
        if (i == victim || !is_inline_engine(engines[i])) continue;
        if (mfc_for(&contexts[i]) != engines[i]) inline_refresh_ok = 0;
    }
    check(inline_refresh_ok && locks == before_gen,
          "generation refresh of all 32 inline owners acquires zero locks");

    /* Cross-thread release invalidates cached pointer and reuses fresh engine. */
    engines[victim] = mfc_for(&contexts[victim]);
    engines[victim]->tag_mask = 0x777;
    HANDLE releaser = CreateThread(NULL, 0, release_other_thread, &contexts[victim], 0, NULL);
    if (!releaser || WaitForSingleObject(releaser, 10000) != WAIT_OBJECT_0) return 2;
    CloseHandle(releaser);
    mfc_engine *reused = mfc_for(&contexts[victim]);
    check(reused->tag_mask == 0 && reused->queue_count == 0,
          "cross-thread release invalidates cached pointer and address reuse");
    reused->tag_mask = 0x800;

    /* Freeing an inline slot must not migrate an existing overflow owner. */
    unsigned inline_owner = TEST_CTX_COUNT, overflow_owner = TEST_CTX_COUNT;
    for (unsigned i = 0; i < TEST_CTX_COUNT; ++i) {
        if (i == victim) continue;
        if (is_inline_engine(engines[i]) && inline_owner == TEST_CTX_COUNT) inline_owner = i;
        if (!is_inline_engine(engines[i]) && overflow_owner == TEST_CTX_COUNT) overflow_owner = i;
    }
    if (inline_owner == TEST_CTX_COUNT || overflow_owner == TEST_CTX_COUNT) return 2;
    mfc_engine *overflow_engine = engines[overflow_owner];
    spu_mfc_release(&contexts[inline_owner]);
    check(mfc_for(&contexts[overflow_owner]) == overflow_engine &&
          overflow_engine->tag_mask == 0x100 + overflow_owner,
          "another released owner does not migrate a live overflow engine");

    (void)mfc_for(&contexts[0]);
    spu_mfc_forget_range((uintptr_t)&contexts[0], (uintptr_t)&contexts[1]);
    check(mfc_for(&contexts[0])->tag_mask == 0,
          "stopped-thread range cleanup invalidates cached address reuse");
    for (unsigned i = 0; i < TEST_CTX_COUNT; ++i) spu_mfc_release(&contexts[i]);
    int empty = 1;
    for (unsigned i = 0; i < SPU_MAX_CONTEXTS; ++i)
        if (s_mfc_owners[i] != NULL) empty = 0;
    check(empty && s_mfc_overflow == NULL, "all private engines released");
    printf("checks=%u failures=%u warm_locks=%d\n", checks, failures, warm_locks);
    return failures ? 1 : 0;
}
