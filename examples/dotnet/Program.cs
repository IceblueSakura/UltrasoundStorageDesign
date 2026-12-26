// 一次单晶脉冲反射采集：边采边写，采集中由另一个读者查看，封存后核验并按位置取回波形。
using System;
using System.IO;
using Uss;

const int Samples = 500, Width = 40, Rows = 25;
string path = args.Length > 0 ? args[0] : Path.Combine(Path.GetTempPath(), "quickstart.uss");
string folder = AppContext.BaseDirectory;
File.Delete(path);

using (UssWriter writer = UssWriter.Create(path, """{"producer":{"system_name":"quickstart"}}"""))
{
    // 公共定义说明怎样读出波形和列，专属定义说明每一路是哪个探头。
    int scan = writer.BeginScan(new UssScanOptions(
        File.ReadAllText(Path.Combine(folder, "quickstart.public.json")),
        File.ReadAllText(Path.Combine(folder, "quickstart.pattern.json"))));

    for (int row = 0; row < Rows; ++row)
    {
        // 一批可以是任意帧数；数组按 [帧][流][样本]、[帧][分量] 排列，次序与定义中的组和列相同。
        var waves = new short[Width * Samples];
        var time = new long[Width];
        var cell = new int[Width * 2];
        for (int i = 0; i < Width; ++i)
        {
            Acquire(waves.AsSpan(i * Samples, Samples), i, row);
            time[i] = ((row * Width) + i) * 500_000L;
            cell[i * 2] = i;
            cell[(i * 2) + 1] = row;
        }
        writer.Append(Width, [UssArray.From(waves)], [UssArray.From(time), UssArray.From(cell)]);

        // Append 返回只表示已接收；Flush 返回才表示已经落盘，此后 CommittedFrames 之前的原始数据可以丢弃。
        if (row % 10 == 9)
        {
            writer.Flush();
            using UssReader live = UssReader.Open(path, UssOpenIntent.LiveRead);
            Console.WriteLine($"已落盘 {writer.Progress.CommittedFrames} 帧，读者看到 {live.GetScanInfo(scan).FrameCount} 帧");
        }
    }
    writer.CompleteScan();
    writer.Seal();
    writer.Close();
}

UssReport report = UssFile.Verify(path);
Console.WriteLine($"核验{(report.Passed ? "通过" : "不通过：" + report.Json)}");

using UssReader reader = UssReader.Open(path);
UssCellHit[] hits = reader.QueryCells(0, [12, 7], [12, 7]);
var wave = new short[Samples];
reader.ReadWaves(new UssWaveRequest(0, 0, hits[0].Frame, 1), wave.AsSpan());
var expected = new short[Samples];
Acquire(expected, 12, 7);
Console.WriteLine($"网格 (12, 7) 对应第 {hits[0].Frame} 帧，波形{(wave.AsSpan().SequenceEqual(expected) ? "逐位相同" : "不一致")}");
return report.Passed && hits.Length == 1 && wave.AsSpan().SequenceEqual(expected) ? 0 : 1;

// 代替采集卡：表面回波，加上深度随位置变化的底波。
static void Acquire(Span<short> samples, int u, int v)
{
    for (int s = 0; s < samples.Length; ++s)
    {
        double surface = Pulse(s - 60), back = 0.4 * Pulse(s - 260 - (u * 2) - v);
        samples[s] = (short)(8000 * (surface + back));
    }

    static double Pulse(double t) => Math.Exp(-t * t / 200) * Math.Cos(t * 0.63);
}
