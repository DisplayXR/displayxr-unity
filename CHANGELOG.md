# Changelog

All notable changes to the DisplayXR Unity plugin will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Changed
- **Rig gizmos: one white frustum instead of one per eye.** `DisplayXRCamera` and `DisplayXRDisplay` drew a thin magenta frustum for every view, which was hard to read. They now draw a single volume around all views' frustums, with smooth 2 px lines that fade where scene geometry covers them. The convergence plane / virtual display outline and the comfort volume use the same line style. The eye glyphs still mark each view.

### Fixed
- **No proper 2D fallback when another vendor's OpenXR runtime is active (#529).** The XR loader declined only when no runtime was installed, so with, for example, Meta's runtime active it reported success, the session failed later, and a `DisplayXRDisplay` camera stayed on its virtual display plane, inside the content. The loader now loads the active runtime's library, looks for `XR_DXR_display_info`, and declines with a log line that names the runtime when the extension is missing or the runtime refuses the loader handshake. The app then runs in 2D like on a machine without a runtime, and a transparent app's window is shown again at once. If the check cannot run, nothing changes. The provider now accepts any OpenXR 1.1.x runtime in the handshake: it allowed 1.1.0 at most, which Meta's runtime refuses. New native export `dxr_prov_probe_runtime`; with an older native binary the loader goes on as before. Android is unchanged.

## [2.41.0] - 2026-12-14

### Changed
- **The runtime now sees the app's own name (#525).** The provider sent the fixed name `DisplayXR Unity Provider` as `applicationName` to `xrCreateInstance`, so every Unity app reached the runtime under the same name. It now sends `Application.productName`, cut to 127 bytes on a UTF-8 character boundary, and the fixed name only when the product name is empty. The runtime groups an app's connections, titles a workspace tile whose window has no title, and names an app-share source by this name. The Unreal plug-in sends its project name the same way since v0.13.1. New native export `dxr_prov_set_app_name`; with an older native binary the loader keeps the fixed name.

### Fixed
- **Editor on D3D12: the last "Back buffer can only be retrieved on the gfx worker thread!" errors (#507).** Since 2.40.2 the native mirror blit looks the Game view's render target up once per new target, which left one error at each Play start, each Game view resize and each dock / undock (which restarts the provider): Unity calls the blit on a thread that is neither the main nor the render thread, and `TextureFromRenderBuffer` logs the error from there. In the editor on D3D12, the new `DisplayXRMirrorPrewarm` has Unity's render thread look the target up first, only at those moments, and from there the same call logs nothing. The blit takes that resource when its render buffer and size match its own and Unity still holds it, and otherwise looks the target up itself as before (one error, as in 2.40.4). Players, other graphics APIs and the D3D11 blit are unchanged. `DISPLAYXR_PROV_MIRROR_PREWARM=0` turns it off. New native export `dxr_prov_get_mirror_prewarm_event_func`; with an older native binary nothing changes.

## [2.40.4] - 2026-12-11

### Fixed
- **Camera rig gizmo: eye spacing on a non-uniformly scaled rig, and after a session against an older runtime (#522).** The eye glyphs were placed with `TransformPoint`, which scales each axis by its own scale, so a rig scaled (1, 2, 1) drew a 63 mm baseline as 31.5 mm. They now use the rig's position and rotation and the scale the driver folds (`lossyScale.y`), as the display-centric glyphs do; uniform scales draw as before. The `XR_DXR_view_rig` version a session reported is now cleared when the provider stops, so after a session against a spec 1 or 2 runtime the gizmo previews Scale Depth With Convergence again, also in Edit Mode with domain reload off.
- **Leaving 3D could put a transparent app's window off every monitor (#520).** When the transparent overlay turns off, Unity's window moves to the overlay's last rect, and nothing kept that rect on a monitor: an app can place the overlay at a position saved under another monitor layout, and a monitor can be unplugged while the app runs. Since a lost session now goes on in 2D, the app kept running with nothing on screen. The rect is now moved inside the work area of the nearest monitor, keeping its size, when less than 100x100 px of it is on that work area.
- **A lost session now falls back to 2D instead of quitting the app.** Session state `LOSS_PENDING` was handled as a request to exit (`Application.Quit()`), the instance-loss event was ignored, and `XR_ERROR_SESSION_LOST` / `XR_ERROR_INSTANCE_LOST` from `xrWaitFrame`, `xrBeginFrame` or `xrEndFrame` only failed the frame, so the provider went on calling into a dead session. Any of these now stops the provider's use of the session, and the plug-in stops the display subsystem: the session and the instance are destroyed, the weave window closes, and Unity renders the app in 2D in its own window. The provider also stops reading the runtime's events at the loss, so the ones queued behind it make no more calls on the lost session. The URP foreground clip's globals (`_DXRForegroundFar`, `_DXRRearOffset`) are reset whenever DisplayXR stops, so the 2D view is not clipped at the last display plane. A Shell tile and an Android player still quit on a loss: a Shell tile's own window is hidden, and on Android the plug-in's full-screen surface would stay over Unity's 2D view, so neither would show anything. DisplayXR does not start again by itself when the runtime comes back. `dxr_prov_exit_requested` now returns 2 for a loss and 1 for `EXITING`; native binaries before this release return 1 for both.
- **Editor: the runtime's exit request left Play Mode running on a dead session.** `Application.Quit()` does nothing in the editor, so after `EXITING` the session was gone but the subsystem kept running. The editor now stops DisplayXR, as for a lost session, and Play Mode goes on in 2D. Players still quit.
- **A missing native plug-in threw `DllNotFoundException` from the XR loader and from the plug-in's components instead of falling back to 2D.** `DisplayXRDisplayLoader.Initialize` called `dxr_prov_set_single_pass` before anything checked that the native library loads, so a player without it (for example a Linux player from a git install of `main`, which has no Linux binary) failed XR initialization with an exception. The loader now checks first (also catching `EntryPointNotFoundException` and `BadImageFormatException`, for a wrong or much older library) and declines with a warning, and Unity renders normally into its own window. Components and `DisplayXRProvider` members that call the native library without a running session, at startup or every frame, still threw, some of them every frame. They now use the same check, made once per run, and behave as when XR is not running: `DisplayXRProvider.IsRunning` is false, `RequestTransparentBackground`, the zone setters (`SetZoneRect`, `SetZone`, `SetZoneCount`, `SetZoneFeather`, `ClearZone`) and `DisplayXRTransparentOverlay.RequestTransparentSession` / `RequestFullscreenOverlay` do nothing, `RefreshModes` leaves `Modes` empty, and `DisplayXRTransparentOverlay.ConsumeWheelDelta()` returns 0. The transparent overlay's Linux pointer path and its cleanup, `DisplayXRWindowSpaceUI`, `DisplayXRLocal2D` and `DisplayXRContentBounds` skip their native calls. The DefaultInputController sample notes the missing library once and uses plain Unity input; apps that copied the sample need the same change. App code that calls `DisplayXRNative` or `DisplayXRProviderNative` directly still throws without the library.
- **Display-centric rig: 2D fallback framing after a declined loader or a lost session.** A `DisplayXRDisplay` camera sits on its virtual display plane, so in 2D it moves back to frame the display (#256). It did that only at `Start`, and only on a machine with no runtime: after a lost or ended session, or when the loader declined with a runtime installed (for example a missing native plug-in), the 2D view rendered from the display plane. The rig now also moves back once when DisplayXR gives up for the run (`DisplayXRDisplayLoader.RunningIn2D`), and moves forward again once XR's session runs again in the same Play session (not when a restart fails to start a session). The editor's dock / undock restart does not move it.
- **Scale Depth With Convergence on a runtime older than `XR_DXR_view_rig` spec 3 (#516).** The eye scale is sent as `XrCameraRigDXR.metersToVirtual`, which is spec 3. An older runtime ignores it and keeps the physical eye spacing, but the auto-convergence comfort caps still multiplied their disparity scale by the eye scale, so they cut the stereo strength for nothing (about 83x at an inverse convergence of 0.02 on a display viewed from 0.6 m). The plug-in now reads the version the runtime advertises and leaves the eye scale out below spec 3, with a one-time warning when the option is on. The provider sends 1 there too, so the rig frame controllers are reported in matches what the runtime does.
- **Camera rig gizmo below an inverse convergence of 0.001 (#516).** The gizmo treated that range as parallel and drew the eyes and the comfort volume with an eye scale of 1, while the provider already scales the eyes there (about 300 at 0.0005 for a 0.6 m viewing distance). Both now use the real convergence; only the preview plane is still drawn 2 units away. The eye glyphs on a rig whose scale is not 1 also sit where the runtime puts the eyes now; with Scale Depth With Convergence off they were drawn that scale times too far apart.
- **Atlas capture: a path prefix over 255 bytes of UTF-8 is refused instead of cut (#518).** The runtime takes the prefix in a 256-byte field, so the native copy cut a longer one, possibly inside a multi-byte character (a CJK character is 3 bytes), and the capture went to another path while `CaptureAtlas` returned true. `DisplayXRProvider.CaptureAtlas` now returns false with a warning, `DisplayXRScreenshot` reports that the output path is too long, and `DisplayXRProviderNative.AtlasCapturePathMaxBytes` gives the limit.

## [2.40.3] - 2026-12-11

### Fixed
- **Register with DisplayXR no longer replaces another app's registration.** The registered manifest's file name in `%LOCALAPPDATA%\DisplayXR\apps\` comes from the app name only, and every build with **Register with DisplayXR** on overwrote a manifest of that name, and its icons, wherever its `exe_path` pointed: another app with the same name, the same app installed elsewhere (the DisplayXR Shell's "Browse for app" writes to the same folder), or a build in another folder. The build now refreshes the registration when it points at the exe being built (paths compared without case on Windows and macOS only), and replaces it, with a log line, when it is stale (the exe it names no longer exists, or the file cannot be read). When it points at another exe, or macOS `.app`, that exists, the build leaves it unchanged and logs a warning that says which exe it registers and how to replace it. Registration stays off by default.
- **Log Eye Tracking printed nothing.** The `logEyeTracking` toggle on `DisplayXRCamera` / `DisplayXRDisplay` has not been read since the provider-only release (2.0.0), so the `[DisplayXR] Eyes: ...` line the README and quick-start guide show never appeared. The active rig now logs it again while the provider runs: the eye positions the provider renders with (Unity world space, `DisplayXRProvider.TryGetViewerEyes`) and whether a face is tracked, twice a second rather than every frame. When both eyes are at one point (IPD factor 0, no tracked viewer, or no views located yet), the line gives that point as `L=R=(x, y, z)` and says so.
- **Samples: CS0618 warnings on Unity 6.4.** The sample setup scripts (Basic Scene, Display Scene, Minimal Transparent, Transparent Avatar, URP Basic Scene) called `FindObjectsByType<T>(FindObjectsSortMode)`, which Unity 6.4 deprecates. They use the overload without a sort mode on 6.4 and later, and keep the old call on older editors, where it is the only one.
- **Docs: Scale Depth With Convergence is in the README.** The camera-centric tunables table and the Stereo Tunables Reference describe the 2.40 option.

### Changed
- **Target GPU: the settings and the build log say the GPU preference applies to the build machine only.** The manifest settings inspector now shows Target GPU under Distribution (before, it was not drawn and could be set only from the Debug inspector), with a note under it; Project Settings > XR Plug-in Management > OpenXR > DisplayXR shows the same note under Target GPU, and the tooltip and the build log say it too. The per-exe `HKCU\Software\Microsoft\DirectX\UserGpuPreferences` entry is written on the machine that builds and does not travel with the build. On another PC an installer must write the same entry for the installed exe, or Windows picks Unity's GPU there; the plug-in still points the runtime at the GPU Unity is on, so the two do not diverge.
- **CI: the Android job retries and caches its downloads.** `native~/build-android.sh` retries the OpenXR loader download from Maven Central and the queue-lock layer download with backoff (Maven Central answers CI runners with HTTP 429 at times), and the workflow caches both files, keyed on the script that pins their versions.

## [2.40.2] - 2026-12-11

### Fixed
- **Editor on D3D12: "Back buffer can only be retrieved on the gfx worker thread!" filled the Console (#507).** In a docked Game view the native mirror blit looked up the Game view's render target with `TextureFromRenderBuffer` on every call. Unity calls that blit on a thread that is neither the main nor the render thread, and logs this error for each lookup from there: 100 to 200 a second while playing. The picture was right. The target is now looked up once and reused while the Game view keeps its size and Unity still holds it, so the error appears once when Play starts and once per Game view resize. `DISPLAYXR_PROV_MIRROR_RT_CACHE=0` restores a lookup on every call.

## [2.40.1] - 2026-12-11

### Fixed
- **Auto-convergence comfort caps ignored Scale Depth With Convergence.** `DisplayXRAutoConvergence` sized its caps for the physical eye spacing, but with `DisplayXRCamera.scaleDepthWithConvergence` on (the default since 2.40) the eye separation grows with the convergence distance, so at a far convergence the real disparity was many times what the caps allowed (about 80x at 50 m on a display viewed from 0.6 m). The disparity model now multiplies its scale by the eye scale the provider sends, at the convergence delivered each frame, so the caps hold with the option on, and the one-time "comfort caps are approximate" warning is gone. The rig gizmo's comfort volume, which already applied the eye scale, used the wrong units for it on a rig whose scale is not 1; it now matches the provider.
- **Scale Depth With Convergence: eye separation capped, no jump near infinite convergence.** The eye scale `1 / (invConvergenceDistance × N)` had no upper bound: 1 km of convergence put the eyes about 100 m apart, and just short of infinity about 1 km apart, before it dropped back to the physical spacing in one step (at an inverse convergence of 1e-4). Auto-convergence starting from a parallel rig swept through those values for a few frames. The scale is now capped at 1000, reached at a convergence of 1000 × N (600 m for a 0.6 m viewing distance), and eases linearly back to 1 at infinite convergence, with no step. Nearer convergences are unchanged.
- **3D zones: an extra zone could use a destroyed swapchain after a session restart.** When an app called `DisplayXRProvider.SetZone` for an extra zone (index 1 or more) while a session was running, the plug-in kept the zone's swapchain and GPU textures along with its rect for the next session. After a restart (Game view dock / undock, Stop / Play in the editor) the new session reused the destroyed swapchain and released textures instead of creating its own, and could release them a second time. Only the zone's id and rect are kept now. The Unity textures that wrap each zone are also dropped when the session stops, so the next session's zone textures are wrapped fresh; before, a restarted session kept drawing each extra zone into the old ones.
- **Foreground Only Clip was missing from the rig inspectors.** `DisplayXRCamera.foregroundOnlyClip` and `DisplayXRDisplay.foregroundOnlyClip` were serialized fields, but the custom inspectors for both rigs did not draw them, so the option the docs and Project Validation tell transparent-overlay apps to tick could only be set from code or the Debug inspector. Both inspectors now show **Foreground Only Clip** in the Rendering section. The section titles Stereo Tunables, Convergence and Rendering were also drawn twice (once by the inspector, once by the fields' `[Header]` attributes); each now appears once, and Rendering sits above Foreground Only Clip in the default inspector too.
- **Linux transparent overlay kept its click-through mask after it was disabled.** `OnDisable` released the hit-mask render targets, materials, command buffer, pending readback and native input mask on Windows only. On Linux they stayed allocated, and the window kept its last click-through shape, after the overlay was disabled or destroyed. Linux now releases them the same way, which also hands the whole window its input back, and ends a right-drag that was still in progress.
- **Atlas capture to a path with non-ASCII characters.** `dxr_prov_capture_atlas` passed its path prefix in the ANSI code page; the runtime reads it as UTF-8, as it does every OpenXR string, so a folder with non-ASCII characters in its name was mangled and the capture did not land in that folder. The prefix is now sent as UTF-8. Rendering-mode names are now read as UTF-8 too. Needs runtime v2.70.9 or newer, the first that opens a UTF-8 capture path (DisplayXR/displayxr-runtime#2695): on an older runtime a non-ASCII path that fits the Windows code page, which used to work, is now mangled.

## [2.40.0] - 2026-12-09

### Added
- **Gizmos: keep the rig frustum visible when the rig is not selected.** New menu toggle **DisplayXR > Gizmos > Always Show Rig Gizmos** (editor preference, off by default): in Edit Mode every `DisplayXRCamera` / `DisplayXRDisplay` draws its frustum and convergence gizmo whether or not it is selected. An unselected rig draws its plane as an outline only, so clicking scene content at or behind the plane selects that content, not the rig; the filled plane appears once the rig is selected. With a DisplayXR session alive (Play Mode or the editor preview) nothing changes: the active rig draws and the others do not.
- **Camera-centric rig: depth can stay constant as the convergence distance changes (#496).** New `DisplayXRCamera.scaleDepthWithConvergence` ("Scale Depth With Convergence" in the inspector). The camera rig's depth gain is `metersToVirtual × invConvergenceDistance × N` (`XR_DXR_view_rig` §3, N = the display's nominal viewing distance), and the plugin always sent `metersToVirtual = 1`. When on, the provider sends `XrCameraRigDXR.metersToVirtual = 1 / (invConvergenceDistance × N)`, so depth and head-motion parallax match the physical display at any convergence distance, as in the Unreal plugin (displayxr-unreal#91). The nominal eye then also sits `metersToVirtual ×` its height above the camera, so a far convergence looks down slightly, at the true viewing angle. When off, the eyes keep their physical ~63 mm spacing, as before, and depth fades as the convergence plane moves away (a large model viewed from far back looked flat). **On by default, including scenes saved before this release:** a rig with a far convergence distance shows noticeably more depth after updating. Turn the option off to keep the old look. No effect at infinite convergence. The rig gizmo's eyes and comfort volume follow the same scale. `DisplayXRAutoConvergence` still assumes a fixed eye separation, so with the option on (the default) its comfort caps are approximate and it logs a one-time warning. Needs this release's native binaries: with an older binary the option has no effect and logs a warning.

### Fixed
- **Camera-centric foreground clip measured from the camera, not the eye.** The per-eye clip at the convergence plane was placed `1 / invConvergenceDistance` from each eye, ignoring how far the tracked eye sits in front of or behind the camera. It is now measured from the eye. The difference was a few centimetres before; with depth scaling on it grows with the eye scale.
- **Red "d3d12: ID3D12Device is not created yet." console error on every Play in a D3D11 project.** To steer the runtime to the same GPU as Unity (Target GPU: Auto), the plug-in asked Unity for its D3D12 device before trying D3D11, without checking which API was running. On a D3D11 editor, which is the Windows default on Unity 6.0, Unity answered with that error from `DisplayXRGpuPreference.Apply`. It was harmless, and the D3D11 fallback found the adapter, but it looked like a failure. The plug-in now asks only for the device of the active graphics API.

## [2.39.0] - 2026-12-07

### Added
- **Camera-centric rig: drag the convergence plane in the Scene view.** With a `DisplayXRCamera` selected, an arrow handle sits at the centre of the convergence (zero-parallax) plane; drag it along the camera's forward axis to set the convergence distance. It writes the same serialized `invConvergenceDistance` as the inspector, with undo and prefab overrides, and works in Edit and Play Mode (in Play Mode with `DisplayXRAutoConvergence`, a drag becomes the new authored value, as an inspector edit does). The drag stops at 0.1 (the slider's limit) instead of flipping to parallel. A parallel rig shows the handle on its 2 m preview plane; dragging it sets a finite distance, and typing "infinity" in the inspector returns to parallel.

### Fixed
- **DefaultInputController sample: the keyboard stayed dead for the whole run when the app lost focus while it was loading (DisplayXR/displayxr-runtime#2800).** With Run In Background on, the Input System's default `ResetAndDisableNonBackgroundDevices` disables the devices that cannot run in the background, the keyboard among them, when the app loses focus, for example when the user clicks another window in the first seconds or another window pops up. `Start()` then switches to `IgnoreFocus`, and under `IgnoreFocus` the Input System never re-enables them when focus comes back (`InputManager.OnFocusChanged` returns before its re-enable step). `Start()` now re-enables a disabled keyboard, mouse or touchscreen right after the switch. Apps that copied the sample need the same change.

### Changed
- **DisplayXR v3 brand artwork (#490).** The boot splash mark (`displayxr_white.png`) and the "for Unity" line (`for_unity.png`) use the v3 artwork, and the `DisplayXRCamera` / `DisplayXRDisplay` components show new v3 editor icons (light and dark skin, 1x and 2x).

## [2.38.2] - 2026-11-23

### Fixed
- **Linux: `DisplayXRTransparentOverlay.ConsumeWheelDelta()` always returned 0, so wheel zoom did nothing in transparent-overlay apps (#487).** The method had a Windows branch (native poll) and a macOS branch (`Mouse.current.scroll`), and every other player returned 0. On Linux Unity's window takes the real pointer events (#332), so the overlay now accumulates `Mouse.current.scroll` in `LateUpdate` as the macOS path does (`Input.mouseScrollDelta` without the Input System) and returns it in Win32 units, 120 per notch. The Input System's default reports about 1 per notch and `KeepPlatformSpecificInputRange` can report about 120, so the value is scaled by magnitude, as the DefaultInputController sample does.

## [2.38.1] - 2026-11-21

### Added
- **Editor Game view: the on-screen calibration marker is drawn on every Windows editor path (#485).** The measurement of where the docked Game view image sits on screen (#459) drew its marker in the D3D12 native mirror blit only, so only URP + D3D12 was measured. The D3D11 native mirror blit (URP + D3D11) now draws the same marker. On the Built-in pipeline, where Unity does its own mirror blit (D3D11 and D3D12), the woven image is drawn with the marker into a plug-in-owned texture that Unity is handed as the mirror source for the marker frames only; nothing is drawn, copied or handed out while no marker is requested. The `GameView calibration:` log line now names the path that drew the marker, and a marker that is drawn but not found on screen counts as unavailable, so the predicted whole-pixel Game view size is no longer kept waiting. Opt out with `DISPLAYXR_PROV_GV_CALIB_STAMP=0`.

### Fixed
- **Editor Game view: 1 px vertical position error at 125 / 175 / 225 % display scale (#485).** The first row of the whole-pixel Game view is now its top edge rounded half up, the same rule as for columns. Only an edge on a quarter pixel changes; 100 / 150 / 200 / 250 % are unaffected.

### Verified
- **The D3D11 Linear-project mirror colour decode added in 2.38.0 has since been hardware-verified:** a flat grey of 128 reads 128 in the docked Game view.

## [2.38.0] - 2026-11-20

### Added
- **Native log diagnostics for the editor Game-view mirror (#459, #480, #483).** The native log now says which mirror blit is used for the active graphics API and why one is not offered, why the blit did not draw on a given frame, which colour decode was chosen for the mirror target (`mirror colour:` lines), and how the GPU was classified.
- **Editor Game view: a D3D11 native mirror blit (#483).** The docked Game view on URP + D3D11 now shows the woven image through a native blit on D3D11, as it already did on D3D12. It draws no calibration marker, so the image position on D3D11 is the computed one. Opt out with `DISPLAYXR_PROV_NATIVE_MIRROR_D3D11=0`. Seen on hardware in a Gamma project; the Linear-project colour decode on D3D11 is not yet hardware-verified.

### Fixed
- **Editor crash entering Play on URP + D3D11 with a docked Game view (#483).** The native mirror blit was offered whatever the graphics API and ran the D3D12 path on a D3D11 device. The blit is now chosen from the active renderer, and a renderer without one is never offered it.
- **Editor: the docked Game view was washed out in Linear colour-space projects (#480).** The woven mirror image was encoded twice; it is now decoded once, by the view it is sampled through or in the blit's shader.
- **Editor Game view: image position without a measurement (#459).** The computed position now accounts for the left dock border and for size rounding, and a whole-pixel Game view size is selected automatically where the image cannot be measured on screen, for example on the Built-in pipeline. The native mirror blit also runs on the older D3D12 graphics interface.

### Changed
- **Editor Game view: the on-screen calibration marker is much quieter (#459).** It is drawn as two thin strips (one horizontal, one vertical) instead of over the whole image, starts reading with the first marker frame instead of after a fixed wait, waits for the mouse buttons to be released after a layout change, and remembers measured layouts for the editor session, so a later Play in the same layout shows no marker at all. Switches: `DISPLAYXR_PROV_GV_CALIB_FULL=1` (whole-image marker, every time), `DISPLAYXR_PROV_GV_CALIB_CACHE=0`, `DISPLAYXR_PROV_GV_CALIB_DELAY_MS`.
- **Docs: the texture target binding is honoured on D3D12 from runtime v2.69.0; runtime v2.69.1 is the recommended version (#471).**

## [2.37.0] - 2026-11-19

### Added
- **Controllers and styluses from any DisplayXR input provider, as Unity `InputDevice`s.** The display provider owns the OpenXR session, so until now no Unity app could see a provider's controllers. A new `IUnityXRInput` provider, `"DisplayXR Input"`, rides the display loader: the native side creates one action set on the session, suggests bindings for `/interaction_profiles/khr/simple_controller` and — only when the runtime advertises `XR_LOGITECH_mx_ink_stylus_interaction`, which it then enables — `/interaction_profiles/logitech/mx_ink_stylus_logitech`, attaches it, and syncs it every frame on the main thread. Each hand the runtime binds becomes a device named `DisplayXR Stylus` or `DisplayXR Controller` with standard usages (`devicePosition`/`deviceRotation`, `trigger` = tip force, `grip` = middle cluster force, `primaryButton` / `secondaryButton` = front / back cluster) plus `PointerPosition`/`Rotation` (aim), `TipPosition`/`Rotation`, `TipPressure`, `MiddlePressure`, `PrimaryDoubleTap`, `SecondaryDoubleTap` and `Docked` (`DisplayXRStylusUsages`). `SendHapticImpulse` drives `xrApplyHapticFeedback`. Poses are relative to the rig camera and otherwise as the runtime located them in the rig frame of the views — a glass-registered stylus lands on the pixel it touches; `DisplayXRInput.ApplyRigGain` / `DISPLAYXR_INPUT_RIG_GAIN=1` opts into the hand-joint gain for metric display-relative devices; `DisplayXRInput.TryGetWorldPose` composes them with the rig camera. Input System layouts `DisplayXRStylus` / `DisplayXRController` type the generated devices. New sample **Stylus Input** (pressure-sensitive strokes, haptics). Opt out with `DisplayXRInput.Enabled = false` or `DISPLAYXR_INPUT=0`, which leaves the session exactly as before. Vendored `IUnityXRInput.h` (Unity XR SDK). See `docs~/architecture/controller-input.md`.
- **Stereo-correct picking: `DisplayXRPicking` (#460).** `Camera.ScreenPointToRay` uses the camera's symmetric projection, so a click misses under an off-axis stereo frustum. The new public API maps a screen point to a ray / world point through the per-eye view and projection the provider publishes (cyclopean or per-eye; whole screen, a 3D zone rect, logical pixels); the transparent overlay's hit-testing shares it. New **Pointer Events** sample. See `docs~/architecture/stereo-picking.md`.
- **Auto-convergence for the camera-centric rig: `DisplayXRAutoConvergence` (#461).** Drives `DisplayXRCamera.invConvergenceDistance` (optionally `ipdFactor`) each frame from scene depth, rays or a target (`Auto` uses depth where the pipeline has it, else rays; a depth pre-pass is never forced on BiRP forward), with comfort caps and a damped follower; authored values are restored on disable. Convergence can now be authored in metres, and the rig draws a comfort-volume gizmo.
- **Project Validation window and rig creation menu (#462).** `DisplayXR > Project Validation` checks the project against what the package requires for the active build target (loader, graphics API, native binary, Android / Linux settings, runtime installed, input handling, package versions, URP alpha and foreground-clip wiring). Every rule has an explanation, an explicit Fix where a safe one exists, and an Ignore toggle (`ProjectSettings/DisplayXRProjectValidation.json`); nothing changes without a click. The build logs open errors as warnings and never fails. New menu items create a display-centric or camera-centric rig.
- **Stereo media: `DisplayXRStereoMedia` (#463).** Shows a side-by-side / top-bottom (or swapped, or mono) texture or `VideoPlayer` so each eye sees its half, as a quad on the zero-parallax plane or full screen, with Fit / Fill / Stretch and a depth shift. One shader for BiRP, URP and HDRP. New **Stereo Media** sample. See `docs~/architecture/stereo-media.md`.
- **Editor Game view: 1:1 diagnostic and main-view targeting (#459).** In the docked texture mode a `GameView 1:1:` log line reports whether Unity draws the woven texture texel for pixel on each axis, with one warning per kind when it does not. The glue now binds to the main Play Mode view when it is a hosted Game view.
- **Editor Game view: the image position is measured on screen (#459).** Windows editor, docked texture mode, D3D12: once the layout has settled, a short position-coded marker is drawn through the mirror blit and read back from the screen, and the weave is anchored to the pixel that shows texel (0,0); the computed position remains the fallback. It re-measures on a layout, size, monitor or scale change and after dock / undock. A whole-pixel Game view size is selected automatically when a measurement finds the image is not 1:1 at a fractional display scale, and restored on leaving Play. `DISPLAYXR_PROV_GV_WHOLEPIXEL=1` forces it, `=0` opts out; `DISPLAYXR_PROV_GV_CALIBRATE=0` turns the measurement off. `DisplayXRProviderDriver.TryGetGameViewImageRect` exposes the image rect.
- **Editor texture mode: the runtime's texture target binding (`XR_DXR_win32_window_binding` spec 9, #471).** In the docked texture mode the provider tells the runtime where the woven texture is drawn (the binding at session create, the rect every frame, measured when the on-screen calibration has one), so the weave phase no longer depends on a hidden anchor window. **Optional throughout:** it needs a runtime that advertises spec 9 and reports texture-target support, and a display plug-in that honours it on D3D12; anywhere else, and in every built player, the anchor window is used exactly as before. Off with `DISPLAYXR_PROV_TEXTURE_TARGET=0`. The plug-in's minimum required spec version is unchanged.

### Fixed
- **Tarball installs failed with "package.json cannot be found" (#452).** The release `.tgz` (v2.35.0, v2.36.0) had the wrong top folder; it is now the npm layout (`package/`), and the release job checks for it. The `vX.Y.Z` tag is also moved onto the signed commit, so a `#vX.Y.Z` git install gets the signed Windows DLL.
- **3D zones: hiding one zone could drop the silhouette and click-through rect of a later one (#449).** `dxr_prov_get_zone_count` now returns a slot bound rather than a compacted count.
- **Android: a surface destroyed during session create could hand the runtime a freed window (#450).** The surface binding now holds its own window reference until `xrCreateSession` returns.
- **Transparent overlay: hit-mask readback after a disable / enable (#451).** A stale readback could use the wrong mask size or clear the pending flag of a newer request; each callback now carries its own size and a generation.
- **Windows: a click-through region that failed to build never recovered until the mask changed (#451).**
- **A second session in the same process started with the present cap already armed (#451).** The cap arm and frame-in-flight state are now reset when the session stops (Play / Stop / Play, session restart).
- **Editor: `DISPLAYXR_PROV_GV_WHOLEPIXEL=1` turned itself off on first use (#470).**
- **Editor: a zoomed Game view was stretched or went black in the docked texture mode (#459).** The row fit is applied only at zoom 1; a zoomed view now degrades visibly instead.
- **`package.json` license field now matches the LICENSE file, Apache-2.0 (#458).**

### Changed
- **Less per-frame work (#451):** the overlay caches each clickable renderer's `MeshFilter` and the driver caches the active camera's rig components.
- **Docs and inspector help text agree with the package (#458, #451):** no more references to the removed preview window or OpenXR hook; README gains render-path, runtime-compatibility and troubleshooting tables; the package description is current.
- Removed the dead `displayxr_get_backing_scale_factor` extern (#451); it had no native definition.

## [2.36.0] - 2026-11-11

### Fixed
- **Hands: under a camera-centric rig a hand at the glass showed behind zero parallax and about 3x too small.** The camera rig anchored the glass at the nominal viewer distance (about 0.6 m) in front of the camera at metric scale. In a scene converging at 0.5 m with a ~0.58 m virtual screen, that put a hand in front of the glass 6–10 cm behind the screen plane. The glass now sits on the camera's convergence plane (`1 / invConvergenceDistance` in front of it, zero parallax), and joints are scaled by the camera's virtual screen height there over the canvas height. A display rig has always behaved this way, and the runtime now does the same for chained camera rigs (`XR_DXR_view_rig` spec 5). The C# fallback `DisplayXRHandRigMath.CameraRig` gains an overload taking `invConvergenceDistance` and `tan(vFOV/2)`. The 3-argument form is the infinite-convergence mapping, which is unchanged. Unit-tested in `Tests~/HandRigMath` against the runtime rule. On a spec-4 runtime (v2.47.1–v2.59.x), chained camera-rig joints keep the old placement until the runtime is updated.
- **Hands: a camera-centric rig put every joint behind its camera; joints ignored an off-centre canvas (#439).** On `DisplayXRCamera` (the *Basic Scene* sample) a hand 10 cm in front of the glass came back at z = -0.298 relative to the rig camera, so the Ghost Hand was never visible though tracking and pinch worked. The camera rig's camera is the nominal viewer, not the display plane, and the plug-in scaled the joints by the convergence-plane framing with no viewer offset. Joints now map exactly as an eye at that point would — the runtime's rule for rig-scoped hand joints (`XR_DXR_view_rig` spec 4): minus the canvas centre, then display rig × `perspectiveFactor · virtualDisplayHeight / canvas height`, camera rig `z − nominalViewerZ` unscaled (the panel, and a hand in front of it, sit about half a metre in front of the camera). On a runtime advertising `XR_DXR_view_rig` ≥ 4 (v2.47.1+) the provider chains the view locate's rig (identity pose) on `xrLocateHandJointsEXT` and the runtime returns rig-frame joints — the only path that is right for a window off the panel centre, since runtime v2.56 places an unchained display-plane hand source at the rig's image of the display centre. Older runtimes get the same table in C# (`DisplayXRHandRigMath`, unit-tested in CI against the shared core's eye mapping). New: `DisplayXRHandTracking.ResolveMapping` / `CurrentMapping` / `JointsInRigFrame`, native export `DisplayXR_HandTracking_IsRigFrame`; `ResolvePoseScale` / `PoseScaleOverride` keep their meaning.
- **Ghost Hand sample: the model was about 2x too big for its joints (#440).** A hand source that maps physical motion with a gain below 1 (a relative mapping into the display volume, about 0.48 m/m by default) makes the joints about half life-size, while the sample drove only the rotations of a real-size model. `DisplayXRGhostHand` now sizes the model from the tracked hand (wrist → middle-proximal against the model's own wrist → middle-knuckle bone), smoothed over `sizeSmoothingSeconds`; `matchTrackedHandSize = false` restores the old real-size behaviour. The joint-sphere fallback is unchanged.
- **main's committed Windows DLL predated hand tracking (#441).** It had no `DisplayXR_HandTracking_*` exports, so a from-main Windows build never started hand tracking (releases were fine: CI builds the shipped DLL). Refreshed from this change's CI build.
- **`package.json` now declares `com.unity.ugui` (#442).** `DisplayXRLocal2D` and `DisplayXRTextIme` use it; a bare project without uGUI failed to compile the package. `1.0.0` is Unity 2022.3's version; Unity 6's 2.0.0 satisfies it.
- **Native log: the session-created hand-tracking line no longer reads `app requested=0` (#445).** It now says whether trackers are created now or on XR Hands `Start`, logs which frame the joints come back in (rig frame / display-plane metres) once per session, and the first-seen wrist line names its units.

- **Hands: a camera-centric scene still placed the joints behind its camera (#446 follow-up, #439).** On the partner's rerun of a `DisplayXRCamera` scene the wrist came back at z = -0.146 relative to the camera, and the runtime logged `rig-scoped hand joints (display rig)`. The hand locate rebuilt its rig descriptor from the provider's live tunables, which are zeroed at every session start and not pushed by the C# driver while the boot splash is up — so for those seconds both the views and the hands used the provider's default *display* rig, and display-frame joints read as camera-relative sit behind the camera. The hand locate now chains a snapshot of exactly the rig the latest primary view locate used; a new export `DisplayXR_HandTracking_RigKind` (`DisplayXRHandTracking.JointRig`) says which rig that was, and the subsystem reports the hand untracked while it does not match the scene's rig (`DisplayXRHandRigMath.JointRigFitsScene`, unit-tested). The native `joints in the RIG frame (... chained ...)` line now prints on every change of the chained rig as well as once per session: it keyed on rig frame yes/no, so the default → app rig switch a few seconds into Play went unlogged and the only line said `display rig`.

## [2.35.0] - 2026-11-02

### Added
- **Hand tracking — an XR Hands subsystem over the runtime's `XR_EXT_hand_tracking`.** The DisplayXR runtime serves 26-joint hands from its input-provider plug-ins (the Ultraleap provider; runtime ADR-034, #825 Tier 2), and the plugin now surfaces them through Unity's standard `com.unity.xr.hands` API as a `DisplayXRHandSubsystem`, so `XRHandTrackingEvents`, `XRHandSkeletonDriver`, `XRHandMeshController` and every other XR Hands consumer work unchanged. Native: the provider enables the extension when the runtime advertises it, reads `XrSystemHandTrackingPropertiesEXT.supportsHandTracking`, creates the left/right `XrHandTrackerEXT` lazily next to the session, and locates the joints in the views' LOCAL space at the views' predicted display time (`DisplayXR_HandTracking_IsSupported/_Start/_Stop/_Locate`, one mutex ordering the main-thread locate against the graphics-thread session teardown). C#: a new **package-gated assembly** `Runtime/Hands/` (`com.displayxr.unity.hands`, version-defined on `com.unity.xr.hands >= 1.3.0` like the URP sub-assembly, so projects without XR Hands compile exactly as before) registers the `XRHandSubsystemDescriptor`, converts OpenXR's joint order (palm, wrist, …) to `XRHandJointID`, OpenXR's right-handed frame to Unity's (the eye-pose mirror), and the location flags to `XRHandJointTrackingState`. It rides the display loader through the new `DisplayXRCompanionSubsystems` hooks (created / started / stopped / destroyed with the display subsystem, restart-safe across the editor's dock/undock).
  - **Origin and scale.** Joint poses are relative to the **rig camera's transform** (the display plane) in the rig's world units: the runtime's metres are scaled by the active rig's virtual-display-height / physical-height ratio (`DisplayXRHandTracking.ResolvePoseScale`, `PoseScaleOverride` to pin it) so a fingertip on the glass meets the virtual display plane. Parent hand visuals under the rig camera.
  - **Sample "Hand Tracking (XR Hands)"** — `DisplayXRGhostHand` renders each tracked hand as a transparent **Ghost Hand**: Ultraleap's GenericHand model with its HDR fresnel rim and hairline outline (Apache-2.0; attributed in `THIRD-PARTY-NOTICES.md`, license text shipped). The model is driven through a by-name bone table plus the rotation offsets transcribed from Ultraleap's own `HandBinder` prefab, with the right hand as the mirrored left model — the binding their component does, without the component. Shaders for Built-in (CG) and URP (a hand-written HLSL port of the three passes: depth prime, outline, fresnel body); the URP shader + material ship as a separate add-on sample, **"Hand Tracking (URP Ghost Hand)"** (`Samples~/HandTrackingURP/`), because a sample import compiles every shader in it and the URP `#include`s are a red Console error in Built-in / HDRP projects — URP users import both (without the add-on: a warning naming it, then the spheres), and its `PackageRequirements` block demotes a mistaken non-URP import to one warning. HDRP falls back to `DisplayXRHandJointGizmos`, the joint-sphere + bone debug visual that stays available as a toggle. Status line; README covers the binding and the rig-camera origin rule.
  - **Opt-out:** `DisplayXRHandTracking.Enabled = false` before XR init, or `DISPLAYXR_HANDS=0`. Controller-style input (`IUnityXRInput`) is deliberately out of scope — tracked as a follow-up issue.

## [2.34.0] - 2026-10-29

### Changed
- **Linux native Wayland: the app's window opens on the 3D panel by default (#266).** mutter opens a new window on the monitor under the pointer. With a screen-casting tool's virtual "extend" display up and the pointer on it, a DisplayXR app opened there, out of the user's sight; with the pointer on the laptop, it opened on the laptop and stayed 2D. The plug-in now moves the window onto the panel once, at the session's second frame (or when the window is first shown, within 5 s), centred, with the size it opened with. No component is needed.
  - It stands down when someone placed the window first: the app (`displayxr_set_overlay_position`, e.g. a saved position it restores, or `DisplayXRTargetDisplay`), the side-step, or the user (a drag). An app's position after it still wins. A saved position off the panel is still treated as stale (#361).
  - It does nothing when the window opened on the panel, when the runtime did not confirm a panel (sim display, no 3D display), for a session that starts more than 20 s after launch, for a fullscreen window, or in the editor.
  - Off: `DisplayXRTargetDisplay.PlaceOnPanelAtStart = false` before the session's second frame, a `DisplayXRTargetDisplay` with **Move On Start** off, or `DISPLAYXR_PANEL_PLACEMENT=0` (`off`, `no`, `false`) for a run. The component turns it off from its `OnEnable`, so only when that runs before the session's second frame: on a GameObject that is inactive then, or in a scene loaded later, set `PlaceOnPanelAtStart = false` from a `[RuntimeInitializeOnLoadMethod]` instead (the tooltip and the API docs say so).
  - X11 / XWayland players, Windows and macOS are unchanged (`DisplayXRTargetDisplay` opts in there). Native: `dxr_prov_place_window_at_start`, `dxr_wl_place_player_at_start` (the Wayland library's ABI goes from 10 in v2.33.0 to 12 in this release, with the at-start move below); the decision is unit-tested (`dxr_wl_startup_action` in `native~/displayxr_linux_wayland_place.h`).

### Fixed
- **Windows transparent overlay: a left drag keeps following the mouse past the window's left or top edge (#437).** `DisplayXRTransparentOverlay` read any negative cursor coordinate as "no overlay", because `displayxr_get_overlay_pointer` wrote -1, -1 for that. A cursor left of or above the window has real negative coordinates, so there the injected `Mouse.current` state and `PointerPosition` froze and `PointerDelta` was zero: a drag-rotate stopped until the cursor came back. Past the right or bottom edge it kept working. `displayxr_get_overlay_pointer` now returns 1 when it read the cursor and 0 when there is no overlay window (it still writes -1, -1 then, and callers that ignore the return value compile and behave as before). The overlay injects and moves the pointer wherever the cursor is. Its hit test (hover, click, the click-through state) now runs only while the cursor is over the window on all four sides: before, a cursor past the right or bottom edge was still ray-cast, so a press released there could count as a click.
- **Windows transparent overlay: a left-button release outside the model no longer leaves the drag "pressed" (#434).** The overlay takes no capture on a left press, so a release over the desktop or another window went to that window, and the polled button state (`displayxr_get_overlay_pointer`) kept the button down: a drag-rotate followed the mouse until the next click on the model. A pressed left, right or middle button whose physical button is up, with no button message waiting for the overlay, now reads as released (swapped mouse buttons included). The same clears a release lost to Alt+Tab mid-press. Click-through is unchanged, and so are Linux and macOS.
- **Editor (Windows): a docked fixed-aspect Game view (e.g. 16:9 with grey bars) weaves with the right phase again (#420).** Since 2.33.0 the anchor sat 6-7 px below the render target (the dock's 2 pt bottom border was counted as toolbar, and #421 had removed the term that hid it), and thin top/bottom bars (up to 64 px) were taken as dock chrome (23 px off): inverted stereo on a 300 % panel. Docked anchors, Free Aspect included, now sit on the screen row that shows the render target's row 0, worked out from Unity's own placement rule. Before, they landed from 3 rows above to 3 rows below it, depending on the scale and the pane height: +2 rows on a 300 % main panel (crosstalk in the right view), -1 at 150 % for some widths. Thin left/right bars (up to 64 px) were also taken as dock chrome and centred in pixels, 1-2 px off Unity's placement in X; only the dock's 1 pt side borders count as chrome now, and at 250 % a left/right-barred RT is no longer fitted 2 px narrower than Unity draws it. Maximized and floating placements are unchanged.
- **Editor (Windows): a maximized fixed-aspect Game view is centred the way Unity places its RT (#420).** The glue centred in pixels ((3840-2823)/2 = 508 px) while Unity rounds the target rect to whole points (510 px): 2 px off on a 300 % panel since 2.16.0 (#263).
- **Linux native Wayland: a window moved onto the 3D panel at start no longer shrinks at every launch (#266, #361).** A move onto the panel (`DisplayXRTargetDisplay`, a saved position the app restores) kept the window's device size. A window that opened on a lower-scale monitor (a 133 % laptop, a casting tool's 100 % virtual display) so got a smaller logical size on a 200 % panel, which the player saved and opened with the next time: 600, 400, 267, 178 px wide over four launches in the harness. A placement made while the window is new (#361's restore window: the first 3 s the app runs with its window shown, see below; not moved by the user) now keeps the logical size the window opened with, as if it had opened there. A size the app asks for (`displayxr_resize_overlay`) is unaffected; X11, Windows and macOS are unchanged.
- **Linux native Wayland: the start-up placement keeps the window's size after a slow first frame too (#266, #361).** The size rule above applied only within 3 s of the window being shown, so when the session's second frame came later than that (a slow first frame, e.g. shader warm-up), the start-up placement moved the window with its device size and a window that opened on a lower-scale monitor shrank again for that run (harness: 600x480 -> 400x320 logical px with the second frame 4.5 s after the window was shown). The start-up placement now always keeps the logical size the window opened with: it only ever moves a window that neither the app nor the user has placed. `DisplayXRTargetDisplay`'s move at start follows the same rule (below). A saved position the app restores keeps #361's restore window (now counted in the app's running time, below), and a move the app asks for later keeps the device size, as on X11. The rule is unit-tested (`dxr_wl_keeps_opening_size`).
- **Linux native Wayland: an app that goes fullscreen before its window is first shown is no longer moved by the start-up placement (#266).** A window not shown yet at the session's second frame was decided at its first show, on the Wayland library's worker thread, from the GNOME extension's window report, which does not say whether the window is fullscreen; only the second frame itself was checked. That decision is now taken on the main thread: while the window is not shown, the provider driver asks again every frame, and before each ask it re-checks `Screen.fullScreenMode` and `PlaceOnPanelAtStart`, so a fullscreen switch, or an opt-out, made in the meantime keeps the window where it is (harness: an app that went fullscreen in the frame of the second-frame decision was moved onto the panel and, by the plug-in's size keep, set back to windowed; it now stays fullscreen where it opened). The library still decides as of the window's first report (the 5 s limit is unchanged); the decision comes at most one frame later. It needs no new native entry point (`dxr_prov_place_window_at_start` may be called again while it answers 3).
- **Linux native Wayland: a window moved onto the 3D panel at start is centred for the size it gets there, and a restored saved position near the panel's edge is judged at that size (#266, #361).** The size the window will have on the panel, which centring it there and the stale-saved-position check go by, was still predicted from its device size, while a move at start now keeps its logical size. A window that opened on a lower-scale monitor was so centred for a size it did not get (harness: 600x480 logical px placed at (2200,380) instead of (2100,300) on a 200 % panel at (1440,0) 1920x1080), and a saved position near the panel's edge could be judged on or off the panel at the wrong size. The prediction now follows the move: the logical size when the move keeps it, else the device size at the panel's scale, fitted into 95 % of the panel as the move itself does (`dxr_wl_size_after_move`, unit-tested). So the start-up placement, `DisplayXRTargetDisplay` and a stale saved position now put such a window at the panel's centre, not off it. A move is also sized for the monitor the window's centre lands on (where mutter puts it, and the rule the saved-position check uses), not the one under its top-left: a saved position honoured across the panel's edge (its top-left on the laptop, its centre on the panel) was sized for the laptop, then resized for the panel once there, which moved its centre back onto the laptop (`dxr_wl_output_for_window`, unit-tested).
- **Linux native Wayland: `DisplayXRTargetDisplay`'s move at start keeps the window's size after a slow first frame too (#266, #361).** Its move onto the panel once the session runs kept the logical size the window opened with only within 3 s of the window being shown, so after a slow first frame it kept the device size, and a window that opened on a lower-scale monitor shrank (harness: a 600x504 frame from the 133 % laptop became 400x344 on the 200 % panel, and the player saved 400x320). It now tells the native side that this is its move at start (`dxr_prov_move_window_to_display_at_start`), and every start-up move follows one rule: while neither the app nor the user has placed the window, it keeps the size the window opened with (`dxr_wl_is_start_move`, unit-tested). A move the app asks for later (`MoveNow`, `DisplayXRProvider.MoveWindowToDisplay`) is unchanged. The Wayland library and the main plug-in must match again (`DXR_WL_LIB_ABI` 12; v2.33.0 has 10); they always ship together.
- **Linux native Wayland, mutter's physical layout: a restored saved position across the 3D panel's edge no longer makes the window flap (#266, #361).** The monitor a move sizes the window for was picked at the window's current size, while the saved-position check judges a position at the size the window will have on the panel. They differ in the physical layout (stage px = device px: a window from a 100 % monitor is twice as wide on a 200 % panel). A position the check honoured as on the panel was sized for the laptop; partly on the panel, the window got the panel's scale (mutter gives a window across monitors the highest scale of the ones it is on), shrank off the panel, got the laptop's scale back and grew onto it again, every ~0.2 s for as long as it ran (harness: 600 <-> 300 px wide). The move is now sized by the same predicted size as the check, on every output, and of the outputs the window would be on, for the one with the highest scale (`dxr_wl_output_for_window`, unit-tested). The logical layout (Ubuntu's default) is unaffected in practice: there the predicted size is the size the window has.
- **Linux native Wayland, mutter's physical layout: a window moved onto a 200 % panel no longer comes out twice the size (#266, #361).** The plug-in reads the scale of the window's monitor from the GNOME extension, ahead of the fractional-scale protocol. The extension reports device px per stage px, which is the monitor's scale in the logical layout but 1 on every monitor in the physical layout. So a window that had just landed on the panel was taken to be at 100 %, the size it keeps in device px (1200x960 for a 600x480 window, since the size rule above keeps its logical size) was asked for as 1200x960 logical px, and the window ended at 2400x1920 device px when the panel's scale came (harness: in 7 of 12 start-up and stale-position runs on main). In the physical layout the window's scale is now the highest scale of the monitors it is on, which is what mutter gives it (`dxr_wl_window_scale120`, `dxr_wl_highest_scale_under`, unit-tested). The logical layout is unchanged.
- **Linux native Wayland: a saved position the app restores after a slow first frame counts as part of its start (#266, #361, #431).** #361's restore window closed 3 s after the window was first shown, on the clock. While it is open, a restored saved position off the panel is stale (centred on the panel instead), and a placement keeps the size the window opened with. After a slow first frame the app's own start came later than that: a saved position restored on its first frame skipped the stale check and the size rule, and, as the app having placed the window, it also made `DisplayXRTargetDisplay`'s move at start right after it keep the device size. Harness, 4.5 s slow first frame, 133 % laptop and 200 % panel: a stale position restored on the laptop and then `DisplayXRTargetDisplay` ended on the panel at 400x344 instead of 600x504; the stale position alone stayed on the laptop; a position on the panel shrank to 400x344. The window is now measured in the time the app has been running since the window was shown (a frame counts at most 250 ms, so a stall counts as one frame; at most 20 s on the clock), so those now keep 600x504 and the stale position is centred on the panel (`dxr_wl_restore_window_open`, `dxr_wl_running_after_frame`, unit-tested). An app that runs normally sees no difference.
- **Windows editor: the docked Game view's window follow no longer cuts a later subclass out of Unity's main window, or subclasses that window on top of itself (#428, #256).** The docked glue subclasses the pane's top-level Unity window for the lockstep follow (#740), and Play stop put back the proc it had replaced without checking that ours was still the outermost one. When another subclass came after ours (the SR weaver's, which anchors to that same window and was measured still installed long after the session), that cut it out of the chain; when it later put back its own previous proc (ours), ours had nothing left to forward to, so Unity's own proc no longer saw the window's messages, and the next Play subclassed the window again on top of ours, which made ours its own previous proc: endless recursion on the first message. Now, as the #256 overlay teardown does, the proc is put back only while ours is the outermost one; otherwise the chain is left alone (one log line) and ours stays in it as a pass-through to the proc it replaced, kept as a property of the window. The next Play asks the window whether ours is still in its chain (a registered message only ours answers) and takes it back, or installs it afresh when another subclass's restore already took it out, as the SR weaver's does at Stop. The same rule now applies when the window is destroyed. A suspect for the editor crash on a second docked Play after a Stop (#428), not confirmed. Windows editor only.
- **Windows: `DisplayXRTargetDisplay` no longer leaves a window bigger than the panel after a move to a higher-scale panel (#266).** The move kept the window's physical size and centred it for that size; Windows then rescaled the window for the panel's DPI (Unity applies `WM_DPICHANGED`), so a 1920x1080 player from a 150 % main display became 3848x2169 on a 300 % 3840x2160 panel and overhung onto the main display. The runtime's output-device split refuses a window larger than the panel on every frame (black panel, displayxr-runtime#1575). After the move the window is now read back: one that does not fit is reduced to the panel's work area (aspect kept) and centred, and one that fits but overhangs is re-centred, the same rule as the Linux placement (#357). A full-screen window (no title bar or sizing frame, covering its monitor before the move: Unity's `FullScreenWindow`, which Windows does not report as maximized) is instead made to cover the panel's whole monitor, as `Screen.MoveMainWindowTo` does for a full-screen window, so it stays full-screen on the panel rather than becoming a letterboxed window in the work area. A borderless window that does not cover its monitor gets the work-area fit. An `ExclusiveFullScreen` Windows player is not moved (`MoveNow` warns). Windows only; a window that is already on the panel, maximized or minimized is not touched.

## [2.33.0] - 2026-10-25

### Added
- **Android arm64 (Vulkan) (#418).** The display provider now runs in an Android player against the DisplayXR runtime APK (v2.47.0+, tested v2.53.0). Tested on a Nubia Pad 2: correct stereo, 60 fps unpinned (the same as the runtime's bare Vulkan cube), pause/resume, rotation, touch, URP/HDRP single-pass instanced, one 3D zone + Local2D, and the window-space UI panel.
  - It reuses the Linux Vulkan own-device + bridge model, with an Android-only GPU-ordered bridge copy (Unity's queue → `SYNC_FD` semaphore → one batched copy).
  - It loads the runtime through the Khronos Android loader (1.1.63).
  - The provider draws into its own `SurfaceView`, bound with `XR_DXR_android_surface_binding`.
  - Touch goes to Unity, and a copy goes to the runtime (`xrSubmitAndroidInputEventDXR`). The samples' input controller gets touch gestures.
  - The package ships the runtime-discovery manifest entries (`DisplayXR.androidlib`), the loader, and the runtime's `VK_LAYER_DXR_queue_lock` layer. It adds R8 keep rules for minified builds and turns off Unity's stock splash on Android.
  - Built by CI (`build-android` job, `native~/build-android.sh`); the `.so` files ship on the `upm` branch.
  - Setup: README § *Android (arm64, Vulkan)*; internals: `docs~/architecture/xr-display-provider.md` § *Android*.
  - Known limit: a window-space UI panel holds the frame rate to ~30 fps at the GPU floor clock until displayxr-runtime#2356 is fixed.

### Fixed
- **Editor: the docked Game-view weave phase offset since v2.16.0 is fixed (#420).** #263's letterbox centring no longer stacks on the #740 RT-centring.

### Changed
- **The session-restart replay runs on every platform.** C# now detects a native session restart through `dxr_prov_session_serial()` and replays stop/start, so pushed state is re-sent. On desktop the restart already went through the normal path, so the replay stays silent there (verified on Windows: editor dock/undock and built players).
- `DisplayXRWsuiMouseRouter` (WindowSpaceUI sample): the editor native-pointer branch is limited to the Windows editor, and touchscreen input takes priority over the mouse.

## [2.32.1] - 2026-10-23

Linux IME follow-ups (#417): the flush drop now drops only the IME's own flush of the composition the field took on reset, so a genuine identical commit is never swallowed; and the DisplayXR input field's caret rectangle is sent to the IME (`zwp_text_input_v3.set_cursor_rectangle`), so the candidate window follows the caret.

### Fixed
- **Linux: the IME flush drop no longer swallows a genuine commit (#415).** When a DisplayXR input field gives the IME back with a composition showing, the plug-in resets the IME and drops the IME's own commit of that composition (ibus-hangul "flushes" it on the reset), because the field already took it. That drop used to be armed for a second: an IME that does not flush could lose the user's next commit if it happened to be the same text. Now only the flush is dropped: the IME's first commit after the reset, equal to the composition the field took, before any new composition, other commit, delete or focus change (and still within a second, as a backstop). Whatever else the IME sends first disarms it. Unit-tested: the IME flushes (dropped once), the IME does not flush and the user types the same syllable again (kept), a different first commit (kept).
- **Linux: the IME's candidate window follows the DisplayXR input field's caret (#415).** Unity 6000.4.6f1's player never passes a text-input rectangle to its SDL (it does not link `SDL_SetTextInputRect`), so on native Wayland the compositor never learned where the caret is, and the IME reset after a field gave the IME back could not restore one. While a DisplayXR field owns the IME, the caret it reports (`BaseInput.compositionCursorPos`, as for the IME on Windows) is now sent as `zwp_text_input_v3.set_cursor_rectangle` when it changes, and re-sent with the reset before its final commit. New export `displayxr_linux_ime_cursor_rect`; unit-tested (sent on change only, ignored while no field owns the IME, the reset carries the last rectangle).

## [2.32.0] - 2026-10-23

Linux: DisplayXR input fields that copy and paste through the plug-in with file drops on (#406, TMP 3.2/4.0 pre-release loop path #407) and take IME text on native Wayland (#416); side-step keeps out from under the top bar and the dock (#405); a removed monitor's `wl_output` binding is kept, so the player no longer crashes on leave(NULL) (#409); and SDL fixups for Unity's own SDL use-after-frees on monitor re-add (#411) and a cancelled clipboard source (#413). The SDL fixups are build-id-gated to Unity 6000.4.6f1 Linux x86_64 (`UnityPlayer.so`) and can be disabled with `DISPLAYXR_SDL_FIXUPS=0`. Docs: a Screen Space - Overlay canvas does not reach both eyes (#404).

### Added
- **Linux: input fields whose copy, cut and paste are safe with file drops on (#394): `DisplayXRClipboardInputField` (TextMeshPro) and `DisplayXRClipboardLegacyInputField` (UGUI's legacy `InputField`).** Opt-in subclasses of `TMP_InputField` / `InputField` with no settings of their own; the context menu of an existing field (**Copy and Paste Through DisplayXR**) swaps it in place and keeps its settings (undoable). Once SDL's clipboard is cut (a native-Wayland player with drops on, after its first focus loss: `LinuxClipboardState()` has `LinuxClipboardStateSdlCut`) they take Ctrl+C / Ctrl+X / Ctrl+V (and the legacy field's Ctrl+Insert / Shift+Insert) from the base field and go through `DisplayXRNative.SetLinuxClipboardText` / `LinuxClipboardText`, never through `GUIUtility.systemCopyBuffer`, which the base fields write on copy and cut (a write can crash the player in that state). A copy takes the selection (`""` without one and in a password field, as the base); a cut also deletes it (not in a read-only field, and not when the copy failed); a paste reads over the next frames without blocking one and inserts at the caret, replacing the selection, only while the field still has the focus. Every other key goes through the base field's own handling: the fields run the base's event loop with the clipboard keys taken out and reach its private event and IME state by reflection, so composition, Enter / Escape, multi-line and validation are unchanged. Before the cut, without drops, on X11 / XWayland, on Windows and macOS and in the editor they are exactly the base field. Clipboard text never reaches a log. This replaces the 2.31.0 advice to intercept those keys by hand; write-up: `docs~/architecture/linux-file-drop-clipboard.md`.
  - New assemblies, compiled only when the project has the base field: `com.displayxr.unity.tmp` (`com.unity.ugui` 2.0+, or `com.unity.textmeshpro` 3.0+) and `com.displayxr.unity.ugui` (`com.unity.ugui`), each with an editor assembly for the menu. Projects without TextMeshPro or UGUI compile as before. The routing and key rules are pure C# (`DisplayXRTextClipboardRules`), unit-tested in CI (`Tests~/TextClipboard`).
- **Linux: an `ime` SDL fixup and `displayxr_linux_ime_*` exports (#415).** The main plug-in's SDL fixups module (#410) wraps the six `zwp_text_input_v3` handlers of the SDL2 snapshot in Unity 6000.4.6f1's `UnityPlayer.so` and records the IME's double-buffered state (composition and cursor, commit, delete around the caret) at every `done`, for the DisplayXR input fields; while no DisplayXR field owns the IME every event goes on to SDL unchanged. Gated like the other fixes: only the exact `UnityPlayer.so` it knows, the listener in its RELRO, the six handlers byte-verified; anything else is a log line. `DISPLAYXR_SDL_FIXUPS` takes the name `ime` (`=0` turns it off with the others). `displayxr_linux_ime_state` / `_own` / `_release` / `_next` (Unity's main thread) are what `Runtime/DisplayXRTextIme.cs` uses; inert in the editor, an X11 player and with the fix off. No new library dependency: the IME reset looks `wl_proxy_marshal` up in the libwayland SDL already loaded. `native~/tests/test_sdl_fixups.c` (CTest) covers the recording, the hand-back reset and the echo drop.

### Fixed
- **Linux: IME text reaches the DisplayXR input fields in a native-Wayland player (#415).** Korean, Chinese and other IME input never reached a UGUI or TextMeshPro field there: Unity's player drops the IME's composition, hands each commit to the Input System cut to its first character (`Keyboard.onTextInput` gets `한` of `한글`), and makes the characters UGUI fields read only from key presses — a commit is not one. `DisplayXRClipboardInputField` and `DisplayXRClipboardLegacyInputField` (#394) now own the IME while focused: the composition shows with the base field's own display (underlined in TextMeshPro, inline in the legacy field), each commit is inserted once, in full, through the field's validation and character limit, and a Hangul Enter commits and submits (as GTK does). A composition still showing becomes text when the field loses the focus, and never reaches the next field. Stock fields and `Keyboard.onTextInput` keep Unity's behaviour; X11 / XWayland players, other Unity versions, Windows, macOS and the editor are unchanged. Use the DisplayXR fields for IME input on native Wayland; write-up: `docs~/architecture/linux-sdl-fixups.md`, `docs~/architecture/linux-file-drop-clipboard.md`.
- **`DisplayXRClipboardInputField` with a TextMeshPro 3.2 / 4.0 pre-release package (2022.3) ends a frame's keys after Enter / Escape, as that TextMeshPro does (#394).** After the clipboard is cut the field runs its own copy of `TMP_InputField.OnUpdateSelected`. TextMeshPro 3.0.x goes on with the frame's other key events after Enter / Escape finished the field; every TextMeshPro from 3.2.0-pre.1 on (the 3.2 / 4.0 pre-release packages, and the one inside `com.unity.ugui` 2.0+) leaves the loop there. The copy only took the newer path with ugui 2.0+, so with a 3.2 / 4.0 pre-release package on 2022.3 a key arriving in the same frame after Enter still reached the deactivated field (its text could change after `onSubmit`). The define that picks the path is now `DISPLAYXR_TMP_32` (ugui 2.0+ or textmeshpro 3.2.0-pre.1+; was `DISPLAYXR_TMP_IN_UGUI`), and a unit test (`Tests~/TextClipboard`) checks which versions get it. TextMeshPro 3.0.x (the 2022.3 default) and Unity 6 are unchanged.
- **Linux side-step: no place under GNOME's top bar or a dock that stays visible (#399).** The corner places and the clamp used the whole monitor, so a step aside into a top corner put the window under the top bar (a left or bottom one under Ubuntu's dock). They now use the monitor's work area, the part the top bar and such a dock leave to windows, which the DisplayXR GNOME extension reports from version 19 (`monitor.work_area` in its window list, DisplayXR/displayxr-runtime#2293). The window stays on its monitor as before; one too big for the work area goes as far into it as fits. With an older extension (no work area) nothing changes. Native only (`dxr_ss_usable_area`, `dxr_ss_find_spot` in `native~/displayxr_linux_side_step.h`), unit-tested.
- **Linux: a native-Wayland player no longer crashes when the monitor its window is on is removed (#408).** A screen-casting tool closing its virtual "extend" display with the app's window on it, for example, crashed the player (SIGSEGV inside Unity's Wayland event handling) just as the compositor moved the window to another monitor. The plug-in's Wayland library binds every monitor (`wl_output`) on the player's connection, and it destroyed its binding of a removed monitor at once. The compositor also tells the player's own window that it left that monitor, once per binding the app holds, ours included; with our binding already destroyed, Unity's SDL got that message without a monitor and dereferenced it. The library now keeps the binding of a removed monitor for the rest of the run, marked removed so that nothing of ours uses it (one small object per removal; the compositor kept it until the connection closed anyway), and the window simply moves on and keeps running. Native only (`native~/displayxr_linux_wayland_output.h`); `native~/tests/test_wayland_output_remove.c` (CTest, an in-process compositor) checks that the player's window never gets that message without its monitor.
- **Linux: a native-Wayland player no longer crashes when a stock text field copies after another app took the clipboard (#412).** On native Wayland, after the app copied, another app copied, and the app pasted, the next `GUIUtility.systemCopyBuffer` write — a stock `TMP_InputField` / `InputField` Ctrl+C — crashed the player; with file drops on, a read (Ctrl+V) could crash too. The cause is a use-after-free in the SDL2 snapshot Unity 6000.4.6f1 links into `UnityPlayer.so`: when another client takes the clipboard SDL frees its clipboard source but keeps pointing its data device at it, and the next write destroys the freed source again (fixed upstream in SDL `a6179e85c`, SDL #6007, SDL 2.24.0). A plain Unity player without DisplayXR crashes the same way. This corrects the 2.31.0 note that a `systemCopyBuffer` write was safe until SDL's data device is cut: it was not. The plug-in applies the upstream fix from its SDL fixups module (#410) — it wraps SDL's `wl_data_source` `cancelled` handler so the device forgets the source before SDL frees it — only for the exact `UnityPlayer.so` it knows and after byte-verifying SDL's code; anything else is a log line and nothing changes. `DISPLAYXR_SDL_FIXUPS=0` turns it off (`=clipboard` or `=outputs` picks one). Stock fields and `GUIUtility.systemCopyBuffer` work again on native Wayland with file drops off; with drops on, after the cut, a stock field's paste still reads stale text (SDL has no clipboard offers then, #398), so the DisplayXR input fields (#394) remain the way to paste in that state. `native~/tests/test_sdl_fixups.c` (CTest) covers it; write-up: `docs~/architecture/linux-sdl-fixups.md`.
- **Linux: a native-Wayland player no longer crashes when a monitor is removed and added again (#410).** Switching a display off in GNOME Settings and then "Revert", a cable blink or a dock re-enumerating its outputs crashed the player (SIGSEGV inside Unity's Wayland event handling as the monitor came back); a plain Unity player without DisplayXR crashes the same way. The cause is in the SDL2 snapshot Unity 6000.4.6f1 links into `UnityPlayer.so`: on a monitor's removal it frees the monitor's output data but leaves it linked in its output list, and the next monitor that appears walks into the freed memory (fixed upstream in SDL `5f682e77c`, SDL 2.24.0). The plug-in now applies that upstream fix from outside, at its earliest entry (`XRSDKPreInit`, else `UnityPluginLoad`): it wraps SDL's `wl_registry` `global_remove` handler (one entry of SDL's listener table) so the node is unlinked before SDL frees it. It does so only for the exact `UnityPlayer.so` it knows (GNU build-id) and only after byte-verifying the table and the SDL code it relies on; anything else is a log line and nothing changes. `DISPLAYXR_SDL_FIXUPS=0` turns it off. New module `native~/displayxr_linux_sdl_fixups.{h,c}` in the main plug-in (room for further SDL fixes; no new link dependency), unit-tested in `native~/tests/test_sdl_fixups.c` (CTest, a fake `UnityPlayer.so` image); write-up: `docs~/architecture/linux-sdl-fixups.md`.

## [2.31.1] - 2026-10-22

### Fixed
- **Linux: a second clipboard write in a row through the plug-in is no longer lost (#398, #394).** Two `DisplayXRNative.SetLinuxClipboardText` calls with no input in between carried the same input serial, and mutter ignores a new selection with a serial no newer than the current one while that selection's source still exists, so every second write never reached the clipboard. The plug-in now takes its previous text off the clipboard before it sets the new one in that case (`dxr_clip_drop_before_set`, unit-tested); readers it is still serving keep their own copy.

## [2.31.0] - 2026-10-22

Linux: side-step (the app's own window steps aside for the window the user works in, only while desktop control is granted) and a clipboard through the plug-in for players with file drops on. Windows: a deferred overlay position reads back.

> **Apps that turn Linux file drops on: route text-field copy/paste through the plug-in.** Once SDL's data device is cut (the first focus loss with drops on, #398), any write to `GUIUtility.systemCopyBuffer` can crash the player inside SDL. Unity's built-in `InputField` and `TMP_InputField` do exactly that on **Ctrl+C / Ctrl+X** (and read it on **Ctrl+V**), so a user copying in a text field can hit the crash. Apps that enable drops must intercept copy/cut/paste in their text fields and use `DisplayXRNative.SetLinuxClipboardText` / `DisplayXRNative.LinuxClipboardText` instead (check `LinuxClipboardState()`; until SDL's device is cut they answer `UseSystemCopyBuffer`, and `systemCopyBuffer` is still safe then). Apps that leave drops off are unaffected.

### Added
- **Linux: a clipboard through the plug-in, for a native-Wayland player with file drops on (#398).** `DisplayXRNative.LinuxClipboardText(out string text, int timeoutMs = 1000)`, `SetLinuxClipboardText(string text)` (`""` empties the clipboard) and `LinuxClipboardState()` (bits: available, focused, SDL's cut, the plug-in's text on the clipboard), through the plug-in's own data device. UTF-8 text, at most 1 MiB (`LinuxClipboardMaxBytes`); CJK and emoji round-trip. They follow the Wayland rules: only while the app has the keyboard focus (`NotFocused` otherwise; without the focus, use the runtime's `DisplayXRDesktop.GetClipboardText` / `SetClipboardText`, desktop control spec v3). Until SDL's device is cut (below) they answer `UseSystemCopyBuffer`. On Unity's main thread a read never blocks: it answers `Pending` until the text is in (call again next frame); other threads wait up to `timeoutMs`, and a read waits at most 3 s for the focused app's offer. Clipboard text never reaches a log. The plug-in's text stays on the clipboard while the session runs, and GNOME keeps a copy after that.
- **Side-step for a native-Wayland Linux player (`DisplayXRSideStep`, `DisplayXRWindowSideStep`).** Opt in, and the app's own window steps aside when the window the user is working in covers the app's content, then goes back once its place is free. Made for a desktop companion (an avatar in a transparent window) that should never sit in the way of the document the user is typing in. Needs a player running natively on Wayland on GNOME with the DisplayXR GNOME extension (everywhere else: X11 / XWayland players, Windows, macOS, the editor, `State` is `Unsupported` and nothing happens), and acts only while the app's desktop control is granted. Full write-up: `docs~/architecture/side-step.md`.
  - **What the app learns: only its own window.** The plug-in reads the other windows' frames and the focus from the extension's read-only window list, decides, and moves only the app's own window, all in native code. The app sets `Enabled` and the settings and reads its own window's state: `State` / `Reason`, `IsAside`, `Covered` (the share of its content covered now), `TryGetWindowRect`, `TryGetHomeRect`, `TryGetHomePosition` (X root px, to save instead of the current position while `IsAside`), and the `SteppedAside` / `ReturnedHome` / `StateChanged` events. No other window's id, pid, app id, title, focus or rect reaches managed code or the log.
  - **Only while desktop control is granted (#399).** Side-step decides from other windows' frames and focus, what `LinuxWindows` tells about other apps, so it sits behind the same consent gate (#389, runtime ADR-056): it runs only while `DisplayXRDesktop.State` is `Granted`. Before every poll of the window list (4 times a second) the plug-in asks the runtime, with the very query `DisplayXRDesktop.State` makes (`dxr_prov_desktop_get_state`, about 1.4 ms); without a yes it reads nothing (no window list, no lock state; it asks again once a second), `State` is `Paused` / `NotGranted` (new), `Covered` is 0, no rect or home is reported and no event fires. A revoke (`displayxr-cli desktop deny`) or the kill switch (`desktop stop`) stops it within one poll (a glide at its next step): the window stays where it is and home is forgotten; when the grant comes back it starts afresh, as after turning it off and on (the place the window stays put at becomes home). A screen lock (the runtime reports `Suspended`) stops it the same way and nothing is read, but the app's own home survives it: `Paused` / `ScreenLocked` keeps home, whether the window is aside and its last seen rect, and drops only the id of the window it stepped aside for; after the unlock it carries on from the kept home (aside, it goes back once home is free of the focused window). The kill switch also reads as `Suspended` while it is on, so it holds home the same way until it is turned off; it ends the grant, and the next answer (`Denied`) forgets home. Side-step never asks for the grant: the app asks (`DisplayXRDesktop.Request`) on a user gesture. It never moves, focuses or sends input to another window.
  - Rules: covered = the focused window of another app (a normal window, dialog or utility window; never the app's own windows, a minimized one or the desktop-icons window) covers at least `Trigger` (0.15) of the app's content for `Dwell` (0.6 s). It glides (`GlideSeconds`, 0.3 s) beside that window or into a corner of its monitor (least covered first, then `PreferredSide`, then the shortest move), never off its monitor, and only to a place covered less than `Trigger` and less than half of now. It goes back once home is free of the focused window and of the window it stepped aside for for `ReturnDelay` (2 s); `ReturnHome = false` keeps the new place as home. `Margin` (24 px) is kept from the other window and the monitor's edge.
  - The app's content: `SetContentRect` (window device px, e.g. an avatar's 3D zone), else the transparent overlay's click-through silhouette (the mask the overlay already pushes), else the whole window. A window over the empty band above an avatar does not count.
  - Safety: home is only ever where the window stays put after the user, the app (`displayxr_set_overlay_position`) or the start-up placement moved it, never one of side-step's own moves. It holds still while desktop control is not granted, while the screen is locked, while the user moves or resizes the window (a drag during a glide wins), and while the window is minimized, maximized or fullscreen. At most 6 steps aside a minute (then `TooManyMoves`; a revoke and a re-grant do not reset the count); the way back home is never held by that cap. A move the compositor does not carry out is taken as is, never retried. Turning it off stops at once and leaves the window where it is.
  - Native: `displayxr_linux_side_step_set`, `displayxr_linux_side_step_set_body_rect`, `displayxr_linux_side_step_status` (records in `native~/displayxr_linux_side_step.h`). The window list and the lock state come over the main plug-in's own session-bus connection (`displayxr_linux_desktop_info.c`, not exported), only after the gate (`dxr_ss_poll` / `dxr_ss_glide` in the header, the reads as calls). The Wayland library gains `set_player_position_stage` for the moves, so the Wayland library and the main plug-in must match again (`DXR_WL_LIB_ABI` 9 -> 10); they always ship together. `native~/tests/test_linux_side_step.c` (CTest) covers the gate (nothing read while not granted; a revoke aside or mid-glide stops it and forgets home; a re-grant starts afresh; the cap survives; a lock aside, at home or mid-glide keeps home and carries on after the unlock; a lock then a revoke forgets), the decision tick by tick (dwell, stepping aside, following, home, the user's moves, pauses, the cap), the parsing and the geometry.

### Changed
- **Linux file drops (#395): Unity's clipboard is kept until the app first loses the focus with drops on (#398).** In 2.30.2, turning drops on replaced SDL's data device at once, for the rest of the run. GNOME's compositor (mutter 42 to 50) sends a drag to one data device per app, and the only way to make that the plug-in's once the app has lost the focus unlinks SDL's. The plug-in now makes its device only once the focus is known, so SDL's survives until the first focus loss with drops on (at once if drops are turned on while the app is not focused).
  - From then on SDL gets no clipboard offers: `GUIUtility.systemCopyBuffer` reads other apps' copies only through an older offer SDL still holds (correct while that offer listed text; `""` when SDL never had a text offer). Unity's own copies still read back. **Do not write `systemCopyBuffer` in this state:** a write crashed the test player inside SDL. Use `SetLinuxClipboardText` (above). Unity's text fields copy and paste through `systemCopyBuffer` too.
  - **Turning drops off:** before the first focus loss, the plug-in's data device is released and SDL's clipboard is exactly as it was. After it, SDL's does not come back (mutter never re-links a replaced data device), so the plug-in keeps its own for the clipboard and refuses drags.
  - Native: `displayxr_linux_clipboard_state`, `displayxr_linux_clipboard_read`, `displayxr_linux_clipboard_write` (codes `DXR_CLIP_*`, `native~/displayxr_linux_clipboard.h`). `DXR_WL_LIB_ABI` 8 -> 9 (three `DxrWlApi` slots appended); both libraries' NEEDED lists are unchanged. The plug-in's own `wl_keyboard` (focus and input serials) is made first, so the focus is known when the data device is made, and exists only while that device does (no events pile up on the plug-in's queue between sessions). An allocation failure while reading a drop is logged as such. `native~/tests/test_linux_clipboard.c` (CTest) covers the clipboard's text types, write checks and gates, and what making the data device does to SDL's.

### Fixed
- **Windows: `displayxr_get_overlay_position` reads back a position set before the transparent overlay is active.** Since #396 a `displayxr_set_overlay_position` call made before the overlay is active (from `Awake`, say) is remembered and applied once it is up, but the getter still answered `(0, 0)` until then. It now answers the remembered position, so a set followed by a get reads back what was set. `displayxr_get_overlay_size` is unchanged on purpose: it stays `0x0` until the overlay exists, because apps take a non-zero size to mean that the overlay is up.

## [2.30.2] - 2026-10-22

Windows: a transparent app whose Unity window was tiny at startup (a 9x20 client was seen in the field) is no longer invisible, and a window size or position an app restores from `Awake` is no longer lost (#396). Linux: a native-Wayland player can opt in to receiving files dragged onto its window (#395).

### Added
- **Files dragged onto the app's window, for a native-Wayland player (opt-in).** A Linux player running natively on Wayland can now receive files dragged onto its window from a file manager. Unity's own Wayland drag and drop is out of a plug-in's reach (SDL is linked into the player and exports nothing), so the plug-in's Wayland support library becomes the window's drop target itself.
  - `DisplayXRNative.displayxr_linux_file_drop_enable(1)` turns it on (`0` turns it off). It returns `1` when on now, `0` when remembered until the DisplayXR session binds the window (it may be called before the first session), and `-1` when unsupported. Poll `DisplayXRNative.LinuxFileDropNext(out LinuxFileDropEvent ev, out string[] paths)` every frame (any thread): **enter** (files dragged onto the window, with their paths), **move** (coalesced to the latest position), **leave** (they left, or the drag was cancelled) and **drop** (the paths). Each event carries the pointer in window device px (always), and in GNOME's stage px and X root px (the window-position API's space) when known (`flags`). Events arrive while a DisplayXR session runs.
  - Only local files are offered (`text/uri-list` entries with `file://` and an empty, `localhost` or this machine's host name; percent-decoded). A drag without a local file (text only, web links) is refused. A drop is accepted as COPY only, never MOVE, so the file manager never deletes the source.
  - **What turning it on costs: Unity's clipboard reads.** GNOME keeps one data device per app, and the plug-in's replaces SDL's for the rest of the run, so Unity gets no new clipboard offers and `GUIUtility.systemCopyBuffer` cannot be relied on for what other apps copy (measured on GNOME 50: `""` when Unity never had an offer, else the text of an offer it still held). Unity's own copies still read back. Turning drops off does not give it back. An app that turns drops on must read the clipboard another way, e.g. the RemoteDesktop portal's clipboard on GNOME.
  - X11 / XWayland players: unsupported (`-1`); XDND messages go to the window owner's X connection, which is Unity's. Windows, macOS and the editor: the imports are Linux-player only, like the other `displayxr_linux_*` imports.
  - **No behaviour change for apps that do not turn it on**: the Wayland library then only binds the data-device manager global.
  - Native: `displayxr_linux_file_drop_enable`, `displayxr_linux_file_drop_next` (`DxrWlDropEvent`, ten int32). `DXR_WL_LIB_ABI` 7 -> 8 (two `DxrWlApi` slots appended); both libraries' NEEDED lists are unchanged. The GNOME extension's window report is now also read for its `focus` and `buffer` (main surface) fields. New header-only parser `native~/displayxr_linux_uri_list.h`; `native~/tests/test_uri_list.c` (CTest) covers the parser and the drop point's coordinates.

### Fixed
- **Windows: a transparent app is no longer invisible when Unity's own window is tiny (follows #392, #393).** The transparent overlay is born at Unity's client size and then snapped to Unity's window rect. A Unity window with a 9x20 client therefore gave a 9x20 overlay (the runtime's compositor at that size), then a 31x76 one for the whole session, and the app showed nothing. A Unity client below 200 px in either dimension now counts as empty, like a minimized one: the overlay is born at the work area of Unity's monitor (#392's fallback), and the snap never takes a Unity client below 200 px. The log line says why (minimized, empty or too small).
  - **Behaviour change:** the snap never undoes a fallback birth, even when Unity's window has a usable size by the time the windowing is applied. Before, a transparent overlay born at the fallback because Unity's window was not sized yet snapped to Unity's later rect; it now keeps the fallback rect until the app or the user moves or resizes it.
  - The opaque overlays are unchanged: they follow Unity's window, so a small Unity window still gets a small overlay.
- **Windows: `displayxr_resize_overlay` and `displayxr_set_overlay_position` called before the transparent overlay is active now take effect.** They did nothing, and logged nothing, until the DisplayXR session was up and `DisplayXRTransparentOverlay` had applied its windowing, so a size or position an app restored from `Awake` was lost. For a transparent app the latest size and the latest position are now remembered and applied once the overlay is active (after the snap, with the same #61 bracket); the deferral and the replay are each logged. Requests are dropped when the overlay is torn down. The opaque overlay, shell mode, the editor and the dormant simple-window mode keep the old no-op.

## [2.30.1] - 2026-10-22

Windows: a Unity app whose window was minimized, not sized yet, or briefly behind an IME window no longer fails to start its DisplayXR session (DisplayXR/displayxr-runtime#2275).

### Fixed
- **The overlay is never born 0x0 when Unity's window is minimized or empty (#392).** The runtime creates its compositor at the overlay's size, so a 0x0 overlay meant a 0x0 atlas, a failed `xrCreateSession` and an app showing nothing but its taskbar button ("No DisplayXR session after 5s"). When Unity's client rect is empty or the window is iconic, the overlay is now born at the work area of Unity's monitor (else 1280x720). One log line on every birth records Unity's window state; the transparent path's snap no longer moves the overlay onto a minimized Unity's off-screen rect. The runtime side was fixed in DisplayXR/displayxr-runtime#2274.
- **`find_unity_hwnd` no longer takes a zero-size IME window for Unity's window (#393).** The foreground window was accepted unchecked, and `GetForegroundWindow` can answer one of the process's hidden 0x0 IME windows (e.g. Microsoft Pinyin's "MSCTFIME UI"). Now: the foreground window only if it is a Unity player window or visible and wider than 100 px; else, in a player, the `UnityWndClass` window (visible or not); else the first visible window wider than 100 px. Overlay, dedicated and IME windows are never candidates; the editor resolves as before. One log line whenever the answer changes.

## [2.30.0] - 2026-10-22

Desktop control for the app's agent, continued: `XR_DXR_desktop_control` spec v3 (held keys and buttons, modifiers, the shell target, clipboard text; DisplayXR/displayxr-runtime#2271), blocking screen capture from any thread (#387), and read-only Linux desktop info (monitors and X root scale always; windows, window at a point and pointer only while desktop control is granted).

### Added
- **Blocking screen capture that works from any thread, the main thread included.** `DisplayXRDesktop.CaptureBlocking(RectInt desktopRect, int maxWidth, int maxHeight, int timeoutMs = 5000)`, `CaptureDesktopBlocking(maxWidth, maxHeight, timeoutMs)` and `CaptureWindowBlocking(windowId, maxWidth, maxHeight, timeoutMs)` return the `DesktopCaptureResult` directly. The async captures complete in the provider driver's `LateUpdate`, so main-thread code could not wait for one: blocking would deadlock. The blocking calls poll the runtime for the completion themselves while they wait and fetch the image on the calling thread, with one copy. They never prompt and never fall back to a screenshot portal.
  - `maxWidth` / `maxHeight` have no default: on the main thread the frame stalls for the whole capture plus the copy, so pass what the consumer needs (an agent: at most 1920 x 1080).
  - The runtime's limits are unchanged. A second capture while one is in flight, async or blocking, from any thread, fails at once with `XR_ERROR_LIMIT_REACHED`, and captures still start at least 250 ms apart. A session that ends during the wait fails it with "session ended". New status `DesktopActionStatus.TimedOut`; new constants `DefaultCaptureTimeoutMs` (5000), `MaxCaptureTimeoutMs` (60000) and `MaxMainThreadCaptureTimeoutMs` (10000).
  - **On Unity's main thread the wait is capped at 10 s** (`MaxMainThreadCaptureTimeoutMs`), so a frame cannot freeze for up to a minute: a larger or negative `timeoutMs` there is lowered to 10 s silently (the TimedOut message says "the main thread's cap"). The runtime bounds a capture itself (a new stream's first frame is awaited at most 2 s, then the capture fails), so a healthy capture ends well inside it. Other threads keep `MaxCaptureTimeoutMs` (60 s). The main thread is recorded at `SubsystemRegistration`.
  - **macOS: never block the main thread on a worker that is in a blocking capture** (`Thread.Join`, `Task.Wait`, `.Result`). Only the main thread may poll the runtime there, so a worker's capture completes through the main thread's per-frame poll alone; a main thread blocked on that worker leaves it to wait out its whole `timeoutMs` and return TimedOut. Documented on the API and the native header; Windows and Linux workers poll for themselves.
  - The async API (`CaptureAsync` and siblings) is unchanged.
  - Native: `dxr_prov_desktop_capture_waitable`, `dxr_prov_desktop_capture_wait`, `dxr_prov_desktop_capture_abandon`. Unit tests cover the waiter across threads, the waiter's own poll, a completion that arrives before the start returns, timeout and abandon, `LIMIT_REACHED`, session teardown during a wait, and the macOS worker whose main thread joins it; C# tests (`Tests~/DesktopCaptureTimeout`) cover the main-thread cap.
- **Read-only desktop info for an app's agent on Linux (GNOME).** New `DisplayXRNative.LinuxMonitors(out LinuxMonitor[])`, `LinuxWindows(out LinuxWindowInfo[])`, `LinuxWindowAt(Vector2Int, out LinuxWindowInfo)`, `LinuxPointer(out Vector2Int)` and `LinuxXRootScale()`, for native-Wayland and X11 (XWayland) players alike. An app's agent no longer needs a helper process of its own to convert between X root and desktop coordinates, find a window's monitor and its scale, list the windows and the focused one, find the window at a point, or read the pointer.
  - Monitors: rect, scale, primary flag and connector, from mutter's `org.gnome.Mutter.DisplayConfig`. Windows: mutter's window id, frame, pid, app id, focused, minimized and monitor index, from the DisplayXR GNOME extension (`GetAllWindows` with version 16+, so dialogs are listed; `GetWindows` before), in stacking order, top first. Window at a point: the window a click there would meet, from the extension's `GetWindowAt` (version 16+: stacking, input regions and shell UI count); with an older extension, the topmost frame holding the point. Pointer: the extension's `GetPointer` (version 16+). There is no pointer and no window at a point while the screen is locked.
  - All coordinates are mutter's stage coordinates (logical desktop px in its logical layout mode), the space `DisplayXRDesktop` uses on GNOME. `LinuxXRootScale()` is the factor to X root px (what an X11 client and the plug-in's window-position API use): 1, or N with mutter's `xwayland-native-scaling`. It is measured the way the native-Wayland position API converts (the 3D panel's rect from the runtime against its stage rect), or from the X root window's size on an X11 player.
  - No window titles and no UI text, by design: this is only what the extension's read-only members give any client without consent (runtime spec `wayland-window-geometry.md` §12.4). Titles and text come from `DisplayXRDesktop` after the user's consent.
  - **Consent (runtime ADR-056): before desktop control is granted, only the monitors and the X root scale are available.** `LinuxWindows`, `LinuxWindowAt` and `LinuxPointer` tell the agent about other apps (which windows exist, which one has focus, what is under a point, where the pointer is), so they return false and nothing until `DisplayXRDesktop.State` is `Granted`, with one log line ("needs desktop control granted") per refusal streak. They never ask; call `DisplayXRDesktop.Request` for that. `LinuxMonitors` and `LinuxXRootScale` stay ungated.
  - Any thread. Results are cached for 100 ms (windows, pointer) or 250 ms (monitors, X root scale); a call that refreshes waits for a D-Bus round trip to gnome-shell (about a millisecond), each D-Bus call gives up after 250 ms, and after a timeout or a missing service nothing is asked again for a second. Each call returns false, an empty array or 0 when its source is not there (not GNOME, no extension, an older native plug-in) and on Windows, macOS and in the editor.
  - Native: `displayxr_linux_monitors`, `displayxr_linux_windows`, `displayxr_linux_window_at`, `displayxr_linux_pointer`, `displayxr_linux_xroot_scale` (fixed-size records, `native~/displayxr_linux_desktop_info.h`). The main plug-in reaches the session bus itself, with libdbus dlopened. The libdbus loader and the extension's JSON reader moved into `displayxr_linux_dbus.c` / `displayxr_linux_json.h`, shared with the Wayland support library; both libraries' NEEDED lists are unchanged. `native~/tests/test_linux_desktop_info.c` (CTest) covers the parsing and the arithmetic.
  - libX11 is now loaded once per process, and its function table is published only when it is complete. Before, a missing symbol left a half-loaded table that later calls took as loaded.
- **`DisplayXRNative.RuntimeVersion()`** (all platforms): the DisplayXR runtime's version as the plug-in read it when it created its OpenXR instance, e.g. `"2.50.0"`, or `""` before the first XR session. On Linux it is the release tag from the runtime's name, because Linux runtimes report 1.6.0 as their OpenXR version. Native: `dxr_prov_get_runtime_version`.
- **Held input, modifiers, the shell target and clipboard text for the app's agent (`XR_DXR_desktop_control` spec v3 — runtime ADR-056 Amendment 3, DisplayXR/displayxr-runtime#2271).** Everything here needs a runtime that advertises spec v3 (`DisplayXRDesktop.SpecVersion >= 3`); against an older runtime each call completes at once with `Unsupported` and nothing is sent.
  - `KeyDown(windowId, key)` / `KeyUp(windowId, key)` hold one key or modifier; `ButtonDown(windowId, at, button)` / `ButtonUp(...)` hold a button (a `MovePointer` in between drags it). The runtime releases whatever the agent holds after 10 s, 2 s after its last action, on the kill switch, a lock, the user's own input or a focus change, and refuses the input queued behind such a release.
  - `Click` / `Drag` / `Scroll` take a trailing optional `DesktopKeyModifiers modifiers = DesktopKeyModifiers.None` (Ctrl, Shift, Alt, Super) held around the action: `Click(id, at, modifiers: DesktopKeyModifiers.Ctrl)`. Every existing call compiles unchanged (the v2.29.0 signatures stay as hidden exact overloads, so method groups converted to the old delegate types compile too). With modifiers set the action is never sent to a spec-v2 runtime, which would ignore the modifiers and click plain.
  - `DisplayXRDesktop.ShellTarget`: the window id of input for the desktop shell (top bar / taskbar, dock, desktop, GNOME overview, keys with nothing focused), only when the app asks for it per action.
  - `SetClipboardText(text)` and `GetClipboardText()` (`Task<DesktopClipboardResult>`; "" when the clipboard holds no text), in submission order with the other actions, under the CONTROL consent; `DesktopControlCapabilities.Clipboard`. At most `MaxClipboardTextBytes` (1 MiB of UTF-8): a longer set, an empty text or one with a NUL fails before anything is sent; a longer clipboard fails the get (never cut). The clipboard text never reaches a log, and `DesktopClipboardResult.ToString()` prints only its size.
  - Native: `DxrDesktopAction.modifiers` takes the former `reserved` slot (same 64-byte layout); `dxr_prov_desktop_submit` returns `DXR_DESKTOP_E_NO_V3` untried for v3 action types, the shell target and modifiers unless the runtime advertised spec v3; new `dxr_prov_desktop_spec_version` and `dxr_prov_desktop_clipboard_text`. `displayxr_extensions.h` mirrors the runtime header at spec v3 (static_asserts on the modifiers struct). Unit tests cover the v3 marshalling and the v2 gate.

### Changed
- **Every `xrPollEvent` call now goes through one lock (all platforms).** A thread waiting on a blocking capture polls the runtime's event queue itself. It handles desktop-control events and hands every other event back, in order, to the regular poller (the graphics thread on Windows and Linux, the main thread on macOS), which dispatches it before it polls again. Session-state, rendering-mode and MCP events are therefore still handled on the same thread as before, and no later. Without a blocking capture the lock is never contended. On macOS only the main thread may poll (the runtime's poll drives AppKit), so a worker thread there waits for the main thread's own poll.

## [2.29.0] - 2026-10-21

Screen capture binding for `XR_DXR_desktop_control` spec v2 (#387): `RequestAccess` with the Capture scope, `CaptureAsync` / `CaptureDesktopAsync` / `CaptureWindowAsync`, `CaptureState`, and the Linux consent dialog parented to the app's window. Plus the Linux window-handle follow-ups (#386).

### Added
- **Screen capture for the app's agent (`XR_DXR_desktop_control` spec v2, runtime ADR-056 Amendment 1).** Capture is a second consent scope next to CONTROL; needs a runtime that advertises spec v2 (displayxr-runtime#2259 GNOME, #2260 macOS).
  - `DisplayXRDesktop.RequestAccess(DesktopControlScopes scopes, string reason = null, bool askAgain = false)` asks for CONTROL and/or CAPTURE in one prompt. `askAgain` re-shows the prompt for scopes already granted (GNOME: change which screens are shared; macOS: opens System Settings). Ask for both scopes in the first request: on GNOME a later CAPTURE-only request shows a second dialog that asks about input again.
  - `DisplayXRDesktop.CaptureState` + `CaptureStateChanged`, `IsCaptureAvailable`, and `DesktopControlCapabilities.Capture`.
  - `CaptureAsync(RectInt desktopRect, maxWidth, maxHeight)`, `CaptureDesktopAsync(...)`, `CaptureWindowAsync(windowId, ...)` return a `Task<DesktopCaptureResult>`: status + message on failure; on success the RGBA8 pixels as delivered (sRGB, top row first), `SourceRect`, `FrameTime`, `ImageToDesktop(px, py)`, and `ToTexture2D()` (RGBA32, rows flipped for Unity). `Capture(RectInt)` returns the `Texture2D` directly (null + a warning on failure). A capture never prompts.
  - On a Linux player the consent dialog is parented to the app's window: the request passes `DisplayXRNative.LinuxWindowHandle()` (`wayland:<handle>` / `x11:<hex>`, read right before each request, verbatim) as the parent window. `Request(reason)` gets it too. If the runtime refuses the handle, the request is made again without a parent (the dialog opens unparented) rather than failing.
  - Against a runtime that only advertises spec v1, nothing changes: CONTROL is requested exactly as before (no chained structures), `CaptureState` is `Unsupported`, and captures complete with `Unsupported`.
  - Native: `dxr_prov_desktop_request_scopes`, `_capture_available`, `_get_capture_state`, `_capture`, `_capture_image`; `DxrDesktopEvent` grew to 312 bytes (capture fields appended). `displayxr_extensions.h` mirrors the runtime header at spec v2. Unit tests cover the scope / parent-window chain, capture marshalling, the image fetch, capture events, and the v1-runtime fallback.

### Fixed
- **A desktop action submitted while the XR session was being torn down could stay pending.** The session ends on the graphics thread, and the binding read the session generation after the submit call, so a teardown in between filed the action under the new generation: its task failed only when yet another session started. The generation is now read before the call (captures do the same), so the task completes with "session ended" on the next frame.
- **Linux window handle published atomically (#386).** The X11 window id is scanned into a local and published once with an atomic store, and `displayxr_linux_window_handle` reads it with an atomic load (it may run on any thread while the session thread binds the window); before, the scan wrote intermediate matches straight into the shared value. Docs: on native Wayland the call may wait briefly while a session is starting, and a window only on outputs past the eighth gets no handle (`""`, fails safe). No behaviour change on Windows or macOS.

## [2.28.0] - 2026-10-20

### Added
- **Name the app's window for portal dialogs (Linux, #384).** New export `displayxr_linux_window_handle` with a C# binding `DisplayXRNative.LinuxWindowHandle()` (Linux player builds only). It returns the app's window in the form an xdg-desktop-portal request takes as `parent_window` (RemoteDesktop Start, ScreenCast, Screenshot), so GNOME opens its dialog attached on top of the app instead of wherever a new window lands. The value is `wayland:<handle>` on a native-Wayland player and `x11:<hex>` on an X11 player. Pass it on verbatim.
  - On native Wayland the support library exports the player's window with xdg-foreign (`zxdg_exporter_v2`, vendored from wayland-protocols 1.47). It does this itself, right after it sees the window shown again (the weave enters an output, or the GNOME extension reports the window mapped). It never exports a hidden window, because doing so is a protocol error that would end the player's connection. The call only reads that cached handle: no request and no round trip, so it is safe from any thread.
  - The handle is `""` when there is none: on Wayland from the moment the compositor drops the export (the window was hidden) until the window is shown again, and on X11 before a session has bound the window.
  - The Wayland library and the main plug-in must match again (`DXR_WL_LIB_ABI` 6 -> 7). They always ship together.

### Fixed
- **An app can move its own window again and again on native Wayland (#382).** `displayxr_set_overlay_position` counted against the cap that stops a fight with a compositor that keeps placing the window elsewhere. That cap only reset on a (re)map or resize, so after the start-up placement an app could move its window just twice. Later requests were dropped with "the compositor keeps placing the window elsewhere". The correction budget now resets whenever the app asks for a new place. Repeated requests for the same place still share one budget, so the cap still ends a real fight.
- **A failed `DisplayXRMcp` tool call reaches the agent with its message (#381).** When a handler threw (e.g. `unknown behavior 'nope'`), the agent got a bare `-32000 "tool handler failed"` JSON-RPC error. A failed call is now submitted as `{"isError":true,"error":"<message>"}`, so the message gets through the runtime. This covers handler exceptions, "no handler" after a domain reload, a full call queue and oversized arguments. MCP's `result.isError` is also set when the runtime's `displayxr-mcp` is v0.5.6+ (displayxr-runtime#2239/#2243). Older runtimes carry the flag only inside the payload.

### Documentation
- `activate_window` on Linux (#374): DisplayXR GNOME extension v17 gives an app focus only when the user's latest key press or click went to that app and the user has not left it since. Otherwise GNOME only flags the window as wanting attention, and a minimized window stays minimized. The C# and C docs no longer promise focus every time, and the `window activate: refused` log line says why a request was refused. The plug-in's behaviour is unchanged.

## [2.27.0] - 2026-10-16

### Added
- **App-registered MCP tools for AI agents (`XR_DXR_mcp_tools`).** New `DisplayXRMcp` API: an app registers its own verbs (`RegisterTool(name, description, inputSchemaJson, handler)`, sync or async) and any MCP client — Claude, a voice assistant, a test script — can call them through the runtime's per-app MCP server, without the app linking an MCP library or opening a port. `SetAppId` names the app (= its `.displayxr.json` manifest `id`); tools appear as `<app-id>__<tool>` through `displayxr-mcp --target workspace`.
  - Handlers run on Unity's main thread (drained every `LateUpdate` by the provider driver); throw to fail a call. The runtime fails a call after 5 s, so long work should start and return.
  - The app id and tools are stored natively and re-applied on every session (re)start; they may be registered before the session exists.
  - All strings cross the native boundary as UTF-8 bytes, so non-ASCII descriptions, arguments and results (e.g. Chinese) survive on Windows, where default `DllImport` marshalling uses the ANSI code page.
  - Inert — `DisplayXRMcp.IsAvailable` false, registration stored but not applied — on a runtime without the extension or a machine with the MCP capability off (Windows: the DisplayXR MCP Tools installer; Linux: `~/.config/displayxr/capabilities/mcp/Enabled` = `1`; any OS: `DISPLAYXR_MCP=1`).
  - Native: `displayxr_provider_mcp.{h,cpp}` (`dxr_prov_mcp_*` exports) + `native~/tests/mcp_tools_test.cpp`, run in CI against a fake runtime.
- **Desktop control for the app's AI agent (`XR_DXR_desktop_control`, runtime ADR-056).** New `DisplayXRDesktop` API: list windows (`ListWindows`), find what is under the pointer or a point (`TryGetPointer`, `TryPick`), read UI text (`GetTextAt`), and operate windows and input — `Activate`, `MoveResize`, `Minimize`, `Restore`, `Maximize`, `Close`, `TypeText`, `PressKeys`, `MovePointer`, `Click`, `Drag`, `Scroll` — each returning a `Task<DesktopActionResult>` (Success / Refused / NotGranted / WindowLost / Unsupported / Failed + message + raw `XrResult`).
  - The consent belongs to the app: `Request(reason)` triggers the OS's own prompt for this app (macOS Accessibility, the GNOME RemoteDesktop portal, a DisplayXR dialog on Windows); `State` / `StateChanged` follow it. The runtime's safety layer waits for the user to be idle and verifies the target window before every keystroke or click — `Activate` a window before typing into it.
  - Coordinates are desktop coordinates (Windows physical virtual-desktop px, macOS global points, GNOME logical px), not Unity screen coordinates.
  - Completions are delivered on the main thread from the provider driver's `LateUpdate`; a session end completes every pending action as Failed ("session ended"). Inert (`State` = Unsupported) on a runtime without the extension or an older native plug-in.
  - Never expose these operations through `DisplayXRMcp` tools: any local process can call an app's MCP tools.
  - Native: `displayxr_provider_desktop.{h,cpp}` (`dxr_prov_desktop_*` exports, blittable structs, UTF-8 strings) + `native~/tests/desktop_test.cpp`, run in CI against a fake runtime.

## [2.26.2] - 2026-10-16

### Added
- Native-Wayland player: the app can keep its own window above other windows, bring it to the front with focus, and minimize and restore it, through the DisplayXR GNOME extension (version 15+). These are what an app does to its own window with EWMH on X11, and a Wayland client has no protocol for them.
  - New Linux-player exports, with C# P/Invokes in `DisplayXRNative` (Linux player builds only, like the other `displayxr_linux_*` imports): `displayxr_linux_window_state_caps()` (bit 1 keep above, 2 activate, 4 minimize, available now), `displayxr_linux_set_keep_above(int)`, `displayxr_linux_activate_window()` (restores a minimized window and switches workspace too), `displayxr_linux_set_minimized(int)` (0 restores without focus), and `displayxr_linux_window_state()` (bit 1 kept above, 4 minimized, as the extension reports it — also what the user changed from the dock or the window menu).
  - All asynchronous; the result is logged (`[DisplayXR-WL] window keep above on: done|refused`). Activate and minimize are actions: sent now or not at all. Keep-above is window state: remembered (also before the first session, and still applied after a session ends) and sent until the extension confirms it — again after a refusal (screen locked, the user dragging; 1 s, 2 s, … 30 s apart), and whenever the window is shown anew (recreated, a new session, the extension came back). Setting the same value again is a no-op, so an app may set it every frame.
  - In X11 mode the exports do nothing (`window_state_caps` 0, `window_state` -1): the app's own EWMH calls work there. Windows and macOS are unchanged. `DisplayXRTransparentOverlay.alwaysOnTop` is still Windows-only; it does not turn keep-above on under Wayland.
  - The Wayland library and the main plug-in must match again (`DXR_WL_LIB_ABI` 5 -> 6); they always ship together.

### Changed
- Native-Wayland player (#367 follow-up): the player's opaque region is cleared when the capture layer has actually made the player's swapchain present alpha (a transparent overlay app on a surface that supports `PRE_MULTIPLIED`), instead of when the session is transparent. SDL's opaque claim is wrong exactly when that swapchain carries alpha, whatever the weave is. The log line is now `the player's window is kept non-opaque (it presents alpha)`. The Wayland library and the main plug-in must match again (`DXR_WL_LIB_ABI` 4 -> 5); they always ship together.

## [2.26.1] - 2026-10-14

### Fixed
- Native-Wayland player, transparent overlay app (#367): earlier frames no longer pile up around the avatar, and the desktop shows behind the window instead of black, on a display whose weave is not opaque (sim-display).
  - Unity's SDL declares its whole window opaque (`wl_surface.set_opaque_region`) when it creates it and again on every configure. The compositor then paints nothing behind the window, so wherever the weave is transparent the screen kept what it showed before. The Leia weave is opaque (the desktop baked in), so it never showed there.
  - While a transparent weave is up, the plug-in clears the player's opaque region every frame (`the player's window is kept non-opaque (transparent weave)`, logged once). Opaque apps, X11, Windows and macOS are unchanged.
- macOS package contents (#370): the `.tgz` now ships the CI-built `displayxr_unity.bundle`. The release and package jobs extracted the macOS artifact next to the bundle instead of into it, so earlier packages (since at least v2.25.3) carried the committed bundle plus a stray `Runtime/Plugins/macOS/Contents/MacOS/displayxr_unity`; CI now fails if that stray `Contents/` appears again.

## [2.26.0] - 2026-10-14

### Added
- Depth-aware cursor (`XR_DXR_cursor_depth`, DisplayXR/displayxr-runtime ADR-046): opt in with `DisplayXRCursorDepth.Enabled = true` or a **DisplayXR Depth Cursor** component. Over content that pops out of the display, the runtime draws the cursor in stereo just in front of it and the OS cursor is hidden; elsewhere the plain OS cursor stays. `Source = Auto` (default) reads Unity's own scene depth under the cursor (a small async readback of the camera depth texture; URP's camera Depth Texture is switched on while the cursor is enabled; HDRP always; BiRP in deferred, or forward when the camera already renders depth) and falls back to the runtime's measured disparity elsewhere (runtime v2.39.0+). Also `Depth`, `Measured`, `Physics` (footprint raycast against colliders) and a per-frame `SetHitPoint`. Needs runtime v2.36.0+; older runtimes keep the plain cursor. Off by default, no cost unless enabled. See `docs~/architecture/cursor-depth.md`.

### Fixed
- Depth-aware cursor on Linux native Wayland (#365, thanks Byungju Lee): with an app 3D zone on a scaled output the pointer is mapped in client px (it used to land at half its position and never lift); the runtime-drawn cursor is sized like the OS cursor (`XCURSOR_SIZE` at the output scale; runtime v2.44.0 draws the theme cursor at the right size); no second cursor at the silhouette edge (the Wayland library reports pointer enter/leave, `DXR_WL_LIB_ABI` 3 -> 4).
- Depth-aware cursor in Linux X11 mode (#366, thanks Byungju Lee): no second cursor at the silhouette edge — the provider checks the X pointer against the installed input region and drops the request outside it.

## [2.25.3] - 2026-10-14

### Fixed
- Native-Wayland player (#361 follow-up): a window size the player drops or reverts is now asked for again.
  - When the compositor moves the window while the player is resizing it, Unity can apply the requested size and reset it within the same frame. Seen when a restore lands on the 3D panel after a monitor-layout change, with the DS1 left of the laptop at 150 %. The per-frame poll then never saw the size change, the plug-in kept treating the request as in progress and never asked again, and the window stayed at its old logical size (900x725 px on the DS1 instead of the saved 1200x966).
  - The plug-in now checks each size it hands to the player 1 s later. If the window does not have it, it logs `the player did not keep the WxH it was sent: …` and asks again, at most twice per app request as before.
  - The Wayland unit test covers the check (`dxr_wl_sent_size_outcome` in `native~/displayxr_linux_wayland_place.h`). X11, Windows and macOS are unchanged.

## [2.25.2] - 2026-10-13

### Fixed
- Native-Wayland player (#361): a window restored at a position saved under another monitor layout no longer stays on the laptop panel.
  - A position the app sets with `displayxr_set_overlay_position` just after start (until 3 s after the window is first shown, and only until the user moves it) is converted back to stage coordinates with the same XWayland scale `displayxr_get_overlay_position` saves with. If it does not lie on the 3D panel, it is ignored and the window is centred on the panel (`saved position (x,y) is outside the 3D panel's rect — ignoring, centring on HDMI-1`). A saved position on the panel is still honoured.
  - A move to the 3D panel (`DisplayXRTargetDisplay`) is now verified. About 350 ms after each placement the plug-in reads the window back through the GNOME extension (`GetWindows`, its monitor rect). If the window is not on the panel, the plug-in moves it again, up to 3 times (about 1 s), and logs `placement verified: LANDED …` or `… NOT on the panel after N tries …`. A user drag ends the verification.
  - At the end of a right-drag the log names where the window was left and the X root position `displayxr_get_overlay_position` now reports, i.e. the value an app saves.
  - X11, Windows and macOS are unchanged.

### Added
- Linux CI runs the native unit tests (`ctest`). The first one covers the Wayland placement arithmetic (`native~/displayxr_linux_wayland_place.h`).

## [2.25.1] - 2026-10-12

### Fixed
- macOS/Metal colour washed out on the format-honest Metal compositor (#358, DisplayXR/displayxr-runtime#1901, ADR-044): every swapchain that holds encoded bytes is now `_SRGB` on Metal — the primary layer and extra 3D zones of a Gamma project (Unity renders through a UNORM view of the image, so the bytes land unconverted), and the window-space UI / Local2D canvases (the overlay blit copies raw bytes through a view of the destination in the canvas RT's format). Linear projects' primary layer was already `_SRGB`; their zones stay UNORM (linear values). Correct on older Metal runtimes too (they read `_SRGB` as raw bytes); `DXR_SWAPCHAIN_ENCODING=unorm` restores the old choice for A/B.
- Linux X11 player (#360, #266): a first-run window (no saved position) now stays on the 3D panel. `displayxr_resize_overlay` sends `_NET_MOVERESIZE_WINDOW` with the size fields only; it used to resend the client's tracked origin, which lags a frame behind and undid a `move_to_display` issued just before, putting the window back on the laptop.

## [2.25.0] - 2026-10-08

### Added
- Linux launcher (#356, DisplayXR/displayxr-runtime#1831): a Linux build now writes `<name>.sh` next to the player; point the app's `.desktop` `Exec=` at it. At launch it starts the player as a native Wayland app (`-force-wayland`) when on a GNOME Wayland session with the DisplayXR GNOME extension (window drag capability), runtime ≥ 2.28.0 and a Vulkan loader, otherwise under X11. Transparent overlay apps also get `-popupwindow`. `DISPLAYXR_LINUX_BACKEND=wayland|x11` forces one; arguments pass through. Built on Windows, the script must be `chmod +x`'d on the Linux box.

### Fixed
- Native-Wayland player (#357): a window mapped at a stale size larger than the panel is resized first and moved once it fits, instead of ending up back on the laptop; moves caused by a resize are undone; size requests are capped at 95% of the destination output so an oversized size is never saved for the next start.

## [2.24.1] - 2026-10-08

### Fixed
- Linux native-Wayland player (`-force-wayland`) hardening (#355, DisplayXR/displayxr-runtime#1831):
  - All GNOME-extension D-Bus calls moved to one worker thread; none on the render thread. Window placement is now an intent enforced when the window is mapped (replaces the 3–5 s position hold); compositor constraints are accepted, user moves followed.
  - Requests on the player's `wl_surface` are made under the capture layer's lock, closing a use-after-free window when the player destroys its surface.
  - Works without the DisplayXR GNOME extension (KDE/wlroots/disabled/locked screen): calls refused immediately, availability followed via `NameOwnerChanged`, window placed when it comes back.
  - Coordinate spaces: layout mode read from the extension (v11+) and cross-checked; output transforms honoured; X root ↔ stage conversion uses the runtime's panel rect; `BeginPointerDrag` only with the drag capability.
  - Window size keeps device px across scale changes (no 4/3 growth moving from a 133% laptop to a 200% panel).

### Added
- `displayxr_linux_overlay_position_known()` (Linux): says whether `displayxr_get_overlay_position` returned the current position or the last known one, since (0,0) is a legitimate position.

### Changed
- The VkInstance kept alive per native-Wayland session (driver crash at exit otherwise) is now held and counted in the log.

## [2.24.0] - 2026-10-07

### Added
- Native-Wayland Linux player support (`-force-wayland`) (#354, DisplayXR/displayxr-runtime#1831): weave into a sub-surface of the player's own window via `XR_DXR_wayland_surface_binding` (runtime ≥ 2.28.0), correct 3D at fractional scaling (wp_viewporter + wp_fractional_scale_v1), click-through, drag/move/position via the DisplayXR GNOME extension. Wayland code ships in a separate `libdisplayxr_unity_wayland.so`, dlopened only for a native-Wayland player; the main plugin does not link libwayland. A capture Vulkan explicit layer is armed only under `-force-wayland` and disarmed once Unity's device is up. X11, Windows and macOS paths unchanged.

### Changed
- New `DisplayXRManifestSettings.transparentOverlay` (default off): on a native-Wayland player, only builds marked as transparent-overlay apps present their window with premultiplied alpha. Transparent Linux apps that run under `-force-wayland` must tick it. (X11 unaffected.)

## [2.23.0] - 2026-10-06

### Added
- **Linux: window size, position, keyboard resize and close request (#332, PR #353).** `displayxr_get_overlay_size`, `displayxr_get_overlay_position` / `displayxr_set_overlay_position`, `displayxr_resize_overlay` and `displayxr_consume_overlay_close_request` now exist on Linux, and their C# bindings are enabled for Linux players, so app window controls (keyboard resize, saving and restoring window size and position) work there. They act on Unity's own X11 window: the weave window (transparent overlay or opaque child) follows it every frame, and the provider's reconcile resizes the swapchain. The getters answer from the per-frame tracking (no X round trip). Move and resize use `_NET_MOVERESIZE_WINDOW` on the main-thread X connection under its mutex. Resize keeps the origin and clamps to a 200 px minimum, as on Windows. The close request is always 0 on Linux, because the window manager's close reaches Unity's own window, which quits by itself. Windows and macOS are unchanged.

## [2.22.0] - 2026-10-05

### Added
- **Linux: move the window onto the 3D panel (#266, PR #352).** `DisplayXRTargetDisplay` / `DisplayXRProvider.MoveWindowToDisplay` now work on Linux (X11/XWayland). On Linux the runtime reports the panel's desktop rect through `XR_DXR_display_info` v18 in X root coordinates; the provider now stores its extent too, falling back to the panel's native pixel size on a v16 runtime. The plugin centres Unity's window on the panel with `_NET_MOVERESIZE_WINDOW` (client origin, StaticGravity, clamped), with the same gating as Windows: no move without a reported origin, none onto an unconfirmed fallback rect, and none when the window is already on the panel. It runs on Unity's main thread on the main-thread X connection under its mutex, never the connection the runtime borrows. In transparent mode the overlay follows. Opt-in: only apps using these APIs are affected, and Windows and macOS are unchanged.

### Changed
- **Correction to the 2.21.0 notes:** they said Local2D canvases were "encoded twice". That held only for window-space UI. At the time the runtime flattened Local2D layers as an sRGB passthrough on every in-process backend, so Local2D was never washed out; 2.21.0's switch of Local2D to `_SRGB` was correct but had no visible effect then. Runtime v2.26.0 (DisplayXR/displayxr-runtime#1809) makes Local2D format-honest. Plugin ≥ 2.21.0 is unaffected (verified on the panel), but Unity builds on an older plugin now show washed-out Local2D (and 3D, in Gamma projects) and should be rebuilt on ≥ 2.21.0.

## [2.21.0] - 2026-10-02

### Fixed
- **Colour no longer washed out on format-honest runtimes (#347, PR #348).** Since runtime v2.21.0 (D3D11), v2.21.1 (D3D12) and v2.21.7 (Vulkan) the runtime treats a UNORM swapchain as LINEAR and sRGB-encodes it (runtime ADR-044 / INV-4.6, pinned by the OpenXR CTS). The plugin put already-encoded bytes into UNORM swapchains: the primary layer of every Gamma-colour-space project, and every window-space UI / Local2D canvas in all projects. The bytes were encoded twice, giving lifted blacks and desaturated colour. On a format-honest runtime the swapchains are now `_SRGB`. A Gamma project renders into the UNORM sibling and the encoded bytes are copied in raw (CopyResource / CopyTextureRegion / vkCmdCopyImage). A Linear project keeps encoding on store. The runtime version comes from `xrGetInstanceProperties`, falling back to the `'vX.Y.Z'` tag in `runtimeName` because Linux runtimes report 1.6.0 (DisplayXR/displayxr-runtime#1790). The runtime's `DXR_COLOR_LEGACY_UNORM_ENCODED=1` hatch is honoured. Metal and older runtimes are byte-identical to before. Verified on the Windows Leia panel (D3D12, D3D11; Gamma and Linear) and on Linux/Vulkan (DS1).
- **Window-space UI no longer squeezed in transparent-overlay apps (#291, PR #349).** `DisplayXRWindowSpaceUI` derived its RT aspect from `Screen.*`, which in a transparent-overlay app is Unity's own cloaked window at whatever size Unity persisted. It was seen at 3872x2248 and 512x728 next to an 808x1280 overlay, and it grows by the frame size each run. The provider now publishes the composited window size it sizes the eyes from, as a cached value (`dxr_prov_get_composited_size`), never a live window query from the main thread. Window-space UI prefers it over `Screen.*`. **New API:** `DisplayXRWindowSpaceUI.TryGetWindowPixelSize`, the frame HUD rects are fractions of. Apps that lay out HUDs or map the pointer onto them should use it instead of `Screen.*`.
- **Windows: HUDs no longer clipped by the click-through silhouette (#350, PR #351).** `SetWindowRgn` is a visual clip as well as a hit mask, so window-space layers outside the avatar's silhouette were cut away. A semi-transparent HUD backdrop clipped that way read as a dark "halo" around the avatar. Live window-space UI slots are now unioned into the overlay region, using the full-window frame the runtime compositors use. Hidden HUDs are excluded, and static ones don't cause per-frame region updates.
- **Vulkan: no crash on session stop or quit (#345).** The enable2 `VkDevice`/`VkInstance` were destroyed before `xrEndSession` while the runtime's repaint thread was still presenting on them. They are now destroyed after `xrDestroySession` (DisplayXR/displayxr-runtime#1779).
- **Overlay canvases no longer bleed into each other, and window-space UI is no longer blank under the URP foreground clip (#342).** Each Local2D / window-space UI canvas gets its own stage (`DisplayXROverlayStage`). Window-space UI zeroes the foreground-clip global around its own camera.

### Added
- **Linux: transparent-overlay click-through and right-drag move (#332, PR #346).** The Windows click-through exports now exist on Linux as an XShape input region on Unity's window (silhouette mask, AABB, surround rect/mask, plus live HUD slots). Unity's window is undecorated while cloaked, with its geometry restored, and kept above. Right-drag moves the window via `_NET_MOVERESIZE_WINDOW`.
- **Vulkan: Local2D and window-space UI layers (#336, PRs #337, #339).** Filled through a plugin render event that copies into an external-memory overlay bridge on Unity's command buffer. Includes an `xrEndFrame` guard that disables wsui if a frame carrying it is rejected.
- **Several window-space UI layers at once (#336, PR #341):** up to four `DisplayXRWindowSpaceUI` slots, composited in slot order. Previously only the last registered one showed.
- **`DisplayXRLocal2D.renderScale` (#340):** render the canvas at the size it is shown.

### Changed
- Linux pointer position and delta from `DisplayXRTransparentOverlay` are rounded to whole pixels, like macOS (#344). Docs and comments follow-ups from the #341–#343 review.

## [2.20.1] - 2026-10-01

### Fixed
- **Linux: `displayxr_is_our_process_foreground` is now exported (#332, PR #335).** It existed only on Windows and macOS, so on Linux every call threw `EntryPointNotFoundException`; callers (`DisplayXRInputController`, app HUDs) caught it and assumed "foreground" — always focused, and one exception per caller per frame. The Linux version compares the root window's EWMH `_NET_ACTIVE_WINDOW` with Unity's window by XID (it never reads properties off the foreign active window, which could be destroyed mid-request and raise a fatal `BadWindow`), uses its own X connection rather than the one the runtime borrows for its Vulkan surface, caches the answer for 50 ms, and fails open (answers 1) when it cannot tell. Under XWayland a focused native Wayland window correctly reads as "not us".

### Changed
- **Linux transparent overlay: the un-cloak of Unity's window is logged on its own line (#332, PR #334).** `Unity's window 0x… un-cloaked (visible again)`, and the cloak site documents why the cloak cannot outlive the session on Linux: it is set only at LifecycleStart and cleared only at LifecycleStop, and every session failure after the cloak returns failure from GfxStart, which Unity answers with LifecycleStop (verified with a broken runtime manifest). Unlike Windows, there is no pre-LifecycleStart cloak, so no #295/#296-style backstop timer is needed. No behaviour change.

## [2.20.0] - 2026-09-30

### Added
- **Linux transparent overlay (#332, PR #333).** A transparent app on a Linux player now floats over the desktop as it does on Windows. `DisplayXRTransparentOverlay.RequestTransparentSession()` now forwards the request on Linux players (it was compiled out, so the provider logged `transparent requested=0`), and when transparency is requested the weave window is a 32-bit ARGB override-redirect **top-level** parked over Unity's client area (a child of Unity's 24-bit window cannot carry alpha). It takes an empty XShape input region so clicks fall through to Unity, Unity's own window is cloaked with `_NET_WM_WINDOW_OPACITY` ≈ 1/255 (0 would make mutter drop it from picking), and it follows Unity's root-space origin/size every frame. Falls back to the opaque child when there is no compositing manager, no 32-bit visual, or no `libXext`, and logs why. New Xlib/XShape entry points are `dlsym`ed, so there is still no X11 build dependency. The Linux editor keeps an opaque session. Click-through and window drag are follow-ups in #332.

### Fixed
- **Linux runtime discovery follows the OpenXR loader search order (#330, PR #331).** With `XR_RUNTIME_JSON` unset, Linux only checked `/usr/local/share/openxr/1/active_runtime.json`, so the runtime `.deb`'s `/etc/xdg/openxr/1/active_runtime.json` was never found. Native (`ps_find_linux_active_runtime`) and managed (`DisplayXRRuntime.FindLinuxActiveRuntime`) now search `$XDG_CONFIG_HOME` (default `~/.config`) → each `$XDG_CONFIG_DIRS` entry (default `/etc/xdg`) → `/etc` → `/usr/local/share` (legacy). The Editor Runtime Status panel gains a Linux branch showing where the manifest was found. `XR_RUNTIME_JSON` still takes precedence; Windows/macOS resolution is unchanged.

## [2.19.4] - 2026-09-18

### Changed
- **The projection layer's view count now comes from the ACTIVE rendering mode at submit, not from the swapchain-create latch.** `displayxr-runtime#1486` tightened `xrEndFrame`: under `XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO` — which is what this provider begins with, and stays on, because Unity's stereo topology is fixed at 2 — a projection layer must carry exactly 2 views, or 1 **only** while the active rendering mode is itself 1-view (and the instance enabled `XR_DXR_display_info`, which the provider always does). A 1-view submission in a 2-view mode is now `XR_ERROR_VALIDATION_FAILURE` where the runtime used to silently flat-blit it. The provider derived that count from `s_ps.sc_view_count`, a shadow of the mode latched when the swapchain was created and refreshed only by `ps_reconcile_primary()` — a refresh that is skippable and can lag: it early-returns on a zero-size target (minimised window, unresolved zone rect) *before* it ever compares the view count, `dxr_prov_reconcile_size()` returns early while a frame is begun, a failed swapchain recreate leaves the stale value in place, and on macOS the mode event is polled from the main thread (`DisplayXRProviderDriver.LateUpdate`) while submit runs on the render thread. So a 2D→3D flip could leave a 1-view submission outliving its 1-view mode. `dxr_prov_submit_frame` now reads the active mode directly and clamps to the slices actually allocated (`arraySize`, always 2), so **2 — always legal — is the failure direction and a 1 is emitted only while the mode says 1-view**. Raising the count is safe content-wise: `GfxPopulateNextFrameDesc` fills both SPI slices / both MultiPass passes every frame whatever the mode, so slice 1 is never stale. A count/latch disagreement logs once (capped at 8 lines, never per frame). No behaviour change in the steady state of either mode.
- **`native~/displayxr_extensions.h`: `XR_DXR_DISPLAY_INFO_SPEC_VERSION` 12 → 19**, and the hand-written mirror now carries `XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR` (`1004999212`) with a note that the provider deliberately does **not** use it — Unity's topology is fixed at 2 views, so `PRIMARY_STEREO` is the right type and now reports exactly that. Documentation value only; nothing compiles against the constant today, and a future N-view/quilt path (ADR-007) is the only consumer it anticipates. The mirror is otherwise complete for everything the provider references — audited by diffing every `XR_*_DXR` identifier used in `native~/` against what the header defines.

### Compatibility
- **⚠️ Requires DisplayXR Runtime `v2.17.1` or newer.** The view-count fix above narrows the
  window in which the provider can submit a 1-view projection layer, but it cannot close it
  entirely — the active mode can still flip between the provider reading it and the runtime
  validating the submission. `displayxr-runtime#1528` (shipped in runtime `v2.17.1`) adds the
  mode-switch grace on the runtime side that absorbs that last frame. Against an older
  runtime a 2D→3D toggle can still surface `XR_ERROR_VALIDATION_FAILURE` at `xrEndFrame`.

### Notes
- Verified on **Windows** against runtime `v2.17.1` (#329, legs 1–4): **0 rejected frames**
  across repeated 2D→3D mode toggles.
- **Not tested:** the **Leia SR** arm (hardware weaving plug-in) and **macOS**. The macOS
  `.bundle` was rebuilt for this release but has had no runtime verification pass.

### Known limitations
- `displayxr-unity-samples#17` — a sample-side V-cycle can re-request a **>2-view** mode that
  the runtime denies (Unity's stereo topology is fixed at 2 views, so no provider-side change
  can satisfy it). Cycling past the denied mode is harmless; the sample simply stays on the
  last mode the runtime granted.

## [2.19.3] - 2026-09-15

### Fixed
- **D3D11 + Linear color space: black panel, then a crash inside the NVIDIA D3D11 driver (#326).** A Linear project takes the sRGB swapchain path (`dxr_prov_set_color_space_linear` → `want_srgb`), and the D3D11 zero-copy MultiPass path then allocated its per-eye bridge textures with that same concrete format, `R8G8B8A8_UNORM_SRGB`. But the runtime hands its swapchain images back as `R8G8B8A8_TYPELESS`, so submit ended up calling `CopySubresourceRegion` with an `_UNORM_SRGB` source against a TYPELESS destination — which faults inside `nvwgf2umx`, taking the player down, with a black panel on the frames before it goes because the eye content never reaches the swapchain image. The per-eye bridge is now allocated as the **TYPELESS parent** of the swapchain format: same format family, so the copy is trivially legal, and TYPELESS is also what D3D11 requires of a resource that has to carry the sRGB render-target view Unity builds for an eye texture declared `kUnityXRRenderTextureFlagsSRGB`. Gamma projects are unchanged (28 and 29 share that TYPELESS parent), and D3D12 was never affected — it uses the own-device shared bridge rather than this same-device copy. Scoped to the eye targets only: `ps_sc_dxgi_format()` is untouched, so the swapchain itself, wsui, Local2D and the zone layers keep the concrete formats they have always used. The editor own-device NT-handle bridge (`ps_alloc_shared_tex_d3d11`) is deliberately left alone. Contributed by Byungju Lee.

### Changed
- Documentation: the depth-budget content mask is the **unclipped** silhouette, not the click-through region (`displayxr-runtime#1470`, spec v4) — the plugin is v4-correct by construction because the shared producer rasterises pre-clip geometry with the far plane defeated, never a post-clip alpha readback (#325).

## [2.19.2] - 2026-09-14

### Fixed
- **Every dev build launched by the shell rendered a black tile (#322).** The post-build processor wrote both manifest bodies — the `<exe>.displayxr.json` sidecar next to the player and the registered `%LOCALAPPDATA%\DisplayXR\apps\*.displayxr.json` — without `"engine_render_gated": true`. The shell launches a 3D app `SW_HIDE` unless that key says the engine gates rendering on a shown window, and Unity does: a hidden player keeps acquiring, releasing and `xrEndFrame`-ing the swapchain with a perfect-looking session while the eye slices stay black. Only the `displayxr-unity-samples` NSIS installer added the key by hand, which is why an installed sample worked and a fresh build of the same scene did not. The processor now emits the flag unconditionally in both bodies — it only ever writes manifests for Unity players, and the flag is harmless on the launcher path. Nothing else about the JSON shape or field order changes.
- **The Window-Space UI overlay was squeezed under the shell whenever the workspace tile's aspect differed from the player window's (#323).** `DisplayXRWindowSpaceUI` derived the live panel aspect from `Screen.width`/`Screen.height`, but under the shell Unity's main window is launched minimized and never follows the tile — so `Screen.*` stayed frozen at the launch size while the **eye** swapchain tracked the tile (the provider re-polls the tile canvas every reconcile). The overlay RT was therefore never re-created, and the runtime's stretch into the fractional panel rect stopped being the identity: the tuning panel's text came out horizontally squeezed in a narrow tile. The provider's tile canvas is now exposed to managed code as `displayxr_get_render_canvas_size` and preferred over `Screen.*` in shell mode; the existing settle logic handles tile drag-resizes exactly as it handles window resizes. One log line records which size source is in use (`wsui: panel size source = …`). Standalone runs and every non-shell path are unchanged — the export returns 0 there and `Screen.*` is used as before.

## [2.19.1] - 2026-09-07

### Fixed
- **Window-Space UI and Local2D rendered the canvas too dark in Linear projects (#320).** Both components create their offscreen canvas RenderTexture, and both hardcoded it to `B8G8R8A8_UNorm` regardless of color space — so Unity performed no encode on store and a Linear project's linear UI values were presented as if already sRGB. The overlay counterpart of the present-path swapchain fix (#229): the same missing linear→sRGB encode, one path over. The format is now `B8G8R8A8_SRGB` for Linear projects and unchanged (`_UNorm`) for Gamma, so the blast radius is Linear-only. The `_SRGB` variant shares the UNORM bit layout, so the raw `CopyTexture` into the bridge and the native swapchain — the reason BGRA8 was pinned in the first place — stays valid. Scene view was always correct because it does not go through the overlay RT, which is what localised the bug; measured on a Leia SR panel, the UI mid-tones move from luminance bucket 64–127 to 128–191 while white and background stay put. Contributed by Byungju Lee.

## [2.19.0] - 2026-09-06

### Added
- **Background-aware foreground clipping — `XR_DXR_depth_budget` (#318).** A transparent overlay used to throw away *every* pixel behind the display plane: content behind the plane carries positive disparity while being drawn *over* desktop pixels at zero disparity, and the eyes can't reconcile "it covers the icon" with "it is behind the icon". But that contradiction needs a background with a **horizontal** depth cue right there — text, icons, window edges. Over a plain wall of colour, a vertical gradient or horizontal stripes there is nothing to disagree with, and the rear of the model looks fine. The runtime now measures the desktop behind the app (off the capture the display's plug-in already takes for transparency) and publishes a ramped, advisory **rear depth budget**; the provider chains it on `XrViewState` at every `xrLocateViews` and adds it to the per-eye foreground far. So with an empty desktop behind it the avatar's back **grows in** after ~0.4 s, and when a text window moves behind it the clip **slides shut** in ~0.15 s. `foregroundOnlyClip` is unchanged as the app's opt-in — the budget only decides how much rear volume that clip currently allows.
  - **Honours both clip paths.** BiRP takes it through the native per-eye far (`dxr_prov_get_eye_clip`); URP's `DisplayXR/ForegroundClipURP` gets it as the new `_DXRRearOffset` global, because its shader derives each eye's display-plane distance itself (per eye *and* per zone) rather than taking ours. HDRP has no foreground-clip pass and is unaffected.
  - **`DisplayXRContentBounds`** — a new component for the content root (the avatar, the model). It unions the world bounds of its renderers each frame and hands the box to the provider, which projects it through every eye and reports the union as `XrContentBoundsDXR` on `xrEndFrame`, so the runtime measures only the desktop **behind the content**. Without it the runtime judges the whole window — an empty Notepad's own menu and status bars measure a cue of 0.93 and keep the budget shut even when the avatar is in the far corner. Strongly recommended for any transparent overlay; purely a hint, and every failure path (a corner behind an eye, a box that clamps off-canvas) falls back to the whole canvas rather than to "neutral".
  - **The silhouette, not a box around it (`XrContentMaskDXR`, spec v3).** A rectangle around a character is roughly three times its area, so most of what the runtime measured was background the model never covers — and any horizontal structure in that surplus closed the clip. Against a runtime advertising spec version 3 the provider now chains the app's **content occupancy mask**: `DisplayXRTransparentOverlay` already renders the silhouette per eye, unions L+R, and reads it back for `SetWindowRgn`, and that mask is already normalised to the window client rect — exactly the grid the extension wants — so the whole producer is one call in the existing readback callback and **no app needs any change**. **The two artefacts are not the same thing in general** — the click-through region is about which pixels were actually *painted* (post-clip alpha is correct for it), while the depth-budget mask must describe the content as it would render at an *unrestricted* budget, or the clip state feeds back into the runtime's measurement and the rear clip oscillates (`displayxr-runtime#1470`, spec v4). They coincide here only because the shared producer rasterises **pre-clip geometry** with the far plane defeated (`DisplayXRSilhouette.shader`), never a post-clip alpha readback — which is why this plugin satisfies v4 by construction. Native copies it, reduces it to at most 256 per side with an **any-coverage** filter (never an average: a thin limb that only partly covers a cell still occupies it), and chains it *beside* `XrContentBoundsDXR` rather than instead of it, so a v2 runtime still gets the rect it understands. Opt out with `DisplayXRTransparentOverlay.reportContentMask`. Runtime precedence: mask → bounds → 3D zones → whole canvas, so every fallback is the conservative direction.
  - **`DisplayXRDepthBudget`** — read-only `State` / `FarOffsetVH` / `CueEnergy` / `RearOffsetWorld` for HUDs, debugging and tests, plus one log line per state change (never per frame). Nothing to wire.
  - **Apply as delivered; do not smooth.** The runtime already time-ramps the value (~300 ms opening, ~150 ms closing), so the plane glides rather than pops; an app-side filter on top fights that ramp for a slower, less predictable plane.
  - **Nothing changes without it.** The extension is enabled only when the runtime enumerates it, and the offset is 0 — clip exactly on the plane, byte-for-byte today's behaviour — on an older runtime, on a runtime whose display processor supplies no background source, or for an **opaque** session. That last case is deliberate: the runtime's transparent flag is fixed at `xrCreateSession`, so a busy-background budget of 0 can arrive for a session that never composites over the desktop, and the app's own state has to win.
  - **Report only what occupies the rear volume.** The region is a *rectangle*, so every extra renderer widens the patch of desktop the runtime judges — and a ground plane or skybox is worse than merely wide: its AABB has corners behind the eye, which cannot be projected, so the provider conservatively falls back to the whole canvas. Measured on the panel, adding a floor quad to the list took a narrowed region straight to `roi=0,0,202,320 (whole preview)`. A rect is the granularity `XrContentBoundsDXR` offers today; it cannot express a silhouette, and a finer channel is a future-spec conversation.
  - **Skinned meshes report their real per-frame bounds** (`tightSkinnedBounds`, on by default). Unity's `SkinnedMeshRenderer.bounds` is the box baked at import to cover the *whole animation set* — for a humanoid that is arms-out, and it stays arms-out however the avatar is posed — so the reported region was a T-pose-wide rectangle around a character standing with its arms down, and busy desktop nowhere near the silhouette closed the clip. The component now sets `updateWhenOffscreen` on the skinned meshes it reports (restoring it on disable). Measured on the panel: `roi` width 163 → 146 of a 202-wide preview, ~68 window px of empty background dropped. Costs a per-frame bounds skin and disables frustum culling on those renderers, which is the right trade for the handful of avatars a transparent overlay shows; turn it off for a scene full of usually-off-screen skinned meshes.
  - **Zoned apps: the bounds are normalised to the app WINDOW, not to the zone** — the runtime's background preview is a downsample of the window's client rect. The provider projects in the zone's view, clamps to `[0,1]` and *then* rebases through the 3D zone rect into window space. The clamp has to come first: a skinned mesh's animation bounds routinely project outside their own frustum, and a negative `v` scaled by the zone rect reaches *above* the zone — into the 2D band of an avatar layout, so the runtime would judge the desktop behind the speech bubble instead of behind the model. Caught on the panel (`roi` top 96 against a zone starting at 119) and fixed before release.

## [2.18.4] - 2026-09-04

### Added
- **"Create Scene Content" button on the Basic Scene and URP Basic Scene samples** (#314). "Scene Setup" set up the Play session, not the scene: content was built in `Start()` and discarded on Stop, so nobody could move a cube or use the layout as a base. The inspector button authors the same cubes, floor and light as real scene objects (selectable, editable, saveable, one undo step), writes a material *asset* per colour into a `Materials/` folder beside the scene (an in-memory material would come back magenta on reload), then removes the setup component. Nothing authored is committed, so the shipped scenes stay pipeline-agnostic; Play without the button behaves exactly as before. Contributed by Byungju Lee.

### Fixed
- **Both basic-scene samples converged at infinity** (#314). `invConvergenceDistance` shipped as `0` — parallel projection — so cubes at 0.3/0.5/1.0 m all read as pure pop-out despite the script's own "at screen plane" / "behind screen" comments. Now `2` (plane at 0.5 m, the mid cube) in the shipped scenes and in both the button and runtime paths, applied only when the value is still 0 so a tuned scene keeps its value. Contributed by Byungju Lee.
- **Four sample scripts had no committed `.meta`** (#313) — `DisplayScene`, `FaceViewer`, `MinimalTransparent`, `TransparentAvatar` regenerated their GUIDs on every import, the same defect that kept the URP sample from having a scene (#308). Pre-emptive; nothing referenced them yet. Contributed by Byungju Lee.

## [2.18.3] - 2026-09-04

### Fixed
- **The URP Basic Scene sample now ships a scene to open** (#308, #310). `Samples~/URPBasicScene/` had no `.unity` file while `package.json` called it "same content as Basic Scene"; following the README instead (empty scene + `URPBasicSceneSetup`) showed cubes in Play and an empty scene on Stop, which reads as a broken import. The root cause was that the sample's scripts had **no committed `.meta` files**, so their GUIDs were regenerated on every import and no committed scene could reference them — the same gap #261 closed for the BiRP sample. `URPBasicScene.unity` is `BasicScene.unity` with one line changed (the setup script's GUID), so camera settings and structure match by construction; both `.meta` files are added; the README's Quick Start opens the scene and says plainly that the content is runtime-built and Play-mode only. Contributed by Byungju Lee.
- **The URP sample README no longer documents a projection fix that was removed in v2.2.0** (#309, #311). The "Off-axis projection fix" section described `KooimaProjectionFixFeature` and two menu items, none of which exist: the provider hands Unity a full per-eye projection matrix, so URP consumes the off-centre frustum natively and there is nothing to wire (and the feature must not come back — it would double-apply the projection). The section is deleted rather than rewritten, the HDRP paragraph loses its back-reference, and the June 2026 SPI experiment record is annotated. Contributed by Byungju Lee.

## [2.18.2] - 2026-09-03

### Fixed
- **The GPU-preference post-build processor no longer clobbers a deliberate per-machine `UserGpuPreferences` entry** (#306, #307). It re-stamped `GpuPreference=2` on every build, which silently broke a hybrid dev box pinned to `=1` to emulate an iGPU-only customer machine (Unity on the iGPU + `DXR_D3D_FORCE_GPU=scanout` on the runtime). An **existing entry is now kept** unless `DisplayXRGpuPreference.Target` is *explicitly* `Discrete`/`Integrated` (the no-settings-asset fallback counts as a default, not a declaration, and defers); an absent entry is written as before (fallback → Discrete for cross-adapter safety on a fresh box; `Auto` → nothing, Windows decides). **A deliberate per-machine pin therefore survives a rebuild by default** — no switch needed while `Target` is `Auto`/unset. The opt-out (`DisplayXRGpuPreference.StampRegistryOnBuild = false` or `DISPLAYXR_GPU_PREF_NO_STAMP=1`) is only for a project whose `Target` is set explicitly and still wants a per-machine override to win. One `[DisplayXR] GpuPreference:` line per build says which branch was taken. Behaviour change to know: `Auto` used to *delete* a leftover entry; it now keeps it (it cannot tell a stale pin from a human's) — a box stamped by an older build may need a one-time manual clear, visible in that log line.

## [2.18.1] - 2026-09-03

### Fixed
- **Transparent overlay: keyboard no longer dies after clicking away and back** (#304). The overlay is `WS_EX_NOACTIVATE`; on a press it foregrounded *itself*, which keeps the process foreground but never activates Unity's cloaked window. That was fine while Unity was still active from launch (the #270 subclass rewrites the deactivation our own overlay causes), but after a real switch to another app — deliberately let through since #270 so the window can be minimised — nothing re-activated Unity: a click back on the avatar gave Unity no `WM_ACTIVATE`, `Application.isFocused` stayed false and every key (WASD, Space, Esc) was dead for the rest of the session, while Alt+Tab, which activates Unity's window directly, restored them. A press now activates **Unity's HWND** (`overlay_claim_keyboard`), falling back to the overlay only if that HWND is unknown or refused; at launch, with Unity already active, it is a no-op. Verified on desktop-avatar with a control: after click-away/click-back the foreground window is Unity's with the fix and the overlay's without it. Field-found on a shipping avatar app; no app-side workaround is needed (one would race the plugin's focus management).

## [2.18.0] - 2026-09-03

### Added
- **`XR_DXR_display_info` v18 — the window move is gated on `isPanelConfirmed`** (#266, #287). The provider now chains the runtime's v18 `XrDisplayDesktopInfoDXR` (desktop rect, device name, `isPrimary`, `isPanelConfirmed`) alongside the v16 desktop-position struct. `DisplayXRTargetDisplay` moves the app window onto the panel only when the runtime *confirms* it resolved a real panel — so `sim_display` and non-DisplayXR runtimes (which report a fallback-to-primary rect) no longer drag the window somewhere it doesn't belong. Against a pre-v18 runtime the v16 path is used unchanged and the move keeps its previous behaviour. **Minimum runtime is unchanged** (the declared `XR_DXR_display_info` spec version is a floor and every path degrades); the v18 positive path was hardware-verified against runtime v2.16.2-class bits (`confirmed=1`, device name and rect deserialised correctly, so the wire layout matches the runtime's writer).
- **Cloak / un-cloak / revert log lines carry `(t+NNNN ms)` since process start, and the backstop timeout is overridable** (#296, #300). The 20 s early-cloak backstop is only safe when the overlay comes up faster than that on the *customer's* hardware, and Player.log has no timestamps — so `[DisplayXR] Cloaked Unity main window via DWMWA_CLOAK … (t+5231 ms)` now answers "how long did the overlay take on that machine" from any post-hoc log, no harness needed. `DISPLAYXR_EARLY_CLOAK_BACKSTOP_MS` (milliseconds, ≥ 1000; set in the process environment before launch) overrides the default, and the pre-cloak line prints the timeout in force. The `Created overlay HWND` line is stamped too — on the pre-cloak path (every transparent app) that is the time-to-overlay number, since the later "Cloaked Unity main window" line does not fire there.

### Fixed
- **`tools~/visibility_check.ps1` reported a correct small window as INVISIBLE on a high-DPI panel** (#295). The gate never pinned DPI awareness, so a visible 320×240 physical window read 128×96 on a 250 % panel and tripped the size conjunct; (this trap fails in the *safe* direction — a false FAIL, unlike the false-PASS traps the gate exists for — but a gate that cries wolf gets ignored, which ends the same way); it now pins `PER_MONITOR_AWARE_V2`, dumps every window it saw on FAIL (so the failing conjunct is visible), parses under PowerShell 5.1 (ASCII + BOM), and documents that `-GuardLog` must point at `Player.log` (the #295 guard is C#).

## [2.17.0] - 2026-09-03

Every fix here was reproduced and verified on real hardware (a Leia panel, mixed-DPI rig, and the desktop-avatar / birp-multipass samples), not on a maintainer's machine. Two are follow-through on the transparent-app invisibility regression that v2.16.2 first guarded.

### Fixed
- **A transparent app can no longer be left invisible when a session never fully comes up** (#296, completing #295). v2.16.2 added a guard that skips the pre-cloak when no runtime is *provably* resolvable; this adds the durable cure for the cases the guard can't see (a runtime that resolves but whose session then fails). The pre-cloak's revert now **un-cloaks AND un-parks** Unity's window — the old revert un-cloaked only, leaving it parked off-screen and still invisible — and a 20 s timeout backstop reverts if no overlay ever materialises, the #256 design applied to the pre-cloak's earlier call site. The backstop abstains while a live overlay exists, so a healthy transparent session (where Unity's window stays cloaked on purpose) is untouched. Hardware-verified: session-fails reverts in ~422 ms, a healthy session's timer abstains, and the no-runtime guard path is unaffected.
  - **Slow-start note:** if the overlay materialises *after* the 20 s revert (a very slow session start), the normal overlay-up path re-cloaks and re-parks Unity's window unconditionally, so the final state is still correct — the only cost is a brief flash of Unity's opaque window between the revert and the overlay. The timer does not re-arm. The relevant clock is time-to-overlay-window-created (early in the overlay setup), not time-to-steady-state; 20 s exceeds the heaviest measured startup (12–16 s for a heavy avatar).
- **The camera-centric rig keeps its authored field of view across scene loads** (#274). `DisplayXRCamera` cached the authored FOV by reading `Camera.fieldOfView` in `OnEnable`, but on a scene loaded while a session is live, Unity's XR has already stamped the tracking-derived FOV onto the camera — so the cache seeded from a polluted value and the FOV walked every visit (a `Screen Space - Camera` canvas then rendered progressively wrong). The authored value is now serialized on the component and seeded from there. Scenes authored before this fix capture it on the next editor save; the rig logs once if it has to fall back. Hardware-verified: authored FOV held constant across six scene reloads while the raw camera FOV walked.

### Changed
- **`DisplayXRWindowSpaceUI` renders at the live panel aspect by default** (#291, `matchPanelAspect`). The overlay RT is created at the panel's own aspect (authored height, derived width) so the runtime's stretch into the panel rect is the identity — circles stay round on every compositor path, including the editor weave window / Game view pane where the old pre-distortion did not cancel. The RT (and its overlay swapchain + cross-device bridge) is re-created, debounced, when the window aspect changes; input routers map into the new `OverlayResolution`. The router also disables an `InputSystemUIInputModule` that would act as a mirrored second pointer. Contributed by Byungju Lee.
  - **Upgrade note — this is default-on and changes the appearance of every existing wsui app on upgrade.** The previous behaviour is one inspector toggle away, no code change: set `matchPanelAspect` to **false** on the component and the RT stays at its authored fixed resolution with the old camera pre-distortion. An app that authored its RT for a specific aspect keeps it that way.
- **The Local2D overlay can render only when its content changes** (#244, `renderOnlyWhenContentChanges`, opt-in). Registers Unity's Graphic dirty callbacks on the canvas so a static speech bubble / HUD renders zero times per frame instead of every frame; runtime-spawned children are re-tracked so they are not silently left stale. Hardware-verified: static content 0 renders/sec, a text change triggers exactly one. Off by default.

### Added
- **A pre-release visibility check** (`tools~/visibility_check.ps1`) and a required hardware step in the release process (#295). Asserts a transparent app on a no-runtime machine is visible, not cloaked, on-screen and >200×200 — and that the plugin's own guard produced it — because the invisibility regression passed CI and a 3D-path panel check both times it shipped.

## [2.16.2] - 2026-09-03

**Fixes a shipped regression: a transparent app was permanently invisible on any machine with no DisplayXR runtime.** Customer-reported (Lenovo). Present since v2.15.0.

### Fixed
- **A transparent app no longer starts invisible when no OpenXR runtime is resolvable** (#295). `DisplayXRTransparentOverlay.RequestTransparentSession()` — which apps call from `[RuntimeInitializeOnLoadMethod(SubsystemRegistration)]`, before anything knows whether a runtime exists — requested a transparent session unconditionally, and that pre-cloaks Unity's window and parks it off-screen at (-32000,-32000) as the earliest native touchpoint (#277). Every revert of that state is gated on a session/overlay that a no-runtime machine never produces, so the window stayed cloaked and off-screen forever — nothing on screen, only a faint taskbar thumbnail (DWM composites cloaked windows).
  - This **regressed the #256/#258 fix**, which had already made a no-runtime machine "run as a normal, visible 2D application" by session-gating the OnEnable cloak with a 5 s skip-entirely backstop. #277's pre-cloak is deliberately *earlier than the session* (to beat the startup white flash), so it bypassed that gate and shipped without the backstop.
  - The request is now skipped when `DisplayXRRuntime.ProbeSupported && !DisplayXRRuntime.IsInstalled` — no runtime, no pre-cloak, an ordinary visible window. `IsInstalled` mirrors the native runtime resolution, so it matches exactly what session start would resolve; gated on `ProbeSupported` so a platform with no managed probe does not wrongly skip. **Hardware-verified** on the no-runtime path (window visible, not cloaked, on-screen) and the runtime-present path (session comes up unchanged).
  - This is defense-in-depth, not the whole story: a #256-style timeout backstop on the pre-cloak itself (covering a runtime that resolves but whose session then fails, #296) is a tracked follow-up.

## [2.16.1] - 2026-09-02

**The first external contribution to this plugin.** The shipped window-space-UI mouse router did not survive contact with an app that brings its own canvases — which is most apps — and the failure was silent in every case.

### Fixed
- **The wsui mouse router now works with nested canvases, claims input only over real UI, and routes hover and scroll** (#268, contributed by Byungju Lee). Found and fixed while porting a real app; four distinct defects, all of which a file browser or a modal dialog triggers immediately:
  - **Nested-canvas graphics were never hit-tested.** The router raycast only the wsui root's `GraphicRaycaster`, and anything arriving with its own `Canvas` — a file browser, a modal, a dropdown's blocker — brings its own raycaster that the root never consults. Those dialogs were *entirely dead to clicks*, with no error and no warning. Every raycaster under the wsui is now collected each frame (so runtime-spawned canvases need no wiring) and hits are ordered by `sortingOrder`, then graphic depth — the same order `GraphicRaycaster` uses within a single canvas, so an override-sorted dialog correctly beats the app UI beneath it.
  - **A nested WorldSpace canvas does not inherit the root's `worldCamera`.** `GraphicRaycaster` then falls back to `Camera.main` and projects with the wrong camera. Every canvas under the wsui is now pointed at the overlay camera.
  - **`ignoreReversedGraphics` must be off on *every* raycaster, not just the root.** The wsui's overlay camera has `up = Vector3.down` and looks toward `-Z` to Y-flip the rendered RT, which makes `Dot(camera.forward, canvas.forward) == -1`; `GraphicRaycaster` reads that as "the back of the graphic faces the camera" and skips every hit. The root was already handled — a nested canvas arrives with Unity's default of `true` and silently matches nothing.
  - **`IsCursorOverInteractive` was set from the layer rect rather than from an actual hit.** The recommended 2D-scene recipe is a *full-rect* wsui (position 0,0 / size 1,1), so "anywhere inside the layer rect" meant the entire window, and scene input — orbit, pan, zoom — was blocked everywhere, permanently. It is now true only over an actual graphic or while a press is held, which is what the flag's own doc comment always claimed. **This is a behaviour change for anything reading that flag**, and it is the behaviour the documentation described.
  - **Pointer enter/exit and scroll were not routed at all**, so hover highlights, tooltips and `ScrollRect` lists did nothing. Both now dispatch; scroll divides by 120 (Windows reports one notch as 120, UGUI's `ScrollRect` expects roughly 1 and applies its own `scrollSensitivity`).
  - Also: `OnDisable` now clears the hover, releases a held press and drops the input claim, so disabling the router cannot leave a `Selectable` stuck highlighted or scene controllers permanently blocked.

### Documentation
- **The `LifecycleStop` teardown comment names all three hops instead of one** (#284). It claimed "`xrDestroySession` unhooked the SR weaver subclass", which compresses `xrDestroySession → destroys the DP` (runtime, verified unconditional) / `DP destroy → destroys the weaver` (plug-in contract) / `weaver destroy → restores GWLP_WNDPROC` (SDK contract) into one, and names the wrong owner for the hop that actually fails. Field-measured: the SR wndproc was still installed on Unity's container window 25+ minutes after `Lifecycle Shutdown` with no session running. Comment only — no behaviour change, so the shipping binary is byte-identical to v2.16.0's apart from the rebuild.

## [2.16.0] - 2026-09-02

Everything here was reported from real integrations and verified on real hardware — a partner's mixed-DPI two-monitor rig and a shipping desktop-avatar app — rather than on any maintainer's machine. Two of the three are defects that shipped in v2.13.x through v2.15.0.

### Fixed
- **The Game view weave window no longer misaligns on a second monitor at a different scale** (#263). Diagnosed across five instrumented runs on the reporting rig, in both primary orderings, Free and fixed aspect, at six distinct pane geometries. Three defects produced one symptom:
  - **The pane is matched on SIZE, never position.** The old scorer summed position and size against a single tolerance, so a pane whose size matched *exactly* was rejected on a position term of 2560 px against a 150 px threshold. Position is precisely what cannot be computed across a scale boundary — it is what we are trying to learn — so it must not gate the match. `UnityGUIViewWndClass` candidates are now preferred over other same-sized windows of ours: in every capture across five rounds a `UnityContainerWndClass` runner-up scored 139, *inside* tolerance, and is wrong by 18 px in x and 103 in y.
  - **Position and size come from the matched pane's physical rect**, read under `PER_MONITOR_AWARE_V2` — the space the native weave window actually lives in. Managed code here runs in Unity's process DPI awareness, where Windows virtualizes geometry on any monitor whose scale differs from the primary's; the two agree only on the primary, which is why this survived until a 300%/150% pair. Measured: a true `x=2560` computed as `x=5120`.
  - **The toolbar comes from Unity's own zoom-area draw rect, and the letterbox is derived.** The previously derived toolbar (pane height − `mainSize` height) silently absorbed letterbox padding under a fixed aspect ratio — 141 px versus 349 px for the same pane. The draw rect is authoritative for the toolbar (`host.height − draw.height`) and misleading for everything else: `draw.y` is a 21 pt constant that is *not* the toolbar, and the rect carries no letterbox information at all. The letterbox fit is therefore computed, and clamped so the render target is never upscaled past 1:1 — Unity draws it at native size and centres it, leaving grey bars.
  - Also: the monitor clamp is resolved from the pane HWND rather than from a point derived from the very rect being validated; `Mathf.Max(0, …)` is replaced with a virtual-desktop bounds clamp, since the Windows virtual desktop is signed and a monitor left of or above the primary has negative coordinates; and the candidate diagnostic, which gated on a lazily-resolved field still holding its `-1` sentinel and so never printed at all, now works.
- **Transparent apps no longer stall the SYSTEM mouse cursor at startup** (#279, contributed by Suki Samra). A global `WH_MOUSE_LL` hook was installed on Unity's main thread **unconditionally**, in every transparent-overlay app. Windows delivers every system-wide mouse event to the installing thread; during scene load that thread is blocked, so the OS waits out `LowLevelHooksTimeout` (300 ms default) before skipping — for every event, for every process on the desktop. This is the "the system and mouse go slow when the app starts" reported independently by two people.
  - It is **diagnostic instrumentation that shipped enabled** — its own header calls it "click-through diagnostic instrumentation (issue #57)". Now gated behind `DXR_AVATAR_LLMOUSE_HOOK=1`, default off; the hook and its proc remain for click-routing debugging, where its cost is the point.
  - The callback already skipped `WM_MOUSEMOVE` and carried a comment about the timeout, so hot-path cost had been considered. That mitigation cannot help, and the reason generalises: the cost is not the callback's runtime, it is that the callback cannot be **reached** on a blocked thread. "Observation only, never block delivery" is true of a hook's return value and false of its existence.
  - **Panel-verified**, both arms back to back with binaries hash-verified: p95 **29.3 ms → 8.0 ms**, indistinguishable from an idle machine. The control arm captured five gaps of 305–311 ms clustered within 6 ms of the 300 ms timeout bound — the mechanism itself rather than a correlation with it. No such cluster with the fix. (Raw gap *counts* in both arms are contaminated by pauses in hand movement and should not be quoted; p95 and the timeout cluster are the robust signals.)
- **The present cap's monotonic clock is portable** (#279). The non-Windows branch of `prov_monotonic_ns` called `clock_gettime(CLOCK_MONOTONIC, …)` with no `<time.h>`, so it had never compiled anywhere — CI's Linux and macOS jobs failed on the first build of the branch that introduced it. Uses `std::chrono::steady_clock`; Windows keeps QPC deliberately, since the pacing gate opens a few ms before a vblank and a coarse clock would smear that phase.
- **An app can be deactivated again** (#270, partial — see below). The focus hook suppressed deactivation **unconditionally**: it swallowed `WM_ACTIVATEAPP`, rewrote `WM_ACTIVATE WA_INACTIVE` to `WA_ACTIVE`, and reclaimed focus on `WM_KILLFOCUS`. Measured on hardware: `Application.isFocused` never went false across a 28 s session with several Alt+Tabs away, which is wrong for any app that pauses on focus loss.
  - The hook cannot simply be removed — it is installed deliberately on the **opaque** provider path for keyboard input, because the overlay is `WS_EX_NOACTIVATE` and click-through, so Unity never takes OS foreground and Windows delivers `WM_INPUT` only to the foreground window. It now suppresses only when the window or thread taking foreground belongs to **this process** — our own overlay, the case it exists for. Conservative by construction: anything not positively attributable to this process counts as not-ours, so a wrong check fails as "deactivates when it needn't have" rather than "cannot be dismissed". `DXR_AVATAR_FOCUS_HOOK_LEGACY=1` restores the old behaviour.
  - **Verified in both directions**: `isFocused` now flips 9 times where it flipped 0, and keyboard delivery is unaffected — 77 keypresses while focused, zero during any unfocused stretch.
  - **This does NOT close #270.** Minimising still fails; a second cause remains and the issue stays open. The intermittent missing taskbar button did move with this change, confirming the two-signature split identified at triage.

### Changed
- **The startup curtain is opt-in** (`DXR_AVATAR_CURTAIN=1`) rather than on by default. Hardware measurement on the box it was written for: with the curtain, the overlay uncloaked at 28699 ms; without it, 5409 ms — the avatar appeared ~23 seconds later. It lifted on the 20 s backstop rather than its fast path, because that machine takes ~18 s to reach steady state and cannot accumulate 20 consecutively well-paced frames inside the window. A subsequent fix to its steadiness test (a 1.5x ratio bound that a rate-capped app at 31/47 ms exceeds at 1.516, resetting the run on essentially every frame) reduces that to ~14 s, but the remaining trade — hidden warm-up versus visible warm-up — is a product decision per app rather than a default, and the curtain is not load-bearing for the white-window fix, which the unconditional cloak handles.
- **`DXR_AVATAR_PRESENT_HZ`** (contributed by Suki Samra) — a present cap for the provider, porting the native avatar twin's pacing knob so one perf-ladder config drives both trees. Unity's own `Application.targetFrameRate` is inert under an XR display provider, and an empty `xrEndFrame` is not a cap — the runtime presents whether or not the app handed it layers, so only skipping `xrEndFrame` moves the rate.

## [2.15.0] - 2026-09-02

### Added
- **`DisplayXRTargetDisplay` — put the app window on the 3D panel** (#266). Unity creates its window before any app script runs and opens it wherever Windows decides, normally the OS primary. So on a machine where the 3D panel is a *secondary* display, a DisplayXR app opened on the wrong monitor and the user dragged it across; the standing workaround was to make the panel the Windows primary. The plugin could not do better because nothing told it where the panel *is* — `XrDisplayInfoDXR` carries physical size and pixel dimensions, not desktop geometry. The runtime has in fact shipped the origin since `XR_DXR_display_info` **v16** (`XrDisplayDesktopPositionDXR`), so this consumes what already exists rather than waiting on anything.
  - **The move is performed in native, inside a `PER_MONITOR_AWARE_V2` thread context, deliberately.** The coordinates are signed virtual-desktop *physical* pixels; managed code in this plugin runs in Unity's process DPI awareness, where Windows virtualizes geometry on any monitor whose scale differs from the primary's. Calling `Screen.MoveMainWindowTo` or `SetWindowPos` from C# would therefore mis-place the window on precisely the mixed-DPI multi-monitor rigs the feature exists to serve, while looking perfect on every single-monitor dev box — the same coordinate-space split diagnosed in #263, where a true x=2560 read as x=5120 on a 300%/150% pair. Keeping the coordinates entirely inside a pinned context removes the failure mode by construction rather than by remembering to convert at each call site.
  - **Detection is on the return value, never the coordinates**: an older runtime ignores the chained struct and leaves it untouched, but `(0,0)` is a *legitimate* origin for a panel that is the primary display — which is the most common configuration, because it is what everyone's workaround produces. Already-on-that-panel is a successful no-op rather than a move, so those users do not get a window jump they never had.
  - Opt-in: window placement is app policy, and an app that manages its own window should not have one moved out from under it. Windows-only; needs a runtime advertising v16+, and logs once and does nothing otherwise.
- **`DisplayXRCamera.AuthoredFieldOfView`** (#274) — the FOV the rig actually projects with. While a session runs the provider hands Unity a full per-eye projection and Unity's XR then *writes* `Camera.fieldOfView` from it each frame, a tracking-derived value measured in the field at 76.5°–124.5° against an authored 60°. A `Screen Space - Camera` canvas sizes itself from that, so it renders 1.4–3.3x too large and rescales as the viewer's head moves; anything else doing FOV maths drifts the same way, silently. The rig has always kept the authored value — it must, or reading the camera back would feed the Kooima FOV into itself and collapse it — it was simply private.
  - **The setter closes a gap that was not obvious**: an app could not change FOV at runtime *at all*. Assigning `Camera.fieldOfView` while XR is active is overwritten next frame **and** ignored by the rig, which projects from its cache. Setting the cache is the only thing that works, so it is now the supported path.
  - Does **not** address the other half of #274: a rig-less camera still receives head-tracked poses and has no authored-FOV record, since nothing captured one before XR started. Documented rather than half-solved — use `DisplayXRWindowSpaceUI` for screen-fixed UI.

### Fixed
- **Transparent apps no longer show a white "(Not responding)" window for ~8.5 s at startup** (#277, contributed by Suki Samra). The cloak that hides Unity's empty backbuffer already existed, but its only caller was `DisplayXRTransparentOverlay.ApplyWindowing` — a **coroutine**, so it could not run while the main thread was loading the scene. Measured: Unity shows its window at ~1.65 s, the main thread does not yield until ~10 s, and the cloak landed there; Windows re-titles the window "(Not responding)" in the meantime because the pump is blocked. Cloaking moves to `displayxr_set_transparent_background()`, the app's first native call, with overlay birth as a backstop.
  - **Hardware-verified** on the app it was found on: at 50 ms sampling the cloak lands at 7978 ms while the window is still *invisible*, visibility follows at 8099 ms, and across 30 s of startup no window is ever visible-and-uncloaked. The cloak *precedes* visibility rather than merely coinciding with it.
  - Worth recording so it is not re-proposed: a cross-process `ShowWindow(SW_HIDE)` does **not** work — a window's visibility can only change when its owning thread pumps, so the call blocks on the same stall (measured: issued at 1.66 s, returned at 10.93 s). `DWMWA_CLOAK` works because it is a DWM-side attribute needing no pump.
  - Two details that needed care: `find_unity_hwnd()` cannot serve the pre-cloak (it requires `IsWindowVisible` and client width > 100, exactly what the window is not yet), so the pre-cloak matches on window **class** with an editor guard, since the Unity editor's main window shares that class; and the early cloak needs its own flag, because every existing un-cloak is gated on `s_overlay_active` and a session-loss revert would otherwise leave the app permanently invisible.
- **The present cap's monotonic clock is now portable** (#277). The non-Windows branch of `prov_monotonic_ns` called `clock_gettime(CLOCK_MONOTONIC, …)` with no `<time.h>`, so it had never compiled — CI's Linux and macOS jobs failed on the first build. Uses `std::chrono::steady_clock`; Windows keeps QPC deliberately, since the pacing gate opens a few ms before a vblank and a coarse clock would smear that phase.

### Changed
- **The startup curtain is now opt-in** (`DXR_AVATAR_CURTAIN=1`) rather than on by default (#277). Hardware measurement on the box it was written for: with the curtain the overlay uncloaked at 28699 ms, without it at 5409 ms — the avatar appeared **~23 seconds later**. It lifted on the 20 s *backstop*, not the "20 consecutively well-paced frames" fast path, because that machine takes ~18 s to reach steady state and so can never accumulate 20 good frames inside the window. That is the wrong shape for a default: the curtain degrades most on exactly the slow-starting machines it exists to help, and its benefit is cosmetic — it hides warm-up, it does not shorten it (peak GPU 72.5% → 69.1%, mean flat). It is not load-bearing for the white-window fix, which the unconditional cloak handles; kept available because it does what it claims on a faster box.
- **`DXR_AVATAR_PRESENT_HZ`** (contributed by Suki Samra) — a present cap for the provider, porting the native avatar twin's pacing knob so one perf-ladder config drives both trees. Unity's own `Application.targetFrameRate` is inert under an XR display provider (the provider owns pacing), and an empty `xrEndFrame` is not a cap — the runtime presents whether or not the app handed it layers, so only skipping `xrEndFrame` moves the rate.

### Documentation
- **The DPI-awareness invariant is now written down** (`CLAUDE.md`) for whoever adds the next Win32 geometry call. This plugin spans two DPI spaces — `native~/` windows pin `PER_MONITOR_AWARE_V2`, managed P/Invoke inherits Unity's and never pins — and they agree only on the primary monitor. Includes the rules: prefer doing the work in native inside a pinned scope so there is no conversion left to forget; never mix numbers from the two spaces in one expression, *including sanity checks*; and `(0,0)` is a legitimate coordinate, not a sentinel. Cross-links the runtime's own write-up of the same invariant one layer lower.

## [2.14.0] - 2026-09-01

Everything here came out of a partner integrator's port of an existing app onto the plugin — the first time anyone has driven it from a two-display machine (a 2D laptop panel plus an external 3D display). All three features are hardware-verified on that rig.

### Added
- **`DisplayXRSceneMode` — author a scene as 2D or 3D** (#267). While a session is running, XR is active process-wide and Unity renders *every* camera in stereo — including a plain camera with **no rig component on it at all**. The rig components only *tune* stereo, they do not *gate* it, so deleting them does not give you a 2D scene; it gives you a stereo scene with default tuning, and a flat menu comes out weaved. The lever that works is the runtime's rendering mode. Drop a `DisplayXRSceneMode` in a scene, pick 2D or 3D, and it performs the transition.
  - **It works with no rig present**, which is the point — a 2D menu usually has none. When a rig *is* present its `ipdFactor` is ramped in step, via `DisplayXRModeSwitch`, because the transition is asymmetric and hand-rolled ramps get it backwards: 3D→2D must flatten disparity **before** the mode request lands; 2D→3D must fire the request **first**.
  - **It waits for a late mode table.** In a **built player** the runtime's mode table is not populated at scene-load time — it reads empty or stale for a while *after* the session reports running, and only later advertises the mono mode. Deciding once therefore worked in the editor and silently took the degrade path in players, which presents as `RequestDisplayMode` returning `true` while the active mode never changes: a 2D scene that renders weaved and looks black. It now refreshes and retries for up to 5 s before degrading, then re-asserts the request until `ActiveModeIndex` actually reads back as the one it asked for — an accepted request can still fail to take inside that same window.
  - Held requests survive a not-yet-running session *and* a subsystem restart (the editor's dock/undock auto-switch stops and restarts the session mid-Play, and a once-only push into a dead session succeeds *silently*). The 3D mode returned to is **captured, not guessed**. If no mono mode appears it flattens disparity, asks for the panel's hardware 2D state, and warns once — noting that the degrade path keeps the head-tracked pose, so world-anchored UI will visibly follow the viewer's face.
  - The three underlying levers (`RequestRenderingMode`, `RequestDisplayMode`, `DisplayXRModeSwitch`) all already existed with **zero mentions anywhere in `docs~/`**. The capability was there; the surface was not.
- **`Samples~/WindowSpaceUI` — a shipped mouse input router for window-space UI** (#268). `DisplayXRWindowSpaceUI` renders correctly but its buttons are dead: the composition layer carries **pixels, not input**, and the component moves your Canvas to a private WorldSpace location rendered by a hidden offscreen camera, so `GraphicRaycaster` never hits anything. The plugin already shipped the *hooks* (the overlay camera wired as the canvas's event camera, `IsCursorOverInteractive`); the router itself lived only in the samples monorepo, behind a link to a repo that has since been archived. It now ships with the package, decoupled from the sample-only `DisplayXRTuningUI` it used to `[RequireComponent]`.
  - **Fixed a stale assumption while promoting it:** the editor path read the cursor from the native overlay window, on the premise that the woven output is a separate window. That stopped being true in **v2.8.0**, when weave-to-texture inside the Game view became the editor default. It now branches on `DisplayXRProviderDriver.GameViewTextureModeEnabled()` — the same flag the provider uses. The old failure was silent: the panel simply never responded.
- **Edit-mode Game-view framing preview for the display-centric rig** (#265). `DisplayXRDisplay` treats its transform as the virtual **display plane**, not as a viewpoint. Outside Play there is no provider and no Kooima, so Unity renders a plain perspective camera sitting *on* that plane — the Game view shows the scene from the wrong place, usually near-clipping through the content, and the framing only snaps to what was authored once you press Play.
  - It **previews rather than mutates**, and does not move the transform even temporarily. Baking a pull-back into the transform would move the virtual display itself and change what the scene means in Play; displacing it around the render would mutate a serialized object mid-render, which can dirty the scene, fight a drag in progress, and strand the rig if a begin fires without its end. Instead the camera's `worldToCameraMatrix` is overridden for the render and reset after — the view moves, the scene data never does. `cullingMatrix` is overridden with it, or Unity keeps culling from the transform's real position and geometry the pulled-back frustum newly includes pops in only on Play.
  - The offset math is extracted into a public, side-effect-free `DisplayXRDisplay.TryGetVirtualDisplayPullback`, so the runtime 2D fallback (#256) and the preview are one implementation and cannot drift apart. Editor-only, BiRP and SRP both hooked, Play Mode untouched, and only the rig's own Game camera is affected — the Scene view keeps showing the true authored layout with its display-plane gizmos. On by default; toggle in the rig inspector or **DisplayXR > Edit-Mode Framing Preview** (EditorPrefs, never scene data). It is a **framing** preview, not a stereo preview: Play Mode runs the provider and remains the real preview.

### Documentation
- **`docs~/architecture/two-dimensional-scenes.md`** — why a rig-less camera still renders stereo, the three levers, the asymmetric transition and why it matters, and the configuration hardware-verified for a flat clickable home screen in a built player: **no rig + `DisplayXRSceneMode(TwoD)` + a full-rect `DisplayXRWindowSpaceUI` + the router**. Also warns off `Screen Space - Camera` canvases, which size themselves from the XR-written `Camera.fieldOfView` and so render too large and rescale as the viewer moves (#274).
- **`docs~/architecture/window-space-ui.md`** — the rendering model (WorldSpace at `(0, 100000, 0)` on layer 30, offscreen camera, 1 RT pixel == 1 UI unit) and the input-routing contract, including the traps: `ignoreReversedGraphics` must be `false` or *every* hit is silently skipped; do not add a second Y flip; read the cursor from the right place; `pressEventCamera` is read-only in Unity 6's UGUI.
- The display-centric section of the quick start now explains why the Game view looks wrong outside Play, and warns against "fixing" it by moving the camera by hand.

## [2.13.2] - 2026-08-31

### Fixed
- **The Basic Scene sample now ships the scene the docs tell you to open** (#261). Quick Start Step 4 and the sample's own README both said to open `Basic Scene/BasicScene.unity`; that file was never committed (the original #7 task never closed), so the imported sample contained only a script and a README and the very first thing a new user does after installing the package failed. `Samples~/BasicScene/BasicScene.unity` is now a real committed scene — a **Main Camera** carrying `DisplayXRCamera` and a **Scene Setup** object carrying `BasicSceneSetup` — with a committed `.meta` for the script so the scene's script reference is stable across imports. The test geometry is still built at Play time rather than authored, so the sample picks a material shader matching the host project's render pipeline (URP `Lit`, falling back to Built-in `Standard`) instead of shipping a material that renders magenta on the other one; the README now says so, since it means the Scene view looks empty until you press Play. The quick start's hardcoded `Assets/Samples/DisplayXR/0.1.0/...` path — stale by thirteen minor versions — is now version-agnostic.
- **The setup scripts in five samples no longer no-op when the boot splash is enabled** (#262). Each guarded on `FindAnyObjectByType<MeshRenderer>() != null` meaning "this scene already has content, don't rebuild it". But `FindAnyObjectByType` also scans the **DontDestroyOnLoad** scene, and the boot splash — on by default — spawns there at `BeforeSceneLoad` (`DisplayXRSplashBootstrap`) and builds its logo and subtitle quads with `MeshRenderer` (`DisplayXRSplash.MakeQuadGO`). When display info resolves on frame 1, `BuildArtwork` runs synchronously inside the splash's `Start()`, ahead of the scene's `Start()` — so the guard saw the splash's quads, concluded the scene was already populated, and created nothing. The symptom was an empty scene with no error, and the only workaround was to turn the splash off. All five guards are now scoped to the setup object's own scene (`gameObject.scene`, or the active scene in `MinimalTransparent`, which is a static class with no GameObject of its own): `BasicSceneSetup`, `DisplaySceneSetup`, `URPBasicSceneSetup`, `TransparentAvatarSetup`, `MinimalTransparent`. The two transparent samples were latently rather than actually affected — the splash bootstrap skips transparent-overlay apps — but the guard was wrong in the same way and is fixed in the same way.
  - Worth knowing beyond the samples: **any** app calling `FindAnyObjectByType` / `FindObjectsByType` on frame 1 sees the splash rig, because it is a `DontDestroyOnLoad` object created before the first scene loads.
- **The `DisplayXRWsuiMouseRouter` link in this changelog pointed at an archived repo** (#268). It now resolves to `displayxr-unity-samples/samples/urp-singlepass-ui`, where the router actually lives. (Shipping the router with the package, and documenting `DisplayXRWindowSpaceUI` at all, is tracked in #268.)

All five findings above came from a partner integrator's first-touch onboarding pass; the remaining reports from that pass are tracked in #263 (docked Game view weave glue on a second monitor), #264 (editor crash), #265 (display-centric framing outside Play), #266 (player opens on the OS main display) and #267 (no way to author a 2D scene).

## [2.13.1] - 2026-08-28

### Fixed
- **The transparent overlay's hit mask no longer clips the picture** (#259, #260). The `SetWindowRgn` region the mask drives shapes the *window* — a pixel the region misses is a pixel of the picture that is not drawn — but every trade-off in the mask path was justified against hit-testing and never re-checked against what the user sees (the same defect class displayxr-common fixed in its #27/#31). Field report from Lenovo's 3DLuma avatar on a 4K 3D display: the hat brim clipped when the avatar turned its head, and the region edge flickered near the taskbar while dragging the window. Three changes:
  - **The mask raster scales with the overlay** (~4 px per texel, floor 256x144, cap 640x512). The fixed 256x144 raster was ~15 px per texel at 4K, so a feature thinner than a texel — a hat brim edge-on — failed to rasterize and was cut from the picture. Mask dimensions are captured at request time and flow through the readback callback and the native call, so the raster can resize between frames without misinterpreting bytes; it is never resized under an in-flight readback.
  - **Dilation is sized in window pixels** (24 px target): the 5x5 max kernel ping-pongs as many passes as the texel size requires, absorbing AA edges *and* the readback's 1-2 frames of latency while the silhouette moves.
  - **Identical regions are skipped natively**: `displayxr_set_overlay_hit_mask` hashes the final rect list + destination size (FNV-1a) and skips `SetWindowRgn` when nothing changed. It previously called `SetWindowRgn(bRedraw=TRUE)` every frame even for identical regions — a forced repaint invalidation 60x/s, visible as flicker at the region edge during drags. The hash resets on every path that clears the region and on apply failure.

## [2.13.0] - 2026-08-19

### Added
- **The display-centric rig frames itself correctly in the 2D fallback** (#256). `DisplayXRDisplay` treats its transform as the virtual **display plane** — that exact pose is what the driver sends the runtime, and the Kooima projection puts the eyes in front of it. Without a runtime there is no Kooima and no eye offset, so a plain perspective camera sat *on* the display plane and near-clipped through the content: the graceful 2D window was visible but showed the inside of the avatar mesh. The rig owns both numbers needed to fix that, so at `Start()` it now backs the camera out along its own −forward by `D = (H / 2) / tan(fov / 2)` — the distance at which the frustum intercepts the virtual display's height exactly at the former display plane. (vHeight 2 at 60° → D = 1.732.) `H` is the **world** height, `virtualDisplayHeight × lossyScale.y` (not the driver's `vdh / scale`, which folds scale into the runtime-owned metric to get scale-as-zoom; a transform move needs plain world units), and the FOV is the camera's own `fieldOfView` — ignored by the 3D rig, honored by Unity in 2D, which is exactly why it is the right number here. Runtime-only and one-shot: it moves the live transform in Play Mode, touches nothing serialized, and never re-evaluates, so it cannot fight a script that repositions the camera afterwards. A `virtualDisplayHeight` of 0 ("use the physical display height") is unknowable with no session, so it falls back to the same 0.2 m nominal the gizmos use for an unknown display.
  - **The gate is "XR is not going to run", not "is not running right now."** `DisplayXRDisplayLoader.SubsystemRunning == false` alone would be wrong — the editor's dock/undock auto-switch restarts the subsystem mid-Play and would drag the camera back another `D` each time — and a "the loader declined" flag alone would also miss the canonical #257 pattern, where the app sets `XRGeneralSettings.InitManagerOnStart = false` so `Initialize()` never runs at all. `DisplayXRRuntime.IsInstalled` covers both and is restart-immune: it is a cached machine-level fact, so no subsystem restart can flip it. `SubsystemRunning` is kept as belt-and-braces and `ProbeSupported` keeps platforms with no managed probe on the existing behavior.
  - **`DisplayXRCamera` (camera-centric) needs nothing** — its transform is already a viewer position and its FOV is the camera's own, so the authored viewpoint renders unchanged; and the convergence drops itself. `invConvergenceDistance` leaves managed code only via `GetProviderTunables()` → the provider driver → `dxr_prov_set_tunables`, a native tunable consumed at `xrLocateViews`; with no session there is no driver, nothing is pushed and nothing consumes it. Verified that no managed path applies convergence camera-side (no projection override, lens shift, or eye/anchor offset — the only other reader is the editor gizmo), and that the BiRP foreground-clip pass is attached disabled and enabled only inside a `DisplayXRProviderDriver.IsActive` branch. So no dead code was added for it.
- **`DisplayXRRuntime` — a pre-session availability API** (#257). `DisplayXRRuntime.IsInstalled` / `DisplayXRRuntime.ResolvedManifestPath` answer "can this machine run DisplayXR at all?" with no OpenXR instance, no session and no native subsystem, so they are safe from a `[RuntimeInitializeOnLoadMethod(RuntimeInitializeLoadType.SubsystemRegistration)]` bootstrap — the deadline for an app that wants ONE build to run 3D where a runtime is installed and plain 2D everywhere else. Until now the only signal was `DisplayXRProvider.IsRunning`, which is post-session and far too late to choose content, so apps were re-implementing the probe themselves. The probe is deliberately the same resolution the native session start performs (`ps_resolve_runtime_json`): `XR_RUNTIME_JSON` if set — and if set, it wins outright, matching OpenXR loader semantics, so an env var pointing at a missing file means "no runtime" rather than "look elsewhere" — else `HKCU\SOFTWARE\Khronos\OpenXR\1\ActiveRuntime`, else the `HKLM` equivalent, else on macOS/Linux the fixed `/usr/local/share/openxr/1/active_runtime.json`; the manifest file must exist.

### Fixed
- **An app on a machine with no DisplayXR runtime now runs as a normal, visible 2D application** (#256, #257) instead of an invisible one. This is the "app doesn't start / correct taskbar thumbnail, nothing on screen" field report, and it was an invisibility, not a crash. Four changes, each of which is independently sufficient for part of the failure:
  - **The XR loader declines before creating anything.** `DisplayXRDisplayLoader.Initialize()` runs the `DisplayXRRuntime` probe first and, when nothing resolves, logs one clear warning and returns `false` — XR-Management then proceeds without the subsystem and Unity renders normally into its own window. Previously the loader started the subsystem regardless: `LifecycleStart` (the only site that creates the "DisplayXR Overlay" HWND) ran *before* the session was ever attempted, so the clean "No runtime JSON" refusal arrived too late to undo anything.
  - **A failed session start no longer leaks the overlay.** `GfxStart` now destroys the app-owned overlay when `dxr_prov_session_start` fails, and `LifecycleStop` destroys it on Windows too (it previously destroyed only the editor's dedicated weave window). The orphan was `WS_EX_TOPMOST` and — in transparent mode — created *without* `WS_EX_TRANSPARENT` (that bit is toggled per frame by the live hit test), so with nothing driving it, it also swallowed every mouse click over the app. Teardown unwinds installation in reverse: un-cloak Unity, remove the focus hook's subclass (chained on top of the overlay's), restore the overlay's own subclass — each guarded on still being the outermost WndProc — then clear the statics and `DestroyWindow`. Safe from the render thread: the destroy marshals itself to the window's creating thread.
  - **Transparent-overlay windowing is session-gated.** `DisplayXRTransparentOverlay.OnEnable` used to cloak Unity's HWND (`DWMWA_CLOAK`) and park it at (-32000,-32000) guarded only by platform and `Application.isEditor`, which is what turned a refused session into a permanently invisible app. It now defers that until the display subsystem *and* the provider session are both up, applies it then, and if neither arrives within 5 s logs one warning and skips the windowing entirely for that enable-cycle. In a healthy run the cloak lands a frame or two later than before (the session starts on the render thread); nothing depends on cloak-before-first-frame.
  - **A reverse watchdog un-cloaks if the session dies mid-run.** Nothing used to: the per-frame driver simply goes quiet on `!is_running`, and only a runtime-requested exit reaches `Application.Quit()` (and thus `OnDisable`). A session lost for more than 5 s now restores the app's own window with one warning.

## [2.12.1] - 2026-08-19

### Fixed
- **The transparent-overlay hit test no longer CPU-skins and ray-scans renderers that aren't being drawn** (#254). `DisplayXRTransparentOverlay.clickableRenderers` drove an unconditional `SkinnedMeshRenderer.BakeMesh` plus a managed per-triangle Möller–Trumbore scan for **every** entry, active or not — an app that wires four ~50k-triangle characters into the list and then deactivates three of them was skinning and scanning ~167k triangles per frame, almost all of it for invisible objects. The bake path and both hit-test loops (Win32 and macOS) now apply the same `enabled && activeInHierarchy` criteria the silhouette-mask and union-rect paths already used, via one shared `IsHitTestable()` helper so the two can't drift.
  - **Also a behaviour fix:** an invisible renderer used to stay clickable while being absent from the silhouette / `SetWindowRgn` click-through mask, so clicking and visibility disagreed. They now agree. Apps that deliberately relied on a `renderer.enabled = false` object still being clickable should deactivate a *collider* instead, or keep the renderer enabled with a transparent material.
  - A renderer skipped while inactive has its cached bake invalidated on the way past, so reactivating it can never hit-test against the pose it held before deactivation — the first bake after reactivation re-arms it.
- **Two ~600 KB-per-frame allocations in the bake path** (#254). The topology change-check read `entry.mesh.triangles.Length`, which materialises the entire `int[]` every frame purely to read a length off it and discard it; it now sums `Mesh.GetIndexCount()` over the submeshes (the same total `triangles[]` concatenates, and alloc-free). The vertex fetch moved from `Mesh.vertices` (a fresh `Vector3[]` per frame) to `Mesh.GetVertices(List<Vector3>)` into a persistent per-entry list. The bake path is now allocation-free in steady state.
- **The per-triangle scan is bounds-gated** (#254). `TryRayHitBakedSkinnedMesh` now rejects on `SkinnedMeshRenderer.bounds.IntersectRay()` before walking triangles, so the linear scan only runs when the cursor ray is actually over the renderer. `updateWhenOffscreen` keeps those bounds tracking the skinned pose, and the file already documents that the bake-local→world transform reproduces `renderer.bounds` exactly, so the box and the triangles live in the same space. A bounds reject is an ordinary miss — the `STICKY_FRAMES` hysteresis is untouched.

### Changed
- **`package.json` now declares `com.unity.inputsystem` (>= 1.4.4)** (#254). The `Runtime` asmdef has always hard-referenced `Unity.InputSystem`, and `DisplayXRTransparentOverlay` calls `InputSystem.QueueStateEvent` / `Mouse.current` to keep standard input alive behind the cloaked HWND, but the manifest declared only `com.unity.xr.management` — so a project without the Input System installed hit an unresolved assembly reference. 1.4.4 is the version Unity 2022.3 LTS (the package's minimum editor) verifies, and the APIs in use all date to 1.0, so the floor is as low as it can usefully go and no project is forced past its verified version.

## [2.12.0] - 2026-08-09

### Added
- **Linux (x86_64) support — the first Linux release of the plugin.** *Preview*: hardware-verified rendering through the real Leia SR weaver on an Odyssey G90XF, with one gap called out under "Known limitations" below. Mirrors how the runtime labels its own Linux support.
- **Linux (x86_64) support for the provider Vulkan backend** (#249) — the plugin now builds and ships `Runtime/Plugins/Linux/x86_64/libdisplayxr_unity.so`, with `DXR_GFX_VULKAN` compiled in. The DisplayXR runtime's Linux support is code-complete and hardware-validated (native Vulkan/XCB compositor, srSDK Vulkan weave on an Acer SpatialLabs DS1, `.deb` + tarball), so the runtime side of this was already there.
  - The Vulkan backend is now **platform-parametric** rather than Windows-only: the enable2 session flow, image create-info mirroring, dedicated allocations, parked-in-`GENERAL` layout scheme and per-frame copy are all shared, and the only per-OS part is the external-memory handle flavour — `VK_KHR_external_memory_win32` / `OPAQUE_WIN32` `HANDLE`s on Windows vs `VK_KHR_external_memory_fd` / `OPAQUE_FD` file descriptors on Linux. **Note the ownership rule inverts**: a successful fd import transfers ownership to Vulkan (never close it), whereas an imported Win32 `HANDLE` stays the application's to close.
  - The **cross-adapter guard now compares `deviceUUID`, not `deviceLUID`.** `deviceLUID` is only valid when `deviceLUIDValid` is set (in practice, Windows), so a LUID comparison would silently degrade to "guard skipped" on Linux. `deviceUUID` is always valid *and* is the identity the runtime itself matches on (`client_vk_deviceUUID` → `oxr_vk_get_physical_device`), so both sides now compare the same thing.
  - **The XR pre-init adapter policy is per-platform, deliberately.** Windows keeps the #248 non-matching-sentinel that steers a Vulkan project onto D3D12; **Linux declines the query instead** — correct on a single-GPU box, and there is no other graphics API to steer to (the provider has no GL backend), so the Windows sentinel would just fail engine init there. Linux serves the fd-flavoured device extensions.
  - Phase 1 scope: the **primary stereo path only**. The runtime self-hosts its weave window (no window-binding extension chained — `XR_DXR_xlib_window_binding` needs Unity's X11 window handle, which `IUnityGraphics` does not expose). The win32 overlay, wsui composition layer, Local2D, extra 3D display zones, weave-to-texture GameView and transparent-overlay click-through are **inert on Linux**, each with a clear log line — the same treatment the Windows Vulkan backend already gives them.
  - CI gains a **`build-linux` job** running in an `ubuntu:22.04` container (oldest supported glibc), gating on the `.so` exporting `UnityPluginLoad`/`UnityPluginUnload`/`XRSDKPreInit` under `-fvisibility=hidden` and on it having **no hard link dependency on libvulkan** (every entry point is `dlopen`ed, so the plugin still loads on a box with no Vulkan ICD). The release and package jobs consume the artifact.
  - `DisplayXRProviderRuntimeDeploy` now deploys the `.so` + `UnitySubsystemsManifest.json` into a Linux player's `<name>_Data/`, and `IsSinglePassEligible()` gains an explicit **Linux × Vulkan** row (URP/HDRP → SPI, BiRP → MultiPass, matching every other platform).
  - **Not verified on hardware.** This lands the build and the shipping path; whether Unity's `vk::Image::CreateImageViews` crash (#248 defect 2) reproduces on a Linux player is the open question, and answering it either way strengthens the upstream Unity bug report. Linux hybrid-GPU boxes also have no adapter-alignment lever yet (`DisplayXRGpuPreference` is DXGI-based and no-ops off Windows) — the session-side UUID guard turns that into a loud refusal rather than a black screen.

### Fixed
- **The Linux `.so` could not load at all** (#249) — two undefined symbols (`displayxr_is_shell_mode`, `displayxr_metal_view_backing_size`) from provider `#ifdef` blocks widened to Linux without auditing what they called. The systemic half matters more than the fix: **unlike MSVC and macOS's two-level namespace, a Linux shared library links successfully with unresolved references and only fails when the loader binds them** — so CI reported green on a binary that died in `GfxStart` with `undefined symbol`. Fixed by adding the `displayxr_linux.c` platform TU (macOS already ships the equivalent stub), guarding the Metal call, and passing `-Wl,--no-undefined` so the whole class becomes a link error. CI gained an `ldd -r` gate as belt-and-braces.
- **Nothing polled XR events on Linux** (#249) — the native pump was `#ifdef _WIN32` and the C# fallback `#if UNITY_*_OSX`, so Linux inherited neither: the `READY` event was never consumed, `xrBeginSession` never called, the session sat at state 2 forever and `shouldRender` stayed false. It presented as a completely healthy run — session created, weaver holding the window, ~1800 pump ticks — with a blank panel and zero bridge copies. Linux has no AppKit constraint, so it now polls on the graphics thread like Windows.
- **Red and blue were swapped on Linux** (#249) — the Vulkan swapchain-format table was `#ifdef _WIN32`, so the selection loop fell through to the Metal arm, matched nothing, and kept `formats[0] = 44` (`VK_FORMAT_B8G8R8A8_UNORM`) while the provider declares `kUnityXRRenderTextureFormatRGBA32` to Unity. Unity wrote RGBA into a BGRA image, so a yellow background rendered cyan. The VkFormat table is identical on both OSes and now lives outside the per-OS branch; the picked format is `37` (`R8G8B8A8_UNORM`).

### Changed
- **The Linux weave surface is a child of Unity's window** (#249), matching what the Windows backend already does. It renders above its parent by definition (no stacking fight), is clipped to and moves with it (no tracking), and — because it selects no X events — **input passes through to Unity for free**. This replaced a top-level override-redirect overlay that needed re-raising every frame and would otherwise have needed an `XShape` input region just to stop stealing clicks.

### Known limitations (Linux)
- **Stereo separation is not yet visually confirmed.** Every run so far was headless over SSH, so the panel's camera saw no face and the eye tracker returned its documented untracked fallback — both eyes collapsed to the nominal viewer position with ~0 IPD, which makes the two rendered views identical and leaves the weaver nothing to interlace. The native `displayxr-demo-modelviewer` behaves identically on the same box, so this is neither Unity-specific nor a plugin defect; the path is wired correctly end to end (`enable2` → runtime-owned device → Leia SR DP + real srSDK weaver → `got_eyes=1`). Confirming true 3D needs a person in front of the display — there is no forced-IPD test knob, because the tracker is stereo-triangulation rather than a settable IPD.
- Input pass-through is by construction (the child window selects no events) but has not been click-tested.
- **Inert on Linux, by design**: the win32 overlay layer, the wsui composition layer, Local2D, extra 3D display zones, weave-to-texture GameView and transparent-overlay click-through. Each logs one clear line rather than failing.
- **No adapter-alignment lever on hybrid-GPU Linux boxes** — `DisplayXRGpuPreference` is DXGI-based and no-ops off Windows. Single-GPU boxes are unaffected; on a hybrid box the session-side `deviceUUID` guard turns a mismatch into a loud refusal rather than a black screen.
- **Wayland is not supported** (`XR_DXR_wayland_surface_binding` untouched); X11 only.
- Editor Play Mode on Linux declines cleanly — Unity's VK XR path needs the `boot.config` pre-init hook, which only exists in built players. Build and run a Linux player.

## [2.11.0] - 2026-08-08

### Added
- **Vulkan groundwork + deliberate D3D12 fallback for Vulkan projects** (#248). Unity 6000.4's Vulkan XR path is broken for third-party display providers in two ways, both hardware-evidenced (see PR #248 and `docs~/unity-bug-report-vk-xr-preinit.md`): the XR pre-init adapter query is unanswerable (called once before any `VkInstance` exists, matched later by raw per-instance handle equality — disassembly-verified), and with Vulkan retained the first XR texture create hard-crashes in `vk::Image::CreateImageViews` regardless of every provider-controllable input. Rather than let a Vulkan-configured project crash, **the new XR pre-init provider deliberately answers the adapter query with a non-matching sentinel, steering the engine to the next graphics API in the project list — so a Vulkan project now runs full stereo on D3D12**, with a loud log explaining why. Requires D3D12 (or D3D11) after Vulkan in the project's graphics-API list; a Vulkan-only list fails engine init. `DISPLAYXR_VK_EXPERIMENTAL=1` opts back into real Vulkan (crash expected until Unity fixes the above). Ships with it: the complete `DXR_GFX_VULKAN` backend (enable2 session on a runtime-created `VkDevice` — verifies runtime#886 item 2, runtime-owned queue for the #868 repaint — plus a `VK_KHR_external_memory_win32` eye bridge), inert unless the engine actually comes up on Vulkan; the XR pre-init plumbing (`IXRLoaderPreInit` → boot.config `xrsdk-pre-init-library` → `XRSDKPreInit`); and an editor gate that declines Vulkan editor Play Mode cleanly (pre-init cannot run in-editor — no boot.config). Vulkan editor/player behaviour on D3D/Metal projects is unchanged (the pre-init provider no-ops for non-Vulkan renderers; regression-verified on the D3D12 path).
- **`DisplayXRGpuPreference` speaks Vulkan** (#247) — the adapter steer now sets `DXR_VK_FORCE_GPU` when Unity is on Vulkan (previously it always set `DXR_D3D_FORCE_GPU`, a silent no-op there). The runtime honours it transitively: it steers the compositor's `VkPhysicalDevice`, and `xrGetVulkanGraphicsDevice2KHR` suggests the device matching the compositor's UUID.
- **App-selectable target GPU** (#242) — an app can now choose which GPU it runs on instead of being unconditionally pinned to the discrete one.
  - **`DisplayXRGpuPreference.Target`** (`Auto` | `Discrete` | `Integrated`), settable from app code before XR initialization (e.g. a `[RuntimeInitializeOnLoadMethod]`), plus a **Target GPU** field on the manifest settings asset (shown in Project Settings > XR Plug-in Management > OpenXR > DisplayXR).
  - **`Auto` (the new default behaviour at runtime) points the runtime at whichever adapter Unity actually landed on**, using the same dedicated-VRAM classification the runtime uses for its `igpu`/`dgpu` keywords. On the ordinary discrete path this resolves to the runtime's existing default, so nothing changes there; it takes effect only in the configuration that is broken without it. On a single-GPU box it is a no-op — adapters cannot diverge, so the runtime's default is left alone.
  - This closes the mismatch class behind #240 at the source: previously the plugin pinned Unity to the dGPU while the runtime independently suggested the dGPU, and any deviation (a panel driven by the iGPU, a manually-set GpuPreference, Unity's D3D12 device filter falling back) produced a cross-adapter eye bridge that presents black.

- **`DisplayXRLocal2D.maxRefreshHz`** (#244, PR #245) — optional cap on how often the Local2D overlay canvas re-renders. The component leaves its offscreen orthographic camera enabled, so the canvas re-rendered **every frame regardless of content**, and in provider mode every frame also paid a full-RT `Graphics.CopyTexture` into the bridge — wasteful for the typical static speech bubble or HUD. `maxRefreshHz` gates the camera's `enabled` flag from `LateUpdate`, with `SetDirty()` to force an immediate refresh and an automatic force when the panel rect moves; the bridge copy now follows the camera via `OnEndOverlayCamera`. **Defaults to 0 (every frame) — no behaviour change unless opted in.** Deliberately not the manual `Camera.Render()` path, which races the canvas rebuild (`willRenderCanvases` runs after `LateUpdate`) and shipped the intermittent-blank bubble in v2.8.2.

### Changed
- The post-build GPU pin honours the Target GPU setting instead of hardcoding `GpuPreference=2;`. `Integrated` writes `GpuPreference=1;`, `Auto` removes any per-exe entry so Windows decides. **Default remains `Discrete`, so existing projects rebuild identically.**

### Fixed
- **The post-build GPU pin never actually worked** — a pre-existing bug, present since the pin shipped. Unity's `outputPath` is forward-slash separated, but Windows matches `UserGpuPreferences` entries against the backslash form of the exe path, so every entry the plugin has ever written was silently ignored: visibly present in the registry, with no effect. Masked until now because Windows/Optimus defaulted these apps to the discrete GPU anyway — the pin was agreeing with a decision it wasn't making. Hardware-verified both ways: a forward-slash `GpuPreference=1;` left Unity on the dGPU; the identical entry with backslashes moved it to the iGPU. The processor now normalises the path and removes the stale forward-slash entry.
- The runtime's adapter steer is now set through a native `_putenv_s` + `SetEnvironmentVariableW` export rather than managed code. The runtime reads `DXR_D3D_FORCE_GPU` with `getenv()`, which reads the CRT's cached environment table — `SetEnvironmentVariableW` (what C#'s `Environment.SetEnvironmentVariable` calls) does **not** update it, so a managed-only set is silently ignored. Verified on hardware that a late-loaded DLL observes the value via `getenv()` under both `/MD` and `/MT` CRT linkage.

## [2.10.1] - 2026-08-02

### Fixed
- **GPU adapter mismatches now fail loudly instead of silently presenting black** (#240, #241). Two configurations let a healthy-looking Unity app measure as rendering while nothing reached the panel:
  - **D3D12 own-device path**: no adapter-mismatch check existed at all — a session whose own/session device diverged from Unity's device started successfully and presented black through the cross-adapter eye bridge (the ADR-032/#223 failure mode, reproduced on hardware). The provider now refuses to start, with actionable remediation, rather than presenting black.
  - **D3D11 zero-copy path**: the mismatch WARN was a single quiet line. It now names both adapters (LUID → DXGI description) and prints the exact knobs that align them (per-exe GpuPreference, the runtime's `DXR_D3D_FORCE_GPU` from v2.2.4, `-force-d3d12`).
  - **D3D11 fallback**: added an info line explaining that Unity's D3D12 device filter commonly denies integrated Intel GPUs, and that the D3D11 zero-copy backend is the supported path there (bypass: `-force-d3d12`).

## [2.10.0] - 2026-07-31

### Added
- `DisplayXRProvider.SetZoneFeather(index, featherPx)` (#238) — per-zone cosmetic edge-feather radius in client-window pixels, chained as `XrDisplayZoneFeatherDXR` on the zone at submit (display-zones spec v3, runtime#800/#803). Zone edges are **hard by default** on post-#804 runtimes; a zone wanting a soft composite edge (e.g. the desktop-avatar's zone-vs-band transition) opts in with an explicit radius. Cosmetic only — the published hardware wish stays binary; pre-v3 runtimes ignore the request (hard edges, no error). Survives session restarts; applies from the next submitted frame.

## [2.9.1] - 2026-07-30

### Added
- `DisplayXRProvider.TryGetViewerEyes(out left, out right)` / `TryGetViewerHead(out head)` — the world-space (Unity coords) positions of the two eyes the provider is rendering with this frame, from the render-ready `xrLocateViews` poses. This is the supported way for an app to read the tracked viewer position for head-coupled effects (billboards, lean-to-zoom, parallax UI). A missing native plugin is latched once rather than throwing per frame.

### Fixed
- **Face Viewer (Billboard) sample never tracked the viewer's head** (#236). It derived the head from `Camera.GetStereoViewMatrix(Left/Right)`, which returns the **same (mono) matrix for both eyes** in provider mode: Unity's C#-side stereo matrix cache is only written by `Camera.SetStereoViewMatrix()`, which the plugin no longer calls — per-eye poses reach Unity through the native frame desc (`deviceAnchorToEyePose`) and are consumed inside Unity's render loop, never round-tripped back into the C# camera. The sample's coincident-eyes guard therefore tripped every frame and the billboard silently fell back to the camera transform, on every pipeline and graphics API. `FaceViewer.TryGetViewerHead(cam, out head)` now forwards to `DisplayXRProvider.TryGetViewerHead` (signature preserved for v2.8.3 source compatibility; `cam` is unused). The sample README documents the correct APIs and why `GetStereoViewMatrix` is the wrong tool here.

## [2.9.0] - 2026-07-28

### Fixed
- **App-authored 3D zones were corrupted in the editor's docked weave-to-texture Play Mode** (#233, #234). An app that authors its own 3D zone (a 3D band with a 2D/Local2D band beside it — the `desktop-avatar` pattern) rendered with the content truncated and a matching black band, a visibly magnified/broken weave, and its 2D band missing. Two bugs, one stale assumption — *"the 3D zone is the full pane"*, true only while the provider was forcing it to be:
  - `dxr_prov_converge_gameview_zone()` paired the app's zone **offset** with the Game view pane's **extent**, producing a zone that overran the pane (e.g. `(0,284) 1728x576` → `(0,284) 1728x860` in an 860-tall pane) and a compositor viewport that overflowed its tile. Converge now *repositions* an app zone (pane origin + app offset, extent preserved, clamped) and never redefines its extent; the app-authored rect is recorded separately so converge is idempotent.
  - `dxr_prov_get_woven_canvas()` returned the **zone** as the GameView mirror's source rect. Since the mirror stretches that to fill the Game view, a sub-window zone was magnified — destroying the lenticular interlace and never sampling the 2D bands. It now returns the **pane**, which is what the runtime actually composites into the shared texture.
- **State pushed once before the session started was silently lost on every session restart** (#233, #234, #235). The editor's docked↔undocked switch restarts the display subsystem mid-play, and session stop clears the provider's session state; because each C#→native push is change-detected or once-only, nothing re-pushed. Fixed for all six affected paths — the 3D zone (both render paths, not just the docked one), the transparent-background opt-in (sessions came back **opaque**), extra/multi-zone rects, the Local2D bridge and rect, and the `DisplayXRWindowSpaceUI` bridge. Bridges are now re-acquired by detecting the native pointer change rather than assuming a non-null wrapper is still live — a wrapper around a destroyed resource accepted copies silently, so the failure had no error signature.

### Changed
- `dxr_prov_get_woven_canvas()` now reports the Game view **pane** rect rather than the active 3D-zone rect. Identical for apps that author no zone (the provider's forced zone equals the pane); different only where an app authors a sub-window zone, which is the case this fixes.
- `dxr_prov_set_transparent_background()`, `dxr_prov_set_zone_count()` and `dxr_prov_set_zone()` now persist their request across session restarts instead of applying only to the session that was live when they were called.

## [2.8.3] - 2026-07-28

### Added
- **Face Viewer (Billboard) sample** (#232): new UPM sample with a `FaceViewer` component that rotates an object to always face the tracked viewer's head. The head position is derived from the rendered stereo eye poses (midpoint of the per-eye view-matrix positions), with a camera-transform fallback when stereo poses aren't available. Exposes a public static `TryGetViewerHead` helper, and the sample README documents the raw physical-space eye/window APIs.

## [2.8.2] - 2026-07-24

### Fixed
- URP docked editor Game view was black in weave-to-texture Play Mode (#231): the boot splash's `WaitForEndOfFrame` stalled the docked GameView texture path, and the window-space UI (wsui) layer wasn't rendered on the texture path. Fixed by driving the wsui camera via an explicit `Camera.Render` and adding a native shader-blit GameView mirror so the woven stereo lands in the docked Game view. (BiRP/HDRP and the undocked present path are unchanged.)

## [2.8.1] - 2026-07-23

### Fixed
- Present-path output was too dark for Linear color-space projects (HDRP, URP default): the runtime's window present (undocked editor window + built player) applied no linear→sRGB encode. The provider now requests an sRGB swapchain for Linear projects on the present path so Unity encodes linear→sRGB on store (docked texture path and Gamma projects unchanged). (#229/#230)

## [2.8.0] - 2026-07-23

### Changed
- **Weave-to-texture GameView is now the editor Play Mode default** (#227, #228): pressing Play weaves the runtime's stereo **inside** the Unity Game view instead of a separate external window — dockable/maximizable, identical to a built player. Opt back into the previous external-window Play Mode with `DISPLAYXR_PROV_EXTERNAL_WINDOW=1`. (Promotes the v2.6.0 texture path, formerly probe-gated behind `DISPLAYXR_PROV_TEXTURE_PROBE`, to the default.)

### Added
- Workspace-tile shell weave now consumes `xrGetWorkspaceTileSizeDXR` so the provider renders at the shell-assigned tile size rather than a fixed window size (#225, #226).

### Fixed
- README/docs vendor-neutrality pass: neutralized the vendor name in the `sim_display` note, corrected `SIM_DISPLAY_ENABLE` guidance (sim_display is the automatic fallback), and de-staled the MinimalTransparent README to the provider architecture.

## [2.7.0] - 2026-07-18

### Added
- Workspace-tile weave mode: the DisplayXR Shell / IPC service now composites the runtime's woven stereo into a workspace tile. The provider renders with a null window handle (`windowHandle=NULL`), bridges frames on the D3D12 same-device path, and pairs its begin/end frame loop with the service. (#223, #224)

### Fixed
- Provider now quits on the shell's close/exit request: an `EXITING` session state drives `Application.Quit`, so a shell-initiated close cleanly tears down the player. (#223, #224)
- Begin/end frame pairing when `shouldRender=false`: the provider no longer leaves an unbalanced frame open on skipped-render frames. (#223, #224)

## [2.6.0] - 2026-07-16

### Added
- Weave-to-texture Play Mode: the runtime's woven stereo now renders **inside** Unity's editor Game view (dockable/maximizable, identical to a built player) instead of a separate window. Auto-switching docked/undocked hybrid — docked binds texture mode (shared-texture weave → Game-tab mirror-blit, DP `phase_off` correction) and undocked binds present mode (self-anchored). Includes live POV during host drag, layout-reset re-target, and D3D12 resize stability (atlas crop barrier + full `XR_KHR_D3D12_enable` swapchain-state contract). Windows/D3D-only; env-gated on the probe, additive (the external-window path is unchanged when off). The prior external-window Play Mode approach is archived at branch/tag `*/external-window-playmode`. (#740, #747)

### Fixed
- Docked Game-view interlace phase: corrected two anchor-vs-content RT-centring offsets (Unity centres the render target in the pane, +3px X, and draws it with a bottom margin, −4px Y → X-phase through the slanted lens), latched to stay stable through interactive resizes. (#740)
- Refreshed the committed Windows/macOS native binaries to the v2.5.0 post-rename CI builds so shipped and CI-built plugins match. (#219, #221)

## [2.5.0] - 2026-07-12
- 6acc285 feat!: rename DisplayXR extensions XR_EXT_* -> XR_DXR_* (DisplayXR/displayxr-runtime#734)
- 85d3afb chore: bump package.json version to 2.4.0 to match released v2.4.0 tag
- 5287e39 Provider: Metal Local2D + extra 3D display-zones composition layers (#206)
- f9c4b88 Release v2.4.0
- a5138d4 docs: point samples at the displayxr-unity-samples monorepo
- 1f50a08 ci: docs_only short-circuit for empty/marker pushes

## [2.3.2] - 2026-07-07

### Added
- D3D11 provider now supports MultiPass (BiRP), mirroring the D3D12 own-device-bridge MultiPass path in both D3D11 sub-modes: built-player zero-copy (two plain Unity-device per-eye textures + same-device CopySubresourceRegion + Flush) and editor own-device bridge (two shared single-slice per-eye textures + fence-ordered own-context CopySubresourceRegion). BiRP + D3D11 is now fully supported (editor + player) — the previous no-start gate is removed. HW-verified on RTX 3080. (#195)

### Changed
- Render-path policy: BiRP → MultiPass on both D3D11 and D3D12 (was D3D12-only). URP/HDRP unchanged (SPI both APIs). Docs (CLAUDE.md render-path table + IsSinglePassEligible) updated.

## [2.3.1] - 2026-07-07

### Changed
- HDRP now defaults to Single-Pass-Instanced (SPI) on both D3D11 and D3D12 (was MultiPass on D3D12). URP + HDRP both default to SPI on both APIs; BiRP stays MultiPass (D3D12-only). The earlier HDRP+D3D12 SPI gate (#191, "washed-out splash") was dropped — that washout is a pipeline-wide HDRP lighting issue, not an SPI regression. Render-path policy documented in CLAUDE.md + IsSinglePassEligible. C#-only; native DLL unchanged.

## [2.3.0] - 2026-07-06

### Added
- D3D11 graphics backend for the provider: zero-copy in built players; editor own-device bridge (separate ID3D11Device + NT-handle shared 2-slice bridge + shared ID3D11Fence) that resolves the Optimus editor Play-Mode deadlock. SPI-only (URP/HDRP); BiRP+D3D11 warns and no-starts.
- wsui HUD / Local2D / extra-zone secondary layers render on D3D11 (both zero-copy and bridge sub-modes).

### Changed
- Provider backend selected from IUnityGraphics renderer (D3D11 or D3D12); D3D12 path unchanged (byte-identical).

## [2.2.2] - 2026-07-05

### Fixed
- Scene-view display-rig eye gizmo now tracks the window: the provider publishes display info + the runtime's Kooima canvas (window rect on the panel + physical size) to shared state, so the gizmo's eyes and convergence-plane aspect follow window move/resize instead of showing panel-relative fallbacks (follow-up to #189).

## [2.2.1] - 2026-07-05

### Fixed
- Scene-view eye-position gizmos were frozen at nominal under the provider; the provider now
  publishes live raw eye positions to shared state so the gizmo tracks head movement (#189).

## [2.2.0] - 2026-07-05

**URP off-axis simplification + HDRP support, plus the two already-merged cleanups (#185 meta hygiene, #186 preview-close-stops-play).** The provider now hands Unity a **full per-eye projection matrix** instead of half-angle FOVs, so URP and HDRP both consume the off-center Kooima frustum correctly with no per-pipeline fix. The URP `KooimaProjectionFixFeature` is removed. No app-facing API change; the projection change is internal to the native provider. Hardware-verified on RTX 3080 across BiRP, URP (2D-UI + transparent w/ foreground clip + click-through), and HDRP (#22, #166 M3).

### Changed
- **Provider hands Unity a full projection matrix** (`kUnityXRProjectionTypeMatrix`) — all four frame-desc projection sites (SPI + Multi-Pass, primary + extra-zone) now build a column-major GL-clip matrix from `XrView.fov` via the new `dxr_prov_build_projection` helper (same matrix as the stereo-readback path), instead of `kUnityXRProjectionTypeHalfAngles` + `tanf`. This carries the off-center frustum shear in the matrix itself, which URP and HDRP consume correctly (previously URP re-derived a projection from the half-angles and mangled strongly off-center frustums — Unity #1328435).

### Removed
- **URP `KooimaProjectionFixFeature`** (#22/#127) — the `ScriptableRendererFeature` that re-pushed the correct per-eye projection on URP is deleted, along with `DisplayXRUrpAutoWire` and the `DisplayXR > Setup URP Projection Fix` / `Auto-Wire URP Projection Fix` menu items. It is no longer needed now that the provider delivers a full projection matrix. **Migration:** URP projects that previously had the "Kooima Projection Fix" renderer feature auto-wired will show a harmless *missing script* entry on their URP renderer after upgrading — remove that renderer-feature entry (the projection is correct without it). The opt-in `DisplayXR > Setup URP Foreground Clip` and the `DisplayXR/ForegroundClipURP` shader are unchanged.

### Added
- **HDRP off-axis support** (#22, #166 M3) — HDRP consumes the provider's projection matrix natively (no fix code, no URP package required). A new `displayxr-unity-test-hdrp` regression repo covers it.

## [2.1.0] - 2026-07-04

Internal cleanup only — **no public API change**. Every C# P/Invoke export is preserved and the shipped Windows DLL is byte-identical in size. This release finishes Task 3 of the hook-removal epic (#166): the dead OpenXR-hook graphics-backend plumbing that survived the v2.0.0 hard-removal is now deleted.

### Removed
- **Dead hook graphics-backend plumbing** (#166, PR #183) — the six `GraphicsBackend` translation units and the readback subsystem (only ever driven by the removed OpenXR API-layer hook / SA preview) are deleted.
- **Hook function-pointer trampolines** — `s_real_*` / `s_next_gipa` hooked `xrGetInstanceProcAddr` fn-pointers and `win32_inject_window_binding` removed.
- **Dead hooked/standalone submission paths** — the hooked and standalone wsui + Local2D composition-layer submission code paths (unreachable under the provider) removed.

### Changed
- No behavioral change to the shipping provider path. The removal is confined to code that was already unreachable after the v2.0.0 hook hard-removal; provider rendering, transparency, zones, Local2D, and wsui are unaffected.

## [2.0.0] - 2026-07-03

**Provider-only (breaking).** The custom **`IUnityXRDisplay` display provider** is now the *sole* rendering path. The legacy OpenXR API-layer hook and the standalone (SA) editor-preview session/window — soft-deprecated in v1.24.0 — are **hard-removed** (#166, PR #177). Play Mode runs the provider directly and *is* the preview; there is no separate preview window. Apps that referenced the removed hook/SA/preview symbols must migrate to the provider surface before upgrading.

### Removed (breaking)
- **OpenXR API-layer hook** — `DisplayXRFeature` and `displayxr_hooks.cpp` deleted. Re-homed glue moved to `displayxr_native_shared.cpp`; native headers renamed (`displayxr_hooks.h`→`displayxr_exports.h`, `displayxr_hooks_internal.h`→`displayxr_backend.h`).
- **Standalone (SA) editor-preview** session + preview window — `DisplayXRPreview*` / `GameViewOverlay` C# and the SA preview code paths removed.
- **Removed public native exports** — `displayxr_request_display_mode`, `displayxr_standalone_*`, and the `DisplayXRPreviewInput` surface are gone. The SA render-to-atlas core (`displayxr_standalone*`) is kept **on disk but not compiled** (dormant), reserved as the seed for a future many-view "quilt" render path.

### Added
- **ADR-007 render-path-by-view-count guard** — documents the provider (≤8 views) vs future quilt (>8 views) split; the provider emits a one-shot WARN when a display advertises more than 8 views (Unity's `IUnityXRDisplay` caps at 8 views/frame).

### Fixed
- **Click-mask** — `displayxr_set_canvas_rect` re-homed (commit 0c3ee9b) after the hook translation unit was removed, restoring the canvas-rect / hit-mask path under the provider.

### Changed
- **Docs + `CLAUDE.md` are provider-only** — hook/SA/preview-window references retired; superseded ADRs marked historical. `docs~/architecture/xr-display-provider.md` is the current reference.

## [1.24.1] - 2026-07-02

### Fixed
- **Native provider now deploys into player builds (#166).** Unity's player build did not
  auto-include this package's native library (`displayxr_unity`) or its
  `UnitySubsystemsManifest.json` — unlike a first-party XR package, the custom
  `IUnityXRDisplay` provider package isn't recognized by Unity's XR build pipeline, so a clean
  consumer build shipped without the native provider and the app failed to weave. A new post-build
  step (`DisplayXRProviderRuntimeDeploy`) copies the shipped native binary + subsystem manifest into
  the player's data folder (Windows `_Data/Plugins/x86_64` + `_Data/UnitySubsystems/DisplayXR`; the
  macOS `.app` equivalents), mirroring how the existing build processor deploys the macOS OpenXR
  loader. Fixes clean `#upm` consumer builds (previously the bits had to be hand-copied).

## [1.24.0] - 2026-07-02

The custom **`IUnityXRDisplay` display provider becomes the shipping rendering path** (epic #166). The provider drives the DisplayXR runtime directly — Single-Pass-Instanced on URP + Windows + D3D12, MultiPass elsewhere — replacing the legacy native OpenXR-hook path for the primary workflow. The old `DisplayXRFeature` hook is soft-deprecated (`[Obsolete]`) but still functional. The repository is relicensed to **Apache-2.0**.

### Added
- **Custom `IUnityXRDisplay` display provider** (#166) — a Unity display provider that drives the DisplayXR runtime directly instead of intercepting Unity's OpenXR pipeline. Delivered across milestones M1 (provider skeleton), M1b (bridge — full stereo SPI weave on the Leia panel), and M2 (native-app parity control plane + cross-device handoff, in-app one-window weave).
- **SPI-vs-MultiPass gating by render pipeline** (#166) — Single-Pass-Instanced on URP + Windows + D3D12, MultiPass elsewhere.
- **Transparency + arbitrary-N 3D display zones + Local2D** under the provider (#166) — per-zone swapchain/bridge/locate/pass, multi-zone transparent mask, and LMB cyclopean hit-test.
- **Per-eye foreground clip on both pipelines under the provider** (#166) — BiRP foreground clip shader + MultiPass post-process AA, and per-zone/per-eye URP foreground clip.
- **Live tile reallocation** (#172) — zone-rect tile realloc for primary + extra zones and realloc on window resize.
- **App-owned / dedicated / self-host weave targets** (#173) — provider defaults to an app-owned window; self-host behind `DISPLAYXR_PROV_SELFHOST`; a dedicated movable weave window for in-editor Play Mode.
- **Provider runs in Play Mode** (#171) — provider-aware editor status; `xreditorsubsystem` keyword so the display subsystem is discoverable in-editor.
- **App-facing atlas screenshot** (`I` key) via `XR_DXR_atlas_capture` — screenshot parity with the hook path (#140).
- **Shared smooth 2D↔3D mode-switch sequencer** (`DisplayXRModeSwitch`) (#172).
- **Window-space UI (HUD) composition layer** under the provider (#166).
- **DLL code-signing** in the `.tgz` and `upm` branch (#167).

### Fixed
- **Provider hardware fixes** (#166): dedicated-window drag/input/teardown; keyboard input under the overlay via focus/raw-input hooks; Unity window-drag bracketing for SR phase-snap; single-application rig pose so the URP foreground clip tracks the moving display plane; URP `eye_world` view+proj for silhouette match; publish URP foreground-clip globals for the camera-centric rig; route hardware 2D/3D mode requests to the provider session; keep zones active in 2D so zoned content stays in its band; honor hardware 2D mode by submitting one full-res view; provider-aware boot splash.
- **Multi-rig switch** (#166): render only the active rig camera so multi-rig switching is correct.
- **Cross-platform link** (#166): guard provider mode-routing behind `_WIN32` so macOS/Linux link.
- Doc correction: built apps are 2-view only (no view synthesis) (#165).

### Changed
- **Legacy OpenXR-hook `DisplayXRFeature` soft-deprecated** (`[Obsolete]`) (#166) — the provider is now the shipping path; the hook remains functional for compatibility.
- **Repository relicensed to Apache-2.0** — vendor-neutral `NOTICE`; vendored OpenXR headers stay BSL-1.0.

## [1.23.0] - 2026-06-28

### Added
- **Single-Pass-Instanced (SPI) stereo rendering** on URP + Windows + D3D12, auto-gated by platform and runtime version (requires DisplayXR runtime >= v1.26.1); falls back to MultiPass otherwise (#162).

### Changed
- Rewrote `docs~/architecture/hook-chain.md`: two rendering paths, `PRIMARY_STEREO` clarification, SPI corollary, and an overlay/runtime-integration note (#163).

## [1.21.0] - 2026-06-19

### Added
- **`XR_DXR_display_zones` port — 3D display zones**: the plugin renders into runtime-advertised display zones, sizing the 3D eye render to `xrGetDisplayZoneRecommendedViewSize` (via `renderViewportScale`) so the zone-sized stereo render no longer leaks a band under zoom.
- **Local2D composition layer (#439/#491)** — modern 2D-over-3D path: a `DisplayXRLocal2D` component composites a 2D layer over the 3D scene.
- **Avatar-style windowing primitives** on the transparent overlay: native toggle-decoration (B), keyboard window resize, drag-move, get/set overlay window position (for app-side persistence), and consume-overlay-close-request (close-to-quit). Window-chrome UI policy moved out of the plugin into the app.

### Fixed
- **URP per-eye view (#127)**: each eye now renders with the runtime's `eye_world` VIEW matrix instead of URP's view, fixing the off-axis URP path.
- Local2D bubble vanish under foreground clip.

### Changed
- **Window-chrome UI policy moved out of the plugin into the app** — the plugin exposes native windowing primitives (decoration toggle, resize, position get/set, close-request) and the app owns the UX policy.

### Fixed
- **`XR_DXR_view_rig` SPEC_VERSION 3 compatibility** (native): the runtime advanced the extension to SPEC 3, which adds a trailing `metersToVirtual` float to `XrCameraRigDXR`. The plugin shipped the SPEC 2 struct, so against a SPEC 3 runtime the runtime read that field past the end of the plugin's struct for **camera-centric** rigs (`DisplayXRCamera`) — undefined value (best case 0 → runtime's pre-v3 default of 1.0, worst case garbage → wrong world scale). The plugin now declares SPEC 3 and writes `metersToVirtual = 1.0f` (scene scale is already folded into `convergenceDiopters`, so this exactly preserves pre-v3 behavior). **Display-centric rigs (`DisplayXRDisplay` → `XrDisplayRigDXR`) were unaffected** — that struct is byte-identical across SPEC 2/3 — so the transparent/2D-UI display-centric demos already worked on a SPEC 3 runtime; this fixes the camera-centric path. Detection remains name-based (no version gate).

## [1.20.0] - 2026-06-15

### Added
- **URP off-axis projection fix** (#127/#129): URP ignores `Camera.SetStereoProjectionMatrix` (Unity #1328435) and builds each eye's projection from `views[i].fov`, which it mishandles for strongly off-center window-relative Kooima frustums (head x<0 shifts/deforms — the prior "URP off-center" known limitation). A new URP-guarded sub-assembly (`Runtime/URP/`, `Editor/URP/`) ships **`KooimaProjectionFixFeature`**, a `ScriptableRendererFeature` that re-pushes the runtime's correct per-eye `leftProj`/`rightProj` via `cmd.SetViewProjectionMatrices` at `BeforeRenderingOpaques` (URP pushes the projection once per eye-pass at camera setup, so it sticks). Has a NaN/identity startup guard. **Auto-wired** into the URP renderer when a DisplayXR rig is in an open scene (`DisplayXRUrpAutoWire`; toggle `DisplayXR > Auto-Wire URP Projection Fix`, or run `DisplayXR > Setup URP Projection Fix`).
  - The sub-assembly is gated by `defineConstraints: ["DISPLAYXR_URP"]` + a `versionDefines` that only defines `DISPLAYXR_URP` for `com.unity.render-pipelines.universal >= 17.0.0` (RenderGraph), so BiRP-only and older-URP projects never compile it. Requires **URP 17 / Unity 6**.
- **Per-eye foreground clip on URP** (opt-in, #57/#129): a `DisplayXR/ForegroundClipURP` shader (in `Runtime/URP/Shaders/`, deliberately **not** in `Resources/` to keep BiRP builds safe — the #130 revert) does a per-eye depth-based foreground cut. The rig publishes both per-eye fars + eye positions via the `_DXRForegroundFar`/`_DXREyePosL`/`_DXREyePosR` globals; Unity's built-in `FullScreenPassRendererFeature` + a shipped material do the clip. When the clip is active, `KooimaProjectionFixFeature` re-pushes the off-axis projection with the **camera's full far** (rebuilding only the depth terms, off-axis shear untouched) so the scene renders fully and the shader's `eyeZ` reconstruction stays consistent with `_ZBufferParams` — the shader, not the projection, makes the per-eye cut. Wire with `DisplayXR > Setup URP Foreground Clip`.

### Changed
- The rig's URP branch (`DisplayXRDisplay`/`DisplayXRCamera.OnCameraPreRender`) no longer clamps `Camera.farClipPlane` to a single shared foreground far. Projection is now owned by `KooimaProjectionFixFeature`; the rig only publishes the per-eye `_DXRForegroundFar` globals for the opt-in clip pass (inert if that pass isn't wired). BiRP is unchanged (still `SetStereoProjectionMatrix`).

### Notes
- URP transparent overlays also require the per-project Player Setting **Preserve Framebuffer Alpha** (`preserveFramebufferAlpha = 1`); the plugin cannot set it at runtime. HDRP gets no off-axis fix (the RendererFeature is URP-only).

## [1.19.0] - 2026-06-09

### Changed
- **Kooima projection is now owned by the DisplayXR runtime via `XR_DXR_view_rig`** (`DisplayXR/displayxr-runtime#396` W7, ADR-024). The plugin no longer computes Kooima: it chains an `XrDisplayRigDXR`/`XrCameraRigDXR` descriptor (scene transform + the handful of tunables) onto `xrLocateViews` and consumes render-ready `XrView{pose, fov}` — on **both** the built-app hook path and the standalone editor-preview session. The former vendored/`displayxr::math` display3d/camera3d Kooima math is removed (~500 lines, plus `displayxr_kooima.{cpp,h}`; the `displayxr::math` link is dropped). The P/Invoke surface and C# API are unchanged.
  - **⚠️ Requires a DisplayXR runtime that advertises `XR_DXR_view_rig` (SPEC_VERSION 2) _and_ the #396 W7 window-metrics fixes — both ship in runtime `v1.16.0` (bundle `0.17.0`).** Against an older runtime the plugin emits a one-shot WARN and passes the raw views through, which renders **no stereo**. Update the runtime to `0.17.0`+ before installing this plugin version.
- The BiRP per-eye projection override (`SetStereoProjectionMatrix`) is **retained and always applied**. A probe showed BiRP consumes `views[i].fov` directly when the window is centered, but for **window-relative off-center** windows the rig fov is a sheared off-axis frustum that Unity's XR fov→projection path mishandles (over-separates the eyes) — so the plugin keeps building the projection itself. BiRP also keeps the `SetStereoViewMatrix` + `FlipViewZ` handedness shim.
- Foreground-only clip (#57 family) is preserved under the rig path: the rig fov is clip-independent, so the per-view far plane is rebuilt app-side (display rig = eye→display-plane distance; camera rig = convergence distance) — BiRP via `SetStereoProjectionMatrix`, **URP via `Camera.farClipPlane`** (URP ignores `SetStereoProjectionMatrix`).

### Fixed
- macOS (Metal): Gamma-space projects now downgrade the sRGB eye swapchain to UNORM on the Metal backend too (the branch was missing), fixing washed-out / overexposed output on macOS.
- macOS C# compile: a Windows-only fullscreen-overlay P/Invoke is now correctly guarded for Windows (#147) — it was latent because CI only builds the native plugin.
- Sample `DisplayXRInputController`: mouse-look drag is smooth again (uses `Mouse.current.delta` instead of a pointer-position diff).

### Known limitations
- **URP off-center window-relative Kooima**: URP ignores `SetStereoProjectionMatrix`, so the off-center frustum shear cannot be injected; centered / fullscreen URP is correct. (BiRP handles off-center.)

## [1.18.0] - 2026-06-09

### Added
- **DisplayXR boot splash on the zero-disparity plane** (#147): a DisplayXR logo + "for Unity" splash now renders on the zero-disparity plane as an on-by-default overlay. Opt out via the `DISPLAYXR_NO_SPLASH` environment variable. Ships with an accompanying UPM sample.

### Fixed
- Splash teardown now flushes the eye buffers on overlay teardown, avoiding a frozen atlas tile after the splash dismisses (#147).

### Changed
- CI: drift-guard fails the build if `displayxr::math` is re-vendored (`DisplayXR/displayxr-runtime#396` W5).

## [1.17.0] - 2026-06-05

### Changed
- **Kooima math now comes from the shared `displayxr::math` library** ([DisplayXR/displayxr-common](https://github.com/DisplayXR/displayxr-common) @ v0.2.0, pinned via CMake FetchContent) instead of vendored copies of `display3d_view.{c,h}` / `camera3d_view.{c,h}` (`DisplayXR/displayxr-runtime#396` W3 — last consumer; net −994 lines). Behavior-preserving: the projection convention is unchanged (GL `[-1,1]`, Unity converts via `GL.GetGPUProjectionMatrix`), `Camera.nearClipPlane`/`farClipPlane` are still honored as absolute view-space distances, and the foreground-only mode keeps its exact per-view semantics. The window-relative / canvas sub-rect Kooima input-prep (rect → screen meters + eye shift + Y-flip) in both the hooks path and the standalone editor-preview path is now the library's `display3d_resolve_window_rect()` (Layer 1). P/Invoke surface and C# API unchanged.

### Fixed
- The standalone (editor-preview) camera-centric path read an uninitialized foreground-only flag; the field is gone with the shared-library migration.

## [1.16.0] - 2026-06-05

### Changed
- Atlas screenshot filenames adopt the runtime-owned suffix `<stem>-<N>_atlas_<viewCount>_<cols>x<rows>.png` (XR_DXR_atlas_capture spec v2, `DisplayXR/displayxr-runtime#425`). The live `xrCaptureAtlasDXR` path now passes a bare `<stem>-<N>` prefix (no pre-baked `_<cols>x<rows>`) and lets the runtime own the `_atlas_…` tokens, so the final name no longer duplicates the layout (`..._2x1_atlas_2_2x1.png`). The editor-preview (app-side) path writes the same name so both share one sequence counter.

## [1.15.0] - 2026-06-04

### Changed
- **The 'I'-key atlas screenshot is now runtime-owned via `xrCaptureAtlasDXR`** (XR_DXR_atlas_capture, spec v1) for live OpenXR sessions (#140, #396 W6). A live session hands the runtime a path prefix; the runtime reads back its own composited atlas and writes `<prefix>_atlas.png`. The plugin no longer does an app-side `AsyncGPUReadback` or a hidden-camera Kooima re-render on the live path. New public API `DisplayXRFeature.CaptureAtlas(pathPrefix, projectionOnly)`. **Requires a DisplayXR runtime that advertises `XR_DXR_atlas_capture`** — against older runtimes the capture logs `…unavailable` and is a no-op (no crash). The editor-preview (standalone-session) path is unchanged: it still encodes the atlas RT app-side, since there is no runtime OpenXR session in pure-editor preview.

### Fixed
- Live-path screenshot no longer captures the white feedback flash. The flash draws into the same eye buffers the runtime composites for the capture, so arming it immediately whited out the saved atlas; the flash is now deferred a few frames so the runtime grabs the clean atlas first (#140).

## [1.14.0] - 2026-06-01

### Added
- Fullscreen 2D-surround region-editor support for the transparent overlay (#131): opt-in `displayxr_set_fullscreen_overlay_pref` births the overlay covering the monitor minus 1px (DWM-composited, covers the taskbar); new `displayxr_set_overlay_cursor` for app-driven overlay cursor shapes.
- `displayxr_get_canvas_rect_px` binding + sub-rect-aware cyclopean raycast in `DisplayXRTransparentOverlay` so LMB-rotate works with an active canvas sub-rect (#131).

### Fixed
- Startup white flashes + hang with a fullscreen transparent overlay: an exact-monitor window tripped Windows fullscreen-optimization / independent-flip (DWM-alpha bypass); the overlay is now born 1px short of the monitor to stay DWM-composited (#131).

### Changed
- Coarse `[+ms]` relative timestamps on every native log line.

## [1.13.0] - 2026-05-31

### Added
- Per-pixel surround click-through mask: `displayxr_set_overlay_surround_mask(mask, mask_w, mask_h, dst_x, dst_y, dst_w, dst_h)` registers the exact shape of a 2D surround element (e.g. a comic bubble with a triangular tail) as an alpha mask, RLE-unioned into the transparent-overlay `SetWindowRgn` region so the empty area beside the shape keeps routing clicks to the desktop — which the single bounding rect (`displayxr_set_overlay_surround_rect`) could not express. Windows hooked path; macOS resolves via the C# EntryPointNotFound fallback. (#131)

## [1.12.0] - 2026-05-31

### Fixed
- Sub-rect-aware Kooima — physically-correct 3D inside the 2D-surround canvas sub-rect (the frustum/FOV + convergence are now computed for the sub-rect the content actually weaves into, not the full window; no change when no canvas rect is set). (#131)

## [1.11.0] - 2026-05-30

### Added
- **2D surround on the hooked path (#131): high-res 2D content composited post-weave over the woven 3D.** A D3D12 fence-synced surround manager + `DisplayXRSurround` component render a full-resolution 2D layer (e.g. a text bubble) over the woven stereo image, confined to a canvas sub-rect. (#131)
- 2D surround on the standalone session too — works in both Editor Preview and Play Mode. (#131)
- Surround foundation: v7 extension typedefs + hooked canvas-rect re-apply. (#131)

### Fixed
- macOS build: guard Win32-only `sa_push_canvas_rect_to_runtime` calls so the standalone build compiles on macOS. (#131)
- Sub-rect-aware transparent-overlay click-through and a solid silhouette mask for the surround region. (#131)
- Silhouette mask: pin clip-space z so the near/far planes don't carve wedges out of the mask. (#131)
- Surround no-bubble: size the layer to the HWND weave target instead of the panel dimensions. (#131)
- `DisplayXRSurround` retries setup until the display dimensions are valid. (#131)
- Standalone runtime load failing with `ERROR_MOD_NOT_FOUND` (126) via an altered-search-path fix. (#131)

### Changed
- Documentation (CLAUDE.md): streamlined build steps, pruned runtime cruft, and documented independence from the runtime `versions.json` matrix.

## [1.10.0] - 2026-05-26

### Added
- Vulkan rendering backend for Windows, including a Vulkan editor standalone-preview backend. (#122, #124)

### Fixed
- Vulkan: correct dark-image/gamma via VkFormat sRGB→UNORM downgrade. (#122)
- Vulkan: standalone-session binding + CreateExternalTexture handle on the Vulkan editor path. (#124)
- Build post-process tolerates a locked app-icon file (DisplayXR Shell holds icons open) instead of failing.

## [1.9.0] - 2026-05-25

### Added
- Rig-level post-process FXAA anti-aliasing pass (`DisplayXRPostAA`) with a `postProcessAntiAliasing` toggle on DisplayXRCamera/DisplayXRDisplay. (#121)

### Fixed
- Preview-path silhouette aliasing via MSAA intermediate atlas RT. (#120)

### Changed
- **Post-process anti-aliasing now defaults to ON on DisplayXR rigs.** Unity drops MSAA on the XR eye render target (submits sampleCount=1 on D3D12 and Vulkan), so the plugin applies an FXAA pass to restore soft edges. This is a behavior change for existing projects (an extra per-eye blit, negligible cost). Built-in Render Pipeline only — under URP/HDRP `OnRenderImage` does not fire and the pass is a no-op; disable per-rig via the inspector toggle if not wanted. (#121)

## [1.8.1] - 2026-05-23

### Fixed
- Edit Mode preview: gizmo now updates real-time during window drag. (#119)

## [1.8.0] - 2026-05-23

### Added
- Window-relative gizmo + real-time resize intercept: per-eye Kooima frustum gizmos now track the standalone preview window during resize/move, with the resize intercept pushing canvas updates so visualization stays in sync with the live render canvas. (#111, #118)

### Changed
- Documentation: updated deployment notes for the post-#263 plug-in architecture. (#117)

## [1.7.3] - 2026-05-21

### Added
- Scene-view per-eye Kooima frustum gizmos for visualizing stereo projection in the editor. Extended to N views via standalone preview state, with display-centric m2v + scale-as-zoom applied and gating reworked so selection drives Edit Mode while the active rig drives preview. Includes filled-sphere eye glyphs (bumped to 3 cm) for visibility and accepts untracked-but-valid sim_display poses. (#111)

### Fixed
- macOS URP centering: N-view Kooima path now includes URP head-pose compensation so URP scenes render centered. (#115)
- Play Mode default-to-2D + macOS window-relative Kooima in built apps.
- Kooima frustum: near + far planes are now parallel to the display. (#111)
- Stale native bundle: catch `EntryPointNotFoundException` so older binaries fail gracefully. (#111)
- Guard hit-mask push for macOS compile. (#111)

### Changed
- Ship CI-built macOS bundle with N-view accessor. (#111)

## [1.7.2] - 2026-05-18

### Fixed
- Editor compile on Unity 6.0.x: reverted three Unity 6.1+ APIs in `Editor/DisplayXRPreviewSession.cs` back to cross-version-safe equivalents — `Camera.GetEntityId` → `GetInstanceID`, `EditorUtility.EntityIdToObject` → `EditorUtility.InstanceIDToObject`, and single-arg `FindObjectsByType<T>(FindObjectsInactive)` → two-arg `FindObjectsByType<T>(FindObjectsInactive, FindObjectsSortMode)`. Partners on Unity 6000.0.x were hitting 5 compile errors when importing the package; this restores Unity 6.0+ compatibility without affecting Unity 6.1 behavior. #109 (#110)

## [1.7.0] - 2026-05-14

### Added
- Transparent overlay: per-pixel silhouette click-through region (#57). Plugin computes a per-eye silhouette mask, unions both eyes, and applies it cross-process via `SetWindowRgn` so the OS-level hit-testing matches the rendered avatar shape — clicks land on the avatar; non-silhouette pixels pass through to the desktop. Replaces the prior coarse rect-based click-through. #105

### Fixed
- 2D UI window-space composition layer: set `XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT` on the layer flags so the runtime compositor blends UI textures with the documented unpremultiplied-alpha convention. Eliminates dark fringing around anti-aliased UI edges on transparent backgrounds. #105

## [1.6.0] - 2026-05-13

### Changed (breaking)
- Windows transparent overlay is now **alpha-native end-to-end** — same path as macOS. Unity emits per-pixel alpha to the swapchain (`SetEnvironmentBlendMode(AlphaBlend)` is no longer gated to macOS) and the runtime DP composes the captured desktop content under each tile pre-weave + alpha-gates post-weave. Anti-aliased silhouettes get true soft alpha; the v1.3.0 "hard-mask alpha (0 or 1) on Leia hardware" known limitation is gone.
- **Removed** the chroma-color workaround:
  - `DisplayXRTransparentOverlay.RequestChromaKey(Color)` static method
  - `DisplayXRTransparentOverlay.chromaKeyColor` field/property
  - Native `displayxr_set_transparent_chroma_key()` export
  - Internal `transparent_chroma_key_color` shared state
  - `colorKey` argument on `displayxr_set_transparent_overlay()` (signature is now `(enabled, topmost)`)
  - Comments / docs / sample text referring to the chroma color
  - The Camera clear in `OnEnable` is now unconditionally `(0,0,0,0)` on both Windows and macOS.
  - Apps that called `RequestChromaKey` will get a compile error; just delete the call — the alpha-native path is automatic. Resolves `DisplayXR/displayxr-unity#103`.

### Compatibility
- Requires a DisplayXR runtime that (a) advertises `XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND` on the Windows D3D11/D3D12 service compositor and (b) implements the compose-under-bg + alpha-gate DP path (formerly tracked as runtime#190). Older runtimes will fail `xrEndFrame` validation because they don't enumerate `ALPHA_BLEND` — same failure signature as v1.5.6 → v1.5.12. Update both plugin and runtime in lockstep.
- macOS path unchanged.

## [1.5.13] - 2026-05-13

### Fixed
- Windows transparent overlay regression from #85: `SetEnvironmentBlendMode(AlphaBlend)` is now gated to macOS. The Windows DisplayXR runtime (<= v1.3.0-6) does not enumerate `ALPHA_BLEND`, so Unity rejected the call and every `xrEndFrame` failed validation — content never reached the swapchain. Windows transparency continues to use the chroma-key path.

## [1.5.12] - 2026-05-14

### Fixed
- macOS: `displayxr_macos_set_window_borderless` switched to true `NSWindowStyleMaskBorderless` (= 0). v1.5.11's "titled but visually empty" approach left a 1-2 px top-edge contour visible. The earlier concern that mask=0 would break keyboard input (per Cocoa's default `canBecomeKeyWindow=NO`) turned out to be a separate bug (sample's `HAS_INPUT_SYSTEM` gate, fixed in v1.5.11). Empirically Unity's `PlayerWindow` overrides `canBecomeKeyWindow` to return YES regardless of mask, so true borderless works for keyboard. Retains the defensive `makeKeyAndOrderFront:` + `activateIgnoringOtherApps:` after the styleMask change. #101

## [1.5.11] - 2026-05-14

### Fixed
- `Samples~/DefaultInputController/DisplayXRInputController.cs` (default input sample): switched the input-system gate from `HAS_INPUT_SYSTEM` to `ENABLE_INPUT_SYSTEM`. `HAS_INPUT_SYSTEM` is the plugin's internal `versionDefines` symbol — only visible inside the plugin's asmdef. After the v1.5.9 refactor moved the sample into user `Assets/`, the symbol wasn't defined there, so the keyboard helpers fell through to legacy `Input.GetKey` (returns false in projects using New Input System only). WASD / V / Space / I / F11 silently broken in the sample since v1.5.9. `ENABLE_INPUT_SYSTEM` is Unity's official symbol set by Player Settings → Active Input Handling, visible to all assemblies. #100
- macOS: `displayxr_macos_set_window_borderless` now defensively re-keys the window after the styleMask change (`makeKeyAndOrderFront:` + `NSApp activateIgnoringOtherApps:`). In observed runs the Cocoa default kept the window key on its own, but this guards against future quirks. Also slims diagnostic logs from three lines to one. #100

## [1.5.10] - 2026-05-14

### Added
- macOS: `displayxr_macos_set_window_borderless(int enabled)` primitive. Toggles Unity's configured NSWindow between borderless (no title bar / close / minimize / resize chrome — avatar/floating-window look) and the saved original style mask. App-controlled; default behavior unchanged for existing apps. Save/restore symmetric. Drag stays via the cursor-anchored API (begin/update/end_window_drag) — Cocoa's default title-bar drag is gone with the title bar. #98

## [1.5.9] - 2026-05-14

### Changed (breaking for consumers using DisplayXRInputController)
- `DisplayXRInputController` moved out of plugin `Runtime/` into `Samples~/DefaultInputController/`. Plugin Runtime now contains only mechanisms (cursor polling, rig manager, mode setter); input policy lives in app code. Consumers import via Package Manager → DisplayXR → Samples → "Default Input Controller". Same class name, same `DisplayXR` namespace, same fields — just sourced from the project's `Assets/` folder. Scenes referencing the old Runtime type will fail to deserialize until the sample is imported. No deprecation shim — a shim sharing the namespace would collide with the imported sample. #97
- `DisplayXRNative` promoted from `internal` to `public` (class + all P/Invoke methods + `LogCallback` delegate). Enables the sample (now in user Assets/) to call the same bindings the plugin uses. Stability contract: method signatures track underlying native exports; prefer high-level wrappers (`DisplayXRFeature`, `DisplayXRTransparentOverlay`, `DisplayXRRigManager`) where they exist.

### Added
- `DisplayXRInputController.scrollZoomEnabled` field (sample) — parallel to `mouseLookEnabled`. Apps that drive their own scroll-based zoom can set false to opt out of the controller's built-in scroll → camera transform / FOV change.
- macOS `ConsumeWheelDelta` now returns real values (was Win32-only / 0 on Mac). `DisplayXRTransparentOverlay`'s Mac LateUpdate branch accumulates `Mouse.current.scroll.y × 120` per frame; same Win32-unit semantics as the Win32 path. Unblocks `WheelZoomVHeight`-style app wheel handlers on Mac.

### Migration
- Existing apps with `DisplayXRInputController` in scenes need to import the sample. After import, the project-owned copy in `Assets/Samples/com.displayxr.unity/.../Default Input Controller/` resolves scene references via the preserved meta GUID — no scene edits required.

## [1.5.8] - 2026-05-14

### Added
- `DisplayXRInputController.mouseLookEnabled` field (default true) to opt out of the controller's built-in left-mouse-drag → camera rotation. Apps that drive their own hit-tested left-drag interactions (e.g. `DragRotateCube` on a scene target) can set it to false to reserve left-drag for the app's hit-tested target. WASD movement, scroll zoom, and keyboard controls are unaffected. #96

## [1.5.7] - 2026-05-14

### Added
- macOS: cyclopean per-triangle hit-test + onPointer events ported from the Win32 path to the Mac overlay's LateUpdate. `DisplayXRTransparentOverlay.onPointerEnter/Exit/Down/Up/Click` now fire on Mac, allowing app code to know when the cursor is over a clickable renderer. Side effects: `DragRotateCube` left-click-drag-rotate-tiger now works on Mac (was silently no-op), and the test repo's `MacRightDragMoveWindow` can gate right-drag-to-move on the cursor being on the tiger. Hit-test logic mirrors Win32 (UpdateBakedHitColliders / TryGetStereoMatrices / BuildCyclopean / TryBuildEyeRay) with the Win32-only click-through plumbing (`displayxr_set_overlay_hit_*`) skipped — Mac click-through is future Phase 2 of #85. #95

## [1.5.6] - 2026-05-14

### Added
- macOS: cursor-anchored window-drag API (`displayxr_macos_begin_window_drag` / `_update_window_drag` / `_end_window_drag`). Recommended over the existing `offset_window` primitive for mouse-drag use cases — does all the cursor↔window math in pure Cocoa coords inside the plugin, avoiding the scale/feedback issues that occur when feeding `Mouse.current`-derived deltas to `offset_window` on Retina + HiDPI displays. Cursor stays glued to the same window-relative spot for the full drag. #94

## [1.5.5] - 2026-05-14

### Fixed
- **Windows editor preview wsui composition layer rendering** — both `StandaloneD3D12Backend::wsui_copy_to_swapchain_image` and the D3D11 equivalent were stubs that returned false (cross-device copy from Unity's D3D device to the standalone SA D3D device was unimplemented). Filled in by mirroring the existing atlas-bridge pattern: SHARED NT-handle `ID3D12Resource` on the SA device, opened on Unity's D3D12/D3D11 device. C# `Graphics.CopyTexture`s the wsui RT into the bridge each frame; SA backend then copies bridge → swapchain image with a fence wait. Also plumbed `app_pref` through `enumerate_and_pick_format_standalone` so the standalone swapchain matches the bridge's `B8G8R8A8_UNORM` (a cross-format CopyTextureRegion was crashing the runtime in the NVIDIA driver). Mac unaffected (Metal unified MTLDevice).
- **Built-app cube Y shift under URP** — Unity 6 OpenXR defaults to Floor tracking origin mode (eye Y ≈ user height ≈ 1.5–1.7m). The plugin's `xrLocateViews` hook returns LOCAL-space eye coords for Kooima. Under BiRP, Unity reads these directly — fine. Under URP, the RenderGraph picked up `XRInputSubsystem`'s Floor offset and added it on top → cube rendered shifted by ~head height in built apps using URP (`displayxr-unity-test-2d-ui`), while BiRP test repos (`displayxr-unity-test`, `displayxr-unity-test-transparent`) rendered correctly. Now forced to Device mode at `RuntimeInitializeOnLoadMethod(AfterSceneLoad)`.
- **Built-app Render Mode button dead on Windows D3D12** — `XR_EXT_display_rendering_mode` wiring was D3D11-only and `#if defined(_WIN32)`-gated, so the D3D12 hooked backend never enumerated modes and the standalone C ABI shims returned 0 in built apps (no `s_sa.session`). Rendering-mode bookkeeping promoted to `GraphicsBackend` base — D3D11, D3D12, Metal, Vulkan, GL all inherit it for free. C ABI shims fall back to the hooked backend's `rendering_modes[]` when no standalone session is running. Render Mode button now cycles in built apps on all platforms.

### Changed
- Refactored rendering-mode state + methods from `D3D11Backend` to `GraphicsBackend` base class. `D3D11Backend`'s atlas-swapchain logic still reads `current_rendering_mode_index` via the inherited field. No behavior change on D3D11 hooked path.

## [1.5.4] - 2026-05-13

### Added
- macOS: `displayxr_macos_offset_window(dx, dy)` primitive for app-driven borderless-window drag (e.g. right-click-drag-to-move). App owns the input policy, plugin owns the `[NSWindow setFrameOrigin:]` mechanism. Win32 keeps its built-in WndProc-based drag for now (coupled to SR weaver phase-snap on the overlay HWND); architectural unification deferred. #93

### Changed
- `native~/build-mac.sh` no longer `rm -rf build` on every invocation. Re-runs reuse the FetchContent'd OpenXR-SDK clone — local rebuilds drop from 30-60s to ~5s. Pass `--clean` to force a full rebuild.

## [1.5.3] - 2026-05-13

### Fixed
- macOS: push initial rendering mode to runtime in DisplayXRInputController.Start so 3D mode is active at first frame (previously the C# default `m_CurrentRenderingMode = 1` was never pushed; macOS sim_display defaults to 2D / passthrough, requiring two V keypresses to reach 3D). #92
- macOS: `displayxr_is_our_process_foreground` now returns 1 unconditionally on Mac. The Win32 reason for the gate (RIDEV_INPUTSINK delivers keystrokes system-wide) doesn't apply to Cocoa, and `[NSApp isActive]` had transient false-negative windows during app-activation handoff making Shift+Tab feel unreliable. #92

## [1.5.2] - 2026-05-13

### Fixed
- macOS: DisplayXRTransparentOverlay now updates PointerPosition / PointerDelta / IsLeftPressed via Unity's Mouse.current. Was previously gated entirely on UNITY_STANDALONE_WIN, leaving HUD slider drag and other app code that reads these properties non-functional on Mac. Active-rig gate matches Win32 (#91).

## [1.5.1] - 2026-05-13

### Fixed
- macOS: implement `displayxr_is_our_process_foreground` (was Win32-only). Unblocks Shift+Tab HUD toggle and any other C# caller that gates input/UI on app-active state. Uses `NSApplication.isActive` — same semantics as the Win32 foreground-window-PID check.

## [1.5.0] - 2026-05-12

### Added
- **macOS transparent overlay — Phase 1 visual transparency (`#85`)** —
  `XR_DXR_cocoa_window_binding` is wired through with the
  `transparentBackgroundEnabled` flag, and Unity's `NSWindow` is configured
  for per-pixel alpha so the runtime can render into a transparent surface
  on macOS. Mirrors the Windows transparent overlay capability (#57) at the
  plumbing layer; visual transparency now functions end-to-end on macOS.

### Fixed
- **macOS transparent overlay — clear contentView's CAMetalLayer.contents
  (`#86`)** — Unity's contentView retains a stale `CAMetalLayer.contents`
  image that was occluding the runtime's transparent surface, so
  `alpha = 0` regions appeared opaque even with all other plumbing in
  place. The plugin now clears `contentView.layer.contents` after the
  window is reconfigured for transparency, allowing the desktop to show
  through. Completes the macOS transparent overlay end-to-end visual
  verification.

### Changed
- Documentation updates around test-repo workflows and `#82` known-issue
  cleanup carried in for this release.

## [1.4.1] - 2026-05-12

### Fixed
- **wsui + transparent overlay crash (`#82`)** — combining
  `DisplayXRTransparentOverlay` with `DisplayXRWindowSpaceUI` no longer
  crashes the runtime in `xrEndFrame` the first frame the wsui swapchain
  image is copied into. Root cause was a format mismatch: the plugin's
  wsui swapchain was created in `DXGI_FORMAT_R8G8B8A8_UNORM` (the picker's
  hard-coded first preference) while Unity's wsui Canvas `RenderTexture`
  lands in `DXGI_FORMAT_B8G8R8A8_UNORM` on Windows D3D12.
  `CopyTextureRegion` across formats is invalid per the D3D12 spec; the
  release driver silently tolerated the byte permutation on opaque
  flip-model swapchains (so `-test-2d-ui` always worked), but DComp-backed
  transparent swapchains hand the cmd list to a stricter compositor-surface
  validation path that flags it as `DXGI_ERROR_INVALID_CALL` at GPU
  execution time and removes the device. Fix: the plugin now queries
  Unity's RT format via a new `GraphicsBackend::wsui_get_native_texture_format()`
  (implemented for D3D11 and D3D12) and asks the runtime to create the
  wsui swapchain in that exact format — `pick_overlay_format()` takes an
  optional app preference that is tried first.
- **D3D12 resource barriers around the wsui copy** — explicit
  `ResourceBarrier(COMMON → COPY_DEST/COPY_SOURCE → RENDER_TARGET/COMMON)`
  bracket `wsui_copy_to_swapchain_image`. Doesn't resolve `#82` on its own
  but hardens the copy against state-tracking drift regardless of the
  format-match fix.
- **`displayxr.log` path resolution** — `displayxr_log` now resolves an
  absolute path (preferred: `<ExeDir>\displayxr.log`, fallback:
  `%TEMP%\displayxr.log`, last resort: CWD-relative). Previously
  `fopen("displayxr.log", "w")` used Unity's CWD, which the built player
  doesn't guarantee matches the `.exe` directory — so the log file was
  effectively never created in built apps. The chosen path is announced
  via `OutputDebugStringA` and as the first line of the log itself.

## [1.4.0] - 2026-05-11

### Added
- **Per-view foreground-only clip tunable** — new `clip_at_display_plane`
  boolean in the native tunables struct (`Display3DTunables` /
  `Camera3DTunables`) that, when set, overrides each view's projection
  `far_z` with that view's distance to the display plane. Per-view and
  N-view safe — the Kooima per-view loop in `xrLocateViews` already runs
  once per output, so the override scales to 2-view stereo, 4-view quad,
  and N-view lenticular without further changes. Exposed in C# as
  `DisplayXRDisplay.foregroundOnlyClip` and `DisplayXRCamera.foregroundOnlyClip`
  (both inspector-visible with tooltips, pushed in `LateUpdate` alongside
  the other tunables). Resolves `displayxr-unity-test-transparent#2`.
  - Why per-view in native: Unity's XR pipeline reads per-eye projection
    from `xrLocateViews` output, NOT from `Camera.SetStereoProjectionMatrix`.
    A C# override updates Unity's matrix cache (visible to scene-view,
    culling, shadows) but never reaches the GPU draw. Doing the per-view
    `far_z` override inside the native Kooima hook is the only chain that
    affects the rendered image.
  - In display-centric rigs the clip distance is `|eye_scaled.z|`; in
    camera-centric rigs it is `1 / inv_convergence_distance`.
  - The `displayxr_set_tunables` P/Invoke signature gained one trailing
    `int` parameter — additive, but recompile required.
- `CLAUDE.md` Test repos section listing the three sibling Unity test
  projects (`-test`, `-test-transparent`, `-test-2d-ui`) so future
  contributors know the regression surface.

### Fixed
- **`DisplayXRTransparentOverlay` per-triangle SMR hit-test** — clickables
  with a `SkinnedMeshRenderer` are now ray-tested per-triangle
  (Möller-Trumbore against the current `BakeMesh` output) instead of via
  their attached collider. The old `BoxCollider` / `Physics.Raycast` path
  was always coarse — clicks inside the AABB but outside the visible
  silhouette were captured, which surfaced once the cube was swapped for
  a tiger with lots of transparent gaps (between legs, around the hat
  tip). Each `LateUpdate` (after the Animator step — moved from `Update`
  to fix head-drift during animation), the plugin calls
  `smr.BakeMesh(entry.mesh)` and caches `verts[]` + `tris[]`. The
  cyclopean ray walks every triangle, transforming each vertex via
  `Matrix4x4.TRS(smr.position, smr.rotation, Vector3.one)` —
  position + rotation only, NO scale (BakeMesh already applies the rig's
  scale chain). Forces `SkinnedMeshRenderer.updateWhenOffscreen = true`
  and `Animator.cullingMode = AlwaysAnimate` on first bake. Active-rig
  gate via `DisplayXRRigManager.ActiveCamera` so two rigs don't disagree
  on silhouette-edge pixels. 8-frame hysteresis smooths sub-pixel jitter
  on the silhouette edge. Non-SMR clickables (e.g. the cube) keep the
  existing `Physics.Raycast` path — no regression.
- **Win32 stuck-drag fix for forwarded button events** —
  `s_vkey_state` is now updated at the top of `overlay_wnd_proc` for
  EVERY button event (`WM_*BUTTONDOWN/UP/DBLCLK`), regardless of whether
  the event is captured by the overlay or forwarded to the underlying
  Unity HWND via `forward_click_to_underlying_window`. Previously,
  `s_vkey_state` was only updated by Unity's HWND subclass — so when a
  click on the silhouette dragged across the edge and released over a
  transparent area, the `WM_LBUTTONUP` was forwarded and Unity's subclass
  never saw it, leaving C#'s polled left-button state stuck at "pressed"
  forever (sample `DragRotateCube` kept rotating with cursor motion).

### Changed
- `CLAUDE.md` drops the now-shipped tiger-session "Unreleased changes"
  appendix.

### Known limitations
- Transparent overlay (`#57`) and window-space UI (`#65`) do not compose
  yet — see issue `#82`. Apps need to pick one or the other for now.
- SR weaver phase-snap still requires the SDK to own the modal drag loop;
  the transparent overlay's capture-based drag stutters in 3D during
  motion (tracked in `DisplayXR/displayxr-runtime#193`). No change since
  v1.3.0.

## [1.3.0] - 2026-05-09

### Changed
- Plugin now relies on the displayxr-runtime `chromaKeyColor = 0` -> default
  magenta convention shipped in runtime PR #213 / #3a / #3b / #3c. Apps that
  call `RequestChromaKey(Color.magenta)` see no behavior change. Apps that
  pass `0` (or never call the API) now get the runtime DP's default magenta
  instead of "no chroma-key conversion" — equivalent to the previous behavior
  on D3D11/D3D12 where the runtime already used magenta.
- Transparent backgrounds now also work on Vulkan and OpenGL Win32 standalone
  builds, not just D3D11/D3D12. Same `RequestTransparentSession()` API. The
  runtime's GL native compositor falls back to opaque presentation on GPUs
  without `WGL_NV_DX_interop2` (mainly Intel iGPUs) — the cube still renders
  but the desktop doesn't show through.

### Compatibility
- Requires displayxr-runtime ≥ v25.7.0 for Vulkan / OpenGL transparency.
  D3D11/D3D12 transparency keeps working with older runtimes.
- `chromaKeyColor` semantics are unchanged; the only difference is that
  passing `0` is now a useful (and recommended) value, not a no-op.

### Known limitations (no change since v1.2.x)
- Anti-aliased edges become hard-mask alpha on Leia hardware (alpha=0 or 1,
  no in-between). This is fundamental to the chroma-key trick used by the
  SR weaver — fully transparent regions punch through cleanly, but partial-
  transparency pixels on antialiased edges either snap to opaque (with
  possible fringing toward the chroma key) or to fully transparent. Apps
  that need soft alpha should choose a content-safe `chromaKeyColor` to
  minimize fringing.

## [1.2.13] - 2026-05-07

### Added
- Window-Space UI: app-side input routing primitives. `DisplayXRPreviewInput`
  exposes preview-window mouse position / button state / cursor-key polling
  via OS-level reads, so wsui input routers work while the standalone
  preview NSWindow has keyboard/mouse focus (Unity's Input System only
  fires when its own windows are focused).
- `DisplayXRWindowSpaceUI.IsCursorOverInteractive` — static gate that
  scene input controllers (`DisplayXRInputController`) consult to pause
  cube/camera rotation while the user is driving wsui controls.
- Native: `displayxr_standalone_get_preview_window_size` (cross-platform),
  `displayxr_standalone_get_rendering_mode_name(slot)` for runtime-supplied
  mode-name strings, `displayxr_standalone_is_key_pressed` for app-side
  hotkey polling.

### Fixed
- `enumerate_rendering_modes` no longer treats a NULL `mode_names` buffer
  as a count-only query — was the silent root cause of `m_ModeIndices`
  arriving as all-zeros for callers passing `IntPtr.Zero` for the names
  buffer.
- Wsui `Canvas.worldCamera` is now wired to the OverlayCamera so
  `GraphicRaycaster.Raycast` against the layer actually returns hits.
- Wsui content stays aspect-correct under window resize via per-frame
  `OverlayCamera.aspect` + canvas RectTransform updates — no RT
  recreation needed.
- Mac: preview-window click state via `[NSEvent pressedMouseButtons]`
  (wsui sliders/buttons couldn't detect presses before).
- Mac: `noResponderFor:` override on the preview NSWindow silences the
  system beep on hotkey poll-only key events.

### Changed
- Plain `Tab` (camera cycle) is now gated on `!Shift` so apps can bind
  Shift+Tab to their own actions without the rig manager firing.

## [1.2.12] - 2026-05-07

### Fixed
- v1.2.11 attempted to fix the nested-package upm bug but the same fix
  also deleted the .tgz before the GitHub Release step could attach it,
  leaving v1.2.11's release without a downloadable asset. v1.2.12
  reverts to a cleaner workflow that doesn't use `git add -A` at all in
  the upm-publish step (selective `git add -f` for binaries +
  `git rm --cached` for dev-file removals already covers everything).

### Notes
- No source-side changes from v1.2.10 or v1.2.11. Packaging-only release.
- Pin to `#upm/v1.2.12` going forward — both v1.2.9 and v1.2.10 have the
  nested-package bug; v1.2.11 has a clean upm tag but missing GH Release
  asset; v1.2.12 is the first fully-clean release.

## [1.2.11] - 2026-05-07

### Fixed
- CI: stop shipping a duplicate copy of the package nested inside the upm
  branch under `com.displayxr.unity-X.Y.Z/`. The "Create UPM tarball"
  step mkdir'd a staging directory in the working tree; the next step's
  `git add -A` swept it into the upm tag. Consumers saw the package
  imported twice and Unity raised hundreds of "Asset has no meta file,
  in immutable folder" errors on first install (forcing safe-mode editor
  load). v1.2.9 and v1.2.10 upm tags are affected — re-pin to v1.2.11.

### Notes
- No source-side changes from v1.2.10. This is a packaging hotfix.

## [1.2.10] - 2026-05-07

### Added
- New native API `displayxr_standalone_get_preview_mouse_position(out fx, out fy)`
  exposing the runtime preview window's cursor position as fractional
  (0..1, top-left) content-area coords. Mac (`NSWindow`/`NSEvent.mouseLocation`)
  and Windows (`WM_MOUSEMOVE` tracked in `sa_wndproc`) covered. Public C#
  helper: `DisplayXR.DisplayXRPreviewInput.TryGetPreviewMousePosition()`.
- This is the *primitive* an app-side input router needs to make
  `DisplayXRWindowSpaceUI` interactive. The plugin doesn't ship a router
  — different consumer apps want different input models (mouse, hand-
  tracking, touch). See the sample
  [`DisplayXRWsuiMouseRouter.cs`](https://github.com/DisplayXR/displayxr-unity-samples/blob/main/samples/urp-singlepass-ui/Assets/Scripts/DisplayXRWsuiMouseRouter.cs)
  in `displayxr-unity-test-2d-ui` for the canonical mouse → fractional →
  canvas-local → `EventSystem.RaycastAll` flow.

## [1.2.9] - 2026-05-07

### Fixed
- Stop shipping dev-only files in the published UPM package. Unity Package
  Manager was extracting CLAUDE.md, CONTRIBUTING.md, .claude/, .github/,
  launch-*.sh, .gitignore + .gitattributes from the upm branch — Unity
  treats unrecognized .md files at the package root as importable assets
  and warns once per file that the .meta is missing (UPM also strips
  *.md.meta files at extraction). Each install logged 4+ "Asset has no
  meta file, in immutable folder" warnings. The CI now strips these
  files in the upm-branch publish step. Files retained on main; only
  excluded from the published package.

## [1.2.8] - 2026-05-07

### Fixed
- DisplayXRWindowSpaceUI now works under URP. The previous design (Canvas in
  ScreenSpaceCamera mode + dedicated camera with a depth-less RenderTexture)
  was silently failing under URP's RenderGraph: empty RT, transparent layer,
  no UI shown. Rewrote the component to use a private WorldSpace canvas + a
  dedicated overlay camera with the camera's "up" vector inverted to handle
  the bottom-left ↔ top-left RT origin convention. The RT is created with
  explicit GraphicsFormat color + D24_UNorm_S8_UInt depth-stencil to satisfy
  RenderGraph's render-target requirements. Camera is auto-render-disabled
  and manually Render()-ed each LateUpdate. [ExecuteAlways] so this works in
  edit-mode preview as well as Play Mode. (#78)
- Canvas state (renderMode, transform, layer) is now saved + restored in
  OnDisable so the host app's Canvas is left as we found it.

### Known limitations
- WorldSpace-canvas approach means UI elements aren't directly clickable —
  Unity's GraphicRaycaster expects screen-space mouse coordinates against a
  canvas in screen-space or a worldCamera-projected canvas. wsui-rendered
  UI is read-only for now. An input router (mouse → window-fractional →
  canvas-local → synthetic events) is tracked as a v1.2.9+ follow-up.

## [1.2.7] - 2026-05-06

### Fixed
- Export `displayxr_window_space_ui_set_texture/_set_layer/_clear` with `DISPLAYXR_EXPORT` so Unity's P/Invoke can find them. v1.2.6 was missing these symbols (visibility=hidden on Mac, no `__declspec(dllexport)` on Windows), causing `EntryPointNotFoundException` on first DisplayXRWindowSpaceUI.LateUpdate call. (#67)

## [1.2.6] - 2026-05-06

### Added
- Submit `DisplayXRWindowSpaceUI` as `XrCompositionLayerWindowSpaceDXR` so
  2D UI canvases composite as a stereo overlay layer with proper disparity
  on the DisplayXR runtime. (#67)

## [1.2.5] - 2026-05-06

### Added
- macOS standalone builds now auto-bundle the OpenXR loader (`openxr_loader.dylib`)
  into `<App>.app/Contents/PlugIns/`. Unity's own `OpenXRBuildProcessor` only
  handles Windows + Android; without this, every macOS build failed at session
  init with "Failed to load openxr runtime loader". Loader ships at
  `RuntimeLoaders~/macos/` (ignored by Unity's asset pipeline) and is copied
  by `DisplayXRBuildProcessor.OnPostprocessBuild`. (#71)
- `URPBasicScene` sample now ships an editor-only build hook that registers
  `Universal Render Pipeline/Lit` in **Project Settings > Graphics > Always
  Included Shaders** before any standalone build, so the shader isn't dropped
  by Unity's stripper. Also exposed as **Tools > DisplayXR > Register URP/Lit
  in Always Included Shaders**. (#72)

### Documentation
- README "macOS Deployment" section now covers the unsigned-`.app` symlink
  issue (`XR_ERROR_RUNTIME_UNAVAILABLE` despite a working
  `~/Library/Application Support/openxr/1/active_runtime.json` symlink) and
  the two workarounds: explicit `XR_RUNTIME_JSON`, or ad-hoc `codesign
  --deep --force --sign - MyApp.app`. Also covers Developer ID + notarization
  for distribution. New troubleshooting row mirrors this. (#72)

## [1.2.4] - 2026-05-06

### Added
- URP and HDRP support for the stereo rig camera callbacks. `DisplayXRDisplay`
  and `DisplayXRCamera` now route through `RenderPipelineManager.beginCameraRendering`
  when a Scriptable Render Pipeline is active, and continue to use
  `Camera.onPreRender` on the Built-in Render Pipeline. Adds a `URPBasicScene`
  sample mirroring `BasicScene`. (#68)

### Fixed
- macOS native bundle (`Runtime/Plugins/macOS/displayxr_unity.bundle`) was
  missing the `displayxr_set_use_srgb_swapchain` export — a regression that
  caused `EntryPointNotFoundException` on macOS standalone builds. Rebuilt
  from current `native~/` source. (#68)

## [1.2.3] - 2026-05-05

### Fixed
- Unity 6 compile error in `DiscoverCameras`: pass explicit `FindObjectsSortMode.None` so the call binds to the two-arg overload that exists on both Unity 2022.3 and Unity 6 (#3).

## [1.2.2] - 2026-05-05

### Added
- `Samples~/MinimalTransparent/` — minimal teaching sample for the chroma-key transparent overlay technique. ~70-line bootstrap script + long-form README that dissects the four-mechanism pipeline (camera clear, OpenXR extension fields, runtime post-weave shader, OS LWA_COLORKEY) and the layer-ownership map. Companion to the polished `TransparentAvatar` sample.
- `DisplayXRTransparentOverlay.ConsumeWheelDelta()` — public method on the component returning the accumulated mouse-wheel delta (Win32 raw units, 120 per notch). Apps poll this and decide what to do with the wheel.
- Native export `displayxr_consume_overlay_wheel_delta()` — atomic read + zero of the overlay's accumulated wheel delta (`InterlockedExchange` on a `volatile LONG`). Declared in `displayxr_hooks.h` and `displayxr_win32.h`.

### Removed
- The experimental WM_MOUSEWHEEL → resize-overlay-HWND behavior from v1.2.0. Plugin no longer self-resizes the overlay when the user scrolls; apps now drive what the wheel does (e.g. `DisplayXRDisplay.virtualDisplayHeight` for zoom-in-window). The plugin still consumes the wheel message when its overlay is foreground so it doesn't bubble to underlying apps.

## [1.2.1] - 2026-05-04

### Added
- `DisplayXRTransparentOverlay.chromaKeyColor` is now a settable property — assigning at runtime re-pushes camera clear + native overlay state. New `ApplyChromaKey()` private helper + `OnValidate` for live Inspector edits during Play.

### Fixed
- 3D stutter during right-drag of the transparent overlay and during the standalone preview's SC_MOVE intercept — synchronous WM_ENTERSIZEMOVE/EXITSIZEMOVE bracketing now drives the SR SDK weaver's phase-snap state machine without needing a runtime-side API change (#61).

### Changed
- `Samples~/TransparentAvatar` default chroma key switched from magenta (1,0,1) to near-mid-gray (128,127,129) so silhouette-edge halos blend invisibly into typical desktop/photo backgrounds. README updated with the rationale and the new palette-clamp trade-off.
- CI is now PR-driven: `build-native.yml` fires on push-to-main, all PRs (drafts included), v* tags, workflow_dispatch; concurrency cancels in-progress runs on rapid pushes. The `/ci-monitor` skill is retired in favor of opening PRs and letting CI report on the head ref.

## [1.2.0] - 2026-05-04

### Added
- **Cross-process click-through finally works for the transparent avatar** (#57). Click anywhere through the avatar's transparent halo and the click reaches the actual deepest control under the cursor — verified end-to-end with Notepad (`RichEditD2DPT`) and Explorer (`DirectUIHWND`). Activation transfers cleanly: the underlying app gains foreground / focus, caret appears, keystrokes land. Implementation: the overlay catches every click via `WM_NCHITTEST`/HTCLIENT (Approach C), `forward_click_to_underlying_window` does iterate-top-level + `ChildWindowFromPointEx`-recursive-descend to find the deepest non-transparent leaf, then `SetForegroundWindow` on the top-level frame and `PostMessage` to the leaf with the leaf's client coordinates.
- **Mouse-wheel scroll resizes the overlay window when in focus.** Uniform scaling around the current center, 10% per WHEEL_DELTA notch, floor at 400×400. Win32's "wheel goes to focused window" routing means scroll naturally goes to whichever app you've click-through'd to (Notepad scrolls its document, etc.) — no explicit foreground gate needed.
- **Foreground-aware input gating** for `DisplayXRInputController`. Exposed `displayxr_is_our_process_foreground()` (calls real OS `GetForegroundWindow` from the plugin DLL whose IAT isn't patched). `Update()` early-returns when not foreground so WASD doesn't move the cube while the user is typing in Notepad. Cube reclaims foreground via `SetForegroundWindow(overlay)` from the wndproc on cube-press. Custom input scripts should call `DisplayXRNative.displayxr_is_our_process_foreground()` for the same gate.
- `displayxr_get_overlay_size()` getter so C# raycast / hit-rect math uses the overlay's actual client size (which scroll-resize can change) rather than `Screen.width/height` (Unity's frozen off-screen HWND).
- Diagnostic instrumentation kept in main: `WH_MOUSE_LL` global mouse hook (button-only) logs `WindowFromPoint` resolution per click to `displayxr.log`, and `overlay_wnd_proc` logs every button-event entry with the live `WS_EX_TRANSPARENT` bit. Cheap, lifetime-of-process; was indispensable for diagnosing the foreground-transfer bug.

### Fixed
- Cyclopean Kooima raycast now uses the overlay's actual client size (via `displayxr_get_overlay_size`) for cursor → NDC conversion. Previously `Screen.width`/`Screen.height` returned Unity's off-screen HWND dimensions, which don't track scroll-resize — every click inside a resized overlay registered as `hit_active=0` and "passed through" the cube.

## [1.1.1] - 2026-04-30

### Fixed
- **Package import warnings**: Renamed `docs/` to `docs~/` so Unity's package importer skips the folder entirely (UPM convention for "ignored" folders). Previously, every markdown file under `docs/` produced a `"has no meta file, but it's in an immutable folder"` warning when the package was installed via Package Manager. Drops the orphan `docs.meta` and `docs/quick-start-guide.md.meta` that a previous editor session created. Internal cross-references in the architecture / ADR / roadmap docs updated to the new path.

## [1.1.0] - 2026-04-30

### Added
- **Atlas screenshot capture** — press `I` (or call `DisplayXRScreenshot.Capture()`) to save the multi-view atlas the app wrote to the swapchain as a PNG to `Pictures/DisplayXR/<app>-N_NxM.png`. Mirrors the C++ test app and Unreal plugin convention. Brief white flash on capture for visual feedback. Two paths: editor SA preview reads the existing atlas RT before submit; built standalone re-renders the active rig camera's L/R Kooima views via a hidden capture camera, with a CommandBuffer-driven flash on every registered rig camera so it lands in the OpenXR swapchain.
- **`.displayxr.json` app manifest sidecar** generated next to the built executable on build (#51). Optional `Register with DisplayXR` mode (#54) also writes to `%LOCALAPPDATA%\DisplayXR\apps\` so the DisplayXR Shell discovers the build without it living under Program Files.
- **`Window > DisplayXR > Manifest Settings`** menu shortcut.
- **`Hidden/DisplayXRFlash` shader** (Runtime/Resources/) used by the on-demand flash overlay.
- Pin built Unity Player to the dGPU on hybrid laptops via `NvOptimusEnablement` / `AmdPowerXpressRequestHighPerformance` exports.

### Fixed
- **Gamma color space double-darkening** in built apps on D3D11 and D3D12. The `xrCreateSwapchain` hook now downgrades sRGB color formats (29 → 28, 91 → 87) for Unity Gamma projects so already-gamma-encoded shader output lands without re-encoding. Linear projects keep sRGB. C# tells native via a new `displayxr_set_use_srgb_swapchain` setter at `OnInstanceCreate`.
- `KeyCode.I` was missing from the new Input System mapping in `DisplayXRInputController`, throwing `ArgumentOutOfRangeException` and aborting Update before any later handlers ran.
- Asmdef `.meta` importer type set to `AssemblyDefinitionImporter` (was `DefaultImporter`).
- Built-app capture PNG was Y-flipped because the SA path's projection-Y flip isn't applied in the on-demand path; the Y-flip blit is now opt-in per path.

### Changed
- **UGUI is now an optional dependency** of the runtime assembly — no hard compile-time UI module requirement.
- `FindObjectsByType` call updated to drop the deprecated `FindObjectsSortMode` argument (Unity 2023+ deprecation).

## [1.0.0] - 2026-04-11

First stable release of the DisplayXR Unity plugin. Headline changes: standalone
editor preview with native HWND + input forwarding, D3D11 hooked path
generalized to N-view tile atlas, GitHub org transfer to DisplayXR, and full
documentation structure with ADRs.

### Added
- **Standalone editor preview window** — native HWND on Windows with D3D11 atlas
  bridge, D3D12 blit, and input suppression (replaces the earlier IOSurface
  approach). Works in both Play Mode and Edit Mode.
- **Edit Mode preview** — live composited 3D output without entering Play Mode
- **Game View eye tile atlas** displayed during Play Mode for debugging
- **D3D11 hooked path**: generalized SBS composite to N-view tile atlas (#91)
- **D3D11 typed swapchain substitution** for the hooked path (#91)
- **Input forwarding** from preview window to Unity — mouse events, focus-aware
  handling, camera rotation support
- **Documentation structure**: ADRs, architecture docs, navigation
- **`/release` skill** for tagged release orchestration
- **Shell mode**: full input forwarding from main HWND (#43, #44, #45)

### Changed
- Repo references updated from `dfattal/openxr-3d-display` to
  `DisplayXR/displayxr-runtime` following GitHub org transfer
- CI triggers restricted to PR validation and tag pushes — no more triggers on
  main branch (devs use local builds for daily iteration)
- Shell mode: Kooima viewport updates on window resize/move (#46)
- Game View camera rendering suppressed during editor Play Mode (preview
  window takes over)

### Fixed
- macOS build: gate `xrDestroySwapchain` dispatch on `_WIN32` (#91)
- Preview window: Play Mode startup, input handling, weaving, Y-flip
- Play Mode auto-start and camera selection reliability
- Camera selection after Play Mode domain reload
- Camera rotation during preview window move/resize/drag (multiple fixes)
- Closing preview window now correctly exits Play Mode
- Preview tab: crop atlas to content region and fix Y-flip
- Crash on second Play Mode entry: execute deferred session/instance destroy
- Crash on Play Mode exit: defer preview window destruction, destroy preview
  before XR teardown
- `EntryPointNotFoundException` for `window_was_closed` handled gracefully
- Preview window content frozen during live resize

## [0.7.0] - 2026-03-31

### Fixed
- Fix window-relative Kooima projection not responding to window drag (#41)
  - Added `WM_MOVE` handler so viewport position updates when the window is
    dragged, not just on resize (`WM_SIZE`)
  - Set initial viewport position on overlay creation so projection is correct
    from frame 1
  - Re-added viewport-change diagnostic logging for verification

## [0.6.5] - 2026-03-30

### Fixed
- Restore child window overlay for built apps (dfattal/openxr-3d-display#107)
  - Reverts top-level HWND pass-through which caused D3D12 swapchain conflict
    (`E_ACCESSDENIED`) because Unity already owns the swapchain on that window
  - Child window gives the runtime its own HWND for presentation

### Added
- Local Windows MSVC build script `native~/build-win.bat` (#42)

## [0.6.3] - 2026-03-27

### Changed
- Remove Kooima diagnostic logs — window-relative projection verified (#41)
  - All diagnostic logging for Kooima projection parameters has been removed
    now that window-relative projection is confirmed working correctly

## [0.6.2] - 2026-03-27

### Changed
- Log Kooima params only on viewport resize instead of every 60 frames (#41)
  - Reduces log noise by triggering diagnostic output only when the viewport
    dimensions actually change

## [0.6.1] - 2026-03-27

### Added
- Throttled Kooima diagnostic logs for window-relative projection (#41)
  - Native hooks and standalone code now log key projection parameters
    at reduced frequency for easier debugging without log spam

## [0.6.0] - 2026-03-27

### Changed
- Bump version to 0.6.0 — milestone cleanup for Game View overlay and
  window-relative Kooima projection (#41)

### Fixed
- Move diagnostic label back to top-left of Game View overlay (#41)

## [0.5.9] - 2026-03-27

### Changed
- Window-relative Kooima projection: replace viewport-scale factor with actual
  window physical dimensions and window-center eye offset (ADR-012) (#41)
- Native WM_SIZE handler now captures HWND screen position via ClientToScreen
  for correct off-center window perspective on Windows

## [0.5.8] - 2026-03-27

### Fixed
- Center diagnostic text in Game View for visibility at all DPI (#41)

## [0.5.7] - 2026-03-27

### Fixed
- Revert UV to canvas/surface crop — weaver respects viewport (#41)
  - UV=1.0 test confirmed: weaver writes to dp_target viewport (2203x1147),
    NOT the full 3840x2160 surface. Content is at bottom-left in UV space.
  - Restoring canvas/surface UV crop which samples that exact region.

## [0.5.6] - 2026-03-27

### Changed
- Test: use full UV range (1.0) for shared texture sampling (#41)
  - If the weaver renders to the full 3840x2160 shared texture (ignoring viewport),
    the previous UV crop clipped to only the canvas portion, showing a zoomed/cropped view
  - Testing with UV=1.0 to confirm whether full-texture sampling resolves this

## [0.5.5] - 2026-03-27

### Fixed
- Revert canvas to physical pixels — weaver needs physical px precision (#41)
  - Screen.width/height gives logical pixels; multiplying by backingScale gives physical
  - The weaver must output at physical resolution for correct lenticular interlacing

## [0.5.4] - 2026-03-27

### Fixed
- Use Screen.width/height directly for canvas size in Play Mode (#41)
  - Unity Game View has pixelsPerPoint=1.0, so the backbuffer is at logical resolution
  - Multiplying by backingScale (2.5) sent oversized dimensions to the weaver
  - Now sends Screen.width/height directly, matching actual Game View size

## [0.5.3] - 2026-03-27

### Added
- Comprehensive texture size diagnostics for weaving debug (#41)
  - Native: log GetDpiForSystem, atlas size, display size in set_canvas_rect
  - C#: show canvas, shared tex, UV, Screen, backingScale, pixelsPerPoint, drawRect logical+physical, mode, camera in Game View overlay

## [0.5.2] - 2026-03-26

### Fixed
- Skip `GL.invertCulling` on Windows D3D12 (#41)
  - Without the projection Y-flip on D3D12, only the view Z-flip affects winding
  - Normal culling (no inversion) is correct on Windows, fixing inside-out faces

## [0.5.1] - 2026-03-26

### Fixed
- Make projection Y-flip macOS-only — D3D12 native memory doesn't need it (#41)
  - The Y-flip was for Metal RenderTexture convention; on D3D12, removing it produces right-side-up content matching the reference test app
  - The weaver now receives correctly oriented atlas content on Windows

## [0.5.0] - 2026-03-25

### Fixed
- Set `FilterMode.Point` on shared texture to preserve interlacing (#41)
  - Bilinear filtering interpolates between rows, destroying the per-row interlacing pattern from the Leia SR weaver
  - Point filtering preserves exact pixel values for correct lenticular 3D output

## [0.4.9] - 2026-03-25

### Fixed
- Set Per-Monitor DPI Awareness V2 before runtime init for correct weaving (#41)
  - `SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)` ensures `GetClientRect` returns physical pixels
  - Fixes Leia SR weaver interlacing mismatch on DPI-scaled Windows displays

## [0.4.8] - 2026-03-25

### Fixed
- Revert display Y-flip (separate issue), add canvas/texture size diagnostics (#41)
  - Native `set_canvas_rect` now logs exact pixel values sent to runtime
  - Game View overlay shows canvas/surface/UV/screen/scale/draw sizes for debugging

## [0.4.7] - 2026-03-25

### Fixed
- Revert native D3D12 blit to simple copy, flip at display via UV coords (#41)
  - Atlas content is Y-flipped (Unity D3D12 convention), weaver interlaces it Y-flipped, and the display flips it back via Rect(0, vMax, uMax, -vMax)
  - All three flips are consistent — no native row-by-row flip needed

## [0.4.6] - 2026-03-25

### Fixed
- D3D12 atlas blit: row-by-row Y-flip copy for correct weaver orientation (#41)
  - Unity RenderTextures on D3D12 store content Y-flipped in native memory
  - Copy each row to the reversed Y position in the swapchain image so the weaver receives correctly oriented content for lenticular interlacing

## [0.4.5] - 2026-03-25

### Fixed
- Revert to Graphics.CopyTexture — Graphics.Blit Y-flip broke rendering (#41)
  - Reverts to the working v0.4.2 atlas copy path
  - Y-flip will be handled separately (native D3D12 blit or projection matrix)

## [0.4.4] - 2026-03-25

### Fixed
- Simplify Y-flip blit: remove GL matrix manipulation that may have broken D3D12 (#41)

## [0.4.3] - 2026-03-25

### Fixed
- Fix D3D12 Y-flip: blit atlas with vertical flip before copying to bridge texture (#41)
  - Unity RenderTextures on D3D12 are Y-flipped in native memory
  - Use `Graphics.Blit` with `scale(1,-1)` to flip before bridge copy

## [0.4.2] - 2026-03-25

### Fixed
- Revert canvas rect to physical pixels — runtime uses them as GPU viewport dims (#41)

## [0.4.1] - 2026-03-25

### Fixed
- Fix canvas rect DPI: send logical pixels on Windows, backing pixels on macOS (#41)
  - `xrSetSharedTextureOutputRectDXR` takes HWND client-area pixels per spec
  - On DPI-aware Windows (Unity 6), `Screen.width` is already logical pixels
  - On macOS, `Screen.width` is in points — multiply by backing scale factor

## [0.4.0] - 2026-03-25

### Fixed
- Fix shared texture format: use R8G8B8A8_UNORM / RGBA32 to match runtime weaver PSO format (#38)
  - Runtime hardcodes DXGI_FORMAT_R8G8B8A8_UNORM (28) for the weaver; our shared texture was B8G8R8A8_UNORM (87)
  - Format mismatch caused weaver to silently no-op
  - Updated native standalone, preview session, preview window, and game view overlay

## [0.3.9] - 2026-03-25

### Changed
- Pass Unity's HWND to Win32 window binding for standalone preview — required by Leia weaver for correct window targeting (#38)

## [0.3.8] - 2026-03-25

### Fixed
- Fix Windows DPI scaling for canvas rect: `get_backing_scale_factor` now returns system DPI / 96 instead of hardcoded 1.0 (#38)

## [0.3.7] - 2026-03-25

### Fixed
- Fix atlas RT format: use BGRA32 to match bridge texture format for `Graphics.CopyTexture` compatibility (#38)

## [0.3.6] - 2026-03-25

### Fixed
- Fix preview window not opening from menu (#40): null-guard custom editors to prevent `SerializedObjectNotCreatableException` during domain reload
- D3D11 TYPELESS swapchain textures: replace proxy texture copy with thin COM wrapper that overrides `GetDesc()` to report concrete format — zero-copy, no extra textures (#36)

## [0.3.5] - 2026-03-25

### Changed
- Cross-device atlas blit via DXGI shared bridge texture (#38)
  - Unity renders atlas on its D3D12 device, then `Graphics.CopyTexture` to a bridge texture shared on both devices
  - `CopyTextureRegion` from bridge to swapchain on the runtime's device
  - Completes the cross-device rendering pipeline started in 0.3.4

## [0.3.4] - 2026-03-25

### Changed
- D3D12: use separate device for runtime session, shared texture via DXGI handle for Unity (#35)
  - Sharing Unity's D3D12 device with the runtime caused device removal
  - Create dedicated D3D12 device for the runtime OpenXR session
  - Use `OpenSharedHandle` on Unity's device for `CreateExternalTexture`
  - Atlas blit skipped (cross-device TODO)

## [0.3.3] - 2026-03-25

### Fixed
- D3D12 atlas blit: remove explicit resource barriers, rely on implicit COMMON state promotion for cross-queue copy operations (#35)

## [0.3.2] - 2026-03-25

### Fixed
- D3D12 OpenXR struct type IDs: corrected from `1000027xxx` to `1000028xxx` (`XR_TYPE_GRAPHICS_BINDING_D3D12_KHR`, `XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR`, `XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR`) (#35)

## [0.3.1] - 2026-03-25

### Fixed
- Crash in `set_unity_device` on Windows D3D12: validate `ID3D12Resource` via `QueryInterface` before calling `GetDevice`, preventing access violation when Unity passes a non-D3D12 resource (#35)

## [0.3.0] - 2026-03-25

### Changed
- Migrate Windows standalone preview from D3D11 to D3D12 (#35)
  - Replace D3D11 device/context with D3D12 device/queue/command list/fence
  - D3D12 shared texture via `CreateCommittedResource` + `D3D12_HEAP_FLAG_SHARED`
  - Atlas blit with D3D12 command list, resource barriers, and fence sync
  - `XrGraphicsBindingD3D12KHR` for session creation
  - Platform-conditional Y-flip (Metal vs D3D12)
  - Supports both D3D11 and D3D12 Unity graphics backends

## [0.2.2] - 2026-03-24

### Fixed
- CS0104 ambiguous `Object` reference in `DisplayXRPreviewSession.cs` — qualify as `UnityEngine.Object` to resolve conflict with `System.Object` (#35)

## [0.2.1] - 2026-03-24

### Fixed
- Null texture in `set_unity_device`: force `RenderTexture.Create()` before `GetNativeTexturePtr()` to ensure GPU resource is allocated (#35)

## [0.2.0] - 2026-03-25

### Fixed
- Windows standalone preview: use Unity's own D3D11 device instead of creating a separate one, fixing cross-device TDR crashes when sharing textures between devices (#35)

## [0.1.9] - 2026-03-25

### Fixed
- Revert shared texture to B8G8R8A8_UNORM — runtime rejects TYPELESS format (`xrCreateSession` fails with -6). The C# `linear=true` flag is sufficient for correct gamma handling.

## [0.1.8] - 2026-03-24

### Fixed
- D3D11 shared texture compatibility: use TYPELESS format with linear SRV to avoid gamma/format mismatch issues in the standalone preview rendering pipeline

## [0.1.7] - 2026-03-24

### Added
- Windows standalone preview: D3D11 swapchain image acquisition, atlas blit from shared texture, and `xrEndFrame` submission — completes the Windows standalone preview rendering pipeline

## [0.1.6] - 2026-03-24

### Fixed
- Windows crash: `displayxr_standalone_get_shared_texture` now returns `ID3D11Texture2D*` (what Unity's `CreateExternalTexture` expects) instead of the DXGI shared `HANDLE` (which is for cross-device sharing with the runtime)

## [0.1.5] - 2026-03-24

### Added
- Windows standalone preview: D3D11 shared texture creation and DXGI handle passing to runtime via Win32 window binding — enables zero-copy GPU texture sharing for preview output

## [0.1.4] - 2026-03-23

### Fixed
- Windows standalone preview: create D3D11 device with correct adapter LUID and pass `XrGraphicsBindingD3D11KHR` to session creation (fixes `xrCreateSession` error -38)

## [0.1.3] - 2026-03-23

### Added
- Windows standalone preview: implement `LoadLibrary`/`GetProcAddress` runtime loading and Win32 window binding for session creation — standalone preview now starts on Windows

## [0.1.2] - 2026-03-23

### Fixed
- Windows DLL plugin settings: enable Editor platform so standalone preview and Play Mode can load `displayxr_unity.dll` in the Windows editor

## [0.1.1] - 2026-03-23

### Fixed
- Standalone preview now discovers the runtime via Windows registry (`Khronos\OpenXR\1\ActiveRuntime`) when `XR_RUNTIME_JSON` is not set
- Settings page shows runtime discovery source (env var vs registry)
- UPM git URL install: added `.gitattributes` to prevent binary corruption, documented Git prerequisites for Windows and macOS
- Quick-start guide updated with git URL as primary install method

## [0.1.0] - 2026-03-23

### Added
- Initial release as standalone UPM package (moved from `openxr-3d-display` runtime repo)
- OpenXR Feature lifecycle (`DisplayXRFeature`) with native hook chain
- Camera-centric stereo rig (`DisplayXRCamera`) for retrofitting existing scenes
- Display-centric stereo rig (`DisplayXRDisplay`) for virtual display placement
- Kooima asymmetric frustum projection via native plugin (display3d + camera3d libraries)
- Eye tracking integration through OpenXR extensions
- Stereo tunables: IPD factor, parallax factor, perspective factor, inverse convergence distance
- 2D UI overlay component (`DisplayXRWindowSpaceUI`) for HUDs and menus
- Standalone editor preview window with camera selector, rendering mode controls, and zero-copy GPU texture sharing (IOSurface/DXGI)
- Game View overlay (`DisplayXRGameViewOverlay`) for Play Mode shared texture output
- Canvas-aware shared texture cropping via `xrSetSharedTextureOutputRectDXR`
- Custom inspectors for camera-centric and display-centric modes
- Project Settings page showing runtime status and display info
- Native plugin source (`native~/`) with independent CMake build
- CI workflow for Windows (MSVC) and macOS (Universal) native builds
- Cross-platform support: Windows x64 and macOS
- Cross-compilation support: build Windows target from macOS editor
- `.gitattributes` for binary file protection
- Quick start guide and comprehensive README with troubleshooting
