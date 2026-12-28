/* Read-only b0 snapshots at the replay bind boundary. No capture-path hook.
 * RSX_PRESENT_PROBE=1 keeps the first 8 post-GO frames and every 30th frame
 * thereafter, through 248 frames. 1:N:M:K selects N (1..16), M (1..120)
 * and K registers (4..32, default 20). Eight sparse frames follow N.
 * The table holds at most 32768 ranges. Its footer reports dropped ranges.
 * The first present after sampling writes the CSV. Exit is a fallback. The
 * draw hook does no file I/O or wait. The cached zero branch reads no
 * counter, plan clock, or draw data. frame is the present counter, the frame
 * column of frames.csv. win is the batch of the render_frame calls; rf is
 * the same count at the bind.
 *
 * Registers of a row (issue 561). A row holds registers that the vertex
 * program of the draw reads. It does not hold a fixed range from register 0.
 * The program store gives the reads. A walker decodes each instruction of the
 * executable slice of the program with the fields of rsx_vp_decompiler.c.
 * A direct read sets one bit of the mask of the program. An indexed read
 * (constant + address register) sets its base register.
 * - Program with an indexed read: the K registers from 4 below the lowest
 *   base. The range from the base is the palette. The 4 registers below it
 *   are the camera candidates. Limit: the address register holds a signed
 *   integer. A negative index reads below `base - 4`. The row does not hold
 *   that register.
 * - Program with direct reads only: its K lowest read registers.
 * - Program not found in the store: the K registers from the first register
 *   of the slot that is not zero.
 * The `regs` column lists the register of each float4 of `constants`. `k` is
 * their count. rsx_present_programs.csv holds one row per program: hash,
 * slot, instructions, exact flag, direct ranges and indexed bases. An
 * indexed item is `base:aR.c`: R is the address register (0 or 1) and c is
 * its component, as rsx_vp_decompiler.c reads them from D0.
 *
 * Threads. In the default configuration one thread runs the FIFO decode and
 * render_frame: the frame clock thread (frame_clock_iteration in src/main.cpp
 * calls cellGcm_rsx_process_fifo). The decode writes vp_ucode,
 * vp_ucode_bytes and vp_ucode_epoch (rsx_commands.c), and the bind reads
 * them here, in that order. The reader does not call
 * rsx_vp_program_extent_instrs: that function keeps static state for its
 * callers. The reader has its own buffers on its stack. A hash that equals
 * the hash of the row's program shows that the store held the whole program
 * at the read. The program cache is a direct-mapped table by vs_idx with
 * hash and epoch. A draw with a cached program costs one compare chain. A
 * new (vs_idx, hash, epoch) costs one scan of the store. Limit: MS_MAIN_SPLIT
 * and the native shadow pass add threads that decode or replay commands.
 * The header has no lock. A program whose bytes change between its capture
 * and this read has another identity: the scan does not find it, and the row
 * takes the fallback range.
 */
#ifndef RSX_PRESENT_PROBE_H
#define RSX_PRESENT_PROBE_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps3emu/plan_clock.h"

#define RSX_PRESENT_PROBE_ROWS 32768u
#define RSX_PRESENT_PROBE_K 32u
#define RSX_PRESENT_PROBE_CACHE 512u
#define RSX_PRESENT_PROBE_PROGRAMS 256u
#define RSX_PRESENT_PROBE_INDEXED 8u
#define RSX_PRESENT_PROBE_REGISTERS 512u
#define RSX_PRESENT_PROBE_INSTR 512u
#define RSX_PRESENT_PROBE_SLOTS 1024u
#ifndef RSX_PRESENT_PROBE_PRESENTS
#define RSX_PRESENT_PROBE_PRESENTS rsx_fps_stats_presents
#endif
#ifndef RSX_PRESENT_PROBE_PLAN
#define RSX_PRESENT_PROBE_PLAN motorstorm_plan_clock
#endif

typedef struct {
    unsigned long long frame, rf;
    unsigned int draw, segment, slot, program, vertices, indices;
    unsigned int target[8], upload[3];
    unsigned int k;
    unsigned short regs[RSX_PRESENT_PROBE_K];
    float constants[RSX_PRESENT_PROBE_K * 4];
} rsx_present_probe_row;

/* The constant reads of one vertex program. `direct` holds one bit per
 * register. An indexed read adds its base and its address register. */
typedef struct {
    unsigned int hash, vs, start, instrs, indexed_count, rows;
    int exact;
    unsigned int indexed_base[RSX_PRESENT_PROBE_INDEXED];
    unsigned char indexed_addr[RSX_PRESENT_PROBE_INDEXED];
    unsigned long long direct[RSX_PRESENT_PROBE_REGISTERS / 64];
    unsigned long long first;
    u64 epoch; /* The store epoch at the time of the scan. */
} rsx_present_probe_program;

typedef struct { int vs, table; unsigned int hash; u64 epoch; } rsx_present_probe_cached;

static int s_present_probe_on = -1;
static unsigned int s_present_probe_first = 8, s_present_probe_stride = 30, s_present_probe_k = 20;
static unsigned int s_present_probe_count, s_present_probe_dropped, s_present_probe_scans;
static unsigned int s_present_probe_program_count;
static unsigned long long s_present_probe_start;
static int s_present_probe_started;
static char s_present_probe_path[1024];
static char s_present_probe_programs_path[1024];
static rsx_present_probe_row s_present_probe_rows[RSX_PRESENT_PROBE_ROWS];
static rsx_present_probe_program s_present_probe_programs[RSX_PRESENT_PROBE_PROGRAMS];
static rsx_present_probe_cached s_present_probe_cache[RSX_PRESENT_PROBE_CACHE];

/* Sources that each opcode reads: bit 0 = src0, 1 = src1, 2 = src2. 0xFF: the
 * decompiler has no table for the opcode. Same values as rsx_vp_decompiler.c. */
static const unsigned char rsx_present_probe_vec_use[32] = {
    0, 1, 3, 5, 7, 3, 3, 3, 3, 3, 3, 3, 3, 1, 1, 1, 3, 0, 3, 3, 3, 0, 1, 0xFF, 0xFF, 1,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const unsigned char rsx_present_probe_sca_use[32] = {
    0, 4, 4, 4, 4, 4, 4, 4, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 4, 4, 4, 4, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

static inline u32 rsx_present_probe_word(const unsigned char* p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static inline unsigned int rsx_present_probe_hash(const unsigned char* p, unsigned int n)
{
    u32 h = 2166136261u;
    for (unsigned int i = 0; i < n; ++i) { h ^= p[i]; h *= 16777619u; }
    return h ? h : 1u;
}

static inline void rsx_present_probe_indexed(rsx_present_probe_program* program, unsigned int base,
                                             unsigned char addr)
{
    base &= RSX_PRESENT_PROBE_REGISTERS - 1u;
    for (unsigned int i = 0; i < program->indexed_count; ++i)
        if (program->indexed_base[i] == base && program->indexed_addr[i] == addr) return;
    if (program->indexed_count == RSX_PRESENT_PROBE_INDEXED) { program->exact = 0; return; }
    program->indexed_base[program->indexed_count] = base;
    program->indexed_addr[program->indexed_count] = addr;
    ++program->indexed_count;
}

/* The extent of the program at instruction 0 of `code`: the algorithm of
 * rsx_vp_program_extent_instrs with stack buffers. The replay thread must
 * not call that function: it keeps static state that the capture thread
 * uses. Returns the instruction count, 0 when there is none. */
static inline unsigned int rsx_present_probe_extent(const unsigned char* code, unsigned int max_bytes,
                                                    unsigned int start_slot)
{
    unsigned char seen[RSX_PRESENT_PROBE_INSTR];
    int work[RSX_PRESENT_PROBE_INSTR * 2];
    int sp = 0;
    unsigned int bound = max_bytes / 16u, reach = 0, first_end = 0, pc;
    if (!code || max_bytes < 16u) return 0;
    if (bound > RSX_PRESENT_PROBE_INSTR) bound = RSX_PRESENT_PROBE_INSTR;
    memset(seen, 0, sizeof seen);
    work[sp++] = 0;
    while (sp > 0) {
        pc = (unsigned int)work[--sp];
        while (pc < bound && !seen[pc]) {
            const unsigned char* in = code + pc * 16u;
            const u32 d0 = rsx_present_probe_word(in), d1 = rsx_present_probe_word(in + 4);
            const u32 d2 = rsx_present_probe_word(in + 8), d3 = rsx_present_probe_word(in + 12);
            const u32 sca_op = (d1 >> 27) & 0x1Fu;
            seen[pc] = 1;
            if (pc > reach) reach = pc;
            if (sca_op == 8u || sca_op == 9u || sca_op == 0xAu || sca_op == 0xBu || sca_op == 0xCu ||
                sca_op == 0x11u || sca_op == 0x12u) {
                unsigned int target = (((d0 >> 23) & 1u) << 9) | ((d2 & 0x3Fu) << 3) | ((d3 >> 29) & 7u);
                target = target >= start_slot ? target - start_slot : target;
                if (target < bound && !seen[target] && sp < (int)(sizeof work / sizeof work[0]))
                    work[sp++] = (int)target;
            }
            if (d3 & 1u) break;
            ++pc;
        }
    }
    for (pc = 0; pc < bound; ++pc)
        if (rsx_present_probe_word(code + pc * 16u + 12) & 1u) { first_end = pc + 1u; break; }
    if (reach + 1u > first_end) first_end = reach + 1u;
    return first_end > bound ? bound : first_end;
}

/* The constant reads of the program at instruction 0 of `code`. The live
 * path starts at instruction 0. END and an unconditional branch (BRA, CAL,
 * RET) stop the fall-through. A conditional branch also continues at its
 * target. `program` holds the reads and `exact`: 0 when an opcode has no
 * known source use. Returns the extent of the program. */
static inline unsigned int rsx_present_probe_usage(const unsigned char* code, unsigned int max_bytes,
                                                   unsigned int start_slot,
                                                   rsx_present_probe_program* program)
{
    unsigned char live[RSX_PRESENT_PROBE_INSTR];
    int work[RSX_PRESENT_PROBE_INSTR * 2];
    int sp = 0;
    const unsigned int extent = rsx_present_probe_extent(code, max_bytes, start_slot);
    unsigned int pc;
    if (!extent) return 0;
    memset(live, 0, extent);
    work[sp++] = 0;
    while (sp > 0) {
        pc = (unsigned int)work[--sp];
        while (pc < extent && !live[pc]) {
            const unsigned char* in = code + pc * 16u;
            const u32 d0 = rsx_present_probe_word(in), d1 = rsx_present_probe_word(in + 4);
            const u32 d2 = rsx_present_probe_word(in + 8), d3 = rsx_present_probe_word(in + 12);
            const u32 vec_op = (d1 >> 22) & 0x1Fu, sca_op = (d1 >> 27) & 0x1Fu;
            const u32 sources[3] = { ((d2 >> 23) & 0x1FFu) | ((d1 & 0xFFu) << 9), (d2 >> 6) & 0x1FFFFu,
                                     ((d3 >> 21) & 0x7FFu) | ((d2 & 0x3Fu) << 11) };
            u32 use = 0;
            live[pc] = 1;
            if (((d3 >> 13) & 0xFu) && vec_op)
                use |= rsx_present_probe_vec_use[vec_op] == 0xFF ? (program->exact = 0, 0u)
                                                                 : rsx_present_probe_vec_use[vec_op];
            if (((d3 >> 17) & 0xFu) && sca_op)
                use |= rsx_present_probe_sca_use[sca_op] == 0xFF ? (program->exact = 0, 0u)
                                                                 : rsx_present_probe_sca_use[sca_op];
            for (u32 i = 0; i < 3; ++i) {
                const u32 reg = (d1 >> 12) & 0x3FFu;
                if (!(use & (1u << i)) || (sources[i] & 3u) != 3u) continue;
                if (d3 & 2u)
                    rsx_present_probe_indexed(program, reg,
                                              (unsigned char)(((d0 >> 24) & 1u) | ((d0 & 3u) << 1)));
                else
                    program->direct[(reg & (RSX_PRESENT_PROBE_REGISTERS - 1u)) >> 6] |= 1ull << (reg & 63u);
            }
            if (sca_op == 8u || sca_op == 9u || sca_op == 0xAu || sca_op == 0xBu || sca_op == 0xCu ||
                sca_op == 0x11u || sca_op == 0x12u) {
                unsigned int target = (((d0 >> 23) & 1u) << 9) | ((d2 & 0x3Fu) << 3) | ((d3 >> 29) & 7u);
                target = target >= start_slot ? target - start_slot : target;
                if (target < extent && !live[target] && sp < (int)(sizeof work / sizeof work[0]))
                    work[sp++] = (int)target;
            }
            if ((d3 & 1u) || sca_op == 8u || sca_op == 0xAu || sca_op == 0xCu) break;
            ++pc;
        }
    }
    program->start = start_slot;
    program->instrs = extent;
    return extent;
}

/* Finds the program with identity `hash` in the store of the state. Fills
 * `program`. Returns 1 when the store holds it. The scan skips the range of
 * each known program. */
static inline int rsx_present_probe_find(const rsx_state* state, unsigned int hash,
                                         rsx_present_probe_program* program)
{
    unsigned int bound = state->vp_ucode_bytes / 16u, slot;
    if (bound > RSX_PRESENT_PROBE_SLOTS) bound = RSX_PRESENT_PROBE_SLOTS;
    ++s_present_probe_scans;
    for (slot = 0; slot < bound; ) {
        unsigned int skip = 0, i;
        for (i = 0; i < s_present_probe_program_count; ++i)
            /* An upload can change a program in place: a range counts as
             * known only in the store epoch of its scan. */
            if (slot >= s_present_probe_programs[i].start &&
                slot < s_present_probe_programs[i].start + s_present_probe_programs[i].instrs &&
                s_present_probe_programs[i].epoch == state->vp_ucode_epoch)
                skip = s_present_probe_programs[i].start + s_present_probe_programs[i].instrs - slot;
        if (skip) { slot += skip; continue; }
        memset(program, 0, sizeof *program);
        program->hash = hash;
        program->exact = 1;
        if (rsx_present_probe_usage(state->vp_ucode + slot * 16u, state->vp_ucode_bytes - slot * 16u, slot, program) &&
            rsx_present_probe_hash(state->vp_ucode + slot * 16u, program->instrs * 16u) == hash)
            return 1;
        ++slot;
    }
    return 0;
}

/* The constant reads of the program of `vs_idx`. One compare chain when the
 * cache holds it. NULL when the store does not hold the program. */
static inline rsx_present_probe_program* rsx_present_probe_program_of(int vs_idx, unsigned int hash)
{
    const rsx_state* state = s_d3d.current_rsx_state;
    const u64 epoch = state ? state->vp_ucode_epoch : 0;
    rsx_present_probe_cached* cached = &s_present_probe_cache[(unsigned int)vs_idx & (RSX_PRESENT_PROBE_CACHE - 1u)];
    rsx_present_probe_program found;
    unsigned int i;
    if (cached->vs == vs_idx && cached->hash == hash && cached->epoch == epoch)
        return cached->table >= 0 ? &s_present_probe_programs[cached->table] : NULL;
    cached->vs = vs_idx;
    cached->hash = hash;
    cached->epoch = epoch;
    cached->table = -1;
    for (i = 0; i < s_present_probe_program_count; ++i)
        if (s_present_probe_programs[i].hash == hash) { cached->table = (int)i; break; }
    if (cached->table >= 0) return &s_present_probe_programs[cached->table];
    if (!state || s_present_probe_program_count == RSX_PRESENT_PROBE_PROGRAMS ||
        !rsx_present_probe_find(state, hash, &found))
        return NULL;
    found.vs = (unsigned int)vs_idx;
    found.epoch = epoch;
    s_present_probe_programs[s_present_probe_program_count] = found;
    cached->table = (int)s_present_probe_program_count++;
    return &s_present_probe_programs[cached->table];
}

/* The registers of one row, by the rule in the header comment. `bytes` is
 * the constant bank of the slot. Returns their count. */
static inline unsigned int rsx_present_probe_select(const rsx_present_probe_program* program,
                                                    const unsigned char* bytes, unsigned int k,
                                                    unsigned short* regs)
{
    unsigned int n = 0, r, base = RSX_PRESENT_PROBE_REGISTERS;
    if (program && program->exact) {
        if (program->indexed_count) {
            for (r = 0; r < program->indexed_count; ++r)
                if (program->indexed_base[r] < base) base = program->indexed_base[r];
            for (r = base > 4u ? base - 4u : 0u; r < base && n < k; ++r) regs[n++] = (unsigned short)r;
            for (r = base; r < RSX_PRESENT_PROBE_REGISTERS && n < k; ++r) regs[n++] = (unsigned short)r;
        } else {
            for (r = 0; r < RSX_PRESENT_PROBE_REGISTERS && n < k; ++r)
                if (program->direct[r >> 6] & (1ull << (r & 63u))) regs[n++] = (unsigned short)r;
        }
    }
    if (!n) {
        unsigned int low = 0;
        while (low < RSX_PRESENT_PROBE_REGISTERS - 1u) {
            const float* value = (const float*)(bytes + low * 16u);
            if (value[0] || value[1] || value[2] || value[3]) break;
            ++low;
        }
        for (r = low; r < RSX_PRESENT_PROBE_REGISTERS && n < k; ++r) regs[n++] = (unsigned short)r;
    }
    return n;
}

static void rsx_present_probe_ranges(const rsx_present_probe_program* program, FILE* file)
{
    unsigned int r, low = RSX_PRESENT_PROBE_REGISTERS, count = 0;
    for (r = 0; r <= RSX_PRESENT_PROBE_REGISTERS; ++r) {
        const int set = r < RSX_PRESENT_PROBE_REGISTERS &&
                        (program->direct[r >> 6] & (1ull << (r & 63u))) != 0;
        if (set && low == RSX_PRESENT_PROBE_REGISTERS) low = r;
        if (!set && low != RSX_PRESENT_PROBE_REGISTERS) {
            fprintf(file, "%s%u", count ? "|" : "", low);
            if (r - 1u > low) fprintf(file, "-%u", r - 1u);
            ++count;
            low = RSX_PRESENT_PROBE_REGISTERS;
        }
    }
    if (!count) fputc('-', file);
}

static inline void rsx_present_probe_write(void)
{
    FILE* file;
    unsigned int i, j;
    if (!s_present_probe_path[0]) return;
    file = fopen(s_present_probe_path, "w");
    if (!file) { fprintf(stderr, "[rsx-present] error=open\n"); return; }
    fprintf(file, "frame,win,rf,draw,segment,slot,program,vertices,indices,address_hash,upload,target,k,regs,constants\n");
    for (i = 0; i < s_present_probe_count; ++i) {
        const rsx_present_probe_row* r = &s_present_probe_rows[i];
        fprintf(file, "%llu,%llu,%llu,%u,%u,%u,%08X,%u,%u,?,%u:%u:%u,",
            r->frame, r->rf, r->rf, r->draw, r->segment, r->slot, r->program,
            r->vertices, r->indices, r->upload[0], r->upload[1], r->upload[2]);
        for (j = 0; j < 8; ++j) fprintf(file, "%s%08X", j ? ":" : "", r->target[j]);
        fprintf(file, ",%u,", r->k);
        for (j = 0; j < r->k; ++j) fprintf(file, "%s%u", j ? ":" : "", (unsigned int)r->regs[j]);
        fputc(',', file);
        for (j = 0; j < r->k * 4u; ++j)
            fprintf(file, "%s%.9g", j ? ";" : "", (double)r->constants[j]);
        fputc('\n', file);
    }
    fprintf(file, "# rows=%u dropped=%u first=%u stride=%u k=%u range=%u programs=%u\n",
        s_present_probe_count, s_present_probe_dropped, s_present_probe_first,
        s_present_probe_stride, s_present_probe_k, s_present_probe_first + 8 * s_present_probe_stride,
        s_present_probe_program_count);
    if (fclose(file)) fprintf(stderr, "[rsx-present] error=write\n");
    else s_present_probe_path[0] = 0;
    if (!s_present_probe_programs_path[0]) return;
    file = fopen(s_present_probe_programs_path, "w");
    if (!file) { fprintf(stderr, "[rsx-present] error=open_programs\n"); return; }
    fprintf(file, "program,vs,instrs,start,exact,indexed,direct,first,rows\n");
    for (i = 0; i < s_present_probe_program_count; ++i) {
        const rsx_present_probe_program* p = &s_present_probe_programs[i];
        fprintf(file, "%08X,%u,%u,%u,%d,", p->hash, p->vs, p->instrs, p->start, p->exact);
        /* The pack holds the address register in bit 0 and the swizzle in
         * bits 1 and 2 (rsx_present_probe_usage, from D0). */
        for (j = 0; j < p->indexed_count; ++j)
            fprintf(file, "%s%u:a%u.%c", j ? "|" : "", p->indexed_base[j], p->indexed_addr[j] & 1u,
                    "xyzw"[(p->indexed_addr[j] >> 1) & 3u]);
        if (!p->indexed_count) fputc('-', file);
        fputc(',', file);
        rsx_present_probe_ranges(p, file);
        fprintf(file, ",%llu,%u\n", p->first, p->rows);
    }
    if (fclose(file)) fprintf(stderr, "[rsx-present] error=write_programs\n");
    s_present_probe_programs_path[0] = 0;
}

/* The launcher can terminate the guest without running atexit. Flush on the
 * replay thread after the sampling window closes, outside draw timing. The
 * backend calls this hook after Present, after the vertex cache arena switch
 * (vc_frame) of the same present. The hook reads no state that vc_frame
 * changes: it reads s_present_probe_on, s_present_probe_started and
 * s_present_probe_path here, then the rows, the counters, the program table
 * and the two paths in rsx_present_probe_write. vc_frame changes the vertex
 * cache only (s_vc_frame, s_vcst, s_vca, s_vca_active and its lookup sets).
 * No new thread and no new lock: the call stays on the replay thread. The
 * call stays guarded by RSX_PRESENT_PROBE_H and is off without
 * RSX_PRESENT_PROBE. After this position the flush runs after the chain
 * span stamp stamp_after_present_ms, so the chain record does not include
 * the flush time of the probe. */
static inline void rsx_present_probe_after_present(void)
{
    if (!s_present_probe_on && s_present_probe_started && s_present_probe_path[0])
        rsx_present_probe_write();
}

static inline int rsx_present_probe_configure(void)
{
    const char* text = getenv("RSX_PRESENT_PROBE");
    const char* csv;
    const char* slash;
    const char* back;
    size_t dir;
    char extra;
    s_present_probe_on = 0;
    if (!text || !*text || !strcmp(text, "0")) return 0;
    if (strcmp(text, "1") &&
        (sscanf(text, "1:%u:%u:%u%c", &s_present_probe_first, &s_present_probe_stride,
                &s_present_probe_k, &extra) != 3 || !s_present_probe_first || s_present_probe_first > 16 ||
         !s_present_probe_stride || s_present_probe_stride > 120 || s_present_probe_k < 4 ||
         s_present_probe_k > RSX_PRESENT_PROBE_K)) {
        fprintf(stderr, "[rsx-present] error=value expected=0,1,1:N:M:K\n");
        return 0;
    }
    csv = getenv("FPS_STATS_CSV");
    if (!csv || !*csv) { fprintf(stderr, "[rsx-present] error=FPS_STATS_CSV\n"); return 0; }
    slash = strrchr(csv, '/'); back = strrchr(csv, '\\');
    if (back && (!slash || back > slash)) slash = back;
    dir = slash ? (size_t)(slash - csv + 1) : 0;
    if (!dir || dir + sizeof "rsx_present_programs.csv" > sizeof s_present_probe_programs_path ||
        dir + sizeof "rsx_present.csv" > sizeof s_present_probe_path) {
        fprintf(stderr, "[rsx-present] error=path\n"); return 0;
    }
    memcpy(s_present_probe_path, csv, dir);
    memcpy(s_present_probe_path + dir, "rsx_present.csv", sizeof "rsx_present.csv");
    memcpy(s_present_probe_programs_path, csv, dir);
    memcpy(s_present_probe_programs_path + dir, "rsx_present_programs.csv", sizeof "rsx_present_programs.csv");
    if (atexit(rsx_present_probe_write)) { fprintf(stderr, "[rsx-present] error=atexit\n"); return 0; }
    return s_present_probe_on = 1;
}

static inline int rsx_present_probe_frame(unsigned long long* frame)
{
    struct plan_clock clock;
    unsigned long long age;
    if (RSX_PRESENT_PROBE_PLAN(&clock) || clock.race_tick < 0) return 0;
    *frame = RSX_PRESENT_PROBE_PRESENTS();
    if (!s_present_probe_started) { s_present_probe_started = 1; s_present_probe_start = *frame; }
    age = *frame - s_present_probe_start;
    if (age >= s_present_probe_first + 8ull * s_present_probe_stride) { s_present_probe_on = 0; return 0; }
    return age < s_present_probe_first || (age - s_present_probe_first + 1) % s_present_probe_stride == 0;
}

/* Expand only at the bind boundary. The header's storage and CSV writer
 * also compile in the isolated fixture without any D3D12 declarations.
 * The game thread fills the constant slot at draw capture. The replay thread
 * reads the slot and the program store here. */
#define rsx_present_probe_draw(record) do { \
    unsigned long long probe_frame; \
    if (!s_present_probe_on) break; \
    if (s_present_probe_on < 0 && !rsx_present_probe_configure()) break; \
    if (!rsx_present_probe_frame(&probe_frame)) break; \
    if (!s_d3d.vp_cb_mapped) break; \
    for (u32 probe_seg = 0; probe_seg <= (record)->seg_count; ++probe_seg) { \
        u32 probe_off, probe_buf, probe_verts; \
        const u32 probe_slot = vp_seg_cb_slot((record), probe_seg); \
        const unsigned char* probe_bytes; \
        rsx_present_probe_program* probe_program = 0; \
        rsx_present_probe_row* probe_row; \
        if (probe_slot >= MAX_DRAWS) continue; \
        if (s_present_probe_count == RSX_PRESENT_PROBE_ROWS) { \
            s_present_probe_dropped += (record)->seg_count + 1u - probe_seg; break; \
        } \
        vp_seg_at((record), probe_seg, &probe_off, &probe_buf, &probe_verts); \
        probe_row = &s_present_probe_rows[s_present_probe_count++]; \
        probe_row->frame = probe_frame; probe_row->rf = s_d3d.frame_count; \
        probe_row->draw = d; probe_row->segment = probe_seg; probe_row->slot = probe_slot; \
        if ((record)->vs_idx >= 0 && (record)->vs_idx < s_d3d.vp_vs_n) { \
            probe_row->program = s_d3d.vp_vs[(record)->vs_idx].hash; \
            probe_program = rsx_present_probe_program_of((record)->vs_idx, probe_row->program); \
        } else probe_row->program = 0; \
        probe_row->vertices = probe_verts; probe_row->indices = (record)->index_count; \
        probe_row->target[0] = (record)->rt_off; \
        for (u32 probe_t = 0; probe_t < 3; ++probe_t) probe_row->target[probe_t + 1] = (record)->rt_mrt[probe_t]; \
        probe_row->target[4] = (record)->zeta_off; probe_row->target[5] = (record)->rt_w; \
        probe_row->target[6] = (record)->rt_h; probe_row->target[7] = (record)->rt_fmt; \
        probe_row->upload[0] = probe_buf; probe_row->upload[1] = probe_off; probe_row->upload[2] = (record)->vb_stride; \
        probe_bytes = (const unsigned char*)s_d3d.vp_cb_mapped + \
            ((u64)s_d3d.vp_parity * MAX_DRAWS + probe_slot) * VP_CB_STRIDE; \
        probe_row->k = rsx_present_probe_select(probe_program, probe_bytes, s_present_probe_k, probe_row->regs); \
        for (u32 probe_r = 0; probe_r < probe_row->k; ++probe_r) \
            memcpy(probe_row->constants + probe_r * 4u, probe_bytes + probe_row->regs[probe_r] * 16u, 16u); \
        if (probe_program) { \
            if (!probe_program->rows) probe_program->first = probe_frame; \
            ++probe_program->rows; \
        } \
    } \
} while (0)
#endif
