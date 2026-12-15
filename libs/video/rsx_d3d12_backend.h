/*
 * ps3recomp - D3D12 RSX Backend
 *
 * Translates RSX GPU commands to Direct3D 12 rendering.
 * Implements the rsx_backend callback interface.
 *
 * Architecture:
 *   rsx_commands.c (state tracking) → rsx_backend callbacks → this file
 *                                                               ↓
 *                                                         D3D12 device
 *                                                         swap chain
 *                                                         command lists
 *                                                         pipeline states
 *
 * Current scope (Phase 1):
 *   - Device/swap chain creation
 *   - Clear to RSX clear color
 *   - Present with vsync
 *   - Basic triangle rendering (vertex position + color)
 *
 * Future phases:
 *   - Texture upload and sampling
 *   - RSX vertex/fragment program → HLSL translation
 *   - Framebuffer resolve and display buffer management
 *   - Depth/stencil buffer creation
 */

#ifndef PS3RECOMP_RSX_D3D12_BACKEND_H
#define PS3RECOMP_RSX_D3D12_BACKEND_H

#include "rsx_commands.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize the D3D12 backend.
 * Creates a Win32 window, D3D12 device, swap chain, and registers
 * as the active rsx_backend.
 * Returns 0 on success, -1 on failure. */
int rsx_d3d12_backend_init(u32 width, u32 height, const char* title);

/* Shut down the D3D12 backend and release all resources. */
void rsx_d3d12_backend_shutdown(void);

/* Process Win32 messages. Returns 0 normally, -1 if window closed. */
int rsx_d3d12_backend_pump_messages(void);

/* Force a present (useful for debugging). */
void rsx_d3d12_backend_present(void);

#ifdef MOTORSTORM_NATIVE_SHADOW_PASS
/* Issue #333: consumer of the native shadow pass. The producer is
 * src/motorstorm/shadow_pass.cpp; the pass is MsNativeDrawPass of
 * motorstorm/native_draw_list.h. Only cellGcmSys.c and the backend compile
 * with this macro. */
#include "motorstorm/native_draw_list.h"
/* Native mode. Replays one compiled pass onto st and gives each draw to the
 * draw callback of the backend. The decoder state after the call is the
 * state after the guest words. Returns 1 when the pass ran. */
int rsx_d3d12_submit_native_pass(rsx_state* st, const MsNativeDrawPass* pass);
/* Compare mode. begin at the first word of the span: the guest words run
 * and compare_guest_draw holds one row per guest draw. end at the first word
 * after the span: the pass is walked on a copy of the state, then the rows
 * and the state after the span are compared. */
void rsx_d3d12_compare_native_pass_begin(rsx_state* st, const MsNativeDrawPass* pass);
void rsx_d3d12_compare_guest_draw(rsx_state* st, int indexed, u32 primitive, u32 first, u32 count);
void rsx_d3d12_compare_native_pass_end(rsx_state* st);

/* Group fast path of the native pass (issue 333): the record side. The
 * consumer calls them for the draws after the first of a group. Each
 * returns 0 when the draw cannot join. */
u32 np_join_upload(const rsx_state* st, u32 first, u32 count, u32* rec, u32* buf);
int np_join_draw(const rsx_state* st, u32 host_epoch, u32 rec, u32 buf, u32 verts);
#endif

#ifdef __cplusplus
}
#endif
#endif
