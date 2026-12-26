using System;
using System.Collections.Generic;
using System.IO;
using System.Threading;

namespace Uss.Tests;

/// <summary>
/// 与其他实现写的文件互读，以及参数错误的表现。
/// </summary>
internal static class InteropTests
{
    /// <summary>独立参考实现写的样例全部通过核验。</summary>
    /// <param name="directory">样例目录。</param>
    internal static void Fixtures(string directory)
    {
        string[] files = Directory.GetFiles(directory, "*.uss");
        Check.That(files.Length >= 7, "样例目录不完整：" + directory);
        foreach (string path in files)
        {
            bool live = Path.GetFileName(path) == "live.uss";
            if (live)
            {
                Check.Fails(UssStatus.NotSealed, () => UssFile.Verify(path), "未封存的样例");
            }
            Check.That(UssFile.Verify(path, live ? UssOpenIntent.RecoverReadOnly : UssOpenIntent.SealedOnly).Passed, path);
        }
        using UssReader reader = UssReader.Open(Path.Combine(directory, "single.uss"));
        Check.Equal(new Guid("018f0000-0000-7000-8000-000000000001"), reader.GetFileInfo().FileUuid, "样例的文件标识");
        Check.Equal(typeof(UssFile).Assembly.GetName().Version!.ToString(3), UssFile.LibraryVersion, "本机库与绑定的版本");
        Check.Equal(new Version(0, 1), reader.GetFileInfo().FormatVersion, "格式版本");
        Check.Equal("uss_ref.py", reader.GetFileInfo().WriterVersion, "写入库");
    }

    /// <summary>核验报告进度，可以取消；回调里的异常原样传出。</summary>
    internal static void VerifyProgress()
    {
        using var file = new TempFile();
        new Sample(300, 8).WriteSealed(file.Path);
        var seen = new List<UssVerifyProgress>();
        Check.That(UssFile.Verify(file.Path, progress: new Direct(seen.Add)).Passed, "带进度的核验");
        Check.That(seen.Count >= 2 && seen[0].BytesDone == 0, "开始时报告一次");
        Check.Equal(new FileInfo(file.Path).Length, seen[seen.Count - 1].BytesTotal, "总数是文件长度");
        Check.Equal(seen[seen.Count - 1].BytesTotal, seen[seen.Count - 1].BytesDone, "结束时已全部核对");
        using var cancel = new CancellationTokenSource();
        Check.Throws<OperationCanceledException>(() => UssFile.Verify(file.Path, progress: new Direct(_ => cancel.Cancel()), cancellationToken: cancel.Token), "中途取消");
        Check.Throws<OperationCanceledException>(() => UssFile.Verify(file.Path, cancellationToken: cancel.Token), "开始前已取消");
        Check.Throws<CheckException>(() => UssFile.Verify(file.Path, progress: new Direct(_ => throw new CheckException("回调"))), "回调抛出异常");
        Check.That(UssFile.Verify(file.Path, structureOnly: true).Passed, "取消之后仍可核验");
    }

    /// <summary>在调用线程上直接执行；<see cref="Progress{T}"/> 会转到线程池，次序不定。</summary>
    private sealed class Direct(Action<UssVerifyProgress> action) : IProgress<UssVerifyProgress>
    {
        public void Report(UssVerifyProgress value) => action(value);
    }

    /// <summary>不成立的参数得到明确的异常，而且不影响之后的调用。</summary>
    internal static void Arguments()
    {
        using var file = new TempFile();
        var sample = new Sample(10, 7);
        Check.Fails(UssStatus.FileNotFound, () => UssReader.Open(file.Path).Dispose(), "文件不存在");
        Check.Throws<ArgumentNullException>(() => UssReader.Open(null!), "空路径");
        Check.Throws<ArgumentException>(() => UssReader.Open("a\0b"), "路径含空字符");
        Check.Throws<ArgumentException>(() => UssReader.Open("a\uD800b"), "不成对的代理字符");
        UssWriter writer = UssWriter.Create(file.Path);
        Check.Fails(UssStatus.AlreadyExists, () => UssWriter.Create(file.Path).Dispose(), "文件已存在");
        UssException bad = Check.Throws<UssException>(() => writer.BeginScan(new UssScanOptions(Sample.PublicJson("S1").Replace("\"full_wave\"", "\"半波\""), Sample.PatternJson)), "不成立的定义");
        Check.Equal(UssStatus.InvalidDefinition, bad.Status, "不成立的定义");
        Check.That(bad.Message.Contains("retention"), "说明应指出字段：" + bad.Message);
        Check.Throws<ArgumentOutOfRangeException>(() => writer.BeginScan(new UssScanOptions(Sample.PublicJson("S1"), Sample.PatternJson) { ShardBytes = -1 }), "负的分块参数");
        writer.BeginScan(Sample.Options());
        Check.Throws<ArgumentOutOfRangeException>(() => writer.Append(-1, sample.Groups(0, 1), sample.Columns(0, 1)), "负的帧数");
        Check.Throws<ArgumentNullException>(() => writer.Append(1, null!, sample.Columns(0, 1)), "没有波形");
        Check.Throws<ArgumentException>(() => writer.Append(1, [null!, null!], sample.Columns(0, 1)), "空的一项");
        Check.Fails(UssStatus.InvalidArgument, () => writer.Append(2, sample.Groups(0, 1), sample.Columns(0, 1)), "长度与帧数不符");
        Check.Throws<ArgumentException>(() => UssArray.From<short>(new short[4], Array.Empty<uint>()), "空的位图不等于全部有值");
        Check.Throws<ArgumentException>(() => UssArray.From<short>(new short[4].AsMemory(), new uint[1].AsMemory(0, 0)), "空的一段位图不等于全部有值");
        UssArray.From(new short[4], null);
        UssArray.From<short>(new short[4].AsMemory());
        UssArray.From(new short[0], new uint[0]);
        Check.Equal(0L, writer.Progress.AcceptedFrames, "被拒绝的批次没有接收");
        sample.AppendTo(writer, 0, 10);
        writer.CompleteScan();
        writer.Seal();
        writer.Close();
        writer.Close();
        writer.Dispose();
        Check.Equal(UssWriterState.Sealed, writer.Progress.State, "显式关闭后仍可读取最后状态");
        Check.Equal(10L, writer.Progress.CommittedFrames, "显式关闭后已落盘帧数不变");
        Check.Throws<ObjectDisposedException>(writer.Flush, "显式关闭后写入");

        UssReader reader = UssReader.Open(file.Path);
        Check.Throws<ArgumentException>(() => reader.ReadWaves<ushort>(new UssWaveRequest(0, 0, 0, 10), new ushort[10 * Sample.Streams * Sample.Samples]), "元素宽度相同但类型不符");
        Check.Throws<ArgumentException>(() => reader.ReadColumn<double>(0, 0, 0, 10, new double[10]), "列类型不符");
        Check.Throws<ArgumentOutOfRangeException>(() => reader.GetScanInfo(-1), "负的序号");
        Check.Fails(UssStatus.NotFound, () => reader.GetScanInfo(5), "没有这个 Scan");
        Check.Fails(UssStatus.NotFound, () => reader.FindColumn(0, "没有"), "没有这一列");
        Check.Fails(UssStatus.OutOfRange, () => reader.ReadWaves<short>(new UssWaveRequest(0, 0, 5, 10), new short[10 * Sample.Streams * Sample.Samples]), "帧范围越界");
        Check.Fails(UssStatus.InvalidArgument, () => reader.ReadWaves<short>(new UssWaveRequest(0, 0, 0, 10), new short[3]), "目标长度不符");
        Check.Throws<ArgumentException>(() => reader.QueryCells(0, [1], [1, 2]), "上下限个数不同");
        sample.Matches(reader, 10);
        reader.Dispose();
        Check.Throws<ObjectDisposedException>(() => reader.GetFileInfo(), "释放后读取");
    }
}
