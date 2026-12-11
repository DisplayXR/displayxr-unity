// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0
//
// Custom OpenXR extension constants and structs for DisplayXR support.
// These mirror the definitions in the CNSDK-OpenXR extension headers.

#pragma once

#include <openxr/openxr.h>

#ifdef __cplusplus
extern "C" {
#endif

// --- XR_DXR_display_info ---
// This header is a HAND-WRITTEN mirror of the runtime's
// src/external/openxr_includes/openxr/XR_DXR_display_info.h — it carries only the
// constants and structs the provider actually uses, so the version below tracks the
// runtime header it was last reconciled against, not everything that header defines.
// The runtime spells the macro XR_DXR_display_info_SPEC_VERSION; the mirror's
// all-caps spelling is kept for source compatibility with the provider TUs.
#define XR_DXR_DISPLAY_INFO_EXTENSION_NAME "XR_DXR_display_info"
#define XR_DXR_DISPLAY_INFO_SPEC_VERSION 19

#define XR_TYPE_DISPLAY_INFO_DXR ((XrStructureType)1004999003)

typedef struct XrDisplayInfoDXR {
    XrStructureType type;
    void *next;
    XrExtent2Df displaySizeMeters;
    XrVector3f nominalViewerPositionInDisplaySpace;
    float recommendedViewScaleX;
    float recommendedViewScaleY;
    uint32_t displayPixelWidth;
    uint32_t displayPixelHeight;
} XrDisplayInfoDXR;

// --- N-view view configuration (XR_DXR_display_info SPEC_VERSION 19) ---
// DisplayXR/displayxr-runtime#1486: PRIMARY_STEREO now reports EXACTLY 2 views and
// xrEndFrame under it accepts exactly 2 — or 1, but only while the ACTIVE rendering
// mode is itself 1-view AND the instance enabled XR_DXR_display_info. An app that
// wants the device's N-view (quad / light-field) modes enables XR_DXR_display_info,
// finds this type in xrEnumerateViewConfigurations, and begins its session with it.
//
// THIS PROVIDER DOES NOT USE IT, deliberately. Unity's stereo topology is fixed at 2
// (DXR_PROV_MAX_VIEWS, one arraySize=2 swapchain, two render passes/params), so the
// provider begins PRIMARY_STEREO (dxr_prov_poll_events, SESSION_STATE_READY) and gets
// the 2 views it can fill. The define is mirrored for documentation value — so the
// next reader does not have to go to the runtime to learn why PRIMARY_STEREO is a
// choice here rather than the only option — and so a future N-view/quilt render path
// (ADR-007) has the constant already in hand. It is a cast #define, not an
// enumerator, so it is invisible to -Wswitch: any switch over XrViewConfigurationType
// that must handle it needs an explicit case.
//
// Runtime reference: docs/reference/view-configuration-model.md.
#define XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR ((XrViewConfigurationType)1004999212)

// --- Desktop position of the 3D panel (XR_DXR_display_info SPEC_VERSION 16) ---
// Chained onto XrSystemProperties (alongside XrDisplayInfoDXR) so a client can find
// out WHERE on the Windows virtual desktop the panel is, which XrDisplayInfoDXR does
// not say — it carries only physical size and pixel dimensions. Without this the
// plugin cannot place the player window on the 3D display and the app simply opens
// on whatever the OS primary happens to be (issue #266).
//
// COORDINATE SPACE: signed virtual-desktop PHYSICAL pixels, as a per-monitor-DPI-aware
// process sees them. A monitor left of or above the primary has negative coordinates.
// Anything consuming these MUST read and act in a per-monitor-aware context, or it
// gets Windows' virtualized geometry instead and lands the window wrong on exactly
// the mixed-DPI multi-monitor setups this exists to serve (measured in #263: a true
// x=2560 read as x=5120 on a 300%/150% pair).
//
// Chaining an unknown struct is harmless on an older runtime — it ignores what it does
// not recognise — so the fields keep their sentinel and the client falls back. Detect
// that rather than assuming: (0,0) is a legitimate value for a panel that IS primary.
#define XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR ((XrStructureType)1004999210)

typedef struct XrDisplayDesktopPositionDXR {
    XrStructureType type;   // XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR
    void *next;
    int32_t left;
    int32_t top;
} XrDisplayDesktopPositionDXR;

// (#266 / v18) XrDisplayDesktopInfoDXR (1004999211): the full panel desktop rect +
// stable monitor device name + two booleans, superseding the origin-only v16 struct
// above. Deliberately a SEPARATE struct rather than extra fields on XrDisplayDesktop-
// PositionDXR, so it cannot overrun an allocation made by a client compiled against
// v16 (the runtime writes chained output structs with its own compiled layout). Both
// keep working; we chain BOTH and prefer v18 when it answers. Transcribed from
// displayxr-runtime main (src/external/openxr_includes/openxr/XR_DXR_display_info.h),
// NOT from the #1314 branch. See DisplayXR/displayxr-runtime#1301.
//
// Detection is on isPanelConfirmed, not on the rect: an all-zero rect can mean either
// "not resolved" OR a panel that is genuinely primary at (0,0), and isPanelConfirmed
// is the field that distinguishes them. isPanelConfirmed == XR_FALSE means the runtime
// fell back to the primary monitor (sim_display, or a platform whose panel-origin
// plumbing is still open, runtime#715) -- a valid monitor rect, but NOT evidence a 3D
// panel is there, so we do not move the window onto it.
#define XR_TYPE_DISPLAY_DESKTOP_INFO_DXR ((XrStructureType)1004999211)
#define XR_MAX_DISPLAY_DEVICE_NAME_SIZE_DXR 128

typedef struct XrDisplayDesktopInfoDXR {
    XrStructureType type;   // XR_TYPE_DISPLAY_DESKTOP_INFO_DXR
    void *next;
    XrRect2Di       desktopRect;    // signed top-left offset + current-mode extent, physical px
    char            deviceName[XR_MAX_DISPLAY_DEVICE_NAME_SIZE_DXR];  // stable OS monitor name, UTF-8
    XrBool32        isPrimary;          // panel monitor is the desktop primary
    XrBool32        isPanelConfirmed;   // runtime genuinely located the 3D panel (see above)
} XrDisplayDesktopInfoDXR;

typedef enum XrDisplayModeDXR {
    XR_DISPLAY_MODE_2D_DXR = 0,
    XR_DISPLAY_MODE_3D_DXR = 1,
    XR_DISPLAY_MODE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrDisplayModeDXR;

typedef XrResult(XRAPI_PTR *PFN_xrRequestDisplayModeDXR)(XrSession session, XrDisplayModeDXR displayMode);

// --- Display rendering mode (vendor-specific: SBS, anaglyph, lenticular, etc.) ---
typedef XrResult(XRAPI_PTR *PFN_xrRequestDisplayRenderingModeDXR)(XrSession session, uint32_t modeIndex);

#define XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR ((XrStructureType)1004999008)

typedef struct XrDisplayRenderingModeInfoDXR {
    XrStructureType type;
    void *next;
    uint32_t modeIndex;
    char modeName[XR_MAX_SYSTEM_NAME_SIZE];
    uint32_t viewCount;
    float viewScaleX;
    float viewScaleY;
    XrBool32 hardwareDisplay3D;
    uint32_t tileColumns;
    uint32_t tileRows;
    uint32_t viewWidthPixels;
    uint32_t viewHeightPixels;
    // v13 (DisplayXR runtime v1.4.0+): isActive marks the current mode for
    // this session; isRequestable is false for non-controller workspace
    // clients (runtime drops xrRequestDisplayRenderingModeDXR). Plugin
    // doesn't currently consume them, but the struct sizeof must match
    // the runtime's so xrEnumerateDisplayRenderingModesDXR writes modes[i]
    // at the right stride. See DisplayXR/displayxr-runtime#234.
    XrBool32 isActive;
    XrBool32 isRequestable;
} XrDisplayRenderingModeInfoDXR;

typedef XrResult(XRAPI_PTR *PFN_xrEnumerateDisplayRenderingModesDXR)(
    XrSession session,
    uint32_t modeCapacityInput,
    uint32_t *modeCountOutput,
    XrDisplayRenderingModeInfoDXR *modes);

// --- Eye-tracking mode control (XR_DXR_display_info v6) ---
// Verbatim from the runtime's openxr/XR_DXR_display_info.h. MANAGED (0) is the
// default (vendor SDK owns transitions); MANUAL (1) gives unfiltered positions +
// an explicit isTracking flag the app drives its own 2D/3D ramp from.
typedef enum XrEyeTrackingModeDXR {
    XR_EYE_TRACKING_MODE_MANAGED_DXR  = 0,
    XR_EYE_TRACKING_MODE_MANUAL_DXR   = 1,
    XR_EYE_TRACKING_MODE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrEyeTrackingModeDXR;

typedef XrResult(XRAPI_PTR *PFN_xrRequestEyeTrackingModeDXR)(
    XrSession session, XrEyeTrackingModeDXR mode);

// --- Unified display-mode events (XR_DXR_display_info v10/v14) ---
// Verbatim struct layouts + type values from the runtime header. The provider's
// xrPollEvent loop consumes these to reconfigure tiling/resolution live and to
// notify C#. (Not used by the hook/standalone path; provider-only for #166 M2.)
#define XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR         ((XrStructureType)1004999010)
#define XR_TYPE_EVENT_DATA_HARDWARE_DISPLAY_STATE_CHANGED_DXR ((XrStructureType)1004999011)
#define XR_TYPE_EVENT_DATA_EYE_TRACKING_STATE_CHANGED_DXR     ((XrStructureType)1004999013)

typedef struct XrEventDataRenderingModeChangedDXR {
    XrStructureType type; // Must be XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR
    const void *next;
    XrSession session;
    uint32_t previousModeIndex;
    uint32_t currentModeIndex;
} XrEventDataRenderingModeChangedDXR;

typedef struct XrEventDataHardwareDisplayStateChangedDXR {
    XrStructureType type; // Must be XR_TYPE_EVENT_DATA_HARDWARE_DISPLAY_STATE_CHANGED_DXR
    const void *next;
    XrSession session;
    XrBool32 hardwareDisplay3D;
} XrEventDataHardwareDisplayStateChangedDXR;

typedef struct XrEventDataEyeTrackingStateChangedDXR {
    XrStructureType type; // Must be XR_TYPE_EVENT_DATA_EYE_TRACKING_STATE_CHANGED_DXR
    const void *next;
    XrSession session;
    XrBool32 isTracking;          // New derived state
    XrEyeTrackingModeDXR activeMode; // Session's MANAGED/MANUAL preference
} XrEventDataEyeTrackingStateChangedDXR;

// --- 2D surround texture (post-weave fill of the non-canvas region) ---
// XR_DXR_win32_window_binding spec v6 (D3D11 keyed-mutex) / v7 (D3D12 fence).
// The runtime blits the non-canvas pixels of the output (HWND back buffer or
// app shared texture) from this app-supplied full-window 2D texture each frame,
// AFTER the weave — so the surround is always at full native panel resolution.
// Works in handle mode (runtime presents) as well as shared-texture mode;
// requires xrSetSharedTextureOutputRectDXR to define the canvas sub-rect.
// v6: D3D11 path, IDXGIKeyedMutex sync (key 0). Pass NULL handle to clear.
typedef XrResult (XRAPI_PTR *PFN_xrSetSharedTextureSurround2DEXT)(
    XrSession session, void *sharedTextureHandle, uint32_t width, uint32_t height);
// v7: D3D12 path. D3D12-native shared resources don't expose IDXGIKeyedMutex,
// so sync is via a shared ID3D12Fence. App signals (fence, awaitFenceValue) on
// its queue after recording surround content; the runtime waits on that value
// before the strip blit. awaitFenceValue must increase monotonically. Pass
// NULL sharedTextureHandle to clear (fence handle ignored in that case).
typedef XrResult (XRAPI_PTR *PFN_xrSetSharedTextureSurround2DFenceEXT)(
    XrSession session, void *sharedTextureHandle, uint32_t width, uint32_t height,
    void *sharedFenceHandle, uint64_t awaitFenceValue);

// --- Readback callback (shared by macOS and Win32 bindings) ---
typedef void (*PFN_xrReadbackCallback)(const uint8_t *pixels, uint32_t width, uint32_t height, void *userdata);

// --- XR_DXR_win32_window_binding ---
#define XR_DXR_WIN32_WINDOW_BINDING_EXTENSION_NAME "XR_DXR_win32_window_binding"
// SPEC_VERSION 7 adds xrSetSharedTextureSurround2DFenceEXT (D3D12 fence-synced
// 2D surround); v6 added xrSetSharedTextureSurround2DEXT (D3D11 keyed-mutex).
// SPEC_VERSION 5 added chromaKeyColor (runtime-side post-weave chroma-key);
// spec 8 removed it again. The plugin always sent 0, and the field was the
// struct's trailing member sitting in what is now tail padding, so dropping it
// changes neither the size nor any published offset.
// SPEC_VERSION 4 added transparentBackgroundEnabled.
// SPEC_VERSION 3 added sharedTextureHandle. The CreateInfo struct is unchanged
// since v5 (surround is a separate entry-point family, not new struct fields);
// older runtimes ignore trailing fields (struct grows at the end, ABI-safe).
#define XR_DXR_WIN32_WINDOW_BINDING_SPEC_VERSION 7

#define XR_TYPE_WIN32_WINDOW_BINDING_CREATE_INFO_DXR ((XrStructureType)1004999001)
#define XR_TYPE_COMPOSITION_LAYER_WINDOW_SPACE_DXR ((XrStructureType)1004999002)

typedef struct XrWin32WindowBindingCreateInfoDXR {
    XrStructureType type;
    const void *next;
    void *windowHandle; // HWND
    PFN_xrReadbackCallback readbackCallback;
    void *readbackUserdata;
    void *sharedTextureHandle; // D3D11 shared HANDLE
    XrBool32 transparentBackgroundEnabled; // SPEC_VERSION 4: opt-in BitBlt/DComp swapchain
} XrWin32WindowBindingCreateInfoDXR;

typedef struct XrCompositionLayerWindowSpaceDXR {
    XrStructureType type;
    const void *next;
    XrCompositionLayerFlags layerFlags;
    XrSwapchainSubImage subImage;
    float x;         // Left edge, fraction of window [0..1]
    float y;         // Top edge, fraction of window [0..1]
    float width;     // Fraction of window [0..1]
    float height;    // Fraction of window [0..1]
    float disparity; // Horizontal shift, fraction of window
} XrCompositionLayerWindowSpaceDXR;

// --- XR_DXR_win32_window_binding SPEC_VERSION 9: texture target binding ---
// (runtime ADR-060, displayxr-unity #471.) A shared-texture session names WHERE
// its texture is drawn - a reference window (a top-level window of this process,
// or NULL for desktop px) and a rect in that window's CLIENT area, physical
// device px, y down - instead of handing the runtime a window to bind a weaver
// to. The runtime weaves into the shared texture at (0,0,w,h) (the rect IS the
// canvas, zone / Local2D rects become target-local), phases the interlace from
// the target's live screen position, and reports what it used.
//
// OPTIONAL. XR_DXR_WIN32_WINDOW_BINDING_SPEC_VERSION above stays the plug-in's
// MINIMUM-REQUIRED claim; these structs are chained only when the runtime
// ADVERTISES spec >= 9 and XrSystemWin32TextureTargetPropertiesDXR says so
// (displayxr_provider_texture_target.cpp). Honoured only when the display
// processor phases without a window; otherwise windowHandle carries the weave
// exactly as in spec 8 (ANCHOR_FALLBACK).
#define XR_TYPE_WIN32_TEXTURE_TARGET_BINDING_DXR ((XrStructureType)1004999015)
#define XR_TYPE_WIN32_TEXTURE_TARGET_FRAME_DXR ((XrStructureType)1004999016)
#define XR_TYPE_SYSTEM_WIN32_TEXTURE_TARGET_PROPERTIES_DXR ((XrStructureType)1004999017)
#define XR_TYPE_WIN32_TEXTURE_TARGET_STATE_DXR ((XrStructureType)1004999018)

typedef XrFlags64 XrWin32TextureTargetFrameFlagsDXR;
// ADVISORY, reserved in spec 9: the reference window is being moved / resized.
static const XrWin32TextureTargetFrameFlagsDXR XR_WIN32_TEXTURE_TARGET_FRAME_DRAGGING_BIT_DXR = 0x00000001;

typedef XrFlags64 XrWin32TextureTargetStateFlagsDXR;
// Phased from the target's position on a windowless display processor.
static const XrWin32TextureTargetStateFlagsDXR XR_WIN32_TEXTURE_TARGET_STATE_WINDOWLESS_PHASE_BIT_DXR = 0x00000001;
// The display processor cannot phase windowless; windowHandle carried the weave.
static const XrWin32TextureTargetStateFlagsDXR XR_WIN32_TEXTURE_TARGET_STATE_ANCHOR_FALLBACK_BIT_DXR = 0x00000002;
// The target spanned screens and was woven per screen.
static const XrWin32TextureTargetStateFlagsDXR XR_WIN32_TEXTURE_TARGET_STATE_SEGMENTED_BIT_DXR = 0x00000004;
// Some part of the target was written flat 2D.
static const XrWin32TextureTargetStateFlagsDXR XR_WIN32_TEXTURE_TARGET_STATE_FLAT_SEGMENT_BIT_DXR = 0x00000008;
// The target rect was larger than the shared texture and was clamped to it.
static const XrWin32TextureTargetStateFlagsDXR XR_WIN32_TEXTURE_TARGET_STATE_CLAMPED_BIT_DXR = 0x00000010;

// Chained on XrSystemProperties::next. A PREDICTION made before any session
// exists; the session's XrWin32TextureTargetStateDXR is the authority.
typedef struct XrSystemWin32TextureTargetPropertiesDXR {
    XrStructureType type;
    void *next;
    XrBool32 supportsTextureTarget; // the runtime implements the texture target structs
    XrBool32 windowlessPhase;       // the display processor is expected to phase without a window
} XrSystemWin32TextureTargetPropertiesDXR;

// Chained on XrWin32WindowBindingCreateInfoDXR::next. Valid only with
// sharedTextureHandle set and readbackCallback NULL; windowHandle, if set, is
// the fallback anchor.
typedef struct XrWin32TextureTargetBindingDXR {
    XrStructureType type;
    const void *next;
    void *referenceWindow;       // HWND (top-level, this process) or NULL = desktop device px
    XrRect2Di initialTargetRect; // used until the first frame carries a target
} XrWin32TextureTargetBindingDXR;

// Chained on XrFrameEndInfo::next (authoritative) and optionally on
// XrViewLocateInfo::next (frames that locate's views only). Omitted on a frame,
// the last xrEndFrame value is reused.
typedef struct XrWin32TextureTargetFrameDXR {
    XrStructureType type;
    const void *next;
    void *referenceWindow; // this frame's reference; NULL = desktop device px
    XrRect2Di targetRect;  // device px in referenceWindow's client area (or the desktop)
    XrWin32TextureTargetFrameFlagsDXR flags; // advisory hints; 0 = none
} XrWin32TextureTargetFrameDXR;

// Chained on XrFrameState::next at xrWaitFrame: what the runtime used for the
// most recently WOVEN frame. Diagnostic, not a control loop.
typedef struct XrWin32TextureTargetStateDXR {
    XrStructureType type;
    void *next;
    XrWin32TextureTargetStateFlagsDXR flags;
    XrOffset2Di wovenScreenOrigin; // the target's resolved desktop origin, device px
    XrRect2Di wovenTargetRect;     // the rect that frame was woven for
    XrTime wovenDisplayTime;       // that frame's predictedDisplayTime
} XrWin32TextureTargetStateDXR;

// --- XR_DXR_local_3d_zone (#439/#491) ---
// Post-weave 2D content placed at a client-window PIXEL rect, composited over
// the woven 3D with an implicit mask (the union of Local2D layer rects implies
// M=0 inside / M=1 elsewhere — the region under the rect goes flat 2D, "glass
// over 3D"). Unlike XrCompositionLayerWindowSpaceDXR (fractional, disparity),
// the dest rect here is in post-DPI client-window pixels.
#define XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME "XR_DXR_local_3d_zone"
#define XR_DXR_local_3d_zone_SPEC_VERSION 1

#define XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR ((XrStructureType)1004999165)

typedef struct XrCompositionLayerLocal2DDXR {
    XrStructureType type;
    const void *next;
    XrCompositionLayerFlags layerFlags; // alpha bits honored
    XrSwapchainSubImage subImage;       // source texture + sub-rect
    XrRect2Di rect;                     // dest, client-window pixels
} XrCompositionLayerLocal2DDXR;

// --- XR_DXR_cocoa_window_binding ---
// SPEC_VERSION 5 adds transparentBackgroundEnabled — runtime configures
// the runtime-owned NSWindow + CAMetalLayer with isOpaque=NO so per-pixel
// alpha from the app reaches the desktop via Cocoa per-pixel transparency.
// sim_display_processor_metal is alpha-native — no chroma-key trick needed.
// (Sibling of XrWin32WindowBindingCreateInfoDXR.transparentBackgroundEnabled.)
#define XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME "XR_DXR_cocoa_window_binding"
#define XR_DXR_COCOA_WINDOW_BINDING_SPEC_VERSION 5

#define XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR ((XrStructureType)1004999004)

typedef struct XrCocoaWindowBindingCreateInfoDXR {
    XrStructureType type;
    const void *next;
    void *viewHandle;                    // NSView* or NULL for offscreen
    PFN_xrReadbackCallback readbackCallback;
    void *readbackUserdata;
    void *sharedIOSurface;               // IOSurfaceRef for zero-copy GPU sharing
    XrBool32 transparentBackgroundEnabled; // SPEC_VERSION 5
} XrCocoaWindowBindingCreateInfoDXR;

// --- XR_DXR_xlib_window_binding (desktop Linux, #249) ---
// Third sibling of the win32 (HWND) / cocoa (NSView) bindings: hands the runtime
// the app's own X11 window so it weaves there instead of self-hosting one.
//
// Xlib types are used deliberately by the extension (Display* / Window) — the
// runtime converts to XCB internally via XGetXCBConnection and builds its surface
// with VK_KHR_xcb_surface. We mirror the struct with `void *` / `unsigned long`
// rather than including <X11/Xlib.h>, for the same reason the Vulkan structs are
// mirrored here: this TU must not acquire an X11 build dependency, and the plugin
// resolves Xlib at runtime via dlopen (displayxr_linux.c).
//
// CONTRACT WORTH REMEMBERING: the Display connection must OUTLIVE the session —
// the runtime borrows it for the lifetime of the Vulkan surface. displayxr_linux.c
// therefore keeps its XOpenDisplay connection open for the process lifetime.
#define XR_DXR_XLIB_WINDOW_BINDING_EXTENSION_NAME "XR_DXR_xlib_window_binding"
#define XR_DXR_XLIB_WINDOW_BINDING_SPEC_VERSION 2

#define XR_TYPE_XLIB_WINDOW_BINDING_CREATE_INFO_DXR_PS ((XrStructureType)1004999200)

typedef struct XrXlibWindowBindingCreateInfoDXR {
    XrStructureType type;
    const void *next;
    void *xDisplay;                        // Display* from XOpenDisplay
    unsigned long window;                  // X11 Window (XID)
    XrBool32 transparentBackgroundEnabled; // SPEC_VERSION 2
} XrXlibWindowBindingCreateInfoDXR;

// --- XR_DXR_wayland_surface_binding (desktop Linux, Wayland) ---
// The Wayland sibling of the xlib binding: the app hands the runtime a
// wl_display + wl_surface pair and the runtime builds its VkSurfaceKHR on it with
// VK_KHR_wayland_surface. A wl_surface has no intrinsic size, so the app also
// declares the BUFFER size (device pixels) it wants (spec v2), and republishes it
// with xrSetWaylandSurfaceGeometryDXR when it changes. Pointers are mirrored as
// `void *` so this header needs no Wayland include.
//
// Used by the native-Wayland player path: the surface is a sub-surface of the
// player's own window (displayxr_linux_wayland.c), so the weave lands in the
// player's window instead of a second, runtime-hosted one.
#define XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME "XR_DXR_wayland_surface_binding"

#define XR_TYPE_WAYLAND_SURFACE_BINDING_CREATE_INFO_DXR_PS ((XrStructureType)1004999250)
#define XR_TYPE_WAYLAND_SURFACE_GEOMETRY_DXR_PS ((XrStructureType)1004999251)

typedef struct XrWaylandSurfaceBindingCreateInfoDXR {
    XrStructureType type;
    const void *next;
    void *wlDisplay;                       // struct wl_display *
    void *wlSurface;                       // struct wl_surface *
    XrBool32 transparentBackgroundEnabled;
} XrWaylandSurfaceBindingCreateInfoDXR;

typedef struct XrWaylandSurfaceGeometryDXR {
    XrStructureType type;
    const void *next;
    uint32_t width;             // buffer pixels, 0 = unknown
    uint32_t height;            // buffer pixels, 0 = unknown
    uint32_t refreshMilliHertz; // wl_output.mode, 0 = unknown
} XrWaylandSurfaceGeometryDXR;

typedef XrResult(XRAPI_PTR *PFN_xrSetWaylandSurfaceGeometryDXR)(XrSession session, uint32_t width,
                                                                uint32_t height, uint32_t refreshMilliHertz);

// --- XR_DXR_android_surface_binding (Android, #418) ---
// The Android sibling of the win32 / cocoa / xlib / wayland bindings: the app hands
// the runtime its own Surface (ANativeWindow*) so the runtime weaves into it instead
// of spawning a SurfaceView of its own. Mirrored from the runtime's
// src/external/openxr_includes/openxr/XR_DXR_android_surface_binding.h (spec v3);
// field order, types and XrStructureType values must stay identical to that header.
// Not chained yet: P3a (#418 D3) lets the runtime host its own fullscreen
// SurfaceView; P3b binds a provider-owned SurfaceView with these, republishes it
// with xrSetAndroidSurfaceDXR across surfaceDestroyed/surfaceCreated and feeds
// xrSetAndroidWindowGeometryDXR; P4 submits touch with xrSubmitAndroidInputEventDXR.
// The runtime header's function prototypes are deliberately not mirrored — the
// provider resolves every entry point through xrGetInstanceProcAddr.
#define XR_DXR_android_surface_binding 1
#define XR_DXR_android_surface_binding_SPEC_VERSION 3
#define XR_DXR_ANDROID_SURFACE_BINDING_EXTENSION_NAME "XR_DXR_android_surface_binding"

#define XR_TYPE_ANDROID_SURFACE_BINDING_CREATE_INFO_DXR ((XrStructureType)1004999005)
#define XR_TYPE_ANDROID_WINDOW_GEOMETRY_DXR ((XrStructureType)1004999220)
#define XR_TYPE_EVENT_DATA_ANDROID_WINDOW_LAYOUT_HINT_DXR ((XrStructureType)1004999221)
#define XR_TYPE_ANDROID_INPUT_EVENT_DXR ((XrStructureType)1004999222)

#if defined(__ANDROID__)

// Opaque stand-in so this header needs no <android/native_window.h> (same as the runtime header).
struct ANativeWindow;

typedef struct XrAndroidSurfaceBindingCreateInfoDXR {
    XrStructureType             type;           // XR_TYPE_ANDROID_SURFACE_BINDING_CREATE_INFO_DXR
    const void* XR_MAY_ALIAS    next;
    struct ANativeWindow*       nativeWindow;   // NULL => derive it from `surface`
    void*                       surface;        // jobject android.view.Surface (global ref), optional
    int32_t                     screenOffsetX;  // initial on-screen origin, physical px, current rotation
    int32_t                     screenOffsetY;
    XrBool32                    transparentBackgroundEnabled;
} XrAndroidSurfaceBindingCreateInfoDXR;

typedef struct XrAndroidWindowGeometryDXR {
    XrStructureType             type;         // XR_TYPE_ANDROID_WINDOW_GEOMETRY_DXR
    const void* XR_MAY_ALIAS    next;
    XrRect2Di                   windowRect;   // on-screen rect, current rotation, physical px
    XrExtent2Di                 panelExtent;  // panel extent in the same rotation, physical px
    int32_t                     displayId;    // Display.getDisplayId(); 0 = default display
} XrAndroidWindowGeometryDXR;

typedef struct XrEventDataAndroidWindowLayoutHintDXR {
    XrStructureType             type;          // XR_TYPE_EVENT_DATA_ANDROID_WINDOW_LAYOUT_HINT_DXR
    const void* XR_MAY_ALIAS    next;
    XrSession                   session;
    XrBool32                    active;
    float                       scale;
    XrExtent2Di                 layoutSize;
    XrExtent2Di                 bufferSize;
    XrRect2Di                   physicalRect;
} XrEventDataAndroidWindowLayoutHintDXR;

typedef enum XrAndroidInputActionDXR {
    XR_ANDROID_INPUT_ACTION_DOWN_DXR = 1,
    XR_ANDROID_INPUT_ACTION_MOVE_DXR = 2,
    XR_ANDROID_INPUT_ACTION_UP_DXR = 3,
    XR_ANDROID_INPUT_ACTION_CANCEL_DXR = 4,
    XR_ANDROID_INPUT_ACTION_MAX_ENUM_DXR = 0x7FFFFFFF
} XrAndroidInputActionDXR;

typedef struct XrAndroidInputEventDXR {
    XrStructureType             type;           // XR_TYPE_ANDROID_INPUT_EVENT_DXR
    const void* XR_MAY_ALIAS    next;
    XrAndroidInputActionDXR     action;
    uint32_t                    pointerId;
    uint32_t                    pointerCount;
    XrVector2f                  position;       // surface px, origin top-left, y down
    XrExtent2Di                 surfaceExtent;  // {0,0} => last published geometry extent
    int64_t                     eventTimeNs;    // CLOCK_MONOTONIC ns; 0 => time of the call
} XrAndroidInputEventDXR;

typedef XrResult(XRAPI_PTR *PFN_xrSetAndroidSurfaceDXR)(XrSession session,
                                                        const XrAndroidSurfaceBindingCreateInfoDXR *binding);
typedef XrResult(XRAPI_PTR *PFN_xrSetAndroidWindowGeometryDXR)(XrSession session,
                                                               const XrAndroidWindowGeometryDXR *geometry);
typedef XrResult(XRAPI_PTR *PFN_xrSubmitAndroidInputEventDXR)(XrSession session,
                                                              const XrAndroidInputEventDXR *event);

#if defined(__cplusplus) && defined(__LP64__)
// LP64 (arm64-v8a) layouts of the runtime header, pinned so a drift fails the build.
static_assert(sizeof(XrAndroidSurfaceBindingCreateInfoDXR) == 48, "XR_DXR_android_surface_binding layout");
static_assert(sizeof(XrAndroidWindowGeometryDXR) == 48, "XR_DXR_android_surface_binding layout");
static_assert(sizeof(XrEventDataAndroidWindowLayoutHintDXR) == 64, "XR_DXR_android_surface_binding layout");
static_assert(sizeof(XrAndroidInputEventDXR) == 56, "XR_DXR_android_surface_binding layout");
#endif

#endif // __ANDROID__

// --- XR_KHR_metal_enable ---
// Hand-defined: the fetched OpenXR-SDK release-1.0.34 headers predate the
// Metal enable extension (it landed in the 1.1.x line), so openxr_platform.h
// has no XrGraphicsBindingMetalKHR even with XR_USE_GRAPHICS_API_METAL set.
// Struct-type values are the registry-assigned 1000029000..2. Canonical copy —
// the dormant SA-era duplicate in displayxr_standalone_internal.h is not
// included by any provider TU. The runtime also accepts the provisional alias
// "XR_KHRX2_metal_enable"; the provider requests the plain name only.
#ifndef XR_TYPE_GRAPHICS_BINDING_METAL_KHR
#define XR_TYPE_GRAPHICS_BINDING_METAL_KHR ((XrStructureType)1000029000)
#define XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR ((XrStructureType)1000029001)
#define XR_TYPE_GRAPHICS_REQUIREMENTS_METAL_KHR ((XrStructureType)1000029002)
#define XR_KHR_METAL_ENABLE_EXTENSION_NAME "XR_KHR_metal_enable"

typedef struct XrGraphicsBindingMetalKHR {
    XrStructureType type;
    const void *next;
    void *commandQueue; // id<MTLCommandQueue>, non-NULL required by the runtime
} XrGraphicsBindingMetalKHR;

typedef struct XrGraphicsRequirementsMetalKHR {
    XrStructureType type;
    void *next;
    void *metalDevice; // id<MTLDevice> the runtime prefers
} XrGraphicsRequirementsMetalKHR;

typedef struct XrSwapchainImageMetalKHR {
    XrStructureType type;
    void *next;
    void *texture; // id<MTLTexture>
} XrSwapchainImageMetalKHR;

typedef XrResult(XRAPI_PTR *PFN_xrGetMetalGraphicsRequirementsKHR)(
    XrInstance instance, XrSystemId systemId,
    XrGraphicsRequirementsMetalKHR *graphicsRequirements);
#endif // XR_TYPE_GRAPHICS_BINDING_METAL_KHR

// --- XR_DXR_atlas_capture ---
// Vendor-neutral "snapshot the runtime's composed multi-view atlas to a PNG"
// entry point. Replaces the app-side GPU readback (AsyncGPUReadback + hidden
// camera re-render) the plugin used to do for the screenshot ('I') key — the
// runtime now does the readback with the compositor's own atlas image at a
// caller-selected stage and writes the PNG (appending
// "_atlas_<viewCount>_<cols>x<rows>.png" to the supplied path prefix, opaque
// alpha — DisplayXR/displayxr-runtime#425). Source of truth:
// displayxr-runtime/src/external/openxr_includes/openxr/XR_DXR_atlas_capture.h
#define XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME "XR_DXR_atlas_capture"
// SPEC_VERSION 3: XrStructureType values relocated 1004999120..121 ->
// 1004999170..171 (the old block collided with XR_DXR_workspace_file_dialog,
// which reserved it first). No struct/field/entry-point changes — header re-sync
// only. Sending the stale type made the runtime reject with VALIDATION_FAILURE.
#define XR_DXR_ATLAS_CAPTURE_SPEC_VERSION 3

#define XR_TYPE_ATLAS_CAPTURE_INFO_DXR ((XrStructureType)1004999170)
#define XR_TYPE_ATLAS_CAPTURE_RESULT_DXR ((XrStructureType)1004999171)

#define XR_ATLAS_CAPTURE_PATH_MAX_DXR 256

// Values match enum mcp_capture_mode in the runtime (no translation layer):
//   POST_COMPOSE    — atlas handed to the display processor (projection +
//                     window-space + quad layers), end of frame.
//   PROJECTION_ONLY — atlas with only projection-class layers, captured at the
//                     projection-done boundary.
typedef enum XrAtlasCaptureStageDXR {
    XR_ATLAS_CAPTURE_STAGE_POST_COMPOSE_DXR = 0,
    XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR = 1,
    XR_ATLAS_CAPTURE_STAGE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrAtlasCaptureStageDXR;

typedef struct XrAtlasCaptureInfoDXR {
    XrStructureType type; // Must be XR_TYPE_ATLAS_CAPTURE_INFO_DXR
    const void *next;
    XrAtlasCaptureStageDXR stage; // Capture stage (post-compose / projection-only)
    char pathPrefix[XR_ATLAS_CAPTURE_PATH_MAX_DXR];
} XrAtlasCaptureInfoDXR;

typedef struct XrAtlasCaptureResultDXR {
    XrStructureType type; // Must be XR_TYPE_ATLAS_CAPTURE_RESULT_DXR
    void *next;
    uint64_t timestampNs;
    uint32_t atlasWidth;
    uint32_t atlasHeight;
    uint32_t eyeWidth;
    uint32_t eyeHeight;
    uint32_t tileColumns;
    uint32_t tileRows;
    float displayWidthM;
    float displayHeightM;
    float eyeLeftM[3];
    float eyeRightM[3];
} XrAtlasCaptureResultDXR;

typedef XrResult(XRAPI_PTR *PFN_xrCaptureAtlasDXR)(
    XrSession session,
    const XrAtlasCaptureInfoDXR *info,
    XrAtlasCaptureResultDXR *result);

// --- XR_DXR_view_rig ---
// App-facing control of the runtime's view-rig (Kooima) math: chain ONE rig
// descriptor on XrViewLocateInfo::next and consume render-ready XrView{pose,fov}
// instead of computing the projection from raw eyes ourselves. Chain
// XrViewDisplayRawDXR on XrViewState::next to recover the raw display-space eyes
// (for the gizmo / eye-position cache). Descriptors carry NO clip params (near/far
// stay app-side) and NO placement params (the runtime owns the window/canvas).
// Per-locate: chain every frame you want it to drive; a locate chaining nothing
// keeps the default raw-eye transport. Out-of-range values clamp (one-shot runtime
// WARN), never reject; if both rigs are chained the camera rig wins. Source of
// truth: displayxr-runtime/src/external/openxr_includes/openxr/XR_DXR_view_rig.h
// (SPEC_VERSION 3 — reconcile with the Khronos registry before spec freeze).
#define XR_DXR_VIEW_RIG_EXTENSION_NAME "XR_DXR_view_rig"
#define XR_DXR_view_rig_SPEC_VERSION 3

#define XR_TYPE_DISPLAY_RIG_DXR ((XrStructureType)1004999140)
#define XR_TYPE_CAMERA_RIG_DXR ((XrStructureType)1004999141)
#define XR_TYPE_VIEW_DISPLAY_RAW_DXR ((XrStructureType)1004999142)

// Capacity of XrViewDisplayRawDXR::rawEyes (matches the runtime's max views).
#define XR_VIEW_RIG_MAX_RAW_EYES_DXR 8

// Display-centric rig (window/canvas as a portal). Chain on XrViewLocateInfo::next.
typedef struct XrDisplayRigDXR {
    XrStructureType type; // Must be XR_TYPE_DISPLAY_RIG_DXR
    const void *next;
    XrPosef pose;               // virtual display plane pose in the locate space
    float virtualDisplayHeight; // app units; m2v = this / physical canvas height
    float ipdFactor;            // [0,1] multiplies view-pose spread about center
    float parallaxFactor;       // [0,1] lerps eye centroid toward nominal viewer
    float perspectiveFactor;    // [0.1,10] scales eye XYZ (object perspective)
} XrDisplayRigDXR;

// Camera-centric rig (app camera perturbed by eye tracking). Chain on next.
typedef struct XrCameraRigDXR {
    XrStructureType type; // Must be XR_TYPE_CAMERA_RIG_DXR
    const void *next;
    XrPosef pose;             // camera pose in the locate space
    float ipdFactor;          // [0,1] multiplies view-pose spread about center
    float parallaxFactor;     // [0,1] lerps eye centroid toward nominal viewer
    float convergenceDiopters; // 1/m to the convergence plane; 0 = infinity
    float verticalFov;        // radians, full vertical angle
    float metersToVirtual;    // meters->world scale on the eye; 0/unset = 1.0 (spec v3).
                              // The plugin folds scene scale into convergenceDiopters
                              // (/ssz) and passes 1.0 here (1 unit = 1 m) unless the
                              // rig scales depth with convergence (#496): then
                              // 1 / (convergenceDiopters * N), capped, see
                              // ps_camera_rig_m2v.
} XrCameraRigDXR;

// Raw rig inputs for the locate, filled by the runtime. Chain on XrViewState::next.
// rawEyes are verbatim physical-display-space eye positions (meters, display-center
// origin, +X right +Y up +Z toward viewer), one per active view; NOT canvas-rebased.
typedef struct XrViewDisplayRawDXR {
    XrStructureType type; // Must be XR_TYPE_VIEW_DISPLAY_RAW_DXR
    void *next;
    XrVector3f rawEyes[XR_VIEW_RIG_MAX_RAW_EYES_DXR];
    uint32_t eyeCountOutput;      // eyes written = the DP's per-view count
    XrPosef displayPlanePose;     // physical display plane in the locate space
    XrRect2Di canvasRectPx;       // effective canvas on the panel (client/sub-rect)
    XrExtent2Df canvasSizeMeters; // physical size of that canvas
    int64_t sampleTimeNs;         // when the eyes were sampled (monotonic)
    XrBool32 isTracking;          // physical tracker lock (vs nominal fallback)
} XrViewDisplayRawDXR;

// Workspace-controller-only entry point — the plugin never calls this (Unity is
// never the workspace controller); typedef kept for header completeness.
typedef XrResult(XRAPI_PTR *PFN_xrSetWorkspaceViewRigDXR)(XrSession session, const void *rig);

// --- XR_DXR_depth_budget ---
// The REAR DEPTH BUDGET: how far BEHIND the zero-disparity plane (the physical
// display plane) a transparent-background app may render before the result reads
// as wrong. A transparent overlay composites over the live desktop; content behind
// the ZDP carries positive disparity yet is drawn OVER desktop pixels at zero
// disparity, and that occlusion-vs-disparity conflict is only perceptible when the
// desktop right behind the content carries a HORIZONTAL luminance cue (text, icons,
// window borders). The RUNTIME measures that (via the display processor's existing
// background capture) and publishes a per-locate, already-ramped advisory budget;
// the APP just applies it as its far-plane offset and does NO analysis and NO
// smoothing of its own (a second filter fights the runtime's ramp).
//
// Units: vH — virtual display heights. 0 = clip at the display plane (today's
// foreground-only behaviour); >= 1000 = unrestricted. farOffsetMeters is the same
// number pre-multiplied by the rig's virtualDisplayHeight — i.e. by the value THIS
// plugin sent in XrDisplayRigDXR — so for a display-centric rig it is directly the
// world-unit rear offset. It is 0 for a camera-centric rig (the runtime has no vH
// there); the provider derives its own vH in that case.
//
// Source of truth: displayxr-runtime/src/external/openxr_includes/openxr/
// XR_DXR_depth_budget.h (SPEC_VERSION 4). These declarations are byte-identical to
// it - v3 added XrContentMaskDXR and v4 changed only the WORDING of what that mask
// must contain (see the struct below), so no layout has moved since v2 and no
// consumer needs a recompile. Enable ONLY when enumerated — the extension is the
// app's opt-in AND the runtime's gate (a session that never enables it costs the
// runtime nothing).
#define XR_DXR_DEPTH_BUDGET_EXTENSION_NAME "XR_DXR_depth_budget"
// This is our FLOOR - the minimum runtime spec version this plugin is designed
// against - NOT the latest version transcribed below. Do NOT bump it to match the
// runtime header: the runtime's drift audit derives our published minimum-runtime
// requirement from this constant, and claiming 3 would demand a runtime nobody
// needs. v3's XrContentMaskDXR IS declared here, but it is chained only when the
// runtime reports extensionVersion >= 3, and every path degrades (v3 -> mask,
// v2 -> the bounds rect, v1 or absent -> the whole canvas).
#define XR_DXR_depth_budget_SPEC_VERSION 2

#define XR_TYPE_REAR_DEPTH_BUDGET_DXR                          ((XrStructureType)1004999260)
#define XR_TYPE_CONTENT_BOUNDS_DXR                             ((XrStructureType)1004999261)
#define XR_TYPE_EVENT_DATA_REAR_DEPTH_BUDGET_STATE_CHANGED_DXR ((XrStructureType)1004999262)
// v3: the app's content OCCUPANCY MASK - the silhouette, not a box.
#define XR_TYPE_CONTENT_MASK_DXR                               ((XrStructureType)1004999263)

// Why the runtime is handing out the budget it is handing out.
typedef enum XrRearDepthBudgetStateDXR {
    // Session is not transparent - nothing composites over the desktop.
    XR_REAR_DEPTH_BUDGET_STATE_UNRESTRICTED_OPAQUE_DXR = 0,
    // Transparent, but running under a workspace controller (today's behaviour).
    XR_REAR_DEPTH_BUDGET_STATE_UNRESTRICTED_WORKSPACE_DXR = 1,
    // Transparent + standalone, background carries no horizontal cue.
    XR_REAR_DEPTH_BUDGET_STATE_OPEN_DXR = 2,
    // Transparent + standalone, background is busy - ramping shut.
    XR_REAR_DEPTH_BUDGET_STATE_CLIPPED_BUSY_BACKGROUND_DXR = 3,
    // No background preview available (no capture, client-present, stale).
    XR_REAR_DEPTH_BUDGET_STATE_CLIPPED_NO_SOURCE_DXR = 4,
    // An environment override (DXR_REAR_BUDGET=open|clip) is pinning the budget.
    XR_REAR_DEPTH_BUDGET_STATE_FORCED_DXR = 5,
    XR_REAR_DEPTH_BUDGET_STATE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrRearDepthBudgetStateDXR;

// OUTPUT: chain on XrViewState::next (beside XrViewDisplayRawDXR) in xrLocateViews;
// the runtime fills it on every locate. A runtime that recognises the struct always
// stamps `type`, so an untouched zero-init is distinguishable by that field alone.
typedef struct XrRearDepthBudgetDXR {
    XrStructureType type; // Must be XR_TYPE_REAR_DEPTH_BUDGET_DXR
    void *next;
    float farOffsetVH;                   // >= 0; 0 = clip at ZDP, >= 1000 = unrestricted
    float farOffsetMeters;               // farOffsetVH * virtual display height (0 if rig unknown)
    XrRearDepthBudgetStateDXR state;     // why this value
    float backgroundCueEnergy;           // 0..1 diagnostic; 0 when there is no source
} XrRearDepthBudgetDXR;

// INPUT (v2): chain on XrFrameEndInfo::next in xrEndFrame to say WHERE this frame's
// content projects, so the runtime measures only the background it will be drawn
// over. Optional and purely advisory - never chaining it (or stopping for more than
// a second) is the v1 behaviour, the whole canvas, and a malformed value degrades to
// "unknown" = whole canvas rather than failing xrEndFrame.
typedef struct XrContentBoundsDXR {
    XrStructureType type; // Must be XR_TYPE_CONTENT_BOUNDS_DXR
    const void *next;
    // CANVAS-NORMALISED: offset/extent in [0,1], origin top-left (u right, v DOWN -
    // the same convention as XrViewDisplayRawDXR::canvasRectPx). The union over ALL
    // views of the projected content AABB. extent <= 0, or any non-finite component,
    // means "unknown" and the runtime measures the whole canvas.
    XrRect2Df bounds;
    // Extra dilation the app wants, in canvas-normalised units, ON TOP of the
    // runtime's own default. 0 = the runtime default alone.
    float marginNormalized;
} XrContentBoundsDXR;

// INPUT (v3, semantics clarified in v4): the app's content OCCUPANCY MASK for this
// frame - the union over ALL views of the silhouette of the content subject to the
// rear budget, rasterised IGNORING the far clip, i.e. AS IT WOULD RENDER AT AN
// UNRESTRICTED BUDGET. Chain on XrFrameEndInfo::next, beside or instead of
// XrContentBoundsDXR.
//
// THE MASK MUST NOT BE A FUNCTION OF THE BUDGET THE RUNTIME PUBLISHED. v3's original
// wording ("its rendered silhouette") made it one, and that closes a feedback loop:
// clipped -> a small silhouette over a quiet patch of desktop -> the budget opens ->
// the rear half appears -> the silhouette grows over a busy patch -> the budget
// closes -> round again, roughly once a second on a STATIC desktop
// (displayxr-runtime#1470; v4 says it explicitly, and runtimes ratchet the measured
// region as a floor for apps still shipping the clipped one). This mirrors the
// bounds rule exactly: geometry the CURRENT budget happens to be clipping away still
// belongs in the mask.
//
// So the mask and the app's CLICK-THROUGH window region are NOT the same artefact in
// general - the window region keeps the clipped alpha, because that one is about
// which pixels were actually painted. They coincide in THIS plugin only because the
// shared producer (DisplayXRTransparentOverlay's silhouette pass) rasterises PRE-CLIP
// GEOMETRY rather than reading back post-clip alpha; see the z-pin in
// Runtime/Resources/DisplayXRSilhouette.shader. Deriving either one from the swapchain
// alpha would reintroduce #1470.
//
// Why a mask at all: XrContentBoundsDXR is a RECTANGLE, and a rectangle around a
// character-shaped silhouette is roughly three times its area, so most of what the
// runtime measures is background the model never covers - and any horizontal
// structure in that surplus closes the clip. Found on the panel: even a fully
// tightened box was 146 of 202 preview cells wide around a humanoid.
//
// Grid: row-major, top-left origin, WINDOW-CLIENT-normalised extent - cell (x, y)
// covers [x/width, (x+1)/width) x [y/height, (y+1)/height) of the window client rect
// (the same frame as XrContentBoundsDXR; a zoned app writes its zone's silhouette
// into the window grid and leaves the rest 0). Nonzero = content occupies the cell.
// The runtime copies the cells during xrEndFrame, so the pointer need only stay
// valid until xrEndFrame returns.
//
// Runtime precedence, most specific first, each falling back to the next when
// absent, all-zero or stale (> 1 s): mask -> XrContentBoundsDXR -> the 3D display
// zones -> the whole canvas. The runtime resamples onto its own analysis grid with
// an any-coverage filter, clamps to the 3D zones and dilates by the disparity band
// before measuring; only masked cells count.
typedef struct XrContentMaskDXR {
    XrStructureType type; // Must be XR_TYPE_CONTENT_MASK_DXR
    const void *next;
    uint32_t width;            // 1..512 cells
    uint32_t height;           // 1..512 cells
    uint32_t strideBytes;      // >= width
    const uint8_t *cells;      // width x height bytes, nonzero = occupied
    // Extra dilation the app wants, in window-normalised units. 0 = the runtime
    // default alone.
    float marginNormalized;
} XrContentMaskDXR;

// EVENT: emitted on every STATE change (never on ramp progress). The provider does
// not consume it - the authoritative value is the one that came back from the
// frame's own xrLocateViews - but the type is declared for completeness.
typedef struct XrEventDataRearDepthBudgetStateChangedDXR {
    XrStructureType type; // Must be XR_TYPE_EVENT_DATA_REAR_DEPTH_BUDGET_STATE_CHANGED_DXR
    const void *next;
    XrSession session;
    XrRearDepthBudgetStateDXR previousState;
    XrRearDepthBudgetStateDXR newState;
} XrEventDataRearDepthBudgetStateChangedDXR;

// --- XR_DXR_display_zones ---
// Compose N 3D zones (each a window-pixel rect with its own view-rig framing and
// its own projection layer) within the window. Built BY COMPOSITION on top of
// XR_DXR_view_rig (the rig descriptors are chained per-locate as usual) and
// XR_DXR_local_3d_zone (the 2D zones are XrCompositionLayerLocal2DDXR). A frame
// is a ZONES FRAME iff >= 1 projection layer carries an XrDisplayZoneDXR chain;
// then the canvas output rect (xrSetSharedTextureOutputRectDXR) and the surround
// path are inert. Chain the SAME XrDisplayZoneDXR instance at the locate
// (XrViewLocateInfo::next, scoping the Kooima framing to the rect — the rect IS
// the canvas) and at the submit (XrCompositionLayerProjection::next, binding the
// layer's views into that rect). Source of truth: displayxr-runtime (and the
// avatar's openxr_includes/openxr/XR_DXR_display_zones.h), SPEC_VERSION 1.
#define XR_DXR_DISPLAY_ZONES_EXTENSION_NAME "XR_DXR_display_zones"
// SPEC_VERSION 2 (#225): + xrGetWorkspaceTileSizeDXR (live tile canvas px).
// SPEC_VERSION 3 (runtime#800): + XrDisplayZoneFeatherDXR — per-zone cosmetic
// edge feather, OPT-IN. Zone edges are HARD by default (and the published
// hardware wish is always binary/un-feathered regardless of this struct);
// chain a feather on the zone at xrEndFrame to soften the COMPOSITE only.
#define XR_DXR_display_zones_SPEC_VERSION 3

#define XR_TYPE_DISPLAY_ZONE_CAPABILITIES_DXR               ((XrStructureType)1004999150)
#define XR_TYPE_DISPLAY_ZONE_DXR                            ((XrStructureType)1004999151)
#define XR_TYPE_DISPLAY_ZONES_FRAME_END_INFO_DXR            ((XrStructureType)1004999152)
#define XR_TYPE_EVENT_DATA_DISPLAY_ZONE_METRICS_CHANGED_DXR ((XrStructureType)1004999153)
#define XR_TYPE_DISPLAY_ZONE_FEATHER_DXR                    ((XrStructureType)1004999154)

typedef XrFlags64 XrDisplayZonesFrameEndFlagsDXR;
// Cross-check zone/locate/mask consistency this frame (one-shot WARN per
// violation class, never a per-frame error). Bring-up diagnostic only.
#define XR_DISPLAY_ZONES_FRAME_END_VALIDATE_BIT_DXR ((XrDisplayZonesFrameEndFlagsDXR)0x00000001)

// Capabilities of the display-zones path for a session. supported==XR_FALSE =>
// only the legacy single-canvas path. maxZones3D = max zone-chained projection
// layers per frame.
typedef struct XrDisplayZoneCapabilitiesDXR {
	XrStructureType type; // Must be XR_TYPE_DISPLAY_ZONE_CAPABILITIES_DXR
	void *next;
	XrBool32 supported;
	uint32_t maxZones3D;
} XrDisplayZoneCapabilitiesDXR;

// A 3D display zone: identity + placement. Valid at TWO chain points —
// XrViewLocateInfo::next (zone-scoped locate, rect IS the canvas) and
// XrCompositionLayerProjection::next (binds the layer's views to the zone at
// xrEndFrame). Chain the SAME instance at both points within a frame; the
// xrEndFrame values are authoritative. rect is in client-window pixels (same
// space as XrCompositionLayerLocal2DDXR::rect). zoneId is app-chosen, unique
// among the frame's 3D zones; there is NO zone handle (zones are stateless
// per-frame data, like layers).
typedef struct XrDisplayZoneDXR {
	XrStructureType type; // Must be XR_TYPE_DISPLAY_ZONE_DXR
	const void *next;
	uint32_t zoneId;
	XrRect2Di rect; // client-window pixels
} XrDisplayZoneDXR;

// Per-zone cosmetic edge feather (spec v3, runtime#800/#803), OPT-IN: chain on
// XrDisplayZoneDXR::next at the SUBMIT chain point (locate-instance chains are
// ignored). 0/negative/NaN = hard (the default); the runtime clamps the radius
// to half the zone's shorter side. Softens the runtime COMPOSITE only — the
// published hardware wish stays binary regardless. Runtimes predating spec v3
// ignore the chained struct (hard edges, no error).
typedef struct XrDisplayZoneFeatherDXR {
	XrStructureType type; // Must be XR_TYPE_DISPLAY_ZONE_FEATHER_DXR
	const void *next;
	float radiusPx; // inward ramp width, client-window px; 0 = hard
} XrDisplayZoneFeatherDXR;

// The mask handle from XR_DXR_local_3d_zone. The plugin never authors a wish
// mask (it always auto-derives), so we forward-declare the handle here rather
// than pull in the full mask-authoring API. (XR_DEFINE_HANDLE-equivalent.)
#ifndef XR_DISPLAYXR_LOCAL3D_ZONE_MASK_DEFINED
#define XR_DISPLAYXR_LOCAL3D_ZONE_MASK_DEFINED
XR_DEFINE_HANDLE(XrLocal3DZoneMaskDXR)
#endif

// Per-frame wish reference. Optional, chained on XrFrameEndInfo::next in a zones
// frame. Absent or wishMask==XR_NULL_HANDLE: the wish auto-derives as the union
// of the frame's 3D-zone rects (feathered). The plugin chains this only when the
// VALIDATE bit is requested for bring-up; otherwise nothing is chained.
typedef struct XrDisplayZonesFrameEndInfoDXR {
	XrStructureType type; // Must be XR_TYPE_DISPLAY_ZONES_FRAME_END_INFO_DXR
	const void *next;
	XrDisplayZonesFrameEndFlagsDXR flags;
	XrLocal3DZoneMaskDXR wishMask; // XR_NULL_HANDLE = auto-derive
} XrDisplayZonesFrameEndInfoDXR;

// Advisory: per-zone recommended view sizes may have changed (display-mode /
// tile-count switch, DPI change). Re-query each zone via
// xrGetDisplayZoneRecommendedViewSizeDXR; stale sizes stay correct, just soft.
typedef struct XrEventDataDisplayZoneMetricsChangedDXR {
	XrStructureType type; // Must be XR_TYPE_EVENT_DATA_DISPLAY_ZONE_METRICS_CHANGED_DXR
	const void *next;
	XrSession session;
} XrEventDataDisplayZoneMetricsChangedDXR;

typedef XrResult(XRAPI_PTR *PFN_xrGetDisplayZoneCapabilitiesDXR)(
    XrSession session, XrDisplayZoneCapabilitiesDXR *capabilities);

typedef XrResult(XRAPI_PTR *PFN_xrGetDisplayZoneRecommendedViewSizeDXR)(
    XrSession session, const XrRect2Di *zoneRect, XrExtent2Di *recommendedViewSize);

// (spec v2, #225) Live workspace-tile canvas px — follows the shell's 3D-window
// resize; a minimized tile queries it to re-author its zone/Local2D each frame.
typedef XrResult(XRAPI_PTR *PFN_xrGetWorkspaceTileSizeDXR)(
    XrSession session, XrExtent2Di *tileSize);

// --- XR_DXR_cursor_depth (ADR-046 + Amendments 2 and 3) ---
// HAND-WRITTEN mirror of the runtime's
// src/external/openxr_includes/openxr/XR_DXR_cursor_depth.h, reconciled against
// SPEC_VERSION 7. Like the rest of this file it carries only what the provider uses:
// the hint, the source / options / draw-request structs chained on it, and the two
// outputs on XrViewState. The v6 lifted-rect structs (XrCursorDepthLiftRectDXR /
// XrCursorDepthLiftStateDXR, XR_DXR_lift weave rects) are deliberately NOT mirrored -
// a Unity app has no weave rects. The layouts below must match the runtime header
// byte for byte (extension struct ABI rule: header growth is synced to every consumer).
//
// What each spec version gives this provider (gated on the extensionVersion the
// runtime ADVERTISES, never on this mirror's number):
//   v5  the RUNTIME draws the cursor (XrCursorDepthDrawInfoDXR) and says so
//       (XrCursorDepthDrawStateDXR::willDraw) - the provider's minimum.
//   v7  XR_CURSOR_DEPTH_SOURCE_MEASURED_DISPARITY_DXR: the runtime block-matches the
//       outer views itself, so the app needs no hit test at all.
// SUBMITTED_DEPTH (v2) is mirrored for completeness but not used: it needs
// XR_KHR_composition_layer_depth, which the runtime still builds OFF by default.
#define XR_DXR_CURSOR_DEPTH_EXTENSION_NAME "XR_DXR_cursor_depth"
#define XR_DXR_cursor_depth_SPEC_VERSION 7

#define XR_TYPE_CURSOR_DEPTH_HINT_DXR ((XrStructureType)1004999320)
#define XR_TYPE_CURSOR_DEPTH_PLACEMENT_DXR ((XrStructureType)1004999321)
#define XR_TYPE_CURSOR_DEPTH_SOURCE_DXR ((XrStructureType)1004999322)
#define XR_TYPE_CURSOR_DEPTH_OPTIONS_DXR ((XrStructureType)1004999323)
#define XR_TYPE_CURSOR_DEPTH_DRAW_INFO_DXR ((XrStructureType)1004999324)
#define XR_TYPE_CURSOR_DEPTH_DRAW_STATE_DXR ((XrStructureType)1004999325)

// Chained on XrViewLocateInfo::next. Chaining it IS the per-frame request; a locate
// without it costs the runtime nothing (ADR-046 section 0).
typedef struct XrCursorDepthHintDXR {
	XrStructureType type; // XR_TYPE_CURSOR_DEPTH_HINT_DXR
	const void *next;
	XrVector2f cursorUV;      // CANVAS-normalised, origin top-left, v DOWN
	XrBool32 hasContent;      // APP_POINT only: content under the cursor footprint
	XrVector3f nearestPoint;  // APP_POINT only: nearest content point, locate space
	float cursorHeight;       // fraction of canvas height; <= 0 = runtime default (0.03)
} XrCursorDepthHintDXR;

typedef enum XrCursorDepthSourceKindDXR {
	XR_CURSOR_DEPTH_SOURCE_APP_POINT_DXR = 0,
	XR_CURSOR_DEPTH_SOURCE_SUBMITTED_DEPTH_DXR = 1,      // v2; not used (see above)
	XR_CURSOR_DEPTH_SOURCE_MEASURED_DISPARITY_DXR = 2,   // v7
	XR_CURSOR_DEPTH_SOURCE_KIND_MAX_ENUM_DXR = 0x7FFFFFFF
} XrCursorDepthSourceKindDXR;

// Chained on XrCursorDepthHintDXR::next (v2). Per-frame request for a runtime-side source.
typedef struct XrCursorDepthSourceDXR {
	XrStructureType type; // XR_TYPE_CURSOR_DEPTH_SOURCE_DXR
	const void *next;
	XrCursorDepthSourceKindDXR source;
} XrCursorDepthSourceDXR;

typedef enum XrCursorDepthAnchorModeDXR {
	XR_CURSOR_DEPTH_ANCHOR_MODE_HYBRID_DXR = 0,
	XR_CURSOR_DEPTH_ANCHOR_MODE_SCREEN_DXR = 1,
	XR_CURSOR_DEPTH_ANCHOR_MODE_WORLD_DXR = 2,
	XR_CURSOR_DEPTH_ANCHOR_MODE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrCursorDepthAnchorModeDXR;

// Chained on XrCursorDepthHintDXR::next (v3). Absent = HYBRID + the runtime's margin.
typedef struct XrCursorDepthOptionsDXR {
	XrStructureType type; // XR_TYPE_CURSOR_DEPTH_OPTIONS_DXR
	const void *next;
	XrCursorDepthAnchorModeDXR anchorMode;
	float margin; // eye-baseline units; <= 0 = runtime default (0.015)
} XrCursorDepthOptionsDXR;

// Chained on XrCursorDepthHintDXR::next (v5): "runtime, draw the cursor this frame".
typedef struct XrCursorDepthDrawInfoDXR {
	XrStructureType type; // XR_TYPE_CURSOR_DEPTH_DRAW_INFO_DXR
	const void *next;
	XrSwapchain image;    // XR_NULL_HANDLE = the runtime's default look (mirrors the OS cursor)
	XrVector2f hotSpot;   // ignored for the default look
	float sizeMeters;     // <= 0 = the OS cursor's size
	XrBool32 visible;
} XrCursorDepthDrawInfoDXR;

// Chained on XrViewState::next (v5). Hide the OS cursor exactly while willDraw.
typedef struct XrCursorDepthDrawStateDXR {
	XrStructureType type; // XR_TYPE_CURSOR_DEPTH_DRAW_STATE_DXR
	void *next;
	XrBool32 willDraw;
} XrCursorDepthDrawStateDXR;

// Chained on XrViewState::next (v1). Diagnostics only in this provider (the runtime draws).
typedef struct XrCursorDepthPlacementDXR {
	XrStructureType type; // XR_TYPE_CURSOR_DEPTH_PLACEMENT_DXR
	void *next;
	XrBool32 isActive;
	XrPosef pose;
	float height;
	float disparity;       // filtered, eye-baseline units, <= 0 since v4
	float targetDisparity; // unfiltered target this locate
} XrCursorDepthPlacementDXR;


// ---------------------------------------------------------------------------
// XR_DXR_mcp_tools (runtime >= v1.13): the app registers its own MCP tools so an
// AI agent can operate it. Mirrors the runtime's XR_DXR_mcp_tools.h (spec v1);
// see native~/displayxr_xrprovider/displayxr_provider_mcp.h for the binding.
// ---------------------------------------------------------------------------
#define XR_DXR_MCP_TOOLS_EXTENSION_NAME "XR_DXR_mcp_tools"
#define XR_DXR_MCP_TOOLS_SPEC_VERSION 1

#define XR_TYPE_MCP_APP_INFO_DXR             ((XrStructureType)1004999130)
#define XR_TYPE_MCP_TOOL_INFO_DXR            ((XrStructureType)1004999131)
#define XR_TYPE_EVENT_DATA_MCP_TOOL_CALL_DXR ((XrStructureType)1004999132)

#define XR_MAX_MCP_APP_ID_SIZE_DXR 33
#define XR_MAX_MCP_TOOL_NAME_SIZE_DXR 64

typedef struct XrMCPAppInfoDXR {
	XrStructureType type; // XR_TYPE_MCP_APP_INFO_DXR
	const void *next;
	char appId[XR_MAX_MCP_APP_ID_SIZE_DXR];
} XrMCPAppInfoDXR;

typedef struct XrMCPToolInfoDXR {
	XrStructureType type; // XR_TYPE_MCP_TOOL_INFO_DXR
	const void *next;
	const char *name;
	const char *description;
	const char *inputSchemaJson;
} XrMCPToolInfoDXR;

typedef struct XrEventDataMCPToolCallDXR {
	XrStructureType type; // XR_TYPE_EVENT_DATA_MCP_TOOL_CALL_DXR
	const void *next;
	XrSession session;
	uint64_t callId;
	char toolName[XR_MAX_MCP_TOOL_NAME_SIZE_DXR];
	uint32_t argsSize;
} XrEventDataMCPToolCallDXR;

typedef XrResult (XRAPI_PTR *PFN_xrSetMCPAppInfoDXR)(XrSession session, const XrMCPAppInfoDXR *info);
typedef XrResult (XRAPI_PTR *PFN_xrRegisterMCPToolDXR)(XrSession session, const XrMCPToolInfoDXR *tool);
typedef XrResult (XRAPI_PTR *PFN_xrUnregisterMCPToolDXR)(XrSession session, const char *name);
typedef XrResult (XRAPI_PTR *PFN_xrGetMCPToolCallArgsDXR)(XrSession session, uint64_t callId, uint32_t capacity,
                                                          uint32_t *countOutput, char *buffer);
typedef XrResult (XRAPI_PTR *PFN_xrSubmitMCPToolResultDXR)(XrSession session, uint64_t callId, XrBool32 success,
                                                           const char *resultJson);

// ---------------------------------------------------------------------------
// XR_DXR_desktop_control (ADR-056): the app's agent observes and operates the
// desktop (windows, pointer, UI text, typing, clicks); the OS consent belongs to
// the app. Mirrors the runtime's XR_DXR_desktop_control.h (spec v3, provisional
// numbers); see native~/displayxr_xrprovider/displayxr_provider_desktop.h.
// Spec v2 adds screen capture as a second consent scope (runtime spec §10); spec v3
// (runtime spec §11, ADR-056 Amendment 3) adds held keys / buttons, modifiers around a pointer
// action, the shell target and clipboard text. The provider gates every v2 / v3 call
// on the version the runtime ADVERTISED, never on this mirror's SPEC_VERSION.
// ---------------------------------------------------------------------------
#define XR_DXR_DESKTOP_CONTROL_EXTENSION_NAME "XR_DXR_desktop_control"
#define XR_DXR_DESKTOP_CONTROL_SPEC_VERSION 3

#define XR_TYPE_DESKTOP_WINDOW_DXR                           ((XrStructureType)1004999400)
#define XR_TYPE_DESKTOP_PICK_DXR                             ((XrStructureType)1004999401)
#define XR_TYPE_DESKTOP_ACTION_DXR                           ((XrStructureType)1004999402)
#define XR_TYPE_EVENT_DATA_DESKTOP_ACTION_COMPLETED_DXR      ((XrStructureType)1004999403)
#define XR_TYPE_EVENT_DATA_DESKTOP_CONTROL_STATE_CHANGED_DXR ((XrStructureType)1004999404)
#define XR_TYPE_DESKTOP_CONTROL_REQUEST_INFO_DXR             ((XrStructureType)1004999405)
// Spec version 2 (screen capture).
#define XR_TYPE_DESKTOP_CAPTURE_INFO_DXR                     ((XrStructureType)1004999406)
#define XR_TYPE_EVENT_DATA_DESKTOP_CAPTURE_COMPLETED_DXR     ((XrStructureType)1004999407)
#define XR_TYPE_DESKTOP_CONTROL_REQUEST_SCOPE_DXR            ((XrStructureType)1004999408)
#define XR_TYPE_EVENT_DATA_DESKTOP_CAPTURE_STATE_CHANGED_DXR ((XrStructureType)1004999409)
#define XR_TYPE_DESKTOP_CONTROL_PARENT_WINDOW_DXR            ((XrStructureType)1004999420)
// Spec version 3.
#define XR_TYPE_DESKTOP_ACTION_MODIFIERS_DXR                 ((XrStructureType)1004999421)

#define XR_ERROR_DESKTOP_CONTROL_REFUSED_DXR     ((XrResult)-1004999400)
#define XR_ERROR_DESKTOP_CONTROL_NOT_GRANTED_DXR ((XrResult)-1004999401)
#define XR_ERROR_DESKTOP_WINDOW_LOST_DXR         ((XrResult)-1004999402)

#define XR_MAX_DESKTOP_APP_ID_SIZE_DXR 128
#define XR_MAX_DESKTOP_TITLE_SIZE_DXR 256
#define XR_MAX_DESKTOP_MESSAGE_SIZE_DXR 256
//! Spec version 2: XrDesktopControlParentWindowDXR::parentWindow, terminator included.
#define XR_MAX_DESKTOP_PARENT_WINDOW_SIZE_DXR 256
//! Spec version 3: XrDesktopActionDXR::targetWindowId of input for the desktop SHELL (top
//! bar / taskbar, dock, desktop, overview, keys with no app window focused). A v2 runtime
//! has no such window: the action completes XR_ERROR_DESKTOP_WINDOW_LOST_DXR there.
#define XR_DESKTOP_TARGET_SHELL_DXR ((uint64_t)0xFFFFFFFFFFFFFFFFull)
//! Spec version 3: the largest clipboard text, bytes of UTF-8, terminator excluded (1 MiB).
#define XR_MAX_DESKTOP_CLIPBOARD_TEXT_SIZE_DXR 1048576

typedef enum XrDesktopControlStateDXR {
	XR_DESKTOP_CONTROL_STATE_UNSUPPORTED_DXR = 0,
	XR_DESKTOP_CONTROL_STATE_NOT_REQUESTED_DXR = 1,
	XR_DESKTOP_CONTROL_STATE_PENDING_DXR = 2,
	XR_DESKTOP_CONTROL_STATE_GRANTED_DXR = 3,
	XR_DESKTOP_CONTROL_STATE_DENIED_DXR = 4,
	XR_DESKTOP_CONTROL_STATE_DISABLED_BY_USER_DXR = 5,
	XR_DESKTOP_CONTROL_STATE_SUSPENDED_DXR = 6,
	XR_DESKTOP_CONTROL_STATE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrDesktopControlStateDXR;

typedef XrFlags64 XrDesktopControlCapabilityFlagsDXR;
typedef XrFlags64 XrDesktopWindowStateFlagsDXR;
//! Spec version 2: the consent scopes (and the ASK_AGAIN request modifier).
typedef XrFlags64 XrDesktopControlScopeFlagsDXR;
static const XrDesktopControlScopeFlagsDXR XR_DESKTOP_CONTROL_SCOPE_CONTROL_BIT_DXR = 0x00000001;
static const XrDesktopControlScopeFlagsDXR XR_DESKTOP_CONTROL_SCOPE_CAPTURE_BIT_DXR = 0x00000002;
static const XrDesktopControlScopeFlagsDXR XR_DESKTOP_CONTROL_SCOPE_ASK_AGAIN_BIT_DXR = 0x00000100;
// Capability / window-state bit values are mirrored on the C# side
// (DisplayXRDesktop.Capabilities / DesktopWindowState); the provider passes the
// masks through unchanged, so they are not repeated here.

typedef struct XrDesktopWindowDXR {
	XrStructureType type; // XR_TYPE_DESKTOP_WINDOW_DXR
	void *next;
	uint64_t windowId;
	uint64_t parentWindowId;
	uint32_t pid;
	char appId[XR_MAX_DESKTOP_APP_ID_SIZE_DXR];
	char title[XR_MAX_DESKTOP_TITLE_SIZE_DXR];
	XrRect2Di frame; // desktop coordinates
	XrDesktopWindowStateFlagsDXR state;
	uint32_t zOrder;
} XrDesktopWindowDXR;

typedef enum XrDesktopPickKindDXR {
	XR_DESKTOP_PICK_KIND_WINDOW_DXR = 0,
	XR_DESKTOP_PICK_KIND_DESKTOP_DXR = 1,
	XR_DESKTOP_PICK_KIND_SHELL_DXR = 2,
	XR_DESKTOP_PICK_KIND_OUTSIDE_DXR = 3,
	XR_DESKTOP_PICK_KIND_MAX_ENUM_DXR = 0x7FFFFFFF
} XrDesktopPickKindDXR;

typedef struct XrDesktopPickDXR {
	XrStructureType type; // XR_TYPE_DESKTOP_PICK_DXR
	void *next;
	XrOffset2Di point;
	XrDesktopPickKindDXR kind;
	XrDesktopWindowDXR window; // valid when kind == WINDOW
} XrDesktopPickDXR;

typedef enum XrDesktopActionTypeDXR {
	XR_DESKTOP_ACTION_TYPE_ACTIVATE_DXR = 0,
	XR_DESKTOP_ACTION_TYPE_MOVE_RESIZE_DXR = 1,
	XR_DESKTOP_ACTION_TYPE_MINIMIZE_DXR = 2,
	XR_DESKTOP_ACTION_TYPE_RESTORE_DXR = 3,
	XR_DESKTOP_ACTION_TYPE_MAXIMIZE_DXR = 4,
	XR_DESKTOP_ACTION_TYPE_CLOSE_DXR = 5,
	XR_DESKTOP_ACTION_TYPE_TYPE_TEXT_DXR = 10,
	XR_DESKTOP_ACTION_TYPE_KEY_CHORD_DXR = 11,
	XR_DESKTOP_ACTION_TYPE_POINTER_MOVE_DXR = 12,
	XR_DESKTOP_ACTION_TYPE_CLICK_DXR = 13,
	XR_DESKTOP_ACTION_TYPE_DRAG_DXR = 14,
	XR_DESKTOP_ACTION_TYPE_SCROLL_DXR = 15,
	// Spec version 3: held input (released automatically after 10 s, at the end of the
	// action burst, on the kill switch, a lock, the user's own input ...).
	XR_DESKTOP_ACTION_TYPE_KEY_DOWN_DXR = 16,
	XR_DESKTOP_ACTION_TYPE_KEY_UP_DXR = 17,
	XR_DESKTOP_ACTION_TYPE_BUTTON_DOWN_DXR = 18,
	XR_DESKTOP_ACTION_TYPE_BUTTON_UP_DXR = 19,
	// Spec version 3: clipboard text (targetWindowId 0).
	XR_DESKTOP_ACTION_TYPE_SET_CLIPBOARD_TEXT_DXR = 20,
	XR_DESKTOP_ACTION_TYPE_GET_CLIPBOARD_TEXT_DXR = 21,
	XR_DESKTOP_ACTION_TYPE_MAX_ENUM_DXR = 0x7FFFFFFF
} XrDesktopActionTypeDXR;

typedef enum XrDesktopPointerButtonDXR {
	XR_DESKTOP_POINTER_BUTTON_LEFT_DXR = 0,
	XR_DESKTOP_POINTER_BUTTON_RIGHT_DXR = 1,
	XR_DESKTOP_POINTER_BUTTON_MIDDLE_DXR = 2,
	XR_DESKTOP_POINTER_BUTTON_MAX_ENUM_DXR = 0x7FFFFFFF
} XrDesktopPointerButtonDXR;

typedef struct XrDesktopActionDXR {
	XrStructureType type; // XR_TYPE_DESKTOP_ACTION_DXR
	const void *next;
	XrDesktopActionTypeDXR actionType;
	uint64_t targetWindowId;
	XrRect2Di rect;
	XrOffset2Di point;
	XrOffset2Di point2;
	XrDesktopPointerButtonDXR button;
	uint32_t clickCount;
	int32_t scrollX;
	int32_t scrollY;
	const char *text;
	const char *keys;
} XrDesktopActionDXR;

//! Spec version 3: the modifier keys held around a CLICK, DRAG or SCROLL.
typedef XrFlags64 XrDesktopKeyModifierFlagsDXR;
static const XrDesktopKeyModifierFlagsDXR XR_DESKTOP_KEY_MODIFIER_CTRL_BIT_DXR = 0x00000001;
static const XrDesktopKeyModifierFlagsDXR XR_DESKTOP_KEY_MODIFIER_SHIFT_BIT_DXR = 0x00000002;
static const XrDesktopKeyModifierFlagsDXR XR_DESKTOP_KEY_MODIFIER_ALT_BIT_DXR = 0x00000004;   // Option
static const XrDesktopKeyModifierFlagsDXR XR_DESKTOP_KEY_MODIFIER_SUPER_BIT_DXR = 0x00000008; // Win / Command

// Spec version 3: chained on XrDesktopActionDXR::next of a CLICK, DRAG or SCROLL. A v2
// runtime IGNORES it (OpenXR's rule for unknown structures) and would run the plain
// click, so it is only ever chained for a runtime that advertised spec v3.
typedef struct XrDesktopActionModifiersDXR {
	XrStructureType type; // XR_TYPE_DESKTOP_ACTION_MODIFIERS_DXR
	const void *next;
	XrDesktopKeyModifierFlagsDXR modifiers;
} XrDesktopActionModifiersDXR;

typedef struct XrDesktopControlRequestInfoDXR {
	XrStructureType type; // XR_TYPE_DESKTOP_CONTROL_REQUEST_INFO_DXR
	const void *next;
	const char *reason;
} XrDesktopControlRequestInfoDXR;

// Spec version 2: chained on XrDesktopControlRequestInfoDXR::next. Absent = CONTROL only.
typedef struct XrDesktopControlRequestScopeDXR {
	XrStructureType type; // XR_TYPE_DESKTOP_CONTROL_REQUEST_SCOPE_DXR
	const void *next;
	XrDesktopControlScopeFlagsDXR scopes;
} XrDesktopControlRequestScopeDXR;

// Spec version 2: chained on XrDesktopControlRequestInfoDXR::next. The xdg-desktop-portal
// parent_window string, verbatim ("wayland:<handle>" — spaces included — or "x11:<hex>").
typedef struct XrDesktopControlParentWindowDXR {
	XrStructureType type; // XR_TYPE_DESKTOP_CONTROL_PARENT_WINDOW_DXR
	const void *next;
	const char *parentWindow;
} XrDesktopControlParentWindowDXR;

typedef enum XrDesktopCaptureTargetDXR {
	XR_DESKTOP_CAPTURE_TARGET_DESKTOP_DXR = 0,
	XR_DESKTOP_CAPTURE_TARGET_REGION_DXR = 1,
	XR_DESKTOP_CAPTURE_TARGET_WINDOW_DXR = 2,
	XR_DESKTOP_CAPTURE_TARGET_MAX_ENUM_DXR = 0x7FFFFFFF
} XrDesktopCaptureTargetDXR;

// Spec version 2: one still, RGBA8 sRGB, straight alpha, TOP row first, stride width*4.
typedef struct XrDesktopCaptureInfoDXR {
	XrStructureType type; // XR_TYPE_DESKTOP_CAPTURE_INFO_DXR
	const void *next;
	XrDesktopCaptureTargetDXR target;
	uint64_t windowId;  // WINDOW
	XrRect2Di region;   // REGION, desktop coordinates
	uint32_t maxWidth;  // 1..8192, scaled down to fit, never up
	uint32_t maxHeight; // 1..8192
} XrDesktopCaptureInfoDXR;

typedef struct XrEventDataDesktopCaptureCompletedDXR {
	XrStructureType type; // XR_TYPE_EVENT_DATA_DESKTOP_CAPTURE_COMPLETED_DXR
	const void *next;
	XrSession session;
	uint64_t captureId;
	XrResult result;
	uint32_t width; // 0 on failure
	uint32_t height;
	XrRect2Di sourceRect; // desktop coordinates the image covers
	XrTime frameTime;
	char message[XR_MAX_DESKTOP_MESSAGE_SIZE_DXR];
} XrEventDataDesktopCaptureCompletedDXR;

typedef struct XrEventDataDesktopCaptureStateChangedDXR {
	XrStructureType type; // XR_TYPE_EVENT_DATA_DESKTOP_CAPTURE_STATE_CHANGED_DXR
	const void *next;
	XrSession session;
	XrDesktopControlStateDXR state; // the CAPTURE scope's state
} XrEventDataDesktopCaptureStateChangedDXR;

typedef struct XrEventDataDesktopActionCompletedDXR {
	XrStructureType type; // XR_TYPE_EVENT_DATA_DESKTOP_ACTION_COMPLETED_DXR
	const void *next;
	XrSession session;
	uint64_t actionId;
	XrResult result;
	char message[XR_MAX_DESKTOP_MESSAGE_SIZE_DXR];
} XrEventDataDesktopActionCompletedDXR;

typedef struct XrEventDataDesktopControlStateChangedDXR {
	XrStructureType type; // XR_TYPE_EVENT_DATA_DESKTOP_CONTROL_STATE_CHANGED_DXR
	const void *next;
	XrSession session;
	XrDesktopControlStateDXR state;
} XrEventDataDesktopControlStateChangedDXR;

typedef XrResult (XRAPI_PTR *PFN_xrGetDesktopControlStateDXR)(XrSession session, XrDesktopControlStateDXR *state,
                                                              XrDesktopControlCapabilityFlagsDXR *capabilities);
typedef XrResult (XRAPI_PTR *PFN_xrRequestDesktopControlDXR)(XrSession session,
                                                             const XrDesktopControlRequestInfoDXR *info);
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateDesktopWindowsDXR)(XrSession session, uint32_t windowCapacityInput,
                                                               uint32_t *windowCountOutput, XrDesktopWindowDXR *windows);
typedef XrResult (XRAPI_PTR *PFN_xrGetDesktopPointerDXR)(XrSession session, XrDesktopPickDXR *pick);
typedef XrResult (XRAPI_PTR *PFN_xrPickDesktopDXR)(XrSession session, XrOffset2Di point, XrDesktopPickDXR *pick);
typedef XrResult (XRAPI_PTR *PFN_xrGetDesktopTextAtDXR)(XrSession session, XrOffset2Di point, uint32_t capacityInput,
                                                        uint32_t *countOutput, char *buffer);
typedef XrResult (XRAPI_PTR *PFN_xrSubmitDesktopActionDXR)(XrSession session, const XrDesktopActionDXR *action,
                                                           uint64_t *actionId);
// Spec version 2.
typedef XrResult (XRAPI_PTR *PFN_xrGetDesktopCaptureStateDXR)(XrSession session, XrDesktopControlStateDXR *state);
typedef XrResult (XRAPI_PTR *PFN_xrCaptureDesktopDXR)(XrSession session, const XrDesktopCaptureInfoDXR *info,
                                                      uint64_t *captureId);
typedef XrResult (XRAPI_PTR *PFN_xrGetDesktopCaptureImageDXR)(XrSession session, uint64_t captureId,
                                                              uint32_t capacityInput, uint32_t *countOutput,
                                                              uint8_t *rgba);
// Spec version 3: the text of the most recent successful GET_CLIPBOARD_TEXT (two-call idiom,
// bytes, the terminator included). Kept until a call copies it out, the next GET completes,
// the session ends or 10 s pass; a size query or a short buffer keeps it.
typedef XrResult (XRAPI_PTR *PFN_xrGetDesktopClipboardTextDXR)(XrSession session, uint64_t actionId,
                                                               uint32_t capacityInput, uint32_t *countOutput,
                                                               char *buffer);

#ifdef __cplusplus
}
#endif
