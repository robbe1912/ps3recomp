/*
 * ps3recomp - RSX Command Buffer Processor
 *
 * Parses NV47xx GPU methods from the command buffer and updates RSX state.
 * Dispatches to the registered graphics backend for actual rendering.
 *
 * Command buffer format (NV47xx FIFO):
 *   Each command is a 32-bit header followed by N data words.
 *   Header format: [31:29] type | [28:18] count | [17:13] subchannel | [12:2] method | [1:0] flags
 *
 *   Type 0 (increasing): method, method+4, method+8, ... for each data word
 *   Type 2 (non-increasing): same method repeated for each data word
 *   Type 1 (jump): jump to address in data
 *   Type 3 (call/return): call/return from subroutine
 */

#include "rsx_commands.h"
#include "rsx_fifo_block.h"     /* rsx_process_block -- the FIFO block decode (issue 333) */
#include "ps3emu/milestone.h"   /* ps3_ms -- boot milestone log */
#include <time.h>               /* time -- one histogram line per wall second */
#include <stdio.h>
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include "../../runtime/memory/vm.h"    /* VM_HLE_INJECT_BASE */

/* The cold half of the method ladder: never inlined into the hot function. */
#if defined(_MSC_VER)
#define RSX_COLD_NOINLINE __declspec(noinline)
#else
#define RSX_COLD_NOINLINE __attribute__((noinline))
#endif

/* ---------------------------------------------------------------------------
 * Global backend
 * -----------------------------------------------------------------------*/

static rsx_backend* s_backend = NULL;

/* Last NV406E_SET_REFERENCE value seen in the FIFO. The title writes a
 * reference then spins on the GCM control register's `ref` field until the RSX
 * reports it as reached; cellGcmSys mirrors this into the guest control
 * register after each drain so those waits (cellGcmFinish / wait-label) unblock. */
u32 g_rsx_last_reference = 0;
void (*g_rsx_before_progress)(int what);

void rsx_set_backend(rsx_backend* backend)
{
    s_backend = backend;
}

rsx_backend* rsx_get_backend(void)
{
    return s_backend;
}

static void rsx_dispatch_init(void);
static RSX_COLD_NOINLINE int rsx_process_method_cold(rsx_state* state, u32 method, u32 data);

/* ---------------------------------------------------------------------------
 * State initialization
 * -----------------------------------------------------------------------*/

void rsx_state_init(rsx_state* state)
{
    rsx_dispatch_init();
    memset(state, 0, sizeof(rsx_state));
    /* RSX reset value for the constant vertex attributes is (0,0,0,1); a zeroed
     * struct would leave w at 0. */
    for (int _i = 0; _i < RSX_MAX_VERTEX_ATTRIBS; _i++)
        state->vertex_data4f[_i][3] = 1.0f;

    /* Default viewport */
    state->viewport_w = 1280;
    state->viewport_h = 720;
    state->clip_min = 0.0f;
    state->clip_max = 1.0f;

    /* Default scissor */
    state->scissor_w = 4096;
    state->scissor_h = 4096;

    /* Default depth */
    state->depth_func = 1; /* LESS */
    state->depth_mask = 1;

    /* Default cull */
    state->cull_face = 1; /* BACK */
    state->front_face = 0; /* CW */

    /* Default color mask: all channels writable (A|R|G|B) */
    state->color_mask = 0x01010101;

    /* Default stencil: sensible initial values */
    state->stencil_func = 0x0207; /* ALWAYS */
    state->stencil_ref = 0;
    state->stencil_mask = 0xFF;
    state->stencil_write_mask = 0xFF;
    state->stencil_op_fail = 0x1E00;  /* KEEP */
    state->stencil_op_zfail = 0x1E00; /* KEEP */
    state->stencil_op_zpass = 0x1E00; /* KEEP */

    /* Default alpha test */
    state->alpha_func = 0x0207; /* ALWAYS */
    state->alpha_ref = 0;

    /* Default fog: linear, both params zero (the factor a program reads
     * stays whatever the title programs before it samples FOGC). */
    state->fog_mode = 0x2601;
    state->fog_param0 = 0;
    state->fog_param1 = 0;

    /* Default shader control: 32-bit colour exports (r0..) -- matches every
     * title that never programs the register. */
    state->shader_control = CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;

    /* Mark everything dirty */
    state->surface_dirty = 1;
    state->viewport_dirty = 1;
    state->blend_dirty = 1;
    state->depth_dirty = 1;
    state->stencil_dirty = 1;
    state->texture_dirty = 1;
    state->vertex_dirty = 1;
    state->color_mask_dirty = 1;
    state->alpha_dirty = 1;
    state->shader_dirty = 1;
}

/* ---------------------------------------------------------------------------
 * Method processing
 * -----------------------------------------------------------------------*/

static int process_surface_method(rsx_state* state, u32 method, u32 data)
{
    switch (method) {
    case NV4097_SET_CONTEXT_DMA_COLOR_A: state->surface_color_dma[0]=data; state->surface_dirty=1; return 0;
    case NV4097_SET_CONTEXT_DMA_COLOR_B: state->surface_color_dma[1]=data; state->surface_dirty=1; return 0;
    case NV4097_SET_CONTEXT_DMA_COLOR_C: state->surface_color_dma[2]=data; state->surface_dirty=1; return 0;
    case NV4097_SET_CONTEXT_DMA_COLOR_D: state->surface_color_dma[3]=data; state->surface_dirty=1; return 0;
    case NV4097_SET_SURFACE_FORMAT:
        state->surface_format = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_CLIP_HORIZONTAL:
        state->surface_clip_x = data & 0xFFFF;
        state->surface_clip_w = (data >> 16) & 0xFFFF;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_CLIP_VERTICAL:
        state->surface_clip_y = data & 0xFFFF;
        state->surface_clip_h = (data >> 16) & 0xFFFF;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_AOFFSET:
        state->surface_color_offset[0] = data;
        { static int _s = -1; if (_s < 0) _s = getenv("SURFDBG") ? 1 : 0;
          static unsigned _seen[32]; static int _n = 0;
          if (_s) { int f = 0; for (int k = 0; k < _n; k++) if (_seen[k] == data) f = 1;
              if (!f && _n < 32) { _seen[_n++] = data;
                  fprintf(stderr, "[SURF] color offset -> 0x%08X%c", data, 10); } } }
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_BOFFSET:
        state->surface_color_offset[1] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_COFFSET:
        state->surface_color_offset[2] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_DOFFSET:
        state->surface_color_offset[3] = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_ZETA_OFFSET:
        state->surface_zeta_offset = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_COLOR_TARGET:
        { static int _ct=0; if (_ct++ < 24 && getenv("RTT_DUMP"))
            fprintf(stderr, "[RSXCT] color_target=0x%X offA=0x%X offB=0x%X offC=0x%X offD=0x%X%s",
                    data, state->surface_color_offset[0], state->surface_color_offset[1],
                    state->surface_color_offset[2], state->surface_color_offset[3], "\n"); }
        state->color_target = data;
        state->surface_dirty = 1;
        return 0;
    case NV4097_SET_SURFACE_PITCH_A:
        state->surface_color_pitch[0] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_B:
        state->surface_color_pitch[1] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_C:
        state->surface_color_pitch[2] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_D:
        state->surface_color_pitch[3] = data;
        return 0;
    case NV4097_SET_SURFACE_PITCH_Z:
        state->surface_zeta_pitch = data;
        return 0;
    default:
        return -1;
    }
}

/* ---------------------------------------------------------------------------
 * Texture method processing
 *
 * Texture registers are laid out in 16 units, each spanning 0x20 bytes:
 *   Unit 0: 0x1A00..0x1A1C
 *   Unit 1: 0x1A20..0x1A3C
 *   ...
 *   Unit N: 0x1A00 + N*0x20 .. 0x1A1C + N*0x20
 * -----------------------------------------------------------------------*/

static int process_texture_method(rsx_state* state, u32 method, u32 data)
{
    /* Compute texture unit index and register offset within the unit */
    u32 base = method - NV4097_SET_TEXTURE_OFFSET; /* 0x1A00 */
    u32 unit = base / 0x20;
    u32 reg  = base % 0x20;

    if (unit >= RSX_MAX_TEXTURES)
        return -1;

    rsx_texture_state* tex = &state->textures[unit];

    switch (reg) {
    case 0x00: /* TEXTURE_OFFSET */
        tex->offset = data;
        break;
    case 0x04: /* TEXTURE_FORMAT */
        tex->format = data;
        break;
    case 0x08: /* TEXTURE_ADDRESS (wrap S/T/R) */
        tex->address = data;
        break;
    case 0x0C: /* TEXTURE_CONTROL0 (enable, min/max LOD, max aniso) */
        tex->control0 = data;
        break;
    case 0x10: /* TEXTURE_CONTROL1 (remap) */
        tex->control1 = data;
        break;
    case 0x14: /* TEXTURE_FILTER (bias, min/mag filter) */
        tex->filter = data;
        break;
    case 0x18: /* TEXTURE_IMAGE_RECT (width << 16 | height) */
        tex->image_rect = data;
        break;
    case 0x1C: /* TEXTURE_BORDER_COLOR */
        tex->border_color = data;
        break;
    default:
        return -1;
    }

    tex->dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* Vertex texture unit block: 0x0900 + unit*0x20, eight words. Same order as a
 * fragment unit's except at +0x10, which is CONTROL3 (the row pitch) rather
 * than CONTROL1 (the component crossbar) -- a vertex unit has no crossbar. */
static int process_vertex_texture_method(rsx_state* state, u32 method, u32 data)
{
    u32 base = method - NV4097_SET_VERTEX_TEXTURE_OFFSET;
    u32 unit = base / 0x20;
    u32 reg  = base % 0x20;

    if (unit >= RSX_MAX_VERTEX_TEXTURES)
        return -1;

    rsx_texture_state* tex = &state->vertex_textures[unit];

    switch (reg) {
    case 0x00: tex->offset       = data; break;
    case 0x04: tex->format       = data; break;
    case 0x08: tex->address      = data; break;
    case 0x0C: tex->control0     = data; break;
    case 0x10: tex->control3     = data; break;   /* CONTROL1's slot */
    case 0x14: tex->filter       = data; break;
    case 0x18: tex->image_rect   = data; break;
    case 0x1C: tex->border_color = data; break;
    default:
        return -1;
    }

    tex->dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* SET_TEXTURE_CONTROL3: 0x1840 + unit*4, one word per unit rather than a slot
 * in the 0x20-byte unit block. */
static int process_texture_control3(rsx_state* state, u32 method, u32 data)
{
    u32 unit = (method - NV4097_SET_TEXTURE_CONTROL3) / 4;
    if (unit >= RSX_MAX_TEXTURES)
        return -1;
    state->textures[unit].control3 = data;
    state->textures[unit].dirty = 1;
    state->texture_dirty = 1;
    return 0;
}

/* ---------------------------------------------------------------------------
 * Vertex attribute method processing
 *
 * FORMAT registers: 0x1740 + attrib*4  (16 attributes)
 * OFFSET registers: 0x1680 + attrib*4  (16 attributes)
 * -----------------------------------------------------------------------*/

static int process_vertex_attrib_method(rsx_state* state, u32 method, u32 data)
{
    if (method >= NV4097_SET_VERTEX_DATA_ARRAY_FORMAT &&
        method < NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + RSX_MAX_VERTEX_ATTRIBS * 4) {
        u32 index = (method - NV4097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4;
        rsx_vertex_attrib* attr = &state->vertex_attribs[index];

        /*
         * Format register layout:
         *   [3:0]   type   (float, half, ubyte, short, etc.)
         *   [7:4]   size   (number of components: 1-4)
         *   [15:8]  stride (bytes between consecutive elements)
         *   [16]    enable
         */
        attr->type      = data & 0xF;
        attr->size      = (data >> 4) & 0xF;
        attr->stride    = (data >> 8) & 0xFF;
        attr->frequency = (data >> 16) & 0xFFFF;   /* instancing divisor */
        /* SIZE (the component count) is what enables the attribute: NV4097 uses
         * size == 0 to mean "this array is off". Keying off `type` instead marked
         * every unused slot enabled-with-zero-components, because PSGL writes a
         * bare type (e.g. 0x00000002 = float32, size 0, stride 0) into the slots
         * it is NOT using -- so the input layout was built from 16 attributes of
         * which most were degenerate, and the draws rasterized nothing. */
        attr->enabled   = (attr->size != 0);
        attr->format    = data;
        state->vertex_dirty = 1;
        return 0;
    }

    if (method >= NV4097_SET_VERTEX_DATA_ARRAY_OFFSET &&
        method < NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + RSX_MAX_VERTEX_ATTRIBS * 4) {
        u32 index = (method - NV4097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4;
        state->vertex_attribs[index].offset = data;
        state->vertex_dirty = 1;
        return 0;
    }

    return -1;
}

/* ---------------------------------------------------------------------------
 * Main method dispatch
 * -----------------------------------------------------------------------*/

/* RSX_METHOD_STATS=1: count the words by method. Once per second of wall
 * time one line holds the methods with the most words. Off: one static test
 * per word. The table index is the method offset divided by four. */
#define RSX_METHOD_STATS_SLOTS 2048
static u32 s_method_words[RSX_METHOD_STATS_SLOTS];
static int rsx_method_stats_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_METHOD_STATS"); on = e ? atoi(e) : 0; }
    return on;
}
static void rsx_method_stats_line(void)
{
    unsigned long long total = 0;
    for (u32 i = 0; i < RSX_METHOD_STATS_SLOTS; i++) total += s_method_words[i];
    fprintf(stderr, "[rsxmstat] words=%llu", total);
    /* the 24 methods with the most words */
    for (int n = 0; n < 24; n++) {
        u32 best = 0;
        for (u32 i = 1; i < RSX_METHOD_STATS_SLOTS; i++)
            if (s_method_words[i] > s_method_words[best]) best = i;
        if (!s_method_words[best]) break;
        fprintf(stderr, " 0x%04X=%u", best * 4u, s_method_words[best]);
        s_method_words[best] = 0;
    }
    fprintf(stderr, "\n");
    memset(s_method_words, 0, sizeof s_method_words);
}
static void rsx_method_stats_word(u32 method)
{
    static unsigned long long since;
    static time_t last_s;
    const u32 index = method >> 2;
    if (index < RSX_METHOD_STATS_SLOTS) ++s_method_words[index];
    /* The clock after each 16,384 words: no line per word, and at the rate of
     * the race (about 60,000 words per second) one line per wall second. */
    if (++since < 16384) return;
    since = 0;
    const time_t now = time(NULL);
    if (last_s && now != last_s) rsx_method_stats_line();
    last_s = now;
}
/* Dispatch table of rsx_process_method (issue 333). Index: method >> 2.
 * K_LADDER (0) sends the word to the ladder of the function, which stays the
 * reference for every method. A hot kind jumps to the same handler inside the
 * ladder. A word that reaches the end of the ladder returns -1 and writes
 * nothing: its slot becomes K_NONE, and the next word of that method returns
 * at once. Every block of the ladder returns, so -1 does not depend on the
 * data. check_rsx_decode_table.py holds the two paths equal for each slot.
 * RSX_DECODE_TABLE=0 keeps every slot at K_LADDER. */
#define RSX_METHOD_SLOTS 8192
enum { K_LADDER = 0, K_NONE, K_VP_LOAD, K_VP_START, K_VP_WORD,
       K_ATTRIB, K_TEX, K_TEX_CONTROL3, K_BEGIN_END, K_DRAW_ARRAYS, K_DRAW_INDEX };
static unsigned char s_kind[RSX_METHOD_SLOTS];
static int s_decode_table = 0;
static int s_method_stats = 0;

static void rsx_kind_fill(u32 first, u32 methods, unsigned char kind)
{
    for (u32 m = first; m < first + methods * 4u; m += 4) s_kind[m >> 2] = kind;
}

/* Runs in rsx_state_init, before the thread of the FIFO starts. Every caller
 * passes a method of at most 15 bits, so the index stays inside the table. */
static void rsx_dispatch_init(void)
{
    const char* e;
    s_method_stats = rsx_method_stats_on();
    e = getenv("RSX_DECODE_TABLE");
    s_decode_table = !(e && !strcmp(e, "0"));
    memset(s_kind, 0, sizeof s_kind);
    if (!s_decode_table) return;
    s_kind[NV4097_SET_TRANSFORM_PROGRAM_LOAD >> 2] = K_VP_LOAD;
    s_kind[NV4097_SET_TRANSFORM_PROGRAM_START >> 2] = K_VP_START;
    rsx_kind_fill(NV4097_SET_TRANSFORM_PROGRAM, 32, K_VP_WORD);
    rsx_kind_fill(0x1740, RSX_MAX_VERTEX_ATTRIBS, K_ATTRIB);   /* vertex attrib FORMAT */
    rsx_kind_fill(0x1680, RSX_MAX_VERTEX_ATTRIBS, K_ATTRIB);   /* vertex attrib OFFSET */
    rsx_kind_fill(0x1A00, RSX_MAX_TEXTURES * 8, K_TEX);        /* 0x20 bytes per texture */
    rsx_kind_fill(NV4097_SET_TEXTURE_CONTROL3, RSX_MAX_TEXTURES, K_TEX_CONTROL3);
    s_kind[NV4097_SET_BEGIN_END >> 2] = K_BEGIN_END;
    s_kind[NV4097_DRAW_ARRAYS >> 2] = K_DRAW_ARRAYS;
    s_kind[NV4097_DRAW_INDEX_ARRAY >> 2] = K_DRAW_INDEX;
}

/* process_surface_method returns -1 for a method outside its switch, before it
 * writes. The result depends on the method alone, so the slot is trained. */
static inline int rsx_train_none(u32 method, int result)
{
    if (s_decode_table && result < 0) s_kind[method >> 2] = K_NONE;
    return result;
}

/* One value per microcode word, for all states. */
static u64 s_vp_ucode_epoch;
/* Vertex program packet: the words of one inline array packet of the FIFO
 * with increasing methods, all inside NV4097_SET_TRANSFORM_PROGRAM, in one
 * copy. This title uploads its vertex programs again for most draws. The
 * state after the packet equals the state after rsx_process_method per word:
 * the bytes, the write cursor, the highest byte, the epoch and the dirty
 * flag. check_rsx_program_packets.py holds the two equal. Returns 1 when it
 * applied the packet. Returns 0 when a debug switch prints per word, or when
 * the words do not all fit: the caller runs the per-word loop. */
int rsx_transform_program_packet(rsx_state* state, u32 method, const u32* words, u32 count)
{
    static int s_program_packet_off = -1;
    if (s_program_packet_off < 0)
        s_program_packet_off = (getenv("RSX_TRACE") || getenv("RSX_METHOD_STATS")) ? 1 : 0;
    const u32 base = NV4097_SET_TRANSFORM_PROGRAM;
    const u32 span = NV4097_SET_TRANSFORM_PROGRAM_DWORDS * 4u;
    if (s_program_packet_off || !count || count > NV4097_SET_TRANSFORM_PROGRAM_DWORDS || method < base ||
        method - base >= span || method - base + (count - 1u) * 4u >= span)
        return 0;
    const u32 w = state->vp_ucode_write;
    const u32 bytes = count * 4u;
    if (w > sizeof(state->vp_ucode) - bytes) return 0;
    u8* out = state->vp_ucode + w;
    for (u32 i = 0; i < count; i++) {   /* little-endian bytes, as in the per-word path */
        const u32 v = words[i];
        const u8 b[4] = { (u8)v, (u8)(v >> 8), (u8)(v >> 16), (u8)(v >> 24) };
        memcpy(out + i * 4u, b, 4);
    }
    state->vp_ucode_write = w + bytes;
    if (w + bytes > state->vp_ucode_bytes) state->vp_ucode_bytes = w + bytes;
    s_vp_ucode_epoch += count;
    state->vp_ucode_epoch = s_vp_ucode_epoch;
    state->vp_dirty = 1;
    return 1;
}
/* Transform constant packet (issue 333): the words of one inline array
 * packet of the FIFO with increasing methods, all inside
 * NV4097_SET_TRANSFORM_CONSTANT, in one loop and one update of the write
 * counters. The state after the packet equals the state after
 * rsx_process_method per word: the bytes, vertex_constants_lo and hi,
 * vertex_constants_seq, and the sequence of each slot (the value after its
 * last word). check_rsx_const_packets.py holds the two equal.
 * One word costs about 7 ns in the per-word path and about 1.7 ns here (host,
 * Zen 3). Returns 1 when it applied the packet. Returns 0 when a debug switch
 * prints per word, or when the words do not all land in a slot: the caller
 * runs the per-word loop. */
int rsx_transform_constant_packet(rsx_state* state, u32 method, const u32* words, u32 count)
{
    /* The debug switches of the constant branch of rsx_process_method read
     * each word: TCONST_ALL and TCONST_MAX act only with TCONST_DBG. */
    static int s_packet_off = -1;
    if (s_packet_off < 0) {
        s_packet_off = (getenv("RSX_TRACE") || getenv("RSX_METHOD_STATS") ||
                        getenv("TCONST_DBG") || getenv("SEQ_DBG")) ? 1 : 0;
    }
    const u32 base = NV4097_SET_TRANSFORM_CONSTANT;
    const u32 span = NV4097_SET_TRANSFORM_CONSTANT_DWORDS * 4u;
    if (s_packet_off || !count || count > NV4097_SET_TRANSFORM_CONSTANT_DWORDS || method < base ||
        method - base >= span || method - base + (count - 1u) * 4u >= span)
        return 0;
    const u32 first = (method - base) >> 2;
    const u32 last = first + count - 1u;
    const u32 slot_first = state->transform_constant_load + (first >> 2);
    const u32 slot_last = state->transform_constant_load + (last >> 2);
    /* Every word must land in a slot: no wrap of the slot number, and the
     * last slot below the limit. The slots grow with the words. */
    if (slot_last < state->transform_constant_load || slot_last >= RSX_MAX_VERTEX_CONSTANTS)
        return 0;
    const u32 seq0 = state->vertex_constants_seq;
    for (u32 i = 0; i < count; i++) {
        const u32 reg = first + i;
        const u32 slot = state->transform_constant_load + (reg >> 2);
        unsigned char* cell = (unsigned char*)&state->vertex_constants[slot][reg & 3u];
        memcpy(cell, &words[i], 4);
    }
    /* One update of the counters: a word adds one to the write counter, a
     * slot keeps the counter after its last word. */
    state->vertex_constants_seq = seq0 + count;
    for (u32 slot = slot_first; ; slot++) {
        const u32 reg_last = (slot - state->transform_constant_load) * 4u + 3u;
        const u32 i_last = reg_last < last ? reg_last - first : count - 1u;
        state->vertex_constants_slot_seq[slot] = seq0 + i_last + 1u;
        if (slot == slot_last) break;
    }
    if (!state->vertex_constants_dirty) {
        state->vertex_constants_dirty = 1;
        state->vertex_constants_lo = slot_first;
        state->vertex_constants_hi = slot_first;
    } else if (slot_first < state->vertex_constants_lo) {
        state->vertex_constants_lo = slot_first;
    }
    if (slot_last > state->vertex_constants_hi) state->vertex_constants_hi = slot_last;
    return 1;
}

/* The kind table of the methods for the counter line of the FIFO (issue 333).
 * The table itself, not a copy: rsx_dispatch_init clears it, and the ladder
 * trains its slots while the game runs. */
const unsigned char* rsx_method_kinds(void)
{
    return s_kind;
}

/* The value of the kind that rsx_process_block does not pass. */
u32 rsx_method_none_kind(void)
{
    return K_NONE;
}

/* FIFO block decode (issue 333): the words of one packet of the FIFO, read
 * by the caller per IO page. The method increases by step for each word
 * (type 0), or stays (type 2, step 0). rsx_process_method returns -1 at
 * once for a word whose slot is K_NONE, before it writes anything, so the
 * block path does not call it for that word. The per-word path gives the
 * same state. RSX_TRACE and RSX_METHOD_STATS count or print each word
 * inside rsx_process_method: when one is set, every word goes there.
 * *none is the number of words with the slot K_NONE, in both modes. The
 * answer is the number of calls of rsx_process_method. */
u32 rsx_process_block(rsx_state* state, u32 method, u32 step, const unsigned char* words, u32 count, u32* none)
{
    static int s_trace = -1;
    const unsigned char* kind = s_kind;
    u32 skipped = 0;
    if (s_trace < 0) s_trace = getenv("RSX_TRACE") ? 1 : 0;
    for (u32 i = 0; i < count; i++, method += step, words += 4u) {
        if (kind[method >> 2] != K_NONE) {
            rsx_process_method(state, method, rsx_fifo_block_word(words));
        } else {
            skipped++;
            if (s_trace || s_method_stats) rsx_process_method(state, method, rsx_fifo_block_word(words));
        }
    }
    *none = skipped;
    return (s_trace || s_method_stats) ? count : count - skipped;
}

int rsx_process_method(rsx_state* state, u32 method, u32 data)
{
    /* RSX_TRACE=<N>: trace the first N methods (bare "1" keeps the old 250).
     * The fixed 250 was spent entirely on boot-time setup, so the methods around
     * the first real draw -- exactly the ones worth seeing -- were never traced. */
    { static int _rt=-1; if(_rt<0){ const char* e=getenv("RSX_TRACE");
        _rt = e ? (atoi(e) > 1 ? atoi(e) : 250) : 0; }
      if(_rt){ static int _m=0; if(_m++<_rt) fprintf(stderr,"[rsxm] method=0x%04X data=0x%08X\n", method, data); } }
    if (s_method_stats) rsx_method_stats_word(method);

    /* Hot-path dispatch: transform constants, vertex attributes, textures,
     * and draw/begin-end dominate MotorStorm's RSX FIFO stream. Handle them
     * ahead of the cold state-change ladder. */
    if (method >= NV4097_SET_TRANSFORM_CONSTANT &&
        method <  NV4097_SET_TRANSFORM_CONSTANT + NV4097_SET_TRANSFORM_CONSTANT_DWORDS * 4) {
        u32 reg_offset = (method - NV4097_SET_TRANSFORM_CONSTANT) >> 2;
        u32 slot = state->transform_constant_load + (reg_offset >> 2);
        u32 lane = reg_offset & 3;
        if (slot < RSX_MAX_VERTEX_CONSTANTS) {
            float f;
            memcpy(&f, &data, 4);
            state->vertex_constants[slot][lane] = f;
            state->vertex_constants_slot_seq[slot] = ++state->vertex_constants_seq;
            if (!state->vertex_constants_dirty) {
                state->vertex_constants_lo = slot;
                state->vertex_constants_hi = slot;
                state->vertex_constants_dirty = 1;
            } else {
                if (slot < state->vertex_constants_lo) state->vertex_constants_lo = slot;
                if (slot > state->vertex_constants_hi) state->vertex_constants_hi = slot;
            }
            static int s_tc_dbg = -1, s_tc_max = 64, s_tc_all = 0, s_tc_seq = 0;
            if (s_tc_dbg < 0) {
                const char* e = getenv("TCONST_DBG");
                const char* m = getenv("TCONST_MAX");
                s_tc_max = m ? atoi(m) : 64;
                s_tc_all = getenv("TCONST_ALL") ? 1 : 0;
                s_tc_seq = getenv("SEQ_DBG") ? 1 : 0;
                s_tc_dbg = (e ? 1 : 0) | (s_tc_seq ? 2 : 0);
            }
            if (s_tc_dbg) {
                if (s_tc_dbg & 1) {
                    static int _n = 0;
                    int _hit = s_tc_all ? (_n < s_tc_max) : (slot >= 12 && slot <= 30 && _n < 400);
                    if (_hit) {
                        _n++;
                        fprintf(stderr, "[TCONST] load=%u slot=%u lane=%u = %.4f\n",
                                state->transform_constant_load, slot, lane, f);
                    }
                }
                if ((s_tc_dbg & 2) && slot == 256 && lane == 0) {
                    static int _sq = 0;
                    if (_sq++ < 500)
                        fprintf(stderr, "[SEQ] upload c256.x=%.4f (load=%u)\n",
                                f, state->transform_constant_load);
                }
            }
        }
        return 0;
    }

    if (method == NV4097_SET_TRANSFORM_CONSTANT_LOAD) {
        static int s_load_dbg = -1;
        if (s_load_dbg < 0) s_load_dbg = getenv("LOAD_DBG") ? 1 : 0;
        if (s_load_dbg) {
            static int _n = 0;
            if (_n++ < 200)
                fprintf(stderr, "[LOAD] transform_constant_load = %u\n", data);
        }
        state->transform_constant_load = data;
        return 0;
    }

    /* The two blocks above are the head of the ladder. The table routes every
     * other method: K_NONE returns at once, a hot kind jumps to its handler. */
    { const unsigned char kind = s_kind[method >> 2];
      if (kind == K_NONE) return -1;
      switch (kind) {
      case K_VP_LOAD: goto lab_transform_program_load;
      case K_VP_START: goto lab_transform_program_start;
      case K_VP_WORD: goto lab_transform_program;
      case K_ATTRIB: goto lab_vertex_attrib;
      case K_TEX: goto lab_texture;
      case K_TEX_CONTROL3: goto lab_texture_control3;
      case K_BEGIN_END: goto lab_begin_end;
      case K_DRAW_ARRAYS: goto lab_draw_arrays;
      case K_DRAW_INDEX: goto lab_draw_index;
      default: break;
      } }

    /* Vertex attribute FORMAT: 0x1740..0x177C and OFFSET: 0x1680..0x16BC */
    if ((method >= 0x1740 && method < 0x1740 + RSX_MAX_VERTEX_ATTRIBS * 4) ||
        (method >= 0x1680 && method < 0x1680 + RSX_MAX_VERTEX_ATTRIBS * 4))
        lab_vertex_attrib: return process_vertex_attrib_method(state, method, data);

    /* Texture methods: 0x1A00..0x1A00 + 16*0x20 - 1 and CONTROL3: 0x1840..0x187C */
    if (method >= 0x1A00 && method < 0x1A00 + RSX_MAX_TEXTURES * 0x20)
        lab_texture: return process_texture_method(state, method, data);
    if (method >= NV4097_SET_TEXTURE_CONTROL3 &&
        method < NV4097_SET_TEXTURE_CONTROL3 + RSX_MAX_TEXTURES * 4)
        lab_texture_control3: return process_texture_control3(state, method, data);

    /* Draw / Begin-End */
    if (method == NV4097_SET_BEGIN_END) {
        lab_begin_end: ;
        if (data != 0) {
            state->primitive_type = data;
            state->in_begin_end = 1;
            state->begin_epoch++;

            /* Flush dirty state to backend before drawing */
            if (s_backend) {
                if (state->surface_dirty && s_backend->set_render_target)
                    s_backend->set_render_target(s_backend->userdata, state);
                if (state->viewport_dirty && s_backend->set_viewport)
                    s_backend->set_viewport(s_backend->userdata, state);
                if (state->blend_dirty && s_backend->set_blend)
                    s_backend->set_blend(s_backend->userdata, state);
                if ((state->depth_dirty || state->stencil_dirty) && s_backend->set_depth_stencil)
                    s_backend->set_depth_stencil(s_backend->userdata, state);
                if (state->color_mask_dirty && s_backend->set_color_mask)
                    s_backend->set_color_mask(s_backend->userdata, state);
                if (state->alpha_dirty && s_backend->set_alpha_test)
                    s_backend->set_alpha_test(s_backend->userdata, state);
                if (state->shader_dirty && s_backend->set_shader)
                    s_backend->set_shader(s_backend->userdata, state);
                if (state->vertex_dirty && s_backend->set_vertex_attribs)
                    s_backend->set_vertex_attribs(s_backend->userdata, state);

                /* Bind dirty textures */
                if (state->texture_dirty && s_backend->bind_texture) {
                    for (u32 i = 0; i < RSX_MAX_TEXTURES; i++) {
                        if (state->textures[i].dirty) {
                            s_backend->bind_texture(s_backend->userdata, i, &state->textures[i]);
                            state->textures[i].dirty = 0;
                        }
                    }
                }

                state->surface_dirty = 0;
                state->viewport_dirty = 0;
                state->blend_dirty = 0;
                state->depth_dirty = 0;
                state->stencil_dirty = 0;
                state->color_mask_dirty = 0;
                state->alpha_dirty = 0;
                state->shader_dirty = 0;
                state->vertex_dirty = 0;
                state->texture_dirty = 0;
            }
        } else {
            state->in_begin_end = 0;
        }
        return 0;
    }

    if (method == NV4097_DRAW_ARRAYS) {
        lab_draw_arrays: ;
        u32 first = data & 0xFFFFFF;
        u32 count = ((data >> 24) & 0xFF) + 1;
        { static int _d=0; if (_d++ < 32) fprintf(stderr, "[RSX] DRAW_ARRAYS prim=%u first=%u count=%u\n", state->primitive_type, first, count); }
        { static int _sq=0, _e=-1; if (_e < 0) _e = getenv("SEQ_DBG") ? 1 : 0; if (_e && _sq++ < 500)
            fprintf(stderr, "[SEQ] DRAW surf0=0x%X c256.x=%.4f c257.y=%.4f\n",
                    state->surface_color_offset[0], state->vertex_constants[256][0],
                    state->vertex_constants[257][1]); }
        static int s_mvp = -1; if (s_mvp < 0) s_mvp = getenv("MVPDBG") ? 1 : 0;
        if (s_mvp && state->surface_color_offset[0] == 0xCC0000) {
            static int _once = 0;
            if (!_once) { _once = 1;
                for (int s = 0; s < RSX_MAX_VERTEX_CONSTANTS; s++) {
                    float* v = state->vertex_constants[s];
                    if (v[0]||v[1]||v[2]||v[3])
                        fprintf(stderr, "[MVP] c[%3d] = %10.4f %10.4f %10.4f %10.4f\n",
                                s, v[0], v[1], v[2], v[3]);
                }
            }
        }
        ps3_ms("rsx:draw_arrays");
        if (s_backend && s_backend->draw_arrays)
            s_backend->draw_arrays(s_backend->userdata, state->primitive_type, first, count);
        return 0;
    }

    if (method == NV4097_DRAW_INDEX_ARRAY) {
        lab_draw_index: ;
        u32 first = data & 0xFFFFFF;
        u32 count = ((data >> 24) & 0xFF) + 1;
        { static int _d=0; if (_d++ < 8) fprintf(stderr, "[RSX] DRAW_INDEX_ARRAY prim=%u first=%u count=%u idxoff=0x%X dma=0x%X\n", state->primitive_type, first, count, state->index_array_offset, state->index_array_dma); }
        ps3_ms("rsx:draw_indexed");
        if (s_backend && s_backend->draw_indexed)
            s_backend->draw_indexed(s_backend->userdata, state->primitive_type,
                                    first, count);
        return 0;
    }


    if (method == NV4097_SET_TRANSFORM_PROGRAM_LOAD) {
        lab_transform_program_load: ;
        /* Vertex program load slot — instruction index (each = 16 bytes).
         * Following NV4097_SET_TRANSFORM_PROGRAM words fill from here. */
        state->transform_program_load = data;
        state->vp_ucode_write = data * 16;
        state->shader_dirty = 1;
        return 0;
    }

    if (method == NV4097_SET_TRANSFORM_PROGRAM_START) {
        lab_transform_program_start: ;
        if (state->transform_program_start != data) state->vp_dirty = 1;
        state->transform_program_start = data;
        state->shader_dirty = 1;
        return 0;
    }

    /* NV4097_SET_TRANSFORM_PROGRAM[0..31] — a run of 32-bit vertex-program
     * microcode words appended at the current write cursor. Capture them so the
     * backend can decompile the real VP (4 words = one NV40 instruction). */
    if (method >= NV4097_SET_TRANSFORM_PROGRAM &&
        method <  NV4097_SET_TRANSFORM_PROGRAM + 32 * 4) {
        lab_transform_program: ;
        u32 w = state->vp_ucode_write;
        if (w + 4 <= sizeof(state->vp_ucode)) {
            /* data is host-endian already; store as little-endian bytes. */
            state->vp_ucode[w+0] = (u8)(data);
            state->vp_ucode[w+1] = (u8)(data >> 8);
            state->vp_ucode[w+2] = (u8)(data >> 16);
            state->vp_ucode[w+3] = (u8)(data >> 24);
            state->vp_ucode_write = w + 4;
            if (w + 4 > state->vp_ucode_bytes) state->vp_ucode_bytes = w + 4;
            state->vp_ucode_epoch = ++s_vp_ucode_epoch;
            state->vp_dirty = 1;
        }
        return 0;
    }

    return rsx_process_method_cold(state, method, data);
}

/* The rest of the ladder of rsx_process_method, after the hot methods.
 * Its own function: the register saves of this code stay out of the path
 * of the hot methods. check_rsx_decode_table.py holds it equal to the
 * ladder of one function. It stands after the hot function, so the packet
 * section before rsx_process_method stays one block. */
static RSX_COLD_NOINLINE int rsx_process_method_cold(rsx_state* state, u32 method, u32 data)
{
    /* Back-end write label / semaphore (cellGcmSetWriteBackEndLabel): the RSX
     * writes a value to a report/label the CPU polls for CPU<->RSX sync (double
     * buffering). Real hardware DOES this; without it the game's frame-fence
     * loop (func_0006E6E0 polling label 0x41 @ 0x03000410) spins forever and
     * never reaches render. NV4097_SET_SEMAPHORE_OFFSET(0x1D6C)=offset (index*0x10
     * into the GCM label window @0x03000000); NV4097_BACK_END_WRITE_SEMAPHORE_
     * RELEASE(0x1D70)=value. Also NV406E semaphore release (0x0010 offset/0x0014
     * value) for the sub-channel path. */
    /* NV4097_SET_FREQUENCY_DIVIDER_OPERATION: per-attribute modulo/divide mask
     * for the frequency divisor (instancing). Captured for read_vp_vertex. */
    if (method == 0x00001FC0) { state->frequency_divider_op = data; return 0; }

    { static u32 s_sem_off = 0;
      if (method == 0x1D6C) { s_sem_off = data; return 0; }
      if (method == 0x1D70) {
        extern void vm_write32(uint32_t a, uint32_t v);
        /* The RSX back-end semaphore write swaps bytes 0<->2 of the value (hw
         * quirk); libgcm's cellGcmSetWriteBackEndLabel PRE-swaps to compensate
         * (SDK gcm_implementation_sub.h: "// swap byte 0 and 2"). Writing the
         * FIFO value verbatim left the label byte-swapped, so gcmutil's
         * cellGcmUtilFinish poll (label 255 == sLabelVal, starts at 1) compared
         * 0x00010000 != 1 and spun forever (gcm/cube sample hang after init).
         * Apply the same swap the hardware does so the pre-swap cancels out. */
        u32 val = (data & 0xff00ff00u) | ((data >> 16) & 0xffu) | ((data & 0xffu) << 16);
        rsx_before_progress(RSX_PROGRESS_LABEL);
        vm_write32(VM_HLE_INJECT_BASE + (s_sem_off & 0x00FFFFFFu), val);
        { static int _l=0; if(_l++<8) fprintf(stderr,"[RSX] label write @0x%08X = 0x%08X (sync fence, raw 0x%08X)\n", VM_HLE_INJECT_BASE+(s_sem_off&0xFFFFFF), val, data); }
        return 0;
      }
      if (method == 0x1D74) {
        extern void vm_write32(uint32_t a, uint32_t v);
        rsx_before_progress(RSX_PROGRESS_LABEL);
        vm_write32(VM_HLE_INJECT_BASE + (s_sem_off & 0x00FFFFFFu), data);
        return 0;
      } }
    if (method == NV4097_SET_CONTEXT_DMA_COLOR_A || method == NV4097_SET_CONTEXT_DMA_COLOR_B ||
        method == NV4097_SET_CONTEXT_DMA_COLOR_C || method == NV4097_SET_CONTEXT_DMA_COLOR_D ||
        (method >= 0x200 && method <= 0x23C) ||
        (method >= 0x280 && method <= 0x28C))
        return rsx_train_none(method, process_surface_method(state, method, data));


    /* Vertex texture units: 0x0900..0x097C */
    if (method >= NV4097_SET_VERTEX_TEXTURE_OFFSET &&
        method < NV4097_SET_VERTEX_TEXTURE_OFFSET + RSX_MAX_VERTEX_TEXTURES * 0x20)
        return process_vertex_texture_method(state, method, data);


    /* Viewport */
    /* Viewport transform: window = ndc*scale + offset. The z lane is the
     * GL->[0,1] depth remap (offset.z=0.5/scale.z=0.5); without honoring it,
     * GL-convention projections (SDK gcm samples) get their near-camera
     * geometry clipped by D3D's 0<=z<=w rule (gcm/cube: missing polygons). */
    if (method >= 0x0A20 && method < 0x0A30) {
        u32 f = data; float v; memcpy(&v, &f, 4);
        state->viewport_offset[(method - 0x0A20) >> 2] = v;
        return 0;
    }
    if (method >= 0x0A30 && method < 0x0A40) {
        u32 f = data; float v; memcpy(&v, &f, 4);
        state->viewport_scale[(method - 0x0A30) >> 2] = v;
        return 0;
    }

    if (method == NV4097_SET_VIEWPORT_HORIZONTAL) {
        state->viewport_x = data & 0xFFFF;
        state->viewport_w = (data >> 16) & 0xFFFF;
        state->viewport_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_VIEWPORT_VERTICAL) {
        state->viewport_y = data & 0xFFFF;
        state->viewport_h = (data >> 16) & 0xFFFF;
        state->viewport_dirty = 1;
        return 0;
    }

    /* Color mask */
    if (method == NV4097_SET_COLOR_MASK) {
        state->color_mask = data;
        state->color_mask_dirty = 1;
        return 0;
    }

    if (method == NV4097_SET_COLOR_MASK_MRT) {
        state->color_mask_mrt = data;
        state->color_mask_dirty = 1;
        return 0;
    }

    /* Alpha test */
    if (method == NV4097_SET_ALPHA_TEST_ENABLE) {
        state->alpha_test_enable = data ? 1 : 0;
        state->alpha_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_ALPHA_FUNC) {
        state->alpha_func = data;
        state->alpha_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_ALPHA_REF) {
        state->alpha_ref = data;
        state->alpha_dirty = 1;
        return 0;
    }

    /* Fog mode and the two fog params (see rsx_state.fog_mode). [FOG] logs
     * each distinct setting once (capped), so a run shows what the title
     * programs. */
    if (method == 0x08CCu || method == 0x08D0u || method == 0x08D4u) {
        if (method == 0x08CCu) state->fog_mode = data;
        else if (method == 0x08D0u) state->fog_param0 = data;
        else state->fog_param1 = data;
        { static u32 seen[16][3]; static int ns = 0;
          const u32 cur[3] = { state->fog_mode, state->fog_param0, state->fog_param1 };
          int known = 0;
          for (int i = 0; i < ns; i++)
              if (!memcmp(seen[i], cur, sizeof cur)) { known = 1; break; }
          if (!known && ns < 16) {
              memcpy(seen[ns++], cur, sizeof cur);
              float p0, p1; memcpy(&p0, &cur[1], 4); memcpy(&p1, &cur[2], 4);
              fprintf(stderr, "[FOG] mode=0x%04X p0=%g p1=%g (raw %08X %08X)\n",
                      cur[0], p0, p1, cur[1], cur[2]);
          } }
        return 0;
    }

    /* Clear */
    if (method == NV4097_SET_COLOR_CLEAR_VALUE) {
        state->color_clear_value = data;
        return 0;
    }
    if (method == NV4097_SET_ZSTENCIL_CLEAR_VALUE) {
        state->zstencil_clear_value = data;
        return 0;
    }
    if (method == NV4097_CLEAR_SURFACE) {
        { static int _c=0; if (_c++ < 12) fprintf(stderr, "[RSX] CLEAR_SURFACE mask=0x%X color=0x%08X\n", data, state->color_clear_value); }
        if (s_backend && s_backend->clear) {
            float depth = (float)(state->zstencil_clear_value >> 8) / (float)0xFFFFFF;
            u8 stencil = (u8)(state->zstencil_clear_value & 0xFF);
            s_backend->clear(s_backend->userdata, data,
                           state->color_clear_value, depth, stencil);
        }
        return 0;
    }

    /* Blend */
    if (method == NV4097_SET_BLEND_ENABLE) {
        state->blend_enable = data ? 1 : 0;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_ENABLE_MRT) {
        state->blend_enable_mrt = data;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_FUNC_SFACTOR) {
        state->blend_sfactor = data;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_FUNC_DFACTOR) {
        state->blend_dfactor = data;
        state->blend_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_BLEND_EQUATION) {
        state->blend_equation = data;
        state->blend_dirty = 1;
        return 0;
    }

    /* Depth */
    if (method == NV4097_SET_DEPTH_TEST_ENABLE) {
        state->depth_test_enable = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_FUNC) {
        state->depth_func = data;
        state->depth_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_DEPTH_MASK) {
        state->depth_mask = data ? 1 : 0;
        state->depth_dirty = 1;
        return 0;
    }

    /* Stencil */
    if (method == NV4097_SET_STENCIL_TEST_ENABLE) {
        state->stencil_test_enable = data ? 1 : 0;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_MASK) {
        state->stencil_write_mask = data & 0xFFu;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC) {
        state->stencil_func = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC_REF) {
        state->stencil_ref = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_FUNC_MASK) {
        state->stencil_mask = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_FAIL) {
        state->stencil_op_fail = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_ZFAIL) {
        state->stencil_op_zfail = data;
        state->stencil_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_STENCIL_OP_ZPASS) {
        state->stencil_op_zpass = data;
        state->stencil_dirty = 1;
        return 0;
    }

    /* Culling */
    if (method == NV4097_SET_CULL_FACE_ENABLE) {
        state->cull_face_enable = data ? 1 : 0;
        return 0;
    }
    if (method == NV4097_SET_CULL_FACE) {
        state->cull_face = data;
        return 0;
    }
    if (method == NV4097_SET_FRONT_FACE) {
        state->front_face = data;
        return 0;
    }

    /* Polygon offset: fill enable, then factor and units as raw floats. */
    if (method == NV4097_SET_POLY_OFFSET_FILL_ENABLE) {
        state->poly_offset_fill = data ? 1 : 0;
        return 0;
    }
    if (method == NV4097_SET_POLYGON_OFFSET_SCALE_FACTOR) {
        memcpy(&state->poly_offset_factor, &data, sizeof data);
        return 0;
    }
    if (method == NV4097_SET_POLYGON_OFFSET_BIAS) {
        memcpy(&state->poly_offset_units, &data, sizeof data);
        return 0;
    }

    /* Shader programs */
    if (method == NV4097_SET_SHADER_PROGRAM) {
        /*
         * Fragment program address register:
         *   [1:0]  location (0 = local, 1 = main)
         *   [31:2] offset (4-byte aligned)
         */
        state->shader_program = data;
        state->fragment_program_addr = data & ~0x3u;
        state->shader_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_VERTEX_ATTRIB_OUTPUT_MASK) {
        state->vertex_attrib_output_mask = data;
        return 0;
    }
    /* NV4097_SET_VERTEX_DATA4F_M (0x1C00): the constant/"current" value for each
     * vertex attribute, 16 attributes x 4 floats. The hardware feeds this to
     * every vertex when the attribute's ARRAY is disabled -- it is not zero.
     *
     * Rubber Ducky leaves attribute 3 (diffuse colour) disabled and sets it here
     * instead; its duck shader computes (lighting * col0) * texture + spec, so a
     * zero col0 multiplies the texture away and the ducks rendered as a dim grey
     * specular term only -- present in the framebuffer, invisible on screen.
     * SET_VERTEX_DATA2F/2S/4UB/4S below are the other encodings of the same
     * register file. */
    if (method >= 0x1C00u && method < 0x1C00u + RSX_MAX_VERTEX_ATTRIBS * 16u) {
        u32 idx  = (method - 0x1C00u) >> 4;         /* attribute */
        u32 lane = ((method - 0x1C00u) >> 2) & 3;   /* x/y/z/w   */
        float f; memcpy(&f, &data, 4);
        state->vertex_data4f[idx][lane] = f;
        { static int _d = -1; if (_d < 0) _d = getenv("VDATA_DBG") ? 1 : 0;
          static int _n = 0;
          if (_d && _n < 400) { _n++;
            fprintf(stderr, "[VDATA4F] attr=%u lane=%u = %.4f%c", idx, lane, f, 10); } }
        return 0;
    }
    /* The remaining inline ("current") vertex-attribute encodings, per RPCS3
     * gcm_enums.h (NV4097_SET_VERTEX_DATA*_M) and psdevwiki RSXFIFOCommands:
     *   SET_VERTEX_DATA2F_M 0x1880  16 attrs x 2 words (attr stride 8)
     *   SET_VERTEX_DATA2S_M 0x1900  16 attrs x 1 word (attr stride 4)
     *   SET_VERTEX_DATA4UB_M 0x1940 16 attrs x 1 word (attr stride 4)
     *   SET_VERTEX_DATA4S_M 0x1980  16 attrs x 2 words (attr stride 8)
     * All write the same vertex_data4f register file as floats. 2F/2S leave
     * z/w untouched (the register keeps its (0,0,0,1) reset semantics for
     * unwritten lanes, like glVertex2f/glVertex2s). */
    if (method >= 0x1880u && method < 0x1880u + RSX_MAX_VERTEX_ATTRIBS * 8u) {
        /* 2F: one raw float per word, two words per attribute. */
        u32 idx = (method - 0x1880u) >> 3;
        float f; memcpy(&f, &data, 4);
        state->vertex_data4f[idx][((method - 0x1880u) >> 2) & 1u] = f;
        return 0;
    }
    if (method >= 0x1900u && method < 0x1900u + RSX_MAX_VERTEX_ATTRIBS * 4u) {
        /* 2S: one word = two s16 -> float, NOT normalized (glVertex2s). */
        u32 idx = (method - 0x1900u) >> 2;
        state->vertex_data4f[idx][0] = (float)(short)(data & 0xFFFFu);
        state->vertex_data4f[idx][1] = (float)(short)(data >> 16);
        return 0;
    }
    if (method >= 0x1940u && method < 0x1940u + RSX_MAX_VERTEX_ATTRIBS * 4u) {
        /* 4UB: one word = four u8, normalized to [0,1] (glColor4ub). */
        u32 idx = (method - 0x1940u) >> 2;
        for (u32 c = 0; c < 4; c++)
            state->vertex_data4f[idx][c] =
                (float)((data >> (c * 8)) & 0xFFu) / 255.0f;
        return 0;
    }
    if (method >= 0x1980u && method < 0x1980u + RSX_MAX_VERTEX_ATTRIBS * 8u) {
        /* 4S: two words of two s16 each -> float, NOT normalized. */
        u32 idx  = (method - 0x1980u) >> 3;
        u32 half = ((method - 0x1980u) >> 2) & 2u;   /* word 0: x,y; word 1: z,w */
        state->vertex_data4f[idx][half]     = (float)(short)(data & 0xFFFFu);
        state->vertex_data4f[idx][half + 1] = (float)(short)(data >> 16);
        return 0;
    }


    /* Registers that sit right after the 32-dword constant window. Taken as
     * constants c(load+8..15) they overwrite whatever was uploaded there. */
    if (method == NV4097_SET_VERTEX_ATTRIB_INPUT_MASK) {
        state->vertex_attrib_input_mask = data;
        return 0;
    }
    if (method == NV4097_SET_TRANSFORM_BRANCH_BITS) {
        state->transform_branch_bits = data;
        return 0;
    }
    if (method == NV4097_INVALIDATE_L2) {
        /* Post-transform/L2 cache invalidate: the host keeps no such cache,
         * nothing to drop. */
        return 0;
    }

    if (method == NV4097_SET_SHADER_CONTROL) {
        { static int _sc=0; if (_sc++ < 12 && getenv("RTT_DUMP"))
            fprintf(stderr, "[RSXSC] shader_control=0x%X\n", data); }
        state->shader_control = data;
        state->shader_dirty = 1;
        return 0;
    }
    if (method == NV4097_SET_RESTART_INDEX_ENABLE) {
        state->restart_index_enable = data;
        return 0;
    }
    if (method == NV4097_SET_RESTART_INDEX) {
        state->restart_index = data;
        return 0;
    }
    if (method == NV4097_SET_INDEX_ARRAY_ADDRESS) {
        state->index_array_offset = data;
        return 0;
    }
    if (method == NV4097_SET_INDEX_ARRAY_DMA) {
        state->index_array_dma = data;
        return 0;
    }

    /* Scissor */
    if (method == NV4097_SET_SCISSOR_HORIZONTAL) {
        state->scissor_x = data & 0xFFFF;
        state->scissor_w = (data >> 16) & 0xFFFF;
        return 0;
    }
    if (method == NV4097_SET_SCISSOR_VERTICAL) {
        state->scissor_y = data & 0xFFFF;
        state->scissor_h = (data >> 16) & 0xFFFF;
        return 0;
    }

    /* NV406E_SET_REFERENCE (0x0050): the title writes a reference value it then
     * spins on (cellGcmFinish / cellGcmSetWaitLabel). Record the latest so the
     * GCM control register can report completion back to the guest and unblock
     * the spin. Class 0 (software) method, no subchannel state needed here. */
    if (method == 0x0050) {
        rsx_before_progress(RSX_PROGRESS_REFERENCE);
        g_rsx_last_reference = data;
        return 0;
    }

    /* GCM_FLIP_HEAD (0xE920/0xE924): immediate display flip from the FIFO.
     * The draw engine handles the actual present; suppress the unknown log. */
    if (method == 0xE920 || method == 0xE924) return 0;

    /* Unrecognized method -- log in debug builds. Every block above returns,
     * so this method has no handler: the next word of it returns at once. */
#ifndef NDEBUG
    static int s_unknown_count = 0;
    if (s_unknown_count < 50) {
        printf("[RSX] unknown method 0x%04X = 0x%08X\n", method, data);
        s_unknown_count++;
    }
#endif
    if (s_decode_table) s_kind[method >> 2] = K_NONE;

    return -1;
}

/* ---------------------------------------------------------------------------
 * Command buffer parsing
 * -----------------------------------------------------------------------*/

int rsx_process_command_buffer(rsx_state* state, const u32* buf, u32 size)
{
    int methods_processed = 0;
    u32 pos = 0;
    u32 count = size / 4; /* size in dwords */

    { static int _c=0; if (count && _c++ < 16) fprintf(stderr, "[RSX] process_cmd_buffer words=%u first_hdr=0x%08X\n", count, buf[0]); }
    while (pos < count) {
        u32 header = buf[pos++];
        u32 type = (header >> 29) & 0x7;

        if (type == 0 || type == 2) {
            /* Increasing or non-increasing method */
            u32 method = (header >> 2) & 0x7FF;
            method <<= 2; /* method addresses are dword-aligned */
            u32 num_data = (header >> 18) & 0x7FF;
            int increasing = (type == 0);

            for (u32 i = 0; i < num_data && pos < count; i++) {
                u32 data = buf[pos++];
                u32 m = increasing ? (method + i * 4) : method;
                rsx_process_method(state, m, data);
                methods_processed++;
            }
        } else if (type == 1) {
            /* Jump — change command buffer read position */
            /* In recomp context, this is handled by the caller */
            break;
        } else {
            /* Unknown type, skip */
            break;
        }
    }

    return methods_processed;
}
