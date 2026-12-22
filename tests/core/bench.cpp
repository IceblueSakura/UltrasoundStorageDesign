// 吞吐测量：按给定节奏或全速写入双通道单晶波形，再顺序读回。不属于通过与否的测试。
#include "uss_core.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;
static double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }
static void ok(uss_status s) {
    if (s) std::fprintf(stderr, "%s：%s\n", uss_core_error_name(s), uss_core_last_error()), std::exit(1);
}

int main(int argc, char **argv) {
    if (argc < 3) return std::fprintf(stderr, "用法：uss_bench <输出文件> <秒数> [lz4|zstd|none]\n"), 2;
    const int seconds = std::atoi(argv[2]);
    const std::string codec = argc > 3 ? argv[3] : "lz4";
    const uint32_t samples = 10000, rate = 2000, channels = 2, step = 200; // 每 0.1 秒交付一批
    std::string signal = R"("signal":{"dtype":"i16","sample_count":10000,"sample_interval_ns":10,"start_delay_ns":0,"time_zero_ref":"trigger",
        "signal_representation":"raw_rf","adc_effective_bits":14,"adc_bit_alignment":"lsb","adc_signed":true,"amplitude_scale_mode":"linear",
        "raw_zero_offset":0,"amplitude_scale":1,"amplitude_unit":"raw_counts"})";
    std::string pub = R"({"scan_id":"B","pattern":{"id":"uss.single-element","version":"1.0"},"retention":"full_wave","events":[{"id":"E"}],"groups":[
        {"name":"A",)" + signal + R"(,"streams":[{"id":"A","event":0}]},{"name":"B",)" + signal + R"(,"streams":[{"id":"B","event":0}]}],
        "columns":[{"name":"t","role":"timestamp_mono_ns","dtype":"i64","components":1,"scope":"frame","nullable":false},
        {"name":"enc","role":"position","dtype":"i64","components":4,"scope":"frame","nullable":true},
        {"name":"q","role":"quality","dtype":"u8","components":1,"scope":"stream","nullable":false}],"zone_stats":{"time":"t"}})";
    std::string pat = R"({"probes":[{"probe_id":"P"}],"events":[{"tx_probe_id":"P","tx_channel_id":0}],
        "streams":[[{"rx_probe_id":"P","rx_channel_id":0}],[{"rx_probe_id":"P","rx_channel_id":1}]]})";

    // 合成波形：衰减回波加噪声，14 位。
    std::mt19937 rng(1);
    std::normal_distribution<float> noise(0, 6);
    std::vector<int16_t> wave(size_t(step) * samples);
    for (uint32_t f = 0; f < step; ++f)
        for (uint32_t s = 0; s < samples; ++s) {
            double v = noise(rng);
            for (int e = 0; e < 4; ++e) {
                const double d = double(s) - 800 - e * 2300 - f * 0.05;
                v += 6000 * std::pow(0.5, e) * std::exp(-d * d / 6000) * std::sin(d * 0.31);
            }
            wave[size_t(f) * samples + s] = int16_t(std::lround(v));
        }
    std::vector<int64_t> t(step), enc(step * 4);
    std::vector<uint8_t> q(step * channels, 1);

    std::remove(argv[1]);
    uss_writer *w = nullptr;
    ok(uss_core_writer_create(argv[1], nullptr, &w));
    uss_scan_options so{};
    so.struct_size = sizeof so;
    so.public_json = pub.data(), so.public_len = pub.size(), so.pattern_json = pat.data(), so.pattern_len = pat.size();
    so.compression = codec == "zstd" ? USS_COMPRESS_ZSTD : codec == "none" ? USS_COMPRESS_NONE : USS_COMPRESS_LZ4;
    ok(uss_core_writer_begin_scan(w, &so, nullptr));
    std::vector<double> flushes;
    const auto start = Clock::now();
    for (int i = 0; i < seconds * 10; ++i) {
        for (uint32_t f = 0; f < step; ++f) t[f] = int64_t(i * step + f) * 500000, enc[f * 4] = i * step + f;
        uss_input g[2] = {{wave.data(), wave.size() * 2, nullptr, 0}, {wave.data(), wave.size() * 2, nullptr, 0}};
        uss_input c[3] = {{t.data(), t.size() * 8, nullptr, 0}, {enc.data(), enc.size() * 8, nullptr, 0}, {q.data(), q.size(), nullptr, 0}};
        uss_batch b{sizeof b, 2, 3, 0, step, g, c};
        ok(uss_core_writer_append(w, &b));
        if (i % 10 == 9) {
            const auto at = Clock::now();
            ok(uss_core_writer_flush(w));
            flushes.push_back(since(at) * 1000);
        }
    }
    ok(uss_core_writer_complete_scan(w, USS_END_NORMAL, 0));
    ok(uss_core_writer_seal(w));
    const double wrote = since(start), raw = double(seconds) * rate * channels * samples * 2 / 1e6;
    uss_core_writer_close(w);

    uss_reader *r = nullptr;
    ok(uss_core_reader_open(argv[1], USS_OPEN_SEALED_ONLY, &r));
    uss_file_info fi{};
    fi.struct_size = sizeof fi;
    ok(uss_core_reader_file_info(r, &fi));
    std::vector<int16_t> back(size_t(rate) * samples);
    const auto rs = Clock::now();
    for (int i = 0; i < seconds; ++i)
        for (uint32_t g = 0; g < channels; ++g) {
            uss_wave_request rq{};
            rq.struct_size = sizeof rq;
            rq.group = g, rq.frame_start = uint64_t(i) * rate, rq.frame_count = rate, rq.stream_count = 1, rq.sample_count = samples;
            ok(uss_core_reader_read_waves(r, &rq, back.data(), back.size() * 2, nullptr, 0));
        }
    const double read = since(rs);
    std::vector<double> single;
    for (int i = 0; i < 2000; ++i) {
        uss_wave_request rq{};
        rq.struct_size = sizeof rq;
        rq.frame_start = rng() % (uint64_t(seconds) * rate), rq.frame_count = 1, rq.stream_count = 1, rq.sample_count = samples;
        const auto at = Clock::now();
        ok(uss_core_reader_read_waves(r, &rq, back.data(), samples * 2, nullptr, 0));
        single.push_back(since(at) * 1000);
    }
    uss_core_reader_close(r);
    std::sort(flushes.begin(), flushes.end());
    std::sort(single.begin(), single.end());
    std::printf("%s：原始 %.0f MB，文件 %.0f MB，压缩比 %.2f\n写入 %.0f MB/s，刷新中位 %.1f ms、最大 %.1f ms\n顺序读 %.0f MB/s，随机单条中位 %.2f ms、p99 %.2f ms\n",
                codec.c_str(), raw, double(fi.committed_file_size) / 1e6, raw * 1e6 / double(fi.committed_file_size), raw / wrote,
                flushes[flushes.size() / 2], flushes.back(), raw / read, single[single.size() / 2], single[single.size() * 99 / 100]);
}
