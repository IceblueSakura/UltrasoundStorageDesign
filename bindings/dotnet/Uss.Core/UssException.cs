using System;

namespace Uss;

/// <summary>
/// 本库报告的失败。参数类型或调用顺序的错误另抛 <see cref="ArgumentException"/> 或 <see cref="ObjectDisposedException"/>。
/// </summary>
public sealed class UssException : Exception
{
    /// <summary>
    /// 用错误码和说明文字创建异常。
    /// </summary>
    /// <param name="status">错误码。</param>
    /// <param name="message">说明文字。</param>
    public UssException(UssStatus status, string message)
        : base($"{message}（{status}）") => Status = status;

    /// <summary>
    /// 错误码。
    /// </summary>
    public UssStatus Status { get; }

    /// <summary>
    /// 文件内容有误。读写失败和内存不足不算。
    /// </summary>
    public bool IsCorruption => Status is >= UssStatus.CorruptHeader and <= UssStatus.CorruptData;
}
