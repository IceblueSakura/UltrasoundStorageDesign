// 模糊测试：把任意内容当作 .uss 文件，用公开接口打开、读取、核验和补封存。
// 构建时摘要恒为 0，改写过的内容因此能越过摘要核对。除了不崩溃，还检查几条必须成立的关系，不成立就终止。
#include "uss_core.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

extern "C" size_t LLVMFuzzerMutate(uint8_t *data, size_t size, size_t max_size);

namespace {

constexpr uint64_t kReadCap = 4u << 20; // 单次读取的结果上限，免得时间都花在清零内存上

void must(bool ok, const char *what) {
    if (ok) return;
    std::fprintf(stderr, "不变量不成立：%s（%s）\n", what, uss_core_last_error());
    std::abort();
}

// 核验通过的文件，读取不应再报损坏；任何情况下都不应出现内部错误。
bool readable(uss_status s, bool verified, const char *what) {
    must(s != USS_ERR_INTERNAL, what);
    must(!verified || s == USS_OK || s == USS_ERR_OUT_OF_MEMORY, what);
    return s == USS_OK;
}

template <class T> T sized() {
    T t{};
    t.struct_size = sizeof t;
    return t;
}

void read_scan(uss_reader *r, uint32_t scan, bool verified) {
    auto info = sized<uss_scan_info>();
    if (!readable(uss_core_reader_scan_info(r, scan, &info), verified, "scan_info")) return;
    for (uint32_t kind : {USS_JSON_SCAN_PUBLIC, USS_JSON_SCAN_PATTERN}) {
        uint64_t len = 0;
        readable(uss_core_reader_json(r, kind, scan, nullptr, 0, &len), verified, "json");
    }
    for (uint32_t g = 0; g < std::min(info.group_count, 4u); ++g) {
        auto gi = sized<uss_group_info>();
        if (!readable(uss_core_reader_group_info(r, scan, g, &gi), verified, "group_info")) return;
        const uint64_t frame = uint64_t(gi.stream_count) * gi.sample_count * gi.element_size;
        if (!frame || frame > kReadCap) continue;
        const uint64_t n = std::min(info.frame_count, kReadCap / frame);
        for (uint64_t from : {uint64_t(0), info.frame_count - n}) {
            auto q = sized<uss_wave_request>();
            q.scan = scan, q.group = g, q.frame_start = from, q.frame_count = n, q.stream_count = gi.stream_count, q.sample_count = gi.sample_count;
            std::vector<uint8_t> data(size_t(n * frame), 0xA5);
            std::vector<uint32_t> valid(size_t(n * ((gi.stream_count + 31) / 32)));
            const bool ok = readable(uss_core_reader_read_waves(r, &q, data.data(), data.size(), valid.data(), valid.size() * 4), verified, "read_waves");
            must(ok || std::all_of(data.begin(), data.end(), [](uint8_t b) { return b == 0xA5; }), "失败的读取改动了目标");
            if (ok && n) { // 离散读取须与连续读取一致
                std::vector<uint64_t> at = {from + n - 1, from, from};
                std::vector<uint8_t> some(size_t(3 * frame));
                q.frame_indices = at.data(), q.frame_count = 3;
                readable(uss_core_reader_read_waves(r, &q, some.data(), some.size(), nullptr, 0), true, "read_waves 离散");
                for (size_t i = 0; i < 3; ++i) must(!std::memcmp(some.data() + i * frame, data.data() + (at[i] - from) * frame, size_t(frame)), "离散读取与连续读取不一致");
            }
        }
    }
    for (uint32_t c = 0; c < std::min(info.column_count, 16u); ++c) {
        auto ci = sized<uss_column_info>();
        if (!readable(uss_core_reader_column_info(r, scan, c, &ci), verified, "column_info")) return;
        const uint64_t frame = uint64_t(ci.slot_count) * ci.components * ci.element_size;
        if (!frame || frame > kReadCap) continue;
        const uint64_t n = std::min(info.frame_count, kReadCap / frame);
        std::vector<uint8_t> data(size_t(n * frame));
        std::vector<uint32_t> valid(size_t(n * ((ci.slot_count + 31) / 32)));
        readable(uss_core_reader_read_column(r, scan, c, info.frame_count - n, n, data.data(), data.size(), valid.data(), valid.size() * 4), verified, "read_column");
    }
    const int32_t lo[3] = {-3, 0, 0}, hi[3] = {40, 1, 1 << 20};
    uint64_t hits = 0;
    const uss_status s = uss_core_reader_query_cells(r, scan, lo, hi, nullptr, 0, &hits);
    if (s != USS_ERR_NOT_FOUND) readable(s, verified, "query_cells");
}

void read_raster(uss_reader *r, uint32_t raster, bool verified) {
    auto info = sized<uss_raster_info>();
    if (!readable(uss_core_reader_raster_info(r, raster, &info), verified, "raster_info")) return;
    for (uint32_t p = 0; p < std::min(info.plane_count, 8u); ++p) {
        auto pi = sized<uss_plane_info>();
        if (!readable(uss_core_reader_plane_info(r, raster, p, &pi), verified, "plane_info")) return;
        const uint32_t rows = std::min(info.height, 64u), cols = std::min(info.width, 64u);
        std::vector<uint8_t> data(size_t(rows) * cols * pi.components * pi.element_size);
        readable(uss_core_reader_read_plane(r, raster, p, info.height - rows, rows, info.width - cols, cols, data.data(), data.size()), verified, "read_plane");
    }
}

bool verify(const char *path, uint32_t intent, uint32_t flags) {
    auto o = sized<uss_verify_options>();
    o.intent = intent, o.flags = flags;
    uss_report *report = nullptr;
    const uss_status s = uss_core_verify_file(path, &o, &report);
    must(s != USS_ERR_INTERNAL, "verify");
    const bool passed = s == USS_OK && uss_core_report_passed(report);
    uss_core_report_free(report);
    return passed;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static const int fd = memfd_create("uss", MFD_CLOEXEC);
    static const std::string path = "/proc/self/fd/" + std::to_string(fd);
    if (ftruncate(fd, 0) || pwrite(fd, data, size, 0) != ssize_t(size)) std::abort();

    const bool verified = verify(path.c_str(), USS_OPEN_RECOVER_READONLY, 0);
    must(!verified || verify(path.c_str(), USS_OPEN_RECOVER_READONLY, USS_VERIFY_STRUCTURE_ONLY), "完整核验通过而结构核验不通过");
    uss_reader *r = nullptr;
    const uss_status opened = uss_core_reader_open(path.c_str(), USS_OPEN_RECOVER_READONLY, &r);
    must(opened != USS_ERR_INTERNAL && (!verified || opened == USS_OK), "open");
    if (opened == USS_OK) {
        auto f = sized<uss_file_info>();
        readable(uss_core_reader_file_info(r, &f), true, "file_info");
        uint64_t len = 0;
        readable(uss_core_reader_json(r, USS_JSON_CONTAINER_META, 0, nullptr, 0, &len), verified, "container_meta");
        for (uint32_t i = 0; i < std::min(f.region_count, 4u); ++i) readable(uss_core_reader_json(r, USS_JSON_REGION, i, nullptr, 0, &len), verified, "region");
        for (uint32_t i = 0; i < std::min(f.scan_group_count, 4u); ++i) readable(uss_core_reader_json(r, USS_JSON_SCAN_GROUP, i, nullptr, 0, &len), verified, "scan_group");
        for (uint32_t i = 0; i < std::min(f.scan_count, 4u); ++i) read_scan(r, i, verified);
        for (uint32_t i = 0; i < std::min(f.raster_count, 4u); ++i) read_raster(r, i, verified);
        uint32_t index = 0;
        const uss_status s = uss_core_reader_find_raster(r, "none", &index);
        if (s != USS_ERR_NOT_FOUND) readable(s, verified, "find_raster");
        uss_core_reader_close(r);
    }
    // 补封存成功之后，结构须完好；原本核验通过的，封存后仍须通过。
    const uss_status repaired = uss_core_repair_seal(path.c_str(), -7);
    must(repaired != USS_ERR_INTERNAL, "repair_seal");
    if (repaired == USS_OK) {
        must(verify(path.c_str(), USS_OPEN_SEALED_ONLY, USS_VERIFY_STRUCTURE_ONLY) || !verified, "补封存后结构不成立");
        must(!verified || verify(path.c_str(), USS_OPEN_SEALED_ONLY, 0), "补封存后核验不通过");
    }
    return 0;
}

// 环境变量 USS_FUZZ_SEEDS 指定目录里的初始样本。
static const std::vector<std::string> &seeds() {
    static const std::vector<std::string> all = [] {
        std::vector<std::string> v;
        if (const char *dir = std::getenv("USS_FUZZ_SEEDS"))
            for (const auto &e : std::filesystem::directory_iterator(dir)) {
                std::ifstream f(e.path(), std::ios::binary);
                v.emplace_back(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
            }
        return v;
    }();
    return all;
}

// 格式里的数互相约束，单改一处多半立刻被查出来。因此除了逐字节改写，还常把几个数按同样的方式一起改：
// 要么是文件里其他等值的数，要么是同一条记录里邻近的数。改哪里也有讲究：多半选在某条记录的定长字段里。
extern "C" size_t LLVMFuzzerCustomMutator(uint8_t *data, size_t size, size_t max_size, unsigned int seed) {
    std::minstd_rand random(seed);
    auto below = [&](size_t n) { return size_t(random()) % n; };
    // 语料里多数文件已经在某处出错，读不到更深的地方；三分之一的时候改从完好的初始样本出发。
    if (const auto &s = seeds(); !s.empty() && below(3) == 0)
        if (const std::string &from = s[below(s.size())]; from.size() <= max_size) std::memcpy(data, from.data(), size = from.size());
    if (size < 16384 || below(4) == 0) return LLVMFuzzerMutate(data, size, max_size);
    auto get = [&](size_t at, size_t width) { uint64_t v = 0; std::memcpy(&v, data + at, width); return v; };

    // 记录的定长字段：跳过派生图的 JSON，波形与列的数据不算在内。
    std::vector<std::pair<size_t, size_t>> fields; // 起点与长度
    for (size_t at = 8192; at + 64 <= size; at += 8) {
        if (std::memcmp(data + at, "USSR", 4)) continue;
        const uint64_t type = get(at + 4, 2), left = size - at - 32;
        uint64_t from = 0, len = 4064;
        if (type == 0x30) len = 32 + 40 * std::min<uint64_t>(get(at + 52, 4), 100);
        else if (type == 0x31) len = 32 + 48 * std::min<uint64_t>(get(at + 36, 2), 80);
        else if (type == 0x40) from = (16 + get(at + 32, 4) + 7) / 8 * 8, len = 32 * std::min<uint64_t>(get(at + 40, 8), 200);
        else if (type == 0x50) len = 96;
        else if (type == 0x20) len = 32;
        else if (type != 0x51) continue;
        if (from < left && len) fields.emplace_back(at + 32 + size_t(from), size_t(std::min(len, left - from)));
    }
    auto pick = [&](size_t width) {
        size_t from = below(size - 64), to = size - 64;
        if (!fields.empty() && below(5)) {
            const auto [start, len] = fields[below(fields.size())];
            from = start + below(len), to = std::min(to, start + len);
        } else if (below(8) == 0) {
            from = 4096 * below(2) + below(160); // 头部槽
        }
        // 大片内容是对齐用的 0，向后找第一处非零内容。
        for (size_t at = from / width * width; at + width <= to; at += width)
            if (get(at, width)) return at;
        return from / width * width;
    };
    if (below(4) == 0) {
        LLVMFuzzerMutate(data + std::min(pick(8), size - 32), 32, 32); // 长度不变，尾部可能被补 0
        return size;
    }
    const size_t width = size_t(2) << below(3), at = pick(width), how = below(8);
    const uint64_t old = get(at, width), step = 1 + below(16), other = get(pick(width), width);
    auto change = [&](size_t p) {
        const uint64_t v = get(p, width);
        const uint64_t w = how == 0 ? v + 1 : how == 1 ? v - 1 : how == 2 ? v * 2 : how == 3 ? v / 2 : how == 4 ? v + step : how == 5 ? v - step : how == 6 ? other : v << 16 | v >> 16;
        std::memcpy(data + p, &w, width);
    };
    switch (below(4)) {
    case 0: break;
    case 1: // 等值的数，全部或随机三分之一
        for (size_t p = 0, all = below(2); p + width <= size; p += width)
            if (p != at && old && get(p, width) == old && (all || below(3) == 0)) change(p);
        break;
    case 2: // 紧邻的一个
        if (const size_t p = at >= width && below(2) ? at - width : at + width; p + width <= size) change(p);
        break;
    default: // 附近的几个
        for (size_t n = 1 + below(3); n; --n)
            if (const size_t p = (at / 64 * 64 + below(128)) / width * width; p != at && p + width <= size) change(p);
    }
    change(at);
    return size;
}
