#include "raster.hpp"
#include "codec.hpp"

#include <algorithm>

namespace uss {
namespace {
void need(bool ok, const char *what) {
    if (!ok) fail(USS_ERR_CORRUPT_DATA, std::string("派生图头段：") + what);
}
} // namespace

TileRect tile_rect(const RasterDef &d, u64 i) {
    const u64 rows = d.tile_rows(), cols = d.tile_cols(), in_plane = i % (rows * cols);
    TileRect r;
    r.plane = u32(i / (rows * cols));
    r.row = u32(in_plane / cols) * d.tile_height;
    r.col = u32(in_plane % cols) * d.tile_width;
    r.rows = std::min(d.tile_height, d.height - r.row);
    r.cols = std::min(d.tile_width, d.width - r.col);
    return r;
}

Bytes RasterHead::encode() const {
    const u64 table = table_offset(json.size()) - kEnvelopeSize;
    Bytes b(std::size_t(table + tiles.size() * kTileSize));
    Put(b.data())(u32(json.size()))(u32(0))(u64(tiles.size())).bytes(json.data(), json.size());
    Put p(b.data() + table);
    for (auto &t : tiles) p(t.rel)(t.stored_len)(t.raw_len)(t.xxh3)(u64(t.codec));
    return b;
}

RasterHead RasterHead::decode(ByteView b, u64 payload_len) {
    need(b.size() >= kRasterHeaderSize, "长度不足");
    RasterHead h;
    const u64 json_len = load<u32>(b.data()), count = load<u64>(b.data() + 8), table = table_offset(json_len) - kEnvelopeSize;
    need(table <= b.size() && count == (b.size() - table) / kTileSize && (b.size() - table) % kTileSize == 0, "长度与计数不符");
    h.json.assign(reinterpret_cast<const char *>(b.data() + kRasterHeaderSize), std::size_t(json_len));
    h.def = parse_raster_definition(h.json, USS_ERR_CORRUPT_DATA);
    need(count == h.def.tile_count(), "瓦片数与定义不符");
    u64 floor = kEnvelopeSize + b.size();
    for (u64 i = 0; i < count; ++i) {
        const u8 *p = b.data() + table + i * kTileSize;
        const Tile t{load<u64>(p), load<u32>(p + 8), load<u32>(p + 12), load<u64>(p + 16), p[24]};
        const TileRect r = tile_rect(h.def, i);
        const PlaneDef &pl = h.def.planes[r.plane];
        need(t.raw_len == u64(r.rows) * r.cols * pl.components * pl.elem_size && t.stored_len > 0 && t.stored_len <= t.raw_len, "瓦片长度不符");
        need(t.rel % 8 == 0 && t.rel >= floor && in_range(t.rel, t.stored_len, kEnvelopeSize + payload_len), "瓦片位置越界或重叠");
        if (!codec_supported(t.codec)) fail(USS_ERR_UNSUPPORTED_FEATURE, "瓦片使用了本库不支持的编码");
        floor = t.rel + t.stored_len;
        h.tiles.push_back(t);
    }
    return h;
}

void check_plane_values(const RasterDef &d, const PlaneDef &p, ByteView values, uss_status err) {
    auto need = [&](bool ok, const char *what) { if (!ok) fail(err, "平面“" + p.name + "”" + what); };
    if (p.role == "status") need(std::all_of(values.begin(), values.end(), [](u8 v) { return v <= 5; }), "含有未定义的状态");
    if (p.role == "source_flags") need(std::all_of(values.begin(), values.end(), [](u8 v) { return v <= 7; }), "含有未定义的标志位");
    if (p.role != "source_scan") return;
    for (std::size_t i = 0; i < values.size(); i += 4) {
        const u32 scan = load<u32>(values.data() + i);
        need(scan == UINT32_MAX || std::any_of(d.sources.begin(), d.sources.end(), [&](auto &s) { return s.first == scan; }), "引用了没有列出的来源 Scan");
    }
}

Bytes encode_raster(RasterHead &head, std::span<const uss_input> planes, uss_compression compression, u64 &head_len) {
    const RasterDef &d = head.def;
    if (d.tile_count() > kMaxHead / kTileSize) fail(USS_ERR_OUT_OF_RANGE, "瓦片过多，请增大瓦片尺寸");
    head_len = RasterHead::table_offset(head.json.size()) - kEnvelopeSize + d.tile_count() * kTileSize;
    if (head_len > kMaxHead) fail(USS_ERR_OUT_OF_RANGE, "派生图头段超过 256 MiB");
    Bytes record(std::size_t(kEnvelopeSize + head_len)), raw;
    for (u64 i = 0; i < d.tile_count(); ++i) {
        const TileRect r = tile_rect(d, i);
        const PlaneDef &p = d.planes[r.plane];
        const u8 *src = static_cast<const u8 *>(planes[r.plane].data);
        const u8 *status = p.role == "value" ? static_cast<const u8 *>(planes[*d.companion(r.plane, "status")].data) : nullptr;
        const u64 cells = u64(r.rows) * r.cols, e = p.elem_size;
        raw.assign(std::size_t(cells * p.components * e), 0);
        for (u32 y = 0; y < r.rows; ++y)
            for (u32 x = 0; x < r.cols; ++x) {
                const u64 at = u64(r.row + y) * d.width + r.col + x, to = u64(y) * r.cols + x;
                if (status && status[at] != 1) continue;
                for (u32 k = 0; k < p.components; ++k) std::memcpy(raw.data() + (k * cells + to) * e, src + (at * p.components + k) * e, std::size_t(e));
            }
        Tile t;
        if (compression != USS_COMPRESS_NONE) t.codec = u8((dtype_is_float(p.dtype) ? 0x10 : 0x20) | (compression == USS_COMPRESS_LZ4 ? 1 : 2));
        const Bytes stored = encode_block(t.codec, raw, p.elem_size, cells);
        record.resize(std::size_t(align_up(record.size(), 8)));
        t.rel = record.size();
        t.stored_len = u32(stored.size());
        t.raw_len = u32(raw.size());
        t.xxh3 = xxh3(stored);
        record.insert(record.end(), stored.begin(), stored.end());
        head.tiles.push_back(t);
    }
    const Bytes encoded = head.encode();
    std::copy(encoded.begin(), encoded.end(), record.begin() + kEnvelopeSize);
    return record;
}

} // namespace uss
