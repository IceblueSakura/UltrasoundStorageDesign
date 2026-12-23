using System;
using System.Runtime.InteropServices;

namespace Uss;

/// <summary>
/// 文件级信息，对应读者当前固定的那次提交。
/// </summary>
public readonly struct UssFileInfo
{
    internal unsafe UssFileInfo(ref Native.FileInfo f)
    {
        Lifecycle = (UssLifecycle)f.Lifecycle;
        FileRole = (UssFileRole)f.FileRole;
        FailureCode = f.FailureCode;
        fixed (byte* own = f.FileUuid, source = f.SourceFileUuid, writer = f.WriterVersion)
        {
            FileUuid = Native.ReadUuid(own);
            SourceFileUuid = Native.ReadUuid(source);
            WriterVersion = Native.Text(writer);
        }
        FormatVersion = new Version(checked((int)f.FormatMajor), checked((int)f.FormatMinor));
        CommitSequence = checked((long)f.CommitSequence);
        CommittedFileSize = checked((long)f.CommittedFileSize);
        ContentFingerprint = f.RootXxh3;
        CreatedUtcNanoseconds = f.CreatedUtcNs;
        CommittedUtcNanoseconds = f.CommittedUtcNs;
        RegionCount = checked((int)f.RegionCount);
        ScanGroupCount = checked((int)f.ScanGroupCount);
        ScanCount = checked((int)f.ScanCount);
        CompletedScanCount = checked((int)f.CompletedScanCount);
        ActiveScan = f.ActiveScan;
        RasterCount = checked((int)f.RasterCount);
        BindsSourceContent = f.BindsSourceContent != 0;
    }

    /// <summary>是否已封存。</summary>
    public UssLifecycle Lifecycle { get; }

    /// <summary>主文件或旁路。</summary>
    public UssFileRole FileRole { get; }

    /// <summary>失败封存时写入的错误码。</summary>
    public int FailureCode { get; }

    /// <summary>文件标识。</summary>
    public Guid FileUuid { get; }

    /// <summary>旁路所指主文件的标识，主文件为空值。</summary>
    public Guid SourceFileUuid { get; }

    /// <summary>提交序号。</summary>
    public long CommitSequence { get; }

    /// <summary>已提交的字节数，物理文件可能更长。</summary>
    public long CommittedFileSize { get; }

    /// <summary>目录根的摘要，内容相同则相同。</summary>
    public ulong ContentFingerprint { get; }

    /// <summary>建立时间，自 1970-01-01 UTC 起的纳秒数。</summary>
    public long CreatedUtcNanoseconds { get; }

    /// <summary>最近一次提交的时间，自 1970-01-01 UTC 起的纳秒数。</summary>
    public long CommittedUtcNanoseconds { get; }

    /// <summary>区域数。</summary>
    public int RegionCount { get; }

    /// <summary>拼接组数。</summary>
    public int ScanGroupCount { get; }

    /// <summary>Scan 数，含已取消的。</summary>
    public int ScanCount { get; }

    /// <summary>已完成的 Scan 数。</summary>
    public int CompletedScanCount { get; }

    /// <summary>活动 Scan 的序号，没有则为 -1。</summary>
    public int ActiveScan { get; }

    /// <summary>派生图数。</summary>
    public int RasterCount { get; }

    /// <summary>旁路是否绑定了主文件封存后的内容；没有绑定时只按文件标识配对。</summary>
    public bool BindsSourceContent { get; }

    /// <summary>文件格式的版本。</summary>
    public Version FormatVersion { get; }

    /// <summary>最近一次提交所用的库，仅供查看。</summary>
    public string WriterVersion { get; }
}

/// <summary>
/// 一个 Scan 的信息。
/// </summary>
public readonly struct UssScanInfo
{
    internal UssScanInfo(in Native.ScanInfo s)
    {
        StorageState = (UssStorageState)s.StorageState;
        EndStatus = (UssEndStatus)s.EndStatus;
        EndReasonCode = s.EndReasonCode;
        FrameCount = checked((long)s.FrameCount);
        EventCount = checked((int)s.EventCount);
        GroupCount = checked((int)s.GroupCount);
        StreamCount = checked((int)s.StreamCount);
        ColumnCount = checked((int)s.ColumnCount);
        PatternCheck = (UssPatternCheck)s.PatternCheck;
    }

    /// <summary>存储状态。</summary>
    public UssStorageState StorageState { get; }

    /// <summary>结束原因。</summary>
    public UssEndStatus EndStatus { get; }

    /// <summary>调用方自定义的原因码。</summary>
    public int EndReasonCode { get; }

    /// <summary>帧数。</summary>
    public long FrameCount { get; }

    /// <summary>每帧的发射次数。</summary>
    public int EventCount { get; }

    /// <summary>流组数。</summary>
    public int GroupCount { get; }

    /// <summary>全部流组的流数之和。</summary>
    public int StreamCount { get; }

    /// <summary>列数。</summary>
    public int ColumnCount { get; }

    /// <summary>专属定义是否核对过。</summary>
    public UssPatternCheck PatternCheck { get; }
}

/// <summary>
/// 一个流组的信息。
/// </summary>
public readonly struct UssGroupInfo
{
    internal UssGroupInfo(in Native.GroupInfo g)
    {
        DataType = (UssDataType)g.DataType;
        ElementSize = checked((int)g.ElementSize);
        StreamCount = checked((int)g.StreamCount);
        FirstStream = checked((int)g.FirstStream);
        SampleCount = checked((int)g.SampleCount);
    }

    /// <summary>样本类型。</summary>
    public UssDataType DataType { get; }

    /// <summary>一个样本的字节数。</summary>
    public int ElementSize { get; }

    /// <summary>流数。</summary>
    public int StreamCount { get; }

    /// <summary>本组第 0 路的全局流号。</summary>
    public int FirstStream { get; }

    /// <summary>每路样本数。</summary>
    public int SampleCount { get; }

    /// <summary>每帧有效位占几个 32 位字。</summary>
    public int ValidWordsPerFrame => (StreamCount + 31) / 32;
}

/// <summary>
/// 一列的信息。
/// </summary>
public readonly struct UssColumnInfo
{
    internal unsafe UssColumnInfo(ref Native.ColumnInfo c)
    {
        DataType = (UssDataType)c.DataType;
        ElementSize = checked((int)c.ElementSize);
        Components = checked((int)c.Components);
        Scope = (UssScope)c.Scope;
        SlotCount = checked((int)c.SlotCount);
        Nullable = c.Nullable != 0;
        fixed (byte* name = c.Name, role = c.Role)
        {
            Name = Native.Text(name);
            Role = Native.Text(role);
        }
    }

    /// <summary>列名。</summary>
    public string Name { get; }

    /// <summary>用途，见 WIRE_FORMAT 的标准列。</summary>
    public string Role { get; }

    /// <summary>数据类型。</summary>
    public UssDataType DataType { get; }

    /// <summary>一个分量的字节数。</summary>
    public int ElementSize { get; }

    /// <summary>每格的分量数。</summary>
    public int Components { get; }

    /// <summary>值属于帧、发射还是流。</summary>
    public UssScope Scope { get; }

    /// <summary>每帧格数。</summary>
    public int SlotCount { get; }

    /// <summary>是否允许空值。</summary>
    public bool Nullable { get; }

    /// <summary>每帧有效位占几个 32 位字。</summary>
    public int ValidWordsPerFrame => (SlotCount + 31) / 32;
}

/// <summary>
/// 一张派生图的信息。
/// </summary>
public readonly struct UssRasterInfo
{
    internal UssRasterInfo(in Native.RasterInfo r)
    {
        PlaneCount = checked((int)r.PlaneCount);
        Height = checked((int)r.Height);
        Width = checked((int)r.Width);
        TileHeight = checked((int)r.TileHeight);
        TileWidth = checked((int)r.TileWidth);
    }

    /// <summary>平面数。</summary>
    public int PlaneCount { get; }

    /// <summary>行数。</summary>
    public int Height { get; }

    /// <summary>列数，点集为 1。</summary>
    public int Width { get; }

    /// <summary>瓦片行数。</summary>
    public int TileHeight { get; }

    /// <summary>瓦片列数。</summary>
    public int TileWidth { get; }
}

/// <summary>
/// 派生图里一个平面的信息。
/// </summary>
public readonly struct UssPlaneInfo
{
    internal unsafe UssPlaneInfo(ref Native.PlaneInfo p)
    {
        DataType = (UssDataType)p.DataType;
        ElementSize = checked((int)p.ElementSize);
        Components = checked((int)p.Components);
        Of = p.Of;
        fixed (byte* name = p.Name, role = p.Role)
        {
            Name = Native.Text(name);
            Role = Native.Text(role);
        }
    }

    /// <summary>平面名。</summary>
    public string Name { get; }

    /// <summary>用途。</summary>
    public string Role { get; }

    /// <summary>数据类型。</summary>
    public UssDataType DataType { get; }

    /// <summary>一个分量的字节数。</summary>
    public int ElementSize { get; }

    /// <summary>每格的分量数。</summary>
    public int Components { get; }

    /// <summary>只适用于哪个数值平面，-1 表示全部。</summary>
    public int Of { get; }
}

/// <summary>
/// 按位置查找命中的一条记录。
/// </summary>
[StructLayout(LayoutKind.Sequential)]
public readonly struct UssCellHit
{
    private readonly ulong _frame;
    private readonly uint _slot;
    private readonly uint _reserved;

    /// <summary>帧号。</summary>
    public long Frame => checked((long)_frame);

    /// <summary>按流记录的网格为全局流号，按帧记录的为 0。</summary>
    public int Slot => checked((int)_slot);
}
