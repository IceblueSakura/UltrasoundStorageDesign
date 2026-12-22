#include "directory.hpp"

#include <algorithm>

namespace uss {
namespace {

void put_key(u8 *p, const Key &k) { Put(p)(k.kind)(k.group)(k.scan)(k.ordinal); }
Key get_key(const u8 *p) { return {load<u16>(p), load<u16>(p + 2), load<u32>(p + 4), load<u64>(p + 8)}; }

[[noreturn]] void corrupt(const char *what, u64 offset) {
    fail(USS_ERR_CORRUPT_DIRECTORY, std::string("目录页（偏移 ") + std::to_string(offset) + "）" + what);
}

} // namespace

void DirectoryBuilder::put(const LeafEntry &entry) {
    if (!root_) {
        root_ = std::make_unique<Node>();
        root_->leaves.push_back(entry);
        root_->entries = 1;
        return;
    }
    if (auto sibling = insert(*root_, entry)) {
        auto top = std::make_unique<Node>();
        top->level = u16(root_->level + 1);
        if (top->level > kMaxLevel) fail(USS_ERR_INTERNAL, "目录层数超过上限");
        top->entries = root_->entries + sibling->entries;
        top->children.push_back(std::move(root_));
        top->children.push_back(std::move(sibling));
        root_ = std::move(top);
    }
}

std::unique_ptr<DirectoryBuilder::Node> DirectoryBuilder::insert(Node &node, const LeafEntry &entry) {
    node.dirty = true;
    // 在末尾溢出时只把新条目放进新页，使按序追加的旧页保持写满。
    auto split = [&](auto &items, bool at_end) {
        auto right = std::make_unique<Node>();
        right->level = node.level;
        auto cut = items.begin() + std::ptrdiff_t(at_end ? items.size() - 1 : items.size() / 2);
        auto &dst = [&]() -> auto & {
            if constexpr (std::is_same_v<std::decay_t<decltype(items)>, std::vector<LeafEntry>>) return right->leaves;
            else return right->children;
        }();
        dst.assign(std::make_move_iterator(cut), std::make_move_iterator(items.end()));
        items.erase(cut, items.end());
        return right;
    };
    auto recount = [](Node &n) {
        n.entries = n.leaves.size();
        for (auto &c : n.children) n.entries += c->entries;
    };
    if (node.level == 0) {
        auto it = std::lower_bound(node.leaves.begin(), node.leaves.end(), entry.key, [](const LeafEntry &a, const Key &k) { return a.key < k; });
        if (it != node.leaves.end() && it->key == entry.key) {
            *it = entry;
            return nullptr;
        }
        const bool at_end = it == node.leaves.end();
        node.leaves.insert(it, entry);
        ++node.entries;
        if (node.leaves.size() <= kMaxLeaf) return nullptr;
        auto right = split(node.leaves, at_end);
        recount(node), recount(*right);
        return right;
    }
    auto it = std::upper_bound(node.children.begin(), node.children.end(), entry.key, [](const Key &k, const std::unique_ptr<Node> &c) { return k < c->first(); });
    std::size_t i = it == node.children.begin() ? 0 : std::size_t(it - node.children.begin()) - 1;
    auto sibling = insert(*node.children[i], entry);
    const bool at_end = i + 1 == node.children.size();
    if (sibling) node.children.insert(node.children.begin() + std::ptrdiff_t(i) + 1, std::move(sibling));
    recount(node);
    if (node.children.size() <= kMaxBranch) return nullptr;
    auto right = split(node.children, at_end);
    recount(node), recount(*right);
    return right;
}

void DirectoryBuilder::write(Node &node, const Append &append) {
    if (!node.dirty) return;
    for (auto &c : node.children) write(*c, append);
    std::array<u8, kPageSize> page{};
    u8 *p = page.data() + kEnvelopeSize;
    Put(p)(node.level)(u16(node.level ? node.children.size() : node.leaves.size()))(u32(0))(node.entries);
    p += 16;
    for (auto &c : node.children) {
        put_key(p, c->first());
        Put(p + 16)(c->offset)(c->hash);
        p += kBranchSize;
    }
    for (auto &l : node.leaves) {
        put_key(p, l.key);
        Put(p + 16)(l.object_offset)(l.payload_len)(l.header_xxh3).bytes(l.detail.data(), kDetailSize);
        p += kLeafSize;
    }
    Envelope e{kIndexPage, 0, kPagePayload, xxh3(ByteView(page).subspan(kEnvelopeSize)), 0};
    auto head = e.encode();
    std::copy(head.begin(), head.end(), page.begin());
    node.offset = append(page);
    node.hash = e.payload_xxh3;
    node.dirty = false;
}

std::pair<u64, u64> DirectoryBuilder::write_dirty(const Append &append) {
    if (!root_) return {0, 0};
    write(*root_, append);
    return {root_->offset, root_->hash};
}

DirectoryReader::DirectoryReader(const File *file, const Root &root, u64 root_offset) : file_(file) {
    if (!root.page_offset) return;
    top_ = load(root.page_offset, root.page_xxh3, root_offset);
    top_offset_ = root.page_offset;
    if (top_->entries != root.entry_count) corrupt("的条目总数与目录根不一致", root.page_offset);
}

// limit 是引用者的起点：被引用的页必须整页在它之前。
DirectoryReader::PagePtr DirectoryReader::load(u64 offset, u64 hash, u64 limit) {
    if (offset < kHeaderSize || offset % 8 || !in_range(offset, kPageSize, limit)) corrupt("的引用越界", offset);
    if (auto it = cache_.find(offset); it != cache_.end()) {
        if (it->second->second->hash != hash) corrupt("内容与上级记录的摘要不符", offset);
        lru_.splice(lru_.begin(), lru_, it->second);
        return it->second->second;
    }
    std::array<u8, kPageSize> raw;
    file_->read_exact(offset, raw.data(), raw.size());
    Envelope e = Envelope::decode(raw, USS_ERR_CORRUPT_DIRECTORY);
    ByteView body = ByteView(raw).subspan(kEnvelopeSize);
    if (e.type != kIndexPage || e.flags != 0 || e.payload_len != kPagePayload || e.payload_xxh3 != hash || xxh3(body) != hash)
        corrupt("内容与上级记录的摘要不符", offset);
    auto page = std::make_shared<Page>();
    page->hash = hash;
    page->level = uss::load<u16>(body.data());
    const u16 count = uss::load<u16>(body.data() + 2);
    page->entries = uss::load<u64>(body.data() + 8);
    if (page->level > kMaxLevel || count == 0 || count > (page->level ? kMaxBranch : kMaxLeaf)) corrupt("的层级或条目数不合法", offset);
    const u8 *p = body.data() + 16;
    for (u16 i = 0; i < count; ++i) {
        Key k = get_key(p);
        if (page->level) {
            if (i && !(page->children.back().first < k)) corrupt("的键没有递增", offset);
            page->children.push_back({k, uss::load<u64>(p + 16), uss::load<u64>(p + 24)});
            p += kBranchSize;
        } else {
            if (i && !(page->leaves.back().key < k)) corrupt("的键没有递增", offset);
            LeafEntry l{k, uss::load<u64>(p + 16), uss::load<u64>(p + 24), uss::load<u64>(p + 32), {}};
            std::memcpy(l.detail.data(), p + 40, kDetailSize);
            if (l.object_offset < kHeaderSize || l.object_offset % 8 || !in_range(l.object_offset, kEnvelopeSize, offset) ||
                !in_range(l.object_offset + kEnvelopeSize, l.payload_len, offset))
                corrupt("引用的对象越界", offset);
            page->leaves.push_back(l);
            p += kLeafSize;
        }
    }
    if (!page->level && page->entries != count) corrupt("的条目计数不符", offset);
    lru_.emplace_front(offset, page);
    cache_[offset] = lru_.begin();
    if (lru_.size() > kCachedPages) {
        cache_.erase(lru_.back().first);
        lru_.pop_back();
    }
    return page;
}

DirectoryReader::Place DirectoryReader::child(const Place &parent, std::size_t i) {
    const auto &items = parent.page->children;
    Place at{load(items[i].offset, items[i].hash, parent.offset), items[i].offset, i + 1 < items.size() ? items[i + 1].first : parent.upper};
    const Page &page = *at.page;
    const Key first = page.level ? page.children.front().first : page.leaves.front().key;
    const Key last = page.level ? page.children.back().first : page.leaves.back().key;
    if (page.level + 1 != parent.page->level || first != items[i].first || (at.upper && !(last < *at.upper)))
        corrupt("与上级页的层级或键范围不符", at.offset);
    return at;
}

std::optional<LeafEntry> DirectoryReader::floor(const Key &q) {
    if (!top_) return std::nullopt;
    Place at = top();
    while (at.page->level) {
        const auto &items = at.page->children;
        auto it = std::upper_bound(items.begin(), items.end(), q, [](const Key &k, const Page::Child &c) { return k < c.first; });
        if (it == items.begin()) return std::nullopt;
        at = child(at, std::size_t(it - items.begin()) - 1);
    }
    const auto &leaves = at.page->leaves;
    auto it = std::upper_bound(leaves.begin(), leaves.end(), q, [](const Key &k, const LeafEntry &l) { return k < l.key; });
    if (it == leaves.begin()) return std::nullopt;
    return *std::prev(it);
}

std::optional<LeafEntry> DirectoryReader::find(const Key &q) {
    auto e = floor(q);
    return e && e->key == q ? e : std::nullopt;
}

bool DirectoryReader::visit_page(const Place &at, const Key &lo, const Key &hi, const std::function<bool(const LeafEntry &)> &fn) {
    for (auto &l : at.page->leaves) {
        if (l.key < lo) continue;
        if (hi < l.key || !fn(l)) return false;
    }
    const auto &items = at.page->children;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (hi < items[i].first) return false;
        if (i + 1 < items.size() && items[i + 1].first <= lo) continue;
        if (!visit_page(child(at, i), lo, hi, fn)) return false;
    }
    return true;
}

void DirectoryReader::visit(const Key &lo, const Key &hi, const std::function<bool(const LeafEntry &)> &fn) {
    if (top_) visit_page(top(), lo, hi, fn);
}

void DirectoryReader::check_page(const Place &at, std::optional<Key> &previous, const std::function<void(const LeafEntry &)> &fn, const std::function<void(u64)> &page) {
    if (page) page(at.offset);
    u64 total = 0;
    for (auto &l : at.page->leaves) {
        if (previous && !(*previous < l.key)) corrupt("的键与前一页重叠", at.offset);
        previous = l.key;
        fn(l);
        ++total;
    }
    for (std::size_t i = 0; i < at.page->children.size(); ++i) {
        const Place next = child(at, i);
        check_page(next, previous, fn, page);
        total += next.page->entries;
    }
    if (total != at.page->entries) corrupt("的条目计数与下级不符", at.offset);
}

void DirectoryReader::check_all(const std::function<void(const LeafEntry &)> &fn, const std::function<void(u64)> &page) {
    std::optional<Key> previous;
    if (top_) check_page(top(), previous, fn, page);
}

} // namespace uss
