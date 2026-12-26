#include "os_io.hpp"

#include <algorithm>
#include <cerrno>
#include <utility>

#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace uss {

#ifdef USS_TESTING
std::function<void(IoOp, u64, ByteView)> test_io_hook;
std::function<void(u64, u64)> test_read_hook;
#  define USS_IO_HOOK(op, off, data) \
      do { if (test_io_hook) test_io_hook(op, off, data); } while (0)
#  define USS_READ_HOOK(off, len) \
      do { if (test_read_hook) test_read_hook(off, len); } while (0)
#else
#  define USS_IO_HOOK(op, off, data) ((void)0)
#  define USS_READ_HOOK(off, len) ((void)0)
#endif

namespace {
constexpr u64 kLockOffset = 0x7FFFFFFFFFFFFFFEull;
constexpr u64 kMaxChunk = 1ull << 30;

#if defined(_WIN32)
[[noreturn]] void fail_os(const char *what, DWORD code) {
    uss_status s = USS_ERR_IO;
    if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) s = USS_ERR_ALREADY_EXISTS;
    else if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) s = USS_ERR_FILE_NOT_FOUND;
    else if (code == ERROR_DISK_FULL || code == ERROR_HANDLE_DISK_FULL || code == ERROR_DISK_QUOTA_EXCEEDED) s = USS_ERR_NO_SPACE;
    fail(s, std::string(what) + "失败，系统错误码 " + std::to_string(code));
}
HANDLE native(std::intptr_t h) { return reinterpret_cast<HANDLE>(h); }
std::wstring native_path(const std::string &path) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), int(path.size()), nullptr, 0);
    if (n <= 0) fail(USS_ERR_INVALID_ARGUMENT, "路径不是合法的 UTF-8");
    std::wstring w(std::size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.data(), int(path.size()), w.data(), n);
    // 普通写法最长 260 个字符；更长的路径要写成 \\?\ 开头的完整路径。系统不再解释这种路径，所以先展开。
    const DWORD size = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
    if (size < MAX_PATH || w.starts_with(L"\\\\?\\")) return w;
    std::wstring full(size, L'\0');
    const DWORD used = GetFullPathNameW(w.c_str(), size, full.data(), nullptr);
    if (used == 0 || used >= size) return w;
    full.resize(used);
    if (full.starts_with(L"\\\\.\\")) return full;
    return full.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + full.substr(2) : L"\\\\?\\" + full;
}
#else
[[noreturn]] void fail_os(const char *what, int code) {
    uss_status s = USS_ERR_IO;
    if (code == EEXIST) s = USS_ERR_ALREADY_EXISTS;
    else if (code == ENOENT) s = USS_ERR_FILE_NOT_FOUND;
    else if (code == ENOSPC || code == EDQUOT) s = USS_ERR_NO_SPACE;
    fail(s, std::string(what) + "失败：" + std::strerror(code));
}
#endif
} // namespace

File::File(File &&o) noexcept : handle_(std::exchange(o.handle_, -1)) {}
File &File::operator=(File &&o) noexcept {
    std::swap(handle_, o.handle_);
    return *this;
}

#if defined(_WIN32)

File::File(const std::string &path, Mode mode) {
    DWORD access = mode == Mode::Read ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE;
    DWORD create = mode == Mode::CreateNew ? CREATE_NEW : OPEN_EXISTING;
    HANDLE h = CreateFileW(native_path(path).c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, create,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) fail_os("打开文件", GetLastError());
    handle_ = reinterpret_cast<std::intptr_t>(h);
}
File::~File() {
    if (handle_ != -1) CloseHandle(native(handle_));
}
u64 File::size() const {
    LARGE_INTEGER v;
    if (!GetFileSizeEx(native(handle_), &v)) fail_os("读取文件长度", GetLastError());
    return u64(v.QuadPart);
}
namespace {
// 句柄以 OVERLAPPED 打开；每次调用使用独立事件，等到本次完成才返回。返回系统错误码，0 为成功。
template <class Issue> DWORD wait_io(HANDLE h, u64 offset, DWORD &done, Issue issue) {
    struct Event {
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~Event() { if (h) CloseHandle(h); }
    } ev;
    if (!ev.h) return GetLastError();
    OVERLAPPED ov{};
    ov.Offset = DWORD(offset);
    ov.OffsetHigh = DWORD(offset >> 32);
    ov.hEvent = ev.h;
    if (!issue(&ov) && GetLastError() != ERROR_IO_PENDING) return GetLastError();
    return GetOverlappedResult(h, &ov, &done, TRUE) ? ERROR_SUCCESS : GetLastError();
}
} // namespace
void File::read_exact(u64 offset, void *dst, u64 len) const {
    USS_READ_HOOK(offset, len);
    auto *p = static_cast<u8 *>(dst);
    while (len) {
        DWORD want = DWORD(std::min(len, kMaxChunk));
        DWORD got = 0;
        const DWORD code = wait_io(native(handle_), offset, got, [&](OVERLAPPED *ov) { return ReadFile(native(handle_), p, want, nullptr, ov); });
        if (code != ERROR_SUCCESS && code != ERROR_HANDLE_EOF) fail_os("读取文件", code);
        if (got == 0) fail(USS_ERR_IO, "读取到文件末尾之外");
        p += got, offset += got, len -= got;
    }
}
void File::write_all(u64 offset, const void *src, u64 len) {
    USS_IO_HOOK(IoOp::Write, offset, (ByteView{static_cast<const u8 *>(src), std::size_t(len)}));
    auto *p = static_cast<const u8 *>(src);
    while (len) {
        DWORD want = DWORD(std::min(len, kMaxChunk));
        DWORD put = 0;
        const DWORD code = wait_io(native(handle_), offset, put, [&](OVERLAPPED *ov) { return WriteFile(native(handle_), p, want, nullptr, ov); });
        if (code != ERROR_SUCCESS) fail_os("写入文件", code);
        if (put == 0) fail(USS_ERR_IO, "写入没有进展");
        p += put, offset += put, len -= put;
    }
}
void File::sync() {
    USS_IO_HOOK(IoOp::Sync, 0, ByteView{});
    if (!FlushFileBuffers(native(handle_))) fail_os("同步文件", GetLastError());
}
void File::close() {
    if (handle_ == -1) return;
    const std::intptr_t h = std::exchange(handle_, -1);
    const BOOL ok = CloseHandle(native(h));
    const DWORD code = ok ? ERROR_SUCCESS : GetLastError();
    if (!ok) fail_os("关闭文件", code);
    USS_IO_HOOK(IoOp::Close, 0, ByteView{});
}
void File::lock_writer() {
    DWORD unused = 0;
    const DWORD code = wait_io(native(handle_), kLockOffset, unused, [&](OVERLAPPED *ov) {
        return LockFileEx(native(handle_), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, ov);
    });
    if (code == ERROR_LOCK_VIOLATION) fail(USS_ERR_LOCKED, "文件正由另一个写者使用");
    if (code != ERROR_SUCCESS) fail_os("取得写者锁", code);
}
void File::sync_parent_directory(const std::string &) {
    // NTFS 的目录项随文件元数据日志提交，没有对应的目录同步调用。
}
void File::remove(const std::string &path) noexcept {
    try {
        DeleteFileW(native_path(path).c_str());
    } catch (...) {}
}

#else

File::File(const std::string &path, Mode mode) {
    int flags = O_CLOEXEC | (mode == Mode::Read ? O_RDONLY : O_RDWR);
    if (mode == Mode::CreateNew) flags |= O_CREAT | O_EXCL;
    int fd;
    do fd = ::open(path.c_str(), flags, 0644);
    while (fd < 0 && errno == EINTR);
    if (fd < 0) fail_os("打开文件", errno);
    handle_ = fd;
}
File::~File() {
    if (handle_ != -1) ::close(int(handle_));
}
u64 File::size() const {
    struct stat st;
    if (::fstat(int(handle_), &st) != 0) fail_os("读取文件长度", errno);
    if (!S_ISREG(st.st_mode)) fail(USS_ERR_INVALID_ARGUMENT, "目标不是普通文件");
    return u64(st.st_size);
}
void File::read_exact(u64 offset, void *dst, u64 len) const {
    USS_READ_HOOK(offset, len);
    auto *p = static_cast<u8 *>(dst);
    while (len) {
        ssize_t n = ::pread(int(handle_), p, std::min(len, kMaxChunk), off_t(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail_os("读取文件", errno);
        if (n == 0) fail(USS_ERR_IO, "读取到文件末尾之外");
        p += n, offset += u64(n), len -= u64(n);
    }
}
void File::write_all(u64 offset, const void *src, u64 len) {
    USS_IO_HOOK(IoOp::Write, offset, (ByteView{static_cast<const u8 *>(src), std::size_t(len)}));
    auto *p = static_cast<const u8 *>(src);
    while (len) {
        ssize_t n = ::pwrite(int(handle_), p, std::min(len, kMaxChunk), off_t(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail_os("写入文件", errno);
        if (n == 0) fail(USS_ERR_IO, "写入没有进展");
        p += n, offset += u64(n), len -= u64(n);
    }
}
void File::sync() {
    USS_IO_HOOK(IoOp::Sync, 0, ByteView{});
    if (::fsync(int(handle_)) != 0) fail_os("同步文件", errno);
}
void File::close() {
    if (handle_ == -1) return;
    const std::intptr_t h = std::exchange(handle_, -1);
    const int rc = ::close(int(h));
    const int code = errno;
    if (rc != 0) fail_os("关闭文件", code);
    USS_IO_HOOK(IoOp::Close, 0, ByteView{});
}
void File::lock_writer() {
    struct flock lk {};
    lk.l_type = F_WRLCK;
    lk.l_whence = SEEK_SET;
    lk.l_start = off_t(kLockOffset);
    lk.l_len = 1;
    if (::fcntl(int(handle_), F_OFD_SETLK, &lk) != 0) {
        if (errno == EAGAIN || errno == EACCES) fail(USS_ERR_LOCKED, "文件正由另一个写者使用");
        fail_os("取得写者锁", errno);
    }
}
void File::sync_parent_directory(const std::string &path) {
    auto cut = path.find_last_of('/');
    std::string dir = cut == std::string::npos ? "." : cut == 0 ? "/" : path.substr(0, cut);
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) fail_os("打开所在目录", errno);
    int rc = ::fsync(fd), code = errno;
    ::close(fd);
    if (rc != 0) fail_os("同步所在目录", code);
}
void File::remove(const std::string &path) noexcept { ::unlink(path.c_str()); }

#endif

} // namespace uss
