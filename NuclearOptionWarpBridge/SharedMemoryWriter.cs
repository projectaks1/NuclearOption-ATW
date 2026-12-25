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
