// 只读访问：选定一个提交后按需读取目录、定义、波形和列。
#pragma once
#include "blocks.hpp"
#include "codec.hpp"
#include "directory.hpp"
#include "raster.hpp"

namespace uss {

struct ScanView {
    ScanDef def;
    std::string public_json, pattern_json;
    uss_pattern_check pattern_check = USS_PATTERN_NOT_CHECKED;
    std::string pattern_error;
};

struct WaveRequest {
    u32 scan = 0, group = 0;
    const u64 *frame_indices = nullptr;
    u64 frame_start = 0, frame_count = 0;
    u32 stream_start = 0, stream_count = 0, sample_start = 0, sample_count = 0;
    u64 staging_budget = 0;
    bool streaming = false;
};

class Reader {
public:
    static constexpr u64 kDefaultBudget = 128ull << 20;

    Reader(const std::string &path, uss_open_intent intent);
    Reader(const Reader &) = delete; // 目录持有本对象内文件句柄的地址
    Reader &operator=(const Reader &) = delete;
    bool refresh();

    const Slot &slot() const { return view_.slot; }
    const Root &root() const { return view_.root; }
    // 打开时另一个槽的内容；为空表示它损坏或从未写过。
    const std::optional<Slot> &other_slot() const { return other_slot_; }
    const std::string &container_meta();
    ScanDetail scan_detail(u32 scan);
    const ScanView &scan(u32 scan);

    std::string definition(u16 kind, u32 index); // 区域或拼接组的 JSON
    struct RasterView {
        LeafEntry entry;
        RasterHead head;
    };
    using RasterPtr = std::shared_ptr<const RasterView>;
    RasterPtr raster(u32 index);
    LeafEntry raster_entry(u32 index);
    u32 find_raster(std::string_view id);
    // 输出排列为 [行][列][分量]。
    void read_plane(u32 raster, u32 plane, u32 row, u32 rows, u32 col, u32 cols, std::span<u8> out);

    void read_waves(const WaveRequest &q, std::span<u8> out, u32 *valid, u64 valid_words);
    void read_column(u32 scan, u32 column, u64 frame_start, u64 frame_count, std::span<u8> out, u32 *valid, u64 valid_words);
    // 命中按帧、流升序交给 hit。
    void query_cells(u32 scan, const i32 lo[3], const i32 hi[3], const std::function<void(u64 frame, u32 slot)> &hit);

    // 以下供核验使用。
    DirectoryReader &directory() { return view_.directory; }
    Bytes read_object(const LeafEntry &e, u16 type) const;
    RasterHead raster_head(const LeafEntry &e) const;
    Bytes read_tile(const LeafEntry &e, const RasterHead &head, u64 i) const;
    ShardHead shard_head(const LeafEntry &e, const GroupDef &g) const;
    ZoneHead zone_head(const LeafEntry &e, const ScanDef &def) const;
    // 读出并校验一个子块；全缺失的子块得到全 0。
    void read_chunk(const LeafEntry &e, const ShardHead &head, const SubChunk &c, const GroupDef &g, ByteView stored, Bytes &raw) const;
    Bytes read_range(const LeafEntry &e, u64 rel, u64 len) const;
    void read_zone_column(const LeafEntry &e, const ZoneHead &head, const ColumnDef &c, u32 index, ColumnBlock &out) const;

private:
    struct View {
        Slot slot;
        Root root;
        DirectoryReader directory;
    };
    View load_view(const Slot &slot) const;
    Bytes read_head(const LeafEntry &e, u16 type, const BlockDetail &d) const;
    LeafEntry block_at(u16 kind, u16 group, u32 scan, u64 frame, u64 n_frames);

    File file_;
    uss_open_intent intent_;
    View view_;
    std::optional<Slot> other_slot_;
    std::optional<std::string> meta_;
    // 定义一经写入不再改变，刷新后仍可用。
    std::unordered_map<u32, ScanView> scans_;
    // 最近用过的派生图头段在前。一个头段可达 256 MiB，因此按总大小限制，至少保留一个。
    static constexpr u64 kCachedHeads = 64ull << 20;
    std::list<std::pair<u32, RasterPtr>> rasters_;
};

} // namespace uss
