// 公共基础：错误类型、小端读写、受检算术与摘要。
#pragma once

#include "uss_core.h"

#define XXH_INLINE_ALL
#include <xxhash.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

static_assert(std::endian::native == std::endian::little, "仅支持小端平台");

namespace uss {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
using Bytes = std::vector<u8>;
using ByteView = std::span<const u8>;
using Uuid = std::array<u8, 16>;

struct Error : std::runtime_error {
    uss_status status;
    Error(uss_status s, const std::string &message) : std::runtime_error(message), status(s) {}
};

[[noreturn]] inline void fail(uss_status s, const std::string &message) { throw Error(s, message); }
inline void require(bool ok, uss_status s, const char *message) {
    if (!ok) fail(s, message);
}

inline u64 checked_add(u64 a, u64 b) {
    if (b > UINT64_MAX - a) fail(USS_ERR_OUT_OF_RANGE, "长度相加溢出");
    return a + b;
}
inline u64 checked_mul(u64 a, u64 b) {
    if (a != 0 && b > UINT64_MAX / a) fail(USS_ERR_OUT_OF_RANGE, "长度相乘溢出");
    return a * b;
}
inline bool in_range(u64 offset, u64 len, u64 limit) { return offset <= limit && len <= limit - offset; }
constexpr u64 align_up(u64 v, u64 a) { return (v + a - 1) / a * a; }

// 全部摘要都经过这里。模糊测试构建中恒为 0，使随机改写的内容能越过摘要核对，到达后面的解析代码。
#if defined(USS_FUZZING)
inline u64 xxh3(ByteView) { return 0; }
#else
inline u64 xxh3(ByteView b) { return XXH3_64bits(b.data(), b.size()); }
#endif
inline ByteView bytes_of(std::string_view s) { return {reinterpret_cast<const u8 *>(s.data()), s.size()}; }

template <class T> T load(const u8 *p) {
    static_assert(std::is_trivially_copyable_v<T>);
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}
template <class T> T load(ByteView b, u64 offset) {
    if (!in_range(offset, sizeof(T), b.size())) fail(USS_ERR_CORRUPT_DATA, "字段越过缓冲末尾");
    return load<T>(b.data() + offset);
}
template <class T> void store(u8 *p, T v) { std::memcpy(p, &v, sizeof v); }

// 顺序写小端字段；用于固定布局的头部。
class Put {
public:
    explicit Put(u8 *p) : p_(p) {}
    template <class T> Put &operator()(T v) {
        store(p_, v);
        p_ += sizeof v;
        return *this;
    }
    Put &bytes(const void *src, std::size_t n) {
        std::memcpy(p_, src, n);
        p_ += n;
        return *this;
    }

private:
    u8 *p_;
};

} // namespace uss
