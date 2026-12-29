/*
 * ps3recomp - D3D12 RSX Backend
 *
 * Translates RSX GPU state to D3D12 rendering commands.
 *
 * Phase 1 implementation:
 *   - Win32 window + D3D12 device + swap chain
 *   - Clear render target to RSX clear color
 *   - Present with vsync
 *   - Basic vertex-colored triangle rendering
 *
 * This file is C with COM calls (D3D12 is a COM API).
 * We use the C interface (__uuidof not available in C, so we
 * define GUIDs manually).
 */

#ifdef _WIN32

#include <time.h>
#include "rsx_d3d12_backend.h"
#include "rsx_index_strip.h"
#include "rsx_record_batch.h"
#include "rsx_upload_buffer.h"
#include "rsx_batch_ring.h"
#include "rsx_vp_layout.h"
#include "rsx_vp_decompiler.h"
#include "rsx_primitives.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "rsx_capture_schedule.h"
#include "rsx_draw_window.h"
#include "rsx_capture_event.h"
#include "rsx_texture_capture.h"
#include "rsx_env_once.h"   /* read-once debug switches on hot paths */
#include "rsx_bytes.h"   /* byte compare without a CRT call on the renderer thread */
#include "rsx_record_masks.h"   /* masks of the flag arrays of a draw record (issue 333) */
#include "rsx_retire_stats.h"   /* RSX_RETIRE_STATS=1: submission reasons per batch */
#include "rsx_texture_watch.h"   /* RSX_TEX_WATCH: skip re-hashing unwritten held textures */
#include "rsx_record_capacity.h"   /* RSX_DRAWS=<n>: records per batch before a capacity drain */
#ifdef MOTORSTORM_NATIVE_SHADOW_PASS
#include "motorstorm/native_draw_list.h"   /* issue 333: native shadow pass, producer -> consumer ABI */
#endif
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "rsx_fps_stats.h"   /* FPS_STATS=1 present-rate report */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* D3D12 headers */
#include <d3d12.h>
#include "rsx_d3d12_depth.h"
#include <d3d12sdklayers.h>   /* ID3D12Debug / ID3D12InfoQueue */
#include <dxgi1_4.h>
#include <dxgi1_5.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include "rsx_mrt_masks.h"
#include "rsx_d3d12_mrt.h"
#include "rsx_d3d12_guest_sampler.h"
static u32 rsx_record_color_masks(const rsx_state* state)
{
    return state ? rsx_mrt_color_masks(state->color_mask, state->color_mask_mrt) : 15u;
}


/* We need these GUIDs — define them here to avoid uuid.lib dependency */
#include <initguid.h>

/* Link libraries */
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "bcrypt.lib")

/* ---------------------------------------------------------------------------
 * Constants
 * -----------------------------------------------------------------------*/

#define FRAME_COUNT         2   /* double buffering */
#define MAX_VERTICES    393216  /* per-frame vertex buffer (dbgfont submits
                                 * ~7.5k verts/frame; leave generous headroom) */
/* Per-batch draw records. Sized from the measured worst case (~1841,
 * FRAME_BUDGET); the per-draw constant buffer is VP_CB_STRIDE * MAX_DRAWS * 2
 * bytes, so 16384 asked for a 264 MB upload allocation. A MotorStorm race
 * frame records several thousand draws, so the default fills the batch two
 * or three times per frame and each capacity drain waits for the GPU.
 * Build with RSX_MAX_DRAWS=<n> (a power of two, 1024..8192) to measure a
 * larger batch; 4096 doubles the upload allocations (~69 MB for the VP
 * constants). Default stays 2048.
 *
 * RSX_DRAWS=<n> (opt-in; a power of two, 16..RSX_DRAWS_LIMIT) sets the same
 * capacity of one process (rsx_record_capacity.h). MAX_DRAWS is that runtime
 * value: the upload heaps, the descriptor heap, the query heap and every
 * loop or guard over the records of a batch read it. A static array that a
 * record or a per-draw slot can index is an extent and uses the ceiling
 * RSX_DRAWS_LIMIT; its pages are touched only as far as a batch records. */
#ifndef RSX_MAX_DRAWS
#define RSX_MAX_DRAWS     2048
#endif
#if RSX_MAX_DRAWS < 1024 || RSX_MAX_DRAWS > 8192 || (RSX_MAX_DRAWS & (RSX_MAX_DRAWS - 1))
#error "RSX_MAX_DRAWS must be a power of two in 1024..8192"
#endif
/* Ceiling of RSX_DRAWS: a power of two, RSX_MAX_DRAWS..16384. */
#ifndef RSX_DRAWS_LIMIT
#define RSX_DRAWS_LIMIT   8192
#endif
#if RSX_DRAWS_LIMIT < RSX_MAX_DRAWS || RSX_DRAWS_LIMIT > 16384 || (RSX_DRAWS_LIMIT & (RSX_DRAWS_LIMIT - 1))
#error "RSX_DRAWS_LIMIT must be a power of two in RSX_MAX_DRAWS..16384"
#endif
#define MAX_DRAWS         (s_record_capacity)
/* Per-draw VP constant-buffer slot: vp_c[512] + posscale + posoffset
 * (514 vec4 = 8224 B) rounded up to D3D12's 256-byte CBV alignment.
 * Constants are snapshotted at RECORD time -- wave's passes each set their
 * own texScale/offset uniforms, so one per-frame snapshot ran every pass
 * with the LAST pass's constants. */
#define VP_CB_STRIDE      8448
/* b1 per-draw FP slot: the PSConstants cbuffer the decompiler emits --
 * fp_constants[N] + fp_alpha, in that order. Inline CONST payloads are
 * snapshotted at RECORD time as raw u32 words: re-patched guest constants
 * then reach the shader without a recompile, while NaN/Inf bit payloads
 * survive verbatim. */
#define VP_FPCB_STRIDE    2304   /* 256-aligned: fp_constants[<=128] + fp_alpha.
                                  * 2304 B fits 143 consts + alpha. Programs
                                  * may reach VP_FP_UCODE_MAX (16 KiB), which
                                  * can hold more; those are refused loudly at
                                  * PSO build ("[FP] PSO refused"). MotorStorm's
                                  * largest (mud terrain) carry 61..64. */
#define VP_FPCB_MAX_CONSTS ((VP_FPCB_STRIDE / 16) - 1)   /* 143; fp_alpha takes the last slot */
#define VP_VERT_STRIDE (16 * 4 * sizeof(float)) /* 16 float4 attributes */
/* Layout of the VP-path vertices being uploaded now: the attribute slots the
 * draw's vertex program reads (rsx_vp_layout.h). vp_layout_begin selects it
 * per draw; the upload helpers and the record's vb_stride follow it. */
static rsx_vp_layout s_vp_layout = RSX_VP_LAYOUT_FULL;
/* RSX_VC_CACHE=1 cross-frame vertex cache (see vc_upload). */
/* RSX_VC_PERSIST (definitions with the vertex cache): the GPU lifetime of a
 * cached vertex block reads two counters. submit_recorded_commands adds the
 * record array; a checked wait that passed proves the GPU read every array
 * submitted before it. */
static void vc_records_submitted(void);
static void vc_gpu_retired(void);
static void vc_ring_retired(u32 outstanding);
static void vc_arena_view(u32 arena, D3D12_GPU_VIRTUAL_ADDRESS* loc, UINT* size);
static void vc_frame(void);
static int vc_enabled(void);
static u32 vc_upload(const rsx_state* state, u32 first, u32 count, int kind, int bypass, u32* rec, u32* buf);
static u32 vc_upload_arrays(const rsx_state* state, u32 first, u32 count, int kind, int bypass, u32* rec, u32* buf);
static void vc_join_run(u32 rec, u32 rec_buf, u32 emitted);
#define VERTEX_STRIDE       36  /* bytes per host vertex: pos3 + col4 + uv2 */

typedef struct {
    u32 vb_byte_offset; /* offset into vb_mapped where this draw's verts live */
    u32 vb_stride;      /* VP path: bytes per vertex (rsx_vp_layout stride) */
    u32 vb_buf;         /* VP path: 0 = the VP upload ring, n = vertex cache arena n-1 */
    u32 vertex_count;
    /* RSX_VP_IDXBUF index range of the record: byte offsets in its parity
     * half, like vb_byte_offset. index_count 0: the record is an expanded
     * vertex list and the replay draws vertex_count vertices. Else the
     * index_count indices (index_bytes each) select the stored vertices. */
    u32 index_offset, index_count, index_bytes;
    u32 topology;       /* rsx_topology (NOT a D3D value; see topo_to_d3d) */
    int textured;       /* 1 = sample the bound font/atlas texture (dbgfont) */
    int is_vp;          /* 1 = real VP path: vb_byte_offset indexes vp_vb (float4) */
    /* Issue 333, item 2: the set units of the three flag arrays of this
     * record (rsx_record_masks.h). The flags stay the source of truth; the
     * writers keep the bits. The masks sit in the first line of the record,
     * which every walk reads for is_vp. */
    u32 tex_set_mask;   /* bit u = tex[u].set */
    u32 tex_rt_mask;    /* bit u = tex_rt[u] >= 0 */
    u32 depth_view_mask;/* bit u = depth_view[u].enabled */
    /* VP path per-draw shader/texture state, captured at draw_arrays time. */
    u32 fp_addr;        /* SET_SHADER_PROGRAM value (guest FP ucode location)   */
    u32 fp_ctrl;       /* SET_SHADER_CONTROL word at draw time (0x40 = 32-bit
                        * colour exports; drives the decompiler's export file) */
    u32 alpha_ctl;     /* alpha test: enable<<16 | (func&7)<<8 | ref (low 8b) */
    u32 alpha_ref_raw; /* NV4097_SET_ALPHA_REF raw word: float16/32 targets
                        * decode the ref from more than the low 8 bits */
    u32 fog_mode;      /* NV4097_SET_FOG_MODE at draw time (rides b1 fp_alpha.y) */
    u32 fog_p0, fog_p1;/* NV4097_SET_FOG_PARAMS raw float bits (fp_alpha.z/.w) */
    u32 fp_const_n;    /* inline-CONST slots snapshotted into this draw's b1
                        * slot (0xFFFF = snapshot refused; see vp_record_cb) */
    u32 fp_snap;       /* content-addressed FP identity: snapshot idx+1 of the
                        * ucode bytes resident when the guest bound the program
                        * (0 = none: hash/decompile/collect read guest memory
                        * live). The guest rewrites one ucode address for
                        * several programs per frame; the PSO and its constants
                        * must come from the bound bytes, not from whatever
                        * occupies the address at replay time. */
    u32 begin_epoch;    /* SET_BEGIN_END generation, for batch concatenation */
    u32 cull; /* face culling and winding */
    u64 bias_key; /* complete guest polygon factor/units */
    u32 cmask;          /* Packed RT0..3 D3D write masks at draw time
                         * (wave's sim passes write single lanes of the height
                         * maps; ignoring the mask stomped persistent state) */
    /* Per-unit textures (t0-t15): decompiled FPs may sample any of the NV40's
     * 16 units (MotorStorm's menu composites sample units past t3). Captured
     * at draw time. */
    struct {
        u32 off;        /* resolved vm offset (guest upload source), 0 = none */
        u32 raw;        /* raw RSX offset (offscreen-RT matching) */
        u32 w, h, fmt;  /* dims + RSX base format */
        u32 ctrl1;      /* NV4097 TEXTURE_CONTROL1: component remap crossbar */
        u32 mips;       /* SET_TEXTURE_FORMAT bits 16..31: mipmap level count.
                         * Cube faces sit one whole mip pyramid apart, so this
                         * is what sets the face stride. */
        int cube;       /* SET_TEXTURE_FORMAT bit 2: a cube texture. Sampled
                         * with a 3-component direction, not a 2D uv -- treating
                         * one as 2D is what makes an environment-mapped chrome
                         * surface come out with black patches and banding. */
        u32 depth;      /* 3D volume depth (SET_TEXTURE_FORMAT dimension 3,
                         * CONTROL3 bits 20..31); 1 for 2D and cube units */
        int set;
    } tex[16];
    rsx_guest_sampler_regs sampler[16]; /* guest ADDRESS/FILTER/CONTROL0/BORDER
                                         * per unit at record time */
    /* Native D24 reads (RSX_DEPTH_TEXTURE=1, rsx_depth_sample.h): resolved
     * once per batch after every depth attachment is prepared. */
    rsx_depth_sample_view depth_view[16];
    u8 depth_sampled_slot[16];  /* depth_cache slot read by the unit, 0 = none */
    u32 depth_sample_mask;
    /* Packed-depth reads (RSX_DEPTH_ALIAS=1): A8R8G8B8 at a depth address. */
    u8 depth_alias_index[16];   /* conversion entry + 1, 0 = none */
    u32 depth_alias_order[16];  /* last earlier record of the batch that wrote that attachment, +1 */
    u32 depth_alias_mask;
    int tex_rt[16];     /* pre-pass: OffRT index sampled by unit, -1 = none */
    u32 fb_mask;        /* pre-pass: units sampling the snapshot of their own colour target */
    u32 fb_units;       /* pre-pass: units the program of the draw samples (record mask) */
    int tex_slot;       /* legacy single-slot path (atlas); -1 = none */
    int vs_idx;         /* VPVSEntry slot for this draw's vertex program (-1 = primary) */
    int blend;          /* guest blend enable at draw time */
    u32 blend_key;      /* packed guest blend state (factors+equation), PSO key */
    /* Guest depth/stencil state at draw time, packed for the PSO key (see
     * rsx_depth_stencil_key). Like blend_key: state may change between
     * record and replay, so it is captured per draw. */
    u64 ds_key;
    u32 stencil_ref;   /* SET_STENCIL_FUNC_REF at draw time (OMSetStencilRef) */
    /* Render-to-texture: which colour surface this op targets. 0 = a display
     * buffer (the swap-chain backbuffer); else the resolved vm offset of an
     * offscreen surface (demosaic chains its effect passes through local-
     * memory buffers and composites from them). */
    u32 rt_off;
    u32 zeta_off, depth_slot;
    /* Which per-draw constant slot this record's constants were written to.
     * vp_record_cb writes them keyed by the RECORD index, so any pass that
     * reorders or compacts s_d3d.draws (DRAW_KEEP_TEX, DRAW_LAST_TEX,
     * DRAW_LIMIT) would otherwise make every surviving draw read some other
     * object's MVP -- silently transforming it somewhere else entirely. */
    u32 cb_slot;
    u32 vp_epilogue[2]; /* viewport_scale[2] and viewport_offset[2] as bit patterns:
                         * the guest inputs of the viewport epilogue of b0 */
    u8 cb_stable;       /* 1 when b1 of cb_slot follows from the record fields (vp_b1_fixed) */
    u32 rt_mrt[3];      /* colour targets B,C,D (MRT1/2/3), 0 = none. Deferred
                         * shading G-buffers write 3-4 targets in one pass. */
    u32 rt_w, rt_h;     /* surface clip dims at record time (offscreen RT size) */
    u32 rt_fmt;         /* RSX surface colour format (SET_SURFACE_FORMAT [4:0]) */
    /* Guest viewport rect at draw time (target pixels). Sub-viewport layouts
     * (wave's debug tiles) position quads with this, not with constants --
     * forcing full-target viewports drew every tile window-sized. */
    u32 vp_x, vp_y, vp_w, vp_h;
    /* Ordered clear op (offscreen surfaces only; display clears stay the
     * frame-start backbuffer clear). is_clear records also set is_vp so the
     * legacy replay pass skips them. */
    int   is_clear;
    float cc[4];
    /* CLEAR_SURFACE payload: bit0 = depth, bit1 = stencil (RPCS3 gcm_enums.h
     * RSX_GCM_CLEAR_DEPTH_BIT/_STENCIL_BIT); z/s decoded from
     * SET_ZSTENCIL_CLEAR_VALUE (z24 low, s8 high). */
    u32   clear_flags;
    float clear_z;
    u8    clear_s;
    u32 cpu_address[4],cpu_pitch[4];
    /* RSX_SEG_MERGE: the vertex ranges of the record after its own. Each is
     * one GPU draw with the whole state of the record. seg_first indexes
     * s_draw_segs, seg_count counts the ranges, seg_verts sums their vertex
     * counts. Zero for a record of one range. */
    u32 seg_first, seg_count, seg_verts;
    u32 sampler_id;     /* equal ids other than 0: equal sampler[] bytes (guest_sampler_record) */
} D3D12DrawRecord;

/* Offscreen render target (render-to-texture). Persistent across frames --
 * pass N's output is sampled by pass N+1 and possibly by later frames. */
typedef struct {
    ID3D12Resource*       res;
    ID3D12Resource*       up;          /* init-upload staging (kept alive) */
    u32                   off, w, h;   /* raw RSX offset + dims */
    u32                   dxgi;        /* DXGI_FORMAT of the resource */
    D3D12_RESOURCE_STATES st;          /* tracked resource state */
    int                   used;        /* referenced this frame */
    u32 cpu_address,cpu_pitch,cpu_format;
    u64 gpu_generation,cpu_generation;
    u64 gpu_fence;   /* RSX_FENCE_NONBLOCK=1: fence value that completes the last batch that wrote the surface */
    ID3D12Resource *cpu_readback;
    ID3D12Resource*       snap;        /* feedback snapshot (off_rt_snapshot_res) */
    D3D12_RESOURCE_STATES snap_st;
} OffRT;
static void off_rt_changed(void);   /* a slot's res or off changed: see off_rt_find */
#define INITIAL_OFF_RTS 16
/* Per-draw SRV windows: each VP draw gets 16 consecutive descriptors (t0-t15)
 * so decompiled fragment programs -- which declare rsx_tex[16] -- can sample
 * every NV40 texture unit. A 4-wide window left t4..t15 outside the root
 * signature's descriptor table, and CreateGraphicsPipelineState fails with
 * E_INVALIDARG for any shader that samples them ("sampler register N not
 * fully bound", IQ id690). */
#define DRAW_SRV_BASE 32
#define SRV_HEAP_SIZE (DRAW_SRV_BASE + MAX_DRAWS * 2 * 16)
/* Packed-depth (A5) conversions: depth SRV, stencil SRV and RGBA8 UAV each,
 * after the per-draw windows (rsx_d3d12_native_depth.inc). */
#define DEPTH_ALIAS_CAPACITY 16
#define DEPTH_ALIAS_DESCRIPTORS (DEPTH_ALIAS_CAPACITY * 3)

/* Per-frame VP texture slot: a guest texture uploaded for this frame's VP
 * draws (re-uploaded every frame -- gcm/cube's plasma animates in guest
 * memory). Per-draw descriptors retain the selected resource. */
typedef struct {
    ID3D12Resource* res;
    ID3D12Resource* up;
    u32 off, w, h, fmt; /* current contents (resource reused when dims match) */
    u32 dxgi;           /* decoded-image DXGI format (from the layout table) */
    u64 csum;           /* source fingerprint (sparse reference or full XXH3) */
    int cube;           /* resource is a 6-face cube, sampled as TextureCube */
    u32 key;            /* the ORIGINAL bound offset -- the cache lookup key.
                         * off is the RESOLVED source after TEX_OFF_BIAS/TEX_REMAP
                         * shift it, so keying on off never matches the raw offset
                         * a later draw arrives with, and every draw re-uploads. */
    int used;           /* referenced this frame */
    u32 mips;           /* cube source stride depends on the mip chain */
    u32 depth;          /* 3D volume depth; 0/1 = 2D or cube */
    u32 levels;         /* uploaded mip levels (RSX_TEX_MIPS); 0/1 = level 0 only */
    u64 last_use, allocation_bytes;
    u64 last_batch;     /* RSX_BATCHES_IN_FLIGHT: the last submitted batch that used the slot */
    u64 upload_batch;   /* and the batch that copies from `up` */
    u64 watch_epoch;    /* zero if not watched, UINT64_MAX if upload raced a write */
} VPTexSlot;
/* Distinct textures uploadable per frame. Four was enough for a UI/atlas-style
 * frame but not for a scene: this title binds ~20 distinct textures per frame,
 * so every draw past the fourth got slot -1 from vp_upload_tex_slot ("out of
 * slots") and drew UNTEXTURED. That reads as a correctly-lit but solid black
 * object, which is indistinguishable from a missing texture upload. */
#define INITIAL_VP_TEX_SLOTS 96

/* Lookup hint for vp_upload_tex_slot: hash of the full cache key -> slot+1,
 * written when a slot takes a key or is found by a scan. A race frame makes
 * ~16k lookups over a pool of hundreds to thousands of slots, and each one
 * scanned the pool linearly. A hint is only a starting guess: it is used
 * only after the slot it names is checked against the whole key, so a stale,
 * overwritten or colliding hint just falls back to the full scan. Keys are
 * unique in the pool (a stale match reuses its own slot; a miss takes a free
 * one), so the hinted slot is the slot the scan would have found.
 * RSX_TEX_HINT=0 always scans. */
#define VP_TEX_HINTS 8192u
static u32 s_vp_tex_hint[VP_TEX_HINTS];
static u32 vp_tex_hint_hash(u32 key, u32 w, u32 h, u32 fmt, int cube)
{
    u32 x = key * 0x9E3779B1u;
    x ^= (w * 0x85EBCA77u) ^ (h * 0xC2B2AE3Du) ^ (fmt * 0x27D4EB2Fu) ^ ((u32)cube * 0x165667B1u);
    x ^= x >> 15; x *= 0x2C1B3C6Du; x ^= x >> 12;
    return x & (VP_TEX_HINTS - 1u);
}
static int vp_tex_hint_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("RSX_TEX_HINT"); v = !(e && e[0] == '0'); }
    return v;
}

/* One past the last register of the constant bank that a vertex program
 * reads, from its HLSL text. A direct read `vp_c[N]` needs c0..cN. An indexed
 * read `vp_c[(N + aK.x) & 511u]` can reach every register: the whole bank. The
 * declaration `float4 vp_c[512];` is out of range and counts for nothing. The
 * floor is 16: the projection fallback of a slot rewrites c0..c15. */
static u32 vp_hlsl_const_extent(const char* hlsl)
{
    u32 extent = 16u;
    const char* p = hlsl;
    while ((p = strstr(p, "vp_c[")) != NULL) {
        p += 5;
        if (*p == '(') return RSX_MAX_VERTEX_CONSTANTS;
        if (*p >= '0' && *p <= '9') {
            u32 index = 0u;
            while (*p >= '0' && *p <= '9') index = index * 10u + (u32)(*p++ - '0');
            if (index < RSX_MAX_VERTEX_CONSTANTS && extent <= index) extent = index + 1u;
        }
    }
    return extent;
}

/* Decompiled-VS cache: one entry per distinct vertex-program ucode seen at
 * draw time (hashed). Apps switch VPs between draws (gcm/cube: its MVP cube VP
 * vs dbgfont-gcm's text VP); compiling only the first left later draws
 * transformed by the wrong program (text offscreen). */
typedef struct {
    u32 hash;               /* FNV-1a of the program's executable slice */
    ID3DBlob* vs;
    char* disk_source; /* Retained original HLSL only for disk-origin recovery. */
    int uses_c03;
    int c_extent;           /* vp_hlsl_const_extent of the program */
    u32 input_mask;         /* attribute slots its VSInput and input layout
                             * carry (rsx_vp_layout_mask; 0xFFFF = all 16) */
    u32 refs;               /* draw records this frame still holding this
                             * slot: while nonzero the entry cannot be
                             * evicted, so their replay resolves vs_idx to
                             * the bytecode it was recorded with */
    u64 last_frame;         /* LRU stamp; eviction takes the oldest, unreferenced */
} VPVSEntry;
/* Bounded by the worst case, not a tuned guess: vp_get_vs runs once per
 * recorded draw, so at most MAX_DRAWS distinct programs can be referenced
 * at once and a free slot always exists (the cache holds RSX_DRAWS_LIMIT,
 * the ceiling of MAX_DRAWS). Slots never reindex -- eviction
 * replaces one entry in place, so recorded vs_idx values stay valid from
 * record through replay; refs drop when the frame's draw buffer resets.
 * Sixteen slots thrashed every frame and the memmove eviction shifted every
 * slot under recorded draws (wrong vertex program; PSO_MISS vs_idx/vs_hash). */
#define VP_VS_CACHE RSX_DRAWS_LIMIT

/* Compiled guest-FP pipeline cache: decompiled VS (by cache slot) + decompiled
 * PS (fragment ucode at fp_addr). */
typedef struct {
    u32 fp_addr;
    int vs_idx;             /* VPVSEntry slot this PSO's VS came from */
    u32 vs_hash;            /* validates the slot hasn't been evicted */
    u32 gen;
    u32 blend;              /* packed guest blend key (enable+factors+eq, PSO key) */
    int nrt;                /* bound colour target count (PSO key)       */
    u32 rtfmt;              /* DXGI format of the colour targets (PSO key) */
    int exp32;              /* 32-bit-exports control bit (PSO key)       */
    u64 ucode_hash;         /* rsx_fp_structural_hash of the FP ucode:
                             * instruction words only, inline-CONST payloads
                             * skipped -- apps re-patch constants per frame
                             * (wave's stamp) and those reach the shader via
                             * the per-draw b1 snapshot, so keying on them
                             * thrashed the cache; a structural change (new
                             * program written at the same address) must not
                             * serve a stale compile. */
    u32 cmask;              /* colour write mask (PSO key) */
    u32 cull; /* face culling and winding */
    u64 bias_key; /* complete guest polygon factor/units */
    u32 alpha_key;          /* shader-affecting alpha test (PSO key): 0 = no
                             * test baked, else func-0x200+1. The REF is not
                             * here -- it rides b1 fp_alpha.x per draw. */
    u32 unnorm_key;         /* folded unnormalized-texcoord scale state (PSO
                             * key): the 1/w,1/h factors are patched into the
                             * HLSL Sample sites, so mask+dims are identity. */
    u16 fpc_n;              /* fp_constants[N] this PSO's cbuffer declares;
                             * replay checks the b1 snapshot matches it */
    u32 k[VP_FPCB_MAX_CONSTS][4]; /* build-time inline-CONST payload: the
                             * values the compiled fp_constants[N] expects.
                             * Served when the record path's re-read of the
                             * guest ucode address diverges from the build
                             * (the title can recycle that memory per frame
                             * -- MotorStorm's blur served 0 of 20). */
    u64 ds_key;              /* packed guest depth+stencil state (PSO key)   */
    u64 alias_key;          /* typed render-target sampling and remap identity */
    u64 native_depth_key;   /* rsx_depth_sample_key of the draw's D24 views */
    u32 cube_mask;          /* which units are cube textures (PSO key): the HLSL
                             * declares those samplers as TextureCube, so a cube
                             * and a 2D variant of the same program are different
                             * pipelines and must not share a cache entry. */
    ID3D12PipelineState* pso;/* NULL = a negative entry: this exact key failed
                             * to build once (kept so a broken key fails fast
                             * instead of re-decompiling ~30 ms every draw);
                             * generation bumps and normal eviction retry it. */
    u32 sampler_mask;        /* units the compiled PS samples (rsx_samp[u]) */
} VPFPEntry;
/* Pipeline identity remains unchanged. Grow the working set up to a hard
 * metadata bound; capped FIFO replacement must not shift other entries. */
#define VP_FP_CACHE_INITIAL 256
#define VP_FP_CACHE_LIMIT 4096
#include "rsx_pipeline_cache.h"

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

typedef struct {
    /* Window */
    HWND hwnd;
    u32  width;
    u32  height;
    int  window_closed;
    int  headless;

    /* D3D12 core */
    ID3D12Device*              device;
    ID3D12CommandQueue*        cmd_queue;
    IDXGISwapChain3*           swap_chain;
    ID3D12DescriptorHeap*      rtv_heap;
    u32                        rtv_descriptor_size;
    ID3D12Resource*            render_targets[FRAME_COUNT];
    ID3D12CommandAllocator*    cmd_allocators[FRAME_COUNT];
    ID3D12GraphicsCommandList* cmd_list;

    /* Synchronization */
    ID3D12Fence* fence;
    HANDLE       fence_event;
    u64          fence_values[FRAME_COUNT];
    u32          frame_index;

    /* Pipeline */
    ID3D12RootSignature*  root_signature;
    ID3D12PipelineState*  pipeline_state;         /* triangle class — default */
    ID3D12PipelineState*  pipeline_state_lines;   /* line class */
    ID3D12PipelineState*  pipeline_state_points;  /* point class */

    /* Depth/stencil */
    ID3D12DescriptorHeap* dsv_heap;
    ID3D12Resource*       depth_buffer;
    rsx_d3d12_depth_cache depth_cache;
    u32 dsv_step;

    /* Dynamic vertex buffer (upload heap) */
    ID3D12Resource*       vertex_buffer;
    D3D12_VERTEX_BUFFER_VIEW vb_view;
    void*                 vb_mapped;      /* persistently mapped */
    u32                   vb_offset;      /* current write position */

    int                   pipeline_ready; /* 1 if root sig + PSO created */

    /* Debug: copy the presented backbuffer to disk as BMP for the first N
     * frames (enabled by env CELLMARK_DUMP). Lets us verify what actually
     * rendered without racing the window/process lifetime. */
    ID3D12Resource*       readback_buf;
    u32                   readback_pitch;
    int                   dump_frames_left;
    int                   dump_skip_left;   /* CELLMARK_DUMP_SKIP: presents to ignore first */

    /* Textured pipeline (dbgfont / 2D atlas quads). The font atlas is an 8-bit
     * coverage texture uploaded as R8_UNORM and sampled in the pixel shader. */
    ID3D12PipelineState*  pipeline_state_tex;   /* triangle + texture + blend */
    ID3D12DescriptorHeap* srv_heap;             /* shader-visible, 1 SRV slot  */
    ID3D12Resource*       tex_resource;         /* current atlas texture       */
    ID3D12Resource*       tex_upload;           /* staging buffer for uploads  */
    u32                   tex_w, tex_h;         /* dims of tex_resource         */
    int                   tex_ready;            /* atlas available for fallback PSO selection */
    int                   tex_pending;          /* latest atlas is in tex_pixels, not descriptor 0 */
    u8                    tex_pixels[4096];
    u32                   tex_src_offset;       /* guest RSX offset of atlas    */
    int                   tex_bound;            /* a texture is bound for draws */
    int                   tex_dirty;            /* re-upload needed this frame  */

    /* Real RSX vertex-program path: the captured VP is decompiled to HLSL and
     * used as the vertex shader, fed the raw float4 attrib0 + the vp_c[]
     * constant bank. This produces exact position + texcoord (vs. the frac
     * approximation). Used for the 2D/dbgfont quad draws. */
    ID3D12RootSignature*  vp_root_sig;          /* CBV(b0) + SRV table + sampler */
    ID3D12PipelineState*  pipeline_state_vp;    /* decompiled VS + atlas PS      */
    ID3D12PipelineState*  pipeline_state_vp_color; /* decompiled VS + colour PS (untextured 3D) */
    ID3D12PipelineState*  pipeline_state_vp_no_depth;
    ID3D12PipelineState*  pipeline_state_vp_color_no_depth;
    ID3D12Resource*       vp_vb;                /* raw float4 attrib0, per-frame */
    void*                 vp_vb_mapped;
    u32                   vp_vb_offset;
    ID3D12Resource*       vp_cb;                /* per-draw VP constant slots    */
    void*                 vp_cb_mapped;
    ID3D12Resource*       vp_fpcb;              /* per-draw FP PSConstants (b1) */
    void*                 vp_fpcb_mapped;
    int                   vp_ready;             /* VS+PSO compiled ok            */
    u32                   vp_compiled_bytes;    /* ucode size when last compiled */
    ID3DBlob*             vp_vs_blob;           /* kept for guest-FP PSO builds  */
    u32                   vp_gen;               /* bumped per VP recompile       */
    int                   vp_uses_c03;          /* VS references vp_c[0..3]      */
    int                   vp_c_extent;          /* vp_hlsl_const_extent of the VS */
    VPTexSlot*            vp_tex;
    u64                   vp_tex_use_serial;
    u64                   vp_tex_bytes, vp_tex_peak_bytes, vp_tex_peak_over_budget;
    u64                   vp_tex_allocations, vp_tex_evictions, vp_tex_resource_failures;
    unsigned              vp_tex_capacity; /* per-frame VP texture slots    */
    VPVSEntry             vp_vs[VP_VS_CACHE];   /* per-draw decompiled VS cache  */
    int                   vp_vs_n;
    VPFPEntry*            vp_fp;   /* guest-FP PSO cache            */
    rsx_pipeline_cache    vp_fp_store;
    u32                   srv_inc;              /* CBV_SRV_UAV descriptor size   */
    /* VP path: latest texture bound per unit (t0-t15). */
    struct { u32 off, raw, w, h, fmt, ctrl1, mips, depth; int cube; int set; } cur_texs[16];

    /* Render-to-texture: offscreen RT pool + their RTV heap. */
    OffRT*                off_rt;
    int                   off_rt_cap;
    /* DRAW_ARRAYS batch merging (see d3d12_draw_arrays): the vertex index one
     * past the last batch, and whether the current BEGIN/END may still be
     * extended. */
    u32                   merge_first_end;
    int                   merge_prev_draw;
    ID3D12DescriptorHeap* rt_rtv_heap;          /* off_rt_cap RTVs (CPU only) */

    /* Frame-parity double buffering for the per-draw upload streams (vp_vb
     * vertices, vp_cb constants, vp_fpcb texscales): records for frame N+1
     * are written while frame N's GPU work may still be reading -- writes go
     * to the other half. Toggled at the end of render_frame. */
    int                   vp_parity;

    /* Per-frame draw recording */
    int                   frame_recording; /* 1 if cmd list is open for recording */
    u32                   draw_count;      /* draws this frame */
    D3D12DrawRecord       draws[RSX_DRAWS_LIMIT];   /* the first draw_count of a batch are in use */

    /* Pointer to current RSX state (set before draw calls) */
    const rsx_state*      current_rsx_state;

    /* Current frame state */
    float clear_color[4];  /* RGBA float */
    float clear_depth;     /* guest Z-clear value for the frame-start clear */
    u8   clear_stencil;    /* guest S-clear value */

    /* Stats */
    u64 frame_count;
    u64 last_fps_time;
    u32 fps;

    int initialized;
    u32 vp_capacity; /* vertices in each upload parity half */
    int vsync;
    UINT swap_chain_flags;
} D3D12State;

static D3D12State s_d3d;
static int texture_retention_on(void);
static u64 texture_retention_budget(void);
static u64 texture_pinned_bytes(void);
static void texture_slot_release(VPTexSlot* t);
static void texture_retention_begin_batch(void);
/* RSX_BATCHES_IN_FLIGHT=<1..3> (default 1: the old path). With 2 or 3, a batch
 * is submitted while earlier ones still run, so the renderer waits only when
 * the ring is full. The rules are in rsx_batch_ring.h. Everything a batch
 * rewrites is per batch (upload segment, command allocator, pipeline
 * references), is only appended (descriptor and sampler tables), or is
 * rewritten behind batch_ring_settle, which waits for every batch. */
static uint32_t batch_ring_depth(void);
static int batch_ring_on(void) { return batch_ring_depth() > 1u; }
static u64 batch_ring_last(void);          /* the last submitted batch */
static int batch_ring_busy(u64 batch);     /* 0 whenever the ring is off */
static void batch_ring_settle(void);       /* no-op when the ring is off or idle */
static u32 vp_segments(void) { return rsx_batch_ring_segments(batch_ring_depth()); }
static u64 s_srv_res_gen = 1;
static void srv_persist_reset(void);
static void srv_persist_shutdown(void);
char g_rsx_title_base[128] = "ps3recomp";
static u32 s_dbg_last_draws = 0;
static u64 s_req_verts = 0, s_req_draws = 0, s_drop_draws = 0;
/* Raw bind offset of the duck's texture, identified by CONTENT (duck.tga is
 * overwhelmingly yellow, avg 243,191,23). VRAM offsets move between runs, so a
 * hard-coded offset in a filter silently matches nothing and the run looks like
 * "renders nothing" -- which cost real time. DRAW_KEEP_TEX=duck resolves here. */
/* Copy of the last completed frame, bound wherever a draw samples a
 * DISPLAY-SIZED texture. On RSX this title renders its reflection into a corner
 * of the render surface and then samples that surface as a texture; our backend
 * renders into a D3D backbuffer, so the guest memory behind that sampler is
 * never written and it reads empty -- which is why the water had no reflection.
 * Feeding it the previous frame costs one frame of latency, which for a water
 * reflection is not visible. */
static ID3D12Resource* s_screen_copy = NULL;
/* Sub-viewport render-to-texture. This title renders its reflection/refraction
 * pre-pass into a REGION of the same surface (vp 0,208 512x512 and 0,208
 * 1024x512, cmask=F) and then samples a texture of exactly that size. On
 * hardware the pass lands in the buffer that texture points at; our backend
 * renders into D3D resources, so that guest buffer is never written and every
 * fluid sampler reads zero. Capture each region into a matching resource and
 * bind it for samplers whose guest source is empty and whose size matches.
 *
 * SUBVP_RTT=1 to enable. OFF by default because it cannot be validated on this
 * title yet: the fluid draws that would consume these captures never rasterize
 * (see below), so binding them changes nothing observable. The capture and
 * binding themselves are confirmed working -- SUBVP_DBG shows the 512x512 and
 * 256x256 regions captured and handed to fp 0x5DB81/0x5EA81/0x5EF81/0x5E381. */
#define SUBVP_SLOTS 4
static struct { ID3D12Resource* res; u32 x, y, w, h; } s_subvp[SUBVP_SLOTS];
static int s_subvp_n = 0;

static int subvp_rtt_on(void)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("SUBVP_RTT"); en = e ? atoi(e) != 0 : 0; }
    return en;
}

static void subvp_note(u32 x, u32 y, u32 w, u32 h)
{
    if (!subvp_rtt_on() || !w || !h || w > s_d3d.width || h > s_d3d.height) return;
    if (w == s_d3d.width && h == s_d3d.height) return;      /* full-screen pass */
    for (int i = 0; i < s_subvp_n; i++)
        if (s_subvp[i].w == w && s_subvp[i].h == h) { s_subvp[i].x = x; s_subvp[i].y = y; return; }
    if (s_subvp_n >= SUBVP_SLOTS) return;
    s_subvp[s_subvp_n].x = x; s_subvp[s_subvp_n].y = y;
    s_subvp[s_subvp_n].w = w; s_subvp[s_subvp_n].h = h;
    s_subvp[s_subvp_n].res = NULL;
    s_subvp_n++;
}

/* Copy each noted region out of the backbuffer. Called at the same moment as
 * screen_copy_capture -- after the reduced-viewport passes and before the
 * full-screen scene overwrites them. */
static void subvp_capture(u32 fi)
{
    if (!s_d3d.device || !s_subvp_n) return;
    for (int i = 0; i < s_subvp_n; i++) {
        if (!s_subvp[i].res) {
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = {0};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = s_subvp[i].w; td.Height = s_subvp[i].h;
            td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL,
                    &IID_ID3D12Resource, (void**)&s_subvp[i].res)))
                { s_subvp[i].res = NULL; continue; }
            s_srv_res_gen++;
        }
        D3D12_RESOURCE_BARRIER bb[2] = {0};
        bb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bb[0].Transition.pResource   = s_d3d.render_targets[fi];
        bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bb[1] = bb[0];
        bb[1].Transition.pResource   = s_subvp[i].res;
        bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

        D3D12_TEXTURE_COPY_LOCATION dstl = {0}, srcl = {0};
        dstl.pResource = s_subvp[i].res;
        dstl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dstl.SubresourceIndex = 0;
        srcl.pResource = s_d3d.render_targets[fi];
        srcl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; srcl.SubresourceIndex = 0;
        D3D12_BOX box; box.left = s_subvp[i].x; box.top = s_subvp[i].y;
        box.front = 0; box.right = s_subvp[i].x + s_subvp[i].w;
        box.bottom = s_subvp[i].y + s_subvp[i].h; box.back = 1;
        if (box.right > s_d3d.width)  box.right  = s_d3d.width;
        if (box.bottom > s_d3d.height) box.bottom = s_d3d.height;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dstl, 0, 0, 0, &srcl, &box);

        bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);
        { static int _n = 0; if (rsx_env_once("SUBVP_DBG") && _n++ < 8)
            fprintf(stderr, "[SUBVP] captured %ux%u from (%u,%u)%c",
                    s_subvp[i].w, s_subvp[i].h, s_subvp[i].x, s_subvp[i].y, 10); }
    }
}
static void screen_copy_capture(u32 fi);   /* fwd */
static int  s_sc_dump_pending = 0;
static u32 s_duck_raw = 0;   /* as BOUND (what draw records carry) */
static u32 s_duck_off = 0;   /* as RESOLVED (what the uploader sees)   */
/* PERF=1: CPU wall-time boundaries, including waits. outside_render is
 * unclassified work between render batches, not exclusive game execution. */
static double s_perf_tex = 0.0, s_perf_frame = 0.0, s_perf_vtx = 0.0, s_perf_rf = 0.0;
static double s_perf_gpu = 0.0, s_perf_pre = 0.0, s_perf_srv = 0.0, s_perf_pso = 0.0;
static double s_perf_close = 0.0, s_perf_execute = 0.0;
static int s_perf_pso_calls = 0, s_perf_pso_miss = 0, s_perf_pso_hashbytes = 0;
static u64    s_perf_nverts = 0;
static u64    s_perf_texbytes = 0;
static int    s_perf_ntex = 0;
static double perf_now(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}
/* RSX_PSO_STAGE_TRACE=1: the PSO stage trace reads the perf clock. Its frame
 * field is the frame column of frames.csv (rsx_pso_stage_trace.h). */
#define RSX_PSO_TRACE_NOW_NS() ((uint64_t)(perf_now() * 1e9))
#define RSX_PSO_TRACE_FRAME() (rsx_fps_stats_presents())
#include "rsx_shader_bytecode_backend.h"
/* GCM_FIFO_FAULT: the PSO window state for the fault record of the FIFO
 * walker. cellGcmSys.c reads the hook; the backend init sets it. */
#include "rsx_fifo_fault.h"
static unsigned long long rsx_pso_trace_fault(char* text, size_t capacity)
{ return rsx_pso_trace_fault_text(text, capacity); }
#include "rsx_chain_record.h"   /* bounded record of the submit, fence and flip path */
static rsx_chain_record s_chain;
static int s_chain_checked;     /* the switches are read at the first batch */

static int perf_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("PERF"); v = e ? atoi(e) : 0; }
    return v;
}
/* These switches only remove repeated host work. Guest draws stay intact. */
static int srv_reuse_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("RSX_SRV_REUSE"); v = e ? atoi(e) != 0 : 1; }
    return v;
}
static int single_pso_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("RSX_PSO_SINGLE_LOOKUP"); v = e ? atoi(e) != 0 : 1; }
    return v;
}
static int bind_reuse_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("RSX_BIND_REUSE"); v = e ? atoi(e) != 0 : 1; }
    return v;
}
/* RSX_PHASE_STATS=1: CPU phase reports and two GPU timestamps per batch.
 * RSX_PHASE_GPU_DRAWS=1 adds per-draw pairs. The frame-start fence supplies
 * readiness for both modes. */
#define PHASE_QUERIES (MAX_DRAWS * 2 + 2)
typedef struct {
    double gap, drain, prep, replay, pso, srv, composite, post, present, next, total;
    double gpu, gpu_small, gpu_other;
    u64 frames, presents, gpu_frames, ops, draws, small_draws, srv_views, srv_reuse, pso_binds;
    u64 pso_calls, srv_binds;
} PhaseStats;
static PhaseStats s_phase, s_phase_sum;
static double s_phase_last_end, s_phase_report_start;
static ID3D12QueryHeap* s_phase_queries;
static ID3D12Resource* s_phase_readback;
static u64 s_phase_frequency;
static u32 s_phase_query_n;
static int s_phase_gpu_draws;
static int s_phase_draw_active;
static const char* s_phase_draw_arm;
static rsx_draw_window s_phase_draw_window;
static int s_phase_draw_window_failed;
static u8 s_phase_small[RSX_DRAWS_LIMIT];
static FILE* s_phase_csv;
static int s_phase_csv_checked;
static u64 s_phase_gpu_frame, s_phase_gpu_result_frame;
/* The direct queue resolves the two queries before the next list reuses
 * them. Only the result and its frame ID must survive until the CPU read.
 * Before recording, batch_ring_begin retires the oldest slot. Draw mode
 * still needs the metadata of the previous batch and runs in lockstep. */
static u64 s_phase_batch_ids[RSX_BATCH_RING_DEPTH_MAX];
static u32 phase_batch_slot(void)
{
    return s_phase_gpu_draws ? 0u : (u32)(batch_ring_last() % batch_ring_depth());
}
static int s_phase_gpu_valid;
static double s_phase_gpu_ms, s_phase_gpu_small_ms, s_phase_gpu_other_ms;
static int phase_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("RSX_PHASE_STATS");
        v = (e && atoi(e) != 0) || getenv("RSX_PHASE_CSV") != NULL; }
    return v;
}
static int phase_draw_marker_ready(const char* path)
{
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}
static void phase_gpu_begin(void)
{
    static int failed;
    if (!phase_on() || failed) return;
    if (!s_phase_queries) {
        const char* draw_queries = getenv("RSX_PHASE_GPU_DRAWS");
        s_phase_gpu_draws = draw_queries && !strcmp(draw_queries, "1");
        if (s_phase_gpu_draws) s_phase_draw_arm = rsx_env_once("RSX_PHASE_DRAW_ARM_FILE");
        D3D12_QUERY_HEAP_DESC q = {0};
        q.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        q.Count = s_phase_gpu_draws ? PHASE_QUERIES : 2;
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = q.Count * 8u;
        if (!s_phase_gpu_draws) rd.Width *= batch_ring_depth();
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s_d3d.device->lpVtbl->CreateQueryHeap(s_d3d.device, &q,
                &IID_ID3D12QueryHeap, (void**)&s_phase_queries)) ||
            FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device,
                &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                NULL, &IID_ID3D12Resource, (void**)&s_phase_readback)) ||
            FAILED(s_d3d.cmd_queue->lpVtbl->GetTimestampFrequency(
                s_d3d.cmd_queue, &s_phase_frequency)) || !s_phase_frequency) {
            fprintf(stderr, "[RSXPHASE] GPU timestamps unavailable; CPU phases remain enabled\n");
            failed = 1; return;
        }
        fprintf(stderr, "[RSXPHASE] GPU timestamps mode=%s\n",
                s_phase_gpu_draws ? "draw" : "batch");
    }
    s_phase_query_n = 1;
    s_phase_gpu_frame = s_d3d.frame_count;
    s_phase_batch_ids[phase_batch_slot()] = s_phase_gpu_frame;
    s_phase_draw_active = s_phase_gpu_draws &&
        rsx_draw_window_take(&s_phase_draw_window, s_phase_draw_arm, phase_draw_marker_ready);
    if (s_phase_draw_active && s_phase_draw_window.remaining == RSX_DRAW_WINDOW_BATCHES - 1)
        fprintf(stderr, "[RSXPHASE] Draw window first_batch=%llu count=%u\n",
                (unsigned long long)s_phase_gpu_frame, RSX_DRAW_WINDOW_BATCHES);
    s_d3d.cmd_list->lpVtbl->EndQuery(s_d3d.cmd_list, s_phase_queries,
                                    D3D12_QUERY_TYPE_TIMESTAMP, 0);
}
static void phase_draw_rows_write(const u64* ticks, u32 query_n, u64 batch, u64 frequency);
static void phase_draw_window_flush(void);
static void phase_gpu_collect(void)
{
    s_phase_gpu_valid = 0;
    if (!phase_on() || !s_phase_query_n || !s_phase_readback || !s_phase_frequency) return;
    if (!s_phase_gpu_draws && batch_ring_on() && batch_ring_last() < batch_ring_depth()) return;
    const u32 slot = phase_batch_slot();
    s_phase_gpu_frame = s_phase_batch_ids[slot];
    u64* ticks = NULL;
    D3D12_RANGE r = {slot * 16u, slot * 16u + (SIZE_T)s_phase_query_n * 8};
    if (SUCCEEDED(s_phase_readback->lpVtbl->Map(s_phase_readback, 0, &r, (void**)&ticks))) {
        ticks += slot * 2u;  /* Map returns the start of the resource. */
        double scale = 1.0 / (double)s_phase_frequency;
        s_phase_sum.gpu += (ticks[s_phase_query_n - 1] - ticks[0]) * scale;
        s_phase_gpu_ms = (ticks[s_phase_query_n - 1] - ticks[0]) * scale * 1000.0;
        s_phase_gpu_small_ms = s_phase_gpu_other_ms = 0;
        for (u32 i = 1; i + 1 < s_phase_query_n - 1; i += 2) {
            double dt = (ticks[i + 1] - ticks[i]) * scale;
            if (s_phase_small[(i - 1) / 2]) {
                s_phase_sum.gpu_small += dt; s_phase_gpu_small_ms += dt * 1000.0;
            } else {
                s_phase_sum.gpu_other += dt; s_phase_gpu_other_ms += dt * 1000.0;
            }
        }
        s_phase_sum.gpu_frames++;
        s_phase_gpu_valid = 1; s_phase_gpu_result_frame = s_phase_gpu_frame;
        phase_draw_rows_write(ticks, s_phase_query_n, s_phase_gpu_frame, s_phase_frequency);
        D3D12_RANGE no_write = {0, 0};
        s_phase_readback->lpVtbl->Unmap(s_phase_readback, 0, &no_write);
    } else {
        phase_draw_rows_write(NULL, 0, 0, 0);
        if (s_phase_draw_active && s_phase_draw_window.armed)
            s_phase_draw_window_failed = 1;
    }
    if (s_phase_draw_active && s_phase_draw_window.armed && !s_phase_draw_window.remaining)
        phase_draw_window_flush();
    s_phase_query_n = 0;
}
static void phase_gpu_draw(int is_small, int end)
{
    if (!s_phase_draw_active || !s_phase_query_n) return;
    if (!end) s_phase_small[(s_phase_query_n - 1) / 2] = (u8)is_small;
    s_d3d.cmd_list->lpVtbl->EndQuery(s_d3d.cmd_list, s_phase_queries,
                                    D3D12_QUERY_TYPE_TIMESTAMP, s_phase_query_n++);
}
static void phase_gpu_end(void)
{
    if (!phase_on() || !s_phase_query_n) return;
    s_d3d.cmd_list->lpVtbl->EndQuery(s_d3d.cmd_list, s_phase_queries,
                                    D3D12_QUERY_TYPE_TIMESTAMP, s_phase_query_n++);
    s_d3d.cmd_list->lpVtbl->ResolveQueryData(s_d3d.cmd_list, s_phase_queries,
        D3D12_QUERY_TYPE_TIMESTAMP, 0, s_phase_query_n, s_phase_readback, phase_batch_slot() * 16u);
}

/* RSX draw CSV. RSX_PHASE_GPU_DRAWS=1 and a RSX_PHASE_CSV path start it.
 * The backend holds one row per timestamped draw of a batch. It writes the
 * rows when phase_gpu_collect reads the timestamps of that batch. The file
 * is rsx_draws.csv next to rsx_phases.csv. The file stops at
 * PHASE_DRAW_ROWS_MAX rows and the log says so. cmd, vc_sig, fc_sig and
 * state_eq tell whether a draw has the GPU state of the previous draw of
 * the batch. The rule is in the comment at phase_draw_rows_write.
 * The last four columns, vtx_ea, vtx_layout, vtx_off and vtx_imm, name the
 * vertex source of the draw (phase_draw_vertex_words, below this block). */
#ifndef PHASE_DRAW_ROWS_MAX
#define PHASE_DRAW_ROWS_MAX 2000000u
#endif
#define PHASE_DRAW_TARGETS  1u   /* OMSetRenderTargets is issued for this draw */
#define PHASE_DRAW_VIEWPORT 2u   /* viewport or scissor differs from the last issue */
#define PHASE_DRAW_PSO      4u   /* SetPipelineState is issued */
#define PHASE_DRAW_SRV      8u   /* root descriptor table 1 is issued */
#define PHASE_DRAW_CMD_CAPTURE    1u   /* the mid-batch snapshot and its target rebind sit before the draw */
#define PHASE_DRAW_CMD_CLEAR      2u   /* a clear record sits before the draw */
#define PHASE_DRAW_CMD_SAMPLERS   4u   /* another sampler table (root parameter 3) sits before the draw */
#define PHASE_DRAW_CMD_STENCIL    8u   /* another stencil reference sits before the draw */
#define PHASE_DRAW_CMD_DEPTHCLEAR 16u  /* the first use of a depth surface, its clear, sits before the draw */
typedef struct {
    u32 draw;         /* record index in the batch */
    u32 verts;        /* vertex_count of the record: the vertices it stores */
    u32 idx;          /* index_count of the record: 0 = DrawInstanced of verts, else DrawIndexedInstanced of idx */
    u32 prim;         /* rsx_topology of the record */
    u32 rt[4];        /* rt_off, rt_mrt[0..2]; 0 = display target */
    u32 zeta;         /* zeta_off */
    u32 vp_w, vp_h;   /* guest viewport size */
    int  vs;          /* vs_idx: vertex program slot, -1 = primary */
    u32 vs_hash;      /* FNV-1a of the vertex program ucode, 0 = primary */
    u32 fp;           /* fp_addr: guest fragment program address */
    u32 fp_snap;      /* content snapshot index + 1, 0 = none */
    u32 flags;
    u32 depth;        /* depth attachments the draw reads: two transitions each, inside gpu_us */
    u32 barriers;     /* offscreen target transitions before the draw plus 2 * depth */
    u32 query;        /* index of the start timestamp */
    u32 cmds;        /* PHASE_DRAW_CMD_* between the previous draw and this draw */
    u64 vc_sig;      /* signature of the b0 slot: vertex constants and viewport epilogue */
    u64 fc_sig;      /* signature of the b1 slot that the fragment shader reads; 0 = no b1 buffer */
    u64 vtx[4];      /* guest vertex words: address, attribute mask, hash of the descriptors, hash of the immediates */
} PhaseDrawRow;
static PhaseDrawRow s_draw_rows[RSX_DRAWS_LIMIT];
static u32 s_draw_rows_n;
static FILE* s_draw_csv;
static int s_draw_csv_checked, s_draw_csv_stopped;
static u64 s_draw_csv_rows;
static float s_draw_last_vp[4];
static long s_draw_last_sc[4];
static int s_draw_last_valid;
static u32 s_draw_cmds;               /* PHASE_DRAW_CMD_* up to the next row */
static const void* s_draw_samplers;   /* sampler table of the last draw */
static u32 s_draw_stencil;            /* stencil reference of the last draw with a stencil pipeline */
static u64 s_draw_sign[2];            /* signatures of the slots of the current draw */
static const unsigned char* s_draw_previous[2];   /* slots of the previous draw */
static u64 s_draw_vtx[4];             /* vertex words of the current draw: phase_draw_vertex_words */
/* rsx_draws.csv in the directory of RSX_PHASE_CSV. The result is NULL when
 * RSX_PHASE_CSV is unset or the path is too long. */
static const char* phase_draw_csv_path(void)
{
    static char path[1024];
    static int checked;
    if (!checked) {
        checked = 1;
        const char* phases = rsx_env_once("RSX_PHASE_CSV");
        const char* name = phases ? strrchr(phases, '\\') : NULL;
        const char* other = phases ? strrchr(phases, '/') : NULL;
        if (other && (!name || other > name)) name = other;
        size_t dir = name ? (size_t)(name - phases) + 1 : 0;
        if (phases && *phases && dir + sizeof "rsx_draws.csv" <= sizeof path) {
            memcpy(path, phases, dir);
            memcpy(path + dir, "rsx_draws.csv", sizeof "rsx_draws.csv");
        }
    }
    return path[0] ? path : NULL;
}
static int phase_draw_csv_on(void)
{
    static int v = -1;
    if (!s_phase_draw_active) return 0;
    if (v < 0) {
        const char* path = phase_draw_csv_path();
        v = s_phase_gpu_draws && s_phase_readback && path != NULL;
        if (v) fprintf(stderr, "[RSXPHASE] Draw CSV %s (stops at %u rows)\n", path, PHASE_DRAW_ROWS_MAX);
        else if (s_phase_gpu_draws)
            fprintf(stderr, "[RSXPHASE] Draw CSV off: RSX_PHASE_CSV gives no path\n");
    }
    return v;
}
/* Forget the rows of the previous batch. The next row has no earlier draw. */
static void phase_draw_batch_begin(void)
{
    s_draw_rows_n = 0;
    s_draw_last_valid = 0;
    s_draw_cmds = 0; s_draw_samplers = NULL; s_draw_stencil = 0;
    s_draw_previous[0] = s_draw_previous[1] = NULL;
}
/* Remember the viewport and scissor that the command list gets. Returns 1
 * when a value differs from the previous issue. */
static int phase_draw_viewport(float x, float y, float w, float h,
                               long left, long top, long right, long bottom)
{
    if (!phase_draw_csv_on()) return 0;
    int changed = !s_draw_last_valid || s_draw_last_vp[0] != x || s_draw_last_vp[1] != y ||
                  s_draw_last_vp[2] != w || s_draw_last_vp[3] != h ||
                  s_draw_last_sc[0] != left || s_draw_last_sc[1] != top ||
                  s_draw_last_sc[2] != right || s_draw_last_sc[3] != bottom;
    s_draw_last_vp[0] = x; s_draw_last_vp[1] = y; s_draw_last_vp[2] = w; s_draw_last_vp[3] = h;
    s_draw_last_sc[0] = left; s_draw_last_sc[1] = top;
    s_draw_last_sc[2] = right; s_draw_last_sc[3] = bottom;
    s_draw_last_valid = 1;
    return changed;
}
/* Depth attachments that the draw reads as a shader resource. Each one makes
 * two transitions around the draw (rsx_d3d12_native_depth.inc). Depth alias
 * conversions make more barriers; this count does not include them. */
static u32 phase_draw_depth_slots(const D3D12DrawRecord* dr)
{
    u32 n = 0;
    for (u32 unit = 0; unit < 16; unit++) {
        if (!(dr->depth_sample_mask & (1u << unit))) continue;
        u32 earlier;
        for (earlier = 0; earlier < unit; earlier++)
            if ((dr->depth_sample_mask & (1u << earlier)) &&
                dr->depth_sampled_slot[earlier] == dr->depth_sampled_slot[unit]) break;
        if (earlier == unit) n++;
    }
    return n;
}
/* Signature of the bytes that a constant slot holds for one draw: the
 * signature of the previous draw when its bytes are equal (most draws repeat
 * their constants), else FNV-1a of the 8-byte words. */
static u64 phase_draw_sig(const unsigned char* bytes, const unsigned char* previous,
                          u64 previous_sig, u32 size)
{
    if (previous && !memcmp(bytes, previous, size)) return previous_sig;
    u64 h = 1469598103934665603ull;
    for (u32 i = 0; i < size; i += 8) {
        u64 word;
        memcpy(&word, bytes + i, sizeof word);
        h ^= word; h *= 1099511628211ull;
    }
    return h;
}
/* The bytes of b0 that vp_record_cb writes: the vertex constants and the
 * 8 floats of the viewport epilogue. */
#define PHASE_DRAW_B0_BYTES (RSX_MAX_VERTEX_CONSTANTS * 16 + 32)
/* Signatures of the constant slots of one draw. Call it before the start
 * timestamp of the draw, after the last write to the slots of the draw. b0
 * holds the vertex constants and the viewport epilogue. The fragment shader
 * reads fp_constants[0..n) of b1, n = fp_const_n (n = 0 reads one), and
 * fp_alpha after them (vp_record_fp_b1). A refused slot (n = 0xFFFF) covers
 * the whole slot. The record reads the mapped upload buffers, never guest
 * memory. */
static void phase_draw_sign(const D3D12DrawRecord* dr)
{
    if (!phase_draw_csv_on() || !s_phase_query_n) return;
    const unsigned char* b0 = (const unsigned char*)s_d3d.vp_cb_mapped +
        ((u64)s_d3d.vp_parity * MAX_DRAWS + dr->cb_slot) * VP_CB_STRIDE;
    const unsigned char* b1 = s_d3d.vp_fpcb_mapped ? (const unsigned char*)s_d3d.vp_fpcb_mapped +
        ((u64)s_d3d.vp_parity * MAX_DRAWS + dr->cb_slot) * VP_FPCB_STRIDE : NULL;
    u32 n = dr->fp_const_n;
    u32 bytes = n >= VP_FPCB_MAX_CONSTS ? VP_FPCB_STRIDE : (n ? n + 1u : 2u) * 16u;
    s_draw_sign[0] = phase_draw_sig(b0, s_draw_previous[0], s_draw_sign[0], PHASE_DRAW_B0_BYTES);
    s_draw_sign[1] = b1 ? phase_draw_sig(b1, s_draw_previous[1], s_draw_sign[1], bytes) : 0;
    s_draw_previous[0] = b0; s_draw_previous[1] = b1;
}
/* The sampler table that a draw issued to root parameter 3. The tables are
 * deduplicated by content and immutable for a batch
 * (rsx_d3d12_sampler_tables.inc), so the pointer is the identity of the
 * table. */
static void phase_draw_samplers(const void* table)
{
    if (!phase_draw_csv_on() || !s_phase_query_n) return;
    if (table == s_draw_samplers) return;
    s_draw_samplers = table;
    s_draw_cmds |= PHASE_DRAW_CMD_SAMPLERS;
}
/* The stencil reference of a draw with a stencil pipeline. The backend
 * issues OMSetStencilRef for each such draw and has no flag for it. */
static void phase_draw_stencil(u32 reference)
{
    if (!phase_draw_csv_on() || !s_phase_query_n) return;
    if (s_draw_stencil != reference) s_draw_cmds |= PHASE_DRAW_CMD_STENCIL;
    s_draw_stencil = reference;
}
/* Start the row of one draw. Call it after phase_gpu_draw(is_small, 0), which
 * writes the start timestamp. barriers counts the transitions before that
 * timestamp. */
static void phase_draw_row(const D3D12DrawRecord* dr, u32 draw, u32 flags, u32 barriers)
{
    if (!phase_draw_csv_on() || !s_phase_query_n || s_draw_rows_n >= MAX_DRAWS) return;
    PhaseDrawRow* row = &s_draw_rows[s_draw_rows_n++];
    row->draw = draw; row->verts = dr->vertex_count + dr->seg_verts; row->idx = dr->index_count; row->prim = dr->topology;
    row->rt[0] = dr->rt_off; row->rt[1] = dr->rt_mrt[0];
    row->rt[2] = dr->rt_mrt[1]; row->rt[3] = dr->rt_mrt[2];
    row->zeta = dr->zeta_off; row->vp_w = dr->vp_w; row->vp_h = dr->vp_h;
    row->vs = dr->vs_idx; row->fp = dr->fp_addr; row->fp_snap = dr->fp_snap;
    /* The record holds its slot until the batch is submitted, so the hash is
     * the one the draw was recorded with. */
    row->vs_hash = dr->vs_idx >= 0 && dr->vs_idx < s_d3d.vp_vs_n ? s_d3d.vp_vs[dr->vs_idx].hash : 0;
    row->flags = flags; row->depth = phase_draw_depth_slots(dr);
    row->barriers = barriers + 2u * row->depth;
    row->cmds = s_draw_cmds; s_draw_cmds = 0;
    row->vc_sig = s_draw_sign[0]; row->fc_sig = s_draw_sign[1];
    row->vtx[0] = s_draw_vtx[0]; row->vtx[1] = s_draw_vtx[1];
    row->vtx[2] = s_draw_vtx[2]; row->vtx[3] = s_draw_vtx[3];
    s_draw_vtx[0] = s_draw_vtx[1] = s_draw_vtx[2] = s_draw_vtx[3] = 0;
    row->query = s_phase_query_n - 1;
}
/* Write the rows of one batch with its timestamps. frequency converts ticks
 * to seconds. ticks is NULL when the readback failed; the rows are then
 * dropped. gap_us is the time from the previous timestamp to the start of
 * the draw: target, viewport and pipeline changes and the offscreen target
 * transitions, barriers - 2 * depth of them. gpu_us holds the depth
 * transitions around the draw and the draw itself. The first draw of a batch
 * starts at the batch timestamp. idx is 0 when gpu_pso_draw issues
 * DrawInstanced of verts vertices (RSX_VP_IDXBUF off: guest index lists are
 * expanded to vertices at record time). An indexed record (idx > 0) draws
 * its idx indices through its own index buffer view; that view is data the
 * draw reads, not a state flag.
 *
 * cmd: 1 = the mid-batch snapshot and its target rebind, 2 = a clear record,
 * 4 = another sampler table, 8 = another stencil reference, 16 = the first
 * use of a depth surface, each between the previous draw and this draw.
 * vc_sig and fc_sig are FNV-1a of the 8-byte words of the b0 and the b1
 * constant slot of the draw (phase_draw_sign).
 *
 * state_eq is 1 when this draw has the GPU state of the previous draw of the
 * batch: the row has no flag, cmd is 0, and the primitive type is unchanged.
 * The signatures vc_sig and fc_sig equal those of the previous row.
 * The first row of a batch has state_eq = 0. A switch between a triangle
 * list and a strip changes the primitive type even with the same pipeline.
 * barriers is not part of state_eq: a barrier changes a resource state,
 * not a binding.
 *
 * vtx_ea, vtx_layout, vtx_off and vtx_imm are the guest vertex words of the
 * draw (phase_draw_vertex_words). The four words are 0 when the backend has
 * no guest state for the draw. */
static void phase_draw_rows_write(const u64* ticks, u32 query_n, u64 batch, u64 frequency)
{
    if (!s_draw_rows_n) return;
    if (!ticks || s_draw_csv_stopped) { s_draw_rows_n = 0; return; }
    if (!s_draw_csv_checked) {
        s_draw_csv_checked = 1;
        const char* path = phase_draw_csv_path();
        s_draw_csv = fopen(path, "w");
        if (s_draw_csv) {
            setvbuf(s_draw_csv, NULL, _IOFBF, 16384);
            fprintf(s_draw_csv, "batch,draw,verts,idx,prim,rt0,rt1,rt2,rt3,zeta,vp_w,vp_h,vs,vs_hash,fp,fp_snap,"
                "rt_chg,vp_chg,pso_chg,srv_chg,barriers,depth,gap_us,gpu_us,cmd,vc_sig,fc_sig,state_eq,"
                "vtx_ea,vtx_layout,vtx_off,vtx_imm\n");
        } else fprintf(stderr, "[RSXPHASE] Cannot open draw CSV: %s\n", path);
    }
    double scale = 1e6 / (double)frequency;
    for (u32 i = 0; s_draw_csv && i < s_draw_rows_n; i++) {
        const PhaseDrawRow* row = &s_draw_rows[i];
        if (row->query + 2 >= query_n) continue;   /* no end timestamp in the batch */
        if (s_draw_csv_rows >= PHASE_DRAW_ROWS_MAX) {
            fprintf(stderr, "[RSXPHASE] Draw CSV stopped at %u rows: %s\n",
                    PHASE_DRAW_ROWS_MAX, phase_draw_csv_path());
            fflush(s_draw_csv);
            s_draw_csv_stopped = 1;
            break;
        }
        u64 before = i ? ticks[s_draw_rows[i - 1].query + 1] : ticks[0];
        /* The previous row: a row without an end timestamp is the last of a batch. */
        const PhaseDrawRow* prior = i ? &s_draw_rows[i - 1] : NULL;
        int same = prior && !row->flags && !row->cmds &&
                   row->prim == prior->prim &&
                   row->vc_sig == prior->vc_sig && row->fc_sig == prior->fc_sig;
        fprintf(s_draw_csv, "%llu,%u,%u,%u,%u,%08X,%08X,%08X,%08X,%08X,%u,%u,%d,%08X,%08X,%u,%u,%u,%u,%u,%u,%u,%.3f,%.3f,"
            "%u,%016llX,%016llX,%u,%016llX,%08llX,%016llX,%016llX\n",
            (unsigned long long)batch, row->draw, row->verts, row->idx, row->prim,
            row->rt[0], row->rt[1], row->rt[2], row->rt[3], row->zeta, row->vp_w, row->vp_h,
            row->vs, row->vs_hash, row->fp, row->fp_snap,
            (row->flags & PHASE_DRAW_TARGETS) != 0, (row->flags & PHASE_DRAW_VIEWPORT) != 0,
            (row->flags & PHASE_DRAW_PSO) != 0, (row->flags & PHASE_DRAW_SRV) != 0,
            row->barriers, row->depth, (double)(ticks[row->query] - before) * scale,
            (double)(ticks[row->query + 1] - ticks[row->query]) * scale,
            row->cmds, (unsigned long long)row->vc_sig, (unsigned long long)row->fc_sig, same != 0,
            (unsigned long long)row->vtx[0], (unsigned long long)row->vtx[1], (unsigned long long)row->vtx[2],
            (unsigned long long)row->vtx[3]);
        s_draw_csv_rows++;
    }
    s_draw_rows_n = 0;
}
static void phase_draw_window_flush(void)
{
    if (s_draw_csv && !fflush(s_draw_csv) && !ferror(s_draw_csv) && !s_phase_draw_window_failed)
        fprintf(stderr, "[RSXPHASE] Draw window last_batch=%llu rows=%llu\n",
                (unsigned long long)s_phase_gpu_frame, (unsigned long long)s_draw_csv_rows);
}
/* End of the RSX draw CSV block. */

/* The vertex words of the current draw for the last four columns of
 * rsx_draws.csv. Call it before phase_draw_sign. They tell why two draws
 * with the same vertex count and the same programs have another vertex cache
 * key from one frame to the next. vtx_ea is the guest offset of the first
 * enabled attribute with a stride. vtx_layout is the mask of the enabled
 * attributes with a stride (bit = attribute number). vtx_off is FNV-1a of the
 * 4-byte words of the 16 attribute descriptors (offset, stride, size, type,
 * frequency). vtx_imm is FNV-1a of the 16 immediate vectors vertex_data4f.
 * No cost without the per-draw trace. */
static void phase_draw_vertex_words(void)
{
    if (!phase_draw_csv_on() || !s_phase_query_n) return;
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!st) return;
    u64 off = 1469598103934665603ull, imm = 1469598103934665603ull;
    u64 ea = 0, mask = 0;
    for (u32 a = 0; a < 16; a++) {
        const rsx_vertex_attrib* att = &st->vertex_attribs[a];
        u32 words[8];
        words[0] = att->offset; words[1] = att->stride;
        words[2] = (att->size << 8) | att->type; words[3] = att->frequency;
        memcpy(words + 4, st->vertex_data4f[a], 16);
        if (att->enabled && att->stride) {
            if (!mask) ea = att->offset;
            mask |= 1ull << a;
        }
        for (u32 w = 0; w < 4; w++) { off ^= words[w]; off *= 1099511628211ull; }
        for (u32 w = 4; w < 8; w++) { imm ^= words[w]; imm *= 1099511628211ull; }
    }
    s_draw_vtx[0] = ea; s_draw_vtx[1] = mask; s_draw_vtx[2] = off; s_draw_vtx[3] = imm;
}

/* ---- Pass timer (rsx_pass.csv) -------------------------------------------
 * RSX_PASS_PROFILE=0 stops it. It needs RSX_PHASE_STATS=1 or RSX_PHASE_CSV
 * (phase_on). RSX_PASS_SLOTS (8 to 1024, default 64) is the capacity of the
 * table of a batch. One row per pass and batch. A pass is the target set of a
 * record: the colour targets, the depth target and the size.
 *   guest_draws   draw and clear callbacks that added to the pass
 *   draws, verts  GPU draws issued for the pass and their vertices
 *   merged_draws  guest draws added to the record of an earlier draw
 *   cb_reused     records that bind the constant slots of the previous record
 *   mr1..mr11     guest draws that vp_draw_merge refused, one column per
 *                 refusal rule (rules 1 to 11, in the order of its tests)
 *   capture_ms    FIFO decode and record time: from the end of the previous
 *                 draw callback (or of the previous batch) to the end of each
 *                 callback of the pass
 *   prep_ms       SRV window and PSO lookup of the records of the pass
 *   replay_ms     command record time from the draw of the previous record
 *                 to the draw of each record of the pass
 *   cpu_ms        capture_ms + prep_ms + replay_ms
 * The GPU time stays per batch (gpu_ms of rsx_phases.csv). The part of a
 * draw callback before a capacity submit inside it belongs to no pass. */
/* Build 5: 64. A batch of build 4 on the Steam Deck held 38 passes of 32x32
 * pixels before the scene passes (a merged draw makes no record), so a table
 * of 32 slots overflowed. The passes beyond the table share one row. */
#define RSX_PASS_SLOTS 64
/* RSX_PASS_SLOTS is also a switch: the capacity of the table of a batch,
 * read once, 8 to RSX_PASS_SLOTS_MAX. A value outside the range stops the run
 * at the first batch. The arrays hold the maximum. The row of the passes
 * beyond the table is always the last slot of the capacity. */
#define RSX_PASS_SLOTS_MIN 8
#define RSX_PASS_SLOTS_MAX 1024
/* The key fields of the row of the passes beyond a table. That row prints as
 * FFFFFFFF.FFFFFFFF.FFFFFFFF.FFFFFFFF.FFFFFFFF.4294967295x4294967295, and
 * its [RSXPASS] line starts with the word "overflow". */
#define RSX_PASS_OVERFLOW_KEY 0xFFFFFFFFu
#define RSX_MERGE_RULES 11
#define RSX_PASS_PRIMS 5
typedef struct {
    u32 rt0, rt1, rt2, rt3, zeta, w, h;
    u64 guest_draws, draws, merged, reused, verts;
    double capture, prep, replay;
    u64 refused[RSX_MERGE_RULES];
    u64 prims[RSX_PASS_PRIMS];   /* guest draws by primitive: triangles, quads, strips, fans, other */
} RsxPassStats;
static RsxPassStats s_pass[RSX_PASS_SLOTS_MAX + 1];   /* the last used slot holds the passes beyond the table */
static RsxPassStats s_pass_sum[RSX_PASS_SLOTS_MAX + 1];
static u32 s_pass_n, s_pass_sum_n, s_pass_overflow;
static RsxPassStats* s_pass_last;
static FILE* s_pass_csv;
static int s_pass_csv_checked;
static double s_pass_capture_t0 = -1.0, s_pass_replay_t0 = -1.0;
static int pass_profile_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char* e = rsx_env_once("RSX_PASS_PROFILE");
        v = phase_on() && (e ? atoi(e) != 0 : 1);
    }
    return v;
}
static u32 s_pass_slots;            /* the capacity of the table */
static int s_pass_slots_checked;
/* The capacity of the table: RSX_PASS_SLOTS, read once. The default is the
 * value of the macro. A value outside 8 to RSX_PASS_SLOTS_MAX, or one with
 * text after it, stops the run at the first batch. */
static u32 pass_slot_count(void)
{
    if (!s_pass_slots_checked) {
        s_pass_slots_checked = 1;
        char* end = NULL;
        const char* e = rsx_env_once("RSX_PASS_SLOTS");
        const long n = e && *e ? strtol(e, &end, 10) : RSX_PASS_SLOTS;
        if (n < RSX_PASS_SLOTS_MIN || n > RSX_PASS_SLOTS_MAX || (end && *end)) {
            fprintf(stderr, "[RSXPASS] invalid RSX_PASS_SLOTS=%s; use %d to %d\n",
                e ? e : "", RSX_PASS_SLOTS_MIN, RSX_PASS_SLOTS_MAX);
            abort();
        }
        s_pass_slots = (u32)n;
    }
    return s_pass_slots;
}
static int pass_key_equals(const RsxPassStats* a, const RsxPassStats* b)
{
    return a->rt0 == b->rt0 && a->rt1 == b->rt1 && a->rt2 == b->rt2 && a->rt3 == b->rt3 &&
           a->zeta == b->zeta && a->w == b->w && a->h == b->h;
}
/* The key of the row of the passes beyond a table, on p. The other fields
 * of p do not change. */
static void pass_overflow_key(RsxPassStats* p)
{
    p->rt0 = RSX_PASS_OVERFLOW_KEY; p->rt1 = RSX_PASS_OVERFLOW_KEY; p->rt2 = RSX_PASS_OVERFLOW_KEY;
    p->rt3 = RSX_PASS_OVERFLOW_KEY; p->zeta = RSX_PASS_OVERFLOW_KEY; p->w = RSX_PASS_OVERFLOW_KEY;
    p->h = RSX_PASS_OVERFLOW_KEY;
}
/* No counts and the overflow key: the row of the passes beyond the table of
 * the current batch. It starts so at the first pass beyond the table and
 * again at the end of each batch. */
static void pass_overflow_reset(void)
{
    RsxPassStats* p = &s_pass[pass_slot_count()];
    memset(p, 0, sizeof *p);
    pass_overflow_key(p);
}
/* The pass of a record of the current batch. Passes come in runs, so the
 * last pass is compared first. A new pass takes the next slot of the table;
 * the passes beyond the table share the last slot. */
static RsxPassStats* pass_of(const D3D12DrawRecord* dr)
{
    RsxPassStats key;
    memset(&key, 0, sizeof key);
    key.rt0 = dr->rt_off; key.rt1 = dr->rt_mrt[0]; key.rt2 = dr->rt_mrt[1];
    key.rt3 = dr->rt_mrt[2]; key.zeta = dr->zeta_off; key.w = dr->rt_w; key.h = dr->rt_h;
    if (s_pass_last && pass_key_equals(s_pass_last, &key)) return s_pass_last;
    for (u32 i = 0; i < s_pass_n; i++)
        if (pass_key_equals(&s_pass[i], &key)) { s_pass_last = &s_pass[i]; return s_pass_last; }
    if (s_pass_n < pass_slot_count()) {
        s_pass_last = &s_pass[s_pass_n++];
        *s_pass_last = key;
        return s_pass_last;
    }
    if (!s_pass_overflow) pass_overflow_reset();
    s_pass_overflow = 1;
    return &s_pass[pass_slot_count()];
}
/* The column group of the primitive of a draw in rsx_pass.csv. */
static u32 pass_prim_bucket(u32 primitive)
{
    switch (primitive) {
    case RSX_PRIMITIVE_TRIANGLES: return 0;
    case RSX_PRIMITIVE_QUADS: return 1;
    case RSX_PRIMITIVE_TRIANGLE_STRIP: return 2;
    case RSX_PRIMITIVE_TRIANGLE_FAN: return 3;
    default: return 4;
    }
}
/* End of a draw or clear callback. The time since the previous end belongs
 * to the pass of the last record. primitive is the guest primitive of the
 * draw; a clear passes 0 and counts in no primitive group. */
static void pass_capture_end(u32 primitive)
{
    const double now = perf_now();
    if (s_d3d.draw_count) {
        RsxPassStats* p = pass_of(&s_d3d.draws[s_d3d.draw_count - 1u]);
        if (s_pass_capture_t0 >= 0.0) p->capture += now - s_pass_capture_t0;
        p->guest_draws++;
        if (primitive) p->prims[pass_prim_bucket(primitive)]++;
    }
    s_pass_capture_t0 = now;
}
/* SRV window and PSO lookup time of one record of the prep loop. */
static void pass_prep_add(const D3D12DrawRecord* dr, double seconds)
{
    pass_of(dr)->prep += seconds;
}
/* A record draws: command record time since the previous draw of the batch. */
static void pass_replay_draw(const D3D12DrawRecord* dr)
{
    const double now = perf_now();
    RsxPassStats* p = pass_of(dr);
    if (s_pass_replay_t0 >= 0.0) p->replay += now - s_pass_replay_t0;
    s_pass_replay_t0 = now;
    if (s_chain.live && s_chain.frames) s_chain.replay_stamp = now;
    p->draws++;
    p->verts += dr->vertex_count + dr->seg_verts;
}
/* rsx_pass.csv in the directory of RSX_PHASE_CSV. RSX_PASS_CSV gives another
 * path. The result is NULL when neither gives a path. */
static const char* pass_csv_path(void)
{
    static char path[1024];
    const char* own = rsx_env_once("RSX_PASS_CSV");
    if (own && *own) return own;
    const char* phases = rsx_env_once("RSX_PHASE_CSV");
    const char* name = phases ? strrchr(phases, '\\') : NULL;
    const char* other = phases ? strrchr(phases, '/') : NULL;
    if (other && (!name || other > name)) name = other;
    const size_t dir = name ? (size_t)(name - phases) + 1 : 0;
    if (!phases || !*phases || dir + sizeof "rsx_pass.csv" > sizeof path) return NULL;
    memcpy(path, phases, dir);
    memcpy(path + dir, "rsx_pass.csv", sizeof "rsx_pass.csv");
    return path;
}
/* The entry of the one second report for a pass. */
static RsxPassStats* pass_sum_of(const RsxPassStats* p)
{
    u32 k = 0;
    while (k < s_pass_sum_n && !pass_key_equals(&s_pass_sum[k], p)) k++;
    if (k == s_pass_sum_n) {
        if (s_pass_sum_n == pass_slot_count()) return &s_pass_sum[pass_slot_count()];
        memset(&s_pass_sum[k], 0, sizeof s_pass_sum[k]);
        memcpy(&s_pass_sum[k], p, 7 * sizeof(u32));
        s_pass_sum_n = k + 1;
    }
    return &s_pass_sum[k];
}
/* End of a batch: the rows of its passes, then the sums of the report. now
 * is the end of the batch: the next draw callback starts there. */
static void pass_batch_write(double now)
{
    if (!s_pass_csv_checked) {
        s_pass_csv_checked = 1;
        const char* path = pass_csv_path();
        if (path) {
            s_pass_csv = fopen(path, "w");
            if (s_pass_csv) {
                setvbuf(s_pass_csv, NULL, _IOFBF, 16384);
                fprintf(s_pass_csv, "frame,tid,t_ms,presented,pass,rt0,rt1,rt2,rt3,zeta,w,h,"
                    "guest_draws,draws,merged_draws,cb_reused,verts,capture_ms,prep_ms,replay_ms,cpu_ms,"
                    "mr1,mr2,mr3,mr4,mr5,mr6,mr7,mr8,mr9,mr10,mr11,"
                    "prim_triangles,prim_quads,prim_strips,prim_fans,prim_other\n");
            } else fprintf(stderr, "[RSXPASS] Cannot open pass CSV: %s\n", path);
        }
    }
    const u32 n = s_pass_n + s_pass_overflow;
    for (u32 i = 0; i < n; i++) {
        const RsxPassStats* p = &s_pass[i];
        if (s_pass_csv) {
            fprintf(s_pass_csv, "%llu,%lu,%.3f,%llu,%08X.%08X.%08X.%08X.%08X.%ux%u,"
                "%08X,%08X,%08X,%08X,%08X,%u,%u,%llu,%llu,%llu,%llu,%llu,%.3f,%.3f,%.3f,%.3f",
                (unsigned long long)(s_d3d.frame_count - 1), GetCurrentThreadId(), now * 1000.0,
                (unsigned long long)s_phase.presents, p->rt0, p->rt1, p->rt2, p->rt3, p->zeta, p->w, p->h,
                p->rt0, p->rt1, p->rt2, p->rt3, p->zeta, p->w, p->h,
                (unsigned long long)p->guest_draws, (unsigned long long)p->draws,
                (unsigned long long)p->merged, (unsigned long long)p->reused,
                (unsigned long long)p->verts, p->capture * 1000.0, p->prep * 1000.0,
                p->replay * 1000.0, (p->capture + p->prep + p->replay) * 1000.0);
            for (u32 r = 0; r < RSX_MERGE_RULES; r++)
                fprintf(s_pass_csv, ",%llu", (unsigned long long)p->refused[r]);
            for (u32 k = 0; k < RSX_PASS_PRIMS; k++)
                fprintf(s_pass_csv, ",%llu", (unsigned long long)p->prims[k]);
            fputc('\n', s_pass_csv);
        }
        RsxPassStats* t = i == pass_slot_count() ? &s_pass_sum[pass_slot_count()] : pass_sum_of(p);
        t->capture += p->capture; t->prep += p->prep; t->replay += p->replay;
        t->guest_draws += p->guest_draws; t->draws += p->draws; t->merged += p->merged;
        t->reused += p->reused; t->verts += p->verts;
        for (u32 r = 0; r < RSX_MERGE_RULES; r++) t->refused[r] += p->refused[r];
        for (u32 k = 0; k < RSX_PASS_PRIMS; k++) t->prims[k] += p->prims[k];
    }
    pass_overflow_reset();
    s_pass_n = 0; s_pass_overflow = 0; s_pass_last = NULL;
    s_pass_capture_t0 = now;
    s_pass_replay_t0 = -1.0;
}
/* The [RSXPASS] lines of the one second report, to out. ms is the length of
 * a frame of the report interval in milliseconds. The last row holds the
 * passes beyond the report table: it prints with the overflow key, and its
 * line starts with the word "overflow". */
#define PASS_REPORT_ROWS 12u
static double pass_report_cost(const RsxPassStats* t)
{
    return t->capture + t->prep + t->replay;
}
static void pass_report_to(FILE* out, double ms)
{
    /* The PASS_REPORT_ROWS passes with the largest part of the frame time.
     * Passes with the same part keep the table order. The overflow row is
     * always in the report. */
    u32 pick[RSX_PASS_SLOTS_MAX + 1u], n = 0;
    for (u32 k = 0; k < s_pass_sum_n; k++)
        if (s_pass_sum[k].guest_draws || s_pass_sum[k].draws) pick[n++] = k;
    for (u32 i = 0; i + 1u < n; i++) {
        u32 best = i;
        for (u32 j = i + 1u; j < n; j++) {
            const double c = pass_report_cost(&s_pass_sum[pick[j]]), b = pass_report_cost(&s_pass_sum[pick[best]]);
            if (c > b || (c == b && pick[j] < pick[best])) best = j;
        }
        const u32 t = pick[i]; pick[i] = pick[best]; pick[best] = t;
    }
    if (n > PASS_REPORT_ROWS) n = PASS_REPORT_ROWS;
    for (u32 i = 0; i + 1u < n; i++) {
        u32 best = i;
        for (u32 j = i + 1u; j < n; j++) if (pick[j] < pick[best]) best = j;
        const u32 t = pick[i]; pick[i] = pick[best]; pick[best] = t;
    }
    const u32 slots = pass_slot_count();
    for (u32 i = 0; i < n + 1u; i++) {
        const u32 k = i < n ? pick[i] : slots;
        const RsxPassStats* t = &s_pass_sum[k];
        if (!t->guest_draws && !t->draws) continue;
        RsxPassStats keyed;
        if (k == slots) { keyed = *t; pass_overflow_key(&keyed); t = &keyed; }
        fprintf(out, "[RSXPASS] %s%08X.%08X.%08X.%08X.%08X.%ux%u draws=%.1f merged=%.1f reused=%.1f"
            " capture=%.3f prep=%.3f replay=%.3f mr=%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%.0f"
            " prim=%.0f/%.0f/%.0f/%.0f/%.0f\n",
            k == slots ? "overflow " : "",
            t->rt0, t->rt1, t->rt2, t->rt3, t->zeta, t->w, t->h,
            (double)t->draws * ms, (double)t->merged * ms, (double)t->reused * ms,
            t->capture * ms, t->prep * ms, t->replay * ms,
            (double)t->refused[0] * ms, (double)t->refused[1] * ms, (double)t->refused[2] * ms,
            (double)t->refused[3] * ms, (double)t->refused[4] * ms, (double)t->refused[5] * ms,
            (double)t->refused[6] * ms, (double)t->refused[7] * ms, (double)t->refused[8] * ms,
            (double)t->refused[9] * ms, (double)t->refused[10] * ms,
            (double)t->prims[0] * ms, (double)t->prims[1] * ms, (double)t->prims[2] * ms,
            (double)t->prims[3] * ms, (double)t->prims[4] * ms);
    }
}
/* The report on the error stream; then the sums start again. */
static void pass_report(double ms)
{
    pass_report_to(stderr, ms);
    memset(s_pass_sum, 0, sizeof s_pass_sum);
    s_pass_sum_n = 0;
}
/* End of the pass timer. */

/* DBG_LOCK: running clip-space centroid of the tracked mesh (RSX_DBG_VTX's
 * texture), so the debug camera can follow it. The ducks are driven by the
 * physics sim and drift every frame, so a fixed DBG_CENTER loses them as soon
 * as the magnification is high enough to make one recognisable. */
static float s_lock_x = 0.0f, s_lock_y = 0.0f;
static int   s_lock_valid = 0;
/* Accumulated over one frame, published at the frame boundary. Averaging as the
 * frame is recorded makes the aim wander while it is being used, which at high
 * magnification walks the target off-screen entirely. */
static double s_lock_sx = 0.0, s_lock_sy = 0.0;
static u32    s_lock_n  = 0;

/* ---------------------------------------------------------------------------
 * Win32 window
 * -----------------------------------------------------------------------*/

static LRESULT CALLBACK d3d12_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CLOSE:
        s_d3d.window_closed = 1;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_KEYDOWN:
        /* Swallowed. Esc is the pad's START key (see libs/input/cellPad.c
         * keyboard map); quit with the close button or Alt+F4 (WM_CLOSE). */
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND create_window(u32 width, u32 height, const char* title)
{
    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = d3d12_wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "ps3recomp_d3d12";
    RegisterClassExA(&wc);

    RECT wr = {0, 0, (LONG)width, (LONG)height};
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    /* Probe boots shouldn't steal focus on the primary monitor: RSX_WIN_X /
     * RSX_WIN_Y (decimal, negative allowed) place the window instead of
     * CW_USEDEFAULT. Applies at every window (re)creation. */
    static int wx = -2, wy = 0;
    if (wx == -2) {
        const char* ex = getenv("RSX_WIN_X");
        const char* ey = getenv("RSX_WIN_Y");
        wx = ex ? atoi(ex) : (int)0x80000000U /* CW_USEDEFAULT */;
        wy = ey ? atoi(ey) : 0;
    }

    /* Keep the display awake (see rsx_null_backend.c). */
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    HWND hwnd = CreateWindowExA(
        0, "ps3recomp_d3d12",
        title ? title : "ps3recomp (D3D12)",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        wx, wy,
        wr.right - wr.left, wr.bottom - wr.top,
        NULL, NULL, GetModuleHandle(NULL), NULL);
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOW);
        /* The first show can consume an inherited SW_HIDE startup setting. */
        if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
    }
    return hwnd;
}

/* ---------------------------------------------------------------------------
 * D3D12 initialization
 * -----------------------------------------------------------------------*/

/* RSX_HEADLESS: offscreen rendering without a Win32 window or DXGI swap chain.
 * Unset, empty, or "0" keeps the windowed default; exact "1" selects headless
 * offscreen mode; any other nonempty value is rejected during initialization. */
static int rsx_headless_parse(const char* value, int* out_headless)
{
    if (!value || !value[0] || strcmp(value, "0") == 0) {
        *out_headless = 0;
        return 0;
    }
    if (strcmp(value, "1") == 0) {
        *out_headless = 1;
        return 0;
    }
    return -1;
}

static int rsx_headless_read_once(int* out_headless)
{
    static int s_headless = -2;
    if (s_headless == -2) {
        const char* raw = getenv("RSX_HEADLESS");
        int parsed = 0;
        if (rsx_headless_parse(raw, &parsed) != 0) {
            fprintf(stderr, "[D3D12] ERROR: invalid RSX_HEADLESS='%s' (expected 0 or 1)\n", raw);
            s_headless = -1;
        } else {
            s_headless = parsed;
        }
    }
    if (s_headless < 0) return -1;
    *out_headless = s_headless;
    return 0;
}

/* RSX_VSYNC: host Present sync policy. Unset, empty, or "1" enables vsync
 * (default); exact "0" disables vsync and enables tearing when supported;
 * any other nonempty value is rejected during backend initialization. */
static int rsx_vsync_parse(const char* value, int* out_vsync)
{
    if (!value || !value[0] || strcmp(value, "1") == 0) {
        *out_vsync = 1;
        return 0;
    }
    if (strcmp(value, "0") == 0) {
        *out_vsync = 0;
        return 0;
    }
    return -1;
}

static int rsx_vsync_read_once(int* out_vsync)
{
    static int s_vsync = -2;
    if (s_vsync == -2) {
        const char* raw = getenv("RSX_VSYNC");
        int parsed = 1;
        if (rsx_vsync_parse(raw, &parsed) != 0) {
            fprintf(stderr, "[D3D12] ERROR: invalid RSX_VSYNC='%s' (expected 0 or 1)\n", raw);
            s_vsync = -1;
        } else {
            s_vsync = parsed;
        }
    }
    if (s_vsync < 0) return -1;
    *out_vsync = s_vsync;
    return 0;
}

static UINT rsx_query_swap_chain_flags(IDXGIFactory4* factory, int vsync, int* out_tearing_supported)
{
    BOOL allow = FALSE;
    HRESULT feature_hr = E_NOINTERFACE;
    IDXGIFactory5* f5 = NULL;
    if (factory && SUCCEEDED(factory->lpVtbl->QueryInterface(factory, &IID_IDXGIFactory5, (void**)&f5)) && f5) {
        feature_hr = f5->lpVtbl->CheckFeatureSupport(
            f5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow);
        f5->lpVtbl->Release(f5);
    }
    const int supported = SUCCEEDED(feature_hr) && allow;
    if (out_tearing_supported) *out_tearing_supported = supported;
    return (!vsync && supported) ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
}

static HRESULT rsx_present_params(IDXGISwapChain3* sc, int vsync, UINT swap_chain_flags,
                                  UINT* out_sync_interval, UINT* out_flags)
{
    if (vsync == 0) {
        UINT flags = 0;
        if (swap_chain_flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) {
            BOOL exclusive = FALSE;
            HRESULT h = sc->lpVtbl->GetFullscreenState(sc, &exclusive, NULL);
            if (FAILED(h)) return h;
            flags = exclusive ? 0u : DXGI_PRESENT_ALLOW_TEARING;
        }
        *out_sync_interval = 0;
        *out_flags = flags;
        return S_OK;
    }
    *out_sync_interval = 1;
    *out_flags = 0;
    return S_OK;
}

static int init_d3d12(u32 width, u32 height)
{
    HRESULT hr;

    /* Keep assertion policy independent of optional API validation. An explicit
     * D3D12_DBG=0 disables the layer in either build; unset retains the build
     * default. Device/queue/resource errors remain checked normally. */
    int debug_layer;
    {
        const char* e = getenv("D3D12_DBG");
#ifdef NDEBUG
        debug_layer = e && strcmp(e, "0") != 0;
#else
        debug_layer = !(e && strcmp(e, "0") == 0);
#endif
    }
    printf("[D3D12] Debug layer %s (D3D12_DBG=%s)\n",
           debug_layer ? "requested" : "off", getenv("D3D12_DBG") ? getenv("D3D12_DBG") : "unset");
    if (debug_layer) {
        ID3D12Debug* debug_controller = NULL;
        hr = D3D12GetDebugInterface(&IID_ID3D12Debug, (void**)&debug_controller);
        if (SUCCEEDED(hr) && debug_controller) {
            debug_controller->lpVtbl->EnableDebugLayer(debug_controller);
            debug_controller->lpVtbl->Release(debug_controller);
            printf("[D3D12] Debug layer enabled\n");
        } else {
            printf("[D3D12] Debug layer requested but unavailable (0x%08lX) -- "
                   "install 'Graphics Tools' optional feature\n", hr);
        }
    }

    /* Create DXGI factory */
    IDXGIFactory4* factory = NULL;
    hr = CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&factory);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: CreateDXGIFactory1 failed (0x%08lX)\n", hr);
        return -1;
    }

    /* Create D3D12 device. Set RSX_D3D12_WARP=1 to select the DXGI WARP
     * software adapter explicitly (used by headless/CI validation when no
     * hardware GPU is available or the host GPU is busy). Otherwise pick the
     * high-performance (discrete) adapter via IDXGIFactory6, or the low-power
     * adapter when CELLMARK_IGPU is set. */
    {
        const char* warp_env = getenv("RSX_D3D12_WARP");
        if (warp_env && strcmp(warp_env, "1") == 0) {
            IDXGIAdapter1* warp_adapter = NULL;
            hr = factory->lpVtbl->EnumWarpAdapter(
                factory, &IID_IDXGIAdapter1, (void**)&warp_adapter);
            if (FAILED(hr) || !warp_adapter) {
                printf("[D3D12] ERROR: EnumWarpAdapter failed (0x%08lX)\n", hr);
                factory->lpVtbl->Release(factory);
                return -1;
            }
            hr = D3D12CreateDevice((IUnknown*)warp_adapter,
                D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device,
                (void**)&s_d3d.device);
            warp_adapter->lpVtbl->Release(warp_adapter);
            if (FAILED(hr)) {
                printf("[D3D12] ERROR: D3D12CreateDevice on WARP failed (0x%08lX)\n", hr);
                factory->lpVtbl->Release(factory);
                return -1;
            }
            printf("[D3D12] adapter: WARP software adapter (RSX_D3D12_WARP=1)\n");
        }
    }
    if (!s_d3d.device) {
        IDXGIFactory6* factory6 = NULL;
        if (SUCCEEDED(factory->lpVtbl->QueryInterface(
                factory, &IID_IDXGIFactory6, (void**)&factory6))) {
            DXGI_GPU_PREFERENCE pref = getenv("CELLMARK_IGPU")
                ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
            IDXGIAdapter1* adapter = NULL;
            for (UINT ai = 0; factory6->lpVtbl->EnumAdapterByGpuPreference(
                     factory6, ai, pref, &IID_IDXGIAdapter1, (void**)&adapter)
                     != DXGI_ERROR_NOT_FOUND; ai++) {
                DXGI_ADAPTER_DESC1 ad;
                adapter->lpVtbl->GetDesc1(adapter, &ad);
                if (!(ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                    SUCCEEDED(D3D12CreateDevice((IUnknown*)adapter,
                        D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device,
                        (void**)&s_d3d.device))) {
                    printf("[D3D12] adapter: %ls (VRAM %llu MB)\n", ad.Description,
                           (unsigned long long)(ad.DedicatedVideoMemory >> 20));
                    adapter->lpVtbl->Release(adapter);
                    break;
                }
                adapter->lpVtbl->Release(adapter);
                adapter = NULL;
            }
            factory6->lpVtbl->Release(factory6);
        }
    }
    if (!s_d3d.device) {
        hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0,
                               &IID_ID3D12Device, (void**)&s_d3d.device);
        if (FAILED(hr)) {
            printf("[D3D12] ERROR: D3D12CreateDevice failed (0x%08lX)\n", hr);
            factory->lpVtbl->Release(factory);
            return -1;
        }
        printf("[D3D12] Device created on default adapter (feature level 11.0)\n");
    }

    /* Create command queue */
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = s_d3d.device->lpVtbl->CreateCommandQueue(
        s_d3d.device, &queue_desc, &IID_ID3D12CommandQueue, (void**)&s_d3d.cmd_queue);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: CreateCommandQueue failed\n");
        factory->lpVtbl->Release(factory);
        return -1;
    }

    if (!s_d3d.headless) {
        /* Create swap chain */
        DXGI_SWAP_CHAIN_DESC1 sc_desc = {0};
        sc_desc.Width = width;
        sc_desc.Height = height;
        sc_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sc_desc.SampleDesc.Count = 1;
        sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc_desc.BufferCount = FRAME_COUNT;
        sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        int tearing_supported = 0;
        s_d3d.swap_chain_flags = rsx_query_swap_chain_flags(factory, s_d3d.vsync, &tearing_supported);
        sc_desc.Flags = s_d3d.swap_chain_flags;
        printf("[D3D12] Present sync: vsync=%d tearing_supported=%d swap_chain_flags=0x%X\n",
               s_d3d.vsync, tearing_supported, (unsigned)s_d3d.swap_chain_flags);

        IDXGISwapChain1* swap_chain1 = NULL;
        hr = factory->lpVtbl->CreateSwapChainForHwnd(
            factory, (IUnknown*)s_d3d.cmd_queue,
            s_d3d.hwnd, &sc_desc, NULL, NULL, &swap_chain1);
        if (FAILED(hr)) {
            printf("[D3D12] ERROR: CreateSwapChainForHwnd failed (0x%08lX)\n", hr);
            factory->lpVtbl->Release(factory);
            return -1;
        }

        /* Disable Alt+Enter fullscreen toggle */
        factory->lpVtbl->MakeWindowAssociation(factory, s_d3d.hwnd, DXGI_MWA_NO_ALT_ENTER);
        factory->lpVtbl->Release(factory);

        /* Query SwapChain3 interface */
        hr = swap_chain1->lpVtbl->QueryInterface(
            swap_chain1, &IID_IDXGISwapChain3, (void**)&s_d3d.swap_chain);
        swap_chain1->lpVtbl->Release(swap_chain1);
        if (FAILED(hr)) {
            printf("[D3D12] ERROR: QueryInterface for SwapChain3 failed\n");
            return -1;
        }

        s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
    } else {
        factory->lpVtbl->Release(factory);
        s_d3d.swap_chain = NULL;
        s_d3d.frame_index = 0;
    }

    /* Create RTV descriptor heap */
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc = {0};
    rtv_heap_desc.NumDescriptors = FRAME_COUNT;
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
        s_d3d.device, &rtv_heap_desc, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.rtv_heap);
    if (FAILED(hr)) return -1;

    s_d3d.rtv_descriptor_size = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    /* Create RTVs for each frame */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv_handle);

    for (u32 i = 0; i < FRAME_COUNT; i++) {
        if (!s_d3d.headless) {
            hr = s_d3d.swap_chain->lpVtbl->GetBuffer(
                s_d3d.swap_chain, i, &IID_ID3D12Resource, (void**)&s_d3d.render_targets[i]);
            if (FAILED(hr)) return -1;
        } else {
            D3D12_HEAP_PROPERTIES rt_heap = {0};
            rt_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rt_desc = {0};
            rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rt_desc.Width = width;
            rt_desc.Height = height;
            rt_desc.DepthOrArraySize = 1;
            rt_desc.MipLevels = 1;
            rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rt_desc.SampleDesc.Count = 1;
            rt_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            hr = s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &rt_heap, D3D12_HEAP_FLAG_NONE, &rt_desc,
                D3D12_RESOURCE_STATE_PRESENT, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.render_targets[i]);
            if (FAILED(hr)) {
                printf("[D3D12] ERROR: CreateCommittedResource for headless RT %u failed (0x%08lX)\n",
                       i, hr);
                return -1;
            }
        }

        s_d3d.device->lpVtbl->CreateRenderTargetView(
            s_d3d.device, s_d3d.render_targets[i], NULL, rtv_handle);
        rtv_handle.ptr += s_d3d.rtv_descriptor_size;
    }

    if (s_d3d.headless) {
        printf("[D3D12] Headless mode: %ux%u offscreen render targets (%u buffers, no swap chain)\n",
               width, height, (unsigned)FRAME_COUNT);
    }

    /* ---------------------------------------------------------------
     * Depth/stencil buffer
     * 24-bit depth + 8-bit stencil (DXGI_FORMAT_D24_UNORM_S8_UINT).
     * Slot zero supports legacy draws. Guest draws use address-keyed DSVs.
     * ---------------------------------------------------------------*/
    {
        D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc = {0};
        dsv_heap_desc.NumDescriptors = 1 + RSX_D3D12_DEPTH_CAPACITY;
        dsv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
            s_d3d.device, &dsv_heap_desc, &IID_ID3D12DescriptorHeap,
            (void**)&s_d3d.dsv_heap);
        if (FAILED(hr)) {
            printf("[D3D12] DSV heap creation failed\n");
            return -1;
        }
        s_d3d.dsv_step = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
            s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

        D3D12_HEAP_PROPERTIES heap_props = {0};
        heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC depth_desc = {0};
        depth_desc.Dimension          = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        /* Sized to cover the LARGEST render target, not just the window:
         * D3D12 clips rasterization to the smallest bound attachment, and
         * this DSV is shared by every pass -- with a window-sized depth
         * buffer, draws into larger offscreen RTs (wave's 1920x1080 input
         * image) were silently cropped to the window rect. */
        depth_desc.Width              = 2048;
        depth_desc.Height             = 2048;
        depth_desc.DepthOrArraySize   = 1;
        depth_desc.MipLevels          = 1;
        depth_desc.Format             = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_desc.SampleDesc.Count   = 1;
        depth_desc.Layout             = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depth_desc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depth_clear = {0};
        depth_clear.Format                       = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_clear.DepthStencil.Depth           = 1.0f;
        depth_clear.DepthStencil.Stencil         = 0;

        hr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &heap_props, D3D12_HEAP_FLAG_NONE,
            &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear,
            &IID_ID3D12Resource, (void**)&s_d3d.depth_buffer);
        if (FAILED(hr)) {
            printf("[D3D12] Depth buffer creation failed (0x%08lX)\n", hr);
            return -1;
        }

        D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {0};
        dsv_desc.Format         = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsv_desc.ViewDimension  = D3D12_DSV_DIMENSION_TEXTURE2D;

        D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle;
        s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &dsv_handle);
        s_d3d.device->lpVtbl->CreateDepthStencilView(
            s_d3d.device, s_d3d.depth_buffer, &dsv_desc, dsv_handle);

        printf("[D3D12] Depth buffer created (%ux%u D24S8)\n", width, height);
    }

    /* Create command allocators and command list */
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        hr = s_d3d.device->lpVtbl->CreateCommandAllocator(
            s_d3d.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void**)&s_d3d.cmd_allocators[i]);
        if (FAILED(hr)) return -1;
    }

    hr = s_d3d.device->lpVtbl->CreateCommandList(
        s_d3d.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        s_d3d.cmd_allocators[0], NULL,
        &IID_ID3D12GraphicsCommandList, (void**)&s_d3d.cmd_list);
    if (FAILED(hr)) return -1;

    /* Close the command list (it starts in recording state) */
    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);

    /* Create fence */
    hr = s_d3d.device->lpVtbl->CreateFence(
        s_d3d.device, 0, D3D12_FENCE_FLAG_NONE,
        &IID_ID3D12Fence, (void**)&s_d3d.fence);
    if (FAILED(hr)) return -1;

    s_d3d.fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    memset(s_d3d.fence_values, 0, sizeof(s_d3d.fence_values));
    s_d3d.fence_values[s_d3d.frame_index] = 1;

    /* ---------------------------------------------------------------
     * Create root signature with 16 root constants (one mat4 MVP at b0).
     * Visible only to the vertex shader — pixel shader doesn't need it.
     * ---------------------------------------------------------------*/
    {
        /* param 0: mat4 MVP as 16 root constants at b0 (vertex shader).
         * param 1: one SRV (t0) descriptor table for the atlas texture (pixel).
         * static sampler s0: linear clamp. The plain (untextured) PSO simply
         * never references t0/s0, so it ignores them. */
        D3D12_DESCRIPTOR_RANGE srv_range = {0};
        srv_range.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors     = 1;
        srv_range.BaseShaderRegister = 0;   /* t0 */
        srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER root_params[2] = {0};
        root_params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root_params[0].Constants.ShaderRegister = 0;   /* b0 */
        root_params[0].Constants.RegisterSpace  = 0;
        root_params[0].Constants.Num32BitValues = 16;  /* mat4 */
        root_params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_VERTEX;
        root_params[1].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root_params[1].DescriptorTable.NumDescriptorRanges = 1;
        root_params[1].DescriptorTable.pDescriptorRanges   = &srv_range;
        root_params[1].ShaderVisibility         = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC samp = {0};
        samp.Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister   = 0;   /* s0 */
        samp.MaxLOD           = D3D12_FLOAT32_MAX;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rs_desc = {0};
        rs_desc.NumParameters     = 2;
        rs_desc.pParameters       = root_params;
        rs_desc.NumStaticSamplers = 1;
        rs_desc.pStaticSamplers   = &samp;
        rs_desc.Flags         = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

        ID3DBlob* signature_blob = NULL;
        ID3DBlob* error_blob = NULL;
        hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &signature_blob, &error_blob);
        if (FAILED(hr)) {
            printf("[D3D12] Root signature serialization failed: %s\n",
                   error_blob ? (const char*)error_blob->lpVtbl->GetBufferPointer(error_blob) : "?");
            if (error_blob) error_blob->lpVtbl->Release(error_blob);
            return -1;
        }

        hr = s_d3d.device->lpVtbl->CreateRootSignature(
            s_d3d.device, 0,
            signature_blob->lpVtbl->GetBufferPointer(signature_blob),
            signature_blob->lpVtbl->GetBufferSize(signature_blob),
            &IID_ID3D12RootSignature, (void**)&s_d3d.root_signature);
        signature_blob->lpVtbl->Release(signature_blob);
        if (FAILED(hr)) {
            printf("[D3D12] Root signature creation failed\n");
            return -1;
        }
    }

    /* ---------------------------------------------------------------
     * Compile shaders and create PSO
     * ---------------------------------------------------------------*/
    {
        /* Basic vertex-colored shader.
         * The MVP matrix arrives via root constants as 4 vec4 columns
         * (PS3/OpenGL column-major convention). We multiply explicitly so
         * we don't depend on HLSL's matrix packing — matches PS3 semantics
         * `gl_Position = MVP * vec4(pos, 1.0)`. */
        static const char vs_hlsl[] =
            "cbuffer cb0 : register(b0) {\n"
            "    float4 mvp_col0;\n"
            "    float4 mvp_col1;\n"
            "    float4 mvp_col2;\n"
            "    float4 mvp_col3;\n"
            "};\n"
            "struct VSInput  { float3 pos : POSITION; float4 col : COLOR; };\n"
            "struct VSOutput { float4 pos : SV_POSITION; float4 col : COLOR; };\n"
            "VSOutput main(VSInput i) {\n"
            "    VSOutput o;\n"
            "    float4 p = float4(i.pos, 1.0);\n"
            "    o.pos = mvp_col0 * p.x + mvp_col1 * p.y + mvp_col2 * p.z + mvp_col3 * p.w;\n"
            "    o.col = i.col;\n"
            "    return o;\n"
            "}\n";
        static const char ps_hlsl[] =
            "struct PSInput { float4 pos : SV_POSITION; float4 col : COLOR; };\n"
            "float4 main(PSInput i) : SV_TARGET { return i.col; }\n";

        ID3DBlob* vs_blob = NULL;
        ID3DBlob* ps_blob = NULL;
        ID3DBlob* err = NULL;

        hr = D3DCompile(vs_hlsl, sizeof(vs_hlsl) - 1, "vs_basic", NULL, NULL,
                        "main", "vs_5_0", 0, 0, &vs_blob, &err);
        if (FAILED(hr)) {
            printf("[D3D12] VS compile failed: %s\n",
                   err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "unknown");
            if (err) err->lpVtbl->Release(err);
        }

        hr = D3DCompile(ps_hlsl, sizeof(ps_hlsl) - 1, "ps_basic", NULL, NULL,
                        "main", "ps_5_0", 0, 0, &ps_blob, &err);
        if (FAILED(hr)) {
            printf("[D3D12] PS compile failed: %s\n",
                   err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "unknown");
            if (err) err->lpVtbl->Release(err);
        }

        if (vs_blob && ps_blob) {
            D3D12_INPUT_ELEMENT_DESC input_layout[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };

            D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {0};
            pso_desc.pRootSignature = s_d3d.root_signature;
            pso_desc.VS.pShaderBytecode = vs_blob->lpVtbl->GetBufferPointer(vs_blob);
            pso_desc.VS.BytecodeLength = vs_blob->lpVtbl->GetBufferSize(vs_blob);
            pso_desc.PS.pShaderBytecode = ps_blob->lpVtbl->GetBufferPointer(ps_blob);
            pso_desc.PS.BytecodeLength = ps_blob->lpVtbl->GetBufferSize(ps_blob);
            pso_desc.InputLayout.pInputElementDescs = input_layout;
            pso_desc.InputLayout.NumElements = 3;
            pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
                D3D12_COLOR_WRITE_ENABLE_ALL;
            pso_desc.SampleMask = UINT_MAX;
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pso_desc.NumRenderTargets = 1;
            pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            pso_desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
            /* Depth test enabled, write enabled, LESS func.
             * Games with depth_test_enable=0 in RSX state can still render —
             * LESS just means new-z must be less than existing — but future
             * work should mirror RSX depth state into a PSO cache. */
            pso_desc.DepthStencilState.DepthEnable    = TRUE;
            pso_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pso_desc.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            pso_desc.DepthStencilState.StencilEnable  = FALSE;
            pso_desc.SampleDesc.Count = 1;

            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state);
            if (SUCCEEDED(hr)) {
                s_d3d.pipeline_ready = 1;
                printf("[D3D12] Pipeline state created (triangle class)\n");
            } else {
                printf("[D3D12] PSO TRIANGLE creation failed (0x%08lX)\n", hr);
            }

            /* Line-class PSO — same shader, LINE topology type. */
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_lines);
            if (SUCCEEDED(hr)) printf("[D3D12] Pipeline state created (line class)\n");
            else printf("[D3D12] PSO LINE creation failed (0x%08lX)\n", hr);

            /* Point-class PSO. */
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_points);
            if (SUCCEEDED(hr)) printf("[D3D12] Pipeline state created (point class)\n");
            else printf("[D3D12] PSO POINT creation failed (0x%08lX)\n", hr);

            vs_blob->lpVtbl->Release(vs_blob);
            ps_blob->lpVtbl->Release(ps_blob);
        }

        /* -----------------------------------------------------------------
         * Textured triangle PSO (dbgfont / 2D atlas quads). Same MVP VS but
         * carrying UV; the PS samples the single-channel atlas as coverage
         * and modulates the vertex color, with straight alpha blending so
         * glyph edges composite over the framebuffer. Depth off (2D overlay).
         * ----------------------------------------------------------------*/
        {
            static const char vs_tex[] =
                "cbuffer cb0 : register(b0){float4 c0;float4 c1;float4 c2;float4 c3;};\n"
                "struct VSIn { float3 pos:POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "struct VSOut{ float4 pos:SV_POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "VSOut main(VSIn i){ VSOut o; float4 p=float4(i.pos,1.0);\n"
                "  o.pos=c0*p.x+c1*p.y+c2*p.z+c3*p.w; o.col=i.col; o.uv=i.uv; return o; }\n";
            static const char ps_tex[] =
                "Texture2D tex : register(t0);\n"
                "SamplerState smp : register(s0);\n"
                "struct PSIn{ float4 pos:SV_POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "float4 main(PSIn i):SV_TARGET{\n"
                /* dbgfont texcoords are compressed ~10x (U) / ~8x (V) vs. the
                 * atlas; scale to recover glyph cells. Exact per-glyph offset
                 * still being calibrated. */
                "  float2 uv2 = float2(i.uv.x*10.0, i.uv.y*8.0 + 0.59);\n"
                "  float cov = tex.Sample(smp, uv2).r;\n"
                "  return float4(i.col.rgb, i.col.a * cov); }\n";

            ID3DBlob *vtb = NULL, *ptb = NULL, *e2 = NULL;
            hr = D3DCompile(vs_tex, sizeof(vs_tex) - 1, "vs_tex", NULL, NULL, "main", "vs_5_0", 0, 0, &vtb, &e2);
            if (FAILED(hr)) printf("[D3D12] VS(tex) compile failed: %s\n", e2 ? (const char*)e2->lpVtbl->GetBufferPointer(e2) : "?");
            hr = D3DCompile(ps_tex, sizeof(ps_tex) - 1, "ps_tex", NULL, NULL, "main", "ps_5_0", 0, 0, &ptb, &e2);
            if (FAILED(hr)) printf("[D3D12] PS(tex) compile failed: %s\n", e2 ? (const char*)e2->lpVtbl->GetBufferPointer(e2) : "?");

            if (vtb && ptb) {
                D3D12_INPUT_ELEMENT_DESC il[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                    {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                };
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
                pd.pRootSignature = s_d3d.root_signature;
                pd.VS.pShaderBytecode = vtb->lpVtbl->GetBufferPointer(vtb);
                pd.VS.BytecodeLength  = vtb->lpVtbl->GetBufferSize(vtb);
                pd.PS.pShaderBytecode = ptb->lpVtbl->GetBufferPointer(ptb);
                pd.PS.BytecodeLength  = ptb->lpVtbl->GetBufferSize(ptb);
                pd.InputLayout.pInputElementDescs = il;
                pd.InputLayout.NumElements = 3;
                pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pd.BlendState.RenderTarget[0].BlendEnable    = TRUE;
                pd.BlendState.RenderTarget[0].SrcBlend       = D3D12_BLEND_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].DestBlend      = D3D12_BLEND_INV_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].BlendOp        = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].SrcBlendAlpha  = D3D12_BLEND_ONE;
                pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].BlendOpAlpha   = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                pd.SampleMask = UINT_MAX;
                pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                pd.NumRenderTargets = 1;
                pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
                pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
                pd.DepthStencilState.DepthEnable = FALSE;
                pd.DepthStencilState.StencilEnable = FALSE;
                pd.SampleDesc.Count = 1;
                hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                    s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_tex);
                if (SUCCEEDED(hr)) printf("[D3D12] Pipeline state created (textured class)\n");
                else printf("[D3D12] PSO TEX creation failed (0x%08lX)\n", hr);
            }
            if (vtb) vtb->lpVtbl->Release(vtb);
            if (ptb) ptb->lpVtbl->Release(ptb);
        }

        /* Shader-visible SRVs: slot 0 holds the legacy atlas. Each VP draw
         * has a 16-unit table at DRAW_SRV_BASE. RTs use these same tables. */
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
            hd.Type  = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = SRV_HEAP_SIZE + DEPTH_ALIAS_DESCRIPTORS;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.srv_heap);
            if (FAILED(hr)) printf("[D3D12] SRV heap creation failed (0x%08lX)\n", hr);
            else {
                s_d3d.srv_inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
                    s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                D3D12_SHADER_RESOURCE_VIEW_DESC nv = {0};
                nv.Format = DXGI_FORMAT_R8_UNORM;
                nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                nv.Texture2D.MipLevels = 1;
                D3D12_CPU_DESCRIPTOR_HANDLE hh;
                s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &hh);
                for (int _i = 0; _i < SRV_HEAP_SIZE; _i++) {
                    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, NULL, &nv, hh);
                    hh.ptr += s_d3d.srv_inc;
                }
            }
        }

        /* RTV heap for offscreen render targets (CPU-visible only). */
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
            hd.Type  = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = INITIAL_OFF_RTS;
            hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.rt_rtv_heap);
            if (FAILED(hr)) printf("[D3D12] offscreen RTV heap creation failed (0x%08lX)\n", hr);
            else {
                s_d3d.off_rt = (OffRT*)calloc(INITIAL_OFF_RTS, sizeof(OffRT));
                if (s_d3d.off_rt) s_d3d.off_rt_cap = INITIAL_OFF_RTS;
                off_rt_changed();
            }
        }
    }

    /* ---------------------------------------------------------------
     * Create dynamic vertex buffer (upload heap, 4MB)
     * ---------------------------------------------------------------*/
    {
        D3D12_HEAP_PROPERTIES heap_props = {0};
        heap_props.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC buf_desc = {0};
        buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf_desc.Width = MAX_VERTICES * VERTEX_STRIDE;
        buf_desc.Height = 1;
        buf_desc.DepthOrArraySize = 1;
        buf_desc.MipLevels = 1;
        buf_desc.SampleDesc.Count = 1;
        buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        hr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &heap_props, D3D12_HEAP_FLAG_NONE,
            &buf_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.vertex_buffer);
        if (SUCCEEDED(hr)) {
            D3D12_RANGE read_range = {0, 0};
            s_d3d.vertex_buffer->lpVtbl->Map(
                s_d3d.vertex_buffer, 0, &read_range, &s_d3d.vb_mapped);
            s_d3d.vb_view.BufferLocation =
                s_d3d.vertex_buffer->lpVtbl->GetGPUVirtualAddress(s_d3d.vertex_buffer);
            s_d3d.vb_view.StrideInBytes = VERTEX_STRIDE;
            s_d3d.vb_view.SizeInBytes = MAX_VERTICES * VERTEX_STRIDE;
            printf("[D3D12] Vertex buffer created (%u KB)\n",
                   (MAX_VERTICES * VERTEX_STRIDE) / 1024);
        }
    }

    /* ---------------------------------------------------------------
     * Real vertex-program path resources: root signature (CBV b0 for the
     * vp_c[] bank + SRV t0 + static sampler s0), a raw-float4 vertex buffer,
     * and the constant-bank buffer. The PSO itself is built lazily once the
     * game uploads its VP microcode (render_frame).
     * ---------------------------------------------------------------*/
    {
        /* 16-descriptor SRV table (t0-t15) + 16 static samplers (s0-s15):
         * the FP decompiler declares rsx_tex[16]/rsx_samp[16], and FXC splits
         * statically-indexed array accesses into per-register bindings. A
         * 4-wide table left t4..t15/s4..s15 outside the root signature, so
         * CreateGraphicsPipelineState returned E_INVALIDARG for every shader
         * that samples units past t3 (IQ id690: "sampler register 13/4 not
         * fully bound"; fp 0x745A41/0x1FBFF41 retried ~30 ms every frame).
         * The hardcoded atlas/colour PSs use only t0/s0 and are unaffected. */
        D3D12_DESCRIPTOR_RANGE srv_range = {0};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = 16;
        srv_range.BaseShaderRegister = 0;
        srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER rp[4] = {0};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b0 = vp_c bank */
        rp[0].Descriptor.ShaderRegister = 0;
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable.NumDescriptorRanges = 1;
        rp[1].DescriptorTable.pDescriptorRanges = &srv_range;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b1 = FP PSConstants */
        rp[2].Descriptor.ShaderRegister = 1;
        rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        /* s0-s15 come from a per-draw guest sampler table (root parameter 3,
         * see rsx_d3d12_sampler_tables.inc). Fallback atlas/colour pipelines
         * bind the legacy table: s0 point/clamp for the dbgfont glyph atlas,
         * others linear/wrap. */
        D3D12_DESCRIPTOR_RANGE sampler_range = {0};
        sampler_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        sampler_range.NumDescriptors = 16;
        sampler_range.BaseShaderRegister = 0;
        sampler_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[3].DescriptorTable.NumDescriptorRanges = 1;
        rp[3].DescriptorTable.pDescriptorRanges = &sampler_range;
        rp[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rd = {0};
        rd.NumParameters = 4; rd.pParameters = rp;
        rd.NumStaticSamplers = 0; rd.pStaticSamplers = NULL;
        rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
        hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (SUCCEEDED(hr)) {
            s_d3d.device->lpVtbl->CreateRootSignature(s_d3d.device, 0,
                sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                &IID_ID3D12RootSignature, (void**)&s_d3d.vp_root_sig);
            sig->lpVtbl->Release(sig);
        } else if (err) { printf("[D3D12] VP root sig: %s\n", (const char*)err->lpVtbl->GetBufferPointer(err)); err->lpVtbl->Release(err); }

        /* raw float4 vertex buffer + constant bank (both UPLOAD, persistently mapped) */
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RANGE nr = {0,0};

        s_d3d.vp_capacity = MAX_VERTICES;
        bd.Width = (u64)s_d3d.vp_capacity * VP_VERT_STRIDE * vp_segments();  /* generic VP vertex: 16 float4 slots,
                                          * DOUBLE-buffered by frame parity so a
                                          * new frame's upload never overwrites
                                          * vertices the in-flight GPU frame is
                                          * still reading (was: torn/missing
                                          * triangles mixing stale+new verts) */
        /* Failure here leaves vp_vb_mapped NULL and every VP draw silently
         * declines to upload -- the scene just does not render, with no error
         * anywhere. Report the size too: this buffer is
         * MAX_VERTICES * 256 * 2 bytes and grows fast. */
        fprintf(stderr, "[VPVB] per-frame vertex buffer: %llu MB (%u verts, x%u parity)%c",
                (unsigned long long)(bd.Width >> 20), (unsigned)MAX_VERTICES, vp_segments(), 10);
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_vb)))
            s_d3d.vp_vb->lpVtbl->Map(s_d3d.vp_vb, 0, &nr, &s_d3d.vp_vb_mapped);
        else
            fprintf(stderr, "[VPVB] ALLOCATION FAILED -- no VP geometry will render%c", 10);

        bd.Width = (u64)VP_CB_STRIDE * MAX_DRAWS * vp_segments();   /* per-draw constant slots */
        /* A failure here is silent and catastrophic: vp_record_cb returns early,
         * every draw loses its constants, and the whole scene transforms by
         * zeros -- indistinguishable from a broken vertex program. Say so. */
        fprintf(stderr, "[VPCB] per-draw constant buffer: %llu MB (%u draws)%c",
                (unsigned long long)(bd.Width >> 20), (unsigned)MAX_DRAWS, 10);
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_cb)))
            s_d3d.vp_cb->lpVtbl->Map(s_d3d.vp_cb, 0, &nr, &s_d3d.vp_cb_mapped);

        bd.Width = (u64)VP_FPCB_STRIDE * MAX_DRAWS * vp_segments();  /* per-draw FP slots (b1) */
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_fpcb)))
            s_d3d.vp_fpcb->lpVtbl->Map(s_d3d.vp_fpcb, 0, &nr, &s_d3d.vp_fpcb_mapped);

        printf("[D3D12] VP path resources: rootsig=%p vb=%p cb=%p\n",
               (void*)s_d3d.vp_root_sig, (void*)s_d3d.vp_vb, (void*)s_d3d.vp_cb);
    }

    printf("[D3D12] Initialization complete (%ux%u, %u buffers, pipeline=%s)\n",
           width, height, FRAME_COUNT,
           s_d3d.pipeline_ready ? "ready" : "NOT ready");
    return 0;
}

/* ---------------------------------------------------------------------------
 * Frame sync helpers
 * -----------------------------------------------------------------------*/

/* RSX_GPU_SCALE: the modeled rest of a real GPU wait (defined below). */
static void gpu_scale_drained(unsigned frame);
static int wait_for_gpu(void)
{
    const u32 fi = s_d3d.frame_index;
    const u64 target = ++s_d3d.fence_values[fi];
    HRESULT hr = s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue,s_d3d.fence,target);
    if (FAILED(hr)) { fprintf(stderr,"[D3D12] Fence Signal failed: 0x%08lX\n",(unsigned long)hr);return 0; }
    u64 completed = s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence);
    if (completed != ~(u64)0 && completed >= target) { gpu_scale_drained(fi); return 1; }
    hr = s_d3d.fence->lpVtbl->SetEventOnCompletion(s_d3d.fence,target,s_d3d.fence_event);
    if (FAILED(hr)) { fprintf(stderr,"[D3D12] Fence event registration failed: 0x%08lX\n",(unsigned long)hr);return 0; }
    const ULONGLONG start = GetTickCount64();
    for (;;) {
        completed = s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence);
        HRESULT removed = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
        if (completed == ~(u64)0 || FAILED(removed)) {
            fprintf(stderr,"[D3D12] Fence retirement device failure: 0x%08lX\n",(unsigned long)removed);return 0;
        }
        if (completed >= target) { gpu_scale_drained(fi); return 1; }
        const ULONGLONG elapsed = GetTickCount64()-start;
        if (elapsed >= 6000) return 0;
        const DWORD remaining = (DWORD)(6000-elapsed);
        DWORD status = WaitForSingleObject(s_d3d.fence_event,remaining < 2000 ? remaining : 2000);
        if (status == WAIT_FAILED) { fprintf(stderr,"[D3D12] Fence wait failed: %lu\n",GetLastError());return 0; }
        if (status == WAIT_TIMEOUT) {
            fprintf(stderr,"[D3D12] Fence wait pending: target=%llu completed=%llu elapsed=%llums\n",
                    (unsigned long long)target,(unsigned long long)completed,GetTickCount64()-start);
        }
        /* An old registration can wake this event. Only the real fence value
         * admits retirement; a notification never resets the bounded deadline. */
    }
}

/* Resizing occurs while FIFO recording is serialized, before render_frame
 * builds commands for the queued draws. Old GPU readers must finish first. */
static int vp_upload_allocate(void* context, uint64_t bytes, rsx_upload_buffer* b)
{
    (void)context;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* resource = NULL;
    HRESULT hr = s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
        D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
        &IID_ID3D12Resource, (void**)&resource);
    if (FAILED(hr)) {
        fprintf(stderr, "[VPVB] grow allocation %llu bytes failed 0x%08lX\n",
                (unsigned long long)bytes, (unsigned long)hr); return 0;
    }
    D3D12_RANGE nr = {0,0}; void* mapped = NULL;
    hr = resource->lpVtbl->Map(resource, 0, &nr, &mapped);
    if (FAILED(hr) || !mapped) {
        fprintf(stderr, "[VPVB] grow map failed 0x%08lX\n", (unsigned long)hr);
        resource->lpVtbl->Release(resource); return 0;
    }
    b->resource = resource; b->memory = mapped; return 1;
}
static void wait_for_gpu_required(void)
{
    if (!wait_for_gpu()) {
        fprintf(stderr, "[D3D12] Required GPU retirement failed; no resource reuse or readback\n");
        abort();
    }
}

static int vp_upload_retire(void* context)
{
    (void)context;
    u32 fi = s_d3d.frame_index;
    if (!wait_for_gpu()) return 0;
    HRESULT removed = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
    u64 completed = s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence);
    return removed == S_OK && completed != UINT64_MAX &&
        completed >= s_d3d.fence_values[fi];
}
#include "rsx_slot_pool.h"
#include "rsx_gpu_scale.h"
/* RSX_GPU_SCALE=<float>: the completion times of a GPU that needs <float>
 * times the host GPU time. The GPU itself is not slowed. Every command list
 * gets a start/end timestamp pair in a private heap and readback ring
 * (s_phase_readback stalls this thread at its Map). After each real fence
 * wait the thread sleeps on a high-resolution timer until the modeled
 * completion of the work that wait covers, so the game sees the waits of a
 * slower GPU. The arithmetic is in rsx_gpu_scale.h; the calls are here. */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static rsx_gpu_scale s_gscale;
static ID3D12QueryHeap* s_gscale_heap;
static ID3D12Resource* s_gscale_readback;
static ID3D12Fence* s_gscale_fence;
static HANDLE s_gscale_event, s_gscale_timer;
static u64 s_gscale_fence_value, s_gscale_gpu_hz, s_gscale_hz;
static double s_gscale_scale, s_gscale_report_at;
static int s_gscale_state = -1;   /* -1 unread, 0 off, 1 on */
static int gpu_scale_create(void)
{
    D3D12_QUERY_HEAP_DESC q = {0};
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {0};
    LARGE_INTEGER f;
    u64 hz = 0;
    q.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; q.Count = RSX_GPU_SCALE_SLOTS * 2;
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = RSX_GPU_SCALE_SLOTS * 16;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(s_d3d.device->lpVtbl->CreateQueryHeap(s_d3d.device, &q,
            &IID_ID3D12QueryHeap, (void**)&s_gscale_heap)) ||
        FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device,
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
            NULL, &IID_ID3D12Resource, (void**)&s_gscale_readback)) ||
        FAILED(s_d3d.device->lpVtbl->CreateFence(s_d3d.device, 0,
            D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&s_gscale_fence)) ||
        FAILED(s_d3d.cmd_queue->lpVtbl->GetTimestampFrequency(
            s_d3d.cmd_queue, &hz)) || !hz ||
        !QueryPerformanceFrequency(&f) || f.QuadPart <= 0)
        return 0;
    s_gscale_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    s_gscale_timer = CreateWaitableTimerExW(NULL, NULL,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!s_gscale_event || !s_gscale_timer) return 0;
    s_gscale_gpu_hz = hz; s_gscale_hz = (u64)f.QuadPart;
    rsx_gpu_scale_init(&s_gscale, s_gscale_scale, s_gscale_hz, FRAME_COUNT);
    return 1;
}
static void gpu_scale_fail(const char* what)
{
    fprintf(stderr, "[GPUSCALE] %s; the model is off\n", what);
    s_gscale_state = 0;
}
/* Read once: unset, empty, 1 or 1.0 is off and costs this one test per hook. */
static int gpu_scale_on(void)
{
    if (s_gscale_state < 0) {
        int parsed = rsx_gpu_scale_parse(rsx_env_once("RSX_GPU_SCALE"), &s_gscale_scale);
        s_gscale_state = 0;
        if (parsed < 0)
            fprintf(stderr, "[GPUSCALE] RSX_GPU_SCALE must be a decimal float greater than 1.0; the model is off\n");
        else if (parsed > 0 && gpu_scale_create()) s_gscale_state = 1;
        else if (parsed > 0)
            fprintf(stderr, "[GPUSCALE] GPU timestamps, fence or high-resolution timer unavailable; the model is off\n");
    }
    return s_gscale_state == 1;
}
static u64 gpu_scale_now(void)
{
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return (u64)c.QuadPart;
}
/* Reads the finished pairs without blocking. `block` also waits for the
 * oldest one, which only a full ring needs. */
static void gpu_scale_collect(int block)
{
    for (;;) {
        unsigned slot = rsx_gpu_scale_oldest(&s_gscale);
        if (slot == RSX_GPU_SCALE_NONE) return;
        u64 target = s_gscale.batch[slot].target;
        if (s_gscale_fence->lpVtbl->GetCompletedValue(s_gscale_fence) < target) {
            if (!block) return;
            if (FAILED(s_gscale_fence->lpVtbl->SetEventOnCompletion(s_gscale_fence, target, s_gscale_event)) ||
                WaitForSingleObject(s_gscale_event, 6000) != WAIT_OBJECT_0) {
                gpu_scale_fail("the oldest measured batch did not complete"); return;
            }
            continue;
        }
        u64* ticks = NULL;
        D3D12_RANGE r = {(SIZE_T)slot * 16, (SIZE_T)slot * 16 + 16};
        if (FAILED(s_gscale_readback->lpVtbl->Map(s_gscale_readback, 0, &r, (void**)&ticks)) || !ticks) {
            gpu_scale_fail("timestamp readback map"); return;
        }
        double ms = (double)(ticks[1] - ticks[0]) * 1000.0 / (double)s_gscale_gpu_hz;
        D3D12_RANGE no_write = {0, 0};
        s_gscale_readback->lpVtbl->Unmap(s_gscale_readback, 0, &no_write);
        /* Above a minute the pair is a lost readback (a removed device), not a GPU time. */
        if (!(ms >= 0.0) || ms > 60000.0) { gpu_scale_fail("implausible GPU timestamp pair"); return; }
        rsx_gpu_scale_collect(&s_gscale, slot, ms);
    }
}
/* One stderr line per second of batches, from the first hook of a batch after
 * its collect: the sums include the pairs just read. */
static void gpu_scale_report(void)
{
    if (!gpu_scale_on()) return;
    double now = perf_now();
    if (s_gscale_report_at == 0.0) s_gscale_report_at = now;
    if (now - s_gscale_report_at < 1.0) return;
    fprintf(stderr, "[GPUSCALE] scale=%g batches=%llu measured_ms=%.3f waited_ms=%.3f estimate_ms=%.3f\n",
        s_gscale.scale, (unsigned long long)s_gscale.batches, s_gscale.measured_ms,
        s_gscale.waited_ms, rsx_gpu_scale_estimate(&s_gscale));
    s_gscale_report_at = now;
    rsx_gpu_scale_report_reset(&s_gscale);
}
/* First command of the list: the start timestamp. Returns the ring slot. */
static unsigned gpu_scale_begin(ID3D12GraphicsCommandList* list)
{
    if (!gpu_scale_on()) return RSX_GPU_SCALE_NONE;
    gpu_scale_collect(0);
    gpu_scale_report();   /* the per-second line, at the first hook of a batch */
    unsigned slot = rsx_gpu_scale_take(&s_gscale);
    if (slot == RSX_GPU_SCALE_NONE) { gpu_scale_collect(1); slot = rsx_gpu_scale_take(&s_gscale); }
    if (slot == RSX_GPU_SCALE_NONE) { gpu_scale_fail("ring full without a submitted batch"); return RSX_GPU_SCALE_NONE; }
    list->lpVtbl->EndQuery(list, s_gscale_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
    return slot;
}
/* Last commands of the list: the end timestamp and its resolve. */
static void gpu_scale_end(ID3D12GraphicsCommandList* list, unsigned slot)
{
    if (slot == RSX_GPU_SCALE_NONE) return;
    list->lpVtbl->EndQuery(list, s_gscale_heap, D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
    list->lpVtbl->ResolveQueryData(list, s_gscale_heap, D3D12_QUERY_TYPE_TIMESTAMP,
        slot * 2, 2, s_gscale_readback, slot * 16);
}
/* After ExecuteCommandLists: the fence target that makes the pair readable,
 * the submit tick and the estimated ready time. */
static void gpu_scale_submitted(unsigned slot, unsigned frame)
{
    if (slot == RSX_GPU_SCALE_NONE) return;
    u64 target = ++s_gscale_fence_value;
    if (FAILED(s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue, s_gscale_fence, target))) {
        gpu_scale_fail("fence signal"); return;
    }
    rsx_gpu_scale_submit(&s_gscale, slot, target, gpu_scale_now(), frame);
}
/* Sleeps until the `due` tick. The timer is armed again from a fresh clock
 * reading after each wake: only the clock ends the wait. */
static void gpu_scale_sleep(u64 due)
{
    u64 start = gpu_scale_now();
    for (;;) {
        u64 now = gpu_scale_now();
        if (now >= due) break;
        LARGE_INTEGER t;
        t.QuadPart = -(LONGLONG)((double)(due - now) / (double)s_gscale_hz * 10000000.0 + 0.5);
        if (!t.QuadPart) t.QuadPart = -1;
        if (!SetWaitableTimer(s_gscale_timer, &t, 0, NULL, NULL, FALSE) ||
            WaitForSingleObject(s_gscale_timer, INFINITE) != WAIT_OBJECT_0) {
            gpu_scale_fail("high-resolution timer"); return;
        }
    }
    rsx_gpu_scale_waited(&s_gscale, (double)(gpu_scale_now() - start) / (double)s_gscale_hz * 1000.0);
}
/* After the real wait for buffer `frame`: the rest of its modeled time. */
static void gpu_scale_drained(unsigned frame)
{
    if (!gpu_scale_on()) return;
    gpu_scale_collect(0);
    u64 now = gpu_scale_now();
    gpu_scale_sleep(now + rsx_gpu_scale_due(&s_gscale, frame, now));
}
/* After a real wait that drained the queue (a CPU surface copy): every batch. */
static void gpu_scale_drained_all(void)
{
    if (!gpu_scale_on()) return;
    gpu_scale_collect(0);
    u64 now = gpu_scale_now();
    gpu_scale_sleep(now + rsx_gpu_scale_due_all(&s_gscale, now));
}
/* Before Present: a chain of N buffers holds the N-th present until the batch
 * presented N-1 presents ago left its buffer. */
static void gpu_scale_present_wait(void)
{
    if (!gpu_scale_on()) return;
    gpu_scale_collect(0);
    u64 now = gpu_scale_now();
    gpu_scale_sleep(now + rsx_gpu_scale_present_due(&s_gscale, now));
}
static void gpu_scale_presented(unsigned frame)
{
    if (gpu_scale_on()) rsx_gpu_scale_presented(&s_gscale, frame);
}
static void gpu_scale_shutdown(void)
{
    if (s_gscale_heap) { s_gscale_heap->lpVtbl->Release(s_gscale_heap); s_gscale_heap = NULL; }
    if (s_gscale_readback) { s_gscale_readback->lpVtbl->Release(s_gscale_readback); s_gscale_readback = NULL; }
    if (s_gscale_fence) { s_gscale_fence->lpVtbl->Release(s_gscale_fence); s_gscale_fence = NULL; }
    if (s_gscale_event) CloseHandle(s_gscale_event);
    if (s_gscale_timer) CloseHandle(s_gscale_timer);
    s_gscale_event = s_gscale_timer = NULL;
    s_gscale_state = -1; s_gscale_report_at = 0.0;
}
/* Command lists borrow PSOs: cache eviction must not destroy a recorded draw's
 * pipeline before execution. One normal PSO per record of the ceiling plus
 * the optional debug triangle's fallback PSO bounds the submission's
 * distinct references. */
#define RSX_GPU_REFERENCES_MAX (RSX_DRAWS_LIMIT + 1)
#include "rsx_gpu_references.h"
static rsx_gpu_references s_gpu_pso_refs;
static rsx_gpu_references s_ring_pso_refs[RSX_BATCH_RING_MAX];   /* RSX_BATCHES_IN_FLIGHT: one list per batch */
static rsx_gpu_references* gpu_pso_refs(void)
{
    return batch_ring_on() ? &s_ring_pso_refs[(batch_ring_last() + 1u) % RSX_BATCH_RING_MAX] : &s_gpu_pso_refs;
}
static void gpu_pso_add(void* context, void* object)
{
    (void)context;
    ID3D12PipelineState* pso = object;
    pso->lpVtbl->AddRef(pso);
}
static void gpu_pso_release(void* context, void* object)
{
    (void)context;
    ID3D12PipelineState* pso = object;
    pso->lpVtbl->Release(pso);
}
static const rsx_gpu_reference_ops s_gpu_pso_ops = {
    NULL, gpu_pso_add, gpu_pso_release, vp_upload_retire
};
static void gpu_pso_draw(ID3D12PipelineState* pso, u32 count, u32 first)
{
    if (!rsx_gpu_reference_hold(gpu_pso_refs(), pso, &s_gpu_pso_ops)) {
        fprintf(stderr, "[D3D12] Recorded PSO reference capacity exceeded or invalid pipeline\n");
        abort();
    }
    s_d3d.cmd_list->lpVtbl->DrawInstanced(s_d3d.cmd_list, count, 1, first, 0);
}
/* RSX_SEG_INDIRECT: the command signature of the indirect draws of the
 * vertex ranges of a record: one draw of 16 bytes per argument. */
static ID3D12CommandSignature* s_draw_signature;
/* One ExecuteIndirect for count draws of the signature. The pipeline stays
 * alive as for a draw through gpu_pso_draw. */
static void gpu_pso_draw_indirect(ID3D12PipelineState* pso, u32 count, ID3D12Resource* args, u64 offset)
{
    if (!rsx_gpu_reference_hold(gpu_pso_refs(), pso, &s_gpu_pso_ops)) {
        fprintf(stderr, "[D3D12] Recorded PSO reference capacity exceeded or invalid pipeline\n");
        abort();
    }
    s_d3d.cmd_list->lpVtbl->ExecuteIndirect(s_d3d.cmd_list, s_draw_signature, count, args, offset, NULL, 0);
}
/* RSX_VP_IDXBUF=1: indexed strips and fans store each vertex once and an
 * index buffer, in place of the expanded triangle list. Off by default. */
static int vp_idxbuf_on(void)
{
    const char* value = rsx_env_once("RSX_VP_IDXBUF");
    return value && value[0] == '1' && !value[1];
}
/* Indexed strip draws of the submitted batch, for the [VPIDX] line of
 * render_frame. wide counts the draws with 32-bit indices; lines and
 * wide_lines count the lines already printed. */
static u32 s_vp_idx_draws, s_vp_idx_wide, s_vp_idx_lines, s_vp_idx_wide_lines;
static u64 s_vp_idx_vertices, s_vp_idx_indices;

/* RSX_VP_RAW=1: stage D0 of GPU-side vertex fetch. An indexed strip or fan
 * that passes the admission rule also writes the raw bytes of its vertex
 * arrays, page by page through the mapping of the moment, and a triangle
 * index list. The upload of today still follows: the GPU does not read the
 * raw output yet. Off by default. */
static int vp_raw_on(void)
{
    const char* value = rsx_env_once("RSX_VP_RAW");
    return value && value[0] == '1' && !value[1];
}
/* Raw strip draws of the submitted batch, for the [VPRAWFETCH] line of
 * render_frame. refused counts the draws that failed the admission rule. */
static u32 s_vp_raw_draws, s_vp_raw_refused, s_vp_raw_wide, s_vp_raw_lines;
static u64 s_vp_raw_bytes, s_vp_raw_list_bytes;

/* RSX_VP_IDXBUF: the indexed twin of gpu_pso_draw, for a record with an
 * index range. The indices are numbers of the vertices of the record, so the
 * base vertex is the first vertex of the record. half is the GPU address of
 * the parity half that holds the upload of the record. bound is the index
 * buffer view of the command list (all zero: none bound); a view that is
 * already bound is not bound again. */
static void gpu_pso_draw_indexed(ID3D12PipelineState* pso, const D3D12DrawRecord* dr,
                                 D3D12_GPU_VIRTUAL_ADDRESS half, D3D12_INDEX_BUFFER_VIEW* bound)
{
    if (!rsx_gpu_reference_hold(gpu_pso_refs(), pso, &s_gpu_pso_ops)) {
        fprintf(stderr, "[D3D12] Recorded PSO reference capacity exceeded or invalid pipeline\n");
        abort();
    }
    D3D12_INDEX_BUFFER_VIEW view;
    view.BufferLocation = half + dr->index_offset;
    view.SizeInBytes = dr->index_count * dr->index_bytes;
    view.Format = dr->index_bytes == 4u ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    if (bound->BufferLocation != view.BufferLocation || bound->SizeInBytes != view.SizeInBytes ||
        bound->Format != view.Format) {
        s_d3d.cmd_list->lpVtbl->IASetIndexBuffer(s_d3d.cmd_list, &view);
        *bound = view;
    }
    s_d3d.cmd_list->lpVtbl->DrawIndexedInstanced(s_d3d.cmd_list, dr->index_count, 1, 0,
                                                 dr->vb_byte_offset / dr->vb_stride, 0);
}
static void gpu_pso_retire(void)
{
    if (!rsx_gpu_reference_retire(&s_gpu_pso_refs, &s_gpu_pso_ops)) {
        fprintf(stderr, "[D3D12] PSO GPU retirement failed\n");
        abort();
    }
    vc_gpu_retired();
}

/* ---- RSX_BATCHES_IN_FLIGHT ----------------------------------------------- */
static rsx_batch_ring s_ring;
static ID3D12CommandAllocator* s_ring_allocators[RSX_BATCH_RING_MAX];
static u64 s_ring_released;   /* pipeline references are dropped up to this batch */
static u64 s_ring_waits, s_ring_settles;
static int drain_overlap(void);
static uint32_t batch_ring_depth(void)
{
    if (s_ring.depth) return s_ring.depth;
    const char* value = rsx_env_once("RSX_BATCHES_IN_FLIGHT");
    uint32_t depth = value ? rsx_batch_ring_parse(value) : 1u;
    if (!depth) {
        fprintf(stderr, "[D3D12] RSX_BATCHES_IN_FLIGHT must be 1..%u, got '%s'; 1 is used\n",
                RSX_BATCH_RING_DEPTH_MAX, value);
        depth = 1u;
    }
    /* A drain that waits for its own batch leaves nothing in flight, and the
     * GPU model of RSX_GPU_SCALE follows one batch per swapchain buffer. */
    if (depth > 1u && (!drain_overlap() || gpu_scale_on())) {
        fprintf(stderr, "[D3D12] RSX_BATCHES_IN_FLIGHT=%u needs RSX_DRAIN_OVERLAP=1 and no RSX_GPU_SCALE; 1 is used\n", depth);
        depth = 1u;
    }
    if (depth > 1u) fprintf(stderr, "[D3D12] RSX_BATCHES_IN_FLIGHT=%u: %u upload segments\n", depth, depth + 1u);
    s_ring.depth = depth;
    return depth;
}
static u64 batch_ring_last(void) { return s_ring.submitted; }
static int batch_ring_busy(u64 batch) { return batch_ring_on() && rsx_batch_ring_busy(&s_ring, batch); }
static u64 batch_ring_reached(void)
{
    const u64 reached = s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence);
    if (reached == UINT64_MAX) {
        fprintf(stderr, "[D3D12] Batch ring: device removed 0x%08lX\n",
                (unsigned long)s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device));
        abort();
    }
    return reached;
}
/* Waits until `batch` is complete. A timeout never makes its slots safe. */
static void batch_ring_wait(u64 batch)
{
    rsx_batch_ring_poll(&s_ring, batch_ring_reached());
    if (!rsx_batch_ring_busy(&s_ring, batch)) return;
    ++s_ring_waits;
    const u64 target = rsx_batch_ring_fence(&s_ring, batch);
    const ULONGLONG start = GetTickCount64();
    while (rsx_batch_ring_busy(&s_ring, batch)) {
        if (GetTickCount64() - start >= 6000 ||
            FAILED(s_d3d.fence->lpVtbl->SetEventOnCompletion(s_d3d.fence, target, s_d3d.fence_event)) ||
            WaitForSingleObject(s_d3d.fence_event, 2000) == WAIT_FAILED) {
            fprintf(stderr, "[D3D12] Batch ring: batch %llu did not complete\n", (unsigned long long)batch);
            abort();
        }
        /* An old registration can wake this event; only the fence counts. */
        rsx_batch_ring_poll(&s_ring, batch_ring_reached());
    }
}
static void batch_ring_settle(void)
{
    if (!batch_ring_on()) return;
    rsx_batch_ring_poll(&s_ring, batch_ring_reached());
    if (!rsx_batch_ring_busy(&s_ring, s_ring.submitted)) return;
    ++s_ring_settles;
    batch_ring_wait(s_ring.submitted);
}
static int batch_ring_checked(void* context) { (void)context; return 1; }
/* The start of a batch: wait for the one whose slots it takes, then drop the
 * pipeline references of every complete batch. */
static void batch_ring_begin(void)
{
    static const rsx_gpu_reference_ops release = {NULL, gpu_pso_add, gpu_pso_release, batch_ring_checked};
    batch_ring_wait(rsx_batch_ring_required(&s_ring));
    if (s_phase_gpu_draws) batch_ring_settle();
    vc_ring_retired((u32)(s_ring.submitted - s_ring.completed));
    while (s_ring_released < s_ring.completed) {
        ++s_ring_released;
        rsx_gpu_reference_retire(&s_ring_pso_refs[s_ring_released % RSX_BATCH_RING_MAX], &release);
    }
}
/* move_to_next_frame with the ring on: the batch gets a fence value of its
 * own (wait_for_gpu leaves a signalled one behind) and no wait.
 * batch_ring_begin waits, and the back buffer needs no wait on the CPU. */
static void rsx_flip_batch_signalled(ID3D12Fence *fence,u64 value);
static void batch_ring_next(int presented)
{
    const u64 value = ++s_d3d.fence_values[s_d3d.frame_index];
    rsx_chain_mark(&s_chain);
    const HRESULT hr = s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue, s_d3d.fence, value);
    rsx_chain_span(&s_chain, &s_chain.row.signal_ms);
    if (FAILED(hr) || !rsx_batch_ring_submit(&s_ring, value)) {
        fprintf(stderr, "[D3D12] Batch ring: submission refused, signal 0x%08lX\n", (unsigned long)hr);
        abort();
    }
    rsx_flip_batch_signalled(s_d3d.fence, value);
    if (phase_on() && !(s_ring.submitted % 256u))
        fprintf(stderr, "[ring] batches=%llu completed=%llu waits=%llu settles=%llu\n",
                (unsigned long long)s_ring.submitted, (unsigned long long)s_ring.completed,
                (unsigned long long)s_ring_waits, (unsigned long long)s_ring_settles);
    if (s_d3d.swap_chain) s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
    else if (presented) s_d3d.frame_index = (s_d3d.frame_index + 1) % FRAME_COUNT;
    s_d3d.fence_values[s_d3d.frame_index] = value;
}
static void batch_ring_release_all(void)
{
    if (!batch_ring_on()) return;
    batch_ring_settle();
    for (u32 i = 0; i < RSX_BATCH_RING_MAX; ++i) rsx_gpu_reference_retire(&s_ring_pso_refs[i], &s_gpu_pso_ops);
}
static ID3D12CommandAllocator* batch_ring_allocator(void)
{
    ID3D12CommandAllocator** slot = &s_ring_allocators[(s_ring.submitted + 1u) % RSX_BATCH_RING_MAX];
    if (!*slot) {
        const HRESULT hr = s_d3d.device->lpVtbl->CreateCommandAllocator(s_d3d.device,
            D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)slot);
        if (FAILED(hr)) {
            fprintf(stderr, "[D3D12] Batch ring: allocator failed 0x%08lX\n", (unsigned long)hr);
            abort();
        }
    }
    return *slot;
}
static void batch_ring_shutdown(void)
{
    if (s_ring.submitted)
        fprintf(stderr, "[D3D12] Batch ring: batches=%llu waits=%llu settles=%llu\n",
                (unsigned long long)s_ring.submitted, (unsigned long long)s_ring_waits,
                (unsigned long long)s_ring_settles);
    for (u32 i = 0; i < RSX_BATCH_RING_MAX; ++i)
        if (s_ring_allocators[i]) {
            s_ring_allocators[i]->lpVtbl->Release(s_ring_allocators[i]);
            s_ring_allocators[i] = NULL;
        }
    memset(&s_ring, 0, sizeof s_ring);
    s_ring_released = s_ring_waits = s_ring_settles = 0;
}

static void vp_upload_dispose(void* context, rsx_upload_buffer* b)
{
    (void)context;
    ID3D12Resource* resource = (ID3D12Resource*)b->resource;
    if (resource) {
        if (b->memory) resource->lpVtbl->Unmap(resource, 0, NULL);
        resource->lpVtbl->Release(resource);
    }
}
/* Capacity stays counted in full 256-byte vertices; compact uploads reserve
 * bytes (rsx_vp_layout_reserve rounds to those units). */
static void vp_upload_reserve_bytes(u64 bytes)
{
    rsx_upload_buffer b = {s_d3d.vp_vb, s_d3d.vp_vb_mapped, s_d3d.vp_capacity, vp_segments()};
    const rsx_upload_ops ops = {NULL, vp_upload_allocate, vp_upload_retire, vp_upload_dispose};
    u32 old_capacity = b.capacity;
    if (!rsx_vp_layout_reserve(&b, s_d3d.vp_vb_offset, bytes, &ops)) {
        fprintf(stderr, "[VPVB] cannot preserve upload: used=%u additional=%llu bytes capacity=%u\n",
                s_d3d.vp_vb_offset, (unsigned long long)bytes, old_capacity);
        abort();
    }
    s_d3d.vp_vb = (ID3D12Resource*)b.resource;
    s_d3d.vp_vb_mapped = b.memory;
    s_d3d.vp_capacity = b.capacity;
    if (b.capacity != old_capacity)
        fprintf(stderr, "[VPVB] grew per-parity capacity %u -> %u vertices\n", old_capacity, b.capacity);
}
/* The segment of the batch that was submitted last. */
static u32 vp_previous_segment(void)
{
    return ((u32)s_d3d.vp_parity + vp_segments() - 1u) % vp_segments();
}
static void vp_upload_reserve(u64 vertices)
{
    vp_upload_reserve_bytes(vertices * s_vp_layout.stride);
}
static u64 s_vp_fp_evictions;

static void gpu_working_sets_release(void)
{
    batch_ring_release_all();
    gpu_pso_retire();
    texture_retention_begin_batch();
    for (unsigned i = 0; i < s_d3d.vp_fp_store.count; ++i)
        if (s_d3d.vp_fp[i].pso) s_d3d.vp_fp[i].pso->lpVtbl->Release(s_d3d.vp_fp[i].pso);
    free(s_d3d.vp_fp_store.data);
    memset(&s_d3d.vp_fp_store, 0, sizeof(s_d3d.vp_fp_store));
    s_d3d.vp_fp = NULL;
    s_vp_fp_evictions++;
    for(unsigned i=0;i<s_d3d.vp_tex_capacity;i++) {
        VPTexSlot* t=&s_d3d.vp_tex[i];
        texture_slot_release(t);
    }
    free(s_d3d.vp_tex);s_d3d.vp_tex=NULL;s_d3d.vp_tex_capacity=0;
    memset(s_vp_tex_hint,0,sizeof(s_vp_tex_hint));
    s_srv_res_gen++;
    srv_persist_reset();
}

/* RSX_FENCE_NONBLOCK=1: the definition is in rsx_cpu_surface.inc, which this
 * file includes below. So this line cannot read the switch static. The
 * function reads it. */
static void rsx_flip_batch_signalled(ID3D12Fence *fence,u64 value);
static void move_to_next_frame(int presented)
{
    if (batch_ring_on()) { batch_ring_next(presented); return; }
    u64 current_fence = s_d3d.fence_values[s_d3d.frame_index];
    rsx_chain_mark(&s_chain);
    s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue, s_d3d.fence, current_fence);
    rsx_chain_span(&s_chain, &s_chain.row.signal_ms);
    rsx_flip_batch_signalled(s_d3d.fence,current_fence);

    if (s_d3d.swap_chain) {
        s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
    } else if (presented) {
        s_d3d.frame_index = (s_d3d.frame_index + 1) % FRAME_COUNT;
    }

    if (s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) < s_d3d.fence_values[s_d3d.frame_index]) {
        rsx_chain_mark(&s_chain);
        s_d3d.fence->lpVtbl->SetEventOnCompletion(
            s_d3d.fence, s_d3d.fence_values[s_d3d.frame_index], s_d3d.fence_event);
        if (WaitForSingleObject(s_d3d.fence_event, 2000) == WAIT_TIMEOUT) {
            HRESULT rr = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
            printf("[D3D12] FENCE STUCK 2s: want %llu got %llu removed=0x%08lX\n",
                   (unsigned long long)s_d3d.fence_values[s_d3d.frame_index],
                   (unsigned long long)s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence),
                   (long)rr);
        }
        rsx_chain_span(&s_chain, &s_chain.row.fence_wait_ms);
        rsx_chain_note(&s_chain, &s_chain.row.fence_waited);
    }

    gpu_scale_drained(s_d3d.frame_index);   /* RSX_GPU_SCALE: the reused buffer */
    s_d3d.fence_values[s_d3d.frame_index] = current_fence + 1;
}

/* ---------------------------------------------------------------------------
 * Render a frame (clear + present)
 * -----------------------------------------------------------------------*/

/* Write the mapped readback buffer (R8G8B8A8, row pitch = readback_pitch) out
 * as a 24-bit bottom-up BMP. Debug-only. */
/* Name prefix for the next readback dump: lets the same writer emit the
 * backbuffer and the screen-copy texture under different filenames. */
static const char* s_dump_name = NULL;

static void dump_backbuffer_bmp(void)
{
    if (!s_d3d.readback_buf) return;
    void* mapped = NULL;
    D3D12_RANGE rr = {0, (SIZE_T)s_d3d.readback_pitch * s_d3d.height};
    if (FAILED(s_d3d.readback_buf->lpVtbl->Map(s_d3d.readback_buf, 0, &rr, &mapped)) || !mapped)
        return;

    static int idx = 0;
    char path[512];
    const char* dir = getenv("CELLMARK_DUMP_DIR");   /* default: current dir */
    snprintf(path, sizeof(path), "%s%s%s_%03d.bmp",
             dir ? dir : "", dir ? "/" : "", s_dump_name ? s_dump_name : "frame", idx++);
    FILE* f = fopen(path, "wb");
    if (f) {
        u32 w = s_d3d.width, h = s_d3d.height;
        u32 padded = (w * 3 + 3) & ~3u;
        u32 imgsz  = padded * h;
        u32 filesz = 54 + imgsz;
        unsigned char hdr[54] = {0};
        hdr[0] = 'B'; hdr[1] = 'M';
        hdr[2]=filesz&0xFF; hdr[3]=(filesz>>8)&0xFF; hdr[4]=(filesz>>16)&0xFF; hdr[5]=(filesz>>24)&0xFF;
        hdr[10]=54; hdr[14]=40;
        hdr[18]=w&0xFF; hdr[19]=(w>>8)&0xFF; hdr[20]=(w>>16)&0xFF; hdr[21]=(w>>24)&0xFF;
        hdr[22]=h&0xFF; hdr[23]=(h>>8)&0xFF; hdr[24]=(h>>16)&0xFF; hdr[25]=(h>>24)&0xFF;
        hdr[26]=1; hdr[28]=24;
        hdr[34]=imgsz&0xFF; hdr[35]=(imgsz>>8)&0xFF; hdr[36]=(imgsz>>16)&0xFF; hdr[37]=(imgsz>>24)&0xFF;
        fwrite(hdr, 1, 54, f);
        unsigned char* row = (unsigned char*)malloc(padded);
        if (row) {
            memset(row, 0, padded);
            for (int y = (int)h - 1; y >= 0; y--) {   /* BMP is bottom-up */
                unsigned char* src = (unsigned char*)mapped + (u32)y * s_d3d.readback_pitch;
                for (u32 x = 0; x < w; x++) {
                    row[x*3+0] = src[x*4+2]; /* B */
                    row[x*3+1] = src[x*4+1]; /* G */
                    row[x*3+2] = src[x*4+0]; /* R */
                }
                fwrite(row, 1, padded, f);
            }
            free(row);
        }
        fclose(f);
        printf("[D3D12] dumped %s (%ux%u)\n", path, s_d3d.width, s_d3d.height);
    }
    D3D12_RANGE wr = {0, 0};
    s_d3d.readback_buf->lpVtbl->Unmap(s_d3d.readback_buf, 0, &wr);
}

/* ---------------------------------------------------------------------------
 * RSX frame capture ("rsxcap") -- a purpose-built GPU debugger. RSX_CAP=start
 * [:count[:stride]] snapshots whole frames to <RSX_CAP_DIR>/frame_NN/: a text
 * manifest of every op (in submission order, with full surface/shader/texture
 * state) plus a BMP of the backbuffer and every offscreen colour RT used that
 * frame. One frame, captured atomically -- no cross-frame guessing.
 * -----------------------------------------------------------------------*/

/* Shared 24-bit BMP writer for readbacks. R8G8B8A8_UNORM straight; the half/
 * float RT formats are |v|-tonemapped so signed/HDR data is visible. */
static void cap_write_bmp(const char* path, const void* mapped, u32 w, u32 h,
                          u32 pitch, u32 dxgi)
{
    FILE* f = fopen(path, "wb");
    if (!f) return;
    u32 rowb = (w * 3 + 3) & ~3u, datasz = rowb * h;
    u8 hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    *(u32*)(hdr+2) = 54 + datasz; *(u32*)(hdr+10) = 54; *(u32*)(hdr+14) = 40;
    *(int*)(hdr+18) = (int)w; *(int*)(hdr+22) = (int)h;
    *(u16*)(hdr+26) = 1; *(u16*)(hdr+28) = 24; *(u32*)(hdr+34) = datasz;
    fwrite(hdr, 1, 54, f);
    u8* line = (u8*)malloc(rowb);
    if (line) for (int y = (int)h - 1; y >= 0; y--) {   /* BMP is bottom-up */
        const u8* srow = (const u8*)mapped + (u64)y * pitch;
        memset(line, 0, rowb);
        for (u32 x = 0; x < w; x++) {
            float rv, gv, bv;
            if (dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                const u16* hp = (const u16*)(srow + (u64)x * 8);
                float v[3];
                for (int c = 0; c < 3; c++) {
                    u16 hv = hp[c]; u32 s = (hv>>15)&1, e = (hv>>10)&0x1F, m = hv&0x3FF; float fv;
                    if (e == 0) fv = (float)m / 16777216.0f;
                    else { u32 fb = (s<<31)|((e-15+127)<<23)|(m<<13); memcpy(&fv,&fb,4); }
                    v[c] = fv;
                }
                rv = v[0]; gv = v[1]; bv = v[2];
            } else if (dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                const float* fp = (const float*)(srow + (u64)x * 16);
                rv = fp[0]; gv = fp[1]; bv = fp[2];
            } else {
                const u8* p = srow + (u64)x * 4;
                rv = p[0]/255.0f; gv = p[1]/255.0f; bv = p[2]/255.0f;
            }
            float ar = rv<0?-rv:rv, ag = gv<0?-gv:gv, ab = bv<0?-bv:bv;
            if (ar>1) ar=1; if (ag>1) ag=1; if (ab>1) ab=1;
            line[x*3+0] = (u8)(ab*255.0f);
            line[x*3+1] = (u8)(ag*255.0f);
            line[x*3+2] = (u8)(ar*255.0f);
        }
        fwrite(line, 1, rowb, f);
    }
    free(line);
    fclose(f);
}

/* Copy one GPU resource into a fresh readback buffer and write it as a BMP.
 * Self-contained: waits, resets the frame command list, copies, executes,
 * waits, maps. `prior` is the resource's current tracked state (restored after
 * the copy so the caller's state tracking stays valid). */
static void cap_readback_write(ID3D12Resource* res, u32 w, u32 h, u32 dxgi,
                               D3D12_RESOURCE_STATES prior, u32 fi, const char* path)
{
    if (!res || !w || !h) return;
    u32 bpp = (dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 :
              (dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16 : 4;
    u32 pitch = (w * bpp + 255) & ~255u;

    ID3D12Resource* rb = NULL;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (u64)pitch * h; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&rb)) || !rb)
        return;

    wait_for_gpu_required();
    s_d3d.cmd_allocators[fi]->lpVtbl->Reset(s_d3d.cmd_allocators[fi]);
    s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, s_d3d.cmd_allocators[fi], NULL);

    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (prior != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = prior;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)dxgi;
    dst.PlacedFootprint.Footprint.Width = w; dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = pitch;
    src.pResource = res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
        /* TEXUP_DBG=1: texture uploads per second. A cache that misses every
         * draw re-uploads megabytes per frame, which is the kind of GPU work
         * that trips a 2-second TDR while looking like nothing in a draw count. */
        { static int td = -1; if (td < 0) td = getenv("TEXUP_DBG") ? 1 : 0;
          if (td) { static long long n = 0, bytes = 0; static clock_t t0 = 0;
              n++; bytes += (long long)pitch * h;
              const clock_t now = clock();
              if (!t0) t0 = now;
              if (now - t0 >= CLOCKS_PER_SEC) {
                  fprintf(stderr, "[TEXUP] %lld uploads/s, %.1f MB/s\n",
                          n, bytes / 1048576.0);
                  n = 0; bytes = 0; t0 = now; } } }

    if (prior != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter  = prior;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
    ID3D12CommandList* cl[] = { (ID3D12CommandList*)s_d3d.cmd_list };
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, cl);
    wait_for_gpu_required();

    void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)pitch * h};
    if (SUCCEEDED(rb->lpVtbl->Map(rb, 0, &rr, &mp)) && mp) {
        cap_write_bmp(path, mp, w, h, pitch, dxgi);
        D3D12_RANGE wr = {0, 0};
        rb->lpVtbl->Unmap(rb, 0, &wr);
    }
    rb->lpVtbl->Release(rb);
}

static void rsx_capture_frame(u32 fi, u32 ndraws, u32 capidx, unsigned reason, int presenting,
                              int backbuffer_only)
{
    char dir[300]; const char* base = rsx_env_once("RSX_CAP_DIR");
    if (!base || !*base) base = "rsxcap";
    CreateDirectoryA(base, NULL);
    snprintf(dir, sizeof dir, "%s/frame_%02u", base, capidx);
    CreateDirectoryA(dir, NULL);
    char path[512];

    /* Manifest: every op in submission order with full state. */
    snprintf(path, sizeof path, "%s/manifest.txt", dir);
    FILE* mf = fopen(path, "w");
    if (mf) {
        fprintf(mf, "frame_count=%llu draws=%u backbuffer=%ux%u\n",
                (unsigned long long)s_d3d.frame_count, ndraws, s_d3d.width, s_d3d.height);
        fprintf(mf, "capture_index=%u capture_reason=%u presenting=%d\n", capidx, reason, presenting);
    }
    if (mf && !backbuffer_only) {
        for (int i = 0; i < s_d3d.off_rt_cap; i++)
            if (s_d3d.off_rt[i].res && s_d3d.off_rt[i].used)
                fprintf(mf, "offrt[%d] off=0x%08X %ux%u dxgi=%u\n", i, s_d3d.off_rt[i].off,
                        s_d3d.off_rt[i].w, s_d3d.off_rt[i].h, s_d3d.off_rt[i].dxgi);
        fprintf(mf, "--- ops ---\n");
        for (u32 d = 0; d < ndraws && d < MAX_DRAWS; d++) {
            const D3D12DrawRecord* r = &s_d3d.draws[d];
            if (r->is_clear)
                fprintf(mf, "op%03u CLEAR rt=0x%08X mrt=0x%X/0x%X/0x%X cc=(%.3f,%.3f,%.3f,%.3f)\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->cc[0], r->cc[1], r->cc[2], r->cc[3]);
            else {
                fprintf(mf, "op%03u DRAW  rt=0x%08X mrt=0x%X/0x%X/0x%X vp=%u,%u,%ux%u fp=0x%08X vs=%d "
                            "n=%u cmask=%X blend=%d bk=0x%X cull=%u ds=0x%llX a=0x%X"
                            " t0=0x%08X t1=0x%08X t2=0x%08X t3=0x%08X\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->vp_x, r->vp_y, r->vp_w, r->vp_h,
                        r->fp_addr, r->vs_idx, r->vertex_count, r->cmask, r->blend, r->blend_key,
                        r->cull, (unsigned long long)r->ds_key, r->alpha_ctl,
                        r->tex[0].raw, r->tex[1].raw, r->tex[2].raw, r->tex[3].raw);
                for (int u = 0; u < 16; u++)
                    if (r->tex[u].set)
                        fprintf(mf, "      t%d off=0x%08X fmt=0x%02X (%s%s) %ux%u remap=0x%04X rt=%d cube=%d\n", u,
                                r->tex[u].off, r->tex[u].fmt,
                                (r->tex[u].fmt & 0x20) ? "LN" : "SZ",
                                (r->tex[u].fmt & 0x40) ? ",NR" : "",
                                r->tex[u].w, r->tex[u].h, r->tex[u].ctrl1 & 0xFFFF,
                                r->tex_rt[u], r->tex[u].cube);
            }
            fprintf(mf, "      zeta=0x%08X depth_slot=%u clear_zs=%u z=%.8f s=%u\n",
                r->zeta_off, r->depth_slot, r->clear_flags, r->clear_z, r->clear_s);
        }
        /* Per-draw VP constant banks for the first few offscreen-RT geometry
         * draws: c[0..3] is the projection row-major for most CG VPs; also scan
         * for the largest non-zero slot so a mis-placed MVP is obvious. Records
         * live at slot==draw-index; parity is post-^1 here (capture is after the
         * frame's vp_parity flip), so read the other half. */
        if (s_d3d.vp_cb_mapped) {
            u32 par = vp_previous_segment();
            fprintf(mf, "--- vp constants (first offscreen geometry draws) ---\n");
            int shown = 0;
            for (u32 d = 0; d < ndraws && d < MAX_DRAWS && shown < 4; d++) {
                const D3D12DrawRecord* r = &s_d3d.draws[d];
                if (r->is_clear || !r->rt_off) continue;
                const float* c = (const float*)((const char*)s_d3d.vp_cb_mapped
                    + ((u64)par * MAX_DRAWS + d) * VP_CB_STRIDE);
                int last_nz = -1; float maxabs = 0.0f;
                for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS * 4; i++) {
                    float a = c[i] < 0 ? -c[i] : c[i];
                    if (a > 1e-9f) last_nz = i;
                    if (a > maxabs) maxabs = a;
                }
                fprintf(mf, "op%03u vs=%d lastNZslot=%d maxabs=%.3f\n",
                        d, r->vs_idx, last_nz / 4, maxabs);
                if (shown == 0) {   /* full non-zero slot dump for the 1st draw */
                    for (int s = 0; s <= last_nz / 4; s++) {
                        const float* v = c + s * 4;
                        if ((v[0]||v[1]||v[2]||v[3]))
                            fprintf(mf, "   c[%3d] = %9.4f %9.4f %9.4f %9.4f\n",
                                    s, v[0], v[1], v[2], v[3]);
                    }
                }
                shown++;
            }
        }
        /* FP_PICK also captures the selected draw's exact inputs and constants. */
        const char* pick = rsx_env_once("FP_PICK");
        u32 pick_addr = pick ? (u32)strtoul(pick, NULL, 16) : 0;
        if (pick_addr) for (u32 d = 0; d < ndraws && d < MAX_DRAWS; d++) {
            const D3D12DrawRecord* r = &s_d3d.draws[d];
            if (!r->is_vp || r->is_clear || r->fp_addr != pick_addr) continue;
            u64 slot = (u64)vp_previous_segment() * MAX_DRAWS + r->cb_slot;
            fprintf(mf, "--- FP_PICK op%03u fp_ctrl=0x%X cull=0x%X ds=0x%llX cb=%u ---\n",
                    d, r->fp_ctrl, r->cull, (unsigned long long)r->ds_key, r->cb_slot);
            if (s_d3d.vp_cb_mapped) {
                const float* c = (const float*)((const char*)s_d3d.vp_cb_mapped
                    + slot * VP_CB_STRIDE);
                for (u32 i = 0; i < RSX_MAX_VERTEX_CONSTANTS + 2; i++) {
                    const float* v = c + i * 4;
                    if (v[0] || v[1] || v[2] || v[3])
                        fprintf(mf, "c[%u]=%.9g %.9g %.9g %.9g\n",
                                i, v[0], v[1], v[2], v[3]);
                }
            }
            if (s_d3d.vp_fpcb_mapped && r->fp_const_n <= VP_FPCB_MAX_CONSTS) {
                const float* k = (const float*)((const char*)s_d3d.vp_fpcb_mapped
                    + slot * VP_FPCB_STRIDE);
                for (u32 i = 0; i < r->fp_const_n; i++)
                    fprintf(mf, "k[%u]=%.9g %.9g %.9g %.9g\n",
                            i, k[i*4], k[i*4+1], k[i*4+2], k[i*4+3]);
            }
            if (s_d3d.vp_vb_mapped) {
                const char* vb = (const char*)s_d3d.vp_vb_mapped
                    + (u64)vp_previous_segment() * s_d3d.vp_capacity * VP_VERT_STRIDE
                    + r->vb_byte_offset;
                rsx_vp_layout lay;
                rsx_vp_layout_init(&lay, r->vs_idx >= 0 && r->vs_idx < s_d3d.vp_vs_n
                    ? s_d3d.vp_vs[r->vs_idx].input_mask : 0xFFFFu);
                for (u32 i = 0; i < r->vertex_count && i < 6 && r->vb_stride; i++) {
                    const float* v = (const float*)(vb + (u64)i * r->vb_stride);
                    fprintf(mf, "v%u.a%u=%.9g %.9g %.9g %.9g\n",
                            i, lay.slot[0], v[0], v[1], v[2], v[3]);
                }
            }
        }
    }
    if (mf) fclose(mf);

    /* Backbuffer (in PRESENT state at capture time) + every used offscreen RT. */
    snprintf(path, sizeof path, "%s/backbuffer.bmp", dir);
    cap_readback_write(s_d3d.render_targets[fi], s_d3d.width, s_d3d.height,
                       DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_PRESENT, fi, path);
    if (backbuffer_only) return;
    for (int i = 0; i < s_d3d.off_rt_cap; i++) {
        OffRT* r = &s_d3d.off_rt[i];
        if (!r->res || !r->used) continue;
        snprintf(path, sizeof path, "%s/rt_%08X.bmp", dir, r->off);
        cap_readback_write(r->res, r->w, r->h, r->dxgi, r->st, fi, path);
    }
    printf("[RSXCAP] frame %llu -> %s (%u ops)\n",
           (unsigned long long)s_d3d.frame_count, dir, ndraws);
}

#include "rsx_d3d12_fallback.h"

/* Decompile the captured RSX vertex program to HLSL and build the VP PSO
 * (decompiled VS + atlas alpha-test PS). One-shot per program. */
static void compile_vp(void)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!st || st->vp_ucode_bytes < 16 || !s_d3d.vp_root_sig) return;

    static char hlsl[64 * 1024];
    int ni = rsx_vp_decompile(st->vp_ucode, st->vp_ucode_bytes, hlsl, sizeof hlsl);
    /* Does this VP read vp_c[0..3]? Gates the garbage-projection fallback:
     * programs keeping their MVP elsewhere (gcm/cube: c[256..259]) must not
     * have c[0..3] stomped nor the viewport z-lane overridden. */
    s_d3d.vp_uses_c03 = (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
                         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    s_d3d.vp_c_extent = (int)vp_hlsl_const_extent(hlsl);
    if (ni <= 0) { printf("[VP] decompile failed (%d)\n", ni); s_d3d.vp_compiled_bytes = st->vp_ucode_bytes; return; }
    if (rsx_env_once("VP_DUMP")) {
        FILE* vf = fopen("vp_dump.hlsl", "w");
        if (vf) { fwrite(hlsl, 1, strlen(hlsl), vf); fclose(vf);
                  printf("[VP] dumped vp_dump.hlsl (%d instrs)\n", ni); }
        printf("[VPRAW] first 3 instrs (%u ucode bytes):\n", st->vp_ucode_bytes);
        for (u32 _q = 0; _q < 48 && _q < st->vp_ucode_bytes; _q += 16)
            printf("[VPRAW]  d0=%02X%02X%02X%02X d1=%02X%02X%02X%02X d2=%02X%02X%02X%02X d3=%02X%02X%02X%02X\n",
                st->vp_ucode[_q+0],st->vp_ucode[_q+1],st->vp_ucode[_q+2],st->vp_ucode[_q+3],
                st->vp_ucode[_q+4],st->vp_ucode[_q+5],st->vp_ucode[_q+6],st->vp_ucode[_q+7],
                st->vp_ucode[_q+8],st->vp_ucode[_q+9],st->vp_ucode[_q+10],st->vp_ucode[_q+11],
                st->vp_ucode[_q+12],st->vp_ucode[_q+13],st->vp_ucode[_q+14],st->vp_ucode[_q+15]);
    }

    /* Pixel shader mirrors dbgfont's FP: sample the atlas coverage at TEXCOORD0
     * (VP output o[7]), alpha-test at 0.5, output the vertex color (o[1]). */
    static const char ps[] =
        "Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
        "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
        "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
        "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
        "float4 main(PSIn i):SV_TARGET{ float cov = tex.Sample(smp, i.t0.xy).r;\n"
        "  if (cov <= 0.5) discard; return float4(i.col0.rgb, 1); }\n";

    ID3DBlob *vb=NULL,*pb=NULL,*e=NULL;
    HRESULT hr = D3DCompile(hlsl, strlen(hlsl), "vp", NULL, NULL, "main", "vs_5_0", 0, 0, &vb, &e);
    if (FAILED(hr)) { printf("[VP] VS compile FAIL: %s\n", e?(const char*)e->lpVtbl->GetBufferPointer(e):"?"); if(e)e->lpVtbl->Release(e); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }
    hr = D3DCompile(ps, sizeof(ps)-1, "vpps", NULL, NULL, "main", "ps_5_0", 0, 0, &pb, &e);
    if (FAILED(hr)) { printf("[VP] PS compile FAIL: %s\n", e?(const char*)e->lpVtbl->GetBufferPointer(e):"?"); if(e)e->lpVtbl->Release(e); if(vb)vb->lpVtbl->Release(vb); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }

    /* The decompiled VS declares inputs a0:ATTR0 .. a15:ATTR15 and the HLSL
     * compiler keeps whichever the program body reads. D3D12 requires EVERY VS
     * input to have a matching input-layout element (by semantic name+index),
     * so declare all 16 ATTR slots. (The old single "POSITION" element matched
     * NO VS input once the decompiler switched to ATTR semantics -> PSO failed
     * with E_INVALIDARG for every VP, blanking cellmark's text and vkcube.)
     * The VP path uploads only attrib0 to vp_vb (one float4/vertex), so every
     * slot reads that same float4 at offset 0; attributes other than position
     * therefore alias attrib0 for now (colours/uv wrong until the VP path
     * uploads multiple attributes), but geometry is correct and the PSO is
     * valid. */
    D3D12_INPUT_ELEMENT_DESC il[16];
    for (int _e = 0; _e < 16; _e++) {
        il[_e].SemanticName = "ATTR";
        il[_e].SemanticIndex = _e;
        il[_e].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        il[_e].InputSlot = 0;
        /* 256-byte generic VP vertex: every ATTRi is a float4 slot at i*16
         * (read_vp_vertex converts each enabled RSX attrib by type; disabled
         * slots hold (0,0,0,1)). Covers tiny3d (a0/a3/a8), SDK gcm samples
         * (a0/a1/a2), dbgfont -- no aliasing. */
        il[_e].AlignedByteOffset = (UINT)(_e * 16);
        il[_e].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[_e].InstanceDataStepRate = 0;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.vp_root_sig;
    pd.VS.pShaderBytecode = vb->lpVtbl->GetBufferPointer(vb); pd.VS.BytecodeLength = vb->lpVtbl->GetBufferSize(vb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb); pd.PS.BytecodeLength = pb->lpVtbl->GetBufferSize(pb);
    pd.InputLayout.pInputElementDescs = il; pd.InputLayout.NumElements = 16;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    /* Depth test ON (LESS_EQUAL, matching the guest's rsxtiny_DepthTestFunc 515 /
     * CELL_GCM_LEQUAL). Without it the cube's faces drew in submission order and
     * back faces overwrote the front -> you saw through the near face to the
     * darker interior. The depth buffer is bound + cleared to 1.0 each frame. */
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pd.DepthStencilState.StencilEnable = FALSE;
    pd.SampleDesc.Count = 1;
    hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_vp);
    if (SUCCEEDED(hr))
        hr = rsx_d3d12_fallback_no_depth(s_d3d.device, &pd, &s_d3d.pipeline_state_vp_no_depth);

    /* Second PSO: same VS but a COLOUR-only PS (no texture sample, no alpha
     * discard) for untextured 3D geometry (vkcube's cube). The atlas PS above
     * samples a texture and discards where coverage<=0.5, which blanks any draw
     * with no atlas bound. */
    {
        static const char ps_col[] =
            "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
            "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
            "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
            "float4 main(PSIn i):SV_TARGET{ return float4(i.col0.rgb, 1); }\n";
        ID3DBlob *pcb=NULL,*ec=NULL;
        if (SUCCEEDED(D3DCompile(ps_col, sizeof(ps_col)-1, "vppsc", NULL, NULL,
                                 "main", "ps_5_0", 0, 0, &pcb, &ec)) && pcb) {
            pd.PS.pShaderBytecode = pcb->lpVtbl->GetBufferPointer(pcb);
            pd.PS.BytecodeLength  = pcb->lpVtbl->GetBufferSize(pcb);
            HRESULT hr2 = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pd, &IID_ID3D12PipelineState,
                (void**)&s_d3d.pipeline_state_vp_color);
            if (SUCCEEDED(hr2))
                hr2 = rsx_d3d12_fallback_no_depth(s_d3d.device, &pd, &s_d3d.pipeline_state_vp_color_no_depth);
            printf(SUCCEEDED(hr2) ? "[VP] colour pipeline ready\n"
                                  : "[VP] colour PSO FAIL (0x%08lX)\n", hr2);
            pcb->lpVtbl->Release(pcb);
        }
        if (ec) ec->lpVtbl->Release(ec);
    }
    /* Keep the VS bytecode for guest-FP PSO builds (vp_get_fp_pso); bump the
     * generation so cached FP PSOs built against the old VS are rebuilt. */
    if (s_d3d.vp_vs_blob) s_d3d.vp_vs_blob->lpVtbl->Release(s_d3d.vp_vs_blob);
    s_d3d.vp_vs_blob = vb;
    s_d3d.vp_gen++;
    pb->lpVtbl->Release(pb);
    s_d3d.vp_compiled_bytes = st->vp_ucode_bytes;
    if (SUCCEEDED(hr)) { s_d3d.vp_ready = 1; printf("[VP] pipeline ready (%d instrs)\n", ni); }
    else {
        printf("[VP] PSO creation FAIL (0x%08lX)\n", hr);
        /* Drain the debug layer's message queue to get the EXACT validation
         * reason (E_INVALIDARG is otherwise opaque). One-shot. */
        ID3D12InfoQueue* iq = NULL;
        if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
            UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
            for (UINT64 mi = 0; mi < n; mi++) {
                SIZE_T len = 0;
                iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len)))
                    printf("[VP][DBG] %s\n", m->pDescription);
                free(m);
            }
            iq->lpVtbl->Release(iq);
        }
    }
}

/* Build (or fetch) a PSO pairing the current decompiled VS with the guest's
 * FRAGMENT program at fp_addr: read the FP ucode from guest memory, decompile
 * to HLSL (rsx_fp_decompiler), compile, and cache. This replaces the two
 * hardcoded pixel shaders for draws whose FP we can translate -- e.g.
 * gcm/cube's plasma FP `c = tex2D(t0, uv).x; out = (c, 0, c, 1)`. */
#include "rsx_fp_decompiler.h"
#include "rsx_fp_snapshot.h"
#include "rsx_texture_alias.h"

/* Hash + compile the CURRENT rsx_state vertex program into the VS cache;
 * returns the cache slot (or -1). Called at draw-record time so each draw
 * carries the VP that was loaded when it was submitted. */
static u32 vp_hash_ucode(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h ? h : 1u;
}

/* The extent and the hash of the program at p. This title uploads the same
 * programs again for most draws, so each upload gives a new epoch and the
 * lookup below starts again. The bytes of recent programs are kept: a program
 * with the same bytes, start slot and store size has the same extent and hash
 * (the extent walk reads only bytes inside the extent). A slot is picked by the
 * first bytes. Render thread only. Returns the instruction count, 0: none. */
static u32 vp_program_identity(const u8* p, u32 avail, u32 start_slot, u32* hash)
{
    extern u32 rsx_vp_program_extent_instrs(const uint8_t*, u32, u32);
    enum { VP_IDENT_N = 64, VP_IDENT_HEAD = 64 };
    static struct { u32 avail, start_slot, bytes, room, hash; u8* copy; } known[VP_IDENT_N];
    const u32 head = avail < VP_IDENT_HEAD ? avail : VP_IDENT_HEAD;
    const u32 slot = (u32)(XXH3_64bits(p, head) + start_slot) & (VP_IDENT_N - 1u);
    if (known[slot].bytes && known[slot].avail == avail && known[slot].start_slot == start_slot &&
        !memcmp(known[slot].copy, p, known[slot].bytes)) {
        *hash = known[slot].hash;
        return known[slot].bytes / 16u;
    }
    const u32 instrs = rsx_vp_program_extent_instrs(p, avail, start_slot);
    if (!instrs) return 0;
    const u32 bytes = instrs * 16u;
    *hash = vp_hash_ucode(p, bytes);
    known[slot].bytes = 0;
    if (bytes > known[slot].room) {
        u8* grown = (u8*)realloc(known[slot].copy, bytes);
        if (!grown) return instrs;
        known[slot].copy = grown; known[slot].room = bytes;
    }
    memcpy(known[slot].copy, p, bytes);
    known[slot].avail = avail; known[slot].start_slot = start_slot;
    known[slot].hash = *hash; known[slot].bytes = bytes;
    return instrs;
}

/* RSX_VP_COMPACT=1 enables compact uploads. Keep the full layout by default
 * because the fallback pipelines require all 16 slots. Debug switches that
 * use fixed slots also require the full layout. */
static int vp_compact_on(void)
{
    static int on = -1;
    if (on < 0) {
        static const char* const full_only[] = {
            "VP_BYPASS", "VP_TESTTRI", "RSX_DBG_VTX", "RSX_DBG_SCALE",
            "RSX_DBG_TRACK", "VTX_DUMP", "IDX_DBG", "VTX_POS" };
        const char* e = getenv("RSX_VP_COMPACT");
        on = e && e[0] == '1' && !e[1];
        for (size_t i = 0; i < sizeof full_only / sizeof full_only[0]; i++)
            if (getenv(full_only[i])) on = 0;
    }
    return on;
}

static int vp_get_vs(const rsx_state* st)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    extern void rsx_vp_set_branch_base(u32);
    if (!st || st->vp_ucode_bytes < 16) return -1;
    /* Start at the instruction SET_TRANSFORM_PROGRAM_START selects, not at 0.
     * The microcode store holds every resident program -- this title keeps its
     * scene, fluid, caustics and droplet programs in it at once -- so
     * decompiling from 0 ran the scene's transform for every draw. That is why
     * the fluid's 114300 vertices rasterized nothing: they were being pushed
     * through the wrong program.
     * VP_START_OFF=1 restores the old always-from-zero behaviour. */
    u32 vstart = 0;
    { static int off = -1; if (off < 0) off = getenv("VP_START_OFF") ? 1 : 0;
      if (!off) vstart = st->transform_program_start * 16u; }
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* vuc = st->vp_ucode + vstart;
    const char* pick = rsx_env_once("FP_PICK");
    /* The program found depends only on the microcode store and the start
     * slot, and every store write gives the state a new vp_ucode_epoch. So a
     * draw that repeats a recent (state, epoch, start) reuses that lookup and
     * skips the extent walk, the hash and the cache search. The slot is used
     * only while it still holds that hash (eviction refills slots in place).
     * FP_PICK keeps the full path, since it inspects every draw. */
    enum { VP_GET_MEMO = 8 };
    static struct { const rsx_state* st; u64 epoch; u32 vstart, hash; int slot; } memo[VP_GET_MEMO];
    const int use_memo = !pick && st->vp_ucode_epoch != 0;
    const u32 memo_i = (vstart / 16u) & (VP_GET_MEMO - 1);
    if (use_memo) {
        const int m = memo[memo_i].slot;
        if (memo[memo_i].st == st && memo[memo_i].epoch == st->vp_ucode_epoch &&
            memo[memo_i].vstart == vstart && m >= 0 && m < s_d3d.vp_vs_n &&
            s_d3d.vp_vs[m].hash == memo[memo_i].hash) {
            s_d3d.vp_vs[m].refs++;
            s_d3d.vp_vs[m].last_frame = s_d3d.frame_count;
            return m;
        }
    }
#define VP_GET_REMEMBER(slot_) do { if (use_memo) { \
        memo[memo_i].st = st; memo[memo_i].epoch = st->vp_ucode_epoch; \
        memo[memo_i].vstart = vstart; memo[memo_i].hash = hash; \
        memo[memo_i].slot = (slot_); } } while (0)
    /* Identity = the SELECTED program's executable slice only: from the
     * start slot through the first D3.end, widened to every reachable
     * branch/call target. The store holds every resident program behind
     * it; hashing the whole tail made any unrelated upload a new
     * "program" -- same shader, new hash, recompile, PSO churn
     * (fullgame_profile.err PSOMISS vs_hash). */
    u32 vlen, hash;
    { u32 nin = vp_program_identity(
          vuc, st->vp_ucode_bytes - vstart, vstart / 16u, &hash);
      if (!nin) return -1;
      vlen = nin * 16u; }
    /* Select by FP, not texture: different passes can share t0 and use
     * different VPs. Capture before cache lookup so a cache hit works too. */
    static char pick_hlsl[262144];
    static int pick_done = 0;
    if (!pick_done && pick && st->shader_program == (u32)strtoul(pick, NULL, 16)) {
        rsx_vp_set_branch_base(vstart / 16u);
        int count = rsx_vp_decompile(vuc, vlen, pick_hlsl, sizeof pick_hlsl);
        if (count > 0) {
            FILE* f = fopen("pick_vp.hlsl", "w");
            if (f) {
                fprintf(f, "/* fp=0x%08X hash=0x%08X start=%u */\n%s",
                        st->shader_program, hash, vstart / 16u, pick_hlsl);
                fclose(f);
            }
            f = fopen("pick_vp.bin", "wb");
            if (f) { fwrite(vuc, 1, vlen, f); fclose(f); }
            pick_done = 1;
        }
    }
    for (int i = 0; i < s_d3d.vp_vs_n; i++)
        if (s_d3d.vp_vs[i].hash == hash) {
            s_d3d.vp_vs[i].refs++;
            s_d3d.vp_vs[i].last_frame = s_d3d.frame_count;
            VP_GET_REMEMBER(i);
            return i;
        }

    static char hlsl[262144];
    /* Branch targets are absolute VP slots; the decompiler decodes them
     * relative to the base it was last given. A program starting at a
     * nonzero slot otherwise gets targets aimed at the wrong blocks. */
    rsx_vp_set_branch_base(vstart / 16u);
    /* Declare only the inputs the program reads when that set is exact; the
     * input layout and the uploads carry the same slots (vp_layout_begin). */
    u32 input_mask = 0xFFFFu;
    { rsx_vp_input_analysis an;
      if (vp_compact_on() && rsx_vp_analyze_inputs(vuc, vlen, &an) > 0 && an.exact)
          input_mask = an.input_mask & 0xFFFFu; }
    int ni = input_mask == 0xFFFFu
        ? rsx_vp_decompile(vuc, vlen, hlsl, sizeof hlsl)
        : rsx_vp_decompile_compact_ex(vuc, vlen, 0u, input_mask, hlsl, sizeof hlsl);
    if (ni <= 0) return -1;
    if (rsx_env_once("VP_DUMP")) { static int _d=0; if (_d++ < 4) {
        FILE* f = fopen("vp2_dump.hlsl", _d==1 ? "w" : "a");
        if (f) { fprintf(f, "/* per-draw VS hash pending, %d instrs */%s%s", ni, hlsl, "\n"); fclose(f); } } }
    /* RSX_DBG_VP=<hex tex0 offset>: write the vertex program belonging to the draws
     * that bind that texture. vp2_dump.hlsl holds whichever four programs were
     * compiled first, which need not include the one under investigation -- and
     * reading the wrong program sends you chasing the wrong constants. */
    { static const char* dp = (const char*)1; static u32 wantp = 0; static int done = 0;
      if (dp == (const char*)1) { dp = getenv("RSX_DBG_VP");
                                  wantp = dp ? (u32)strtoul(dp, NULL, 16) : 0; }
      if (wantp && !done && s_d3d.cur_texs[0].raw == wantp) {
          done = 1;
          FILE* f = fopen("duck_vp.hlsl", "w");
          if (f) { fprintf(f, "/* duck VP, %d instrs, tex0=0x%X */%s", ni, wantp, hlsl);
                   fclose(f); }
          fprintf(stderr, "[DUCKVP] wrote duck_vp.hlsl (%d instrs)%c", ni, 10);
      } }
    /* VP_BYPASS=1: replace the guest transform with a direct map of attribute 0
     * into clip space. If geometry appears with this on, everything from the
     * input layout through raster/depth/present is sound and the fault is the
     * transform (constants or the decompiled program); if it stays blank, the
     * fault is upstream of the shader -- the attribute binding itself. Patched
     * in place, space-padded to the original length so offsets stay valid. */
    /* VP_W_ONE=1: keep the guest transform but force the clip-space w to 1.
     * Different from VP_BYPASS, which replaces the whole position: this tests
     * only the hypothesis that w is wrong. This title's VP ends
     *   { float4 _v = (float4)((vp_c[467]).xxxx); o[0].w = _v.w; }
     * with c467 = (-1, 1, 0, 0), so w = -1 and the clipper discards every
     * vertex. Patched in place, space-padded so offsets stay valid. */
    if (rsx_env_once("VP_W_ONE")) {
        static const char anchor[] = "o[0].w = _v.w;";
        static const char repl[]   = "o[0].w = 1.0;";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    if (rsx_env_once("VP_BYPASS")) {
        static const char anchor[] =
            "Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);";
        static const char repl[] = "Out.pos = float4(v[0].xy * 0.5, 0.5, 1.0);";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    ID3DBlob* vb = NULL; ID3DBlob* e = NULL;
    char* disk_source=NULL;
    HRESULT hr = shader_compile_vs(hlsl,&vb,&e,&disk_source);
    if (e) e->lpVtbl->Release(e);
    if (FAILED(hr) || !vb) {
        static int _e=0; if (_e++<4) printf("[VP] per-draw VS compile FAIL (hash=0x%08X)\n", hash);
        return -1;
    }
    /* In-place eviction only: never shift slots -- recorded vs_idx values
     * must keep pointing at the bytecode they were captured with. Capacity
 * is VP_VS_CACHE (RSX_DRAWS_LIMIT, the ceiling of MAX_DRAWS), so one batch
 * can never hold more distinct referenced programs than slots; the guard
 * stays loud in case that bound breaks. */
    int slot = -1;
    if (s_d3d.vp_vs_n < VP_VS_CACHE) slot = s_d3d.vp_vs_n++;
    else {
        int oldest = -1;
        for (int i = 0; i < s_d3d.vp_vs_n; i++)
            if (s_d3d.vp_vs[i].refs == 0 &&
                (oldest < 0 ||
                 s_d3d.vp_vs[i].last_frame < s_d3d.vp_vs[oldest].last_frame))
                oldest = i;
        if (oldest < 0) {
            static int _x = 0; if (_x++ < 4)
                printf("[VP] VS cache: every slot referenced by pending draws%c", 10);
            free(disk_source);
            vb->lpVtbl->Release(vb);   /* never draw with a wrong program */
            return -1;
        }
        shader_forget_vs_source(s_d3d.vp_vs[oldest].disk_source);
        if (s_d3d.vp_vs[oldest].vs)
            s_d3d.vp_vs[oldest].vs->lpVtbl->Release(s_d3d.vp_vs[oldest].vs);
        slot = oldest;
    }
    s_d3d.vp_vs[slot].hash = hash;
    s_d3d.vp_vs[slot].vs   = vb;
    s_d3d.vp_vs[slot].disk_source=disk_source;
    if(disk_source)s_vs_disk_source_bytes+=strlen(disk_source)+1;
    s_d3d.vp_vs[slot].uses_c03 =
        (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    s_d3d.vp_vs[slot].c_extent = (int)vp_hlsl_const_extent(hlsl);
    s_d3d.vp_vs[slot].input_mask = rsx_vp_layout_mask(input_mask);
    s_d3d.vp_vs[slot].refs = 1;
    s_d3d.vp_vs[slot].last_frame = s_d3d.frame_count;
    { static int _n=0; if (_n++<6) printf("[VP] per-draw VS cached (hash=0x%08X, %d instrs, slot %d)\n", hash, ni, slot); }
    VP_GET_REMEMBER(slot);
#undef VP_GET_REMEMBER
    /* Build the base VP pipeline here if it does not exist yet. render_frame's
     * trigger reads s_d3d.current_rsx_state, which by frame end no longer has
     * the microcode -- so for a title that only ever compiles per-draw VS the
     * base pipeline was never built, s_d3d.vp_ready stayed 0, and the VP draw
     * pass it gates dropped every recorded is_vp draw. Here we are at RECORD
     * time with a live state that definitely has microcode. */
    if (!s_d3d.vp_ready && st && st->vp_ucode_bytes >= 16) {
        const rsx_state* prev = s_d3d.current_rsx_state;
        s_d3d.current_rsx_state = st;
        compile_vp();
        s_d3d.current_rsx_state = prev;
    }
    return slot;
}

/* A draw that records no slot (merged into the previous record, nothing
 * emitted, or the record table full) gives back the reference vp_get_vs took. */
static void vp_vs_unref(int idx)
{
    if (idx >= 0 && idx < s_d3d.vp_vs_n && s_d3d.vp_vs[idx].refs)
        s_d3d.vp_vs[idx].refs--;
}

/* Select the upload layout for the draw whose vertex program is cache slot
 * vs_idx (-1: no per-draw VS, so the full layout of the primary program) and
 * start its vertices at a multiple of its stride, so the draw's first vertex
 * is vb_byte_offset / vb_stride. */
static void vp_layout_begin(int vs_idx)
{
    u32 mask = (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n)
        ? s_d3d.vp_vs[vs_idx].input_mask : 0xFFFFu;
    if (rsx_vp_layout_mask(mask) != s_vp_layout.mask)
        rsx_vp_layout_init(&s_vp_layout, mask);
    if (!s_d3d.vp_vb_offset) return;
    u32 aligned;
    if (!rsx_vp_layout_align(s_d3d.vp_vb_offset, s_vp_layout.stride, &aligned)) {
        fprintf(stderr, "[VPVB] cannot align upload offset %u to stride %u\n",
                s_d3d.vp_vb_offset, s_vp_layout.stride);
        abort();
    }
    if (aligned != s_d3d.vp_vb_offset) {
        vp_upload_reserve_bytes(aligned - s_d3d.vp_vb_offset);
        s_d3d.vp_vb_offset = aligned;
    }
}

#include "rsx_shader_pso_recovery.h"

/* --- Guest blend state -> packed PSO key ----------------------------------
 * RSX blend factors/equation carry GL enums; each SFACTOR/DFACTOR/EQUATION
 * word packs (alpha<<16)|colour. The key packs D3D12 enums so the PSO cache
 * distinguishes real blend modes: bit0 enable, [5:1] srcC, [10:6] dstC,
 * [15:11] srcA, [20:16] dstA, [23:21] opC, [26:24] opA. DeferredShading's
 * light accumulation is additive (ONE,ONE) -- the old hardcoded straight-
 * alpha PSO turned each light pass into a screen-blanking flash. */
static u8 gl_blend_factor_d3d(u32 f, int is_alpha)
{
    switch (f & 0xFFFF) {
    case 0x0000: return D3D12_BLEND_ZERO;
    case 0x0001: return D3D12_BLEND_ONE;
    case 0x0300: return is_alpha ? D3D12_BLEND_SRC_ALPHA     : D3D12_BLEND_SRC_COLOR;
    case 0x0301: return is_alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D12_BLEND_SRC_ALPHA;
    case 0x0303: return D3D12_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D12_BLEND_DEST_ALPHA;
    case 0x0305: return D3D12_BLEND_INV_DEST_ALPHA;
    case 0x0306: return is_alpha ? D3D12_BLEND_DEST_ALPHA     : D3D12_BLEND_DEST_COLOR;
    case 0x0307: return is_alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D12_BLEND_SRC_ALPHA_SAT;
    case 0x8001: return D3D12_BLEND_BLEND_FACTOR;       /* CONSTANT_COLOR   */
    case 0x8002: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 0x8003: return D3D12_BLEND_BLEND_FACTOR;       /* CONSTANT_ALPHA ~ */
    case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
    default:     return D3D12_BLEND_ONE;
    }
}
static u8 gl_blend_op_d3d(u32 e)
{
    switch (e & 0xFFFF) {
    case 0x8007: return D3D12_BLEND_OP_MIN;
    case 0x8008: return D3D12_BLEND_OP_MAX;
    case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
    default:     return D3D12_BLEND_OP_ADD;   /* 0x8006 FUNC_ADD / unset */
    }
}
/* Face culling/winding and complete guest polygon-offset identity. */
static u32 rsx_cull_key(const rsx_state* st)
{
    if (!st) return 0;
    u32 key = st->front_face == 0x0901u ? 4u : 0u;
    if (st->cull_face_enable) {
        key |= 1u;
        if (st->cull_face == 0x0404u || st->cull_face == 0x0408u) key |= 2u;
    }
    return key;
}
/* Preserve both guest float bit patterns in draw, cache and prefetch identity.
 * Only the D3D descriptor conversion rounds units to its integer API field. */
static u64 rsx_polygon_offset_key(const rsx_state* st)
{
    if (!st || !st->poly_offset_fill) return 0;
    u32 factor, units;
    memcpy(&factor, &st->poly_offset_factor, sizeof factor);
    memcpy(&units, &st->poly_offset_units, sizeof units);
    return ((u64)factor << 32) | units;
}
static void rsx_polygon_depth_bias(u64 key, D3D12_RASTERIZER_DESC* rd)
{
    u32 factor_bits = (u32)(key >> 32), units_bits = (u32)key;
    float units;
    memcpy(&rd->SlopeScaledDepthBias, &factor_bits, sizeof factor_bits);
    memcpy(&units, &units_bits, sizeof units);
    const double value = (double)units;
    if (!(value == value)) rd->DepthBias = 0;
    else if (value <= -2147483648.0) rd->DepthBias = (-2147483647 - 1);
    else if (value >= 2147483647.0) rd->DepthBias = 2147483647;
    else rd->DepthBias = (INT)(value + (value < 0 ? -0.5 : 0.5));
    rd->DepthBiasClamp = 0.0f;
}

static u32 rsx_blend_key(const rsx_state* st, int enable)
{
    { static int _bd = -1; if (_bd < 0) _bd = getenv("BLENDDBG") ? 1 : 0;
      if (_bd) { static u32 seen[32]; static int ns=0;
        u32 sk = (enable?0x80000000u:0u) | (st ? (st->blend_sfactor & 0xFFFFu) : 0u);
        int f=0; for (int k2=0;k2<ns;k2++) if (seen[k2]==sk) f=1;
        if (!f && ns<32) { seen[ns++]=sk;
            fprintf(stderr, "[BLEND] enable=%d sfactor=0x%X dfactor=0x%X%c", enable,
                    st?st->blend_sfactor:0, st?st->blend_dfactor:0, 10); } } }
    const u32 enables = rsx_mrt_blend_enables(enable, st ? st->blend_enable_mrt : 0);
    const u32 enable_bits = rsx_mrt_blend_key_bits(enables);
    if (!enables) return 0;
    /* Factors never programmed: keep the legacy straight-alpha behaviour
     * (dbgfont-style text enables blending without setting factors). */
    if (!st || (st->blend_sfactor == 0 && st->blend_dfactor == 0))
        return enable_bits
             | ((u32)D3D12_BLEND_SRC_ALPHA     << 1)
             | ((u32)D3D12_BLEND_INV_SRC_ALPHA << 6)
             | ((u32)D3D12_BLEND_ONE           << 11)
             | ((u32)D3D12_BLEND_INV_SRC_ALPHA << 16)
             | ((u32)D3D12_BLEND_OP_ADD << 21) | ((u32)D3D12_BLEND_OP_ADD << 24);
    return enable_bits
         | ((u32)gl_blend_factor_d3d(st->blend_sfactor,       0) << 1)
         | ((u32)gl_blend_factor_d3d(st->blend_dfactor,       0) << 6)
         | ((u32)gl_blend_factor_d3d(st->blend_sfactor >> 16, 1) << 11)
         | ((u32)gl_blend_factor_d3d(st->blend_dfactor >> 16, 1) << 16)
         | ((u32)gl_blend_op_d3d(st->blend_equation)       << 21)
         | ((u32)gl_blend_op_d3d(st->blend_equation >> 16) << 24);
}

/* Guest comparison function -> D3D12_COMPARISON_FUNC. GCM uses the GL values
 * (RPCS3 gcm_enums.h): NEVER 0x0200 .. ALWAYS 0x0207. D3D12 numbers the same
 * sequence starting at 1, so the GCM low 3 bits + 1 map the whole range. */
static D3D12_COMPARISON_FUNC rsx_cmp_d3d(u32 func)
{
    return (D3D12_COMPARISON_FUNC)((func & 7u) + 1u);
}

/* Guest stencil op -> D3D12_STENCIL_OP. Values per RPCS3 gcm_enums.h: KEEP
 * 0x1E00, ZERO 0x0000, REPLACE 0x1E01, INCRSAT 0x1E02, DECRSAT 0x1E03,
 * INVERT 0x150A, INCR_WRAP 0x8507, DECR_WRAP 0x8508. KEEP and ZERO share low
 * byte 0x00, so switch on the whole value. */
static D3D12_STENCIL_OP rsx_stencil_op_d3d(u32 op)
{
    switch (op) {
    case 0x1E01u: return D3D12_STENCIL_OP_REPLACE;
    case 0x1E02u: return D3D12_STENCIL_OP_INCR_SAT;
    case 0x1E03u: return D3D12_STENCIL_OP_DECR_SAT;
    case 0x150Au: return D3D12_STENCIL_OP_INVERT;
    case 0x8507u: return D3D12_STENCIL_OP_INCR;
    case 0x8508u: return D3D12_STENCIL_OP_DECR;
    case 0x0000u: return D3D12_STENCIL_OP_ZERO;
    case 0x1E00u:
    default:      return D3D12_STENCIL_OP_KEEP;
    }
}

/* Guest depth/stencil state packed into the PSO key, captured at draw time
 * like blend_key. Bit layout (ops stored as their D3D12 enum value, 1..8):
 *   [0]      depth test enable   NV4097_SET_DEPTH_TEST_ENABLE 0x0A74
 *   [1..3]   depth func code     NV4097_SET_DEPTH_FUNC        0x0A6C
 *   [4]      depth write enable  NV4097_SET_DEPTH_MASK        0x0A70
 *   [5]      stencil test enable NV4097_SET_STENCIL_TEST_ENABLE 0x0328
 *   [6..8]   stencil func code   NV4097_SET_STENCIL_FUNC      0x0330
 *   [9..16]  stencil func mask   NV4097_SET_STENCIL_FUNC_MASK 0x0338
 *   [17..20] SFAIL op            NV4097_SET_STENCIL_OP_FAIL   0x033C
 *   [21..24] ZFAIL op            NV4097_SET_STENCIL_OP_ZFAIL  0x0340
 *   [25..28] ZPASS op            NV4097_SET_STENCIL_OP_ZPASS  0x0344
 *   [29..36] stencil write mask  NV4097_SET_STENCIL_MASK      0x032C,
 *            stored inverted (0 = all planes writable, the reset value) and
 *            only while the stencil test is on, so unmasked keys are unchanged
 * The stencil REF (0x0334) is OM state, not PSO state, so it rides in the
 * draw record and reaches OMSetStencilRef at replay. */
#define RSX_DSK_DEPTH_EN   (1ull << 0)
#define RSX_DSK_DEPTH_FUNC (7ull << 1)
#define RSX_DSK_WRITE      (1ull << 4)
#define RSX_DSK_STENCIL_EN (1ull << 5)
#define RSX_DSK_SFUNC      (7ull << 6)
#define RSX_DSK_SMASK      (0xFFull << 9)
#define RSX_DSK_SFAIL      (0xFull << 17)
#define RSX_DSK_SZFAIL     (0xFull << 21)
#define RSX_DSK_SZPASS     (0xFull << 25)
#define RSX_DSK_SWMASK_INV (0xFFull << 29)
static u64 rsx_depth_stencil_key(const rsx_state* st)
{
    u64 k;
    if (!st)
        /* No decoded state yet: the RSX reset state (depth LESS + write on,
         * stencil off -- the rsx_state_init defaults), not the old
         * hardcoded LEQUAL. */
        return RSX_DSK_DEPTH_EN | RSX_DSK_WRITE | (1ull << 1);
    k = st->depth_test_enable ? RSX_DSK_DEPTH_EN : 0;
    k |= (u64)(st->depth_func & 7u) << 1;
    if (st->depth_mask) k |= RSX_DSK_WRITE;
    if (st->stencil_test_enable) k |= RSX_DSK_STENCIL_EN;
    k |= (u64)(st->stencil_func & 7u) << 6;
    k |= (u64)(st->stencil_mask & 0xFFu) << 9;
    k |= (u64)rsx_stencil_op_d3d(st->stencil_op_fail)  << 17;
    k |= (u64)rsx_stencil_op_d3d(st->stencil_op_zfail) << 21;
    k |= (u64)rsx_stencil_op_d3d(st->stencil_op_zpass) << 25;
    if (st->stencil_test_enable)
        k |= (u64)(~st->stencil_write_mask & 0xFFu) << 29;
    return k;
}

/* Bound colour target count for a draw record: 1 (target A) + the contiguous
 * prefix of MRT B/C/D offsets. */
static int dr_num_rts(const D3D12DrawRecord* dr)
{
    int n = 1;
    while (n < 4 && dr->rt_mrt[n - 1]) n++;
    return n;
}

/* (Removed hlsl_replace_all: cube dimensionality is now native via
 * rsx_fp_decompile_buffered_ex's tex_cube_mask; no text rewrite remains.) */

/* Which of a draw's texture units are cube textures, as a 16-bit mask. */
/* A 3D volume unit (RSX_TEX3D=0 restores the old 2D treatment, which read
 * the first w*h texels and sampled .xy). Supported: uncompressed formats,
 * base level, swizzled or linear. MotorStorm's vehicle shadow pass samples a
 * 16x16x16 / 8x8x8 B8 volume with three coordinates (#272); reading it as a
 * 2D image mixed Z slices into the mask and dropped the third coordinate, so
 * the box showed its sides or filled in completely. Compressed (VTC) volumes
 * keep the old path unless RSX_TEX3D_BC=1 (below). */
static int tex3d_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("RSX_TEX3D"); v = !(e && e[0] == '0'); }
    return v;
}
/* RSX_TEX3D_BC=1: block-compressed (DXT1/23/45) volumes take the 3D path too,
 * out of their VTC layout (rsx_texture_decode_volume). Off, they keep the 2D
 * treatment, which samples only the first slice. MotorStorm's boost fire
 * trail (ParticleFire_PS, particleDiffuseMap3D) is a DXT1 volume whose first
 * slices are black, so on the 2D path the flames never show. */
static int tex3d_bc_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("RSX_TEX3D_BC"); v = e && e[0] == '1'; }
    return v;
}
static int tex_unit_volume(const D3D12DrawRecord* dr, int u)
{
    const u32 base = dr->tex[u].fmt & 0x9Fu;
    const int bc = base == 0x86u || base == 0x87u || base == 0x88u;
    return tex3d_on() && dr->tex[u].set && !dr->tex[u].cube && dr->tex[u].depth > 1u &&
           (!bc || tex3d_bc_on());
}
static u32 dr_cube_mask(const D3D12DrawRecord* dr)
{
    /* ON by default (RSX_CUBE_TEX=0 to disable). This was off while the cube path
     * cost 2262 PSO misses per 20 frames and 0.38 fps -- both caused by inline
     * fragment-program constants baking into the shader source. With those
     * constants hoisted into b1 the cube path costs 0 PSO misses, and with the
     * per-face stride fixed (each face is a whole mip pyramid, not one mip-0
     * image) all six faces decode as clean environment art. */
    static int en = -1;
    if (en < 0) { const char* e = getenv("RSX_CUBE_TEX"); en = e ? atoi(e) : 1; }
    u32 m = 0;
    for (int u = 0; u < 16; u++) if (en && dr->tex[u].set && dr->tex[u].cube) m |= 1u << u;
    for (int u = 0; u < 16; u++) if (tex_unit_volume(dr, u)) m |= 1u << (16 + u);
    return m;
}
/* Shader-affecting alpha test state: 0 = none/ALWAYS (no test baked into the
 * HLSL), else func-0x200+1 (NEVER=1 .. GEQUAL=7). The REFERENCE is runtime
 * data and rides b1 fp_alpha.x, so it is not part of this key. */
static u32 dr_alpha_key(const D3D12DrawRecord* dr)
{
    static int off = -1;
    if (off < 0) off = getenv("NO_ALPHATEST") ? 1 : 0;
    if (off || !dr || !((dr->alpha_ctl >> 16) & 1u)) return 0;
    u32 f = (dr->alpha_ctl >> 8) & 0x07u;       /* 0 NEVER .. 7 ALWAYS */
    if (f == 7u) return 0;
    return f + 1u;
}

/* Which units are addressed in texel space (fmt bit 0x40) and their dims,
 * for rsx_fp_apply_unnorm_scale and its PSO key. Cube units are excluded:
 * they are sampled by direction, never scaled. */
static u32 dr_unnorm(const D3D12DrawRecord* dr, u32 dim[16][2])
{
    u32 m = 0;
    if (!dr) return 0;
    for (int u = 0; u < 16; u++)
        if (dr->tex[u].set && (dr->tex[u].fmt & 0x40u) && !dr->tex[u].cube &&
            dr->tex[u].w && dr->tex[u].h) {
            m |= 1u << u;
            dim[u][0] = dr->tex[u].w; dim[u][1] = dr->tex[u].h;
        }
    return m;
}
static int s_batch_color_slots[RSX_DRAWS_LIMIT][4];
/* The colour-target format a PSO for this draw must declare: the ACTUAL
 * resource the draw binds when it targets an offscreen surface (the pool may
 * have substituted a format -- RT_FORCE_RGBA8 -- and a PSO whose RTVFormats
 * disagree with the bound RT fails every draw: IQ id613), else the display
 * format. */
static DXGI_FORMAT dr_rt_dxgi(const D3D12DrawRecord* dr)
{
    int slot = s_batch_color_slots[dr - s_d3d.draws][0];
    return slot >= 0 ? (DXGI_FORMAT)s_d3d.off_rt[slot].dxgi : DXGI_FORMAT_R8G8B8A8_UNORM;
}
/* Guest-FP PSO cache match/insert in one place, so the compare list and the
 * stored key cannot drift apart. vs_idx is deliberately NOT part of the key:
 * it is frame-transient storage (see VPVSEntry) while vs_hash is the stable
 * semantic identity of the vertex program -- the same program re-lands in a
 * different slot after an unreferenced eviction and must not miss. */
/* The fields of one lookup key. The match, the hash and the store lookup take
 * the same list, so the three cannot drift apart. */
#define VP_FP_KEY_PARAMS u32 fp_addr, u32 vs_hash, u32 blend, int nrt, u32 rtfmt, int exp32, \
                         u64 ucode_hash, u32 cmask, u32 cull, u64 bias_key, u32 alpha_key, \
                         u32 unnorm_key, u32 cube_mask, u64 ds_key, u64 alias_key, u64 native_depth_key
static int vp_fp_entry_matches(const VPFPEntry* q, VP_FP_KEY_PARAMS)
{
    return q->fp_addr == fp_addr && q->vs_hash == vs_hash &&
           q->gen == s_d3d.vp_gen && q->blend == blend && q->nrt == nrt &&
           q->rtfmt == rtfmt && q->exp32 == exp32 &&
           q->ucode_hash == ucode_hash && q->cmask == cmask && q->cull == cull && q->bias_key == bias_key &&
           q->alpha_key == alpha_key && q->unnorm_key == unnorm_key && q->alias_key == alias_key &&
           q->cube_mask == cube_mask && q->ds_key == ds_key &&
           q->native_depth_key == native_depth_key;
}

/* Bucket of a lookup key: every field vp_fp_entry_matches compares, each with
 * its own odd factor, so equal values in two fields do not cancel. The bucket
 * only pre-checks: a collision, a replaced entry or a changed field list sends
 * the lookup to the scan. */
#define VP_FP_INDEX_SIZE 4096u   /* one bucket per entry at VP_FP_CACHE_LIMIT */
static u32 s_vp_fp_index[VP_FP_INDEX_SIZE];   /* entry index + 1, 0 = none */
static u32 vp_fp_key_hash(VP_FP_KEY_PARAMS)
{
    u64 h = (u64)fp_addr * 0x9E3779B1u ^ (u64)vs_hash * 0x85EBCA77u ^ (u64)s_d3d.vp_gen * 0xC2B2AE3Du ^
            (u64)blend * 0x27D4EB2Fu ^ (u64)(u32)nrt * 0x165667B1u ^ (u64)rtfmt * 0x8CBBAE3Du ^
            (u64)(u32)exp32 * 0x6C8E9CF5u ^ ucode_hash * 0x9E3779B97F4A7C15ull ^ (u64)cmask * 0xC2B2AE3D27D4EB4Full ^
            (u64)cull * 0x165667B19E3779F9ull ^ bias_key * 0x27D4EB2F165667C5ull ^ (u64)alpha_key * 0x85EBCA6Bu ^
            (u64)unnorm_key * 0xC2B2AE3C9E3779B9u ^ (u64)cube_mask * 0x27D4EB2A165667C5ull ^ ds_key * 0x9E3779B17F4A7C15ull ^
            alias_key * 0xBF58476D1CE4E5B9ull ^ native_depth_key * 0x94D049BB133111EBull;
    h ^= h >> 31; h *= 0xBF58476D1CE4E5B9ull;
    return (u32)(h ^ (h >> 32));
}
#define VP_FP_BUCKET(...) (vp_fp_key_hash(__VA_ARGS__) & (VP_FP_INDEX_SIZE - 1u))

/* Index of the first store entry that matches the key, -1 when none does. The
 * bucket answers only after the same match the scan makes, and a miss runs the
 * scan, which puts the entry it finds into the bucket. A replaced entry (FIFO
 * at the cap), a cleared store and a collision cost a scan, never a wrong
 * pipeline. */
static int vp_fp_store_find(VP_FP_KEY_PARAMS)
{
    const u32 bucket = VP_FP_BUCKET(fp_addr, vs_hash, blend, nrt, rtfmt, exp32, ucode_hash, cmask, cull,
                                    bias_key, alpha_key, unnorm_key, cube_mask, ds_key, alias_key, native_depth_key);
    const u32 cand = s_vp_fp_index[bucket];
    if (cand && cand <= s_d3d.vp_fp_store.count) {
        const VPFPEntry* q = &s_d3d.vp_fp[cand - 1u];
        if (q->fp_addr == fp_addr &&
            vp_fp_entry_matches(q, fp_addr, vs_hash, blend, nrt, rtfmt, exp32, ucode_hash, cmask, cull,
                                bias_key, alpha_key, unnorm_key, cube_mask, ds_key, alias_key, native_depth_key))
            return (int)(cand - 1u);
    }
    for (int i = 0; i < (int)s_d3d.vp_fp_store.count; i++)
        if (s_d3d.vp_fp[i].fp_addr == fp_addr &&
            vp_fp_entry_matches(&s_d3d.vp_fp[i], fp_addr, vs_hash, blend, nrt, rtfmt, exp32, ucode_hash, cmask, cull,
                                bias_key, alpha_key, unnorm_key, cube_mask, ds_key, alias_key, native_depth_key)) {
            s_vp_fp_index[bucket] = (u32)i + 1u;
            return i;
        }
    return -1;
}

static VPFPEntry* vp_fp_cache_acquire(void)
{
    int replaced;
    VPFPEntry* entry = (VPFPEntry*)rsx_pipeline_cache_acquire(&s_d3d.vp_fp_store,
        sizeof(VPFPEntry), VP_FP_CACHE_INITIAL, VP_FP_CACHE_LIMIT, &replaced);
    if (!entry) {
        fprintf(stderr, "[RSXPSO] Pipeline cache allocation/state failure\n");
        abort();
    }
    s_d3d.vp_fp = (VPFPEntry*)s_d3d.vp_fp_store.data;
    if (replaced && entry->pso) entry->pso->lpVtbl->Release(entry->pso);
    return entry;
}
static void vp_fp_cache_put(const VPFPEntry* e)
{
    uint64_t pso_mark = rsx_pso_trace_mark();
    VPFPEntry* slot = vp_fp_cache_acquire();
    *slot = *e;
    rsx_pso_trace_add(RSX_PSO_STAGE_PUBLISH, pso_mark);
    s_vp_fp_index[VP_FP_BUCKET(e->fp_addr, e->vs_hash, e->blend, e->nrt, e->rtfmt, e->exp32, e->ucode_hash,
                               e->cmask, e->cull, e->bias_key, e->alpha_key, e->unnorm_key, e->cube_mask,
                               e->ds_key, e->alias_key, e->native_depth_key)] = (u32)(slot - s_d3d.vp_fp) + 1u;
}
static void vp_fp_store_put(const VPFPEntry* e)
{
    if (s_d3d.vp_fp_store.count >= VP_FP_CACHE_LIMIT) s_vp_fp_evictions++;
    vp_fp_cache_put(e);
}


/* Build (or fetch) the guest-FP PSO for one draw key.
 *   fp_ctrl    -- raw NV4097_SET_SHADER_CONTROL word (export file select)
 *   alpha_key  -- 0 = no alpha test baked in, else CELL_GCM func-0x200+1
 *                 (NEVER=1 .. GEQUAL=7); ALWAYS is folded to 0 (no-op).
 *                 The REFERENCE is not a compile key: it rides b1 fp_alpha.x.
 *   unnorm_mask/dim -- units addressed in texel space; the 1/w,1/h factors
 *                 are patched into the HLSL Sample sites, so mask+dims are
 *                 compile identity (folded to unnorm_key).
 *   out_fpc_n  -- optional: receives the fp_constants[N] count this PSO's
 *                 cbuffer declares, for the replay-side layout check.
 * Failures are cached as negative entries (pso == NULL): deterministic
 * failures re-decompiled every draw cost ~30 ms/frame. */
/* Build-time constants of the last vp_get_fp_pso result (file-static: the
 * render path is single-threaded, like every other static cache here). */
static u32 s_pso_k[VP_FPCB_MAX_CONSTS][4];
static u32 s_pso_k_n;
/* Sampled-unit mask of the last vp_get_fp_pso result (0 when it returned NULL). */
static u32 s_pso_sampler_mask;
static ID3D12PipelineState* s_pso_last_pso;
static int s_pso_resolved;
/* Defined with the sampler tables; vp_get_fp_pso records each compiled mask. */
static void guest_sampler_note_mask(u64 ucode_hash, u32 mask);
/* ---- Content-addressed FP-ucode snapshots -------------------------------
 * The guest recycles ONE fp-ucode address for several programs per frame
 * (rewrites the window between passes). Hashing/decompiling the bytes lazily
 * -- at PSO lookup or at the b1 record -- can read the NEXT program's bytes:
 * the PSO compiles as the wrong program or with zero constants and the draws
 * render black. d3d12_set_shader() (the SET_SHADER_PROGRAM dirty flush right
 * before the first draw that uses the program) snapshots the bytes while the
 * guest still holds them; every later use -- structural hash (PSO identity),
 * decompile source, inline-CONST collection -- reads the snapshot.
 * Ring buffer: 512 concurrent live programs; verified direct-mapped index by
 * resolved offset. Render path is single-threaded like the other caches. */
#define VP_FPSNAP_MAX 512
/* Upper bound on one fragment program (instructions plus inline-CONST
 * slots, 16 bytes each). MotorStorm's deformable-mud terrain programs are
 * 4112..4384 bytes; at the old 4096 bound their END was never found, the
 * structural hash came back 0 and every such draw silently fell back to
 * the startup pipeline (pass-through VS, w=0), so near mud patches never
 * rasterized and the depth pre-pass left stale colour ("mud slabs"). */
#define VP_FP_UCODE_MAX 16384u
/* units: rsx_fp_texture_units of bytes. The mask depends on the instruction
 * words only, so a snapshot of the same structure keeps it. */
typedef struct { u32 off; u32 size; u64 hash; u32 used_batch; u32 units; u8 bytes[VP_FP_UCODE_MAX]; } VPFP_snap;
static VPFP_snap s_fp_snap[VP_FPSNAP_MAX];   /* 8 MB */
static u32 s_fp_snap_head;                   /* ring cursor */
static u32 s_fp_snap_batch = 1u;             /* incremented when render_frame clears the batch */
static u32 s_fp_snap_cur[4096];              /* 2048 x 2-way: vp_fp_snap_bucket(off) -> idx+1 */

static inline u32 vp_fp_snap_bucket(u32 off)
{
    return (((off >> 4) * 2654435761u) >> 21) << 1;
}

static inline u32 vp_fp_snap_cur_find(u32 off)
{
    const u32 b = vp_fp_snap_bucket(off);
    for (u32 w = 0; w < 2u; ++w) {
        const u32 cur = s_fp_snap_cur[b + w];
        if (cur && cur <= VP_FPSNAP_MAX &&
            s_fp_snap[cur - 1].off == off && s_fp_snap[cur - 1].hash)
            return cur;
    }
    return 0;
}

static inline void vp_fp_snap_cur_put(u32 off, u32 slot)
{
    const u32 b = vp_fp_snap_bucket(off);
    for (u32 w = 0; w < 2u; ++w) {
        const u32 cur = s_fp_snap_cur[b + w];
        if (cur && cur <= VP_FPSNAP_MAX && s_fp_snap[cur - 1].off == off) {
            if (w == 1u) s_fp_snap_cur[b + 1u] = s_fp_snap_cur[b];
            s_fp_snap_cur[b] = slot;
            return;
        }
    }
    s_fp_snap_cur[b + 1u] = s_fp_snap_cur[b];
    s_fp_snap_cur[b] = slot;
}

static inline int vp_fp_snap_is_cur(u32 idx)
{
    const u32 b = vp_fp_snap_bucket(s_fp_snap[idx].off);
    const u32 slot = idx + 1u;
    return s_fp_snap_cur[b] == slot || s_fp_snap_cur[b + 1u] == slot;
}

/* Inline constants of each snapshot slot, collected by the first draw of the slot. */
#define RSX_FP_CONST_CACHE_MAX_CONSTS VP_FPCB_MAX_CONSTS
#include "rsx_fp_const_cache.h"
static rsx_fp_const_cache s_fp_const_cache[VP_FPSNAP_MAX];   /* 1.1 MB */

static u32 vp_fp_snap_take(u32 off)
{
    extern uint8_t* vm_base;
    if (!vm_base || off == 0xFFFFFFFFu) return 0;
    const u8* src = vm_base + off;
    /* Reuse an already verified snapshot when guest bytes at `off` are
     * unchanged: switching back to a resident FP avoids re-walking, rehashing,
     * ring churn, and invalidating s_fp_const_cache. */
    const u32 cur = vp_fp_snap_cur_find(off);
    VPFP_snap* prev_s = cur ? &s_fp_snap[cur - 1] : NULL;
    if (prev_s && prev_s->size > 0 && prev_s->size <= VP_FP_UCODE_MAX &&
        rsx_bytes_equal(src, prev_s->bytes, prev_s->size)) {
        prev_s->used_batch = s_fp_snap_batch;
        return cur;
    }
    u32 size = rsx_fp_program_size(src, VP_FP_UCODE_MAX);
    if (!size) return 0;                     /* malformed: fall back live */
    /* Identity and extent come from one stable copy of the bytes, in one
     * walk, so every later use can trust them without rehashing. A guest
     * rewrite racing the copy that changes the extent takes no slot. When
     * only inline constants changed from prev_s, matching every instruction
     * word reuses prev_s->hash without re-running byte-serial FNV-1a. */
    static u8 copy[VP_FP_UCODE_MAX];         /* render path is single-threaded */
    memcpy(copy, src, size);
    u32 copied = 0, units = 0;
    u64 h = 0;
    if (prev_s && prev_s->size == size && rsx_fp_same_structure(copy, prev_s->bytes, size)) {
        h = prev_s->hash;
        units = prev_s->units;
        copied = size;
    } else {
        h = rsx_fp_structural_hash_sized(copy, size, 0, &copied);
        units = rsx_fp_texture_units(copy, size);
    }
    if (!h || copied != size) return 0;      /* malformed: fall back live */
    /* Prefer an empty slot or a dead slot from an earlier batch (no longer in
     * s_fp_snap_cur) so transient constant patches do not evict resident programs. */
    u32 idx = s_fp_snap_head;
    int found = 0;
    for (u32 k = 0; k < VP_FPSNAP_MAX; ++k) {
        const u32 j = (s_fp_snap_head + k) % VP_FPSNAP_MAX;
        const VPFP_snap* cand = &s_fp_snap[j];
        if (!cand->hash || (cand->used_batch != s_fp_snap_batch && !vp_fp_snap_is_cur(j))) {
            idx = j; found = 1; break;
        }
    }
    if (!found) {
        for (u32 k = 0; k < VP_FPSNAP_MAX; ++k) {
            const u32 j = (s_fp_snap_head + k) % VP_FPSNAP_MAX;
            if (!vp_fp_snap_is_cur(j)) { idx = j; break; }
        }
    }
    s_fp_snap_head = (idx + 1u) % VP_FPSNAP_MAX;
    VPFP_snap* s = &s_fp_snap[idx];
    /* Bytes past a slot's program stay zero: only the tail the previous,
     * longer occupant left behind needs clearing, not all 4 KiB. */
    const u32 previous = s->size <= sizeof(s->bytes) ? s->size : (u32)sizeof(s->bytes);
    s->off = off; s->size = size; s->hash = h; s->used_batch = s_fp_snap_batch;
    s->units = units;
    memcpy(s->bytes, copy, size);
    if (previous > size) memset(s->bytes + size, 0, previous - size);
    rsx_fp_const_cache_reset(&s_fp_const_cache[idx]);   /* the slot holds a new program */
    vp_fp_snap_cur_put(off, idx + 1u);
    return idx + 1u;
}

/* Last mismatch of vp_fp_snap_for: live bytes, snapshot identity and verdict
 * (rsx_fp_snapshot.h). One guest address serves several programs per frame;
 * the byte compare stays the guard, the structural walk runs for new bytes. */
static u8 s_fp_snap_memo_bytes[VP_FP_UCODE_MAX];
static rsx_fp_snapshot_memo s_fp_snap_memo = { NULL, 0, 0, 0, s_fp_snap_memo_bytes };
/* Snapshot serving a draw of `prog`: the SET-time bytes when the window has
 * structurally moved on (address recycled), refreshed bytes when only the
 * inline constants were edited in place, or a fresh record-time read when no
 * SET snapshot exists. Returns snapshot idx+1, 0 = use live memory. */
static u32 vp_fp_snap_for(u32 prog)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    if (!prog || !vm_base) return 0;
    u32 off = cellGcmResolveLocated((prog & 0x3u) == 1, prog & ~0x3u);
    if (off == 0xFFFFFFFFu) return 0;
    const u32 cur = vp_fp_snap_cur_find(off);
    if (cur) {
        VPFP_snap* s = &s_fp_snap[cur - 1];
        const u8* win = vm_base + off;
        int action = rsx_fp_snapshot_check(win, s->bytes, s->size, VP_FP_UCODE_MAX, s->hash, &s_fp_snap_memo);
        if (action == RSX_FP_SNAPSHOT_INVALID) {
            fprintf(stderr, "[FP_SNAPSHOT_ERROR] invalid admitted snapshot metadata\n");
            abort();
        }
        if (action == RSX_FP_SNAPSHOT_REFRESH) return vp_fp_snap_take(off);
        s->used_batch = s_fp_snap_batch;
        return cur;
    }
    return vp_fp_snap_take(off);
}

/* Snapshot a record/PSO must use for `snap` (idx+1) at resolved offset
 * `off`; NULL when it does not verify (recycled ring slot). Its hash and size
 * were taken from exactly its bytes. */
static const VPFP_snap* vp_fp_snap_entry(u32 snap, u32 off)
{
    if (snap && snap <= VP_FPSNAP_MAX && s_fp_snap[snap - 1].off == off
        && s_fp_snap[snap - 1].hash)
        return &s_fp_snap[snap - 1];
    return NULL;
}

/* Bytes of snapshot `snap` (idx+1) at resolved offset `off`; NULL when it does
 * not verify. Used by rsx_d3d12_native_depth.inc. */
static const u8* vp_fp_snap_bytes(u32 snap, u32 off)
{
    const VPFP_snap* s = vp_fp_snap_entry(snap, off);
    return s ? s->bytes : NULL;
}

static ID3D12PipelineState* vp_get_fp_pso(int vs_idx, u32 fp_addr, u32 blend, int nrt,
                                          DXGI_FORMAT rtfmt, u32 fp_ctrl, u32 alpha_key,
                                          u32 unnorm_mask, const u32 (*unnorm_dim)[2],
                                          u32 cmask, u32 cull, u64 bias_key, u32 cube_mask, u64 ds_key,
                                          u32 snap_idx, u16* out_fpc_n, const D3D12DrawRecord* dr)
{
    s_pso_sampler_mask = 0;
    /* PSO stage trace (RSX_PSO_STAGE_TRACE=1); NULL, so every hook is one
     * compare, when the switch is off. */
    rsx_pso_trace_lookup* pso_trace = rsx_pso_trace_begin(shader_prefetch_active != 0);
    s_pso_last_pso = NULL;
    s_pso_resolved = 0;
    u32 alias_mask = 0, alias_remap[16] = {0};
    for (unsigned u = 0; u < sizeof dr->tex / sizeof dr->tex[0]; ++u) {
        int rt = dr->tex_rt[u];
        if (rt >= 0 && dr->tex[u].set && !(cube_mask & ((1u << u) | (1u << (16u + u)))) &&
            rsx_texture_alias_xy16(dr->tex[u].fmt,
                s_d3d.off_rt[rt].dxgi == DXGI_FORMAT_R8G8B8A8_UNORM)) {
            alias_mask |= 1u << u; alias_remap[u] = dr->tex[u].ctrl1;
        }
    }
    u64 alias_key = rsx_texture_alias_key(alias_mask, alias_remap, 1u);
    const u64 native_depth_key = dr->depth_sample_mask ? rsx_depth_sample_key(dr->depth_view) : 0;
    if (nrt < 1) nrt = 1; if (nrt > 4) nrt = 4;
    if (rtfmt == 0) rtfmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    extern uint8_t* vm_base;
    if (!fp_addr || !vm_base) { s_pso_resolved = 1; return NULL; }
    { static int _off=-1; if(_off<0)_off=getenv("FP_OFF")?1:0; if(_off) { s_pso_resolved = 1; return NULL; } }
    /* Resolve the VS: the draw's cached per-VP blob, else the primary. */
    ID3DBlob* vsb = NULL; u32 vs_hash = 0;
    if (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n) {
        vsb = s_d3d.vp_vs[vs_idx].vs; vs_hash = s_d3d.vp_vs[vs_idx].hash;
    }
    if (!vsb) { vsb = s_d3d.vp_vs_blob; vs_idx = -1; }
    if (!vsb) { s_pso_resolved = 1; return NULL; }

    /* SET_SHADER_PROGRAM low bits = location+1 (same as textures): 1 = LOCAL
     * (VRAM), 2 = MAIN (gcm/cube emits 0x00B90001 for its VRAM-resident FP). */
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    u32 off = cellGcmResolveLocated((fp_addr & 0x3u) == 1, fp_addr & ~0x3u);
    if (off == 0xFFFFFFFFu) { s_pso_resolved = 1; return NULL; }

    /* Program bytes: the record's snapshot when it verifies (the bytes that
     * were resident when the guest BOUND this program -- the address may have
     * been recycled since), else a live read (legacy/no-snapshot path). */
    const VPFP_snap* snap = vp_fp_snap_entry(snap_idx, off);
    const u8* uc = snap ? snap->bytes : vm_base + off;

    /* PSO identity: the structural hash covers instruction words and SKIPS
     * inline-CONST payloads -- with constants hoisted into the per-draw b1
     * snapshot the compiled shader is invariant under constant edits, and
     * hashing them moved the key every draw. A structural rewrite at the same
     * address still misses and recompiles, as it must. Hashing the SNAPSHOT
     * keeps the identity stable from bind to replay even when the guest
     * overwrites the ucode window mid-frame. */
    /* A verified snapshot already carries the hash and extent of its own
     * bytes (taken in one walk); only a live read is hashed here. */
    u32 usize = snap ? snap->size : 0;
    u64 uhash = snap ? snap->hash : rsx_fp_structural_hash_sized(uc, VP_FP_UCODE_MAX, 0, &usize);
    if (uhash == 0) { s_pso_resolved = 1; return NULL; }                    /* malformed ucode */
    s_perf_pso_hashbytes += (int)usize;
    int exp32 = (fp_ctrl & 0x40u) ? 1 : 0;
    /* Fold the unnormalized-scale state (mask + per-unit dims) into the key. */
    u32 unnorm_key = 0;
    if (unnorm_mask) {
        u64 h = 1469598103934665603ull;
        for (int _u = 0; _u < 16; _u++) if (unnorm_mask & (1u << _u)) {
            h ^= unnorm_dim ? unnorm_dim[_u][0] : 0; h *= 1099511628211ull;
            h ^= unnorm_dim ? unnorm_dim[_u][1] : 0; h *= 1099511628211ull;
        }
        unnorm_key = (u32)(h ^ (h >> 32)) | 1u;     /* never 0 when masked */
    }

    s_perf_pso_calls++;
    if (phase_on()) s_phase.pso_calls++;
    const int hit = vp_fp_store_find(fp_addr, vs_hash, blend, nrt, (u32)rtfmt, exp32, uhash, cmask, cull, bias_key,
                                     alpha_key, unnorm_key, cube_mask, ds_key, alias_key, native_depth_key);
    if (hit >= 0) {
        const VPFPEntry* e = &s_d3d.vp_fp[hit];
        rsx_pso_trace_warm(pso_trace, e->pso == NULL);
        if (out_fpc_n) *out_fpc_n = e->fpc_n;
        s_pso_sampler_mask = e->pso ? e->sampler_mask : 0;
        /* Publish this entry's build-time constants for the serve
         * fallback (see vp_serve_pso_consts): the guest may recycle the
         * ucode address after the build, so records can no longer
         * re-collect what the compiled shader expects. */
        if (e->pso && e->fpc_n <= VP_FPCB_MAX_CONSTS && dr->fp_const_n != (u32)e->fpc_n) {
            s_pso_k_n = e->fpc_n;
            memcpy(s_pso_k, e->k, (size_t)s_pso_k_n * 16u);
        } else {
            s_pso_k_n = 0;
        }
        s_pso_last_pso = e->pso;
        s_pso_resolved = 1;
        return e->pso;   /* may be NULL: negative entry */
    }
    if(shader_prefetch_active){
        struct {u32 address,control,cube,alpha,unnorm,mask,cull,blend,alias_mask;int nrt;u32 format;u64 depth,alias,bias;u32 dims[16][2],remap[16];} recipe;
        memset(&recipe,0,sizeof(recipe));recipe.address=fp_addr;recipe.control=fp_ctrl;recipe.cube=cube_mask;
        recipe.alpha=alpha_key;recipe.unnorm=unnorm_mask;recipe.mask=cmask;recipe.cull=cull;recipe.blend=blend;recipe.bias=bias_key;
        recipe.nrt=nrt;recipe.format=(u32)rtfmt;recipe.depth=ds_key;recipe.alias=alias_key;recipe.alias_mask=alias_mask;
        for(unsigned u=0;u<16;u++)if((unnorm_mask&(1u<<u)) && unnorm_dim){recipe.dims[u][0]=unnorm_dim[u][0];recipe.dims[u][1]=unnorm_dim[u][1];}
        memcpy(recipe.remap,alias_remap,sizeof(alias_remap));
        unsigned char program[VP_FP_UCODE_MAX];u32 bytes=rsx_fp_canonical_program(uc,VP_FP_UCODE_MAX,program,sizeof(program));
        if(bytes && shader_prefetch_duplicate(&recipe,sizeof(recipe),program,bytes)){
            if (pso_trace) {
                u64 pso_identity[16] = { fp_addr, vs_hash, blend, (u64)nrt, (u64)rtfmt, (u64)exp32, uhash,
                                         cmask, cull, bias_key, alpha_key, unnorm_key, cube_mask, ds_key,
                                         alias_key, native_depth_key };
                rsx_pso_trace_name(pso_trace, pso_identity, 16);
            }
            rsx_pso_trace_finish(pso_trace, RSX_PSO_HIT_DUP); return NULL; }
    }
    s_perf_pso_miss++;      /* falls through to a full decompile + D3DCompile */
    /* PSOMISSDBG=1: on a miss, name the key field that differs from an existing
     * entry for the same program. "the cache misses" is not actionable; "it
     * misses on ucode_hash" is. */
    { static int md = -1;
      if (md < 0) { const char* e = getenv("PSOMISSDBG"); md = e ? atoi(e) : 0; }
      if (md) { static int n = 0;
        for (int i = 0; i < (int)s_d3d.vp_fp_store.count && n < 12; i++) {
            VPFPEntry* q = &s_d3d.vp_fp[i];
            if (q->fp_addr != fp_addr) continue;
            n++;
            fprintf(stderr, "[PSOMISS] fp=0x%X differs:%s%s%s%s%s%s%s%s%s%s%s%s%s%c", fp_addr,
                    q->vs_hash != vs_hash      ? " vs_hash"    : "",
                    q->gen != s_d3d.vp_gen     ? " gen"        : "",
                    q->blend != blend          ? " blend"      : "",
                    q->nrt != nrt              ? " nrt"        : "",
                    q->rtfmt != (u32)rtfmt     ? " rtfmt"      : "",
                    q->exp32 != exp32          ? " exp32"      : "",
                    q->ucode_hash != uhash     ? " ucode_hash" : "",
                    q->cmask != cmask          ? " cmask"      : "",
                    q->cull != cull            ? " cull"       : "",
                    q->alpha_key != alpha_key  ? " alpha_key"  : "",
                    q->unnorm_key != unnorm_key? " unnorm_key" : "",
                    q->cube_mask != cube_mask  ? " cube_mask"  : "",
                    q->ds_key != ds_key        ? " ds_key"     : "", 10);
            break;
        } } }
    /* CUBEKEYDBG=1: which (program, cube mask) pairs are being compiled. If one
     * program shows several masks, the mask is unstable and is the reason the
     * pipeline cache thrashes with cube support on. */
    { static int ck = -1;
      if (ck < 0) { const char* e = getenv("CUBEKEYDBG"); ck = e ? atoi(e) : 0; }
      if (ck) { static u32 seen[64][2]; static int ns = 0; int known = 0;
        for (int i = 0; i < ns; i++)
            if (seen[i][0] == fp_addr && seen[i][1] == cube_mask) known = 1;
        if (!known && ns < 64) { seen[ns][0] = fp_addr; seen[ns][1] = cube_mask; ns++;
            fprintf(stderr, "[CUBEKEY] fp=0x%X cube_mask=0x%X (distinct pairs=%d)%c",
                    fp_addr, cube_mask, ns, 10); } } }
    /* Everything a negative entry needs; filled further on success. */
    VPFPEntry key = {0};
    key.fp_addr = fp_addr; key.vs_idx = vs_idx; key.vs_hash = vs_hash;
    key.gen = s_d3d.vp_gen; key.blend = blend; key.nrt = nrt;
    key.rtfmt = (u32)rtfmt; key.exp32 = exp32; key.ucode_hash = uhash;
    key.cmask = cmask; key.cull = cull; key.bias_key = bias_key; key.alpha_key = alpha_key;
    key.unnorm_key = unnorm_key; key.cube_mask = cube_mask; key.ds_key = ds_key;
    key.alias_key = alias_key;
    key.native_depth_key = native_depth_key;
    key.pso = NULL;
    /* The trace names this key by a sequential index over the match fields. */
    if (pso_trace) {
        u64 pso_identity[16] = { fp_addr, vs_hash, blend, (u64)nrt, (u64)rtfmt, (u64)exp32, uhash,
                                 cmask, cull, bias_key, alpha_key, unnorm_key, cube_mask, ds_key,
                                 alias_key, native_depth_key };
        rsx_pso_trace_miss(pso_trace, pso_identity, 16);
    }

    /* Register-alias writes can expand a short FP beyond 32 KiB of HLSL. */
    static char hlsl[262144];
    /* SET_SHADER_CONTROL word captured per draw, passed verbatim: bit 0x40
     * selects the 32-bit export file (r0/r2/r3/r4) instead of the half
     * registers. The rsx state initializes the register to 32-bit exports, so
     * a zero word is a genuine guest request for fp16, not unknown state. */
    u32 fpc_n = 0;
    static rsx_fp_constant_block fblk; /* 32 KB scratch; single-threaded build */
    int n = native_depth_key
        ? rsx_fp_decompile_buffered_native_depth(uc, VP_FP_UCODE_MAX, fp_ctrl, cube_mask, dr->depth_view,
                                                 hlsl, sizeof(hlsl), &fpc_n, &fblk)
        : rsx_fp_decompile_buffered_ex(uc, VP_FP_UCODE_MAX, fp_ctrl, cube_mask,
                                       hlsl, sizeof(hlsl), &fpc_n, &fblk);
    if (n <= 0) { static int _e=0; if(_e++<16) printf("[FP] decompile fail (fp=0x%08X)\n", fp_addr);
        if(!shader_prefetch_active){ vp_fp_store_put(&key); s_pso_resolved = 1; } rsx_pso_trace_fail(pso_trace); return NULL; }
    /* The emitted cbuffer is fp_constants[fpc_n] + fp_alpha; it must fit the
     * per-draw b1 slot or replay would read into the next draw's constants.
     * Refuse (loudly, once per program) rather than clip or alias. */
    if (fpc_n > VP_FPCB_MAX_CONSTS) {
        static u32 seen[8]; static int ns = 0; int known = 0;
        for (int i = 0; i < ns; i++) if (seen[i] == fp_addr) known = 1;
        if (!known && ns < 8) { seen[ns++] = fp_addr;
            printf("[FP] PSO refused (fp=0x%08X): %u inline constants exceed the"
                   " b1 slot (%u max); draw falls back to the primary PS\n",
                   fp_addr, fpc_n, (u32)VP_FPCB_MAX_CONSTS); }
        if(!shader_prefetch_active){ vp_fp_store_put(&key); s_pso_resolved = 1; } rsx_pso_trace_fail(pso_trace); return NULL;
    }
    /* FP_LIST=1: every program the title actually compiles, with its size. A
     * fragment program that hangs the GPU shows up here as an implausible
     * instruction count long before it shows up as a TDR. */
    { static int fl = -1; if (fl < 0) fl = getenv("FP_LIST") ? 1 : 0;
      if (fl) fprintf(stderr, "[FPLIST] fp=0x%08X instrs=%d hlsl=%u bytes%c",
                      fp_addr, n, (unsigned)strlen(hlsl), 10); }
    /* A program that hit an unhandled opcode or malformed flow control
     * still compiles: the instruction emits nothing, its consumers read
     * zeros, and the draw renders solid black. The TODO marker the
     * decompiler leaves in the HLSL is the only trace -- say it here, once
     * per program, so a silent-black shader is convicted by the log. */
    if (strstr(hlsl, "TODO:")) {
        static u32 seen[16]; static int ns = 0; int known = 0;
        for (int i = 0; i < ns; i++) if (seen[i] == fp_addr) known = 1;
        if (!known && ns < 16) { seen[ns++] = fp_addr;
            fprintf(stderr, "[FP] incomplete decode (fp=0x%08X): unhandled"
                    " opcode or flow control -- output undefined%c",
                    fp_addr, 10); }
    }
    if (rsx_env_once("FP_DUMP")) { static int _d=0; if (_d++ < 4) {
        FILE* f = fopen("fp_dump.hlsl", _d==1 ? "w" : "a");
        if (f) {
            const u8* uc = vm_base + off;
            fprintf(f, "/* fp_addr=0x%08X vmoff=0x%08X raw:", fp_addr, off);
            for (int _b = 0; _b < 32; _b++) fprintf(f, " %02X", uc[_b]);
            fprintf(f, " */\n%s\n", hlsl); fclose(f);
        } } }

    /* FP_PICK=<hex fp_addr>: write just that program, whatever order it compiles
     * in. fp_dump.hlsl keeps only the first four, same trap as vp2_dump.hlsl. */
    { static const char* fpk = (const char*)1; static u32 wantf = 0; static int done = 0;
      if (fpk == (const char*)1) { fpk = getenv("FP_PICK");
                                   wantf = fpk ? (u32)strtoul(fpk, NULL, 16) : 0; }
      if (wantf && !done && fp_addr == wantf) { done = 1;
          FILE* f = fopen("duck_fp.hlsl", "w");
          if (f) { fprintf(f, "/* fp_addr=0x%08X ctrl=0x%X vs=%d cube=0x%X unnorm=0x%X alpha=%u, %d instrs */%s",
                           fp_addr, fp_ctrl, vs_idx, cube_mask, unnorm_mask, alpha_key, n, hlsl);
                   fclose(f); }
          u32 size = rsx_fp_program_size(vm_base + off, VP_FP_UCODE_MAX);
          f = fopen("duck_fp.bin", "wb");
          if (f) { if (size) fwrite(vm_base + off, 1, size, f); fclose(f); }
          fprintf(stderr, "[DUCKFP] wrote duck_fp.hlsl (fp=0x%08X, %d instrs)%c",
                  fp_addr, n, 10);
      } }

    /* Alpha test: NV4097's fixed-function test does not exist in D3D12, so it
     * is baked into the shader as a discard, comparing against fp_alpha.x
     * (filled per draw in b1 -- the REFERENCE can animate without a rebuild).
     * ALWAYS and disabled fold to the same no-test shader (alpha_key 0). */
    if (alpha_key) {
        u32 func = 0x200u + (alpha_key - 1u);
        if (rsx_fp_apply_alpha_test_buffered(hlsl, sizeof(hlsl), func) < 0) {
            static int _ea=0; if(_ea++<16)
                printf("[FP] alpha-test patch fail (fp=0x%08X, func=0x%X)\n", fp_addr, func);
            if(!shader_prefetch_active){ vp_fp_store_put(&key); s_pso_resolved = 1; } rsx_pso_trace_fail(pso_trace); return NULL;
        }
    }
    /* Unnormalized (texel-space) texcoords: patch *float2(1/w,1/h) into the
     * Sample sites of the flagged units. Same inputs as the folded key, so a
     * key hit implies the patch is already baked in. */
    if (unnorm_mask &&
        rsx_fp_apply_unnorm_scale(hlsl, sizeof(hlsl), unnorm_mask,
                                  unnorm_dim, cube_mask) < 0) {
        static int _eu=0; if(_eu++<16)
            printf("[FP] unnorm-scale patch fail (fp=0x%08X, mask=0x%X)\n",
                   fp_addr, unnorm_mask);
        if(!shader_prefetch_active){ vp_fp_store_put(&key); s_pso_resolved = 1; } rsx_pso_trace_fail(pso_trace); return NULL;
    }

    if (rsx_texture_alias_apply(hlsl, sizeof hlsl, alias_mask, alias_remap, cube_mask, 1u) < 0) {
        fprintf(stderr, "[RSX] XY16F render-target alias translation failed\n");
        abort();
    }

    /* FP_ONE=<hex fp_addr> forces target zero to white, including MRT
     * shaders. It separates missing raster coverage from fragment maths. */
    { const char* f1 = rsx_env_once("FP_ONE");
      if (f1 && (u32)strtoul(f1, NULL, 16) == fp_addr) {
          char* rp = strstr(hlsl, "float4 _o = ");
          int mrt = 0;
          if (!rp) { rp = strstr(hlsl, "float4 _o0 = "); mrt = 1; }
          if (rp) {
              char* semi = strchr(rp, ';');
              if (semi) {
                  const char* rep = mrt ? "float4 _o0 = (1.0).xxxx" : "float4 _o = (1.0).xxxx";
                  size_t newlen = strlen(rep);
                  size_t tail = strlen(semi) + 1;
                  if ((size_t)(rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                      memmove(rp + newlen, semi, tail);
                      memcpy(rp, rep, newlen);
                  }
              }
          }
      } }
    /* FP_KILL=<hex fp_addr>: make that program discard every fragment, so what
     * it covers becomes visible. Distinguishes "this surface shades black"
     * from "this surface is correct and something else is missing behind it".
     * Spliced right after main()'s opening brace -- both entry forms end with
     * "PSInput input) ... {". */
    { const char* kf = rsx_env_once("FP_KILL");
      if (kf && (u32)strtoul(kf, NULL, 16) == fp_addr) {
          char* rp = strstr(hlsl, "PSInput input) : SV_TARGET {");
          if (!rp) rp = strstr(hlsl, "PSInput input) {");
          if (rp) {
              char* brace = strchr(rp, '{');
              if (brace) {
                  const char* ins = "\n    discard;";
                  size_t nl = strlen(ins), tail = strlen(brace) + 1;
                  if ((size_t)(brace - hlsl) + nl + tail < sizeof(hlsl)) {
                      memmove(brace + 1 + nl, brace + 1, tail - 1);
                      memcpy(brace + 1, ins, nl);
                      fprintf(stderr, "[FPKILL] fp=0x%X discards%c", fp_addr, 10);
                  }
              }
          }
      } }
    /* FP_FORCE=1: replace the final colour with solid magenta -- isolates
     * geometry/transform problems from texture/blend problems. Handles both
     * the single-target return and the MRT "return _out;" tail. */
    if (rsx_env_once("FP_FORCE")) {
        const char from1[] = "return (_o == _o) ? _o : (float4)0;";
        const char to1[]   = "return float4(1,0,1,1);";
        char* rp = strstr(hlsl, from1);
        if (rp) {
            memmove(rp + sizeof(to1) - 1, rp + sizeof(from1) - 1,
                    strlen(rp + sizeof(from1) - 1) + 1);
            memcpy(rp, to1, sizeof(to1) - 1);
        } else {
            rp = strstr(hlsl, "    return _out;");
            if (rp) {
                const char ins[] = "    _out.t0 = float4(1,0,1,1);\n";
                size_t nl = strlen(ins), tail = strlen(rp) + 1;
                if ((size_t)(rp - hlsl) + nl + tail < sizeof(hlsl)) {
                    memmove(rp + nl, rp, tail);
                    memcpy(rp, ins, nl);
                }
            }
        }
    }
    ID3DBlob* pb = NULL; ID3DBlob* e = NULL;
    rsx_pso_trace_enter(pso_trace, RSX_PSO_STAGE_KEY);
    HRESULT hr = fp_compile_cached(fp_addr,hlsl,&pb,&e);
    if(shader_prefetch_active){
        if(pb)pb->lpVtbl->Release(pb);
        if(e)e->lpVtbl->Release(e);
        rsx_pso_trace_end(pso_trace);
        return NULL;
    }
    rsx_pso_trace_enter(pso_trace, RSX_PSO_STAGE_CREATE);
    if (FAILED(hr) || !pb) {
        static int _e2=0; if (_e2++<16)
            printf("[FP] PS compile FAIL (fp=0x%08X): %s\n", fp_addr,
                   e ? (const char*)e->lpVtbl->GetBufferPointer(e) : "?");
        if (e) e->lpVtbl->Release(e);
        if(!shader_prefetch_active){ vp_fp_store_put(&key); s_pso_resolved = 1; } rsx_pso_trace_fail(pso_trace); return NULL;
    }
    if (e) e->lpVtbl->Release(e);

    /* The slots this VS's uploads carry, packed at 16 bytes each in slot
     * order (vp_layout_begin); the primary VS (vs_idx -1) takes all 16. */
    rsx_vp_layout il_layout;
    rsx_vp_layout_init(&il_layout, vs_idx >= 0 ? s_d3d.vp_vs[vs_idx].input_mask : 0xFFFFu);
    D3D12_INPUT_ELEMENT_DESC il[16];
    for (u32 _i = 0; _i < il_layout.count; _i++) {
        il[_i].SemanticName = "ATTR"; il[_i].SemanticIndex = il_layout.slot[_i];
        il[_i].Format = DXGI_FORMAT_R32G32B32A32_FLOAT; il[_i].InputSlot = 0;
        il[_i].AlignedByteOffset = (UINT)(_i * RSX_VP_SLOT_BYTES);
        il[_i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[_i].InstanceDataStepRate = 0;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.vp_root_sig;
    pd.VS.pShaderBytecode = vsb->lpVtbl->GetBufferPointer(vsb);
    pd.VS.BytecodeLength  = vsb->lpVtbl->GetBufferSize(vsb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb);
    pd.PS.BytecodeLength  = pb->lpVtbl->GetBufferSize(pb);
    pd.InputLayout.pInputElementDescs = il; pd.InputLayout.NumElements = il_layout.count;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    /* Guest face culling. CULL_OFF=1 forces double-sided, the old
     * unconditional behaviour -- geometry that vanishes under culling is a
     * winding/front-face problem, not a missing draw. */
    { static int _co = -1; if (_co < 0) _co = getenv("CULL_OFF") ? 1 : 0;
      pd.RasterizerState.CullMode = (!_co && (cull & 1u))
          ? ((cull & 2u) ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK)
          : D3D12_CULL_MODE_NONE;
      /* CULL_FLIP=1: invert the front-face convention. Our VP path may hand
       * D3D the opposite winding from the guest's, in which case honouring
       * CULL_FACE culls exactly the faces it should keep. */
      static int _cfl = -1; if (_cfl < 0) _cfl = getenv("CULL_FLIP") ? 1 : 0;
      pd.RasterizerState.FrontCounterClockwise =
          (((cull & 4u) ? 1 : 0) ^ _cfl) ? TRUE : FALSE; }
    /* Guest polygon offset (coplanar decals and layered surfaces). */
    rsx_polygon_depth_bias(bias_key, &pd.RasterizerState);
    /* Blend per the guest's packed key (see rsx_blend_key): dbgfont text needs
     * straight alpha; demosaic's effect passes blend OFF; DeferredShading's
     * light accumulation is additive ONE,ONE. */
    const u32 blend_enables = rsx_mrt_blend_key_enables(blend);
    const int any_blend = blend_enables != 0;
    pd.BlendState.RenderTarget[0].BlendEnable    = (blend & 1) ? TRUE : FALSE;
    pd.BlendState.RenderTarget[0].SrcBlend       = any_blend ? (D3D12_BLEND)((blend >> 1)  & 0x1F) : D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlend      = any_blend ? (D3D12_BLEND)((blend >> 6)  & 0x1F) : D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOp        = any_blend ? (D3D12_BLEND_OP)((blend >> 21) & 0x7) : D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha  = any_blend ? (D3D12_BLEND)((blend >> 11) & 0x1F) : D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha = any_blend ? (D3D12_BLEND)((blend >> 16) & 0x1F) : D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOpAlpha   = any_blend ? (D3D12_BLEND_OP)((blend >> 24) & 0x7) : D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = (UINT)nrt;
    for (int _r = 0; _r < nrt; _r++) {
        pd.RTVFormats[_r] = rtfmt;
        /* Zero-init leaves RenderTargetWriteMask 0 on secondary targets --
         * every MRT-B write would be masked off. Mirror RT0's blend state. */
        pd.BlendState.RenderTarget[_r] = pd.BlendState.RenderTarget[0];
    }
    /* Packed RGBA nibbles for RT0..3, retained in records and PSO identity. */
    /* CMASK_FORCE=1: ignore the guest colour mask (write RGBA on every draw).
     * A mis-decoded mask makes geometry rasterize correctly and write nothing,
     * which is indistinguishable from "the draw never happened". */
    { static int _cf = -1; if (_cf < 0) _cf = getenv("CMASK_FORCE") ? 1 : 0;
      if (_cf) cmask = 0xFFFF; }
    rsx_d3d12_write_masks(&pd.BlendState, (unsigned)nrt, cmask);
    rsx_d3d12_blend_enables(&pd.BlendState, (unsigned)nrt, blend_enables);
    pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    /* Guest depth/stencil, decoded from the NV4097 command stream (packed by
     * rsx_depth_stencil_key). Previously hardcoded LEQUAL/ALL/stencil-off,
     * so an ALWAYS-func HUD pass, a write-off z-prepass and every stencil
     * user (shadows, mirrors) mis-rendered. */
    pd.DepthStencilState.DepthEnable =
        (ds_key & RSX_DSK_DEPTH_EN) ? TRUE : FALSE;
    pd.DepthStencilState.DepthWriteMask =
        (ds_key & RSX_DSK_WRITE) ? D3D12_DEPTH_WRITE_MASK_ALL
                                 : D3D12_DEPTH_WRITE_MASK_ZERO;
    pd.DepthStencilState.DepthFunc =
        rsx_cmp_d3d((u32)((ds_key & RSX_DSK_DEPTH_FUNC) >> 1));
    pd.DepthStencilState.StencilEnable =
        (ds_key & RSX_DSK_STENCIL_EN) ? TRUE : FALSE;
    pd.DSVFormat = rsx_d3d12_depth_format(&pd.DepthStencilState);
    if (pd.DepthStencilState.StencilEnable) {
        D3D12_DEPTH_STENCILOP_DESC* so = &pd.DepthStencilState.FrontFace;
        so->StencilFailOp      = (D3D12_STENCIL_OP)((ds_key & RSX_DSK_SFAIL)  >> 17);
        so->StencilDepthFailOp = (D3D12_STENCIL_OP)((ds_key & RSX_DSK_SZFAIL) >> 21);
        so->StencilPassOp      = (D3D12_STENCIL_OP)((ds_key & RSX_DSK_SZPASS) >> 25);
        so->StencilFunc        = rsx_cmp_d3d((u32)((ds_key & RSX_DSK_SFUNC) >> 6));
        /* The write mask is the guest's NV4097_SET_STENCIL_MASK. A title that
         * masks planes loses fragments if every plane is written: MotorStorm's
         * shadow pass tests bit 7 and zeroes the stencil on pass, so with all
         * planes writable the first caster on a texel blocks every later one.
         * Two-sided stencil is not exposed, so BackFace mirrors FrontFace
         * (zero-init would leave an invalid func 0). */
        pd.DepthStencilState.StencilReadMask  = (UINT8)((ds_key & RSX_DSK_SMASK) >> 9);
        pd.DepthStencilState.StencilWriteMask =
            (UINT8)~(UINT8)((ds_key & RSX_DSK_SWMASK_INV) >> 29);
        pd.DepthStencilState.BackFace = *so;
    }
    /* DEPTH_OFF=1: drop the depth test for guest-FP draws, so submission order
     * alone decides what is on top. Paired with DRAW_LAST_TEX this puts one
     * object in front of everything and answers "is it merely occluded?" --
     * which reordering alone cannot, because a relocated draw still fails the
     * depth test against whatever is already in the buffer. Diagnostic. */
    { static int doff = -1;
      if (doff < 0) { const char* e = getenv("DEPTH_OFF"); doff = e ? atoi(e) : 0; }
      if (doff) { pd.DepthStencilState.DepthEnable = FALSE;
                  pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO; } }
    pd.SampleDesc.Count = 1;

    ID3D12PipelineState* pso = NULL;
    double shader_driver_seconds=0;
    hr=shader_create_pso(&pd,hlsl,vs_idx,&vsb,&pb,s_fp_disk_origin,&pso,&shader_driver_seconds);
    pb->lpVtbl->Release(pb);
    if (FAILED(hr)) {
        /* Why it failed, not just that it failed: the debug layer's info
         * queue carries the exact validation message (e.g. the root-signature
         * mismatch that E_INVALIDARG hides). Without this, a broken key
         * recompiled ~30 ms per draw and printed a bare HRESULT. */
        static int _e3=0;
        if (_e3++ < 16) {
            printf("[FP] PSO FAIL (fp=0x%08X, hr=0x%08lX, nrt=%d rtfmt=%u exp32=%d"
                   " alpha=%u unnorm=%u cube=0x%X)\n",
                   fp_addr, (unsigned long)hr, nrt, (u32)rtfmt, exp32,
                   alpha_key, unnorm_key, cube_mask);
            ID3D12InfoQueue* iq = NULL;
            if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                    s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
                UINT64 nmsg = iq->lpVtbl->GetNumStoredMessagesAllowedByRetrievalFilter(iq);
                for (UINT64 m = nmsg > 4 ? nmsg - 4 : 0; m < nmsg; m++) {
                    SIZE_T sz = 0;
                    if (SUCCEEDED(iq->lpVtbl->GetMessage(iq, m, NULL, &sz)) && sz) {
                        D3D12_MESSAGE* msg = (D3D12_MESSAGE*)malloc(sz);
                        if (msg && SUCCEEDED(iq->lpVtbl->GetMessage(iq, m, msg, &sz)))
                            printf("[FP]   IQ: %s", msg->pDescription);
                        free(msg);
                    }
                }
                iq->lpVtbl->Release(iq);
            }
        }
        /* Negative entry: this key is deterministic -- retrying it every draw
         * is pure cost. Eviction/generation naturally retries later. */
        if(!shader_prefetch_active){ vp_fp_store_put(&key); s_pso_resolved = 1; }
        rsx_pso_trace_fail(pso_trace);
        return NULL;
    }
    { static int _ok=0; if (_ok++<32) printf("[FP] guest FP pipeline ready (fp=0x%08X, consts=%u alpha=%u)\n", fp_addr, fpc_n, alpha_key); }

    rsx_pso_trace_enter(pso_trace, RSX_PSO_STAGE_PUBLISH);
    key.pso   = pso;
    key.fpc_n = (u16)fpc_n;
    key.sampler_mask = rsx_guest_sampler_mask(hlsl);
    guest_sampler_note_mask(key.ucode_hash, key.sampler_mask);
    s_pso_sampler_mask = key.sampler_mask;
    if (fpc_n <= VP_FPCB_MAX_CONSTS)
        memcpy(key.k, fblk.values, (size_t)fpc_n * 16u);
    if(!shader_prefetch_active)vp_fp_store_put(&key);
    /* Content-addressed cache sanity: one guest fp address can host several
     * distinct programs (address recycling). Log each address once when a
     * second distinct program lands, so a cache that thrashes between them is
     * visible from the log. */
    {
        u32 distinct = 1;
        for (int i = 0; i < (int)s_d3d.vp_fp_store.count; i++)
            if (s_d3d.vp_fp[i].fp_addr == fp_addr
                && s_d3d.vp_fp[i].ucode_hash != key.ucode_hash) distinct++;
        if (distinct > 1) {
            static u32 seen[8]; static int ns = 0; int known = 0;
            for (int i = 0; i < ns; i++) if (seen[i] == fp_addr) known = 1;
            if (!known && ns < 8) { seen[ns++] = fp_addr;
                printf("[FP] fp=0x%08X: %u distinct programs content-cached"
                       " (guest recycles this ucode address)\n", fp_addr, distinct); }
        }
    }
    /* Publish the fresh build's constants for the serve fallback. */
    if (fpc_n <= VP_FPCB_MAX_CONSTS) {
        s_pso_k_n = fpc_n;
        memcpy(s_pso_k, fblk.values, (size_t)fpc_n * 16u);
    } else {
        s_pso_k_n = 0;
    }
    if (out_fpc_n) *out_fpc_n = (u16)fpc_n;
    rsx_pso_trace_end(pso_trace);
    s_pso_last_pso = pso;
    s_pso_resolved = 1;
    return pso;
}

/* Upload the guest texture for a VP draw into a per-frame texture slot
 * (re-uploaded every frame: gcm/cube's plasma animates in guest memory).
 * Returns the resource-cache index or -1 on upload failure. Must run while the
 * command list is open, before the draw passes. */
/* NV4097 TEXTURE_CONTROL1 component remap -> D3D12 Shader4ComponentMapping.
 * The crossbar decode itself is RSX semantics and lives in
 * rsx_texture_layout.c; all that is left here is packing the four selectors
 * into D3D12's word. Its force-zero/force-one encodings are 4 and 5, which is
 * what RSX_REMAP_ZERO/ONE already are, so the selectors pass straight through.
 *
 * out[] arrives in the crossbar's field order A,R,G,B; D3D12 wants
 * destR | destG<<3 | destB<<6 | destA<<9 | valid<<12. */
static u32 rsx_remap_to_d3d(u32 c1, u32 basef)
{
    u8 out[4];
    rsx_texture_component_remap(c1, basef, out);
    /* TEX_REMAP_ID=<n>: override the derived crossbar with a fixed mapping, to
     * test channel order directly. The resource holds the guest's A8R8G8B8
     * bytes straight through, so its components are (R=A, G=R, B=G, A=B) and
     * the shader needs destR=1, destG=2, destB=3, destA=0 to see real RGBA.
     *   1 = identity   2 = rotate (the ARGB fix)   3 = BGRA swap */
    { static int fixed = -1;
      if (fixed < 0) { const char* e = getenv("TEX_REMAP_ID"); fixed = e ? atoi(e) : 0; }
      if (fixed == 1) return 0u | (1u<<3) | (2u<<6) | (3u<<9) | (1u<<12);
      if (fixed == 2) return 1u | (2u<<3) | (3u<<6) | (0u<<9) | (1u<<12);
      if (fixed == 3) return 2u | (1u<<3) | (0u<<6) | (3u<<9) | (1u<<12); }
    /* D3D12 mapping: destR | destG<<3 | destB<<6 | destA<<9 | valid bit */
    { static int _rd = -1; if (_rd < 0) _rd = getenv("REMAPDBG") ? 1 : 0;
      if (_rd) { static u32 seen[32]; static int ns=0;
        u32 k = (basef << 16) | (c1 & 0xFFFFu); int f=0;
        for (int i2=0;i2<ns;i2++) if (seen[i2]==k) f=1;
        if (!f && ns<32) { seen[ns++]=k;
            fprintf(stderr, "[REMAP] basef=0x%02X c1=0x%04X -> destR=%u destG=%u destB=%u destA=%u%c",
                    basef, c1 & 0xFFFFu, out[1], out[2], out[3], out[0], 10); } } }
    return out[1] | (out[2] << 3) | (out[3] << 6) | (out[0] << 9) | (1u << 12);
}

/* B8 is uploaded as R8 and presents its one value on every crossbar source,
 * so only the per-output operation matters: force zero, force one, or the
 * value. The identity (0xAAE4) is the old fixed replicate-R mapping (0x1000);
 * MotorStorm's vehicle shadow blobs use 0xA9FF (alpha forced to one). */
static u32 rsx_remap_b8_to_d3d(u32 c1)
{
    u8 out[4];
    rsx_texture_component_remap(c1, 0x81u, out);
    u32 sel[4];
    for (int i = 0; i < 4; ++i) sel[i] = out[i] == RSX_REMAP_ZERO ? 4u : out[i] == RSX_REMAP_ONE ? 5u : 0u;
    /* out[] is A,R,G,B; D3D12 wants destR | destG<<3 | destB<<6 | destA<<9. */
    return sel[1] | (sel[2] << 3) | (sel[3] << 6) | (sel[0] << 9) | (1u << 12);
}

/* Which base formats (fmt & 0x9F) rsx_texture_layout actually decodes -- the
 * replay upload gate. Mirrors the layout switch case-for-case; anything else
 * rides the R8 one-byte default, which uploads noise, so those binds get a
 * NULL SRV plus a TEX_BINDDBG line unless an offscreen RT serves them. */
static int tex_layout_supported(u32 bf)
{
    switch (bf) {
    case 0x81:                                  /* B8 -- the R8 default IS it */
    case 0x82: case 0x83: case 0x84:            /* packed 16-bit colour */
    case 0x85: case 0x9E:                       /* A8R8G8B8 */
    case 0x86: case 0x87: case 0x88:            /* DXT1/23/45 */
    case 0x8B: case 0x8C: case 0x8D:            /* G8B8 / HILO */
    case 0x90:                                  /* depth -> R32F */
    case 0x92: case 0x94:                       /* 16-bit single channel */
    case 0x95:                                  /* R16G16 */
    case 0x97: case 0x9D:                       /* packed 16-bit colour */
    case 0x9A: case 0x9B: case 0x9C: case 0x9F: /* float colour */
        return 1;
    default:
        return 0;
    }
}
/* Morton/Z-order texel offset for RSX swizzled textures (LN bit clear).
 * Interleaves x (even bit positions) and y (odd) until the smaller dimension's
 * bits run out, then the larger dimension's remaining bits ride above -- the
 * NV40 layout (matches RPCS3 convert_linear_swizzle). POT dims only, which is
 * what the hardware requires for swizzled textures. */

/* Sparse FNV-1a over a texture's source bytes -- enough to notice an animated
 * surface changing, cheap enough to run on every bind. Kept a function rather
 * than a statement-expression macro so the file still compiles under MSVC;
 * ps3recomp builds with clang-cl, but titles like Tokyo Jungle drive the build
 * through the Visual Studio generator. */
static u32 tex_csum(const u8* base, u32 nbytes)
{
    u32 h = 2166136261u;
    u32 step = nbytes > 4096u ? nbytes / 1024u : 4u;
    for (u32 i = 0; i + 3 < nbytes; i += step) {
        u32 w32; memcpy(&w32, base + i, sizeof w32);
        h ^= w32; h *= 16777619u;
    }
    return h;
}

#include "rsx_texture_profile.h"
static rsx_texture_profile s_texture_profile;
static int texture_profile_on(void)
{
    static int enabled = -1;
    if (enabled < 0) { const char* e = getenv("RSX_TEXTURE_PROFILE"); enabled = e && atoi(e) != 0; }
    return enabled && perf_on();
}
static double texture_profile_clock(void* user) { (void)user; return perf_now(); }
static u32 texture_profile_csum(rsx_texture_profile_call* profile, const u8* base, u32 bytes)
{
    if (!profile) return tex_csum(base, bytes);
    rsx_texture_profile_checksum_begin(profile, bytes);
    u32 value = tex_csum(base, bytes);
    rsx_texture_profile_checksum_end(profile);
    return value;
}
static void texture_profile_log(void)
{
    if (!texture_profile_on()) return;
    const rsx_texture_profile* p = &s_texture_profile;
    fprintf(stderr, "[TEXPROFILE] calls=%llu fail=%llu invalid=%llu frame_hit=%llu validated_hit=%llu stale=%llu miss=%llu forced=%llu probes=%llu checksum_calls=%llu sampled_words=%llu setup_ms=%.3f lookup_ms=%.3f checksum_ms=%.3f remainder_ms=%.3f total_ms=%.3f clock_errors=%llu capacity=%u\n",
            (unsigned long long)p->calls, (unsigned long long)p->failures,
            (unsigned long long)p->outcomes[RSX_TEX_INVALID],
            (unsigned long long)p->outcomes[RSX_TEX_FRAME_HIT],
            (unsigned long long)p->outcomes[RSX_TEX_VALIDATED_HIT],
            (unsigned long long)p->outcomes[RSX_TEX_STALE],
            (unsigned long long)p->outcomes[RSX_TEX_MISS],
            (unsigned long long)p->outcomes[RSX_TEX_FORCED],
            (unsigned long long)p->examined, (unsigned long long)p->checksum_calls,
            (unsigned long long)p->sampled_words, p->setup*1000.0, p->lookup*1000.0,
            p->checksum*1000.0, p->remainder*1000.0, p->total*1000.0,
            (unsigned long long)p->clock_errors, s_d3d.vp_tex_capacity);
    fprintf(stderr, "[TEXRESIDENCY] retention=%d budget_bytes=%llu live_allocation_bytes=%llu peak_allocation_bytes=%llu pinned_bytes=%llu peak_pinned_over_budget_bytes=%llu allocations_total=%llu evictions_total=%llu resource_failures_total=%llu\n",
        texture_retention_on(), (unsigned long long)texture_retention_budget(),
        (unsigned long long)s_d3d.vp_tex_bytes, (unsigned long long)s_d3d.vp_tex_peak_bytes,
        (unsigned long long)texture_pinned_bytes(), (unsigned long long)s_d3d.vp_tex_peak_over_budget,
        (unsigned long long)s_d3d.vp_tex_allocations, (unsigned long long)s_d3d.vp_tex_evictions,
        (unsigned long long)s_d3d.vp_tex_resource_failures);
    memset(&s_texture_profile, 0, sizeof(s_texture_profile));
}

/* Reference remains available while residency/lifetime validation is pending. */
static int texture_retention_on(void)
{
    static int value = -1;
    if (value < 0) {
        const char* e = getenv("RSX_TEXTURE_RETENTION");
        if (!e || !strcmp(e, "0")) value = 0;
        else if (!strcmp(e, "1")) value = 1;
        else { fprintf(stderr, "[RSXTEXTURE] invalid RSX_TEXTURE_RETENTION; use 0 or 1\n"); abort(); }
    }
    return value;
}

#include "rsx_d3d12_texture_residency.h"
#include "rsx_texture_fingerprint.h"

/* RSX_TEX_MIPS=1 uploads the mip levels SET_TEXTURE_FORMAT declares below
 * level 0 for 2D and cube textures (volumes keep one level). Default 0 keeps
 * the single-level upload; configure before the first texture is uploaded. */
static int texture_mips_on(void)
{
    static int value = -1;
    if (value < 0) {
        const char* e = getenv("RSX_TEX_MIPS");
        if (!e || !strcmp(e, "0")) value = 0;
        else if (!strcmp(e, "1")) value = 1;
        else { fprintf(stderr, "[RSXTEXTURE] invalid RSX_TEX_MIPS; use 0 or 1\n"); abort(); }
    }
    return value;
}

/* levels > 1: reference_bytes and the identity cover the uploaded chain of
 * each face, not only level 0. */
static u64 texture_source_csum(rsx_texture_profile_call* profile, const u8* source,
        u32 reference_bytes, u32 w, u32 h, u32 format, int cube, u32 mips, u32 depth,
        u32 levels)
{
    extern u8* vm_base;
    if (!texture_retention_on()) return texture_profile_csum(profile,source,reference_bytes);
    if (depth > 1u) {
        /* A volume's whole base level (reference_bytes = w*h*depth*bpp) is
         * hashed in full; the 2D source view does not describe Z. */
        if ((u64)(source - vm_base) + reference_bytes > (UINT64_C(1) << 32)) {
            fprintf(stderr,"[RSXTEXTURE] invalid volume span\n"); abort();
        }
        rsx_texture_profile_checksum_begin(profile,reference_bytes);
        u64 value = XXH3_64bits(source, reference_bytes);
        rsx_texture_profile_checksum_end(profile);
        return value;
    }
    const u64 offset = (u64)(source - vm_base);
    rsx_texture_source_view view;
    if (offset >= (UINT64_C(1)<<32) || !rsx_texture_source_view_init(w,h,format,cube,mips,
                (UINT64_C(1)<<32)-offset,&view) ||
        (levels > 1u && !rsx_texture_source_view_extend(&view,reference_bytes,
                (UINT64_C(1)<<32)-offset))) {
        fprintf(stderr,"[RSXTEXTURE] invalid source span off=%llu w=%u h=%u fmt=%u cube=%d mips=%u\n",
                (unsigned long long)offset,w,h,format,cube,mips);
        abort();
    }
    rsx_texture_profile_checksum_begin(profile,0);
    u64 value = rsx_texture_source_fingerprint(source,&view);
    if (profile && profile->clock) profile->sampled_words += (view.hashed_bytes+3)/4;
    rsx_texture_profile_checksum_end(profile);
    return value;
}


/* RSX_TEX_WATCH_STATS=1: every 10 s of binds, the held-texture watch counts and
 * the guest write watch's own (rsx_texture_watch.h, runtime/memory/vm_watch.h). */
static void texture_watch_report(void)
{
    static ULONGLONG last;
    static vm_watch_stats_t prev;
    const ULONGLONG now = GetTickCount64();
    if (!last) { last = now; vm_watch_stats(&prev); return; }
    if (now - last < 10000) return;
    vm_watch_stats_t st; vm_watch_stats(&st);
    rsx_texture_watch_counts* n = &s_tex_watch_counts;
    fprintf(stderr, "[TEXWATCH] %.1fs clean=%llu hashed=%llu unwatched=%llu uploads=%llu verified=%llu missed=%llu "
            "| watches=%llu pages=%llu faults=%llu notes=%llu forgotten=%llu refused=%llu\n",
            (now - last) / 1000.0, n->clean, n->hashed, n->unwatched, n->uploads, n->verified, n->missed,
            (unsigned long long)(st.watches - prev.watches), (unsigned long long)(st.protected_pages - prev.protected_pages),
            (unsigned long long)(st.faults - prev.faults), (unsigned long long)(st.notes - prev.notes),
            (unsigned long long)(st.forgotten - prev.forgotten), (unsigned long long)(st.refused - prev.refused));
    const unsigned long long missed = n->missed;   /* a running total */
    memset(n, 0, sizeof *n); n->missed = missed;
    prev = st; last = now;
}

/* depth > 1: the base level of an uncompressed 3D volume (tex_unit_volume),
 * uploaded as a Texture3D; 1 for 2D and cube textures. */
static int vp_upload_tex_slot_impl(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips, u32 depth, rsx_texture_profile_call* profile)
{
    /* TEX_BUDGET=<n>: cap texture uploads per frame. Off by default -- it was
     * tried against the TDR and does not help, because PERF shows the upload
     * path costing 0.01s for 775 calls. Kept because it is the right lever if a
     * title ever does hit an upload-bound frame. */
    { static int budget = -1;
      if (budget < 0) { const char* e = getenv("TEX_BUDGET"); budget = e ? atoi(e) : 0; }
      if (budget > 0) {
          static u64 last_frame = ~0ull; static int used = 0;
          if (last_frame != (u64)s_d3d.frame_count) { last_frame = (u64)s_d3d.frame_count; used = 0; }
          if (++used > budget) return -1;   /* try again next frame */
      } }
    extern uint8_t* vm_base;

    if (!off || !w || !h || !vm_base || !s_d3d.srv_heap) return -1;
    /* Format classes (base = fmt & 0x9F). The LBP loading screen uses:
     * 0x85 A8R8G8B8 (swizzled UI art), 0x8B G8B8 (the 1024x2048 linear FONT
     * atlas -- without it no text renders at all), 0x86/87/88 DXT1/23/45
     * (512x512 detail/LUT layers bound at t1/t3 on every draw). */
    /* Format class, row sizes and swizzling are RSX semantics: rsx_texture_
     * layout.c owns them so the Metal backend can read a guest texture without
     * re-deriving any of it. Only the DXGI mapping below is ours. */
    rsx_tex_layout tl;
    rsx_texture_layout(fmt, w, h, &tl);
    int argb = (tl.fmt == RSX_TEXFMT_R8G8B8A8);
    int dxt  = tl.compressed;
    /* Compressed rows are counted in blocks, so keep bpp at 1 for the byte
     * arithmetic the diagnostics below do. */
    u32 bpp = tl.compressed ? 1u : tl.bytes_per_texel;
    /* The DECODED image's format, which is not always the guest's: the packed
     * 16-bit colour formats arrive here unpacked to RGBA8, and DEPTH24_D8 as a
     * float. rsx_texture_layout.h says which class each format byte lands in. */
    DXGI_FORMAT dxfmt = (tl.fmt == RSX_TEXFMT_R8G8B8A8) ? DXGI_FORMAT_R8G8B8A8_UNORM
                      : (tl.fmt == RSX_TEXFMT_R8G8)     ? DXGI_FORMAT_R8G8_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC1)      ? DXGI_FORMAT_BC1_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC2)      ? DXGI_FORMAT_BC2_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC3)      ? DXGI_FORMAT_BC3_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16)      ? DXGI_FORMAT_R16_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16G16)   ? DXGI_FORMAT_R16G16_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16G16F)  ? DXGI_FORMAT_R16G16_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R16G16B16A16F) ? DXGI_FORMAT_R16G16B16A16_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R32F)     ? DXGI_FORMAT_R32_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R32G32B32A32F) ? DXGI_FORMAT_R32G32B32A32_FLOAT
                      : DXGI_FORMAT_R8_UNORM;
    /* DXT data is stored as linear 4x4 block rows (compressed formats are
     * never Morton-swizzled on RSX). Row of blocks = (w/4)*blocksize. */
    u32 blkrow  = dxt ? tl.row_bytes : 0;
    u32 blkrows = dxt ? tl.rows      : 0;
    if (depth < 1u || cube || (dxt && !tex3d_bc_on())) depth = 1u;   /* volumes: non-cube; DXT only with RSX_TEX3D_BC */
    const int vol = depth > 1u;
    if (vol && (w > 256u || h > 256u || depth > 256u || (tl.swizzled && (depth & (depth - 1u))))) {
        static int warned;
        if (!warned++) fprintf(stderr, "[RSXTEXTURE] 3D volume %ux%ux%u fmt=%02X swz=%d is outside the bounded volume path\n", w, h, depth, fmt, tl.swizzled);
        return -1;
    }
    /* RSX_TEX_MIPS: the levels below level 0, packed after it in each face
     * (rsx_texture_mip_chain owns where each starts). `levels` is the guest's
     * count clamped to the halvings the dimensions allow; 1 = level 0 only,
     * the historical upload. `src_bytes` is what the identity covers. */
    rsx_tex_level mip_lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 levels = (!vol && mips > 1u && texture_mips_on())
        ? rsx_texture_mip_chain(fmt, w, h, mips, 0, mip_lv) : 1u;
    if (!levels) return -1;
    const u32 src_bytes = levels > 1u
        ? mip_lv[levels - 1u].offset + mip_lv[levels - 1u].tl.face_bytes
        : (dxt ? (blkrow * blkrows * depth) : (w * h * bpp * depth));
    const u32 key_off = off;         /* lookup key: the offset as bound */
    /* Sparse checksum of a texture's source bytes -- enough to notice an
     * animated surface changing, cheap enough to run on every bind. */
    /* (portable helper tex_csum() -- see above; a statement-expression macro
     * here was a GCC/Clang extension MSVC rejects.) */
    #define TEX_CSUM(base, nbytes) texture_source_csum(profile, (base), (nbytes), w, h, fmt, cube, mips, depth, levels)
    int slot = -1, freeslot = -1;
    const int retention = texture_retention_on();
    const u64 serial = retention ? ++s_d3d.vp_tex_use_serial : 0;
    int empty = -1, oldest = -1;
    u64 oldest_age = 0;
    rsx_texture_profile_lookup_begin(profile);
    /* A verified hint examines just that slot; otherwise scan the pool. */
    const u32 hint_at = vp_tex_hint_hash(key_off, w, h, fmt, cube);
    int hinted = -1;
    if (vp_tex_hint_on()) {
        u32 hs = s_vp_tex_hint[hint_at];
        if (hs && hs - 1u < s_d3d.vp_tex_capacity) {
            VPTexSlot* c = &s_d3d.vp_tex[hs - 1u];
            if (c->res && c->key == key_off && c->w == w && c->h == h && c->fmt == fmt
                && c->cube == cube && (c->depth ? c->depth : 1u) == depth
                && (!retention || c->mips == mips)
                && (c->levels ? c->levels : 1u) == levels) hinted = (int)(hs - 1u);
        }
    }
    /* RSX_TEX_HINT_VERIFY=1 (diagnostic): also scan and report any lookup
     * where the scan's first match is not the hinted slot. */
    { static int verify = -1;
      if (verify < 0) { const char* e = getenv("RSX_TEX_HINT_VERIFY"); verify = e && e[0] == '1'; }
      if (verify && hinted >= 0) {
          static unsigned long long checked, mismatched;
          unsigned first = s_d3d.vp_tex_capacity;
          for (unsigned i = 0; i < s_d3d.vp_tex_capacity; i++) {
              VPTexSlot* c = &s_d3d.vp_tex[i];
              if (c->res && c->key == key_off && c->w == w && c->h == h && c->fmt == fmt
                  && c->cube == cube && (c->depth ? c->depth : 1u) == depth
                  && (!retention || c->mips == mips)
                  && (c->levels ? c->levels : 1u) == levels) { first = i; break; }
          }
          ++checked;
          if (first != (unsigned)hinted && mismatched++ < 16)
              fprintf(stderr, "[RSXTEXHINT] MISMATCH off=%08X %ux%u fmt=%02X hint=%d scan=%u\n",
                      key_off, w, h, fmt, hinted, first);
          if ((checked & 0xFFFFu) == 0)
              fprintf(stderr, "[RSXTEXHINT] verified=%llu mismatched=%llu capacity=%u\n",
                      checked, mismatched, s_d3d.vp_tex_capacity);
      } }
    const unsigned scan_n = hinted >= 0 ? 1u : s_d3d.vp_tex_capacity;
    for (unsigned j = 0; j < scan_n; j++) {
        const unsigned i = hinted >= 0 ? (unsigned)hinted : j;
        VPTexSlot* c = &s_d3d.vp_tex[i];
        if (c->res && c->key == key_off && c->w == w && c->h == h && c->fmt == fmt
            && c->cube == cube && (c->depth ? c->depth : 1u) == depth && (!retention || c->mips == mips)
            && (c->levels ? c->levels : 1u) == levels) {
            s_vp_tex_hint[hint_at] = i + 1u;
            if (c->used) { if (retention) c->last_use = serial; rsx_texture_profile_lookup_end(profile, j + 1, RSX_TEX_FRAME_HIT); return i; }                /* already bound this frame */
            { static int nocache = -1;            /* TEX_NOCACHE=1: always re-upload */
              if (nocache < 0) { const char* e = getenv("TEX_NOCACHE");
                                 nocache = e ? atoi(e) : 0; }
              if (nocache) { rsx_texture_profile_lookup_end(profile, j + 1, RSX_TEX_FORCED); slot = i; break; } }
            /* Held from an earlier frame: re-upload only if the guest bytes
             * changed. Most of this scene's textures are static, and converting
             * every one of them every frame was ~70% of the frame's CPU time. */
            rsx_texture_profile_lookup_end(profile, j + 1, RSX_TEX_VALIDATED_HIT);
            if (c->watch_epoch == UINT64_MAX) {
                if (profile) profile->outcome = RSX_TEX_STALE;
                slot = i; break;
            }
            /* RSX_TEX_WATCH (rsx_texture_watch.h): no hash while no page of the
             * source span has been written since the last hash or upload. */
            if (texture_watch_on(retention)) {
                const u32 wspan = texture_watch_span(c->off, w, h, fmt, cube, mips, depth, levels, src_bytes);
                if (c->watch_epoch && wspan && vm_clean_since(c->off, wspan, c->watch_epoch)) {
                    int same = 1;
                    if (s_tex_watch_verify) {
                        ++s_tex_watch_counts.verified;
                        same = TEX_CSUM(vm_base + c->off, src_bytes) == c->csum;
                    }
                    if (same) { ++s_tex_watch_counts.clean; c->used = 1; if (retention) c->last_use = serial; return i; }
                    if (s_tex_watch_counts.missed++ < 16)
                        fprintf(stderr, "[TEXWATCH] MISSED off=%08X span=%u %ux%u fmt=%02X cube=%d\n",
                                c->off, wspan, w, h, fmt, cube);
                    c->watch_epoch = 0;
                    if (profile) profile->outcome = RSX_TEX_STALE;
                    slot = i; break;
                }
                /* Re-arm before reading: a write after this is recorded. */
                c->watch_epoch = wspan ? vm_watch(c->off, wspan) : 0;
                ++s_tex_watch_counts.hashed;
                if (!c->watch_epoch) ++s_tex_watch_counts.unwatched;
            }
            u64 cs = TEX_CSUM(vm_base + c->off, src_bytes);
            if (cs == c->csum) { c->used = 1; if (retention) c->last_use = serial; return i; }
            if (profile) profile->outcome = RSX_TEX_STALE;
            slot = i; break;                      /* stale: fall through and redo */
        }
        if (!c->used && freeslot < 0) freeslot = i;
        if (retention && !c->used) {
            if (!c->res && empty < 0) empty = (int)i;
            if (c->res) {
                const u64 age = serial - c->last_use;
                if (oldest < 0 || age > oldest_age) { oldest = (int)i; oldest_age = age; }
            }
        }
    }
    rsx_texture_profile_lookup_end(profile, s_d3d.vp_tex_capacity, RSX_TEX_MISS);
    if (retention) freeslot = empty >= 0 ? empty : oldest;
    /* TEX_OFF_BIAS=1: sample the image one whole level-0 BELOW the bound offset.
     * Measured on the Rubber Ducky demo: at the bind offset every texture reads
     * as all-zero, while [off - w*h*bpp, off) holds the image (3800-4160 of 4298
     * sampled bytes non-zero, for four different textures at three sizes). So
     * the offset the guest programs points PAST level 0 rather than at it. */
    /* TEX_OFF_BIAS: 1 = one level-0 below the bound offset, 2 = one full MIP
     * CHAIN above it. The measured upload-to-bind deltas on the Rubber Ducky
     * demo are 0x2AAB00 for a 2MB level 0 and 0x555580 for a 4MB one -- both
     * exactly the mipmap pyramid total (L0 * 4/3), which is what the guest
     * reserves per texture. */
    { static int bias = -1;
      if (bias < 0) { const char* e = getenv("TEX_OFF_BIAS"); bias = e ? atoi(e) : 0; }
      if (bias == 1) { u32 sz = w * h * bpp; if (off > sz) off -= sz; }
      else if (bias >= 2) {
          u32 chain = 0;
          for (u32 mw = w, mh = h; mw && mh; mw >>= 1, mh >>= 1) {
              chain += mw * mh * bpp;
              if (mw == 1 && mh == 1) break;
          }
          /* bias 3: only shift when the bound offset really is empty, so a
           * texture that IS bound correctly keeps its own data. Applying the
           * chain unconditionally fixes the mis-bound majority but breaks any
           * correctly-bound minority, which shows up as objects going black. */
          int shift = 1;
          if (bias >= 3) {
              u32 nz = 0, sz = w * h * bpp;
              for (u32 i = 0; i < sz && i < 0x20000u; i += 97) if (vm_base[off + i]) nz++;
              shift = (nz == 0);
          }
          if (shift) off += chain;
      } }
    /* TEX_REMAP=1: if the bound offset holds nothing, look the image up by size
     * in the VRAM upload registry (cellGcmSys). For a title whose upload address
     * and SET_TEXTURE_OFFSET disagree this puts the real bytes under the sampler
     * without guessing a delta. */
    { static int remap = -1;
      if (remap < 0) { const char* e = getenv("TEX_REMAP"); remap = e ? atoi(e) : 0; }
      if (remap) {
        u32 nz = 0, sz = w * h * bpp;
        for (u32 i = 0; i < sz && i < 0x20000u; i += 97) if (vm_base[off + i]) nz++;
        if (!nz) {
            extern u32 rsx_find_vram_upload(u32);
            u32 alt = rsx_find_vram_upload(sz);
            if (alt) {
                static int _n = 0;
                if (_n++ < 8) fprintf(stderr, "[TEXREMAP] 0x%08X (%ux%u, %u bytes) -> 0x%08X%c",
                                      off, w, h, sz, alt, 10);
                off = alt;
            }
        } } }
    /* A stale cache entry (slot >= 0) re-uses its own slot; otherwise take a
     * free one. Without this the stale path fell through to freeslot and either
     * duplicated the texture into a second slot or bailed when none was free. */
    const unsigned units=(unsigned)(sizeof(s_d3d.draws[0].tex)/sizeof(s_d3d.draws[0].tex[0]));
    /* An unpinned entry is reusable, not empty. Retain its cached content while
     * the byte budget and bounded metadata pool can accommodate a new entry. */
    const int retain_candidate = retention && freeslot >= 0 &&
        s_d3d.vp_tex[freeslot].res && s_d3d.vp_tex_bytes < texture_retention_budget() &&
        s_d3d.vp_tex_capacity < MAX_DRAWS*units;
    if (slot < 0 && (freeslot < 0 || retain_candidate)) {
        unsigned before=s_d3d.vp_tex_capacity,after=before;
        void* grown=rsx_slot_pool_grow(s_d3d.vp_tex,before,before+1,
            INITIAL_VP_TEX_SLOTS,MAX_DRAWS*units,sizeof(VPTexSlot),&after);
        if(!grown) {
            fprintf(stderr,"[RSXTEXTURE] texture pool cannot grow count=%u limit=%u off=%08X %ux%u fmt=%02X\n",before,MAX_DRAWS*units,off,w,h,fmt);
            abort();
        }
        s_d3d.vp_tex=(VPTexSlot*)grown;s_d3d.vp_tex_capacity=after;
        freeslot=(int)before;
        fprintf(stderr,"[RSXTEXTURE] texture pool grew %u->%u off=%08X\n",before,after,off);
    }
    /* TEX_SRCDBG=<N>: is the guest memory this slot uploads FROM actually
     * populated? An empty source and a broken sampler both render flat. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("TEX_SRCDBG"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap) { n++;
        u32 nz = 0, tot = 0;
        for (u32 i = 0; i < w * h * bpp && i < 0x40000u; i += 61) { tot++; if (vm_base[off + i]) nz++; }
        /* Several of this title's textures are bound at EXACTLY the end address
         * of an upload, so also sample the block immediately BELOW the bind
         * offset: if that holds the image, the bind is one whole texture high. */
        u32 nzb = 0, totb = 0;
        { u32 sz = w * h * bpp; u32 base = (off > sz) ? off - sz : 0;
          for (u32 i = 0; i < sz && i < 0x40000u; i += 61) { totb++; if (vm_base[base + i]) nzb++; } }
        long nearest = 0; u32 found = 0;
        if (!nz) {   /* empty: where IS the data? scan out from the bind offset */
            for (long d = 0x1000; d <= 0x1000000 && !found; d += 0x1000) {
                for (int s = 0; s < 2 && !found; s++) {
                    long a = (long)off + (s ? -d : d);
                    if (a < 0x1000) continue;
                    u32 c = 0;
                    for (u32 i = 0; i < 0x1000u; i += 61) if (vm_base[a + i]) c++;
                    if (c > 8) { nearest = (s ? -d : d); found = c; }
                }
            }
        }
        fprintf(stderr, "[TEXSRC] off=0x%08X %ux%u fmt=0x%02X bpp=%u nonzero=%u/%u"
                        "%s%+ld (page nonzero=%u)\n",
                off, w, h, fmt, bpp, nz, tot,
                nz ? "" : "  nearest data at ", nz ? 0L : nearest, found);
        fprintf(stderr, "[TEXSRC]    block BELOW bind (off-%u): nonzero=%u/%u%c",
                w * h * bpp, nzb, totb, 10);
        /* Walk DOWN in 4KB steps to the first populated page whose predecessor
         * is empty: that is where this texture's data actually begins, and the
         * delta from the bound offset is the rule we are missing. */
        { u32 step = 0x1000, prev_pop = 0; long start_delta = 0;
          for (long d = 0; d >= -(long)(w * h * bpp) * 2; d -= step) {
              u32 a = (u32)((long)off + d); u32 pop = 0;
              if (a < 0x1000) break;
              for (u32 i = 0; i < step; i += 53) if (vm_base[a + i]) pop++;
              if (!pop && prev_pop) { start_delta = d + step; break; }
              prev_pop = pop;
          }
          fprintf(stderr, "[TEXSRC]    data starts at off%+ld (level0=%u bytes)%c",
                  start_delta, w * h * bpp, 10); } } }
    if (slot < 0) slot = freeslot;
    VPTexSlot* t = &s_d3d.vp_tex[slot];
    /* The upload buffer's rows hold the DECODED image, so they are sized from
     * dst_row_bytes -- w * bpp is the source row, which is narrower for any
     * format rsx_texture_decode unpacks. */
    u32 pitch = (tl.dst_row_bytes + 255) & ~255u;
    int fresh = 0;
    const u32 _nfaces = cube ? 6u : 1u;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = vol ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h;
    td.DepthOrArraySize = cube ? 6 : (UINT16)depth;   /* cube = 6 array slices; volume = depth */
    td.MipLevels = (UINT16)levels;
    td.Format = dxfmt; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    /* A chained upload places every (face, level) subresource where D3D12
     * says it goes: subresource f*levels+l, rows RowPitch apart. Level 0 keeps
     * the single-level row pitch, so the per-face code below is unchanged. */
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT mip_fp[6 * RSX_MAX_TEXTURE_LEVELS];
    u64 mip_total = 0;
    if (levels > 1u) {
        s_d3d.device->lpVtbl->GetCopyableFootprints(s_d3d.device, &td, 0, _nfaces * levels,
                                                     0, mip_fp, NULL, NULL, &mip_total);
        if (!mip_total || mip_total == ~(u64)0 || mip_fp[0].Footprint.RowPitch != pitch) {
            fprintf(stderr, "[RSXTEXTURE] mip footprint failed %ux%u fmt=%02X levels=%u total=%llu pitch=%u/%u\n",
                    w, h, fmt, levels, (unsigned long long)mip_total, mip_fp[0].Footprint.RowPitch, pitch);
            abort();
        }
        /* Which classes the title chains: a linear (LN) chain's lower-level
         * packing is the one layout rule not cross-checked against hardware. */
        { static unsigned _n = 0; if (_n++ < 24)
            fprintf(stderr, "[RSXTEXMIP] off=0x%08X %ux%u fmt=0x%02X %s cube=%d mips=%u levels=%u bytes=%u\n",
                    key_off, w, h, fmt, dxt ? "block" : tl.swizzled ? "swizzled" : "linear",
                    cube, mips, levels, src_bytes); }
    }

    /* Also recreate when the CUBE-ness changes: a slot holding a 2D texture of
     * the same dimensions would otherwise be reused with 1 array slice while the
     * cube path copies 6 subresources and writes a 6x upload buffer -- which
     * crashes. */
    if (t->res && (t->w != w || t->h != h || t->fmt != fmt || t->cube != cube ||
                   (t->depth ? t->depth : 1u) != depth || (t->levels ? t->levels : 1u) != levels)) {
        if (t->res) s_srv_res_gen++;
        texture_slot_release(t);
    }
    if (!t->res) {
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        HRESULT hr = s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                &IID_ID3D12Resource, (void**)&t->res);
        if (FAILED(hr) || !t->res) texture_resource_fail(t, "default allocation", hr);
        D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = levels > 1u ? mip_total : (u64)pitch * (dxt ? blkrows : h) * (cube ? 6 : 1) * depth;
        bd.Height = 1; bd.DepthOrArraySize = 1;
        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&t->up);
        if (FAILED(hr) || !t->up) texture_resource_fail(t, "upload allocation", hr);
        D3D12_RESOURCE_ALLOCATION_INFO gpu, upload;
        s_d3d.device->lpVtbl->GetResourceAllocationInfo(s_d3d.device, &gpu, 0, 1, &td);
        s_d3d.device->lpVtbl->GetResourceAllocationInfo(s_d3d.device, &upload, 0, 1, &bd);
        if (!gpu.SizeInBytes || !upload.SizeInBytes || gpu.SizeInBytes == ~(u64)0 ||
            upload.SizeInBytes == ~(u64)0 || gpu.SizeInBytes > ~(u64)0 - upload.SizeInBytes ||
            s_d3d.vp_tex_bytes > ~(u64)0 - gpu.SizeInBytes - upload.SizeInBytes)
            texture_resource_fail(t, "allocation footprint", E_FAIL);
        t->allocation_bytes = gpu.SizeInBytes + upload.SizeInBytes;
        s_d3d.vp_tex_bytes += t->allocation_bytes;
        if (s_d3d.vp_tex_bytes > s_d3d.vp_tex_peak_bytes) s_d3d.vp_tex_peak_bytes = s_d3d.vp_tex_bytes;
        ++s_d3d.vp_tex_allocations;
        fresh = 1;
    }

    if (batch_ring_busy(t->upload_batch)) batch_ring_settle();   /* a copy still reads `up` */
    t->upload_batch = batch_ring_last() + 1u;
    void* mapped = NULL; D3D12_RANGE nr = {0,0};
    HRESULT map_hr = t->up->lpVtbl->Map(t->up, 0, &nr, &mapped);
    if (FAILED(map_hr) || !mapped) texture_resource_fail(t, "upload map", map_hr);
    { static int _tp=0; if (rsx_env_once("RTT_DUMP") && _tp++ < 6) {
        const u8* sp = vm_base + off;
        fprintf(stderr, "[TEXUP] off=0x%X fmt=0x%X row0:", off, fmt);
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[_b]);
        fprintf(stderr, "  row240:");
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[240*w*bpp+_b]);
        fprintf(stderr, "  mid:");
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[240*w*bpp+320*bpp+_b]);
        fprintf(stderr, "%s", "\n");
    } }
    /* Swizzled (LN bit 0x20 clear): texels live in Morton/Z-order, not rows.
     * Uploading them as linear rows produced the diagonal-stripe garbage on
     * LBP's loading screen (every texture there is 0x85 swizzled). POT dims
     * only -- the hardware requires that for swizzled textures anyway. */
    int swz = tl.swizzled;
    /* Cube textures store their 6 faces consecutively. Convert each into its own
     * slice of the upload buffer; the conversion below is unchanged and simply
     * runs once per face with off/mapped rebased. */
    const u32 _face_rows  = dxt ? blkrows : h;
    /* The face stride is NOT one mip-0 image: RSX stores each cube face as its
     * own complete mip pyramid, so face f starts a whole pyramid (128-byte
     * aligned) in. Assuming mip-0-sized strides made face 1 land inside face 0's
     * mip chain -- which is exactly what the dumps showed, every face after the
     * first a progressively smaller copy of the first. */
    rsx_texture_source_view upload_view;
    if (!rsx_texture_source_view_init(w,h,fmt,cube,mips,
                (UINT64_C(1)<<32)-off,&upload_view) ||
        (levels > 1u && !rsx_texture_source_view_extend(&upload_view,src_bytes,
                (UINT64_C(1)<<32)-off))) {
        fprintf(stderr,"[RSXTEXTURE] invalid upload source span\n");abort();
    }
    const u32 _face_bytes = (u32)upload_view.face_stride;
    const u32 _off0 = off; u8* const _map0 = (u8*)mapped;
    /* RSX_TEX_WATCH: armed before conversion reads the source. */
    u64 watch_armed = 0;
    u32 wspan = 0;
    if (texture_watch_on(retention)) {
        wspan = texture_watch_span(off, w, h, fmt, cube, mips, depth, levels, src_bytes);
        watch_armed = wspan ? vm_watch(off, wspan) : 0;
        ++s_tex_watch_counts.uploads;
    }
    for (u32 _f = 0; _f < _nfaces; _f++) {
    off    = _off0 + _f * _face_bytes;
    if (cube && rsx_env_once("CUBEDBG")) { u32 _s=0; const u8* _p = vm_base + off;
        for (u32 _i = 0; _i < _face_bytes; _i += 97) _s = _s*131 + _p[_i];
        fprintf(stderr, "[CUBEFACE] f=%u off=0x%X bytes=%u bpp=%u swz=%d csum=%08X%c",
                _f, off, _face_bytes, bpp, swz, _s, 10); }
    mapped = levels > 1u ? _map0 + mip_fp[(u64)_f * levels].Offset
                         : _map0 + (u64)_f * pitch * _face_rows;
    /* Pixel conversion -- deswizzle, channel order, block copy -- is RSX
     * semantics and lives in rsx_texture_layout.c, so a second backend gets
     * it by calling this rather than porting the loops again. */
    if (vol) {
        /* All depth slices, rows `pitch` apart and slices pitch*h (block rows: pitch*blkrows) apart --
         * the placed footprint the Texture3D copy below reads. */
        if ((u64)off + (u64)tl.face_bytes * depth > (UINT64_C(1) << 32) ||
            rsx_texture_decode_volume(mapped, pitch, pitch * (dxt ? blkrows : h), vm_base + off, w, h, depth, &tl,
                                      rsx_texture_argb_is_rgba()) != 0) {
            fprintf(stderr, "[RSXTEXTURE] 3D volume decode failed off=%08X %ux%ux%u fmt=%02X\n", off, w, h, depth, fmt);
            abort();
        }
    } else {
    rsx_texture_decode(mapped, pitch, vm_base + off, w, h, &tl,
                       rsx_texture_argb_is_rgba());
    /* Levels below 0, each decoded at its own size and layout into its own
     * placed footprint. Diagnostics below look at level 0 only. */
    for (u32 _l = 1; _l < levels; _l++) {
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* _fp = &mip_fp[(u64)_f * levels + _l];
        rsx_texture_decode(_map0 + _fp->Offset, _fp->Footprint.RowPitch,
                           vm_base + off + mip_lv[_l].offset, mip_lv[_l].w, mip_lv[_l].h,
                           &mip_lv[_l].tl, rsx_texture_argb_is_rgba());
    }
    }

    /* The diagnostics below only apply to the linear 8-bit case (Bink video
     * planes); they used to sit inside that branch of the conversion. */
    if (!tl.compressed && tl.bytes_per_texel == 1 && !tl.swizzled) {
        /* MOVIE_FIND=1: when a 640x360 movie plane uploads ZERO, scan a wide
         * guest window for the REAL frame (a 640-wide region with content) so
         * we learn where the video decode actually wrote vs where the texture
         * points -- ends the frame-buffer-address guessing. */
        if (rsx_env_once("MOVIE_FIND") && w == 640 && h == 360) {
            extern uint8_t* vm_base;
            const u8* here = vm_base + off;
            u32 hz = 0; for (u32 i=0;i<w*h;i+=137) if (here[i]) { hz=1; break; }
            static int _mf = 0;
            if (!hz && _mf++ < 3) {
                fprintf(stderr, "[movie-find] bound plane ea=0x%X is ZERO; full scan...\n", off);
                /* Scan FULL VRAM + main heap in 0x8000 steps for a 640x360
                 * content block -- NO early cap (the previous found<6 stopped in
                 * the low-VRAM display buffers before ever reaching the movie
                 * region ~0x40E80000). Report the near-plane hits explicitly so
                 * ring-desync (frame present at a DIFFERENT slot) is separable
                 * from decode-never-ran (region entirely zero). */
                struct { u32 lo, hi; const char* tag; } rng[] = {
                    {0x40000000u, 0x41000000u, "VRAM"}, {0x00100000u, 0x10000000u, "MAIN"},
                    {0x48000000u, 0x4A000000u, "BINK"} };  /* Bink working set (handle ~0x4849E760, SPU I/O 0x4847/0x4945) */
                u32 plane_lo = (off > 0x400000u) ? off - 0x400000u : 0;
                u32 plane_hi = off + 0x400000u;
                int found = 0, nearc = 0;
                for (int r = 0; r < (int)(sizeof(rng)/sizeof(rng[0])); r++) {
                    u32 best_a = 0, best_nz = 0; u32 best_span = 0;
                    for (u32 a = rng[r].lo; a + w*h < rng[r].hi; a += 0x8000) {
                        const u8* p = vm_base + a;
                        u32 nz = 0; u8 mn2 = 255, mx2 = 0;
                        for (u32 i = 0; i < w*h; i += 257) { u8 v = p[i]; if (v) nz++; if (v<mn2) mn2=v; if (v>mx2) mx2=v; }
                        u32 span = mx2 - mn2;
                        if (nz > best_nz) { best_nz = nz; best_a = a; best_span = span; }
                        if (nz > 400 && span > 60) {  /* looks like image content */
                            int isnear = (a >= plane_lo && a <= plane_hi);
                            if (isnear) nearc++;
                            if (found < 40)
                                fprintf(stderr, "[movie-find]   CONTENT @0x%08X (%s) nz=%u span=%u%s\n",
                                        a, rng[r].tag, nz, span, isnear ? " <== NEAR bound plane" : "");
                            found++;
                        }
                    }
                    /* Always report the densest block in this range even below the
                     * content threshold -- the MM intro fades in from black, so the
                     * real first frames are low-span and would otherwise be invisible. */
                    fprintf(stderr, "[movie-find]   %s best @0x%08X nz=%u span=%u%s\n",
                            rng[r].tag, best_a, best_nz, best_span,
                            (best_a >= plane_lo && best_a <= plane_hi) ? " <== NEAR bound plane" : "");
                    /* Dump the densest block as a 640x360 grayscale BMP so the
                     * "is this the decoded movie frame" question is answered by
                     * eye. One dump per range per process. */
                    if (best_nz > 400 && best_span > 40) {
                        static int _bd[4] = {0,0,0,0};
                        if (r < 4 && !_bd[r]) { _bd[r] = 1;
                            const u8* sp = vm_base + best_a;
                            char pn[128];
                            snprintf(pn, sizeof(pn), "binkscan_%s_%08X.bmp", rng[r].tag, best_a);
                            FILE* f = fopen(pn, "wb");
                            if (f) {
                                u32 rowb = w*3, rowp = (rowb+3)&~3u, fsz = 54 + rowp*h;
                                u8 hd[54] = {'B','M'};
                                hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                                hd[10]=54; hd[14]=40;
                                hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                                hd[26]=1; hd[28]=24;
                                fwrite(hd,1,54,f);
                                for (int y=(int)h-1; y>=0; y--) {
                                    const u8* srow = sp + (u64)y*w;
                                    for (u32 x=0;x<w;x++){ u8 px[3]; px[0]=px[1]=px[2]=srow[x]; fwrite(px,1,3,f); }
                                    { u8 z[3]={0,0,0}; fwrite(z,1,rowp-rowb,f); }
                                }
                                fclose(f);
                                fprintf(stderr, "[movie-find]   dumped %s\n", pn);
                            }
                        }
                    }
                }
                fprintf(stderr, "[movie-find]   total=%d near-plane=%d (window 0x%X..0x%X)\n",
                        found, nearc, plane_lo, plane_hi);
                if (!found) fprintf(stderr, "[movie-find]   no 640x360 content block (>thresh) found anywhere\n");
            }
        }
        /* TEX_SAVE=1: also dump wide B8 uploads (Bink video planes are B8 --
         * the Y plane IS the movie frame in grayscale) + a content stat, so
         * "is the decoder producing pixels" is answerable by looking at a BMP. */
        if (rsx_env_once("TEX_SAVE") && w >= 256) {
            static int _bs = 0;
            const u8* sp = vm_base + off;
            u32 nz = 0; u8 mn = 255, mx = 0;
            for (u32 i = 0; i < w * h; i += 17) {
                u8 v = sp[i]; if (v) nz++; if (v < mn) mn = v; if (v > mx) mx = v;
            }
            fprintf(stderr, "[TEXB8] off=0x%X %ux%u nz=%u/%u min=%u max=%u\n",
                    off, w, h, nz, (w * h) / 17, mn, mx);
            if (_bs < 8 && mx > mn) { _bs++;
                char pn[128];
                snprintf(pn, sizeof(pn), "texb8_%08X_%ux%u_%d.bmp", off, w, h, _bs);
                FILE* f = fopen(pn, "wb");
                if (f) {
                    u32 rowb = w * 3, rowp = (rowb + 3) & ~3u;
                    u32 fsz = 54 + rowp * h;
                    u8 hd[54] = {'B','M'};
                    hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                    hd[10]=54; hd[14]=40;
                    hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                    hd[26]=1; hd[28]=24;
                    fwrite(hd, 1, 54, f);
                    for (int y = (int)h - 1; y >= 0; y--) {
                        const u8* srow = sp + (u64)y * w;
                        for (u32 x = 0; x < w; x++) {
                            u8 px[3]; px[0]=px[1]=px[2]=srow[x];
                            fwrite(px, 1, 3, f);
                        }
                        { u8 z[3] = {0,0,0}; fwrite(z, 1, rowp - rowb, f); }
                    }
                    fclose(f);
                    fprintf(stderr, "[TEX_SAVE] %s\n", pn);
                }
            }
        }
    }
    /* TEX_SAVE=1: dump the first few converted ARGB uploads as BMPs (rgb +
     * alpha channel separately) -- ground-truth for "is the guest texture
     * wrong or is the sampling wrong" questions (wave's hue palette). */
    if (argb && _f + 1 == _nfaces && rsx_env_once("TEX_SAVE")) { static int _ts = 0; if (_ts < 8) { _ts++;
        /* For a cube, write every face: the point of the dump is to check the
         * assumed 6-face layout against the game's cubemap art. */
        for (u32 _face = 0; _face < _nfaces; _face++)
        for (int pass = 0; pass < 2; pass++) {
            char pn[128];
            if (_nfaces > 1)
                snprintf(pn, sizeof(pn), "cube_%08X_%ux%u_f%u_%s.bmp", _off0, w, h,
                         _face, pass ? "a" : "rgb");
            else
                snprintf(pn, sizeof(pn), "tex_%08X_%ux%u_%s.bmp", off, w, h,
                     pass ? "a" : "rgb");
            FILE* f = fopen(pn, "wb");
            if (f) {
                u32 rowb = w * 3, rowp = (rowb + 3) & ~3u;
                u32 fsz = 54 + rowp * h;
                u8 hd[54] = {'B','M'};
                hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                hd[10]=54; hd[14]=40;
                hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                hd[26]=1; hd[28]=24;
                fwrite(hd, 1, 54, f);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const u8* srow = _map0 + (u64)_face * pitch * _face_rows
                                     + (u64)y * pitch;
                    for (u32 x = 0; x < w; x++) {
                        u8 px[3];
                        if (pass) { px[0]=px[1]=px[2]=srow[x*4+3]; }
                        else { px[0]=srow[x*4+2]; px[1]=srow[x*4+1]; px[2]=srow[x*4+0]; }
                        fwrite(px, 1, 3, f);
                    }
                    { u8 z[3] = {0,0,0}; fwrite(z, 1, rowp - rowb, f); }
                }
                fclose(f);
                fprintf(stderr, "[TEX_SAVE] %s\n", pn);
            }
        }
    } }
    /* Observer-only source snapshot; cache hits and unchanged bindings are not
     * exhaustive draw coverage. A dump alone does not establish block ordering. */
    if (tl.compressed)
        rsx_capture_texture(vm_base,key_off,off,w,h,fmt,mips,_f,_face_bytes,pitch);
    /* TEX_AVGDBG=1: one line per distinct bound texture offset with its average
     * source colour. duck.tga is overwhelmingly yellow (avg ~243,191,23), so this
     * says whether the duck's image is bound at all -- and if it is, the duck is
     * being drawn somewhere and the question is where, not whether. */
    { static int avgd = -1;
      if (avgd < 0) { const char* e = getenv("TEX_AVGDBG"); avgd = e ? atoi(e) : 0; }
      if (avgd && !dxt && bpp == 4) {
        static u32 seen[64]; static int nseen = 0;
        int known = 0;
        for (int i2 = 0; i2 < nseen; i2++) if (seen[i2] == off) { known = 1; break; }
        if (!known && nseen < 64) {
            seen[nseen++] = off;
            /* Report the source as R,G,B,A -- the layout TEX_RGBA uploads (PSGL
             * writes GL_RGBA/UNSIGNED_INT_8_8_8_8, so bytes land R,G,B,A). Alpha
             * matters as much as colour here: a blended surface whose alpha is a
             * flat 255 renders opaque no matter how correct the blend state is. */
            u64 sr = 0, sg = 0, sb = 0, sa = 0; u32 cnt = 0, amin = 255, amax = 0;
            for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 37) {
                const u8* q = vm_base + off + i2;
                sr += q[0]; sg += q[1]; sb += q[2]; sa += q[3]; cnt++;
                if (q[3] < amin) amin = q[3];
                if (q[3] > amax) amax = q[3];
            }
            if (cnt) fprintf(stderr, "[TEXAVG] raw=0x%08X %4ux%-4u fmt=0x%02X"
                                     " avgRGBA=(%3u,%3u,%3u,%3u) alpha[%u..%u]%c",
                             key_off, w, h, fmt, (u32)(sr/cnt), (u32)(sg/cnt),
                             (u32)(sb/cnt), (u32)(sa/cnt), amin, amax, 10);
        }
      } }
    /* Content-identify the duck's texture so filters can say "duck". */
    if (!dxt && bpp == 4 && w == 512 && h == 512 && s_duck_raw != key_off) {
        u64 ar = 0, ag = 0, ab = 0; u32 n = 0;
        for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 211) {
            const u8* q = vm_base + off + i2;
            ar += q[0]; ag += q[1]; ab += q[2]; n++;
        }
        if (n && ar/n > 200 && ag/n > 140 && ab/n < 90) {
            s_duck_off = key_off;
            { static u32 last = 0; if (last != key_off) { last = key_off;
                fprintf(stderr, "[DUCKTEX] resolved=0x%08X identified by content%c", key_off, 10); } }
        }
    }
    /* TEX_HILITE=1: paint the duck's texture pure red. duck.tga is overwhelmingly
     * yellow (avg 243,191,23); with the R,G,B,A source order that is bytes
     * s[0] high, s[1] mid, s[2] low. Flooding it with an unmistakable colour
     * answers "where on screen is the duck drawn" directly, which neither the
     * vertex data nor a pixel count can. Diagnostic only. */
    { static int hil = -1;
      if (hil < 0) { const char* e = getenv("TEX_HILITE"); hil = e ? atoi(e) : 0; }
      if (hil && !dxt && bpp == 4 && w == 512 && h == 512) {
        u64 sr = 0, sg = 0, sb = 0; u32 cnt = 0;
        for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 37) {
            const u8* q = vm_base + off + i2;
            sr += q[0]; sg += q[1]; sb += q[2]; cnt++;
        }
        if (cnt) {
            u32 ar = (u32)(sr/cnt), ag = (u32)(sg/cnt), ab = (u32)(sb/cnt);
            if (ar > 200 && ag > 140 && ab < 90) {
                for (u32 y = 0; y < h; y++) {
                    u8* drow = (u8*)mapped + (u64)y * pitch;
                    for (u32 x = 0; x < w; x++) {
                        drow[x*4+0] = 0xFF; drow[x*4+1] = 0x00;
                        drow[x*4+2] = 0x00; drow[x*4+3] = 0xFF;
                    }
                }
                { static int _n = 0; if (_n++ < 4)
                    fprintf(stderr, "[TEXHILITE] duck texture off=0x%08X avg=(%u,%u,%u) -> red%c",
                            off, ar, ag, ab, 10); }
            }
        }
      } }
    /* TEX_MARKEMPTY=1: paint any texture whose guest source is entirely zero a
     * flat magenta instead of uploading the empty bytes. An unresolved texture
     * and a legitimately black surface are indistinguishable on screen, so this
     * says WHICH geometry is missing its image -- diagnostic only. */
    { static int mark = -1;
      if (mark < 0) { const char* e = getenv("TEX_MARKEMPTY"); mark = e ? atoi(e) : 0; }
      if (mark && !dxt) {
        u32 nz = 0, sz = w * h * bpp;
        for (u32 i2 = 0; i2 < sz && i2 < 0x40000u; i2 += 61) if (vm_base[off + i2]) nz++;
        if (!nz) {
            for (u32 y = 0; y < h; y++) {
                u8* drow = (u8*)mapped + (u64)y * pitch;
                for (u32 x = 0; x < w; x++) {
                    /* Pure RED. Magenta collided with this title's wall tint,
                     * so the marker was indistinguishable from real geometry. */
                    drow[x*4+0] = 0xFF; drow[x*4+1] = 0x00;
                    drow[x*4+2] = 0x00; drow[x*4+3] = 0xFF;
                }
            }
            { static int _n = 0; if (_n++ < 8)
                fprintf(stderr, "[TEXEMPTY] off=0x%08X %ux%u fmt=0x%02X -> magenta%c",
                        off, w, h, fmt, 10); }
        }
      } }
    }   /* end per-face conversion */
    off = _off0; mapped = _map0;
    t->up->lpVtbl->Unmap(t->up, 0, NULL);

    if (!fresh) {   /* reused resource: PSR -> COPY_DEST first */
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = t->res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = t->up;  src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format   = dxfmt;
    src.PlacedFootprint.Footprint.Width    = w;
    src.PlacedFootprint.Footprint.Height   = h;
    src.PlacedFootprint.Footprint.Depth    = depth;   /* 1 unless a 3D volume */
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    if (levels > 1u) {
        for (u32 _s = 0; _s < _nfaces * levels; _s++) {
            dst.SubresourceIndex = _s;         /* face * levels + level */
            src.PlacedFootprint  = mip_fp[_s];
            s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
        }
    } else
    for (u32 _f = 0; _f < _nfaces; _f++) {
        dst.SubresourceIndex        = _f;      /* cube face = array slice */
        src.PlacedFootprint.Offset  = (u64)_f * pitch * _face_rows;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
    }
    {
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }
    /* Only immutable per-draw SRV windows are bound. A legacy cache SRV at
     * 1+slot aliases those windows once the cache exceeds31 entries. */

    t->off = off; t->key = key_off; t->w = w; t->h = h; t->fmt = fmt;
    t->dxgi = (u32)dxfmt;   /* the decoded image's format, from the layout */
    t->cube = cube; t->depth = depth; t->used = 1; t->mips = mips; t->last_use = serial;
    t->levels = levels;
    s_vp_tex_hint[vp_tex_hint_hash(key_off, w, h, fmt, cube)] = (u32)slot + 1u;
    if (retention) texture_retention_trim();
    t->csum = TEX_CSUM(vm_base + off, src_bytes);
    /* A write during conversion can separate the upload from its fingerprint.
     * Require a new upload at the next validation even if the hashes match. */
    t->watch_epoch = watch_armed && !vm_clean_since(off, wspan, watch_armed)
                   ? UINT64_MAX : watch_armed;
    #undef TEX_CSUM
    return slot;
}

static int vp_upload_tex_slot(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips, u32 depth)
{
    if (s_tex_watch > 0) {
        const char* stats = rsx_env_once("RSX_TEX_WATCH_STATS");
        if (stats && stats[0] == '1') texture_watch_report();
    }
    if (!texture_profile_on()) return vp_upload_tex_slot_impl(off,w,h,fmt,cube,mips,depth,NULL);
    rsx_texture_profile_call call;
    rsx_texture_profile_begin(&call,&s_texture_profile,texture_profile_clock,NULL);
    int result = vp_upload_tex_slot_impl(off,w,h,fmt,cube,mips,depth,&call);
    rsx_texture_profile_finish(&call,result);
    return result;
}

/* ---------------------------------------------------------------------------
 * Render-to-texture: offscreen RT pool.
 *
 * Draws/clears targeting a non-display surface (SET_SURFACE_COLOR_xOFFSET
 * not registered via cellGcmSetDisplayBuffer) render into a pooled RGBA8
 * texture keyed by the surface's resolved vm offset; a later draw binding a
 * texture at that offset samples the RT directly instead of guest memory.
 * RGBA8 for every RT (even half-float guest surfaces) keeps the existing
 * PSO/RTV formats -- values clamp to [0,1], which demosaic's RGB data fits.
 * -----------------------------------------------------------------------*/

/* Snapshot the VP constant bank + viewport epilogue for one draw into its
 * vp_cb slot. Runs at record time so every draw keeps the constants that
 * were live when the guest issued it. */
/* Write this draw's PSConstants (b1) slot: fp_constants[n] followed by
 * fp_alpha, snapshotted at RECORD time from the guest ucode. Values go in as
 * raw u32 bit patterns -- signed zero, infinities and NaN payloads must
 * survive verbatim (sanitizing them into an arbitrary colour is a silent
 * data change). n is the decompiler's per-instruction CONST slot count, so
 * the layout here matches the compiled shader's fp_constants[N] exactly;
 * N==0 still consumes one dummy slot, which fp_alpha sits after. */
/* Fog. A fragment program that reads FOGC gets the factor the hardware
 * derives from the vertex program's fog coordinate (o5.x) with the fog mode
 * and the two fog params. The decompiler wraps FOGC reads in rsx_fogc(),
 * which evaluates the mode carried here: fp_alpha.y = mode code (0 = raw
 * coordinate, as before), fp_alpha.z/.w = the two params. RSX_FOG=0 sends
 * code 0. RSX_FOG_LAYOUT=1 broadcasts the factor to all four lanes instead
 * of (coordinate, factor, 0, 0). The record sites copy mode/params from
 * rsx_state into the draw record inline (no helper), so the check fixtures
 * that compile those functions need nothing new. */
static void rsx_fog_b1(u32* alpha_slot, const D3D12DrawRecord* dr)
{
    static int on = -1, layout = -1;
    if (on < 0) { const char* e = getenv("RSX_FOG"); on = !(e && e[0] == '0'); }
    if (layout < 0) { const char* e = getenv("RSX_FOG_LAYOUT"); layout = e && e[0] == '1'; }
    float code = 0.0f;
    if (on) switch (dr->fog_mode) {
        case 0x2601u: code = 1.0f; break;   /* LINEAR */
        case 0x0800u: code = 2.0f; break;   /* EXP */
        case 0x0801u: code = 3.0f; break;   /* EXP2 */
        case 0x0802u: code = 4.0f; break;   /* EXP_ABS */
        case 0x0803u: code = 5.0f; break;   /* EXP2_ABS */
        case 0x0804u: code = 6.0f; break;   /* LINEAR_ABS */
        default: code = 0.0f; break;
    }
    if (code != 0.0f && layout) code += 8.0f;
    memcpy(alpha_slot + 1, &code, 4);
    memcpy(alpha_slot + 2, &dr->fog_p0, 4);
    memcpy(alpha_slot + 3, &dr->fog_p1, 4);
}

static void vp_record_fp_b1(u32 slot, D3D12DrawRecord* dr)
{
    if (!s_d3d.vp_fpcb_mapped || slot >= MAX_DRAWS || !dr || !dr->fp_addr) return;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int, u32);
    u32* ks = (u32*)((char*)s_d3d.vp_fpcb_mapped
        + ((u64)s_d3d.vp_parity * MAX_DRAWS + slot) * VP_FPCB_STRIDE);
    u32 foff = cellGcmResolveLocated((dr->fp_addr & 0x3u) == 1, dr->fp_addr & ~0x3u);
    static rsx_fp_constant_block blk;  /* 32 KB scratch; record path is single-threaded */
    rsx_fp_const_result fpk = { 0u, NULL };
    u32 n = 0;
    if (vm_base && foff != 0xFFFFFFFFu) {
        /* Collect from the record's ucode snapshot when it verifies: those
         * are the bytes the PSO for this draw is built from, so the b1 slot
         * always matches the compiled fp_constants[N]. A live re-read of a
         * recycled ucode address collected the NEXT program's bytes (or
         * nothing) -- MotorStorm's bloom blur served 0 of its 20 weights and
         * multiplied every tap by zero. A snapshot is collected once: its
         * bytes do not change, so each later draw takes the result of the
         * slot's first draw. */
        const VPFP_snap* snap = vp_fp_snap_entry(dr->fp_snap, foff);
        rsx_fp_const_cache_resolve(snap ? &s_fp_const_cache[dr->fp_snap - 1] : NULL,
                                   snap ? snap->bytes : vm_base + foff,
                                   VP_FP_UCODE_MAX, VP_FPCB_MAX_CONSTS, &blk,
                                   rsx_fp_collect_constants, &fpk);
        n = fpk.count;                 /* 0: malformed; the PSO build refuses it too */
    }
    if (n > VP_FPCB_MAX_CONSTS) {
        /* Storing past the slot would alias the next draw's constants. The
         * PSO for this shape is refused at compile time with the same bound;
         * mark the record so replay knows the slot is not valid. */
        static u32 seen[8]; static int ns = 0; int known = 0;
        for (int i = 0; i < ns; i++) if (seen[i] == dr->fp_addr) known = 1;
        if (!known && ns < 8) { seen[ns++] = dr->fp_addr;
            printf("[FP] b1 snapshot refused (fp=0x%08X): %u inline constants"
                   " exceed the slot (%u max)\n",
                   dr->fp_addr, n, (u32)VP_FPCB_MAX_CONSTS); }
        dr->fp_const_n = 0xFFFFu;
        n = 0;
    } else {
        dr->fp_const_n = n;
        if (n) memcpy(ks, fpk.values, (size_t)n * 16u);
    }
    /* fp_alpha.x: the alpha-test reference. It decodes per surface colour
     * format (fp16/32 targets carry real float bits), and can animate per
     * draw without touching the PSO. */
    static int no_at = -1;
    if (no_at < 0) no_at = rsx_env_once("NO_ALPHATEST") ? 1 : 0;
    float ref = no_at
        ? 0.0f : rsx_fp_alpha_ref(dr->alpha_ref_raw, dr->rt_fmt);
    u32 shader_n = n ? n : 1u;          /* N==0 emits fp_constants[1] */
    memcpy(ks + shader_n * 4u, &ref, 4);
    rsx_fog_b1(ks + shader_n * 4u, dr);
    /* FPK_DBG=1: the constants as the shader will see them. A program whose
     * only output is fp_constants[0].xxxx renders black if those constants
     * never arrive, which looks identical to geometry that never
     * rasterised. */
    { static int fk = -1; if (fk < 0) fk = getenv("FPK_DBG") ? 1 : 0;
      static int cnt = 0;
      if (fk && cnt < 12) { cnt++;
          const float* kf = (const float*)ks;
          fprintf(stderr, "[FPK] fp=0x%08X n=%u k0=(%g %g %g %g) k1=(%g %g %g %g)"
                          " alpha_ref=%g%c",
                  dr->fp_addr, n,
                  kf[0], kf[1], kf[2], kf[3],
                  kf[4], kf[5], kf[6], kf[7], ref, 10); }
      /* distinct fragment programs seen -- if every draw shares one,
       * SET_SHADER_PROGRAM is not being tracked per draw. */
      if (fk) { static u32 seen[16]; static int ns2 = 0; int f = 0;
          for (int q = 0; q < ns2; q++) if (seen[q] == dr->fp_addr) f = 1;
          if (!f && ns2 < 16) { seen[ns2++] = dr->fp_addr;
              fprintf(stderr, "[FPK] distinct fp #%d = 0x%08X%c", ns2, dr->fp_addr, 10); } } }
}

/* Serve the PSO's build-time constants into a draw's b1 slot. Used when the
 * record path's re-read of the guest ucode address no longer matches the
 * bytes the shader was compiled from: the compiled program reads
 * fp_constants[pso_n], and the only values that can be right are the ones
 * collected at build time (see VPFPEntry.k). MotorStorm's blur family
 * (fp 0x740BC1/0x7401C1) hit this: the PSO compiled with 20 inline consts,
 * while every record-time re-collect of the recycled ucode slot found 0 --
 * weights served as zeros, so the bloom chain wrote uniform black. */
static void vp_serve_pso_consts(u32 slot, D3D12DrawRecord* dr, u32 pso_n)
{
    if (!s_d3d.vp_fpcb_mapped || !dr || !dr->fp_addr ||
        slot >= MAX_DRAWS || !pso_n ||
        pso_n > VP_FPCB_MAX_CONSTS || s_pso_k_n != pso_n)
        return;
    u32* ks = (u32*)((char*)s_d3d.vp_fpcb_mapped
        + ((u64)s_d3d.vp_parity * MAX_DRAWS + slot) * VP_FPCB_STRIDE);
    memcpy(ks, s_pso_k, (size_t)pso_n * 16u);
    /* fp_alpha rides the slot after fp_constants[pso_n] (see
     * vp_record_fp_b1): rewrite it so the served layout is self-consistent. */
    float ref = rsx_env_once("NO_ALPHATEST") ? 0.0f
              : rsx_fp_alpha_ref(dr->alpha_ref_raw, dr->rt_fmt);
    memcpy(ks + (size_t)pso_n * 4u, &ref, 4);
    rsx_fog_b1(ks + (size_t)pso_n * 4u, dr);
    dr->fp_const_n = pso_n;
    { static u32 seen[8]; static int ns = 0; int known = 0;
      for (int i = 0; i < ns; i++) if (seen[i] == dr->fp_addr) known = 1;
      if (!known && ns < 8) { seen[ns++] = dr->fp_addr;
          fprintf(stderr, "[FP] b1 served from PSO build snapshot"
                          " (fp=0x%08X, %u consts; guest ucode bytes"
                          " diverged from the build)%c",
                  dr->fp_addr, pso_n, 10); } }
}

#include "rsx_d3d12_sampler_tables.inc"
#include "rsx_d3d12_native_depth.inc"

/* ---- AVX2 copy of a constant slot: begin ------------------------------ */
/* RSX_SLOT_AVX2 is 1 where the compiler has the target attribute for AVX2
 * and the processor is x86-64. Elsewhere the copy of a slot stays memcpy. */
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
#define RSX_SLOT_AVX2 1
#define RSX_TARGET_AVX2 __attribute__((target("avx2")))
#else
#define RSX_SLOT_AVX2 0
#define RSX_TARGET_AVX2
#endif
/* RSX_CB_SLOT_AVX2=1 (default 0): vp_record_slot_write copies the vertex
 * constant bank into the b0 slot of a record with 32-byte AVX2 loads and
 * stores. The bytes of the slot are those of memcpy. The path needs AVX2 of
 * the processor and of its state save (XCR0), a size that is a multiple of
 * 32, and two ranges that do not overlap. Each other copy is the memcpy of
 * the caller. The off path is one cached branch. */
static int vp_slot_copy_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = rsx_env_once("RSX_CB_SLOT_AVX2"); v = e ? atoi(e) != 0 : 0; }
    return v;
}
/* AVX2 support, cached once per process: CPUID leaf 1 reports OSXSAVE and
 * AVX, XCR0 enables the XMM and YMM state, and CPUID leaf 7 reports AVX2.
 * The check uses inline asm, as rsx_vplan_f16c does: the build enables no
 * -mavx2, and the cpuid header function is not part of this file. */
static int vp_cpu_avx2(void)
{
    static int avx2 = -1;
    if (avx2 < 0) {
#if RSX_SLOT_AVX2
        u32 a = 0, b = 0, c = 0, d = 0;
        __asm__("cpuid" : "+a"(a), "+c"(c), "=b"(b), "=d"(d));
        avx2 = 0;
        const u32 max_leaf = a;   /* leaf 0 answers the largest leaf; a changes below */
        if (a >= 1u) {
            a = 1u; c = 0;
            __asm__("cpuid" : "+a"(a), "+c"(c), "=b"(b), "=d"(d));
            if ((c & (1u << 28)) && (c & (1u << 27))) {
                u32 lo, hi;
                __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
                if (((((u64)hi << 32) | lo) & 6u) == 6u && max_leaf >= 7u) {
                    a = 7u; c = 0;   /* ECX is the sub-leaf of leaf 7: an input */
                    __asm__("cpuid" : "+a"(a), "+c"(c), "=b"(b), "=d"(d));
                    avx2 = (b & (1u << 5)) != 0u;
                }
            }
        }
#else
        avx2 = 0;
#endif
    }
    return avx2;
}
/* The loop of the AVX2 path: 32-byte loads and stores of a range that is a
 * multiple of 32 bytes. */
RSX_TARGET_AVX2 static void vp_slot_copy_avx2(unsigned char* dst, const unsigned char* src, size_t bytes)
{
#if RSX_SLOT_AVX2
    typedef unsigned long long rsx_slot_v4du __attribute__((__vector_size__(32), __aligned__(4), may_alias));
    rsx_slot_v4du* out = (rsx_slot_v4du*)dst;
    const rsx_slot_v4du* in = (const rsx_slot_v4du*)src;
    for (size_t i = 0, n = bytes / 32u; i < n; i++) out[i] = in[i];
#else
    (void)dst; (void)src; (void)bytes;
#endif
}
/* 1 when the AVX2 path copied bytes from src to dst. 0 when the caller
 * copies with memcpy: the switch is off, the processor has no AVX2, or the
 * size is not a multiple of 32, or the two ranges overlap. */
static int vp_slot_copy(unsigned char* dst, const unsigned char* src, size_t bytes)
{
    static int mode = -1;
    if (mode < 0) mode = vp_slot_copy_on() && vp_cpu_avx2();
    if (!mode || bytes % 32u) return 0;
    const uintptr_t d = (uintptr_t)dst, s = (uintptr_t)src;
    if (d < s + bytes && s < d + bytes) return 0;
    vp_slot_copy_avx2(dst, src, bytes);
    return 1;
}
/* ---- AVX2 copy of a constant slot: end -------------------------------- */

/* RSX_VP_CONST_EXTENT=1 (default 0): a record copies the registers its vertex
 * program reads (vp_hlsl_const_extent), and no other: not the whole bank of a
 * first record, and not the registers above the extent that the guest has
 * written. The registers past the extent of a slot then hold what an older
 * record left there. No draw reads them: a reused slot needs the same vertex
 * program (vp_cb_equal). Every register a shader reads has the same value as
 * without the switch; the other bytes of the slot differ. */
static int vp_const_extent_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = rsx_env_once("RSX_VP_CONST_EXTENT"); v = e ? atoi(e) != 0 : 0; }
    return v;
}
/* One past the last register the program of vs_idx reads: the whole bank when
 * no program is known. */
static u32 vp_const_extent(int vs_idx)
{
    const int extent = vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n
                     ? s_d3d.vp_vs[vs_idx].c_extent : s_d3d.vp_c_extent;
    return extent > 0 ? (u32)extent : RSX_MAX_VERTEX_CONSTANTS;
}

static void vp_record_slot_write(u32 slot, int vs_idx, D3D12DrawRecord* dr)
{
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!s_d3d.vp_cb_mapped || !st || slot >= MAX_DRAWS) return;
    (void)vs_idx;
    /* FP inline constants + alpha reference (b1). */
    vp_record_fp_b1(slot, dr);
    char* dst = (char*)s_d3d.vp_cb_mapped
        + ((u64)s_d3d.vp_parity * MAX_DRAWS + slot) * VP_CB_STRIDE;
    /* Only the registers the guest has written reach the slot. The state is
     * zero above vertex_constants_hi (SET_TRANSFORM_CONSTANT is its only
     * writer), and the slot is zero above the mark as well: its first record
     * copies the whole bank, the mark never decreases, and the projection
     * fallback below rewrites c0..c15 only. A new heap has no whole-copied
     * slot. Render path is single-threaded. RSX_VP_CONST_EXTENT=1 sets n to
     * the registers the vertex program reads instead (vp_const_extent_on). */
    { static u8 whole[RSX_DRAWS_LIMIT * RSX_BATCH_RING_MAX]; static u32 mark; static void* heap;
      const u32 top = st->vertex_constants_hi < RSX_MAX_VERTEX_CONSTANTS
                   ? st->vertex_constants_hi + 1u : RSX_MAX_VERTEX_CONSTANTS;
      if (mark < top) mark = top;
      if (heap != s_d3d.vp_cb_mapped) { heap = s_d3d.vp_cb_mapped; memset(whole, 0, sizeof whole); }
      u8* w = &whole[s_d3d.vp_parity * MAX_DRAWS + slot];
      u32 n = RSX_MAX_VERTEX_CONSTANTS;
      if (*w) n = mark < 16u ? 16u : mark;
      else *w = 1;
      if (vp_const_extent_on()) n = vp_const_extent(vs_idx);
      if (!vp_slot_copy((unsigned char*)dst, (const unsigned char*)st->vertex_constants, (size_t)n * 16u))
          memcpy(dst, st->vertex_constants, (size_t)n * 16u); }
    { static int cap = -1, seen = 0;
      if (cap < 0) { const char* e = getenv("VP_MVP"); cap = e ? atoi(e) : 0; }
      if (cap && seen < cap) {
          seen++;
          const float* c = (const float*)dst;
          int last_nz = -1;
          for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS * 4; i++)
              if (c[i] > 1e-9f || c[i] < -1e-9f) last_nz = i / 4;
          fprintf(stderr, "[VPMVP] slot=%u lastNZ=c%d  c260=(%g %g %g %g) c467=(%g %g %g %g)\n",
                  slot, last_nz,
                  c[260*4+0], c[260*4+1], c[260*4+2], c[260*4+3],
                  c[467*4+0], c[467*4+1], c[467*4+2], c[467*4+3]);
      } }
    { static const char* dc = (const char*)1; static u32 wantc = 0; static int dbg_n = 0;
      if (dc == (const char*)1) { dc = getenv("RSX_DBG_CB");
                                  wantc = dc ? (u32)strtoul(dc, NULL, 16) : 0; }
      if (wantc && dr && dr->tex[0].raw == wantc && dbg_n < 4) {
          dbg_n++;
          const float* vpx_dbg = (const float*)(dst + RSX_MAX_VERTEX_CONSTANTS * 16);
          const float* c = (const float*)dst;
          fprintf(stderr, "[DUCKCB] slot=%u vs_idx=%d posscale=(%g %g %g) posoffset=(%g %g %g)%c",
                  slot, vs_idx, vpx_dbg[0], vpx_dbg[1], vpx_dbg[2],
                  vpx_dbg[4], vpx_dbg[5], vpx_dbg[6], 10);
          for (int r = 256; r <= 259; r++)
              fprintf(stderr, "[DUCKCB]   c%d=(%g %g %g %g)%c", r,
                      c[r*4+0], c[r*4+1], c[r*4+2], c[r*4+3], 10);
      } }

    /* Viewport epilogue (see the render_frame notes this logic came from):
     * x/y identity, z lane remaps GL clip z when the guest programs one. */
    float* vpx = (float*)(dst + RSX_MAX_VERTEX_CONSTANTS * 16);
    const float* vs_ = st->viewport_scale;
    const float* vo_ = st->viewport_offset;
    float vpx0 = 1.0f, vpx1 = 1.0f, vpx2 = 1.0f, vpx3 = 1.0f;
    float vpx4 = 0.0f, vpx5 = 0.0f, vpx6 = 0.0f, vpx7 = 0.0f;
    if (vs_[2] != 0.0f) { vpx2 = vs_[2]; vpx6 = vo_[2]; }
    /* DBG_ZOOM=<k> with DBG_CENTER="cx,cy": a debug camera applied in CLIP space. */
    { static int z = -1; static float k = 1.0f, cx = 0.0f, cy = 0.0f;
      if (z < 0) { const char* e = getenv("DBG_ZOOM");
                   k = e ? (float)atof(e) : 1.0f;
                   z = (e && k > 0.0f) ? 1 : 0;
                   const char* ce = rsx_env_once("DBG_CENTER");
                   if (ce) { double a = 0, b = 0; sscanf(ce, "%lf,%lf", &a, &b);
                             cx = (float)a; cy = (float)b; } }
      if (z) { float ux = cx, uy = cy;
               static int lock = -1;
               if (lock < 0) { const char* le = getenv("DBG_LOCK"); lock = le ? atoi(le) : 0; }
               if (lock && s_lock_valid) { ux = s_lock_x; uy = s_lock_y; }
               vpx0 = k; vpx1 = k; vpx4 = -ux * k; vpx5 = -uy * k; } }

    /* Garbage-projection fallback (vkcube; see the original comment).
     * Read c00 from cached st->vertex_constants, never from WC dst. */
    int uses_c03 = (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n)
                       ? s_d3d.vp_vs[vs_idx].uses_c03 : s_d3d.vp_uses_c03;
    float c00 = st->vertex_constants[0][0];
    int garbage = !(c00 > 0.0f && c00 < 8.0f);
    static int vp_nofix = -1, vp_fix = -1;
    if (vp_nofix < 0) vp_nofix = rsx_env_once("VP_NOFIXPROJ") ? 1 : 0;
    if (vp_fix < 0)   vp_fix   = rsx_env_once("VP_FIXPROJ")   ? 1 : 0;
    if (vp_nofix) garbage = 0;
    if ((garbage && uses_c03) || vp_fix) {
        { static int _fb = 0; if (_fb++ < 6)
            printf("[VPFB] fallback proj on draw slot %u (c00=%g vs_idx=%d)\n",
                   slot, c00, vs_idx); }
        float* c = (float*)dst;
        for (int i = 0; i < 16; i++) c[i] = 0.0f;
        c[0]=1.358f; c[5]=2.414f; c[11]=1.0f;
        c[10]=1.0f/99.0f; c[14]=-1.0f/99.0f;
        vpx2 = 1.0f; vpx6 = 0.0f;
    }
    vpx[0] = vpx0; vpx[1] = vpx1; vpx[2] = vpx2; vpx[3] = vpx3;
    vpx[4] = vpx4; vpx[5] = vpx5; vpx[6] = vpx6; vpx[7] = vpx7;
}

/* vp_record_slot_write above writes the bytes of one constant slot from the
 * state and the record. The two record steps come first here. The group fast
 * path of the native pass (issue 333, np_join_draw) writes the slot of a
 * joined draw with vp_record_slot_write alone. */
static void vp_record_cb(u32 slot, int vs_idx, D3D12DrawRecord* dr)
{
    guest_sampler_record(dr);
    native_depth_clear(dr);
    vp_record_slot_write(slot, vs_idx, dr);
}

/* Which offscreen surface (if any) does the current RSX state render to?
 * Returns 0 for a display buffer (backbuffer), else the surface's RAW RSX
 * offset. RTs are keyed by raw offset -- a texture bound at the same raw
 * offset is the same buffer (surface and texture registers share the offset
 * space; location bits differ but one title doesn't alias local vs main at
 * one offset), which sidesteps guessing the surface's context DMA location. */
#define CPU_SURFACE_CAPACITY s_d3d.off_rt_cap
#include "rsx_cpu_surface.inc"
#include "rsx_deform_surface.inc"

#include "rsx_surface_samples.h"

static u32 current_rt_off(u32* out_w, u32* out_h, u32 out_mrt[3])
{
    extern int cellGcmOffsetIsDisplay(u32 offset);
    const rsx_state* st = s_d3d.current_rsx_state;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_mrt) out_mrt[0] = out_mrt[1] = out_mrt[2] = 0;
    if (!st) return 0;
    /* SET_SURFACE_COLOR_TARGET: 1 = A, 2 = B, 0x13 = MRT1 (A+B),
     * 0x17 = MRT2 (A+B+C), 0x1F = MRT3 (A+B+C+D). */
    int sel = (st->color_target == 2) ? 1 : 0;
    u32 raw = st->surface_color_offset[sel];
    if (out_mrt) {
        if (st->color_target >= 0x13) out_mrt[0] = st->surface_color_offset[1];
        if (st->color_target >= 0x17) out_mrt[1] = st->surface_color_offset[2];
        if (st->color_target >= 0x1F) out_mrt[2] = st->surface_color_offset[3];
    }
    { static int _rs = -1; if (_rs < 0) _rs = getenv("RT_SEQDBG") ? 1 : 0;
      static u32 _last = 0; static int _n2 = 0;
      if (_rs && st->surface_color_offset[0] != _last && _n2 < 400000) {
          _last = st->surface_color_offset[0]; _n2++;
          fprintf(stderr, "[RTSEQ] #%d -> 0x%X%c", _n2, _last, 10); } }
    { static int _ro = -1; if (_ro < 0) _ro = getenv("RT_OFFDBG") ? 1 : 0;
      static u32 _seen[32]; static int _ns = 0;
      if (_ro) { u32 _k = st->surface_color_offset[0] ^ (st->color_target << 24)
                        ^ (st->surface_clip_w << 8) ^ st->surface_format;
        int _f = 0; for (int _i = 0; _i < _ns; _i++) if (_seen[_i] == _k) _f = 1;
        if (!_f && _ns < 32) { _seen[_ns++] = _k;
        fprintf(stderr, "[RTOFF] fmt=0x%X tgt=0x%X off[0]=0x%X off[1]=0x%X zeta=0x%X clip=%ux%u disp=%d -> 0x%X\n",
                st->surface_format, st->color_target, st->surface_color_offset[0], st->surface_color_offset[1],
                st->surface_zeta_offset, st->surface_clip_w, st->surface_clip_h,
                cellGcmOffsetIsDisplay(raw), cellGcmOffsetIsDisplay(raw) ? 0 : raw); } } }
    if (cellGcmOffsetIsDisplay(raw)) return 0;
    /* RT_DISPLAY_BY_SIZE=1: also treat a single-target surface whose clip
     * exactly matches the display resolution as the backbuffer.
     *
     * cellGcmSetDisplayBuffer only registers the buffers the FLIP may point at;
     * a guest is free to render into a different surface of the same size and
     * flip to it later (PSGL does). Matching offsets alone then classifies every
     * draw as offscreen, has_display stays 0, and render_frame() -- which is
     * what draws ALL recorded geometry -- is never called. The backbuffer shows
     * only the clear, which looks exactly like "nothing rasterizes". */
    { static int _bs = -1; if (_bs < 0) _bs = getenv("RT_DISPLAY_BY_SIZE") ? 1 : 0;
      if (_bs && st->color_target < 0x13 &&
          st->surface_clip_w == s_d3d.width && st->surface_clip_h == s_d3d.height)
          return 0; }
    /* Surface clip dims when sane; else the window size. Any size works --
     * passes draw normalized full-surface quads -- this only picks resolution. */
    u32 w = st->surface_clip_w, h = st->surface_clip_h;
    /* A deformation target of the CPU buffer keeps its clip size (4096 x 4096).
     * RSX_DEFORM_TARGETS=auto lists it here, at its first set-up. */
    rsx_deform_note_target(raw, st->surface_format, st->surface_color_pitch[sel],
                           st->surface_clip_w, st->surface_clip_h);
    if (!rsx_deform_true_size(raw) && (!w || w > 2048 || !h || h > 2048)) { w = 0; h = 0; }
    if (w && h && !rsx_surface_sample_extent(st->surface_format,w,h,&w,&h)) {
        fprintf(stderr,"[RSXAA] Unsupported surface layout 0x%X\n",st->surface_format);
        abort();
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return raw;
}

/* RSX surface colour format (SET_SURFACE_FORMAT bits [4:0]) -> DXGI. Float
 * targets matter: wave's water height maps store SIGNED values (F_W16..),
 * demosaic's differential planes likewise -- RGBA8 clamps them to zero. */
static DXGI_FORMAT rsx_surface_dxgi(u32 fmt)
{
    switch (fmt & 0x1F) {
    case 0x0B: return DXGI_FORMAT_R16G16B16A16_FLOAT; /* F_W16Z16Y16X16 */
    case 0x0C: return DXGI_FORMAT_R32G32B32A32_FLOAT; /* F_W32Z32Y32X32 */
    case 0x0D: return DXGI_FORMAT_R32_FLOAT;          /* F_X32          */
    default:   return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

/* ---- Constant slot reuse and state-equal draw merge ----------------------
 * RSX_CB_REUSE=1 (default): a record whose constant bytes equal those of the
 * previous record of the batch binds the constant slots of that record. No
 * copy of the 8,448 + 2,304 bytes.
 * RSX_DRAW_MERGE=1 (default): a TRIANGLES draw with the whole GPU state of
 * the previous record of the batch, whose vertices follow those of that
 * record without a gap, adds its vertices to that record. One GPU draw for
 * both. The guest draws stay intact.
 * A merge always needs equal constant bytes, with or without RSX_CB_REUSE. */
static int cb_reuse_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = rsx_env_once("RSX_CB_REUSE"); v = e ? atoi(e) != 0 : 1; }
    return v;
}
static int draw_merge_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = rsx_env_once("RSX_DRAW_MERGE"); v = e ? atoi(e) != 0 : 1; }
    return v;
}
/* 1 when vp_record_cb copies the guest bank as it is into b0. The debug
 * camera, the forced fallback projection and the RSX_VP_RAW descriptor block
 * in the b0 tail make the slot differ from the bank. */
static int cb_copy_is_plain(void)
{
    static int v = -1;
    if (v < 0) v = !rsx_env_once("DBG_ZOOM") && !rsx_env_once("VP_FIXPROJ") && !vp_raw_on();
    return v;
}
/* 1 when the fallback projection of vp_record_cb rewrites c0..c15 of b0. */
static int cb_fallback_projection(const rsx_state* st, int vs_idx)
{
    static int nofix = -1;
    if (nofix < 0) nofix = rsx_env_once("VP_NOFIXPROJ") ? 1 : 0;
    const float c00 = st->vertex_constants[0][0];
    if (nofix || (c00 > 0.0f && c00 < 8.0f)) return 0;
    const int uses_c03 = (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n)
                             ? s_d3d.vp_vs[vs_idx].uses_c03 : s_d3d.vp_uses_c03;
    return uses_c03 != 0;
}
/* 1 when b1 of dr follows from its record fields alone: no fragment program,
 * no b1 buffer, no memory read, or a verified snapshot of the program. A live
 * read of the guest program bytes can change after the record. */
static int vp_b1_fixed(const D3D12DrawRecord* dr)
{
    if (!s_d3d.vp_fpcb_mapped || !dr->fp_addr) return 1;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    const u32 foff = cellGcmResolveLocated((dr->fp_addr & 0x3u) == 1, dr->fp_addr & ~0x3u);
    if (!vm_base || foff == 0xFFFFFFFFu) return 1;
    return dr->fp_snap != 0 && vp_fp_snap_entry(dr->fp_snap, foff) != NULL;
}
/* s_cb_last_bank is a copy of the guest constant bank in cached memory. The
 * constant slot of a record in the upload heap holds the bank as it was at
 * its record, but that heap is write-combined, so a read of it is slow.
 * The copy is compared instead.
 *   s_cb_bank_seq    the guest write counter at the last update of the copy
 *   s_cb_bank_fresh  1 when the copy holds the whole bank of that moment
 *   s_cb_bank_ok     1 when the copy also holds the bytes of the constant
 *                    slot of the last record of the batch */
static u32 s_cb_bank_seq;
static int s_cb_bank_fresh, s_cb_bank_ok;
static float s_cb_last_bank[RSX_MAX_VERTEX_CONSTANTS][4];
/* The constant slots up to the high-water mark of the state. A slot at or
 * above the mark has no write in the state. */
static u32 vp_bank_top(const rsx_state* st)
{
    return st->vertex_constants_hi < RSX_MAX_VERTEX_CONSTANTS
         ? st->vertex_constants_hi + 1u : RSX_MAX_VERTEX_CONSTANTS;
}
/* The copy becomes the whole bank: the slots up to the mark, and zero above
 * it, as the state is. */
static void vp_bank_store(const rsx_state* st)
{
    const u32 top = vp_bank_top(st);
    memcpy(s_cb_last_bank, st->vertex_constants, (size_t)top * 16u);
    memset(s_cb_last_bank + top, 0, (RSX_MAX_VERTEX_CONSTANTS - top) * 16u);
    s_cb_bank_seq = st->vertex_constants_seq;
    s_cb_bank_fresh = 1;
}
/* RSX_CB_BANK_SKIP=1 (default 0): the walk of vp_bank_sync reads the sequence
 * numbers of four registers with one 16-byte load and steps over each block
 * without a write since the last update. The registers the walk visits, their
 * order and the result are those of the walk without the switch: a block
 * passes only when none of its four loaded numbers is a write, and the walk
 * reads each number of a block that does not pass again, one register at a
 * time. The sequence numbers have one writer at a time: the thread of the
 * walk writes them before the draw (the FIFO drain under its lock, or the
 * walk of the native pass). */
static int vp_bank_skip_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = rsx_env_once("RSX_CB_BANK_SKIP"); v = e ? atoi(e) != 0 : 0; }
    return v;
}
#if defined(__SSE2__)
#include <emmintrin.h>
/* 1 when none of the four sequence numbers at seq is a write after base. The
 * subtraction and the signed compare are those of the walk of one register.
 * A number above base in any lane sets its mask bits, so a block with a
 * mixed read does not pass, and the walk reads its four numbers again. */
static inline int vp_bank_block_clean(const u32* seq, u32 base)
{
    __m128i numbers;
    memcpy(&numbers, seq, 16);
    const __m128i written = _mm_cmpgt_epi32(_mm_sub_epi32(numbers, _mm_set1_epi32((int)base)),
                                            _mm_setzero_si128());
    return _mm_movemask_epi8(written) == 0;
}
#endif
/* The copy takes each constant slot the guest wrote since its last update.
 * Returns 0 when one of them held other bytes, so the copy stopped being the
 * bytes of the last slot. No write returns at once. A counter that went
 * backwards belongs to a new state: the copy starts again. The signed
 * difference survives the wrap of the counter. */
static int vp_bank_sync(const rsx_state* st)
{
    if (st->vertex_constants_seq == s_cb_bank_seq) return 1;
    if (!s_cb_bank_fresh || (int32_t)(st->vertex_constants_seq - s_cb_bank_seq) < 0) {
        vp_bank_store(st);
        return 0;
    }
    int equal = 1;
    const u32 top = vp_bank_top(st);
    u32 i = 0;
#if defined(__SSE2__)
    if (vp_bank_skip_on()) {
        for (; i + 4u <= top; i += 4u) {
            if (vp_bank_block_clean(&st->vertex_constants_slot_seq[i], s_cb_bank_seq)) continue;
            for (u32 k = i; k < i + 4u; k++) {
                if ((int32_t)(st->vertex_constants_slot_seq[k] - s_cb_bank_seq) <= 0) continue;
                if (memcmp(s_cb_last_bank[k], st->vertex_constants[k], 16u)) equal = 0;
                memcpy(s_cb_last_bank[k], st->vertex_constants[k], 16u);
            }
        }
    }
#endif
    for (; i < top; i++) {
        if ((int32_t)(st->vertex_constants_slot_seq[i] - s_cb_bank_seq) <= 0) continue;
        if (memcmp(s_cb_last_bank[i], st->vertex_constants[i], 16u)) equal = 0;
        memcpy(s_cb_last_bank[i], st->vertex_constants[i], 16u);
    }
    s_cb_bank_seq = st->vertex_constants_seq;
    return equal;
}
/* 1 when the constant bytes of a new record dr equal those of the previous
 * record pv: the same vertex program (it decides which slots the shader
 * reads), the same fragment program snapshot, alpha reference, fog and
 * viewport depth lane, and each guest constant written since the record of
 * pv equal to the bytes of the slot of pv. */
static int vp_cb_equal(const D3D12DrawRecord* pv, const D3D12DrawRecord* dr,
                       const rsx_state* st, int vs_idx)
{
    if (!s_d3d.vp_cb_mapped || !cb_copy_is_plain() || cb_fallback_projection(st, vs_idx)) return 0;
    if (pv->vs_idx != dr->vs_idx || !pv->cb_stable) return 0;
    if (dr->fp_addr != pv->fp_addr || dr->fp_snap != pv->fp_snap ||
        dr->alpha_ref_raw != pv->alpha_ref_raw || dr->rt_fmt != pv->rt_fmt ||
        dr->fog_mode != pv->fog_mode || dr->fog_p0 != pv->fog_p0 || dr->fog_p1 != pv->fog_p1 ||
        !vp_b1_fixed(dr)) return 0;
    u32 epilogue[2];
    memcpy(epilogue, &st->viewport_scale[2], 4);
    memcpy(epilogue + 1, &st->viewport_offset[2], 4);
    if (pv->vp_epilogue[0] != epilogue[0] || pv->vp_epilogue[1] != epilogue[1]) return 0;
    /* The copy holds the bytes of the slot of pv. Each slot written since
     * that record has them or starts the slot of the next new record. */
    if (!s_cb_bank_ok) return 0;
    s_cb_bank_ok = vp_bank_sync(st);
    return s_cb_bank_ok;
}
/* The constant slots of a new record at index slot: its own, written by
 * vp_record_cb, or those of the previous record of the batch when the bytes
 * repeat (RSX_CB_REUSE). */
static void vp_record_cb_reuse(u32 slot, D3D12DrawRecord* dr)
{
    const rsx_state* st = s_d3d.current_rsx_state;
    D3D12DrawRecord* pv = slot ? &s_d3d.draws[slot - 1u] : NULL;
    if (cb_reuse_on() && st && pv && pv->is_vp && !pv->is_clear &&
        vp_cb_equal(pv, dr, st, dr->vs_idx)) {
        dr->cb_slot = pv->cb_slot;
        guest_sampler_record(dr);
        native_depth_clear(dr);
        dr->fp_const_n = pv->fp_const_n;
        dr->cb_stable = 1;
        if (pass_profile_on()) pass_of(dr)->reused++;
    } else {
        dr->cb_slot = slot;
        vp_record_cb(slot, dr->vs_idx, dr);
        dr->cb_stable = (u8)vp_b1_fixed(dr);
        /* The slot of this record holds the bank as it is now. */
        if (st) {
            if (s_cb_bank_fresh) vp_bank_sync(st);
            else vp_bank_store(st);
            s_cb_bank_ok = 1;
        }
    }
    if (st) {
        memcpy(dr->vp_epilogue, &st->viewport_scale[2], 4);
        memcpy(dr->vp_epilogue + 1, &st->viewport_offset[2], 4);
    }
}
/* RSX_SEG_MERGE=1 (default): a draw that passes every rule of the merge but
 * does not follow the last range of the previous record in memory becomes an
 * extra segment of that record. The record then draws once per range. */
static int seg_merge_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = rsx_env_once("RSX_SEG_MERGE"); v = e ? atoi(e) != 0 : 1; }
    return v;
}
/* One vertex range of a record in its vertex buffer: a byte offset, the
 * buffer (0 = the upload ring, n = vertex cache arena n-1) and a count. */
/* cb_slot: the constant slot the range draws with (issue 333). A range of
 * the record itself, or of a merged draw, has the slot of the record
 * (RSX_SEG_CB_RECORD). A range of a joined draw of the native pass has a
 * slot of its own. */
#define RSX_SEG_CB_RECORD 0xFFFFFFFFu
typedef struct {
    u32 vb_byte_offset;
    u32 vb_buf;
    u32 vertex_count;
    u32 cb_slot;
} RsxDrawSegment;
/* The extra segments of the records of the frame, in record order. The pool
 * empties when the record array empties (render_frame). A record keeps its
 * index range when the frame reorders its records. A full pool ends the
 * merges of new ranges: the draw then keeps its own record. */
#define RSX_DRAW_SEGS_MAX 65536u
static RsxDrawSegment s_draw_segs[RSX_DRAW_SEGS_MAX];
static u32 s_draw_seg_count;
/* Group fast path of the native pass (issue 333): the constant slots of the
 * joined draws, from the top of the bank down. The records grow from slot 0
 * and stop below these slots (ensure_draw_record_capacity). The counter
 * empties with the segment pool in render_frame, when the frame half
 * changes: the slot of a half is written again two frames later. */
static u32 s_join_slots;
/* Range i of a record: 0 is the record itself, 1..seg_count its extra
 * segments. Returns 0 when i is out of range. */
static int vp_seg_at(const D3D12DrawRecord* dr, u32 i, u32* off, u32* buf, u32* verts)
{
    if (!i) { *off = dr->vb_byte_offset; *buf = dr->vb_buf; *verts = dr->vertex_count; return 1; }
    if (i > dr->seg_count) return 0;
    const RsxDrawSegment* seg = &s_draw_segs[dr->seg_first + i - 1u];
    *off = seg->vb_byte_offset; *buf = seg->vb_buf; *verts = seg->vertex_count;
    return 1;
}
/* The constant slot range i of the record draws with: the slot of the
 * record, or the slot of a joined draw of the native pass (issue 333). */
static u32 vp_seg_cb_slot(const D3D12DrawRecord* dr, u32 i)
{
    if (i && s_draw_segs[dr->seg_first + i - 1u].cb_slot != RSX_SEG_CB_RECORD)
        return s_draw_segs[dr->seg_first + i - 1u].cb_slot;
    return dr->cb_slot;
}
/* 1 when dr samples a surface that its record writes. A merged record takes
 * one feedback snapshot and one depth pack before its first draw, so such a
 * draw keeps its own record. */
static int vp_draw_reads_own_target(const D3D12DrawRecord* dr)
{
    const unsigned mask = guest_sampler_record_mask(dr);
    for (unsigned u = 0; u < 16; u++) {
        if (!(mask & (1u << u)) || !dr->tex[u].set) continue;
        const u32 raw = dr->tex[u].raw;
        if (raw && (raw == dr->rt_off || raw == dr->rt_mrt[0] || raw == dr->rt_mrt[1] ||
                    raw == dr->rt_mrt[2] || raw == dr->zeta_off)) return 1;
    }
    return 0;
}
/* The refusal rules of vp_draw_merge, in the order of its tests. mr1..mr11 of
 * rsx_pass.csv count them per pass under RSX_PASS_PROFILE. */
enum { MR_RECORD = 1, MR_TRIPLES, MR_LAYOUT, MR_CONTIGUOUS, MR_PROGRAM, MR_RASTER, MR_TARGETS,
       MR_RESOURCES, MR_CPU_SURFACE, MR_FEEDBACK, MR_CONSTANTS };
/* Counts one refusal of vp_draw_merge in the pass of the refused draw. */
static int merge_refused(D3D12DrawRecord* dr, int rule)
{
    if (pass_profile_on()) pass_of(dr)->refused[rule - 1]++;
    return 0;
}
/* RSX_DRAW_MERGE: add the vertices of the new record dr to the previous
 * record of the batch. dr has all its record fields and no constant slot.
 * Returns 1 when the caller drops dr. A draw that is not a vertex program
 * draw of an expanded triangle list, or with the switch off, is not a
 * candidate: no rule counts it. The guest primitive is not a condition:
 * QUADS, TRIANGLE_STRIP and TRIANGLE_FAN reach the record sites as expanded
 * triangle lists. Each test refuses for one rule, so the first failed rule
 * gets the count. The two calls with an effect stay where they were:
 * guest_sampler_record before the compare of the samplers, and vp_cb_equal
 * last. */
static int vp_draw_merge(D3D12DrawRecord* dr, u32 first, u32 count, int indexed, u32 primitive)
{
    if (!draw_merge_on() || !s_d3d.draw_count) return 0;
    D3D12DrawRecord* pv = &s_d3d.draws[s_d3d.draw_count - 1u];
    const rsx_state* st = s_d3d.current_rsx_state;
    /* Rule 1: the previous record and this one are vertex program draws of
     * expanded triangle lists without an index buffer. */
    if (!st || !pv->is_vp || pv->is_clear || pv->topology != RSX_TOPOLOGY_TRIANGLES ||
        !dr->is_vp || dr->is_clear || dr->topology != RSX_TOPOLOGY_TRIANGLES ||
        pv->index_count || dr->index_count) return merge_refused(dr, MR_RECORD);
    /* The last range of the previous record: the record itself, or its last
     * extra segment. */
    u32 tail_off, tail_buf, tail_verts;
    vp_seg_at(pv, pv->seg_count, &tail_off, &tail_buf, &tail_verts);
    /* Rule 2: the vertex counts of that range and of this draw are multiples of 3. */
    if (tail_verts % 3u || dr->vertex_count % 3u) return merge_refused(dr, MR_TRIPLES);
    /* Rule 3: the same vertex layout. */
    if (pv->vb_stride != dr->vb_stride || pv->textured != dr->textured) return merge_refused(dr, MR_LAYOUT);
    /* Rule 4: the vertices follow those of the last range without a gap, or
     * (RSX_SEG_MERGE) start a new segment of the record while the pool has
     * room. joined: the ranges of the record stay one range in memory. */
    const int contiguous = tail_buf == dr->vb_buf &&
        (u64)tail_off + (u64)tail_verts * pv->vb_stride == dr->vb_byte_offset;
    if (!contiguous && (!seg_merge_on() || s_draw_seg_count >= RSX_DRAW_SEGS_MAX))
        return merge_refused(dr, MR_CONTIGUOUS);
    const int joined = contiguous && !pv->seg_count;
    /* Rule 5: program and control. */
    if (pv->fp_ctrl != dr->fp_ctrl || pv->alpha_ctl != dr->alpha_ctl) return merge_refused(dr, MR_PROGRAM);
    /* Rule 6: raster, blend and depth. */
    if (pv->cull != dr->cull || pv->bias_key != dr->bias_key || pv->cmask != dr->cmask ||
        pv->blend != dr->blend || pv->blend_key != dr->blend_key || pv->ds_key != dr->ds_key ||
        pv->stencil_ref != dr->stencil_ref) return merge_refused(dr, MR_RASTER);
    /* Rule 7: targets and viewport. */
    if (pv->rt_off != dr->rt_off || memcmp(pv->rt_mrt, dr->rt_mrt, sizeof dr->rt_mrt) ||
        pv->rt_w != dr->rt_w || pv->rt_h != dr->rt_h || pv->rt_fmt != dr->rt_fmt ||
        pv->zeta_off != dr->zeta_off || pv->vp_x != dr->vp_x || pv->vp_y != dr->vp_y ||
        pv->vp_w != dr->vp_w || pv->vp_h != dr->vp_h) return merge_refused(dr, MR_TARGETS);
    /* Rule 8: the texture units, and below the samplers. */
    if (memcmp(pv->tex, dr->tex, sizeof dr->tex)) return merge_refused(dr, MR_RESOURCES);
    /* Rule 9: the CPU surface inputs. A draw that reads one, or that the
     * CPU deformation paints, needs the vertices of its record in one range
     * of memory: such a draw joins ranges only. */
    if (memcmp(pv->cpu_address, dr->cpu_address, sizeof dr->cpu_address) ||
        memcmp(pv->cpu_pitch, dr->cpu_pitch, sizeof dr->cpu_pitch) ||
        (!joined && ((dr->cpu_address[0] | dr->cpu_address[1] | dr->cpu_address[2] | dr->cpu_address[3]) ||
                     (deform_on() && s_deform.buffer)))) return merge_refused(dr, MR_CPU_SURFACE);
    guest_sampler_record(dr);
    if (memcmp(pv->sampler, dr->sampler, sizeof dr->sampler)) return merge_refused(dr, MR_RESOURCES);
    /* Rule 10: no read of a surface that the record writes. */
    if (vp_draw_reads_own_target(dr)) return merge_refused(dr, MR_FEEDBACK);
    /* Rule 11: the same programs and the constant bytes (vp_cb_equal). */
    if (!vp_cb_equal(pv, dr, st, dr->vs_idx)) return merge_refused(dr, MR_CONSTANTS);
    /* Merged: one record, one constant slot, one GPU draw per range. */
    const u32 prior_vertices = pv->vertex_count + pv->seg_verts;
    if (joined) {
        pv->vertex_count += dr->vertex_count;
    } else if (contiguous) {
        s_draw_segs[pv->seg_first + pv->seg_count - 1u].vertex_count += dr->vertex_count;
        pv->seg_verts += dr->vertex_count;
    } else {
        if (!pv->seg_count) pv->seg_first = s_draw_seg_count;
        RsxDrawSegment* seg = &s_draw_segs[s_draw_seg_count++];
        seg->vb_byte_offset = dr->vb_byte_offset; seg->vb_buf = dr->vb_buf;
        seg->vertex_count = dr->vertex_count;
        seg->cb_slot = RSX_SEG_CB_RECORD;
        pv->seg_verts += dr->vertex_count;
        pv->seg_count++;
    }
    pv->begin_epoch = dr->begin_epoch;
    /* A stream continuation appends to the record itself, so it needs a
     * record without extra segments. */
    s_d3d.merge_prev_draw = (primitive == RSX_PRIMITIVE_TRIANGLES && !pv->seg_count);
    s_d3d.merge_first_end = first + count;
    rsx_deform_capture(pv, first, count, indexed, primitive, prior_vertices);
    if (pass_profile_on()) pass_of(pv)->merged++;
    return 1;
}
/* RSX_SEG_INDIRECT (default 1): the ranges of a record are drawn by one
 * ExecuteIndirect per buffer, in place of one DrawInstanced per range.
 * RSX_SEG_INDIRECT=0 keeps the loop of draws. */
static int seg_indirect_on(void)
{
    const char* e = rsx_env_once("RSX_SEG_INDIRECT");
    return e ? atoi(e) != 0 : 1;
}
/* The argument ring: D3D12_DRAW_ARGUMENTS (vertex count, 1, start vertex,
 * 0), 16 bytes each, in a committed upload heap that the runtime maps, as
 * the constant slots. Each segment shares the lifetime of the vertex
 * upload segment with the same index. The ring empties
 * with the records at the end of the frame. */
#define RSX_DRAW_ARGS_MAX 131072u
#define RSX_DRAW_ARG_BYTES 16u
static u8* s_draw_args_cpu;
static u32 s_draw_arg_count;
/* The byte offset of the argument first of this half in the ring. */
static u64 vp_draw_args_offset(u32 first)
{
    return ((u64)s_d3d.vp_parity * RSX_DRAW_ARGS_MAX + first) * RSX_DRAW_ARG_BYTES;
}
/* Writes the arguments of the ranges at, at + 1, ... of the record dr into
 * the ring while they are in the buffer of range at and draw with the
 * constants of range at (vp_seg_cb_slot). Each argument is
 * (vertex count, 1, start vertex, 0). The start is the index of the vertex
 * in the buffer. The vertex upload places a range at a multiple of the
 * vertex stride, so the index is an integer. Returns the count written: 0
 * when the ring is full or when the start of a range is not an integer.
 * Then the caller draws the ranges one by one. */
static u32 vp_seg_args(const D3D12DrawRecord* dr, u32 at, u32* buf)
{
    u32 off, verts, range_buf, n = 0;
    if (!vp_seg_at(dr, at, &off, buf, &verts) || s_draw_arg_count >= RSX_DRAW_ARGS_MAX) return 0;
    while (vp_seg_at(dr, at + n, &off, &range_buf, &verts) && range_buf == *buf &&
           vp_seg_cb_slot(dr, at + n) == vp_seg_cb_slot(dr, at) &&
           s_draw_arg_count + n < RSX_DRAW_ARGS_MAX) {
        if (off % dr->vb_stride) {
            static int noted = 0;
            if (!noted) { noted = 1; fprintf(stderr, "[RSXSEG] a vertex range does not start at a vertex: drawn one by one\n"); }
            break;
        }
        u32* arg = (u32*)(s_draw_args_cpu + vp_draw_args_offset(s_draw_arg_count + n));
        arg[0] = verts; arg[1] = 1u; arg[2] = off / dr->vb_stride; arg[3] = 0u;
        n++;
    }
    return n;
}
/* End of the constant slot reuse and the draw merge. */

/* ---- Group fast path of the native pass (issue 333): begin -------------
 * The consumer (the native shadow pass consumer section at the end of this
 * file) gives the draws after the first of a group to np_join_draw in place
 * of the draw callback. A group holds draws whose state is equal but for
 * the constant block, so a joined draw needs constants of its own: it
 * becomes one more range of the record of the group, with a constant slot
 * of its own (RsxDrawSegment.cb_slot), and the replay binds that slot before
 * the draw of the range. The record path of the first draw of the group
 * stays as it is. Each function returns 0 when the draw cannot join: the
 * consumer then gives the draw to the draw callback. */
/* RSX_NO_CB_SLOT: no slot free above the records. */
#define RSX_NO_CB_SLOT 0xFFFFFFFFu
/* A constant slot for a joined draw, from the top of the bank, or
 * RSX_NO_CB_SLOT. The new slot must stay above the slots the records can
 * take later in this frame (ensure_draw_record_capacity keeps the records
 * below MAX_DRAWS - s_join_slots). */
static u32 np_join_slot_new(void)
{
    if (MAX_DRAWS - 1u - s_join_slots <= s_d3d.draw_count) return RSX_NO_CB_SLOT;
    return MAX_DRAWS - 1u - s_join_slots++;
}
/* The vertices of an indexed TRIANGLES draw that joins: the vertex cache
 * upload of the record path (vc_upload, kind 0, in the arena). The layout
 * is the one the record path of the group selected. Returns the vertex
 * count; 0 leaves the draw to the draw callback. */
u32 np_join_upload(const rsx_state* st, u32 first, u32 count, u32* rec, u32* buf)
{
    if (!st || !count || count > MAX_VERTICES || !vc_enabled()) return 0;
    return vc_upload(st, first, count, 0, 0, rec, buf);
}
/* Adds one range (rec, buf, verts) to the last record as a joined draw.
 * host_epoch is the begin epoch of the last draw that took the draw
 * callback: the record must be the one that draw made or merged into, so a
 * first draw that made no record leaves the group to the callback. The
 * rules of vp_draw_merge hold through the group: one state but for the
 * constants. Checked here: rule 1 (records), rule 2 (triples), the vertex
 * program (the layout comes from it) and rule 9 (CPU surfaces). Returns 1
 * when the draw joined. */
int np_join_draw(const rsx_state* st, u32 host_epoch, u32 rec, u32 buf, u32 verts)
{
    if (!st || !verts || !s_d3d.draw_count || !seg_merge_on() ||
        s_draw_seg_count >= RSX_DRAW_SEGS_MAX) return 0;
    D3D12DrawRecord* pv = &s_d3d.draws[s_d3d.draw_count - 1u];
    if (pv->begin_epoch != host_epoch) return 0;
    /* RSX_VP_CONST_EXTENT=1: a slot then holds the registers of one vertex
     * program, and the slot of a joined draw changes program between frames. */
    if (vp_const_extent_on()) return 0;
    if (!pv->is_vp || pv->is_clear || pv->index_count || pv->topology != RSX_TOPOLOGY_TRIANGLES ||
        verts % 3u || pv->vb_stride != s_vp_layout.stride) return 0;
    const int vs = vp_get_vs(st);
    const int same_program = vs == pv->vs_idx;
    vp_vs_unref(vs);
    if (!same_program) return 0;
    if (pv->cpu_address[0] | pv->cpu_address[1] | pv->cpu_address[2] | pv->cpu_address[3] ||
        (deform_on() && s_deform.buffer)) return 0;
    const u32 slot = np_join_slot_new();
    if (slot == RSX_NO_CB_SLOT) return 0;
    const rsx_state* const saved = s_d3d.current_rsx_state;
    s_d3d.current_rsx_state = st;
    vp_record_slot_write(slot, pv->vs_idx, pv);
    s_d3d.current_rsx_state = saved;
    RsxDrawSegment* seg = &s_draw_segs[s_draw_seg_count++];
    seg->vb_byte_offset = rec; seg->vb_buf = buf; seg->vertex_count = verts;
    seg->cb_slot = slot;
    if (!pv->seg_count) pv->seg_first = s_draw_seg_count - 1u;
    pv->seg_count++;
    pv->seg_verts += verts;
    /* A stream continuation needs a record without extra segments. */
    s_d3d.merge_prev_draw = 0;
    return 1;
}
/* ---- Group fast path of the native pass (issue 333): end ---------------- */
/* RSX_SEG_INDIRECT: the argument ring of the indirect draws and their
 * command signature, created at the first record that needs them. The ring
 * is an upload heap: it is in the generic read state, which covers an
 * indirect argument buffer, as long as it exists. 1 when both are ready. */
static ID3D12Resource* s_draw_args_res;
static D3D12_GPU_VIRTUAL_ADDRESS s_draw_args_gpu;
static int vp_draw_args_ready(void)
{
    if (s_draw_args_res) return 1;
    if (!s_draw_signature) {
        D3D12_INDIRECT_ARGUMENT_DESC arg;
        D3D12_COMMAND_SIGNATURE_DESC sd;
        memset(&arg, 0, sizeof arg);
        arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        memset(&sd, 0, sizeof sd);
        sd.NumArgumentDescs = 1;
        sd.pArgumentDescs = &arg;
        sd.ByteStride = RSX_DRAW_ARG_BYTES;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommandSignature(s_d3d.device, &sd, NULL,
                &IID_ID3D12CommandSignature, (void**)&s_draw_signature))) return 0;
    }
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (u64)vp_segments() * RSX_DRAW_ARGS_MAX * RSX_DRAW_ARG_BYTES;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* resource = NULL;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
            D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void**)&resource)) || !resource) return 0;
    D3D12_RANGE nr = {0, 0}; void* mapped = NULL;
    const HRESULT hr = resource->lpVtbl->Map(resource, 0, &nr, &mapped);
    if (FAILED(hr) || !mapped) { resource->lpVtbl->Release(resource); return 0; }
    s_draw_args_res = resource;
    s_draw_args_cpu = (u8*)mapped;
    s_draw_args_gpu = resource->lpVtbl->GetGPUVirtualAddress(resource);
    return 1;
}

/* off_rt_find runs for every target and texture unit of every draw, twice a
 * frame, and most texture offsets are not render targets, so a scan of the
 * whole pool usually ran to its end. An open-addressed index of the live
 * slots answers instead, exactly as the scan would: live = res set, the
 * lowest slot wins an offset. It is rebuilt on the next lookup after any
 * change to a slot's res or off (off_rt_changed, called right after each such
 * write in off_rt_get) and whenever the pool array or its capacity differs
 * from the one it was built over. Without memory for the index the scan runs.
 * The lookup also keeps the answer of the previous lookup: draws repeat one
 * offset (a target over consecutive records, a texture on the next unit), and
 * over a fresh index the answer is a function of the offset alone. */
static struct {
    const OffRT* pool;     /* the pool and capacity it was built over */
    int          cap;
    int          stale;
    unsigned     mask;     /* size - 1, a power of two at least twice cap */
    u32*         key;      /* RSX offset; 0 = empty */
    int*         slot;
    u32          last_off;  /* the previous lookup over a fresh index, 0 = none */
    int          last_slot; /* what it answered */
} s_off_rt_index = {NULL, 0, 1, 0, NULL, NULL, 0, 0};

static void off_rt_changed(void) { s_off_rt_index.stale = 1; s_srv_res_gen++; }   /* the rebuild clears the memo */

static unsigned off_rt_index_home(u32 off)
{
    return (unsigned)((off * 0x9E3779B97F4A7C15ull) >> 32) & s_off_rt_index.mask;
}

static int off_rt_index_build(void)
{
    const int cap = s_d3d.off_rt_cap;
    unsigned size = 16;
    while (size < 2u * (unsigned)cap) size <<= 1;
    if (size - 1u != s_off_rt_index.mask || !s_off_rt_index.key) {
        u32* key = (u32*)malloc(size * sizeof(u32));
        int* slot = (int*)malloc(size * sizeof(int));
        if (!key || !slot) { free(key); free(slot); return 0; }
        free(s_off_rt_index.key); free(s_off_rt_index.slot);
        s_off_rt_index.key = key; s_off_rt_index.slot = slot;
        s_off_rt_index.mask = size - 1u;
    }
    memset(s_off_rt_index.key, 0, size * sizeof(u32));
    for (int i = 0; i < cap; i++) {
        const u32 off = s_d3d.off_rt[i].off;
        if (!s_d3d.off_rt[i].res || !off) continue;
        unsigned h = off_rt_index_home(off);
        while (s_off_rt_index.key[h] && s_off_rt_index.key[h] != off) h = (h + 1u) & s_off_rt_index.mask;
        if (!s_off_rt_index.key[h]) { s_off_rt_index.key[h] = off; s_off_rt_index.slot[h] = i; }
    }
    s_off_rt_index.pool = s_d3d.off_rt;
    s_off_rt_index.cap = cap;
    s_off_rt_index.stale = 0;
    s_off_rt_index.last_off = 0;
    return 1;
}

static int off_rt_find(u32 off)
{
    if (!off) return -1;
    if ((s_off_rt_index.stale || s_off_rt_index.pool != s_d3d.off_rt ||
         s_off_rt_index.cap != s_d3d.off_rt_cap) && !off_rt_index_build()) {
        for (int i = 0; i < s_d3d.off_rt_cap; i++)
            if (s_d3d.off_rt[i].res && s_d3d.off_rt[i].off == off) return i;
        return -1;
    }
    /* Draws repeat one offset: a target over consecutive records, a texture on
     * the next unit. Over a fresh index the answer is a function of the offset
     * alone, so the previous answer holds. off_rt_changed and the build clear it. */
    if (off == s_off_rt_index.last_off) return s_off_rt_index.last_slot;
    s_off_rt_index.last_off = off;
    s_off_rt_index.last_slot = -1;
    for (unsigned h = off_rt_index_home(off); s_off_rt_index.key[h]; h = (h + 1u) & s_off_rt_index.mask)
        if (s_off_rt_index.key[h] == off) {
            s_off_rt_index.last_slot = s_off_rt_index.slot[h];
            return s_off_rt_index.slot[h];
        }
    return -1;
}

/* Grow before replay. Slot indices stay fixed, so recorded texture indices
 * remain valid. A full frame must not lose its later render targets. */
static int off_rt_grow(void)
{
    int old_cap = s_d3d.off_rt_cap;
    int cap = old_cap ? old_cap * 2 : INITIAL_OFF_RTS;
    const int limit = MAX_DRAWS * (4 + 16); /* targets plus resident inputs */
    if (cap > limit) cap = limit;
    if (cap <= old_cap) return -1;
    ID3D12DescriptorHeap* heap = NULL;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = (UINT)cap;
    if (FAILED(s_d3d.device->lpVtbl->CreateDescriptorHeap(
            s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&heap)))
        return -1;
    OffRT* pool = (OffRT*)realloc(s_d3d.off_rt, (size_t)cap * sizeof(OffRT));
    if (!pool) { heap->lpVtbl->Release(heap); return -1; }
    memset(pool + old_cap, 0, (size_t)(cap - old_cap) * sizeof(OffRT));
    s_d3d.off_rt = pool;
    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &rh);
    UINT inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (int i = 0; i < old_cap; i++) {
        if (pool[i].res)
            s_d3d.device->lpVtbl->CreateRenderTargetView(
                s_d3d.device, pool[i].res, NULL, rh);
        rh.ptr += inc;
    }
    wait_for_gpu_required();
    if (s_d3d.rt_rtv_heap) s_d3d.rt_rtv_heap->lpVtbl->Release(s_d3d.rt_rtv_heap);
    s_d3d.rt_rtv_heap = heap;
    s_d3d.off_rt_cap = cap;
    off_rt_changed();
    return 0;
}

/* Ensure an RT resource and its CPU RTV exist. SRVs live in draw tables. */
static int off_rt_get(u32 off, u32 w, u32 h, u32 rsx_fmt, u32 guest_pitch)
{
    if (!off || !s_d3d.rt_rtv_heap || !s_d3d.srv_heap) return -1;
    if (!w) w = s_d3d.width;
    if (!h) h = s_d3d.height;
    DXGI_FORMAT want_fmt = rsx_surface_dxgi(rsx_fmt);
    /* RT_FORCE_RGBA8=1: allocate every offscreen target as R8G8B8A8 rather than
     * its native format. A title whose final composite reads a half-float
     * surface cannot be shown with a plain CopyTextureRegion, and giving it an
     * 8-bit target costs HDR precision but makes the composite a same-format
     * copy. A stopgap for looking at the frame, not a rendering fix. */
    { static int f8 = -1;
      if (f8 < 0) { const char* e = getenv("RT_FORCE_RGBA8"); f8 = e ? atoi(e) : 0; }
      if (f8) want_fmt = DXGI_FORMAT_R8G8B8A8_UNORM; }
    int slot = off_rt_find(off);
    if (slot >= 0) {
        OffRT* r = &s_d3d.off_rt[slot];
        if (r->w == w && r->h == h && r->dxgi == (u32)want_fmt) { r->used = 1; return slot; }
        /* The frame in flight still references this resource -- releasing it here
         * is "was deleted prior to closing the command list" (D3D12 message 921),
         * and every draw recorded against it silently lands nowhere while the
         * replacement reads back empty. Let the GPU finish first. Recreations are
         * rare (a surface changing size), so the stall costs nothing. */
        wait_for_gpu_required();
        cpu_surface_retire(r);
        if (r->snap) { r->snap->lpVtbl->Release(r->snap); r->snap = NULL; }
        r->res->lpVtbl->Release(r->res); r->res = NULL;   /* dims/format changed */
        off_rt_changed();
        if (r->up) { r->up->lpVtbl->Release(r->up); r->up = NULL; }
    } else {
        for (int i = 0; i < s_d3d.off_rt_cap; i++)
            if (!s_d3d.off_rt[i].res) { slot = i; break; }
        if (slot < 0) {   /* evict an entry not used this frame */
            for (int i = 0; i < s_d3d.off_rt_cap; i++)
                if (!s_d3d.off_rt[i].used) { slot = i; break; }
            if (slot < 0) {
                slot = s_d3d.off_rt_cap;
                if (off_rt_grow() < 0) {
                    fprintf(stderr, "[D3D12] Cannot allocate RT 0x%08X (pool=%d)\n",
                            off, s_d3d.off_rt_cap);
                    return -1;
                }
            } else {
                wait_for_gpu_required();
                cpu_surface_retire(&s_d3d.off_rt[slot]);
                if (s_d3d.off_rt[slot].snap) {
                    s_d3d.off_rt[slot].snap->lpVtbl->Release(s_d3d.off_rt[slot].snap);
                    s_d3d.off_rt[slot].snap = NULL;
                }
                s_d3d.off_rt[slot].res->lpVtbl->Release(s_d3d.off_rt[slot].res);
                s_d3d.off_rt[slot].res = NULL;
                off_rt_changed();
                if (s_d3d.off_rt[slot].up) {
                    s_d3d.off_rt[slot].up->lpVtbl->Release(s_d3d.off_rt[slot].up);
                    s_d3d.off_rt[slot].up = NULL;
                }
            }
        }
    }
    OffRT* r = &s_d3d.off_rt[slot];
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = want_fmt; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {0};
    cv.Format = td.Format;
    HRESULT created = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, &cv,
            &IID_ID3D12Resource, (void**)&r->res);
    off_rt_changed();
    if (FAILED(created))
        return -1;
    r->off = off; r->w = w; r->h = h; r->dxgi = (u32)want_fmt;
    off_rt_changed();
    r->st = D3D12_RESOURCE_STATE_COPY_DEST;
    r->used = 1;

    /* Populate the new RT from guest memory: titles CPU-initialise their
     * render-target buffers (wave fills the height fields with texels of
     * (0,0,0, 1.0f) -- the .w is 'inverse of mass'; from an all-zero GPU
     * resource the water simulation can never boot). Guest data is
     * big-endian and tightly packed. */
    {
        extern uint8_t* vm_base;
        extern u32 cellGcmResolveOffset(u32);
        /* Guest bytes a texel come from the guest format, the inverse of the
         * readback (#349): B8 is one guest byte a texel in RGBA8 host storage.
         * guest_pitch is the surface pitch the draw recorded (0: packed rows).
         * Formats without a guest layout there, and RT_FORCE_RGBA8 targets of
         * other formats, keep the 4-byte A8R8G8B8 fill. */
        u32 gbpp = want_fmt == rsx_surface_dxgi(rsx_fmt) ? rsx_surface_upload_bpp(rsx_fmt) : 0u;
        u32 bpp = gbpp ? rsx_surface_upload_host_bpp(rsx_fmt) : 4u;
        u32 grow = w * (gbpp ? gbpp : 4u);
        u32 gpitch = (gbpp && guest_pitch >= grow) ? guest_pitch : grow;
        u32 pitch = (w * bpp + 255) & ~255u;
        { static u32 s_fmt_seen = 0;
          if (!(s_fmt_seen & (1u << (rsx_fmt & 31u)))) {
              s_fmt_seen |= 1u << (rsx_fmt & 31u);
              fprintf(stderr, "[RTINIT] fmt=0x%02X %ux%u guest_pitch=%u fill=%s\n",
                      rsx_fmt & 31u, w, h, guest_pitch,
                      gbpp ? "guest-format" : "argb8-4byte");
          } }
        u32 src = cellGcmResolveOffset(off);
        if (vm_base && src != 0xFFFFFFFFu) {
            D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = (u64)pitch * h; bd.Height = 1; bd.DepthOrArraySize = 1;
            bd.MipLevels = 1; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                    &IID_ID3D12Resource, (void**)&r->up))) {
                void* mp = NULL; D3D12_RANGE nr = {0,0};
                if (SUCCEEDED(r->up->lpVtbl->Map(r->up, 0, &nr, &mp)) && mp) {
                    const u8* sp = vm_base + src;
                    if (gbpp) {
                        if (rsx_surface_upload_rows(mp, (size_t)pitch * h, pitch, sp,
                                (size_t)(h - 1) * gpitch + grow, gpitch, w, h, rsx_fmt))
                            fprintf(stderr, "[RTINIT] fill rejected: fmt=0x%02X %ux%u pitch=%u\n",
                                    rsx_fmt & 31u, w, h, gpitch);
                    } else for (u32 y = 0; y < h; y++) {
                        /* guest A8R8G8B8 (bytes A,R,G,B) -> R,G,B,A */
                        const u8* srow = sp + (u64)y * gpitch;
                        u8* drow = (u8*)mp + (u64)y * pitch;
                        for (u32 x = 0; x < w; x++) {
                            drow[x*4+0] = srow[x*4+1];
                            drow[x*4+1] = srow[x*4+2];
                            drow[x*4+2] = srow[x*4+3];
                            drow[x*4+3] = srow[x*4+0];
                        }
                    }
                    r->up->lpVtbl->Unmap(r->up, 0, NULL);
                    D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};
                    cdst.pResource = r->res;
                    cdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    csrc.pResource = r->up;
                    csrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    csrc.PlacedFootprint.Footprint.Format   = want_fmt;
                    csrc.PlacedFootprint.Footprint.Width    = w;
                    csrc.PlacedFootprint.Footprint.Height   = h;
                    csrc.PlacedFootprint.Footprint.Depth    = 1;
                    csrc.PlacedFootprint.Footprint.RowPitch = pitch;
                    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, NULL);
                }
            }
        }
        {
            D3D12_RESOURCE_BARRIER b = {0};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource   = r->res;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
            r->st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    s_d3d.rt_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rt_rtv_heap, &rh);
    rh.ptr += (u64)slot * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    s_d3d.device->lpVtbl->CreateRenderTargetView(s_d3d.device, r->res, NULL, rh);

    static int _log = 0;
    if (_log++ < 8)
        printf("[D3D12] offscreen RT %d: off=0x%X %ux%u (render-to-texture)\n",
               slot, off, w, h);
    return slot;
}

#include "rsx_d3d12_batch_targets.inc"

static D3D12_CPU_DESCRIPTOR_HANDLE off_rt_rtv(int slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    s_d3d.rt_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rt_rtv_heap, &rh);
    rh.ptr += (u64)slot * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return rh;
}

/* Resolve all 16 units before writing descriptors. Equal resolved tables
 * share one immutable window for this command list. Reset each frame so
 * resource replacement and pointer reuse cannot serve stale descriptors. */
typedef struct {
    ID3D12Resource* res;
    DXGI_FORMAT fmt;
    UINT mapping;
    int cube;
} DrawSRV;
static DrawSRV s_draw_srv[RSX_DRAWS_LIMIT][16];
static u32 s_draw_srv_base[RSX_DRAWS_LIMIT];
typedef struct {
    ID3D12PipelineState* pso;
    u64 evict_gen;
    u32 sampler_mask;
    u8 resolved;
} DrawPSOCache;
static DrawPSOCache s_draw_pso[RSX_DRAWS_LIMIT];
/* Descriptor-table dedup hash of a batch: draw index + 1, zero is empty. Two
 * entries per record of the capacity in force, so the table is never full
 * (MAX_DRAWS is a power of two). The array holds the ceiling; a batch clears
 * and probes only its own entries. */
#define SRV_TABLE_HASH_MASK (MAX_DRAWS * 2u - 1u)
static u32 s_srv_table_hash[RSX_DRAWS_LIMIT * 2];
static int s_srv_collect = 0;
static u32 s_srv_created = 0, s_srv_tables_reused = 0, s_pso_binds = 0, s_srv_binds = 0;
static ID3D12DescriptorHeap* s_srv_cpu_heap = NULL;
static D3D12_CPU_DESCRIPTOR_HANDLE s_srv_cpu_start;
static u64 srv_res_gen_now(void)
{
    return s_srv_res_gen + s_d3d.vp_tex_evictions;
}

/* Write a texture SRV (or a null SRV when res == NULL) at an absolute SRV
 * heap slot. Used to fill per-draw t0-t3 descriptor windows. */
/* cube: 0 = Texture2D, 1 = TextureCube, 2 = Texture3D (a 3D volume unit). */
static void srv_write_ex(u32 heap_slot, ID3D12Resource* res, DXGI_FORMAT fmt,
                         UINT mapping, int cube)
{
    if (s_srv_collect && heap_slot >= DRAW_SRV_BASE) {
        u32 i = heap_slot - DRAW_SRV_BASE;
        DrawSRV* key = &s_draw_srv[i / 16][i % 16];
        key->res = res; key->fmt = fmt; key->mapping = mapping; key->cube = cube;
        return;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.Format = fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = mapping;
    /* Every level the resource has (RSX_TEX_MIPS chains); a null SRV keeps the
     * explicit single level. */
    const UINT view_levels = res ? (UINT)-1 : 1u;
    sv.Texture2D.MipLevels = view_levels;
    if (cube == 2) {   /* 3D volume: must match the Texture3D declaration */
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        sv.Texture3D.MipLevels = 1;
        sv.Texture3D.MostDetailedMip = 0;
        sv.Texture3D.ResourceMinLODClamp = 0.0f;
    } else if (cube) {   /* must match the TextureCube declaration in the HLSL */
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sv.TextureCube.MipLevels = view_levels;
        sv.TextureCube.MostDetailedMip = 0;
        sv.TextureCube.ResourceMinLODClamp = 0.0f;
    }
    if (s_srv_cpu_heap != s_d3d.srv_heap) {
        s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &s_srv_cpu_start);
        s_srv_cpu_heap = s_d3d.srv_heap;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h = s_srv_cpu_start;
    h.ptr += (u64)heap_slot * s_d3d.srv_inc;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, res, &sv, h);
    s_srv_created++;
}

static void srv_write(u32 heap_slot, ID3D12Resource* res, DXGI_FORMAT fmt, UINT mapping)
{
    srv_write_ex(heap_slot, res, fmt, mapping, 0);
}
static void srv_finish_table(u32 d)
{
    u64 hash = 1469598103934665603ull;
    s_srv_collect = 0;
    s_draw_srv_base[d] = DRAW_SRV_BASE + d * 16;
    for (u32 u = 0; u < 16; u++) {
        const DrawSRV* k = &s_draw_srv[d][u];
        hash ^= (u64)(uintptr_t)k->res; hash *= 1099511628211ull;
        hash ^= k->fmt; hash *= 1099511628211ull;
        hash ^= k->mapping; hash *= 1099511628211ull;
        hash ^= k->cube; hash *= 1099511628211ull;
    }
    u32 slot = (u32)hash & SRV_TABLE_HASH_MASK;
    while (s_srv_table_hash[slot]) {
        u32 other = s_srv_table_hash[slot] - 1;
        int equal = 1;
        for (u32 u = 0; u < 16; u++) {
            const DrawSRV *a = &s_draw_srv[d][u], *b = &s_draw_srv[other][u];
            if (a->res != b->res || a->fmt != b->fmt ||
                a->mapping != b->mapping || a->cube != b->cube) {
                equal = 0; break;
            }
        }
        if (equal) {
            s_draw_srv_base[d] = s_draw_srv_base[other];
            s_srv_tables_reused++;
            return;
        }
        slot = (slot + 1) & SRV_TABLE_HASH_MASK;
    }
    s_srv_table_hash[slot] = d + 1;
    for (u32 u = 0; u < 16; u++) {
        const DrawSRV* k = &s_draw_srv[d][u];
        srv_write_ex(s_draw_srv_base[d] + u, k->res, k->fmt, k->mapping, k->cube);
    }
}

static unsigned rsx_ctz32(u32 x)
{
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long idx = 0;
    _BitScanForward(&idx, x);
    return (unsigned)idx;
#else
    return (unsigned)__builtin_ctz(x);
#endif
}

static int cube_tex_on(void)
{
    static int en = -1;
    if (en < 0) { const char* e = rsx_env_once("RSX_CUBE_TEX"); en = e ? atoi(e) : 1; }
    return en;
}

static int tex_budget_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = rsx_env_once("TEX_BUDGET"); on = e ? (atoi(e) > 0) : 0; }
    return on;
}

static int tex_binddbg_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = rsx_env_once("TEX_BINDDBG"); on = e ? (atoi(e) > 0) : 0; }
    return on;
}

/* Generation-validated cross-frame SRV descriptor table cache. Each entry
 * owns one 16-descriptor window in DRAW_SRV_BASE + slot * 16. At batch start
 * (after checked GPU retirement) the cache resets when the heap, resource
 * generation, or remaining headroom changes; mid-batch generation bumps only
 * match entries created at the new generation and append monotonically so
 * descriptors bound by earlier draws of the current batch stay immutable. */
typedef struct {
    ID3D12DescriptorHeap* heap;
    u32 cap;
    u32 hash_mask;
    u32 count;
    u64 gen;
    DrawSRV (*tables)[16];
    u64* table_gen;
    u32* hash;
} SrvPersistCache;
static SrvPersistCache s_srv_persist;

static void srv_persist_reset(void)
{
    s_srv_persist.count = 0;
    s_srv_persist.gen = 0;
    if (s_srv_persist.hash)
        memset(s_srv_persist.hash, 0, ((size_t)s_srv_persist.hash_mask + 1u) * sizeof(u32));
}

static void srv_persist_shutdown(void)
{
    free(s_srv_persist.tables);
    free(s_srv_persist.table_gen);
    free(s_srv_persist.hash);
    memset(&s_srv_persist, 0, sizeof s_srv_persist);
}

static int srv_persist_begin_batch(u32 draw_count)
{
    const u32 cap = (u32)MAX_DRAWS * 2u;
    if (draw_count > cap) draw_count = cap;
    if (s_srv_persist.cap != cap) {
        srv_persist_shutdown();
        u32 hsz = 1u;
        while (hsz < cap * 2u) hsz <<= 1;
        s_srv_persist.tables = (DrawSRV (*)[16])calloc(cap, sizeof(*s_srv_persist.tables));
        s_srv_persist.table_gen = (u64*)calloc(cap, sizeof(u64));
        s_srv_persist.hash = (u32*)calloc(hsz, sizeof(u32));
        if (!s_srv_persist.tables || !s_srv_persist.table_gen || !s_srv_persist.hash) {
            srv_persist_shutdown();
            return 0;
        }
        s_srv_persist.cap = cap;
        s_srv_persist.hash_mask = hsz - 1u;
    }
    const u64 gen = srv_res_gen_now();
    if (s_srv_persist.heap != s_d3d.srv_heap || s_srv_persist.gen != gen ||
        (u64)s_srv_persist.count + (u64)draw_count > (u64)s_srv_persist.cap) {
        batch_ring_settle();   /* the tables restart at the first window */
        srv_persist_reset();
        s_srv_persist.heap = s_d3d.srv_heap;
        s_srv_persist.gen = gen;
    }
    return 1;
}

static u64 srv_table_hash(const DrawSRV t[16], u64 gen)
{
    u64 h = 1469598103934665603ull ^ (gen * 0x9E3779B97F4A7C15ull);
    for (u32 u = 0; u < 16; u++) {
        const u64 p = (u64)(uintptr_t)t[u].res;
        if (!p && t[u].fmt == DXGI_FORMAT_R8G8B8A8_UNORM &&
            t[u].mapping == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING && t[u].cube == 0)
            continue;
        const u64 m = ((u64)(u32)t[u].fmt << 32) | (u64)t[u].mapping;
        h ^= ((u64)u << 56) ^ p ^ (m * 0xBF58476D1CE4E5B9ull) ^
             ((u64)(u32)t[u].cube * 0x94D049BB133111EBull);
        h *= 1099511628211ull;
    }
    return h ^ (h >> 33);
}

static void srv_persist_finish_table(u32 d)
{
    s_srv_collect = 0;
    const u64 cur_gen = srv_res_gen_now();
    const DrawSRV* a = s_draw_srv[d];
    const u64 hash = srv_table_hash(a, cur_gen);
    u32 hslot = (u32)hash & s_srv_persist.hash_mask;
    while (s_srv_persist.hash[hslot]) {
        const u32 other = s_srv_persist.hash[hslot] - 1u;
        if (s_srv_persist.table_gen[other] == cur_gen) {
            const DrawSRV* b = s_srv_persist.tables[other];
            int equal = 1;
            for (u32 u = 0; u < 16; u++) {
                if (a[u].res != b[u].res || a[u].fmt != b[u].fmt ||
                    a[u].mapping != b[u].mapping || a[u].cube != b[u].cube) {
                    equal = 0;
                    break;
                }
            }
            if (equal) {
                s_draw_srv_base[d] = DRAW_SRV_BASE + other * 16u;
                s_srv_tables_reused++;
                return;
            }
        }
        hslot = (hslot + 1u) & s_srv_persist.hash_mask;
    }
    if (s_srv_persist.count >= s_srv_persist.cap) {
        srv_finish_table(d);
        return;
    }
    const u32 tidx = s_srv_persist.count++;
    memcpy(s_srv_persist.tables[tidx], a, sizeof s_draw_srv[d]);
    s_srv_persist.table_gen[tidx] = cur_gen;
    s_srv_persist.hash[hslot] = tidx + 1u;
    const u32 base = DRAW_SRV_BASE + tidx * 16u;
    s_draw_srv_base[d] = base;
    for (u32 u = 0; u < 16; u++) {
        srv_write_ex(base + u, a[u].res, a[u].fmt, a[u].mapping, a[u].cube);
    }
}

/* Batch-local memo of resolved draw texture states (O(1) epoch reset). Every
 * referenced VPTexSlot is pinned (used = 1) and OffRT/depth/screen_copy tables
 * are immutable during Pass 1, so identical draw texture inputs reuse both
 * dr->tex_rt[] and s_draw_srv_base[d] within the batch. */
enum { SRV_DRAW_MEMO_SIZE = 2048u, SRV_DRAW_MEMO_MASK = SRV_DRAW_MEMO_SIZE - 1u };
static struct {
    u32 epoch[SRV_DRAW_MEMO_SIZE];
    u32 draw[SRV_DRAW_MEMO_SIZE];
    u32 set_mask[SRV_DRAW_MEMO_SIZE];
    u64 hash[SRV_DRAW_MEMO_SIZE];
    u32 cur_epoch;
    u32 used;
} s_srv_draw_memo;

static void srv_draw_memo_begin_batch(void)
{
    if (++s_srv_draw_memo.cur_epoch == 0) {
        memset(s_srv_draw_memo.epoch, 0, sizeof s_srv_draw_memo.epoch);
        s_srv_draw_memo.cur_epoch = 1;
    }
    s_srv_draw_memo.used = 0;
}

static int srv_draw_tex_equal(const D3D12DrawRecord* a, const D3D12DrawRecord* b, u32 set_mask)
{
    u32 m = a->depth_alias_mask;
    while (m) {
        unsigned u = rsx_ctz32(m);
        m &= m - 1u;
        if (a->depth_alias_index[u] != b->depth_alias_index[u]) return 0;
    }
    m = a->depth_sample_mask & ~a->depth_alias_mask;
    while (m) {
        unsigned u = rsx_ctz32(m);
        m &= m - 1u;
        if (a->depth_sampled_slot[u] != b->depth_sampled_slot[u]) return 0;
    }
    m = set_mask & ~(a->depth_alias_mask | a->depth_sample_mask);
    while (m) {
        unsigned u = rsx_ctz32(m);
        m &= m - 1u;
        if (!rsx_bytes_equal(&a->tex[u], &b->tex[u], sizeof a->tex[u])) return 0;
    }
    return 1;
}

static u64 srv_draw_tex_hash(const D3D12DrawRecord* dr, u32 set_mask)
{
    u64 h = 0x9E3779B97F4A7C15ull ^ (u64)set_mask ^
            ((u64)dr->depth_alias_mask << 16) ^ ((u64)dr->depth_sample_mask << 32);
    u32 m = dr->depth_alias_mask;
    while (m) {
        unsigned u = rsx_ctz32(m);
        m &= m - 1u;
        h = (h ^ ((u64)u << 8) ^ (u64)dr->depth_alias_index[u]) * 0xBF58476D1CE4E5B9ull;
    }
    m = dr->depth_sample_mask & ~dr->depth_alias_mask;
    while (m) {
        unsigned u = rsx_ctz32(m);
        m &= m - 1u;
        h = (h ^ ((u64)u << 8) ^ (u64)dr->depth_sampled_slot[u]) * 0xBF58476D1CE4E5B9ull;
    }
    m = set_mask & ~(dr->depth_alias_mask | dr->depth_sample_mask);
    while (m) {
        unsigned u = rsx_ctz32(m);
        m &= m - 1u;
        const u64 k0 = ((u64)dr->tex[u].off << 32) | (u64)dr->tex[u].raw;
        const u64 k1 = ((u64)dr->tex[u].w << 32) | (u64)dr->tex[u].h;
        const u64 k2 = ((u64)dr->tex[u].fmt << 32) | (u64)dr->tex[u].ctrl1;
        const u64 k3 = ((u64)dr->tex[u].mips << 32) ^ ((u64)(u32)dr->tex[u].cube << 48) ^ (u64)dr->tex[u].depth;
        h ^= ((u64)u << 56) ^ k0;
        h *= 0x9E3779B97F4A7C15ull;
        h ^= k1 ^ (k2 * 0xBF58476D1CE4E5B9ull) ^ (k3 * 0x94D049BB133111EBull);
        h *= 0x94D049BB133111EBull;
    }
    return h ^ (h >> 33);
}

/* Batch-local memo of resolved guest textures -> pinned VPTexSlot index.
 * Indices stay valid across vp_tex reallocations and mid-batch evictions
 * because pinned slots (used = 1) are never evicted during the batch. */
enum { SRV_UNIT_MEMO_SIZE = 1024u, SRV_UNIT_MEMO_MASK = SRV_UNIT_MEMO_SIZE - 1u };
static struct {
    u32 epoch[SRV_UNIT_MEMO_SIZE];
    u32 off[SRV_UNIT_MEMO_SIZE];
    u32 w[SRV_UNIT_MEMO_SIZE];
    u32 h[SRV_UNIT_MEMO_SIZE];
    u32 fmt[SRV_UNIT_MEMO_SIZE];
    u32 mips[SRV_UNIT_MEMO_SIZE];
    u32 depth[SRV_UNIT_MEMO_SIZE];
    u8  cube[SRV_UNIT_MEMO_SIZE];
    int slot[SRV_UNIT_MEMO_SIZE];
    u32 cur_epoch;
    u32 used;
} s_srv_unit_memo;

static void srv_unit_memo_begin_batch(void)
{
    if (++s_srv_unit_memo.cur_epoch == 0) {
        memset(s_srv_unit_memo.epoch, 0, sizeof s_srv_unit_memo.epoch);
        s_srv_unit_memo.cur_epoch = 1;
    }
    s_srv_unit_memo.used = 0;
}

static u32 srv_unit_memo_hash(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips, u32 depth)
{
    u64 k = ((u64)off << 32) ^ ((u64)w << 16) ^ (u64)h;
    k *= 0x9E3779B97F4A7C15ull;
    k ^= ((u64)fmt << 32) ^ ((u64)mips << 16) ^ ((u64)depth << 2) ^ (u64)(cube != 0);
    k *= 0xBF58476D1CE4E5B9ull;
    return (u32)(k ^ (k >> 32)) & SRV_UNIT_MEMO_MASK;
}

static int srv_unit_memo_find(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips, u32 depth, u32* out_idx)
{
    const u32 ep = s_srv_unit_memo.cur_epoch;
    const u8 cb = (u8)(cube != 0);
    u32 idx = srv_unit_memo_hash(off, w, h, fmt, cube, mips, depth);
    while (s_srv_unit_memo.epoch[idx] == ep) {
        if (s_srv_unit_memo.off[idx] == off && s_srv_unit_memo.w[idx] == w &&
            s_srv_unit_memo.h[idx] == h && s_srv_unit_memo.fmt[idx] == fmt &&
            s_srv_unit_memo.mips[idx] == mips && s_srv_unit_memo.depth[idx] == depth &&
            s_srv_unit_memo.cube[idx] == cb) {
            return s_srv_unit_memo.slot[idx];
        }
        idx = (idx + 1u) & SRV_UNIT_MEMO_MASK;
    }
    *out_idx = idx;
    return -1;
}

static void srv_unit_memo_put(u32 idx, u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips, u32 depth, int ts)
{
    if (ts < 0 || s_srv_unit_memo.used >= SRV_UNIT_MEMO_SIZE / 2u) return;
    s_srv_unit_memo.epoch[idx] = s_srv_unit_memo.cur_epoch;
    s_srv_unit_memo.off[idx] = off;
    s_srv_unit_memo.w[idx] = w;
    s_srv_unit_memo.h[idx] = h;
    s_srv_unit_memo.fmt[idx] = fmt;
    s_srv_unit_memo.mips[idx] = mips;
    s_srv_unit_memo.depth[idx] = depth;
    s_srv_unit_memo.cube[idx] = (u8)(cube != 0);
    s_srv_unit_memo.slot[idx] = ts;
    s_srv_unit_memo.used++;
}


/* Transitions of offscreen targets issued to the command list. The draw CSV
 * takes the difference over one draw. */
static u32 s_rt_barriers;
static void off_rt_transition(int slot, D3D12_RESOURCE_STATES to)
{
    OffRT* r = &s_d3d.off_rt[slot];
    if (r->st == to) return;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = r->res;
    b.Transition.StateBefore = r->st;
    b.Transition.StateAfter  = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    s_rt_barriers++;
    r->st = to;
}

/* Render-target feedback. A draw may sample one of its own colour targets: on
 * RSX each pixel reads the surface as it was before the draw (MotorStorm's
 * screen-mud buffer is updated this way, read-modify-write at the same pixel).
 * D3D12 cannot have one resource bound as render target and shader resource
 * at once; doing it anyway is undefined and on NVIDIA corrupts the surface in
 * tile-sized blocks. Such a unit samples a snapshot instead: the pre-pass
 * points its descriptor at off_rt_snapshot_res(), and the draw refreshes the
 * snapshot with off_rt_snapshot_take() just before it is recorded.
 * RSX_RT_FEEDBACK_COPY=0 keeps the old direct binding. */
static int rt_feedback_copy_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RSX_RT_FEEDBACK_COPY"); on = !(e && e[0] == '0'); }
    return on;
}
static int off_rt_is_draw_target(const int targets[4], int slot)
{
    if (targets[0] == slot) return 1;
    for (int m = 1; m < 4; m++)
        if (targets[m] == slot) return 1;
    return 0;
}
typedef struct { u32 off, w, h; u64 made, copies; } RtFbStat;
/* Copies per target identity. `made` counts the creations of the snapshot
 * (a surface that leaves and comes back makes a new one). The launcher ends
 * the game with a terminate, so the table prints during the run as well: see
 * off_rt_snapshot_take. */
static RtFbStat s_rt_feedback_stat[16];
static u32 s_rt_feedback_stat_n;
static RtFbStat* rt_feedback_stat(u32 off, u32 w, u32 h)
{
    for (u32 i = 0; i < s_rt_feedback_stat_n; i++)
        if (s_rt_feedback_stat[i].off == off) return &s_rt_feedback_stat[i];
    if (s_rt_feedback_stat_n == 16) return &s_rt_feedback_stat[15];
    RtFbStat* e = &s_rt_feedback_stat[s_rt_feedback_stat_n++];
    e->off = off; e->w = w; e->h = h;
    return e;
}
static void rt_feedback_stats_print(void)
{
    u64 total = 0;
    for (u32 i = 0; i < s_rt_feedback_stat_n; i++) total += s_rt_feedback_stat[i].copies;
    fprintf(stderr, "[RTFB] exit: %u targets, copies total %llu:", s_rt_feedback_stat_n, (unsigned long long)total);
    for (u32 i = 0; i < s_rt_feedback_stat_n; i++)
        fprintf(stderr, " 0x%08X %ux%u made=%llu copies=%llu", s_rt_feedback_stat[i].off, s_rt_feedback_stat[i].w,
                s_rt_feedback_stat[i].h, (unsigned long long)s_rt_feedback_stat[i].made,
                (unsigned long long)s_rt_feedback_stat[i].copies);
    fprintf(stderr, "\n");
}
static ID3D12Resource* off_rt_snapshot_res(int slot)
{
    OffRT* r = &s_d3d.off_rt[slot];
    if (r->snap) return r->snap;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = r->w; td.Height = r->h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = (DXGI_FORMAT)r->dxgi; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    const HRESULT _hr = s_d3d.device->lpVtbl->CreateCommittedResource(
        s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST,
        NULL, &IID_ID3D12Resource, (void**)&r->snap);
    if (FAILED(_hr)) {
        r->snap = NULL;
        { static int _f = 0; if (_f++ < 8)
            fprintf(stderr, "[RTFB] snapshot creation failed for RT %d (0x%08X %ux%u, hr 0x%08lX)\n",
                    slot, r->off, r->w, r->h, (unsigned long)_hr); }
        return NULL;
    }
    r->snap_st = D3D12_RESOURCE_STATE_COPY_DEST;
    rt_feedback_stat(r->off, r->w, r->h)->made++;
    { static int _reg = 0; if (!_reg) { _reg = 1; atexit(rt_feedback_stats_print); } }
    { static int _n = 0; if (_n++ < 8)
        fprintf(stderr, "[RTFB] snapshot for RT %d (0x%08X %ux%u)\n", slot, r->off, r->w, r->h); }
    return r->snap;
}
static void off_rt_snapshot_take(int slot)
{
    OffRT* r = &s_d3d.off_rt[slot];
    if (!r->snap) return;
    const D3D12_RESOURCE_STATES back = r->st;
    off_rt_transition(slot, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r->snap;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (r->snap_st != D3D12_RESOURCE_STATE_COPY_DEST) {
        b.Transition.StateBefore = r->snap_st;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }
    s_d3d.cmd_list->lpVtbl->CopyResource(s_d3d.cmd_list, r->snap, r->res);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    r->snap_st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    off_rt_transition(slot, back);
    RtFbStat* st = rt_feedback_stat(r->off, r->w, r->h);
    st->copies++;
    /* One line per power of two up to 65536 copies, then one per 65536th
     * copy: at most 17 + copies / 65536 lines per target. */
    if (st->copies <= 65536 ? !(st->copies & (st->copies - 1)) : !(st->copies & 65535))
        fprintf(stderr, "[RTFB] target 0x%08X %ux%u made=%llu copies=%llu\n", st->off, st->w, st->h,
                (unsigned long long)st->made, (unsigned long long)st->copies);
}

/* RSX_RT_CUBE=1 (#537): a cube texture whose faces were rendered as six
 * offscreen targets. MotorStorm keeps each vehicle's mud in a 32x32 A8R8G8B8
 * cube map (six faces 0x1000 apart) that VehicleMud renders splats into; the
 * vehicle and rider shaders sample it as a cube. off_rt_find matched face 0
 * and bound it as a Texture2D to a TextureCube declaration -- an invalid view
 * that reads nothing, so no mud ever showed. Here the six face targets are
 * copied into the array slices of a cube resource before each draw that reads
 * it (only faces written since the last copy), and the unit binds that. */
static int rt_cube_on(void)
{ static int v = -1; if (v < 0) { const char* e = getenv("RSX_RT_CUBE"); v = e && e[0] == '1' && !e[1]; } return v; }
typedef struct {
    u32 off, w, h, dxgi;
    ID3D12Resource* res;
    D3D12_RESOURCE_STATES st;
    int face[6];
    ID3D12Resource* face_res[6];
    u64 gen[6];
} RtCube;
#define RT_CUBE_MAX 64
static RtCube s_rt_cube[RT_CUBE_MAX];
static int s_rt_cube_n;
static u64 s_rt_cube_copies, s_rt_cube_made;
static u32 rt_cube_stride(const OffRT* r)
{
    const u32 bpp = r->dxgi == (u32)DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u :
                    r->dxgi == (u32)DXGI_FORMAT_R32G32B32A32_FLOAT ? 16u : 4u;
    return (r->w * r->h * bpp + 127u) & ~127u;
}
static int rt_cube_lookup(u32 off)
{
    for (int i = 0; i < s_rt_cube_n; i++) if (s_rt_cube[i].off == off && s_rt_cube[i].res) return i;
    return -1;
}
/* Pre-pass: the cube for a unit whose face 0 is offscreen target rt0, or -1
 * when the six faces are not all resident at one size and format. */
static int rt_cube_get(u32 off, int rt0)
{
    const OffRT* r0 = &s_d3d.off_rt[rt0];
    const u32 stride = rt_cube_stride(r0);
    int face[6]; face[0] = rt0;
    for (int f = 1; f < 6; f++) {
        face[f] = off_rt_find(off + (u32)f * stride);
        if (face[f] < 0) return -1;
        const OffRT* r = &s_d3d.off_rt[face[f]];
        if (r->w != r0->w || r->h != r0->h || r->dxgi != r0->dxgi) return -1;
    }
    int c = -1;
    for (int i = 0; i < s_rt_cube_n; i++) if (s_rt_cube[i].off == off) { c = i; break; }
    if (c < 0) {
        if (s_rt_cube_n == RT_CUBE_MAX) return -1;
        c = s_rt_cube_n++;
        memset(&s_rt_cube[c], 0, sizeof s_rt_cube[c]);
        s_rt_cube[c].off = off;
    }
    RtCube* e = &s_rt_cube[c];
    if (e->res && (e->w != r0->w || e->h != r0->h || e->dxgi != r0->dxgi)) {
        wait_for_gpu_required();
        e->res->lpVtbl->Release(e->res); e->res = NULL;
    }
    if (!e->res) {
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = r0->w; td.Height = r0->h; td.DepthOrArraySize = 6; td.MipLevels = 1;
        td.Format = (DXGI_FORMAT)r0->dxgi; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST,
                NULL, &IID_ID3D12Resource, (void**)&e->res))) {
            e->res = NULL;
            { static int _f; if (_f++ < 4) fprintf(stderr, "[RTCUBE] creation failed 0x%08X %ux%u\n", off, r0->w, r0->h); }
            return -1;
        }
        e->st = D3D12_RESOURCE_STATE_COPY_DEST;
        e->w = r0->w; e->h = r0->h; e->dxgi = r0->dxgi;
        memset(e->face_res, 0, sizeof e->face_res);
        s_rt_cube_made++;
        { static int _n; if (_n++ < 4)
            fprintf(stderr, "[RTCUBE] cube 0x%08X %ux%u dxgi=%u stride=0x%X\n", off, r0->w, r0->h, r0->dxgi, stride); }
    }
    for (int f = 0; f < 6; f++) e->face[f] = face[f];
    return c;
}
static void rt_cube_state(RtCube* e, D3D12_RESOURCE_STATES to)
{
    if (e->st == to) return;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = e->res;
    b.Transition.StateBefore = e->st;
    b.Transition.StateAfter = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    e->st = to;
}
/* Draw time: bring the cube up to date with the faces as they are now. A face
 * that is one of the draw's own colour targets keeps its last copy. */
static void rt_cube_refresh(int c, int cur_rt, const int cur_m[3])
{
    RtCube* e = &s_rt_cube[c];
    if (!e->res) return;
    for (int f = 0; f < 6; f++) {
        const int slot = e->face[f];
        if (slot < 0 || slot == cur_rt || slot == cur_m[0] || slot == cur_m[1] || slot == cur_m[2]) continue;
        OffRT* r = &s_d3d.off_rt[slot];
        if (!r->res || r->off != e->off + (u32)f * rt_cube_stride(r) || r->w != e->w || r->h != e->h) continue;
        if (e->face_res[f] == r->res && e->gen[f] == r->gpu_generation) continue;
        const D3D12_RESOURCE_STATES back = r->st;
        off_rt_transition(slot, D3D12_RESOURCE_STATE_COPY_SOURCE);
        rt_cube_state(e, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
        dst.pResource = e->res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = (UINT)f;
        src.pResource = r->res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
        off_rt_transition(slot, back);
        e->face_res[f] = r->res; e->gen[f] = r->gpu_generation;
        s_rt_cube_copies++;
        if (!(s_rt_cube_copies & (s_rt_cube_copies - 1)))
            fprintf(stderr, "[RTCUBE] copies=%llu cubes=%llu\n", (unsigned long long)s_rt_cube_copies,
                    (unsigned long long)s_rt_cube_made);
    }
    rt_cube_state(e, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

/* Set by the present entry point: 1 = this batch ends with a swapchain
 * Present, 0 = execute the recorded draws only. An OFFSCREEN-only batch (a
 * render-to-texture pass) must still run -- it is what fills the texture a
 * later batch samples -- but presenting it would show a half-built frame. */
static int s_present_this_frame = 1;
static rsx_record_batch s_record_batch;
#include "rsx_present_probe.h"

/* Resolve a DRAW_*_TEX value: a hex raw offset, or the literal "duck" for the
 * content-identified duck texture. */
static u32 draw_filter_tex(const char* e)
{
    if (!e) return 0;
    if (e[0] == 'd' && e[1] == 'u') return s_duck_raw;
    return (u32)strtoul(e, NULL, 16);
}

/* Copy the current backbuffer into s_screen_copy. Called mid-frame the moment
 * the reduced-viewport passes finish -- this title renders its reflection into
 * the TOP-LEFT REGION of the render target and the main scene then overwrites
 * it, so a snapshot taken at end of frame contains the scene, not the
 * reflection. Also called at end of frame as a fallback for frames with no
 * reduced-viewport pass. */
static void screen_copy_capture(u32 fi)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("SCREEN_AS_TEX"); en = e ? atoi(e) : 1; }
    if (!en || !s_d3d.device) return;
            if (!s_screen_copy) {
                D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC td = {0};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = s_d3d.width; td.Height = s_d3d.height;
                td.DepthOrArraySize = 1; td.MipLevels = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
                td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                        s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL,
                        &IID_ID3D12Resource, (void**)&s_screen_copy)))
                    s_screen_copy = NULL;
                else
                    s_srv_res_gen++;
            }
            if (s_screen_copy) {
                D3D12_RESOURCE_BARRIER bb[2] = {0};
                bb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                bb[0].Transition.pResource   = s_d3d.render_targets[fi];
                bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                bb[1] = bb[0];
                bb[1].Transition.pResource   = s_screen_copy;
                bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

                s_d3d.cmd_list->lpVtbl->CopyResource(s_d3d.cmd_list,
                    s_screen_copy, s_d3d.render_targets[fi]);

                bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

                /* SCREENCOPY_DUMP=1: stage the captured image into the readback
                 * buffer so it can be written out and LOOKED AT. Claiming a
                 * capture happened is not the same as showing what is in it. */
                { static int sd = -1;
                  if (sd < 0) { const char* e = getenv("SCREENCOPY_DUMP"); sd = e ? atoi(e) : 0; }
                  if (sd && s_d3d.readback_buf) {
                      D3D12_RESOURCE_BARRIER t = {0};
                      t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                      t.Transition.pResource   = s_screen_copy;
                      t.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                      t.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                      t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                      s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &t);

                      D3D12_TEXTURE_COPY_LOCATION cd = {0}, cs = {0};
                      cd.pResource = s_d3d.readback_buf;
                      cd.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                      cd.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
                      cd.PlacedFootprint.Footprint.Width    = s_d3d.width;
                      cd.PlacedFootprint.Footprint.Height   = s_d3d.height;
                      cd.PlacedFootprint.Footprint.Depth    = 1;
                      cd.PlacedFootprint.Footprint.RowPitch = s_d3d.readback_pitch;
                      cs.pResource = s_screen_copy;
                      cs.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                      s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cd, 0, 0, 0, &cs, NULL);

                      t.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                      t.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                      s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &t);
                      s_sc_dump_pending = 1;
                  } }
            }

}

/* rsx_topology -> D3D_PRIMITIVE_TOPOLOGY. Spelled out rather than relying on
 * the two enums happening to agree: the draw record carries the neutral value
 * so a second backend can read it, and this is the one place it becomes a D3D
 * one. */
static D3D12_PRIMITIVE_TOPOLOGY topo_to_d3d(u32 t)
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS:         return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case RSX_TOPOLOGY_LINES:          return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case RSX_TOPOLOGY_LINE_STRIP:     return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case RSX_TOPOLOGY_TRIANGLE_STRIP: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    case RSX_TOPOLOGY_TRIANGLES:      return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    default:                          return D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    }
}

/* GCM_GUEST_FB=<off>,<w>,<h>,<pitch> -- present the guest display buffer.
 *
 * A title that composites its final image with the RSX 2D engine assembles it
 * in GUEST memory: nv3089_blit is a CPU copy and never touches D3D12, and the
 * draw pass below only runs when a recorded draw targets the display surface,
 * which for such a title never happens. The frame is finished, in the wrong
 * memory, and the swapchain shows only the clear. Copy it across.
 *
 * Off unless the offset and geometry are given, so nothing else changes. */
/* GPU-side composite of an offscreen RT onto the backbuffer.
 *
 * A title that finishes its frame with the RSX 2D engine blits a rendered
 * surface into the display buffer. That surface lives in guest RAM, which the
 * D3D12 path never writes -- the scene is on the GPU -- so the CPU copy in
 * nv3089_blit faithfully moves zeros. The backend already holds the same
 * surface as a texture, so do the composite here instead. Triggered from
 * cellGcmSys under GCM_COMPOSITE_RT. */
static u32 s_composite_src = 0;
static int s_last_drawn_slot = -1;
static u32 s_last_drawn_off  = 0;
static u32 s_composite_env_off = 0;
static int s_comp_env_init = 0, s_frame_drew_composite = 0;

void rsx_d3d12_composite_from_offscreen(u32 raw_off) { s_composite_src = raw_off; }

static void composite_present(u32 fi)
{
    u32 want = s_composite_src;
    s_composite_src = 0;
    if (!want) {
        /* GCM_COMPOSITE_RT=<off>[@frame]: continuous mode. Titles whose
         * flip arrives by a path other than the FIFO flip word (import
         * cellGcmSetFlip, ticker present) never arm the hook from
         * cellGcmSys, so honour the env here instead. Gated on the draw
         * flag (this frame's draws actually targeted the RT): the old
         * boot-absolute @frame gate missed video-mode changes (frame_count
         * resets; observed a session with composite RTs full and the
         * screen black) and copied legitimately-empty RTs during
         * direct-display phases. */
        static u32 env_off = 0, env_from = 0; static int env_init = 0;
        if (!env_init) { env_init = 1;
            const char* e = rsx_env_once("GCM_COMPOSITE_RT");
            if (e) { char* end;
                env_off = (u32)strtoul(e, &end, 0);
                if (*end == '@') env_from = (u32)strtoul(end + 1, NULL, 0); } }
        int drew = s_frame_drew_composite;   /* consume: per-frame one-shot */
        s_frame_drew_composite = 0;
        if (env_off && env_off != 2u && drew
            && (!env_from || s_d3d.frame_count >= (u64)env_from))
            want = env_off;
    }
    if (!want) return;
    /* want == 2 means "whatever this frame's draws targeted" -- the one thing
     * guaranteed to hold geometry, and immune to the offset collision above. */
    int i;
    if (want == 2u) { i = s_last_drawn_slot; want = s_last_drawn_off; }
    else            { i = off_rt_find(want); }
    if (i < 0 || !s_d3d.off_rt[i].res) return;
    OffRT* r = &s_d3d.off_rt[i];
    /* Same-format copy only; a half-float source would need a converting draw. */
    if (r->dxgi != DXGI_FORMAT_R8G8B8A8_UNORM) {
        static int w1 = 0;
        if (w1++ < 2)
            fprintf(stderr, "[COMPOSITE] RT 0x%08X is dxgi=%u, not R8G8B8A8 -- needs a draw%c",
                    want, r->dxgi, 10);
        return;
    }
    u32 cw = r->w < s_d3d.width  ? r->w : s_d3d.width;
    u32 ch = r->h < s_d3d.height ? r->h : s_d3d.height;
    if (!cw || !ch) return;
    /* Portrait->landscape: the title assembles its final frame rotated 90
     * degrees inside the offscreen RT (720x1280 for a 1280x720 target).
     * CopyTextureRegion cannot rotate -- the straight copy above would crop
     * the wrong square -- so pull the RT back to the CPU, rotate there, and
     * push it into the backbuffer through the upload heap. GCM_COMPOSITE_ROT
     * selects the direction (90 default, 270 alt); only the boot tells them
     * apart. Mirrors the RTT_SAVERT readback idiom (wait_for_gpu then Map). */
    if (r->w < r->h && s_d3d.width > s_d3d.height
        && s_d3d.width == r->h && s_d3d.height == r->w) {
        static ID3D12Resource* rb = NULL;   /* readback: rotated-src pixels */
        static ID3D12Resource* up = NULL;   /* upload: rotated-dst rows     */
        static int rot = -1, rmsg = 0, rb_valid = 0;
        u32 sw = r->w, sh = r->h, dw = s_d3d.width, dh = s_d3d.height;
        u32 sp = (sw * 4u + 255u) & ~255u, dp = (dw * 4u + 255u) & ~255u;
        if (rot < 0) { const char* e = getenv("GCM_COMPOSITE_ROT");
                       rot = (e && atoi(e) == 270) ? 270 : 90; }
        if (!rb) {
            D3D12_HEAP_PROPERTIES hr = {0}; hr.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = (u64)sp * sh; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hr, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                    &IID_ID3D12Resource, (void**)&rb))) return;
            D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC ub = bd; ub.Width = (u64)dp * dh;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &ub,
                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                    &IID_ID3D12Resource, (void**)&up))) return;
        }
        D3D12_RESOURCE_BARRIER tb = {0};
        tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        tb.Transition.pResource = r->res;
        tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        tb.Transition.StateBefore = r->st;
        tb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &tb);
        D3D12_TEXTURE_COPY_LOCATION csrc = {0}, cdst = {0};
        csrc.pResource = r->res;
        csrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        csrc.SubresourceIndex = 0;
        cdst.pResource = rb;
        cdst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        cdst.PlacedFootprint.Offset = 0;
        cdst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        cdst.PlacedFootprint.Footprint.Width = sw;
        cdst.PlacedFootprint.Footprint.Height = sh;
        cdst.PlacedFootprint.Footprint.Depth = 1;
        cdst.PlacedFootprint.Footprint.RowPitch = sp;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0,
                                                  &csrc, NULL);
        tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        tb.Transition.StateAfter = r->st;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &tb);
        /* The RT->rb copy above is queued on the OPEN command list -- it only
         * executes at present. Map would race it (observed: fc1000 had
         * 230400px of RT content, composite emitted zeros). So consume the
         * PREVIOUS frame's readback (already executed + fenced) and let this
         * frame's copy feed the next: one frame of latency, irrelevant for a
         * menu/attract composite. First frame past the gate just arms. */
        if (!rb_valid) { rb_valid = 1; return; }
        wait_for_gpu_required();   /* ensure last frame's list (the rb copy) completed */
        u32* spx = NULL; D3D12_RANGE rr = {0, (SIZE_T)sp * sh};
        if (SUCCEEDED(rb->lpVtbl->Map(rb, 0, &rr, (void**)&spx)) && spx) {
            /* Uniform/empty readback: no real content is being presented
             * through this RT this phase (transient draws, cleared scratch,
             * fade screens). Compositing it would blank the direct-drawn
             * frame -- observed m58: the intro went black the moment
             * transient 01C30000 draws armed the draw gate. Sample ~512
             * spread pixels; all equal => skip the present, keep whatever
             * the frame's own draws put on screen. */
            u64 np = (u64)(sp / 4u) * sh;
            u32 ref = spx[0];
            int has = 0;
            for (u32 k = 1; k < 512 && !has; k++)
                if (spx[(u64)k * (np / 512u ? np / 512u : 1u)] != ref) has = 1;
            if (!has) { rb->lpVtbl->Unmap(rb, 0, NULL); return; }
            u32* dpx = NULL; D3D12_RANGE nr = {0, 0};
            if (SUCCEEDED(up->lpVtbl->Map(up, 0, &nr, (void**)&dpx)) && dpx) {
                if (rmsg++ < 3)
                    fprintf(stderr, "[COMPOSITE] rot=%d %ux%u -> %ux%u%c", rot,
                            sw, sh, dw, dh, 10);
                for (u32 y = 0; y < dh; y++)
                    for (u32 x = 0; x < dw; x++) {
                        u32 sx, sy;
                        if (rot == 90) { sx = sw - 1 - y; sy = x; }
                        else           { sx = y; sy = sh - 1 - x; }
                        dpx[(u64)y * (dp / 4u) + x] = spx[(u64)sy * (sp / 4u) + sx];
                    }
                up->lpVtbl->Unmap(up, 0, NULL);
            }
            rb->lpVtbl->Unmap(rb, 0, NULL);
        }
        D3D12_RESOURCE_BARRIER ob = {0};
        ob.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        ob.Transition.pResource = s_d3d.render_targets[fi];
        ob.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        ob.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ob.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &ob);
        D3D12_TEXTURE_COPY_LOCATION usrc = {0}, bdst = {0};
        usrc.pResource = up;
        usrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        usrc.PlacedFootprint.Offset = 0;
        usrc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        usrc.PlacedFootprint.Footprint.Width = dw;
        usrc.PlacedFootprint.Footprint.Height = dh;
        usrc.PlacedFootprint.Footprint.Depth = 1;
        usrc.PlacedFootprint.Footprint.RowPitch = dp;
        bdst.pResource = s_d3d.render_targets[fi];
        bdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        bdst.SubresourceIndex = 0;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &bdst, 0, 0, 0,
                                                  &usrc, NULL);
        ob.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        ob.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &ob);
        return;
    }
    { static int n = 0;
      if (n++ < 3) fprintf(stderr, "[COMPOSITE] RT 0x%08X %ux%u -> backbuffer%c",
                           want, cw, ch, 10); }

    D3D12_RESOURCE_BARRIER b[2] = {0};
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource   = r->res;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = r->st;
    b[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1] = b[0];
    b[1].Transition.pResource   = s_d3d.render_targets[fi];
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, b);

    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_d3d.render_targets[fi];
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
    sl.pResource = r->res;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
    D3D12_BOX box = {0};
    box.left = 0; box.top = 0; box.front = 0;
    box.right = cw; box.bottom = ch; box.back = 1;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, &box);

    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[0].Transition.StateAfter  = r->st;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, b);
}


static void guest_fb_present(u32 fi)
{
    static int inited = 0;
    static u32 off, gw, gh, gpitch, up_pitch;
    static ID3D12Resource* up = NULL;
    if (!inited) {
        inited = 1;
        const char* e = rsx_env_once("GCM_GUEST_FB");
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (!e || sscanf(e, "%i,%u,%u,%u", &a, &b, &c, &d) != 4 || !b || !c) return;
        off = a; gw = b; gh = c; gpitch = d;
        up_pitch = (gw * 4u + 255u) & ~255u;      /* D3D12 wants 256-byte rows */
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width  = (u64)up_pitch * gh; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&up)))
            up = NULL;
        fprintf(stderr, "[GUESTFB] presenting guest 0x%08X %ux%u pitch %u -> backbuffer%c",
                off, gw, gh, gpitch, 10);
    }
    if (!up) return;
    batch_ring_settle();
    { extern u8* vm_base;
      if (!vm_base) return;
      /* RSX local memory is mapped at guest 0xC0000000. */
      const u8* srow = vm_base + 0xC0000000u + off;
      void* m = NULL; D3D12_RANGE nr = {0, 0};
      if (FAILED(up->lpVtbl->Map(up, 0, &nr, &m)) || !m) return;
      for (u32 y = 0; y < gh; y++) {
          const u8* s = srow + (size_t)y * gpitch;
          u8* dp = (u8*)m + (size_t)y * up_pitch;
          for (u32 x = 0; x < gw; x++) {   /* guest B,G,R,A -> backbuffer R,G,B,A */
              dp[x*4+0] = s[x*4+2]; dp[x*4+1] = s[x*4+1];
              dp[x*4+2] = s[x*4+0]; dp[x*4+3] = 0xFF;
          }
      }
      D3D12_RANGE wr = {0, (SIZE_T)up_pitch * gh};
      up->lpVtbl->Unmap(up, 0, &wr); }

    D3D12_RESOURCE_BARRIER gb = {0};
    gb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    gb.Transition.pResource   = s_d3d.render_targets[fi];
    gb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    gb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    gb.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &gb);

    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_d3d.render_targets[fi];
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
    sl.pResource = up; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Offset = 0;
    sl.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
    sl.PlacedFootprint.Footprint.Width    = gw;
    sl.PlacedFootprint.Footprint.Height   = gh;
    sl.PlacedFootprint.Footprint.Depth    = 1;
    sl.PlacedFootprint.Footprint.RowPitch = up_pitch;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, NULL);

    gb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    gb.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &gb);
}


static void shader_compile_draw(D3D12DrawRecord* dr)
{
        if (dr->fp_addr) {
            u32 udim[16][2]; u16 pso_n = 0;
            vp_get_fp_pso(dr->vs_idx, dr->fp_addr, dr->blend_key, dr_num_rts(dr),
                          dr_rt_dxgi(dr), dr->fp_ctrl, dr_alpha_key(dr),
                          dr_unnorm(dr, udim), udim, dr->cmask, dr->cull, dr->bias_key,
                          dr_cube_mask(dr), dr->ds_key, dr->fp_snap, &pso_n, dr);
            /* If the program's structure changed after this draw was recorded
             * (the guest rewrote ucode at the same address), the b1 snapshot's
             * fp_constants[N] no longer matches the compiled shader -- redo it
             * from the ucode that was just hashed. If the re-read still
             * disagrees (the address now holds recycled memory: collect
             * returns 0 or a different count), fall back to the constants
             * captured when the PSO was built -- the shader reads
             * fp_constants[pso_n] and zero-filling it renders black. */
            if (pso_n && dr->fp_const_n != (u32)pso_n) {
                vp_record_fp_b1(dr->cb_slot, dr);
                if (dr->fp_const_n != (u32)pso_n)
                    vp_serve_pso_consts(dr->cb_slot, dr, pso_n);
            }
        }
}

/* The legacy switch controls only the optional non-pooled prepass.
 * Pool prefetch and the explicit owner-resolution walk are required passes. */
static void shader_prepare_draw(D3D12DrawRecord* dr,int use_pool)
{
    if (use_pool || !single_pso_on()) {
        shader_prefetch_active=use_pool;
        shader_compile_draw(dr);
        shader_prefetch_active=0;
    }
}

static ID3D12PipelineState* vp_select_draw_pso(const D3D12DrawRecord* dr,
                                               ID3D12PipelineState* compiled)
{
    rsx_pso_trace_select(compiled == NULL);
    return rsx_d3d12_fallback_select(compiled, s_d3d.tex_ready, dr->depth_slot != 0,
        s_d3d.pipeline_state_vp, s_d3d.pipeline_state_vp_color,
        s_d3d.pipeline_state_vp_no_depth, s_d3d.pipeline_state_vp_color_no_depth);
}

static void submit_recorded_commands(void)
{
    double started = perf_on() ? perf_now() : 0.0;
    rsx_chain_mark(&s_chain);
    HRESULT hr = s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
    rsx_chain_span(&s_chain, &s_chain.row.close_ms);
    if (perf_on()) s_perf_close += perf_now() - started;
    if (FAILED(hr)) {
        fprintf(stderr, "[D3D12] Command list close failed: 0x%08X\n", (unsigned)hr);
        abort();
    }
    ID3D12CommandList* cmd_lists[] = {(ID3D12CommandList*)s_d3d.cmd_list};
    started = perf_on() ? perf_now() : 0.0;
    rsx_chain_mark(&s_chain);
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, cmd_lists);
    rsx_chain_span(&s_chain, &s_chain.row.execute_ms);
    if (perf_on()) s_perf_execute += perf_now() - started;
    vc_records_submitted();
}

static void perf_batch_finish(double started)
{
    static double s_t_prev = 0.0; static int s_n = 0;
    double now = perf_now();
    if (s_t_prev == 0.0) s_t_prev = started;
    s_perf_frame += now - s_t_prev;
    s_perf_rf += now - started;
    s_t_prev = now;
    if (++s_n % 20 == 0) {
        texture_profile_log();
        double fr = s_perf_frame > 0 ? s_perf_frame : 1;
        fprintf(stderr, "[PERF] %.2f batches/s | tex %.2fs (%.0f%%, %d calls) | vtx %.2fs"
                        " (%.0f%%, %.0fk verts) | render_frame %.2fs (%.0f%%)"
                        " | prepass %.2fs (%.0f%%) [srv %.2fs %.0f%% | pso %.2fs %.0f%% %d calls %d MISS %dKB hashed] | outside_render %.2fs (%.0f%%)%c",
                20.0 / fr,
                s_perf_tex, 100.0 * s_perf_tex / fr, s_perf_ntex,
                s_perf_vtx, 100.0 * s_perf_vtx / fr,
                (double)s_perf_nverts / 1000.0,
                s_perf_rf, 100.0 * s_perf_rf / fr,
                s_perf_pre, 100.0 * s_perf_pre / fr,
                s_perf_srv, 100.0 * s_perf_srv / fr,
                s_perf_pso, 100.0 * s_perf_pso / fr,
                s_perf_pso_calls, s_perf_pso_miss, s_perf_pso_hashbytes / 1024,
                fr - s_perf_rf, 100.0 * (fr - s_perf_rf) / fr, 10);
        fprintf(stderr, "[PERF] command_close %.3fs | command_execute %.3fs (CPU wall; included in render_frame)\n", s_perf_close, s_perf_execute);
        s_perf_close = s_perf_execute = 0.0;
        s_perf_frame = 0.0; s_perf_tex = 0.0; s_perf_vtx = 0.0; s_perf_rf = 0.0;
        s_perf_gpu = 0.0; s_perf_pre = 0.0; s_perf_srv = 0.0; s_perf_pso = 0.0;
        s_perf_pso_calls = 0; s_perf_pso_miss = 0; s_perf_pso_hashbytes = 0;
        s_perf_ntex = 0; s_perf_texbytes = 0; s_perf_nverts = 0;
    }
}

static void rsx_vertex_profile_finish(void);

/* Issue 333, item 2. The masks of one record against its flags
 * (rsx_record_masks.h). */
static unsigned record_mask_diff(const D3D12DrawRecord* dr)
{
    rsx_record_mask_view v;
    v.tex_set = &dr->tex[0].set;
    v.tex_set_stride = sizeof dr->tex[0];
    v.tex_rt = dr->tex_rt;
    v.depth_enabled = &dr->depth_view[0].enabled;
    v.depth_stride = sizeof dr->depth_view[0];
    v.tex_set_mask = dr->tex_set_mask;
    v.tex_rt_mask = dr->tex_rt_mask;
    v.depth_view_mask = dr->depth_view_mask;
    return rsx_record_mask_diff(&v);
}

/* RSX_RECORD_MASKS_CHECK=1: the masks of each draw record of the batch
 * against its flags, once per batch. The line must show differ=0 with
 * RSX_RECORD_MASKS=0 and with 1: a nonzero count names a writer of a flag
 * that does not keep its mask bit. */
static u64 s_recmask_records, s_recmask_differ;
static void record_masks_check_pass(void)
{
    s_recmask_records = 0;
    s_recmask_differ = 0;
    for (u32 d = 0; d < s_d3d.draw_count && d < MAX_DRAWS; d++) {
        const D3D12DrawRecord* dr = &s_d3d.draws[d];
        if (!dr->is_vp || dr->is_clear) continue;
        s_recmask_records++;
        if (record_mask_diff(dr)) s_recmask_differ++;
    }
    fprintf(stderr, "[recmask] masks=%d records=%llu differ=%llu\n",
            rsx_record_masks_on(), (unsigned long long)s_recmask_records,
            (unsigned long long)s_recmask_differ);
}

/* The render target indices of a record from another record of the batch
 * (the memo path of the resolve loop): the array and its mask. */
static void record_rt_copy(D3D12DrawRecord* dr, const D3D12DrawRecord* src)
{
    memcpy(dr->tex_rt, src->tex_rt, sizeof dr->tex_rt);
    dr->tex_rt_mask = src->tex_rt_mask;
}

/* Only legacy vertices use descriptor zero. VP draws bind their own tables.
 * Save the bytes at the original upload point. A later bind or guest write
 * must not change the image that a legacy draw sees after an unbind. */
static const u8* atlas_source(const u8* memory)
{
    if (!s_d3d.srv_heap || !s_d3d.pipeline_state_tex) return NULL;
    if (s_d3d.tex_bound && s_d3d.tex_dirty && memory) {
        const u8* pixels = memory + s_d3d.tex_src_offset;
        const u64 bytes = (u64)s_d3d.tex_w * s_d3d.tex_h;
        static int always = -1;
        if (always < 0) {
            const char* e = getenv("RSX_ATLAS_ALWAYS");
            always = e && e[0] == '1';
        }
        if (!always && !s_d3d.vb_offset && bytes && bytes <= sizeof s_d3d.tex_pixels) {
            memcpy(s_d3d.tex_pixels, pixels, (size_t)bytes);
            s_d3d.tex_pending = 1;
            s_d3d.tex_ready = 1;
            s_d3d.tex_dirty = 0;
            static unsigned saved;
            if (++saved == 1 || !(saved & 1023))
                fprintf(stderr, "[atlas] deferred=%u size=%ux%u\n", saved, s_d3d.tex_w, s_d3d.tex_h);
            return NULL;
        }
        s_d3d.tex_pending = 0;
        return pixels;
    }
    return s_d3d.tex_pending && s_d3d.vb_offset ? s_d3d.tex_pixels : NULL;
}

static void render_frame(void)
{
    double _rf0 = perf_on() ? perf_now() : 0.0;
    rsx_vertex_profile_finish();
    if (!s_chain_checked) {
        s_chain_checked = 1;
        if (rsx_chain_configure(&s_chain, rsx_env_once("RSX_CHAIN_RECORD"), rsx_env_once("RSX_PHASE_CSV"),
                                rsx_env_once("RSX_CHAIN_ARM_FILE"))) {
            fprintf(stderr, "[rsxchain] invalid RSX_CHAIN_RECORD (expected 0..%d with a RSX_PHASE_CSV path)\n",
                RSX_CHAIN_RECORD_MAX);
            abort();
        }
        if (rsx_chain_retain(&s_chain, rsx_env_once("RSX_CHAIN_FRAMES"))) {
            fprintf(stderr, "[rsxchain] invalid RSX_CHAIN_FRAMES (expected 0..%d)\n", RSX_CHAIN_FRAMES_MAX);
            abort();
        }
        if (rsx_chain_stages(&s_chain, rsx_env_once("RSX_CHAIN_STAGES"))) {
            fprintf(stderr, "[rsxchain] invalid RSX_CHAIN_STAGES (expected 0 or 1 with the record on)\n");
            abort();
        }
    }
    rsx_chain_batch_begin(&s_chain);
    u32 fi = s_d3d.frame_index;
    double ph0 = phase_on() ? perf_now() : 0.0;
    if (phase_on()) {
        memset(&s_phase, 0, sizeof s_phase);
        if (s_phase_last_end) s_phase.gap = ph0 - s_phase_last_end;
        s_phase.frames = 1; s_phase.ops = s_d3d.draw_count;
    }

    /* Drain the GPU before touching shared upload resources (vp_vb vertices,
     * vp_cb constants, per-frame texture staging): the previous frame's draws
     * may still be reading them, and overwriting mid-flight tears geometry
     * (gcm/cube: triangles mixing stale and new vertices -> missing/sliver
     * polygons). These workloads are a few draws/frame, so full serialisation
     * costs little. */
    if (batch_ring_on()) {
        batch_ring_begin();
        texture_retention_begin_batch();
        guest_sampler_begin_batch();
    } else {
        gpu_pso_retire();
        texture_retention_begin_batch();
        guest_sampler_retire();
    }
    if (phase_on()) s_phase.drain = perf_now() - ph0;
    phase_gpu_collect();

    /* Resolve depth resources before recording. No color-target change
     * discards an existing guest depth surface. Only records that test or
     * clear depth/stencil get an attachment: colour-only records keep stale
     * zeta offsets, and preparing those filled the address-keyed cache
     * (#245). Slot 0 means no DSV is bound for that record. */
    {
    ID3D12Resource* _prev_depth_res[RSX_D3D12_DEPTH_CAPACITY];
    const u32 _prev_depth_n = s_d3d.depth_cache.count;
    for (u32 _di = 0; _di < _prev_depth_n && _di < RSX_D3D12_DEPTH_CAPACITY; ++_di)
        _prev_depth_res[_di] = s_d3d.depth_cache.surfaces[_di].resource;
    for (u32 d = 0; d < s_d3d.draw_count && d < MAX_DRAWS; ++d) {
        D3D12DrawRecord* dr = &s_d3d.draws[d];
        if (!dr->is_vp) continue;
        if (!rsx_d3d12_depth_required(dr->is_clear, dr->clear_flags, (uint32_t)dr->ds_key)) {
            dr->depth_slot = 0;
            continue;
        }
        u32 w = dr->rt_w > s_d3d.width ? dr->rt_w : s_d3d.width;
        u32 h = dr->rt_h > s_d3d.height ? dr->rt_h : s_d3d.height;
        if (w < 2048) w = 2048;
        if (h < 2048) h = 2048;
        /* A surface that grows is replaced, and its descriptors with it. */
        if (batch_ring_on() && rsx_d3d12_depth_replaces(&s_d3d.depth_cache, dr->zeta_off, w, h)) batch_ring_settle();
        HRESULT result = rsx_d3d12_depth_prepare(&s_d3d.depth_cache,
            s_d3d.device, s_d3d.dsv_heap, s_d3d.dsv_step,
            dr->zeta_off, w, h, &dr->depth_slot);
        if (FAILED(result)) {
            fprintf(stderr, "[D3D12] Depth surface 0x%08X failed: 0x%08lX\n",
                dr->zeta_off, (unsigned long)result);
            exit(1);
        }
    }
    if (s_d3d.depth_cache.count != _prev_depth_n) {
        s_srv_res_gen++;
    } else {
        for (u32 _di = 0; _di < _prev_depth_n && _di < RSX_D3D12_DEPTH_CAPACITY; ++_di) {
            if (s_d3d.depth_cache.surfaces[_di].resource != _prev_depth_res[_di]) {
                s_srv_res_gen++;
                break;
            }
        }
    }
    }
    /* Depth resources are now fixed for this batch: resolve D24 texture reads. */
    {
        u8 written[RSX_D3D12_DEPTH_CAPACITY + 1] = {0};
        u32 last_user[RSX_D3D12_DEPTH_CAPACITY + 1] = {0};
        const unsigned _prev_alias_n = s_alias_n;
        native_depth_batch_begin();
        for (u32 d = 0; d < s_d3d.draw_count && d < MAX_DRAWS; ++d)
            native_depth_prepare(&s_d3d.draws[d], d, written, last_user);
        if (s_alias_n != _prev_alias_n) s_srv_res_gen++;
    }

    /* Compile the real vertex program once its microcode is captured, and keep
     * the constant bank uploaded for the VS. */
    /* The base VP pipeline gates the ENTIRE vertex-program draw pass below
     * (`if (s_d3d.vp_ready ...)`). The old trigger also required the microcode
     * size to differ from the last compile, so a title whose first captured
     * program has the same byte count as vp_compiled_bytes never built the base
     * pipeline -- and then every is_vp draw record was silently dropped: draws
     * recorded, constants uploaded, per-draw VS compiled and cached, and not one
     * of them submitted. While !vp_ready there is nothing to be stale against,
     * so only the "have microcode" test belongs here. */
    if (s_d3d.current_rsx_state && !s_d3d.vp_ready &&
        s_d3d.current_rsx_state->vp_ucode_bytes >= 16)
        compile_vp();
    /* Per-draw VP constants are snapshotted at record time (vp_record_cb). */

    /* Lazily create the readback buffer the first time a dump is requested. */
    if (s_d3d.dump_frames_left > 0 && !s_d3d.readback_buf) {
        s_d3d.readback_pitch = (s_d3d.width * 4 + 255) & ~255u;
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (u64)s_d3d.readback_pitch * s_d3d.height;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.readback_buf);
    }

    /* Reset command allocator and list */
    ID3D12CommandAllocator* allocator = batch_ring_on() ? batch_ring_allocator() : s_d3d.cmd_allocators[fi];
    allocator->lpVtbl->Reset(allocator);
    s_cpu_surface_recording=1;
    s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, allocator, NULL);
    unsigned gscale = gpu_scale_begin(s_d3d.cmd_list);
    phase_gpu_begin();

    /* Upload the bound font atlas into an R8_UNORM texture and create its SRV.
     * The atlas is a linear 8-bit coverage map, so a straight row copy (no
     * deswizzle) suffices. It is a DYNAMIC glyph cache -- the game rasterizes
     * new glyphs into it over time -- so re-upload whenever it is dirty (set on
     * every bind), not just once. Uploading only on first bind left every glyph
     * added after frame 1 sampling stale texels -> torn text. The backend is
     * synchronous (wait_for_gpu each frame), so recreating the resource per
     * dirty frame is safe. */
    extern uint8_t* vm_base;
    const u8* atlas_pixels = atlas_source(vm_base);
    if (atlas_pixels) {
        s_d3d.tex_ready = 0;
        u32 w = s_d3d.tex_w, h = s_d3d.tex_h;
        u32 pitch = (w + 255) & ~255u;   /* D3D12 requires 256-byte row pitch */

        batch_ring_settle();
        if (s_d3d.tex_resource) { s_d3d.tex_resource->lpVtbl->Release(s_d3d.tex_resource); s_d3d.tex_resource = NULL; }
        if (s_d3d.tex_upload)   { s_d3d.tex_upload->lpVtbl->Release(s_d3d.tex_upload);     s_d3d.tex_upload = NULL; }

        D3D12_HEAP_PROPERTIES hp_def = {0}; hp_def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        HRESULT thr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp_def, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.tex_resource);

        D3D12_HEAP_PROPERTIES hp_up = {0}; hp_up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC ud = {0};
        ud.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        ud.Width = (u64)pitch * h; ud.Height = 1; ud.DepthOrArraySize = 1; ud.MipLevels = 1;
        ud.SampleDesc.Count = 1; ud.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(thr))
            thr = s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp_up, D3D12_HEAP_FLAG_NONE, &ud,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.tex_upload);

        if (SUCCEEDED(thr)) {
            void* mapped = NULL;
            D3D12_RANGE nr = {0, 0};
            if (SUCCEEDED(s_d3d.tex_upload->lpVtbl->Map(s_d3d.tex_upload, 0, &nr, &mapped)) && mapped) {
                for (u32 y = 0; y < h; y++)
                    memcpy((u8*)mapped + (u64)y * pitch, atlas_pixels + (u64)y * w, w);
                s_d3d.tex_upload->lpVtbl->Unmap(s_d3d.tex_upload, 0, NULL);

                D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
                dst.pResource = s_d3d.tex_resource;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = 0;
                src.pResource = s_d3d.tex_upload;
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint.Offset = 0;
                src.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8_UNORM;
                src.PlacedFootprint.Footprint.Width    = w;
                src.PlacedFootprint.Footprint.Height   = h;
                src.PlacedFootprint.Footprint.Depth    = 1;
                src.PlacedFootprint.Footprint.RowPitch = pitch;
                s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);

                D3D12_RESOURCE_BARRIER tb = {0};
                tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tb.Transition.pResource   = s_d3d.tex_resource;
                tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                tb.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &tb);

                D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
                sv.Format = DXGI_FORMAT_R8_UNORM;
                sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Texture2D.MipLevels = 1;
                D3D12_CPU_DESCRIPTOR_HANDLE sh;
                s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
                s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, s_d3d.tex_resource, &sv, sh);

                s_d3d.tex_ready = 1;
                s_d3d.tex_pending = 0;
                s_d3d.tex_dirty = 0;
                { static int _au = 0; if (_au++ < 3)
                    printf("[D3D12] atlas uploaded (%ux%u R8) -> textured\n", w, h); }
            }
        }
    }

    /* Frames with no ops (init/boot presents) don't count against the cap --
     * PNG-decode-heavy titles burn hundreds of empty presents before the first
     * real draw. */
    if (rsx_env_once("RTT_DUMP") && s_d3d.draw_count > 0) { static int _f=0; int _cap = atoi(rsx_env_once("RTT_DUMP")); if (_cap < 2) _cap = 14; if (_f++ < _cap) {
        fprintf(stderr, "[RTT] frame %d: %u ops\n", _f, s_d3d.draw_count);
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
            D3D12DrawRecord* r = &s_d3d.draws[_d];
            fprintf(stderr, "[RTT]  op%02u %s rt=0x%X mrt=0x%X/0x%X/0x%X t0=0x%X fp=0x%X n=%u cmask=%X vp=%u,%u %ux%u blend=%d\n",
                _d, r->is_clear?"CLR ":(r->is_vp?"draw":"leg "), r->rt_off,
                r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                r->tex[0].raw, r->fp_addr, r->vertex_count,
                r->cmask, r->vp_x, r->vp_y, r->vp_w, r->vp_h, r->blend);
        }
    } }

    /* Debug: RTT_PASS=N shows pass N's output directly on screen (drops later
     * ops, retargets pass N to the backbuffer). */
    { const char* rp = rsx_env_once("RTT_PASS");
      if (rp) {
        int keep = atoi(rp), seen = 0; u32 cut = s_d3d.draw_count;
        int viewrt = rsx_env_once("RTT_VIEWRT") != NULL;
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
            D3D12DrawRecord* r = &s_d3d.draws[_d];
            if (r->is_clear || !r->is_vp) continue;
            if (seen == keep) {
                /* Alone: retarget op N to the backbuffer. With RTT_VIEWRT:
                 * keep op N intact and pull the display composite forward so
                 * the chosen RT is shown as of this point in the chain. */
                if (!viewrt) { r->rt_off = 0; r->rt_mrt[0] = r->rt_mrt[1] = r->rt_mrt[2] = 0; }
                cut = _d + 1;
                break;
            }
            seen++;
        }
        if (viewrt) {
            for (u32 _j = cut; _j < s_d3d.draw_count && _j < MAX_DRAWS; _j++) {
                D3D12DrawRecord* r = &s_d3d.draws[_j];
                if (r->is_vp && !r->is_clear && r->rt_off == 0) {
                    if (cut < MAX_DRAWS) s_d3d.draws[cut++] = *r;
                    break;
                }
            }
        }
        s_d3d.draw_count = (cut < s_d3d.draw_count) ? cut : s_d3d.draw_count;
      } }

    /* DRAW_LIMIT=<N>: keep only the first N recorded ops this frame. The duck's
     * draws are ops 00..~03 of every frame, so a small limit shows the ducks
     * alone -- separating "the ducks never rasterize" from "later geometry is
     * painted over them". Diagnostic only. */
    { static int lim = -1;
      if (lim < 0) { const char* e = getenv("DRAW_LIMIT"); lim = e ? atoi(e) : 0; }
      if (lim > 0 && s_d3d.draw_count > (u32)lim) s_d3d.draw_count = (u32)lim; }

    /* DRAW_SKIP_TEX=<hex raw offset>: drop every op binding that texture on
     * unit 0. The ducks sit behind the water's slab geometry, so removing the
     * occluder is the way to see whether the duck itself renders. Diagnostic. */
    { static const char* sk = (const char*)1; static u32 want = 0;
      if (sk == (const char*)1) sk = getenv("DRAW_SKIP_TEX");
      want = draw_filter_tex(sk);
      if (want) {
        u32 keep = 0;
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
            if (!s_d3d.draws[_d].is_clear && s_d3d.draws[_d].tex[0].raw == want) continue;
            if (keep != _d) s_d3d.draws[keep] = s_d3d.draws[_d];
            keep++;
        }
        s_d3d.draw_count = keep;
      } }

    /* DRAW_KEEP_TEX=<hex raw offset>: the inverse -- keep only the ops binding
     * that texture (plus clears). Isolates one object from everything drawn over
     * it, which is what finally shows the duck on its own. Diagnostic. */
    { static const char* kp = (const char*)1; static u32 want = 0;
      if (kp == (const char*)1) kp = getenv("DRAW_KEEP_TEX");
      want = draw_filter_tex(kp);
      /* DRAW_KEEP_NOCLEAR=1: also drop the clears. Keeping them preserves their
       * ORIGINAL position in the batch, so a clear that originally ran after the
       * kept draws still runs after them -- and wipes the very geometry being
       * isolated. That makes an object that renders fine look like it renders
       * nothing. */
      static int noclr = -1;
      if (noclr < 0) { const char* e = getenv("DRAW_KEEP_NOCLEAR"); noclr = e ? atoi(e) : 0; }
      /* DRAW_KEEP_BLEND=0|1: further restrict DRAW_KEEP_TEX to draws with that
       * blend flag. A mesh drawn twice -- once opaque, once blended -- is two
       * different passes (body vs reflection shell) that a texture filter alone
       * cannot separate. */
      static int kblend = -2;
      if (kblend == -2) { const char* e = getenv("DRAW_KEEP_BLEND");
                          kblend = e ? atoi(e) : -1; }
      if (want) {
        /* Emit the CLEARS FIRST, then the kept draws. Preserving the original
         * order means a clear that ran after them still runs after them and
         * wipes the isolated geometry; dropping the clears entirely (noclr)
         * leaves stale DEPTH that rejects most of its fragments. Neither shows
         * the object properly -- clear, then draw, does. */
        static D3D12DrawRecord kept[RSX_DRAWS_LIMIT];
        u32 nk = 0;
        if (!noclr)
            for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++)
                if (s_d3d.draws[_d].is_clear && nk < MAX_DRAWS) kept[nk++] = s_d3d.draws[_d];
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++)
            if (!s_d3d.draws[_d].is_clear && s_d3d.draws[_d].tex[0].raw == want
                && (kblend < 0 || s_d3d.draws[_d].blend == kblend)
                && nk < MAX_DRAWS)
                kept[nk++] = s_d3d.draws[_d];
        for (u32 _k = 0; _k < nk; _k++) s_d3d.draws[_k] = kept[_k];
        s_d3d.draw_count = nk;
      } }

    /* DRAW_LAST_TEX=<hex raw offset>: move the ops binding that texture to the
     * END of the batch so nothing is drawn over them. The duck's draws are ops
     * 00..03 of every frame and the tub wall is drawn afterwards across the same
     * screen area, so anything that defeats the depth sort hides the duck
     * completely. Reordering separates "occluded" from "not rendered". */
    { static const char* lt = (const char*)1; static u32 want = 0;
      if (lt == (const char*)1) lt = getenv("DRAW_LAST_TEX");
      want = draw_filter_tex(lt);
      if (want && s_d3d.draw_count > 1) {
        static D3D12DrawRecord moved[RSX_DRAWS_LIMIT];
        u32 nm = 0, keep = 0;
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
            if (!s_d3d.draws[_d].is_clear && s_d3d.draws[_d].tex[0].raw == want) {
                if (nm < MAX_DRAWS) moved[nm++] = s_d3d.draws[_d];
                continue;
            }
            if (keep != _d) s_d3d.draws[keep] = s_d3d.draws[_d];
            keep++;
        }
        for (u32 _m = 0; _m < nm && keep < MAX_DRAWS; _m++)
            s_d3d.draws[keep++] = moved[_m];
        s_d3d.draw_count = keep;
      } }

    /* Render-to-texture pre-pass: make sure an offscreen RT resource exists for
     * every non-display surface targeted this frame (so draws binding it as a
     * texture can resolve to it below, whatever the op order). */
    for (int _i = 0; _i < s_d3d.off_rt_cap; _i++) s_d3d.off_rt[_i].used = 0;
    /* Pin every existing input and output before allocating any new target.
     * A later draw can still need a surface written in an earlier frame. */
    for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
        const D3D12DrawRecord* dr = &s_d3d.draws[_d];
        if (rsx_record_prefetch_on())
            rsx_record_prefetch(s_d3d.draws, sizeof(D3D12DrawRecord), s_d3d.draw_count, MAX_DRAWS, _d);
        if (!dr->is_vp) continue;
        int rt = off_rt_find(dr->rt_off);
        if (rt >= 0) s_d3d.off_rt[rt].used = 1;
        for (int m = 0; m < 3; m++) {
            rt = off_rt_find(dr->rt_mrt[m]);
            if (rt >= 0) s_d3d.off_rt[rt].used = 1;
        }
        if (!dr->is_clear) {
            /* RSX_RECORD_MASKS=1: the set units of the record only (issue 333). */
            u32 _tm = RSX_RECORD_ALL_UNITS;
            if (rsx_record_masks_on()) _tm = dr->tex_set_mask;
            for (; _tm; _tm &= _tm - 1u) {
                const int u = (int)rsx_ctz32(_tm);
                if (!dr->tex[u].set) continue;
                rt = off_rt_find(dr->tex[u].raw);
                if (rt >= 0) s_d3d.off_rt[rt].used = 1;
            }
        }
    }
    batch_color_targets_prepare(s_d3d.draw_count < MAX_DRAWS ? s_d3d.draw_count : MAX_DRAWS);

    /* Resolve each draw's textures before recording commands. Equal resolved
     * tables can share descriptors, but each draw retains its constants and
     * resource transitions. PSO lookup normally occurs once during replay. */
    double _pre0 = perf_on() ? perf_now() : 0.0;
    /* Pins cleared only after checked GPU retirement above. */
    memset(s_srv_table_hash, 0, (size_t)MAX_DRAWS * 2u * sizeof s_srv_table_hash[0]);
    s_srv_created = s_srv_tables_reused = s_pso_binds = s_srv_binds = 0;
    const int srv_persist_active = srv_reuse_on() && srv_persist_begin_batch(s_d3d.draw_count);
    if (!srv_persist_active) batch_ring_settle();   /* each batch rewrites the same windows */
    const int draw_memo_on = srv_reuse_on() && !texture_profile_on() && !s_subvp_n &&
                             !s_duck_off && !tex_budget_on() && !tex_binddbg_on();
    const int unit_memo_on = !texture_profile_on() && !s_duck_off && !tex_budget_on();
    const int cube_en = cube_tex_on();
    if (draw_memo_on) srv_draw_memo_begin_batch();
    if (unit_memo_on) srv_unit_memo_begin_batch();
    u32 srv_prev_d = ~0u, srv_prev_set_mask = 0;
    int shader_prefetch_pass=shader_pool_on();
    if(shader_prefetch_pass){
        shader_prefetch_generation++;rsx_prefetch_begin(&s_shader_seen);
    }
    u32 shader_unresolved = 0;
    for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
        D3D12DrawRecord* dr = &s_d3d.draws[_d];
        s_draw_pso[_d].resolved = 0;
        if (rsx_record_prefetch_on())
            rsx_record_prefetch(s_d3d.draws, sizeof(D3D12DrawRecord), s_d3d.draw_count, MAX_DRAWS, _d);
        if (!dr->is_vp || dr->is_clear) continue;
        /* Debug: RTT_VIEWRT=<hex raw offset> makes display draws sample that
         * offscreen RT at t0 (the composite blit then shows it fullscreen). */
        { static const char* vr = (const char*)1;     /* hoisted: this runs per DRAW */
          if (vr == (const char*)1) vr = getenv("RTT_VIEWRT");
          if (vr && dr->rt_off == 0) {
              dr->tex[0].raw = (u32)strtoul(vr, NULL, 16);
              dr->tex[0].off = 0;
              rsx_record_flag_write(&dr->tex[0].set, &dr->tex_set_mask, 0, 1);
          } }
        /* SCREENTEX=1: report draws that sample a DISPLAY-SIZED texture. On RSX
         * a title renders a reflection/refraction into a surface and then
         * samples it; our backend renders into a D3D backbuffer, so the guest
         * memory that sampler reads is never written and the texture comes back
         * empty. Finding which geometry does it is the first step to feeding it
         * the rendered image instead. */
        /* EMPTYTEX=1: which geometry binds a texture whose source is all zero.
         * An unresolved texture renders untextured, so this names the surfaces
         * affected instead of leaving it to guesswork. */
        { static int ed = -1;
          if (ed < 0) { const char* e = getenv("EMPTYTEX"); ed = e ? atoi(e) : 0; }
          extern uint8_t* vm_base;
          if (ed && vm_base) for (int _u = 0; _u < 16; _u++) {
              if (!dr->tex[_u].set || !dr->tex[_u].off) continue;
              u32 nz = 0, sz = dr->tex[_u].w * dr->tex[_u].h * 4u;
              for (u32 i2 = 0; i2 < sz && i2 < 0x20000u; i2 += 997)
                  if (vm_base[dr->tex[_u].off + i2]) { nz = 1; break; }
              if (!nz) {
                  static u32 seen[24]; static int ns = 0; int known = 0;
                  for (int k = 0; k < ns; k++) if (seen[k] == dr->fp_addr) known = 1;
                  if (!known && ns < 24) { seen[ns++] = dr->fp_addr;
                      /* Scan a window around the resolved address: if the pass
                       * that fills this surface ran but landed elsewhere, the
                       * data is nearby; if the whole window is zero it was never
                       * produced. */
                      /* Same offset through BOTH context DMAs: a texture the
                       * guest put in main memory but that we resolve as LOCAL
                       * reads as untouched VRAM, i.e. all zeros. */
                      { extern u32 cellGcmResolveLocated(int, u32);
                        u32 la = cellGcmResolveLocated(1, dr->tex[_u].raw);
                        u32 ma = cellGcmResolveLocated(0, dr->tex[_u].raw);
                        u32 ln = 0, mn = 0;
                        for (u32 i4 = 0; i4 < 0x20000u; i4 += 997) {
                            if (vm_base[la + i4]) ln++;
                            if (vm_base[ma + i4]) mn++;
                        }
                        fprintf(stderr, "[TEXLOC] raw=0x%08X LOCAL@0x%08X nz=%u  MAIN@0x%08X nz=%u%c",
                                dr->tex[_u].raw, la, ln, ma, mn, 10); }
                      { u32 base = dr->tex[_u].off & ~0xFFFFFu;
                        for (u32 w = 0; w < 0x400000u; w += 0x100000u) {
                            u32 nzc = 0;
                            for (u32 i3 = 0; i3 < 0x100000u; i3 += 1021)
                                if (vm_base[base + w + i3]) nzc++;
                            fprintf(stderr, "[EMPTYSCAN] 0x%08X..+1MB nonzero %u/1027%c",
                                    base + w, nzc, 10);
                        } }
                      fprintf(stderr, "[EMPTYTEX] fp=0x%X unit=%d raw=0x%08X res=0x%08X %ux%u"
                                      " fmt=0x%02X verts=%u vp=%u,%u %ux%u%c",
                              dr->fp_addr, _u, dr->tex[_u].raw, dr->tex[_u].off, dr->tex[_u].w,
                              dr->tex[_u].h, dr->tex[_u].fmt, dr->vertex_count,
                              dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 10); }
              }
          } }
        { static int sd = -1;
          if (sd < 0) { const char* e = getenv("SCREENTEX"); sd = e ? atoi(e) : 0; }
          if (sd) for (int _u = 0; _u < 16; _u++)
              if (dr->tex[_u].set && dr->tex[_u].w == s_d3d.width &&
                  dr->tex[_u].h == s_d3d.height) {
                  static u32 seen[16]; static int ns = 0; int known = 0;
                  for (int k = 0; k < ns; k++) if (seen[k] == dr->fp_addr) known = 1;
                  if (!known && ns < 16) { seen[ns++] = dr->fp_addr;
                      fprintf(stderr, "[SCREENTEX] unit=%d raw=0x%08X %ux%u fmt=0x%02X"
                                      " fp=0x%X verts=%u vp=%u,%u %ux%u%c",
                              _u, dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h,
                              dr->tex[_u].fmt, dr->fp_addr, dr->vertex_count,
                              dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 10); }
              } }
        /* Fill this draw's t0-t15 SRV window (DRAW_SRV_BASE + d*16): each
         * unit resolves to an offscreen RT (sampled directly), an uploaded
         * guest texture, or a null SRV. */
        double _sv0 = (perf_on() || phase_on()) ? perf_now() : 0.0;
        int _srv_memo_hit = 0;
        u32 _set_mask = 0, _memo_slot = 0;
        u64 _memo_hash = 0;
        /* Feedback draws sample a snapshot, so their window is never shared. */
        int _fb = 0;
        unsigned _fb_units = 0;
        dr->fb_mask = 0;
        dr->fb_units = 0;
        if (rt_feedback_copy_on() && (dr->rt_off || dr->rt_mrt[0] || dr->rt_mrt[1] || dr->rt_mrt[2])) {
            /* Titles leave a unit pointing at the target while the program
             * samples nothing there; only sampled units are feedback. */
            dr->fb_units = _fb_units = guest_sampler_record_mask(dr);
            /* RSX_RECORD_MASKS=1: the sampled and set units of the record only. */
            u32 _fm = RSX_RECORD_ALL_UNITS;
            if (rsx_record_masks_on()) _fm = _fb_units & dr->tex_set_mask;
            for (; _fm && !_fb; _fm &= _fm - 1u) {
                const int _u = (int)rsx_ctz32(_fm);
                const u32 _raw = dr->tex[_u].raw;
                _fb = (_fb_units & (1u << _u)) && dr->tex[_u].set && _raw &&
                      (_raw == dr->rt_off || _raw == dr->rt_mrt[0] ||
                       _raw == dr->rt_mrt[1] || _raw == dr->rt_mrt[2]);
            }
        }
        if (draw_memo_on && !_fb) {
            if (rsx_record_masks_on()) _set_mask = dr->tex_set_mask;
            else for (int _u = 0; _u < 16; _u++)
                if (dr->tex[_u].set) _set_mask |= 1u << _u;
            if (srv_prev_d != ~0u && _set_mask == srv_prev_set_mask) {
                const D3D12DrawRecord* _pdr = &s_d3d.draws[srv_prev_d];
                if (dr->depth_alias_mask == _pdr->depth_alias_mask &&
                    dr->depth_sample_mask == _pdr->depth_sample_mask &&
                    srv_draw_tex_equal(dr, _pdr, _set_mask)) {
                    record_rt_copy(dr, _pdr);
                    s_draw_srv_base[_d] = s_draw_srv_base[srv_prev_d];
                    s_srv_tables_reused++;
                    _srv_memo_hit = 1;
                }
            }
            if (!_srv_memo_hit) {
                _memo_hash = srv_draw_tex_hash(dr, _set_mask);
                const u32 _ep = s_srv_draw_memo.cur_epoch;
                _memo_slot = (u32)_memo_hash & SRV_DRAW_MEMO_MASK;
                while (s_srv_draw_memo.epoch[_memo_slot] == _ep) {
                    if (s_srv_draw_memo.hash[_memo_slot] == _memo_hash &&
                        s_srv_draw_memo.set_mask[_memo_slot] == _set_mask) {
                        const u32 _other = s_srv_draw_memo.draw[_memo_slot];
                        const D3D12DrawRecord* _odr = &s_d3d.draws[_other];
                        if (dr->depth_alias_mask == _odr->depth_alias_mask &&
                            dr->depth_sample_mask == _odr->depth_sample_mask &&
                            srv_draw_tex_equal(dr, _odr, _set_mask)) {
                            record_rt_copy(dr, _odr);
                            s_draw_srv_base[_d] = s_draw_srv_base[_other];
                            s_srv_tables_reused++;
                            srv_prev_d = _other;
                            srv_prev_set_mask = _set_mask;
                            _srv_memo_hit = 1;
                            break;
                        }
                    }
                    _memo_slot = (_memo_slot + 1u) & SRV_DRAW_MEMO_MASK;
                }
            }
        }
        if (!_srv_memo_hit) {
            s_draw_srv_base[_d] = DRAW_SRV_BASE + _d * 16;
            s_srv_collect = srv_reuse_on();
            for (int _u = 0; _u < 16; _u++) {
                u32 wslot = DRAW_SRV_BASE + _d * 16 + (u32)_u;
                rsx_record_rt_write(&dr->tex_rt[_u], &dr->tex_rt_mask, (unsigned)_u, -1);
                /* A D24 read of a live depth attachment samples it natively. */
                if (native_depth_bind(dr, (unsigned)_u, wslot)) continue;
                if (!dr->tex[_u].set) {
                    srv_write_ex(wslot, NULL, DXGI_FORMAT_R8G8B8A8_UNORM,
                                 D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, 0);
                    continue;
                }
                /* A 3D volume unit only takes its own Texture3D upload (or a typed
                 * null view); the 2D substitutes below would mismatch the shader. */
                const int _vol_unit = tex_unit_volume(dr, _u);
                /* Display-sized sampler source -> the rendered frame. */
                if (!_vol_unit && s_screen_copy &&
                    dr->tex[_u].w == s_d3d.width && dr->tex[_u].h == s_d3d.height) {
                    static int en = -1;
                    if (en < 0) { const char* e = getenv("SCREEN_AS_TEX"); en = e ? atoi(e) : 1; }
                    if (en) {
                        { static int _n = 0; if (_n++ < 3)
                            fprintf(stderr, "[SCREENTEX] bound frame copy at unit %d for"
                                            " fp=0x%X (%ux%u)%c", _u, dr->fp_addr,
                                    dr->tex[_u].w, dr->tex[_u].h, 10); }
                        srv_write(wslot, s_screen_copy, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                        continue;
                    }
                }
                /* A sampler whose guest buffer was never written, at the size of a
                 * reduced-viewport pass we captured: that pass IS its producer. */
                if (!_vol_unit && dr->tex[_u].off && s_subvp_n) {
                    int hit = -1;
                    for (int i = 0; i < s_subvp_n; i++)
                        if (s_subvp[i].res && s_subvp[i].w == dr->tex[_u].w &&
                            s_subvp[i].h == dr->tex[_u].h) { hit = i; break; }
                    if (hit >= 0) {
                        extern uint8_t* vm_base;
                        u32 nz = 0, sz = dr->tex[_u].w * dr->tex[_u].h * 4u;
                        for (u32 i5 = 0; i5 < sz && i5 < 0x20000u; i5 += 997)
                            if (vm_base[dr->tex[_u].off + i5]) { nz = 1; break; }
                        if (!nz) {
                            { static int _n = 0; if (rsx_env_once("SUBVP_DBG") && _n++ < 8)
                                fprintf(stderr, "[SUBVP] unit %d fp=0x%X <- captured %ux%u%c",
                                        _u, dr->fp_addr, dr->tex[_u].w, dr->tex[_u].h, 10); }
                            srv_write(wslot, s_subvp[hit].res, DXGI_FORMAT_R8G8B8A8_UNORM,
                                      D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                            continue;
                        }
                    }
                }
                int rt = _vol_unit ? -1 : off_rt_find(dr->tex[_u].raw);
                if (rt >= 0 && rt_cube_on() && dr->tex[_u].cube && cube_en) {
                    const int _c = rt_cube_get(dr->tex[_u].raw, rt);
                    if (_c >= 0) {
                        rsx_record_rt_write(&dr->tex_rt[_u], &dr->tex_rt_mask, (unsigned)_u, rt);
                        srv_write_ex(wslot, s_rt_cube[_c].res, (DXGI_FORMAT)s_rt_cube[_c].dxgi,
                                     D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, 1);
                        continue;
                    }
                }
                if (rt >= 0) {
                    rsx_record_rt_write(&dr->tex_rt[_u], &dr->tex_rt_mask, (unsigned)_u, rt);
                    ID3D12Resource* _src = s_d3d.off_rt[rt].res;
                    if (_fb && (_fb_units & (1u << _u)) && off_rt_is_draw_target(s_batch_color_slots[_d], rt)) {
                        ID3D12Resource* _snap = off_rt_snapshot_res(rt);
                        if (_snap) { _src = _snap; dr->fb_mask |= 1u << _u; }
                    }
                    srv_write(wslot, _src, (DXGI_FORMAT)s_d3d.off_rt[rt].dxgi,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
                u32 _bf = dr->tex[_u].fmt & 0x9F;
                /* Upload whatever rsx_texture_layout actually decodes. The
                 * old hand list missed classes this title binds (0xB0 depth
                 * masks, 0xBF XY16F pairs, half-float RTT chains), leaving
                 * them a NULL SRV unless an offscreen RT matched by offset. */
                if (dr->tex[_u].off && tex_layout_supported(_bf)) {
                    const int _cube = dr->tex[_u].cube && cube_en;
                    const u32 _depth = _vol_unit ? dr->tex[_u].depth : 1u;
                    int ts = -1;
                    u32 _um_idx = 0;
                    if (unit_memo_on) {
                        ts = srv_unit_memo_find(dr->tex[_u].off, dr->tex[_u].w,
                                                dr->tex[_u].h, dr->tex[_u].fmt,
                                                _cube, dr->tex[_u].mips, _depth, &_um_idx);
                    }
                    if (ts < 0) {
                        double _tt = perf_on() ? perf_now() : 0.0;
                        ts = vp_upload_tex_slot(dr->tex[_u].off, dr->tex[_u].w,
                                                dr->tex[_u].h, dr->tex[_u].fmt,
                                                _cube, dr->tex[_u].mips, _depth);
                        if (perf_on()) { s_perf_tex += perf_now() - _tt; s_perf_ntex++;
                            s_perf_texbytes += (u64)dr->tex[_u].w * dr->tex[_u].h * 4u; }
                        if (unit_memo_on && ts >= 0) {
                            srv_unit_memo_put(_um_idx, dr->tex[_u].off, dr->tex[_u].w,
                                              dr->tex[_u].h, dr->tex[_u].fmt,
                                              _cube, dr->tex[_u].mips, _depth, ts);
                        }
                    }
                    /* Both forms of the offset are in hand here; the filters
                     * compare the BOUND one. */
                    if (s_duck_off && dr->tex[_u].off == s_duck_off)
                        s_duck_raw = dr->tex[_u].raw;
                    if (ts >= 0) {
                        /* The slot's upload already resolved the DXGI format
                         * from the same layout table that decoded the bytes.
                         * The old inline chain re-derived it here and missed
                         * every class the chain did not enumerate, so those
                         * SRVs sampled the bytes at the wrong texel size. */
                        srv_write_ex(wslot, s_d3d.vp_tex[ts].res,
                                     (DXGI_FORMAT)s_d3d.vp_tex[ts].dxgi,
                                     (_bf == 0x81) ? rsx_remap_b8_to_d3d(dr->tex[_u].ctrl1)
                                                   : rsx_remap_to_d3d(dr->tex[_u].ctrl1, _bf),
                                     _vol_unit ? 2 : _cube);
                        continue;
                    }
                    fprintf(stderr,"[RSXTEXTURE] supported texture upload failed unit=%u off=%08X %ux%u fmt=%02X\n",_u,dr->tex[_u].off,dr->tex[_u].w,dr->tex[_u].h,dr->tex[_u].fmt);
                    abort();
                }
                /* TEX_BINDDBG=<N>: a unit that ends up with a NULL SRV. The draw is
                 * still recorded, lit and transformed -- it just samples nothing,
                 * which renders as a solid black object. */
                { static int cap = -1, n = 0;
                  if (cap < 0) { const char* e = getenv("TEX_BINDDBG"); cap = e ? atoi(e) : 0; }
                  if (cap && n < cap) { n++;
                    fprintf(stderr, "[TEXBIND] null SRV unit=%d raw=0x%X off=0x%X %ux%u fmt=0x%02X%c",
                            _u, dr->tex[_u].raw, dr->tex[_u].off, dr->tex[_u].w,
                            dr->tex[_u].h, dr->tex[_u].fmt, 10); } }
                /* A null view must still match the unit's declared type. */
                srv_write_ex(wslot, NULL, DXGI_FORMAT_R8G8B8A8_UNORM,
                             D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, _vol_unit ? 2 : 0);
            }
            if (s_srv_collect) {
                if (srv_persist_active) srv_persist_finish_table(_d);
                else srv_finish_table(_d);
            }
            if (_fb) {
                srv_prev_d = ~0u;   /* the next draw must not reuse this window */
            } else if (draw_memo_on) {
                if (s_srv_draw_memo.used < SRV_DRAW_MEMO_SIZE / 2u) {
                    s_srv_draw_memo.epoch[_memo_slot] = s_srv_draw_memo.cur_epoch;
                    s_srv_draw_memo.draw[_memo_slot] = _d;
                    s_srv_draw_memo.set_mask[_memo_slot] = _set_mask;
                    s_srv_draw_memo.hash[_memo_slot] = _memo_hash;
                    s_srv_draw_memo.used++;
                }
                srv_prev_d = _d;
                srv_prev_set_mask = _set_mask;
            }
        }
        double _ps0 = 0.0;
        if (perf_on() || phase_on()) {
            _ps0 = perf_now();
            if (perf_on()) s_perf_srv += _ps0 - _sv0;
            if (phase_on()) s_phase.srv += _ps0 - _sv0;
        }
        s_pso_resolved = 0;
        s_pso_last_pso = NULL;
        s_pso_sampler_mask = 0;
        shader_prepare_draw(dr,shader_prefetch_pass);
        if (!dr->fp_addr || s_pso_resolved) {
            s_draw_pso[_d].pso = dr->fp_addr ? s_pso_last_pso : NULL;
            s_draw_pso[_d].sampler_mask = dr->fp_addr ? s_pso_sampler_mask : 0u;
            s_draw_pso[_d].evict_gen = s_vp_fp_evictions;
            s_draw_pso[_d].resolved = 1;
        } else {
            shader_unresolved++;
        }
        if (perf_on() || phase_on()) {
            const double _ps1 = perf_now();
            if (perf_on()) s_perf_pso += _ps1 - _ps0;
            if (phase_on()) s_phase.pso += _ps1 - _ps0;
            if (pass_profile_on()) pass_prep_add(dr, _ps1 - _sv0);
            rsx_chain_prep(&s_chain, _d, _ps1 - _sv0);
        }
    }

    if(shader_prefetch_pass){
        shader_prefetch_active=0;
        if (shader_unresolved) {
            double shader_owner_begin = (perf_on() || phase_on()) ? perf_now() : 0.0;
            for(u32 d=0;d<s_d3d.draw_count && d<MAX_DRAWS;d++){
                D3D12DrawRecord* dr=&s_d3d.draws[d];
                if(dr->is_vp && !dr->is_clear && !s_draw_pso[d].resolved){
                    s_pso_resolved = 0;
                    s_pso_last_pso = NULL;
                    s_pso_sampler_mask = 0;
                    shader_compile_draw(dr);
                    if (!dr->fp_addr || s_pso_resolved) {
                        s_draw_pso[d].pso = dr->fp_addr ? s_pso_last_pso : NULL;
                        s_draw_pso[d].sampler_mask = dr->fp_addr ? s_pso_sampler_mask : 0u;
                        s_draw_pso[d].evict_gen = s_vp_fp_evictions;
                        s_draw_pso[d].resolved = 1;
                    }
                }
            }
            if(perf_on())s_perf_pso+=perf_now()-shader_owner_begin;
            if(phase_on())s_phase.pso+=perf_now()-shader_owner_begin;
        }
        if(shader_cache_stats())fprintf(stderr,"[FXCPOOL] queued=%u claimed=%u disk_hits=%u disk_stores=%u\n",
            shader_queued,shader_claimed,shader_disk_hits,shader_disk_stores);
    }

    /* Transition render target to RENDER_TARGET state */
    D3D12_RESOURCE_BARRIER barrier = {0};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = s_d3d.render_targets[fi];
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);

    /* Get RTV handle for current frame */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv_handle);
    rtv_handle.ptr += fi * s_d3d.rtv_descriptor_size;

    /* Get DSV handle (single depth buffer shared across frames) */
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle;
    s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &dsv_handle);

    if (perf_on()) s_perf_pre += perf_now() - _pre0;
    double ph_replay = phase_on() ? perf_now() : 0.0;
    if (s_chain.live && s_chain.frames) s_chain.replay_end = ph_replay;
    if (pass_profile_on()) s_pass_replay_t0 = ph_replay;
    if (phase_on()) s_phase.prep = ph_replay - ph0 - s_phase.drain;
    /* Set render target + depth */
    s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_handle);

    /* Continue the existing image across capacity drains. */
    if (rsx_record_batch_begin(&s_record_batch)) {
    /* Clear color and depth */
    s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
        s_d3d.cmd_list, rtv_handle, s_d3d.clear_color, 0, NULL);
    s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(
        s_d3d.cmd_list, dsv_handle,
        D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
        s_d3d.clear_depth, s_d3d.clear_stencil, 0, NULL);
    }

    /* Set viewport and scissor */
    D3D12_VIEWPORT viewport = {0, 0, (float)s_d3d.width, (float)s_d3d.height, 0.0f, 1.0f};
    D3D12_RECT scissor = {0, 0, (LONG)s_d3d.width, (LONG)s_d3d.height};
    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &viewport);
    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &scissor);

    /* Bind pipeline state and push MVP if anything to draw */
    if (s_d3d.pipeline_ready && s_d3d.draw_count > 0) {
        s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.root_signature);
        s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &s_d3d.vb_view);

        /* Make the atlas SRV heap current and bind its table (t0) for textured
         * draws. Safe to set even if no draw is textured. */
        if (s_d3d.tex_ready && !s_d3d.tex_pending && s_d3d.srv_heap) {
            ID3D12DescriptorHeap* heaps[] = { s_d3d.srv_heap };
            s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, 1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gh;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
        }

        /* Push the MVP matrix from RSX vertex constants slots 0..3.
         * If the game hasn't written any constants (e.g. placeholder data
         * already in clip space), fall back to identity. */
        float mvp[16];
        const rsx_state* st = s_d3d.current_rsx_state;
        int have_mvp = 0;
        if (st) {
            for (u32 r = 0; r < 4; r++) {
                for (u32 c = 0; c < 4; c++) {
                    float v = st->vertex_constants[r][c];
                    mvp[r * 4 + c] = v;
                    if (v != 0.0f) have_mvp = 1;
                }
            }
        }
        if (!have_mvp) {
            memset(mvp, 0, sizeof(mvp));
            mvp[0] = mvp[5] = mvp[10] = mvp[15] = 1.0f; /* identity */
        }
        s_d3d.cmd_list->lpVtbl->SetGraphicsRoot32BitConstants(
            s_d3d.cmd_list, 0 /*root param 0*/, 16, mvp, 0);

        /* D3D12_IQ=1: dump exactly what the GPU is about to see -- the MVP root
         * constants and the first uploaded host vertices. The legacy path draws
         * with no validation errors yet produces zero pixels, so the geometry
         * must be degenerate/off-screen post-VS. */
        { static int _vd = -1;
          if (_vd < 0) { const char* e = getenv("D3D12_IQ"); _vd = e ? 1 : 0; }
          static int _n = 0;
          if (_vd && _n < 3) {
            _n++;
            fprintf(stderr, "[D3D12-DBG] have_mvp=%d draw_count=%u vb_offset=%u\n",
                    have_mvp, s_d3d.draw_count, s_d3d.vb_offset);
            fprintf(stderr, "[D3D12-DBG] mvp rows: [%.2f %.2f %.2f %.2f][%.2f %.2f %.2f %.2f]"
                            "[%.2f %.2f %.2f %.2f][%.2f %.2f %.2f %.2f]\n",
                    mvp[0],mvp[1],mvp[2],mvp[3], mvp[4],mvp[5],mvp[6],mvp[7],
                    mvp[8],mvp[9],mvp[10],mvp[11], mvp[12],mvp[13],mvp[14],mvp[15]);
            if (s_d3d.vb_mapped) {
                /* host vertex = 9 floats (pos3 + col4 + uv2), VERTEX_STRIDE=36 */
                const float* bv = (const float*)s_d3d.vb_mapped;
                for (int k = 0; k < 3; k++) {
                    const float* v = bv + k * 9;
                    fprintf(stderr, "[D3D12-DBG]  hostvert[%d] pos=(%.3f,%.3f,%.3f) col=(%.2f,%.2f,%.2f,%.2f)\n",
                            k, v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
                }
            }
            for (u32 d = 0; d < s_d3d.draw_count && d < 3; d++) {
                const D3D12DrawRecord* dr = &s_d3d.draws[d];
                fprintf(stderr, "[D3D12-DBG]  draw[%u] is_vp=%d is_clear=%d topo=%u cnt=%u vbofs=%u startv=%u rt=%u\n",
                        d, dr->is_vp, dr->is_clear, dr->topology, dr->vertex_count,
                        dr->vb_byte_offset, dr->vb_byte_offset / VERTEX_STRIDE, dr->rt_off);
            }
            fflush(stderr);
          } }

        /* Replay each recorded draw with its own primitive topology and
         * the matching PSO class (triangle / line / point). The PSO class
         * must match the topology or D3D12 rejects the draw. */
        u32 last_topo = 0xFFFFFFFFu;
        ID3D12PipelineState* last_pso = NULL;
        u32 draws = s_d3d.draw_count;
        if (draws > MAX_DRAWS) draws = MAX_DRAWS;
        for (u32 d = 0; d < draws; d++) {
            const D3D12DrawRecord* dr = &s_d3d.draws[d];
            if (dr->is_vp) continue; /* drawn by the VP pass below */

            /* Select PSO: textured triangles (dbgfont) use the atlas PSO;
             * otherwise pick by topology class. */
            ID3D12PipelineState* target_pso = s_d3d.pipeline_state; /* default triangle */
            if (dr->textured && s_d3d.tex_ready && s_d3d.pipeline_state_tex) {
                target_pso = s_d3d.pipeline_state_tex;
            } else if (dr->topology == RSX_TOPOLOGY_POINTS) {
                target_pso = s_d3d.pipeline_state_points
                             ? s_d3d.pipeline_state_points : s_d3d.pipeline_state;
            } else if (dr->topology == RSX_TOPOLOGY_LINES ||
                       dr->topology == RSX_TOPOLOGY_LINE_STRIP) {
                target_pso = s_d3d.pipeline_state_lines
                             ? s_d3d.pipeline_state_lines : s_d3d.pipeline_state;
            }
            if (target_pso != last_pso) {
                s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, target_pso);
                last_pso = target_pso;
            }
            if (dr->topology != last_topo) {
                s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, topo_to_d3d(dr->topology));
                last_topo = dr->topology;
            }
            u32 start_vert = dr->vb_byte_offset / VERTEX_STRIDE;
            gpu_pso_draw(target_pso, dr->vertex_count, start_vert);
            if (dr->rt_off == 0) rsx_record_batch_display_write(&s_record_batch);
        }
    }

    /* VP pass: real decompiled vertex program + atlas alpha-test PS. Feeds raw
     * float4 attrib0 from vp_vb and the vp_c[] constant bank. */
    if (s_d3d.vp_ready && s_d3d.draw_count > 0) {
        int any = 0;
        for (u32 d = 0; d < s_d3d.draw_count && d < MAX_DRAWS; d++)
            if (s_d3d.draws[d].is_vp) { any = 1; break; }
        /* Textured geometry (dbgfont atlas) uses the sampling PS; untextured 3D
         * (vkcube) uses the colour-only PS. Fall back to whichever exists. */
        ID3D12PipelineState* vpso =
            (s_d3d.tex_ready && s_d3d.pipeline_state_vp) ? s_d3d.pipeline_state_vp
                                                         : s_d3d.pipeline_state_vp_color;
        if (!vpso) vpso = s_d3d.pipeline_state_vp;
        { static int cap = -1, n = 0;
          if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
          if (cap && n < cap) { n++;
            u32 nvp = 0, nclr = 0;
            for (u32 d2 = 0; d2 < s_d3d.draw_count && d2 < MAX_DRAWS; d2++) {
                if (s_d3d.draws[d2].is_vp)    nvp++;
                if (s_d3d.draws[d2].is_clear) nclr++;
            }
            fprintf(stderr, "[VPPASS] records=%u is_vp=%u clears=%u any=%d vpso=%p rootsig=%p\n",
                    s_d3d.draw_count, nvp, nclr, any,
                    (void*)vpso, (void*)s_d3d.vp_root_sig); } }
        if (any && vpso) {
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.vp_root_sig);
            s_sampler_bound = NULL;   /* heaps are re-set below; force the first table bind */
            s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, vpso);
            s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 0,
                s_d3d.vp_cb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_cb));
            ID3D12DescriptorHeap* heaps[] = { s_d3d.srv_heap };
            s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, 1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gh;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
            D3D12_VERTEX_BUFFER_VIEW vbv;
            vbv.BufferLocation = s_d3d.vp_vb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_vb)
                               + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * 256;
            vbv.SizeInBytes    = s_d3d.vp_capacity * 256;
            vbv.StrideInBytes  = 256;   /* 16 float4 attrib slots */
            s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &vbv);
            u32 bound_vb_stride = vbv.StrideInBytes;   /* records carry their own */
            u32 bound_vp_topo = RSX_TOPOLOGY_TRIANGLES;   /* RSX_STRIP_NATIVE: strip records */
            const D3D12_GPU_VIRTUAL_ADDRESS vp_ring_loc = vbv.BufferLocation;
            const UINT vp_ring_size = vbv.SizeInBytes;
            const D3D12_GPU_VIRTUAL_ADDRESS vp_cb_gpu =
                s_d3d.vp_cb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_cb)
                + (u64)s_d3d.vp_parity * MAX_DRAWS * VP_CB_STRIDE;
            const D3D12_GPU_VIRTUAL_ADDRESS vp_fpcb_gpu = s_d3d.vp_fpcb
                ? (s_d3d.vp_fpcb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_fpcb)
                   + (u64)s_d3d.vp_parity * MAX_DRAWS * VP_FPCB_STRIDE)
                : 0;
            D3D12_GPU_DESCRIPTOR_HANDLE gh_base;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh_base);
            int cur_rt = -1;                       /* target A: -1 = backbuffer */
            float vp_last_w = 0, vp_last_h = 0;    /* for DRAWARGS */
            float dvp_x = 0, dvp_y = 0, dvp_w = 0, dvp_h = 0;  /* per-draw, for DRAWARGS */
            int cur_m[3] = {-1, -1, -1};           /* MRT B/C/D: -1 = unbound   */
            double _rec0 = perf_on() ? perf_now() : 0.0;
            int seen_small_vp = 0, captured = 0;
            ID3D12PipelineState* bound_pso = vpso;
            /* The pointer is the identity of the bound pipeline: no reference is
             * taken per change. An eviction can free a pipeline and give its
             * address to another one, so an eviction ends the comparison. */
            u64 bound_pso_gen = s_vp_fp_evictions;
            u64 bound_srv = gh.ptr;
            u32 bound_depth_slot = UINT32_MAX;   /* force the first bind */
            /* RSX_VP_IDXBUF: the index buffer view of the command list. All
             * zero: none is bound in this pass. */
            D3D12_INDEX_BUFFER_VIEW bound_ibv = {0, 0, 0};
            if (rsx_record_masks_check_on()) record_masks_check_pass();
            phase_draw_batch_begin();
            for (u32 d = 0; d < s_d3d.draw_count && d < MAX_DRAWS; d++) {
                const D3D12DrawRecord* dr = &s_d3d.draws[d];
                if (rsx_record_prefetch_on())
                    rsx_record_prefetch(s_d3d.draws, sizeof(D3D12DrawRecord), s_d3d.draw_count, MAX_DRAWS, d);
                if (!dr->is_vp) continue;
                native_depth_keep_settle(dr);   /* RSX_DEPTH_READ_KEEP: depth reads this record does not share */
                /* Draw CSV: state changes and transitions of this record. */
                u32 row_flags = 0, row_barriers = s_rt_barriers;
                /* No depth use: bind no DSV, and leave every guest depth
                 * surface (and its initialization state) untouched. */
                const D3D12_CPU_DESCRIPTOR_HANDLE* dsv = NULL;
                if (dr->depth_slot) {
                    dsv_handle = rsx_d3d12_depth_handle(
                        s_d3d.dsv_heap, s_d3d.dsv_step, dr->depth_slot);
                    dsv = &dsv_handle;
                    rsx_d3d12_depth_surface* depth_surface =
                        &s_d3d.depth_cache.surfaces[dr->depth_slot - 1];
                    if (!depth_surface->initialized) {
                        s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list,
                            dsv_handle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                            1.0f, 0, 0, NULL);
                        depth_surface->initialized = 1;
                        s_draw_cmds |= PHASE_DRAW_CMD_DEPTHCLEAR;
                    }
                }
                /* The reduced-viewport passes (this title's reflection, drawn
                 * into a region of the same target) finish here -- snapshot
                 * before the full-screen scene overwrites them. */
                if (!dr->is_clear) {
                    if (dr->vp_w && dr->vp_w < s_d3d.width) {
                        seen_small_vp = 1;
                        subvp_note(dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h);
                    }
                    else if (seen_small_vp && !captured &&
                             dr->vp_w == s_d3d.width && dr->rt_off == 0) {
                        captured = 1;
                        screen_copy_capture(fi);
                        subvp_capture(fi);
                        s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(
                            s_d3d.cmd_list, 1, &rtv_handle, FALSE, dsv);
                        s_draw_cmds |= PHASE_DRAW_CMD_CAPTURE;
                    }
                }
                /* Color and depth attachments have independent identities. */
                int want = s_batch_color_slots[d][0];
                if (dr->rt_off && want < 0) {
                    fprintf(stderr, "[D3D12] Missing RT 0x%08X for op%u; draw not submitted\n",
                            dr->rt_off, d);
                    continue;
                }
                /* Use the slot that receives the geometry as the composite source. */
                if (want >= 0) { s_last_drawn_slot = want; s_last_drawn_off = dr->rt_off;
                    /* Per-frame composite gate: env mode only composites when
                     * this frame's draws actually targeted the composite RT.
                     * A boot-absolute frame gate misses video-mode changes
                     * (frame_count resets -- observed session 2 with RTs full
                     * and the screen black) and blanks direct-display phases. */
                    if (!s_comp_env_init) { s_comp_env_init = 1;
                        const char* ce = rsx_env_once("GCM_COMPOSITE_RT");
                        if (ce) s_composite_env_off = (u32)strtoul(ce, NULL, 0); }
                    if (s_composite_env_off && s_composite_env_off != 2u
                        && dr->rt_off == s_composite_env_off)
                        s_frame_drew_composite = 1;
                }
                const int* wantm = &s_batch_color_slots[d][1];
                if (want != cur_rt || wantm[0] != cur_m[0] ||
                    wantm[1] != cur_m[1] || wantm[2] != cur_m[2] ||
                    bound_depth_slot != dr->depth_slot) {
                    D3D12_CPU_DESCRIPTOR_HANDLE rh[4];
                    UINT nrt = 1;
                    rh[0] = rtv_handle;
                    D3D12_VIEWPORT vp = {0, 0, (float)s_d3d.width, (float)s_d3d.height, 0.0f, 1.0f};
                    if (want >= 0) {
                        off_rt_transition(want, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        rh[0] = off_rt_rtv(want);
                        vp.Width  = (float)s_d3d.off_rt[want].w;
                        vp.Height = (float)s_d3d.off_rt[want].h;
                    }
                    for (int _m = 0; _m < 3 && wantm[_m] >= 0; _m++) {
                        off_rt_transition(wantm[_m], D3D12_RESOURCE_STATE_RENDER_TARGET);
                        rh[nrt++] = off_rt_rtv(wantm[_m]);
                    }
                    D3D12_RECT sc = {0, 0, (LONG)vp.Width, (LONG)vp.Height};
                    vp_last_w = vp.Width; vp_last_h = vp.Height;
                    s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, nrt, rh, FALSE, dsv);
                    bound_depth_slot = dr->depth_slot;
                    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &vp);
                    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &sc);
                    row_flags |= PHASE_DRAW_TARGETS;
                    phase_draw_viewport(vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height,
                                        sc.left, sc.top, sc.right, sc.bottom);
                    /* RT_CLEARDBG=2: magenta-clear the surface the DRAWS bind,
                     * at the moment they bind it. The guest's own clears may go
                     * to a different surface entirely (they do here: clears to
                     * 0xAB0000, draws to 0x1BE0000), so clearing on the clear
                     * path tests the wrong target. Anything not magenta
                     * afterwards was rasterised. */
                    { static int cd2 = -1;
                      if (cd2 < 0) { const char* e = getenv("RT_CLEARDBG"); cd2 = e ? atoi(e) : 0; }
                      if (cd2 >= 2 && want >= 0) {
                          const float mag[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
                              s_d3d.cmd_list, off_rt_rtv(want), mag, 0, NULL);
                      } }
                    /* VP_TESTTRI=1: our own triangle, through the game's exact
                     * pipeline -- same vpso, same root signature, same vertex
                     * buffer, same RTV just bound. Written at vertex 1000 so it
                     * cannot collide with the guest's data. Pair with
                     * VP_BYPASS=1 so the shader is a trivial passthrough.
                     *
                     * If this renders, the GPU does read vp_vb and the fault is
                     * in the guest draws' own state. If it does not, nothing
                     * this backend draws reaches a render target at all. */
                    { static int tt = -1;
                      if (tt < 0) { const char* e = getenv("VP_TESTTRI"); tt = e ? atoi(e) : 0; }
                      if (tt && want >= 0 && s_d3d.vp_vb_mapped) {
                          float* vtx = (float*)((char*)s_d3d.vp_vb_mapped
                              + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * 256u
                              + (u64)1000 * 256u);
                          static const float tri[3][4] = {
                              {-2.0f, -2.0f, 0.0f, 1.0f},
                              { 2.0f, -2.0f, 0.0f, 1.0f},
                              { 0.0f,  2.0f, 0.0f, 1.0f} };
                          for (int _v = 0; _v < 3; _v++) {
                              float* dstv = vtx + (size_t)_v * (256u / 4u);
                              dstv[0] = tri[_v][0]; dstv[1] = tri[_v][1];
                              dstv[2] = tri[_v][2]; dstv[3] = tri[_v][3];
                          }
                          gpu_pso_draw(bound_pso, 3, 1000);
                          { static int _n = 0;
                            if (_n++ < 3) fprintf(stderr, "[TESTTRI] issued on rt=%d off=0x%08X%c",
                                                  want, s_d3d.off_rt[want].off, 10); }
                      } }
                    cur_rt = want;
                    for (int _m = 0; _m < 3; _m++) cur_m[_m] = wantm[_m];
                }
                if (dr->is_clear) {
                    s_draw_cmds |= PHASE_DRAW_CMD_CLEAR;
                    cpu_surface_written(cur_rt,cur_m);
                    D3D12_CPU_DESCRIPTOR_HANDLE rh =
                        (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                    /* RT_CLEARDBG=1: clear offscreen targets to magenta rather
                     * than the guest colour. "0.000% nonzero" cannot tell an
                     * untouched surface from one written black, and that
                     * ambiguity invalidates every read of an offscreen target.
                     * If the surface comes back magenta the clears land and the
                     * draws are writing black; if it stays black, nothing
                     * reaches it at all. */
                    { static int cd = -1;
                      if (cd < 0) { const char* e = getenv("RT_CLEARDBG"); cd = e ? atoi(e) : 0; }
                      if (cd && cur_rt >= 0) {
                          const float mag[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rh, mag, 0, NULL);
                      } else
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rh, dr->cc, 0, NULL); }
                    for (int _m = 0; _m < 3; _m++)
                        if (cur_m[_m] >= 0) {
                            D3D12_CPU_DESCRIPTOR_HANDLE rhm = off_rt_rtv(cur_m[_m]);
                            s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rhm, dr->cc, 0, NULL);
                        }
                    /* Apply the guest clear only to its selected depth surface. */
                    if (dr->clear_flags & 3u) {
                        D3D12_CLEAR_FLAGS cf = (D3D12_CLEAR_FLAGS)0;
                        if (dr->clear_flags & 1u) cf |= D3D12_CLEAR_FLAG_DEPTH;
                        if (dr->clear_flags & 2u) cf |= D3D12_CLEAR_FLAG_STENCIL;
                        s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(
                            s_d3d.cmd_list, dsv_handle, cf,
                            (dr->clear_flags & 1u) ? dr->clear_z : 1.0f,
                            dr->clear_s, 0, NULL);
                    }
                    continue;
                }
                /* Per-draw pipeline: prefer the guest's own compiled FP; fall
                 * back to the hardcoded atlas/colour PS pair. */
                ID3D12PipelineState* dpso = NULL;
                u32 dsampler_mask = 0;
                if (s_draw_pso[d].resolved && s_draw_pso[d].evict_gen == s_vp_fp_evictions) {
                    dpso = s_draw_pso[d].pso;
                    dsampler_mask = s_draw_pso[d].sampler_mask;
                } else if (dr->fp_addr) {
                    double ph_pso = phase_on() ? perf_now() : 0.0;
                    u32 udim[16][2]; u16 pso_n = 0;
                    dpso = vp_get_fp_pso(dr->vs_idx, dr->fp_addr, dr->blend_key,
                                         dr_num_rts(dr), dr_rt_dxgi(dr),
                                         dr->fp_ctrl, dr_alpha_key(dr),
                                         dr_unnorm(dr, udim), udim, dr->cmask,
                                         dr->cull, dr->bias_key, dr_cube_mask(dr), dr->ds_key,
                                         dr->fp_snap, &pso_n, dr);
                    dsampler_mask = s_pso_sampler_mask;
                    if (pso_n && dr->fp_const_n != (u32)pso_n) {
                        /* the guest rewrote the program at this address after
                         * record: refresh the record + its b1 slot to match;
                         * if the bytes are gone (recycled), serve the PSO's
                         * build-time snapshot instead -- zeros would render
                         * the draw black (MotorStorm bloom blur). */
                        vp_record_fp_b1(dr->cb_slot, (D3D12DrawRecord*)dr);
                        if (dr->fp_const_n != (u32)pso_n)
                            vp_serve_pso_consts(dr->cb_slot,
                                                (D3D12DrawRecord*)dr, pso_n);
                    }
                    if (phase_on()) s_phase.pso += perf_now() - ph_pso;
                }
                ID3D12PipelineState* next_pso = vp_select_draw_pso(dr, dpso);
                if (!next_pso) {
                    fprintf(stderr, "[D3D12] No compatible VP fallback pipeline (depth=%u)\n", dr->depth_slot);
                    abort();
                }
                /* The fallback pipelines read all 16 slots through the primary
                 * VS; a compact record has no data for them. */
                if (next_pso != dpso && dr->vb_stride != VP_VERT_STRIDE) {
                    static unsigned long long skipped = 0;
                    if (skipped++ < 8)
                        fprintf(stderr, "[VPVB] compact draw without its own pipeline skipped"
                                        " (fp=0x%08X vs_idx=%d stride=%u)%c",
                                dr->fp_addr, dr->vs_idx, dr->vb_stride, 10);
                    continue;
                }
                if (!bind_reuse_on() || next_pso != bound_pso || bound_pso_gen != s_vp_fp_evictions) {
                    bound_pso_gen = s_vp_fp_evictions;
                    s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, next_pso);
                    bound_pso = next_pso;
                    s_pso_binds++;
                    row_flags |= PHASE_DRAW_PSO;
                }
                /* Guest stencil ref (NV4097_SET_STENCIL_FUNC_REF): OM state,
                 * not PSO state, so it is set per bind rather than keyed. */
                if (dpso && (dr->ds_key & RSX_DSK_STENCIL_EN)) {
                    s_d3d.cmd_list->lpVtbl->OMSetStencilRef(s_d3d.cmd_list,
                                                            dr->stencil_ref);
                    phase_draw_stencil(dr->stencil_ref);
                }
                /* Per-draw viewport: the guest rect when sane, else the
                 * full target. Scissor tracks the same rect. */
                {
                    float tw = (cur_rt >= 0) ? (float)s_d3d.off_rt[cur_rt].w : (float)s_d3d.width;
                    float th = (cur_rt >= 0) ? (float)s_d3d.off_rt[cur_rt].h : (float)s_d3d.height;
                    D3D12_VIEWPORT dvp = {0, 0, tw, th, 0.0f, 1.0f};
                    u32 sx = 1, sy = 1;
                    if (cur_rt >= 0 && !rsx_surface_sample_grid(dr->rt_fmt, &sx, &sy)) {
                        fprintf(stderr, "[RSXAA] Unsupported viewport layout 0x%X\n", dr->rt_fmt);
                        abort();
                    }
                    float px = (float)dr->vp_x * sx, py = (float)dr->vp_y * sy;
                    float pw = (float)dr->vp_w * sx, ph = (float)dr->vp_h * sy;
                    if (pw >= 1 && ph >= 1 && px + pw <= tw + 0.5f && py + ph <= th + 0.5f) {
                        dvp.TopLeftX = px;
                        dvp.TopLeftY = py;
                        dvp.Width = pw;
                        dvp.Height = ph;
                    }
                    D3D12_RECT dsc = {(LONG)dvp.TopLeftX, (LONG)dvp.TopLeftY,
                                      (LONG)(dvp.TopLeftX + dvp.Width),
                                      (LONG)(dvp.TopLeftY + dvp.Height)};
                    if (phase_draw_viewport(dvp.TopLeftX, dvp.TopLeftY, dvp.Width, dvp.Height,
                                            dsc.left, dsc.top, dsc.right, dsc.bottom))
                        row_flags |= PHASE_DRAW_VIEWPORT;
                    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &dvp);
                    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &dsc);
                }
                /* Per-draw textures: bind this draw's t0-t15 SRV window.
                 * Any sampled offscreen RT transitions to PSR first (never
                 * one of the currently-bound colour targets). */
                /* RSX_RT_CUBE=1 (#537): all 16 units, independent of the record mask. */
                if (rt_cube_on() && s_rt_cube_n)
                    for (int _u = 0; _u < 16; _u++)
                        if (dr->tex_rt[_u] >= 0 && dr->tex[_u].set && dr->tex[_u].cube) {
                            const int _c = rt_cube_lookup(dr->tex[_u].raw);
                            if (_c >= 0) rt_cube_refresh(_c, cur_rt, cur_m);
                        }
                /* RSX_RECORD_MASKS=1: the units with a target only (issue 333). */
                u32 _rtm = RSX_RECORD_ALL_UNITS;
                if (rsx_record_masks_on()) _rtm = dr->tex_rt_mask;
                for (; _rtm; _rtm &= _rtm - 1u) {
                    const int _u = (int)rsx_ctz32(_rtm);
                    int rt = dr->tex_rt[_u];
                    if (rt >= 0 && rt != cur_rt &&
                        rt != cur_m[0] && rt != cur_m[1] && rt != cur_m[2])
                        off_rt_transition(rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                }
                /* A sampled unit bound to a colour target without a snapshot: the
                 * pre-pass saw the feedback and the creation of the snapshot failed
                 * (logged with [RTFB]). At most 4 lines per run. */
                if (rt_feedback_copy_on()) {
                    static int _miss = 0;
                    /* RSX_RECORD_MASKS=1: the units with a target only (issue 333). */
                    u32 _rtm = RSX_RECORD_ALL_UNITS;
                    if (rsx_record_masks_on()) _rtm = dr->tex_rt_mask;
                    for (; _rtm && _miss < 4; _rtm &= _rtm - 1u) {
                        const int _u = (int)rsx_ctz32(_rtm);
                        const int rt = dr->tex_rt[_u];
                        if (rt >= 0 && (dr->fb_units & (1u << _u)) && !(dr->fb_mask & (1u << _u)) && (!dpso || (dsampler_mask & (1u << _u))) &&
                            (rt == cur_rt || rt == cur_m[0] || rt == cur_m[1] || rt == cur_m[2])) {
                            _miss++;
                            fprintf(stderr, "[RTFB] unit %d samples bound RT %d without a snapshot (raw 0x%08X, rt_off 0x%08X)\n",
                                    _u, rt, dr->tex[_u].raw, dr->rt_off);
                        }
                    }
                }
                /* Units reading their own colour target sample its snapshot:
                 * copy the target as it is before this draw, once per target. */
                const u32 _fb_now = dr->fb_mask & (dpso ? dsampler_mask : 0xFFFFu);
                if (_fb_now) {
                    int _taken[4] = {-1, -1, -1, -1}, _nt = 0;
                    for (int _u = 0; _u < 16; _u++) {
                        if (!(_fb_now & (1u << _u))) continue;
                        const int rt = dr->tex_rt[_u];
                        int _dup = 0;
                        for (int _i = 0; _i < _nt; _i++) _dup |= _taken[_i] == rt;
                        if (_dup || _nt == 4) continue;
                        _taken[_nt++] = rt;
                        off_rt_snapshot_take(rt);
                    }
                }
                /* Guest sampler table (s0-s15). A heap change invalidates the
                 * bound SRV table, so force it to be set again. */
                if (guest_sampler_bind(dr, dpso ? dsampler_mask : 0u)) bound_srv = 0;
                phase_draw_samplers(s_sampler_table);
                D3D12_GPU_DESCRIPTOR_HANDLE gh = gh_base;
                gh.ptr += (u64)s_draw_srv_base[d] * s_d3d.srv_inc;
                if (!bind_reuse_on() || gh.ptr != bound_srv) {
                    s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
                    bound_srv = gh.ptr;
                    s_srv_binds++;
                    row_flags |= PHASE_DRAW_SRV;
                }
                /* Per-draw constants: this draw's vp_cb (b0) + PSConstants (b1). */
                rsx_present_probe_draw(dr);
                s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 0,
                    vp_cb_gpu + (u64)dr->cb_slot * VP_CB_STRIDE);
                if (s_d3d.vp_fpcb)
                    s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 2,
                        vp_fpcb_gpu + (u64)dr->cb_slot * VP_FPCB_STRIDE);
                /* DRAWARGS=<N>: the arguments actually handed to the GPU, plus
                 * the target they are aimed at. A zero vertex count, or a start
                 * vertex past the buffer, rasterises nothing while every other
                 * check upstream still says the draw is fine. */
                { static int dcap = -1, dn = 0;
                  if (dcap < 0) { const char* e = getenv("DRAWARGS"); dcap = e ? atoi(e) : 0; }
                  if (dcap && dn < dcap) { dn++;
                      D3D12_CPU_DESCRIPTOR_HANDLE _rh =
                          (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                      fprintf(stderr, "[DRAWARGS] verts=%u start=%u rt=%d rh=0x%016llX"
                              " rec=0x%08X bound=0x%08X tex0=0x%08X texrt=%d"
                              " dvp=%.0f,%.0f %.0fx%.0f%c",
                              dr->vertex_count, dr->vb_byte_offset / dr->vb_stride, cur_rt,
                              (unsigned long long)_rh.ptr,
                              dr->rt_off,
                              (cur_rt >= 0) ? s_d3d.off_rt[cur_rt].off : 0u,
                              dr->tex[0].raw, dr->tex_rt[0],
                              (double)dvp_x, (double)dvp_y,
                              (double)dvp_w, (double)dvp_h, 10); } }
                /* RT_REBIND=1: re-issue OMSetRenderTargets immediately before
                 * every draw instead of only when the target changes. A clear
                 * proves the RTV descriptor is good but not that the binding is
                 * still live at draw time -- ClearRenderTargetView writes
                 * through the descriptor and never consults the OM. If anything
                 * between the retarget and here drops the binding, this restores
                 * it. */
                { static int rb = -1;
                  if (rb < 0) { const char* e = getenv("RT_REBIND"); rb = e ? atoi(e) : 0; }
                  if (rb) {
                      D3D12_CPU_DESCRIPTOR_HANDLE brh[4];
                      UINT bn = 1;
                      brh[0] = (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                      for (int _m = 0; _m < 3; _m++)
                          if (cur_m[_m] >= 0) brh[bn++] = off_rt_rtv(cur_m[_m]);
                      s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(
                          s_d3d.cmd_list, bn, brh, FALSE, dsv);
                  } }
                /* VP_PROBE=<hex fp[,hex...]>: magenta-clear every bound colour
                 * target immediately before each matching draw. If the
                 * end-of-frame BMP still shows magenta, that draw rasterised
                 * NOTHING (cull/winding, VS constants, all-discard class); if
                 * it shows black or content, the draw DID shade -- the defect
                 * is inside its maths or sampling. Per-draw, so multi-draw
                 * targets (bloom ping-pong) stay unambiguous; RT_CLEARDBG=2
                 * only clears on target switch and cannot separate them. */
                { static int nw = -1; static u32 want[8];
                  if (nw < 0) { nw = 0;
                      const char* e = getenv("VP_PROBE");
                      if (e) for (;;) {
                          char* end = NULL;
                          unsigned long v = strtoul(e, &end, 16);
                          if (end == e || v == 0) break;
                          if (nw < 8) want[nw++] = (u32)v;
                          e = end;
                          while (*e == ',' || *e == ' ') e++;
                          if (!*e) break; } }
                  if (nw) { int hit = 0;
                      for (int _p = 0; _p < nw; _p++)
                          if (want[_p] == dr->fp_addr) hit = 1;
                      if (hit) {
                          const float mag[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
                              s_d3d.cmd_list,
                              (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle,
                              mag, 0, NULL);
                          for (int _m = 0; _m < 3; _m++)
                              if (cur_m[_m] >= 0)
                                  s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
                                      s_d3d.cmd_list, off_rt_rtv(cur_m[_m]),
                                      mag, 0, NULL);
                          /* Also grey-clear every POOL texture this draw
                           * samples (unit 0 first): with a known 0.5 input a
                           * healthy weighted-sum shader must output ~0.5, so
                           * the end-of-frame BMP splits three ways in one run:
                           *   grey out  -> shader + SRV + constants all fine
                           *                (earlier "0.0" was dark input);
                           *   black out -> samples zero (SRV/descriptor) or
                           *                weights zero (b1), decided by the
                           *                fp_constants dump below;
                           *   magenta   -> no fragments (raster kill). */
                          { const float grey[4] = {0.5f, 0.5f, 0.5f, 0.5f};
                            for (int _u = 0; _u < 16; _u++) {
                                int rt = dr->tex_rt[_u];
                                if (rt < 0 || rt == cur_rt ||
                                    rt == cur_m[0] || rt == cur_m[1] || rt == cur_m[2])
                                    continue;
                                off_rt_transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
                                s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
                                    s_d3d.cmd_list, off_rt_rtv(rt), grey, 0, NULL);
                                off_rt_transition(rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                            } }
                          { static int _n = 0; if (_n++ < 32) {
                              D3D12_GPU_DESCRIPTOR_HANDLE gh0 = gh_base;
                              gh0.ptr += (u64)s_draw_srv_base[d] * s_d3d.srv_inc;
                              fprintf(stderr, "[VPPROBE] op%u rt=0x%X cull=%u ds=0x%llX"
                                      " pso=%s verts=%u t0=0x%X texrt=%d snap=%u"
                                      " srv0=0x%016llX",
                                      d, dr->rt_off, dr->cull,
                                      (unsigned long long)dr->ds_key,
                                      dpso ? "guest-fp" : "fallback",
                                      dr->vertex_count, dr->tex[0].raw,
                                      dr->tex_rt[0], dr->fp_snap,
                                      (unsigned long long)gh0.ptr);
                              /* First 4 served fp_constants float4s of THIS
                               * draw's b1 slot -- the exact bank the GPU
                               * reads. All-zero weights with black output
                               * pins the defect on the constant upload, not
                               * on the SRVs. */
                              if (s_d3d.vp_fpcb_mapped && dr->fp_const_n != 0xFFFF) {
                                  const float* fb = (const float*)
                                      ((u8*)s_d3d.vp_fpcb_mapped +
                                       ((u64)s_d3d.vp_parity * MAX_DRAWS +
                                        dr->cb_slot) * VP_FPCB_STRIDE);
                                  fprintf(stderr, " n=%u k0=(%.4f,%.4f,%.4f,%.4f)"
                                          " k1=(%.4f,%.4f,%.4f,%.4f)%c",
                                          dr->fp_const_n,
                                          fb[0], fb[1], fb[2], fb[3],
                                          fb[4], fb[5], fb[6], fb[7], 10);
                              } else
                                  fprintf(stderr, " n=?%c", 10);
                          } } } }
                  }  /* end VP_PROBE env block */
                int is_small = dr->vp_w && dr->vp_h &&
                            dr->vp_w <= 320 && dr->vp_h <= 180;
                if (phase_on()) { s_phase.draws++; s_phase.small_draws += is_small; }
                if (pass_profile_on()) pass_replay_draw(dr);
                rsx_chain_run_draw(&s_chain, dr->rt_off, dr->rt_mrt[0], dr->rt_mrt[1], dr->rt_mrt[2],
                                   dr->zeta_off, dr->rt_w, dr->rt_h, s_rt_barriers - row_barriers, d,
                                   dr->vertex_count + dr->seg_verts, dr->tex_set_mask, &dr->tex[0].raw,
                                   sizeof dr->tex[0]);
                phase_draw_vertex_words();
                phase_draw_sign(dr);
                phase_gpu_draw(is_small, 0);
                phase_draw_row(dr, d, row_flags, s_rt_barriers - row_barriers);
                cpu_surface_written(cur_rt,cur_m);
                native_depth_begin(dr, next_pso);
                {   /* A record served by the vertex cache lives in an arena. */
                    D3D12_GPU_VIRTUAL_ADDRESS want_loc = vp_ring_loc; UINT want_size = vp_ring_size;
                    if (dr->vb_buf) vc_arena_view(dr->vb_buf - 1, &want_loc, &want_size);
                    if (dr->vb_stride != bound_vb_stride || want_loc != vbv.BufferLocation) {
                        vbv.BufferLocation = want_loc;
                        vbv.SizeInBytes = want_size;
                        vbv.StrideInBytes = dr->vb_stride;
                        s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &vbv);
                        bound_vb_stride = dr->vb_stride;
                    }
                }
                if (dr->topology != bound_vp_topo) {
                    s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, topo_to_d3d(dr->topology));
                    bound_vp_topo = dr->topology;
                }
                if (dr->index_count)
                    gpu_pso_draw_indexed(next_pso, dr, vbv.BufferLocation, &bound_ibv);
                else if (dr->seg_count && seg_indirect_on() && vp_draw_args_ready()) {
                    /* RSX_SEG_INDIRECT: each run of ranges of the record in
                     * one buffer takes one vertex buffer bind and one
                     * ExecuteIndirect. Argument i draws range i of the run:
                     * (vertex count, 1, start vertex, 0). Range 0 is the
                     * own range of the record. */
                    u32 run = 0;
                    u32 bound_slot = dr->cb_slot;   /* the slot the last run drew with */
                    while (run < 1u + dr->seg_count) {
                        u32 run_off, run_buf, run_verts;
                        vp_seg_at(dr, run, &run_off, &run_buf, &run_verts);
                        /* A range of a joined draw (issue 333) draws with the
                         * constants of its own slot. */
                        const u32 run_slot = vp_seg_cb_slot(dr, run);
                        if (run_slot != bound_slot) {
                            s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 0,
                                vp_cb_gpu + (u64)run_slot * VP_CB_STRIDE);
                            if (s_d3d.vp_fpcb)
                                s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 2,
                                    vp_fpcb_gpu + (u64)run_slot * VP_FPCB_STRIDE);
                            bound_slot = run_slot;
                        }
                        D3D12_GPU_VIRTUAL_ADDRESS run_loc = vp_ring_loc; UINT run_size = vp_ring_size;
                        if (run_buf) vc_arena_view(run_buf - 1, &run_loc, &run_size);
                        if (run_loc != vbv.BufferLocation) {
                            vbv.BufferLocation = run_loc;
                            vbv.SizeInBytes = run_size;
                            vbv.StrideInBytes = dr->vb_stride;
                            s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &vbv);
                        }
                        const u32 first = s_draw_arg_count;
                        const u32 n = vp_seg_args(dr, run, &run_buf);
                        if (n) {
                            s_draw_arg_count += n;
                            gpu_pso_draw_indirect(next_pso, n, s_draw_args_res, vp_draw_args_offset(first));
                            run += n;
                        } else {   /* the ring is full, or a range does not start at a vertex */
                            gpu_pso_draw(next_pso, run_verts, run_off / dr->vb_stride);
                            run++;
                        }
                    }
                } else {
                    gpu_pso_draw(next_pso, dr->vertex_count, dr->vb_byte_offset / dr->vb_stride);
                /* RSX_SEG_MERGE (RSX_SEG_INDIRECT=0): one more GPU draw per
                 * extra segment of the record, with the vertex buffer of
                 * its arena. A segment of a joined draw (issue 333) draws
                 * with the constants of its own slot. */
                u32 seg_bound_slot = dr->cb_slot;   /* the slot the last range drew with */
                for (u32 seg_i = 0; seg_i < dr->seg_count; seg_i++) {
                    u32 seg_off, seg_buf, seg_verts;
                    vp_seg_at(dr, seg_i + 1u, &seg_off, &seg_buf, &seg_verts);
                    D3D12_GPU_VIRTUAL_ADDRESS seg_loc = vp_ring_loc; UINT seg_size = vp_ring_size;
                    if (seg_buf) vc_arena_view(seg_buf - 1, &seg_loc, &seg_size);
                    if (seg_loc != vbv.BufferLocation) {
                        vbv.BufferLocation = seg_loc;
                        vbv.SizeInBytes = seg_size;
                        vbv.StrideInBytes = dr->vb_stride;
                        s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &vbv);
                    }
                    const u32 seg_slot = vp_seg_cb_slot(dr, seg_i + 1u);
                    if (seg_slot != seg_bound_slot) {
                        s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 0,
                            vp_cb_gpu + (u64)seg_slot * VP_CB_STRIDE);
                        if (s_d3d.vp_fpcb)
                            s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 2,
                                vp_fpcb_gpu + (u64)seg_slot * VP_FPCB_STRIDE);
                        seg_bound_slot = seg_slot;
                    }
                    gpu_pso_draw(next_pso, seg_verts, seg_off / dr->vb_stride);
                }
                }
                native_depth_end(dr);
                if (dr->rt_off == 0) rsx_record_batch_display_write(&s_record_batch);
                phase_gpu_draw(is_small, 1);
                /* VP_SUBMIT=<N>: prove the VP pass actually reaches the GPU.
                 * "records exist" and "draws were submitted" are different
                 * claims, and every blank-output investigation conflates them. */
                { static int cap = -1, n = 0;
                  if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
                  if (cap && n < cap) { n++;
                    fprintf(stderr, "[VPSUBMIT] draw[%u] verts=%u pso=%s vp=%ux%u tex0=0x%X(set=%d) tex1=0x%X slot=%d fp=0x%X%c",
                            d, dr->vertex_count, dpso ? "guest-fp" : "fallback",
                            dr->vp_w, dr->vp_h, dr->tex[0].raw, dr->tex[0].set,
                            dr->tex[1].raw, dr->tex_slot, dr->fp_addr, 10);
                    fprintf(stderr, "            vs_idx=%d cb_slot=%u vbofs=%u cull=%u blend=%d%c",
                            dr->vs_idx, dr->cb_slot, dr->vb_byte_offset / dr->vb_stride,
                            dr->cull, dr->blend, 10); } }
            }
            native_depth_keep_settle(NULL);   /* RSX_DEPTH_READ_KEEP: all attachments back to DEPTH_WRITE */
            if (perf_on()) s_perf_gpu += perf_now() - _rec0;   /* reuse: record time */
            /* Leave the backbuffer bound for the dump/present epilogue. */
            if (cur_rt >= 0) {
                s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, 1, &rtv_handle, FALSE, NULL);
                D3D12_VIEWPORT vp = {0, 0, (float)s_d3d.width, (float)s_d3d.height, 0.0f, 1.0f};
                D3D12_RECT sc = {0, 0, (LONG)s_d3d.width, (LONG)s_d3d.height};
                s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &vp);
                s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &sc);
            }
        }
    }
    double ph_replay_end = phase_on() ? perf_now() : 0.0;
    if (phase_on()) s_phase.replay = ph_replay_end - ph_replay;

    /* MEMPEEK=<hex addr>:<n>: n big-endian floats at a guest address each frame,
     * with a min/max so a buffer of constants is distinguishable from real data. */
    { const char* mp = rsx_env_once("MEMPEEK");
      if (mp) { extern uint8_t* vm_base; static int _n = 0;
        u32 addr = 0; int cnt = 8; sscanf(mp, "%x:%d", &addr, &cnt);
        if (vm_base && addr && _n++ < 6) {
            float lo = 1e30f, hi = -1e30f; u32 nz = 0;
            for (int i = 0; i < cnt; i++) {
                const u8* q = vm_base + addr + i * 4;
                u32 bits = ((u32)q[0]<<24)|((u32)q[1]<<16)|((u32)q[2]<<8)|q[3];
                float f; memcpy(&f, &bits, 4);
                if (f == f && f < 1e30f && f > -1e30f) { if (f < lo) lo = f; if (f > hi) hi = f; }
                if (bits) nz++;
            }
            fprintf(stderr, "[MEMPEEK] 0x%08X n=%d nonzero=%u range[%g..%g]%c",
                    addr, cnt, nz, lo, hi, 10);
        } } }
    /* VRAMSCAN=1: which 64 KB blocks of guest memory change between frames.
     * "nothing writes the buffer we read" is only half an answer -- this says
     * where the producer IS writing, so the two can be matched up. */
    { static int vs = -1; if (vs < 0) vs = getenv("VRAMSCAN") ? 1 : 0;
      if (vs) { extern uint8_t* vm_base;
        static u32 prev[512]; static int have = 0; static int reported = 0;
        u32 base = 0xC6000000u; u32 nblk = 512;          /* 32 MB window */
        const char* bs = rsx_env_once("VRAMSCAN_BASE");
        if (bs) base = (u32)strtoul(bs, NULL, 0);
        if (vm_base && reported < 6) {
            u32 changed = 0; char list[512]; int ln = 0;
            for (u32 b = 0; b < nblk; b++) {
                const u8* p = vm_base + base + b * 0x10000u;
                u32 h = 2166136261u;
                for (u32 i = 0; i < 0x10000u; i += 61) h = (h ^ p[i]) * 16777619u;
                if (have && h != prev[b]) { changed++;
                    if (ln < 400) ln += snprintf(list + ln, sizeof(list) - ln,
                                                 " +0x%X", b * 0x10000u); }
                prev[b] = h;
            }
            if (have && changed) { reported++;
                fprintf(stderr, "[VRAMSCAN] base=0x%08X %u/512 blocks changed:%s%c",
                        base, changed, list, 10); }
            have = 1;
        } } }
    /* FRAME_BUDGET=1: geometry a frame asked for vs what the batch can hold.
     * Reported from render_frame so it works under RSX_ACCUM_FRAME too -- it
     * used to live in the clear-boundary present path, which accum bypasses, so
     * it silently produced nothing in exactly the configuration being used. */
    { static int fb = -1;
      if (fb < 0) { const char* e = getenv("FRAME_BUDGET"); fb = e ? atoi(e) : 0; }
      if (fb && s_req_draws) { static int n = 0; if (n++ < 40)
        fprintf(stderr, "[BUDGET] frame: requested %llu verts / %llu draws, "
                        "buffer holds %u verts, %llu draws truncated%c",
                (unsigned long long)s_req_verts, (unsigned long long)s_req_draws,
                MAX_VERTICES, (unsigned long long)s_drop_draws, 10); }
      s_req_verts = 0; s_req_draws = 0; s_drop_draws = 0; }
    /* RSX_VP_IDXBUF: the indexed strip draws of the batch. The first lines
     * prove that the switch is active; later lines report 32-bit index
     * buffers, which need a draw of more than 21845 indices. */
    if (s_vp_idx_draws && (s_vp_idx_lines < 4 || (s_vp_idx_wide && s_vp_idx_wide_lines < 8))) {
        ++s_vp_idx_lines;
        s_vp_idx_wide_lines += s_vp_idx_wide != 0;
        fprintf(stderr, "[VPIDX] batch %u: %u indexed strip draws, %llu stored vertices, %llu indices, %u with 32-bit indices\n",
                s_vp_idx_lines, s_vp_idx_draws, (unsigned long long)s_vp_idx_vertices,
                (unsigned long long)s_vp_idx_indices, s_vp_idx_wide);
    }
    s_vp_idx_draws = 0; s_vp_idx_vertices = 0; s_vp_idx_indices = 0; s_vp_idx_wide = 0;
    /* RSX_VP_RAW (stage D0): the raw strip draws of the batch. The first
     * lines prove that the switch is active and show how many strip draws
     * the admission rule refused. */
    if (s_vp_raw_draws | s_vp_raw_refused) {
        if (s_vp_raw_lines < 4) {
            ++s_vp_raw_lines;
            fprintf(stderr, "[VPRAWFETCH] batch %u: %u raw strip draws, %u refused, %llu raw bytes, %llu index bytes, %u with 32-bit indices\n",
                    s_vp_raw_lines, s_vp_raw_draws, s_vp_raw_refused, (unsigned long long)s_vp_raw_bytes,
                    (unsigned long long)s_vp_raw_list_bytes, s_vp_raw_wide);
        }
        s_vp_raw_draws = 0; s_vp_raw_refused = 0; s_vp_raw_wide = 0;
        s_vp_raw_bytes = 0; s_vp_raw_list_bytes = 0;
    }

    { static int dt = -1;
      if (dt < 0) { const char* e = getenv("RSX_DBG_TRACK"); dt = e ? atoi(e) : 0; }
      if (dt) { static int fr = 0; fr++;
        if (s_lock_n)
            fprintf(stderr, "[RSX_DBG_TRACK] frame %d: %u duck draws, ndc=(%.3f,%.3f)%c",
                    fr, s_lock_n, (float)(s_lock_sx/s_lock_n), (float)(s_lock_sy/s_lock_n), 10);
        else if (fr % 20 == 0)
            fprintf(stderr, "[RSX_DBG_TRACK] frame %d: NO duck draws%c", fr, 10);
      } }
    if (s_lock_n) {                       /* publish this frame's centroid */
        s_lock_x = (float)(s_lock_sx / s_lock_n);
        s_lock_y = (float)(s_lock_sy / s_lock_n);
        s_lock_valid = 1;
        s_lock_sx = s_lock_sy = 0.0; s_lock_n = 0;
    }
    s_dbg_last_draws = s_d3d.draw_count;
    s_d3d.vb_offset  = 0; /* reset for next frame */
    s_d3d.vp_vb_offset = 0;
    s_d3d.draw_count = 0;
    s_draw_seg_count = 0;   /* the extra segments of the frame's records */
    s_join_slots = 0;       /* and the constant slots of their joined draws */
    s_draw_arg_count = 0;   /* their indirect arguments */
    if (++s_fp_snap_batch == 0u) s_fp_snap_batch = 1u;
    s_d3d.vp_parity = (int)(((u32)s_d3d.vp_parity + 1u) % vp_segments());

    /* The frame's draw records are gone, so their VP cache references die
     * with them; the blobs stay for cross-frame reuse by hash. An actual
     * Release only happens at a later record-time eviction -- by then this
     * frame's GPU work has been fenced (and a pipeline state holds its own
     * copy of the bytecode it was built from either way). */
    for (int _i = 0; _i < s_d3d.vp_vs_n; _i++) s_d3d.vp_vs[_i].refs = 0;

    /* Debug: RTT_SAVERT=<hex raw offset>[:frame] copies that offscreen RT
     * into a readback buffer this frame and writes rt_save.bmp (half-float
     * RTs are tonemapped |v| -> byte). */
    static ID3D12Resource* s_rtsave_buf = NULL;
    static u32 s_rtsave_state = 0;   /* 1 = copy queued this frame */
    static u32 s_rtsave_w, s_rtsave_h, s_rtsave_pitch, s_rtsave_dxgi;
    { const char* sv = rsx_env_once("RTT_SAVERT");
      static int _done = 0;
      static u32 _skip = 0xFFFFFFFFu;
      if (_skip == 0xFFFFFFFFu) { const char* sk = getenv("RTT_SAVERT_SKIP");
          _skip = sk ? (u32)strtoul(sk, NULL, 0) : 0; }   /* frame 60 is far too
          early for a title that takes a minute to reach its menu */
      /* RTT_SAVERT_AFTER=<seconds> triggers on wall time instead of a frame
       * count. This title runs its menu at a few frames a second, so a frame
       * number is not a usable way to say "once it has settled". */
      static u32 _after = 0xFFFFFFFFu;
      if (_after == 0xFFFFFFFFu) { const char* sa = getenv("RTT_SAVERT_AFTER");
          _after = sa ? (u32)strtoul(sa, NULL, 0) : 0; }
      static clock_t _t0 = 0;
      if (!_t0) _t0 = clock();
      const int _due = _after
          ? ((u32)((clock() - _t0) / CLOCKS_PER_SEC) >= _after)
          : (s_d3d.frame_count > 60 + _skip);
      { static int _p1 = 0;
        if (sv && _due && !_p1) { _p1 = 1;
            printf("[RTT_SAVERT] due: want=0x%lX found_rt=%d frame=%u\n",
                   strtoul(sv, NULL, 16), off_rt_find((u32)strtoul(sv, NULL, 16)),
                   (unsigned)s_d3d.frame_count); fflush(stdout); } }
      if (sv && !_done && _due) {
        int rt = off_rt_find((u32)strtoul(sv, NULL, 16));
        fprintf(stderr, "[RTT_SAVERT] rt=%d res=%p\n", rt, rt >= 0 ? (void*)s_d3d.off_rt[rt].res : NULL);
        if (rt >= 0 && s_d3d.off_rt[rt].res) {
            OffRT* r = &s_d3d.off_rt[rt];
            u32 bpp = (r->dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 :
                      (r->dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16 : 4;
            u32 pitch = (r->w * bpp + 255) & ~255u;
            fprintf(stderr, "[RTT_SAVERT] rt=%d w=%u h=%u bpp=%u pitch=%u dxgi=%d bytes=%llu\n",
                    rt, r->w, r->h, bpp, pitch, (int)r->dxgi,
                    (unsigned long long)((u64)pitch * r->h));
            if (!s_rtsave_buf) {
                D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd = {0};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = (u64)pitch * r->h; rd.Height = 1; rd.DepthOrArraySize = 1;
                rd.MipLevels = 1; rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                    &IID_ID3D12Resource, (void**)&s_rtsave_buf);
            }
            if (!s_rtsave_buf) fprintf(stderr, "[RTT_SAVERT] readback buffer alloc FAILED\n");
            if (s_rtsave_buf) {
                off_rt_transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};
                cdst.pResource = s_rtsave_buf;
                cdst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                cdst.PlacedFootprint.Footprint.Format   = (DXGI_FORMAT)r->dxgi;
                cdst.PlacedFootprint.Footprint.Width    = r->w;
                cdst.PlacedFootprint.Footprint.Height   = r->h;
                cdst.PlacedFootprint.Footprint.Depth    = 1;
                cdst.PlacedFootprint.Footprint.RowPitch = pitch;
                csrc.pResource = r->res;
                csrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, NULL);
                off_rt_transition(rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                s_rtsave_state = 1;
                s_rtsave_w = r->w; s_rtsave_h = r->h;
                s_rtsave_pitch = pitch; s_rtsave_dxgi = r->dxgi;
                fprintf(stderr, "[RTT_SAVERT] copy queued: rt=%d %ux%u pitch=%u\n",
                        rt, r->w, r->h, pitch);
                _done = 1;
            }
        }
      } }

    /* CELLMARK_DUMP_MINDRAWS=<N>: only consider frames carrying at least N draw
     * records. Most render_frame calls come from the guest flip with a batch the
     * clear boundary already drained, so they present an empty backbuffer -- and
     * sampling those wastes every dump on a black image while the frames that do
     * hold the scene go uncaptured. */
    { static int mind = -1;
      if (mind < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS");
                      mind = e ? atoi(e) : 0; }
      /* draw_count is already reset by here; s_dbg_last_draws holds the
       * count this frame actually rendered. */
      if (mind > 0 && s_dbg_last_draws < (u32)mind) goto skip_dump_consider; }
    if (s_d3d.dump_skip_left > 0 && s_d3d.dump_frames_left > 0) s_d3d.dump_skip_left--;
skip_dump_consider: ;
    guest_fb_present(fi);
    double ph_composite = phase_on() ? perf_now() : 0.0;
    if (phase_on()) s_phase.post = ph_composite - ph_replay_end;
    composite_present(fi);
    if (phase_on()) s_phase.composite = perf_now() - ph_composite;
    double ph_post = phase_on() ? perf_now() : 0.0;
    int dumping = (s_d3d.dump_frames_left > 0 && s_d3d.readback_buf
                   && s_d3d.dump_skip_left == 0);
    { static int mind2 = -1;
      if (mind2 < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS");
                       mind2 = e ? atoi(e) : 0; }
      if (mind2 > 0 && s_dbg_last_draws < (u32)mind2) dumping = 0; }
    /* CELLMARK_DUMP_EVERY=N: after each dump, skip N-1 frames -- samples the whole
     * run instead of one contiguous window, so a short burst of real content
     * can't fall between the dumped frames. */
    if (dumping) {
        static int s_every = -1;
        if (s_every < 0) { const char* e = getenv("CELLMARK_DUMP_EVERY");
                           s_every = e ? atoi(e) : 0; }
        if (s_every > 1) s_d3d.dump_skip_left = s_every - 1;
    }
    if (dumping) {
        /* RT -> COPY_SOURCE, copy into the readback buffer, then -> PRESENT. */
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);

        D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
        dst.pResource = s_d3d.readback_buf;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width    = s_d3d.width;
        dst.PlacedFootprint.Footprint.Height   = s_d3d.height;
        dst.PlacedFootprint.Footprint.Depth    = 1;
        dst.PlacedFootprint.Footprint.RowPitch = s_d3d.readback_pitch;
        src.pResource = s_d3d.render_targets[fi];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);
    } else {
        /* End-of-frame fallback snapshot: used when the frame never contained a
         * reduced-viewport pass to capture mid-frame. */
        screen_copy_capture(fi);
        /* Transition render target to PRESENT state */
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);
    }

    phase_gpu_end();
    gpu_scale_end(s_d3d.cmd_list, gscale);
    /* RSX_COPY_INTO_WRITER_BATCH=1: the copies of the listed surfaces that
     * this batch wrote join it, after its draws. */
    cpu_surface_prefetch_append(s_d3d.cmd_list);
    /* Close and execute */
    submit_recorded_commands();
    cpu_surface_prefetch_appended();
    gpu_scale_submitted(gscale, fi);
    s_cpu_surface_recording=0;

    /* D3D12_IQ=1: drain the debug layer's message queue after submitting the
     * frame. The legacy (is_vp=0) DrawInstanced path silently produced ZERO
     * pixels in flOw's render injection while ClearRenderTargetView worked, and
     * every input (verts, offsets, layout, MVP, PSO, root sig, depth, cull) was
     * verified correct -- so the only remaining explanation is a validation
     * error the debug layer is swallowing. Off unless the env var is set. */
    { static int _iq = -1;
      if (_iq < 0) { const char* e = getenv("D3D12_IQ"); _iq = e ? 1 : 0; }
      if (_iq && s_d3d.device) {
        ID3D12InfoQueue* iq = NULL;
        if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
            UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
            static int _printed = 0;
            for (UINT64 mi = 0; mi < n && _printed < 80; mi++) {
                SIZE_T len = 0;
                iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len))) {
                    fprintf(stderr, "[D3D12-IQ][sev=%d id=%d] %s\n",
                            (int)m->Severity, (int)m->ID, m->pDescription);
                    _printed++;
                }
                free(m);
            }
            if (n) iq->lpVtbl->ClearStoredMessages(iq);
            iq->lpVtbl->Release(iq);
            fflush(stderr);
        }
      } }

    if (s_sc_dump_pending) {
        s_sc_dump_pending = 0;
        wait_for_gpu_required();
        s_dump_name = "screencopy";
        dump_backbuffer_bmp();
        s_dump_name = NULL;
    }
    if (dumping) {
        wait_for_gpu_required();            /* ensure the copy finished before mapping */
        dump_backbuffer_bmp();
        s_d3d.dump_frames_left--;
    }

    if (s_rtsave_state) {
        fprintf(stderr, "[RTT_SAVERT] writing rt_save.bmp %ux%u\n", s_rtsave_w, s_rtsave_h);
        if (!dumping) { double _g = perf_on() ? perf_now() : 0.0;
                        wait_for_gpu_required();
                        if (perf_on()) s_perf_gpu += perf_now() - _g; }
        void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)s_rtsave_pitch * s_rtsave_h};
        if (SUCCEEDED(s_rtsave_buf->lpVtbl->Map(s_rtsave_buf, 0, &rr, &mp)) && mp) {
            FILE* f = fopen("rt_save.bmp", "wb");
            if (f) {
                u32 w = s_rtsave_w, h = s_rtsave_h;
                u32 rowb = (w * 3 + 3) & ~3u;
                u32 datasz = rowb * h;
                u8 hdr[54] = {0};
                hdr[0]='B'; hdr[1]='M';
                *(u32*)(hdr+2) = 54 + datasz; *(u32*)(hdr+10) = 54;
                *(u32*)(hdr+14) = 40; *(int*)(hdr+18) = (int)w; *(int*)(hdr+22) = (int)h;
                *(u16*)(hdr+26) = 1; *(u16*)(hdr+28) = 24; *(u32*)(hdr+34) = datasz;
                fwrite(hdr, 1, 54, f);
                u8* line = (u8*)malloc(rowb);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const u8* srow = (const u8*)mp + (u64)y * s_rtsave_pitch;
                    memset(line, 0, rowb);
                    for (u32 x = 0; x < w; x++) {
                        float rv, gv, bv;
                        if (s_rtsave_dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                            const u16* hp16 = (const u16*)(srow + (u64)x * 8);
                            /* crude half->float: sign|exp|mant */
                            float v[3];
                            for (int c2 = 0; c2 < 3; c2++) {
                                u16 hv = hp16[c2];
                                u32 sign = (hv >> 15) & 1, exp = (hv >> 10) & 0x1F, man = hv & 0x3FF;
                                float fv;
                                if (exp == 0) fv = (float)man / 16777216.0f;
                                else { u32 fb = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
                                       memcpy(&fv, &fb, 4); }
                                v[c2] = fv;
                            }
                            rv = v[0]; gv = v[1]; bv = v[2];
                        } else if (s_rtsave_dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                            const float* fp32 = (const float*)(srow + (u64)x * 16);
                            rv = fp32[0]; gv = fp32[1]; bv = fp32[2];
                        } else {
                            const u8* p8 = srow + (u64)x * 4;
                            rv = p8[0] / 255.0f; gv = p8[1] / 255.0f; bv = p8[2] / 255.0f;
                        }
                        /* RTT_SAVEA=1: show the alpha lane in RED (gates
                         * like wave's mask.w live there). */
                        if (rsx_env_once("RTT_SAVEA")) {
                            float av;
                            if (s_rtsave_dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                                const u16* hp16 = (const u16*)(srow + (u64)x * 8);
                                u16 hv = hp16[3];
                                u32 sign = (hv >> 15) & 1, exp = (hv >> 10) & 0x1F, man = hv & 0x3FF;
                                if (exp == 0) av = (float)man / 16777216.0f;
                                else { u32 fb = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
                                       memcpy(&av, &fb, 4); }
                            } else if (s_rtsave_dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                                av = ((const float*)(srow + (u64)x * 16))[3];
                            } else {
                                av = (srow + (u64)x * 4)[3] / 255.0f;
                            }
                            rv = av;
                        }
                        /* |v| tonemap so signed heights are visible */
                        float ar = rv < 0 ? -rv : rv, ag = gv < 0 ? -gv : gv, ab = bv < 0 ? -bv : bv;
                        if (ar > 1) ar = 1; if (ag > 1) ag = 1; if (ab > 1) ab = 1;
                        line[x*3+0] = (u8)(ab * 255.0f);
                        line[x*3+1] = (u8)(ag * 255.0f);
                        line[x*3+2] = (u8)(ar * 255.0f);
                    }
                    fwrite(line, 1, rowb, f);
                }
                free(line);
                fclose(f);
                printf("[D3D12] wrote rt_save.bmp (%ux%u dxgi=%u)\n", w, h, s_rtsave_dxgi);
            }
            s_rtsave_buf->lpVtbl->Unmap(s_rtsave_buf, 0, NULL);
        }
        s_rtsave_state = 0;
    }

    /* rsxcap: snapshot whole frames (backbuffer + every offscreen RT + a draw
     * manifest) at RSX_CAP=start[:count[:stride]] frame_counts. Runs before the
     * present transition would matter -- the backbuffer is in PRESENT here and
     * is restored to PRESENT after each readback. */
    { const char* cap = rsx_env_once("RSX_CAP");
      const char* arm = rsx_env_once("RSX_CAP_ARM_FILE");
      if (cap || arm) {
        static int s_cap_parsed = 0;
        static int s_cap_backbuffer_only = 0;
        static rsx_capture_schedule s_cap;
        static u32 s_burst_count = 64;
        if (!s_cap_parsed) {
            s_cap_parsed = 1;
            u32 a = 0, b = 1, c = 1;
            int n = cap ? sscanf(cap, "%u:%u:%u", &a, &b, &c) : 0;
            rsx_capture_schedule_init(&s_cap, (n >= 1 && a) ? a : 200,
                cap ? ((n >= 2 && b) ? b : 1) : 0, (n >= 3 && c) ? c : 1);
            if (!rsx_capture_schedule_screen_only(&s_cap, rsx_env_once("RSX_CAP_SCREEN_ONLY"))) {
                fprintf(stderr, "[rsxcap] invalid RSX_CAP_SCREEN_ONLY (expected 0 or 1)\n");
                abort();
            }
            if (!rsx_capture_schedule_wall_clock(&s_cap, rsx_env_once("RSX_CAP_WALL_MS"))) {
                fprintf(stderr, "[rsxcap] invalid RSX_CAP_WALL_MS (expected 1..60000 ms)\n");
                abort();
            }
            const char* mode = rsx_env_once("RSX_CAP_BACKBUFFER_ONLY");
            if (mode && (strcmp(mode, "0") && (strcmp(mode, "1") || !s_cap.screen_only))) {
                fprintf(stderr, "[rsxcap] RSX_CAP_BACKBUFFER_ONLY requires 0 or 1 with screen capture enabled\n");
                abort();
            }
            s_cap_backbuffer_only = mode && !strcmp(mode, "1");
            const char* budget = rsx_env_once("RSX_CAP_BURST");
            const char* pad = rsx_env_once("RSX_CAP_PAD_MASK");
            if (pad) {
                char* end;
                unsigned long mask = strtoul(pad, &end, 0);
                if (!*pad || *end || !mask || mask > 0xffff) {
                    fprintf(stderr, "[rsxcap] invalid RSX_CAP_PAD_MASK (expected 1..0xffff)\n");
                    abort();
                }
                rsx_capture_pad_configure((unsigned)mask);
            }
            if ((arm || pad) && budget) {
                char* end;
                unsigned long value = strtoul(budget, &end, 10);
                if (!*budget || *end || !value || value > RSX_CAPTURE_BURST_MAX) {
                    fprintf(stderr, "[rsxcap] invalid RSX_CAP_BURST (expected 1..%u)\n", RSX_CAPTURE_BURST_MAX);
                    abort();
                }
                s_burst_count = (u32)value;
            }
        }
        if (!s_cap.burst_seen) {
            unsigned event = rsx_capture_pad_take();
            if (event) {
                rsx_capture_schedule_arm(&s_cap, s_burst_count);
                fprintf(stderr, "[rsxcap] PAD_FILE event 0x%04X armed %u frames at frame=%llu next_index=%u\n",
                    event, s_burst_count, (unsigned long long)s_d3d.frame_count, s_cap.index);
            }
        }
        if (arm && !s_cap.burst_seen) {
            DWORD attributes = GetFileAttributesA(arm);
            if (attributes != INVALID_FILE_ATTRIBUTES) {
                if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
                    fprintf(stderr, "[rsxcap] arm marker is a directory: %s\n", arm);
                    abort();
                }
                rsx_capture_schedule_arm(&s_cap, s_burst_count);
                fprintf(stderr, "[rsxcap] armed %u presented frames at frame=%llu next_index=%u\n",
                    s_burst_count, (unsigned long long)s_d3d.frame_count, s_cap.index);
            } else if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) {
                fprintf(stderr, "[rsxcap] arm marker query failed: %lu\n", (unsigned long)GetLastError());
                abort();
            }
        }
        u32 index;
        unsigned reason = rsx_capture_schedule_next(&s_cap, s_d3d.frame_count,
            s_dbg_last_draws > 0, s_present_this_frame,
            s_cap.wall_ms ? (u64)(perf_now() * 1000.0) : 0, &index);
        if (reason) rsx_capture_frame(fi, s_dbg_last_draws, index, reason, s_present_this_frame,
                                      s_cap_backbuffer_only && reason == RSX_CAPTURE_SCHEDULED);
      } }
    if (phase_on()) s_phase.post += perf_now() - ph_post;
    double ph_present = phase_on() ? perf_now() : 0.0;
    /* Presented frames since the last title refresh. Only a Present counts. */
    static u64 s_tframes = 0;

    /* Present */
    rsx_chain_mark(&s_chain);
    if (s_present_this_frame) {
        gpu_scale_present_wait();
        rsx_chain_span(&s_chain, &s_chain.row.present_wait_ms);
        if (!s_d3d.headless) {
            rsx_chain_mark(&s_chain);
            UINT sync_interval = 1;
            UINT present_flags = 0;
            HRESULT present_hr = rsx_present_params(
                s_d3d.swap_chain, s_d3d.vsync, s_d3d.swap_chain_flags,
                &sync_interval, &present_flags);
            if (SUCCEEDED(present_hr)) {
                present_hr = s_d3d.swap_chain->lpVtbl->Present(
                    s_d3d.swap_chain, sync_interval, present_flags);
            }
            rsx_chain_span(&s_chain, &s_chain.row.present_ms);
            if (FAILED(present_hr)) {
                fprintf(stderr, "[D3D12] Present failed: 0x%08X\n", (unsigned)present_hr);
                abort();
            }
        }
        rsx_chain_mark(&s_chain);
        rsx_record_batch_presented(&s_record_batch);
        gpu_scale_presented(fi);
        /* FPS_STATS=1: stamp AFTER the (vsync-blocking) Present so the frame
         * delta measures the real on-screen cadence, not submit time. */
        rsx_fps_stats_on_present();
        rsx_chain_span(&s_chain, &s_chain.row.stamp_after_present_ms);
        vc_frame();
#ifdef RSX_PRESENT_PROBE_H
        rsx_present_probe_after_present();
#endif
        if (phase_on()) s_phase.presents++;
        s_tframes++;
    }
    if (phase_on()) s_phase.present = perf_now() - ph_present;
    double ph_next = phase_on() ? perf_now() : 0.0;

    move_to_next_frame(s_present_this_frame);
    if (phase_on()) s_phase.next = perf_now() - ph_next;

    s_d3d.frame_count++;

    /* RPCS3-style titlebar stats, refreshed once a second: presented FPS,
     * draw count of the last frame, and the backbuffer size. render_frame also
     * runs for batches that do not present (capacity drains, CPU-read submits,
     * offscreen batches), so FPS counts only real Presents; "batches" is the
     * render_frame rate. */
    {
        static ULONGLONG s_tt0 = 0;
        static u64 s_tframes = 0, s_tbatches = 0;
        s_tbatches++;
        if (s_present_this_frame) s_tframes++;
        ULONGLONG tnow = GetTickCount64();
        if (s_tt0 == 0) s_tt0 = tnow;
        if (tnow - s_tt0 >= 1000 && s_d3d.hwnd) {
            extern char g_rsx_title_base[128];
            char tb[256];
            snprintf(tb, sizeof(tb), "%s | FPS: %.2f | batches: %.1f | draws: %u | %ux%u",
                     g_rsx_title_base,
                     s_tframes * 1000.0 / (double)(tnow - s_tt0),
                     s_tbatches * 1000.0 / (double)(tnow - s_tt0),
                     s_dbg_last_draws, s_d3d.width, s_d3d.height);
            SetWindowTextA(s_d3d.hwnd, tb);
            s_tframes = 0; s_tbatches = 0;
            s_tt0 = tnow;
        }
    }
    if (phase_on()) {
        double now = perf_now();
        s_phase.total = now - ph0;
        s_phase.srv_views = s_srv_created; s_phase.srv_reuse = s_srv_tables_reused;
        s_phase.pso_binds = s_pso_binds;
        s_phase.srv_binds = s_srv_binds;
        if (!s_phase_csv_checked) {
            s_phase_csv_checked = 1;
            const char* path = rsx_env_once("RSX_PHASE_CSV");
            if (path && *path) {
                s_phase_csv = fopen(path, "w");
                if (s_phase_csv) {
                    setvbuf(s_phase_csv, NULL, _IOFBF, 16384);
                    fprintf(s_phase_csv, "frame,tid,t_ms,presented,gap_ms,drain_ms,prep_ms,replay_ms,"
                        "composite_ms,post_ms,present_ms,next_ms,total_ms,srv_ms,pso_ms,"
                        "ops,draws,small_draws,srv_views,srv_reuse,pso_binds,pso_calls,srv_binds,"
                        "gpu_valid,gpu_frame,gpu_ms,gpu_small_ms,gpu_other_ms\n");
                } else fprintf(stderr, "[RSXPHASE] Cannot open phase CSV: %s\n", path);
            }
        }
        if (s_phase_csv) {
            fprintf(s_phase_csv, "%llu,%lu,%.3f,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,"
                "%.3f,%.3f,%.3f,%.3f,%.3f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
                "%d,%llu,%.3f,%.3f,%.3f\n",
                (unsigned long long)(s_d3d.frame_count - 1), GetCurrentThreadId(), now * 1000.0,
                (unsigned long long)s_phase.presents, s_phase.gap * 1000, s_phase.drain * 1000,
                s_phase.prep * 1000, s_phase.replay * 1000, s_phase.composite * 1000,
                s_phase.post * 1000, s_phase.present * 1000, s_phase.next * 1000,
                s_phase.total * 1000, s_phase.srv * 1000, s_phase.pso * 1000,
                (unsigned long long)s_phase.ops, (unsigned long long)s_phase.draws,
                (unsigned long long)s_phase.small_draws, (unsigned long long)s_phase.srv_views,
                (unsigned long long)s_phase.srv_reuse, (unsigned long long)s_phase.pso_binds,
                (unsigned long long)s_phase.pso_calls, (unsigned long long)s_phase.srv_binds,
                s_phase_gpu_valid, (unsigned long long)s_phase_gpu_result_frame,
                s_phase_gpu_ms, s_phase_gpu_small_ms, s_phase_gpu_other_ms);
        }
        rsx_chain_batch_end(&s_chain, (unsigned long long)(s_d3d.frame_count - 1), GetCurrentThreadId(),
                            now, s_present_this_frame);
        if (pass_profile_on()) pass_batch_write(now);
        /* Retained frames start after the previous chain report is written. */
        if (s_chain.collect && s_chain.frames && pass_profile_on())
            s_pass_capture_t0 = s_chain.callback_end;
        #define PH_ADD(k) s_phase_sum.k += s_phase.k
        PH_ADD(gap); PH_ADD(drain); PH_ADD(prep); PH_ADD(replay); PH_ADD(pso);
        PH_ADD(srv); PH_ADD(composite); PH_ADD(post); PH_ADD(present); PH_ADD(next);
        PH_ADD(total); PH_ADD(frames); PH_ADD(presents); PH_ADD(ops); PH_ADD(draws);
        PH_ADD(small_draws); PH_ADD(srv_views); PH_ADD(srv_reuse); PH_ADD(pso_binds);
        PH_ADD(pso_calls); PH_ADD(srv_binds);
        #undef PH_ADD
        if (!s_phase_report_start) s_phase_report_start = now;
        if (now - s_phase_report_start >= 1.0) {
            double ms = 1000.0 / (double)s_phase_sum.frames;
            double gms = s_phase_sum.gpu_frames ? 1000.0 / (double)s_phase_sum.gpu_frames : 0;
            fprintf(stderr, "[RSXPHASE] tid=%lu frames=%llu presents=%llu"
                " ms/frame gap=%.3f drain=%.3f prep=%.3f replay=%.3f"
                " composite=%.3f post=%.3f present=%.3f next=%.3f total=%.3f"
                " nested_srv=%.3f nested_pso=%.3f gpu=%.3f gpu_small=%.3f gpu_other=%.3f"
                " gpu_frames=%llu ops=%llu draws=%llu small=%llu srv_views=%llu"
                " srv_reuse=%llu pso_binds=%llu pso_calls=%llu srv_binds=%llu\n",
                GetCurrentThreadId(), (unsigned long long)s_phase_sum.frames,
                (unsigned long long)s_phase_sum.presents, s_phase_sum.gap * ms,
                s_phase_sum.drain * ms, s_phase_sum.prep * ms, s_phase_sum.replay * ms,
                s_phase_sum.composite * ms, s_phase_sum.post * ms, s_phase_sum.present * ms,
                s_phase_sum.next * ms, s_phase_sum.total * ms, s_phase_sum.srv * ms,
                s_phase_sum.pso * ms, s_phase_sum.gpu * gms, s_phase_sum.gpu_small * gms,
                s_phase_sum.gpu_other * gms, (unsigned long long)s_phase_sum.gpu_frames,
                (unsigned long long)s_phase_sum.ops, (unsigned long long)s_phase_sum.draws,
                (unsigned long long)s_phase_sum.small_draws, (unsigned long long)s_phase_sum.srv_views,
                (unsigned long long)s_phase_sum.srv_reuse, (unsigned long long)s_phase_sum.pso_binds,
                (unsigned long long)s_phase_sum.pso_calls, (unsigned long long)s_phase_sum.srv_binds);
            if (pass_profile_on()) pass_report(ms);
            memset(&s_phase_sum, 0, sizeof s_phase_sum);
            s_phase_report_start = now;
        }
        s_phase_last_end = now;
    }
    cpu_surface_batch_submitted();
    cpu_surface_eager_submitted();
    cpu_surface_prefetch_refresh();
    cpu_surface_frame_complete();
    rsx_deform_batch_end();
    if (perf_on()) perf_batch_finish(_rf0);
    rsx_retire_stats_frame_end();
}

/* ---------------------------------------------------------------------------
 * RSX backend callbacks
 * -----------------------------------------------------------------------*/

static int d3d12_init(void* ud, u32 width, u32 height)
{
    (void)ud;
    printf("[D3D12] Backend init(%ux%u)\n", width, height);
    return 0;
}

static void d3d12_shutdown(void* ud)
{
    (void)ud;
    printf("[D3D12] Backend shutdown\n");
}

static void d3d12_begin_frame(void* ud)
{
    (void)ud;
}

static void d3d12_end_frame(void* ud)
{
    (void)ud;
}

static u32 s_dbg_clears_since_present = 0;   /* CELLMARK_BLINKDBG */
static u32 s_clear_presents = 0;   /* presents issued at clear (frame boundary) */

/* FRAME_BUDGET=1: how much geometry a guest frame actually asks for, versus
 * what the per-frame vertex buffer can hold. A frame that overflows is silently
 * truncated -- the tail of the scene never renders -- which reads as "the object
 * is missing" rather than "the batch is too small". */

static int blink_dbg(void)
{
    static int v = -1;
    if (v < 0) v = getenv("CELLMARK_BLINKDBG") ? 1 : 0;
    return v;
}

/* A timeout must never make upload slots safe to reuse. */
static void record_batch_retire(void)
{
    if (batch_ring_on()) return;   /* batch_ring_begin waits for the batch whose slots are taken */
    u32 fi = s_d3d.frame_index;
    wait_for_gpu_required();
    HRESULT removed = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
    u64 completed = s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence);
    if (removed != S_OK || completed == UINT64_MAX || completed < s_d3d.fence_values[fi]) {
        fprintf(stderr, "[D3D12] Record capacity GPU retirement failed: 0x%08X\n", (unsigned)removed);
        abort();
    }
    vc_gpu_retired();
}
/* RSX_DRAIN_OVERLAP skips the post-drain GPU wait, so the next batch is
 * recorded while this one runs -- as the batch after a present already is.
 * At most one batch stays in flight: the per-draw upload streams alternate
 * parity halves at every render_frame, and the next drain (and render_frame's
 * own leading retirement) retires this batch before the allocator, SRV windows
 * or tables are reused. On by default. RSX_DRAIN_OVERLAP=0 keeps the drain
 * fully serialized: the selector is off only for the exact value 0. */
static int drain_overlap(void)
{
    const char* value = rsx_env_once("RSX_DRAIN_OVERLAP");
    return !(value && value[0] == '0' && !value[1]);
}
/* RSX_SUBMIT_DRAWS=<n> (opt-in, 16..MAX_DRAWS decimal; unset = off; anything
 * else is reported once and leaves the cap off): submit
 * the batch at the first draw boundary at which it holds n or more draws,
 * through the capacity-drain path. A CPU read waits for the batch that
 * writes its surface to be recorded and submitted; with smaller batches more
 * of the frame is submitted earlier and less is left to record when the read
 * arrives. Reads stay coherent: nothing is served before its write retires.
 * Each extra batch costs one render_frame and one GPU retirement. */
static u32 submit_draws_cap(void)
{
    static int parsed;
    static u32 cap;
    if (parsed) return cap;
    parsed = 1;
    const char* value = rsx_env_once("RSX_SUBMIT_DRAWS");
    if (!value) return 0;
    u32 n = 0; const char* p = value;
    while (*p >= '0' && *p <= '9' && n <= MAX_DRAWS) n = n * 10 + (u32)(*p++ - '0');
    if (p == value || *p || n < 16 || n > MAX_DRAWS) {
        fprintf(stderr, "[D3D12] RSX_SUBMIT_DRAWS must be a decimal 16..%u, got '%s'; the cap is off\n", (unsigned)MAX_DRAWS, value);
        return 0;
    }
    fprintf(stderr, "[D3D12] RSX_SUBMIT_DRAWS=%u: submit at the first draw boundary with %u or more draws\n", n, n);
    cap = n;
    return cap;
}
static void submit_record_capacity(void* context, int present)
{
    (void)context;
    if (present) abort();
    /* RSX_NO_BATCH_RETIRE=1: with RSX_DRAIN_OVERLAP=1 the next drain and the
     * leading retirement of render_frame retire the batch before its slots
     * are reused. */
    if(s_rsx_flip_no_batch_retire.on&&drain_overlap())s_rsx_flip_no_batch_retire.ran++;
    else { if(s_rsx_flip_no_batch_retire.on)s_rsx_flip_no_batch_retire.fell_back++; record_batch_retire(); }
    int saved = s_present_this_frame;
    s_present_this_frame = 0;
    render_frame();
    if (!drain_overlap()) record_batch_retire();
    s_present_this_frame = saved;
}
/* rsx_record_batch_room callback: the record array is full. */
static void submit_record_capacity_full(void* context, int present)
{
    rsx_retire_stats_submit(RSX_RETIRE_CAP);
    submit_record_capacity(context, present);
}
/* A queued CPU read needs a recorded, unsubmitted write, or a listed eager
 * surface was written: submit the batch now (same path as a capacity drain)
 * so the read is served at its completion. RSX_RETIRE_STATS=1 attributes the
 * submission to the reason that asked. The checks keep their order and their
 * side effects: the eager check runs only when no read asked. */
static void cpu_surface_flush_recorded(int at_pump)
{
    int reason = 0;
    if (cpu_surface_flush_wanted(at_pump)) reason = RSX_RETIRE_READ;
    else if (cpu_surface_eager_wanted(at_pump)) reason = RSX_RETIRE_EAGER;
    if (reason && s_d3d.initialized && s_d3d.draw_count) {
        rsx_retire_stats_submit(reason);
        submit_record_capacity(NULL, 0);
    }
}
static void ensure_draw_record_capacity(void)
{
    /* The joined draws of the native pass (issue 333) hold the slots at the
     * top of the constant bank: the records stop below them. */
    const u32 record_limit = MAX_DRAWS - s_join_slots;
    cpu_surface_flush_recorded(0);
    {
        u32 cap = submit_draws_cap();
        if (cap && s_d3d.initialized && s_d3d.draw_count >= cap) {
            rsx_retire_stats_submit(RSX_RETIRE_SUBMITCAP);
            submit_record_capacity(NULL, 0);
        }
    }
    if (!rsx_record_batch_room(&s_d3d.draw_count, record_limit, NULL, submit_record_capacity_full)) {
        fprintf(stderr, "[D3D12] Record capacity drain failed (count=%u)\n", s_d3d.draw_count);
        abort();
    }
}

static void d3d12_present(void* ud, u32 buffer_id)
{
    (void)ud;
    (void)buffer_id;

    if (blink_dbg())
        printf("[PRESENT] draws=%u clears_since_last=%u\n",
               s_d3d.draw_count, s_dbg_clears_since_present);
    s_dbg_clears_since_present = 0;

    /* An accumulated batch with draws but NONE targeting a display buffer is
     * offscreen pass work only (demosaic flips once per effect pass): showing
     * it would strobe the bare backbuffer clear. Keep accumulating -- the
     * composite draw that targets the display presents the whole chain, in
     * order, in one command list. Empty batches still present (boot/idle). */
    int flip_has_display = (s_d3d.draw_count == 0) || s_record_batch.display_written;
    for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++)
        if (!s_d3d.draws[_i].is_clear && s_d3d.draws[_i].rt_off == 0) {
            flip_has_display = 1;
            break;
        }

    if (s_d3d.initialized && flip_has_display) {
        rsx_retire_stats_submit(RSX_RETIRE_PRESENT);
        render_frame();
    }

    /* FPS tracking */
    ULONGLONG now = GetTickCount64();
    if (now - s_d3d.last_fps_time >= 1000) {
        s_d3d.fps = (u32)s_d3d.frame_count; /* rough estimate */
        s_d3d.last_fps_time = now;
        s_d3d.frame_count = 0;
    }
}

static void record_surface_clear(u32 rt, u32 width, u32 height, const u32 mrt[3],
    const float color[4], u32 flags, float depth, u8 stencil)
{
    ensure_draw_record_capacity();
    D3D12DrawRecord* dr = &s_d3d.draws[s_d3d.draw_count++];
    memset(dr, 0, sizeof(*dr));
    dr->is_vp = 1;
    dr->is_clear = 1;
    dr->tex_slot = -1;
    dr->rt_off = rt;
    memcpy(dr->rt_mrt, mrt, sizeof(dr->rt_mrt));
    dr->rt_w = width;
    dr->rt_h = height;
    dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
    dr->zeta_off = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_zeta_offset : 0;
    cpu_surface_capture(dr);
    memcpy(dr->cc, color, sizeof(dr->cc));
    dr->clear_flags = flags & 3u;
    dr->clear_z = depth;
    dr->clear_s = stencil;
    rsx_deform_capture(dr, 0, 0, 0, 0, 0);
    if (pass_profile_on()) pass_capture_end(0);
}

static void d3d12_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud;

    /* Convert RSX ARGB u32 to float[4] RGBA */
    float cc[4];
    cc[0] = ((color >> 16) & 0xFF) / 255.0f; /* R */
    cc[1] = ((color >> 8) & 0xFF) / 255.0f;  /* G */
    cc[2] = (color & 0xFF) / 255.0f;          /* B */
    cc[3] = ((color >> 24) & 0xFF) / 255.0f;  /* A */
    /* CLEAR_RGB=r,g,b: override the guest clear colour. Black holes (geometry
     * that never rasterized) and black pixels a shader really wrote look
     * identical against a black clear; this separates them in one run. */
    { static int _cinit = 0; static float _co[3]; static int _con = 0;
      if (!_cinit) { _cinit = 1; const char* e = getenv("CLEAR_RGB");
          if (e && sscanf(e, "%f,%f,%f", &_co[0], &_co[1], &_co[2]) == 3) _con = 1; }
      if (_con) { cc[0] = _co[0]; cc[1] = _co[1]; cc[2] = _co[2]; } }

    u32 rt_w = 0, rt_h = 0, mrt[3] = {0, 0, 0};
    u32 rt = current_rt_off(&rt_w, &rt_h, mrt);

    /* An OFFSCREEN clear is just an ordered op in the current frame's pass
     * chain (demosaic clears each effect pass's surface) -- record it, don't
     * touch the frame boundary. */
    if (rt != 0) {
        record_surface_clear(rt, rt_w, rt_h, mrt, cc, flags, depth, stencil);
        return;
    }

    memcpy(s_d3d.clear_color, cc, sizeof(cc));
    /* Frame-start clear honors the guest's Z/S payload instead of always
     * wiping depth to 1.0: a title clearing Z low with a GREATER func
     * depended on it. */
    s_d3d.clear_depth   = (flags & 1u) ? depth : 1.0f;
    s_d3d.clear_stencil = (flags & 2u) ? stencil : 0;

    /* A DISPLAY clear marks the start of a new visible frame. If a completed
     * frame is still accumulated (the drain gulped across a frame boundary --
     * guaranteed at the FIFO ring wrap, where rest-of-frame-N + clear-N+1
     * arrive in one batch), PRESENT it now instead of discarding it. Only a
     * batch that actually contains DISPLAY draws is a completed frame: a
     * batch of offscreen pass work (render-to-texture) must keep accumulating
     * until its composite draw arrives, or the screen strobes intermediates. */
    int have_display_draws = 0;
    for (u32 i = 0; i < s_d3d.draw_count && i < MAX_DRAWS; i++)
        if (!s_d3d.draws[i].is_clear && s_d3d.draws[i].rt_off == 0) {
            have_display_draws = 1;
            break;
        }
    if (!have_display_draws)
        goto record_display_clear;

    /* A title that DOUBLE-BUFFERS the display (DeferredShading clears both
     * 0x0 and 0x440000 per frame, plus a HUD pass) issues several display
     * clears per real frame -- treating each as a boundary presented the
     * 1-2-draw intermediates, strobing black between the full 146-draw
     * frames. Anchor the boundary to the FLIP instead: only present once a
     * cellGcmSetFlip has landed since the last present. Titles that flip once
     * per frame (wave/cellmark/gcmcube) are unaffected -- their single
     * display clear still follows their single flip. Fall back to the old
     * clear-only heuristic for titles that never flip (fc stays 0). */
    static u32 s_frame_draws_max = 0;   /* running max frame size (typical full frame) */
    if (s_d3d.draw_count > s_frame_draws_max) s_frame_draws_max = s_d3d.draw_count;
    {
        extern unsigned cellGcm_flip_request_count(void);
        static unsigned s_last_present_flip = 0;
        unsigned fc = cellGcm_flip_request_count();
        if (fc != 0) {
            if (fc == s_last_present_flip)
                goto record_display_clear;
            /* A double-buffered title issues several display clears per flip
             * (DeferredShading: clear back-buffer, HUD pass, ...). They can
             * arrive in either order, so a small batch here may be an
             * intermediate that precedes the full frame's clear. Don't present
             * (or consume the flip) until the batch is a substantial fraction
             * of a full frame -- keep accumulating so the complete frame lands
             * in one present. Gauged against the running MAX frame size (not
             * the last, which a leaked tiny batch would poison), so it
             * self-scales per title with no fixed threshold. */
            if (s_frame_draws_max > 16 && s_d3d.draw_count < s_frame_draws_max / 4)
                goto record_display_clear;
            s_last_present_flip = fc;
        }
    }

    /* RSX_ACCUM_FRAME=1: never present at a clear boundary, so every draw in a
     * guest frame accumulates into one image. A title that clears several times
     * per frame (render-to-texture passes) otherwise gets presented mid-scene,
     * and each captured frame holds only a slice of the geometry -- the floor in
     * one, a wall in the next -- which makes a single model impossible to see. */
    { static int accum = -1;
      if (accum < 0) { const char* e = getenv("RSX_ACCUM_FRAME"); accum = e ? atoi(e) : 0; }
      if (accum) goto record_display_clear; }
    if (s_d3d.initialized) {
        if (blink_dbg())
            printf("[CLEAR] presenting %u accumulated draws at frame boundary\n",
                   s_d3d.draw_count);
        rsx_retire_stats_submit(RSX_RETIRE_FRAME_END);
        render_frame();
        s_clear_presents++;
    }
    s_dbg_clears_since_present++;
    s_d3d.draw_count   = 0;
    s_d3d.vb_offset    = 0;
    s_d3d.vp_vb_offset = 0;
    record_display_clear:
    record_surface_clear(0, rt_w, rt_h, mrt, cc, flags, depth, stencil);
}

static void d3d12_set_render_target(void* ud, const rsx_state* state)
{
    (void)ud;
    s_d3d.current_rsx_state = state;
    /* Log only the first few; set_render_target is called every frame and
     * floods the log otherwise. */
    static int s_count = 0;
    if (s_count < 5) {
        printf("[D3D12] set_render_target(%ux%u)\n",
               state->surface_clip_w, state->surface_clip_h);
        s_count++;
    }
}

static void d3d12_set_viewport(void* ud, const rsx_state* state)
{
    (void)ud;
    /* TODO: update D3D12 viewport from RSX state */
    (void)state;
}

/* Our host vertex layout for the fallback path: position (xyz) + color (rgba)
 * + texcoord (uv), 36 bytes. (The real VP path feeds raw float4 attrib0.) */
typedef struct { float x, y, z; float r, g, b, a; float u, v; } BasicVertex;


/* Read one RSX vertex (by absolute vertex index) from guest memory into our
 * host layout. Position is attrib 0 (float3+), color is attrib 3 (ubyte4 or
 * float4); missing attribs default to opaque white. RSX stores each 32-bit
 * component big-endian, so every lane is byte-swapped. */
static void read_rsx_vertex(const rsx_state* state, u32 vindex, BasicVertex* out)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);

    out->x = out->y = out->z = 0.0f;
    out->r = out->g = out->b = out->a = 1.0f;
    out->u = out->v = 0.0f;
    if (!state || !vm_base) return;

    const rsx_vertex_attrib* pos = &state->vertex_attribs[0];
    if (pos->enabled && pos->type == 2 /* float */ && pos->size >= 2) {
        u8* src = vm_base + cellGcmResolveOffset(pos->offset + vindex * pos->stride);
        out->x = rsx_rd_bef(src);
        out->y = rsx_rd_bef(src + 4);
        if (pos->size >= 3) out->z = rsx_rd_bef(src + 8);

        /* dbgfont (and similar 2D overlays) store screen positions biased far
         * outside clip space; their vertex program folds them back to clip
         * space using transform constants we don't execute. When a position is
         * well outside NDC, recover the fractional part as a normalized [0,1]
         * screen coord and map it to NDC (screen Y-down -> clip Y-up). In this
         * layout the attribute is [posX, posY, U, V] (size 4), so the last two
         * components are the atlas texcoords, not depth.
         * TODO: execute the real vertex-program / RSX viewport transform so
         * this is not needed. */
        if (out->x > 2.0f || out->x < -2.0f || out->y > 2.0f || out->y < -2.0f) {
            float sx = out->x - floorf(out->x);
            float sy = out->y - floorf(out->y);
            out->x = sx * 2.0f - 1.0f;
            out->y = 1.0f - sy * 2.0f;
            out->z = 0.0f;
            if (pos->size >= 4) {
                out->u = rsx_rd_bef(src + 8);   /* U */
                out->v = rsx_rd_bef(src + 12);  /* V */
            }
        }
    }

    const rsx_vertex_attrib* col = &state->vertex_attribs[3];
    if (col->enabled && col->size >= 3) {
        u8* src = vm_base + cellGcmResolveOffset(col->offset + vindex * col->stride);
        if (col->type == 4 /* ubyte */) {
            out->r = src[0] / 255.0f;
            out->g = src[1] / 255.0f;
            out->b = src[2] / 255.0f;
            out->a = (col->size >= 4) ? src[3] / 255.0f : 1.0f;
        } else if (col->type == 2 /* float */) {
            u32 fr, fg, fb, fa;
            memcpy(&fr, src,     4); fr = ((fr>>24)&0xFF)|((fr>>8)&0xFF00)|((fr<<8)&0xFF0000)|((fr<<24)&0xFF000000);
            memcpy(&fg, src + 4, 4); fg = ((fg>>24)&0xFF)|((fg>>8)&0xFF00)|((fg<<8)&0xFF0000)|((fg<<24)&0xFF000000);
            memcpy(&fb, src + 8, 4); fb = ((fb>>24)&0xFF)|((fb>>8)&0xFF00)|((fb<<8)&0xFF0000)|((fb<<24)&0xFF000000);
            memcpy(&out->r, &fr, 4); memcpy(&out->g, &fg, 4); memcpy(&out->b, &fb, 4);
            if (col->size >= 4) {
                memcpy(&fa, src + 12, 4); fa = ((fa>>24)&0xFF)|((fa>>8)&0xFF00)|((fa<<8)&0xFF0000)|((fa<<24)&0xFF000000);
                memcpy(&out->a, &fa, 4);
            }
        }
    }
}

/* Upload `count` sequential vertices [first, first+count). Returns the count
 * actually written (clamped to the remaining per-frame buffer). */
static u32 upload_vertices_from_rsx(u32 first, u32 count)
{
    batch_ring_settle();   /* one buffer for all batches */
    BasicVertex* verts = (BasicVertex*)((u8*)s_d3d.vb_mapped + s_d3d.vb_offset);
    u32 max_verts = (MAX_VERTICES * VERTEX_STRIDE - s_d3d.vb_offset) / sizeof(BasicVertex);
    if (count > max_verts) count = max_verts;
    const rsx_state* state = s_d3d.current_rsx_state;
    for (u32 i = 0; i < count; i++)
        read_rsx_vertex(state, first + i, &verts[i]);
    s_d3d.vb_offset += count * sizeof(BasicVertex);
    return count;
}

/* Upload RSX QUADS (prim 8) as a triangle list: each 4-vertex quad v0..v3
 * (perimeter winding) splits into triangles (v0,v1,v2) and (v0,v2,v3).
 * D3D12 has no quad topology, so this expansion is how quads render at all.
 * Returns the number of triangle-list vertices emitted (6 per quad). */
static u32 upload_quads_from_rsx(u32 first, u32 count)
{
    const rsx_state* state = s_d3d.current_rsx_state;
    batch_ring_settle();
    u32 quads = count / 4;
    u32 max_verts = (MAX_VERTICES * VERTEX_STRIDE - s_d3d.vb_offset) / sizeof(BasicVertex);
    if (quads * 6 > max_verts) quads = max_verts / 6;
    BasicVertex* verts = (BasicVertex*)((u8*)s_d3d.vb_mapped + s_d3d.vb_offset);
    u32 o = 0;
    for (u32 q = 0; q < quads; q++) {
        BasicVertex c[4];
        for (u32 k = 0; k < 4; k++)
            read_rsx_vertex(state, first + q * 4 + k, &c[k]);
        verts[o++] = c[0]; verts[o++] = c[1]; verts[o++] = c[2];
        verts[o++] = c[0]; verts[o++] = c[2]; verts[o++] = c[3];
    }
    s_d3d.vb_offset += o * sizeof(BasicVertex);
    return o;
}

/* Upload RSX QUADS as raw float4 attrib0 (byte-swapped) into vp_vb, expanded
 * to a triangle list (6 verts/quad). The decompiled vertex shader does the
 * transform. Returns emitted vertex count. */
/* Generic VP vertex: all 16 RSX vertex attributes, each converted to a float4
 * slot -- 256 bytes/vertex, input layout ATTRi @ i*16. Apps place attributes at
 * arbitrary indices (tiny3d: pos=a0 colour=a3 tex=a8; SDK gcm samples: pos=a0
 * colour=a1 tex=a2; dbgfont: a0..a2), so a hardcoded pos+colour pair can't
 * cover them: every enabled attrib is fetched from guest memory and converted
 * by its RSX type; disabled slots read (0,0,0,1). */
typedef rsx_vertex_value VPSlot;


/* RSX_VERTEX_PROFILE=1: print vertex fetch and upload copy counts once per
 * frame, then clear them. The default path does not read the clock. */
static int s_vertex_profile_enabled;
static struct {
    u64 fetches, fetch_bytes;
    double fetch_seconds;
    u64 draws, repeats, cache_hits, cache_misses;
    u64 direct_bytes, copy_bytes;
    double copy_seconds;
} s_vertex_profile;

static void rsx_vertex_profile_finish(void)
{
    static int initialized;
    if (!initialized) {
        const char* option = getenv("RSX_VERTEX_PROFILE");
        s_vertex_profile_enabled = option && !strcmp(option, "1");
        initialized = 1;
        return;
    }
    if (!s_vertex_profile_enabled) return;
    fprintf(stderr, "[VTXPROFILE] fetches=%llu fetch_bytes=%llu fetch_ms=%.3f "
                    "draws=%llu repeats=%llu hits=%llu misses=%llu direct_bytes=%llu "
                    "copy_bytes=%llu copy_ms=%.3f\n",
            (unsigned long long)s_vertex_profile.fetches,
            (unsigned long long)s_vertex_profile.fetch_bytes,
            s_vertex_profile.fetch_seconds * 1000.0,
            (unsigned long long)s_vertex_profile.draws,
            (unsigned long long)s_vertex_profile.repeats,
            (unsigned long long)s_vertex_profile.cache_hits,
            (unsigned long long)s_vertex_profile.cache_misses,
            (unsigned long long)s_vertex_profile.direct_bytes,
            (unsigned long long)s_vertex_profile.copy_bytes,
            s_vertex_profile.copy_seconds * 1000.0);
    memset(&s_vertex_profile, 0, sizeof s_vertex_profile);
}

void rsx_vtx_pos_dbg(const rsx_state* state, const float* v, u32 n);

/* VTX_POS=<N>: read once. Without it (N unset or 0) the position printer is
 * never called, so the default path pays one test per fetched vertex. */
static int vtx_pos_cap(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("VTX_POS"); v = e ? atoi(e) : 0; }
    return v;
}

/* Fill all 16 attribute slots for one vertex. The per-attribute work lives in
 * rsx_vertex_fetch.c so the Metal and null backends read guest vertices the
 * same way this one does, rather than each porting the logic again. */
static void read_vp_vertex(const rsx_state* state,
                           const rsx_vertex_fetch_batch* batch,
                           u32 vi, VPSlot* out16)
{
    if (s_vertex_profile_enabled) {
        ++s_vertex_profile.fetches;
        s_vertex_profile.fetch_bytes += sizeof(out16[0]) * 16;
    }
    const double started = s_vertex_profile_enabled ? perf_now() : 0.0;
    if (batch->count <= 8)
        rsx_fetch_vertex_prepared(batch, vi, out16);
    else
        for (int i = 0; i < 16; i++)
            rsx_fetch_attrib(state, i, vi, out16[i].v);
    if (s_vertex_profile_enabled)
        s_vertex_profile.fetch_seconds += perf_now() - started;
    if (vtx_pos_cap() > 0) {
        const rsx_vertex_attrib* a = &state->vertex_attribs[0];
        u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
        rsx_vtx_pos_dbg(state, out16[0].v, n);
    }
}

/* Fetch guest vertex vi as the current layout stores it: only its carried
 * slots, in slot order (s_vp_layout.stride bytes at dst). A compact layout
 * reads the carried attributes alone, without filling all sixteen slots. */
static void read_vp_vertex_packed(const rsx_state* state,
                                  const rsx_vertex_fetch_batch* batch,
                                  u32 vi, VPSlot* dst)
{
    if (s_vp_layout.count == 16) {
        read_vp_vertex(state, batch, vi, dst);
        return;
    }
    rsx_fetch_vertex_slots(batch, vi, s_vp_layout.slot, s_vp_layout.index_of,
                           s_vp_layout.count, dst);
}

/* Fetch guest vertex vi and store it as vertex `index` of an upload starting
 * at out, carrying only the current layout's slots (s_vp_layout). */
static void vp_put_vertex(const rsx_state* state, const rsx_vertex_fetch_batch* batch,
                          u32 vi, VPSlot* out, u32 index)
{
    VPSlot* dst = (VPSlot*)rsx_vp_layout_at(&s_vp_layout, out, index);
    if (s_vp_layout.count == 16) {
        read_vp_vertex(state, batch, vi, dst);
        return;
    }
    VPSlot packed[16];
    read_vp_vertex_packed(state, batch, vi, packed);
    rsx_vp_layout_copy(&s_vp_layout, dst, packed);
}

/* VTX_POS=<N>: print the first N fetched positions. A guest vertex array that
 * resolves to the wrong memory reads as garbage/denormals, and that is
 * indistinguishable from "the shader is wrong" without seeing the input. Only
 * read_vp_vertex calls this, after the vtx_pos_cap() test. */
void rsx_vtx_pos_dbg(const rsx_state* state, const float* v, u32 n)
{
    static int seen = 0;
    if (seen >= vtx_pos_cap()) return;
    seen++;
    const rsx_vertex_attrib* a = &state->vertex_attribs[0];
    fprintf(stderr, "[VTXPOS] a0 off=0x%X stride=%u size=%u type=%u -> (%g, %g, %g, %g)\n",
            a->offset, a->stride, a->size, a->type,
            v[0], v[1], v[2], v[3]);   /* all four: masking by `size` hid whether w survived */
}

static void vp_attrs_dbg(const rsx_state* state)
{
    if (!rsx_env_once("VP_ATTRS")) return;
    /* VP_ATTRS_FP=<hex shader_program>: dump only the draws that use one
     * fragment program. Without it the first six draws are whatever the frame
     * happens to start with, which is never the mesh being investigated. */
    { static const char* e = (const char*)1; static u32 want = 0;
      if (e == (const char*)1) { e = getenv("VP_ATTRS_FP");
          want = e ? (u32)strtoul(e, NULL, 0) : 0; }
      if (want && (!state || state->shader_program != want)) return; }
    /* Dedupe by the set of enabled attributes rather than printing the first
     * few draws: one fragment program can be used by meshes with different
     * vertex layouts, and a mesh missing an attribute takes the constant
     * register instead -- which is exactly the case worth seeing. */
    { u32 mask = 0;
      for (int i = 0; i < 16; i++) if (state->vertex_attribs[i].enabled) mask |= 1u << i;
      static u32 seen[16]; static int ns = 0;
      for (int i = 0; i < ns; i++) if (seen[i] == mask) return;
      if (ns >= 16) return;
      seen[ns++] = mask; }
    fprintf(stderr, "[VPATTR] --- fp=0x%X ---%c", state->shader_program, 10);
    fprintf(stderr, "[VPATTR] divider_op=0x%08X\n", state->frequency_divider_op);
    for (int i = 0; i < 16; i++) {
        const rsx_vertex_attrib* a = &state->vertex_attribs[i];
        if (a->enabled) fprintf(stderr, "[VPATTR] a%d off=0x%X stride=%u size=%u type=%u freq=%u fmt=0x%08X\n",
                                i, a->offset, a->stride, a->size, a->type, a->frequency, a->format);
    }
    /* VP_ATTRS_DUMP=<attr>:<n>: read n entries of that attribute straight out of
     * guest memory. Answers "did the guest write these values, or did our fetch
     * mangle them" without inferring it from the rendered image. */
    { const char* e = rsx_env_once("VP_ATTRS_DUMP"); if (!e) return;
      int ai = 0, cnt = 8; sscanf(e, "%d:%d", &ai, &cnt);
      const rsx_vertex_attrib* a = &state->vertex_attribs[ai];
      if (!a->enabled || !a->stride) return;
      extern uint8_t* vm_base;
      extern u32 cellGcmResolveLocated(int, u32);
      u32 nbad = 0, nzero = 0;
      for (int v = 0; v < cnt; v++) {
          u32 aoff = (a->offset & 0x7FFFFFFFu) + (u32)v * a->stride;
          const u8* q = vm_base + ((a->offset & 0x80000000u)
                        ? cellGcmResolveLocated(0, aoff) : cellGcmResolveLocated(1, aoff));
          /* Also read the same offset through the OTHER context-DMA. An array
           * the guest put in main memory but whose offset we resolve as LOCAL
           * reads as untouched VRAM, i.e. all zeros -- indistinguishable from
           * "the producer never ran". */
          if (v == 0) {
              u32 la = cellGcmResolveLocated(1, aoff), ma = cellGcmResolveLocated(0, aoff);
              const u8* lp = vm_base + la; const u8* mp = vm_base + ma;
              const u8* rp = vm_base + (a->offset & 0x7FFFFFFFu);   /* raw, unresolved */
              fprintf(stderr, "[VPDUMP] a%d off=0x%X  LOCAL@0x%X=(%g,%g,%g)  MAIN@0x%X=(%g,%g,%g)"
                              "  RAW@0x%X=(%g,%g,%g)%c",
                      ai, aoff, la, rsx_rd_bef(lp), rsx_rd_bef(lp+4), rsx_rd_bef(lp+8),
                      ma, rsx_rd_bef(mp), rsx_rd_bef(mp+4), rsx_rd_bef(mp+8),
                      (a->offset & 0x7FFFFFFFu), rsx_rd_bef(rp), rsx_rd_bef(rp+4), rsx_rd_bef(rp+8), 10);
          }
          u32 nc = a->size ? a->size : 3; if (nc > 3) nc = 3;
          float f[3] = {0,0,0};
          for (u32 k = 0; k < nc; k++) f[k] = rsx_rd_bef(q + k * 4);
          if (v < 12)
              fprintf(stderr, "[VPDUMP] a%d[%d] = (%g, %g, %g)%c", ai, v, f[0], f[1], f[2], 10);
          int allz = 1; for (u32 k = 0; k < nc; k++) if (f[k] != 0.f) allz = 0;
          if (allz) nzero++;
          else if (f[2] < -0.9f && f[0] > -0.1f && f[0] < 0.1f) nbad++;
      }
      fprintf(stderr, "[VPDUMP] a%d over %d verts: %u zero, %u near (0,0,-1)%c",
              ai, cnt, nzero, nbad, 10);
      /* How many entries differ from the first? An all-identical position array
       * is a degenerate mesh: it rasterizes nothing, which looks the same as
       * "the draw never happened". */
      { float f0[3]; u32 o0 = (a->offset & 0x7FFFFFFFu);
        const u8* q0 = vm_base + ((a->offset & 0x80000000u)
                       ? cellGcmResolveLocated(0, o0) : cellGcmResolveLocated(1, o0));
        for (int k = 0; k < 3; k++) f0[k] = rsx_rd_bef(q0 + k * 4);
        u32 diff = 0;
        for (int v = 1; v < cnt; v++) {
            u32 ao = o0 + (u32)v * a->stride;
            const u8* q = vm_base + ((a->offset & 0x80000000u)
                          ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
            for (int k = 0; k < 3; k++)
                if (rsx_rd_bef(q + k * 4) != f0[k]) { diff++; break; }
        }
        fprintf(stderr, "[VPDUMP] a%d: %u/%d entries differ from entry 0 (%g,%g,%g)%c",
                ai, diff, cnt, f0[0], f0[1], f0[2], 10);
        /* Extent: an isosurface with little fluid is a speck, and a speck that
         * rasterizes nothing is correct, not a bug. */
        { float lo[3] = {1e30f,1e30f,1e30f}, hi[3] = {-1e30f,-1e30f,-1e30f};
          for (int v = 0; v < cnt; v++) {
              u32 ao = o0 + (u32)v * a->stride;
              const u8* q = vm_base + ((a->offset & 0x80000000u)
                            ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
              for (int k = 0; k < 3; k++) { float f = rsx_rd_bef(q + k * 4);
                  if (f < lo[k]) lo[k] = f; if (f > hi[k]) hi[k] = f; } }
          u32 nnan = 0, nfin = 0;
          for (int v = 0; v < cnt; v++) {
              u32 ao = o0 + (u32)v * a->stride;
              const u8* q = vm_base + ((a->offset & 0x80000000u)
                            ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
              int bad = 0;
              for (int k = 0; k < 3; k++) { float f = rsx_rd_bef(q + k * 4);
                  if (!(f == f) || f > 1e30f || f < -1e30f) bad = 1; }
              if (bad) nnan++; else nfin++;
          }
          fprintf(stderr, "[VPDUMP] a%d extent x[%g..%g] y[%g..%g] z[%g..%g]"
                          "  finite=%u nan/inf=%u%c",
                  ai, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], nfin, nnan, 10); } } }
}

static u32 upload_quads_vp(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    vp_attrs_dbg(state);
    u32 quads = count / 4;
    vp_upload_reserve((u64)quads * 6);
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    u32 o = 0;
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
    if (!rsx_env_once("VTX_DUMP")) {
        const u32 nslots = s_vp_layout.count;
        const size_t vbytes = (size_t)nslots * sizeof(rsx_vertex_value);
        rsx_vertex_fetch_plan fetch_plan;
        rsx_vertex_fetch_plan_init(&fetch_plan, state, s_vp_layout.slot, nslots);
        RSX_VPLAN_ALIGN16 rsx_vertex_value vtile[RSX_VPLAN_TILE * 16];
        RSX_VPLAN_ALIGN16 rsx_vertex_value otile[24 * 16];
        const int use_stream = (((uintptr_t)out & 15u) == 0u);
        static const u32 qidx[6] = { 0, 1, 2, 0, 2, 3 };
        for (u32 q = 0; q < quads; q += 8u) {
            const u32 qb = (quads - q < 8u) ? (quads - q) : 8u;
            rsx_fetch_vertex_plan_range(&fetch_plan, first + q * 4u, qb * 4u, nslots, vtile, 0);
            u32 ot_v = 0;
            for (u32 qi = 0; qi < qb; ++qi) {
                const rsx_vertex_value* qv = vtile + (size_t)(qi * 4u) * nslots;
                for (u32 t = 0; t < 6u; ++t) {
                    memcpy(otile + (size_t)ot_v * nslots, qv + (size_t)qidx[t] * nslots, vbytes);
                    ++ot_v;
                }
                if (ot_v == 24u) {
                    rsx_vplan_flush_slots((rsx_vertex_value*)out + (size_t)o * nslots,
                                          otile, ot_v * nslots, use_stream);
                    o += ot_v;
                    ot_v = 0;
                }
            }
            if (ot_v) {
                rsx_vplan_flush_slots((rsx_vertex_value*)out + (size_t)o * nslots,
                                      otile, ot_v * nslots, use_stream);
                o += ot_v;
            }
        }
        rsx_vplan_stream_fence(use_stream);
        s_d3d.vp_vb_offset += o * s_vp_layout.stride;
        return o;
    }
#endif
    rsx_vertex_fetch_batch fetch_batch;
    rsx_vertex_fetch_prepare(&fetch_batch, state);
    for (u32 q = 0; q < quads; q++) {
        VPSlot c[4][16];
        for (u32 k = 0; k < 4; k++)
            read_vp_vertex(state, &fetch_batch, first + q*4 + k, c[k]);
        /* quad -> two triangles (perimeter winding) */
        static const int idx[6] = {0,1,2, 0,2,3};
        for (int t = 0; t < 6; t++) {
            rsx_vp_layout_pack(&s_vp_layout, rsx_vp_layout_at(&s_vp_layout, out, o), c[idx[t]]);
            o++;
        }
        if (rsx_env_once("VTX_DUMP")) { static int _n=0; if (_n++ < 4) {
            FILE* f = fopen("vtx_dump.txt", _n==1 ? "w" : "a");
            if (f) { for (u32 k = 0; k < 4; k++)
                fprintf(f, "q%02d v%u a0=(%.3f,%.3f,%.3f,%.3f) a8=(%.3f,%.3f)\n", _n, k,
                    c[k][0].v[0],c[k][0].v[1],c[k][0].v[2],c[k][0].v[3],
                    c[k][8].v[0],c[k][8].v[1]);
              fclose(f); } } }
    }
    s_d3d.vp_vb_offset += o * s_vp_layout.stride;
    return o;
}

/* Shared with the RSX_VC_CACHE vertex cache (vc_upload): dst, when set, is
 * where the indexed tris/strip uploaders write their triangle list (room
 * bytes) instead of the VP upload ring; cursor is the indexed strip/fan state
 * that continues across the calls of one BEGIN, so the cache can store and
 * restore it. */
static struct { VPSlot* dst; u64 room; rsx_index_strip cursor; const rsx_state* owner; u32 epoch; int fan; } s_vc_io;

/* Straight triangle-list upload through the VP path (gcm/cube's cube draws
 * TRIANGLES, prim 5 -- no expansion needed). */
static u32 upload_tris_vp(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    s_req_verts += count; s_req_draws++;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
    const u32 nslots = s_vp_layout.count;
    rsx_vertex_fetch_plan fetch_plan;
    rsx_vertex_fetch_plan_init(&fetch_plan, state, s_vp_layout.slot, nslots);
#else
    rsx_vertex_fetch_batch fetch_batch;
    rsx_vertex_fetch_prepare(&fetch_batch, state);
#endif
    vp_attrs_dbg(state);
    VPSlot* out;
    if (s_vc_io.dst) out = s_vc_io.dst;
    else {
        vp_upload_reserve(count);
        out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
            + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    }
    { double _tv = perf_on() ? perf_now() : 0.0;
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
      rsx_fetch_vertex_plan_range(&fetch_plan, first, count, nslots, (rsx_vertex_value*)out, 1);
#else
      for (u32 k = 0; k < count; k++)
          vp_put_vertex(state, &fetch_batch, first + k, out, k);
#endif
      if (perf_on()) { s_perf_vtx += perf_now() - _tv; s_perf_nverts += count; } }
    { static const char* ie = (const char*)1; static u32 iw = 0;
      if (ie == (const char*)1) { ie = getenv("IDXDBG");
          iw = ie ? (u32)strtoul(ie, NULL, 16) : 0; }
      if (iw && state->shader_program == iw) { static int _n = 0; if (_n++ < 12)
          fprintf(stderr, "[IDXDBG] tris first=%u count=%u a0off=0x%X stride=%u%c",
                  first, count, state->vertex_attribs[0].offset,
                  state->vertex_attribs[0].stride, 10); } }
    /* RSX_DBG_VTX=<hex tex0 offset>: dump attribute-0 positions for the draws that
     * bind that texture. The duck's texture resolves and its 9960 draws all
     * target the backbuffer, yet none of its texels reach the screen -- so the
     * question is whether its vertices are where they should be. */
    { static const char* dv = (const char*)1; static u32 want = 0; static int n = 0;
      if (dv == (const char*)1) { dv = getenv("RSX_DBG_VTX");
                                  want = dv ? (u32)strtoul(dv, NULL, 16) : 0; }
      if (want && s_d3d.cur_texs[0].raw == want && n < 6) { n++;
        fprintf(stderr, "[DUCKVTX] first=%u count=%u", first, count);
        for (u32 k = 0; k < count && k < 4; k++)
            fprintf(stderr, "  v%u=(%.2f,%.2f,%.2f)", k,
                    out[k*16].v[0], out[k*16].v[1], out[k*16].v[2]);
        { int lo = -1, hi = -1, nz = 0;
          for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
              const float* m = state->vertex_constants[r];
              if (m[0] || m[1] || m[2] || m[3]) { if (lo < 0) lo = r; hi = r; nz++; }
          }
          fprintf(stderr, "  | constants: %d non-zero, slots %d..%d", nz, lo, hi); }
        fprintf(stderr, "%c", 10);
      } }
    if (rsx_env_once("VTX_DUMP") && state->surface_color_offset[0] == 0xCC0000) {
        static int _n=0; if (_n++ < 1) {
        FILE* f = fopen("vtx_dump.txt", "w");
        if (f) { fprintf(f, "G-buffer draw surf0=0x%X count=%u first=%u\n",
                         state->surface_color_offset[0], count, first);
          for (u32 k = 0; k < count && k < 30; k++)
            fprintf(f, "v%02u a0=(%.3f,%.3f,%.3f) a2=(%.3f,%.3f,%.3f) a9=(%.4f,%.4f,%.4f,%.4f)\n", k,
                out[k*16].v[0],out[k*16].v[1],out[k*16].v[2],
                out[k*16+2].v[0],out[k*16+2].v[1],out[k*16+2].v[2],
                out[k*16+9].v[0],out[k*16+9].v[1],out[k*16+9].v[2],out[k*16+9].v[3]);
          fclose(f); } } }
    if (!s_vc_io.dst) s_d3d.vp_vb_offset += count * s_vp_layout.stride;
    return count;
}

/* Non-indexed TRIANGLE_STRIP (fan=0) / TRIANGLE_FAN (fan=1) through the VP
 * path, expanded to a triangle list. LBP's Bink movie draws its YUV quad as a
 * non-indexed 4-vertex strip (prim 6); without this it fell to the fixed-
 * function fallback with is_vp=0 (no vertex-program transform -> the quad
 * collapsed to a line) and textured=0 (the Y/U/V planes never sampled). */
static u32 upload_strip_vp(const rsx_state* state, u32 first, u32 count, int fan)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    if (count < 3) return 0;
    u32 tris = count - 2;
    VPSlot* out;
    if (s_vc_io.dst) out = s_vc_io.dst;
    else {
        vp_upload_reserve((u64)tris * 3);
        out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
            + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    }
    u32 o = 0;
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
    {
        const u32 nslots = s_vp_layout.count;
        const size_t vbytes = (size_t)nslots * sizeof(rsx_vertex_value);
        rsx_vertex_fetch_plan fetch_plan;
        rsx_vertex_fetch_plan_init(&fetch_plan, state, s_vp_layout.slot, nslots);
        RSX_VPLAN_ALIGN16 rsx_vertex_value carry[2 * 16];
        RSX_VPLAN_ALIGN16 rsx_vertex_value vtile[RSX_VPLAN_TILE * 16];
        RSX_VPLAN_ALIGN16 rsx_vertex_value otile[24 * 16];
        const int use_stream = (((uintptr_t)out & 15u) == 0u);
        rsx_fetch_vertex_plan_range(&fetch_plan, first, 2u, nslots, carry, 0);
        const rsx_vertex_value* p0 = carry;
        const rsx_vertex_value* p1 = carry + nslots;
        u32 ot_v = 0;
        for (u32 pos = 2u; pos < count; pos += RSX_VPLAN_TILE) {
            const u32 batch = (count - pos < RSX_VPLAN_TILE) ? (count - pos) : RSX_VPLAN_TILE;
            rsx_fetch_vertex_plan_range(&fetch_plan, first + pos, batch, nslots, vtile, 0);
            for (u32 j = 0; j < batch; ++j) {
                const u32 t = (pos - 2u) + j;
                const rsx_vertex_value* cur = vtile + (size_t)j * nslots;
                const rsx_vertex_value* a = p0;
                const rsx_vertex_value* b = (!fan && (t & 1u)) ? cur : p1;
                const rsx_vertex_value* c = (!fan && (t & 1u)) ? p1  : cur;
                memcpy(otile + (size_t)ot_v * nslots, a, vbytes);
                memcpy(otile + (size_t)(ot_v + 1u) * nslots, b, vbytes);
                memcpy(otile + (size_t)(ot_v + 2u) * nslots, c, vbytes);
                ot_v += 3u;
                if (ot_v == 24u) {
                    rsx_vplan_flush_slots((rsx_vertex_value*)out + (size_t)o * nslots,
                                          otile, ot_v * nslots, use_stream);
                    o += ot_v;
                    ot_v = 0;
                }
                if (!fan) p0 = p1;
                p1 = cur;
            }
            if (pos + batch < count) {
                if (!fan) {
                    memcpy(carry, p0, vbytes);
                    p0 = carry;
                }
                memcpy(carry + nslots, p1, vbytes);
                p1 = carry + nslots;
            }
        }
        if (ot_v) {
            rsx_vplan_flush_slots((rsx_vertex_value*)out + (size_t)o * nslots,
                                  otile, ot_v * nslots, use_stream);
            o += ot_v;
        }
        rsx_vplan_stream_fence(use_stream);
    }
#else
    {
        rsx_vertex_fetch_batch fetch_batch;
        rsx_vertex_fetch_prepare(&fetch_batch, state);
        for (u32 t = 0; t < tris; t++) {
            u32 i0 = fan ? 0 : t;
            /* strip winding alternates per triangle to keep facing consistent */
            u32 i1 = t + 1, i2 = t + 2;
            if (!fan && (t & 1)) { u32 tmp = i1; i1 = i2; i2 = tmp; }
            vp_put_vertex(state, &fetch_batch, first + i0, out, o); o++;
            vp_put_vertex(state, &fetch_batch, first + i1, out, o); o++;
            vp_put_vertex(state, &fetch_batch, first + i2, out, o); o++;
        }
    }
#endif
    if (!s_vc_io.dst) s_d3d.vp_vb_offset += o * s_vp_layout.stride;
    return o;
}

/* Guest address of the index array. It is constant for a draw: resolve it
 * once per (state, begin, address, dma) change instead of once per index. */
static u32 index_array_base(const rsx_state* st)
{
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    static const rsx_state* owner;
    static u32 epoch, address, dma, base;
    if (owner != st || epoch != st->begin_epoch ||
        address != st->index_array_offset || dma != st->index_array_dma) {
        owner = st; epoch = st->begin_epoch;
        address = st->index_array_offset; dma = st->index_array_dma;
        base = cellGcmResolveLocated((dma & 0xF) == 0, address);
    }
    return base;
}

/* Fetch index k from the guest index array (SET_INDEX_ARRAY_ADDRESS/_DMA:
 * dma [3:0] = location (0 local, 1 main), [7:4] = type (0 u32, 1 u16)).
 * Indices are big-endian in guest memory. */
static u32 read_guest_index(const rsx_state* st, u32 k)
{
    extern uint8_t* vm_base;
    const u8* p = vm_base + index_array_base(st);
    if (((st->index_array_dma >> 4) & 0xF) == 1) {
        p += (u64)k * 2;
        return ((u32)p[0] << 8) | p[1];
    }
    p += (u64)k * 4;
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* Indexed variants of the VP-path uploads. */
static u32 upload_quads_vp_indexed(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    rsx_vertex_fetch_batch fetch_batch;
    rsx_vertex_fetch_prepare(&fetch_batch, state);
    u32 quads = count / 4;
    vp_upload_reserve((u64)quads * 6);
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    u32 o = 0;
    for (u32 q = 0; q < quads; q++) {
        VPSlot c[4][16];
        for (u32 k = 0; k < 4; k++)
            read_vp_vertex(state, &fetch_batch, read_guest_index(state, first + q*4 + k), c[k]);
        static const int idx[6] = {0,1,2, 0,2,3};
        for (int t = 0; t < 6; t++) {
            rsx_vp_layout_pack(&s_vp_layout, rsx_vp_layout_at(&s_vp_layout, out, o), c[idx[t]]);
            o++;
        }
        if (rsx_env_once("VTX_DUMP")) { static int _n=0; if (_n++ < 6) {
            FILE* f = fopen("vtx_dump.txt", _n==1 ? "w" : "a");
            if (f) {
                const float* vs_ = state->viewport_scale;
                const float* vo_ = state->viewport_offset;
                fprintf(f, "iq%02d vp_scale=(%.1f,%.1f,%.3f) vp_off=(%.1f,%.1f,%.3f)\n", _n,
                        vs_[0], vs_[1], vs_[2], vo_[0], vo_[1], vo_[2]);
                for (int _c = 464; _c <= 467; _c++)
                    fprintf(f, "  c[%d]=(%.3f,%.3f,%.3f,%.3f)\n", _c,
                            state->vertex_constants[_c][0], state->vertex_constants[_c][1],
                            state->vertex_constants[_c][2], state->vertex_constants[_c][3]);
                for (u32 k = 0; k < 4; k++)
                    fprintf(f, "  v%u i%u a0=(%.3f,%.3f,%.3f,%.3f) a8=(%.3f,%.3f)\n", k,
                        read_guest_index(state, first + q*4 + k),
                        c[k][0].v[0],c[k][0].v[1],c[k][0].v[2],c[k][0].v[3],
                        c[k][8].v[0],c[k][8].v[1]);
                fclose(f);
            } } }
    }
    s_d3d.vp_vb_offset += o * s_vp_layout.stride;
    return o;
}

static u32 upload_tris_vp_indexed(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    s_req_verts += count; s_req_draws++;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    const u32 nslots = s_vp_layout.count;
    const u32 stride = s_vp_layout.stride;
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
    rsx_vertex_fetch_plan fetch_plan;
    rsx_vertex_fetch_batch fetch_batch;
    const int use_plan = (nslots <= 16u);
    if (use_plan) rsx_vertex_fetch_plan_init(&fetch_plan, state, s_vp_layout.slot, nslots);
    else rsx_vertex_fetch_prepare(&fetch_batch, state);
#else
    rsx_vertex_fetch_batch fetch_batch;
    rsx_vertex_fetch_prepare(&fetch_batch, state);
#endif
    vp_attrs_dbg(state);
    VPSlot* out;
    if (s_vc_io.dst) out = s_vc_io.dst;
    else {
        vp_upload_reserve(count);
        out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
            + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    }
    { double _tv = perf_on() ? perf_now() : 0.0;
      u8* dst_v = (u8*)out;
      if (count <= 3) {
          for (u32 k = 0; k < count; k++, dst_v += stride) {
              const u32 vi = read_guest_index(state, first + k);
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
              if (use_plan) {
                  VPSlot packed[16];
                  rsx_fetch_vertex_plan(&fetch_plan, vi, nslots, (rsx_vertex_value*)packed);
                  VPSlot* dv = (VPSlot*)dst_v;
                  for (u32 j = 0; j < nslots; j++) dv[j] = packed[j];
              } else
#endif
              vp_put_vertex(state, &fetch_batch, vi, out, k);
          }
      } else {
          enum { VP_TRI_SETS = 32 };
          VPSlot cached_vertices[VP_TRI_SETS * 2 * 16];
          u32 cached_indices[VP_TRI_SETS][2];
          u8 cached_state[VP_TRI_SETS];
          memset(cached_state, 0, sizeof cached_state);
          for (u32 k = 0; k < count; k++, dst_v += stride) {
              const u32 vi = read_guest_index(state, first + k);
              const u32 set = vi & (VP_TRI_SETS - 1);
              u32 bits = cached_state[set], way;
              if ((bits & 1u) && cached_indices[set][0] == vi) way = 0;
              else if ((bits & 2u) && cached_indices[set][1] == vi) way = 1;
              else {
                  way = !(bits & 1u) ? 0u : !(bits & 2u) ? 1u : (bits >> 2) & 1u;
                  VPSlot* cv = &cached_vertices[(size_t)((set << 1) | way) * nslots];
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
                  if (use_plan)
                      rsx_fetch_vertex_plan(&fetch_plan, vi, nslots, (rsx_vertex_value*)cv);
                  else
#endif
                  read_vp_vertex_packed(state, &fetch_batch, vi, cv);
                  cached_indices[set][way] = vi;
                  bits |= 1u << way;
              }
              cached_state[set] = (u8)((bits & 3u) | ((way ^ 1u) << 2));
              VPSlot* dv = (VPSlot*)dst_v;
              const VPSlot* sv = &cached_vertices[(size_t)((set << 1) | way) * nslots];
              for (u32 j = 0; j < nslots; j++) dv[j] = sv[j];
          }
      }
      if (perf_on()) { s_perf_vtx += perf_now() - _tv; s_perf_nverts += count; } }
    /* IDXDBG=<hex shader_program>: index range for that program's draws. An
     * index past the vertex array reads unmapped guest memory as zero, which
     * shows up as a spike triangle with a zero texcoord, not as a missing draw. */
    { static const char* ie = (const char*)1; static u32 iw = 0;
      if (ie == (const char*)1) { ie = getenv("IDXDBG");
          iw = ie ? (u32)strtoul(ie, NULL, 16) : 0; }
      if (iw && state->shader_program == iw) { static int _n = 0; if (_n++ < 12) {
          u32 lo = 0xFFFFFFFFu, hi = 0;
          for (u32 k = 0; k < count; k++) { u32 ix = read_guest_index(state, first + k);
              if (ix < lo) lo = ix; if (ix > hi) hi = ix; }
          fprintf(stderr, "[IDXDBG] first=%u count=%u idx=[%u..%u] dma=0x%X a0off=0x%X stride=%u%c",
                  first, count, lo, hi, state->index_array_dma,
                  state->vertex_attribs[0].offset, state->vertex_attribs[0].stride, 10); } } }
    /* DBG_LOCK tracking: projected centroid of this mesh, updated every draw. */
    { static const char* dl = (const char*)1; static u32 wantl = 0; static int mvpb = 256;
      if (dl == (const char*)1) { dl = getenv("RSX_DBG_VTX");
                                  wantl = dl ? (u32)strtoul(dl, NULL, 16) : 0;
                                  const char* mb = getenv("MVP_BASE");
                                  if (mb) mvpb = atoi(mb); }
      /* RSX_DBG_TRACK=1 tracks the content-identified duck without needing its
       * offset passed in (VRAM offsets move between runs). Re-read every call:
       * s_duck_raw is filled by the texture upload, which happens AFTER the
       * first draws, so caching it once left the tracker watching offset 0. */
      { static int dtrk = -1;
        if (dtrk < 0) { const char* e = getenv("RSX_DBG_TRACK"); dtrk = e ? atoi(e) : 0; }
        if (dtrk && s_duck_raw) wantl = s_duck_raw; }
      /* RSX_DBG_PICK=<first>: track ONLY the draw with that starting index. The
       * mesh is one big vertex buffer sliced into 256-index chunks, so averaging
       * across all of them converges on the centre of the whole field -- which is
       * where there is nothing in particular. A single slice is a stable target
       * and can be magnified without drifting off it. */
      static int pick = -1;
      if (pick < 0) { const char* e = getenv("RSX_DBG_PICK"); pick = e ? atoi(e) : -2; }
      if (wantl && s_d3d.cur_texs[0].raw == wantl && count
          && (pick == -2 || (int)first == pick)) {
          double sx = 0, sy = 0, sz = 0;
          for (u32 k = 0; k < count; k++) {
              sx += out[k*16].v[0]; sy += out[k*16].v[1]; sz += out[k*16].v[2];
          }
          float v[4] = { (float)(sx/count), (float)(sy/count), (float)(sz/count), 1.0f };
          float clip[4];
          for (int r = 0; r < 4; r++) {
              const float* m = state->vertex_constants[mvpb + r];
              clip[r] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[3]*v[3];
          }
          if (clip[3] > 1e-6f) {
              float nx = clip[0]/clip[3], ny = clip[1]/clip[3];
              if (nx > -2.0f && nx < 2.0f && ny > -2.0f && ny < 2.0f) {
                  s_lock_sx += nx; s_lock_sy += ny; s_lock_n++;
                  if (!s_lock_valid) {        /* seed so frame 1 is usable */
                      s_lock_x = nx; s_lock_y = ny; s_lock_valid = 1;
                  }
              }
          }
      } }
    /* RSX_DBG_SCALE=<f>: multiply attribute-0 positions for the draws binding
     * RSX_DBG_VTX's texture. The duck's object-space bbox is ~0.2 units and its
     * draws rasterize only a few dozen pixels per frame -- sub-pixel. Growing it
     * about its own origin tests the rest of the chain (index buffer, texture,
     * per-draw transform): if a duck-shaped, duck-coloured object appears, only
     * the scale is wrong. Diagnostic. */
    { static const char* ds = (const char*)1; static float sc = 0.0f;
      if (ds == (const char*)1) { ds = getenv("RSX_DBG_SCALE");
                                  sc = ds ? (float)atof(ds) : 0.0f; }
      static const char* dv2 = (const char*)1; static u32 want2 = 0;
      if (dv2 == (const char*)1) { dv2 = getenv("RSX_DBG_VTX");
                                   want2 = dv2 ? (u32)strtoul(dv2, NULL, 16) : 0; }
      if (sc > 0.0f && want2 && s_d3d.cur_texs[0].raw == want2 && count) {
        /* Magnify about a FIXED point captured from the first tracked draw, not
         * about each chunk's own centre -- recentring per chunk would stack every
         * chunk of the mesh on top of the others. Combined with VP_BYPASS (which
         * maps attribute 0 straight to clip space) this renders the mesh's real
         * geometry and texture at a readable size. */
        /* RSX_DBG_RECENTER=1: recentre EVERY chunk on its own centroid, overlaying
         * them. If each chunk is one instance of the same mesh they align into a
         * single silhouette; if they are arbitrary slices of one big mesh they
         * smear. Either way the answer is visible at a glance. */
        static int recen = -1;
        if (recen < 0) { const char* e = getenv("RSX_DBG_RECENTER"); recen = e ? atoi(e) : 0; }
        static int have_c = 0; static float ox = 0, oy = 0, oz = 0;
        if (!have_c || recen) {
            double sx = 0, sy = 0, sz = 0;
            for (u32 k = 0; k < count; k++) {
                sx += out[k*16].v[0]; sy += out[k*16].v[1]; sz += out[k*16].v[2];
            }
            ox = (float)(sx/count); oy = (float)(sy/count); oz = (float)(sz/count);
            have_c = 1;
        }
        for (u32 k = 0; k < count; k++) {
            /* RSX_DBG_SHIFT="dx,dy": nudge after scaling. VP_BYPASS applies the
             * guest's posoffset, so a recentred mesh does not land at screen
             * centre -- without this the magnified geometry sits clipped against
             * the top edge. */
            static int shf = -1; static float dx = 0.0f, dy = 0.0f;
            if (shf < 0) { const char* e = getenv("RSX_DBG_SHIFT");
                           if (e) { double a=0,b=0; sscanf(e, "%lf,%lf", &a, &b);
                                    dx = (float)a; dy = (float)b; }
                           shf = 1; }
            out[k*16].v[0] = (out[k*16].v[0] - ox) * sc + dx;
            out[k*16].v[1] = (out[k*16].v[1] - oy) * sc + dy;
            /* Leave z alone: under VP_BYPASS the object z maps straight to clip
             * z, so scaling it walks the geometry out of the depth range and
             * everything clips away. */
            (void)oz;
        }
      } }
    /* RSX_DBG_VTX=<hex tex0 offset>: attribute-0 positions for the draws binding
     * that texture (see upload_tris_vp). The duck's meshes are indexed, so this
     * is the copy that actually fires for it. */
    { static const char* dv = (const char*)1; static u32 want = 0; static int n = 0;
      if (dv == (const char*)1) { dv = getenv("RSX_DBG_VTX");
                                  want = dv ? (u32)strtoul(dv, NULL, 16) : 0; }
      if (want && s_d3d.cur_texs[0].raw == want && n < 8) { n++;
        float mnx=1e30f,mny=1e30f,mnz=1e30f,mxx=-1e30f,mxy=-1e30f,mxz=-1e30f;
        for (u32 k = 0; k < count; k++) {
            float x=out[k*16].v[0], y=out[k*16].v[1], z=out[k*16].v[2];
            if (x<mnx)mnx=x; if (y<mny)mny=y; if (z<mnz)mnz=z;
            if (x>mxx)mxx=x; if (y>mxy)mxy=y; if (z>mxz)mxz=z;
        }
        const rsx_vertex_attrib* _a3 = &state->vertex_attribs[3];
        fprintf(stderr, "[DUCKVTX] a3(en=%d type=%u size=%u stride=%u off=0x%08X freq=%u)"
                        " -> col0 v0=(%.3f %.3f %.3f %.3f)%c",
                _a3->enabled, _a3->type, _a3->size, _a3->stride, _a3->offset,
                _a3->frequency,
                out[3].v[0], out[3].v[1], out[3].v[2], out[3].v[3], 10);
        const rsx_vertex_attrib* _a0 = &state->vertex_attribs[0];
        fprintf(stderr, "[DUCKVTX] first=%u count=%u a0(type=%u size=%u stride=%u off=0x%08X)"
                        " obj-bbox x[%.3f,%.3f] y[%.3f,%.3f] z[%.3f,%.3f]%c",
                first, count, _a0->type, _a0->size, _a0->stride, _a0->offset,
                mnx,mxx, mny,mxy, mnz,mxz, 10);
        /* Project the object-space bbox corners through the first four transform
         * constants (the conventional MVP rows) and report NDC. Sub-pixel output
         * with correct vertices means the placement transform is the problem, and
         * the NDC extent says by how much. */
        { float cx=(mnx+mxx)*0.5f, cy=(mny+mxy)*0.5f, cz=(mnz+mxz)*0.5f;
          /* This title's Cg programs keep their MVP at c[256..259], not c[0..3]
           * (see the vp_uses_c03 note); projecting through c0 reported zeros. */
          static int MVP = -1;
          if (MVP < 0) { const char* e = getenv("MVP_BASE"); MVP = e ? atoi(e) : 256; }
          float v[4] = { cx, cy, cz, 1.0f };
          float clip[4];
          for (int r = 0; r < 4; r++) {
              const float* m = state->vertex_constants[MVP + r];
              clip[r] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[3]*v[3];
          }
          float ex[4];
          { float e[4] = { mxx-cx, mxy-cy, mxz-cz, 0.0f };
            for (int r = 0; r < 4; r++) {
                const float* m = state->vertex_constants[MVP + r];
                ex[r] = m[0]*e[0] + m[1]*e[1] + m[2]*e[2];
            } }
          { int lo = -1, hi = -1, nz = 0;
            for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
                const float* m = state->vertex_constants[r];
                if (m[0] || m[1] || m[2] || m[3]) { if (lo < 0) lo = r; hi = r; nz++; }
            }
            fprintf(stderr, "[DUCKVTX]   constants: %d non-zero, slots %d..%d;", nz, lo, hi);
            for (int r = (lo < 0 ? 0 : lo); r < (lo < 0 ? 0 : lo) + 4 && r < RSX_MAX_VERTEX_CONSTANTS; r++)
                fprintf(stderr, " c%d=(%.3f %.3f %.3f %.3f)", r,
                        state->vertex_constants[r][0], state->vertex_constants[r][1],
                        state->vertex_constants[r][2], state->vertex_constants[r][3]);
            fprintf(stderr, "%c", 10); }
          fprintf(stderr, "[DUCKVTX]   mvp0=(%.3f %.3f %.3f %.3f) clip=(%.3f %.3f %.3f w=%.3f)",
                  state->vertex_constants[MVP][0], state->vertex_constants[MVP][1],
                  state->vertex_constants[MVP][2], state->vertex_constants[MVP][3],
                  clip[0], clip[1], clip[2], clip[3]);
          if (clip[3] > 1e-6f)
              fprintf(stderr, " ndc=(%.4f %.4f) half-extent-px=(%.2f %.2f)",
                      clip[0]/clip[3], clip[1]/clip[3],
                      ex[0]/clip[3]*640.0f, ex[1]/clip[3]*360.0f);
          fprintf(stderr, "%c", 10); }
      } }
    /* IDX_DBG=<N>: the first indices and the position they resolve to. An index
     * buffer read with the wrong element size or base yields huge indices and
     * degenerate triangles -- an INDEXED mesh vanishes while non-indexed
     * geometry in the same scene renders fine. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("IDX_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap && count >= 3) { n++;
        extern u32 cellGcmResolveOffset(u32);
        const rsx_vertex_attrib* a0 = &state->vertex_attribs[0];
        u32 vbase = cellGcmResolveOffset(a0->offset & 0x7FFFFFFFu);
        u32 nz = 0; for (u32 q = 0; q < 0x1000u; q += 29) if (vm_base[vbase + q]) nz++;
        fprintf(stderr, "[IDX] idxoff=0x%X idx: %u %u %u | a0 off=0x%08X(->0x%08X nz=%u/142)"
                        " stride=%u size=%u type=%u  pos0=(%g %g %g)%c",
                state->index_array_offset,
                read_guest_index(state, first), read_guest_index(state, first+1),
                read_guest_index(state, first+2),
                a0->offset, vbase, nz, a0->stride, a0->size, a0->type,
                out[0].v[0], out[0].v[1], out[0].v[2], 10); } }
    if (!s_vc_io.dst) s_d3d.vp_vb_offset += count * s_vp_layout.stride;
    return count;
}

/* Indexed TRIANGLE_STRIP / TRIANGLE_FAN, expanded CPU-side into a triangle
 * list (the whole VP path draws lists; CullMode is NONE so strip parity
 * winding doesn't matter). DeferredShading's spline tube meshes -- the
 * octopus tentacles -- are indexed strips. */
static u32 upload_strip_vp_indexed(const rsx_state* state, u32 first, u32 count, int fan)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    const u32 nslots = s_vp_layout.count;
    const u32 stride = s_vp_layout.stride;
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
    rsx_vertex_fetch_plan fetch_plan;
    rsx_vertex_fetch_batch fetch_batch;
    const int use_plan = (nslots < 16u);
    if (use_plan) rsx_vertex_fetch_plan_init(&fetch_plan, state, s_vp_layout.slot, nslots);
    else rsx_vertex_fetch_prepare(&fetch_batch, state);
#else
    rsx_vertex_fetch_batch fetch_batch;
    rsx_vertex_fetch_prepare(&fetch_batch, state);
#endif
    if (s_vertex_profile_enabled) {
        ++s_vertex_profile.draws;
        if (s_vertex_profile.draws > 1) ++s_vertex_profile.repeats;
    }
    if (s_vc_io.owner != state || s_vc_io.epoch != state->begin_epoch || s_vc_io.fan != fan) {
        memset(&s_vc_io.cursor, 0, sizeof s_vc_io.cursor);
        s_vc_io.owner = state; s_vc_io.epoch = state->begin_epoch; s_vc_io.fan = fan;
    }
    u32 maxv;
    VPSlot* out;
    if (s_vc_io.dst) {
        out = s_vc_io.dst;
        maxv = (u32)(s_vc_io.room / stride);
    } else {
        vp_upload_reserve((u64)count * 3);
        maxv = (u32)(((u64)s_d3d.vp_capacity * VP_VERT_STRIDE - s_d3d.vp_vb_offset) / stride);
        out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
            + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    }
    u32 o = 0;
    u8* dst_v = (u8*)out;
    /* Strip/fan triangles share vertices. Reuse their exact decoded bytes
     * only within this callback: all attribute/base/frequency state is fixed,
     * and nothing survives a later draw or guest-memory update. 64 entries,
     * two-way set-associative on the index with LRU per set: both shared strip
     * vertices and the fan center are retained across common strip/fan patterns.
     * Two ways also retain reuse between neighbouring strip rows. Entries hold
     * the vertex as the layout stores it (s_vp_layout.stride bytes). */
    const int use_cache = count > 3 || count + s_vc_io.cursor.held > 3;
    enum { VP_STRIP_SETS = 32 };
    VPSlot cached_vertices[VP_STRIP_SETS][2][16];
    u32 cached_indices[VP_STRIP_SETS][2];
    u8 cached_state[VP_STRIP_SETS];   /* bit w: way w valid; bit 2: way to evict */
    if (use_cache) memset(cached_state, 0, sizeof cached_state);
    for (u32 k = 0; k < count; k++) {
        u32 triangle[3];
        if (!rsx_index_strip_push(&s_vc_io.cursor, read_guest_index(state, first + k), fan,
                state->restart_index_enable, state->restart_index,
                ((state->index_array_dma >> 4) & 15u) != 1, triangle)) continue;
        if (maxv - o < 3) {
            fprintf(stderr, "[D3D12] indexed strip/fan vertex buffer exhausted\n");
            abort();
        }
        /* A fresh single triangle has no shared work to amortize a cache. */
        if (!use_cache) {
            if (s_vertex_profile_enabled)
                s_vertex_profile.direct_bytes += 3u * s_vp_layout.stride;
            for (u32 v = 0; v < 3; ++v, dst_v += stride) {
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
                if (use_plan) {
                    VPSlot packed[16];
                    rsx_fetch_vertex_plan(&fetch_plan, triangle[v], nslots, (rsx_vertex_value*)packed);
                    VPSlot* dv = (VPSlot*)dst_v;
                    for (u32 j = 0; j < nslots; j++) dv[j] = packed[j];
                    ++o;
                } else
#endif
                vp_put_vertex(state, &fetch_batch, triangle[v], out, o++);
            }
            continue;
        }
        for (u32 v = 0; v < 3; v++, dst_v += stride) {
            const u32 set = triangle[v] & (VP_STRIP_SETS - 1);
            u32 bits = cached_state[set], way;
            int hit = 0;
            if ((bits & 1u) && cached_indices[set][0] == triangle[v]) { way = 0; hit = 1; }
            else if ((bits & 2u) && cached_indices[set][1] == triangle[v]) { way = 1; hit = 1; }
            else {
                way = !(bits & 1u) ? 0u : !(bits & 2u) ? 1u : (bits >> 2) & 1u;
#ifdef PS3RECOMP_RSX_VERTEX_FETCH_H
                if (use_plan)
                    rsx_fetch_vertex_plan(&fetch_plan, triangle[v], nslots, (rsx_vertex_value*)cached_vertices[set][way]);
                else
#endif
                read_vp_vertex_packed(state, &fetch_batch, triangle[v], cached_vertices[set][way]);
                cached_indices[set][way] = triangle[v];
                bits |= 1u << way;
            }
            if (s_vertex_profile_enabled) {
                if (hit) ++s_vertex_profile.cache_hits;
                else ++s_vertex_profile.cache_misses;
            }
            cached_state[set] = (u8)((bits & 3u) | ((way ^ 1u) << 2));
            const double started = s_vertex_profile_enabled ? perf_now() : 0.0;
            VPSlot* dv = (VPSlot*)dst_v;
            const VPSlot* sv = cached_vertices[set][way];
            for (u32 j = 0; j < nslots; j++) dv[j] = sv[j];
            if (s_vertex_profile_enabled) {
                s_vertex_profile.copy_bytes += s_vp_layout.stride;
                s_vertex_profile.copy_seconds += perf_now() - started;
            }
            ++o;
        }
    }
    if (!s_vc_io.dst) s_d3d.vp_vb_offset += o * stride;
    return o;
}

/* Indexed TRIANGLE_STRIP / TRIANGLE_FAN with an index buffer: the
 * RSX_VP_IDXBUF=1 form of upload_strip_vp_indexed, with the same strip
 * cursor and restart rules. Each guest vertex of the callback is fetched and
 * stored once; each triangle writes three indices. The index data sits at
 * the upload offset and the vertices follow at the next stride multiple, so
 * the vertex start stays stride-aligned. The cache is the one of the
 * expanded path (64 entries, two-way on the guest index, this callback only,
 * LRU per set), but an entry holds the number of the stored vertex in place
 * of its bytes: a hit writes an index, a miss stores the vertex and takes
 * the next number. Returns NULL when the callback stores nothing. */
static const rsx_vp_index_upload* upload_strip_vp_idxbuf(const rsx_state* state, u32 first, u32 count, int fan)
{
    extern uint8_t* vm_base;
    static rsx_index_strip cursor;
    static const rsx_state* owner;
    static u32 epoch;
    static int previous_fan;
    static rsx_vp_index_upload upload;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return NULL;
    if (!state->vertex_attribs[0].enabled) return NULL;
    rsx_vertex_fetch_batch fetch_batch;
    rsx_vertex_fetch_prepare(&fetch_batch, state);
    if (s_vertex_profile_enabled) {
        /* Counters of the whole callback, after the loop: one fetch per
         * stored vertex, one index per corner, the stored bytes in place of
         * the cache copies of the expanded path. */
        s_vertex_profile.draws += 1u;
        s_vertex_profile.repeats += s_vertex_profile.draws > 1u;
    }
    if (owner != state || epoch != state->begin_epoch || previous_fan != fan) {
        memset(&cursor, 0, sizeof cursor);
        owner = state; epoch = state->begin_epoch; previous_fan = fan;
    }
    /* The worst case of the expanded path, three new vertices per triangle,
     * and the index data before the vertices. */
    u64 bytes = 0;
    if (!rsx_vp_index_layout(s_d3d.vp_vb_offset, count, rsx_vp_index_bytes(count), s_vp_layout.stride,
                             &upload, &bytes)) {
        fprintf(stderr, "[D3D12] indexed strip index buffer offset exceeds 32 bits\n");
        abort();
    }
    vp_upload_reserve((bytes + s_vp_layout.stride - 1) / s_vp_layout.stride);
    u32 maxv = (u32)(((u64)s_d3d.vp_capacity * VP_VERT_STRIDE - upload.vertex_offset) / s_vp_layout.stride);
    u8* half = (u8*)s_d3d.vp_vb_mapped + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * VP_VERT_STRIDE;
    VPSlot* out = (VPSlot*)(half + upload.vertex_offset);
    u8* index_data = half + upload.index_offset;
    const u32 index_bytes = upload.index_bytes;
    u32 o = 0, n = 0;
    enum { VP_STRIP_SETS = 32 };
    u32 cached_indices[VP_STRIP_SETS][2], cached_numbers[VP_STRIP_SETS][2];
    u8 cached_state[VP_STRIP_SETS];   /* bit w: way w valid; bit 2: way to evict */
    memset(cached_state, 0, sizeof cached_state);
    for (u32 k = 0; k < count; k++) {
        u32 triangle[3];
        if (!rsx_index_strip_push(&cursor, read_guest_index(state, first + k), fan,
                state->restart_index_enable, state->restart_index,
                ((state->index_array_dma >> 4) & 15u) != 1, triangle)) continue;
        if (maxv - o < 3) {
            fprintf(stderr, "[D3D12] indexed strip/fan vertex buffer exhausted\n");
            abort();
        }
        for (u32 v = 0; v < 3; v++) {
            const u32 set = triangle[v] & (VP_STRIP_SETS - 1);
            u32 bits = cached_state[set], way, number;
            if ((bits & 1u) && cached_indices[set][0] == triangle[v]) {
                way = 0; number = cached_numbers[set][0];
            } else if ((bits & 2u) && cached_indices[set][1] == triangle[v]) {
                way = 1; number = cached_numbers[set][1];
            } else {
                /* An invalid way first, else the one the last hit left. */
                way = !(bits & 1u) ? 0u : !(bits & 2u) ? 1u : (bits >> 2) & 1u;
                vp_put_vertex(state, &fetch_batch, triangle[v], out, o);
                number = o++;
                cached_indices[set][way] = triangle[v];
                cached_numbers[set][way] = number;
                bits |= 1u << way;
            }
            /* Keep the way in use; evict the other one next time. */
            cached_state[set] = (u8)((bits & 3u) | ((way ^ 1u) << 2));
            if (index_bytes == 2u) ((uint16_t*)index_data)[n] = (uint16_t)number;
            else ((uint32_t*)index_data)[n] = number;
            ++n;
        }
    }
    if (s_vertex_profile_enabled) {
        s_vertex_profile.cache_misses += o;
        s_vertex_profile.cache_hits += n - o;
        s_vertex_profile.copy_bytes += (u64)o * s_vp_layout.stride;
    }
    if (!n) return NULL;
    upload.vertices = o;
    upload.index_count = n;
    s_d3d.vp_vb_offset = upload.vertex_offset + o * s_vp_layout.stride;
    return &upload;
}

/* RSX_VP_RAW: raw fetch of one indexed strip or fan (stage D0). The guest
 * bytes of the element range of every active array go into a raw region of
 * the upload buffer, each 1 MiB page resolved at the moment of its copy; a
 * triangle index list follows. One descriptor per array goes into the tail
 * of the record's b0 slot. Stage D0 adds this output to the upload of
 * today; the GPU does not read it yet. */
#define VP_RAW_MAX_TRIANGLES 4096u            /* the scratch below holds 3 vertices of each */
#define VP_RAW_MAX_BYTES     (256u * 1024u)   /* raw region and index list of one draw */
typedef struct rsx_vp_raw_upload {
    u32 raw_offset;      /* raw region: byte offset in the parity half */
    u32 raw_bytes;       /* raw region bytes: the arrays, each at a 16-byte multiple */
    u32 index_offset;    /* triangle index list: byte offset in the parity half */
    u32 index_count;     /* three per triangle */
    u32 index_bytes;     /* 2, or 4 when the index range is above 65535 */
    u32 base;            /* guest index of element 0 of every array */
    u32 arrays;          /* descriptors written to the b0 tail */
} rsx_vp_raw_upload;
static u32 s_vp_raw_triangles[3 * VP_RAW_MAX_TRIANGLES];

/* Admission rule, descriptor lines: 8 or fewer active arrays, each with a
 * frequency of 1 (or VP_NOFREQ) and a type the prepared path decodes. */
static int vp_raw_admits(const rsx_vertex_fetch_batch* batch)
{
    if (batch->count > 8) return 0;
    for (u32 i = 0; i < batch->count; i++) {
        const rsx_vertex_fetch_slot* s = &batch->slots[i];
        if (s->frequency > 1 && !batch->nofreq) return 0;
        if (s->type < 1 || s->type > 7) return 0;
    }
    return 1;
}

/* Copy the guest bytes of the RSX offset range [from, to) one 1 MiB page at
 * a time. Each page is resolved when it is copied, so the bytes come from
 * the mapping of that moment; two pages of one range need not be adjacent
 * in guest memory. */
static void vp_raw_copy_range(int location, u32 from, u32 to, u8* dst)
{
    extern uint8_t* vm_base;
    while (from < to) {
        const u32 left = 0x100000u - (from & 0xFFFFFu);   /* bytes to the end of this page */
        const u32 n = to - from < left ? to - from : left;
        const u8* src = vm_base + cellGcmResolveLocated(location, from);
        memcpy(dst, src, n);
        dst += n;
        from += n;
    }
}

/* Returns what an admitted draw wrote, or NULL: a draw that fails a rule
 * line, a draw that emits no triangle, or a primitive without a strip
 * cursor. A refused draw still pushes its indices through the strip cursor:
 * the upload of today advances its own cursor for the same draws, and the
 * two must agree on where each stream of one BEGIN stands. The cursor
 * resets as the one of upload_strip_vp_indexed. */
static const rsx_vp_raw_upload* upload_strip_vp_raw(const rsx_state* state, u32 first, u32 count, u32 primitive, u32 slot)
{
    static rsx_index_strip cursor;
    static const rsx_state* owner;
    static u32 epoch;
    static int previous_fan;
    static rsx_vp_raw_upload upload;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    u32 triangle[3];
    if (primitive != RSX_PRIMITIVE_TRIANGLE_STRIP && primitive != RSX_PRIMITIVE_TRIANGLE_FAN) return NULL;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped || !s_d3d.vp_cb_mapped) return NULL;
    if (!state->vertex_attribs[0].enabled) return NULL;
    const int fan = primitive == RSX_PRIMITIVE_TRIANGLE_FAN;
    const int wide = ((state->index_array_dma >> 4) & 15u) != 1;
    /* Rule lines 3 and 2 need no read; lines 4 and 5 read descriptors only. */
    int admits = count <= VP_RAW_MAX_TRIANGLES + 2u && slot < MAX_DRAWS;
    rsx_vertex_fetch_batch fetch_batch;
    if (admits) {
        rsx_vertex_fetch_prepare(&fetch_batch, state);
        admits = vp_raw_admits(&fetch_batch);
    }
    if (owner != state || epoch != state->begin_epoch || previous_fan != fan) {
        memset(&cursor, 0, sizeof cursor);
        owner = state;
        epoch = state->begin_epoch;
        previous_fan = fan;
    }
    if (!admits) {
        for (u32 k = 0; k < count; k++)
            rsx_index_strip_push(&cursor, read_guest_index(state, first + k), fan,
                state->restart_index_enable, state->restart_index, wide, triangle);
        ++s_vp_raw_refused;
        return NULL;
    }
    u32 triangles = 0, minimum = 0xFFFFFFFFu, maximum = 0;
    for (u32 k = 0; k < count; k++) {
        const u32 index = read_guest_index(state, first + k);
        if (!rsx_index_strip_push(&cursor, index, fan, state->restart_index_enable, state->restart_index, wide, triangle))
            continue;
        u32* out = s_vp_raw_triangles + triangles * 3u;
        out[0] = triangle[0]; out[1] = triangle[1]; out[2] = triangle[2];
        ++triangles;
        for (u32 v = 0; v < 3; v++) {
            if (triangle[v] < minimum) minimum = triangle[v];
            if (triangle[v] > maximum) maximum = triangle[v];
        }
    }
    if (!triangles) return NULL;
    /* Rule lines 6 and 7: the element range of every array, in the array's
     * own offset space, and the list must fit the budget and the offset
     * space; nothing is written before they pass. */
    const u64 range = (u64)(maximum - minimum) + 1u;
    const u32 index_bytes = maximum - minimum > 65535u ? 4u : 2u;
    u64 at[8], from[8], bytes = 0;
    for (u32 i = 0; i < fetch_batch.count; i++) {
        const rsx_vertex_fetch_slot* s = &fetch_batch.slots[i];
        const u64 array_bytes = range * s->stride;
        from[i] = (u64)s->offset + (u64)minimum * s->stride;
        if (array_bytes > VP_RAW_MAX_BYTES || from[i] + array_bytes > 0x100000000ull) {
            ++s_vp_raw_refused;
            return NULL;
        }
        at[i] = bytes;
        bytes += (array_bytes + 15u) & ~15ull;
    }
    const u64 list_bytes = (u64)triangles * 3u * index_bytes;
    const u64 end = bytes + list_bytes;
    const u32 stride = s_vp_layout.stride;
    const u64 total = (end + stride - 1u) / stride * stride;
    if (end > VP_RAW_MAX_BYTES ||
        (u64)s_d3d.vp_vb_offset + total > (u64)(UINT32_MAX / RSX_VP_UNIT_BYTES) * RSX_VP_UNIT_BYTES) {
        ++s_vp_raw_refused;
        return NULL;
    }
    const u32 raw_offset = s_d3d.vp_vb_offset;
    vp_upload_reserve_bytes(total);
    u8* half = (u8*)s_d3d.vp_vb_mapped + (u64)s_d3d.vp_parity * s_d3d.vp_capacity * VP_VERT_STRIDE;
    u8* raw = half + raw_offset;
    for (u32 i = 0; i < fetch_batch.count; i++)
        vp_raw_copy_range(fetch_batch.slots[i].location, (u32)from[i], (u32)(from[i] + range * fetch_batch.slots[i].stride), raw + at[i]);
    u8* list = raw + bytes;
    for (u32 n = 0; n < triangles * 3u; n++) {
        const u32 value = s_vp_raw_triangles[n] - minimum;
        if (index_bytes == 2u) ((uint16_t*)list)[n] = (uint16_t)value;
        else ((uint32_t*)list)[n] = value;
    }
    /* Descriptor block: 8 entries of 12 bytes in the b0 tail of the record's
     * slot. offset | stride | type | n << 8 | attribute << 16; unused entries
     * stay zero. vp_record_cb writes the bytes below the tail only. */
    u8 block[8 * 12];
    memset(block, 0, sizeof block);
    for (u32 i = 0; i < fetch_batch.count; i++) {
        const rsx_vertex_fetch_slot* s = &fetch_batch.slots[i];
        u32 words[3] = { (u32)at[i], s->stride, s->type | ((u32)s->n << 8) | ((u32)s->slot << 16) };
        memcpy(block + i * 12u, words, sizeof words);
    }
    u8* tail = (u8*)s_d3d.vp_cb_mapped + ((u64)s_d3d.vp_parity * MAX_DRAWS + slot) * VP_CB_STRIDE + PHASE_DRAW_B0_BYTES;
    memcpy(tail, block, sizeof block);
    upload.raw_offset = raw_offset;
    upload.raw_bytes = (u32)bytes;
    upload.index_offset = raw_offset + (u32)bytes;
    upload.index_count = triangles * 3u;
    upload.index_bytes = index_bytes;
    upload.base = minimum;
    upload.arrays = fetch_batch.count;
    s_d3d.vp_vb_offset = raw_offset + (u32)total;
    ++s_vp_raw_draws;
    s_vp_raw_wide += index_bytes == 4u;
    s_vp_raw_bytes += bytes;
    s_vp_raw_list_bytes += list_bytes;
    return &upload;
}

/* RSX_STRIP_NATIVE=1: a non-indexed TRIANGLE_STRIP of RSX_STRIP_NATIVE_MIN or
 * more vertices keeps its vertices as a strip record: each vertex is stored
 * once and the GPU assembles the triangles. A D3D12 strip gives triangle i the
 * vertices of the expanded list in the same order: (i, i+1, i+2) for an even i,
 * (i, i+2, i+1) for an odd i. A shorter strip stays an expanded list. Off by
 * default. */
#define RSX_STRIP_NATIVE_MIN 8u
static int strip_native_on(void)
{
    const char* value = rsx_env_once("RSX_STRIP_NATIVE");
    return value && value[0] == '1' && !value[1];
}

/* A compatible TRIANGLES continuation consumes no new record slot. Decide
 * before a capacity drain can discard the unfinished primitive tail. Keep the
 * predicate shared with the post-upload merge so reservation and merge agree. */
static int vp_triangle_can_merge(u32 primitive, u32 first, u32 rec, u32 buf, int check_control, int check_pos, u32 index_count)
{
    if (primitive != RSX_PRIMITIVE_TRIANGLES || !s_d3d.merge_prev_draw ||
        !s_d3d.draw_count || s_d3d.merge_first_end != first ||
        !s_d3d.vp_vb_mapped || !s_d3d.vp_root_sig) return 0;
    const D3D12DrawRecord* pv = &s_d3d.draws[s_d3d.draw_count - 1];
    const rsx_state* state = s_d3d.current_rsx_state;
    u32 alpha = state ? ((state->alpha_test_enable ? 1u : 0u) << 16)
        | ((state->alpha_func & 7u) << 8) | (state->alpha_ref & 255u) : 0;
    if (pv->zeta_off != (state ? state->surface_zeta_offset : 0)) return 0;
    if (check_control && (pv->fp_ctrl != (state ? state->shader_control : 0) ||
        pv->alpha_ctl != alpha || pv->alpha_ref_raw != (state ? state->alpha_ref : 0) ||
        pv->fog_mode != (state ? state->fog_mode : 0) ||
        pv->fog_p0 != (state ? state->fog_param0 : 0) ||
        pv->fog_p1 != (state ? state->fog_param1 : 0))) return 0;
    /* RSX_VP_IDXBUF: a merge appends vertices to the previous record, so
     * both records must be expanded vertex lists. The index range of an
     * indexed record is fixed, and the indices of the new draw would not
     * reach the vertices of the previous record. */
    if (pv->index_count || index_count) return 0;
    return pv->is_vp && !pv->seg_count && pv->topology == RSX_TOPOLOGY_TRIANGLES &&
        pv->fp_addr == (state ? state->shader_program : 0) &&
        guest_sampler_matches(pv) &&
        pv->cmask == rsx_record_color_masks(state) &&
        pv->cull == rsx_cull_key(state) &&
        pv->bias_key == rsx_polygon_offset_key(state) &&
        pv->blend_key == rsx_blend_key(state, state ? state->blend_enable : 1) &&
        pv->begin_epoch == (state ? state->begin_epoch : 0) &&
        /* Same BEGIN means same vertex program, so the stride matches too;
         * kept as a guard so no record ever spans two layouts. */
        pv->vb_stride == s_vp_layout.stride &&
        (!check_pos || (pv->vb_buf == buf &&
         (u64)pv->vb_byte_offset + (u64)pv->vertex_count * pv->vb_stride == rec));
}

/* The texture units of a new draw record from the current texture state
 * (s_d3d.cur_texs); the render target index of every unit starts at -1.
 * set and tex_rt leave through the writers of rsx_record_masks.h, so the
 * masks of the record name exactly its flags.
 * RSX_RECORD_MASKS=1 zeroes the units and copies the set units only. The
 * bytes of the record are those of the old path (a draw merge compares the
 * whole array, see d3d12_draw_indexed). */
static void record_tex_copy(D3D12DrawRecord* dr)
{
    const int masked = rsx_record_masks_on();
    if (masked) {
        memset(dr->tex, 0, sizeof dr->tex);
        dr->tex_set_mask = 0;
    }
    for (int _u = 0; _u < 16; _u++) {
        if (masked && !s_d3d.cur_texs[_u].set) continue;
        dr->tex[_u].off = s_d3d.cur_texs[_u].off;
        dr->tex[_u].raw = s_d3d.cur_texs[_u].raw;
        dr->tex[_u].w   = s_d3d.cur_texs[_u].w;
        dr->tex[_u].h   = s_d3d.cur_texs[_u].h;
        dr->tex[_u].fmt = s_d3d.cur_texs[_u].fmt;
        dr->tex[_u].ctrl1 = s_d3d.cur_texs[_u].ctrl1;
        dr->tex[_u].cube  = s_d3d.cur_texs[_u].cube;
        dr->tex[_u].mips  = s_d3d.cur_texs[_u].mips;
        dr->tex[_u].depth = s_d3d.cur_texs[_u].depth;
        rsx_record_flag_write(&dr->tex[_u].set, &dr->tex_set_mask, (unsigned)_u, s_d3d.cur_texs[_u].set);
    }
    memset(dr->tex_rt, 0xFF, sizeof dr->tex_rt);   /* -1: no target */
    dr->tex_rt_mask = 0;
}

static void d3d12_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    /* RSX_LIVE_FEED_DBG=1: pair with the [feed] method counts so "the FIFO
     * carries no draw batches" can be checked against "the backend is told
     * to draw" in the same run. */
    { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
      if (dbg) { static long long n = 0;
          if (((++n) % 20000) == 0)
              printf("[backend] arrays callbacks=%lld (prim=%u count=%u)\n", n, primitive, count), fflush(stdout); } }
    (void)ud;
    /* Log the first 20 calls in detail. One line for each 1000th call after
     * that cost about 0.06 ms per frame. */
    static u64 s_total = 0;
    if (s_total < 20) {
        printf("[D3D12] draw_arrays #%llu prim=%u first=%u count=%u\n",
               (unsigned long long)s_total, primitive, first, count);
        s_total++;
    }

    if (!s_d3d.pipeline_ready || !s_d3d.vb_mapped) return;
    if (count == 0 || count > MAX_VERTICES) return;
    const int vc_arr = (primitive == RSX_PRIMITIVE_TRIANGLES || primitive == RSX_PRIMITIVE_TRIANGLE_STRIP
                        || primitive == RSX_PRIMITIVE_TRIANGLE_FAN) && vc_enabled();
    const int vc_arr_check_pos = !vc_arr || !s_d3d.draw_count || s_d3d.draws[s_d3d.draw_count - 1].vb_buf == 0;
    if (!(s_d3d.current_rsx_state && s_d3d.current_rsx_state->vp_ucode_bytes >= 16 && vp_triangle_can_merge(primitive, first, s_d3d.vp_vb_offset, 0, 1, vc_arr_check_pos, 0)))
        ensure_draw_record_capacity();

    /* QUADS (prim 8) have no D3D12 topology; expand to a triangle list.
     * dbgfont draws all text as quads. Prefer the real vertex-program path
     * (exact position + texcoord): upload raw float4 attrib0 into vp_vb and
     * mark the draw is_vp; render_frame compiles the VP and draws it. Fall
     * back to the frac-approximation textured path if VP resources are absent. */
    if (primitive == RSX_PRIMITIVE_QUADS) {
        /* Prefer the real vertex-program path whenever VP resources exist --
         * NOT only when a texture is bound. Requiring tex_bound routed vkcube's
         * UNtextured cube to the fixed-function fallback, which never applies the
         * VP's MVP transform, so the cube was drawn in object space and clipped
         * off-screen. Untextured VP draws now render via the colour PSO. */
        if (s_d3d.vp_vb_mapped && s_d3d.vp_root_sig) {
            int vs_idx = vp_get_vs(s_d3d.current_rsx_state);
            vp_layout_begin(vs_idx);
            u32 rec = s_d3d.vp_vb_offset;
            rsx_chain_stage(&s_chain, RSX_CHAIN_S_VERTEX);
            u32 emitted = upload_quads_vp(s_d3d.current_rsx_state, first, count);
            rsx_chain_stage(&s_chain, RSX_CHAIN_S_RECORD);
            if (emitted && s_d3d.draw_count < MAX_DRAWS) {
                D3D12DrawRecord* dr = &s_d3d.draws[s_d3d.draw_count];
                dr->vb_byte_offset = rec; dr->vb_buf = 0;
                dr->vertex_count   = emitted;
                dr->index_count = 0;   /* record slots persist across frames */
                dr->topology       = RSX_TOPOLOGY_TRIANGLES;
                dr->textured       = s_d3d.tex_bound;
                dr->is_vp          = 1;
                dr->fp_addr = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0;
                dr->fp_snap = vp_fp_snap_for(dr->fp_addr);
                dr->fp_ctrl = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_control : 0;
                dr->cull = rsx_cull_key(s_d3d.current_rsx_state);
                dr->bias_key = rsx_polygon_offset_key(s_d3d.current_rsx_state);
                dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
                dr->cmask = rsx_record_color_masks(s_d3d.current_rsx_state);
                dr->alpha_ctl = 0;
                dr->alpha_ref_raw = 0;
                dr->fog_mode = dr->fog_p0 = dr->fog_p1 = 0;
                if (s_d3d.current_rsx_state) {
                    dr->alpha_ctl = ((s_d3d.current_rsx_state->alpha_test_enable ? 1u : 0u) << 16)
                                  | ((s_d3d.current_rsx_state->alpha_func & 0x07u) << 8)
                                  | (s_d3d.current_rsx_state->alpha_ref & 0xFFu);
                    dr->alpha_ref_raw = s_d3d.current_rsx_state->alpha_ref;
                    dr->fog_mode = s_d3d.current_rsx_state->fog_mode;
                    dr->fog_p0 = s_d3d.current_rsx_state->fog_param0;
                    dr->fog_p1 = s_d3d.current_rsx_state->fog_param1;
                }
                record_tex_copy(dr);
                dr->tex_slot = -1;
                dr->vs_idx = vs_idx;
                dr->vb_stride = s_vp_layout.stride;
                vs_idx = -1;   /* the record holds the cache reference now */
                dr->is_clear = 0;
                dr->blend = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_enable : 1;
                dr->blend_key = rsx_blend_key(s_d3d.current_rsx_state, dr->blend);
                dr->ds_key = rsx_depth_stencil_key(s_d3d.current_rsx_state);
                dr->stencil_ref = s_d3d.current_rsx_state
                    ? (s_d3d.current_rsx_state->stencil_ref & 0xFFu) : 0;
                if (rsx_env_once("BLENDDBG")) { static u32 seen[32]; static int ns=0;
                    u32 k = (dr->blend ? 0x80000000u : 0u) | dr->blend_key;
                    int f=0; for (int i=0;i<ns;i++) if (seen[i]==k) f=1;
                    if (!f && ns<32) { seen[ns++]=k;
                        fprintf(stderr, "[BLEND] enable=%d key=0x%X%c",
                                dr->blend, dr->blend_key, 10); } }
                dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt);
                dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
                dr->zeta_off = s_d3d.current_rsx_state
                    ? s_d3d.current_rsx_state->surface_zeta_offset : 0;
                /* Record slots persist across frames: a new record has no
                 * extra segment. The merge test compares the viewport
                 * (rule 7), so the viewport comes first. */
                dr->seg_first = dr->seg_count = dr->seg_verts = 0;
                if (s_d3d.current_rsx_state) {
                    dr->vp_x = s_d3d.current_rsx_state->viewport_x;
                    dr->vp_y = s_d3d.current_rsx_state->viewport_y;
                    dr->vp_w = s_d3d.current_rsx_state->viewport_w;
                    dr->vp_h = s_d3d.current_rsx_state->viewport_h;
                } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; }
                rsx_chain_stage(&s_chain, RSX_CHAIN_S_CAPTURE);
                cpu_surface_capture(dr);
                rsx_chain_stage(&s_chain, RSX_CHAIN_S_MERGE);
                if (vp_draw_merge(dr, first, count, 0, primitive)) { vp_vs_unref(dr->vs_idx); return; }
                rsx_chain_stage(&s_chain, RSX_CHAIN_S_SLOT);
                rsx_deform_capture(dr, first, count, 0, primitive, 0);
                vp_record_cb_reuse(s_d3d.draw_count, dr);
                s_d3d.draw_count++;
            }
            vp_vs_unref(vs_idx);
            return;
        }
        u32 record_offset = s_d3d.vb_offset;
        rsx_chain_stage(&s_chain, RSX_CHAIN_S_VERTEX);
        u32 emitted = upload_quads_from_rsx(first, count);
        rsx_chain_stage(&s_chain, RSX_CHAIN_S_RECORD);
        if (emitted == 0) return;
        if (s_d3d.draw_count < MAX_DRAWS) {
            s_d3d.draws[s_d3d.draw_count].vb_byte_offset = record_offset;
            s_d3d.draws[s_d3d.draw_count].vertex_count   = emitted;
            s_d3d.draws[s_d3d.draw_count].index_count = 0;
            s_d3d.draws[s_d3d.draw_count].topology       = RSX_TOPOLOGY_TRIANGLES;
            s_d3d.draws[s_d3d.draw_count].textured       = s_d3d.tex_bound;
            s_d3d.draws[s_d3d.draw_count].is_vp          = 0;
            s_d3d.draws[s_d3d.draw_count].is_clear       = 0;
            s_d3d.draws[s_d3d.draw_count].seg_first = s_d3d.draws[s_d3d.draw_count].seg_count =
                s_d3d.draws[s_d3d.draw_count].seg_verts = 0;   /* record slots persist across frames */
            s_d3d.draws[s_d3d.draw_count].rt_off         = 0;
            s_d3d.draw_count++;
        }
        return;
    }

    /* TRIANGLES (prim 5): same VP-path preference as quads -- the guest's
     * vertex program does the MVP transform (gcm/cube draws its cube this way);
     * the fixed-function fallback below applies no transform, so 3D geometry
     * ends up in object space (invisible/garbage). */
    /* Route TRIANGLES/STRIP/FAN through the VP path (sagemono: LBP draws
     * non-indexed strips/fans), but ONLY when the guest ACTUALLY HAS a vertex
     * program (flOw). The VP path transforms via the guest's VP microcode; with
     * no microcode loaded it transforms nothing and the draw silently produces
     * zero pixels (it also uploads to vp_vb, leaving the fixed-function vb empty).
     * Geometry already in clip space with no VP -- flOw's injected scene -- must
     * go down the fixed-function passthrough below instead. */
    if ((primitive == RSX_PRIMITIVE_TRIANGLES || primitive == RSX_PRIMITIVE_TRIANGLE_STRIP
         || primitive == RSX_PRIMITIVE_TRIANGLE_FAN) &&
        s_d3d.vp_vb_mapped && s_d3d.vp_root_sig &&
        s_d3d.current_rsx_state && s_d3d.current_rsx_state->vp_ucode_bytes >= 16) {
        int vs_idx = vp_get_vs(s_d3d.current_rsx_state);
        vp_layout_begin(vs_idx);
        const int vc_cont = vc_arr && primitive == RSX_PRIMITIVE_TRIANGLES &&
            s_d3d.draw_count && s_d3d.draws[s_d3d.draw_count - 1].vs_idx == vs_idx &&
            vp_triangle_can_merge(primitive, first, s_d3d.vp_vb_offset, 0, 1,
                                  s_d3d.draws[s_d3d.draw_count - 1].vb_buf == 0, 0);
        u32 rec = s_d3d.vp_vb_offset, rec_buf = 0;
        u32 emitted;
        rsx_chain_stage(&s_chain, RSX_CHAIN_S_VERTEX);
        const int strip_native = primitive == RSX_PRIMITIVE_TRIANGLE_STRIP &&
            count >= RSX_STRIP_NATIVE_MIN && strip_native_on();
        if (vc_arr) {
            const int bypass = vc_cont && s_d3d.draws[s_d3d.draw_count - 1].vb_buf == 0;
            const int kind = primitive == RSX_PRIMITIVE_TRIANGLES ? 0
                           : primitive == RSX_PRIMITIVE_TRIANGLE_STRIP ? (strip_native ? 3 : 1) : 2;
            emitted = vc_upload_arrays(s_d3d.current_rsx_state, first, count, kind, bypass, &rec, &rec_buf);
        } else {
            emitted = (primitive == RSX_PRIMITIVE_TRIANGLES || strip_native)
                ? upload_tris_vp(s_d3d.current_rsx_state, first, count)
                : upload_strip_vp(s_d3d.current_rsx_state, first, count, primitive == RSX_PRIMITIVE_TRIANGLE_FAN);
        }
        /* RSX splits one primitive stream across several DRAW_ARRAYS entries
         * inside a single BEGIN/END (each carries at most 256 vertices), and the
         * hardware concatenates them before assembling primitives. Recording a
         * draw per batch instead regroups the triangles: this title's tub mesh
         * arrives as 128 then 256,256,..., neither a multiple of 3, so every
         * batch after the first was assembled one vertex out of phase -- which
         * rendered as spike triangles with a zero texcoord along the tub rim.
         * The batches land contiguously in the vertex buffer, so extending the
         * previous record is all that is needed to restore the stream. */
        rsx_chain_stage(&s_chain, RSX_CHAIN_S_MERGE);
        if (emitted && vp_triangle_can_merge(primitive, first, rec, rec_buf, 1, 1, 0)) {
            D3D12DrawRecord* prev = &s_d3d.draws[s_d3d.draw_count - 1];
            const u32 prior_vertices = prev->vertex_count;
            prev->vertex_count += emitted;
            s_d3d.merge_first_end = first + count;
            rsx_deform_capture(prev, first, count, 0, primitive, prior_vertices);
            vp_vs_unref(vs_idx);
            return;
        }
        if (emitted && vc_cont) {
            D3D12DrawRecord* prev = &s_d3d.draws[s_d3d.draw_count - 1];
            const u32 prior_vertices = prev->vertex_count;
            vc_join_run(rec, rec_buf, emitted);
            s_d3d.merge_first_end = first + count;
            rsx_deform_capture(prev, first, count, 0, primitive, prior_vertices);
            vp_vs_unref(vs_idx);
            return;
        }
        rsx_chain_stage(&s_chain, RSX_CHAIN_S_RECORD);
        if (emitted && s_d3d.draw_count < MAX_DRAWS) {
            D3D12DrawRecord* dr = &s_d3d.draws[s_d3d.draw_count];
            dr->vb_byte_offset = rec; dr->vb_buf = rec_buf;
            dr->vertex_count   = emitted;
            dr->index_count = 0;
            dr->topology       = strip_native ? RSX_TOPOLOGY_TRIANGLE_STRIP : RSX_TOPOLOGY_TRIANGLES;
            if (strip_native) {
                static u32 strip_records;
                if ((++strip_records & 0xffffu) == 1)
                    fprintf(stderr, "[rsx-strip] records=%u vertices=%u\n", strip_records, emitted);
            }
            dr->textured       = s_d3d.tex_bound;
            dr->is_vp          = 1;
            dr->fp_addr = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0;
            dr->fp_snap = vp_fp_snap_for(dr->fp_addr);
            dr->fp_ctrl = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_control : 0;
            dr->cull = rsx_cull_key(s_d3d.current_rsx_state);
            dr->bias_key = rsx_polygon_offset_key(s_d3d.current_rsx_state);
            dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
            dr->cmask = rsx_record_color_masks(s_d3d.current_rsx_state);
            dr->alpha_ctl = 0;
            dr->alpha_ref_raw = 0;
            dr->fog_mode = dr->fog_p0 = dr->fog_p1 = 0;
            if (s_d3d.current_rsx_state) {
                dr->alpha_ctl = ((s_d3d.current_rsx_state->alpha_test_enable ? 1u : 0u) << 16)
                              | ((s_d3d.current_rsx_state->alpha_func & 0x07u) << 8)
                              | (s_d3d.current_rsx_state->alpha_ref & 0xFFu);
                dr->alpha_ref_raw = s_d3d.current_rsx_state->alpha_ref;
                dr->fog_mode = s_d3d.current_rsx_state->fog_mode;
                dr->fog_p0 = s_d3d.current_rsx_state->fog_param0;
                dr->fog_p1 = s_d3d.current_rsx_state->fog_param1;
            }
            record_tex_copy(dr);
            dr->tex_slot = -1;
            dr->vs_idx = vs_idx;
            dr->vb_stride = s_vp_layout.stride;
            vs_idx = -1;   /* the record holds the cache reference now */
            dr->is_clear = 0;   /* record slots persist across frames (only
                                 * draw_count resets); a slot that held an
                                 * offscreen CLEAR must not replay this draw
                                 * as a clear -- the indexed path already
                                 * resets this at its record site. */
            /* The tri/strip/fan record site used to leave vs_idx holding the
             * PREVIOUS frame's value for this record index (QUADS and the
             * indexed path both resolve it). Replay built each draw's PSO from
             * that stale slot's vertex program, so any draw-list reorder (menu
             * -> ticket screen) transformed art with a foreign VP and lost it,
             * while the quad-drawn fonts kept their correct one. */
            dr->blend = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_enable : 1;
            dr->blend_key = rsx_blend_key(s_d3d.current_rsx_state, dr->blend);
            dr->ds_key = rsx_depth_stencil_key(s_d3d.current_rsx_state);
            dr->stencil_ref = s_d3d.current_rsx_state
                ? (s_d3d.current_rsx_state->stencil_ref & 0xFFu) : 0;
            dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt);
            dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
            dr->zeta_off = s_d3d.current_rsx_state
                ? s_d3d.current_rsx_state->surface_zeta_offset : 0;
            /* Record slots persist across frames: a new record has no
             * extra segment. The merge test compares the viewport
             * (rule 7), so the viewport comes first. */
            dr->seg_first = dr->seg_count = dr->seg_verts = 0;
            if (s_d3d.current_rsx_state) {
                dr->vp_x = s_d3d.current_rsx_state->viewport_x;
                dr->vp_y = s_d3d.current_rsx_state->viewport_y;
                dr->vp_w = s_d3d.current_rsx_state->viewport_w;
                dr->vp_h = s_d3d.current_rsx_state->viewport_h;
            } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; }
            rsx_chain_stage(&s_chain, RSX_CHAIN_S_CAPTURE);
            cpu_surface_capture(dr);
            rsx_chain_stage(&s_chain, RSX_CHAIN_S_MERGE);
            if (vp_draw_merge(dr, first, count, 0, primitive)) { vp_vs_unref(dr->vs_idx); return; }
            rsx_chain_stage(&s_chain, RSX_CHAIN_S_SLOT);
            rsx_deform_capture(dr, first, count, 0, primitive, 0);
            vp_record_cb_reuse(s_d3d.draw_count, dr);
            s_d3d.draw_count++;
            /* Anchor for merging the next DRAW_ARRAYS batch of this stream. */
            s_d3d.merge_prev_draw  = (primitive == RSX_PRIMITIVE_TRIANGLES);
            s_d3d.merge_first_end  = first + count;
        }
        vp_vs_unref(vs_idx);
        return;
    }
    s_d3d.merge_prev_draw = 0;   /* any other primitive breaks the stream */

    u32 topo = (u32)rsx_primitive_topology(primitive);
    if (topo == RSX_TOPOLOGY_UNSUPPORTED) {
        /* Other primitives still needing index-buffer conversion
         * (line loops, triangle fans) — skip rather than draw wrong. */
        static int s_skipped_nontri = 0;
        if (s_skipped_nontri < 3) {
            printf("[D3D12] draw_arrays: skipping prim=%u (needs index conversion)\n",
                   primitive);
            s_skipped_nontri++;
        }
        return;
    }

    u32 record_offset = s_d3d.vb_offset;
    rsx_chain_stage(&s_chain, RSX_CHAIN_S_VERTEX);
    u32 actual_count  = upload_vertices_from_rsx(first, count);
    rsx_chain_stage(&s_chain, RSX_CHAIN_S_RECORD);
    if (actual_count == 0) return;

    if (s_d3d.draw_count < MAX_DRAWS) {
        s_d3d.draws[s_d3d.draw_count].vb_byte_offset = record_offset;
        s_d3d.draws[s_d3d.draw_count].vertex_count   = actual_count;
        s_d3d.draws[s_d3d.draw_count].index_count = 0;
        s_d3d.draws[s_d3d.draw_count].topology       = topo;
        s_d3d.draws[s_d3d.draw_count].textured       = 0;
        s_d3d.draws[s_d3d.draw_count].is_vp          = 0;
        s_d3d.draws[s_d3d.draw_count].is_clear       = 0;
        s_d3d.draws[s_d3d.draw_count].seg_first = s_d3d.draws[s_d3d.draw_count].seg_count =
            s_d3d.draws[s_d3d.draw_count].seg_verts = 0;   /* record slots persist across frames */
        s_d3d.draws[s_d3d.draw_count].rt_off         = 0;
        s_d3d.draw_count++;
    }
}

static void d3d12_draw_indexed(void* ud, u32 primitive, u32 first, u32 count)
{
    /* RSX_LIVE_FEED_DBG=1: pair with the [feed] method counts so "the FIFO
     * carries no draw batches" can be checked against "the backend is told
     * to draw" in the same run. */
    { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
      if (dbg) { static long long n = 0;
          if (((++n) % 20000) == 0)
              printf("[backend] indexed callbacks=%lld (prim=%u count=%u)\n", n, primitive, count), fflush(stdout); } }
    (void)ud;
    static int log_count = 0;
    if (log_count < 8) {
        printf("[D3D12] draw_indexed(prim=%u, first=%u, count=%u)\n",
               primitive, first, count);
        log_count++;
    }
    if (!s_d3d.pipeline_ready) return;
    if (count == 0 || count > MAX_VERTICES) return;
    if (!s_d3d.vp_vb_mapped || !s_d3d.vp_root_sig) return;

    /* Expand through the VP path (indices resolved CPU-side): QUADS -> two
     * triangles per quad, TRIANGLES straight through, STRIP/FAN -> triangle
     * list. Other primitives are skipped rather than drawn wrong. */
    u32 emitted = 0;
    if (primitive != RSX_PRIMITIVE_QUADS && primitive != RSX_PRIMITIVE_TRIANGLES &&
        primitive != RSX_PRIMITIVE_TRIANGLE_STRIP && primitive != RSX_PRIMITIVE_TRIANGLE_FAN) {
        static int _skip = 0;
        if (_skip++ < 3)
            printf("[D3D12] draw_indexed: skipping prim=%u (not wired)\n", primitive);
        return;
    }
    const int vc = primitive != RSX_PRIMITIVE_QUADS && vc_enabled();
    int vs_idx = -1;
    int can_merge_pre = 0;
    /* Select the final VP layout before the merge and capacity check.
     * An arena-backed continuation resolves its final buffer position during upload. */
    if (primitive == RSX_PRIMITIVE_TRIANGLES && s_d3d.merge_prev_draw &&
        s_d3d.draw_count && s_d3d.merge_first_end == first) {
        vs_idx = vp_get_vs(s_d3d.current_rsx_state);
        vp_layout_begin(vs_idx);
        const int check_pos = !vc || s_d3d.draws[s_d3d.draw_count - 1].vb_buf == 0;
        can_merge_pre = vp_triangle_can_merge(primitive, first, s_d3d.vp_vb_offset, 0, 0, check_pos, 0) &&
            s_d3d.draws[s_d3d.draw_count - 1].vs_idx == vs_idx;
    }
    if (!can_merge_pre) {
        vp_vs_unref(vs_idx);
        ensure_draw_record_capacity();
        vs_idx = vp_get_vs(s_d3d.current_rsx_state);
        vp_layout_begin(vs_idx);
    }
    /* RSX_VP_RAW=1 (stage D0): the raw region and the index list of an
     * admitted strip or fan come first; the upload of today follows. */
    if (vp_raw_on())
        upload_strip_vp_raw(s_d3d.current_rsx_state, first, count, primitive, s_d3d.draw_count);
    const int vc_cont = vc && can_merge_pre;
    u32 rec = s_d3d.vp_vb_offset, rec_buf = 0;
    /* RSX_VP_IDXBUF strips and fans store their vertices after their index data. */
    const rsx_vp_index_upload* range = NULL;
    rsx_chain_stage(&s_chain, RSX_CHAIN_S_VERTEX);
    if (primitive == RSX_PRIMITIVE_QUADS)             emitted = upload_quads_vp_indexed(s_d3d.current_rsx_state, first, count);
    else if (vc) {
        /* A continuation of a ring record stays in the ring: contiguous. */
        const int bypass = vc_cont && s_d3d.draws[s_d3d.draw_count - 1].vb_buf == 0;
        const int kind = primitive == RSX_PRIMITIVE_TRIANGLES ? 0 : primitive == RSX_PRIMITIVE_TRIANGLE_STRIP ? 1 : 2;
        emitted = vc_upload(s_d3d.current_rsx_state, first, count, kind, bypass, &rec, &rec_buf);
    }
    else if (primitive == RSX_PRIMITIVE_TRIANGLES)    emitted = upload_tris_vp_indexed(s_d3d.current_rsx_state, first, count);
    else if (vp_idxbuf_on()) {
        range = upload_strip_vp_idxbuf(s_d3d.current_rsx_state, first, count, primitive == RSX_PRIMITIVE_TRIANGLE_FAN);
        if (range) {
            rec = range->vertex_offset;
            emitted = range->vertices;
            ++s_vp_idx_draws;
            s_vp_idx_vertices += emitted;
            s_vp_idx_indices += range->index_count;
            s_vp_idx_wide += range->index_bytes == 4u;
        }
    }
    else if (primitive == RSX_PRIMITIVE_TRIANGLE_STRIP) emitted = upload_strip_vp_indexed(s_d3d.current_rsx_state, first, count, 0);
    else                                              emitted = upload_strip_vp_indexed(s_d3d.current_rsx_state, first, count, 1);
    /* Same BEGIN/END batch concatenation as the non-indexed path: this title's
     * fluid arrives as ~3000 DRAW_INDEX_ARRAY batches of 256, and 256 is not a
     * multiple of 3, so every batch after the first assembled out of phase. */
    rsx_chain_stage(&s_chain, RSX_CHAIN_S_MERGE);
    if (emitted && can_merge_pre && vp_triangle_can_merge(primitive, first, rec, rec_buf, 0, 1, range ? range->index_count : 0)) {
        D3D12DrawRecord* prev = &s_d3d.draws[s_d3d.draw_count - 1];
        const u32 prior_vertices = prev->vertex_count;
        prev->vertex_count += emitted;
        s_d3d.merge_first_end = first + count;
        rsx_deform_capture(prev, first, count, 1, primitive, prior_vertices);
        vp_vs_unref(vs_idx);
        return;
    }
    if (emitted && vc_cont) {
        D3D12DrawRecord* prev = &s_d3d.draws[s_d3d.draw_count - 1];
        const u32 prior_vertices = prev->vertex_count;
        vc_join_run(rec, rec_buf, emitted);
        s_d3d.merge_first_end = first + count;
        rsx_deform_capture(prev, first, count, 1, primitive, prior_vertices);
        vp_vs_unref(vs_idx);
        return;
    }
    rsx_chain_stage(&s_chain, RSX_CHAIN_S_RECORD);
    if (emitted && s_d3d.draw_count < MAX_DRAWS) {
        D3D12DrawRecord* dr = &s_d3d.draws[s_d3d.draw_count];
        dr->vb_byte_offset = rec; dr->vb_buf = rec_buf;
        dr->vertex_count   = emitted;
        dr->index_offset   = range ? range->index_offset : 0;
        dr->index_count    = range ? range->index_count : 0;
        dr->index_bytes    = range ? range->index_bytes : 0;
        dr->topology       = RSX_TOPOLOGY_TRIANGLES;
        dr->textured       = s_d3d.tex_bound;
        dr->is_vp          = 1;
        dr->fp_addr = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0;
        dr->fp_snap = vp_fp_snap_for(dr->fp_addr);
        dr->fp_ctrl = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_control : 0;
        dr->cull = rsx_cull_key(s_d3d.current_rsx_state);
        dr->bias_key = rsx_polygon_offset_key(s_d3d.current_rsx_state);
        dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
        dr->cmask = rsx_record_color_masks(s_d3d.current_rsx_state);
        dr->alpha_ctl = 0;
        dr->alpha_ref_raw = 0;
        dr->fog_mode = dr->fog_p0 = dr->fog_p1 = 0;
        if (s_d3d.current_rsx_state) {
            dr->alpha_ctl = ((s_d3d.current_rsx_state->alpha_test_enable ? 1u : 0u) << 16)
                          | ((s_d3d.current_rsx_state->alpha_func & 0x07u) << 8)
                          | (s_d3d.current_rsx_state->alpha_ref & 0xFFu);
            dr->alpha_ref_raw = s_d3d.current_rsx_state->alpha_ref;
            dr->fog_mode = s_d3d.current_rsx_state->fog_mode;
            dr->fog_p0 = s_d3d.current_rsx_state->fog_param0;
            dr->fog_p1 = s_d3d.current_rsx_state->fog_param1;
        }
        record_tex_copy(dr);
        dr->tex_slot = -1;
        dr->vs_idx = vs_idx;
        dr->vb_stride = s_vp_layout.stride;
        vs_idx = -1;   /* the record holds the cache reference now */
        dr->is_clear = 0;
        dr->blend = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_enable : 1;
        dr->blend_key = rsx_blend_key(s_d3d.current_rsx_state, dr->blend);
        dr->ds_key = rsx_depth_stencil_key(s_d3d.current_rsx_state);
        dr->stencil_ref = s_d3d.current_rsx_state
            ? (s_d3d.current_rsx_state->stencil_ref & 0xFFu) : 0;
        dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt);
        dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
        dr->zeta_off = s_d3d.current_rsx_state
            ? s_d3d.current_rsx_state->surface_zeta_offset : 0;
        /* Record slots persist across frames: a new record has no extra
         * segment. The merge test compares the viewport (rule 7), so the
         * viewport comes first. */
        dr->seg_first = dr->seg_count = dr->seg_verts = 0;
        if (s_d3d.current_rsx_state) {
            dr->vp_x = s_d3d.current_rsx_state->viewport_x;
            dr->vp_y = s_d3d.current_rsx_state->viewport_y;
            dr->vp_w = s_d3d.current_rsx_state->viewport_w;
            dr->vp_h = s_d3d.current_rsx_state->viewport_h;
        } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; }
        rsx_chain_stage(&s_chain, RSX_CHAIN_S_CAPTURE);
        cpu_surface_capture(dr);
        rsx_chain_stage(&s_chain, RSX_CHAIN_S_MERGE);
        if (vp_draw_merge(dr, first, count, 1, primitive)) { vp_vs_unref(dr->vs_idx); return; }
        rsx_chain_stage(&s_chain, RSX_CHAIN_S_SLOT);
        rsx_deform_capture(dr, first, count, 1, primitive, 0);
        vp_record_cb_reuse(s_d3d.draw_count, dr);
        s_d3d.draw_count++;
        /* Anchor for merging the next batch of this indexed stream. */
        s_d3d.merge_prev_draw = (primitive == RSX_PRIMITIVE_TRIANGLES);
        s_d3d.merge_first_end = first + count;
    }
    vp_vs_unref(vs_idx);
}

static void d3d12_bind_texture(void* ud, u32 unit, const rsx_texture_state* tex)
{
    (void)ud;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);

    u32 width  = (tex->image_rect >> 16) & 0xFFFF;
    u32 height = tex->image_rect & 0xFFFF;
    u32 format = (tex->format >> 8) & 0xFF;
    u32 offset = tex->offset;
    /* CUBEDBG=1: NV4097_SET_TEXTURE_FORMAT bit 2 is the cubemap flag, and the
     * line above throws it away with the rest of the low byte. Nothing in this
     * backend handles cube textures, so a cubemap bound for an environment
     * reflection is sampled as a plain 2D image -- which is what the chrome
     * faucet's black patches and banded escutcheons look like. */
    { static int cd = -1;
      if (cd < 0) { const char* e = getenv("CUBEDBG"); cd = e ? atoi(e) : 0; }
      if (cd && (tex->format & 4)) {
          static u32 seen[8]; static int ns = 0; int known = 0;
          for (int k = 0; k < ns; k++) if (seen[k] == offset) known = 1;
          if (!known && ns < 8) { seen[ns++] = offset;
              fprintf(stderr, "[CUBE] unit=%u offset=0x%08X %ux%u fmt=0x%02X"
                              " raw_format=0x%08X (cubemap bit SET)%c",
                      unit, offset, width, height, format, tex->format, 10); }
      } }

    static int log_count = 0;
    if (log_count < 10) {
        printf("[D3D12] bind_texture(unit=%u, offset=0x%X, fmt=0x%02X, %ux%u)\n",
               unit, offset, format, width, height);
        log_count++;
    }
    /* MOVIE_BIND=1: trace movie-plane binds (640x360 Y / 320x180 U/V) with the
     * resolved EA + a content probe -- used to diagnose the Bink frame-buffer
     * ring mismatch (the draw binds a cleared buffer 0x4D80 before the one the
     * decoder actually fills). */
    if (rsx_env_once("MOVIE_BIND") &&
        ((width == 640 && height == 360) || (width == 320 && height == 180))) {
        extern u32 cellGcmResolveLocated(int local, u32 offset);
        static int _mv = 0; if (_mv++ < 24) {
            /* Resolve the SAME raw offset both ways -- as LOCAL (VRAM) and as MAIN
             * (IO-mapped) -- and count nonzero bytes over the whole plane for each.
             * If the plane the game declares (loc bits fmt&3) is zero but the OTHER
             * pool has content, the decoder wrote to a different memory space than
             * our texture resolve picked (the local-vs-main mismatch). */
            u32 loc = tex->format & 3;               /* 1=LOCAL, 2=MAIN */
            u32 ea_loc  = cellGcmResolveLocated(1, offset);
            u32 ea_main = cellGcmResolveLocated(0, offset);
            u32 plane = width * height;
            u32 nz_loc = 0, nz_main = 0;
            if (vm_base) for (u32 i = 0; i < plane; i += 137) {
                if (vm_base[ea_loc  + i]) nz_loc++;
                if (vm_base[ea_main + i]) nz_main++;
            }
            fprintf(stderr, "[mv-bind] unit=%u fmt=0x%02X loc=%u %ux%u off=0x%X | LOCAL ea=0x%08X nz=%u | MAIN ea=0x%08X nz=%u\n",
                    unit, format, loc, width, height, offset,
                    ea_loc, nz_loc, ea_main, nz_main);
        }
    }

    if (!vm_base || width == 0 || height == 0) return;

    /* Record the currently-bound atlas so subsequent quad draws sample it. The
     * actual GPU upload happens in render_frame (we have no open command list
     * here). Only the 8-bit single-channel font atlas (B8, RSX fmt base 0x81 /
     * as-seen 0xA1 with the LN flag) is wired up so far; other formats fall
     * back to untextured. */
    u32 base_fmt = format & 0x9F;   /* strip LN(0x20)/UN(0x40) flags */
    /* VP path: record the latest bound texture on EVERY unit, whatever the
     * format. The old format gate here silently dropped binds the upload
     * path cannot decode (a DEPTH24_D8 mask as 0xB0, an XY16F pair as 0xBF)
     * -- including units whose raw offset matched a live offscreen RT, which
     * the sampler path serves format-independently; those draws sampled a
     * NULL SRV and rendered black. Formats the upload cannot decode now end
     * at a TEX_BINDDBG line instead of vanishing at record time. Location
     * bits (format[1:0]): 1 = LOCAL, 2 = MAIN. */
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    if (unit < 16) {
        /* TEX_RESOLVE_AUTO=1: resolve through the page tables (local-page map
         * then IO table) instead of trusting the format's location bits. A
         * texture the guest built in main memory but tagged local resolves to
         * untouched VRAM and samples as all-zero -- geometry renders, flat. */
        { static int _ra = -1; if (_ra < 0) _ra = getenv("TEX_RESOLVE_AUTO") ? 1 : 0;
          extern u32 cellGcmResolveIO(u32);
          u32 _r = 0;
          if (_ra) _r = cellGcmResolveIO(offset);          /* IO table first */
          if (!_r) _r = cellGcmResolveLocated((tex->format & 3) == 1, offset);
          /* TEX_PROBE=1: the location bits are not always right. This title
           * binds its menu textures with a location that resolves into main
           * memory, where the bytes are all zero, while the same raw offset
           * resolved as LOCAL lands on real data -- so 100k menu draws sample
           * black and the menu never appears. When the chosen resolution is
           * empty over a sample and the other one is not, take the other. */
          { static int _tp = -1;
            if (_tp < 0) _tp = getenv("TEX_PROBE") ? 1 : 0;
            if (_tp && vm_base && _r) {
                u32 alt = cellGcmResolveLocated((tex->format & 3) != 1, offset);
                if (alt && alt != _r && alt < 0xE0000000u && _r < 0xE0000000u) {
                    u32 span = width * height / 2;
                    if (span > 4096) span = 4096;
                    u32 nz_r = 0, nz_a = 0;
                    for (u32 i = 0; i < span; i += 7) {
                        if (vm_base[_r  + i]) nz_r++;
                        if (vm_base[alt + i]) nz_a++;
                    }
                    if (nz_r == 0 && nz_a > 0) {
                        static u32 seen[32]; static int ns = 0; int known = 0;
                        for (int k = 0; k < ns; k++) if (seen[k] == offset) known = 1;
                        if (!known && ns < 32) { seen[ns++] = offset;
                            fprintf(stderr, "[TEX_PROBE] 0x%08X: %s empty, using %s"
                                            " (%u non-zero)%c", offset,
                                    ((tex->format & 3) == 1) ? "local" : "main",
                                    ((tex->format & 3) == 1) ? "main" : "local",
                                    nz_a, 10); }
                        _r = alt;
                    }
                }
            } }
          s_d3d.cur_texs[unit].off = _r; }
        s_d3d.cur_texs[unit].raw = offset;
        s_d3d.cur_texs[unit].w = width; s_d3d.cur_texs[unit].h = height;
        s_d3d.cur_texs[unit].fmt = format;   /* full byte: LN(0x20)/UN(0x40) kept */
        s_d3d.cur_texs[unit].ctrl1 = tex->control1;
        s_d3d.cur_texs[unit].cube  = (tex->format & 4) ? 1 : 0;
        s_d3d.cur_texs[unit].mips  = (tex->format >> 16) & 0xFFFFu;
        /* Dimension is SET_TEXTURE_FORMAT bits 4..7 (1/2/3); a 3D volume's
         * depth is CONTROL3 bits 20..31. */
        s_d3d.cur_texs[unit].depth = ((tex->format >> 4) & 0xFu) == 3u && (tex->control3 >> 20)
                                   ? (tex->control3 >> 20) : 1u;
        if (rsx_env_once("TEXFMTDBG")) { static u32 seen[64]; static int ns=0;
            u32 k = (unit<<24) | (((tex->format>>8) & 0xFFu)<<16) | (width & 0xFFFFu);
            int f=0; for (int i=0;i<ns;i++) if (seen[i]==k) f=1;
            if (!f && ns < 64) { seen[ns++]=k;
                fprintf(stderr, "[TEXFMT] unit=%u fmt=0x%02X %ux%u mips=%u cube=%d off=0x%X%c",
                        unit, (tex->format >> 8) & 0xFFu, width, height,
                        (tex->format>>16)&0xFFFFu, (tex->format&4)?1:0, offset, 10); } }
        s_d3d.cur_texs[unit].set = 1;
    }
    if (base_fmt == 0x81 /* B8 */) {
        s_d3d.tex_src_offset = cellGcmResolveLocated((tex->format & 3) == 1, offset);
        if (s_d3d.tex_w != width || s_d3d.tex_h != height) {
            /* dims changed -> resource must be (re)created in render_frame */
            s_d3d.tex_ready = 0;
            s_d3d.tex_pending = 0;
        }
        s_d3d.tex_w     = width;
        s_d3d.tex_h     = height;
        s_d3d.tex_bound = 1;
        s_d3d.tex_dirty = 1;
    } else {
        s_d3d.tex_bound = 0;
    }
}

static void d3d12_set_vertex_attribs(void* ud, const rsx_state* state)
{
    (void)ud;
    s_d3d.current_rsx_state = state;

    /* Log enabled vertex attributes for debugging. RSX_VTXDBG=<N> raises the
     * cap: the fixed 5 were all consumed by boot-time setup, so the layouts the
     * real draws use were never printed. */
    static int log_count = 0, log_cap = -1;
    if (log_cap < 0) { const char* e = getenv("RSX_VTXDBG"); log_cap = e ? atoi(e) : 5; }
    if (log_count < log_cap) {
        printf("[D3D12] set_vertex_attribs:\n");
        for (int i = 0; i < 16; i++) {
            const rsx_vertex_attrib* a = &state->vertex_attribs[i];
            if (a->enabled) {
                const char* type_name = "?";
                switch (a->type) {
                case 1: type_name = "snorm16"; break;
                case 2: type_name = "float32"; break;
                case 3: type_name = "float16"; break;
                case 4: type_name = "ubyte"; break;
                case 5: type_name = "s16"; break;
                case 7: type_name = "ubyte256"; break;
                }
                printf("  attrib[%d]: %s x%u, stride=%u, offset=0x%X\n",
                       i, type_name, a->size, a->stride, a->offset);
            }
        }
        log_count++;
    }
}

static void d3d12_set_shader(void* ud, const rsx_state* state)
{
    (void)ud;
    s_d3d.current_rsx_state = state;

    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_shader: fp_addr=0x%08X, vp_load=%u, output_mask=0x%08X\n",
               state->fragment_program_addr, state->transform_program_load,
               state->vertex_attrib_output_mask);
        log_count++;
    }
    /* Content-addressed FP identity: this dirty flush fires between the
     * SET_SHADER_PROGRAM that binds a fragment program and the first draw
     * that uses it, in command-stream order -- the earliest point where the
     * ucode bytes are guaranteed resident. Snapshot them here so the PSO
     * build and the b1 constant record hash/decompile/collect the BOUND
     * program even after the guest recycles the ucode address for the next
     * pass. (shader_dirty is also raised by VP-only writes; snapshot only on
     * an actual fragment-program change.) */
    {
        extern u32 cellGcmResolveLocated(int local, u32 offset);
        static u32 last_prog = 0xFFFFFFFFu;
        u32 prog = state->shader_program;
        if (prog != last_prog) {
            last_prog = prog;
            if (prog)
                vp_fp_snap_take(cellGcmResolveLocated((prog & 0x3u) == 1,
                                                      prog & ~0x3u));
        }
    }
}

static void d3d12_set_blend(void* ud, const rsx_state* state)
{
    (void)ud;
    /* TODO: modify PSO blend state or use dynamic state.
     * D3D12 requires PSO recreation for blend state changes,
     * so we'd need a PSO cache keyed by blend configuration. */
    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_blend(enable=%d, sfactor=0x%X, dfactor=0x%X)\n",
               state->blend_enable, state->blend_sfactor, state->blend_dfactor);
        log_count++;
    }
}

static void d3d12_set_depth_stencil(void* ud, const rsx_state* state)
{
    /* Log-only by design: depth/stencil is consumed per draw through
     * rsx_depth_stencil_key -> the vp FP PSO cache (see vp_get_fp_pso),
     * which is where D3D12 wants it -- state changes require a new PSO. */
    (void)ud;
    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_depth_stencil(depth=%d, stencil=%d, func=0x%X)\n",
               state->depth_test_enable, state->stencil_test_enable,
               state->depth_func);
        log_count++;
    }
}

/* ---------------------------------------------------------------------------
 * Backend registration
 * -----------------------------------------------------------------------*/

static rsx_backend s_d3d12_backend = {0};

/* ---------------------------------------------------------------------------
 * Public API
 * -----------------------------------------------------------------------*/

static void release_d3d12_core_resources(void)
{
    if (s_d3d.vertex_buffer) {
        if (s_d3d.vb_mapped) {
            s_d3d.vertex_buffer->lpVtbl->Unmap(s_d3d.vertex_buffer, 0, NULL);
            s_d3d.vb_mapped = NULL;
        }
        s_d3d.vertex_buffer->lpVtbl->Release(s_d3d.vertex_buffer);
        s_d3d.vertex_buffer = NULL;
    }
    if (s_d3d.pipeline_state)        { s_d3d.pipeline_state->lpVtbl->Release(s_d3d.pipeline_state); s_d3d.pipeline_state = NULL; }
    if (s_d3d.pipeline_state_lines)  { s_d3d.pipeline_state_lines->lpVtbl->Release(s_d3d.pipeline_state_lines); s_d3d.pipeline_state_lines = NULL; }
    if (s_d3d.pipeline_state_points) { s_d3d.pipeline_state_points->lpVtbl->Release(s_d3d.pipeline_state_points); s_d3d.pipeline_state_points = NULL; }
    if (s_d3d.pipeline_state_vp)     { s_d3d.pipeline_state_vp->lpVtbl->Release(s_d3d.pipeline_state_vp); s_d3d.pipeline_state_vp = NULL; }
    if (s_d3d.pipeline_state_vp_color) { s_d3d.pipeline_state_vp_color->lpVtbl->Release(s_d3d.pipeline_state_vp_color); s_d3d.pipeline_state_vp_color = NULL; }
    if (s_d3d.pipeline_state_vp_no_depth) { s_d3d.pipeline_state_vp_no_depth->lpVtbl->Release(s_d3d.pipeline_state_vp_no_depth); s_d3d.pipeline_state_vp_no_depth = NULL; }
    if (s_d3d.pipeline_state_vp_color_no_depth) { s_d3d.pipeline_state_vp_color_no_depth->lpVtbl->Release(s_d3d.pipeline_state_vp_color_no_depth); s_d3d.pipeline_state_vp_color_no_depth = NULL; }
    rsx_d3d12_depth_release(&s_d3d.depth_cache);
    if (s_d3d.depth_buffer) { s_d3d.depth_buffer->lpVtbl->Release(s_d3d.depth_buffer); s_d3d.depth_buffer = NULL; }
    if (s_d3d.dsv_heap)     { s_d3d.dsv_heap->lpVtbl->Release(s_d3d.dsv_heap); s_d3d.dsv_heap = NULL; }
    if (s_d3d.root_signature) { s_d3d.root_signature->lpVtbl->Release(s_d3d.root_signature); s_d3d.root_signature = NULL; }
    if (s_d3d.fence) { s_d3d.fence->lpVtbl->Release(s_d3d.fence); s_d3d.fence = NULL; }
    if (s_d3d.fence_event) { CloseHandle(s_d3d.fence_event); s_d3d.fence_event = NULL; }
    if (s_d3d.cmd_list) { s_d3d.cmd_list->lpVtbl->Release(s_d3d.cmd_list); s_d3d.cmd_list = NULL; }
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        if (s_d3d.cmd_allocators[i]) { s_d3d.cmd_allocators[i]->lpVtbl->Release(s_d3d.cmd_allocators[i]); s_d3d.cmd_allocators[i] = NULL; }
        if (s_d3d.render_targets[i]) { s_d3d.render_targets[i]->lpVtbl->Release(s_d3d.render_targets[i]); s_d3d.render_targets[i] = NULL; }
    }
    if (s_d3d.rtv_heap) { s_d3d.rtv_heap->lpVtbl->Release(s_d3d.rtv_heap); s_d3d.rtv_heap = NULL; }
    if (s_d3d.swap_chain) { s_d3d.swap_chain->lpVtbl->Release(s_d3d.swap_chain); s_d3d.swap_chain = NULL; }
    if (s_d3d.cmd_queue) { s_d3d.cmd_queue->lpVtbl->Release(s_d3d.cmd_queue); s_d3d.cmd_queue = NULL; }
    if (s_d3d.device) { s_d3d.device->lpVtbl->Release(s_d3d.device); s_d3d.device = NULL; }
    if (s_d3d.hwnd) { DestroyWindow(s_d3d.hwnd); s_d3d.hwnd = NULL; }
}

/* The draw callbacks with the pass timer: the time of each callback goes to
 * the pass of its record. */
static void d3d12_draw_arrays_timed(void* ud, u32 primitive, u32 first, u32 count)
{
    d3d12_draw_arrays(ud, primitive, first, count);
    pass_capture_end(primitive);
}
static void d3d12_draw_indexed_timed(void* ud, u32 primitive, u32 first, u32 count)
{
    d3d12_draw_indexed(ud, primitive, first, count);
    pass_capture_end(primitive);
}
/* The draw callbacks with the chain record: the time inside each callback
 * and the time from one callback to the next go to the batch row. The pass
 * timer stays optional. */
static void d3d12_draw_arrays_chain(void* ud, u32 primitive, u32 first, u32 count)
{
    rsx_chain_callback_begin(&s_chain, s_d3d.draw_count);
    if (pass_profile_on()) d3d12_draw_arrays_timed(ud, primitive, first, count);
    else d3d12_draw_arrays(ud, primitive, first, count);
    if (s_chain.collect && pass_profile_on()) s_chain.capture_stamp = s_pass_capture_t0;
    rsx_chain_callback_end(&s_chain, s_d3d.draw_count);
}
static void d3d12_draw_indexed_chain(void* ud, u32 primitive, u32 first, u32 count)
{
    rsx_chain_callback_begin(&s_chain, s_d3d.draw_count);
    if (pass_profile_on()) d3d12_draw_indexed_timed(ud, primitive, first, count);
    else d3d12_draw_indexed(ud, primitive, first, count);
    if (s_chain.collect && pass_profile_on()) s_chain.capture_stamp = s_pass_capture_t0;
    rsx_chain_callback_end(&s_chain, s_d3d.draw_count);
}
int rsx_d3d12_backend_init(u32 width, u32 height, const char* title)
{
    /* The record capacity comes first: the state clear below and every
     * allocation in init_d3d12 follow it. */
    rsx_record_capacity_init(RSX_MAX_DRAWS, RSX_DRAWS_LIMIT);

    /* The record array is sized by RSX_DRAWS_LIMIT. Clear the head of the
     * state, the records the capacity in force can hold, and the tail: the
     * records above the capacity stay untouched, so an unset RSX_DRAWS
     * commits the bytes of the former whole-state clear. */
    {
        const size_t head = offsetof(D3D12State, draws);
        const size_t held = head + (size_t)MAX_DRAWS * sizeof s_d3d.draws[0];
        const size_t full = head + (size_t)RSX_DRAWS_LIMIT * sizeof s_d3d.draws[0];
        memset(&s_d3d, 0, held);
        memset((u8*)&s_d3d + full, 0, sizeof s_d3d - full);
    }
    s_d3d.width = width;
    s_d3d.height = height;
    s_d3d.clear_color[0] = 0.0f;
    s_d3d.clear_color[1] = 0.0f;
    s_d3d.clear_color[2] = 0.1f;
    s_d3d.clear_color[3] = 1.0f;
    s_d3d.clear_depth = 1.0f;
    s_d3d.vsync = 1;
    s_d3d.swap_chain_flags = 0;
    if (rsx_vsync_read_once(&s_d3d.vsync) != 0) {
        return -1;
    }
    if (rsx_headless_read_once(&s_d3d.headless) != 0) {
        return -1;
    }

    /* Debug: dump the first N presented frames to BMP if CELLMARK_DUMP is set
     * (its numeric value when > 1, else 24). */
    {
        const char* dv = getenv("CELLMARK_DUMP");
        int n = dv ? atoi(dv) : 0;
        s_d3d.dump_frames_left = dv ? (n > 1 ? n : 24) : 0;
        /* CELLMARK_DUMP_SKIP=N: ignore the first N presents before dumping.
         * The opening frames are the loading screen; the interesting content
         * only appears once the sim SPUs have advanced the scene. */
        { const char* sv = getenv("CELLMARK_DUMP_SKIP");
          s_d3d.dump_skip_left = sv ? atoi(sv) : 0; }
    }

    /* Create window */
    {
        extern char g_rsx_title_base[128];
        snprintf(g_rsx_title_base, sizeof(g_rsx_title_base), "%s",
                 title ? title : "ps3recomp");
    }
    if (!s_d3d.headless) {
        s_d3d.hwnd = create_window(width, height, title);
        if (!s_d3d.hwnd) {
            printf("[D3D12] ERROR: Window creation failed\n");
            return -1;
        }
    }

    /* Initialize D3D12 */
    if (init_d3d12(width, height) != 0) {
        printf("[D3D12] ERROR: D3D12 initialization failed\n");
        release_d3d12_core_resources();
        return -1;
    }

    /* Set up backend callbacks */
    s_d3d12_backend.userdata          = &s_d3d;
    s_d3d12_backend.init              = d3d12_init;
    s_d3d12_backend.shutdown          = d3d12_shutdown;
    s_d3d12_backend.begin_frame       = d3d12_begin_frame;
    s_d3d12_backend.end_frame         = d3d12_end_frame;
    s_d3d12_backend.present           = d3d12_present;
    s_d3d12_backend.clear             = d3d12_clear;
    s_d3d12_backend.set_render_target = d3d12_set_render_target;
    s_d3d12_backend.set_viewport      = d3d12_set_viewport;
    s_d3d12_backend.set_blend         = d3d12_set_blend;
    s_d3d12_backend.set_depth_stencil = d3d12_set_depth_stencil;
    s_d3d12_backend.set_shader        = d3d12_set_shader;
    s_d3d12_backend.set_vertex_attribs = d3d12_set_vertex_attribs;
    s_d3d12_backend.draw_arrays       = d3d12_draw_arrays_chain;
    s_d3d12_backend.draw_indexed      = d3d12_draw_indexed_chain;
    s_d3d12_backend.bind_texture      = d3d12_bind_texture;

    cpu_surface_init();
    rsx_deform_init();
    /* RSX_SERVICE_AT_BOUNDARY=1: the end of a FIFO drain serves the prompt queue. */
    if(s_rsx_flip_service_boundary.on)cellGcm_set_drain_boundary(cpu_surface_drain_boundary,NULL);
    rsx_retire_stats_init();
    rsx_pso_trace_init();   /* reads RSX_PSO_STAGE_TRACE once (rsx_pso_stage_trace.h) */
    g_rsx_fifo_fault_hook = rsx_pso_trace_fault;   /* GCM_FIFO_FAULT: PSO state of the FIFO fault record */
    rsx_set_backend(&s_d3d12_backend);

    s_d3d.initialized = 1;
    s_d3d.last_fps_time = GetTickCount64();

    printf("[D3D12] Backend ready: %ux%u\n", width, height);
    return 0;
}

void rsx_d3d12_backend_shutdown(void)
{
    if (!s_d3d.initialized) return;
    cellGcm_set_drain_boundary(NULL,NULL);
    cpu_surface_shutdown();
    if (s_d3d.cmd_queue && s_d3d.fence && s_d3d.fence_event) wait_for_gpu_required();

    gpu_working_sets_release();
    guest_sampler_shutdown();
    native_depth_shutdown();
    s_srv_res_gen++;
    s_srv_cpu_heap = NULL;
    srv_persist_shutdown();
    for(int i=0;i<s_d3d.vp_vs_n;i++){
        shader_forget_vs_source(s_d3d.vp_vs[i].disk_source);s_d3d.vp_vs[i].disk_source=NULL;
    }
    shader_pool_finish();
    rsx_shader_cache_clear(&s_fp_bytecode,&s_fp_blob_ops);
    /* Per-draw decompiled VS cache had no teardown of its own. */
    for (int i = 0; i < s_d3d.vp_vs_n; i++)
        if (s_d3d.vp_vs[i].vs) s_d3d.vp_vs[i].vs->lpVtbl->Release(s_d3d.vp_vs[i].vs);
    s_d3d.vp_vs_n = 0;
    if (s_d3d.vp_vs_blob) { s_d3d.vp_vs_blob->lpVtbl->Release(s_d3d.vp_vs_blob); s_d3d.vp_vs_blob = NULL; }

    /* Release D3D12 resources */
    if (s_phase_queries) { s_phase_queries->lpVtbl->Release(s_phase_queries); s_phase_queries = NULL; }
    if (s_phase_readback) { s_phase_readback->lpVtbl->Release(s_phase_readback); s_phase_readback = NULL; }
    /* RSX_SEG_INDIRECT: the argument ring and the command signature. */
    if (s_draw_args_res) { s_draw_args_res->lpVtbl->Unmap(s_draw_args_res, 0, NULL); s_draw_args_res->lpVtbl->Release(s_draw_args_res); s_draw_args_res = NULL; s_draw_args_cpu = NULL; }
    if (s_draw_signature) { s_draw_signature->lpVtbl->Release(s_draw_signature); s_draw_signature = NULL; }
    gpu_scale_shutdown();
    batch_ring_shutdown();
    s_phase_query_n = 0; s_phase_last_end = s_phase_report_start = 0;
    memset(&s_phase_sum, 0, sizeof s_phase_sum);
    if (s_phase_csv) { fclose(s_phase_csv); s_phase_csv = NULL; }
    if (s_pass_csv) { fclose(s_pass_csv); s_pass_csv = NULL; }
    s_pass_csv_checked = 0; s_pass_capture_t0 = -1.0; s_pass_replay_t0 = -1.0;
    if (s_draw_csv) { fclose(s_draw_csv); s_draw_csv = NULL; }
    rsx_chain_close(&s_chain);
    s_chain_checked = 0;
    s_phase_csv_checked = 0; s_phase_gpu_valid = 0;
    release_d3d12_core_resources();

    rsx_set_backend(NULL);
    s_d3d.initialized = 0;

    printf("[D3D12] Backend shut down\n");
}

int rsx_d3d12_backend_pump_messages(void)
{
    if(cpu_surface_snapshot_pending())(void)cellGcm_with_fifo_boundary(cpu_surface_snapshot_boundary,NULL);
    cpu_surface_flush_recorded(1);
    cpu_surface_service(0);
    if (s_d3d.hwnd) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return -1;
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }
    return s_d3d.window_closed ? -1 : 0;
}

void rsx_d3d12_backend_present(void)
{
    if (blink_dbg())
        printf("[PRESENT] draws=%u clears_since_last=%u clear_presents=%u\n",
               s_d3d.draw_count, s_dbg_clears_since_present, s_clear_presents);
    s_dbg_clears_since_present = 0;

    /* Once frame-boundary presents are active (d3d12_clear presents each
     * completed frame as the drain crosses into the next one), the ticker
     * present would only ever show the partially-accumulated NEXT frame --
     * that partial present right after the FIFO ring recycle was the visible
     * blink. Keep the ticker present solely as the boot-time fallback (before
     * the first framed clear arrives). */
    if (s_clear_presents > 0)
        return;

    /* Same display gate as d3d12_present: a batch of offscreen pass work only
     * (render-to-texture) keeps accumulating until its composite arrives.
     * Empty batches present only until the first real frame -- after that an
     * empty present is a flip/drain race and wipes the screen for a frame
     * (wave: black flashes and layout flicker between frames). */
    static int s_seen_content = 0;
    int has_display = (s_d3d.draw_count == 0 && !s_seen_content) || s_record_batch.display_written;
    for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++)
        if (!s_d3d.draws[_i].is_clear && s_d3d.draws[_i].rt_off == 0) {
            has_display = 1;
            break;
        }
    /* The guest-framebuffer present needs the pass to run at all. */
    { static int gfb = -1;
      if (gfb < 0) { const char* e = getenv("GCM_GUEST_FB"); gfb = e ? 1 : 0; }
      if (gfb) has_display = 1; }
    if (s_composite_src) has_display = 1;
    if (has_display && s_d3d.draw_count > 0) s_seen_content = 1;

    /* VP_SUBMIT=<N>: has_display gates render_frame() entirely, so a batch whose
     * records all target an OFFSCREEN rt (rt_off != 0) presents without ever
     * running the draw pass -- the backbuffer then shows only the clear, which
     * reads as "nothing rasterizes" from every downstream check. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap && s_d3d.draw_count) { n++;
        u32 onscreen = 0, offscreen = 0, clears = 0;
        for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++) {
            if (s_d3d.draws[_i].is_clear) { clears++; continue; }
            if (s_d3d.draws[_i].rt_off) offscreen++; else onscreen++;
        }
        { /* Which surfaces the batch's draws actually target -- "offscreen=57"
           * does not say whether they all go to one RT or scatter. */
          u32 offs[8]; u32 cnt[8]; int nd = 0;
          for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++) {
              if (s_d3d.draws[_i].is_clear) continue;
              u32 o = s_d3d.draws[_i].rt_off; int f = -1;
              for (int _j = 0; _j < nd; _j++) if (offs[_j] == o) { f = _j; break; }
              if (f < 0) { if (nd < 8) { offs[nd] = o; cnt[nd] = 1; nd++; } }
              else cnt[f]++;
          }
          { u32 vp = 0, novp = 0;
            for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++) {
                if (s_d3d.draws[_i].is_clear) continue;
                if (s_d3d.draws[_i].is_vp) vp++; else novp++;
            }
            /* The execution loop skips anything without is_vp, so a batch full
             * of !is_vp records is counted, gated and then never drawn. */
            fprintf(stderr, "[PRESENTGATE] is_vp=%u not_vp=%u%c", vp, novp, 10); }
          fprintf(stderr, "[PRESENTGATE] targets:");
          for (int _j = 0; _j < nd; _j++)
              fprintf(stderr, " 0x%08X x%u", offs[_j], cnt[_j]);
          fprintf(stderr, "%c", 10); }
        fprintf(stderr, "[PRESENTGATE] records=%u onscreen=%u offscreen=%u clears=%u"
                        " has_display=%d seen_content=%d -> render_frame=%s\n",
                s_d3d.draw_count, onscreen, offscreen, clears, has_display,
                s_seen_content, (s_d3d.initialized && has_display) ? "YES" : "SKIPPED"); } }

    /* Execute the batch whenever it has draws. Gating the whole call on
     * has_display meant a render-to-texture pass -- every draw targeting an
     * offscreen surface -- was DISCARDED rather than deferred, so the texture
     * it produces was never written and whatever sampled it later read an
     * empty resource. Only the Present needs onscreen content. */
    if (s_d3d.initialized && (has_display || s_d3d.draw_count > 0)) {
        { extern void rsx_reset_upload_claims(void);
          static int remap = -1;
          if (remap < 0) { const char* e = getenv("TEX_REMAP"); remap = e ? atoi(e) : 0; }
          if (remap) rsx_reset_upload_claims(); }
        s_present_this_frame = has_display;
        rsx_retire_stats_submit(RSX_RETIRE_PRESENT);
        render_frame();
        s_present_this_frame = 1;
    }
}

/* RSX_VC_CACHE=1: cross-frame cache of the indexed TRIANGLES/STRIP/FAN
 * VP uploads. This title redraws the same static meshes every frame from the
 * same guest buffers; converting them again was most of the RSX thread's
 * vertex work. An entry is keyed by the draw's state and guest addresses (no
 * content hash) and stays valid while vm_watch reports no write to its index
 * span or to any vertex array span its indices reach (plus a strip cursor's
 * held vertices). Output lives in one of two persistent upload-heap arenas,
 * written once and never overwritten in place: when the active arena is
 * three-quarters full, at a present with no records pending, the GPU is
 * drained and the other arena is reset (its entries die) and becomes active.
 * Needs PS3RECOMP_VM_WRITE_WATCH=1. RSX_VC_CACHE_MB: arena size (default 256).
 * RSX_VC_CACHE_VERIFY=1: every 64th hit is also converted into the ring and
 * compared. RSX_VC_CACHE_STATS=1: a [VCACHE] line every presented frame, and
 * a line with the totals every RSX_VCACHE_EVERY presents (600).
 * RSX_VC_PERSIST=1: no arena switch. Entries stay across frames; the output
 * of an entry owns a block of a heap in arena 0 (the persist note below). */
enum { VC_N = 1u << 18, VC_PROBE = 16, VC_SWITCH_GAP = 120, VC_VERIFY_EVERY = 512 };
typedef struct {
    u64 key, ep_idx, ep0;
    u32 idx_ea, idx_len, ea0, len0, off, out, last_frame, gen;
    u16 stride;
    u8 arena, nspan, valid;
    u8 streak;     /* array entries: failed tests on consecutive frames */
    u8 cls;        /* RSX_VC_PERSIST: class of the heap block of the entry, plus 1; 0: no block */
    u8 pad_;
    u32 mn, mx;
    struct { u64 ep; u32 ea, len; } sp[7];
    rsx_index_strip cur_in, cur_out;
    u32 main_ea[8];
    u32 use_sub;   /* RSX_VC_PERSIST: the record submit count at the last hit or fill */
    u32 next;        /* the entry of the draw that came after this one the last time */
} vc_ent;
_Static_assert(sizeof(vc_ent) == 256, "vc_ent cache-line layout");
typedef struct { u32 offset, stride; u8 location; } vc_slot;
typedef struct { ID3D12Resource* res; u8* mem; D3D12_GPU_VIRTUAL_ADDRESS gpu; u32 top, gen; } vc_arena;
#if defined(_MSC_VER) && !defined(__clang__)
#define VC_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define VC_NOINLINE __attribute__((noinline))
#else
#define VC_NOINLINE
#endif
static vc_ent* s_vc;
static vc_arena s_vca[2];
static u32 s_vca_bytes, s_vca_active, s_vc_frame = 1, s_vc_last_switch;
static u32 s_vc_every = 600;   /* RSX_VCACHE_EVERY: presents between two [VCACHE] lines */
static int s_vc_on = -1, s_vc_verify, s_vc_stats;
static struct { u64 calls, hit, hit_v, fill, fill_v, dirty, bypass, full, unwatched, noncontig, reemit, reemit_v, switches,
                verified, bad, t_hit, t_fill; } s_vcs;
/* RSX_VC_CACHE_STATS=1: the counts of one presented frame. */
static struct { u64 lookups, intra_hits, cross_hits, uploads, upload_bytes, evictions, invalidated; } s_vcst;
/* RSX_VC_PERSIST=1: no arena switch. An entry stays until a guest write, a
 * remap or an eviction ends it. Its output owns one block of a buddy heap in
 * arena 0: blocks of VC_PBLOCK bytes, power-of-two sizes up to the heap. A
 * block goes back when the GPU passed the submit of the last record that read
 * it (s_vc_submit and s_vc_retired). A block whose reader is still in flight
 * waits in a pending list. When no free block holds a fill, the least
 * recently used entry leaves first. When the GPU did not pass the reader of
 * that entry, the fill goes to the ring, as with the cache off. The draw path
 * allocates nothing: the heap metadata is static. */
#define VC_PBLOCK 4096u               /* block unit of the heap, in bytes */
#define VC_PMAX_BYTES (1024u << 20)   /* largest heap */
#define VC_PBLK (VC_PMAX_BYTES / VC_PBLOCK)   /* blocks of the largest heap */
#define VC_PCLS 19                     /* classes: 4 KiB to 1 GiB */
#define VC_NONE 0xFFFFFFFFu            /* no entry and no block: the end of a link chain */
#define VC_PFREE 0x80
_Static_assert((VC_PBLK & (VC_PBLK - 1u)) == 0 && VC_PMAX_BYTES == (VC_PBLOCK << (VC_PCLS - 1u)), "persist heap shape");
static int s_vc_persist;
static u32 s_vc_submit, s_vc_retired;   /* record submits; s_vc_submit at the last passed checked wait */
static u8 s_vcp_st[VC_PBLK];            /* block head: class + 1; free head: VC_PFREE | class + 1; else 0 */
static u32 s_vcp_fp[VC_PBLK], s_vcp_fn[VC_PBLK];   /* free list links of a free head */
static u32 s_vcp_free[VC_PCLS];         /* free list heads, one per class */
static struct { u32 blk, sub; } s_vcp_pend[VC_PBLK];   /* blocks whose reader is in flight, in drop order */
static u32 s_vcp_pend_r, s_vcp_pend_n;
static u32 s_vcp_lp[VC_N], s_vcp_ln[VC_N];   /* use order of the entries with a block, by table index */
static u32 s_vcp_lru = VC_NONE, s_vcp_mru = VC_NONE;   /* least and most recently used entry with a block */
static u32 s_vcp_top, s_vcp_used;       /* top class; bytes in allocated blocks */
static void vc_records_submitted(void) { s_vc_submit++; }
static void vc_gpu_retired(void) { s_vc_retired = s_vc_submit; }
/* Each submitted batch consumes one record array. A completed prefix
 * releases only its own blocks, even when the u32 counter wraps. */
static void vc_ring_retired(u32 outstanding) { s_vc_retired = s_vc_submit - outstanding; }
/* 1 when the GPU passed the submit that carries the last reader of a block
 * last used at submit `sub`: that reader went out with submit `sub + 1`. */
static int vc_persist_passed(u32 sub) { return (s32)(s_vc_retired - sub) > 0; }
static void vc_persist_push_free(u32 k, u32 b)
{
    s_vcp_st[b] = (u8)(VC_PFREE | (k + 1u));
    s_vcp_fp[b] = VC_NONE;
    s_vcp_fn[b] = s_vcp_free[k];
    if (s_vcp_fn[b] != VC_NONE) s_vcp_fp[s_vcp_fn[b]] = b;
    s_vcp_free[k] = b;
}
static u32 vc_persist_pop_free(u32 k)
{
    const u32 b = s_vcp_free[k];
    s_vcp_free[k] = s_vcp_fn[b];
    if (s_vcp_free[k] != VC_NONE) s_vcp_fp[s_vcp_free[k]] = VC_NONE;
    return b;
}
static void vc_persist_cut_free(u32 k, u32 b)
{
    if (s_vcp_fp[b] != VC_NONE) s_vcp_fn[s_vcp_fp[b]] = s_vcp_fn[b]; else s_vcp_free[k] = s_vcp_fn[b];
    if (s_vcp_fn[b] != VC_NONE) s_vcp_fp[s_vcp_fn[b]] = s_vcp_fp[b];
}
/* Block b of class k goes back and joins its free buddy as far as it can. */
static void vc_persist_release_block(u32 b, u32 k)
{
    s_vcp_used -= VC_PBLOCK << k;
    while (k < s_vcp_top && s_vcp_st[b ^ (1u << k)] == (u8)(VC_PFREE | (k + 1u))) {
        const u32 buddy = b ^ (1u << k);
        vc_persist_cut_free(k, buddy);
        if (buddy < b) b = buddy;
        k++;
    }
    vc_persist_push_free(k, b);
    s_vca[0].top = s_vcp_used;
}
static void vc_persist_reap(void)
{
    while (s_vcp_pend_n && vc_persist_passed(s_vcp_pend[s_vcp_pend_r].sub)) {
        const u32 b = s_vcp_pend[s_vcp_pend_r].blk;
        s_vcp_pend_r = (s_vcp_pend_r + 1u) & (VC_PBLK - 1u);
        s_vcp_pend_n--;
        vc_persist_release_block(b, (u32)s_vcp_st[b] - 1u);
    }
}
static void vc_persist_unlink(u32 i)
{
    if (s_vcp_lp[i] != VC_NONE) s_vcp_ln[s_vcp_lp[i]] = s_vcp_ln[i]; else s_vcp_lru = s_vcp_ln[i];
    if (s_vcp_ln[i] != VC_NONE) s_vcp_lp[s_vcp_ln[i]] = s_vcp_lp[i]; else s_vcp_mru = s_vcp_lp[i];
}
static void vc_persist_link(u32 i)
{
    s_vcp_lp[i] = s_vcp_mru;
    s_vcp_ln[i] = VC_NONE;
    if (s_vcp_mru != VC_NONE) s_vcp_ln[s_vcp_mru] = i; else s_vcp_lru = i;
    s_vcp_mru = i;
}
/* The entry gives up its block: now, or when the GPU passed its reader. */
static void vc_persist_drop(vc_ent* e)
{
    const u32 i = (u32)(e - s_vc), b = e->off >> 12, k = (u32)e->cls - 1u, sub = e->use_sub;
    if (!e->cls) return;
    e->cls = 0;
    vc_persist_unlink(i);
    if (vc_persist_passed(sub)) vc_persist_release_block(b, k);
    else {
        const u32 w = (s_vcp_pend_r + s_vcp_pend_n) & (VC_PBLK - 1u);
        s_vcp_pend[w].blk = b;
        s_vcp_pend[w].sub = sub;
        s_vcp_pend_n++;
    }
}
/* The least recently used entry leaves. 0 when the GPU did not pass its
 * reader: no entry is older, so the heap has no block to give. `keep1` and
 * `keep2` are the entries the caller is about to write. */
static int vc_persist_evict(const vc_ent* keep1, const vc_ent* keep2)
{
    for (u32 i = s_vcp_lru; i != VC_NONE; i = s_vcp_ln[i]) {
        vc_ent* e = &s_vc[i];
        if (e == keep1 || e == keep2) continue;
        if (!vc_persist_passed(e->use_sub)) return 0;
        vc_persist_drop(e);
        memset(e, 0, sizeof *e);
        s_vcst.evictions++;
        return 1;
    }
    return 0;
}
/* A block that holds `bytes`, or VC_NONE when the heap cannot give one. */
static u32 vc_persist_alloc(u64 bytes, const vc_ent* keep1, const vc_ent* keep2)
{
    u32 k = 0;
    if (bytes > (u64)(VC_PBLOCK << s_vcp_top)) return VC_NONE;
    vc_persist_reap();
    while ((u64)(VC_PBLOCK << k) < bytes) k++;
    for (;;) {
        u32 j = k;
        while (j <= s_vcp_top && s_vcp_free[j] == VC_NONE) j++;
        if (j <= s_vcp_top) {
            const u32 b = vc_persist_pop_free(j);
            while (j > k) { j--; vc_persist_push_free(j, b + (1u << j)); }
            s_vcp_st[b] = (u8)(k + 1u);
            s_vcp_used += VC_PBLOCK << k;
            s_vca[0].top = s_vcp_used;
            return b;
        }
        if (!vc_persist_evict(keep1, keep2)) return VC_NONE;
    }
}
/* A block for a fill that writes up to `need` bytes: 0 sends the fill to the
 * ring. `reuse` keeps its key and gives up its old block. Without `reuse`,
 * `victim` is the table slot of the new entry: the entry there ends. */
static int vc_persist_take(u64 need, vc_ent* reuse, vc_ent* victim, u64* off, u8* cls)
{
    const u32 b = vc_persist_alloc(need, reuse, victim);
    if (b == VC_NONE) return 0;
    if (reuse) vc_persist_drop(reuse);
    else if (victim) { if (victim->cls) s_vcst.evictions++; vc_persist_drop(victim); }
    *off = (u64)b << 12;
    *cls = s_vcp_st[b];
    return 1;
}
/* The fill wrote the output of `e` into its block: `e` is the most recently
 * used entry. An entry the watch refused is never a hit: its block goes back. */
static void vc_persist_own(vc_ent* e, u8 cls)
{
    e->cls = cls;
    e->use_sub = s_vc_submit;
    vc_persist_link((u32)(e - s_vc));
    if (!e->valid) vc_persist_drop(e);
}
/* A hit: the record of this use reads the block of `e`, which is the most
 * recently used entry from now on. */
static void vc_persist_touch(vc_ent* e)
{
    const u32 i = (u32)(e - s_vc);
    e->use_sub = s_vc_submit;
    if (s_vcp_mru != i) { vc_persist_unlink(i); vc_persist_link(i); }
}
/* One free block of the whole heap. The table has no entry and s_vca_bytes is
 * set. Call once, when the cache turns on with RSX_VC_PERSIST. */
static void vc_persist_reset(void)
{
    const u32 bytes = s_vca_bytes > VC_PMAX_BYTES ? VC_PMAX_BYTES : s_vca_bytes;
    for (s_vcp_top = 0; (VC_PBLOCK << (s_vcp_top + 1u)) <= bytes; s_vcp_top++) {}
    memset(s_vcp_st, 0, (size_t)1u << s_vcp_top);
    for (u32 k = 0; k < VC_PCLS; k++) s_vcp_free[k] = VC_NONE;
    s_vcp_pend_r = s_vcp_pend_n = 0;
    s_vcp_lru = s_vcp_mru = VC_NONE;
    s_vcp_used = 0;
    s_vca[0].top = 0;
    vc_persist_push_free(s_vcp_top, 0);
}
/* A hit on `e`: the counts of the presented frame. cross_hits are the first
 * uses in a frame of entries of earlier frames: the cross-frame hit rate is
 * cross_hits / lookups. */
static void vc_note_hit(vc_ent* e)
{
    if (e->last_frame != s_vc_frame) { e->last_frame = s_vc_frame; s_vcst.cross_hits++; }
    else s_vcst.intra_hits++;
    if (s_vc_persist) vc_persist_touch(e);
}
/* The table is larger than the CPU caches, and the hash puts the entries of
 * consecutive draws on different pages. So the first read of an entry went to
 * main memory for each draw. The draws of a frame come in nearly the same
 * order as in the frame before: each entry names the one that came next, and
 * this loads that entry before its draw asks for it. A wrong name costs only
 * the load. c: the entry of this draw, found or about to be filled. */
static u32 s_vc_prev;
static inline void vc_follow(const vc_ent* c)
{
    const u32 at = (u32)(c - s_vc);
    vc_ent* const prev = &s_vc[s_vc_prev];
    if (prev->next != at) prev->next = at;
    s_vc_prev = at;
#if defined(__clang__) || defined(__GNUC__)
    const char* ahead = (const char*)&s_vc[c->next];
    for (u32 line = 0; line < sizeof(vc_ent); line += 64) __builtin_prefetch(ahead + line);
#endif
}
static u32 vc_convert(const rsx_state* state, u32 first, u32 count, int kind)
{
    return kind ? upload_strip_vp_indexed(state, first, count, kind == 2) : upload_tris_vp_indexed(state, first, count);
}
/* The EA of vertex mn of slot sl (*lo) when every 1 MiB page of the window
 * from that element to the end of the range (span bytes; the last element
 * reads 16 more) resolves in sequence. cellGcmResolveOffset maps MAIN per
 * 1 MiB page (sys_rsx_context_iomap), so two endpoints in sequence do not
 * say what the pages between them show. 0 when a page resolves elsewhere. */
static int vc_slot_span(const vc_slot* sl, u32 mn, u64 span, u32* lo)
{
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    const u32 off = sl->offset + mn * sl->stride;
    *lo = cellGcmResolveLocated(sl->location, off);
    const u64 end = (u64)off + span + 16u;
    const u64 p0 = off & ~0xFFFFFu;
    if (sl->location) return end <= 0x100000000ull && (u64)(*lo & ~0xFFFFFu) + (end - 1u - p0) < 0x100000000ull;
    if (end <= p0 + 0x100000u) return 1;
    for (u64 p = p0 + 0x100000u; p < end; p += 0x100000u)
        if (cellGcmResolveLocated(0, (u32)p) != (u64)(*lo & ~0xFFFFFu) + (p - p0)) return 0;
    return 1;
}
static inline u32 vc_ctz16(u32 bits)
{
#if defined(__clang__) || defined(__GNUC__)
    return (u32)__builtin_ctz(bits);
#else
    u32 i = 0;
    while (!(bits & 1u)) { bits >>= 1; i++; }
    return i;
#endif
}
static inline u32 vc_popcnt16(u32 bits)
{
#if defined(__clang__) || defined(__GNUC__)
    return (u32)__builtin_popcount(bits);
#else
    bits -= (bits >> 1) & 0x5555u;
    bits = (bits & 0x3333u) + ((bits >> 2) & 0x3333u);
    return (((bits + (bits >> 4)) & 0x0F0Fu) * 0x0101u) >> 8;
#endif
}
static VC_NOINLINE int vc_nofreq(void)
{
    static int nofreq = -1;
    if (nofreq < 0) nofreq = getenv("VP_NOFREQ") ? 1 : 0;
    return nofreq;
}
static VC_NOINLINE int vc_check_main_spans(const vc_ent* e, const rsx_state* state, u32 main_mask)
{
    u32 m = 0;
    const u32 mn = e->mn, delta = e->mx - mn;
    for (u32 bits = main_mask; bits; bits &= bits - 1u) {
        const u32 a = vc_ctz16(bits);
        const rsx_vertex_attrib* att = &state->vertex_attribs[a];
        const vc_slot sl = { att->offset & 0x7FFFFFFFu, att->stride, 0u };
        u32 lo;
        if (!vc_slot_span(&sl, mn, (u64)delta * sl.stride, &lo) || lo != e->main_ea[m++]) return 0;
    }
    return 1;
}
static VC_NOINLINE void vc_verify_hit(const vc_ent* e, const rsx_state* state, u32 first, u32 count, int kind, u32 idx_ea)
{
    /* Convert again into cached scratch memory and compare. The
     * ring and the arenas are upload-heap (write-combined) memory,
     * slow to read, so the compare reads only the stored copy and
     * only for 1 hit in VC_VERIFY_EVERY. */
    static VPSlot* scratch; static u64 scratch_bytes;
    const u32 stride = e->stride;
    const u64 vneed = (u64)(kind ? 3u : 1u) * count * stride;
    if (vneed > scratch_bytes) {
        free(scratch); scratch = (VPSlot*)malloc((size_t)vneed); scratch_bytes = scratch ? vneed : 0;
    }
    if (scratch) {
        if (kind) s_vc_io.cursor = e->cur_in;
        s_vc_io.dst = scratch; s_vc_io.room = vneed;
        const u32 n = vc_convert(state, first, count, kind);
        s_vc_io.dst = NULL;
        if (n != e->out || memcmp(scratch, s_vca[e->arena].mem + e->off, (size_t)n * stride) ||
            (kind && memcmp(&s_vc_io.cursor, &e->cur_out, sizeof s_vc_io.cursor))) {
            if (s_vcs.bad++ < 16)
                fprintf(stderr, "[VCACHE] BAD kind=%d first=%u count=%u out=%u/%u idx_ea=%08X ea0=%08X len0=%u\n",
                        kind, first, count, n, e->out, idx_ea, e->ea0, e->len0);
        }
    }
}
static VC_NOINLINE u32 vc_fill(vc_ent* e, vc_ent* victim, u64 key, const rsx_state* state,
                               u32 first, u32 count, int kind, int skip_restart,
                               u32 idx_ea, u32 idx_len, u32 isz, u32 stride,
                               u32 active_mask, long long t0_q, u32* rec, u32* buf)
{
    extern uint8_t* vm_base;
    /* Fill: room for the worst case in the active arena, else the ring. With
     * RSX_VC_PERSIST the output owns a heap block. */
    vc_arena* a = &s_vca[s_vca_active];
    const u64 need = (u64)(kind ? 3u : 1u) * count * stride;
    const u64 at = ((u64)a->top + stride - 1) / stride * stride;
    u64 place = at;
    u8 cls = 0;
    if (s_vc_persist) {
        if (!vc_persist_take(need, e, victim, &place, &cls)) { s_vcs.full++; return vc_convert(state, first, count, kind); }
    } else if (at + need > s_vca_bytes) { s_vcs.full++; return vc_convert(state, first, count, kind); }
    if (e) { s_vcs.dirty++; s_vcst.invalidated++; }
    else { e = victim; memset(e, 0, sizeof *e); e->key = key; }
    e->valid = 1; e->nspan = 0;
    e->idx_ea = idx_ea; e->idx_len = idx_len;
    /* Arm every watch before the conversion reads the bytes. */
    e->ep_idx = vm_watch(idx_ea, idx_len);
    if (!e->ep_idx) e->valid = 0;
    const u8* ip = vm_base + idx_ea;
    u32 mn = 0xFFFFFFFFu, mx = 0;
    if (isz == 2) {
        if (skip_restart) {
            const u32 ri = state->restart_index;
            for (u32 k = 0; k < count; k++) {
                u16 raw; memcpy(&raw, ip + (size_t)k * 2, 2);
                const u32 v = (u32)(u16)((raw >> 8) | (raw << 8));
                if (v == ri) continue;
                if (v < mn) mn = v;
                if (v > mx) mx = v;
            }
        } else if (count) {
            u16 mn16 = 0xFFFFu, mx16 = 0;
            for (u32 k = 0; k < count; k++) {
                u16 raw; memcpy(&raw, ip + (size_t)k * 2, 2);
                const u16 v = (u16)((raw >> 8) | (raw << 8));
                if (v < mn16) mn16 = v;
                if (v > mx16) mx16 = v;
            }
            mn = mn16; mx = mx16;
        }
    } else {
        if (skip_restart) {
            const u32 ri = state->restart_index;
            for (u32 k = 0; k < count; k++) {
                u32 raw; memcpy(&raw, ip + (size_t)k * 4, 4);
                const u32 v = ((raw >> 24) & 0xFFu) | ((raw >> 8) & 0xFF00u) | ((raw << 8) & 0xFF0000u) | (raw << 24);
                if (v == ri) continue;
                if (v < mn) mn = v;
                if (v > mx) mx = v;
            }
        } else {
            for (u32 k = 0; k < count; k++) {
                u32 raw; memcpy(&raw, ip + (size_t)k * 4, 4);
                const u32 v = ((raw >> 24) & 0xFFu) | ((raw >> 8) & 0xFF00u) | ((raw << 8) & 0xFF0000u) | (raw << 24);
                if (v < mn) mn = v;
                if (v > mx) mx = v;
            }
        }
    }
    if (kind) {   /* held strip/fan vertices from earlier calls are read too */
        if (s_vc_io.cursor.held >= 1) { if (s_vc_io.cursor.first < mn) mn = s_vc_io.cursor.first; if (s_vc_io.cursor.first > mx) mx = s_vc_io.cursor.first; }
        if (s_vc_io.cursor.held >= 2) { if (s_vc_io.cursor.previous < mn) mn = s_vc_io.cursor.previous; if (s_vc_io.cursor.previous > mx) mx = s_vc_io.cursor.previous; }
    }
    e->mn = mn; e->mx = mx;
    /* Coalesce overlapping or same-4 KiB-page spans so interleaved attributes
     * share one watch and one clean check without adding any unreached page. */
    u32 seg_ea[8], seg_end[8];
    u32 nseg = 0, nmain = 0;
    if (mn <= mx) for (u32 bits = active_mask; bits; bits &= bits - 1u) {
        const u32 a = vc_ctz16(bits);
        const rsx_vertex_attrib* att = &state->vertex_attribs[a];
        const vc_slot sl = { att->offset & 0x7FFFFFFFu, att->stride, (att->offset & 0x80000000u) ? 0u : 1u };
        const u64 span = (u64)(mx - mn) * sl.stride;
        u32 lo;
        if (span > (64u << 20) || !vc_slot_span(&sl, mn, span, &lo)) { s_vcs.noncontig++; e->valid = 0; break; }
        const u32 len = (u32)span + 16u;
        if ((u64)lo + len > 0x100000000ull) { s_vcs.noncontig++; e->valid = 0; break; }
        if (!sl.location) e->main_ea[nmain++] = lo;
        const u32 end = lo + len - 1u;
        u32 j = nseg++;
        while (j > 0 && seg_ea[j - 1] > lo) {
            seg_ea[j] = seg_ea[j - 1];
            seg_end[j] = seg_end[j - 1];
            j--;
        }
        seg_ea[j] = lo; seg_end[j] = end;
    }
    if (e->valid && nseg) {
        u32 w = 0;
        for (u32 i = 1; i < nseg; i++) {
            if ((seg_ea[i] >> 12) <= (seg_end[w] >> 12)) {
                if (seg_end[i] > seg_end[w]) seg_end[w] = seg_end[i];
            } else {
                w++;
                seg_ea[w] = seg_ea[i];
                seg_end[w] = seg_end[i];
            }
        }
        const u32 nw = w + 1u;
        e->ea0 = seg_ea[0];
        e->len0 = seg_end[0] - seg_ea[0] + 1u;
        e->ep0 = vm_watch(e->ea0, e->len0);
        if (!e->ep0) e->valid = 0;
        for (u32 i = 1; i < nw; i++) {
            e->sp[i - 1].ea = seg_ea[i];
            e->sp[i - 1].len = seg_end[i] - seg_ea[i] + 1u;
            e->sp[i - 1].ep = vm_watch(e->sp[i - 1].ea, e->sp[i - 1].len);
            if (!e->sp[i - 1].ep) e->valid = 0;
        }
        e->nspan = (u8)nw;
    }
    if (!e->valid) s_vcs.unwatched++;
    if (kind) e->cur_in = s_vc_io.cursor;
    s_vc_io.dst = (VPSlot*)(a->mem + place);
    s_vc_io.room = need;
    const u32 n = vc_convert(state, first, count, kind);
    s_vc_io.dst = NULL;
    if (kind) e->cur_out = s_vc_io.cursor;
    e->off = (u32)place; e->out = n; e->stride = (u16)stride;
    e->arena = (u8)s_vca_active; e->gen = a->gen; e->last_frame = s_vc_frame;
    if (s_vc_persist) vc_persist_own(e, cls);
    else a->top = (u32)(at + (u64)n * stride);
    *rec = (u32)place; *buf = s_vca_active + 1u;
    s_vcs.fill++; s_vcs.fill_v += n;
    s_vcst.uploads++; s_vcst.upload_bytes += (u64)n * stride;
    if (s_vc_stats) { LARGE_INTEGER t1; QueryPerformanceCounter(&t1); s_vcs.t_fill += (u64)(t1.QuadPart - t0_q); }
    return n;
}

static void vc_arena_view(u32 arena, D3D12_GPU_VIRTUAL_ADDRESS* loc, UINT* size)
{
    *loc = s_vca[arena & 1].gpu;
    *size = s_vca_bytes;
}
/* RSX_VC_CACHE_GPU_UPLOAD=1: the two RSX_VC_CACHE arenas live in the GPU
 * upload heap (Resizable BAR). They stay CPU-written and persistently mapped,
 * but sit in video memory, so the static meshes the cache holds are no longer
 * read across PCIe by every draw of every frame. An entry is written once, so
 * the extra cost of CPU writes to video memory is paid on a miss only. The
 * per-frame vertex ring stays in the upload heap: it is rewritten every frame
 * and measured slower in video memory. Without device support (no Resizable
 * BAR, older runtime) or when the allocation fails, the upload heap stays,
 * with a note. RSX_VC_CACHE_VERIFY reads the arenas back; from video memory
 * that read is slow. The two constants and the OPTIONS16 layout are those of
 * d3d12.h (Windows SDK 10.0.26100), restated so older headers build. */
typedef struct { BOOL DynamicDepthBiasSupported; BOOL GPUUploadHeapSupported; } vc_options16;
enum { VC_FEATURE_OPTIONS16 = 45, VC_HEAP_TYPE_GPU_UPLOAD = 5 };
static int vc_gpu_upload_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("RSX_VC_CACHE_GPU_UPLOAD");
        on = e && e[0] == '1' && !e[1];
    }
    return on;
}
/* 2: GPU upload heap, 1: upload heap, 0: allocation failed. */
static int vc_arena_allocate(u32 bytes, rsx_upload_buffer* b)
{
    if (vc_gpu_upload_on()) {
        vc_options16 o = {0};
        if (SUCCEEDED(s_d3d.device->lpVtbl->CheckFeatureSupport(s_d3d.device,
                (D3D12_FEATURE)VC_FEATURE_OPTIONS16, &o, sizeof o)) && o.GPUUploadHeapSupported) {
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = (D3D12_HEAP_TYPE)VC_HEAP_TYPE_GPU_UPLOAD;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes;
            bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ID3D12Resource* resource = NULL;
            void* mapped = NULL;
            D3D12_RANGE nr = {0, 0};
            if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                    D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, NULL,
                    &IID_ID3D12Resource, (void**)&resource))) {
                if (SUCCEEDED(resource->lpVtbl->Map(resource, 0, &nr, &mapped)) && mapped) {
                    b->resource = resource; b->memory = mapped;
                    return 2;
                }
                resource->lpVtbl->Release(resource);
            }
            fprintf(stderr, "[VCACHE] RSX_VC_CACHE_GPU_UPLOAD=1: GPU upload heap allocation failed; upload heap kept\n");
        } else {
            fprintf(stderr, "[VCACHE] RSX_VC_CACHE_GPU_UPLOAD=1: GPU upload heaps unsupported (Resizable BAR off?); upload heap kept\n");
        }
    }
    return vp_upload_allocate(NULL, bytes, b);
}
static int vc_enabled(void)
{
    if (s_vc_on >= 0) return s_vc_on;
    s_vc_on = 0;
    const char* e = getenv("RSX_VC_CACHE");
    if (!e || e[0] != '1') return 0;
    if (!vm_watch_enable()) { fprintf(stderr, "[VCACHE] off: needs PS3RECOMP_VM_WRITE_WATCH=1\n"); return 0; }
    const char* m = getenv("RSX_VC_CACHE_MB");
    u32 mb = m ? (u32)atoi(m) : 256u;
    if (mb < 16) mb = 16;
    if (mb > 1024) mb = 1024;
    s_vca_bytes = mb << 20;
    e = getenv("RSX_VC_PERSIST"); s_vc_persist = e && e[0] == '1' && !e[1];
    s_vc = (vc_ent*)calloc(VC_N, sizeof *s_vc);
    if (!s_vc) return 0;
    int heap = 1;   /* 2: the arenas are in video memory (RSX_VC_CACHE_GPU_UPLOAD) */
    for (int i = 0; i < (s_vc_persist ? 1 : 2); i++) {
        rsx_upload_buffer b = {0};
        const int got = vc_arena_allocate(s_vca_bytes, &b);
        if (!got) { fprintf(stderr, "[VCACHE] off: arena allocation failed\n"); return 0; }
        if (got < heap || i == 0) heap = got;
        s_vca[i].res = (ID3D12Resource*)b.resource;
        s_vca[i].mem = (u8*)b.memory;
        s_vca[i].gpu = s_vca[i].res->lpVtbl->GetGPUVirtualAddress(s_vca[i].res);
        s_vca[i].gen = 1;
    }
    e = getenv("RSX_VC_CACHE_VERIFY"); s_vc_verify = e && e[0] == '1';
    e = getenv("RSX_VC_CACHE_STATS"); s_vc_stats = e && e[0] == '1';
    e = getenv("RSX_VCACHE_EVERY"); s_vc_every = e ? (u32)atoi(e) : 600u;
    if (!s_vc_every) s_vc_every = 600u;
    if (s_vc_persist) {
        vc_persist_reset();   /* the heap is a power of two, not more than the arena */
        fprintf(stderr, "[VCACHE] on: persist heap of %u MiB in arena 0%s, %u entries%s\n",
                (VC_PBLOCK << s_vcp_top) >> 20, heap == 2 ? " in video memory" : "", (unsigned)VC_N, s_vc_verify ? ", verify" : "");
    } else {
        fprintf(stderr, "[VCACHE] on: 2 x %u MiB arenas%s, %u entries%s\n", mb,
                heap == 2 ? " in video memory" : "", (unsigned)VC_N, s_vc_verify ? ", verify" : "");
    }
    s_vc_on = 1;
    return 1;
}
static void vc_frame(void)
{
    if (s_vc_on != 1) return;
    ++s_vc_frame;
    /* RSX_VC_CACHE_STATS=1: one line per presented frame. */
    if (s_vc_stats)
        fprintf(stderr, "[VCACHE] lookups=%llu intra_hits=%llu cross_hits=%llu uploads=%llu upload_bytes=%llu evictions=%llu invalidated=%llu\n",
                (unsigned long long)s_vcst.lookups, (unsigned long long)s_vcst.intra_hits, (unsigned long long)s_vcst.cross_hits,
                (unsigned long long)s_vcst.uploads, (unsigned long long)s_vcst.upload_bytes,
                (unsigned long long)s_vcst.evictions, (unsigned long long)s_vcst.invalidated);
    memset(&s_vcst, 0, sizeof s_vcst);
    vc_arena* a = &s_vca[s_vca_active];
    /* Switches stay VC_SWITCH_GAP presents apart: a live set larger than
     * an arena would otherwise refill and switch every present. Until then
     * a full arena sends fills to the ring, as with the cache off.
     * RSX_VC_PERSIST=1: no switch. Entries stay until a write, a remap or an
     * eviction; a->top is the byte count of the heap then. */
    if (!s_vc_persist && a->top > s_vca_bytes / 4 * 3 && s_vc_frame - s_vc_last_switch >= VC_SWITCH_GAP && s_d3d.draw_count == 0) {
        /* Every record that could read the other arena has been submitted. */
        wait_for_gpu_required();
        s_vc_last_switch = s_vc_frame;
        s_vca_active ^= 1;
        s_vca[s_vca_active].top = 0;
        s_vca[s_vca_active].gen++;
        s_vcs.switches++;
    }
    if (s_vc_stats && s_vc_frame % s_vc_every == 0) {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f);
        const double ms = 1e3 / (double)f.QuadPart / (double)s_vc_every;
        typedef unsigned long long ull;
        fprintf(stderr, "[VCACHE] %u presents: calls=%llu hit=%llu (%llu verts) fill=%llu (%llu verts) dirty=%llu bypass=%llu full=%llu"
                " unwatched=%llu noncontig=%llu reemit=%llu (%llu verts) switches=%llu verified=%llu BAD=%llu"
                " | ms/present hit=%.3f fill=%.3f | arena%u top=%.1f MiB\n",
                (unsigned)s_vc_every, (ull)s_vcs.calls, (ull)s_vcs.hit, (ull)s_vcs.hit_v, (ull)s_vcs.fill, (ull)s_vcs.fill_v, (ull)s_vcs.dirty,
                (ull)s_vcs.bypass, (ull)s_vcs.full, (ull)s_vcs.unwatched, (ull)s_vcs.noncontig, (ull)s_vcs.reemit,
                (ull)s_vcs.reemit_v, (ull)s_vcs.switches, (ull)s_vcs.verified, (ull)s_vcs.bad,
                s_vcs.t_hit * ms, s_vcs.t_fill * ms, s_vca_active, s_vca[s_vca_active].top / 1048576.0);
        const u64 bad = s_vcs.bad;
        memset(&s_vcs, 0, sizeof s_vcs);
        s_vcs.bad = bad;   /* a running total */
    }
}
static u32 vc_ring(const rsx_state* state, u32 first, u32 count, int kind)
{
    return kind ? upload_strip_vp_indexed(state, first, count, kind == 2) : upload_tris_vp_indexed(state, first, count);
}
/* kind: 0 TRIANGLES, 1 STRIP, 2 FAN. *rec/*buf: where the output landed
 * (left as the ring offset / 0 when it went to the ring). */
static u32 vc_upload(const rsx_state* state, u32 first, u32 count, int kind, int bypass, u32* rec, u32* buf)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    if (bypass || !state || !vm_base || !s_d3d.vp_vb_mapped || !state->vertex_attribs[0].enabled) {
        s_vcs.bypass++;
        return vc_ring(state, first, count, kind);
    }
    LARGE_INTEGER t0 = {0};
    if (s_vc_stats) QueryPerformanceCounter(&t0);
    s_vcs.calls++; s_vcst.lookups++;
    if (kind && (s_vc_io.owner != state || s_vc_io.epoch != state->begin_epoch || s_vc_io.fan != (kind == 2))) {
        memset(&s_vc_io.cursor, 0, sizeof s_vc_io.cursor);   /* as upload_strip_vp_indexed resets it */
        s_vc_io.owner = state; s_vc_io.epoch = state->begin_epoch; s_vc_io.fan = kind == 2;
    }
    const u32 ncarry = s_vp_layout.count;
    const int skip_restart = kind && state->restart_index_enable;
    u32 keybuf[96];
    u32* kp = keybuf + 4;
    if (skip_restart) *kp++ = state->restart_index;
    if (kind) {
        *kp++ = s_vc_io.cursor.first;
        *kp++ = s_vc_io.cursor.previous;
        *kp++ = s_vc_io.cursor.held;
        *kp++ = s_vc_io.cursor.odd;
    }
    u32 masks = 0, bad_stride = 0, any_freq = 0;
    for (u32 k = 0; k < ncarry; k++) {
        const u32 a = s_vp_layout.slot[k];
        const rsx_vertex_attrib* att = &state->vertex_attribs[a];
        if (att->enabled && att->stride) {
            const u32 bit = 1u << a;
            masks |= bit;
            if (att->offset & 0x80000000u) masks |= bit << 16;
            bad_stride |= att->stride;
            any_freq |= att->frequency;
            u32 n = att->size ? att->size : 4u;
            if (n > 4u) n = 4u;
            const u32 type = att->type <= 7u ? att->type : 0u;
            *kp++ = att->offset;
            *kp++ = (att->stride << 8) | (n << 4) | type;
            if (n < 4u && type != 6u) {
                if (n <= 1u) { memcpy(kp, &state->vertex_data4f[a][1], 4); kp++; }
                if (n <= 2u) { memcpy(kp, &state->vertex_data4f[a][2], 4); kp++; }
                memcpy(kp, &state->vertex_data4f[a][3], 4); kp++;
            }
        } else {
            memcpy(kp, state->vertex_data4f[a], 16);
            kp += 4;
        }
    }
    const u32 active_mask = masks & 0xFFFFu;
    const u32 main_mask = masks >> 16;
    if (vc_popcnt16(active_mask) > 8u || bad_stride > 0xFFFFFFu || (any_freq > 1u && !vc_nofreq())) {
        s_vcs.bypass++;
        return vc_ring(state, first, count, kind);
    }
    const u32 isz = ((state->index_array_dma >> 4) & 15u) == 1 ? 2u : 4u;
    const u32 idx_ea = cellGcmResolveLocated((state->index_array_dma & 0xF) == 0, state->index_array_offset) + first * isz;
    const u32 idx_len = count * isz;
    keybuf[0] = (u32)kind | ((isz == 4u ? 1u : 0u) << 2) | ((u32)(skip_restart != 0) << 3) | (active_mask << 16);
    keybuf[1] = idx_ea;
    keybuf[2] = count;
    keybuf[3] = s_vp_layout.mask;
    u64 key = XXH3_64bits(keybuf, (size_t)(kp - keybuf) * sizeof(u32)); if (!key) key = 1;
    vc_ent* e = NULL; vc_ent* victim = NULL;
    for (u32 n = 0; n < VC_PROBE; n++) {
        vc_ent* c = &s_vc[((u32)key + n) & (VC_N - 1)];
        if (c->key == key) { e = c; break; }
        if (!c->key) { victim = c; break; }
        if (!victim || c->last_frame < victim->last_frame) victim = c;
    }
    vc_follow(e ? e : victim);
    const u32 stride = s_vp_layout.stride;
    if (e && e->valid && e->gen == s_vca[e->arena].gen && e->stride == stride &&
        (!kind || !memcmp(&e->cur_in, &s_vc_io.cursor, sizeof s_vc_io.cursor))) {
        int clean = vm_clean_since(e->idx_ea, e->idx_len, e->ep_idx);
        if (clean && e->nspan) {
            const u32 nspan = e->nspan;
            clean = vm_clean_since(e->ea0, e->len0, e->ep0);
            if (clean && nspan > 1u) {
                for (u32 i = 1; clean && i < nspan; i++)
                    clean = vm_clean_since(e->sp[i - 1].ea, e->sp[i - 1].len, e->sp[i - 1].ep);
            }
        }
        /* The MAIN window can be remapped (sys_rsx_context_iomap): the key
         * holds the raw offsets and the recorded EAs stay clean while the
         * offsets now show other data. */
        if (clean && main_mask && e->mn <= e->mx)
            clean = vc_check_main_spans(e, state, main_mask);
        if (clean) {
            vc_note_hit(e);
            if (s_vc_verify && ++s_vcs.verified % VC_VERIFY_EVERY == 0)
                vc_verify_hit(e, state, first, count, kind, idx_ea);
            if (kind) s_vc_io.cursor = e->cur_out;
            *rec = e->off; *buf = e->arena + 1u;
            s_vcs.hit++; s_vcs.hit_v += e->out;
            if (s_vc_stats) { LARGE_INTEGER t1; QueryPerformanceCounter(&t1); s_vcs.t_hit += (u64)(t1.QuadPart - t0.QuadPart); }
            return e->out;
        }
    }
    /* The conversion is a stage of its own inside the vertex stage (RSX_CHAIN_STAGES). */
    rsx_chain_stage_fill_begin(&s_chain);
    const u32 filled = vc_fill(e, victim, key, state, first, count, kind, skip_restart,
                               idx_ea, idx_len, isz, stride, active_mask, t0.QuadPart, rec, buf);
    rsx_chain_stage_fill_end(&s_chain);
    return filled;
}
/* Join captured TRIANGLES packets when the arena offsets are not contiguous.
 * The merge check guarantees one layout and an arena-backed prior record.
 * A ring-backed prior record bypasses the cache and appends directly. */
static void vc_join_run(u32 rec, u32 rec_buf, u32 emitted)
{
    D3D12DrawRecord* pv = &s_d3d.draws[s_d3d.draw_count - 1];
    const u64 prior_bytes = (u64)pv->vertex_count * pv->vb_stride;
    const u64 cur_bytes = (u64)emitted * pv->vb_stride;
    const u32 dst = rec_buf ? s_d3d.vp_vb_offset : rec;
    /* Growth can replace the mapping and move parity 1. Reserve before
     * taking pointers. A failed reservation stops recording, not the merge. */
    vp_upload_reserve_bytes(prior_bytes + (rec_buf ? cur_bytes : 0));
    u8* ring = (u8*)s_d3d.vp_vb_mapped +
        (u64)s_d3d.vp_parity * s_d3d.vp_capacity * VP_VERT_STRIDE;
    if (rec_buf)
        memcpy(ring + dst + prior_bytes, s_vca[rec_buf - 1u].mem + rec, (size_t)cur_bytes);
    else
        memmove(ring + dst + prior_bytes, ring + rec, (size_t)cur_bytes);
    memcpy(ring + dst, s_vca[pv->vb_buf - 1u].mem + pv->vb_byte_offset, (size_t)prior_bytes);
    s_d3d.vp_vb_offset = (u32)((u64)dst + prior_bytes + cur_bytes);
    pv->vb_buf = 0;
    pv->vb_byte_offset = dst;
    pv->vertex_count += emitted;
    s_vcs.reemit++;
    s_vcs.reemit_v += pv->vertex_count;
}
static u32 vc_ring_arrays(const rsx_state* state, u32 first, u32 count, int kind)
{
    return kind == 1 || kind == 2 ? upload_strip_vp(state, first, count, kind == 2) : upload_tris_vp(state, first, count);
}
/* Non-indexed vertex cache (RSX_VC_CACHE=1): kind 0 TRIANGLES, 1 STRIP, 2 FAN,
 * 3 STRIP of a strip record (RSX_STRIP_NATIVE), which stores count vertices.
 * Shares s_vc and s_vca[2] with vc_upload using bit 4 in keybuf[0] and
 * idx_len == 0. Dynamic buffers that dirty on consecutive checks (streak >= 2)
 * route directly to the ring without burning persistent arena space. */
static u32 vc_upload_arrays(const rsx_state* state, u32 first, u32 count, int kind, int bypass, u32* rec, u32* buf)
{
    extern uint8_t* vm_base;
    if (bypass || !state || !vm_base || !s_d3d.vp_vb_mapped || !state->vertex_attribs[0].enabled) {
        s_vcs.bypass++;
        return vc_ring_arrays(state, first, count, kind);
    }
    if (!count || (kind && count < 3u)) return 0;
    if (first > 0xFFFFFFFFu - (count - 1u)) {
        s_vcs.bypass++;
        return vc_ring_arrays(state, first, count, kind);
    }
    LARGE_INTEGER t0 = {0};
    if (s_vc_stats) QueryPerformanceCounter(&t0);
    s_vcs.calls++; s_vcst.lookups++;
    const u32 ncarry = s_vp_layout.count;
    u32 keybuf[96];
    u32* kp = keybuf + 4;
    u32 masks = 0, bad_stride = 0, any_freq = 0;
    for (u32 k = 0; k < ncarry; k++) {
        const u32 a = s_vp_layout.slot[k];
        const rsx_vertex_attrib* att = &state->vertex_attribs[a];
        const float* def4 = state->vertex_data4f[a];
        if (att->enabled && att->stride) {
            const u32 bit = 1u << a;
            masks |= bit;
            if (att->offset & 0x80000000u) masks |= bit << 16;
            bad_stride |= att->stride;
            any_freq |= att->frequency;
            u32 nc = att->size ? att->size : 4u;
            if (nc > 4u) nc = 4u;
            const u32 type = att->type <= 7u ? att->type : 0u;
            *kp++ = att->offset;
            *kp++ = (att->stride << 8) | (nc << 4) | type;
            if (nc < 4u && type != 6u) {
                for (u32 lane = nc; lane < 4u; lane++) {
                    memcpy(kp, &def4[lane], 4);
                    kp++;
                }
            }
        } else {
            memcpy(kp, def4, 16);
            kp += 4;
        }
    }
    const u32 active_mask = masks & 0xFFFFu;
    const u32 main_mask = masks >> 16;
    if (vc_popcnt16(active_mask) > 8u || bad_stride > 0xFFFFFFu || (any_freq > 1u && !vc_nofreq())) {
        s_vcs.bypass++;
        return vc_ring_arrays(state, first, count, kind);
    }
    keybuf[0] = 0x10u | (u32)kind | (active_mask << 16);
    keybuf[1] = first;
    keybuf[2] = count;
    keybuf[3] = s_vp_layout.mask;
    u64 key = XXH3_64bits(keybuf, (size_t)(kp - keybuf) * sizeof(u32)); if (!key) key = 1;
    vc_ent* ent = NULL; vc_ent* victim = NULL;
    for (u32 n = 0; n < VC_PROBE; n++) {
        vc_ent* c = &s_vc[((u32)key + n) & (VC_N - 1)];
        if (c->key == key) { ent = c; break; }
        if (!c->key) { victim = c; break; }
        if (!victim || c->last_frame < victim->last_frame) victim = c;
    }
    vc_follow(ent ? ent : victim);
    const u32 stride = s_vp_layout.stride;
    int was_dirty = 0;
    if (ent && ent->idx_len == 0) {
        if (ent->valid && ent->gen == s_vca[ent->arena].gen && ent->stride == stride) {
            int ok = 1;
            if (ent->nspan) {
                const u32 nspan = ent->nspan;
                ok = vm_clean_since(ent->ea0, ent->len0, ent->ep0);
                if (ok && nspan > 1u) {
                    for (u32 i = 1; ok && i < nspan; i++)
                        ok = vm_clean_since(ent->sp[i - 1].ea, ent->sp[i - 1].len, ent->sp[i - 1].ep);
                }
            }
            if (ok && main_mask && ent->mn <= ent->mx)
                ok = vc_check_main_spans(ent, state, main_mask);
            if (ok) {
                vc_note_hit(ent);
                ent->streak = 0;
                *rec = ent->off; *buf = ent->arena + 1u;
                s_vcs.hit++; s_vcs.hit_v += ent->out;
                if (s_vc_stats) { LARGE_INTEGER t1; QueryPerformanceCounter(&t1); s_vcs.t_hit += (u64)(t1.QuadPart - t0.QuadPart); }
                return ent->out;
            }
            was_dirty = 1;
            if (ent->streak < 255u) ent->streak++;
        } else if (!ent->valid && ent->streak >= 2u && (s_vc_frame - ent->last_frame) <= 4u) {
            ent->last_frame = s_vc_frame;
            s_vcs.bypass++;
            return vc_ring_arrays(state, first, count, kind);
        }
        if (was_dirty && ent->streak >= 2u) {
            ent->valid = 0;
            if (s_vc_persist) vc_persist_drop(ent);   /* a dynamic buffer: the block is not needed */
            ent->last_frame = s_vc_frame;
            s_vcs.dirty++; s_vcst.invalidated++;
            s_vcs.bypass++;
            return vc_ring_arrays(state, first, count, kind);
        }
    }
    vc_arena* arena = &s_vca[s_vca_active];
    const u64 out_v = kind == 1 || kind == 2 ? (u64)(count - 2u) * 3u : (u64)count;
    const u64 arr_need = out_v * stride;
    const u64 arr_at = ((u64)arena->top + stride - 1u) / stride * stride;
    u64 arr_place = arr_at;
    u8 cls = 0;
    if (s_vc_persist) {
        if (!vc_persist_take(arr_need, ent, victim, &arr_place, &cls)) { s_vcs.full++; return vc_ring_arrays(state, first, count, kind); }
    } else if (arr_at + arr_need > s_vca_bytes) { s_vcs.full++; return vc_ring_arrays(state, first, count, kind); }
    u8 streak = 0;
    if (ent) { streak = was_dirty ? ent->streak : 0u; s_vcs.dirty++; s_vcst.invalidated++; }
    else { ent = victim; memset(ent, 0, sizeof *ent); ent->key = key; }
    ent->valid = 1; ent->nspan = 0;
    ent->idx_ea = 0; ent->idx_len = 0; ent->ep_idx = 0;
    ent->streak = streak;
    const u32 mn = first;
    const u32 mx = first + count - 1u;
    ent->mn = mn; ent->mx = mx;
    u32 seg_ea[8], seg_end[8];
    u32 nseg = 0, nmain = 0;
    for (u32 bits = active_mask; bits; bits &= bits - 1u) {
        const u32 ai = vc_ctz16(bits);
        const rsx_vertex_attrib* att = &state->vertex_attribs[ai];
        const vc_slot sl = { att->offset & 0x7FFFFFFFu, att->stride, (att->offset & 0x80000000u) ? 0u : 1u };
        const u64 span = (u64)(mx - mn) * sl.stride;
        u32 lo;
        if (span > (64u << 20) || !vc_slot_span(&sl, mn, span, &lo)) { s_vcs.noncontig++; ent->valid = 0; break; }
        const u32 len = (u32)span + 16u;
        if ((u64)lo + len > 0x100000000ull) { s_vcs.noncontig++; ent->valid = 0; break; }
        if (!sl.location) ent->main_ea[nmain++] = lo;
        const u32 end = lo + len - 1u;
        u32 j = nseg++;
        while (j > 0 && seg_ea[j - 1] > lo) {
            seg_ea[j] = seg_ea[j - 1];
            seg_end[j] = seg_end[j - 1];
            j--;
        }
        seg_ea[j] = lo; seg_end[j] = end;
    }
    if (ent->valid && nseg) {
        u32 w = 0;
        for (u32 i = 1; i < nseg; i++) {
            if ((seg_ea[i] >> 12) <= (seg_end[w] >> 12)) {
                if (seg_end[i] > seg_end[w]) seg_end[w] = seg_end[i];
            } else {
                w++;
                seg_ea[w] = seg_ea[i];
                seg_end[w] = seg_end[i];
            }
        }
        const u32 nw = w + 1u;
        ent->ea0 = seg_ea[0];
        ent->len0 = seg_end[0] - seg_ea[0] + 1u;
        ent->ep0 = vm_watch(ent->ea0, ent->len0);
        if (!ent->ep0) ent->valid = 0;
        for (u32 i = 1; i < nw; i++) {
            ent->sp[i - 1].ea = seg_ea[i];
            ent->sp[i - 1].len = seg_end[i] - seg_ea[i] + 1u;
            ent->sp[i - 1].ep = vm_watch(ent->sp[i - 1].ea, ent->sp[i - 1].len);
            if (!ent->sp[i - 1].ep) ent->valid = 0;
        }
        ent->nspan = (u8)nw;
    }
    if (!ent->valid) s_vcs.unwatched++;
    s_vc_io.dst = (VPSlot*)(arena->mem + arr_place);
    s_vc_io.room = arr_need;
    /* The conversion is a stage of its own inside the vertex stage (RSX_CHAIN_STAGES). */
    rsx_chain_stage_fill_begin(&s_chain);
    const u32 n = vc_ring_arrays(state, first, count, kind);
    rsx_chain_stage_fill_end(&s_chain);
    s_vc_io.dst = NULL;
    ent->off = (u32)arr_place; ent->out = n; ent->stride = (u16)stride;
    ent->arena = (u8)s_vca_active; ent->gen = arena->gen; ent->last_frame = s_vc_frame;
    if (s_vc_persist) vc_persist_own(ent, cls);
    else arena->top = (u32)(arr_at + (u64)n * stride);
    *rec = (u32)arr_place; *buf = s_vca_active + 1u;
    s_vcs.fill++; s_vcs.fill_v += n;
    s_vcst.uploads++; s_vcst.upload_bytes += (u64)n * stride;
    if (s_vc_stats) { LARGE_INTEGER t1; QueryPerformanceCounter(&t1); s_vcs.t_fill += (u64)(t1.QuadPart - t0.QuadPart); }
    return n;
}

#ifdef MOTORSTORM_NATIVE_SHADOW_PASS
/* ---- Native shadow pass consumer (issue 333): begin ----------------------
 * The producer (src/motorstorm/shadow_pass.cpp) compiles the FIFO words of
 * one shadow RenderList::Render into one MsNativeDrawPass and leaves one
 * sideband word (MS_NDL_MARKER_BASE | slot) in the FIFO. cellGcmSys.c takes
 * the slot and calls the functions of this section.
 *
 * Native mode: rsx_d3d12_submit_native_pass. np_walk follows the walk
 * contract of src/motorstorm/native_draw_list.h. The state of a group is
 * applied once, then the state of each draw, through rsx_process_method.
 * Each draw goes through the draw callback that the backend registered. That
 * is the callback the decoder calls for a guest draw. The vertex upload
 * (vc_upload), the record, the constant slot and the merge of the guest path
 * (RSX_DRAW_MERGE with RSX_SEG_MERGE) run unchanged. The result is one
 * record for one run of state-equal draws and one ExecuteIndirect for the
 * ranges of that record that are in one buffer (vp_seg_args). The walk ends
 * with ms_ndl_replay_end_state, so the decoder state after the pass is the
 * state after the guest words.
 *
 * Compare mode: the guest words run. rsx_d3d12_compare_guest_draw holds one
 * row per guest draw. rsx_d3d12_compare_native_pass_end walks the pass on a
 * copy of the state at the start of the span, with a backend that does
 * nothing. It compares the rows with the guest rows and the state after the
 * walk with the state after the guest words. The rows and the fields that
 * differ are in native_shadow_compare.csv.
 */
static void np_apply(void* userdata, u32 method, u32 data)
{
    rsx_process_method((rsx_state*)userdata, method, data);
}

typedef void (*NpDrawFn)(void* userdata, const MsNativeDraw* draw);

/* 1 when each index of the pass stays inside its array. Another unit
 * compiled the pass. One wrong index would read past an array on the
 * renderer thread. */
static int np_pass_valid(const MsNativeDrawPass* pass)
{
    if (!pass || pass->abi_version != MS_NDL_ABI_VERSION) return 0;
    if (pass->draw_count > MS_NDL_MAX_DRAWS || pass->group_count > MS_NDL_MAX_GROUPS ||
        pass->draw_attr_count > MS_NDL_MAX_DRAW_ATTRS ||
        pass->inline_vdata_count > MS_NDL_MAX_INLINE_VDATA ||
        pass->group_reg_write_count > MS_NDL_MAX_GROUP_REG_WRITES ||
        pass->const_block_count > MS_NDL_MAX_CONST_BLOCKS ||
        pass->const_word_count > MS_NDL_MAX_CONST_WORDS ||
        pass->tex_desc_count > MS_NDL_MAX_TEX_DESCS ||
        pass->vp_upload_count > MS_NDL_MAX_VP_UPLOADS ||
        pass->vp_ucode_word_count > MS_NDL_MAX_VP_UCODE_WORDS ||
        pass->end_state.reg_write_count > MS_NDL_MAX_END_REG_WRITES ||
        pass->end_state.const_write_count > pass->const_word_count) return 0;
    for (u32 d = 0; d < pass->draw_count; d++) {
        const MsNativeDraw* draw = &pass->draws[d];
        if (draw->count == 0 || draw->count > MS_NDL_MAX_VERTICES_PER_DRAW ||
            draw->prim_type < RSX_PRIMITIVE_POINTS || draw->prim_type > RSX_PRIMITIVE_POLYGON ||
            draw->attr_first > pass->draw_attr_count ||
            draw->attr_count > pass->draw_attr_count - draw->attr_first ||
            draw->inline_vdata_first > pass->inline_vdata_count ||
            draw->inline_vdata_count > pass->inline_vdata_count - draw->inline_vdata_first) return 0;
    }
    for (u32 g = 0; g < pass->group_count; g++) {
        const MsNativeGroup* group = &pass->groups[g];
        if (group->first_draw > pass->draw_count ||
            group->draw_count > pass->draw_count - group->first_draw ||
            group->reg_first > pass->group_reg_write_count ||
            group->reg_count > pass->group_reg_write_count - group->reg_first ||
            group->tex_first > pass->tex_desc_count ||
            group->tex_count > pass->tex_desc_count - group->tex_first ||
            group->vp_upload_first > pass->vp_upload_count ||
            group->vp_upload_count > pass->vp_upload_count - group->vp_upload_first ||
            (group->const_block_id != MS_NDL_NO_CONST_BLOCK &&
             group->const_block_id >= pass->const_block_count)) return 0;
    }
    for (u32 b = 0; b < pass->const_block_count; b++) {
        const MsNativeConstBlock* block = &pass->const_blocks[b];
        if (block->first_word > pass->const_word_count ||
            block->word_count > pass->const_word_count - block->first_word) return 0;
    }
    for (u32 u = 0; u < pass->vp_upload_count; u++) {
        const MsNativeVpUpload* upload = &pass->vp_uploads[u];
        if (upload->word_offset > pass->vp_ucode_word_count ||
            upload->word_count > pass->vp_ucode_word_count - upload->word_offset) return 0;
    }
    return 1;
}

/* Native mode counters, logged under [native-shadow] consumer. */
static struct {
    u64 passes, draws, rejected, walk_us, walk_us_max;
    u32 last_groups, last_draws, last_records, last_walk_us;
    u64 joined;   /* draws that joined the record of their group (issue 333) */
} s_np;

/* Group fast path (issue 333): a draw after the first of its group joins the
 * record of the group in place of the draw callback. Returns 1 when the
 * draw joined. host_epoch is the begin epoch of the last draw that took the
 * draw callback. The record side is np_join_upload and np_join_draw. */
typedef int (*NpJoinFn)(void* userdata, const MsNativeDraw* draw, u32 host_epoch);

/* Replays one pass onto st, by the walk contract of native_draw_list.h.
 * The draws of one BEGIN..END keep one SET_BEGIN_END pair across the groups
 * of that BEGIN..END, so a strip or a fan does not restart at a group. At
 * each draw the value fields of st equal the fields that the guest words
 * leave at that draw. After the last draw, ms_ndl_replay_end_state applies
 * the last writes of the pass. Returns the number of draws given to
 * draw_fn. */
static u32 np_walk(rsx_state* st, const MsNativeDrawPass* pass, NpDrawFn draw_fn, NpJoinFn join_fn,
                   void* userdata)
{
    u32 last_epoch = 0, replayed_begins = 0, delivered = 0, extra = 0, host_epoch = 0;
    for (u32 g = 0; g < pass->group_count; g++) {
        ms_ndl_replay_group_state(pass, g, np_apply, st);
        const MsNativeGroup* group = &pass->groups[g];
        for (u32 i = 0; i < group->draw_count; i++) {
            const u32 index = group->first_draw + i;
            const MsNativeDraw* draw = &pass->draws[index];
            ms_ndl_replay_draw_state(pass, index, np_apply, st);
            if (draw->begin_epoch_offset != last_epoch) {
                if (last_epoch) np_apply(st, NV4097_SET_BEGIN_END, 0);
                np_apply(st, NV4097_SET_BEGIN_END, draw->prim_type);
                last_epoch = draw->begin_epoch_offset;
                replayed_begins++;
            }
            /* Group fast path (issue 333): a draw after the first of its
             * group joins the record of the last draw that took the callback
             * when the record side accepts it. Else it takes the callback. */
            if (i && join_fn && join_fn(userdata, draw, host_epoch)) {
                s_np.joined++;
                delivered++;
                continue;
            }
            draw_fn(userdata, draw);
            host_epoch = st->begin_epoch;
            delivered++;
        }
    }
    if (last_epoch) np_apply(st, NV4097_SET_BEGIN_END, 0);
    ms_ndl_replay_end_state(pass, np_apply, st, replayed_begins, &extra);
    st->begin_epoch += extra;
    return delivered;
}

/* Native mode: the draw callback of the backend, the one the decoder calls
 * for a guest draw of the FIFO. */
static void np_record_draw(void* userdata, const MsNativeDraw* draw)
{
    (void)userdata;
    if (draw->flags & MS_NDL_DRAW_INDEXED) {
        if (s_d3d12_backend.draw_indexed)
            s_d3d12_backend.draw_indexed(s_d3d12_backend.userdata, draw->prim_type,
                                         draw->first_index, draw->count);
    } else if (s_d3d12_backend.draw_arrays) {
        s_d3d12_backend.draw_arrays(s_d3d12_backend.userdata, draw->prim_type,
                                    draw->first_index, draw->count);
    }
}

/* RSX_NATIVE_JOIN (default 1): the draws after the first of a group join the
 * record of the group. 0 gives every draw to the draw callback. */
static int np_join_on(void)
{
    const char* e = rsx_env_once("RSX_NATIVE_JOIN");
    return e ? atoi(e) != 0 : 1;
}

/* Native mode: one draw after the first of its group. Only an indexed
 * TRIANGLES draw joins. Returns 1 when the draw joined. */
static int np_join(void* userdata, const MsNativeDraw* draw, u32 host_epoch)
{
    (void)userdata;
    if (!(draw->flags & MS_NDL_DRAW_INDEXED) || draw->prim_type != RSX_PRIMITIVE_TRIANGLES) return 0;
    const rsx_state* st = s_d3d.current_rsx_state;
    u32 rec = 0, buf = 0;
    const u32 verts = np_join_upload(st, draw->first_index, draw->count, &rec, &buf);
    return verts && np_join_draw(st, host_epoch, rec, buf, verts) ? 1 : 0;
}

static u64 np_now_ticks(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (u64)t.QuadPart;
}
static u64 np_ticks_to_us(u64 ticks)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart ? ticks * 1000000ull / (u64)f.QuadPart : 0u;
}

#define NP_LOG_PASSES 8u
#define NP_LOG_EVERY 100u

int rsx_d3d12_submit_native_pass(rsx_state* st, const MsNativeDrawPass* pass)
{
    if (!st) return 0;
    if (!np_pass_valid(pass)) {
        s_np.rejected++;
        if (s_np.rejected <= 4u)
            fprintf(stderr, "[native-shadow] consumer: pass %u refused (ABI %u, index range)\n",
                    pass ? pass->pass_id : 0u, pass ? pass->abi_version : 0u);
        return 0;
    }
    const u64 t0 = np_now_ticks();
    const u32 records_before = s_d3d.draw_count;
    const rsx_state* const state_before = s_d3d.current_rsx_state;
    s_d3d.current_rsx_state = st;
    const u32 draws = np_walk(st, pass, np_record_draw, np_join_on() ? np_join : NULL, NULL);
    s_d3d.current_rsx_state = state_before;
    const u64 us = np_ticks_to_us(np_now_ticks() - t0);
    s_np.passes++;
    s_np.draws += draws;
    s_np.walk_us += us;
    if (us > s_np.walk_us_max) s_np.walk_us_max = us;
    s_np.last_groups = pass->group_count;
    s_np.last_draws = draws;
    /* 0 when a capacity drain inside the pass emptied the record array. */
    s_np.last_records = s_d3d.draw_count >= records_before ? s_d3d.draw_count - records_before : 0u;
    s_np.last_walk_us = (u32)us;
    if (s_np.passes <= NP_LOG_PASSES || s_np.passes % NP_LOG_EVERY == 0u)
        fprintf(stderr, "[native-shadow] consumer native_passes=%llu draws=%llu rejected=%llu "
                "last: groups=%u draws=%u new_records=%u walk_us=%u mean_us=%llu max_us=%llu "
                "joined=%llu\n",
                (unsigned long long)s_np.passes, (unsigned long long)s_np.draws,
                (unsigned long long)s_np.rejected, s_np.last_groups, s_np.last_draws,
                s_np.last_records, s_np.last_walk_us,
                (unsigned long long)(s_np.walk_us / s_np.passes),
                (unsigned long long)s_np.walk_us_max, (unsigned long long)s_np.joined);
    return 1;
}

/* ---- Compare mode ------------------------------------------------------ */

/* Every field of rsx_state with its rule here.
 * NP_K_VALUE: hashed at each draw, compared after the pass.
 * NP_K_TEXTURE: array of rsx_texture_state. The dirty member is a flag.
 * NP_K_CONSTANTS: vertex_constants, hashed again when vertex_constants_seq
 *   changes. Compared after the pass.
 * NP_K_UCODE: vp_ucode[0..vp_ucode_bytes), hashed again when vp_ucode_epoch
 *   changes. The bytes up to the larger vp_ucode_bytes are compared.
 * NP_K_CURSOR: a write cursor: transform_program_load, transform_constant_load,
 *   vertex_constants_lo, vertex_constants_hi, vp_ucode_write. The replay
 *   writes each slot through its address, so the cursor of a draw differs
 *   from the one of the guest words. Not hashed. Compared after the pass:
 *   the words after the pass use the cursor.
 * NP_K_COUNTER: a write counter or its epoch. The replay applies the last
 *   write of each slot, not each write of the guest FIFO, so the counts
 *   differ. Not hashed, not compared.
 * NP_K_FLAG: a dirty flag. Not hashed. After the pass the state of the walk
 *   must have each flag that the guest words left set. */
typedef enum { NP_K_VALUE, NP_K_TEXTURE, NP_K_CONSTANTS, NP_K_UCODE, NP_K_CURSOR, NP_K_COUNTER,
               NP_K_FLAG } NpFieldKind;
typedef struct { const char* name; size_t offset, size; NpFieldKind kind; } NpField;
#define NP_STATE_FIELDS(F, T, C, U, R, S, D) \
    F(surface_format) \
    F(surface_color_offset) F(surface_color_pitch) F(surface_color_dma) \
    F(surface_zeta_offset) F(surface_zeta_pitch) \
    F(surface_clip_x) F(surface_clip_y) F(surface_clip_w) F(surface_clip_h) \
    F(color_target) \
    F(viewport_x) F(viewport_y) F(viewport_w) F(viewport_h) \
    F(clip_min) F(clip_max) \
    F(scissor_x) F(scissor_y) F(scissor_w) F(scissor_h) \
    F(color_clear_value) F(zstencil_clear_value) \
    F(blend_enable) F(blend_enable_mrt) F(blend_sfactor) F(blend_dfactor) \
    F(blend_equation) F(blend_color) \
    F(depth_test_enable) F(depth_func) F(depth_mask) \
    F(stencil_test_enable) F(stencil_func) F(stencil_ref) F(stencil_mask) \
    F(stencil_write_mask) F(stencil_op_fail) F(stencil_op_zfail) F(stencil_op_zpass) \
    F(cull_face_enable) F(cull_face) F(front_face) \
    F(poly_offset_fill) F(poly_offset_factor) F(poly_offset_units) \
    F(color_mask) F(color_mask_mrt) D(color_mask_dirty) \
    F(alpha_test_enable) F(alpha_func) F(alpha_ref) D(alpha_dirty) \
    F(fog_mode) F(fog_param0) F(fog_param1) \
    T(textures) T(vertex_textures) \
    F(vertex_attribs) F(vertex_data4f) F(frequency_divider_op) \
    F(primitive_type) F(in_begin_end) \
    F(begin_epoch) F(index_array_offset) F(index_array_dma) \
    F(restart_index_enable) F(restart_index) \
    F(shader_program) F(shader_control) F(fragment_program_addr) \
    F(vertex_attrib_output_mask) F(vertex_attrib_input_mask) \
    F(transform_branch_bits) R(transform_program_load) F(transform_program_start) \
    R(transform_constant_load) D(shader_dirty) \
    C(vertex_constants) \
    R(vertex_constants_lo) R(vertex_constants_hi) D(vertex_constants_dirty) \
    S(vertex_constants_seq) S(vertex_constants_slot_seq) \
    U(vp_ucode) R(vp_ucode_write) F(vp_ucode_bytes) S(vp_ucode_epoch) D(vp_dirty) \
    D(surface_dirty) D(viewport_dirty) D(blend_dirty) D(depth_dirty) \
    D(stencil_dirty) D(texture_dirty) D(vertex_dirty)
static const NpField s_np_fields[] = {
#define NP_FIELD_ROW(name, kind) { #name, offsetof(rsx_state, name), sizeof(((rsx_state*)0)->name), kind },
#define NP_F(name) NP_FIELD_ROW(name, NP_K_VALUE)
#define NP_T(name) NP_FIELD_ROW(name, NP_K_TEXTURE)
#define NP_C(name) NP_FIELD_ROW(name, NP_K_CONSTANTS)
#define NP_U(name) NP_FIELD_ROW(name, NP_K_UCODE)
#define NP_R(name) NP_FIELD_ROW(name, NP_K_CURSOR)
#define NP_S(name) NP_FIELD_ROW(name, NP_K_COUNTER)
#define NP_D(name) NP_FIELD_ROW(name, NP_K_FLAG)
    NP_STATE_FIELDS(NP_F, NP_T, NP_C, NP_U, NP_R, NP_S, NP_D)
#undef NP_FIELD_ROW
#undef NP_F
#undef NP_T
#undef NP_C
#undef NP_U
#undef NP_R
#undef NP_S
#undef NP_D
};
#define NP_FIELD_COUNT ((u32)(sizeof s_np_fields / sizeof s_np_fields[0]))

#define NP_FNV_BASIS 14695981039346656037ull
#define NP_FNV_PRIME 1099511628211ull
/* FNV-1a over the 4-byte words of bytes. salt keeps the words of two fields
 * apart. */
static u64 np_hash_words(u64 h, const void* data, size_t bytes, u32 salt)
{
    const u32* words = (const u32*)data;
    h ^= salt;
    h *= NP_FNV_PRIME;
    for (size_t i = 0; i < bytes / 4u; i++) {
        h ^= words[i];
        h *= NP_FNV_PRIME;
    }
    return h;
}

/* The constants and the vertex program words change between draws, not at
 * every draw. Each list keeps their hash for one state object and computes
 * it again when the write counter of the decoder changes. */
typedef struct { const rsx_state* st; u32 seq; u64 epoch, constants, ucode; int have; } NpHashCache;

/* A hash of the fields of st that decide the GPU state of a draw. Two
 * decoder states with one hash make the same GPU state. */
static u64 np_state_hash(const rsx_state* st, NpHashCache* cache)
{
    if (cache->st != st) {
        cache->st = st; cache->seq = 0; cache->epoch = 0; cache->constants = 0; cache->ucode = 0;
        cache->have = 0;
    }
    const unsigned char* base = (const unsigned char*)st;
    u64 h = NP_FNV_BASIS;
    for (u32 i = 0; i < NP_FIELD_COUNT; i++) {
        const NpField* f = &s_np_fields[i];
        switch (f->kind) {
        case NP_K_VALUE:
            h = np_hash_words(h, base + f->offset, f->size, i);
            break;
        case NP_K_TEXTURE:
            for (size_t e = 0; e < f->size / sizeof(rsx_texture_state); e++)
                h = np_hash_words(h, base + f->offset + e * sizeof(rsx_texture_state),
                                  offsetof(rsx_texture_state, dirty), i);
            break;
        case NP_K_CONSTANTS:
            if (!(cache->have & 1) || cache->seq != st->vertex_constants_seq) {
                cache->constants = np_hash_words(NP_FNV_BASIS, st->vertex_constants,
                                                 sizeof st->vertex_constants, 0);
                cache->seq = st->vertex_constants_seq;
                cache->have |= 1;
            }
            h = np_hash_words(h, &cache->constants, sizeof cache->constants, i);
            break;
        case NP_K_UCODE:
            if (!(cache->have & 2) || cache->epoch != st->vp_ucode_epoch) {
                cache->ucode = np_hash_words(NP_FNV_BASIS, st->vp_ucode, st->vp_ucode_bytes & ~3u, 0);
                cache->epoch = st->vp_ucode_epoch;
                cache->have |= 2;
            }
            h = np_hash_words(h, &cache->ucode, sizeof cache->ucode, i);
            break;
        case NP_K_CURSOR:
        case NP_K_COUNTER:
        case NP_K_FLAG:
            break;   /* cursors, counters and flags: not part of the GPU state of a draw */
        }
    }
    return h;
}

/* Compares the state after the walk (walk) with the state after the guest
 * words (live), field by field. Names the fields that differ in names, up
 * to names_bytes - 1 characters. Returns the number of fields that differ.
 * The first 8 bytes of the first field that differs are in walk_value and
 * live_value. */
static u32 np_state_compare(const rsx_state* walk, const rsx_state* live, char* names,
                            size_t names_bytes, u64* walk_value, u64* live_value)
{
    const unsigned char* wa = (const unsigned char*)walk;
    const unsigned char* la = (const unsigned char*)live;
    u32 diff = 0;
    size_t used = 0;
    if (names_bytes) names[0] = 0;
    *walk_value = 0;
    *live_value = 0;
    for (u32 i = 0; i < NP_FIELD_COUNT; i++) {
        const NpField* f = &s_np_fields[i];
        const unsigned char* wf = wa + f->offset;
        const unsigned char* lf = la + f->offset;
        int differs = 0;
        size_t bytes = f->size;
        switch (f->kind) {
        case NP_K_VALUE:
        case NP_K_CURSOR:
            differs = memcmp(wf, lf, bytes) != 0;
            break;
        case NP_K_TEXTURE:
            for (size_t e = 0; e < bytes && !differs; e += sizeof(rsx_texture_state))
                differs = memcmp(wf + e, lf + e, offsetof(rsx_texture_state, dirty)) != 0;
            break;
        case NP_K_CONSTANTS:
            differs = memcmp(wf, lf, bytes) != 0;
            break;
        case NP_K_UCODE:
            bytes = (walk->vp_ucode_bytes > live->vp_ucode_bytes ? walk->vp_ucode_bytes : live->vp_ucode_bytes) & ~3u;
            differs = memcmp(wf, lf, bytes) != 0;
            break;
        case NP_K_FLAG: {
            int flag_walk = 0, flag_live = 0;
            memcpy(&flag_walk, wf, sizeof flag_walk);
            memcpy(&flag_live, lf, sizeof flag_live);
            differs = flag_walk < flag_live;
            bytes = sizeof flag_walk;
            break;
        }
        case NP_K_COUNTER:
            break;
        }
        if (!differs) continue;
        diff++;
        if (used + 1u < names_bytes) {
            if (used) { names[used++] = ','; }
            size_t n = 0;
            for (; n + used + 1u < names_bytes && f->name[n]; n++) names[used + n] = f->name[n];
            names[used + n] = 0;
            used += n;
        }
        if (diff == 1) {
            /* The first two words of the field, for the log. */
            u32 w[2] = {0, 0}, l[2] = {0, 0};
            memcpy(w, wf, bytes >= 8u ? 8u : bytes);
            memcpy(l, lf, bytes >= 8u ? 8u : bytes);
            *walk_value = (u64)w[0] | ((u64)w[1] << 32);
            *live_value = (u64)l[0] | ((u64)l[1] << 32);
        }
    }
    return diff;
}

/* The backend of the compare walk: every callback does nothing. The walk
 * runs on a copy of the state, so the live backend must not see it. */
static void np_nothing_void(void* userdata) { (void)userdata; }
static void np_nothing_state(void* userdata, const rsx_state* state) { (void)userdata; (void)state; }
static void np_nothing_present(void* userdata, u32 buffer_id) { (void)userdata; (void)buffer_id; }
static void np_nothing_draw(void* userdata, u32 primitive, u32 first, u32 count)
{ (void)userdata; (void)primitive; (void)first; (void)count; }
static void np_nothing_texture(void* userdata, u32 unit, const rsx_texture_state* tex)
{ (void)userdata; (void)unit; (void)tex; }
static void np_nothing_clear(void* userdata, u32 flags, u32 color, float depth, u8 stencil)
{ (void)userdata; (void)flags; (void)color; (void)depth; (void)stencil; }
static int np_nothing_init(void* userdata, u32 width, u32 height)
{ (void)userdata; (void)width; (void)height; return 0; }
/* Members in the order of rsx_backend. */
static rsx_backend s_np_noop_backend = {
    NULL, np_nothing_init, np_nothing_void, np_nothing_void, np_nothing_void, np_nothing_present,
    np_nothing_state, np_nothing_state, np_nothing_state, np_nothing_state, np_nothing_state,
    np_nothing_state, np_nothing_state, np_nothing_state,
    np_nothing_clear, np_nothing_draw, np_nothing_draw, np_nothing_texture };

/* One draw of one list: the first index or vertex, the count, the primitive
 * type, and the hash of the decoder state at the draw. */
typedef struct { u32 first, count, prim, indexed; u64 hash; } NpCmpRow;
typedef struct { NpCmpRow* v; u32 n, cap; } NpCmpList;

static struct {
    int active, failed;
    const MsNativeDrawPass* pass;
    rsx_state* walk;              /* the copy of the state at the start of the span */
    NpCmpList guest, native;
    NpHashCache guest_cache, native_cache;
    u64 passes, overflow, mismatch_passes;
    FILE* csv;
    u32 csv_rows, csv_full;       /* rows written, passes that wrote every row */
    int csv_checked, csv_stopped;
} s_npc;

static int npc_push(NpCmpList* list, const NpCmpRow* row)
{
    if (list->n == list->cap) {
        const u32 cap = list->cap ? list->cap * 2u : 4096u;
        NpCmpRow* v = (NpCmpRow*)realloc(list->v, (size_t)cap * sizeof *v);
        if (!v) return 0;
        list->v = v;
        list->cap = cap;
    }
    list->v[list->n++] = *row;
    return 1;
}

#define NP_CSV_FULL_PASSES 2u
#define NP_CSV_MAX_ROWS 400000u
#define NP_COMPARE_NAME "native_shadow_compare.csv"

/* native_shadow_compare.csv: the path in RSX_NATIVE_SHADOW_COMPARE_CSV, or
 * the file next to the RSX_PHASE_CSV file. Opens at the first row. */
static FILE* npc_csv(void)
{
    if (s_npc.csv_checked) return s_npc.csv;
    s_npc.csv_checked = 1;
    const char* own = rsx_env_once("RSX_NATIVE_SHADOW_COMPARE_CSV");
    char path[1024];
    const char* use = (own && *own) ? own : NULL;
    const char* phases = rsx_env_once("RSX_PHASE_CSV");
    if (!use && phases && *phases) {
        const char* slash = strrchr(phases, '\\');
        const char* other = strrchr(phases, '/');
        if (other && (!slash || other > slash)) slash = other;
        const size_t dir = slash ? (size_t)(slash - phases) + 1u : 0u;
        if (dir + sizeof NP_COMPARE_NAME <= sizeof path) {
            memcpy(path, phases, dir);
            memcpy(path + dir, NP_COMPARE_NAME, sizeof NP_COMPARE_NAME);
            use = path;
        }
    }
    if (!use) return NULL;
    s_npc.csv = fopen(use, "w");
    if (s_npc.csv)
        fprintf(s_npc.csv, "pass_id,kind,draw,first,count,prim,indexed,native_hash,"
                           "guest_first,guest_count,guest_hash,eq,reason,walk_value,live_value\n");
    else
        fprintf(stderr, "[native-shadow] consumer: cannot open %s\n", use);
    return s_npc.csv;
}

/* One row for a native draw. g is the guest row that holds its last vertex,
 * NULL when there is none. why names the difference of the row, NULL when
 * the row is equal. The file holds each row of the first passes and each
 * row that differs. */
static void npc_csv_draw(u32 pass_id, u32 draw, const NpCmpRow* n, const NpCmpRow* g, const char* why)
{
    FILE* f = npc_csv();
    if (!f || s_npc.csv_stopped) return;
    if (!why && s_npc.csv_full >= NP_CSV_FULL_PASSES) return;
    if (s_npc.csv_rows >= NP_CSV_MAX_ROWS) {
        s_npc.csv_stopped = 1;
        fprintf(stderr, "[native-shadow] consumer: compare CSV stopped at %u rows\n", s_npc.csv_rows);
        return;
    }
    s_npc.csv_rows++;
    fprintf(f, "%u,draw,%u,%u,%u,%u,%u,%016llX,%u,%u,%016llX,%u,%s,,\n",
            pass_id, draw, n->first, n->count, n->prim, n->indexed, (unsigned long long)n->hash,
            g ? g->first : 0u, g ? g->count : 0u, (unsigned long long)(g ? g->hash : 0u),
            why ? 0u : 1u, why ? why : "");
}

/* One row for a field of the state after the pass. */
static void npc_csv_field(u32 pass_id, const char* name, u64 walk_value, u64 live_value)
{
    FILE* f = npc_csv();
    if (!f || s_npc.csv_stopped || s_npc.csv_rows >= NP_CSV_MAX_ROWS) return;
    s_npc.csv_rows++;
    fprintf(f, "%u,end,,,,,,,,,,,,%s,%016llX,%016llX\n", pass_id, name,
            (unsigned long long)walk_value, (unsigned long long)live_value);
}

void rsx_d3d12_compare_native_pass_begin(rsx_state* st, const MsNativeDrawPass* pass)
{
    if (s_npc.failed) return;
    if (!s_npc.walk) {
        s_npc.walk = (rsx_state*)malloc(sizeof *s_npc.walk);
        if (!s_npc.walk) {
            s_npc.failed = 1;
            fprintf(stderr, "[native-shadow] consumer: compare mode off, no memory for the state copy\n");
            return;
        }
    }
    if (s_npc.active) rsx_d3d12_compare_native_pass_end(st);   /* the span before lost its end address */
    memcpy(s_npc.walk, st, sizeof *s_npc.walk);
    memset(&s_npc.guest_cache, 0, sizeof s_npc.guest_cache);
    s_npc.guest.n = 0;
    s_npc.overflow = 0;
    s_npc.pass = pass;
    s_npc.active = 1;
}

void rsx_d3d12_compare_guest_draw(rsx_state* st, int indexed, u32 primitive, u32 first, u32 count)
{
    if (!s_npc.active || count == 0) return;
    NpCmpRow row;
    row.first = first; row.count = count; row.prim = primitive;
    row.indexed = indexed ? 1u : 0u;
    row.hash = np_state_hash(st, &s_npc.guest_cache);
    if (!npc_push(&s_npc.guest, &row)) s_npc.overflow++;
}

static void npc_native_row(void* userdata, const MsNativeDraw* draw)
{
    NpCmpRow row;
    row.first = draw->first_index; row.count = draw->count; row.prim = draw->prim_type;
    row.indexed = (draw->flags & MS_NDL_DRAW_INDEXED) ? 1u : 0u;
    row.hash = np_state_hash((const rsx_state*)userdata, &s_npc.native_cache);
    if (!npc_push(&s_npc.native, &row)) s_npc.overflow++;
}

/* Compares the walk of the pass with the guest rows of the span, then the
 * state after the walk with the live state. The producer compiles chunks of
 * one BEGIN..END into one draw and the decoder reports each chunk, so the
 * lists advance by vertices: a native draw can cover several guest rows. */
void rsx_d3d12_compare_native_pass_end(rsx_state* st)
{
    if (!s_npc.active) return;
    s_npc.active = 0;
    const MsNativeDrawPass* pass = s_npc.pass;
    s_npc.pass = NULL;
    s_npc.native.n = 0;
    const u32 pass_id = pass ? pass->pass_id : 0u;
    const char* reason = NULL;
    u32 draws = 0, mismatched = 0;
    if (!np_pass_valid(pass)) {
        reason = "pass refused";
    } else {
        /* The walk runs on the copy. The backend without effect keeps the
         * callbacks of the decoder away from the live backend. */
        rsx_backend* const live = rsx_get_backend();
        rsx_set_backend(&s_np_noop_backend);
        memset(&s_npc.native_cache, 0, sizeof s_npc.native_cache);
        draws = np_walk(s_npc.walk, pass, npc_native_row, NULL, s_npc.walk);
        rsx_set_backend(live);
    }
    u32 ni = 0, gi = 0, marked = 0;
    const char* row_why = NULL;
    u64 nr = s_npc.native.n ? s_npc.native.v[0].count : 0u;
    u64 gr = s_npc.guest.n ? s_npc.guest.v[0].count : 0u;
    while (ni < s_npc.native.n && gi < s_npc.guest.n) {
        const NpCmpRow* n = &s_npc.native.v[ni];
        const NpCmpRow* g = &s_npc.guest.v[gi];
        const u32 n_first = n->first + (u32)(n->count - nr);
        const u32 g_first = g->first + (u32)(g->count - gr);
        if (!row_why) {
            if (n->indexed != g->indexed) row_why = "indexed";
            else if (n->prim != g->prim) row_why = "prim";
            else if (n_first != g_first) row_why = "first";
            else if (n->hash != g->hash) row_why = "state";
        }
        if (row_why) {
            if (!marked) { marked = 1; mismatched++; }
            if (!reason) reason = row_why;
        }
        const u64 take = nr < gr ? nr : gr;
        nr -= take;
        gr -= take;
        if (!nr) {
            if (row_why || s_npc.csv_full < NP_CSV_FULL_PASSES)
                npc_csv_draw(pass_id, ni, n, g, row_why);
            ni++;
            marked = 0;
            row_why = NULL;
            if (ni < s_npc.native.n) nr = s_npc.native.v[ni].count;
        }
        if (!gr) {
            gi++;
            if (gi < s_npc.guest.n) gr = s_npc.guest.v[gi].count;
        }
    }
    if (ni < s_npc.native.n) {
        mismatched += s_npc.native.n - ni;
        if (!reason) reason = "guest draws missing";
    }
    if (gi < s_npc.guest.n) {
        mismatched += s_npc.guest.n - gi;
        if (!reason) reason = "native draws missing";
    }
    if (s_npc.overflow && !reason) reason = "row list full";
    char names[512];
    u64 walk_value = 0, live_value = 0;
    const u32 fields = np_state_compare(s_npc.walk, st, names, sizeof names, &walk_value, &live_value);
    if (fields) npc_csv_field(pass_id, names, walk_value, live_value);
    ms_ndl_record_compare_result(draws, mismatched, fields);
    s_npc.passes++;
    if (s_npc.csv_full < ~0u) s_npc.csv_full++;
    if (s_npc.csv && (s_npc.csv_full <= NP_CSV_FULL_PASSES || mismatched || fields)) fflush(s_npc.csv);
    if (mismatched || fields) s_npc.mismatch_passes++;
    if (s_npc.passes <= NP_LOG_PASSES || s_npc.passes % NP_LOG_EVERY == 0u ||
        ((mismatched || fields) && s_npc.mismatch_passes <= 32u)) {
        MsNativePassCounters totals;
        ms_ndl_get_counters(&totals);
        fprintf(stderr, "[native-shadow] compare pass_id=%u native_draws=%u guest_draws=%u "
                "mismatched=%u first=%s end_state_fields=%u [%s] total: passes=%u draws=%u "
                "mismatched=%u end_state=%u\n",
                pass_id, draws, s_npc.guest.n, mismatched, reason ? reason : "equal", fields, names,
                (unsigned)totals.compare_passes, (unsigned)totals.compare_draws,
                (unsigned)totals.compare_mismatches, (unsigned)totals.compare_end_state_mismatches);
    }
}
/* ---- Native shadow pass consumer (issue 333): end ------------------------ */
#endif /* MOTORSTORM_NATIVE_SHADOW_PASS */

#else /* !_WIN32 */

#include <ps3emu/ps3types.h>   /* u32 (header includes above are inside the _WIN32 guard) */
#include <stdio.h>

/* Stub for non-Windows — D3D12 is Windows-only */
int rsx_d3d12_backend_init(u32 w, u32 h, const char* t)
{
    (void)w; (void)h; (void)t;
    printf("[D3D12] Not available on this platform (use Vulkan backend)\n");
    return -1;
}
void rsx_d3d12_backend_shutdown(void) {}
int rsx_d3d12_backend_pump_messages(void) { return 0; }
void rsx_d3d12_backend_present(void) {}

#endif /* _WIN32 */
