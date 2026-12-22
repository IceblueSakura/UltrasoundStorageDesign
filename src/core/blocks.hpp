// Shard 与列区头段的编解码；读端和写端共用同一份布局定义。
#pragma once
#include "definition.hpp"
#include "wire.hpp"

namespace uss {

struct ShardHead {
    ShardHeader header;
    std::vector<SubChunk> chunks;
    std::vector<u32> valid; // [帧][ceil(K_g/32)]

    Bytes encode() const;
    // 核对头段与定义、目录叶项一致，且子块恰好铺满。payload_len 为信封记录的载荷长度。
    static ShardHead decode(ByteView head, const GroupDef &g, const Key &key, const BlockDetail &d, u64 payload_len);
};

struct ZoneHead {
    u32 scan = 0;
    u64 frame_start = 0;
    u32 frame_count = 0;
    std::vector<ZoneColumn> columns;

    Bytes encode() const;
    static ZoneHead decode(ByteView head, const ScanDef &def, const Key &key, const BlockDetail &d, u64 payload_len);
};

// 按 [格][分量][帧] 排列的一列更新目录统计；该列不参与统计时什么也不做。valid 为空指针表示全部有值。
void add_statistics(BlockDetail &d, const ScanDef &def, u32 column, const Bytes &lanes, const u32 *valid, u64 frames);
bool same_statistics(const BlockDetail &a, const BlockDetail &b);

// 位图每行的多余高位必须为 0。
bool bitmap_tail_clear(const u32 *rows, u64 frames, u64 slots);
inline bool bit_at(const u32 *rows, u64 words, u64 frame, u64 slot) { return rows[frame * words + slot / 32] >> (slot % 32) & 1; }

// 解码后的一列。全部为空时没有数据，全部有值时没有位图：帧数只是文件里的声明，不为它展开内存。
struct ColumnBlock {
    u8 mode = kAllValid;
    Bytes data;            // [格][分量][帧]
    std::vector<u32> bits; // [帧][ceil(格数/32)]，仅 kBitmap
    const u32 *valid() const { return mode == kBitmap ? bits.data() : nullptr; }
};

} // namespace uss
