/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * An SPU that issues GETLLAR holds a reservation on a 128-byte line and then
 * spins, waiting for someone else to change it. On real hardware a store by
 * ANY other processor to that line kills the reservation and raises
 * SPU_EVENT_LR on the reserving SPU, which is how a parked SPURS idle service
 * learns that the PPU has posted work. Emulated, the two halves live on
 * different host threads with nothing between them, so the SPU half alone gets
 * PUTLLC right (it compares the line before committing) while the PPU half
 * never tells anyone it wrote. The service sleeps through the signal.
 *
 * This is the missing half. Every line an SPU reserves is marked in a bitmap;
 * the PPU store paths (runtime/ppu/ppu_memory.h and runtime/ppu/ppu_loader.cpp)
 * check the bitmap, and on a hit commit the store under the same lock-line lock
 * the SPU's GETLLAR/PUTLLC transaction takes, then notify. That does two things
 * at once: the store can no longer land inside a PUTLLC's compare/commit window
 * (where it would be silently reverted), and the reserving SPU gets its event.
 *
 * The bitmap check is a shift and a load against a global that stays zero until
 * an SPU actually reserves something, so a title that never runs SPU code pays
 * one predictable branch per store.
 */

#ifndef SPU_COHERENCY_H
#define SPU_COHERENCY_H

#include "spu_context.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SPU external event: lock-line reservation lost. */
#define SPU_EVENT_LR  0x400u

/* The lock-line lock. One process-wide spinlock serializing every lock-line
 * transaction, SPU and PPU alike: the SPU's GETLLAR snapshot and PUTLLC
 * compare-and-commit, and a PPU store or stwcx to a line some SPU has
 * reserved. The critical sections are two 128-byte memcpy and a memcmp. */
void spu_lockline_lock(void);
void spu_lockline_unlock(void);

/* Mark `ea`'s 128-byte line as SPU-reserved and remember `ctx` as a possible
 * reservation holder. Called from the SPU's GETLLAR with the lock held.
 *
 * Lines are marked and never unmarked. A line the SPURS kernel reserves is
 * reserved again microseconds later, so unmarking would buy nothing; a stale
 * mark costs one locked PPU store to a line the kernel owns anyway. */
void spu_coh_reserve(spu_context* ctx, uint32_t ea);

/* Clear the active reservation bit for `ctx` in the reservation directory.
 * Caller holds `spu_lockline_lock()`. */
void spu_coh_clear_resv(spu_context* ctx);

/* Optional page-table hook called with `ea >> 12` after a reservation is
 * recorded in `g_spu_coh_bitmap` and `g_spu_coh_armed` is set. */
typedef void (*spu_coh_mark_fn)(uint32_t page);
void spu_coh_set_mark_hook(spu_coh_mark_fn fn);

/* Is `addr`'s line marked? The PPU store fast path -- a range-free O(1) bitmap
 * lookup guarded by a global that is zero until the first GETLLAR. */
int spu_coh_is_reserved(uint32_t addr);

/* The reserved-line bitmap. One bit per 128-byte line of the 32-bit guest
 * address space, 4 MiB in total. A bit is set by `spu_coh_reserve` and is
 * never cleared. Bits are counted from the low end of each byte. */
#define SPU_COH_LINE_SHIFT  7                                  /* 128-byte lines */
#define SPU_COH_BITMAP_BYTES  (1u << ((32 - SPU_COH_LINE_SHIFT) - 3))   /* 4 MiB */
extern unsigned char g_spu_coh_bitmap[SPU_COH_BITMAP_BYTES];

/* Bitmap lookup only, with the arithmetic of `spu_coh_is_reserved`. Callers
 * test their own armed flag first: an unreserved title reads no bitmap byte. */
static inline int spu_coh_bitmap_test(uint32_t addr)
{
    uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (g_spu_coh_bitmap[line >> 3] >> (line & 7)) & 1u;
}
/* Exported (not static like the bitmap): the PPU store fast paths gate on it
 * INLINE -- one predicted compare against a global that stays zero until SPU
 * code takes its first line reservation -- instead of paying a call into this
 * file on every guest store. */
extern volatile int g_spu_coh_armed;

/* A store by the PPU landed on `ea`'s line. Raise SPU_EVENT_LR on every SPU
 * whose live reservation covers it, drop that reservation, and wake the host
 * thread in case it is parked in `rdch SPU_RdEventStat`.
 *
 * Expects the lock-line lock held, so that the store this is reporting and the
 * reservation state it clears are seen by an SPU's PUTLLC as one transaction. */
void spu_coh_notify_write(uint32_t ea);
/* Remove a context from the reserving set. MUST be called before a
 * transient (stack-allocated) spu_context goes out of scope. */
void spu_coh_unregister(spu_context* ctx);
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi);  /* thread exit */
/* As above, but leaves `self`'s own reservation alone: an SPU's own MFC
 * write does not cost it its reservation on hardware. */
void spu_coh_notify_write_except(uint32_t ea, const void* self);

/* Count of LR events delivered. A parked SPURS service that never wakes with
 * this at zero is a coherence miss; nonzero moves the question downstream. */
extern unsigned long g_spu_lr_raise;

/* ---- Blocking waits (issue 333). Windows builds park a host thread that waits
 * for the lock-line lock, for a cellSync mutex ticket or for a change of one guest
 * line after its spin budget: spu_lockline_lock and spu_coh_spin_backoff here,
 * cellSyncMutexLock in libs/sync/cellSync.c. Other hosts keep the spins. ---- */

/* Counters of the parks. */
typedef struct spu_coh_wait_stat {
    long long lock_waits;      /* parks of a waiter for the lock-line lock */
    long long lock_timeouts;   /* parks that ended by the safety timeout, not by a wake */
    long long lock_yields;     /* spin budgets that ended in a yield (SPU_LOCKLINE_WAIT=0) */
    long long lock_reentry;    /* spin budgets of a holder that took the lock again (a guest bug) */
    long long word_waits;      /* parks of a PPU thread that waits for a cellSync mutex ticket */
    long long word_timeouts;
    long long spin_waits;      /* parks of an SPU task thread that read one unchanged line again */
    long long spin_timeouts;
} spu_coh_wait_stat;
void spu_coh_wait_stat_get(spu_coh_wait_stat* out);

/* 1 unless SPU_LOCKLINE_WAIT=0: the lock-line lock and the cellSync mutex wait
 * park. 0 on hosts without WaitOnAddress. */
int spu_coh_wait_on(void);
/* 1 unless SPU_GETLLAR_WAIT=0: an SPU task thread that polls one line parks. */
int spu_coh_spin_wait_on(void);

/* Wait keys, 64 for all lines. A waiter: spu_coh_wait_gen(), spu_coh_wait_enter(),
 * re-read its condition, spu_coh_wait_key(), spu_coh_wait_leave(). A writer of a
 * line calls spu_coh_wake_line() after its write. spu_coherency.c has the order rules. */
uint32_t spu_coh_wait_gen(uint32_t ea);
void spu_coh_wait_enter(uint32_t ea);
void spu_coh_wait_leave(uint32_t ea);
/* Park until the generation of the key of the line differs from `gen`. Returns 1 when it does. */
int spu_coh_wait_key(uint32_t ea, uint32_t gen, unsigned ms, long long* timeouts);
/* Wake the parked waiters of the line of `ea` after a write to it. One plain load when nobody waits. */
void spu_coh_wake_word(uint32_t ea);

/* Unchanged reads of one line before an SPU task thread parks. */
#define SPU_COH_SPIN_STREAK 1024
/* Call after a GETLLAR copied `ls_line` and released the lock-line lock. An SPU task
 * thread parks here after it read the same unchanged line SPU_COH_SPIN_STREAK times
 * again, until a writer of the line wakes it. A SPURS policy module never parks. */
void spu_coh_spin_backoff(spu_context* ctx, uint32_t ea, const uint8_t* ls_line, const uint8_t* mem_line);

#ifdef __cplusplus
}
#endif

#endif /* SPU_COHERENCY_H */
