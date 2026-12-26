/* Internal private MFC ownership registry, including stopped-thread cleanup.
 * Compact owner pointers stay in four cache lines so generation refreshes
 * never stride across full mfc_engine structs or take the claim lock for the
 * first SPU_MAX_CONTEXTS live contexts. Overflow contexts still own private
 * engines until release. */
#ifndef SPU_MAX_CONTEXTS
#define SPU_MAX_CONTEXTS 32
#endif
#define SPU_MFC_SPLIT_OWNERS 1

#if defined(_MSC_VER) && !defined(__clang__)
#define SPU_MFC_ALIGN64 __declspec(align(64))
#else
#define SPU_MFC_ALIGN64 __attribute__((aligned(64)))
#endif

typedef struct {
    SPU_MFC_ALIGN64 mfc_engine mfc;
} spu_mfc_engine_slot;

static PVOID volatile      s_mfc_owners[SPU_MAX_CONTEXTS];
static spu_mfc_engine_slot s_mfc_engines[SPU_MAX_CONTEXTS];
static SRWLOCK             s_mfc_claim_lock = SRWLOCK_INIT;

typedef struct spu_mfc_overflow {
    spu_context* ctx;
    mfc_engine mfc;
    struct spu_mfc_overflow* next;
} spu_mfc_overflow;
static spu_mfc_overflow* s_mfc_overflow;

/* Release/range cleanup happens only after the affected SPU stops. A global
 * generation rejects TLS pointers after cross-thread release/address reuse. */
static volatile LONG64 s_mfc_generation = 1;
static SPU_THREAD_LOCAL struct {
    spu_context* ctx;
    mfc_engine* engine;
    LONG64 generation;
} s_mfc_cached;

static mfc_engine* mfc_remember(spu_context* ctx, mfc_engine* engine,
                                LONG64 generation)
{
    s_mfc_cached.ctx = ctx;
    s_mfc_cached.engine = engine;
    s_mfc_cached.generation = generation;
    return engine;
}

static mfc_engine* mfc_for(spu_context* ctx)
{
    LONG64 generation = ReadAcquire64(&s_mfc_generation);
    if (s_mfc_cached.ctx == ctx && s_mfc_cached.generation == generation)
        return s_mfc_cached.engine;
    for (int i = 0; i < SPU_MAX_CONTEXTS; i++)
        if (ReadPointerAcquire(&s_mfc_owners[i]) == ctx)
            return mfc_remember(ctx, &s_mfc_engines[i].mfc, generation);

    /* No inline slot yet: check overflow or claim a slot under the lock.
     * An existing overflow owner stays on its engine even when an inline
     * slot becomes free. */
    mfc_engine* e = NULL;
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    for (int i = 0; i < SPU_MAX_CONTEXTS && !e; i++)
        if (ReadPointerAcquire(&s_mfc_owners[i]) == ctx) e = &s_mfc_engines[i].mfc;
    for (spu_mfc_overflow* n = s_mfc_overflow; n && !e; n = n->next)
        if (n->ctx == ctx) e = &n->mfc;
    for (int i = 0; i < SPU_MAX_CONTEXTS && !e; i++) {
        if (ReadPointerAcquire(&s_mfc_owners[i]) != NULL) continue;
        mfc_engine_init(&s_mfc_engines[i].mfc);
        WritePointerRelease(&s_mfc_owners[i], ctx);
        e = &s_mfc_engines[i].mfc;
    }
    if (!e) {
        spu_mfc_overflow* n = (spu_mfc_overflow*)calloc(1, sizeof(*n));
        if (!n) {
            fprintf(stderr, "[SPU] cannot allocate private MFC engine for context %p\n", (void*)ctx);
            fflush(stderr);
            abort(); /* Shared fallback state would silently corrupt DMA completion. */
        }
        mfc_engine_init(&n->mfc);
        n->ctx = ctx;
        n->next = s_mfc_overflow;
        s_mfc_overflow = n;
        e = &n->mfc;
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
    return mfc_remember(ctx, e, generation);
}

void spu_mfc_release(spu_context* ctx)
{
    if (!ctx) return;
    spu_mfc_overflow* released = NULL;
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    InterlockedIncrement64(&s_mfc_generation);
    for (int i = 0; i < SPU_MAX_CONTEXTS; i++) {
        if (ReadPointerAcquire(&s_mfc_owners[i]) != ctx) continue;
        mfc_engine_destroy(&s_mfc_engines[i].mfc);
        WritePointerRelease(&s_mfc_owners[i], NULL);
        break;
    }
    for (spu_mfc_overflow** link = &s_mfc_overflow; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        released = *link;
        *link = released->next;
        break;
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
    if (released) {
        mfc_engine_destroy(&released->mfc);
        free(released);
    }
}

/* Exit safety net for contexts unwound off a departing thread's stack.
 * Pointer comparisons suffice: the abandoned context need not be readable. */
void spu_mfc_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_mfc_overflow* released = NULL;
    AcquireSRWLockExclusive(&s_mfc_claim_lock);
    InterlockedIncrement64(&s_mfc_generation);
    for (int i = 0; i < SPU_MAX_CONTEXTS; ++i) {
        uintptr_t owner = (uintptr_t)ReadPointerAcquire(&s_mfc_owners[i]);
        if (owner && owner >= lo && owner < hi) {
            mfc_engine_destroy(&s_mfc_engines[i].mfc);
            WritePointerRelease(&s_mfc_owners[i], NULL);
        }
    }
    for (spu_mfc_overflow** link = &s_mfc_overflow; *link;) {
        spu_mfc_overflow* slot = *link;
        uintptr_t owner = (uintptr_t)slot->ctx;
        if (owner >= lo && owner < hi) {
            *link = slot->next;
            slot->next = released;
            released = slot;
        } else {
            link = &slot->next;
        }
    }
    ReleaseSRWLockExclusive(&s_mfc_claim_lock);
    while (released) {
        spu_mfc_overflow* slot = released;
        released = slot->next;
        mfc_engine_destroy(&slot->mfc);
        free(slot);
    }
}
