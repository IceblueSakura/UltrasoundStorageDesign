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
            {R"("version":"1.0")", R"("version":"1")"},
            {R"("id":"uss.single-element")", R"("id":"USS")"},
        };
        CHECK(parse_status(s.public_json, s.pattern_json) == USS_OK);
        for (auto &[from, to] : cases) CHECK_MESSAGE(parse_status(replaced(s.public_json, from, to), s.pattern_json) == USS_ERR_INVALID_DEFINITION, to);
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

    TEST_CASE("嵌套过深的 JSON 被拒绝") {
        std::string deep = R"({"a":)" + std::string(100, '[') + std::string(100, ']') + "}";
        CHECK(status_of([&] { check_container_meta(deep, USS_ERR_INVALID_DEFINITION); }) == USS_ERR_INVALID_DEFINITION);
    }
}
