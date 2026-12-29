/* The fault record of the FIFO walker (GCM_FIFO_FAULT, cellGcmSys.c
 * gcm_fifo_fault) prints the state of the PSO window. That state is in the
 * D3D12 backend. The walker unit does not link the backend: every game-free
 * fixture compiles the walker alone. So the record reads this hook, and the
 * backend sets the hook at its init. The hook writes its fields into text
 * (terminated, at most capacity bytes, each field as " name=value") and
 * returns the frame column of frames.csv. A hook of NULL leaves the fields
 * empty and the frame at 0.
 *
 * selectany: the two units hold one definition with external linkage, and a
 * unit that links alone still has the definition. Nothing else needs the
 * symbol. Windows only: the backend exists on Windows only. */
#ifndef RSX_FIFO_FAULT_H
#define RSX_FIFO_FAULT_H
#ifdef _WIN32
#include <stddef.h>
typedef unsigned long long (*rsx_fifo_fault_hook_fn)(char* text, size_t capacity);
__declspec(selectany) rsx_fifo_fault_hook_fn g_rsx_fifo_fault_hook = NULL;
#endif

/* Only the walker instantiates this bounded history. The FIFO lock protects
 * word samples. The history lock protects the other records. A dump holds
 * both locks in that order. Times and counters enter as arguments: these
 * helpers never read a clock or a renderer counter.
 *
 * A value that no guest function supplies prints "unavailable(<reason>)".
 * It never prints a zero that can be read as a measurement. */
#ifdef RSX_FIFO_FAULT_HISTORY
#include <stdint.h>
#include <stdio.h>
#define RSX_FIFO_BRANCH_LIMIT 16384u   /* first attempts: each prints once */
#define RSX_FIFO_BRANCH_TAIL 256u      /* latest attempts: every record prints them */
typedef struct {
    uint32_t io, word;
} rsx_fifo_word;
typedef struct {
    uint64_t time_us, guest_ref;
    uint32_t put, lr, kind, tid;      /* kind 1: a completed guest PUT request; tid: its guest thread */
} rsx_fifo_put;
typedef struct {
    uint64_t time_us;
    uint32_t kind, generation;
} rsx_fifo_flip;
typedef struct {
    uint64_t time_us;
    uint32_t context_ea, target_io, caller_lr;
} rsx_fifo_emit;
typedef struct {
    uint64_t time_us;
    uint32_t source, target, word, put, lr, published;
} rsx_fifo_branch;
typedef struct {
    rsx_fifo_branch branches[RSX_FIFO_BRANCH_LIMIT];
    rsx_fifo_branch tail[RSX_FIFO_BRANCH_TAIL];
    rsx_fifo_word words[32];
    rsx_fifo_put puts[8];
    rsx_fifo_flip flips[8];
    rsx_fifo_emit emits[8];
    uint32_t emit_count;
    struct { uint32_t tid, count; } timeouts[64];
    uint32_t branch_count, branch_dropped, word_count, put_count, flip_count;
    uint32_t timeout_count, timeout_overflow;
    uint32_t tail_count;              /* attempts that entered the tail ring */
    uint32_t printed;                 /* first attempts that earlier records printed */
    uint32_t guest_records;           /* records of the guest observers */
} rsx_fifo_history;

static inline void rsx_fifo_history_word(rsx_fifo_history* h, uint32_t io, uint32_t word)
{
    h->words[h->word_count++ % 32u] = (rsx_fifo_word){io, word};
}
static inline void rsx_fifo_history_put(rsx_fifo_history* h, uint32_t put,
                                        uint32_t lr, uint32_t kind, uint64_t now, uint64_t guest_ref,
                                        uint32_t tid)
{
    h->puts[h->put_count++ % 8u] = (rsx_fifo_put){now, guest_ref, put, lr, kind, tid};
    h->guest_records += kind == 1u;
}
/* The latest completed guest PUT request with this value: 1 with the LR and
 * the thread of its record, 0 when the ring of eight holds none. A walker
 * sample is not a publisher record. The caller holds the history lock. */
static inline int rsx_fifo_history_publisher(const rsx_fifo_history* h, uint32_t put,
                                             uint32_t* lr, uint32_t* tid)
{
    uint32_t count = h->put_count < 8u ? h->put_count : 8u;
    for (uint32_t i = 0; i < count; i++) {
        const rsx_fifo_put* p = &h->puts[(h->put_count - 1u - i) % 8u];
        if (p->kind == 1u && p->put == put) { *lr = p->lr; *tid = p->tid; return 1; }
    }
    return 0;
}
static inline void rsx_fifo_history_flip(rsx_fifo_history* h, uint32_t kind,
                                         uint32_t generation, uint64_t now)
{
    h->flips[h->flip_count++ % 8u] = (rsx_fifo_flip){now, kind, generation};
}
static inline void rsx_fifo_history_branch(rsx_fifo_history* h, uint32_t source,
        uint32_t target, uint32_t word, uint32_t put, uint64_t now)
{
    rsx_fifo_branch record = {now, source, target, word, put, 0, 0};
    uint32_t tid;
    if (rsx_fifo_history_publisher(h, put, &record.lr, &tid)) record.published = 1u;
    h->tail[h->tail_count++ % RSX_FIFO_BRANCH_TAIL] = record;
    if (h->branch_count == RSX_FIFO_BRANCH_LIMIT) { h->branch_dropped++; return; }
    h->branches[h->branch_count++] = record;
}
static inline void rsx_fifo_history_emit(rsx_fifo_history* h, uint32_t context_ea,
                                         uint32_t target_io, uint32_t lr, uint64_t now)
{
    h->emits[h->emit_count++ % 8u] = (rsx_fifo_emit){now, context_ea, target_io, lr};
    h->guest_records++;
}

static inline void rsx_fifo_history_timeout(rsx_fifo_history* h, uint32_t tid)
{
    h->timeout_count++;
    h->guest_records++;
    for (uint32_t i = 0; i < 64u; i++) {
        if (!h->timeouts[i].count || h->timeouts[i].tid == tid) {
            h->timeouts[i].tid = tid; h->timeouts[i].count++; return;
        }
    }
    h->timeout_overflow++;
}
static inline void rsx_fifo_history_line(const rsx_fifo_branch* b, uint32_t seq)
{
    char lr[64];
    if (b->published) snprintf(lr, sizeof lr, "put_lr=%08X", b->lr);
    else snprintf(lr, sizeof lr, "put_lr=unavailable(no-publisher-record)");
    fprintf(stderr, "[GCMBRANCH] seq=%u source=%08X target=%08X word=%08X put=%08X"
            " t_us=%llu %s publisher_match=%u\n", seq, b->source, b->target,
            b->word, b->put, (unsigned long long)b->time_us, lr, b->published);
}
/* The caller holds the FIFO lock and the history lock. The first attempts
 * print once, at the first record after them. The latest attempts print
 * again with every record, so a late fault shows the branches near it. */
static inline void rsx_fifo_history_dump(rsx_fifo_history* h)
{
    uint32_t count, total, shown, first = h->printed, kept = h->branch_count;
    fprintf(stderr, "[GCMHISTORY] branches=%u printed=%u dropped=%u tail=%u timeout_overflow=%u"
            " guest_records=%u\n", h->branch_count, kept - first, h->branch_dropped,
            h->tail_count < RSX_FIFO_BRANCH_TAIL ? h->tail_count : RSX_FIFO_BRANCH_TAIL,
            h->timeout_overflow, h->guest_records);
    for (uint32_t i = first; i < kept; i++) rsx_fifo_history_line(&h->branches[i], i);
    h->printed = kept;
    total = h->branch_count + h->branch_dropped;
    shown = h->tail_count < RSX_FIFO_BRANCH_TAIL ? h->tail_count : RSX_FIFO_BRANCH_TAIL;
    for (uint32_t i = 0; i < shown; i++) {
        uint32_t seq = total - shown + i;
        /* The first list of this record printed the range [first, kept). */
        if (seq < first || seq >= kept)
            rsx_fifo_history_line(&h->tail[(h->tail_count - shown + i) % RSX_FIFO_BRANCH_TAIL], seq);
    }
    count = h->word_count < 32u ? h->word_count : 32u;
    for (uint32_t i = count; i; i--) {
        const rsx_fifo_word* w = &h->words[(h->word_count - i) % 32u];
        fprintf(stderr, "[GCMWORD] io=%08X w=%08X\n", w->io, w->word);
    }
    count = h->put_count < 8u ? h->put_count : 8u;
    for (uint32_t i = count; i; i--) {
        const rsx_fifo_put* p = &h->puts[(h->put_count - i) % 8u];
        if (p->kind == 1u)
            fprintf(stderr, "[GCMPUT] put=%08X lr=%08X tid=%u kind=publisher-complete t_us=%llu guest_ref=%llu\n",
                    p->put, p->lr, p->tid, (unsigned long long)p->time_us, (unsigned long long)p->guest_ref);
        else
            fprintf(stderr, "[GCMPUT] put=%08X lr=unavailable(walker-sample) tid=unavailable(walker-sample)"
                    " kind=walker-sample t_us=%llu guest_ref=unavailable(walker-sample)\n",
                    p->put, (unsigned long long)p->time_us);
    }
    count = h->flip_count < 8u ? h->flip_count : 8u;
    for (uint32_t i = count; i; i--) {
        const rsx_fifo_flip* f = &h->flips[(h->flip_count - i) % 8u];
        fprintf(stderr, "[GCMFLIP] kind=%u generation=%u t_us=%llu\n",
                f->kind, f->generation, (unsigned long long)f->time_us);
    }
    count = h->emit_count < 8u ? h->emit_count : 8u;
    for (uint32_t i = count; i; i--) {
        const rsx_fifo_emit* e = &h->emits[(h->emit_count - i) % 8u];
        fprintf(stderr, "[GCMEMIT] t_us=%llu context_ea=%08X target_io=%08X caller_lr=%08X kind=jump_request\n",
                (unsigned long long)e->time_us, e->context_ea, e->target_io, e->caller_lr);
    }
    if (!h->guest_records) fprintf(stderr, "[GCMTIMEOUT] unavailable(no-guest-record)\n");
    for (uint32_t i = 0; i < 64u; i++)
        if (h->timeouts[i].count)
            fprintf(stderr, "[GCMTIMEOUT] guest_tid=%u count=%u\n",
                    h->timeouts[i].tid, h->timeouts[i].count);
}
#endif
#endif
