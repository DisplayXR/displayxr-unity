// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

using System.Runtime.InteropServices;

namespace DisplayXR
{
    /// <summary>
    /// Stereo rig tunable parameters passed to the native plugin.
    /// These modify how xrLocateViews output is transformed before Kooima projection.
    /// </summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct DisplayXRTunables
    {
        /// <summary>
        /// Scales inter-eye distance. 1.0 = natural, &lt;1 = reduced stereo, &gt;1 = exaggerated.
        /// </summary>
        public float ipdFactor;

        /// <summary>
        /// Scales eye X/Y offset from display center. 1.0 = natural parallax.
        /// </summary>
        public float parallaxFactor;

        /// <summary>
        /// Scales eye Z only (depth intensity without changing baseline). 1.0 = natural.
        /// </summary>
        public float perspectiveFactor;

        /// <summary>
        /// Virtual display height in meters. 0 = use physical display height.
        /// </summary>
        public float virtualDisplayHeight;

        /// <summary>
        /// Inverse convergence distance (1/meters). 0 = infinity (parallel projection).
        /// Higher values = screen plane closer to camera. Used by camera-centric mode.
        /// </summary>
        public float invConvergenceDistance;

        /// <summary>
        /// Override FOV in radians. 0 = compute from display geometry.
        /// Used by camera-centric mode.
        /// </summary>
        public float fovOverride;

        /// <summary>
        /// Near clip plane distance in meters. Inherited from Camera.nearClipPlane.
        /// </summary>
        public float nearZ;

        /// <summary>
        /// Far clip plane distance in meters. Inherited from Camera.farClipPlane.
        /// </summary>
        public float farZ;

        /// <summary>
        /// Whether to use camera-centric mode parameters (convergenceDistance, fovOverride).
        /// </summary>
        [MarshalAs(UnmanagedType.U1)]
        public bool cameraCentricMode;

        /// <summary>
        /// Foreground-only render: override per-view far plane with each view's distance
        /// to the display plane. In display-centric mode the per-view far becomes
        /// |eye_scaled.z| (each view's eye-Z, after virtual-display scaling). In
        /// camera-centric mode the per-view far becomes 1/invConvergenceDistance
        /// (the convergence-plane distance). Geometry past the display plane
        /// is clipped on each view's projection independently — N-view safe.
        /// Camera.farClipPlane (this struct's farZ) is ignored when this flag is set.
        /// </summary>
        [MarshalAs(UnmanagedType.U1)]
        public bool clipAtDisplayPlane;

        /// <summary>
        /// Camera-centric mode only (#496): grow the eye separation with the convergence
        /// distance (see <see cref="DisplayXRCamera.scaleDepthWithConvergence"/>). Sent to the
        /// provider separately from the other tunables (dxr_prov_set_camera_depth_scaling).
        /// </summary>
        [MarshalAs(UnmanagedType.U1)]
        public bool scaleDepthWithConvergence;

        /// <summary>Returns default tunables with all factors at 1.0 (natural).</summary>
        public static DisplayXRTunables Default => new DisplayXRTunables
        {
            ipdFactor = 1.0f,
            parallaxFactor = 1.0f,
            perspectiveFactor = 1.0f,
            virtualDisplayHeight = 0.0f,
            invConvergenceDistance = 0.0f,
            fovOverride = 0.0f,
            nearZ = 0.3f,
            farZ = 1000.0f,
            cameraCentricMode = false,
            clipAtDisplayPlane = false,
            scaleDepthWithConvergence = false,
        };
    }
}
