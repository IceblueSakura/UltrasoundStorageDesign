namespace Uss;

/// <summary>
/// 本库的错误码，数值与 C 接口相同。
/// </summary>
public enum UssStatus
{
    /// <summary>成功。</summary>
    Ok = 0,
    /// <summary>参数不成立。</summary>
    InvalidArgument = 100,
    /// <summary>含有不认识的标志位。</summary>
    UnsupportedFlag = 101,
    /// <summary>当前状态不允许这个操作。</summary>
    InvalidState = 102,
    /// <summary>JSON 定义不成立，说明文字指出哪个字段。</summary>
    InvalidDefinition = 103,
    /// <summary>没有这个名称或标识。</summary>
    NotFound = 104,
    /// <summary>内存不足，不说明文件有误。</summary>
    OutOfMemory = 105,
    /// <summary>调用方取消了操作。</summary>
    Cancelled = 106,
    /// <summary>库内部错误。</summary>
    Internal = 199,
    /// <summary>序号或范围越界。</summary>
    OutOfRange = 200,
    /// <summary>目标缓冲太小。</summary>
    BufferTooSmall = 201,
    /// <summary>结果大于暂存预算，应分批读取或允许无回滚写入。</summary>
    ExceedsStagingBudget = 202,
    /// <summary>读写文件失败。</summary>
    Io = 300,
    /// <summary>目标文件已存在。</summary>
    AlreadyExists = 301,
    /// <summary>另一个写者正在使用该文件。</summary>
    Locked = 302,
    /// <summary>磁盘空间不足。</summary>
    NoSpace = 303,
    /// <summary>文件不存在。</summary>
    FileNotFound = 304,
    /// <summary>不支持的格式版本。</summary>
    UnsupportedVersion = 400,
    /// <summary>文件要求本库没有的能力。</summary>
    UnsupportedFeature = 401,
    /// <summary>不支持写入这种采集类型。</summary>
    UnsupportedPattern = 402,
    /// <summary>文件没有封存。</summary>
    NotSealed = 403,
    /// <summary>旁路不属于这个主文件。</summary>
    SidecarMismatch = 404,
    /// <summary>头部损坏。</summary>
    CorruptHeader = 500,
    /// <summary>目录损坏。</summary>
    CorruptDirectory = 501,
    /// <summary>数据损坏。</summary>
    CorruptData = 502,
}

/// <summary>
/// 样本或列的数据类型。
/// </summary>
public enum UssDataType
{
    /// <summary>8 位有符号整数。</summary>
    Int8 = 1,
    /// <summary>8 位无符号整数。</summary>
    UInt8,
    /// <summary>16 位有符号整数。</summary>
    Int16,
    /// <summary>16 位无符号整数。</summary>
    UInt16,
    /// <summary>32 位有符号整数。</summary>
    Int32,
    /// <summary>32 位无符号整数。</summary>
    UInt32,
    /// <summary>64 位有符号整数。</summary>
    Int64,
    /// <summary>64 位无符号整数。</summary>
    UInt64,
    /// <summary>单精度浮点。</summary>
    Single,
    /// <summary>双精度浮点。</summary>
    Double,
}

/// <summary>
/// 压缩方式，都是无损的。
/// </summary>
public enum UssCompression
{
    /// <summary>LZ4，写入最快。</summary>
    Lz4 = 0,
    /// <summary>Zstd，文件更小。</summary>
    Zstd = 1,
    /// <summary>不压缩。</summary>
    None = 2,
}

/// <summary>
/// 一个 Scan 为什么结束。
/// </summary>
public enum UssEndStatus
{
    /// <summary>尚未结束。</summary>
    InProgress = 0,
    /// <summary>正常完成。</summary>
    Normal = 1,
    /// <summary>用户提前停止。</summary>
    UserStop = 2,
    /// <summary>设备或流程故障。</summary>
    Fault = 3,
    /// <summary>没有任何帧，已取消。</summary>
    CancelledEmpty = 4,
}

/// <summary>
/// 写者所处的状态。
/// </summary>
public enum UssWriterState
{
    /// <summary>没有活动 Scan。</summary>
    Idle = 0,
    /// <summary>正在写入一个 Scan。</summary>
    Scanning = 1,
    /// <summary>写入出错，不再接收数据。</summary>
    Failed = 2,
    /// <summary>已封存。</summary>
    Sealed = 3,
}

/// <summary>
/// 最近一次发布的结果。
/// </summary>
public enum UssPublishState
{
    /// <summary>已完成。</summary>
    Done = 0,
    /// <summary>确定没有发生。</summary>
    NotPublished = 1,
    /// <summary>不能确定有没有落盘：关闭后调用 <see cref="UssFile.RepairSeal"/>，成功之后再重开核对实际帧数。</summary>
    Unknown = 2,
}

/// <summary>
/// 打开文件的方式。
/// </summary>
public enum UssOpenIntent
{
    /// <summary>只接受已封存的文件。</summary>
    SealedOnly = 0,
    /// <summary>另接受正在写入的文件，配合 <see cref="UssReader.Refresh"/>。</summary>
    LiveRead = 1,
    /// <summary>另接受崩溃后没有封存的文件，只读诊断，不修改文件。</summary>
    RecoverReadOnly = 2,
}

/// <summary>
/// 文件是否已封存。
/// </summary>
public enum UssLifecycle
{
    /// <summary>写入中，或没有封存就中断。</summary>
    Open = 0,
    /// <summary>已封存。</summary>
    Sealed = 1,
    /// <summary>带失败标记封存。</summary>
    SealedWithFailure = 2,
}

/// <summary>
/// 文件的用途。
/// </summary>
public enum UssFileRole
{
    /// <summary>采集主文件。</summary>
    Acquisition = 1,
    /// <summary>保存派生图的旁路文件。</summary>
    Sidecar = 2,
}

/// <summary>
/// 一个 Scan 的存储状态。
/// </summary>
public enum UssStorageState
{
    /// <summary>采集中，或中断时尚未完成。</summary>
    Active = 0,
    /// <summary>已完成。</summary>
    Completed = 1,
    /// <summary>已取消。</summary>
    Cancelled = 2,
}

/// <summary>
/// 采集类型的专属定义是否核对过。
/// </summary>
public enum UssPatternCheck
{
    /// <summary>本库不认识该采集类型，没有核对。</summary>
    NotChecked = 0,
    /// <summary>成立。</summary>
    Valid = 1,
    /// <summary>不成立；波形和列仍可读取。</summary>
    Invalid = 2,
}

/// <summary>
/// 一列的值属于谁。
/// </summary>
public enum UssScope
{
    /// <summary>每帧一个。</summary>
    Frame = 0,
    /// <summary>每次发射一个。</summary>
    Event = 1,
    /// <summary>每路一个。</summary>
    Stream = 2,
}

/// <summary>
/// 可以导出的 JSON。
/// </summary>
public enum UssJsonKind
{
    /// <summary>文件级元数据，序号填 0。</summary>
    ContainerMeta = 0,
    /// <summary>Scan 的公共定义。</summary>
    ScanPublic = 1,
    /// <summary>Scan 的专属定义。</summary>
    ScanPattern = 2,
    /// <summary>区域。</summary>
    Region = 3,
    /// <summary>拼接组。</summary>
    ScanGroup = 4,
    /// <summary>派生图的定义。</summary>
    Raster = 5,
}
