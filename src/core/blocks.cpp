#include "blocks.hpp"
#include "codec.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace uss {
namespace {
void need(bool ok, const char *what) {
    if (!ok) fail(USS_ERR_CORRUPT_DATA, std::string("数据块头段：") + what);
}

// 依次访问有值格的每个分量；没有有值格或 visit 返回 false 时得到 false。
template <class T, class Visit> bool each_valid(const Bytes &lanes, const u32 *valid, u64 frames, const ColumnDef &c, Visit visit) {
    const u64 words = row_words(c.slots);
    bool any = false;
    for (u64 q = 0; q < c.slots; ++q)
        for (u32 k = 0; k < c.components; ++k) {
            const u8 *lane = lanes.data() + (q * c.components + k) * frames * sizeof(T);
            for (u64 f = 0; f < frames; ++f) {
                if (valid && !bit_at(valid, words, f, q)) continue;
                any = true;
                if (!visit(k, load<T>(lane + f * sizeof(T)))) return false;
            }
        }
    return any;
}

float round_down(double v) {
    const float f = float(v);
    return double(f) > v ? std::nextafter(f, -std::numeric_limits<float>::infinity()) : f;
}
float round_up(double v) {
    const float f = float(v);
    return double(f) < v ? std::nextafter(f, std::numeric_limits<float>::infinity()) : f;
}

template <class T> void xyz_statistics(BlockDetail &d, const Bytes &lanes, const u32 *valid, u64 frames, const ColumnDef &c) {
    double lo[3], hi[3];
    std::fill_n(lo, 3, std::numeric_limits<double>::infinity());
    std::fill_n(hi, 3, -std::numeric_limits<double>::infinity());
    const bool ok = each_valid<T>(lanes, valid, frames, c, [&](u32 k, T v) {
        lo[k] = std::min(lo[k], double(v)), hi[k] = std::max(hi[k], double(v));
        return !std::isnan(v);
    });
    if (!ok) return;
    d.flags |= BlockDetail::kHasXyz;
    for (int k = 0; k < 3; ++k) d.xyz_min[k] = round_down(lo[k]), d.xyz_max[k] = round_up(hi[k]);
}

} // namespace

void add_statistics(BlockDetail &d, const ScanDef &def, u32 column, const Bytes &lanes, const u32 *valid, u64 frames) {
    const ColumnDef &c = def.columns[column];
    if (def.time_column == column) {
        i64 lo = INT64_MAX, hi = INT64_MIN;
        if (each_valid<i64>(lanes, valid, frames, c, [&](u32, i64 v) { return lo = std::min(lo, v), hi = std::max(hi, v), true; }))
            d.flags |= BlockDetail::kHasTime, d.time_min = lo, d.time_max = hi;
    }
    if (def.cell_column == column) {
        std::array<i32, 3> lo{INT32_MAX, INT32_MAX, INT32_MAX}, hi{INT32_MIN, INT32_MIN, INT32_MIN};
        if (each_valid<i32>(lanes, valid, frames, c, [&](u32 k, i32 v) { return lo[k] = std::min(lo[k], v), hi[k] = std::max(hi[k], v), true; })) {
            d.flags |= BlockDetail::kHasCell;
            for (u32 k = 0; k < c.components; ++k) d.cell_min[k] = lo[k], d.cell_max[k] = hi[k];
        }
    }
    if (def.xyz_column == column) c.dtype == USS_F32 ? xyz_statistics<float>(d, lanes, valid, frames, c) : xyz_statistics<double>(d, lanes, valid, frames, c);
}

bool same_statistics(const BlockDetail &a, const BlockDetail &b) {
    return a.flags == b.flags && a.time_min == b.time_min && a.time_max == b.time_max && a.cell_min == b.cell_min && a.cell_max == b.cell_max &&
           a.xyz_min == b.xyz_min && a.xyz_max == b.xyz_max;
}

bool bitmap_tail_clear(const u32 *rows, u64 frames, u64 slots) {
    if (slots % 32 == 0) return true;
    const u64 words = row_words(slots);
    const u32 mask = ~((1u << (slots % 32)) - 1);
    for (u64 f = 0; f < frames; ++f)
        if (rows[f * words + words - 1] & mask) return false;
    return true;
}

Bytes ShardHead::encode() const {
    Bytes b(kShardHeaderSize + chunks.size() * kSubChunkSize + valid.size() * 4);
    Put p(b.data());
    p(header.scan)(header.group)(header.codec)(header.elem_size)(header.frame_start)(header.frame_count)(u32(chunks.size()))
        (u32(kEnvelopeSize + kShardHeaderSize + chunks.size() * kSubChunkSize))(u32(0));
    for (auto &c : chunks)
        p(c.rel_offset)(c.stored_len)(c.raw_len)(c.frame_offset)(c.frame_count)(u32(c.k_start) | u32(c.k_count) << 16)(u32(c.xxh3))(u32(c.xxh3 >> 32));
    p.bytes(valid.data(), valid.size() * 4);
    return b;
}

ShardHead ShardHead::decode(ByteView b, const GroupDef &g, const Key &key, const BlockDetail &d, u64 payload_len) {
    ShardHead s;
    need(b.size() >= kShardHeaderSize, "长度不足");
    const u8 *p = b.data();
    auto &h = s.header;
    h = {load<u32>(p), load<u16>(p + 4), p[6], p[7], load<u64>(p + 8), load<u32>(p + 16), load<u32>(p + 20), load<u32>(p + 24)};
    need(h.scan == key.scan && h.group == key.group && h.frame_start == key.ordinal && h.frame_count == d.frame_count, "身份与目录不符");
    need(h.elem_size == g.elem_size, "元素宽度与定义不符");
    need(checked_mul(h.frame_count, g.frame_bytes()) <= kMaxBlockRaw, "原始长度超过 1 GiB");
    if (!codec_supported(h.codec)) fail(USS_ERR_UNSUPPORTED_FEATURE, "波形使用了本库不支持的编码");
    const u64 words = row_words(g.streams), table = u64(h.subchunk_count) * kSubChunkSize, bits = checked_mul(h.frame_count, words * 4);
    need(h.subchunk_count > 0 && h.valid_off == kEnvelopeSize + kShardHeaderSize + table && b.size() == kShardHeaderSize + table + bits, "长度与计数不符");
    s.valid.resize(std::size_t(bits / 4));
    std::memcpy(s.valid.data(), p + kShardHeaderSize + table, std::size_t(bits));
    need(bitmap_tail_clear(s.valid.data(), h.frame_count, g.streams), "位图多余高位不为 0");

    // 子块按 (帧, 流) 递增，且每一条帧带内的流区间首尾相接，等价于恰好铺满。
    const u64 payload_end = kEnvelopeSize + payload_len;
    u64 data_floor = kEnvelopeSize + b.size();
    u32 band_start = 0, band_frames = 0;
    u32 next_k = 0;
    s.chunks.reserve(h.subchunk_count);
    for (u32 i = 0; i < h.subchunk_count; ++i) {
        const u8 *q = p + kShardHeaderSize + u64(i) * kSubChunkSize;
        const u32 k = load<u32>(q + 20);
        SubChunk c{load<u32>(q), load<u32>(q + 4), load<u32>(q + 8), load<u32>(q + 12), load<u32>(q + 16), u16(k), u16(k >> 16),
                   u64(load<u32>(q + 24)) | u64(load<u32>(q + 28)) << 32};
        if (next_k == 0) {
            need(c.frame_offset == band_start && c.frame_count > 0 && c.frame_count <= h.frame_count - band_start, "子块没有铺满帧范围");
            band_frames = c.frame_count;
        } else {
            need(c.frame_offset == band_start && c.frame_count == band_frames, "同一帧带的子块高度不同");
        }
        need(c.k_start == next_k && c.k_count > 0 && u32(c.k_start) + c.k_count <= g.streams, "子块没有铺满流范围");
        const u64 raw = checked_mul(checked_mul(c.k_count, c.frame_count), u64(g.samples) * g.elem_size);
        need(raw == c.raw_len && raw <= kMaxSubchunkRaw, "子块原始长度不符");
        bool any = false;
        for (u32 f = 0; f < c.frame_count && !any; ++f)
            for (u32 q2 = 0; q2 < c.k_count && !any; ++q2) any = bit_at(s.valid.data(), words, c.frame_offset + f, c.k_start + q2);
        if (c.stored_len == 0) {
            need(c.rel_offset == 0 && c.xxh3 == 0 && !any, "空块标记与位图矛盾");
        } else {
            need(c.rel_offset % 16 == 0 && c.stored_len <= c.raw_len && c.rel_offset >= data_floor && in_range(c.rel_offset, c.stored_len, payload_end), "子块位置越界或重叠");
            data_floor = u64(c.rel_offset) + c.stored_len;
        }
        next_k += c.k_count;
        if (next_k == g.streams) next_k = 0, band_start += band_frames;
        s.chunks.push_back(c);
    }
    need(next_k == 0 && band_start == h.frame_count, "子块没有铺满整个 Shard");
    return s;
}

Bytes ZoneHead::encode() const {
    Bytes b(kZoneHeaderSize + columns.size() * kZoneColumnSize);
    Put p(b.data());
    p(scan)(u16(columns.size()))(u16(0))(frame_start)(frame_count)(u32(0))(u64(0));
    for (auto &c : columns)
        p(c.column)(c.codec)(c.valid_mode)(c.valid_codec)(u8(0))(u16(0))(c.data_off)(c.data_len)(c.data_raw)(c.valid_off)(c.valid_len)(c.valid_raw)(c.data_xxh3)(c.valid_xxh3);
    return b;
}

ZoneHead ZoneHead::decode(ByteView b, const ScanDef &def, const Key &key, const BlockDetail &d, u64 payload_len) {
    ZoneHead z;
    need(b.size() == kZoneHeaderSize + def.columns.size() * kZoneColumnSize, "列数与定义不符");
    const u8 *p = b.data();
    z.scan = load<u32>(p);
    z.frame_start = load<u64>(p + 8);
    z.frame_count = load<u32>(p + 16);
    need(z.scan == key.scan && load<u16>(p + 4) == def.columns.size() && z.frame_start == key.ordinal && z.frame_count == d.frame_count, "身份与目录不符");
    const u64 payload_end = kEnvelopeSize + payload_len;
    u64 data_floor = kEnvelopeSize + b.size(), raw_total = 0;
    auto segment = [&](u32 off, u32 len, u32 raw, u64 hash) {
        if (len == 0) return need(off == 0 && hash == 0, "空数据段带有位置或摘要");
        need(off % 8 == 0 && len <= raw && off >= data_floor && in_range(off, len, payload_end), "数据段位置越界或重叠");
        data_floor = u64(off) + len;
    };
    for (std::size_t i = 0; i < def.columns.size(); ++i) {
        const u8 *q = p + kZoneHeaderSize + i * kZoneColumnSize;
        const ColumnDef &cd = def.columns[i];
        ZoneColumn c{load<u16>(q), q[2], q[3], q[4], load<u32>(q + 8), load<u32>(q + 12), load<u32>(q + 16), load<u32>(q + 20),
                     load<u32>(q + 24), load<u32>(q + 28), load<u64>(q + 32), load<u64>(q + 40)};
        need(c.column == i, "列项顺序不符");
        if (!codec_supported(c.codec)) fail(USS_ERR_UNSUPPORTED_FEATURE, "列使用了本库不支持的编码");
        need(c.valid_mode <= kAllNull && (cd.nullable || c.valid_mode == kAllValid), "空值标记与定义矛盾");
        need(c.valid_codec == kCodecNone || c.valid_codec == kCodecBitLz4, "位图编码不合法");
        need(z.frame_count && c.data_raw % z.frame_count == 0 && c.data_raw / z.frame_count == cd.frame_bytes(), "列的原始长度不符");
        need((c.data_len == 0) == (c.valid_mode == kAllNull) && (c.data_len || c.codec == kCodecNone), "列数据与空值标记矛盾");
        need((c.valid_len != 0) == (c.valid_mode == kBitmap) && (c.valid_len || c.valid_codec == kCodecNone), "位图与空值标记矛盾");
        need((raw_total += u64(c.data_raw) + c.valid_raw) <= kMaxBlockRaw, "原始长度超过 1 GiB");
        need(c.valid_raw == (c.valid_mode == kBitmap ? checked_mul(z.frame_count, row_words(cd.slots) * 4) : 0), "位图长度不符");
        segment(c.data_off, c.data_len, c.data_raw, c.data_xxh3);
        segment(c.valid_off, c.valid_len, c.valid_raw, c.valid_xxh3);
        z.columns.push_back(c);
    }
    return z;
}

} // namespace uss
