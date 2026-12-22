// 测试入口。先给本进程设内存上限：读损坏文件时若按文件声明的数量分配内存，测试立刻失败，而不是拖垮整台机器。
#define DOCTEST_CONFIG_IMPLEMENT
#include "support.hpp"

#include <cstdio>
#include <new>
#include <sys/resource.h>

namespace {
constexpr std::size_t kLimit = std::size_t(2) << 30;
}

#ifdef __SANITIZE_ADDRESS__
// 地址检查要预留巨大的虚拟地址空间，不能限制它；改限单次分配和实际占用，超出即终止。
extern "C" const char *__asan_default_options() { return "max_allocation_size_mb=2048:hard_rss_limit_mb=4096"; }

int main(int argc, char **argv) { return doctest::Context(argc, argv).run(); }
#else
int main(int argc, char **argv) {
    const rlimit limit{kLimit, kLimit};
    if (setrlimit(RLIMIT_AS, &limit) != 0) return std::perror("无法设置内存上限"), 1;
    if (void *p = ::operator new(kLimit, std::nothrow)) {
        ::operator delete(p);
        std::fputs("内存上限没有生效，拒绝继续\n", stderr);
        return 1;
    }
    return doctest::Context(argc, argv).run();
}
#endif
