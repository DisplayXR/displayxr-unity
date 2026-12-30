// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

using System.Runtime.InteropServices;

namespace DisplayXR
{
    /// <summary>
    /// P/Invoke bindings to the custom IUnityXRDisplay Display Provider's native
    /// session (epic #166). These are the <c>dxr_prov_*</c> exports from
    /// <c>native~/displayxr_xrprovider/displayxr_provider_session.cpp</c>, kept
    /// separate from <see cref="DisplayXRNative"/> (the general native bindings)
    /// so the provider surface is grouped.
    ///
    /// The provider session runs WITHOUT Unity's OpenXR loader — it is the display
    /// subsystem. The provider driver reads display info / pushes tunables through
    /// here. Windows / D3D12 only (the provider is gated to that platform).
    /// </summary>
    public static class DisplayXRProviderNative
    {
        private const string LibName = "displayxr_unity";

        /// <summary>Display geometry surfaced from XR_DXR_display_info (mirrors DxrProvDisplayInfo).</summary>
        [StructLayout(LayoutKind.Sequential)]
        public struct DisplayInfo
        {
            public float widthM, heightM;
            public uint pixelWidth, pixelHeight;
            public float nominalX, nominalY, nominalZ;
            public float scaleX, scaleY;
            public int isValid;
        }

        /// <summary>One enumerated rendering mode (mirrors DxrProvModeInfo).</summary>
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Ansi)]
        public struct ModeInfo
        {
            public uint modeIndex;
            public uint viewCount;
            public uint tileColumns, tileRows;
            public uint viewWidthPx, viewHeightPx;
            public float viewScaleX, viewScaleY;
            public int hardwareDisplay3D;
            public int isActive;
            public int isRequestable;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)] public string name;
        }

        /// <summary>Whether the provider's runtime session is currently running.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_session_is_running();

        /// <summary>
        /// Count of successful session starts in this process. A change while running =
        /// the session was stopped and restarted between two polls (Android pause/resume
        /// does exactly that while the main thread is paused, #418).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern uint dxr_prov_session_serial();

        /// <summary>
        /// Why the runtime ended the session; 0 while it has not. <see cref="ExitRequested"/>:
        /// session EXITING, e.g. the shell's workspace close request; a player calls
        /// Application.Quit() on it (#223: the tile was ignoring the shell's close request).
        /// <see cref="ExitLost"/>: the session or the instance was lost; the driver stops the
        /// subsystem and the app goes on in 2D. A native binary older than this split
        /// returns <see cref="ExitRequested"/> for both.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_exit_requested();

        /// <summary><see cref="dxr_prov_exit_requested"/>: the runtime asked the app to exit.</summary>
        public const int ExitRequested = 1;
        /// <summary><see cref="dxr_prov_exit_requested"/>: the session or the instance was lost.</summary>
        public const int ExitLost = 2;

        /// <summary>
        /// Pump xrPollEvent (session-state machine + runtime event latches). On
        /// Windows the native provider pumps from the graphics thread each frame;
        /// on macOS the runtime's poll drains NSApp events + flushes CATransaction,
        /// which are MAIN-thread-only (AppKit throws off-main) — so the driver calls
        /// this every LateUpdate there instead (#204). No-op while no session runs.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_poll_events();

        /// <summary>
        /// Select the stereo render mode BEFORE the session starts (#166 task #8):
        /// 1 = Single-Pass-Instanced (URP+Win+D3D12 — 1 pass × 2 over a 2-slice array),
        /// 0 = MultiPass (BiRP/other — 2 pass × 1, one texture per eye). SPI renders
        /// opaque geometry wrong on BiRP, so the loader gates on the active pipeline.
        /// Must be called before StartSubsystem (GfxStart reads it).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_single_pass(int enable);

        /// <summary>
        /// (#242) Classify the adapter Unity's graphics device is on, using the SAME
        /// dedicated-VRAM rule the runtime uses for its <c>DXR_D3D_FORCE_GPU</c>
        /// igpu/dgpu keywords: 1 = integrated, 2 = discrete, 0 = unknown.
        /// Returns 0 when the box has only ONE hardware adapter — nothing can diverge
        /// there, so the caller must leave the runtime's default suggestion alone.
        /// Valid from plugin load onward (reads Unity's device via IUnityInterfaces),
        /// so it may be called before the subsystem starts. Windows-only.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_unity_gpu_class();

        /// <summary>
        /// (#242) Set a process environment variable so a LATER-LOADED native DLL's
        /// <c>getenv()</c> observes it. Returns 1 on success.
        ///
        /// Do NOT substitute <c>System.Environment.SetEnvironmentVariable</c>: that
        /// calls <c>SetEnvironmentVariableW</c>, which updates the Win32 environment
        /// block but NOT the CRT's cached table that <c>getenv()</c> actually reads —
        /// the runtime would silently ignore it. The native side does both.
        /// Windows-only.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        public static extern int dxr_prov_set_env(string name, string value);

        /// <summary>
        /// Effective provider render mode: 1 = Single-Pass-Instanced, 0 = MultiPass.
        /// <see cref="DisplayXRPostAA"/> reads it to gate its OnRenderImage FXAA pass:
        /// valid only in MultiPass (each eye is its own single-slice RT); SPI's 2-slice
        /// texture array can't be addressed by Graphics.Blit (garbage / white) (#166).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_single_pass();

        /// <summary>
        /// (#173) Opt the provider into a DEDICATED standalone weave window instead of
        /// the default app-owned overlay. Set BEFORE the subsystem starts — the loader
        /// calls this with 1 when <c>Application.isEditor</c>, so editor Play Mode gets a
        /// movable window that coexists with the editor (window-relative Kooima + input,
        /// no focus-switch crash) rather than an overlay that covers the whole editor.
        /// Built players never call it (overlay default). Windows-only.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_dedicated_window(int enable);

        /// <summary>
        /// Glue-to-GameView (Task (a), editor + texture probe): reposition the dedicated
        /// weave window so its client rect covers the Unity Game view's on-screen region,
        /// so window-relative Kooima + the weaver's lenticular phase track where the
        /// mirror-blit shows the woven output. x,y = screen px (top-left origin), w,h =
        /// Game view size in px. Pushed each frame by <see cref="DisplayXRProviderDriver"/>.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_gameview_rect(int x, int y, int w, int h);

        /// <summary>
        /// Stash the GameView render rect (physical px) BEFORE the session starts (Task (a)
        /// fill). session_start sizes the weave window to it and borns the forced full-window
        /// zone at that size, so the rendered tile size + the runtime's woven region fill the
        /// panel at native resolution (otherwise the zone freezes at the window creation
        /// default and the mirror srcRect over-samples into black).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_initial_gameview_rect(int x, int y, int w, int h);

        /// <summary>
        /// Publish the authoritative Game-view panel PHYSICAL px (Phase 1 zone convergence,
        /// #727 follow-up). This is the ONLY reliable physical-px source — info.mirrorRtDesc
        /// reports LOGICAL px on a HiDPI display. The per-frame pump re-drives the forced
        /// full-window zone to this so the compositor canvas == render viewport pixel-exact,
        /// and adapts on a real tab resize (Scale-independent: magnify drives no change).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_panel_px(int w, int h);

        /// <summary>
        /// Zone-glue arrangement (#740/#742): publish the Game view pane's FULL screen rect
        /// (position + size, physical px). The weave window stays parked at the monitor
        /// origin; the ZONE rect carries the pane's screen offset (the desktop-avatar-proven
        /// contract for placing woven content at a screen sub-rect). Seed BEFORE session
        /// start and push every frame.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_panel_rect(int x, int y, int w, int h);

        /// <summary>
        /// BINDPANE experiment (#740): bind Unity's OWN Game-view pane window (GUIView
        /// child) as the weave HWND — set BEFORE the subsystem starts; the zone rect
        /// (dxr_prov_set_panel_rect) then carries the render area's offset within that
        /// window's client. The plugin never moves/restyles it. Editor + probe only.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_external_weave_hwnd(System.IntPtr hwnd);

        /// <summary>
        /// Bind mode within the editor GameView feature (#740 hybrid): 0 = texture (docked),
        /// 1 = present (undocked). Set before session start, dock-state-driven.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_present_mode(int enable);

        /// <summary>
        /// Editor GameView weave-to-texture master enable (#740): 1 = weave the runtime's
        /// stereo into the Unity Game view (editor default), 0 = legacy external-window path.
        /// The loader calls this BEFORE the subsystem starts with
        /// <see cref="DisplayXRProviderDriver.GameViewTextureModeEnabled"/> — 1 in editor Play
        /// Mode unless <c>DISPLAYXR_PROV_EXTERNAL_WINDOW=1</c>, 0 in a built player. A player
        /// never passes 1, so it structurally cannot bind texture mode. Windows-only effect.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_texture_mode(int enable);

        /// <summary>
        /// Push the Unity project color space BEFORE session start (1 = Linear, 0 = Gamma). A
        /// Linear project on the PRESENT path (undocked editor window / built player) gets an sRGB
        /// swapchain so Unity encodes linear→sRGB on store — the runtime's window present applies no
        /// such encode, so without this the present output is too dark. The docked texture/mirror
        /// path and Gamma projects keep UNORM. Loader calls this each Start (state is memset on stop).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_color_space_linear(int linear);

        /// <summary>
        /// (#740) Publish the matched Game-view pane HWND + render-origin-minus-pane-window
        /// offset + size so a native WM_TIMER keeps the weave window glued to the pane during
        /// OS modal drags (which freeze the C# glue). NULL pane disables.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void displayxr_set_pane_follow(System.IntPtr paneHwnd, int offX, int offY, int w, int h);

        /// <summary>
        /// (#740 auto-switch) Child-glue selection for the docked texture path: docked →
        /// (1, matched PANE hwnd) — native resolves the pane's GA_ROOT container at
        /// WINDOW-CREATION time (never pre-capture the container: Unity can destroy it as
        /// Play settles); undocked → (0, IntPtr.Zero). -1 restores the
        /// DISPLAYXR_PROV_GV_CHILDGLUE env gate. Survives session stop — set before EVERY
        /// session (re)start, dock-state-driven.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void displayxr_set_child_glue(int enable, System.IntPtr paneHwnd);

        /// <summary>
        /// (#740 auto-switch) 1 while the dedicated weave window is a live HWND. A
        /// child-glue window dies with its parent container; the recovery watcher polls
        /// this and restarts the subsystem to recreate it under the surviving container.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int displayxr_dedicated_window_alive();

        /// <summary>
        /// (#740 stereo unswap) 1 = submit the two stereo views into opposite swapchain
        /// slots — cancels the docked texture path's view-order flip (a discrete, geometry-
        /// invariant, runtime/SDK-side defect). Set per (re)start = docked-and-not-maximized.
        /// STEREO ONLY; -1 restores the DISPLAYXR_PROV_VIEW_SWAP env gate. Survives session
        /// stop — re-set per start.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_view_swap(int enable);

        /// <summary>
        /// (#740 f-up) 1 while the custom host MOVE drag is in progress. The driver pauses
        /// its per-frame GameView glue pushes during the drag (Unity's maximized-view
        /// layout readings flap by the toolbar height per frame while the container moves
        /// → zone/swapchain realloc storm → shimmer); the native lockstep follow owns the
        /// window position until mouse-up.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int displayxr_host_drag_active();

        /// <summary><see cref="dxr_prov_set_texture_target_rect"/>: a rect is given. Without
        /// it the target is CLEARED - absence is never inferred from zeros ((0,0) is a
        /// legitimate offset).</summary>
        public const uint TextureTargetRectValid = 0x1;
        /// <summary>The rect was measured on screen by the Game view calibration (#459), not
        /// computed. Diagnostic: it is logged, the runtime is sent the same rect either way.</summary>
        public const uint TextureTargetRectMeasured = 0x2;

        /// <summary>
        /// (#471, runtime ADR-060) Where the woven texture is drawn, for the runtime's
        /// texture target binding (<c>XR_DXR_win32_window_binding</c> spec 9). THE one
        /// entry point for it: whatever knows where the image lands feeds this (the image
        /// origin measured by the Game view calibration when there is one, else the
        /// computed Game view placement).
        /// <paramref name="x"/>, <paramref name="y"/> = where the texture's texel (0,0) is
        /// drawn, in <paramref name="paneHwnd"/>'s CLIENT area, physical px, y down;
        /// <paramref name="w"/>, <paramref name="h"/> = the size it is drawn at, physical px.
        /// Native resolves the pane's top-level window and the rect in that window's client
        /// area under per-monitor-v2 awareness, so no desktop coordinate crosses this
        /// boundary. Push before the session starts and every frame the placement is known;
        /// the last value survives a session restart. Windows-only effect.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_texture_target_rect(
            System.IntPtr paneHwnd, int x, int y, int w, int h, uint flags);

        /// <summary>Mirror of the native <c>DxrTextureTargetState</c> (15 x 4 bytes, field for
        /// field). Codes and bits: <see cref="DisplayXRGameViewPlacement.PhaseSourceText"/>.</summary>
        [StructLayout(LayoutKind.Sequential)]
        public struct DxrTextureTargetState
        {
            public int chained, whyNot, reported;
            public uint flags;
            public int wovenX, wovenY, requestedX, requestedY, matched, mismatch;
            public int rectX, rectY, rectW, rectH;
            public int windowlessPredicted;
        }

        /// <summary>
        /// (#471) What the runtime did with the texture target on the live session: whether
        /// the binding was chained (and why not), the phase source the runtime reported, and
        /// the origin it wove at against the requested one. Diagnostic. Returns 1 when chained.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_texture_target_state(out DxrTextureTargetState state);

        /// <summary>
        /// (#459) Game-view calibration marker: 1 = for the next <paramref name="maxMs"/> ms the
        /// native mirror blit draws the position-coded marker
        /// (<see cref="DisplayXRGameViewCalibration"/>) into the Game view's texture instead of
        /// the woven image; 0 = back to the woven image now. The time limit is enforced
        /// natively, so a marker can never outlive a domain reload. Windows editor: the D3D12
        /// and D3D11 native mirror blits, and (#485) the texture Unity's own mirror blit
        /// samples where Unity does not call the native one (the export exists on Windows only).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_gv_calib_marker(int enable, int maxMs);

        /// <summary>
        /// (#459) The same, choosing WHERE the marker is drawn: <paramref name="strip"/> -1 =
        /// over the whole image; 0 / 1 = only the k-th horizontal strip and the k-th vertical
        /// strip (<see cref="DisplayXRGameViewCalibration.InMarker"/>), <paramref name="half"/>
        /// texels on each side of the row / column that is read, the woven image everywhere
        /// else. Windows only.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_gv_calib_marker2(int enable, int maxMs, int strip, int half);

        /// <summary>
        /// (#459) The size of the Game view texture the native mirror blit last drew into
        /// (0 x 0: it has not drawn); where Unity's own blit is the mirror path (#485), the
        /// size of the woven canvas it draws. Returns how many times. Windows only.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_gv_mirror_size(out int w, out int h);

        /// <summary>
        /// (#459) Why the native mirror blit does or does not draw: returns the reason it last
        /// ended with (0 = Unity has not called it, 1 = it drew, 7 = the editor is not on
        /// D3D12, ...: <see cref="DisplayXRGameViewCalibration.NativeMirrorReasonText"/>),
        /// with how many mirror queries offered the native blit to Unity since the session
        /// started and how many times Unity called it.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_native_mirror_status(out int offered, out int calls);

        /// <summary>
        /// (#459) How many frames the marker has been drawn since it was last switched on, with
        /// the size of the image it was laid out for and its row-coded bands (texels).
        /// 0 = not drawn (yet, or not on this graphics API). Windows only.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_gv_calib_marker(out int w, out int h, out int band0, out int band1, out int bandW);

        /// <summary>
        /// (#485) Which draw carried the marker of the current request: 0 none yet, 1 / 2 the
        /// native mirror blit on D3D12 / D3D11, 3 Unity's own mirror blit, through the marker
        /// stamped into the texture it samples
        /// (<see cref="DisplayXRGameViewCalibration.MarkerPathText"/>). With the stamp's own
        /// account: why it did or did not run
        /// (<see cref="DisplayXRGameViewCalibration.StampStatusText"/>), how many times the
        /// texture was stamped and how many mirror queries were handed it. Windows only.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_gv_marker_path(out int stampStatus, out int stamps, out int handed);

        /// <summary>
        /// (#459) Read a 1-px strip of the SCREEN: <paramref name="len"/> pixels from (x, y),
        /// going right (vertical = 0) or down (1), in PHYSICAL virtual-desktop px (native reads
        /// inside a per-monitor-v2 scope; negative coordinates are valid). <paramref name="rgb"/>
        /// receives 0xFFRRGGBB per pixel read and 0 for pixels outside the desktop. Returns the
        /// number of pixels read, 0 on failure. Windows only.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int displayxr_read_screen_strip(int x, int y, int len, int vertical, [Out] uint[] rgb);

        /// <summary>
        /// GameView weave-to-texture presentation (Task (a), editor + texture probe): the
        /// runtime-woven shared texture opened on Unity's D3D device. C# wraps it as an
        /// external Texture2D and draws it into the Game view (DisplayXRGameViewPresenter).
        /// Returns IntPtr.Zero until texture mode publishes it.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern System.IntPtr dxr_prov_get_woven_unity_texture(out uint width, out uint height);

        /// <summary>
        /// The woven content's canvas sub-rect within the shared texture (top-left origin px)
        /// plus the full texture dims, so the presenter can build a normalized texCoords rect.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_get_woven_canvas(
            out int x, out int y, out int cw, out int ch, out uint texw, out uint texh);

        /// <summary>
        /// Request a transparent background BEFORE the session starts (#166 Phase A):
        /// 1 opts the session into ALPHA_BLEND + transparentBackgroundEnabled so the
        /// runtime's DComp overlay composites the woven 3D over the desktop with
        /// per-pixel alpha. Only takes effect if the runtime advertises ALPHA_BLEND.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_transparent_background(int enable);

        /// <summary>
        /// The app's own name, sent as <c>xrCreateInstance</c>'s <c>applicationName</c>
        /// (#525): the runtime groups an app's connections, titles a tile whose window has
        /// no title, and names an app-share source by it. Sent as UTF-8; the native side
        /// cuts it to 127 bytes on a character boundary. Null or empty sends the fixed
        /// "DisplayXR Unity Provider". Call before the subsystem starts.
        /// </summary>
        public static void dxr_prov_set_app_name(string name)
        {
            dxr_prov_set_app_name_utf8(Utf8Z(name ?? ""));
        }

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl, EntryPoint = "dxr_prov_set_app_name")]
        static extern void dxr_prov_set_app_name_utf8(byte[] nameUtf8);

        /// <summary>
        /// Can the active OpenXR runtime run DisplayXR (#529)? 1: yes. 0: no, it lacks
        /// <c>XR_DXR_display_info</c> or refused the loader handshake. -1: unknown. Loads the
        /// runtime's library but creates no instance. Call on the main thread before the
        /// subsystem starts.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_probe_runtime();

        /// <summary>
        /// Set the single 3D-zone rect (client-window px) the runtime frames the
        /// Kooima 3D into (#166 Phase B). Seed BEFORE the session starts (like the
        /// hook SeedLaunchZone) so the swapchain is born zone-sized. w&lt;=0||h&lt;=0 clears.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_3d_zone_rect(int x, int y, int w, int h);

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_clear_3d_zone();

        /// <summary>
        /// Set the total number of 3D zones (#166 Phase B2): 1 primary + extras. 0/1 →
        /// no extra zones. Clamped to the provider's max (4, Unity's render-pass cap).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_zone_count(uint totalZones);

        /// <summary>Set 3D zone `index`'s rect (client-window px). index 0 = primary.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_zone(uint index, uint zoneId, int x, int y, int w, int h);

        /// <summary>
        /// Set 3D zone `index`'s cosmetic edge feather radius (client-window px;
        /// 0 = hard, the default). Chained as XrDisplayZoneFeatherDXR at submit
        /// (display-zones spec v3); pre-v3 runtimes ignore it (hard edges).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_zone_feather(uint index, float featherPx);

        /// <summary>
        /// Lazily create the provider's Local2D overlay swapchain + cross-device bridge
        /// (#166 Phase B) sized to w×h and return the Unity-device handle. Mirrors
        /// dxr_prov_get_wsui_bridge. C# CopyTexture's the canvas RT into it each frame.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_get_local2d_bridge(
            uint width, uint height,
            out System.IntPtr nativePtr, out uint outWidth, out uint outHeight);

        /// <summary>
        /// Live size in px of the window (or workspace tile) the runtime composites this app
        /// into, as last measured by the provider; 0 when no session runs or no size is known.
        /// In a transparent-overlay app Unity's own window is cloaked, so <c>Screen.*</c> does
        /// not describe it. Use the aspect; the absolute values are native-DPI pixels.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_composited_size(out uint width, out uint height);

        /// <summary>Set the Local2D dest rect in client-window pixels. w&lt;=0||h&lt;=0 clears.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_local2d_rect(int x, int y, int w, int h);

        /// <summary>
        /// (#336) Vulkan: 1 while the Local2D overlay bridge wants a copy from Unity —
        /// right after it is created, and after <see cref="dxr_prov_local2d_request_copy"/>,
        /// until a copy is actually recorded. Always 0 on the other backends.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_local2d_needs_copy();

        /// <summary>(#336) Vulkan: the Local2D canvas re-rendered — ask for a copy.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_local2d_request_copy();

        /// <summary>
        /// (#336) The plugin's render-event callback, for <c>GL.IssuePluginEvent</c>.
        /// On Vulkan the 2D overlay layers are filled from that event instead of
        /// <c>Graphics.CopyTexture</c> into a wrapped bridge.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern System.IntPtr dxr_prov_get_render_event_func();

        /// <summary>
        /// (#507) Render-event callback for <c>CommandBuffer.IssuePluginEventAndData</c>
        /// (<c>DisplayXRMirrorPrewarm</c>, editor only): resolves the Game view's mirror target on
        /// Unity's render thread ahead of the native mirror blit. Zero where it does not apply (not
        /// D3D12, or turned off by DISPLAYXR_PROV_MIRROR_PREWARM=0 / DISPLAYXR_PROV_MIRROR_RT_CACHE=0).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern System.IntPtr dxr_prov_get_mirror_prewarm_event_func();

        /// <summary>Event id: copy the Local2D canvas RT into its Vulkan overlay bridge.
        /// Keep in sync with DXR_EVENT_VK_OVERLAY_COPY_LOCAL2D (displayxr_unity_plugin.cpp).</summary>
        public const int kVkOverlayCopyLocal2DEvent = 0x44585201;

        /// <summary>(#336) wsui twin of <see cref="dxr_prov_local2d_needs_copy"/>, per slot.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_wsui_needs_copy_slot(int slot);

        /// <summary>(#336) wsui twin of <see cref="dxr_prov_local2d_request_copy"/>, per slot.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_wsui_request_copy_slot(int slot);

        /// <summary>Event id for wsui slot 0; slot N is this + N. Keep in sync with
        /// DXR_EVENT_VK_OVERLAY_COPY_WSUI0 (displayxr_unity_plugin.cpp).</summary>
        public const int kVkOverlayCopyWsuiEvent0 = 0x44585210;

        /// <summary>Per-slot form of <see cref="dxr_prov_get_wsui_bridge"/>.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_get_wsui_bridge_slot(
            int slot, uint width, uint height,
            out System.IntPtr nativePtr, out uint outWidth, out uint outHeight);

        /// <summary>
        /// Per-eye foreground-clip data (#166 Phase B): the eye's foreground far
        /// (view-space display-plane distance, world units) + the eye WORLD position
        /// (Unity coords). DisplayXRDisplay publishes these to the URP ForegroundClipURP
        /// globals in provider mode (DisplayXRFeature.GetStereoMatrices is inert then).
        /// <para>
        /// Since #318 the far already includes the runtime's advisory rear depth budget
        /// (see <see cref="dxr_prov_get_rear_budget"/>). That offset is 0 — so the far is
        /// the display plane exactly, as before — whenever <c>XR_DXR_depth_budget</c> is
        /// absent or the session is not transparent.
        /// </para>
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_get_eye_clip(
            uint eye, out float outFar, out float outEx, out float outEy, out float outEz);

        /// <summary>
        /// The last locate's REAR DEPTH BUDGET (<c>XR_DXR_depth_budget</c>, #318): the
        /// runtime's advisory answer to "may this transparent overlay draw behind the
        /// display plane right now?", decided from the horizontal structure of the
        /// desktop behind the content and already time-ramped runtime-side.
        /// </summary>
        /// <param name="outState">
        /// <see cref="DisplayXRDepthBudget.BudgetState"/> as an int — why this value.
        /// </param>
        /// <param name="outFarOffsetVH">
        /// Budget in virtual display heights: 0 = clip at the display plane,
        /// &gt;= 1000 = unrestricted.
        /// </param>
        /// <param name="outCueEnergy">
        /// 0..1 diagnostic: how much horizontal structure the runtime measured.
        /// </param>
        /// <param name="outRearOffsetWorld">
        /// The budget resolved into APP WORLD UNITS — the distance behind each eye's
        /// display-plane far that may now be drawn. Already folded into
        /// <see cref="dxr_prov_get_eye_clip"/>'s far; the URP clip pass needs it
        /// separately because its shader derives the per-eye display-plane distance
        /// itself.
        /// </param>
        /// <returns>
        /// 1 when the runtime filled the chained struct, 0 when the extension is absent
        /// or untouched — in which case every out is 0, i.e. today's behaviour, so no
        /// caller has to distinguish the two.
        /// </returns>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_rear_budget(
            out int outState, out float outFarOffsetVH,
            out float outCueEnergy, out float outRearOffsetWorld);

        /// <summary>
        /// Publish the app's content AABB (world space, Unity coords) so the runtime
        /// measures only the desktop the content is actually drawn over
        /// (<c>XR_DXR_depth_budget</c> v2, #318). Pushed every frame by
        /// <see cref="DisplayXRContentBounds"/>. Without it — no component in the scene,
        /// or <paramref name="enable"/> 0 — nothing is chained and the runtime judges the
        /// whole canvas, which is the documented fallback rather than a failure.
        /// </summary>
        /// <param name="marginNormalized">
        /// Extra dilation the app wants, in canvas-normalised units, ON TOP of the
        /// runtime's own default. 0 = the runtime default alone.
        /// </param>
        // ---- Depth-aware cursor (XR_DXR_cursor_depth, ADR-046) ----------------
        // Driven by DisplayXRCursorDepth; apps use that class, not these.

        /// <summary>Mirrors <c>DxrProvCursorState</c>.</summary>
        [StructLayout(LayoutKind.Sequential)]
        public struct CursorState
        {
            public uint runtimeSpec;
            public int enabled;
            public int requested;
            public int willDraw;
            public float disparity;
        }

        /// <summary>Opt in/out. source: 0 = measured disparity, 1 = app point.
        /// margin: eye baselines; &lt;= 0 = the runtime default.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_cursor_configure(int enabled, int source, float margin);

        /// <summary>Pointer in Unity screen pixels (origin bottom-left) + the screen size.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_cursor_set_pointer(
            int valid, float mouseX, float mouseY, float screenW, float screenH);

        /// <summary>App-point hits under the cursor footprint: Unity-world xyz triples.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_cursor_set_hits(float[] xyz, uint count);

        /// <summary>Footprint rays (origin xyz, dir xyz) in Unity world; returns the count.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern uint dxr_prov_cursor_get_footprint_rays(float[] outRays, uint maxRays);

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_cursor_get_state(out CursorState state);

        /// <summary>Mirrors <c>DxrProvCursorEye</c>: eye 0 as Unity rendered it.</summary>
        [StructLayout(LayoutKind.Sequential)]
        public unsafe struct CursorEye
        {
            public fixed float position[3];    // OpenXR locate space
            public fixed float orientation[4]; // x, y, z, w
            public fixed float projection[16]; // GL-style, column-major
            public fixed float viewport[2];    // rendered fraction of the eye texture
            public int valid;
        }

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_cursor_get_eye(out CursorEye eye);

        /// <summary>Pointer canvas UV (top-left origin, v down); 1 when on the canvas.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_cursor_get_canvas_uv(out float u, out float v);

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_content_bounds(
            float minX, float minY, float minZ,
            float maxX, float maxY, float maxZ,
            float marginNormalized, int enable);

        /// <summary>
        /// Publish the app's content occupancy <b>mask</b> — the silhouette rather than
        /// a box around it (<c>XR_DXR_depth_budget</c> v3, #318). A rectangle around a
        /// character is roughly three times its area, so most of what the runtime would
        /// measure is background the model never covers; the mask fixes that.
        /// <para>
        /// <paramref name="cells"/> is row-major, top-left origin, one byte per cell,
        /// nonzero = occupied, normalised to the <b>window client rect</b> — which is
        /// exactly what <see cref="DisplayXRTransparentOverlay"/>'s silhouette readback
        /// already produces for <c>SetWindowRgn</c>. The bytes are copied (and reduced
        /// to at most 256 per side with an any-coverage filter), so the buffer need only
        /// live for the duration of the call: an <c>AsyncGPUReadback</c> NativeArray
        /// qualifies, a retained pointer to one would not.
        /// </para>
        /// <para>
        /// <paramref name="cells"/> <c>IntPtr.Zero</c>, or a degenerate size, clears it;
        /// the runtime then falls back to the bounds rect, then the 3D zones, then the
        /// whole canvas. Inert against a runtime older than spec v3.
        /// </para>
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_content_mask(
            System.IntPtr cells, uint w, uint h, uint stride);

        /// <summary>Per-zone per-eye foreground clip (#166 multi-zone). Zone 0 = primary,
        /// i>=1 = extra zone i-1. Returns 1 on success.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_zone_eye_clip(
            uint zone, uint eye, out float outFar, out float outEx, out float outEy, out float outEz);

        /// <summary>Zone SLOT bound (#449): 1 + (index of the last live extra slot + 1), so
        /// loop 0..count-1 and skip slots whose getters return 0 (a dead slot can sit below
        /// the bound). Greater than 1 means some extra zone is live. Multi-zone transparent
        /// mask (#166): the overlay unions a per-zone silhouette.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern uint dxr_prov_get_zone_count();

        /// <summary>Fill zone `zone`'s cyclopean L/R view+proj (float[16] each,
        /// column-major). Returns 1 on success. Zone 0 = primary; i>=1 = extra i-1.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_zone_stereo_matrices(
            uint zone,
            [Out] float[] lv, [Out] float[] lp, [Out] float[] rv, [Out] float[] rp);

        /// <summary>Fill zone `zone`'s window-client pixel rect (top-left origin).
        /// Returns 1 on success.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_zone_rect_px(
            uint zone, out int x, out int y, out int w, out int h);

        /// <summary>The app-authored 3D zone rect (window-client pixels, top-left origin)
        /// while the located views frame it: an app zone that is live, the predicate the
        /// depth-aware cursor maps the pointer with. Returns 0 when the views frame the
        /// whole screen (no zone, a cleared one, the provider's own Game-view zone, a
        /// runtime without display zones). Absent from native libraries older than #460:
        /// callers catch <c>EntryPointNotFoundException</c> and treat it as 0.</summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_app_zone_rect_px(
            out int x, out int y, out int w, out int h);

        /// <summary>
        /// Push the stereo rig tunables to the provider (minus the clipAtDisplayPlane
        /// flag the rig descriptor doesn't carry). Scale-as-zoom
        /// must be folded into virtualDisplayHeight / invConvergenceDistance by the
        /// caller (the native side mirrors the standalone and ignores scale).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_tunables(
            float ipdFactor, float parallaxFactor, float perspectiveFactor,
            float virtualDisplayHeight, float invConvergenceDistance, float fovOverride,
            float nearZ, float farZ, int cameraCentric);

        /// <summary>
        /// (#496) Camera-centric rig: 1 = the eye scale (XrCameraRigDXR.metersToVirtual)
        /// follows the convergence distance, 0 = physical eye spacing (the default). Absent
        /// from native binaries older than this option (EntryPointNotFoundException).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_camera_depth_scaling(int enabled);

        /// <summary>
        /// (#516) The <c>XR_DXR_view_rig</c> spec version the runtime advertises: 0 when it does
        /// not, or with no session (session start and stop reset it). The camera rig's eye scale
        /// (metersToVirtual) is spec 3. Absent from older native binaries
        /// (EntryPointNotFoundException).
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern uint dxr_prov_view_rig_version();

        /// <summary>
        /// Push the rig (scene/parent) pose in Unity world coords; the native side
        /// converts to OpenXR. enabled=0 reverts to identity.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_set_display_pose(
            float px, float py, float pz,
            float ox, float oy, float oz, float ow,
            int enabled);

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_get_display_info(out DisplayInfo info);

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_get_render_rect(out uint width, out uint height);

        // ---- Window-space UI (HUD) bridge (#67/#166) -------------------------
        // Lazily creates the provider's wsui overlay swapchain + cross-device
        // bridge sized to w×h and returns the Unity-device handle of the bridge.
        // C# Graphics.CopyTexture's the canvas RT into it each frame.
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern void dxr_prov_get_wsui_bridge(
            uint width, uint height,
            out System.IntPtr nativePtr, out uint outWidth, out uint outHeight);

        // ---- Rendering modes -------------------------------------------------

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern uint dxr_prov_get_mode_count();

        /// <summary>
        /// Rendering mode <paramref name="index"/>. The name is the runtime's UTF-8 string,
        /// decoded as UTF-8 (the ByValTStr on <see cref="ModeInfo"/> would decode it with the
        /// ANSI code page).
        /// </summary>
        public static int dxr_prov_get_mode_info(uint index, out ModeInfo info)
        {
            int rc = dxr_prov_get_mode_info_native(index, out ModeInfoNative n);
            info = new ModeInfo
            {
                modeIndex = n.modeIndex,
                viewCount = n.viewCount,
                tileColumns = n.tileColumns, tileRows = n.tileRows,
                viewWidthPx = n.viewWidthPx, viewHeightPx = n.viewHeightPx,
                viewScaleX = n.viewScaleX, viewScaleY = n.viewScaleY,
                hardwareDisplay3D = n.hardwareDisplay3D,
                isActive = n.isActive,
                isRequestable = n.isRequestable,
                name = FromUtf8Z(n.name),
            };
            return rc;
        }

        // DxrProvModeInfo as native lays it out, with the name as raw bytes.
        [StructLayout(LayoutKind.Sequential)]
        struct ModeInfoNative
        {
            public uint modeIndex;
            public uint viewCount;
            public uint tileColumns, tileRows;
            public uint viewWidthPx, viewHeightPx;
            public float viewScaleX, viewScaleY;
            public int hardwareDisplay3D;
            public int isActive;
            public int isRequestable;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 64)] public byte[] name;
        }

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl, EntryPoint = "dxr_prov_get_mode_info")]
        static extern int dxr_prov_get_mode_info_native(uint index, out ModeInfoNative info);

        // NUL-terminated UTF-8 in and out, as DisplayXRDesktop and DisplayXRMcp pass strings:
        // a marshalled .NET string uses the ANSI code page on Windows.
        static byte[] Utf8Z(string s)
        {
            if (s == null) return null;
            int n = System.Text.Encoding.UTF8.GetByteCount(s);
            var b = new byte[n + 1];
            System.Text.Encoding.UTF8.GetBytes(s, 0, s.Length, b, 0);
            return b;
        }

        static string FromUtf8Z(byte[] b)
        {
            if (b == null) return "";
            int n = System.Array.IndexOf(b, (byte)0);
            return System.Text.Encoding.UTF8.GetString(b, 0, n < 0 ? b.Length : n);
        }

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern uint dxr_prov_get_active_mode_index();

        /// <summary>
        /// (#266) Origin of the 3D panel on the Windows virtual desktop, in SIGNED
        /// PHYSICAL pixels. Returns 0 when the runtime predates XR_DXR_display_info v16.
        /// <para>
        /// (0,0) is a LEGITIMATE value — a panel that is the primary display sits there —
        /// so test the RETURN VALUE, never the coordinates, to decide whether an answer
        /// was given.
        /// </para>
        /// <para>
        /// Prefer <see cref="dxr_prov_move_window_to_display"/> over acting on these from
        /// C#. Managed code here runs in Unity's process DPI awareness, where Windows
        /// virtualizes geometry on any monitor whose scale differs from the primary's, so
        /// a managed SetWindowPos/MoveMainWindowTo would land the window wrong on exactly
        /// the mixed-DPI multi-monitor rigs this exists to serve (#263).
        /// </para>
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_get_display_desktop_origin(out int x, out int y);

        /// <summary>
        /// (#266) Move the app's own window onto the 3D panel, centred. Returns 1 on
        /// success — including the no-op case where the window is already on that panel,
        /// which is the common one for users who worked around #266 by making the panel
        /// their primary display. The move happens natively, inside a
        /// PER_MONITOR_AWARE_V2 thread context, so the coordinates never pass through
        /// Unity's virtualized DPI space. Windows only; returns 0 elsewhere.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_move_window_to_display();

        /// <summary>
        /// The same move as part of the app's start (<see cref="DisplayXRTargetDisplay"/>
        /// once the session runs): on Linux native Wayland it keeps the logical size the
        /// window opened with while neither the app nor the user has placed it, as the
        /// start-up placement does. Elsewhere identical to
        /// <see cref="dxr_prov_move_window_to_display"/>.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_move_window_to_display_at_start();

        /// <summary>
        /// The start-up placement (on by default; <see cref="DisplayXRTargetDisplay.PlaceOnPanelAtStart"/>):
        /// the window goes onto the 3D panel unless the app or the user placed it, it is
        /// there already, the runtime did not confirm a panel, or
        /// <c>DISPLAYXR_PANEL_PLACEMENT</c> is <c>0</c>/<c>off</c>. Native-Wayland Linux
        /// players only for now; 0 everywhere else. 1 moving it, 2 it is there, 3 deciding
        /// once the window is shown, -1 placed already, -2 not shown in time, 0 not done.
        /// </summary>
        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_place_window_at_start();

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_request_rendering_mode(uint modeIndex);

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_request_display_mode(int mode3d);

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_set_eye_tracking_mode(int manual);

        // ---- Atlas capture (XR_DXR_atlas_capture, #140) ----------------------

        /// <summary>
        /// (#518) The longest atlas-capture path prefix, in UTF-8 bytes:
        /// <c>XrAtlasCaptureInfoDXR.pathPrefix</c> holds <c>XR_ATLAS_CAPTURE_PATH_MAX_DXR</c>
        /// (256) bytes with the terminating NUL.
        /// </summary>
        public const int AtlasCapturePathMaxBytes = 255;

        /// <summary>
        /// Ask the runtime to write its atlas to <c>&lt;pathPrefix&gt;_atlas_*.png</c>. The prefix
        /// goes to the runtime as UTF-8, as every OpenXR string does: marshalled as LPStr
        /// (the ANSI code page) a path with non-ASCII characters was mangled. A prefix longer
        /// than <see cref="AtlasCapturePathMaxBytes"/> in UTF-8 is refused here (0): the native
        /// copy would cut it, possibly inside a multi-byte character, and the capture would go
        /// to another path (#518).
        /// </summary>
        public static int dxr_prov_capture_atlas(string pathPrefix, int stage)
        {
            byte[] utf8 = Utf8Z(pathPrefix);
            if (utf8 != null && utf8.Length - 1 > AtlasCapturePathMaxBytes) return 0;
            return dxr_prov_capture_atlas_utf8(utf8, stage);
        }

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl, EntryPoint = "dxr_prov_capture_atlas")]
        static extern int dxr_prov_capture_atlas_utf8(byte[] pathPrefixUtf8, int stage);

        // ---- Event consumption (atomic read-and-clear) -----------------------

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_consume_mode_changed(out uint prevIndex, out uint curIndex);

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_consume_hw_state_changed(out int hw3d);

        [DllImport(LibName, CallingConvention = CallingConvention.Cdecl)]
        public static extern int dxr_prov_consume_eye_tracking_changed(out int isTracking, out int activeMode);
    }
}
