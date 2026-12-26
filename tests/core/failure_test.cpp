// 读写故障与掉电：任一时刻中断后，文件都回到最后一次报告成功的提交或更新的完整提交。
#include "support.hpp"

using namespace uss;
using namespace uss::test;

namespace {

struct HookGuard {
    explicit HookGuard(std::function<void(IoOp, u64, ByteView)> f) { test_io_hook = std::move(f); }
    ~HookGuard() { test_io_hook = nullptr; }
};

struct Workload {
    Sample sample = single_element("S1", {{"i16", 1, 64}, {"u8", 2, 20}});
    Input input = Input::make(sample, 60, 4);

    // 每次确认提交后以“已确认帧数、是否已封存”回调。
    void run(Writer &w, const std::function<void(u64 frames, bool sealed)> &acknowledged) const {
        run_scan(w, [&](u64 frames) { acknowledged(frames, false); });
        w.seal();
        acknowledged(60, true);
    }
    void run_scan(Writer &w, const std::function<void(u64 frames)> &acknowledged = [](u64) {}) const {
        ScanOptions o = options(sample);
        o.shard_bytes = 1200;
        o.zone_frames = 7;
        w.begin_scan(o);
        for (u64 at = 0; at < 60; at += 15) {
            input.append_to(w, at, 15);
            if (at == 45) break;
            w.flush();
            acknowledged(at + 15);
        }
        w.complete_scan(USS_END_NORMAL, 0);
        acknowledged(60);
    }
};

// 打开恢复视图，返回可读帧数；内容须与输入逐字节一致。
u64 recovered_frames(const std::string &path, const Input &in) {
    Reader r(path, USS_OPEN_RECOVER_READONLY);
    if (!r.root().n_scans) return 0;
    const u64 n = r.scan_detail(0).n_frames;
    REQUIRE(in.matches(r, 0, n));
    const Report report = verify_file(path, USS_OPEN_RECOVER_READONLY, false);
    REQUIRE_MESSAGE(report.passed, report.json);
    return n;
}

struct Op {
    bool sync = false;
    u64 offset = 0;
    Bytes data;
    static Op of(IoOp op, u64 off, ByteView d) { return {op == IoOp::Sync, off, Bytes(d.begin(), d.end())}; }
    void apply_to(Bytes &image, std::size_t from = 0, std::size_t to = SIZE_MAX) const {
        to = std::min(to, data.size());
        if (image.size() < offset + to) image.resize(std::size_t(offset + to));
        std::copy(data.begin() + std::ptrdiff_t(from), data.begin() + std::ptrdiff_t(to), image.begin() + std::ptrdiff_t(offset + from));
    }
};

// 掉电后磁盘上可能的样子：durable 一定在，pending 是尚未同步的写入，按 variant 任意缺失、任意残缺。
constexpr int kCrashVariants = 12;
Bytes crash_image(const Bytes &durable, const std::vector<const Op *> &pending, int variant, Random &rng) {
    Bytes image = durable;
    for (std::size_t k = 0; k < pending.size(); ++k) {
        const Op &op = *pending[k];
        if (variant == 0) continue;                               // 全部丢失
        if (variant == 1) { op.apply_to(image); continue; }       // 全部写到
        if (variant < 8 && rng() % 2) continue;                   // 任意子集、任意顺序
        std::size_t from = 0, to = op.data.size();
        if (variant >= 4 && (k + 1 == pending.size() || variant >= 8)) { // 残缺写入
            from = rng() % (std::min<std::size_t>(to, 300));
            to = from + rng() % (to - from + 1);
        }
        op.apply_to(image, from, to);
    }
    return image;
}

} // namespace

TEST_SUITE("failure") {
    TEST_CASE("任一次写入或同步报错后，进度如实、已提交数据可读、可封存") {
        const Workload load;
        int total = 0;
        {
            TempFile path;
            Writer w(path.str(), "", {});
            HookGuard hook([&](IoOp, u64, ByteView) { ++total; });
            load.run(w, [](u64, bool) {});
        }
        REQUIRE(total > 30);
        int sealed = 0, unknown = 0;
        for (int fail_at = 0; fail_at < total; ++fail_at) {
            CAPTURE(fail_at);
            TempFile path;
            u64 acknowledged = 0;
            bool done = false;
            uss_writer_progress p{};
            uss_status seal_status = USS_OK;
            {
                Writer w(path.str(), "", {});
                {
                    int n = 0;
                    HookGuard hook([&](IoOp, u64, ByteView) {
                        if (n++ == fail_at) fail(USS_ERR_NO_SPACE, "注入的错误");
                    });
                    CHECK(status_of([&] { load.run(w, [&](u64 f, bool s) { acknowledged = f, done = s; }); }) == USS_ERR_NO_SPACE);
                }
                w.progress(p);
                CHECK(p.state == USS_WRITER_FAILED);
                CHECK(p.committed_frames == acknowledged);
                CHECK(p.publish != USS_PUBLISH_DONE);
                CHECK(status_of([&] { w.flush(); }) == USS_ERR_INVALID_STATE);
                const u64 before = std::filesystem::file_size(native_path(path.str()));
                seal_status = status_of([&] { w.seal_with_failure(-9); });
                CHECK(std::filesystem::file_size(native_path(path.str())) == before); // 不追加数据
            }
            // 第二个封存槽写入失败时也报错，重新打开即可看到已经封存。
            REQUIRE(!done);
            const u64 n = recovered_frames(path.str(), load.input);
            CHECK(n >= acknowledged);
            if (p.publish == USS_PUBLISH_UNKNOWN) {
                ++unknown;
                CHECK(seal_status == USS_ERR_INVALID_STATE);
                if (Reader(path.str(), USS_OPEN_RECOVER_READONLY).slot().lifecycle == kLive && n) repair_seal(path.str(), -9);
            } else {
                CHECK(n == acknowledged);
                CHECK(seal_status == (acknowledged ? USS_OK : USS_ERR_INVALID_STATE));
            }
            if (n) {
                Reader r(path.str(), USS_OPEN_SEALED_ONLY);
                CHECK(load.input.matches(r, 0, n));
                ++sealed;
            }
        }
        CHECK(unknown > 5);
        CHECK(sealed > 20);
    }

    TEST_CASE("任一次内存分配失败后，写者要么没有变化，要么停止；文件始终成立") {
        const Workload load;
        Sample other = load.sample;
        other.public_json = replaced(other.public_json, "\"S1\"", "\"S2\"");
        const std::string region = R"({"region_index":0,"region_id":"一个超出短字符串长度的区域标识"})";
        const std::string group = R"({"group_index":0,"group_id":"一个超出短字符串长度的拼接组标识","role":"custom","members":[{"scan_index":0,"scan_id":"S1"}]})";
        std::vector<std::function<void(Writer &)>> steps{
            [&](Writer &w) { w.add_region(region); },
            [&](Writer &w) { w.add_scan_group(group); },
            [&](Writer &w) { w.begin_scan(options(other)); },
            [&](Writer &w) { load.input.append_to(w, 0, 20); },
            [&](Writer &w) { w.flush(); },
            [&](Writer &w) { load.input.append_to(w, 20, 40); },
            [&](Writer &w) { w.complete_scan(USS_END_NORMAL, 0); },
            [&](Writer &w) { w.seal(); },
        };
        int injected = 0, unchanged = 0, stopped = 0;
        // 逐步推进：每一步都从头试到不再有分配可失败为止；较长的一步按间隔抽查。
        for (std::size_t at = 0; at < steps.size(); ++at) {
            CAPTURE(at);
            for (int n = 0;; n += 1 + n / 40) {
                CAPTURE(n);
                TempFile path;
                bool failed = false, fired = false;
                {
                    Writer w(path.str(), "", {});
                    load.run_scan(w);
                    for (std::size_t i = 0; i < at; ++i) steps[i](w);
                    fail_allocation_after = n;
                    const uss_status s = status_of([&] { steps[at](w); });
                    fired = fail_allocation_after < 0;
                    fail_allocation_after = -1;
                    CHECK((s == USS_OK || (fired && s == USS_ERR_OUT_OF_MEMORY)));
                    uss_writer_progress p{};
                    w.progress(p);
                    failed = p.state == USS_WRITER_FAILED;
                    if (failed) {
                        if (p.publish != USS_PUBLISH_UNKNOWN) w.seal_with_failure(-1);
                    } else {
                        // 没有变化：原样重试，或者放弃这一步继续（可以不要的只有区域和拼接组）。
                        const bool skip = s == USS_OK || (at < 2 && n % 2);
                        for (std::size_t i = at + skip; i < steps.size(); ++i) steps[i](w);
                    }
                }
                const Report report = verify_file(path.str(), USS_OPEN_RECOVER_READONLY, false);
                REQUIRE_MESSAGE(report.passed, report.json);
                Reader r(path.str(), USS_OPEN_RECOVER_READONLY);
                CHECK(load.input.matches(r, 0, 60));
                if (!failed) CHECK(r.slot().lifecycle == kSealed);
                if (!fired) break;
                ++injected, ++(failed ? stopped : unchanged);
            }
        }
        CHECK(injected > 100);
        CHECK(unchanged > 10);
        CHECK(stopped > 10);
    }

    TEST_CASE("新建失败不留下残件") {
        for (int fail_at = 0; fail_at < 5; ++fail_at) {
            TempFile path;
            int n = 0;
            uss_status s;
            {
                HookGuard hook([&](IoOp, u64, ByteView) {
                    if (n++ == fail_at) fail(USS_ERR_IO, "注入的错误");
                });
                s = status_of([&] { Writer w(path.str(), "", {}); });
            }
            CHECK(std::filesystem::exists(native_path(path.str())) == (s == USS_OK));
        }
    }

    TEST_CASE("关闭写者时底层关闭报错：返回明确错误码、写入错误说明并释放句柄与写者锁") {
        CHECK(uss_core_writer_close(nullptr) == USS_OK);
        CHECK(std::string(uss_core_last_error()).empty());

        const Workload load;
        for (const uss_status injected : {USS_ERR_IO, USS_ERR_NO_SPACE}) {
            CAPTURE(injected);
            TempFile path;
            uss_writer *w = nullptr;
            REQUIRE(uss_core_writer_create(path.str().c_str(), nullptr, &w) == USS_OK);
            const ScanOptions o = options(load.sample);
            uss_scan_options so{};
            so.struct_size = sizeof so;
            so.public_json = o.public_json.data();
            so.public_len = o.public_json.size();
            so.pattern_json = o.pattern_json.data();
            so.pattern_len = o.pattern_json.size();
            REQUIRE(uss_core_writer_begin_scan(w, &so, nullptr) == USS_OK);
            std::vector<uss_input> groups, columns;
            for (std::size_t i = 0; i < load.input.waves.size(); ++i) {
                const u64 b = load.input.def.groups[i].frame_bytes(), n = row_words(load.input.def.groups[i].streams);
                groups.push_back({load.input.waves[i].data(), b, load.input.wave_valid[i].data(), n * 4});
            }
            for (std::size_t i = 0; i < load.input.columns.size(); ++i) {
                const u64 b = load.input.def.columns[i].frame_bytes(), n = row_words(load.input.def.columns[i].slots);
                const bool nullable = load.input.def.columns[i].nullable;
                columns.push_back({load.input.columns[i].data(), b, nullable ? load.input.column_valid[i].data() : nullptr, nullable ? n * 4 : 0});
            }
            const uss_batch batch{sizeof batch, u32(groups.size()), u32(columns.size()), 0, 1, groups.data(), columns.data()};
            REQUIRE(uss_core_writer_append(w, &batch) == USS_OK);
            REQUIRE(uss_core_writer_flush(w) == USS_OK);

            int close_hooks = 0;
            {
                HookGuard hook([&](IoOp op, u64, ByteView) {
                    if (op == IoOp::Close) {
                        ++close_hooks;
                        fail(injected, "注入的关闭错误");
                    }
                });
                CHECK(uss_core_writer_close(w) == injected);
                CHECK(std::string(uss_core_last_error()).find("注入的关闭错误") != std::string::npos);
            }
            CHECK(close_hooks == 1);
            // 未封存文件可只读恢复打开，且排他写者锁已释放（repair_seal 需获取排他写者锁才能成功）。
            {
                Reader r(path.str(), USS_OPEN_RECOVER_READONLY);
                CHECK(r.slot().lifecycle == kLive);
            }
            REQUIRE(uss_core_repair_seal(path.str().c_str(), -9) == USS_OK);
            Reader sealed(path.str(), USS_OPEN_SEALED_ONLY);
            CHECK(sealed.slot().lifecycle == kSealedWithFailure);
            CHECK(sealed.slot().failure_code == -9);
        }
    }
}

TEST_SUITE("powerloss") {
    // 记录全部写入与同步，再在每个位置“断电”：同步过的写入一定在，其后的写入任意缺失、任意残缺。
    TEST_CASE("任一时刻断电后都能恢复到已确认的提交") {
        const Workload load;
        std::vector<Op> log;
        struct Ack { std::size_t ops; u64 frames; bool sealed; };
        std::vector<Ack> acks;
        TempFile path;
        {
            HookGuard hook([&](IoOp op, u64 off, ByteView d) { log.push_back(Op::of(op, off, d)); });
            Writer w(path.str(), "", {});
            acks.push_back({log.size(), 0, false});
            load.run(w, [&](u64 f, bool s) { acks.push_back({log.size(), f, s}); });
        }
        Random rng(6);
        TempFile image_path;
        Bytes durable;
        std::vector<const Op *> pending;
        u64 checked = 0, advanced = 0;
        for (std::size_t i = 0; i <= log.size(); ++i) {
            // 此刻 log[0, i) 已发出，pending 为尚未同步的写入。
            Ack ack{0, 0, false};
            for (auto &a : acks)
                if (a.ops <= i) ack = a;
            if (ack.ops) {
                for (int variant = 0; variant < kCrashVariants; ++variant) {
                    write_all(image_path.str(), crash_image(durable, pending, variant, rng));
                    const u64 n = recovered_frames(image_path.str(), load.input);
                    CHECK(n >= ack.frames);
                    advanced += n > ack.frames;
                    if (ack.sealed) CHECK(Reader(image_path.str(), USS_OPEN_SEALED_ONLY).slot().lifecycle == kSealed);
                    ++checked;
                }
            }
            if (i == log.size()) break;
            if (log[i].sync) {
                for (auto *op : pending) op->apply_to(durable);
                pending.clear();
            } else {
                pending.push_back(&log[i]);
            }
        }
        CHECK(checked > 500);
        CHECK(advanced > 0); // 确实覆盖了“已写到但尚未确认”的情形
    }

    // 同步报错后，系统可能把没写成的页当作已写好：重开看得到，再同步也不补写，掉电才现出磁盘上的旧内容。
    TEST_CASE("同步报错、关闭后补封存：任一时刻断电都不丢已确认的提交，成功后看到的都已落盘") {
        const Workload load;
        std::vector<Op> log;
        {
            TempFile path;
            HookGuard hook([&](IoOp op, u64 off, ByteView d) { log.push_back(Op::of(op, off, d)); });
            Writer w(path.str(), "", {});
            load.run(w, [](u64, bool) {});
        }
        const int total = int(std::count_if(log.begin(), log.end(), [](const Op &op) { return op.sync; }));
        Random rng(7);
        int repaired = 0, resealed = 0;
        u64 hidden = 0, checked = 0;
        for (int fail_at = 2; fail_at < total; ++fail_at) {
            CAPTURE(fail_at);
            TempFile path, image_path;
            u64 acknowledged = 0;
            uss_writer_progress p{};
            // 失败的那次同步之前写入的内容只在缓存里；更早的都已落盘。
            Bytes durable;
            std::vector<Op> unsynced;
            {
                int syncs = 0;
                HookGuard hook([&](IoOp op, u64 off, ByteView d) {
                    if (op == IoOp::Write) return unsynced.push_back(Op::of(op, off, d));
                    if (syncs++ == fail_at) fail(USS_ERR_IO, "注入的同步错误");
                    for (auto &w : unsynced) w.apply_to(durable);
                    unsynced.clear();
                });
                Writer w(path.str(), "", {});
                CHECK(status_of([&] { load.run(w, [&](u64 f, bool) { acknowledged = f; }); }) == USS_ERR_IO);
                w.progress(p);
            }
            if (p.publish != USS_PUBLISH_UNKNOWN) continue; // 数据没有落盘但也没有发布，由上一个用例核对
            const u64 seen = recovered_frames(path.str(), load.input);
            if (!seen) continue;
            const bool was_sealed = Reader(path.str(), USS_OPEN_RECOVER_READONLY).slot().lifecycle != kLive;
            for (int lost = 0; lost < 3; ++lost) { // 出错的写入：完全没到磁盘、写了前一半、只写了后一半
                Bytes disk = durable;
                for (auto &w : unsynced)
                    if (lost) w.apply_to(disk, lost == 1 ? 0 : 60, lost == 1 ? 60 : SIZE_MAX);
                write_all(image_path.str(), disk);
                const u64 before = recovered_frames(image_path.str(), load.input);
                CHECK(before >= acknowledged);
                hidden += before < seen;

                TempFile work;
                write_all(work.str(), read_all(path.str()));
                std::vector<Op> ops;
                {
                    HookGuard hook([&](IoOp op, u64 off, ByteView d) { ops.push_back(Op::of(op, off, d)); });
                    repair_seal(work.str(), -9);
                }
                std::vector<const Op *> pending;
                for (std::size_t i = 0; i <= ops.size(); ++i) {
                    for (int variant = 0; variant < kCrashVariants; ++variant) {
                        write_all(image_path.str(), crash_image(disk, pending, variant, rng));
                        CHECK(recovered_frames(image_path.str(), load.input) >= acknowledged);
                        ++checked;
                    }
                    if (i == ops.size()) break;
                    if (!ops[i].sync) { pending.push_back(&ops[i]); continue; }
                    for (auto *op : pending) op->apply_to(disk);
                    pending.clear();
                }
                // 补封存成功之后，磁盘与重开所见一致，两个槽都已封存。
                CHECK(disk == read_all(work.str()));
                CHECK(recovered_frames(work.str(), load.input) == seen);
                const Reader r(work.str(), USS_OPEN_SEALED_ONLY);
                CHECK(r.slot().lifecycle == (was_sealed ? kSealed : kSealedWithFailure));
                REQUIRE(r.other_slot());
                CHECK(r.other_slot()->lifecycle == r.slot().lifecycle);
                ++(was_sealed ? resealed : repaired);
            }
        }
        CHECK(repaired >= 9);
        CHECK(resealed >= 3);
        CHECK(hidden > 0); // 确实覆盖了“重开看得到、磁盘上却没有”的情形
        CHECK(checked > 500);
    }

    TEST_CASE("核验时磁盘读取出错：报读写错误，不得出具核验结论") {
        const Workload load;
        TempFile path, side_path;
        {
            Writer w(path.str(), "", {});
            load.run(w, [](u64, bool) {});
        }
        struct Guard {
            ~Guard() { test_read_hook = nullptr; }
        } guard;
        int reads = 0, fail_at = -1;
        test_read_hook = [&](u64, u64) {
            if (reads++ == fail_at) fail(USS_ERR_IO, "注入的错误");
        };
        CHECK(verify_file(path.str(), USS_OPEN_SEALED_ONLY, false).passed);
        const int total = reads;
        REQUIRE(total > 20);
        for (fail_at = 0; fail_at < total; ++fail_at) {
            CAPTURE(fail_at);
            reads = 0;
            CHECK(status_of([&] { verify_file(path.str(), USS_OPEN_SEALED_ONLY, false); }) == USS_ERR_IO);
        }
    }

    TEST_CASE("补封存中途报错后可以再次补封存") {
        const Workload load;
        TempFile path;
        {
            Writer w(path.str(), "", {});
            load.run_scan(w);
        }
        const Bytes live = read_all(path.str());
        for (int fail_at = 0; fail_at < 6; ++fail_at) {
            CAPTURE(fail_at);
            write_all(path.str(), live);
            {
                int n = 0;
                HookGuard hook([&](IoOp, u64, ByteView) {
                    if (n++ == fail_at) fail(USS_ERR_IO, "注入的错误");
                });
                CHECK(status_of([&] { repair_seal(path.str(), -5); }) == USS_ERR_IO);
            }
            CHECK(recovered_frames(path.str(), load.input) == 60);
            repair_seal(path.str(), -5);
            const Reader r(path.str(), USS_OPEN_SEALED_ONLY);
            CHECK(r.slot().lifecycle == kSealedWithFailure);
            CHECK(r.slot().failure_code == -5);
            REQUIRE(r.other_slot());
            CHECK(r.other_slot()->lifecycle == kSealedWithFailure);
        }
    }
}
