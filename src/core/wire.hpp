// 磁盘上的定长结构与 Record 信封，字段位置见 docs/WIRE_FORMAT.md。
#pragma once
#include "common.hpp"
#include "os_io.hpp"

#include <compare>
#include <optional>

namespace uss {

// 格式尚未冻结，只认完全相同的版本。
inline constexpr u16 kFormatMajor = 0, kFormatMinor = 1;

inline constexpr u64 kSlotSize = 4096;
inline constexpr u64 kHeaderSize = 2 * kSlotSize;
inline constexpr u64 kEnvelopeSize = 32;
inline constexpr u64 kPageSize = 4096;
inline constexpr u64 kPagePayload = kPageSize - kEnvelopeSize;
inline constexpr u64 kRootPayload = 96;
inline constexpr u64 kShardAlign = 4096;
inline constexpr u64 kMaxJson = 64ull << 20;
inline constexpr u64 kMaxHead = 256ull << 20;
#if defined(USS_FUZZING)
inline constexpr u64 kMaxBlockRaw = 16ull << 20; // 免得时间都花在清零内存上
#else
inline constexpr u64 kMaxBlockRaw = 1ull << 30; // 单个 Shard 或列区
#endif
inline constexpr u64 kMaxSubchunkRaw = 16ull << 20;

enum RecordType : u16 {
    kContainerMeta = 0x0010,
    kRegionDef = 0x0011,
    kScanGroupDef = 0x0012,
    kScanDef = 0x0020,
    kWaveShard = 0x0030,
    kColumnZone = 0x0031,
    kRaster = 0x0040,
    kRoot = 0x0050,
    kIndexPage = 0x0051,
};

// optional_features 的位：旁路绑定了主文件的内容指纹。
inline constexpr u64 kBindsSourceRoot = 1;

enum Lifecycle : u8 { kLive = 0, kSealed = 1, kSealedWithFailure = 2 };

struct Slot {
    u8 file_role = 1;
    u8 lifecycle = kLive;
    u64 commit_seq = 0;
    Uuid file_uuid{};
    Uuid source_file_uuid{};
    u64 required_features = 0;
    u64 optional_features = 0;
    u64 committed_file_size = 0;
    u64 root_offset = 0;
    u64 root_xxh3 = 0;
    u64 source_root_xxh3 = 0;
    i64 created_utc_ns = 0;
    i64 committed_utc_ns = 0;
    i32 failure_code = 0;
    std::array<char, 32> writer_version{};
    u16 format_major = kFormatMajor;
    u16 format_minor = kFormatMinor;

    std::array<u8, kSlotSize> encode() const;
};

// 读两个槽并选出权威槽。live 为真时，对可能正在改写的槽重读几次。
// 选定的槽若声明了超过物理长度的内容，按文件被截断报错，不退回旧提交。
Slot read_authoritative_slot(const File &file, bool live, std::optional<Slot> *other = nullptr);

struct Envelope {
    u16 type = 0;
    u16 flags = 0;
    u64 payload_len = 0;
    u64 payload_xxh3 = 0;
    u64 header_xxh3 = 0;

    static constexpr u16 kSegmented = 1;
    std::array<u8, kEnvelopeSize> encode(); // 同时算出 header_xxh3
    static Envelope decode(ByteView bytes, uss_status on_error);
};

struct Key {
    u16 kind = 0;
    u16 group = 0;
    u32 scan = 0;
    u64 ordinal = 0;
    auto operator<=>(const Key &) const = default;
};

enum EntryKind : u16 {
    kEntryRegion = 1,
    kEntryScanGroup = 2,
    kEntryScan = 3,
    kEntryShard = 4,
    kEntryZone = 5,
    kEntryRaster = 6,
};

inline constexpr std::size_t kDetailSize = 88;

struct LeafEntry {
    Key key;
    u64 object_offset = 0;
    u64 payload_len = 0;
    u64 header_xxh3 = 0;
    std::array<u8, kDetailSize> detail{};
};

enum ScanState : u8 { kScanActive = 0, kScanCompleted = 1, kScanCancelled = 2 };

struct ScanDetail {
    u64 n_frames = 0;
    u8 storage_state = kScanActive;
    u8 end_status = USS_END_IN_PROGRESS;
    i32 end_reason_code = 0;
    std::array<u8, kDetailSize> encode() const;
    static ScanDetail decode(const std::array<u8, kDetailSize> &d);
};

// Shard 与列区共用前三项；统计只对列区有意义。
struct BlockDetail {
    static constexpr u32 kHasTime = 1, kHasCell = 2, kHasXyz = 4;
    u32 frame_count = 0;
    u32 head_len = 0;
    u64 head_xxh3 = 0;
    u32 flags = 0;
    i64 time_min = 0, time_max = 0;
    std::array<i32, 3> cell_min{}, cell_max{};
    std::array<float, 3> xyz_min{}, xyz_max{};
    std::array<u8, kDetailSize> encode() const;
    static BlockDetail decode(const std::array<u8, kDetailSize> &d);
};

struct Root {
    Uuid file_uuid{};
    u64 root_seq = 0;
    u64 page_offset = 0;
    u64 page_xxh3 = 0;
    u64 container_meta_offset = 0;
    u64 container_meta_header_xxh3 = 0;
    u64 entry_count = 0;
    u32 n_regions = 0;
    u32 n_scan_groups = 0;
    u32 n_scans = 0;
    u32 n_scans_completed = 0;
    i32 active_scan = -1;
    u32 n_rasters = 0;

    std::array<u8, kRootPayload> encode() const;
    static Root decode(ByteView payload);
};

struct ShardHeader {
    u32 scan = 0;
    u16 group = 0;
    u8 codec = 0;
    u8 elem_size = 0;
    u64 frame_start = 0;
    u32 frame_count = 0;
    u32 subchunk_count = 0;
    u32 valid_off = 0;
};
inline constexpr u64 kShardHeaderSize = 32;

struct SubChunk {
    u32 rel_offset = 0;
    u32 stored_len = 0;
    u32 raw_len = 0;
    u32 frame_offset = 0;
    u32 frame_count = 0;
    u16 k_start = 0;
    u16 k_count = 0;
    u64 xxh3 = 0;
};
inline constexpr u64 kSubChunkSize = 32;

struct ZoneColumn {
    u16 column = 0;
    u8 codec = 0;
    u8 valid_mode = 0;
    u8 valid_codec = 0;
    u32 data_off = 0, data_len = 0, data_raw = 0;
    u32 valid_off = 0, valid_len = 0, valid_raw = 0;
    u64 data_xxh3 = 0, valid_xxh3 = 0;
};
inline constexpr u64 kZoneHeaderSize = 32;
inline constexpr u64 kZoneColumnSize = 48;
enum ValidMode : u8 { kAllValid = 0, kBitmap = 1, kAllNull = 2 };

inline constexpr u64 row_words(u64 slots) { return (slots + 31) / 32; }

} // namespace uss
