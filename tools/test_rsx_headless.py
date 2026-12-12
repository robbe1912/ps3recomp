#!/usr/bin/env python3
"""Test RSX_HEADLESS=1 offscreen D3D12 backend mode.

Verifies:
1. Source guards for window, swap chain, Present, frame_index, and pump_messages.
2. Strict RSX_HEADLESS parser and read-once caching (sliced from rsx_d3d12_backend.c).
3. move_to_next_frame(presented) behavior for headless and swap-chain paths.
4. Full compilation and real D3D12 execution of rsx_d3d12_backend.c in headless
   mode (no HWND, no IDXGISwapChain3, valid offscreen render targets, frame_index
   flipping, pump_messages returning 0, RSX_CAP_SCREEN_ONLY BMP readback pixel
   verification, optional D3D12 debug layer info-queue check, and clean shutdown).

Skips cleanly on non-Windows hosts. Defaults to DXGI WARP software adapter so it
runs reliably on CI runners without a hardware GPU and without contending with a
busy host GPU; pass --hardware to exercise the default hardware adapter.
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BACKEND = ROOT / "libs" / "video" / "rsx_d3d12_backend.c"


def slice_between(text: str, start_marker: str, end_marker: str) -> str:
    start = text.index(start_marker)
    end = text.index(end_marker, start)
    return text[start:end]


def slice_headless_helpers(text: str) -> str:
    return slice_between(
        text,
        "/* RSX_HEADLESS: offscreen rendering without a Win32 window or DXGI swap chain.",
        "\nstatic int init_d3d12(",
    )


def slice_move_to_next_frame(text: str) -> str:
    return slice_between(
        text,
        "static void move_to_next_frame(int presented)",
        "\n}\n",
    ) + "\n}\n"


def check_source_contract(text: str) -> None:
    def must_contain(needle: str) -> None:
        if needle not in text:
            raise AssertionError(f"missing required text in {BACKEND.name}: {needle!r}")

    def must_order(scope: str, label: str, markers: list[str]) -> None:
        pos = -1
        for marker in markers:
            nxt = scope.find(marker, pos + 1)
            if nxt < 0:
                raise AssertionError(f"{label}: missing marker {marker!r} after offset {pos}")
            pos = nxt

    must_contain("int  headless;")

    init_fn = slice_between(
        text,
        "int rsx_d3d12_backend_init(u32 width, u32 height, const char* title)",
        "\nvoid rsx_d3d12_backend_shutdown(void)",
    )
    must_order(
        init_fn,
        "rsx_d3d12_backend_init",
        [
            "if (rsx_headless_read_once(&s_d3d.headless) != 0) {",
            "if (!s_d3d.headless) {",
            "s_d3d.hwnd = create_window(width, height, title);",
            "if (init_d3d12(width, height) != 0)",
            "release_d3d12_core_resources();",
        ],
    )

    init_d3d = slice_between(
        text,
        "static int init_d3d12(u32 width, u32 height)",
        "\n}\n",
    )
    must_order(
        init_d3d,
        "init_d3d12",
        [
            "if (!s_d3d.headless) {",
            "CreateSwapChainForHwnd(",
            "MakeWindowAssociation(factory, s_d3d.hwnd, DXGI_MWA_NO_ALT_ENTER)",
            "GetCurrentBackBufferIndex(",
            "} else {",
            "s_d3d.swap_chain = NULL;",
            "s_d3d.frame_index = 0;",
            "if (!s_d3d.headless) {",
            "GetBuffer(",
            "} else {",
            "D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET",
            "D3D12_RESOURCE_STATE_PRESENT",
            "[D3D12] Headless mode:",
        ],
    )

    render_fn = slice_between(
        text,
        "static void render_frame(void)",
        "\n}\n",
    )
    must_order(
        render_fn,
        "render_frame",
        [
            "if (s_present_this_frame) {",
            "if (!s_d3d.headless) {",
            "s_d3d.swap_chain->lpVtbl->Present(",
            "rdoc_present(s_d3d.device,s_d3d.hwnd);",
            "rsx_record_batch_presented(&s_record_batch);",
            "vc_frame();",
            "move_to_next_frame(s_present_this_frame);",
        ],
    )

    pump_fn = slice_between(
        text,
        "int rsx_d3d12_backend_pump_messages(void)",
        "\nvoid rsx_d3d12_backend_present(void)",
    )
    must_order(
        pump_fn,
        "rsx_d3d12_backend_pump_messages",
        [
            "cpu_surface_flush_recorded(1);",
            "cpu_surface_snapshot_pending()",
            "cpu_surface_service(0);",
            "if (s_d3d.hwnd) {",
            "PeekMessageA(",
            "return s_d3d.window_closed ? -1 : 0;",
        ],
    )


UNIT_HARNESS = r"""
#define _CRT_SECURE_NO_WARNINGS
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define FRAME_COUNT 2

typedef struct FakeDevice FakeDevice;
typedef struct FakeDeviceVtbl {
    HRESULT (__stdcall *GetDeviceRemovedReason)(FakeDevice* self);
} FakeDeviceVtbl;
struct FakeDevice { FakeDeviceVtbl* lpVtbl; };

static HRESULT __stdcall fake_removed_reason(FakeDevice* d) { (void)d; return S_OK; }

typedef struct FakeQueue FakeQueue;
typedef struct FakeQueueVtbl {
    HRESULT (__stdcall *Signal)(FakeQueue* self, void* fence, u64 value);
} FakeQueueVtbl;
struct FakeQueue { FakeQueueVtbl* lpVtbl; u64 last_signal; int signal_calls; };

typedef struct FakeFence FakeFence;
typedef struct FakeFenceVtbl {
    u64 (__stdcall *GetCompletedValue)(FakeFence* self);
    HRESULT (__stdcall *SetEventOnCompletion)(FakeFence* self, u64 value, HANDLE ev);
} FakeFenceVtbl;
struct FakeFence { FakeFenceVtbl* lpVtbl; u64 completed; int wait_calls; };

typedef struct FakeSwap FakeSwap;
typedef struct FakeSwapVtbl {
    UINT (__stdcall *GetCurrentBackBufferIndex)(FakeSwap* self);
} FakeSwapVtbl;
struct FakeSwap { FakeSwapVtbl* lpVtbl; UINT index; int query_calls; };

static HRESULT __stdcall fake_signal(FakeQueue* q, void* f, u64 v) {
    (void)f;
    q->last_signal = v;
    q->signal_calls++;
    return S_OK;
}
static u64 __stdcall fake_completed(FakeFence* f) { return f->completed; }
static HRESULT __stdcall fake_set_event(FakeFence* f, u64 v, HANDLE ev) {
    (void)v;
    f->wait_calls++;
    SetEvent(ev);
    return S_OK;
}
static UINT __stdcall fake_backbuffer_idx(FakeSwap* s) {
    s->query_calls++;
    return s->index;
}

static struct {
    FakeDevice* device;
    FakeQueue*  cmd_queue;
    FakeFence*  fence;
    HANDLE      fence_event;
    FakeSwap*   swap_chain;
    u64         fence_values[FRAME_COUNT];
    u32         frame_index;
} s_d3d;

@HEADLESS_HELPERS@
@MOVE_TO_NEXT_FRAME@

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "CHECK failed at line %d: %s\n", __LINE__, #cond); \
        return 1; \
    } \
} while (0)

static int run_parse_and_move_tests(void) {
    int out = 99;
    CHECK(rsx_headless_parse(NULL, &out) == 0 && out == 0);
    out = 99;
    CHECK(rsx_headless_parse("", &out) == 0 && out == 0);
    out = 99;
    CHECK(rsx_headless_parse("0", &out) == 0 && out == 0);
    out = 99;
    CHECK(rsx_headless_parse("1", &out) == 0 && out == 1);

    const char* bad[] = {
        "2", "-1", "true", "false", "on", "off",
        "00", "01", " 0", "0 ", "1 ", "yes", "no", "headless"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        out = 77;
        CHECK(rsx_headless_parse(bad[i], &out) == -1);
        CHECK(out == 77);
    }

    FakeDeviceVtbl dv = { fake_removed_reason };
    FakeQueueVtbl  qv = { fake_signal };
    FakeFenceVtbl  fv = { fake_completed, fake_set_event };
    FakeSwapVtbl   sv = { fake_backbuffer_idx };
    FakeDevice d = { &dv };
    FakeQueue  q = { &qv, 0, 0 };
    FakeFence  f = { &fv, 100, 0 };
    FakeSwap   s = { &sv, 1, 0 };

    memset(&s_d3d, 0, sizeof(s_d3d));
    s_d3d.device = &d;
    s_d3d.cmd_queue = &q;
    s_d3d.fence = &f;
    s_d3d.fence_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_d3d.swap_chain = NULL;
    s_d3d.frame_index = 0;
    s_d3d.fence_values[0] = 1;
    s_d3d.fence_values[1] = 0;

    /* Headless non-presenting batch: frame_index must stay 0. */
    move_to_next_frame(0);
    CHECK(s_d3d.frame_index == 0);
    CHECK(q.last_signal == 1);
    CHECK(s_d3d.fence_values[0] == 2);

    /* Headless presenting batch: frame_index flips 0 -> 1 -> 0. */
    move_to_next_frame(1);
    CHECK(s_d3d.frame_index == 1);
    CHECK(q.last_signal == 2);
    CHECK(s_d3d.fence_values[1] == 3);

    /* Non-presenting batch on slot 1: stays on 1. */
    move_to_next_frame(0);
    CHECK(s_d3d.frame_index == 1);
    CHECK(q.last_signal == 3);
    CHECK(s_d3d.fence_values[1] == 4);

    /* Presenting batch on slot 1: wraps to 0. */
    move_to_next_frame(1);
    CHECK(s_d3d.frame_index == 0);
    CHECK(q.last_signal == 4);
    CHECK(s_d3d.fence_values[0] == 5);

    /* Swap-chain mode: delegates to GetCurrentBackBufferIndex. */
    s_d3d.swap_chain = &s;
    s.index = 1;
    move_to_next_frame(0);
    CHECK(s.query_calls == 1);
    CHECK(s_d3d.frame_index == 1);

    CloseHandle(s_d3d.fence_event);
    return 0;
}

static int run_env_mode(const char* mode) {
    int v = -1;
    int rc = rsx_headless_read_once(&v);
    if (strcmp(mode, "env-unset") == 0 || strcmp(mode, "env-empty") == 0 || strcmp(mode, "env-0") == 0) {
        CHECK(rc == 0 && v == 0);
        _putenv_s("RSX_HEADLESS", "1");
        int v2 = -1;
        CHECK(rsx_headless_read_once(&v2) == 0 && v2 == 0);
    } else if (strcmp(mode, "env-1") == 0) {
        CHECK(rc == 0 && v == 1);
        _putenv_s("RSX_HEADLESS", "0");
        int v2 = -1;
        CHECK(rsx_headless_read_once(&v2) == 0 && v2 == 1);
    } else if (strcmp(mode, "env-invalid") == 0) {
        CHECK(rc == -1);
        _putenv_s("RSX_HEADLESS", "0");
        int v2 = 99;
        CHECK(rsx_headless_read_once(&v2) == -1 && v2 == 99);
    } else {
        fprintf(stderr, "unknown mode: %s\n", mode);
        return 2;
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2 || strcmp(argv[1], "unit") == 0) {
        return run_parse_and_move_tests();
    }
    return run_env_mode(argv[1]);
}
"""


SMOKE_HARNESS = r"""
#define COBJMACROS
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include "rsx_d3d12_backend.h"
#include "rsx_commands.h"

/* Runtime stubs for linking libs/video/rsx_d3d12_backend.c standalone. */
uint8_t* vm_base = NULL;
static rsx_backend* g_registered_backend = NULL;

void rsx_set_backend(rsx_backend* backend) { g_registered_backend = backend; }
int cellGcmOffsetIsDisplay(u32 off) { (void)off; return 0; }
u32 cellGcmResolveIO(u32 off) { return off; }
u32 cellGcmResolveLocated(u32 off, u32 loc) { (void)loc; return off; }
u32 cellGcmResolveOffset(u32 off) { return off; }
void* cellGcm_fifo_kick_event(void) { return NULL; }
u64 cellGcm_flip_request_count(void) { return 0; }
int cellGcm_with_fifo_boundary(int (*fn)(void*), void* ctx) { return fn ? fn(ctx) : 0; }

void rsx_fetch_attrib(const void* a, const uint8_t* b, u32 c, float* d) { (void)a; (void)b; (void)c; (void)d; }
const void* rsx_find_vram_upload(u32 a, u32 b) { (void)a; (void)b; return NULL; }
u64 rsx_fp_code_hash(const u32* a, u32 b) { (void)a; (void)b; return 0; }
int rsx_fp_decompile(const u32* a, u32 b, char* c, size_t d, int e) { (void)a; (void)b; (void)c; (void)d; (void)e; return -1; }
int rsx_fp_extract_consts(const u32* a, u32 b, float* c, int d) { (void)a; (void)b; (void)c; (void)d; return 0; }
u32 rsx_fp_program_size(const u32* a, u32 b) { (void)a; (void)b; return 0; }
float rsx_rd_bef(const uint8_t* p) { (void)p; return 0.0f; }
void rsx_reset_upload_claims(void) {}
int rsx_texture_argb_is_rgba(u32 a) { (void)a; return 0; }
void rsx_texture_component_remap(u32 a, uint8_t* b) { (void)a; (void)b; }
int rsx_texture_decode(const void* a, uint8_t* b, u32 c, u32 d, u32 e, u32 f, u32 g, u32 h) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; return 0;
}
int rsx_texture_layout(u32 a, u32 b, u32 c, u32* d, u32* e) { (void)a; (void)b; (void)c; (void)d; (void)e; return 0; }
void rsx_vertex_fetch_prepare(const rsx_state* a, void* b) { (void)a; (void)b; }
int rsx_vp_decompile(const u32* a, u32 b, char* c, size_t d, int* e) { (void)a; (void)b; (void)c; (void)d; (void)e; return -1; }

int vm_clean_since(u32 a, u32 b, u64 c) { (void)a; (void)b; (void)c; return 1; }
void vm_read_snapshot_set_handler(void* a) { (void)a; }
void vm_read_sync_mark_range(u32 a, u32 b) { (void)a; (void)b; }
void vm_read_sync_set_handler(void* a) { (void)a; }
u64 vm_watch(u32 a, u32 b) { (void)a; (void)b; return 0; }
void vm_watch_enable(int a) { (void)a; }

/* Exact prefix of D3D12State in rsx_d3d12_backend.c */
typedef struct {
    HWND hwnd;
    u32  width;
    u32  height;
    int  window_closed;
    int  headless;

    ID3D12Device*              device;
    ID3D12CommandQueue*        cmd_queue;
    IDXGISwapChain3*           swap_chain;
    ID3D12DescriptorHeap*      rtv_heap;
    u32                        rtv_descriptor_size;
    ID3D12Resource*            render_targets[2];
    ID3D12CommandAllocator*    cmd_allocators[2];
    ID3D12GraphicsCommandList* cmd_list;

    ID3D12Fence* fence;
    HANDLE       fence_event;
    u64          fence_values[2];
    u32          frame_index;
} D3D12StatePrefix;

static int g_found_backend_windows = 0;

static BOOL CALLBACK count_backend_windows(HWND hwnd, LPARAM lparam) {
    (void)lparam;
    char cls[128] = {0};
    if (GetClassNameA(hwnd, cls, (int)sizeof(cls)) > 0) {
        if (strcmp(cls, "ps3recomp_d3d12") == 0) {
            g_found_backend_windows++;
        }
    }
    return TRUE;
}

_Static_assert(D3D12_RESOURCE_STATE_PRESENT == 0 && D3D12_RESOURCE_STATE_COMMON == 0,
               "headless offscreen RT initial state relies on PRESENT == COMMON == 0");

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "CHECK failed at line %d: %s\n", __LINE__, #cond); \
        return 1; \
    } \
} while (0)

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "invalid") == 0) {
        int rc = rsx_d3d12_backend_init(160, 90, "ps3recomp-headless-invalid");
        CHECK(rc == -1);
        g_found_backend_windows = 0;
        EnumThreadWindows(GetCurrentThreadId(), count_backend_windows, 0);
        CHECK(g_found_backend_windows == 0);
        return 0;
    }

    int rc = rsx_d3d12_backend_init(160, 90, "ps3recomp-headless-smoke");
    CHECK(rc == 0);
    CHECK(g_registered_backend != NULL);
    CHECK(g_registered_backend->userdata != NULL);

    D3D12StatePrefix* st = (D3D12StatePrefix*)g_registered_backend->userdata;
    CHECK(st->headless == 1);
    CHECK(st->hwnd == NULL);
    CHECK(st->swap_chain == NULL);
    CHECK(st->width == 160);
    CHECK(st->height == 90);
    CHECK(st->device != NULL);
    CHECK(st->cmd_queue != NULL);
    CHECK(st->rtv_heap != NULL);
    CHECK(st->render_targets[0] != NULL);
    CHECK(st->render_targets[1] != NULL);
    CHECK(st->frame_index == 0);

    for (int i = 0; i < 2; i++) {
        D3D12_RESOURCE_DESC desc;
        st->render_targets[i]->lpVtbl->GetDesc(st->render_targets[i], &desc);
        CHECK(desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D);
        CHECK(desc.Width == 160);
        CHECK(desc.Height == 90);
        CHECK(desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
        CHECK((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0);
    }

    g_found_backend_windows = 0;
    EnumThreadWindows(GetCurrentThreadId(), count_backend_windows, 0);
    CHECK(g_found_backend_windows == 0);

    /* Frame 0 warms up; frames 1..3 have distinct clear colors and one minimal draw
     * so RSX_CAP=1:3:1 + RSX_CAP_SCREEN_ONLY=1 captures both ping-pong offscreen RTs. */
    const u32 colors[4] = { 0xFF101010u, 0xFF2060A0u, 0xFFA04020u, 0xFF30B050u };
    const u32 expected_next_fi[4] = { 1u, 0u, 1u, 0u };
    for (int f = 0; f < 4; f++) {
        g_registered_backend->clear(g_registered_backend->userdata, 0xF0, colors[f], 1.0f, 0);
        g_registered_backend->draw_arrays(g_registered_backend->userdata, 5 /* TRIANGLES */, 0, 3);
        rsx_d3d12_backend_present();
        CHECK(st->frame_index == expected_next_fi[f]);
        CHECK(rsx_d3d12_backend_pump_messages() == 0);
    }

    /* Check D3D12 debug layer info queue when enabled on this host. */
    ID3D12InfoQueue* iq = NULL;
    if (SUCCEEDED(st->device->lpVtbl->QueryInterface(
            st->device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
        UINT64 count = iq->lpVtbl->GetNumStoredMessages(iq);
        UINT64 errors = 0;
        for (UINT64 mi = 0; mi < count; mi++) {
            SIZE_T len = 0;
            iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
            D3D12_MESSAGE* msg = (D3D12_MESSAGE*)malloc(len);
            if (msg && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, msg, &len))) {
                if (msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                    fprintf(stderr, "[D3D12-IQ ERROR id=%d] %s\n", (int)msg->ID, msg->pDescription);
                    errors++;
                }
            }
            free(msg);
        }
        iq->lpVtbl->Release(iq);
        CHECK(errors == 0);
    }

    ID3D12Resource* rt0 = st->render_targets[0];
    ID3D12Resource* rt1 = st->render_targets[1];
    rt0->lpVtbl->AddRef(rt0);
    rt1->lpVtbl->AddRef(rt1);

    rsx_d3d12_backend_shutdown();
    CHECK(st->device == NULL);
    CHECK(st->cmd_queue == NULL);
    CHECK(st->rtv_heap == NULL);
    CHECK(st->render_targets[0] == NULL);
    CHECK(st->render_targets[1] == NULL);
    CHECK(st->cmd_allocators[0] == NULL);
    CHECK(st->cmd_allocators[1] == NULL);
    CHECK(st->cmd_list == NULL);
    CHECK(st->fence == NULL);
    CHECK(st->fence_event == NULL);
    CHECK(rt0->lpVtbl->Release(rt0) == 0);
    CHECK(rt1->lpVtbl->Release(rt1) == 0);

    g_found_backend_windows = 0;
    EnumThreadWindows(GetCurrentThreadId(), count_backend_windows, 0);
    CHECK(g_found_backend_windows == 0);

    /* Partial headless init failure (oversized offscreen target > 16384):
     * device, cmd_queue, and rtv_heap succeed, then CreateCommittedResource
     * fails. Unwind must release and clear every created core resource. */
    int fail_rc = rsx_d3d12_backend_init(65536, 65536, "ps3recomp-headless-fail");
    CHECK(fail_rc == -1);
    CHECK(st->device == NULL);
    CHECK(st->cmd_queue == NULL);
    CHECK(st->rtv_heap == NULL);
    CHECK(st->render_targets[0] == NULL);
    CHECK(st->render_targets[1] == NULL);
    CHECK(st->cmd_allocators[0] == NULL);
    CHECK(st->cmd_list == NULL);
    CHECK(st->fence == NULL);
    CHECK(st->fence_event == NULL);
    return 0;
}
"""


def find_compiler() -> str:
    cc = os.environ.get("MV_CLANG") or shutil.which("clang-cl")
    if not cc:
        raise RuntimeError("clang-cl not found; load the Visual Studio LLVM compiler environment")
    return cc


def run_cmd(cmd: list[str], env: dict[str, str] | None = None, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, env=env, cwd=cwd, text=True, capture_output=True)


def verify_bmp_pixel(path: Path, expected_w: int, expected_h: int, expected_rgb: tuple[int, int, int]) -> None:
    if not path.is_file():
        raise AssertionError(f"missing captured BMP: {path}")
    data = path.read_bytes()
    if len(data) < 54 or data[:2] != b"BM":
        raise AssertionError(f"invalid BMP header in {path}")
    pix_off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    if w != expected_w or abs(h) != expected_h or bpp != 24:
        raise AssertionError(f"unexpected BMP format in {path}: {w}x{h} {bpp}bpp")
    stride = (w * 3 + 3) & ~3
    cx, cy = w // 2, abs(h) // 2
    row = (abs(h) - 1 - cy) if h > 0 else cy
    off = pix_off + row * stride + cx * 3
    b, g, r = data[off], data[off + 1], data[off + 2]
    if (r, g, b) != expected_rgb:
        raise AssertionError(
            f"{path}: center pixel RGB={(r, g, b)} != expected {expected_rgb}"
        )


def main() -> int:
    parser = argparse.ArgumentParser(description="Test RSX_HEADLESS=1 D3D12 offscreen backend.")
    parser.add_argument("--warp", action="store_true", help="Use the D3D12 WARP software adapter (default).")
    parser.add_argument("--hardware", action="store_true", help="Use default hardware adapter instead of WARP.")
    args = parser.parse_args()
    use_warp = args.warp or not args.hardware

    if os.name != "nt":
        print("SKIP: RSX D3D12 headless test requires Windows")
        return 0

    text = BACKEND.read_text(encoding="utf-8").replace("\r\n", "\n")
    check_source_contract(text)

    compiler = find_compiler()
    with tempfile.TemporaryDirectory(prefix="rsx-headless-") as tmp:
        tmp_dir = Path(tmp)

        # 1. Parser and move_to_next_frame unit test
        unit_c = tmp_dir / "unit_headless.c"
        unit_exe = tmp_dir / "unit_headless.exe"
        unit_src = (
            UNIT_HARNESS
            .replace("@HEADLESS_HELPERS@", slice_headless_helpers(text))
            .replace("@MOVE_TO_NEXT_FRAME@", slice_move_to_next_frame(text))
        )
        unit_c.write_text(unit_src, encoding="utf-8")
        res = run_cmd([
            compiler, "/nologo", "/TC", "/std:c17", "/O1", "/W3",
            str(unit_c), f"/Fo{tmp_dir}{os.sep}", f"/Fe{unit_exe}",
        ])
        if res.returncode != 0:
            sys.stderr.write(res.stdout + res.stderr)
            raise RuntimeError("unit_headless.c compile failed")

        res = run_cmd([str(unit_exe), "unit"])
        if res.returncode != 0:
            sys.stderr.write(res.stdout + res.stderr)
            raise RuntimeError("unit_headless parse/move_to_next_frame test failed")

        env_cases = [
            ("env-unset", None, None),
            ("env-empty", "", None),
            ("env-0", "0", None),
            ("env-1", "1", None),
            ("env-invalid", "2", "[D3D12] ERROR: invalid RSX_HEADLESS='2' (expected 0 or 1)"),
        ]
        for mode, val, err_expect in env_cases:
            env = os.environ.copy()
            if val is None:
                env.pop("RSX_HEADLESS", None)
            else:
                env["RSX_HEADLESS"] = val
            res = run_cmd([str(unit_exe), mode], env=env)
            if res.returncode != 0:
                sys.stderr.write(res.stdout + res.stderr)
                raise RuntimeError(f"unit_headless {mode} failed")
            if err_expect and err_expect not in res.stderr:
                raise AssertionError(f"{mode}: expected {err_expect!r} in stderr, got {res.stderr!r}")

        # 2. Full backend compile + real D3D12 headless lifecycle smoke test
        backend_obj = tmp_dir / "rsx_d3d12_backend.obj"
        smoke_c = tmp_dir / "smoke_headless.c"
        smoke_exe = tmp_dir / "smoke_headless.exe"
        smoke_c.write_text(SMOKE_HARNESS, encoding="utf-8")

        includes = [ROOT / "include", ROOT / "libs" / "video", ROOT / "runtime"]
        res = run_cmd([
            compiler, "/nologo", "/TC", "/std:c17", "/O1", "/D_CRT_SECURE_NO_WARNINGS",
            *[f"/I{p}" for p in includes],
            "/c", str(BACKEND), f"/Fo{backend_obj}",
        ])
        if res.returncode != 0:
            sys.stderr.write(res.stdout + res.stderr)
            raise RuntimeError("rsx_d3d12_backend.c compile failed")

        res = run_cmd([
            compiler, "/nologo", "/TC", "/std:c17", "/O1", "/D_CRT_SECURE_NO_WARNINGS",
            *[f"/I{p}" for p in includes],
            str(smoke_c), str(backend_obj),
            f"/Fo{tmp_dir}{os.sep}", f"/Fe{smoke_exe}",
            "/link", "d3d12.lib", "dxgi.lib", "dxguid.lib", "d3dcompiler.lib",
            "user32.lib", "gdi32.lib", "bcrypt.lib",
        ])
        if res.returncode != 0:
            sys.stderr.write(res.stdout + res.stderr)
            raise RuntimeError("smoke_headless.exe link failed")

        base_env = os.environ.copy()
        for k in list(base_env):
            if k.startswith(("RSX_", "CELLMARK_", "D3D12_")):
                base_env.pop(k, None)
        if use_warp:
            base_env["RSX_D3D12_WARP"] = "1"

        # Invalid RSX_HEADLESS rejected before window or D3D12 init
        bad_env = dict(base_env)
        bad_env["RSX_HEADLESS"] = "bogus"
        res = run_cmd([str(smoke_exe), "invalid"], env=bad_env)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + res.stderr)
            raise RuntimeError("smoke_headless invalid mode failed")
        if "[D3D12] ERROR: invalid RSX_HEADLESS='bogus' (expected 0 or 1)" not in res.stderr:
            raise AssertionError(f"missing invalid RSX_HEADLESS message in stderr: {res.stderr!r}")

        # Valid RSX_HEADLESS=1 full lifecycle + RSX_CAP_SCREEN_ONLY BMP readback
        cap_dir = tmp_dir / "cap"
        run_env = dict(base_env)
        run_env["RSX_HEADLESS"] = "1"
        run_env["D3D12_DBG"] = "1"
        run_env["RSX_CAP"] = "1:3:1"
        run_env["RSX_CAP_DIR"] = str(cap_dir)
        run_env["RSX_CAP_SCREEN_ONLY"] = "1"
        res = run_cmd([str(smoke_exe)], env=run_env)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + res.stderr)
            raise RuntimeError("smoke_headless headless lifecycle failed")
        if "[D3D12] Headless mode: 160x90 offscreen render targets (2 buffers, no swap chain)" not in res.stdout:
            raise AssertionError(f"missing headless init banner in stdout: {res.stdout!r}")

        expected_rgb = [
            (0x20, 0x60, 0xA0),
            (0xA0, 0x40, 0x20),
            (0x30, 0xB0, 0x50),
        ]
        for idx, rgb in enumerate(expected_rgb):
            verify_bmp_pixel(cap_dir / f"frame_{idx:02d}" / "backbuffer.bmp", 160, 90, rgb)

    adapter_label = "WARP" if use_warp else "hardware"
    print(f"PASS: RSX_HEADLESS parser, move_to_next_frame, source contract, and {adapter_label} D3D12 headless lifecycle (3 captured BMPs verified)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
