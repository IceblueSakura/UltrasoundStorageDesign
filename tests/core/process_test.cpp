// 跨进程测试，只使用公开的 C 接口：随机强制结束写进程后恢复；另一进程边写边读。
#include "uss_core.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <csignal>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace {

constexpr uint32_t kStreams = 3, kSamples = 400, kScans = 3, kScanFrames = 600;

#define REQUIRE(cond) \
    do { \
        if (!(cond)) { \
            std::fprintf(stderr, "%s:%d 不成立：%s（%s）\n", __FILE__, __LINE__, #cond, uss_core_last_error()); \
            std::exit(1); \
        } \
    } while (0)
#define OK(expr) REQUIRE((expr) == USS_OK)

// ---------------------------------------------------------------- 子进程

class Child {
public:
    explicit Child(const std::vector<std::string> &args) {
#if defined(_WIN32)
        std::wstring line;
        for (auto &a : args) line += (line.empty() ? L"\"" : L" \"") + std::filesystem::path(a).wstring() + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof si;
        REQUIRE(CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &info_));
#else
        std::vector<char *> argv;
        for (auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
        argv.push_back(nullptr);
        pid_ = ::fork();
        REQUIRE(pid_ >= 0);
        if (pid_ == 0) {
            ::execv(argv[0], argv.data());
            ::_exit(127);
        }
#endif
    }
    Child(const Child &) = delete;
#if defined(_WIN32)
    void kill() { TerminateProcess(info_.hProcess, 9); }
    int wait() {
        DWORD code = 1;
        WaitForSingleObject(info_.hProcess, INFINITE);
        GetExitCodeProcess(info_.hProcess, &code);
        CloseHandle(info_.hProcess);
        CloseHandle(info_.hThread);
        return int(code);
    }

private:
    PROCESS_INFORMATION info_{};
#else
    void kill() { ::kill(pid_, SIGKILL); }
    int wait() {
        int status = 0;
        REQUIRE(::waitpid(pid_, &status, 0) == pid_);
        return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }

private:
    pid_t pid_ = -1;
#endif
};

// ---------------------------------------------------------------- 由帧号决定的数据

struct Frames {
    std::vector<int16_t> waves;
    std::vector<uint32_t> valid;
    std::vector<uint8_t> quality;

    Frames(uint32_t scan, uint64_t from, uint64_t count) : waves(count * kStreams * kSamples), valid(count), quality(count * kStreams) {
        for (uint64_t i = 0; i < count; ++i) {
            const uint64_t f = from + i;
            for (uint32_t q = 0; q < kStreams; ++q) {
                quality[i * kStreams + q] = uint8_t((f + q) % 4);
                if ((f * 7 + q) % 11 == 0) continue; // 这一路缺失
                valid[i] |= 1u << q;
                int16_t *w = &waves[(i * kStreams + q) * kSamples];
                for (uint32_t s = 0; s < kSamples; ++s) w[s] = int16_t((f * 131 + q * 1009 + scan * 77 + uint64_t(s) * s % 911) % 4001) - 2000;
            }
        }
    }
};

std::string definition(uint32_t scan) {
    std::string streams;
    for (uint32_t q = 0; q < kStreams; ++q) streams += (q ? ",{\"id\":\"W" : "{\"id\":\"W") + std::to_string(q) + "\",\"event\":0}";
    return "{\"scan_id\":\"S" + std::to_string(scan) +
           "\",\"pattern\":{\"id\":\"uss.single-element\",\"version\":\"1.0\"},\"retention\":\"full_wave\",\"events\":[{\"id\":\"E0\"}],"
           "\"groups\":[{\"name\":\"W\",\"signal\":{\"dtype\":\"i16\",\"sample_count\":" + std::to_string(kSamples) +
           ",\"sample_interval_ns\":10,\"start_delay_ns\":0,\"time_zero_ref\":\"trigger\",\"signal_representation\":\"raw_rf\","
           "\"adc_effective_bits\":14,\"adc_bit_alignment\":\"lsb\",\"adc_signed\":true,\"amplitude_scale_mode\":\"linear\","
           "\"raw_zero_offset\":0,\"amplitude_scale\":1,\"amplitude_unit\":\"raw_counts\"},\"streams\":[" + streams + "]}],"
           "\"columns\":[{\"name\":\"q\",\"role\":\"quality\",\"dtype\":\"u8\",\"components\":1,\"scope\":\"stream\",\"nullable\":false}]}";
}
std::string pattern() {
    std::string rx;
    for (uint32_t q = 0; q < kStreams; ++q) rx += (q ? ",{\"rx_probe_id\":\"P\",\"rx_channel_id\":" : "{\"rx_probe_id\":\"P\",\"rx_channel_id\":") + std::to_string(q) + "}";
    return "{\"probes\":[{\"probe_id\":\"P\"}],\"events\":[{\"tx_probe_id\":\"P\",\"tx_channel_id\":0}],\"streams\":[[" + rx + "]]}";
}

// 读出 [from, to) 并与期望逐字节比较。
void check_frames(uss_reader *r, uint32_t scan, uint64_t from, uint64_t to) {
    if (from == to) return;
    const uint64_t n = to - from;
    const Frames expected(scan, from, n);
    std::vector<int16_t> waves(expected.waves.size());
    std::vector<uint32_t> valid(n);
    std::vector<uint8_t> quality(n * kStreams);
    uss_wave_request q{};
    q.struct_size = sizeof q;
    q.scan = scan, q.frame_start = from, q.frame_count = n, q.stream_count = kStreams, q.sample_count = kSamples;
    OK(uss_core_reader_read_waves(r, &q, waves.data(), waves.size() * 2, valid.data(), valid.size() * 4));
    OK(uss_core_reader_read_column(r, scan, 0, from, n, quality.data(), quality.size(), nullptr, 0));
    REQUIRE(waves == expected.waves);
    REQUIRE(valid == expected.valid);
    REQUIRE(quality == expected.quality);
}
uss_file_info file_info(uss_reader *r) {
    uss_file_info i{};
    i.struct_size = sizeof i;
    OK(uss_core_reader_file_info(r, &i));
    return i;
}
uint64_t frame_count(uss_reader *r, uint32_t scan) {
    uss_scan_info i{};
    i.struct_size = sizeof i;
    OK(uss_core_reader_scan_info(r, scan, &i));
    return i.frame_count;
}

// ---------------------------------------------------------------- 各角色

// 每次确认落盘后，把“Scan 序号 帧数”追加到旁边的日志；强制结束进程不会丢失已写入系统缓存的日志。
int write_file(const std::string &path, uint32_t seed, int pause_ms) {
    std::mt19937 rng(seed);
    std::ofstream log(path + ".log", std::ios::binary);
    uss_writer *w = nullptr;
    OK(uss_core_writer_create(path.c_str(), nullptr, &w));
    log << "created\n" << std::flush;
    for (uint32_t scan = 0; scan < kScans; ++scan) {
        const std::string pub = definition(scan), pat = pattern();
        uss_scan_options so{};
        so.struct_size = sizeof so;
        so.public_json = pub.data(), so.public_len = pub.size(), so.pattern_json = pat.data(), so.pattern_len = pat.size();
        so.compression = scan % 2 ? USS_COMPRESS_ZSTD : USS_COMPRESS_LZ4;
        so.shard_bytes = 64 << 10, so.subchunk_bytes = 8 << 10, so.zone_frames = 37;
        OK(uss_core_writer_begin_scan(w, &so, nullptr));
        for (uint64_t at = 0; at < kScanFrames;) {
            const uint64_t n = std::min<uint64_t>(1 + rng() % 40, kScanFrames - at);
            const Frames f(scan, at, n);
            const uss_input g{f.waves.data(), f.waves.size() * 2, f.valid.data(), f.valid.size() * 4}, c{f.quality.data(), f.quality.size(), nullptr, 0};
            const uss_batch b{sizeof b, 1, 1, 0, n, &g, &c};
            OK(uss_core_writer_append(w, &b));
            at += n;
            if (rng() % 3 && at < kScanFrames) continue;
            if (at == kScanFrames) OK(uss_core_writer_complete_scan(w, USS_END_NORMAL, 0));
            else OK(uss_core_writer_flush(w));
            uss_writer_progress p{};
            p.struct_size = sizeof p;
            OK(uss_core_writer_progress(w, &p));
            REQUIRE(p.committed_frames == at);
            log << scan << ' ' << at << '\n' << std::flush;
            if (pause_ms) std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms));
        }
    }
    OK(uss_core_writer_seal(w));
    log << "sealed\n" << std::flush;
    OK(uss_core_writer_close(w));
    return 0;
}

// 跟随正在写入的文件直到封存。每次刷新后只核对新增的帧，最后再全部核对一遍。
int follow_file(const std::string &path) {
    uss_reader *r = nullptr;
    for (int i = 0; uss_core_reader_open(path.c_str(), USS_OPEN_LIVE_READ, &r) != USS_OK; ++i) {
        REQUIRE(i < 5000);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    uint64_t seen[kScans] = {}, last_seq = 0;
    int views = 0;
    for (uint32_t lifecycle = 0; lifecycle == 0;) {
        OK(uss_core_reader_refresh(r, nullptr));
        const uss_file_info info = file_info(r);
        REQUIRE(info.commit_seq >= last_seq);
        views += info.commit_seq != last_seq;
        last_seq = info.commit_seq;
        lifecycle = info.lifecycle;
        for (uint32_t s = 0; s < info.scan_count; ++s) {
            const uint64_t n = frame_count(r, s);
            REQUIRE(n >= seen[s]);
            check_frames(r, s, seen[s], n);
            seen[s] = n;
        }
    }
    for (uint32_t s = 0; s < kScans; ++s) {
        REQUIRE(seen[s] == kScanFrames);
        check_frames(r, s, 0, kScanFrames);
    }
    uss_core_reader_close(r);
    REQUIRE(views > 5); // 确实是在写入过程中跟随的
    return 0;
}

std::string read_all(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

// 反复启动写进程并在随机时刻强制结束，核对已确认的帧全部可读、原件不变、补封存后可正常打开。
int kill_rounds(const std::string &self, const std::string &path, int rounds, uint32_t seed) {
    std::mt19937 rng(seed);
    int interrupted = 0;
    // 进程启动与写入的快慢因机器和负载而异，所以按进度而不是按时间选择结束的时刻：先完整写一次，数出日志有多少行。
    auto lines = [&](bool &sealed) {
        const std::string log = read_all(path + ".log");
        sealed = log.find("sealed") != std::string::npos;
        return size_t(std::count(log.begin(), log.end(), '\n'));
    };
    bool complete = false;
    std::filesystem::remove(path);
    std::filesystem::remove(path + ".log");
    REQUIRE(Child({self, "write", path, "1", "0"}).wait() == 0);
    const size_t total_lines = lines(complete);
    REQUIRE(complete);
    for (int round = 0; round < rounds; ++round) {
        std::filesystem::remove(path);
        std::filesystem::remove(path + ".log");
        Child child({self, "write", path, std::to_string(rng()), "0"});
        const size_t target = rng() % total_lines; // 0 行时还在启动或新建
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        for (bool ended = false; lines(ended) < target && !ended;) {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        std::this_thread::sleep_for(std::chrono::microseconds(rng() % 2000));
        child.kill();
        child.wait();

        uint64_t confirmed[kScans] = {};
        bool created = false, sealed = false;
        std::ifstream log(path + ".log");
        for (std::string line; std::getline(log, line);) {
            unsigned scan = 0;
            unsigned long long frames = 0;
            if (line == "created") created = true;
            else if (line == "sealed") sealed = true;
            else if (std::sscanf(line.c_str(), "%u %llu", &scan, &frames) == 2) confirmed[scan] = frames;
        }
        uss_reader *r = nullptr;
        const uss_status opened = uss_core_reader_open(path.c_str(), USS_OPEN_RECOVER_READONLY, &r);
        if (!created && opened != USS_OK) continue; // 新建尚未返回，没有任何承诺
        REQUIRE(opened == USS_OK);
        const std::string before = read_all(path);
        const uss_file_info info = file_info(r);
        uint64_t total = 0;
        for (uint32_t s = 0; s < kScans; ++s) {
            const uint64_t n = s < info.scan_count ? frame_count(r, s) : 0;
            REQUIRE(n >= confirmed[s]);
            check_frames(r, s, 0, n);
            total += n;
        }
        uss_core_reader_close(r);
        uss_report *report = nullptr;
        uss_verify_options options{};
        options.struct_size = sizeof options;
        options.intent = USS_OPEN_RECOVER_READONLY;
        OK(uss_core_verify_file(path.c_str(), &options, &report));
        REQUIRE(uss_core_report_passed(report));
        uss_core_report_free(report);
        REQUIRE(read_all(path) == before);
        if (info.lifecycle != 0) continue;
        REQUIRE(!sealed);
        ++interrupted;
        REQUIRE(uss_core_reader_open(path.c_str(), USS_OPEN_SEALED_ONLY, &r) == USS_ERR_NOT_SEALED);
        if (!total) {
            REQUIRE(uss_core_repair_seal(path.c_str(), 7) == USS_ERR_INVALID_STATE);
            continue;
        }
        OK(uss_core_repair_seal(path.c_str(), 7));
        OK(uss_core_reader_open(path.c_str(), USS_OPEN_SEALED_ONLY, &r));
        REQUIRE(file_info(r).lifecycle == 2 && file_info(r).failure_code == 7);
        for (uint32_t s = 0; s < info.scan_count; ++s) check_frames(r, s, 0, frame_count(r, s));
        uss_core_reader_close(r);
    }
    std::printf("%d 轮，其中 %d 轮在写入中途结束\n", rounds, interrupted);
    REQUIRE(interrupted >= rounds / 2); // 时机过早或过晚都说明测试没有起作用
    std::filesystem::remove(path);
    std::filesystem::remove(path + ".log");
    return 0;
}

int live(const std::string &self, const std::string &path) {
    std::filesystem::remove(path);
    Child writer({self, "write", path, "5", "8"}), a({self, "follow", path}), b({self, "follow", path});
    follow_file(path); // 本进程同时跟随
    const int codes[] = {writer.wait(), a.wait(), b.wait()};
    REQUIRE(codes[0] == 0 && codes[1] == 0 && codes[2] == 0);
    // 写者锁跨进程有效：文件存在时拒绝新建。
    uss_writer *w = nullptr;
    REQUIRE(uss_core_writer_create(path.c_str(), nullptr, &w) == USS_ERR_ALREADY_EXISTS);
    std::filesystem::remove(path);
    std::filesystem::remove(path + ".log");
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    const std::string self = argv[0], role = argc > 2 ? argv[1] : "", path = argc > 2 ? argv[2] : "";
    if (role == "write" && argc == 5) return write_file(path, uint32_t(std::stoul(argv[3])), std::atoi(argv[4]));
    if (role == "follow" && argc == 3) return follow_file(path);
    if (role == "live" && argc == 3) return live(self, path);
    if (role == "kill" && argc == 5) return kill_rounds(self, path, std::atoi(argv[3]), uint32_t(std::stoul(argv[4])));
    std::fprintf(stderr, "用法：uss_process_test live <文件> | kill <文件> <轮数> <种子>\n");
    return 2;
}
