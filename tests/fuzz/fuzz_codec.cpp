// 模糊测试：数据块编码。任意字节的解码只能成功或报损坏；任意数据编码后再解码须还原。
#include "codec.hpp"

using namespace uss;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 6) return 0;
    static constexpr u8 codecs[] = {kCodecNone, kCodecBitLz4, kCodecBitZstd, kCodecDeltaLz4, kCodecDeltaZstd};
    const u8 codec = codecs[data[0] % 5];
    const u32 elem = 1u << (data[1] % 4);
    const u64 run = load<u16>(data + 2), raw_len = u64(load<u16>(data + 4)) * elem;
    const ByteView body(data + 6, size - 6);

    Bytes out(raw_len);
    try {
        decode_block(codec, body, elem, run, out);
    } catch (const Error &e) {
        if (e.status != USS_ERR_CORRUPT_DATA) __builtin_trap();
    }

    const ByteView raw = body.first(body.size() / elem * elem);
    if (raw.empty() || !run) return 0;
    const Bytes stored = encode_block(codec, raw, elem, run);
    if (stored.size() > raw.size()) __builtin_trap();
    Bytes back(raw.size());
    decode_block(codec, stored, elem, run, back);
    if (!std::equal(raw.begin(), raw.end(), back.begin())) __builtin_trap();
    return 0;
}
