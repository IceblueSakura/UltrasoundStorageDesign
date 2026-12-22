#include "writer.hpp"
#include "reader.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <random>

namespace uss {
namespace {

constexpr u32 kDefaultShard = 4u << 20;
constexpr u32 kMaxShardOption = 256u << 20;
constexpr u32 kMaxShardFrames = 65536;
constexpr u32 kDefaultZoneFrames = 4096;
constexpr u64 kZoneBytes = 64ull << 20;

void append_segment(Bytes &record, ByteView data, u64 align) {
    record.resize(align_up(record.size(), align));
    record.insert(record.end(), data.begin(), data.end());
}

// 复制位图；输入省略时表示全部有值。
void append_bitmap(std::vector<u32> &dst, const u32 *src, u64 frames, u64 slots) {
    const u64 words = row_words(slots);
    if (src) {
        dst.insert(dst.end(), src, src + frames * words);
        return;
    }
    const std::size_t at = dst.size();
    dst.resize(at + std::size_t(frames * words), ~0u);
    if (slots % 32)
        for (u64 f = 0; f < frames; ++f) dst[at + std::size_t(f * words + words - 1)] = (1u << (slots % 32)) - 1;
}

void clear_missing(u8 *rows, const u32 *valid, u64 frames, u64 slots, u64 slot_bytes) {
    if (!valid) return;
    const u64 words = row_words(slots);
    for (u64 f = 0; f < frames; ++f)
        for (u64 q = 0; q < slots; ++q)
            if (!bit_at(valid, words, f, q)) std::memset(rows + (f * slots + q) * slot_bytes, 0, std::size_t(slot_bytes));
}

// [帧][格][分量] 与 [格][分量][帧] 互换中的写出方向。
template <class U> void to_columnar(const u8 *in, u8 *out, u64 frames, u64 lanes) {
    for (u64 l = 0; l < lanes; ++l)
        for (u64 f = 0; f < frames; ++f) store<U>(out + (l * frames + f) * sizeof(U), load<U>(in + (f * lanes + l) * sizeof(U)));
}
void to_columnar(u32 elem, const u8 *in, u8 *out, u64 frames, u64 lanes) {
    switch (elem) {
    case 1: return to_columnar<u8>(in, out, frames, lanes);
    case 2: return to_columnar<u16>(in, out, frames, lanes);
    case 4: return to_columnar<u32>(in, out, frames, lanes);
    default: return to_columnar<u64>(in, out, frames, lanes);
    }
}

} // namespace

i64 utc_now_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
}
Uuid random_uuid() {
    std::random_device rd;
    Uuid u;
    for (std::size_t i = 0; i < 16; i += 4) store<u32>(u.data() + i, rd());
    u[6] = u8((u[6] & 0x0F) | 0x40);
    u[8] = u8((u[8] & 0x3F) | 0x80);
    return u;
}
std::array<char, 32> writer_version() {
    std::array<char, 32> v{};
    std::string s = std::string("uss-core ") + uss_core_version();
    std::copy_n(s.data(), std::min<std::size_t>(s.size(), 31), v.data());
    return v;
}

template <class F> void Writer::guarded(F &&body) {
    try {
        body();
    } catch (...) {
        state_ = USS_WRITER_FAILED;
        if (publish_ == USS_PUBLISH_DONE) publish_ = USS_PUBLISH_NOT_PUBLISHED;
        throw;
    }
}

void Writer::require_state(uss_writer_state s, const char *what) const {
    if (state_ == s) return;
    static constexpr const char *names[] = {"空闲", "采集中", "已失败", "已封存"};
    fail(USS_ERR_INVALID_STATE, std::string("当前写者状态为“") + names[state_] + "”，不能" + what);
}

Writer::Writer(const std::string &path, std::string_view meta, Uuid uuid) { create(path, meta, uuid); }

// 主文件一直开着：之后切换当前目录、改名或同名替换，都不会让旁路指向别的文件。
Writer::Writer(const std::string &path, const std::string &source_path, std::string_view meta, Uuid uuid)
    : source_(std::make_unique<Reader>(source_path, USS_OPEN_LIVE_READ)) {
    const Slot &s = source_->slot();
    if (s.file_role != 1) fail(USS_ERR_INVALID_ARGUMENT, "旁路的来源应为采集主文件");
    slot_.file_role = 2;
    slot_.source_file_uuid = s.file_uuid;
    bind_source_content();
    create(path, meta, uuid);
}
Writer::~Writer() = default;

void Writer::bind_source_content() {
    if (!source_ || slot_.optional_features & kBindsSourceRoot) return;
    source_->refresh();
    const Slot &s = source_->slot();
    if (s.lifecycle == kLive) return;
    slot_.optional_features |= kBindsSourceRoot;
    slot_.source_root_xxh3 = s.root_xxh3;
}

void Writer::create(const std::string &path, std::string_view meta, Uuid uuid) {
    if (meta.empty()) meta = "{}";
    check_container_meta(meta, USS_ERR_INVALID_DEFINITION);
    file_ = File(path, File::Mode::CreateNew);
    try {
        file_.lock_writer();
        slot_.file_uuid = root_.file_uuid = uuid == Uuid{} ? random_uuid() : uuid;
        slot_.created_utc_ns = utc_now_ns();
        slot_.writer_version = writer_version();
        Bytes record(kEnvelopeSize);
        record.insert(record.end(), meta.begin(), meta.end());
        LeafEntry e = append_record(kContainerMeta, 0, record, 8);
        root_.container_meta_offset = e.object_offset;
        root_.container_meta_header_xxh3 = e.header_xxh3;
        commit();
        File::sync_parent_directory(path);
    } catch (...) {
        // 文件由本次调用新建且从未交给调用方，移除后可直接重试。
        file_ = File();
        std::error_code ignored;
        std::filesystem::remove(std::filesystem::path(reinterpret_cast<const char8_t *>(path.c_str())), ignored);
        throw;
    }
}

LeafEntry Writer::append_record(u16 type, u16 flags, Bytes &record, u64 align) {
    Envelope e;
    e.type = type;
    e.flags = flags;
    e.payload_len = record.size() - kEnvelopeSize;
    e.payload_xxh3 = flags & Envelope::kSegmented ? 0 : xxh3(ByteView(record).subspan(kEnvelopeSize));
    auto head = e.encode();
    std::copy(head.begin(), head.end(), record.begin());
    const u64 at = align_up(tail_, align);
    file_.write_all(at, record.data(), record.size());
    tail_ = at + record.size();
    dirty_ = true;
    LeafEntry entry;
    entry.object_offset = at;
    entry.payload_len = e.payload_len;
    entry.header_xxh3 = e.header_xxh3;
    return entry;
}

void Writer::publish(Slot next) {
    next.commit_seq = slot_.commit_seq + 1;
    next.committed_utc_ns = utc_now_ns();
    publish_ = USS_PUBLISH_UNKNOWN;
    file_.write_all((next.commit_seq - 1) % 2 * kSlotSize, next.encode().data(), kSlotSize);
    file_.sync();
    publish_ = USS_PUBLISH_DONE;
    slot_ = next;
}

void Writer::publish_seal(u8 lifecycle, i32 code) {
    Slot next = slot_;
    next.lifecycle = lifecycle;
    next.failure_code = code;
    // 两个槽都带封存标记，此后任一槽损坏都不会让文件退回“写入中”。
    publish(next);
    publish(next);
    state_ = USS_WRITER_SEALED;
}

void Writer::commit() {
    root_.root_seq = slot_.commit_seq + 1;
    auto [page, hash] = directory_.write_dirty([&](ByteView bytes) {
        const u64 at = align_up(tail_, 8);
        file_.write_all(at, bytes.data(), bytes.size());
        tail_ = at + bytes.size();
        return at;
    });
    root_.page_offset = page;
    root_.page_xxh3 = hash;
    root_.entry_count = directory_.entry_count();
    auto payload = root_.encode();
    Bytes record(kEnvelopeSize);
    record.insert(record.end(), payload.begin(), payload.end());
    LeafEntry e = append_record(kRoot, 0, record, 8);

    Slot next = slot_;
    next.root_offset = e.object_offset;
    next.root_xxh3 = xxh3(payload);
    next.committed_file_size = tail_;
    file_.sync();
    publish(next);
    committed_ = accepted_;
    has_content_ |= committed_ > 0 || root_.n_rasters > 0;
    dirty_ = false;
}

// 目录、标识表和计数一起变化；中途失败时写者停止，不会带着不一致的目录继续。
u32 Writer::add_definition(u16 type, u16 kind, std::string_view json, const std::string &id, std::unordered_set<std::string> &ids, u32 &count) {
    const u32 index = count;
    guarded([&] {
        Bytes record(kEnvelopeSize);
        record.insert(record.end(), json.begin(), json.end());
        LeafEntry e = append_record(type, 0, record, 8);
        e.key = {kind, 0, 0, index};
        directory_.put(e);
        ids.insert(id);
        ++count;
    });
    return index;
}

u32 Writer::add_region(std::string_view json) {
    require_state(USS_WRITER_IDLE, "声明区域");
    if (sidecar()) fail(USS_ERR_INVALID_STATE, "旁路只保存派生图");
    const RegionDef r = parse_region_definition(json, USS_ERR_INVALID_DEFINITION);
    catalog_.check(r, USS_ERR_INVALID_DEFINITION);
    return add_definition(kRegionDef, kEntryRegion, json, r.id, catalog_.regions, root_.n_regions);
}

u32 Writer::add_scan_group(std::string_view json) {
    require_state(USS_WRITER_IDLE, "声明拼接组");
    if (sidecar()) fail(USS_ERR_INVALID_STATE, "旁路只保存派生图");
    const ScanGroupDef g = parse_scan_group_definition(json, USS_ERR_INVALID_DEFINITION);
    catalog_.check(g, USS_ERR_INVALID_DEFINITION);
    return add_definition(kScanGroupDef, kEntryScanGroup, json, g.id, catalog_.groups, root_.n_scan_groups);
}

u32 Writer::add_raster(std::string_view json, std::span<const uss_input> planes, uss_compression compression) {
    require_state(USS_WRITER_IDLE, "写派生图");
    if (!sidecar()) fail(USS_ERR_INVALID_STATE, "派生图应写入旁路文件");
    RasterHead head;
    head.json = json;
    head.def = parse_raster_definition(json, USS_ERR_INVALID_DEFINITION);
    const RasterDef &d = head.def;
    if (raster_ids_.count(d.id)) fail(USS_ERR_INVALID_DEFINITION, "raster_id 重复");

    // 来源须是主文件里已完成的 Scan，且逐格来源不越界。
    Reader &source = *source_;
    source.refresh();
    std::unordered_map<u32, std::pair<u64, u32>> limits; // Scan 序号 → 帧数、流数
    for (auto &[i, id] : d.sources) {
        const ScanDetail detail = source.scan_detail(i);
        const ScanDef &def = source.scan(i).def;
        if (detail.storage_state != kScanCompleted || def.scan_id != id) fail(USS_ERR_INVALID_DEFINITION, "来源应为已完成的 Scan，且序号与标识相符");
        limits[i] = {detail.n_frames, def.total_streams};
    }
    const u64 cells = u64(d.height) * d.width;
    if (planes.size() != d.planes.size()) fail(USS_ERR_INVALID_ARGUMENT, "平面数与定义不一致");
    for (std::size_t i = 0; i < planes.size(); ++i) {
        const PlaneDef &p = d.planes[i];
        if (!planes[i].data || planes[i].data_len != checked_mul(cells, u64(p.components) * p.elem_size)) fail(USS_ERR_INVALID_ARGUMENT, "平面“" + p.name + "”的数据长度不符");
        if (planes[i].valid) fail(USS_ERR_INVALID_ARGUMENT, "派生图用状态平面表示缺失，不接受位图");
        const u8 *data = static_cast<const u8 *>(planes[i].data);
        if (p.role == "status" && std::any_of(data, data + cells, [](u8 v) { return v > 5; })) fail(USS_ERR_INVALID_ARGUMENT, "状态平面含有未定义的取值");
    }
    for (u32 v = 0; v < d.planes.size(); ++v) {
        if (d.planes[v].role != "value") continue;
        const auto fp = d.companion(v, "source_frame"), kp = d.companion(v, "source_stream"), sp = d.companion(v, "source_scan");
        if (!fp && !kp) continue;
        auto at = [&]<class T>(std::optional<u32> plane, u64 c, T missing) { return plane ? load<T>(static_cast<const u8 *>(planes[*plane].data) + c * sizeof(T)) : missing; };
        for (u64 c = 0; c < cells; ++c) {
            const u64 frame = at(fp, c, UINT64_MAX);
            const u32 stream = at(kp, c, UINT32_MAX);
            if (frame == UINT64_MAX && stream == UINT32_MAX) continue;
            const auto it = limits.find(at(sp, c, d.sources[0].first));
            if (it == limits.end() || (frame != UINT64_MAX && frame >= it->second.first) || (stream != UINT32_MAX && stream >= it->second.second))
                fail(USS_ERR_INVALID_ARGUMENT, "第 " + std::to_string(c) + " 格的来源不在所列 Scan 的范围内");
        }
    }
    u64 head_len = 0;
    Bytes record = encode_raster(head, planes, compression, head_len);
    const u32 index = root_.n_rasters;
    guarded([&] {
        LeafEntry e = append_record(kRaster, Envelope::kSegmented, record, 8);
        e.key = {kEntryRaster, 0, 0, index};
        BlockDetail detail;
        detail.head_len = u32(head_len);
        detail.head_xxh3 = xxh3(ByteView(record).subspan(kEnvelopeSize, std::size_t(head_len)));
        e.detail = detail.encode();
        directory_.put(e);
        raster_ids_.insert(d.id);
        ++root_.n_rasters;
        commit();
    });
    return index;
}

u32 Writer::begin_scan(const ScanOptions &o) {
    require_state(USS_WRITER_IDLE, "开始 Scan");
    if (sidecar()) fail(USS_ERR_INVALID_STATE, "旁路只保存派生图");
    ActiveScan s;
    s.def = parse_public_definition(o.public_json, USS_ERR_INVALID_DEFINITION);
    if (!o.allow_unchecked_pattern && !check_pattern_definition(s.def, o.pattern_json, USS_ERR_INVALID_DEFINITION))
        fail(USS_ERR_UNSUPPORTED_PATTERN, "写入端不支持采集类型 " + s.def.pattern_id);
    catalog_.check(s.def, root_.n_scans, USS_ERR_INVALID_DEFINITION);
    if (o.compression > USS_COMPRESS_NONE) fail(USS_ERR_INVALID_ARGUMENT, "未知的压缩方式");
    if (o.subchunk_bytes > kMaxSubchunkRaw || o.shard_bytes > kMaxShardOption || o.zone_frames > kMaxShardFrames)
        fail(USS_ERR_OUT_OF_RANGE, "分块参数超出允许范围");
    s.compression = o.compression == USS_COMPRESS_LZ4 ? 1 : o.compression == USS_COMPRESS_ZSTD ? 2 : 0;
    s.strict_missing = o.strict_missing;

    const u64 sub_target = o.subchunk_bytes ? o.subchunk_bytes : o.compression == USS_COMPRESS_ZSTD ? 256u << 10 : 64u << 10;
    const u64 shard_target = o.shard_bytes ? o.shard_bytes : kDefaultShard;
    for (auto &g : s.def.groups) {
        const u64 wave = u64(g.samples) * g.elem_size;
        Layout l;
        l.tile = u32(std::min<u64>({g.streams, o.stream_tile ? o.stream_tile : 16u, std::max<u64>(1, kMaxSubchunkRaw / wave)}));
        const u64 frames = std::clamp<u64>(shard_target / g.frame_bytes(), 1, kMaxShardFrames);
        l.sub_frames = u32(std::clamp<u64>(sub_target / (l.tile * wave), 1, frames));
        l.shard_frames = u32(frames / l.sub_frames * l.sub_frames);
        const u64 rows = l.shard_frames / l.sub_frames, tiles = (g.streams + l.tile - 1) / l.tile;
        if (kShardHeaderSize + rows * tiles * kSubChunkSize + l.shard_frames * row_words(g.streams) * 4 > kMaxHead)
            fail(USS_ERR_OUT_OF_RANGE, "流组“" + g.name + "”分块过细，写满的 Shard 头段会超过 256 MiB；请增大子块或减小 Shard");
        s.layouts.push_back(l);
    }
    s.waves.resize(s.def.groups.size());
    s.columns.resize(s.def.columns.size());
    u64 row = 0;
    for (auto &c : s.def.columns) row += c.frame_bytes() + row_words(c.slots) * 4;
    if (row > kMaxBlockRaw) fail(USS_ERR_OUT_OF_RANGE, "一帧的列数据超过 1 GiB");
    s.zone_frames = u32(std::clamp<u64>(kZoneBytes / std::max<u64>(row, 1), 1, o.zone_frames ? o.zone_frames : kDefaultZoneFrames));

    const u32 index = root_.n_scans;
    guarded([&] {
        Bytes record(kEnvelopeSize + 32);
        Put(record.data() + kEnvelopeSize)(index)(u32(o.public_json.size()))(u32(o.pattern_json.size()))(u32(0))
            (XXH3_64bits(o.public_json.data(), o.public_json.size()))(XXH3_64bits(o.pattern_json.data(), o.pattern_json.size()));
        record.insert(record.end(), o.public_json.begin(), o.public_json.end());
        record.insert(record.end(), o.pattern_json.begin(), o.pattern_json.end());
        s.entry = append_record(kScanDef, 0, record, 8);
        s.entry.key = {kEntryScan, 0, index, 0};
        s.entry.detail = ScanDetail{}.encode();
        directory_.put(s.entry);
        catalog_.add_scan(s.def.scan_id, false);
        ++root_.n_scans;
        root_.active_scan = last_scan_ = i32(index);
        accepted_ = committed_ = 0;
        scan_ = std::move(s);
        state_ = USS_WRITER_SCANNING;
    });
    return index;
}

void Writer::validate(u64 frames, std::span<const uss_input> groups, std::span<const uss_input> columns) const {
    const ScanDef &d = scan_->def;
    if (groups.size() != d.groups.size() || columns.size() != d.columns.size()) fail(USS_ERR_INVALID_ARGUMENT, "组数或列数与定义不一致");
    auto check = [&](const uss_input &in, const std::string &name, u64 frame_bytes, u64 slots, bool nullable) {
        auto bad = [&](const char *why) { fail(USS_ERR_INVALID_ARGUMENT, "“" + name + "”" + why); };
        if (in.data_len != checked_mul(frames, frame_bytes) || (!in.data && in.data_len)) bad("的数据长度与帧数不符");
        if (!in.valid) return;
        if (in.valid_len != checked_mul(frames, row_words(slots) * 4)) bad("的位图长度与帧数不符");
        if (!bitmap_tail_clear(in.valid, frames, slots)) bad("的位图含有越界的位");
        const u64 words = row_words(slots), slot_bytes = frame_bytes / slots;
        if (nullable && !scan_->strict_missing) return;
        const u8 *p = static_cast<const u8 *>(in.data);
        for (u64 f = 0; f < frames; ++f)
            for (u64 q = 0; q < slots; ++q) {
                if (bit_at(in.valid, words, f, q)) continue;
                if (!nullable) bad("不可为空，但位图标出了缺失");
                const u8 *s = p + (f * slots + q) * slot_bytes;
                if (std::any_of(s, s + slot_bytes, [](u8 b) { return b != 0; })) bad("在标为缺失的位置带有非零数据");
            }
    };
    for (std::size_t g = 0; g < groups.size(); ++g) check(groups[g], d.groups[g].name, d.groups[g].frame_bytes(), d.groups[g].streams, true);
    for (std::size_t c = 0; c < columns.size(); ++c) {
        const ColumnDef &cd = d.columns[c];
        check(columns[c], cd.name, cd.frame_bytes(), cd.slots, cd.nullable);
        const u8 limit = cd.role == "quality" ? 3 : cd.role == "position_source" ? 5 : 255;
        if (limit == 255) continue;
        const u8 *p = static_cast<const u8 *>(columns[c].data);
        const u32 *valid = columns[c].valid;
        const u64 words = row_words(cd.slots);
        for (u64 i = 0; i < columns[c].data_len; ++i)
            if (p[i] > limit && (!valid || bit_at(valid, words, i / cd.slots, i % cd.slots)))
                fail(USS_ERR_INVALID_ARGUMENT, "“" + cd.name + "”含有未定义的取值 " + std::to_string(p[i]));
    }
}

void Writer::append(u64 frames, std::span<const uss_input> groups, std::span<const uss_input> columns) {
    require_state(USS_WRITER_SCANNING, "追加数据");
    checked_add(accepted_, frames);
    validate(frames, groups, columns);
    if (!frames) return;
    guarded([&] {
        auto fill = [&](Buffer &b, const uss_input &in, u64 from, u64 count, u64 frame_bytes, u64 slots) {
            const u8 *src = static_cast<const u8 *>(in.data) + from * frame_bytes;
            const std::size_t at = b.data.size();
            b.data.insert(b.data.end(), src, src + count * frame_bytes);
            const u32 *bits = in.valid ? in.valid + from * row_words(slots) : nullptr;
            clear_missing(b.data.data() + at, bits, count, slots, frame_bytes / slots);
            append_bitmap(b.valid, bits, count, slots);
            b.frames += u32(count);
        };
        ActiveScan &s = *scan_;
        for (u32 g = 0; g < s.def.groups.size(); ++g) {
            const GroupDef &gd = s.def.groups[g];
            for (u64 done = 0; done < frames;) {
                const u64 take = std::min<u64>(frames - done, s.layouts[g].shard_frames - s.waves[g].frames);
                fill(s.waves[g], groups[g], done, take, gd.frame_bytes(), gd.streams);
                done += take;
                if (s.waves[g].frames == s.layouts[g].shard_frames) write_shard(g);
            }
        }
        for (u64 done = 0; done < frames && !s.columns.empty();) {
            const u64 take = std::min<u64>(frames - done, s.zone_frames - s.columns[0].frames);
            for (std::size_t c = 0; c < s.columns.size(); ++c) fill(s.columns[c], columns[c], done, take, s.def.columns[c].frame_bytes(), s.def.columns[c].slots);
            done += take;
            if (s.columns[0].frames == s.zone_frames) write_zone();
        }
        accepted_ += frames;
        dirty_ = true;
    });
}

u8 Writer::codec_for(uss_dtype t) const {
    if (!scan_->compression) return kCodecNone;
    return u8((dtype_is_float(t) ? 0x10 : 0x20) | scan_->compression);
}

void Writer::write_shard(u32 group) {
    ActiveScan &s = *scan_;
    Buffer &b = s.waves[group];
    if (!b.frames) return;
    const GroupDef &g = s.def.groups[group];
    const Layout &l = s.layouts[group];
    const u64 wave = u64(g.samples) * g.elem_size, words = row_words(g.streams);
    const u32 rows = (b.frames + l.sub_frames - 1) / l.sub_frames, tiles = (g.streams + l.tile - 1) / l.tile;

    ShardHead head;
    head.header = {u32(root_.active_scan), u16(group), codec_for(g.dtype), u8(g.elem_size), b.frame_start, b.frames, rows * tiles, 0};
    const u64 head_len = kShardHeaderSize + u64(rows) * tiles * kSubChunkSize + b.valid.size() * 4;
    Bytes record(kEnvelopeSize + std::size_t(head_len));
    record.reserve(record.size() + b.data.size() / 2);
    Bytes raw;
    for (u32 f0 = 0; f0 < b.frames; f0 += l.sub_frames) {
        const u32 fc = std::min(l.sub_frames, b.frames - f0);
        for (u32 k0 = 0; k0 < g.streams; k0 += l.tile) {
            SubChunk c;
            c.frame_offset = f0;
            c.frame_count = fc;
            c.k_start = u16(k0);
            c.k_count = u16(std::min(l.tile, g.streams - k0));
            c.raw_len = u32(c.k_count * fc * wave);
            raw.resize(c.raw_len);
            bool any = false;
            for (u32 q = 0; q < c.k_count; ++q)
                for (u32 f = 0; f < fc; ++f) {
                    std::memcpy(raw.data() + (u64(q) * fc + f) * wave, b.data.data() + (u64(f0 + f) * g.streams + k0 + q) * wave, std::size_t(wave));
                    any |= bit_at(b.valid.data(), words, f0 + f, k0 + q);
                }
            if (any) {
                Bytes stored = encode_block(head.header.codec, raw, g.elem_size, g.samples);
                append_segment(record, stored, 16);
                c.rel_offset = u32(record.size() - stored.size());
                c.stored_len = u32(stored.size());
                c.xxh3 = xxh3(stored);
            }
            head.chunks.push_back(c);
        }
    }
    head.valid = std::move(b.valid);
    Bytes encoded = head.encode();
    std::copy(encoded.begin(), encoded.end(), record.begin() + kEnvelopeSize);
    LeafEntry e = append_record(kWaveShard, Envelope::kSegmented, record, kShardAlign);
    e.key = {kEntryShard, u16(group), u32(root_.active_scan), b.frame_start};
    BlockDetail d;
    d.frame_count = b.frames;
    d.head_len = u32(encoded.size());
    d.head_xxh3 = xxh3(encoded);
    e.detail = d.encode();
    directory_.put(e);
    b = Buffer{std::move(b.data), {}, b.frame_start + b.frames, 0};
    b.data.clear();
}

void Writer::write_zone() {
    ActiveScan &s = *scan_;
    if (s.columns.empty() || !s.columns[0].frames) return;
    const u32 frames = s.columns[0].frames;
    const u64 start = s.columns[0].frame_start;
    ZoneHead head;
    head.scan = u32(root_.active_scan);
    head.frame_start = start;
    head.frame_count = frames;
    Bytes record(kEnvelopeSize + kZoneHeaderSize + s.columns.size() * kZoneColumnSize);
    Bytes raw;
    BlockDetail d;
    auto place = [&](ByteView stored, u32 &off, u32 &len, u64 &hash) {
        append_segment(record, stored, 8);
        if (record.size() > UINT32_MAX) fail(USS_ERR_OUT_OF_RANGE, "列区过大");
        off = u32(record.size() - stored.size());
        len = u32(stored.size());
        hash = xxh3(stored);
    };
    for (std::size_t i = 0; i < s.columns.size(); ++i) {
        const ColumnDef &cd = s.def.columns[i];
        const Buffer &b = s.columns[i];
        const u64 words = row_words(cd.slots), total = u64(frames) * cd.slots;
        u64 present = 0;
        for (u32 w : b.valid) present += u64(std::popcount(w));
        ZoneColumn c;
        c.column = u16(i);
        c.data_raw = u32(cd.frame_bytes() * frames);
        c.valid_mode = present == total ? kAllValid : present == 0 ? kAllNull : kBitmap;
        if (c.valid_mode != kAllNull) {
            raw.resize(b.data.size());
            to_columnar(cd.elem_size, b.data.data(), raw.data(), frames, u64(cd.slots) * cd.components);
            add_statistics(d, s.def, u32(i), raw, b.valid.data(), frames);
            c.codec = codec_for(cd.dtype);
            place(encode_block(c.codec, raw, cd.elem_size, frames), c.data_off, c.data_len, c.data_xxh3);
        }
        if (c.valid_mode == kBitmap) {
            ByteView bits(reinterpret_cast<const u8 *>(b.valid.data()), b.valid.size() * 4);
            c.valid_codec = s.compression ? kCodecBitLz4 : kCodecNone;
            c.valid_raw = u32(frames * words * 4);
            place(encode_block(c.valid_codec, bits, 1, bits.size()), c.valid_off, c.valid_len, c.valid_xxh3);
        }
        head.columns.push_back(c);
    }
    Bytes encoded = head.encode();
    std::copy(encoded.begin(), encoded.end(), record.begin() + kEnvelopeSize);
    LeafEntry e = append_record(kColumnZone, Envelope::kSegmented, record, 8);
    e.key = {kEntryZone, 0, head.scan, start};

    d.frame_count = frames;
    d.head_len = u32(encoded.size());
    d.head_xxh3 = xxh3(encoded);
    e.detail = d.encode();
    directory_.put(e);
    for (auto &b : s.columns) {
        b.data.clear();
        b.valid.clear();
        b.frame_start = start + frames;
        b.frames = 0;
    }
}

void Writer::write_buffers() {
    for (u32 g = 0; g < scan_->waves.size(); ++g) write_shard(g);
    write_zone();
    ScanDetail d;
    d.n_frames = accepted_;
    scan_->entry.detail = d.encode();
    directory_.put(scan_->entry);
}

void Writer::flush() {
    if (state_ != USS_WRITER_IDLE) require_state(USS_WRITER_SCANNING, "刷新");
    if (!dirty_) return;
    guarded([&] {
        if (scan_) write_buffers();
        commit();
    });
}

void Writer::finish_scan(u8 storage_state, u8 end_status, i32 reason) {
    guarded([&] {
        write_buffers();
        ScanDetail d;
        d.n_frames = accepted_;
        d.storage_state = storage_state;
        d.end_status = end_status;
        d.end_reason_code = reason;
        scan_->entry.detail = d.encode();
        directory_.put(scan_->entry);
        root_.active_scan = -1;
        if (storage_state == kScanCompleted) ++root_.n_scans_completed, catalog_.scans.back().completed = true;
        commit();
        scan_.reset();
        state_ = USS_WRITER_IDLE;
    });
}

void Writer::complete_scan(u32 end_status, i32 reason) {
    require_state(USS_WRITER_SCANNING, "完成 Scan");
    if (end_status < USS_END_NORMAL || end_status > USS_END_FAULT) fail(USS_ERR_INVALID_ARGUMENT, "结束原因应为正常、用户提前或故障");
    if (!accepted_) fail(USS_ERR_INVALID_STATE, "Scan 没有任何帧，请改用取消空 Scan");
    finish_scan(kScanCompleted, u8(end_status), reason);
}

void Writer::cancel_empty_scan(i32 reason) {
    require_state(USS_WRITER_SCANNING, "取消空 Scan");
    if (accepted_) fail(USS_ERR_INVALID_STATE, "Scan 已接收数据，不能按空 Scan 取消");
    finish_scan(kScanCancelled, USS_END_CANCELLED_EMPTY, reason);
}

void Writer::seal() {
    require_state(USS_WRITER_IDLE, "封存");
    if (sidecar() ? !root_.n_rasters : !root_.n_scans_completed) fail(USS_ERR_INVALID_STATE, "至少要有一个已完成的 Scan（旁路为一张派生图）才能封存");
    flush();
    bind_source_content(); // 新建旁路时主文件可能还在写入。读不到主文件就报错，不悄悄留下没有指纹的旁路
    guarded([&] { publish_seal(kSealed, 0); });
}

void Writer::seal_with_failure(i32 code) {
    require_state(USS_WRITER_FAILED, "按失败封存");
    if (publish_ == USS_PUBLISH_UNKNOWN) fail(USS_ERR_INVALID_STATE, "最近一次发布的结果未知；请关闭写者后用补封存处理");
    if (!has_content_) fail(USS_ERR_INVALID_STATE, "还没有任何已提交的数据，没有可封存的内容");
    try {
        bind_source_content();
    } catch (const Error &) { // 失败封存以保住已提交的内容为先；是否绑定由文件信息如实给出
    }
    guarded([&] { publish_seal(kSealedWithFailure, code); });
}

void Writer::progress(uss_writer_progress &o) const {
    o.state = u32(state_);
    o.publish = u32(publish_);
    o.scan_index = last_scan_;
    o.accepted_frames = accepted_;
    o.committed_frames = committed_;
    o.commit_seq = slot_.commit_seq;
}

} // namespace uss
