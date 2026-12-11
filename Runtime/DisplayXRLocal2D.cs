// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

using System.Collections.Generic;
using UnityEngine;
using UnityEngine.Experimental.Rendering;
using UnityEngine.Rendering;
using UnityEngine.UI;

namespace DisplayXR
{
    /// <summary>
    /// Submits a Unity UI Canvas as an OpenXR XrCompositionLayerLocal2DDXR
    /// composition layer (#439/#491) — the modern, mask-based 2D-over-3D path.
    /// The runtime composites this "glass over 3D": the woven 3D under the
    /// layer's pixel rect goes flat 2D (implicit mask) and the Canvas content is
    /// alpha-composited on top. This is what the transparent demo uses for its
    /// speech bubble (TigerSpeechBubble). It superseded the legacy 2D-surround
    /// handoff (the removed DisplayXRSurround) for in-canvas 2D content —
    /// sidestepping that path's stale-RenderTexture-pointer fragility (the bubble
    /// vanishing when Unity reallocated the surround RT): this path recreates its
    /// overlay swapchain whenever the RT changes.
    ///
    /// Like <see cref="DisplayXRWindowSpaceUI"/> this takes over the Canvas it's
    /// attached to and drives it as a private WorldSpace canvas rendered by a
    /// dedicated orthographic camera into an offscreen RenderTexture. Give it its
    /// own Canvas GameObject.
    ///
    /// Position is authored in fractional window coords [0..1]; the component
    /// converts to the client-window pixel rect the Local2D layer requires using
    /// the live panel pixel size. Runs under the provider (Play Mode and built
    /// player alike) — it gates on <see cref="DisplayXRProviderDriver.IsActive"/>.
    /// </summary>
    [AddComponentMenu("DisplayXR/Local 2D")]
    [RequireComponent(typeof(Canvas))]
    [ExecuteAlways]
    public class DisplayXRLocal2D : MonoBehaviour
    {
        [Header("Window Position (fractional 0..1)")]

        [Tooltip("Left edge as fraction of window width.")]
        [Range(0f, 1f)] public float positionX = 0.35f;

        [Tooltip("Top edge as fraction of window height.")]
        [Range(0f, 1f)] public float positionY = 0.05f;

        [Tooltip("Width as fraction of window width.")]
        [Range(0f, 1f)] public float width = 0.3f;

        [Tooltip("Height as fraction of window height.")]
        [Range(0f, 1f)] public float height = 0.18f;

        [Header("Explicit pixel rect (overrides fractional)")]

        [Tooltip("When set, the dest rect is taken from ExplicitRect (client-window " +
                 "pixels, top-left) instead of the fractional position above. Use when " +
                 "the caller already computes an exact panel-pixel rect (e.g. a region " +
                 "editor). Set via SetExplicitRect each frame.")]
        public bool useExplicitRect;

        /// <summary>Dest rect in client-window pixels (top-left origin) when
        /// <see cref="useExplicitRect"/> is true.</summary>
        public RectInt ExplicitRect;

        /// <summary>Set the explicit dest rect (client-window pixels) and enable
        /// explicit-rect mode. Safe to call every frame.</summary>
        /// <summary>
        /// Force the overlay to re-render on the next frame, regardless of
        /// <see cref="maxRefreshHz"/>. Call this after changing Local2D content
        /// when the throttle's latency would be noticeable (#244).
        /// </summary>
        public void SetDirty()
        {
            m_ForceRender = true;
        }

        // #244 — the content-change dirty signal, wired to every Graphic's dirty
        // callbacks below. Kept a plain instance method (not a lambda) so the matching
        // Unregister* calls remove exactly what Register* added.
        private void MarkContentDirty()
        {
            m_ForceRender = true;
        }

        // Register MarkContentDirty on every Graphic under the canvas (vertices,
        // material and layout). Unregisters the previous set first, so this doubles as
        // the re-scan when the hierarchy changed. includeInactive: an inactive graphic
        // can be enabled later and must already be tracked when it is.
        private void RegisterContentDirtyTracking()
        {
            UnregisterContentDirtyTracking();
            GetComponentsInChildren(true, m_TrackedGraphics);
            for (int i = 0; i < m_TrackedGraphics.Count; i++)
            {
                var g = m_TrackedGraphics[i];
                if (g == null) continue;
                g.RegisterDirtyVerticesCallback(MarkContentDirty);
                g.RegisterDirtyMaterialCallback(MarkContentDirty);
                g.RegisterDirtyLayoutCallback(MarkContentDirty);
            }
            m_ContentGateActive = true;
        }

        private void UnregisterContentDirtyTracking()
        {
            for (int i = 0; i < m_TrackedGraphics.Count; i++)
            {
                var g = m_TrackedGraphics[i];
                if (g == null) continue;
                g.UnregisterDirtyVerticesCallback(MarkContentDirty);
                g.UnregisterDirtyMaterialCallback(MarkContentDirty);
                g.UnregisterDirtyLayoutCallback(MarkContentDirty);
            }
            m_TrackedGraphics.Clear();
            m_ContentGateActive = false;
        }

        // #244 refresh throttle. m_ForceRender covers the first frame, explicit
        // SetDirty() calls, and geometry changes; m_BridgeDirty makes the provider
        // bridge copy follow the camera instead of running unconditionally.
        private float m_LastRenderTime = float.NegativeInfinity;
        private bool m_ForceRender = true;
        private bool m_BridgeDirty = true;

        // #244 content-change gate (renderOnlyWhenContentChanges). We register Unity's
        // public Graphic dirty callbacks on every Graphic under the canvas; each fires
        // MarkDirty, so a text/sprite/layout change re-renders exactly one frame. New
        // graphics spawned at runtime (a dialog, a list item) are caught by counting the
        // Graphics in our subtree each frame (a no-alloc traversal, cheap next to the
        // canvas render it gates) and re-registering when the count changes. A MISSED
        // graphic would show stale content, so the check fails safe toward rendering.
        // m_ContentGateActive tracks the mode so a runtime toggle registers/unregisters
        // cleanly. Edge: swapping one graphic for another in one frame keeps the count
        // equal and is not detected — call SetDirty() if you do that.
        private readonly List<Graphic> m_TrackedGraphics = new List<Graphic>();
        private readonly List<Graphic> m_ScanScratch = new List<Graphic>();
        private bool m_ContentGateActive;

        public void SetExplicitRect(int x, int y, int w, int h)
        {
            useExplicitRect = true;
            ExplicitRect = new RectInt(x, y, w, h);
        }

        [Header("Render Settings")]

        [Tooltip("Size of the canvas in canvas units — what its layout (paddings, font " +
                 "sizes) is designed against. The overlay RenderTexture is this times " +
                 "renderScale.")]
        public Vector2Int resolution = new Vector2Int(1024, 512);

        [Tooltip("Overlay RenderTexture pixels per canvas unit. 1 = one pixel per unit " +
                 "(the original behaviour). Lower it when the canvas is designed larger " +
                 "than it appears on screen: the compositor then shrinks a smaller texture " +
                 "instead of a big one, which keeps small text from breaking up, and the " +
                 "layout stays exactly as designed. Read when the component enables.")]
        [Range(0.1f, 2f)]
        public float renderScale = 1f;

        // Pixel size of the overlay RT: resolution x renderScale, at least 1x1 and no
        // larger than the GPU allows (scaled down uniformly, so the aspect is kept and
        // what native/the bridge are told always matches the RT that really exists).
        private Vector2Int RtSize
        {
            get
            {
                float w = Mathf.Max(1f, resolution.x * renderScale);
                float h = Mathf.Max(1f, resolution.y * renderScale);
                float max = SystemInfo.maxTextureSize;
                float fit = Mathf.Min(1f, max / Mathf.Max(w, h));
                return new Vector2Int(Mathf.Max(1, Mathf.RoundToInt(w * fit)),
                                      Mathf.Max(1, Mathf.RoundToInt(h * fit)));
            }
        }

        [Tooltip("Maximum times per second the overlay re-renders. Local2D content is " +
                 "typically static (a speech bubble, a HUD), but an enabled offscreen " +
                 "camera renders EVERY frame — and in provider mode each frame also pays " +
                 "a full-RT bridge copy. Throttling both to a few Hz is imperceptible for " +
                 "text yet removes a fixed per-frame cost. Content still appears within " +
                 "1/N s, and SetDirty() forces an immediate refresh. 0 = every frame " +
                 "(default; unchanged behaviour). See displayxr-unity#244.")]
        public float maxRefreshHz = 0f;

        [Tooltip("Render the overlay ONLY when the canvas content actually changes, " +
                 "instead of every frame or on a fixed timer (#244). Discrete UI — text, " +
                 "sprites, layout — dirties automatically via Unity's Graphic dirty " +
                 "callbacks (registered on every Graphic under the canvas, re-scanned when " +
                 "children are added or removed, so runtime-spawned dialogs are covered). " +
                 "SetDirty() and a rect move also force a refresh. LIMITATION: a texture " +
                 "whose PIXELS change without a Unity dirty signal — a VideoPlayer target, " +
                 "a RenderTexture, an animated custom shader — will NOT auto-refresh; use " +
                 "maxRefreshHz or EveryFrame (leave this off) for those, or call SetDirty() " +
                 "each frame. When on, maxRefreshHz is ignored. Default off pending " +
                 "hardware validation.")]
        public bool renderOnlyWhenContentChanges = false;

        /// <summary>The RenderTexture capturing the Canvas content.</summary>
        public RenderTexture OverlayTexture { get; private set; }

        // This component's private stage (see DisplayXROverlayStage): its canvas and
        // camera sit there so no other overlay's camera sees this canvas.
        private int m_Stage = -1;
        private const int kPrivateLayer = 30;

        private Canvas m_Canvas;
        private RectTransform m_CanvasRect;
        private Camera m_OverlayCamera;

        private RenderMode m_OrigRenderMode;
        private Vector3 m_OrigCanvasPos;
        private Quaternion m_OrigCanvasRot;
        private Vector3 m_OrigCanvasScale;
        private int m_OrigCanvasLayer;
        private Camera m_OrigCanvasWorldCamera;
        private bool m_StateSaved;

        private int m_LastRectX = int.MinValue, m_LastRectY, m_LastRectW, m_LastRectH;

        // The provider owns a separate D3D12 device, so it exposes its own
        // cross-device Local2D bridge (like wsui). We Graphics.CopyTexture the overlay
        // RT into it each frame, because a raw same-device RT pointer handoff can't
        // cross the provider's device boundary.
        private bool m_ProviderMode;
        private Texture2D m_BridgeTex;
        // Native pointer m_BridgeTex wraps. The provider tears the bridge down and
        // builds a new one whenever the session restarts (the editor's docked<->undocked
        // switch restarts the display subsystem), so a non-null m_BridgeTex is NOT proof
        // the bridge is still live — it may wrap a dead pointer. Re-acquire when this
        // changes. See TryAcquireBridge.
        private System.IntPtr m_BridgePtr = System.IntPtr.Zero;
        // (#336) Vulkan has no wrappable bridge: the getter returns a session token in
        // place of m_BridgePtr, and the copy is a plugin event on the render thread.
        private bool m_VulkanBridge;
        private System.IntPtr m_RenderEventFunc = System.IntPtr.Zero;

        // The opt-in URP foreground clip (DisplayXR/ForegroundClipURP) is a built-in
        // FullScreenPassRendererFeature with NO XR-camera guard.
        // With a single default renderer it therefore also runs on THIS overlay
        // camera — clipping the bubble against the main rig's per-eye foreground far
        // (a different camera space), so the bubble vanishes when the 3D content
        // crosses the display plane (zoom-in / head-forward). The clip is enabled via
        // the _DXRForegroundFar global (z>0.5); we save+zero it for our render and
        // restore after, so the clip only ever applies to the projection/XR camera.
        // Inert in BiRP (RenderPipelineManager doesn't fire; the global is unset).
        private static readonly int s_ForegroundFarId = Shader.PropertyToID("_DXRForegroundFar");
        private Vector4 m_SavedForegroundFar;
        private bool m_CamRenderHooked;

        void OnEnable()
        {
            // Submitting an XrCompositionLayerLocal2DDXR when XR_DXR_local_3d_zone
            // isn't enabled makes the runtime reject the WHOLE xrEndFrame
            // (XR_ERROR_LAYER_INVALID) — black screen. Gate on it: if the runtime
            // doesn't support Local2D, stay inert (no RT, no submission) so the
            // rest of the scene renders normally.
            //
            // The provider (the sole backend since #166) enables XR_DXR_local_3d_zone
            // on its own OpenXR instance and is the only thing that submits the Local2D
            // layer, so gate purely on the provider being active. When it isn't (edit
            // mode, or XR not started) stay inert — no RT, no submission — so the rest
            // of the scene renders normally.
            m_ProviderMode = DisplayXRProviderDriver.IsActive;
            m_VulkanBridge = m_ProviderMode &&
                             SystemInfo.graphicsDeviceType == GraphicsDeviceType.Vulkan;
            if (!m_ProviderMode)
                return;

            m_Canvas = GetComponent<Canvas>();
            m_CanvasRect = m_Canvas.GetComponent<RectTransform>();

            // A CanvasScaler fights the WorldSpace transform this component drives:
            // it rewrites canvas.scaleFactor / referencePixelsPerUnit from the live
            // screen size every frame. On a full-screen transparent overlay the
            // reported screen size can flap during setup/resize, intermittently
            // mis-scaling the content off the ortho camera's frustum → the RT
            // renders blank that frame (the "bubble shows up intermittently" bug).
            // We own the canvas transform fully, so neutralize any scaler.
            var scaler = GetComponent<UnityEngine.UI.CanvasScaler>();
            if (scaler != null && scaler.enabled)
            {
                scaler.enabled = false;
                Debug.Log("[DisplayXR] Local2D: disabled CanvasScaler (component drives the WorldSpace transform).");
            }

            m_OrigRenderMode = m_Canvas.renderMode;
            m_OrigCanvasPos = m_CanvasRect.position;
            m_OrigCanvasRot = m_CanvasRect.rotation;
            m_OrigCanvasScale = m_CanvasRect.localScale;
            m_OrigCanvasLayer = gameObject.layer;
            m_OrigCanvasWorldCamera = m_Canvas.worldCamera;
            m_StateSaved = true;

            // RT with explicit depth-stencil (URP RenderGraph requirement),
            // BGRA8 to match the overlay swapchain picker default on Windows.
            // The _SRGB variant shares that bit layout, so the raw copy into the bridge and
            // the native swapchain stays valid while Unity encodes linear->sRGB on store.
            // Without it a Linear project's canvas is stored unencoded and reads too dark.
            Vector2Int rtSize = RtSize;
            var rtDesc = new RenderTextureDescriptor(rtSize.x, rtSize.y,
                QualitySettings.activeColorSpace == ColorSpace.Linear
                    ? GraphicsFormat.B8G8R8A8_SRGB
                    : GraphicsFormat.B8G8R8A8_UNorm,
                GraphicsFormat.D24_UNorm_S8_UInt)
            {
                msaaSamples = 1,
                useMipMap = false,
                autoGenerateMips = false,
            };
            OverlayTexture = new RenderTexture(rtDesc) { name = "DisplayXR_Local2D" };
            OverlayTexture.Create();

            // WorldSpace canvas parked far away on a private layer.
            m_Canvas.renderMode = RenderMode.WorldSpace;
            if (m_Stage < 0) m_Stage = DisplayXROverlayStage.Acquire();
            Vector3 stagePos = DisplayXROverlayStage.Position(m_Stage);
            m_CanvasRect.position = stagePos;
            m_CanvasRect.rotation = Quaternion.identity;
            m_CanvasRect.localScale = new Vector3(0.01f, 0.01f, 0.01f);
            m_CanvasRect.sizeDelta = resolution;
            SetLayerRecursive(gameObject, kPrivateLayer);

            // Dedicated ortho camera. Flipped up-vector Y-flips the RT to match
            // the swapchain image's top-left origin (same trick as wsui).
            var camGO = new GameObject("DisplayXR_Local2DCam");
            camGO.transform.SetParent(transform, false);
            camGO.hideFlags = HideFlags.HideAndDontSave;
            camGO.transform.position = stagePos + new Vector3(0, 0, 1);
            camGO.transform.rotation = Quaternion.LookRotation(Vector3.back, Vector3.down);

            m_OverlayCamera = camGO.AddComponent<Camera>();
            m_OverlayCamera.clearFlags = CameraClearFlags.SolidColor;
            m_OverlayCamera.backgroundColor = Color.clear;
            m_OverlayCamera.orthographic = true;
            m_OverlayCamera.orthographicSize = resolution.y * 0.005f;
            m_OverlayCamera.aspect = (float)resolution.x / resolution.y;
            m_OverlayCamera.nearClipPlane = 0.01f;
            m_OverlayCamera.farClipPlane = 10f;
            m_OverlayCamera.targetTexture = OverlayTexture;
            m_OverlayCamera.cullingMask = 1 << kPrivateLayer;
            m_OverlayCamera.depth = -1000;
            // Render in Unity's normal camera loop (enabled), NOT via a manual
            // Camera.Render() in LateUpdate. The manual path raced the canvas
            // rebuild: Unity rebuilds the UI batch in willRenderCanvases, which
            // runs AFTER LateUpdate, so a LateUpdate Render() intermittently
            // captured an empty canvas batch (camera clear landed, UI didn't —
            // the "bubble shows up intermittently" bug; confirmed by an opaque-
            // clear bisect: the clear was stable, the UI content was not). An
            // enabled offscreen camera with a targetTexture renders every frame
            // after the engine's canvas rebuild, so the UI is always present.
            m_OverlayCamera.enabled = true;

            m_Canvas.worldCamera = m_OverlayCamera;

            // Register the raw native texture unconditionally (mirrors
            // DisplayXRWindowSpaceUI). On Metal the provider reads this pending texture
            // directly (no cross-device bridge — the compositor is on Unity's own
            // MTLDevice) and blits it into its Local2D swapchain image. On Windows the
            // D3D provider path uses the cross-device bridge below and never reads the
            // pending texture, so this registration is inert there.
            DisplayXRNative.displayxr_local2d_set_texture(
                OverlayTexture.GetNativeTexturePtr(), OverlayTexture.width, OverlayTexture.height);
            if (m_ProviderMode)
                TryAcquireBridge(); // Windows: provider owns its own cross-device Local2D bridge

            // Scope the URP foreground clip out of our overlay camera (see field doc).
            RenderPipelineManager.beginCameraRendering += OnBeginOverlayCamera;
            RenderPipelineManager.endCameraRendering += OnEndOverlayCamera;
            m_CamRenderHooked = true;

            Debug.Log($"[DisplayXR] Local2D enabled: {resolution.x}x{resolution.y}" +
                      (Mathf.Approximately(renderScale, 1f) ? "" :
                       $" canvas units, RT {OverlayTexture.width}x{OverlayTexture.height} (renderScale {renderScale:F2})"));
        }

        // Disable the foreground clip for the overlay camera's render, restore after,
        // so the clip never reaches the bubble (it must only clip the projection/XR
        // camera). cam-identity gated so other cameras are untouched.
        void OnBeginOverlayCamera(ScriptableRenderContext ctx, Camera cam)
        {
            if (cam != m_OverlayCamera) return;
            m_SavedForegroundFar = Shader.GetGlobalVector(s_ForegroundFarId);
            if (m_SavedForegroundFar.z > 0.5f)
                Shader.SetGlobalVector(s_ForegroundFarId, Vector4.zero);
        }

        void OnEndOverlayCamera(ScriptableRenderContext ctx, Camera cam)
        {
            if (cam != m_OverlayCamera) return;
            if (m_SavedForegroundFar.z > 0.5f)
                Shader.SetGlobalVector(s_ForegroundFarId, m_SavedForegroundFar);
            // #244 — the overlay RT now holds new content, so the provider bridge
            // copy in the next LateUpdate has something to do. This is the precise
            // "did it render" signal (the camera may have been gated off).
            m_BridgeDirty = true;
        }

        // Provider mode: acquire the provider's cross-device Local2D bridge and wrap it
        // as an external Texture2D we Graphics.CopyTexture the overlay RT into. Lazy —
        // the session may come up after OnEnable. Mirrors DisplayXRWindowSpaceUI.
        // Re-acquires across session restarts: the getter is cheap (it early-returns
        // while the session is down and its create is idempotent), so poll it and re-wrap
        // whenever the native pointer changes. Returning early on "m_BridgeTex != null"
        // was wrong — after a restart that texture wraps a DESTROYED native resource, so
        // the copy below silently went nowhere and the 2D content never came back (the
        // avatar's speech bubble vanished on undock and stayed gone through re-dock).
        private void TryAcquireBridge()
        {
            if (OverlayTexture == null) return;
            try
            {
                // The bridge mirrors the RT pixel for pixel (CopyTexture needs equal
                // sizes), so ask for the RT's size, not the canvas-unit resolution.
                DisplayXRProviderNative.dxr_prov_get_local2d_bridge(
                    (uint)OverlayTexture.width, (uint)OverlayTexture.height,
                    out System.IntPtr bridgePtr, out uint bw, out uint bh);

                if (bridgePtr == System.IntPtr.Zero || bw == 0 || bh == 0)
                {
                    // Session down / not ready. Drop a stale wrapper so the next live
                    // bridge is picked up cleanly rather than copied into a dead one.
                    if (m_BridgeTex != null) ReleaseBridgeTex();
                    m_BridgePtr = System.IntPtr.Zero;
                    return;
                }
                if (m_VulkanBridge)
                {
                    // Vulkan (#336): bridgePtr is a session token, never a texture. A new
                    // token is a new session — same rect re-push as the wrapper path below.
                    if (bridgePtr == m_BridgePtr) return;
                    m_BridgePtr = bridgePtr;
                    m_LastRectX = m_LastRectY = m_LastRectW = m_LastRectH = int.MinValue;
                    Debug.Log($"[DisplayXR] Local2D: provider session {(long)bridgePtr} (Vulkan overlay bridge, rect re-push armed)");
                    return;
                }
                if (m_BridgeTex != null && bridgePtr == m_BridgePtr) return; // unchanged

                if (m_BridgeTex != null) ReleaseBridgeTex();
                m_BridgeTex = Texture2D.CreateExternalTexture(
                    (int)bw, (int)bh, TextureFormat.BGRA32, false, true, bridgePtr);
                m_BridgeTex.name = "DisplayXR_Local2DBridge";
                m_BridgePtr = bridgePtr;
                // A new bridge pointer means a NEW SESSION. dxr_prov_session_stop memsets
                // the provider state, clearing the Local2D rect — but the rect push below
                // is change-detected against m_LastRect*, which still matches, so it would
                // never re-push and the runtime would composite no Local2D layer at all.
                // Invalidate the cache so LateUpdate re-pushes the rect this frame.
                m_LastRectX = m_LastRectY = m_LastRectW = m_LastRectH = int.MinValue;
                Debug.Log($"[DisplayXR] Local2D: provider bridge acquired {bw}x{bh} (rect re-push armed)");
            }
            catch (System.EntryPointNotFoundException) { }
        }

        private void ReleaseBridgeTex()
        {
            if (m_BridgeTex != null)
            {
                if (Application.isPlaying) Destroy(m_BridgeTex); else DestroyImmediate(m_BridgeTex);
                m_BridgeTex = null;
            }
            m_BridgePtr = System.IntPtr.Zero;
        }

        void OnDisable()
        {
            DisplayXROverlayStage.Release(m_Stage);
            m_Stage = -1;
            UnregisterContentDirtyTracking();   // #244 — drop Graphic dirty callbacks
            ReleaseBridgeTex();

            if (m_CamRenderHooked)
            {
                RenderPipelineManager.beginCameraRendering -= OnBeginOverlayCamera;
                RenderPipelineManager.endCameraRendering -= OnEndOverlayCamera;
                m_CamRenderHooked = false;
            }

            if (m_ProviderMode)
                DisplayXRProviderNative.dxr_prov_set_local2d_rect(0, 0, 0, 0);
            else if (DisplayXRNative.Available) // (#502) enabled without XR, maybe without the plug-in
                DisplayXRNative.displayxr_local2d_clear();

            if (m_StateSaved && m_Canvas != null)
            {
                m_Canvas.renderMode = m_OrigRenderMode;
                m_Canvas.worldCamera = m_OrigCanvasWorldCamera;
                if (m_CanvasRect != null)
                {
                    m_CanvasRect.position = m_OrigCanvasPos;
                    m_CanvasRect.rotation = m_OrigCanvasRot;
                    m_CanvasRect.localScale = m_OrigCanvasScale;
                }
                SetLayerRecursive(gameObject, m_OrigCanvasLayer);
                m_StateSaved = false;
            }

            if (m_OverlayCamera != null)
            {
                if (Application.isPlaying) Destroy(m_OverlayCamera.gameObject);
                else DestroyImmediate(m_OverlayCamera.gameObject);
            }

            if (OverlayTexture != null)
            {
                OverlayTexture.Release();
                if (Application.isPlaying) Destroy(OverlayTexture);
                else DestroyImmediate(OverlayTexture);
                OverlayTexture = null;
            }
        }

        void LateUpdate()
        {
            if (m_OverlayCamera == null || OverlayTexture == null) return;

            // Keep the camera aspect at the live pixel-rect aspect so the bubble
            // isn't stretched when the panel resizes.
            if (TryGetPanelPixelSize(out int px, out int py, out int pw, out int ph) &&
                pw > 0 && ph > 0)
            {
                float aspect = (float)pw / ph;
                m_OverlayCamera.orthographicSize = resolution.y * 0.005f;
                m_OverlayCamera.aspect = aspect;
                if (m_CanvasRect != null)
                    m_CanvasRect.sizeDelta = new Vector2(resolution.y * aspect, resolution.y);

                if (px != m_LastRectX || py != m_LastRectY ||
                    pw != m_LastRectW || ph != m_LastRectH)
                {
                    if (m_ProviderMode)
                        DisplayXRProviderNative.dxr_prov_set_local2d_rect(px, py, pw, ph);
                    else
                        DisplayXRNative.displayxr_local2d_set_rect(px, py, pw, ph);
                    m_LastRectX = px; m_LastRectY = py;
                    m_LastRectW = pw; m_LastRectH = ph;
                    m_ForceRender = true; // geometry moved — refresh now, not on the next tick
                }
            }

            // #244 — gate the overlay camera instead of letting it render every
            // frame. Still Unity's normal camera loop (so the canvas rebuild
            // ordering that OnEnable documents is untouched); we only choose
            // WHICH frames it runs on. Setting this in LateUpdate takes effect
            // for the render that follows later this same frame.
            if (renderOnlyWhenContentChanges)
            {
                // Register dirty callbacks the first time the mode is seen (also after
                // a runtime toggle from throttle/every-frame), and re-scan whenever the
                // subtree's Graphic count changed so runtime-spawned graphics get tracked.
                if (!m_ContentGateActive)
                {
                    RegisterContentDirtyTracking();
                    m_ForceRender = true; // first frame under the mode
                }
                else
                {
                    GetComponentsInChildren(true, m_ScanScratch);
                    if (m_ScanScratch.Count != m_TrackedGraphics.Count)
                    {
                        RegisterContentDirtyTracking(); // re-scan: children added/removed
                        m_ForceRender = true;
                    }
                }

                // Pure content gate: render exactly the frames marked dirty. A texture
                // whose pixels change with no Unity dirty signal (video, custom shader)
                // is the documented limitation — use a throttle or every-frame instead.
                m_OverlayCamera.enabled = m_ForceRender;
                if (m_ForceRender)
                {
                    m_LastRenderTime = Time.unscaledTime;
                    m_ForceRender = false;
                }
            }
            else
            {
                // Left the content-gate mode (or never entered it): drop the callbacks.
                if (m_ContentGateActive)
                    UnregisterContentDirtyTracking();

                if (maxRefreshHz > 0f)
                {
                    float period = 1f / maxRefreshHz;
                    bool due = m_ForceRender || (Time.unscaledTime - m_LastRenderTime) >= period;
                    m_OverlayCamera.enabled = due;
                    if (due)
                    {
                        m_LastRenderTime = Time.unscaledTime;
                        m_ForceRender = false;
                    }
                }
                else if (!m_OverlayCamera.enabled)
                {
                    m_OverlayCamera.enabled = true; // throttle turned off at runtime
                }
            }

            // Provider mode: mirror the overlay RT into the provider's cross-device
            // bridge each frame (the enabled camera rendered it in Unity's loop). The
            // provider copies the bridge into its Local2D swapchain at submit. 1-frame
            // latency is invisible for a HUD/bubble.
            if (m_ProviderMode)
            {
                // Unconditional — TryAcquireBridge detects a session restart by the
                // native pointer changing, which a "== null" guard would hide.
                TryAcquireBridge();
                // #244 — the copy only needs to run when the overlay camera has
                // actually re-rendered since the last one (OnEndOverlayCamera sets
                // the flag). Unthrottled that is still every frame, so this is a
                // no-op change at maxRefreshHz = 0.
                if (m_VulkanBridge)
                {
                    // Vulkan (#336): the plugin event records the copy on Unity's render
                    // thread. The provider owns the "a copy is wanted" state: it is set
                    // when its bridge is (re)created and when we report a re-render, and
                    // cleared only once a copy is actually recorded — so a skipped event
                    // is retried and a bridge created after the last re-render still
                    // gets filled.
                    try
                    {
                        if (m_BridgePtr != System.IntPtr.Zero && OverlayTexture != null)
                        {
                            if (m_BridgeDirty)
                            {
                                DisplayXRProviderNative.dxr_prov_local2d_request_copy();
                                m_BridgeDirty = false;
                            }
                            if (DisplayXRProviderNative.dxr_prov_local2d_needs_copy() != 0)
                            {
                                if (m_RenderEventFunc == System.IntPtr.Zero)
                                    m_RenderEventFunc = DisplayXRProviderNative.dxr_prov_get_render_event_func();
                                if (m_RenderEventFunc != System.IntPtr.Zero)
                                    GL.IssuePluginEvent(m_RenderEventFunc,
                                        DisplayXRProviderNative.kVkOverlayCopyLocal2DEvent);
                            }
                        }
                    }
                    catch (System.EntryPointNotFoundException)
                    {
                        // Native plugin older than the managed side: stay inert instead
                        // of throwing every frame.
                        Debug.LogWarning("[DisplayXR] Local2D: native plugin lacks the Vulkan overlay " +
                                         "exports (#336) — Local2D disabled on Vulkan.");
                        m_VulkanBridge = false;
                        m_BridgePtr = System.IntPtr.Zero;
                    }
                }
                else if (m_BridgeTex != null && OverlayTexture != null && m_BridgeDirty)
                {
                    Graphics.CopyTexture(OverlayTexture, m_BridgeTex);
                    m_BridgeDirty = false;
                }
            }
            // No manual Render() here — the camera is enabled and renders in
            // Unity's loop after the canvas rebuild (see OnEnable). This is the
            // fix for the intermittent-blank UI content.
        }

        // Convert the fractional rect to client-window pixels using the live
        // panel size (built-app: the runtime composites into Unity's window, so
        // Screen.* is the panel).
        private bool TryGetPanelPixelSize(out int x, out int y, out int w, out int h)
        {
            // Explicit-rect mode: the caller supplies an exact client-window pixel
            // rect (e.g. a region editor that already knows the panel size). This
            // is authoritative — no Screen.* scaling, which can disagree with the
            // runtime's actual panel size for a full-screen overlay.
            if (useExplicitRect)
            {
                x = ExplicitRect.x; y = ExplicitRect.y;
                w = ExplicitRect.width; h = ExplicitRect.height;
                return w > 0 && h > 0;
            }

            x = y = w = h = 0;
            if (Screen.width <= 0 || Screen.height <= 0) return false;
            float sw = Screen.width, sh = Screen.height;
            x = Mathf.RoundToInt(Mathf.Clamp01(positionX) * sw);
            y = Mathf.RoundToInt(Mathf.Clamp01(positionY) * sh);
            w = Mathf.RoundToInt(Mathf.Clamp01(width) * sw);
            h = Mathf.RoundToInt(Mathf.Clamp01(height) * sh);
            return w > 0 && h > 0;
        }

        private static void SetLayerRecursive(GameObject go, int layer)
        {
            go.layer = layer;
            foreach (Transform child in go.transform)
                SetLayerRecursive(child.gameObject, layer);
        }
    }
}
