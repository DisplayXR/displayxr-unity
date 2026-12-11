// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

using System;
using System.Collections.Generic;
using UnityEngine;

namespace DisplayXR
{
    /// <summary>
    /// App-facing facade for the custom IUnityXRDisplay Display Provider (epic
    /// #166): enumerated rendering modes, the active mode, mode/2D-3D/eye-tracking
    /// requests, and the runtime's mode/hardware/eye-tracking events.
    ///
    /// Mode *keybinding* is app policy — the plugin only exposes the API (cf. the
    /// windowing primitives). Events are pumped each frame by
    /// <see cref="DisplayXRProviderDriver"/>; the mode/hardware/eye-tracking events only
    /// fire while the provider session is running, and <see cref="SessionStarted"/> /
    /// <see cref="SessionStopped"/> bracket that window. All members are inert (no-ops /
    /// empty) when the provider isn't the active display subsystem, and when the native
    /// plug-in is missing (#502).
    ///
    /// Requests (<see cref="RequestDisplayMode"/> etc.) made before the session is running
    /// return false and are DROPPED — see <see cref="SessionStarted"/> and
    /// <see cref="WhenRunning"/> for the supported way to make one at scene start.
    /// </summary>
    public static class DisplayXRProvider
    {
        /// <summary>True while the provider's runtime session is running. False without the
        /// native plug-in.</summary>
        public static bool IsRunning =>
            DisplayXRNative.Available && DisplayXRProviderNative.dxr_prov_session_is_running() != 0;

        /// <summary>Fired after the active rendering mode changes (previous, current modeIndex).</summary>
        public static event Action<uint, uint> RenderingModeChanged;

        /// <summary>Fired when the physical hardware 2D/3D state flips.</summary>
        public static event Action<bool> HardwareDisplayStateChanged;

        /// <summary>Fired on every edge of the derived eye-tracking state (isTracking, activeMode 0=MANAGED/1=MANUAL).</summary>
        public static event Action<bool, int> EyeTrackingStateChanged;

        /// <summary>
        /// Fired once each time the provider's runtime session comes up — after
        /// <see cref="Modes"/> has been refreshed for the new session, and again after a
        /// restart (the editor's dock/undock auto-switch restarts the session mid-Play).
        /// <para>
        /// Why you want this: the session starts on the render thread a frame or two into
        /// Play, so the first scene's <c>Start()</c> normally runs while <see cref="IsRunning"/>
        /// is still false — and every request made then (<see cref="RequestDisplayMode"/>,
        /// <see cref="RequestRenderingMode"/>, …) returns false and is dropped, with nothing
        /// else to tell you it never landed. The panel boots in 3D, so a 2D scene that fires
        /// its request once at Start silently stays 3D. Subscribe here, or use
        /// <see cref="WhenRunning"/> for a one-shot.
        /// </para>
        /// <para>
        /// Edge-triggered: if the session is already running when you subscribe, this has
        /// already fired — check <see cref="IsRunning"/> too (or use <see cref="WhenRunning"/>,
        /// which does exactly that).
        /// </para>
        /// </summary>
        public static event Action SessionStarted;

        /// <summary>
        /// Fired once when a running session goes down — session loss, the editor's
        /// dock/undock restart, or the provider stopping. Anything the app pushed into the
        /// session (display mode, rendering mode, eye-tracking mode) is gone with it; expect a
        /// <see cref="SessionStarted"/> to follow on a restart and re-apply there.
        /// </summary>
        public static event Action SessionStopped;

        /// <summary>
        /// True between <see cref="SessionStarted"/> and <see cref="SessionStopped"/> — the
        /// managed view of the session. Distinct from <see cref="IsRunning"/>, which is the
        /// native flag and flips true on the render thread up to a frame before the driver has
        /// noticed and refreshed <see cref="Modes"/> (measured in the editor: IsRunning already
        /// true at frame 0, SessionStarted at frame 1). While this is true, <see cref="Modes"/>
        /// has been refreshed at least once for the current session.
        /// </summary>
        public static bool IsSessionReady { get; private set; }

        /// <summary>
        /// Run <paramref name="action"/> as soon as the session is up: immediately if
        /// <see cref="IsSessionReady"/>, otherwise once, on the next <see cref="SessionStarted"/>.
        /// This is the supported way to make an initial request from a scene's <c>Start()</c> —
        /// the plain <see cref="RequestDisplayMode"/> / <see cref="RequestRenderingMode"/> are
        /// dropped (return false) when the session isn't up yet, and at Start it usually isn't.
        /// <para>
        /// Gated on <see cref="IsSessionReady"/> rather than <see cref="IsRunning"/> on purpose:
        /// the native flag can be true before the driver's first <see cref="RefreshModes"/>, and
        /// an action that looks its mode up in <see cref="Modes"/> would then see an empty table.
        /// The cost is at most one frame of latency.
        /// </para>
        /// <para>
        /// One-shot by design: it does not re-run after a session restart. If your request
        /// must survive a restart (it does not — the session state is gone), subscribe to
        /// <see cref="SessionStarted"/> instead, or use <see cref="DisplayXRSceneMode"/>,
        /// which holds and re-arms its target for you.
        /// </para>
        /// </summary>
        public static void WhenRunning(Action action)
        {
            if (action == null) return;
            if (IsSessionReady) { action(); return; }
            Action handler = null;
            handler = () =>
            {
                SessionStarted -= handler;
                action();
            };
            SessionStarted += handler;
        }

        /// <summary>
        /// Latest eye-tracking state, cached from <see cref="EyeTrackingStateChanged"/>
        /// (the runtime emits an edge on session start) — whether a face is currently
        /// tracked, so editor runtime status can surface tracked/not-tracked in provider
        /// mode. For the tracked eye *positions* see <see cref="TryGetViewerEyes"/>.
        /// False until the first edge / when the provider isn't running.
        /// </summary>
        public static bool IsEyeTracked { get; private set; }

        /// <summary>Unity-world display-plane pose the driver last sent to the runtime
        /// via dxr_prov_set_display_pose, captured pre-XR-reset in LateUpdate. The URP
        /// foreground clip reads this so its plane tracks the moving rig (#166).</summary>
        public static Vector3 RigPlanePos     { get; internal set; }
        public static Vector3 RigPlaneForward { get; internal set; } = Vector3.forward;
        public static bool    RigPlaneValid   { get; internal set; }

        /// <summary>The rotation sent with <see cref="RigPlanePos"/>.
        /// <see cref="DisplayXRPicking"/> needs the whole pose to place the located views.</summary>
        internal static Quaternion RigPlaneRotation { get; set; } = Quaternion.identity;

        // The rig pose describes what one session was last sent. Forget it when that session
        // stops (the next one starts with no display pose until a rig pushes again) and at
        // the start of every Play: with Enter Play Mode Options (no domain reload) the
        // statics would otherwise carry the previous Play's pose into a scene that may have
        // no rig at all.
        [RuntimeInitializeOnLoadMethod(RuntimeInitializeLoadType.SubsystemRegistration)]
        static void ResetRigPlane()
        {
            RigPlaneValid = false;
            RigPlanePos = Vector3.zero;
            RigPlaneForward = Vector3.forward;
            RigPlaneRotation = Quaternion.identity;
        }

        static DisplayXRProviderNative.ModeInfo[] s_modes = Array.Empty<DisplayXRProviderNative.ModeInfo>();

        /// <summary>The enumerated rendering modes (refreshed at session start + on mode change).</summary>
        public static IReadOnlyList<DisplayXRProviderNative.ModeInfo> Modes => s_modes;

        /// <summary>modeIndex of the currently active rendering mode (0 if not running).</summary>
        public static uint ActiveModeIndex =>
            IsRunning ? DisplayXRProviderNative.dxr_prov_get_active_mode_index() : 0;

        /// <summary>Request a vendor rendering mode by modeIndex. Returns true on success.</summary>
        public static bool RequestRenderingMode(uint modeIndex) =>
            IsRunning && DisplayXRProviderNative.dxr_prov_request_rendering_mode(modeIndex) != 0;

        /// <summary>
        /// (#266) Move the app's window onto the DisplayXR panel. Returns true on success,
        /// including the no-op case where it is already there.
        /// <para>
        /// Needs a runtime advertising <c>XR_DXR_display_info</c> v16+; returns false
        /// against anything older, and false on macOS (Windows and Linux are supported).
        /// Call it once the session is running — the panel's desktop position is read at
        /// session start.
        /// </para>
        /// <para>
        /// The move is performed in native inside a per-monitor-DPI-aware context on
        /// purpose. Doing the equivalent from C# with <c>Screen.MoveMainWindowTo</c> reads
        /// Unity's virtualized geometry and mis-places the window on mixed-DPI
        /// multi-monitor setups — the same coordinate-space split diagnosed in #263 —
        /// while looking correct on every single-monitor machine.
        /// </para>
        /// </summary>
        public static bool MoveWindowToDisplay() =>
            IsRunning && DisplayXRProviderNative.dxr_prov_move_window_to_display() != 0;

        // The same move as part of the app's start (DisplayXRTargetDisplay's moveOnStart):
        // on Linux native Wayland it keeps the size the window opened with while nobody
        // has placed the window, as the start-up placement does, however late the
        // session's first frames come. Elsewhere it is MoveWindowToDisplay.
        internal static bool MoveWindowToDisplayAtStart()
        {
            if (!IsRunning) return false;
            try { return DisplayXRProviderNative.dxr_prov_move_window_to_display_at_start() != 0; }
            catch (System.EntryPointNotFoundException) { return MoveWindowToDisplay(); } // older native
        }

        /// <summary>
        /// (#266) The panel's origin on the Windows virtual desktop, in signed physical
        /// pixels. False when the runtime predates <c>XR_DXR_display_info</c> v16.
        /// <para>
        /// Informational only — for placing a window prefer
        /// <see cref="MoveWindowToDisplay"/>, which acts in the right DPI context.
        /// (0,0) is a legitimate origin, so never infer "unknown" from the value.
        /// </para>
        /// </summary>
        public static bool TryGetDisplayDesktopOrigin(out int x, out int y)
        {
            x = 0; y = 0;
            return IsRunning &&
                   DisplayXRProviderNative.dxr_prov_get_display_desktop_origin(out x, out y) != 0;
        }

        /// <summary>Request the hardware 2D/3D display state. Returns true on success.</summary>
        public static bool RequestDisplayMode(bool mode3d) =>
            IsRunning && DisplayXRProviderNative.dxr_prov_request_display_mode(mode3d ? 1 : 0) != 0;

        /// <summary>Request the eye-tracking mode (true = MANUAL, false = MANAGED). Returns true on success.</summary>
        public static bool SetEyeTrackingMode(bool manual) =>
            IsRunning && DisplayXRProviderNative.dxr_prov_set_eye_tracking_mode(manual ? 1 : 0) != 0;

        /// <summary>
        /// App-facing atlas screenshot via XR_DXR_atlas_capture (#140). The runtime
        /// reads back its own compositor atlas and writes
        /// "&lt;pathPrefix&gt;_atlas_&lt;viewCount&gt;_&lt;cols&gt;x&lt;rows&gt;.png" on the next composed
        /// frame (non-blocking). Only captures while weaving (3D). Returns true if the
        /// request was accepted (runtime advertises the extension and a session is live).
        /// False, with a warning, for a prefix longer than
        /// <see cref="DisplayXRProviderNative.AtlasCapturePathMaxBytes"/> (255) bytes in UTF-8,
        /// which the runtime cannot take whole (#518).
        /// </summary>
        public static bool CaptureAtlas(string pathPrefix, bool projectionOnly = true)
        {
            if (!IsRunning) return false;
            int bytes = AtlasCapturePrefixBytes(pathPrefix);
            if (bytes > DisplayXRProviderNative.AtlasCapturePathMaxBytes)
            {
                Debug.LogWarning("[DisplayXR] CaptureAtlas: the path prefix is " + bytes + " bytes in UTF-8, " +
                                 "longer than the " + DisplayXRProviderNative.AtlasCapturePathMaxBytes +
                                 " the runtime takes; nothing captured. Use a shorter folder or file name.");
                return false;
            }
            return DisplayXRProviderNative.dxr_prov_capture_atlas(pathPrefix, projectionOnly ? 1 : 0) != 0;
        }

        /// <summary>(#518) Length of an atlas-capture path prefix in UTF-8 bytes, as the runtime
        /// counts it (0 for null).</summary>
        internal static int AtlasCapturePrefixBytes(string pathPrefix) =>
            pathPrefix == null ? 0 : System.Text.Encoding.UTF8.GetByteCount(pathPrefix);

        /// <summary>
        /// Provider display geometry (XR_DXR_display_info).
        /// Returns false if the provider isn't running or the runtime hasn't reported
        /// valid geometry yet.
        /// </summary>
        public static bool TryGetDisplayInfo(out DisplayXRProviderNative.DisplayInfo info)
        {
            info = default;
            if (!IsRunning) return false;
            DisplayXRProviderNative.dxr_prov_get_display_info(out info);
            return info.isValid != 0;
        }

        /// <summary>
        /// World-space positions of the two eyes the provider is rendering with this
        /// frame (Unity coords) — the render-ready per-eye poses from
        /// <c>xrLocateViews</c> after the runtime's Kooima math (<c>XR_DXR_view_rig</c>),
        /// so they are always consistent with what the viewer actually sees.
        ///
        /// Prefer this over <c>Camera.GetStereoViewMatrix()</c> for head-coupled
        /// effects. That API has been reported returning the same matrix for both
        /// eyes under the provider (#236), which silently freezes any effect built
        /// on it. The plugin never writes that cache — <c>SetStereoViewMatrix</c>
        /// went away with the #166 provider migration, and per-eye poses now reach
        /// Unity through the native frame desc (<c>deviceAnchorToEyePose</c>),
        /// consumed inside Unity's render loop. Whether Unity then populates the C#
        /// cache is Unity's behaviour and varies by configuration (it IS populated
        /// in a built player on Windows/D3D12). This API doesn't depend on it.
        ///
        /// Returns false when the provider isn't running, or the two eyes coincide: before
        /// the first located frame, with IPD factor 0, or with no tracked viewer, where the
        /// runtime falls back to one viewer position. Fall back to the camera transform.
        /// </summary>
        public static bool TryGetViewerEyes(out Vector3 left, out Vector3 right)
        {
            if (!TryReadEyes(out left, out right) || EyesCoincide(left, right))
            {
                left = default;
                right = default;
                return false;
            }
            return true;
        }

        /// <summary>
        /// The two eye positions the provider renders with (Unity world space), whether or
        /// not they coincide. False when the provider isn't running or the native plugin
        /// is absent.
        /// </summary>
        static bool TryReadEyes(out Vector3 left, out Vector3 right)
        {
            left = default;
            right = default;
            if (s_NativeMissing) return false;
            try
            {
                if (!IsRunning) return false;
                DisplayXRProviderNative.dxr_prov_get_eye_clip(0, out _, out float lx, out float ly, out float lz);
                DisplayXRProviderNative.dxr_prov_get_eye_clip(1, out _, out float rx, out float ry, out float rz);
                left = new Vector3(lx, ly, lz);
                right = new Vector3(rx, ry, rz);
                return true;
            }
            // Head-coupled effects call this every frame, so a project without the
            // native plugin (unsupported platform) must not throw per-frame — latch
            // and go quiet, mirroring DisplayXRGizmoHelpers.TryGetLiveRawEyes.
            catch (DllNotFoundException) { s_NativeMissing = true; return false; }
            catch (EntryPointNotFoundException) { s_NativeMissing = true; return false; }
        }

        /// <summary>
        /// Both eyes at one point, so there are no per-eye views to offer: before the first
        /// located frame (zeros), with IPD factor 0, or with no tracked viewer, where the
        /// runtime falls back to one viewer position.
        /// </summary>
        static bool EyesCoincide(Vector3 l, Vector3 r) => (l - r).sqrMagnitude < 1e-10f;

        /// <summary>Latched once the native plugin turns out to be absent, so
        /// <see cref="TryGetViewerEyes"/> stops throwing on every frame.</summary>
        static bool s_NativeMissing;

        /// <summary>
        /// The rigs' <c>logEyeTracking</c> line: the eyes the provider renders with
        /// (Unity world space, as <see cref="TryGetViewerEyes"/> gives them) and whether a
        /// face is tracked, at most twice a second. When the eyes coincide
        /// (<see cref="EyesCoincide"/>) it gives that one point and says so. Nothing while
        /// the provider is not running.
        /// </summary>
        internal static void LogEyes(UnityEngine.Object rig, ref float nextLogTime)
        {
            float now = Time.unscaledTime;
            if (now < nextLogTime || s_NativeMissing || !DisplayXRProviderDriver.IsActive) return;
            if (!TryReadEyes(out Vector3 l, out Vector3 r)) return;
            nextLogTime = now + 0.5f;
            string eyes = EyesCoincide(l, r)
                ? "L=R=" + l.ToString("F3") +
                  " (both eyes at one point, e.g. IPD factor 0, no tracked viewer, or no views located yet)"
                : "L=" + l.ToString("F3") + ", R=" + r.ToString("F3");
            Debug.Log("[DisplayXR] Eyes: " + eyes + ", tracked=" + IsEyeTracked, rig);
        }

        /// <summary>
        /// World-space viewer head position: the midpoint of
        /// <see cref="TryGetViewerEyes"/>. Returns false on the same conditions.
        /// </summary>
        public static bool TryGetViewerHead(out Vector3 head)
        {
            head = default;
            if (!TryGetViewerEyes(out Vector3 l, out Vector3 r)) return false;
            head = (l + r) * 0.5f;
            return true;
        }

        /// <summary>
        /// Request a transparent background for the provider session (#166 Phase A).
        /// Must be called BEFORE the session starts (e.g. from a transparent app's
        /// bootstrap, mirroring <see cref="DisplayXRTransparentOverlay.RequestTransparentSession"/>
        /// on the hook path). Opts the session into ALPHA_BLEND +
        /// transparentBackgroundEnabled so the runtime's DComp overlay composites the
        /// woven 3D over the desktop; only takes effect if the runtime advertises
        /// ALPHA_BLEND. Safe to call whether or not the provider ends up active.
        /// </summary>
        public static void RequestTransparentBackground(bool enabled = true)
        {
            s_TransparentBackgroundRequested = enabled;
            if (DisplayXRNative.Available)
                DisplayXRProviderNative.dxr_prov_set_transparent_background(enabled ? 1 : 0);
        }

        /// <summary>Latched by <see cref="RequestTransparentBackground"/>; read by the
        /// splash bootstrap to pick a transparent-friendly clear. Set via
        /// <see cref="DisplayXRTransparentOverlay.RequestTransparentSession"/>.</summary>
        internal static bool s_TransparentBackgroundRequested;

        /// <summary>
        /// Set the single 3D-zone rect (client-window pixels) the runtime frames the
        /// Kooima 3D into (#166 Phase B). Seed early (SubsystemRegistration) so the
        /// swapchain is born zone-sized.
        /// width&lt;=0||height&lt;=0 clears. Safe to call whether or not the provider is active.
        /// </summary>
        public static void SetZoneRect(int x, int y, int width, int height)
        {
            if (DisplayXRNative.Available)
                DisplayXRProviderNative.dxr_prov_set_3d_zone_rect(x, y, width, height);
        }

        /// <summary>Clear the 3D-zone rect (revert to full-window framing).</summary>
        public static void ClearZone()
        {
            if (DisplayXRNative.Available)
                DisplayXRProviderNative.dxr_prov_clear_3d_zone();
        }

        /// <summary>
        /// Set the total number of 3D zones (#166 Phase B2): 1 primary + extras (max 4,
        /// Unity's render-pass cap). Call before setting the zone rects. Seed early
        /// (SubsystemRegistration) so the swapchains are born zone-sized.
        /// </summary>
        public static void SetZoneCount(int totalZones)
        {
            if (DisplayXRNative.Available)
                DisplayXRProviderNative.dxr_prov_set_zone_count((uint)System.Math.Max(0, totalZones));
        }

        /// <summary>
        /// Set 3D zone <paramref name="index"/>'s rect (client-window pixels). index 0 is
        /// the primary zone (equivalent to <see cref="SetZoneRect"/>); index &gt;= 1 are the
        /// extra zones. Each 3D zone weaves into its own window-pixel rect.
        /// </summary>
        public static void SetZone(int index, int zoneId, int x, int y, int width, int height)
        {
            if (DisplayXRNative.Available)
                DisplayXRProviderNative.dxr_prov_set_zone((uint)index, (uint)zoneId, x, y, width, height);
        }

        /// <summary>
        /// Set 3D zone <paramref name="index"/>'s cosmetic edge feather radius in
        /// client-window pixels (0 = hard edge, the default). Zone edges are hard by
        /// default since runtime spec v3; a zone wanting a soft composite edge (e.g.
        /// the avatar's zone-vs-band transition) opts in with an explicit radius.
        /// The runtime clamps the radius to half the zone's shorter side and never
        /// feathers the hardware wish; runtimes predating spec v3 ignore the request.
        /// May be called any time (applies from the next submitted frame).
        /// </summary>
        public static void SetZoneFeather(int index, float featherPx)
        {
            if (DisplayXRNative.Available)
                DisplayXRProviderNative.dxr_prov_set_zone_feather((uint)index, featherPx);
        }

        /// <summary>Re-read the enumerated modes from native. Called at session start + on mode change.</summary>
        public static void RefreshModes()
        {
            uint count = DisplayXRNative.Available ? DisplayXRProviderNative.dxr_prov_get_mode_count() : 0;
            if (count == 0) { s_modes = Array.Empty<DisplayXRProviderNative.ModeInfo>(); return; }
            var modes = new DisplayXRProviderNative.ModeInfo[count];
            for (uint i = 0; i < count; i++)
                DisplayXRProviderNative.dxr_prov_get_mode_info(i, out modes[i]);
            s_modes = modes;
        }

        // ---- Called by DisplayXRProviderDriver -------------------------------

        internal static void OnSessionStarted()
        {
            IsEyeTracked = false;
            RefreshModes();
            IsSessionReady = true;
            // After RefreshModes on purpose: a subscriber that wants a mode (e.g. the mono
            // one for a 2D scene) can look it up in Modes right here. Note the table can
            // still be empty/stale for a moment in a built player (see DisplayXRSceneMode's
            // retry) — this event says "requests are no longer dropped", not "the mode table
            // is final".
            SessionStarted?.Invoke();
        }

        internal static void OnSessionStopped()
        {
            IsSessionReady = false;
            IsEyeTracked = false;
            ResetRigPlane();
            SessionStopped?.Invoke();
        }

        internal static void PumpEvents()
        {
            if (DisplayXRProviderNative.dxr_prov_consume_mode_changed(out uint prev, out uint cur) != 0)
            {
                RefreshModes();
                RenderingModeChanged?.Invoke(prev, cur);
            }
            if (DisplayXRProviderNative.dxr_prov_consume_hw_state_changed(out int hw3d) != 0)
                HardwareDisplayStateChanged?.Invoke(hw3d != 0);
            if (DisplayXRProviderNative.dxr_prov_consume_eye_tracking_changed(out int tracking, out int mode) != 0)
            {
                IsEyeTracked = tracking != 0;
                EyeTrackingStateChanged?.Invoke(tracking != 0, mode);
            }
        }
    }
}
