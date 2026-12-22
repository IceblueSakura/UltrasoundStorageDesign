#include "support.hpp"

using namespace uss;
using namespace uss::test;

namespace {

// 按 WIRE_FORMAT 6.1 的文字逐位实现，只求正确。
Bytes reference_filter(bool delta, const Bytes &raw, u32 e, u64 run) {
    const u64 n = raw.size() / e, planes = n / 8, mask = e == 8 ? ~0ull : (1ull << (8 * e)) - 1;
    std::vector<u64> z(std::size_t(n), 0);
    for (u64 i = 0; i < n; ++i) {
        u64 x = 0, prev = 0;
        std::memcpy(&x, raw.data() + i * e, e);
        if (i % run) std::memcpy(&prev, raw.data() + (i - 1) * e, e);
        if (!delta) {
            z[i] = x;
            continue;
        }
        const u64 d = (x - prev) & mask;
        const bool negative = d >> (8 * e - 1) & 1;
        z[i] = ((d << 1) ^ (negative ? ~0ull : 0)) & mask;
    }
    Bytes out(raw.size());
    for (u64 i = 0; i < planes; ++i)
        for (u64 j = 0; j < 8; ++j)
            for (u32 bit = 0; bit < 8 * e; ++bit)
                if (z[8 * i + j] >> bit & 1) out[std::size_t(bit * planes + i)] |= u8(1u << j);
    for (u64 i = planes * 8; i < n; ++i) std::memcpy(out.data() + i * e, &z[i], e);
    return out;
}

// 取出编码器实际压缩的内容：解开压缩层即可。
Bytes filtered(u8 codec, const Bytes &stored, std::size_t raw_len);

} // namespace

#include <lz4.h>
#include <zstd.h>
namespace {
Bytes filtered(u8 codec, const Bytes &stored, std::size_t raw_len) {
    Bytes out(raw_len);
    if ((codec & 15) == 1)
        REQUIRE(LZ4_decompress_safe(reinterpret_cast<const char *>(stored.data()), reinterpret_cast<char *>(out.data()), int(stored.size()), int(raw_len)) == int(raw_len));
    else
        REQUIRE(ZSTD_decompress(out.data(), raw_len, stored.data(), stored.size()) == raw_len);
    return out;
}
} // namespace

TEST_SUITE("codec") {
    TEST_CASE("预处理与规范文字一致，且往返无损") {
        Random rng(1);
        int compressed = 0;
        for (u8 codec : {kCodecBitLz4, kCodecBitZstd, kCodecDeltaLz4, kCodecDeltaZstd})
            for (u32 e : {1u, 2u, 4u, 8u})
                for (u64 n : {1ull, 7ull, 8ull, 9ull, 64ull, 1000ull, 4099ull})
                    for (u64 run : {u64(1), u64(5), n}) {
                        Bytes raw(std::size_t(n * e));
                        for (u64 i = 0; i < n; ++i) {
                            u64 v = u64(i64(300 * std::sin(double(i) / 9))) + rng() % 3;
                            std::memcpy(raw.data() + i * e, &v, e);
                        }
                        const Bytes stored = encode_block(codec, raw, e, run);
                        REQUIRE(stored.size() <= raw.size());
                        if (stored.size() < raw.size()) {
                            ++compressed;
                            CHECK(filtered(codec, stored, raw.size()) == reference_filter(codec >> 4 == 2, raw, e, run));
                        } else {
                            CHECK(stored == raw);
                        }
                        Bytes back(raw.size());
                        decode_block(codec, stored, e, run, back);
                        CHECK(back == raw);
                    }
        CHECK(compressed > 100);
    }

    TEST_CASE("规范 10.1 的手算样例") {
        CHECK(reference_filter(true, {1, 2, 3, 4, 5, 6, 7, 8}, 1, 8) == Bytes{0, 0xFF, 0, 0, 0, 0, 0, 0});
    }

    TEST_CASE("损坏的压缩数据报错而不越界") {
        Bytes raw(4096);
        for (std::size_t i = 0; i < raw.size(); ++i) raw[i] = u8(i / 40);
        Random rng(2);
        for (u8 codec : {kCodecDeltaLz4, kCodecDeltaZstd}) {
            const Bytes good = encode_block(codec, raw, 1, 4096);
            REQUIRE(good.size() < raw.size());
            for (int i = 0; i < 2000; ++i) {
                Bytes bad = good, out(raw.size());
                bad[rng() % bad.size()] ^= u8(1 + rng() % 255);
                bad.resize(1 + rng() % bad.size());
                const uss_status s = status_of([&] { decode_block(codec, bad, 1, 4096, out); });
                CHECK((s == USS_OK || s == USS_ERR_CORRUPT_DATA));
            }
        }
        Bytes out(16);
        CHECK(status_of([&] { decode_block(kCodecNone, Bytes(8), 1, 16, out); }) == USS_ERR_CORRUPT_DATA);
        CHECK(status_of([&] { decode_block(0x13, Bytes(8), 1, 16, out); }) == USS_ERR_UNSUPPORTED_FEATURE);
    }
}
