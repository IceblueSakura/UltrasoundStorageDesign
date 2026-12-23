// uss-cli：查看、核验与补封存。只使用公开的 C 接口。
#include "uss_core.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <io.h>
#  include <shellapi.h>
#else
#  include <unistd.h>
#endif

namespace {

constexpr int kExitFailed = 1; // 核验没有通过
constexpr int kExitError = 2;  // 用法、打开或读写错误

struct CloseReader { void operator()(uss_reader *r) const { uss_core_reader_close(r); } };
struct FreeReport { void operator()(uss_report *r) const { uss_core_report_free(r); } };

int usage() {
    std::fputs("用法：\n"
               "  uss-cli inspect <文件>                       查看头部、Scan、流组、列和派生图\n"
               "  uss-cli verify  <文件> [--structure-only]    核验已封存文件，输出 JSON 报告\n"
               "  uss-cli recover <文件> [--structure-only]    只读诊断未封存文件，输出 JSON 报告\n"
               "  uss-cli recover <文件> --repair-seal <错误码> 为没有写者的未封存文件补封存（会修改头部）\n"
               "  uss-cli --version                            显示库的版本\n"
               "退出码：0 通过，1 核验未通过，2 用法或读写错误\n",
               stderr);
    return kExitError;
}

int error(const char *what, uss_status s) {
    std::fprintf(stderr, "%s：%s（%s）\n", what, uss_core_last_error(), uss_core_error_name(s));
    return kExitError;
}

std::string uuid_text(const uint8_t (&u)[16]) {
    std::string s;
    char b[3];
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) s += '-';
        std::snprintf(b, sizeof b, "%02x", u[i]);
        s += b;
    }
    return s;
}

int inspect(const char *path) {
    uss_reader *raw = nullptr;
    if (uss_status s = uss_core_reader_open(path, USS_OPEN_RECOVER_READONLY, &raw)) return error("无法打开文件", s);
    std::unique_ptr<uss_reader, CloseReader> r(raw);
    uss_file_info f{};
    f.struct_size = sizeof f;
    if (uss_status s = uss_core_reader_file_info(raw, &f)) return error("无法读取文件信息", s);
    static const char *lifecycle[] = {"未封存", "已封存", "带失败标记封存"};
    static const char *state[] = {"采集中", "已完成", "已取消"};
    static const char *pattern[] = {"（不认识的采集类型，未做专属校验）", "", "（专属定义不成立）"};
    static const char *dtype[] = {"?", "i8", "u8", "i16", "u16", "i32", "u32", "i64", "u64", "f32", "f64"};
    static const char *scope[] = {"每帧", "每次发射", "每路"};
    const bool sidecar = f.file_role == 2;
    std::printf("文件标识  %s\n格式      %u.%u，由 %s 写入\n类型      %s\n", uuid_text(f.file_uuid).c_str(), f.format_major, f.format_minor, f.writer_version,
                sidecar ? "旁路（派生图）" : "采集主文件");
    if (sidecar) std::printf("主文件    %s%s\n", uuid_text(f.source_file_uuid).c_str(), f.binds_source_content ? "" : "（只按标识配对，没有绑定内容）");
    std::printf("状态      %s", lifecycle[f.lifecycle]);
    if (f.lifecycle == 2) std::printf("，错误码 %d", f.failure_code);
    std::printf("\n提交序号  %llu\n已提交    %llu 字节\n内容指纹  %016llx\n", static_cast<unsigned long long>(f.commit_seq),
                static_cast<unsigned long long>(f.committed_file_size), static_cast<unsigned long long>(f.root_xxh3));
    if (sidecar) std::printf("派生图    %u\n", f.raster_count);
    else std::printf("Scan      %u（完成 %u）\n区域      %u\n拼接组    %u\n", f.scan_count, f.completed_scan_count, f.region_count, f.scan_group_count);
    for (uint32_t i = 0; i < f.scan_count; ++i) {
        uss_scan_info c{};
        c.struct_size = sizeof c;
        if (uss_status s = uss_core_reader_scan_info(raw, i, &c)) return error("无法读取 Scan", s);
        std::printf("\nScan %u：%s，%llu 帧，每帧 %u 次发射、%u 路%s\n", i, state[c.storage_state], static_cast<unsigned long long>(c.frame_count),
                    c.event_count, c.stream_count, pattern[c.pattern_check]);
        for (uint32_t g = 0; g < c.group_count; ++g) {
            uss_group_info gi{};
            gi.struct_size = sizeof gi;
            if (uss_status s = uss_core_reader_group_info(raw, i, g, &gi)) return error("无法读取流组", s);
            std::printf("  流组 %u：%u 路 × %u 点，%s\n", g, gi.stream_count, gi.sample_count, dtype[gi.dtype]);
        }
        for (uint32_t k = 0; k < c.column_count; ++k) {
            uss_column_info ci{};
            ci.struct_size = sizeof ci;
            if (uss_status s = uss_core_reader_column_info(raw, i, k, &ci)) return error("无法读取列", s);
            std::printf("  列 %u：%s，%s，%s×%u，%s%s\n", k, ci.name, ci.role, dtype[ci.dtype], ci.components, scope[ci.scope], ci.nullable ? "，可空" : "");
        }
    }
    for (uint32_t i = 0; i < f.raster_count; ++i) {
        uss_raster_info m{};
        m.struct_size = sizeof m;
        if (uss_status s = uss_core_reader_raster_info(raw, i, &m)) return error("无法读取派生图", s);
        std::printf("\n派生图 %u：%u 行 × %u 列\n", i, m.height, m.width);
        for (uint32_t k = 0; k < m.plane_count; ++k) {
            uss_plane_info p{};
            p.struct_size = sizeof p;
            if (uss_status s = uss_core_reader_plane_info(raw, i, k, &p)) return error("无法读取平面", s);
            std::printf("  平面 %u：%s，%s，%s×%u\n", k, p.name, p.role, dtype[p.dtype], p.components);
        }
    }
    return 0;
}

// 只在终端上显示进度，重定向时不输出。
bool on_terminal() {
#if defined(_WIN32)
    return _isatty(_fileno(stderr)) != 0;
#else
    return isatty(STDERR_FILENO) != 0;
#endif
}
int32_t show_progress(void *, uint64_t done, uint64_t total) {
    constexpr double gb = 1e9;
    if (done < total) std::fprintf(stderr, "\r已核对 %.1f / %.1f GB", double(done) / gb, double(total) / gb);
    else std::fputs("\r                                        \r", stderr);
    return 0;
}

int verify(const char *path, uint32_t intent, uint32_t flags) {
    uss_verify_options o{};
    o.struct_size = sizeof o;
    o.intent = intent;
    o.flags = flags;
    if (on_terminal()) o.progress = show_progress;
    uss_report *raw = nullptr;
    if (uss_status s = uss_core_verify_file(path, &o, &raw)) return error("无法核验", s);
    std::unique_ptr<uss_report, FreeReport> r(raw);
    std::puts(uss_core_report_json(raw));
    return uss_core_report_passed(raw) ? 0 : kExitFailed;
}

// Windows 控制台按代码页解释输出。运行期间改用 UTF-8，退出时还原，不影响用户的控制台。
struct Utf8Console {
#if defined(_WIN32)
    UINT before = GetConsoleOutputCP();
    Utf8Console() { SetConsoleOutputCP(CP_UTF8); }
    ~Utf8Console() {
        std::fflush(stdout);
        std::fflush(stderr);
        if (before) SetConsoleOutputCP(before);
    }
    Utf8Console(const Utf8Console &) = delete;
#endif
};

// 命令行参数，一律为 UTF-8。Windows 的 argv 按系统代码页转换，会丢掉中文路径，因此改从宽字符命令行取得。
std::vector<std::string> arguments([[maybe_unused]] int argc, [[maybe_unused]] char **argv) {
#if defined(_WIN32)
    std::vector<std::string> out;
    int n = 0;
    LPWSTR *wide = CommandLineToArgvW(GetCommandLineW(), &n);
    for (int i = 0; wide && i < n; ++i) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(size > 0 ? std::size_t(size) : 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, s.data(), size, nullptr, nullptr);
        s.pop_back(); // 末尾的 0
        out.push_back(std::move(s));
    }
    LocalFree(wide);
    return out;
#else
    return {argv, argv + argc};
#endif
}

} // namespace

int main(int argc, char **argv) {
    [[maybe_unused]] const Utf8Console console;
    const std::vector<std::string> args = arguments(argc, argv);
    if (args.size() == 2 && args[1] == "--version") return std::printf("uss %s\n", uss_core_version()), 0;
    if (args.size() < 3) return usage();
    const std::string &command = args[1];
    const char *path = args[2].c_str();
    const std::vector<std::string> rest(args.begin() + 3, args.end());
    if (command == "inspect" && rest.empty()) return inspect(path);
    const bool structure = rest.size() == 1 && rest[0] == "--structure-only";
    if (command == "verify" && (rest.empty() || structure)) return verify(path, USS_OPEN_SEALED_ONLY, structure ? USS_VERIFY_STRUCTURE_ONLY : 0);
    if (command == "recover" && (rest.empty() || structure)) return verify(path, USS_OPEN_RECOVER_READONLY, structure ? USS_VERIFY_STRUCTURE_ONLY : 0);
    if (command == "recover" && rest.size() == 2 && rest[0] == "--repair-seal") {
        char *end = nullptr;
        const long code = std::strtol(rest[1].c_str(), &end, 10);
        if (rest[1].empty() || *end || code < INT32_MIN || code > INT32_MAX) return usage();
        if (uss_status s = uss_core_repair_seal(path, int32_t(code))) return error("无法补封存", s);
        std::puts("已封存，头部已落盘。");
        return 0;
    }
    return usage();
}
