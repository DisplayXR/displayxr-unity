// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

using UnityEditor;
using UnityEngine;
using DisplayXR;

namespace DisplayXR.Editor
{
    [CustomEditor(typeof(DisplayXRCamera))]
    public class DisplayXRCameraEditor : UnityEditor.Editor
    {
        private SerializedProperty m_IpdFactor;
        private SerializedProperty m_ParallaxFactor;
        private SerializedProperty m_InvConvergenceDistance;
        private SerializedProperty m_ScaleDepthWithConvergence;
        private SerializedProperty m_AuthoredFov;
        private SerializedProperty m_ForegroundOnlyClip;
        private SerializedProperty m_PostProcessAntiAliasing;
        private SerializedProperty m_LogEyeTracking;

        void OnEnable()
        {
            if (target == null) return;
            m_IpdFactor = serializedObject.FindProperty("ipdFactor");
            m_ParallaxFactor = serializedObject.FindProperty("parallaxFactor");
            m_InvConvergenceDistance = serializedObject.FindProperty("invConvergenceDistance");
            m_ScaleDepthWithConvergence = serializedObject.FindProperty("scaleDepthWithConvergence");
            m_AuthoredFov = serializedObject.FindProperty("m_AuthoredFov");
            m_ForegroundOnlyClip = serializedObject.FindProperty("foregroundOnlyClip");
            m_PostProcessAntiAliasing = serializedObject.FindProperty("postProcessAntiAliasing");
            m_LogEyeTracking = serializedObject.FindProperty("logEyeTracking");
        }

        public override void OnInspectorGUI()
        {
            serializedObject.Update();

            EditorGUILayout.HelpBox(
                "Camera-Centric mode: the camera's transform is the viewer pose and its " +
                "vertical FOV is the rendering FOV. Inverse convergence distance controls " +
                "the screen plane depth. Best for first-person and free-camera setups.",
                MessageType.Info);

            DrawDisplayInfoBox();

            EditorGUILayout.Space();
            EditorGUILayout.LabelField("Stereo Tunables", EditorStyles.boldLabel);

            EditorGUILayout.PropertyField(m_IpdFactor,
                new GUIContent("IPD Factor", "Scales inter-eye distance. 1.0 = natural."));
            EditorGUILayout.PropertyField(m_ParallaxFactor,
                new GUIContent("Parallax Factor", "Scales eye offset from viewing center."));

            EditorGUILayout.Space();
            EditorGUILayout.LabelField("Convergence", EditorStyles.boldLabel);

            EditorGUILayout.PropertyField(m_InvConvergenceDistance,
                new GUIContent("Inv. Convergence Distance",
                    "1/meters. 0 = infinity (parallel projection). Higher = screen closer."));

            // The same value as a distance (#461): what an author thinks in. Edits the SAME
            // serialized field (1/m) - nothing new is stored. "infinity" (or an empty
            // field) = 0 = parallel; distances below the slider's range clamp to its top.
            float invd = m_InvConvergenceDistance.floatValue;
            EditorGUI.BeginChangeCheck();
            string typed = EditorGUILayout.DelayedTextField(
                new GUIContent("Convergence Distance (m)",
                    "Distance from the camera to the zero-parallax (screen) plane, in metres. " +
                    "Type a number, or \"infinity\" for parallel projection. Stored as the " +
                    "inverse distance above."),
                DisplayXRAutoConvergenceMath.FormatDistance(invd));
            if (EditorGUI.EndChangeCheck() &&
                DisplayXRAutoConvergenceMath.TryParseDistance(typed, out float newInv, 10f))
            {
                m_InvConvergenceDistance.floatValue = newInv;
            }

            EditorGUILayout.PropertyField(m_ScaleDepthWithConvergence,
                new GUIContent("Scale Depth With Convergence",
                    "Grow the eye separation with the convergence distance, so depth looks the " +
                    "same at any convergence distance, matching the physical display. " +
                    "Off: the eyes keep their physical ~63 mm spacing and depth fades as the " +
                    "convergence plane moves away. No effect at infinite convergence. With it on, " +
                    "a far convergence looks down slightly, at the true viewing angle. (#496)"));

            var autoConv = ((DisplayXRCamera)target).GetComponent<DisplayXRAutoConvergence>();
            if (autoConv != null && autoConv.isActiveAndEnabled)
            {
                EditorGUILayout.HelpBox(
                    Application.isPlaying
                        ? "Driven by DisplayXR Auto Convergence while it is enabled (authored value: " +
                          DisplayXRAutoConvergenceMath.FormatDistance(autoConv.AuthoredInvConvergenceDistance) +
                          " m). Edits here become the new authored value."
                        : "DisplayXR Auto Convergence drives this in Play Mode; the value here is the " +
                          "starting point and what is restored when it is disabled.",
                    MessageType.None);
            }

            EditorGUILayout.Space();
            EditorGUILayout.LabelField("Field of View", EditorStyles.boldLabel);
            using (new EditorGUI.DisabledScope(true))
            {
                float f = m_AuthoredFov.floatValue;
                EditorGUILayout.FloatField(
                    new GUIContent("Authored FOV (serialized)",
                        "The FOV this rig projects with, captured from the Camera in edit mode " +
                        "and serialized so it survives scene loads during a live session (#274). " +
                        "Edit the Camera's Field of View to change it. 0 = not captured yet — " +
                        "save the scene once."),
                    f);
            }
            if (m_AuthoredFov.floatValue < 1.0f)
                EditorGUILayout.HelpBox("Authored FOV not captured yet. Save the scene once so the rig " +
                    "seeds from a serialized value instead of the XR-overwritten Camera FOV (#274).",
                    MessageType.Info);

            EditorGUILayout.Space();
            EditorGUILayout.LabelField("Rendering", EditorStyles.boldLabel);
            EditorGUILayout.PropertyField(m_ForegroundOnlyClip,
                new GUIContent("Foreground Only Clip",
                    "For transparent overlays: clip each view at the convergence plane, so only " +
                    "what is in front of the screen is drawn. No effect at infinite convergence. " +
                    "Built-in pipeline and URP only; on URP it also needs the clip pass " +
                    "(DisplayXR > Setup URP Foreground Clip)."));
            EditorGUILayout.PropertyField(m_PostProcessAntiAliasing,
                new GUIContent("Post-Process AA (FXAA)",
                    "Unity drops MSAA on the XR eye RT, so silhouettes alias. " +
                    "FXAA restores soft edges post-resolve. Disable if not needed."));

            EditorGUILayout.Space();
            EditorGUILayout.PropertyField(m_LogEyeTracking);

            // Reset button
            EditorGUILayout.Space();
            if (GUILayout.Button("Reset to Defaults"))
            {
                m_IpdFactor.floatValue = 1.0f;
                m_ParallaxFactor.floatValue = 1.0f;
                m_InvConvergenceDistance.floatValue = 0f;
                m_ScaleDepthWithConvergence.boolValue = true;
            }

            // Runtime info (from the display provider)
            if (Application.isPlaying &&
                DisplayXREditorStatus.TryGetEyeTracking(out bool tracked, out Vector3 leftEye,
                                                        out Vector3 rightEye, out bool hasPositions))
            {
                EditorGUILayout.Space();
                EditorGUILayout.LabelField("Runtime Status", EditorStyles.boldLabel);
                EditorGUILayout.LabelField("Eye Tracked", tracked ? "Yes" : "No");
                if (hasPositions)
                {
                    EditorGUILayout.Vector3Field("Left Eye", leftEye);
                    EditorGUILayout.Vector3Field("Right Eye", rightEye);
                }
            }

            serializedObject.ApplyModifiedProperties();
        }

        // ------------------------------------------------------------------------------
        // Scene view convergence handle
        // ------------------------------------------------------------------------------

        // Same ceiling as the inv. convergence slider ([Range(0, 10)]) -> nearest plane 0.1.
        const float MAX_INVERSE = 10f;
        const float MIN_DISTANCE = 1f / MAX_INVERSE;

        static readonly Color s_HandleColor = new Color(1f, 0.6f, 0.2f, 1f);         // gizmo orange
        static readonly Color s_ParallelHandleColor = new Color(0.7f, 0.4f, 1f, 1f); // gizmo purple

        /// <summary>
        /// Drag handle on the convergence (zero-parallax) plane: slide it along the camera's
        /// forward axis in the Scene view to set the convergence distance. Writes the same
        /// serialized <c>invConvergenceDistance</c> as the inspector, with undo. Distances are
        /// in the rig's local units, like the gizmo, so a scaled rig behaves the same.
        /// </summary>
        void OnSceneGUI()
        {
            var rig = target as DisplayXRCamera;
            if (rig == null) return;

            Transform t = rig.transform;
            float inv = rig.invConvergenceDistance;
            bool parallel = inv < DisplayXRGizmoHelpers.PARALLEL_INV_THRESHOLD;
            float localDist = parallel ? DisplayXRGizmoHelpers.PARALLEL_PREVIEW_DISTANCE : 1f / inv;

            Vector3 planeCenter = t.TransformPoint(new Vector3(0f, 0f, localDist));
            float handleSize = HandleUtility.GetHandleSize(planeCenter);

            using (new Handles.DrawingScope(parallel ? s_ParallelHandleColor : s_HandleColor))
            {
                EditorGUI.BeginChangeCheck();
                Vector3 moved = Handles.Slider(planeCenter, t.forward, handleSize,
                    Handles.ArrowHandleCap, -1f);
                if (EditorGUI.EndChangeCheck())
                {
                    // Never let a drag through (or behind) the camera flip the rig to
                    // parallel: clamp to the nearest plane the slider allows instead.
                    float d = Mathf.Max(t.InverseTransformPoint(moved).z, MIN_DISTANCE);
                    Undo.RecordObject(rig, "Change Convergence Distance");
                    rig.invConvergenceDistance =
                        DisplayXRAutoConvergenceMath.InverseFromDistance(d, MAX_INVERSE);
                    PrefabUtility.RecordPrefabInstancePropertyModifications(rig);
                }
            }
        }

        private void DrawDisplayInfoBox()
        {
            if (!DisplayXREditorStatus.TryGetDisplayInfo(out var info, out var source))
            {
                EditorGUILayout.HelpBox(
                    "Display info not available. It appears while a DisplayXR session is " +
                    "running: enable DisplayXR Display in XR Plug-in Management and enter " +
                    "Play Mode.",
                    MessageType.Info);
                return;
            }

            EditorGUILayout.BeginVertical(EditorStyles.helpBox);
            EditorGUILayout.LabelField(
                "Connected Display (" + DisplayXREditorStatus.SourceLabel(source) + ")",
                EditorStyles.boldLabel);
            EditorGUILayout.LabelField("Resolution", $"{info.displayPixelWidth} x {info.displayPixelHeight}");
            EditorGUILayout.LabelField("Physical Size",
                $"{info.displayWidthMeters * 100:F1} x {info.displayHeightMeters * 100:F1} cm");
            EditorGUILayout.LabelField("Nominal Viewer",
                $"({info.nominalViewerX * 1000:F0}, {info.nominalViewerY * 1000:F0}, {info.nominalViewerZ * 1000:F0}) mm");
            EditorGUILayout.EndVertical();
        }
    }
}
