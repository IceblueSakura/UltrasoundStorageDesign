using System;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading;

namespace Uss.Tests;

/// <summary>
/// 正常写入与读取。
/// </summary>
internal static class WriteReadTests
{
    /// <summary>写入全部种类的内容，再逐项读回，核对每个信息结构的每个字段。</summary>
    internal static void RoundTrip()
    {
        using var file = new TempFile();
        var sample = new Sample(100);
        var id = new Guid("018f1234-5678-7abc-8def-0123456789ab");
        const string meta = """{"product":"示例","serial":9007199254740993}""";
        const string region = """{"region_index":0,"region_id":"焊缝 1"}""";
        const string group = """{"group_index":0,"group_id":"G","role":"custom","members":[{"scan_index":0,"scan_id":"S1"}]}""";
        using (UssWriter writer = UssWriter.Create(file.Path, meta, id))
        {
            Check.Equal(0, writer.AddRegion(region), "区域序号");
            Check.Equal(-1, writer.Progress.ScanIndex, "尚无 Scan");
            Check.Equal(0, writer.BeginScan(Sample.Options()), "Scan 序号");
            for (int at = 0; at < 100; at += 20)
            {
                sample.AppendTo(writer, at, 20);
                if (at == 40)
                {
                    writer.Flush();
                }
            }
            UssWriterProgress p = writer.Progress;
            Check.Equal(UssWriterState.Scanning, p.State, "写者状态");
            Check.Equal(UssPublishState.Done, p.Publish, "发布状态");
            Check.Equal(0, p.ScanIndex, "当前 Scan");
            Check.Equal(100L, p.AcceptedFrames, "已接收");
            Check.Equal(60L, p.CommittedFrames, "已落盘");
            Check.Equal(2L, p.CommitSequence, "提交序号");
            writer.CompleteScan(UssEndStatus.UserStop, 42);
            Check.Equal(0, writer.AddScanGroup(group), "拼接组序号");
            writer.BeginScan(Sample.Options("S2"));
            writer.CancelEmptyScan(-7);
            writer.Seal();
            Check.Equal(UssWriterState.Sealed, writer.Progress.State, "封存后的状态");
        }

        using UssReader reader = UssReader.Open(file.Path);
        UssFileInfo info = reader.GetFileInfo();
        Check.Equal(UssLifecycle.Sealed, info.Lifecycle, "封存状态");
        Check.Equal(UssFileRole.Acquisition, info.FileRole, "用途");
        Check.Equal(0, info.FailureCode, "错误码");
        Check.Equal(id, info.FileUuid, "文件标识");
        Check.Equal(Guid.Empty, info.SourceFileUuid, "来源标识");
        Check.That(info.CommitSequence > 4, "提交序号");
        Check.Equal(new FileInfo(file.Path).Length, info.CommittedFileSize, "已提交长度");
        Check.That(info.ContentFingerprint != 0, "内容指纹");
        var epoch = new DateTime(1970, 1, 1, 0, 0, 0, DateTimeKind.Utc);
        foreach (long ns in new[] { info.CreatedUtcNanoseconds, info.CommittedUtcNanoseconds })
        {
            Check.That(Math.Abs((DateTime.UtcNow - epoch.AddTicks(ns / 100)).TotalMinutes) < 5, "时间");
        }
        Check.Equal(1, info.RegionCount, "区域数");
        Check.Equal(1, info.ScanGroupCount, "拼接组数");
        Check.Equal(2, info.ScanCount, "Scan 数");
        Check.Equal(1, info.CompletedScanCount, "已完成的 Scan 数");
        Check.Equal(-1, info.ActiveScan, "活动 Scan");
        Check.Equal(0, info.RasterCount, "派生图数");
        Check.Equal(false, info.BindsSourceContent, "内容绑定");

        UssScanInfo scan = reader.GetScanInfo(0);
        Check.Equal(UssStorageState.Completed, scan.StorageState, "Scan 状态");
        Check.Equal(UssEndStatus.UserStop, scan.EndStatus, "结束原因");
        Check.Equal(42, scan.EndReasonCode, "原因码");
        Check.Equal(100L, scan.FrameCount, "帧数");
        Check.Equal(1, scan.EventCount, "发射数");
        Check.Equal(2, scan.GroupCount, "流组数");
        Check.Equal(3, scan.StreamCount, "流数");
        Check.Equal(3, scan.ColumnCount, "列数");
        Check.Equal(UssPatternCheck.Valid, scan.PatternCheck, "专属定义");
        UssScanInfo cancelled = reader.GetScanInfo(1);
        Check.Equal(UssStorageState.Cancelled, cancelled.StorageState, "已取消的 Scan");
        Check.Equal(-7, cancelled.EndReasonCode, "取消的原因码");

        UssGroupInfo second = reader.GetGroupInfo(0, 1);
        Check.Equal(UssDataType.Single, second.DataType, "样本类型");
        Check.Equal(4, second.ElementSize, "样本宽度");
        Check.Equal(1, second.StreamCount, "组内流数");
        Check.Equal(2, second.FirstStream, "首个流号");
        Check.Equal(Sample.FloatSamples, second.SampleCount, "样本数");
        Check.Equal(1, second.ValidWordsPerFrame, "每帧位图字数");

        Check.Equal(1, reader.FindColumn(0, "网格"), "按名称找列");
        UssColumnInfo column = reader.GetColumnInfo(0, 1);
        Check.Equal("网格", column.Name, "列名");
        Check.Equal("cell", column.Role, "用途");
        Check.Equal(UssDataType.Int32, column.DataType, "列类型");
        Check.Equal(4, column.ElementSize, "分量宽度");
        Check.Equal(2, column.Components, "分量数");
        Check.Equal(UssScope.Frame, column.Scope, "作用范围");
        Check.Equal(1, column.SlotCount, "格数");
        Check.Equal(true, column.Nullable, "可空");
        Check.Equal(UssScope.Stream, reader.GetColumnInfo(0, 2).Scope, "按流的列");
        Check.Equal(3, reader.GetColumnInfo(0, 2).SlotCount, "按流的列的格数");

        Check.Equal(meta, reader.GetJson(UssJsonKind.ContainerMeta), "文件级元数据");
        Check.Equal(Sample.PublicJson("S1"), reader.GetJson(UssJsonKind.ScanPublic), "公共定义");
        Check.Equal(Sample.PatternJson, reader.GetJson(UssJsonKind.ScanPattern), "专属定义");
        Check.Equal(region, reader.GetJson(UssJsonKind.Region), "区域");
        Check.Equal(group, reader.GetJson(UssJsonKind.ScanGroup), "拼接组");
        sample.Matches(reader, 100);
        Slices(reader, sample);
        Cells(reader, sample);
        Check.That(UssFile.Verify(file.Path).Passed, "核验");
    }

    // 离散帧保序保重复；只取部分流和样本；按原始字节读。
    private static void Slices(UssReader reader, Sample sample)
    {
        long[] frames = [77, 3, 3, 99, 0];
        var picked = new short[frames.Length * 1 * 7];
        var valid = new uint[frames.Length];
        reader.ReadWaves<short>(new UssWaveRequest(0, 0, frames) { StreamStart = 1, StreamCount = 1, SampleStart = 11, SampleCount = 7 }, picked, valid);
        for (int i = 0; i < frames.Length; ++i)
        {
            int at = ((((int)frames[i] * Sample.Streams) + 1) * Sample.Samples) + 11;
            Check.Same<short>(sample.Waves.AsSpan(at, 7), picked.AsSpan(i * 7, 7), "离散帧");
            Check.Equal(sample.WavesValid[(int)frames[i]], valid[i], "离散帧的有效位");
        }
        var bytes = new byte[2 * Sample.Streams * Sample.Samples * sizeof(short)];
        reader.ReadWaves<byte>(new UssWaveRequest(0, 0, 50, 2) { StreamingWithoutRollback = true }, bytes);
        Check.Same<byte>(MemoryMarshal.AsBytes(sample.Waves.AsSpan(50 * Sample.Streams * Sample.Samples, 2 * Sample.Streams * Sample.Samples)), bytes, "原始字节");
        reader.ReadWaves<short>(new UssWaveRequest(0, 0, []), []);
        Check.Fails(UssStatus.ExceedsStagingBudget, () => reader.ReadWaves<short>(new UssWaveRequest(0, 0, 0, 100) { StagingBudget = 100 }, new short[100 * Sample.Streams * Sample.Samples]), "暂存预算");
    }

    private static void Cells(UssReader reader, Sample sample)
    {
        long[] expected = Sample.Range(100).Where(f => sample.CellValid[f] != 0 && sample.Cell[f * 2] is >= -1 and <= 2 && sample.Cell[(f * 2) + 1] is >= 2 and <= 5).Select(f => (long)f).ToArray();
        UssCellHit[] hits = reader.QueryCells(0, [-1, 2], [2, 5]);
        Check.Same<long>(expected, hits.Select(h => h.Frame).ToArray(), "网格命中");
        Check.That(hits.All(h => h.Slot == 0), "按帧记录的网格没有流号");
        Check.Equal(0, reader.QueryCells(0, [1000, 0], [1000, 0]).Length, "没有命中");
    }

    /// <summary>调用方自己持有的非托管缓冲。</summary>
    internal static unsafe void Pointers()
    {
        using var file = new TempFile();
        var sample = new Sample(30, 2);
        int waveBytes = sample.Waves.Length * sizeof(short), validBytes = sample.Frames * sizeof(uint);
        IntPtr waves = Marshal.AllocHGlobal(waveBytes), valid = Marshal.AllocHGlobal(validBytes);
        try
        {
            sample.Waves.AsSpan().CopyTo(new Span<short>((void*)waves, sample.Waves.Length));
            sample.WavesValid.AsSpan().CopyTo(new Span<uint>((void*)valid, sample.Frames));
            using (UssWriter writer = UssWriter.Create(file.Path))
            {
                writer.BeginScan(Sample.Options());
                fixed (float* envelope = sample.Envelope)
                fixed (long* time = sample.Time)
                fixed (int* cell = sample.Cell)
                fixed (uint* cellValid = sample.CellValid)
                fixed (byte* quality = sample.Quality)
                {
                    writer.Append(sample.Frames,
                        [new UssInput(waves, waveBytes, valid, validBytes), new UssInput((IntPtr)envelope, sample.Envelope.Length * sizeof(float))],
                        [new UssInput((IntPtr)time, sample.Time.Length * sizeof(long)), new UssInput((IntPtr)cell, sample.Cell.Length * sizeof(int), (IntPtr)cellValid, validBytes), new UssInput((IntPtr)quality, sample.Quality.Length)]);
                }
                new Span<byte>((void*)waves, waveBytes).Clear(); // 返回后不再使用输入内存
                writer.CompleteScan();
                writer.Seal();
            }
            using UssReader reader = UssReader.Open(file.Path);
            sample.Matches(reader, sample.Frames);
            reader.ReadWaves(new UssWaveRequest(0, 0, 0, sample.Frames), waves, waveBytes, valid, validBytes);
            Check.Same<short>(sample.Waves, new Span<short>((void*)waves, sample.Waves.Length), "读到非托管缓冲");
            Check.Same<uint>(sample.WavesValid, new Span<uint>((void*)valid, sample.Frames), "有效位读到非托管缓冲");
            fixed (long* time = new long[sample.Frames])
            {
                reader.ReadColumn(0, 0, 0, sample.Frames, (IntPtr)time, sample.Frames * sizeof(long));
                Check.Same<long>(sample.Time, new Span<long>(time, sample.Frames), "列读到非托管缓冲");
            }
        }
        finally
        {
            Marshal.FreeHGlobal(waves);
            Marshal.FreeHGlobal(valid);
        }
    }

    /// <summary>另一个线程边写边读，只看到已刷新的帧。</summary>
    internal static void Live()
    {
        using var file = new TempFile();
        var sample = new Sample(400, 3);
        using UssWriter writer = UssWriter.Create(file.Path);
        Check.Fails(UssStatus.NotSealed, () => UssReader.Open(file.Path).Dispose(), "未封存的文件");
        Exception? problem = null;
        long seen = 0, refreshed = 0;
        var follower = new Thread(() =>
        {
            try
            {
                using UssReader reader = UssReader.Open(file.Path, UssOpenIntent.LiveRead);
                while (reader.GetFileInfo().Lifecycle == UssLifecycle.Open)
                {
                    if (!reader.Refresh())
                    {
                        Thread.Yield();
                        continue;
                    }
                    ++refreshed;
                    if (reader.GetFileInfo().ScanCount == 0)
                    {
                        continue;
                    }
                    long frames = reader.GetScanInfo(0).FrameCount;
                    Check.That(frames >= seen && frames % 20 == 0, $"看到 {frames} 帧，不是一次完整的提交");
                    seen = frames;
                    sample.Matches(reader, (int)frames);
                }
            }
            catch (Exception e)
            {
                problem = e;
            }
        });
        follower.Start();
        writer.BeginScan(Sample.Options());
        for (int at = 0; at < 400 && problem is null; at += 20)
        {
            sample.AppendTo(writer, at, 20);
            writer.Flush();
        }
        writer.CompleteScan();
        writer.Seal();
        Check.That(follower.Join(TimeSpan.FromSeconds(60)), "跟随线程没有结束");
        Check.That(problem is null, "跟随线程出错：" + problem);
        Check.Equal(400L, seen, "最后看到的帧数");
        Check.That(refreshed > 0, "至少刷新到一次");
    }
}
