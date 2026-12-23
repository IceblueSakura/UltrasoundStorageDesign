#include "support.hpp"

#include <chrono>
#include <thread>
#include <unordered_set>

using namespace uss;
using namespace uss::test;

namespace {

void write_main(const std::string &path, const Input &in, const Sample &s) {
    Writer w(path, "", {});
    w.begin_scan(options(s));
    in.append_to(w, 0, in.frames);
    w.complete_scan(USS_END_NORMAL, 0);
    w.seal();
}

std::string grid_json(u32 h, u32 w, u32 th, u32 tw, const std::string &id = "C1") {
    return R"({"raster_id":")" + id + R"(","source_scans":[{"scan_index":0,"scan_id":"S1"}],
      "layout":{"type":"grid","height":)" + std::to_string(h) + R"(,"width":)" + std::to_string(w) + R"(,"tile_height":)" + std::to_string(th) +
           R"(,"tile_width":)" + std::to_string(tw) + R"(,"crs_ref":"w","row_axis":{"name":"V","origin":0,"step":0.5,"unit":"mm"},
      "col_axis":{"name":"U","origin":0,"step":0.5,"unit":"mm"}},
      "planes":[{"name":"amp","role":"value","dtype":"f32","unit":"percent_fsh","quantity_kind":"amplitude"},
        {"name":"tof","role":"value","dtype":"i32","components":2,"unit":"ns","quantity_kind":"time"},
        {"name":"st","role":"status","dtype":"u8"},{"name":"fr","role":"source_frame","dtype":"u64"},
        {"name":"k","role":"source_stream","dtype":"u32","of":"amp"}]})";
}

struct Planes {
    std::vector<Bytes> data;
    std::vector<uss_input> inputs() const {
        std::vector<uss_input> v;
        for (auto &d : data) v.push_back({d.data(), d.size(), nullptr, 0});
        return v;
    }
};

Planes make_planes(const RasterDef &d, u64 frames, u32 streams, u32 seed) {
    Random rng(seed);
    const u64 cells = u64(d.height) * d.width;
    Planes p;
    std::vector<u8> status(cells);
    for (auto &x : status) x = u8(rng() % 6);
    for (auto &pl : d.planes) {
        Bytes b(std::size_t(cells * pl.components * pl.elem_size));
        for (u64 c = 0; c < cells; ++c)
            for (u32 k = 0; k < pl.components; ++k) {
                u8 *at = b.data() + (c * pl.components + k) * pl.elem_size;
                if (pl.role == "status") *at = status[c];
                else if (pl.role == "source_frame") store<u64>(at, status[c] ? rng() % frames : UINT64_MAX);
                else if (pl.role == "source_stream") store<u32>(at, status[c] ? rng() % streams : UINT32_MAX);
                else if (pl.role == "value" && status[c] != 1) continue;
                else if (pl.dtype == USS_F32) store<float>(at, float(c) * 0.25f + 1);
                else if (pl.dtype == USS_F64) store<double>(at, double(c) * 0.25 + k);
                else store<i32>(at, i32(c * 3 + k) + 1);
            }
        p.data.push_back(std::move(b));
    }
    return p;
}

} // namespace

TEST_SUITE("raster") {
    TEST_CASE("旁路写入派生图后按任意矩形读回，并与主文件配对") {
        TempFile main_path, side_path;
        const Sample s = single_element("S1", {{"i16", 2, 32}});
        write_main(main_path.str(), Input::make(s, 60, 1), s);
        Random rng(17);
        std::vector<std::pair<RasterDef, Planes>> expected;
        {
            Writer w(side_path.str(), main_path.str(), "", {});
            CHECK(status_of([&] { w.seal(); }) == USS_ERR_INVALID_STATE);
            CHECK(status_of([&] { w.begin_scan(options(s)); }) == USS_ERR_INVALID_STATE);
            for (int i = 0; i < 12; ++i) {
                const std::string json = grid_json(1 + rng() % 40, 1 + rng() % 40, 1 + rng() % 20, 1 + rng() % 20, "C" + std::to_string(i));
                const RasterDef d = parse_raster_definition(json, USS_ERR_INVALID_DEFINITION);
                const Planes p = make_planes(d, 60, 2, rng());
                CHECK(w.add_raster(json, p.inputs(), uss_compression(i % 3)) == u32(i));
                if (i == 0) CHECK(status_of([&] { w.add_raster(json, p.inputs(), USS_COMPRESS_LZ4); }) == USS_ERR_INVALID_DEFINITION); // 标识重复
                expected.emplace_back(d, p);
            }
            w.seal();
        }
        Reader r(side_path.str(), USS_OPEN_SEALED_ONLY), m(main_path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(r.slot().source_file_uuid == m.slot().file_uuid);
        CHECK(r.slot().source_root_xxh3 == m.slot().root_xxh3);
        for (u32 i = 0; i < expected.size(); ++i) {
            const auto &[d, p] = expected[i];
            for (int t = 0; t < 40; ++t) {
                const u32 plane = rng() % u32(d.planes.size()), row = rng() % d.height, col = rng() % d.width;
                const u32 rows = rng() % (d.height - row + 1), cols = rng() % (d.width - col + 1);
                const std::size_t cell = d.planes[plane].components * d.planes[plane].elem_size;
                Bytes out(rows * cols * cell);
                r.read_plane(i, plane, row, rows, col, cols, out);
                bool same = true;
                for (u32 y = 0; y < rows; ++y)
                    same &= !cols || std::memcmp(out.data() + y * cols * cell, p.data[plane].data() + ((row + y) * d.width + col) * cell, cols * cell) == 0;
                CHECK(same);
            }
        }
        const Report report = verify_file(side_path.str(), USS_OPEN_SEALED_ONLY, false);
        CHECK_MESSAGE(report.passed, report.json);
    }

    TEST_CASE("核验一张大图时按瓦片汇报进度，并可中途取消") {
        TempFile main_path, side_path;
        const Sample s = single_element("S1", {{"i16", 1, 32}});
        write_main(main_path.str(), Input::make(s, 60, 1), s);
        const std::string json = grid_json(8, 8, 4, 4);
        const RasterDef d = parse_raster_definition(json, USS_ERR_INVALID_DEFINITION);
        {
            Writer w(side_path.str(), main_path.str(), "", {});
            w.add_raster(json, make_planes(d, 60, 1, 5).inputs(), USS_COMPRESS_LZ4);
            w.seal();
        }
        auto run = [&](std::size_t stop) {
            std::vector<u64> seen;
            const uss_status status = status_of([&] {
                verify_file(side_path.str(), USS_OPEN_SEALED_ONLY, false, [&](u64 done, u64) {
                    seen.push_back(done);
                    std::this_thread::sleep_for(std::chrono::milliseconds(51)); // 比汇报间隔长，使每一步都汇报
                    return seen.size() <= stop;
                });
            });
            CHECK(status == (stop == SIZE_MAX ? USS_OK : USS_ERR_CANCELLED));
            return seen;
        };
        const std::vector<u64> all = run(SIZE_MAX);
        CHECK(std::is_sorted(all.begin(), all.end()));
        CHECK(std::unordered_set<u64>(all.begin(), all.end()).size() >= d.tile_count());
        CHECK(run(all.size() - 5).size() == all.size() - 4);
    }

    TEST_CASE("点集、多来源与不成立的定义") {
        const std::string points = R"({"raster_id":"P","source_scans":[{"scan_index":0,"scan_id":"S1"}],
          "layout":{"type":"points","count":5000,"tile_points":1024,"crs_ref":"w"},
          "planes":[{"name":"d","role":"value","dtype":"f64","unit":"mm","quantity_kind":"depth"},{"name":"s","role":"status","dtype":"u8"},
            {"name":"xyz","role":"coord","dtype":"f64","components":3}]})";
        const RasterDef d = parse_raster_definition(points, USS_ERR_INVALID_DEFINITION);
        CHECK(d.tile_count() == 15);
        const RasterDef many = parse_raster_definition(replaced(points, R"([{"scan_index":0,"scan_id":"S1"}])",
            R"([{"scan_index":7,"scan_id":"S8"},{"scan_index":0,"scan_id":"S1"},{"scan_index":3,"scan_id":"S4"}])"), USS_ERR_INVALID_DEFINITION);
        CHECK(many.sources[0].first == 7);
        for (u32 i = 0; i < 9; ++i) CHECK(many.has_source(i) == (i == 0 || i == 3 || i == 7));
        auto bad = [&](const std::string &json, const std::string &from, const std::string &to) {
            return status_of([&] { parse_raster_definition(replaced(json, from, to), USS_ERR_INVALID_DEFINITION); }) == USS_ERR_INVALID_DEFINITION;
        };
        CHECK(bad(points, R"(,
            {"name":"xyz","role":"coord","dtype":"f64","components":3})", ""));
        CHECK(bad(points, R"("components":3)", R"("components":4)"));
        const std::string grid = grid_json(10, 10, 4, 4);
        CHECK(bad(grid, R"({"name":"st","role":"status","dtype":"u8"},)", ""));
        CHECK(bad(grid, R"("dtype":"u64")", R"("dtype":"u32")"));
        CHECK(bad(grid, R"("of":"amp")", R"("of":"st")"));
        CHECK(bad(grid, R"("name":"tof")", R"("name":"amp")"));
        CHECK(bad(grid, R"("height":10)", R"("height":0)"));
        CHECK(bad(grid, R"([{"scan_index":0,"scan_id":"S1"}])", R"([{"scan_index":0,"scan_id":"S1"},{"scan_index":1,"scan_id":"S2"}])"));

        TempFile main_path, side_path;
        const Sample s = single_element("S1", {{"i16", 1, 32}});
        write_main(main_path.str(), Input::make(s, 60, 1), s);
        {
            Writer w(side_path.str(), main_path.str(), "", {});
            const Planes p = make_planes(d, 60, 1, 5);
            w.add_raster(points, p.inputs(), USS_COMPRESS_LZ4);
            CHECK(status_of([&] { w.add_raster(replaced(replaced(points, "\"P\"", "\"Q\""), "\"S1\"", "\"S9\""), p.inputs(), USS_COMPRESS_LZ4); }) == USS_ERR_INVALID_DEFINITION);
            const RasterDef gd = parse_raster_definition(grid, USS_ERR_INVALID_DEFINITION);
            Planes g = make_planes(gd, 60, 1, 6);
            store<u64>(g.data[3].data(), 60); // 帧号越界
            CHECK(status_of([&] { w.add_raster(grid, g.inputs(), USS_COMPRESS_LZ4); }) == USS_ERR_INVALID_ARGUMENT);
            w.seal();
            Reader r(side_path.str(), USS_OPEN_SEALED_ONLY);
            Bytes xyz(5000 * 24);
            r.read_plane(0, 2, 0, 5000, 0, 1, xyz);
            CHECK(xyz == p.data[2]);
        }
        CHECK(verify_file(side_path.str(), USS_OPEN_SEALED_ONLY, false).passed);
    }

    TEST_CASE("旁路中断后只留下已提交的派生图") {
        TempFile main_path, side_path;
        const Sample s = single_element("S1", {{"i16", 1, 32}});
        write_main(main_path.str(), Input::make(s, 10, 1), s);
        const std::string a = grid_json(6, 5, 4, 4, "A"), b = grid_json(6, 5, 4, 4, "B");
        const Planes p = make_planes(parse_raster_definition(a, USS_ERR_INVALID_DEFINITION), 10, 1, 5);
        {
            Writer w(side_path.str(), main_path.str(), "", {});
            w.add_raster(a, p.inputs(), USS_COMPRESS_LZ4);
            test_io_hook = [](IoOp op, u64, ByteView) {
                if (op == IoOp::Sync) fail(USS_ERR_IO, "注入的错误");
            };
            CHECK(status_of([&] { w.add_raster(b, p.inputs(), USS_COMPRESS_LZ4); }) == USS_ERR_IO);
            test_io_hook = nullptr;
        }
        repair_seal(side_path.str(), 5);
        Reader r(side_path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(r.root().n_rasters == 1);
        CHECK(verify_file(side_path.str(), USS_OPEN_SEALED_ONLY, false).passed);
    }

    TEST_CASE("主文件封存前新建的旁路，封存时补绑内容指纹") {
        const Sample s = single_element("S1", {{"i16", 1, 32}});
        const Input in = Input::make(s, 10, 1);
        const std::string a = grid_json(6, 5, 4, 4, "A");
        const Planes p = make_planes(parse_raster_definition(a, USS_ERR_INVALID_DEFINITION), 10, 1, 5);
        for (const bool seal_main_first : {true, false}) {
            TempFile main_path, side_path;
            Writer w(main_path.str(), "", {});
            w.begin_scan(options(s));
            in.append_to(w, 0, 10);
            w.flush();
            Writer side(side_path.str(), main_path.str(), "", {});
            CHECK(status_of([&] { side.add_raster(a, p.inputs(), USS_COMPRESS_LZ4); }) == USS_ERR_INVALID_DEFINITION); // 来源 Scan 尚未完成
            w.complete_scan(USS_END_NORMAL, 0);
            side.add_raster(a, p.inputs(), USS_COMPRESS_LZ4);
            if (seal_main_first) w.seal();
            side.seal();
            if (!seal_main_first) w.seal();
            const Reader m(main_path.str(), USS_OPEN_SEALED_ONLY), r(side_path.str(), USS_OPEN_SEALED_ONLY);
            CHECK(r.slot().source_file_uuid == m.slot().file_uuid);
            CHECK(((r.slot().optional_features & kBindsSourceRoot) != 0) == seal_main_first);
            CHECK(r.slot().source_root_xxh3 == (seal_main_first ? m.slot().root_xxh3 : 0));
        }
    }

    TEST_CASE("主文件改名后原路径换成别的文件：旁路仍绑定原来的主文件") {
        TempFile main_path, moved_path, side_path;
        const Sample s = single_element("S1", {{"i16", 1, 32}});
        const Input in = Input::make(s, 10, 1);
        const std::string a = grid_json(6, 5, 4, 4, "A");
        const Planes p = make_planes(parse_raster_definition(a, USS_ERR_INVALID_DEFINITION), 10, 1, 5);
        auto w = std::make_unique<Writer>(main_path.str(), "", Uuid{});
        w->begin_scan(options(s));
        in.append_to(*w, 0, 10);
        w->complete_scan(USS_END_NORMAL, 0);
        Writer side(side_path.str(), main_path.str(), "", {});
        side.add_raster(a, p.inputs(), USS_COMPRESS_LZ4);
        w->seal();
        w.reset();
        std::filesystem::rename(native_path(main_path.str()), native_path(moved_path.str()));
        write_main(main_path.str(), in, s);
        side.seal();
        const Reader m(moved_path.str(), USS_OPEN_SEALED_ONLY), r(side_path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(r.slot().source_file_uuid == m.slot().file_uuid);
        CHECK((r.slot().optional_features & kBindsSourceRoot) != 0);
        CHECK(r.slot().source_root_xxh3 == m.slot().root_xxh3);
    }

    TEST_CASE("封存旁路时读不到主文件：报错而不是悄悄少绑定，处理后可以重试") {
        TempFile main_path, side_path;
        const Sample s = single_element("S1", {{"i16", 1, 32}});
        const std::string a = grid_json(6, 5, 4, 4, "A");
        const Planes p = make_planes(parse_raster_definition(a, USS_ERR_INVALID_DEFINITION), 10, 1, 5);
        Writer w(main_path.str(), "", {});
        w.begin_scan(options(s));
        Input::make(s, 10, 1).append_to(w, 0, 10);
        w.complete_scan(USS_END_NORMAL, 0);
        Writer side(side_path.str(), main_path.str(), "", {});
        side.add_raster(a, p.inputs(), USS_COMPRESS_LZ4);
        w.seal();
        auto put = [&](const Bytes &head) {
            std::fstream f(native_path(main_path.str()), std::ios::binary | std::ios::in | std::ios::out);
            f.write(reinterpret_cast<const char *>(head.data()), std::streamsize(head.size()));
        };
        const Bytes good = read_all(main_path.str());
        put(Bytes(kHeaderSize));
        CHECK(status_of([&] { side.seal(); }) == USS_ERR_CORRUPT_HEADER);
        uss_writer_progress state{};
        side.progress(state);
        CHECK(state.state == USS_WRITER_IDLE);
        put(Bytes(good.begin(), good.begin() + kHeaderSize));
        side.seal();
        CHECK(Reader(side_path.str(), USS_OPEN_SEALED_ONLY).slot().source_root_xxh3 == Reader(main_path.str(), USS_OPEN_SEALED_ONLY).slot().root_xxh3);
    }

    TEST_CASE("区域、拼接组与复检目标的引用") {
        TempFile path;
        Writer w(path.str(), "", {});
        const std::string region = R"({"region_index":0,"region_id":"R1","bounds":{"unit":"mm","min":[0,0],"max":[5,5]}})";
        CHECK(status_of([&] { w.add_region(replaced(region, "\"region_index\":0", "\"region_index\":1")); }) == USS_ERR_INVALID_DEFINITION);
        CHECK(w.add_region(region) == 0);
        CHECK(status_of([&] { w.add_region(replaced(region, "\"region_index\":0", "\"region_index\":1")); }) == USS_ERR_INVALID_DEFINITION); // 标识重复
        Sample a = single_element("A", {{"i16", 1, 8}}), b = single_element("B", {{"i16", 1, 8}});
        a.public_json = replaced(a.public_json, "\"retention\"", "\"region_refs\":[\"R1\"],\"retention\"");
        const std::string target = R"("reinspection_targets":[{"target_scan_id":"A","target_scan_index":0,"reason":"复检"}],"retention")";
        b.public_json = replaced(b.public_json, "\"retention\"", target);
        CHECK(status_of([&] { w.begin_scan(options(b)); }) == USS_ERR_INVALID_DEFINITION); // 目标尚不存在
        const Input ia = Input::make(a, 5, 1), ib = Input::make(b, 5, 2);
        w.begin_scan(options(a));
        ia.append_to(w, 0, 5);
        w.complete_scan(USS_END_NORMAL, 0);
        w.begin_scan(options(b));
        ib.append_to(w, 0, 5);
        w.complete_scan(USS_END_NORMAL, 0);
        const std::string group = R"({"group_index":0,"group_id":"G","role":"stitched_composite","region_refs":["R1"],
          "members":[{"scan_index":0,"scan_id":"A"},{"scan_index":1,"scan_id":"B"}]})";
        CHECK(status_of([&] { w.add_scan_group(replaced(group, "\"scan_id\":\"B\"", "\"scan_id\":\"C\"")); }) == USS_ERR_INVALID_DEFINITION);
        CHECK(status_of([&] { w.add_scan_group(replaced(group, "[\"R1\"]", "[\"R2\"]")); }) == USS_ERR_INVALID_DEFINITION);
        CHECK(w.add_scan_group(group) == 0);
        CHECK(status_of([&] { w.add_raster(grid_json(2, 2, 2, 2), {}, USS_COMPRESS_LZ4); }) == USS_ERR_INVALID_STATE);
        w.seal();
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(r.definition(kEntryRegion, 0) == region);
        CHECK(r.definition(kEntryScanGroup, 0) == group);
        CHECK(verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed);
    }
}
