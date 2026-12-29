/* Exact byte compare without a call into the CRT.
 * The renderer thread limits the frame of MotorStorm. On the Deck each small
 * memcmp through the CRT costs about 60 ns before it moves a byte, and the
 * backend makes five such calls per recorded draw (texture memo, sampler memo,
 * fragment program snapshot). The loop below reads whole words, so the compiler
 * vectorizes it and no call remains. The result equals memcmp(a, b, n) == 0. */
#ifndef PS3RECOMP_RSX_BYTES_H
#define PS3RECOMP_RSX_BYTES_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* 1 when a[0..n) equals b[0..n). The range is read in blocks of 256 bytes.
 * A block has no exit inside, so its loop vectorizes. A block that differs
 * ends the compare, so a mismatch costs at most one block. */
static inline int rsx_bytes_equal(const void* a, const void* b, size_t n)
{
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    size_t i = 0;
    while (i + 256 <= n) {
        uint64_t block = 0;
        const size_t end = i + 256;
        for (; i < end; i += 8) {
            uint64_t wx, wy;
            memcpy(&wx, x + i, sizeof wx);
            memcpy(&wy, y + i, sizeof wy);
            block |= wx ^ wy;
        }
        if (block) return 0;
    }
    uint64_t diff = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t wx, wy;
        memcpy(&wx, x + i, sizeof wx);
        memcpy(&wy, y + i, sizeof wy);
        diff |= wx ^ wy;
    }
    for (; i < n; ++i) diff |= (uint64_t)(x[i] ^ y[i]);
    return diff == 0;
}
#endif
