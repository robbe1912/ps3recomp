/* rsx_deform_surface.inc -- CPU copy of a paint target that the game reads
 * back on the CPU (#346).
 *
 * MotorStorm paints wheel ruts into one 4096 x 4096 B8 surface (Mudpool: one
 * of 2048 x 2048 and two of 1024 x 1024) with two triangles per stamp and then reads single bytes of it on the CPU. Each read
 * is a GPU round trip. This file keeps level 0 of the surface in host memory,
 * replays the paint draws into it, and serves the reads from it.
 *
 * Every part is opt-in and off by default. The switches are read once:
 *   RSX_DEFORM_TARGETS=<hex offset>[,...]  RSX offsets of level 0 of the
 *                                          surfaces to own. Nothing is on
 *                                          without this list.
 *   RSX_DEFORM_CAPTURE=1                   section A: dump the first draws
 *                                          into the listed surfaces.
 *   RSX_DEFORM_CHAIN=1                     section A: also dump the 64
 *                                          records that follow in FIFO order.
 *   RSX_DEFORM_BUFFER=1                    section B: keep level 0 of the
 *                                          listed surfaces in guest memory.
 *   RSX_DEFORM_SHADOW=1                    section C: with the buffer, paint
 *                                          private copies and compare them
 *                                          with the GPU bytes.
 *   RSX_DEFORM_OP=<name>                   the pixel operation (section B).
 *   RSX_DEFORM_LOG=<frames>                one [DEFORM] line each n frames
 *                                          that paint; n compared frames and
 *                                          n [DEFORM_WHEEL] frames of the
 *                                          shadow mode (300).
 *
 * rsx_d3d12_backend.c includes this file after rsx_cpu_surface.inc. It uses
 * the record type D3D12DrawRecord, rsx_state, s_d3d, vm_base, the vertex
 * fetch and the two shader decompilers of the backend.
 */
#include <stdatomic.h>
#include "rsx_vp_decompiler.h"
#include "rsx_deform_surface.h"

#ifndef RSX_DEFORM_TARGETS_MAX
#define RSX_DEFORM_TARGETS_MAX 8u
#endif
/* Records per run: one clear and the first draws. A draw holds up to 100
 * stamps (800 vertices), so 64 records cover many frames of painting. */
#ifndef RSX_DEFORM_CAPTURE_MAX
#define RSX_DEFORM_CAPTURE_MAX 64u
#endif
/* Records of the chain: the passes that follow the first record of the dump. */
#ifndef RSX_DEFORM_CHAIN_MAX
#define RSX_DEFORM_CHAIN_MAX 64u
#endif
/* Upper bound of one fragment program in guest memory (VP_FP_UCODE_MAX). */
#define RSX_DEFORM_FP_UCODE_MAX 16384u

/* ---- the pixel operation of a paint draw (section B) --------------------
 * dest is the byte of the target, brush the byte of the brush texture and
 * colour the first colour value of the vertex, the intensity, from 0 to 1.
 * The result is 0..255. The names are the values of RSX_DEFORM_OP. */
static u8 deform_op_f32(u32 dest, u32 brush, float colour)
{
    u32 a = (u32)(colour * 255.0f + 0.5f);
    /* The program in double precision, without the half precision steps. */
    double value = ((double)brush / 255.0 - 0.25) * ((double)a / 255.0) + (double)dest / 255.0;
    if (value < 0.0) value = 0.0;
    if (value > 1.0) value = 1.0;
    return (u8)(value * 255.0 + 0.5);
}

/* float to half to float, round to nearest even: f16tof32(f32tof16(x)). */
static float deform_f16(float x)
{
    u32 bits, sign, exponent, mantissa, half, rest;
    int e;
    memcpy(&bits, &x, sizeof bits);
    sign = bits & 0x80000000u;
    exponent = (bits >> 23) & 0xFFu;
    mantissa = bits & 0x7FFFFFu;
    if (exponent == 0xFFu) return x;
    e = (int)exponent - 127 + 15;
    if (e >= 31) {
        bits = sign | 0x7F800000u;
        memcpy(&x, &bits, sizeof bits);
        return x;
    }
    if (e <= 0) {
        /* A half subnormal has the unit 2^-24. */
        if (e < -10) return sign ? -0.0f : 0.0f;
        u32 moved = mantissa | 0x800000u, shift = (u32)(14 - e);
        half = moved >> shift;
        rest = moved & ((1u << shift) - 1u);
        if (rest > (1u << (shift - 1)) || (rest == (1u << (shift - 1)) && (half & 1u))) half++;
        return (float)((double)half * 0.000000059604644775390625) * (sign ? -1.0f : 1.0f);
    }
    half = ((u32)e << 10) | (mantissa >> 13);
    rest = mantissa & 0x1FFFu;
    if (rest > 0x1000u || (rest == 0x1000u && (half & 1u))) half++;
    bits = sign | (((half >> 10) + 112u) << 23) | ((half & 0x3FFu) << 13);
    memcpy(&x, &bits, sizeof bits);
    return x;
}

/* The fragment program of the dump, in float steps:
 *   out = fp16(saturate(fp16(brush - 0.25) * colour.x + dest)).
 * Each float step rounds once: the product and the sum go through double,
 * so the compiler makes no fused multiply-add. The intensity is the byte of
 * the vertex. */
static u8 deform_op_fp16(u32 dest, u32 brush, float colour)
{
    u32 a = (u32)(colour * 255.0f + 0.5f);
    float h = deform_f16((float)((double)brush / 255.0 - 0.25));
    float product = (float)((double)h * ((double)a / 255.0));
    float value = (float)((double)product + (double)dest / 255.0);
    if (value < 0.0f) value = 0.0f;
    if (value > 1.0f) value = 1.0f;
    value = deform_f16(value);
    return (u8)(value * 255.0f + 0.5f);
}

/* The same program as a host shader runs it: the intensity and the
 * destination are the float values of the bytes, and the product and the sum
 * take one rounding (a fused multiply-add). */
static u8 deform_op_fused(u32 dest, u32 brush, float colour)
{
    float h = deform_f16((float)((double)brush / 255.0 - 0.25));
    float value = fmaf(h, colour, (float)dest / 255.0f);
    if (value < 0.0f) value = 0.0f;
    if (value > 1.0f) value = 1.0f;
    value = deform_f16(value);
    return (u8)(value * 255.0f + 0.5f);
}

typedef struct {
    const char* name;
    u8 (*fn)(u32 dest, u32 brush, float colour);
} RsxDeformOp;

static const RsxDeformOp s_deform_ops[] = {
    { "fp16",  deform_op_fp16 },
    { "fused", deform_op_fused },
    { "f32",   deform_op_f32 },
};
#define RSX_DEFORM_OP_COUNT ((int)(sizeof s_deform_ops / sizeof s_deform_ops[0]))

typedef struct {
    _Atomic int config_state;     /* -1 unread, 1 a thread reads it, 2 on, 0 off */
    int        any;               /* 1 when one switch is on                  */
    u32        offsets[RSX_DEFORM_TARGETS_MAX];
    int        n_offsets;
    int        capture;           /* RSX_DEFORM_CAPTURE=1                     */
    int        chain;             /* RSX_DEFORM_CHAIN=1 with the capture      */
    int        buffer;            /* RSX_DEFORM_BUFFER=1                      */
    int        shadow;            /* RSX_DEFORM_SHADOW=1 with the buffer      */
    int        op;                /* index into s_deform_ops                   */
    u64        log_frames;        /* frames between two [DEFORM] lines         */
    u64        log_frame;         /* frame of the last [DEFORM] line           */
    int        auto_find;         /* RSX_DEFORM_TARGETS lists auto             */
    int        n_fixed;           /* offsets of the text: auto keeps them      */
} RsxDeformConfig;

static RsxDeformConfig s_deform = { -1, 0, { 0 }, 0, 0, 0, 0, 0, 0, 300, 0, 0, 0 };

/* Comma separated hex offsets and the word auto. Returns the count of
 * offsets, at most RSX_DEFORM_TARGETS_MAX; *auto_find is 1 when the list
 * holds auto. */
static int deform_read_offsets(const char* list, u32* out, int* auto_find)
{
    int n = 0;
    const char* p = list;
    while (p && *p && n < (int)RSX_DEFORM_TARGETS_MAX) {
        if (strncmp(p, "auto", 4) == 0 && (p[4] == 0 || p[4] == ',' || p[4] == ' ')) {
            *auto_find = 1;
            p += 4;
            while (*p == ',' || *p == ' ') p++;
            continue;
        }
        char* end = NULL;
        unsigned long v = strtoul(p, &end, 16);
        if (end == p) break;
        out[n++] = (u32)v;
        p = end;
        while (*p == ',' || *p == ' ') p++;
    }
    return n;
}

/* 1 when the variable exists and is not "0". */
static int deform_switch(const char* name)
{
    const char* value = getenv(name);
    return value && *value && strcmp(value, "0") != 0;
}

/* RSX_DEFORM_DUMP=<frames>: the shadow mode writes the first n compared
 * frames with a difference to a file (section C). RSX_DEFORM_DUMP_MIN=<k>
 * (0) adds a condition: the largest difference of the frame is at least k.
 * A frame below the condition is not written and does not use the budget. */
static u64 s_deform_dump_frames;
static u32 s_deform_dump_min;        /* the condition of RSX_DEFORM_DUMP_MIN */
static FILE* s_deform_dump_file;
static u64 s_deform_dumped;          /* frames written to the dump */

static void deform_config_read(void)
{
    const char* targets = getenv("RSX_DEFORM_TARGETS");
    if (!targets || !*targets) return;
    s_deform.n_offsets = deform_read_offsets(targets, s_deform.offsets, &s_deform.auto_find);
    if (!s_deform.n_offsets && !s_deform.auto_find) return;
    s_deform.n_fixed = s_deform.n_offsets;
    s_deform.capture = deform_switch("RSX_DEFORM_CAPTURE");
    s_deform.chain = s_deform.capture && deform_switch("RSX_DEFORM_CHAIN");
    s_deform.buffer = deform_switch("RSX_DEFORM_BUFFER");
    s_deform.shadow = s_deform.buffer && deform_switch("RSX_DEFORM_SHADOW");
    const char* op = getenv("RSX_DEFORM_OP");
    if (op && *op) {
        s_deform.op = -1;
        for (int i = 0; i < RSX_DEFORM_OP_COUNT; i++)
            if (strcmp(op, s_deform_ops[i].name) == 0) s_deform.op = i;
        if (s_deform.op < 0) {
            fprintf(stderr, "[DEFORM] RSX_DEFORM_OP=%s is not a pixel operation;"
                            " %s is used\n", op, s_deform_ops[0].name);
            s_deform.op = 0;
        }
    }
    const char* log = getenv("RSX_DEFORM_LOG");
    if (log && *log) s_deform.log_frames = strtoull(log, NULL, 10);
    const char* dump = getenv("RSX_DEFORM_DUMP");
    if (dump && *dump) s_deform_dump_frames = strtoull(dump, NULL, 10);
    const char* dump_min = getenv("RSX_DEFORM_DUMP_MIN");
    if (dump_min && *dump_min) s_deform_dump_min = (u32)strtoul(dump_min, NULL, 10);
    s_deform.any = s_deform.capture || s_deform.buffer;
}

/* 1 when a switch is on. 0 when all are off, or while another thread reads
 * them: that call takes the GPU path, which is always correct. */
static int deform_on(void)
{
    int st = atomic_load_explicit(&s_deform.config_state, memory_order_acquire);
    if (st == -1) {
        int expected = -1;
        if (atomic_compare_exchange_strong_explicit(&s_deform.config_state, &expected, 1,
                                                    memory_order_acq_rel, memory_order_acquire)) {
            deform_config_read();
            st = s_deform.any ? 2 : 0;
            atomic_store_explicit(&s_deform.config_state, st, memory_order_release);
        } else {
            st = atomic_load_explicit(&s_deform.config_state, memory_order_acquire);
        }
    }
    return st == 2;
}

static int deform_listed(u32 offset)
{
    for (int i = 0; i < s_deform.n_offsets; i++)
        if (s_deform.offsets[i] == offset) return 1;
    return 0;
}

/* RSX_DEFORM_TARGETS=auto. Renderer thread, when a draw sets up its colour
 * target. A deformation level 0 is a square B8 target. Each track places it
 * at its own offset: one of 4096 x 4096 (00A80500 on the first festival race,
 * 00A7AF80 on Coyote Rage), or on Mudpool 00CAA180 with 2048 x 2048 and
 * 00AA1580 and 014B4900 with 1024 x 1024. The first set-up lists the offset,
 * before its first clear or paint, so the record starts with the surface.
 * Level 1 of a target is a square B8 target too, but it has the pitch of
 * level 0, two times its own size: it is not listed.
 * Returns 1 when the offset is listed now. A list that is full gives the
 * place of the target without a paint for the longest time; the offsets of
 * the text stay. */
static int deform_layout(u32 format, u32 pitch, u32 clip_w, u32 clip_h)
{
    return (format & 0x1Fu) == 0x09u && clip_w == clip_h && clip_w >= 1024u
        && !(clip_w & (clip_w - 1u)) && pitch == clip_w && pitch <= 4096u;
}

static int deform_slot_reuse(void);
static void deform_slot_used(int slot);

static int deform_note_target(u32 offset, u32 format, u32 pitch, u32 clip_w, u32 clip_h)
{
    if (!s_deform.auto_find || !offset) return 0;
    if (!deform_layout(format, pitch, clip_w, clip_h)) return 0;
    if (deform_listed(offset)) return 1;
    int n = s_deform.n_offsets;
    if (n >= (int)RSX_DEFORM_TARGETS_MAX) n = deform_slot_reuse();
    if (n < 0) {
        static int warned;
        if (!warned++)
            fprintf(stderr, "[DEFORM] auto: target list full (%u), offset %08X not listed\n",
                    (u32)RSX_DEFORM_TARGETS_MAX, offset);
        return 0;
    }
    s_deform.offsets[n] = offset;
    deform_slot_used(n);
    /* Other threads read n_offsets and then offsets[i] and the record of i,
     * whose sequence is 0 until the first paint: publish the offset first. */
    atomic_thread_fence(memory_order_release);
    if (n == s_deform.n_offsets) s_deform.n_offsets = n + 1;
    fprintf(stderr, "[DEFORM] auto: target %d at offset %08X, %ux%u\n", n, offset, clip_w, clip_h);
    return 1;
}

/* The backend calls it with the colour target of a draw. */
static void rsx_deform_note_target(u32 offset, u32 format, u32 pitch, u32 clip_w, u32 clip_h)
{
    if (deform_on()) (void)deform_note_target(offset, format, pitch, clip_w, clip_h);
}

/* ---------------------------------------------------------------------------
 * A. Capture: the inputs of the paint draws.
 *
 * RSX_DEFORM_CAPTURE=1 and RSX_DEFORM_TARGETS write one record per clear and
 * per draw whose colour target is a listed offset, up to RSX_DEFORM_CAPTURE_MAX
 * records, into rsx_deform_draws.txt. RSX_DEFORM_CHAIN=1 adds the next
 * RSX_DEFORM_CHAIN_MAX records in FIFO order whose colour target 0 is not a
 * listed offset, into rsx_deform_chain.txt. Those are the passes that follow
 * the paint, such as the mip chain. Both files go next to rsx_phases.csv, so
 * the capture needs the RSX_PHASE_CSV path. Each record holds the state words
 * the backend replays the draw with, the vertex stream, and the decompiled
 * programs. The shader text is printed once per program; later records name
 * the file and the record that holds it.
 */

enum { DEFORM_CAPTURE_DRAWS, DEFORM_CAPTURE_CHAIN, DEFORM_CAPTURE_FILES };
static const char* const s_deform_capture_name[DEFORM_CAPTURE_FILES] = { "draws", "chain" };
static const char* const s_deform_capture_path[DEFORM_CAPTURE_FILES] = {
    "rsx_deform_draws.txt", "rsx_deform_chain.txt"
};

typedef struct {
    FILE* file[DEFORM_CAPTURE_FILES];
    u32   count[DEFORM_CAPTURE_FILES]; /* records written per file            */
    u64   fifo;                        /* records the hook has seen           */
    u32   fp_seen[16];                 /* fp_addr of a printed fragment program */
    u8    fp_file[16];
    u32   fp_record[16];
    int   fp_n;
    u32   vp_seen[16];                 /* start slot of a printed vertex program */
    u8    vp_file[16];
    u32   vp_record[16];
    int   vp_n;
    int   chain_started;               /* the chain file was requested         */
} RsxDeformCapture;

static RsxDeformCapture s_deform_capture;

/* Opens one capture file next to rsx_phases.csv. Returns 0 when there is no
 * RSX_PHASE_CSV path or the file cannot be opened. */
static int deform_capture_open(int which)
{
    const char* phases = getenv("RSX_PHASE_CSV");
    const char* name = s_deform_capture_path[which];
    char path[1024];
    const char* slash = phases ? strrchr(phases, '\\') : NULL;
    const char* other = phases ? strrchr(phases, '/') : NULL;
    if (other && (!slash || other > slash)) slash = other;
    size_t dir = slash ? (size_t)(slash - phases) + 1 : 0;
    if (!phases || !*phases || dir + strlen(name) + 1 > sizeof path) {
        fprintf(stderr, "[DEFORM_CAPTURE] %s: stopped, needs the RSX_PHASE_CSV path\n",
                s_deform_capture_name[which]);
        return 0;
    }
    memcpy(path, phases, dir);
    memcpy(path + dir, name, strlen(name) + 1);
    s_deform_capture.file[which] = fopen(path, "wb");
    if (!s_deform_capture.file[which]) {
        fprintf(stderr, "[DEFORM_CAPTURE] %s: stopped, cannot open %s\n",
                s_deform_capture_name[which], path);
        return 0;
    }
    fprintf(stderr, "[DEFORM_CAPTURE] %s: open %s\n", s_deform_capture_name[which], path);
    return 1;
}

/* Index k of the guest index array. Same decode as read_guest_index. */
static u32 deform_guest_index(const rsx_state* st, u32 k)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    int local = ((st->index_array_dma & 0xF) == 0);
    const u8* p = vm_base + cellGcmResolveLocated(local, st->index_array_offset);
    if (((st->index_array_dma >> 4) & 0xF) == 1) {
        p += (u64)k * 2;
        return ((u32)p[0] << 8) | p[1];
    }
    p += (u64)k * 4;
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static void deform_capture_hex(FILE* f, const u8* p, u32 n)
{
    for (u32 i = 0; i < n; i++) fprintf(f, "%02X", p[i]);
}

static void deform_capture_vertex_bytes(FILE* f, const rsx_state* st, const int* arrays,
                                        int na, u32 vi)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    for (int j = 0; j < na; j++) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[arrays[j]];
        int main_memory = (a->offset & 0x80000000u) ? 0 : 1;
        u32 vm = cellGcmResolveLocated(main_memory,
                                       (a->offset & 0x7FFFFFFFu) + vi * a->stride);
        fprintf(f, " bytes[%d]=@0x%08X:", arrays[j], vm);
        deform_capture_hex(f, vm_base + vm, 64);
    }
    fprintf(f, "\n");
}

/* The vertex stream of the draw: the declarations, then the first vertices.
 * Every enabled array is decoded with the fetch of the backend. */
static void deform_capture_stream(FILE* f, const rsx_state* st, u32 first, u32 count,
                                  int indexed)
{
    int arrays[16], na = 0;
    for (int i = 0; i < 16; i++)
        if (st->vertex_attribs[i].enabled && st->vertex_attribs[i].stride)
            arrays[na++] = i;
    fprintf(f, " stream input_mask=0x%X output_mask=0x%X frequency_divider_op=0x%X"
               " index_array_offset=0x%08X index_array_dma=0x%X arrays=%d\n",
            st->vertex_attrib_input_mask, st->vertex_attrib_output_mask,
            st->frequency_divider_op, st->index_array_offset, st->index_array_dma, na);
    for (int i = 0; i < 16; i++) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        fprintf(f, " attr[%d] enabled=%d size=%u type=%u stride=%u offset=0x%08X"
                   " format=0x%08X frequency=%u constant=%g,%g,%g,%g\n",
                i, a->enabled, a->size, a->type, a->stride, a->offset, a->format,
                a->frequency, st->vertex_data4f[i][0], st->vertex_data4f[i][1],
                st->vertex_data4f[i][2], st->vertex_data4f[i][3]);
    }
    u32 nv = count < 16u ? count : 16u;
    for (u32 k = 0; k < nv; k++) {
        u32 vi = indexed ? deform_guest_index(st, first + k) : first + k;
        fprintf(f, " v%u index=%u", k, vi);
        for (int j = 0; j < na; j++) {
            float v[4];
            rsx_fetch_attrib(st, arrays[j], vi, v);
            fprintf(f, " a%d=%g,%g,%g,%g", arrays[j], v[0], v[1], v[2], v[3]);
        }
        fprintf(f, "\n");
        if (k < 6u) deform_capture_vertex_bytes(f, st, arrays, na, vi);
    }
}

/* Print a program once per identity. Later records name the file and the
 * record that holds the text. */
static void deform_capture_programs(int which, FILE* f, const D3D12DrawRecord* dr,
                                    const rsx_state* st)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    static char text[262144];
    /* Fragment program: the guest address names it. The low two bits of
     * SET_SHADER_PROGRAM are the location + 1 (1 = local memory). */
    if (dr->fp_addr) {
        int seen = -1;
        for (int i = 0; i < s_deform_capture.fp_n; i++)
            if (s_deform_capture.fp_seen[i] == dr->fp_addr) seen = i;
        if (seen < 0) {
            u32 vm = cellGcmResolveLocated((dr->fp_addr & 0x3u) == 1, dr->fp_addr & ~0x3u);
            const u8* ucode = vm_base + vm;
            u32 size = rsx_fp_program_size(ucode, RSX_DEFORM_FP_UCODE_MAX);
            int n = rsx_fp_decompile(ucode, RSX_DEFORM_FP_UCODE_MAX, st->shader_control,
                                     text, (u32)sizeof text);
            fprintf(f, " fp_text=%s:record=%u fp_vm=0x%08X fp_ucode_bytes=%u"
                       " fp_instrs=%d\n fp_ucode=", s_deform_capture_name[which],
                    s_deform_capture.count[which], vm, size, n);
            for (u32 b = 0; b + 4 <= size; b += 4)
                fprintf(f, " %02X%02X%02X%02X", ucode[b], ucode[b + 1], ucode[b + 2],
                        ucode[b + 3]);
            fprintf(f, "\nFP_HLSL_BEGIN\n%s\nFP_HLSL_END\n", n > 0 ? text : "");
            if (s_deform_capture.fp_n < 16) {
                s_deform_capture.fp_seen[s_deform_capture.fp_n] = dr->fp_addr;
                s_deform_capture.fp_file[s_deform_capture.fp_n] = (u8)which;
                s_deform_capture.fp_record[s_deform_capture.fp_n] = s_deform_capture.count[which];
                s_deform_capture.fp_n++;
            }
        } else {
            fprintf(f, " fp_text=%s:record=%u\n", s_deform_capture_name[s_deform_capture.fp_file[seen]],
                    s_deform_capture.fp_record[seen]);
        }
    }
    /* Vertex program: from the start slot SET_TRANSFORM_PROGRAM_START names
     * through the end of the store. The selected program comes first. */
    if (st->vp_ucode_bytes >= 16u) {
        u32 start = st->transform_program_start * 16u;
        int seen = -1;
        if (start >= st->vp_ucode_bytes) start = 0;
        for (int i = 0; i < s_deform_capture.vp_n; i++)
            if (s_deform_capture.vp_seen[i] == start) seen = i;
        if (seen < 0) {
            rsx_vp_set_branch_base(start / 16u);
            int n = rsx_vp_decompile(st->vp_ucode + start, st->vp_ucode_bytes - start,
                                     text, (u32)sizeof text);
            fprintf(f, " vp_text=%s:record=%u vp_start_slot=%u vp_store_bytes=%u"
                       " vp_instrs=%d vp_vs_idx=%d\nVP_HLSL_BEGIN\n%s\nVP_HLSL_END\n",
                    s_deform_capture_name[which], s_deform_capture.count[which],
                    start / 16u, st->vp_ucode_bytes, n, dr->vs_idx, n > 0 ? text : "");
            if (s_deform_capture.vp_n < 16) {
                s_deform_capture.vp_seen[s_deform_capture.vp_n] = start;
                s_deform_capture.vp_file[s_deform_capture.vp_n] = (u8)which;
                s_deform_capture.vp_record[s_deform_capture.vp_n] = s_deform_capture.count[which];
                s_deform_capture.vp_n++;
            }
        } else {
            fprintf(f, " vp_text=%s:record=%u vp_start_slot=%u vp_vs_idx=%d\n",
                    s_deform_capture_name[s_deform_capture.vp_file[seen]],
                    s_deform_capture.vp_record[seen], start / 16u, dr->vs_idx);
        }
    }
}

static void deform_capture_record(int which, const D3D12DrawRecord* dr, const rsx_state* st,
                                  u32 first, u32 count, int indexed)
{
    FILE* f = s_deform_capture.file[which];
    u32 index = ++s_deform_capture.count[which];
    fprintf(f, "[DEFORM_CAPTURE] file=%s record=%u frame=%llu fifo=%llu kind=%s\n",
            s_deform_capture_name[which], index, (unsigned long long)s_d3d.frame_count,
            (unsigned long long)s_deform_capture.fifo, dr->is_clear ? "clear" : "draw");
    fprintf(f, " target rt=0x%08X rt_mrt=0x%08X,0x%08X,0x%08X rt_wh=%u,%u rt_fmt=0x%X"
               " zeta=0x%08X\n",
            dr->rt_off, dr->rt_mrt[0], dr->rt_mrt[1], dr->rt_mrt[2], dr->rt_w, dr->rt_h,
            dr->rt_fmt, st->surface_zeta_offset);
    fprintf(f, " surface format=0x%X color_target=0x%X clip_xy=%u,%u clip_wh=%u,%u\n",
            st->surface_format, st->color_target, st->surface_clip_x, st->surface_clip_y,
            st->surface_clip_w, st->surface_clip_h);
    fprintf(f, " color_offset=0x%08X,0x%08X,0x%08X,0x%08X"
               " color_pitch=0x%X,0x%X,0x%X,0x%X color_dma=0x%X,0x%X,0x%X,0x%X\n",
            st->surface_color_offset[0], st->surface_color_offset[1],
            st->surface_color_offset[2], st->surface_color_offset[3],
            st->surface_color_pitch[0], st->surface_color_pitch[1],
            st->surface_color_pitch[2], st->surface_color_pitch[3],
            st->surface_color_dma[0], st->surface_color_dma[1], st->surface_color_dma[2],
            st->surface_color_dma[3]);
    fprintf(f, " zeta_offset=0x%08X zeta_pitch=0x%X clear_color=0x%08X"
               " clear_zs=0x%08X\n",
            st->surface_zeta_offset, st->surface_zeta_pitch, st->color_clear_value,
            st->zstencil_clear_value);
    fprintf(f, " viewport_xywh=%u,%u,%u,%u viewport_offset=%g,%g,%g,%g"
               " viewport_scale=%g,%g,%g,%g clip_minmax=%g,%g\n",
            st->viewport_x, st->viewport_y, st->viewport_w, st->viewport_h,
            st->viewport_offset[0], st->viewport_offset[1], st->viewport_offset[2],
            st->viewport_offset[3], st->viewport_scale[0], st->viewport_scale[1],
            st->viewport_scale[2], st->viewport_scale[3], st->clip_min, st->clip_max);
    fprintf(f, " scissor_xywh=%u,%u,%u,%u\n",
            st->scissor_x, st->scissor_y, st->scissor_w, st->scissor_h);
    fprintf(f, " blend enable=%d enable_mrt=0x%X sfactor=0x%X dfactor=0x%X equation=0x%X"
               " color=0x%08X record_enable=%d record_key=0x%X\n",
            st->blend_enable, st->blend_enable_mrt, st->blend_sfactor, st->blend_dfactor,
            st->blend_equation, st->blend_color, dr->blend, dr->blend_key);
    fprintf(f, " depth test_enable=%d func=0x%X mask=%d\n",
            st->depth_test_enable, st->depth_func, st->depth_mask);
    fprintf(f, " stencil test_enable=%d func=0x%X ref=0x%X mask=0x%X op_fail=0x%X"
               " op_zfail=0x%X op_zpass=0x%X\n",
            st->stencil_test_enable, st->stencil_func, st->stencil_ref, st->stencil_mask,
            st->stencil_op_fail, st->stencil_op_zfail, st->stencil_op_zpass);
    fprintf(f, " color write mask=0x%X mask_mrt=0x%X record_cmask=0x%X"
               " alpha test_enable=%d func=0x%X ref=0x%X\n",
            st->color_mask, st->color_mask_mrt, dr->cmask, st->alpha_test_enable,
            st->alpha_func, st->alpha_ref);
    /* One line with the targets and the bound units. */
    fprintf(f, " rt0..3=0x%08X,0x%08X,0x%08X,0x%08X pitch0=0x%X pitch1=0x%X"
               " clip=%ux%u format=0x%X tex=",
            st->surface_color_offset[0], st->surface_color_offset[1],
            st->surface_color_offset[2], st->surface_color_offset[3],
            st->surface_color_pitch[0], st->surface_color_pitch[1],
            st->surface_clip_w, st->surface_clip_h, st->surface_format);
    for (int u = 0; u < 16; u++)
        fprintf(f, "%s0x%08X", u ? "," : "", st->textures[u].offset);
    fprintf(f, "\n");
    for (int u = 0; u < 16; u++) {
        const rsx_texture_state* t = &st->textures[u];
        if (!(t->format | t->offset)) continue;
        fprintf(f, " tex[%d] offset=0x%08X format=0x%08X pitch=0x%X image_rect=0x%08X"
                   " wh=%u,%u address=0x%08X filter=0x%08X control0=0x%08X control1=0x%08X"
                   " control3=0x%08X border=0x%08X\n",
                u, t->offset, t->format, t->control3 & 0xFFFFFu, t->image_rect,
                (t->image_rect >> 16) & 0xFFFFu, t->image_rect & 0xFFFFu, t->address,
                t->filter, t->control0, t->control1, t->control3, t->border_color);
    }
    if (dr->is_clear) {
        fprintf(f, " clear color=%g,%g,%g,%g\n",
                dr->cc[0], dr->cc[1], dr->cc[2], dr->cc[3]);
        fflush(f);
        return;
    }
    fprintf(f, " draw primitive_type=%u record_topology=%u record_vertex_count=%u"
               " indexed=%d first=%u count=%u\n",
            st->primitive_type, dr->topology, dr->vertex_count, indexed, first, count);
    deform_capture_stream(f, st, first, count, indexed);
    deform_capture_programs(which, f, dr, st);
    fflush(f);
}

/* ---------------------------------------------------------------------------
 * B. The CPU buffer of a paint target.
 *
 * RSX_DEFORM_BUFFER=1 with RSX_DEFORM_TARGETS keeps level 0 of each listed
 * surface in guest memory. When the renderer records a clear or a draw into
 * a listed offset, the hook at the end of this file paints it there. The CPU
 * reads then take their bytes from guest memory: no copy of the surface, and
 * no wait for a recorded draw. The GPU keeps the paint draws, because the
 * shaders sample the surface on the GPU.
 *
 * The painter obeys the programs and the state words of the dump of run C1
 * (section A; 64 draws into 00A80500, all with the same two programs):
 *   vertex program   position.xy = attr 0; position.zw = constant 467.xy;
 *                    texcoord0.xy = attr 8 (the brush); colour.x = attr 3.x;
 *                    texcoord0.zw = the target at the pixel itself.
 *                    [INFERENCE] constant 467.y is 1 and 467.z is 0.5: the
 *                    dump has no constants.
 *   stream           stride 20: attr 0 two floats, attr 8 two floats,
 *                    attr 3 four normalized bytes.
 *   primitives       triangles, six per stamp: (p0, p1, p2) and (p0, p2, p3).
 *                    A stamp with equal positions, or positions that are not
 *                    finite, covers no pixel. The dump has many of both.
 *   viewport         the guest rect (0, 0, 4096, 4096). The backend uses the
 *                    guest rect when it fits the target, else the full target.
 *   fragment program out = fp16(saturate(fp16(brush - 0.25) * colour.x + dest)).
 *                    dest is blue of tex[0] (the target) at the pixel, brush
 *                    is blue of tex[1]. The target is B8 and stores blue.
 *   blend, depth test, stencil test, alpha test: off. Colour mask: all.
 *   samplers         the decode of the backend (rsx_d3d12_guest_sampler.h):
 *                    address 1 wrap, 2 mirror, 3 clamp, 4 border, 6 mirror
 *                    once; filter bits 18:16 min, 1 nearest, 2 linear. The
 *                    dump: tex[0] nearest; the path brush (32 x 1) nearest;
 *                    the 2D brush (32 x 32) linear.
 *   clear            byte = blue of the clear colour.
 *   mip pass         8 quads. Level k is tex[0] of the record, sampled at
 *                    the texel centres of the target with a linear filter:
 *                    each texel of level k is the mean of a 2 x 2 block of
 *                    level k - 1. The CPU holds row 0 of level 1 only.
 *
 * RSX_DEFORM_SHADOW=1 with RSX_DEFORM_BUFFER=1 paints into private copies,
 * one per pixel operation. The readback path stays, the game reads the GPU
 * bytes, and section C compares the copies with the GPU bytes.
 *
 * RSX_DEFORM_OP=<name> selects the pixel operation. "fp16" is the program.
 * "fused" takes one rounding for the product and the sum. "f32" has no half
 * steps. The shadow mode paints all three and counts the equal texels of each.
 */

/* RSX_DEFORM_DUMP: one painted texel since the last compare of the shadow
 * mode. at is the index of the texel in level 0. */
typedef struct DeformPaint {
    u32    at, order;
    u8     dest, brush, slot;
    float  u, v, colour;
    int    kx, ky;
} DeformPaint;

/* One draw. The destination of a texel before its first paint in the draw,
 * one byte per operation. An entry with draw 0 is free. */
typedef struct DeformDrawFirst {
    u32    at;      /* index of the texel in level 0                              */
    u32    draw;    /* number of the draw that holds the entry                   */
    u8     dest[RSX_DEFORM_OP_COUNT];
} DeformDrawFirst;

typedef struct {
    double x, y;   /* window position in texels; texel (i, j) has its centre at (i + 0.5, j + 0.5) */
    float  u, v, a;
} DeformVertex;

typedef struct RsxDeformSurface {
    _Atomic u64 sequence;      /* 0 = empty; odd while the renderer changes the record or paints */
    u32        offset;         /* RSX offset of level 0                                    */
    u32        guest_address;  /* guest address of texel (0, 0) of level 0                 */
    u32        pitch;          /* guest bytes per row of level 0 and of level 1            */
    u32        width, height;  /* texels per row and rows of level 0                       */
    u32        mip_address;    /* guest address of texel (0, 0) of level 1                 */
    u32        mip_width;      /* texels of row 0 of level 1 that the painter holds        */
    /* Shadow mode only. A reader of the game thread reads ops and mip. */
    u8*        ops[RSX_DEFORM_OP_COUNT]; /* level 0 as each operation paints it; all 0 else */
    u8*        retired[RSX_DEFORM_OP_COUNT + 1]; /* ops and mip of the last binding */
    u8*        mip;            /* row 0 of level 1: mip_width bytes                        */
    u32*       cols;           /* per row: first painted column, last + 1, since a compare */
    /* Renderer thread only. */
    u32        dirty_y0, dirty_y1;
    u32        painted, skipped;
    u64        texels;
    /* The first destinations of the texels of the current draw. */
    DeformDrawFirst* draw;      /* table with open addressing; 0 without memory   */
    u32        draw_n;          /* entries of the current draw                       */
    u32        draw_cap;        /* entries of the table: a power of two              */
    u32        draw_id;         /* number of the current draw                        */
    /* Unfinished 1-2 decoded vertices from an earlier packet of the same
     * merged triangle draw (prior_vertices % 3 != 0). Stored decoded so a
     * continuation never rereads mutated old guest bytes. */
    DeformVertex tail[2];
    int          tail_finite[2];
    u32          tail_count;
    u64        compare_frame;      /* frame of the last compare                           */
    u64        compare_frames;     /* compares since the binding                          */
    const void* level;             /* the GPU surface of level 0 at the last start          */
    _Atomic int compared;           /* 1 after a compare with painted texels: the wheel lines  */
    u64        total_texels, total_diff;
    u32        total_diffmax;
    /* RSX_DEFORM_DUMP. Renderer thread only. */
    struct DeformPaint* paints;   /* the painted texels since the last compare */
    u32        paint_n, paint_cap;
    u64        dumped_key[2];     /* brush cache keys written to the dump      */
    u32        programs[8];
    u32        program_count;
    int        noted_state;
    int        noted_bad;
    u32        noted_skip;
    u64        used;               /* frame of the last paint, or of the listing            */
} RsxDeformSurface;

static RsxDeformSurface s_deform_surface[RSX_DEFORM_TARGETS_MAX];
static _Atomic u64 s_deform_reads;

/* ---- a target that is gone ------------------------------------------------ */

/* Renderer thread. No surface is in this record until the next paint binds
 * one: the reads and the copies of its range take the GPU path. The binding
 * and the size stay. A read of the game thread loads the sequence, then the
 * image pointer, then the bytes; this change can fall between these loads.
 * With the binding kept, that read stays inside the copy of the old binding,
 * its last sequence check fails, and the game reads the GPU surface. The
 * readers know an empty record by its sequence. */
static void deform_record_empty(RsxDeformSurface* s)
{
    if (!atomic_load_explicit(&s->sequence, memory_order_relaxed)) return;
    atomic_store_explicit(&s->sequence, 1, memory_order_seq_cst);
    atomic_store_explicit(&s->sequence, 0, memory_order_release);
}

/* Renderer thread. The next track places its targets over those of the track
 * before: 00AA1580 of Mudpool is inside of 00A80500 of the first festival race.
 * A record that shares bytes with the new record of s holds no surface now. */
static void deform_records_replaced(const RsxDeformSurface* s)
{
    const u64 begin = s->guest_address, end = (u64)s->mip_address + s->mip_width;
    for (int i = 0; i < s_deform.n_offsets; i++) {
        RsxDeformSurface* other = &s_deform_surface[i];
        if (other == s || !atomic_load_explicit(&other->sequence, memory_order_relaxed)) continue;
        if (other->guest_address >= end || (u64)other->mip_address + other->mip_width <= begin) continue;
        fprintf(stderr, "[DEFORM] target %08X replaces %08X\n", s->offset, other->offset);
        deform_record_empty(other);
    }
}

static void deform_slot_used(int slot) { s_deform_surface[slot].used = s_d3d.frame_count; }

/* Renderer thread. The place of the target without a paint for the longest
 * time, now empty, or -1 when the text lists every place. */
static int deform_slot_reuse(void)
{
    int slot = -1;
    for (int i = s_deform.n_fixed; i < s_deform.n_offsets; i++)
        if (slot < 0 || s_deform_surface[i].used < s_deform_surface[slot].used) slot = i;
    if (slot >= 0) deform_record_empty(&s_deform_surface[slot]);
    return slot;
}

/* ---- the first destination of a texel in a draw --------------------------- */

/* Renderer thread. A new table of `cap` entries that holds the entries of the
 * current draw. Returns 0 when the memory is not available. */
static int deform_draw_grow(RsxDeformSurface* s, u32 cap)
{
    DeformDrawFirst* table = (DeformDrawFirst*)calloc(cap, sizeof *table);
    if (!table) return 0;
    u32 mask = cap - 1;
    for (u32 i = 0; i < s->draw_cap; i++) {
        DeformDrawFirst* e = &s->draw[i];
        if (e->draw != s->draw_id) continue;
        DeformDrawFirst* to = &table[e->at * 2654435761u & mask];
        while (to->draw) to = &table[(u32)(to - table + 1) & mask];
        *to = *e;
    }
    free(s->draw);
    s->draw = table;
    s->draw_cap = cap;
    return 1;
}

/* Renderer thread. The bytes of a texel before its first paint in the current
 * draw, one per operation.
 *
 * The GPU reads the destination texture of a draw as it was before the draw:
 * the backend binds the OffRT of the target as the texture and as the render
 * target of the same draw, with no barrier. So a texel that two triangles of
 * a draw cover gets the last paint of the draw on its byte before the draw.
 * The painter does the same. The first paint of a texel in the draw copies
 * its current bytes. Returns 0 when the memory is not available: the painter
 * then accumulates the paints of the draw. */
static const u8* deform_draw_first(RsxDeformSurface* s, const u8* image, size_t at)
{
    if ((!s->draw_cap || s->draw_n * 2 >= s->draw_cap)
        && !deform_draw_grow(s, s->draw_cap ? s->draw_cap * 2 : 1024) && !s->draw_cap)
        return 0;
    u32 mask = s->draw_cap - 1;
    DeformDrawFirst* e = &s->draw[(u32)at * 2654435761u & mask];
    while (e->draw == s->draw_id) {
        if (e->at == (u32)at) return e->dest;
        e = &s->draw[(u32)(e - s->draw + 1) & mask];
    }
    if (s->draw_n >= mask) return 0;
    for (int k = 0; k < RSX_DEFORM_OP_COUNT; k++)
        e->dest[k] = s->ops[k] ? s->ops[k][at] : image[at];
    e->at = (u32)at;
    e->draw = s->draw_id;
    s->draw_n++;
    return e->dest;
}

/* Section C: the dump file of the shadow mode. */
static FILE* deform_dump_open(void);

/* The buffer is on: the reads take their bytes from guest memory. */
static int deform_buffer_on(void)
{
    return deform_on() && s_deform.buffer && !s_deform.shadow;
}

/* The record of the listed level 0 at an RSX offset, or 0. */
static RsxDeformSurface* deform_surface_at(u32 offset)
{
    for (int i = 0; i < s_deform.n_offsets; i++)
        if (s_deform.offsets[i] == offset) return &s_deform_surface[i];
    return NULL;
}

/* 1 when the CPU buffer of s holds every byte of the range. */
static int deform_surface_holds(const RsxDeformSurface* s, u32 address, u32 bytes)
{
    u64 begin = s->guest_address, end = begin + (u64)s->pitch * s->height;
    u64 mip = s->mip_address, mip_end = mip + s->mip_width;
    return (begin && (u64)address >= begin && (u64)address + bytes <= end)
        || (mip && (u64)address >= mip && (u64)address + bytes <= mip_end);
}

/* Any thread. The published record that holds the guest range, or 0. A
 * record the renderer changes now is skipped: that read takes the GPU path,
 * which is always correct. */
static RsxDeformSurface* deform_surface_of(u32 address, u32 bytes)
{
    for (int i = 0; i < s_deform.n_offsets; i++) {
        RsxDeformSurface* s = &s_deform_surface[i];
        u64 sequence = atomic_load_explicit(&s->sequence, memory_order_acquire);
        if (!sequence || (sequence & 1) || !deform_surface_holds(s, address, bytes)) continue;
        if (atomic_load_explicit(&s->sequence, memory_order_acquire) == sequence) return s;
    }
    return NULL;
}

/* 1 when the CPU buffer holds every byte of the guest range, so a read of it
 * needs no copy of a GPU surface. */
static int rsx_deform_serve_range(u32 address, u32 bytes)
{
    if (!bytes || !deform_buffer_on() || !deform_surface_of(address, bytes)) return 0;
    (void)atomic_fetch_add_explicit(&s_deform_reads, 1, memory_order_relaxed);
    return 1;
}

/* 1 when the OffRT at this RSX offset is a level 0 the CPU buffer holds: the
 * backend does not copy, prefetch or publish it. */
static int rsx_deform_owned(u32 offset)
{
    RsxDeformSurface* s = deform_buffer_on() ? deform_surface_at(offset) : NULL;
    return s && atomic_load_explicit(&s->sequence, memory_order_acquire) != 0;
}

/* Renderer thread, for each recorded target: a draw or clear writes the guest
 * range [address, address + bytes). 1: the target is the level 0 of a record,
 * so no read of it waits for the batch. A target of another kind over a level 0
 * tells that the game gave this memory to something else, often long before the
 * next track paints its own map: the record ends. Else a read of the new target
 * would take the guest bytes and never the bytes of the GPU. */
static int rsx_deform_target_drawn(u32 address, u64 bytes)
{
    if (!deform_buffer_on()) return 0;
    for (int i = 0; i < s_deform.n_offsets; i++) {
        RsxDeformSurface* s = &s_deform_surface[i];
        if (!atomic_load_explicit(&s->sequence, memory_order_relaxed)) continue;
        if (address == s->guest_address) return 1;
        if (address >= s->mip_address || (u64)address + bytes <= s->guest_address) continue;
        fprintf(stderr, "[DEFORM] target %08X ends: another target at %08X\n", s->offset, address);
        deform_record_empty(s);
    }
    return 0;
}

/* 1 when the target keeps its clip size: the backend must not replace the
 * size of a deformation target by the display size. */
static int rsx_deform_true_size(u32 offset)
{
    return deform_on() && s_deform.buffer && deform_listed(offset);
}

/* The sum of the paint sequence numbers. A snapshot path adds it to its
 * check words: a paint between two checks makes the words differ. */
static u64 rsx_deform_sequence(void)
{
    u64 sum = 0;
    if (!deform_buffer_on()) return 0;
    for (int i = 0; i < s_deform.n_offsets; i++)
        sum += atomic_load_explicit(&s_deform_surface[i].sequence, memory_order_acquire);
    return sum;
}

/* The image the painter paints and rsx_deform_sample reads: the private copy
 * of the selected operation in the shadow mode, else guest memory. Call it
 * with a published record that is not changing. */
static u8* deform_image(const RsxDeformSurface* s)
{
    return s->ops[0] ? s->ops[s_deform.op] : vm_base + s->guest_address;
}

/* Row 0 of level 1: the private copy of the shadow mode, else guest memory,
 * where the read paths of the game find it. */
static u8* deform_mip_bytes(const RsxDeformSurface* s)
{
    return s->mip ? s->mip : vm_base + s->mip_address;
}

int rsx_deform_mode(void)
{
    return !deform_on() || !s_deform.buffer ? 0 : s_deform.shadow ? 2 : 1;
}

/* ---- the bookkeeping of the shadow comparison ---------------------------- */

/* Shadow mode. Row y has no painted column since the last compare. */
static void deform_columns_reset(RsxDeformSurface* s, u32 y)
{
    s->cols[2 * y] = s->width;
    s->cols[2 * y + 1] = 0;
}

/* Shadow mode. Every row compares from its first to its last column: the GPU
 * paints a draw the painter skips, or a clear sets every byte. */
static void deform_columns_all(RsxDeformSurface* s)
{
    for (u32 y = 0; y < s->height; y++) {
        s->cols[2 * y] = 0;
        s->cols[2 * y + 1] = s->width;
    }
}

/* Renderer thread. The private copies of the shadow mode: one image of
 * `bytes` bytes per pixel operation, row 0 of level 1 and the painted columns
 * of each row. They stay 0 when the memory is not available. */
static void deform_shadow_allocate(RsxDeformSurface* s, size_t bytes)
{
    u8* mip = (u8*)malloc(s->mip_width);
    u32* cols = (u32*)malloc((size_t)s->height * 2 * sizeof *cols);
    int ok = mip && cols;
    for (int k = 0; ok && k < RSX_DEFORM_OP_COUNT; k++) {
        s->ops[k] = (u8*)malloc(bytes);
        /* The private copies start as guest memory. The first start of the
         * compare makes them the GPU bytes (deform_shadow_start). */
        if (s->ops[k]) memcpy(s->ops[k], vm_base + s->guest_address, bytes);
        else ok = 0;
    }
    if (ok) {
        memcpy(mip, vm_base + s->mip_address, s->mip_width);
        s->cols = cols;
        for (u32 y = 0; y < s->height; y++) deform_columns_reset(s, y);
        if (s_deform_dump_frames && !s_deform_dump_file) s_deform_dump_file = deform_dump_open();
        if (s_deform_dump_file) {
            s->paints = (DeformPaint*)malloc(4096 * sizeof *s->paints);
            s->paint_cap = s->paints ? 4096 : 0;
        }
        s->mip = mip;
        return;
    }
    for (int k = 0; k < RSX_DEFORM_OP_COUNT; k++) {
        free(s->ops[k]);
        s->ops[k] = NULL;
    }
    free(mip);
    free(cols);
}

/* Renderer thread. The record of the target of dr. The slot follows the
 * listed offset. The words cpu_surface_capture wrote into the draw record
 * give the guest address, the pitch and the size. Returns 0 for a target
 * that is not a B8 surface inside guest memory. */
static RsxDeformSurface* deform_surface_get(const D3D12DrawRecord* dr)
{
    RsxDeformSurface* s = deform_surface_at(dr->rt_off);
    u32 address = dr->cpu_address[0], pitch = dr->cpu_pitch[0];
    if (!s) return NULL;
    if (address == 0xffffffffu || !pitch || !dr->rt_w || !dr->rt_h || pitch < dr->rt_w
        || rsx_surface_readback_bpp(dr->rt_fmt) != 1
        || (u64)address + (u64)pitch * dr->rt_h > 0x100000000ull) {
        if (!s->noted_bad) {
            s->noted_bad = 1;
            fprintf(stderr, "[DEFORM] target %08X: not painted. The buffer holds a B8"
                            " surface inside guest memory (address %08X pitch %u size %ux%u"
                            " format 0x%X)\n",
                    dr->rt_off, address, pitch, dr->rt_w, dr->rt_h, dr->rt_fmt);
        }
        deform_record_empty(s);   /* the track before had its deformation here */
        return NULL;
    }
    u64 sequence = atomic_load_explicit(&s->sequence, memory_order_relaxed);
    /* An empty record takes the long path, also for its last binding: that
     * path empties the records under the range again. Its copies of the
     * shadow mode start again at the next batch end. */
    if (sequence && s->guest_address == address && s->pitch == pitch && s->width == dr->rt_w
        && s->height == dr->rt_h)
        return s;
    if (!sequence) s->level = NULL;
    atomic_store_explicit(&s->sequence, sequence + 1, memory_order_relaxed);
    /* A reader of the game thread can still hold the private copies of the
     * last binding. They are released at this binding, one binding later. */
    int resized = s->width && (s->pitch != pitch || s->width != dr->rt_w || s->height != dr->rt_h);
    if (resized) {
        for (int k = 0; k < RSX_DEFORM_OP_COUNT; k++) {
            free(s->retired[k]);
            s->retired[k] = s->ops[k];
            s->ops[k] = NULL;
        }
        free(s->retired[RSX_DEFORM_OP_COUNT]);
        s->retired[RSX_DEFORM_OP_COUNT] = s->mip;
        s->mip = NULL;
        free(s->cols);
        s->cols = NULL;
        s->level = NULL;     /* the next batch end starts the new copies */
        free(s->draw);
        s->draw = NULL;
        s->draw_cap = s->draw_n = 0;
        s->tail_count = 0;
    }
    s->offset = dr->rt_off;
    s->guest_address = address;
    s->pitch = pitch;
    s->width = dr->rt_w;
    s->height = dr->rt_h;
    s->mip_address = address + pitch * dr->rt_h;
    s->mip_width = dr->rt_w / 2;
    s->dirty_y0 = dr->rt_h;
    s->dirty_y1 = 0;
    s->painted = s->skipped = 0;
    s->tail_count = 0;
    s->texels = 0;
    s->program_count = 0;
    s->noted_state = s->noted_bad = 0;
    s->noted_skip = 0;
    if (s_deform.shadow && !s->ops[0]) deform_shadow_allocate(s, (size_t)pitch * dr->rt_h);
    deform_records_replaced(s);
    atomic_store_explicit(&s->sequence, sequence + 2, memory_order_release);
    fprintf(stderr, "[DEFORM] target address=%08X offset=%08X: %ux%u, pitch %u, level 1 row 0 at %08X"
                    " (%u texels), mode %s\n",
            s->guest_address, s->offset, s->width, s->height, s->pitch, s->mip_address,
            s->mip_width, s->ops[0] ? "shadow" : s_deform.shadow ? "no shadow copy" : "on");
    return s;
}

/* ---- the brush ----------------------------------------------------------- */

typedef struct {
    u64 key;             /* the texture words the brush was decoded from             */
    u32 width, height;
    u8* bytes;           /* width * height bytes: blue of each texel, as B8 is stored */
    u32 wrap_s, wrap_t;  /* address mode: 1 wrap, 2 mirror, 3 clamp, 4 border, 6 once */
    int linear;
} DeformBrush;

static DeformBrush s_deform_brush[2];

static u64 deform_brush_key(const rsx_texture_state* t)
{
    const u32 words[] = { t->offset, t->format, t->address, t->filter, t->image_rect, t->control3 };
    u64 key = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++)
        for (int b = 0; b < 4; b++) {
            key ^= (words[i] >> (8 * b)) & 0xFF;
            key *= 1099511628211ull;
        }
    return key;
}

/* One texel coordinate by the address mode of the axis. */
static int deform_wrap(int i, u32 n, u32 mode)
{
    int size = (int)n, period;
    if (size <= 0) return 0;
    switch (mode & 15u) {
    case 1:
        i %= size;
        return i < 0 ? i + size : i;
    case 2:
        period = size * 2;
        i %= period;
        if (i < 0) i += period;
        return i < size ? i : period - 1 - i;
    case 6:
        if (i < -size) return 0;
        if (i < 0) return -1 - i;
        if (i < size) return i;
        return i < size * 2 ? size * 2 - 1 - i : size - 1;
    default:
        return i < 0 ? 0 : i >= size ? size - 1 : i;
    }
}

/* Blue of one brush texel. The border colour of the dump is 0. */
static u32 deform_brush_texel(const DeformBrush* b, int x, int y)
{
    if ((b->wrap_s == 4 && (x < 0 || x >= (int)b->width))
        || (b->wrap_t == 4 && (y < 0 || y >= (int)b->height))) return 0;
    x = deform_wrap(x, b->width, b->wrap_s);
    y = deform_wrap(y, b->height, b->wrap_t);
    return b->bytes[(size_t)y * b->width + (size_t)x];
}

/* Blue of the brush at texture coordinates (u, v), 0..255. */
static u32 deform_brush_sample(const DeformBrush* b, float u, float v)
{
    if (!b->linear)
        return deform_brush_texel(b, (int)floorf(u * (float)b->width),
                                  (int)floorf(v * (float)b->height));
    /* Bilinear filtering as the host does it: the texel space in steps of 1 / 256. */
    float fx = floorf((u * (float)b->width - 0.5f) * 256.0f + 0.5f) * (1.0f / 256.0f);
    float fy = floorf((v * (float)b->height - 0.5f) * 256.0f + 0.5f) * (1.0f / 256.0f);
    int x = (int)floorf(fx), y = (int)floorf(fy);
    int wx = (int)((fx - (float)x) * 256.0f + 0.5f), wy = (int)((fy - (float)y) * 256.0f + 0.5f);
    u32 top = deform_brush_texel(b, x, y) * (u32)(256 - wx)
            + deform_brush_texel(b, x + 1, y) * (u32)wx;
    u32 bottom = deform_brush_texel(b, x, y + 1) * (u32)(256 - wx)
               + deform_brush_texel(b, x + 1, y + 1) * (u32)wx;
    return (top * (u32)(256 - wy) + bottom * (u32)wy + 32768u) >> 16;
}

/* Renderer thread. The decoded base level of the brush texture, or 0 when
 * the painter cannot sample it. */
static const DeformBrush* deform_brush_get(const rsx_texture_state* t)
{
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    u32 format = (t->format >> 8) & 0xFFu;
    u32 width = (t->image_rect >> 16) & 0xFFFFu, height = t->image_rect & 0xFFFFu;
    if (!width || !height || (t->format & 4u)) return NULL;      /* none, or a cube */
    u64 key = deform_brush_key(t);
    DeformBrush* b = &s_deform_brush[0];
    if (s_deform_brush[1].key == key) b = &s_deform_brush[1];
    else if (b->key != key) {
        rsx_tex_layout layout;
        rsx_texture_layout_pitched(format, width, height, t->control3 & 0xFFFFFu, &layout);
        if (layout.compressed || layout.bytes_per_texel != 1 || layout.dst_bytes_per_texel != 1) return NULL;
        u32 address = cellGcmResolveLocated((t->format & 3u) == 1u, t->offset);
        u8* bytes = (u8*)malloc((size_t)width * height);
        if (!bytes) return NULL;
        memset(bytes, 0, (size_t)width * height);
        rsx_texture_decode(bytes, width, vm_base + address, width, height, &layout,
                           rsx_texture_argb_is_rgba());
        free(b->bytes);
        b->bytes = bytes;
        b->key = key;
        b->width = width;
        b->height = height;
        b->wrap_s = t->address & 15u;
        b->wrap_t = (t->address >> 8) & 15u;
        b->linear = ((t->filter >> 16) & 7u) == 2u;   /* the stamps minify the brush */
    }
    return b;
}

/* ---- vertices and triangles ---------------------------------------------- */

static double deform_edge(const DeformVertex* a, const DeformVertex* b, double x, double y)
{
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

/* Vertex index of the stream of the dump. rect is the viewport of the
 * backend: x, y, width, height. Returns 0 for a value that is not finite. */
static int deform_vertex(const rsx_state* st, u32 index, const float rect[4], DeformVertex* out)
{
    float p[4], t[4], c[4];
    rsx_fetch_attrib(st, 0, index, p);
    rsx_fetch_attrib(st, 8, index, t);
    rsx_fetch_attrib(st, 3, index, c);
    double x = rect[0] + ((double)p[0] + 1.0) * 0.5 * (double)rect[2];
    double y = rect[1] + (1.0 - (double)p[1]) * 0.5 * (double)rect[3];
    if (x - x != 0.0 || y - y != 0.0 || t[0] - t[0] != 0.0f || t[1] - t[1] != 0.0f
        || c[0] - c[0] != 0.0f)
        return 0;
    /* The rasterizer of the host holds the position in steps of 1 / 256 texel. */
    out->x = floor(x * 256.0 + 0.5) * (1.0 / 256.0);
    out->y = floor(y * 256.0 + 0.5) * (1.0 / 256.0);
    out->u = t[0];
    out->v = t[1];
    out->a = c[0];
    return 1;
}

/* Shadow mode with RSX_DEFORM_DUMP: one entry per painted texel since the
 * last compare. */
static void deform_paint_note(RsxDeformSurface* s, u32 at, u32 dest, u32 brush, float u, float v,
                              float colour, const DeformBrush* b)
{
    if (s->paint_n == s->paint_cap) {
        u32 cap = s->paint_cap * 2;
        DeformPaint* list = (DeformPaint*)realloc(s->paints, (size_t)cap * sizeof *list);
        if (!list) return;
        s->paints = list;
        s->paint_cap = cap;
    }
    DeformPaint* p = &s->paints[s->paint_n];
    p->at = at;
    p->order = ++s->paint_n;
    p->dest = (u8)dest;
    p->brush = (u8)brush;
    p->slot = (u8)(b - s_deform_brush);
    p->u = u;
    p->v = v;
    p->colour = colour;
    p->kx = (int)floorf(u * (float)b->width);
    p->ky = (int)floorf(v * (float)b->height);
}

/* Paints one triangle with the top left rule of the host. clip is the
 * scissor: left, top, right, bottom. Right and bottom are outside. */
static void deform_triangle(RsxDeformSurface* s, u8* image, const DeformVertex* v0,
                            const DeformVertex* v1, const DeformVertex* v2,
                            const DeformBrush* brush, const RsxDeformOp* op, const int clip[4])
{
    DeformVertex a = *v0, b = *v1, c = *v2, swap;
    double area = deform_edge(&a, &b, c.x, c.y);
    if (area == 0.0) return;
    if (area < 0.0) { swap = b; b = c; c = swap; area = -area; }
    /* Inside the triangle the three edge functions are positive. A pixel
     * centre on an edge is painted only when the edge is a top edge or a
     * left edge. */
    int on_ab = b.y < a.y || (b.y == a.y && b.x > a.x);
    int on_bc = c.y < b.y || (c.y == b.y && c.x > b.x);
    int on_ca = a.y < c.y || (a.y == c.y && a.x > c.x);
    double minx = a.x < b.x ? a.x : b.x, maxx = a.x > b.x ? a.x : b.x;
    double miny = a.y < b.y ? a.y : b.y, maxy = a.y > b.y ? a.y : b.y;
    if (c.x < minx) minx = c.x;
    if (c.x > maxx) maxx = c.x;
    if (c.y < miny) miny = c.y;
    if (c.y > maxy) maxy = c.y;
    if (minx < clip[0]) minx = clip[0];
    if (miny < clip[1]) miny = clip[1];
    if (maxx > clip[2]) maxx = clip[2];
    if (maxy > clip[3]) maxy = clip[3];
    int x0 = (int)ceil(minx - 0.5), x1 = (int)floor(maxx - 0.5);
    int y0 = (int)ceil(miny - 0.5), y1 = (int)floor(maxy - 0.5);
    int shadow = s->ops[0] != NULL;
    for (int py = y0; py <= y1; py++) {
        u8* row = image + (size_t)py * s->pitch;
        u32* column = shadow ? s->cols + (size_t)py * 2 : NULL;
        double wy = py + 0.5;
        for (int px = x0; px <= x1; px++) {
            double wx = px + 0.5;
            double e0 = deform_edge(&b, &c, wx, wy);
            double e1 = deform_edge(&c, &a, wx, wy);
            double e2 = deform_edge(&a, &b, wx, wy);
            if (e0 < 0.0 || (e0 == 0.0 && !on_bc) || e1 < 0.0 || (e1 == 0.0 && !on_ca)
                || e2 < 0.0 || (e2 == 0.0 && !on_ab))
                continue;
            double w0 = e0 / area, w1 = e1 / area, w2 = e2 / area;
            float u = (float)(w0 * a.u + w1 * b.u + w2 * c.u);
            float v = (float)(w0 * a.v + w1 * b.v + w2 * c.v);
            float colour = (float)(w0 * a.a + w1 * b.a + w2 * c.a);
            size_t at = (size_t)py * s->pitch + (size_t)px;
            const u8* first = deform_draw_first(s, image, at);
            u32 dest = first ? first[s_deform.op] : row[px];
            u32 value = deform_brush_sample(brush, u, v);
            row[px] = op->fn(dest, value, colour);
            if (shadow) {
                /* The shadow mode paints the texel with each other operation. */
                for (int k = 0; k < RSX_DEFORM_OP_COUNT; k++) {
                    u8* other = s->ops[k];
                    if (other != image)
                        other[at] = s_deform_ops[k].fn(first ? first[k] : other[at], value, colour);
                }
                if (s->paints && s_deform_dumped < s_deform_dump_frames)
                    deform_paint_note(s, (u32)at, dest, value, u, v, colour, brush);
                if ((u32)px < column[0]) column[0] = (u32)px;
                if ((u32)px + 1 > column[1]) column[1] = (u32)px + 1;
            }
            s->texels++;
            if ((u32)py < s->dirty_y0) s->dirty_y0 = (u32)py;
            if ((u32)py + 1 > s->dirty_y1) s->dirty_y1 = (u32)py + 1;
        }
    }
}

/* Renderer thread. One draw of the target that the painter does not paint. */
static void deform_skip(RsxDeformSurface* s, int reason, const char* what)
{
    s->skipped++;
    /* The GPU paints this draw. The shadow mode compares every row. */
    if (s->cols) deform_columns_all(s);
    if (s->noted_skip & (1u << reason)) return;
    s->noted_skip |= 1u << reason;
    fprintf(stderr, "[DEFORM] target %08X: a draw is not painted: %s\n", s->offset, what);
}

/* Renderer thread. The state words of the first paint, and a line when the
 * fragment program of a draw is not one of the dump. */
static void deform_state_log(RsxDeformSurface* s, const D3D12DrawRecord* dr, const rsx_state* st)
{
    u32 program = dr->fp_addr, known = 0;
    for (u32 i = 0; i < s->program_count; i++) known |= s->programs[i] == program;
    if (!known && s->program_count < 8) s->programs[s->program_count++] = program;
    if (s->noted_state) return;
    s->noted_state = 1;
    fprintf(stderr, "[DEFORM] target %08X: paint state: fp=%08X vp_start=%u blend_enable=%u"
                    " sfactor=%08X dfactor=%08X equation=%08X depth_test=%u depth_mask=%u"
                    " stencil_test=%u alpha_test=%u color_mask=%08X viewport=%u,%u,%ux%u"
                    " scissor=%u,%u,%ux%u tex0=%08X tex1=%08X filter1=%08X address1=%08X"
                    " attr0=%u,%u attr3=%u,%u attr8=%u,%u op=%s\n",
            s->offset, program, st->transform_program_start, st->blend_enable, st->blend_sfactor,
            st->blend_dfactor, st->blend_equation, st->depth_test_enable, st->depth_mask,
            st->stencil_test_enable, st->alpha_test_enable, st->color_mask, st->viewport_x,
            st->viewport_y, st->viewport_w, st->viewport_h, st->scissor_x, st->scissor_y,
            st->scissor_w, st->scissor_h, st->textures[0].offset, st->textures[1].offset,
            st->textures[1].filter, st->textures[1].address, st->vertex_attribs[0].size,
            st->vertex_attribs[0].type, st->vertex_attribs[3].size, st->vertex_attribs[3].type,
            st->vertex_attribs[8].size, st->vertex_attribs[8].type, s_deform_ops[s_deform.op].name);
    if (st->blend_enable || st->depth_test_enable || st->stencil_test_enable || st->alpha_test_enable)
        fprintf(stderr, "[DEFORM] target %08X: blend, depth, stencil or alpha test is on."
                        " The painter ignores them.\n", s->offset);
}

static void deform_paint_draw(RsxDeformSurface* s, u8* image, const D3D12DrawRecord* dr,
                              const rsx_state* st, u32 first, u32 count, int indexed,
                              u32 primitive, u32 prior_vertices)
{
    (void)count;
    if (prior_vertices == 0) s->tail_count = 0;
    if (primitive != 5) {
        deform_skip(s, 0, "the primitive type is not triangles");
        return;
    }
    if (!st->vertex_attribs[0].enabled || !st->vertex_attribs[0].stride
        || !st->vertex_attribs[3].enabled || !st->vertex_attribs[3].stride) {
        deform_skip(s, 1, "attr 0 or attr 3 has no array");
        return;
    }
    const DeformBrush* brush = deform_brush_get(&st->textures[1]);
    if (!brush) {
        deform_skip(s, 2, "tex[1] is not a texture the painter can decode");
        return;
    }
    /* The viewport of the backend: the guest rect when it fits the target,
     * else the full target. The scissor is the same rect. */
    float rect[4] = { 0.0f, 0.0f, (float)s->width, (float)s->height };
    float vx = (float)st->viewport_x, vy = (float)st->viewport_y;
    float vw = (float)st->viewport_w, vh = (float)st->viewport_h;
    if (vw >= 1.0f && vh >= 1.0f && vx + vw <= rect[2] + 0.5f && vy + vh <= rect[3] + 0.5f) {
        rect[0] = vx;
        rect[1] = vy;
        rect[2] = vw;
        rect[3] = vh;
    }
    int clip[4] = { (int)rect[0], (int)rect[1], (int)(rect[0] + rect[2]), (int)(rect[1] + rect[3]) };
    deform_state_log(s, dr, st);
    const RsxDeformOp* op = &s_deform_ops[s_deform.op];
    if (prior_vertices == 0 || !s->draw_id) {
        /* A new draw: each texel starts again from its current bytes. */
        s->draw_n = 0;
        s->draw_id++;
        if (!s->draw_id) {
            s->draw_id = 1;
            if (s->draw) memset(s->draw, 0, (size_t)s->draw_cap * sizeof *s->draw);
        }
        s->tail_count = 0;
    }
    /* Paint only [prior_vertices - prior_vertices % 3, dr->vertex_count - dr->vertex_count % 3).
     * Reuse decoded tail vertices from prior packets without rereading old guest bytes. */
    const u32 rem_before = prior_vertices % 3u;
    const u32 start_v = prior_vertices - rem_before;
    const u32 end_v = dr->vertex_count - (dr->vertex_count % 3u);
    if (s->tail_count != rem_before) {
        s->tail_count = 0;
        for (u32 k = 0; k < rem_before; k++) {
            u32 back = rem_before - k;
            if (first >= back) {
                u32 idx = first - back;
                s->tail_finite[k] = deform_vertex(st, indexed ? deform_guest_index(st, idx) : idx,
                                                  rect, &s->tail[k]);
            } else {
                s->tail_finite[k] = 0;
            }
            s->tail_count++;
        }
    }
    DeformVertex v[3];
    int v_finite[3];
    u32 have = s->tail_count;
    for (u32 k = 0; k < have; k++) {
        v[k] = s->tail[k];
        v_finite[k] = s->tail_finite[k];
    }
    const u32 emitted = dr->vertex_count > prior_vertices ? dr->vertex_count - prior_vertices : 0;
    u32 cursor = start_v;
    for (u32 j = 0; j < emitted; j++) {
        u32 idx = first + j;
        v_finite[have] = deform_vertex(st, indexed ? deform_guest_index(st, idx) : idx,
                                       rect, &v[have]);
        have++;
        if (have == 3u) {
            /* A triangle with a value that is not finite covers no pixel. */
            if (cursor < end_v && v_finite[0] && v_finite[1] && v_finite[2])
                deform_triangle(s, image, &v[0], &v[1], &v[2], brush, op, clip);
            cursor += 3u;
            have = 0;
        }
    }
    /* Retain any unfinished 1-2 decoded vertices across packet splits. */
    s->tail_count = have;
    for (u32 k = 0; k < have; k++) {
        s->tail[k] = v[k];
        s->tail_finite[k] = v_finite[k];
    }
    if (prior_vertices == 0) s->painted++;
}

/* Renderer thread. Row 0 of level 1 from rows 0 and 1 of level 0: the mip
 * pass of the dump. Round half up. The mode on writes guest memory, where the
 * read paths of the game find the row. The shadow mode writes its private
 * row. */
static void deform_mip_row(RsxDeformSurface* s, const u8* level0)
{
    u8* row = deform_mip_bytes(s);
    for (u32 x = 0; x < s->mip_width; x++) {
        const u8* a = level0 + (size_t)x * 2, *b = a + s->pitch;
        row[x] = (u8)((a[0] + a[1] + b[0] + b[1] + 2) / 4);
    }
}

/* One [DEFORM] line per listed surface that painted, each RSX_DEFORM_LOG
 * frames that paint. */
static void deform_frame_log(void)
{
    u64 frame = s_d3d.frame_count;
    if (frame - s_deform.log_frame < s_deform.log_frames) return;
    s_deform.log_frame = frame;
    for (int i = 0; i < s_deform.n_offsets; i++) {
        RsxDeformSurface* s = &s_deform_surface[i];
        if (!s->painted && !s->skipped) continue;
        fprintf(stderr, "[DEFORM] frame=%llu target=%08X mode=%s op=%s painted=%u skipped=%u"
                        " texels=%llu dirty_rows=%u-%u reads=%llu\n",
                (unsigned long long)frame, s->offset, s_deform.shadow ? "shadow" : "on",
                s_deform_ops[s_deform.op].name, s->painted, s->skipped,
                (unsigned long long)s->texels, s->dirty_y0, s->dirty_y1,
                (unsigned long long)atomic_load_explicit(&s_deform_reads, memory_order_relaxed));
        s->painted = s->skipped = 0;
        s->texels = 0;
        s->dirty_y0 = s->height;
        s->dirty_y1 = 0;
    }
}

/* Renderer thread. Paints the clear or the draw of one record into the CPU
 * buffer of its target. The sequence number is odd while the bytes change. */
static void deform_paint(D3D12DrawRecord* dr, u32 first, u32 count, int indexed,
                         u32 primitive, u32 prior_vertices)
{
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!st || !deform_listed(dr->rt_off)) return;
    RsxDeformSurface* s = deform_surface_get(dr);
    if (!s || (s_deform.shadow && !s->ops[0])) return;
    dr->cpu_painted = !s_deform.shadow;   /* the shadow mode paints private copies */
    s->used = s_d3d.frame_count;
    u64 sequence = atomic_load_explicit(&s->sequence, memory_order_relaxed);
    atomic_store_explicit(&s->sequence, sequence + 1, memory_order_relaxed);
    u8* image = deform_image(s);
    if (dr->is_clear) {
        u32 value = dr->cc[2] <= 0.0f ? 0 : dr->cc[2] >= 1.0f ? 255 : (u32)(dr->cc[2] * 255.0f + 0.5f);
        for (u32 y = 0; y < s->height; y++) memset(image + (size_t)y * s->pitch, value, s->width);
        /* The shadow mode clears the image of each other operation too. */
        for (int k = 0; k < RSX_DEFORM_OP_COUNT; k++)
            if (s->ops[k] && s->ops[k] != image)
                for (u32 y = 0; y < s->height; y++)
                    memset(s->ops[k] + (size_t)y * s->pitch, value, s->width);
        if (s->cols) deform_columns_all(s);
        s->dirty_y0 = 0;
        s->dirty_y1 = s->height;
        s->tail_count = 0;
    } else {
        deform_paint_draw(s, image, dr, st, first, count, indexed, primitive, prior_vertices);
    }
    if (s->dirty_y0 < 2) deform_mip_row(s, image);
    atomic_store_explicit(&s->sequence, sequence + 2, memory_order_release);
    deform_frame_log();
}

/* ---------------------------------------------------------------------------
 * C. The shadow comparison.
 *
 * RSX_DEFORM_SHADOW=1 with RSX_DEFORM_BUFFER=1 keeps the GPU paint draws and
 * the readback path, and paints a private copy per pixel operation. After a
 * batch is submitted, the backend calls rsx_deform_batch_end(). It copies the
 * OffRT of level 0 to guest memory (cpu_surface_copy waits for the GPU) and
 * compares the columns the painter changed since the last compare. A target
 * compares at most once a frame and RSX_DEFORM_LOG frames in all (300). When
 * the mip pass ran since the last compare, the line also holds row 0 of
 * level 1: the private row against the GPU bytes.
 *
 *   [DEFORM_SHADOW] frame= target= texels= equal= diff1= diffmax= first=
 *                   cpu= gpu= op_<name>= ... [mip_texels= mip_equal=
 *                   mip_diff1= mip_diffmax= neighbour=]
 *   texels          texels compared of level 0
 *   equal           texels where the CPU byte equals the GPU byte
 *   diff1           texels where the two bytes differ by one
 *   diffmax         the largest difference
 *   first, cpu, gpu the guest address and the two bytes of the first
 *                   difference; 0 when there is none
 *   op_<name>       texels where the image of that operation equals the GPU
 *   mip_*           the same counts for row 0 of level 1
 *   neighbour       cpu/gpu of texels 0 and 1 of row 0 of level 1: the two
 *                   bytes after the last row of level 0, which a read of
 *                   the game at its bottom row also loads
 * The last line, [DEFORM_SHADOW] done, holds the totals.
 */

typedef struct {
    u64 texels, equal, diff1;
    u32 diffmax, first, cpu, gpu;
} DeformDiff;

/* Counts the differences of two byte ranges. address is the guest address of
 * the first byte. */
static void deform_diff(DeformDiff* d, const u8* cpu, const u8* gpu, size_t count, u32 address)
{
    for (size_t i = 0; i < count; i++) {
        u32 c = cpu[i], g = gpu[i], delta = c > g ? c - g : g - c;
        d->texels++;
        if (!delta) {
            d->equal++;
            continue;
        }
        if (delta == 1) d->diff1++;
        if (delta > d->diffmax) d->diffmax = delta;
        if (!d->first) {
            d->first = address + (u32)i;
            d->cpu = c;
            d->gpu = g;
        }
    }
}

/* Renderer thread. The OffRT with a guest address, or 0. */
static OffRT* deform_off_rt(u32 address)
{
    for (int i = 0; i < CPU_SURFACE_CAPACITY; i++) {
        OffRT* r = &s_d3d.off_rt[i];
        if (r->res && r->cpu_address == address) return r;
    }
    return NULL;
}

/* ---- the dump of the shadow mode -----------------------------------------
 *
 * RSX_DEFORM_DUMP=<frames> writes the first n compared frames with a
 * difference to one file: RSX_DEFORM_DUMP_FILE, else rsx_deform_dump.bin
 * next to rsx_phases.csv, else rsx_deform_dump.bin in the current folder.
 * The file holds words of four bytes in the order of the host:
 *   "DFRM", 1, 28              header: version, bytes of a texel record
 *   0x42 slot w h linear modes a brush of the painter, then w * h bytes.
 *                              modes is wrap_s | wrap_t << 4.
 *   0x45 part                 part 0 and 1: the GPU bytes of rows 0 and 1 of
 *                             level 0, width bytes each. Part 2: the GPU
 *                             bytes of row 0 of level 1, mip_width bytes.
 *                             Written once.
 *   0x46 frame target rows xmin xmax ymin ymax
 *                             a frame. Then per row: y, x0, x1 and x1 - x0
 *                             texel records: cpu, gpu, count, dest, brush,
 *                             slot, first, 0, u, v, colour, kx, ky. count is
 *                             the number of paints since the last compare.
 *                             The other values are of the last paint. first is
 *                             the destination before the first paint.
 *   0x58                     the end
 */
static int s_deform_dump_edges;      /* the edges record is written */

static FILE* deform_dump_open(void)
{
    const char* name = "rsx_deform_dump.bin";
    const char* phases = getenv("RSX_PHASE_CSV");
    const char* slash = phases ? strrchr(phases, '\\') : NULL;
    const char* other = phases ? strrchr(phases, '/') : NULL;
    char path[1024];
    size_t dir = 0;
    if (other && (!slash || other > slash)) slash = other;
    if (phases && *phases && slash) dir = (size_t)(slash - phases) + 1;
    const char* file = getenv("RSX_DEFORM_DUMP_FILE");
    if ((!file || !*file) && dir + strlen(name) + 1 <= sizeof path) {
        if (dir) memcpy(path, phases, dir);
        memcpy(path + dir, name, strlen(name) + 1);
        file = path;
    }
    s_deform_dump_file = file ? fopen(file, "wb") : NULL;
    fprintf(stderr, "[DEFORM] dump: %s%s\n", file ? file : "no path",
            s_deform_dump_file ? "" : " (cannot open)");
    if (s_deform_dump_file) {
        u32 header[2] = { 1, 28 };
        fwrite("DFRM", 1, 4, s_deform_dump_file);
        fwrite(header, sizeof header, 1, s_deform_dump_file);
    }
    return s_deform_dump_file;
}

static int deform_dump_order(const void* a, const void* b)
{
    const DeformPaint* p = a, * q = b;
    if (p->at != q->at) return p->at < q->at ? -1 : 1;
    return p->order < q->order ? -1 : p->order > q->order ? 1 : 0;
}

/* Writes the GPU bytes of the two rows of level 0 that the painter holds for
 * row 0 of level 1, and the GPU bytes of that row. */
static void deform_dump_edges(RsxDeformSurface* s)
{
    FILE* f = s_deform_dump_file;
    OffRT* mip_rt = deform_off_rt(s->mip_address);
    if (mip_rt) cpu_surface_copy(mip_rt);
    for (u32 part = 0; part < 3; part++) {
        u32 head[2] = { 0x45, part };
        u32 count = part == 2 ? s->mip_width : s->width;
        const u8* bytes = part == 2 ? vm_base + s->mip_address
                                    : vm_base + s->guest_address + (size_t)part * s->pitch;
        fwrite(head, sizeof head, 1, f);
        fwrite(bytes, 1, count, f);
    }
    s_deform_dump_edges = 1;
}

/* Writes the brushes of the painter and the compared columns with the bytes
 * of both sides. The columns are not reset yet. */
static void deform_dump_frame(RsxDeformSurface* s, u64 frame)
{
    FILE* f = s_deform_dump_file;
    for (int slot = 0; slot < 2; slot++) {
        const DeformBrush* b = &s_deform_brush[slot];
        u32 head[6];
        if (!b->key || b->key == s->dumped_key[slot]) continue;
        s->dumped_key[slot] = b->key;
        head[0] = 0x42;
        head[1] = (u32)slot;
        head[2] = b->width;
        head[3] = b->height;
        head[4] = (u32)b->linear;
        head[5] = b->wrap_s | b->wrap_t << 4;
        fwrite(head, sizeof head, 1, f);
        fwrite(b->bytes, 1, (size_t)b->width * b->height, f);
    }
    qsort(s->paints, s->paint_n, sizeof *s->paints, deform_dump_order);
    u32 head[8] = { 0x46, (u32)frame, s->offset, 0, s->width, 0, s->height, 0 };
    for (u32 y = 0; y < s->height; y++) {
        u32 x0 = s->cols[2 * y], x1 = s->cols[2 * y + 1];
        if (x1 <= x0) continue;
        head[3]++;
        if (x0 < head[4]) head[4] = x0;
        if (x1 > head[5]) head[5] = x1;
        if (y < head[6]) head[6] = y;
        if (y + 1 > head[7]) head[7] = y + 1;
    }
    fwrite(head, sizeof head, 1, f);
    u32 j = 0;
    for (u32 y = 0; y < s->height; y++) {
        u32 x0 = s->cols[2 * y], x1 = s->cols[2 * y + 1];
        if (x1 <= x0) continue;
        fwrite(&y, sizeof y, 1, f);
        fwrite(&x0, sizeof x0, 1, f);
        fwrite(&x1, sizeof x1, 1, f);
        for (u32 x = x0; x < x1; x++) {
            size_t at = (size_t)y * s->pitch + x;
            DeformPaint* last = NULL;
            const DeformPaint* first = NULL;
            u32 paints = 0;
            while (j < s->paint_n && s->paints[j].at < at) j++;
            while (j < s->paint_n && s->paints[j].at == at) {
                last = &s->paints[j++];
                if (!first) first = last;
                paints++;
            }
            u8 bytes[8] = { s->ops[s_deform.op][at], vm_base[s->guest_address + at],
                            (u8)(paints > 255 ? 255 : paints), last ? last->dest : 0,
                            last ? last->brush : 0, last ? last->slot : 0, first ? first->dest : 0, 0 };
            float values[3] = { last ? last->u : 0.0f, last ? last->v : 0.0f,
                                last ? last->colour : 0.0f };
            int index[2] = { last ? last->kx : 0, last ? last->ky : 0 };
            fwrite(bytes, 1, 8, f);
            fwrite(values, sizeof values, 1, f);
            fwrite(index, sizeof index, 1, f);
        }
    }
    s_deform_dumped++;
    if (s_deform_dumped == s_deform_dump_frames) {
        u32 end = 0x58;
        fwrite(&end, sizeof end, 1, f);
    }
    fflush(f);
}

/* The performance clock in milliseconds: the t_ms column of the phase CSV
 * (perf_now in rsx_d3d12_backend.c). Its zero is the start of the system,
 * so the time of a run is the value minus the value of the first CSV row. */
static double deform_time_ms(void)
{
    return perf_now() * 1000.0;
}

/* Shadow mode. The totals after the last compared frame. */
static void deform_shadow_done(RsxDeformSurface* s)
{
    fprintf(stderr, "[DEFORM_SHADOW] done target=%08X frames=%llu texels=%llu diff=%llu"
                    " diffmax=%u t_ms=%.3f\n",
            s->offset, (unsigned long long)s->compare_frames,
            (unsigned long long)s->total_texels, (unsigned long long)s->total_diff,
            s->total_diffmax, deform_time_ms());
}

/* Shadow mode. The GPU surface of level 0 is not the resource of the last
 * start: off_rt_get created it again. The private copies start as the bytes
 * of the GPU surface. The frame does not compare, and it counts as one of
 * the RSX_DEFORM_LOG frames.
 *
 * off_rt_get fills a new GPU surface with 4 guest bytes a texel and a row
 * stride of 4 * width: a B8 target is RGBA8 on the host, and its value is
 * host byte 2. GPU texel (x, y) then starts with the guest byte at offset
 * 4 * (y * width + x) + 1, not with the guest byte of (x, y). So the GPU
 * surface does not start as guest memory, and the private copies must not
 * either. The sequence number is odd while the bytes change. */
static void deform_shadow_start(RsxDeformSurface* s, OffRT* level, u64 frame)
{
    u64 sequence = atomic_load_explicit(&s->sequence, memory_order_relaxed);
    atomic_store_explicit(&s->sequence, sequence + 1, memory_order_relaxed);
    cpu_surface_copy(level);
    size_t bytes = (size_t)s->pitch * s->height;
    for (int k = 0; k < RSX_DEFORM_OP_COUNT; k++)
        memcpy(s->ops[k], vm_base + s->guest_address, bytes);
    atomic_store_explicit(&s->sequence, sequence + 2, memory_order_release);
    s->paint_n = 0;
    for (u32 y = 0; y < s->height; y++) deform_columns_reset(s, y);
    s->level = level->res;
    s->compare_frame = frame;
    if (++s->compare_frames == s_deform.log_frames) deform_shadow_done(s);
    fprintf(stderr, "[DEFORM_SHADOW] start target=%08X frame=%llu: the private copies start as"
                    " the GPU bytes t_ms=%.3f\n",
            s->offset, (unsigned long long)frame, deform_time_ms());
}

/* Renderer thread, after a submitted batch. Copies the OffRT of level 0 to
 * guest memory (cpu_surface_copy waits for the GPU) and compares the columns
 * the painter changed since the last compare. A target compares at most once
 * a frame and RSX_DEFORM_LOG frames in all (300). The first batch end that
 * finds the GPU surface, and each one after the backend created the GPU
 * surface again, starts the private copies (deform_shadow_start). The dump
 * holds the frames with a difference. Row 0 of level 1 is not compared: the
 * emulator does not render it, because the mip pass of the capture has
 * positions that are not finite. [DEFORM_WHEEL] holds the two bytes of it
 * that the game reads. */
static void deform_shadow_compare(RsxDeformSurface* s)
{
    /* An empty record must not start copies: the start would make it live
     * with the binding of a target that is gone. */
    if (!s->ops[0] || !atomic_load_explicit(&s->sequence, memory_order_relaxed)
        || s->compare_frames >= s_deform.log_frames) return;
    u64 frame = s_d3d.frame_count;
    if (frame == s->compare_frame) return;      /* at most one compare a frame */
    OffRT* level = deform_off_rt(s->guest_address);
    if (!level) return;
    if (level->res != s->level) {
        deform_shadow_start(s, level, frame);
        return;
    }
    u32 rows = 0;
    for (u32 y = 0; y < s->height; y++) rows += s->cols[2 * y + 1] > s->cols[2 * y];
    if (!rows) return;
    s->compare_frame = frame;
    s->compare_frames++;
    DeformDiff diff = { 0, 0, 0, 0, 0, 0, 0 };
    u64 op_equal[RSX_DEFORM_OP_COUNT] = { 0 };
    cpu_surface_copy(level);
    for (u32 y = 0; y < s->height; y++) {
        u32 x0 = s->cols[2 * y], x1 = s->cols[2 * y + 1];
        if (x1 <= x0) continue;
        size_t at = (size_t)y * s->pitch + x0;
        const u8* gpu = vm_base + s->guest_address + at;
        for (u32 k = 0; k < RSX_DEFORM_OP_COUNT; k++)
            for (u32 x = 0; x < x1 - x0; x++)
                op_equal[k] += gpu[x] == s->ops[k][at + x];
        deform_diff(&diff, s->ops[s_deform.op] + at, gpu, x1 - x0, s->guest_address + (u32)at);
    }
    if (diff.texels)
        atomic_store_explicit(&s->compared, 1, memory_order_relaxed);
    if (s_deform_dump_file && diff.texels != diff.equal && diff.diffmax >= s_deform_dump_min
        && s_deform_dumped < s_deform_dump_frames) {
        if (!s_deform_dump_edges) deform_dump_edges(s);
        deform_dump_frame(s, frame);
    }
    for (u32 y = 0; y < s->height; y++) deform_columns_reset(s, y);
    s->paint_n = 0;
    s->total_texels += diff.texels;
    s->total_diff += diff.texels - diff.equal;
    if (diff.diffmax > s->total_diffmax) s->total_diffmax = diff.diffmax;
    fprintf(stderr, "[DEFORM_SHADOW] frame=%llu target=%08X texels=%llu equal=%llu diff1=%llu"
                    " diffmax=%u first=%08X cpu=%u gpu=%u",
            (unsigned long long)frame, s->offset, (unsigned long long)diff.texels,
            (unsigned long long)diff.equal, (unsigned long long)diff.diff1, diff.diffmax,
            diff.first, diff.cpu, diff.gpu);
    for (int k = 0; k < RSX_DEFORM_OP_COUNT; k++)
        fprintf(stderr, " op_%s=%llu", s_deform_ops[k].name, (unsigned long long)op_equal[k]);
    if (s_deform_dump_file) fprintf(stderr, " dump=%llu", (unsigned long long)s_deform_dumped);
    fprintf(stderr, " t_ms=%.3f\n", deform_time_ms());
    if (s->compare_frames == s_deform.log_frames) deform_shadow_done(s);
}

/* ---------------------------------------------------------------------------
 * D. Reads of the game.
 *
 * rsx_deform_sample() is the native GetDepth of the game
 * (src/motorstorm/deformation_query.cpp). GetDepth reads four bytes of the
 * surface at guest address `address`: byte k is at guest address
 * address + offsets[k]. The function writes the bytes that the CPU buffer
 * holds: level 0 and row 0 of level 1, to the end of its pitch. It returns
 * how many it wrote. A read of the last row of level 0 takes its lower two
 * bytes from row 0 of level 1. In the right half of the surface these are the
 * bytes between the last texel and the pitch. Before, the function did not
 * give them: each such read went to vm_read_snapshot and waited there for the
 * renderer to end the frame. The
 * count is 0 when no record holds the surface, the buffer is off, or the
 * record changes for more than 50 ms. The caller then reads the guest
 * memory. A record that the renderer changes now (a paint) ends first: the
 * read waits (deform_sequence_even). In the mode on level 0 is in guest
 * memory, so the read paths of rsx_cpu_surface.inc serve the other reads of
 * the game.
 *
 * rsx_deform_wheel_log() writes the line of the shadow mode for one read:
 *   [DEFORM_WHEEL] frame= x= y= level= cpu= gpu= t_ms=
 * x, y          the texel of the first byte in level 0
 * level         the sample mode of the read: point or bilinear
 * t_ms          the performance clock in milliseconds (deform_time_ms)
 * cpu, gpu      the four bytes: cpu of the private copy, gpu of the readback
 * The first line is the first read after a compare that found painted texels.
 * The lines stop after RSX_DEFORM_LOG frames.
 *
 * deform_row_stats_print() writes the count of the reads that take a byte
 * from behind the last texel of row 0 of level 1:
 *   [DEFORMROW] rows= from_cpu=
 * rows          the reads that take at least one byte from there
 * from_cpu      those of the buffer mode that give four bytes: the game
 *               reads no GPU surface. A read of the shadow mode counts in
 *               rows only: the game reads a snapshot there.
 * The line prints at the first such read and then at each 1024th, and at the
 * end of the process.
 */
/* ---- the wait of a read for the end of a paint ---- */

/* Game thread. The record of a listed target that holds the guest address
 * while the renderer changes it now, or 0. deform_surface_of() does not
 * give that record. */
static RsxDeformSurface* deform_surface_changing(u32 address)
{
    for (int i = 0; i < s_deform.n_offsets; i++) {
        RsxDeformSurface* s = &s_deform_surface[i];
        if ((atomic_load_explicit(&s->sequence, memory_order_relaxed) & 1) && s->guest_address == address)
            return s;
    }
    return NULL;
}

static _Atomic u64 s_deform_sample_waits, s_deform_sample_timeouts, s_deform_sample_wait_us_max;

/* Game thread. The sequence number of s when the renderer changes the
 * record no more, or 0 after RSX_DEFORM_SAMPLE_WAIT_S. The renderer paints
 * the record on its own thread (deform_paint) and waits for nothing there.
 * The read waits for the end of the paint. Before, the read returned 0 at
 * once and the game read the GPU surface: that read waits for the next FIFO
 * boundary of the renderer, 80 ms in a race with RSX_DRAIN_OVERLAP=1 (run
 * D25). After the bound the caller reads the GPU surface, which is always
 * correct. */
#define RSX_DEFORM_SAMPLE_WAIT_S 0.050
static u64 deform_sequence_even(RsxDeformSurface* s)
{
    u64 sequence = atomic_load_explicit(&s->sequence, memory_order_acquire);
    if (!(sequence & 1)) return sequence;
    double start = perf_now();
    while ((sequence = atomic_load_explicit(&s->sequence, memory_order_acquire)) & 1) {
        if (perf_now() - start >= RSX_DEFORM_SAMPLE_WAIT_S) {
            (void)atomic_fetch_add_explicit(&s_deform_sample_timeouts, 1, memory_order_relaxed);
            return 0;
        }
        rsx_deform_yield();
    }
    u64 us = (u64)((perf_now() - start) * 1000000.0);
    u64 seen = atomic_load_explicit(&s_deform_sample_wait_us_max, memory_order_relaxed);
    while (us > seen
           && !atomic_compare_exchange_weak_explicit(&s_deform_sample_wait_us_max, &seen, us,
                                                      memory_order_relaxed, memory_order_relaxed)) {
    }
    u64 waits = atomic_fetch_add_explicit(&s_deform_sample_waits, 1, memory_order_relaxed) + 1;
    if ((waits & 255) == 1)   /* the first wait, then each 256th */
        fprintf(stderr, "[DEFORM_SAMPLE] waits=%llu timeouts=%llu wait_us_max=%llu\n",
                (unsigned long long)waits,
                (unsigned long long)atomic_load_explicit(&s_deform_sample_timeouts, memory_order_relaxed),
                (unsigned long long)us);
    return sequence;
}

/* Game thread. The reads of rsx_deform_sample that take a byte from behind
 * the last texel of row 0 of level 1: their count, and the count of those
 * of the buffer mode that give four bytes. The line of the file header
 * prints here. */
static _Atomic u64 s_deform_row_reads, s_deform_row_from_cpu;

static void deform_row_stats_print(void)
{
    fprintf(stderr, "[DEFORMROW] rows=%llu from_cpu=%llu\n",
            (unsigned long long)atomic_load_explicit(&s_deform_row_reads, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&s_deform_row_from_cpu, memory_order_relaxed));
}

int rsx_deform_sample(uint32_t address, const uint32_t offsets[4], unsigned char out[4])
{
    int mode = rsx_deform_mode();
    if (mode == 0) return 0;
    RsxDeformSurface* s = deform_surface_of(address, 0);
    if (!s && mode == 1) s = deform_surface_changing(address);
    if (!s || s->guest_address != address) return 0;
    for (int tries = 0; tries < 4096; tries++) {
        u64 sequence = atomic_load_explicit(&s->sequence, memory_order_acquire);
        if (sequence & 1) {
            /* The renderer changes the record now. */
            if (mode != 1) continue;
            sequence = deform_sequence_even(s);
        }
        /* The bound of the wait, or another track took the record. */
        if (!sequence || s->guest_address != address) return 0;
        const u8* image = deform_image(s), *mip = deform_mip_bytes(s);
        u64 begin = s->guest_address, end = begin + (u64)s->pitch * s->height;
        u64 mip_begin = s->mip_address, mip_end = mip_begin + s->mip_width;
        int count = 0, from_row = 0;
        for (int k = 0; k < 4; k++) {
            u64 at = (u64)address + offsets[k];
            if (at >= begin && at < end) out[count++] = image[at - begin];
            else if (at >= mip_begin && at < mip_end) out[count++] = mip[at - mip_begin];
            /* The rest of that row. Level 1 has half the texels and the same
             * pitch: no draw and no surface copy writes these bytes, so the
             * guest memory holds them in every mode. */
            else if (at >= mip_end && at < mip_begin + s->pitch) {
                out[count++] = vm_base[at];
                from_row++;
            }
        }
        if (atomic_load_explicit(&s->sequence, memory_order_acquire) != sequence) continue;
        if (from_row) {
            /* The count line: at the first such read, then at each 1024th. */
            u64 reads = atomic_fetch_add_explicit(&s_deform_row_reads, 1, memory_order_relaxed) + 1;
            /* Only the buffer mode (1) gives the four bytes to the game
             * without a GPU read. The shadow mode (2) reads a snapshot and
             * compares: its reads count in rows only. */
            if (mode == 1 && count == 4)
                atomic_fetch_add_explicit(&s_deform_row_from_cpu, 1, memory_order_relaxed);
            if (reads == 1 || reads % 1024 == 0) deform_row_stats_print();
        }
        return count;
    }
    return 0;
}

static _Atomic u64 s_deform_wheel_frame, s_deform_wheel_frames;

void rsx_deform_wheel_log(uint32_t address, uint32_t offset, const char* level,
                          const unsigned char cpu[4], const unsigned char gpu[4])
{
    if (rsx_deform_mode() != 2) return;
    /* The lines start with the first compare that found painted texels: the
     * reads before it give no information on the paint. */
    RsxDeformSurface* s = deform_surface_of(address, 0);
    if (!s || !atomic_load_explicit(&s->compared, memory_order_relaxed)) return;
    /* One count a frame: the first line of a frame steps the counter. */
    u64 frame = s_d3d.frame_count;
    u64 seen = atomic_load_explicit(&s_deform_wheel_frame, memory_order_relaxed);
    while (seen != frame
           && !atomic_compare_exchange_weak_explicit(&s_deform_wheel_frame, &seen, frame,
                                                      memory_order_relaxed, memory_order_relaxed)) {
    }
    if (seen != frame)
        atomic_fetch_add_explicit(&s_deform_wheel_frames, 1, memory_order_relaxed);
    if (atomic_load_explicit(&s_deform_wheel_frames, memory_order_relaxed) > s_deform.log_frames) return;
    u32 pitch = s->pitch;
    fprintf(stderr, "[DEFORM_WHEEL] frame=%llu x=%u y=%u level=%s cpu=%02X%02X%02X%02X"
                    " gpu=%02X%02X%02X%02X t_ms=%.3f\n",
            (unsigned long long)frame, offset % pitch, offset / pitch,
            level, cpu[0], cpu[1], cpu[2], cpu[3], gpu[0], gpu[1], gpu[2], gpu[3],
            deform_time_ms());
}

#ifndef _WIN32
#include <sched.h>
#endif

/* Lets the renderer thread run while the game thread waits for the end of a
 * paint (deform_sequence_even). */
void rsx_deform_yield(void)
{
#ifdef _WIN32
    SwitchToThread();
#else
    sched_yield();
#endif
}

/* Backend init, after cpu_surface_init: the hooks of the read paths, and the
 * count line of the row reads at the end of the process. */
static void rsx_deform_init(void)
{
    s_cpu_surface_deform.serve = rsx_deform_serve_range;
    s_cpu_surface_deform.owned = rsx_deform_owned;
    s_cpu_surface_deform.sequence = rsx_deform_sequence;
    s_cpu_surface_deform.drawn = rsx_deform_target_drawn;
    atexit(deform_row_stats_print);
}

/* Hook of the backend: after cpu_surface_frame_complete(), when a batch is
 * submitted and its queued reads are served. Shadow mode only. */
static void rsx_deform_batch_end(void)
{
    if (!deform_on() || !s_deform.shadow) return;
    for (int i = 0; i < s_deform.n_offsets; i++) deform_shadow_compare(&s_deform_surface[i]);
}

/* Hook of the backend: after the clear record fields are set in d3d12_clear
 * or record_surface_clear, and next to cpu_surface_capture(dr) at the three
 * draw record sites. first and count are the arguments of the draw, indexed
 * is 1 when the vertices come through the guest index array, and primitive
 * is the RSX primitive type of the draw (0 for a clear). */
static void rsx_deform_capture(D3D12DrawRecord* dr, u32 first, u32 count, int indexed,
                               u32 primitive, u32 prior_vertices)
{
    if (!deform_on()) return;
    dr->cpu_painted = 0;   /* a slot of the record table keeps its old value */
    if (s_deform.buffer) deform_paint(dr, first, count, indexed, primitive, prior_vertices);
    if (!s_deform.capture) return;
    if (!s_deform_capture.file[DEFORM_CAPTURE_DRAWS]) {
        if (!deform_capture_open(DEFORM_CAPTURE_DRAWS)) {
            s_deform.capture = 0;
            return;
        }
        fprintf(stderr, "[DEFORM_CAPTURE] on: %d target%s, first %u records\n",
                s_deform.n_offsets, s_deform.n_offsets == 1 ? "" : "s",
                (u32)RSX_DEFORM_CAPTURE_MAX);
    }
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!st) return;
    s_deform_capture.fifo++;
    if (deform_listed(dr->rt_off) || deform_listed(dr->rt_mrt[0])
        || deform_listed(dr->rt_mrt[1]) || deform_listed(dr->rt_mrt[2])) {
        if (s_deform_capture.count[DEFORM_CAPTURE_DRAWS] >= RSX_DEFORM_CAPTURE_MAX) return;
        deform_capture_record(DEFORM_CAPTURE_DRAWS, dr, st, first, count, indexed);
        if (s_deform_capture.count[DEFORM_CAPTURE_DRAWS] == RSX_DEFORM_CAPTURE_MAX)
            fprintf(stderr, "[DEFORM_CAPTURE] full: %u records written\n",
                    (u32)RSX_DEFORM_CAPTURE_MAX);
        /* The chain starts with the record that follows the first one of the dump. */
        if (s_deform.chain && !s_deform_capture.chain_started) {
            s_deform_capture.chain_started = 1;
            deform_capture_open(DEFORM_CAPTURE_CHAIN);
        }
        return;
    }
    if (!s_deform_capture.file[DEFORM_CAPTURE_CHAIN]
        || s_deform_capture.count[DEFORM_CAPTURE_CHAIN] >= RSX_DEFORM_CHAIN_MAX)
        return;
    deform_capture_record(DEFORM_CAPTURE_CHAIN, dr, st, first, count, indexed);
    if (s_deform_capture.count[DEFORM_CAPTURE_CHAIN] == RSX_DEFORM_CHAIN_MAX)
        fprintf(stderr, "[DEFORM_CAPTURE] chain: %u records written\n",
                (u32)RSX_DEFORM_CHAIN_MAX);
}
