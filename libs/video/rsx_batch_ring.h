/* Batches in flight: which submitted batches the GPU has finished, and which
 * one has to finish before the next submission. No D3D12 here, so the rules
 * can be tested without a GPU (scripts/check_rsx_batch_ring.py).
 *
 * Batches have the numbers 1, 2, 3 and so on in the order of submission. With
 * a depth of n, at most n batches are in flight. One more batch is recorded
 * at the same time, so the upload buffers need n + 1 segments. Batch b uses
 * segment b % (n + 1) and the allocator and reference list b % RSX_BATCH_RING_MAX.
 *
 * Before batch b is submitted, batch b - n has to be complete. That one wait
 * also frees the segment of the batch that is recorded after b. */
#ifndef PS3RECOMP_RSX_BATCH_RING_H
#define PS3RECOMP_RSX_BATCH_RING_H
#include <stdint.h>

#define RSX_BATCH_RING_DEPTH_MAX 3u
#define RSX_BATCH_RING_MAX (RSX_BATCH_RING_DEPTH_MAX + 1u)

typedef struct rsx_batch_ring {
    uint32_t depth;       /* 1..RSX_BATCH_RING_DEPTH_MAX */
    uint64_t submitted;   /* the last submitted batch, 0 = none */
    uint64_t completed;   /* every batch up to this one is complete */
    uint64_t fence[RSX_BATCH_RING_MAX];   /* the fence value of batch b at b % MAX */
} rsx_batch_ring;

/* The value of RSX_BATCHES_IN_FLIGHT: 1..3, or 0 for anything else. */
static uint32_t rsx_batch_ring_parse(const char* text)
{
    if (!text || text[0] < '1' || text[0] > '0' + (int)RSX_BATCH_RING_DEPTH_MAX || text[1]) return 0;
    return (uint32_t)(text[0] - '0');
}
/* Upload segments. A depth of 1 keeps the two halves of the old path. */
static uint32_t rsx_batch_ring_segments(uint32_t depth) { return depth + 1u; }

/* Read the oldest timestamps before the next submission reuses their slot. */
static uint32_t rsx_batch_timestamp_slot(uint64_t submitted, uint32_t depth)
{
    return (uint32_t)(submitted % depth);
}

/* The batch that has to be complete before the next submission, 0 = none. */
static uint64_t rsx_batch_ring_required(const rsx_batch_ring* ring)
{
    return ring->submitted + 1u > ring->depth ? ring->submitted + 1u - ring->depth : 0u;
}
static uint64_t rsx_batch_ring_fence(const rsx_batch_ring* ring, uint64_t batch)
{
    return ring->fence[batch % RSX_BATCH_RING_MAX];
}
static int rsx_batch_ring_busy(const rsx_batch_ring* ring, uint64_t batch)
{
    return batch > ring->completed;
}
/* `reached` is the completed value of the fence. */
static void rsx_batch_ring_poll(rsx_batch_ring* ring, uint64_t reached)
{
    while (ring->completed < ring->submitted &&
           rsx_batch_ring_fence(ring, ring->completed + 1u) <= reached)
        ++ring->completed;
}
/* Records a submission. Returns 0, and changes nothing, when the ring is full
 * or the fence value does not rise. */
static int rsx_batch_ring_submit(rsx_batch_ring* ring, uint64_t fence)
{
    if (rsx_batch_ring_required(ring) > ring->completed) return 0;
    if (ring->submitted && fence <= rsx_batch_ring_fence(ring, ring->submitted)) return 0;
    ++ring->submitted;
    ring->fence[ring->submitted % RSX_BATCH_RING_MAX] = fence;
    return 1;
}
#endif
