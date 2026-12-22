// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#if UNITY_EDITOR
using UnityEngine;

namespace DisplayXR
{
    /// <summary>
    /// Shared Scene-view gizmo primitives for DisplayXRDisplay / DisplayXRCamera.
    /// Re-implements the canonical Kooima eye-factor math
    /// (native~/display3d_view.c, display3d_apply_eye_factors_n) in C# so the
    /// drawn frustum origins match what the runtime actually consumes in
    /// xrLocateViews. Supports N views (Standard 3D = 2, quad = 4,
    /// lenticular = 8, …) by reading the runtime's per-view state through
    /// the native display-info / eye-position getters.
    /// </summary>
    internal static class DisplayXRGizmoHelpers
    {
        public const int MAX_VIEWS = 16;
        public const float NOMINAL_IPD_METERS = 0.063f;
        public const float NOMINAL_VIEWER_Z_FALLBACK = 0.5f;

        // Camera-centric convergence plane. Below PARALLEL_INV_THRESHOLD the rig is
        // parallel (no finite convergence), and its gizmo and Scene view handle use a
        // preview plane at PARALLEL_PREVIEW_DISTANCE (rig-local units) instead.
        public const float PARALLEL_INV_THRESHOLD = 0.001f;
        public const float PARALLEL_PREVIEW_DISTANCE = 2f;

        // -----------------------------------------------------------------
        // Session detection (selection-driven in Edit Mode; active-rig-only
        // when a DisplayXR session is alive)
        // -----------------------------------------------------------------

        public static bool IsSessionActive()
        {
            // The provider (and thus a live session) only runs in Play Mode /
            // built apps. In Edit Mode there is no session, so gizmos are
            // selection-driven.
            return Application.isPlaying;
        }

        const string kAlwaysShowPref = "DisplayXR.Gizmos.AlwaysShow";
        static int s_AlwaysShow = -1;

        /// <summary>Draw every rig's frustum / convergence gizmo in Edit Mode even when the
        /// rig is not selected (editor preference, OFF by default; menu DisplayXR > Gizmos >
        /// Always Show Rig Gizmos). With a session alive the active rig always draws and the
        /// others never do, whatever this says.</summary>
        public static bool AlwaysShowRigGizmos
        {
            get
            {
                if (s_AlwaysShow < 0)
                    s_AlwaysShow = UnityEditor.EditorPrefs.GetBool(kAlwaysShowPref, false) ? 1 : 0;
                return s_AlwaysShow != 0;
            }
            set
            {
                s_AlwaysShow = value ? 1 : 0;
                UnityEditor.EditorPrefs.SetBool(kAlwaysShowPref, value);
            }
        }

        /// <summary>For a rig's OnDrawGizmos (called whether or not it is selected): the
        /// active rig while a session is alive, or every rig in Edit Mode when
        /// <see cref="AlwaysShowRigGizmos"/> is on.</summary>
        public static bool ShouldDrawRigGizmo(Camera cam)
        {
            if (IsSessionActive())
                return cam != null && DisplayXRRigManager.ActiveCamera == cam;
            return AlwaysShowRigGizmos;
        }

        // -----------------------------------------------------------------
        // Data source
        // -----------------------------------------------------------------

        public struct CanvasRect
        {
            public int x, y;
            public uint w, h;
            public bool isValid;
        }

        /// <summary>
        /// Active 3D canvas sub-rect (window-client pixels), used to mirror the
        /// window-relative Kooima shift the runtime applies. isValid=false when no
        /// sub-rect is set (full-window canvas). Returns invalid in Edit Mode (no
        /// live session).
        /// </summary>
        public static CanvasRect TryGetCanvasRect()
        {
            var r = new CanvasRect();
            try
            {
                int valid = DisplayXRNative.displayxr_get_canvas_rect_px(
                    out r.x, out r.y, out r.w, out r.h);
                r.isValid = valid != 0;
            }
            catch (System.DllNotFoundException) { r.isValid = false; }
            catch (System.EntryPointNotFoundException) { r.isValid = false; }
            return r;
        }

        /// <summary>
        /// Live Kooima canvas (window on the panel) from the runtime's
        /// XR_DXR_view_rig raw channel, published each frame by the provider
        /// (#189). rect is in panel pixels (top-left origin) — used for the
        /// window-relative eye rebase; size (meters) is the physical canvas —
        /// used for the convergence-plane aspect. Invalid in Edit Mode / on
        /// runtimes that don't fill the raw canvas fields.
        /// </summary>
        public struct KooimaCanvas
        {
            public int rectX, rectY, rectW, rectH; // panel pixels, top-left origin
            public float widthMeters, heightMeters; // physical canvas size
            public bool isValid;
        }

        public static KooimaCanvas TryGetKooimaCanvas()
        {
            var c = new KooimaCanvas();
            try
            {
                int valid = DisplayXRNative.displayxr_get_kooima_canvas(
                    out c.rectX, out c.rectY, out c.rectW, out c.rectH,
                    out c.widthMeters, out c.heightMeters);
                c.isValid = valid != 0 && c.rectW > 0 && c.rectH > 0
                            && c.widthMeters > 0f && c.heightMeters > 0f;
            }
            catch (System.DllNotFoundException) { c.isValid = false; }
            catch (System.EntryPointNotFoundException) { c.isValid = false; }
            return c;
        }

        /// <summary>
        /// Mirrors the window-relative Kooima shift the runtime applies in
        /// xrLocateViews. Returns the virtual-display dims (meters) for sizing
        /// the gizmo rect, and the eye-offset (meters) to subtract from raw eye
        /// positions.
        ///
        /// Preferred source: the runtime's live Kooima canvas (#189) — its
        /// physical size gives the convergence-plane dims directly and its
        /// panel-pixel rect gives the exact window-relative recentering, so the
        /// gizmo tracks window move/resize. Falls back to the app-set canvas
        /// sub-rect (zone/2D-surround apps), then to pass-through (physical
        /// panel dims, no shift) when neither is available.
        /// </summary>
        public static void ComputeWindowRelativeShift(
            DisplayXRDisplayInfo info, CanvasRect canvas,
            out float windowWidthMeters, out float windowHeightMeters,
            out float eyeOffsetXMeters, out float eyeOffsetYMeters)
        {
            // Default = pass-through (physical-display dims, no shift).
            windowWidthMeters = info.isValid ? info.displayWidthMeters : 0f;
            windowHeightMeters = info.isValid ? info.displayHeightMeters : 0f;
            eyeOffsetXMeters = 0f;
            eyeOffsetYMeters = 0f;

            // Preferred: the runtime's live Kooima canvas. Its physical size is
            // the convergence-plane dims; its panel-pixel rect recenters the
            // eyes from panel-center to window-center. Needs display-info pixel
            // + physical dims to convert panel pixels → meters.
            var kc = TryGetKooimaCanvas();
            if (kc.isValid && info.isValid
                && info.displayPixelWidth > 0 && info.displayPixelHeight > 0
                && info.displayWidthMeters > 0f && info.displayHeightMeters > 0f)
            {
                windowWidthMeters = kc.widthMeters;
                windowHeightMeters = kc.heightMeters;

                float kcPxX = info.displayWidthMeters / info.displayPixelWidth;
                float kcPxY = info.displayHeightMeters / info.displayPixelHeight;
                float kcWinCX = kc.rectX + kc.rectW * 0.5f;
                float kcWinCY = kc.rectY + kc.rectH * 0.5f;
                float kcDispCX = info.displayPixelWidth * 0.5f;
                float kcDispCY = info.displayPixelHeight * 0.5f;
                eyeOffsetXMeters = (kcWinCX - kcDispCX) * kcPxX;
                eyeOffsetYMeters = (kcWinCY - kcDispCY) * kcPxY;
#if UNITY_EDITOR_WIN
                // Panel pixels are top-down; OpenXR eye coords are Y-up.
                eyeOffsetYMeters = -eyeOffsetYMeters;
#endif
                return;
            }

            if (!canvas.isValid || !info.isValid) return;
            if (info.displayPixelWidth == 0 || info.displayPixelHeight == 0) return;
            if (canvas.w == 0 || canvas.h == 0) return;

            float pxSizeX = info.displayWidthMeters / (float)info.displayPixelWidth;
            float pxSizeY = info.displayHeightMeters / (float)info.displayPixelHeight;
            windowWidthMeters = canvas.w * pxSizeX;
            windowHeightMeters = canvas.h * pxSizeY;

            float winCenterX = canvas.x + canvas.w * 0.5f;
            float winCenterY = canvas.y + canvas.h * 0.5f;
            float dispCenterX = info.displayPixelWidth * 0.5f;
            float dispCenterY = info.displayPixelHeight * 0.5f;
            eyeOffsetXMeters = (winCenterX - dispCenterX) * pxSizeX;
            eyeOffsetYMeters = (winCenterY - dispCenterY) * pxSizeY;
#if UNITY_EDITOR_WIN
            // Win32 canvas Y is top-down; OpenXR eye coords are Y-up.
            // Matches the #ifdef _WIN32 in hooks.cpp:317 / standalone.cpp:1558.
            eyeOffsetYMeters = -eyeOffsetYMeters;
#endif
        }

        public static DisplayXRDisplayInfo ReadDisplayInfoFromNative()
        {
            var info = new DisplayXRDisplayInfo();
            // Read the runtime's display info from native shared state (populated
            // by the provider in Play Mode / built apps).
            try
            {
                DisplayXRNative.displayxr_get_display_info(
                    out info.displayWidthMeters,
                    out info.displayHeightMeters,
                    out info.displayPixelWidth,
                    out info.displayPixelHeight,
                    out info.nominalViewerX,
                    out info.nominalViewerY,
                    out info.nominalViewerZ,
                    out info.recommendedViewScaleX,
                    out info.recommendedViewScaleY,
                    out int isValid);
                info.isValid = isValid != 0;
            }
            catch (System.DllNotFoundException) { info.isValid = false; }
            return info;
        }

        /// <summary>
        /// Try to fill <paramref name="eyesOut"/> with the runtime's last
        /// per-view eye positions (OpenXR display-relative, right-hand,
        /// −Z forward). Returns the number written (2 eyes); 0 if no live data
        /// is available or the data is degenerate (all-zero, or L==R / all-same —
        /// head-center-only sessions).
        /// </summary>
        public static int TryGetLiveRawEyes(Vector3[] eyesOut)
        {
            if (eyesOut == null || eyesOut.Length == 0) return 0;
            int cap = eyesOut.Length;

            // Runtime eye positions from native shared state (Play Mode): 2 eyes.
            // Keep the tracked gate here — XR sessions can legitimately be in a
            // pre-tracked state and we don't want to draw stale data.
            if (cap >= 2)
            {
                int tracked = 0;
                try
                {
                    DisplayXRNative.displayxr_get_eye_positions(
                        out float lx, out float ly, out float lz,
                        out float rx, out float ry, out float rz,
                        out tracked);
                    if (tracked != 0)
                    {
                        eyesOut[0] = new Vector3(lx, ly, lz);
                        eyesOut[1] = new Vector3(rx, ry, rz);
                        if (!IsDegenerateEyeSet(eyesOut, 2)) return 2;
                    }
                }
                catch (System.DllNotFoundException) { }
                catch (System.EntryPointNotFoundException) { }
            }
            return 0;
        }

        // All-zero or all-equal positions mean the runtime hasn't actually
        // tracked the viewer yet — fall back to nominal so the user still
        // sees a sensible IPD separation.
        static bool IsDegenerateEyeSet(Vector3[] eyes, int count)
        {
            if (count == 0) return true;
            if (eyes[0] != Vector3.zero) return AllSame(eyes, count);
            // First eye is zero — check the rest.
            for (int i = 1; i < count; i++)
                if (eyes[i] != Vector3.zero) return AllSame(eyes, count);
            return true; // all zero
        }

        static bool AllSame(Vector3[] eyes, int count)
        {
            for (int i = 1; i < count; i++)
                if ((eyes[i] - eyes[0]).sqrMagnitude > 1e-8f) return false;
            return true;
        }

        /// <summary>
        /// Two-eye nominal pair around the runtime's nominal viewer (or a
        /// constant fallback when display info is invalid). Used when no
        /// live data is available.
        /// </summary>
        public static int FillNominalEyes(DisplayXRDisplayInfo info, Vector3[] eyesOut)
        {
            if (eyesOut == null || eyesOut.Length < 2) return 0;
            float nx = info.isValid ? info.nominalViewerX : 0f;
            float ny = info.isValid ? info.nominalViewerY : 0f;
            float nz = info.isValid ? info.nominalViewerZ : NOMINAL_VIEWER_Z_FALLBACK;
            float halfIpd = NOMINAL_IPD_METERS * 0.5f;
            eyesOut[0] = new Vector3(nx - halfIpd, ny, nz);
            eyesOut[1] = new Vector3(nx + halfIpd, ny, nz);
            return 2;
        }

        // -----------------------------------------------------------------
        // Kooima eye-factor math, N-view variant
        // (mirror display3d_apply_eye_factors_n at display3d_view.c:220-260)
        // -----------------------------------------------------------------

        public static void ApplyKooimaEyeFactorsN(
            Vector3[] rawEyes, int count,
            float nominalZ,
            float ipdFactor, float parallaxFactor, float perspectiveFactor,
            Vector3[] outEyes)
        {
            if (count <= 0) return;

            // Centroid of all eyes
            Vector3 center = Vector3.zero;
            for (int i = 0; i < count; i++) center += rawEyes[i];
            center /= count;

            // Parallax: lerp centroid toward (0, 0, nominalZ)
            Vector3 centerNew = new Vector3(
                parallaxFactor * center.x,
                parallaxFactor * center.y,
                nominalZ + parallaxFactor * (center.z - nominalZ));

            // IPD: scale each eye's offset from centroid
            for (int i = 0; i < count; i++)
            {
                Vector3 e = centerNew + (rawEyes[i] - center) * ipdFactor;
                outEyes[i] = e * perspectiveFactor;
            }
        }

        // -----------------------------------------------------------------
        // World-space placement per rig type
        // -----------------------------------------------------------------

        /// <summary>
        /// Display-centric: mirrors native display3d_compute_view
        /// (display3d_view.c:280-298). Applies anisotropic eye corrections
        /// (ax = sy/sx, az = sy/sz) and m2v_effective = vdh/(sy*display_h),
        /// then rig.position + rig.rotation only (no TransformPoint —
        /// lossyScale is already folded into m2v via /sy).
        /// </summary>
        public static int GetDisplayCentricEyesWorld(
            Transform rig,
            DisplayXRDisplayInfo info,
            float ipdFactor, float parallaxFactor, float perspectiveFactor,
            float virtualDisplayHeight,
            Vector3[] worldEyesOut, out bool isLive)
        {
            int count = TryGetLiveRawEyes(worldEyesOut);
            isLive = count > 0;
            if (!isLive) count = FillNominalEyes(info, worldEyesOut);

            // Mirror native: shift raw eyes from display-relative to
            // window-relative coords before Kooima factors, and use the
            // WINDOW height as the Kooima "screen" height for m2v scaling
            // (display3d_view.c:280 — m2v = vdh / screen->height_m).
            // When canvas isn't valid, winH_m falls back to physical
            // display height (pass-through), matching old behavior.
            ComputeWindowRelativeShift(info, TryGetCanvasRect(),
                out float _winW_m, out float winH_m,
                out float offX_m, out float offY_m);
            if (offX_m != 0f || offY_m != 0f)
            {
                Vector3 shift = new Vector3(offX_m, offY_m, 0f);
                for (int i = 0; i < count; i++) worldEyesOut[i] -= shift;
            }

            float nominalZ = info.isValid ? info.nominalViewerZ : NOMINAL_VIEWER_Z_FALLBACK;
            ApplyKooimaEyeFactorsN(
                worldEyesOut, count, nominalZ,
                ipdFactor, parallaxFactor, perspectiveFactor,
                worldEyesOut);

            float sx = SafeAbs(rig.lossyScale.x);
            float sy = SafeAbs(rig.lossyScale.y);
            float sz = SafeAbs(rig.lossyScale.z);
            float vdh = virtualDisplayHeight > 0f
                ? virtualDisplayHeight
                : (info.isValid ? info.displayHeightMeters : 0.2f);
            float screenH = winH_m > 0f ? winH_m
                : (info.isValid ? info.displayHeightMeters : 0.2f);
            float ax = sy / sx;
            float az = sy / sz;
            float m2v = (vdh / sy) / screenH;

            for (int i = 0; i < count; i++)
            {
                Vector3 e = worldEyesOut[i];
                Vector3 local = new Vector3(e.x * ax * m2v, e.y * m2v, e.z * az * m2v);
                worldEyesOut[i] = rig.position + rig.rotation * new Vector3(local.x, local.y, -local.z);
            }
            return count;
        }

        /// <summary>
        /// Camera-centric: each eye is placed as the displacement from
        /// nominal head-center (0, 0, nominalZ), z-flipped, scaled, then
        /// rotated and moved with the rig (which is the camera). Mirrors
        /// camera3d_view.c which multiplies raw eye by scene scale before
        /// rotation, on top of the IPD / parallax adjustments already applied
        /// by ApplyKooimaEyeFactorsN.
        /// <paramref name="eyeScale"/> is the rig's metersToVirtual in rig units, m2v / the
        /// rig's scale (<see cref="DisplayXRCamera.ProviderEyeScale"/>; 1 / scale = the
        /// physical spacing in world units), applied to the displacement as camera3d_view.c
        /// applies m2v (#496, #516). The rig's scale here is the one the driver folds,
        /// <c>lossyScale.y</c>, on every axis (#522).
        /// </summary>
        public static int GetCameraCentricEyesWorld(
            Transform rig,
            DisplayXRDisplayInfo info,
            float ipdFactor, float parallaxFactor,
            Vector3[] worldEyesOut, out bool isLive,
            float eyeScale = 1f)
        {
            if (!(eyeScale > 0f)) eyeScale = 1f;
            int count = TryGetLiveRawEyes(worldEyesOut);
            isLive = count > 0;
            if (!isLive) count = FillNominalEyes(info, worldEyesOut);

            float nominalZ = info.isValid ? info.nominalViewerZ : NOMINAL_VIEWER_Z_FALLBACK;
            ApplyKooimaEyeFactorsN(
                worldEyesOut, count, nominalZ,
                ipdFactor, parallaxFactor, perspectiveFactor: 1f,
                worldEyesOut);

            Vector3 headCenter = new Vector3(
                info.isValid ? info.nominalViewerX : 0f,
                info.isValid ? info.nominalViewerY : 0f,
                nominalZ);

            // (#522) The provider places the eyes in world units: the rig's position and
            // rotation, and only the scale the driver folds (lossyScale.y). TransformPoint
            // scaled each axis by its own lossy scale, so on a rig scaled (1, 2, 1) a 63 mm
            // baseline was drawn as 31.5 mm. Same placement as the display-centric glyphs.
            float worldScale = eyeScale * Mathf.Max(rig.lossyScale.y, 1e-4f);
            for (int i = 0; i < count; i++)
            {
                Vector3 d = (worldEyesOut[i] - headCenter) * worldScale;
                worldEyesOut[i] = rig.position + rig.rotation * new Vector3(d.x, d.y, -d.z);
            }
            return count;
        }

        static float SafeAbs(float v)
        {
            float a = Mathf.Abs(v);
            return a < 0.001f ? 1f : a;
        }

        // -----------------------------------------------------------------
        // Drawing primitives
        // -----------------------------------------------------------------

        /// <summary>Line widths of the rig gizmos, in px.</summary>
        public const float FrustumThickness = 2f, PlaneThickness = 3f;

        /// <summary>The combined frustum's color, on both rigs.</summary>
        public static readonly Color FrustumColor = new Color(1f, 1f, 1f, 0.9f);

        /// <summary>
        /// One frustum around every view's (Kooima) frustum, instead of one per eye. All views
        /// share the convergence-plane rectangle, so in front of it the outer edges run from the
        /// outermost eyes to its corners. Behind it the extents swap sides (the left edge belongs
        /// to the rightmost eye), so the volume opens slightly wider past the plane.
        ///
        /// Near and far are parallel to the convergence plane, not perpendicular to each eye's
        /// rays: that is how an off-axis projection clips. Both are clamped to keep the gizmo
        /// legible, so the camera's real far plane may sit further out.
        /// </summary>
        public static void DrawCombinedFrustum(
            Vector3[] eyes, int count,
            Vector3 cBL, Vector3 cBR, Vector3 cTR, Vector3 cTL,
            float nearDist, float farDist,
            Color color)
        {
            const float thickness = FrustumThickness;
            if (eyes == null || count <= 0) return;
            Vector3 center = (cBL + cBR + cTR + cTL) * 0.25f;
            Vector3 right = (cBR - cBL).normalized, up = (cTL - cBL).normalized;
            float hw = (cBR - cBL).magnitude * 0.5f, hh = (cTL - cBL).magnitude * 0.5f;
            Vector3 toEyes = Vector3.Cross(right, up).normalized;
            if (Vector3.Dot(eyes[0] - center, toEyes) < 0f) toEyes = -toEyes;

            // Distance from the plane to the closest eye, and the outermost eyes.
            float dMin = float.PositiveInfinity;
            int left = 0, rightmost = 0;
            for (int i = 0; i < count; i++)
            {
                dMin = Mathf.Min(dMin, Vector3.Dot(eyes[i] - center, toEyes));
                float x = Vector3.Dot(eyes[i] - center, right);
                if (x < Vector3.Dot(eyes[left] - center, right)) left = i;
                if (x > Vector3.Dot(eyes[rightmost] - center, right)) rightmost = i;
            }
            if (dMin < 1e-4f) return; // an eye on or behind the plane, degenerate

            float nSafe = Mathf.Clamp(nearDist, 0.001f, dMin * 0.5f);
            float fSafe = Mathf.Clamp(farDist, dMin * 1.5f, dMin * 3f);

            // Corners BL, BR, TR, TL of the box around every view, `offset` from the plane
            // (positive toward the eyes).
            Vector3[] Section(float offset)
            {
                float x0 = float.PositiveInfinity, x1 = float.NegativeInfinity;
                float y0 = float.PositiveInfinity, y1 = float.NegativeInfinity;
                for (int i = 0; i < count; i++)
                {
                    Vector3 e = eyes[i] - center;
                    float d = Vector3.Dot(e, toEyes);
                    float t = (d - offset) / d;
                    float ex = Vector3.Dot(e, right) * (1f - t), ey = Vector3.Dot(e, up) * (1f - t);
                    x0 = Mathf.Min(x0, ex - hw * t); x1 = Mathf.Max(x1, ex + hw * t);
                    y0 = Mathf.Min(y0, ey - hh * t); y1 = Mathf.Max(y1, ey + hh * t);
                }
                Vector3 c = center + toEyes * offset;
                return new[] { c + right * x0 + up * y0, c + right * x1 + up * y0,
                               c + right * x1 + up * y1, c + right * x0 + up * y1 };
            }

            Vector3[] near = Section(dMin - nSafe);
            Vector3[] plane = { cBL, cBR, cTR, cTL };
            Vector3[] far = Section(dMin - fSafe);
            for (int i = 0; i < 4; i++)
            {
                Vector3 eye = eyes[i == 0 || i == 3 ? left : rightmost];
                int next = (i + 1) % 4;
                DrawThickLine(eye, near[i], color, thickness);
                DrawThickLine(near[i], plane[i], color, thickness);
                DrawThickLine(plane[i], far[i], color, thickness);
                DrawThickLine(near[i], near[next], color, thickness);
                DrawThickLine(far[i], far[next], color, thickness);
            }
            if (left != rightmost) DrawThickLine(eyes[left], eyes[rightmost], color, thickness);
        }

        /// <summary>The convergence plane's (or virtual display's) outline.</summary>
        public static void DrawPlaneOutline(Vector3 bl, Vector3 br, Vector3 tr, Vector3 tl, Color color)
        {
            DrawThickLine(bl, br, color, PlaneThickness);
            DrawThickLine(br, tr, color, PlaneThickness);
            DrawThickLine(tr, tl, color, PlaneThickness);
            DrawThickLine(tl, bl, color, PlaneThickness);
        }

        /// <summary>
        /// A smooth line, <paramref name="thickness"/> px wide, faded where scene geometry covers
        /// it. The thin Gizmos line under it keeps the rig pickable: Handles lines drawn from
        /// OnDrawGizmos are not.
        /// </summary>
        public static void DrawThickLine(Vector3 a, Vector3 b, Color color, float thickness)
        {
            Gizmos.color = color;
            Gizmos.DrawLine(a, b);

            Color savedColor = UnityEditor.Handles.color;
            var savedZTest = UnityEditor.Handles.zTest;
            Matrix4x4 savedMatrix = UnityEditor.Handles.matrix;
            UnityEditor.Handles.matrix = Matrix4x4.identity;

            // The dark edge keeps a light line visible over a bright scene.
            UnityEditor.Handles.zTest = UnityEngine.Rendering.CompareFunction.LessEqual;
            UnityEditor.Handles.color = new Color(0f, 0f, 0f, color.a * 0.35f);
            UnityEditor.Handles.DrawLine(a, b, thickness + 2f);
            UnityEditor.Handles.color = color;
            UnityEditor.Handles.DrawLine(a, b, thickness);

            UnityEditor.Handles.zTest = UnityEngine.Rendering.CompareFunction.Greater;
            UnityEditor.Handles.color = new Color(color.r, color.g, color.b, color.a * 0.2f);
            UnityEditor.Handles.DrawLine(a, b, thickness);

            UnityEditor.Handles.matrix = savedMatrix;
            UnityEditor.Handles.zTest = savedZTest;
            UnityEditor.Handles.color = savedColor;
        }

        public static void DrawEyeGlyph(
            Vector3 pos, Quaternion orient, float size, Color color)
        {
            Gizmos.color = color;
            var saved = Gizmos.matrix;
            Gizmos.matrix = Matrix4x4.TRS(pos, orient, Vector3.one);
            // Filled sphere — the most readable marker at typical Scene-view
            // zoom levels. The earlier wire-cube + forward-line combo at 1.5 cm
            // was effectively invisible inside the converging frustum lines.
            Gizmos.DrawSphere(Vector3.zero, size * 0.5f);
            // Forward stub keeps orientation visible.
            Gizmos.DrawLine(Vector3.zero, new Vector3(0, 0, size * 2.0f));
            Gizmos.matrix = saved;
        }

        // -----------------------------------------------------------------
        // Comfort volume (#461)
        //
        // Where content reaches the front / behind comfort cap, drawn as two
        // rectangles either side of the screen plane and joined to it. An
        // APPROXIMATION for authoring: plain similar triangles from the
        // nominal eye separation and the display's nominal viewing distance.
        // It is not the runtime's projection (the runtime owns that) and it
        // ignores the tracked head, perspectiveFactor and window offsets.
        // -----------------------------------------------------------------

        const string kComfortVolumePref = "DisplayXR.Gizmos.ComfortVolume";
        static int s_ShowComfortVolume = -1;

        /// <summary>Draw the comfort volume for EVERY rig (editor preference, OFF by default;
        /// menu DisplayXR > Gizmos > Comfort Volume). A rig that carries a
        /// DisplayXRAutoConvergence draws it regardless - that rig's author opted in -
        /// so projects that do not use auto-convergence see no change in their gizmos.</summary>
        public static bool ShowComfortVolume
        {
            get
            {
                if (s_ShowComfortVolume < 0)
                    s_ShowComfortVolume = UnityEditor.EditorPrefs.GetBool(kComfortVolumePref, false) ? 1 : 0;
                return s_ShowComfortVolume != 0;
            }
            set
            {
                s_ShowComfortVolume = value ? 1 : 0;
                UnityEditor.EditorPrefs.SetBool(kComfortVolumePref, value);
            }
        }

        public static readonly Color ComfortFront = new Color(1f, 0.35f, 0.3f, 0.9f);
        public static readonly Color ComfortBehind = new Color(0.3f, 0.9f, 0.5f, 0.9f);

        /// <summary>Whether to draw the comfort volume for a rig, and with which caps: an
        /// auto-convergence component on the same object supplies its own (after its depth
        /// scale) and always draws; otherwise the defaults, only when the menu toggle is on.</summary>
        public static bool GetComfortCapsDegrees(Component rig, out float frontDeg, out float behindDeg)
        {
            frontDeg = DisplayXRAutoConvergenceMath.DefaultFrontCapDegrees;
            behindDeg = DisplayXRAutoConvergenceMath.DefaultBehindCapDegrees;
            var ac = rig != null ? rig.GetComponent<DisplayXRAutoConvergence>() : null;
            if (ac == null) return ShowComfortVolume;
            frontDeg = ac.frontCapDegrees * ac.depthScale;
            behindDeg = ac.behindCapDegrees * ac.depthScale;
            return true;
        }

        static void DrawLocalRect(Transform rig, float z, float halfW, float halfH, Color color,
                                  out Vector3 bl, out Vector3 br, out Vector3 tr, out Vector3 tl)
        {
            bl = rig.TransformPoint(new Vector3(-halfW, -halfH, z));
            br = rig.TransformPoint(new Vector3(+halfW, -halfH, z));
            tr = rig.TransformPoint(new Vector3(+halfW, +halfH, z));
            tl = rig.TransformPoint(new Vector3(-halfW, +halfH, z));
            DrawThickLine(bl, br, color, FrustumThickness);
            DrawThickLine(br, tr, color, FrustumThickness);
            DrawThickLine(tr, tl, color, FrustumThickness);
            DrawThickLine(tl, bl, color, FrustumThickness);
        }

        static void JoinRects(Color color, Vector3 aBL, Vector3 aBR, Vector3 aTR, Vector3 aTL,
                              Vector3 bBL, Vector3 bBR, Vector3 bTR, Vector3 bTL)
        {
            color.a *= 0.45f;
            DrawThickLine(aBL, bBL, color, FrustumThickness);
            DrawThickLine(aBR, bBR, color, FrustumThickness);
            DrawThickLine(aTR, bTR, color, FrustumThickness);
            DrawThickLine(aTL, bTL, color, FrustumThickness);
        }

        /// <summary>
        /// Camera-centric rig: the screen plane is at 1/invConvergenceDistance; the limits are
        /// where the estimated disparity (<see cref="DisplayXRAutoConvergenceMath.Disparity"/>)
        /// meets the caps (physical angles, converted through <paramref name="viewWidthMeters"/>,
        /// the physical width of the canvas). With a parallel rig (inv = 0) only a front limit exists; a behind
        /// limit past <paramref name="maxDrawDistance"/> is not drawn (everything behind the
        /// screen is inside the cap).
        /// </summary>
        public static void DrawCameraComfortVolume(
            Transform rig, float fovDeg, float aspect, float invConvergence, float ipdFactor,
            float frontCapDeg, float behindCapDeg, DisplayXRDisplayInfo info, float viewWidthMeters,
            float maxDrawDistance)
        {
            if (rig == null) return;
            float tanV = Mathf.Tan(fovDeg * 0.5f * Mathf.Deg2Rad);
            float tanH = tanV * aspect;
            float viewDist = info.isValid ? info.nominalViewerZ : 0f;
            float width = viewWidthMeters > 0f ? viewWidthMeters : (info.isValid ? info.displayWidthMeters : 0f);
            float capF = DisplayXRAutoConvergenceMath.CapFractionFromDegrees(frontCapDeg, viewDist, width);
            float capB = DisplayXRAutoConvergenceMath.CapFractionFromDegrees(behindCapDeg, viewDist, width);
            // Rig units: the eye baseline is a physical distance in WORLD units whatever the
            // rig's scale, so in the rig's own units it is ipd / scale.
            float k = DisplayXRAutoConvergenceMath.DisparityScale(
                DisplayXRAutoConvergenceMath.BaselineInRigUnits(NOMINAL_IPD_METERS, Mathf.Abs(rig.lossyScale.y)), tanH);
            DisplayXRAutoConvergenceMath.ComfortRangeQ(k, ipdFactor, invConvergence, capF, capB,
                                                       out float frontQ, out float behindQ);
            bool haveScreen = invConvergence > 0.001f;
            float zs = haveScreen ? 1f / invConvergence : 0f;
            Vector3 sBL = default, sBR = default, sTR = default, sTL = default;
            if (haveScreen)
            {
                sBL = rig.TransformPoint(new Vector3(-zs * tanH, -zs * tanV, zs));
                sBR = rig.TransformPoint(new Vector3(+zs * tanH, -zs * tanV, zs));
                sTR = rig.TransformPoint(new Vector3(+zs * tanH, +zs * tanV, zs));
                sTL = rig.TransformPoint(new Vector3(-zs * tanH, +zs * tanV, zs));
            }
            if (frontQ > 0f && !float.IsInfinity(frontQ))
            {
                float z = 1f / frontQ;
                DrawLocalRect(rig, z, z * tanH, z * tanV, ComfortFront, out var bl, out var br, out var tr, out var tl);
                if (haveScreen) JoinRects(ComfortFront, sBL, sBR, sTR, sTL, bl, br, tr, tl);
            }
            if (behindQ > 0f && 1f / behindQ <= maxDrawDistance)
            {
                float z = 1f / behindQ;
                DrawLocalRect(rig, z, z * tanH, z * tanV, ComfortBehind, out var bl, out var br, out var tr, out var tl);
                if (haveScreen) JoinRects(ComfortBehind, sBL, sBR, sTR, sTL, bl, br, tr, tl);
            }
        }

        /// <summary>
        /// Display-centric rig: the screen plane is the virtual display (rig-local z = 0, the
        /// viewer on -Z). A cap of p metres of on-glass disparity is reached at the physical
        /// depth V p / (e + p) in front and V p / (e - p) behind (e = eye separation x IPD
        /// factor, V = nominal viewing distance; no behind limit when p >= e), scaled into
        /// the rig by virtual / physical display height.
        /// </summary>
        public static void DrawDisplayComfortVolume(
            Transform rig, float virtualWidth, float virtualHeight, float ipdFactor,
            float frontCapDeg, float behindCapDeg, DisplayXRDisplayInfo info, float physicalHeightMeters)
        {
            if (rig == null) return;
            float e = NOMINAL_IPD_METERS * ipdFactor;
            if (e < 1e-5f || virtualHeight <= 0f) return; // no stereo: nothing to bound
            float viewDist = info.isValid && info.nominalViewerZ > 0f
                ? info.nominalViewerZ : DisplayXRAutoConvergenceMath.FallbackViewingDistanceMeters;
            float physH = physicalHeightMeters > 0f ? physicalHeightMeters
                : (info.isValid && info.displayHeightMeters > 0f ? info.displayHeightMeters : 0.2f);
            float toRig = virtualHeight / physH;
            float pF = Mathf.Tan(Mathf.Min(frontCapDeg, 89f) * Mathf.Deg2Rad) * viewDist;
            float pB = Mathf.Tan(Mathf.Min(behindCapDeg, 89f) * Mathf.Deg2Rad) * viewDist;
            float hw = virtualWidth * 0.5f, hh = virtualHeight * 0.5f;
            Vector3 sBL = rig.TransformPoint(new Vector3(-hw, -hh, 0f));
            Vector3 sBR = rig.TransformPoint(new Vector3(+hw, -hh, 0f));
            Vector3 sTR = rig.TransformPoint(new Vector3(+hw, +hh, 0f));
            Vector3 sTL = rig.TransformPoint(new Vector3(-hw, +hh, 0f));

            float front = viewDist * pF / (e + pF);              // metres in front of the glass
            float sf = (viewDist - front) / viewDist;            // the view cone narrows toward the eye
            DrawLocalRect(rig, -front * toRig, hw * sf, hh * sf, ComfortFront, out var bl, out var br, out var tr, out var tl);
            JoinRects(ComfortFront, sBL, sBR, sTR, sTL, bl, br, tr, tl);

            if (pB < e * 0.98f)
            {
                float behind = viewDist * pB / (e - pB);
                float sb = (viewDist + behind) / viewDist;
                DrawLocalRect(rig, behind * toRig, hw * sb, hh * sb, ComfortBehind, out bl, out br, out tr, out tl);
                JoinRects(ComfortBehind, sBL, sBR, sTR, sTL, bl, br, tr, tl);
            }
        }

        // -----------------------------------------------------------------
        // Eye-glyph colors
        // -----------------------------------------------------------------

        public static readonly Color EyeGlyphLive = new Color(1f, 1f, 0.2f, 1f);
        public static readonly Color EyeGlyphNominal = new Color(0.9f, 0.85f, 0.3f, 0.7f);
    }
}
#endif
