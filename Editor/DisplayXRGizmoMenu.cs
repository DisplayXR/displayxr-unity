// Copyright 2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

using UnityEditor;

namespace DisplayXR.Editor
{
    /// <summary>DisplayXR > Gizmos > Always Show Rig Gizmos: draw every DisplayXRCamera /
    /// DisplayXRDisplay frustum and convergence gizmo in Edit Mode even when the rig is not
    /// selected (editor preference, off by default).</summary>
    static class DisplayXRAlwaysShowGizmosMenu
    {
        const string kMenu = "DisplayXR/Gizmos/Always Show Rig Gizmos";

        [MenuItem(kMenu)]
        static void Toggle()
        {
            DisplayXRGizmoHelpers.AlwaysShowRigGizmos = !DisplayXRGizmoHelpers.AlwaysShowRigGizmos;
            SceneView.RepaintAll();
        }

        [MenuItem(kMenu, validate = true)]
        static bool Validate()
        {
            Menu.SetChecked(kMenu, DisplayXRGizmoHelpers.AlwaysShowRigGizmos);
            return true;
        }
    }

    /// <summary>DisplayXR > Gizmos > Comfort Volume: show the front / behind comfort limits
    /// with EVERY rig's gizmo (editor preference, off by default). A rig that carries a
    /// DisplayXRAutoConvergence shows them regardless.</summary>
    static class DisplayXRComfortVolumeMenu
    {
        const string kMenu = "DisplayXR/Gizmos/Comfort Volume";

        [MenuItem(kMenu)]
        static void Toggle()
        {
            DisplayXRGizmoHelpers.ShowComfortVolume = !DisplayXRGizmoHelpers.ShowComfortVolume;
            SceneView.RepaintAll();
        }

        [MenuItem(kMenu, validate = true)]
        static bool Validate()
        {
            Menu.SetChecked(kMenu, DisplayXRGizmoHelpers.ShowComfortVolume);
            return true;
        }
    }
}
