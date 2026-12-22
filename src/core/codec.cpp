#include "codec.hpp"

#include <lz4.h>
#include <zstd.h>

#include <memory>

namespace uss {
namespace {

// 8×8 位矩阵转置：输入第 k 字节的第 p 位换到输出第 p 字节的第 k 位。
inline u64 transpose8(u64 x) {
    u64 t = (x ^ (x >> 7)) & 0x00AA00AA00AA00AAull;
    x ^= t ^ (t << 7);
    t = (x ^ (x >> 14)) & 0x0000CCCC0000CCCCull;
    x ^= t ^ (t << 14);
    t = (x ^ (x >> 28)) & 0x00000000F0F0F0F0ull;
    return x ^ t ^ (t << 28);
}

template <class U> inline U zigzag(U d) {
    using S = std::make_signed_t<U>;
    constexpr int bits = sizeof(U) * 8;
    return static_cast<U>(static_cast<U>(d << 1) ^ static_cast<U>(static_cast<S>(d) >> (bits - 1)));
}
template <class U> inline U unzigzag(U z) { return static_cast<U>((z >> 1) ^ static_cast<U>(U(0) - (z & 1))); }

template <class U, bool Delta> void filter(const u8 *raw, u8 *out, u64 n, u64 run) {
    constexpr int e = sizeof(U);
    const u64 planes = n / 8;
    u64 left = 0; // 距下一个段首还有几个元素
    U prev = 0;
    auto next = [&](u64 i) -> U {
        U x = load<U>(raw + i * e);
        if constexpr (Delta) {
            U d = left == 0 ? x : static_cast<U>(x - prev);
            left = (left == 0 ? run : left) - 1;
            prev = x;
            return zigzag<U>(d);
        }
        return x;
    };
    for (u64 i = 0; i < planes; ++i) {
        U v[8];
        for (int k = 0; k < 8; ++k) v[k] = next(i * 8 + k);
        for (int b = 0; b < e; ++b) {
            u64 w = 0;
            for (int k = 0; k < 8; ++k) w |= u64((v[k] >> (8 * b)) & 0xFF) << (8 * k);
            w = transpose8(w);
            for (int p = 0; p < 8; ++p) out[u64(b * 8 + p) * planes + i] = u8(w >> (8 * p));
        }
    }
    for (u64 i = planes * 8; i < n; ++i) store<U>(out + i * e, next(i));
}

template <class U, bool Delta> void unfilter(const u8 *in, u8 *raw, u64 n, u64 run) {
    constexpr int e = sizeof(U);
    const u64 planes = n / 8;
    u64 left = 0;
    U prev = 0;
    auto put = [&](u64 i, U z) {
        if constexpr (Delta) {
            U d = unzigzag<U>(z);
            prev = left == 0 ? d : static_cast<U>(d + prev);
            left = (left == 0 ? run : left) - 1;
            store<U>(raw + i * e, prev);
        } else {
            store<U>(raw + i * e, z);
        }
    };
    for (u64 i = 0; i < planes; ++i) {
        U v[8] = {};
        for (int b = 0; b < e; ++b) {
            u64 w = 0;
            for (int p = 0; p < 8; ++p) w |= u64(in[u64(b * 8 + p) * planes + i]) << (8 * p);
            w = transpose8(w);
            for (int k = 0; k < 8; ++k) v[k] = static_cast<U>(v[k] | static_cast<U>(U((w >> (8 * k)) & 0xFF) << (8 * b)));
        }
        for (int k = 0; k < 8; ++k) put(i * 8 + k, v[k]);
    }
    for (u64 i = planes * 8; i < n; ++i) put(i, load<U>(in + i * e));
}

template <bool Forward> void run_filter(bool delta, u32 elem, const u8 *in, u8 *out, u64 n, u64 run) {
    auto go = [&]<class U>(U) {
        if constexpr (Forward)
            delta ? filter<U, true>(in, out, n, run) : filter<U, false>(in, out, n, run);
        else
            delta ? unfilter<U, true>(in, out, n, run) : unfilter<U, false>(in, out, n, run);
    };
    switch (elem) {
    case 1: return go(u8{});
    case 2: return go(u16{});
    case 4: return go(u32{});
    case 8: return go(u64{});
    default: fail(USS_ERR_INTERNAL, "不支持的元素宽度");
    }
}

struct ZstdContexts {
    std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> c{ZSTD_createCCtx(), ZSTD_freeCCtx};
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> d{ZSTD_createDCtx(), ZSTD_freeDCtx};
};
ZstdContexts &zstd() {
    thread_local ZstdContexts ctx;
    if (!ctx.c || !ctx.d) fail(USS_ERR_OUT_OF_MEMORY, "无法分配 Zstd 上下文");
    return ctx;
}

} // namespace

bool codec_supported(u8 c) {
    return c == kCodecNone || c == kCodecBitLz4 || c == kCodecBitZstd || c == kCodecDeltaLz4 || c == kCodecDeltaZstd;
}

Bytes encode_block(u8 codec, ByteView raw, u32 elem, u64 run) {
    if (!codec_supported(codec)) fail(USS_ERR_INTERNAL, "未知的编码");
    if (codec != kCodecNone && !raw.empty()) {
        // LZ4 接口以 int 计长；写端的分块上限远小于此。
        if (raw.size() % elem != 0 || run == 0 || raw.size() > LZ4_MAX_INPUT_SIZE) fail(USS_ERR_INTERNAL, "编码输入长度不合法");
        Bytes tmp(raw.size());
        run_filter<true>((codec >> 4) == 2, elem, raw.data(), tmp.data(), raw.size() / elem, run);
        if ((codec & 0x0F) == 1) {
            Bytes out(std::size_t(LZ4_compressBound(int(tmp.size()))));
            int n = LZ4_compress_default(reinterpret_cast<const char *>(tmp.data()), reinterpret_cast<char *>(out.data()), int(tmp.size()), int(out.size()));
            if (n > 0 && std::size_t(n) < raw.size()) {
                out.resize(std::size_t(n));
                return out;
            }
        } else {
            Bytes out(ZSTD_compressBound(tmp.size()));
            std::size_t n = ZSTD_compressCCtx(zstd().c.get(), out.data(), out.size(), tmp.data(), tmp.size(), 1);
            if (!ZSTD_isError(n) && n < raw.size()) {
                out.resize(n);
                return out;
            }
        }
    }
    return Bytes(raw.begin(), raw.end());
}

void decode_block(u8 codec, ByteView stored, u32 elem, u64 run, std::span<u8> out) {
    if (!codec_supported(codec)) fail(USS_ERR_UNSUPPORTED_FEATURE, "数据块使用了本库不支持的编码");
    if (stored.size() == out.size()) {
        if (!out.empty()) std::memcpy(out.data(), stored.data(), out.size());
        return;
    }
    if (codec == kCodecNone || stored.size() > out.size() || out.size() % elem != 0 || run == 0 || out.size() > LZ4_MAX_INPUT_SIZE)
        fail(USS_ERR_CORRUPT_DATA, "数据块的存储长度与原始长度不相容");
    Bytes tmp(out.size());
    if ((codec & 0x0F) == 1) {
        int n = LZ4_decompress_safe(reinterpret_cast<const char *>(stored.data()), reinterpret_cast<char *>(tmp.data()), int(stored.size()), int(tmp.size()));
        if (n < 0 || std::size_t(n) != tmp.size()) fail(USS_ERR_CORRUPT_DATA, "LZ4 解码长度不符");
    } else {
        if (ZSTD_getFrameContentSize(stored.data(), stored.size()) != tmp.size()) fail(USS_ERR_CORRUPT_DATA, "Zstd 帧头长度不符");
        if (ZSTD_findFrameCompressedSize(stored.data(), stored.size()) != stored.size()) fail(USS_ERR_CORRUPT_DATA, "存储内容不是恰好一个 Zstd 帧");
        std::size_t n = ZSTD_decompressDCtx(zstd().d.get(), tmp.data(), tmp.size(), stored.data(), stored.size());
        if (ZSTD_isError(n) || n != tmp.size()) fail(USS_ERR_CORRUPT_DATA, "Zstd 解码失败");
    }
    run_filter<false>((codec >> 4) == 2, elem, tmp.data(), out.data(), out.size() / elem, run);
}

} // namespace uss
