// 摘要全部相符、但声明的数量或尺寸离谱的文件：应得到明确的格式错误，不得据此分配内存、无休止循环或越界访问。
// 整个测试进程有内存上限，见 main.cpp。
#include "support.hpp"

using namespace uss;
using namespace uss::test;

namespace {

void reseal(Bytes &file, u64 record, u64 payload_len) {
    Envelope e = Envelope::decode(ByteView(file).subspan(record), USS_ERR_INTERNAL);
    e.payload_len = payload_len;
    e.payload_xxh3 = xxh3(ByteView(file).subspan(record + kEnvelopeSize, payload_len));
    const auto head = e.encode();
    std::copy(head.begin(), head.end(), file.begin() + std::ptrdiff_t(record));
}

void put_root(Bytes &file, Slot slot, const Root &root) {
    const auto payload = root.encode();
    std::copy(payload.begin(), payload.end(), file.begin() + std::ptrdiff_t(slot.root_offset + kEnvelopeSize));
    reseal(file, slot.root_offset, payload.size());
    slot.root_xxh3 = xxh3(payload);
    for (int i = 0; i < 2; ++i) { // 两个槽都是封存后的内容
        const auto raw = slot.encode();
        std::copy(raw.begin(), raw.end(), file.begin() + std::ptrdiff_t((slot.commit_seq - 1) % 2 * kSlotSize));
        --slot.commit_seq;
    }
}

// 逐条拼出一个已封存的文件，对象内容不受写端约束。
class Forge {
public:
    explicit Forge(u8 role = 1) : file_(kHeaderSize) {
        slot_.file_role = role;
        slot_.lifecycle = kSealed;
        slot_.file_uuid = root.file_uuid = Uuid{1};
        if (role == 2) slot_.source_file_uuid = Uuid{2};
        const std::string meta = "{}";
        const LeafEntry e = record(kContainerMeta, 0, Bytes(meta.begin(), meta.end()));
        root.container_meta_offset = e.object_offset;
        root.container_meta_header_xxh3 = e.header_xxh3;
    }
    void object(Key key, u16 type, const Bytes &payload, const std::array<u8, kDetailSize> &detail) {
        LeafEntry e = record(type, 0, payload);
        e.key = key;
        e.detail = detail;
        directory_.put(e);
    }
    // 只有头段、没有数据段的分段对象。
    LeafEntry head_only(Key key, u16 type, const Bytes &head, u32 frames) { return segmented(key, type, head, u32(head.size()), frames); }
    // payload 的前 head_len 字节是头段，其余为数据段。
    LeafEntry segmented(Key key, u16 type, const Bytes &payload, u32 head_len, u32 frames) {
        LeafEntry e = record(type, Envelope::kSegmented, payload);
        BlockDetail d;
        d.frame_count = frames;
        d.head_len = head_len;
        d.head_xxh3 = xxh3(ByteView(payload).subspan(0, head_len));
        e.key = key;
        e.detail = d.encode();
        directory_.put(e);
        return e;
    }
    // 让另一个键也指向已有的对象。
    void alias(Key key, LeafEntry e) {
        e.key = key;
        directory_.put(e);
    }
    void save(const std::string &path) {
        write_directory();
        slot_.root_offset = record(kRoot, 0, Bytes(kRootPayload)).object_offset;
        slot_.committed_file_size = file_.size();
        put_root(file_, slot_, root);
        write_all(path, file_);
    }
    // 目录根放在逻辑长度 size 的末尾，中间是空洞；顶层页声明的条目数改为文件恰好装得下的最大值。
    void save_sparse(const std::string &path, u64 size, const std::function<void(Root &)> &change) {
        write_directory();
        root.entry_count = size / kLeafSize;
        store<u64>(file_.data() + root.page_offset + kEnvelopeSize + 8, root.entry_count);
        reseal(file_, root.page_offset, kPagePayload);
        root.page_xxh3 = xxh3(ByteView(file_).subspan(root.page_offset + kEnvelopeSize, kPagePayload));
        change(root);
        const auto payload = root.encode();
        Bytes tail(kEnvelopeSize + kRootPayload);
        const auto head = Envelope{kRoot, 0, kRootPayload, xxh3(payload), 0}.encode();
        std::copy(head.begin(), head.end(), tail.begin());
        std::copy(payload.begin(), payload.end(), tail.begin() + kEnvelopeSize);
        slot_.root_offset = size - tail.size();
        slot_.root_xxh3 = xxh3(payload);
        slot_.committed_file_size = size;
        for (Slot s = slot_; s.commit_seq > 1; --s.commit_seq) {
            const auto raw = s.encode();
            std::copy(raw.begin(), raw.end(), file_.begin() + std::ptrdiff_t((s.commit_seq - 1) % 2 * kSlotSize));
        }
        write_all(path, file_);
        std::fstream f(native_path(path), std::ios::binary | std::ios::in | std::ios::out);
        f.seekp(std::streamoff(slot_.root_offset));
        f.write(reinterpret_cast<const char *>(tail.data()), std::streamsize(tail.size()));
    }
    u64 shard_align = kShardAlign;
    Root root;

private:
    void write_directory() {
        std::tie(root.page_offset, root.page_xxh3) = directory_.write_dirty([&](ByteView page) { return append(page, 8); });
        root.entry_count = directory_.entry_count();
        root.root_seq = 1;
        slot_.commit_seq = 3;
    }
    u64 append(ByteView b, u64 align) {
        file_.resize(std::size_t(align_up(file_.size(), align)));
        file_.insert(file_.end(), b.begin(), b.end());
        return file_.size() - b.size();
    }
    LeafEntry record(u16 type, u16 flags, const Bytes &payload) {
        Envelope env{type, flags, payload.size(), flags ? 0 : xxh3(payload), 0};
        const auto head = env.encode();
        LeafEntry e;
        e.object_offset = append(head, type == kWaveShard ? shard_align : 8);
        append(payload, 1);
        e.payload_len = payload.size();
        e.header_xxh3 = env.header_xxh3;
        return e;
    }
    Bytes file_;
    Slot slot_;
    DirectoryBuilder directory_;
};

// 一组一路、每条波一个 i8 样本的已完成 Scan，另加 columns 所写的列。返回解析后的定义。
ScanDef add_scan(Forge &f, u64 frames, const std::string &columns = "") {
    const std::string pub = R"({"scan_id":"S1","pattern":{"id":"org.example.x","version":"1.0"},"retention":"full_wave","events":[{"id":"E0"}],
      "groups":[{"name":"g","signal":)" + signal_json("i8", 1) + R"(,"streams":[{"id":"a","event":0}]}],"columns":[)" + columns + "]}";
    Bytes scan(32);
    Put(scan.data())(u32(0))(u32(pub.size()))(u32(0))(u32(0))(XXH3_64bits(pub.data(), pub.size()))(XXH3_64bits("", 0));
    scan.insert(scan.end(), pub.begin(), pub.end());
    ScanDetail detail;
    detail.n_frames = frames, detail.storage_state = kScanCompleted, detail.end_status = USS_END_NORMAL;
    f.object({kEntryScan, 0, 0, 0}, kScanDef, scan, detail.encode());
    f.root.n_scans = f.root.n_scans_completed = 1;
    return parse_public_definition(pub, USS_ERR_INVALID_DEFINITION);
}

// 从 start 起 count 帧、全部未留存的 Shard，没有数据段。
void add_empty_shard(Forge &f, u64 start, u32 count) {
    ShardHead head;
    head.header = {0, 0, 0, 1, start, count, 1, 0};
    SubChunk c;
    c.raw_len = c.frame_count = count, c.k_count = 1;
    head.chunks.push_back(c);
    head.valid.assign(count, 0);
    f.head_only({kEntryShard, 0, 0, start}, kWaveShard, head.encode(), count);
}

// 只有一列、整列为空的 Scan。列区不带数据段，帧数写多大文件都一样小；没有波形。
using Zones = std::vector<std::pair<u64, u32>>; // 起始帧、帧数
void write_null_zones(const std::string &path, const std::string &role, const std::string &dtype, u64 frames, const Zones &zones) {
    Forge f;
    const ScanDef def = add_scan(f, frames, R"({"name":"c","role":")" + role + R"(","dtype":")" + dtype + R"(","components":1,"scope":"frame","nullable":true})");
    for (auto &[start, count] : zones) {
        ZoneHead zone;
        zone.frame_start = start, zone.frame_count = count;
        ZoneColumn c;
        c.valid_mode = kAllNull;
        c.data_raw = u32(def.columns[0].frame_bytes() * count);
        zone.columns.push_back(c);
        f.head_only({kEntryZone, 0, 0, start}, kColumnZone, zone.encode(), count);
    }
    f.save(path);
}
void write_null_zone(const std::string &path, const std::string &role, const std::string &dtype, u32 frames) {
    write_null_zones(path, role, dtype, frames, {{0, frames}});
}

uss_status open_status(const std::string &path) {
    return status_of([&] { Reader r(path, USS_OPEN_SEALED_ONLY); });
}

} // namespace

TEST_SUITE("hostile") {
    TEST_CASE("目录根的计数离谱：打开时即拒绝") {
        TempFile good_path, path;
        const Sample s = single_element("S1", {{"i16", 1, 24}});
        const Input in = Input::make(s, 400, 8);
        {
            Writer w(good_path.str(), "", {});
            w.add_region(R"({"region_index":0,"region_id":"R"})");
            w.begin_scan(options(s));
            for (u64 at = 0; at < 400; at += 10) in.append_to(w, at, 10), w.flush(); // 条目多于一页，目录有两层
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        const Bytes good = read_all(good_path.str());
        Slot slot;
        Root root;
        {
            Reader r(good_path.str(), USS_OPEN_SEALED_ONLY);
            slot = r.slot(), root = r.root();
        }
        REQUIRE(root.entry_count > kMaxLeaf);
        auto forge = [&](auto &&change) {
            Bytes b = good;
            Root r = root;
            change(b, r);
            put_root(b, slot, r);
            write_all(path.str(), b);
        };
        forge([](Bytes &, Root &) {});
        CHECK(verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed);

        u32 Root::*const fields[] = {&Root::n_regions, &Root::n_scan_groups, &Root::n_scans, &Root::n_rasters};
        for (auto field : fields)
            for (u32 value : {0x80000000u, 0xFFFFFFFFu, 0x7F000000u}) {
                forge([&](Bytes &, Root &r) { r.*field = value; });
                CHECK(open_status(path.str()) == USS_ERR_CORRUPT_DIRECTORY);
                CHECK(status_of([&] { verify_file(path.str(), USS_OPEN_SEALED_ONLY, false); }) == USS_ERR_CORRUPT_DIRECTORY);
            }
        for (u64 value : {u64(1) << 31, u64(1) << 40, UINT64_MAX}) {
            // 顶层页与目录根写成同一个大数，彼此相符；Scan 数也跟着变大。
            forge([&](Bytes &b, Root &r) {
                store<u64>(b.data() + r.page_offset + kEnvelopeSize + 8, value);
                reseal(b, r.page_offset, kPagePayload);
                r.page_xxh3 = xxh3(ByteView(b).subspan(r.page_offset + kEnvelopeSize, kPagePayload));
                r.entry_count = value;
                r.n_scans = 0x80000000u;
            });
            CHECK(open_status(path.str()) == USS_ERR_CORRUPT_DIRECTORY);
        }
        // 装得下但与实际不符的计数，由核验发现；报告的大小只与文件有关。
        for (auto field : fields)
            for (u32 more : {1u, u32(root.entry_count) - 3}) {
                forge([&](Bytes &, Root &r) { r.*field += more; });
                const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false);
                CHECK(!report.passed);
                CHECK(report.json.size() < 100000);
            }
    }

    TEST_CASE("子页的键越过右侧相邻的子树：各种查找都拒绝") {
        TempFile path;
        File f(path.str(), File::Mode::CreateNew);
        Bytes b(kHeaderSize + 4096);
        DirectoryBuilder d;
        for (u32 i = 0; i < 31 * 126 * 2; ++i) {
            LeafEntry e;
            e.key = {kEntryShard, 0, 0, i};
            e.object_offset = kHeaderSize;
            d.put(e);
        }
        std::vector<u64> pages;
        Root root;
        root.entry_count = d.entry_count();
        root.page_offset = d.write_dirty([&](ByteView p) {
            pages.push_back(b.size());
            b.insert(b.end(), p.begin(), p.end());
            return pages.back();
        }).first;
        // 第一个分支的最后一个叶页：把末项的键改到第二个分支的范围里，再逐级重算摘要。
        const u64 top = root.page_offset, branch = load<u64>(b.data() + top + kEnvelopeSize + 16 + 16);
        const u16 n = load<u16>(b.data() + branch + kEnvelopeSize + 2);
        const u64 last_child = branch + kEnvelopeSize + 16 + (n - 1u) * kBranchSize, leaf = load<u64>(b.data() + last_child + 16);
        store<u64>(b.data() + leaf + kEnvelopeSize + 16 + (kMaxLeaf - 1) * kLeafSize + 8, 31 * 126 + 5);
        auto hash = [&](u64 page) {
            reseal(b, page, kPagePayload);
            return xxh3(ByteView(b).subspan(page + kEnvelopeSize, kPagePayload));
        };
        store<u64>(b.data() + last_child + 24, hash(leaf));
        store<u64>(b.data() + top + kEnvelopeSize + 16 + 24, hash(branch));
        root.page_xxh3 = hash(top);
        f.write_all(0, b.data(), b.size());
        DirectoryReader r(&f, root, b.size());
        const Key inside{kEntryShard, 0, 0, 31 * 126 - 3};
        CHECK(status_of([&] { r.find(inside); }) == USS_ERR_CORRUPT_DIRECTORY);
        CHECK(status_of([&] { r.visit(inside, {kEntryShard, 0, 0, UINT64_MAX}, [](const LeafEntry &) { return true; }); }) == USS_ERR_CORRUPT_DIRECTORY);
        CHECK(status_of([&] { r.check_all([](const LeafEntry &) {}); }) == USS_ERR_CORRUPT_DIRECTORY);
        CHECK(r.find({kEntryShard, 0, 0, 7}));
    }

    TEST_CASE("瓦片总数乘积超出 64 位：拒绝，而不是当作没有瓦片") {
        // 2^31 行 × 2^31 列 × 4 个平面 = 2^64，截断后恰为 0，与空的瓦片表“相符”。
        const std::string json = R"({"raster_id":"C1","source_scans":[{"scan_index":0,"scan_id":"S1"}],
          "layout":{"type":"grid","height":2147483648,"width":2147483648,"tile_height":1,"tile_width":1,"crs_ref":"w",
            "row_axis":{"name":"V","origin":0,"step":1,"unit":"mm"},"col_axis":{"name":"U","origin":0,"step":1,"unit":"mm"}},
          "planes":[{"name":"amp","role":"value","dtype":"u8","unit":"x","quantity_kind":"amplitude"},{"name":"st","role":"status","dtype":"u8"},
            {"name":"fr","role":"source_frame","dtype":"u64"},{"name":"fl","role":"source_flags","dtype":"u8"}]})";
        CHECK(status_of([&] { parse_raster_definition(json, USS_ERR_INVALID_DEFINITION); }) == USS_ERR_INVALID_DEFINITION);
        Bytes head(std::size_t(RasterHead::table_offset(json.size()) - kEnvelopeSize));
        Put(head.data())(u32(json.size()))(u32(0))(u64(0)).bytes(json.data(), json.size());
        TempFile path;
        Forge f(2);
        f.head_only({kEntryRaster, 0, 0, 0}, kRaster, head, 0);
        f.root.n_rasters = 1;
        f.save(path.str());
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        u8 cell = 0;
        CHECK(status_of([&] { r.read_plane(0, 0, 5, 1, 5, 1, {&cell, 1}); }) == USS_ERR_CORRUPT_DATA);
        CHECK(!verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed);
    }

    TEST_CASE("整列为空的列区：声明的帧数再大也不展开") {
        TempFile path;
        constexpr u32 n = 1u << 29; // 逐帧位图需要 2 GiB，超过测试进程的内存上限
        write_null_zone(path.str(), "custom", "u8", n);
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        for (u64 at : {u64(0), u64(n) - 4}) {
            Bytes data(4, 0xEE);
            u32 valid[4] = {7, 7, 7, 7};
            r.read_column(0, 0, at, 4, data, valid, 4);
            CHECK(std::all_of(data.begin(), data.end(), [](u8 x) { return x == 0; }));
            CHECK(std::all_of(valid, valid + 4, [](u32 x) { return x == 0; }));
        }
        const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false);
        CHECK(!report.passed); // 波形一帧也没有
        CHECK(report.json.find(".columns") == std::string::npos);

        TempFile cells;
        write_null_zone(cells.str(), "cell", "i32", (1u << 28) - 1);
        Reader c(cells.str(), USS_OPEN_SEALED_ONLY);
        const i32 lo[3] = {INT32_MIN, 0, 0}, hi[3] = {INT32_MAX, 0, 0};
        u64 hits = 0;
        c.query_cells(0, lo, hi, [&](u64, u32) { ++hits; });
        CHECK(hits == 0);
    }

    TEST_CASE("帧号接近 2^64 的数据块：拒绝，而不是回绕后无休止循环") {
        TempFile path;
        {
            Forge f;
            add_scan(f, UINT64_MAX);
            add_empty_shard(f, UINT64_MAX - 99, 200);
            f.save(path.str());
        }
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        WaveRequest q;
        q.frame_start = UINT64_MAX - 10, q.frame_count = 10, q.stream_count = q.sample_count = 1;
        Bytes out(10);
        CHECK(status_of([&] { r.read_waves(q, out, nullptr, 0); }) == USS_ERR_CORRUPT_DIRECTORY);
        CHECK(!verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed);

        TempFile columns;
        write_null_zones(columns.str(), "custom", "u8", UINT64_MAX, {{UINT64_MAX - 99, 200}});
        Reader c(columns.str(), USS_OPEN_SEALED_ONLY);
        CHECK(status_of([&] { c.read_column(0, 0, UINT64_MAX - 10, 10, out, nullptr, 0); }) == USS_ERR_CORRUPT_DIRECTORY);
    }

    TEST_CASE("列区有缺口、重叠或越过总帧数：按网格查找报错，不给出残缺的结果") {
        const i32 lo[3] = {INT32_MIN, 0, 0}, hi[3] = {INT32_MAX, 0, 0};
        auto query = [&](const Zones &zones) {
            TempFile path;
            write_null_zones(path.str(), "cell", "i32", 10, zones);
            Reader r(path.str(), USS_OPEN_SEALED_ONLY);
            return status_of([&] { r.query_cells(0, lo, hi, [](u64, u32) {}); });
        };
        CHECK(query({{0, 4}, {4, 6}}) == USS_OK);
        for (const Zones &zones : {Zones{{0, 4}, {5, 5}}, Zones{{0, 4}, {3, 7}}, Zones{{0, 4}, {4, 7}}, Zones{{1, 9}}, Zones{{0, 9}}, Zones{}}) CHECK(query(zones) == USS_ERR_CORRUPT_DIRECTORY);
    }

    TEST_CASE("Shard 没有按 4096 字节对齐：拒绝") {
        for (u64 align : {u64(8), kShardAlign}) {
            TempFile path;
            Forge f;
            f.shard_align = align;
            add_scan(f, 4);
            add_empty_shard(f, 0, 4);
            f.save(path.str());
            CHECK(verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed == (align == kShardAlign));
            Reader r(path.str(), USS_OPEN_SEALED_ONLY);
            WaveRequest q;
            q.frame_count = 4, q.stream_count = q.sample_count = 1;
            Bytes out(4);
            CHECK(status_of([&] { r.read_waves(q, out, nullptr, 0); }) == (align == kShardAlign ? USS_OK : USS_ERR_CORRUPT_DIRECTORY));
        }
    }
    TEST_CASE("派生图的状态、来源标志或来源 Scan 超出规定：写入时拒绝，核验时报错") {
        const std::string json = R"({"raster_id":"C1","source_scans":[{"scan_index":0,"scan_id":"S1"}],
          "layout":{"type":"grid","height":1,"width":2,"tile_height":1,"tile_width":1,"crs_ref":"w",
            "row_axis":{"name":"V","origin":0,"step":1,"unit":"mm"},"col_axis":{"name":"U","origin":0,"step":1,"unit":"mm"}},
          "planes":[{"name":"amp","role":"value","dtype":"u8","unit":"x","quantity_kind":"amplitude"},{"name":"st","role":"status","dtype":"u8"},
            {"name":"fl","role":"source_flags","dtype":"u8"},{"name":"sc","role":"source_scan","dtype":"u32"}]})";
        TempFile main_path;
        const Sample s = single_element("S1", {{"i16", 1, 32}});
        {
            Writer w(main_path.str(), "", {});
            w.begin_scan(options(s));
            Input::make(s, 4, 1).append_to(w, 0, 4);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        struct Case { u8 status, flags; u32 scan; bool ok; };
        for (const Case c : {Case{5, 7, UINT32_MAX, true}, {1, 0, 0, true}, {6, 0, 0, false}, {1, 8, 0, false}, {1, 0, 1, false}}) {
            CAPTURE(int(c.status));
            CAPTURE(int(c.flags));
            CAPTURE(c.scan);
            const u8 amp[2] = {0, 0}, status[2] = {0, c.status}, bits[2] = {0, c.flags};
            const u32 scan[2] = {UINT32_MAX, c.scan};
            const std::vector<uss_input> planes{{amp, 2, nullptr, 0}, {status, 2, nullptr, 0}, {bits, 2, nullptr, 0}, {scan, 8, nullptr, 0}};
            TempFile written, forged;
            Writer w(written.str(), main_path.str(), "", {});
            CHECK((status_of([&] { w.add_raster(json, planes, USS_COMPRESS_NONE); }) == USS_OK) == c.ok);
            RasterHead head;
            head.json = json, head.def = parse_raster_definition(json, USS_ERR_INVALID_DEFINITION);
            u64 head_len = 0;
            Bytes record = encode_raster(head, planes, USS_COMPRESS_NONE, head_len);
            record.erase(record.begin(), record.begin() + kEnvelopeSize);
            Forge f(2);
            f.segmented({kEntryRaster, 0, 0, 0}, kRaster, record, u32(head_len), 0);
            f.root.n_rasters = 1;
            f.save(forged.str());
            const Report report = verify_file(forged.str(), USS_OPEN_SEALED_ONLY, false);
            CHECK_MESSAGE(report.passed == c.ok, report.json);
        }
    }

    TEST_CASE("许多目录条目指向同一张派生图：只读一次就发现，缓存的头段有上限") {
        RasterHead head;
        head.json = R"({"raster_id":"C1","source_scans":[{"scan_index":0,"scan_id":"S1"}],"layout":{"type":"grid","height":1,"width":1,"tile_height":1,"tile_width":1,
          "crs_ref":"w","row_axis":{"name":"V","origin":0,"step":1,"unit":"mm"},"col_axis":{"name":"U","origin":0,"step":1,"unit":"mm"}},
          "planes":[{"name":"a","role":"value","dtype":"u8","unit":"x","quantity_kind":"k"},{"name":"s","role":"status","dtype":"u8"}],"note":")" + std::string(8 << 20, 'x') + "\"}";
        head.def = parse_raster_definition(head.json, USS_ERR_INVALID_DEFINITION);
        const u8 zero = 0;
        const u64 table = RasterHead::table_offset(head.json.size()), data = table + 2 * 32;
        for (u64 i = 0; i < 2; ++i) {
            Tile t;
            t.rel = data + i * 8, t.raw_len = t.stored_len = 1, t.xxh3 = xxh3({&zero, 1});
            head.tiles.push_back(t);
        }
        const Bytes encoded = head.encode();
        constexpr u32 n = 3000; // 逐条读入并留住头段需要 24 GiB
        TempFile path;
        Forge f(2);
        Bytes record = encoded;
        record.resize(std::size_t(data + 16 - kEnvelopeSize));
        const LeafEntry e = f.segmented({kEntryRaster, 0, 0, 0}, kRaster, record, u32(encoded.size()), 0);
        for (u32 i = 1; i < n; ++i) f.alias({kEntryRaster, 0, 0, i}, e);
        f.root.n_rasters = n;
        f.save(path.str());
        const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false);
        CHECK(!report.passed);
        CHECK(report.json.find("与前面的对象重叠") != std::string::npos);
        CHECK(report.json.size() < (1u << 20));
        Reader r(path.str(), USS_OPEN_SEALED_ONLY);
        CHECK(r.find_raster("C1") == 0);
        CHECK(status_of([&] { r.find_raster("没有"); }) == USS_ERR_CORRUPT_DIRECTORY);
        const std::weak_ptr<const Reader::RasterView> first = r.raster(0);
        CHECK(!first.expired());
        for (u32 i = 1; i < 12; ++i) r.raster(i);
        CHECK(first.expired());
        CHECK(r.raster(0)->head.def.id == "C1");
    }

    TEST_CASE("空洞很大的文件声明数千万个 Scan：核验很快结束，报告不随声明增长") {
        TempFile path;
        Forge f;
        for (u32 i = 0; i < 40; ++i) f.object({kEntryRegion, 0, 0, i}, kRegionDef, Bytes(8), {}); // 目录有两层，顶层页的条目数只是声明
        f.save_sparse(path.str(), 4ull << 30, [](Root &r) {
            r.n_scans = u32(r.entry_count);
            r.n_scans_completed = 1;
        });
        const Report report = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false);
        CHECK(!report.passed);
        CHECK(report.json.size() < (2u << 20));
        CHECK(report.json.find("只列出前 1000 个") != std::string::npos);
    }

    TEST_CASE("随机改写目录根并重算摘要：只许报错或给出报告") {
        TempFile good_path, path;
        const Sample s = single_element("S1", {{"i16", 1, 24}});
        const Input in = Input::make(s, 20, 8);
        {
            Writer w(good_path.str(), "", {});
            w.begin_scan(options(s));
            in.append_to(w, 0, 20);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        const Bytes good = read_all(good_path.str());
        Slot slot;
        {
            Reader r(good_path.str(), USS_OPEN_SEALED_ONLY);
            slot = r.slot();
        }
        Random rng(5);
        u64 rejected = 0;
        for (int i = 0; i < 3000; ++i) {
            Bytes b = good;
            for (u32 k = 0; k <= rng() % 3; ++k) b[std::size_t(slot.root_offset + kEnvelopeSize + rng() % kRootPayload)] = u8(rng() % 3 ? rng() : 0x80);
            reseal(b, slot.root_offset, kRootPayload);
            Slot t = slot;
            t.root_xxh3 = xxh3(ByteView(b).subspan(slot.root_offset + kEnvelopeSize, kRootPayload));
            for (int k = 0; k < 2; ++k, --t.commit_seq) {
                const auto raw = t.encode();
                std::copy(raw.begin(), raw.end(), b.begin() + std::ptrdiff_t((t.commit_seq - 1) % 2 * kSlotSize));
            }
            write_all(path.str(), b);
            bool passed = false;
            if (status_of([&] { passed = verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed; }) != USS_OK || !passed) ++rejected;
        }
        CHECK(rejected > 2000);
    }
}
