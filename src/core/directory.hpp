// 采集目录：写端的写时复制树与读端的按需查找，见 docs/WIRE_FORMAT.md 8.1。
#pragma once
#include "wire.hpp"

#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <unordered_map>

namespace uss {

inline constexpr std::size_t kLeafSize = 128;
inline constexpr std::size_t kBranchSize = 32;
inline constexpr std::size_t kMaxLeaf = (kPagePayload - 16) / kLeafSize;     // 31
inline constexpr std::size_t kMaxBranch = (kPagePayload - 16) / kBranchSize; // 126
inline constexpr u16 kMaxLevel = 7;

// 写端保留整棵树在内存中：每个数据块约 130 字节，80 MB/s 连采 8 小时约 80 MB。
class DirectoryBuilder {
public:
    using Append = std::function<u64(ByteView page)>; // 追加一页，返回其偏移

    void put(const LeafEntry &entry); // 插入，或替换同键条目
    // 写出全部变化页；返回顶层页的偏移与摘要，空目录返回 {0, 0}。
    std::pair<u64, u64> write_dirty(const Append &append);
    u64 entry_count() const { return root_ ? root_->entries : 0; }

private:
    struct Node {
        u16 level = 0;
        bool dirty = true;
        u64 offset = 0, hash = 0, entries = 0;
        std::vector<LeafEntry> leaves;
        std::vector<std::unique_ptr<Node>> children;
        const Key &first() const { return level ? children.front()->first() : leaves.front().key; }
    };
    std::unique_ptr<Node> insert(Node &node, const LeafEntry &entry);
    void write(Node &node, const Append &append);
    std::unique_ptr<Node> root_;
};

class DirectoryReader {
public:
    DirectoryReader() = default;
    DirectoryReader(const File *file, const Root &root, u64 root_offset);
    DirectoryReader(DirectoryReader &&) = default;
    DirectoryReader &operator=(DirectoryReader &&) = default;

    // 不大于 q 的最大条目。
    std::optional<LeafEntry> floor(const Key &q);
    std::optional<LeafEntry> find(const Key &q);
    // 依次访问 [lo, hi] 内的条目；返回 false 时停止。
    void visit(const Key &lo, const Key &hi, const std::function<bool(const LeafEntry &)> &fn);
    // 完整遍历并核对全树：键序、层级、计数。page 依次得到每一页的偏移，可省略。
    void check_all(const std::function<void(const LeafEntry &)> &fn, const std::function<void(u64)> &page = {});

private:
    struct Page {
        u16 level = 0;
        u64 entries = 0, hash = 0;
        std::vector<LeafEntry> leaves;
        struct Child { Key first; u64 offset, hash; };
        std::vector<Child> children;
    };
    using PagePtr = std::shared_ptr<const Page>;
    PagePtr load(u64 offset, u64 hash, u64 limit);
    // 树中的一页。upper 是右侧相邻子树的首键，页内的键都应小于它；因此每一页只会被走到一次。
    struct Place {
        PagePtr page;
        u64 offset = 0;
        std::optional<Key> upper;
    };
    Place top() const { return {top_, top_offset_, std::nullopt}; }
    Place child(const Place &parent, std::size_t i);
    bool visit_page(const Place &at, const Key &lo, const Key &hi, const std::function<bool(const LeafEntry &)> &fn);
    void check_page(const Place &at, std::optional<Key> &previous, const std::function<void(const LeafEntry &)> &fn, const std::function<void(u64)> &page);

    static constexpr std::size_t kCachedPages = 256;
    const File *file_ = nullptr;
    PagePtr top_;
    u64 top_offset_ = 0;
    std::list<std::pair<u64, PagePtr>> lru_;
    std::unordered_map<u64, decltype(lru_)::iterator> cache_;
};

} // namespace uss
