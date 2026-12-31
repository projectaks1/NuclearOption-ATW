using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.InteropServices;
using UnityEngine;
using UnityEngine.Experimental.Rendering;
using UnityEngine.Rendering;
using UnityEngine.Rendering.RenderGraphModule;
using UnityEngine.Rendering.Universal;

namespace NuclearOptionWarpBridge
{
    // v0.10.0 Phase 2: Resolves the native render-thread frame-ID handshake callback exported by
    // reflex2warp.addon64 (or Phase 3 NoAtwNative.dll) so Unity's render thread deterministically hands
    // exact Time.frameCount to the warper right before Present — zero DLSS, zero Streamline, zero Reflex markers.
    internal static class NativeRenderEventBridge
    {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = false)]
        private static extern IntPtr GetModuleHandleW(string lpModuleName);

        [DllImport("kernel32.dll", CharSet = CharSet.Ansi, ExactSpelling = true, SetLastError = false)]
        private static extern IntPtr GetProcAddress(IntPtr hModule, string lpProcName);

        private static IntPtr _cachedFn = IntPtr.Zero;
        private static int _lastProbeFrame = -1000;
        private static bool _logged;

        public static IntPtr GetCallback(Action<string> logInfo = null)
        {
            if (_cachedFn != IntPtr.Zero) return _cachedFn;
            int now = Time.frameCount;
            if (now - _lastProbeFrame < 60) return IntPtr.Zero;
            _lastProbeFrame = now;
            try
            {
                IntPtr mod = GetModuleHandleW("NoAtwNative.dll");
                string modName = "NoAtwNative.dll";
                if (mod == IntPtr.Zero)
                {
                    mod = GetModuleHandleW("reflex2warp.addon64");
                    modName = "reflex2warp.addon64";
                }
                if (mod != IntPtr.Zero)
                {
                    IntPtr fn = GetProcAddress(mod, "NoAtwRenderEvent");
                    if (fn != IntPtr.Zero)
                    {
                        _cachedFn = fn;
                        if (!_logged)
                        {
                            _logged = true;
                            logInfo?.Invoke($"v0.10.2 Deterministic render-thread frame handshake bound: {modName}!NoAtwRenderEvent=0x{fn.ToInt64():X}");
                        }
                    }
                }
            }
            catch { }
            return _cachedFn;
        }
    }

    // Captures the URP final color target right at RenderPassEvent.AfterRendering (600),
    // before Screen Space - Overlay Canvas UI (minimap, flares, capacitor, chat, etc.) draws.
    internal sealed class HudlessCapturePass : ScriptableRenderPass, IDisposable
    {
        private sealed class PassData
        {
            public TextureHandle Color;
            public RenderTexture Target;
            public bool FlipY;
            public IntPtr RenderEventFn;
            public uint FrameIndex;
        }

        private struct RetiredRt
        {
            public RenderTexture Rt;
            public int ReleaseAfterFrame;
        }

        private const int RingCount = 4;
        private readonly RenderTexture[] _rts = new RenderTexture[RingCount];
        private readonly ulong[] _nativePtrs = new ulong[RingCount];
        private readonly List<RetiredRt> _retireQueue = new List<RetiredRt>(8);
        private readonly Action<string> _logInfo;
        private string _lastLoggedCam;

        public ulong NativePtr { get; private set; }
        public uint LastCapturedFrame { get; private set; }
        public bool FlipY { get; set; } = true;
        public int Width => _rts[0] != null ? _rts[0].width : 0;
        public int Height => _rts[0] != null ? _rts[0].height : 0;

        public ulong GetPtrForFrame(uint frame)
        {
            int slot = (int)(frame % RingCount);
            return _nativePtrs[slot];
        }
#if EVAL_HARNESS
        public RenderTexture GetRtForFrame(uint frame) => _rts[(int)(frame % RingCount)];
#endif

        public HudlessCapturePass(Action<string> logInfo = null, bool warpFlightHud = true, bool splitAircraftHud = false)
        {
            _logInfo = logInfo;
            SetWarpFlightHud(warpFlightHud, splitAircraftHud);
        }

        // V7.1 / V8.1: HUDUnifiedGlowPass composites Layer 9 (World Markers) at RenderPassEvent.AfterRendering (1000).
        //  - warpFlightHud=true, splitAircraftHud=true  -> capture at 1003 (AfterRendering+3): strictly AFTER
        //    PostWorldHudCapturePass (1001) & AircraftHudCompositePass (1002), strictly BEFORE HmdVisorCompositePass (1004)
        //    & Canvas UI, so Layer 4 static UI gets ONLY Visor HMD + Canvas UI while Layer 2 gets Aircraft Nose HUD!
        //  - warpFlightHud=true, splitAircraftHud=false -> capture at 1001 (AfterRendering+1).
        //  - warpFlightHud=false                        -> capture at 999 (AfterRendering-1).
        public void SetWarpFlightHud(bool warpFlightHud, bool splitAircraftHud = false)
        {
            int offset = !warpFlightHud ? -1 : (splitAircraftHud ? 3 : 1);
            renderPassEvent = (RenderPassEvent)((int)RenderPassEvent.AfterRendering + offset);
        }

        public void EnsureTarget(int width, int height)
        {
            DrainRetired(forceAll: false);
            if (width <= 0 || height <= 0)
                return;

            bool allMatch = true;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] == null || !_rts[i].IsCreated() || _rts[i].width != width || _rts[i].height != height)
                {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch)
                return;

            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _retireQueue.Add(new RetiredRt { Rt = _rts[i], ReleaseAfterFrame = Time.frameCount + 8 });
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }

            RenderTextureDescriptor desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R8G8B8A8_SRGB, 0)
            {
                msaaSamples = 1,
                useMipMap = false,
                autoGenerateMips = false,
                sRGB = true,
                enableRandomWrite = false
            };

            for (int i = 0; i < RingCount; i++)
            {
                RenderTexture rt = new RenderTexture(desc)
                {
                    name = $"NoWarpHudlessRT_{i}",
                    hideFlags = HideFlags.HideAndDontSave,
                    filterMode = FilterMode.Point,
                    wrapMode = TextureWrapMode.Clamp
                };
                rt.Create();
                _rts[i] = rt;
                _nativePtrs[i] = unchecked((ulong)rt.GetNativeTexturePtr().ToInt64());
            }
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            uint curFrame = unchecked((uint)Time.frameCount);
            int slot = (int)(curFrame % RingCount);
            RenderTexture targetRt = _rts[slot];
            if (targetRt == null || !targetRt.IsCreated())
                return;

            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalResourceData resData = frameData.Get<UniversalResourceData>();
            if (camData == null || resData == null)
                return;
            if (!camData.resolveFinalTarget)
                return;
            TextureHandle srcTex = resData.activeColorTexture.IsValid() ? resData.activeColorTexture : resData.cameraColor;
            if (!srcTex.IsValid())
                return;

            using (IUnsafeRenderGraphBuilder builder = renderGraph.AddUnsafePass<PassData>("NoWarpHudlessCapture", out PassData data))
            {
                data.Color = srcTex;
                data.Target = targetRt;
                data.FlipY = FlipY;
                data.RenderEventFn = NativeRenderEventBridge.GetCallback(_logInfo);
                data.FrameIndex = curFrame;
                builder.UseTexture(data.Color, AccessFlags.Read);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (PassData d, UnsafeGraphContext ctx) =>
                {
                    if (d.Target == null || !d.Target.IsCreated())
                        return;
                    CommandBuffer cmd = CommandBufferHelpers.GetNativeCommandBuffer(ctx.cmd);
                    RTHandle src = d.Color;
                    if (d.FlipY)
                        cmd.Blit(src.nameID, new RenderTargetIdentifier(d.Target), new Vector2(1f, -1f), new Vector2(0f, 1f));
                    else
                        cmd.Blit(src.nameID, new RenderTargetIdentifier(d.Target));
                    if (d.RenderEventFn != IntPtr.Zero && d.FrameIndex > 0)
                        cmd.IssuePluginEventAndData(d.RenderEventFn, unchecked((int)d.FrameIndex), IntPtr.Zero);
                });
            }

            LastCapturedFrame = curFrame;
            ulong ptr = unchecked((ulong)targetRt.GetNativeTexturePtr().ToInt64());
            _nativePtrs[slot] = ptr;
            NativePtr = ptr;
            string camName = camData.camera != null ? camData.camera.name : "null";
            if (_lastLoggedCam != camName)
            {
                _lastLoggedCam = camName;
                _logInfo?.Invoke($"HudlessCapturePass active ({RingCount}x ring): cam={camName} final={camData.resolveFinalTarget} rt={targetRt.width}x{targetRt.height} ptr=0x{ptr:X} flipY={FlipY} frame={LastCapturedFrame}");
            }
        }

        private void DrainRetired(bool forceAll)
        {
            int now = Time.frameCount;
            for (int i = _retireQueue.Count - 1; i >= 0; i--)
            {
                if (forceAll || now >= _retireQueue[i].ReleaseAfterFrame)
                {
                    RenderTexture old = _retireQueue[i].Rt;
                    _retireQueue.RemoveAt(i);
                    if (old != null)
                    {
                        old.Release();
                        UnityEngine.Object.Destroy(old);
                    }
                }
            }
        }

        public void Dispose()
        {
            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _rts[i].Release();
                    UnityEngine.Object.Destroy(_rts[i]);
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }
            DrainRetired(forceAll: true);
        }
    }

    // v0.10.2: Stock URP CopyDepth helper so CockpitMaskCapturePass and WorldDepthCapturePass
    // resolve MSAA2x/4x/8x (and 1x) reversed-Z depth buffers cleanly into 1x R32_SFloat targets
    // on D3D12/D3D11/Vulkan without relying on NuclearOptionDLSS forcing MSAA off.
    internal static class UrpDepthCopyHelper
    {
        private static bool _reflectInit;
        private static FieldInfo _urCopyDepthPassField;
        private static FieldInfo _cdpMaterialField;

        internal static readonly GlobalKeyword KwDepthMsaa2 = GlobalKeyword.Create("_DEPTH_MSAA_2");
        internal static readonly GlobalKeyword KwDepthMsaa4 = GlobalKeyword.Create("_DEPTH_MSAA_4");
        internal static readonly GlobalKeyword KwDepthMsaa8 = GlobalKeyword.Create("_DEPTH_MSAA_8");
        internal static readonly GlobalKeyword KwOutputDepth = GlobalKeyword.Create("_OUTPUT_DEPTH");
        internal static readonly int CameraDepthAttachmentId = Shader.PropertyToID("_CameraDepthAttachment");
        internal static readonly int ZWriteId = Shader.PropertyToID("_ZWrite");

        private static void EnsureReflection()
        {
            if (_reflectInit) return;
            _reflectInit = true;
            try
            {
                const BindingFlags Any = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;
                _urCopyDepthPassField = typeof(UniversalRenderer).GetField("m_CopyDepthPass", Any);
                if (_urCopyDepthPassField != null)
                    _cdpMaterialField = _urCopyDepthPassField.FieldType.GetField("m_CopyDepthMaterial", Any);
            }
            catch { }
        }

        internal static Shader TryGetCopyDepthShader(ScriptableRenderer renderer)
        {
            EnsureReflection();
            try
            {
                if (renderer != null && _urCopyDepthPassField != null && _cdpMaterialField != null)
                {
                    object pass = _urCopyDepthPassField.GetValue(renderer);
                    if (pass != null)
                    {
                        Material mat = _cdpMaterialField.GetValue(pass) as Material;
                        if (mat != null && mat.shader != null)
                            return mat.shader;
                    }
                }
            }
            catch { }
            return Shader.Find("Hidden/Universal Render Pipeline/CopyDepth");
        }

        internal static Material EnsureMaterial(ref Material mat, ScriptableRenderer renderer, string name)
        {
            if (mat != null && mat.shader != null)
                return mat;
            Shader shader = TryGetCopyDepthShader(renderer);
            if (shader == null)
                return null;
            if (mat != null)
                UnityEngine.Object.Destroy(mat);
            mat = new Material(shader)
            {
                name = name,
                hideFlags = HideFlags.HideAndDontSave
            };
            return mat;
        }

        internal static RenderTexture EnsureResolveRt(ref RenderTexture rt, int width, int height, string name)
        {
            if (width <= 0 || height <= 0)
                return null;
            if (rt != null && rt.IsCreated() && rt.width == width && rt.height == height)
                return rt;
            if (rt != null)
            {
                rt.Release();
                UnityEngine.Object.Destroy(rt);
                rt = null;
            }
            var desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R32_SFloat, 0)
            {
                msaaSamples = 1,
                useMipMap = false,
                autoGenerateMips = false,
                sRGB = false,
                enableRandomWrite = false
            };
            rt = new RenderTexture(desc)
            {
                name = name,
                hideFlags = HideFlags.HideAndDontSave,
                filterMode = FilterMode.Point,
                wrapMode = TextureWrapMode.Clamp
            };
            rt.Create();
            return rt;
        }

        internal static void BlitDepthToR32(
            CommandBuffer cmd,
            RTHandle src,
            RenderTexture resolveRt,
            RenderTexture target,
            Material copyDepthMat,
            int descMsaaSamples,
            bool flipY,
            int viewW,
            int viewH)
        {
            if (src == null || target == null || !target.IsCreated())
                return;

            int rw = src.rt != null ? src.rt.width : 0;
            int rh = src.rt != null ? src.rt.height : 0;
            float sx = (rw > 0 && viewW > 0 && viewW < rw) ? ((float)viewW / (float)rw) : 1f;
            float sy = (rh > 0 && viewH > 0 && viewH < rh) ? ((float)viewH / (float)rh) : 1f;

            int samples = 1;
            if (SystemInfo.supportsMultisampledTextures != 0)
            {
                if (src.rt != null && src.rt.antiAliasing > 1)
                    samples = src.rt.antiAliasing;
                else if (descMsaaSamples > 1)
                    samples = descMsaaSamples;
            }

            if (samples > 1 && copyDepthMat != null)
            {
                // URP's CopyDepth shader uses LOAD_TEXTURE2D_X_MSAA with integer positionCS.xy when
                // _DEPTH_MSAA_2/4/8 is active (ignoring _BlitScaleBias), so resolve 1:1 into a 1x R32F
                // scratch RT first and then run the exact same cmd.Blit Y-flip + viewport crop as 1x.
                RenderTexture resolvedTarget = (resolveRt != null && resolveRt.IsCreated()) ? resolveRt : target;
                cmd.SetKeyword(in KwDepthMsaa2, samples == 2);
                cmd.SetKeyword(in KwDepthMsaa4, samples == 4);
                cmd.SetKeyword(in KwDepthMsaa8, samples == 8);
                cmd.SetKeyword(in KwOutputDepth, false);
                copyDepthMat.SetTexture(CameraDepthAttachmentId, src);
                copyDepthMat.SetFloat(ZWriteId, 0f);
                cmd.SetRenderTarget(new RenderTargetIdentifier(resolvedTarget));
                cmd.SetViewport(new Rect(0f, 0f, resolvedTarget.width, resolvedTarget.height));
                Blitter.BlitTexture(cmd, src, new Vector4(1f, 1f, 0f, 0f), copyDepthMat, 0);

                if (resolvedTarget != target)
                {
                    if (flipY)
                        cmd.Blit(resolvedTarget, new RenderTargetIdentifier(target), new Vector2(sx, -sy), new Vector2(0f, sy));
                    else
                        cmd.Blit(resolvedTarget, new RenderTargetIdentifier(target), new Vector2(sx, sy), Vector2.zero);
                }
            }
            else
            {
                if (flipY)
                    cmd.Blit(src.nameID, new RenderTargetIdentifier(target), new Vector2(sx, -sy), new Vector2(0f, sy));
                else
                    cmd.Blit(src.nameID, new RenderTargetIdentifier(target), new Vector2(sx, sy), Vector2.zero);
            }
        }
    }

    // V7: Captures cockpitCamRender's native depth buffer right after opaque cockpit meshes draw.
    // Because Nuclear Option draws the cockpit on a dedicated overlay camera (cockpitCamRender) that clears
    // depth to 0.0 (reversed-Z), any pixel with depth > 0 in this R32_SFloat copy is a pixel-exact cockpit pixel.
    internal sealed class CockpitMaskCapturePass : ScriptableRenderPass, IDisposable
    {
        private sealed class PassData
        {
            public TextureHandle Depth;
            public RenderTexture ResolveRt;
            public RenderTexture Target;
            public Material CopyDepthMat;
            public int MsaaSamples;
            public bool FlipY;
            public int ViewW;
            public int ViewH;
        }

        private struct RetiredRt
        {
            public RenderTexture Rt;
            public int ReleaseAfterFrame;
        }

        private const int RingCount = 4;
        private readonly RenderTexture[] _rts = new RenderTexture[RingCount];
        private readonly ulong[] _nativePtrs = new ulong[RingCount];
        private readonly List<RetiredRt> _retireQueue = new List<RetiredRt>(8);
        private readonly Action<string> _logInfo;
        private Material _copyDepthMat;
        private RenderTexture _resolveRt;
        private string _lastLoggedCam;

        public ulong NativePtr { get; private set; }
        public uint LastCapturedFrame { get; private set; }
        public bool FlipY { get; set; } = true;

        public ulong GetPtrForFrame(uint frame)
        {
            int slot = (int)(frame % RingCount);
            return _nativePtrs[slot];
        }
#if EVAL_HARNESS
        public RenderTexture GetRtForFrame(uint frame) => _rts[(int)(frame % RingCount)];
#endif

        public CockpitMaskCapturePass(Action<string> logInfo = null)
        {
            _logInfo = logInfo;
            // V8.2: AfterRenderingTransparents (500) matches NuclearDLSS::afterPass (501), so alpha-cutout
            // and transparent cockpit/canopy meshes that write depth are captured alongside opaques.
            renderPassEvent = RenderPassEvent.AfterRenderingTransparents;
        }

        public void EnsureTarget(int width, int height)
        {
            DrainRetired(forceAll: false);
            if (width <= 0 || height <= 0)
                return;

            bool allMatch = true;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] == null || !_rts[i].IsCreated() || _rts[i].width != width || _rts[i].height != height)
                {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch)
                return;

            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _retireQueue.Add(new RetiredRt { Rt = _rts[i], ReleaseAfterFrame = Time.frameCount + 8 });
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }

            RenderTextureDescriptor desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R32_SFloat, 0)
            {
                msaaSamples = 1,
                useMipMap = false,
                autoGenerateMips = false,
                sRGB = false,
                enableRandomWrite = false
            };

            for (int i = 0; i < RingCount; i++)
            {
                RenderTexture rt = new RenderTexture(desc)
                {
                    name = $"NoWarpCockpitMaskRT_{i}",
                    hideFlags = HideFlags.HideAndDontSave,
                    filterMode = FilterMode.Point,
                    wrapMode = TextureWrapMode.Clamp
                };
                rt.Create();
                _rts[i] = rt;
                _nativePtrs[i] = unchecked((ulong)rt.GetNativeTexturePtr().ToInt64());
            }
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            uint curFrame = unchecked((uint)Time.frameCount);
            int slot = (int)(curFrame % RingCount);
            RenderTexture targetRt = _rts[slot];
            if (targetRt == null || !targetRt.IsCreated())
                return;

            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalResourceData resData = frameData.Get<UniversalResourceData>();
            if (camData == null || resData == null)
                return;

            TextureHandle srcDepth = resData.activeDepthTexture.IsValid() ? resData.activeDepthTexture : resData.cameraDepth;
            if (!srcDepth.IsValid())
                return;

            var srcDesc = renderGraph.GetTextureDesc(srcDepth);
            int viewW = camData.cameraTargetDescriptor.width;
            int viewH = camData.cameraTargetDescriptor.height;
            int msaaSamples = (int)srcDesc.msaaSamples;
            Material copyMat = msaaSamples > 1
                ? UrpDepthCopyHelper.EnsureMaterial(ref _copyDepthMat, camData.renderer, "NoWarpCockpitCopyDepth")
                : null;
            RenderTexture resolveRt = (msaaSamples > 1 && copyMat != null)
                ? UrpDepthCopyHelper.EnsureResolveRt(ref _resolveRt, srcDesc.width, srcDesc.height, "NoWarpCockpitDepthResolveRT")
                : null;

            using (IUnsafeRenderGraphBuilder builder = renderGraph.AddUnsafePass<PassData>("NoWarpCockpitMaskCapture", out PassData data))
            {
                data.Depth = srcDepth;
                data.ResolveRt = resolveRt;
                data.Target = targetRt;
                data.CopyDepthMat = copyMat;
                data.MsaaSamples = msaaSamples;
                data.FlipY = FlipY;
                data.ViewW = viewW;
                data.ViewH = viewH;
                builder.UseTexture(data.Depth, AccessFlags.Read);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (PassData d, UnsafeGraphContext ctx) =>
                {
                    CommandBuffer cmd = CommandBufferHelpers.GetNativeCommandBuffer(ctx.cmd);
                    UrpDepthCopyHelper.BlitDepthToR32(cmd, d.Depth, d.ResolveRt, d.Target, d.CopyDepthMat, d.MsaaSamples, d.FlipY, d.ViewW, d.ViewH);
                });
            }

            LastCapturedFrame = curFrame;
            ulong ptr = unchecked((ulong)targetRt.GetNativeTexturePtr().ToInt64());
            _nativePtrs[slot] = ptr;
            NativePtr = ptr;
            string camName = camData.camera != null ? camData.camera.name : "null";
            if (_lastLoggedCam != camName)
            {
                _lastLoggedCam = camName;
                float near = camData.camera != null ? camData.camera.nearClipPlane : 0f;
                float far = camData.camera != null ? camData.camera.farClipPlane : 0f;
                _logInfo?.Invoke($"CockpitMaskCapturePass active ({RingCount}x ring, copyDepth={(copyMat != null)}): cam={camName} near={near:F3} far={far:F1} src={srcDesc.width}x{srcDesc.height}(msaa={srcDesc.msaaSamples}) view={viewW}x{viewH} rt={targetRt.width}x{targetRt.height} ptr=0x{ptr:X} flipY={FlipY} frame={LastCapturedFrame}");
            }
        }

        private void DrainRetired(bool forceAll)
        {
            int now = Time.frameCount;
            for (int i = _retireQueue.Count - 1; i >= 0; i--)
            {
                if (forceAll || now >= _retireQueue[i].ReleaseAfterFrame)
                {
                    RenderTexture old = _retireQueue[i].Rt;
                    _retireQueue.RemoveAt(i);
                    if (old != null)
                    {
                        old.Release();
                        UnityEngine.Object.Destroy(old);
                    }
                }
            }
        }

        public void Dispose()
        {
            NativePtr = 0;
            if (_copyDepthMat != null)
            {
                UnityEngine.Object.Destroy(_copyDepthMat);
                _copyDepthMat = null;
            }
            if (_resolveRt != null)
            {
                _resolveRt.Release();
                UnityEngine.Object.Destroy(_resolveRt);
                _resolveRt = null;
            }
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _rts[i].Release();
                    UnityEngine.Object.Destroy(_rts[i]);
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }
            DrainRetired(forceAll: true);
        }
    }

    // V8.3: Captures mainCamera's 100% UNOCCLUDED outside-world reversed-Z depth buffer (R32_SFloat)
    // right after mainCamera renders world geometry (before cockpitCamRender draws cockpit/canopy/wings).
    // Replaces kClearCockpitDepth's fake far-plane (1.0) behind canopy bars & dashboard with exact terrain
    // depth so 6-DoF low-altitude translation produces ZERO disocclusion holes along cockpit silhouettes!
    internal sealed class WorldDepthCapturePass : ScriptableRenderPass, IDisposable
    {
        private sealed class PassData
        {
            public TextureHandle Depth;
            public RenderTexture ResolveRt;
            public RenderTexture Target;
            public Material CopyDepthMat;
            public int MsaaSamples;
            public bool FlipY;
            public int ViewW;
            public int ViewH;
        }

        private struct RetiredRt
        {
            public RenderTexture Rt;
            public int ReleaseAfterFrame;
        }

        private const int RingCount = 4;
        private readonly RenderTexture[] _rts = new RenderTexture[RingCount];
        private readonly ulong[] _nativePtrs = new ulong[RingCount];
        private readonly List<RetiredRt> _retireQueue = new List<RetiredRt>(8);
        private readonly Action<string> _logInfo;
        private Material _copyDepthMat;
        private RenderTexture _resolveRt;
        private string _lastLoggedCam;

        public ulong NativePtr { get; private set; }
        public uint LastCapturedFrame { get; private set; }
        public bool FlipY { get; set; } = true;

        public ulong GetPtrForFrame(uint frame) => _nativePtrs[(int)(frame % RingCount)];
#if EVAL_HARNESS
        public RenderTexture GetRtForFrame(uint frame) => _rts[(int)(frame % RingCount)];
#endif

        public WorldDepthCapturePass(Action<string> logInfo = null)
        {
            _logInfo = logInfo;
            renderPassEvent = RenderPassEvent.AfterRenderingTransparents;
        }

        public void EnsureTarget(int width, int height)
        {
            DrainRetired(forceAll: false);
            if (width <= 0 || height <= 0)
                return;

            bool allMatch = true;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] == null || !_rts[i].IsCreated() || _rts[i].width != width || _rts[i].height != height)
                {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch)
                return;

            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _retireQueue.Add(new RetiredRt { Rt = _rts[i], ReleaseAfterFrame = Time.frameCount + 8 });
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }

            RenderTextureDescriptor desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R32_SFloat, 0)
            {
                msaaSamples = 1,
                useMipMap = false,
                autoGenerateMips = false,
                sRGB = false,
                enableRandomWrite = false
            };

            for (int i = 0; i < RingCount; i++)
            {
                RenderTexture rt = new RenderTexture(desc)
                {
                    name = $"NoWarpWorldDepthRT_{i}",
                    hideFlags = HideFlags.HideAndDontSave,
                    filterMode = FilterMode.Point,
                    wrapMode = TextureWrapMode.Clamp
                };
                rt.Create();
                _rts[i] = rt;
                _nativePtrs[i] = unchecked((ulong)rt.GetNativeTexturePtr().ToInt64());
            }
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            uint curFrame = unchecked((uint)Time.frameCount);
            int slot = (int)(curFrame % RingCount);
            RenderTexture targetRt = _rts[slot];
            if (targetRt == null || !targetRt.IsCreated())
                return;

            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalResourceData resData = frameData.Get<UniversalResourceData>();
            if (camData == null || resData == null)
                return;

            TextureHandle srcDepth = resData.activeDepthTexture.IsValid() ? resData.activeDepthTexture : resData.cameraDepth;
            if (!srcDepth.IsValid())
                return;

            var srcDesc = renderGraph.GetTextureDesc(srcDepth);
            int viewW = camData.cameraTargetDescriptor.width;
            int viewH = camData.cameraTargetDescriptor.height;
            int msaaSamples = (int)srcDesc.msaaSamples;
            Material copyMat = msaaSamples > 1
                ? UrpDepthCopyHelper.EnsureMaterial(ref _copyDepthMat, camData.renderer, "NoWarpWorldCopyDepth")
                : null;
            RenderTexture resolveRt = (msaaSamples > 1 && copyMat != null)
                ? UrpDepthCopyHelper.EnsureResolveRt(ref _resolveRt, srcDesc.width, srcDesc.height, "NoWarpWorldDepthResolveRT")
                : null;

            using (IUnsafeRenderGraphBuilder builder = renderGraph.AddUnsafePass<PassData>("NoWarpWorldDepthCapture", out PassData data))
            {
                data.Depth = srcDepth;
                data.ResolveRt = resolveRt;
                data.Target = targetRt;
                data.CopyDepthMat = copyMat;
                data.MsaaSamples = msaaSamples;
                data.FlipY = FlipY;
                data.ViewW = viewW;
                data.ViewH = viewH;
                builder.UseTexture(data.Depth, AccessFlags.Read);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (PassData d, UnsafeGraphContext ctx) =>
                {
                    CommandBuffer cmd = CommandBufferHelpers.GetNativeCommandBuffer(ctx.cmd);
                    UrpDepthCopyHelper.BlitDepthToR32(cmd, d.Depth, d.ResolveRt, d.Target, d.CopyDepthMat, d.MsaaSamples, d.FlipY, d.ViewW, d.ViewH);
                });
            }

            LastCapturedFrame = curFrame;
            ulong ptr = unchecked((ulong)targetRt.GetNativeTexturePtr().ToInt64());
            _nativePtrs[slot] = ptr;
            NativePtr = ptr;
            string camName = camData.camera != null ? camData.camera.name : "null";
            if (_lastLoggedCam != camName)
            {
                _lastLoggedCam = camName;
                float near = camData.camera != null ? camData.camera.nearClipPlane : 0f;
                float far = camData.camera != null ? camData.camera.farClipPlane : 0f;
                _logInfo?.Invoke($"V8.3 WorldDepthCapturePass active ({RingCount}x ring, copyDepth={(copyMat != null)}): cam={camName} near={near:F3} far={far:F1} src={srcDesc.width}x{srcDesc.height}(msaa={srcDesc.msaaSamples}) view={viewW}x{viewH} rt={targetRt.width}x{targetRt.height} ptr=0x{ptr:X} flipY={FlipY} frame={LastCapturedFrame}");
            }
        }

        private void DrainRetired(bool forceAll)
        {
            int now = Time.frameCount;
            for (int i = _retireQueue.Count - 1; i >= 0; i--)
            {
                if (forceAll || now >= _retireQueue[i].ReleaseAfterFrame)
                {
                    RenderTexture old = _retireQueue[i].Rt;
                    _retireQueue.RemoveAt(i);
                    if (old != null)
                    {
                        old.Release();
                        UnityEngine.Object.Destroy(old);
                    }
                }
            }
        }

        public void Dispose()
        {
            NativePtr = 0;
            if (_copyDepthMat != null)
            {
                UnityEngine.Object.Destroy(_copyDepthMat);
                _copyDepthMat = null;
            }
            if (_resolveRt != null)
            {
                _resolveRt.Release();
                UnityEngine.Object.Destroy(_resolveRt);
                _resolveRt = null;
            }
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _rts[i].Release();
                    UnityEngine.Object.Destroy(_rts[i]);
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }
            DrainRetired(forceAll: true);
        }
    }

    // V8: Captures the exact vanilla tone-mapped World+Cockpit color target at AfterRendering-1 (999),
    // strictly BEFORE HUDUnifiedGlowPass (1000). Paired with HudlessCapturePass (1001, after HUDUnifiedGlowPass),
    // this lets reflex2warp cleanly separate Layer 2 (Cockpit RGBA) and Layer 3 (World-locked Flight HUD RGBA)
    // with exact vanilla post-processing and glow.
    internal sealed class PreHudCapturePass : ScriptableRenderPass, IDisposable
    {
        private sealed class PassData
        {
            public TextureHandle Color;
            public RenderTexture Target;
            public bool FlipY;
        }

        private struct RetiredRt
        {
            public RenderTexture Rt;
            public int ReleaseAfterFrame;
        }

        private const int RingCount = 4;
        private readonly RenderTexture[] _rts = new RenderTexture[RingCount];
        private readonly ulong[] _nativePtrs = new ulong[RingCount];
        private readonly List<RetiredRt> _retireQueue = new List<RetiredRt>(8);
        private readonly Action<string> _logInfo;
        private string _lastLoggedCam;

        public ulong NativePtr { get; private set; }
        public uint LastCapturedFrame { get; private set; }
        public bool FlipY { get; set; } = true;

        public ulong GetPtrForFrame(uint frame) => _nativePtrs[(int)(frame % RingCount)];
        public RenderTexture GetRtForFrame(uint frame) => _rts[(int)(frame % RingCount)];

        public PreHudCapturePass(Action<string> logInfo = null)
        {
            _logInfo = logInfo;
            renderPassEvent = (RenderPassEvent)((int)RenderPassEvent.AfterRendering - 1);
        }

        public void EnsureTarget(int width, int height)
        {
            DrainRetired(forceAll: false);
            if (width <= 0 || height <= 0) return;

            bool allMatch = true;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] == null || !_rts[i].IsCreated() || _rts[i].width != width || _rts[i].height != height)
                {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) return;

            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _retireQueue.Add(new RetiredRt { Rt = _rts[i], ReleaseAfterFrame = Time.frameCount + 8 });
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }

            var desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R8G8B8A8_SRGB, 0)
            {
                msaaSamples = 1,
                useMipMap = false,
                autoGenerateMips = false,
                sRGB = true,
                enableRandomWrite = false
            };

            for (int i = 0; i < RingCount; i++)
            {
                var rt = new RenderTexture(desc)
                {
                    name = $"NoWarpPreHudRT_{i}",
                    hideFlags = HideFlags.HideAndDontSave,
                    filterMode = FilterMode.Point,
                    wrapMode = TextureWrapMode.Clamp
                };
                rt.Create();
                _rts[i] = rt;
                _nativePtrs[i] = unchecked((ulong)rt.GetNativeTexturePtr().ToInt64());
            }
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            uint curFrame = unchecked((uint)Time.frameCount);
            int slot = (int)(curFrame % RingCount);
            RenderTexture targetRt = _rts[slot];
            if (targetRt == null || !targetRt.IsCreated()) return;

            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalResourceData resData = frameData.Get<UniversalResourceData>();
            if (camData == null || resData == null || !camData.resolveFinalTarget) return;

            TextureHandle srcTex = resData.activeColorTexture.IsValid() ? resData.activeColorTexture : resData.cameraColor;
            if (!srcTex.IsValid()) return;

            using (IUnsafeRenderGraphBuilder builder = renderGraph.AddUnsafePass<PassData>("NoWarpPreHudCapture", out PassData data))
            {
                data.Color = srcTex;
                data.Target = targetRt;
                data.FlipY = FlipY;
                builder.UseTexture(data.Color, AccessFlags.Read);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (PassData d, UnsafeGraphContext ctx) =>
                {
                    if (d.Target == null || !d.Target.IsCreated()) return;
                    CommandBuffer cmd = CommandBufferHelpers.GetNativeCommandBuffer(ctx.cmd);
                    RTHandle src = d.Color;
                    if (d.FlipY)
                        cmd.Blit(src.nameID, new RenderTargetIdentifier(d.Target), new Vector2(1f, -1f), new Vector2(0f, 1f));
                    else
                        cmd.Blit(src.nameID, new RenderTargetIdentifier(d.Target));
                });
            }

            LastCapturedFrame = curFrame;
            ulong ptr = unchecked((ulong)targetRt.GetNativeTexturePtr().ToInt64());
            _nativePtrs[slot] = ptr;
            NativePtr = ptr;
            string camName = camData.camera != null ? camData.camera.name : "null";
            if (_lastLoggedCam != camName)
            {
                _lastLoggedCam = camName;
                _logInfo?.Invoke($"V8 PreHudCapturePass active ({RingCount}x ring): cam={camName} rt={targetRt.width}x{targetRt.height} ptr=0x{ptr:X} frame={LastCapturedFrame}");
            }
        }

        private void DrainRetired(bool forceAll)
        {
            int now = Time.frameCount;
            for (int i = _retireQueue.Count - 1; i >= 0; i--)
            {
                if (forceAll || now >= _retireQueue[i].ReleaseAfterFrame)
                {
                    RenderTexture old = _retireQueue[i].Rt;
                    _retireQueue.RemoveAt(i);
                    if (old != null)
                    {
                        old.Release();
                        UnityEngine.Object.Destroy(old);
                    }
                }
            }
        }

        public void Dispose()
        {
            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _rts[i].Release();
                    UnityEngine.Object.Destroy(_rts[i]);
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }
            DrainRetired(forceAll: true);
        }
    }

    // V8: Captures mainCamera's 100% UNOCCLUDED outside-world HDR color right before cockpitRenderer
    // draws the cockpit & canopy bars over it (BeforeRenderingOpaques on cockpitCamRender).
    // Gives reflex2warp real sky & ground pixels behind every canopy bar so banking/sideways flight
    // has ZERO disocclusion shimmer along canopy bars!
    internal sealed class WorldPreCockpitCapturePass : ScriptableRenderPass, IDisposable
    {
        private sealed class PassData
        {
            public TextureHandle Color;
            public RenderTexture Target;
            public bool FlipY;
            public int ViewW;
            public int ViewH;
        }

        private struct RetiredRt
        {
            public RenderTexture Rt;
            public int ReleaseAfterFrame;
        }

        private const int RingCount = 4;
        private readonly RenderTexture[] _rts = new RenderTexture[RingCount];
        private readonly RTHandle[] _rtHandles = new RTHandle[RingCount];
        private readonly ulong[] _nativePtrs = new ulong[RingCount];
        private readonly List<RetiredRt> _retireQueue = new List<RetiredRt>(8);
        private readonly Action<string> _logInfo;
        private string _lastLoggedCam;

        public ulong NativePtr { get; private set; }
        public uint LastCapturedFrame { get; private set; }
        public bool FlipY { get; set; } = true;

        public ulong GetPtrForFrame(uint frame) => _nativePtrs[(int)(frame % RingCount)];
        public RenderTexture GetRtForFrame(uint frame) => _rts[(int)(frame % RingCount)];

        public WorldPreCockpitCapturePass(Action<string> logInfo = null)
        {
            _logInfo = logInfo;
            renderPassEvent = RenderPassEvent.BeforeRenderingOpaques;
        }

        public void EnsureTarget(int width, int height)
        {
            DrainRetired(forceAll: false);
            if (width <= 0 || height <= 0) return;

            bool allMatch = true;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] == null || !_rts[i].IsCreated() || _rts[i].width != width || _rts[i].height != height)
                {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) return;

            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rtHandles[i] != null)
                {
                    _rtHandles[i].Release();
                    _rtHandles[i] = null;
                }
                if (_rts[i] != null)
                {
                    _retireQueue.Add(new RetiredRt { Rt = _rts[i], ReleaseAfterFrame = Time.frameCount + 8 });
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }

            var desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R16G16B16A16_SFloat, 0)
            {
                msaaSamples = 1,
                useMipMap = false,
                autoGenerateMips = false,
                sRGB = false,
                enableRandomWrite = false
            };

            for (int i = 0; i < RingCount; i++)
            {
                var rt = new RenderTexture(desc)
                {
                    name = $"NoWarpWorldPreCockpitHDR_{i}",
                    hideFlags = HideFlags.HideAndDontSave,
                    filterMode = FilterMode.Bilinear,
                    wrapMode = TextureWrapMode.Clamp
                };
                rt.Create();
                _rts[i] = rt;
                _rtHandles[i] = RTHandles.Alloc(rt);
                _nativePtrs[i] = unchecked((ulong)rt.GetNativeTexturePtr().ToInt64());
            }
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            uint curFrame = unchecked((uint)Time.frameCount);
            int slot = (int)(curFrame % RingCount);
            RenderTexture targetRt = _rts[slot];
            RTHandle targetHandle = _rtHandles[slot];
            if (targetRt == null || !targetRt.IsCreated() || targetHandle == null) return;

            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalResourceData resData = frameData.Get<UniversalResourceData>();
            if (camData == null || resData == null) return;

            TextureHandle srcTex = resData.activeColorTexture.IsValid() ? resData.activeColorTexture : resData.cameraColor;
            if (!srcTex.IsValid()) return;

            var srcDesc = renderGraph.GetTextureDesc(srcTex);
            int viewW = camData.cameraTargetDescriptor.width;
            int viewH = camData.cameraTargetDescriptor.height;
            using (IUnsafeRenderGraphBuilder builder = renderGraph.AddUnsafePass<PassData>("NoWarpWorldPreCockpitCapture", out PassData data))
            {
                data.Color = srcTex;
                data.Target = targetRt;
                data.FlipY = FlipY;
                data.ViewW = viewW;
                data.ViewH = viewH;
                builder.UseTexture(data.Color, AccessFlags.Read);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (PassData d, UnsafeGraphContext ctx) =>
                {
                    RTHandle src = d.Color;
                    if (src == null || d.Target == null || !d.Target.IsCreated()) return;
                    CommandBuffer cmd = CommandBufferHelpers.GetNativeCommandBuffer(ctx.cmd);
                    int rw = src.rt != null ? src.rt.width : 0;
                    int rh = src.rt != null ? src.rt.height : 0;
                    float sx = (rw > 0 && d.ViewW > 0 && d.ViewW < rw) ? ((float)d.ViewW / (float)rw) : 1f;
                    float sy = (rh > 0 && d.ViewH > 0 && d.ViewH < rh) ? ((float)d.ViewH / (float)rh) : 1f;
                    Vector4 scaleBias = d.FlipY
                        ? new Vector4(sx, -sy, 0f, sy)
                        : new Vector4(sx, sy, 0f, 0f);
                    cmd.SetRenderTarget(new RenderTargetIdentifier(d.Target));
                    cmd.SetViewport(new Rect(0f, 0f, d.Target.width, d.Target.height));
                    Blitter.BlitTexture(cmd, src, scaleBias, 0, false);
                });
            }

            LastCapturedFrame = curFrame;
            ulong ptr = unchecked((ulong)targetRt.GetNativeTexturePtr().ToInt64());
            _nativePtrs[slot] = ptr;
            NativePtr = ptr;
            string camName = camData.camera != null ? camData.camera.name : "null";
            if (_lastLoggedCam != camName)
            {
                _lastLoggedCam = camName;
                _logInfo?.Invoke($"V8 WorldPreCockpitCapturePass active ({RingCount}x ring, Blitter): cam={camName} src={srcDesc.width}x{srcDesc.height}({srcDesc.colorFormat},msaa={srcDesc.msaaSamples}) view={viewW}x{viewH} rt={targetRt.width}x{targetRt.height} ptr=0x{ptr:X} frame={LastCapturedFrame}");
            }
        }

        public void ReleaseTargets()
        {
            DrainRetired(forceAll: false);
            bool any = false;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rtHandles[i] != null)
                {
                    _rtHandles[i].Release();
                    _rtHandles[i] = null;
                    any = true;
                }
                if (_rts[i] != null)
                {
                    _retireQueue.Add(new RetiredRt { Rt = _rts[i], ReleaseAfterFrame = Time.frameCount + 8 });
                    _rts[i] = null;
                    any = true;
                }
                _nativePtrs[i] = 0;
            }
            if (any)
            {
                NativePtr = 0;
                _lastLoggedCam = null;
            }
        }

        private void DrainRetired(bool forceAll)
        {
            int now = Time.frameCount;
            for (int i = _retireQueue.Count - 1; i >= 0; i--)
            {
                if (forceAll || now >= _retireQueue[i].ReleaseAfterFrame)
                {
                    RenderTexture old = _retireQueue[i].Rt;
                    _retireQueue.RemoveAt(i);
                    if (old != null)
                    {
                        old.Release();
                        UnityEngine.Object.Destroy(old);
                    }
                }
            }
        }

        public void Dispose()
        {
            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rtHandles[i] != null)
                {
                    _rtHandles[i].Release();
                    _rtHandles[i] = null;
                }
                if (_rts[i] != null)
                {
                    _rts[i].Release();
                    UnityEngine.Object.Destroy(_rts[i]);
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }
            DrainRetired(forceAll: true);
        }
    }

    // V8.2: Produces a native 2560x1600, 100% color-matched sRGB copy of the UNOCCLUDED outside world by
    // passing NuclearDLSS's native 2560x1600 DLSS-upscaled world HDR (or fallback WorldPreCockpitHDR)
    // through URP's own exact UberPost shader + _InternalLut at AfterRendering-1 (999), right alongside
    // PreHudCapturePass. Eliminates all kExposureFit discolouration AND enables native 2560x1600 4x-MSAA
    // cockpit edge extraction in reflex2warp (zero white outline!).
    internal sealed class WorldPostCapturePass : ScriptableRenderPass, IDisposable
    {
        private sealed class PassData
        {
            public RenderTexture SrcRt;
            public RenderTexture TargetRt;
            public TextureHandle InternalLut;
            public Material SourceUberMat;
            public Material WorldUberMat;
            public Vector4 ScaleBias;
            public bool UseUber;
        }

        private struct RetiredRt
        {
            public RenderTexture Rt;
            public int ReleaseAfterFrame;
        }

        private const int RingCount = 4;
        private readonly RenderTexture[] _rts = new RenderTexture[RingCount];
        private readonly ulong[] _nativePtrs = new ulong[RingCount];
        private readonly List<RetiredRt> _retireQueue = new List<RetiredRt>(8);
        private readonly Action<string> _logInfo;
        private string _lastLoggedKey;

        private Material _worldUberMat;

        private static bool _reflectInit;
        private static FieldInfo _dlssSelfField;
        private static FieldInfo _dlssDisabledField;
        private static FieldInfo _dlssOutputField;
        private static FieldInfo _dlssDetailedField;
        private static PropertyInfo _dlssActiveQualityProp;
        private static PropertyInfo _dlssSharpeningProp;
        private static FieldInfo _urPostProcessRgField;
        private static FieldInfo _ppMaterialsField;
        private static FieldInfo _ppUberField;
        private static readonly int InternalLutId = Shader.PropertyToID("_InternalLut");
        private static readonly int LutParamsId = Shader.PropertyToID("_Lut_Params");
        private static readonly int UserLutId = Shader.PropertyToID("_UserLut");
        private static readonly int UserLutParamsId = Shader.PropertyToID("_UserLut_Params");
        private static readonly int VignetteParams1Id = Shader.PropertyToID("_Vignette_Params1");
        private static readonly int VignetteParams2Id = Shader.PropertyToID("_Vignette_Params2");
        private static readonly int BloomTexId = Shader.PropertyToID("_Bloom_Texture");
        private static readonly int BloomParamsId = Shader.PropertyToID("_Bloom_Params");
        private static readonly int LensDirtTexId = Shader.PropertyToID("_LensDirt_Texture");
        private static readonly int LensDirtParamsId = Shader.PropertyToID("_LensDirt_Params");
        private static readonly int LensDirtIntensityId = Shader.PropertyToID("_LensDirt_Intensity");

        public ulong NativePtr { get; private set; }
        public uint LastCapturedFrame { get; private set; }
        public bool FlipY { get; set; } = true;
        public WorldPreCockpitCapturePass FallbackHdrPass { get; set; }

        public ulong GetPtrForFrame(uint frame) => _nativePtrs[(int)(frame % RingCount)];
#if EVAL_HARNESS
        public RenderTexture GetRtForFrame(uint frame) => _rts[(int)(frame % RingCount)];
#endif

        public WorldPostCapturePass(Action<string> logInfo = null)
        {
            _logInfo = logInfo;
            renderPassEvent = (RenderPassEvent)((int)RenderPassEvent.AfterRendering - 1);
        }

        private static void EnsureReflection()
        {
            if (_reflectInit) return;
            _reflectInit = true;
            try
            {
                const BindingFlags Any = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;
                foreach (Assembly asm in AppDomain.CurrentDomain.GetAssemblies())
                {
                    Type dt = asm.GetType("NuclearDLSS", false);
                    if (dt != null)
                    {
                        _dlssSelfField = dt.GetField("self", Any);
                        _dlssDisabledField = dt.GetField("disabled", Any);
                        _dlssOutputField = dt.GetField("output", Any);
                        _dlssDetailedField = dt.GetField("detailed", Any);
                        _dlssActiveQualityProp = dt.GetProperty("ActiveQuality", Any);
                        _dlssSharpeningProp = dt.GetProperty("Sharpening", Any);
                        break;
                    }
                }
                _urPostProcessRgField = typeof(UniversalRenderer).GetField("m_PostProcessPassRenderGraph", Any);
                if (_urPostProcessRgField != null)
                {
                    _ppMaterialsField = _urPostProcessRgField.FieldType.GetField("m_Materials", Any);
                    if (_ppMaterialsField != null)
                        _ppUberField = _ppMaterialsField.FieldType.GetField("uber", Any);
                }
            }
            catch { }
        }

        public static bool IsDlssWorldOutputAvailable()
        {
            EnsureReflection();
            return TryGetDlssWorldOutput() != null;
        }

        private static RenderTexture TryGetDlssWorldOutput()
        {
            if (_dlssSelfField == null || _dlssOutputField == null)
                return null;
            try
            {
                object self = _dlssSelfField.GetValue(null);
                if (self == null) return null;
                if (_dlssDisabledField != null && (bool)_dlssDisabledField.GetValue(self))
                    return null;
                if (_dlssActiveQualityProp != null)
                {
                    object q = _dlssActiveQualityProp.GetValue(self, null);
                    if (q != null && Convert.ToInt32(q) == 0)
                        return null;
                }
                bool sharp = _dlssSharpeningProp != null && (bool)_dlssSharpeningProp.GetValue(self, null);
                RenderTexture rt = (sharp && _dlssDetailedField != null) ? (_dlssDetailedField.GetValue(self) as RenderTexture) : null;
                if (rt == null || !rt.IsCreated())
                    rt = _dlssOutputField.GetValue(self) as RenderTexture;
                return (rt != null && rt.IsCreated()) ? rt : null;
            }
            catch { return null; }
        }

        private static Material TryGetUberMaterial(ScriptableRenderer renderer)
        {
            if (renderer == null || _urPostProcessRgField == null || _ppMaterialsField == null || _ppUberField == null)
                return null;
            try
            {
                object pp = _urPostProcessRgField.GetValue(renderer);
                if (pp == null) return null;
                object mats = _ppMaterialsField.GetValue(pp);
                if (mats == null) return null;
                return _ppUberField.GetValue(mats) as Material;
            }
            catch { return null; }
        }

        public void EnsureTarget(int width, int height)
        {
            DrainRetired(forceAll: false);
            if (width <= 0 || height <= 0) return;

            bool allMatch = true;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] == null || !_rts[i].IsCreated() || _rts[i].width != width || _rts[i].height != height)
                {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) return;

            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _retireQueue.Add(new RetiredRt { Rt = _rts[i], ReleaseAfterFrame = Time.frameCount + 8 });
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }

            var desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R8G8B8A8_SRGB, 0)
            {
                msaaSamples = 1,
                useMipMap = false,
                autoGenerateMips = false,
                sRGB = true,
                enableRandomWrite = false
            };

            for (int i = 0; i < RingCount; i++)
            {
                var rt = new RenderTexture(desc)
                {
                    name = $"NoWarpWorldPostRT_{i}",
                    hideFlags = HideFlags.HideAndDontSave,
                    filterMode = FilterMode.Point,
                    wrapMode = TextureWrapMode.Clamp
                };
                rt.Create();
                _rts[i] = rt;
                _nativePtrs[i] = unchecked((ulong)rt.GetNativeTexturePtr().ToInt64());
            }
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            uint curFrame = unchecked((uint)Time.frameCount);
            int slot = (int)(curFrame % RingCount);
            RenderTexture targetRt = _rts[slot];
            if (targetRt == null || !targetRt.IsCreated()) return;

            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalResourceData resData = frameData.Get<UniversalResourceData>();
            if (camData == null || resData == null || !camData.resolveFinalTarget) return;

            EnsureReflection();
            RenderTexture dlssRt = TryGetDlssWorldOutput();
            bool fromDlss = dlssRt != null;
            RenderTexture srcRt = fromDlss ? dlssRt : (FallbackHdrPass != null ? FallbackHdrPass.GetRtForFrame(curFrame) : null);
            if (srcRt == null || !srcRt.IsCreated()) return;

            Material uberMat = TryGetUberMaterial(camData.renderer);
            bool hasLut = resData.internalColorLut.IsValid();
            bool useUber = uberMat != null && uberMat.shader != null && hasLut;
            if (useUber)
            {
                if (_worldUberMat == null || _worldUberMat.shader != uberMat.shader)
                {
                    if (_worldUberMat != null) UnityEngine.Object.Destroy(_worldUberMat);
                    // V8.2.1: Create cleanly from shader (NEVER clone uberMat directly, so transient
                    // RenderGraph textures like _Bloom_Texture are NEVER referenced by our material!).
                    _worldUberMat = new Material(uberMat.shader) { name = "NoWarpWorldUberPost", hideFlags = HideFlags.HideAndDontSave };
                    _worldUberMat.SetTexture(BloomTexId, Texture2D.blackTexture);
                    _worldUberMat.SetVector(BloomParamsId, Vector4.zero);
                    _worldUberMat.SetTexture(LensDirtTexId, Texture2D.blackTexture);
                    _worldUberMat.SetVector(LensDirtParamsId, Vector4.zero);
                    _worldUberMat.SetFloat(LensDirtIntensityId, 0f);
                }
            }

            bool srcAlreadyFlipped = fromDlss || (FallbackHdrPass != null && FallbackHdrPass.FlipY);
            bool needFlip = FlipY != srcAlreadyFlipped;
            Vector4 scaleBias = needFlip
                ? new Vector4(1f, -1f, 0f, 1f)
                : new Vector4(1f, 1f, 0f, 0f);

            // V8.2.1: AddUnsafePass avoids importing NuclearDLSS::output (which NGX transitions natively) or
            // targetRt into RenderGraph, ensuring targetRt always ends in D3D12_RESOURCE_STATE_RENDER_TARGET
            // and never triggers aliased transient-heap or cross-API barrier hazards!
            using (IUnsafeRenderGraphBuilder builder = renderGraph.AddUnsafePass<PassData>("NoWarpWorldPostCapture", out PassData data))
            {
                data.SrcRt = srcRt;
                data.TargetRt = targetRt;
                data.InternalLut = resData.internalColorLut;
                data.SourceUberMat = uberMat;
                data.WorldUberMat = _worldUberMat;
                data.ScaleBias = scaleBias;
                data.UseUber = useUber;
                if (useUber)
                    builder.UseTexture(data.InternalLut, AccessFlags.Read);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (PassData d, UnsafeGraphContext ctx) =>
                {
                    if (d.SrcRt == null || !d.SrcRt.IsCreated() || d.TargetRt == null || !d.TargetRt.IsCreated())
                        return;
                    CommandBuffer cmd = CommandBufferHelpers.GetNativeCommandBuffer(ctx.cmd);
                    if (d.UseUber && d.SourceUberMat != null && d.WorldUberMat != null)
                    {
                        Material srcM = d.SourceUberMat;
                        Material dstM = d.WorldUberMat;
                        dstM.SetVector(LutParamsId, srcM.GetVector(LutParamsId));
                        dstM.SetVector(UserLutParamsId, srcM.GetVector(UserLutParamsId));
                        Texture userLut = srcM.GetTexture(UserLutId);
                        bool validUserLut = userLut is Texture2D;
                        dstM.SetTexture(UserLutId, validUserLut ? userLut : Texture2D.blackTexture);
                        dstM.SetVector(VignetteParams1Id, srcM.GetVector(VignetteParams1Id));
                        dstM.SetVector(VignetteParams2Id, srcM.GetVector(VignetteParams2Id));
                        RTHandle lut = d.InternalLut;
                        if (lut != null)
                            dstM.SetTexture(InternalLutId, lut);
                        CoreUtils.SetKeyword(dstM, "_HDR_GRADING", srcM.IsKeywordEnabled("_HDR_GRADING"));
                        CoreUtils.SetKeyword(dstM, "_TONEMAP_ACES", srcM.IsKeywordEnabled("_TONEMAP_ACES"));
                        CoreUtils.SetKeyword(dstM, "_TONEMAP_NEUTRAL", srcM.IsKeywordEnabled("_TONEMAP_NEUTRAL"));
                        CoreUtils.SetKeyword(dstM, "_VIGNETTE", srcM.IsKeywordEnabled("_VIGNETTE"));
                        CoreUtils.SetKeyword(dstM, "_USER_LUT", validUserLut && srcM.IsKeywordEnabled("_USER_LUT"));
                        cmd.SetRenderTarget(new RenderTargetIdentifier(d.TargetRt));
                        cmd.SetViewport(new Rect(0f, 0f, d.TargetRt.width, d.TargetRt.height));
                        Blitter.BlitTexture(cmd, new RenderTargetIdentifier(d.SrcRt), d.ScaleBias, dstM, 0);
                    }
                    else
                    {
                        cmd.Blit(d.SrcRt, new RenderTargetIdentifier(d.TargetRt));
                    }
                });
            }

            LastCapturedFrame = curFrame;
            ulong ptr = unchecked((ulong)targetRt.GetNativeTexturePtr().ToInt64());
            _nativePtrs[slot] = ptr;
            NativePtr = ptr;
            string camName = camData.camera != null ? camData.camera.name : "null";
            string key = $"{camName}|dlss={fromDlss}|uber={useUber}|{srcRt.width}x{srcRt.height}";
            if (_lastLoggedKey != key)
            {
                _lastLoggedKey = key;
                _logInfo?.Invoke($"V8.2.1 WorldPostCapturePass active ({RingCount}x ring, unsafe): cam={camName} src='{srcRt.name}'({srcRt.width}x{srcRt.height}) fromDlss={fromDlss} uber={useUber} rt={targetRt.width}x{targetRt.height} ptr=0x{ptr:X} frame={LastCapturedFrame}");
            }
        }

        private void DrainRetired(bool forceAll)
        {
            int now = Time.frameCount;
            for (int i = _retireQueue.Count - 1; i >= 0; i--)
            {
                if (forceAll || now >= _retireQueue[i].ReleaseAfterFrame)
                {
                    RenderTexture old = _retireQueue[i].Rt;
                    _retireQueue.RemoveAt(i);
                    if (old != null)
                    {
                        old.Release();
                        UnityEngine.Object.Destroy(old);
                    }
                }
            }
        }

        public void Dispose()
        {
            NativePtr = 0;
            if (_worldUberMat != null)
            {
                UnityEngine.Object.Destroy(_worldUberMat);
                _worldUberMat = null;
            }
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _rts[i].Release();
                    UnityEngine.Object.Destroy(_rts[i]);
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }
            DrainRetired(forceAll: true);
        }
    }

    // V8.1: Captures World+Cockpit+WorldMarkers right at RenderPassEvent.AfterRendering+1 (1001),
    // strictly AFTER HUDUnifiedGlowPass (1000, Layer 9 World Markers) and strictly BEFORE
    // AircraftHudCompositePass (1002, Layer 30 Aircraft-Locked Nose HUD).
    // Paired with PreHudCapturePass (999) and HudlessCapturePass (1003), reflex2warp extracts:
    //   - Layer 3 (World Markers, to_drawn_hud) = diff(PostWorldHud, PreHud)
    //   - Layer 2b (Aircraft Nose HUD, merged into Layer 2 to_drawn_head) = diff(PostAircraftHud, PostWorldHud)
    internal sealed class PostWorldHudCapturePass : ScriptableRenderPass, IDisposable
    {
        private sealed class PassData
        {
            public TextureHandle Color;
            public RenderTexture Target;
            public bool FlipY;
        }

        private struct RetiredRt
        {
            public RenderTexture Rt;
            public int ReleaseAfterFrame;
        }

        private const int RingCount = 4;
        private readonly RenderTexture[] _rts = new RenderTexture[RingCount];
        private readonly ulong[] _nativePtrs = new ulong[RingCount];
        private readonly List<RetiredRt> _retireQueue = new List<RetiredRt>(8);
        private readonly Action<string> _logInfo;
        private string _lastLoggedCam;

        public ulong NativePtr { get; private set; }
        public uint LastCapturedFrame { get; private set; }
        public bool FlipY { get; set; } = true;

        public ulong GetPtrForFrame(uint frame) => _nativePtrs[(int)(frame % RingCount)];
        public RenderTexture GetRtForFrame(uint frame) => _rts[(int)(frame % RingCount)];

        public PostWorldHudCapturePass(Action<string> logInfo = null)
        {
            _logInfo = logInfo;
            renderPassEvent = (RenderPassEvent)((int)RenderPassEvent.AfterRendering + 1);
        }

        public void EnsureTarget(int width, int height)
        {
            DrainRetired(forceAll: false);
            if (width <= 0 || height <= 0) return;

            bool allMatch = true;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] == null || !_rts[i].IsCreated() || _rts[i].width != width || _rts[i].height != height)
                {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) return;

            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _retireQueue.Add(new RetiredRt { Rt = _rts[i], ReleaseAfterFrame = Time.frameCount + 8 });
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }

            var desc = new RenderTextureDescriptor(width, height, GraphicsFormat.R8G8B8A8_SRGB, 0)
            {
                msaaSamples = 1,
                useMipMap = false,
                autoGenerateMips = false,
                sRGB = true,
                enableRandomWrite = false
            };

            for (int i = 0; i < RingCount; i++)
            {
                var rt = new RenderTexture(desc)
                {
                    name = $"NoWarpPostWorldHudRT_{i}",
                    hideFlags = HideFlags.HideAndDontSave,
                    filterMode = FilterMode.Point,
                    wrapMode = TextureWrapMode.Clamp
                };
                rt.Create();
                _rts[i] = rt;
                _nativePtrs[i] = unchecked((ulong)rt.GetNativeTexturePtr().ToInt64());
            }
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            uint curFrame = unchecked((uint)Time.frameCount);
            int slot = (int)(curFrame % RingCount);
            RenderTexture targetRt = _rts[slot];
            if (targetRt == null || !targetRt.IsCreated()) return;

            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalResourceData resData = frameData.Get<UniversalResourceData>();
            if (camData == null || resData == null || !camData.resolveFinalTarget) return;

            TextureHandle srcTex = resData.activeColorTexture.IsValid() ? resData.activeColorTexture : resData.cameraColor;
            if (!srcTex.IsValid()) return;

            using (IUnsafeRenderGraphBuilder builder = renderGraph.AddUnsafePass<PassData>("NoWarpPostWorldHudCapture", out PassData data))
            {
                data.Color = srcTex;
                data.Target = targetRt;
                data.FlipY = FlipY;
                builder.UseTexture(data.Color, AccessFlags.Read);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (PassData d, UnsafeGraphContext ctx) =>
                {
                    if (d.Target == null || !d.Target.IsCreated()) return;
                    CommandBuffer cmd = CommandBufferHelpers.GetNativeCommandBuffer(ctx.cmd);
                    RTHandle src = d.Color;
                    if (d.FlipY)
                        cmd.Blit(src.nameID, new RenderTargetIdentifier(d.Target), new Vector2(1f, -1f), new Vector2(0f, 1f));
                    else
                        cmd.Blit(src.nameID, new RenderTargetIdentifier(d.Target));
                });
            }

            LastCapturedFrame = curFrame;
            ulong ptr = unchecked((ulong)targetRt.GetNativeTexturePtr().ToInt64());
            _nativePtrs[slot] = ptr;
            NativePtr = ptr;
            string camName = camData.camera != null ? camData.camera.name : "null";
            if (_lastLoggedCam != camName)
            {
                _lastLoggedCam = camName;
                _logInfo?.Invoke($"V8.1 PostWorldHudCapturePass active ({RingCount}x ring): cam={camName} rt={targetRt.width}x{targetRt.height} ptr=0x{ptr:X} frame={LastCapturedFrame}");
            }
        }

        private void DrainRetired(bool forceAll)
        {
            int now = Time.frameCount;
            for (int i = _retireQueue.Count - 1; i >= 0; i--)
            {
                if (forceAll || now >= _retireQueue[i].ReleaseAfterFrame)
                {
                    RenderTexture old = _retireQueue[i].Rt;
                    _retireQueue.RemoveAt(i);
                    if (old != null)
                    {
                        old.Release();
                        UnityEngine.Object.Destroy(old);
                    }
                }
            }
        }

        public void Dispose()
        {
            NativePtr = 0;
            for (int i = 0; i < RingCount; i++)
            {
                if (_rts[i] != null)
                {
                    _rts[i].Release();
                    UnityEngine.Object.Destroy(_rts[i]);
                    _rts[i] = null;
                }
                _nativePtrs[i] = 0;
            }
            DrainRetired(forceAll: true);
        }
    }

    // V8.1: Composites the aircraft-locked PhysicalHUDCenter RT (Layer 30) onto activeColorTexture at
    // RenderPassEvent.AfterRendering+2 (1002), strictly AFTER PostWorldHudCapturePass (1001) and
    // strictly BEFORE HudlessCapturePass (1003), so reflex2warp merges nose HUD into Layer 2 (to_drawn_head).
    internal sealed class AircraftHudCompositePass : ScriptableRenderPass, IDisposable
    {
        private sealed class PassData
        {
            public Material Material;
            public MaterialPropertyBlock Mpb;
            public TextureHandle HudHandle;
        }

        private static readonly int MainTexId = Shader.PropertyToID("_MainTex");
        private static readonly int GlowTexId = Shader.PropertyToID("_GlowTex");
        private static readonly int BlitScaleBiasId = Shader.PropertyToID("_BlitScaleBias");
        private static readonly Vector4 IdentityScaleBias = new Vector4(1f, 1f, 0f, 0f);
        private readonly MaterialPropertyBlock _mpb = new MaterialPropertyBlock();
        private readonly Action<string> _logInfo;
        private RenderTexture _cachedRt;
        private RTHandle _cachedHandle;
        private bool _loggedActive;

        public RenderTexture HudTexture { get; set; }
        public Material CompositeMaterial { get; set; }
        public Action<MaterialPropertyBlock> WriteProps { get; set; }

        public AircraftHudCompositePass(Action<string> logInfo = null)
        {
            _logInfo = logInfo;
            renderPassEvent = (RenderPassEvent)((int)RenderPassEvent.AfterRendering + 2);
        }

        public void Dispose()
        {
            if (_cachedHandle != null)
            {
                _cachedHandle.Release();
                _cachedHandle = null;
            }
            _cachedRt = null;
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            if (HudTexture == null || !HudTexture.IsCreated() || CompositeMaterial == null)
                return;

            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalResourceData resData = frameData.Get<UniversalResourceData>();
            if (camData == null || resData == null || !camData.resolveFinalTarget)
                return;

            TextureHandle dst = resData.activeColorTexture.IsValid() ? resData.activeColorTexture : resData.cameraColor;
            if (!dst.IsValid())
                return;

            if (!ReferenceEquals(_cachedRt, HudTexture) || _cachedHandle == null)
            {
                if (_cachedHandle != null) _cachedHandle.Release();
                _cachedRt = HudTexture;
                _cachedHandle = RTHandles.Alloc(HudTexture);
            }

            TextureHandle hudHandle = renderGraph.ImportTexture(_cachedHandle);

            _mpb.Clear();
            WriteProps?.Invoke(_mpb);
            _mpb.SetTexture(MainTexId, HudTexture);
            _mpb.SetTexture(GlowTexId, Texture2D.blackTexture);
            _mpb.SetVector(BlitScaleBiasId, IdentityScaleBias);

            using (IRasterRenderGraphBuilder builder = renderGraph.AddRasterRenderPass<PassData>("NoWarpAircraftHudComposite", out PassData data))
            {
                data.Material = CompositeMaterial;
                data.Mpb = _mpb;
                data.HudHandle = hudHandle;
                builder.UseTexture(data.HudHandle, AccessFlags.Read);
                builder.SetRenderAttachment(dst, 0, AccessFlags.ReadWrite);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (PassData d, RasterGraphContext ctx) =>
                {
                    if (d.Material == null) return;
                    ctx.cmd.DrawProcedural(Matrix4x4.identity, d.Material, 0, MeshTopology.Triangles, 3, 1, d.Mpb);
                });
            }

            if (!_loggedActive)
            {
                _loggedActive = true;
                _logInfo?.Invoke($"V8.1 AircraftHudCompositePass active at AfterRendering+2: rt={HudTexture.width}x{HudTexture.height} mat='{CompositeMaterial.name}' isBackBuf={resData.isActiveTargetBackBuffer}");
            }
        }
    }

    // V8 / V8.1: Composites the camera/visor-locked PhysicalHMDCenter RT onto activeColorTexture at
    // RenderPassEvent.AfterRendering+4 (1004), strictly AFTER HudlessCapturePass (1003).
    // That puts PhysicalHMDCenter (target designator + docked visor readouts) directly into Layer 4
    // (0-DoF static UI extracted by reflex2warp's paired-UI pass), while keeping exact vanilla
    // UnifiedGlowMaterial intensity & occlusion on both the overlay and game back buffer!
    internal sealed class HmdVisorCompositePass : ScriptableRenderPass, IDisposable
    {
        private sealed class PassData
        {
            public Material Material;
            public MaterialPropertyBlock Mpb;
            public TextureHandle VisorHandle;
        }

        private static readonly int MainTexId = Shader.PropertyToID("_MainTex");
        private static readonly int GlowTexId = Shader.PropertyToID("_GlowTex");
        private static readonly int BlitScaleBiasId = Shader.PropertyToID("_BlitScaleBias");
        private static readonly Vector4 IdentityScaleBias = new Vector4(1f, 1f, 0f, 0f);
        private readonly MaterialPropertyBlock _mpb = new MaterialPropertyBlock();
        private readonly Action<string> _logInfo;
        private RenderTexture _cachedRt;
        private RTHandle _cachedHandle;
        private bool _loggedActive;

        public RenderTexture VisorTexture { get; set; }
        public Material CompositeMaterial { get; set; }
        public Action<MaterialPropertyBlock> WriteProps { get; set; }

        public HmdVisorCompositePass(Action<string> logInfo = null)
        {
            _logInfo = logInfo;
            renderPassEvent = (RenderPassEvent)((int)RenderPassEvent.AfterRendering + 4);
        }

        public void Dispose()
        {
            if (_cachedHandle != null)
            {
                _cachedHandle.Release();
                _cachedHandle = null;
            }
            _cachedRt = null;
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            if (VisorTexture == null || !VisorTexture.IsCreated() || CompositeMaterial == null)
                return;

            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalResourceData resData = frameData.Get<UniversalResourceData>();
            if (camData == null || resData == null || !camData.resolveFinalTarget)
                return;

            TextureHandle dst = resData.activeColorTexture.IsValid() ? resData.activeColorTexture : resData.cameraColor;
            if (!dst.IsValid())
                return;

            if (!ReferenceEquals(_cachedRt, VisorTexture) || _cachedHandle == null)
            {
                if (_cachedHandle != null) _cachedHandle.Release();
                _cachedRt = VisorTexture;
                _cachedHandle = RTHandles.Alloc(VisorTexture);
            }

            TextureHandle visorHandle = renderGraph.ImportTexture(_cachedHandle);

            _mpb.Clear();
            WriteProps?.Invoke(_mpb);
            _mpb.SetTexture(MainTexId, VisorTexture);
            _mpb.SetTexture(GlowTexId, Texture2D.blackTexture);
            _mpb.SetVector(BlitScaleBiasId, IdentityScaleBias);

            using (IRasterRenderGraphBuilder builder = renderGraph.AddRasterRenderPass<PassData>("NoWarpHmdVisorComposite", out PassData data))
            {
                data.Material = CompositeMaterial;
                data.Mpb = _mpb;
                data.VisorHandle = visorHandle;
                builder.UseTexture(data.VisorHandle, AccessFlags.Read);
                builder.SetRenderAttachment(dst, 0, AccessFlags.ReadWrite);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (PassData d, RasterGraphContext ctx) =>
                {
                    if (d.Material == null) return;
                    ctx.cmd.DrawProcedural(Matrix4x4.identity, d.Material, 0, MeshTopology.Triangles, 3, 1, d.Mpb);
                });
            }

            if (!_loggedActive)
            {
                _loggedActive = true;
                _logInfo?.Invoke($"V8.1 HmdVisorCompositePass active at AfterRendering+4: rt={VisorTexture.width}x{VisorTexture.height} mat='{CompositeMaterial.name}' shader='{(CompositeMaterial.shader != null ? CompositeMaterial.shader.name : "null")}' isBackBuf={resData.isActiveTargetBackBuffer}");
            }
        }
    }

    // v0.9.7: Renders Layer 30 (Aircraft-Locked Nose HUD) into AircraftHudTarget and Layer 31 (Visor-Locked HMD)
    // into VisorTarget inside PhysicalHUDRoot.hudOverlayCamera's single ScriptableRenderContext.Cull & RenderGraph,
    // eliminating 2 full URP Base Cameras (NoWarpAircraftHudCamera & NoWarpHmdVisorCamera), 2 extra scene culls,
    // 2 full RenderGraph compilations per frame, and 16.4 MB of persistent depth buffers while preserving ARGBHalf + 24-bit depth/stencil.
    internal sealed class HudSplitRenderPass : ScriptableRenderPass, IDisposable
    {
        private sealed class SplitPassData
        {
            public RendererListHandle OpaqueList;
            public RendererListHandle TransparentList;
        }

        private static readonly List<ShaderTagId> ShaderTags = new List<ShaderTagId>
        {
            new ShaderTagId("SRPDefaultUnlit"),
            new ShaderTagId("UniversalForward"),
            new ShaderTagId("UniversalForwardOnly")
        };

        private readonly Action<string> _logInfo;
        private RenderTexture _cachedAcRt;
        private RTHandle _cachedAcHandle;
        private RenderTexture _cachedVisorRt;
        private RTHandle _cachedVisorHandle;
        private bool _loggedActive;

        public RenderTexture AircraftHudTarget { get; set; }
        public int AircraftHudLayerMask { get; set; }
        public RenderTexture VisorTarget { get; set; }
        public int VisorLayerMask { get; set; }

        public HudSplitRenderPass(Action<string> logInfo = null)
        {
            _logInfo = logInfo;
            renderPassEvent = RenderPassEvent.AfterRendering;
        }

        public void Dispose()
        {
            if (_cachedAcHandle != null)
            {
                _cachedAcHandle.Release();
                _cachedAcHandle = null;
            }
            _cachedAcRt = null;
            if (_cachedVisorHandle != null)
            {
                _cachedVisorHandle.Release();
                _cachedVisorHandle = null;
            }
            _cachedVisorRt = null;
        }

        private static void RecordLayerSubPass(
            RenderGraph renderGraph,
            string passName,
            TextureHandle colorTarget,
            TextureHandle depthTarget,
            int layerMask,
            UniversalRenderingData urd,
            UniversalCameraData camData,
            UniversalLightData lightData)
        {
            DrawingSettings opaqueDraw = RenderingUtils.CreateDrawingSettings(
                ShaderTags, urd, camData, lightData, camData.defaultOpaqueSortFlags);
            FilteringSettings opaqueFilter = new FilteringSettings(RenderQueueRange.opaque, layerMask);
            RendererListParams opaqueParams = new RendererListParams(urd.cullResults, opaqueDraw, opaqueFilter);
            RendererListHandle opaqueHandle = renderGraph.CreateRendererList(opaqueParams);

            DrawingSettings transDraw = RenderingUtils.CreateDrawingSettings(
                ShaderTags, urd, camData, lightData, SortingCriteria.CommonTransparent);
            FilteringSettings transFilter = new FilteringSettings(RenderQueueRange.transparent, layerMask);
            RendererListParams transParams = new RendererListParams(urd.cullResults, transDraw, transFilter);
            RendererListHandle transHandle = renderGraph.CreateRendererList(transParams);

            using (IRasterRenderGraphBuilder builder = renderGraph.AddRasterRenderPass<SplitPassData>(passName, out SplitPassData data))
            {
                data.OpaqueList = opaqueHandle;
                data.TransparentList = transHandle;
                builder.SetRenderAttachment(colorTarget, 0, AccessFlags.Write);
                builder.SetRenderAttachmentDepth(depthTarget, AccessFlags.Write);
                builder.UseRendererList(data.OpaqueList);
                builder.UseRendererList(data.TransparentList);
                builder.AllowPassCulling(false);
                builder.SetRenderFunc(static (SplitPassData d, RasterGraphContext ctx) =>
                {
                    ctx.cmd.ClearRenderTarget(true, true, Color.clear);
                    ctx.cmd.DrawRendererList(d.OpaqueList);
                    ctx.cmd.DrawRendererList(d.TransparentList);
                });
            }
        }

        public override void RecordRenderGraph(RenderGraph renderGraph, ContextContainer frameData)
        {
            bool hasAc = AircraftHudTarget != null && AircraftHudTarget.IsCreated() && AircraftHudLayerMask != 0;
            bool hasVisor = VisorTarget != null && VisorTarget.IsCreated() && VisorLayerMask != 0;
            if (!hasAc && !hasVisor)
                return;

            UniversalRenderingData urd = frameData.Get<UniversalRenderingData>();
            UniversalCameraData camData = frameData.Get<UniversalCameraData>();
            UniversalLightData lightData = frameData.Get<UniversalLightData>();
            if (urd == null || camData == null || lightData == null)
                return;

            RenderTexture refRt = hasAc ? AircraftHudTarget : VisorTarget;
            var depthDesc = new TextureDesc(refRt.width, refRt.height)
            {
                depthBufferBits = DepthBits.Depth24,
                msaaSamples = MSAASamples.None,
                clearBuffer = false,
                name = "NoWarpHudSplitDepth"
            };
            TextureHandle sharedDepth = renderGraph.CreateTexture(depthDesc);

            if (hasAc)
            {
                if (!ReferenceEquals(_cachedAcRt, AircraftHudTarget) || _cachedAcHandle == null)
                {
                    if (_cachedAcHandle != null) _cachedAcHandle.Release();
                    _cachedAcRt = AircraftHudTarget;
                    _cachedAcHandle = RTHandles.Alloc(AircraftHudTarget);
                }
                TextureHandle acColor = renderGraph.ImportTexture(_cachedAcHandle);
                RecordLayerSubPass(renderGraph, "NoWarpAircraftHudSplit", acColor, sharedDepth, AircraftHudLayerMask, urd, camData, lightData);
            }

            if (hasVisor)
            {
                if (!ReferenceEquals(_cachedVisorRt, VisorTarget) || _cachedVisorHandle == null)
                {
                    if (_cachedVisorHandle != null) _cachedVisorHandle.Release();
                    _cachedVisorRt = VisorTarget;
                    _cachedVisorHandle = RTHandles.Alloc(VisorTarget);
                }
                TextureHandle visorColor = renderGraph.ImportTexture(_cachedVisorHandle);
                RecordLayerSubPass(renderGraph, "NoWarpHmdVisorSplit", visorColor, sharedDepth, VisorLayerMask, urd, camData, lightData);
            }

            if (!_loggedActive)
            {
                _loggedActive = true;
                _logInfo?.Invoke($"v0.9.7 HudSplitRenderPass active on '{(camData.camera != null ? camData.camera.name : "null")}': ac={hasAc}(mask=0x{AircraftHudLayerMask:X}) visor={hasVisor}(mask=0x{VisorLayerMask:X}) rt={refRt.width}x{refRt.height}");
            }
        }
    }
}
