#include "support.hpp"

#include <map>

using namespace uss;
using namespace uss::test;

TEST_SUITE("directory") {
    TEST_CASE("与有序映射逐项一致，跨多次提交") {
        TempFile path;
        File f(path.str(), File::Mode::CreateNew);
        f.write_all(0, Bytes(kHeaderSize + 4096).data(), kHeaderSize + 4096);
        u64 tail = kHeaderSize + 4096;
        DirectoryBuilder b;
        std::map<Key, u64> model;
        Random rng(3);
        u64 frame[3] = {};
        for (int round = 0; round < 40; ++round) {
            for (int i = 0; i < 300; ++i) {
                // 交替追加两组 Shard 与列区，外加随机键和同键替换。
                LeafEntry e;
                const u32 pick = rng() % 10;
                if (pick < 8) {
                    const u32 lane = pick % 3;
                    e.key = lane < 2 ? Key{kEntryShard, u16(lane), 0, frame[lane]} : Key{kEntryZone, 0, 0, frame[lane]};
                    frame[lane] += 1 + rng() % 50;
                } else {
                    e.key = {kEntryScan, 0, u32(rng() % 200), 0};
                }
                e.object_offset = kHeaderSize;
                e.payload_len = rng() % 1000;
                b.put(e);
                model[e.key] = e.payload_len;
            }
            auto [page, hash] = b.write_dirty([&](ByteView p) {
                f.write_all(tail, p.data(), p.size());
                tail += p.size();
                return tail - p.size();
            });
            CHECK(b.entry_count() == model.size());
            Root root;
            root.page_offset = page, root.page_xxh3 = hash, root.entry_count = model.size();
            DirectoryReader r(&f, root, tail);
            auto it = model.begin();
            r.check_all([&](const LeafEntry &e) {
                REQUIRE(it != model.end());
                CHECK((e.key == it->first && e.payload_len == it->second));
                ++it;
            });
            CHECK(it == model.end());
            for (int i = 0; i < 300; ++i) {
                const Key q{u16(2 + rng() % 5), u16(rng() % 3), u32(rng() % 220), rng() % (frame[0] + 100)};
                auto up = model.upper_bound(q);
                auto got = r.floor(q);
                if (up == model.begin()) {
                    CHECK(!got);
                } else {
                    REQUIRE(got);
                    CHECK(got->key == std::prev(up)->first);
                }
                CHECK(r.find(q).has_value() == (model.count(q) == 1));
            }
            const Key lo{kEntryShard, 1, 0, frame[1] / 3}, hi{kEntryZone, 0, 0, frame[2] / 2};
            auto a = model.lower_bound(lo);
            r.visit(lo, hi, [&](const LeafEntry &e) {
                CHECK(e.key == a->first);
                ++a;
                return true;
            });
            CHECK(a == model.upper_bound(hi));
        }
        CHECK(model.size() > 31 * 126); // 至少三层
    }
}
