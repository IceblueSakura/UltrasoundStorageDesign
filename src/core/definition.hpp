// Scan 公共定义与内置 Pattern 的解析和校验。
#pragma once
#include "common.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace uss {

u32 dtype_size(uss_dtype t);
bool dtype_is_float(uss_dtype t);

struct GroupDef {
    std::string name;
    uss_dtype dtype = USS_U8;
    u32 elem_size = 1;
    u32 streams = 0;      // K_g
    u32 first_stream = 0; // 全局流号
    u32 samples = 0;      // S_g
    std::vector<u32> stream_event; // 规则写法时为空
    u32 per_event = 0;             // 规则写法时非 0

    u64 frame_bytes() const { return u64(streams) * samples * elem_size; }
};

struct ColumnDef {
    std::string name;
    std::string role;
    uss_dtype dtype = USS_U8;
    u32 elem_size = 1;
    u32 components = 1;
    uss_scope scope = USS_SCOPE_FRAME;
    u32 slots = 1;
    bool nullable = false;

    u64 frame_bytes() const { return u64(slots) * components * elem_size; }
};

struct ScanDef {
    std::string scan_id;
    std::string pattern_id;
    u32 pattern_major = 0, pattern_minor = 0;
    u32 events = 0;
    u32 total_streams = 0;
    std::vector<GroupDef> groups;
    std::vector<ColumnDef> columns;
    std::optional<u32> time_column, cell_column, xyz_column; // 目录统计所用的列
    std::optional<u32> cell_role_column;
    std::vector<std::string> region_refs;
    struct Target { std::string scan_id; std::optional<u32> scan_index; };
    std::vector<Target> targets; // 复检所指的 Scan；没有序号的在别的文件里
};

// 定义不成立时抛出 err（写入时为 INVALID_DEFINITION，读取时为 CORRUPT_DATA）。
ScanDef parse_public_definition(std::string_view public_json, uss_status err);
// 校验专属定义；不认识该采集类型时返回 false。
bool check_pattern_definition(const ScanDef &def, std::string_view pattern_json, uss_status err);

struct RegionDef {
    u32 index = 0;
    std::string id;
};
struct ScanGroupDef {
    u32 index = 0;
    std::string id;
    std::vector<std::string> region_refs;
    std::vector<std::pair<u32, std::string>> members;
};
RegionDef parse_region_definition(std::string_view json, uss_status err);
ScanGroupDef parse_scan_group_definition(std::string_view json, uss_status err);

// 文件里已有的区域、拼接组与 Scan；写端用来检查新定义，核验时用来检查全部引用。
struct Catalog {
    struct Scan { std::string id; bool completed = false; };
    std::unordered_set<std::string> regions, groups;
    std::vector<Scan> scans;
    std::unordered_map<std::string, u32> first_scan; // 标识最早出现在哪个 Scan

    void add_scan(const std::string &id, bool completed);

    void check(const RegionDef &r, uss_status err) const;
    void check(const ScanGroupDef &g, uss_status err) const;
    void check(const ScanDef &d, u32 scan_index, uss_status err) const;
};

struct PlaneDef {
    std::string name, role;
    uss_dtype dtype = USS_U8;
    u32 elem_size = 1, components = 1;
    std::optional<u32> of; // 只适用于哪个数值平面
    static constexpr std::size_t kCompanions = 5;
    std::array<std::optional<u32>, kCompanions> companions; // 数值平面各自对应的状态与来源平面，解析时填好
};

struct RasterDef {
    std::string id;
    std::vector<std::pair<u32, std::string>> sources;
    std::vector<u32> source_order; // 来源的 scan_index，升序
    u32 height = 0, width = 0, tile_height = 0, tile_width = 0;
    std::vector<PlaneDef> planes;

    u32 tile_rows() const { return (height - 1) / tile_height + 1; }
    u32 tile_cols() const { return (width - 1) / tile_width + 1; }
    u64 tile_count() const { return u64(planes.size()) * tile_rows() * tile_cols(); }
    bool has_source(u32 scan) const { return std::binary_search(source_order.begin(), source_order.end(), scan); }
    // 适用于某个数值平面的状态或来源平面。
    std::optional<u32> companion(u32 value_plane, std::string_view role) const;
};
RasterDef parse_raster_definition(std::string_view json, uss_status err);

void check_container_meta(std::string_view json, uss_status err);

} // namespace uss
