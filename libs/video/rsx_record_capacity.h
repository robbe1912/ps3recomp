/* Runtime capacity of the D3D12 record batch: RSX_DRAWS=<n>.
 *
 * A batch holds n draw records. The record callback that meets a full batch
 * submits it in the middle of the FIFO drain (ensure_draw_record_capacity ->
 * submit_record_capacity -> render_frame). Each capacity drain costs one
 * batch submit while the drain continues (RecordPath REPORT.md 3.3). With the
 * default 2048 records a MotorStorm race frame fills the batch once per three
 * frames, and those drains are one third of all submissions.
 *
 * RSX_DRAWS raises the capacity of one process: a decimal power of two in
 * RSX_RECORD_CAPACITY_MIN..limit. Unset keeps the caller's default (the build
 * value RSX_MAX_DRAWS). Any other value is reported once and keeps the
 * default, like RSX_SUBMIT_DRAWS; the process continues.
 *
 * Static arrays that a record or a per-draw slot can index are sized by the
 * ceiling RSX_DRAWS_LIMIT (rsx_d3d12_backend.c); this value sizes the upload
 * heaps, the descriptor heap, the query heap and every loop over the records
 * of a batch. The value is fixed before the first allocation that uses it. */
#ifndef PS3RECOMP_RSX_RECORD_CAPACITY_H
#define PS3RECOMP_RSX_RECORD_CAPACITY_H
#include <stdint.h>
#include <stdio.h>
#include "rsx_env_once.h"

#define RSX_RECORD_CAPACITY_MIN 16u

/* Records a batch holds. The default until rsx_record_capacity_init runs. */
static uint32_t s_record_capacity;

/* 1 and *out = n for a decimal power of two in MIN..limit; 0 for any other
 * value, with *out unchanged. The loop stops above limit, so a long digit
 * string cannot wrap. */
static int rsx_record_capacity_parse(const char* value, uint32_t limit, uint32_t* out)
{
    uint32_t n = 0;
    const char* p = value;
    if (!value) return 0;
    while (*p >= '0' && *p <= '9' && n <= limit) n = n * 10u + (uint32_t)(*p++ - '0');
    if (p == value || *p || n < RSX_RECORD_CAPACITY_MIN || n > limit || (n & (n - 1u))) return 0;
    *out = n;
    return 1;
}

/* Backend init, before the resources that follow the capacity. Reads
 * RSX_DRAWS once. Silent when it is unset: the default path prints what it
 * printed before. */
static void rsx_record_capacity_init(uint32_t default_capacity, uint32_t limit)
{
    uint32_t n = 0;
    const char* value = rsx_env_once("RSX_DRAWS");
    s_record_capacity = default_capacity;
    if (rsx_record_capacity_parse(value, limit, &n)) {
        s_record_capacity = n;
        fprintf(stderr, "[D3D12] RSX_DRAWS=%u: %u records per batch before a capacity drain\n",
                (unsigned)n, (unsigned)n);
    } else if (value) {
        fprintf(stderr, "[D3D12] RSX_DRAWS must be a power of two in %u..%u, got '%s'; the capacity stays at %u\n",
                RSX_RECORD_CAPACITY_MIN, (unsigned)limit, value, (unsigned)default_capacity);
    }
}
#endif
