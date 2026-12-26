using System;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace Uss;

/// <summary>
/// <c>uss_core.h</c> 的逐项对应。结构布局须与头文件一致。
/// </summary>
internal static unsafe class Native
{
    private const string Library = "uss";
    private const CallingConvention Convention = CallingConvention.Cdecl;

    internal const uint StrictMissing = 1u << 0;
    internal const uint StreamingNoRollback = 1u << 0;
    internal const uint VerifyStructureOnly = 1u << 0;

    // 非法代理对直接报错，不替换成问号后写进文件。
    private static readonly UTF8Encoding Utf8 = new(encoderShouldEmitUTF8Identifier: false, throwOnInvalidBytes: true);

    [StructLayout(LayoutKind.Sequential)]
    internal struct WriterOptions
    {
        internal uint StructSize;
        internal uint Flags;
        internal byte* ContainerMetaJson;
        internal ulong ContainerMetaLength;
        internal fixed byte FileUuid[16];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct ScanOptions
    {
        internal uint StructSize;
        internal uint Flags;
        internal byte* PublicJson;
        internal ulong PublicLength;
        internal byte* PatternJson;
        internal ulong PatternLength;
        internal uint Compression;
        internal uint SubchunkBytes;
        internal uint ShardBytes;
        internal uint StreamTile;
        internal uint ZoneFrames;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct Batch
    {
        internal uint StructSize;
        internal uint GroupCount;
        internal uint ColumnCount;
        internal uint Reserved;
        internal ulong FrameCount;
        internal UssInput* Groups;
        internal UssInput* Columns;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct WriterProgress
    {
        internal uint StructSize;
        internal uint State;
        internal uint Publish;
        internal int ScanIndex;
        internal ulong AcceptedFrames;
        internal ulong CommittedFrames;
        internal ulong CommitSequence;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct FileInfo
    {
        internal uint StructSize;
        internal uint Lifecycle;
        internal uint FileRole;
        internal int FailureCode;
        internal fixed byte FileUuid[16];
        internal fixed byte SourceFileUuid[16];
        internal ulong CommitSequence;
        internal ulong CommittedFileSize;
        internal ulong RootXxh3;
        internal long CreatedUtcNs;
        internal long CommittedUtcNs;
        internal uint RegionCount;
        internal uint ScanGroupCount;
        internal uint ScanCount;
        internal uint CompletedScanCount;
        internal int ActiveScan;
        internal uint RasterCount;
        internal uint BindsSourceContent;
        internal uint FormatMajor;
        internal uint FormatMinor;
        internal fixed byte WriterVersion[32];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct VerifyOptions
    {
        internal uint StructSize;
        internal uint Flags;
        internal uint Intent;
        internal uint Reserved;
        internal IntPtr Progress;
        internal IntPtr ProgressUser;
    }

    [UnmanagedFunctionPointer(Convention)]
    internal delegate int ProgressCallback(IntPtr user, ulong done, ulong total);

    [StructLayout(LayoutKind.Sequential)]
    internal struct ScanInfo
    {
        internal uint StructSize;
        internal uint StorageState;
        internal uint EndStatus;
        internal int EndReasonCode;
        internal ulong FrameCount;
        internal uint EventCount;
        internal uint GroupCount;
        internal uint StreamCount;
        internal uint ColumnCount;
        internal uint PatternCheck;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct GroupInfo
    {
        internal uint StructSize;
        internal uint DataType;
        internal uint ElementSize;
        internal uint StreamCount;
        internal uint FirstStream;
        internal uint SampleCount;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct ColumnInfo
    {
        internal uint StructSize;
        internal uint DataType;
        internal uint ElementSize;
        internal uint Components;
        internal uint Scope;
        internal uint SlotCount;
        internal uint Nullable;
        internal fixed byte Name[64];
        internal fixed byte Role[32];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct WaveRequest
    {
        internal uint StructSize;
        internal uint Flags;
        internal uint Scan;
        internal uint Group;
        internal long* FrameIndices;
        internal ulong FrameStart;
        internal ulong FrameCount;
        internal uint StreamStart;
        internal uint StreamCount;
        internal uint SampleStart;
        internal uint SampleCount;
        internal ulong StagingBudget;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct RasterInfo
    {
        internal uint StructSize;
        internal uint PlaneCount;
        internal uint Height;
        internal uint Width;
        internal uint TileHeight;
        internal uint TileWidth;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct PlaneInfo
    {
        internal uint StructSize;
        internal uint DataType;
        internal uint ElementSize;
        internal uint Components;
        internal int Of;
        internal fixed byte Name[64];
        internal fixed byte Role[32];
    }

    [DllImport(Library, CallingConvention = Convention)]
    internal static extern byte* uss_core_version();
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern byte* uss_core_last_error();

    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_create(byte* path, WriterOptions* options, out WriterHandle writer);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_sidecar_create(byte* path, byte* sourcePath, WriterOptions* options, out WriterHandle writer);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_add_region(WriterHandle writer, byte* json, ulong length, out uint index);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_add_scan_group(WriterHandle writer, byte* json, ulong length, out uint index);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_begin_scan(WriterHandle writer, ScanOptions* options, out uint index);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_append(WriterHandle writer, Batch* batch);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_flush(WriterHandle writer);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_add_raster(WriterHandle writer, byte* json, ulong length, UssInput* planes, uint planeCount, uint compression, out uint index);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_complete_scan(WriterHandle writer, uint endStatus, int reasonCode);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_cancel_empty_scan(WriterHandle writer, int reasonCode);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_seal(WriterHandle writer);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_seal_with_failure(WriterHandle writer, int failureCode);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_progress(WriterHandle writer, WriterProgress* progress);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_writer_close(IntPtr writer);

    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_open(byte* path, uint intent, out ReaderHandle reader);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_refresh(ReaderHandle reader, out int changed);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern void uss_core_reader_close(IntPtr reader);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_file_info(ReaderHandle reader, FileInfo* info);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_scan_info(ReaderHandle reader, uint scan, ScanInfo* info);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_group_info(ReaderHandle reader, uint scan, uint group, GroupInfo* info);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_column_info(ReaderHandle reader, uint scan, uint column, ColumnInfo* info);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_find_column(ReaderHandle reader, uint scan, byte* name, out uint column);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_json(ReaderHandle reader, uint kind, uint index, byte* buffer, ulong capacity, out ulong length);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_read_waves(ReaderHandle reader, WaveRequest* request, void* data, ulong dataLength, uint* valid, ulong validLength);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_read_column(ReaderHandle reader, uint scan, uint column, ulong frameStart, ulong frameCount,
        void* data, ulong dataLength, uint* valid, ulong validLength);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_query_cells(ReaderHandle reader, uint scan, int* min, int* max, UssCellHit* hits, ulong capacity, out ulong count);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_match_sidecar(ReaderHandle mainFile, ReaderHandle sidecar);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_raster_info(ReaderHandle reader, uint raster, RasterInfo* info);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_find_raster(ReaderHandle reader, byte* rasterId, out uint index);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_plane_info(ReaderHandle reader, uint raster, uint plane, PlaneInfo* info);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_reader_read_plane(ReaderHandle reader, uint raster, uint plane, uint rowStart, uint rowCount,
        uint columnStart, uint columnCount, void* data, ulong dataLength);

    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_verify_file(byte* path, VerifyOptions* options, out IntPtr report);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_report_passed(IntPtr report);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern byte* uss_core_report_json(IntPtr report);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern void uss_core_report_free(IntPtr report);
    [DllImport(Library, CallingConvention = Convention)]
    internal static extern int uss_core_repair_seal(byte* path, int failureCode);

    private static bool _versionChecked;

    /// <summary>
    /// 确认加载到的本机库与本绑定配套。<c>0.x</c> 期间次版本不同，结构布局就可能不同，继续调用会读写错误的内存。
    /// </summary>
    internal static void EnsureCompatible()
    {
        if (_versionChecked)
        {
            return;
        }
        if (IntPtr.Size != 8)
        {
            throw new PlatformNotSupportedException("Uss.Core 只支持 64 位进程。.NET Framework 程序请把目标平台设为 x64，或取消“首选 32 位”。");
        }
        string found = Text(uss_core_version());
        Version own = typeof(Native).Assembly.GetName().Version!;
        if (!found.StartsWith($"{own.Major}.{own.Minor}.", StringComparison.Ordinal))
        {
            throw new InvalidOperationException($"加载到的本机库 uss 是 {found}，与 Uss.Core {own.ToString(3)} 不配套。请检查程序目录和系统搜索路径中是否有其他版本的 uss。");
        }
        _versionChecked = true;
    }

    /// <summary>错误码不为 0 时抛出异常。说明文字按线程保存，必须紧跟在失败的调用之后取。</summary>
    internal static void Check(int status)
    {
        if (status != 0)
        {
            throw new UssException((UssStatus)status, Text(uss_core_last_error()));
        }
    }

    /// <summary>以 0 结尾的 UTF-8，用于路径和名称。</summary>
    internal static byte[] ZeroTerminated(string value, string parameter)
    {
        if (value is null)
        {
            throw new ArgumentNullException(parameter);
        }
        if (value.IndexOf('\0') >= 0)
        {
            throw new ArgumentException("不能含有空字符。", parameter);
        }
        return Encode(value + "\0", parameter);
    }

    internal static byte[] Encode(string value, string parameter)
    {
        if (value is null)
        {
            throw new ArgumentNullException(parameter);
        }
        try
        {
            return Utf8.GetBytes(value);
        }
        catch (EncoderFallbackException e)
        {
            throw new ArgumentException("含有不成对的代理字符，无法编码为 UTF-8。", parameter, e);
        }
    }

    internal static string Text(byte* zeroTerminated)
    {
        if (zeroTerminated == null)
        {
            return "";
        }
        int length = 0;
        while (zeroTerminated[length] != 0)
        {
            ++length;
        }
        return Encoding.UTF8.GetString(zeroTerminated, length);
    }

    /// <summary>文件里的 UUID 按 RFC 9562 的字节序保存，<see cref="Guid"/> 的前三段则是小端。</summary>
    internal static Guid ReadUuid(byte* source)
    {
        var b = new byte[16];
        Marshal.Copy((IntPtr)source, b, 0, 16);
        SwapUuid(b);
        return new Guid(b);
    }

    internal static void WriteUuid(Guid value, byte* destination)
    {
        byte[] b = value.ToByteArray();
        SwapUuid(b);
        Marshal.Copy(b, 0, (IntPtr)destination, 16);
    }

    private static void SwapUuid(byte[] b)
    {
        Array.Reverse(b, 0, 4);
        Array.Reverse(b, 4, 2);
        Array.Reverse(b, 6, 2);
    }

    internal static ulong Unsigned(long value, string parameter) =>
        value >= 0 ? (ulong)value : throw new ArgumentOutOfRangeException(parameter, value, "不能为负数。");

    internal static uint Unsigned(int value, string parameter) =>
        value >= 0 ? (uint)value : throw new ArgumentOutOfRangeException(parameter, value, "不能为负数。");
}

/// <summary>
/// 写者句柄。
/// </summary>
internal sealed class WriterHandle : SafeHandle
{
    private int _closed;

    public WriterHandle()
        : base(IntPtr.Zero, ownsHandle: true)
    {
    }

    public override bool IsInvalid => handle == IntPtr.Zero;

    internal int CloseAndGetStatus()
    {
        if (Interlocked.Exchange(ref _closed, 1) != 0)
        {
            return 0;
        }
        IntPtr ptr = handle;
        SetHandleAsInvalid();
        GC.SuppressFinalize(this);
        return ptr == IntPtr.Zero ? 0 : Native.uss_core_writer_close(ptr);
    }

    protected override bool ReleaseHandle()
    {
        if (Interlocked.Exchange(ref _closed, 1) != 0)
        {
            return true;
        }
        _ = Native.uss_core_writer_close(handle);
        return true;
    }
}

/// <summary>
/// 读者句柄。
/// </summary>
internal sealed class ReaderHandle : SafeHandle
{
    public ReaderHandle()
        : base(IntPtr.Zero, ownsHandle: true)
    {
    }

    public override bool IsInvalid => handle == IntPtr.Zero;

    protected override bool ReleaseHandle()
    {
        Native.uss_core_reader_close(handle);
        return true;
    }
}
