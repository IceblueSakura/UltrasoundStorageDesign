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

    /// <summary>
    /// 换目标另存：原文件停在某次刷新，手里还有其后的全部数据，停止后又收到尾部；新文件里每帧恰有一次。
    /// </summary>
    internal static void Salvage()
    {
        // 帧 0–3 已确认；4、5 分两批接收、共用一次结果不明的刷新；6 是停止后收到的尾部。
        var sample = new Sample(7, 6);
        foreach (int found in new[] { 4, 6 })
        {
            using TempFile original = new(), target = new();
            using (UssWriter writer = UssWriter.Create(original.Path, """{"producer":{"system_name":"采集端"}}"""))
            {
                writer.BeginScan(Sample.Options());
                sample.AppendTo(writer, 0, 4);
                writer.Flush();
                sample.AppendTo(writer, 4, 1);
                sample.AppendTo(writer, 5, 1);
                if (found == 6)
                {
                    writer.Flush(); // 实际写成了，但调用方没有收到结果
                }
            }
            UssFile.RepairSeal(original.Path, -5); // 成功之后，看到的帧才确定已落盘
            using (UssReader from = UssReader.Open(original.Path))
            using (UssWriter to = UssWriter.Create(target.Path, from.GetJson(UssJsonKind.ContainerMeta)))
            {
                int kept = checked((int)from.GetScanInfo(0).FrameCount);
                Check.Equal(found, kept, "原文件里可用的帧数");
                to.BeginScan(new UssScanOptions(from.GetJson(UssJsonKind.ScanPublic), from.GetJson(UssJsonKind.ScanPattern)));
                Copy(from, to, kept);
                sample.AppendTo(to, kept, 7 - kept);
                to.CompleteScan(UssEndStatus.UserStop);
                to.Seal();
            }
            Check.That(UssFile.Verify(target.Path).Passed, "另存文件的核验");
            using UssReader saved = UssReader.Open(target.Path);
            Check.Equal(7L, saved.GetScanInfo(0).FrameCount, "另存后的帧数");
            Check.Equal(UssEndStatus.UserStop, saved.GetScanInfo(0).EndStatus, "提前结束");
            sample.Matches(saved, 7);
        }
    }

    // 只用公开接口把前 count 帧搬到另一个文件，不需要知道各组各列的含义。
    private static void Copy(UssReader from, UssWriter to, int count)
    {
        UssScanInfo scan = from.GetScanInfo(0);
        var groups = new UssArray[scan.GroupCount];
        for (int g = 0; g < groups.Length; ++g)
        {
            UssGroupInfo info = from.GetGroupInfo(0, g);
            var data = new byte[(long)count * info.StreamCount * info.SampleCount * info.ElementSize];
            var valid = new uint[count * ((info.StreamCount + 31) / 32)];
            from.ReadWaves<byte>(new UssWaveRequest(0, g, 0, count), data, valid);
            groups[g] = UssArray.From(data, valid);
        }
        var columns = new UssArray[scan.ColumnCount];
        for (int c = 0; c < columns.Length; ++c)
        {
            UssColumnInfo info = from.GetColumnInfo(0, c);
            var data = new byte[(long)count * info.SlotCount * info.Components * info.ElementSize];
            var valid = new uint[count * ((info.SlotCount + 31) / 32)];
            from.ReadColumn<byte>(0, c, 0, count, data, valid);
            columns[c] = UssArray.From(data, valid);
        }
        to.Append(count, groups, columns);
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
