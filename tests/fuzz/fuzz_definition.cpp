// 模糊测试：各种 JSON 定义的解析与校验。首字节选择种类；Scan 的公共与专属定义之间用一个 0 字节隔开。
#include "raster.hpp"

using namespace uss;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!size) return 0;
    const std::string_view text(reinterpret_cast<const char *>(data) + 1, size - 1);
    try {
        switch (data[0] % 5) {
        case 0: {
            const auto cut = text.find('\0');
            const ScanDef d = parse_public_definition(text.substr(0, cut), USS_ERR_INVALID_DEFINITION);
            u32 streams = 0;
            for (auto &g : d.groups) {
                if (!g.streams || !g.samples || g.first_stream != streams || !g.frame_bytes()) __builtin_trap();
                streams += g.streams;
            }
            for (auto &c : d.columns)
                if (!c.slots || !c.components || !c.frame_bytes()) __builtin_trap();
            if (streams != d.total_streams || d.groups.empty()) __builtin_trap();
            check_pattern_definition(d, cut == text.npos ? std::string_view{} : text.substr(cut + 1), USS_ERR_INVALID_DEFINITION);
            break;
        }
        case 1: parse_region_definition(text, USS_ERR_INVALID_DEFINITION); break;
        case 2: parse_scan_group_definition(text, USS_ERR_INVALID_DEFINITION); break;
        case 3: {
            const RasterDef d = parse_raster_definition(text, USS_ERR_INVALID_DEFINITION);
            if (!d.tile_count() || tile_rect(d, d.tile_count() - 1).plane != d.planes.size() - 1) __builtin_trap();
            break;
        }
        default: check_container_meta(text, USS_ERR_INVALID_DEFINITION);
        }
    } catch (const Error &e) {
        if (e.status != USS_ERR_INVALID_DEFINITION) __builtin_trap();
    }
    return 0;
}
