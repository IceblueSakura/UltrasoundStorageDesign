// 采集写入：接收帧、分块编码、追加对象和提交。状态与失败语义见 docs/SDK_CONTRACT.md。
#pragma once
#include "blocks.hpp"
#include "codec.hpp"
#include "directory.hpp"
#include "raster.hpp"

#include <memory>

namespace uss {

class Reader;

struct ScanOptions {
    std::string_view public_json, pattern_json;
    uss_compression compression = USS_COMPRESS_LZ4;
    u32 subchunk_bytes = 0, shard_bytes = 0, stream_tile = 0, zone_frames = 0; // 0 取默认值
    bool strict_missing = false;
    bool allow_unchecked_pattern = false; // 仅供格式测试，不经 C 接口开放
};

class Writer {
public:
    Writer(const std::string &path, std::string_view container_meta, Uuid uuid);
    // 旁路：来源的身份直接从主文件读取。新建或封存旁路时主文件已封存，就另绑定其内容指纹。
    Writer(const std::string &path, const std::string &source_path, std::string_view container_meta, Uuid uuid);
    ~Writer();

    u32 add_region(std::string_view json);
    u32 add_scan_group(std::string_view json);
    u32 add_raster(std::string_view json, std::span<const uss_input> planes, uss_compression compression);
    u32 begin_scan(const ScanOptions &options);
    void append(u64 frames, std::span<const uss_input> groups, std::span<const uss_input> columns);
    void flush();
    void complete_scan(u32 end_status, i32 reason);
    void cancel_empty_scan(i32 reason);
    void seal();
    void seal_with_failure(i32 code);
    void close();
    void progress(uss_writer_progress &out) const;

private:
    // 一个流组或一列尚未写出的帧，按输入顺序 [帧][…] 存放。
    struct Buffer {
        Bytes data;
        std::vector<u32> valid;
        u64 frame_start = 0;
        u32 frames = 0;
    };
    struct Layout {
        u32 tile = 0, sub_frames = 0, shard_frames = 0;
    };
    struct ActiveScan {
        ScanDef def;
        LeafEntry entry;
        std::vector<Layout> layouts;
        std::vector<Buffer> waves, columns;
        u32 zone_frames = 0;
        u32 compression = 0; // Codec 的低 4 位
        bool strict_missing = false;
    };

    u8 codec_for(uss_dtype t) const;
    void validate(u64 frames, std::span<const uss_input> groups, std::span<const uss_input> columns) const;
    void write_shard(u32 group);
    void write_zone();
    void write_buffers();
    void finish_scan(u8 storage_state, u8 end_status, i32 reason);

    void create(const std::string &path, std::string_view container_meta, Uuid uuid);
    void bind_source_content();
    u32 add_definition(u16 type, u16 kind, std::string_view json, const std::string &id, std::unordered_set<std::string> &ids, u32 &count);
    bool sidecar() const { return slot_.file_role == 2; }
    LeafEntry append_record(u16 type, u16 flags, Bytes &record, u64 align);
    void commit();
    void publish(Slot next);
    void publish_seal(u8 lifecycle, i32 code);
    template <class F> void guarded(F &&body);
    void require_state(uss_writer_state s, const char *what) const;

    File file_;
    u64 tail_ = kHeaderSize;
    Slot slot_;
    Root root_;
    DirectoryBuilder directory_;
    Catalog catalog_;
    std::unordered_set<std::string> raster_ids_;
    std::unique_ptr<Reader> source_; // 仅旁路：主文件
    std::optional<ActiveScan> scan_;
    bool dirty_ = false;                // 存在尚未提交的变化
    bool has_content_ = false;          // 文件里有已提交的帧或派生图
    uss_writer_state state_ = USS_WRITER_IDLE;
    uss_publish_state publish_ = USS_PUBLISH_DONE;
    i32 last_scan_ = -1;
    u64 accepted_ = 0, committed_ = 0;
};

i64 utc_now_ns();
Uuid random_uuid();
std::array<char, 32> writer_version();

} // namespace uss
