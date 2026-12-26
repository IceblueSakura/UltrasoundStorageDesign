using System;
using System.Collections.Generic;

namespace Uss;

/// <summary>
/// 建立一个 Scan 所需的定义与物理参数。
/// </summary>
public sealed class UssScanOptions
{
    /// <summary>
    /// 用两段 JSON 定义创建。
    /// </summary>
    /// <param name="publicJson">公共定义，见 WIRE_FORMAT 第 5.1 节。</param>
    /// <param name="patternJson">专属定义。</param>
    public UssScanOptions(string publicJson, string patternJson)
    {
        PublicJson = publicJson ?? throw new ArgumentNullException(nameof(publicJson));
        PatternJson = patternJson ?? throw new ArgumentNullException(nameof(patternJson));
    }

    /// <summary>公共定义。</summary>
    public string PublicJson { get; }

    /// <summary>专属定义。</summary>
    public string PatternJson { get; }

    /// <summary>压缩方式。</summary>
    public UssCompression Compression { get; set; }

    /// <summary>标为缺失的槽位若带有非零样本则拒绝整批，用来发现上游的位图错误。</summary>
    public bool StrictMissing { get; set; }

    /// <summary>子块字节数，0 取默认值。以下各项只影响物理布局。</summary>
    public int SubchunkBytes { get; set; }

    /// <summary>Shard 字节数，0 取默认值。</summary>
    public int ShardBytes { get; set; }

    /// <summary>一个子块里的流数，0 取默认值。</summary>
    public int StreamTile { get; set; }

    /// <summary>一个列区的帧数，0 取默认值。</summary>
    public int ZoneFrames { get; set; }
}

/// <summary>
/// 写入进度。
/// </summary>
public readonly struct UssWriterProgress
{
    internal UssWriterProgress(in Native.WriterProgress p)
    {
        State = (UssWriterState)p.State;
        Publish = (UssPublishState)p.Publish;
        ScanIndex = p.ScanIndex;
        AcceptedFrames = checked((long)p.AcceptedFrames);
        CommittedFrames = checked((long)p.CommittedFrames);
        CommitSequence = checked((long)p.CommitSequence);
    }

    /// <summary>写者状态。</summary>
    public UssWriterState State { get; }

    /// <summary>最近一次发布的结果。</summary>
    public UssPublishState Publish { get; }

    /// <summary>最近一个 Scan 的序号，没有则为 -1。</summary>
    public int ScanIndex { get; }

    /// <summary>该 Scan 已接收的帧数。</summary>
    public long AcceptedFrames { get; }

    /// <summary>该 Scan 已写到磁盘的帧数，之前的原始数据可以释放。</summary>
    public long CommittedFrames { get; }

    /// <summary>提交序号。</summary>
    public long CommitSequence { get; }
}

/// <summary>
/// 写入一个采集主文件，或保存派生图的旁路文件。
/// </summary>
/// <remarks>
/// 同一个写者不能被多个线程同时使用。压缩和写盘在调用线程上完成，实时采集应使用单独的写线程。
/// 释放写者不等于封存：没有封存的文件保持原样，可用只读恢复打开。需要核验关闭底层文件是否出错时请显式调用 <see cref="Close"/>。
/// </remarks>
public sealed unsafe class UssWriter : IDisposable
{
    private readonly WriterHandle _handle;
    private UssWriterProgress _last;

    private UssWriter(WriterHandle handle) => _handle = handle;

    /// <summary>
    /// 新建采集文件。目标已存在时失败，不覆盖。
    /// </summary>
    /// <param name="path">文件路径。</param>
    /// <param name="containerMetaJson">文件级元数据，不给出表示空对象。</param>
    /// <param name="fileUuid">文件标识，不给出则由库生成。</param>
    /// <returns>写者。</returns>
    public static UssWriter Create(string path, string? containerMetaJson = null, Guid fileUuid = default) =>
        Create(path, null, containerMetaJson, fileUuid);

    /// <summary>
    /// 新建旁路文件，保存主文件的派生图。来源 Scan 须已完成，主文件不必已封存；释放写者之前主文件一直打开。
    /// </summary>
    /// <param name="path">旁路文件路径。</param>
    /// <param name="sourcePath">主文件路径。</param>
    /// <param name="containerMetaJson">文件级元数据，不给出表示空对象。</param>
    /// <param name="fileUuid">旁路文件自己的标识，不给出则由库生成。</param>
    /// <returns>只接受派生图、刷新和封存的写者。</returns>
    public static UssWriter CreateSidecar(string path, string sourcePath, string? containerMetaJson = null, Guid fileUuid = default) =>
        Create(path, sourcePath ?? throw new ArgumentNullException(nameof(sourcePath)), containerMetaJson, fileUuid);

    private static UssWriter Create(string path, string? sourcePath, string? containerMetaJson, Guid fileUuid)
    {
        Native.EnsureCompatible();
        byte[] target = Native.ZeroTerminated(path, nameof(path));
        byte[]? source = sourcePath is null ? null : Native.ZeroTerminated(sourcePath, nameof(sourcePath));
        byte[] meta = Native.Encode(containerMetaJson ?? "", nameof(containerMetaJson));
        var options = new Native.WriterOptions { StructSize = (uint)sizeof(Native.WriterOptions), ContainerMetaLength = (ulong)meta.Length };
        Native.WriteUuid(fileUuid, options.FileUuid);
        fixed (byte* p = target, s = source, m = meta)
        {
            options.ContainerMetaJson = m;
            WriterHandle handle;
            int status = source is null
                ? Native.uss_core_writer_create(p, &options, out handle)
                : Native.uss_core_sidecar_create(p, s, &options, out handle);
            Native.Check(status);
            return new UssWriter(handle);
        }
    }

    /// <summary>
    /// 写入进度，任何时候都可以查询，包括写入失败之后；释放后返回释放前的最后状态。
    /// </summary>
    /// <remarks>
    /// 能否释放原始数据只看 <see cref="UssWriterProgress.CommittedFrames"/>。即使刷新途中抛出了别的异常，这里的数值仍然可靠。
    /// </remarks>
    public UssWriterProgress Progress
    {
        get
        {
            if (!_handle.IsClosed && !_handle.IsInvalid)
            {
                Native.WriterProgress p = default;
                p.StructSize = (uint)sizeof(Native.WriterProgress);
                Native.Check(Native.uss_core_writer_progress(_handle, &p));
                _last = new UssWriterProgress(p);
            }
            return _last;
        }
    }

    /// <summary>
    /// 声明一个检测区域，随下一次提交生效。只能在没有活动 Scan 时调用。
    /// </summary>
    /// <param name="json">区域定义。</param>
    /// <returns>区域序号。</returns>
    public int AddRegion(string json)
    {
        byte[] bytes = Native.Encode(json, nameof(json));
        fixed (byte* p = bytes)
        {
            Native.Check(Native.uss_core_writer_add_region(_handle, p, (ulong)bytes.Length, out uint index));
            return (int)index;
        }
    }

    /// <summary>
    /// 声明一个拼接组，随下一次提交生效。成员须是已完成的 Scan。
    /// </summary>
    /// <param name="json">拼接组定义。</param>
    /// <returns>拼接组序号。</returns>
    public int AddScanGroup(string json)
    {
        byte[] bytes = Native.Encode(json, nameof(json));
        fixed (byte* p = bytes)
        {
            Native.Check(Native.uss_core_writer_add_scan_group(_handle, p, (ulong)bytes.Length, out uint index));
            return (int)index;
        }
    }

    /// <summary>
    /// 开始一个 Scan。定义不成立时什么也不写入，改正后可以重试。
    /// </summary>
    /// <param name="options">定义与物理参数。</param>
    /// <returns>Scan 序号。</returns>
    public int BeginScan(UssScanOptions options)
    {
        if (options is null)
        {
            throw new ArgumentNullException(nameof(options));
        }
        byte[] common = Native.Encode(options.PublicJson, nameof(options)), pattern = Native.Encode(options.PatternJson, nameof(options));
        fixed (byte* c = common, p = pattern)
        {
            var native = new Native.ScanOptions
            {
                StructSize = (uint)sizeof(Native.ScanOptions),
                Flags = options.StrictMissing ? Native.StrictMissing : 0,
                PublicJson = c,
                PublicLength = (ulong)common.Length,
                PatternJson = p,
                PatternLength = (ulong)pattern.Length,
                Compression = Native.Unsigned((int)options.Compression, nameof(options)),
                SubchunkBytes = Native.Unsigned(options.SubchunkBytes, nameof(options)),
                ShardBytes = Native.Unsigned(options.ShardBytes, nameof(options)),
                StreamTile = Native.Unsigned(options.StreamTile, nameof(options)),
                ZoneFrames = Native.Unsigned(options.ZoneFrames, nameof(options)),
            };
            Native.Check(Native.uss_core_writer_begin_scan(_handle, &native, out uint index));
            return (int)index;
        }
    }

    /// <summary>
    /// 追加一批帧。整批先校验再接收，不合格则一帧也不接收；返回后不再使用输入内存。成功只表示已接收，不表示已保存。
    /// </summary>
    /// <param name="frameCount">帧数。</param>
    /// <param name="groups">每个流组一项，顺序同定义。</param>
    /// <param name="columns">每一列一项，顺序同定义。</param>
    public void Append(long frameCount, ReadOnlySpan<UssInput> groups, ReadOnlySpan<UssInput> columns)
    {
        fixed (UssInput* g = groups, c = columns)
        {
            var batch = new Native.Batch
            {
                StructSize = (uint)sizeof(Native.Batch),
                GroupCount = (uint)groups.Length,
                ColumnCount = (uint)columns.Length,
                FrameCount = Native.Unsigned(frameCount, nameof(frameCount)),
                Groups = g,
                Columns = c,
            };
            Native.Check(Native.uss_core_writer_append(_handle, &batch));
        }
    }

    /// <summary>
    /// 追加一批放在托管内存里的帧，规则同上。
    /// </summary>
    /// <param name="frameCount">帧数。</param>
    /// <param name="groups">每个流组一项，顺序同定义。</param>
    /// <param name="columns">每一列一项，顺序同定义。</param>
    public void Append(long frameCount, IReadOnlyList<UssArray> groups, IReadOnlyList<UssArray> columns)
    {
        using var g = new UssArray.Pinned(groups, nameof(groups));
        using var c = new UssArray.Pinned(columns, nameof(columns));
        Append(frameCount, g.Inputs, c.Inputs);
    }

    /// <summary>
    /// 把此前接收的全部帧写到磁盘。成功返回后，进程崩溃、系统崩溃或掉电都能恢复到这里。
    /// </summary>
    public void Flush() => Native.Check(Native.uss_core_writer_flush(_handle));

    /// <summary>
    /// 向旁路写入一张派生图，成功返回即已写到磁盘。
    /// </summary>
    /// <param name="json">派生图定义。</param>
    /// <param name="planes">每个平面一项，顺序同定义，不带有效位。</param>
    /// <param name="compression">压缩方式。</param>
    /// <returns>派生图序号。</returns>
    public int AddRaster(string json, ReadOnlySpan<UssInput> planes, UssCompression compression = UssCompression.Lz4)
    {
        byte[] bytes = Native.Encode(json, nameof(json));
        fixed (byte* p = bytes)
        fixed (UssInput* inputs = planes)
        {
            Native.Check(Native.uss_core_writer_add_raster(_handle, p, (ulong)bytes.Length, inputs, (uint)planes.Length,
                Native.Unsigned((int)compression, nameof(compression)), out uint index));
            return (int)index;
        }
    }

    /// <summary>
    /// 向旁路写入一张放在托管内存里的派生图。
    /// </summary>
    /// <param name="json">派生图定义。</param>
    /// <param name="planes">每个平面一项，顺序同定义，不带有效位。</param>
    /// <param name="compression">压缩方式。</param>
    /// <returns>派生图序号。</returns>
    public int AddRaster(string json, IReadOnlyList<UssArray> planes, UssCompression compression = UssCompression.Lz4)
    {
        using var inputs = new UssArray.Pinned(planes, nameof(planes));
        return AddRaster(json, inputs.Inputs, compression);
    }

    /// <summary>
    /// 完成当前 Scan 并写到磁盘，至少要有一帧。
    /// </summary>
    /// <param name="endStatus">结束原因。</param>
    /// <param name="reasonCode">调用方自定义的原因码。</param>
    public void CompleteScan(UssEndStatus endStatus = UssEndStatus.Normal, int reasonCode = 0) =>
        Native.Check(Native.uss_core_writer_complete_scan(_handle, Native.Unsigned((int)endStatus, nameof(endStatus)), reasonCode));

    /// <summary>
    /// 取消没有任何帧的当前 Scan。
    /// </summary>
    /// <param name="reasonCode">调用方自定义的原因码。</param>
    public void CancelEmptyScan(int reasonCode = 0) => Native.Check(Native.uss_core_writer_cancel_empty_scan(_handle, reasonCode));

    /// <summary>
    /// 封存文件，之后不能再写入。旁路在主文件已封存时绑定其内容；读不到主文件则报错，处理后可以重试。
    /// </summary>
    public void Seal() => Native.Check(Native.uss_core_writer_seal(_handle));

    /// <summary>
    /// 写入出错之后，把已提交的部分封存为只读成果。不追加数据，磁盘写满时仍可能成功。
    /// </summary>
    /// <param name="failureCode">不为 0 的错误码，写入文件。</param>
    public void SealWithFailure(int failureCode) => Native.Check(Native.uss_core_writer_seal_with_failure(_handle, failureCode));

    /// <summary>
    /// 显式关闭底层文件并释放写者锁，将关闭文件时发生的系统错误作为 <see cref="UssException"/> 抛出；不自动封存。
    /// </summary>
    /// <remarks>
    /// 无论关闭是否报错，底层句柄与锁均已释放，再次调用 <see cref="Close"/> 或 <see cref="Dispose"/> 均无副作用；关闭后仍可查询 <see cref="Progress"/>。
    /// </remarks>
    public void Close()
    {
        if (_handle.IsClosed || _handle.IsInvalid)
        {
            return;
        }
        int status;
        try
        {
            _ = Progress; // 留住最后状态，关闭报错后仍可查询
        }
        finally
        {
            status = _handle.CloseAndGetStatus();
            _handle.Dispose();
        }
        Native.Check(status);
    }

    /// <summary>
    /// 释放文件和写者锁，不封存。不抛出关闭错误；需要捕获关闭错误请先调用 <see cref="Close"/>。
    /// </summary>
    public void Dispose()
    {
        if (_handle.IsClosed || _handle.IsInvalid)
        {
            return;
        }
        try
        {
            _ = Progress; // 留住最后状态，异常越过 using 之后仍可查询
        }
        finally
        {
            _handle.Dispose();
        }
    }
}
