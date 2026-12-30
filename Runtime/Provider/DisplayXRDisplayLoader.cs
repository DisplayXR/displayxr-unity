// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

using System.Collections.Generic;
using UnityEngine;
using UnityEngine.Rendering;
using UnityEngine.XR;
using UnityEngine.XR.Management;
#if UNITY_EDITOR
using UnityEditor;
#endif

namespace DisplayXR
{
    /// <summary>
    /// XRLoader for the custom DisplayXR IUnityXRDisplay Display Provider (epic
    /// #166). Registering it under XR Plug-in Management is what makes the
    /// "DisplayXR Display" subsystem a real toggle and ships
    /// Runtime/UnitySubsystemsManifest.json in builds automatically — replacing the
    /// M1 [RuntimeInitializeOnLoadMethod] bootstrap + manifest hand-copy.
    ///
    /// The native provider (registered from UnityPluginLoad) implements the
    /// subsystem; this loader creates/starts/stops it and owns the lifecycle of the
    /// per-frame <see cref="DisplayXRProviderDriver"/>. It also creates the
    /// "DisplayXR Input" <see cref="XRInputSubsystem"/> next to it (controllers and
    /// styluses from the runtime's input providers, through the session's own OpenXR
    /// actions; <see cref="DisplayXRInput"/>), unless the app opts out. Keyboard,
    /// mouse and touch stay ordinary Unity input. Companion subsystems that need the same lifecycle but live in a
    /// package-gated assembly (the XR Hands subsystem, <c>Runtime/Hands/</c>) attach
    /// through <see cref="DisplayXRCompanionSubsystems"/>, raised at each stage below.
    /// </summary>
    public sealed class DisplayXRDisplayLoader : XRLoaderHelper
#if UNITY_EDITOR
        , IXRLoaderPreInit
#endif
    {
        // Must match Runtime/UnitySubsystemsManifest.json's display "id".
        const string k_DisplayId = "DisplayXR Display";

#if UNITY_EDITOR
        /// <summary>
        /// XR pre-init (#247): XR Management's build processor writes this library
        /// name into the player's boot.config (`xrsdk-pre-init-library`), making the
        /// engine load our native plugin BEFORE graphics-device creation and call its
        /// XRSDKPreInit export. On Vulkan that is load-bearing: it supplies the
        /// VkPhysicalDevice (aligned with the runtime's pick) and the external-memory
        /// device extensions, and it is what keeps Unity's XR-aware Vulkan init from
        /// running with xrDevice=NULL and crashing on the first XR texture. Harmless
        /// on D3D/Metal (the provider no-ops for renderers it doesn't handle).
        /// </summary>
        public string GetPreInitLibraryName(BuildTarget buildTarget, BuildTargetGroup buildTargetGroup)
        {
            return "displayxr_unity";
        }
#endif

        static readonly List<XRDisplaySubsystemDescriptor> s_DisplayDescriptors = new();
        static readonly List<XRInputSubsystemDescriptor> s_InputDescriptors = new();

        /// <summary>The created display subsystem (null until Initialize succeeds).</summary>
        public XRDisplaySubsystem DisplaySubsystem => GetLoadedSubsystem<XRDisplaySubsystem>();

        /// <summary>
        /// The created input subsystem ("DisplayXR Input": controllers and styluses of any
        /// DisplayXR input provider as <c>UnityEngine.XR.InputDevice</c>s), or null when
        /// <see cref="DisplayXRInput.Enabled"/> is off or the descriptor is missing.
        /// </summary>
        public XRInputSubsystem InputSubsystem => GetLoadedSubsystem<XRInputSubsystem>();

        /// <summary>
        /// True between a successful <see cref="Start"/> and the matching <see cref="Stop"/>
        /// — i.e. while the native display subsystem is running. NOT the same as
        /// <see cref="DisplayXRProvider.IsRunning"/>, which additionally requires the
        /// OpenXR session (started on the render thread in GfxStart, so it lags this by a
        /// frame or two even in a healthy run). Window-mutating components gate on the
        /// pair — see DisplayXRTransparentOverlay (#256).
        /// </summary>
        internal static bool SubsystemRunning { get; private set; }

        // The loader between Start and Stop, for StopAfterSessionEnded.
        static DisplayXRDisplayLoader s_Started;

        /// <summary>
        /// True while DisplayXR has given up for this run and Unity renders in 2D: the loader
        /// declined in <see cref="Initialize"/> (no DisplayXR runtime, no native plug-in, an editor
        /// setup the provider cannot run in) or <see cref="StopAfterSessionEnded"/> stopped
        /// the subsystem after the session ended. A plain Stop → Start, such as the editor's
        /// dock / undock switch, leaves it alone. Cleared once a session runs again (an app
        /// may restart XR with StartSubsystems() after a loss; a start whose session never
        /// comes up stays in 2D) and when Play is entered. <see cref="DisplayXRDisplay"/>
        /// reads it to frame its virtual display in 2D (#256), and to undo that if XR comes
        /// back.
        /// </summary>
        internal static bool RunningIn2D { get; private set; }

        /// <summary>The driver saw a session running: XR is back, leave the 2D fallback.</summary>
        internal static void OnSessionRunning() => RunningIn2D = false;

        // The URP foreground clip (DisplayXR/ForegroundClipURP) reads these globals, and only
        // the active rig writes them, while the driver runs. Once XR stops, their last armed
        // values would keep the full-screen pass clipping Unity's 2D view at the old display
        // plane, so Stop disarms them (#502). The rig re-arms them when XR runs again.
        static readonly int s_ForegroundFarId = Shader.PropertyToID("_DXRForegroundFar");
        static readonly int s_RearOffsetId = Shader.PropertyToID("_DXRRearOffset");

        static void DisarmForegroundClip()
        {
            Shader.SetGlobalVector(s_ForegroundFarId, Vector4.zero);
            Shader.SetGlobalVector(s_RearOffsetId, Vector4.zero);
        }

        // Enter Play Mode with domain reload off keeps statics: start every Play in 3D.
        [RuntimeInitializeOnLoadMethod(RuntimeInitializeLoadType.SubsystemRegistration)]
        static void ResetRunningIn2D() => RunningIn2D = false;

        /// <summary>
        /// Stop the running subsystem because the runtime ended the session: it was lost
        /// (any player or the editor) or the runtime asked the app to exit in the editor,
        /// where Application.Quit() does nothing. GfxStop destroys the session and the
        /// instance, the overlay window goes with the subsystem, and Unity renders the app
        /// in 2D in its own window. XR Management still counts the loader as initialized,
        /// so the normal shutdown at quit / end of Play runs as usual. Nothing starts it
        /// again by itself: a returning runtime is not picked up until the app restarts XR.
        /// </summary>
        internal static void StopAfterSessionEnded()
        {
            RunningIn2D = true;
            var loader = s_Started;
            if (loader == null) return;
            loader.Stop();
        }

        public override bool Initialize()
        {
            // Any decline below leaves Unity rendering in 2D. A success does not clear an
            // earlier fallback: that waits until a session actually runs (OnSessionRunning).
            bool ok = InitializeProvider();
            if (!ok) RunningIn2D = true;
            return ok;
        }

        bool InitializeProvider()
        {
            // GRACEFUL 2D FALLBACK (#256/#257). Decline BEFORE anything is created: the
            // native LifecycleStart is the only site that creates the "DisplayXR Overlay"
            // HWND, and it runs before the session is ever attempted — so on a machine
            // with no runtime the session refusal used to arrive too late, leaving a
            // TOPMOST orphan overlay and (for transparent apps) a cloaked Unity window.
            // Returning false here means XR-Management proceeds without the subsystem and
            // Unity renders normally into its own window. Same probe the public
            // DisplayXRRuntime API exposes, which is the same resolution the native
            // session start performs.
            if (DisplayXRRuntime.ProbeSupported && !DisplayXRRuntime.IsInstalled)
            {
                Debug.LogWarning("[DisplayXR] No DisplayXR runtime found on this machine — " +
                    "XR disabled, running as a standard 2D application. (Install the DisplayXR " +
                    "runtime for 3D; set XR_RUNTIME_JSON to override.)");
                return false;
            }

            // macOS EDITOR gate (#204): built players run the full zero-copy Metal
            // pipeline, but the Unity EDITOR SEGVs in its Metal GfxDeviceWorker
            // (CreateColorRenderSurface NULL deref) whenever it allocates a new
            // color RenderSurface while XR passes are active — reproduced on
            // 6000.3 + 6000.4 with zero provider command buffers in flight (a
            // Unity editor defect; full bisection on #204). Until a Unity fix or
            // workaround lands, macOS editor Play Mode declines cleanly instead
            // of crashing the editor. DISPLAYXR_METAL_EDITOR=1 opts back in for
            // the workaround hunt. Built players (OSXPlayer) are unaffected.
            if (Application.platform == RuntimePlatform.OSXEditor &&
                System.Environment.GetEnvironmentVariable("DISPLAYXR_METAL_EDITOR") != "1")
            {
                Debug.LogWarning("[DisplayXR] macOS editor Play Mode is disabled pending a Unity " +
                    "editor Metal fix (see displayxr-unity#204) — build & run a macOS player to " +
                    "test stereo, or set DISPLAYXR_METAL_EDITOR=1 to opt in anyway.");
                return false;
            }

            // Vulkan EDITOR gate (#247): Unity's Vulkan backend has an XR-aware
            // device-init path that must be fed by the XR pre-init provider
            // (boot.config xrsdk-pre-init-library -> XRSDKPreInit) at engine
            // startup. boot.config exists only in BUILT players, so in editor
            // Play Mode xrDevice is unavoidably NULL and Unity hard-crashes in
            // vk::Image::CreateImageViews on the first XR texture — proven by
            // bisect (crashes even with a Unity-allocated colour target, commit
            // f5dbf59). Decline cleanly instead of crashing the editor.
            //
            // The gate applies on Linux for the same structural reason (#249), but the
            // advice differs: Linux has no D3D to switch the editor to, so building a
            // player is the only route.
            if (Application.isEditor &&
                SystemInfo.graphicsDeviceType == GraphicsDeviceType.Vulkan)
            {
                bool linuxEditor = Application.platform == RuntimePlatform.LinuxEditor;
                Debug.LogWarning("[DisplayXR] Vulkan editor Play Mode is not supported (Unity's " +
                    "VK XR path needs the boot.config pre-init hook, which only exists in built " +
                    "players — displayxr-unity#" + (linuxEditor ? "249" : "247") + "). " +
                    (linuxEditor
                        ? "Build & run a Linux player to test Vulkan — the editor has no " +
                          "alternative graphics API this provider supports."
                        : "Build & run a Windows player to test Vulkan, or switch the editor " +
                          "to D3D12/D3D11."));
                return false;
            }

            // The P/Invokes below throw without the native library (DisplayXRNative.Available
            // says when); without this check the exception left Initialize instead of the
            // loader declining, so the app did not fall back to 2D.
            if (!DisplayXRNative.Available)
            {
                Debug.LogWarning("[DisplayXR] The DisplayXR native plug-in (displayxr_unity) could " +
                    "not be loaded on " + Application.platform + " — XR disabled, running as a " +
                    "standard 2D application. A git install from main has no Linux or Android " +
                    "binaries: install a release (the upm branch or a release .tgz).");
                return false;
            }

            // Align the runtime's suggested adapter with Unity's BEFORE the subsystem
            // exists (#242). The runtime reads DXR_D3D_FORCE_GPU lazily, at
            // xrGetD3D11/12GraphicsRequirementsKHR time, but the OpenXR loader loads the
            // runtime DLL at xrCreateInstance — so this is the deadline for the write to
            // be observed. A mismatch here is not cosmetic: the eye bridge goes
            // cross-adapter and presents black (#240), which since #241 the provider
            // refuses to start on. Default (Auto) is a no-op on single-GPU boxes and on
            // the ordinary discrete path.
            DisplayXRGpuPreference.Apply();

            // Another vendor's runtime is active (#529): its session could never start, and
            // the app would stay on the 3D path without 3D. Decline as for no runtime. After
            // Apply(), because the check loads the runtime's library. Only a clear "no"
            // declines; a native plug-in older than this export goes on as before.
            int probe = -1;
            try { probe = DisplayXRProviderNative.dxr_prov_probe_runtime(); }
            catch (System.EntryPointNotFoundException) { }
            if (probe == 0)
            {
                Debug.LogWarning("[DisplayXR] The active OpenXR runtime is not DisplayXR (" +
                    DisplayXRRuntime.ResolvedManifestPath + ") — XR disabled, running as a standard " +
                    "2D application. (Make DisplayXR the active OpenXR runtime for 3D; set " +
                    "XR_RUNTIME_JSON to override.)");
                DisplayXRTransparentOverlay.WithdrawTransparentSession();
                return false;
            }

            // Send the app's own name to xrCreateInstance (#525), as the Unreal plug-in sends
            // its project name. A native plug-in older than this export keeps the fixed name.
            try { DisplayXRProviderNative.dxr_prov_set_app_name(Application.productName); }
            catch (System.EntryPointNotFoundException) { }

            // Pick the stereo render mode BEFORE creating/starting the subsystem so
            // the native GfxStart (which reads it) sees the right value (#166 task #8).
            // URP and HDRP render Single-Pass-Instanced on every supported platform/API;
            // BiRP renders opaque geometry wrong under SPI (skybox-only), so it gets
            // MultiPass. The full policy table is in IsSinglePassEligible().
            bool spi = IsSinglePassEligible();
            DisplayXRProviderNative.dxr_prov_set_single_pass(spi ? 1 : 0);
            Debug.Log("[DisplayXR] Provider render mode: " + (spi ? "Single-Pass-Instanced" : "MultiPass")
                      + " (pipeline=" + (GraphicsSettings.currentRenderPipeline != null
                          ? GraphicsSettings.currentRenderPipeline.GetType().Name : "Built-in")
                      + ", gfx=" + SystemInfo.graphicsDeviceType + ")");

            // In editor Play Mode the runtime must weave into a window that COEXISTS
            // with the editor, not the app-owned overlay (which tracks Unity's window =
            // the whole editor) and not self-host (no bound HWND → window-relative Kooima
            // dead + focus-switch crash). Opt into the dedicated standalone window (#173)
            // before the subsystem starts (LifecycleStart reads the flag). Built players
            // keep the overlay default. Windows-only behavior: on macOS the runtime
            // self-hosts its NSWindow (the Metal bring-up shape, #204) — the dedicated
            // flag also selects the D3D11 editor bridge, which doesn't exist there.
            // macOS parity (#205): the flag also tells the Metal provider to weave
            // into a dedicated preview window in the editor, vs. Unity's own game
            // window (the input-transparent in-app overlay) in a built player — so
            // built-player mouse/keyboard reach Unity's window, not a detached one.
            if (Application.platform == RuntimePlatform.WindowsEditor
             || Application.platform == RuntimePlatform.OSXEditor)
            {
                DisplayXRProviderNative.dxr_prov_set_dedicated_window(1);
                Debug.Log("[DisplayXR] Provider: editor Play Mode → dedicated weave window (#173)");
            }

            CreateSubsystem<XRDisplaySubsystemDescriptor, XRDisplaySubsystem>(
                s_DisplayDescriptors, k_DisplayId);
            if (DisplaySubsystem == null)
            {
                Debug.LogError("[DisplayXR] Failed to create the '" + k_DisplayId +
                    "' display subsystem. Is the native plugin present and " +
                    "UnitySubsystemsManifest.json shipped?");
                return false;
            }
            // The input subsystem rides the display one: same native library, same
            // session (the OpenXR actions are attached to the display provider's session).
            if (DisplayXRInput.IsEnabledByApp())
            {
                CreateSubsystem<XRInputSubsystemDescriptor, XRInputSubsystem>(
                    s_InputDescriptors, DisplayXRInput.SubsystemId);
                if (InputSubsystem == null)
                    Debug.LogWarning("[DisplayXR] Input: '" + DisplayXRInput.SubsystemId +
                        "' input subsystem not created (UnitySubsystemsManifest.json without an " +
                        "\"inputs\" entry?) - controllers and styluses stay invisible to Unity");
            }
            // Companions (XR Hands) are created only once the display subsystem exists —
            // never on the declined paths above, where there is no provider to ride.
            DisplayXRCompanionSubsystems.RaiseInitialized();
            return true;
        }

        public override bool Start()
        {
            // (#740 auto-switch) Detect the Game view's dock state and pick the bind mode
            // BEFORE the subsystem starts (session_start reads it): docked → texture +
            // child-glue (in-tab occlusion), undocked → present. Runs on every Start, so a
            // mid-Play dock-transition restart (Stop→Start) re-binds the right mode.
            DisplayXRProviderDriver.ApplyDockModeForSessionStart();
            // (#740) Weave-to-texture GameView is the editor DEFAULT (v2.8.0+): push the
            // enable to native BEFORE the subsystem starts (session_start reads it to bind
            // texture vs external-window). C# owns the editor-vs-player decision, so a built
            // player passes 0 here and can never bind texture mode. Re-set per Start like the
            // other native overrides (session teardown memsets the provider state).
            DisplayXRProviderNative.dxr_prov_set_texture_mode(
                DisplayXRProviderDriver.GameViewTextureModeEnabled() ? 1 : 0);
            // Re-push the render-path decision on EVERY start (#740): the native session
            // teardown memsets the provider state (only runtime_lib survives), so a mid-Play
            // subsystem restart (GameView re-host watcher, future dock auto-switch) would
            // otherwise re-bind with the getter's SPI default — wrong on BiRP. Same lesson
            // as the auto-switch attempt: native overrides must be re-set per start.
            bool spi = IsSinglePassEligible();
            DisplayXRProviderNative.dxr_prov_set_single_pass(spi ? 1 : 0);
            // Push the project color space BEFORE the subsystem starts (session_start → swapchain
            // format). A Linear project on the present path needs an sRGB swapchain so Unity encodes
            // linear→sRGB on store (else the runtime's window present / built player looks too dark;
            // the docked texture path is unaffected — Unity's GameView present does the encode).
            DisplayXRProviderNative.dxr_prov_set_color_space_linear(
                QualitySettings.activeColorSpace == ColorSpace.Linear ? 1 : 0);
            // GameView weave-to-texture fill (Task (a)): stash the Game view's render rect
            // BEFORE the subsystem (→ native session_start) so the forced full-window zone
            // is born at the panel's native resolution (otherwise it freezes at the weave
            // window's creation default and the mirror srcRect over-samples into black).
            DisplayXRProviderDriver.TryPushInitialGameViewRect();
            // Controllers / styluses: the native action binding reads its switch when the
            // session's instance is created (GfxStart, after the display subsystem starts).
            DisplayXRInput.PushEnabledToNative(InputSubsystem != null);
            StartSubsystem<XRDisplaySubsystem>();
            if (InputSubsystem != null) StartSubsystem<XRInputSubsystem>();
            // GameView weave-to-texture (Task (a), editor + probe): the editor XR game view
            // only displays the XR mirror-blit (IMGUI/overlay UI don't composite into it), so
            // presentation goes through the mirror-blit. Select the RESERVED LeftEye mode
            // app-side so QueryMirrorViewBlitDesc is invoked (custom mode ids threw Unity's
            // "Invalide XRSDK BlitMode" assertion). Complements the native frame-desc mode.
            if (DisplaySubsystem != null && DisplayXRProviderDriver.GameViewTextureModeEnabled())
            {
                DisplaySubsystem.SetPreferredMirrorBlitMode((int)XRMirrorViewBlitMode.LeftEye);
                Debug.Log("[DisplayXR] Provider: editor GameView texture mode → preferred mirror blit mode = LeftEye (#740)");
            }
            DisplayXRProviderDriver.EnsureInstance();
            SubsystemRunning = true;
            // RunningIn2D stays as it is: after a lost session an app may restart XR with
            // StartSubsystems() while the runtime is still gone, and the native start then
            // fails on the graphics thread with the view still 2D. The driver clears it once
            // a session runs (OnSessionRunning), and display-centric rigs move back then.
            s_Started = this;
            DisplayXRCompanionSubsystems.RaiseStarted();
            return true;
        }

        public override bool Stop()
        {
            SubsystemRunning = false;
            if (s_Started == this) s_Started = null;
            DisplayXRCompanionSubsystems.RaiseStopped();
            DisplayXRProviderDriver.DestroyInstance();
            DisarmForegroundClip();
            if (InputSubsystem != null) StopSubsystem<XRInputSubsystem>();
            StopSubsystem<XRDisplaySubsystem>();
            return true;
        }

        public override bool Deinitialize()
        {
            DisplayXRCompanionSubsystems.RaiseDeinitialized();
            if (InputSubsystem != null) DestroySubsystem<XRInputSubsystem>();
            DestroySubsystem<XRDisplaySubsystem>();
            return base.Deinitialize();
        }

        /// <summary>
        /// Whether to drive the provider in Single-Pass-Instanced (SPI) mode.
        /// <para>
        /// <b>Default render path:</b> <b>URP and HDRP both default to SPI on D3D11, D3D12,
        /// and Metal.</b> They consume the provider's full per-eye projection matrix and render
        /// into the arraySize=2 SPI swapchain (eyes = array slices 0/1), a pipeline-agnostic
        /// path. <b>BiRP → MultiPass</b> (SPI renders BiRP's off-center opaque geometry wrong).
        /// </para>
        /// <para>
        /// <b>MultiPass now runs on both D3D11 and D3D12</b> (#195): each eye renders into its
        /// own single-slice texture, which the provider copies into the array swapchain's slice
        /// 0/1. On D3D12 the per-eye textures are the own-device bridge; on D3D11 they are plain
        /// Unity textures in a built player (zero-copy) or the own-device bridge in the editor.
        /// So <b>BiRP + D3D11</b> is fully supported (editor + player). D3D11 URP/HDRP use SPI
        /// the same way (zero-copy in players, own-device bridge in the editor).
        /// </para>
        /// Dev overrides: <c>DISPLAYXR_FORCE_SPI=1</c> / <c>DISPLAYXR_FORCE_MULTIPASS=1</c>.
        /// </summary>
        static bool IsSinglePassEligible()
        {
            if (System.Environment.GetEnvironmentVariable("DISPLAYXR_FORCE_MULTIPASS") == "1")
                return false;
            if (System.Environment.GetEnvironmentVariable("DISPLAYXR_FORCE_SPI") == "1")
                return true;

            // EXPLICIT PLATFORM × GRAPHICS-API × PIPELINE POLICY TABLE (#202):
            //
            //   platform × API      | URP | HDRP | BiRP
            //   --------------------|-----|------|------
            //   Windows × D3D11     | SPI | SPI  | MultiPass
            //   Windows × D3D12     | SPI | SPI  | MultiPass
            //   Windows × Vulkan    | SPI | SPI  | MultiPass
            //   macOS   × Metal     | SPI | SPI  | MultiPass
            //   Linux   × Vulkan    | SPI | SPI  | MultiPass   (#249)
            //   Android × Vulkan    | SPI | SPI  | MultiPass   (#418 P4)
            //   anything else       | MultiPass (moot — the native GfxStart no-starts)
            //
            // Rationale: URP and HDRP both consume the provider's full per-eye
            // projection matrix and render into the arraySize=2 SPI swapchain (eyes =
            // array slices 0/1) — pipeline-agnostic, so SPI regardless of API. On
            // Metal the whole arraySize=2 swapchain image is wrapped as one 2-slice
            // Unity texture and Unity renders both eyes into it (#205, hardware-
            // verified: correct off-center stereo, no regression). HDRP+D3D12 SPI was
            // once gated off for a "washed-out splash" (#191), but that washout is
            // pipeline-wide (repros on D3D12 MultiPass and D3D11 SPI too) — an HDRP
            // lighting/exposure issue, not an SPI regression. BiRP → MultiPass (SPI
            // renders BiRP's off-center opaque geometry wrong); MultiPass runs on all
            // three APIs (per-eye single-slice textures woven into slices 0/1: D3D
            // #195, Metal zero-copy slice views #204).
            var plat = Application.platform;
            // Android (#418 P4): same rule as Linux — Vulkan is the only API, URP/HDRP
            // render into one 2-layer bridge image per ring slot, BiRP stays MultiPass.
            bool isAndroid = plat == RuntimePlatform.Android;
            bool isWindows = plat == RuntimePlatform.WindowsPlayer
                          || plat == RuntimePlatform.WindowsEditor;
            bool isMac = plat == RuntimePlatform.OSXPlayer
                      || plat == RuntimePlatform.OSXEditor;
            bool isLinux = plat == RuntimePlatform.LinuxPlayer
                        || plat == RuntimePlatform.LinuxEditor;

            // Vulkan (#247 Windows, #249 Linux) behaves like the other APIs here:
            // URP/HDRP → SPI (one 2-layer bridge image), BiRP → MultiPass (two 1-layer
            // bridge images). The bridge is an external-memory alias either way, so the
            // render-path choice is independent of the backend — same rule as D3D11/D3D12.
            // Linux adds a row rather than an exception: Linux × Vulkan is eligible, and
            // Vulkan is the ONLY eligible API there (the provider has no GL backend).
            var gdt = SystemInfo.graphicsDeviceType;
            bool isD3D11 = gdt == GraphicsDeviceType.Direct3D11;
            bool isD3D12 = gdt == GraphicsDeviceType.Direct3D12;
            bool isVulkan = gdt == GraphicsDeviceType.Vulkan;
            bool isMetal = gdt == GraphicsDeviceType.Metal;
            bool apiEligible = (isWindows && (isD3D11 || isD3D12 || isVulkan))
                            || (isMac && isMetal)
                            || (isLinux && isVulkan)
                            || (isAndroid && isVulkan);
            if (!apiEligible)
                return false; // unsupported platform/API: MultiPass (native no-starts)

            var rp = GraphicsSettings.currentRenderPipeline;
            var typeName = rp != null ? rp.GetType().FullName : null;
            bool isUrp  = typeName != null && typeName.Contains("Universal");
            bool isHdrp = typeName != null && typeName.Contains("HighDefinition");
            return isUrp || isHdrp; // BiRP (rp == null) → MultiPass
        }
    }
}
