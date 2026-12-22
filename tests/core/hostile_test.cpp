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
    void head_only(Key key, u16 type, const Bytes &head, u32 frames) {
        LeafEntry e = record(type, Envelope::kSegmented, head);
        BlockDetail d;
        d.frame_count = frames;
        d.head_len = u32(head.size());
        d.head_xxh3 = xxh3(head);
        e.key = key;
        e.detail = d.encode();
        directory_.put(e);
    }
    void save(const std::string &path) {
        std::tie(root.page_offset, root.page_xxh3) = directory_.write_dirty([&](ByteView page) { return append(page, 8); });
        root.entry_count = directory_.entry_count();
        root.root_seq = 1;
        slot_.commit_seq = 3;
        slot_.root_offset = record(kRoot, 0, Bytes(kRootPayload)).object_offset;
        slot_.committed_file_size = file_.size();
        put_root(file_, slot_, root);
        write_all(path, file_);
    }
    Root root;

private:
    u64 append(ByteView b, u64 align) {
        file_.resize(std::size_t(align_up(file_.size(), align)));
        file_.insert(file_.end(), b.begin(), b.end());
        return file_.size() - b.size();
    }
    LeafEntry record(u16 type, u16 flags, const Bytes &payload) {
        Envelope env{type, flags, payload.size(), flags ? 0 : xxh3(payload), 0};
        const auto head = env.encode();
        LeafEntry e;
        e.object_offset = append(head, type == kWaveShard ? kShardAlign : 8);
        append(payload, 1);
        e.payload_len = payload.size();
        e.header_xxh3 = env.header_xxh3;
        return e;
    }
    Bytes file_;
    Slot slot_;
    DirectoryBuilder directory_;
};

// 只有一列、整列为空的 Scan。列区不带数据段，帧数写多大文件都一样小；没有波形。
void write_null_zone(const std::string &path, const std::string &role, const std::string &dtype, u32 frames) {
    const std::string pub = R"({"scan_id":"S1","pattern":{"id":"org.example.x","version":"1.0"},"retention":"full_wave","events":[{"id":"E0"}],
      "groups":[{"name":"g","signal":)" + signal_json("i8", 1) + R"(,"streams":[{"id":"a","event":0}]}],
      "columns":[{"name":"c","role":")" + role + R"(","dtype":")" + dtype + R"(","components":1,"scope":"frame","nullable":true}]})";
    const ScanDef def = parse_public_definition(pub, USS_ERR_INVALID_DEFINITION);
    Bytes scan(32);
    Put(scan.data())(u32(0))(u32(pub.size()))(u32(0))(u32(0))(XXH3_64bits(pub.data(), pub.size()))(XXH3_64bits("", 0));
    scan.insert(scan.end(), pub.begin(), pub.end());
    ScanDetail detail;
    detail.n_frames = frames, detail.storage_state = kScanCompleted, detail.end_status = USS_END_NORMAL;
    ZoneHead zone;
    zone.frame_count = frames;
    ZoneColumn c;
    c.valid_mode = kAllNull;
    c.data_raw = u32(def.columns[0].frame_bytes() * frames);
    zone.columns.push_back(c);
    Forge f;
    f.object({kEntryScan, 0, 0, 0}, kScanDef, scan, detail.encode());
    f.head_only({kEntryZone, 0, 0, 0}, kColumnZone, zone.encode(), frames);
    f.root.n_scans = f.root.n_scans_completed = 1;
    f.save(path);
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
