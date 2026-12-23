#include "verify.hpp"
#include "writer.hpp"

#include <yyjson.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <unordered_set>

namespace uss {
namespace {

struct Problem {
    std::string where;
    uss_status status;
    std::string message;
};

// 只有文件内容的问题才算“核验未通过”。读不动磁盘、内存不足说明不了文件好坏，照常抛出。
template <class F> std::optional<Problem> attempt(std::string where, F &&f) {
    try {
        f();
        return std::nullopt;
    } catch (const Error &e) {
        if (e.status == USS_ERR_CANCELLED || e.status == USS_ERR_IO || e.status == USS_ERR_OUT_OF_MEMORY || e.status == USS_ERR_INTERNAL) throw;
        return Problem{std::move(where), e.status, e.what()};
    }
}

// 累计已核对的字节，并限制回调的频率。
class Meter {
public:
    Meter(const VerifyProgress &report, u64 total) : report_(report), total_(total) { tell(); }
    void add(u64 bytes) {
        done_ = std::min(total_, done_ + bytes);
        tick();
    }
    // 没有新核对的字节，但到了该汇报、也给出取消机会的时候。
    void tick() {
        if (report_ && Clock::now() - last_ >= std::chrono::milliseconds(50)) tell();
    }
    void finish() {
        done_ = total_;
        tell();
    }

private:
    using Clock = std::chrono::steady_clock;
    void tell() {
        last_ = Clock::now();
        if (report_ && !report_(done_, total_)) fail(USS_ERR_CANCELLED, "核验已取消");
    }
    const VerifyProgress &report_;
    u64 done_ = 0, total_;
    Clock::time_point last_;
};

// 从第 0 帧起依次访问某 Scan 的一类数据块，核对首尾相接。
void walk_blocks(Reader &r, u16 kind, u16 group, u32 scan, u64 frames, const std::function<void(const LeafEntry &)> &fn) {
    u64 next = 0;
    r.directory().visit({kind, group, scan, 0}, {kind, group, scan, UINT64_MAX}, [&](const LeafEntry &e) {
        const BlockDetail d = BlockDetail::decode(e.detail);
        if (e.key.ordinal != next || d.frame_count > frames - next) fail(USS_ERR_CORRUPT_DIRECTORY, "第 " + std::to_string(next) + " 帧处的数据块不连续");
        fn(e);
        next += d.frame_count;
        return true;
    });
    if (next != frames) fail(USS_ERR_CORRUPT_DIRECTORY, "数据块只覆盖到第 " + std::to_string(next) + " 帧");
}

void check_bitmap_zeros(bool ok) {
    if (!ok) fail(USS_ERR_CORRUPT_DATA, "标为缺失的位置带有非零数据");
}

// verified 随进展更新，出错时停在最后可信的帧。
void check_shard(Reader &r, const LeafEntry &e, const GroupDef &g, bool data, u64 &verified) {
    const ShardHead head = r.shard_head(e, g);
    if (!data) return;
    const u64 words = row_words(g.streams), wave = u64(g.samples) * g.elem_size;
    Bytes raw;
    for (auto &c : head.chunks) {
        verified = e.key.ordinal + c.frame_offset;
        if (!c.stored_len) continue; // 空块没有数据；头段已确认其中没有留存的波
        r.read_chunk(e, head, c, g, r.read_range(e, c.rel_offset, c.stored_len), raw);
        for (u32 q = 0; q < c.k_count; ++q)
            for (u32 f = 0; f < c.frame_count; ++f)
                if (!bit_at(head.valid.data(), words, c.frame_offset + f, c.k_start + q)) {
                    const u8 *p = raw.data() + (u64(q) * c.frame_count + f) * wave;
                    check_bitmap_zeros(std::all_of(p, p + wave, [](u8 b) { return b == 0; }));
                }
    }
    verified = e.key.ordinal + head.header.frame_count;
}

void check_zone(Reader &r, const LeafEntry &e, const ScanDef &def, bool data, u64 &verified) {
    const ZoneHead head = r.zone_head(e, def);
    if (!data) return;
    verified = e.key.ordinal;
    ColumnBlock block;
    BlockDetail stats;
    for (u32 i = 0; i < def.columns.size(); ++i) {
        const ColumnDef &c = def.columns[i];
        r.read_zone_column(e, head, c, i, block);
        if (block.mode == kAllNull) continue;
        add_statistics(stats, def, i, block.data, block.valid(), head.frame_count);
        const u64 words = row_words(c.slots), n = head.frame_count, slot_bytes = u64(c.elem_size) * n;
        const u8 limit = c.role == "quality" ? 3 : c.role == "position_source" ? 5 : 255;
        for (u64 q = 0; q < c.slots; ++q)
            for (u32 k = 0; k < c.components; ++k) {
                const u8 *lane = block.data.data() + (q * c.components + k) * slot_bytes;
                for (u64 f = 0; f < n; ++f) {
                    const u8 *p = lane + f * c.elem_size;
                    if (block.valid() && !bit_at(block.valid(), words, f, q)) check_bitmap_zeros(std::all_of(p, p + c.elem_size, [](u8 b) { return b == 0; }));
                    else if (*p > limit) fail(USS_ERR_CORRUPT_DATA, "列“" + c.name + "”含有未定义的取值");
                }
            }
    }
    if (!same_statistics(stats, BlockDetail::decode(e.detail))) fail(USS_ERR_CORRUPT_DIRECTORY, "目录记录的时间、网格或空间范围与列数据不符");
    verified = e.key.ordinal + head.frame_count;
}

struct Json {
    std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc{yyjson_mut_doc_new(nullptr), yyjson_mut_doc_free};
    yyjson_mut_doc *d() const { return doc.get(); }
    yyjson_mut_val *problem(const Problem &p) const {
        yyjson_mut_val *o = yyjson_mut_obj(d());
        yyjson_mut_obj_add_strncpy(d(), o, "where", p.where.data(), p.where.size());
        yyjson_mut_obj_add_str(d(), o, "status", uss_core_error_name(p.status));
        yyjson_mut_obj_add_strncpy(d(), o, "message", p.message.data(), p.message.size());
        return o;
    }
    std::string text() const {
        std::size_t n = 0;
        std::unique_ptr<char, decltype(&std::free)> s(yyjson_mut_write(d(), YYJSON_WRITE_PRETTY_TWO_SPACES, &n), std::free);
        if (!s) fail(USS_ERR_OUT_OF_MEMORY, "无法生成报告");
        return {s.get(), n};
    }
};

std::string hex(const Uuid &u) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) s += '-';
        s += digits[u[i] >> 4];
        s += digits[u[i] & 15];
    }
    return s;
}

// 核对目录全树与各项计数，以及目录引用的对象和页两两不重叠：一段内容只能属于一个对象。
void check_counts(Reader &r, u64 meta_len, Meter &meter) {
    u64 scans = 0, completed = 0, rasters = 0, regions = 0, groups = 0;
    bool has_frames = false;
    std::vector<std::pair<u64, u64>> records; // 起止位置
    auto ordinal = [](const Key &k, u64 expected) {
        if (k.group || k.scan || k.ordinal != expected) fail(USS_ERR_CORRUPT_DIRECTORY, "目录条目的序号不连续");
    };
    r.directory().check_all([&](const LeafEntry &e) {
        const Key &k = e.key;
        meter.tick();
        records.emplace_back(e.object_offset, e.object_offset + kEnvelopeSize + e.payload_len);
        switch (k.kind) {
        case kEntryRegion: ordinal(k, regions++); break;
        case kEntryScanGroup: ordinal(k, groups++); break;
        case kEntryScan: {
            if (k.scan != scans || k.group || k.ordinal) fail(USS_ERR_CORRUPT_DIRECTORY, "Scan 条目的键不连续");
            const ScanDetail d = ScanDetail::decode(e.detail);
            ++scans;
            completed += d.storage_state == kScanCompleted;
            has_frames |= d.n_frames > 0;
            break;
        }
        case kEntryShard:
        case kEntryZone:
            if (k.scan >= r.root().n_scans || (k.kind == kEntryZone && k.group)) fail(USS_ERR_CORRUPT_DIRECTORY, "数据块的键不合法");
            break;
        case kEntryRaster: ordinal(k, rasters++); break;
        default: fail(USS_ERR_CORRUPT_DIRECTORY, "目录含有未知种类的条目 " + std::to_string(k.kind));
        }
    }, [&](u64 page) { records.emplace_back(page, page + kPageSize); });
    const Root &o = r.root();
    if (scans != o.n_scans || completed != o.n_scans_completed || rasters != o.n_rasters || regions != o.n_regions || groups != o.n_scan_groups)
        fail(USS_ERR_CORRUPT_DIRECTORY, "目录条目数与目录根的计数不一致");
    if (r.slot().lifecycle == kSealedWithFailure && !has_frames && !rasters) fail(USS_ERR_CORRUPT_DIRECTORY, "带失败标记封存，却没有任何已提交的数据");
    records.emplace_back(r.root().container_meta_offset, r.root().container_meta_offset + kEnvelopeSize + meta_len);
    std::sort(records.begin(), records.end());
    for (std::size_t i = 1; i < records.size(); ++i)
        if (records[i].first < records[i - 1].second) fail(USS_ERR_CORRUPT_DIRECTORY, "偏移 " + std::to_string(records[i].first) + " 处与前面的对象重叠");
    if (r.slot().file_role == 1 ? rasters != 0 : scans + regions + groups != 0) fail(USS_ERR_CORRUPT_DIRECTORY, "目录内容与文件角色不符");
}

// 两个槽都可用时，应是同一文件的相邻提交；封存后应指向同一个根。
void check_slots(Reader &r) {
    const Slot &s = r.slot();
    if (!r.other_slot()) return;
    const Slot &o = *r.other_slot();
    auto need = [](bool ok, const char *what) { require(ok, USS_ERR_CORRUPT_HEADER, what); };
    need(o.commit_seq + 1 == s.commit_seq, "两个头部槽的序号不相邻");
    need(o.file_role == s.file_role && o.source_file_uuid == s.source_file_uuid && o.created_utc_ns == s.created_utc_ns, "两个头部槽中创建后不变的字段不一致");
    if (s.lifecycle == kLive) return need(o.lifecycle == kLive && o.committed_file_size < s.committed_file_size, "较旧的头部槽已封存，或提交后文件没有变长");
    need(o.root_offset == s.root_offset && o.root_xxh3 == s.root_xxh3 && o.committed_file_size == s.committed_file_size, "封存后两个头部槽没有指向同一个目录根");
    if (o.lifecycle != kLive)
        need(o.lifecycle == s.lifecycle && o.failure_code == s.failure_code && o.source_root_xxh3 == s.source_root_xxh3 &&
                 !((o.optional_features ^ s.optional_features) & kBindsSourceRoot),
             "两个头部槽的封存标记或主文件指纹不一致");
    need(s.commit_seq - r.root().root_seq == (o.lifecycle == kLive ? 1u : 2u), "目录根的序号与封存次数不符");
}

// 核对区域、拼接组与 Scan 之间的引用，以及每个数据块都属于已声明的流组或列。
void check_references(Reader &r, Meter &meter) {
    Catalog all;
    for (u32 i = 0; i < r.root().n_scans; ++i) {
        meter.tick();
        all.add_scan(r.scan(i).def.scan_id, r.scan_detail(i).storage_state == kScanCompleted);
    }
    for (u32 i = 0; i < r.root().n_regions; ++i) {
        meter.tick();
        const RegionDef d = parse_region_definition(r.definition(kEntryRegion, i), USS_ERR_CORRUPT_DATA);
        all.check(d, USS_ERR_CORRUPT_DATA);
        all.regions.insert(d.id);
    }
    for (u32 i = 0; i < r.root().n_scan_groups; ++i) {
        meter.tick();
        const ScanGroupDef d = parse_scan_group_definition(r.definition(kEntryScanGroup, i), USS_ERR_CORRUPT_DATA);
        all.check(d, USS_ERR_CORRUPT_DATA);
        all.groups.insert(d.id);
    }
    for (u32 i = 0; i < r.root().n_scans; ++i) all.check(r.scan(i).def, i, USS_ERR_CORRUPT_DATA);
    std::unordered_set<std::string> ids;
    for (u32 i = 0; i < r.root().n_rasters; ++i) {
        meter.tick();
        if (!ids.insert(r.raster(i)->head.def.id).second) fail(USS_ERR_CORRUPT_DATA, "raster_id 重复");
    }
    r.directory().visit({kEntryShard, 0, 0, 0}, {kEntryZone, UINT16_MAX, UINT32_MAX, UINT64_MAX}, [&](const LeafEntry &e) {
        meter.tick();
        const ScanDef &def = r.scan(e.key.scan).def;
        if (e.key.kind == kEntryShard ? e.key.group >= def.groups.size() : def.columns.empty()) fail(USS_ERR_CORRUPT_DIRECTORY, "有数据块不属于任何已声明的流组或列");
        return true;
    });
}

void check_raster(Reader &r, const Reader::RasterView &v, Meter &meter) {
    const RasterDef &d = v.head.def;
    const u64 per_plane = u64(d.tile_rows()) * d.tile_cols();
    for (u64 i = 0; i < d.tile_count(); ++i) {
        const u32 plane = u32(i / per_plane);
        const PlaneDef &p = d.planes[plane];
        const Bytes raw = r.read_tile(v.entry, v.head, i);
        meter.add(v.head.tiles[std::size_t(i)].stored_len);
        check_plane_values(d, p, raw, USS_ERR_CORRUPT_DATA);
        if (p.role != "value") continue;
        const Bytes status = r.read_tile(v.entry, v.head, *d.companion(plane, "status") * per_plane + i % per_plane);
        for (std::size_t c = 0; c < raw.size(); ++c)
            if (raw[c] && status[c / p.elem_size % status.size()] != 1) fail(USS_ERR_CORRUPT_DATA, "状态不是“有效”的格带有非零数值");
    }
}

} // namespace

void check_structure(Reader &r) {
    const VerifyProgress silent;
    Meter meter(silent, 0);
    check_slots(r);
    check_counts(r, r.container_meta().size(), meter);
    check_references(r, meter);
    for (u32 i = 0; i < r.root().n_scans; ++i) {
        const ScanDef &def = r.scan(i).def;
        const u64 frames = r.scan_detail(i).n_frames;
        u64 ignored = 0;
        for (u16 g = 0; g < def.groups.size(); ++g)
            walk_blocks(r, kEntryShard, g, i, frames, [&](const LeafEntry &e) { check_shard(r, e, def.groups[g], false, ignored); });
        if (!def.columns.empty()) walk_blocks(r, kEntryZone, 0, i, frames, [&](const LeafEntry &e) { check_zone(r, e, def, false, ignored); });
    }
}

Report verify_file(const std::string &path, uss_open_intent intent, bool structure_only, const VerifyProgress &progress) {
    Reader r(path, intent);
    const Slot &s = r.slot();
    Meter meter(progress, s.committed_file_size);
    Json j;
    yyjson_mut_doc *d = j.d();
    yyjson_mut_val *top = yyjson_mut_obj(d), *errors = yyjson_mut_arr(d), *warnings = yyjson_mut_arr(d), *scans = yyjson_mut_arr(d);
    yyjson_mut_doc_set_root(d, top);
    bool passed = true;
    // 目录损坏时，声明的对象可能成千上万而一个也读不出来；错误到此数为止，报告的大小和耗时就不随声明增长。
    constexpr int kMaxErrors = 1000;
    int problems = 0;
    auto report = [&](const Problem &p) {
        passed = false;
        if (++problems <= kMaxErrors) yyjson_mut_arr_append(errors, j.problem(p));
    };
    // 封存写两个槽；写入中的文件掉电后另一个槽残缺属正常情形，因此只提示。
    const auto &other = r.other_slot();
    if (s.lifecycle != kLive && (!other || other->lifecycle != s.lifecycle || other->root_xxh3 != s.root_xxh3))
        yyjson_mut_arr_add_str(d, warnings, "备用头部槽损坏或没有写完；内容不受影响，但头部已失去冗余");
    else if (s.lifecycle == kLive && s.commit_seq > 1 && !other)
        yyjson_mut_arr_add_str(d, warnings, "另一个头部槽不可用；文件可能在更新头部时中断，也可能是头部损坏");
    if (auto p = attempt("header", [&] { check_slots(r); })) report(*p);
    auto object_bytes = [](const LeafEntry &e) { return kEnvelopeSize + e.payload_len; };
    u64 meta_len = 0;
    if (auto p = attempt("container_meta", [&] { meta_len = r.container_meta().size(); })) report(*p);
    if (auto p = attempt("directory", [&] { check_counts(r, meta_len, meter); })) report(*p);
    else if (auto q = attempt("references", [&] { check_references(r, meter); })) report(*q);

    for (u32 i = 0; i < r.root().n_scans && problems < kMaxErrors; ++i) {
        const std::string where = "scan[" + std::to_string(i) + "]";
        yyjson_mut_val *o = yyjson_mut_arr_add_obj(d, scans);
        yyjson_mut_obj_add_uint(d, o, "scan_index", i);
        std::optional<ScanDetail> detail;
        const ScanView *view = nullptr;
        if (auto p = attempt(where, [&] { detail = r.scan_detail(i); })) report(*p);
        if (auto p = attempt(where + ".definition", [&] { view = &r.scan(i); })) report(*p);
        if (view) {
            yyjson_mut_obj_add_strncpy(d, o, "scan_id", view->def.scan_id.data(), view->def.scan_id.size());
            yyjson_mut_obj_add_strncpy(d, o, "pattern", view->def.pattern_id.data(), view->def.pattern_id.size());
            yyjson_mut_obj_add_bool(d, o, "pattern_checked", view->pattern_check != USS_PATTERN_NOT_CHECKED);
            if (view->pattern_check == USS_PATTERN_INVALID) report({where + ".pattern", USS_ERR_CORRUPT_DATA, view->pattern_error});
        }
        if (detail) {
            static constexpr const char *states[] = {"active", "completed", "cancelled"};
            yyjson_mut_obj_add_str(d, o, "storage_state", states[detail->storage_state]);
            yyjson_mut_obj_add_uint(d, o, "end_status", detail->end_status);
            yyjson_mut_obj_add_uint(d, o, "declared_frames", detail->n_frames);
        } else {
            yyjson_mut_obj_add_null(d, o, "declared_frames");
        }
        std::optional<u64> prefix;
        std::optional<std::pair<u64, Problem>> blocker;
        if (view && detail) {
            const ScanDef &def = view->def;
            prefix = detail->n_frames;
            auto lane = [&](const std::string &name, auto &&walk) {
                u64 verified = 0;
                auto p = attempt(where + "." + name, [&] { walk(verified); });
                if (!p) return;
                report(*p);
                if (!blocker || verified < blocker->first) blocker = {verified, *p};
                *prefix = std::min(*prefix, verified);
            };
            for (u16 g = 0; g < def.groups.size(); ++g)
                lane("group[" + std::to_string(g) + "]", [&](u64 &v) {
                    walk_blocks(r, kEntryShard, g, i, detail->n_frames, [&](const LeafEntry &e) {
                        check_shard(r, e, def.groups[g], !structure_only, v);
                        meter.add(object_bytes(e));
                    });
                });
            if (!def.columns.empty())
                lane("columns", [&](u64 &v) {
                    walk_blocks(r, kEntryZone, 0, i, detail->n_frames, [&](const LeafEntry &e) {
                        check_zone(r, e, def, !structure_only, v);
                        meter.add(object_bytes(e));
                    });
                });
        }
        if (prefix && !structure_only) yyjson_mut_obj_add_uint(d, o, "verified_prefix", *prefix);
        else yyjson_mut_obj_add_null(d, o, "verified_prefix");
        if (blocker) {
            yyjson_mut_val *b = j.problem(blocker->second);
            if (!structure_only) yyjson_mut_obj_add_uint(d, b, "frame", blocker->first);
            yyjson_mut_obj_add_val(d, o, "first_blocker", b);
        }
    }

    yyjson_mut_val *rasters = yyjson_mut_arr(d);
    std::unordered_set<u64> seen;
    for (u32 i = 0; i < r.root().n_rasters && problems < kMaxErrors; ++i) {
        yyjson_mut_val *o = yyjson_mut_arr_add_obj(d, rasters);
        yyjson_mut_obj_add_uint(d, o, "raster_index", i);
        const auto p = attempt("raster[" + std::to_string(i) + "]", [&] {
            if (!seen.insert(r.raster_entry(i).object_offset).second) fail(USS_ERR_CORRUPT_DIRECTORY, "与前面的派生图指向同一个对象");
            const Reader::RasterPtr v = r.raster(i);
            const std::string &id = v->head.def.id;
            yyjson_mut_obj_add_strncpy(d, o, "raster_id", id.data(), id.size());
            if (!structure_only) check_raster(r, *v, meter); // 边读边计入各瓦片
            else meter.add(object_bytes(v->entry));
        });
        yyjson_mut_obj_add_bool(d, o, "passed", !p);
        if (p) report(*p);
    }

    meter.finish();

    if (problems >= kMaxErrors) yyjson_mut_arr_add_str(d, warnings, "错误过多，只列出前 1000 个，其余内容没有继续检查");

    static constexpr const char *lifecycles[] = {"live", "sealed", "sealed_with_failure"};
    yyjson_mut_obj_add_bool(d, top, "passed", passed);
    yyjson_mut_obj_add_str(d, top, "checked", structure_only ? "structure" : "all_data");
    yyjson_mut_obj_add_strcpy(d, top, "file_uuid", hex(s.file_uuid).c_str());
    yyjson_mut_obj_add_uint(d, top, "file_role", s.file_role);
    yyjson_mut_obj_add_str(d, top, "lifecycle", lifecycles[s.lifecycle]);
    yyjson_mut_obj_add_int(d, top, "failure_code", s.failure_code);
    yyjson_mut_obj_add_uint(d, top, "commit_seq", s.commit_seq);
    yyjson_mut_obj_add_uint(d, top, "committed_file_size", s.committed_file_size);
    yyjson_mut_obj_add_val(d, top, "scans", scans);
    if (s.file_role == 2) yyjson_mut_obj_add_val(d, top, "rasters", rasters);
    yyjson_mut_obj_add_val(d, top, "errors", errors);
    yyjson_mut_obj_add_val(d, top, "warnings", warnings);
    return {passed, j.text()};
}

void repair_seal(const std::string &path, i32 failure_code) {
    File f(path, File::Mode::ReadWrite);
    f.lock_writer();
    Reader r(path, USS_OPEN_RECOVER_READONLY);
    const Slot chosen = r.slot();
    auto write = [&](const Slot &s) {
        f.write_all((s.commit_seq - 1) % 2 * kSlotSize, s.encode().data(), kSlotSize);
        f.sync();
    };
    if (chosen.lifecycle == kLive) {
        check_structure(r);
        bool any = r.root().n_rasters > 0;
        for (u32 i = 0; i < r.root().n_scans && !any; ++i) any = r.scan_detail(i).n_frames > 0;
        if (!any) fail(USS_ERR_INVALID_STATE, "文件里没有任何已提交的数据");
    } else {
        check_slots(r);
    }
    // 选中的槽可能只在系统缓存里：同步曾经失败的页会被当作已写好，再同步也不会补写。
    // 先原样重写它并落盘，再动另一个槽，磁盘上才始终有一个完整的最新提交。
    write(chosen);
    Slot s = chosen;
    if (chosen.lifecycle == kLive) {
        s.lifecycle = kSealedWithFailure;
        s.failure_code = failure_code;
        s.writer_version = writer_version();
        for (int i = 0; i < 2; ++i) {
            s.commit_seq += 1;
            s.committed_utc_ns = utc_now_ns();
            write(s);
        }
        return;
    }
    // 已封存：封存状态不变，只补齐备用槽。根的序号加 1、加 2 分别是第一次和第二次封存写入。
    if (r.other_slot() && r.other_slot()->lifecycle == chosen.lifecycle) s = *r.other_slot();
    else s.commit_seq = 2 * r.root().root_seq + 3 - chosen.commit_seq;
    write(s);
}

} // namespace uss
