// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0
//
// Custom Unity IUnityXRDisplay Display Provider (epic #166, M1 — GO/NO-GO spike).
//
// This is the Unity-facing half: it registers a display subsystem lifecycle
// provider (matching Runtime/UnitySubsystemsManifest.json), wires the main-thread
// + graphics-thread provider callbacks, surfaces the DisplayXR runtime's SPI
// swapchain images to Unity via CreateTexture (zero-copy on Unity's D3D12
// device), and per-frame drives the runtime session through
// displayxr_provider_session.{h,cpp}.
//
// Lifecycle (main thread):  Initialize -> Start -> Stop -> Shutdown
// Graphics thread:          Start -> PopulateNextFrameDesc / SubmitCurrentFrame -> Stop
//
// Registered from displayxr_unity_plugin.cpp's UnityPluginLoad. Windows / D3D12,
// M1 only. Does NOT touch the OpenXR hook path or the editor standalone path.

#include <atomic>  // (#459) calibration-marker state, main thread -> graphics thread
#include <chrono>  // steady_clock (non-Windows monotonic clock)
#include <mutex>   // (#507 prewarm) mirror target cache: render thread vs the blit's thread
#include <stdlib.h> // getenv — Windows gets it via windows.h, Linux does not

#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <d3d11.h> // D3D11 zero-copy backend (#195)
#include <dxgi1_4.h>
#include <d3dcompiler.h> // native mirror shader blit (urp-editor GameView, BGRA->RGBA)
#endif

#include "displayxr_mirror_colour.h" // editor Game-view mirror colour policy (unit-tested, #480)
#include "../unity_pluginapi/IUnityInterface.h"
#include "../unity_pluginapi/IUnityGraphics.h"
#ifdef _WIN32
#include "../unity_pluginapi/IUnityGraphicsD3D12.h"
#include "../unity_pluginapi/IUnityGraphicsD3D11.h" // #195
#include "../displayxr_win32.h"           // startup curtain (overlay cloaked until steady)
#endif
#ifdef __APPLE__
#include "displayxr_provider_gfx_metal.h" // Metal device/queue glue (#204)
#include "../displayxr_metal.h"           // provider weave window (SA-era preview window)
// Zero-copy per-image per-eye slice view (defined in the session TU, #204).
extern "C" void *dxr_prov_get_metal_eye_view(uint32_t image, uint32_t eye);
// Extra 3D zones (#206): per-zone zero-copy slice views + acquired-image rotation.
extern "C" void *dxr_prov_get_extra_zone_metal_eye_view(uint32_t ei, uint32_t img, uint32_t eye);
extern "C" void *dxr_prov_get_extra_zone_metal_image(uint32_t ei, uint32_t img);
extern "C" uint32_t dxr_prov_get_extra_zone_image_count(uint32_t ei);
extern "C" uint32_t dxr_prov_get_extra_zone_acquired_index(uint32_t ei);
#endif
#include "../unity_pluginapi/IUnityXRDisplay.h"

#include "displayxr_provider_session.h"
#if defined(__ANDROID__)
#include "../displayxr_android.h" // session-thread ALooper pump (#418 D4)
#endif

// Renderer id (IUnityGraphics::GetRenderer()) — defined in displayxr_unity_plugin.cpp.
// -1 if IUnityGraphics isn't available. Used to select the graphics backend (#195).
extern "C" int displayxr_unity_get_renderer(void);

#if defined(ENABLE_VULKAN)
// Unity's Vulkan objects (displayxr_unity_plugin.cpp, via IUnityGraphicsVulkan) and the
// VK glue's entry points (displayxr_provider_gfx_vulkan.cpp). Forward-declared rather
// than #included so vulkan.h never reaches this TU.
extern "C" bool displayxr_unity_get_vulkan(void **out_instance, void **out_physical_device,
                                           void **out_device, void **out_graphics_queue,
                                           uint32_t *out_queue_family_index);
extern "C" void  dxr_pvk_set_unity_objects(void *, void *, void *, uint32_t, void *);
extern "C" void *dxr_pvk_unity_image_ptr(int eye);
extern "C" int   dxr_pvk_device_ready(void);
extern "C" uint32_t dxr_pvk_bridge_ring(void);
extern "C" void *dxr_pvk_unity_image_ptr_at(int eye, uint32_t slot);
extern "C" uint32_t dxr_pvk_frame_begin(void);
#endif

// #247 crash bisect — see the call site in create_textures(). Latched so the env var
// is read once rather than per texture creation.
static bool prov_vk_unity_alloc_probe(void)
{
#if defined(ENABLE_VULKAN)
	static int cached = -1;
	if (cached < 0) cached = (getenv("DISPLAYXR_VK_UNITY_ALLOC") != nullptr) ? 1 : 0;
	return cached == 1 && dxr_prov_get_graphics_api() == DXR_GFX_VULKAN;
#else
	return false;
#endif
}

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Cross-platform weave-target helper: on Windows (displayxr_win32.c) it creates
// the top-level overlay HWND tracking Unity's window; on macOS (displayxr_metal.m)
// it returns a passthrough CAMetalLayer NSView added to Unity's window. In provider
// mode the OpenXR hook is NOT installed, so the provider is the sole caller — the
// runtime weaves into this surface (in-app weave).
extern "C" void *displayxr_get_app_main_view(void);
// (workspace-ipc) True when the Shell launched us as a workspace tile — it sets
// DISPLAYXR_WORKSPACE_SESSION=1, which the runtime also reads to force IPC/service
// mode (in-process compositor disabled → client submits frames to comp_d3d11_service).
// In that mode the provider is a plain OpenXR client: no overlay, no foreground grab,
// windowHandle=NULL. Defined in displayxr_win32.c / displayxr_macos.mm.
extern "C" int displayxr_is_shell_mode(void);
#if defined(__linux__) && !defined(__ANDROID__)
// Linux handle-app glue (#249), defined in displayxr_linux.c.
extern "C" int displayxr_linux_get_weave_window(void **out_display, unsigned long *out_window);
extern "C" void displayxr_linux_destroy_weave_window(void);
extern "C" void displayxr_linux_track_window(void);
#endif
#ifdef _WIN32
// (#166) Make the overlay a top-level WS_POPUP+NOREDIRECTIONBITMAP (composites the
// runtime DComp weave) instead of a WS_CHILD. Call before displayxr_get_app_main_view().
extern "C" void displayxr_set_provider_opaque_overlay(int enabled);
// (#166) Keyboard input: the focus / raw-input hooks the transparent & shell paths
// use so Unity receives input while not the OS-foreground window — IAT-hooks
// GetForegroundWindow/GetFocus → Unity's HWND (Application.isFocused stays true),
// adds RIDEV_INPUTSINK so raw input (WM_INPUT, the Input System's keyboard/mouse
// source) flows to Unity in the background, and subclasses Unity's wndproc to
// suppress deactivation. Idempotent.
extern "C" int   displayxr_install_focus_hook(void *unity_hwnd);
extern "C" void *displayxr_get_unity_main_hwnd(void);
// (#173) Create a DEDICATED standalone weave window (editor Play Mode) — a movable
// top-level window that does NOT track Unity's (whole-editor) window, bound as the
// runtime's weave target. See displayxr_win32.c.
extern "C" void *displayxr_create_provider_dedicated_window(void);
// (#173) Destroy that window on teardown so it doesn't linger frozen after Play stop.
extern "C" void  displayxr_destroy_provider_dedicated_window(void);
// (#256) Destroy the app-owned overlay + undo the Unity-window subclass / focus hook
// it installed. The overlay is created in LifecycleStart, BEFORE the session is
// attempted, so without this a session refusal leaves a TOPMOST, click-eating orphan
// for the process lifetime. Safe from any thread; see displayxr_win32.h.
extern "C" void  displayxr_destroy_app_overlay(void);
#endif

// Must match Runtime/UnitySubsystemsManifest.json ("name" + display "id").
static const char *k_plugin_name = "DisplayXR";
static const char *k_display_id  = "DisplayXR Display";

// ============================================================================
// Provider state
// ============================================================================

namespace {

IUnityInterfaces       *s_ifaces = nullptr;
IUnityXRDisplayInterface *s_display = nullptr;

UnitySubsystemHandle    s_handle = nullptr;   // from lifecycle callbacks
bool                    s_session_active = false;

// WS_CHILD overlay HWND over Unity's window, created on the MAIN thread in
// LifecycleStart (NOT in GfxStart). Creating a WS_CHILD of Unity's main-thread
// window from the render thread attaches the two threads' input queues and
// deadlocks (Unity's main thread is blocked waiting for GfxStart to return).
// The hook path avoids this because it creates the overlay during xrCreateSession
// on the main thread. NULL → runtime self-hosts a window (fallback).
void                   *s_overlay_hwnd = nullptr;

// Unity textures wrapping each runtime swapchain image (zero-copy). Indexed by
// swapchain image index; PopulateNextFrameDesc rotates to the acquired index.
UnityXRRenderTextureId  s_tex_ids[8] = {0};
uint32_t                s_tex_count = 0;
bool                    s_textures_created = false;
// GameView weave-to-texture mirror (Task (a)): the runtime-woven shared texture wrapped
// as a Unity texture, mirror-blitted into the editor Game window. Inert unless texture
// mode is active (dxr_prov_get_woven_unity_texture returns NULL otherwise).
static UnityXRRenderTextureId s_woven_tex_id = 0;
static bool                   s_woven_tex_created = false;
// Native mirror blit command objects (Unity device) — reused; released in GfxStop.
// (macOS: the native mirror blit is D3D12-only; MainBlitToMirrorViewRenderTarget is stubbed.)
#ifdef _WIN32
static ID3D12CommandAllocator   *s_mblit_alloc = nullptr;
static ID3D12GraphicsCommandList *s_mblit_list = nullptr;
// (#507) The mirror target's D3D12 resource, resolved once and reused. In the editor Unity calls
// BlitToMirrorViewRenderTarget on a thread that is neither the main nor the render thread, and
// TextureFromRenderBuffer on the Game view's target from there logs "Back buffer can only be
// retrieved on the gfx worker thread!" on every call (100+ a second), although it returns the
// right resource. The render buffer pointer stays the same while the Game view keeps its size; a
// resize keeps the pointer but swaps the resource, so the key is the pointer AND the size. The
// cache holds its own reference, so a resource Unity drops is never used after it is freed, and
// one Unity no longer holds (only our reference left) is resolved again. One log line per resize
// is left. DISPLAYXR_PROV_MIRROR_RT_CACHE=0 resolves it on every call, as before.
static void           *s_mrt_rb  = nullptr;
static uint16_t        s_mrt_w   = 0, s_mrt_h = 0;
static ID3D12Resource *s_mrt_res = nullptr; // AddRef'd by us
static void mirror_rt_cache_drop()
{
	if (s_mrt_res) { s_mrt_res->Release(); s_mrt_res = nullptr; }
	s_mrt_rb = nullptr;
	s_mrt_w = s_mrt_h = 0;
}
// (#507 prewarm) The one lookup the cache leaves (Play start, each Game view resize, each
// provider restart) still ran on the blit's thread and logged the error once. In the editor on
// D3D12, C# (DisplayXRMirrorPrewarm) issues DXR_EVENT_MIRROR_PREWARM with the Game view's render
// buffer (Display.main.colorBuffer, read on the main thread that frame) when it may have changed,
// so the lookup runs on Unity's render thread, where it logs nothing, before the frame's blit.
// The event is queued in order with Unity's own render commands, so a render buffer the main
// thread releases later in the frame is still valid when it runs. mirror_rt_resource adopts that
// resource only when its render buffer AND its size match the blit's own and Unity still holds
// it; otherwise it looks the target up as before, so the worst case is the behaviour without
// this. The slot never holds the resource the cache holds: the cache's "Unity let go" probe
// counts on being the only extra reference. Events are taken only from GfxStart to GfxStop, so
// nothing is held while the provider is stopped.
// DISPLAYXR_PROV_MIRROR_PREWARM=0 turns it off (C# then issues nothing either).
#define DXR_EVENT_MIRROR_PREWARM      0x44585230 // keep in sync with DisplayXRMirrorPrewarm.cs
#define DXR_EVENT_MIRROR_PREWARM_DROP 0x44585231
static std::mutex      s_mrt_mu;           // guards s_mrt_*, s_pw_res/rb/w/h and s_pw_live
static void           *s_pw_rb  = nullptr;
static uint64_t        s_pw_w   = 0;
static uint32_t        s_pw_h   = 0;
static ID3D12Resource *s_pw_res = nullptr; // AddRef'd by us
static bool            s_pw_live = false;  // GfxStart .. GfxStop
// C# asked for the event callback (editor, D3D12): only then does a lookup log why the slot did
// not serve it. Players never ask, and keep #515's log lines only.
static std::atomic<bool> s_pw_requested{false};
static void mirror_prewarm_drop_locked()
{
	if (s_pw_res) { s_pw_res->Release(); s_pw_res = nullptr; }
	s_pw_rb = nullptr;
	s_pw_w = 0; s_pw_h = 0;
}
static bool mirror_rt_cache_enabled()
{
	static int s_cache_env = -1;
	if (s_cache_env < 0) {
		const char *e = getenv("DISPLAYXR_PROV_MIRROR_RT_CACHE");
		s_cache_env = (e && e[0] == '0') ? 0 : 1; // default ON
	}
	return s_cache_env == 1;
}
static bool mirror_prewarm_enabled()
{
	static int s_pw_env = -1;
	if (s_pw_env < 0) {
		const char *e = getenv("DISPLAYXR_PROV_MIRROR_PREWARM");
		s_pw_env = (e && e[0] == '0') ? 0 : 1; // default ON
	}
	return s_pw_env == 1 && mirror_rt_cache_enabled();
}
// (#480) D3D12 mirror copy (woven -> TYPELESS sRGB-viewable copy for Unity's own blit). A
// small ring of allocators, each reused only once the frame that used it has completed.
#define PROV_MCOPY_RING 4
static ID3D12CommandAllocator   *s_mcopy_alloc[PROV_MCOPY_RING] = {};
static UINT64                    s_mcopy_fence[PROV_MCOPY_RING] = {};
static ID3D12GraphicsCommandList *s_mcopy_list = nullptr;
// D3D11 native mirror blit (#483): pipeline objects on Unity's ID3D11Device. Built on the
// first blit, released in GfxStop. s_blit11_dev is an identity only (no reference held).
static ID3D11Device       *s_blit11_dev = nullptr;
static ID3D11VertexShader *s_blit11_vs  = nullptr;
static ID3D11PixelShader  *s_blit11_ps  = nullptr;
static ID3D11SamplerState *s_blit11_smp = nullptr;
static ID3D11Buffer       *s_blit11_cb  = nullptr;
static ID3D11RasterizerState *s_blit11_rs = nullptr;
static void prov11_release_blit_pipeline()
{
	if (s_blit11_vs)  { s_blit11_vs->Release();  s_blit11_vs  = nullptr; }
	if (s_blit11_ps)  { s_blit11_ps->Release();  s_blit11_ps  = nullptr; }
	if (s_blit11_smp) { s_blit11_smp->Release(); s_blit11_smp = nullptr; }
	if (s_blit11_cb)  { s_blit11_cb->Release();  s_blit11_cb  = nullptr; }
	if (s_blit11_rs)  { s_blit11_rs->Release();  s_blit11_rs  = nullptr; }
	s_blit11_dev = nullptr;
}
// (#485) Calibration marker for Unity's OWN mirror blit (displayxr_gvcal_stamp.h): defined
// with the mirror blit code below, called from the texture / submit / stop paths above it.
static void gvstamp_ensure_texture(void);   // graphics thread, with create_textures_if_ready
static void gvstamp_after_submit(void);     // graphics thread, after xrEndFrame
static void gvstamp_release(void);          // GfxStop
static void gvstamp_drop_texture(void);     // destroy_textures: the Unity wrapper and the texture
// The marker texture as Unity knows it (0 = none). Written on the graphics thread, read by
// the mirror query on the main thread.
static std::atomic<uint32_t> s_gvstamp_tex_id{0};
#endif
// (#485) What Unity was told the mirror source is when it was wrapped: declared sRGB (#480: then
// the wrapped texture is the TYPELESS copy, not the woven texture itself).
static bool s_woven_tex_srgb = false;
// (#480) Per-session one-shot mirror colour diagnostics; reset in GfxStop.
static bool     s_mirror_colour_logged = false;  // the "mirror colour:" line at wrap time
static bool     s_mirror_native_logged = false;  // the native blit's own line
static bool     s_mirror_path_logged = false;    // which blit path is live, after a settle
static unsigned s_mirror_submit_n = 0;           // submits with a mirror texture wrapped
static unsigned s_mirror_native_last = 0;        // s_mirror_submit_n at the last native blit
static bool     s_mirror_native_seen = false;

// Extra 3D zones (#166 Phase B2): each extra zone gets its own Unity texture(s)
// (SPI: [i][0] = 2-slice array; MultiPass: [i][0/1] = per-eye) + render pass.
#define PROV_MAX_EXTRA_ZONES 3   // PS_MAX_ZONES - 1
UnityXRRenderTextureId  s_extra_tex_ids[PROV_MAX_EXTRA_ZONES][2] = {};
bool                    s_extra_tex_created[PROV_MAX_EXTRA_ZONES] = {};
#ifdef __APPLE__
// Metal zero-copy extra zones (#206): unlike D3D's single fixed bridge, the runtime
// rotates zone images each frame, so we wrap ALL image slice views up front (SPI: one
// 2-slice texture per image; MultiPass: image×eye) and rotate in PopulateNextFrameDesc.
// [i][img*2+eye] for MultiPass, [i][img] for SPI (4 images × 2 eyes).
UnityXRRenderTextureId  s_extra_tex_ids_metal[PROV_MAX_EXTRA_ZONES][8] = {};
uint32_t                s_extra_tex_count_metal[PROV_MAX_EXTRA_ZONES] = {};
#endif

uint32_t                s_current_image_index = 0;  // acquired this frame
bool                    s_frame_in_flight = false;

extern "C" void dxr_prov_file_log(const char *s); // defined in the session TU

#ifndef _WIN32
// macOS: MainQueryMirrorViewBlitDesc stays cross-platform (registered unconditionally) but its
// woven-mirror diagnostics use the Windows-only _snprintf_s. That body is dead on macOS (no
// woven texture is ever published there — dxr_prov_get_woven_unity_texture returns NULL), yet it
// must still COMPILE. Map _snprintf_s(buf, size, _TRUNCATE, ...) to the standard bounded snprintf;
// the count argument is consumed and dropped by the macro (snprintf truncates safely on its own).
#define _TRUNCATE ((size_t)-1)
#define _snprintf_s(buf, size, count, ...) snprintf((buf), (size), __VA_ARGS__)
#endif

void prov_log(const char *msg)
{
#if !defined(__ANDROID__) // Android: stderr goes nowhere; dxr_prov_file_log -> logcat
	fprintf(stderr, "%s", msg);
#endif
#ifdef _WIN32
	OutputDebugStringA(msg);
#endif
	dxr_prov_file_log(msg);
}

// Armed once the session has actually rendered for a while, so the
// DXR_AVATAR_PRESENT_HZ cap can never interfere with the SYNCHRONIZED -> VISIBLE
// climb (which needs continuous frame submission — see GfxPopulateNextFrameDesc).
// Both reset in GfxStop, so every session start re-earns the arm (#451).
static bool s_cap_armed = false;
static unsigned s_renderable_ticks = 0;

// Monotonic nanoseconds for the present cap's pacing gate. QPC on Windows for the
// same reason the twin uses steady_clock: the gate opens a few ms before a vblank
// and a coarse clock would smear that phase.
static uint64_t prov_monotonic_ns(void)
{
#ifdef _WIN32
	static LARGE_INTEGER freq = { };
	if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
	LARGE_INTEGER c;
	QueryPerformanceCounter(&c);
	return (uint64_t)((double)c.QuadPart * 1e9 / (double)freq.QuadPart);
#else
	// std::chrono rather than clock_gettime: this branch had never been compiled
	// (CI's Linux/macOS jobs caught it on the first build) because <time.h> was not
	// included, so CLOCK_MONOTONIC and clock_gettime were undeclared. steady_clock
	// needs no feature-test macros, is monotonic by definition, and is what the
	// comment above already refers to -- so it removes the portability question
	// instead of adding an include and hoping. Windows keeps QPC deliberately, for
	// the phase precision the gate depends on.
	return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

// OpenXR (right-handed, -Z forward) -> Unity (left-handed, +Z forward).
// Standard conversion: negate Z on position; flip X/Y on the quaternion.
// (Validation point at Editor bring-up — flagged in the design doc.)
inline UnityXRVector3 oxr_to_unity_pos(const float p[3])
{
	return UnityXRVector3{ p[0], p[1], -p[2] };
}
inline UnityXRVector4 oxr_to_unity_quat(const float q[4])
{
	// q = (x,y,z,w) in OpenXR; mirror about the XY plane -> (-x,-y,z,w).
	return UnityXRVector4{ -q[0], -q[1], q[2], q[3] };
}

// Fill deviceAnchorToEyePose (Unity frame) with the located view expressed RELATIVE
// to the sent rig pose: rigPose^-1 * eyePose, computed in the OpenXR frame, then
// converted. The located views already bake the rig pose in (the runtime owns the
// Kooima math and we chain rig_pose onto xrLocateViews), and Unity re-composes the
// SAME rig pose via the camera transform (deviceAnchor == cam.transform == the pose
// we sent). Without subtracting it here the rig origin is applied TWICE — the render
// eye drifts by the rig displacement, and the URP foreground-clip plane (built from
// the single-application cam.transform) no longer matches, so the clip stops tracking
// the moving display plane (#166). If no rig pose is set, pass the view through.
inline void set_eye_pose_rig_relative(
	UnityXRNextFrameDesc::UnityXRRenderPass::UnityXRRenderParams &rp, const DxrProvView &v)
{
	float rp_pos[3], rp_quat[4];
	if (!dxr_prov_get_display_pose_oxr(rp_pos, rp_quat)) {
		rp.deviceAnchorToEyePose.position = oxr_to_unity_pos(v.position);
		rp.deviceAnchorToEyePose.rotation = oxr_to_unity_quat(v.orientation);
		return;
	}
	// invRot = conjugate(rigRot)
	const float qx = -rp_quat[0], qy = -rp_quat[1], qz = -rp_quat[2], qw = rp_quat[3];
	// d = eyePos - rigPos
	const float dx = v.position[0] - rp_pos[0];
	const float dy = v.position[1] - rp_pos[1];
	const float dz = v.position[2] - rp_pos[2];
	// relPos = invRot * d  (rotate vector d by quaternion (qx,qy,qz,qw))
	const float tx = 2.0f * (qy * dz - qz * dy);
	const float ty = 2.0f * (qz * dx - qx * dz);
	const float tz = 2.0f * (qx * dy - qy * dx);
	float rel_pos[3] = {
		dx + qw * tx + (qy * tz - qz * ty),
		dy + qw * ty + (qz * tx - qx * tz),
		dz + qw * tz + (qx * ty - qy * tx),
	};
	// relRot = invRot * eyeRot  (quaternion product)
	const float ex = v.orientation[0], ey = v.orientation[1], ez = v.orientation[2], ew = v.orientation[3];
	float rel_quat[4] = {
		qw * ex + qx * ew + qy * ez - qz * ey, // x
		qw * ey - qx * ez + qy * ew + qz * ex, // y
		qw * ez + qx * ey - qy * ex + qz * ew, // z
		qw * ew - qx * ex - qy * ey - qz * ez, // w
	};
	rp.deviceAnchorToEyePose.position = oxr_to_unity_pos(rel_pos);
	rp.deviceAnchorToEyePose.rotation = oxr_to_unity_quat(rel_quat);
}

// ============================================================================
// Acquire Unity's D3D12 device + command queue (graphics thread)
// ============================================================================

#ifdef _WIN32
bool get_unity_d3d12(ID3D12Device **out_device, ID3D12CommandQueue **out_queue)
{
	*out_device = nullptr;
	*out_queue = nullptr;
	if (!s_ifaces) return false;

	ID3D12Device *dev = nullptr;
	ID3D12CommandQueue *q = nullptr;

	// Prefer the newest interface version Unity 6 registers; fall back down.
	if (IUnityGraphicsD3D12v8 *v8 = s_ifaces->Get<IUnityGraphicsD3D12v8>()) {
		dev = v8->GetDevice();
		q = v8->GetCommandQueue();
	} else if (IUnityGraphicsD3D12v7 *v7 = s_ifaces->Get<IUnityGraphicsD3D12v7>()) {
		dev = v7->GetDevice();
		q = v7->GetCommandQueue();
	} else if (IUnityGraphicsD3D12v6 *v6 = s_ifaces->Get<IUnityGraphicsD3D12v6>()) {
		dev = v6->GetDevice();
		q = v6->GetCommandQueue();
	} else if (IUnityGraphicsD3D12v5 *v5 = s_ifaces->Get<IUnityGraphicsD3D12v5>()) {
		dev = v5->GetDevice();
		q = v5->GetCommandQueue();
	}

	if (!dev) {
		prov_log("[DisplayXR-PROV] No IUnityGraphicsD3D12 device (editor not on D3D12?)\n");
		return false;
	}
	if (!q) {
		// GetCommandQueue can be gated by ConfigureEvent(graphicsQueueAccess).
		// Flagged as a validation point; the runtime needs a queue for D3D12.
		prov_log("[DisplayXR-PROV] WARNING: Unity command queue null (ConfigureEvent gating?)\n");
	}
	*out_device = dev;
	*out_queue = q;
	return true;
}

// Acquire Unity's ID3D11Device for the zero-copy D3D11 backend (#195). There is no
// versioned interface set and no command queue for D3D11 (immediate-context model) —
// a single IUnityGraphicsD3D11::GetDevice() is all the runtime needs.
bool get_unity_d3d11(ID3D11Device **out_device)
{
	*out_device = nullptr;
	if (!s_ifaces) return false;
	IUnityGraphicsD3D11 *d11 = s_ifaces->Get<IUnityGraphicsD3D11>();
	ID3D11Device *dev = d11 ? d11->GetDevice() : nullptr;
	if (!dev) {
		prov_log("[DisplayXR-PROV] No IUnityGraphicsD3D11 device\n");
		return false;
	}
	*out_device = dev;
	return true;
}
#endif // _WIN32

// ============================================================================
// CreateTexture: wrap each runtime swapchain image as a Unity render texture.
// ============================================================================

// Wrap the extra 3D zones' bridges as Unity textures (once each). #166 Phase B2.
static void create_extra_zone_textures()
{
	uint32_t ez = dxr_prov_get_extra_zone_count();
	bool sp = dxr_prov_get_single_pass();
#ifdef __APPLE__
	// Metal zero-copy (#206): wrap ALL of each zone's image slice views up front (the
	// runtime rotates zone images; PopulateNextFrameDesc picks the acquired index). SPI:
	// each image's whole arraySize=2 texture -> s_extra_tex_ids_metal[i][img] (arr=2).
	// MultiPass: each image×eye slice view -> s_extra_tex_ids_metal[i][img*2+eye] (arr=1).
	if (dxr_prov_get_graphics_api() == DXR_GFX_METAL) {
		for (uint32_t i = 0; i < ez && i < PROV_MAX_EXTRA_ZONES; i++) {
			if (s_extra_tex_created[i]) continue;
			uint32_t imgs = dxr_prov_get_extra_zone_image_count(i);
			if (imgs == 0) continue; // zone swapchain not created yet
			uint32_t w = 0, h = 0;
			dxr_prov_get_extra_zone_bridge(i, &w, &h); // NULL bridge on Metal, but fills w/h
			if (w == 0 || h == 0) continue;
			if (sp) {
				if (imgs > 8) imgs = 8;
				bool ok = true;
				for (uint32_t img = 0; img < imgs; img++) {
					void *tex = dxr_prov_get_extra_zone_metal_image(i, img);
					if (!tex) { ok = false; break; }
					UnityXRRenderTextureDesc desc; memset(&desc, 0, sizeof(desc));
					desc.colorFormat = kUnityXRRenderTextureFormatRGBA32;
					desc.color.nativePtr = tex;
					desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
					desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
					desc.width = w; desc.height = h; desc.textureArrayLength = 2;
					desc.flags = kUnityXRRenderTextureFlagsUVDirectionTopToBottom;
					UnityXRRenderTextureId id = 0;
					if (s_display->CreateTexture(s_handle, &desc, &id) != kUnitySubsystemErrorCodeSuccess) { ok = false; break; }
					s_extra_tex_ids_metal[i][img] = id;
				}
				if (ok) { s_extra_tex_count_metal[i] = imgs; s_extra_tex_created[i] = true; prov_log("[DisplayXR-PROV] extra zone: CreateTexture (Metal SPI 2-slice arrays) OK\n"); }
			} else {
				if (imgs > 4) imgs = 4; // 4 images x 2 eyes = 8 slots
				bool ok = true;
				for (uint32_t img = 0; img < imgs && ok; img++) {
					for (uint32_t eye = 0; eye < 2; eye++) {
						void *view = dxr_prov_get_extra_zone_metal_eye_view(i, img, eye);
						if (!view) { ok = false; break; }
						UnityXRRenderTextureDesc desc; memset(&desc, 0, sizeof(desc));
						desc.colorFormat = kUnityXRRenderTextureFormatRGBA32;
						desc.color.nativePtr = view;
						desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
						desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
						desc.width = w; desc.height = h; desc.textureArrayLength = 1;
						desc.flags = kUnityXRRenderTextureFlagsUVDirectionTopToBottom;
						UnityXRRenderTextureId id = 0;
						if (s_display->CreateTexture(s_handle, &desc, &id) != kUnitySubsystemErrorCodeSuccess) { ok = false; break; }
						s_extra_tex_ids_metal[i][img * 2 + eye] = id;
					}
				}
				if (ok) { s_extra_tex_count_metal[i] = imgs * 2; s_extra_tex_created[i] = true; prov_log("[DisplayXR-PROV] extra zone: CreateTexture (Metal MP slice views) OK\n"); }
			}
		}
		return;
	}
#endif
	for (uint32_t i = 0; i < ez && i < PROV_MAX_EXTRA_ZONES; i++) {
		if (s_extra_tex_created[i]) continue;
		if (sp) {
			uint32_t w = 0, h = 0;
			void *b = dxr_prov_get_extra_zone_bridge(i, &w, &h);
			if (!b || w == 0) continue;
			UnityXRRenderTextureDesc desc; memset(&desc, 0, sizeof(desc));
			desc.colorFormat = kUnityXRRenderTextureFormatRGBA32;
			desc.color.nativePtr = b;
			desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
			desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
			desc.width = w; desc.height = h; desc.textureArrayLength = 2;
			desc.flags = kUnityXRRenderTextureFlagsUVDirectionTopToBottom;
			UnityXRRenderTextureId id = 0;
			if (s_display->CreateTexture(s_handle, &desc, &id) == kUnitySubsystemErrorCodeSuccess) {
				s_extra_tex_ids[i][0] = id; s_extra_tex_created[i] = true;
				prov_log("[DisplayXR-PROV] extra zone: CreateTexture (SPI 2-slice) OK\n");
			}
		} else {
			uint32_t w = 0, h = 0;
			void *bl = dxr_prov_get_extra_zone_bridge_eye(i, 0, &w, &h);
			void *br = dxr_prov_get_extra_zone_bridge_eye(i, 1, &w, &h);
			if (!bl || !br || w == 0) continue;
			bool ok = true;
			for (uint32_t eye = 0; eye < 2; eye++) {
				UnityXRRenderTextureDesc desc; memset(&desc, 0, sizeof(desc));
				desc.colorFormat = kUnityXRRenderTextureFormatRGBA32;
				desc.color.nativePtr = (eye == 0) ? bl : br;
				desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
				desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
				desc.width = w; desc.height = h; desc.textureArrayLength = 1;
				desc.flags = kUnityXRRenderTextureFlagsUVDirectionTopToBottom;
				UnityXRRenderTextureId id = 0;
				if (s_display->CreateTexture(s_handle, &desc, &id) != kUnitySubsystemErrorCodeSuccess) { ok = false; break; }
				s_extra_tex_ids[i][eye] = id;
			}
			if (ok) { s_extra_tex_created[i] = true; prov_log("[DisplayXR-PROV] extra zone: CreateTexture (MP 2-tex) OK\n"); }
		}
	}
}

// sRGB-aware flags for the PRIMARY eye render textures Unity draws into. When the primary
// swapchain was created sRGB (a Linear project on the present path — see
// dxr_prov_set_color_space_linear), tell Unity to render into an sRGB view so it encodes
// linear→sRGB on store; the runtime then presents correctly-encoded pixels. Otherwise (docked
// texture path, Gamma projects, or a runtime with no sRGB format) this is just the UV flag —
// byte-identical to before. NOT applied to the UI/zone layers. The woven-mirror texture has
// its own rule (create_woven_mirror_texture_if_ready, #480): it is a blit SOURCE, flagged
// sRGB so Unity DECODES it, and only where its bytes are encoded and Unity's blit encodes.
static uint32_t prov_eye_tex_flags(void)
{
	uint32_t f = kUnityXRRenderTextureFlagsUVDirectionTopToBottom;
	if (dxr_prov_swapchain_is_srgb()) f |= kUnityXRRenderTextureFlagsSRGB;
	return f;
}

// GameView mirror (Task (a)): wrap the runtime-woven shared texture as a Unity texture
// so MainQueryMirrorViewBlitDesc can blit it into the editor Game window. Independent of
// the per-eye render textures; runs only when texture mode published a woven texture.
static void create_woven_mirror_texture_if_ready()
{
	if (s_woven_tex_created || !s_display || !s_handle) return;
	uint32_t ww = 0, wh = 0;
	// (#480) What Unity's own mirror blit samples: the woven texture itself, plain - except
	// for a Linear project on a format-honest runtime, where the woven bytes are ENCODED and
	// Unity's blit would encode them again. There it is a TYPELESS raw copy flagged sRGB, so
	// Unity decodes on sample and its encode on store is the identity.
	int mirror_srgb = 0;
	void *wov = dxr_prov_get_woven_mirror_texture(&ww, &wh, &mirror_srgb);
	if (!wov || ww == 0 || wh == 0) return;
	UnityXRRenderTextureDesc desc; memset(&desc, 0, sizeof(desc));
	desc.colorFormat = kUnityXRRenderTextureFormatBGRA32; // woven tex is B8G8R8A8_UNORM (fmt 87)
	desc.color.nativePtr = wov;
	desc.depthFormat = kUnityXRDepthTextureFormatNone;    // blit source; no depth
	desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
	desc.width = ww;
	desc.height = wh;
	desc.textureArrayLength = 1;
	desc.flags = kUnityXRRenderTextureFlagsUVDirectionTopToBottom; // D3D top-left origin
	if (mirror_srgb) desc.flags |= kUnityXRRenderTextureFlagsSRGB;
	UnityXRRenderTextureId id = 0;
	if (s_display->CreateTexture(s_handle, &desc, &id) == kUnitySubsystemErrorCodeSuccess) {
		s_woven_tex_id = id;
		s_woven_tex_created = true;
		s_woven_tex_srgb = mirror_srgb != 0; // (#485) the marker texture is declared the same
		prov_log("[DisplayXR-PROV] CreateTexture: wrapped WOVEN shared texture -> GameView mirror\n");
		if (!s_mirror_colour_logged) {
			s_mirror_colour_logged = true;
			char m[400];
			snprintf(m, sizeof(m),
			         "[DisplayXR-PROV] mirror colour: project=%s woven_dxgi_format=%d holds=%s | "
			         "Unity told BGRA32 srgb=%d via %s | fix=%s (#480)\n",
			         dxr_prov_get_color_space_linear() ? "Linear" : "Gamma",
			         dxr_prov_get_woven_dxgi_format(),
			         dxr_prov_woven_is_encoded() ? "ENCODED" : "LINEAR",
			         mirror_srgb,
			         mirror_srgb ? "TYPELESS per-frame raw copy (format 90)" : "the woven texture itself",
			         dxr_prov_mirror_colour_fix_enabled() ? "on" : "OFF (DISPLAYXR_PROV_MIRROR_SRGB=0)");
			prov_log(m);
		}
	} else {
		prov_log("[DisplayXR-PROV] CreateTexture (woven GameView mirror) failed\n");
	}
}

void create_textures_if_ready()
{
	create_woven_mirror_texture_if_ready();
#ifdef _WIN32
	gvstamp_ensure_texture(); // (#485) only while a calibration marker is requested
#endif
	if (!s_display || !s_handle) return;
	// Extra zones can come up alongside / after the primary; keep trying until wrapped.
	if (s_textures_created) { create_extra_zone_textures(); return; }

#ifdef __APPLE__
	// Metal ZERO-COPY MultiPass (#204): wrap each swapchain image's per-eye
	// slice views directly (image i, eye e → s_tex_ids[i*2+e]); Unity renders
	// each eye straight into the acquired image's slice. No bridge, no blit —
	// PopulateNextFrameDesc rotates to the acquired image index each frame,
	// the Metal cousin of the D3D11 zero-copy image rotation below.
	if (dxr_prov_get_graphics_api() == DXR_GFX_METAL) {
		uint32_t sw = 0, sh = 0, sarr = 0, simgs = 0;
		dxr_prov_get_swapchain_info(&sw, &sh, &sarr, &simgs);
		if (simgs == 0 || sw == 0) return; // swapchain not created yet
		// SPI experiment (#205): wrap each WHOLE arraySize=2 swapchain image as
		// one 2-slice Unity texture (the Metal cousin of the D3D11 zero-copy SPI
		// arm below); PopulateNextFrameDesc rotates to the acquired image.
		if (dxr_prov_get_single_pass()) {
			if (simgs > 8) simgs = 8;
			for (uint32_t i = 0; i < simgs; i++) {
				uint32_t w = 0, h = 0, arr = 0;
				void *tex = dxr_prov_get_swapchain_image_texture(i, &w, &h, &arr);
				if (!tex || w == 0) return; // image not ready
				UnityXRRenderTextureDesc desc;
				memset(&desc, 0, sizeof(desc));
				desc.colorFormat = kUnityXRRenderTextureFormatRGBA32;
				desc.color.nativePtr = tex;
				desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
				desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
				desc.width = w;
				desc.height = h;
				desc.textureArrayLength = arr; // 2 -> SPI texture array
				desc.flags = prov_eye_tex_flags();
				UnityXRRenderTextureId id = 0;
				if (s_display->CreateTexture(s_handle, &desc, &id) != kUnitySubsystemErrorCodeSuccess) {
					prov_log("[DisplayXR-PROV] CreateTexture (Metal SPI array) failed\n");
					return;
				}
				s_tex_ids[i] = id;
			}
			s_tex_count = simgs;
			s_textures_created = true;
			prov_log("[DisplayXR-PROV] CreateTexture: wrapped Metal swapchain arrays (zero-copy SPI, #205)\n");
			return;
		}
		if (simgs > 4) simgs = 4;          // s_tex_ids capacity: 4 images x 2 eyes
		for (uint32_t i = 0; i < simgs; i++) {
			for (uint32_t e = 0; e < 2; e++) {
				void *view = dxr_prov_get_metal_eye_view(i, e);
				if (!view) return; // views not ready yet
				UnityXRRenderTextureDesc desc;
				memset(&desc, 0, sizeof(desc));
				desc.colorFormat = kUnityXRRenderTextureFormatRGBA32;
				desc.color.nativePtr = view;
				desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
				desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
				desc.width = sw;
				desc.height = sh;
				desc.textureArrayLength = 1; // single-slice view per eye
				desc.flags = prov_eye_tex_flags();
				UnityXRRenderTextureId id = 0;
				if (s_display->CreateTexture(s_handle, &desc, &id) != kUnitySubsystemErrorCodeSuccess) {
					prov_log("[DisplayXR-PROV] CreateTexture (Metal slice view) failed\n");
					return;
				}
				s_tex_ids[i * 2 + e] = id;
			}
		}
		s_tex_count = simgs * 2;
		s_textures_created = true;
		prov_log("[DisplayXR-PROV] CreateTexture: wrapped swapchain slice views (Metal zero-copy MultiPass)\n");
		return;
	}
#endif

	// D3D11 zero-copy SPI (#195): wrap the runtime's swapchain images DIRECTLY (no bridge).
	// Each image is a 2-slice SPI array on Unity's device; wrap ALL of them and
	// PopulateNextFrameDesc selects s_tex_ids[acquired image index] each frame (the
	// runtime rotates images, unlike the D3D12 path's single fixed bridge).
	// EDITOR bridge (#195): the runtime images live on the OWN device — fall through to
	// the SPI bridge arm below (wraps the single Unity-side bridge tex, like D3D12 SPI).
	// D3D11 MultiPass (BiRP, #195): falls through to the MultiPass arm below, which wraps the
	// two per-eye targets via dxr_prov_get_bridge_unity_texture_eye (D3D11-aware) — both
	// sub-modes (zero-copy plain Unity textures / editor shared bridge).
	if (dxr_prov_get_graphics_api() == DXR_GFX_D3D11 && !dxr_prov_d3d11_bridge_active()
	    && dxr_prov_get_single_pass()) {
		uint32_t sw = 0, sh = 0, sarr = 0, simgs = 0;
		dxr_prov_get_swapchain_info(&sw, &sh, &sarr, &simgs);
		if (simgs == 0 || sw == 0) return; // swapchain not created yet (await session-ready)
		if (simgs > 8) simgs = 8;
		for (uint32_t i = 0; i < simgs; i++) {
			uint32_t w = 0, h = 0, arr = 0;
			void *tex = dxr_prov_get_swapchain_image_texture(i, &w, &h, &arr);
			if (!tex || w == 0) return; // image not ready
			UnityXRRenderTextureDesc desc;
			memset(&desc, 0, sizeof(desc));
			desc.colorFormat = kUnityXRRenderTextureFormatRGBA32;
			desc.color.nativePtr = tex;
			desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
			desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
			desc.width = w;
			desc.height = h;
			desc.textureArrayLength = arr; // 2 -> SPI texture array
			desc.flags = prov_eye_tex_flags();
			UnityXRRenderTextureId id = 0;
			if (s_display->CreateTexture(s_handle, &desc, &id) != kUnitySubsystemErrorCodeSuccess) {
				prov_log("[DisplayXR-PROV] CreateTexture (D3D11 zero-copy swapchain image) failed\n");
				return;
			}
			s_tex_ids[i] = id;
		}
		s_tex_count = simgs;
		s_textures_created = true;
		prov_log("[DisplayXR-PROV] CreateTexture: wrapped D3D11 swapchain images directly (zero-copy SPI)\n");
		return;
	}

#if defined(ENABLE_VULKAN)
	// Vulkan bridge RING (Android, #418 P3b): one Unity texture per ring slot (per eye
	// in MultiPass) — s_tex_ids[slot] for SPI, s_tex_ids[slot*2+eye] for MultiPass.
	// PopulateNextFrameDesc picks this frame's slot from dxr_pvk_frame_begin(). With a
	// ring of 1 (desktop) this arm is skipped and the single-bridge arms below run.
	if (dxr_prov_get_graphics_api() == DXR_GFX_VULKAN && dxr_pvk_bridge_ring() > 1 &&
	    !prov_vk_unity_alloc_probe()) {
		const uint32_t ring = dxr_pvk_bridge_ring();
		const bool sp = dxr_prov_get_single_pass() != 0;
		uint32_t w = 0, h = 0, arr = 0;
		if (sp) {
			if (!dxr_prov_get_bridge_unity_texture(&w, &h, &arr) || w == 0) return;
		} else {
			if (!dxr_prov_get_bridge_unity_texture_eye(0, &w, &h) || w == 0) return;
			arr = 1;
		}
		uint32_t n = 0;
		for (uint32_t r = 0; r < ring; r++) {
			for (uint32_t e = 0; e < (sp ? 1u : 2u); e++) {
				void *img = dxr_pvk_unity_image_ptr_at(sp ? -1 : (int)e, r);
				if (!img) return; // bridge set not created yet (await session-ready)
				UnityXRRenderTextureDesc desc;
				memset(&desc, 0, sizeof(desc));
				desc.colorFormat = kUnityXRRenderTextureFormatRGBA32;
				desc.color.nativePtr = img;
				desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
				desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
				desc.width = w;
				desc.height = h;
				desc.textureArrayLength = sp ? arr : 1;
				desc.flags = prov_eye_tex_flags();
				UnityXRRenderTextureId id = 0;
				if (s_display->CreateTexture(s_handle, &desc, &id) != kUnitySubsystemErrorCodeSuccess) {
					prov_log("[DisplayXR-PROV] CreateTexture (Vulkan ring bridge) failed\n");
					for (uint32_t i = 0; i < n; i++) s_display->DestroyTexture(s_handle, s_tex_ids[i]);
					memset(s_tex_ids, 0, sizeof(s_tex_ids));
					return;
				}
				s_tex_ids[sp ? r : r * 2 + e] = id;
				n++;
			}
		}
		s_tex_count = n;
		s_textures_created = true;
		char m[160];
		snprintf(m, sizeof(m), "[DisplayXR-PROV] CreateTexture: wrapped %u-slot Vulkan bridge ring (%s, %u textures)\n",
		         ring, sp ? "SPI" : "MultiPass", n);
		prov_log(m);
		return;
	}
#endif

	if (dxr_prov_get_single_pass()) {
		// SPI: ONE Unity texture wrapping the shared 2-slice-array BRIDGE. Unity
		// renders both eyes into it (slices 0/1); the provider copies it into the
		// runtime swapchain each frame. Cross-device-safe (NT-handle shared resource).
		uint32_t w = 0, h = 0, arr = 0;
		void *bridge = dxr_prov_get_bridge_unity_texture(&w, &h, &arr);
		if (!bridge || w == 0) return; // bridge not created yet (await session-ready)

		UnityXRRenderTextureDesc desc;
		memset(&desc, 0, sizeof(desc));
		desc.colorFormat = kUnityXRRenderTextureFormatRGBA32; // bridge is R8G8B8A8_UNORM (fmt 28)
		desc.color.nativePtr = bridge;
		// DIAGNOSTIC (#247, DISPLAYXR_VK_UNITY_ALLOC=1): let Unity allocate the colour
		// target instead of importing ours. This is a BISECT, not a feature — with a
		// Unity-allocated colour surface the eyes never reach the runtime, so nothing
		// displays. Its only job is to separate two hypotheses for the crash inside
		// vk::Image::CreateImageViews: if Unity-allocated survives, the fault is in the
		// EXTERNAL image we import; if it crashes too, the fault is elsewhere in this
		// descriptor (flags/size/depth pairing) and the bridge is exonerated.
		if (prov_vk_unity_alloc_probe()) {
			desc.color.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
			prov_log("[DisplayXR-PROV] VK PROBE: DISPLAYXR_VK_UNITY_ALLOC=1 — Unity allocates the "
			         "eye colour target (bridge NOT imported). Nothing will display; this is a "
			         "crash bisect only.\n");
		}
		desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
		desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare; // Unity allocates depth
		// Unity allocates a matched 2-slice depth array (verified via QueryTextureDesc).
		desc.width = w;
		desc.height = h;
		desc.textureArrayLength = arr;  // 2 -> SPI texture array
		desc.flags = prov_eye_tex_flags(); // D3D top-left origin

		UnityXRRenderTextureId id = 0;
		UnitySubsystemErrorCode rc = s_display->CreateTexture(s_handle, &desc, &id);
		if (rc != kUnitySubsystemErrorCodeSuccess) {
			prov_log("[DisplayXR-PROV] CreateTexture (bridge) failed\n");
			return;
		}
		s_tex_ids[0] = id;
		s_tex_count = 1;
		s_textures_created = true;
		prov_log("[DisplayXR-PROV] CreateTexture: wrapped shared bridge (SPI 2-slice array)\n");
	} else {
		// MultiPass: TWO Unity textures, one per eye, each wrapping a separate
		// single-slice BRIDGE (textureArrayLength=1). One texture per render pass —
		// the spec-correct MultiPass topology (textureArraySlice is SPI-only).
		uint32_t w0 = 0, h0 = 0;
		void *bl = dxr_prov_get_bridge_unity_texture_eye(0, &w0, &h0);
		void *br = dxr_prov_get_bridge_unity_texture_eye(1, &w0, &h0);
		if (!bl || !br || w0 == 0) return; // bridges not created yet (await session-ready)

		for (uint32_t eye = 0; eye < 2; eye++) {
			UnityXRRenderTextureDesc desc;
			memset(&desc, 0, sizeof(desc));
			desc.colorFormat = kUnityXRRenderTextureFormatRGBA32;
			desc.color.nativePtr = (eye == 0) ? bl : br;
			desc.depthFormat = kUnityXRDepthTextureFormat24bitOrGreater;
			desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
			desc.width = w0;
			desc.height = h0;
			desc.textureArrayLength = 1;  // single-slice per eye
			desc.flags = prov_eye_tex_flags();

			UnityXRRenderTextureId id = 0;
			if (s_display->CreateTexture(s_handle, &desc, &id) != kUnitySubsystemErrorCodeSuccess) {
				prov_log("[DisplayXR-PROV] CreateTexture (MultiPass eye) failed\n");
				return;
			}
			s_tex_ids[eye] = id;
		}
		s_tex_count = 2;
		s_textures_created = true;
		prov_log("[DisplayXR-PROV] CreateTexture: wrapped per-eye bridges (MultiPass, 2 textures)\n");
	}
}

void destroy_textures()
{
	if (!s_display || !s_handle) return;
	prov_log("[DisplayXR-PROV] destroy_textures: dropping wrapped Unity textures (rewrap)\n");
	for (uint32_t i = 0; i < s_tex_count; i++)
		if (s_tex_ids[i]) s_display->DestroyTexture(s_handle, s_tex_ids[i]);
	memset(s_tex_ids, 0, sizeof(s_tex_ids));
	s_tex_count = 0;
	s_textures_created = false;
	if (s_woven_tex_id) { s_display->DestroyTexture(s_handle, s_woven_tex_id); s_woven_tex_id = 0; }
	s_woven_tex_created = false;
#ifdef _WIN32
	// (#485) The calibration marker texture goes with the woven one, wrapper AND texture: the
	// next calibration makes a fresh one, in a D3D12 state that is known.
	gvstamp_drop_texture();
#endif
}

// Drop one extra zone's Unity texture(s) after a live realloc (#172) so
// create_extra_zone_textures re-wraps the zone's fresh bridge next frame.
static void destroy_extra_zone_texture(uint32_t i)
{
	if (!s_display || !s_handle || i >= PROV_MAX_EXTRA_ZONES) return;
	for (int e = 0; e < 2; e++)
		if (s_extra_tex_ids[i][e]) { s_display->DestroyTexture(s_handle, s_extra_tex_ids[i][e]); s_extra_tex_ids[i][e] = 0; }
#ifdef __APPLE__
	for (uint32_t k = 0; k < s_extra_tex_count_metal[i]; k++)
		if (s_extra_tex_ids_metal[i][k]) { s_display->DestroyTexture(s_handle, s_extra_tex_ids_metal[i][k]); s_extra_tex_ids_metal[i][k] = 0; }
	s_extra_tex_count_metal[i] = 0;
#endif
	s_extra_tex_created[i] = false;
}

// Weave-target policy (#166). A Unity DisplayXR app owns its window like a native
// handle app: the runtime weaves into a top-level overlay that tracks the app's
// window (in-app, single-window UX, keyboard/mouse route to Unity via the focus
// hook). This is the DEFAULT and the only supported shipping model.
//
// Self-host (runtime hosts its OWN window, windowHandle=NULL) is a bring-up /
// diagnostic fallback only — opt in with DISPLAYXR_PROV_SELFHOST=1. Self-host has
// no real window geometry (tracking origin floats to standing height) and leaves
// Unity's window non-foreground (keyboard doesn't reach the Input System), so it
// is NOT an app deployment mode. Returns 1 for the app-owned window, 0 for self-host.
static int
prov_want_app_window(void)
{
	// Workspace tile (shell/IPC): never own an app window — the runtime is in service
	// mode and the compositor service draws our submitted frames as a tile. The mode
	// decision below checks displayxr_is_shell_mode() first; this guard keeps any other
	// caller coherent too.
	if (displayxr_is_shell_mode()) return 0;
	const char *self_host = getenv("DISPLAYXR_PROV_SELFHOST");
	return (self_host && self_host[0] == '1') ? 0 : 1;
}

// Dedicated-window weave target (#173) — editor Play Mode. Prefer the C#-driven
// flag (the loader sets dxr_prov_set_dedicated_window(1) when Application.isEditor,
// before the subsystem starts); env fallback DISPLAYXR_PROV_EDITOR_WINDOW=1. When
// set, the provider creates its OWN standalone movable weave window (coexists with
// the editor) instead of the app-owned overlay that tracks Unity's window. Built
// players never set it → they keep the overlay default. Takes precedence over
// self-host: if both are somehow set, the dedicated window wins.
static int
prov_want_dedicated_window(void)
{
	if (dxr_prov_get_dedicated_window()) return 1;
	const char *env = getenv("DISPLAYXR_PROV_EDITOR_WINDOW");
	return (env && env[0] == '1') ? 1 : 0;
}

#if defined(ENABLE_VULKAN)
// Capture Unity's Vulkan objects for the eye bridge. Shared by the Windows (#247)
// and Linux (#249) arms of the backend switch — the sequence is identical because
// the only per-OS part of the bridge is the external-memory handle flavour, which
// lives inside displayxr_provider_gfx_vulkan.cpp.
//
// Unlike D3D, the SESSION device is not Unity's and does not exist yet: the runtime
// creates it inside dxr_prov_session_start via enable2. All we do here is hand the
// glue Unity's objects, which the eye bridge imports into.
static bool
prov_bind_vulkan_backend(void)
{
	void *inst = nullptr, *phys = nullptr, *dev = nullptr, *queue = nullptr;
	uint32_t qf = 0;
	if (!displayxr_unity_get_vulkan(&inst, &phys, &dev, &queue, &qf) || !dev) {
		prov_log("[DisplayXR-PROV] Vulkan: Unity's VkDevice not captured - session not "
		         "started (#247). IUnityGraphicsVulkan was unavailable or the device was "
		         "not yet created when the plugin loaded.\n");
		return false;
	}
	dxr_pvk_set_unity_objects(inst, phys, dev, (uint32_t)qf, queue);
	prov_log("[DisplayXR-PROV] Renderer is Vulkan - using the enable2 own-device bridge "
	         "backend (#247/#249). Primary stereo, Local2D and wsui (#336) are supported; "
	         "extra 3D zones are inert on this backend.\n");
	return true;
}
#endif

// ============================================================================
// Graphics-thread provider callbacks
// ============================================================================

UnitySubsystemErrorCode UNITY_INTERFACE_API
GfxStart(UnitySubsystemHandle handle, void *userData, UnityXRRenderingCapabilities *caps)
{
	(void)userData;
	s_handle = handle;
#ifdef _WIN32
	{
		std::lock_guard<std::mutex> g(s_mrt_mu);
		s_pw_live = true; // (#507 prewarm) take the render thread's lookups from here to GfxStop
	}
#endif
	if (caps) {
		// Match the gated render mode (set from C# before the subsystem starts):
		// SPI on URP+Win+D3D12, MultiPass on BiRP/other (SPI renders opaque geometry
		// wrong on BiRP). noSinglePassRenderingSupport=true tells Unity to use
		// MultiPass; false allows the 1-pass-x-2 instanced path.
		caps->noSinglePassRenderingSupport = dxr_prov_get_single_pass() ? false : true;
#ifdef _WIN32
		caps->invalidateRenderStateAfterEachCallback = true; // we touch D3D state
		caps->skipPresentToMainScreen = false;
#elif defined(__linux__) && !defined(__ANDROID__)
		// Linux/Vulkan (#249). The provider records and submits its own Vulkan
		// command buffers, so Unity's render state must be re-validated around each
		// callback — same as the Windows own-device bridge.
		caps->invalidateRenderStateAfterEachCallback = true;
		// Unity keeps presenting to ITS OWN window — same as Windows, and for the
		// same reason: the runtime weaves into a SEPARATE plugin-owned overlay
		// window, so the two never contend for one surface.
		//
		// Measured on the Odyssey, both wrong ways round: binding Unity's own window
		// gave a healthy session (weaver holding the XID, 1800+ frames) with a BLACK
		// panel when Unity also presented, and an EMPTY window when it did not —
		// because XR_DXR_xlib_window_binding hands presentation of that window to the
		// runtime, and Unity already owns a swapchain on its main window.
		caps->skipPresentToMainScreen = false;
#elif defined(__ANDROID__)
		// Android/Vulkan (#418): same own-device bridge as Linux — the provider
		// records and submits its own Vulkan command buffers, so re-validate Unity's
		// render state around each callback.
		caps->invalidateRenderStateAfterEachCallback = true;
		// Skip Unity's own present (#418 follow-up). The weave goes to the provider's
		// SurfaceView, stacked above Unity's (DisplayXRSurface.java), so nothing Unity
		// presents is ever seen. Measured on a Nubia Pad 2: Unity's layer receives 0
		// buffers instead of 60/s, Screen.* / touch / wsui hit-testing are unchanged
		// (Unity's surface keeps its size). GPU busy is unchanged too — Unity's present
		// and back buffer cost ~nothing; the gap to a bare VK app is Unity's own eye
		// rendering + the bridge copy. Unity still allocates its swapchain (~60 MB); the
		// only way to reclaim it, shrinking Unity's surface, breaks Screen.* vs touch
		// coordinates, so it is not done.
		// A/B: setprop debug.displayxr.unity_present 1 (or DISPLAYXR_ANDROID_UNITY_PRESENT=1).
		caps->skipPresentToMainScreen =
		    dxr_android_flag("DISPLAYXR_ANDROID_UNITY_PRESENT", "debug.displayxr.unity_present") ? false : true;
		prov_log(caps->skipPresentToMainScreen ? "[DisplayXR-PROV] Android: skipPresentToMainScreen=1\n"
		                                       : "[DisplayXR-PROV] Android: skipPresentToMainScreen=0 (A/B flag)\n");
#else
		// macOS zero-copy touches NO Unity render state in the callbacks (no
		// provider command buffers at all), and the invalidation path is what
		// churns Metal render surfaces around each callback (#204 crash triage).
		caps->invalidateRenderStateAfterEachCallback = false;
		// macOS (#204): skip Unity's present-to-main-screen. With it on, Unity's
		// Metal GameView drawable surfaces churn against the in-process weaver's
		// presents and Unity SEGVs destroying a drawable-backed RenderSurface
		// whose texture is nil (DestroyRenderSurfaceDesc, NULL vtable load —
		// lldb-verified during Phase 2 bring-up; the Metal cousin of the D3D11
		// GameView-present/weaver contention that forced the own-device bridge).
		// The weave window is the preview surface; the GameView shows nothing
		// XR-driven on macOS today (mirror blit is a Phase 4 topic, #206).
		caps->skipPresentToMainScreen = true;
#endif
	}
	prov_log(dxr_prov_get_single_pass()
	             ? "[DisplayXR-PROV] GfxStart: render mode = Single-Pass-Instanced\n"
	             : "[DisplayXR-PROV] GfxStart: render mode = MultiPass (2 pass x 1)\n");

	// Select the graphics backend from Unity's renderer (#195): D3D12 (own-device +
	// shared bridge) or D3D11 (zero-copy on Unity's device) on Windows. Anything else →
	// one clear WARN + graceful no-start (instead of the confusing "ID3D12Device is not
	// created yet"). macOS/Metal lands with the Metal backend (#204); until then Metal
	// hits the WARN arm below with a pointer at the tracking issue.
	int renderer = displayxr_unity_get_renderer();
	int backend_kind = DXR_GFX_NONE;
	void *dev_ptr = nullptr;
	void *queue_ptr = nullptr;
#ifdef _WIN32
	if (renderer == kUnityGfxRendererD3D12) {
		ID3D12Device *dev = nullptr; ID3D12CommandQueue *q = nullptr;
		if (!get_unity_d3d12(&dev, &q)) return kUnitySubsystemErrorCodeFailure;
		backend_kind = DXR_GFX_D3D12; dev_ptr = dev; queue_ptr = q;
	} else if (renderer == kUnityGfxRendererD3D11) {
		ID3D11Device *dev = nullptr;
		if (!get_unity_d3d11(&dev)) return kUnitySubsystemErrorCodeFailure;
		backend_kind = DXR_GFX_D3D11; dev_ptr = dev; queue_ptr = nullptr;
		// Common on integrated Intel: Unity's built-in D3D12 device filter denies
		// the iGPU and silently falls back to D3D11 even when the project targets
		// D3D12 (#240). That's fine — the D3D11 zero-copy backend is fully
		// supported — but say so, so a D3D11 log line on a D3D12 project reads as
		// expected behavior rather than a mystery. '-force-d3d12' bypasses the
		// filter if the D3D12 backend is specifically wanted.
		prov_log("[DisplayXR-PROV] Renderer is Direct3D11 - using the D3D11 zero-copy backend. "
		         "(If this project targets D3D12, Unity's device filter likely denied it on this "
		         "GPU - integrated Intel is the usual case; launch with -force-d3d12 to override.)\n");
#if defined(ENABLE_VULKAN)
	} else if (renderer == kUnityGfxRendererVulkan) {
		if (!prov_bind_vulkan_backend()) return kUnitySubsystemErrorCodeFailure;
		backend_kind = DXR_GFX_VULKAN; dev_ptr = nullptr; queue_ptr = nullptr;
#endif
	} else
#elif defined(__linux__) && !defined(__ANDROID__)
#if defined(ENABLE_VULKAN)
	// Desktop Linux (#249) is Vulkan-only for this provider: the runtime's Linux
	// presentation path is the native Vulkan/XCB compositor, and there is no GL
	// backend here. Same enable2 own-device bridge as Windows — see
	// prov_bind_vulkan_backend().
	if (renderer == kUnityGfxRendererVulkan) {
		if (!prov_bind_vulkan_backend()) return kUnitySubsystemErrorCodeFailure;
		backend_kind = DXR_GFX_VULKAN; dev_ptr = nullptr; queue_ptr = nullptr;
	} else
#endif
#elif defined(__ANDROID__)
#if defined(ENABLE_VULKAN)
	// Android (#418) is Vulkan-only for this provider (no GLES backend): the same
	// enable2 own-device bridge as Windows/Linux — see prov_bind_vulkan_backend().
	if (renderer == kUnityGfxRendererVulkan) {
		if (!prov_bind_vulkan_backend()) return kUnitySubsystemErrorCodeFailure;
		backend_kind = DXR_GFX_VULKAN; dev_ptr = nullptr; queue_ptr = nullptr;
	} else
#endif
#elif defined(__APPLE__)
	if (renderer == kUnityGfxRendererMetal) {
		// Metal (#204): the session binds a provider-created MTLCommandQueue on
		// UNITY'S MTLDevice (client-queue model — the runtime's in-process Metal
		// compositor encodes on it, like the D3D11 zero-copy binding on Windows).
		void *dev = dxr_prov_metal_unity_device();
		void *q = dev ? dxr_prov_metal_create_session_queue() : nullptr;
		if (!dev || !q) {
			prov_log("[DisplayXR-PROV] Metal: no Unity MTLDevice/queue — session not started (#204)\n");
			return kUnitySubsystemErrorCodeFailure;
		}
		backend_kind = DXR_GFX_METAL; dev_ptr = dev; queue_ptr = q;
	} else
#endif
	{
		char msg[256];
#ifdef _WIN32
		snprintf(msg, sizeof(msg),
		         "[DisplayXR-PROV] WARN: unsupported graphics API (renderer=%d). The DisplayXR "
		         "provider requires Direct3D11 or Direct3D12 — session not started (#195).\n", renderer);
#elif defined(__linux__) && !defined(__ANDROID__)
		snprintf(msg, sizeof(msg),
		         "[DisplayXR-PROV] WARN: unsupported graphics API (renderer=%d). The DisplayXR "
		         "provider requires Vulkan on Linux — session not started (#249). Set Vulkan "
		         "first in Project Settings > Player > Graphics APIs.\n", renderer);
#elif defined(__ANDROID__)
		snprintf(msg, sizeof(msg),
		         "[DisplayXR-PROV] WARN: unsupported graphics API (renderer=%d). The DisplayXR "
		         "provider requires Vulkan on Android (no OpenGL ES backend) — session not "
		         "started (#418). Put Vulkan first in Player > Android > Graphics APIs.\n", renderer);
#else
		snprintf(msg, sizeof(msg),
		         "[DisplayXR-PROV] WARN: unsupported graphics API (renderer=%d). The DisplayXR "
		         "provider requires Metal on macOS — session not started (#202/#204).\n", renderer);
#endif
		prov_log(msg);
		return kUnitySubsystemErrorCodeFailure;
	}

	// Weave target. Four modes (window, if any, created on the MAIN thread in
	// LifecycleStart, which sets s_overlay_hwnd for the bound-HWND modes):
	//   - Workspace tile (shell/IPC, DISPLAYXR_WORKSPACE_SESSION=1): windowHandle=NULL,
	//     no overlay. The runtime is in service mode (in-process compositor disabled) →
	//     the client_d3d12_compositor submits our frames to comp_d3d11_service, which
	//     draws the tile. We present nothing. (LifecycleStart leaves s_overlay_hwnd NULL,
	//     or Unity's own hidden HWND under the DISPLAYXR_WORKSPACE_BIND_UNITY_HWND A/B.)
	//   - Dedicated window (#173, editor Play Mode): a standalone movable window that
	//     does NOT track Unity → bind s_overlay_hwnd.
	//   - App-owned overlay (default, built players): a top-level WS_POPUP overlay
	//     tracking Unity's window → bind s_overlay_hwnd.
	//   - Self-host (DISPLAYXR_PROV_SELFHOST=1, bring-up diagnostic): runtime hosts its
	//     own window → windowHandle=NULL.
	// If a bound-HWND mode's window failed to create, self-host is the safe fallback
	// (s_overlay_hwnd stays NULL).
	bool shell = displayxr_is_shell_mode();
	void *overlay_hwnd;
	if (shell) {
		// s_overlay_hwnd is NULL by default; non-NULL only under the A/B env fallback.
		overlay_hwnd = s_overlay_hwnd;
		prov_log(overlay_hwnd
		             ? "[DisplayXR-PROV] weave target: workspace TILE (shell/IPC; bound Unity's hidden HWND — A/B)\n"
		             : "[DisplayXR-PROV] weave target: workspace TILE (shell/IPC; windowHandle=NULL, service-composited)\n");
	} else {
		bool want_bound = prov_want_dedicated_window() || prov_want_app_window();
		overlay_hwnd = want_bound ? s_overlay_hwnd : nullptr;
		prov_log(overlay_hwnd
		             ? (prov_want_dedicated_window()
		                    ? "[DisplayXR-PROV] weave target: dedicated provider window (editor, #173)\n"
		                    : "[DisplayXR-PROV] weave target: app-owned top-level overlay (in-app)\n")
#if defined(__linux__) && !defined(__ANDROID__)
		             // Linux carries its window through the xlib binding, not through
		             // s_overlay_hwnd (the binding needs a Display*+Window PAIR), so a
		             // NULL handle here does NOT mean self-hosting — saying "SELFHOST"
		             // read as a contradiction against the xlib-binding line that
		             // follows it. The session logs the real target.
		             : "[DisplayXR-PROV] weave target: X11 window binding (decided at session create)\n");
#elif defined(__ANDROID__)
		             // P3a (#418 D3): no surface binding — the runtime hosts its own
		             // fullscreen SurfaceView. That is the shipping shape for now, not a
		             // diagnostic, so don't call it SELFHOST.
		             : "[DisplayXR-PROV] weave target: runtime-hosted SurfaceView (#418 P3a)\n");
#else
		             : "[DisplayXR-PROV] weave target: runtime self-hosted window (SELFHOST diagnostic)\n");
#endif
	}

	// runtime_json = NULL -> resolve from XR_RUNTIME_JSON (sim_display bring-up).
	if (!dxr_prov_session_start(nullptr, backend_kind, dev_ptr, queue_ptr, overlay_hwnd)) {
		prov_log("[DisplayXR-PROV] dxr_prov_session_start failed\n");
#ifdef _WIN32
		// (#256) No session ⇒ nothing will ever draw into the overlay LifecycleStart
		// created, and Unity is about to go on rendering into its own window. Take the
		// overlay (and the Unity-window subclass/focus hook installed alongside it) back
		// down so the app degrades to a normal, visible 2D window instead of sitting
		// behind a TOPMOST orphan that eats clicks. We are on the RENDER thread here —
		// the destroy marshals itself to the window's creating thread. Scoped to the
		// app-window mode: the editor's dedicated window (#173) has its own teardown in
		// LifecycleStop and must survive a failed start so Play-stop can log/see it.
		if (!shell && !prov_want_dedicated_window() && prov_want_app_window()) {
			displayxr_destroy_app_overlay();
			s_overlay_hwnd = nullptr;
		}
#endif
		return kUnitySubsystemErrorCodeFailure;
	}
	s_session_active = true;
	prov_log("[DisplayXR-PROV] GfxStart OK\n");
	return kUnitySubsystemErrorCodeSuccess;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API
GfxPopulateNextFrameDesc(UnitySubsystemHandle handle, void *userData,
                         const UnityXRFrameSetupHints *hints, UnityXRNextFrameDesc *next)
{
	(void)userData; (void)hints;
	s_handle = handle;
	memset(next, 0, sizeof(*next));
	next->renderPassesCount = 0;
	next->mirrorBlitMode = kUnityXRMirrorBlitNone;

	if (!s_session_active) return kUnitySubsystemErrorCodeSuccess;

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
	// Windows and Linux pump xrPollEvent HERE, on the graphics thread.
	//
	// This is load-bearing and easy to miss: without it the READY event is never
	// consumed, so xrBeginSession is never called, the session sits at state 2
	// (READY) forever, shouldRender stays false, and NOTHING renders. On the Odyssey
	// that presented as a perfectly healthy-looking run — session created, weaver
	// holding our window, ~1800 pump ticks — with a blank panel and zero bridge
	// copies. Linux originally inherited the macOS arm below and hit exactly that
	// (#249); it has no AppKit constraint, so it belongs on the Windows side.
	dxr_prov_poll_events();
#elif defined(__ANDROID__)
	// Android (#418 D5) pumps on the graphics thread too, for the same reason as
	// Linux above (no AppKit-style main-thread constraint; without the pump the
	// session sits at READY forever). The C# LateUpdate pump stays macOS-only, so
	// this is the ONE pump on Android. Also service the session thread's ALooper
	// (#418 D4) — a no-op with one WARN if xrCreateSession ran on another thread.
	dxr_prov_poll_events();
	dxr_android_looper_poll();
#endif
#if defined(__linux__) && !defined(__ANDROID__)
	// Keep the plugin-owned weave overlay parked over — and ABOVE — Unity's window.
	// The Windows overlay does the same tracking via SetWindowPos in its WndProc.
	displayxr_linux_track_window();
#endif
#ifdef _WIN32
	// GameView zone convergence (Phase 1, #727 follow-up): re-drive the forced full-window
	// zone to the authoritative panel px the mirror callback published, so the compositor
	// canvas == Game-view render viewport pixel-exact. A no-op once converged; when it does
	// change the zone, the reconcile below reallocs the swapchain/bridge to match.
	dxr_prov_converge_gameview_zone();
#elif defined(__APPLE__)
	// macOS (#204): xrPollEvent is pumped from the MAIN thread instead — the
	// runtime's oxr_macos_pump_events drains NSApp events + flushes CATransaction,
	// both main-thread-only (AppKit throws off-main). DisplayXRProviderDriver
	// calls dxr_prov_poll_events() every LateUpdate on macOS.
#endif
	// Live tile realloc (#172): if the window/zone target size changed, the session
	// recreates the swapchain+bridge here (between frames). Drop the stale Unity
	// textures wrapping the old bridge so create_textures_if_ready rewraps the new one.
	// The primary is signalled by the return; each reallocated extra zone via its latch.
	if (dxr_prov_reconcile_size()) destroy_textures();
	for (uint32_t z = 0; z < PROV_MAX_EXTRA_ZONES; z++)
		if (dxr_prov_consume_zone_rewrap(z)) destroy_extra_zone_texture(z);
	create_textures_if_ready();

	// GameView weave-to-texture mirror (Task (a)): the editor XR game view ONLY displays the
	// XR mirror-blit — normal Unity rendering (IMGUI, overlay UI) does NOT composite into it
	// (verified: an IMGUI overlay's sentinels never appeared though OnGUI fired). So the
	// mirror-blit is the sole path. Request a RESERVED mode (LeftEye, in the manifest) once
	// the woven texture is up so QueryMirrorViewBlitDesc fires; it returns the woven canvas
	// with a compose-fill destRect (see MainQueryMirrorViewBlitDesc). Shipping window path is
	// untouched: with no woven texture this stays kUnityXRMirrorBlitNone.
	if (s_woven_tex_id != 0)
		next->mirrorBlitMode = kUnityXRMirrorBlitLeftEye;

	// Pump the OpenXR frame loop EVERY tick once the session is running — mirroring a
	// compliant native client (runtime test_apps/handle/cube_handle_d3d12_win). Its
	// render thread calls xrWaitFrame → xrBeginFrame → xrEndFrame every iteration while
	// sessionRunning, UNCONDITIONALLY, and gates only the actual rendering on
	// shouldRender (it still submits a 0-layer xrEndFrame when it doesn't render). That
	// continuous frame submission is what drives the runtime's session lifecycle
	// SYNCHRONIZED → VISIBLE → FOCUSED — and shouldRender only latches true once VISIBLE.
	//
	// The provider used to skip the ENTIRE pump whenever it couldn't produce a real
	// frame — a bare `return` when textures weren't wrapped yet, and (pre-#163df07)
	// again when shouldRender was false. Under the shell/IPC service the session starts
	// SYNCHRONIZED (shouldRender=false) and needs frames to climb to VISIBLE, so those
	// skips stalled the loop: the session never left SYNCHRONIZED and the tile stayed
	// black (HW round 2: xrEndFrame=1, no submits). On the app-owned overlay path this
	// was masked — the focused overlay pins the session at FOCUSED so shouldRender is
	// always true and textures are always ready. Fix: begin AND end a frame here every
	// tick regardless; only take the render path when we actually have textures AND the
	// runtime asks us to render.
	// ── DXR_AVATAR_PRESENT_HZ: present cap (the native twin's Phase-B perf knob) ──
	// Ported from lenovo-unity-avatar native-vk~/windows/main.cpp so ONE perf-ladder
	// config drives both trees. Same env name, same semantics: skip the frame
	// entirely — no xrWaitFrame, no xrBeginFrame, no xrEndFrame — so weave, the
	// zones/Local2D composite and present all drop to N Hz with the render.
	//
	// Two things had to be true for this to sit HERE, and both were measured
	// 2026-08-24 rather than assumed:
	//
	//  1. Unity's own knob cannot do it. Assets/PerfKnobs.cs sets vSyncCount=0 +
	//     Application.targetFrameRate; the [PerfKnobs] line logs and the runtime
	//     still sees ~57-60 presents/s, because an XR display provider owns pacing
	//     and targetFrameRate is ignored.
	//  2. An EMPTY xrEndFrame is not a cap. The first cut kept the pump and took the
	//     0-layer path below on skipped ticks: submits fell to exactly 1-in-3
	//     (pump 5400 : submit 1800) and presents/weaves stayed at 60.0 — the runtime
	//     presents its frame whether or not the app handed it layers. Only skipping
	//     xrEndFrame moves the runtime's rate.
	//
	// Placed AFTER the per-tick housekeeping above (xrPollEvent, zone converge, size
	// reconcile, texture wrap) — every one of which is load-bearing and must keep
	// running on a skipped tick — and BEFORE the frame pump, which is the only part
	// being dropped. Gated behind s_cap_armed so it can never interfere with the
	// SYNCHRONIZED -> VISIBLE climb the pump comment below describes: the cap starts
	// only after the session has rendered real frames for a while.
	//
	// Pacing follows the twin exactly: an exact panel-rate division on a
	// high-resolution clock, opening ~4 ms early so the following xrWaitFrame lands
	// every presented frame on the same vblank phase. A naive 1000/N ms gate beats
	// against the 16.67 ms grid and alternates skip counts — judder on top of the
	// lower rate. Sleep(1) instead of spinning, since we are no longer blocking in
	// xrWaitFrame on these ticks.
	{
		static const int s_present_every = [] {
			const char *e = getenv("DXR_AVATAR_PRESENT_HZ");
			const int v = e ? atoi(e) : 0;
			if (v < 1 || v > 240)
				return 0;
			const int panel_hz = 60; // same assumption (and TODO) as the twin's knob
			if (v >= panel_hz)
				return 1;
			const int every = (panel_hz + v / 2) / v;
			return every < 1 ? 1 : every;
		}();
		if (s_present_every > 1 && s_cap_armed) {
			static double s_period_ns = 0.0;
			static uint64_t s_last_ns = 0;
			if (s_period_ns == 0.0) {
				s_period_ns = (1e9 / 60.0) * s_present_every - 4.0e6;
				char m[192];
				snprintf(m, sizeof(m),
				         "[DisplayXR-PROV] DXR_AVATAR_PRESENT_HZ: presenting 1 frame in %d "
				         "(~%.1f Hz at 60 Hz panel); skipped ticks pump NO frame\n",
				         s_present_every, 60.0 / s_present_every);
				prov_log(m);
			}
			const uint64_t now_ns = prov_monotonic_ns();
			if (s_last_ns != 0 && (double)(now_ns - s_last_ns) < s_period_ns) {
#ifdef _WIN32
				Sleep(1);
#endif
				return kUnitySubsystemErrorCodeSuccess; // no frame begun, nothing to end
			}
			s_last_ns = now_ns;
		}
	}

	uint32_t img = 0;
	int should_render = 0;
	if (!dxr_prov_begin_frame(&img, &should_render))
		return kUnitySubsystemErrorCodeSuccess; // session not ready — no frame begun, nothing to end

	// Trace the pump's view of the loop (first frames + periodically) so a shell run
	// shows whether shouldRender ever latches true (session reached VISIBLE) or stays
	// false forever — the single fact that pins a black-tile regression here.
	{
		static unsigned s_pump_n = 0;
		int renderable = (s_textures_created && should_render);
		if (s_pump_n < 12 || (s_pump_n % 600) == 0) {
			char m[176];
			snprintf(m, sizeof(m),
			         "[DisplayXR-PROV] pump[%u]: should_render=%d textures=%d -> %s\n",
			         s_pump_n, should_render, s_textures_created ? 1 : 0,
			         renderable ? "render" : "empty-frame");
			prov_log(m);
		}
		s_pump_n++;
	}

	// Not renderable this tick (textures not wrapped yet, or shouldRender=false — e.g.
	// the session is still SYNCHRONIZED / the tile is occluded under the shell service):
	// submit a 0-layer xrEndFrame. This pairs every xrBeginFrame, releases the acquired
	// image (fatal to leak on the 1-image IPC swapchain), keeps xrWaitFrame pacing, and
	// — the point of pumping unconditionally — lets the runtime advance toward VISIBLE.
	if (!s_textures_created || !should_render) {
		dxr_prov_end_frame_empty();
		return kUnitySubsystemErrorCodeSuccess;
	}

#if defined(_WIN32)
	// (startup curtain) One real, renderable frame. The overlay was born cloaked;
	// this is what eventually uncloaks it, once the app frame intervals stop
	// lurching. Placed AFTER the empty-frame and divisor-skip returns on purpose:
	// those are not frames the user would see, and feeding them to the pacing test
	// would keep the curtain down until its timeout on every run.
	displayxr_curtain_note_frame();
#endif

	s_current_image_index = img;
	s_frame_in_flight = true;

	// Vulkan bridge ring (Android, #418 P3b): advance to this frame's slot, after the
	// copy that last read it has retired. 0 (and a no-op) with a ring of 1.
	uint32_t vk_slot = 0;
#if defined(ENABLE_VULKAN)
	const bool vk_ring = dxr_prov_get_graphics_api() == DXR_GFX_VULKAN && dxr_pvk_bridge_ring() > 1 &&
	                     s_tex_count >= dxr_pvk_bridge_ring();
	if (vk_ring) vk_slot = dxr_pvk_frame_begin();
#else
	const bool vk_ring = false;
#endif

	// Arm the DXR_AVATAR_PRESENT_HZ cap only after the session has been genuinely
	// renderable for ~2 s of panel time. Before that the pump must run every tick to
	// climb SYNCHRONIZED -> VISIBLE (see above), and a cap that started early would
	// reproduce the black-tile stall as a perf knob.
	if (!s_cap_armed) {
		if (++s_renderable_ticks >= 120) {
			s_cap_armed = true;
			prov_log("[DisplayXR-PROV] present-cap armed (session renderable)\n");
		}
	}

	uint32_t scW = 0, scH = 0, scArr = 0, scImgs = 0;
	dxr_prov_get_swapchain_info(&scW, &scH, &scArr, &scImgs);
	uint32_t rW = 0, rH = 0;
	dxr_prov_get_render_rect(&rW, &rH);
	float vpW = (scW > 0 && rW > 0) ? (float)rW / (float)scW : 1.0f;
	float vpH = (scH > 0 && rH > 0) ? (float)rH / (float)scH : 1.0f;
	if (vpW > 1.0f) vpW = 1.0f;
	if (vpH > 1.0f) vpH = 1.0f;

	if (dxr_prov_get_single_pass()) {
		// Single-Pass-Instanced: 1 render pass, 2 render params over the 2-slice
		// array (slice 0 = left, slice 1 = right). Correct on URP/HDRP.
		// D3D12 + D3D11 editor bridge: the single fixed bridge is s_tex_ids[0]. D3D11
		// zero-copy (player) and Metal zero-copy SPI (#205): Unity renders directly
		// into the acquired runtime swapchain image, so pick the texture wrapping
		// THIS frame's acquired image.
		bool rotate = (dxr_prov_get_graphics_api() == DXR_GFX_D3D11 && !dxr_prov_d3d11_bridge_active())
		              || dxr_prov_get_graphics_api() == DXR_GFX_METAL;
		UnityXRNextFrameDesc::UnityXRRenderPass &pass = next->renderPasses[0];
		pass.textureId = rotate ? s_tex_ids[s_current_image_index] : s_tex_ids[vk_ring ? vk_slot : 0];
		pass.cullingPassIndex = 0;
		pass.renderParamsCount = 2;

		for (uint32_t eye = 0; eye < 2; eye++) {
			DxrProvView v;
			dxr_prov_get_view(eye, &v);
			UnityXRNextFrameDesc::UnityXRRenderPass::UnityXRRenderParams &rp = pass.renderParams[eye];
			set_eye_pose_rig_relative(rp, v);
			rp.projection.type = kUnityXRProjectionTypeMatrix;
			dxr_prov_build_projection(v.fov, (float *)&rp.projection.data.matrix);
			rp.occlusionMeshId = 0;
			rp.textureArraySlice = (int32_t)eye;          // SPI slice
			rp.viewportRect = UnityXRRectf{0.0f, 0.0f, vpW, vpH};
		}

		// One combined culling pass (use the left eye as the culling viewpoint).
		UnityXRNextFrameDesc::UnityXRCullingPass &cull = next->cullingPasses[0];
		cull.deviceAnchorToCullingPose = pass.renderParams[0].deviceAnchorToEyePose;
		cull.projection = pass.renderParams[0].projection;
		cull.separation = 0.0f;

		next->renderPassesCount = 1;
	} else {
		// MultiPass (BiRP): 2 render passes × 1 param, each rendering one eye into
		// its OWN single-slice texture (s_tex_ids[0]=left, [1]=right). This is the
		// spec-correct MultiPass topology — textureArraySlice is SPI-only, so the
		// earlier "MultiPass into a 2-slice array" attempt produced garbage. Renders
		// opaque geometry correctly where SPI doesn't (BiRP off-center projection).
		for (uint32_t eye = 0; eye < 2; eye++) {
			DxrProvView v;
			dxr_prov_get_view(eye, &v);
			UnityXRNextFrameDesc::UnityXRRenderPass &pass = next->renderPasses[eye];
#ifdef __APPLE__
			// Metal zero-copy: rotate to THIS frame's acquired image (i*2+eye);
			// Unity renders each eye straight into the acquired slice view.
			pass.textureId = (dxr_prov_get_graphics_api() == DXR_GFX_METAL)
			                     ? s_tex_ids[s_current_image_index * 2 + eye]
			                     : s_tex_ids[eye];
#else
			pass.textureId = s_tex_ids[vk_ring ? vk_slot * 2 + eye : eye];
#endif
			pass.cullingPassIndex = eye;
			pass.renderParamsCount = 1;
			UnityXRNextFrameDesc::UnityXRRenderPass::UnityXRRenderParams &rp = pass.renderParams[0];
			set_eye_pose_rig_relative(rp, v);
			rp.projection.type = kUnityXRProjectionTypeMatrix;
			dxr_prov_build_projection(v.fov, (float *)&rp.projection.data.matrix);
			rp.occlusionMeshId = 0;
			rp.textureArraySlice = 0;                     // single-slice per eye
			rp.viewportRect = UnityXRRectf{0.0f, 0.0f, vpW, vpH};

			// Per-eye culling pass (mirrors the eye's projection).
			UnityXRNextFrameDesc::UnityXRCullingPass &cull = next->cullingPasses[eye];
			cull.deviceAnchorToCullingPose = rp.deviceAnchorToEyePose;
			cull.projection = rp.projection;
			cull.separation = 0.0f;
		}

		next->renderPassesCount = 2;
	}

	// Extra 3D zones (#166 Phase B2): append one render-pass group per zone (SPI: 1
	// pass × 2 params; MultiPass: 2 passes × 1), each rendering the full scene from
	// the zone's Kooima framing into the zone's own zone-sized texture (viewport full,
	// no sub-rect). Capped at Unity's render-pass limit.
	{
		uint32_t ez = dxr_prov_get_extra_zone_count();
		bool sp = dxr_prov_get_single_pass();
		uint32_t pi = next->renderPassesCount;
		for (uint32_t i = 0; i < ez && i < PROV_MAX_EXTRA_ZONES; i++) {
			if (!s_extra_tex_created[i]) continue;
			if (sp) {
				if (pi >= (uint32_t)kUnityXRMaxNumRenderPasses) { prov_log("[DisplayXR-PROV] zone pass cap hit (SPI)\n"); break; }
				UnityXRNextFrameDesc::UnityXRRenderPass &pass = next->renderPasses[pi];
				pass.textureId = s_extra_tex_ids[i][0];
#ifdef __APPLE__
				// Metal zero-copy: pick the texture wrapping THIS zone's acquired image.
				if (dxr_prov_get_graphics_api() == DXR_GFX_METAL)
					pass.textureId = s_extra_tex_ids_metal[i][dxr_prov_get_extra_zone_acquired_index(i)];
#endif
				pass.cullingPassIndex = pi;
				pass.renderParamsCount = 2;
				for (uint32_t eye = 0; eye < 2; eye++) {
					DxrProvView v; dxr_prov_get_extra_zone_view(i, eye, &v);
					UnityXRNextFrameDesc::UnityXRRenderPass::UnityXRRenderParams &rp = pass.renderParams[eye];
					set_eye_pose_rig_relative(rp, v);
					rp.projection.type = kUnityXRProjectionTypeMatrix;
					dxr_prov_build_projection(v.fov, (float *)&rp.projection.data.matrix);
					rp.occlusionMeshId = 0;
					rp.textureArraySlice = (int32_t)eye;
					rp.viewportRect = UnityXRRectf{0.0f, 0.0f, 1.0f, 1.0f};
				}
				UnityXRNextFrameDesc::UnityXRCullingPass &cull = next->cullingPasses[pi];
				cull.deviceAnchorToCullingPose = pass.renderParams[0].deviceAnchorToEyePose;
				cull.projection = pass.renderParams[0].projection;
				cull.separation = 0.0f;
				pi++;
			} else {
				if (pi + 1 >= (uint32_t)kUnityXRMaxNumRenderPasses) { prov_log("[DisplayXR-PROV] zone pass cap hit (MP)\n"); break; }
				for (uint32_t eye = 0; eye < 2; eye++) {
					DxrProvView v; dxr_prov_get_extra_zone_view(i, eye, &v);
					UnityXRNextFrameDesc::UnityXRRenderPass &pass = next->renderPasses[pi];
					pass.textureId = s_extra_tex_ids[i][eye];
#ifdef __APPLE__
					// Metal zero-copy: this zone's acquired image, per-eye slice view.
					if (dxr_prov_get_graphics_api() == DXR_GFX_METAL)
						pass.textureId = s_extra_tex_ids_metal[i][dxr_prov_get_extra_zone_acquired_index(i) * 2 + eye];
#endif
					pass.cullingPassIndex = pi;
					pass.renderParamsCount = 1;
					UnityXRNextFrameDesc::UnityXRRenderPass::UnityXRRenderParams &rp = pass.renderParams[0];
					set_eye_pose_rig_relative(rp, v);
					rp.projection.type = kUnityXRProjectionTypeMatrix;
					dxr_prov_build_projection(v.fov, (float *)&rp.projection.data.matrix);
					rp.occlusionMeshId = 0;
					rp.textureArraySlice = 0;
					rp.viewportRect = UnityXRRectf{0.0f, 0.0f, 1.0f, 1.0f};
					UnityXRNextFrameDesc::UnityXRCullingPass &cull = next->cullingPasses[pi];
					cull.deviceAnchorToCullingPose = rp.deviceAnchorToEyePose;
					cull.projection = rp.projection;
					cull.separation = 0.0f;
					pi++;
				}
			}
		}
		next->renderPassesCount = pi;
	}
	return kUnitySubsystemErrorCodeSuccess;
}

#ifdef _WIN32
// (#480) D3D12: refresh the TYPELESS mirror copy Unity's own blit samples from the woven
// texture. Graphics thread, after xrEndFrame. A raw CopyResource within one typeless family
// (the encoded bytes are not converted), executed on Unity's queue through
// ExecuteCommandList so Unity keeps tracking the copy's state. The woven texture is not
// tracked by Unity in this arrangement (it is no longer the wrapped one): it rests in COMMON
// on both devices and is promoted to COPY_SOURCE implicitly, decaying back afterwards.
static void prov_refresh_mirror_copy_d3d12(IUnityGraphicsD3D12v8 *v8)
{
	void *dstp = nullptr, *srcp = nullptr;
	dxr_prov_get_woven_mirror_copy_d3d12(&dstp, &srcp);
	if (!v8 || !dstp || !srcp) return;
	// The native shader blit samples the woven texture directly; while it is the live path
	// Unity's own blit is not shown, so the copy would be wasted work.
	if (s_mirror_native_seen && (s_mirror_submit_n - s_mirror_native_last) < 4) return;
	ID3D12Device *dev = v8->GetDevice();
	ID3D12Fence *fence = v8->GetFrameFence();
	if (!dev) return;
	const UINT64 done = fence ? fence->GetCompletedValue() : ~(UINT64)0;
	int slot = -1;
	for (int i = 0; i < PROV_MCOPY_RING; i++) {
		if (s_mcopy_alloc[i] && s_mcopy_fence[i] > done) continue; // still in flight
		slot = i; break;
	}
	if (slot < 0) return; // every allocator busy: keep last frame's copy
	if (!s_mcopy_alloc[slot] &&
	    FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_mcopy_alloc[slot]))))
		return;
	if (FAILED(s_mcopy_alloc[slot]->Reset())) return;
	if (!s_mcopy_list) {
		if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_mcopy_alloc[slot], nullptr,
		                                  IID_PPV_ARGS(&s_mcopy_list))))
			return;
	} else if (FAILED(s_mcopy_list->Reset(s_mcopy_alloc[slot], nullptr))) {
		return;
	}
	ID3D12Resource *dst = (ID3D12Resource *)dstp;
	ID3D12Resource *src = (ID3D12Resource *)srcp;
	s_mcopy_list->CopyResource(dst, src);
	// Hand the copy back in COMMON - the state it was created in - so a re-wrap of the
	// Unity texture (resize) starts from a state that is true.
	D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = dst; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
	s_mcopy_list->ResourceBarrier(1, &b);
	s_mcopy_list->Close();
	UnityGraphicsD3D12ResourceState st = {};
	st.resource = dst; st.expected = D3D12_RESOURCE_STATE_COPY_DEST; st.current = D3D12_RESOURCE_STATE_COMMON;
	s_mcopy_fence[slot] = v8->ExecuteCommandList(s_mcopy_list, 1, &st);
}
#endif // _WIN32

// (#480) After each submitted frame in editor texture mode: keep the D3D12 mirror copy
// fresh, and say once per session which mirror blit is actually live - the native callback
// is only a suggestion to Unity ("the rendering pipeline might not call the native blit
// function even when it is available"), and the two paths convert colour differently.
static void prov_mirror_after_submit(void)
{
	if (s_woven_tex_id == 0) return;
	s_mirror_submit_n++;
#ifdef _WIN32
	// D3D12 only, by the session's backend and not by the interface pointer (#483).
	if (dxr_prov_get_graphics_api() == DXR_GFX_D3D12 && s_ifaces)
		prov_refresh_mirror_copy_d3d12(s_ifaces->Get<IUnityGraphicsD3D12v8>());
	// (#485) While a calibration marker is requested and Unity's own blit is the live mirror
	// path: put the marker into the texture that blit will be given. Nothing otherwise.
	gvstamp_after_submit();
#endif
	if (!s_mirror_path_logged && s_mirror_submit_n >= 120) {
		s_mirror_path_logged = true;
		const bool native_live = s_mirror_native_seen && (s_mirror_submit_n - s_mirror_native_last) < 4;
		char m[256];
		snprintf(m, sizeof(m),
		         "[DisplayXR-PROV] mirror colour: blit path after %u frames = %s (#480)\n",
		         s_mirror_submit_n,
		         native_live ? "NATIVE shader blit (samples the woven texture directly)"
		                     : "UNITY blitParams (samples the texture Unity was told about)");
		prov_log(m);
	}
}

UnitySubsystemErrorCode UNITY_INTERFACE_API
GfxSubmitCurrentFrame(UnitySubsystemHandle handle, void *userData)
{
	(void)handle; (void)userData;
	// Trace whether Unity drives the submit callback at all, and whether a frame was in
	// flight to submit — the missing half of the acquire→render→release→endFrame cycle
	// (shell/IPC bring-up: acquire spins but nothing is ever released/submitted). Written
	// to %TEMP%\displayxr_prov_native.log (the provider's own log; NOT Player.log).
	{
		static unsigned s_sub_n = 0;
		if (s_sub_n < 12 || (s_sub_n % 600) == 0) {
			char m[144];
			snprintf(m, sizeof(m),
			         "[DisplayXR-PROV] submit[%u]: session_active=%d frame_in_flight=%d\n",
			         s_sub_n, s_session_active ? 1 : 0, s_frame_in_flight ? 1 : 0);
			prov_log(m);
		}
		s_sub_n++;
	}
	if (!s_session_active || !s_frame_in_flight) return kUnitySubsystemErrorCodeSuccess;
	s_frame_in_flight = false;

	// D3D11 zero-copy (#195): Unity rendered straight into the runtime swapchain image
	// on its own device — no shared bridge, no cross-device barrier. The runtime syncs
	// internally on xrReleaseSwapchainImage. Skip the D3D12-only transition entirely.
	if (dxr_prov_get_graphics_api() == DXR_GFX_D3D11) {
		dxr_prov_submit_frame(s_current_image_index);
		prov_mirror_after_submit();
		return kUnitySubsystemErrorCodeSuccess;
	}

#ifdef _WIN32
	// Cross-device handoff: Unity just rendered both eyes into the shared bridge
	// (leaving it in RENDER_TARGET on Unity's device). Ask Unity to transition it
	// to COMMON in its active command list so our SEPARATE device can read it
	// coherently across the device boundary (a D3D12 shared resource must be in
	// COMMON at a cross-device sync point). Without this the own-device copy reads
	// incoherent/empty memory → black. Pairs with the shared sync fence.
	// D3D12 ONLY (#483): Unity hands out a non-null IUnityGraphicsD3D12v8 on a device that is
	// not D3D12, and calling through it there faults - so the interface pointer is not a
	// renderer test. Gate on the backend the session was bound with.
	IUnityGraphicsD3D12v8 *v8 = (dxr_prov_get_graphics_api() == DXR_GFX_D3D12)
	                                ? s_ifaces->Get<IUnityGraphicsD3D12v8>() : nullptr;
	if (v8) {
		uint32_t bw = 0, bh = 0, ba = 0;
		if (dxr_prov_get_single_pass()) {
			void *bridge = dxr_prov_get_bridge_unity_texture(&bw, &bh, &ba);
			if (bridge)
				v8->RequestResourceState((ID3D12Resource *)bridge, D3D12_RESOURCE_STATE_COMMON);
		} else {
			// MultiPass: both per-eye bridges were rendered into this frame.
			for (uint32_t eye = 0; eye < 2; eye++) {
				void *be = dxr_prov_get_bridge_unity_texture_eye(eye, &bw, &bh);
				if (be)
					v8->RequestResourceState((ID3D12Resource *)be, D3D12_RESOURCE_STATE_COMMON);
			}
		}
		// Extra 3D zones: transition their bridges too (#166 Phase B2).
		uint32_t ez = dxr_prov_get_extra_zone_count();
		for (uint32_t i = 0; i < ez && i < PROV_MAX_EXTRA_ZONES; i++) {
			if (dxr_prov_get_single_pass()) {
				void *b = dxr_prov_get_extra_zone_bridge(i, &bw, &bh);
				if (b) v8->RequestResourceState((ID3D12Resource *)b, D3D12_RESOURCE_STATE_COMMON);
			} else {
				for (uint32_t eye = 0; eye < 2; eye++) {
					void *b = dxr_prov_get_extra_zone_bridge_eye(i, eye, &bw, &bh);
					if (b) v8->RequestResourceState((ID3D12Resource *)b, D3D12_RESOURCE_STATE_COMMON);
				}
			}
		}
	}
#endif // _WIN32

	dxr_prov_submit_frame(s_current_image_index);
	prov_mirror_after_submit();
	return kUnitySubsystemErrorCodeSuccess;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API
GfxStop(UnitySubsystemHandle handle, void *userData)
{
	(void)handle; (void)userData;
	destroy_textures();
	// The extra zones' wrappers too: their bridges are released with the session below and
	// the next session creates new ones. Kept, they stayed "created" across a restart and
	// Unity went on rendering each zone into a wrapper of the old, released bridge.
	for (uint32_t i = 0; i < PROV_MAX_EXTRA_ZONES; i++) destroy_extra_zone_texture(i);
#ifdef _WIN32
	if (s_mblit_list)  { s_mblit_list->Release();  s_mblit_list  = nullptr; }
	if (s_mblit_alloc) { s_mblit_alloc->Release(); s_mblit_alloc = nullptr; }
	{
		std::lock_guard<std::mutex> g(s_mrt_mu);
		mirror_rt_cache_drop(); // (#507)
		mirror_prewarm_drop_locked(); // (#507 prewarm)
		s_pw_live = false;
	}
	if (s_mcopy_list)  { s_mcopy_list->Release();  s_mcopy_list  = nullptr; } // (#480)
	for (int i = 0; i < PROV_MCOPY_RING; i++) {
		if (s_mcopy_alloc[i]) { s_mcopy_alloc[i]->Release(); s_mcopy_alloc[i] = nullptr; }
		s_mcopy_fence[i] = 0;
	}
	prov11_release_blit_pipeline();
	gvstamp_release(); // (#485)
#endif
	// (#480) Mirror colour diagnostics are per session.
	s_mirror_colour_logged = false;
	s_mirror_native_logged = false;
	s_mirror_path_logged = false;
	s_mirror_submit_n = 0;
	s_mirror_native_last = 0;
	s_mirror_native_seen = false;
	if (s_session_active) {
		dxr_prov_session_stop();
		s_session_active = false;
	}
	// Per-session pump state (#451): a restarted session must climb SYNCHRONIZED ->
	// VISIBLE uncapped again, and no frame of the dead session is still in flight.
	s_frame_in_flight = false;
	s_cap_armed = false;
	s_renderable_ticks = 0;
	prov_log("[DisplayXR-PROV] GfxStop\n");
	return kUnitySubsystemErrorCodeSuccess;
}

// ============================================================================
// Main-thread provider callbacks
// ============================================================================

UnitySubsystemErrorCode UNITY_INTERFACE_API
MainUpdateDisplayState(UnitySubsystemHandle handle, void *userData, UnityXRDisplayState *state)
{
	(void)handle; (void)userData;
	if (state) {
		state->focusLost = false;
		state->displayIsTransparent = false;
		state->contentProtectionEnabled = false;
		state->reprojectionMode = kUnityXRReprojectionModeNone;
		state->nativePtr = nullptr;
	}
	return kUnitySubsystemErrorCodeSuccess;
}

// Native mirror blit (maximize seam fix, gated by DISPLAYXR_PROV_NATIVE_MIRROR=1). Unity's
// default mirror blit tiles a large RT into top/bottom halves, which breaks the woven
// lenticular interlace phase at the RT midline (a seam only visible for tall maximized RTs;
// proven: the woven shared texture is phase-continuous, the on-screen present is not). Doing
// the blit ourselves — one CopyTextureRegion of the woven canvas into the whole RT — bypasses
// Unity's tiling. Falls back to blitParams if the env is unset, the interface/handles are
// missing, or the formats aren't copy-compatible (logged; would need a shader blit).
static int s_native_mirror_env = -1;

// (#459) WHY the native mirror blit does or does not draw. The calibration marker is drawn
// in that blit (where Unity does not call it, it is stamped into the texture Unity blits
// instead: #485, gvstamp_* below), and Unity decides per render pipeline whether to call it at all (the SRPs do,
// from C#: XRMirrorView calls AddGraphicsThreadMirrorViewBlit when nativeBlitAvailable; the
// header warns "the rendering pipeline might not call the native blit function even when it
// is available"). So every way out of MainBlitToMirrorViewRenderTarget records its reason
// and logs it ONCE per session, the query logs once when the blit it offered was never
// asked for, and C# reads the same state for the calibration's "marker was not drawn" line.
// The numbers are mirrored in DisplayXRGameViewCalibration.NativeMirrorReasonText.
enum {
	DXR_MB_NEVER_CALLED   = 0,  // Unity has not called the native blit (yet)
	DXR_MB_DRAWN          = 1,  // the shader blit ran
	DXR_MB_DISABLED       = 2,  // DISPLAYXR_PROV_NATIVE_MIRROR=0
	DXR_MB_NO_WOVEN_ID    = 3,  // no woven texture registered with Unity (not texture mode)
	DXR_MB_NO_RT_DESC     = 4,  // Unity passed no mirror render target descriptor
	DXR_MB_NO_RT_NATIVE   = 5,  // ...or one without a native render buffer
	DXR_MB_NO_INTERFACES  = 6,  // no IUnityInterfaces
	DXR_MB_NOT_D3D12      = 7,  // the renderer has no native blit (not D3D12 / D3D11, #483), or
	                            // Unity has no graphics interface for the renderer it reports
	DXR_MB_NO_DEVICE      = 8,  // the interface returned no device
	DXR_MB_NO_RT_RESOURCE = 9,  // TextureFromRenderBuffer(rtNative) returned null
	DXR_MB_NO_WOVEN_TEX   = 10, // the woven texture is not open on Unity's device
	DXR_MB_NO_CANVAS      = 11, // the woven canvas rect is empty
	DXR_MB_PIPELINE       = 12, // shader compile / PSO / heap creation failed
	DXR_MB_CMDLIST        = 13, // command allocator / list creation failed
	DXR_MB_NOT_WINDOWS    = 14, // this build has no native mirror blit
	DXR_MB_DRAWN_NO_MARKER = 15, // RETIRED (#485): the D3D11 blit draws the marker and reports
	                             // DXR_MB_DRAWN. The number stays reserved.
	DXR_MB_REASONS
};
static std::atomic<int>      s_mb_last{DXR_MB_NEVER_CALLED};
static std::atomic<int>      s_mb_calls{0};     // native blit callbacks this session
static std::atomic<int>      s_mb_offered{0};   // mirror queries that offered the native blit
static std::atomic<unsigned> s_mb_logged{0};    // one bit per reason already logged
static std::atomic<int>      s_mb_never_logged{0};
static std::atomic<int>      s_mb_query_logged{0};
// After this many queries that offered the native blit without one call, it is not coming:
// the editor queries once per Game view repaint, so this is a few seconds of Play.
#define DXR_MB_NEVER_CALLED_AFTER 240

static void mirror_blit_note(int reason, const char *text)
{
	s_mb_last.store(reason);
	if (reason < 0 || reason >= DXR_MB_REASONS) return;
	unsigned bit = 1u << reason;
	if (s_mb_logged.fetch_or(bit) & bit) return;
	char buf[400];
	snprintf(buf, sizeof(buf), "[DisplayXR-PROV] native mirror: BlitToMirrorViewRenderTarget %s "
	         "(reason %d, call %d of this session, %d queries offered it)\n",
	         text, reason, s_mb_calls.load(), s_mb_offered.load());
	prov_log(buf);
}

// A new session logs each reason afresh (the library outlives a Play).
static void mirror_blit_status_reset()
{
	s_mb_last.store(DXR_MB_NEVER_CALLED);
	s_mb_calls.store(0); s_mb_offered.store(0);
	s_mb_logged.store(0); s_mb_never_logged.store(0); s_mb_query_logged.store(0);
}

// The reason the native mirror blit last ended with (DXR_MB_*), with how many mirror queries
// offered it and how many times Unity called it since the session started. Main thread.
// Windows only, like the calibration that reads it (the export macro is Windows-only here).
#ifdef _WIN32
extern "C" DISPLAYXR_EXPORT int dxr_prov_get_native_mirror_status(int *offered, int *calls)
{
	if (offered) *offered = s_mb_offered.load();
	if (calls) *calls = s_mb_calls.load();
	return s_mb_last.load();
}
#endif

static bool native_mirror_enabled()
{
	// DEFAULT ON: the native shader-blit is the GameView mirror path (only engages when a woven
	// texture exists, i.e. editor docked/texture mode). Unity's own blitParams mirror produces a
	// BLACK docked Game view for URP (its blit is discarded inside URP's RenderGraph GameView
	// present) — the native draw writes straight to the presented mirror RT. Opt out with
	// DISPLAYXR_PROV_NATIVE_MIRROR=0 (restores Unity's blitParams path).
	if (s_native_mirror_env < 0) {
		const char *e = getenv("DISPLAYXR_PROV_NATIVE_MIRROR");
		s_native_mirror_env = (e && e[0] == '0') ? 0 : 1; // default ON
	}
	return s_native_mirror_env == 1;
}

// Which native mirror blit exists for the renderer Unity is running (#483). The blit is
// written per graphics API, and the API has to be read from the RENDERER ID: asking Unity for
// IUnityGraphicsD3D12v8 returns a non-null interface on a D3D11 device too, and its
// TextureFromRenderBuffer then faults (the editor crashed entering Play on URP + D3D11).
// So both the offer (nativeBlitAvailable) and the callback go through this, and anything that
// is not listed here is never offered: Unity then mirrors through blitParams.
//   D3D12 - the original shader blit.
//   D3D11 - the same shader on Unity's immediate context. Opt out with
//           DISPLAYXR_PROV_NATIVE_MIRROR_D3D11=0 (back to "not offered" on D3D11).
enum { kNativeMirrorNone = 0, kNativeMirrorD3D12 = 1, kNativeMirrorD3D11 = 2 };
static int native_mirror_backend()
{
	if (!native_mirror_enabled()) return kNativeMirrorNone;
#ifdef _WIN32
	const int renderer = displayxr_unity_get_renderer();
	if (renderer == kUnityGfxRendererD3D12) return kNativeMirrorD3D12;
	if (renderer == kUnityGfxRendererD3D11) {
		static int s_d3d11_env = -1;
		if (s_d3d11_env < 0) {
			const char *e = getenv("DISPLAYXR_PROV_NATIVE_MIRROR_D3D11");
			s_d3d11_env = (e && e[0] == '0') ? 0 : 1; // default ON
		}
		return s_d3d11_env == 1 ? kNativeMirrorD3D11 : kNativeMirrorNone;
	}
#endif
	return kNativeMirrorNone;
}

// One line, once, when a woven texture exists but no native blit is offered for it - the
// state in which the docked Game view depends on Unity's blitParams mirror (black on URP).
static void native_mirror_log_not_offered()
{
	static bool logged = false;
	if (logged) return;
	logged = true;
	const int renderer = displayxr_unity_get_renderer();
	char buf[320];
	if (renderer == kUnityGfxRendererD3D11)
		_snprintf_s(buf, sizeof(buf), _TRUNCATE,
		            "[DisplayXR-PROV] native mirror: NOT offered - renderer is Direct3D11 and "
		            "DISPLAYXR_PROV_NATIVE_MIRROR_D3D11=0; Unity's blitParams mirror is used "
		            "(a black docked Game view is expected on URP)\n");
	else
		_snprintf_s(buf, sizeof(buf), _TRUNCATE,
		            "[DisplayXR-PROV] native mirror: NOT offered - renderer id %d has no native blit "
		            "(D3D12 and D3D11 only); Unity's blitParams mirror is used "
		            "(a black docked Game view is expected on URP)\n", renderer);
	prov_log(buf);
}

#ifdef _WIN32  // native mirror blit is D3D12 / D3D11 only (stub below for the other platforms)
// Native shader blit (urp-editor-black-screen fix): sample the woven texture (BGRA, fmt 87)
// and DRAW it into the GameView mirror RT (RGBA, fmt 28) — a format-converting blit that
// CopyTextureRegion cannot do (RGBA and BGRA are different DXGI copy groups). Unity's own
// blitParams mirror path produces black for URP (its blit is issued inside URP's RenderGraph
// GameView present and gets discarded), whereas this native callback writes straight to the
// presented mirror RT — proven by the red-clear test. Pipeline is built once per RT format.
static ID3D12RootSignature  *s_blit_rs       = nullptr;
static ID3D12PipelineState  *s_blit_pso      = nullptr;
static ID3D12DescriptorHeap *s_blit_srvheap  = nullptr; // shader-visible, 1 SRV
static ID3D12DescriptorHeap *s_blit_rtvheap  = nullptr; // 1 RTV
static DXGI_FORMAT           s_blit_pso_fmt   = DXGI_FORMAT_UNKNOWN;

#include "displayxr_gvcal_shader.h"
#include "displayxr_gvcal_stamp.h" // (#485) the marker for Unity's own blitParams blit

// (#459) Game-view calibration marker. After the editor Game view's layout settles, C# asks
// this blit to draw a position-coded pattern over the woven image, into the same mirror RT
// through the same draw, so it reaches the screen exactly where the weave does; C# then reads
// 1-px strips of the screen back (displayxr_read_screen_strip) and puts the weave anchor where
// the pattern really is. The pattern is drawn only where it is read - a thin horizontal strip
// and a thin vertical strip, the woven image everywhere else - or over the whole image
// (strip < 0). The pattern, where it is drawn and its decoding are specified in
// Runtime/Provider/DisplayXRGameViewCalibration.cs; the shader is in displayxr_gvcal_shader.h
// and tests/gvcal_shader_test.cpp checks it against that definition.
// Written on the main thread, read on the graphics thread: atomics. The deadline is enforced
// HERE, so a marker left on by a domain reload or a stopped session takes itself down.
static std::atomic<int>       s_gvcal_on{0};
static std::atomic<int>       s_gvcal_strip{-1}, s_gvcal_half{0};
static std::atomic<ULONGLONG> s_gvcal_deadline{0};
static std::atomic<int>       s_gvcal_frames{0};
static std::atomic<int>       s_gvcal_w{0}, s_gvcal_h{0};
// The mirror RT the blit last drew into, marker or not (the calibration's cache checks it).
// On the blitParams path (#485) it is the woven canvas: the image Unity's own blit draws.
static std::atomic<int>       s_mirror_w{0}, s_mirror_h{0}, s_mirror_draws{0};
// (#485) Each request has a number, so a texture stamped for an earlier request is never
// taken for this one; and which draw carried the marker last (DXR_GV_PATH_*).
static std::atomic<unsigned>  s_gvcal_gen{0};
static std::atomic<int>       s_gvcal_path{DXR_GV_PATH_NONE};
static std::atomic<int>       s_gvstamp_status{DXR_GS_IDLE};
static std::atomic<int>       s_gvstamp_stamps{0}, s_gvstamp_handed{0};

// strip: < 0 = the whole image; 0 / 1 = the k-th horizontal strip and the k-th vertical strip
// only, `half` texels on each side of the row / column that is read.
extern "C" DISPLAYXR_EXPORT void dxr_prov_set_gv_calib_marker2(int enable, int max_ms, int strip, int half)
{
	if (enable) {
		if (max_ms < 1) max_ms = 1;
		if (max_ms > 2000) max_ms = 2000;
		s_gvcal_on.store(0); // not drawn while the mode changes
		s_gvcal_strip.store(strip);
		s_gvcal_half.store(half);
		s_gvcal_frames.store(0);
		s_gvcal_w.store(0); s_gvcal_h.store(0);
		s_gvcal_path.store(DXR_GV_PATH_NONE);
		s_gvstamp_status.store(DXR_GS_IDLE);
		s_gvstamp_stamps.store(0); s_gvstamp_handed.store(0);
		unsigned g = s_gvcal_gen.fetch_add(1) + 1;
		if (g == 0) s_gvcal_gen.store(1); // 0 means "no request"
		s_gvcal_deadline.store(GetTickCount64() + (ULONGLONG)max_ms);
		s_gvcal_on.store(1);
	} else {
		s_gvcal_on.store(0);
	}
}

// Is a marker requested now? The deadline is enforced here, on whichever thread asks.
static bool gvcal_requested()
{
	if (!s_gvcal_on.load()) return false;
	if (GetTickCount64() >= s_gvcal_deadline.load()) { s_gvcal_on.store(0); return false; }
	return true;
}

// (#485) Which draw carried the marker of the current request (DXR_GV_PATH_*: 0 none yet,
// 1 / 2 the native mirror blit on D3D12 / D3D11, 3 stamped into the texture Unity's own blit
// samples), with the stamp's own account: why it did or did not run (DXR_GS_*), how many
// times the texture was stamped and how many mirror queries were handed it. Main thread.
extern "C" DISPLAYXR_EXPORT int dxr_prov_get_gv_marker_path(int *stamp_status, int *stamps, int *handed)
{
	if (stamp_status) *stamp_status = s_gvstamp_status.load();
	if (stamps) *stamps = s_gvstamp_stamps.load();
	if (handed) *handed = s_gvstamp_handed.load();
	return s_gvcal_path.load();
}

// The whole-image marker (the original entry point).
extern "C" DISPLAYXR_EXPORT void dxr_prov_set_gv_calib_marker(int enable, int max_ms)
{
	dxr_prov_set_gv_calib_marker2(enable, max_ms, -1, 0);
}

// The size of the mirror RT the native blit last drew into (0 x 0: none yet). Returns the
// number of draws so far.
extern "C" DISPLAYXR_EXPORT int dxr_prov_get_gv_mirror_size(int *w, int *h)
{
	if (w) *w = s_mirror_w.load();
	if (h) *h = s_mirror_h.load();
	return s_mirror_draws.load();
}

extern "C" DISPLAYXR_EXPORT int dxr_prov_get_gv_calib_marker(int *w, int *h, int *band0, int *band1, int *band_w)
{
	int mw = s_gvcal_w.load(), mh = s_gvcal_h.load();
	if (w) *w = mw;
	if (h) *h = mh;
	if (band0) *band0 = gvcal_band0(mw);
	if (band1) *band1 = gvcal_band1(mw);
	if (band_w) *band_w = GVCAL_BAND_W;
	return s_gvcal_frames.load();
}

// Graphics thread: is the marker to be drawn into a w x h mirror RT this frame? Fills the
// shader's mk and st (displayxr_gvcal_shader.h) and counts the frame. path: which native
// blit asks (DXR_GV_PATH_NATIVE_D3D12 / _D3D11), for the calibration's log line.
static bool gvcal_marker_for_frame(int w, int h, uint32_t mk[4], uint32_t st[4], int path)
{
	mk[0] = mk[1] = mk[2] = mk[3] = 0;
	st[0] = st[1] = st[2] = st[3] = 0;
	s_mirror_w.store(w); s_mirror_h.store(h);
	s_mirror_draws.fetch_add(1);
	if (!gvcal_requested()) return false;
	if (w < GVCAL_MIN_SIDE || h < GVCAL_MIN_SIDE) return false;
	unsigned umk[4], ust[4];
	gvcal_fill_constants(w, h, s_gvcal_strip.load(), s_gvcal_half.load(), umk, ust);
	for (int i = 0; i < 4; i++) { mk[i] = umk[i]; st[i] = ust[i]; }
	s_gvcal_w.store(w); s_gvcal_h.store(h);
	s_gvcal_path.store(path);
	if (s_gvcal_frames.fetch_add(1) == 0) {
		// (#485) One line per request: a hardware run reads which draw carried the marker.
		char m[240];
		snprintf(m, sizeof(m), "[DisplayXR-PROV] gv marker: drawn by the NATIVE mirror blit (%s) into a %dx%d "
		         "mirror target, %s (request %u)\n",
		         path == DXR_GV_PATH_NATIVE_D3D11 ? "D3D11" : "D3D12", w, h,
		         umk[0] == 1 ? "whole image" : "thin strips", s_gvcal_gen.load());
		prov_log(m);
	}
	return true;
}

// The mirror blit's shader, shared by the D3D12 and the D3D11 (#483) blit: a full-target
// triangle sampling srcRect of the woven texture. One source for both (and for
// tests/gvcal_shader_test.cpp): displayxr_gvcal_shader.h, with the calibration marker (#459)
// and the decode (#480). b0 = { float4 srcRect; uint4 mk; uint4 st; uint4 fl; } =
// GVCAL_CONSTANTS 32-bit values: root constants on D3D12, a constant buffer on D3D11.
static const char *const kHLSL = kDxrMirrorBlitHLSL;
struct DxrMirrorBlitConstants { float srcRect[4]; uint32_t mk[4]; uint32_t st[4]; uint32_t fl[4]; };
static_assert(sizeof(DxrMirrorBlitConstants) == GVCAL_CONSTANTS * 4, "the shader's constant block");

// (#480) Does the native blit decode what it samples? One rule for both APIs, from the view
// the draw really stores through (displayxr_mirror_colour.h): an _SRGB view encodes on
// store, so ENCODED woven bytes are decoded in the shader first and the pair is the
// identity; any other view stores what the shader returns. Says so once per session.
static int mirror_native_blit_decode(int target_fmt, int view_fmt, const char *api)
{
	const int encoded = dxr_prov_woven_is_encoded();
	const int decode = dxr_prov_mirror_colour_fix_enabled() &&
	                   dxr_mirror_native_blit_decodes(encoded, dxr_mirror_dxgi_is_srgb(view_fmt));
	if (!s_mirror_native_logged) {
		s_mirror_native_logged = true;
		char m[320];
		snprintf(m, sizeof(m),
		         "[DisplayXR-PROV] mirror colour: native blit target dxgi_format=%d view=%d (%s) "
		         "woven holds=%s project=%s -> shader decode=%d (%s, #480)\n",
		         target_fmt, view_fmt,
		         dxr_mirror_dxgi_is_srgb(view_fmt) ? "encodes on store" : "stores raw",
		         encoded ? "ENCODED" : "LINEAR",
		         dxr_prov_get_color_space_linear() ? "Linear" : "Gamma", decode, api);
		prov_log(m);
	}
	return decode;
}

// pso / pso_fmt: the pipeline state to (re)build and the format it was built for. The native
// blit and the marker stamp (#485) each keep their own (their target formats differ); the
// root signature and the shader source are shared.
static bool prov_ensure_blit_pipeline(ID3D12Device *dev, DXGI_FORMAT rtFmt,
                                      ID3D12PipelineState **pso, DXGI_FORMAT *pso_fmt)
{
	if (*pso && *pso_fmt == rtFmt) return true;
	if (*pso) { (*pso)->Release(); *pso = nullptr; }
	if (!s_blit_srvheap) {
		D3D12_DESCRIPTOR_HEAP_DESC hd = {};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 1;
		hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_blit_srvheap)))) return false;
	}
	if (!s_blit_rtvheap) {
		D3D12_DESCRIPTOR_HEAP_DESC hd = {};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
		if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_blit_rtvheap)))) return false;
	}
	if (!s_blit_rs) {
		D3D12_DESCRIPTOR_RANGE range = {};
		range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; range.NumDescriptors = 1;
		range.BaseShaderRegister = 0; range.OffsetInDescriptorsFromTableStart = 0;
		D3D12_ROOT_PARAMETER params[2] = {};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[0].Constants.ShaderRegister = 0; params[0].Constants.Num32BitValues = GVCAL_CONSTANTS; // srcRect + mk + st (#459) + fl (#480)
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[1].DescriptorTable.NumDescriptorRanges = 1;
		params[1].DescriptorTable.pDescriptorRanges = &range;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_STATIC_SAMPLER_DESC samp = {};
		samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		samp.ShaderRegister = 0; samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rsd = {};
		rsd.NumParameters = 2; rsd.pParameters = params;
		rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &samp;
		rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
		ID3DBlob *sig = nullptr, *err = nullptr;
		if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
			if (err) err->Release(); return false; }
		HRESULT hr = dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
		                                      IID_PPV_ARGS(&s_blit_rs));
		sig->Release(); if (err) err->Release();
		if (FAILED(hr)) return false;
	}
	ID3DBlob *vs = nullptr, *ps = nullptr, *e1 = nullptr, *e2 = nullptr;
	if (FAILED(D3DCompile(kHLSL, strlen(kHLSL), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vs, &e1)) ||
	    FAILED(D3DCompile(kHLSL, strlen(kHLSL), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &ps, &e2))) {
		if (vs) vs->Release(); if (ps) ps->Release(); if (e1) e1->Release(); if (e2) e2->Release();
		prov_log("[DisplayXR-PROV] native mirror: shader compile failed\n"); return false;
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
	pd.pRootSignature = s_blit_rs;
	pd.VS.pShaderBytecode = vs->GetBufferPointer(); pd.VS.BytecodeLength = vs->GetBufferSize();
	pd.PS.pShaderBytecode = ps->GetBufferPointer(); pd.PS.BytecodeLength = ps->GetBufferSize();
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = 0xFFFFFFFFu;
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1; pd.RTVFormats[0] = rtFmt;
	pd.SampleDesc.Count = 1;
	HRESULT hr = dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(pso));
	vs->Release(); ps->Release();
	if (FAILED(hr)) { *pso = nullptr; prov_log("[DisplayXR-PROV] native mirror: PSO create failed\n"); return false; }
	*pso_fmt = rtFmt;
	prov_log(pso == &s_blit_pso ? "[DisplayXR-PROV] native mirror: shader-blit pipeline ready\n"
	                            : "[DisplayXR-PROV] gv marker: stamp pipeline ready (D3D12)\n");
	return true;
}

// Draw the woven canvas sub-rect (src pixels [cx,cy cw x ch] of a tw x th texture) into the
// full GameView mirror RT. Returns true if it recorded+executed the draw.
typedef UINT64 (UNITY_INTERFACE_API *DxrExecuteCommandListFn)(ID3D12GraphicsCommandList *, int,
                                                             UnityGraphicsD3D12ResourceState *);
static bool prov_shader_blit_woven(ID3D12Device *dev, DxrExecuteCommandListFn execute,
                                   ID3D12Resource *rt, ID3D12Resource *src,
                                   int32_t cx, int32_t cy, int32_t cw, int32_t ch,
                                   uint32_t tw, uint32_t th, int *why)
{
	*why = DXR_MB_PIPELINE;
	if (!dev || !execute || !rt || !src || tw == 0 || th == 0) return false;
	D3D12_RESOURCE_DESC rd = rt->GetDesc();
	// (#480) The view this draw stores through decides the conversion:
	//  - a typed _SRGB target encodes on store, so encoded woven bytes are decoded in the
	//    shader first (a typed target cannot be viewed as its UNORM sibling);
	//  - a typed UNORM target stores what the shader returns (unchanged from before);
	//  - a TYPELESS target is viewed as UNORM, so encoded bytes land raw - the storage of an
	//    sRGB texture IS encoded bytes. (A TYPELESS format was never a legal view format, so
	//    this arm used to fail at pipeline creation and draw nothing.)
	const DXGI_FORMAT view_fmt =
	    (DXGI_FORMAT)dxr_mirror_dxgi_view_format((int)rd.Format, dxr_prov_woven_is_encoded());
	const int decode = mirror_native_blit_decode((int)rd.Format, (int)view_fmt, "D3D12");
	if (!prov_ensure_blit_pipeline(dev, view_fmt, &s_blit_pso, &s_blit_pso_fmt)) return false;
	*why = DXR_MB_CMDLIST;
	if (!s_mblit_alloc)
		dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_mblit_alloc));
	if (!s_mblit_list && s_mblit_alloc) {
		dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_mblit_alloc, nullptr, IID_PPV_ARGS(&s_mblit_list));
		if (s_mblit_list) s_mblit_list->Close();
	}
	if (!s_mblit_alloc || !s_mblit_list) return false;

	// SRV for the woven source (BGRA).
	D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = s_blit_srvheap->GetCPUDescriptorHandleForHeapStart();
	D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = s_blit_srvheap->GetGPUDescriptorHandleForHeapStart();
	D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
	sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	sv.Format = src->GetDesc().Format; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	sv.Texture2D.MipLevels = 1;
	dev->CreateShaderResourceView(src, &sv, srvCpu);
	// RTV for the mirror RT.
	D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = s_blit_rtvheap->GetCPUDescriptorHandleForHeapStart();
	D3D12_RENDER_TARGET_VIEW_DESC rv = {}; rv.Format = view_fmt; rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	dev->CreateRenderTargetView(rt, &rv, rtvCpu);

	s_mblit_alloc->Reset();
	s_mblit_list->Reset(s_mblit_alloc, s_blit_pso);
	D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = rt; b.Transition.Subresource = 0;
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	b.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
	s_mblit_list->ResourceBarrier(1, &b);
	s_mblit_list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
	D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)rd.Width, (float)rd.Height, 0.0f, 1.0f };
	D3D12_RECT sc = { 0, 0, (LONG)rd.Width, (LONG)rd.Height };
	s_mblit_list->RSSetViewports(1, &vp);
	s_mblit_list->RSSetScissorRects(1, &sc);
	s_mblit_list->SetGraphicsRootSignature(s_blit_rs);
	ID3D12DescriptorHeap *heaps[] = { s_blit_srvheap };
	s_mblit_list->SetDescriptorHeaps(1, heaps);
	float srcRect[4] = { (float)cx / tw, (float)cy / th, (float)cw / tw, (float)ch / th };
	s_mblit_list->SetGraphicsRoot32BitConstants(0, 4, srcRect, 0);
	uint32_t gv_mk[4], gv_st[4]; // (#459) calibration marker over the woven image, while it is read
	gvcal_marker_for_frame((int)rd.Width, (int)rd.Height, gv_mk, gv_st, DXR_GV_PATH_NATIVE_D3D12);
	s_mblit_list->SetGraphicsRoot32BitConstants(0, 4, gv_mk, 4);
	s_mblit_list->SetGraphicsRoot32BitConstants(0, 4, gv_st, 8);
	uint32_t fl[4] = { (uint32_t)(decode ? 1 : 0), 0, 0, 0 }; // (#480) shader decode
	s_mblit_list->SetGraphicsRoot32BitConstants(0, 4, fl, 12);
	s_mblit_list->SetGraphicsRootDescriptorTable(1, srvGpu);
	s_mblit_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	s_mblit_list->DrawInstanced(3, 1, 0, 0);
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
	s_mblit_list->ResourceBarrier(1, &b);
	s_mblit_list->Close();
	UnityGraphicsD3D12ResourceState st = {};
	st.resource = rt; st.expected = D3D12_RESOURCE_STATE_COPY_DEST; st.current = D3D12_RESOURCE_STATE_COPY_DEST;
	execute(s_mblit_list, 1, &st);
	*why = DXR_MB_DRAWN;
	s_mirror_native_seen = true;                // (#480) the native path is the live one
	s_mirror_native_last = s_mirror_submit_n;
	static bool logged = false;
	if (!logged) { logged = true;
		prov_log("[DisplayXR-PROV] native mirror: shader-blit ACTIVE (woven BGRA -> GameView RT RGBA)\n"); }
	return true;
}

// ---------------------------------------------------------------------------------------
// D3D11 native mirror blit (#483). Same job and same shader as the D3D12 blit above, on
// Unity's immediate context (this callback runs on Unity's graphics thread, the only user of
// that context: the runtime weaves on its own device in the editor).
//
// Colour (#480): the same rule as the D3D12 blit, through the same helpers
// (dxr_mirror_dxgi_view_format + mirror_native_blit_decode). The view the draw stores through
// decides: a typed target is viewed as itself, and if that is an _SRGB format the shader
// decodes ENCODED woven bytes first (decode + encode on store = the identity); an 8-bit
// TYPELESS target (what Unity allocates on D3D11: storage 27, seen on hardware in a Gamma
// project with an RTV of 28) is viewed through its UNORM sibling when the woven bytes are
// encoded, so they land raw, and through its _SRGB sibling when they are linear. Where this
// has to fall back to Unity's own view of the target, the decode follows THAT view's format,
// so an _SRGB view in a Linear project decodes exactly as on D3D12.
// UNVERIFIED on hardware in a Linear project: the "mirror colour: native blit target" line
// logs the storage format, the view and the decision.
//
// The calibration marker (#459) is drawn here as on D3D12 (#485): the same shader, the same
// constants, laid out for this mirror target. Whether this draw lands where Unity shows the
// Game view is exactly what the marker then measures.
// ---------------------------------------------------------------------------------------
static bool prov11_ensure_blit_pipeline(ID3D11Device *dev)
{
	if (s_blit11_dev == dev && s_blit11_vs && s_blit11_ps && s_blit11_smp && s_blit11_cb && s_blit11_rs) return true;
	prov11_release_blit_pipeline();
	ID3DBlob *vs = nullptr, *ps = nullptr, *e1 = nullptr, *e2 = nullptr;
	HRESULT hv = D3DCompile(kHLSL, strlen(kHLSL), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vs, &e1);
	HRESULT hp = D3DCompile(kHLSL, strlen(kHLSL), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &ps, &e2);
	if (e1) e1->Release();
	if (e2) e2->Release();
	bool ok = SUCCEEDED(hv) && SUCCEEDED(hp) && vs && ps;
	if (ok) ok = SUCCEEDED(dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &s_blit11_vs));
	if (ok) ok = SUCCEEDED(dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &s_blit11_ps));
	if (vs) vs->Release();
	if (ps) ps->Release();
	if (ok) {
		D3D11_SAMPLER_DESC sd = {};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; // as the D3D12 static sampler
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		ok = SUCCEEDED(dev->CreateSamplerState(&sd, &s_blit11_smp));
	}
	if (ok) {
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = sizeof(DxrMirrorBlitConstants); // srcRect + mk + st (#459) + fl (#480)
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		ok = SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &s_blit11_cb));
	}
	if (ok) {
		D3D11_RASTERIZER_DESC rs = {};
		rs.FillMode = D3D11_FILL_SOLID; // as the D3D12 PSO: solid, no cull, no scissor
		rs.CullMode = D3D11_CULL_NONE;
		rs.DepthClipEnable = TRUE;
		ok = SUCCEEDED(dev->CreateRasterizerState(&rs, &s_blit11_rs));
	}
	if (!ok) {
		prov11_release_blit_pipeline();
		static bool logged = false;
		if (!logged) { logged = true;
			prov_log("[DisplayXR-PROV] native mirror: D3D11 shader-blit pipeline FAILED (compile/create)\n"); }
		return false;
	}
	s_blit11_dev = dev;
	prov_log("[DisplayXR-PROV] native mirror: D3D11 shader-blit pipeline ready\n");
	return true;
}

// The view format for a Game view target of format f. The 8-bit RGBA / BGRA families go
// through the shared colour policy (#480: UNORM for encoded woven bytes, _SRGB for linear
// ones); the other typeless families have no such choice here and take their plain member.
static DXGI_FORMAT prov11_mirror_rtv_format(DXGI_FORMAT f)
{
	f = (DXGI_FORMAT)dxr_mirror_dxgi_view_format((int)f, dxr_prov_woven_is_encoded());
	switch (f) {
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
	case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
	default:                                return f; // typed: the resource's own format
	}
}

// One draw of the mirror blit shader on Unity's immediate context: constants cb, source srv,
// into rtv through viewport vp (clear: the whole target first). Everything it touches on the
// context is saved before and put back after. Shared by the native blit (#483) and the
// marker stamp (#485).
static void prov11_draw_saved(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv, const D3D11_VIEWPORT *vp,
                             ID3D11ShaderResourceView *srv, const DxrMirrorBlitConstants *cb, bool clear)
{
	// ---- save ----
	ID3D11RenderTargetView *o_rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	ID3D11DepthStencilView *o_dsv = nullptr;
	ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, o_rtv, &o_dsv);
	UINT o_nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	D3D11_VIEWPORT o_vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	ctx->RSGetViewports(&o_nvp, o_vp);
	ID3D11RasterizerState *o_rs = nullptr; ctx->RSGetState(&o_rs);
	ID3D11BlendState *o_bs = nullptr; FLOAT o_bf[4] = {}; UINT o_sm = 0xFFFFFFFFu;
	ctx->OMGetBlendState(&o_bs, o_bf, &o_sm);
	ID3D11DepthStencilState *o_dss = nullptr; UINT o_sref = 0;
	ctx->OMGetDepthStencilState(&o_dss, &o_sref);
	D3D11_PRIMITIVE_TOPOLOGY o_topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	ctx->IAGetPrimitiveTopology(&o_topo);
	ID3D11InputLayout *o_il = nullptr; ctx->IAGetInputLayout(&o_il);
	ID3D11VertexShader   *o_vs = nullptr; ctx->VSGetShader(&o_vs, nullptr, nullptr);
	ID3D11PixelShader    *o_ps = nullptr; ctx->PSGetShader(&o_ps, nullptr, nullptr);
	ID3D11GeometryShader *o_gs = nullptr; ctx->GSGetShader(&o_gs, nullptr, nullptr);
	ID3D11HullShader     *o_hs = nullptr; ctx->HSGetShader(&o_hs, nullptr, nullptr);
	ID3D11DomainShader   *o_ds = nullptr; ctx->DSGetShader(&o_ds, nullptr, nullptr);
	ID3D11Buffer *o_vcb = nullptr; ctx->VSGetConstantBuffers(0, 1, &o_vcb);
	ID3D11Buffer *o_pcb = nullptr; ctx->PSGetConstantBuffers(0, 1, &o_pcb);
	ID3D11ShaderResourceView *o_srv = nullptr; ctx->PSGetShaderResources(0, 1, &o_srv);
	ID3D11SamplerState *o_smp = nullptr; ctx->PSGetSamplers(0, 1, &o_smp);


	// ---- draw ----
	ctx->UpdateSubresource(s_blit11_cb, 0, nullptr, cb, 0, 0);
	if (clear) { const FLOAT black[4] = { 0.0f, 0.0f, 0.0f, 0.0f }; ctx->ClearRenderTargetView(rtv, black); }
	ctx->OMSetRenderTargets(1, &rtv, nullptr);
	ctx->RSSetViewports(1, vp);
	ctx->RSSetState(s_blit11_rs);                   // solid, no cull, no scissor
	ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu); // opaque overwrite, all channels
	ctx->OMSetDepthStencilState(nullptr, 0);        // no DSV bound
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(s_blit11_vs, nullptr, 0);
	ctx->PSSetShader(s_blit11_ps, nullptr, 0);
	ctx->GSSetShader(nullptr, nullptr, 0);
	ctx->HSSetShader(nullptr, nullptr, 0);
	ctx->DSSetShader(nullptr, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 1, &s_blit11_cb);
	ctx->PSSetConstantBuffers(0, 1, &s_blit11_cb);
	ctx->PSSetShaderResources(0, 1, &srv);
	ctx->PSSetSamplers(0, 1, &s_blit11_smp);
	ctx->Draw(3, 0);

	// ---- restore ----
	ctx->PSSetSamplers(0, 1, &o_smp);
	ctx->PSSetShaderResources(0, 1, &o_srv);
	ctx->PSSetConstantBuffers(0, 1, &o_pcb);
	ctx->VSSetConstantBuffers(0, 1, &o_vcb);
	ctx->DSSetShader(o_ds, nullptr, 0);
	ctx->HSSetShader(o_hs, nullptr, 0);
	ctx->GSSetShader(o_gs, nullptr, 0);
	ctx->PSSetShader(o_ps, nullptr, 0);
	ctx->VSSetShader(o_vs, nullptr, 0);
	ctx->IASetPrimitiveTopology(o_topo);
	ctx->IASetInputLayout(o_il);
	ctx->OMSetDepthStencilState(o_dss, o_sref);
	ctx->OMSetBlendState(o_bs, o_bf, o_sm);
	ctx->RSSetState(o_rs);
	ctx->RSSetViewports(o_nvp, o_vp);
	ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, o_rtv, o_dsv);
	for (ID3D11RenderTargetView *v : o_rtv) if (v) v->Release();
	if (o_dsv) o_dsv->Release();
	if (o_rs)  o_rs->Release();
	if (o_bs)  o_bs->Release();
	if (o_dss) o_dss->Release();
	if (o_il)  o_il->Release();
	if (o_vs)  o_vs->Release();
	if (o_ps)  o_ps->Release();
	if (o_gs)  o_gs->Release();
	if (o_hs)  o_hs->Release();
	if (o_ds)  o_ds->Release();
	if (o_vcb) o_vcb->Release();
	if (o_pcb) o_pcb->Release();
	if (o_srv) o_srv->Release();
	if (o_smp) o_smp->Release();
}

// Draw the woven canvas sub-rect into the whole Game view mirror RT on Unity's D3D11 device.
// Everything this touches on the immediate context is put back before returning (Unity is
// also told to re-validate its state after each callback, see GfxStart).
static bool prov11_shader_blit_woven(IUnityGraphicsD3D11 *d11, UnityRenderBuffer rb, ID3D11Texture2D *src,
                                     int32_t cx, int32_t cy, int32_t cw, int32_t ch,
                                     uint32_t tw, uint32_t th, int *why)
{
	static bool s_fail_logged = false;
	ID3D11Device *dev = d11->GetDevice();
	ID3D11Resource *rtRes = d11->TextureFromRenderBuffer(rb); // not AddRef'd by Unity
	// (#459) The reason this ends with, for mirror_blit_note: each way out below sets it.
	*why = !dev ? DXR_MB_NO_DEVICE : !rtRes ? DXR_MB_NO_RT_RESOURCE : DXR_MB_PIPELINE;
	if (!dev || !rtRes || !src || tw == 0 || th == 0) {
		if (!s_fail_logged) { s_fail_logged = true; char m[160];
			_snprintf_s(m, sizeof(m), _TRUNCATE,
			            "[DisplayXR-PROV] native mirror: D3D11 blit skipped (dev=%d rt=%d src=%d)\n",
			            dev ? 1 : 0, rtRes ? 1 : 0, src ? 1 : 0);
			prov_log(m); }
		return false;
	}
	ID3D11Texture2D *rtTex = nullptr;
	if (FAILED(rtRes->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&rtTex)) || !rtTex) {
		if (!s_fail_logged) { s_fail_logged = true;
			prov_log("[DisplayXR-PROV] native mirror: D3D11 blit skipped (mirror RT is not a 2D texture)\n"); }
		*why = DXR_MB_NO_RT_RESOURCE;
		return false;
	}
	D3D11_TEXTURE2D_DESC rd; rtTex->GetDesc(&rd);
	D3D11_TEXTURE2D_DESC sdsc; src->GetDesc(&sdsc);

	ID3D11RenderTargetView   *rtv = nullptr;
	ID3D11ShaderResourceView *srv = nullptr;
	ID3D11DeviceContext      *ctx = nullptr;
	bool drawn = false;
	bool unity_rtv = false; // fell back to Unity's own view of the RT
	const DXGI_FORMAT rtvFmt = prov11_mirror_rtv_format(rd.Format);
	do {
		if (!prov11_ensure_blit_pipeline(dev)) break;
		D3D11_RENDER_TARGET_VIEW_DESC rv = {};
		rv.Format = rtvFmt;
		if (rd.SampleDesc.Count > 1 && rd.ArraySize == 1) {
			rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
		} else if (rd.SampleDesc.Count > 1) {
			rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
			rv.Texture2DMSArray.FirstArraySlice = 0; rv.Texture2DMSArray.ArraySize = 1;
		} else if (rd.ArraySize > 1) {
			rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			rv.Texture2DArray.MipSlice = 0;
			rv.Texture2DArray.FirstArraySlice = 0; rv.Texture2DArray.ArraySize = 1;
		} else {
			rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			rv.Texture2D.MipSlice = 0;
		}
		HRESULT hr = dev->CreateRenderTargetView(rtTex, &rv, &rtv);
		if (FAILED(hr) || !rtv) {
			// A format this cannot view (an unlisted typeless family): use Unity's own view
			// rather than leave the Game view unpainted. Its sRGB-ness is then Unity's.
			rtv = d11->RTVFromRenderBuffer(rb);
			if (!rtv) {
				if (!s_fail_logged) { s_fail_logged = true; char m[200];
					_snprintf_s(m, sizeof(m), _TRUNCATE,
					            "[DisplayXR-PROV] native mirror: D3D11 blit skipped (no RTV: RT fmt %d, "
					            "tried %d, hr=0x%08X)\n", (int)rd.Format, (int)rtvFmt, (unsigned)hr);
					prov_log(m); }
				*why = DXR_MB_NO_RT_RESOURCE;
				break;
			}
			rtv->AddRef(); // balance the Release below
			unity_rtv = true;
		}
		// (#480) Decode or not, from the view this draw REALLY stores through (ours, or
		// Unity's own after the fallback above): the same rule and the same line as D3D12.
		D3D11_RENDER_TARGET_VIEW_DESC used = {};
		rtv->GetDesc(&used);
		const int decode = mirror_native_blit_decode((int)rd.Format, (int)used.Format, "D3D11");
		if (FAILED(dev->CreateShaderResourceView(src, nullptr, &srv)) || !srv) {
			if (!s_fail_logged) { s_fail_logged = true; char m[160];
				_snprintf_s(m, sizeof(m), _TRUNCATE,
				            "[DisplayXR-PROV] native mirror: D3D11 blit skipped (no SRV on the woven "
				            "texture, fmt %d)\n", (int)sdsc.Format);
				prov_log(m); }
			break;
		}
		dev->GetImmediateContext(&ctx);
		if (!ctx) break;

		DxrMirrorBlitConstants cb = {};
		cb.srcRect[0] = (float)cx / tw; cb.srcRect[1] = (float)cy / th;
		cb.srcRect[2] = (float)cw / tw; cb.srcRect[3] = (float)ch / th;
		// (#485) The calibration marker over the woven image while it is read, as on D3D12:
		// the same shader and the same constants, laid out for this mirror target.
		gvcal_marker_for_frame((int)rd.Width, (int)rd.Height, cb.mk, cb.st, DXR_GV_PATH_NATIVE_D3D11);
		cb.fl[0] = decode ? 1u : 0u; // (#480) shader decode
		D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)rd.Width, (float)rd.Height, 0.0f, 1.0f };
		prov11_draw_saved(ctx, rtv, &vp, srv, &cb, false);
		drawn = true;
	} while (0);

	if (drawn) {
		*why = DXR_MB_DRAWN;
		s_mirror_native_seen = true;                // (#480) the native path is the live one
		s_mirror_native_last = s_mirror_submit_n;
		static bool logged = false;
		if (!logged) { logged = true; char m[320];
			_snprintf_s(m, sizeof(m), _TRUNCATE,
			            "[DisplayXR-PROV] native mirror: D3D11 shader-blit ACTIVE (woven %ux%u fmt %d -> "
			            "GameView RT %ux%u fmt %d, RTV %s fmt %d, samples %u, array %u)\n",
			            (unsigned)sdsc.Width, (unsigned)sdsc.Height, (int)sdsc.Format,
			            (unsigned)rd.Width, (unsigned)rd.Height, (int)rd.Format,
			            unity_rtv ? "UNITY'S" : "own", unity_rtv ? -1 : (int)rtvFmt,
			            (unsigned)rd.SampleDesc.Count, (unsigned)rd.ArraySize);
			prov_log(m); }
	}
	if (ctx) ctx->Release();
	if (srv) srv->Release();
	if (rtv) rtv->Release();
	rtTex->Release();
	return drawn;
}

// ---------------------------------------------------------------------------------------
// (#485) The calibration marker for Unity's OWN mirror blit (blitParams): the Built-in
// pipeline, which is offered the native blit above and never calls it. The contract, the
// decision and the reasons are in displayxr_gvcal_stamp.h; this is the part that owns
// devices.
//
// While a marker is requested (gvcal_requested) and the native blit is not the live mirror
// path: gvstamp_ensure_texture (frame start) makes a texture the size and declaration of the
// one Unity was told about and wraps it as a second Unity texture; gvstamp_after_submit
// (after xrEndFrame, where the #480 mirror copy runs, with the same ordering against the
// runtime's weave) draws the woven canvas into it with the marker; and the mirror query
// (gvstamp_query_tex_id) names it in blitParams for as long as the request lasts.
// With no marker requested none of this draws, copies or allocates: the only standing cost
// is the texture itself, once a first calibration made it, until the mirror textures are
// wrapped again (destroy_textures) or the session stops.
//
// ASSUMED, and logged so one run shows it (the "gv marker:" lines):
//  - Unity takes a different srcTexId from one mirror query to the next (it queries every
//    frame on this path: the "offered N times, called 0 times" count).
//  - Unity's blit treats this texture exactly as the woven one (same declaration, same
//    srcRect / destRect), so whatever it does to the image it does to the marker.
//  - D3D12: the woven texture can be sampled from Unity's queue without a declared state, as
//    the native blit above does (PIXEL_SHADER_RESOURCE after Unity's own blit of it, or
//    COMMON, which promotes).
// ---------------------------------------------------------------------------------------
static ID3D11Texture2D           *s_gvstamp_tex11 = nullptr;
static ID3D11RenderTargetView    *s_gvstamp_rtv11 = nullptr;
static ID3D12Resource            *s_gvstamp_tex12 = nullptr;
static void                      *s_gvstamp_for = nullptr;   // the woven texture it was made for (identity only)
static uint32_t                   s_gvstamp_tw = 0, s_gvstamp_th = 0;
static bool                       s_gvstamp_srgb = false;
static bool                       s_gvstamp_tex_failed = false; // not retried every frame of a session
static ID3D12PipelineState       *s_gvstamp_pso = nullptr;
static DXGI_FORMAT                s_gvstamp_pso_fmt = DXGI_FORMAT_UNKNOWN;
static ID3D12DescriptorHeap      *s_gvstamp_srvheap = nullptr, *s_gvstamp_rtvheap = nullptr;
#define GVSTAMP_RING 4
static ID3D12CommandAllocator    *s_gvstamp_alloc[GVSTAMP_RING] = {};
static UINT64                     s_gvstamp_alloc_fence[GVSTAMP_RING] = {};
static ID3D12GraphicsCommandList *s_gvstamp_list = nullptr;
static UINT64                     s_gvstamp_last_fence = 0;
// The request the texture holds the marker of, and the canvas it was stamped for.
static std::atomic<unsigned>      s_gvstamp_gen{0};
static std::atomic<int>           s_gvstamp_cx{0}, s_gvstamp_cy{0}, s_gvstamp_cw{0}, s_gvstamp_ch{0};
static std::atomic<unsigned>      s_gvstamp_note_logged{0};  // one bit per reason logged this session
static unsigned                   s_gvstamp_stamp_logged_gen = 0, s_gvstamp_hand_logged_gen = 0;

// DISPLAYXR_PROV_GV_CALIB_STAMP=0: no marker for Unity's own blit (the calibration then falls
// back to the computed placement there, as before #485). Read once.
static bool gvstamp_enabled()
{
	static int s_env = -1;
	if (s_env < 0) {
		const char *e = getenv("DISPLAYXR_PROV_GV_CALIB_STAMP");
		s_env = (e && e[0] == '0') ? 0 : 1; // default ON
	}
	return s_env == 1;
}

// The graphics API the stamp draws with, from the RENDERER ID (#483), whatever the native
// mirror switches say: with DISPLAYXR_PROV_NATIVE_MIRROR=0 Unity's own blit is the path.
static int gvstamp_backend()
{
	const int renderer = displayxr_unity_get_renderer();
	if (renderer == kUnityGfxRendererD3D12) return kNativeMirrorD3D12;
	if (renderer == kUnityGfxRendererD3D11) return kNativeMirrorD3D11;
	return kNativeMirrorNone;
}

// Why the stamp did not run, for C# (dxr_prov_get_gv_marker_path) and, once per session and
// reason, for the log.
static void gvstamp_note(int status)
{
	s_gvstamp_status.store(status);
	if (status <= DXR_GS_STAMPED || status >= DXR_GS_REASONS) return;
	const unsigned bit = 1u << status;
	if (s_gvstamp_note_logged.fetch_or(bit) & bit) return;
	const char *t =
	    status == DXR_GS_DISABLED      ? "DISPLAYXR_PROV_GV_CALIB_STAMP=0" :
	    status == DXR_GS_NATIVE_LIVE   ? "not needed: Unity calls the native mirror blit, which draws the marker" :
	    status == DXR_GS_NO_BACKEND    ? "the renderer is neither Direct3D11 nor Direct3D12" :
	    status == DXR_GS_NO_INTERFACE  ? "Unity gave no graphics interface or device for this renderer (D3D12 needs IUnityGraphicsD3D12v8)" :
	    status == DXR_GS_NO_WOVEN      ? "no woven texture is open on Unity's device and registered with Unity" :
	    status == DXR_GS_CANVAS        ? "the woven canvas is empty, under 128 px, or not inside its texture" :
	    status == DXR_GS_TEXTURE       ? "the marker texture could not be created (see the line above)" :
	    status == DXR_GS_UNITY_TEXTURE ? "Unity refused the marker texture (CreateTexture failed)" :
	    status == DXR_GS_PIPELINE      ? "the shader, pipeline state or a view could not be created" :
	    status == DXR_GS_CMDLIST       ? "no command allocator was free, or the command list could not be made" :
	                                     "the session has only just started (which mirror path is live is not known yet)";
	int32_t cx = 0, cy = 0, cw = 0, ch = 0; uint32_t tw = 0, th = 0;
	dxr_prov_get_woven_canvas(&cx, &cy, &cw, &ch, &tw, &th);
	char m[420];
	snprintf(m, sizeof(m), "[DisplayXR-PROV] gv marker: NOT stamped - %s (status %d, request %u, renderer id %d, "
	         "canvas (%d,%d %dx%d) of %ux%u, %u frames submitted, native blit calls %d)\n",
	         t, status, s_gvcal_gen.load(), displayxr_unity_get_renderer(), cx, cy, cw, ch, tw, th,
	         s_mirror_submit_n, s_mb_calls.load());
	prov_log(m);
}

// May the marker be stamped now (DXR_GS_STAMPED), or why not? Graphics thread.
static int gvstamp_wanted(int32_t *cx, int32_t *cy, int32_t *cw, int32_t *ch, uint32_t *tw, uint32_t *th)
{
	*cx = *cy = *cw = *ch = 0; *tw = *th = 0;
	dxr_prov_get_woven_canvas(cx, cy, cw, ch, tw, th);
	return dxr_gvstamp_decide(gvstamp_enabled() ? 1 : 0,
	                          dxr_gvstamp_native_live(s_mirror_native_seen ? 1 : 0, s_mirror_submit_n, s_mirror_native_last),
	                          s_mirror_submit_n, gvstamp_backend() != kNativeMirrorNone ? 1 : 0,
	                          s_woven_tex_id != 0 ? 1 : 0, *cx, *cy, *cw, *ch, *tw, *th);
}

// D3D12: do not release a texture a stamp may still be drawing into. Bounded.
static void gvstamp_wait_d3d12(void)
{
	if (s_gvstamp_last_fence == 0 || !s_ifaces || displayxr_unity_get_renderer() != kUnityGfxRendererD3D12) return;
	IUnityGraphicsD3D12v8 *v8 = s_ifaces->Get<IUnityGraphicsD3D12v8>();
	ID3D12Fence *f = v8 ? v8->GetFrameFence() : nullptr;
	for (int i = 0; f && i < 50 && f->GetCompletedValue() < s_gvstamp_last_fence; i++) Sleep(1);
	s_gvstamp_last_fence = 0;
}

static void gvstamp_drop_texture(void)
{
	s_gvstamp_gen.store(0); // nothing stamped: the query hands nothing out
	if (uint32_t id = s_gvstamp_tex_id.exchange(0))
		if (s_display && s_handle) s_display->DestroyTexture(s_handle, id);
	if (s_gvstamp_rtv11) { s_gvstamp_rtv11->Release(); s_gvstamp_rtv11 = nullptr; }
	if (s_gvstamp_tex11) { s_gvstamp_tex11->Release(); s_gvstamp_tex11 = nullptr; }
	if (s_gvstamp_tex12) { gvstamp_wait_d3d12(); s_gvstamp_tex12->Release(); s_gvstamp_tex12 = nullptr; }
	s_gvstamp_for = nullptr; s_gvstamp_tw = s_gvstamp_th = 0;
}

static void gvstamp_release(void)
{
	gvstamp_drop_texture();
	if (s_gvstamp_list) { s_gvstamp_list->Release(); s_gvstamp_list = nullptr; }
	for (int i = 0; i < GVSTAMP_RING; i++) {
		if (s_gvstamp_alloc[i]) { s_gvstamp_alloc[i]->Release(); s_gvstamp_alloc[i] = nullptr; }
		s_gvstamp_alloc_fence[i] = 0;
	}
	if (s_gvstamp_pso)     { s_gvstamp_pso->Release();     s_gvstamp_pso = nullptr; }
	if (s_gvstamp_srvheap) { s_gvstamp_srvheap->Release(); s_gvstamp_srvheap = nullptr; }
	if (s_gvstamp_rtvheap) { s_gvstamp_rtvheap->Release(); s_gvstamp_rtvheap = nullptr; }
	s_gvstamp_pso_fmt = DXGI_FORMAT_UNKNOWN;
	s_gvstamp_tex_failed = false;
	s_gvstamp_note_logged.store(0); // a new session says everything afresh
	s_gvstamp_stamp_logged_gen = 0; s_gvstamp_hand_logged_gen = 0;
	s_gvstamp_status.store(DXR_GS_IDLE);
}

// Frame start, graphics thread (where the other Unity textures are wrapped). Only while a
// marker is requested and the stamp is the path: make the marker texture for the woven
// texture as it is now, and wrap it for Unity declared exactly as the woven mirror source.
static void gvstamp_ensure_texture(void)
{
	if (!gvcal_requested() || !s_display || !s_handle || !s_ifaces) return;
	int32_t cx, cy, cw, ch; uint32_t tw, th;
	if (gvstamp_wanted(&cx, &cy, &cw, &ch, &tw, &th) != DXR_GS_STAMPED) return; // gvstamp_after_submit says why
	uint32_t ww = 0, wh = 0;
	void *woven = dxr_prov_get_woven_unity_texture(&ww, &wh);
	if (!woven || ww == 0 || wh == 0) return;
	const bool srgb = s_woven_tex_srgb;
	const bool fits = (s_gvstamp_tex11 || s_gvstamp_tex12) && s_gvstamp_for == woven &&
	                  s_gvstamp_tw == ww && s_gvstamp_th == wh && s_gvstamp_srgb == srgb;
	if (fits && s_gvstamp_tex_id.load() != 0) return;
	if (s_gvstamp_tex_failed) return;
	const int backend = gvstamp_backend();
	// Unity samples a texture declared sRGB through an _SRGB view, which a typed UNORM
	// texture cannot carry: TYPELESS there, as the #480 copy; plain UNORM otherwise, as the
	// woven texture. The stamp always stores through a UNORM view, so the bytes land raw.
	const DXGI_FORMAT tex_fmt = srgb ? DXGI_FORMAT_B8G8R8A8_TYPELESS : DXGI_FORMAT_B8G8R8A8_UNORM;
	if (!fits) {
		gvstamp_drop_texture();
		HRESULT hr = E_FAIL; int woven_fmt = 0;
		if (backend == kNativeMirrorD3D11) {
			IUnityGraphicsD3D11 *d11 = s_ifaces->Get<IUnityGraphicsD3D11>();
			ID3D11Device *dev = d11 ? d11->GetDevice() : nullptr;
			if (!dev) { gvstamp_note(DXR_GS_NO_INTERFACE); return; }
			D3D11_TEXTURE2D_DESC td = {};
			((ID3D11Texture2D *)woven)->GetDesc(&td);
			woven_fmt = (int)td.Format;
			td.Format = tex_fmt;
			td.MipLevels = 1; td.ArraySize = 1; td.SampleDesc.Count = 1; td.SampleDesc.Quality = 0;
			td.Usage = D3D11_USAGE_DEFAULT; td.CPUAccessFlags = 0;
			td.MiscFlags = 0; // a plain Unity-device texture: nothing else opens it
			td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			hr = (woven_fmt == (int)DXGI_FORMAT_B8G8R8A8_UNORM) ? dev->CreateTexture2D(&td, nullptr, &s_gvstamp_tex11)
			                                                    : E_INVALIDARG;
			if (SUCCEEDED(hr) && s_gvstamp_tex11) {
				D3D11_RENDER_TARGET_VIEW_DESC rv = {};
				rv.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
				hr = dev->CreateRenderTargetView(s_gvstamp_tex11, &rv, &s_gvstamp_rtv11);
			}
			if (FAILED(hr) || !s_gvstamp_tex11 || !s_gvstamp_rtv11) {
				if (s_gvstamp_rtv11) { s_gvstamp_rtv11->Release(); s_gvstamp_rtv11 = nullptr; }
				if (s_gvstamp_tex11) { s_gvstamp_tex11->Release(); s_gvstamp_tex11 = nullptr; }
			}
		} else {
			IUnityGraphicsD3D12v8 *v8 = s_ifaces->Get<IUnityGraphicsD3D12v8>();
			ID3D12Device *dev = v8 ? v8->GetDevice() : nullptr;
			if (!dev) { gvstamp_note(DXR_GS_NO_INTERFACE); return; }
			D3D12_RESOURCE_DESC rd = ((ID3D12Resource *)woven)->GetDesc();
			woven_fmt = (int)rd.Format;
			rd.Format = tex_fmt;
			rd.MipLevels = 1; rd.DepthOrArraySize = 1; rd.SampleDesc.Count = 1; rd.SampleDesc.Quality = 0;
			rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
			D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
			hr = (woven_fmt == (int)DXGI_FORMAT_B8G8R8A8_UNORM)
			         ? dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
			                                        nullptr, IID_PPV_ARGS(&s_gvstamp_tex12))
			         : E_INVALIDARG;
			if (FAILED(hr)) s_gvstamp_tex12 = nullptr;
		}
		if (!s_gvstamp_tex11 && !s_gvstamp_tex12) {
			s_gvstamp_tex_failed = true;
			char m[260];
			snprintf(m, sizeof(m), "[DisplayXR-PROV] gv marker: marker texture %ux%u could not be created (%s, woven "
			         "format %d, wanted format %d, hr=0x%08lX)\n", ww, wh,
			         backend == kNativeMirrorD3D11 ? "D3D11" : "D3D12", woven_fmt, (int)tex_fmt, (unsigned long)hr);
			prov_log(m);
			gvstamp_note(DXR_GS_TEXTURE);
			return;
		}
		s_gvstamp_for = woven; s_gvstamp_tw = ww; s_gvstamp_th = wh; s_gvstamp_srgb = srgb;
	}
	// Declared as create_woven_mirror_texture_if_ready declares the mirror source.
	UnityXRRenderTextureDesc desc; memset(&desc, 0, sizeof(desc));
	desc.colorFormat = kUnityXRRenderTextureFormatBGRA32;
	desc.color.nativePtr = s_gvstamp_tex11 ? (void *)s_gvstamp_tex11 : (void *)s_gvstamp_tex12;
	desc.depthFormat = kUnityXRDepthTextureFormatNone;
	desc.depth.nativePtr = (void *)(uintptr_t)kUnityXRRenderTextureIdDontCare;
	desc.width = ww;
	desc.height = wh;
	desc.textureArrayLength = 1;
	desc.flags = kUnityXRRenderTextureFlagsUVDirectionTopToBottom;
	if (srgb) desc.flags |= kUnityXRRenderTextureFlagsSRGB;
	UnityXRRenderTextureId id = 0;
	if (s_display->CreateTexture(s_handle, &desc, &id) != kUnitySubsystemErrorCodeSuccess || id == 0) {
		s_gvstamp_tex_failed = true;
		gvstamp_note(DXR_GS_UNITY_TEXTURE);
		return;
	}
	s_gvstamp_gen.store(0);
	s_gvstamp_tex_id.store((uint32_t)id);
	char m[300];
	snprintf(m, sizeof(m), "[DisplayXR-PROV] gv marker: marker texture %ux%u %s (%s, format %d, declared BGRA32 srgb=%d "
	         "as the mirror source id %u) -> Unity texture id %u\n", ww, wh, fits ? "wrapped again" : "created",
	         backend == kNativeMirrorD3D11 ? "D3D11" : "D3D12", (int)tex_fmt, srgb ? 1 : 0,
	         (unsigned)s_woven_tex_id, (unsigned)id);
	prov_log(m);
}

static bool gvstamp_draw_d3d11(const DxrMirrorBlitConstants *cb, int32_t cx, int32_t cy, int32_t cw, int32_t ch, int *why)
{
	*why = DXR_GS_NO_INTERFACE;
	IUnityGraphicsD3D11 *d11 = s_ifaces->Get<IUnityGraphicsD3D11>();
	ID3D11Device *dev = d11 ? d11->GetDevice() : nullptr;
	if (!dev) return false;
	*why = DXR_GS_NO_WOVEN;
	uint32_t ww = 0, wh = 0;
	ID3D11Texture2D *src = (ID3D11Texture2D *)dxr_prov_get_woven_unity_texture(&ww, &wh);
	if (!src || (void *)src != s_gvstamp_for || !s_gvstamp_tex11 || !s_gvstamp_rtv11) return false;
	*why = DXR_GS_PIPELINE;
	if (!prov11_ensure_blit_pipeline(dev)) return false;
	ID3D11ShaderResourceView *srv = nullptr;
	if (FAILED(dev->CreateShaderResourceView(src, nullptr, &srv)) || !srv) return false;
	ID3D11DeviceContext *ctx = nullptr;
	dev->GetImmediateContext(&ctx);
	if (!ctx) { srv->Release(); return false; }
	// As the #480 copy: this frame's weave must have left the runtime's own context before
	// Unity's context reads the woven texture.
	dxr_prov_flush_own_d3d11();
	D3D11_VIEWPORT vp = { (float)cx, (float)cy, (float)cw, (float)ch, 0.0f, 1.0f };
	prov11_draw_saved(ctx, s_gvstamp_rtv11, &vp, srv, cb, true);
	ctx->Release();
	srv->Release();
	return true;
}

static bool gvstamp_draw_d3d12(const DxrMirrorBlitConstants *cb, int32_t cx, int32_t cy, int32_t cw, int32_t ch, int *why)
{
	*why = DXR_GS_NO_INTERFACE;
	IUnityGraphicsD3D12v8 *v8 = s_ifaces->Get<IUnityGraphicsD3D12v8>();
	ID3D12Device *dev = v8 ? v8->GetDevice() : nullptr;
	if (!dev) return false;
	*why = DXR_GS_NO_WOVEN;
	uint32_t ww = 0, wh = 0;
	ID3D12Resource *src = (ID3D12Resource *)dxr_prov_get_woven_unity_texture(&ww, &wh);
	if (!src || (void *)src != s_gvstamp_for || !s_gvstamp_tex12) return false;
	*why = DXR_GS_PIPELINE;
	if (!prov_ensure_blit_pipeline(dev, DXGI_FORMAT_B8G8R8A8_UNORM, &s_gvstamp_pso, &s_gvstamp_pso_fmt)) return false;
	if (!s_gvstamp_srvheap) {
		D3D12_DESCRIPTOR_HEAP_DESC hd = {};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 1;
		hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_gvstamp_srvheap)))) { s_gvstamp_srvheap = nullptr; return false; }
	}
	if (!s_gvstamp_rtvheap) {
		D3D12_DESCRIPTOR_HEAP_DESC hd = {};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
		if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_gvstamp_rtvheap)))) { s_gvstamp_rtvheap = nullptr; return false; }
	}
	// An allocator is reused only once the frame that used it has completed (as the #480 copy).
	*why = DXR_GS_CMDLIST;
	ID3D12Fence *fence = v8->GetFrameFence();
	const UINT64 done = fence ? fence->GetCompletedValue() : ~(UINT64)0;
	int slot = -1;
	for (int i = 0; i < GVSTAMP_RING; i++) {
		if (s_gvstamp_alloc[i] && s_gvstamp_alloc_fence[i] > done) continue; // still in flight
		slot = i; break;
	}
	if (slot < 0) return false;
	if (!s_gvstamp_alloc[slot] &&
	    FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_gvstamp_alloc[slot])))) {
		s_gvstamp_alloc[slot] = nullptr;
		return false;
	}
	if (FAILED(s_gvstamp_alloc[slot]->Reset())) return false;
	if (!s_gvstamp_list) {
		if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_gvstamp_alloc[slot], s_gvstamp_pso,
		                                  IID_PPV_ARGS(&s_gvstamp_list)))) { s_gvstamp_list = nullptr; return false; }
	} else if (FAILED(s_gvstamp_list->Reset(s_gvstamp_alloc[slot], s_gvstamp_pso))) {
		return false;
	}

	D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = s_gvstamp_srvheap->GetCPUDescriptorHandleForHeapStart();
	D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = s_gvstamp_srvheap->GetGPUDescriptorHandleForHeapStart();
	D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
	sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	sv.Format = src->GetDesc().Format; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	sv.Texture2D.MipLevels = 1;
	dev->CreateShaderResourceView(src, &sv, srvCpu);
	D3D12_CPU_DESCRIPTOR_HANDLE rtvCpu = s_gvstamp_rtvheap->GetCPUDescriptorHandleForHeapStart();
	D3D12_RENDER_TARGET_VIEW_DESC rv = {};
	rv.Format = DXGI_FORMAT_B8G8R8A8_UNORM; rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	dev->CreateRenderTargetView(s_gvstamp_tex12, &rv, rtvCpu);

	// Unity hands the marker texture over in RENDER_TARGET (declared below) and gets it back
	// in COMMON, the state it was created in.
	s_gvstamp_list->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
	const FLOAT black[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	s_gvstamp_list->ClearRenderTargetView(rtvCpu, black, 0, nullptr);
	D3D12_VIEWPORT vp = { (float)cx, (float)cy, (float)cw, (float)ch, 0.0f, 1.0f };
	D3D12_RECT sc = { (LONG)cx, (LONG)cy, (LONG)(cx + cw), (LONG)(cy + ch) };
	s_gvstamp_list->RSSetViewports(1, &vp);
	s_gvstamp_list->RSSetScissorRects(1, &sc);
	s_gvstamp_list->SetGraphicsRootSignature(s_blit_rs);
	ID3D12DescriptorHeap *heaps[] = { s_gvstamp_srvheap };
	s_gvstamp_list->SetDescriptorHeaps(1, heaps);
	s_gvstamp_list->SetGraphicsRoot32BitConstants(0, GVCAL_CONSTANTS, cb, 0);
	s_gvstamp_list->SetGraphicsRootDescriptorTable(1, srvGpu);
	s_gvstamp_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	s_gvstamp_list->DrawInstanced(3, 1, 0, 0);
	D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = s_gvstamp_tex12; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
	s_gvstamp_list->ResourceBarrier(1, &b);
	s_gvstamp_list->Close();
	UnityGraphicsD3D12ResourceState st = {};
	st.resource = s_gvstamp_tex12; st.expected = D3D12_RESOURCE_STATE_RENDER_TARGET; st.current = D3D12_RESOURCE_STATE_COMMON;
	s_gvstamp_alloc_fence[slot] = v8->ExecuteCommandList(s_gvstamp_list, 1, &st);
	s_gvstamp_last_fence = s_gvstamp_alloc_fence[slot];
	return true;
}

// After xrEndFrame, graphics thread. Without a requested marker this only notes the size of
// the image Unity's own blit draws (the calibration's cache compares it); it draws nothing.
static void gvstamp_after_submit(void)
{
	if (!gvstamp_enabled()) {
		if (gvcal_requested()) gvstamp_note(DXR_GS_DISABLED);
		return;
	}
	int32_t cx, cy, cw, ch; uint32_t tw, th;
	const int want = gvstamp_wanted(&cx, &cy, &cw, &ch, &tw, &th);
	if (want == DXR_GS_STAMPED) {
		// Unity's own blit is the live mirror path: the image it draws is the canvas.
		s_mirror_w.store(cw); s_mirror_h.store(ch);
		s_mirror_draws.fetch_add(1);
	}
	if (!gvcal_requested()) return;
	if (want != DXR_GS_STAMPED) { gvstamp_note(want); return; }
	if (s_gvstamp_tex_id.load() == 0) return; // made at the next frame start, or failed (noted there)

	const unsigned gen = s_gvcal_gen.load();
	const int strip = s_gvcal_strip.load(), half = s_gvcal_half.load();
	DxrMirrorBlitConstants cb = {};
	dxr_gvstamp_fill_constants(cx, cy, cw, ch, tw, th, strip, half, cb.srcRect, cb.mk, cb.st, cb.fl);
	const int backend = gvstamp_backend();
	int why = DXR_GS_PIPELINE;
	const bool ok = backend == kNativeMirrorD3D11 ? gvstamp_draw_d3d11(&cb, cx, cy, cw, ch, &why)
	                                              : gvstamp_draw_d3d12(&cb, cx, cy, cw, ch, &why);
	if (!ok) { gvstamp_note(why); return; }
	s_gvstamp_cx.store(cx); s_gvstamp_cy.store(cy); s_gvstamp_cw.store(cw); s_gvstamp_ch.store(ch);
	s_gvstamp_gen.store(gen); // from now on the mirror query names this texture for request `gen`
	s_gvstamp_status.store(DXR_GS_STAMPED);
	s_gvstamp_stamps.fetch_add(1);
	if (s_gvstamp_stamp_logged_gen != gen) {
		s_gvstamp_stamp_logged_gen = gen;
		char m[400];
		snprintf(m, sizeof(m), "[DisplayXR-PROV] gv marker: STAMPED into the texture Unity's own blit samples (%s, "
		         "request %u, %s, canvas (%d,%d %dx%d) of %ux%u, bands at %u and %u, strip row %u column %u, "
		         "declared srgb=%d, woven wrapped by Unity=%d)\n",
		         backend == kNativeMirrorD3D11 ? "D3D11" : "D3D12", gen, cb.mk[0] == 1 ? "whole image" : "thin strips",
		         cx, cy, cw, ch, tw, th, cb.mk[1], cb.mk[2], cb.st[0], cb.st[2],
		         s_gvstamp_srgb ? 1 : 0, s_woven_tex_srgb ? 0 : 1);
		prov_log(m);
	}
}

// The mirror query, main thread: the texture to name in blitParams instead of the woven one
// for the canvas the query is about to describe, or 0. Counts as a marker frame: this is the
// moment the marker is on its way to the screen on this path.
static UnityXRRenderTextureId gvstamp_query_tex_id(int32_t cx, int32_t cy, int32_t cw, int32_t ch)
{
	const uint32_t id = s_gvstamp_tex_id.load();
	if (id == 0) return 0;
	const unsigned gen = s_gvcal_gen.load();
	if (!dxr_gvstamp_hand_out(gvcal_requested() ? 1 : 0, gen, s_gvstamp_gen.load(), 1, cx, cy, cw, ch,
	                          s_gvstamp_cx.load(), s_gvstamp_cy.load(), s_gvstamp_cw.load(), s_gvstamp_ch.load()))
		return 0;
	s_gvcal_w.store(cw); s_gvcal_h.store(ch);
	s_gvcal_path.store(DXR_GV_PATH_STAMP);
	s_gvcal_frames.fetch_add(1);
	const int handed = s_gvstamp_handed.fetch_add(1) + 1;
	if (s_gvstamp_hand_logged_gen != gen) {
		s_gvstamp_hand_logged_gen = gen;
		char m[320];
		snprintf(m, sizeof(m), "[DisplayXR-PROV] gv marker: HANDED to Unity's mirror blit (blitParams srcTexId %u "
		         "instead of %u, request %u, marker laid out for a %dx%d image at texel (%d,%d), after %d stamps, "
		         "hand-out %d)\n", (unsigned)id, (unsigned)s_woven_tex_id, gen, cw, ch, cx, cy,
		         s_gvstamp_stamps.load(), handed);
		prov_log(m);
	}
	return (UnityXRRenderTextureId)id;
}

// (#507) The mirror target's resource: from the cache while the render buffer and its size are
// unchanged and Unity still holds the resource, otherwise resolved again (see s_mrt_res).
template <typename Iface>
static ID3D12Resource *mirror_rt_resource(Iface *gfx, const UnityXRMirrorViewRenderTargetDescriptor *d)
{
	if (!mirror_rt_cache_enabled()) return gfx->TextureFromRenderBuffer(d->rtNative);
	// Under the lock: refcount probes and pointer moves only. No Unity call and no logging
	// while it is held (the render thread takes it in on_mirror_prewarm_event).
	char note[360]; note[0] = 0;
	ID3D12Resource *adopted = nullptr;
	{
		std::lock_guard<std::mutex> g(s_mrt_mu);
		if (s_mrt_res && s_mrt_rb == (void *)d->rtNative &&
		    s_mrt_w == d->rtScaledWidth && s_mrt_h == d->rtScaledHeight) {
			// AddRef returns the count with the probe's own reference: ours + the probe + Unity's.
			// 2 means Unity has let the resource go (resized or recreated at the same size).
			const ULONG refs = s_mrt_res->AddRef();
			s_mrt_res->Release();
			if (refs > 2) return s_mrt_res;
		}
		mirror_rt_cache_drop();
		// (#507 prewarm) The render thread may have resolved this very target already.
		if (mirror_prewarm_enabled() && s_pw_requested.load()) {
			const char *why = nullptr;
			if (!s_pw_res) why = "none";
			else if (s_pw_rb != (void *)d->rtNative) why = "ptr";
			else if (s_pw_w != d->rtScaledWidth || s_pw_h != d->rtScaledHeight) why = "size";
			else {
				const ULONG refs = s_pw_res->AddRef(); // the slot's + the probe + Unity's
				s_pw_res->Release();
				if (refs <= 2) why = "released";
			}
			if (!why) {
				adopted = s_pw_res; // the slot's reference moves to the cache
				s_mrt_res = s_pw_res;
				s_mrt_rb = (void *)d->rtNative;
				s_mrt_w = d->rtScaledWidth;
				s_mrt_h = d->rtScaledHeight;
				s_pw_res = nullptr; s_pw_rb = nullptr; s_pw_w = 0; s_pw_h = 0;
				snprintf(note, sizeof(note), "[DisplayXR-PROV] mirror target: prewarmed (match) ptr=%p %ux%u, no lookup on the blit's thread (blit thread %lu)\n",
				         (void *)d->rtNative, (unsigned)d->rtScaledWidth, (unsigned)d->rtScaledHeight, (unsigned long)GetCurrentThreadId());
			} else {
				snprintf(note, sizeof(note), "[DisplayXR-PROV] mirror target: fallback lookup (reason: %s; blit ptr=%p %ux%u, prewarmed ptr=%p %llux%u) (blit thread %lu)\n",
				         why, (void *)d->rtNative, (unsigned)d->rtScaledWidth, (unsigned)d->rtScaledHeight,
				         s_pw_rb, (unsigned long long)s_pw_w, (unsigned)s_pw_h, (unsigned long)GetCurrentThreadId());
				mirror_prewarm_drop_locked(); // stale or not this target: let it go
			}
		}
	}
	if (note[0]) prov_log(note);
	if (adopted) return adopted;

	ID3D12Resource *rt = gfx->TextureFromRenderBuffer(d->rtNative); // not AddRef'd by Unity
	if (rt) {
		rt->AddRef();
		{
			std::lock_guard<std::mutex> g(s_mrt_mu);
			mirror_rt_cache_drop();
			s_mrt_res = rt;
			s_mrt_rb = (void *)d->rtNative;
			s_mrt_w = d->rtScaledWidth;
			s_mrt_h = d->rtScaledHeight;
			// The render thread may have stored the same resource meanwhile: one extra reference
			// besides the cache's would hide "Unity let go" from the probe above.
			if (s_pw_res == rt) mirror_prewarm_drop_locked();
		}
		const D3D12_RESOURCE_DESC rd = rt->GetDesc();
		char b[240];
		snprintf(b, sizeof(b), "[DisplayXR-PROV] native mirror: target resolved (%ux%u, resource %llux%u, format %d) (blit thread %lu)\n",
		         (unsigned)d->rtScaledWidth, (unsigned)d->rtScaledHeight, (unsigned long long)rd.Width, rd.Height, (int)rd.Format,
		         (unsigned long)GetCurrentThreadId());
		prov_log(b);
	}
	return rt;
}

// (#507 prewarm) Unity's render thread, from CommandBuffer.IssuePluginEventAndData
// (DisplayXRMirrorPrewarm). data = the Game view's UnityRenderBuffer (Display.main.colorBuffer).
static void UNITY_INTERFACE_API on_mirror_prewarm_event(int eventId, void *data)
{
	if (eventId == DXR_EVENT_MIRROR_PREWARM_DROP) {
		bool had = false;
		{
			std::lock_guard<std::mutex> g(s_mrt_mu);
			had = s_pw_res != nullptr;
			mirror_prewarm_drop_locked();
		}
		if (had) prov_log("[DisplayXR-PROV] mirror prewarm: slot released (Play Mode ended)\n");
		return;
	}
	if (eventId != DXR_EVENT_MIRROR_PREWARM || !data || !s_ifaces) return;
	if (!mirror_prewarm_enabled() || native_mirror_backend() != kNativeMirrorD3D12) return;
	{
		// Provider stopped (between Play sessions, or app code stopped XR): no blit will take
		// it, so do not hold Unity's target. C# issues again after the next GfxStart.
		std::lock_guard<std::mutex> g(s_mrt_mu);
		if (!s_pw_live) return;
	}
	ID3D12Resource *res = nullptr;
	if (IUnityGraphicsD3D12v8 *v8 = s_ifaces->Get<IUnityGraphicsD3D12v8>())
		res = v8->TextureFromRenderBuffer((UnityRenderBuffer)data);
	else if (IUnityGraphicsD3D12v7 *v7 = s_ifaces->Get<IUnityGraphicsD3D12v7>())
		res = v7->TextureFromRenderBuffer((UnityRenderBuffer)data);
	const unsigned long tid = (unsigned long)GetCurrentThreadId();
	if (!res) {
		char m[200];
		snprintf(m, sizeof(m), "[DisplayXR-PROV] mirror prewarm: ptr=%p did not resolve (TextureFromRenderBuffer returned null) (render thread %lu)\n", data, tid);
		prov_log(m);
		return;
	}
	const D3D12_RESOURCE_DESC rd = res->GetDesc();
	int what = 0; // 0 nothing new, 1 stored, 2 already the blit's cached target (first time)
	static const void *s_noted = nullptr; // compared only, never dereferenced
	{
		std::lock_guard<std::mutex> g(s_mrt_mu);
		if (!s_pw_live) {
			what = 0; // GfxStop ran during the lookup
		} else if (res == s_mrt_res) {
			what = (s_noted == res) ? 0 : 2;
			s_noted = res;
			if (s_pw_res == res) mirror_prewarm_drop_locked();
		} else if (res == s_pw_res && data == s_pw_rb) {
			what = 0;
		} else {
			mirror_prewarm_drop_locked();
			res->AddRef();
			s_pw_res = res;
			s_pw_rb = data;
			s_pw_w = rd.Width;
			s_pw_h = rd.Height;
			what = 1;
		}
	}
	if (what == 0) return;
	char m[260];
	snprintf(m, sizeof(m), "[DisplayXR-PROV] mirror prewarm: ptr=%p resource %llux%u format %d %s (render thread %lu)\n",
	         data, (unsigned long long)rd.Width, rd.Height, (int)rd.Format,
	         what == 1 ? "resolved and held for the next lookup" : "is already the blit's cached target", tid);
	prov_log(m);
}

// Called at plugin load (initialisation, as ConfigureEvent asks): the prewarm events only read,
// so no queue access and no command-buffer state; worker threads synced so the event is not
// interleaved with a graphics job that is using the target.
static void mirror_prewarm_configure_events()
{
	if (!s_ifaces || displayxr_unity_get_renderer() != kUnityGfxRendererD3D12) return;
	UnityD3D12PluginEventConfig cfg = {};
	cfg.graphicsQueueAccess = kUnityD3D12GraphicsQueueAccess_DontCare;
	cfg.flags = kUnityD3D12EventConfigFlag_SyncWorkerThreads;
	cfg.ensureActiveRenderTextureIsBound = false;
	const char *how = nullptr;
	if (IUnityGraphicsD3D12v8 *v8 = s_ifaces->Get<IUnityGraphicsD3D12v8>()) {
		v8->ConfigureEvent(DXR_EVENT_MIRROR_PREWARM, &cfg);
		v8->ConfigureEvent(DXR_EVENT_MIRROR_PREWARM_DROP, &cfg);
		how = "v8";
	} else if (IUnityGraphicsD3D12v7 *v7 = s_ifaces->Get<IUnityGraphicsD3D12v7>()) {
		v7->ConfigureEvent(DXR_EVENT_MIRROR_PREWARM, &cfg);
		v7->ConfigureEvent(DXR_EVENT_MIRROR_PREWARM_DROP, &cfg);
		how = "v7";
	}
	if (how) {
		char m[160];
		snprintf(m, sizeof(m), "[DisplayXR-PROV] mirror prewarm: render events configured (IUnityGraphicsD3D12%s)\n", how);
		prov_log(m);
	}
}

// (#507 prewarm) For CommandBuffer.IssuePluginEventAndData. Null where it does not apply (not
// D3D12, or DISPLAYXR_PROV_MIRROR_PREWARM=0 / DISPLAYXR_PROV_MIRROR_RT_CACHE=0): C# then issues
// nothing.
extern "C" DISPLAYXR_EXPORT UnityRenderingEventAndData dxr_prov_get_mirror_prewarm_event_func(void)
{
	if (!mirror_prewarm_enabled() || native_mirror_backend() != kNativeMirrorD3D12) return nullptr;
	s_pw_requested.store(true);
	return on_mirror_prewarm_event;
}

static UnitySubsystemErrorCode UNITY_INTERFACE_API
MainBlitToMirrorViewRenderTarget(UnitySubsystemHandle handle, void *userData,
                                 const UnityXRMirrorViewBlitInfo info)
{
	(void)handle; (void)userData;
	const UnitySubsystemErrorCode ok = kUnitySubsystemErrorCodeSuccess;
	// (#459) Every way out says why, once per session (mirror_blit_note): which of these a
	// machine takes is what decides whether the calibration marker can be drawn there.
	if (s_mb_calls.fetch_add(1) == 0) {
		char b[256];
		snprintf(b, sizeof(b), "[DisplayXR-PROV] native mirror: BlitToMirrorViewRenderTarget CALLED "
		         "(mode=%d rtDesc=%s rtNative=%s, after %d queries that offered it)\n",
		         info.mirrorBlitMode, info.mirrorRtDesc ? "yes" : "NULL",
		         (info.mirrorRtDesc && info.mirrorRtDesc->rtNative) ? "yes" : "NULL", s_mb_offered.load());
		prov_log(b);
	}
	if (!native_mirror_enabled()) { mirror_blit_note(DXR_MB_DISABLED, "returned without drawing: DISPLAYXR_PROV_NATIVE_MIRROR=0"); return ok; }
	if (s_woven_tex_id == 0) { mirror_blit_note(DXR_MB_NO_WOVEN_ID, "returned without drawing: no woven texture is registered with Unity"); return ok; }
	if (!info.mirrorRtDesc) { mirror_blit_note(DXR_MB_NO_RT_DESC, "returned without drawing: Unity passed no mirror render target descriptor"); return ok; }
	if (!info.mirrorRtDesc->rtNative) { mirror_blit_note(DXR_MB_NO_RT_NATIVE, "returned without drawing: the mirror render target descriptor has no native render buffer (rtNative is null)"); return ok; }
	if (!s_ifaces) { mirror_blit_note(DXR_MB_NO_INTERFACES, "returned without drawing: no IUnityInterfaces"); return ok; }
	// The renderer decides which blit runs, never the interface pointer (#483): Unity returns
	// a non-null IUnityGraphicsD3D12v8 on a D3D11 device and faults inside it.
	const int backend = native_mirror_backend();
	if (backend == kNativeMirrorNone) {
		// Not offered for this renderer (MainQueryMirrorViewBlitDesc), so not expected here.
		mirror_blit_note(DXR_MB_NOT_D3D12, "returned without drawing: this renderer has no native mirror blit (D3D12 and D3D11 only; D3D11 is off with DISPLAYXR_PROV_NATIVE_MIRROR_D3D11=0)");
		return ok;
	}
	if (backend == kNativeMirrorD3D11) {
		IUnityGraphicsD3D11 *d11 = s_ifaces->Get<IUnityGraphicsD3D11>();
		if (!d11) { mirror_blit_note(DXR_MB_NOT_D3D12, "returned without drawing: no IUnityGraphicsD3D11 although the renderer is Direct3D11"); return ok; }
		uint32_t ww11 = 0, wh11 = 0;
		// On D3D11 this is the ID3D11Texture2D opened on Unity's device (the session TU).
		ID3D11Texture2D *src11 = (ID3D11Texture2D *)dxr_prov_get_woven_unity_texture(&ww11, &wh11);
		if (!src11) { mirror_blit_note(DXR_MB_NO_WOVEN_TEX, "returned without drawing: the woven texture is not open on Unity's D3D11 device"); return ok; }
		int32_t x = 0, y = 0, w = 0, h = 0; uint32_t tw11 = 0, th11 = 0;
		dxr_prov_get_woven_canvas(&x, &y, &w, &h, &tw11, &th11);
		if (w <= 0 || h <= 0 || tw11 == 0 || th11 == 0) { mirror_blit_note(DXR_MB_NO_CANVAS, "returned without drawing: the woven canvas rect is empty"); return ok; }
		int why11 = DXR_MB_PIPELINE;
		if (prov11_shader_blit_woven(d11, info.mirrorRtDesc->rtNative, src11, x, y, w, h, tw11, th11, &why11))
			s_mb_last.store(DXR_MB_DRAWN); // with the calibration marker when one is requested (#485)
		else
			mirror_blit_note(why11,
				why11 == DXR_MB_NO_DEVICE ? "did not draw: IUnityGraphicsD3D11 returned no device"
				: why11 == DXR_MB_NO_RT_RESOURCE ? "did not draw: the mirror render target could not be resolved to a D3D11 2D texture with a render target view (see the 'D3D11 blit skipped' line)"
				: "did not draw: the D3D11 blit pipeline or the woven texture's view could not be created (see the line above)");
		return ok;
	}
	// D3D12. v8 is Unity 6; an editor that registers only v7 (2022.3) has the same three
	// members this blit uses (GetDevice, TextureFromRenderBuffer, ExecuteCommandList).
	ID3D12Device *dev = nullptr;
	ID3D12Resource *rt = nullptr;
	DxrExecuteCommandListFn execute = nullptr;
	if (IUnityGraphicsD3D12v8 *v8 = s_ifaces->Get<IUnityGraphicsD3D12v8>()) {
		dev = v8->GetDevice();
		rt = mirror_rt_resource(v8, info.mirrorRtDesc); // (#507)
		execute = v8->ExecuteCommandList;
	} else if (IUnityGraphicsD3D12v7 *v7 = s_ifaces->Get<IUnityGraphicsD3D12v7>()) {
		dev = v7->GetDevice();
		rt = mirror_rt_resource(v7, info.mirrorRtDesc); // (#507)
		execute = v7->ExecuteCommandList;
		static bool v7_logged = false;
		if (!v7_logged) { v7_logged = true;
			prov_log("[DisplayXR-PROV] native mirror: using IUnityGraphicsD3D12v7 (no v8 in this editor)\n"); }
	} else {
		mirror_blit_note(DXR_MB_NOT_D3D12, "returned without drawing: no IUnityGraphicsD3D12v8 or v7 although the renderer is Direct3D12");
		return ok;
	}
	if (!dev) { mirror_blit_note(DXR_MB_NO_DEVICE, "returned without drawing: IUnityGraphicsD3D12 returned no device"); return ok; }
	if (!rt) { mirror_blit_note(DXR_MB_NO_RT_RESOURCE, "returned without drawing: TextureFromRenderBuffer(rtNative) returned null (the mirror target is not a texture this interface can resolve)"); return ok; }

	uint32_t ww = 0, wh = 0;
	ID3D12Resource *src = (ID3D12Resource *)dxr_prov_get_woven_unity_texture(&ww, &wh);
	if (!src) { mirror_blit_note(DXR_MB_NO_WOVEN_TEX, "returned without drawing: the woven texture is not open on Unity's D3D12 device"); return ok; }

	int32_t cx = 0, cy = 0, cw = 0, ch = 0; uint32_t tw = 0, th = 0;
	dxr_prov_get_woven_canvas(&cx, &cy, &cw, &ch, &tw, &th);
	if (cw <= 0 || ch <= 0 || tw == 0 || th == 0) { mirror_blit_note(DXR_MB_NO_CANVAS, "returned without drawing: the woven canvas rect is empty"); return ok; }
	// Format-converting SHADER blit: sample the woven canvas sub-rect (BGRA) and draw it,
	// stretched to fill the GameView mirror RT (RGBA). CopyTextureRegion can't cross the
	// RGBA/BGRA copy groups, and Unity's blitParams mirror produces black for URP (discarded
	// inside URP's RenderGraph present) — this native draw writes straight to the presented RT.
	int why = DXR_MB_PIPELINE;
	if (prov_shader_blit_woven(dev, execute, rt, src, cx, cy, cw, ch, tw, th, &why))
		s_mb_last.store(DXR_MB_DRAWN);
	else
		mirror_blit_note(why, why == DXR_MB_CMDLIST
			? "did not draw: the command allocator / list could not be created"
			: "did not draw: the blit pipeline could not be built (shader compile, PSO or descriptor heap; see the line above)");
	return ok;
}
#else  // !_WIN32 — the native mirror blit is D3D12 / D3D11 only; woven mirror not used.
static UnitySubsystemErrorCode UNITY_INTERFACE_API
MainBlitToMirrorViewRenderTarget(UnitySubsystemHandle handle, void *userData,
                                 const UnityXRMirrorViewBlitInfo info)
{
	(void)handle; (void)userData; (void)info;
	s_mb_calls.fetch_add(1);
	s_mb_last.store(DXR_MB_NOT_WINDOWS);
	return kUnitySubsystemErrorCodeSuccess;
}
// (#485) No calibration marker off Windows: the mirror query always names the woven texture.
static UnityXRRenderTextureId gvstamp_query_tex_id(int32_t cx, int32_t cy, int32_t cw, int32_t ch)
{
	(void)cx; (void)cy; (void)cw; (void)ch;
	return 0;
}
#endif // _WIN32

UnitySubsystemErrorCode UNITY_INTERFACE_API
MainQueryMirrorViewBlitDesc(UnitySubsystemHandle handle, void *userData,
                            const UnityXRMirrorViewBlitInfo info, UnityXRMirrorViewBlitDesc *desc)
{
	(void)handle; (void)userData;
	{
		static bool q_logged = false;
		if (!q_logged) { q_logged = true;
			char buf[128];
			_snprintf_s(buf, sizeof(buf), _TRUNCATE,
			            "[DisplayXR-PROV] MainQueryMirrorViewBlitDesc CALLED (mode=%d)\n",
			            info.mirrorBlitMode);
			prov_log(buf);
		}
	}
	if (!desc) return kUnitySubsystemErrorCodeSuccess;
	// When the native mirror blit is enabled and a woven texture exists, tell Unity we'll do
	// the blit ourselves (MainBlitToMirrorViewRenderTarget) — avoids Unity's tiling seam. The
	// blitParams below are still filled as a fallback (Unity may skip the native callback).
	// Offered ONLY for a renderer that has a native blit (#483): an offer the callback cannot
	// honour is a crash (D3D12 interface on a D3D11 device) or an unpainted Game view.
	{
		const int backend = native_mirror_backend();
		desc->nativeBlitAvailable = (backend != kNativeMirrorNone && s_woven_tex_id != 0);
		if (s_woven_tex_id != 0 && native_mirror_enabled()) {
			if (backend == kNativeMirrorNone) {
				native_mirror_log_not_offered();
			} else {
				static bool o_logged = false;
				if (!o_logged) { o_logged = true;
					prov_log(backend == kNativeMirrorD3D11
					             ? "[DisplayXR-PROV] native mirror: offered (renderer Direct3D11, D3D11 shader blit)\n"
					             : "[DisplayXR-PROV] native mirror: offered (renderer Direct3D12, D3D12 shader blit)\n"); }
			}
		}
	}
	desc->nativeBlitInvalidStates = false;
	if (desc->nativeBlitAvailable) {
		// (#459) Who asks, and is the blit that was offered ever called? An SRP asks from C#
		// with no render target (mirrorRtDesc null) and then schedules the native blit
		// itself; a query that carries the target comes from the engine's own mirror path.
		// Logged once per session, and once more if the offer is never taken up.
		int offered = s_mb_offered.fetch_add(1) + 1;
		if (!s_mb_query_logged.exchange(1)) {
			char b[256];
			snprintf(b, sizeof(b), "[DisplayXR-PROV] native mirror: OFFERED to Unity (nativeBlitAvailable=1; "
			         "query mode=%d mirrorRtDesc=%s rtNative=%s)\n", info.mirrorBlitMode,
			         info.mirrorRtDesc ? "yes" : "NULL",
			         (info.mirrorRtDesc && info.mirrorRtDesc->rtNative) ? "yes" : "NULL");
			prov_log(b);
		}
		if (offered >= DXR_MB_NEVER_CALLED_AFTER && s_mb_calls.load() == 0 && !s_mb_never_logged.exchange(1)) {
			char b[480];
			snprintf(b, sizeof(b), "[DisplayXR-PROV] native mirror: NEVER CALLED - Unity asked for the mirror blit "
			         "%d times, was offered the native blit each time and has not called "
			         "BlitToMirrorViewRenderTarget once (query mirrorRtDesc=%s). This render pipeline blits "
			         "blitParams itself; the calibration marker is put into the texture it blits instead "
			         "(the 'gv marker:' lines, #485)\n", offered, info.mirrorRtDesc ? "yes: the engine's own mirror path" : "NULL: a scriptable pipeline");
			prov_log(b);
		}
	}
	// GameView weave-to-texture mirror (Task (a)): if texture mode published a woven
	// texture, blit its canvas sub-rect into the Game window. Otherwise no mirror blit
	// (the runtime weaves to its own window — the shipping default).
	if (s_woven_tex_id != 0) {
		int32_t cx = 0, cy = 0, cw = 0, ch = 0; uint32_t tw = 0, th = 0;
		dxr_prov_get_woven_canvas(&cx, &cy, &cw, &ch, &tw, &th);
		if (tw > 0 && th > 0 && cw > 0 && ch > 0) {
			// --- Calibration mode (Task (a) fill, env DISPLAYXR_PROV_MIRROR_CALIB) -------
			// Instead of the compose-fill math, emit FIXED, KNOWN blitParams so a single
			// screenshot pins Unity's mirror mapping empirically. The woven texture is itself
			// a known asymmetric pattern: the canvas is a filled rect in the TOP-LEFT of an
			// otherwise-black tw×th field. CALIB=1: whole tex → whole RT (reveals RT→panel
			// present + UV origin/Y-flip). CALIB=2: shrunk copies of the whole tex at known
			// destRects incl. one out-of-range (reveals the destRect coordinate system +
			// clip-vs-clamp past [0,1]).
			static int s_calib = -1;
			if (s_calib < 0) {
				const char *e = getenv("DISPLAYXR_PROV_MIRROR_CALIB");
				s_calib = (e && e[0]) ? atoi(e) : 0;
			}
			// NOTE: info.mirrorRtDesc reports the Game-view render RT in LOGICAL px on a
			// HiDPI display (e.g. 879x374 at ppp=2.5), NOT the physical panel px — so it is
			// UNUSABLE as the zone/canvas size (proven on the 3840x2160@250% dev display: it
			// forces a 2.5x min Game-view Scale, and both rtScaled and rtOriginal come back
			// 879x374 = the logical size). The authoritative physical panel px is supplied by
			// C# (mainSize x ppp) via dxr_prov_set_panel_px instead. Kept here for diagnostics.
			int rtSW0 = 0, rtSH0 = 0, rtOW0 = 0, rtOH0 = 0, rtArr0 = 0, rtSamp0 = 0, rtMip0 = 0;
			if (info.mirrorRtDesc) {
				rtSW0 = info.mirrorRtDesc->rtScaledWidth;
				rtSH0 = info.mirrorRtDesc->rtScaledHeight;
				rtOW0 = info.mirrorRtDesc->rtOriginalWidth;
				rtOH0 = info.mirrorRtDesc->rtOriginalHeight;
				rtArr0 = info.mirrorRtDesc->rtDepthOrArraySize;
				rtSamp0 = info.mirrorRtDesc->rtSamples;
				rtMip0 = info.mirrorRtDesc->rtMipCount;
			}
			if (s_calib != 0) {
				UnityXRRectf full = { 0.0f, 0.0f, 1.0f, 1.0f };
				if (s_calib == 2) {
					// Corner + center + out-of-range marker tiles, whole tex each.
					const UnityXRRectf dests[5] = {
						{ 0.00f, 0.00f, 0.25f, 0.25f }, // top-left in dest-space
						{ 0.75f, 0.00f, 0.25f, 0.25f }, // top-right
						{ 0.00f, 0.75f, 0.25f, 0.25f }, // bottom-left
						{ 0.375f, 0.375f, 0.25f, 0.25f }, // center
						{ 0.90f, 0.90f, 0.40f, 0.40f }, // deliberately past [0,1] (clip vs clamp)
					};
					desc->blitParamsCount = 5;
					for (int i = 0; i < 5; i++) {
						desc->blitParams[i].srcTexId = s_woven_tex_id;
						desc->blitParams[i].srcTexArraySlice = 0;
						desc->blitParams[i].srcRect = full;
						desc->blitParams[i].destRect = dests[i];
					}
				} else {
					// CALIB=1 (and any other nonzero): whole tex → whole RT, 1:1.
					desc->blitParamsCount = 1;
					desc->blitParams[0].srcTexId = s_woven_tex_id;
					desc->blitParams[0].srcTexArraySlice = 0;
					desc->blitParams[0].srcRect = full;
					desc->blitParams[0].destRect = full;
				}
				static int c_count = 0;
				if ((c_count++ % 120) == 0) {
					char buf[256];
					_snprintf_s(buf, sizeof(buf), _TRUNCATE,
					            "[DisplayXR-PROV] mirror CALIB=%d: params=%d canvas=(%dx%d) tex=%ux%u "
					            "mirrorRT scaled=%dx%d original=%dx%d\n",
					            s_calib, desc->blitParamsCount, cw, ch, tw, th,
					            rtSW0, rtSH0, rtOW0, rtOH0);
					prov_log(buf);
				}
				return kUnitySubsystemErrorCodeSuccess;
			}
			// --------------------------------------------------------------------------
			// (#485) What Unity's own blit samples: the woven texture (or its #480 copy) - or,
			// while a calibration marker is requested and has been stamped for this very
			// canvas, the marker texture: the woven canvas with the marker in it, declared
			// the same, so the srcRect / destRect below apply unchanged. Unity only uses this
			// on the path where it does not call the native blit (the Built-in pipeline).
			UnityXRRenderTextureId mirror_src_id = gvstamp_query_tex_id(cx, cy, cw, ch);
			if (mirror_src_id == 0) mirror_src_id = s_woven_tex_id;
			// Two-tile mirror (DISPLAYXR_PROV_MIRROR_2TILE=1): the phase seam was localized to
			// the RT vertical MIDLINE (RT-geometric, not content) — Unity splits our single
			// full-RT blit into a top/bottom half with a ~few-px offset. Hand it the two halves
			// pre-split (contiguous source regions → contiguous dest halves) so Unity blits each
			// as-is with no internal midline split. If the seam persists it's downstream of the
			// blit (RT->panel present), which we can't reach.
			static int s_2tile = -1;
			if (s_2tile < 0) { const char *e = getenv("DISPLAYXR_PROV_MIRROR_2TILE"); s_2tile = (e && e[0] == '1') ? 1 : 0; }
			if (s_2tile) {
				float sx = (float)cx / tw, sw = (float)cw / tw;
				float shTop = (float)ch * 0.5f / th;      // half the content height, normalized
				float syTop = (float)cy / th;
				float syBot = ((float)cy + (float)ch * 0.5f) / th;
				desc->blitParamsCount = 2;
				desc->blitParams[0].srcTexId = mirror_src_id;
				desc->blitParams[0].srcTexArraySlice = 0;
				desc->blitParams[0].srcRect = { sx, syTop, sw, shTop };
				desc->blitParams[0].destRect = { 0.0f, 0.0f, 1.0f, 0.5f };
				desc->blitParams[1].srcTexId = mirror_src_id;
				desc->blitParams[1].srcTexArraySlice = 0;
				desc->blitParams[1].srcRect = { sx, syBot, sw, shTop };
				desc->blitParams[1].destRect = { 0.0f, 0.5f, 1.0f, 0.5f };
				static bool t_logged = false;
				if (!t_logged) { t_logged = true; char b[192];
					_snprintf_s(b, sizeof(b), _TRUNCATE,
					            "[DisplayXR-PROV] mirror 2-tile: top src=(%.3f,%.3f %.3f,%.3f) bot src y=%.3f -> dest halves\n",
					            sx, syTop, sw, shTop, syBot);
					prov_log(b); }
				return kUnitySubsystemErrorCodeSuccess;
			}
			desc->blitParamsCount = 1;
			desc->blitParams[0].srcTexId = mirror_src_id;
			desc->blitParams[0].srcTexArraySlice = 0;
			desc->blitParams[0].srcRect = { (float)cx / tw, (float)cy / th,
			                                (float)cw / tw, (float)ch / th };
			// Unity's game-view mirror blit is a STANDARD stretch: it maps the srcRect
			// region of the source texture onto the destRect region of the mirror RT
			// (verified by CALIB=1 — srcRect=(0,0,1,1)/destRect=(0,0,1,1) maps the whole
			// texture 1:1 to the RT — and by the over-zoom observed when destRect was set
			// to 1/srcRect, which scaled the content by exactly that factor). So to fill
			// the RT with the woven region, the destRect is simply the full RT. The zone is
			// born at the panel's render size (== the mirror RT), so this stretch is ~1:1
			// (no resample of the woven lenticular pixels).
			desc->blitParams[0].destRect = { 0.0f, 0.0f, 1.0f, 1.0f };
			{
				// Throttled diagnostic (~every 120 calls): the live canvas + tex dims +
				// normalized srcRect, so a truncation (canvas/srcRect desync) is visible.
				static int q_count = 0;
				if ((q_count++ % 120) == 0) {
					char buf[288];
					_snprintf_s(buf, sizeof(buf), _TRUNCATE,
					            "[DisplayXR-PROV] mirror blit: canvas=(%d,%d %dx%d) tex=%ux%u "
					            "srcRect=(%.3f,%.3f %.3f,%.3f) destRect=(%.3f,%.3f %.3f,%.3f) "
					            "mirrorRT scaled=%dx%d original=%dx%d arraySize=%d samples=%d mips=%d\n",
					            cx, cy, cw, ch, tw, th,
					            desc->blitParams[0].srcRect.x, desc->blitParams[0].srcRect.y,
					            desc->blitParams[0].srcRect.width, desc->blitParams[0].srcRect.height,
					            desc->blitParams[0].destRect.x, desc->blitParams[0].destRect.y,
					            desc->blitParams[0].destRect.width, desc->blitParams[0].destRect.height,
					            rtSW0, rtSH0, rtOW0, rtOH0, rtArr0, rtSamp0, rtMip0);
					prov_log(buf);
				}
			}
			return kUnitySubsystemErrorCodeSuccess;
		}
	}
	desc->blitParamsCount = 0;
	return kUnitySubsystemErrorCodeSuccess;
}

// ============================================================================
// Lifecycle (main thread)
// ============================================================================

UnitySubsystemErrorCode UNITY_INTERFACE_API
LifecycleInitialize(UnitySubsystemHandle handle, void *userData)
{
	(void)userData;
	s_handle = handle;
	if (!s_display) return kUnitySubsystemErrorCodeFailure;

	UnityXRDisplayGraphicsThreadProvider gfx;
	memset(&gfx, 0, sizeof(gfx));
	gfx.userData = nullptr;
	gfx.Start = GfxStart;
	gfx.PopulateNextFrameDesc = GfxPopulateNextFrameDesc;
	gfx.SubmitCurrentFrame = GfxSubmitCurrentFrame;
	gfx.Stop = GfxStop;
	gfx.BlitToMirrorViewRenderTarget = MainBlitToMirrorViewRenderTarget; // gated by nativeBlitAvailable
	if (s_display->RegisterProviderForGraphicsThread(handle, &gfx) != kUnitySubsystemErrorCodeSuccess)
		return kUnitySubsystemErrorCodeFailure;

	UnityXRDisplayProvider main;
	memset(&main, 0, sizeof(main));
	main.userData = nullptr;
	main.UpdateDisplayState = MainUpdateDisplayState;
	main.QueryMirrorViewBlitDesc = MainQueryMirrorViewBlitDesc;
	if (s_display->RegisterProvider(handle, &main) != kUnitySubsystemErrorCodeSuccess)
		return kUnitySubsystemErrorCodeFailure;

	mirror_blit_status_reset(); // (#459) each session logs its mirror-blit reasons afresh
	prov_log("[DisplayXR-PROV] Lifecycle Initialize: providers registered\n");
	return kUnitySubsystemErrorCodeSuccess;
}

UnitySubsystemErrorCode UNITY_INTERFACE_API
LifecycleStart(UnitySubsystemHandle handle, void *userData)
{
	(void)handle; (void)userData;
	// Window creation happens HERE on the MAIN thread. (Creating a window that
	// attaches to / tracks Unity's main-thread window from GfxStart, the render
	// thread, deadlocks: the input queues join while the main thread waits on
	// GfxStart.) GfxStart binds the runtime to s_overlay_hwnd.
#if defined(__APPLE__)
	// macOS: bind the runtime's weave to an NSView (via XrCocoaWindowBindingCreateInfoDXR).
	// Two shapes, both on the MAIN thread (AppKit windows can't be created off-main; and
	// the runtime's own self-host NSWindow-create inside xrCreateSession — GfxStart =
	// render thread while the main thread blocks in GfxStart — deadlocks; the macOS
	// analog of the Windows #173 lesson):
	//   - Built player (#205): weave into UNITY'S OWN game window via an input-transparent
	//     overlay NSView (displayxr_get_app_main_view; hitTest→nil passes mouse/keyboard
	//     through to Unity). One window, native input — mirrors the Windows app-owned
	//     overlay. The window is grown to the display aspect.
	//   - Editor Play Mode (#204, opt-in): a SEPARATE preview window that coexists with
	//     the editor (binding Unity's editor window would track the whole editor).
	if (prov_want_dedicated_window()) {
		s_overlay_hwnd = displayxr_metal_create_preview_window(0, 0);
		prov_log(s_overlay_hwnd
		             ? "[DisplayXR-PROV] Lifecycle Start (macOS editor: dedicated preview window)\n"
		             : "[DisplayXR-PROV] Lifecycle Start (macOS editor: preview window FAILED)\n");
	} else {
		s_overlay_hwnd = displayxr_get_app_main_view();
		if (!s_overlay_hwnd) {
			// Unity's window not ready yet — fall back to a standalone weave window.
			s_overlay_hwnd = displayxr_metal_create_preview_window(0, 0);
			prov_log("[DisplayXR-PROV] Lifecycle Start (macOS player: no app window yet; standalone weave window)\n");
		} else {
			prov_log("[DisplayXR-PROV] Lifecycle Start (macOS player: in-app weave overlay on Unity's window)\n");
		}
	}
#elif defined(__linux__) && !defined(__ANDROID__)
	// Linux (#249): HANDLE app — resolve the player's own top-level X11 window here,
	// on the main thread, before GfxStart binds the session (same ordering as the
	// Windows overlay HWND and the macOS NSView). displayxr_linux.c caches the
	// result; dxr_prov_session_start chains it as XR_DXR_xlib_window_binding.
	//
	// s_overlay_hwnd stays NULL: on Windows/macOS it carries the native window the
	// session binds, but the xlib binding needs a (Display*, Window) PAIR that does
	// not fit one pointer — so the session pulls both from displayxr_linux.c rather
	// than through this field.
	{
		void *xdpy = nullptr;
		unsigned long xwin = 0;
		bool have = displayxr_linux_get_weave_window(&xdpy, &xwin) != 0;
		s_overlay_hwnd = nullptr;
		prov_log(have
		             ? "[DisplayXR-PROV] Lifecycle Start (Linux: plugin-owned overlay weave window)\n"
		             : "[DisplayXR-PROV] Lifecycle Start (Linux: no overlay window — runtime self-hosted weave window)\n");
	}
#elif defined(__ANDROID__)
	// Android (#418 P3a): no window to create or find — the runtime hosts its own
	// fullscreen SurfaceView inside xrCreateSession (#418 D3). P3b creates the
	// provider-owned SurfaceView here (main thread) and binds it via
	// XR_DXR_android_surface_binding.
	s_overlay_hwnd = nullptr;
	prov_log("[DisplayXR-PROV] Lifecycle Start (Android: runtime-hosted SurfaceView, no window binding)\n");
#else
	if (displayxr_is_shell_mode()) {
		// Workspace tile (shell/IPC). The Shell launched us with
		// DISPLAYXR_WORKSPACE_SESSION=1 (window pre-hidden SW_HIDE, unelevated), and the
		// runtime reads the same var → forces IPC/service mode → the in-process compositor
		// is disabled and the client_d3d12_compositor submits our OpenXR frames to
		// comp_d3d11_service, which composites the tile. So we own NO window and present
		// nothing:
		//   - No overlay (a self-weaving in-process overlay never connects to the service).
		//   - No SetForegroundWindow — the Shell is the foreground app and forwards input.
		//   - No focus/raw-input hook — input routes to Unity's OWN window naturally
		//     (displayxr_is_our_process_foreground() already returns 1 in shell mode so the
		//     app's input controller doesn't drop shell-forwarded input).
		// Window binding: default windowHandle=NULL (session_start passes s_overlay_hwnd).
		// In service mode the runtime's in-process compositor is off, so NULL will NOT
		// spawn a stray self-host window — it means "client submits to the service". This
		// is the same binding shape as SELFHOST, which is a proven session-create path.
		// EMPIRICAL A/B (runtime-side hardware bring-up): if the client compositor turns
		// out to require a non-NULL window handle, DISPLAYXR_WORKSPACE_BIND_UNITY_HWND=1
		// binds Unity's OWN (shell-hidden) main HWND instead — mirroring the native
		// cube_handle_* sample under the shell. No overlay is created either way.
		if (getenv("DISPLAYXR_WORKSPACE_BIND_UNITY_HWND") != nullptr) {
			s_overlay_hwnd = displayxr_get_unity_main_hwnd();
			prov_log(s_overlay_hwnd
			             ? "[DisplayXR-PROV] Lifecycle Start (workspace tile: bound Unity's own hidden main HWND — A/B fallback)\n"
			             : "[DisplayXR-PROV] Lifecycle Start (workspace tile: Unity HWND not found; windowHandle=NULL)\n");
		} else {
			s_overlay_hwnd = nullptr;
			prov_log("[DisplayXR-PROV] Lifecycle Start (workspace tile: shell/IPC — windowHandle=NULL, no overlay/foreground)\n");
		}
		// KEEP UNITY RENDERING. The Shell launches us window-hidden (SW_HIDE) and never gives
		// us OS foreground — so Unity's player sees itself as background/unfocused and STOPS
		// rendering its cameras into the XR eye textures (the bridge reads back all-zero even
		// though the OpenXR session is FOCUSED and shouldRender=1). Install the focus hook: it
		// IAT-hooks GetForegroundWindow/GetFocus in Unity's process to return Unity's own HWND
		// (so Application.isFocused stays true → the player keeps rendering) + suppresses
		// deactivation. Unlike the app-overlay path we do NOT SetForegroundWindow — that would
		// fight the Shell for real OS foreground; the hook is a per-process lie that never
		// touches the Shell. (#223 r12: black tile == Unity not drawing into the bridge.)
		void *unity_hwnd = displayxr_get_unity_main_hwnd();
		if (unity_hwnd != nullptr) {
			displayxr_install_focus_hook(unity_hwnd);
			prov_log("[DisplayXR-PROV] Lifecycle Start (workspace tile: installed focus hook)\n");
		} else {
			prov_log("[DisplayXR-PROV] Lifecycle Start (workspace tile: WARN Unity HWND not found — focus hook NOT installed)\n");
		}
	} else if (prov_want_dedicated_window()) {
		// BINDPANE experiment (#740): C# supplied Unity's own Game-view pane HWND —
		// bind THAT (the SR SDK tracks the real content window natively; the zone
		// carries the render-area offset within its client). No dedicated window.
		// (dxr_prov_get_external_weave_hwnd is declared in displayxr_provider_session.h.)
		void *ext = dxr_prov_get_external_weave_hwnd();
		if (ext) {
			s_overlay_hwnd = ext;
			prov_log("[DisplayXR-PROV] Lifecycle Start (BINDPANE: bound Unity pane HWND — no dedicated window)\n");
		} else {
		// (#173) Editor Play Mode: a STANDALONE movable weave window that does NOT
		// track Unity's (whole-editor) window — coexists with the editor while still
		// binding a real HWND (window-relative Kooima + #172 realloc). See
		// displayxr_win32.c for the WS_OVERLAPPEDWINDOW + NOACTIVATE/TOPMOST + DPI
		// recipe (mirrors the proven standalone preview window).
		s_overlay_hwnd = displayxr_create_provider_dedicated_window();
		prov_log(s_overlay_hwnd
		             ? "[DisplayXR-PROV] Lifecycle Start (dedicated provider window created, #173)\n"
		             : "[DisplayXR-PROV] Lifecycle Start (dedicated window FAILED; runtime self-hosts)\n");
		}

		// Keyboard/mouse input (#166 task #9): install the same focus / raw-input
		// hooks the app-owned overlay uses, so Unity's Input System keeps receiving
		// input (RIDEV_INPUTSINK + GetForegroundWindow/GetFocus → Unity) even if the
		// separate weave window is ever the OS-foreground window. The window is
		// WS_EX_NOACTIVATE so it should not steal foreground from the editor in the
		// first place (that alone keeps input alive, like the standalone preview) —
		// the hook is belt-and-braces / parity with the overlay path.
		//
		// EXCEPTION — GameView weave-to-texture probe (Task (a)): the weave window is
		// glued OVER the editor Game view and the editor IS the foreground app, so the
		// hook is not needed here. Worse, its main-window subclass reclaims focus on
		// WM_KILLFOCUS (SetFocus) and suppresses WM_ACTIVATE — meant for a cloaked/
		// off-screen Unity — which FIGHTS the Game view taking focus for a mouse drag
		// (keyboard still works via the raw-input sink, so it looked like "mouse dead,
		// keyboard fine"). Skip it in the probe path.
		void *unity_hwnd = displayxr_get_unity_main_hwnd();
		bool probe_texture = (dxr_prov_texture_mode_active() != 0);
		if (unity_hwnd != nullptr && !probe_texture) {
			displayxr_install_focus_hook(unity_hwnd);
			prov_log("[DisplayXR-PROV] Lifecycle Start: installed keyboard focus/raw-input hooks (dedicated window)\n");
		} else if (probe_texture) {
			prov_log("[DisplayXR-PROV] Lifecycle Start: SKIPPED focus hook (texture probe — editor is foreground; hook fights GameView mouse focus)\n");
		}
	} else if (prov_want_app_window()) {
		// App-owned window (default, built players): create a TOP-LEVEL WS_POPUP
		// overlay over Unity's window so the runtime weaves into the app's own window
		// like a native handle app. DISPLAYXR_PROV_SELFHOST=1 opts out to the runtime
		// self-hosting its own window (bring-up diagnostic). The top-level popup
		// composites the runtime's DComp weave; a WS_CHILD does not (#166).
		// Transparent apps take the UNOWNED transparent overlay path (created by
		// displayxr_get_app_main_view because transparent_background_requested is set)
		// + Unity cloak/off-screen (DisplayXRTransparentOverlay). Do NOT set
		// provider-opaque there: it makes parent_subclass_proc FOLLOW Unity, which the
		// transparent path moves off-screen — dragging the overlay off-screen with it
		// (the "[DisplayXR.Inject] clientX=-413" fight). Opaque apps keep provider-opaque
		// (top-level popup that tracks Unity's on-screen window).
		if (!dxr_prov_wants_transparent())
			displayxr_set_provider_opaque_overlay(1);
		s_overlay_hwnd = displayxr_get_app_main_view();
		prov_log(s_overlay_hwnd
		             ? "[DisplayXR-PROV] Lifecycle Start (top-level overlay created on main thread)\n"
		             : "[DisplayXR-PROV] Lifecycle Start (overlay create FAILED; runtime self-hosts)\n");

		// Keyboard input (#166 task #9). The overlay is a NOACTIVATE, click-through
		// (WS_EX_TRANSPARENT) display surface sitting on top of Unity, so Unity never
		// takes OS foreground on its own — and Windows delivers raw input (WM_INPUT,
		// the source the Input System reads keyboard/mouse from) only to the
		// FOREGROUND HWND. Mouse messages still reach Unity (they route to the window
		// under the cursor), which is why dragging worked but keys didn't. Install the
		// same focus / raw-input hooks the transparent path uses so Unity's input
		// system behaves as if it were foreground (RIDEV_INPUTSINK + GetForegroundWindow
		// /GetFocus → Unity + deactivation suppression). Also explicitly hand Unity real
		// foreground + focus once at startup so the legacy Input Manager — which needs
		// actual WM_KEYDOWN delivery to the focused window — works too; the overlay is
		// NOACTIVATE so it won't fight Unity for it. Runs on the main (UI) thread, where
		// SetFocus is valid. (The focus hook chains cleanly after parent_subclass_proc,
		// already installed by displayxr_get_app_main_view above.)
		void *unity_hwnd = displayxr_get_unity_main_hwnd();
		if (unity_hwnd != nullptr) {
			displayxr_install_focus_hook(unity_hwnd);
			SetForegroundWindow((HWND)unity_hwnd);
			SetFocus((HWND)unity_hwnd);
			prov_log("[DisplayXR-PROV] Lifecycle Start: installed keyboard focus/raw-input hooks + handed Unity foreground\n");
		}
	} else {
		s_overlay_hwnd = nullptr;
		prov_log("[DisplayXR-PROV] Lifecycle Start (DISPLAYXR_PROV_SELFHOST: runtime self-hosts its own window)\n");
	}
#endif // _WIN32
	return kUnitySubsystemErrorCodeSuccess;
}

void UNITY_INTERFACE_API
LifecycleStop(UnitySubsystemHandle handle, void *userData)
{
	(void)handle; (void)userData;
	// (#173) Editor Play Mode: destroy the dedicated weave window so it doesn't
	// linger frozen after Play stops. Runs on the MAIN thread, after GfxStop already
	// ran dxr_prov_session_stop.
	//
	// (#284) This comment used to say "xrDestroySession unhooked the SR weaver
	// subclass", which compressed THREE hops into one and named the wrong owner for
	// the one that actually fails:
	//     xrDestroySession -> destroys the DP        runtime   — VERIFIED unconditional
	//                                                            (d3d12_compositor_destroy ->
	//                                                             xrt_display_processor_d3d12_destroy)
	//     DP destroy       -> destroys the weaver    plug-in contract
	//     weaver destroy   -> restores GWLP_WNDPROC  SR SDK contract  <-- NO OWNER ENFORCES THIS
	// Only the first is ours to rely on. Field-measured on a partner rig: the SR
	// wndproc was still installed on Unity's container window 25+ minutes after
	// Lifecycle Shutdown with no session running, so hop 3 does not hold in practice.
	//
	// Our ORDERING here is still correct and should not change — but note what it does
	// and does not buy on the docked path: in CHILD-GLUE (#740) this window is a
	// WS_CHILD of Unity's container, and the SDK anchors to GA_ROOT == the CONTAINER,
	// which is Unity's and which we never destroy. Destroying our child therefore does
	// NOT take the subclass with it. Undocked PRESENT mode anchors to our own top-level
	// window (GA_ROOT == self), where this teardown does dispose of it.
	//
	// Built-player overlay/self-host paths don't create it
	// (the call is a no-op there). A re-Play recreates it in LifecycleStart.
#ifdef _WIN32
	if (prov_want_dedicated_window()) {
		displayxr_destroy_provider_dedicated_window();
		s_overlay_hwnd = nullptr;
	} else {
		// (#256) Built players: drop the app-owned overlay too. It used to outlive the
		// subsystem — only the editor's dedicated window was destroyed here — so a
		// subsystem that stopped without the process exiting left a TOPMOST window with
		// a frozen last frame in front of a still-running app. Same ordering guarantee
		// as the #173 branch: MAIN thread, after GfxStop ran dxr_prov_session_stop, so
		// xrDestroySession has already released the runtime's references into it. No-op
		// in shell/self-host mode (no overlay was created).
		displayxr_destroy_app_overlay();
		s_overlay_hwnd = nullptr;
	}
#elif defined(__APPLE__)
	// macOS (#204/#205): tear down the weave target on the MAIN thread, after
	// GfxStop already ran dxr_prov_session_stop (xrDestroySession released the
	// runtime's references into the view) — mirrors the #173 teardown ordering.
	// Both are safe no-ops if the other shape was used this session.
	displayxr_metal_destroy_app_overlay();     // built-player in-app overlay
	displayxr_metal_destroy_preview_window();  // editor / fallback window
	s_overlay_hwnd = nullptr;
#elif defined(__ANDROID__)
	// Android (#418 P3a): nothing to tear down — the runtime-hosted SurfaceView goes
	// with xrDestroySession (GfxStop). P3b destroys the provider-owned view here.
	s_overlay_hwnd = nullptr;
#else
	// Linux (#249): drop the plugin-owned overlay on the MAIN thread, after GfxStop
	// already ran dxr_prov_session_stop (xrDestroySession released the runtime's
	// surface on it) — same ordering rule as the #173 Windows / #204 macOS teardown.
	displayxr_linux_destroy_weave_window();
	s_overlay_hwnd = nullptr;
#endif
	prov_log("[DisplayXR-PROV] Lifecycle Stop\n");
}

void UNITY_INTERFACE_API
LifecycleShutdown(UnitySubsystemHandle handle, void *userData)
{
	(void)handle; (void)userData;
	prov_log("[DisplayXR-PROV] Lifecycle Shutdown\n");
}

} // namespace

#ifdef _WIN32
// ============================================================================
// (#242) Unity's adapter LUID, for displayxr_gpu_preference.cpp.
//
// The device getters above live in this file's anonymous namespace (internal
// linkage), so the GPU-preference TU can't call them directly — this is the
// narrow bridge. It only exposes WHICH adapter Unity landed on; classifying
// that adapter as integrated/discrete stays with the rest of the GPU-preference
// logic, mirroring the runtime's VRAM rule in one place.
//
// Valid from plugin load onward (Unity's graphics device exists before the XR
// loader's Initialize()). Returns 1 on success, 0 if no device is reachable.
// ============================================================================

extern "C" int dxr_prov_unity_adapter_luid(int32_t *out_high, uint32_t *out_low)
{
	if (!out_high || !out_low) return 0;
	*out_high = 0;
	*out_low = 0;

	// Ask only for the device of the API Unity is actually running. Asking a D3D11
	// editor for its D3D12 device is not silent: Unity answers with a red console error,
	// "d3d12: ID3D12Device is not created yet.", on every Play (the default Windows
	// graphics API on Unity 6.0 is D3D11). -1 = IUnityGraphics unavailable: try both,
	// as before.
	const int renderer = displayxr_unity_get_renderer();
	const bool try_d3d12 = renderer == kUnityGfxRendererD3D12 || renderer < 0;
	const bool try_d3d11 = renderer == kUnityGfxRendererD3D11 || renderer < 0;

	ID3D12Device *d12 = nullptr;
	ID3D12CommandQueue *q = nullptr;
	if (try_d3d12 && get_unity_d3d12(&d12, &q) && d12) {
		LUID luid = d12->GetAdapterLuid();
		*out_high = luid.HighPart;
		*out_low = luid.LowPart;
		return 1;
	}

	// D3D11 — commonly Unity's device filter denying D3D12 on integrated Intel (#240).
	ID3D11Device *d11 = nullptr;
	if (try_d3d11 && get_unity_d3d11(&d11) && d11) {
		IDXGIDevice *dxgi = nullptr;
		if (SUCCEEDED(d11->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi)) && dxgi) {
			IDXGIAdapter *ad = nullptr;
			if (SUCCEEDED(dxgi->GetAdapter(&ad)) && ad) {
				DXGI_ADAPTER_DESC desc = {};
				if (SUCCEEDED(ad->GetDesc(&desc))) {
					*out_high = desc.AdapterLuid.HighPart;
					*out_low = desc.AdapterLuid.LowPart;
					ad->Release();
					dxgi->Release();
					return 1;
				}
				ad->Release();
			}
			dxgi->Release();
		}
	}
	return 0;
}
#endif // _WIN32

// ============================================================================
// Registration entry — called from UnityPluginLoad / UnityPluginUnload.
// ============================================================================

extern "C" void displayxr_register_xr_display_provider(IUnityInterfaces *ifaces)
{
	s_ifaces = ifaces;
	if (!s_ifaces) return;
#ifdef _WIN32
	mirror_prewarm_configure_events(); // (#507 prewarm) plugin load = initialisation
#endif
	s_display = s_ifaces->Get<IUnityXRDisplayInterface>();
	if (!s_display) {
		prov_log("[DisplayXR-PROV] IUnityXRDisplayInterface unavailable\n");
		return;
	}

	UnityLifecycleProvider lifecycle;
	memset(&lifecycle, 0, sizeof(lifecycle));
	lifecycle.userData = nullptr;
	lifecycle.Initialize = LifecycleInitialize;
	lifecycle.Start = LifecycleStart;
	lifecycle.Stop = LifecycleStop;
	lifecycle.Shutdown = LifecycleShutdown;

	UnitySubsystemErrorCode rc =
	    s_display->RegisterLifecycleProvider(k_plugin_name, k_display_id, &lifecycle);
	prov_log(rc == kUnitySubsystemErrorCodeSuccess
	             ? "[DisplayXR-PROV] RegisterLifecycleProvider OK\n"
	             : "[DisplayXR-PROV] RegisterLifecycleProvider FAILED (manifest mismatch?)\n");
}

extern "C" void displayxr_unregister_xr_display_provider(void)
{
	s_display = nullptr;
	s_ifaces = nullptr;
}
