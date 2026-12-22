using System;
using System.Collections.Generic;
using System.Linq;

namespace Uss.Tests;

/// <summary>
/// 单晶脉冲反射样例：一组两路 <c>i16</c>、一组一路 <c>f32</c>，三列依次为时间戳、可空的网格坐标、按路的质量。
/// </summary>
internal sealed class Sample
{
    internal const int Streams = 2;
    internal const int Samples = 40;
    internal const int FloatSamples = 5;

    internal const string PatternJson = """
        {"probes":[{"probe_id":"P0"}],"events":[{"tx_probe_id":"P0","tx_channel_id":0}],
         "streams":[[{"rx_probe_id":"P0","rx_channel_id":0},{"rx_probe_id":"P0","rx_channel_id":1}],[{"rx_probe_id":"P0","rx_channel_id":2}]]}
        """;

    internal readonly int Frames;
    internal readonly short[] Waves;
    internal readonly uint[] WavesValid;
    internal readonly float[] Envelope;
    internal readonly long[] Time;
    internal readonly int[] Cell;
    internal readonly uint[] CellValid;
    internal readonly byte[] Quality;

    internal Sample(int frames, int seed = 1)
    {
        var random = new Random(seed);
        Frames = frames;
        Waves = new short[frames * Streams * Samples];
        WavesValid = new uint[frames];
        Envelope = new float[frames * FloatSamples];
        Time = new long[frames];
        Cell = new int[frames * 2];
        CellValid = new uint[frames];
        Quality = new byte[frames * (Streams + 1)];
        for (int f = 0; f < frames; ++f)
        {
            for (int q = 0; q < Streams; ++q)
            {
                if (random.Next(10) == 0)
                {
                    continue; // 未留存的波全为 0
                }
                WavesValid[f] |= 1u << q;
                for (int s = 0; s < Samples; ++s)
                {
                    Waves[(((f * Streams) + q) * Samples) + s] = (short)random.Next(-8000, 8000);
                }
            }
            for (int s = 0; s < FloatSamples; ++s)
            {
                Envelope[(f * FloatSamples) + s] = (float)random.NextDouble();
            }
            Time[f] = 1_000_000L + (f * 500_000L);
            if (f % 7 != 3)
            {
                CellValid[f] = 1;
                Cell[f * 2] = (f % 10) - 4;
                Cell[(f * 2) + 1] = f / 10;
            }
            for (int q = 0; q <= Streams; ++q)
            {
                Quality[(f * (Streams + 1)) + q] = (byte)random.Next(4);
            }
        }
    }

    internal static UssScanOptions Options(string scanId = "S1") => new(PublicJson(scanId), PatternJson) { ShardBytes = 4000, ZoneFrames = 16 };

    internal static string PublicJson(string scanId) => $$$"""
        {"scan_id":"{{{scanId}}}","pattern":{"id":"uss.single-element","version":"1.0"},"retention":"full_wave","operator_note":"现场备注 ✓",
         "events":[{"id":"E0"}],
         "groups":[{"name":"主波","signal":{{{Signal("i16", Samples)}}},"streams":[{"id":"A","event":0},{"id":"B","event":0}]},
                   {"name":"包络","signal":{{{Signal("f32", FloatSamples)}}},"streams":[{"id":"C","event":0}]}],
         "columns":[{"name":"t","role":"timestamp_mono_ns","dtype":"i64","components":1,"scope":"frame","nullable":false},
                    {"name":"网格","role":"cell","dtype":"i32","components":2,"scope":"frame","nullable":true},
                    {"name":"q","role":"quality","dtype":"u8","components":1,"scope":"stream","nullable":false}],
         "position":null,"cell":{"column":"网格","axis_names":["U","V"],"origin":[0,0],"step":[1,1],"unit":"mm","crs_ref":"w"},
         "zone_stats":{"time":"t","cell":"网格"}}
        """;

    private static string Signal(string type, int samples) =>
        $$"""{"dtype":"{{type}}","sample_count":{{samples}},"sample_interval_ns":10,"start_delay_ns":0,"time_zero_ref":"trigger","signal_representation":"raw_rf","adc_effective_bits":{{(type == "f32" ? 0 : 14)}},"adc_bit_alignment":"{{(type == "f32" ? "none" : "lsb")}}","adc_signed":true,"amplitude_scale_mode":"linear","raw_zero_offset":0,"amplitude_scale":1,"amplitude_unit":"raw_counts"}""";

    internal void AppendTo(UssWriter writer, int from, int count) => writer.Append(count, Groups(from, count), Columns(from, count));

    internal IReadOnlyList<UssArray> Groups(int from, int count) =>
    [
        UssArray.From<short>(Waves.AsMemory(from * Streams * Samples, count * Streams * Samples), WavesValid.AsMemory(from, count)),
        UssArray.From<float>(Envelope.AsMemory(from * FloatSamples, count * FloatSamples)),
    ];

    internal IReadOnlyList<UssArray> Columns(int from, int count) =>
    [
        UssArray.From<long>(Time.AsMemory(from, count)),
        UssArray.From<int>(Cell.AsMemory(from * 2, count * 2), CellValid.AsMemory(from, count)),
        UssArray.From<byte>(Quality.AsMemory(from * (Streams + 1), count * (Streams + 1))),
    ];

    /// <summary>读回前 <paramref name="count"/> 帧，与写入内容逐项比较。</summary>
    internal void Matches(UssReader reader, int count, int scan = 0)
    {
        var waves = new short[count * Streams * Samples];
        var valid = new uint[count];
        reader.ReadWaves<short>(new UssWaveRequest(scan, 0, 0, count), waves, valid);
        Check.Same<short>(Waves.AsSpan(0, waves.Length), waves, "波形");
        Check.Same<uint>(WavesValid.AsSpan(0, count), valid, "波形的有效位");

        var envelope = new float[count * FloatSamples];
        reader.ReadWaves<float>(new UssWaveRequest(scan, 1, 0, count), envelope);
        Check.Same<float>(Envelope.AsSpan(0, envelope.Length), envelope, "包络");

        var time = new long[count];
        reader.ReadColumn<long>(scan, 0, 0, count, time);
        Check.Same<long>(Time.AsSpan(0, count), time, "时间戳");

        var cell = new int[count * 2];
        reader.ReadColumn<int>(scan, 1, 0, count, cell, valid);
        Check.Same<int>(Cell.AsSpan(0, cell.Length), cell, "网格坐标");
        Check.Same<uint>(CellValid.AsSpan(0, count), valid, "网格坐标的有效位");

        var quality = new byte[count * (Streams + 1)];
        reader.ReadColumn<byte>(scan, 2, 0, count, quality);
        Check.Same<byte>(Quality.AsSpan(0, quality.Length), quality, "质量");
    }

    /// <summary>写出一个完整并已封存的文件。</summary>
    internal void WriteSealed(string path)
    {
        using UssWriter writer = UssWriter.Create(path);
        writer.BeginScan(Options());
        AppendTo(writer, 0, Frames);
        writer.CompleteScan();
        writer.Seal();
    }

    internal static bool IsWindows => Environment.OSVersion.Platform == PlatformID.Win32NT;

    internal static int[] Range(int count) => Enumerable.Range(0, count).ToArray();
}
