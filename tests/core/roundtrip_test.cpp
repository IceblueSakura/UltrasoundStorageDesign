#include "support.hpp"

#include <chrono>
#include <thread>

using namespace uss;
using namespace uss::test;

TEST_SUITE("roundtrip") {
    TEST_CASE("最小闭环：写入、刷新、封存、读回、核验") {
        for (auto compression : {USS_COMPRESS_LZ4, USS_COMPRESS_ZSTD, USS_COMPRESS_NONE}) {
            TempFile path;
            const Sample s = single_element("S1", {{"i16", 1, 500}, {"u8", 3, 77}, {"f32", 2, 40}});
            const Input in = Input::make(s, 700, 11);
            {
                Writer w(path.str(), R"({"producer":{"system_name":"t"}})", {});
                CHECK(w.begin_scan(options(s, compression)) == 0);
                for (u64 at = 0; at < 700; at += 100) {
                    in.append_to(w, at, 100);
                    if (at == 300) w.flush();
                }
                w.complete_scan(USS_END_NORMAL, 0);
                w.seal();
            }
            Reader r(path.str(), USS_OPEN_SEALED_ONLY);
            CHECK(r.slot().lifecycle == kSealed);
            CHECK(r.container_meta() == R"({"producer":{"system_name":"t"}})");
            CHECK(r.scan(0).public_json == s.public_json);
            CHECK(r.scan_detail(0).n_frames == 700);
            CHECK(in.matches(r, 0, 700));
            const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false);
            CHECK_MESSAGE(report.passed, report.json);
        }
    }

    TEST_CASE("核验报告进度，并可中途取消") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 2, 500}});
        const Input in = Input::make(s, 400, 3);
        {
            Writer w(path.str(), "", {});
            w.begin_scan(options(s));
            in.append_to(w, 0, 400);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        std::vector<u64> seen;
        u64 size = 0;
        const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false, [&](u64 done, u64 total) {
            // 停留得比汇报间隔长，使每个数据块都汇报一次。
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            seen.push_back(done);
            size = total;
            return true;
        });
        CHECK(report.passed);
        CHECK(size == read_all(path.str()).size());
        CHECK(seen.size() > 2);
        CHECK(seen.front() == 0);
        CHECK(seen.back() == size);
        CHECK(std::is_sorted(seen.begin(), seen.end()));
        for (std::size_t stop = 0; stop < seen.size(); ++stop) {
            std::size_t calls = 0;
            CHECK(status_of([&] {
                verify_file(path.str(), USS_OPEN_SEALED_ONLY, false, [&](u64, u64) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(60));
                    return calls++ != stop;
                });
            }) == USS_ERR_CANCELLED);
            CHECK(calls == stop + 1);
        }
    }

    TEST_CASE("超过 260 个字符的路径") {
        // Windows 的普通写法限 260 个字符；本库自行换成长路径写法，测试代码也要这样建立目录。
        std::filesystem::path root = std::filesystem::temp_directory_path() / ("uss-long-" + std::to_string(process_id()));
        std::filesystem::path dir = root;
        while (dir.u8string().size() < 400) dir /= std::string(60, 'd');
#if defined(_WIN32)
        const std::wstring prefix = L"\\\\?\\";
        for (std::filesystem::path p = root; p != dir; p /= std::string(60, 'd')) std::filesystem::create_directory(prefix + p.wstring());
        std::filesystem::create_directory(prefix + dir.wstring());
        root = prefix + root.wstring();
#else
        std::filesystem::create_directories(dir);
#endif
        const std::u8string name = (dir / native_path("波形.uss")).u8string();
        const std::string path(name.begin(), name.end());
        const Sample s = single_element("S1", {{"i16", 1, 24}});
        const Input in = Input::make(s, 20, 8);
        // 建到一半失败时，已建的文件要能删掉，路径可以再用。
        CHECK(status_of([&] { Writer w(path, path + ".none", "", {}); }) == USS_ERR_FILE_NOT_FOUND);
        {
            Writer w(path, "", {});
            CHECK(status_of([&] { Writer again(path, "", {}); }) == USS_ERR_ALREADY_EXISTS);
            w.begin_scan(options(s));
            in.append_to(w, 0, 20);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        {
            Reader r(path, USS_OPEN_SEALED_ONLY);
            CHECK(in.matches(r, 0, 20));
        }
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }

    TEST_CASE("任意分块参数和任意选择与直接切片一致") {
        Random rng(5);
        for (int round = 0; round < 25; ++round) {
            TempFile path;
            const u32 k = 1 + rng() % 70, samples = 1 + rng() % 90;
            const Sample s = single_element("S1", {{rng() % 2 ? "i16" : "i32", k, samples}});
            const u64 n = 1 + rng() % 200;
            const Input in = Input::make(s, n, rng(), round % 3 == 0 ? 0.95 : 0.2);
            {
                Writer w(path.str(), "", {});
                ScanOptions o = options(s, round % 2 ? USS_COMPRESS_LZ4 : USS_COMPRESS_ZSTD);
                o.stream_tile = 1 + rng() % 20;
                o.subchunk_bytes = 1 + rng() % 5000;
                o.shard_bytes = 1 + rng() % 60000;
                o.zone_frames = 1 + rng() % 90;
                w.begin_scan(o);
                for (u64 at = 0; at < n;) {
                    const u64 take = std::min<u64>(n - at, 1 + rng() % 40);
                    in.append_to(w, at, take);
                    at += take;
                    if (rng() % 4 == 0) w.flush();
                }
                w.complete_scan(USS_END_USER_STOP, 7);
                w.seal();
            }
            Reader r(path.str(), USS_OPEN_SEALED_ONLY);
            REQUIRE(in.matches(r, 0, n));
            REQUIRE(verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed);
            const GroupDef &g = in.def.groups[0];
            for (int i = 0; i < 40; ++i) {
                WaveRequest q;
                std::vector<u64> frames;
                if (rng() % 2) {
                    for (u32 j = rng() % 30; j; --j) frames.push_back(rng() % n);
                    q.frame_indices = frames.empty() ? nullptr : frames.data();
                    q.frame_count = frames.size();
                } else {
                    q.frame_start = rng() % n;
                    q.frame_count = rng() % (n - q.frame_start + 1);
                }
                q.stream_start = rng() % k, q.stream_count = rng() % (k - q.stream_start + 1);
                q.sample_start = rng() % samples, q.sample_count = rng() % (samples - q.sample_start + 1);
                q.streaming = rng() % 2;
                const u64 piece = u64(q.sample_count) * g.elem_size, words = row_words(k);
                Bytes out(std::size_t(q.frame_count * q.stream_count * piece));
                std::vector<u32> valid(std::size_t(q.frame_count * words));
                r.read_waves(q, out, valid.data(), valid.size());
                bool same = true;
                for (u64 f = 0; f < q.frame_count; ++f) {
                    const u64 frame = q.frame_indices ? frames[f] : q.frame_start + f;
                    same &= std::memcmp(valid.data() + f * words, in.wave_valid[0].data() + frame * words, words * 4) == 0;
                    for (u32 a = 0; a < q.stream_count && piece; ++a)
                        same &= std::memcmp(out.data() + (f * q.stream_count + a) * piece,
                                            in.waves[0].data() + ((frame * k + q.stream_start + a) * samples + q.sample_start) * g.elem_size, piece) == 0;
                }
                CHECK(same);
            }
        }
    }

    TEST_CASE("按位置查找与逐帧扫描一致") {
        TempFile path;
        const Sample s = single_element("S1", {{"u8", 1, 4}});
        const u64 n = 5000;
        const Input in = Input::make(s, n, 21);
        {
            Writer w(path.str(), "", {});
            ScanOptions o = options(s);
            o.zone_frames = 200;
            w.begin_scan(o);
            in.append_to(w, 0, n);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        Random rng(22);
        for (int i = 0; i < 100; ++i) {
            i32 lo[3] = {i32(rng() % 60) - 8, i32(rng() % 110) - 8, 0}, hi[3] = {lo[0] + i32(rng() % 5), lo[1] + i32(rng() % 5), 0};
            std::vector<u64> expected, got;
            for (u64 f = 0; f < n; ++f) {
                if (!bit_at(in.column_valid[1].data(), 1, f, 0)) continue;
                const i32 u = load<i32>(in.columns[1].data() + f * 8), v = load<i32>(in.columns[1].data() + f * 8 + 4);
                if (u >= lo[0] && u <= hi[0] && v >= lo[1] && v <= hi[1]) expected.push_back(f);
            }
            r.query_cells(0, lo, hi, [&](u64 f, u32 slot) { got.push_back(f + slot); });
            CHECK(got == expected);
        }
    }

    TEST_CASE("FMC 样例：一万六千路按规则写法声明") {
        // 写入端不开放未定案的采集类型，这里只用内部入口检验格式装得下。
        const u32 tx = 128, rx = 128, samples = 100;
        std::string events;
        for (u32 i = 0; i < tx; ++i) events += (i ? "," : "") + (R"({"id":"T)" + std::to_string(i) + R"("})");
        Sample s;
        s.public_json = R"({"scan_id":"F","pattern":{"id":"uss.fmc","version":"0.1"},"retention":"full_wave","events":[)" + events +
                        R"(],"groups":[{"name":"M","signal":)" + signal_json("i16", samples) + R"(,"streams":{"count":16384,"per_event":128}}],
                        "columns":[{"name":"ev","role":"device_status","dtype":"u32","components":1,"scope":"event","nullable":true}]})";
        const Input in = Input::make(s, 6, 31, 0.3);
        CHECK(in.def.total_streams == tx * rx);
        TempFile path;
        {
            Writer w(path.str(), "", {});
            ScanOptions o = options(s);
            CHECK(status_of([&] { w.begin_scan(o); }) == USS_ERR_UNSUPPORTED_PATTERN);
            o.allow_unchecked_pattern = true;
            w.begin_scan(o);
            in.append_to(w, 0, 6);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(r.scan(0).pattern_check == USS_PATTERN_NOT_CHECKED);
        CHECK(in.matches(r, 0, 6));
        CHECK(verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed);
    }

    TEST_CASE("多个 Scan、空 Scan 取消与状态约束") {
        TempFile path;
        Writer w(path.str(), "", {});
        CHECK(status_of([&] { Writer again(path.str(), "", {}); }) == USS_ERR_ALREADY_EXISTS);
        CHECK(status_of([&] { w.seal(); }) == USS_ERR_INVALID_STATE);
        const Sample a = single_element("A", {{"i16", 1, 32}}), b = single_element("B", {{"u8", 2, 9}});
        const Input ia = Input::make(a, 50, 1), ib = Input::make(b, 30, 2);
        w.begin_scan(options(a));
        CHECK(status_of([&] { w.begin_scan(options(b)); }) == USS_ERR_INVALID_STATE);
        CHECK(status_of([&] { w.complete_scan(USS_END_NORMAL, 0); }) == USS_ERR_INVALID_STATE);
        ia.append_to(w, 0, 50);
        CHECK(status_of([&] { w.cancel_empty_scan(0); }) == USS_ERR_INVALID_STATE);
        CHECK(status_of([&] { w.seal(); }) == USS_ERR_INVALID_STATE);
        w.complete_scan(USS_END_FAULT, -3);
        CHECK(status_of([&] { w.begin_scan(options(a)); }) == USS_ERR_INVALID_DEFINITION); // 重复 scan_id
        const Sample c = single_element("C", {{"i16", 1, 8}});
        w.begin_scan(options(c));
        w.cancel_empty_scan(5);
        CHECK(w.begin_scan(options(b)) == 2);
        ib.append_to(w, 0, 30);
        w.complete_scan(USS_END_NORMAL, 0);
        w.seal();
        CHECK(status_of([&] { w.begin_scan(options(c)); }) == USS_ERR_INVALID_STATE);
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(r.root().n_scans == 3);
        CHECK(r.root().n_scans_completed == 2);
        CHECK(r.scan_detail(0).end_reason_code == -3);
        CHECK(r.scan_detail(1).storage_state == kScanCancelled);
        CHECK(ia.matches(r, 0, 50));
        CHECK(ib.matches(r, 2, 30));
        CHECK(status_of([&] { r.scan(3); }) == USS_ERR_NOT_FOUND);
        CHECK(verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed);
    }

    TEST_CASE("不合格的批次整批拒绝，不影响之后的写入") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 2, 16}});
        const Input in = Input::make(s, 40, 3);
        Writer w(path.str(), "", {});
        ScanOptions o = options(s);
        o.strict_missing = true;
        w.begin_scan(o);
        in.append_to(w, 0, 20);
        auto rejected = [&](auto &&spoil) {
            Input bad = in;
            spoil(bad);
            const uss_status st = status_of([&] { bad.append_to(w, 20, 20); });
            uss_writer_progress p{};
            w.progress(p);
            CHECK(p.accepted_frames == 20);
            CHECK(p.state == USS_WRITER_SCANNING);
            return st;
        };
        CHECK(rejected([](Input &b) { b.wave_valid[0][25] |= 1u << 9; }) == USS_ERR_INVALID_ARGUMENT);
        CHECK(rejected([](Input &b) { b.columns[3][2 * 30] = 4; }) == USS_ERR_INVALID_ARGUMENT);
        CHECK(rejected([](Input &b) { b.column_valid[0][30] = 0; }) == USS_ERR_INVALID_ARGUMENT);
        CHECK(rejected([](Input &b) { b.wave_valid[0][30] = 0, b.waves[0][30 * 64] = 1; }) == USS_ERR_INVALID_ARGUMENT);
        CHECK(rejected([](Input &b) { b.waves.pop_back(); }) == USS_ERR_INVALID_ARGUMENT);
        std::vector<uss_input> g, c;
        for (std::size_t i = 0; i < in.waves.size(); ++i) g.push_back({in.waves[i].data(), 20 * in.def.groups[i].frame_bytes(), nullptr, 0});
        for (std::size_t i = 0; i < in.columns.size(); ++i) c.push_back({in.columns[i].data(), 20 * in.def.columns[i].frame_bytes(), nullptr, 0});
        g[0].valid_len = 80; // 有长度、没有位图：多半是调用方弄丢了指针，不能当作全部有值
        CHECK(status_of([&] { w.append(20, g, c); }) == USS_ERR_INVALID_ARGUMENT);
        in.append_to(w, 20, 20);
        w.complete_scan(USS_END_NORMAL, 0);
        w.seal();
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(in.matches(r, 0, 40));
    }

    TEST_CASE("写满后头段会超限的分块参数：开始 Scan 时就拒绝") {
        TempFile path;
        const Sample s = single_element("S1", {{"i8", 2000, 1}});
        Writer w(path.str(), "", {});
        ScanOptions o = options(s);
        o.stream_tile = 1, o.subchunk_bytes = 1, o.shard_bytes = 16u << 20; // 8388 帧 × 2000 块 × 32 字节
        CHECK(status_of([&] { w.begin_scan(o); }) == USS_ERR_OUT_OF_RANGE);
        uss_writer_progress p{};
        w.progress(p);
        CHECK(p.state == USS_WRITER_IDLE);
        o.shard_bytes = 1u << 20;
        CHECK(w.begin_scan(o) == 0);
    }

    TEST_CASE("读取失败时目标缓冲不变，超出预算须明说") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 1, 256}});
        const Input in = Input::make(s, 400, 3, 0);
        {
            Writer w(path.str(), "", {});
            ScanOptions o = options(s);
            o.shard_bytes = 20000;
            w.begin_scan(o);
            in.append_to(w, 0, 400);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        LeafEntry last;
        {
            Reader r(path.str(), USS_OPEN_SEALED_ONLY);
            r.directory().visit({kEntryShard, 0, 0, 0}, {kEntryShard, 0, 0, UINT64_MAX}, [&](const LeafEntry &e) { return last = e, true; });
        }
        Bytes file = read_all(path.str());
        file[std::size_t(last.object_offset + last.payload_len)] ^= 1;
        write_all(path.str(), file);
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        WaveRequest q;
        q.frame_count = 400, q.stream_count = 1, q.sample_count = 256;
        Bytes out(400 * 512, 0xAB);
        CHECK(status_of([&] { r.read_waves(q, out, nullptr, 0); }) == USS_ERR_CORRUPT_DATA);
        CHECK(std::all_of(out.begin(), out.end(), [](u8 b) { return b == 0xAB; }));
        q.staging_budget = 1000;
        CHECK(status_of([&] { r.read_waves(q, out, nullptr, 0); }) == USS_ERR_EXCEEDS_STAGING_BUDGET);
        q.frame_count = 401;
        CHECK(status_of([&] { r.read_waves(q, out, nullptr, 0); }) != USS_OK);
        // 损坏之前的帧仍可读，报告给出可信帧数。
        q = {};
        q.frame_count = last.key.ordinal, q.stream_count = 1, q.sample_count = 256;
        Bytes good(std::size_t(last.key.ordinal * 512));
        r.read_waves(q, good, nullptr, 0);
        CHECK(std::equal(good.begin(), good.end(), in.waves[0].begin()));
        const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false);
        CHECK(!report.passed);
        CHECK(report.json.find("\"first_blocker\"") != std::string::npos);
        CHECK(report.json.find("\"declared_frames\": 400") != std::string::npos);
    }
}

TEST_SUITE("live") {
    TEST_CASE("边写边读只看到已提交的帧") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 1, 64}});
        const Input in = Input::make(s, 1000, 9);
        Writer w(path.str(), "", {});
        CHECK(status_of([&] { Reader r(path.str(), USS_OPEN_SEALED_ONLY); }) == USS_ERR_NOT_SEALED);
        Reader r(path.str(), USS_OPEN_LIVE_READ);
        CHECK(r.root().n_scans == 0);
        w.begin_scan(options(s));
        CHECK(!r.refresh());
        for (u64 at = 0; at < 1000; at += 50) {
            in.append_to(w, at, 50);
            CHECK(!r.refresh());
            w.flush();
            CHECK(r.refresh());
            CHECK(r.scan_detail(0).n_frames == at + 50);
            CHECK(in.matches(r, 0, at + 50));
        }
        w.complete_scan(USS_END_NORMAL, 0);
        w.seal();
        CHECK(r.refresh());
        CHECK(r.slot().lifecycle == kSealed);
        CHECK(in.matches(r, 0, 1000));
    }

    TEST_CASE("写者互斥") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 1, 64}});
        const Input in = Input::make(s, 10, 9);
        {
            Writer w(path.str(), "", {});
            w.begin_scan(options(s));
            in.append_to(w, 0, 10);
            w.flush();
            CHECK(status_of([&] { repair_seal(path.str(), -1); }) == USS_ERR_LOCKED);
        }
        repair_seal(path.str(), -77);
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(r.slot().lifecycle == kSealedWithFailure);
        CHECK(r.slot().failure_code == -77);
        CHECK(in.matches(r, 0, 10));
        const Bytes sealed = read_all(path.str());
        repair_seal(path.str(), -1); // 已封存：可以重复调用，什么也不变
        CHECK(read_all(path.str()) == sealed);
    }

    TEST_CASE("封存后备用槽损坏，补封存把它补齐") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 1, 64}});
        {
            Writer w(path.str(), "", {});
            w.begin_scan(options(s));
            Input::make(s, 10, 9).append_to(w, 0, 10);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        const Bytes sealed = read_all(path.str());
        for (std::size_t slot : {0, 1}) {
            Bytes damaged = sealed;
            std::fill_n(damaged.begin() + std::ptrdiff_t(slot * kSlotSize), 100, u8(0));
            write_all(path.str(), damaged);
            CHECK(!Reader(path.str(), USS_OPEN_SEALED_ONLY).other_slot());
            repair_seal(path.str(), -1);
            const Reader r(path.str(), USS_OPEN_SEALED_ONLY);
            REQUIRE(r.other_slot());
            CHECK(r.slot().lifecycle == kSealed);
            CHECK(r.slot().failure_code == 0);
            CHECK(r.slot().commit_seq == r.root().root_seq + 2);
            const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false);
            CHECK(report.passed);
            CHECK(report.json.find("\"warnings\": []") != std::string::npos);
        }
    }
}
