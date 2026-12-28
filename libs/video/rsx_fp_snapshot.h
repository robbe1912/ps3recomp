/* Exact-byte snapshot reuse for native fragment-program recording.
 * Bound bytes/hash must come from one admitted valid program (seed zero).
 * A structurally recycled live address keeps the previously bound program;
 * inline-constant edits refresh it. No cross-draw live-memory cache is assumed.
 * The structural walk stops at `size`: the stored hash walked exactly the
 * bound copy's `size` bytes, so bytes past the compared extent decide nothing.
 */
#ifndef PS3RECOMP_RSX_FP_SNAPSHOT_H
#define PS3RECOMP_RSX_FP_SNAPSHOT_H
#include <string.h>
#include "rsx_fp_decompiler.h"
#include "rsx_bytes.h"
enum rsx_fp_snapshot_action {
    RSX_FP_SNAPSHOT_INVALID = -1,
    RSX_FP_SNAPSHOT_KEEP = 0,
    RSX_FP_SNAPSHOT_REFRESH = 1
};
/* Verdict of the last byte mismatch: the live bytes it judged and the snapshot
 * it judged them against. `bytes` is caller storage of `capacity` bytes; NULL
 * holds no memo. */
typedef struct rsx_fp_snapshot_memo {
    const u8* bound;
    u64 hash;
    u32 size;
    int verdict;
    u8* bytes;
} rsx_fp_snapshot_memo;
/* `memo` is optional. A mismatch repeats without the structural walk only when
 * every compared byte equals the memo's and the snapshot identity is the same:
 * the walk is a function of live[0..size) and that identity, so its verdict
 * holds. The full byte compare stays; guest memory can change at any time. */
static inline int rsx_fp_snapshot_check(const u8* live, const u8* bound,
                                       u32 size, u32 capacity, u64 hash,
                                       rsx_fp_snapshot_memo* memo)
{
    if (!live || !bound || !hash || !size || size > capacity)
        return RSX_FP_SNAPSHOT_INVALID;
    if (rsx_bytes_equal(live, bound, size))
        return RSX_FP_SNAPSHOT_KEEP;
    const int held = memo && memo->bytes && memo->bound == bound &&
                     memo->hash == hash && memo->size == size &&
                     rsx_bytes_equal(live, memo->bytes, size);
    if (held)
        return memo->verdict;
    const int verdict = rsx_fp_structural_hash(live, size, 0) == hash
        ? RSX_FP_SNAPSHOT_REFRESH : RSX_FP_SNAPSHOT_KEEP;
    if (memo && memo->bytes) {
        memcpy(memo->bytes, live, size);
        memo->bound = bound; memo->hash = hash; memo->size = size; memo->verdict = verdict;
    }
    return verdict;
}
#endif
