/* Internal private MFC ownership registry, including stopped-thread cleanup. */
typedef struct spu_mfc_slot {
    spu_context* ctx;
    mfc_engine mfc;
    struct spu_mfc_slot* next;
} spu_mfc_slot;

static spu_mfc_slot* s_mfc_slots;
static SRWLOCK s_mfc_claim_lock = SRWLOCK_INIT;

/* SPU_PCSAMPLE=<secs>: every <secs>, print image and pc of every context
 * holding an MFC slot -- i.e. every live SPU that has done DMA. Answers
 * "which SPU task never returned, and where is it" without a debugger. */
static DWORD WINAPI spu_pcsample_thread(LPVOID p)
{
    const DWORD ms = (DWORD)(uintptr_t)p;
    for (;;) {
        Sleep(ms);
        int i = 0;
        AcquireSRWLockShared(&s_mfc_claim_lock);
        for (spu_mfc_slot* slot = s_mfc_slots; slot; slot = slot->next, i++) {
            spu_context* c = slot->ctx;
            if (c) fprintf(stderr, "[pcsample] slot=%d img=%d spu=0x%X pc=0x%05X lr=0x%05X"
                                   " r3=0x%08X r81=0x%08X r84=0x%X r13=0x%08X r14=0x%08X\n",
                           i, c->image_id, c->spu_id, (unsigned)(c->pc & SPU_LS_MASK),
                           (unsigned)(c->gpr[0]._u32[0] & SPU_LS_MASK), c->gpr[3]._u32[0],
                           c->gpr[81]._u32[0], c->gpr[84]._u32[0], c->gpr[13]._u32[0], c->gpr[14]._u32[0]);
        }
        ReleaseSRWLockShared(&s_mfc_claim_lock);
        fflush(stderr);
    }
}

/* Default-off memoization of the last virtual owner used by this host thread.
 * Engines remain registry-owned, not host-thread or physical-SPU-owned. A hit
 * borrows exactly the same pointer as the locked path; both require the owner
 * to stop before release/range cleanup. No context layout or memory is touched.
 *
 * Cleanup publishes a new generation before freeing any slot. A stale TLS
 * pointer is compared only after an acquire generation load and is never
 * dereferenced on mismatch. Other owners' cleanup conservatively drops hits.
 * Capture generations under the registry lock so a miss cannot bless an old
 * pointer with a generation published by concurrent cleanup. Saturation disables
 * hits permanently rather than permitting a generation-wrap ABA. */
static _Atomic(uint64_t) s_mfc_cache_generation = 1;
static SPU_TLS struct {
    spu_context* ctx;
    mfc_engine* engine;
    uint64_t generation;
} s_mfc_recent;
static int spu_mfc_cache_enabled(void)
{
    static atomic_int cached;
    int value = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!value) {
        const char* flag = getenv("SPU_MFC_LOOKUP_CACHE");
        value = flag && !strcmp(flag, "1") ? 2 : 1;
        atomic_store_explicit(&cached, value, memory_order_relaxed);
    }
    return value == 2;
}
static void spu_mfc_cache_remember(spu_context* ctx, mfc_engine* engine)
{
    /* Caller holds either registry lock; removal cannot interleave here. */
    s_mfc_recent.ctx = ctx;
    s_mfc_recent.engine = engine;
    s_mfc_recent.generation = atomic_load_explicit(&s_mfc_cache_generation, memory_order_relaxed);
}
static void spu_mfc_cache_invalidate(void)
{
    /* Caller holds the writer lock. Keep UINT64_MAX as a permanent slow mode. */
    uint64_t generation = atomic_load_explicit(&s_mfc_cache_generation, memory_order_relaxed);
    if (generation != UINT64_MAX)
        atomic_store_explicit(&s_mfc_cache_generation, generation + 1, memory_order_release);
}

static mfc_engine* mfc_for(spu_context* ctx)
{
    int cache_enabled = spu_mfc_cache_enabled();
    if (cache_enabled) {
        uint64_t generation = atomic_load_explicit(&s_mfc_cache_generation, memory_order_acquire);
        if (generation != UINT64_MAX && generation == s_mfc_recent.generation &&
            ctx == s_mfc_recent.ctx)
            return s_mfc_recent.engine;
    }
    /* Looked up once. mfc_for runs on every MFC channel access, and with
     * SPU_PCSAMPLE unset `started` never became 1, so every access paid a
     * getenv: a tenth of all samples in a Twisted Metal profile. */
    { static volatile LONG checked = 0;
      if (!checked && !InterlockedExchange(&checked, 1)) {
          const char* e = getenv("SPU_PCSAMPLE");
          if (e) CreateThread(NULL, 0, spu_pcsample_thread, (LPVOID)(uintptr_t)(atoi(e) * 1000), 0, NULL);
      } }
    AcquireSRWLockShared(&s_mfc_claim_lock);
    for (spu_mfc_slot* slot = s_mfc_slots; slot; slot = slot->next) {
        if (slot->ctx == ctx) {
            if (cache_enabled) spu_mfc_cache_remember(ctx, &slot->mfc);
            ReleaseSRWLockShared(&s_mfc_claim_lock);
            return &slot->mfc;
        }
    }
    ReleaseSRWLockShared(&s_mfc_claim_lock);

    /* A concurrent miss may publish while the read lock is released. Recheck
     * under the writer lock before creating this context's private engine. */
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (spu_mfc_slot* slot = s_mfc_slots; slot; slot = slot->next) {
        if (slot->ctx == ctx) {
            if (cache_enabled) spu_mfc_cache_remember(ctx, &slot->mfc);
            ReleaseSRWLockExclusive(&s_mfc_claim_lock);
            return &slot->mfc;
        }
    }
    spu_mfc_slot* slot = (spu_mfc_slot*)malloc(sizeof(*slot));
    if (!slot) {
        fprintf(stderr, "[SPU] cannot allocate private MFC engine for context %p\n", (void*)ctx);
        fflush(stderr);
        abort(); /* Shared fallback state would silently corrupt DMA completion. */
    }
    slot->ctx = ctx;
    mfc_engine_init(&slot->mfc);
    slot->next = s_mfc_slots;
    s_mfc_slots = slot;
    if (cache_enabled) spu_mfc_cache_remember(ctx, &slot->mfc);
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
    return &slot->mfc;
}

void spu_mfc_release(spu_context* ctx)
{
    if (!ctx) return;
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (spu_mfc_slot** link = &s_mfc_slots; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        spu_mfc_slot* slot = *link;
        *link = slot->next;
        spu_mfc_cache_invalidate();
        mfc_engine_destroy(&slot->mfc);
        free(slot);
        break;
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
}

/* Exit safety net for contexts unwound off a departing thread's stack.
 * Pointer comparisons suffice: the abandoned context need not be readable. */
void spu_mfc_forget_range(uintptr_t lo, uintptr_t hi)
{
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (spu_mfc_slot** link = &s_mfc_slots; *link;) {
        spu_mfc_slot* slot = *link;
        uintptr_t owner = (uintptr_t)slot->ctx;
        if (owner >= lo && owner < hi) {
            *link = slot->next;
            spu_mfc_cache_invalidate();
            mfc_engine_destroy(&slot->mfc);
            free(slot);
        } else {
            link = &slot->next;
        }
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
}
