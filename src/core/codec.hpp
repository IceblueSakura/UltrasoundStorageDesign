// 数据块编码，规则见 docs/WIRE_FORMAT.md 6.1。
#pragma once
#include "common.hpp"

namespace uss {

enum Codec : u8 {
    kCodecNone = 0x00,
    kCodecBitLz4 = 0x11,
    kCodecBitZstd = 0x12,
    kCodecDeltaLz4 = 0x21,
    kCodecDeltaZstd = 0x22,
};

bool codec_supported(u8 codec);

// 编码 raw，返回实际存储的字节。压缩不变小时原样返回，此时长度等于原长。
// run 是一段的元素数，差分在段首重新开始。
Bytes encode_block(u8 codec, ByteView raw, u32 elem_size, u64 run);

// 解码到 out，out 的长度即 raw_len。任何不符都抛出 USS_ERR_CORRUPT_DATA。
void decode_block(u8 codec, ByteView stored, u32 elem_size, u64 run, std::span<u8> out);

} // namespace uss
