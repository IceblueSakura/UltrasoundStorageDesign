// 测试共用：临时文件、样例定义和可复算的样例数据。
#pragma once
#include "reader.hpp"
#include "verify.hpp"
#include "writer.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <random>
#if defined(_WIN32)
#  include <process.h>
#else
#  include <unistd.h>
#endif

namespace uss::test {

#if defined(_WIN32)
inline int process_id() { return ::_getpid(); }
#else
inline int process_id() { return int(::getpid()); }
#endif

// 固定种子的随机数，直接给出 u32。
class Random {
public:
    using result_type = u32;
    explicit Random(u32 seed) : engine_(seed) {}
    static constexpr u32 min() { return 0; }
    static constexpr u32 max() { return UINT32_MAX; }
    u32 operator()() { return u32(engine_()); }

private:
    std::mt19937 engine_;
};

// SDK 的路径是 UTF-8；标准库在 Windows 上按系统代码页解释窄字符串，因此经过 u8string 转换。
inline std::filesystem::path native_path(const std::string &utf8) { return std::u8string(utf8.begin(), utf8.end()); }

// 文件名带空格和中文，顺便验证路径编码。
class TempFile {
public:
    TempFile() {
        static std::atomic<int> n{0};
        const auto name = "uss 测试 " + std::to_string(process_id()) + "-" + std::to_string(n++) + ".uss";
        const std::u8string full = (std::filesystem::temp_directory_path() / native_path(name)).u8string();
        path_.assign(full.begin(), full.end());
        std::filesystem::remove(native_path(path_));
    }
    ~TempFile() {
        std::error_code e;
        std::filesystem::remove(native_path(path_), e);
    }
    TempFile(const TempFile &) = delete;
    const std::string &str() const { return path_; }

private:
    std::string path_;
};

inline Bytes read_all(const std::string &p) {
    std::ifstream f(native_path(p), std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}
inline void write_all(const std::string &p, ByteView b) {
    std::ofstream f(native_path(p), std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
}

template <class F> uss_status status_of(F &&f) {
    try {
        f();
        return USS_OK;
    } catch (const Error &e) {
        return e.status;
    } catch (const std::bad_alloc &) {
        return USS_ERR_OUT_OF_MEMORY;
    }
}

// 让其后第 n 次（从 0 起）operator new 失败一次；负数表示不再注入。定义在 allocation.cpp。
extern long long fail_allocation_after;

inline std::string replaced(std::string s, const std::string &from, const std::string &to) {
    const auto at = s.find(from);
    REQUIRE_MESSAGE(at != std::string::npos, from);
    return s.replace(at, from.size(), to);
}

inline std::string signal_json(const std::string &dtype, u32 samples) {
    const u32 bits = dtype == "f32" ? 0 : dtype == "u8" || dtype == "i8" ? 8 : dtype == "i16" || dtype == "u16" ? 14 : 24;
    return R"({"dtype":")" + dtype + R"(","sample_count":)" + std::to_string(samples) +
           R"(,"sample_interval_ns":10,"start_delay_ns":0,"time_zero_ref":"trigger","signal_representation":"raw_rf","adc_effective_bits":)" + std::to_string(bits) +
           R"(,"adc_bit_alignment":")" + (bits ? "lsb" : "none") + R"(","adc_signed":)" + (dtype[0] == 'u' ? "false" : "true") +
           R"(,"amplitude_scale_mode":"linear","raw_zero_offset":0,"amplitude_scale":1,"amplitude_unit":"raw_counts"})";
}

struct GroupSpec {
    std::string dtype = "i16";
    u32 streams = 1, samples = 64;
};

struct Sample {
    std::string public_json, pattern_json;
};

// 单晶：每组若干路，带时间戳、可空网格坐标、按路记录的入射点与质量。
inline Sample single_element(const std::string &scan_id, const std::vector<GroupSpec> &groups) {
    std::string g, s;
    for (std::size_t i = 0; i < groups.size(); ++i) {
        const std::string n = std::to_string(i), sep = i ? "," : "";
        g += sep + R"({"name":"W)" + n + R"(","signal":)" + signal_json(groups[i].dtype, groups[i].samples) + R"(,"streams":[)";
        s += sep + "[";
        for (u32 q = 0; q < groups[i].streams; ++q) {
            g += (q ? "," : "") + (R"({"id":"W)" + n + "-" + std::to_string(q) + R"(","event":0})");
            s += (q ? "," : "") + (R"({"rx_probe_id":"P0","rx_channel_id":)" + std::to_string(q) + "}");
        }
        g += "]}";
        s += "]";
    }
    Sample r;
    r.public_json = R"({"scan_id":")" + scan_id + R"(","pattern":{"id":"uss.single-element","version":"1.0"},"retention":"full_wave",
      "events":[{"id":"E0","time_offset_ns":0}],"groups":[)" + g + R"(],
      "columns":[
        {"name":"t","role":"timestamp_mono_ns","dtype":"i64","components":1,"scope":"frame","nullable":false},
        {"name":"cell","role":"cell","dtype":"i32","components":2,"scope":"frame","nullable":true},
        {"name":"hit","role":"surface_point","dtype":"f64","components":3,"scope":"stream","nullable":true},
        {"name":"q","role":"quality","dtype":"u8","components":1,"scope":"stream","nullable":false}],
      "position":null,"cell":{"column":"cell","axis_names":["U","V"],"origin":[0,0],"step":[1,1],"unit":"mm","crs_ref":"w"},
      "zone_stats":{"time":"t","cell":"cell","xyz":"hit"}})";
    r.pattern_json = R"({"probes":[{"probe_id":"P0"}],"events":[{"tx_probe_id":"P0","tx_channel_id":0}],"streams":[)" + s + "]}";
    return r;
}

// 一段由种子决定的输入，缺失处已填 0，可直接与读回结果比较。
struct Input {
    u64 frames = 0;
    ScanDef def;
    std::vector<Bytes> waves, columns;
    std::vector<std::vector<u32>> wave_valid, column_valid;

    static Input make(const Sample &sample, u64 frames, u32 seed, double missing = 0.1) {
        Input in;
        in.frames = frames;
        in.def = parse_public_definition(sample.public_json, USS_ERR_INVALID_DEFINITION);
        Random rng(seed);
        std::uniform_real_distribution<double> u(0, 1);
        auto bits = [&](u64 slots, double p) {
            std::vector<u32> v(std::size_t(frames * row_words(slots)));
            for (u64 f = 0; f < frames; ++f)
                for (u64 q = 0; q < slots; ++q)
                    if (u(rng) >= p) v[std::size_t(f * row_words(slots) + q / 32)] |= 1u << (q % 32);
            return v;
        };
        for (auto &g : in.def.groups) {
            Bytes d(std::size_t(frames * g.frame_bytes()));
            auto v = bits(g.streams, missing);
            const u64 wave = u64(g.samples) * g.elem_size;
            for (u64 f = 0; f < frames; ++f)
                for (u64 q = 0; q < g.streams; ++q) {
                    if (!bit_at(v.data(), row_words(g.streams), f, q)) continue;
                    u8 *p = d.data() + (f * g.streams + q) * wave;
                    const double phase = u(rng) * 6;
                    for (u32 s = 0; s < g.samples; ++s) {
                        const double x = 100 * std::sin(phase + s * 0.3) * std::exp(-double(s) / 200) + u(rng);
                        switch (g.dtype) {
                        // 夹杂负零和带载荷的 NaN，核对逐位保留。
                        case USS_F32: store<u32>(p + s * 4, s % 29 == 3 ? 0x80000000u : s % 31 == 5 ? 0x7FC01234u : std::bit_cast<u32>(float(x))); break;
                        case USS_U8: p[s] = u8(128 + x); break;
                        case USS_I32: store<i32>(p + s * 4, i32(x * 1000)); break;
                        default: store<std::int16_t>(p + s * 2, std::int16_t(x * 50)); break;
                        }
                    }
                }
            in.waves.push_back(std::move(d));
            in.wave_valid.push_back(std::move(v));
        }
        for (auto &c : in.def.columns) {
            Bytes d(std::size_t(frames * c.frame_bytes()));
            auto v = bits(c.slots, c.nullable ? missing : 0);
            for (u64 f = 0; f < frames; ++f)
                for (u64 q = 0; q < c.slots; ++q) {
                    if (!bit_at(v.data(), row_words(c.slots), f, q)) continue;
                    for (u32 k = 0; k < c.components; ++k) {
                        u8 *p = d.data() + ((f * c.slots + q) * c.components + k) * c.elem_size;
                        switch (c.dtype) {
                        case USS_I64: store<i64>(p, i64(1000000 + f * 500000 + rng() % 100)); break;
                        case USS_I32: store<i32>(p, i32(k == 0 ? f % 50 : f / 50) - 5); break;
                        case USS_F64: store<double>(p, double(f) * 0.1 + double(q) + k); break;
                        default: *p = u8(rng() % 4); break;
                        }
                    }
                }
            in.columns.push_back(std::move(d));
            in.column_valid.push_back(std::move(v));
        }
        return in;
    }

    void append_to(Writer &w, u64 from, u64 count) const {
        std::vector<uss_input> g, c;
        for (std::size_t i = 0; i < waves.size(); ++i) {
            const u64 b = def.groups[i].frame_bytes(), n = row_words(def.groups[i].streams);
            g.push_back({waves[i].data() + from * b, count * b, wave_valid[i].data() + from * n, count * n * 4});
        }
        for (std::size_t i = 0; i < columns.size(); ++i) {
            const u64 b = def.columns[i].frame_bytes(), n = row_words(def.columns[i].slots);
            c.push_back({columns[i].data() + from * b, count * b, column_valid[i].data() + from * n, count * n * 4});
        }
        w.append(count, g, c);
    }

    // 读回 scan 的前 count 帧并与输入逐字节比较。
    bool matches(Reader &r, u32 scan, u64 count) const {
        for (std::size_t i = 0; i < waves.size(); ++i) {
            const GroupDef &g = def.groups[i];
            WaveRequest q;
            q.scan = scan, q.group = u32(i), q.frame_count = count, q.stream_count = g.streams, q.sample_count = g.samples;
            Bytes out(std::size_t(count * g.frame_bytes()), 0xEE);
            std::vector<u32> v(std::size_t(count * row_words(g.streams)), 0xEEEEEEEE);
            r.read_waves(q, out, v.data(), v.size());
            if (!std::equal(out.begin(), out.end(), waves[i].begin()) || !std::equal(v.begin(), v.end(), wave_valid[i].begin())) return false;
        }
        for (std::size_t i = 0; i < columns.size(); ++i) {
            const ColumnDef &c = def.columns[i];
            Bytes out(std::size_t(count * c.frame_bytes()), 0xEE);
            std::vector<u32> v(std::size_t(count * row_words(c.slots)), 0xEEEEEEEE);
            r.read_column(scan, u32(i), 0, count, out, v.data(), v.size());
            if (!std::equal(out.begin(), out.end(), columns[i].begin()) || !std::equal(v.begin(), v.end(), column_valid[i].begin())) return false;
        }
        return true;
    }
};

inline ScanOptions options(const Sample &s, uss_compression c = USS_COMPRESS_LZ4) {
    ScanOptions o;
    o.public_json = s.public_json;
    o.pattern_json = s.pattern_json;
    o.compression = c;
    return o;
}

} // namespace uss::test
