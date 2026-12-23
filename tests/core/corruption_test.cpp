#include "support.hpp"

using namespace uss;
using namespace uss::test;

TEST_SUITE("corruption") {
    TEST_CASE("改动任一字节：要么被发现，要么该字节不属于已封存内容") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 2, 24}});
        const Input in = Input::make(s, 40, 8);
        {
            Writer w(path.str(), R"({"run":"x"})", {});
            ScanOptions o = options(s);
            o.subchunk_bytes = 400;
            o.zone_frames = 16;
            w.begin_scan(o);
            in.append_to(w, 0, 25);
            w.flush();
            in.append_to(w, 25, 15);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        const Bytes good = read_all(path.str());
        // 封存后仍可达的对象范围。
        std::vector<bool> live(good.size());
        auto mark = [&](u64 off, u64 len) { std::fill_n(live.begin() + std::ptrdiff_t(off), len, true); };
        {
            Reader r(path.str(), USS_OPEN_SEALED_ONLY);
            mark(r.slot().root_offset, kEnvelopeSize + kRootPayload);
            mark(r.root().container_meta_offset, kEnvelopeSize + r.container_meta().size());
            mark(r.root().page_offset, kPageSize);
            r.directory().check_all([&](const LeafEntry &e) {
                if (e.key.kind == kEntryScan) return mark(e.object_offset, kEnvelopeSize + e.payload_len);
                // 数据块内段间的对齐空隙不受校验，逐段标记。
                const BlockDetail d = BlockDetail::decode(e.detail);
                mark(e.object_offset, kEnvelopeSize + d.head_len);
                if (e.key.kind == kEntryShard)
                    for (auto &c : r.shard_head(e, in.def.groups[0]).chunks) mark(e.object_offset + c.rel_offset, c.stored_len);
                else
                    for (auto &c : r.zone_head(e, in.def).columns) mark(e.object_offset + c.data_off, c.data_len), mark(e.object_offset + c.valid_off, c.valid_len);
            });
        }
        TempFile bad_path;
        write_all(bad_path.str(), good);
        std::fstream f(native_path(bad_path.str()), std::ios::in | std::ios::out | std::ios::binary);
        auto poke = [&](std::size_t at, u8 v) {
            f.seekp(std::streamoff(at));
            f.put(char(v));
            f.flush();
        };
        u64 detected = 0, missed = 0, spurious = 0;
        Random rng(9);
        for (std::size_t i = 0; i < good.size(); ++i) {
            if (!live[i] && rng() % 20) continue; // 不属于内容的字节只抽查
            poke(i, good[i] ^ u8(1 + rng() % 255));
            bool ok = false;
            const uss_status st = status_of([&] { ok = verify_file(bad_path.str(), USS_OPEN_SEALED_ONLY, false).passed; });
            const bool failed = st != USS_OK || !ok;
            if (live[i]) failed ? ++detected : ++missed;
            else if (failed) ++spurious;
            poke(i, good[i]);
        }
        CHECK(missed == 0);
        CHECK(spurious == 0);
        CHECK(detected > 5000);
        CHECK(verify_file(bad_path.str(), USS_OPEN_SEALED_ONLY, false).passed);
    }

    TEST_CASE("封存后任一头部槽损坏都不影响打开，并给出提示") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 1, 24}});
        const Input in = Input::make(s, 20, 8);
        {
            Writer w(path.str(), "", {});
            w.begin_scan(options(s));
            in.append_to(w, 0, 20);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        const Bytes good = read_all(path.str());
        CHECK(verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).json.find("备用") == std::string::npos);
        for (std::size_t slot : {0u, 1u})
            for (std::size_t at = 0; at < 256; ++at) {
                Bytes bad = good;
                bad[slot * kSlotSize + at] ^= 0x10;
                write_all(path.str(), bad);
                const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, true);
                REQUIRE(report.passed);
                REQUIRE(report.json.find("备用") != std::string::npos);
            }
    }

    TEST_CASE("专属定义不成立时报告错误，但仍可读取波形") {
        TempFile path;
        Sample s = single_element("S1", {{"i16", 1, 24}});
        const Input in = Input::make(s, 20, 8);
        s.pattern_json = R"({"probes":[],"events":[],"streams":[]})";
        {
            Writer w(path.str(), "", {});
            ScanOptions o = options(s);
            CHECK(status_of([&] { w.begin_scan(o); }) == USS_ERR_INVALID_DEFINITION);
            o.allow_unchecked_pattern = true;
            w.begin_scan(o);
            in.append_to(w, 0, 20);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(r.scan(0).pattern_check == USS_PATTERN_INVALID);
        CHECK(in.matches(r, 0, 20));
        const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false);
        CHECK(!report.passed);
        CHECK(report.json.find("\"verified_prefix\": 20") != std::string::npos);
    }

    TEST_CASE("已提交内容被截断时报错，不退回更早的提交") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 1, 24}});
        const Input in = Input::make(s, 20, 8);
        {
            Writer w(path.str(), "", {});
            w.begin_scan(options(s));
            in.append_to(w, 0, 10);
            w.flush();
            in.append_to(w, 10, 10);
            w.flush();
        }
        std::filesystem::resize_file(native_path(path.str()), std::filesystem::file_size(native_path(path.str())) - 64);
        CHECK(status_of([&] { Reader r(path.str(), USS_OPEN_RECOVER_READONLY); }) == USS_ERR_CORRUPT_HEADER);
    }

    TEST_CASE("其他版本的格式被拒绝，并说明两边的版本") {
        TempFile path;
        const Sample s = single_element("S1", {{"i16", 1, 24}});
        const Input in = Input::make(s, 20, 8);
        {
            Writer w(path.str(), "", {});
            w.begin_scan(options(s));
            in.append_to(w, 0, 20);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        const Bytes good = read_all(path.str());
        for (auto [major, minor] : {std::pair<u16, u16>{kFormatMajor, u16(kFormatMinor - 1)}, {kFormatMajor, u16(kFormatMinor + 1)}, {1, 0}}) {
            Bytes b = good;
            for (u64 slot = 0; slot < 2; ++slot) {
                u8 *p = b.data() + slot * kSlotSize;
                store<u16>(p + 8, major);
                store<u16>(p + 10, minor);
                store<u64>(p + 248, xxh3({p, 248}));
            }
            write_all(path.str(), b);
            try {
                Reader r(path.str(), USS_OPEN_RECOVER_READONLY);
                FAIL("应拒绝打开");
            } catch (const Error &e) {
                CHECK(e.status == USS_ERR_UNSUPPORTED_VERSION);
                CHECK(std::string(e.what()).find(std::to_string(major) + "." + std::to_string(minor)) != std::string::npos);
            }
        }
    }

    TEST_CASE("截短、空文件与无关文件报明确错误") {
        TempFile path;
        write_all(path.str(), Bytes{});
        CHECK(status_of([&] { Reader r(path.str(), USS_OPEN_RECOVER_READONLY); }) == USS_ERR_CORRUPT_HEADER);
        write_all(path.str(), Bytes(20000, 0x5A));
        CHECK(status_of([&] { Reader r(path.str(), USS_OPEN_RECOVER_READONLY); }) == USS_ERR_CORRUPT_HEADER);
        CHECK(status_of([&] { Reader r(path.str() + ".none", USS_OPEN_SEALED_ONLY); }) == USS_ERR_FILE_NOT_FOUND);
    }
}
