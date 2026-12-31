using System;
using System.Runtime.InteropServices;
using System.Threading;

namespace NuclearOptionWarpBridge
{
    internal static class NoWarpConstants
    {
        public const string SharedMemoryName = "Local\\NuclearOptionWarpBridge_v1";
        public const string RingSharedMemoryName = "Local\\NuclearOptionWarpBridge_Ring_v5";
        public const uint Magic = 0x4E4F5742u; // "NOWB"
        public const uint Version = 1u;
        public const int ExpectedStructSize = 256;
        public const int RingSlots = 16;
        public const int RingMask = RingSlots - 1;
        public const int ExpectedRingSlotSize = 144;
        public const int ExpectedRingTotalSize = RingSlots * ExpectedRingSlotSize;

        public const uint FlagActive = 1u << 0;
        public const uint FlagCockpit = 1u << 1;
        public const uint FlagHasRb = 1u << 2;
        public const uint FlagHasVel = 1u << 3;
        public const uint FlagOriginShifted = 1u << 4;
        public const uint FlagHeadMoving = 1u << 5;
        public const uint FlagMouseLook = 1u << 6;
        public const uint FlagAllowOverlay = 1u << 7;
        public const uint FlagTrackIr = 1u << 8;

        public const string StatusSharedMemoryName = "Local\\NuclearOptionWarpStatus_v1";
        public const uint StatusMagic = 0x53574F4Eu; // "NOWS"
        public const uint StatusVersion = 1u;
        public const int ExpectedStatusSize = 512;

        public const uint StatusEnabled = 1u << 0;
        public const uint StatusWarping = 1u << 1;
        public const uint StatusOverlayShown = 1u << 2;
        public const uint StatusLatewarpDll = 1u << 3;
        public const uint StatusNgxHooked = 1u << 4;
        public const uint StatusInputAlive = 1u << 5;
        public const uint StatusFgOn = 1u << 6;
        public const uint StatusFourLayer = 1u << 7;
        public const uint StatusCleanWarp = 1u << 8;
        public const uint StatusRtssFallback = 1u << 9;
        public const uint StatusCustomWarp = 1u << 10;
        public const uint StatusRenderHandshake = 1u << 11;
        public const uint StatusStandaloneHost = 1u << 12;
    }

    // Must match _WarpDev\shared\NoWarpTelemetry.h byte-for-byte (256 bytes).
    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    internal unsafe struct NoWarpTelemetryV1
    {
        public uint Seq;                       // offset 0
        public uint Magic;                     // offset 4
        public uint Version;                   // offset 8
        public uint Flags;                     // offset 12

        public long QpcTimestamp;              // offset 16
        public long QpcFrequency;              // offset 24

        public uint FrameIndex;                // offset 32
        public uint OriginEpoch;               // offset 36
        public int CameraMode;                 // offset 40
        public float DeltaTime;                // offset 44

        public fixed float CamPos[3];          // offset 48
        public fixed float CamRot[4];          // offset 60
        public fixed float CamRight[3];        // offset 76
        public fixed float CamUp[3];           // offset 88
        public fixed float CamForward[3];      // offset 100

        public float FovDeg;                   // offset 112
        public float Aspect;                   // offset 116
        public float NearClip;                 // offset 120
        public float FarClip;                  // offset 124

        public fixed float LinearVel[3];       // offset 128
        public fixed float RbAngularVel[3];    // offset 140
        public fixed float CamAngularVel[3];   // offset 152

        public float HeadPanDeg;               // offset 164
        public float HeadTiltDeg;              // offset 168
        public fixed float LastOriginShift[3]; // offset 172

        public ulong HudlessTexPtr;            // offset 184
        public uint HudlessFrame;              // offset 192
        public fixed float Reserved[15];       // offset 196..255
    }

    // Must match _WarpDev\shared\NoWarpTelemetry.h NoWarpFrameSlotV1 byte-for-byte (144 bytes).
    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    internal unsafe struct NoWarpFrameSlotV1
    {
        public uint Seq;                       // offset 0
        public uint FrameIndex;                // offset 4
        public long InputQpc;                  // offset 8
        public long RenderQpc;                 // offset 16
        public float HeadPanDeg;               // offset 24
        public float HeadTiltDeg;              // offset 28
        public float ViewSens;                 // offset 32
        public uint Flags;                     // offset 36
        public ulong HudlessTexPtr;            // offset 40
        public fixed float AircraftRot[4];     // offset 48
        public fixed float CamRot[4];          // offset 64
        public ulong CockpitMaskTexPtr;        // offset 80
        public uint OriginEpoch;               // offset 88
        public uint Pad0;                      // offset 92
        public fixed float CamPos[3];          // offset 96
        public uint Pad1;                      // offset 108
        public ulong PreHudTexPtr;             // offset 112
        public ulong WorldPreCockpitTexPtr;    // offset 120
        public ulong PostWorldHudTexPtr;       // offset 128
        public ulong WorldDepthTexPtr;         // offset 136
    }

    // Must match shared/NoWarpTelemetry.h NoWarpStatusV1 byte-for-byte (512 bytes).
    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    internal unsafe struct NoWarpStatusV1
    {
        public uint Seq;                       // offset 0
        public uint Magic;                     // offset 4
        public uint Version;                   // offset 8
        public uint Flags;                     // offset 12
        public long QpcTimestamp;              // offset 16
        public long QpcFrequency;              // offset 24
        public float GameFps;                  // offset 32
        public float PresentedFps;             // offset 36
        public float RefreshHz;                // offset 40
        public float GpuWorkMs;                // offset 44
        public float GpuWaitMs;                // offset 48
        public float GpuWaitP90Ms;             // offset 52
        public float LateShare;                // offset 56
        public float HudCoverage;              // offset 60
        public float CleanWarpShare;           // offset 64
        public int PresentFpsCap;              // offset 68
        public int CleanWarpMode;              // offset 72
        public int PresentQueuedFrames;        // offset 76
        public int NoBridgeTranslate;          // offset 80
        public int HudPatterns;                // offset 84
        public uint ConfigGeneration;          // offset 88
        public float EdgeBlur;                 // offset 92
        public float LatencyReduction;         // offset 96
        public float NoBridgeMaxHorizonMs;     // offset 100
        public float NoBridgeStrength;         // offset 104
        public uint Pad0;                      // offset 108
        public fixed byte StateText[96];       // offset 112
        public fixed byte IniPathUtf8[260];    // offset 208
        public fixed byte Reserved[44];        // offset 468 -> 512 bytes
    }

    internal struct AtwLiveStatus
    {
        public bool Connected;
        public bool Fresh;
        public uint Flags;
        public float AgeMs;
        public float GameFps;
        public float PresentedFps;
        public float RefreshHz;
        public float GpuWorkMs;
        public float GpuWaitMs;
        public float GpuWaitP90Ms;
        public float LateShare;
        public float HudCoverage;
        public float CleanWarpShare;
        public int PresentFpsCap;
        public int CleanWarpMode;
        public int PresentQueuedFrames;
        public bool NoBridgeTranslate;
        public bool HudPatterns;
        public uint ConfigGeneration;
        public float EdgeBlur;
        public float LatencyReduction;
        public float NoBridgeMaxHorizonMs;
        public float NoBridgeStrength;
        public string StateText;
        public string IniPath;

        public bool Enabled => (Flags & NoWarpConstants.StatusEnabled) != 0;
        public bool Warping => (Flags & NoWarpConstants.StatusWarping) != 0;
        public bool OverlayShown => (Flags & NoWarpConstants.StatusOverlayShown) != 0;
        public bool LatewarpDllLoaded => (Flags & NoWarpConstants.StatusLatewarpDll) != 0;
        public bool NgxHooked => (Flags & NoWarpConstants.StatusNgxHooked) != 0;
        public bool InputHelperAlive => (Flags & NoWarpConstants.StatusInputAlive) != 0;
        public bool FgOn => (Flags & NoWarpConstants.StatusFgOn) != 0;
        public bool FourLayerActive => (Flags & NoWarpConstants.StatusFourLayer) != 0;
        public bool CleanWarpActive => (Flags & NoWarpConstants.StatusCleanWarp) != 0;
        public bool RtssFallback => (Flags & NoWarpConstants.StatusRtssFallback) != 0;
        public bool CustomWarpActive => (Flags & NoWarpConstants.StatusCustomWarp) != 0;
        public bool RenderHandshakeActive => (Flags & NoWarpConstants.StatusRenderHandshake) != 0;
        public bool StandaloneHostActive => (Flags & NoWarpConstants.StatusStandaloneHost) != 0;
    }

    internal sealed unsafe class StatusMemoryReader : IDisposable
    {
        private const uint FileMapRead = 0x0004;

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr OpenFileMappingW(uint dwDesiredAccess, bool bInheritHandle, string lpName);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern IntPtr MapViewOfFile(IntPtr hFileMappingObject, uint dwDesiredAccess, uint dwFileOffsetHigh, uint dwFileOffsetLow, UIntPtr dwNumberOfBytesToMap);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool UnmapViewOfFile(IntPtr lpBaseAddress);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CloseHandle(IntPtr hObject);

        private IntPtr _handle = IntPtr.Zero;
        private IntPtr _view = IntPtr.Zero;
        private long _lastOpenAttemptQpc;
        private long _qpcFreq;

        public StatusMemoryReader()
        {
            SharedMemoryWriter.QueryPerformanceFrequency(out _qpcFreq);
            if (_qpcFreq <= 0) _qpcFreq = 10000000;
        }

        private bool EnsureMapped()
        {
            if (_view != IntPtr.Zero) return true;
            SharedMemoryWriter.QueryPerformanceCounter(out long now);
            if (_lastOpenAttemptQpc != 0 && (double)(now - _lastOpenAttemptQpc) * 1000.0 / _qpcFreq < 500.0)
                return false;
            _lastOpenAttemptQpc = now;

            IntPtr h = OpenFileMappingW(FileMapRead, false, NoWarpConstants.StatusSharedMemoryName);
            if (h == IntPtr.Zero) return false;
            IntPtr v = MapViewOfFile(h, FileMapRead, 0, 0, (UIntPtr)NoWarpConstants.ExpectedStatusSize);
            if (v == IntPtr.Zero)
            {
                CloseHandle(h);
                return false;
            }
            _handle = h;
            _view = v;
            return true;
        }

        private static string DecodeUtf8(byte* ptr, int maxLen)
        {
            int len = 0;
            while (len < maxLen && ptr[len] != 0) len++;
            if (len == 0) return string.Empty;
            byte[] buf = new byte[len];
            Marshal.Copy((IntPtr)ptr, buf, 0, len);
            return System.Text.Encoding.UTF8.GetString(buf);
        }

        public bool TryRead(out AtwLiveStatus status)
        {
            status = default;
            if (!EnsureMapped()) return false;

            byte* src = (byte*)_view.ToPointer();
            NoWarpStatusV1 tmp = default;
            bool ok = false;
            for (int attempt = 0; attempt < 6; attempt++)
            {
                uint s1 = *(uint*)src;
                Thread.MemoryBarrier();
                if (s1 == 0 || (s1 & 1u) != 0) continue;

                byte* dst = (byte*)&tmp;
                Buffer.MemoryCopy(src, dst, NoWarpConstants.ExpectedStatusSize, NoWarpConstants.ExpectedStatusSize);
                Thread.MemoryBarrier();

                uint s2 = *(uint*)src;
                if (s1 == s2)
                {
                    ok = true;
                    break;
                }
            }

            if (!ok || tmp.Magic != NoWarpConstants.StatusMagic || tmp.Version != NoWarpConstants.StatusVersion)
                return false;

            SharedMemoryWriter.QueryPerformanceCounter(out long now);
            double ageMs = 0.0;
            if (tmp.QpcTimestamp > 0 && tmp.QpcFrequency > 0)
            {
                if (tmp.QpcFrequency == _qpcFreq)
                    ageMs = (double)(now - tmp.QpcTimestamp) * 1000.0 / _qpcFreq;
                else
                    ageMs = ((double)now / _qpcFreq - (double)tmp.QpcTimestamp / tmp.QpcFrequency) * 1000.0;
            }

            status.Connected = true;
            status.AgeMs = (float)Math.Max(0.0, ageMs);
            status.Fresh = ageMs <= 3000.0;
            status.Flags = tmp.Flags;
            status.GameFps = tmp.GameFps;
            status.PresentedFps = tmp.PresentedFps;
            status.RefreshHz = tmp.RefreshHz;
            status.GpuWorkMs = tmp.GpuWorkMs;
            status.GpuWaitMs = tmp.GpuWaitMs;
            status.GpuWaitP90Ms = tmp.GpuWaitP90Ms;
            status.LateShare = tmp.LateShare;
            status.HudCoverage = tmp.HudCoverage;
            status.CleanWarpShare = tmp.CleanWarpShare;
            status.PresentFpsCap = tmp.PresentFpsCap;
            status.CleanWarpMode = tmp.CleanWarpMode;
            status.PresentQueuedFrames = tmp.PresentQueuedFrames;
            status.NoBridgeTranslate = tmp.NoBridgeTranslate != 0;
            status.HudPatterns = tmp.HudPatterns != 0;
            status.ConfigGeneration = tmp.ConfigGeneration;
            status.EdgeBlur = tmp.EdgeBlur;
            status.LatencyReduction = tmp.LatencyReduction;
            status.NoBridgeMaxHorizonMs = tmp.NoBridgeMaxHorizonMs;
            status.NoBridgeStrength = tmp.NoBridgeStrength;
            status.StateText = DecodeUtf8(tmp.StateText, 96);
            status.IniPath = DecodeUtf8(tmp.IniPathUtf8, 260);
            return true;
        }

        public void Dispose()
        {
            if (_view != IntPtr.Zero)
            {
                UnmapViewOfFile(_view);
                _view = IntPtr.Zero;
            }
            if (_handle != IntPtr.Zero)
            {
                CloseHandle(_handle);
                _handle = IntPtr.Zero;
            }
        }
    }

    internal sealed unsafe class SharedMemoryWriter : IDisposable
    {
        private static readonly IntPtr InvalidHandleValue = new IntPtr(-1);
        private const uint PageReadWrite = 0x04;
        private const uint FileMapAllAccess = 0x000F001F;

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr CreateFileMappingW(
            IntPtr hFile,
            IntPtr lpFileMappingAttributes,
            uint flProtect,
            uint dwMaximumSizeHigh,
            uint dwMaximumSizeLow,
            string lpName);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern IntPtr MapViewOfFile(
            IntPtr hFileMappingObject,
            uint dwDesiredAccess,
            uint dwFileOffsetHigh,
            uint dwFileOffsetLow,
            UIntPtr dwNumberOfBytesToMap);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool UnmapViewOfFile(IntPtr lpBaseAddress);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        private static extern bool CloseHandle(IntPtr hObject);

        [DllImport("kernel32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool QueryPerformanceCounter(out long lpPerformanceCount);

        [DllImport("kernel32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool QueryPerformanceFrequency(out long lpFrequency);

        private IntPtr _mappingHandle = IntPtr.Zero;
        private IntPtr _viewPtr = IntPtr.Zero;
        private IntPtr _ringMappingHandle = IntPtr.Zero;
        private IntPtr _ringViewPtr = IntPtr.Zero;
        private uint _seq = 0;
        private readonly uint[] _ringSeqs = new uint[NoWarpConstants.RingSlots];
        private readonly long _qpcFrequency;

        public bool IsOpen => _viewPtr != IntPtr.Zero;
        public long QpcFrequency => _qpcFrequency;

        public SharedMemoryWriter()
        {
            if (QueryPerformanceFrequency(out long freq) && freq > 0)
            {
                _qpcFrequency = freq;
            }
            else
            {
                _qpcFrequency = 10000000L;
            }
        }

        public bool Open(out string error)
        {
            error = null;
            int structSize = Marshal.SizeOf(typeof(NoWarpTelemetryV1));
            if (structSize != NoWarpConstants.ExpectedStructSize)
            {
                error = $"NoWarpTelemetryV1 size mismatch: got {structSize}, expected {NoWarpConstants.ExpectedStructSize}.";
                return false;
            }

            _mappingHandle = CreateFileMappingW(
                InvalidHandleValue,
                IntPtr.Zero,
                PageReadWrite,
                0,
                (uint)NoWarpConstants.ExpectedStructSize,
                NoWarpConstants.SharedMemoryName);

            if (_mappingHandle == IntPtr.Zero)
            {
                int winErr = Marshal.GetLastWin32Error();
                error = $"CreateFileMappingW failed (Win32 error {winErr}).";
                return false;
            }

            _viewPtr = MapViewOfFile(
                _mappingHandle,
                FileMapAllAccess,
                0,
                0,
                (UIntPtr)NoWarpConstants.ExpectedStructSize);

            if (_viewPtr == IntPtr.Zero)
            {
                int winErr = Marshal.GetLastWin32Error();
                CloseHandle(_mappingHandle);
                _mappingHandle = IntPtr.Zero;
                error = $"MapViewOfFile failed (Win32 error {winErr}).";
                return false;
            }

            // Clear mapping to zero on open.
            byte* dst = (byte*)_viewPtr.ToPointer();
            for (int i = 0; i < NoWarpConstants.ExpectedStructSize; i++)
            {
                dst[i] = 0;
            }

            // V6.2: Open optional 16-slot per-frame ring buffer for exact frame-index pairing.
            if (Marshal.SizeOf(typeof(NoWarpFrameSlotV1)) == NoWarpConstants.ExpectedRingSlotSize)
            {
                _ringMappingHandle = CreateFileMappingW(
                    InvalidHandleValue,
                    IntPtr.Zero,
                    PageReadWrite,
                    0,
                    (uint)NoWarpConstants.ExpectedRingTotalSize,
                    NoWarpConstants.RingSharedMemoryName);
                if (_ringMappingHandle != IntPtr.Zero)
                {
                    _ringViewPtr = MapViewOfFile(
                        _ringMappingHandle,
                        FileMapAllAccess,
                        0,
                        0,
                        (UIntPtr)NoWarpConstants.ExpectedRingTotalSize);
                    if (_ringViewPtr != IntPtr.Zero)
                    {
                        byte* rdst = (byte*)_ringViewPtr.ToPointer();
                        for (int i = 0; i < NoWarpConstants.ExpectedRingTotalSize; i++)
                            rdst[i] = 0;
                    }
                    else
                    {
                        CloseHandle(_ringMappingHandle);
                        _ringMappingHandle = IntPtr.Zero;
                    }
                }
            }

            return true;
        }

        public void WriteRingSlot(ref NoWarpFrameSlotV1 slot)
        {
            if (_ringViewPtr == IntPtr.Zero)
                return;

            int idx = (int)(slot.FrameIndex & NoWarpConstants.RingMask);
            byte* dst = (byte*)_ringViewPtr.ToPointer() + (idx * NoWarpConstants.ExpectedRingSlotSize);
            uint oddSeq = _ringSeqs[idx] | 1u;
            uint evenSeq = oddSeq + 1u;

            *(uint*)dst = oddSeq;
            Thread.MemoryBarrier();

            fixed (NoWarpFrameSlotV1* srcStruct = &slot)
            {
                byte* src = (byte*)srcStruct;
                Buffer.MemoryCopy(
                    src + sizeof(uint),
                    dst + sizeof(uint),
                    NoWarpConstants.ExpectedRingSlotSize - sizeof(uint),
                    NoWarpConstants.ExpectedRingSlotSize - sizeof(uint));
            }

            Thread.MemoryBarrier();
            *(uint*)dst = evenSeq;
            _ringSeqs[idx] = evenSeq;
        }

        public void Write(ref NoWarpTelemetryV1 data)
        {
            if (_viewPtr == IntPtr.Zero)
                return;

            byte* dst = (byte*)_viewPtr.ToPointer();
            uint oddSeq = _seq | 1u;
            uint evenSeq = oddSeq + 1u;

            // Mark write in progress (odd seq).
            *(uint*)dst = oddSeq;
            Thread.MemoryBarrier();

            // Copy payload bytes [4..255].
            fixed (NoWarpTelemetryV1* srcStruct = &data)
            {
                byte* src = (byte*)srcStruct;
                Buffer.MemoryCopy(
                    src + sizeof(uint),
                    dst + sizeof(uint),
                    NoWarpConstants.ExpectedStructSize - sizeof(uint),
                    NoWarpConstants.ExpectedStructSize - sizeof(uint));
            }

            Thread.MemoryBarrier();
            // Publish completed snapshot (even seq).
            *(uint*)dst = evenSeq;
            _seq = evenSeq;
        }

        public void Dispose()
        {
            if (_ringViewPtr != IntPtr.Zero)
            {
                UnmapViewOfFile(_ringViewPtr);
                _ringViewPtr = IntPtr.Zero;
            }

            if (_ringMappingHandle != IntPtr.Zero)
            {
                CloseHandle(_ringMappingHandle);
                _ringMappingHandle = IntPtr.Zero;
            }

            if (_viewPtr != IntPtr.Zero)
            {
                UnmapViewOfFile(_viewPtr);
                _viewPtr = IntPtr.Zero;
            }

            if (_mappingHandle != IntPtr.Zero)
            {
                CloseHandle(_mappingHandle);
                _mappingHandle = IntPtr.Zero;
            }
        }
    }
}
