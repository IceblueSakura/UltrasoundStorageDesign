// 测试入口。先给本进程设内存上限：读损坏文件时若按文件声明的数量分配内存，测试立刻失败，而不是拖垮整台机器。
#define DOCTEST_CONFIG_IMPLEMENT
#include "support.hpp"

#include <cstdio>
#include <new>
#if defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <sys/resource.h>
#endif

namespace {
constexpr std::size_t kLimit = std::size_t(2) << 30;

#if defined(_WIN32)
// 把本进程放进有提交内存上限的作业对象。
bool limit_memory() {
    const HANDLE job = CreateJobObjectW(nullptr, nullptr); // 句柄保留到进程结束
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    info.ProcessMemoryLimit = kLimit;
    return job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof info) && AssignProcessToJobObject(job, GetCurrentProcess());
}
#else
bool limit_memory() {
    const rlimit limit{kLimit, kLimit};
    return setrlimit(RLIMIT_AS, &limit) == 0;
}
#endif
}

#ifdef __SANITIZE_ADDRESS__
// 地址检查要预留巨大的虚拟地址空间，不能限制它；改限单次分配和实际占用，超出即终止。
extern "C" const char *__asan_default_options() { return "max_allocation_size_mb=2048:hard_rss_limit_mb=4096"; }

int main(int argc, char **argv) { return doctest::Context(argc, argv).run(); }
#else
int main(int argc, char **argv) {
    if (!limit_memory()) return std::fputs("无法设置内存上限\n", stderr), 1;
    if (void *p = ::operator new(kLimit, std::nothrow)) {
        ::operator delete(p);
        std::fputs("内存上限没有生效，拒绝继续\n", stderr);
        return 1;
    }
    return doctest::Context(argc, argv).run();
}
#endif
