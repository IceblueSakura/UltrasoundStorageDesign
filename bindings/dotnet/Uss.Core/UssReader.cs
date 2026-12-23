using System;
using System.Text;

namespace Uss;

/// <summary>
/// 要读哪些波形。
/// </summary>
public sealed class UssWaveRequest
{
    /// <summary>
    /// 读一段连续帧。
    /// </summary>
    /// <param name="scan">Scan 序号。</param>
    /// <param name="group">流组序号。</param>
    /// <param name="frameStart">起始帧。</param>
    /// <param name="frameCount">帧数。</param>
    public UssWaveRequest(int scan, int group, long frameStart, long frameCount) =>
        (Scan, Group, FrameStart, FrameCount) = (scan, group, frameStart, frameCount);

    /// <summary>
    /// 读一组离散帧，保持顺序和重复。
    /// </summary>
    /// <param name="scan">Scan 序号。</param>
    /// <param name="group">流组序号。</param>
    /// <param name="frameIndices">帧号清单。</param>
    public UssWaveRequest(int scan, int group, long[] frameIndices)
    {
        (Scan, Group) = (scan, group);
        FrameIndices = frameIndices ?? throw new ArgumentNullException(nameof(frameIndices));
        FrameCount = frameIndices.Length;
    }

    /// <summary>Scan 序号。</summary>
    public int Scan { get; }

    /// <summary>流组序号。</summary>
    public int Group { get; }

    /// <summary>起始帧，给出离散帧清单时不用。</summary>
    public long FrameStart { get; }

    /// <summary>帧数。</summary>
    public long FrameCount { get; }

    /// <summary>离散帧清单，连续读取时为空。</summary>
    public long[]? FrameIndices { get; }

    /// <summary>组内第一路。</summary>
    public int StreamStart { get; set; }

    /// <summary>读几路，不给出表示读到本组最后一路。</summary>
    public int? StreamCount { get; set; }

    /// <summary>第一个样本。</summary>
    public int SampleStart { get; set; }

    /// <summary>读几个样本，不给出表示读到末尾。</summary>
    public int? SampleCount { get; set; }

    /// <summary>可用的暂存字节数，0 取默认的 128 MiB。</summary>
    public long StagingBudget { get; set; }

    /// <summary>允许边解码边写目标，不受暂存预算限制。出错时目标可能已被部分改写，整次结果作废。</summary>
    public bool StreamingWithoutRollback { get; set; }
}

/// <summary>
/// 读取采集主文件或旁路文件。
/// </summary>
/// <remarks>
/// 读者固定在打开或上次刷新时的提交上。同一个读者不能被多个线程同时使用，并行读取时每个线程各开一个。
/// </remarks>
public sealed unsafe class UssReader : IDisposable
{
    private readonly ReaderHandle _handle;

    private UssReader(ReaderHandle handle) => _handle = handle;

    /// <summary>
    /// 打开文件。
    /// </summary>
    /// <param name="path">文件路径。</param>
    /// <param name="intent">接受哪些状态的文件。</param>
    /// <returns>读者。</returns>
    public static UssReader Open(string path, UssOpenIntent intent = UssOpenIntent.SealedOnly)
    {
        Native.EnsureCompatible();
        fixed (byte* p = Native.ZeroTerminated(path, nameof(path)))
        {
            Native.Check(Native.uss_core_reader_open(p, Native.Unsigned((int)intent, nameof(intent)), out ReaderHandle handle));
            return new UssReader(handle);
        }
    }

    /// <summary>
    /// 换到最新提交，失败时原视图不变。
    /// </summary>
    /// <returns>是否有新的提交。</returns>
    public bool Refresh()
    {
        Native.Check(Native.uss_core_reader_refresh(_handle, out int changed));
        return changed != 0;
    }

    /// <summary>
    /// 文件级信息。
    /// </summary>
    /// <returns>当前提交的信息。</returns>
    public UssFileInfo GetFileInfo()
    {
        var info = new Native.FileInfo { StructSize = (uint)sizeof(Native.FileInfo) };
        Native.Check(Native.uss_core_reader_file_info(_handle, &info));
        return new UssFileInfo(ref info);
    }

    /// <summary>
    /// 一个 Scan 的信息。
    /// </summary>
    /// <param name="scan">Scan 序号。</param>
    /// <returns>当前提交中的信息。</returns>
    public UssScanInfo GetScanInfo(int scan)
    {
        var info = new Native.ScanInfo { StructSize = (uint)sizeof(Native.ScanInfo) };
        Native.Check(Native.uss_core_reader_scan_info(_handle, Native.Unsigned(scan, nameof(scan)), &info));
        return new UssScanInfo(info);
    }

    /// <summary>
    /// 一个流组的信息。
    /// </summary>
    /// <param name="scan">Scan 序号。</param>
    /// <param name="group">流组序号。</param>
    /// <returns>流组信息。</returns>
    public UssGroupInfo GetGroupInfo(int scan, int group)
    {
        var info = new Native.GroupInfo { StructSize = (uint)sizeof(Native.GroupInfo) };
        Native.Check(Native.uss_core_reader_group_info(_handle, Native.Unsigned(scan, nameof(scan)), Native.Unsigned(group, nameof(group)), &info));
        return new UssGroupInfo(info);
    }

    /// <summary>
    /// 一列的信息。
    /// </summary>
    /// <param name="scan">Scan 序号。</param>
    /// <param name="column">列序号。</param>
    /// <returns>列信息。</returns>
    public UssColumnInfo GetColumnInfo(int scan, int column)
    {
        var info = new Native.ColumnInfo { StructSize = (uint)sizeof(Native.ColumnInfo) };
        Native.Check(Native.uss_core_reader_column_info(_handle, Native.Unsigned(scan, nameof(scan)), Native.Unsigned(column, nameof(column)), &info));
        return new UssColumnInfo(ref info);
    }

    /// <summary>
    /// 按名称找列，不存在时报 <see cref="UssStatus.NotFound"/>。
    /// </summary>
    /// <param name="scan">Scan 序号。</param>
    /// <param name="name">列名。</param>
    /// <returns>列序号。</returns>
    public int FindColumn(int scan, string name)
    {
        fixed (byte* p = Native.ZeroTerminated(name, nameof(name)))
        {
            Native.Check(Native.uss_core_reader_find_column(_handle, Native.Unsigned(scan, nameof(scan)), p, out uint column));
            return (int)column;
        }
    }

    /// <summary>
    /// 导出原样保存的 JSON。
    /// </summary>
    /// <param name="kind">哪一种。</param>
    /// <param name="index">对象序号。</param>
    /// <returns>JSON 全文。</returns>
    public string GetJson(UssJsonKind kind, int index = 0)
    {
        uint k = Native.Unsigned((int)kind, nameof(kind)), i = Native.Unsigned(index, nameof(index));
        Native.Check(Native.uss_core_reader_json(_handle, k, i, null, 0, out ulong length));
        var bytes = new byte[checked((int)length)];
        fixed (byte* p = bytes)
        {
            Native.Check(Native.uss_core_reader_json(_handle, k, i, p, length, out _));
        }
        return Encoding.UTF8.GetString(bytes);
    }

    /// <summary>
    /// 读波形到调用方的内存，排列为 [请求帧][所选流][所选样本]。默认失败时目标不变。
    /// </summary>
    /// <param name="request">读哪些波形。</param>
    /// <param name="data">目标地址。</param>
    /// <param name="dataLength">目标字节数，须与结果大小相等。</param>
    /// <param name="valid">有效位目标，为零表示不需要。每个请求帧给出整组的位，流号不重新编号。</param>
    /// <param name="validLength">有效位目标字节数。</param>
    public void ReadWaves(UssWaveRequest request, IntPtr data, long dataLength, IntPtr valid = default, long validLength = 0)
    {
        if (request is null)
        {
            throw new ArgumentNullException(nameof(request));
        }
        ReadWaves(request, GetGroupInfo(request.Scan, request.Group), (void*)data, Native.Unsigned(dataLength, nameof(dataLength)),
            (uint*)valid, Native.Unsigned(validLength, nameof(validLength)));
    }

    /// <summary>
    /// 读波形到调用方的内存，规则同上。
    /// </summary>
    /// <typeparam name="T">样本类型，须与流组一致；用 <see cref="byte"/> 可以按原始字节读任何类型。</typeparam>
    /// <param name="request">读哪些波形。</param>
    /// <param name="data">目标，长度须与结果相等。</param>
    /// <param name="valid">有效位目标，为空表示不需要。</param>
    public void ReadWaves<T>(UssWaveRequest request, Span<T> data, Span<uint> valid = default)
        where T : unmanaged
    {
        if (request is null)
        {
            throw new ArgumentNullException(nameof(request));
        }
        UssGroupInfo info = GetGroupInfo(request.Scan, request.Group);
        EnsureType<T>(info.DataType);
        fixed (T* d = data)
        fixed (uint* v = valid)
        {
            ReadWaves(request, info, d, (ulong)((long)data.Length * sizeof(T)), v, (ulong)((long)valid.Length * sizeof(uint)));
        }
    }

    private void ReadWaves(UssWaveRequest request, UssGroupInfo info, void* data, ulong dataLength, uint* valid, ulong validLength)
    {
        fixed (long* frames = request.FrameIndices)
        {
            // 空清单的地址为零，本库会把它当作连续读取 0 帧，结果相同。
            var native = new Native.WaveRequest
            {
                StructSize = (uint)sizeof(Native.WaveRequest),
                Flags = request.StreamingWithoutRollback ? Native.StreamingNoRollback : 0,
                Scan = Native.Unsigned(request.Scan, nameof(request)),
                Group = Native.Unsigned(request.Group, nameof(request)),
                FrameIndices = frames,
                FrameStart = Native.Unsigned(request.FrameStart, nameof(request)),
                FrameCount = Native.Unsigned(request.FrameCount, nameof(request)),
                StreamStart = Native.Unsigned(request.StreamStart, nameof(request)),
                StreamCount = Native.Unsigned(request.StreamCount ?? Rest(info.StreamCount, request.StreamStart), nameof(request)),
                SampleStart = Native.Unsigned(request.SampleStart, nameof(request)),
                SampleCount = Native.Unsigned(request.SampleCount ?? Rest(info.SampleCount, request.SampleStart), nameof(request)),
                StagingBudget = Native.Unsigned(request.StagingBudget, nameof(request)),
            };
            Native.Check(Native.uss_core_reader_read_waves(_handle, &native, data, dataLength, valid, validLength));
        }
    }

    private static int Rest(int total, int start) => Math.Max(0, total - Math.Max(0, start));

    /// <summary>
    /// 读一列的连续帧到调用方的内存，排列为 [帧][格][分量]。失败时目标不变。
    /// </summary>
    /// <param name="scan">Scan 序号。</param>
    /// <param name="column">列序号。</param>
    /// <param name="frameStart">起始帧。</param>
    /// <param name="frameCount">帧数。</param>
    /// <param name="data">目标地址。</param>
    /// <param name="dataLength">目标字节数，须与结果大小相等。</param>
    /// <param name="valid">有效位目标，为零表示不需要。</param>
    /// <param name="validLength">有效位目标字节数。</param>
    public void ReadColumn(int scan, int column, long frameStart, long frameCount, IntPtr data, long dataLength, IntPtr valid = default, long validLength = 0) =>
        Native.Check(Native.uss_core_reader_read_column(_handle, Native.Unsigned(scan, nameof(scan)), Native.Unsigned(column, nameof(column)),
            Native.Unsigned(frameStart, nameof(frameStart)), Native.Unsigned(frameCount, nameof(frameCount)),
            (void*)data, Native.Unsigned(dataLength, nameof(dataLength)), (uint*)valid, Native.Unsigned(validLength, nameof(validLength))));

    /// <summary>
    /// 读一列的连续帧，规则同上。
    /// </summary>
    /// <typeparam name="T">元素类型，须与列一致；用 <see cref="byte"/> 可以按原始字节读任何类型。</typeparam>
    /// <param name="scan">Scan 序号。</param>
    /// <param name="column">列序号。</param>
    /// <param name="frameStart">起始帧。</param>
    /// <param name="frameCount">帧数。</param>
    /// <param name="data">目标，长度须与结果相等。</param>
    /// <param name="valid">有效位目标，为空表示不需要。</param>
    public void ReadColumn<T>(int scan, int column, long frameStart, long frameCount, Span<T> data, Span<uint> valid = default)
        where T : unmanaged
    {
        EnsureType<T>(GetColumnInfo(scan, column).DataType);
        fixed (T* d = data)
        fixed (uint* v = valid)
        {
            ReadColumn(scan, column, frameStart, frameCount, (IntPtr)d, (long)data.Length * sizeof(T), (IntPtr)v, (long)valid.Length * sizeof(uint));
        }
    }

    /// <summary>
    /// 找出网格坐标落在闭区间内的全部记录，按帧、流升序，不挑选代表。
    /// </summary>
    /// <param name="scan">Scan 序号。</param>
    /// <param name="min">各轴下限，一到三项，个数与网格轴数一致。</param>
    /// <param name="max">各轴上限，个数同下限。</param>
    /// <returns>全部命中。</returns>
    public UssCellHit[] QueryCells(int scan, ReadOnlySpan<int> min, ReadOnlySpan<int> max)
    {
        if (min.Length is < 1 or > 3 || max.Length != min.Length)
        {
            throw new ArgumentException("上下限须有一到三项且个数相同。", nameof(max));
        }
        uint s = Native.Unsigned(scan, nameof(scan));
        int* low = stackalloc int[3], high = stackalloc int[3];
        for (int i = 0; i < 3; ++i)
        {
            low[i] = i < min.Length ? min[i] : 0;
            high[i] = i < max.Length ? max[i] : 0;
        }
        Native.Check(Native.uss_core_reader_query_cells(_handle, s, low, high, null, 0, out ulong count));
        var hits = new UssCellHit[checked((int)count)];
        if (hits.Length > 0)
        {
            fixed (UssCellHit* h = hits)
            {
                Native.Check(Native.uss_core_reader_query_cells(_handle, s, low, high, h, count, out _));
            }
        }
        return hits;
    }

    /// <summary>
    /// 核对旁路属于这个主文件，不符时报 <see cref="UssStatus.SidecarMismatch"/>。
    /// </summary>
    /// <param name="sidecar">旁路文件的读者。</param>
    public void MatchSidecar(UssReader sidecar)
    {
        if (sidecar is null)
        {
            throw new ArgumentNullException(nameof(sidecar));
        }
        Native.Check(Native.uss_core_reader_match_sidecar(_handle, sidecar._handle));
    }

    /// <summary>
    /// 一张派生图的信息。
    /// </summary>
    /// <param name="raster">派生图序号。</param>
    /// <returns>派生图信息。</returns>
    public UssRasterInfo GetRasterInfo(int raster)
    {
        var info = new Native.RasterInfo { StructSize = (uint)sizeof(Native.RasterInfo) };
        Native.Check(Native.uss_core_reader_raster_info(_handle, Native.Unsigned(raster, nameof(raster)), &info));
        return new UssRasterInfo(info);
    }

    /// <summary>
    /// 按标识找派生图，不存在时报 <see cref="UssStatus.NotFound"/>。
    /// </summary>
    /// <param name="rasterId">派生图标识。</param>
    /// <returns>派生图序号。</returns>
    public int FindRaster(string rasterId)
    {
        fixed (byte* p = Native.ZeroTerminated(rasterId, nameof(rasterId)))
        {
            Native.Check(Native.uss_core_reader_find_raster(_handle, p, out uint index));
            return (int)index;
        }
    }

    /// <summary>
    /// 一个平面的信息。
    /// </summary>
    /// <param name="raster">派生图序号。</param>
    /// <param name="plane">平面序号。</param>
    /// <returns>平面信息。</returns>
    public UssPlaneInfo GetPlaneInfo(int raster, int plane)
    {
        var info = new Native.PlaneInfo { StructSize = (uint)sizeof(Native.PlaneInfo) };
        Native.Check(Native.uss_core_reader_plane_info(_handle, Native.Unsigned(raster, nameof(raster)), Native.Unsigned(plane, nameof(plane)), &info));
        return new UssPlaneInfo(ref info);
    }

    /// <summary>
    /// 读平面的一个矩形，排列为 [行][列][分量]。失败时目标不变。
    /// </summary>
    /// <typeparam name="T">元素类型，须与平面一致；用 <see cref="byte"/> 可以按原始字节读任何类型。</typeparam>
    /// <param name="raster">派生图序号。</param>
    /// <param name="plane">平面序号。</param>
    /// <param name="rowStart">起始行。</param>
    /// <param name="rowCount">行数。</param>
    /// <param name="columnStart">起始列。</param>
    /// <param name="columnCount">列数。</param>
    /// <param name="data">目标，长度须与结果相等。</param>
    public void ReadPlane<T>(int raster, int plane, int rowStart, int rowCount, int columnStart, int columnCount, Span<T> data)
        where T : unmanaged
    {
        EnsureType<T>(GetPlaneInfo(raster, plane).DataType);
        fixed (T* d = data)
        {
            Native.Check(Native.uss_core_reader_read_plane(_handle, Native.Unsigned(raster, nameof(raster)), Native.Unsigned(plane, nameof(plane)),
                Native.Unsigned(rowStart, nameof(rowStart)), Native.Unsigned(rowCount, nameof(rowCount)),
                Native.Unsigned(columnStart, nameof(columnStart)), Native.Unsigned(columnCount, nameof(columnCount)), d, (ulong)((long)data.Length * sizeof(T))));
        }
    }

    /// <summary>
    /// 关闭文件。
    /// </summary>
    public void Dispose() => _handle.Dispose();

    // 长度恰好相同时，本库看不出 T 与文件里的类型不符，因此在这里核对。
    private static void EnsureType<T>(UssDataType actual)
    {
        Type t = typeof(T);
        bool matches = t == typeof(byte) || actual switch
        {
            UssDataType.Int8 => t == typeof(sbyte),
            UssDataType.Int16 => t == typeof(short),
            UssDataType.UInt16 => t == typeof(ushort),
            UssDataType.Int32 => t == typeof(int),
            UssDataType.UInt32 => t == typeof(uint),
            UssDataType.Int64 => t == typeof(long),
            UssDataType.UInt64 => t == typeof(ulong),
            UssDataType.Single => t == typeof(float),
            UssDataType.Double => t == typeof(double),
            _ => false,
        };
        if (!matches)
        {
            throw new ArgumentException($"文件中的类型是 {actual}，不能读成 {t.Name}。", nameof(T));
        }
    }
}
