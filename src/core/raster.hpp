// 派生图：头段编解码、瓦片几何和平面读写，格式见 docs/WIRE_FORMAT.md 8.2。
#pragma once
#include "definition.hpp"
#include "wire.hpp"

#include <functional>

namespace uss {

struct Tile {
    u64 rel = 0;
    u32 stored_len = 0, raw_len = 0;
    u64 xxh3 = 0;
    u8 codec = 0;
};
inline constexpr u64 kRasterHeaderSize = 16;
inline constexpr u64 kTileSize = 32;

struct TileRect {
    u32 plane = 0, row = 0, col = 0, rows = 0, cols = 0;
};
// 第 i 个瓦片的位置，由次序决定。
TileRect tile_rect(const RasterDef &d, u64 i);

struct RasterHead {
    std::string json;
    RasterDef def;
    std::vector<Tile> tiles;

    static u64 table_offset(u64 json_len) { return align_up(kEnvelopeSize + kRasterHeaderSize + json_len, 8); }
    Bytes encode() const;
    static RasterHead decode(ByteView head, u64 payload_len);
};

// 核对状态、来源标志与来源 Scan 只含规定的取值；其他平面不检查。写入前与核验时共用。
void check_plane_values(const RasterDef &d, const PlaneDef &p, ByteView values, uss_status err);

// 编码全部平面，输入排列为 [行][列][分量]；状态不是“有效”的数值写 0。返回留出信封位置的整条 Record。
Bytes encode_raster(RasterHead &head, std::span<const uss_input> planes, uss_compression compression, u64 &head_len);

} // namespace uss
