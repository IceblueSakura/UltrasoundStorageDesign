using System;

namespace Uss.Tests;

/// <summary>
/// 旁路与派生图。
/// </summary>
internal static class SidecarTests
{
    /// <summary>采集中的主文件配旁路，封存后互相核对。</summary>
    internal static void Sidecar()
    {
        using var main = new TempFile();
        using var other = new TempFile();
        using var side = new TempFile();
        var sample = new Sample(30, 6);
        const int rows = 5, columns = 7;
        const string raster = """
            {"raster_id":"C 扫 1","source_scans":[{"scan_index":0,"scan_id":"S1"}],
             "layout":{"type":"grid","height":5,"width":7,"tile_height":3,"tile_width":4,"crs_ref":"w",
               "row_axis":{"name":"V","origin":0,"step":1,"unit":"mm"},"col_axis":{"name":"U","origin":0,"step":1,"unit":"mm"}},
             "planes":[{"name":"幅值","role":"value","dtype":"f32","components":2,"unit":"percent_fsh","quantity_kind":"amplitude"},
               {"name":"st","role":"status","dtype":"u8"},{"name":"fr","role":"source_frame","dtype":"u64","of":"幅值"}]}
            """;
        var amplitude = new float[rows * columns * 2];
        var status = new byte[rows * columns];
        var frames = new ulong[rows * columns];
        for (int c = 0; c < status.Length; ++c)
        {
            bool valid = c % 6 != 5;
            status[c] = (byte)(valid ? 1 : 0);
            frames[c] = valid ? (ulong)(c % 30) : ulong.MaxValue;
            amplitude[c * 2] = valid ? c + 0.5f : 0;
            amplitude[(c * 2) + 1] = valid ? -c : 0;
        }
        UssArray[] planes = [UssArray.From(amplitude), UssArray.From(status), UssArray.From(frames)];

        using (UssWriter writer = UssWriter.Create(main.Path))
        {
            writer.BeginScan(Sample.Options());
            sample.AppendTo(writer, 0, 30);
            writer.CompleteScan();
            using UssWriter sidecar = UssWriter.CreateSidecar(side.Path, main.Path);
            Check.Fails(UssStatus.InvalidState, () => sidecar.BeginScan(Sample.Options()), "旁路不接受 Scan");
            Check.Equal(0, sidecar.AddRaster(raster, planes, UssCompression.Zstd), "派生图序号");
            writer.Seal();
            sidecar.Seal();
        }
        sample.WriteSealed(other.Path);

        using UssReader reader = UssReader.Open(side.Path), source = UssReader.Open(main.Path), unrelated = UssReader.Open(other.Path);
        UssFileInfo info = reader.GetFileInfo();
        Check.Equal(UssFileRole.Sidecar, info.FileRole, "用途");
        Check.Equal(source.GetFileInfo().FileUuid, info.SourceFileUuid, "来源标识");
        Check.Equal(1, info.RasterCount, "派生图数");
        Check.Equal(true, info.BindsSourceContent, "绑定主文件内容");
        source.MatchSidecar(reader);
        Check.Fails(UssStatus.SidecarMismatch, () => unrelated.MatchSidecar(reader), "别的主文件");

        Check.Equal(0, reader.FindRaster("C 扫 1"), "按标识找派生图");
        Check.Fails(UssStatus.NotFound, () => reader.FindRaster("没有"), "不存在的派生图");
        Check.Equal(raster, reader.GetJson(UssJsonKind.Raster), "派生图定义");
        UssRasterInfo r = reader.GetRasterInfo(0);
        Check.Equal((3, rows, columns, 3, 4), (r.PlaneCount, r.Height, r.Width, r.TileHeight, r.TileWidth), "派生图尺寸");
        UssPlaneInfo p = reader.GetPlaneInfo(0, 0);
        Check.Equal(("幅值", "value", UssDataType.Single, 4, 2, -1), (p.Name, p.Role, p.DataType, p.ElementSize, p.Components, p.Of), "数值平面");
        Check.Equal(("fr", "source_frame", UssDataType.UInt64, 0), (reader.GetPlaneInfo(0, 2).Name, reader.GetPlaneInfo(0, 2).Role, reader.GetPlaneInfo(0, 2).DataType, reader.GetPlaneInfo(0, 2).Of), "来源平面");
        var part = new float[3 * 4 * 2];
        reader.ReadPlane<float>(0, 0, 1, 3, 2, 4, part);
        for (int y = 0; y < 3; ++y)
        {
            Check.Same<float>(amplitude.AsSpan((((1 + y) * columns) + 2) * 2, 8), part.AsSpan(y * 8, 8), "平面的一个矩形");
        }
        var all = new ulong[rows * columns];
        reader.ReadPlane<ulong>(0, 2, 0, rows, 0, columns, all);
        Check.Same<ulong>(frames, all, "来源帧");
        Check.That(UssFile.Verify(side.Path).Passed, "旁路核验");
    }
}
