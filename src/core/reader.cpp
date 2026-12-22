#include "reader.hpp"

#include <algorithm>
#include <limits>
#include <unordered_set>

namespace uss {
namespace {

constexpr u64 kCoalesce = 8ull << 20; // 相邻子块合并读取的上限

template <class U> void gather(const u8 *lanes, u8 *out, u64 zone_frames, u64 from, u64 count, u64 n_lanes) {
    for (u64 l = 0; l < n_lanes; ++l)
        for (u64 f = 0; f < count; ++f)
            store<U>(out + (f * n_lanes + l) * sizeof(U), load<U>(lanes + (l * zone_frames + from + f) * sizeof(U)));
}

} // namespace

Reader::Reader(const std::string &path, uss_open_intent intent) : file_(path, File::Mode::Read), intent_(intent) {
    view_ = load_view(read_authoritative_slot(file_, intent != USS_OPEN_SEALED_ONLY, &other_slot_));
}

bool Reader::refresh() {
    Slot s = read_authoritative_slot(file_, true);
    if (s.file_uuid != view_.slot.file_uuid || s.commit_seq < view_.slot.commit_seq) fail(USS_ERR_CORRUPT_HEADER, "文件头部倒退或已换成另一个文件");
    if (s.commit_seq == view_.slot.commit_seq) return false;
    view_ = load_view(s);
    return true;
}

Reader::View Reader::load_view(const Slot &s) const {
    if (s.lifecycle == kLive && intent_ == USS_OPEN_SEALED_ONLY) fail(USS_ERR_NOT_SEALED, "文件尚未封存；需要时请用边写边读或只读恢复方式打开");
    if (s.committed_file_size < kHeaderSize + kEnvelopeSize + kRootPayload || s.root_offset < kHeaderSize || s.root_offset % 8 || s.committed_file_size - kRootPayload - kEnvelopeSize != s.root_offset)
        fail(USS_ERR_CORRUPT_HEADER, "头部指向的目录根不在已提交内容的末尾");
    std::array<u8, kEnvelopeSize + kRootPayload> raw;
    file_.read_exact(s.root_offset, raw.data(), raw.size());
    Envelope e = Envelope::decode(raw, USS_ERR_CORRUPT_DIRECTORY);
    ByteView payload = ByteView(raw).subspan(kEnvelopeSize);
    if (e.type != kRoot || e.flags || e.payload_len != kRootPayload || e.payload_xxh3 != s.root_xxh3 || xxh3(payload) != s.root_xxh3)
        fail(USS_ERR_CORRUPT_DIRECTORY, "目录根与头部记录的摘要不符");
    View v;
    v.slot = s;
    v.root = Root::decode(payload);
    if (v.root.file_uuid != s.file_uuid || v.root.root_seq == 0 || v.root.root_seq > s.commit_seq ||
        (s.lifecycle == kLive ? v.root.root_seq != s.commit_seq : s.commit_seq - v.root.root_seq > 2 || v.root.root_seq == s.commit_seq)) fail(USS_ERR_CORRUPT_DIRECTORY, "目录根的身份与头部不符");
    if (s.lifecycle == kSealed && (v.root.active_scan != -1 || (s.file_role == 1 ? !v.root.n_scans_completed : !v.root.n_rasters)))
        fail(USS_ERR_CORRUPT_DIRECTORY, "已封存文件的目录状态不满足封存条件");
    // 计数来自文件，后面按它们循环；每个对象都有一个 128 字节的叶项，所以装不下的计数在这里就能识破。
    const Root &t = v.root;
    if (t.entry_count > s.committed_file_size / kLeafSize || u64(t.n_regions) + t.n_scan_groups + t.n_scans + t.n_rasters > t.entry_count)
        fail(USS_ERR_CORRUPT_DIRECTORY, "目录根的计数超过文件装得下的条目数");
    v.directory = DirectoryReader(&file_, v.root, s.root_offset);
    return v;
}

Bytes Reader::read_object(const LeafEntry &e, u16 type) const {
    if (e.payload_len > 2 * kMaxJson + 64) fail(USS_ERR_CORRUPT_DATA, "定义对象过大");
    Bytes raw(kEnvelopeSize + std::size_t(e.payload_len));
    file_.read_exact(e.object_offset, raw.data(), raw.size());
    Envelope env = Envelope::decode(raw, USS_ERR_CORRUPT_DATA);
    if (env.type != type || env.flags || env.payload_len != e.payload_len || env.header_xxh3 != e.header_xxh3) fail(USS_ERR_CORRUPT_DATA, "定义对象与目录记录不符");
    raw.erase(raw.begin(), raw.begin() + kEnvelopeSize);
    if (xxh3(raw) != env.payload_xxh3) fail(USS_ERR_CORRUPT_DATA, "定义对象的内容校验失败");
    return raw;
}

std::string Reader::definition(u16 kind, u32 index) {
    const auto e = view_.directory.find({kind, 0, 0, index});
    if (!e) fail(USS_ERR_NOT_FOUND, "没有第 " + std::to_string(index) + " 项");
    const Bytes b = read_object(*e, kind == kEntryRegion ? kRegionDef : kScanGroupDef);
    return {b.begin(), b.end()};
}

LeafEntry Reader::raster_entry(u32 index) {
    const auto e = view_.directory.find({kEntryRaster, 0, 0, index});
    if (!e) fail(USS_ERR_NOT_FOUND, "没有第 " + std::to_string(index) + " 张派生图");
    return *e;
}

Reader::RasterPtr Reader::raster(u32 index) {
    for (auto it = rasters_.begin(); it != rasters_.end(); ++it)
        if (it->first == index) {
            rasters_.splice(rasters_.begin(), rasters_, it);
            return it->second;
        }
    const LeafEntry e = raster_entry(index);
    rasters_.emplace_front(index, std::make_shared<const RasterView>(RasterView{e, raster_head(e)}));
    u64 total = 0;
    for (auto it = rasters_.begin(); it != rasters_.end(); ++it)
        if (total += BlockDetail::decode(it->second->entry.detail).head_len; total > kCachedHeads && it != rasters_.begin()) {
            rasters_.erase(it, rasters_.end());
            break;
        }
    return rasters_.front().second;
}

u32 Reader::find_raster(std::string_view id) {
    std::unordered_set<u64> seen;
    for (u32 i = 0; i < view_.root.n_rasters; ++i) {
        if (!seen.insert(raster_entry(i).object_offset).second) fail(USS_ERR_CORRUPT_DIRECTORY, "两张派生图指向同一个对象");
        if (raster(i)->head.def.id == id) return i;
    }
    fail(USS_ERR_NOT_FOUND, "没有这个标识的派生图");
}

Bytes Reader::read_tile(const LeafEntry &e, const RasterHead &head, u64 i) const {
    const Tile &t = head.tiles[std::size_t(i)];
    const TileRect r = tile_rect(head.def, i);
    const Bytes stored = read_range(e, t.rel, t.stored_len);
    if (xxh3(stored) != t.xxh3) fail(USS_ERR_CORRUPT_DATA, "派生图平面“" + head.def.planes[r.plane].name + "”的瓦片校验失败");
    Bytes raw(t.raw_len);
    decode_block(t.codec, stored, head.def.planes[r.plane].elem_size, u64(r.rows) * r.cols, raw);
    return raw;
}

void Reader::read_plane(u32 index, u32 plane, u32 row, u32 rows, u32 col, u32 cols, std::span<u8> out) {
    const RasterPtr held = raster(index);
    const RasterView &v = *held;
    const RasterDef &d = v.head.def;
    if (plane >= d.planes.size()) fail(USS_ERR_NOT_FOUND, "没有第 " + std::to_string(plane) + " 个平面");
    if (!in_range(row, rows, d.height) || !in_range(col, cols, d.width)) fail(USS_ERR_OUT_OF_RANGE, "行列范围越界");
    const u64 e = d.planes[plane].elem_size, comps = d.planes[plane].components;
    if (out.size() != checked_mul(u64(rows) * cols, comps * e)) fail(USS_ERR_INVALID_ARGUMENT, "目标缓冲长度与所选范围不符");
    if (!rows || !cols) return;
    Bytes staged(out.size());
    const u64 per_plane = u64(d.tile_rows()) * d.tile_cols();
    for (u32 ty = row / d.tile_height; ty <= (row + rows - 1) / d.tile_height; ++ty)
        for (u32 tx = col / d.tile_width; tx <= (col + cols - 1) / d.tile_width; ++tx) {
            const u64 i = plane * per_plane + u64(ty) * d.tile_cols() + tx;
            const TileRect r = tile_rect(d, i);
            const Bytes raw = read_tile(v.entry, v.head, i);
            const u64 cells = u64(r.rows) * r.cols;
            for (u64 y = std::max(row, r.row); y < std::min<u64>(u64(row) + rows, u64(r.row) + r.rows); ++y)
                for (u64 x = std::max(col, r.col); x < std::min<u64>(u64(col) + cols, u64(r.col) + r.cols); ++x)
                    for (u64 k = 0; k < comps; ++k)
                        std::memcpy(staged.data() + (((y - row) * cols + (x - col)) * comps + k) * e, raw.data() + (k * cells + (y - r.row) * r.cols + (x - r.col)) * e, std::size_t(e));
        }
    std::copy(staged.begin(), staged.end(), out.begin());
}

const std::string &Reader::container_meta() {
    if (!meta_) {
        const Root &r = view_.root;
        if (r.container_meta_offset < kHeaderSize || r.container_meta_offset % 8 || !in_range(r.container_meta_offset, kEnvelopeSize, view_.slot.root_offset))
            fail(USS_ERR_CORRUPT_DIRECTORY, "容器元数据的位置越界");
        std::array<u8, kEnvelopeSize> head;
        file_.read_exact(r.container_meta_offset, head.data(), head.size());
        LeafEntry e;
        e.object_offset = r.container_meta_offset;
        e.payload_len = Envelope::decode(head, USS_ERR_CORRUPT_DATA).payload_len;
        e.header_xxh3 = r.container_meta_header_xxh3;
        if (!in_range(e.object_offset + kEnvelopeSize, e.payload_len, view_.slot.root_offset)) fail(USS_ERR_CORRUPT_DATA, "容器元数据的长度越界");
        Bytes b = read_object(e, kContainerMeta);
        std::string text(b.begin(), b.end());
        check_container_meta(text, USS_ERR_CORRUPT_DATA);
        meta_ = std::move(text);
    }
    return *meta_;
}

ScanDetail Reader::scan_detail(u32 scan) {
    if (scan >= view_.root.n_scans) fail(USS_ERR_NOT_FOUND, "没有第 " + std::to_string(scan) + " 个 Scan");
    auto e = view_.directory.find({kEntryScan, 0, scan, 0});
    if (!e) fail(USS_ERR_CORRUPT_DIRECTORY, "目录缺少第 " + std::to_string(scan) + " 个 Scan");
    ScanDetail d = ScanDetail::decode(e->detail);
    if ((d.storage_state == kScanActive) != (view_.root.active_scan == i32(scan))) fail(USS_ERR_CORRUPT_DIRECTORY, "Scan 状态与目录根记录的活动 Scan 不一致");
    return d;
}

const ScanView &Reader::scan(u32 scan) {
    if (auto it = scans_.find(scan); it != scans_.end() && scan < view_.root.n_scans) return it->second;
    if (scan >= view_.root.n_scans) fail(USS_ERR_NOT_FOUND, "没有第 " + std::to_string(scan) + " 个 Scan");
    auto e = view_.directory.find({kEntryScan, 0, scan, 0});
    if (!e) fail(USS_ERR_CORRUPT_DIRECTORY, "目录缺少第 " + std::to_string(scan) + " 个 Scan");
    Bytes b = read_object(*e, kScanDef);
    if (b.size() < 32 || load<u32>(b.data()) != scan) fail(USS_ERR_CORRUPT_DATA, "Scan 定义的序号不符");
    const u64 n1 = load<u32>(b.data() + 4), n2 = load<u32>(b.data() + 8);
    if (32 + n1 + n2 != b.size()) fail(USS_ERR_CORRUPT_DATA, "Scan 定义的长度不符");
    ScanView v;
    v.public_json.assign(b.begin() + 32, b.begin() + 32 + std::ptrdiff_t(n1));
    v.pattern_json.assign(b.begin() + 32 + std::ptrdiff_t(n1), b.end());
    if (XXH3_64bits(v.public_json.data(), n1) != load<u64>(b.data() + 16) || XXH3_64bits(v.pattern_json.data(), n2) != load<u64>(b.data() + 24))
        fail(USS_ERR_CORRUPT_DATA, "Scan 定义的分项校验失败");
    v.def = parse_public_definition(v.public_json, USS_ERR_CORRUPT_DATA);
    // 专属定义有误不妨碍读取波形和列，只记下原因。
    try {
        v.pattern_check = check_pattern_definition(v.def, v.pattern_json, USS_ERR_CORRUPT_DATA) ? USS_PATTERN_VALID : USS_PATTERN_NOT_CHECKED;
    } catch (const Error &err) {
        v.pattern_check = USS_PATTERN_INVALID;
        v.pattern_error = err.what();
    }
    return scans_.emplace(scan, std::move(v)).first->second;
}

LeafEntry Reader::block_at(u16 kind, u16 group, u32 scan, u64 frame, u64 n_frames) {
    auto e = view_.directory.floor({kind, group, scan, frame});
    if (!e || e->key.kind != kind || e->key.group != group || e->key.scan != scan || frame - e->key.ordinal >= BlockDetail::decode(e->detail).frame_count)
        fail(USS_ERR_CORRUPT_DIRECTORY, "目录里找不到第 " + std::to_string(frame) + " 帧的数据块");
    // 帧号都小于 n_frames 之后，后面的加法就不会回绕。
    if (BlockDetail::decode(e->detail).frame_count > n_frames - e->key.ordinal) fail(USS_ERR_CORRUPT_DIRECTORY, "数据块超出 Scan 的帧数");
    return *e;
}

Bytes Reader::read_head(const LeafEntry &e, u16 type, const BlockDetail &d) const {
    if (type != kRaster && d.frame_count == 0) fail(USS_ERR_CORRUPT_DIRECTORY, "数据块的帧数为 0");
    if (type == kWaveShard && e.object_offset % kShardAlign) fail(USS_ERR_CORRUPT_DIRECTORY, "Shard 的起点没有按 4096 字节对齐");
    if (d.head_len > e.payload_len || d.head_len > kMaxHead) fail(USS_ERR_CORRUPT_DIRECTORY, "数据块头段长度不合法");
    Bytes raw(kEnvelopeSize + d.head_len);
    file_.read_exact(e.object_offset, raw.data(), raw.size());
    Envelope env = Envelope::decode(raw, USS_ERR_CORRUPT_DATA);
    if (env.type != type || env.flags != Envelope::kSegmented || env.payload_xxh3 || env.payload_len != e.payload_len || env.header_xxh3 != e.header_xxh3)
        fail(USS_ERR_CORRUPT_DATA, "数据块信封与目录记录不符");
    raw.erase(raw.begin(), raw.begin() + kEnvelopeSize);
    if (xxh3(raw) != d.head_xxh3) fail(USS_ERR_CORRUPT_DATA, "数据块头段校验失败");
    return raw;
}

RasterHead Reader::raster_head(const LeafEntry &e) const {
    return RasterHead::decode(read_head(e, kRaster, BlockDetail::decode(e.detail)), e.payload_len);
}

ShardHead Reader::shard_head(const LeafEntry &e, const GroupDef &g) const {
    const BlockDetail d = BlockDetail::decode(e.detail);
    return ShardHead::decode(read_head(e, kWaveShard, d), g, e.key, d, e.payload_len);
}
ZoneHead Reader::zone_head(const LeafEntry &e, const ScanDef &def) const {
    const BlockDetail d = BlockDetail::decode(e.detail);
    return ZoneHead::decode(read_head(e, kColumnZone, d), def, e.key, d, e.payload_len);
}

Bytes Reader::read_range(const LeafEntry &e, u64 rel, u64 len) const {
    if (!in_range(rel, len, kEnvelopeSize + e.payload_len)) fail(USS_ERR_CORRUPT_DATA, "数据段越过所在对象");
    Bytes b(static_cast<std::size_t>(len));
    file_.read_exact(e.object_offset + rel, b.data(), b.size());
    return b;
}

void Reader::read_chunk(const LeafEntry &e, const ShardHead &head, const SubChunk &c, const GroupDef &g, ByteView stored, Bytes &raw) const {
    raw.assign(c.raw_len, 0);
    if (!c.stored_len) return;
    if (xxh3(stored) != c.xxh3)
        fail(USS_ERR_CORRUPT_DATA, "波形子块校验失败，起始帧 " + std::to_string(e.key.ordinal + c.frame_offset) + "，起始流 " + std::to_string(c.k_start));
    decode_block(head.header.codec, stored, g.elem_size, g.samples, raw);
}

void Reader::read_waves(const WaveRequest &q, std::span<u8> out, u32 *valid, u64 valid_words) {
    const ScanDef &def = scan(q.scan).def;
    const u64 n_frames = scan_detail(q.scan).n_frames;
    if (q.group >= def.groups.size()) fail(USS_ERR_NOT_FOUND, "没有第 " + std::to_string(q.group) + " 个流组");
    const GroupDef &g = def.groups[q.group];
    if (!in_range(q.stream_start, q.stream_count, g.streams) || !in_range(q.sample_start, q.sample_count, g.samples)) fail(USS_ERR_OUT_OF_RANGE, "流或样本范围越界");
    const u64 piece = u64(q.sample_count) * g.elem_size, row = checked_mul(q.stream_count, piece), words = row_words(g.streams);
    if (out.size() != checked_mul(q.frame_count, row)) fail(USS_ERR_INVALID_ARGUMENT, "目标缓冲长度应恰为 帧数×流数×样本数×元素宽");
    if (valid && valid_words != checked_mul(q.frame_count, words)) fail(USS_ERR_INVALID_ARGUMENT, "位图缓冲长度应恰为 帧数×ceil(组内流数/32)×4");

    struct Want { u64 frame, at; };
    std::vector<Want> wants;
    if (q.frame_indices) {
        for (u64 i = 0; i < q.frame_count; ++i)
            if (q.frame_indices[i] >= n_frames) fail(USS_ERR_OUT_OF_RANGE, "帧号 " + std::to_string(q.frame_indices[i]) + " 越界");
    } else if (!in_range(q.frame_start, q.frame_count, n_frames)) {
        fail(USS_ERR_OUT_OF_RANGE, "帧范围越界");
    }
    if (!q.frame_count) return;

    const u64 budget = q.staging_budget ? q.staging_budget : kDefaultBudget, bitmap_bytes = valid ? valid_words * 4 : 0;
    if (!q.streaming && checked_add(out.size(), bitmap_bytes) > budget)
        fail(USS_ERR_EXCEEDS_STAGING_BUDGET, "结果超过暂存预算；请分批读取、提高预算，或改用允许部分写入的流式读取");
    Bytes staged(q.streaming ? 0 : out.size());
    std::vector<u32> staged_valid(q.streaming || !valid ? 0 : std::size_t(valid_words));
    u8 *dst = q.streaming ? out.data() : staged.data();
    u32 *dst_valid = !valid ? nullptr : q.streaming ? valid : staged_valid.data();

    if (q.frame_indices) {
        wants.reserve(std::size_t(q.frame_count));
        for (u64 i = 0; i < q.frame_count; ++i) wants.push_back({q.frame_indices[i], i});
        std::stable_sort(wants.begin(), wants.end(), [](const Want &a, const Want &b) { return a.frame < b.frame; });
    }
    auto frame_of = [&](u64 i) { return q.frame_indices ? wants[std::size_t(i)].frame : q.frame_start + i; };
    auto slot_of = [&](u64 i) { return q.frame_indices ? wants[std::size_t(i)].at : i; };
    // [lo, n) 中第一个帧号不小于 frame 的位置。
    auto seek = [&](u64 lo, u64 frame) {
        u64 hi = q.frame_count;
        while (lo < hi) {
            const u64 mid = lo + (hi - lo) / 2;
            frame_of(mid) < frame ? lo = mid + 1 : hi = mid;
        }
        return lo;
    };

    Bytes raw;
    for (u64 i = 0; i < q.frame_count;) {
        const LeafEntry e = block_at(kEntryShard, u16(q.group), q.scan, frame_of(i), n_frames);
        const ShardHead head = shard_head(e, g);
        const u64 base = head.header.frame_start, end = seek(i, base + head.header.frame_count);
        if (dst_valid)
            for (u64 j = i; j < end; ++j) std::memcpy(dst_valid + slot_of(j) * words, head.valid.data() + (frame_of(j) - base) * words, std::size_t(words * 4));

        struct Use { const SubChunk *c; u64 lo, hi; };
        std::vector<Use> uses;
        if (row)
            for (auto &c : head.chunks) {
                if (c.k_start + c.k_count <= q.stream_start || c.k_start >= q.stream_start + q.stream_count) continue;
                const u64 lo = seek(i, base + c.frame_offset), hi = seek(lo, base + c.frame_offset + c.frame_count);
                if (lo < hi) uses.push_back({&c, lo, hi});
            }
        for (std::size_t u = 0; u < uses.size();) {
            // 把文件上相邻的子块合成一次读取。
            std::size_t v = u;
            u64 from = 0, to = 0;
            for (; v < uses.size(); ++v) {
                const SubChunk &c = *uses[v].c;
                if (!c.stored_len) continue;
                if (to && (c.rel_offset - to > 65536 || c.rel_offset + u64(c.stored_len) - from > kCoalesce)) break;
                if (!to) from = c.rel_offset;
                to = c.rel_offset + u64(c.stored_len);
            }
            const Bytes block = read_range(e, from, to - from);
            for (; u < v; ++u) {
                const SubChunk &c = *uses[u].c;
                read_chunk(e, head, c, g, c.stored_len ? ByteView(block).subspan(std::size_t(c.rel_offset - from), c.stored_len) : ByteView{}, raw);
                const u32 k_lo = std::max<u32>(c.k_start, q.stream_start), k_hi = std::min<u32>(c.k_start + c.k_count, q.stream_start + q.stream_count);
                const u64 wave = u64(g.samples) * g.elem_size;
                for (u64 j = uses[u].lo; j < uses[u].hi; ++j) {
                    const u64 f = frame_of(j) - base - c.frame_offset;
                    for (u32 k = k_lo; k < k_hi; ++k)
                        std::memcpy(dst + slot_of(j) * row + (k - q.stream_start) * piece,
                                    raw.data() + (u64(k - c.k_start) * c.frame_count + f) * wave + u64(q.sample_start) * g.elem_size, std::size_t(piece));
                }
            }
        }
        i = end;
    }
    if (!q.streaming) {
        std::copy(staged.begin(), staged.end(), out.begin());
        if (valid) std::copy(staged_valid.begin(), staged_valid.end(), valid);
    }
}

void Reader::read_zone_column(const LeafEntry &e, const ZoneHead &head, const ColumnDef &cd, u32 index, ColumnBlock &out) const {
    const ZoneColumn &c = head.columns[index];
    auto segment = [&](u32 off, u32 len, u64 hash) {
        Bytes b = read_range(e, off, len);
        if (xxh3(b) != hash) fail(USS_ERR_CORRUPT_DATA, "列“" + cd.name + "”校验失败，起始帧 " + std::to_string(e.key.ordinal));
        return b;
    };
    out.mode = c.valid_mode;
    out.data.clear();
    out.bits.clear();
    if (c.valid_mode == kAllNull) return;
    const Bytes stored = segment(c.data_off, c.data_len, c.data_xxh3);
    out.data.resize(c.data_raw);
    decode_block(c.codec, stored, cd.elem_size, head.frame_count, out.data);
    if (c.valid_mode != kBitmap) return;
    const Bytes packed = segment(c.valid_off, c.valid_len, c.valid_xxh3);
    out.bits.resize(c.valid_raw / 4);
    decode_block(c.valid_codec, packed, 1, c.valid_raw, {reinterpret_cast<u8 *>(out.bits.data()), c.valid_raw});
    if (!bitmap_tail_clear(out.bits.data(), head.frame_count, cd.slots)) fail(USS_ERR_CORRUPT_DATA, "列“" + cd.name + "”的位图多余高位不为 0");
}

void Reader::read_column(u32 scan_index, u32 column, u64 start, u64 count, std::span<u8> out, u32 *valid, u64 valid_words) {
    const ScanDef &def = scan(scan_index).def;
    const u64 n_frames = scan_detail(scan_index).n_frames;
    if (column >= def.columns.size()) fail(USS_ERR_NOT_FOUND, "没有第 " + std::to_string(column) + " 列");
    const ColumnDef &c = def.columns[column];
    const u64 row = c.frame_bytes(), words = row_words(c.slots), lanes = u64(c.slots) * c.components;
    if (!in_range(start, count, n_frames)) fail(USS_ERR_OUT_OF_RANGE, "帧范围越界");
    if (out.size() != checked_mul(count, row)) fail(USS_ERR_INVALID_ARGUMENT, "目标缓冲长度与帧数不符");
    if (valid && valid_words != checked_mul(count, words)) fail(USS_ERR_INVALID_ARGUMENT, "位图缓冲长度与帧数不符");
    if (!count) return;
    Bytes staged(out.size()); // 空格保持为 0
    std::vector<u32> staged_valid(std::size_t(count * words));
    ColumnBlock block;
    for (u64 done = 0; done < count;) {
        const LeafEntry e = block_at(kEntryZone, 0, scan_index, start + done, n_frames);
        const ZoneHead head = zone_head(e, def);
        const u64 from = start + done - head.frame_start, take = std::min<u64>(count - done, head.frame_count - from);
        read_zone_column(e, head, c, column, block);
        if (block.mode != kAllNull) {
            u8 *dst = staged.data() + done * row;
            switch (c.elem_size) {
            case 1: gather<u8>(block.data.data(), dst, head.frame_count, from, take, lanes); break;
            case 2: gather<u16>(block.data.data(), dst, head.frame_count, from, take, lanes); break;
            case 4: gather<u32>(block.data.data(), dst, head.frame_count, from, take, lanes); break;
            default: gather<u64>(block.data.data(), dst, head.frame_count, from, take, lanes); break;
            }
            const auto to = staged_valid.begin() + std::ptrdiff_t(done * words);
            if (block.mode == kBitmap) {
                std::copy_n(block.bits.begin() + std::ptrdiff_t(from * words), take * words, to);
            } else {
                std::fill_n(to, take * words, ~0u);
                if (c.slots % 32)
                    for (u64 f = 0; f < take; ++f) staged_valid[std::size_t((done + f) * words + words - 1)] = (1u << (c.slots % 32)) - 1;
            }
        }
        done += take;
    }
    std::copy(staged.begin(), staged.end(), out.begin());
    if (valid) std::copy(staged_valid.begin(), staged_valid.end(), valid);
}

void Reader::query_cells(u32 scan_index, const i32 lo[3], const i32 hi[3], const std::function<void(u64, u32)> &hit) {
    const ScanDef &def = scan(scan_index).def;
    const u64 n_frames = scan_detail(scan_index).n_frames;
    if (!def.cell_role_column) fail(USS_ERR_NOT_FOUND, "这个 Scan 没有网格坐标列");
    const u32 index = *def.cell_role_column;
    const ColumnDef &c = def.columns[index];
    const bool prunable = def.cell_column == def.cell_role_column;
    const u64 words = row_words(c.slots);
    for (u32 k = 0; k < c.components; ++k)
        if (lo[k] > hi[k]) fail(USS_ERR_INVALID_ARGUMENT, "网格范围的下限大于上限");
    ColumnBlock block;
    u64 next = 0; // 列区须首尾相接地铺满全部帧，否则结果会缺漏或越界
    view_.directory.visit({kEntryZone, 0, scan_index, 0}, {kEntryZone, 0, scan_index, UINT64_MAX}, [&](const LeafEntry &e) {
        const BlockDetail d = BlockDetail::decode(e.detail);
        if (e.key.ordinal != next || !d.frame_count || d.frame_count > n_frames - next) fail(USS_ERR_CORRUPT_DIRECTORY, "第 " + std::to_string(next) + " 帧处的列区不连续");
        next += d.frame_count;
        if (prunable) {
            if (!(d.flags & BlockDetail::kHasCell)) return true; // 整区没有坐标
            for (u32 k = 0; k < c.components; ++k)
                if (d.cell_max[k] < lo[k] || d.cell_min[k] > hi[k]) return true;
        }
        const ZoneHead head = zone_head(e, def);
        read_zone_column(e, head, c, index, block);
        if (block.mode == kAllNull) return true;
        const u64 frames = head.frame_count;
        for (u64 f = 0; f < frames; ++f)
            for (u32 q = 0; q < c.slots; ++q) {
                if (block.valid() && !bit_at(block.valid(), words, f, q)) continue;
                bool inside = true;
                for (u32 k = 0; k < c.components && inside; ++k) {
                    const i32 v = load<i32>(block.data.data() + ((u64(q) * c.components + k) * frames + f) * 4);
                    inside = v >= lo[k] && v <= hi[k];
                }
                if (inside) hit(head.frame_start + f, q);
            }
        return true;
    });
    if (next != n_frames) fail(USS_ERR_CORRUPT_DIRECTORY, "列区只覆盖到第 " + std::to_string(next) + " 帧");
}

} // namespace uss
