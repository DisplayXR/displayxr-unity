// Copyright 2024-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#if UNITY_EDITOR_WIN
using System;
using UnityEngine;
using UnityEngine.Rendering;

namespace DisplayXR
{
    /// <summary>
    /// (#507) Editor on D3D12: has Unity's render thread resolve the Game view's mirror target
    /// ahead of the native mirror blit. The blit's own lookup of a new target runs on a thread
    /// that is neither the main nor the render thread, and logs "Back buffer can only be
    /// retrieved on the gfx worker thread!" once for each new target (#515 left one at each Play
    /// start, Game view resize and dock / undock restart). From the render thread the same lookup
    /// logs nothing. The native side uses the prewarmed resource only when its render buffer and
    /// size match the blit's target and Unity still holds it; otherwise it looks the target up as
    /// before. Off with DISPLAYXR_PROV_MIRROR_PREWARM=0.
    /// </summary>
    static class DisplayXRMirrorPrewarm
    {
        // Keep in sync with DXR_EVENT_MIRROR_PREWARM(_DROP) in displayxr_display_provider.cpp.
        const int kPrewarmEvent = 0x44585230;
        const int kDropEvent = 0x44585231;
        // Issued when the Game view's size or render buffer changes or the provider session
        // restarts, and for a few frames after (Unity may swap or resize the target a frame after
        // Screen reports the new size). Nothing in steady state: the blit's own cache (#515)
        // covers that. Each issue is one render-thread lookup.
        const int kFollowFrames = 4;
        // Guard: the render buffer is expected to be a stable identity (#515's cache relies on
        // it). If it changes this often at an unchanged size, stop following it for this Play
        // session (size changes and restarts still issue); the blit then looks targets up itself.
        const int kMaxBufferOnlyChanges = 8;
        const int kBufferChangeWindow = 300; // frames

        static IntPtr s_Func, s_LastRb;
        static int s_LastW, s_LastH, s_Pending, s_Issued;
        static int s_BufWindowStart, s_BufChanges;
        static bool s_IgnoreBuffer;
        // A provider session restart inside one Play session (editor dock <-> undock) drops the
        // prewarmed slot (GfxStop) while the Game view keeps its render buffer and size, so
        // neither trigger above fires: follow the native session serial too.
        static uint s_LastSerial;
        static bool s_HasSerial;

        [RuntimeInitializeOnLoadMethod(RuntimeInitializeLoadType.BeforeSceneLoad)]
        static void Init()
        {
            Application.onBeforeRender -= OnBeforeRender;
            Application.quitting -= OnQuitting;
            s_Func = IntPtr.Zero;
            s_LastRb = IntPtr.Zero;
            s_LastW = s_LastH = 0;
            s_Pending = 0;
            s_Issued = 0;
            s_BufWindowStart = s_BufChanges = 0;
            s_IgnoreBuffer = false;
            if (SystemInfo.graphicsDeviceType != GraphicsDeviceType.Direct3D12) return;
            string env = Environment.GetEnvironmentVariable("DISPLAYXR_PROV_MIRROR_PREWARM");
            if (!string.IsNullOrEmpty(env) && env[0] == '0') return;
            try { s_Func = DisplayXRProviderNative.dxr_prov_get_mirror_prewarm_event_func(); }
            catch (DllNotFoundException) { return; }
            catch (EntryPointNotFoundException) { return; } // an older native plugin
            if (s_Func == IntPtr.Zero) return;
            s_LastSerial = 0;
            s_HasSerial = true;
            try { s_LastSerial = DisplayXRProviderNative.dxr_prov_session_serial(); }
            catch (EntryPointNotFoundException) { s_HasSerial = false; }
            Application.onBeforeRender += OnBeforeRender;
            Application.quitting += OnQuitting; // the editor raises it when Play Mode stops
        }

        static void OnBeforeRender()
        {
            int w = Screen.width, h = Screen.height;
            IntPtr rb = Display.main.colorBuffer.GetNativeRenderBufferPtr();
            bool sizeChanged = w != s_LastW || h != s_LastH;
            bool bufferChanged = rb != s_LastRb;
            if (bufferChanged && !sizeChanged && !s_IgnoreBuffer && s_Issued > 0)
            {
                int f = Time.frameCount;
                if (f - s_BufWindowStart >= kBufferChangeWindow) { s_BufWindowStart = f; s_BufChanges = 0; }
                if (++s_BufChanges > kMaxBufferOnlyChanges)
                {
                    s_IgnoreBuffer = true;
                    Debug.Log("[DisplayXR] Game view mirror: the render buffer keeps changing at the same size; it is no longer followed in this Play session (#507).");
                }
            }
            s_LastRb = rb;
            bool sessionRestarted = false;
            if (s_HasSerial)
            {
                uint serial = DisplayXRProviderNative.dxr_prov_session_serial();
                sessionRestarted = serial != s_LastSerial;
                s_LastSerial = serial;
            }
            if (sizeChanged || sessionRestarted || (bufferChanged && !s_IgnoreBuffer))
            {
                s_LastW = w;
                s_LastH = h;
                s_Pending = kFollowFrames + 1;
            }
            if (s_Pending <= 0) return;
            s_Pending--;
            if (rb == IntPtr.Zero) return;
            Issue(kPrewarmEvent, rb);
            s_Issued++;
        }

        // GL has no IssuePluginEventAndData: go through a command buffer, run right away (it is
        // queued to the render thread in order with the frame's other work).
        static CommandBuffer s_Cmd;

        static void Issue(int eventId, IntPtr data)
        {
            if (s_Cmd == null) s_Cmd = new CommandBuffer { name = "DisplayXR mirror prewarm" };
            s_Cmd.Clear();
            s_Cmd.IssuePluginEventAndData(s_Func, eventId, data);
            Graphics.ExecuteCommandBuffer(s_Cmd);
        }

        static void OnQuitting()
        {
            Application.onBeforeRender -= OnBeforeRender;
            Application.quitting -= OnQuitting;
            if (s_Func != IntPtr.Zero) Issue(kDropEvent, IntPtr.Zero);
            s_Func = IntPtr.Zero;
        }
    }
}
#endif
