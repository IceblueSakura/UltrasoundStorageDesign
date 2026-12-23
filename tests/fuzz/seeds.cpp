// 生成模糊测试的初始样本。与被测代码同样以恒为 0 的摘要构建，写出的文件因此能被它读取。
#define DOCTEST_CONFIG_DISABLE
#include "../core/support.hpp"

#include <cstdio>

using namespace uss;
using namespace uss::test;

namespace {

std::filesystem::path root;

void save(const char *target, const std::string &name, ByteView b) {
    std::filesystem::create_directories(root / target);
    write_all((root / target / name).string(), b);
}
void save_text(const std::string &name, char kind, const std::string &text) {
    const std::string all = kind + text;
    save("definition", name, bytes_of(all));
}

std::string file(const std::string &name) {
    std::filesystem::create_directories(root / "file");
    const std::string p = (root / "file" / name).string();
    std::filesystem::remove(p);
    return p;
}

const std::string kRasterJson = R"({"raster_id":"C1","source_scans":[{"scan_index":0,"scan_id":"S1"}],
 "layout":{"type":"grid","height":9,"width":7,"tile_height":4,"tile_width":4,"crs_ref":"w","row_axis":{"name":"V","origin":0,"step":0.5,"unit":"mm"},
 "col_axis":{"name":"U","origin":0,"step":0.5,"unit":"mm"}},
 "planes":[{"name":"amp","role":"value","dtype":"f32","unit":"percent_fsh","quantity_kind":"amplitude"},{"name":"st","role":"status","dtype":"u8"},
 {"name":"fr","role":"source_frame","dtype":"u64"},{"name":"k","role":"source_stream","dtype":"u32","of":"amp"}]})";
const std::string kRegionJson = R"({"region_index":0,"region_id":"R0","name":"上表面"})";
const std::string kGroupJson = R"({"group_index":0,"group_id":"G0","role":"custom","members":[{"scan_index":0,"scan_id":"S1"}],"region_refs":["R0"]})";

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) return std::fputs("用法：uss_fuzz_seeds <目录>\n", stderr), 2;
    root = argv[1];
    const Sample small = single_element("S1", {{"i16", 1, 24}}), wide = single_element("S2", {{"f32", 3, 5}, {"u8", 2, 9}});
    const Input a = Input::make(small, 40, 1), b = Input::make(wide, 24, 2);
    int n = 0;
    for (auto c : {USS_COMPRESS_LZ4, USS_COMPRESS_ZSTD, USS_COMPRESS_NONE}) {
        const std::string p = file("sealed" + std::to_string(n++));
        Writer w(p, R"({"producer":{"system_name":"t"}})", {});
        w.add_region(kRegionJson);
        w.begin_scan(options(small, c));
        a.append_to(w, 0, 7); // 各块的起点与帧数取互不相同的值，便于改写时把同一个数的几处一起找出来
        w.flush();
        a.append_to(w, 7, 12);
        w.flush();
        a.append_to(w, 19, 21);
        w.complete_scan(USS_END_USER_STOP, 3);
        w.add_scan_group(kGroupJson);
        w.seal();
    }
    {
        Writer w(file("many"), "", {});
        ScanOptions o = options(wide);
        o.shard_bytes = 200, o.subchunk_bytes = 60, o.stream_tile = 2, o.zone_frames = 3;
        w.begin_scan(o);
        b.append_to(w, 0, 24);
        w.complete_scan(USS_END_NORMAL, 0);
        w.begin_scan(options(small));
        w.cancel_empty_scan(9);
        w.flush();
    }
    {
        Writer w(file("live"), "", {});
        w.begin_scan(options(small));
        a.append_to(w, 0, 5);
        w.flush();
        a.append_to(w, 5, 11);
        w.flush();
    }
    {
        const std::string source = file("source");
        {
            Writer w(source, "", {});
            w.begin_scan(options(small));
            a.append_to(w, 0, 40);
            w.complete_scan(USS_END_NORMAL, 0);
            w.seal();
        }
        const RasterDef d = parse_raster_definition(kRasterJson, USS_ERR_INVALID_DEFINITION);
        std::vector<Bytes> data;
        std::vector<uss_input> planes;
        for (auto &p : d.planes) {
            Bytes x(std::size_t(u64(d.height) * d.width * p.elem_size), p.role == "status" ? 1 : 0);
            if (p.dtype == USS_F32)
                for (std::size_t i = 0; i < x.size(); i += 4) store<float>(x.data() + i, float(i) + 1);
            data.push_back(std::move(x));
        }
        for (auto &x : data) planes.push_back({x.data(), x.size(), nullptr, 0});
        for (auto [name, c] : {std::pair{"sidecar", USS_COMPRESS_LZ4}, {"sidecar-none", USS_COMPRESS_NONE}}) {
            Writer w(file(name), source, "", {});
            w.add_raster(kRasterJson, planes, c);
            w.seal();
        }
    }
    save_text("single", 0, small.public_json + '\0' + small.pattern_json);
    save_text("wide", 0, wide.public_json + '\0' + wide.pattern_json);
    save_text("region", 1, kRegionJson);
    save_text("group", 2, kGroupJson);
    save_text("raster", 3, kRasterJson);
    save_text("meta", 4, R"({"producer":{"system_name":"t"},"time_anchor":{"utc_ns":1,"mono_ns":2}})");
    for (u8 c = 0; c < 5; ++c)
        for (u8 e = 0; e < 4; ++e) {
            static constexpr u8 codecs[] = {kCodecNone, kCodecBitLz4, kCodecBitZstd, kCodecDeltaLz4, kCodecDeltaZstd};
            Bytes raw(std::size_t(96) << e);
            for (std::size_t i = 0; i < raw.size(); ++i) raw[i] = u8(i / 7);
            const Bytes stored = encode_block(codecs[c], raw, 1u << e, 24);
            Bytes x = {c, e, 24, 0, 96, 0};
            x.insert(x.end(), stored.begin(), stored.end());
            save("codec", std::to_string(c) + "-" + std::to_string(e), x);
        }
    // 字典：样例里出现过的全部键和取值，供 JSON 目标拼接。
    std::unordered_set<std::string> words;
    for (const std::string &s : {small.public_json, small.pattern_json, wide.public_json, kRasterJson, kRegionJson, kGroupJson})
        for (std::size_t from = s.find('"'); from != s.npos;) {
            const std::size_t to = s.find('"', from + 1);
            words.insert(s.substr(from, to - from + 1));
            from = s.find('"', to + 1);
        }
    std::ofstream dict(root / "json.dict");
    for (const std::string &w : words) {
        dict << '"';
        for (const char ch : w) {
            if (ch == '"') dict << "\\\"";
            else if (static_cast<unsigned char>(ch) < 0x80) dict << ch;
            else {
                char hex[5];
                std::snprintf(hex, sizeof hex, "\\x%02X", static_cast<unsigned char>(ch));
                dict << hex;
            }
        }
        dict << "\"\n";
    }
    return 0;
}
