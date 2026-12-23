#include "support.hpp"

using namespace uss;
using namespace uss::test;

namespace {
uss_status parse_status(const std::string &pub, const std::string &pat) {
    return status_of([&] { check_pattern_definition(parse_public_definition(pub, USS_ERR_INVALID_DEFINITION), pat, USS_ERR_INVALID_DEFINITION); });
}
} // namespace

TEST_SUITE("definition") {
    TEST_CASE("合法定义解析出流号与列") {
        const Sample s = single_element("S1", {{"i16", 2, 100}, {"f32", 1, 8}});
        const ScanDef d = parse_public_definition(s.public_json, USS_ERR_INVALID_DEFINITION);
        CHECK(d.total_streams == 3);
        CHECK(d.groups[1].first_stream == 2);
        CHECK(d.columns[2].slots == 3);
        CHECK(check_pattern_definition(d, s.pattern_json, USS_ERR_INVALID_DEFINITION));
        CHECK(d.cell_column == 1u);
    }

    TEST_CASE("不成立的公共定义被拒绝") {
        const Sample s = single_element("S1", {{"i16", 1, 100}});
        const std::pair<const char *, const char *> cases[] = {
            {R"("scan_id":"S1")", R"("scan_id":"S1","scan_id":"S2")"},
            {R"("retention":"full_wave")", R"("retention":"rf_gate")"},
            {R"("sample_count":100)", R"("sample_count":0)"},
            {R"("sample_interval_ns":10)", R"("sample_interval_ns":0)"},
            {R"("adc_effective_bits":14)", R"("adc_effective_bits":17)"},
            {R"("adc_bit_alignment":"lsb")", R"("adc_bit_alignment":"none")"},
            {R"("amplitude_scale":1)", R"("amplitude_scale":0)"},
            {R"("amplitude_scale_mode":"linear")", R"("amplitude_scale_mode":"log_db")"},
            {R"("event":0)", R"("event":1)"},
            {R"("name":"cell")", R"("name":"t")"},
            {R"("role":"quality")", R"("role":"qualty")"},
            {R"("role":"timestamp_mono_ns","dtype":"i64")", R"("role":"timestamp_mono_ns","dtype":"i32")"},
            {R"("time":"t")", R"("time":"cell")"},
            {R"("amplitude_unit":"raw_counts")", R"("amplitude_unit":"raw_counts","compression_mode":"peak_hold")"},
            {R"("amplitude_unit":"raw_counts")", R"("amplitude_unit":"raw_counts","adc_sample_rate_hz":0)"},
            {R"("version":"1.0")", R"("version":"1")"},
            {R"("id":"uss.single-element")", R"("id":"USS")"},
        };
        CHECK(parse_status(s.public_json, s.pattern_json) == USS_OK);
        for (auto &[from, to] : cases) CHECK_MESSAGE(parse_status(replaced(s.public_json, from, to), s.pattern_json) == USS_ERR_INVALID_DEFINITION, to);
        const char *const decimated = R"("amplitude_unit":"raw_counts","compression_mode":"peak_hold","adc_sample_rate_hz":100e6)";
        CHECK(parse_status(replaced(s.public_json, R"("amplitude_unit":"raw_counts")", decimated), s.pattern_json) == USS_OK);
    }

    TEST_CASE("专属定义须与公共定义逐项对应") {
        const Sample s = single_element("S1", {{"i16", 2, 100}});
        CHECK(parse_status(s.public_json, replaced(s.pattern_json, R"({"rx_probe_id":"P0","rx_channel_id":1})", "")) == USS_ERR_INVALID_DEFINITION);
        CHECK(parse_status(s.public_json, replaced(s.pattern_json, R"(,{"rx_probe_id":"P0","rx_channel_id":1})", "")) == USS_ERR_INVALID_DEFINITION);
        CHECK(parse_status(s.public_json, replaced(s.pattern_json, R"("tx_probe_id":"P0")", R"("tx_probe_id":"P9")")) == USS_ERR_INVALID_DEFINITION);
        CHECK(parse_status(s.public_json, "") == USS_ERR_INVALID_DEFINITION);
    }

    TEST_CASE("相控阵：延迟与阵元等长、法则存在") {
        std::string pub = replaced(single_element("S1", {{"i16", 1, 16}}).public_json, "uss.single-element", "uss.phased-array");
        const std::string pat = R"({"array_probes":[{"probe_id":"A","element_count":4,"topology":"linear_1d","origin_convention":"array_center"}],
          "focal_laws":[{"law_id":"L","tx_probe_id":"A","rx_probe_id":"A","tx_elements":[0,1],"tx_delays_ns":[0,5],"rx_elements":[2,3],"rx_delays_ns":[0,5]}],
          "events":[{"tx_focal_law_id":"L"}],"streams":[[{"rx_focal_law_id":"L"}]]})";
        CHECK(parse_status(pub, pat) == USS_OK);
        for (auto [from, to] : {std::pair{"[0,5]", "[0]"}, {"[0,5]", "[0,-5]"}, {"[0,1]", "[0,4]"}, {"[0,1]", "[1,1]"},
                                {R"("rx_focal_law_id":"L")", R"("rx_focal_law_id":"M")"}, {R"("rx_probe_id":"A")", R"("rx_probe_id":"B")"}})
            CHECK_MESSAGE(parse_status(pub, replaced(pat, from, to)) == USS_ERR_INVALID_DEFINITION, to);
    }

    TEST_CASE("不认识的采集类型仍可解析公共部分") {
        const Sample s = single_element("S1", {{"i16", 1, 16}});
        const ScanDef d = parse_public_definition(replaced(s.public_json, "uss.single-element", "com.example.x"), USS_ERR_INVALID_DEFINITION);
        CHECK(!check_pattern_definition(d, "", USS_ERR_INVALID_DEFINITION));
        CHECK(d.groups.size() == 1);
        CHECK(parse_status(replaced(s.public_json, R"("version":"1.0")", R"("version":"2.0")"), "") == USS_OK);
    }

    TEST_CASE("元素极多的数组：内存与 JSON 本身的大小相当") {
        // 每项若另建带路径的对象，三千万项就要数 GiB，超过测试进程的内存上限。
        std::string zeros(60'000'000, '0');
        for (std::size_t i = 1; i < zeros.size(); i += 2) zeros[i] = ',';
        zeros.back() = ' ';
        const std::string json = R"({"region_index":0,"region_id":"R","bounds":{"unit":"mm","min":[)" + zeros + R"(],"max":[0]}})";
        CHECK(status_of([&] { parse_region_definition(json, USS_ERR_INVALID_DEFINITION); }) == USS_ERR_INVALID_DEFINITION);
    }

    TEST_CASE("数万个平面的派生图定义：各平面的状态与来源对应正确") {
        constexpr u32 pairs = 30000;
        std::string planes = R"({"name":"f","role":"source_frame","dtype":"u64"})";
        for (u32 i = 0; i < pairs; ++i) {
            const std::string n = std::to_string(i);
            planes += R"(,{"name":"v)" + n + R"(","role":"value","dtype":"u8","unit":"x","quantity_kind":"k"},{"name":"s)" + n + R"(","role":"status","dtype":"u8","of":"v)" + n + "\"}";
        }
        const RasterDef d = parse_raster_definition(R"({"raster_id":"C","source_scans":[{"scan_index":0,"scan_id":"S"}],"layout":{"type":"grid","height":1,"width":1,
          "tile_height":1,"tile_width":1,"crs_ref":"w","row_axis":{"name":"V","origin":0,"step":1,"unit":"mm"},"col_axis":{"name":"U","origin":0,"step":1,"unit":"mm"}},
          "planes":[)" + planes + "]}", USS_ERR_INVALID_DEFINITION);
        bool right = true;
        for (u32 i = 0; i < pairs; ++i) right &= d.companion(1 + 2 * i, "status") == 2 + 2 * i && d.companion(1 + 2 * i, "source_frame") == 0u && !d.companion(1 + 2 * i, "source_stream");
        CHECK(right);
    }

    TEST_CASE("JSON 最多嵌套 64 层，只数对象和数组") {
        auto status = [](int levels, const std::string &innermost) {
            const std::string json = R"({"a":)" + std::string(std::size_t(levels - 1), '[') + innermost + std::string(std::size_t(levels - 1), ']') + "}";
            return status_of([&] { check_container_meta(json, USS_ERR_INVALID_DEFINITION); });
        };
        for (const char *innermost : {"", "1"}) {
            CHECK(status(64, innermost) == USS_OK);
            CHECK(status(65, innermost) == USS_ERR_INVALID_DEFINITION);
        }
    }
}
