// 本地文件访问：定位读写、同步和写者锁。
#pragma once
#include "common.hpp"

#include <functional>

namespace uss {

class File {
public:
    enum class Mode { Read, ReadWrite, CreateNew };

    File() = default;
    File(const std::string &path, Mode mode);
    ~File();
    File(File &&other) noexcept;
    File &operator=(File &&other) noexcept;
    File(const File &) = delete;
    File &operator=(const File &) = delete;

    u64 size() const;
    void read_exact(u64 offset, void *dst, u64 len) const;
    void write_all(u64 offset, const void *src, u64 len);
    void sync();
    void close();
    // 取得写者锁；已被占用时抛出 USS_ERR_LOCKED。随句柄关闭释放。
    void lock_writer();
    static void sync_parent_directory(const std::string &path);
    static void remove(const std::string &path) noexcept; // 尽力删除，失败时不报告

private:
    std::intptr_t handle_ = -1;
};

#ifdef USS_TESTING
// 测试用：在每次写入或同步之前调用，可记录内容或抛出错误。
enum class IoOp { Write, Sync, Close };
extern std::function<void(IoOp, u64 offset, ByteView data)> test_io_hook;
extern std::function<void(u64 offset, u64 len)> test_read_hook;
#endif

} // namespace uss
