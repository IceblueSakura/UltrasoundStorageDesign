using System;

namespace Uss;

/// <summary>
/// 核验结果。
/// </summary>
public sealed class UssReport
{
    internal UssReport(bool passed, string json) => (Passed, Json) = (passed, json);

    /// <summary>是否通过。</summary>
    public bool Passed { get; }

    /// <summary>报告全文，列出每个 Scan 声明和验通的帧数以及全部问题。</summary>
    public string Json { get; }
}

/// <summary>
/// 针对整个文件的操作。
/// </summary>
public static unsafe class UssFile
{
    /// <summary>
    /// 本机库的版本。
    /// </summary>
    public static string LibraryVersion => Native.Text(Native.uss_core_version());

    /// <summary>
    /// 核对文件的全部可达内容。发现损坏时继续检查，结果写在报告里；只有无法执行核验时才抛出异常。
    /// </summary>
    /// <param name="path">文件路径。</param>
    /// <param name="intent">接受哪些状态的文件。</param>
    /// <param name="structureOnly">只核对目录、定义和各头段，不读波形与列数据。</param>
    /// <returns>核验结果。</returns>
    public static UssReport Verify(string path, UssOpenIntent intent = UssOpenIntent.SealedOnly, bool structureOnly = false)
    {
        fixed (byte* p = Native.ZeroTerminated(path, nameof(path)))
        {
            Native.Check(Native.uss_core_verify_file(p, Native.Unsigned((int)intent, nameof(intent)), structureOnly ? Native.VerifyStructureOnly : 0, out IntPtr report));
            try
            {
                return new UssReport(Native.uss_core_report_passed(report) != 0, Native.Text(Native.uss_core_report_json(report)));
            }
            finally
            {
                Native.uss_core_report_free(report);
            }
        }
    }

    /// <summary>
    /// 为崩溃后没有写者的未封存文件补上带失败标记的封存，并保证头部已写到磁盘。只修改文件头部。
    /// </summary>
    /// <remarks>
    /// 已封存的文件保持原来的封存状态，只补齐备用头部，因此失败后可以重复调用。
    /// </remarks>
    /// <param name="path">文件路径。</param>
    /// <param name="failureCode">不为 0 的错误码，写入文件。</param>
    public static void RepairSeal(string path, int failureCode)
    {
        fixed (byte* p = Native.ZeroTerminated(path, nameof(path)))
        {
            Native.Check(Native.uss_core_repair_seal(p, failureCode));
        }
    }
}
