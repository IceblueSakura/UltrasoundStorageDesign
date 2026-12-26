// 吞吐与长时间写入测量：写入双通道单晶波形，再读回比较。不属于自动测试。
#include "uss_core.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>
#if defined(__linux__)
#  include <fcntl.h>
#  include <unistd.h>
#endif

using Clock = std::chrono::steady_clock;
static double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }
static void ok(uss_status s) {
    if (s) std::fprintf(stderr, "%s：%s\n", uss_core_error_name(s), uss_core_last_error()), std::exit(1);
}

// 本进程当前与最高的常驻内存（MB）和累计从磁盘读取的字节；只在 Linux 上可得。
static double status_mb(const char *key) {
    std::ifstream f("/proc/self/status");
    for (std::string line; std::getline(f, line);)
        if (line.rfind(key, 0) == 0) return std::atof(line.c_str() + std::string(key).size()) / 1024;
    return 0;
}
static uint64_t bytes_read() {
    std::ifstream f("/proc/self/io");
    std::string key;
    for (uint64_t v; f >> key >> v;)
        if (key == "rchar:") return v;
    return 0;
}
// 让系统丢掉这个文件的页缓存，之后的读取才会真正读盘。
static void drop_cache([[maybe_unused]] const char *path) {
#if defined(__linux__)
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    close(fd);
#endif
}
static double at(std::vector<double> &v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(double(v.size()) * q))];
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::fputs("用法：uss_bench <输出文件> <数据秒数> [lz4|zstd|none] [paced]\n"
                   "  每个数据秒是双通道 2000 帧、80 MB。默认全速写入；paced 按真实节奏写入，并由另一个线程边写边读\n", stderr);
        return 2;
    }
    const int seconds = std::atoi(argv[2]);
    const std::string codec = argc > 3 ? argv[3] : "lz4";
    const bool paced = argc > 4 && std::string(argv[4]) == "paced";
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
    ok(uss_core_writer_flush(w));

    // 边写边读：跟到最新提交，取最后一批与写入内容比较。
    std::atomic<bool> writing{true};
    std::vector<double> refreshes;
    uint64_t followed = 0;
    std::thread follower([&] {
        if (!paced) return;
        uss_reader *r = nullptr;
        ok(uss_core_reader_open(argv[1], USS_OPEN_LIVE_READ, &r));
        std::vector<int16_t> back(wave.size());
        while (writing) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            const auto from = Clock::now();
            ok(uss_core_reader_refresh(r, nullptr));
            uss_scan_info si{};
            si.struct_size = sizeof si;
            ok(uss_core_reader_scan_info(r, 0, &si));
            if (si.frame_count < step) continue;
            uss_wave_request rq{};
            rq.struct_size = sizeof rq;
            rq.group = 1, rq.frame_start = si.frame_count - step, rq.frame_count = step, rq.stream_count = 1, rq.sample_count = samples;
            ok(uss_core_reader_read_waves(r, &rq, back.data(), back.size() * 2, nullptr, 0));
            if (back != wave) std::fputs("边写边读的内容不符\n", stderr), std::exit(1);
            refreshes.push_back(since(from) * 1000);
            followed = si.frame_count;
        }
        uss_core_reader_close(r);
    });

    std::vector<double> flushes, appends;
    double late = 0, early_rss = 0;
    const auto start = Clock::now();
    for (int i = 0; i < seconds * 10; ++i) {
        if (paced) {
            std::this_thread::sleep_until(start + std::chrono::milliseconds(100) * (i + 1));
            late = std::max(late, since(start) * 1000 - 100.0 * (i + 1));
        }
        for (uint32_t f = 0; f < step; ++f) t[f] = int64_t(i * int64_t(step) + f) * 500000, enc[f * 4] = i * int64_t(step) + f;
        uss_input g[2] = {{wave.data(), wave.size() * 2, nullptr, 0}, {wave.data(), wave.size() * 2, nullptr, 0}};
        uss_input c[3] = {{t.data(), t.size() * 8, nullptr, 0}, {enc.data(), enc.size() * 8, nullptr, 0}, {q.data(), q.size(), nullptr, 0}};
        uss_batch b{sizeof b, 2, 3, 0, step, g, c};
        auto from = Clock::now();
        ok(uss_core_writer_append(w, &b));
        appends.push_back(since(from) * 1000);
        if (i % 10 == 9) {
            from = Clock::now();
            ok(uss_core_writer_flush(w));
            flushes.push_back(since(from) * 1000);
        }
        if (i == std::min(seconds, 60) * 10 - 1) early_rss = status_mb("VmRSS:");
    }
    writing = false;
    follower.join();
    const double rss = status_mb("VmRSS:");
    auto from = Clock::now();
    ok(uss_core_writer_complete_scan(w, USS_END_NORMAL, 0));
    ok(uss_core_writer_seal(w));
    const double sealing = since(from) * 1000, wrote = since(start), raw = double(seconds) * rate * channels * samples * 2 / 1e6;
    ok(uss_core_writer_close(w));

    drop_cache(argv[1]);
    uss_reader *r = nullptr;
    const uint64_t read_before = bytes_read();
    from = Clock::now();
    ok(uss_core_reader_open(argv[1], USS_OPEN_SEALED_ONLY, &r));
    const double opening = since(from) * 1000;
    const uint64_t open_bytes = bytes_read() - read_before;
    uss_file_info fi{};
    fi.struct_size = sizeof fi;
    ok(uss_core_reader_file_info(r, &fi));
    std::vector<int16_t> back(size_t(rate) * samples);
    from = Clock::now();
    for (int i = 0; i < seconds; ++i)
        for (uint32_t g = 0; g < channels; ++g) {
            uss_wave_request rq{};
            rq.struct_size = sizeof rq;
            rq.group = g, rq.frame_start = uint64_t(i) * rate, rq.frame_count = rate, rq.stream_count = 1, rq.sample_count = samples;
            ok(uss_core_reader_read_waves(r, &rq, back.data(), back.size() * 2, nullptr, 0));
            for (uint32_t k = 0; k < rate / step; ++k)
                if (!std::equal(wave.begin(), wave.end(), back.begin() + std::ptrdiff_t(size_t(k) * wave.size()))) return std::fputs("读回的内容不符\n", stderr), 1;
        }
    const double read = since(from);
    drop_cache(argv[1]);
    std::vector<double> single;
    for (int i = 0; i < 2000; ++i) {
        uss_wave_request rq{};
        rq.struct_size = sizeof rq;
        rq.frame_start = rng() % (uint64_t(seconds) * rate), rq.frame_count = 1, rq.stream_count = 1, rq.sample_count = samples;
        const auto begin = Clock::now();
        ok(uss_core_reader_read_waves(r, &rq, back.data(), samples * 2, nullptr, 0));
        single.push_back(since(begin) * 1000);
    }
    uss_core_reader_close(r);
    std::printf("%s，%s：原始 %.0f MB，文件 %.0f MB，压缩比 %.2f\n", codec.c_str(), paced ? "按真实节奏" : "全速", raw, double(fi.committed_file_size) / 1e6,
                raw * 1e6 / double(fi.committed_file_size));
    std::printf("写入 %.0f MB/s；追加 ms：中位 %.1f、p99 %.1f、最大 %.1f；刷新 ms：中位 %.1f、p99 %.1f、最大 %.1f；封存 %.1f ms\n", raw / wrote, at(appends, 0.5),
                at(appends, 0.99), at(appends, 1), at(flushes, 0.5), at(flushes, 0.99), at(flushes, 1), sealing);
    if (paced)
        std::printf("交付最多滞后 %.0f ms；边写边读核对到第 %llu 帧，每次 ms：中位 %.1f、最大 %.1f\n", late, static_cast<unsigned long long>(followed), at(refreshes, 0.5),
                    at(refreshes, 1));
    std::printf("常驻内存 MB：第一分钟末 %.0f、写完时 %.0f、全程最高 %.0f\n", early_rss, rss, status_mb("VmHWM:"));
    std::printf("打开 %.1f ms，读 %llu 字节；顺序读并比较 %.0f MB/s；冷缓存随机读一条 ms：中位 %.2f、p99 %.2f\n", opening, static_cast<unsigned long long>(open_bytes),
                raw / read, at(single, 0.5), at(single, 0.99));
}
