// C 接口：参数检查、异常转换和线程内错误说明。
#include "uss_core.h"
#include "verify.hpp"
#include "writer.hpp"

#include <algorithm>
#include <new>

struct uss_writer { uss::Writer impl; };
struct uss_reader { uss::Reader impl; };
struct uss_report { uss::Report impl; };

namespace {

using namespace uss;

thread_local std::string last_error;

template <class F> uss_status call(F &&body) noexcept {
    try {
        last_error.clear();
        body();
        return USS_OK;
    } catch (const Error &e) {
        try { last_error = e.what(); } catch (...) {}
        return e.status;
    } catch (const std::bad_alloc &) {
        try { last_error = "内存不足"; } catch (...) {}
        return USS_ERR_OUT_OF_MEMORY;
    } catch (const std::exception &e) {
        try { last_error = std::string("内部错误：") + e.what(); } catch (...) {}
        return USS_ERR_INTERNAL;
    } catch (...) {
        return USS_ERR_INTERNAL;
    }
}

void arg(bool ok, const char *what) { require(ok, USS_ERR_INVALID_ARGUMENT, what); }
template <class T> void sized(const T *p, const char *what) {
    arg(p != nullptr, what);
    arg(p->struct_size == sizeof(T), "struct_size 与本库的结构长度不符：头文件和库不配套");
}
void flags(u32 given, u32 known) { require(!(given & ~known), USS_ERR_UNSUPPORTED_FLAG, "含有本库不认识的标志位"); }
std::string_view text(const char *p, u64 n) {
    arg(p || !n, "字符串指针为空但长度不为 0");
    require(n <= kMaxJson, USS_ERR_OUT_OF_RANGE, "JSON 超过 64 MiB");
    return {p ? p : "", std::size_t(n)};
}
void copy_name(char *dst, std::size_t cap, const std::string &s) {
    std::memset(dst, 0, cap);
    std::memcpy(dst, s.data(), std::min(s.size(), cap - 1));
}
uss_open_intent intent_of(u32 v) {
    arg(v <= USS_OPEN_RECOVER_READONLY, "未知的打开意图");
    return uss_open_intent(v);
}
std::span<u8> buffer(void *p, u64 n) {
    arg(p || !n, "目标缓冲为空但长度不为 0");
    return {static_cast<u8 *>(p), std::size_t(n)};
}
u64 bitmap_words(const u32 *p, u64 bytes) {
    arg(p || !bytes, "位图缓冲为空但长度不为 0");
    arg(bytes % 4 == 0, "位图缓冲长度应为 4 的倍数");
    return bytes / 4;
}

std::pair<std::string_view, Uuid> creation(const uss_writer_options *o) {
    std::string_view meta;
    Uuid uuid{};
    if (o) {
        sized(o, "选项为空");
        flags(o->flags, 0);
        meta = text(o->container_meta_json, o->container_meta_len);
        std::copy_n(o->file_uuid, 16, uuid.begin());
    }
    return {meta, uuid};
}

} // namespace

extern "C" {

const char *uss_core_version(void) { return USS_VERSION; }

const char *uss_core_error_name(uss_status s) {
    switch (s) {
    case USS_OK: return "OK";
    case USS_ERR_INVALID_ARGUMENT: return "INVALID_ARGUMENT";
    case USS_ERR_UNSUPPORTED_FLAG: return "UNSUPPORTED_FLAG";
    case USS_ERR_INVALID_STATE: return "INVALID_STATE";
    case USS_ERR_INVALID_DEFINITION: return "INVALID_DEFINITION";
    case USS_ERR_NOT_FOUND: return "NOT_FOUND";
    case USS_ERR_OUT_OF_MEMORY: return "OUT_OF_MEMORY";
    case USS_ERR_CANCELLED: return "CANCELLED";
    case USS_ERR_INTERNAL: return "INTERNAL";
    case USS_ERR_OUT_OF_RANGE: return "OUT_OF_RANGE";
    case USS_ERR_BUFFER_TOO_SMALL: return "BUFFER_TOO_SMALL";
    case USS_ERR_EXCEEDS_STAGING_BUDGET: return "EXCEEDS_STAGING_BUDGET";
    case USS_ERR_IO: return "IO";
    case USS_ERR_ALREADY_EXISTS: return "ALREADY_EXISTS";
    case USS_ERR_LOCKED: return "LOCKED";
    case USS_ERR_NO_SPACE: return "NO_SPACE";
    case USS_ERR_FILE_NOT_FOUND: return "FILE_NOT_FOUND";
    case USS_ERR_UNSUPPORTED_VERSION: return "UNSUPPORTED_VERSION";
    case USS_ERR_UNSUPPORTED_FEATURE: return "UNSUPPORTED_FEATURE";
    case USS_ERR_UNSUPPORTED_PATTERN: return "UNSUPPORTED_PATTERN";
    case USS_ERR_NOT_SEALED: return "NOT_SEALED";
    case USS_ERR_SIDECAR_MISMATCH: return "SIDECAR_MISMATCH";
    case USS_ERR_CORRUPT_HEADER: return "CORRUPT_HEADER";
    case USS_ERR_CORRUPT_DIRECTORY: return "CORRUPT_DIRECTORY";
    case USS_ERR_CORRUPT_DATA: return "CORRUPT_DATA";
    default: return "UNKNOWN";
    }
}

const char *uss_core_last_error(void) { return last_error.c_str(); }

/* 写入 */

uss_status uss_core_writer_create(const char *path, const uss_writer_options *o, uss_writer **out) {
    return call([&] {
        arg(path && out, "路径和输出指针不能为空");
        *out = nullptr;
        auto [meta, uuid] = creation(o);
        *out = new uss_writer{Writer(path, meta, uuid)};
    });
}
uss_status uss_core_sidecar_create(const char *path, const char *source, const uss_writer_options *o, uss_writer **out) {
    return call([&] {
        arg(path && source && out, "路径和输出指针不能为空");
        *out = nullptr;
        auto [meta, uuid] = creation(o);
        *out = new uss_writer{Writer(path, source, meta, uuid)};
    });
}

uss_status uss_core_writer_add_region(uss_writer *w, const char *json, uint64_t len, uint32_t *out) {
    return call([&] {
        arg(w, "写者为空");
        const u32 i = w->impl.add_region(text(json, len));
        if (out) *out = i;
    });
}
uss_status uss_core_writer_add_scan_group(uss_writer *w, const char *json, uint64_t len, uint32_t *out) {
    return call([&] {
        arg(w, "写者为空");
        const u32 i = w->impl.add_scan_group(text(json, len));
        if (out) *out = i;
    });
}
uss_status uss_core_writer_add_raster(uss_writer *w, const char *json, uint64_t len, const uss_input *planes, uint32_t n, uint32_t compression, uint32_t *out) {
    return call([&] {
        arg(w && (planes || !n), "参数不能为空");
        arg(compression <= USS_COMPRESS_NONE, "未知的压缩方式");
        const u32 i = w->impl.add_raster(text(json, len), {planes, n}, uss_compression(compression));
        if (out) *out = i;
    });
}

uss_status uss_core_writer_begin_scan(uss_writer *w, const uss_scan_options *o, uint32_t *out) {
    return call([&] {
        arg(w, "写者为空");
        sized(o, "选项为空");
        flags(o->flags, USS_SCAN_STRICT_MISSING);
        arg(o->compression <= USS_COMPRESS_NONE, "未知的压缩方式");
        ScanOptions s;
        s.public_json = text(o->public_json, o->public_len);
        s.pattern_json = text(o->pattern_json, o->pattern_len);
        s.compression = uss_compression(o->compression);
        s.subchunk_bytes = o->subchunk_bytes;
        s.shard_bytes = o->shard_bytes;
        s.stream_tile = o->stream_tile;
        s.zone_frames = o->zone_frames;
        s.strict_missing = o->flags & USS_SCAN_STRICT_MISSING;
        const u32 index = w->impl.begin_scan(s);
        if (out) *out = index;
    });
}

uss_status uss_core_writer_append(uss_writer *w, const uss_batch *b) {
    return call([&] {
        arg(w, "写者为空");
        sized(b, "批次为空");
        arg((b->groups || !b->group_count) && (b->columns || !b->column_count), "输入数组为空");
        w->impl.append(b->frame_count, {b->groups, b->group_count}, {b->columns, b->column_count});
    });
}

uss_status uss_core_writer_flush(uss_writer *w) {
    return call([&] { arg(w, "写者为空"), w->impl.flush(); });
}
uss_status uss_core_writer_complete_scan(uss_writer *w, uint32_t end, int32_t reason) {
    return call([&] { arg(w, "写者为空"), w->impl.complete_scan(end, reason); });
}
uss_status uss_core_writer_cancel_empty_scan(uss_writer *w, int32_t reason) {
    return call([&] { arg(w, "写者为空"), w->impl.cancel_empty_scan(reason); });
}
uss_status uss_core_writer_seal(uss_writer *w) {
    return call([&] { arg(w, "写者为空"), w->impl.seal(); });
}
uss_status uss_core_writer_seal_with_failure(uss_writer *w, int32_t code) {
    return call([&] { arg(w, "写者为空"), w->impl.seal_with_failure(code); });
}
uss_status uss_core_writer_progress(const uss_writer *w, uss_writer_progress *o) {
    return call([&] {
        arg(w, "写者为空");
        sized(o, "输出为空");
        w->impl.progress(*o);
    });
}
uss_status uss_core_writer_close(uss_writer *w) {
    std::unique_ptr<uss_writer> owned(w);
    return call([&] {
        if (owned) owned->impl.close();
    });
}

/* 读取 */

uss_status uss_core_reader_open(const char *path, uint32_t intent, uss_reader **out) {
    return call([&] {
        arg(path && out, "路径和输出指针不能为空");
        *out = nullptr;
        *out = new uss_reader{Reader(path, intent_of(intent))};
    });
}
uss_status uss_core_reader_refresh(uss_reader *r, int32_t *changed) {
    return call([&] {
        arg(r, "读者为空");
        const bool c = r->impl.refresh();
        if (changed) *changed = c;
    });
}
void uss_core_reader_close(uss_reader *r) { delete r; }

uss_status uss_core_reader_file_info(uss_reader *r, uss_file_info *o) {
    return call([&] {
        arg(r, "读者为空");
        sized(o, "输出为空");
        const Slot &s = r->impl.slot();
        const Root &t = r->impl.root();
        o->lifecycle = s.lifecycle;
        o->file_role = s.file_role;
        o->failure_code = s.failure_code;
        std::copy(s.file_uuid.begin(), s.file_uuid.end(), o->file_uuid);
        std::copy(s.source_file_uuid.begin(), s.source_file_uuid.end(), o->source_file_uuid);
        o->commit_seq = s.commit_seq;
        o->committed_file_size = s.committed_file_size;
        o->root_xxh3 = s.root_xxh3;
        o->created_utc_ns = s.created_utc_ns;
        o->committed_utc_ns = s.committed_utc_ns;
        o->region_count = t.n_regions;
        o->scan_group_count = t.n_scan_groups;
        o->scan_count = t.n_scans;
        o->completed_scan_count = t.n_scans_completed;
        o->active_scan = t.active_scan;
        o->raster_count = t.n_rasters;
        o->binds_source_content = (s.optional_features & kBindsSourceRoot) != 0;
        o->format_major = s.format_major;
        o->format_minor = s.format_minor;
        std::copy(s.writer_version.begin(), s.writer_version.end() - 1, o->writer_version);
        o->writer_version[sizeof o->writer_version - 1] = 0;
    });
}

uss_status uss_core_reader_scan_info(uss_reader *r, uint32_t scan, uss_scan_info *o) {
    return call([&] {
        arg(r, "读者为空");
        sized(o, "输出为空");
        const ScanDetail d = r->impl.scan_detail(scan);
        const ScanView &view = r->impl.scan(scan);
        const ScanDef &def = view.def;
        o->storage_state = d.storage_state;
        o->end_status = d.end_status;
        o->end_reason_code = d.end_reason_code;
        o->frame_count = d.n_frames;
        o->event_count = def.events;
        o->group_count = u32(def.groups.size());
        o->stream_count = def.total_streams;
        o->column_count = u32(def.columns.size());
        o->pattern_check = u32(view.pattern_check);
    });
}

uss_status uss_core_reader_group_info(uss_reader *r, uint32_t scan, uint32_t group, uss_group_info *o) {
    return call([&] {
        arg(r, "读者为空");
        sized(o, "输出为空");
        const ScanDef &def = r->impl.scan(scan).def;
        require(group < def.groups.size(), USS_ERR_NOT_FOUND, "没有这个流组");
        const GroupDef &g = def.groups[group];
        o->dtype = g.dtype;
        o->element_size = g.elem_size;
        o->stream_count = g.streams;
        o->first_stream = g.first_stream;
        o->sample_count = g.samples;
    });
}

uss_status uss_core_reader_column_info(uss_reader *r, uint32_t scan, uint32_t column, uss_column_info *o) {
    return call([&] {
        arg(r, "读者为空");
        sized(o, "输出为空");
        const ScanDef &def = r->impl.scan(scan).def;
        require(column < def.columns.size(), USS_ERR_NOT_FOUND, "没有这一列");
        const ColumnDef &c = def.columns[column];
        o->dtype = c.dtype;
        o->element_size = c.elem_size;
        o->components = c.components;
        o->scope = c.scope;
        o->slot_count = c.slots;
        o->nullable = c.nullable;
        copy_name(o->name, sizeof o->name, c.name);
        copy_name(o->role, sizeof o->role, c.role);
    });
}

uss_status uss_core_reader_find_column(uss_reader *r, uint32_t scan, const char *name, uint32_t *out) {
    return call([&] {
        arg(r && name && out, "参数不能为空");
        auto &cols = r->impl.scan(scan).def.columns;
        auto it = std::find_if(cols.begin(), cols.end(), [&](const ColumnDef &c) { return c.name == name; });
        require(it != cols.end(), USS_ERR_NOT_FOUND, "没有这个名称的列");
        *out = u32(it - cols.begin());
    });
}

uss_status uss_core_reader_json(uss_reader *r, uint32_t kind, uint32_t index, char *buf, uint64_t cap, uint64_t *out_len) {
    return call([&] {
        arg(r && out_len, "参数不能为空");
        const std::string *s = nullptr;
        std::string local;
        Reader::RasterPtr held;
        switch (kind) {
        case USS_JSON_CONTAINER_META: s = &r->impl.container_meta(); break;
        case USS_JSON_SCAN_PUBLIC: s = &r->impl.scan(index).public_json; break;
        case USS_JSON_SCAN_PATTERN: s = &r->impl.scan(index).pattern_json; break;
        case USS_JSON_REGION: s = &(local = r->impl.definition(kEntryRegion, index)); break;
        case USS_JSON_SCAN_GROUP: s = &(local = r->impl.definition(kEntryScanGroup, index)); break;
        case USS_JSON_RASTER: held = r->impl.raster(index), s = &held->head.json; break;
        default: arg(false, "未知的 JSON 种类");
        }
        *out_len = s->size();
        if (!buf) return;
        require(cap >= s->size(), USS_ERR_BUFFER_TOO_SMALL, "缓冲不足，所需长度已写入 out_len");
        std::copy(s->begin(), s->end(), buf);
    });
}

uss_status uss_core_reader_read_waves(uss_reader *r, const uss_wave_request *q, void *data, uint64_t len, uint32_t *valid, uint64_t valid_len) {
    return call([&] {
        arg(r, "读者为空");
        sized(q, "请求为空");
        flags(q->flags, USS_READ_STREAMING_NO_ROLLBACK);
        WaveRequest w{q->scan, q->group, q->frame_indices, q->frame_start, q->frame_count, q->stream_start, q->stream_count,
                      q->sample_start, q->sample_count, q->staging_budget, bool(q->flags & USS_READ_STREAMING_NO_ROLLBACK)};
        r->impl.read_waves(w, buffer(data, len), valid, bitmap_words(valid, valid_len));
    });
}

uss_status uss_core_reader_read_column(uss_reader *r, uint32_t scan, uint32_t column, uint64_t start, uint64_t count,
                                       void *data, uint64_t len, uint32_t *valid, uint64_t valid_len) {
    return call([&] {
        arg(r, "读者为空");
        r->impl.read_column(scan, column, start, count, buffer(data, len), valid, bitmap_words(valid, valid_len));
    });
}

uss_status uss_core_reader_query_cells(uss_reader *r, uint32_t scan, const int32_t lo[3], const int32_t hi[3],
                                       uss_cell_hit *hits, uint64_t cap, uint64_t *out) {
    return call([&] {
        arg(r && lo && hi && out, "参数不能为空");
        std::vector<uss_cell_hit> found;
        u64 n = 0;
        r->impl.query_cells(scan, lo, hi, [&](u64 frame, u32 slot) {
            if (hits && n < cap) found.push_back({frame, slot, 0});
            ++n;
        });
        *out = n;
        if (!hits) return;
        require(n <= cap, USS_ERR_BUFFER_TOO_SMALL, "缓冲不足，所需数量已写入 out_count");
        std::copy(found.begin(), found.end(), hits);
    });
}

/* 派生图 */

uss_status uss_core_reader_match_sidecar(uss_reader *m, uss_reader *s) {
    return call([&] {
        arg(m && s, "读者为空");
        const Slot &a = m->impl.slot(), &b = s->impl.slot();
        require(a.file_role == 1 && b.file_role == 2 && b.source_file_uuid == a.file_uuid, USS_ERR_SIDECAR_MISMATCH, "旁路不属于这个主文件");
        if (b.optional_features & kBindsSourceRoot)
            require(a.lifecycle != kLive && b.source_root_xxh3 == a.root_xxh3, USS_ERR_SIDECAR_MISMATCH, "旁路绑定的内容指纹与主文件不符");
    });
}
uss_status uss_core_reader_raster_info(uss_reader *r, uint32_t raster, uss_raster_info *o) {
    return call([&] {
        arg(r, "读者为空");
        sized(o, "输出为空");
        const Reader::RasterPtr held = r->impl.raster(raster);
        const RasterDef &d = held->head.def;
        o->plane_count = u32(d.planes.size());
        o->height = d.height;
        o->width = d.width;
        o->tile_height = d.tile_height;
        o->tile_width = d.tile_width;
    });
}
uss_status uss_core_reader_find_raster(uss_reader *r, const char *id, uint32_t *out) {
    return call([&] {
        arg(r && id && out, "参数不能为空");
        *out = r->impl.find_raster(id);
    });
}
uss_status uss_core_reader_plane_info(uss_reader *r, uint32_t raster, uint32_t plane, uss_plane_info *o) {
    return call([&] {
        arg(r, "读者为空");
        sized(o, "输出为空");
        const Reader::RasterPtr held = r->impl.raster(raster);
        const RasterDef &d = held->head.def;
        require(plane < d.planes.size(), USS_ERR_NOT_FOUND, "没有这个平面");
        const PlaneDef &p = d.planes[plane];
        o->dtype = p.dtype;
        o->element_size = p.elem_size;
        o->components = p.components;
        o->of = p.of ? i32(*p.of) : -1;
        copy_name(o->name, sizeof o->name, p.name);
        copy_name(o->role, sizeof o->role, p.role);
    });
}
uss_status uss_core_reader_read_plane(uss_reader *r, uint32_t raster, uint32_t plane, uint32_t row, uint32_t rows, uint32_t col, uint32_t cols, void *data, uint64_t len) {
    return call([&] {
        arg(r, "读者为空");
        r->impl.read_plane(raster, plane, row, rows, col, cols, buffer(data, len));
    });
}

/* 核验 */

uss_status uss_core_verify_file(const char *path, const uss_verify_options *o, uss_report **out) {
    return call([&] {
        arg(path && out, "路径和输出指针不能为空");
        *out = nullptr;
        uss_verify_options v{};
        if (o) {
            sized(o, "选项为空");
            v = *o;
        }
        flags(v.flags, USS_VERIFY_STRUCTURE_ONLY);
        VerifyProgress progress;
        if (v.progress) progress = [&v](u64 done, u64 total) { return v.progress(v.progress_user, done, total) == 0; };
        *out = new uss_report{verify_file(path, intent_of(v.intent), v.flags & USS_VERIFY_STRUCTURE_ONLY, progress)};
    });
}
int32_t uss_core_report_passed(const uss_report *r) { return r && r->impl.passed; }
const char *uss_core_report_json(const uss_report *r) { return r ? r->impl.json.c_str() : ""; }
void uss_core_report_free(uss_report *r) { delete r; }

uss_status uss_core_repair_seal(const char *path, int32_t code) {
    return call([&] { arg(path, "路径为空"), repair_seal(path, code); });
}

} // extern "C"
