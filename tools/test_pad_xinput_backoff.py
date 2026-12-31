#!/usr/bin/env python3
"""Unit test for XInput disconnected-port rescan backoff in libs/input/cellPad.c.

Compiles the real cellPad.c XInput path against a fake clock and fake
XInputGetState so it runs identically on Windows and Linux without hardware.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Fake Win32/XInput layer before including cellPad.c. */
#ifndef _WIN32
#define _WIN32 1
#endif
#undef PS3RECOMP_PAD_USE_SDL2

typedef uint32_t DWORD;
typedef uint16_t WORD;
typedef uint8_t BYTE;
typedef int16_t SHORT;
typedef int BOOL;
typedef void* HWND;

#define ERROR_SUCCESS 0u
#define ERROR_DEVICE_NOT_CONNECTED 1167u

#define XINPUT_GAMEPAD_DPAD_UP        0x0001
#define XINPUT_GAMEPAD_DPAD_DOWN      0x0002
#define XINPUT_GAMEPAD_DPAD_LEFT      0x0004
#define XINPUT_GAMEPAD_DPAD_RIGHT     0x0008
#define XINPUT_GAMEPAD_START          0x0010
#define XINPUT_GAMEPAD_BACK           0x0020
#define XINPUT_GAMEPAD_LEFT_THUMB     0x0040
#define XINPUT_GAMEPAD_RIGHT_THUMB    0x0080
#define XINPUT_GAMEPAD_LEFT_SHOULDER  0x0100
#define XINPUT_GAMEPAD_RIGHT_SHOULDER 0x0200
#define XINPUT_GAMEPAD_A              0x1000
#define XINPUT_GAMEPAD_B              0x2000
#define XINPUT_GAMEPAD_X              0x4000
#define XINPUT_GAMEPAD_Y              0x8000

typedef struct {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
} XINPUT_GAMEPAD;

typedef struct {
    DWORD dwPacketNumber;
    XINPUT_GAMEPAD Gamepad;
} XINPUT_STATE;

typedef struct {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
} XINPUT_VIBRATION;

static DWORD fake_XInputSetState(DWORD idx, XINPUT_VIBRATION* v) {
    (void)idx; (void)v; return ERROR_SUCCESS;
}

static uint64_t g_now_ms = 1000;
static int g_connected[8];
static WORD g_buttons[8];
static int g_probe_calls[8];
static int g_bad_port_calls = 0;

static uint64_t fake_GetTickCount64(void) { return g_now_ms; }
static DWORD fake_XInputGetState(DWORD idx, XINPUT_STATE* st) {
    if (idx >= 8) { g_bad_port_calls++; return ERROR_DEVICE_NOT_CONNECTED; }
    g_probe_calls[idx]++;
    if (idx >= 4) { g_bad_port_calls++; return ERROR_DEVICE_NOT_CONNECTED; }
    if (!g_connected[idx]) return ERROR_DEVICE_NOT_CONNECTED;
    memset(st, 0, sizeof(*st));
    st->Gamepad.wButtons = g_buttons[idx];
    return ERROR_SUCCESS;
}
static SHORT fake_GetAsyncKeyState(int vkey) { (void)vkey; return 0; }
static HWND fake_GetForegroundWindow(void) { return NULL; }
static DWORD fake_GetWindowThreadProcessId(HWND w, DWORD* pid) {
    (void)w; if (pid) *pid = 1; return 1;
}
static DWORD fake_GetCurrentProcessId(void) { return 1; }

/* Stub win32_compat.h / windows.h / xinput.h inclusion inside cellPad.c via macros. */
#define GetTickCount64 fake_GetTickCount64
#define XInputGetState fake_XInputGetState
#define XInputSetState fake_XInputSetState
#define GUEST_PTR(p, T) ((T)(p))
#define GetAsyncKeyState fake_GetAsyncKeyState
#define GetForegroundWindow fake_GetForegroundWindow
#define GetWindowThreadProcessId fake_GetWindowThreadProcessId
#define GetCurrentProcessId fake_GetCurrentProcessId
#define VK_UP 0x26
#define VK_DOWN 0x28
#define VK_LEFT 0x25
#define VK_RIGHT 0x27
#define VK_RETURN 0x0D
#define VK_SPACE 0x20
#define VK_TAB 0x09
#define VK_ESCAPE 0x1B

/* Minimal guest memory stub required by cellPad.c. */
uint8_t* vm_base = NULL;
#define vm_write8(ea, v) ((void)(ea), (void)(v))
#define vm_write16(ea, v) ((void)(ea), (void)(v))
#define vm_write32(ea, v) ((void)(ea), (void)(v))
#define vm_read32(ea) ((void)(ea), 0u)

#include "cellPad_under_test.c"

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); return 1; } \
} while (0)

int main(void) {
    /* 1. Initial probe: ports 0..3 probed once each, ports 4..6 never probed. */
    g_connected[0] = 1;
    g_buttons[0] = XINPUT_GAMEPAD_A;
    CHECK(cellPadInit(7) == CELL_OK);
    CHECK(g_bad_port_calls == 0);
    for (int i = 0; i < 4; i++) CHECK(g_probe_calls[i] == 1);
    for (int i = 4; i < 8; i++) CHECK(g_probe_calls[i] == 0);
    CHECK(s_host_state[0].connected == 1);
    CHECK(s_host_state[1].connected == 0);

    /* 2. Polling every 4 ms for 996 ms polls connected port 0 every tick,
     *    never re-probes disconnected ports 1..3. */
    for (int step = 1; step <= 249; step++) {
        g_now_ms += 4;
        pad_poll_backend();
    }
    CHECK(g_probe_calls[0] == 250);
    CHECK(g_probe_calls[1] == 1);
    CHECK(g_probe_calls[2] == 1);
    CHECK(g_probe_calls[3] == 1);
    CHECK(g_bad_port_calls == 0);

    /* 3. At +1000 ms, disconnected ports 1..3 are re-probed once; hot-plugged
     *    port 1 is discovered and then polled at full 4 ms cadence. */
    g_connected[1] = 1;
    g_buttons[1] = XINPUT_GAMEPAD_B;
    g_now_ms += 4; /* now = 2000 */
    pad_poll_backend();
    CHECK(g_probe_calls[1] == 2);
    CHECK(g_probe_calls[2] == 2);
    CHECK(g_probe_calls[3] == 2);
    CHECK(s_host_state[1].connected == 1);

    g_now_ms += 4; /* now = 2004 */
    pad_poll_backend();
    CHECK(g_probe_calls[1] == 3);
    CHECK(g_probe_calls[2] == 2); /* still backed off until 3000 */

    /* 4. Unplugging port 0 backs off XInput for 1000 ms even though keyboard
     *    fallback keeps s_host_state[0].connected == 1. */
    g_connected[0] = 0;
    g_now_ms += 4; /* now = 2008 */
    pad_poll_backend();
    int p0_at_unplug = g_probe_calls[0];
    CHECK(s_xinput_connected[0] == 0);
    CHECK(s_host_state[0].connected == 1); /* keyboard fallback active */
    for (int step = 1; step <= 249; step++) {
        g_now_ms += 4; /* now = 2012..3004 */
        pad_poll_backend();
    }
    CHECK(g_probe_calls[0] == p0_at_unplug);
    CHECK(s_host_state[0].connected == 1);
    g_now_ms += 4; /* now = 3008 */
    pad_poll_backend();
    CHECK(g_probe_calls[0] == p0_at_unplug + 1);

    /* 5. Re-init resets backoff and probes immediately. */
    CHECK(cellPadEnd() == CELL_OK);
    int p2_before = g_probe_calls[2];
    g_now_ms += 4;
    CHECK(cellPadInit(7) == CELL_OK);
    CHECK(g_probe_calls[2] == p2_before + 1);
    CHECK(g_bad_port_calls == 0);

    printf("PASS pad XInput disconnect backoff\n");
    return 0;
}
'''


def find_compiler():
    for name in ("clang", "gcc", "cc", "clang-cl"):
        path = shutil.which(name)
        if path:
            return path
    return None


def main():
    compiler = find_compiler()
    if not compiler:
        print("SKIP: no C compiler found", file=sys.stderr)
        return 0
    src = (ROOT / "libs/input/cellPad.c").read_text(encoding="utf-8")
    # Strip direct platform headers since harness provides the fake Win32/XInput API.
    lines = []
    for line in src.splitlines():
        if any(tok in line for tok in ("<windows.h>", "<xinput.h>", "win32_compat.h", "ppu_memory.h", "rsx_capture_event.h", "loadtime_trace.h")):
            continue
        if "#pragma comment(lib" in line:
            continue
        lines.append(line)
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        (td / "cellPad_under_test.c").write_text("\n".join(lines) + "\n", encoding="utf-8")
        (td / "harness.c").write_text(HARNESS, encoding="utf-8")
        exe = td / ("test_pad_backoff.exe" if os.name == "nt" else "test_pad_backoff")
        includes = [str(ROOT / "libs/input"), str(ROOT / "include"), str(td)]
        if Path(compiler).name.lower().startswith("clang-cl"):
            cmd = [compiler, "/nologo", "/O2", "/W3", *["/I" + p for p in includes],
                   str(td / "harness.c"), "/Fe" + str(exe)]
        else:
            cmd = [compiler, "-O2", "-Wall", "-Wextra", *["-I" + p for p in includes],
                   str(td / "harness.c"), "-o", str(exe)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            print(res.stdout + res.stderr, file=sys.stderr)
            return res.returncode
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        print(run.stdout, end="")
        if run.returncode != 0:
            print(run.stderr, file=sys.stderr)
            return run.returncode
    return 0


if __name__ == "__main__":
    sys.exit(main())
