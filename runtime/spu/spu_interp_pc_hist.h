/* spu_interp_pc_hist.h -- bounded histogram of the guest pcs that the
 * interpreter steps.
 *
 * SPU_INTERP_PC_HIST=1 turns it on; the default is off. A thread that
 * interprets claims one of SPU_PC_HIST_TABLES static tables: one count per
 * 16-byte line of the 256 KiB local store, plus the first distinct entry
 * pcs. Nothing is allocated and nothing grows. Threads past the table count
 * share the last table. spu_interp.c owns the tables: it counts one step
 * inside the interpreter loop and writes the tables with
 * spu_interp_pc_hist_write. */
#ifndef SPU_INTERP_PC_HIST_H
#define SPU_INTERP_PC_HIST_H

#include <stdint.h>

enum { SPU_PC_HIST_LINES = 0x40000u >> 4,   /* 16-byte lines of local store */
       SPU_PC_HIST_TABLES = 16,             /* threads with a table of their own */
       SPU_PC_HIST_TOP = 32,                /* lines per output line */
       SPU_PC_HIST_ENTRIES = 8 };           /* entry rows per table */

typedef struct {
    uint32_t line[SPU_PC_HIST_LINES];       /* steps per line; counts are modulo 2^32 */
    uint32_t entry_pc[SPU_PC_HIST_ENTRIES], entry_count[SPU_PC_HIST_ENTRIES];
} spu_pc_hist;

/* Count one interpreter step at guest address pc. The mask keeps the index
 * inside the table for every pc. */
static inline void spu_pc_hist_step(spu_pc_hist* h, uint32_t pc)
{
    h->line[(pc & 0x3FFF0u) >> 4]++;
}

/* Count one interpreter entry at guest address pc. The first rows hold the
 * first distinct pcs. The last row holds each pc that has no row left. */
static inline void spu_pc_hist_enter(spu_pc_hist* h, uint32_t pc)
{
    const unsigned last = SPU_PC_HIST_ENTRIES - 1;
    unsigned i;
    for (i = 0; i < last; i++) if (h->entry_pc[i] == pc) break;
    if (i == last)
        for (i = 0; i < last && h->entry_pc[i]; i++) {}
    h->entry_pc[i] = i < last ? pc : 0xFFFFFFFFu;
    h->entry_count[i]++;
}

/* Copy the max most counted lines into best as (line, count), most counted
 * first. Return the number of lines with a count. */
static inline unsigned spu_pc_hist_top(const spu_pc_hist* h, uint32_t (*best)[2], unsigned max)
{
    unsigned i, k, used = 0;
    for (i = 0; i < (unsigned)SPU_PC_HIST_LINES; i++) {
        uint32_t c = h->line[i];
        if (!c) continue;
        used++;
        for (k = used - 1 < max ? used - 1 : max; k > 0 && best[k - 1][1] < c; k--)
            if (k < max) { best[k][0] = best[k - 1][0]; best[k][1] = best[k - 1][1]; }
        if (k < max) { best[k][0] = i << 4; best[k][1] = c; }
    }
    return used;
}

#endif
