// 替换全局 operator new，使测试能让指定的一次分配失败。单独成文件，避免与内联的 new 表达式混在一起。
#include <cstdlib>
#include <new>

namespace uss::test {
long long fail_allocation_after = -1;
}

void *operator new(std::size_t n) {
    long long &left = uss::test::fail_allocation_after;
    if (left >= 0 && left-- == 0) throw std::bad_alloc();
    if (void *p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
// 地址检查会单独替换 nothrow 形式；一并给出，分配与释放才成对。
void *operator new(std::size_t n, const std::nothrow_t &) noexcept {
    try {
        return ::operator new(n);
    } catch (const std::bad_alloc &) {
        return nullptr;
    }
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { std::free(p); }
