using System;
using System.IO;
using System.Runtime.InteropServices;

namespace Uss.Tests;

/// <summary>
/// 写入失败、中断与恢复。
/// </summary>
internal static class RecoveryTests
{
    private const int FileSizeLimit = 1; // Linux 的 RLIMIT_FSIZE
    private const int SizeSignal = 25;   // SIGXFSZ

    [StructLayout(LayoutKind.Sequential)]
    private struct Limit
    {
        internal ulong Current;
        internal ulong Maximum;
    }

    [DllImport("libc", EntryPoint = "getrlimit")]
    private static extern int GetLimit(int resource, out Limit limit);

    [DllImport("libc", EntryPoint = "setrlimit")]
    private static extern int SetLimit(int resource, ref Limit limit);

    [DllImport("libc", EntryPoint = "signal")]
    private static extern IntPtr Signal(int number, IntPtr handler);

    /// <summary>真实的写盘失败：异常抛出后仍能查到已落盘帧数，并把已提交部分封存。</summary>
    internal static void WriteFailure()
    {
        if (Sample.IsWindows)
        {
            Console.WriteLine("跳过：借助 Linux 的文件长度上限制造写盘失败");
            return;
        }
        using var file = new TempFile();
        var sample = new Sample(200, 4);
        Signal(SizeSignal, new IntPtr(1)); // 忽略该信号，使写入返回错误而不是结束进程
        Check.Equal(0, GetLimit(FileSizeLimit, out Limit original), "getrlimit");
        UssWriter? leaked = null;
        UssException error = Check.Throws<UssException>(
            () =>
            {
                using UssWriter writer = leaked = UssWriter.Create(file.Path);
                writer.BeginScan(Sample.Options());
                sample.AppendTo(writer, 0, 60);
                writer.Flush();
                sample.AppendTo(writer, 60, 1); // 只进缓冲，还没有写盘
                var limit = new Limit { Current = (ulong)new FileInfo(file.Path).Length + 100, Maximum = original.Maximum };
                Check.Equal(0, SetLimit(FileSizeLimit, ref limit), "setrlimit");
                try
                {
                    writer.Flush();
                }
                catch (UssException)
                {
                    UssWriterProgress p = writer.Progress;
                    Check.Equal(UssWriterState.Failed, p.State, "失败后的状态");
                    Check.Equal(UssPublishState.NotPublished, p.Publish, "失败后的发布状态");
                    Check.Equal(61L, p.AcceptedFrames, "已接收");
                    Check.Equal(60L, p.CommittedFrames, "已落盘");
                    Check.Fails(UssStatus.InvalidState, writer.Flush, "失败后不再接收");
                    writer.SealWithFailure(-28); // 不追加数据，长度上限仍在也能成功
                    throw;
                }
                finally
                {
                    SetLimit(FileSizeLimit, ref original);
                }
            },
            "写盘失败");
        Check.That(error.Status is UssStatus.Io or UssStatus.NoSpace, "错误码 " + error.Status);
        Check.That(!error.IsCorruption, "写盘失败不是文件损坏");
        Check.Equal(60L, leaked!.Progress.CommittedFrames, "释放之后仍能查到已落盘帧数");
        Check.Equal(UssWriterState.Sealed, leaked.Progress.State, "释放之后的状态");
        using UssReader reader = UssReader.Open(file.Path);
        Check.Equal(UssLifecycle.SealedWithFailure, reader.GetFileInfo().Lifecycle, "失败封存");
        Check.Equal(-28, reader.GetFileInfo().FailureCode, "错误码");
        Check.Equal(60L, reader.GetScanInfo(0).FrameCount, "帧数");
        sample.Matches(reader, 60);
    }

    /// <summary>没有封存就中断：只读恢复、补封存，补封存可以重复。</summary>
    internal static void Recovery()
    {
        using var file = new TempFile();
        var sample = new Sample(50, 5);
        using (UssWriter writer = UssWriter.Create(file.Path))
        {
            writer.BeginScan(Sample.Options());
            sample.AppendTo(writer, 0, 30);
            writer.Flush();
            sample.AppendTo(writer, 30, 20); // 没有刷新，应当丢失
            Check.Fails(UssStatus.Locked, () => UssFile.RepairSeal(file.Path, -1), "写者还在");
        }
        Check.Fails(UssStatus.NotSealed, () => UssReader.Open(file.Path).Dispose(), "未封存");
        using (UssReader reader = UssReader.Open(file.Path, UssOpenIntent.RecoverReadOnly))
        {
            Check.Equal(UssLifecycle.Open, reader.GetFileInfo().Lifecycle, "未封存的状态");
            Check.Equal(0, reader.GetFileInfo().ActiveScan, "活动 Scan");
            Check.Equal(UssStorageState.Active, reader.GetScanInfo(0).StorageState, "Scan 状态");
            Check.Equal(30L, reader.GetScanInfo(0).FrameCount, "恢复的帧数");
            sample.Matches(reader, 30);
        }
        Check.That(UssFile.Verify(file.Path, UssOpenIntent.RecoverReadOnly).Passed, "恢复视图的核验");
        for (int i = 0; i < 2; ++i)
        {
            UssFile.RepairSeal(file.Path, i == 0 ? -3 : -4);
            using UssReader reader = UssReader.Open(file.Path);
            Check.Equal(UssLifecycle.SealedWithFailure, reader.GetFileInfo().Lifecycle, "补封存后的状态");
            Check.Equal(-3, reader.GetFileInfo().FailureCode, "重复补封存不改错误码");
            sample.Matches(reader, 30);
        }

        // 数据区坏一位：打开正常，读到该处报错，核验指出位置。
        byte[] bytes = File.ReadAllBytes(file.Path);
        bytes[8192 + 4096 + 2048] ^= 1;
        File.WriteAllBytes(file.Path, bytes);
        UssReport report = UssFile.Verify(file.Path);
        Check.That(!report.Passed && report.Json.Contains("\"first_blocker\""), "坏了一位的文件：" + report.Json);
        using UssReader damaged = UssReader.Open(file.Path);
        var data = new short[30 * Sample.Streams * Sample.Samples];
        data.AsSpan().Fill(-1);
        UssException error = Check.Throws<UssException>(() => damaged.ReadWaves<short>(new UssWaveRequest(0, 0, 0, 30), data), "读损坏的波形");
        Check.That(error.IsCorruption, "应判为损坏");
        Check.That(Array.TrueForAll(data, x => x == -1), "失败时目标不变");
    }
}
