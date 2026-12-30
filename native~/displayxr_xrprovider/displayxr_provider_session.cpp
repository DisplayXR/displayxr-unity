// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0
//
// Runtime-facing OpenXR session for the custom Unity IUnityXRDisplay provider
// (epic #166, M1). See displayxr_provider_session.h for the design rationale.
//
// Lifts the proven runtime-load / instance / session / locate-views logic from
// displayxr_standalone.cpp, but binds the session to UNITY'S OWN D3D12 device
// (zero-copy) and creates an arraySize=2 (SPI) swapchain. Windows / D3D12 only.

#include "displayxr_provider_session.h"

#include <openxr/openxr.h>
#include "../displayxr_extensions.h"
#include "displayxr_cursor_depth_math.h" // pure cursor math (unit-tested)
#include "displayxr_provider_mcp.h" // XR_DXR_mcp_tools: app-registered MCP tools
#include "displayxr_provider_desktop.h" // XR_DXR_desktop_control: the app's agent operates the desktop
#include "displayxr_provider_hands.h" // XR_EXT_hand_tracking: 26-joint hands for the XR Hands subsystem
#include "displayxr_provider_input.h" // OpenXR actions: controllers + styluses as Unity InputDevices
#include "displayxr_provider_texture_target.h" // win32_window_binding v9: editor texture target (#471)
#include "displayxr_mirror_colour.h" // editor Game-view mirror colour policy (unit-tested, #480)
#include "../displayxr_shared_state.h" // displayxr_state_set_stereo_matrices (overlay hit-test)
#include "../displayxr_window_space_ui.h" // DXR_WSUI_MAX_SLOTS, get_pending_slot
#include <atomic>     // s_session_generation (#336)

#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <d3d11.h>   // D3D11 zero-copy backend (#195)
#include <d3d11_4.h> // ID3D11Multithread (shared-device weave protection, #195)
#include <dxgi1_4.h>
#include <dwmapi.h>  // DwmGetWindowAttribute — visible frame for the TargetDisplay fit

#pragma comment(lib, "advapi32.lib") // RegGetValueA — ActiveRuntime registry fallback (#173)
#pragma comment(lib, "dwmapi.lib")   // DwmGetWindowAttribute (MinGW: CMakeLists link_libraries)
#else
#include <dlfcn.h> // dlopen/dlsym runtime load (macOS mirror of LoadLibraryExA)
#if defined(__ANDROID__)
#include "../displayxr_android.h" // Khronos Android loader + session-thread ALooper (#418)
#endif
#include "../displayxr_metal.h" // weave-window NSView backing size (#204)
#define _strdup strdup
#include "displayxr_provider_gfx_metal.h" // Metal blit/texture glue (#204)
#endif

#include <mutex>
#include <deque> // s_poll_deferred
#ifdef _WIN32
extern "C" void displayxr_set_overlay_cursor_hidden(int hidden); // displayxr_win32.c
#endif
#ifdef __APPLE__
#include <pthread.h> // pthread_main_np (ps_pump_for_waiter)
#endif

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

// ============================================================================
// OpenXR loader negotiation types (inlined to avoid a loader-header dependency;
// identical to displayxr_standalone.cpp).
// ============================================================================

#define XR_LOADER_INTERFACE_STRUCT_LOADER_INFO     1
#define XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST 3
#define XR_CURRENT_LOADER_RUNTIME_VERSION          1

typedef struct XrNegotiateLoaderInfo {
	uint32_t structType;
	uint32_t structVersion;
	size_t   structSize;
	uint32_t minInterfaceVersion;
	uint32_t maxInterfaceVersion;
	XrVersion minApiVersion;
	XrVersion maxApiVersion;
} XrNegotiateLoaderInfo;

typedef struct XrNegotiateRuntimeRequest {
	uint32_t structType;
	uint32_t structVersion;
	size_t   structSize;
	uint32_t runtimeInterfaceVersion;
	XrVersion runtimeApiVersion;
	PFN_xrGetInstanceProcAddr getInstanceProcAddr;
} XrNegotiateRuntimeRequest;

typedef XrResult (*PFN_xrNegotiateLoaderRuntimeInterface)(
    const XrNegotiateLoaderInfo *loaderInfo,
    XrNegotiateRuntimeRequest *runtimeRequest);

#ifdef _WIN32
// ============================================================================
// XR_KHR_D3D12_enable types (inlined — avoids requiring XR_USE_GRAPHICS_API_D3D12).
// ============================================================================

#ifndef XR_TYPE_GRAPHICS_BINDING_D3D12_KHR
#define XR_TYPE_GRAPHICS_BINDING_D3D12_KHR      ((XrStructureType)1000028000)
#endif
#ifndef XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR
#define XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR       ((XrStructureType)1000028001)
#endif
#ifndef XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR
#define XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR ((XrStructureType)1000028002)
#endif

typedef struct XrGraphicsBindingD3D12KHR {
	XrStructureType type;
	const void *next;
	ID3D12Device *device;
	ID3D12CommandQueue *queue;
} XrGraphicsBindingD3D12KHR;

typedef struct XrSwapchainImageD3D12KHR {
	XrStructureType type;
	void *next;
	ID3D12Resource *texture;
} XrSwapchainImageD3D12KHR;

typedef struct XrGraphicsRequirementsD3D12KHR {
	XrStructureType type;
	void *next;
	LUID adapterLuid;
	D3D_FEATURE_LEVEL minFeatureLevel;
} XrGraphicsRequirementsD3D12KHR;

typedef XrResult (XRAPI_PTR *PFN_xrGetD3D12GraphicsRequirementsKHR)(
    XrInstance instance, XrSystemId systemId,
    XrGraphicsRequirementsD3D12KHR *graphicsRequirements);

// ============================================================================
// XR_KHR_D3D11_enable types (inlined — same convention as the D3D12 block above;
// avoids requiring XR_USE_GRAPHICS_API_D3D11). Used by the zero-copy D3D11 backend
// (#195): the session binds on Unity's ID3D11Device and the runtime's native D3D11
// compositor creates + weaves swapchain images on that device.
// ============================================================================

#ifndef XR_TYPE_GRAPHICS_BINDING_D3D11_KHR
#define XR_TYPE_GRAPHICS_BINDING_D3D11_KHR      ((XrStructureType)1000027000)
#endif
#ifndef XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR
#define XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR       ((XrStructureType)1000027001)
#endif
#ifndef XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR
#define XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR ((XrStructureType)1000027002)
#endif

typedef struct XrGraphicsBindingD3D11KHR {
	XrStructureType type;
	const void *next;
	ID3D11Device *device; // no queue — D3D11 uses the immediate context
} XrGraphicsBindingD3D11KHR;

typedef struct XrSwapchainImageD3D11KHR {
	XrStructureType type;
	void *next;
	ID3D11Texture2D *texture;
} XrSwapchainImageD3D11KHR;

typedef struct XrGraphicsRequirementsD3D11KHR {
	XrStructureType type;
	void *next;
	LUID adapterLuid;
	D3D_FEATURE_LEVEL minFeatureLevel;
} XrGraphicsRequirementsD3D11KHR;

typedef XrResult (XRAPI_PTR *PFN_xrGetD3D11GraphicsRequirementsKHR)(
    XrInstance instance, XrSystemId systemId,
    XrGraphicsRequirementsD3D11KHR *graphicsRequirements);
#endif // _WIN32 (D3D11/D3D12 KHR types; Metal types come from displayxr_extensions.h)

// Vulkan (#247 Windows, #249 Linux): the provider's VK backend lives in
// displayxr_provider_gfx_vulkan.cpp so vulkan.h never reaches this TU. All this TU
// needs is the swapchain-image struct to enumerate into, so declare a
// layout-compatible local mirror of XrSwapchainImageVulkan2KHR. VkImage is a
// VK_DEFINE_NON_DISPATCHABLE_HANDLE, i.e. a pointer on the 64-bit targets this
// backend builds for, so void* matches exactly.
//
// NOTE this block sits OUTSIDE the _WIN32 region above on purpose — the VK backend
// is Windows AND Linux, and burying these declarations in the D3D-types block was
// the first thing that broke the Linux build (#249).
#define XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR_PS ((XrStructureType)1000025001)
typedef struct XrSwapchainImageVulkanKHR_PS {
	XrStructureType type;
	void           *next;
	void           *image; // VkImage
} XrSwapchainImageVulkanKHR_PS;

// The VK glue's C entry points, forward-declared rather than #included for the same
// reason (the header pulls vulkan.h). Kept in sync with
// displayxr_xrprovider/displayxr_provider_gfx_vulkan.h.
#if defined(ENABLE_VULKAN)
extern "C" int  dxr_pvk_create_device(XrInstance, XrSystemId, PFN_xrGetInstanceProcAddr, void *);
extern "C" const void *dxr_pvk_session_binding(const void *next);
extern "C" void dxr_pvk_set_unity_objects(void *, void *, void *, uint32_t, void *);
extern "C" void dxr_pvk_set_swapchain_images(const void *, uint32_t, uint32_t, uint32_t,
                                             uint32_t, int64_t);
extern "C" int  dxr_pvk_create_bridge(int eye, uint32_t, uint32_t, uint32_t, int64_t);
extern "C" void *dxr_pvk_unity_image_ptr(int eye);
extern "C" int  dxr_pvk_copy_to_swapchain_image(int eye, uint32_t image_index);
extern "C" void dxr_pvk_signal_unity_done(void);
extern "C" int  dxr_pvk_copy_frame(int spi, uint32_t n_eyes, uint32_t image_index);
extern "C" void dxr_pvk_destroy(void);
extern "C" void dxr_pvk_destroy_device(void);
#if defined(__linux__) && !defined(__ANDROID__)
// Native-Wayland player: displayxr_provider_wl_capture.cpp + displayxr_linux_wayland.c.
#include "../displayxr_linux_wayland.h"
#include "../displayxr_linux_wayland_place.h" // DXR_WL_STARTUP_*, dxr_startup_placement_env_off
extern "C" void dxr_pvk_keep_instance_alive(void);
#endif
extern "C" int  dxr_pvk_device_ready(void);
// 2D overlay layers (#336). Kinds match DXR_PVK_OVERLAY_* in the VK header.
#define PS_PVK_OVERLAY_LOCAL2D 0
#define PS_PVK_OVERLAY_WSUI0   1 // wsui slot N is kind PS_PVK_OVERLAY_WSUI0 + N
extern "C" void dxr_pvk_overlay_set_swapchain_images(int kind, const void *, uint32_t, int64_t);
extern "C" int  dxr_pvk_overlay_create_bridge(int kind, uint32_t, uint32_t, int64_t);
extern "C" int  dxr_pvk_overlay_has_content(int kind);
extern "C" int  dxr_pvk_overlay_needs_copy(int kind);
extern "C" void dxr_pvk_overlay_request_copy(int kind);
extern "C" int  dxr_pvk_overlay_copy_to_swapchain_image(int kind, uint32_t image_index);
extern "C" void dxr_pvk_overlay_destroy(int kind);
extern "C" void *dxr_pvk_overlay_content_source(int kind);
#endif

// Bumped each time a session reaches READY. File-scope on purpose: s_ps is
// memset at every session start, and this must survive that to tell C# "this is a
// different session than the one you last saw" (#336, Vulkan overlay getters).
// Atomic: bumped on the thread that polls events, read by the C# main thread.
static std::atomic<uint32_t> s_session_generation{0};
static void s_session_serial_bump(void); // dxr_prov_session_serial (#418 P3b)
// XR_DXR_android_surface_binding (#418 P3b): advertised spec version (0 = absent),
// and whether THIS session was created with the provider's SurfaceView bound.
// File statics, not s_ps: they must not be wiped by the session-stop memset
// between the probe and the create.
#if defined(__ANDROID__)
static int  s_has_android_surface_binding = 0;
static bool s_android_surface_bound = false;
#endif

// Set if xrEndFrame rejects a frame that carried a Vulkan wsui layer: the runtime may
// not take window-space layers on this backend, and every further frame would be
// rejected WHOLE (black panel). It can't tell which layer was rejected, so it is reset
// at every session start rather than latched for the process (editor Play sessions).
static int s_wsui_vk_disabled = 0;

// ============================================================================
// Size constants
// ============================================================================

#define PS_MAX_SWAPCHAIN_IMAGES 4
#define PS_MAX_RENDERING_MODES  16
#define PS_MAX_VIEWS            8   // runtime may report max-mode count; we submit 2
#define PS_MAX_ZONES           4   // Unity kUnityXRMaxNumRenderPasses (SPI: 1 pass/zone)

// Additional 3D zone beyond the PRIMARY zone (#166 Phase B2). The primary zone
// (index 0) uses the top-level single-zone fields (swapchain/bridge/views/zone_*),
// which stay the validated Phase-B path. Each extra zone carries its OWN zone-sized
// swapchain + cross-device bridge(s) + located views + Unity render pass, so N 3D
// zones weave into N window-pixel rects (mirrors the runtime cube_zones handle test).
// Window-space UI (HUD) overlay layer (#67/#166): own overlay swapchain +
// cross-device bridge. C# (DisplayXRWindowSpaceUI) Graphics.CopyTexture's the
// canvas RT into bridge_unity each frame; submit copies bridge_own -> the acquired
// swapchain image (own device) and submits one window-space composition layer.
// One per wsui slot (#336 follow-up): several HUD components can be live at once.
#define PS_MAX_WSUI DXR_WSUI_MAX_SLOTS
typedef struct ProviderWsui {
	XrSwapchain swapchain;
	uint32_t    w, h, image_count;
	int64_t     format;
	int         swapchain_created;
	int         image_acquired;
	uint32_t    acquired_index;
	uint32_t        registered_w, registered_h; // bridge+swapchain sized for this
	uint32_t        vk_failed_w, vk_failed_h;   // Vulkan create failed at this size (#336)
#ifdef _WIN32
	XrSwapchainImageD3D12KHR images[PS_MAX_SWAPCHAIN_IMAGES];
	ID3D12Resource *bridge_own;    // own_device side (copy source)
	ID3D12Resource *bridge_unity;  // Unity-device side (C# CopyTexture target)
	HANDLE          bridge_handle;
	// D3D11 (#195): images on the runtime's device. `unity_tex` is the Unity-side
	// texture C# CopyTexture targets. PLAYER zero-copy: a plain Unity-device texture,
	// submit same-device-copies it into the acquired image. EDITOR bridge: the
	// Unity-opened side of a shared texture whose own-device side is `unity_tex_own`;
	// submit copies own->image on the own context.
	XrSwapchainImageD3D11KHR images_d3d11[PS_MAX_SWAPCHAIN_IMAGES];
	ID3D11Texture2D *unity_tex;
	ID3D11Texture2D *unity_tex_own;   // own-device side (editor bridge)
	HANDLE           unity_tex_handle;
#else
	// Metal (#206): arraySize=1 overlay swapchain images (id<MTLTexture> in .texture).
	// No cross-device bridge — the runtime compositor is on Unity's OWN MTLDevice, so
	// submit blits the C#-registered Unity id<MTLTexture> straight into the acquired
	// image (same device, session queue). Cousin of the projection sc_images_metal.
	XrSwapchainImageMetalKHR images_metal[PS_MAX_SWAPCHAIN_IMAGES];
#endif // _WIN32

} ProviderWsui;

typedef struct ProviderExtraZone {
	int      valid;
	uint32_t zone_id;
	int32_t  rect_x, rect_y, rect_w, rect_h;
	uint32_t rec_w, rec_h;                      // recommended view size (== swapchain size)

	XrSwapchain swapchain;
	int         swapchain_created;
	uint32_t    sc_width, sc_height, sc_image_count;
	int64_t     sc_format;
#ifdef _WIN32
	XrSwapchainImageD3D12KHR sc_images[PS_MAX_SWAPCHAIN_IMAGES];
	// D3D11 (#195): images on the runtime's device. `unity_tex` is the Unity-side
	// 2-slice texture Unity renders into (returned to C#). In PLAYER zero-copy it is a
	// plain Unity-device texture and submit same-device-copies it into the acquired
	// image. In EDITOR bridge mode it is the Unity-opened side of a shared texture whose
	// own-device side is `unity_tex_own`; submit copies own->image on the own context.
	XrSwapchainImageD3D11KHR sc_images_d3d11[PS_MAX_SWAPCHAIN_IMAGES];
	ID3D11Texture2D *unity_tex;
	ID3D11Texture2D *unity_tex_own;   // own-device side (editor bridge; copy source)
	HANDLE           unity_tex_handle;
#else
	// Metal (#206): zero-copy per-eye slice views of each arraySize=2 image (Unity
	// renders straight into them, no bridge/blit). Per-zone cousins of the primary's
	// sc_images_metal / eye_view_metal; PopulateNextFrameDesc rotates to acquired_index.
	XrSwapchainImageMetalKHR sc_images_metal[PS_MAX_SWAPCHAIN_IMAGES];
	void *eye_view_metal[PS_MAX_SWAPCHAIN_IMAGES][2];
	// What SPI wraps per image: the image itself, or (Gamma project, _SRGB swapchain) its
	// UNORM view, so Unity's encoded bytes land unconverted (ADR-044 / #347 / #358).
	void *unity_tex_metal[PS_MAX_SWAPCHAIN_IMAGES];
#endif
	int         image_acquired;
	uint32_t    acquired_index;

#ifdef _WIN32
	ID3D12Resource *bridge_own, *bridge_unity; HANDLE bridge_handle;              // SPI (2-slice)
	ID3D12Resource *bridge_own_eye[2], *bridge_unity_eye[2]; HANDLE bridge_handle_eye[2]; // MultiPass
#endif

	// Live tile realloc (#172): recreate this zone's swapchain+bridge when its rect
	// (recommended view size) changes. Debounced like the primary; needs_rewrap is a
	// latch consumed by the Unity side so it drops+rewraps this zone's texture(s).
	uint32_t    realloc_pending_w, realloc_pending_h;
	int         realloc_stable;
	int         needs_rewrap;

	DxrProvView views[2];
	uint32_t    view_count;
} ProviderExtraZone;

// ============================================================================
// Session state
// ============================================================================

typedef struct ProviderSession {
	void *runtime_lib;
	PFN_xrGetInstanceProcAddr gipa;

	XrInstance instance;
	XrSystemId system_id;
	XrSession  session;
	XrSpace    local_space;

	XrSessionState session_state;
	int  running;
	int  exit_requested;     // DXR_PROV_EXIT_* : EXITING → quit; session/instance loss → fall back to 2D
	int  session_ready;
	int  frame_begun;
	int  image_acquired;     // 1 between xrAcquire/Wait and xrRelease (guards double-acquire)
	uint32_t acquired_index;
	XrTime predicted_display_time;

	int has_view_rig;
	uint32_t view_rig_version; // advertised extensionVersion (>= 4: rig-scoped hand joints, #2189)
	int has_mx_ink;            // XR_LOGITECH_mx_ink_stylus_interaction advertised
	int input_mx_ink_enabled;  // ... and enabled on the instance (the app did not opt out of input)

	// Native-Wayland player: the runtime advertises XR_DXR_wayland_surface_binding,
	// and this session weaves into a sub-surface of the player's own window
	// (displayxr_linux_wayland.c). panel_connector: the 3D panel's output name
	// (XrDisplayDesktopInfoDXR.deviceName, e.g. "HDMI-1") to find it among the
	// Wayland outputs.
	int has_wayland_binding;
	int wl_weave;
	PFN_xrSetWaylandSurfaceGeometryDXR pfn_set_wl_geometry;
	char panel_connector[160]; // > deviceName[128]

	// XR_DXR_depth_budget (#318): the runtime's advisory REAR DEPTH BUDGET - how far
	// behind the display plane a transparent overlay may render right now, given what
	// the desktop behind it looks like. Detected in the probe, enabled on the instance,
	// chained on XrViewState::next beside XrViewDisplayRawDXR at every locate.
	// budget_live: the runtime stamped the struct this frame (so the value is real and
	// not our zero-init). rear_offset_world: farOffsetVH * vH resolved into WORLD
	// units - exactly what ps_compute_eye_clip adds to the eye's display-plane
	// distance. budget_state/_vh/_cue are diagnostics republished to C#.
	int has_depth_budget;

	// XR_EXT_hand_tracking (XR Hands subsystem, Runtime/Hands/). has_hand_tracking:
	// the runtime advertised the extension (probe) and it was enabled on the
	// instance. system_hand_tracking: XrSystemHandTrackingPropertiesEXT
	// .supportsHandTracking — whether an input provider with hand roles is actually
	// present (the runtime advertises the extension whenever it is built with it).
	// The trackers themselves live in displayxr_provider_hands.cpp.
	int has_hand_tracking;
	int system_hand_tracking;

	int budget_live;
	int budget_state;
	int budget_state_logged;   // last state a log line was emitted for; -1 = none yet
	int rear_offset_open_logged; // 1 while the last logged rear volume was non-zero
	float budget_far_offset_vh;
	float budget_cue_energy;
	float rear_offset_world;

	// App-reported content bounds (XR_DXR_depth_budget v2). World-space AABB in UNITY
	// coordinates, pushed every frame by the DisplayXRContentBounds component; the
	// submit path projects its 8 corners through every view and chains
	// XrContentBoundsDXR so the runtime measures only the desktop the content is
	// actually drawn over. content_bounds_valid == 0 -> nothing is chained and the
	// runtime judges the whole canvas (v1 behaviour), the documented fallback.
	int   content_bounds_valid;
	float content_bounds_min[3];
	float content_bounds_max[3];
	float content_bounds_margin;

	// App-reported content MASK (XR_DXR_depth_budget v3) - the silhouette rather
	// than a box around it. Written on Unity's main thread from the transparent
	// overlay's AsyncGPUReadback callback, read on the render thread at submit, so
	// every access goes through s_mask_mutex. The bytes are OWNED here: the C#
	// NativeArray backing the readback is valid only inside its callback, while
	// xrEndFrame runs later on another thread, so the setter reduces and copies
	// rather than retaining the caller's pointer.
	// depth_budget_version gates the whole path - an older runtime never sees the
	// struct, and falls back to the bounds rect it already understands.
	int      depth_budget_version;
	// XR_DXR_cursor_depth (ADR-046): the extensionVersion the runtime ADVERTISED (0 =
	// not advertised, extension not enabled). Every cursor decision gates on this
	// number, never on the mirror's SPEC_VERSION: v5 = the runtime draws (the
	// provider's minimum), v7 = measured disparity.
	uint32_t cursor_depth_version;
	uint8_t *content_mask;      // owned, mask_w * mask_h bytes, row-major, top-left
	uint32_t content_mask_w, content_mask_h;
	uint32_t content_mask_cap;  // allocated bytes
	int      content_mask_valid;
	// Render-thread-private copy handed to xrEndFrame. The runtime reads the cells
	// DURING that call, so the bytes must not move under it - but holding
	// s_mask_mutex across xrEndFrame would park Unity's main thread in the readback
	// callback for however long the compositor takes to weave and present. Copying
	// ~64 KB under a short lock instead costs microseconds and keeps the two threads
	// from ever waiting on each other.
	uint8_t *content_mask_submit;
	uint32_t content_mask_submit_cap;

	// XR_DXR_atlas_capture (#140): app-facing atlas screenshot (the 'I' key /
	// DisplayXRScreenshot). Detected in the probe, enabled on the instance, PFN
	// soft-resolved. Re-derived each session create — no reset preservation needed.
	int has_atlas_capture;

	// XR_DXR_mcp_tools: the app's own MCP tools (displayxr_provider_mcp.cpp). Detected in
	// the probe and enabled whenever advertised; the runtime gates it per call on the
	// machine's MCP capability, so enabling it costs nothing where MCP is off.
	int has_mcp_tools;

	// XR_DXR_desktop_control (ADR-056): the app's agent operates the desktop
	// (displayxr_provider_desktop.cpp). Enabled whenever advertised: enabling grants
	// nothing - every operation needs the user's consent for this app, requested
	// explicitly by the app (DisplayXRDesktop.Request). Holds the ADVERTISED spec
	// version (0 = not advertised): v2 adds screen capture, gated on it.
	uint32_t has_desktop_control;

	// XR_DXR_display_zones + XR_DXR_local_3d_zone (#166 Phase B). Detected in
	// session_start (probe) and enabled on the instance. Caps queried lazily on the
	// first frame a zone rect is set (needs a live session). zone_caps_ok: -1 untried,
	// 0 unsupported, 1 supported (maxZones3D>=1).
	int has_display_zones;
	int has_local_3d_zone;
	int zone_caps_ok;
	uint32_t zone_max_3d;
	PFN_xrGetDisplayZoneCapabilitiesDXR       pfn_get_zone_caps;
	PFN_xrGetDisplayZoneRecommendedViewSizeDXR pfn_get_zone_view_size;
	PFN_xrGetWorkspaceTileSizeDXR             pfn_get_workspace_tile_size;

	// Live workspace-tile canvas size in px (#225), polled from
	// xrGetWorkspaceTileSizeDXR. In shell/tile mode this is what the app should
	// author its window/zone/Local2D for (it follows the shell's 3D-window
	// resize, which a minimized tile's own backbuffer can't). 0 = not a tile /
	// not yet known → window path.
	uint32_t tile_px_w, tile_px_h;

	// App-supplied single 3D-zone rect (client-window px, top-left origin). When
	// valid + caps OK, the locate hook chains XrDisplayZoneDXR before the rig
	// (zone-scoped Kooima) and submit chains the same zone on the projection layer,
	// and the swapchain is sized to the zone's recommended view size. w<=0||h<=0
	// clears (full-window framing = the Phase A path). (Single-zone first;
	// generalized to N in a follow-up.)
	int      zone_valid;
	uint32_t zone_id;
	int32_t  zone_x, zone_y, zone_w, zone_h;
	uint32_t zone_rec_w, zone_rec_h; // recommended view size for zone_[wh]

	// Additional 3D zones beyond the primary (#166 Phase B2). extra_zone_count is the
	// number of ACTIVE entries; total 3D zones = 1 (primary) + extra_zone_count.
	// Capped so total zones <= PS_MAX_ZONES (Unity render-pass limit).
	ProviderExtraZone extra_zones[PS_MAX_ZONES - 1];
	uint32_t          extra_zone_count;

	// Graphics backend for this session (#195). DXR_GFX_D3D12 = own-device + shared
	// bridge; DXR_GFX_D3D11 = zero-copy on Unity's ID3D11Device (no own device, no
	// bridge). Selected in dxr_prov_session_start; preserved across the memset there.
	DxrGfxKind          graphics_api;
	// D3D11 sub-mode (#195 editor bridge): 1 = own-device bridge (editor Play Mode),
	// 0 = zero-copy on Unity's device (built player). Selected in session_start from
	// dxr_prov_get_dedicated_window() (the editor selector). Only meaningful on D3D11.
	int                 d3d11_bridge;

	// Weave-target window handle (HWND on Windows; NSView* or NULL on macOS).
	void               *overlay_hwnd;

#ifdef __APPLE__
	// Metal (#202/#204): Unity's MTLDevice and the provider-created session
	// MTLCommandQueue on it (the runtime's in-process compositor encodes on this
	// queue — client-owned, like the D3D11 zero-copy binding). Retained/released
	// by the Metal glue TU; stored as void* so this TU stays plain C++.
	void               *metal_device; // id<MTLDevice>
	void               *metal_queue;  // id<MTLCommandQueue>
#endif

#ifdef _WIN32
	// Unity's D3D12 device — used ONLY to open the shared bridge (NOT to bind the
	// session; see own_device below). NULL on the D3D11 path.
	ID3D12Device       *unity_device;
	// Unity's D3D11 device (zero-copy #195): the session binds DIRECTLY on this and
	// the runtime allocates + weaves swapchain images on it. NULL on the D3D12 path.
	ID3D11Device        *unity_d3d11_device;
	ID3D11DeviceContext *unity_d3d11_context; // Unity's immediate context (flush before weave)

	// The session's OWN D3D12 device (matched to the runtime adapter LUID). The
	// runtime allocates its swapchain on THIS device. (Binding to Unity's device
	// crashed with device-removed — cross-device raw pointers are invalid.)
	ID3D12Device              *own_device;
	ID3D12CommandQueue        *own_queue;
	ID3D12CommandAllocator    *own_cmd_alloc;
	ID3D12GraphicsCommandList *own_cmd_list;
	ID3D12Fence               *own_fence;
	HANDLE                     own_fence_event;
	UINT64                     own_fence_value;

	// Cross-device 2-slice-array bridge: SHARED on own_device, opened on Unity's
	// device. Unity renders both eyes into it; we copy it into the acquired
	// runtime swapchain image (both slices) each frame.
	ID3D12Resource            *bridge_own;     // own_device side (copy source)
	ID3D12Resource            *bridge_unity;   // Unity-device side (Unity renders here)
	HANDLE                     bridge_handle;

	// MultiPass (BiRP) bridges. The IUnityXRDisplay contract is "one texture per
	// render pass", and textureArraySlice is "Only valid if single-pass rendering
	// mode is active" (IUnityXRDisplay.h) — so a 2-pass MultiPass eye CANNOT target
	// a slice of a shared array (that was the failed black+white-blocks attempt).
	// Instead each eye gets its OWN single-slice bridge: Unity renders eye 0/1 into
	// bridge_unity_eye[0/1]; submit copies bridge_own_eye[0/1] into swapchain slices
	// 0/1 (the runtime still gets its 2-slice array swapchain). Unused in SPI mode.
	ID3D12Resource            *bridge_own_eye[2];
	ID3D12Resource            *bridge_unity_eye[2];
	HANDLE                     bridge_handle_eye[2];
#endif // _WIN32

	// Render mode: 1 = Single-Pass-Instanced (1 pass × 2 over the 2-slice array
	// bridge); 0 = MultiPass (2 pass × 1 over the per-eye bridges). Set from C#
	// (dxr_prov_set_single_pass) BEFORE the session starts — URP+Win+D3D12 → SPI,
	// BiRP/other → MultiPass. single_pass_set distinguishes "C# chose" from the
	// zero-initialized default; readers fall back to SPI (current behavior) when
	// unset. Preserved across the session_start memset (like runtime_lib).
	int single_pass;
	int single_pass_set;

	// Transparent background (#166 Phase A): when the app requests it AND the
	// runtime advertises ALPHA_BLEND, the win32 binding sets
	// transparentBackgroundEnabled and xrEndFrame submits with ALPHA_BLEND (the
	// DComp overlay is already WS_EX_NOREDIRECTIONBITMAP). Set from C#
	// (dxr_prov_set_transparent_background) BEFORE the session starts; preserved
	// across the session_start memset like single_pass. alpha_blend_supported is
	// probed per-session in session_start (reset OK).
	int transparent_requested;
	int alpha_blend_supported;

#ifdef _WIN32
	// Unity's command queue + a SHARED cross-device fence so the own-device
	// bridge→swapchain copy waits for Unity's render into the bridge to FINISH.
	// Without it the copy races ahead of Unity's writes and reads empty texels
	// (black). Unity's queue signals shared_fence_unity after its render; the own
	// queue GPU-waits on shared_fence_own (same shared fence) before copying.
	ID3D12CommandQueue        *unity_queue;
	ID3D12Fence               *shared_fence_own;
	ID3D12Fence               *shared_fence_unity;
	HANDLE                     shared_fence_handle;
	UINT64                     sync_val;

	// --- D3D11 own-device bridge (#195 editor Play Mode; d3d11_bridge==1) ----------
	// A SEPARATE ID3D11Device on Unity's adapter (= the dGPU, matching the Leia SR
	// weaver). The session binds on it, so Unity's editor GameView present never
	// shares the weaver's device (the Optimus cross-present deadlock the zero-copy
	// editor path hit). Mirrors the D3D12 own_device + shared bridge + shared fence,
	// but with a legacy D3D11_RESOURCE_MISC_SHARED texture (NT-handle would force a
	// keyed mutex Unity never Acquire/Releases) + a shared ID3D11Fence (D3D11.4) for
	// the cross-device copy ordering (coarse EVENT-query flush fallback).
	ID3D11Device        *own_d3d11_device;
	ID3D11DeviceContext *own_d3d11_context;   // own-device immediate context (does the copy)
	ID3D11Fence         *d3d11_fence_own;      // shared fence, own side (D3D11.4)
	ID3D11Fence         *d3d11_fence_unity;    // shared fence, opened on Unity's device
	HANDLE               d3d11_fence_handle;
	UINT64               d3d11_sync_val;
	int                  d3d11_use_fence;      // 1 = ID3D11Device5 fence path, 0 = coarse flush
	// Primary 2-slice shared bridge (SPI). own creates + Unity opens.
	ID3D11Texture2D     *d3d11_bridge_own;     // own-device side (copy source)
	ID3D11Texture2D     *d3d11_bridge_unity;   // Unity-device side (C# renders both eyes here)
	HANDLE               d3d11_bridge_handle;
	// MultiPass (BiRP) per-eye targets (#195): one single-slice texture per eye (one
	// texture per render pass; textureArraySlice is SPI-only per the IUnityXRDisplay
	// contract — mirrors the D3D12 bridge_*_eye[2] arrays). d3d11_bridge_unity_eye[e]
	// is the render target Unity draws into in BOTH sub-modes (editor bridge = the
	// Unity-opened shared side; zero-copy player = a plain Unity-device texture);
	// d3d11_bridge_own_eye[e] is the editor bridge's own-device copy source (NULL in
	// zero-copy). submit copies each eye into swapchain array slice 0/1.
	ID3D11Texture2D     *d3d11_bridge_own_eye[2];
	ID3D11Texture2D     *d3d11_bridge_unity_eye[2];
	HANDLE               d3d11_bridge_handle_eye[2]; // closed at alloc; stays NULL
#endif // _WIN32

	DxrProvDisplayInfo display_info;
	// (#266) Panel position on the Windows virtual desktop, signed PHYSICAL px as a
	// per-monitor-aware process sees them. Valid only against a runtime advertising
	// XR_DXR_display_info v16+.
	int32_t desktop_origin_x, desktop_origin_y;
	uint32_t desktop_w, desktop_h; // panel extent (v18 only; 0 = unknown)
	int     desktop_origin_valid;
	// (#266 / v18) desktop_origin_valid says the runtime gave us AN origin; this says
	// it CONFIRMED a 3D panel is there (XrDisplayDesktopInfoDXR::isPanelConfirmed). v16
	// answers the first and not the second, so a v16 runtime leaves this 0 and the move
	// is gated on origin-valid alone (unchanged v16 behaviour). Against v18 the move is
	// gated on confirmation, so an unconfirmed fallback rect (sim_display, runtime#715)
	// no longer drags the window onto the primary. -1 = not answered (runtime < v18).
	int     panel_confirmed;   // 1 confirmed, 0 fallback rect, -1 no v18 answer

	// Rendering modes
	XrDisplayRenderingModeInfoDXR modes[PS_MAX_RENDERING_MODES];
	uint32_t mode_count;

	// SPI swapchain. arraySize is ALWAYS 2 (Unity's stereo topology is fixed at
	// subsystem start — rendering into fewer slices would overlap the two eyes into
	// one → ghosting). Hardware 2D is handled by SUBMITTING only sc_view_count views
	// (the first slice), not by shrinking the array (#172 P4). sc_view_count = the
	// active mode's view count (1 = 2D single tile, 2 = 3D stereo).
	XrSwapchain swapchain;
	uint32_t    sc_width, sc_height, sc_array, sc_image_count;
	uint32_t    sc_view_count;   // views to SUBMIT (1=2D, 2=3D); arraySize stays 2
	int64_t     sc_format;
#ifdef _WIN32
	XrSwapchainImageD3D12KHR sc_images[PS_MAX_SWAPCHAIN_IMAGES];
	// D3D11 zero-copy (#195): the runtime creates these swapchain images (arraySize=2)
	// on Unity's device; the provider wraps them DIRECTLY via CreateTexture (no bridge).
	// Parallel to sc_images; only one array is populated per session (by graphics_api).
	XrSwapchainImageD3D11KHR sc_images_d3d11[PS_MAX_SWAPCHAIN_IMAGES];
#endif
#ifdef __APPLE__
	// Metal (#202/#204): swapchain images on Unity's MTLDevice (the runtime's
	// in-process compositor is client-device, like the D3D11 zero-copy path).
	// Parallel to sc_images/sc_images_d3d11 — only one array populated per session.
	XrSwapchainImageMetalKHR sc_images_metal[PS_MAX_SWAPCHAIN_IMAGES];
	// ZERO-COPY MultiPass (#204): per-image per-eye single-slice VIEWS of the
	// arraySize=2 swapchain images (id<MTLTexture>, retained by the Metal glue).
	// Unity renders each eye straight into its slice — NO provider blit: a
	// provider blit CB touching session textures crashes the Unity editor's
	// Metal GfxDeviceWorker (CreateMainTextureForRS/DestroyRenderSurfaceDesc
	// NULL deref — lldb-verified, bring-up runs 7-18). Encoder-less signal/wait
	// CBs are safe (run 19) and provide the render→weave order.
	void *eye_view_metal[PS_MAX_SWAPCHAIN_IMAGES][2];
	// SPI wraps these whole arraySize=2 textures: the image itself, or its UNORM view when a
	// Gamma project renders into an _SRGB swapchain (ADR-044 / #358). Same lifetime as above.
	void *unity_tex_metal[PS_MAX_SWAPCHAIN_IMAGES];
#endif
	int         swapchain_created;

	// Live tile realloc (#172): the primary swapchain+bridge are recreated to track
	// the live per-view target (window(client)×scaleXY, or the 3D-zone recommended
	// view size) when it changes — resize / split-drag / mode-switch. Debounced so an
	// interactive resize drag reallocs once on settle, not every frame.
	uint32_t    realloc_pending_w, realloc_pending_h; // last-seen target awaiting stability
	int         realloc_stable;                        // consecutive frames the target held

	// Window-space UI (HUD) layers, one per wsui slot — see ProviderWsui.
	ProviderWsui wsui[PS_MAX_WSUI];

	// Local2D layer (#166 Phase B, XR_DXR_local_3d_zone) — post-weave 2D content at a
	// client-window PIXEL rect (the 2D band). Same cross-device-bridge shape as wsui,
	// but submitted as XrCompositionLayerLocal2DDXR with a pixel rect (not fractional).
	XrSwapchain l2d_swapchain;
	uint32_t    l2d_w, l2d_h, l2d_image_count;
	int64_t     l2d_format;
	int         l2d_swapchain_created;
	uint32_t        l2d_registered_w, l2d_registered_h;
#ifdef _WIN32
	XrSwapchainImageD3D12KHR l2d_images[PS_MAX_SWAPCHAIN_IMAGES];
	ID3D12Resource *l2d_bridge_own;
	ID3D12Resource *l2d_bridge_unity;
	HANDLE          l2d_bridge_handle;
	// D3D11 (#195): same shape as the wsui D3D11 fields above (zero-copy plain tex, or
	// editor-bridge shared tex with an own-device side + handle).
	XrSwapchainImageD3D11KHR l2d_images_d3d11[PS_MAX_SWAPCHAIN_IMAGES];
	ID3D11Texture2D *l2d_unity_tex;
	ID3D11Texture2D *l2d_unity_tex_own;   // own-device side (editor bridge)
	HANDLE           l2d_unity_tex_handle;
#else
	// Metal (#206): arraySize=1 overlay swapchain images (id<MTLTexture> in .texture).
	// No cross-device bridge — the compositor is on Unity's OWN MTLDevice, so submit
	// blits the C#-registered Unity id<MTLTexture> straight into the acquired image
	// (same device, session queue). Cousin of wsui_images_metal.
	XrSwapchainImageMetalKHR l2d_images_metal[PS_MAX_SWAPCHAIN_IMAGES];
#endif // _WIN32
	int32_t         l2d_rect_x, l2d_rect_y, l2d_rect_w, l2d_rect_h; // dest, client px
	int             l2d_rect_set;
	uint32_t        l2d_vk_failed_w, l2d_vk_failed_h; // Vulkan create failed at this size (#336)

	// Per-frame located views (render-ready)
	DxrProvView views[DXR_PROV_MAX_VIEWS];
	uint32_t    view_count;

	// Tunables / pose pushed from the rig
	float ipd_factor, parallax_factor, perspective_factor, virtual_display_height;
	float inv_convergence_distance, fov_override, near_z, far_z;
	int   camera_centric;
	int   camera_depth_scaling; // #496: camera rig eye scale follows convergence (ps_camera_rig_m2v)
	int   tunables_set;
	XrPosef display_pose;
	int     display_pose_set;

	// Active mode + per-frame render rect (Bucket B: window×scaleXY adaptive)
	uint32_t active_mode_index;
	uint32_t render_w, render_h;

	// Event latches (Bucket C: atomic read-and-clear, pumped by poll_events)
	int      ev_mode_changed;  uint32_t ev_mode_prev, ev_mode_cur;
	int      ev_hw_changed;     int ev_hw3d;
	int      ev_track_changed;  int ev_track_is_tracking, ev_track_mode;

	// Resolved function pointers
	PFN_xrGetSystem                   pfn_get_system;
	PFN_xrGetSystemProperties         pfn_get_system_properties;
	PFN_xrCreateSession               pfn_create_session;
	PFN_xrDestroySession              pfn_destroy_session;
	PFN_xrCreateReferenceSpace        pfn_create_reference_space;
	PFN_xrEnumerateSwapchainFormats   pfn_enumerate_swapchain_formats;
	PFN_xrCreateSwapchain             pfn_create_swapchain;
	PFN_xrDestroySwapchain            pfn_destroy_swapchain;
	PFN_xrEnumerateSwapchainImages    pfn_enumerate_swapchain_images;
	PFN_xrAcquireSwapchainImage       pfn_acquire_swapchain_image;
	PFN_xrWaitSwapchainImage          pfn_wait_swapchain_image;
	PFN_xrReleaseSwapchainImage       pfn_release_swapchain_image;
	PFN_xrWaitFrame                   pfn_wait_frame;
	PFN_xrBeginFrame                  pfn_begin_frame;
	PFN_xrEndFrame                    pfn_end_frame;
	PFN_xrLocateViews                 pfn_locate_views;
	PFN_xrPollEvent                   pfn_poll_event;
	PFN_xrBeginSession                pfn_begin_session;
	PFN_xrEndSession                  pfn_end_session;
	PFN_xrDestroyInstance             pfn_destroy_instance;
	PFN_xrEnumerateEnvironmentBlendModes    pfn_enumerate_blend_modes;    // transparency
	PFN_xrEnumerateDisplayRenderingModesDXR pfn_enumerate_modes;          // optional
	PFN_xrRequestDisplayRenderingModeDXR    pfn_request_rendering_mode;   // optional
	PFN_xrRequestDisplayModeDXR             pfn_request_display_mode;     // optional
	PFN_xrRequestEyeTrackingModeDXR         pfn_request_eye_tracking_mode;// optional
	PFN_xrCaptureAtlasDXR                    pfn_capture_atlas;            // #140, optional
} ProviderSession;

static ProviderSession s_ps;

// Defined with the rest of the content-mask code further down; declared here because
// the two s_ps resets (session start's re-seed and session stop) sit above it and
// must release the mask allocation before memset drops the pointer.
static void ps_free_content_mask(void);
static DxrProvLogCallback s_log_cb = NULL;

void dxr_prov_set_log_callback(DxrProvLogCallback cb) { s_log_cb = cb; }

// Append a line to %TEMP%\displayxr_prov_native.log ($TMPDIR on macOS; native
// stderr also lands in Editor.log there). Unity's Player.log does not capture a
// native plugin's stderr, so route provider diagnostics to a file we can read
// after a run (M1 bring-up aid). Shared by the provider TU via dxr_prov_file_log.
extern "C" void dxr_prov_file_log(const char *s)
{
#if defined(__ANDROID__)
	// Android (#418): neither a /tmp file nor stderr is visible there — logcat is
	// the sink (tag "DisplayXRUnity"). Every provider logger funnels through here.
	dxr_android_log(s);
	return;
#endif
#ifdef _WIN32
	char path[MAX_PATH];
	DWORD n = GetTempPathA(MAX_PATH, path);
	if (n == 0 || n > MAX_PATH - 32) return;
	strncat(path, "displayxr_prov_native.log", MAX_PATH - strlen(path) - 1);
#else
	char path[1024];
	const char *tmp = getenv("TMPDIR");
	if (!tmp || !tmp[0]) tmp = "/tmp/";
	snprintf(path, sizeof(path), "%s%sdisplayxr_prov_native.log", tmp,
	         tmp[strlen(tmp) - 1] == '/' ? "" : "/");
#endif
	FILE *f = fopen(path, "a");
	if (!f) return;
	fputs(s, f);
	fclose(f);
}

static void ps_log(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
#if !defined(__ANDROID__) // Android: stderr goes nowhere; dxr_prov_file_log -> logcat
	fputs(buf, stderr);
#endif
#ifdef _WIN32
	OutputDebugStringA(buf);
#endif
	dxr_prov_file_log(buf);
	if (s_log_cb) s_log_cb(buf);
}

// ============================================================================
// Runtime load helpers (mirrors displayxr_standalone.cpp)
// ============================================================================

static char *ps_parse_library_path(const char *json_path)
{
	FILE *f = fopen(json_path, "r");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *buf = (char *)malloc(len + 1);
	if (!buf) { fclose(f); return NULL; }
	fread(buf, 1, len, f);
	buf[len] = '\0';
	fclose(f);

	const char *key = "\"library_path\"";
	char *pos = strstr(buf, key);
	if (!pos) { free(buf); return NULL; }
	pos += strlen(key);
	while (*pos == ' ' || *pos == '\t' || *pos == '\n' || *pos == '\r' || *pos == ':') pos++;
	if (*pos != '"') { free(buf); return NULL; }
	pos++;
	char *end = strchr(pos, '"');
	if (!end) { free(buf); return NULL; }
	size_t path_len = end - pos;
	char *result = (char *)malloc(path_len + 1);
	memcpy(result, pos, path_len);
	result[path_len] = '\0';
	free(buf);
	return result;
}

static char *ps_resolve_library_path(const char *json_path, const char *lib_path)
{
	if (lib_path[0] == '/' || (lib_path[0] && lib_path[1] == ':'))
		return _strdup(lib_path);
	const char *last_sep = strrchr(json_path, '/');
	const char *last_bsep = strrchr(json_path, '\\');
	if (last_bsep && (!last_sep || last_bsep > last_sep)) last_sep = last_bsep;
	size_t dir_len = last_sep ? (size_t)(last_sep - json_path + 1) : 0;
	size_t lib_len = strlen(lib_path);
	char *result = (char *)malloc(dir_len + lib_len + 1);
	if (dir_len > 0) memcpy(result, json_path, dir_len);
	memcpy(result + dir_len, lib_path, lib_len);
	result[dir_len + lib_len] = '\0';
	return result;
}

#ifdef _WIN32
// Read the OpenXR ActiveRuntime manifest path from a registry root (HKCU/HKLM).
// Returns a heap copy or NULL. Mirrors the OpenXR loader's registry convention.
static char *ps_read_active_runtime(HKEY root)
{
	char path[1024];
	DWORD sz = sizeof(path);
	LSTATUS rc = RegGetValueA(root, "SOFTWARE\\Khronos\\OpenXR\\1",
	                          "ActiveRuntime", RRF_RT_REG_SZ, NULL, path, &sz);
	if (rc == ERROR_SUCCESS && path[0]) return _strdup(path);
	return NULL;
}
#endif

#if defined(__linux__) && !defined(__ANDROID__)
// Return a heap copy of <dir>/openxr/1/active_runtime.json if that file exists,
// else NULL. `dir` need not be NUL-terminated; an empty dir is skipped.
static char *ps_try_active_runtime(const char *dir, size_t dir_len)
{
	if (!dir || dir_len == 0) return NULL;
	char path[1024];
	int n = snprintf(path, sizeof(path), "%.*s/openxr/1/active_runtime.json",
	                 (int)dir_len, dir);
	if (n < 0 || (size_t)n >= sizeof(path)) return NULL;
	FILE *f = fopen(path, "r");
	if (!f) return NULL;
	fclose(f);
	return _strdup(path);
}

// OpenXR loader Linux search order for the active runtime manifest:
// $XDG_CONFIG_HOME (default $HOME/.config), then each $XDG_CONFIG_DIRS entry in
// order (default /etc/xdg), then /etc. /usr/local/share is checked last for
// backward compatibility. Keep in step with DisplayXRRuntime.FindLinuxActiveRuntime.
static char *ps_find_linux_active_runtime(void)
{
	char *found = NULL;
	char home_config[1024];
	const char *config_home = getenv("XDG_CONFIG_HOME");
	if (!config_home || !config_home[0]) {
		config_home = NULL;
		const char *home = getenv("HOME");
		if (home && home[0]) {
			int n = snprintf(home_config, sizeof(home_config), "%s/.config", home);
			if (n > 0 && (size_t)n < sizeof(home_config)) config_home = home_config;
		}
	}
	if (config_home && (found = ps_try_active_runtime(config_home, strlen(config_home))))
		return found;

	const char *config_dirs = getenv("XDG_CONFIG_DIRS");
	if (!config_dirs || !config_dirs[0]) config_dirs = "/etc/xdg";
	for (const char *p = config_dirs;;) {
		const char *sep = strchr(p, ':');
		size_t len = sep ? (size_t)(sep - p) : strlen(p);
		if ((found = ps_try_active_runtime(p, len))) return found;
		if (!sep) break;
		p = sep + 1;
	}

	if ((found = ps_try_active_runtime("/etc", strlen("/etc")))) return found;
	return ps_try_active_runtime("/usr/local/share", strlen("/usr/local/share"));
}
#endif

// Resolve the active runtime manifest path: explicit arg → XR_RUNTIME_JSON →
// installed-runtime fallback (#173): the Windows registry ActiveRuntime, on
// Linux the OpenXR loader's XDG search order (#330, ps_find_linux_active_runtime),
// or on macOS the fixed /usr/local/share/openxr/1/active_runtime.json (the only
// path the macOS OpenXR loader convention checks). The fallback lets the provider
// find the INSTALLED runtime with no env var; a newer dev runtime still needs
// XR_RUNTIME_JSON (checked first). The loader passes NULL for the explicit
// path, so GfxStart → session_start relies on this resolver.
static char *ps_resolve_runtime_json(const char *explicit_path)
{
	if (explicit_path && explicit_path[0]) return _strdup(explicit_path);
	const char *env = getenv("XR_RUNTIME_JSON");
	if (env && env[0]) return _strdup(env);
#ifdef _WIN32
	// HKCU (per-user override) takes precedence over HKLM (machine install), same
	// order as the OpenXR loader.
	char *reg = ps_read_active_runtime(HKEY_CURRENT_USER);
	if (!reg) reg = ps_read_active_runtime(HKEY_LOCAL_MACHINE);
	if (reg) {
		ps_log("[DisplayXR-PROV] runtime JSON from registry ActiveRuntime: %s\n", reg);
		return reg;
	}
#elif defined(__linux__) && !defined(__ANDROID__)
	char *found = ps_find_linux_active_runtime();
	if (found) {
		ps_log("[DisplayXR-PROV] runtime JSON from installed active_runtime: %s\n", found);
		return found;
	}
#else
	const char *fixed = "/usr/local/share/openxr/1/active_runtime.json";
	FILE *f = fopen(fixed, "r");
	if (f) {
		fclose(f);
		ps_log("[DisplayXR-PROV] runtime JSON from installed active_runtime: %s\n", fixed);
		return _strdup(fixed);
	}
#endif
	return NULL;
}

// XrInstanceProperties.runtimeVersion of the loaded runtime (0 = unknown). Read by
// ps_runtime_format_honest (#347).
static uint64_t s_runtime_version = 0;

#define PS_RESOLVE(name, field, type) do { \
	PFN_xrVoidFunction _fn = NULL; \
	s_ps.gipa(s_ps.instance, name, &_fn); \
	s_ps.field = (type)_fn; \
	if (!s_ps.field) { ps_log("[DisplayXR-PROV] Failed to resolve %s\n", name); return 0; } \
} while (0)

static int ps_resolve_functions(void)
{
	PS_RESOLVE("xrGetSystem", pfn_get_system, PFN_xrGetSystem);
	PS_RESOLVE("xrGetSystemProperties", pfn_get_system_properties, PFN_xrGetSystemProperties);
	PS_RESOLVE("xrCreateSession", pfn_create_session, PFN_xrCreateSession);
	PS_RESOLVE("xrDestroySession", pfn_destroy_session, PFN_xrDestroySession);
	PS_RESOLVE("xrCreateReferenceSpace", pfn_create_reference_space, PFN_xrCreateReferenceSpace);
	PS_RESOLVE("xrEnumerateSwapchainFormats", pfn_enumerate_swapchain_formats, PFN_xrEnumerateSwapchainFormats);
	PS_RESOLVE("xrCreateSwapchain", pfn_create_swapchain, PFN_xrCreateSwapchain);
	PS_RESOLVE("xrDestroySwapchain", pfn_destroy_swapchain, PFN_xrDestroySwapchain);
	PS_RESOLVE("xrEnumerateSwapchainImages", pfn_enumerate_swapchain_images, PFN_xrEnumerateSwapchainImages);
	PS_RESOLVE("xrAcquireSwapchainImage", pfn_acquire_swapchain_image, PFN_xrAcquireSwapchainImage);
	PS_RESOLVE("xrWaitSwapchainImage", pfn_wait_swapchain_image, PFN_xrWaitSwapchainImage);
	PS_RESOLVE("xrReleaseSwapchainImage", pfn_release_swapchain_image, PFN_xrReleaseSwapchainImage);
	PS_RESOLVE("xrWaitFrame", pfn_wait_frame, PFN_xrWaitFrame);
	PS_RESOLVE("xrBeginFrame", pfn_begin_frame, PFN_xrBeginFrame);
	PS_RESOLVE("xrEndFrame", pfn_end_frame, PFN_xrEndFrame);
	PS_RESOLVE("xrLocateViews", pfn_locate_views, PFN_xrLocateViews);
	PS_RESOLVE("xrPollEvent", pfn_poll_event, PFN_xrPollEvent);
	PS_RESOLVE("xrBeginSession", pfn_begin_session, PFN_xrBeginSession);
	PS_RESOLVE("xrEndSession", pfn_end_session, PFN_xrEndSession);
	PS_RESOLVE("xrDestroyInstance", pfn_destroy_instance, PFN_xrDestroyInstance);
	PS_RESOLVE("xrEnumerateEnvironmentBlendModes", pfn_enumerate_blend_modes, PFN_xrEnumerateEnvironmentBlendModes);
	// Optional EXT (XR_DXR_display_info mode/eye-tracking control) — soft-resolve;
	// OK if absent (older runtime → the C# mode UI/events simply stay inert).
	{
		PFN_xrVoidFunction _fn = NULL;
		s_ps.gipa(s_ps.instance, "xrEnumerateDisplayRenderingModesDXR", &_fn);
		s_ps.pfn_enumerate_modes = (PFN_xrEnumerateDisplayRenderingModesDXR)_fn;
		_fn = NULL;
		s_ps.gipa(s_ps.instance, "xrRequestDisplayRenderingModeDXR", &_fn);
		s_ps.pfn_request_rendering_mode = (PFN_xrRequestDisplayRenderingModeDXR)_fn;
		_fn = NULL;
		s_ps.gipa(s_ps.instance, "xrRequestDisplayModeDXR", &_fn);
		s_ps.pfn_request_display_mode = (PFN_xrRequestDisplayModeDXR)_fn;
		_fn = NULL;
		s_ps.gipa(s_ps.instance, "xrRequestEyeTrackingModeDXR", &_fn);
		s_ps.pfn_request_eye_tracking_mode = (PFN_xrRequestEyeTrackingModeDXR)_fn;
		// Zones (#166 Phase B) — soft-resolve; inert on older runtimes.
		_fn = NULL;
		s_ps.gipa(s_ps.instance, "xrGetDisplayZoneCapabilitiesDXR", &_fn);
		s_ps.pfn_get_zone_caps = (PFN_xrGetDisplayZoneCapabilitiesDXR)_fn;
		_fn = NULL;
		s_ps.gipa(s_ps.instance, "xrGetDisplayZoneRecommendedViewSizeDXR", &_fn);
		s_ps.pfn_get_zone_view_size = (PFN_xrGetDisplayZoneRecommendedViewSizeDXR)_fn;
		// Live workspace-tile canvas size (#225, display_zones spec v2) — soft-
		// resolve; NULL on an older runtime → the window/GetClientRect path is used.
		_fn = NULL;
		s_ps.gipa(s_ps.instance, "xrGetWorkspaceTileSizeDXR", &_fn);
		s_ps.pfn_get_workspace_tile_size = (PFN_xrGetWorkspaceTileSizeDXR)_fn;
		// Atlas capture (#140) — soft-resolve; inert if the runtime lacks it.
		_fn = NULL;
		s_ps.gipa(s_ps.instance, "xrCaptureAtlasDXR", &_fn);
		s_ps.pfn_capture_atlas = (PFN_xrCaptureAtlasDXR)_fn;
	}
	// Runtime version — decides whether the runtime is format-honest (#347, ADR-044).
	{
		PFN_xrVoidFunction _fn = NULL;
		s_ps.gipa(s_ps.instance, "xrGetInstanceProperties", &_fn);
		s_runtime_version = 0;
		XrInstanceProperties ip = {XR_TYPE_INSTANCE_PROPERTIES};
		if (_fn && XR_SUCCEEDED(((PFN_xrGetInstanceProperties)_fn)(s_ps.instance, &ip)))
			s_runtime_version = ip.runtimeVersion;
		// Linux runtimes report runtimeVersion 1.6.0 (DisplayXR/displayxr-runtime#1790 — the
		// Linux build never syncs its CMake VERSION from the release tag), and every Linux
		// .deb shipped so far carries it, so fall back to the 'vX.Y.Z' tag the runtime puts
		// in runtimeName ("DisplayXR Runtime (...) 'v2.21.11'"). Found by Byungju on #348.
		if (s_runtime_version && XR_VERSION_MAJOR(s_runtime_version) < 2) {
			const char *q = strstr(ip.runtimeName, "'v");
			unsigned a = 0, b = 0, c = 0;
			if (q && sscanf(q + 2, "%u.%u.%u", &a, &b, &c) == 3 && a >= 2)
				s_runtime_version = XR_MAKE_VERSION(a, b, c);
		}
		ps_log("[DisplayXR-PROV] runtime: %s %u.%u.%u\n", s_runtime_version ? ip.runtimeName : "(unknown)",
		       (unsigned)XR_VERSION_MAJOR(s_runtime_version), (unsigned)XR_VERSION_MINOR(s_runtime_version),
		       (unsigned)XR_VERSION_PATCH(s_runtime_version));
	}
	return 1;
}

// ============================================================================
// Rendering-mode enumeration (lifts standalone enumerate_and_store_modes)
// ============================================================================

static void ps_enumerate_modes(void)
{
	s_ps.mode_count = 0;
	if (!s_ps.pfn_enumerate_modes) return;
	uint32_t total = 0;
	if (XR_FAILED(s_ps.pfn_enumerate_modes(s_ps.session, 0, &total, NULL)) || total == 0)
		return;
	if (total > PS_MAX_RENDERING_MODES) total = PS_MAX_RENDERING_MODES;
	for (uint32_t i = 0; i < total; i++)
		s_ps.modes[i].type = XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR;
	if (XR_SUCCEEDED(s_ps.pfn_enumerate_modes(s_ps.session, total, &total, s_ps.modes)))
		s_ps.mode_count = total;
	for (uint32_t i = 0; i < s_ps.mode_count; i++) {
		if (s_ps.modes[i].isActive) s_ps.active_mode_index = s_ps.modes[i].modeIndex;
		ps_log("[DisplayXR-PROV] mode[%u] idx=%u '%s' views=%u tiles=%ux%u %ux%u "
		       "scale=%.3fx%.3f hw3d=%d active=%d req=%d\n",
		       i, s_ps.modes[i].modeIndex, s_ps.modes[i].modeName,
		       s_ps.modes[i].viewCount, s_ps.modes[i].tileColumns, s_ps.modes[i].tileRows,
		       s_ps.modes[i].viewWidthPixels, s_ps.modes[i].viewHeightPixels,
		       (double)s_ps.modes[i].viewScaleX, (double)s_ps.modes[i].viewScaleY,
		       (int)s_ps.modes[i].hardwareDisplay3D,
		       (int)s_ps.modes[i].isActive, (int)s_ps.modes[i].isRequestable);
	}

	// Render-path selection by view count (ADR-007). Unity's IUnityXRDisplay caps
	// at kUnityXRMaxNumRenderPasses(4) * kUnityXRMaxNumUnityXRRenderParams(2) = 8
	// views/frame, so the provider path covers eye-tracked stereo + quad. A display
	// advertising more (many-view light field, e.g. Looking Glass 45+) needs the
	// app-side N-camera -> atlas "quilt" path, which is NOT yet implemented — the
	// dormant displayxr_standalone render-to-atlas core is its seed. Until then we
	// warn once and render up to 8 views via the provider. This is the branch point
	// where the future quilt renderer slots in (keyed off max advertised view count).
	{
		const uint32_t PS_MAX_PROVIDER_VIEWS = 8; // Unity XR display cap (ADR-007)
		uint32_t max_views = 0;
		for (uint32_t i = 0; i < s_ps.mode_count; i++)
			if (s_ps.modes[i].viewCount > max_views) max_views = s_ps.modes[i].viewCount;
		static int s_warned_over_cap = 0;
		if (max_views > PS_MAX_PROVIDER_VIEWS && !s_warned_over_cap) {
			s_warned_over_cap = 1;
			ps_log("[DisplayXR-PROV] WARN: display advertises %u views; the >%u-view "
			       "quilt render path is not yet implemented (ADR-007) — provider "
			       "renders up to %u.\n",
			       max_views, PS_MAX_PROVIDER_VIEWS, PS_MAX_PROVIDER_VIEWS);
		}
	}
}

// Find an enumerated mode by modeIndex (NULL if absent).
static const XrDisplayRenderingModeInfoDXR *ps_find_mode(uint32_t mode_index)
{
	for (uint32_t i = 0; i < s_ps.mode_count; i++)
		if (s_ps.modes[i].modeIndex == mode_index) return &s_ps.modes[i];
	return NULL;
}

// The ACTIVE mode's view count: 1 for hardware 2D (one full-res tile submitted),
// 2 for stereo 3D. Caps at 2 (#166 scope). Defaults to 2 before a mode resolves so
// startup comes up in 3D. (#172 P4)
static uint32_t ps_active_view_count(void)
{
	const XrDisplayRenderingModeInfoDXR *m = ps_find_mode(s_ps.active_mode_index);
	if (m && m->viewCount >= 1) return m->viewCount >= 2 ? 2 : 1;
	return 2;
}

// The ACTIVE mode's per-view scaleXY, used to size the per-frame render rect =
// window × scaleXY. Honors the active mode directly: hardware 2D → 1.0×1.0 (one
// full-res tile), stereo 3D → e.g. 0.5×0.5. Falls back to the first stereo mode's
// scale, then display-info, then 0.5×1.0, only when NO active mode has resolved
// (startup). Previously this forced the 3D scale even in 2D, so 2D rendered at
// half-res instead of full-res (#172 P4).
static void ps_active_view_scale(float *sx, float *sy)
{
	const XrDisplayRenderingModeInfoDXR *m = ps_find_mode(s_ps.active_mode_index);
	if (!m) {
		for (uint32_t i = 0; i < s_ps.mode_count; i++)
			if (s_ps.modes[i].hardwareDisplay3D && s_ps.modes[i].viewCount == 2)
				{ m = &s_ps.modes[i]; break; }
	}
	float x = (m && m->viewScaleX > 0.0f) ? m->viewScaleX
	          : (s_ps.display_info.is_valid && s_ps.display_info.scale_x > 0.0f
	             ? s_ps.display_info.scale_x : 0.5f);
	float y = (m && m->viewScaleY > 0.0f) ? m->viewScaleY
	          : (s_ps.display_info.is_valid && s_ps.display_info.scale_y > 0.0f
	             ? s_ps.display_info.scale_y : 1.0f);
	*sx = x; *sy = y;
}

// Per-platform: displayxr_win32.c / displayxr_macos.mm / displayxr_linux.c.
// Every platform MUST define it — the shared code below calls it unconditionally,
// and a missing definition is an unresolved symbol the loader only reports when
// it binds (see the --no-undefined note in CMakeLists.txt, #249).
extern "C" int displayxr_is_shell_mode(void);

#if defined(__linux__) && !defined(__ANDROID__)
// Linux handle-app glue (#249), defined in displayxr_linux.c.
extern "C" int displayxr_linux_get_weave_window(void **out_display, unsigned long *out_window);
extern "C" void displayxr_linux_destroy_weave_window(void);
extern "C" int displayxr_linux_window_size(uint32_t *out_w, uint32_t *out_h);
extern "C" int displayxr_linux_pointer_in_input_region(void);
// The desktop info's X root scale (displayxr_linux_desktop_info.c): the panel rect in X root px.
extern "C" void dxr_linux_desktop_info_set_panel(const char *connector, int x, int y, int w, int h);
#endif

// Poll the live workspace-tile canvas size (#225, display_zones spec v2). The
// compositor composites this client into a shell-driven tile that follows 3D-
// window resize; the runtime reports its current px here so a tile app tracks
// the resize (a minimized tile's OS backbuffer can't). 0x0 when not a tile /
// not yet bound / older runtime → callers keep the window path.
static void ps_query_tile_size(void)
{
	if (!s_ps.pfn_get_workspace_tile_size || s_ps.session == XR_NULL_HANDLE)
		return;
	XrExtent2Di ts = {0, 0};
	if (XR_SUCCEEDED(s_ps.pfn_get_workspace_tile_size(s_ps.session, &ts)) &&
	    ts.width > 0 && ts.height > 0) {
		if (s_ps.tile_px_w != (uint32_t)ts.width || s_ps.tile_px_h != (uint32_t)ts.height)
			ps_log("[DisplayXR-PROV] workspace tile size: %dx%d (was %ux%u)\n",
			       ts.width, ts.height, s_ps.tile_px_w, s_ps.tile_px_h);
		s_ps.tile_px_w = (uint32_t)ts.width;
		s_ps.tile_px_h = (uint32_t)ts.height;
	}
}

// Bridge for the C win32 layer's displayxr_get_overlay_size (#225): the last
// polled workspace-tile canvas px, or 0 when not a tile / not yet known.
extern "C" int dxr_prov_workspace_tile_size(uint32_t *w, uint32_t *h)
{
	if (s_ps.tile_px_w > 0 && s_ps.tile_px_h > 0) {
		if (w) *w = s_ps.tile_px_w;
		if (h) *h = s_ps.tile_px_h;
		return 1;
	}
	return 0;
}

// The last LIVE size ps_window_size measured (tile canvas or the bound window's client),
// packed w<<32|h; 0 = none yet / only the display-dims fallback. Published for C#
// (dxr_prov_get_composited_size): DisplayXRWindowSpaceUI derives its panel aspect from it,
// because in a transparent-overlay app Screen.* is the size of Unity's own CLOAKED window,
// which has nothing to do with the window the runtime composites into. A cached value, not a
// live query, on purpose: on Linux the measurement goes through the X connection the runtime
// borrows (see displayxr_linux.c), which must not be driven from Unity's main thread.
static std::atomic<uint64_t> s_live_window_px{0};

int dxr_prov_get_composited_size(uint32_t *w, uint32_t *h)
{
	uint64_t v = s_live_window_px.load();
	uint32_t ww = (uint32_t)(v >> 32), hh = (uint32_t)(v & 0xffffffffu);
	if (!s_ps.running || ww == 0 || hh == 0) return 0;
	if (w) *w = ww;
	if (h) *h = hh;
	return 1;
}

// The size the app + provider render/author for. In workspace-tile mode (#225)
// this is the shell-driven tile canvas (so the render follows 3D-window resize);
// otherwise the bound overlay's live client size (= Unity's window client area).
// Falls back to the display pixel dims when no overlay is bound yet.
static void ps_window_size(uint32_t *w, uint32_t *h)
{
	uint32_t ww = 0, hh = 0;
#ifdef _WIN32
	// Workspace tile: author/render for the live tile canvas, not our own window.
	if (displayxr_is_shell_mode()) {
		if (s_ps.tile_px_w == 0 || s_ps.tile_px_h == 0)
			ps_query_tile_size(); // lazy first fetch until the slot binds
		if (s_ps.tile_px_w > 0 && s_ps.tile_px_h > 0) {
			*w = s_ps.tile_px_w; *h = s_ps.tile_px_h;
			s_live_window_px.store(((uint64_t)s_ps.tile_px_w << 32) | s_ps.tile_px_h);
			return;
		}
	}
	if (s_ps.overlay_hwnd) {
		RECT rc;
		if (GetClientRect((HWND)s_ps.overlay_hwnd, &rc)) {
			ww = (uint32_t)(rc.right - rc.left);
			hh = (uint32_t)(rc.bottom - rc.top);
		}
	}
#elif defined(__APPLE__)
	// macOS (#204): the bound weave NSView's live backing size — the same
	// per-frame source the runtime's compositor derives its canvas from, so
	// the per-view sizes agree and live resize lands via the #172 reconcile.
	if (s_ps.overlay_hwnd)
		displayxr_metal_view_backing_size(s_ps.overlay_hwnd, &ww, &hh);
#elif defined(__ANDROID__)
	// Android (#418 P3b): the provider-owned SurfaceView's buffer size — what the
	// runtime weaves into, and what flips on rotation / system-bar changes (the #172
	// live realloc follows it). No surface bound (hosted fallback) => fall through to
	// the display pixel dims below, which IS the runtime-hosted surface's size.
	if (s_android_surface_bound) dxr_android_surface_size(&ww, &hh);
#else
	// Linux (#249): live geometry of the bound X11 window, same role as the
	// macOS backing size above. Returns 0 when no window is bound (runtime
	// self-hosting), which falls through to the display-info default below.
	{
		int dw = 0, dh = 0;
		if (s_ps.wl_weave && dxr_wl_weave_device_size(&dw, &dh)) {
			ww = (uint32_t)dw; hh = (uint32_t)dh; // native-Wayland player: device px
		} else {
			displayxr_linux_window_size(&ww, &hh);
		}
	}
#endif
	if (ww > 0 && hh > 0) s_live_window_px.store(((uint64_t)ww << 32) | hh); // a real measurement
	if (ww == 0 || hh == 0) {
		ww = s_ps.display_info.is_valid ? s_ps.display_info.pixel_width : 1920;
		hh = s_ps.display_info.is_valid ? s_ps.display_info.pixel_height : 1080;
	}
	*w = ww; *h = hh;
}

// ============================================================================
// Zones (XR_DXR_display_zones) — #166 Phase B
// ============================================================================

// Lazy caps query: zones are usable iff the runtime advertised the extension,
// resolved the caps entry point, and reports supported && maxZones3D>=1. Mirrors
// the hook path's dxr_zones_ready.
static int ps_zones_ready(void)
{
	if (!s_ps.has_display_zones || !s_ps.has_view_rig || !s_ps.pfn_get_zone_caps)
		return 0;
	if (s_ps.zone_caps_ok < 0) {
		if (s_ps.session == XR_NULL_HANDLE) return 0;
		XrDisplayZoneCapabilitiesDXR caps = {XR_TYPE_DISPLAY_ZONE_CAPABILITIES_DXR};
		XrResult cr = s_ps.pfn_get_zone_caps(s_ps.session, &caps);
		s_ps.zone_caps_ok = (XR_SUCCEEDED(cr) && caps.supported && caps.maxZones3D >= 1) ? 1 : 0;
		s_ps.zone_max_3d = caps.maxZones3D;
		ps_log("[DisplayXR-PROV] display-zones caps: result=0x%x supported=%d maxZones3D=%u -> %s\n",
		       (unsigned)cr, (int)caps.supported, caps.maxZones3D,
		       s_ps.zone_caps_ok ? "ACTIVE" : "unsupported (full-window path)");
	}
	return s_ps.zone_caps_ok > 0;
}

// Recommended per-view render size for the current zone rect (== zone extent per
// the runtime). Falls back to the rect extent if the entry point is absent.
static void ps_query_zone_rec_size(void)
{
	s_ps.zone_rec_w = s_ps.zone_w > 0 ? (uint32_t)s_ps.zone_w : 0;
	s_ps.zone_rec_h = s_ps.zone_h > 0 ? (uint32_t)s_ps.zone_h : 0;
	if (s_ps.pfn_get_zone_view_size && s_ps.zone_valid && s_ps.session != XR_NULL_HANDLE) {
		XrRect2Di rect = {{s_ps.zone_x, s_ps.zone_y}, {s_ps.zone_w, s_ps.zone_h}};
		XrExtent2Di rec = {0, 0};
		if (XR_SUCCEEDED(s_ps.pfn_get_zone_view_size(s_ps.session, &rect, &rec)) &&
		    rec.width > 0 && rec.height > 0) {
			s_ps.zone_rec_w = (uint32_t)rec.width;
			s_ps.zone_rec_h = (uint32_t)rec.height;
		}
	}
}

// Whether the zone should drive this frame (rect set + caps OK). Zones apply in BOTH
// 2D and 3D: the zone confines WHERE the content is placed (its band), independent of
// view count. In 2D the zone tile is still rendered zone-sized and zone-scoped — just
// as a single submitted view (see sc_view_count) instead of a stereo pair. (#172 P4:
// an earlier `&& viewCount>=2` here made 2D fall back to full-window, so a zoned app's
// content escaped its band in 2D — the regression this reverts.)
static int ps_zone_active(void) { return s_ps.zone_valid && ps_zones_ready(); }

// ============================================================================
// SPI swapchain (arraySize=2). Images live on Unity's D3D12 device (zero-copy).
// ============================================================================

#ifdef _WIN32
static int ps_create_bridge(void); // defined after this function
static int ps_create_bridge_d3d11(void); // D3D11 editor bridge (#195); defined after this function
#endif
#if defined(ENABLE_VULKAN)
// Vulkan external-memory bridge (#247 Windows, #249 Linux); defined after this function.
static int ps_create_bridge_vk(void);
#endif
static void ps_publish_stereo_matrices(void); // defined after dxr_prov_begin_frame (overlay hit-test)
// The rig the primary view locate chained (for xrLocateHandJointsEXT); defined by
// dxr_prov_hand_rig_chain.
static void ps_hand_rig_record(const void *rig_chain, int app_rig);
static void ps_hand_rig_reset(void);
// The rig frame the controllers' action-space poses are re-expressed in
// (displayxr_provider_input.h); defined after ps_hand_rig_record.
static void ps_input_publish_rig(const void *rig_chain, float canvas_h_m);
// XrCameraRigDXR::metersToVirtual for the camera-centric locates (#496); defined
// after ps_display_rig_vh.
static float ps_camera_rig_m2v(void);

// --- Color-space-aware swapchain format (present-path sRGB gamma fix) ---------
// A Linear-color-space Unity project renders LINEAR values; correct display needs a final
// linear→sRGB encode. In the DOCKED texture/mirror path Unity's GameView present applies that
// encode, so the eye/woven textures stay UNORM and look right. But on the PRESENT path
// (undocked editor window + built player) the runtime presents its woven output straight to the
// window with NO such encode → the image is too dark. Fix: for a Linear project ON THE PRESENT
// PATH, request an sRGB swapchain so Unity encodes linear→sRGB on store and the runtime presents
// correctly-encoded pixels (the standard OpenXR sRGB contract). Gamma projects and the docked
// path keep UNORM. Safe fallback: if the runtime advertises no sRGB format, s_swapchain_srgb
// stays 0 and everything is byte-identical to before.
//
// FORMAT-HONEST RUNTIMES (#347, runtime ADR-044 / INV-4.6). Since runtime v2.21.0 (D3D11),
// v2.21.1 (D3D12) and v2.21.7 (Vulkan) the runtime believes the swapchain format: an _SRGB
// swapchain holds ENCODED colour, and a UNORM one holds LINEAR values that it sRGB-encodes on
// the way to the panel (OpenXR's rule, pinned by the CTS). A Gamma project's eye textures and
// every overlay canvas hold already-ENCODED bytes, so in a UNORM swapchain they were encoded a
// second time — washed out. On such a runtime the swapchains are therefore _SRGB, and what
// Unity renders into is split from the swapchain format:
//   - Linear project: Unity renders into the _SRGB format and encodes on store (as before).
//   - Gamma project:  Unity renders into the UNORM sibling (s_unity_format) and submit's raw
//                     copy (CopyResource / CopyTextureRegion / vkCmdCopyImage — never a blit)
//                     moves those encoded bytes into the _SRGB image unchanged.
// On an older runtime, or under the runtime's own escape hatch DXR_COLOR_LEGACY_UNORM_ENCODED=1,
// D3D/Vulkan stay as they were before #347.
//
// THE DOCKED EDITOR MIRROR ON A FORMAT-HONEST RUNTIME (#480). The first paragraph's "Unity's
// GameView present applies that encode" was written for the passthrough runtime, where a
// Linear project's woven texture held LINEAR values. A format-honest runtime weaves ENCODED
// pixels into the shared texture in both colour spaces, so in a Linear project Unity's encode
// is one too many (washed out) unless the mirror source is sampled through a decoding view.
// See dxr_prov_woven_mirror_wants_srgb / dxr_prov_get_woven_mirror_texture and
// displayxr_mirror_colour.h.
//
// METAL (#358). The runtime's Metal compositor became format-honest in the first release after
// v2.32.0 (runtime 23cb3db40, #1901). Metal makes the SAME split, with views instead of copies
// (zero-copy: Unity renders straight into the swapchain images): a Gamma project renders through
// a UNORM view of the _SRGB image (SPI: dxr_prov_metal_format_view; MultiPass and zones: slice
// views). Unlike D3D/Vulkan this is NOT version-gated: every Metal runtime that predates the
// change reads an _SRGB swapchain as raw bytes (it sampled one through a UNORM view), exactly
// as it read UNORM, so "encoded bytes in _SRGB" is correct on old and new Metal runtimes alike
// — while "encoded bytes in UNORM" is washed out on the new one. DXR_SWAPCHAIN_ENCODING=unorm
// restores the pre-#358 Metal choice (A/B diagnostic, same knob as the runtime's Metal cube apps).
static int s_color_space_linear = 0; // Unity project color space (C# pushes pre-session)
static int s_swapchain_srgb     = 0; // primary swapchain created with an sRGB format
static int s_unity_rt_srgb      = 0; // Unity encodes on store (sRGB-flagged eye textures)
static int64_t s_unity_format   = 0; // format of what Unity renders into (bridges / eye targets)
static int s_sc_present_path    = 1; // 1 = runtime presents (no shared texture bound); set in
                                     // session_start before ps_create_swapchain (s_probe_handle
                                     // is declared later in the file, so route it through this).
void dxr_prov_set_color_space_linear(int linear)
{
	s_color_space_linear = linear ? 1 : 0;
	ps_log("[DisplayXR-PROV] color space: %s\n", linear ? "Linear" : "Gamma");
}
int dxr_prov_get_color_space_linear(void) { return s_color_space_linear; }
// "Should Unity's eye textures be sRGB-flagged" (encode on store) — NOT "is the swapchain
// sRGB": on a format-honest runtime a Gamma project has an _SRGB swapchain but must not encode.
int dxr_prov_swapchain_is_srgb(void) { return s_unity_rt_srgb; }

// 1 when the runtime reads a UNORM swapchain as LINEAR (ADR-044), for the current graphics API.
static int ps_runtime_format_honest(void)
{
	const char *legacy = getenv("DXR_COLOR_LEGACY_UNORM_ENCODED");
	if (legacy && legacy[0]) {
		// The runtime's own passthrough hatch (it reads the same variable, as a bool).
		char v[8] = {0};
		for (int i = 0; i < 7 && legacy[i]; i++)
			v[i] = (char)((legacy[i] >= 'A' && legacy[i] <= 'Z') ? legacy[i] + 32 : legacy[i]);
		if (strcmp(v, "0") != 0 && strcmp(v, "false") != 0 && strcmp(v, "no") != 0 &&
		    strcmp(v, "off") != 0)
			return 0;
	}
	if (s_runtime_version == 0) return 0;
	uint64_t need;
	switch (s_ps.graphics_api) {
	case DXR_GFX_D3D11:  need = XR_MAKE_VERSION(2, 21, 0); break;
	case DXR_GFX_D3D12:  need = XR_MAKE_VERSION(2, 21, 1); break;
	case DXR_GFX_VULKAN: need = XR_MAKE_VERSION(2, 21, 7); break;
	// Metal: the first release after v2.32.0 (#1901). Informational only — the Metal format
	// choice does not depend on it (see ps_encoded_wants_srgb).
	case DXR_GFX_METAL:  need = XR_MAKE_VERSION(2, 32, 1); break;
	default:             return 0;
	}
	return s_runtime_version >= need;
}

// Metal A/B: DXR_SWAPCHAIN_ENCODING=unorm keeps the pre-#358 UNORM choice for encoded bytes.
static int ps_metal_unorm_forced(void)
{
	const char *e = getenv("DXR_SWAPCHAIN_ENCODING");
	return e && (e[0] == 'u' || e[0] == 'U');
}

// 1 when a swapchain that holds ENCODED bytes should be _SRGB. D3D/Vulkan: only on a
// format-honest runtime (an older one decodes _SRGB). Metal: always — every Metal runtime reads
// _SRGB as encoded (old ones as raw bytes, the format-honest one by decoding), see the header.
static int ps_encoded_wants_srgb(void)
{
	if (s_ps.graphics_api == DXR_GFX_METAL) return !ps_metal_unorm_forced();
	return ps_runtime_format_honest();
}

// The _SRGB / UNORM sibling of an 8-bit RGBA/BGRA swapchain format, in the current API's
// numbering (DXGI and VkFormat ids collide — see ps_create_swapchain). Unknown → unchanged.
static int64_t ps_srgb_sibling(int64_t f)
{
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		if (f == 37) return 43; // R8G8B8A8_UNORM -> _SRGB
		if (f == 44) return 50; // B8G8R8A8_UNORM -> _SRGB
		return f;
	}
	if (s_ps.graphics_api == DXR_GFX_D3D11 || s_ps.graphics_api == DXR_GFX_D3D12) {
		if (f == 28) return 29; // R8G8B8A8_UNORM -> _UNORM_SRGB
		if (f == 87) return 91; // B8G8R8A8_UNORM -> _UNORM_SRGB
	}
	if (s_ps.graphics_api == DXR_GFX_METAL) {
		if (f == 70) return 71; // MTLPixelFormatRGBA8Unorm -> _sRGB
		if (f == 80) return 81; // MTLPixelFormatBGRA8Unorm -> _sRGB
	}
	return f;
}
static int64_t ps_unorm_sibling(int64_t f)
{
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		if (f == 43) return 37;
		if (f == 50) return 44;
		return f;
	}
	if (s_ps.graphics_api == DXR_GFX_D3D11 || s_ps.graphics_api == DXR_GFX_D3D12) {
		if (f == 29) return 28;
		if (f == 91) return 87;
	}
	if (s_ps.graphics_api == DXR_GFX_METAL) {
		if (f == 71) return 70;
		if (f == 81) return 80;
	}
	return f;
}

// Pick an overlay/zone swapchain format that holds ENCODED bytes: on a format-honest runtime
// (Metal: any runtime, #358) the _SRGB sibling of `unorm` if advertised, else `unorm` itself
// (byte-identical to before).
static int64_t ps_encoded_bytes_format(int64_t unorm, const int64_t *formats, uint32_t count)
{
	if (!ps_encoded_wants_srgb()) return unorm;
	int64_t s = ps_srgb_sibling(unorm);
	if (s == unorm) return unorm;
	for (uint32_t i = 0; i < count; i++)
		if (formats[i] == s) return s;
	return unorm;
}

// Editor Game-view mirror (#480). 1 when the runtime-woven texture holds ENCODED bytes that
// Unity's mirror blit would encode a second time: a Linear project on a format-honest
// runtime. There the display provider declares the mirror source sRGB (Unity's own blit) or
// decodes in its shader (native blit), so decode + encode is the identity. Everything else -
// a Gamma project, a passthrough runtime - keeps the plain declaration and is unchanged.
// Deliberately NOT derived from s_swapchain_srgb: the mirror texture is wrapped as soon as
// the session is up, which can be before a zone-sized primary swapchain exists.
// DISPLAYXR_PROV_MIRROR_SRGB=0 restores the plain declaration (A/B diagnostic).
int dxr_prov_woven_is_encoded(void)
{
	return dxr_mirror_woven_is_encoded(s_color_space_linear, ps_runtime_format_honest());
}
int dxr_prov_mirror_colour_fix_enabled(void)
{
	const char *e = getenv("DISPLAYXR_PROV_MIRROR_SRGB");
	return !(e && e[0] == '0');
}
int dxr_prov_woven_mirror_wants_srgb(void)
{
	if (!dxr_prov_mirror_colour_fix_enabled()) return 0;
	return dxr_mirror_source_wants_srgb(s_color_space_linear, ps_runtime_format_honest());
}
#ifdef _WIN32
// Map the chosen XR swapchain format id to the DXGI format for the paired bridge/staging
// resources (Unity renders into the bridge; it must match the swapchain). Pure refactor for
// the UNORM cases (28/87); adds the sRGB variants (29/91) for the present-path Linear fix.
static DXGI_FORMAT ps_sc_dxgi_format(int64_t f)
{
	switch (f) {
	case 87: return DXGI_FORMAT_B8G8R8A8_UNORM;
	case 29: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	case 91: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
	default: return DXGI_FORMAT_R8G8B8A8_UNORM; // 28
	}
}

// Format for the D3D11 per-eye bridge textures Unity renders into, which submit copies into
// the runtime's swapchain image with CopySubresourceRegion.
//
// The runtime hands out its swapchain images as TYPELESS (observed: R8G8B8A8_TYPELESS for a
// swapchain created with either 28 or 29). Copying a *_UNORM source into that TYPELESS
// destination is fine, but a *_UNORM_SRGB source — which is what a Linear project's sRGB
// swapchain format produced here — faults inside the NVIDIA D3D11 UMD, taking the player
// down (and showing a black panel on the frames before it does).
//
// Allocate the bridge as the TYPELESS parent of the swapchain format instead: it is the same
// format family, so the copy is trivially legal, and TYPELESS is also what D3D11 requires of a
// resource that must carry an sRGB render-target view — which is exactly what Unity builds
// when the eye texture is declared with kUnityXRRenderTextureFlagsSRGB. Gamma projects are
// unaffected: 28 and 29 both map to the same TYPELESS parent, so the copy they already did
// keeps working.
static DXGI_FORMAT ps_bridge_dxgi_format(int64_t f)
{
	switch (f) {
	case 87:
	case 91: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
	default: return DXGI_FORMAT_R8G8B8A8_TYPELESS; // 28 / 29
	}
}
#endif

static int ps_create_swapchain(void)
{
	if (s_ps.swapchain_created) return 1;
	if (!s_ps.display_info.is_valid) return 0;
	// Zone frames size the swapchain from the zone caps + recommended-view-size
	// queries, which need a READY (begun) session. Defer the early (pre-ready)
	// attempt so we don't create it window-sized before caps resolve; the
	// session-ready path recreates it correctly.
	if (s_ps.zone_valid && s_ps.has_display_zones && !s_ps.session_ready) return 0;

	// Per-view (per-eye) render resolution = window(overlay client) × active-mode
	// scaleXY. Each SPI array slice IS one eye, sized to exactly this — so the
	// render rect == the swapchain and Unity renders the FULL slice (viewportRect
	// {0,0,1,1}, imageRect = full). This avoids a sub-rect within a larger
	// worst-case texture, whose viewport (Unity bottom-left) vs imageRect (D3D
	// top-left) Y origins don't align → the runtime would sample empty texels
	// (black). The ADR-010 "worst-case, never realloc" optimization needs that
	// Y-origin reconciled and a live bridge/swapchain realloc on resize — deferred
	// as a follow-up; for now we size to the current window (startup-adaptive).
	uint32_t w, h;
	if (ps_zone_active()) {
		// 3D-zone frame: render each eye at the zone's recommended view size (== zone
		// extent), so the weave is zone-confined by construction (like the avatar /
		// cube_zones). imageRect == swapchain == zone size, no sub-rect.
		ps_query_zone_rec_size();
		w = s_ps.zone_rec_w; h = s_ps.zone_rec_h;
		ps_log("[DisplayXR-PROV] swapchain sized to 3D-zone recommended view %ux%u (zone %dx%d)\n",
		       w, h, s_ps.zone_w, s_ps.zone_h);
	} else {
		uint32_t ww = 0, wh = 0; ps_window_size(&ww, &wh);
		float sx = 0.5f, sy = 0.5f; ps_active_view_scale(&sx, &sy);
		w = (uint32_t)(ww * sx);
		h = (uint32_t)(wh * sy);
	}
	if (w == 0 || h == 0) { w = s_ps.display_info.pixel_width / 2; h = s_ps.display_info.pixel_height; }
	if (w == 0 || h == 0) { w = 1920; h = 1080; }

	uint32_t fmt_count = 0;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, 0, &fmt_count, NULL);
	if (fmt_count == 0) { ps_log("[DisplayXR-PROV] No swapchain formats\n"); return 0; }
	int64_t formats[32];
	if (fmt_count > 32) fmt_count = 32;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, fmt_count, &fmt_count, formats);
	// Log the runtime's advertised formats once (diagnoses sRGB availability for the fix).
	{
		char fbuf[256]; int fn = 0;
		for (uint32_t i = 0; i < fmt_count && fn < 200; i++)
			fn += snprintf(fbuf + fn, sizeof(fbuf) - fn, "%lld ", (long long)formats[i]);
		ps_log("[DisplayXR-PROV] swapchain formats advertised: %s\n", fbuf);
	}
	// Present path (runtime presents to its window / built player) + Linear project ⇒ prefer an
	// sRGB format so Unity encodes linear→sRGB on store (else the runtime present is too dark).
	// Docked texture path (shared texture bound → s_probe_handle set) and Gamma projects keep UNORM.
	int present_path = s_sc_present_path;
	// Format-honest runtime (#347): _SRGB in both colour spaces — a Gamma project's encoded
	// bytes are copied in raw from a UNORM-sibling bridge (s_unity_format below).
	// Metal (#358): _SRGB on every runtime (ps_encoded_wants_srgb); the Gamma bytes go in
	// through a UNORM view of the image rather than a copy.
	int format_honest = ps_runtime_format_honest();
	int encoded_srgb = ps_encoded_wants_srgb();
	int want_srgb = encoded_srgb || (s_color_space_linear && present_path);
	int64_t format = formats[0];
	// The int64 swapchain format is API-SPECIFIC: DXGI_FORMAT under D3D, VkFormat under
	// Vulkan, MTLPixelFormat on Metal. They are NOT interchangeable and the numbers
	// collide — DXGI 91 is B8G8R8A8_UNORM_SRGB but VkFormat 91 is R16G16B16A16_SFLOAT,
	// so running the DXGI table against a VK format list silently picks a half-float
	// swapchain. Hence a separate Vulkan arm rather than a shared one. (#247)
	int is_vk_fmt = (s_ps.graphics_api == DXR_GFX_VULKAN);
	for (uint32_t i = 0; i < fmt_count; i++) {
		// VULKAN ARM FIRST, and OUTSIDE the per-OS branch below — the VkFormat table
		// is the same on Windows and Linux, and burying it under _WIN32 shipped a
		// real colour bug on Linux (#249): the loop fell through to the Metal arm,
		// matched nothing, and kept formats[0] = 44 = VK_FORMAT_B8G8R8A8_UNORM while
		// the display-provider TU declares kUnityXRRenderTextureFormatRGBA32 to
		// Unity. Unity then wrote RGBA into a BGRA image — red and blue swapped, so
		// the sample's yellow background came out cyan on the panel.
		//
		// RGBA is preferred over BGRA for that same reason. A format mismatch also
		// makes Unity build an image view whose format differs from the bridge
		// image's, which without MUTABLE_FORMAT is undefined behaviour — observed as
		// a hard crash in vk::Image::CreateImageViews inside the NVIDIA driver.
		if (is_vk_fmt) {
			if (want_srgb) {
				if (formats[i] == 43) { format = 43; break; } // VK_FORMAT_R8G8B8A8_SRGB
				if (formats[i] == 50) { format = 50; }        // VK_FORMAT_B8G8R8A8_SRGB
			} else {
				if (formats[i] == 37) { format = 37; break; } // VK_FORMAT_R8G8B8A8_UNORM
				if (formats[i] == 44) { format = 44; }        // VK_FORMAT_B8G8R8A8_UNORM
			}
			continue;
		}
#ifdef _WIN32
		if (want_srgb) {
			if (formats[i] == 29) { format = 29; break; } // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
			if (formats[i] == 91) { format = 91; }         // DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
		} else {
			if (formats[i] == 28) { format = 28; break; } // DXGI_FORMAT_R8G8B8A8_UNORM
			if (formats[i] == 87) { format = 87; }         // DXGI_FORMAT_B8G8R8A8_UNORM
		}
#else
		if (want_srgb) {
			if (formats[i] == 71) { format = 71; break; } // MTLPixelFormatRGBA8Unorm_sRGB
			if (formats[i] == 81) { format = 81; }         // MTLPixelFormatBGRA8Unorm_sRGB
		} else {
			if (formats[i] == 70) { format = 70; break; } // MTLPixelFormatRGBA8Unorm
			if (formats[i] == 80) { format = 80; }         // MTLPixelFormatBGRA8Unorm
		}
#endif
	}
	if (is_vk_fmt) {
		s_swapchain_srgb = (format == 43 || format == 50);
	} else {
#ifdef _WIN32
		s_swapchain_srgb = (format == 29 || format == 91);
#else
		s_swapchain_srgb = (format == 71 || format == 81);
#endif
	}
	if (s_color_space_linear && present_path && !s_swapchain_srgb)
		ps_log("[DisplayXR-PROV] WARN: Linear project but runtime advertised NO sRGB swapchain format — present stays too dark (needs a runtime-side present encode)\n");
	if (encoded_srgb && !s_color_space_linear && !s_swapchain_srgb)
		ps_log("[DisplayXR-PROV] WARN: format-honest runtime advertised NO sRGB swapchain format — "
		       "a Gamma project's encoded bytes go into UNORM and look washed out (#347)\n");
	// What Unity renders into: the swapchain format when Unity encodes (Linear + _SRGB), else its
	// UNORM sibling so the encoded bytes reach the _SRGB swapchain by a raw copy (#347).
	s_unity_rt_srgb = s_swapchain_srgb && s_color_space_linear;
	s_unity_format = s_unity_rt_srgb ? format : ps_unorm_sibling(format);
	ps_log("[DisplayXR-PROV] swapchain format=%lld srgb=%d unity_format=%lld unity_encodes=%d "
	       "(linear=%d present_path=%d format_honest=%d)\n",
	       (long long)format, s_swapchain_srgb, (long long)s_unity_format, s_unity_rt_srgb,
	       s_color_space_linear, present_path, format_honest);

	XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
	                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
	                XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	ci.format = format;
	ci.sampleCount = 1;
	ci.width = w;
	ci.height = h;
	ci.faceCount = 1;
	ci.arraySize = 2;   // SPI: left = layer 0, right = layer 1
	ci.mipCount = 1;

	XrResult r = s_ps.pfn_create_swapchain(s_ps.session, &ci, &s_ps.swapchain);
	if (XR_FAILED(r)) { ps_log("[DisplayXR-PROV] xrCreateSwapchain failed: %d\n", r); return 0; }

	// arraySize is always 2 (Unity renders both eyes into separate slices); the
	// active view count only governs how many views we SUBMIT (#172 P4).
	s_ps.sc_width = w; s_ps.sc_height = h; s_ps.sc_array = 2;
	s_ps.sc_view_count = ps_active_view_count(); s_ps.sc_format = format;

	uint32_t count = 0;
	s_ps.pfn_enumerate_swapchain_images(s_ps.swapchain, 0, &count, NULL);
	if (count > PS_MAX_SWAPCHAIN_IMAGES) count = PS_MAX_SWAPCHAIN_IMAGES;
	s_ps.sc_image_count = count;
#if defined(ENABLE_VULKAN)
	// Vulkan arm first, and OUTSIDE the per-OS branch below: it is identical on
	// Windows (#247) and Linux (#249).
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		// The runtime allocates these arraySize=2 images on the SESSION device (which
		// the runtime itself created via enable2), so they are not wrappable as Unity
		// textures — the eye bridge copies into them. Enumerate as
		// XrSwapchainImageVulkan2KHR and hand the VkImage array to the VK glue TU.
		XrSwapchainImageVulkanKHR_PS vk_imgs[PS_MAX_SWAPCHAIN_IMAGES] = {};
		for (uint32_t i = 0; i < count; i++) {
			vk_imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR_PS;
			vk_imgs[i].next = NULL;
			vk_imgs[i].image = NULL;
		}
		r = s_ps.pfn_enumerate_swapchain_images(s_ps.swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)vk_imgs);
		if (XR_SUCCEEDED(r))
			dxr_pvk_set_swapchain_images(vk_imgs, count, w, h, 2, format);
	} else
#endif
#ifdef _WIN32
	if (s_ps.graphics_api == DXR_GFX_D3D11) {
		// D3D11 zero-copy: the runtime allocates these arraySize=2 images on Unity's
		// device; the display-provider wraps them DIRECTLY via CreateTexture (no bridge).
		for (uint32_t i = 0; i < count; i++) {
			s_ps.sc_images_d3d11[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR;
			s_ps.sc_images_d3d11[i].next = NULL;
			s_ps.sc_images_d3d11[i].texture = NULL;
		}
		r = s_ps.pfn_enumerate_swapchain_images(s_ps.swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)s_ps.sc_images_d3d11);
	} else {
		for (uint32_t i = 0; i < count; i++) {
			s_ps.sc_images[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
			s_ps.sc_images[i].next = NULL;
			s_ps.sc_images[i].texture = NULL;
		}
		r = s_ps.pfn_enumerate_swapchain_images(s_ps.swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)s_ps.sc_images);
	}
#elif defined(__APPLE__)
	{
		// Metal (#204): enumerate XrSwapchainImageMetalKHR (id<MTLTexture> in .texture).
		for (uint32_t i = 0; i < count; i++) {
			s_ps.sc_images_metal[i].type = XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR;
			s_ps.sc_images_metal[i].next = NULL;
			s_ps.sc_images_metal[i].texture = NULL;
		}
		r = s_ps.pfn_enumerate_swapchain_images(s_ps.swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)s_ps.sc_images_metal);
	}
#else
	{
		// Linux (#249): Vulkan is the only backend, and the arm above consumed it.
		// Reaching here means GfxStart bound a backend this platform has no
		// enumeration path for — a programming error, not a user-facing state.
		ps_log("[DisplayXR-PROV] swapchain: no image-enumeration path for graphics api %d "
		       "on this platform\n", (int)s_ps.graphics_api);
		return 0;
	}
#endif
	if (XR_FAILED(r)) { ps_log("[DisplayXR-PROV] enumerate swapchain images failed: %d\n", r); return 0; }

	s_ps.swapchain_created = 1;
#if defined(ENABLE_VULKAN)
	// api= is the line that settles "did this run actually get Vulkan?" — Unity falls
	// back graphics APIs SILENTLY, so a healthy-looking session proves nothing until
	// this says Vulkan (#248, paid for on Windows; the same trap applies on Linux).
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		ps_log("[DisplayXR-PROV] swapchain: %ux%u arraySize=2 submit=%u-view (%s), %u images, "
		       "fmt=%lld, api=Vulkan(enable2 bridge)\n",
		       w, h, s_ps.sc_view_count, s_ps.sc_view_count >= 2 ? "3D" : "2D", count,
		       (long long)format);
		ps_create_bridge_vk();    // external-memory bridge to Unity's VkDevice (#247/#249)
	} else
#endif
#ifdef _WIN32
	{
	ps_log("[DisplayXR-PROV] swapchain: %ux%u arraySize=2 submit=%u-view (%s), %u images, fmt=%lld, api=%s\n",
	       w, h, s_ps.sc_view_count, s_ps.sc_view_count >= 2 ? "3D" : "2D", count, format,
	       s_ps.graphics_api != DXR_GFX_D3D11 ? "D3D12"
	           : (s_ps.d3d11_bridge ? "D3D11(editor bridge)" : "D3D11(zero-copy)"));

	if (s_ps.graphics_api != DXR_GFX_D3D11)
		ps_create_bridge();       // D3D12: pair the cross-device bridge with the swapchain
	else
		ps_create_bridge_d3d11(); // D3D11: per-sub-mode targets (SPI/MultiPass, bridge/zero-copy) (#195)
	}
#elif defined(__APPLE__)
	ps_log("[DisplayXR-PROV] swapchain: %ux%u arraySize=2 submit=%u-view (%s), %u images, fmt=%lld, api=Metal\n",
	       w, h, s_ps.sc_view_count, s_ps.sc_view_count >= 2 ? "3D" : "2D", count, (long long)format);
	// ZERO-COPY (#204): per-image per-eye slice views of the swapchain images —
	// Unity renders straight into the slices; no provider blit (see the field
	// comment on eye_view_metal). Realloc-safe: the glue parks replaced views
	// in its graveyard (ADR-001 deferred destruction).
	//
	// Views are in s_unity_format: the image's own format, or — a Gamma project in an _SRGB
	// swapchain (#358) — its UNORM sibling, so Unity's encoded bytes are stored unconverted
	// (ADR-044 §2 "moved without conversion"; the runtime's Metal cube apps do the same).
	{
		int64_t view_fmt = (s_unity_format != format) ? s_unity_format : 0;
		for (uint32_t i = 0; i < count; i++) {
			s_ps.unity_tex_metal[i] =
			    dxr_prov_metal_format_view(s_ps.sc_images_metal[i].texture, view_fmt);
			if (!s_ps.unity_tex_metal[i]) {
				ps_log("[DisplayXR-PROV] Metal: SPI view [%u] failed\n", i);
				return 0;
			}
			for (uint32_t e = 0; e < 2; e++) {
				s_ps.eye_view_metal[i][e] =
				    dxr_prov_metal_slice_view(s_ps.sc_images_metal[i].texture, e, view_fmt);
				if (!s_ps.eye_view_metal[i][e]) {
					ps_log("[DisplayXR-PROV] Metal: slice view [%u][%u] failed\n", i, e);
					return 0;
				}
			}
		}
	}
#else
	{
		// Linux (#249): Vulkan is the only backend and the arm above consumed it.
		// This closes the dangling `else` when neither D3D nor Metal is compiled in.
		ps_log("[DisplayXR-PROV] swapchain: no bridge path for graphics api %d on this "
		       "platform\n", (int)s_ps.graphics_api);
		return 0;
	}
#endif
	return 1;
}

#ifdef __APPLE__
// Internal (display-provider TU): the zero-copy per-image per-eye slice view.
extern "C" void *dxr_prov_get_metal_eye_view(uint32_t image, uint32_t eye)
{
	if (image >= s_ps.sc_image_count || eye > 1) return NULL;
	return s_ps.eye_view_metal[image][eye];
}
#endif

#if defined(ENABLE_VULKAN)
// Vulkan (#247 Windows, #249 Linux): create the external-memory render target(s) Unity
// draws into, sized to the swapchain. Structurally the D3D12 own-device bridge — there
// is no zero-copy sub-mode, because under enable2 the session device is created by the
// RUNTIME and can never be Unity's (see displayxr_provider_gfx_vulkan.h for the full
// argument).
//   - SPI:       one shared 2-layer image  -> bridge slot -1
//   - MultiPass: two shared 1-layer images -> bridge slots 0 and 1
//
// Lives OUTSIDE the Windows-only D3D helper region below — the VK bridge is
// platform-neutral and only its handle flavour differs.
static int ps_create_bridge_vk(void)
{
	uint32_t w = s_ps.sc_width, h = s_ps.sc_height;
	if (w == 0 || h == 0) return 0;
	if (!dxr_pvk_device_ready()) return 0;

	if (dxr_prov_get_single_pass())
		return dxr_pvk_create_bridge(-1, w, h, 2, s_unity_format);

	for (int e = 0; e < 2; e++) {
		if (!dxr_pvk_create_bridge(e, w, h, 1, s_unity_format)) {
			ps_log("[DisplayXR-PROV] Vulkan MultiPass eye %d bridge alloc failed\n", e);
			return 0;
		}
	}
	return 1;
}
#endif

#ifdef _WIN32
// LUID → human-readable adapter description ("NVIDIA GeForce RTX 3080 Laptop
// GPU") for the mismatch diagnostics below. Best-effort; "unknown adapter" on
// any failure.
static void ps_describe_adapter(LUID luid, char *out, size_t out_len)
{
	snprintf(out, out_len, "unknown adapter");
	IDXGIFactory1 *factory = NULL;
	if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory)) || !factory) {
		return;
	}
	for (UINT i = 0;; i++) {
		IDXGIAdapter1 *ad = NULL;
		if (factory->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND || !ad) {
			break;
		}
		DXGI_ADAPTER_DESC1 ds = {};
		if (SUCCEEDED(ad->GetDesc1(&ds)) && ds.AdapterLuid.HighPart == luid.HighPart &&
		    ds.AdapterLuid.LowPart == luid.LowPart) {
			snprintf(out, out_len, "%ls", ds.Description);
			ad->Release();
			break;
		}
		ad->Release();
	}
	factory->Release();
}

// D3D11 zero-copy (#195): call xrGetD3D11GraphicsRequirementsKHR (mandatory before
// xrCreateSession) and verify Unity's D3D11 device sits on the runtime's required
// adapter LUID. Returns 1 if OK (or the requirement PFN is absent → let the session
// create decide), 0 on an adapter mismatch (multi-GPU) so we fail gracefully
// instead of the runtime's generic GRAPHICS_DEVICE_INVALID.
//
// The mismatch arm is deliberately LOUD (#240): a quiet one-line WARN here cost
// a whole perf study a voided headline — the app looks healthy (window up,
// player rendering, 60 Hz presents) while nothing ever reaches the panel. Name
// both adapters and print the exact knobs that align them.
static int ps_d3d11_check_requirements(void)
{
	PFN_xrVoidFunction fn = NULL;
	s_ps.gipa(s_ps.instance, "xrGetD3D11GraphicsRequirementsKHR", &fn);
	if (!fn) {
		ps_log("[DisplayXR-PROV] xrGetD3D11GraphicsRequirementsKHR unresolved "
		       "(runtime lacks XR_KHR_D3D11_enable?)\n");
		return 0;
	}
	XrGraphicsRequirementsD3D11KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
	if (XR_FAILED(((PFN_xrGetD3D11GraphicsRequirementsKHR)fn)(s_ps.instance, s_ps.system_id, &req))) {
		ps_log("[DisplayXR-PROV] xrGetD3D11GraphicsRequirementsKHR failed\n");
		return 0;
	}
	// Compare Unity's device adapter LUID (IDXGIDevice→GetAdapter→GetDesc) to req.adapterLuid.
	LUID unity_luid = {};
	IDXGIDevice *dxgi = NULL;
	if (SUCCEEDED(s_ps.unity_d3d11_device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi)) && dxgi) {
		IDXGIAdapter *ad = NULL;
		if (SUCCEEDED(dxgi->GetAdapter(&ad)) && ad) {
			DXGI_ADAPTER_DESC ds = {};
			if (SUCCEEDED(ad->GetDesc(&ds))) unity_luid = ds.AdapterLuid;
			ad->Release();
		}
		dxgi->Release();
	}
	int match = (unity_luid.HighPart == req.adapterLuid.HighPart &&
	             unity_luid.LowPart == req.adapterLuid.LowPart);
	if (!match && (req.adapterLuid.HighPart != 0 || req.adapterLuid.LowPart != 0)) {
		char unity_desc[128], req_desc[128], msg[1024];
		ps_describe_adapter(unity_luid, unity_desc, sizeof(unity_desc));
		ps_describe_adapter(req.adapterLuid, req_desc, sizeof(req_desc));
		snprintf(msg, sizeof(msg),
		         "[DisplayXR-PROV] ERROR: GPU adapter mismatch - XR session NOT started, nothing "
		         "will reach the 3D display (#195/#240).\n"
		         "[DisplayXR-PROV]   Unity renders on : %s (LUID %08x-%08x)\n"
		         "[DisplayXR-PROV]   Runtime requires : %s (LUID %08x-%08x)\n"
		         "[DisplayXR-PROV]   Fix: align them. Either set this app's Windows GpuPreference "
		         "to the runtime's adapter (Settings > System > Display > Graphics), or point the "
		         "runtime at Unity's adapter with the env var DXR_D3D_FORCE_GPU=igpu|dgpu "
		         "(runtime >= v2.2.4). '-force-d3d12' on the command line is an alternative "
		         "when Unity's device filter forced an unintended adapter/API.\n",
		         unity_desc, (unsigned)unity_luid.HighPart, (unsigned)unity_luid.LowPart,
		         req_desc, (unsigned)req.adapterLuid.HighPart, (unsigned)req.adapterLuid.LowPart);
		ps_log(msg);
		return 0;
	}
	ps_log("[DisplayXR-PROV] D3D11 graphics requirements OK (zero-copy on Unity's device)\n");
	return 1;
}

// Create the session's OWN D3D12 device on the runtime's adapter LUID, plus a
// queue + command list + fence for the per-frame bridge→swapchain copy.
// (Mirrors displayxr_standalone_d3d12.cpp create_device.)
// True when the Shell launched us as a workspace tile (DISPLAYXR_WORKSPACE_SESSION=1).
// Defined in displayxr_win32.c. In this mode the runtime is in IPC/service mode.
extern "C" int displayxr_is_shell_mode(void);

// Workspace/IPC (shell) mode: bind the OpenXR D3D12 session to UNITY'S device instead of
// a separate own-device (ps_create_own_device). The own-device isolation exists ONLY to
// keep the in-process Leia SR weaver off Unity's GameView present device (the Optimus
// cross-present deadlock). Under the shell there is NO in-process weaver and NO GameView
// present of the woven output — the out-of-process compositor SERVICE composites — so that
// rationale doesn't apply. Binding Unity's device makes the whole D3D12 bridge path
// SAME-DEVICE: the per-eye bridge's own/unity views alias one resource, the render->copy
// sync is same-queue, and the copy lands Unity's pixels in the arr=2 swapchain slices
// coherently. A CROSS-device bridge left the slices BLACK under the service path (ADR-032
// §Consequences: "bind the session to the engine's own device to remove [the bridge copy]";
// issue #223 round 7). We alias own_device/own_queue = Unity's (AddRef so session_stop's
// Release stays balanced and never over-releases Unity's device) and create our own command
// list + fence on Unity's device — so every downstream helper (ps_create_bridge, submit_frame)
// is unchanged, just same-device now. Matches cube_handle_d3d12_win (engine device = session
// device), the working IPC reference.
static int ps_alias_unity_device_d3d12(void)
{
	if (!s_ps.unity_device || !s_ps.unity_queue) return 0;
	// xrGetD3D12GraphicsRequirementsKHR is MANDATORY before xrCreateSession (skipping it
	// fails the create with GRAPHICS_REQUIREMENTS_CALL_MISSING). We don't build a device
	// from the LUID — Unity already picked the display GPU — but the call must fire.
	PFN_xrVoidFunction fn = NULL;
	s_ps.gipa(s_ps.instance, "xrGetD3D12GraphicsRequirementsKHR", &fn);
	if (fn) {
		XrGraphicsRequirementsD3D12KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
		if (XR_FAILED(((PFN_xrGetD3D12GraphicsRequirementsKHR)fn)(s_ps.instance, s_ps.system_id, &req))) {
			ps_log("[DisplayXR-PROV] xrGetD3D12GraphicsRequirementsKHR failed (shell alias)\n");
			return 0;
		}
	}
	s_ps.own_device = s_ps.unity_device; s_ps.own_device->AddRef();
	s_ps.own_queue  = s_ps.unity_queue;  s_ps.own_queue->AddRef();
	s_ps.own_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
	        __uuidof(ID3D12CommandAllocator), (void **)&s_ps.own_cmd_alloc);
	s_ps.own_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
	        s_ps.own_cmd_alloc, NULL, __uuidof(ID3D12GraphicsCommandList),
	        (void **)&s_ps.own_cmd_list);
	if (s_ps.own_cmd_list) s_ps.own_cmd_list->Close();
	s_ps.own_device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
	        __uuidof(ID3D12Fence), (void **)&s_ps.own_fence);
	s_ps.own_fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
	s_ps.own_fence_value = 0;
	if (!s_ps.own_cmd_alloc || !s_ps.own_cmd_list || !s_ps.own_fence) {
		ps_log("[DisplayXR-PROV] shell alias: cmd/fence create failed\n");
		return 0;
	}
	ps_log("[DisplayXR-PROV] D3D12 session bound to UNITY's device (workspace/IPC same-device bridge, ADR-032)\n");
	return 1;
}

static int ps_create_own_device(void)
{
	PFN_xrVoidFunction fn = NULL;
	s_ps.gipa(s_ps.instance, "xrGetD3D12GraphicsRequirementsKHR", &fn);
	LUID luid = {};
	if (fn) {
		XrGraphicsRequirementsD3D12KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
		if (XR_FAILED(((PFN_xrGetD3D12GraphicsRequirementsKHR)fn)(s_ps.instance, s_ps.system_id, &req))) {
			ps_log("[DisplayXR-PROV] xrGetD3D12GraphicsRequirementsKHR failed\n");
			return 0;
		}
		luid = req.adapterLuid;
	}

	// The eye bridge copies Unity's slices into the session swapchain, and a
	// CROSS-ADAPTER bridge presents black (ADR-032 / #223; reproduced on HW in
	// #240: session fully up, mode 3D, nothing on the panel). If Unity's D3D12
	// device is not on the runtime's required adapter, refuse loudly with the
	// exact knobs instead of starting a session that can never display.
	if (s_ps.unity_device && (luid.HighPart != 0 || luid.LowPart != 0)) {
		LUID unity_luid = s_ps.unity_device->GetAdapterLuid();
		if (unity_luid.HighPart != luid.HighPart || unity_luid.LowPart != luid.LowPart) {
			char unity_desc[128], req_desc[128], msg[1024];
			ps_describe_adapter(unity_luid, unity_desc, sizeof(unity_desc));
			ps_describe_adapter(luid, req_desc, sizeof(req_desc));
			snprintf(msg, sizeof(msg),
			         "[DisplayXR-PROV] ERROR: GPU adapter mismatch - XR session NOT started, a "
			         "cross-adapter eye bridge would present black (#240).\n"
			         "[DisplayXR-PROV]   Unity renders on : %s (LUID %08x-%08x)\n"
			         "[DisplayXR-PROV]   Runtime requires : %s (LUID %08x-%08x)\n"
			         "[DisplayXR-PROV]   Fix: align them. Either set this app's Windows "
			         "GpuPreference to the runtime's adapter (Settings > System > Display > "
			         "Graphics), or point the runtime at Unity's adapter with the env var "
			         "DXR_D3D_FORCE_GPU=igpu|dgpu (runtime >= v2.2.4).\n",
			         unity_desc, (unsigned)unity_luid.HighPart, (unsigned)unity_luid.LowPart,
			         req_desc, (unsigned)luid.HighPart, (unsigned)luid.LowPart);
			ps_log(msg);
			return 0;
		}
	}

	IDXGIFactory4 *factory = NULL;
	CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), (void **)&factory);
	IDXGIAdapter1 *adapter = NULL;
	if (factory && (luid.HighPart != 0 || luid.LowPart != 0))
		factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), (void **)&adapter);
	HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0,
	                               __uuidof(ID3D12Device), (void **)&s_ps.own_device);
	if (adapter) adapter->Release();
	if (factory) factory->Release();
	if (FAILED(hr) || !s_ps.own_device) {
		ps_log("[DisplayXR-PROV] D3D12CreateDevice (own) failed: 0x%08lx\n", hr);
		return 0;
	}

	D3D12_COMMAND_QUEUE_DESC qd = {};
	qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	if (FAILED(s_ps.own_device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue),
	        (void **)&s_ps.own_queue))) {
		ps_log("[DisplayXR-PROV] CreateCommandQueue (own) failed\n");
		return 0;
	}
	s_ps.own_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
	        __uuidof(ID3D12CommandAllocator), (void **)&s_ps.own_cmd_alloc);
	s_ps.own_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
	        s_ps.own_cmd_alloc, NULL, __uuidof(ID3D12GraphicsCommandList),
	        (void **)&s_ps.own_cmd_list);
	s_ps.own_cmd_list->Close();
	s_ps.own_device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
	        __uuidof(ID3D12Fence), (void **)&s_ps.own_fence);
	s_ps.own_fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
	s_ps.own_fence_value = 0;
	ps_log("[DisplayXR-PROV] Own D3D12 device + queue created (runtime session device)\n");
	return 1;
}

// Create the SHARED 2-slice-array bridge on own_device and open it on Unity's
// device. Unity renders both eyes into the Unity-side resource; submit copies
// the own-side resource into the runtime swapchain. (Mirrors create_atlas_bridge,
// extended arraySize=1 → 2 for SPI.)
// Allocate one SHARED render-target texture on own_device and open it on Unity's
// device. arr = 2 (SPI 2-slice array) or 1 (a single MultiPass eye).
static int ps_alloc_shared_tex(uint32_t w, uint32_t h, UINT16 arr,
                               ID3D12Resource **out_own, ID3D12Resource **out_unity,
                               HANDLE *out_handle, const char *label)
{
	// D3D11 zero-copy has no own device / shared bridge (#195). Secondary layers
	// (wsui/Local2D/extra-zones) that lean on this are a D3D11 follow-up; skip cleanly.
	if (!s_ps.own_device) {
		static int warned = 0;
		if (!warned) { warned = 1;
			ps_log("[DisplayXR-PROV] NOTE: shared-bridge layers (wsui/Local2D/extra-zones) are "
			       "not yet supported on D3D11 — skipping (#195).\n"); }
		return 0;
	}
	// Workspace/IPC (shell) same-device path: own_device == Unity's device (see
	// ps_alias_unity_device_d3d12), so there is NO cross-device boundary — a shared
	// NT-handle texture is unnecessary, and a same-device OpenSharedHandle is an unusual/
	// untested aliasing pattern that can leave the "own" view reading black even though
	// Unity rendered into the "unity" view (the arr=2 swapchain slices stayed black at the
	// service, #223 r9). Allocate a PLAIN Unity-device RT and alias own==unity to the SAME
	// resource: Unity renders into it and submit copies THAT resource into the swapchain
	// slice — guaranteed coherent (mirrors the D3D11 zero-copy secondary path,
	// ps_alloc_unity_tex). AddRef so the two cleanup Releases (bridge_own + bridge_unity)
	// stay balanced; no shared handle to close (out_handle = NULL).
	if (displayxr_is_shell_mode()) {
		D3D12_HEAP_PROPERTIES ph = {}; ph.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC pd = {};
		pd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		pd.Width = w; pd.Height = h; pd.DepthOrArraySize = arr; pd.MipLevels = 1;
		pd.Format = ps_sc_dxgi_format(s_unity_format); // what Unity renders into (#347)
		pd.SampleDesc.Count = 1;
		pd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		pd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		ID3D12Resource *ptex = NULL;
		HRESULT phr = s_ps.unity_device->CreateCommittedResource(&ph, D3D12_HEAP_FLAG_NONE, &pd,
		        D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&ptex);
		if (FAILED(phr) || !ptex) {
			ps_log("[DisplayXR-PROV] %s plain same-device (shell) create failed: 0x%08lx\n", label, phr);
			return 0;
		}
		*out_own = ptex; *out_unity = ptex; ptex->AddRef();
		*out_handle = NULL;
		ps_log("[DisplayXR-PROV] %s: %ux%u arr=%u PLAIN same-device (shell) tex=%p\n",
		       label, w, h, (unsigned)arr, (void *)ptex);
		return 1;
	}
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC bd = {};
	bd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	bd.Width = w;
	bd.Height = h;
	bd.DepthOrArraySize = arr;
	bd.MipLevels = 1;
	bd.Format = ps_sc_dxgi_format(s_unity_format); // what Unity renders into (#347)
	bd.SampleDesc.Count = 1;
	bd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

	HRESULT hr = s_ps.own_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &bd,
	        D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)out_own);
	if (FAILED(hr)) { ps_log("[DisplayXR-PROV] %s CreateCommittedResource failed: 0x%08lx\n", label, hr); return 0; }
	hr = s_ps.own_device->CreateSharedHandle(*out_own, NULL, GENERIC_ALL, NULL, out_handle);
	if (FAILED(hr) || !*out_handle) { ps_log("[DisplayXR-PROV] %s CreateSharedHandle failed: 0x%08lx\n", label, hr); return 0; }
	hr = s_ps.unity_device->OpenSharedHandle(*out_handle, __uuidof(ID3D12Resource), (void **)out_unity);
	if (FAILED(hr) || !*out_unity) { ps_log("[DisplayXR-PROV] %s OpenSharedHandle (Unity) failed: 0x%08lx\n", label, hr); return 0; }
	ps_log("[DisplayXR-PROV] %s: %ux%u arr=%u own=%p unity=%p\n", label, w, h, (unsigned)arr,
	       (void *)*out_own, (void *)*out_unity);
	return 1;
}

// D3D11 zero-copy (#195): secondary composition layers (wsui/Local2D/extra-zones) don't
// have the D3D12 own-device shared bridge. Instead they render into a PLAIN Unity-device
// texture and submit does a SAME-device CopyResource into the acquired runtime swapchain
// image (no own device, no shared handle, no fence — the session is already bound on
// Unity's ID3D11Device, so the runtime and Unity share it). fmt: 87=BGRA8, else RGBA8.
// typeless: allocate the TYPELESS parent of fmt instead of the concrete format. Set for the
// per-eye eye targets (see ps_bridge_dxgi_format); the secondary layers keep the concrete
// format they have always used.
static ID3D11Texture2D *ps_alloc_unity_tex(uint32_t w, uint32_t h, uint32_t arr, int64_t fmt,
                                           int typeless = 0)
{
	if (!s_ps.unity_d3d11_device || w == 0 || h == 0 || arr == 0) return NULL;
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = arr;
	td.Format = typeless ? ps_bridge_dxgi_format(fmt) : ps_sc_dxgi_format(fmt);
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	ID3D11Texture2D *tex = NULL;
	HRESULT hr = s_ps.unity_d3d11_device->CreateTexture2D(&td, NULL, &tex);
	if (FAILED(hr) || !tex) { ps_log("[DisplayXR-PROV] ps_alloc_unity_tex %ux%u arr=%u failed: 0x%08lx\n",
	                                  w, h, (unsigned)arr, hr); return NULL; }
	return tex;
}

// ============================================================================
// D3D11 EDITOR own-device bridge (#195). In the editor, binding the runtime session
// on Unity's D3D11 device deadlocks on this Optimus laptop: Unity's GameView present
// scans out through the iGPU while the in-process Leia SR weaver runs on the dGPU,
// and the two serialize on the shared device. Give D3D11 the same isolation D3D12
// has — a SEPARATE ID3D11Device + shared-texture bridge + per-frame copy — so the
// weaver never shares Unity's present device. Gated editor-only (dxr_prov_get_
// dedicated_window); the built-player zero-copy path is untouched.
// ============================================================================

// Create a SEPARATE ID3D11Device on the runtime's required adapter (matched to the
// D3D11 graphics-requirements LUID = the display's GPU / dGPU, matching the weaver) +
// its immediate context, and a shared ID3D11Fence (D3D11.4) for the cross-device copy
// ordering. Mirrors ps_create_own_device (D3D12). NB: calling xrGetD3D11Graphics-
// RequirementsKHR is MANDATORY before xrCreateSession — skipping it (as an earlier cut
// did) makes xrCreateSession fail with GRAPHICS_REQUIREMENTS_CALL_MISSING.
static int ps_create_own_device_d3d11(void)
{
	if (!s_ps.unity_d3d11_device) return 0;

	// Mandatory pre-session call; also yields the adapter LUID the runtime requires.
	PFN_xrVoidFunction fn = NULL;
	s_ps.gipa(s_ps.instance, "xrGetD3D11GraphicsRequirementsKHR", &fn);
	LUID luid = {};
	if (fn) {
		XrGraphicsRequirementsD3D11KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
		if (XR_FAILED(((PFN_xrGetD3D11GraphicsRequirementsKHR)fn)(s_ps.instance, s_ps.system_id, &req))) {
			ps_log("[DisplayXR-PROV] xrGetD3D11GraphicsRequirementsKHR failed\n");
			return 0;
		}
		luid = req.adapterLuid;
	} else {
		ps_log("[DisplayXR-PROV] WARN: xrGetD3D11GraphicsRequirementsKHR unresolved (editor bridge)\n");
	}

	// Prefer the runtime's required adapter (EnumAdapterByLuid); fall back to Unity's
	// adapter if the runtime left the LUID unpinned (0). Isolation is per-DEVICE — a
	// separate device on the SAME adapter is what breaks the Optimus present/weave contention.
	IDXGIFactory4 *factory = NULL;
	CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), (void **)&factory);
	IDXGIAdapter *adapter = NULL;
	if (factory && (luid.HighPart != 0 || luid.LowPart != 0))
		factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter), (void **)&adapter);
	if (!adapter) {
		// Runtime LUID unpinned → use Unity's adapter (= the dGPU it was forced onto).
		IDXGIDevice *dxgi_dev = NULL;
		if (SUCCEEDED(s_ps.unity_d3d11_device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_dev)) && dxgi_dev) {
			dxgi_dev->GetAdapter(&adapter);
			dxgi_dev->Release();
		}
	}
	UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
	D3D_FEATURE_LEVEL fl_in[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	D3D_FEATURE_LEVEL fl_out = (D3D_FEATURE_LEVEL)0;
	// With an explicit adapter the driver type MUST be UNKNOWN.
	HRESULT hr = D3D11CreateDevice(adapter,
	        adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL, flags,
	        fl_in, 2, D3D11_SDK_VERSION, &s_ps.own_d3d11_device, &fl_out, &s_ps.own_d3d11_context);
	if (adapter) adapter->Release();
	if (factory) factory->Release();
	if (FAILED(hr) || !s_ps.own_d3d11_device || !s_ps.own_d3d11_context) {
		ps_log("[DisplayXR-PROV] D3D11CreateDevice (own) failed: 0x%08lx\n", hr);
		return 0;
	}

	// Shared fence (D3D11.4): own device creates it shared; Unity's device opens the
	// same fence. submit signals it on Unity's context (after the render) and waits on
	// it on the own context (before the copy). Optional — coarse EVENT-query flush is
	// the fallback if ID3D11Device5 is unavailable.
	s_ps.d3d11_use_fence = 0;
	ID3D11Device5 *own5 = NULL, *unity5 = NULL;
	if (SUCCEEDED(s_ps.own_d3d11_device->QueryInterface(__uuidof(ID3D11Device5), (void **)&own5)) && own5 &&
	    SUCCEEDED(s_ps.unity_d3d11_device->QueryInterface(__uuidof(ID3D11Device5), (void **)&unity5)) && unity5) {
		HRESULT hf = own5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void **)&s_ps.d3d11_fence_own);
		if (SUCCEEDED(hf) && s_ps.d3d11_fence_own) {
			hf = s_ps.d3d11_fence_own->CreateSharedHandle(NULL, GENERIC_ALL, NULL, &s_ps.d3d11_fence_handle);
			if (SUCCEEDED(hf) && s_ps.d3d11_fence_handle)
				hf = unity5->OpenSharedFence(s_ps.d3d11_fence_handle, __uuidof(ID3D11Fence), (void **)&s_ps.d3d11_fence_unity);
			if (SUCCEEDED(hf) && s_ps.d3d11_fence_unity) s_ps.d3d11_use_fence = 1;
		}
	}
	if (own5) own5->Release();
	if (unity5) unity5->Release();
	ps_log("[DisplayXR-PROV] Own D3D11 device created (editor bridge); sync = %s\n",
	       s_ps.d3d11_use_fence ? "shared ID3D11Fence" : "coarse EVENT-query flush");
	return 1;
}

// Allocate one SHARED render-target texture on the OWN D3D11 device and open it on
// Unity's device. Uses NT-handle sharing (D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
// D3D11_RESOURCE_MISC_SHARED) via IDXGIResource1::CreateSharedHandle +
// ID3D11Device1::OpenSharedResource1 — NOT keyed-mutex (Unity never Acquire/Releases →
// would deadlock), and NOT legacy MISC_SHARED (that is restricted to single 2D
// non-arrayed textures — it cannot share the 2-slice SPI array). NT-handle sharing
// supports arrays; ordering comes from the shared fence (or coarse flush). arr = 2 (SPI
// 2-slice array) or 1. fmt: 87=BGRA8, else RGBA8. The NT handle is CLOSED here once both
// sides are opened (the texture stays alive via COM refcounts), so *out_handle returns NULL
// and callers never track or close it.
static int ps_alloc_shared_tex_d3d11(uint32_t w, uint32_t h, uint32_t arr,
                                     ID3D11Texture2D **out_own, ID3D11Texture2D **out_unity,
                                     HANDLE *out_handle, int64_t fmt, const char *label)
{
	if (!s_ps.own_d3d11_device || !s_ps.unity_d3d11_device || w == 0 || h == 0 || arr == 0) return 0;
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = arr;
	td.Format = ps_sc_dxgi_format(fmt);
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED; // no keyed mutex; array-capable
	HRESULT hr = s_ps.own_d3d11_device->CreateTexture2D(&td, NULL, out_own);
	if (FAILED(hr) || !*out_own) { ps_log("[DisplayXR-PROV] %s CreateTexture2D(own) failed: 0x%08lx\n", label, hr); return 0; }
	IDXGIResource1 *dxgi = NULL;
	hr = (*out_own)->QueryInterface(__uuidof(IDXGIResource1), (void **)&dxgi);
	if (FAILED(hr) || !dxgi) { ps_log("[DisplayXR-PROV] %s QI IDXGIResource1 failed: 0x%08lx\n", label, hr); return 0; }
	hr = dxgi->CreateSharedHandle(NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, out_handle);
	dxgi->Release();
	if (FAILED(hr) || !*out_handle) { ps_log("[DisplayXR-PROV] %s CreateSharedHandle failed: 0x%08lx\n", label, hr); return 0; }
	ID3D11Device1 *unity1 = NULL;
	hr = s_ps.unity_d3d11_device->QueryInterface(__uuidof(ID3D11Device1), (void **)&unity1);
	if (FAILED(hr) || !unity1) { ps_log("[DisplayXR-PROV] %s QI ID3D11Device1(Unity) failed: 0x%08lx\n", label, hr); return 0; }
	hr = unity1->OpenSharedResource1(*out_handle, __uuidof(ID3D11Texture2D), (void **)out_unity);
	unity1->Release();
	if (FAILED(hr) || !*out_unity) { ps_log("[DisplayXR-PROV] %s OpenSharedResource1(Unity) failed: 0x%08lx\n", label, hr); return 0; }
	// Both sides now hold the resource; the NT handle is no longer needed.
	CloseHandle(*out_handle); *out_handle = NULL;
	ps_log("[DisplayXR-PROV] %s: %ux%u arr=%u own=%p unity=%p (D3D11 NT-handle shared)\n", label, w, h,
	       (unsigned)arr, (void *)*out_own, (void *)*out_unity);
	return 1;
}

// Create the D3D11 render target(s) Unity draws into, sized to the swapchain. Handles
// BOTH sub-modes (editor own-device bridge / zero-copy player) x BOTH render modes
// (SPI / MultiPass), keyed on dxr_prov_get_single_pass(). Mirrors ps_create_bridge (D3D12).
//   - EDITOR bridge: SPI = one shared 2-slice array (d3d11_bridge_own/unity); MultiPass =
//     two shared single-slice per-eye textures (d3d11_bridge_*_eye[0/1]). own creates +
//     Unity opens; submit copies the own side into the swapchain image on the own context.
//   - ZERO-COPY player: SPI = nothing (Unity renders straight into the runtime swapchain
//     image); MultiPass = two PLAIN Unity-device single-slice textures (d3d11_bridge_unity_
//     eye[0/1], own side NULL); submit same-device-copies them into the image slices.
static int ps_create_bridge_d3d11(void)
{
	if (!s_ps.unity_d3d11_device) return 0;
	uint32_t w = s_ps.sc_width, h = s_ps.sc_height;
	if (w == 0 || h == 0) return 0;
	int sp = dxr_prov_get_single_pass();

	if (s_ps.d3d11_bridge) {
		if (!s_ps.own_d3d11_device) return 0;
		if (sp) {
			if (s_ps.d3d11_bridge_own) return 1; // already created (realloc releases first)
			return ps_alloc_shared_tex_d3d11(w, h, 2, &s_ps.d3d11_bridge_own, &s_ps.d3d11_bridge_unity,
			                                 &s_ps.d3d11_bridge_handle, s_unity_format,
			                                 "Bridge D3D11 (SPI 2-slice array)");
		}
		if (s_ps.d3d11_bridge_own_eye[0]) return 1; // already created
		for (int e = 0; e < 2; e++) {
			if (!ps_alloc_shared_tex_d3d11(w, h, 1, &s_ps.d3d11_bridge_own_eye[e],
			                               &s_ps.d3d11_bridge_unity_eye[e], &s_ps.d3d11_bridge_handle_eye[e],
			                               s_unity_format,
			                               e == 0 ? "Bridge D3D11 (MultiPass left)" : "Bridge D3D11 (MultiPass right)"))
				return 0;
		}
		return 1;
	}

	// Zero-copy player.
	if (sp) return 1; // Unity renders straight into the runtime images; nothing to allocate.
	if (s_ps.d3d11_bridge_unity_eye[0]) return 1; // already created
	for (int e = 0; e < 2; e++) {
		s_ps.d3d11_bridge_unity_eye[e] = ps_alloc_unity_tex(w, h, 1, s_unity_format, /*typeless=*/1);
		if (!s_ps.d3d11_bridge_unity_eye[e]) {
			ps_log("[DisplayXR-PROV] D3D11 zero-copy MultiPass eye %d target alloc failed\n", e);
			return 0;
		}
	}
	ps_log("[DisplayXR-PROV] D3D11 zero-copy MultiPass: 2 per-eye Unity targets %ux%u\n", w, h);
	return 1;
}

// Cross-device copy sync helpers (#195 editor bridge). Signal after Unity's render;
// wait before the own-device copy; drain the own context so the runtime's weave reads
// finished pixels. Fence path when available, coarse EVENT-query flush otherwise.
static void ps_d3d11_ctx_drain(ID3D11DeviceContext *ctx, ID3D11Device *dev)
{
	if (!ctx || !dev) return;
	ctx->Flush();
	D3D11_QUERY_DESC qd = {}; qd.Query = D3D11_QUERY_EVENT;
	ID3D11Query *q = NULL;
	if (SUCCEEDED(dev->CreateQuery(&qd, &q)) && q) {
		ctx->End(q);
		BOOL done = FALSE;
		while (ctx->GetData(q, &done, sizeof(done), 0) == S_FALSE) { /* spin */ }
		q->Release();
	}
}

// Order the own-device copy AFTER Unity's render into the shared bridge(s). Call once
// per frame, before any own-context CopyResource. Uses the shared fence if available.
static void ps_d3d11_bridge_sync_before_copy(void)
{
	if (!s_ps.d3d11_bridge) return;
	if (s_ps.d3d11_use_fence && s_ps.d3d11_fence_unity && s_ps.d3d11_fence_own &&
	    s_ps.unity_d3d11_context && s_ps.own_d3d11_context) {
		ID3D11DeviceContext4 *uc4 = NULL, *oc4 = NULL;
		if (SUCCEEDED(s_ps.unity_d3d11_context->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&uc4)) && uc4 &&
		    SUCCEEDED(s_ps.own_d3d11_context->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&oc4)) && oc4) {
			s_ps.d3d11_sync_val++;
			uc4->Signal(s_ps.d3d11_fence_unity, s_ps.d3d11_sync_val); // ordered after Unity's render
			s_ps.unity_d3d11_context->Flush();
			oc4->Wait(s_ps.d3d11_fence_own, s_ps.d3d11_sync_val);      // own GPU waits for it
		} else {
			// QI failed → coarse: fully drain Unity's writes on the CPU.
			ps_d3d11_ctx_drain(s_ps.unity_d3d11_context, s_ps.unity_d3d11_device);
		}
		if (uc4) uc4->Release();
		if (oc4) oc4->Release();
	} else {
		// Coarse fallback: CPU-drain Unity's context so the own copy reads finished pixels.
		ps_d3d11_ctx_drain(s_ps.unity_d3d11_context, s_ps.unity_d3d11_device);
	}
}

static int ps_create_bridge(void)
{
	if (!s_ps.own_device || !s_ps.unity_device) return 0;
	uint32_t w = s_ps.sc_width, h = s_ps.sc_height;
	if (w == 0 || h == 0) return 0;

	if (dxr_prov_get_single_pass()) {
		if (s_ps.bridge_own) return 1; // already created
		// SPI: one shared 2-slice array bridge (slice 0 = left, slice 1 = right).
		if (!ps_alloc_shared_tex(w, h, 2, &s_ps.bridge_own, &s_ps.bridge_unity,
		                         &s_ps.bridge_handle, "Bridge (SPI 2-slice array)"))
			return 0;
	} else {
		if (s_ps.bridge_own_eye[0]) return 1; // already created
		// MultiPass: two separate single-slice bridges, one per eye (one texture
		// per pass; textureArraySlice is SPI-only per the IUnityXRDisplay contract).
		for (int e = 0; e < 2; e++) {
			if (!ps_alloc_shared_tex(w, h, 1, &s_ps.bridge_own_eye[e], &s_ps.bridge_unity_eye[e],
			                         &s_ps.bridge_handle_eye[e],
			                         e == 0 ? "Bridge (MultiPass left)" : "Bridge (MultiPass right)"))
				return 0;
		}
	}

	// Cross-device SHARED fence: own_device creates it shared; Unity's device
	// opens the same fence. submit_frame signals it on Unity's queue (after the
	// render) and waits on it on the own queue (before the copy). Device-level and
	// size-independent, so a live-realloc (#172) keeps the existing fence and skips
	// this (recreating it would leak the old one and reset sync_val ordering).
	if (s_ps.unity_queue && !s_ps.shared_fence_own) {
		HRESULT hr2 = s_ps.own_device->CreateFence(0, D3D12_FENCE_FLAG_SHARED,
		        __uuidof(ID3D12Fence), (void **)&s_ps.shared_fence_own);
		if (SUCCEEDED(hr2)) {
			hr2 = s_ps.own_device->CreateSharedHandle(s_ps.shared_fence_own, NULL,
			        GENERIC_ALL, NULL, &s_ps.shared_fence_handle);
			if (SUCCEEDED(hr2) && s_ps.shared_fence_handle)
				s_ps.unity_device->OpenSharedHandle(s_ps.shared_fence_handle,
				        __uuidof(ID3D12Fence), (void **)&s_ps.shared_fence_unity);
		}
		ps_log("[DisplayXR-PROV] Shared sync fence: %s\n",
		       s_ps.shared_fence_unity ? "OK (cross-device render->copy sync)"
		                               : "FAILED (falling back to coarse sync)");
	} else {
		ps_log("[DisplayXR-PROV] No Unity queue → coarse sync only (possible black/tearing)\n");
	}
	return 1;
}
#endif // _WIN32 (D3D own-device / shared-bridge helpers)

// ============================================================================
// Live tile realloc (#172) — track the per-view target size on resize / split /
// mode change, like a real handle app. See dxr_prov_reconcile_size().
// ============================================================================

// Target awaits this many consecutive stable frames before we realloc. An
// interactive resize drag changes GetClientRect every frame; debouncing reallocs
// once the drag settles instead of thrashing the swapchain (the Leia weaver
// stutters during a resize drag regardless — this just avoids churn).
#define PS_REALLOC_DEBOUNCE 6

// Block the CPU until all GPU work touching the bridge/swapchain has retired, so
// they can be safely destroyed. Drains our own copy queue, then Unity's render
// queue via the shared fence (shared_fence_own mirrors unity_queue's signal).
static void ps_drain_gpu(void)
{
#if defined(__APPLE__)
	// Metal (#204): frame-level sync lands with the Metal backend; nothing to
	// drain in Phase 1 (the session never starts on macOS yet).
	return;
#elif defined(_WIN32)
	if (s_ps.own_queue && s_ps.own_fence && s_ps.own_fence_event) {
		s_ps.own_fence_value++;
		s_ps.own_queue->Signal(s_ps.own_fence, s_ps.own_fence_value);
		if (s_ps.own_fence->GetCompletedValue() < s_ps.own_fence_value) {
			s_ps.own_fence->SetEventOnCompletion(s_ps.own_fence_value, s_ps.own_fence_event);
			WaitForSingleObject(s_ps.own_fence_event, INFINITE);
		}
	}
	if (s_ps.unity_queue && s_ps.shared_fence_unity && s_ps.shared_fence_own) {
		s_ps.sync_val++;
		s_ps.unity_queue->Signal(s_ps.shared_fence_unity, s_ps.sync_val);
		if (s_ps.shared_fence_own->GetCompletedValue() < s_ps.sync_val) {
			HANDLE ev = CreateEvent(NULL, FALSE, FALSE, NULL);
			if (ev) {
				s_ps.shared_fence_own->SetEventOnCompletion(s_ps.sync_val, ev);
				WaitForSingleObject(ev, INFINITE);
				CloseHandle(ev);
			}
		}
	}
	// D3D11 editor bridge (#195): CPU-drain both contexts so the bridge textures can be
	// safely destroyed on a live realloc.
	if (s_ps.d3d11_bridge) {
		ps_d3d11_ctx_drain(s_ps.own_d3d11_context, s_ps.own_d3d11_device);
		ps_d3d11_ctx_drain(s_ps.unity_d3d11_context, s_ps.unity_d3d11_device);
	}
#else
	// Linux (#249): no cross-device drain — the Vulkan bridge orders Unity's
	// renders against the session-device copy itself (dxr_pvk_signal_unity_done).
	return;
#endif // _WIN32
}

// (#740 / editor resize crash, task 7) Deferred-release graveyard for the rewrapped
// bridge textures (ADR-001, realloc-scoped). Releasing the old bridges IMMEDIATELY
// lets the D3D12 allocator hand the replacement bridge the SAME pointer address while
// Unity's XRTextureManager is still processing the old texture's destroy
// ASYNCHRONOUSLY — its D3D12 state cache then treats the new resource as the old one
// (address-keyed), skips the initial COMMON→RENDER_TARGET transition, and clears a
// COMMON resource (debug layer id 538: "Expected RENDER_TARGET, Actual
// COMMON|PRESENT" on 'XR Texture [n]'), intermittently escalating to
// DXGI_ERROR_DEVICE_HUNG → device removed → editor fatal on interactive resizes.
// Holding the previous generation until AFTER the new bridges are allocated (and
// flushing it only then) makes address aliasing against live Unity state impossible.
// (Extra-zone tiles realloc through their own path and want the same treatment if
// zone-resize churn ever shows this signature.)
#ifdef _WIN32
#define PS_REALLOC_GRAVE_MAX 16
static IUnknown *s_realloc_grave[PS_REALLOC_GRAVE_MAX];
static int s_realloc_grave_count = 0;

static void ps_realloc_grave_flush(void)
{
	for (int i = 0; i < s_realloc_grave_count; i++)
		if (s_realloc_grave[i]) s_realloc_grave[i]->Release();
	s_realloc_grave_count = 0;
}

static void ps_realloc_grave_stash(IUnknown *p, IUnknown **stash, int *count)
{
	if (p == NULL) return;
	if (*count < PS_REALLOC_GRAVE_MAX) stash[(*count)++] = p;
	else p->Release(); // overflow safety — never expected (max 12 live bridges)
}

// (#747 bug 2 / XR_KHR_D3D12_enable swapchain-image state contract) Every copy into
// an ACQUIRED swapchain image must be bracketed with explicit transitions: the spec
// hands a color image to the app "with a resource state match with
// D3D12_RESOURCE_STATE_RENDER_TARGET" at xrWaitSwapchainImage success, and at
// xrReleaseSwapchainImage "the OpenXR runtime must interpret the image as" being back
// in RENDER_TARGET. Our copies previously relied on implicit COMMON promotion and
// released the image decayed to COMMON — the compositor's next RT-assuming barrier
// then mismatched (debug-layer id 527 on 'DXR.xr_swapchain_img[n]', runtime #747).
// Bracketing RT→COPY_DEST→RT is self-consistent from frame 2 on regardless of the
// image's creation state, and satisfies the release half the compositor depends on.
static void ps_sc_image_barrier(ID3D12GraphicsCommandList *cl, ID3D12Resource *img,
                                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	if (cl == NULL || img == NULL) return;
	D3D12_RESOURCE_BARRIER b = {};
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = img;
	b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	b.Transition.StateBefore = before;
	b.Transition.StateAfter = after;
	cl->ResourceBarrier(1, &b);
}
#endif // _WIN32

// Tear down the primary swapchain + its cross-device bridge(s) (NOT the shared
// fence or own device — those are size-independent), then recreate at the current
// target size via ps_create_swapchain (which recomputes size from the window/zone
// and re-pairs the bridge). Must run between frames with the GPU drained. Returns 1
// if the swapchain was recreated (caller drops+rewraps the Unity textures).
static int ps_recreate_primary_swapchain(void)
{
	ps_drain_gpu();

	// Release an acquired-but-unsubmitted image before destroying the swapchain.
	if (s_ps.image_acquired && s_ps.swapchain && s_ps.pfn_release_swapchain_image) {
		XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
		s_ps.pfn_release_swapchain_image(s_ps.swapchain, &ri);
	}
	s_ps.image_acquired = 0;

	if (s_ps.swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(s_ps.swapchain);
	s_ps.swapchain = XR_NULL_HANDLE;
	s_ps.swapchain_created = 0;
	s_ps.sc_image_count = 0;

#ifdef _WIN32
	// SPI bridge (2-slice) + MultiPass per-eye bridges. Keep the shared fence.
	// STASH instead of Release (see graveyard comment above): the NEW bridges must be
	// allocated while these are still alive so they can't reuse addresses Unity's
	// async texture-destroy still has D3D12 state cached for.
	IUnknown *stash[PS_REALLOC_GRAVE_MAX]; int stash_count = 0;
	ps_realloc_grave_stash(s_ps.bridge_unity, stash, &stash_count); s_ps.bridge_unity = NULL;
	if (s_ps.bridge_handle) { CloseHandle(s_ps.bridge_handle); s_ps.bridge_handle = NULL; }
	ps_realloc_grave_stash(s_ps.bridge_own, stash, &stash_count); s_ps.bridge_own = NULL;
	for (int e = 0; e < 2; e++) {
		ps_realloc_grave_stash(s_ps.bridge_unity_eye[e], stash, &stash_count); s_ps.bridge_unity_eye[e] = NULL;
		if (s_ps.bridge_handle_eye[e]) { CloseHandle(s_ps.bridge_handle_eye[e]); s_ps.bridge_handle_eye[e] = NULL; }
		ps_realloc_grave_stash(s_ps.bridge_own_eye[e], stash, &stash_count); s_ps.bridge_own_eye[e] = NULL;
	}
	// D3D11 size-dependent targets (#195): the SPI bridge (editor), the MultiPass per-eye
	// targets (editor shared + zero-copy plain) — stash + recreate. Keep own device +
	// shared fence (size-independent, like the D3D12 shared fence). The NT handles were
	// already closed inside ps_alloc_shared_tex_d3d11 (fields stay NULL).
	ps_realloc_grave_stash(s_ps.d3d11_bridge_unity, stash, &stash_count); s_ps.d3d11_bridge_unity = NULL;
	ps_realloc_grave_stash(s_ps.d3d11_bridge_own, stash, &stash_count);   s_ps.d3d11_bridge_own = NULL;
	for (int e = 0; e < 2; e++) {
		ps_realloc_grave_stash(s_ps.d3d11_bridge_unity_eye[e], stash, &stash_count); s_ps.d3d11_bridge_unity_eye[e] = NULL;
		ps_realloc_grave_stash(s_ps.d3d11_bridge_own_eye[e], stash, &stash_count);   s_ps.d3d11_bridge_own_eye[e] = NULL;
	}
#endif // _WIN32

	int ok = ps_create_swapchain(); // recomputes target size + re-pairs the bridge

#ifdef _WIN32
	// New bridges exist (their addresses are guaranteed distinct from the stash).
	// Now the generation from the PREVIOUS realloc can finally go, and this
	// generation takes its place until the next one.
	ps_realloc_grave_flush();
	for (int i = 0; i < stash_count; i++)
		s_realloc_grave[s_realloc_grave_count++] = stash[i];
#endif // _WIN32
	ps_log("[DisplayXR-PROV] realloc: primary swapchain+bridge recreated -> %ux%u (%s)\n",
	       s_ps.sc_width, s_ps.sc_height, ok ? "OK" : "FAILED");
	return ok;
}

// The primary swapchain's current target per-view size (matches ps_create_swapchain).
static void ps_primary_target_size(uint32_t *out_w, uint32_t *out_h)
{
	uint32_t w = 0, h = 0;
	if (ps_zone_active()) {
		ps_query_zone_rec_size();
		w = s_ps.zone_rec_w; h = s_ps.zone_rec_h;
	} else {
		uint32_t ww = 0, wh = 0; ps_window_size(&ww, &wh);
		float sx = 0.5f, sy = 0.5f; ps_active_view_scale(&sx, &sy);
		w = (uint32_t)(ww * sx); h = (uint32_t)(wh * sy);
	}
	*out_w = w; *out_h = h;
}

// Debounce + realloc the PRIMARY swapchain to its current target size. Returns 1 if
// it reallocated this call (caller drops+rewraps the primary Unity texture).
static int ps_reconcile_primary(void)
{
	uint32_t tw = 0, th = 0;
	ps_primary_target_size(&tw, &th);
	if (tw == 0 || th == 0) return 0;
	uint32_t tvc = ps_active_view_count();

	// A view-count change (2D↔3D mode switch) is a discrete user action → realloc
	// immediately (no debounce) so the submit count + tile size flip together (#172 P4).
	if (tvc != s_ps.sc_view_count) {
		s_ps.realloc_pending_w = 0; s_ps.realloc_pending_h = 0; s_ps.realloc_stable = 0;
		ps_log("[DisplayXR-PROV] realloc: submit views %u -> %u (mode switch, %ux%u -> %ux%u)\n",
		       s_ps.sc_view_count, tvc, s_ps.sc_width, s_ps.sc_height, tw, th);
		return ps_recreate_primary_swapchain();
	}
	if (tw == s_ps.sc_width && th == s_ps.sc_height) {
		s_ps.realloc_pending_w = 0; s_ps.realloc_pending_h = 0; s_ps.realloc_stable = 0;
		return 0; // already the right size
	}
	// Debounce: require the same new target for PS_REALLOC_DEBOUNCE frames.
	if (tw == s_ps.realloc_pending_w && th == s_ps.realloc_pending_h) {
		if (++s_ps.realloc_stable < PS_REALLOC_DEBOUNCE) return 0;
	} else {
		s_ps.realloc_pending_w = tw; s_ps.realloc_pending_h = th; s_ps.realloc_stable = 0;
		return 0;
	}
	s_ps.realloc_pending_w = 0; s_ps.realloc_pending_h = 0; s_ps.realloc_stable = 0;
	ps_log("[DisplayXR-PROV] realloc: primary target %ux%u -> %ux%u (settled)\n",
	       s_ps.sc_width, s_ps.sc_height, tw, th);
	return ps_recreate_primary_swapchain();
}

static void ps_reconcile_extra_zones(void); // defined with the zone helpers below

// Called at the top of the Unity frame (before the eye textures are wrapped).
// Reconciles the primary tile AND every extra 3D zone tile against their current
// target sizes (window×scaleXY / zone recommended view size), each debounced. Returns
// 1 if the PRIMARY reallocated (caller drops+rewraps the primary texture); extra-zone
// reallocs are signalled per-zone via dxr_prov_consume_zone_rewrap. Between frames only.
int dxr_prov_reconcile_size(void)
{
	if (!s_ps.running || !s_ps.session_ready || !s_ps.swapchain_created) return 0;
	if (s_ps.frame_begun) return 0; // never realloc between begin_frame and submit

#ifdef _WIN32
	// #225: re-poll the live tile size each reconcile so a 3D-window resize
	// flows through — ps_reconcile_primary below re-sizes the swapchain to the
	// new tile, and the app re-authors its zone from displayxr_get_overlay_size.
	if (displayxr_is_shell_mode())
		ps_query_tile_size();
#endif

	int primary_changed = ps_reconcile_primary();
	ps_reconcile_extra_zones();
	return primary_changed;
}

// ============================================================================
// Window-space UI (HUD) overlay layer (#67/#166)
// ============================================================================

// s_pending getter exported by the wsui module (displayxr_window_space_ui.cpp).
// C# DisplayXRWindowSpaceUI sets it via set_texture/set_layer regardless of which
// session is active, so the provider can drive its own window-space layer.

// s_pending getter exported by the Local2D module (displayxr_local2d.cpp). The Metal
// Local2D arm blits this Unity id<MTLTexture> straight into its overlay swapchain image
// (same device); the destination pixel rect comes from provider state (l2d_rect_*).
extern "C" int displayxr_local2d_get_pending(void **out_tex, int *out_w, int *out_h);

// Child-glue (#740, displayxr_win32.c): 1 when the dedicated weave window is a WS_CHILD
// of Unity's container; the parent-client-origin getter converts the glue's SCREEN rect
// to child coords for SetWindowPos.
extern "C" int displayxr_dedicated_is_childglue(void);
extern "C" int displayxr_dedicated_parent_client_origin(int *ox, int *oy);

// Create (or recreate) the wsui overlay swapchain + cross-device bridge sized to
// w×h. Format = B8G8R8A8_UNORM (87) to match Unity's URP wsui RT — CopyTextureRegion
// is invalid across formats and the runtime's DComp path turns a mismatch into a
// device-removal (#82 / runtime#216). Mirrors ps_create_bridge but arraySize=1.
static int ps_create_wsui(int slot, uint32_t w, uint32_t h)
{
	if (slot < 0 || slot >= PS_MAX_WSUI) return 0;
	ProviderWsui *ws = &s_ps.wsui[slot];
	// Vulkan (#247) Phase 1 covers the PRIMARY stereo path only. The secondary
	// composition layers (wsui / Local2D / extra 3D zones) each need their own
	// external-memory bridge and are not wired yet — bail cleanly rather than fall
	// into the D3D12 arm below and dereference a NULL own_device.
#if defined(ENABLE_VULKAN)
	// Vulkan (#336): same shape as the Local2D arm (see ps_create_local2d) — an
	// arraySize=1 swapchain on the session device plus an overlay bridge, created on
	// the render thread only, filled by the plugin-event copy.
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		if (s_wsui_vk_disabled || w == 0 || h == 0 || !dxr_pvk_device_ready()) return 0;
		if (ws->swapchain_created && ws->registered_w == w && ws->registered_h == h)
			return 1;
		if (ws->vk_failed_w == w && ws->vk_failed_h == h) return 0;
		ws->vk_failed_w = w; ws->vk_failed_h = h; // cleared on success below
		if (ws->swapchain && s_ps.pfn_destroy_swapchain) {
			dxr_pvk_overlay_destroy((PS_PVK_OVERLAY_WSUI0 + slot));
			s_ps.pfn_destroy_swapchain(ws->swapchain);
		}
		ws->swapchain = XR_NULL_HANDLE;
		ws->swapchain_created = 0;

		uint32_t fmt_count = 0;
		s_ps.pfn_enumerate_swapchain_formats(s_ps.session, 0, &fmt_count, NULL);
		if (fmt_count == 0) { ps_log("[DisplayXR-PROV] wsui: no swapchain formats\n"); return 0; }
		int64_t formats[32];
		if (fmt_count > 32) fmt_count = 32;
		s_ps.pfn_enumerate_swapchain_formats(s_ps.session, fmt_count, &fmt_count, formats);
		int64_t format = 0;
		for (uint32_t i = 0; i < fmt_count && !format; i++) if (formats[i] == 44) format = 44;
		for (uint32_t i = 0; i < fmt_count && !format; i++) if (formats[i] == 37) format = 37;
		if (!format) {
			ps_log("[DisplayXR-PROV] wsui: runtime offers neither B8G8R8A8_UNORM nor "
			       "R8G8B8A8_UNORM — layer disabled\n");
			return 0;
		}
		// #347: the bridge holds ENCODED canvas bytes (Unity copies them in raw); on a
		// format-honest runtime the swapchain is their _SRGB sibling, filled by a raw copy.
		int64_t bridge_format = format;
		format = ps_encoded_bytes_format(bridge_format, formats, fmt_count);

		XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
		ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
		                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
		                XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
		ci.format = format;
		ci.sampleCount = 1; ci.width = w; ci.height = h;
		ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
		if (XR_FAILED(s_ps.pfn_create_swapchain(s_ps.session, &ci, &ws->swapchain))) {
			ps_log("[DisplayXR-PROV] wsui: xrCreateSwapchain failed\n");
			ws->swapchain = XR_NULL_HANDLE;
			return 0;
		}
		uint32_t count = 0;
		s_ps.pfn_enumerate_swapchain_images(ws->swapchain, 0, &count, NULL);
		if (count > PS_MAX_SWAPCHAIN_IMAGES) count = PS_MAX_SWAPCHAIN_IMAGES;
		XrSwapchainImageVulkanKHR_PS vk_imgs[PS_MAX_SWAPCHAIN_IMAGES] = {};
		for (uint32_t i = 0; i < count; i++) {
			vk_imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR_PS;
			vk_imgs[i].next = NULL;
			vk_imgs[i].image = NULL;
		}
		if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(ws->swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)vk_imgs))) {
			ps_log("[DisplayXR-PROV] wsui: enumerate images (Vulkan) failed\n");
			return 0;
		}
		dxr_pvk_overlay_set_swapchain_images((PS_PVK_OVERLAY_WSUI0 + slot), vk_imgs, count, format);
		if (!dxr_pvk_overlay_create_bridge((PS_PVK_OVERLAY_WSUI0 + slot), w, h, bridge_format)) {
			ps_log("[DisplayXR-PROV] wsui: Vulkan overlay bridge create failed\n");
			return 0;
		}
		ws->w = w; ws->h = h; ws->format = format;
		ws->image_count = count;
		ws->registered_w = w; ws->registered_h = h;
		ws->swapchain_created = 1;
		ws->vk_failed_w = ws->vk_failed_h = 0;
		ps_log("[DisplayXR-PROV] wsui: Vulkan swapchain %ux%u (%u imgs, fmt=%lld) + overlay bridge\n",
		       w, h, count, (long long)format);
		return 1;
	}
#endif
#if defined(__APPLE__)
	// Metal (#206): an arraySize=1 overlay swapchain on Unity's device. No bridge —
	// submit blits the C#-registered Unity id<MTLTexture> straight in (same device).
	if (w == 0 || h == 0) return 0;
	if (s_ps.graphics_api != DXR_GFX_METAL || !s_ps.metal_queue) return 0;
	if (ws->swapchain_created && ws->registered_w == w && ws->registered_h == h)
		return 1; // already sized for this RT

	if (ws->swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(ws->swapchain);
	ws->swapchain = XR_NULL_HANDLE;
	ws->swapchain_created = 0;
	ws->image_acquired = 0;

	// Prefer BGRA8Unorm (80) to match Unity's B8G8R8A8_UNorm OverlayTexture so the
	// submit blit is same-format; fall back to the first enumerated format.
	uint32_t fmt_count = 0;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, 0, &fmt_count, NULL);
	if (fmt_count == 0) { ps_log("[DisplayXR-PROV] wsui: no swapchain formats\n"); return 0; }
	int64_t formats[32];
	if (fmt_count > 32) fmt_count = 32;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, fmt_count, &fmt_count, formats);
	int64_t format = formats[0];
	for (uint32_t i = 0; i < fmt_count; i++) { if (formats[i] == 80) { format = 80; break; } }
	// #358: the canvas holds ENCODED bytes (Gamma: a UNORM RT; Linear: an _SRGB RT that
	// encodes on store), so the swapchain is the _SRGB sibling. The submit blit is a raw byte
	// copy whatever the sRGB-ness of either side (displayxr_metal_blit_textures views the
	// destination in the source's format).
	format = ps_encoded_bytes_format(format, formats, fmt_count);

	XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
	                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
	                XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	ci.format = format;
	ci.sampleCount = 1;
	ci.width = w; ci.height = h;
	ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
	if (XR_FAILED(s_ps.pfn_create_swapchain(s_ps.session, &ci, &ws->swapchain))) {
		ps_log("[DisplayXR-PROV] wsui: xrCreateSwapchain failed\n"); ws->swapchain = XR_NULL_HANDLE; return 0;
	}
	uint32_t count = 0;
	s_ps.pfn_enumerate_swapchain_images(ws->swapchain, 0, &count, NULL);
	if (count > PS_MAX_SWAPCHAIN_IMAGES) count = PS_MAX_SWAPCHAIN_IMAGES;
	for (uint32_t i = 0; i < count; i++) {
		ws->images_metal[i].type = XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR;
		ws->images_metal[i].next = NULL; ws->images_metal[i].texture = NULL;
	}
	if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(ws->swapchain, count, &count,
	        (XrSwapchainImageBaseHeader *)ws->images_metal))) {
		ps_log("[DisplayXR-PROV] wsui: enumerate images (Metal) failed\n"); return 0;
	}
	ws->w = w; ws->h = h; ws->format = format;
	ws->image_count = count;
	ws->registered_w = w; ws->registered_h = h;
	ws->swapchain_created = 1;
	ps_log("[DisplayXR-PROV] wsui: Metal swapchain %ux%u (%u imgs, fmt=%lld)\n",
	       w, h, count, (long long)format);
	return 1;
#elif defined(_WIN32)
	int is_d3d11 = (s_ps.graphics_api == DXR_GFX_D3D11);
	if (w == 0 || h == 0) return 0;
	if (is_d3d11 ? !s_ps.unity_d3d11_device : (!s_ps.own_device || !s_ps.unity_device)) return 0;
	if (ws->swapchain_created && ws->registered_w == w && ws->registered_h == h)
		return 1; // already sized for this RT

	// Tear down any previous (RT resized).
	if (ws->swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(ws->swapchain);
	if (ws->bridge_unity) { ws->bridge_unity->Release(); ws->bridge_unity = NULL; }
	if (ws->bridge_own)   { ws->bridge_own->Release();   ws->bridge_own = NULL; }
	if (ws->bridge_handle) { CloseHandle(ws->bridge_handle); ws->bridge_handle = NULL; }
	if (ws->unity_tex)    { ws->unity_tex->Release();    ws->unity_tex = NULL; }
	if (ws->unity_tex_own){ ws->unity_tex_own->Release(); ws->unity_tex_own = NULL; }
	ws->unity_tex_handle = NULL; // NT handle already closed in ps_alloc_shared_tex_d3d11
	ws->swapchain = XR_NULL_HANDLE;
	ws->swapchain_created = 0;
	ws->image_acquired = 0;

	// --- Overlay swapchain (arraySize=1, format 87 to match Unity URP wsui RT) ---
	uint32_t fmt_count = 0;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, 0, &fmt_count, NULL);
	if (fmt_count == 0) { ps_log("[DisplayXR-PROV] wsui: no swapchain formats\n"); return 0; }
	int64_t formats[32];
	if (fmt_count > 32) fmt_count = 32;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, fmt_count, &fmt_count, formats);
	int64_t format = formats[0];
	for (uint32_t i = 0; i < fmt_count; i++) { if (formats[i] == 87) { format = 87; break; } }
	// #347: encoded canvas bytes, copied raw (CopyResource / CopyTextureRegion) from the
	// B8G8R8A8_UNORM target — so the _SRGB sibling on a format-honest runtime.
	format = ps_encoded_bytes_format(format, formats, fmt_count);

	XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
	                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
	                XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	ci.format = format;
	ci.sampleCount = 1;
	ci.width = w; ci.height = h;
	ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
	if (XR_FAILED(s_ps.pfn_create_swapchain(s_ps.session, &ci, &ws->swapchain))) {
		ps_log("[DisplayXR-PROV] wsui: xrCreateSwapchain failed\n"); ws->swapchain = XR_NULL_HANDLE; return 0;
	}
	uint32_t count = 0;
	s_ps.pfn_enumerate_swapchain_images(ws->swapchain, 0, &count, NULL);
	if (count > PS_MAX_SWAPCHAIN_IMAGES) count = PS_MAX_SWAPCHAIN_IMAGES;
	if (is_d3d11) {
		for (uint32_t i = 0; i < count; i++) {
			ws->images_d3d11[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR;
			ws->images_d3d11[i].next = NULL; ws->images_d3d11[i].texture = NULL;
		}
		if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(ws->swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)ws->images_d3d11))) {
			ps_log("[DisplayXR-PROV] wsui: enumerate images (D3D11) failed\n"); return 0;
		}
	} else {
		for (uint32_t i = 0; i < count; i++) {
			ws->images[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
			ws->images[i].next = NULL; ws->images[i].texture = NULL;
		}
		if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(ws->swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)ws->images))) {
			ps_log("[DisplayXR-PROV] wsui: enumerate images failed\n"); return 0;
		}
	}
	ws->image_count = count;

	if (is_d3d11 && s_ps.d3d11_bridge) {
		// D3D11 editor bridge: an own-device shared BGRA8 texture opened on Unity's device
		// (the C# CopyTexture target); submit copies own->image on the own context.
		if (!ps_alloc_shared_tex_d3d11(w, h, 1, &ws->unity_tex_own, &ws->unity_tex,
		                               &ws->unity_tex_handle, 87, "wsui bridge (D3D11)")) return 0;
	} else if (is_d3d11) {
		// D3D11 zero-copy: a plain Unity-device BGRA8 texture as the C# CopyTexture target;
		// submit same-device-copies it into the acquired image (no bridge).
		ws->unity_tex = ps_alloc_unity_tex(w, h, 1, 87);
		if (!ws->unity_tex) { ps_log("[DisplayXR-PROV] wsui: Unity-device target alloc failed\n"); return 0; }
	} else {
		// --- Cross-device bridge (own_device shared BGRA8, opened on Unity's device) ---
		D3D12_HEAP_PROPERTIES heap = {}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC bd = {};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		bd.Width = w; bd.Height = h; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
		bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		HRESULT hr = s_ps.own_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &bd,
		        D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&ws->bridge_own);
		if (FAILED(hr)) { ps_log("[DisplayXR-PROV] wsui bridge create failed: 0x%08lx\n", hr); return 0; }
		hr = s_ps.own_device->CreateSharedHandle(ws->bridge_own, NULL, GENERIC_ALL, NULL, &ws->bridge_handle);
		if (FAILED(hr) || !ws->bridge_handle) { ps_log("[DisplayXR-PROV] wsui bridge share failed\n"); return 0; }
		hr = s_ps.unity_device->OpenSharedHandle(ws->bridge_handle, __uuidof(ID3D12Resource),
		        (void **)&ws->bridge_unity);
		if (FAILED(hr) || !ws->bridge_unity) { ps_log("[DisplayXR-PROV] wsui bridge open(Unity) failed\n"); return 0; }
	}

	ws->w = w; ws->h = h; ws->format = format;
	ws->registered_w = w; ws->registered_h = h;
	ws->swapchain_created = 1;
	ps_log("[DisplayXR-PROV] wsui: swapchain %ux%u (%u imgs, fmt=%lld) target=%p (%s)\n",
	       w, h, count, (long long)format,
	       is_d3d11 ? (void *)ws->unity_tex : (void *)ws->bridge_unity,
	       is_d3d11 ? "D3D11 zero-copy" : "D3D12 bridge");
	return 1;
#else
	// Linux (#249): the wsui composition layer is inert on the Vulkan backend.
	(void)w; (void)h;
	return 0;
#endif // _WIN32
}

// C# (DisplayXRWindowSpaceUI) calls this to get the Unity-device handle of the wsui
// bridge, then Graphics.CopyTexture's its canvas RT into it each frame. Lazily
// creates the swapchain+bridge sized to w×h. Returns the Unity-side ID3D12Resource*
// (or NULL). Declared DISPLAYXR_EXPORT in the header so it's exported for P/Invoke.
void dxr_prov_get_wsui_bridge_slot(int slot, uint32_t w, uint32_t h,
                                   void **out_ptr, uint32_t *out_w, uint32_t *out_h)
{
	if (out_ptr) *out_ptr = NULL;
	if (out_w) *out_w = 0;
	if (out_h) *out_h = 0;
	if (!s_ps.running || !s_ps.session_ready) return;
#if defined(ENABLE_VULKAN)
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		// Session token, not a texture — see dxr_prov_get_local2d_bridge (#336).
		if (s_wsui_vk_disabled) return;
		uint32_t gen = s_session_generation.load();
		if (out_ptr) *out_ptr = (void *)(uintptr_t)(gen ? gen : 1);
		if (out_w) *out_w = w;
		if (out_h) *out_h = h;
		return;
	}
#endif
	if (slot < 0 || slot >= PS_MAX_WSUI) return;
	ProviderWsui *ws = &s_ps.wsui[slot];
	if (!ps_create_wsui(slot, w, h)) return;
#ifdef _WIN32
	if (out_ptr) *out_ptr = (s_ps.graphics_api == DXR_GFX_D3D11)
	                            ? (void *)ws->unity_tex : (void *)ws->bridge_unity;
	if (out_w) *out_w = ws->w;
	if (out_h) *out_h = ws->h;
#endif
}

void dxr_prov_get_wsui_bridge(uint32_t w, uint32_t h,
                              void **out_ptr, uint32_t *out_w, uint32_t *out_h)
{
	dxr_prov_get_wsui_bridge_slot(0, w, h, out_ptr, out_w, out_h);
}

// Per-frame: if a wsui texture is registered and the bridge is ready, copy
// wsui_bridge_own -> the acquired overlay swapchain image (own device) and fill
// out_layer. Returns 1 if the layer should be submitted, else 0. Called from
// dxr_prov_submit_frame AFTER the projection bridge copy (own_cmd_list is free and
// the shared-fence wait already ordered the own queue after Unity's writes).
// The XrCompositionLayerWindowSpaceDXR fields every backend fills the same way.
static void ps_fill_wsui_layer(const ProviderWsui *ws, XrCompositionLayerWindowSpaceDXR *out_layer,
                               float lx, float ly, float lw, float lh, float ldisp)
{
	out_layer->type = XR_TYPE_COMPOSITION_LAYER_WINDOW_SPACE_DXR;
	out_layer->next = NULL;
	out_layer->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
	out_layer->subImage.swapchain = ws->swapchain;
	out_layer->subImage.imageRect.offset = {0, 0};
	out_layer->subImage.imageRect.extent = {(int32_t)ws->w, (int32_t)ws->h};
	out_layer->subImage.imageArrayIndex = 0;
	out_layer->x = lx; out_layer->y = ly;
	out_layer->width = lw; out_layer->height = lh;
	out_layer->disparity = ldisp;
}

static int ps_submit_wsui(int slot, XrCompositionLayerWindowSpaceDXR *out_layer)
{
	if (!out_layer || slot < 0 || slot >= PS_MAX_WSUI) return 0;
	ProviderWsui *ws = &s_ps.wsui[slot];
	memset(out_layer, 0, sizeof(*out_layer));
#if defined(ENABLE_VULKAN)
	// Vulkan (#336): twin of the Local2D arm in ps_submit_local2d.
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		if (s_wsui_vk_disabled) return 0;
		void *tex = NULL; int tw = 0, th = 0;
		float lx = 0, ly = 0, lw = 0, lh = 0, ldisp = 0;
		if (!displayxr_window_space_ui_get_pending_slot(slot, &tex, &tw, &th, &lx, &ly, &lw, &lh, &ldisp))
			return 0;
		if (!ps_create_wsui(slot, (uint32_t)tw, (uint32_t)th)) return 0;
		// Only content copied from the texture registered in this slot NOW: a slot taken
		// over by another component must not show the previous owner's last image.
		if (!dxr_pvk_overlay_has_content(PS_PVK_OVERLAY_WSUI0 + slot) ||
		    dxr_pvk_overlay_content_source(PS_PVK_OVERLAY_WSUI0 + slot) != tex)
			return 0;

		uint32_t idx = 0;
		XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
		if (XR_FAILED(s_ps.pfn_acquire_swapchain_image(ws->swapchain, &ai, &idx)) ||
		    idx >= ws->image_count)
			return 0;
		XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
		wi.timeout = 1000000000;
		s_ps.pfn_wait_swapchain_image(ws->swapchain, &wi);
		int copied = dxr_pvk_overlay_copy_to_swapchain_image((PS_PVK_OVERLAY_WSUI0 + slot), idx);
		XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
		s_ps.pfn_release_swapchain_image(ws->swapchain, &ri);
		if (!copied) return 0;

		ps_fill_wsui_layer(ws, out_layer, lx, ly, lw, lh, ldisp);
		return 1;
	}
#endif
#if defined(__APPLE__)
	// Metal (#206): blit the C#-registered Unity id<MTLTexture> into the acquired
	// overlay swapchain image (same device, session queue), then submit the layer.
	if (s_ps.graphics_api != DXR_GFX_METAL) return 0;
	void *tex = NULL; int tw = 0, th = 0;
	float lx = 0, ly = 0, lw = 0, lh = 0, ldisp = 0;
	if (!displayxr_window_space_ui_get_pending_slot(slot, &tex, &tw, &th, &lx, &ly, &lw, &lh, &ldisp))
		return 0; // no UI texture registered this frame
	if (!ps_create_wsui(slot, (uint32_t)tw, (uint32_t)th)) return 0;
	if (!ws->swapchain_created || ws->image_count == 0) return 0;

	uint32_t idx = 0;
	XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
	if (XR_FAILED(s_ps.pfn_acquire_swapchain_image(ws->swapchain, &ai, &idx)) ||
	    idx >= ws->image_count)
		return 0;
	XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
	wi.timeout = 1000000000;
	s_ps.pfn_wait_swapchain_image(ws->swapchain, &wi);

	// Same-device blit Unity UI texture -> acquired image on the session queue.
	// Ordered after Unity's OverlayCamera render by the frame's order_weave wait
	// CB (session-queue FIFO — order_weave is committed earlier in submit); the
	// compositor's weave at xrEndFrame is FIFO after this blit on the same queue.
	if (ws->images_metal[idx].texture)
		displayxr_metal_blit_textures(s_ps.metal_queue, tex, ws->images_metal[idx].texture);

	XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	s_ps.pfn_release_swapchain_image(ws->swapchain, &ri);

	ps_fill_wsui_layer(ws, out_layer, lx, ly, lw, lh, ldisp);
	return 1;
#elif defined(_WIN32)

	void *tex = NULL; int tw = 0, th = 0;
	float lx = 0, ly = 0, lw = 0, lh = 0, ldisp = 0;
	if (!displayxr_window_space_ui_get_pending_slot(slot, &tex, &tw, &th, &lx, &ly, &lw, &lh, &ldisp))
		return 0;
	int is_d3d11 = (s_ps.graphics_api == DXR_GFX_D3D11);
	if (!ws->swapchain_created || ws->image_count == 0 ||
	    (is_d3d11 ? !ws->unity_tex : !ws->bridge_own))
		return 0; // C# hasn't requested the target yet (no get_wsui_bridge call)

	// Acquire + wait an overlay swapchain image.
	uint32_t idx = 0;
	XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
	if (XR_FAILED(s_ps.pfn_acquire_swapchain_image(ws->swapchain, &ai, &idx)) ||
	    idx >= ws->image_count)
		return 0;
	XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
	wi.timeout = 1000000000;
	s_ps.pfn_wait_swapchain_image(ws->swapchain, &wi);

	if (is_d3d11 && s_ps.d3d11_bridge) {
		// D3D11 editor bridge: own-context copy own-side shared tex -> acquired image
		// (the frame's single fence Wait already ordered the own context after Unity).
		if (ws->images_d3d11[idx].texture && ws->unity_tex_own && s_ps.own_d3d11_context)
			s_ps.own_d3d11_context->CopyResource(ws->images_d3d11[idx].texture, ws->unity_tex_own);
	} else if (is_d3d11) {
		// D3D11 zero-copy: same-device copy Unity target -> acquired image (no bridge/fence).
		if (ws->images_d3d11[idx].texture && ws->unity_tex && s_ps.unity_d3d11_context)
			s_ps.unity_d3d11_context->CopyResource(ws->images_d3d11[idx].texture, ws->unity_tex);
	} else
	// own_device copy bridge -> swapchain image (single subresource).
	if (ws->images[idx].texture && s_ps.own_cmd_list) {
		s_ps.own_cmd_alloc->Reset();
		s_ps.own_cmd_list->Reset(s_ps.own_cmd_alloc, NULL);
		ps_sc_image_barrier(s_ps.own_cmd_list, ws->images[idx].texture,
		                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
		D3D12_TEXTURE_COPY_LOCATION dl = {};
		dl.pResource = ws->images[idx].texture;
		dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION sl = {};
		sl.pResource = ws->bridge_own;
		sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
		s_ps.own_cmd_list->CopyTextureRegion(&dl, 0, 0, 0, &sl, NULL);
		ps_sc_image_barrier(s_ps.own_cmd_list, ws->images[idx].texture,
		                    D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
		s_ps.own_cmd_list->Close();
		ID3D12CommandList *lists[] = { s_ps.own_cmd_list };
		s_ps.own_queue->ExecuteCommandLists(1, lists);
		s_ps.own_fence_value++;
		s_ps.own_queue->Signal(s_ps.own_fence, s_ps.own_fence_value);
		if (s_ps.own_fence->GetCompletedValue() < s_ps.own_fence_value) {
			s_ps.own_fence->SetEventOnCompletion(s_ps.own_fence_value, s_ps.own_fence_event);
			WaitForSingleObject(s_ps.own_fence_event, INFINITE);
		}
	}

	XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	s_ps.pfn_release_swapchain_image(ws->swapchain, &ri);

	ps_fill_wsui_layer(ws, out_layer, lx, ly, lw, lh, ldisp);
	return 1;
#else
	// Linux without ENABLE_VULKAN: no backend can submit wsui.
	return 0;
#endif // _WIN32
}

// ============================================================================
// Local2D layer (#166 Phase B) — mirrors the wsui bridge, but XrCompositionLayer-
// Local2DEXT at a client-window PIXEL rect (the 2D band). BGRA8 to match Unity's URP RT.
// ============================================================================

static int ps_create_local2d(uint32_t w, uint32_t h)
{
#if defined(ENABLE_VULKAN)
	// Vulkan (#336): an arraySize=1 swapchain on the session device plus an overlay
	// bridge of the same format. Unity fills the bridge from a plugin event
	// (dxr_pvk_overlay_record_unity_copy); submit copies it into the acquired image.
	// RENDER THREAD ONLY: the bridge create shares the session command buffer with the
	// per-frame copies, so the main-thread getter never calls this on Vulkan.
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		if (w == 0 || h == 0 || !dxr_pvk_device_ready()) return 0;
		if (s_ps.l2d_swapchain_created && s_ps.l2d_registered_w == w && s_ps.l2d_registered_h == h)
			return 1;
		// This runs from submit every frame. A failure for a given size is not going to
		// heal by retrying (format, swapchain or external-memory import), and each retry
		// costs a device-idle teardown, so remember it until the size changes.
		if (s_ps.l2d_vk_failed_w == w && s_ps.l2d_vk_failed_h == h) return 0;
		s_ps.l2d_vk_failed_w = w; s_ps.l2d_vk_failed_h = h; // cleared on success below
		if (s_ps.l2d_swapchain && s_ps.pfn_destroy_swapchain) {
			dxr_pvk_overlay_destroy(PS_PVK_OVERLAY_LOCAL2D);
			s_ps.pfn_destroy_swapchain(s_ps.l2d_swapchain);
		}
		s_ps.l2d_swapchain = XR_NULL_HANDLE;
		s_ps.l2d_swapchain_created = 0;

		// Prefer B8G8R8A8_UNORM (44): the same family as Unity's BGRA overlay RT, so the
		// Unity-side copy is a raw copy, and the twin of D3D's 87. R8G8B8A8_UNORM (37) is
		// the fallback (the Unity-side copy then blits to swap the channels).
		uint32_t fmt_count = 0;
		s_ps.pfn_enumerate_swapchain_formats(s_ps.session, 0, &fmt_count, NULL);
		if (fmt_count == 0) { ps_log("[DisplayXR-PROV] local2d: no swapchain formats\n"); return 0; }
		int64_t formats[32];
		if (fmt_count > 32) fmt_count = 32;
		s_ps.pfn_enumerate_swapchain_formats(s_ps.session, fmt_count, &fmt_count, formats);
		int64_t format = 0;
		for (uint32_t i = 0; i < fmt_count && !format; i++) if (formats[i] == 44) format = 44;
		for (uint32_t i = 0; i < fmt_count && !format; i++) if (formats[i] == 37) format = 37;
		if (!format) {
			ps_log("[DisplayXR-PROV] local2d: runtime offers neither B8G8R8A8_UNORM nor "
			       "R8G8B8A8_UNORM — layer disabled\n");
			return 0;
		}
		// #347: the bridge holds ENCODED canvas bytes (Unity copies them in raw); on a
		// format-honest runtime the swapchain is their _SRGB sibling, filled by a raw copy.
		int64_t bridge_format = format;
		format = ps_encoded_bytes_format(bridge_format, formats, fmt_count);

		XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
		ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
		                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
		                XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
		ci.format = format;
		ci.sampleCount = 1; ci.width = w; ci.height = h;
		ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
		if (XR_FAILED(s_ps.pfn_create_swapchain(s_ps.session, &ci, &s_ps.l2d_swapchain))) {
			ps_log("[DisplayXR-PROV] local2d: xrCreateSwapchain failed\n");
			s_ps.l2d_swapchain = XR_NULL_HANDLE;
			return 0;
		}
		uint32_t count = 0;
		s_ps.pfn_enumerate_swapchain_images(s_ps.l2d_swapchain, 0, &count, NULL);
		if (count > PS_MAX_SWAPCHAIN_IMAGES) count = PS_MAX_SWAPCHAIN_IMAGES;
		XrSwapchainImageVulkanKHR_PS vk_imgs[PS_MAX_SWAPCHAIN_IMAGES] = {};
		for (uint32_t i = 0; i < count; i++) {
			vk_imgs[i].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR_PS;
			vk_imgs[i].next = NULL;
			vk_imgs[i].image = NULL;
		}
		if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(s_ps.l2d_swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)vk_imgs))) {
			ps_log("[DisplayXR-PROV] local2d: enumerate images (Vulkan) failed\n");
			return 0;
		}
		dxr_pvk_overlay_set_swapchain_images(PS_PVK_OVERLAY_LOCAL2D, vk_imgs, count, format);
		if (!dxr_pvk_overlay_create_bridge(PS_PVK_OVERLAY_LOCAL2D, w, h, bridge_format)) {
			ps_log("[DisplayXR-PROV] local2d: Vulkan overlay bridge create failed\n");
			return 0;
		}
		s_ps.l2d_w = w; s_ps.l2d_h = h; s_ps.l2d_format = format;
		s_ps.l2d_image_count = count;
		s_ps.l2d_registered_w = w; s_ps.l2d_registered_h = h;
		s_ps.l2d_swapchain_created = 1;
		s_ps.l2d_vk_failed_w = s_ps.l2d_vk_failed_h = 0;
		ps_log("[DisplayXR-PROV] local2d: Vulkan swapchain %ux%u (%u imgs, fmt=%lld) + overlay bridge\n",
		       w, h, count, (long long)format);
		return 1;
	}
#endif
#if defined(__APPLE__)
	// Metal (#206): an arraySize=1 overlay swapchain on Unity's device. No bridge —
	// submit blits the C#-registered Unity id<MTLTexture> straight in (same device).
	// Twin of the wsui Metal arm (ps_create_wsui); the only difference downstream is
	// a pixel rect at submit (XrCompositionLayerLocal2DDXR) rather than fractional.
	if (w == 0 || h == 0) return 0;
	if (s_ps.graphics_api != DXR_GFX_METAL || !s_ps.metal_queue) return 0;
	if (s_ps.l2d_swapchain_created && s_ps.l2d_registered_w == w && s_ps.l2d_registered_h == h)
		return 1; // already sized for this RT

	if (s_ps.l2d_swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(s_ps.l2d_swapchain);
	s_ps.l2d_swapchain = XR_NULL_HANDLE;
	s_ps.l2d_swapchain_created = 0;

	// Prefer BGRA8Unorm (80) to match Unity's B8G8R8A8_UNorm OverlayTexture so the
	// submit blit is same-format; fall back to the first enumerated format.
	uint32_t fmt_count = 0;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, 0, &fmt_count, NULL);
	if (fmt_count == 0) { ps_log("[DisplayXR-PROV] local2d: no swapchain formats\n"); return 0; }
	int64_t formats[32];
	if (fmt_count > 32) fmt_count = 32;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, fmt_count, &fmt_count, formats);
	int64_t format = formats[0];
	for (uint32_t i = 0; i < fmt_count; i++) { if (formats[i] == 80) { format = 80; break; } }
	// #358: the canvas holds ENCODED bytes (Gamma: a UNORM RT; Linear: an _SRGB RT that
	// encodes on store), so the swapchain is the _SRGB sibling. The submit blit is a raw byte
	// copy whatever the sRGB-ness of either side (displayxr_metal_blit_textures views the
	// destination in the source's format).
	format = ps_encoded_bytes_format(format, formats, fmt_count);

	XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
	                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
	                XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	ci.format = format;
	ci.sampleCount = 1; ci.width = w; ci.height = h;
	ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
	if (XR_FAILED(s_ps.pfn_create_swapchain(s_ps.session, &ci, &s_ps.l2d_swapchain))) {
		ps_log("[DisplayXR-PROV] local2d: xrCreateSwapchain failed\n"); s_ps.l2d_swapchain = XR_NULL_HANDLE; return 0;
	}
	uint32_t count = 0;
	s_ps.pfn_enumerate_swapchain_images(s_ps.l2d_swapchain, 0, &count, NULL);
	if (count > PS_MAX_SWAPCHAIN_IMAGES) count = PS_MAX_SWAPCHAIN_IMAGES;
	for (uint32_t i = 0; i < count; i++) {
		s_ps.l2d_images_metal[i].type = XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR;
		s_ps.l2d_images_metal[i].next = NULL; s_ps.l2d_images_metal[i].texture = NULL;
	}
	if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(s_ps.l2d_swapchain, count, &count,
	        (XrSwapchainImageBaseHeader *)s_ps.l2d_images_metal))) {
		ps_log("[DisplayXR-PROV] local2d: enumerate images (Metal) failed\n"); return 0;
	}
	s_ps.l2d_w = w; s_ps.l2d_h = h; s_ps.l2d_format = format;
	s_ps.l2d_image_count = count;
	s_ps.l2d_registered_w = w; s_ps.l2d_registered_h = h;
	s_ps.l2d_swapchain_created = 1;
	ps_log("[DisplayXR-PROV] local2d: Metal swapchain %ux%u (%u imgs, fmt=%lld)\n",
	       w, h, count, (long long)format);
	return 1;
#elif defined(_WIN32)
	int is_d3d11 = (s_ps.graphics_api == DXR_GFX_D3D11);
	if (w == 0 || h == 0) return 0;
	if (is_d3d11 ? !s_ps.unity_d3d11_device : (!s_ps.own_device || !s_ps.unity_device)) return 0;
	if (s_ps.l2d_swapchain_created && s_ps.l2d_registered_w == w && s_ps.l2d_registered_h == h)
		return 1;
	if (s_ps.l2d_swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(s_ps.l2d_swapchain);
	if (s_ps.l2d_bridge_unity)  { s_ps.l2d_bridge_unity->Release();  s_ps.l2d_bridge_unity = NULL; }
	if (s_ps.l2d_bridge_own)    { s_ps.l2d_bridge_own->Release();    s_ps.l2d_bridge_own = NULL; }
	if (s_ps.l2d_bridge_handle) { CloseHandle(s_ps.l2d_bridge_handle); s_ps.l2d_bridge_handle = NULL; }
	if (s_ps.l2d_unity_tex)     { s_ps.l2d_unity_tex->Release();     s_ps.l2d_unity_tex = NULL; }
	if (s_ps.l2d_unity_tex_own) { s_ps.l2d_unity_tex_own->Release(); s_ps.l2d_unity_tex_own = NULL; }
	s_ps.l2d_unity_tex_handle = NULL; // NT handle already closed in ps_alloc_shared_tex_d3d11
	s_ps.l2d_swapchain = XR_NULL_HANDLE;
	s_ps.l2d_swapchain_created = 0;

	uint32_t fmt_count = 0;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, 0, &fmt_count, NULL);
	if (fmt_count == 0) { ps_log("[DisplayXR-PROV] local2d: no swapchain formats\n"); return 0; }
	int64_t formats[32];
	if (fmt_count > 32) fmt_count = 32;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, fmt_count, &fmt_count, formats);
	int64_t format = formats[0];
	for (uint32_t i = 0; i < fmt_count; i++) { if (formats[i] == 87) { format = 87; break; } }
	// #347: encoded canvas bytes, copied raw (CopyResource / CopyTextureRegion) from the
	// B8G8R8A8_UNORM target — so the _SRGB sibling on a format-honest runtime.
	format = ps_encoded_bytes_format(format, formats, fmt_count);

	XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
	                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
	                XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	ci.format = format;
	ci.sampleCount = 1; ci.width = w; ci.height = h;
	ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
	if (XR_FAILED(s_ps.pfn_create_swapchain(s_ps.session, &ci, &s_ps.l2d_swapchain))) {
		ps_log("[DisplayXR-PROV] local2d: xrCreateSwapchain failed\n"); s_ps.l2d_swapchain = XR_NULL_HANDLE; return 0;
	}
	uint32_t count = 0;
	s_ps.pfn_enumerate_swapchain_images(s_ps.l2d_swapchain, 0, &count, NULL);
	if (count > PS_MAX_SWAPCHAIN_IMAGES) count = PS_MAX_SWAPCHAIN_IMAGES;
	if (is_d3d11) {
		for (uint32_t i = 0; i < count; i++) {
			s_ps.l2d_images_d3d11[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR;
			s_ps.l2d_images_d3d11[i].next = NULL; s_ps.l2d_images_d3d11[i].texture = NULL;
		}
		if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(s_ps.l2d_swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)s_ps.l2d_images_d3d11))) {
			ps_log("[DisplayXR-PROV] local2d: enumerate images (D3D11) failed\n"); return 0;
		}
	} else {
		for (uint32_t i = 0; i < count; i++) {
			s_ps.l2d_images[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR;
			s_ps.l2d_images[i].next = NULL; s_ps.l2d_images[i].texture = NULL;
		}
		if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(s_ps.l2d_swapchain, count, &count,
		        (XrSwapchainImageBaseHeader *)s_ps.l2d_images))) {
			ps_log("[DisplayXR-PROV] local2d: enumerate images failed\n"); return 0;
		}
	}
	s_ps.l2d_image_count = count;

	if (is_d3d11 && s_ps.d3d11_bridge) {
		if (!ps_alloc_shared_tex_d3d11(w, h, 1, &s_ps.l2d_unity_tex_own, &s_ps.l2d_unity_tex,
		                               &s_ps.l2d_unity_tex_handle, 87, "local2d bridge (D3D11)")) return 0;
	} else if (is_d3d11) {
		s_ps.l2d_unity_tex = ps_alloc_unity_tex(w, h, 1, 87);
		if (!s_ps.l2d_unity_tex) { ps_log("[DisplayXR-PROV] local2d: Unity-device target alloc failed\n"); return 0; }
	} else {
		D3D12_HEAP_PROPERTIES heap = {}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC bd = {};
		bd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		bd.Width = w; bd.Height = h; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
		bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		bd.SampleDesc.Count = 1;
		bd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		HRESULT hr = s_ps.own_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &bd,
		        D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&s_ps.l2d_bridge_own);
		if (FAILED(hr)) { ps_log("[DisplayXR-PROV] local2d bridge create failed: 0x%08lx\n", hr); return 0; }
		hr = s_ps.own_device->CreateSharedHandle(s_ps.l2d_bridge_own, NULL, GENERIC_ALL, NULL, &s_ps.l2d_bridge_handle);
		if (FAILED(hr) || !s_ps.l2d_bridge_handle) { ps_log("[DisplayXR-PROV] local2d bridge share failed\n"); return 0; }
		hr = s_ps.unity_device->OpenSharedHandle(s_ps.l2d_bridge_handle, __uuidof(ID3D12Resource),
		        (void **)&s_ps.l2d_bridge_unity);
		if (FAILED(hr) || !s_ps.l2d_bridge_unity) { ps_log("[DisplayXR-PROV] local2d bridge open(Unity) failed\n"); return 0; }
	}

	s_ps.l2d_w = w; s_ps.l2d_h = h; s_ps.l2d_format = format;
	s_ps.l2d_registered_w = w; s_ps.l2d_registered_h = h;
	s_ps.l2d_swapchain_created = 1;
	ps_log("[DisplayXR-PROV] local2d: swapchain %ux%u (%u imgs) target=%p (%s)\n",
	       w, h, count,
	       is_d3d11 ? (void *)s_ps.l2d_unity_tex : (void *)s_ps.l2d_bridge_unity,
	       is_d3d11 ? "D3D11 zero-copy" : "D3D12 bridge");
	return 1;
#else
	// Linux (#249): the Local2D composition layer is inert on the Vulkan backend.
	(void)w; (void)h;
	return 0;
#endif // _WIN32
}

void dxr_prov_get_local2d_bridge(uint32_t w, uint32_t h,
                                 void **out_ptr, uint32_t *out_w, uint32_t *out_h)
{
	if (out_ptr) *out_ptr = NULL;
	if (out_w) *out_w = 0;
	if (out_h) *out_h = 0;
	if (!s_ps.running || !s_ps.session_ready) return;
#if defined(ENABLE_VULKAN)
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		// No Unity-wrappable handle on Vulkan (#336): C# fills the bridge through the
		// plugin event instead. Hand back a non-zero SESSION token so its "new session
		// -> re-push the rect" detection keeps working. The swapchain + bridge are
		// created lazily on the render thread in ps_submit_local2d.
		uint32_t gen = s_session_generation.load();
		if (out_ptr) *out_ptr = (void *)(uintptr_t)(gen ? gen : 1);
		if (out_w) *out_w = w;
		if (out_h) *out_h = h;
		return;
	}
#endif
	if (!ps_create_local2d(w, h)) return;
#ifdef _WIN32
	if (out_ptr) *out_ptr = (s_ps.graphics_api == DXR_GFX_D3D11)
	                            ? (void *)s_ps.l2d_unity_tex : (void *)s_ps.l2d_bridge_unity;
	if (out_w) *out_w = s_ps.l2d_w;
	if (out_h) *out_h = s_ps.l2d_h;
#endif
}

int dxr_prov_local2d_needs_copy(void)
{
#if defined(ENABLE_VULKAN)
	if (s_ps.graphics_api == DXR_GFX_VULKAN)
		return dxr_pvk_overlay_needs_copy(PS_PVK_OVERLAY_LOCAL2D);
#endif
	return 0;
}

int dxr_prov_wsui_needs_copy_slot(int slot)
{
#if defined(ENABLE_VULKAN)
	if (s_ps.graphics_api == DXR_GFX_VULKAN && slot >= 0 && slot < PS_MAX_WSUI)
		return dxr_pvk_overlay_needs_copy(PS_PVK_OVERLAY_WSUI0 + slot);
#endif
	(void)slot;
	return 0;
}

void dxr_prov_wsui_request_copy_slot(int slot)
{
#if defined(ENABLE_VULKAN)
	if (s_ps.graphics_api == DXR_GFX_VULKAN && slot >= 0 && slot < PS_MAX_WSUI)
		dxr_pvk_overlay_request_copy(PS_PVK_OVERLAY_WSUI0 + slot);
#endif
	(void)slot;
}

void dxr_prov_local2d_request_copy(void)
{
#if defined(ENABLE_VULKAN)
	if (s_ps.graphics_api == DXR_GFX_VULKAN)
		dxr_pvk_overlay_request_copy(PS_PVK_OVERLAY_LOCAL2D);
#endif
}

void dxr_prov_set_local2d_rect(int32_t x, int32_t y, int32_t w, int32_t h)
{
	if (w <= 0 || h <= 0) { s_ps.l2d_rect_set = 0; return; }
	s_ps.l2d_rect_x = x; s_ps.l2d_rect_y = y; s_ps.l2d_rect_w = w; s_ps.l2d_rect_h = h;
	s_ps.l2d_rect_set = 1;
}

// The XrCompositionLayerLocal2DDXR fields every backend fills the same way.
static void ps_fill_local2d_layer(XrCompositionLayerLocal2DDXR *out_layer)
{
	out_layer->type = XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR;
	out_layer->next = NULL;
	// Unity Canvas is straight (unpremultiplied) alpha — flag it so the runtime
	// doesn't double-darken.
	out_layer->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
	                        XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
	out_layer->subImage.swapchain = s_ps.l2d_swapchain;
	out_layer->subImage.imageRect.offset = {0, 0};
	out_layer->subImage.imageRect.extent = {(int32_t)s_ps.l2d_w, (int32_t)s_ps.l2d_h};
	out_layer->subImage.imageArrayIndex = 0;
	// Destination is a client-window PIXEL rect (XrRect2Di), NOT fractional.
	out_layer->rect.offset = {s_ps.l2d_rect_x, s_ps.l2d_rect_y};
	out_layer->rect.extent = {s_ps.l2d_rect_w, s_ps.l2d_rect_h};
}

// Per-frame: copy the Local2D bridge into its overlay swapchain image and fill the
// layer (XrCompositionLayerLocal2DDXR, dest = client-window pixel rect). Returns 1
// if the layer should be submitted. Called from submit after the projection copy.
static int ps_submit_local2d(XrCompositionLayerLocal2DDXR *out_layer)
{
	if (!out_layer) return 0;
	memset(out_layer, 0, sizeof(*out_layer));
	// A Local2D layer the runtime didn't enable fails the WHOLE xrEndFrame with
	// XR_ERROR_LAYER_INVALID (black panel). Never submit one without the extension.
	if (!s_ps.has_local_3d_zone) return 0;
#if defined(ENABLE_VULKAN)
	// Vulkan (#336): size from the C#-registered texture, create lazily (render
	// thread), copy the overlay bridge into the acquired image. Unity's copy into the
	// bridge was recorded by the plugin event earlier this frame and has landed:
	// the eye path drained Unity's queue (dxr_pvk_signal_unity_done) before we run.
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		if (!s_ps.l2d_rect_set) return 0;
		void *tex = NULL; int tw = 0, th = 0;
		if (!displayxr_local2d_get_pending(&tex, &tw, &th)) return 0;
		if (!ps_create_local2d((uint32_t)tw, (uint32_t)th)) return 0;
		// A fresh bridge holds uninitialised memory until Unity's first copy lands, and
		// content copied from a texture no longer registered is someone else's.
		if (!dxr_pvk_overlay_has_content(PS_PVK_OVERLAY_LOCAL2D) ||
		    dxr_pvk_overlay_content_source(PS_PVK_OVERLAY_LOCAL2D) != tex)
			return 0;

		uint32_t idx = 0;
		XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
		if (XR_FAILED(s_ps.pfn_acquire_swapchain_image(s_ps.l2d_swapchain, &ai, &idx)) ||
		    idx >= s_ps.l2d_image_count)
			return 0;
		XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
		wi.timeout = 1000000000;
		s_ps.pfn_wait_swapchain_image(s_ps.l2d_swapchain, &wi);
		int copied = dxr_pvk_overlay_copy_to_swapchain_image(PS_PVK_OVERLAY_LOCAL2D, idx);
		XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
		s_ps.pfn_release_swapchain_image(s_ps.l2d_swapchain, &ri);
		if (!copied) return 0;

		ps_fill_local2d_layer(out_layer);
		return 1;
	}
#endif
#if defined(__APPLE__)
	// Metal (#206): blit the C#-registered Unity id<MTLTexture> into the acquired
	// Local2D swapchain image (same device, session queue), then submit the layer at
	// the client-window PIXEL rect. Twin of ps_submit_wsui; the rect comes from
	// provider state (dxr_prov_set_local2d_rect), not the pending reader.
	if (s_ps.graphics_api != DXR_GFX_METAL) return 0;
	if (!s_ps.l2d_rect_set) return 0; // no destination rect pushed this frame
	void *tex = NULL; int tw = 0, th = 0;
	if (!displayxr_local2d_get_pending(&tex, &tw, &th))
		return 0; // no Local2D texture registered
	if (!ps_create_local2d((uint32_t)tw, (uint32_t)th)) return 0;
	if (!s_ps.l2d_swapchain_created || s_ps.l2d_image_count == 0) return 0;

	uint32_t idx = 0;
	XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
	if (XR_FAILED(s_ps.pfn_acquire_swapchain_image(s_ps.l2d_swapchain, &ai, &idx)) ||
	    idx >= s_ps.l2d_image_count)
		return 0;
	XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
	wi.timeout = 1000000000;
	s_ps.pfn_wait_swapchain_image(s_ps.l2d_swapchain, &wi);

	// Same-device blit Unity Local2D texture -> acquired image on the session queue.
	// Ordered after Unity's overlay-camera render by the frame's order_weave wait CB
	// (session-queue FIFO); the compositor's weave at xrEndFrame is FIFO after it.
	if (s_ps.l2d_images_metal[idx].texture)
		displayxr_metal_blit_textures(s_ps.metal_queue, tex, s_ps.l2d_images_metal[idx].texture);

	XrSwapchainImageReleaseInfo ri_mtl = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	s_ps.pfn_release_swapchain_image(s_ps.l2d_swapchain, &ri_mtl);

	ps_fill_local2d_layer(out_layer);
	return 1;
#elif defined(_WIN32)
	int is_d3d11 = (s_ps.graphics_api == DXR_GFX_D3D11);
	if (!s_ps.l2d_rect_set || !s_ps.l2d_swapchain_created || s_ps.l2d_image_count == 0 ||
	    (is_d3d11 ? !s_ps.l2d_unity_tex : !s_ps.l2d_bridge_own))
		return 0;

	uint32_t idx = 0;
	XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
	if (XR_FAILED(s_ps.pfn_acquire_swapchain_image(s_ps.l2d_swapchain, &ai, &idx)) ||
	    idx >= s_ps.l2d_image_count)
		return 0;
	XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
	wi.timeout = 1000000000;
	s_ps.pfn_wait_swapchain_image(s_ps.l2d_swapchain, &wi);

	if (is_d3d11 && s_ps.d3d11_bridge) {
		// D3D11 editor bridge: own-context copy own-side shared tex -> acquired image.
		if (s_ps.l2d_images_d3d11[idx].texture && s_ps.l2d_unity_tex_own && s_ps.own_d3d11_context)
			s_ps.own_d3d11_context->CopyResource(s_ps.l2d_images_d3d11[idx].texture, s_ps.l2d_unity_tex_own);
	} else if (is_d3d11) {
		// D3D11 zero-copy: same-device copy Unity target -> acquired image (no bridge/fence).
		if (s_ps.l2d_images_d3d11[idx].texture && s_ps.l2d_unity_tex && s_ps.unity_d3d11_context)
			s_ps.unity_d3d11_context->CopyResource(s_ps.l2d_images_d3d11[idx].texture, s_ps.l2d_unity_tex);
	} else
	if (s_ps.l2d_images[idx].texture && s_ps.own_cmd_list) {
		s_ps.own_cmd_alloc->Reset();
		s_ps.own_cmd_list->Reset(s_ps.own_cmd_alloc, NULL);
		ps_sc_image_barrier(s_ps.own_cmd_list, s_ps.l2d_images[idx].texture,
		                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
		D3D12_TEXTURE_COPY_LOCATION dl = {};
		dl.pResource = s_ps.l2d_images[idx].texture;
		dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION sl = {};
		sl.pResource = s_ps.l2d_bridge_own;
		sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
		s_ps.own_cmd_list->CopyTextureRegion(&dl, 0, 0, 0, &sl, NULL);
		ps_sc_image_barrier(s_ps.own_cmd_list, s_ps.l2d_images[idx].texture,
		                    D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
		s_ps.own_cmd_list->Close();
		ID3D12CommandList *lists[] = { s_ps.own_cmd_list };
		s_ps.own_queue->ExecuteCommandLists(1, lists);
		s_ps.own_fence_value++;
		s_ps.own_queue->Signal(s_ps.own_fence, s_ps.own_fence_value);
		if (s_ps.own_fence->GetCompletedValue() < s_ps.own_fence_value) {
			s_ps.own_fence->SetEventOnCompletion(s_ps.own_fence_value, s_ps.own_fence_event);
			WaitForSingleObject(s_ps.own_fence_event, INFINITE);
		}
	}

	XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	s_ps.pfn_release_swapchain_image(s_ps.l2d_swapchain, &ri);

	ps_fill_local2d_layer(out_layer);
	return 1;
#else
	// Linux without ENABLE_VULKAN: no backend can submit Local2D.
	return 0;
#endif // _WIN32
}

// ============================================================================
// Extra 3D zones (#166 Phase B2) — per-zone swapchain + bridge + locate + copy,
// mirroring the primary zone path. The primary zone stays on the top-level fields.
// ============================================================================

static void ps_query_extra_zone_rec(ProviderExtraZone *z)
{
	z->rec_w = z->rect_w > 0 ? (uint32_t)z->rect_w : 0;
	z->rec_h = z->rect_h > 0 ? (uint32_t)z->rect_h : 0;
	if (s_ps.pfn_get_zone_view_size && z->valid && s_ps.session != XR_NULL_HANDLE) {
		XrRect2Di rect = {{z->rect_x, z->rect_y}, {z->rect_w, z->rect_h}};
		XrExtent2Di rec = {0, 0};
		if (XR_SUCCEEDED(s_ps.pfn_get_zone_view_size(s_ps.session, &rect, &rec)) && rec.width > 0 && rec.height > 0) {
			z->rec_w = (uint32_t)rec.width; z->rec_h = (uint32_t)rec.height;
		}
	}
}

static int ps_create_extra_zone(ProviderExtraZone *z)
{
	// See ps_create_wsui: Vulkan Phase 1 is the primary stereo path only (#247).
	// The app-authored PRIMARY 3D zone still works (it only sizes the main
	// swapchain); it is the EXTRA zones' own swapchains + bridges that are missing.
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		static int warned = 0;
		if (!warned) {
			warned = 1;
			ps_log("[DisplayXR-PROV] extra zones: not supported on the Vulkan backend yet "
			       "(#247 Phase 1) — multi-zone layers inert\n");
		}
		return 0;
	}
#if defined(__APPLE__)
	// Metal (#206): zero-copy extra zone — an arraySize=2 swapchain whose per-eye slice
	// views Unity renders straight into (no bridge, no blit). Mirrors the primary Metal
	// swapchain arm in ps_create_swapchain. PopulateNextFrameDesc rotates to acquired_index.
	if (z->swapchain_created) return 1;
	if (!z->valid || !s_ps.session_ready) return 0;
	if (s_ps.graphics_api != DXR_GFX_METAL || !s_ps.metal_queue) return 0;
	ps_query_extra_zone_rec(z);
	uint32_t w = z->rec_w, h = z->rec_h;
	if (w == 0 || h == 0) return 0;

	uint32_t fmt_count = 0;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, 0, &fmt_count, NULL);
	if (fmt_count == 0) return 0;
	int64_t formats[32]; if (fmt_count > 32) fmt_count = 32;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, fmt_count, &fmt_count, formats);
	int64_t format = formats[0];
	for (uint32_t i = 0; i < fmt_count; i++) { if (formats[i] == 70) { format = 70; break; } if (formats[i] == 80) format = 80; }
	// #358 (twin of the D3D arm below): a Gamma project's zone renders hold ENCODED bytes, so the
	// zone swapchain is the _SRGB sibling and Unity renders through UNORM views of it. Linear
	// projects keep UNORM: their zone targets are not sRGB-flagged, so Unity stores linear
	// values, which is what a UNORM swapchain means (the format-honest runtime encodes them).
	int64_t zone_sc_format = s_color_space_linear ? format : ps_encoded_bytes_format(format, formats, fmt_count);
	int64_t zone_view_fmt = (zone_sc_format != format) ? format : 0;

	XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	ci.format = zone_sc_format; ci.sampleCount = 1; ci.width = w; ci.height = h;
	ci.faceCount = 1; ci.arraySize = 2; ci.mipCount = 1;
	if (XR_FAILED(s_ps.pfn_create_swapchain(s_ps.session, &ci, &z->swapchain))) { z->swapchain = XR_NULL_HANDLE; return 0; }
	z->sc_width = w; z->sc_height = h; z->sc_format = format;
	uint32_t count = 0;
	s_ps.pfn_enumerate_swapchain_images(z->swapchain, 0, &count, NULL);
	if (count > PS_MAX_SWAPCHAIN_IMAGES) count = PS_MAX_SWAPCHAIN_IMAGES;
	z->sc_image_count = count;
	for (uint32_t i = 0; i < count; i++) { z->sc_images_metal[i].type = XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR; z->sc_images_metal[i].next = NULL; z->sc_images_metal[i].texture = NULL; }
	if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(z->swapchain, count, &count, (XrSwapchainImageBaseHeader *)z->sc_images_metal))) return 0;

	// Zero-copy slice views (id<MTLTexture> view per image×eye). The glue parks retired
	// generations in its graveyard (ADR-001), so recreate just re-enumerates.
	for (uint32_t i = 0; i < count; i++) {
		z->unity_tex_metal[i] = dxr_prov_metal_format_view(z->sc_images_metal[i].texture, zone_view_fmt);
		if (!z->unity_tex_metal[i]) { ps_log("[DisplayXR-PROV] extra zone id=%u: Metal SPI view [%u] failed\n", z->zone_id, i); return 0; }
		for (uint32_t e = 0; e < 2; e++) {
			z->eye_view_metal[i][e] = dxr_prov_metal_slice_view(z->sc_images_metal[i].texture, e, zone_view_fmt);
			if (!z->eye_view_metal[i][e]) { ps_log("[DisplayXR-PROV] extra zone id=%u: Metal slice view [%u][%u] failed\n", z->zone_id, i, e); return 0; }
		}
	}
	z->swapchain_created = 1;
	ps_log("[DisplayXR-PROV] extra zone id=%u: Metal swapchain %ux%u (%u imgs, fmt=%lld, unity view fmt=%lld, zero-copy slice views)\n",
	       z->zone_id, w, h, count, (long long)zone_sc_format, (long long)format);
	return 1;
#elif defined(_WIN32)
	if (z->swapchain_created) return 1;
	if (!z->valid || !s_ps.session_ready) return 0;
	ps_query_extra_zone_rec(z);
	uint32_t w = z->rec_w, h = z->rec_h;
	if (w == 0 || h == 0) return 0;

	uint32_t fmt_count = 0;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, 0, &fmt_count, NULL);
	if (fmt_count == 0) return 0;
	int64_t formats[32]; if (fmt_count > 32) fmt_count = 32;
	s_ps.pfn_enumerate_swapchain_formats(s_ps.session, fmt_count, &fmt_count, formats);
	int64_t format = formats[0];
	for (uint32_t i = 0; i < fmt_count; i++) { if (formats[i] == 28) { format = 28; break; } if (formats[i] == 87) format = 87; }
	// #347: a Gamma project's zone targets hold ENCODED bytes (raw-copied below), so on a
	// format-honest runtime the zone swapchain is their _SRGB sibling. Unity's targets keep
	// `format`. Linear projects are unchanged (their zone targets are not sRGB-flagged).
	int64_t zone_sc_format = s_color_space_linear ? format : ps_encoded_bytes_format(format, formats, fmt_count);

	XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	ci.format = zone_sc_format; ci.sampleCount = 1; ci.width = w; ci.height = h;
	ci.faceCount = 1; ci.arraySize = 2; ci.mipCount = 1;
	if (XR_FAILED(s_ps.pfn_create_swapchain(s_ps.session, &ci, &z->swapchain))) { z->swapchain = XR_NULL_HANDLE; return 0; }
	z->sc_width = w; z->sc_height = h; z->sc_format = format;
	int is_d3d11 = (s_ps.graphics_api == DXR_GFX_D3D11);
	uint32_t count = 0;
	s_ps.pfn_enumerate_swapchain_images(z->swapchain, 0, &count, NULL);
	if (count > PS_MAX_SWAPCHAIN_IMAGES) count = PS_MAX_SWAPCHAIN_IMAGES;
	z->sc_image_count = count;
	if (is_d3d11) {
		for (uint32_t i = 0; i < count; i++) { z->sc_images_d3d11[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR; z->sc_images_d3d11[i].next = NULL; z->sc_images_d3d11[i].texture = NULL; }
		if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(z->swapchain, count, &count, (XrSwapchainImageBaseHeader *)z->sc_images_d3d11))) return 0;
	} else {
		for (uint32_t i = 0; i < count; i++) { z->sc_images[i].type = XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR; z->sc_images[i].next = NULL; z->sc_images[i].texture = NULL; }
		if (XR_FAILED(s_ps.pfn_enumerate_swapchain_images(z->swapchain, count, &count, (XrSwapchainImageBaseHeader *)z->sc_images))) return 0;
	}

	// Bridge(s). ps_alloc_shared_tex reads s_ps.sc_format for the D3D12 format; the
	// extra zone picks the SAME format as the primary, so this matches. D3D11 is always
	// SPI (gated in session_start) → editor bridge uses an own-device 2-slice shared
	// target + own-context copy; player zero-copy uses a plain Unity-device 2-slice target.
	int sp = dxr_prov_get_single_pass();
	if (is_d3d11 && s_ps.d3d11_bridge) {
		if (!ps_alloc_shared_tex_d3d11(w, h, 2, &z->unity_tex_own, &z->unity_tex,
		                               &z->unity_tex_handle, format, "extra-zone bridge (D3D11)")) return 0;
	} else if (is_d3d11) {
		z->unity_tex = ps_alloc_unity_tex(w, h, 2, format);
		if (!z->unity_tex) { ps_log("[DisplayXR-PROV] extra zone id=%u: Unity-device target alloc failed\n", z->zone_id); return 0; }
	} else if (sp) {
		if (!ps_alloc_shared_tex(w, h, 2, &z->bridge_own, &z->bridge_unity, &z->bridge_handle, "extra-zone bridge (SPI)")) return 0;
	} else {
		if (!ps_alloc_shared_tex(w, h, 1, &z->bridge_own_eye[0], &z->bridge_unity_eye[0], &z->bridge_handle_eye[0], "extra-zone bridge L")) return 0;
		if (!ps_alloc_shared_tex(w, h, 1, &z->bridge_own_eye[1], &z->bridge_unity_eye[1], &z->bridge_handle_eye[1], "extra-zone bridge R")) return 0;
	}
	z->swapchain_created = 1;
	ps_log("[DisplayXR-PROV] extra zone id=%u: swapchain %ux%u + %s (sp=%d)\n", z->zone_id, w, h,
	       !is_d3d11 ? "bridge(s)"
	           : (s_ps.d3d11_bridge ? "own-device shared target (D3D11 editor bridge)"
	                                : "Unity-device target (D3D11 zero-copy)"), sp);
	return 1;
#else
	// Linux (#249): extra 3D display zones are inert on the Vulkan backend.
	return 0;
#endif // _WIN32
}

// Create all pending extra-zone swapchains/bridges (called at session-ready + lazily).
static void ps_create_extra_zones(void)
{
	for (uint32_t i = 0; i < s_ps.extra_zone_count; i++)
		if (s_ps.extra_zones[i].valid && !s_ps.extra_zones[i].swapchain_created)
			ps_create_extra_zone(&s_ps.extra_zones[i]);
}

// Live tile realloc (#172) for an extra zone: drain, release+destroy the zone's
// swapchain+bridge(s), recreate at the current recommended view size, and set the
// rewrap latch so the Unity side re-wraps this zone's texture(s). Runs between frames.
static int ps_recreate_extra_zone(ProviderExtraZone *z)
{
	ps_drain_gpu();
	if (z->image_acquired && z->swapchain && s_ps.pfn_release_swapchain_image) {
		XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
		s_ps.pfn_release_swapchain_image(z->swapchain, &ri);
	}
	z->image_acquired = 0;
	if (z->swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(z->swapchain);
	z->swapchain = XR_NULL_HANDLE;
	z->swapchain_created = 0;
	z->sc_image_count = 0;
#ifdef _WIN32
	if (z->bridge_unity) { z->bridge_unity->Release(); z->bridge_unity = NULL; }
	if (z->bridge_handle) { CloseHandle(z->bridge_handle); z->bridge_handle = NULL; }
	if (z->bridge_own)   { z->bridge_own->Release();   z->bridge_own = NULL; }
	if (z->unity_tex)    { z->unity_tex->Release();    z->unity_tex = NULL; }
	if (z->unity_tex_own){ z->unity_tex_own->Release(); z->unity_tex_own = NULL; } // D3D11 editor bridge
	z->unity_tex_handle = NULL; // NT handle already closed in ps_alloc_shared_tex_d3d11
	for (int e = 0; e < 2; e++) {
		if (z->bridge_unity_eye[e]) { z->bridge_unity_eye[e]->Release(); z->bridge_unity_eye[e] = NULL; }
		if (z->bridge_handle_eye[e]) { CloseHandle(z->bridge_handle_eye[e]); z->bridge_handle_eye[e] = NULL; }
		if (z->bridge_own_eye[e])   { z->bridge_own_eye[e]->Release();   z->bridge_own_eye[e] = NULL; }
	}
#else
	// Metal: no bridges to release. The retired slice views are parked in the glue's
	// graveyard by the next dxr_prov_metal_slice_view call (ADR-001 deferred destruction);
	// zero them so ps_create_extra_zone repopulates cleanly.
	for (uint32_t i = 0; i < PS_MAX_SWAPCHAIN_IMAGES; i++)
		for (uint32_t e = 0; e < 2; e++) z->eye_view_metal[i][e] = NULL;
#endif
	int ok = ps_create_extra_zone(z);
	z->needs_rewrap = 1;
	ps_log("[DisplayXR-PROV] realloc: extra zone id=%u swapchain+bridge recreated -> %ux%u (%s)\n",
	       z->zone_id, z->sc_width, z->sc_height, ok ? "OK" : "FAILED");
	return ok;
}

// Reconcile every extra zone's tile against its current recommended view size,
// debounced. Runs inside dxr_prov_reconcile_size after the primary. Recreated zones
// set needs_rewrap (consumed by dxr_prov_consume_zone_rewrap).
static void ps_reconcile_extra_zones(void)
{
	for (uint32_t i = 0; i < s_ps.extra_zone_count; i++) {
		ProviderExtraZone *z = &s_ps.extra_zones[i];
		if (!z->valid || !z->swapchain_created) continue;
		ps_query_extra_zone_rec(z);
		uint32_t tw = z->rec_w, th = z->rec_h;
		if (tw == 0 || th == 0) continue;
		if (tw == z->sc_width && th == z->sc_height) {
			z->realloc_pending_w = 0; z->realloc_pending_h = 0; z->realloc_stable = 0;
			continue;
		}
		if (tw == z->realloc_pending_w && th == z->realloc_pending_h) {
			if (++z->realloc_stable < PS_REALLOC_DEBOUNCE) continue;
		} else {
			z->realloc_pending_w = tw; z->realloc_pending_h = th; z->realloc_stable = 0;
			continue;
		}
		z->realloc_pending_w = 0; z->realloc_pending_h = 0; z->realloc_stable = 0;
		ps_log("[DisplayXR-PROV] realloc: extra zone id=%u target %ux%u -> %ux%u (settled)\n",
		       z->zone_id, z->sc_width, z->sc_height, tw, th);
		ps_recreate_extra_zone(z);
	}
}

// Consume the rewrap latch for extra zone `index` (0-based). Returns 1 (and clears)
// if that zone was just reallocated and its Unity texture(s) must be re-wrapped.
int dxr_prov_consume_zone_rewrap(uint32_t index)
{
	if (index >= PS_MAX_ZONES - 1) return 0;
	ProviderExtraZone *z = &s_ps.extra_zones[index];
	if (!z->needs_rewrap) return 0;
	z->needs_rewrap = 0;
	return 1;
}

// Locate each extra zone (zone-scoped, XrDisplayZoneDXR chained) → z->views, and
// acquire its swapchain image. Mirrors the primary locate in dxr_prov_begin_frame.
static void ps_locate_extra_zones(XrTime display_time)
{
	for (uint32_t i = 0; i < s_ps.extra_zone_count; i++) {
		ProviderExtraZone *z = &s_ps.extra_zones[i];
		z->view_count = 0;
		if (!z->valid) continue;
		if (!z->swapchain_created) ps_create_extra_zone(z);
		if (s_ps.local_space == XR_NULL_HANDLE || !s_ps.pfn_locate_views) continue;

		XrViewLocateInfo li = {XR_TYPE_VIEW_LOCATE_INFO};
		li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
		li.displayTime = display_time; li.space = s_ps.local_space;
		XrView views[PS_MAX_VIEWS]; for (int k = 0; k < PS_MAX_VIEWS; k++) views[k] = {XR_TYPE_VIEW};
		XrViewState vstate = {XR_TYPE_VIEW_STATE};
		XrDisplayRigDXR display_rig = {XR_TYPE_DISPLAY_RIG_DXR};
		XrCameraRigDXR  camera_rig  = {XR_TYPE_CAMERA_RIG_DXR};
		XrDisplayZoneDXR zone = {XR_TYPE_DISPLAY_ZONE_DXR};
		XrPosef rig_pose = s_ps.display_pose_set ? s_ps.display_pose : XrPosef{{0, 0, 0, 1}, {0, 0, 0}};
		if (s_ps.has_view_rig) {
			if (s_ps.camera_centric) {
				camera_rig.pose = rig_pose;
				camera_rig.ipdFactor = s_ps.tunables_set ? s_ps.ipd_factor : 1.0f;
				camera_rig.parallaxFactor = s_ps.tunables_set ? s_ps.parallax_factor : 1.0f;
				camera_rig.convergenceDiopters = s_ps.inv_convergence_distance;
				camera_rig.verticalFov = 2.0f * atanf(s_ps.fov_override);
				camera_rig.metersToVirtual = ps_camera_rig_m2v(); // #496
				li.next = &camera_rig;
			} else {
				float vdh = s_ps.display_info.is_valid && s_ps.display_info.height_m > 0.0f ? s_ps.display_info.height_m : 0.2f;
				display_rig.pose = rig_pose;
				display_rig.virtualDisplayHeight = (s_ps.tunables_set && s_ps.virtual_display_height > 0.0f) ? s_ps.virtual_display_height : vdh;
				display_rig.ipdFactor = s_ps.tunables_set ? s_ps.ipd_factor : 1.0f;
				display_rig.parallaxFactor = s_ps.tunables_set ? s_ps.parallax_factor : 1.0f;
				display_rig.perspectiveFactor = s_ps.tunables_set ? s_ps.perspective_factor : 1.0f;
				li.next = &display_rig;
			}
			zone.zoneId = z->zone_id;
			zone.rect.offset = {z->rect_x, z->rect_y};
			zone.rect.extent = {z->rect_w, z->rect_h};
			zone.next = li.next; li.next = &zone;
		}
		XrWin32TextureTargetFrameDXR tt_locate; // (#471) same target as the primary locate
		li.next = dxr_tt_chain_frame(&tt_locate, li.next, li.displayTime, 0);
		uint32_t vcount = 0;
		if (XR_SUCCEEDED(s_ps.pfn_locate_views(s_ps.session, &li, &vstate, PS_MAX_VIEWS, &vcount, views)) && vcount >= 1) {
			uint32_t n = vcount < 2 ? vcount : 2;
			for (uint32_t k = 0; k < n; k++) {
				z->views[k].position[0] = views[k].pose.position.x;
				z->views[k].position[1] = views[k].pose.position.y;
				z->views[k].position[2] = views[k].pose.position.z;
				z->views[k].orientation[0] = views[k].pose.orientation.x;
				z->views[k].orientation[1] = views[k].pose.orientation.y;
				z->views[k].orientation[2] = views[k].pose.orientation.z;
				z->views[k].orientation[3] = views[k].pose.orientation.w;
				z->views[k].fov[0] = views[k].fov.angleLeft;
				z->views[k].fov[1] = views[k].fov.angleRight;
				z->views[k].fov[2] = views[k].fov.angleUp;
				z->views[k].fov[3] = views[k].fov.angleDown;
				z->views[k].valid = s_ps.has_view_rig ? 1 : 0;
			}
			if (n == 1) { z->views[1] = z->views[0]; n = 2; }
			z->view_count = n;
		}
		if (z->swapchain_created && !z->image_acquired) {
			uint32_t idx = 0; XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
			if (XR_SUCCEEDED(s_ps.pfn_acquire_swapchain_image(z->swapchain, &ai, &idx))) {
				XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi.timeout = 1000000000;
				s_ps.pfn_wait_swapchain_image(z->swapchain, &wi);
				z->image_acquired = 1; z->acquired_index = idx;
			}
		}
	}
}

// Copy an extra zone's bridge → its acquired swapchain image + release (mirrors the
// primary copy). Cross-device fence-synced against Unity's render.
static void ps_copy_extra_zone(ProviderExtraZone *z)
{
	if (!z->swapchain_created || !z->image_acquired || z->acquired_index >= z->sc_image_count) return;
#if defined(__APPLE__)
	// Metal zone copy lands with Phase 4 (#206); release the acquired image so the
	// swapchain doesn't wedge if a zone was ever created.
	XrSwapchainImageReleaseInfo ri_mac = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	s_ps.pfn_release_swapchain_image(z->swapchain, &ri_mac);
	z->image_acquired = 0;
	return;
#elif defined(_WIN32)
	if (s_ps.graphics_api == DXR_GFX_D3D11) {
		// CopyResource copies both 2-slice array layers, then release. EDITOR bridge: own
		// context copies the own-side shared target (the frame's fence Wait already ordered
		// the own context after Unity). PLAYER zero-copy: same-device copy the Unity target.
		if (s_ps.d3d11_bridge) {
			if (z->sc_images_d3d11[z->acquired_index].texture && z->unity_tex_own && s_ps.own_d3d11_context)
				s_ps.own_d3d11_context->CopyResource(z->sc_images_d3d11[z->acquired_index].texture, z->unity_tex_own);
		} else {
			if (z->sc_images_d3d11[z->acquired_index].texture && z->unity_tex && s_ps.unity_d3d11_context)
				s_ps.unity_d3d11_context->CopyResource(z->sc_images_d3d11[z->acquired_index].texture, z->unity_tex);
		}
		XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
		s_ps.pfn_release_swapchain_image(z->swapchain, &ri);
		z->image_acquired = 0;
		return;
	}
	int sp = dxr_prov_get_single_pass();
	ID3D12Resource *dst = z->sc_images[z->acquired_index].texture;
	ID3D12Resource *copy_src = sp ? z->bridge_own : z->bridge_own_eye[0];
	if (dst && copy_src && s_ps.own_cmd_list) {
		s_ps.own_cmd_alloc->Reset();
		s_ps.own_cmd_list->Reset(s_ps.own_cmd_alloc, NULL);
		ps_sc_image_barrier(s_ps.own_cmd_list, dst,
		                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
		for (UINT slice = 0; slice < 2; slice++) {
			D3D12_TEXTURE_COPY_LOCATION dl = {}; dl.pResource = dst; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = slice;
			D3D12_TEXTURE_COPY_LOCATION sl = {}; sl.pResource = sp ? z->bridge_own : z->bridge_own_eye[slice]; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = sp ? slice : 0;
			s_ps.own_cmd_list->CopyTextureRegion(&dl, 0, 0, 0, &sl, NULL);
		}
		ps_sc_image_barrier(s_ps.own_cmd_list, dst,
		                    D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
		s_ps.own_cmd_list->Close();
		if (s_ps.shared_fence_unity && s_ps.shared_fence_own && s_ps.unity_queue) {
			s_ps.sync_val++;
			s_ps.unity_queue->Signal(s_ps.shared_fence_unity, s_ps.sync_val);
			s_ps.own_queue->Wait(s_ps.shared_fence_own, s_ps.sync_val);
		}
		ID3D12CommandList *lists[] = { s_ps.own_cmd_list };
		s_ps.own_queue->ExecuteCommandLists(1, lists);
		s_ps.own_fence_value++;
		s_ps.own_queue->Signal(s_ps.own_fence, s_ps.own_fence_value);
		if (s_ps.own_fence->GetCompletedValue() < s_ps.own_fence_value) {
			s_ps.own_fence->SetEventOnCompletion(s_ps.own_fence_value, s_ps.own_fence_event);
			WaitForSingleObject(s_ps.own_fence_event, INFINITE);
		}
	}
	XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	s_ps.pfn_release_swapchain_image(z->swapchain, &ri);
	z->image_acquired = 0;
#else
	// Linux (#249): extra 3D zones inert — no acquired image to copy or release.
	return;
#endif // _WIN32
}

// Getters for the display-provider (Unity texture wrap + render passes).
void *dxr_prov_get_extra_zone_bridge(uint32_t ei, uint32_t *w, uint32_t *h)
{
	if (ei >= PS_MAX_ZONES - 1) return NULL;
	ProviderExtraZone *z = &s_ps.extra_zones[ei];
	if (w) *w = z->sc_width; if (h) *h = z->sc_height;
#ifdef _WIN32
	// D3D11 (#195): the Unity side wraps the 2-slice Unity-device target (plain in zero-copy,
	// the Unity-opened side of the shared bridge in editor bridge mode — same pointer).
	if (s_ps.graphics_api == DXR_GFX_D3D11) return (void *)z->unity_tex;
	return (void *)z->bridge_unity;
#else
	return NULL; // Metal zones land in Phase 4 (#206)
#endif
}

void *dxr_prov_get_extra_zone_bridge_eye(uint32_t ei, uint32_t eye, uint32_t *w, uint32_t *h)
{
	if (ei >= PS_MAX_ZONES - 1 || eye > 1) return NULL;
	ProviderExtraZone *z = &s_ps.extra_zones[ei];
	if (w) *w = z->sc_width; if (h) *h = z->sc_height;
#ifdef _WIN32
	return (void *)z->bridge_unity_eye[eye];
#else
	return NULL; // Metal zones land in Phase 4 (#206)
#endif
}

void dxr_prov_get_extra_zone_view(uint32_t ei, uint32_t eye, DxrProvView *out_view)
{
	if (!out_view) return;
	if (ei >= PS_MAX_ZONES - 1 || eye > 1) { memset(out_view, 0, sizeof(*out_view)); return; }
	*out_view = s_ps.extra_zones[ei].views[eye];
}

#ifdef __APPLE__
// Metal zero-copy extra-zone getters (display-provider TU). Cousins of the primary's
// dxr_prov_get_metal_eye_view — the display provider wraps each image×eye slice view and
// PopulateNextFrameDesc rotates to the zone's acquired image index each frame.
extern "C" void *dxr_prov_get_extra_zone_metal_eye_view(uint32_t ei, uint32_t img, uint32_t eye)
{
	if (ei >= PS_MAX_ZONES - 1 || img >= PS_MAX_SWAPCHAIN_IMAGES || eye > 1) return NULL;
	return s_ps.extra_zones[ei].eye_view_metal[img][eye];
}
// The whole arraySize=2 image (SPI wraps it as one 2-slice Unity texture, like the primary).
extern "C" void *dxr_prov_get_extra_zone_metal_image(uint32_t ei, uint32_t img)
{
	if (ei >= PS_MAX_ZONES - 1 || img >= PS_MAX_SWAPCHAIN_IMAGES) return NULL;
	return s_ps.extra_zones[ei].unity_tex_metal[img]; // the image, or its UNORM view (#358)
}
extern "C" uint32_t dxr_prov_get_extra_zone_image_count(uint32_t ei)
{
	if (ei >= PS_MAX_ZONES - 1) return 0;
	return s_ps.extra_zones[ei].sc_image_count;
}
extern "C" uint32_t dxr_prov_get_extra_zone_acquired_index(uint32_t ei)
{
	if (ei >= PS_MAX_ZONES - 1) return 0;
	return s_ps.extra_zones[ei].acquired_index;
}
#endif // __APPLE__

// ============================================================================
// Lifecycle
// ============================================================================

// ============================================================================
// Weave-to-texture PROBE (experiment/provider-weave-to-texture)
//
// Env-gated diagnostic (DISPLAYXR_PROV_TEXTURE_PROBE=1). Binds the session in
// TEXTURE MODE: passes a shared texture HANDLE on XrWin32WindowBindingCreateInfoDXR
// so the runtime weaves the FINAL output into an app-provided texture instead of
// presenting to the overlay window (windowHandle stays set for weaver position
// tracking, mirroring test_apps/texture/cube_zones_texture_*). After a warmup gate
// we read that texture back to a .bmp — proof the PLAIN (non-zones) projection
// weave-to-texture is correct before building the GameView mirror-blit on top.
//
// Fully additive/reversible: with the env var unset every path is skipped and the
// session binds exactly as before (windowHandle only). Windows/D3D-only TU.
// NOTE: in texture mode the runtime does NOT present, so the overlay/dedicated
// window stays blank while the probe runs — the .bmp is the success signal.
// ============================================================================
static int              s_probe_enabled = 0;    // texture mode active (dxr_prov_set_texture_mode / env)
static int              s_probe_readback = 0;   // .bmp readback armed — DISPLAYXR_PROV_TEXTURE_PROBE only
#ifdef _WIN32
static ID3D11Texture2D *s_probe_tex11   = NULL;  // shared texture (D3D11 bind, own device)
static ID3D12Resource  *s_probe_tex12   = NULL;  // shared texture (D3D12 bind)
static HANDLE           s_probe_handle  = NULL;  // shared HANDLE handed to the runtime
#endif
static unsigned         s_probe_frames  = 0;     // submit counter (dump gate)
static int              s_probe_dumped  = 0;     // one-shot readback done
static const unsigned   kProbeDumpFrame = 150;   // warmup gate (matches ref app)
// Initial GameView render rect, stashed from C# BEFORE session_start so the forced
// full-window zone (and thus the rendered tile size + the runtime's woven region) is
// born at the panel's native resolution. See dxr_prov_set_initial_gameview_rect docs.
static int s_init_gv_x = 0, s_init_gv_y = 0, s_init_gv_w = 0, s_init_gv_h = 0;
// GameView panel physical px, captured each frame from info.mirrorRtDesc (the
// authoritative Game-view render size — logical-vs-physical unambiguous, unlike the
// C# GetMainGameViewTargetSize path). The per-frame pump converges the forced zone to
// this so the compositor canvas == render viewport pixel-exact (Phase 1, #727 follow-up).
// Written by dxr_prov_set_panel_px / dxr_prov_set_panel_rect, read by
// dxr_prov_converge_gameview_zone. x/y = the pane's SCREEN position (zone-glue
// arrangement, #740/#742: the weave window is born at the MONITOR origin covering the
// panel and never moves; the ZONE rect carries the pane's true screen offset — the
// desktop-avatar-proven contract for placing woven content at a screen sub-rect).
// INT32_MIN = position not published (legacy window-glue arrangement, zone at 0,0).
static int s_gv_panel_w = 0, s_gv_panel_h = 0;
static int s_gv_panel_x = INT32_MIN, s_gv_panel_y = INT32_MIN;

// The APP-AUTHORED 3D zone, kept separate from the live zone (s_ps.zone_*). Recorded
// ONLY by the app-facing dxr_prov_set_3d_zone_rect(); the texture-mode forced zone and
// the GameView converge write the live zone through ps_apply_3d_zone_rect() and never
// touch this. Without the split, converge fed its own output back through the app
// entry point, so after one converge the app's original rect was gone and converge
// could no longer tell "app wants a sub-window band" from "provider default full
// window" — it paired the app's OFFSET with the pane's EXTENT and produced a zone that
// overran the window bottom (desktop-avatar: (0,284) 1728x576 -> (0,284) 1728x860 in an
// 860-tall pane). Keep this authoritative and derive the live zone from it.
static int s_app_zone_x = 0, s_app_zone_y = 0, s_app_zone_w = 0, s_app_zone_h = 0;
static int s_app_zone_valid = 0;

// Same treatment for the other APP-AUTHORED, "set once before the session starts"
// requests that used to live only in s_ps and so were lost on every session restart
// (dock<->undock): the transparent-background opt-in came back OPAQUE, and multi-zone
// apps lost every extra zone. These mirrors are file statics — they survive the memset —
// and are re-applied at session start next to the primary zone.
static int s_app_transparent_requested = 0;
// The app's own name for xrCreateInstance (dxr_prov_set_app_name, #525). Empty means the
// fixed provider name. A file static too, so a session restart sends the same name.
static char s_app_name[XR_MAX_APPLICATION_NAME_SIZE] = {0};
// Extra zones mirror the app's SETTINGS only (which zone, where), never a whole
// ProviderExtraZone: its swapchain, bridges and swapchain_created belong to the session
// that created them. A zone set while a session ran used to carry them into the next
// session (dock <-> undock, Stop/Play), which then skipped creating its own and used a
// destroyed XrSwapchain and already-released bridges.
typedef struct AppExtraZone {
	int      valid;
	uint32_t zone_id;
	int32_t  rect_x, rect_y, rect_w, rect_h;
} AppExtraZone;
static AppExtraZone s_app_extra_zones[PS_MAX_ZONES - 1];
static uint32_t s_app_extra_zone_count = 0;
// Per-zone cosmetic edge feather radius (unity#238, runtime#800 spec v3):
// [0] = primary zone, [1..] = extra zones. APP-side state (not in s_ps, so it
// survives the session-stop memset like s_app_extra_zones); read at submit,
// where >0 chains XrDisplayZoneFeatherDXR on the zone. 0 = hard (default).
static float s_app_zone_feather[PS_MAX_ZONES] = {};
// GameView mirror (Task (a)): the woven shared texture opened on UNITY'S device so
// the display-provider can wrap it via CreateTexture and mirror-blit it into the
// editor Game window. Opened lazily on first request (graphics thread, session ready).
#ifdef _WIN32
static ID3D11Texture2D *s_probe_tex_unity = NULL;
static ID3D12Resource  *s_probe_tex12_unity = NULL; // D3D12 Unity-device view of the woven shared tex
// (#480) TYPELESS Unity-device copy of the woven texture, for the one case where Unity must
// sample it through an _SRGB view (see dxr_prov_get_woven_mirror_texture). NULL otherwise.
static ID3D11Texture2D *s_probe_mirror11 = NULL;
static ID3D12Resource  *s_probe_mirror12 = NULL;
static int              s_probe_mirror_failed = 0; // allocation failed once: stay on the plain path
#endif
static uint32_t         s_probe_woven_w = 0, s_probe_woven_h = 0;

// Editor GameView weave-to-texture is the DEFAULT (v2.8.0+): C# passes the enable via
// dxr_prov_set_texture_mode BEFORE session start — 1 in editor Play Mode (unless
// DISPLAYXR_PROV_EXTERNAL_WINDOW=1 opts out), 0 in a built player. C# is the single source
// of truth for "am I the editor", so a player structurally can NEVER bind texture mode
// (it never calls the setter with 1). The DISPLAYXR_PROV_TEXTURE_PROBE env var remains a
// standalone-diagnostic fallback (forces texture mode on if the setter was never called)
// and SEPARATELY arms the .bmp readback (s_probe_readback).
static int s_texture_mode_forced = -1; // -1 unset (fall back to env), 0 off, 1 on
static int ps_texture_mode(void)
{
	if (s_texture_mode_forced >= 0) return s_texture_mode_forced;
	const char *e = getenv("DISPLAYXR_PROV_TEXTURE_PROBE");
	return (e && *e && *e != '0') ? 1 : 0;
}
void dxr_prov_set_texture_mode(int enable)
{
	s_texture_mode_forced = enable ? 1 : 0;
	ps_log("[DisplayXR-PROV] texture mode set: %s\n",
	       enable ? "ON (editor GameView weave)" : "off (external window)");
}
int dxr_prov_texture_mode_active(void) { return ps_texture_mode(); }

// Bind mode within the editor GameView feature (#740 hybrid): the feature (s_probe_enabled)
// binds in TEXTURE mode when DOCKED (weave into a shared texture → mirror-blit into the
// Game tab; the SR weaver resolves Unity's container which Unity presents → snap rides
// Unity's present; the DP phase_off cancels the container→pane offset) and in PRESENT
// mode when UNDOCKED (the Game view is its own floating top-level → runtime presents the
// woven stereo into our dedicated top-level window over it: GA_ROOT==self, correct anchor +
// snap, zero correction, no mirror seam). Set from C# via dxr_prov_set_present_mode BEFORE
// session start (dock-state-driven); env DISPLAYXR_PROV_PRESENT_MODE forces it for testing.
static int s_bind_present_override = -1; // -1 unset, 0 texture, 1 present
static int ps_bind_present(void)
{
	if (s_bind_present_override >= 0) return s_bind_present_override;
	const char *e = getenv("DISPLAYXR_PROV_PRESENT_MODE");
	return (e && *e && *e != '0') ? 1 : 0;
}
void dxr_prov_set_present_mode(int enable)
{
	s_bind_present_override = enable ? 1 : 0;
	ps_log("[DisplayXR-PROV] bind mode set: %s\n", enable ? "PRESENT (undocked)" : "TEXTURE (docked)");
}
int dxr_prov_get_present_mode(void) { return ps_bind_present(); }

// (#740 stereo unswap) The docked texture path weaves the two views in the OPPOSITE order
// vs maximized/floating — an exact ~half-lens-pitch swap that is invariant to all window
// geometry (measured: three docked in-container-X of 573/393/253 give identical interlace
// phase; only the maximized STATE differs, by ~half a period). Root cause is runtime/SDK-
// side (the maximized weave path), tracked on #740. As a STEREO-ONLY stopgap the plugin can
// submit the two views into the opposite swapchain slots, which for a 2-view interlace
// exactly cancels a view-order flip (== a half-pitch phase shift; the two are identical
// output for N=2). Does NOT generalise to N>2 (quilt) — that needs the runtime phase fix.
// Set from C# per (re)start based on dock state (docked-non-maximized => swap); env
// DISPLAYXR_PROV_VIEW_SWAP forces it for testing. Survives session stop — re-set per start.
static int s_view_swap_override = -1; // -1 unset, 0 off, 1 swap
int dxr_prov_view_swap(void)
{
	if (s_view_swap_override >= 0) return s_view_swap_override;
	const char *e = getenv("DISPLAYXR_PROV_VIEW_SWAP");
	return (e && *e && *e != '0') ? 1 : 0;
}
void dxr_prov_set_view_swap(int enable)
{
	s_view_swap_override = enable < 0 ? -1 : (enable ? 1 : 0);
	ps_log("[DisplayXR-PROV] view swap: %s\n", enable > 0 ? "ON (docked stereo unswap)" : "off");
}

// Readback path: DISPLAYXR_PROV_TEXTURE_PROBE may carry a literal path (any value
// other than "1"); otherwise default under %TEMP%.
// (macOS: the readback / shared-texture / woven-mirror helpers below are Windows/D3D-only —
// guarded out; dxr_prov_get_woven_unity_texture keeps a NULL macOS stub after #endif.)
#ifdef _WIN32
static void ps_probe_path(char *out, size_t n)
{
	const char *e = getenv("DISPLAYXR_PROV_TEXTURE_PROBE");
	if (e && *e && strcmp(e, "1") != 0) { _snprintf_s(out, n, _TRUNCATE, "%s", e); return; }
	const char *tmp = getenv("TEMP"); if (!tmp || !*tmp) tmp = ".";
	_snprintf_s(out, n, _TRUNCATE, "%s\\displayxr_prov_texture_readback.bmp", tmp);
}

// Minimal uncompressed 24-bit BMP (bottom-up, BGR). src is B8G8R8A8_UNORM.
static void ps_write_bmp_bgra(const char *path, uint32_t w, uint32_t h,
                              const uint8_t *src, size_t rowPitch)
{
	if (!path || !*path || !src || w == 0 || h == 0) return;
	const uint32_t rowBytes = w * 3;
	const uint32_t pad = (4 - (rowBytes & 3)) & 3;
	const uint32_t stride = rowBytes + pad;
	const uint32_t imgSize = stride * h;
	const uint32_t fileSize = 54 + imgSize;
	uint8_t hdr[54] = {0};
	hdr[0] = 'B'; hdr[1] = 'M';
	hdr[2] = (uint8_t)fileSize; hdr[3] = (uint8_t)(fileSize >> 8);
	hdr[4] = (uint8_t)(fileSize >> 16); hdr[5] = (uint8_t)(fileSize >> 24);
	hdr[10] = 54;                          // pixel-data offset
	hdr[14] = 40;                          // DIB header size
	hdr[18] = (uint8_t)w; hdr[19] = (uint8_t)(w >> 8);
	hdr[20] = (uint8_t)(w >> 16); hdr[21] = (uint8_t)(w >> 24);
	hdr[22] = (uint8_t)h; hdr[23] = (uint8_t)(h >> 8);
	hdr[24] = (uint8_t)(h >> 16); hdr[25] = (uint8_t)(h >> 24);
	hdr[26] = 1;                           // planes
	hdr[28] = 24;                          // bpp
	hdr[34] = (uint8_t)imgSize; hdr[35] = (uint8_t)(imgSize >> 8);
	hdr[36] = (uint8_t)(imgSize >> 16); hdr[37] = (uint8_t)(imgSize >> 24);
	FILE *f = NULL; fopen_s(&f, path, "wb");
	if (!f) { ps_log("[DisplayXR-PROV] PROBE: fopen failed for %s\n", path); return; }
	fwrite(hdr, 1, 54, f);
	uint8_t *row = (uint8_t *)malloc(stride);
	if (row) {
		memset(row, 0, stride);
		for (int32_t y = (int32_t)h - 1; y >= 0; y--) {     // bottom-up
			const uint8_t *s = src + (size_t)y * rowPitch;  // B,G,R,A
			for (uint32_t x = 0; x < w; x++) {
				row[x * 3 + 0] = s[x * 4 + 0]; // B
				row[x * 3 + 1] = s[x * 4 + 1]; // G
				row[x * 3 + 2] = s[x * 4 + 2]; // R
			}
			fwrite(row, 1, stride, f);
		}
		free(row);
	}
	fclose(f);
	ps_log("[DisplayXR-PROV] PROBE: wrote readback %ux%u -> %s\n", w, h, path);
}

// Create a shared D3D11 texture (legacy MISC_SHARED → GetSharedHandle). Returns
// the share HANDLE, or NULL. Stores the texture in s_probe_tex11.
static HANDLE ps_probe_create_tex_d3d11(ID3D11Device *dev, uint32_t w, uint32_t h)
{
	if (!dev || w == 0 || h == 0) return NULL;
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
	td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
	HRESULT hr = dev->CreateTexture2D(&td, NULL, &s_probe_tex11);
	if (FAILED(hr) || !s_probe_tex11) {
		ps_log("[DisplayXR-PROV] PROBE: D3D11 CreateTexture2D failed 0x%08X\n", hr);
		return NULL;
	}
	IDXGIResource *dxgi = NULL;
	hr = s_probe_tex11->QueryInterface(__uuidof(IDXGIResource), (void **)&dxgi);
	if (FAILED(hr) || !dxgi) {
		ps_log("[DisplayXR-PROV] PROBE: QI IDXGIResource failed 0x%08X\n", hr);
		return NULL;
	}
	HANDLE sh = NULL;
	hr = dxgi->GetSharedHandle(&sh);
	dxgi->Release();
	if (FAILED(hr) || !sh) {
		ps_log("[DisplayXR-PROV] PROBE: GetSharedHandle failed 0x%08X\n", hr);
		return NULL;
	}
	ps_log("[DisplayXR-PROV] PROBE: D3D11 shared texture %ux%u handle=%p\n", w, h, sh);
	return sh;
}

// Create a shared D3D12 texture (HEAP_FLAG_SHARED → CreateSharedHandle NT handle).
static HANDLE ps_probe_create_tex_d3d12(ID3D12Device *dev, uint32_t w, uint32_t h)
{
	if (!dev || w == 0 || h == 0) return NULL;
	D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC rd = {};
	rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
	rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	rd.SampleDesc.Count = 1;
	rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd,
	        D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource), (void **)&s_probe_tex12);
	if (FAILED(hr) || !s_probe_tex12) {
		ps_log("[DisplayXR-PROV] PROBE: D3D12 CreateCommittedResource failed 0x%08X\n", hr);
		return NULL;
	}
	HANDLE sh = NULL;
	hr = dev->CreateSharedHandle(s_probe_tex12, NULL, GENERIC_ALL, NULL, &sh);
	if (FAILED(hr) || !sh) {
		ps_log("[DisplayXR-PROV] PROBE: D3D12 CreateSharedHandle failed 0x%08X\n", hr);
		return NULL;
	}
	ps_log("[DisplayXR-PROV] PROBE: D3D12 shared texture %ux%u handle=%p\n", w, h, sh);
	return sh;
}

// D3D11 readback: CopyResource shared→staging, Map, dump. The runtime weaves on
// the SAME device/immediate context we use here, so a CopyResource after
// xrEndFrame is naturally ordered (coherent).
static void ps_probe_dump_d3d11(ID3D11Device *dev, ID3D11DeviceContext *ctx,
                                ID3D11Texture2D *tex, const char *path)
{
	if (!dev || !ctx || !tex) return;
	D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d);
	D3D11_TEXTURE2D_DESC sd = d;
	sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0;
	sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
	ID3D11Texture2D *staging = NULL;
	if (FAILED(dev->CreateTexture2D(&sd, NULL, &staging)) || !staging) {
		ps_log("[DisplayXR-PROV] PROBE: D3D11 staging create failed\n"); return;
	}
	ctx->CopyResource(staging, tex);
	ctx->Flush();
	D3D11_MAPPED_SUBRESOURCE m = {};
	if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
		ps_write_bmp_bgra(path, d.Width, d.Height, (const uint8_t *)m.pData, m.RowPitch);
		ctx->Unmap(staging, 0);
	} else {
		ps_log("[DisplayXR-PROV] PROBE: D3D11 Map failed\n");
	}
	staging->Release();
}

// D3D12 readback: copy shared tex → READBACK buffer on the own queue, wait, map,
// dump. Best-effort — there is no shared fence with the runtime's compositor
// queue here, so a torn frame is possible; the static-ish scene keeps it legible.
static void ps_probe_dump_d3d12(const char *path)
{
	if (!s_probe_tex12 || !s_ps.own_device || !s_ps.own_queue ||
	    !s_ps.own_cmd_alloc || !s_ps.own_cmd_list || !s_ps.own_fence) return;
	D3D12_RESOURCE_DESC rd = s_probe_tex12->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {}; UINT rows = 0; UINT64 rowBytes = 0, total = 0;
	s_ps.own_device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &rowBytes, &total);
	D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC bd = {};
	bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
	bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
	bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ID3D12Resource *rb = NULL;
	if (FAILED(s_ps.own_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
	        D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&rb)) || !rb) {
		ps_log("[DisplayXR-PROV] PROBE: D3D12 readback buffer create failed\n"); return;
	}
	s_ps.own_cmd_alloc->Reset();
	s_ps.own_cmd_list->Reset(s_ps.own_cmd_alloc, NULL);
	D3D12_RESOURCE_BARRIER b = {};
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = s_probe_tex12; b.Transition.Subresource = 0;
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
	b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
	s_ps.own_cmd_list->ResourceBarrier(1, &b);
	D3D12_TEXTURE_COPY_LOCATION dl = {};
	dl.pResource = rb; dl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dl.PlacedFootprint = fp;
	D3D12_TEXTURE_COPY_LOCATION sl = {};
	sl.pResource = s_probe_tex12; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
	s_ps.own_cmd_list->CopyTextureRegion(&dl, 0, 0, 0, &sl, NULL);
	D3D12_RESOURCE_BARRIER b2 = b;
	b2.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
	b2.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
	s_ps.own_cmd_list->ResourceBarrier(1, &b2);
	s_ps.own_cmd_list->Close();
	ID3D12CommandList *lists[] = { s_ps.own_cmd_list };
	s_ps.own_queue->ExecuteCommandLists(1, lists);
	s_ps.own_fence_value++;
	s_ps.own_queue->Signal(s_ps.own_fence, s_ps.own_fence_value);
	if (s_ps.own_fence->GetCompletedValue() < s_ps.own_fence_value) {
		s_ps.own_fence->SetEventOnCompletion(s_ps.own_fence_value, s_ps.own_fence_event);
		WaitForSingleObject(s_ps.own_fence_event, INFINITE);
	}
	void *p = NULL; D3D12_RANGE range = {0, (SIZE_T)total};
	if (SUCCEEDED(rb->Map(0, &range, &p)) && p) {
		ps_write_bmp_bgra(path, (uint32_t)rd.Width, (uint32_t)rd.Height,
		                  (const uint8_t *)p, fp.Footprint.RowPitch);
		rb->Unmap(0, NULL);
	} else {
		ps_log("[DisplayXR-PROV] PROBE: D3D12 readback Map failed\n");
	}
	rb->Release();
}

// GameView mirror (Task (a)): hand the display-provider the Unity-device view of the
// woven shared texture. Opened lazily here (called from the graphics thread once the
// session is up, so unity_d3d11_device is valid). The runtime writes the same
// underlying resource on the own device via sharedTextureHandle; legacy MISC_SHARED
// lets both devices open it (same adapter). NULL when the probe/texture mode is off.
void *dxr_prov_get_woven_unity_texture(uint32_t *w, uint32_t *h)
{
	if (s_probe_enabled && s_probe_handle && !s_probe_tex_unity && s_ps.unity_d3d11_device) {
		HRESULT hr = s_ps.unity_d3d11_device->OpenSharedResource(
		        s_probe_handle, __uuidof(ID3D11Texture2D), (void **)&s_probe_tex_unity);
		if (FAILED(hr) || !s_probe_tex_unity) {
			s_probe_tex_unity = NULL;
			ps_log("[DisplayXR-PROV] PROBE: OpenSharedResource(woven, Unity dev) failed 0x%08X\n", hr);
		} else {
			ps_log("[DisplayXR-PROV] PROBE: woven texture opened on Unity device for GameView mirror\n");
		}
	}
	// D3D12: open the NT-shared handle on Unity's ID3D12Device (mirrors the per-eye
	// bridge's OpenSharedHandle in ps_alloc_shared_bridge). On the D3D12 path
	// unity_d3d11_device is NULL (only unity_device is set), so the D3D11 branch above
	// is skipped. Unity accepts an ID3D12Resource* in desc.color.nativePtr on a D3D12
	// device — create_woven_mirror_texture_if_ready wraps whatever we return here.
	if (s_probe_enabled && s_probe_handle && !s_probe_tex12_unity &&
	    s_ps.graphics_api == DXR_GFX_D3D12 && s_ps.unity_device) {
		HRESULT hr = s_ps.unity_device->OpenSharedHandle(
		        s_probe_handle, __uuidof(ID3D12Resource), (void **)&s_probe_tex12_unity);
		if (FAILED(hr) || !s_probe_tex12_unity) {
			s_probe_tex12_unity = NULL;
			ps_log("[DisplayXR-PROV] PROBE: OpenSharedHandle(woven, Unity D3D12 dev) failed 0x%08X\n", hr);
		} else {
			ps_log("[DisplayXR-PROV] PROBE: woven texture opened on Unity D3D12 device for GameView mirror\n");
		}
	}
	if (w) *w = s_probe_woven_w;
	if (h) *h = s_probe_woven_h;
	return s_probe_tex_unity ? (void *)s_probe_tex_unity : (void *)s_probe_tex12_unity;
}

// (#480) The texture Unity's OWN mirror blit (blitParams) samples, and whether to declare
// it sRGB.
//
// The woven texture is B8G8R8A8_UNORM and - on a format-honest runtime - holds ENCODED
// bytes. In a Linear project Unity's blit encodes on store, so it must sample through a
// decoding (_SRGB) view. A fully-typed UNORM texture cannot carry one (D3D11 refuses the
// view outright; D3D12 allows it only under the relaxed casting rules of recent drivers),
// and the woven texture itself has to stay typed: the runtime builds its render-target
// view from the texture's own format, and a legacy shared handle cannot be TYPELESS. So
// Unity is given a B8G8R8A8_TYPELESS texture on its own device instead, refreshed from the
// woven one by a raw copy each frame (same family: a bit reinterpretation, no conversion).
//
// Every other case (Gamma project, passthrough runtime, opt-out, allocation failure)
// returns the woven texture itself with *srgb = 0 - byte-identical to before.
void *dxr_prov_get_woven_mirror_texture(uint32_t *w, uint32_t *h, int *srgb)
{
	if (srgb) *srgb = 0;
	void *woven = dxr_prov_get_woven_unity_texture(w, h);
	if (!woven || !dxr_prov_woven_mirror_wants_srgb() || s_probe_mirror_failed) return woven;
	if (s_probe_tex_unity && s_ps.unity_d3d11_device) {
		if (!s_probe_mirror11) {
			D3D11_TEXTURE2D_DESC td = {};
			s_probe_tex_unity->GetDesc(&td);
			const DXGI_FORMAT woven_fmt = td.Format;
			td.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
			td.MiscFlags = 0; // plain Unity-device texture: nothing else opens it
			td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			HRESULT hr = (woven_fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
			                 ? s_ps.unity_d3d11_device->CreateTexture2D(&td, NULL, &s_probe_mirror11)
			                 : E_INVALIDARG;
			if (FAILED(hr) || !s_probe_mirror11) {
				s_probe_mirror11 = NULL; s_probe_mirror_failed = 1;
				ps_log("[DisplayXR-PROV] mirror colour: D3D11 TYPELESS mirror copy unavailable "
				       "(woven format %d, hr=0x%08lX) - plain declaration kept, a Linear project's "
				       "docked Game view stays washed out (#480)\n", (int)woven_fmt, hr);
				return woven;
			}
		}
		if (srgb) *srgb = 1;
		return s_probe_mirror11;
	}
	if (s_probe_tex12_unity && s_ps.unity_device) {
		if (!s_probe_mirror12) {
			D3D12_RESOURCE_DESC rd = s_probe_tex12_unity->GetDesc();
			const DXGI_FORMAT woven_fmt = rd.Format;
			rd.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
			rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
			D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
			HRESULT hr = (woven_fmt == DXGI_FORMAT_B8G8R8A8_UNORM)
			                 ? s_ps.unity_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
			                       D3D12_RESOURCE_STATE_COMMON, NULL, __uuidof(ID3D12Resource),
			                       (void **)&s_probe_mirror12)
			                 : E_INVALIDARG;
			if (FAILED(hr) || !s_probe_mirror12) {
				s_probe_mirror12 = NULL; s_probe_mirror_failed = 1;
				ps_log("[DisplayXR-PROV] mirror colour: D3D12 TYPELESS mirror copy unavailable "
				       "(woven format %d, hr=0x%08lX) - plain declaration kept, a Linear project's "
				       "docked Game view stays washed out unless the native blit runs (#480)\n",
				       (int)woven_fmt, hr);
				return woven;
			}
		}
		if (srgb) *srgb = 1;
		return s_probe_mirror12;
	}
	return woven;
}

// (#480) D3D12: the copy pair for the display provider, which owns the Unity command-list
// plumbing. Both NULL unless the TYPELESS mirror copy is in use.
void dxr_prov_get_woven_mirror_copy_d3d12(void **dst, void **src)
{
	const int on = (s_probe_mirror12 != NULL && s_probe_tex12_unity != NULL);
	if (dst) *dst = on ? (void *)s_probe_mirror12 : NULL;
	if (src) *src = on ? (void *)s_probe_tex12_unity : NULL;
}

// (#480) The woven texture's DXGI format as Unity's device sees it (0 = none), for the
// one-shot mirror colour log line.
int dxr_prov_get_woven_dxgi_format(void)
{
	if (s_probe_tex_unity) { D3D11_TEXTURE2D_DESC td = {}; s_probe_tex_unity->GetDesc(&td); return (int)td.Format; }
	if (s_probe_tex12_unity) return (int)s_probe_tex12_unity->GetDesc().Format;
	return 0;
}

// (#480) D3D11: refresh the TYPELESS mirror copy from the woven texture on Unity's immediate
// context. Graphics thread, after xrEndFrame (this frame's weave is submitted). A raw
// CopyResource within one typeless family - the encoded bytes are not converted.
static void ps_probe_refresh_mirror_d3d11(void)
{
	if (!s_probe_mirror11 || !s_probe_tex_unity || !s_ps.unity_d3d11_context) return;
	// Texture mode never presents, so nothing else guarantees the runtime's weave has left
	// the own context's command buffer: flush it so the copy reads this frame, not the last.
	if (s_ps.own_d3d11_context) s_ps.own_d3d11_context->Flush();
	s_ps.unity_d3d11_context->CopyResource(s_probe_mirror11, s_probe_tex_unity);
}

// (#485) D3D11: the same flush, for the display provider's calibration-marker stamp, which
// reads the woven texture on Unity's context right after xrEndFrame exactly as the copy
// above does. No-op when there is no own context (a built player's zero-copy session).
void dxr_prov_flush_own_d3d11(void)
{
	if (s_ps.own_d3d11_context) s_ps.own_d3d11_context->Flush();
}
#else  // !_WIN32 — macOS: the weave-to-texture probe/mirror is Windows/D3D-only.
void dxr_prov_flush_own_d3d11(void) {}
void *dxr_prov_get_woven_unity_texture(uint32_t *w, uint32_t *h)
{
	if (w) *w = 0;
	if (h) *h = 0;
	return NULL;
}
void *dxr_prov_get_woven_mirror_texture(uint32_t *w, uint32_t *h, int *srgb)
{
	if (w) *w = 0;
	if (h) *h = 0;
	if (srgb) *srgb = 0;
	return NULL;
}
void dxr_prov_get_woven_mirror_copy_d3d12(void **dst, void **src)
{
	if (dst) *dst = NULL;
	if (src) *src = NULL;
}
int dxr_prov_get_woven_dxgi_format(void) { return 0; }
#endif // _WIN32

// The woven content occupies the canvas sub-rect of the shared texture; report it
// (+ full texture dims) so the mirror blit can normalize srcRect. The canvas tracks the
// LIVE window client (the runtime re-weaves into ps_window_size each frame via the size
// reconcile), so read it live here — NOT the frozen forced-zone dims cached in
// s_ps.zone_w/h at session start. When the window is glued to the Game view rect and
// then resized, the stale cached value would over-report the canvas → the mirror samples
// past the woven content into black (right/bottom truncation, Task (a) glue).
void dxr_prov_get_woven_canvas(int32_t *x, int32_t *y, int32_t *cw, int32_t *ch,
                               uint32_t *texw, uint32_t *texh)
{
	// The runtime composites the WHOLE PANE into the shared texture at the pane rect:
	// woven 3D inside the zone(s), plus the Local2D 2D bands outside them (the zone
	// wish mask + Local2D composite both run over the full pane region). So the mirror
	// srcRect is the PANE, not the zone.
	//
	// Using the zone here was only ever correct while the zone was forced to the full
	// pane. Once an app authors a sub-window zone (desktop-avatar: a 576-tall 3D band
	// with a 2D band above it), sampling the zone and stretching it over the Game view
	// (destRect is the whole RT) magnifies the band — which breaks the lenticular
	// interlace and hides the 2D bands entirely.
	int32_t rx = 0, ry = 0;
	int32_t rw = 0, rh = 0;
	if (s_probe_enabled && s_gv_panel_w > 0 && s_gv_panel_h > 0) {
		// Zone-glue publishes the pane's screen position; legacy window-glue doesn't
		// (the weave window origin carries it) → pane sits at the texture top-left.
		rx = (s_gv_panel_x != INT32_MIN) ? s_gv_panel_x : 0;
		ry = (s_gv_panel_y != INT32_MIN) ? s_gv_panel_y : 0;
		rw = s_gv_panel_w; rh = s_gv_panel_h;
	} else if (s_ps.zone_valid && s_ps.zone_w > 0 && s_ps.zone_h > 0) {
		rx = s_ps.zone_x; ry = s_ps.zone_y;
		rw = s_ps.zone_w; rh = s_ps.zone_h;
	}
	if (rw <= 0 || rh <= 0) {
		uint32_t ww = 0, wh = 0; ps_window_size(&ww, &wh);
		rw = ww ? (int32_t)ww : (int32_t)s_probe_woven_w;
		rh = wh ? (int32_t)wh : (int32_t)s_probe_woven_h;
	}
	if (x)  *x  = rx;
	if (y)  *y  = ry;
	if (cw) *cw = rw;
	if (ch) *ch = rh;
	if (texw) *texw = s_probe_woven_w;
	if (texh) *texh = s_probe_woven_h;
}

// Release probe resources (called from dxr_prov_session_stop and defensively at start).
#ifdef _WIN32
static void ps_probe_cleanup(void)
{
	if (s_probe_mirror11) { s_probe_mirror11->Release(); s_probe_mirror11 = NULL; } // (#480)
	if (s_probe_mirror12) { s_probe_mirror12->Release(); s_probe_mirror12 = NULL; }
	s_probe_mirror_failed = 0;
	if (s_probe_tex_unity) { s_probe_tex_unity->Release(); s_probe_tex_unity = NULL; }
	// D3D12 Unity-device view: Release only — the NT handle it was opened from
	// (s_probe_handle) is CloseHandle'd once in the s_probe_tex12 block below.
	if (s_probe_tex12_unity) { s_probe_tex12_unity->Release(); s_probe_tex12_unity = NULL; }
	s_probe_woven_w = 0; s_probe_woven_h = 0;
	if (s_probe_tex11) { s_probe_tex11->Release(); s_probe_tex11 = NULL; }
	if (s_probe_tex12) {
		s_probe_tex12->Release(); s_probe_tex12 = NULL;
		if (s_probe_handle) { CloseHandle(s_probe_handle); } // D3D12 CreateSharedHandle → NT handle
	}
	// D3D11 MISC_SHARED GetSharedHandle is owned by the resource — do NOT CloseHandle.
	s_probe_handle = NULL;
	s_probe_frames = 0;
	s_probe_dumped = 0;
}
#else
static void ps_probe_cleanup(void) {}  // macOS: the weave-to-texture probe is Windows-only
#endif // _WIN32

// ============================================================================
// The event poll, shared with desktop-capture waiters
// ============================================================================
//
// Every xrPollEvent caller holds s_poll_mx: the regular poller (dxr_prov_poll_events:
// the graphics thread on Windows/Linux, the main thread on macOS) and a thread
// blocked on a desktop capture (dxr_prov_desktop_capture_wait -> ps_pump_for_waiter).
// That thread may be Unity's main thread, and while it blocks the regular poll does
// not run: the graphics thread polls from GfxPopulateNextFrameDesc, which the render
// thread runs only for a frame the main thread has submitted. So the waiter polls the
// runtime's queue itself. Desktop-control events go to the desktop module as always;
// every other event is kept here, in order, and the regular poller dispatches it
// before it polls anew, so session-state, mode and MCP events are still handled on
// the thread that always handled them, and no later than they would have been.
//
// The runtime's xrPollEvent may be called from any thread (it serialises its queue
// and session list itself) except on macOS, where it pumps AppKit: main thread only.
static std::mutex s_poll_mx;
static PFN_xrPollEvent s_pump_poll = nullptr;         // s_poll_mx; non-NULL while a session runs
static XrInstance s_pump_instance = XR_NULL_HANDLE;   // s_poll_mx
static std::deque<XrEventDataBuffer> s_poll_deferred; // s_poll_mx
// What a waiter may hold back (4 KB each). When full it stops polling: the rest stay
// in the runtime's queue for the regular poller.
#define PS_MAX_DEFERRED_EVENTS 64

// On at session start, off before anything is torn down (the pump never polls an
// instance that is being destroyed: it holds s_poll_mx for its whole poll).
static void ps_pump_enable(int on)
{
	std::lock_guard<std::mutex> lk(s_poll_mx);
	s_pump_poll = on ? s_ps.pfn_poll_event : nullptr;
	s_pump_instance = on ? s_ps.instance : XR_NULL_HANDLE;
	s_poll_deferred.clear();
}

// DxrDesktopPumpFn: never blocks.
static int ps_pump_for_waiter(void)
{
#ifdef __APPLE__
	// A worker thread waits for the main thread's own poll (LateUpdate) instead, so a
	// main thread blocked joining it leaves it to wait out its whole timeout.
	if (!pthread_main_np()) return 0;
#endif
	std::unique_lock<std::mutex> lk(s_poll_mx, std::try_to_lock);
	if (!lk.owns_lock() || !s_pump_poll) return 0; // someone else is polling: they route it
	int n = 0;
	while (s_poll_deferred.size() < PS_MAX_DEFERRED_EVENTS) {
		XrEventDataBuffer ev = {XR_TYPE_EVENT_DATA_BUFFER};
		if (s_pump_poll(s_pump_instance, &ev) != XR_SUCCESS) break;
		n++;
		if (dxr_desktop_handle_event(&ev)) continue;
		s_poll_deferred.push_back(ev);
	}
	return n;
}

#if !defined(__ANDROID__)
enum PsRuntimeLoad {
	PS_RT_OK,
	PS_RT_FAILED,  // no manifest, or its library is missing, does not load or has no entry point
	PS_RT_REFUSED, // the library loaded and refused the loader handshake
};

// Load the active runtime's library and get its xrGetInstanceProcAddr. Shared by the
// session start and dxr_prov_probe_runtime (#529), so both ask the same runtime the same
// way. Touches no session state. The library is never unloaded (see session_stop).
static PsRuntimeLoad ps_load_runtime(const char *json_path, void **out_lib, PFN_xrGetInstanceProcAddr *out_gipa)
{
	char *json = ps_resolve_runtime_json(json_path);
	if (!json) { ps_log("[DisplayXR-PROV] No runtime JSON (set XR_RUNTIME_JSON)\n"); return PS_RT_FAILED; }
	char *lib_rel = ps_parse_library_path(json);
	if (!lib_rel) { ps_log("[DisplayXR-PROV] library_path not found in %s\n", json); free(json); return PS_RT_FAILED; }
	char *lib_abs = ps_resolve_library_path(json, lib_rel);
	ps_log("[DisplayXR-PROV] runtime: %s\n", lib_abs);

#ifdef _WIN32
	HMODULE hmod = LoadLibraryExA(lib_abs, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	free(json); free(lib_rel); free(lib_abs);
	if (!hmod) { ps_log("[DisplayXR-PROV] LoadLibrary failed: %lu\n", GetLastError()); return PS_RT_FAILED; }
	*out_lib = hmod;

	PFN_xrNegotiateLoaderRuntimeInterface negotiate =
	    (PFN_xrNegotiateLoaderRuntimeInterface)GetProcAddress(hmod, "xrNegotiateLoaderRuntimeInterface");
	if (!negotiate) { ps_log("[DisplayXR-PROV] negotiate symbol missing\n"); return PS_RT_FAILED; }
#else
	// dlopen mirror of the LoadLibraryExA path (lifted from the SA-era
	// displayxr_standalone.cpp). RTLD_LOCAL keeps the runtime's symbols out of the
	// global namespace; like Windows we never dlclose (in-process runtime threads).
	void *hmod = dlopen(lib_abs, RTLD_LOCAL | RTLD_LAZY);
	free(json); free(lib_rel);
	if (!hmod) {
		ps_log("[DisplayXR-PROV] dlopen failed: %s (%s)\n", lib_abs, dlerror());
		free(lib_abs);
		return PS_RT_FAILED;
	}
	free(lib_abs);
	*out_lib = hmod;

	PFN_xrNegotiateLoaderRuntimeInterface negotiate =
	    (PFN_xrNegotiateLoaderRuntimeInterface)dlsym(hmod, "xrNegotiateLoaderRuntimeInterface");
	if (!negotiate) { ps_log("[DisplayXR-PROV] negotiate symbol missing\n"); return PS_RT_FAILED; }
#endif

	XrNegotiateLoaderInfo li = {};
	li.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
	li.structVersion = 1;
	li.structSize = sizeof(li);
	li.minInterfaceVersion = 1;
	li.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
	li.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
	// Any 1.1.x. A runtime may compare the patch too: Meta's (1.1.63) refuses a maximum
	// of 1.1.0 (#529).
	li.maxApiVersion = XR_MAKE_VERSION(1, 1, 0xfff);
	XrNegotiateRuntimeRequest rr = {};
	rr.structType = XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST;
	rr.structVersion = 1;
	rr.structSize = sizeof(rr);
	if (XR_FAILED(negotiate(&li, &rr)) || !rr.getInstanceProcAddr) {
		ps_log("[DisplayXR-PROV] negotiate failed\n");
		return PS_RT_REFUSED;
	}
	*out_gipa = rr.getInstanceProcAddr;
	return PS_RT_OK;
}

int dxr_prov_probe_runtime(void)
{
	void *lib = NULL;
	PFN_xrGetInstanceProcAddr gipa = NULL;
	switch (ps_load_runtime(NULL, &lib, &gipa)) {
	case PS_RT_OK: break;
	case PS_RT_REFUSED: return 0; // the session start would be refused the same way
	default: return -1;
	}

	PFN_xrVoidFunction fn = NULL;
	gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", &fn);
	if (!fn) return -1;
	PFN_xrEnumerateInstanceExtensionProperties enum_ext = (PFN_xrEnumerateInstanceExtensionProperties)fn;
	uint32_t count = 0;
	if (XR_FAILED(enum_ext(NULL, 0, &count, NULL))) return -1;
	if (count == 0) return 0;
	XrExtensionProperties *props = (XrExtensionProperties *)calloc(count, sizeof(XrExtensionProperties));
	if (!props) return -1;
	for (uint32_t i = 0; i < count; i++) props[i].type = XR_TYPE_EXTENSION_PROPERTIES;
	int found = -1;
	if (XR_SUCCEEDED(enum_ext(NULL, count, &count, props))) {
		found = 0;
		for (uint32_t i = 0; i < count && !found; i++)
			found = strcmp(props[i].extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0;
	}
	free(props);
	ps_log("[DisplayXR-PROV] runtime probe: %u extensions, %s %s\n", count, XR_DXR_DISPLAY_INFO_EXTENSION_NAME,
	       found == 1 ? "available" : found == 0 ? "missing" : "unknown");
	return found;
}
#else
int dxr_prov_probe_runtime(void) { return -1; } // no pre-session check on Android
#endif // !__ANDROID__

int dxr_prov_session_start(const char *runtime_json_path,
                           int backend_kind,
                           void *unity_device,
                           void *unity_queue,
                           void *overlay_hwnd)
{
	DxrGfxKind gfx = (DxrGfxKind)backend_kind;
	int is_d3d11 = (gfx == DXR_GFX_D3D11);
	int is_vk = (gfx == DXR_GFX_VULKAN);
#if defined(__linux__) && !defined(__ANDROID__)
	// Native-Wayland capture layer: the runtime's own Vulkan instances must never
	// load it (normally it was disarmed when Unity's device came up already).
	dxr_wl_capture_disarm("XR session start");
#endif
	// D3D11 sub-mode (#195): the EDITOR (dedicated-window selector, set by C# on
	// Application.isEditor / the DISPLAYXR_PROV_EDITOR_WINDOW diagnostic) uses an
	// OWN-DEVICE bridge; the built PLAYER keeps the verified zero-copy path. The
	// selector reads file-statics that survive the s_ps memset below.
	int d3d11_bridge = is_d3d11 && (dxr_prov_get_dedicated_window() ||
	                                (getenv("DISPLAYXR_PROV_EDITOR_WINDOW") != NULL));
	// Preserve the C#-chosen render mode across the reset — it is pushed by the
	// loader (dxr_prov_set_single_pass) BEFORE this start runs.
	int saved_single_pass = s_ps.single_pass;
	int saved_single_pass_set = s_ps.single_pass_set;
	int saved_transparent = s_ps.transparent_requested;
	// Zone rect may be seeded before the session starts (demo SubsystemRegistration,
	// like the hook SeedLaunchZone) so the swapchain is born zone-sized. Preserve it.
	int saved_zone_valid = s_ps.zone_valid;
	uint32_t saved_zone_id = s_ps.zone_id;
	int32_t saved_zx = s_ps.zone_x, saved_zy = s_ps.zone_y, saved_zw = s_ps.zone_w, saved_zh = s_ps.zone_h;
	// Extra-zone rects are seeded before session start too; save + restore just the
	// rect fields (the swapchain/bridge handles are session-specific → reset to 0).
	uint32_t saved_extra_count = s_ps.extra_zone_count;
	ProviderExtraZone saved_extra[PS_MAX_ZONES - 1];
	for (uint32_t i = 0; i < PS_MAX_ZONES - 1; i++) saved_extra[i] = s_ps.extra_zones[i];
	ps_free_content_mask();
	memset(&s_ps, 0, sizeof(s_ps));
	s_wsui_vk_disabled = 0; // a new session gets a fresh chance (see its declaration)
	// Texture target binding (#471): a new decision per session; the rect C# pushed
	// lives in that TU's own statics, so it survives this memset and a restart.
	dxr_tt_on_session_starting(ps_log);
	s_ps.single_pass = saved_single_pass;
	s_ps.single_pass_set = saved_single_pass_set;
	s_ps.transparent_requested = saved_transparent;
	s_ps.zone_valid = saved_zone_valid;
	s_ps.zone_id = saved_zone_id;
	s_ps.zone_x = saved_zx; s_ps.zone_y = saved_zy; s_ps.zone_w = saved_zw; s_ps.zone_h = saved_zh;
	s_ps.extra_zone_count = saved_extra_count;
	for (uint32_t i = 0; i < PS_MAX_ZONES - 1; i++) {
		s_ps.extra_zones[i].valid = saved_extra[i].valid;
		s_ps.extra_zones[i].zone_id = saved_extra[i].zone_id;
		s_ps.extra_zones[i].rect_x = saved_extra[i].rect_x;
		s_ps.extra_zones[i].rect_y = saved_extra[i].rect_y;
		s_ps.extra_zones[i].rect_w = saved_extra[i].rect_w;
		s_ps.extra_zones[i].rect_h = saved_extra[i].rect_h;
	}
	s_ps.graphics_api = gfx;
#ifdef _WIN32
	s_ps.d3d11_bridge = d3d11_bridge;
	if (is_vk) {
		// Vulkan (#247): Unity's VkInstance/VkPhysicalDevice/VkDevice/queue are captured
		// by displayxr_unity_plugin.cpp from IUnityGraphicsVulkan and pushed into the VK
		// glue by the display-provider TU before this call. Nothing D3D is touched here —
		// the session device does not exist yet (the RUNTIME creates it, below).
		s_ps.unity_device = NULL;
		s_ps.unity_queue = NULL;
	} else if (is_d3d11) {
		s_ps.unity_d3d11_device = (ID3D11Device *)unity_device; // session binds directly on this
		// The runtime's native D3D11 compositor weaves on THIS device (zero-copy). It may
		// touch the immediate context from its own present/compositor thread, so mark the
		// device multithread-protected (Unity doesn't guarantee it) to avoid a shared-context
		// deadlock, and cache the immediate context so submit_frame can Flush Unity's render
		// before the runtime reads it. (#195)
		s_ps.unity_d3d11_context = NULL;
		if (s_ps.unity_d3d11_device) {
			s_ps.unity_d3d11_device->GetImmediateContext(&s_ps.unity_d3d11_context);
			// EXPERIMENT (#195): ID3D11Multithread protection is now OPT-IN via
			// DISPLAYXR_D3D11_MT_PROTECT=1 (default OFF). With it ON we saw the editor
			// render ~77 frames then hard-deadlock (both threads idle) — isolating whether
			// the shared-context lock is the culprit vs. a deeper shared-device issue.
			if (getenv("DISPLAYXR_D3D11_MT_PROTECT")) {
				ID3D11Multithread *mt = NULL;
				if (s_ps.unity_d3d11_context &&
				    SUCCEEDED(s_ps.unity_d3d11_context->QueryInterface(__uuidof(ID3D11Multithread), (void **)&mt)) && mt) {
					BOOL was = mt->SetMultithreadProtected(TRUE);
					ps_log("[DisplayXR-PROV] D3D11 immediate context multithread-protected (was=%d)\n", (int)was);
					mt->Release();
				} else {
					ps_log("[DisplayXR-PROV] WARN: could not set ID3D11Multithread protection\n");
				}
			} else {
				ps_log("[DisplayXR-PROV] D3D11 MT-protect OFF (set DISPLAYXR_D3D11_MT_PROTECT=1 to enable)\n");
			}
		}
	} else {
		s_ps.unity_device = (ID3D12Device *)unity_device;       // for opening the bridge + shared fence
		s_ps.unity_queue  = (ID3D12CommandQueue *)unity_queue;  // signals the cross-device sync fence
	}
#elif defined(__APPLE__)
	// Metal (#204): the session queue arrives via unity_queue (a provider-created
	// MTLCommandQueue on Unity's MTLDevice); stored below as metal_queue.
	(void)d3d11_bridge;
	s_ps.metal_device = unity_device;
	s_ps.metal_queue  = unity_queue;
#else
	// Linux (#249): Vulkan only. Unity's VkInstance/VkPhysicalDevice/VkDevice/queue
	// were pushed straight into the VK glue by GfxStart
	// (dxr_pvk_set_unity_objects), so nothing lands in s_ps here.
	(void)d3d11_bridge;
	(void)unity_device;
	(void)unity_queue;
#endif
	s_ps.overlay_hwnd = overlay_hwnd;
	s_ps.ipd_factor = s_ps.parallax_factor = s_ps.perspective_factor = 1.0f;
	s_ps.fov_override = tanf(0.5f * 1.0471975512f); // tan(30°) — neutral ~60° vFOV default
	s_ps.zone_caps_ok = -1; // untried (lazy caps query on first zone frame)

#ifdef _WIN32
	// Vulkan has no Unity-device precondition here: the session device is created by
	// the runtime further down (enable2), and the Unity-side objects were pushed
	// straight into the VK glue rather than through s_ps.
	if (!is_vk && (is_d3d11 ? (s_ps.unity_d3d11_device == NULL) : (s_ps.unity_device == NULL))) {
		ps_log("[DisplayXR-PROV] start: missing Unity %s device\n", is_d3d11 ? "D3D11" : "D3D12");
		return 0;
	}
#elif defined(__APPLE__)
	if (gfx != DXR_GFX_METAL || s_ps.metal_device == NULL || s_ps.metal_queue == NULL) {
		ps_log("[DisplayXR-PROV] start: Metal backend requires a device + command queue "
		       "(gfx=%d dev=%p queue=%p) — see #204\n", (int)gfx, s_ps.metal_device, s_ps.metal_queue);
		return 0;
	}
#else
	// Linux (#249): Vulkan only, and it has no Unity-device precondition here — the
	// session device is created by the runtime further down (enable2) and the
	// Unity-side objects already went to the VK glue.
	if (gfx != DXR_GFX_VULKAN) {
		ps_log("[DisplayXR-PROV] start: Linux requires the Vulkan backend (gfx=%d) — see #249\n",
		       (int)gfx);
		return 0;
	}
#endif
	// D3D11 supports BOTH render modes (#195): SPI (URP/HDRP) renders both eyes into the
	// arraySize=2 swapchain image directly (zero-copy) or via the editor bridge; MultiPass
	// (BiRP) renders each eye into its own single-slice texture (per-eye zero-copy target
	// or editor bridge) and submit copies each into swapchain slice 0/1 — the D3D11
	// analogue of the D3D12 MultiPass bridge. No render-mode gate remains.

#if defined(__ANDROID__)
	// Android (#418 D1): no manifest file and no direct dlopen of the runtime. The
	// linked Khronos Android loader discovers the runtime APK (runtime_broker
	// provider + OpenXRRuntimeService intent) once xrInitializeLoaderKHR has the
	// JavaVM + activity; its xrGetInstanceProcAddr is the entry point from here on.
	(void)runtime_json_path;
	if (!dxr_android_loader_gipa(&s_ps.gipa)) {
		ps_log("[DisplayXR-PROV] Android: OpenXR loader init failed (no JavaVM/activity, or "
		       "xrInitializeLoaderKHR failed) — see the DisplayXR-AND lines\n");
		return 0;
	}
	ps_log("[DisplayXR-PROV] Android: runtime via the Khronos OpenXR loader (broker discovery)\n");
	// D3 (#418 P3b): ask the UI thread for the provider's SurfaceView NOW, so it has
	// the whole instance/system/device bring-up to get its Surface before
	// xrCreateSession waits for it (dxr_android_surface_binding).
	dxr_android_surface_attach();
#else
	if (ps_load_runtime(runtime_json_path, &s_ps.runtime_lib, &s_ps.gipa) != PS_RT_OK) return 0;
#endif // !__ANDROID__ (runtime manifest + negotiate)

	// --- Probe XR_DXR_view_rig before requesting it (older runtimes reject unknown) ---
#if defined(__ANDROID__)
	s_has_android_surface_binding = 0; // re-probed per session start
	s_android_surface_bound = false;
#endif
	{
		PFN_xrVoidFunction fn = NULL;
		s_ps.gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", &fn);
		if (fn) {
			PFN_xrEnumerateInstanceExtensionProperties enum_ext = (PFN_xrEnumerateInstanceExtensionProperties)fn;
			uint32_t avail = 0;
			enum_ext(NULL, 0, &avail, NULL);
			if (avail > 0) {
				XrExtensionProperties *props = (XrExtensionProperties *)calloc(avail, sizeof(XrExtensionProperties));
				for (uint32_t i = 0; i < avail; i++) props[i].type = XR_TYPE_EXTENSION_PROPERTIES;
				if (XR_SUCCEEDED(enum_ext(NULL, avail, &avail, props))) {
					for (uint32_t i = 0; i < avail; i++) {
						if (strcmp(props[i].extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0) {
							s_ps.has_view_rig = 1;
							s_ps.view_rig_version = props[i].extensionVersion ? props[i].extensionVersion : 1;
						}
						else if (strcmp(props[i].extensionName, XR_DXR_DISPLAY_ZONES_EXTENSION_NAME) == 0)
							s_ps.has_display_zones = 1;
						else if (strcmp(props[i].extensionName, XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME) == 0)
							s_ps.has_local_3d_zone = 1;
						else if (strcmp(props[i].extensionName, XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME) == 0)
							s_ps.has_atlas_capture = 1;
						else if (strcmp(props[i].extensionName, XR_DXR_MCP_TOOLS_EXTENSION_NAME) == 0)
							s_ps.has_mcp_tools = 1;
						else if (strcmp(props[i].extensionName, XR_DXR_DESKTOP_CONTROL_EXTENSION_NAME) == 0)
							s_ps.has_desktop_control = props[i].extensionVersion ? props[i].extensionVersion : 1;
						else if (strcmp(props[i].extensionName, XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME) == 0)
							s_ps.has_wayland_binding = 1;
						// The ADVERTISED version gates the optional spec-9 texture target
						// structs (#471); the extension itself is requested as before.
						else if (strcmp(props[i].extensionName, XR_DXR_WIN32_WINDOW_BINDING_EXTENSION_NAME) == 0)
							dxr_tt_on_extension_version(props[i].extensionVersion);
#if defined(__ANDROID__)
						else if (strcmp(props[i].extensionName, XR_DXR_ANDROID_SURFACE_BINDING_EXTENSION_NAME) == 0)
							s_has_android_surface_binding = (int)props[i].extensionVersion;
#endif
						else if (strcmp(props[i].extensionName, XR_DXR_DEPTH_BUDGET_EXTENSION_NAME) == 0) {
							s_ps.has_depth_budget = 1;
							// The spec VERSION, not just the name: v3 adds the content
							// mask, and chaining it at a v2 runtime would be dead weight.
							s_ps.depth_budget_version = (int)props[i].extensionVersion;
						}
						else if (strcmp(props[i].extensionName, XR_DXR_CURSOR_DEPTH_EXTENSION_NAME) == 0)
							s_ps.cursor_depth_version = props[i].extensionVersion;
						else if (strcmp(props[i].extensionName, XR_EXT_HAND_TRACKING_EXTENSION_NAME) == 0)
							s_ps.has_hand_tracking = 1;
						else if (strcmp(props[i].extensionName, DXR_INPUT_MX_INK_EXTENSION_NAME) == 0)
							s_ps.has_mx_ink = 1;
					}
				}
				free(props);
			}
		}
#if defined(__ANDROID__)
		ps_log("[DisplayXR-PROV] XR_DXR_android_surface_binding: %s (spec v%d%s)\n",
		       s_has_android_surface_binding ? "AVAILABLE" : "no (runtime hosts its own surface)",
		       s_has_android_surface_binding,
		       s_has_android_surface_binding >= 3 ? ", touch submission" : ", no touch submission");
#endif
		ps_log("[DisplayXR-PROV] display_zones: %s; local_3d_zone: %s\n",
		       s_ps.has_display_zones ? "AVAILABLE" : "no",
		       s_ps.has_local_3d_zone ? "AVAILABLE" : "no");
		ps_log("[DisplayXR-PROV] XR_DXR_view_rig: %s\n",
		       s_ps.has_view_rig ? "AVAILABLE" : "not found (no stereo)");
		ps_log("[DisplayXR-PROV] XR_DXR_atlas_capture: %s\n",
		       s_ps.has_atlas_capture ? "AVAILABLE" : "no (screenshot inert)");
		ps_log("[DisplayXR-PROV] XR_DXR_depth_budget: %s (spec v%d; content mask %s)\n",
		       s_ps.has_depth_budget ? "AVAILABLE"
		                             : "no (foreground clip stays at the display plane)",
		       s_ps.depth_budget_version,
		       s_ps.depth_budget_version >= 3 ? "supported" : "not supported, bounds rect only");
		ps_log("[DisplayXR-PROV] XR_DXR_cursor_depth: %s (spec v%u; runtime-drawn cursor %s, measured disparity %s)\n",
		       s_ps.cursor_depth_version ? "AVAILABLE" : "no (plain OS cursor)",
		       s_ps.cursor_depth_version,
		       s_ps.cursor_depth_version >= 5 ? "yes" : "no",
		       s_ps.cursor_depth_version >= 7 ? "yes" : "no");
		ps_log("[DisplayXR-PROV] %s: %s\n", DXR_INPUT_MX_INK_EXTENSION_NAME,
		       s_ps.has_mx_ink ? "advertised (stylus interaction profile)"
		                       : "no (controllers bind khr/simple_controller only)");
		ps_log("[DisplayXR-PROV] XR_EXT_hand_tracking: %s\n",
		       s_ps.has_hand_tracking ? "advertised (system support checked at xrGetSystemProperties)"
		                              : "no (XR Hands subsystem stays inactive)");
		// -1 = "no state logged yet". 0 is a real state (UNRESTRICTED_OPAQUE), so the
		// memset-to-zero s_ps cannot double as "unknown".
		s_ps.budget_state_logged = -1;
	}

	// Re-apply the APP-AUTHORED 3D zone (if any) on EVERY session start, for BOTH
	// render paths. dxr_prov_session_stop memsets s_ps and the docked<->undocked switch
	// RESTARTS the session, but the app seeds its zone once before XR init and does not
	// re-seed. The texture-mode canvas block further down runs only on the shared-texture
	// (docked) path, so without this the PRESENT (undocked) path came up with no zone at
	// all: the projection was submitted full-window, the zone wish mask never formed, and
	// the Local2D bands had nothing to composite into — desktop-avatar's speech bubble
	// vanished on undock and did not come back on re-dock.
	if (s_app_zone_valid && s_ps.has_display_zones) {
		s_ps.zone_x = s_app_zone_x; s_ps.zone_y = s_app_zone_y;
		s_ps.zone_w = s_app_zone_w; s_ps.zone_h = s_app_zone_h;
		s_ps.zone_id = 1;
		s_ps.zone_valid = 1;
		ps_log("[DisplayXR-PROV] session start: re-applied APP zone (%d,%d %dx%d)\n",
		       s_ps.zone_x, s_ps.zone_y, s_ps.zone_w, s_ps.zone_h);
	}
	// Extra (multi-)zones — same restart problem, same mirror.
	// Settings only: this session creates its own swapchains and bridges at session-ready.
	if (s_app_extra_zone_count > 0 && s_ps.has_display_zones) {
		for (uint32_t i = 0; i < s_app_extra_zone_count && i < PS_MAX_ZONES - 1; i++) {
			ProviderExtraZone *z = &s_ps.extra_zones[i];
			const AppExtraZone *a = &s_app_extra_zones[i];
			z->valid = a->valid;
			z->zone_id = a->zone_id;
			z->rect_x = a->rect_x; z->rect_y = a->rect_y;
			z->rect_w = a->rect_w; z->rect_h = a->rect_h;
		}
		s_ps.extra_zone_count = s_app_extra_zone_count;
		ps_log("[DisplayXR-PROV] session start: re-applied %u extra APP zone(s)\n",
		       s_app_extra_zone_count);
	}
	// Transparent-background opt-in is consumed at xrCreateSession; without this the
	// session came back OPAQUE after a restart even though the app had requested it.
	if (s_app_transparent_requested && !s_ps.transparent_requested) {
		s_ps.transparent_requested = 1;
		ps_log("[DisplayXR-PROV] session start: re-applied transparent-background request\n");
	}

	// --- Create instance ---
	const char *extensions[20]; // worst case today: 14 (Linux + Wayland + every optional ext)
	uint32_t ext_count = 0;
	extensions[ext_count++] = XR_DXR_DISPLAY_INFO_EXTENSION_NAME;
#ifdef _WIN32
	// Vulkan uses enable2 specifically (never enable1): under enable1 the app owns the
	// VkDevice, so the runtime gets no queue of its own and the #868 weave-rate
	// decoupling repaint silently stays off — see runtime#886.
	extensions[ext_count++] = is_vk ? "XR_KHR_vulkan_enable2"
	                                : (is_d3d11 ? "XR_KHR_D3D11_enable" : "XR_KHR_D3D12_enable");
	extensions[ext_count++] = XR_DXR_WIN32_WINDOW_BINDING_EXTENSION_NAME;
#elif defined(__linux__) && !defined(__ANDROID__)
	// Desktop Linux (#249): Vulkan only, same enable2 reasoning as above, plus the
	// xlib window binding so this is a HANDLE app like Windows and macOS — the
	// runtime weaves into the player's own window. Requested unconditionally; if we
	// cannot find the window at session-create we simply chain nothing and the
	// runtime self-hosts (enabling an extension we then don't use is harmless).
	extensions[ext_count++] = "XR_KHR_vulkan_enable2";
	extensions[ext_count++] = XR_DXR_XLIB_WINDOW_BINDING_EXTENSION_NAME;
	// The native-Wayland player weaves through the Wayland binding instead. Only
	// when the player really is on Wayland (the capture layer saw its window, which
	// it only looks for under -force-wayland): an X11 player's instance stays exactly
	// what it was.
	if (s_ps.has_wayland_binding && dxr_wl_unity_surface(NULL, NULL))
		extensions[ext_count++] = XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME;
	else
		s_ps.has_wayland_binding = 0;
#elif defined(__ANDROID__)
	// Android (#418): Vulkan only, enable2 for the same reason as above, plus the
	// Khronos Android instance extension (the XrInstanceCreateInfoAndroidKHR chained
	// below) and, when advertised, the surface binding for the provider's own
	// SurfaceView (#418 D3).
	extensions[ext_count++] = "XR_KHR_vulkan_enable2";
	extensions[ext_count++] = "XR_KHR_android_create_instance";
	// D3 (#418 P3b): the provider-owned SurfaceView is bound with this. Spec v3 adds
	// xrSubmitAndroidInputEventDXR (touch); v1/v2 still bind the surface.
	if (s_has_android_surface_binding)
		extensions[ext_count++] = XR_DXR_ANDROID_SURFACE_BINDING_EXTENSION_NAME;
#else
	extensions[ext_count++] = XR_KHR_METAL_ENABLE_EXTENSION_NAME;
	extensions[ext_count++] = XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME;
#endif
	if (s_ps.has_view_rig) extensions[ext_count++] = XR_DXR_VIEW_RIG_EXTENSION_NAME;
	// Zones (#166 Phase B): display_zones needs view_rig (composes on top of it);
	// local_3d_zone is required to submit Local2D layers for the 2D bands.
	if (s_ps.has_display_zones && s_ps.has_view_rig)
		extensions[ext_count++] = XR_DXR_DISPLAY_ZONES_EXTENSION_NAME;
	if (s_ps.has_local_3d_zone)
		extensions[ext_count++] = XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME;
	// Atlas capture (#140): app-facing screenshot ('I' key). Enable
	// unconditionally-if-advertised — independent of transparency/zones.
	if (s_ps.has_atlas_capture)
		extensions[ext_count++] = XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME;
	// App-registered MCP tools: enable whenever advertised (see has_mcp_tools).
	if (s_ps.has_mcp_tools)
		extensions[ext_count++] = XR_DXR_MCP_TOOLS_EXTENSION_NAME;
	// Desktop control: enable whenever advertised (see has_desktop_control).
	if (s_ps.has_desktop_control)
		extensions[ext_count++] = XR_DXR_DESKTOP_CONTROL_EXTENSION_NAME;
	// Rear depth budget (#318): enabling it is the app's opt-in AND the runtime's
	// gate - the runtime fetches + analyses the background only for sessions that
	// asked. Enable whenever advertised; the budget is inert unless a rig actually
	// runs the foreground clip, and an older runtime that never advertised it leaves
	// has_depth_budget at 0, so nothing about today's behaviour changes.
	if (s_ps.has_depth_budget)
		extensions[ext_count++] = XR_DXR_DEPTH_BUDGET_EXTENSION_NAME;
	// Hand tracking (XR Hands subsystem). Enable whenever advertised: creating the
	// trackers is the app's opt-in (DisplayXR_HandTracking_Start), and an enabled-
	// but-unused extension costs the runtime nothing. Whether hands are actually
	// served is a SYSTEM property (supportsHandTracking), read below.
	if (s_ps.has_hand_tracking)
		extensions[ext_count++] = XR_EXT_HAND_TRACKING_EXTENSION_NAME;
	// Depth-aware cursor (ADR-046). Enabling it costs nothing (section 0): the runtime
	// does cursor work only on a locate that chains a hint, and the provider chains one
	// only while the app opted in (DisplayXRCursorDepth.Enabled). Below v5 the runtime
	// cannot draw the cursor and this provider never draws one itself, so there is
	// nothing to enable for.
	if (s_ps.cursor_depth_version >= 5)
		extensions[ext_count++] = XR_DXR_CURSOR_DEPTH_EXTENSION_NAME;
	else
		s_ps.cursor_depth_version = 0;
	// Controllers / styluses (displayxr_provider_input.h): the stylus interaction profile
	// extension, only when advertised and the app has not opted out.
	{
		const uint32_t before = ext_count;
		ext_count = dxr_input_add_instance_extensions(extensions, ext_count, s_ps.has_mx_ink);
		s_ps.input_mx_ink_enabled = ext_count > before ? 1 : 0;
	}

	PFN_xrVoidFunction fn_create = NULL;
	s_ps.gipa(XR_NULL_HANDLE, "xrCreateInstance", &fn_create);
	if (!fn_create) { ps_log("[DisplayXR-PROV] xrCreateInstance unresolved\n"); return 0; }
	XrInstanceCreateInfo ici = {XR_TYPE_INSTANCE_CREATE_INFO};
	// The app's own name (#525): the runtime groups an app's connections, titles a tile
	// whose window has no title, and names an app-share source by it.
	strncpy(ici.applicationInfo.applicationName, s_app_name[0] ? s_app_name : "DisplayXR Unity Provider",
	        XR_MAX_APPLICATION_NAME_SIZE - 1);
	ps_log("[DisplayXR-PROV] applicationName '%s'\n", ici.applicationInfo.applicationName);
	ici.applicationInfo.applicationVersion = 1;
	strncpy(ici.applicationInfo.engineName, "Unity", XR_MAX_ENGINE_NAME_SIZE - 1);
	ici.applicationInfo.engineVersion = 1;
	ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
	ici.enabledExtensionCount = ext_count;
	ici.enabledExtensionNames = extensions;
#if defined(__ANDROID__)
	// The runtime rejects an Android instance without the JavaVM + activity.
	ici.next = dxr_android_instance_create_info(NULL);
#endif
	if (XR_FAILED(((PFN_xrCreateInstance)fn_create)(&ici, &s_ps.instance))) {
		ps_log("[DisplayXR-PROV] xrCreateInstance failed\n");
		return 0;
	}

	if (!ps_resolve_functions()) { dxr_prov_session_stop(); return 0; }
	dxr_mcp_on_instance(s_ps.instance, s_ps.gipa, s_ps.has_mcp_tools, ps_log);
	dxr_desktop_on_instance(s_ps.instance, s_ps.gipa, s_ps.has_desktop_control, ps_log);
	dxr_hands_on_instance(s_ps.instance, s_ps.gipa, s_ps.has_hand_tracking, ps_log);
	dxr_input_on_instance(s_ps.instance, s_ps.gipa, s_ps.input_mx_ink_enabled, ps_log);

	// --- System ---
	XrSystemGetInfo sgi = {XR_TYPE_SYSTEM_GET_INFO};
	sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	if (XR_FAILED(s_ps.pfn_get_system(s_ps.instance, &sgi, &s_ps.system_id))) {
		ps_log("[DisplayXR-PROV] xrGetSystem failed\n"); dxr_prov_session_stop(); return 0;
	}

#if defined(ENABLE_VULKAN)
	// Vulkan (#247 Windows, #249 Linux): the RUNTIME creates the VkInstance/
	// VkPhysicalDevice/VkDevice (enable2), so it can request its own queue. The glue
	// also runs the cross-adapter guard — the VK form of #240 — and refuses on
	// mismatch. Identical on both OSes, hence outside the per-OS branch.
	if (is_vk) {
		if (!dxr_pvk_create_device(s_ps.instance, s_ps.system_id, s_ps.gipa, NULL)) {
			dxr_prov_session_stop();
			return 0;
		}
	} else
#endif
#ifdef _WIN32
	if (is_d3d11) {
		if (s_ps.d3d11_bridge) {
			// D3D11 EDITOR bridge (#195): create a SEPARATE own D3D11 device (the session
			// binds on it, not Unity's) so Unity's editor GameView present never shares the
			// weaver's device (the Optimus cross-present deadlock).
			if (!ps_create_own_device_d3d11()) { dxr_prov_session_stop(); return 0; }
		} else {
			// D3D11 zero-copy (player): no own device. The runtime REQUIRES
			// xrGetD3D11GraphicsRequirementsKHR to have been called before xrCreateSession,
			// and enforces that Unity's device sits on the returned adapter LUID; pre-check
			// it here for a provider-branded WARN.
			if (!ps_d3d11_check_requirements()) { dxr_prov_session_stop(); return 0; }
		}
	} else if (displayxr_is_shell_mode()) {
		// --- Workspace/IPC (shell) tile: bind the session to UNITY's D3D12 device (ADR-032).
		//     No in-process weaver / GameView present under the shell, so the own-device
		//     isolation isn't needed; same-device = coherent bridge into the service. ---
		if (!ps_alias_unity_device_d3d12()) { dxr_prov_session_stop(); return 0; }
	} else {
		// --- Create the session's OWN D3D12 device (matched to runtime adapter LUID).
		//     The runtime allocates its swapchain on this device; we bridge to Unity. ---
		if (!ps_create_own_device()) { dxr_prov_session_stop(); return 0; }
	}
#elif defined(__APPLE__)
	// Metal (#204): call xrGetMetalGraphicsRequirementsKHR before xrCreateSession
	// (spec-mandated) and WARN-and-continue on a device mismatch — on Apple Silicon
	// the runtime's preferred device is always the system default = Unity's.
	{
		PFN_xrVoidFunction fn = NULL;
		s_ps.gipa(s_ps.instance, "xrGetMetalGraphicsRequirementsKHR", &fn);
		if (fn) {
			XrGraphicsRequirementsMetalKHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_METAL_KHR};
			XrResult rr2 = ((PFN_xrGetMetalGraphicsRequirementsKHR)fn)(s_ps.instance, s_ps.system_id, &req);
			if (XR_FAILED(rr2))
				ps_log("[DisplayXR-PROV] WARN: xrGetMetalGraphicsRequirementsKHR failed (0x%x)\n", (unsigned)rr2);
			else if (req.metalDevice && req.metalDevice != s_ps.metal_device)
				ps_log("[DisplayXR-PROV] WARN: runtime prefers a different MTLDevice (%p vs %p)\n",
				       req.metalDevice, s_ps.metal_device);
		} else {
			ps_log("[DisplayXR-PROV] WARN: xrGetMetalGraphicsRequirementsKHR unresolved — continuing\n");
		}
	}
#else
	// Linux (#249): Vulkan-only, handled by the arm above. Closes the dangling `else`
	// when neither the D3D nor the Metal branch is compiled in.
	{
		if (!is_vk) {
			ps_log("[DisplayXR-PROV] no graphics-device path for this API on Linux — "
			       "Vulkan is required (#249)\n");
			dxr_prov_session_stop();
			return 0;
		}
	}
#endif

	// --- Display info ---
	XrDisplayInfoDXR di = {};
	di.type = XR_TYPE_DISPLAY_INFO_DXR;
	// (#266) Chain the panel's desktop position. Sentinel first: an older runtime
	// ignores a struct it does not recognise and leaves the fields untouched, and
	// (0,0) is a LEGITIMATE value for a panel that IS primary -- so "did we get an
	// answer" cannot be inferred from the value being zero.
	//
	// Chain BOTH the v16 origin-only struct and the v18 full-info struct. A v18 runtime
	// fills both; a v16 runtime fills only ddp and ignores ddi; a pre-v16 runtime fills
	// neither. We prefer v18 (it carries isPanelConfirmed, which distinguishes a real
	// panel from a fallback-to-primary rect) and fall back to v16's origin. Chaining an
	// unknown struct is harmless -- the runtime skips what it does not recognise -- so
	// this is safe against every runtime version.
	XrDisplayDesktopInfoDXR ddi = {};
	ddi.type = XR_TYPE_DISPLAY_DESKTOP_INFO_DXR;
	ddi.desktopRect.offset.x = INT32_MIN;
	ddi.desktopRect.offset.y = INT32_MIN;
	ddi.isPanelConfirmed = XR_FALSE;

	XrDisplayDesktopPositionDXR ddp = {};
	ddp.type = XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR;
	ddp.left = INT32_MIN;
	ddp.top  = INT32_MIN;

	ddp.next = &ddi;   // di -> ddp -> ddi
	di.next  = &ddp;
	XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
	sp.next = &di;
	// XR_EXT_hand_tracking: does the SYSTEM track hands right now? The runtime
	// advertises the extension whenever it is built with it; supportsHandTracking is
	// what says an input provider with hand roles is present. Chained at the head
	// (sp -> htp -> di -> ddp -> ddi), and only when the extension was enabled —
	// the struct belongs to it.
	XrSystemHandTrackingPropertiesEXT htp = {XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
	if (s_ps.has_hand_tracking) {
		htp.next = sp.next;
		sp.next = &htp;
	}
	// win32_window_binding v9 (#471): can this system take a texture target? Chained
	// only against a runtime that advertises spec 9 (the hook returns `next` otherwise).
	sp.next = dxr_tt_chain_system_properties(sp.next);
	const XrResult sp_result = s_ps.pfn_get_system_properties(s_ps.instance, s_ps.system_id, &sp);
	dxr_tt_on_system_properties(XR_SUCCEEDED(sp_result) ? 1 : 0);
	if (XR_SUCCEEDED(sp_result)) {
		s_ps.system_hand_tracking = (s_ps.has_hand_tracking && htp.supportsHandTracking == XR_TRUE) ? 1 : 0;
		s_ps.display_info.width_m = di.displaySizeMeters.width;
		s_ps.display_info.height_m = di.displaySizeMeters.height;
		s_ps.display_info.pixel_width = di.displayPixelWidth;
		s_ps.display_info.pixel_height = di.displayPixelHeight;
		s_ps.display_info.nominal_x = di.nominalViewerPositionInDisplaySpace.x;
		s_ps.display_info.nominal_y = di.nominalViewerPositionInDisplaySpace.y;
		s_ps.display_info.nominal_z = di.nominalViewerPositionInDisplaySpace.z;
		s_ps.display_info.scale_x = di.recommendedViewScaleX;
		s_ps.display_info.scale_y = di.recommendedViewScaleY;
		s_ps.display_info.is_valid = 1;

		// Publish to shared state so the editor gizmos + 2D-surround sizing
		// (displayxr_get_display_info) get valid display info under the provider.
		// The provider previously kept only a local copy (s_ps.display_info),
		// leaving the shared DisplayXRDisplayInfo.is_valid = 0 — which disabled
		// the gizmo's window-relative Kooima math (#189: needs panel px + physical
		// dims to rebase eyes / size the convergence plane). Written once at
		// session start; display info is static.
		DisplayXRDisplayInfo *sdi = &displayxr_get_state()->display_info;
		sdi->display_width_meters = di.displaySizeMeters.width;
		sdi->display_height_meters = di.displaySizeMeters.height;
		sdi->display_pixel_width = di.displayPixelWidth;
		sdi->display_pixel_height = di.displayPixelHeight;
		sdi->nominal_viewer_x = di.nominalViewerPositionInDisplaySpace.x;
		sdi->nominal_viewer_y = di.nominalViewerPositionInDisplaySpace.y;
		sdi->nominal_viewer_z = di.nominalViewerPositionInDisplaySpace.z;
		sdi->recommended_view_scale_x = di.recommendedViewScaleX;
		sdi->recommended_view_scale_y = di.recommendedViewScaleY;
		sdi->is_valid = 1;

		// (#266) Store the desktop origin, preferring v18 (XrDisplayDesktopInfoDXR)
		// over v16 (XrDisplayDesktopPositionDXR). A v18 runtime answered iff its rect
		// offset came back off-sentinel; use its origin AND its isPanelConfirmed. A v16
		// runtime left ddi untouched but filled ddp -- use that and leave
		// panel_confirmed at -1 (unknown), which the move function reads as "v16 rules:
		// gate on origin-valid alone". A pre-v16 runtime filled neither.
		bool v18 = (ddi.desktopRect.offset.x != INT32_MIN &&
		            ddi.desktopRect.offset.y != INT32_MIN);
		bool v16 = (ddp.left != INT32_MIN && ddp.top != INT32_MIN);
		if (v18) {
			s_ps.desktop_origin_x = ddi.desktopRect.offset.x;
			s_ps.desktop_origin_y = ddi.desktopRect.offset.y;
			s_ps.desktop_w = (uint32_t)ddi.desktopRect.extent.width;
			s_ps.desktop_h = (uint32_t)ddi.desktopRect.extent.height;
			s_ps.desktop_origin_valid = 1;
			s_ps.panel_confirmed = (ddi.isPanelConfirmed == XR_TRUE) ? 1 : 0;
#if defined(__linux__) && !defined(__ANDROID__)
			snprintf(s_ps.panel_connector, sizeof(s_ps.panel_connector), "%.*s",
			         (int)sizeof(ddi.deviceName), ddi.deviceName);
#endif
			ps_log("[DisplayXR-PROV] Display desktop rect: (%d,%d %dx%d) confirmed=%d "
			       "primary=%d dev='%.*s' [v18]\n",
			       ddi.desktopRect.offset.x, ddi.desktopRect.offset.y,
			       ddi.desktopRect.extent.width, ddi.desktopRect.extent.height,
			       (int)ddi.isPanelConfirmed, (int)ddi.isPrimary,
			       (int)sizeof(ddi.deviceName), ddi.deviceName);
		} else if (v16) {
			s_ps.desktop_origin_x = ddp.left;
			s_ps.desktop_origin_y = ddp.top;
			s_ps.desktop_w = s_ps.desktop_h = 0;
			s_ps.desktop_origin_valid = 1;
			s_ps.panel_confirmed = -1;   // v16 runtime: confirmation not available
			ps_log("[DisplayXR-PROV] Display desktop origin: (%d,%d) [v16; no v18 "
			       "confirmation]\n", ddp.left, ddp.top);
		} else {
			s_ps.desktop_origin_valid = 0;
			s_ps.panel_confirmed = -1;
			ps_log("[DisplayXR-PROV] Display desktop origin: NOT REPORTED - runtime predates "
			       "v16; placing the window on the 3D display is unavailable (#266)\n");
		}
#if defined(__linux__) && !defined(__ANDROID__)
		// The panel's X root rect against its stage rect gives the desktop info's X
		// root scale, as it does the native-Wayland position API's (v18 only).
		if (v18)
			dxr_linux_desktop_info_set_panel(s_ps.panel_connector, (int)s_ps.desktop_origin_x,
			                                 (int)s_ps.desktop_origin_y, (int)s_ps.desktop_w, (int)s_ps.desktop_h);
		else
			dxr_linux_desktop_info_set_panel("", 0, 0, 0, 0);
#endif

		ps_log("[DisplayXR-PROV] Display: %ux%u %.3fx%.3fm\n",
		       di.displayPixelWidth, di.displayPixelHeight,
		       di.displaySizeMeters.width, di.displaySizeMeters.height);
	} else {
		ps_log("[DisplayXR-PROV] xrGetSystemProperties failed\n");
	}

	// --- Environment blend modes (transparency, #166 Phase A) ---
	// Probe whether the runtime advertises ALPHA_BLEND for the primary-stereo view
	// config. Only then do we opt the session into a transparent background.
	s_ps.alpha_blend_supported = 0;
	if (s_ps.pfn_enumerate_blend_modes) {
		uint32_t bm_count = 0;
		s_ps.pfn_enumerate_blend_modes(s_ps.instance, s_ps.system_id,
		        XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &bm_count, NULL);
		if (bm_count > 0 && bm_count <= 8) {
			XrEnvironmentBlendMode bms[8];
			if (XR_SUCCEEDED(s_ps.pfn_enumerate_blend_modes(s_ps.instance, s_ps.system_id,
			        XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, bm_count, &bm_count, bms))) {
				for (uint32_t i = 0; i < bm_count; i++)
					if (bms[i] == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND)
						{ s_ps.alpha_blend_supported = 1; break; }
			}
		}
		ps_log("[DisplayXR-PROV] ALPHA_BLEND: %s (transparent requested=%d)\n",
		       s_ps.alpha_blend_supported ? "advertised" : "not advertised",
		       s_ps.transparent_requested);
	}
	int use_transparent = s_ps.transparent_requested && s_ps.alpha_blend_supported;

#ifdef _WIN32
	// --- Session: graphics binding on UNITY'S device + window binding (overlay HWND) ---
	XrWin32WindowBindingCreateInfoDXR win_binding = {};
	win_binding.type = XR_TYPE_WIN32_WINDOW_BINDING_CREATE_INFO_DXR;
	win_binding.windowHandle = s_ps.overlay_hwnd;
	win_binding.readbackCallback = NULL;
	win_binding.readbackUserdata = NULL;
	win_binding.sharedTextureHandle = NULL;
	// Transparent background (#166 Phase A): opt the runtime's DComp swapchain into
	// per-pixel alpha over the desktop (the runtime composes-under-bg + alpha-gates).
	win_binding.transparentBackgroundEnabled = use_transparent ? XR_TRUE : XR_FALSE;

	// Weave-to-texture (editor GameView default, #740): bind in TEXTURE MODE so the
	// runtime weaves into our shared texture instead of presenting to the overlay window.
	// windowHandle stays set (weaver position tracking), mirroring the ref app.
	s_probe_enabled  = ps_texture_mode();
	// Vulkan (#247): weave-to-texture is a D3D-only mechanism — the shared texture handed
	// to the runtime is created by ps_probe_create_tex_d3d12 on s_ps.own_device, which does
	// not exist on this backend (the session device is a VkDevice). Leaving texture mode on
	// would hand the runtime a NULL handle and weave into nothing, i.e. a black GameView
	// that looks exactly like a rendering bug. Force PRESENT mode (the dedicated weave
	// window, #173) instead — correct, just not the docked-GameView experience. Wiring
	// weave-to-texture for VK needs a VkImage->shared-handle export path and is Phase 2.
	if (s_ps.graphics_api == DXR_GFX_VULKAN && s_probe_enabled) {
		s_probe_enabled = 0;
		ps_log("[DisplayXR-PROV] Vulkan: weave-to-texture unavailable on this backend (#247 "
		       "Phase 1) — falling back to the dedicated weave window (present mode)\n");
	}
	// The .bmp readback stays a pure diagnostic: armed ONLY when the env var is set, so it
	// never fires in the default (setter-driven) editor path.
	s_probe_readback = (getenv("DISPLAYXR_PROV_TEXTURE_PROBE") != NULL) ? 1 : 0;
	// Unconditional build marker: if this line is ABSENT from the log, the editor is
	// running a STALE DLL (restart Unity).
	int bind_present = s_probe_enabled && ps_bind_present();
	ps_log("[DisplayXR-PROV] build=weave-to-texture-2tile texture_mode=%d bind=%s\n",
	       s_probe_enabled, bind_present ? "PRESENT" : "TEXTURE");
	ps_probe_cleanup(); // clears counters + any leftover texture from a prior session
	// PRESENT mode (undocked, #740 hybrid): skip the shared-texture bind entirely — the
	// runtime presents the woven stereo into the dedicated window (windowHandle) like the
	// shipping/main path. No shared texture ⟹ no mirror-blit (s_woven_tex_id stays 0) and
	// no forced zone; the window is born VISIBLE top-level (displayxr_win32.c) and the SR
	// weaver self-anchors to it (GA_ROOT==self). Correct anchor + phase-snap, zero correction.
	if (s_probe_enabled && !bind_present) {
		DisplayXRDisplayInfo *pdi = &displayxr_get_state()->display_info;
		uint32_t pw = pdi->display_pixel_width  ? pdi->display_pixel_width  : 1920;
		uint32_t ph = pdi->display_pixel_height ? pdi->display_pixel_height : 1080;
		if (is_d3d11) {
			ID3D11Device *bindDev = s_ps.d3d11_bridge ? s_ps.own_d3d11_device
			                                          : s_ps.unity_d3d11_device;
			s_probe_handle = ps_probe_create_tex_d3d11(bindDev, pw, ph);
		} else {
			s_probe_handle = ps_probe_create_tex_d3d12(s_ps.own_device, pw, ph);
		}
		if (s_probe_handle) {
			win_binding.sharedTextureHandle = s_probe_handle;
			s_probe_woven_w = pw; s_probe_woven_h = ph; // for the GameView mirror srcRect
			// The Leia DP's texture-mode weave is CANVAS-DRIVEN: a plain projection
			// gives the DP canvas=(0,0 0x0) → it writes nothing into the shared
			// texture (confirmed: runtime log dp_d3d11_process_atlas canvas 0x0,
			// readback all-black). The cube_zones_texture_* reference apps work
			// because they submit a display ZONE, which supplies the canvas. Force a
			// full-window zone here so the DP has a canvas to weave into the shared
			// texture. (DISPLAYXR_PROV_TEXTURE_PROBE_NOZONE=1 keeps the plain path for
			// A/B.)
			if (s_ps.has_display_zones && getenv("DISPLAYXR_PROV_TEXTURE_PROBE_NOZONE") == NULL) {
				// Task (a) fill: born the forced zone at the GameView RENDER size (stashed
				// from C# before the session started, and the dedicated weave window is
				// created at that same size in displayxr_create_provider_dedicated_window)
				// so the rendered tile size + the runtime's woven region fill the panel at
				// native resolution. Without this the window is at its creation default
				// (~1248x632) and the zone freezes tiny → the mirror srcRect over-samples
				// into black. Take the zone dims from the stashed values (deterministic);
				// do NOT restyle/move the window here — the window is fragile mid-start
				// (raw-input hooks installed, device setup in flight); the per-frame glue
				// repositions it after the session is up.
				// Zone-glue arrangement (#740/#742, desktop-avatar contract): when C# has
				// published the pane's full screen rect pre-session (dxr_prov_set_panel_rect),
				// the window is born at the MONITOR origin and the ZONE carries the pane's
				// position — so seed the zone at that rect. Legacy window-glue: zone at
				// (0,0) window-sized (the window origin carries the position).
				s_ps.zone_valid = 1;
				s_ps.zone_id = 1;
				if (s_app_zone_valid) {
					// The app seeded its own zone (the documented contract) — that
					// zone IS the DP canvas. Forcing a full-window one here would
					// only be undone by the app's next push, at the cost of a
					// swapchain realloc and a transient wrong-sized canvas.
					//
					// RESTORE from the authoritative record: dxr_prov_session_stop
					// memsets s_ps, so on a session RESTART (dock<->undock switches
					// the render path and restarts the session) the live copy is
					// zeroed while s_app_zone_valid — a file static — survives.
					// Reading s_ps here would install a degenerate 0x0 zone that the
					// compositor skips, killing the zone content and the Local2D
					// bands with it. The app does not necessarily re-seed on restart.
					s_ps.zone_x = s_app_zone_x; s_ps.zone_y = s_app_zone_y;
					s_ps.zone_w = s_app_zone_w; s_ps.zone_h = s_app_zone_h;
					ps_log("[DisplayXR-PROV] texture-mode canvas: keeping APP zone (%d,%d %dx%d)\n",
					       s_ps.zone_x, s_ps.zone_y, s_ps.zone_w, s_ps.zone_h);
				} else if (s_gv_panel_x != INT32_MIN && s_gv_panel_w > 0 && s_gv_panel_h > 0) {
					s_ps.zone_x = s_gv_panel_x; s_ps.zone_y = s_gv_panel_y;
					s_ps.zone_w = s_gv_panel_w; s_ps.zone_h = s_gv_panel_h;
					ps_log("[DisplayXR-PROV] PROBE: forced ZONE-GLUE zone (%d,%d %dx%d) as texture-mode canvas\n",
					       s_ps.zone_x, s_ps.zone_y, s_ps.zone_w, s_ps.zone_h);
				} else {
					uint32_t ww = 0, wh = 0;
					if (s_init_gv_w > 0 && s_init_gv_h > 0) {
						ww = (uint32_t)s_init_gv_w; wh = (uint32_t)s_init_gv_h;
					} else {
						ps_window_size(&ww, &wh);
					}
					if (ww == 0 || wh == 0) { ww = 1280; wh = 720; }
					s_ps.zone_x = 0; s_ps.zone_y = 0;
					s_ps.zone_w = (int32_t)ww; s_ps.zone_h = (int32_t)wh;
					ps_log("[DisplayXR-PROV] PROBE: forced full-window zone %dx%d as texture-mode canvas (init_gv=%dx%d)\n",
					       s_ps.zone_w, s_ps.zone_h, s_init_gv_w, s_init_gv_h);
				}
			}
			ps_log("[DisplayXR-PROV] PROBE: TEXTURE MODE active (%ux%u) — overlay window "
			       "will NOT present; readback dumps once at frame %u.\n", pw, ph, kProbeDumpFrame);
		} else {
			ps_log("[DisplayXR-PROV] PROBE: shared-texture create FAILED — window mode.\n");
		}
	}

	// Texture target binding (win32_window_binding v9, runtime ADR-060, #471). EDITOR
	// texture mode only - C# is the one caller of dxr_prov_set_texture_mode(1), so a
	// built player (and the env-forced diagnostic probe) can never chain it. Default
	// window-glue arrangement only: under the binding the target rect IS the canvas and
	// zone / Local2D rects are target-local. Window-glue already has that shape (the
	// anchor is glued to the image, so the forced zone is (0,0) image-sized and an app
	// zone is image-relative); the zone-glue and BINDPANE experiments carry the pane's
	// offset IN the zone rect, which the binding would apply a second time.
	// windowHandle stays the anchor: the runtime ignores it when it honours the binding
	// and falls back to it (ANCHOR_FALLBACK) when the display processor cannot phase
	// without a window; a session that cannot honour the binding at all (D3D12 until
	// runtime #2382) ignores it with one WARN and weaves through the anchor as before.
	{
		const int tt_eligible = s_probe_enabled && !bind_present && s_probe_handle != NULL &&
		                        s_texture_mode_forced == 1 && dxr_prov_get_external_weave_hwnd() == NULL &&
		                        s_gv_panel_x == INT32_MIN;
		dxr_tt_bind_session(&win_binding, tt_eligible);
	}

	// D3D11 (#195): bind DIRECTLY on Unity's ID3D11Device (no queue — the runtime's
	// native D3D11 compositor uses the immediate context). D3D12: bind on our own device.
	XrGraphicsBindingD3D11KHR d3d11 = {};
	XrGraphicsBindingD3D12KHR d3d12 = {};
	const void *gfx_binding;
	if (is_vk) {
		// XrGraphicsBindingVulkan2KHR built by the glue over the runtime-created
		// instance/physical device/device + the graphics queue family we requested.
		gfx_binding = dxr_pvk_session_binding(&win_binding);
		if (!gfx_binding) {
			ps_log("[DisplayXR-PROV] Vulkan session binding unavailable\n");
			dxr_prov_session_stop();
			return 0;
		}
	} else if (is_d3d11) {
		d3d11.type = XR_TYPE_GRAPHICS_BINDING_D3D11_KHR;
		// Editor bridge: bind on our OWN device (isolated from Unity's present device).
		// Player zero-copy: bind directly on Unity's device.
		d3d11.device = s_ps.d3d11_bridge ? s_ps.own_d3d11_device : s_ps.unity_d3d11_device;
		d3d11.next = &win_binding;
		gfx_binding = &d3d11;
	} else {
		d3d12.type = XR_TYPE_GRAPHICS_BINDING_D3D12_KHR;
		d3d12.device = s_ps.own_device;   // session runs on our own device
		d3d12.queue = s_ps.own_queue;
		d3d12.next = &win_binding;
		gfx_binding = &d3d12;
	}
#elif defined(ENABLE_VULKAN) && defined(__linux__) && !defined(__ANDROID__)
	// --- Session: Vulkan graphics binding + xlib window binding (#249) ---
	//
	// HANDLE app, same shape as Windows (HWND) and macOS (NSView): the runtime
	// weaves into UNITY'S OWN window rather than creating one of its own.
	// IUnityGraphics does not hand us the X11 window — exactly the gap macOS has
	// for its NSView — so displayxr_linux.c finds it by walking the window tree
	// for _NET_WM_PID == getpid(), the X11 analogue of walking NSApplication.
	//
	// If no window is found (no libX11, no DISPLAY, not yet mapped) we chain
	// nothing and the runtime self-hosts an XCB window instead — degraded but
	// still rendering, rather than failing the session.
	XrXlibWindowBindingCreateInfoDXR xlib_binding = {};
	XrWaylandSurfaceBindingCreateInfoDXR wl_binding = {};
	XrWaylandSurfaceGeometryDXR wl_geometry = {};
	const void *win_chain = NULL;
	s_ps.wl_weave = 0;
	// Native-Wayland player: the player has no X11 window, but the capture layer saw
	// its Wayland window. Weave into a sub-surface of it, so the weave lands in the
	// player's window and the runtime opens no window of its own.
	{
		struct wl_display *wd = NULL;
		struct wl_surface *ws = NULL;
		int lw = 0, lh = 0;
		int have_surface = dxr_wl_unity_surface(&wd, &ws);
		int have_size = dxr_wl_unity_swapchain_size(&lw, &lh);
		if (have_surface)
			ps_log("[DisplayXR-PROV] Linux/Wayland: runtime binding=%d player surface=%p size=%dx%d\n",
			       s_ps.has_wayland_binding, (void *)ws, lw, lh);
		if (have_surface && !s_ps.has_wayland_binding)
			ps_log("[DisplayXR-PROV] WARN: native-Wayland player, but the runtime has no "
			       "XR_DXR_wayland_surface_binding (needs 2.28.0+): it will open its own window\n");
		else if (!have_surface && dxr_wl_capture_wanted())
			ps_log("[DisplayXR-PROV] WARN: native-Wayland player (-force-wayland), but its window was not "
			       "captured (did the Vulkan loader load VK_LAYER_DXR_unity_wayland_capture?): the runtime "
			       "will open its own window\n");
		if (s_ps.has_wayland_binding && have_surface && have_size) {
			struct wl_surface *weave = NULL;
			int dw = 0, dh = 0;
			if (dxr_wl_weave_surface_create(wd, ws, lw, lh, &weave, &dw, &dh)) {
				wl_geometry.type = XR_TYPE_WAYLAND_SURFACE_GEOMETRY_DXR_PS;
				wl_geometry.next = NULL;
				wl_geometry.width = (uint32_t)dw;
				wl_geometry.height = (uint32_t)dh;
				wl_geometry.refreshMilliHertz = 0; // unknown: the runtime keeps 60 Hz
				wl_binding.type = XR_TYPE_WAYLAND_SURFACE_BINDING_CREATE_INFO_DXR_PS;
				wl_binding.next = &wl_geometry;
				wl_binding.wlDisplay = wd;
				wl_binding.wlSurface = weave;
				wl_binding.transparentBackgroundEnabled = use_transparent ? 1 : 0;
				win_chain = &wl_binding;
				s_ps.wl_weave = 1;
				dxr_wl_weave_set_transparent(use_transparent ? 1 : 0); // click-through + window drag
				if (use_transparent && !dxr_wl_capture_transparent_window())
					ps_log("[DisplayXR-PROV] WARN: this app asks for a transparent background, but the build "
					       "is not marked as a transparent overlay app (DisplayXR Manifest Settings > "
					       "Transparent overlay app): on native Wayland its window stays opaque\n");
				dxr_pvk_keep_instance_alive(); // see displayxr_provider_gfx_vulkan.h
				if (s_ps.desktop_origin_valid && s_ps.desktop_w > 0) // X root px (v18)
					dxr_wl_set_x11_panel_rect(s_ps.panel_connector, (int)s_ps.desktop_origin_x,
					                          (int)s_ps.desktop_origin_y, (int)s_ps.desktop_w, (int)s_ps.desktop_h);
				ps_log("[DisplayXR-PROV] Linux/Wayland: binding the runtime's weave to a sub-surface of the "
				       "player's window (window %dx%d logical, weave buffer %dx%d, transparent=%d)\n",
				       lw, lh, dw, dh, (int)use_transparent);
			}
		}
	}
	if (!win_chain) {
		void *xdpy = NULL;
		unsigned long xwin = 0;
		if (displayxr_linux_get_weave_window(&xdpy, &xwin) && xdpy && xwin) {
			xlib_binding.type = XR_TYPE_XLIB_WINDOW_BINDING_CREATE_INFO_DXR_PS;
			xlib_binding.next = NULL;
			xlib_binding.xDisplay = xdpy;
			xlib_binding.window = xwin;
			xlib_binding.transparentBackgroundEnabled = use_transparent ? 1 : 0;
			win_chain = &xlib_binding;
			ps_log("[DisplayXR-PROV] Linux: binding the runtime's weave to the PLUGIN-OWNED "
			       "overlay window 0x%lx (transparent=%d)\n", xwin, (int)use_transparent);
		} else {
			ps_log("[DisplayXR-PROV] Linux: no overlay window available — the runtime will "
			       "self-host its weave window\n");
		}
	}
	const void *gfx_binding = dxr_pvk_session_binding(win_chain);
	if (!gfx_binding) {
		ps_log("[DisplayXR-PROV] Vulkan session binding unavailable\n");
		dxr_prov_session_stop();
		return 0;
	}
	if (s_ps.wl_weave && !s_ps.pfn_set_wl_geometry) {
		PFN_xrVoidFunction fn = NULL;
		s_ps.gipa(s_ps.instance, "xrSetWaylandSurfaceGeometryDXR", &fn);
		s_ps.pfn_set_wl_geometry = (PFN_xrSetWaylandSurfaceGeometryDXR)fn;
	}
#elif defined(ENABLE_VULKAN) && defined(__ANDROID__)
	// --- Session: Vulkan graphics binding + the provider's own SurfaceView ---
	// D3 (#418 P3b): XrAndroidSurfaceBindingCreateInfoDXR names the SurfaceView that
	// DisplayXRSurface (Java) stacked above Unity's, chained IN FRONT of the enable2
	// binding (the runtime reference app's order). The runtime takes its own
	// ANativeWindow reference. No surface within the wait (the Java class missing from
	// the build, or a UI thread that never ran) => chain nothing and the runtime hosts
	// its own fullscreen SurfaceView, the P3a shape.
	(void)use_transparent; // no transparent overlay on Android (out of scope, #418)
	const void *gfx_binding = dxr_pvk_session_binding(NULL);
	if (!gfx_binding) {
		ps_log("[DisplayXR-PROV] Vulkan session binding unavailable\n");
		dxr_prov_session_stop();
		return 0;
	}
	const void *surf_binding =
	    s_has_android_surface_binding ? dxr_android_surface_binding(gfx_binding, 2000) : NULL;
	if (surf_binding) gfx_binding = surf_binding;
	s_android_surface_bound = surf_binding != NULL;
	// D4: the vendor display processor is created on THIS thread inside
	// xrCreateSession and needs a prepared ALooper here; the provider pump polls it.
	dxr_android_looper_prepare();
#else
	// --- Session: Metal graphics binding (client queue) + cocoa window binding ---
	// viewHandle == NULL → the runtime self-hosts its NSWindow + CAMetalLayer (the
	// SELFHOST shape); Phase 2 (#204) switches to displayxr_get_app_main_view()'s
	// NSView for in-app weave once frames are correct.
	XrCocoaWindowBindingCreateInfoDXR cocoa_binding = {};
	cocoa_binding.type = XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR;
	cocoa_binding.viewHandle = s_ps.overlay_hwnd;
	cocoa_binding.readbackCallback = NULL;
	cocoa_binding.readbackUserdata = NULL;
	cocoa_binding.sharedIOSurface = NULL;
	cocoa_binding.transparentBackgroundEnabled = use_transparent ? XR_TRUE : XR_FALSE;

	XrGraphicsBindingMetalKHR metal = {};
	metal.type = XR_TYPE_GRAPHICS_BINDING_METAL_KHR;
	metal.commandQueue = s_ps.metal_queue; // non-NULL required by the runtime
	metal.next = &cocoa_binding;
	const void *gfx_binding = &metal;
#endif

	XrSessionCreateInfo sci = {XR_TYPE_SESSION_CREATE_INFO};
	sci.next = gfx_binding;
	sci.systemId = s_ps.system_id;
	XrResult sc_result = s_ps.pfn_create_session(s_ps.instance, &sci, &s_ps.session);
#ifdef _WIN32
	// (#471) The texture target binding is optional: if the runtime refuses the session
	// with it chained (its valid-usage checks on the reference window), create the
	// session without it rather than lose the editor preview.
	if (XR_FAILED(sc_result) && dxr_tt_unbind_after_create_failure(&win_binding)) {
		s_ps.session = XR_NULL_HANDLE;
		sc_result = s_ps.pfn_create_session(s_ps.instance, &sci, &s_ps.session);
	}
#endif
	if (XR_FAILED(sc_result)) {
#if defined(__ANDROID__)
		// dxr_android_on_session is never reached: drop the binding's window ref here (#450).
		dxr_android_surface_binding_release();
#endif
		ps_log("[DisplayXR-PROV] xrCreateSession failed\n"); dxr_prov_session_stop(); return 0;
	}
#if defined(__ANDROID__)
	// From here the UI thread forwards surface/geometry/touch to this session, and the
	// current surface + geometry are re-applied now (a restart re-sends everything).
	dxr_android_on_session(s_ps.session, s_ps.gipa, s_ps.instance, s_android_surface_bound);
#endif
	// Re-apply the app's MCP id + tools to every new session (they live on the session).
	dxr_mcp_on_session_created(s_ps.session);
	dxr_desktop_on_session_created(s_ps.session);
#ifdef _WIN32
	ps_log("[DisplayXR-PROV] Session created (%s, overlay HWND=%p)\n",
	       is_vk ? "runtime-created Vulkan device (enable2 + external-memory bridge)"
	           : (!is_d3d11 ? (displayxr_is_shell_mode() ? "Unity's D3D12 device (workspace/IPC same-device)"
	                                                     : "own D3D12 device")
	               : (s_ps.d3d11_bridge ? "own D3D11 device (editor bridge)"
	                                    : "zero-copy on Unity's D3D11 device")), s_ps.overlay_hwnd);
#elif defined(__APPLE__)
	ps_log("[DisplayXR-PROV] Session created (Metal client queue=%p, NSView=%p%s)\n",
	       s_ps.metal_queue, s_ps.overlay_hwnd,
	       s_ps.overlay_hwnd ? "" : " — runtime self-hosted window");
#elif defined(__ANDROID__)
	ps_log("[DisplayXR-PROV] Session created (runtime-created Vulkan device, enable2 + "
	       "external-memory bridge; %s)\n",
	       s_android_surface_bound ? "provider-owned SurfaceView bound (XR_DXR_android_surface_binding)"
	                               : "runtime-hosted surface");
#else
	ps_log("[DisplayXR-PROV] Session created (runtime-created Vulkan device, enable2 + "
	       "external-memory bridge; runtime self-hosted window)\n");
#endif

	// --- LOCAL reference space ---
	XrReferenceSpaceCreateInfo rsci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
	rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	rsci.poseInReferenceSpace.orientation = XrQuaternionf{0, 0, 0, 1};
	rsci.poseInReferenceSpace.position = XrVector3f{0, 0, 0};
	if (XR_FAILED(s_ps.pfn_create_reference_space(s_ps.session, &rsci, &s_ps.local_space))) {
		ps_log("[DisplayXR-PROV] xrCreateReferenceSpace failed\n");
		s_ps.local_space = XR_NULL_HANDLE;
	}
	// Hand trackers hang off the session AND locate in this space (the views' space),
	// so they are bound only now, after both exist.
	ps_hand_rig_reset(); // no view located in this session yet
	dxr_hands_on_session_created(s_ps.session, s_ps.local_space, s_ps.system_hand_tracking);
	// Controllers: action spaces in the same LOCAL space, then the one-per-session attach.
	dxr_input_on_session_created(s_ps.session, s_ps.local_space);

	ps_enumerate_modes();

	// Present path = the runtime presents its woven output to a window (no shared texture bound):
	// undocked editor window + every built player. Drives the sRGB-swapchain gamma fix in
	// ps_create_swapchain (s_probe_handle is a file-static declared later, so latch it here).
	// macOS has no texture-mode shared texture (Editor+Windows-only), so it is always present path.
#ifdef _WIN32
	s_sc_present_path = (s_probe_handle == NULL);
#else
	s_sc_present_path = 1;
#endif

	// Swapchain is created on session-ready (deferred), but attempt early too.
	ps_create_swapchain();

	s_ps.running = 1;
	// Desktop-capture waiters may poll from now on (see ps_pump_for_waiter).
	ps_pump_enable(1);
	dxr_desktop_set_waiter_pump(ps_pump_for_waiter);
	s_session_serial_bump();
	ps_log("[DisplayXR-PROV] Session start OK\n");
	return 1;
}

// ============================================================================
// Depth-aware cursor (XR_DXR_cursor_depth, ADR-046 + Amendments 2 and 3)
// ============================================================================
//
// The RUNTIME draws the cursor (spec v5); this provider only (1) chains the per-frame
// request on the main locate - hint + draw request + optional margin + optional
// measured-disparity source - (2) reads willDraw back, and (3) hides the OS cursor
// over its overlay exactly while it is true. The app's side lives in C#
// (DisplayXRCursorDepth): opt-in, the depth source, the pointer, and - for APP_POINT -
// the hit points it found along the footprint rays this module hands it.
//
// Section 0 (zero cost unless asked): with the feature off, ps_cursor_chain returns
// before touching either chain, and nothing else here runs per frame.
//
// Threads: the config + pointer + hits are written on Unity's main thread
// (dxr_prov_cursor_*), the chain / readback run on the graphics thread inside
// dxr_prov_begin_frame. Everything shared goes through s_cur_mutex; the critical
// sections copy a few dozen bytes. File statics, not s_ps fields: the app opts in
// once and the session RESTARTS on dock<->undock (s_ps is memset there).

static std::mutex s_cur_mutex;
static struct {
	int   enabled;
	int   source;      // dxr_cursor::Source
	float margin;      // eye baselines; <= 0 = the runtime default
	int   pointer_valid;
	float mouse_x, mouse_y, screen_w, screen_h; // Unity screen px, origin bottom-left
	uint32_t hit_count;                          // APP_POINT hits, UNITY world
	dxr_cursor::Vec3 hits[dxr_cursor::kFootprintMaxRays];
	// Published by the graphics thread after each locate: the outer views (locate
	// space) for next frame's footprint rays, and whether locate space == Unity world
	// with Z negated (a DisplayXR rig pushed its pose).
	dxr_cursor::View views[2];
	int   view_count;
	int   views_unity_ok;
	// Outputs.
	int   chained;     // the last locate carried a hint
	int   will_draw;   // ... and the runtime said it will draw
	float disparity;   // filtered placement disparity (diagnostic)
} s_cur;
static int s_cur_hidden_os = 0;        // graphics thread: last hide state pushed to the overlay
static int s_cur_logged_transitions = 0;
static int s_cur_logged_no_rig = 0;

// Everything the runtime reads during ONE xrLocateViews: lives on the caller's stack
// for the duration of that call.
struct PsCursorFrame {
	XrCursorDepthHintDXR      hint;
	XrCursorDepthDrawInfoDXR  draw;
	XrCursorDepthOptionsDXR   options;
	XrCursorDepthSourceDXR    source;
	XrCursorDepthDrawStateDXR draw_state;
	XrCursorDepthPlacementDXR placement;
	int chained;
};

static void ps_cursor_set_os_hidden(int hidden)
{
	if (hidden == s_cur_hidden_os) return;
	s_cur_hidden_os = hidden;
#ifdef _WIN32
	displayxr_set_overlay_cursor_hidden(hidden);
#endif
}

// Session stop: the next session starts from "not drawn", with the OS cursor back.
static void ps_cursor_session_reset(void)
{
	ps_cursor_set_os_hidden(0);
	std::lock_guard<std::mutex> lk(s_cur_mutex);
	s_cur.chained = 0;
	s_cur.will_draw = 0;
	s_cur.view_count = 0;
}

// Linux: Unity's pointer and Screen.* are LOGICAL px on a scaled native-Wayland output
// (client px / scale), while an app zone rect is in the window's client px. Bring the
// pointer into client px before a zone-scoped mapping. Windows and macOS: unchanged.
static void ps_cursor_pointer_to_client_px(int app_zone, float *mx, float *my, float *sw, float *sh)
{
#if defined(__linux__) && !defined(__ANDROID__)
	if (!app_zone) return;
	const uint64_t v = s_live_window_px.load();
	dxr_cursor::screen_to_client_px((float)(uint32_t)(v >> 32), (float)(uint32_t)(v & 0xffffffffu), mx, my, sw, sh);
#else
	(void)app_zone; (void)mx; (void)my; (void)sw; (void)sh;
#endif
}

// Is the pointer over the app's window? Over the click-through part of a transparent
// overlay it is over whatever lies behind, and the OS draws that cursor at once, so a
// runtime-drawn one would show as a second cursor while its depth sinks. Unity's own
// pointer position cannot tell: it stops at the last point inside the input region.
// Native Wayland reports pointer enter/leave; X11 mode asks the X server where the
// pointer is and checks it against the window's input region. Elsewhere (and when it
// cannot tell) the pointer counts as over the window, as before.
static int ps_cursor_pointer_over_app(void)
{
#if defined(__linux__) && !defined(__ANDROID__)
	return (s_ps.wl_weave ? dxr_wl_pointer_inside() : displayxr_linux_pointer_in_input_region()) != 0;
#else
	return 1;
#endif
}

/// Before xrLocateViews: prepend the cursor structs, exactly the layout
/// dxr::CursorDepth::chain uses -
///   li     -> hint -> draw [-> options] [-> source] -> (previous li.next)
///   vstate -> drawState -> placement -> (previous vstate.next)
/// @return 1 when a hint was chained.
static int ps_cursor_chain(PsCursorFrame *f, XrViewLocateInfo *li, XrViewState *vs)
{
	f->chained = 0;
	if (s_ps.cursor_depth_version == 0) return 0;

	int enabled, source, pointer_valid, views_unity_ok;
	float margin, mx, my, sw, sh;
	uint32_t hit_count;
	dxr_cursor::Vec3 hits[dxr_cursor::kFootprintMaxRays];
	dxr_cursor::Quat view_q = {0, 0, 0, 1};
	{
		std::lock_guard<std::mutex> lk(s_cur_mutex);
		enabled = s_cur.enabled;
		if (!enabled) {
			s_cur.chained = 0;
			s_cur.will_draw = 0;
		}
		source = s_cur.source;
		margin = s_cur.margin;
		pointer_valid = s_cur.pointer_valid;
		mx = s_cur.mouse_x; my = s_cur.mouse_y; sw = s_cur.screen_w; sh = s_cur.screen_h;
		hit_count = s_cur.hit_count;
		for (uint32_t i = 0; i < hit_count; i++) hits[i] = s_cur.hits[i];
		views_unity_ok = s_ps.display_pose_set;
		if (s_cur.view_count >= 1) view_q = s_cur.views[0].orientation;
	}
	if (!enabled || !dxr_cursor::chain_allowed(s_ps.cursor_depth_version, source)) {
		ps_cursor_set_os_hidden(0);
		return 0;
	}

	// Pointer -> canvas UV. A locate on an APP-authored zone frames that zone, so the
	// UV is zone-relative; any other locate (full window, the editor's pane-glue zone,
	// the texture-mode forced zone) frames what Unity renders to the screen.
	if (pointer_valid && !ps_cursor_pointer_over_app()) pointer_valid = 0;
	const int app_zone = (s_app_zone_valid && ps_zone_active()) ? 1 : 0;
	ps_cursor_pointer_to_client_px(app_zone, &mx, &my, &sw, &sh);
	dxr_cursor::Vec2 uv;
	if (!pointer_valid ||
	    !dxr_cursor::screen_to_canvas_uv(mx, my, sw, sh, app_zone, (float)s_app_zone_x,
	                                     (float)s_app_zone_y, (float)s_app_zone_w,
	                                     (float)s_app_zone_h, &uv) ||
	    !dxr_cursor::uv_in_canvas(uv)) {
		// Off the canvas: no request this frame (and so no runtime cost).
		std::lock_guard<std::mutex> lk(s_cur_mutex);
		s_cur.chained = 0;
		s_cur.will_draw = 0;
		return 0;
	}

	f->hint = {XR_TYPE_CURSOR_DEPTH_HINT_DXR};
	f->hint.cursorUV = XrVector2f{uv.x, uv.y};
	f->hint.cursorHeight = 0.0f; // the runtime default (0.03 of the canvas height)
	f->hint.hasContent = XR_FALSE;
	const void *tail = li->next;
	if (source == dxr_cursor::SOURCE_MEASURED) {
		f->source = {XR_TYPE_CURSOR_DEPTH_SOURCE_DXR};
		f->source.source = XR_CURSOR_DEPTH_SOURCE_MEASURED_DISPARITY_DXR;
		f->source.next = tail;
		tail = &f->source;
	} else {
		// APP_POINT: the C# side cast the footprint rays and handed us UNITY-world hits.
		// Locate space is Unity world (Z negated) only when a rig pushed its pose; without
		// one there is no defined mapping, so the cursor stays on the plane (OS cursor).
		if (hit_count > 0 && views_unity_ok) {
			dxr_cursor::Vec3 oxr[dxr_cursor::kFootprintMaxRays];
			for (uint32_t i = 0; i < hit_count; i++) oxr[i] = dxr_cursor::flip_z(hits[i]);
			dxr_cursor::Vec3 nearest;
			if (dxr_cursor::nearest_hit(oxr, hit_count, view_q, &nearest)) {
				f->hint.hasContent = XR_TRUE;
				f->hint.nearestPoint = XrVector3f{nearest.x, nearest.y, nearest.z};
			}
		} else if (hit_count > 0 && !s_cur_logged_no_rig) {
			s_cur_logged_no_rig = 1;
			ps_log("[DisplayXR-PROV] cursor_depth: AppPoint hits ignored - no DisplayXR rig "
			       "(DisplayXRDisplay/DisplayXRCamera) is pushing a pose, so Unity world has no "
			       "defined mapping to the locate space. Use Source=Measured, or add a rig.\n");
		}
	}
	if (margin > 0.0f && s_ps.cursor_depth_version >= 3) {
		f->options = {XR_TYPE_CURSOR_DEPTH_OPTIONS_DXR};
		f->options.anchorMode = XR_CURSOR_DEPTH_ANCHOR_MODE_HYBRID_DXR;
		f->options.margin = margin;
		f->options.next = tail;
		tail = &f->options;
	}
	f->draw = {XR_TYPE_CURSOR_DEPTH_DRAW_INFO_DXR};
	f->draw.image = XR_NULL_HANDLE; // the runtime's default look: the user's own OS cursor
	f->draw.sizeMeters = 0.0f;      // ... at the OS cursor's size
#if defined(__linux__) && !defined(__ANDROID__)
	// The Linux runtime cannot mirror the OS cursor yet: it draws its own arrow at backing
	// scale 1.0, half the OS cursor on a 200 % output. Native Wayland: ask for the OS
	// cursor's size instead, its nominal size (XCURSOR_SIZE, else GNOME's default 24 pt)
	// at the window's output scale, on the panel's pixel pitch.
	if (s_ps.wl_weave && s_ps.display_info.is_valid && s_ps.display_info.pixel_height > 0 &&
	    s_ps.display_info.height_m > 0.0f) {
		const double scale = dxr_wl_ui_scale();
		if (scale > 1.0) {
			static int s_cursor_pt = 0;
			if (s_cursor_pt == 0) {
				const char *e = getenv("XCURSOR_SIZE");
				s_cursor_pt = (e && atoi(e) > 0) ? atoi(e) : 24;
			}
			f->draw.sizeMeters = (float)(s_cursor_pt * scale * s_ps.display_info.height_m /
			                             s_ps.display_info.pixel_height);
		}
	}
#endif
	f->draw.visible = XR_TRUE;
	f->draw.next = tail;
	tail = &f->draw;
	f->hint.next = tail;
	li->next = &f->hint;

	f->placement = {XR_TYPE_CURSOR_DEPTH_PLACEMENT_DXR};
	f->placement.next = vs->next;
	f->draw_state = {XR_TYPE_CURSOR_DEPTH_DRAW_STATE_DXR};
	f->draw_state.next = &f->placement;
	vs->next = &f->draw_state;
	f->chained = 1;
	return 1;
}

/// After xrLocateViews: publish willDraw + the outer views, and hide/show the OS
/// cursor over the overlay on transitions. Also runs (to record the views) when no hint
/// was chained, so the first frame after the pointer enters has footprint rays.
static void ps_cursor_after_locate(const PsCursorFrame *f, const XrView *views, uint32_t n)
{
	if (s_ps.cursor_depth_version == 0) return;
	const int will = (f->chained && f->draw_state.willDraw == XR_TRUE) ? 1 : 0;
	int was;
	{
		std::lock_guard<std::mutex> lk(s_cur_mutex);
		if (!s_cur.enabled && !s_cur.chained && !s_cur.will_draw && !f->chained) {
			s_cur.view_count = 0;
			return; // feature off: nothing to publish
		}
		was = s_cur.will_draw;
		s_cur.chained = f->chained;
		s_cur.will_draw = will;
		s_cur.disparity = f->chained ? f->placement.disparity : 0.0f;
		s_cur.views_unity_ok = s_ps.display_pose_set;
		s_cur.view_count = 0;
		if (views != NULL && n >= 2) {
			const XrView *outer[2] = {&views[0], &views[n - 1]};
			for (int k = 0; k < 2; k++) {
				dxr_cursor::View &v = s_cur.views[k];
				v.position = {outer[k]->pose.position.x, outer[k]->pose.position.y, outer[k]->pose.position.z};
				v.orientation = {outer[k]->pose.orientation.x, outer[k]->pose.orientation.y,
				                 outer[k]->pose.orientation.z, outer[k]->pose.orientation.w};
				v.angle_left = outer[k]->fov.angleLeft;
				v.angle_right = outer[k]->fov.angleRight;
				v.angle_up = outer[k]->fov.angleUp;
				v.angle_down = outer[k]->fov.angleDown;
			}
			s_cur.view_count = 2;
		}
	}
	ps_cursor_set_os_hidden(will);
	if (will != was && s_cur_logged_transitions < 16) {
		s_cur_logged_transitions++;
		ps_log("[DisplayXR-PROV] cursor_depth: willDraw %d -> %d (disparity %.4f)%s\n", was, will,
		       f->chained ? f->placement.disparity : 0.0f,
		       s_cur_logged_transitions == 16 ? " - further transitions not logged" : "");
	}
}

void dxr_prov_cursor_configure(int enabled, int source, float margin)
{
	int log_it = 0;
	{
		std::lock_guard<std::mutex> lk(s_cur_mutex);
		log_it = (enabled != s_cur.enabled || source != s_cur.source);
		s_cur.enabled = enabled ? 1 : 0;
		s_cur.source = source;
		s_cur.margin = margin;
		if (!enabled) {
			s_cur.hit_count = 0;
			s_cur.pointer_valid = 0;
		}
	}
	// Auto switches between app-point and measured when the depth readback comes and
	// goes; log the first few configuration changes only.
	static int s_cfg_logs = 0;
	if (log_it && s_cfg_logs < 16 && ++s_cfg_logs)
		ps_log("[DisplayXR-PROV] cursor_depth: %s, source=%s, margin=%.4f (runtime spec v%u)\n",
		       enabled ? "ENABLED" : "disabled", source == dxr_cursor::SOURCE_MEASURED ? "measured" : "app-point",
		       margin, s_ps.cursor_depth_version);
}

void dxr_prov_cursor_set_pointer(int valid, float mouse_x, float mouse_y, float screen_w, float screen_h)
{
	std::lock_guard<std::mutex> lk(s_cur_mutex);
	s_cur.pointer_valid = valid ? 1 : 0;
	s_cur.mouse_x = mouse_x;
	s_cur.mouse_y = mouse_y;
	s_cur.screen_w = screen_w;
	s_cur.screen_h = screen_h;
}

void dxr_prov_cursor_set_hits(const float *xyz, uint32_t count)
{
	std::lock_guard<std::mutex> lk(s_cur_mutex);
	if (xyz == NULL) count = 0;
	if (count > dxr_cursor::kFootprintMaxRays) count = dxr_cursor::kFootprintMaxRays;
	for (uint32_t i = 0; i < count; i++) s_cur.hits[i] = {xyz[3 * i], xyz[3 * i + 1], xyz[3 * i + 2]};
	s_cur.hit_count = count;
}

uint32_t dxr_prov_cursor_get_footprint_rays(float *out, uint32_t max_rays)
{
	dxr_cursor::View views[2];
	int view_count, unity_ok, pointer_valid, app_zone;
	float mx, my, sw, sh;
	{
		std::lock_guard<std::mutex> lk(s_cur_mutex);
		view_count = s_cur.view_count;
		unity_ok = s_cur.views_unity_ok;
		pointer_valid = s_cur.pointer_valid;
		mx = s_cur.mouse_x; my = s_cur.mouse_y; sw = s_cur.screen_w; sh = s_cur.screen_h;
		views[0] = s_cur.views[0];
		views[1] = s_cur.views[1];
	}
	if (out == NULL || max_rays == 0 || view_count < 2 || !unity_ok || !pointer_valid) return 0;
	app_zone = (s_app_zone_valid && ps_zone_active()) ? 1 : 0;
	ps_cursor_pointer_to_client_px(app_zone, &mx, &my, &sw, &sh);
	dxr_cursor::Vec2 uv;
	if (!dxr_cursor::screen_to_canvas_uv(mx, my, sw, sh, app_zone, (float)s_app_zone_x,
	                                     (float)s_app_zone_y, (float)s_app_zone_w,
	                                     (float)s_app_zone_h, &uv) ||
	    !dxr_cursor::uv_in_canvas(uv))
		return 0;
	dxr_cursor::Ray rays[dxr_cursor::kFootprintMaxRays];
	uint32_t n = dxr_cursor::footprint_rays(views, 2, uv, dxr_cursor::kDefaultCursorHeight, rays);
	if (n > max_rays) n = max_rays;
	for (uint32_t i = 0; i < n; i++) {
		// Locate space -> Unity world: the same Z negation, on the point and the direction.
		const dxr_cursor::Vec3 o = dxr_cursor::flip_z(rays[i].origin);
		const dxr_cursor::Vec3 d = dxr_cursor::flip_z(rays[i].dir);
		out[6 * i + 0] = o.x; out[6 * i + 1] = o.y; out[6 * i + 2] = o.z;
		out[6 * i + 3] = d.x; out[6 * i + 4] = d.y; out[6 * i + 5] = d.z;
	}
	return n;
}

int dxr_prov_cursor_get_canvas_uv(float *out_u, float *out_v)
{
	int valid;
	float mx, my, sw, sh;
	{
		std::lock_guard<std::mutex> lk(s_cur_mutex);
		valid = s_cur.pointer_valid;
		mx = s_cur.mouse_x; my = s_cur.mouse_y; sw = s_cur.screen_w; sh = s_cur.screen_h;
	}
	if (!valid) return 0;
	const int app_zone = (s_app_zone_valid && ps_zone_active()) ? 1 : 0;
	ps_cursor_pointer_to_client_px(app_zone, &mx, &my, &sw, &sh);
	dxr_cursor::Vec2 uv;
	if (!dxr_cursor::screen_to_canvas_uv(mx, my, sw, sh, app_zone, (float)s_app_zone_x, (float)s_app_zone_y,
	                                     (float)s_app_zone_w, (float)s_app_zone_h, &uv) ||
	    !dxr_cursor::uv_in_canvas(uv))
		return 0;
	if (out_u) *out_u = uv.x;
	if (out_v) *out_v = uv.y;
	return 1;
}

int dxr_prov_cursor_get_eye(DxrProvCursorEye *out)
{
	if (out == NULL) return 0;
	memset(out, 0, sizeof(*out));
	if (!s_ps.running || !s_ps.display_pose_set || s_ps.view_count < 1 || !s_ps.views[0].valid) return 0;
	const DxrProvView &v = s_ps.views[0];
	for (int i = 0; i < 3; i++) out->position[i] = v.position[i];
	for (int i = 0; i < 4; i++) out->orientation[i] = v.orientation[i];
	dxr_prov_build_projection(v.fov, out->projection); // exactly what PopulateNextFrameDesc hands Unity
	uint32_t scW = 0, scH = 0, scArr = 0, scImgs = 0, rW = 0, rH = 0;
	dxr_prov_get_swapchain_info(&scW, &scH, &scArr, &scImgs);
	dxr_prov_get_render_rect(&rW, &rH);
	out->viewport[0] = (scW > 0 && rW > 0 && rW < scW) ? (float)rW / (float)scW : 1.0f;
	out->viewport[1] = (scH > 0 && rH > 0 && rH < scH) ? (float)rH / (float)scH : 1.0f;
	out->valid = 1;
	return 1;
}

int dxr_prov_cursor_get_state(DxrProvCursorState *out)
{
	if (out == NULL) return 0;
	std::lock_guard<std::mutex> lk(s_cur_mutex);
	out->runtime_spec = s_ps.cursor_depth_version;
	out->enabled = s_cur.enabled;
	out->requested = s_cur.chained;
	out->will_draw = s_cur.will_draw;
	out->disparity = s_cur.disparity;
	return 1;
}

void dxr_prov_session_stop(void)
{
	// First: no capture waiter polls the instance this tears down (waits out one in progress).
	ps_pump_enable(0);
	s_live_window_px.store(0); // the next session measures its own window
	for (int i = 0; i < PS_MAX_WSUI; i++) {
		ProviderWsui *ws = &s_ps.wsui[i];
		if (ws->swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(ws->swapchain);
#ifdef _WIN32
		if (ws->bridge_unity)  ws->bridge_unity->Release();
		if (ws->bridge_handle) CloseHandle(ws->bridge_handle);
		if (ws->bridge_own)    ws->bridge_own->Release();
		if (ws->unity_tex)     ws->unity_tex->Release();
		if (ws->unity_tex_own) ws->unity_tex_own->Release(); // D3D11 editor bridge (NT handle closed at alloc)
#endif
	}
	if (s_ps.l2d_swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(s_ps.l2d_swapchain);
#ifdef _WIN32
	if (s_ps.l2d_bridge_unity)  s_ps.l2d_bridge_unity->Release();
	if (s_ps.l2d_bridge_handle) CloseHandle(s_ps.l2d_bridge_handle);
	if (s_ps.l2d_bridge_own)    s_ps.l2d_bridge_own->Release();
	if (s_ps.l2d_unity_tex)     s_ps.l2d_unity_tex->Release();
	if (s_ps.l2d_unity_tex_own) s_ps.l2d_unity_tex_own->Release(); // D3D11 editor bridge
#endif
	for (uint32_t i = 0; i < PS_MAX_ZONES - 1; i++) {
		ProviderExtraZone *z = &s_ps.extra_zones[i];
		if (z->swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(z->swapchain);
#ifdef _WIN32
		if (z->bridge_unity) z->bridge_unity->Release();
		if (z->bridge_handle) CloseHandle(z->bridge_handle);
		if (z->bridge_own) z->bridge_own->Release();
		if (z->unity_tex) z->unity_tex->Release();
		if (z->unity_tex_own) z->unity_tex_own->Release(); // D3D11 editor bridge (NT handle closed at alloc)
		for (int e = 0; e < 2; e++) {
			if (z->bridge_unity_eye[e]) z->bridge_unity_eye[e]->Release();
			if (z->bridge_handle_eye[e]) CloseHandle(z->bridge_handle_eye[e]);
			if (z->bridge_own_eye[e]) z->bridge_own_eye[e]->Release();
		}
#endif
	}
	ps_probe_cleanup(); // weave-to-texture PROBE shared texture + handle (experiment)
	if (s_ps.swapchain && s_ps.pfn_destroy_swapchain) s_ps.pfn_destroy_swapchain(s_ps.swapchain);
#if defined(ENABLE_VULKAN)
	// Vulkan (#247/#249): drop the bridges BEFORE xrDestroySession, while their device is
	// still current for the session. Unity's own objects are only dereferenced, never
	// destroyed. No-op on the D3D paths.
	if (s_ps.graphics_api == DXR_GFX_VULKAN) dxr_pvk_destroy();
#endif
	dxr_mcp_on_session_destroying();
	dxr_desktop_on_session_destroying();
	dxr_hands_on_session_destroying(); // destroys the trackers under its lock, before the session goes
	dxr_input_on_session_destroying(); // action spaces + action set, under its lock, before the session goes
	if (s_ps.session && s_ps.session_ready && s_ps.pfn_end_session) s_ps.pfn_end_session(s_ps.session);
#if defined(__ANDROID__)
	dxr_android_on_session_end(); // the UI thread must stop calling into this session first
#endif
	if (s_ps.session && s_ps.pfn_destroy_session) s_ps.pfn_destroy_session(s_ps.session);
	if (s_ps.instance && s_ps.pfn_destroy_instance) s_ps.pfn_destroy_instance(s_ps.instance);
#if defined(ENABLE_VULKAN)
	// ...and the enable2 device + instance only now: the runtime's compositor, repaint
	// thread included, uses them until the session is gone (DisplayXR/displayxr-runtime#1779).
	if (s_ps.graphics_api == DXR_GFX_VULKAN) dxr_pvk_destroy_device();
#endif
#if defined(__linux__) && !defined(__ANDROID__)
	// The runtime's surface on the weave sub-surface went with the session.
	if (s_ps.wl_weave) dxr_wl_weave_destroy();
	s_ps.wl_weave = 0;
#endif

#ifdef _WIN32
	// Bridge + cross-device fence + own-device resources.
	ps_realloc_grave_flush(); // deferred realloc generation (#740 resize crash)
	if (s_ps.shared_fence_unity)  s_ps.shared_fence_unity->Release();
	if (s_ps.shared_fence_handle) CloseHandle(s_ps.shared_fence_handle);
	if (s_ps.shared_fence_own)    s_ps.shared_fence_own->Release();
	if (s_ps.bridge_unity)    s_ps.bridge_unity->Release();
	if (s_ps.bridge_handle)   CloseHandle(s_ps.bridge_handle);
	if (s_ps.bridge_own)      s_ps.bridge_own->Release();
	for (int e = 0; e < 2; e++) {
		if (s_ps.bridge_unity_eye[e])  s_ps.bridge_unity_eye[e]->Release();
		if (s_ps.bridge_handle_eye[e]) CloseHandle(s_ps.bridge_handle_eye[e]);
		if (s_ps.bridge_own_eye[e])    s_ps.bridge_own_eye[e]->Release();
	}
	if (s_ps.own_fence_event) CloseHandle(s_ps.own_fence_event);
	if (s_ps.own_fence)       s_ps.own_fence->Release();
	if (s_ps.own_cmd_list)    s_ps.own_cmd_list->Release();
	if (s_ps.own_cmd_alloc)   s_ps.own_cmd_alloc->Release();
	if (s_ps.own_queue)       s_ps.own_queue->Release();
	if (s_ps.own_device)      s_ps.own_device->Release();

	// D3D11 (#195): primary SPI bridge + MultiPass per-eye targets + shared fence + own
	// device/context. (Texture NT handles were closed at alloc; the FENCE handle below IS
	// still open.) The zero-copy MultiPass per-eye targets live in d3d11_bridge_unity_eye[]
	// (own side NULL) and are released by the same loop.
	if (s_ps.d3d11_bridge_unity)  s_ps.d3d11_bridge_unity->Release();
	if (s_ps.d3d11_bridge_own)    s_ps.d3d11_bridge_own->Release();
	for (int e = 0; e < 2; e++) {
		if (s_ps.d3d11_bridge_unity_eye[e]) s_ps.d3d11_bridge_unity_eye[e]->Release();
		if (s_ps.d3d11_bridge_own_eye[e])   s_ps.d3d11_bridge_own_eye[e]->Release();
	}
	if (s_ps.d3d11_fence_unity)   s_ps.d3d11_fence_unity->Release();
	if (s_ps.d3d11_fence_handle)  CloseHandle(s_ps.d3d11_fence_handle); // fence handle IS an NT handle
	if (s_ps.d3d11_fence_own)     s_ps.d3d11_fence_own->Release();
	if (s_ps.own_d3d11_context)   s_ps.own_d3d11_context->Release();
	if (s_ps.own_d3d11_device)    s_ps.own_d3d11_device->Release();
	// D3D11 zero-copy (#195): we don't own Unity's device, but GetImmediateContext AddRef'd.
	if (s_ps.unity_d3d11_context) s_ps.unity_d3d11_context->Release();
#endif // _WIN32
#ifdef __APPLE__
	// Metal (#204): release everything the glue retained (session queue, shared
	// event, per-eye targets). The device is Unity's — never released.
	dxr_prov_metal_teardown();
#endif

	// Intentionally do NOT FreeLibrary(runtime_lib): background threads may still
	// reference it (matches the standalone's deliberate leak).
	void *lib = s_ps.runtime_lib;
	ps_free_content_mask();
	ps_cursor_session_reset();
	dxr_tt_on_session_stopped(); // (#471) the pushed rect survives; the decision does not
	memset(&s_ps, 0, sizeof(s_ps));
	s_ps.runtime_lib = lib;
}

int dxr_prov_session_is_running(void) { return s_ps.running; }
// Incremented once per successful dxr_prov_session_start; a file static so the
// session-stop memset never resets it (see the header).
static std::atomic<uint32_t> s_session_serial{0};
uint32_t dxr_prov_session_serial(void) { return s_session_serial.load(); }
static void s_session_serial_bump(void) { s_session_serial++; }

// #223 follow-up: DXR_PROV_EXIT_REQUESTED once the runtime signals the app to terminate
// (session EXITING — e.g. the shell's workspace exit request). The C# driver polls this and
// calls Application.Quit(); a native app just exits its loop, a Unity app must be told.
// DXR_PROV_EXIT_LOST after a session or instance loss (ps_mark_session_lost).
int dxr_prov_exit_requested(void) { return s_ps.exit_requested; }

// The session (or the whole instance) is gone or going: LOSS_PENDING, the instance-loss
// event, or XR_ERROR_SESSION_LOST / XR_ERROR_INSTANCE_LOST from a frame call. Stop using
// it - no more frames, events or xrEndSession - and latch DXR_PROV_EXIT_LOST, on which
// the C# driver stops the subsystem (GfxStop destroys the session and the instance, which
// is what the spec asks for after a loss) and the app goes on in 2D. An EXITING already
// latched wins: the runtime asked the app to quit first.
static void ps_mark_session_lost(const char *why, int result)
{
	if (s_ps.running)
		ps_log("[DisplayXR-PROV] session lost (%s, r=%d) -> no more frames; the app falls back to 2D\n",
		       why, result);
	if (!s_ps.exit_requested) s_ps.exit_requested = DXR_PROV_EXIT_LOST;
	s_ps.running = 0;
	s_ps.session_ready = 0;
}

// A frame call failed: a loss stops the session, anything else is per-frame as before.
static void ps_check_lost(XrResult r, const char *where)
{
	if (r == XR_ERROR_SESSION_LOST || r == XR_ERROR_INSTANCE_LOST) ps_mark_session_lost(where, (int)r);
}

// Render-mode gate (#166 task #8). C# decides SPI vs MultiPass from the active
// render pipeline (URP+Win+D3D12 → SPI; BiRP/other → MultiPass — SPI renders
// opaque geometry wrong on BiRP) and pushes it before the session starts.
void dxr_prov_set_single_pass(int enable)
{
	s_ps.single_pass = enable ? 1 : 0;
	s_ps.single_pass_set = 1;
	ps_log("[DisplayXR-PROV] render mode: %s\n",
	       s_ps.single_pass ? "Single-Pass-Instanced (SPI)" : "MultiPass (2 pass x 1)");
}

// Effective mode. Default = SPI (1) when C# never set one, preserving the
// pre-gating behavior.
int dxr_prov_get_single_pass(void) { return s_ps.single_pass_set ? s_ps.single_pass : 1; }

// (#173) Dedicated-window weave target for editor Play Mode. A plain file-static
// (NOT part of s_ps) so it is untouched by the session_start memset — the loader
// sets it once before the subsystem starts and the display-provider TU reads it in
// LifecycleStart/GfxStart.
static int s_prov_dedicated_window = 0;
void dxr_prov_set_dedicated_window(int enable)
{
	s_prov_dedicated_window = enable ? 1 : 0;
	ps_log("[DisplayXR-PROV] dedicated window (editor): %d\n", s_prov_dedicated_window);
}
int dxr_prov_get_dedicated_window(void) { return s_prov_dedicated_window; }

// Glue-to-GameView (Task (a)): reposition the dedicated editor weave window so its
// client rect exactly covers the Unity Game view's on-screen region. In texture mode
// the runtime derives BOTH window-relative Kooima framing AND the weaver's lenticular
// phase from this window's screen geometry (win_binding.windowHandle) — but the woven
// output is now shown by the mirror-blit inside the Game tab, not in this window. By
// gluing the window's client rect to the Game view rect, that geometry becomes correct
// with zero runtime change, and the forced full-window zone (client-sized) makes the
// weave canvas == the Game view size so the mirror srcRect follows.
//
// The window never presents in texture mode, so we make it invisible-in-practice:
// strip the chrome (WS_POPUP → client rect == window rect == Game view rect), drop
// WS_EX_TOPMOST, and push it to the BOTTOM of the z-order so the editor window (which
// always contains the Game view region) fully occludes it. It stays a normal visible
// window to the OS, so the runtime's position tracking is unaffected.
// Called each frame from C# (editor + probe only). x,y = screen px (top-left origin),
// w,h = Game view size in px. w<=0||h<=0 is ignored.
void dxr_prov_set_initial_gameview_rect(int x, int y, int w, int h)
{
	s_init_gv_x = x; s_init_gv_y = y;
	s_init_gv_w = (w > 0) ? w : 0;
	s_init_gv_h = (h > 0) ? h : 0;
	ps_log("[DisplayXR-PROV] initial gameview rect stashed: (%d,%d %dx%d)\n", x, y, w, h);
}

int dxr_prov_get_initial_gameview_rect(int *x, int *y, int *w, int *h)
{
	if (x) *x = s_init_gv_x;
	if (y) *y = s_init_gv_y;
	if (w) *w = s_init_gv_w;
	if (h) *h = s_init_gv_h;
	return (s_init_gv_w > 0 && s_init_gv_h > 0) ? 1 : 0;
}

// The dedicated weave window is BORN WS_POPUP at the Game-view rect
// (dxr_prov_set_initial_gameview_rect, before session start). It must NOT be
// RESTYLED while the Dimenco SR weaver is live: any SetWindowPos(..., SWP_FRAMECHANGED)
// on the bound HWND fires a WM_NCCALCSIZE that trips the weaver's WndProc subclass and
// permanently collapses the weave to a single view (view0) — the "stereo for one frame
// then flat mono" bug (#727). Root-caused with a fence-synced post-weave/post-composite
// dual tap + an A/B on this push (zero window ops = stereo every frame; a single
// SWP_FRAMECHANGED push = mono from that frame on). PLAIN move/resize (no frame recalc)
// is weaver-safe — proven across dozens of scripted mid-session re-glues — so the
// follow below moves/resizes on change but never passes SWP_FRAMECHANGED.
//
// GameView follow (DEFAULT ON in texture-probe mode, #727 follow-up): when the Game
// view moves/resizes (drag, dock/undock, maximize) the weave window follows with a
// plain move+resize — SWP_FRAMECHANGED is NEVER used (a frame recalc on the SR-weaver-
// bound HWND permanently collapses the weave to mono, #727); plain move/resize is
// weaver-proven safe (slice-color captures across dozens of scripted re-glues).
//   (unset)                       → move + resize follow (default)
//   DISPLAYXR_PROV_GV_TRACK=0     → off (born-once no-op, the pre-follow behavior)
//   DISPLAYXR_PROV_GV_TRACK=move  → move only (SWP_NOSIZE) — isolation diagnostic
//
// NO #61 drag bracket here (tried 2026-07-12, REGRESSED steady-state phase — do not
// re-add): synthesizing WM_ENTERSIZEMOVE/WM_EXITSIZEMOVE around the follow pushes made
// the weaver's exit phase-snap re-anchor the bound window onto lenticular-aligned
// pixels — correct for a window that presents its own content (#61 overlay drag), but
// it UN-GLUES this hidden reference window from the Game-view rect by a position-
// dependent few px → wrong, position-dependent phase at settle in every state except
// coincidentally-aligned ones. Silent pushes settle phase-correct (HW-verified);
// mid-drag phase tracking (drag stutter) is an open follow-up needing a different
// mechanism than the bracket.
// BINDPANE experiment (#740): when set, the session binds UNITY'S OWN Game-view pane
// window (GUIView child) instead of the dedicated proxy window — the SR SDK then
// tracks the real content window natively (GA_ROOT = Unity's container, the normal
// windowed-SR-app shape) and the zone carries the render-area offset within the
// pane's client. The plugin must NEVER SetWindowPos / restyle this window (it is
// Unity's) — dxr_prov_set_gameview_rect below guards on it.
static void *s_ext_weave_hwnd = NULL;

void dxr_prov_set_gameview_rect(int x, int y, int w, int h)
{
#if defined(__APPLE__)
	// macOS: GameView weave-to-texture window tracking is a Windows-only feature
	// (SetWindowPos/child-glue on the dedicated proxy window). No-op — keep the symbol.
	(void)x; (void)y; (void)w; (void)h;
#elif defined(_WIN32)
	if (s_ext_weave_hwnd) return; // BINDPANE: the bound window is UNITY'S — never touch it
	if (w <= 0 || h <= 0 || !s_ps.overlay_hwnd) return;
	// (#740) Defensive size clamp: the render area can never exceed the virtual screen —
	// a transient container-sized rect during a layout reset must not glue the window huge.
	{
		int maxw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
		int maxh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
		if (maxw > 0 && w > maxw) w = maxw;
		if (maxh > 0 && h > maxh) h = maxh;
	}
	static int s_track = -1;      // -1 unknown, 0 off, 1 move+resize, 2 move-only
	if (s_track < 0) {
		const char *e = getenv("DISPLAYXR_PROV_GV_TRACK");
		s_track = (e && e[0]) ? (e[0] == 'm' ? 2 : (atoi(e) == 1 ? 1 : 0)) : 1;
		ps_log("[DisplayXR-PROV] gameview track mode: %s%s\n",
		       s_track == 0 ? "OFF" : s_track == 2 ? "move-only" : "move+resize",
		       (e && e[0]) ? " (env)" : " (default)");
	}
	if (s_track == 0) return; // env off-switch: born-once no-op (#727-safe baseline)

	// Seed the last-rect from the BORN rect so a docked steady state (incoming == born) never
	// fires a spurious SetWindowPos — only a genuine move/resize away from born touches the HWND.
	static int s_have_last = 0, lx = 0, ly = 0, lw = 0, lh = 0;
	if (!s_have_last) { s_have_last = 1; lx = s_init_gv_x; ly = s_init_gv_y; lw = s_init_gv_w; lh = s_init_gv_h; }
	if (x == lx && y == ly && w == lw && h == lh) return; // only on actual change from born/last
	lx = x; ly = y; lw = w; lh = h;

	// Child-glue (#740): the incoming rect is SCREEN px, but the window is a WS_CHILD —
	// SetWindowPos wants coords relative to the container's client. Convert. (When the
	// container itself moves, the pane's screen pos changes but the child coord stays put,
	// so this is a no-op; only a pane move WITHIN the container repositions the child.)
	int sx = x, sy = y;
	if (displayxr_dedicated_is_childglue()) {
		int ox = 0, oy = 0;
		if (displayxr_dedicated_parent_client_origin(&ox, &oy)) { sx = x - ox; sy = y - oy; }
	}

	UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER; // NO SWP_FRAMECHANGED
	if (s_track == 2) flags |= SWP_NOSIZE; // move only
	SetWindowPos((HWND)s_ps.overlay_hwnd, NULL, sx, sy, w, h, flags);
	ps_log("[DisplayXR-PROV] gameview window track (%s): screen(%d,%d) -> pos(%d,%d) %dx%d\n",
	       s_track == 2 ? "move" : "move+resize", x, y, sx, sy, w, h);
#else
	// Linux (#249): GameView weave-to-texture window tracking is Windows-only.
	(void)x; (void)y; (void)w; (void)h;
#endif // _WIN32
}

// Transparent-background request (#166 Phase A). Set from C# BEFORE the session
// starts; the actual ALPHA_BLEND opt-in also requires the runtime to advertise it
// (probed in session_start). Preserved across the session_start memset.
void dxr_prov_set_transparent_background(int enable)
{
	s_ps.transparent_requested = enable ? 1 : 0;
	s_app_transparent_requested = s_ps.transparent_requested; // survives session restart
	ps_log("[DisplayXR-PROV] transparent background requested: %d\n", s_ps.transparent_requested);
}

int dxr_prov_wants_transparent(void) { return s_ps.transparent_requested; }

// The app's own name for xrCreateInstance (#525). Set from C# BEFORE the session starts.
// Cut to XR_MAX_APPLICATION_NAME_SIZE - 1 bytes, never inside a UTF-8 character: if the
// first byte left out is a continuation byte, back up to the start of its character.
void dxr_prov_set_app_name(const char *name_utf8)
{
	size_t n = name_utf8 ? strlen(name_utf8) : 0;
	if (n > sizeof(s_app_name) - 1) {
		n = sizeof(s_app_name) - 1;
		while (n > 0 && ((unsigned char)name_utf8[n] & 0xC0) == 0x80) n--;
	}
	if (n > 0) memcpy(s_app_name, name_utf8, n);
	s_app_name[n] = '\0';
}

// --- Zones (#166 Phase B) ---------------------------------------------------
// Define the single 3D-zone rect (client-window px, top-left origin). The locate
// chains XrDisplayZoneDXR in front of the rig and submit chains it on the
// projection layer; the swapchain is (re)sized to the zone's recommended view
// size. w<=0||h<=0 clears (full-window framing). Seed BEFORE the session starts
// (demo SubsystemRegistration) so the swapchain is born zone-sized — a later
// change only re-sizes the swapchain on the next session start (live realloc is a
// follow-up, mirroring the hook path's launch-seed model).
// Apply a rect to the LIVE zone only (no app-zone bookkeeping). Used by the
// texture-mode forced zone and the GameView converge, which derive a live rect and
// must not be mistaken for the app's authored zone.
static void ps_apply_3d_zone_rect(int32_t x, int32_t y, int32_t w, int32_t h)
{
	if (w <= 0 || h <= 0) {
		if (s_ps.zone_valid) ps_log("[DisplayXR-PROV] 3d_zone: cleared\n");
		s_ps.zone_valid = 0;
		return;
	}
	int changed = (!s_ps.zone_valid || s_ps.zone_x != x || s_ps.zone_y != y ||
	               s_ps.zone_w != w || s_ps.zone_h != h);
	s_ps.zone_x = x; s_ps.zone_y = y; s_ps.zone_w = w; s_ps.zone_h = h;
	if (s_ps.zone_id == 0) s_ps.zone_id = 1;
	s_ps.zone_valid = 1;
	if (changed) {
		ps_query_zone_rec_size();
		ps_log("[DisplayXR-PROV] 3d_zone: (%d,%d) %dx%d -> rec %ux%u\n",
		       x, y, w, h, s_ps.zone_rec_w, s_ps.zone_rec_h);
	}
}

void dxr_prov_set_3d_zone_rect(int32_t x, int32_t y, int32_t w, int32_t h)
{
	// Record the app's intent BEFORE applying — converge derives the live zone from
	// this, so it survives any number of converge passes (idempotent).
	if (w <= 0 || h <= 0) {
		s_app_zone_valid = 0;
	} else {
		s_app_zone_x = x; s_app_zone_y = y; s_app_zone_w = w; s_app_zone_h = h;
		s_app_zone_valid = 1;
	}
	ps_apply_3d_zone_rect(x, y, w, h);
}

void dxr_prov_clear_3d_zone(void)
{
	s_ps.zone_valid = 0;
	ps_log("[DisplayXR-PROV] clear_3d_zone\n");
}

// --- GameView zone convergence (Phase 1, #727 follow-up) --------------------
// C# publishes the authoritative Game-view panel PHYSICAL px here each frame
// (GetMainGameViewTargetSize x ppp). This is the ONLY reliable physical-px source:
// info.mirrorRtDesc reports LOGICAL px on a HiDPI display (879x374 at ppp=2.5), which
// wrongly shrinks the zone. The per-frame pump (dxr_prov_converge_gameview_zone)
// re-drives the forced full-window zone to it so the compositor canvas == render
// viewport pixel-exact. NO window op — the value is Scale-independent (mainSize is the
// target size, not the zoom), so magnify (absorbed by the mirror-blit downscale) drives
// no change; this converges the born size and adapts on a real tab resize.
void dxr_prov_set_panel_px(int w, int h)
{
	s_gv_panel_w = (w > 0) ? w : 0;
	s_gv_panel_h = (h > 0) ? h : 0;
}

// BINDPANE (#740): setter/getter for s_ext_weave_hwnd (declared above with the
// GV_TRACK statics — dxr_prov_set_gameview_rect guards on it). Set from C# BEFORE the
// session starts; LifecycleStart consumes it instead of creating the dedicated window.
void dxr_prov_set_external_weave_hwnd(void *hwnd)
{
	s_ext_weave_hwnd = hwnd;
	ps_log("[DisplayXR-PROV] BINDPANE: external weave HWND set: %p\n", hwnd);
}
void *dxr_prov_get_external_weave_hwnd(void) { return s_ext_weave_hwnd; }

// Zone-glue arrangement (#740/#742): publish the Game view pane's FULL screen rect.
// The weave window sits at the monitor origin (born once, never moved — no #727
// exposure, no drag re-snaps); the zone rect carries the pane position, so a Game view
// move is a pure zone x/y data update (no realloc — size unchanged) and a resize is the
// existing converge/realloc path. Called every frame from C# (editor + probe only).
void dxr_prov_set_panel_rect(int x, int y, int w, int h)
{
	s_gv_panel_x = x;
	s_gv_panel_y = y;
	s_gv_panel_w = (w > 0) ? w : 0;
	s_gv_panel_h = (h > 0) ? h : 0;
}

// Called from the per-frame pump BEFORE dxr_prov_reconcile_size. If the published panel
// px differs from the live zone, re-drive the zone (clamped to the shared woven texture
// dims) via the existing change-detected path → reconcile reallocs the swapchain/bridge,
// the submit re-chains the new zone, and the mirror srcRect remaps. Probe-mode + active
// zone only; a no-op once converged (so a steady panel triggers no realloc).
void dxr_prov_converge_gameview_zone(void)
{
	if (!s_probe_enabled || !s_ps.zone_valid) return;
	if (s_gv_panel_w <= 0 || s_gv_panel_h <= 0) return;
	// Zone-glue: the zone rect also carries the pane's screen POSITION (weave window is
	// parked at the monitor origin). Legacy window-glue publishes no position → pane
	// origin is 0,0 (the window origin carries the position).
	const int px = (s_gv_panel_x != INT32_MIN) ? s_gv_panel_x : 0;
	const int py = (s_gv_panel_y != INT32_MIN) ? s_gv_panel_y : 0;
	int x, y, w, h;
	if (s_app_zone_valid) {
		// The app authored a zone (e.g. desktop-avatar's 3D band with a 2D band above
		// it for the Local2D bubble). Converge REPOSITIONS it into the pane and never
		// redefines its extent — replacing the extent with the pane's while keeping the
		// app's offset pushes the zone past the pane bottom, which truncates the woven
		// content, shifts the lenticular phase, and swallows the 2D band.
		x = px + s_app_zone_x;
		y = py + s_app_zone_y;
		w = s_app_zone_w;
		h = s_app_zone_h;
		// Clamp to the pane — an app zone larger than the pane must not weave outside it.
		if (x < px) { w -= (px - x); x = px; }
		if (y < py) { h -= (py - y); y = py; }
		if (x + w > px + s_gv_panel_w) w = px + s_gv_panel_w - x;
		if (y + h > py + s_gv_panel_h) h = py + s_gv_panel_h - y;
	} else {
		// No app zone — the provider's own full-pane canvas (texture-mode default).
		x = px; y = py; w = s_gv_panel_w; h = s_gv_panel_h;
	}
	// Clamp to the shared woven texture (the runtime cannot weave past it).
	if (x < 0) x = 0;
	if (y < 0) y = 0;
	if (s_probe_woven_w > 0 && (uint32_t)(x + w) > s_probe_woven_w) w = (int)s_probe_woven_w - x;
	if (s_probe_woven_h > 0 && (uint32_t)(y + h) > s_probe_woven_h) h = (int)s_probe_woven_h - y;
	if (w <= 0 || h <= 0) return;
	if (x == s_ps.zone_x && y == s_ps.zone_y && w == s_ps.zone_w && h == s_ps.zone_h)
		return; // already converged — no zone churn
	ps_log("[DisplayXR-PROV] gameview zone converge: (%d,%d %dx%d) -> (%d,%d %dx%d) (panel=(%d,%d %dx%d) tex=%ux%u)\n",
	       s_ps.zone_x, s_ps.zone_y, s_ps.zone_w, s_ps.zone_h, x, y, w, h,
	       s_gv_panel_x, s_gv_panel_y, s_gv_panel_w, s_gv_panel_h,
	       s_probe_woven_w, s_probe_woven_h);
	// LIVE zone only — must NOT be recorded as the app's authored zone, or the next
	// converge would derive from its own output and the app's rect would be lost.
	ps_apply_3d_zone_rect(x, y, w, h);
}

// Multi-zone (#166 Phase B2). total_3d_zones = number of 3D zones (index 0 =
// primary, 1.. = extra). Clamped to PS_MAX_ZONES. 0/1 → no extra zones.
void dxr_prov_set_zone_count(uint32_t total_3d_zones)
{
	if (total_3d_zones > PS_MAX_ZONES) total_3d_zones = PS_MAX_ZONES;
	uint32_t extra = total_3d_zones > 1 ? total_3d_zones - 1 : 0;
	if (extra != s_ps.extra_zone_count)
		ps_log("[DisplayXR-PROV] zone count: %u 3D zone(s) (1 primary + %u extra)\n",
		       total_3d_zones ? total_3d_zones : 1, extra);
	// Deactivate any extra zones beyond the new count.
	for (uint32_t i = extra; i < PS_MAX_ZONES - 1; i++) s_ps.extra_zones[i].valid = 0;
	s_ps.extra_zone_count = extra;
	// Mirror for re-apply after a session restart (s_ps is memset at session stop).
	for (uint32_t i = extra; i < PS_MAX_ZONES - 1; i++) s_app_extra_zones[i].valid = 0;
	s_app_extra_zone_count = extra;
}

// Set 3D zone `index`'s rect (client-window px). index 0 → primary (== set_3d_zone_rect);
// index>=1 → extra zone [index-1]. Seed BEFORE session start for born-zone-sized.
void dxr_prov_set_zone(uint32_t index, uint32_t zone_id, int32_t x, int32_t y, int32_t w, int32_t h)
{
	if (index == 0) {
		dxr_prov_set_3d_zone_rect(x, y, w, h);
		if (zone_id) s_ps.zone_id = zone_id;
		return;
	}
	uint32_t ei = index - 1;
	if (ei >= PS_MAX_ZONES - 1) return;
	ProviderExtraZone *z = &s_ps.extra_zones[ei];
	if (w <= 0 || h <= 0) {
		z->valid = 0;
		s_app_extra_zones[ei].valid = 0;
		return;
	}
	z->zone_id = zone_id ? zone_id : (index + 1);
	z->rect_x = x; z->rect_y = y; z->rect_w = w; z->rect_h = h;
	z->valid = 1;
	if (ei + 1 > s_ps.extra_zone_count) s_ps.extra_zone_count = ei + 1;
	// Mirror for re-apply after a session restart (s_ps is memset at session stop).
	// Settings only, never this session's swapchain or bridges (see AppExtraZone).
	AppExtraZone *a = &s_app_extra_zones[ei];
	a->valid = 1;
	a->zone_id = z->zone_id;
	a->rect_x = x; a->rect_y = y; a->rect_w = w; a->rect_h = h;
	if (ei + 1 > s_app_extra_zone_count) s_app_extra_zone_count = ei + 1;
}

void dxr_prov_set_zone_feather(uint32_t index, float feather_px)
{
	if (index >= PS_MAX_ZONES) return;
	// Sanitize here so the submit chain stays branch-simple: negative/NaN =
	// hard (matches the runtime's own contract).
	s_app_zone_feather[index] = (feather_px > 0.0f) ? feather_px : 0.0f;
}

uint32_t dxr_prov_get_extra_zone_count(void) { return s_ps.extra_zone_count; }

// ============================================================================
// Swapchain surfacing
// ============================================================================

void dxr_prov_get_swapchain_info(uint32_t *width, uint32_t *height,
                                 uint32_t *array_size, uint32_t *image_count)
{
	if (width) *width = s_ps.sc_width;
	if (height) *height = s_ps.sc_height;
	if (array_size) *array_size = s_ps.sc_array;
	if (image_count) *image_count = s_ps.sc_image_count;
}

void *dxr_prov_get_bridge_unity_texture(uint32_t *width, uint32_t *height, uint32_t *array_size)
{
	if (width) *width = s_ps.sc_width;
	if (height) *height = s_ps.sc_height;
	if (array_size) *array_size = 2;
#if defined(ENABLE_VULKAN)
	// Vulkan (#247/#249): the Unity-side alias of the shared 2-layer bridge image.
	// See dxr_pvk_unity_image_ptr for the exact pointer convention Unity's XR
	// display path expects here — it is NOT the CreateExternalTexture convention.
	if (s_ps.graphics_api == DXR_GFX_VULKAN)
		return dxr_pvk_unity_image_ptr(-1); // SPI slot; NULL in MultiPass mode
#endif
#ifdef _WIN32
	// D3D11 editor bridge (#195): the Unity-opened side of the shared 2-slice bridge
	// (the display-provider wraps it like the D3D12 SPI bridge). Else the D3D12 bridge.
	if (s_ps.graphics_api == DXR_GFX_D3D11)
		return s_ps.d3d11_bridge ? (void *)s_ps.d3d11_bridge_unity : NULL;
	return (void *)s_ps.bridge_unity; // SPI mode; NULL in MultiPass mode
#else
	// Metal has no bridge (#204 wires per-eye targets); Linux Vulkan already
	// returned above.
	return NULL;
#endif
}

void *dxr_prov_get_bridge_unity_texture_eye(uint32_t eye, uint32_t *width, uint32_t *height)
{
	if (width) *width = s_ps.sc_width;
	if (height) *height = s_ps.sc_height;
	if (eye > 1) return NULL;
#if defined(ENABLE_VULKAN)
	// Vulkan (#247/#249): the per-eye Unity-side bridge image (see above).
	if (s_ps.graphics_api == DXR_GFX_VULKAN)
		return dxr_pvk_unity_image_ptr((int)eye); // MultiPass slots; NULL in SPI mode
#endif
#ifdef _WIN32
	// D3D11 MultiPass (#195): the Unity-side per-eye render target (editor bridge = the
	// Unity-opened shared side; zero-copy = a plain Unity texture). Else the D3D12 per-eye bridge.
	if (s_ps.graphics_api == DXR_GFX_D3D11)
		return (void *)s_ps.d3d11_bridge_unity_eye[eye];
	return (void *)s_ps.bridge_unity_eye[eye]; // MultiPass mode; NULL in SPI mode
#else
	// Metal (#204): no bridge — zero-copy MultiPass wraps the swapchain slice
	// views directly (dxr_prov_get_metal_eye_view); NULL keeps callers inert.
	return NULL;
#endif
}

int dxr_prov_get_graphics_api(void)
{
	return (int)s_ps.graphics_api;
}

int dxr_prov_d3d11_bridge_active(void)
{
#ifdef _WIN32
	return s_ps.d3d11_bridge;
#else
	return 0;
#endif
}

void *dxr_prov_get_swapchain_image_texture(uint32_t index, uint32_t *out_w,
                                           uint32_t *out_h, uint32_t *out_array)
{
	if (out_w) *out_w = s_ps.sc_width;
	if (out_h) *out_h = s_ps.sc_height;
	if (out_array) *out_array = 2; // arraySize=2 (SPI: left=slice 0, right=slice 1)
#ifdef _WIN32
	// D3D11 zero-copy only: the runtime swapchain image (ID3D11Texture2D on Unity's device),
	// wrapped directly. In editor bridge mode the images live on the OWN device — the
	// display-provider wraps the Unity-side bridge instead (dxr_prov_get_bridge_unity_texture).
	if (s_ps.graphics_api != DXR_GFX_D3D11 || s_ps.d3d11_bridge || index >= s_ps.sc_image_count) return NULL;
	return (void *)s_ps.sc_images_d3d11[index].texture;
#elif defined(__APPLE__)
	// Metal zero-copy (Phase 2 #204 fast-follow): the runtime swapchain image
	// (id<MTLTexture> on Unity's device), wrapped directly by the display provider.
	// What Unity renders into: the image, or its UNORM view for a Gamma project (#358).
	if (s_ps.graphics_api != DXR_GFX_METAL || index >= s_ps.sc_image_count) return NULL;
	return s_ps.unity_tex_metal[index];
#else
	// Linux/Vulkan (#249): the swapchain images live on the RUNTIME's session device,
	// so there is nothing here Unity could wrap — the eye bridge is the only path
	// (dxr_prov_get_bridge_unity_texture).
	(void)index;
	return NULL;
#endif
}

// ============================================================================
// Frame loop
// ============================================================================

// The regular poller's next event: first what a desktop-capture waiter took off the
// runtime's queue (ps_pump_for_waiter), in order, then the runtime's queue. s_poll_mx held.
static bool ps_next_event(XrEventDataBuffer *ev)
{
	if (!s_poll_deferred.empty()) {
		*ev = s_poll_deferred.front();
		s_poll_deferred.pop_front();
		return true;
	}
	return s_ps.pfn_poll_event(s_ps.instance, ev) == XR_SUCCESS;
}

// Never stops the session from inside the loop: it holds s_poll_mx, which session stop takes.
// Stops reading as soon as the session is no longer running (a loss or EXITING handled
// below clears s_ps.running): the events still queued behind it would otherwise make more
// calls on a session or instance that is gone before the C# driver tears it down.
void dxr_prov_poll_events(void)
{
	if (!s_ps.running || !s_ps.pfn_poll_event) return;
	std::lock_guard<std::mutex> lk(s_poll_mx);
	XrEventDataBuffer ev = {XR_TYPE_EVENT_DATA_BUFFER};
	while (s_ps.running && ps_next_event(&ev)) {
		// An agent called one of the app's MCP tools: queued for the C# main thread.
		if (dxr_mcp_handle_event(&ev)) { ev = {XR_TYPE_EVENT_DATA_BUFFER}; continue; }
		// Desktop-control action results + consent changes: queued for the C# main thread.
		if (dxr_desktop_handle_event(&ev)) { ev = {XR_TYPE_EVENT_DATA_BUFFER}; continue; }
		if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
			dxr_input_on_interaction_profile_changed(); // re-queried on the next input update
			ev = {XR_TYPE_EVENT_DATA_BUFFER};
			continue;
		}
		if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
			XrEventDataSessionStateChanged *ssc = (XrEventDataSessionStateChanged *)&ev;
			s_ps.session_state = ssc->state;
			ps_log("[DisplayXR-PROV] session state: %d\n", (int)ssc->state);
			switch (ssc->state) {
			case XR_SESSION_STATE_READY: {
				XrSessionBeginInfo bi = {XR_TYPE_SESSION_BEGIN_INFO};
				bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
				if (XR_SUCCEEDED(s_ps.pfn_begin_session(s_ps.session, &bi))) {
					s_ps.session_ready = 1;
					s_session_generation++;
					if (!s_ps.swapchain_created) ps_create_swapchain();
					ps_create_extra_zones();
				}
				break;
			}
			case XR_SESSION_STATE_STOPPING:
				s_ps.session_ready = 0;
				s_ps.pfn_end_session(s_ps.session);
				break;
			case XR_SESSION_STATE_EXITING:
				// The runtime is telling us to terminate — e.g. the shell's workspace
				// close/exit request (request_exit_by_slot) arrives as EXITING, exactly as
				// a native app (cube_handle) sees it and quits its loop. A Unity app can't
				// just exit a loop — latch this for the C# driver to call Application.Quit()
				// (#223 follow-up: the tile was ignoring the shell's close request).
				s_ps.running = 0;
				if (!s_ps.exit_requested) s_ps.exit_requested = DXR_PROV_EXIT_REQUESTED;
				ps_log("[DisplayXR-PROV] session EXITING → exit_requested (Application.Quit)\n");
				break;
			case XR_SESSION_STATE_LOSS_PENDING:
				// Not a request to quit: the runtime (or its display) is going away. The
				// app falls back to 2D instead (see ps_mark_session_lost).
				ps_mark_session_lost("session state LOSS_PENDING", 0);
				break;
			default: break;
			}
		} else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
			ps_mark_session_lost("instance LOSS_PENDING", 0);
		} else if (ev.type == XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR) {
			XrEventDataRenderingModeChangedDXR *mc = (XrEventDataRenderingModeChangedDXR *)&ev;
			// Re-enumerate so active_mode_index + per-mode tiling/scale refresh;
			// the per-frame render rect (dxr_prov_get_render_rect) then adapts with
			// NO swapchain realloc (worst-case sized). Latch for C#.
			ps_enumerate_modes();
			s_ps.active_mode_index = mc->currentModeIndex;
			s_ps.ev_mode_prev = mc->previousModeIndex;
			s_ps.ev_mode_cur = mc->currentModeIndex;
			s_ps.ev_mode_changed = 1;
			ps_log("[DisplayXR-PROV] event: rendering mode %u -> %u\n",
			       mc->previousModeIndex, mc->currentModeIndex);
		} else if (ev.type == XR_TYPE_EVENT_DATA_HARDWARE_DISPLAY_STATE_CHANGED_DXR) {
			XrEventDataHardwareDisplayStateChangedDXR *hc = (XrEventDataHardwareDisplayStateChangedDXR *)&ev;
			s_ps.ev_hw3d = hc->hardwareDisplay3D ? 1 : 0;
			s_ps.ev_hw_changed = 1;
			ps_log("[DisplayXR-PROV] event: hardware 3D -> %d\n", s_ps.ev_hw3d);
			// Couple the RENDERING mode (view count / tile config) to the hardware
			// display state (#172 P4): a light-field 2D display wants ONE view submitted;
			// 3D wants two. Apps that only toggle the hardware display mode (2d-ui's V key
			// → xrRequestDisplayMode) otherwise keep the 2-view submit → the two eyes weave
			// as if 3D on the flat screen (ghosting). If the active rendering mode's
			// hardwareDisplay3D no longer matches, request the matching enumerated mode;
			// the runtime sends RENDERING_MODE_CHANGED and the provider flips submit count
			// (and reallocs the tile to full-res 2D).
			if (s_ps.pfn_request_rendering_mode) {
				const XrDisplayRenderingModeInfoDXR *cur = ps_find_mode(s_ps.active_mode_index);
				int cur_is3d = cur ? (cur->hardwareDisplay3D ? 1 : 0) : 1;
				if (cur_is3d != s_ps.ev_hw3d) {
					for (uint32_t i = 0; i < s_ps.mode_count; i++) {
						if ((s_ps.modes[i].hardwareDisplay3D ? 1 : 0) == s_ps.ev_hw3d &&
						    s_ps.modes[i].isRequestable) {
							s_ps.pfn_request_rendering_mode(s_ps.session, s_ps.modes[i].modeIndex);
							ps_log("[DisplayXR-PROV] hw display %s -> couple rendering mode idx %u (%u-view)\n",
							       s_ps.ev_hw3d ? "3D" : "2D", s_ps.modes[i].modeIndex,
							       s_ps.modes[i].viewCount);
							break;
						}
					}
				}
			}
		} else if (ev.type == XR_TYPE_EVENT_DATA_EYE_TRACKING_STATE_CHANGED_DXR) {
			XrEventDataEyeTrackingStateChangedDXR *tc = (XrEventDataEyeTrackingStateChangedDXR *)&ev;
			s_ps.ev_track_is_tracking = tc->isTracking ? 1 : 0;
			s_ps.ev_track_mode = (int)tc->activeMode;
			s_ps.ev_track_changed = 1;
			ps_log("[DisplayXR-PROV] event: eye tracking -> %d (mode %d)\n",
			       s_ps.ev_track_is_tracking, s_ps.ev_track_mode);
		}
		ev = {XR_TYPE_EVENT_DATA_BUFFER};
	}
}

#ifdef _WIN32
static void ps_diag_preclear_bridge_green(void); // defined near submit_frame (probe)
#endif

// Longest side of the content mask handed to the runtime (XR_DXR_depth_budget v3).
// The extension caps a side at 512; the runtime resamples onto its own (much
// smaller) analysis grid anyway, so paying for more than this buys nothing.
#define DXR_CONTENT_MASK_MAX 256u

// Guards s_ps.content_mask* — written on Unity's main thread by the silhouette
// readback, read on the render thread while building xrEndFrame.
static std::mutex s_mask_mutex;

// s_ps is memset wholesale on session stop and restart, which would drop the mask
// allocation on the floor (a leak per dock<->undock cycle, and this provider restarts
// its session on every one). Free it FIRST, under the lock.
static void ps_free_content_mask(void)
{
	std::lock_guard<std::mutex> lk(s_mask_mutex);
	free(s_ps.content_mask);
	s_ps.content_mask = NULL;
	s_ps.content_mask_cap = 0;
	s_ps.content_mask_valid = 0;
	free(s_ps.content_mask_submit);
	s_ps.content_mask_submit = NULL;
	s_ps.content_mask_submit_cap = 0;
}

// Take a private copy of the current mask for this frame's xrEndFrame. Returns the
// cell count (0 = nothing to chain). See content_mask_submit for why this copies
// rather than lending the producer's buffer under a held lock.
static uint32_t ps_snapshot_content_mask(uint32_t *out_w, uint32_t *out_h)
{
	std::lock_guard<std::mutex> lk(s_mask_mutex);
	if (!s_ps.content_mask_valid || s_ps.content_mask == NULL) return 0;

	const uint32_t n = s_ps.content_mask_w * s_ps.content_mask_h;
	if (n == 0) return 0;
	if (n > s_ps.content_mask_submit_cap) {
		uint8_t *nb = (uint8_t *)realloc(s_ps.content_mask_submit, n);
		if (nb == NULL) return 0;
		s_ps.content_mask_submit = nb;
		s_ps.content_mask_submit_cap = n;
	}
	memcpy(s_ps.content_mask_submit, s_ps.content_mask, n);
	*out_w = s_ps.content_mask_w;
	*out_h = s_ps.content_mask_h;
	return n;
}


// ============================================================================
// XR_DXR_depth_budget (#318) — the runtime's advisory REAR DEPTH BUDGET.
//
// A transparent overlay composites over the live desktop. Content BEHIND the
// display plane carries positive disparity while being drawn OVER desktop pixels
// at zero disparity, and that occlusion-vs-disparity conflict is why the
// foreground clip exists at all. But it is only perceptible when the desktop right
// behind the content carries a HORIZONTAL luminance cue (text, icons, window
// edges). The runtime measures that — off the background the display processor
// already captures — and publishes a per-locate, already-ramped budget saying how
// far behind the plane this session may render right now. The plugin's whole job
// is to add that offset to the far it was already computing, and to NOT smooth it
// (app-side smoothing fights the runtime's ramp; see the extension spec §4.2).
// ============================================================================

//! Human-readable state, for the one-line-per-transition log. Never returns null.
static const char *ps_rear_budget_state_name(int state)
{
	switch (state) {
	case XR_REAR_DEPTH_BUDGET_STATE_UNRESTRICTED_OPAQUE_DXR:    return "UnrestrictedOpaque";
	case XR_REAR_DEPTH_BUDGET_STATE_UNRESTRICTED_WORKSPACE_DXR: return "UnrestrictedWorkspace";
	case XR_REAR_DEPTH_BUDGET_STATE_OPEN_DXR:                   return "Open";
	case XR_REAR_DEPTH_BUDGET_STATE_CLIPPED_BUSY_BACKGROUND_DXR: return "ClippedBusyBackground";
	case XR_REAR_DEPTH_BUDGET_STATE_CLIPPED_NO_SOURCE_DXR:      return "ClippedNoSource";
	case XR_REAR_DEPTH_BUDGET_STATE_FORCED_DXR:                 return "Forced";
	default:                                                    return "Unknown";
	}
}

// The virtual display height, in APP WORLD UNITS, that the display-centric locate
// sends the runtime as XrDisplayRigDXR::virtualDisplayHeight. Factored out so the
// locate and the budget's vH->world conversion cannot drift apart: a rear offset
// scaled by a different height than the one the runtime framed Kooima with would
// put the clip plane somewhere nobody asked for. (The C# driver has already
// divided this by the rig's lossy scale, which is what makes scale-as-zoom work,
// so it is in the same units as the eye positions the runtime hands back.)
static float ps_display_rig_vh(void)
{
	float physical = (s_ps.display_info.is_valid && s_ps.display_info.height_m > 0.0f)
	                     ? s_ps.display_info.height_m : 0.2f;
	return (s_ps.tunables_set && s_ps.virtual_display_height > 0.0f)
	           ? s_ps.virtual_display_height : physical;
}

// The camera rig's eye scale, XrCameraRigDXR::metersToVirtual (#496).
//
// Off (the default, and every rig pushed by an older C# side): 1.0, i.e. the eyes keep
// their physical spacing in app world units. Stereo then fades as the convergence plane
// moves away. The camera rig's depth gain is f = metersToVirtual * invd * N
// (XR_DXR_view_rig section 3, N = the display's nominal viewing distance), so with
// metersToVirtual = 1 depth and head-motion parallax fall as 1/convergence.
//
// On: metersToVirtual = 1 / (invd * N), so f = 1 (the physical display's depth and
// parallax) at any convergence distance. The same formula the Unreal plug-in and the
// native demos use. Deliberately NOT the framing scale 2 tan(vfov/2) / (invd * canvas
// height): the spec warns that it gives f = tan(vfov/2) / tan(canvas vfov/2), several
// times too much depth for a wide camera on a small canvas.
//
// inv_convergence_distance has already been divided by the rig's lossy scale on the
// C# side, so the result is in app world units per metre. Infinite convergence
// (invd == 0), or no display info yet, stays at 1.0.
//
// Capped at PS_CAMERA_RIG_M2V_MAX. 1 / (invd * N) has no bound: 1 km of convergence put
// the eyes ~100 m apart, and just above the old invd > 1e-4 cut-off ~1 km apart, before
// a jump back to 1. The cap is reached at a convergence of M * N (600 m for N = 0.6 m);
// past it the depth fades as the plane moves away, and below that invd the scale eases
// linearly back to 1 at invd = 0, the parallel rig. Continuous at every convergence, so
// a plane moving in from infinity (auto-convergence leaving a parallel rig) never sweeps
// through kilometre eye separations. Mirrored by DisplayXRAutoConvergenceMath.
// EyeScaleForConvergence on the C# side (gizmo, auto-convergence comfort caps);
// Tests~/CursorDepthMath checks that its MaxEyeScale is this cap (#516).
//
// metersToVirtual is XR_DXR_view_rig spec 3. An older runtime ignores it and keeps the
// physical eye spacing, so this answers 1 there too, and the rig frame the controllers
// are re-expressed in matches what the runtime did. C# reads the advertised version
// (dxr_prov_view_rig_version) and leaves the scale out of its comfort model the same way;
// Tests~/CursorDepthMath checks the two minimum versions match (#516).
#define PS_CAMERA_RIG_M2V_MAX 1000.0f
#define PS_CAMERA_RIG_M2V_MIN_VIEW_RIG_VERSION 3

static float ps_camera_rig_m2v(void)
{
	if (!s_ps.camera_depth_scaling) return 1.0f;
	if (s_ps.view_rig_version < PS_CAMERA_RIG_M2V_MIN_VIEW_RIG_VERSION) return 1.0f;
	const float invd = s_ps.inv_convergence_distance;
	const float nominal_z = s_ps.display_info.is_valid ? s_ps.display_info.nominal_z : 0.0f;
	if (!(invd > 0.0f) || !(nominal_z > 0.0f)) return 1.0f;
	const float knee = 1.0f / (PS_CAMERA_RIG_M2V_MAX * nominal_z); // invd where the cap is reached
	if (invd >= knee) return 1.0f / (invd * nominal_z);
	return 1.0f + (PS_CAMERA_RIG_M2V_MAX - 1.0f) * (invd / knee);
}

/*
 * Resolve this locate's budget into s_ps.rear_offset_world — the distance, in app
 * world units, that ps_compute_eye_clip adds behind each eye's display-plane far.
 *
 * Absent extension, older runtime, or a struct the runtime did not stamp => offset
 * 0, which is byte-for-byte today's behaviour (clip exactly at the display plane).
 *
 * THE APP'S TRANSPARENCY WINS over the runtime's (displayxr-common#41). The
 * runtime's session-level transparent flag is fixed at xrCreateSession, so a
 * busy-background budget of 0 can arrive for a session that is not compositing
 * over the desktop at all. An opaque session therefore ignores the budget and
 * keeps whatever clip the app asked for.
 *
 * Units: farOffsetVH is in virtual display heights, so it needs a height to become
 * a distance. The runtime hands us one ready-made: farOffsetMeters is farOffsetVH
 * pre-multiplied by the virtualDisplayHeight IT used for this locate — the value we
 * sent, after its own clamp — so for a display-centric rig that number is already in
 * app world units and is preferred over re-deriving it. It is 0 when the runtime has
 * no height for the session, which is every camera-centric rig (XrCameraRigDXR
 * carries no virtual display height): there the "virtual display" is the convergence
 * plane, whose world height is 2 * d * tan(vfov/2), and s_ps.fov_override is already
 * tan(vfov/2). ps_display_rig_vh() backs both up if the runtime reports nothing.
 */
static void ps_resolve_rear_budget_value(const XrRearDepthBudgetDXR *b)
{
	s_ps.budget_live = 0;
	s_ps.rear_offset_world = 0.0f;
	if (!s_ps.has_depth_budget || b == NULL) return;
	// A runtime that recognised the chained struct always stamps `type`, so an
	// untouched zero-init is distinguishable by that field alone.
	if (b->type != (XrStructureType)XR_TYPE_REAR_DEPTH_BUDGET_DXR) return;

	s_ps.budget_live = 1;
	s_ps.budget_state = (int)b->state;
	s_ps.budget_far_offset_vh = b->farOffsetVH;
	s_ps.budget_cue_energy = b->backgroundCueEnergy;

	// One line per STATE change — never per frame, never per ramp step.
	if (s_ps.budget_state_logged != s_ps.budget_state) {
		s_ps.budget_state_logged = s_ps.budget_state;
		ps_log("[DisplayXR-PROV] REAR_BUDGET state=%s farOffsetVH=%.1f cue=%.2f transparent=%d\n",
		       ps_rear_budget_state_name(s_ps.budget_state), b->farOffsetVH,
		       b->backgroundCueEnergy, s_ps.transparent_requested ? 1 : 0);
	}

	if (!s_ps.transparent_requested) return;

	if (b->farOffsetVH >= 1000.0f) {
		// Unrestricted. Push the far past anything the camera can draw instead of
		// threading a separate "no clip" boolean through three consumers (the
		// native far, the BiRP blit and the URP shader) — Unity's own camera far
		// is by definition the end of what it renders.
		s_ps.rear_offset_world = s_ps.far_z > 0.0f ? s_ps.far_z : 1000.0f;
		return;
	}
	if (!(b->farOffsetVH > 0.0f)) return; // 0 or NaN: clip at the plane, as today

	// The runtime already did the conversion with the height it actually framed this
	// locate with. Take it when it is there; it cannot drift from ps_display_rig_vh()
	// the way an independently re-derived height can.
	if (!s_ps.camera_centric && b->farOffsetMeters > 0.0f) {
		s_ps.rear_offset_world = b->farOffsetMeters;
		return;
	}

	float vh;
	if (s_ps.camera_centric) {
		float d = (s_ps.inv_convergence_distance > 1e-4f)
		              ? (1.0f / s_ps.inv_convergence_distance) : 0.0f;
		vh = (d > 0.0f && s_ps.fov_override > 0.0f) ? (2.0f * d * s_ps.fov_override) : 0.0f;
	} else {
		vh = ps_display_rig_vh();
	}
	if (vh > 0.0f) s_ps.rear_offset_world = b->farOffsetVH * vh;
}

//! Resolve, then say out loud what the renderer will actually do about it.
static void ps_resolve_rear_budget(const XrRearDepthBudgetDXR *b)
{
	ps_resolve_rear_budget_value(b);

	// The STATE line above says what the runtime decided; this one says what the clip
	// plane does. They are not the same thing: a state of "Open" whose offset is still
	// 0 (the ramp has not started, or the session is opaque so the app's own state
	// won) reads in a log exactly like one that never moved, which makes "did the clip
	// plane really shift, and by how much?" unanswerable after the fact. Edge-
	// triggered — at most twice per open/close cycle, never per frame or ramp step.
	const int now_open = s_ps.rear_offset_world > 0.0f ? 1 : 0;
	if (now_open != s_ps.rear_offset_open_logged) {
		s_ps.rear_offset_open_logged = now_open;
		ps_log("[DisplayXR-PROV] REAR_BUDGET rear volume %s: %.3f world units behind the "
		       "display plane (farOffsetVH=%.1f)\n",
		       now_open ? "OPEN" : "CLOSED", s_ps.rear_offset_world,
		       s_ps.budget_live ? s_ps.budget_far_offset_vh : 0.0f);
	}
}

int dxr_prov_begin_frame(uint32_t *out_image_index, int *out_should_render)
{
	if (out_should_render) *out_should_render = 0;
	if (out_image_index) *out_image_index = 0;
	if (!s_ps.running || !s_ps.session_ready) return 0;

#if defined(__linux__) && !defined(__ANDROID__)
	// Native-Wayland player: follow the player's window size, scale and recreation.
	if (s_ps.wl_weave) {
		int dw = 0, dh = 0;
		if (dxr_wl_weave_poll(&dw, &dh) && s_ps.pfn_set_wl_geometry) {
			XrResult gr = s_ps.pfn_set_wl_geometry(s_ps.session, (uint32_t)dw, (uint32_t)dh, 0);
			ps_log("[DisplayXR-PROV] Linux/Wayland: weave buffer -> %dx%d (r=%d)\n", dw, dh, (int)gr);
			// The device size of every app rect changed with it: re-ask the runtime
			// for the zones' render sizes (the eye swapchain follows).
			if (s_ps.zone_valid) ps_query_zone_rec_size();
			for (uint32_t i = 0; i < s_ps.extra_zone_count; i++) ps_query_extra_zone_rec(&s_ps.extra_zones[i]);
		}
	}
#endif

	// D3D11 zero-copy (#195): short startup trace of the begin stages (waitFrame /
	// beginFrame / acquire+wait) to confirm the frame loop came up. Bump the gate to
	// debug the editor Play-Mode deadlock (~75 frames; player is unaffected).
	static unsigned d11_bframes = 0;
	int bdiag = (s_ps.graphics_api == DXR_GFX_D3D11) && (d11_bframes < 3);
	if (bdiag) ps_log("[DisplayXR-PROV] D3D11 begin[%u]: pre-waitFrame\n", d11_bframes);

	XrFrameState fs = {XR_TYPE_FRAME_STATE};
	// (#471) What the runtime used for the last woven frame of a texture-target
	// session - chained only when this session chained the binding.
	XrWin32TextureTargetStateDXR tt_state;
	fs.next = dxr_tt_chain_frame_state(&tt_state, fs.next);
	XrResult wr = s_ps.pfn_wait_frame(s_ps.session, NULL, &fs);
	if (XR_FAILED(wr)) { ps_check_lost(wr, "xrWaitFrame"); return 0; }
	if (fs.next == &tt_state) dxr_tt_on_frame_state(&tt_state);
	if (bdiag) ps_log("[DisplayXR-PROV] D3D11 begin[%u]: waitFrame ok, pre-beginFrame\n", d11_bframes);
	XrResult br = s_ps.pfn_begin_frame(s_ps.session, NULL);
	if (XR_FAILED(br)) { ps_check_lost(br, "xrBeginFrame"); return 0; }
	if (bdiag) ps_log("[DisplayXR-PROV] D3D11 begin[%u]: beginFrame ok\n", d11_bframes);
	s_ps.predicted_display_time = fs.predictedDisplayTime;
	s_ps.frame_begun = 1;
	dxr_hands_on_frame_begun(fs.predictedDisplayTime); // hands locate at the views' time
	dxr_input_on_frame_begun(fs.predictedDisplayTime); // so do the controllers

	// --- Per-frame render rect. In a 3D-zone frame the swapchain IS zone-sized, so
	//     render == swapchain (full slice, no sub-rect). Otherwise render =
	//     window(overlay client) × active-mode scaleXY, clamped to the swapchain. ---
	if (ps_zone_active()) {
		s_ps.render_w = s_ps.sc_width;
		s_ps.render_h = s_ps.sc_height;
	} else {
		uint32_t ww, wh; ps_window_size(&ww, &wh);
		float sx, sy; ps_active_view_scale(&sx, &sy);
		uint32_t rw = (uint32_t)(ww * sx);
		uint32_t rh = (uint32_t)(wh * sy);
		if (rw == 0) rw = 1;
		if (rh == 0) rh = 1;
		if (s_ps.sc_width  && rw > s_ps.sc_width)  rw = s_ps.sc_width;
		if (s_ps.sc_height && rh > s_ps.sc_height) rh = s_ps.sc_height;
		s_ps.render_w = rw;
		s_ps.render_h = rh;
	}

	// --- Locate views (XR_DXR_view_rig chained → render-ready pose+fov) ---
	s_ps.view_count = 0;
	if (s_ps.local_space != XR_NULL_HANDLE && s_ps.pfn_locate_views) {
		XrViewLocateInfo li = {XR_TYPE_VIEW_LOCATE_INFO};
		li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
		li.displayTime = fs.predictedDisplayTime;
		li.space = s_ps.local_space;

		XrView views[PS_MAX_VIEWS];
		for (int i = 0; i < PS_MAX_VIEWS; i++) views[i] = {XR_TYPE_VIEW};
		XrViewState vstate = {XR_TYPE_VIEW_STATE};
		uint32_t vcount = 0;

		// XR_DXR_view_rig: chain the rig descriptor matching the active rig mode
		// (mirrors displayxr_standalone.cpp). Camera-centric → XrCameraRigDXR;
		// display-centric → XrDisplayRigDXR. The runtime returns render-ready
		// XrView{pose,fov}; the raw channel recovers the raw display-space eyes.
		XrDisplayRigDXR display_rig = {XR_TYPE_DISPLAY_RIG_DXR};
		XrCameraRigDXR  camera_rig  = {XR_TYPE_CAMERA_RIG_DXR};
		XrDisplayZoneDXR locate_zone = {XR_TYPE_DISPLAY_ZONE_DXR};
		XrViewDisplayRawDXR raw = {XR_TYPE_VIEW_DISPLAY_RAW_DXR};
		XrRearDepthBudgetDXR budget = {XR_TYPE_REAR_DEPTH_BUDGET_DXR};
		XrPosef rig_pose = s_ps.display_pose_set ? s_ps.display_pose
		                                         : XrPosef{{0, 0, 0, 1}, {0, 0, 0}};
		if (s_ps.has_view_rig) {
			if (s_ps.camera_centric) {
				camera_rig.pose = rig_pose;
				camera_rig.ipdFactor = s_ps.tunables_set ? s_ps.ipd_factor : 1.0f;
				camera_rig.parallaxFactor = s_ps.tunables_set ? s_ps.parallax_factor : 1.0f;
				camera_rig.convergenceDiopters = s_ps.inv_convergence_distance;
				camera_rig.verticalFov = 2.0f * atanf(s_ps.fov_override);
				camera_rig.metersToVirtual = ps_camera_rig_m2v(); // #496 (1.0 unless depth scaling is on)
				li.next = &camera_rig;
			} else {
				// Default virtualDisplayHeight to the physical display height (a
				// window-as-portal 1:1 framing) so a scene with no DisplayXR rig
				// pushing tunables still gets real stereo separation. Apps override
				// via dxr_prov_set_tunables (wired from DisplayXRDisplay).
				display_rig.pose = rig_pose;
				// vdh <= 0 always means "use the physical display height" (matches the
				// rig's own resolution), so the C# driver can pass a raw 0 safely even
				// before its display-info query resolves. ps_display_rig_vh() is the ONE
				// definition of that value - the rear depth budget scales its vH offset by
				// the same number (#318).
				display_rig.virtualDisplayHeight = ps_display_rig_vh();
				display_rig.ipdFactor = s_ps.tunables_set ? s_ps.ipd_factor : 1.0f;
				display_rig.parallaxFactor = s_ps.tunables_set ? s_ps.parallax_factor : 1.0f;
				display_rig.perspectiveFactor = s_ps.tunables_set ? s_ps.perspective_factor : 1.0f;
				li.next = &display_rig;
			}
			// Zones (#166 Phase B): chain XrDisplayZoneDXR in FRONT of the rig so the
			// runtime frames the Kooima into the zone rect (the rect IS the canvas).
			// Same instance is chained on the projection layer at submit.
			if (ps_zone_active()) {
				locate_zone.zoneId = s_ps.zone_id ? s_ps.zone_id : 1;
				locate_zone.rect.offset = {s_ps.zone_x, s_ps.zone_y};
				locate_zone.rect.extent = {s_ps.zone_w, s_ps.zone_h};
				locate_zone.next = li.next; // the rig
				li.next = &locate_zone;
			}
			vstate.next = &raw;
		}
		// XR_DXR_depth_budget (#318): chain the advisory rear budget BESIDE the raw
		// channel. Deliberately independent of has_view_rig - the two extensions are
		// unrelated, and a runtime advertising one without the other still fills what
		// it knows. Chaining at the head preserves whatever is already linked.
		if (s_ps.has_depth_budget) {
			budget.next = vstate.next;
			vstate.next = &budget;
		}

		// Depth-aware cursor (ADR-046): prepend the per-frame request (no-op unless the
		// app opted in AND the runtime advertises spec >= 5). On the PRIMARY locate only:
		// it is the zone-scoped locate of the primary zone when zones are on, and the
		// spec asks for the hint on at most one locate per frame.
		PsCursorFrame cursor_frame;
		ps_cursor_chain(&cursor_frame, &li, &vstate);

		// (#471) Texture target: frame this locate's views to the rect the frame will
		// be woven for (the same values go on xrEndFrame - one resolve per frame).
		XrWin32TextureTargetFrameDXR tt_locate;
		li.next = dxr_tt_chain_frame(&tt_locate, li.next, li.displayTime, 0);

		const int located = XR_SUCCEEDED(s_ps.pfn_locate_views(s_ps.session, &li, &vstate,
		                                                       PS_MAX_VIEWS, &vcount, views)) && vcount >= 1;
		ps_cursor_after_locate(&cursor_frame, located ? views : NULL, located ? vcount : 0);
		if (located) {
			uint32_t n = vcount < DXR_PROV_MAX_VIEWS ? vcount : DXR_PROV_MAX_VIEWS;
			for (uint32_t i = 0; i < n; i++) {
				s_ps.views[i].position[0] = views[i].pose.position.x;
				s_ps.views[i].position[1] = views[i].pose.position.y;
				s_ps.views[i].position[2] = views[i].pose.position.z;
				s_ps.views[i].orientation[0] = views[i].pose.orientation.x;
				s_ps.views[i].orientation[1] = views[i].pose.orientation.y;
				s_ps.views[i].orientation[2] = views[i].pose.orientation.z;
				s_ps.views[i].orientation[3] = views[i].pose.orientation.w;
				s_ps.views[i].fov[0] = views[i].fov.angleLeft;
				s_ps.views[i].fov[1] = views[i].fov.angleRight;
				s_ps.views[i].fov[2] = views[i].fov.angleUp;
				s_ps.views[i].fov[3] = views[i].fov.angleDown;
				s_ps.views[i].valid = s_ps.has_view_rig ? 1 : 0;
			}
			// Ensure 2 views for stereo (duplicate if runtime returned 1).
			if (n == 1) { s_ps.views[1] = s_ps.views[0]; n = 2; }
			s_ps.view_count = n;

			// The hands locate with exactly this rig (XR_DXR_view_rig spec 4): snapshot
			// the descriptor these views were located with. The chain head here may be
			// the zone; the rig is behind it.
			if (s_ps.has_view_rig)
				ps_hand_rig_record(s_ps.camera_centric ? (const void *)&camera_rig : (const void *)&display_rig,
				                   s_ps.tunables_set);

			// Turn this locate's advisory budget into the world-unit far offset the
			// foreground clip adds behind each eye's display-plane distance (#318).
			ps_resolve_rear_budget(&budget);

			// Publish the RAW (pre-Kooima) display-space eyes to shared state so
			// the editor Scene-view gizmo (DisplayXRGizmoHelpers.TryGetLiveRawEyes)
			// tracks the head (#189). The gizmo re-applies Kooima itself, so it
			// wants the raw eyes from the XR_DXR_view_rig raw channel (chained on
			// vstate.next above), NOT the render-ready views[i].pose — matching the
			// legacy SA contract (displayxr_standalone.cpp:1603-1618). Only valid
			// when the rig is chained; otherwise `raw` is a zero-init struct and
			// is_tracked stays 0 → the gizmo falls back to nominal (correct).
			if (s_ps.has_view_rig) {
				uint32_t raw_n = raw.eyeCountOutput;
				if (raw_n == 0) raw_n = n; // tolerate a runtime that skipped the raw fill
				if (raw_n > XR_VIEW_RIG_MAX_RAW_EYES_DXR) raw_n = XR_VIEW_RIG_MAX_RAW_EYES_DXR;
				XrVector3f left  = raw.rawEyes[0];
				XrVector3f right = raw.rawEyes[raw_n >= 2 ? 1 : 0];
				displayxr_state_set_eye_positions(&left, &right, raw.isTracking ? 1 : 0);

				// Publish the Kooima canvas (window on the panel: panel-pixel rect
				// + physical size in meters) so the editor Scene-view gizmo draws
				// the window-relative eyes + the convergence-plane aspect the
				// runtime's off-axis projection actually uses (#189). The raw
				// channel fills these each frame — the rect offset tracks a window
				// move, the extent + sizeMeters track a resize.
				DisplayXRKooimaCanvas kc;
				kc.rect_x = raw.canvasRectPx.offset.x;
				kc.rect_y = raw.canvasRectPx.offset.y;
				kc.rect_w = raw.canvasRectPx.extent.width;
				kc.rect_h = raw.canvasRectPx.extent.height;
				kc.size_meters_w = raw.canvasSizeMeters.width;
				kc.size_meters_h = raw.canvasSizeMeters.height;
				kc.is_valid = (kc.rect_w > 0 && kc.rect_h > 0 &&
				               kc.size_meters_w > 0.0f && kc.size_meters_h > 0.0f) ? 1 : 0;
				displayxr_state_set_kooima_canvas(&kc);
			}
			// The rig frame the controllers' poses are re-expressed in: exactly the rig
			// these views were located with (displayxr_provider_input.h).
			ps_input_publish_rig(s_ps.camera_centric ? (const void *)&camera_rig : (const void *)&display_rig,
			                     s_ps.has_view_rig ? raw.canvasSizeMeters.height : 0.0f);
		}
	}

	// Publish stereo matrices for the transparent overlay's cyclopean hit-test
	// (LMB drag on the silhouette) — inert on the hook path, which owns this state.
	ps_publish_stereo_matrices();

	// Locate the extra 3D zones (each zone-scoped) + acquire their swapchain images.
	ps_locate_extra_zones(fs.predictedDisplayTime);

	// --- Acquire + wait the swapchain image Unity renders into next ---
	// Guard against a double-acquire: if a previous frame acquired an image but
	// never submitted (Unity may call PopulateNextFrameDesc without a matching
	// SubmitCurrentFrame on startup), reuse it rather than acquire again
	// (xrWaitSwapchainImage would return XR_ERROR_CALL_ORDER_INVALID).
	if (s_ps.swapchain_created && !s_ps.image_acquired) {
		uint32_t index = 0;
		XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
		if (bdiag) ps_log("[DisplayXR-PROV] D3D11 begin[%u]: pre-acquire\n", d11_bframes);
		if (XR_SUCCEEDED(s_ps.pfn_acquire_swapchain_image(s_ps.swapchain, &ai, &index))) {
			if (bdiag) ps_log("[DisplayXR-PROV] D3D11 begin[%u]: acquired idx=%u, pre-wait\n", d11_bframes, index);
			XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
			wi.timeout = 1000000000;
			s_ps.pfn_wait_swapchain_image(s_ps.swapchain, &wi);
			if (bdiag) ps_log("[DisplayXR-PROV] D3D11 begin[%u]: wait done idx=%u\n", d11_bframes, index);
			s_ps.image_acquired = 1;
			s_ps.acquired_index = index;
		}
	}
	if (out_image_index) *out_image_index = s_ps.acquired_index;

	if (out_should_render) *out_should_render = fs.shouldRender ? 1 : 0;
	if (s_ps.graphics_api == DXR_GFX_D3D11 && d11_bframes < 100000) d11_bframes++;
#ifdef _WIN32
	// PROBE: pre-clear the bridges to GREEN before Unity renders this frame, so the submit
	// readback reveals whether Unity actually draws into the XR eye textures. D3D12 only.
	if (s_ps.graphics_api != DXR_GFX_D3D11) {
		static int s_pc = -1;
		if (s_pc < 0) { const char *e = getenv("DISPLAYXR_PROV_BRIDGE_PRECLEAR");
		                s_pc = (e && e[0] && e[0] != '0') ? 1 : 0; }
		if (s_pc) ps_diag_preclear_bridge_green();
	}
#endif
	return 1;
}

void dxr_prov_get_view(uint32_t view_index, DxrProvView *out_view)
{
	if (!out_view) return;
	if (view_index >= DXR_PROV_MAX_VIEWS) { memset(out_view, 0, sizeof(*out_view)); return; }
	*out_view = s_ps.views[view_index];
}

// View matrix (column-major, OpenXR convention) from an eye pose — replicates the
// hook path's dxr_view_matrix_from_pose so the provider publishes matrices in the
// EXACT convention the transparent overlay's cyclopean hit-test expects.
static void ps_view_matrix_from_pose(const float pos[3], const float q[4], float *out)
{
	const float qx = q[0], qy = q[1], qz = q[2], qw = q[3];
	float rot[16] = {};
	rot[0] = 1.0f - 2.0f * (qy * qy + qz * qz);
	rot[1] = 2.0f * (qx * qy + qz * qw);
	rot[2] = 2.0f * (qx * qz - qy * qw);
	rot[4] = 2.0f * (qx * qy - qz * qw);
	rot[5] = 1.0f - 2.0f * (qx * qx + qz * qz);
	rot[6] = 2.0f * (qy * qz + qx * qw);
	rot[8] = 2.0f * (qx * qz + qy * qw);
	rot[9] = 2.0f * (qy * qz - qx * qw);
	rot[10] = 1.0f - 2.0f * (qx * qx + qy * qy);
	rot[15] = 1.0f;
	for (int i = 0; i < 16; i++) out[i] = 0.0f;
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 3; j++)
			out[j * 4 + i] = rot[i * 4 + j]; // R^T
	out[15] = 1.0f;
	out[12] = -(out[0] * pos[0] + out[4] * pos[1] + out[8] * pos[2]);
	out[13] = -(out[1] * pos[0] + out[5] * pos[1] + out[9] * pos[2]);
	out[14] = -(out[2] * pos[0] + out[6] * pos[1] + out[10] * pos[2]);
}

// Projection (column-major, GL clip) from an XrFovf — replicates dxr_projection_from_fov.
// fov[] = {angleLeft, angleRight, angleUp, angleDown} (the DxrProvView layout).
static void ps_projection_from_fov(const float fov[4], float nz, float fz, float *out)
{
	const float l = tanf(fov[0]) * nz;
	const float r = tanf(fov[1]) * nz;
	const float t = tanf(fov[2]) * nz;
	const float b = tanf(fov[3]) * nz;
	for (int i = 0; i < 16; i++) out[i] = 0.0f;
	out[0] = 2.0f * nz / (r - l);
	out[5] = 2.0f * nz / (t - b);
	out[8] = (r + l) / (r - l);
	out[9] = (t + b) / (t - b);
	out[10] = -(fz + nz) / (fz - nz);
	out[11] = -1.0f;
	out[14] = -2.0f * fz * nz / (fz - nz);
}

/*
 * Project the app's content AABB into the canvas-normalised rect XrContentBoundsDXR
 * wants (#318, XR_DXR_depth_budget v2). Returns 1 when something should be chained.
 *
 * Why the app has to do this at all: the runtime measures the desktop behind the
 * window to decide the rear budget, and v1 measured ALL of it - so a busy patch
 * anywhere under the window closed the budget even when the content sat in one
 * corner nowhere near it. The app is the only party that knows where its geometry
 * lands, so it says.
 *
 * Convention (mirrors dxr::ProjectAabbToCanvasBounds in displayxr-common): NDC
 * (x,y) in [-1,1] -> u = (x+1)/2, v = (1-y)/2, i.e. origin TOP-LEFT with v pointing
 * DOWN, the same convention as XrViewDisplayRawDXR::canvasRectPx.
 *
 * Conservative on every failure: whole canvas ({0,0,1,1}), never a partial rect and
 * never "nothing here". A region too small or too empty to hold a measurement would
 * read as neutral and open the budget over a desktop nobody looked at.
 */
static float ps_clamp01(float v)
{
	if (!(v > 0.0f)) return 0.0f; // NaN lands here too
	return v > 1.0f ? 1.0f : v;
}

static int ps_build_content_bounds(XrRect2Df *out)
{
	if (out == NULL || !s_ps.has_depth_budget || !s_ps.content_bounds_valid) return 0;
	if (s_ps.view_count < 1) return 0;

	out->offset.x = 0.0f;
	out->offset.y = 0.0f;
	out->extent.width = 1.0f;
	out->extent.height = 1.0f;

	const float nz = s_ps.near_z > 0.0f ? s_ps.near_z : 0.01f;
	const float fz = s_ps.far_z > nz ? s_ps.far_z : 1000.0f;

	float u0 = 1.0f, v0 = 1.0f, u1 = 0.0f, v1 = 0.0f;
	const uint32_t n = s_ps.view_count < DXR_PROV_MAX_VIEWS ? s_ps.view_count : DXR_PROV_MAX_VIEWS;
	for (uint32_t e = 0; e < n; e++) {
		float view[16], proj[16];
		ps_view_matrix_from_pose(s_ps.views[e].position, s_ps.views[e].orientation, view);
		ps_projection_from_fov(s_ps.views[e].fov, nz, fz, proj);
		for (int c = 0; c < 8; c++) {
			// Unity world (left-handed, +Z forward) -> OpenXR world (right-handed,
			// -Z forward) is a Z negation - the same one ProjectThroughEye applies on
			// the C# side. Negating all 8 corners of an axis-aligned box yields the
			// same corner SET, so the box survives the flip intact.
			const float wx = (c & 1) ? s_ps.content_bounds_max[0] : s_ps.content_bounds_min[0];
			const float wy = (c & 2) ? s_ps.content_bounds_max[1] : s_ps.content_bounds_min[1];
			const float wz = -((c & 4) ? s_ps.content_bounds_max[2] : s_ps.content_bounds_min[2]);
			// Column-major 4x4 * (x,y,z,1). The view matrix's bottom row is (0,0,0,1)
			// by construction, so the intermediate w is 1 and can be elided.
			const float ex = view[0] * wx + view[4] * wy + view[8] * wz + view[12];
			const float ey = view[1] * wx + view[5] * wy + view[9] * wz + view[13];
			const float ez = view[2] * wx + view[6] * wy + view[10] * wz + view[14];
			const float cx = proj[0] * ex + proj[4] * ey + proj[8] * ez + proj[12];
			const float cy = proj[1] * ex + proj[5] * ey + proj[9] * ez + proj[13];
			const float cw = proj[3] * ex + proj[7] * ey + proj[11] * ez + proj[15];
			// cw <= 0 (corner behind this eye) and NaN both fail this test.
			if (!(cw > 0.0f)) return 1; // keep the whole canvas
			const float u = (cx / cw + 1.0f) * 0.5f;
			const float v = (1.0f - cy / cw) * 0.5f;
			if (u < u0) u0 = u;
			if (v < v0) v0 = v;
			if (u > u1) u1 = u;
			if (v > v1) v1 = v;
		}
	}

	// CLAMP FIRST, REBASE SECOND - the order is load-bearing (#318). These u/v come
	// straight from NDC and are NOT yet bounded: a content AABB routinely projects
	// outside its own frustum (a SkinnedMeshRenderer's animation bounds almost always
	// do), giving values below 0 or above 1. Content outside the canvas is not drawn
	// there, so the honest box is the clamped one.
	//
	// Clamping AFTER the zone rebase below would be far worse than merely sloppy: a
	// negative v scaled by the zone rect and offset by the zone origin lands OUTSIDE
	// the zone - for the avatar layout (3D zone in the bottom band, 2D speech bubble
	// in the top band) it reaches up INTO THE BUBBLE BAND, so the runtime judges the
	// desktop behind the 2D bubble and the 3D model's own background stops deciding
	// its clip. Measured on the panel before this clamp: roi top 96 in a 210x362
	// preview whose zone starts at 119.
	u0 = ps_clamp01(u0);
	v0 = ps_clamp01(v0);
	u1 = ps_clamp01(u1);
	v1 = ps_clamp01(v1);

	// NDC spans the effective canvas the runtime framed this locate into - the ZONE
	// rect when a 3D zone is active, the whole client area otherwise. The background
	// preview the runtime measures is a downsample of the desktop under the WINDOW
	// (measured: an 808x1280 window yields a 202x320 preview, exactly /4 of the
	// WINDOW, not of the zone), so rebase zone-normalised coordinates onto the window
	// before reporting them. Skipping this would report a zone-local rect as if it
	// were window-local and point the analysis at the wrong pixels - exactly the
	// mis-attribution this struct exists to prevent.
	uint32_t ww = 0, wh = 0;
	ps_window_size(&ww, &wh);
	if (ps_zone_active() && ww > 0 && wh > 0 && s_ps.zone_w > 0 && s_ps.zone_h > 0) {
		const float sx = (float)s_ps.zone_w / (float)ww;
		const float sy = (float)s_ps.zone_h / (float)wh;
		const float ox = (float)s_ps.zone_x / (float)ww;
		const float oy = (float)s_ps.zone_y / (float)wh;
		u0 = ox + u0 * sx; u1 = ox + u1 * sx;
		v0 = oy + v0 * sy; v1 = oy + v1 * sy;
	}

	// Belt and braces: the rebase above maps [0,1] into the zone, which is inside the
	// window, so this cannot fire after a rebase - it is here for the no-zone path.
	u0 = ps_clamp01(u0);
	v0 = ps_clamp01(v0);
	u1 = ps_clamp01(u1);
	v1 = ps_clamp01(v1);

	out->offset.x = u0;
	out->offset.y = v0;
	out->extent.width = u1 > u0 ? (u1 - u0) : 0.0f;
	out->extent.height = v1 > v0 ? (v1 - v0) : 0.0f;
	return 1;
}

// Build a column-major GL-clip projection matrix from an XrFovf using the provider's
// current near/far. Lets the frame-desc builder hand Unity a FULL projection matrix
// (kUnityXRProjectionTypeMatrix) instead of half-angle tangents — an experiment to
// see whether URP then consumes the off-center projection correctly on its own
// (bypassing URP's buggy fov->matrix rebuild), which would let us retire the URP
// KooimaProjectionFixFeature. BiRP + HDRP already render the half-angles correctly;
// this must not regress them. near/far come from the rig (same source as the
// stereo-readback matrices) so the matrix matches Unity's camera frustum.
void dxr_prov_build_projection(const float fov[4], float *out16)
{
	float nz = s_ps.near_z > 0.0f ? s_ps.near_z : 0.01f;
	float fz = s_ps.far_z > nz ? s_ps.far_z : 1000.0f;
	ps_projection_from_fov(fov, nz, fz, out16);
}

// Publish the per-eye view+proj to the hook's shared stereo-matrices state so the
// transparent overlay's cyclopean hit-test (DisplayXRTransparentOverlay, via
// displayxr_get_stereo_matrices) works in provider mode — DisplayXRFeature.
// GetStereoMatrices is inert without Unity's OpenXR loader. Same math as the hook.
static void ps_publish_stereo_matrices(void)
{
	if (s_ps.view_count < 2) return;
	DisplayXRStereoMatrices mats = {};
	float nz = s_ps.near_z > 0.0f ? s_ps.near_z : 0.01f;
	float fz = s_ps.far_z > nz ? s_ps.far_z : 1000.0f;
	ps_view_matrix_from_pose(s_ps.views[0].position, s_ps.views[0].orientation, mats.left_view);
	ps_view_matrix_from_pose(s_ps.views[1].position, s_ps.views[1].orientation, mats.right_view);
	ps_projection_from_fov(s_ps.views[0].fov, nz, fz, mats.left_projection);
	ps_projection_from_fov(s_ps.views[1].fov, nz, fz, mats.right_projection);
	mats.valid = 1;
	displayxr_state_set_stereo_matrices(&mats);
}

// Foreground clip (#166 Phase B / #57): z of (rigPose^-1 * eyeWorld) = the eye's
// signed distance to the display plane along the rig forward. Copied verbatim from
// the hook path (dxr_rig_local_eye_z) so the provider computes the SAME per-view far.
static float ps_rig_local_eye_z(const XrPosef *rig, const float eye[3])
{
	const float dx = eye[0] - rig->position.x;
	const float dy = eye[1] - rig->position.y;
	const float dz = eye[2] - rig->position.z;
	const float qx = -rig->orientation.x, qy = -rig->orientation.y;
	const float qz = -rig->orientation.z, qw = rig->orientation.w;
	const float cx = qy * dz - qz * dy + qw * dx;
	const float cy = qz * dx - qx * dz + qw * dy;
	return dz + 2.0f * (qx * cy - qy * cx);
}

// Compute the per-view foreground clip (far + Unity-space eye pos) for one eye world
// position `p`. Eye pos in Unity coords (oxr_to_unity_pos = x, y, -z) — matches the
// deviceAnchorToEyePose the provider hands Unity, aligning with the shader's
// UNITY_MATRIX_I_V eye position (_DXREyePosL/R). Far = display-plane distance
// (display rig = |rig-local eye Z|) or convergence distance (camera rig).
static void ps_compute_eye_clip(const float *p, float *out_far,
                                float *out_ex, float *out_ey, float *out_ez)
{
	if (out_ex) *out_ex = p[0];
	if (out_ey) *out_ey = p[1];
	if (out_ez) *out_ez = -p[2];
	float far_eff = s_ps.far_z > 0.0f ? s_ps.far_z : 1000.0f;
	float near_z = s_ps.near_z > 0.0f ? s_ps.near_z : 0.01f;
	XrPosef rig = s_ps.display_pose_set ? s_ps.display_pose
	                                    : XrPosef{{0, 0, 0, 1}, {0, 0, 0}};
	if (s_ps.camera_centric) {
		// The convergence plane sits 1/invd in front of the camera (rig-local
		// z = -1/invd); the eye sits at rig-local z = m2v * (eye z - nominal z),
		// positive toward the viewer. Measure from the eye, not the camera: with
		// depth scaling on (#496) m2v can be large and so can that offset.
		if (s_ps.inv_convergence_distance > 1e-4f) {
			float d = 1.0f / s_ps.inv_convergence_distance + ps_rig_local_eye_z(&rig, p);
			far_eff = (d > near_z + 0.001f) ? d : 1.0f / s_ps.inv_convergence_distance;
		}
	} else {
		float ez = fabsf(ps_rig_local_eye_z(&rig, p));
		if (ez > near_z + 0.001f) far_eff = ez;
	}
	// Rear depth budget (#318): the runtime's advisory offset BEHIND the display
	// plane, already time-ramped runtime-side and applied here AS IS - never
	// smoothed, which would fight that ramp. 0 whenever the extension is absent, the
	// runtime left the struct untouched, or the session is opaque, so the untouched
	// path is exactly today's "clip at the display plane".
	far_eff += s_ps.rear_offset_world;
	if (out_far) *out_far = far_eff;
}

void dxr_prov_get_eye_clip(uint32_t eye, float *out_far,
                           float *out_ex, float *out_ey, float *out_ez)
{
	if (eye >= DXR_PROV_MAX_VIEWS) eye = 0;
	ps_compute_eye_clip(s_ps.views[eye].position, out_far, out_ex, out_ey, out_ez);
}

// Republish the last locate's rear depth budget to C# (#318). Returns 1 when the
// runtime actually filled it this session, 0 when the extension is absent or the
// runtime left the chained struct untouched - in which case every out is zeroed and
// the caller is looking at exactly today's behaviour.
//
// out_rear_offset_world is the number that matters to a renderer: the distance, in
// APP WORLD UNITS, behind each eye's display-plane far that may now be drawn. It is
// already folded into dxr_prov_get_eye_clip's far (which is what the BiRP pass
// reads); the URP pass needs it separately because its shader derives the eye's
// display-plane distance itself, per eye and per zone, rather than taking ours.
int dxr_prov_get_rear_budget(int *out_state, float *out_far_offset_vh,
                             float *out_cue_energy, float *out_rear_offset_world)
{
	if (out_state) *out_state = s_ps.budget_live ? s_ps.budget_state : 0;
	if (out_far_offset_vh) *out_far_offset_vh = s_ps.budget_live ? s_ps.budget_far_offset_vh : 0.0f;
	if (out_cue_energy) *out_cue_energy = s_ps.budget_live ? s_ps.budget_cue_energy : 0.0f;
	if (out_rear_offset_world) *out_rear_offset_world = s_ps.rear_offset_world;
	return s_ps.budget_live ? 1 : 0;
}

// Publish the app's content AABB (WORLD space, UNITY coordinates) for
// XR_DXR_depth_budget v2 (#318). Called every frame from DisplayXRContentBounds;
// enable == 0 (or no component in the scene) stops the chaining, and the runtime
// then measures the whole canvas, which is the v1 behaviour and the documented
// fallback. Game thread -> render thread, like dxr_prov_set_tunables: plain scalar
// stores, torn at worst by one frame of a slowly-moving box.
// Publish the app's content occupancy MASK (XR_DXR_depth_budget v3, #318). Called
// from the transparent overlay's silhouette readback, which already produces exactly
// this artefact for SetWindowRgn - the union over both eyes of the rendered
// silhouette, covering the whole window client rect.
//
// The caller's grid is whatever the overlay's hit mask happens to be (up to 640x512);
// the extension caps a side at 512 and the runtime resamples anyway, so this reduces
// by an integer factor to at most DXR_CONTENT_MASK_MAX per side using an ANY-COVERAGE
// (max) filter. Any-coverage, never average: a thin limb that only partly covers a
// cell still occupies it, and losing it would let the budget open over a background
// the limb is actually drawn against.
//
// cells == NULL, or a degenerate size, clears the mask and the runtime falls back to
// the bounds rect.
void dxr_prov_set_content_mask(const uint8_t *cells, uint32_t w, uint32_t h, uint32_t stride)
{
	std::lock_guard<std::mutex> lk(s_mask_mutex);

	if (cells == NULL || w == 0 || h == 0 || stride < w) {
		s_ps.content_mask_valid = 0;
		return;
	}

	// Integer reduction factor so both sides land within the cap.
	uint32_t f = 1;
	while ((w + f - 1) / f > DXR_CONTENT_MASK_MAX || (h + f - 1) / f > DXR_CONTENT_MASK_MAX) f++;
	const uint32_t dw = (w + f - 1) / f;
	const uint32_t dh = (h + f - 1) / f;

	const uint32_t need = dw * dh;
	if (need > s_ps.content_mask_cap) {
		uint8_t *nb = (uint8_t *)realloc(s_ps.content_mask, need);
		if (nb == NULL) { s_ps.content_mask_valid = 0; return; }
		s_ps.content_mask = nb;
		s_ps.content_mask_cap = need;
	}
	memset(s_ps.content_mask, 0, need);

	// Max-filter reduce. One pass over the source, writing into the destination cell
	// it falls in - cheaper than gathering per destination cell and handles a ragged
	// last row/column without a special case.
	int any = 0;
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *src = cells + (size_t)y * stride;
		uint8_t *dst = s_ps.content_mask + (size_t)(y / f) * dw;
		for (uint32_t x = 0; x < w; x++) {
			if (src[x]) { dst[x / f] = 1; any = 1; }
		}
	}

	s_ps.content_mask_w = dw;
	s_ps.content_mask_h = dh;
	// An all-zero mask is "nothing rendered", which the runtime would read as an
	// empty region; report it as absent instead so it falls back to the bounds rect.
	s_ps.content_mask_valid = any;
}

void dxr_prov_set_content_bounds(float min_x, float min_y, float min_z,
                                 float max_x, float max_y, float max_z,
                                 float margin_normalized, int enable)
{
	s_ps.content_bounds_min[0] = min_x;
	s_ps.content_bounds_min[1] = min_y;
	s_ps.content_bounds_min[2] = min_z;
	s_ps.content_bounds_max[0] = max_x;
	s_ps.content_bounds_max[1] = max_y;
	s_ps.content_bounds_max[2] = max_z;
	s_ps.content_bounds_margin = margin_normalized > 0.0f ? margin_normalized : 0.0f;
	s_ps.content_bounds_valid = (enable && max_x >= min_x && max_y >= min_y && max_z >= min_z) ? 1 : 0;
}

// Per-zone per-eye foreground clip (#166). Zone 0 = primary; i>=1 = extra_zones[i-1].
// Returns 1 on success. Lets the clip publisher diagnose / drive per-zone clip data.
int dxr_prov_get_zone_eye_clip(uint32_t zone, uint32_t eye, float *out_far,
                               float *out_ex, float *out_ey, float *out_ez)
{
	if (eye >= 2) eye = 0;
	const float *p;
	if (zone == 0) {
		if (s_ps.view_count < 2) return 0;
		p = s_ps.views[eye].position;
	} else {
		uint32_t ei = zone - 1;
		if (ei >= s_ps.extra_zone_count) return 0;
		ProviderExtraZone *z = &s_ps.extra_zones[ei];
		if (!z->valid || z->view_count < 2) return 0;
		p = z->views[eye].position;
	}
	ps_compute_eye_clip(p, out_far, out_ex, out_ey, out_ez);
	return 1;
}

// ============================================================================
// Per-zone stereo matrices + screen rect (#166 — multi-zone transparent mask).
// The transparent overlay's SetWindowRgn silhouette must cover EVERY zone's
// content, not just the primary — otherwise the OS clips non-primary zones to
// see-through. Expose each zone's cyclopean view+proj (same math as
// ps_publish_stereo_matrices) and its window-pixel rect so the overlay can
// render the silhouette per-zone into that zone's sub-rect and union the result.
// Zone 0 = primary (s_ps.views / primary zone rect); zone i>=1 = extra_zones[i-1].
// ============================================================================
//
// dxr_prov_get_zone_count() is a SLOT BOUND, not a count of live zones (#449): callers
// loop zone = 0..count-1 over slot indices and the per-zone getters below return 0 for a
// dead slot, so the bound must reach the LAST live extra slot even when a slot below it is
// dead. (A compacted count, 1 + live extras, left the last live zone unvisited once an
// earlier slot was hidden: hide slot 0 of two and slot 1 got no click-through mask rect.)
// "count > 1" still means "at least one extra zone is live".
uint32_t dxr_prov_get_zone_count(void)
{
	uint32_t n = 1; // primary always present
	for (uint32_t i = 0; i < s_ps.extra_zone_count; i++)
		if (s_ps.extra_zones[i].valid && s_ps.extra_zones[i].view_count >= 2)
			n = i + 2; // extra_zones[i] is zone slot i + 1; bound = slot + 1
	return n;
}

int dxr_prov_get_zone_stereo_matrices(uint32_t zone, float *lv, float *lp,
                                      float *rv, float *rp)
{
	float nz = s_ps.near_z > 0.0f ? s_ps.near_z : 0.01f;
	float fz = s_ps.far_z > nz ? s_ps.far_z : 1000.0f;
	const DxrProvView *v;
	if (zone == 0) {
		if (s_ps.view_count < 2) return 0;
		v = s_ps.views;
	} else {
		uint32_t ei = zone - 1;
		if (ei >= s_ps.extra_zone_count) return 0;
		ProviderExtraZone *z = &s_ps.extra_zones[ei];
		if (!z->valid || z->view_count < 2) return 0;
		v = z->views;
	}
	if (lv) ps_view_matrix_from_pose(v[0].position, v[0].orientation, lv);
	if (rv) ps_view_matrix_from_pose(v[1].position, v[1].orientation, rv);
	if (lp) ps_projection_from_fov(v[0].fov, nz, fz, lp);
	if (rp) ps_projection_from_fov(v[1].fov, nz, fz, rp);
	return 1;
}

int dxr_prov_get_zone_rect_px(uint32_t zone, int *x, int *y, int *w, int *h)
{
	if (zone == 0) {
		if (ps_zone_active()) {
			if (x) *x = s_ps.zone_x; if (y) *y = s_ps.zone_y;
			if (w) *w = s_ps.zone_w; if (h) *h = s_ps.zone_h;
		} else {
			uint32_t ww = 0, wh = 0; ps_window_size(&ww, &wh);
			if (x) *x = 0; if (y) *y = 0;
			if (w) *w = (int)ww; if (h) *h = (int)wh;
		}
		return 1;
	}
	uint32_t ei = zone - 1;
	if (ei >= s_ps.extra_zone_count) return 0;
	ProviderExtraZone *z = &s_ps.extra_zones[ei];
	if (!z->valid) return 0;
	if (x) *x = z->rect_x; if (y) *y = z->rect_y;
	if (w) *w = z->rect_w; if (h) *h = z->rect_h;
	return 1;
}

// Zone 0's rect, only while a 3D zone is active; 0 otherwise. Unlike
// dxr_prov_get_zone_rect_px(0) it never falls back to the live window size, so it never
// reaches the platform window query — on Linux an XGetGeometry on the connection the
// graphics thread and the runtime share. Reads cached state only; any thread (#332).
int dxr_prov_get_active_zone_rect_px(int *x, int *y, int *w, int *h)
{
	if (!s_ps.zone_valid || s_ps.zone_caps_ok <= 0) return 0;
	if (s_ps.zone_w == 0 || s_ps.zone_h == 0) return 0;
	if (x) *x = s_ps.zone_x; if (y) *y = s_ps.zone_y;
	if (w) *w = s_ps.zone_w; if (h) *h = s_ps.zone_h;
	return 1;
}

// The rect the located views FRAME when that is an app-authored 3D zone, as the app
// authored it (client px, top-left origin); 0 when the views frame the whole screen. The
// same predicate, and the same rect, ps_cursor_chain maps the pointer with: an app zone
// that is live. 0 for no zone, a cleared one, the provider's own Game-view zone, or a
// runtime that ignores zones. C# picking (DisplayXRPicking, #460) reads it instead of
// keeping its own copy of the app's intent, which cannot follow what happens to the zone
// here (a clear does not forget the app's rect; a session restart re-applies it).
//
// ps_zone_active() spelled out on the CACHED caps answer, like the getter above: the real
// one makes the lazy xrGetDisplayZoneCapabilitiesDXR call while the answer is unknown, and
// this runs on Unity's main thread. Until the session's first zone frame has asked, the
// answer is "no zone" here - a frame or two at session start.
int dxr_prov_get_app_zone_rect_px(int *x, int *y, int *w, int *h)
{
	if (!s_app_zone_valid || !s_ps.zone_valid || s_ps.zone_caps_ok <= 0) return 0;
	if (s_app_zone_w <= 0 || s_app_zone_h <= 0) return 0;
	if (x) *x = s_app_zone_x; if (y) *y = s_app_zone_y;
	if (w) *w = s_app_zone_w; if (h) *h = s_app_zone_h;
	return 1;
}

// DIAGNOSTIC (DISPLAYXR_PROV_SLICE_COLORS=1): record clears of the acquired swapchain image's
// array slice 0 = solid BLUE and slice 1 = solid RED onto the own command list (caller has
// already Reset it and will Close + execute). Used to test whether the runtime's texture-mode
// weave reads BOTH array slices (→ a blue/red interlace) or samples slice 0 for both views
// (→ a flat all-blue field, the "sliced swapchain mishandled in shared-texture case"
// hypothesis). RTV heap created lazily on the own device; never freed (diagnostic-only).
// (macOS: D3D12-only diagnostic; the sole caller is already _WIN32-guarded.)
#ifdef _WIN32
static void ps_diag_fill_slice_colors(ID3D12Resource *dst, UINT n)
{
	if (!dst || !s_ps.own_device || !s_ps.own_cmd_list) return;
	static ID3D12DescriptorHeap *rtv_heap = NULL;
	static UINT rtv_size = 0;
	if (!rtv_heap) {
		D3D12_DESCRIPTOR_HEAP_DESC hd = {};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		hd.NumDescriptors = 2;
		hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
		if (FAILED(s_ps.own_device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
		        (void **)&rtv_heap)) || !rtv_heap) {
			ps_log("[DisplayXR-PROV] PROBE: slice-colors RTV heap create failed\n"); return;
		}
		rtv_size = s_ps.own_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	}
	D3D12_RESOURCE_DESC rd = dst->GetDesc();
	// The runtime creates the swapchain image TYPELESS (fmt 27); an RTV needs a CONCRETE
	// format, so use the swapchain's typed format (s_ps.sc_format, e.g. 28 = R8G8B8A8_UNORM),
	// NOT rd.Format. Passing TYPELESS to CreateRenderTargetView faults the GPU (the crash).
	DXGI_FORMAT rtvFmt = (DXGI_FORMAT)s_ps.sc_format;
	if (rtvFmt == DXGI_FORMAT_UNKNOWN || rtvFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS)
		rtvFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
	// Safety: never RTV/clear an image that wasn't created render-target-capable (would fault).
	if (!(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
		static int warned = 0;
		if (!warned) { warned = 1;
			ps_log("[DisplayXR-PROV] PROBE: slice-colors SKIPPED — swapchain image not ALLOW_RENDER_TARGET (flags=0x%x)\n",
			       (unsigned)rd.Flags); }
		return;
	}
	const float colors[2][4] = { {0.0f, 0.0f, 1.0f, 1.0f},   // slice 0 = BLUE (left)
	                             {1.0f, 0.0f, 0.0f, 1.0f} };  // slice 1 = RED  (right)
	int swap = (n >= 2) && dxr_prov_view_swap(); // #740: mirror the real path's slot swap
	D3D12_CPU_DESCRIPTOR_HANDLE base = rtv_heap->GetCPUDescriptorHandleForHeapStart();
	for (UINT slice = 0; slice < n && slice < 2; slice++) {
		D3D12_RENDER_TARGET_VIEW_DESC rv = {};
		rv.Format = rtvFmt;
		rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
		rv.Texture2DArray.MipSlice = 0;
		rv.Texture2DArray.FirstArraySlice = slice;
		rv.Texture2DArray.ArraySize = 1;
		rv.Texture2DArray.PlaneSlice = 0;
		D3D12_CPU_DESCRIPTOR_HANDLE h = base; h.ptr += (SIZE_T)slice * rtv_size;
		s_ps.own_device->CreateRenderTargetView(dst, &rv, h);
		// XR_KHR_D3D12_enable contract (#747 bug 2): the acquired image is ALREADY in
		// RENDER_TARGET and must be RELEASED in RENDER_TARGET — clear directly, no
		// barriers (the old COMMON→RT→COMMON pair both mismatched the actual state and
		// released the image in the wrong state).
		UINT src_eye = swap ? (1 - slice) : slice; // #740 stereo unswap, mirror the real path
		s_ps.own_cmd_list->ClearRenderTargetView(h, colors[src_eye], 0, NULL);
	}
	static int logged = 0;
	if (!logged) { logged = 1;
		ps_log("[DisplayXR-PROV] PROBE: SLICE COLORS active — slice0=BLUE slice1=RED (n=%u fmt=%d)\n",
		       n, (int)rd.Format); }
}

// PROBE (DISPLAYXR_PROV_BRIDGE_COLORS=1): clear the copy-SOURCE bridge to solid colors
// (eye0=BLUE, eye1=RED) in our OWN command list, right before the normal bridge->swapchain
// -slice copy runs. The copy then carries whatever is in the bridge — so this splits the
// last ambiguity for the black workspace tile (#223 r10/r11): if the display shows the
// solid colors, the bridge->slice copy MECHANICS are fine and Unity's real render simply
// isn't in the bridge at copy time (ordering / wrong texture); if it's still black, the
// copy itself misses (wrong resource/slice). Unlike SLICE_COLORS (which clears the
// swapchain slice directly), this clears the SOURCE, so it exercises the exact copy path.
// The bridge is COMMON at copy time (submit's v8->RequestResourceState) — barrier
// COMMON->RENDER_TARGET to clear, then back to COMMON so the copy reads it (COPY_SOURCE
// promotion). Recorded on own_cmd_list before the copy, so it is GPU-ordered before it.
static void ps_diag_fill_bridge_colors(UINT n)
{
	if (!s_ps.own_device || !s_ps.own_cmd_list) return;
	static ID3D12DescriptorHeap *bheap = NULL;
	static UINT bsz = 0;
	if (!bheap) {
		D3D12_DESCRIPTOR_HEAP_DESC hd = {};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 2;
		if (FAILED(s_ps.own_device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
		        (void **)&bheap)) || !bheap) {
			ps_log("[DisplayXR-PROV] PROBE: bridge-colors RTV heap failed\n"); return;
		}
		bsz = s_ps.own_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	}
	DXGI_FORMAT rtvFmt = (ps_unorm_sibling(s_unity_format) == 87) ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
	const float colors[2][4] = { {0.0f, 0.0f, 1.0f, 1.0f},   // eye 0 = BLUE
	                             {1.0f, 0.0f, 0.0f, 1.0f} };  // eye 1 = RED
	int sp = dxr_prov_get_single_pass();
	D3D12_CPU_DESCRIPTOR_HANDLE base = bheap->GetCPUDescriptorHandleForHeapStart();
	for (UINT e = 0; e < n && e < 2; e++) {
		ID3D12Resource *br = sp ? s_ps.bridge_own : s_ps.bridge_own_eye[e];
		if (!br) continue;
		D3D12_RESOURCE_BARRIER b = {};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = br;
		b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
		b.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
		s_ps.own_cmd_list->ResourceBarrier(1, &b);
		D3D12_RENDER_TARGET_VIEW_DESC rv = {};
		rv.Format = rtvFmt;
		rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
		rv.Texture2DArray.MipSlice = 0;
		rv.Texture2DArray.FirstArraySlice = sp ? e : 0;
		rv.Texture2DArray.ArraySize = 1;
		D3D12_CPU_DESCRIPTOR_HANDLE h = base; h.ptr += (SIZE_T)e * bsz;
		s_ps.own_device->CreateRenderTargetView(br, &rv, h);
		s_ps.own_cmd_list->ClearRenderTargetView(h, colors[e], 0, NULL);
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
		b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
		s_ps.own_cmd_list->ResourceBarrier(1, &b);
	}
	static int logged = 0;
	if (!logged) { logged = 1;
		ps_log("[DisplayXR-PROV] PROBE: BRIDGE COLORS active — bridge eye0=BLUE eye1=RED (copy carries to slices)\n"); }
}

// PROBE (DISPLAYXR_PROV_BRIDGE_READBACK=1): read the center pixel of the copy-SOURCE
// bridge (eye0) and log it, once, after warmup. Called at the END of submit_frame — FIFO
// after Unity's render + our copy on the (shell) shared queue — so it reads the FINISHED
// bridge. Splits the black tile (#223 r12) definitively: non-black ⇒ Unity DID render into
// the bridge (so the black slice is an ordering/sync bug in the copy); 00000000 ⇒ Unity is
// NOT rendering into the bridge we copy from (wrong texture wrap / render target).
static void ps_diag_readback_bridge_once(void)
{
	static int done = 0;
	static int frame = 0;
	if (done) return;
	if (++frame < 120) return; // warm eye tracking + real frames first
	done = 1;
	int sp = dxr_prov_get_single_pass();
	ID3D12Resource *br = sp ? s_ps.bridge_own : s_ps.bridge_own_eye[0];
	if (!br || !s_ps.own_device || !s_ps.own_cmd_list || !s_ps.own_queue) return;
	D3D12_RESOURCE_DESC rd = br->GetDesc();
	UINT rowPitch = (UINT)((rd.Width * 4 + 255) & ~255u);
	D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC bd = {};
	bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	bd.Width = rowPitch; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
	bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
	bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	ID3D12Resource *rb = NULL;
	if (FAILED(s_ps.own_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
	        D3D12_RESOURCE_STATE_COPY_DEST, NULL, __uuidof(ID3D12Resource), (void **)&rb)) || !rb) return;
	s_ps.own_cmd_alloc->Reset();
	s_ps.own_cmd_list->Reset(s_ps.own_cmd_alloc, NULL);
	D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = br; b.Transition.Subresource = 0;
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
	b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
	s_ps.own_cmd_list->ResourceBarrier(1, &b);
	D3D12_TEXTURE_COPY_LOCATION dl = {}; dl.pResource = rb;
	dl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dl.PlacedFootprint.Footprint.Format = (ps_unorm_sibling(s_unity_format) == 87) ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
	dl.PlacedFootprint.Footprint.Width = (UINT)rd.Width;
	dl.PlacedFootprint.Footprint.Height = 1;
	dl.PlacedFootprint.Footprint.Depth = 1;
	dl.PlacedFootprint.Footprint.RowPitch = rowPitch;
	D3D12_TEXTURE_COPY_LOCATION slc = {}; slc.pResource = br;
	slc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; slc.SubresourceIndex = 0;
	D3D12_BOX box = {}; box.left = 0; box.right = (UINT)rd.Width;
	box.top = (UINT)rd.Height / 2; box.bottom = box.top + 1; box.front = 0; box.back = 1;
	s_ps.own_cmd_list->CopyTextureRegion(&dl, 0, 0, 0, &slc, &box);
	b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
	b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COMMON;
	s_ps.own_cmd_list->ResourceBarrier(1, &b);
	s_ps.own_cmd_list->Close();
	ID3D12CommandList *lists[] = { s_ps.own_cmd_list };
	s_ps.own_queue->ExecuteCommandLists(1, lists);
	s_ps.own_fence_value++;
	s_ps.own_queue->Signal(s_ps.own_fence, s_ps.own_fence_value);
	if (s_ps.own_fence->GetCompletedValue() < s_ps.own_fence_value) {
		s_ps.own_fence->SetEventOnCompletion(s_ps.own_fence_value, s_ps.own_fence_event);
		WaitForSingleObject(s_ps.own_fence_event, INFINITE);
	}
	void *p = NULL; D3D12_RANGE mr = {0, rowPitch};
	if (SUCCEEDED(rb->Map(0, &mr, &p)) && p) {
		UINT8 *px = (UINT8 *)p + ((UINT)rd.Width / 2) * 4;
		ps_log("[DisplayXR-PROV] PROBE: BRIDGE READBACK eye0 center=(%u,%u) RGBA=%02x%02x%02x%02x "
		       "(nonzero => Unity rendered into bridge => ordering/sync bug; 00 => wrong texture)\n",
		       (UINT)rd.Width / 2, (UINT)rd.Height / 2, px[0], px[1], px[2], px[3]);
		rb->Unmap(0, NULL);
	}
	rb->Release();
}

// PROBE (DISPLAYXR_PROV_BRIDGE_PRECLEAR=1): clear BOTH per-eye bridges to GREEN and execute
// immediately — call from begin_frame, BEFORE Unity renders. Paired with the readback (end
// of submit): if the readback still reads GREEN, Unity never drew into the XR eye texture
// (stale/broken sample / camera not targeting XR); if it reads black/scene, Unity DID render.
static void ps_diag_preclear_bridge_green(void)
{
	if (!s_ps.own_device || !s_ps.own_cmd_list || !s_ps.own_queue) return;
	static ID3D12DescriptorHeap *gh = NULL; static UINT gsz = 0;
	if (!gh) {
		D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 2;
		if (FAILED(s_ps.own_device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&gh)) || !gh) return;
		gsz = s_ps.own_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	}
	DXGI_FORMAT rtvFmt = (ps_unorm_sibling(s_unity_format) == 87) ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
	const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
	int sp = dxr_prov_get_single_pass();
	s_ps.own_cmd_alloc->Reset();
	s_ps.own_cmd_list->Reset(s_ps.own_cmd_alloc, NULL);
	D3D12_CPU_DESCRIPTOR_HANDLE base = gh->GetCPUDescriptorHandleForHeapStart();
	auto clear_slice = [&](ID3D12Resource *br, UINT slice, UINT heapIdx) {
		if (!br) return;
		D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = br; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
		s_ps.own_cmd_list->ResourceBarrier(1, &b);
		D3D12_RENDER_TARGET_VIEW_DESC rv = {}; rv.Format = rtvFmt;
		rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
		rv.Texture2DArray.FirstArraySlice = slice; rv.Texture2DArray.ArraySize = 1;
		D3D12_CPU_DESCRIPTOR_HANDLE h = base; h.ptr += (SIZE_T)heapIdx * gsz;
		s_ps.own_device->CreateRenderTargetView(br, &rv, h);
		s_ps.own_cmd_list->ClearRenderTargetView(h, green, 0, NULL);
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
		s_ps.own_cmd_list->ResourceBarrier(1, &b);
	};
	if (sp) { clear_slice(s_ps.bridge_own, 0, 0); clear_slice(s_ps.bridge_own, 1, 1); } // SPI arr=2 bridge
	else    { clear_slice(s_ps.bridge_own_eye[0], 0, 0); clear_slice(s_ps.bridge_own_eye[1], 0, 1); } // MultiPass
	s_ps.own_cmd_list->Close();
	ID3D12CommandList *lists[] = { s_ps.own_cmd_list };
	s_ps.own_queue->ExecuteCommandLists(1, lists);
	s_ps.own_fence_value++;
	s_ps.own_queue->Signal(s_ps.own_fence, s_ps.own_fence_value);
	if (s_ps.own_fence->GetCompletedValue() < s_ps.own_fence_value) {
		s_ps.own_fence->SetEventOnCompletion(s_ps.own_fence_value, s_ps.own_fence_event);
		WaitForSingleObject(s_ps.own_fence_event, INFINITE);
	}
	static int logged = 0;
	if (!logged) { logged = 1; ps_log("[DisplayXR-PROV] PROBE: BRIDGE PRECLEAR green (before Unity render)\n"); }
}
#endif // _WIN32

int dxr_prov_submit_frame(uint32_t image_index)
{
	// Trace the submit path (shell/IPC bring-up: acquire spins, nothing ever released/
	// submitted). Written to %TEMP%\displayxr_prov_native.log.
	static unsigned s_subf_n = 0;
	int subf_trace = (s_subf_n < 12 || (s_subf_n % 600) == 0);
	if (subf_trace) {
		ps_log("[DisplayXR-PROV] submit_frame[%u]: frame_begun=%d swapchain_created=%d image_acquired=%d api=%d\n",
		       s_subf_n, s_ps.frame_begun, s_ps.swapchain_created, s_ps.image_acquired, (int)s_ps.graphics_api);
		// Render geometry: view count + per-eye FOV (rad) + render/swapchain dims. A degenerate
		// FOV (0 / huge) or 0-size render viewport → Unity draws nothing → black bridge (#223 r12).
		ps_log("[DisplayXR-PROV] submit_frame[%u]: view_count=%u render=%ux%u sc=%ux%u fov0=[%.3f %.3f %.3f %.3f] fov1=[%.3f %.3f %.3f %.3f]\n",
		       s_subf_n, s_ps.view_count, s_ps.render_w, s_ps.render_h, s_ps.sc_width, s_ps.sc_height,
		       s_ps.views[0].fov[0], s_ps.views[0].fov[1], s_ps.views[0].fov[2], s_ps.views[0].fov[3],
		       s_ps.views[1].fov[0], s_ps.views[1].fov[1], s_ps.views[1].fov[2], s_ps.views[1].fov[3]);
	}
	s_subf_n++;
	if (!s_ps.frame_begun || !s_ps.swapchain_created) {
		if (subf_trace) ps_log("[DisplayXR-PROV] submit_frame: BAIL (no frame/swapchain) -> end_frame_empty\n");
		dxr_prov_end_frame_empty();
		return 0;
	}
	s_ps.frame_begun = 0;

	// How many views this frame's projection layer carries. Derived from the ACTIVE
	// rendering mode HERE, at submit, NOT inherited from s_ps.sc_view_count.
	//
	// Why (runtime #1486): under XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO — which is
	// what this provider begins with (dxr_prov_poll_events, SESSION_STATE_READY) —
	// xrEndFrame now accepts exactly 2 views, or 1 ONLY while the active rendering mode
	// is itself 1-view and the instance enabled XR_DXR_display_info (it always does).
	// A 1-view submission in a 2-view mode is XR_ERROR_VALIDATION_FAILURE where it used
	// to be silently flat-blitted. So 2 is always legal and 1 never is unless the mode
	// says so — which makes the mode, not a latch, the only safe source for the count.
	//
	// s_ps.sc_view_count is a SHADOW of the mode latched at swapchain create
	// (ps_create_swapchain) and refreshed only by ps_reconcile_primary(). That refresh
	// is skippable and can lag by frames:
	//   - ps_reconcile_primary() early-returns on a 0-size target (minimised window,
	//     unresolved zone rect) BEFORE it ever compares the view count;
	//   - dxr_prov_reconcile_size() returns early while a frame is begun;
	//   - a failed ps_recreate_primary_swapchain() leaves the old value in place;
	//   - on macOS the mode event is polled from the MAIN thread
	//     (DisplayXRProviderDriver.LateUpdate) while this runs on the render thread.
	// The mode read below is still the provider's cached active_mode_index, so the
	// residual window is the event-delivery latency itself — but it is the freshest
	// value we hold, and every path above that used to widen it is closed.
	//
	// Clamped to the slices we actually allocated (arraySize, always 2), so we can
	// never submit more views than Unity rendered. Raising the count to 2 is always
	// safe content-wise: the render topology is fixed at 2 (GfxPopulateNextFrameDesc
	// always fills both SPI slices / both MultiPass passes) whatever the mode.
	uint32_t submit_n = ps_active_view_count();
	if (s_ps.sc_array > 0 && submit_n > s_ps.sc_array) submit_n = s_ps.sc_array;
	if (submit_n < 1) submit_n = 1;
	if (submit_n != s_ps.sc_view_count) {
		// Transient by construction (the next reconcile reallocs the tile to match),
		// but it is exactly the window that used to produce a rejected xrEndFrame —
		// so record it, hard-capped so it can never become a per-frame log.
		static unsigned s_vc_skew_logged = 0;
		if (s_vc_skew_logged < 8) {
			s_vc_skew_logged++;
			ps_log("[DisplayXR-PROV] submit views %u (active mode) != swapchain latch %u "
			       "— submitting the mode's count (#1486)\n",
			       submit_n, s_ps.sc_view_count);
		}
	}
	// D3D12: Unity rendered both eyes into the shared BRIDGE on its device (topology is
	// fixed at 2 views). Copy the SUBMITTED slices into the acquired runtime swapchain
	// image on our own device, fence-synced against Unity's render (shared fence below).
	// 3D: both slices. 2D (#172 P4): only slice 0 — submitting a single view avoids the two
	// eyes weaving as a ghost on the flat screen. SPI: 2-slice array bridge; MultiPass:
	// per-eye bridges.
	// D3D11 PLAYER (#195): ZERO-COPY — Unity rendered straight into the runtime's swapchain
	// image on its own device; there is nothing to copy and no cross-device fence. Unity and
	// the runtime share one device, so we Flush Unity's context before xrEndFrame (below) and
	// the runtime's native D3D11 compositor syncs internally via its own ID3D11Fence keyed to
	// xrReleaseSwapchainImage. Verified stable in a built player (~65fps, 2400+ frames).
	// D3D11 EDITOR bridge (#195): the session is bound on our OWN device, so Unity's render
	// lands in the shared bridge — copy it (own context) into the acquired swapchain image,
	// ordered after Unity's render by the shared fence. Mirrors the D3D12 arm below.
	// VULKAN (#247 Windows, #249 Linux): Unity rendered the eyes into the external-memory
	// bridge image(s) on ITS device; the same memory is aliased on the runtime's session
	// device. Order after Unity's render, then copy the session-side alias into the
	// acquired swapchain image. Structurally the D3D12 arm, with vkCmdCopyImage in place
	// of CopyTextureRegion. Platform-neutral, hence outside the per-OS branch.
#if defined(ENABLE_VULKAN)
	if (s_ps.graphics_api == DXR_GFX_VULKAN) {
		// Desktop: drain Unity's queue, then one fence-waited copy per eye (unchanged).
		// Android (#418 P3b): one GPU-ordered batch, not CPU-waited — see
		// dxr_pvk_copy_frame / "Asynchronous copy" in displayxr_provider_gfx_vulkan.cpp.
		dxr_pvk_copy_frame(dxr_prov_get_single_pass(), submit_n, image_index);
	} else
#endif
#ifdef _WIN32
	if (s_ps.graphics_api == DXR_GFX_D3D11) {
		int sp = dxr_prov_get_single_pass();
		ID3D11Texture2D *dst = (image_index < s_ps.sc_image_count)
		                           ? s_ps.sc_images_d3d11[image_index].texture : NULL;
		if (s_ps.d3d11_bridge) {
			// EDITOR own-device bridge: own-context copy the shared own-side target(s) into the
			// acquired swapchain image, ordered after Unity's render by the shared fence.
			ps_d3d11_bridge_sync_before_copy(); // Unity signal + own wait (once/frame, before all copies)
			if (dst && s_ps.own_d3d11_context) {
				if (sp) {
					// SPI: CopyResource copies both array slices; 2D submits only slice 0 downstream.
					if (s_ps.d3d11_bridge_own)
						s_ps.own_d3d11_context->CopyResource(dst, s_ps.d3d11_bridge_own);
				} else {
					// MultiPass: copy each per-eye texture into swapchain array slice 0/1.
					for (UINT slice = 0; slice < submit_n; slice++) {
						if (s_ps.d3d11_bridge_own_eye[slice])
							s_ps.own_d3d11_context->CopySubresourceRegion(
							        dst, D3D11CalcSubresource(0, slice, 1), 0, 0, 0,
							        s_ps.d3d11_bridge_own_eye[slice], 0, NULL);
					}
				}
			}
		} else if (!sp) {
			// ZERO-COPY player MultiPass: Unity rendered each eye into its own plain Unity-device
			// texture; same-device-copy each into swapchain array slice 0/1 (no bridge/fence). SPI
			// zero-copy rendered straight into the image — nothing to copy. The Flush below orders
			// both against xrEndFrame.
			if (dst && s_ps.unity_d3d11_context) {
				for (UINT slice = 0; slice < submit_n; slice++) {
					if (s_ps.d3d11_bridge_unity_eye[slice])
						s_ps.unity_d3d11_context->CopySubresourceRegion(
						        dst, D3D11CalcSubresource(0, slice, 1), 0, 0, 0,
						        s_ps.d3d11_bridge_unity_eye[slice], 0, NULL);
				}
			}
		}
	} else if (s_ps.graphics_api != DXR_GFX_D3D11) {
		int sp = dxr_prov_get_single_pass();
		ID3D12Resource *copy_src = sp ? s_ps.bridge_own : s_ps.bridge_own_eye[0];
		if (copy_src && image_index < s_ps.sc_image_count &&
		    s_ps.sc_images[image_index].texture && s_ps.own_cmd_list) {
			ID3D12Resource *dst = s_ps.sc_images[image_index].texture;
			s_ps.own_cmd_alloc->Reset();
			s_ps.own_cmd_list->Reset(s_ps.own_cmd_alloc, NULL);
			// DIAGNOSTIC: instead of the real eye copies, paint slice 0 = BLUE, slice 1 = RED
			// so the woven output reveals whether the runtime's texture-mode weave reads both
			// array slices (blue/red interlace) or only slice 0 (flat all-blue). See helper.
			static int s_slice_colors = -1;
			if (s_slice_colors < 0) { const char *e = getenv("DISPLAYXR_PROV_SLICE_COLORS");
			                          s_slice_colors = (e && e[0] && e[0] != '0') ? 1 : 0; }
			if (s_slice_colors) {
				// Image arrives in RENDER_TARGET per the XR_KHR_D3D12_enable contract —
				// the diag clears directly and leaves it RT (no barriers, see helper).
				ps_diag_fill_slice_colors(dst, submit_n);
			} else {
				// PROBE: paint the copy-SOURCE bridge solid (BLUE/RED) before the copy, to
				// split "copy mechanics work / Unity render not in bridge" from "copy misses"
				// for the black tile (#223). Recorded before the copy on the same cmd list.
				static int s_bridge_colors = -1;
				if (s_bridge_colors < 0) { const char *e = getenv("DISPLAYXR_PROV_BRIDGE_COLORS");
				                           s_bridge_colors = (e && e[0] && e[0] != '0') ? 1 : 0; }
				if (s_bridge_colors) ps_diag_fill_bridge_colors(submit_n);
				ps_sc_image_barrier(s_ps.own_cmd_list, dst,
				                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
				int swap = (submit_n >= 2) && dxr_prov_view_swap(); // #740 stereo unswap
				for (UINT slice = 0; slice < submit_n; slice++) {
					UINT src_eye = swap ? (1 - slice) : slice; // submit views into opposite slots
					D3D12_TEXTURE_COPY_LOCATION dl = {};
					dl.pResource = dst;
					dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
					dl.SubresourceIndex = slice;
					D3D12_TEXTURE_COPY_LOCATION sl = {};
					// SPI: slice `src_eye` of the array bridge. MultiPass: subresource 0 of the
					// per-eye bridge for `src_eye`.
					sl.pResource = sp ? s_ps.bridge_own : s_ps.bridge_own_eye[src_eye];
					sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
					sl.SubresourceIndex = sp ? src_eye : 0;
					s_ps.own_cmd_list->CopyTextureRegion(&dl, 0, 0, 0, &sl, NULL);
				}
				ps_sc_image_barrier(s_ps.own_cmd_list, dst,
				                    D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
			}
			s_ps.own_cmd_list->Close();

			// Cross-device sync: signal a SHARED fence on Unity's queue (ordered after
			// Unity's already-submitted render into the bridge — Unity's queue is FIFO)
			// and GPU-wait on it on the own queue, so the copy reads the FINISHED render
			// (not empty texels → black).
			if (s_ps.shared_fence_unity && s_ps.shared_fence_own && s_ps.unity_queue) {
				s_ps.sync_val++;
				s_ps.unity_queue->Signal(s_ps.shared_fence_unity, s_ps.sync_val);
				s_ps.own_queue->Wait(s_ps.shared_fence_own, s_ps.sync_val);
			}

			ID3D12CommandList *lists[] = { s_ps.own_cmd_list };
			s_ps.own_queue->ExecuteCommandLists(1, lists);
			s_ps.own_fence_value++;
			s_ps.own_queue->Signal(s_ps.own_fence, s_ps.own_fence_value);
			if (s_ps.own_fence->GetCompletedValue() < s_ps.own_fence_value) {
				s_ps.own_fence->SetEventOnCompletion(s_ps.own_fence_value, s_ps.own_fence_event);
				WaitForSingleObject(s_ps.own_fence_event, INFINITE);
			}
		}
	}

	// D3D11 zero-copy (#195): Unity rendered into the swapchain image on the SAME device
	// the runtime weaves from. Flush Unity's immediate context so the runtime's weave in
	// xrEndFrame reads the FINISHED render (not mid-flight) — required for coherency on the
	// shared device. Short startup trace of the submit stages; bump the gate to debug the
	// editor Play-Mode deadlock (~75 frames).
	static unsigned d11_frames = 0;
	int d11_diag = (s_ps.graphics_api == DXR_GFX_D3D11) && (d11_frames < 3);
	if (s_ps.graphics_api == DXR_GFX_D3D11 && !s_ps.d3d11_bridge) {
		// Zero-copy only: Unity rendered into the swapchain image on the shared device.
		// (Editor bridge drains the OWN context before xrEndFrame instead — see below.)
		if (d11_diag) ps_log("[DisplayXR-PROV] D3D11 submit[%u]: pre-flush (img=%u)\n", d11_frames, image_index);
		if (s_ps.unity_d3d11_context) s_ps.unity_d3d11_context->Flush();
		if (d11_diag) ps_log("[DisplayXR-PROV] D3D11 submit[%u]: flushed, pre-release\n", d11_frames);
	}
#elif defined(__APPLE__)
	{
	// Metal ZERO-COPY (#204): Unity already rendered each eye straight into the
	// acquired image's slice views — nothing to copy. Order the compositor's
	// weave (encoded on the session queue at xrEndFrame) after Unity's renders
	// with encoder-less signal/wait CBs.
	if (s_ps.graphics_api == DXR_GFX_METAL)
		dxr_prov_metal_order_weave(s_ps.metal_queue);
	}
	static unsigned d11_frames = 0;
	int d11_diag = 0;
#else
	{
	// Linux (#249): Vulkan is the only backend and its arm above already did the
	// ordering (dxr_pvk_signal_unity_done) and the copy. Nothing further here — the
	// braces exist so the `else` above has a statement to bind to.
	}
	static unsigned d11_frames = 0;
	int d11_diag = 0;
#endif

	if (s_ps.image_acquired) {
		XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
		s_ps.pfn_release_swapchain_image(s_ps.swapchain, &ri);
		s_ps.image_acquired = 0;
		if (subf_trace) ps_log("[DisplayXR-PROV] submit_frame[%u]: RELEASED image %u\n", s_subf_n - 1, image_index);
	} else if (subf_trace) {
		ps_log("[DisplayXR-PROV] submit_frame[%u]: no image_acquired to release\n", s_subf_n - 1);
	}
	if (d11_diag) ps_log("[DisplayXR-PROV] D3D11 submit[%u]: released, building layers\n", d11_frames);

	// Build the projection layer. Submit the ACTIVE mode's view count (#172 P4, #1486):
	// 2 in stereo 3D (array layers 0/1), 1 in hardware 2D (layer 0 only = a single tile). The
	// runtime composites only the submitted views, so 2D shows one clean view (no weave
	// ghost) even though Unity rendered both eyes into the 2-slice bridge.
	uint32_t n = submit_n;
	if (n > s_ps.view_count) n = s_ps.view_count;
	if (n == 0) {
		if (subf_trace) ps_log("[DisplayXR-PROV] submit_frame[%u]: BAIL (n=0, submit_n=%u view_count=%u) -> end_frame_empty\n",
		                       s_subf_n - 1, submit_n, s_ps.view_count);
		dxr_prov_end_frame_empty(); return 0;
	}
	XrCompositionLayerProjectionView pv[DXR_PROV_MAX_VIEWS] = {};
	for (uint32_t eye = 0; eye < n; eye++) {
		pv[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
		pv[eye].pose.position = XrVector3f{ s_ps.views[eye].position[0],
		                                    s_ps.views[eye].position[1],
		                                    s_ps.views[eye].position[2] };
		pv[eye].pose.orientation = XrQuaternionf{ s_ps.views[eye].orientation[0],
		                                          s_ps.views[eye].orientation[1],
		                                          s_ps.views[eye].orientation[2],
		                                          s_ps.views[eye].orientation[3] };
		pv[eye].fov.angleLeft  = s_ps.views[eye].fov[0];
		pv[eye].fov.angleRight = s_ps.views[eye].fov[1];
		pv[eye].fov.angleUp    = s_ps.views[eye].fov[2];
		pv[eye].fov.angleDown  = s_ps.views[eye].fov[3];
		// SPI: each eye is array slice 0/1; imageRect is the active render
		// sub-region (window×scaleXY) within the worst-case-sized slice.
		uint32_t rw = s_ps.render_w ? s_ps.render_w : s_ps.sc_width;
		uint32_t rh = s_ps.render_h ? s_ps.render_h : s_ps.sc_height;
		pv[eye].subImage.swapchain = s_ps.swapchain;
		pv[eye].subImage.imageRect.offset = {0, 0};
		pv[eye].subImage.imageRect.extent = {(int32_t)rw, (int32_t)rh};
		pv[eye].subImage.imageArrayIndex = eye; // SPI: left=0, right=1
	}

	// Zones (#166 Phase B): bind the projection layer's views into the zone rect.
	// SAME instance/values as the locate chain; the submit values are authoritative.
	XrDisplayZoneDXR submit_zone = {XR_TYPE_DISPLAY_ZONE_DXR};
	// Per-zone opt-in edge feather (unity#238, spec v3): chained on the zone's
	// next at SUBMIT only (locate chains are ignored by the runtime). Structs
	// persist until xrEndFrame below, like the zones themselves.
	XrDisplayZoneFeatherDXR submit_zone_feather = {XR_TYPE_DISPLAY_ZONE_FEATHER_DXR};
	int zone_frame = ps_zone_active();
	if (zone_frame) {
		submit_zone.zoneId = s_ps.zone_id ? s_ps.zone_id : 1;
		submit_zone.rect.offset = {s_ps.zone_x, s_ps.zone_y};
		submit_zone.rect.extent = {s_ps.zone_w, s_ps.zone_h};
		if (s_app_zone_feather[0] > 0.0f) {
			submit_zone_feather.radiusPx = s_app_zone_feather[0];
			submit_zone.next = &submit_zone_feather;
		}
	}

	XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
	layer.next = zone_frame ? (const void *)&submit_zone : NULL;
	// Transparent (ALPHA_BLEND) session: the runtime alpha-gates the projection
	// layer against the environment (compose-under-bg desktop) using the texture
	// alpha, so regions transparent in ALL views become pure see-through and the
	// desktop fill only shows in de-occluded regions. Without this flag the layer
	// reads as opaque-over-environment and the composed-under desktop bleeds through
	// everywhere at partial alpha. Matches Unity's own projection layer
	// (XrCompositionLayerFlags.SourceAlpha) and the runtime's cube_zones handle test.
	// Unity's eye texture is premultiplied (SourceAlpha, no UNPREMULTIPLIED bit).
	layer.layerFlags = (s_ps.transparent_requested && s_ps.alpha_blend_supported)
	        ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;
	layer.space = s_ps.local_space;
	layer.viewCount = n;
	layer.views = pv;

	// Extra 3D zones (#166 Phase B2): copy each bridge → its swapchain + build a
	// zone-chained projection layer. Structs persist until xrEndFrame below.
	XrCompositionLayerProjectionView extra_pv[PS_MAX_ZONES - 1][2] = {};
	XrCompositionLayerProjection     extra_layer[PS_MAX_ZONES - 1] = {};
	XrDisplayZoneDXR                 extra_zone_struct[PS_MAX_ZONES - 1] = {};
	XrDisplayZoneFeatherDXR          extra_zone_feather[PS_MAX_ZONES - 1] = {};
	int extra_has[PS_MAX_ZONES - 1] = {};
	for (uint32_t i = 0; i < s_ps.extra_zone_count; i++) {
		ProviderExtraZone *z = &s_ps.extra_zones[i];
		if (!z->valid || z->view_count < 2 || !z->swapchain_created) continue;
		ps_copy_extra_zone(z);
		for (uint32_t eye = 0; eye < 2; eye++) {
			extra_pv[i][eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
			extra_pv[i][eye].pose.position = XrVector3f{ z->views[eye].position[0], z->views[eye].position[1], z->views[eye].position[2] };
			extra_pv[i][eye].pose.orientation = XrQuaternionf{ z->views[eye].orientation[0], z->views[eye].orientation[1], z->views[eye].orientation[2], z->views[eye].orientation[3] };
			extra_pv[i][eye].fov.angleLeft  = z->views[eye].fov[0];
			extra_pv[i][eye].fov.angleRight = z->views[eye].fov[1];
			extra_pv[i][eye].fov.angleUp    = z->views[eye].fov[2];
			extra_pv[i][eye].fov.angleDown  = z->views[eye].fov[3];
			extra_pv[i][eye].subImage.swapchain = z->swapchain;
			extra_pv[i][eye].subImage.imageRect.offset = {0, 0};
			extra_pv[i][eye].subImage.imageRect.extent = {(int32_t)z->sc_width, (int32_t)z->sc_height};
			extra_pv[i][eye].subImage.imageArrayIndex = eye;
		}
		extra_zone_struct[i].type = XR_TYPE_DISPLAY_ZONE_DXR;
		extra_zone_struct[i].zoneId = z->zone_id;
		extra_zone_struct[i].rect.offset = {z->rect_x, z->rect_y};
		extra_zone_struct[i].rect.extent = {z->rect_w, z->rect_h};
		if (s_app_zone_feather[i + 1] > 0.0f) {
			extra_zone_feather[i].type = XR_TYPE_DISPLAY_ZONE_FEATHER_DXR;
			extra_zone_feather[i].radiusPx = s_app_zone_feather[i + 1];
			extra_zone_struct[i].next = &extra_zone_feather[i];
		}
		extra_layer[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
		extra_layer[i].next = &extra_zone_struct[i];
		extra_layer[i].layerFlags = (s_ps.transparent_requested && s_ps.alpha_blend_supported)
		        ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;
		extra_layer[i].space = s_ps.local_space;
		extra_layer[i].viewCount = 2;
		extra_layer[i].views = extra_pv[i];
		extra_has[i] = 1;
	}

	// Local2D band(s): post-weave 2D content at a client-window pixel rect,
	// composited over the woven 3D (the "glass over 3D" 2D zone). Inactive when no
	// rect/bridge is registered.
	XrCompositionLayerLocal2DDXR l2d_layer = {};
	int has_l2d = ps_submit_local2d(&l2d_layer);

	// Window-space UI (HUD). Composites over everything (fractional coords + disparity).
	XrCompositionLayerWindowSpaceDXR wsui_layer[PS_MAX_WSUI] = {};
	int wsui_has[PS_MAX_WSUI] = {};
	int has_wsui = 0;
	for (int i = 0; i < PS_MAX_WSUI; i++) {
		wsui_has[i] = ps_submit_wsui(i, &wsui_layer[i]);
		has_wsui |= wsui_has[i];
	}

	// Order: 3D projections (primary + extra zones) under, Local2D bands over the 3D,
	// HUD on top (canonical zones rule — 1 zone projection per 3D zone + 1 Local2D per
	// 2D band, all ALPHA_BLEND).
	const XrCompositionLayerBaseHeader *layers[PS_MAX_ZONES + 1 + PS_MAX_WSUI]; // zones + Local2D + wsui slots
	uint32_t lc = 0;
	layers[lc++] = (const XrCompositionLayerBaseHeader *)&layer;
	for (uint32_t i = 0; i < s_ps.extra_zone_count; i++)
		if (extra_has[i]) layers[lc++] = (const XrCompositionLayerBaseHeader *)&extra_layer[i];
	if (has_l2d)  layers[lc++] = (const XrCompositionLayerBaseHeader *)&l2d_layer;
	for (int i = 0; i < PS_MAX_WSUI; i++)
		if (wsui_has[i]) layers[lc++] = (const XrCompositionLayerBaseHeader *)&wsui_layer[i];

	// D3D11 (#195): make sure the runtime's weave in xrEndFrame reads FINISHED content.
	// EDITOR bridge: the primary + secondary copies all ran on the OWN immediate context —
	// drain it (flush + CPU wait). PLAYER zero-copy: the secondary layers same-device-copied
	// AFTER the primary flush above, so flush Unity's context once more (only if a secondary
	// layer is present).
#ifdef _WIN32
	if (s_ps.graphics_api == DXR_GFX_D3D11) {
		if (s_ps.d3d11_bridge) {
			if (d11_diag) ps_log("[DisplayXR-PROV] D3D11 submit[%u]: own-context drain (lc=%u)\n", d11_frames, lc);
			ps_d3d11_ctx_drain(s_ps.own_d3d11_context, s_ps.own_d3d11_device);
		} else if (s_ps.unity_d3d11_context && lc > 1) {
			if (d11_diag) ps_log("[DisplayXR-PROV] D3D11 submit[%u]: secondary-layer flush (lc=%u)\n", d11_frames, lc);
			s_ps.unity_d3d11_context->Flush();
		}
	}
#endif

	XrFrameEndInfo ei = {XR_TYPE_FRAME_END_INFO};
	ei.displayTime = s_ps.predicted_display_time;
	ei.environmentBlendMode = (s_ps.transparent_requested && s_ps.alpha_blend_supported)
	        ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND
	        : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	ei.layerCount = lc;
	ei.layers = layers;
	// XR_DXR_depth_budget v2 (#318): tell the runtime WHERE this frame's content
	// projects, so it measures only the desktop the content is drawn over. Purely
	// advisory - no value of any field can fail xrEndFrame, and an app with no
	// DisplayXRContentBounds component chains nothing and gets the whole canvas.
	// Lifetime: `content_bounds` must outlive the xrEndFrame call below.
	XrContentBoundsDXR content_bounds = {XR_TYPE_CONTENT_BOUNDS_DXR};
	if (ps_build_content_bounds(&content_bounds.bounds)) {
		content_bounds.marginNormalized = s_ps.content_bounds_margin;
		content_bounds.next = ei.next;
		ei.next = &content_bounds;
	}
	// v3 (#318): the silhouette itself, chained BESIDE the bounds rect rather than
	// instead of it — the runtime prefers the mask and falls back to the rect, so a
	// v2 runtime (which ignores the unknown struct) still gets the narrowing it
	// understands. The lock is held across xrEndFrame because the runtime copies the
	// cells during the call and the readback thread may otherwise realloc under it.
	XrContentMaskDXR content_mask = {XR_TYPE_CONTENT_MASK_DXR};
	if (s_ps.depth_budget_version >= 3) {
		uint32_t mw = 0, mh = 0;
		if (ps_snapshot_content_mask(&mw, &mh) != 0) {
			content_mask.width = mw;
			content_mask.height = mh;
			content_mask.strideBytes = mw;
			content_mask.cells = s_ps.content_mask_submit;
			content_mask.marginNormalized = s_ps.content_bounds_margin;
			content_mask.next = ei.next;
			ei.next = &content_mask;
		}
	}
	// (#471) Texture target: where this frame's woven texture is drawn. The xrEndFrame
	// value is the authoritative one (phase, canvas, reported state); nothing is
	// chained unless the session chained the binding and the rect resolves.
	XrWin32TextureTargetFrameDXR tt_frame;
	ei.next = dxr_tt_chain_frame(&tt_frame, ei.next, ei.displayTime, 1);
	if (d11_diag) ps_log("[DisplayXR-PROV] D3D11 submit[%u]: pre-xrEndFrame (layers=%u)\n", d11_frames, lc);
	if (subf_trace) ps_log("[DisplayXR-PROV] submit_frame[%u]: xrEndFrame layers=%u (views n=%u)\n", s_subf_n - 1, lc, n);
	XrResult r = s_ps.pfn_end_frame(s_ps.session, &ei);
	if (ei.next == &tt_frame) dxr_tt_on_frame_end_result(r);
	if (subf_trace) ps_log("[DisplayXR-PROV] submit_frame[%u]: post-xrEndFrame r=%d\n", s_subf_n - 1, r);
	if (d11_diag) ps_log("[DisplayXR-PROV] D3D11 submit[%u]: post-xrEndFrame r=%d\n", d11_frames, r);
	if (s_ps.graphics_api == DXR_GFX_D3D11 && d11_frames < 100000) d11_frames++;
	if (XR_FAILED(r)) {
		ps_log("[DisplayXR-PROV] xrEndFrame failed: %d\n", r);
		ps_check_lost(r, "xrEndFrame");
#if defined(ENABLE_VULKAN)
		// #336 safety net: window-space layers are new on Vulkan. If the runtime rejects a
		// frame that carried one, stop sending it — otherwise every frame is rejected
		// whole and the panel stays black.
		if (has_wsui && s_ps.graphics_api == DXR_GFX_VULKAN && r == XR_ERROR_LAYER_INVALID &&
		    !s_wsui_vk_disabled) {
			s_wsui_vk_disabled = 1;
			ps_log("[DisplayXR-PROV] wsui: runtime rejected a frame carrying window-space "
			       "layers on Vulkan (XR_ERROR_LAYER_INVALID) — wsui disabled until the next "
			       "session\n");
		}
#endif
		return 0;
	}

#ifdef _WIN32
	// (#480) Editor texture mode, Linear project: refresh what Unity's mirror blit samples.
	ps_probe_refresh_mirror_d3d11();
#endif

#ifdef _WIN32
	// PROBE (DISPLAYXR_PROV_BRIDGE_READBACK=1): once, read back the copy-source bridge to
	// tell whether Unity's render ever lands in it (ordering/sync bug) vs never (wrong
	// texture). D3D12 only.
	if (s_ps.graphics_api != DXR_GFX_D3D11) {
		static int s_brd = -1;
		if (s_brd < 0) { const char *e = getenv("DISPLAYXR_PROV_BRIDGE_READBACK");
		                 s_brd = (e && e[0] && e[0] != '0') ? 1 : 0; }
		if (s_brd) ps_diag_readback_bridge_once();
	}
#endif

#ifdef _WIN32  // weave-to-texture PROBE readback is Windows/D3D-only
	// Weave-to-texture PROBE: ON-DEMAND readback of the runtime-woven shared texture.
	// Touch %TEMP%\displayxr_woven_trigger to dump the CURRENT woven output (any frame,
	// e.g. while the Game tab is maximized) → displayxr_prov_woven_ondemand.bmp. Lets us
	// FFT the interlace phase top-vs-bottom to localize the maximize seam. Own-device,
	// coherent (same path as the one-shot below).
	if (s_probe_readback && s_probe_handle) {
		const char *tmp = getenv("TEMP"); if (!tmp || !*tmp) tmp = ".";
		char trig[512];
		_snprintf_s(trig, sizeof(trig), _TRUNCATE, "%s\\displayxr_woven_trigger", tmp);
		if (GetFileAttributesA(trig) != INVALID_FILE_ATTRIBUTES) {
			DeleteFileA(trig);
			char opath[512];
			_snprintf_s(opath, sizeof(opath), _TRUNCATE, "%s\\displayxr_prov_woven_ondemand.bmp", tmp);
			if (s_ps.graphics_api == DXR_GFX_D3D11) {
				ID3D11Device *dev = s_ps.d3d11_bridge ? s_ps.own_d3d11_device : s_ps.unity_d3d11_device;
				ID3D11DeviceContext *ctx = s_ps.d3d11_bridge ? s_ps.own_d3d11_context : s_ps.unity_d3d11_context;
				ps_probe_dump_d3d11(dev, ctx, s_probe_tex11, opath);
			} else {
				ps_probe_dump_d3d12(opath);
			}
		}
	}

	// Weave-to-texture PROBE: one-shot readback of the runtime-woven shared texture
	// after the warmup gate. The runtime wove into it during xrEndFrame above.
	if (s_probe_readback && s_probe_handle && !s_probe_dumped) {
		if (++s_probe_frames >= kProbeDumpFrame) {
			char path[512]; ps_probe_path(path, sizeof(path));
			if (s_ps.graphics_api == DXR_GFX_D3D11) {
				ID3D11Device *dev = s_ps.d3d11_bridge ? s_ps.own_d3d11_device
				                                      : s_ps.unity_d3d11_device;
				ID3D11DeviceContext *ctx = s_ps.d3d11_bridge ? s_ps.own_d3d11_context
				                                             : s_ps.unity_d3d11_context;
				ps_probe_dump_d3d11(dev, ctx, s_probe_tex11, path);
			} else {
				ps_probe_dump_d3d12(path);
			}
			// Localize the black: also dump the PRE-WEAVE eye texture (what Unity
			// rendered into the bridge). Eye has content + shared black => lost in
			// the weave/texture handoff. Eye also black => upstream (Unity render).
			if (s_ps.graphics_api == DXR_GFX_D3D11 && s_ps.d3d11_bridge && s_ps.d3d11_bridge_own_eye[0]) {
				const char *tmp = getenv("TEMP"); if (!tmp || !*tmp) tmp = ".";
				char epath[512];
				_snprintf_s(epath, sizeof(epath), _TRUNCATE, "%s\\displayxr_prov_eye0_preweave.bmp", tmp);
				ps_probe_dump_d3d11(s_ps.own_d3d11_device, s_ps.own_d3d11_context,
				                    s_ps.d3d11_bridge_own_eye[0], epath);
			}
			// Cross-device coherence check: dump the UNITY-side view of the woven
			// texture. If the own-side readback has content but this is black, the
			// GameView blit reads black because Unity's device doesn't see the
			// runtime's writes without a shared-fence sync.
			if (s_probe_tex_unity && s_ps.unity_d3d11_device) {
				ID3D11DeviceContext *uctx = NULL;
				s_ps.unity_d3d11_device->GetImmediateContext(&uctx);
				if (uctx) {
					const char *tmp = getenv("TEMP"); if (!tmp || !*tmp) tmp = ".";
					char upath[512];
					_snprintf_s(upath, sizeof(upath), _TRUNCATE, "%s\\displayxr_prov_woven_unityside.bmp", tmp);
					ps_probe_dump_d3d11(s_ps.unity_d3d11_device, uctx, s_probe_tex_unity, upath);
					uctx->Release();
				}
			}
			s_probe_dumped = 1;
		}
	}
#endif // _WIN32 — weave-to-texture PROBE readback
	return 1;
}

void dxr_prov_end_frame_empty(void)
{
	if (!s_ps.frame_begun) return;
	s_ps.frame_begun = 0;
	// Release any swapchain image acquired this frame BEFORE ending it. dxr_prov_begin_frame
	// acquires the primary image up front, but a frame that ends empty (shouldRender=false, or
	// no submittable views) skips dxr_prov_submit_frame — which is the only other place the
	// release happens. Leaving the image acquired is fatal on a 1-image swapchain (the shell/
	// IPC service compositor allocates exactly 1): the next xrAcquireSwapchainImage then fails
	// with CALL_ORDER_INVALID every frame, spinning the pump and submitting nothing (black tile).
	// Also release the extra 3D zones' images (acquired in ps_locate_extra_zones) for the same
	// reason — inert when no zones are active (the BiRP workspace tile).
	if (s_ps.image_acquired && s_ps.swapchain && s_ps.pfn_release_swapchain_image) {
		XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
		s_ps.pfn_release_swapchain_image(s_ps.swapchain, &ri);
		s_ps.image_acquired = 0;
	}
	for (uint32_t i = 0; i < s_ps.extra_zone_count && i < (PS_MAX_ZONES - 1); i++) {
		ProviderExtraZone *z = &s_ps.extra_zones[i];
		if (z->image_acquired && z->swapchain && s_ps.pfn_release_swapchain_image) {
			XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
			s_ps.pfn_release_swapchain_image(z->swapchain, &ri);
			z->image_acquired = 0;
		}
	}
	XrFrameEndInfo ei = {XR_TYPE_FRAME_END_INFO};
	ei.displayTime = s_ps.predicted_display_time;
	ei.environmentBlendMode = (s_ps.transparent_requested && s_ps.alpha_blend_supported)
	        ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND
	        : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	ei.layerCount = 0;
	ei.layers = NULL;
	ps_check_lost(s_ps.pfn_end_frame(s_ps.session, &ei), "xrEndFrame (empty)");
}

// ============================================================================
// Tunables / pose / queries
// ============================================================================

void dxr_prov_set_tunables(float ipd_factor, float parallax_factor,
                           float perspective_factor, float virtual_display_height,
                           float inv_convergence_distance, float fov_override,
                           float near_z, float far_z, int camera_centric)
{
	s_ps.ipd_factor = ipd_factor;
	s_ps.parallax_factor = parallax_factor;
	s_ps.perspective_factor = perspective_factor;
	s_ps.virtual_display_height = virtual_display_height;
	s_ps.inv_convergence_distance = inv_convergence_distance;
	s_ps.fov_override = fov_override;
	s_ps.near_z = near_z;            // owned by Unity's projection; stored, unused
	s_ps.far_z = far_z;
	s_ps.camera_centric = camera_centric;
	s_ps.tunables_set = 1;
}

void dxr_prov_set_camera_depth_scaling(int enabled)
{
	s_ps.camera_depth_scaling = enabled ? 1 : 0;
}

// XR_DXR_view_rig spec 4 (#2189): the rig descriptor to chain on xrLocateHandJointsEXT so
// the runtime returns the joints in the RIG frame the views are in (canvas-centred, the
// camera rig's nominal-viewer offset, the display rig's m2v; radii too).
//
// The hands must use EXACTLY the rig the views were located with, so the primary view
// locate (graphics thread, dxr_prov_begin_frame) snapshots its descriptor here and the
// hand locate (main thread) chains a copy. Rebuilding it from the live tunables instead
// (the #446 code) went wrong whenever the two disagreed: every session starts with
// s_ps zeroed (camera_centric = 0) and the C# driver does not push the app rig while
// the boot splash is up, so a camera-centric scene's first seconds were located with
// the default DISPLAY rig and the joints came back in the display frame (z = +0.145
// OpenXR = 0.145 m in front of the glass), which C# read as camera-relative: behind the
// camera (#446 partner rerun, 2026-11-03).
//
// The pose is IDENTITY: the C# side wants joints relative to the rig camera, which is
// what the rig frame is before the pose places it.
namespace {
std::mutex s_hand_rig_mx;
int s_hand_rig_kind;          // DXR_PROV_HAND_RIG_* of the last primary view locate (0 = none yet)
XrDisplayRigDXR s_hand_display_rig;
XrCameraRigDXR s_hand_camera_rig;
} // namespace

static void ps_hand_rig_reset(void)
{
	std::lock_guard<std::mutex> lk(s_hand_rig_mx);
	s_hand_rig_kind = DXR_PROV_HAND_RIG_NONE;
}

static void ps_hand_rig_record(const void *rig_chain, int app_rig)
{
	if (rig_chain == NULL) return;
	const XrPosef identity = {{0, 0, 0, 1}, {0, 0, 0}};
	std::lock_guard<std::mutex> lk(s_hand_rig_mx);
	if (((const XrBaseInStructure *)rig_chain)->type == XR_TYPE_CAMERA_RIG_DXR) {
		s_hand_camera_rig = *(const XrCameraRigDXR *)rig_chain;
		s_hand_camera_rig.next = NULL;
		s_hand_camera_rig.pose = identity;
		s_hand_rig_kind = DXR_PROV_HAND_RIG_CAMERA;
	} else {
		s_hand_display_rig = *(const XrDisplayRigDXR *)rig_chain;
		s_hand_display_rig.next = NULL;
		s_hand_display_rig.pose = identity;
		s_hand_rig_kind = app_rig ? DXR_PROV_HAND_RIG_DISPLAY : DXR_PROV_HAND_RIG_DEFAULT_DISPLAY;
	}
}

// After each primary view locate (graphics thread): hand the controllers' TU the rig
// frame those views were located in, from the descriptor actually chained. The TU
// always re-expresses poses relative to the rig pose; plane + scale are used only by
// its opt-in rig gain (displayxr_provider_input.h: a glass-registered stylus already
// comes back in the rig frame). The gain, for a metric display-relative (RIG_LOCAL)
// device at P o (s L), is the hand joints' mapping (spec 4/5):
//   display rig: plane at the rig pose,          k = perspectiveFactor * vH / canvas h
//   camera rig:  plane 1/conv in front (glass),  k = (2 tan(vFov/2) / conv) / canvas h
//                conv 0: nominalViewerZ in front, k = metersToVirtual
// Without XR_DXR_view_rig: identity scale at the pushed rig pose (or LOCAL).
static void ps_input_publish_rig(const void *rig_chain, float canvas_h_m)
{
	DxrInputRigFrame f;
	memset(&f, 0, sizeof(f));
	f.rig_pose = s_ps.display_pose_set ? s_ps.display_pose : XrPosef{{0, 0, 0, 1}, {0, 0, 0}};
	f.scale = 1.0f;
	f.kind = DXR_PROV_HAND_RIG_NONE;
	float canvas_h = canvas_h_m;
	if (!(canvas_h > 0.0f) && s_ps.display_info.is_valid) canvas_h = s_ps.display_info.height_m;
	if (s_ps.has_view_rig && rig_chain != NULL && canvas_h > 0.0f) {
		if (((const XrBaseInStructure *)rig_chain)->type == XR_TYPE_CAMERA_RIG_DXR) {
			const XrCameraRigDXR *c = (const XrCameraRigDXR *)rig_chain;
			f.rig_pose = c->pose;
			f.kind = DXR_PROV_HAND_RIG_CAMERA;
			if (c->convergenceDiopters > 0.0f) {
				const float d = 1.0f / c->convergenceDiopters;
				const float v = 2.0f * tanf(0.5f * c->verticalFov) * d; // virtual screen height at the glass
				f.plane_offset = XrVector3f{0.0f, 0.0f, -d};
				f.scale = v / canvas_h;
			} else {
				const float m2v = c->metersToVirtual > 0.0f ? c->metersToVirtual : 1.0f;
				const float nz = s_ps.display_info.is_valid ? s_ps.display_info.nominal_z : 0.0f;
				f.plane_offset = XrVector3f{0.0f, 0.0f, -nz * m2v};
				f.scale = m2v;
			}
		} else {
			const XrDisplayRigDXR *d = (const XrDisplayRigDXR *)rig_chain;
			f.rig_pose = d->pose;
			f.kind = s_ps.tunables_set ? DXR_PROV_HAND_RIG_DISPLAY : DXR_PROV_HAND_RIG_DEFAULT_DISPLAY;
			const float pf = d->perspectiveFactor > 0.0f ? d->perspectiveFactor : 1.0f;
			f.scale = pf * d->virtualDisplayHeight / canvas_h;
		}
		if (!(f.scale > 0.0f) || f.scale != f.scale) f.scale = 1.0f;
	}
	dxr_input_on_views_located(&f);
}

// Returns the chain head (one of the two caller-owned structs) or NULL when the runtime
// cannot do it — no XR_DXR_view_rig, or an advertised version below 4 (an older runtime
// ignores the struct and answers in base space without an error, so the version is the
// only gate). Before the session's first view locate it falls back to the live tunables
// (the runtime then resolves the canvas for that locate). Main thread.
const void *dxr_prov_hand_rig_chain(XrDisplayRigDXR *display_rig, XrCameraRigDXR *camera_rig, int *out_kind)
{
	if (out_kind) *out_kind = DXR_PROV_HAND_RIG_NONE;
	if (!s_ps.has_view_rig || s_ps.view_rig_version < 4 || display_rig == NULL || camera_rig == NULL)
		return NULL;
	{
		std::lock_guard<std::mutex> lk(s_hand_rig_mx);
		if (s_hand_rig_kind == DXR_PROV_HAND_RIG_CAMERA) {
			*camera_rig = s_hand_camera_rig;
			if (out_kind) *out_kind = s_hand_rig_kind;
			return camera_rig;
		}
		if (s_hand_rig_kind != DXR_PROV_HAND_RIG_NONE) {
			*display_rig = s_hand_display_rig;
			if (out_kind) *out_kind = s_hand_rig_kind;
			return display_rig;
		}
	}
	const XrPosef identity = {{0, 0, 0, 1}, {0, 0, 0}};
	if (s_ps.camera_centric) {
		*camera_rig = XrCameraRigDXR{XR_TYPE_CAMERA_RIG_DXR};
		camera_rig->pose = identity;
		camera_rig->ipdFactor = s_ps.tunables_set ? s_ps.ipd_factor : 1.0f;
		camera_rig->parallaxFactor = s_ps.tunables_set ? s_ps.parallax_factor : 1.0f;
		camera_rig->convergenceDiopters = s_ps.inv_convergence_distance;
		camera_rig->verticalFov = 2.0f * atanf(s_ps.fov_override);
		camera_rig->metersToVirtual = ps_camera_rig_m2v(); // as the view locate sends
		if (out_kind) *out_kind = DXR_PROV_HAND_RIG_CAMERA;
		return camera_rig;
	}
	*display_rig = XrDisplayRigDXR{XR_TYPE_DISPLAY_RIG_DXR};
	display_rig->pose = identity;
	display_rig->virtualDisplayHeight = ps_display_rig_vh();
	display_rig->ipdFactor = s_ps.tunables_set ? s_ps.ipd_factor : 1.0f;
	display_rig->parallaxFactor = s_ps.tunables_set ? s_ps.parallax_factor : 1.0f;
	display_rig->perspectiveFactor = s_ps.tunables_set ? s_ps.perspective_factor : 1.0f;
	if (out_kind) *out_kind = s_ps.tunables_set ? DXR_PROV_HAND_RIG_DISPLAY : DXR_PROV_HAND_RIG_DEFAULT_DISPLAY;
	return display_rig;
}

uint32_t dxr_prov_view_rig_version(void) { return s_ps.has_view_rig ? s_ps.view_rig_version : 0; }

void dxr_prov_set_display_pose(float px, float py, float pz,
                               float ox, float oy, float oz, float ow, int enabled)
{
	if (enabled) {
		// Unity (left-hand, +Z forward) → OpenXR (right-hand, -Z forward):
		// negate position Z, negate quaternion X/Y. Matches the standalone / hook.
		s_ps.display_pose.position = XrVector3f{px, py, -pz};
		s_ps.display_pose.orientation = XrQuaternionf{-ox, -oy, oz, ow};
		s_ps.display_pose_set = 1;
	} else {
		s_ps.display_pose_set = 0;
	}
}

// Expose the sent rig pose in the OpenXR frame (as stored). Returns 1 if a pose is
// set, 0 otherwise. Used by the render handoff to make deviceAnchorToEyePose
// rig-RELATIVE — the located views already bake this rig pose in, and Unity
// re-composes the same pose via the camera transform, so without subtracting it the
// rig origin is applied twice (drifts the URP foreground-clip plane; #166).
int dxr_prov_get_display_pose_oxr(float out_pos[3], float out_quat[4])
{
	if (!s_ps.display_pose_set) return 0;
	out_pos[0] = s_ps.display_pose.position.x;
	out_pos[1] = s_ps.display_pose.position.y;
	out_pos[2] = s_ps.display_pose.position.z;
	out_quat[0] = s_ps.display_pose.orientation.x;
	out_quat[1] = s_ps.display_pose.orientation.y;
	out_quat[2] = s_ps.display_pose.orientation.z;
	out_quat[3] = s_ps.display_pose.orientation.w;
	return 1;
}

void dxr_prov_get_display_info(DxrProvDisplayInfo *out_info)
{
	if (out_info) *out_info = s_ps.display_info;
}

int dxr_prov_has_view_rig(void) { return s_ps.has_view_rig; }

void dxr_prov_get_render_rect(uint32_t *out_w, uint32_t *out_h)
{
	if (out_w) *out_w = s_ps.render_w ? s_ps.render_w : s_ps.sc_width;
	if (out_h) *out_h = s_ps.render_h ? s_ps.render_h : s_ps.sc_height;
}

// ============================================================================
// Rendering modes (XR_DXR_display_info)
// ============================================================================

uint32_t dxr_prov_get_mode_count(void) { return s_ps.mode_count; }

int dxr_prov_get_mode_info(uint32_t index, DxrProvModeInfo *out_info)
{
	if (!out_info || index >= s_ps.mode_count) return 0;
	const XrDisplayRenderingModeInfoDXR *m = &s_ps.modes[index];
	out_info->mode_index = m->modeIndex;
	out_info->view_count = m->viewCount;
	out_info->tile_columns = m->tileColumns;
	out_info->tile_rows = m->tileRows;
	out_info->view_width_px = m->viewWidthPixels;
	out_info->view_height_px = m->viewHeightPixels;
	out_info->view_scale_x = m->viewScaleX;
	out_info->view_scale_y = m->viewScaleY;
	out_info->hardware_display_3d = (int)m->hardwareDisplay3D;
	out_info->is_active = (int)m->isActive;
	out_info->is_requestable = (int)m->isRequestable;
	strncpy(out_info->name, m->modeName, sizeof(out_info->name) - 1);
	out_info->name[sizeof(out_info->name) - 1] = '\0';
	return 1;
}

uint32_t dxr_prov_get_active_mode_index(void) { return s_ps.active_mode_index; }

// --- (#266) Placing the app window on the 3D display ----------------------------
//
// Reports the panel's virtual-desktop origin, and moves the app's own window onto it.
//
// THE MOVE IS DONE HERE, IN NATIVE, ON PURPOSE. The coordinates are signed virtual-
// desktop PHYSICAL pixels as a per-monitor-DPI-aware process sees them. Managed code
// in this plugin runs in Unity's process awareness, where Windows VIRTUALIZES geometry
// on any monitor whose scale differs from the primary's -- so handing these numbers to
// C# and calling Screen.MoveMainWindowTo / SetWindowPos from there lands the window in
// the wrong place on precisely the mixed-DPI multi-monitor rigs this feature exists to
// serve, while looking perfect on every single-monitor dev box. (Measured in #263 on a
// 300%/150% pair: a true x=2560 read as x=5120.) Keeping the coordinates entirely
// inside a per-monitor-aware context removes that failure mode by construction rather
// than by remembering to convert at each call site.
extern "C" void *displayxr_find_unity_hwnd(void);
#if defined(__linux__) && !defined(__ANDROID__)
extern "C" int displayxr_linux_move_app_window_to_rect(int x, int y, int w, int h);
#endif

int dxr_prov_get_display_desktop_origin(int *out_x, int *out_y)
{
	if (!s_ps.desktop_origin_valid) return 0;
	if (out_x) *out_x = (int)s_ps.desktop_origin_x;
	if (out_y) *out_y = (int)s_ps.desktop_origin_y;
	return 1;
}

int dxr_prov_get_runtime_version(char *buf, int len)
{
	if (!buf || len <= 0) return 0;
	buf[0] = 0;
	uint64_t v = s_runtime_version; // one aligned 64-bit read (written at instance creation)
	if (!v) return 0;
	snprintf(buf, (size_t)len, "%u.%u.%u", (unsigned)XR_VERSION_MAJOR(v), (unsigned)XR_VERSION_MINOR(v),
	         (unsigned)XR_VERSION_PATCH(v));
	return 1;
}

#if defined(_WIN32)
// Re-read the window after a move onto the panel, and fit it there if it does not fit.
// Call it only inside the per-monitor-aware scope dxr_prov_move_window_to_display pins:
// every rect here is a physical virtual-desktop rect, and so is the monitor's.
//
// The move crosses monitors, so Windows sends WM_DPICHANGED and Unity's player applies
// the suggested rect: the window keeps its LOGICAL size, which on a higher-scale panel is
// a larger PHYSICAL one, and keeps the top-left that was centred for the OLD size.
// Measured on a 150 % main display + 300 % 3840x2160 panel: 1942x1136 at (-2891,512)
// became 3884x2272 (client 3848x2169) - bigger than the panel and overhanging onto the
// main display. A window larger than the panel is one the runtime's output-device split
// refuses every frame (COPY EXTENT MISMATCH -> black panel; runtime #1575 / #1603 class),
// and the saved size is what the player opens with next time.
//
// Same rule as the Linux placement (#357): a window that does not fit is reduced to fit
// the panel's work area, keeping its aspect, and centred; one that fits but overhangs is
// only re-centred. The comparison uses the VISIBLE frame (DWM extended frame bounds), so
// the invisible resize borders of a window that sits flush with the panel do not count
// as overhang. A no-op when the window already lies inside the panel.
static void ps_fit_window_to_monitor(HWND hwnd, const MONITORINFO *mi)
{
	RECT wr = {0, 0, 0, 0};
	if (!GetWindowRect(hwnd, &wr)) return;
	RECT vis = wr;
	if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &vis, sizeof(vis))) ||
	    vis.right <= vis.left || vis.bottom <= vis.top) {
		vis = wr;
	}
	if (vis.left >= mi->rcMonitor.left && vis.top >= mi->rcMonitor.top &&
	    vis.right <= mi->rcMonitor.right && vis.bottom <= mi->rcMonitor.bottom) {
		return; // inside the panel: nothing to do
	}

	const RECT *area = &mi->rcWork;
	if (area->right <= area->left || area->bottom <= area->top) area = &mi->rcMonitor;
	const int aw = (int)(area->right - area->left), ah = (int)(area->bottom - area->top);

	// Invisible border on each side = window rect minus visible frame.
	const int bl = (int)(vis.left - wr.left), bt = (int)(vis.top - wr.top);
	const int bx = bl + (int)(wr.right - vis.right), by = bt + (int)(wr.bottom - vis.bottom);
	const int vw = (int)(vis.right - vis.left), vh = (int)(vis.bottom - vis.top);

	int fvw = vw, fvh = vh;
	if (vw > aw || vh > ah) {
		const double sx = (double)aw / (double)vw, sy = (double)ah / (double)vh;
		const double s = sx < sy ? sx : sy;
		fvw = (int)((double)vw * s);
		fvh = (int)((double)vh * s);
	}
	const bool resized = (fvw != vw || fvh != vh);
	const int x = (int)area->left + (aw - fvw) / 2 - bl;
	const int y = (int)area->top + (ah - fvh) / 2 - bt;
	const BOOL ok = SetWindowPos(hwnd, NULL, x, y, fvw + bx, fvh + by,
	                             SWP_NOZORDER | SWP_NOACTIVATE | (resized ? 0 : SWP_NOSIZE));
	ps_log("[DisplayXR-PROV] move_window_to_display: after the move the window is %dx%d at "
	       "(%d,%d), not inside the panel (%d,%d %dx%d) - %s to %dx%d at (%d,%d) rc=%d\n",
	       vw, vh, (int)vis.left, (int)vis.top, (int)mi->rcMonitor.left, (int)mi->rcMonitor.top,
	       (int)(mi->rcMonitor.right - mi->rcMonitor.left), (int)(mi->rcMonitor.bottom - mi->rcMonitor.top),
	       resized ? "fitted" : "re-centred", fvw, fvh, x + bl, y + bt, ok ? 1 : 0);
}

// A full-screen window: no title bar and no sizing frame (WS_POPUP-style), not maximized,
// and covering the whole of the monitor it is on. That is Unity's FullScreenWindow
// ("borderless full screen", a WS_POPUP window the size of the monitor), and the same
// shape made any other way. Windows does not report it as maximized, so IsZoomed() does
// not catch it. Read it BEFORE the move, on the monitor the window is leaving: after the
// move it covers nothing yet. A borderless window that does not cover its monitor (a
// chrome-less windowed app; a transparent overlay app's main window, parked off-screen)
// is an ordinary window and gets ps_fit_window_to_monitor.
static bool ps_window_is_full_screen(LONG_PTR style, const RECT *wr, HMONITOR cur)
{
	if ((style & WS_CAPTION) == WS_CAPTION || (style & WS_THICKFRAME) != 0) return false;
	if ((style & (WS_MAXIMIZE | WS_MINIMIZE)) != 0) return false; // left alone, as before
	MONITORINFO cmi;
	cmi.cbSize = sizeof(MONITORINFO);
	if (!cur || !GetMonitorInfo(cur, &cmi)) return false;
	return wr->left <= cmi.rcMonitor.left && wr->top <= cmi.rcMonitor.top &&
	       wr->right >= cmi.rcMonitor.right && wr->bottom >= cmi.rcMonitor.bottom;
}

// After the move, make a full-screen window (ps_window_is_full_screen) cover the panel's
// whole monitor: rcMonitor, not the work area, and no aspect fit. Same inside-the-pinned-
// scope rule as ps_fit_window_to_monitor. It is what Unity does itself when it moves a
// full-screen window to another display (Screen.MoveMainWindowTo "snaps the position to
// the top left corner of the display and resizes it to fit"). The work-area fit would
// make it a letterboxed borderless window that leaves the taskbar strip of the panel
// uncovered. Leaving it alone would keep whatever WM_DPICHANGED made of it, which on a
// higher-scale panel is a window larger than the panel (2560x1600 at 150 % becomes
// 5120x3200 on a 300 % panel): the black-panel case above. A no-op when the player
// already re-fitted itself to the panel.
static void ps_cover_monitor(HWND hwnd, const MONITORINFO *mi)
{
	const RECT &m = mi->rcMonitor;
	const int mw = (int)(m.right - m.left), mh = (int)(m.bottom - m.top);
	RECT wr = {0, 0, 0, 0};
	if (!GetWindowRect(hwnd, &wr)) return;
	if (EqualRect(&wr, &m)) {
		ps_log("[DisplayXR-PROV] move_window_to_display: the full-screen window covers the panel "
		       "(%d,%d %dx%d)\n",
		       (int)m.left, (int)m.top, mw, mh);
		return;
	}
	const BOOL ok = SetWindowPos(hwnd, NULL, (int)m.left, (int)m.top, mw, mh, SWP_NOZORDER | SWP_NOACTIVATE);
	RECT now = {0, 0, 0, 0};
	GetWindowRect(hwnd, &now);
	ps_log("[DisplayXR-PROV] move_window_to_display: after the move the full-screen window is %dx%d "
	       "at (%d,%d) - covering the panel (%d,%d %dx%d) rc=%d, now %dx%d at (%d,%d)\n",
	       (int)(wr.right - wr.left), (int)(wr.bottom - wr.top), (int)wr.left, (int)wr.top, (int)m.left,
	       (int)m.top, mw, mh, ok ? 1 : 0, (int)(now.right - now.left), (int)(now.bottom - now.top),
	       (int)now.left, (int)now.top);
}
#endif

// @p at_start: DisplayXRTargetDisplay's move once the session runs, not one the app
// asks for later. Only the native-Wayland path tells them apart (the size the window
// keeps, see dxr_wl_move_player_to_panel_at_start); Windows and X11 move the same.
static int ps_move_window_to_display(int at_start)
{
#if defined(_WIN32)
	(void)at_start;
	if (!s_ps.desktop_origin_valid) {
		ps_log("[DisplayXR-PROV] move_window_to_display: no desktop origin (runtime < v16)\n");
		return 0;
	}
	// (#266 / v18) When the runtime advertises v18 it also tells us whether it genuinely
	// located the panel. panel_confirmed == 0 means the origin is a fallback-to-primary
	// rect (sim_display, or a platform whose panel plumbing is still open, runtime#715)
	// -- a valid monitor rect, but NOT a 3D panel, so we must not drag the window onto
	// it. panel_confirmed == -1 means a v16 runtime that cannot answer the question, so
	// we keep the original v16 behaviour and move on origin-valid alone.
	if (s_ps.panel_confirmed == 0) {
		ps_log("[DisplayXR-PROV] move_window_to_display: runtime did not confirm a 3D panel "
		       "(fallback-to-primary rect) - leaving the window where it is (#266 v18)\n");
		return 0;
	}
	HWND hwnd = (HWND)displayxr_find_unity_hwnd();
	if (!hwnd || !IsWindow(hwnd)) {
		ps_log("[DisplayXR-PROV] move_window_to_display: no app window\n");
		return 0;
	}

	DPI_AWARENESS_CONTEXT prev = SetThreadDpiAwarenessContext(
		DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	int rc = 0;
	MONITORINFO mi;
	mi.cbSize = sizeof(MONITORINFO);
	POINT pt;
	pt.x = s_ps.desktop_origin_x;
	pt.y = s_ps.desktop_origin_y;
	HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
	if (!mon) {
		ps_log("[DisplayXR-PROV] move_window_to_display: no monitor at (%d,%d) - "
		       "display arrangement changed since session start?\n",
		       (int)s_ps.desktop_origin_x, (int)s_ps.desktop_origin_y);
	} else if (GetMonitorInfo(mon, &mi)) {
		RECT wr;
		wr.left = wr.top = wr.right = wr.bottom = 0;
		GetWindowRect(hwnd, &wr);
		int ww = (int)(wr.right - wr.left), wh = (int)(wr.bottom - wr.top);
		int mw = (int)(mi.rcMonitor.right - mi.rcMonitor.left);
		int mh = (int)(mi.rcMonitor.bottom - mi.rcMonitor.top);

		// Already there: do nothing. The common case is a user who has ALREADY
		// worked around #266 by making the panel their primary display, and a
		// pointless move would hand them a window jump they did not have before.
		HMONITOR cur = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
		if (cur == mon) {
			ps_log("[DisplayXR-PROV] move_window_to_display: already on the 3D display\n");
			rc = 1;
		} else {
			// Full-screen on the monitor it is leaving? Only answerable now.
			const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
			const bool full_screen = ps_window_is_full_screen(style, &wr, cur);
			// Centre it, and clamp so a window LARGER than the panel still lands
			// with its top-left on the panel rather than off the top/left edge
			// where the title bar becomes unreachable.
			int x = (int)mi.rcMonitor.left + (mw - ww) / 2;
			int y = (int)mi.rcMonitor.top  + (mh - wh) / 2;
			if (x < (int)mi.rcMonitor.left) x = (int)mi.rcMonitor.left;
			if (y < (int)mi.rcMonitor.top)  y = (int)mi.rcMonitor.top;
			rc = SetWindowPos(hwnd, NULL, x, y, 0, 0,
			                  SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) ? 1 : 0;
			ps_log("[DisplayXR-PROV] move_window_to_display: (%d,%d) %dx%d -> (%d,%d) on "
			       "monitor (%d,%d %dx%d) rc=%d style=0x%08x%s\n",
			       (int)wr.left, (int)wr.top, ww, wh, x, y,
			       (int)mi.rcMonitor.left, (int)mi.rcMonitor.top, mw, mh, rc,
			       (unsigned)(DWORD)style, full_screen ? " full-screen" : "");
			if (rc && !IsZoomed(hwnd) && !IsIconic(hwnd)) {
				if (full_screen)
					ps_cover_monitor(hwnd, &mi);
				else
					ps_fit_window_to_monitor(hwnd, &mi);
			}
		}
	}

	if (prev) SetThreadDpiAwarenessContext(prev);
	return rc;
#elif defined(__linux__) && !defined(__ANDROID__)
	// Native-Wayland player: no X11 desktop coordinates are needed (or meaningful:
	// at a fractional scale the runtime's X11 rect is the scaled XWayland one). The
	// panel's connector name (else its device-pixel mode) identifies its output, and
	// the window is centred on it through the GNOME extension.
	if (s_ps.wl_weave) {
		int pw = (int)s_ps.display_info.pixel_width, ph = (int)s_ps.display_info.pixel_height;
		int moved = at_start ? dxr_wl_move_player_to_panel_at_start(s_ps.panel_connector, pw, ph)
		                     : dxr_wl_move_player_to_panel(s_ps.panel_connector, pw, ph);
		ps_log("[DisplayXR-PROV] move_window_to_display%s (Wayland): panel '%s' %ux%u px -> %s\n",
		       at_start ? " (at start)" : "", s_ps.panel_connector, s_ps.display_info.pixel_width,
		       s_ps.display_info.pixel_height, moved ? "on it" : "not moved");
		return moved;
	}
	// (#266, Linux) The runtime reports the panel rect in X root coordinates (its desktop
	// resolver matches the panel to an XRandR output), which is the space Unity's X11
	// window lives in under X11 and XWayland alike — no DPI virtualisation to undo here.
	// Same gating as Windows; the move itself is in displayxr_linux.c, on the main-thread
	// X connection.
	if (!s_ps.desktop_origin_valid) {
		ps_log("[DisplayXR-PROV] move_window_to_display: no desktop origin (runtime < v16)\n");
		return 0;
	}
	if (s_ps.panel_confirmed == 0) {
		ps_log("[DisplayXR-PROV] move_window_to_display: runtime did not confirm a 3D panel "
		       "(fallback-to-primary rect) - leaving the window where it is (#266 v18)\n");
		return 0;
	}
	uint32_t pw = s_ps.desktop_w, ph = s_ps.desktop_h;
	if (pw == 0 || ph == 0) { // v16: no extent reported; the panel's native size is the best guess
		pw = s_ps.display_info.pixel_width;
		ph = s_ps.display_info.pixel_height;
	}
	return displayxr_linux_move_app_window_to_rect((int)s_ps.desktop_origin_x,
	                                               (int)s_ps.desktop_origin_y, (int)pw, (int)ph);
#else
	(void)at_start;
	return 0;
#endif
}

int dxr_prov_move_window_to_display(void)
{
	return ps_move_window_to_display(0);
}

int dxr_prov_move_window_to_display_at_start(void)
{
	return ps_move_window_to_display(1);
}

// The start-up placement (on by default; DisplayXRTargetDisplay.PlaceOnPanelAtStart
// asks once per run, a couple of frames into the session, and again every frame while
// the window is not shown). Native-Wayland players only for now: mutter opens a new
// window on the monitor under the pointer, which can be a casting tool's virtual
// monitor nobody sees. X11 / XWayland, Windows and macOS keep today's behaviour
// (DisplayXRTargetDisplay opts in). The Wayland library decides against the app's and
// the user's own placement (displayxr_linux_wayland.c, "The start-up placement").
int dxr_prov_place_window_at_start(void)
{
#if defined(__linux__) && !defined(__ANDROID__)
	const char *env = getenv("DISPLAYXR_PANEL_PLACEMENT");
	if (dxr_startup_placement_env_off(env)) {
		ps_log("[DisplayXR-PROV] start-up placement: off (DISPLAYXR_PANEL_PLACEMENT=%s)\n", env);
		return 0;
	}
	if (displayxr_is_shell_mode()) // (always 0 on Linux today; the shell places its tiles)
		return 0;
	if (!s_ps.wl_weave) {
		ps_log("[DisplayXR-PROV] start-up placement: not a native-Wayland player - the window stays where it "
		       "opened (DisplayXRTargetDisplay moves it)\n");
		return 0;
	}
	// Only onto a panel the runtime located: never onto a fallback-to-primary rect
	// (sim_display, no 3D display connected).
	if (s_ps.panel_confirmed != 1) {
		ps_log("[DisplayXR-PROV] start-up placement: the runtime did not confirm a 3D panel - leaving the window "
		       "where it opened\n");
		return 0;
	}
	// C# asks again every frame while the answer is "deciding once the window is
	// shown" (3): logged once.
	static int s_waiting;
	int act = dxr_wl_place_player_at_start(s_ps.panel_connector, (int)s_ps.display_info.pixel_width,
	                                       (int)s_ps.display_info.pixel_height);
	if (!s_waiting || act != DXR_WL_STARTUP_WAIT)
		ps_log("[DisplayXR-PROV] start-up placement (Wayland): panel '%s' %ux%u px -> %d\n", s_ps.panel_connector,
		       s_ps.display_info.pixel_width, s_ps.display_info.pixel_height, act);
	s_waiting = act == DXR_WL_STARTUP_WAIT;
	return act;
#else
	return 0;
#endif
}

int dxr_prov_request_rendering_mode(uint32_t mode_index)
{
	if (!s_ps.session || !s_ps.pfn_request_rendering_mode) return 0;
	XrResult r = s_ps.pfn_request_rendering_mode(s_ps.session, mode_index);
	ps_log("[DisplayXR-PROV] request rendering mode %u -> %d\n", mode_index, r);
	return XR_SUCCEEDED(r) ? 1 : 0;
}

int dxr_prov_request_display_mode(int mode3d)
{
	if (!s_ps.session || !s_ps.pfn_request_display_mode) return 0;
	XrResult r = s_ps.pfn_request_display_mode(s_ps.session,
	        mode3d ? XR_DISPLAY_MODE_3D_DXR : XR_DISPLAY_MODE_2D_DXR);
	ps_log("[DisplayXR-PROV] request display mode %s -> %d\n", mode3d ? "3D" : "2D", r);
	return XR_SUCCEEDED(r) ? 1 : 0;
}

int dxr_prov_set_eye_tracking_mode(int manual)
{
	if (!s_ps.session || !s_ps.pfn_request_eye_tracking_mode) return 0;
	XrResult r = s_ps.pfn_request_eye_tracking_mode(s_ps.session,
	        manual ? XR_EYE_TRACKING_MODE_MANUAL_DXR : XR_EYE_TRACKING_MODE_MANAGED_DXR);
	ps_log("[DisplayXR-PROV] request eye-tracking mode %s -> %d\n", manual ? "MANUAL" : "MANAGED", r);
	return XR_SUCCEEDED(r) ? 1 : 0;
}

// ---- Atlas capture (XR_DXR_atlas_capture, #140) -----------------------------

// Atlas capture: hand the runtime a path prefix + stage; it reads back its own
// compositor atlas and writes the PNG on the next composed frame. Non-blocking —
// XR_SUCCESS means accepted, not on-disk.
int dxr_prov_capture_atlas(const char *path_prefix, int stage)
{
	if (s_ps.pfn_capture_atlas == NULL || s_ps.session == XR_NULL_HANDLE) {
		ps_log("[DisplayXR-PROV] capture_atlas: unavailable (pfn=%p session=%p)\n",
		       (void *)s_ps.pfn_capture_atlas, (void *)(uintptr_t)s_ps.session);
		return 0; // Extension not resolved or no live session
	}

	XrAtlasCaptureInfoDXR info = {};
	info.type = XR_TYPE_ATLAS_CAPTURE_INFO_DXR;
	info.next = NULL;
	info.stage = (stage != 0) ? XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR
	                          : XR_ATLAS_CAPTURE_STAGE_POST_COMPOSE_DXR;
	if (path_prefix != NULL) {
		strncpy(info.pathPrefix, path_prefix, XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1);
		info.pathPrefix[XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1] = '\0';
	}

	XrResult result = s_ps.pfn_capture_atlas(s_ps.session, &info, NULL);
	ps_log("[DisplayXR-PROV] capture_atlas: stage=%d prefix='%s' result=%d\n",
	       (int)info.stage, info.pathPrefix, (int)result);
	return XR_SUCCEEDED(result) ? 1 : 0;
}

// ---- Event latches (read-and-clear) -----------------------------------------

int dxr_prov_consume_mode_changed(uint32_t *prev_index, uint32_t *cur_index)
{
	if (!s_ps.ev_mode_changed) return 0;
	s_ps.ev_mode_changed = 0;
	if (prev_index) *prev_index = s_ps.ev_mode_prev;
	if (cur_index)  *cur_index = s_ps.ev_mode_cur;
	return 1;
}

int dxr_prov_consume_hw_state_changed(int *hw3d)
{
	if (!s_ps.ev_hw_changed) return 0;
	s_ps.ev_hw_changed = 0;
	if (hw3d) *hw3d = s_ps.ev_hw3d;
	return 1;
}

int dxr_prov_consume_eye_tracking_changed(int *is_tracking, int *active_mode)
{
	if (!s_ps.ev_track_changed) return 0;
	s_ps.ev_track_changed = 0;
	if (is_tracking) *is_tracking = s_ps.ev_track_is_tracking;
	if (active_mode) *active_mode = s_ps.ev_track_mode;
	return 1;
}
