#include "definition.hpp"
#include "wire.hpp"

#include <yyjson.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace uss {
namespace {

constexpr int kMaxDepth = 64;

using Doc = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;

// 带路径的取值助手：出错时能说明是哪个字段。
class Node {
public:
    Node(yyjson_val *v, std::string path, uss_status err) : v_(v), path_(std::move(path)), err_(err) {}

    [[noreturn]] void bad(const std::string &why) const { fail(err_, path_ + "：" + why); }
    bool present() const { return v_ != nullptr && !yyjson_is_null(v_); }
    const std::string &path() const { return path_; }

    Node opt(const char *key) const {
        if (!yyjson_is_obj(v_)) bad("应为对象");
        return Node(yyjson_obj_get(v_, key), path_ + "." + key, err_);
    }
    Node req(const char *key) const {
        Node n = opt(key);
        if (!n.present()) n.bad("缺少必填项");
        return n;
    }
    // 数组逐项访问，不展开成列表：元素个数来自文件，可能有数千万个。
    class Items {
    public:
        class iterator {
        public:
            iterator(const Items *of, yyjson_val *v, std::size_t i) : of_(of), v_(v), i_(i) {}
            Node operator*() const { return Node(v_, of_->path_ + "[" + std::to_string(i_) + "]", of_->err_); }
            iterator &operator++() {
                ++i_;
                v_ = unsafe_yyjson_get_next(v_);
                return *this;
            }
            bool operator!=(const iterator &o) const { return i_ != o.i_; }

        private:
            const Items *of_;
            yyjson_val *v_;
            std::size_t i_;
        };
        Items(yyjson_val *array, std::string path, uss_status err) : array_(array), path_(std::move(path)), err_(err) {}
        std::size_t size() const { return yyjson_arr_size(array_); }
        bool empty() const { return size() == 0; }
        iterator begin() const { return {this, yyjson_arr_get_first(array_), 0}; }
        iterator end() const { return {this, nullptr, size()}; }

    private:
        yyjson_val *array_;
        std::string path_;
        uss_status err_;
    };
    Items items() const {
        if (!yyjson_is_arr(v_)) bad("应为数组");
        return Items(v_, path_, err_);
    }
    bool is_object() const { return yyjson_is_obj(v_); }
    std::string str() const {
        if (!yyjson_is_str(v_) || !yyjson_get_len(v_)) bad("应为非空字符串");
        return {yyjson_get_str(v_), yyjson_get_len(v_)};
    }
    bool boolean() const {
        if (!yyjson_is_bool(v_)) bad("应为 true 或 false");
        return yyjson_get_bool(v_);
    }
    double number() const {
        if (!yyjson_is_num(v_)) bad("应为数字");
        double d = yyjson_get_num(v_);
        if (!std::isfinite(d)) bad("应为有限数");
        return d;
    }
    u32 integer(u32 lo, u32 hi) const {
        if (!yyjson_is_uint(v_)) bad("应为非负整数");
        u64 x = yyjson_get_uint(v_);
        if (x < lo || x > hi) bad("超出范围 " + std::to_string(lo) + "～" + std::to_string(hi));
        return u32(x);
    }
    void uuid() const {
        const std::string s = str();
        bool ok = s.size() == 36;
        for (std::size_t i = 0; ok && i < 36; ++i)
            ok = i == 8 || i == 13 || i == 18 || i == 23 ? s[i] == '-' : (s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f');
        if (!ok) bad("应为小写、带连字符的文件号");
    }
    template <std::size_t N> std::size_t one_of(const char *const (&names)[N]) const {
        std::string s = str();
        for (std::size_t i = 0; i < N; ++i)
            if (s == names[i]) return i;
        bad("取值 \"" + s + "\" 不在允许范围内");
    }

private:
    yyjson_val *v_;
    std::string path_;
    uss_status err_;
};

// depth 是外面已有的层数；只有对象和数组算一层，标量不算。
void check_tree(yyjson_val *v, int depth, uss_status err, const char *what) {
    if (!yyjson_is_ctn(v)) return;
    if (++depth > kMaxDepth) fail(err, std::string(what) + "：JSON 嵌套过深");
    std::size_t i, n;
    yyjson_val *k, *x;
    if (yyjson_is_obj(v)) {
        std::unordered_set<std::string_view> seen;
        yyjson_obj_foreach(v, i, n, k, x) {
            std::string_view key(yyjson_get_str(k), yyjson_get_len(k));
            if (!seen.insert(key).second) fail(err, std::string(what) + "：JSON 有重复键 \"" + std::string(key) + "\"");
            check_tree(x, depth, err, what);
        }
    } else {
        yyjson_arr_foreach(v, i, n, x) check_tree(x, depth, err, what);
    }
}

Doc parse(std::string_view json, uss_status err, const char *what) {
    if (json.size() > (64ull << 20)) fail(err, std::string(what) + "：JSON 超过 64 MiB");
    yyjson_read_err e;
    Doc d(yyjson_read_opts(const_cast<char *>(json.data()), json.size(), YYJSON_READ_NOFLAG, nullptr, &e), yyjson_doc_free);
    if (!d && e.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION) throw std::bad_alloc(); // 不说明内容有误
    if (!d) fail(err, std::string(what) + "：JSON 第 " + std::to_string(e.pos) + " 字节处有误，" + e.msg);
    yyjson_val *root = yyjson_doc_get_root(d.get());
    if (!yyjson_is_obj(root)) fail(err, std::string(what) + "：JSON 顶层应为对象");
    check_tree(root, 0, err, what);
    return d;
}

constexpr const char *kDtypes[] = {"i8", "u8", "i16", "u16", "i32", "u32", "i64", "u64", "f32", "f64"};
uss_dtype parse_dtype(const Node &n) { return uss_dtype(n.one_of(kDtypes) + 1); }

void check_signal(const Node &s, GroupDef &g) {
    g.dtype = parse_dtype(s.req("dtype"));
    if (g.dtype == USS_I64 || g.dtype == USS_U64 || g.dtype == USS_F64) s.req("dtype").bad("波形不支持 64 位样本");
    g.elem_size = dtype_size(g.dtype);
    g.samples = s.req("sample_count").integer(1, UINT32_MAX);
    if (s.req("sample_interval_ns").number() <= 0) s.req("sample_interval_ns").bad("应大于 0");
    s.req("start_delay_ns").number();
    s.req("time_zero_ref").one_of({"trigger", "surface_interface", "wedge_exit", "calibrated_zero"});
    const bool log_db = s.req("signal_representation").one_of({"raw_rf", "rectified_full", "rectified_pos", "rectified_neg_positive",
                                                               "rectified_neg_signed", "analytic_envelope", "log_db"}) == 6;
    const auto align = s.req("adc_bit_alignment").one_of({"none", "lsb", "msb"});
    const u32 bits = s.req("adc_effective_bits").integer(0, 32);
    const bool is_signed = s.req("adc_signed").boolean();
    if (g.dtype == USS_F32) {
        if (bits != 0 || align != 0 || !is_signed) s.bad("f32 的有效位数应为 0，对齐应为 none，adc_signed 应为 true");
    } else if (bits == 0 || bits > g.elem_size * 8 || align == 0) {
        s.bad("整数样本须声明有效位数及 lsb 或 msb 对齐");
    }
    const bool scale_db = s.req("amplitude_scale_mode").one_of({"linear", "log_db"}) == 1;
    if (scale_db != log_db) s.bad("对数标度与 log_db 信号表示必须同时使用");
    if (scale_db) s.req("ref_db").number();
    s.req("raw_zero_offset").number();
    if (s.req("amplitude_scale").number() == 0) s.req("amplitude_scale").bad("不能为 0");
    s.req("amplitude_unit").str();
    if (auto c = s.opt("compression_mode"); c.present() && c.one_of({"none", "decimation", "peak_hold", "min_max"}) == 3 && g.samples % 2)
        s.req("sample_count").bad("min_max 的样本数应为偶数");
    const Node mode = s.opt("compression_mode"), rate = s.opt("adc_sample_rate_hz");
    if (mode.present() && mode.str() != "none") s.req("adc_sample_rate_hz");
    if (rate.present() && rate.number() <= 0) rate.bad("应大于 0");
    auto lo = s.opt("saturation_min_val"), hi = s.opt("saturation_max_val");
    double a = lo.present() ? lo.number() : -INFINITY, b = hi.present() ? hi.number() : INFINITY;
    if (a > b) s.bad("触限下限大于上限");
}

void check_role(const ColumnDef &c, const Node &n) {
    const bool integer = !dtype_is_float(c.dtype);
    auto need = [&](bool ok, const char *why) {
        if (!ok) n.bad("角色 " + c.role + " 要求" + why);
    };
    if (c.role == "timestamp_utc_ns" || c.role == "timestamp_mono_ns") need(c.dtype == USS_I64 && c.components == 1, "单分量 i64");
    else if (c.role == "source_trigger_id") need(integer && c.components == 1, "单分量整数");
    else if (c.role == "gap_before") need(c.dtype == USS_U32 && c.components == 1 && c.scope == USS_SCOPE_FRAME && c.nullable, "按帧记录、可空的单分量 u32");
    else if (c.role == "position_source") need(c.dtype == USS_U8 && c.components == 1 && c.scope == USS_SCOPE_FRAME, "按帧记录的单分量 u8");
    else if (c.role == "cell") need(c.dtype == USS_I32 && c.components <= 3 && c.scope != USS_SCOPE_EVENT, "1～3 分量 i32，按帧或按流记录");
    else if (c.role == "surface_point") need(!integer && c.components == 3, "3 分量浮点数");
    else if (c.role == "interface_tof_ns" || c.role == "window_start_ns") need(!integer && c.components == 1, "单分量浮点数");
    else if (c.role == "quality") need(c.dtype == USS_U8 && c.components == 1 && !c.nullable, "不可空的单分量 u8");
    else if (c.role == "device_status") need(integer, "整数");
    else {
        static const std::set<std::string_view> other{"position", "nominal_position", "region_index", "pass_index", "scan_direction", "scan_velocity", "custom"};
        if (!other.count(c.role)) n.bad("未知的列角色 \"" + c.role + "\"，自定义用途请写 custom");
    }
}

void check_position(const Node &p, const ScanDef &d, const std::unordered_map<std::string, u32> &by_name) {
    auto column = [&](const Node &n) -> const ColumnDef & {
        auto it = by_name.find(n.str());
        if (it == by_name.end()) n.bad("引用了不存在的列");
        const ColumnDef &c = d.columns[it->second];
        if (c.scope != USS_SCOPE_FRAME) n.bad("帧参考位置应引用按帧记录的列");
        return c;
    };
    const auto kind = p.req("kind").one_of({"encoder_counts", "cartesian", "pose_quat", "pose_euler"});
    p.req("crs_ref").str();
    p.req("source").one_of({"unavailable", "hardware_synchronized", "step_and_shoot_verified", "software_timestamp_paired",
                            "planned_trajectory", "order_inferred"});
    if (kind == 0) {
        auto axes = p.req("axes").items();
        if (axes.empty()) p.req("axes").bad("至少要有一个轴");
        for (const Node &a : axes) {
            const auto &c = column(a.req("column"));
            if (dtype_is_float(c.dtype) || c.components != 1) a.req("column").bad("编码器计数应为单分量整数列");
            if (a.req("counts_per_unit").number() == 0) a.req("counts_per_unit").bad("不能为 0");
            a.req("zero_offset_counts").number();
            a.req("unit").str();
        }
        return;
    }
    const auto &c = column(p.req("column"));
    const bool ok = dtype_is_float(c.dtype) && (kind == 1 ? c.components == 2 || c.components == 3 : kind == 2 ? c.components == 7 : c.components == 6);
    if (!ok) p.req("column").bad("列的类型或分量数与位置类型不符");
    p.req("unit").str();
    if (kind >= 2) p.req("transform_direction").str();
    if (kind == 3) {
        p.req("euler_order").str();
        p.req("intrinsic").boolean();
        p.req("angle_unit").one_of({"deg", "rad"});
    }
}

std::unordered_set<std::string> collect_ids(const Node &array, const char *key) {
    std::unordered_set<std::string> ids;
    for (const Node &x : array.items()) {
        Node n = x.req(key);
        if (!ids.insert(n.str()).second) n.bad("标识重复");
    }
    return ids;
}

void check_reference(const std::unordered_set<std::string> &ids, const Node &n) {
    if (!ids.count(n.str())) n.bad("引用了不存在的标识 \"" + n.str() + "\"");
}

// 专属定义的数组须与公共定义逐项对应。
void check_streams(const Node &streams, const ScanDef &d, auto &&each) {
    const auto groups = streams.items();
    if (groups.size() != d.groups.size()) streams.bad("组数与公共定义不一致");
    std::size_t g = 0;
    for (const Node &group : groups) {
        const auto list = group.items();
        if (list.size() != d.groups[g++].streams) group.bad("流数与公共定义不一致");
        for (const Node &s : list) each(s);
    }
}

void check_single_element(const Node &p, const ScanDef &d) {
    auto probes = collect_ids(p.req("probes"), "probe_id");
    auto events = p.req("events").items();
    if (events.size() != d.events) p.req("events").bad("事件数与公共定义不一致");
    for (const Node &e : events) {
        check_reference(probes, e.req("tx_probe_id"));
        e.req("tx_channel_id").integer(0, UINT32_MAX);
    }
    check_streams(p.req("streams"), d, [&](const Node &s) {
        check_reference(probes, s.req("rx_probe_id"));
        s.req("rx_channel_id").integer(0, UINT32_MAX);
        if (auto g = s.opt("gain_db"); g.present()) g.number();
    });
}

void check_phased_array(const Node &p, const ScanDef &d) {
    std::unordered_map<std::string, u32> elements;
    collect_ids(p.req("array_probes"), "probe_id");
    for (const Node &a : p.req("array_probes").items()) {
        elements[a.req("probe_id").str()] = a.req("element_count").integer(1, 65535);
        a.req("topology").one_of({"linear_1d", "matrix_2d", "annular", "custom"});
        a.req("origin_convention").one_of({"element_0_center", "array_center"});
    }
    auto laws = collect_ids(p.req("focal_laws"), "law_id");
    for (const Node &l : p.req("focal_laws").items()) {
        for (const char *side : {"tx", "rx"}) {
            std::string s(side);
            Node probe = l.req((s + "_probe_id").c_str());
            auto it = elements.find(probe.str());
            if (it == elements.end()) probe.bad("引用了不存在的探头");
            Node en = l.req((s + "_elements").c_str()), dn = l.req((s + "_delays_ns").c_str());
            auto es = en.items(), ds = dn.items();
            if (es.empty()) en.bad("至少要有一个阵元");
            if (es.size() != ds.size()) dn.bad("延迟个数应与阵元个数相同");
            std::unordered_set<u32> used;
            for (const Node &e : es)
                if (!used.insert(e.integer(0, it->second - 1)).second) e.bad("阵元重复");
            for (const Node &x : ds)
                if (x.number() < 0) x.bad("延迟不能为负");
        }
    }
    auto events = p.req("events").items();
    if (events.size() != d.events) p.req("events").bad("事件数与公共定义不一致");
    for (const Node &e : events) check_reference(laws, e.req("tx_focal_law_id"));
    check_streams(p.req("streams"), d, [&](const Node &s) { check_reference(laws, s.req("rx_focal_law_id")); });
}

} // namespace

u32 dtype_size(uss_dtype t) {
    static constexpr u32 sizes[] = {0, 1, 1, 2, 2, 4, 4, 8, 8, 4, 8};
    return sizes[t];
}
bool dtype_is_float(uss_dtype t) { return t == USS_F32 || t == USS_F64; }

void check_container_meta(std::string_view json, uss_status err) {
    Doc doc = parse(json, err, "容器元数据");
    const Node from = Node(yyjson_doc_get_root(doc.get()), "容器元数据", err).opt("continuation_of_file_uuid");
    if (from.present()) from.uuid();
}

ScanDef parse_public_definition(std::string_view public_json, uss_status err) {
    Doc doc = parse(public_json, err, "公共定义");
    Node r(yyjson_doc_get_root(doc.get()), "公共定义", err);
    ScanDef d;

    d.scan_id = r.req("scan_id").str();
    if (r.req("retention").str() != "full_wave") r.req("retention").bad("首版只支持 full_wave");

    Node pattern = r.req("pattern");
    d.pattern_id = pattern.req("id").str();
    if (d.pattern_id.size() > 64 ||
        !std::all_of(d.pattern_id.begin(), d.pattern_id.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-'; }))
        pattern.req("id").bad("应为 1～64 个小写字母、数字、点或连字符");
    {
        Node vn = pattern.req("version");
        std::string v = vn.str();
        auto dot = v.find('.');
        auto digits = [](std::string_view s) { return !s.empty() && s.size() <= 5 && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }); };
        if (dot == std::string::npos || !digits(std::string_view(v).substr(0, dot)) || !digits(std::string_view(v).substr(dot + 1))) vn.bad("应写成 主.次");
        d.pattern_major = u32(std::stoul(v.substr(0, dot)));
        d.pattern_minor = u32(std::stoul(v.substr(dot + 1)));
    }

    auto events = r.req("events").items();
    if (events.empty() || events.size() > 65535) r.req("events").bad("应有 1～65535 次发射");
    collect_ids(r.req("events"), "id");
    for (const Node &e : events)
        if (auto t = e.opt("time_offset_ns"); t.present()) t.number();
    d.events = u32(events.size());

    auto groups = r.req("groups").items();
    if (groups.empty() || groups.size() > 65535) r.req("groups").bad("应有 1～65535 个流组");
    u64 streams = 0;
    std::unordered_set<std::string> stream_ids;
    for (const Node &gn : groups) {
        GroupDef g;
        g.name = gn.req("name").str();
        check_signal(gn.req("signal"), g);
        Node sn = gn.req("streams");
        if (sn.is_object()) {
            g.streams = sn.req("count").integer(1, 65535);
            g.per_event = sn.req("per_event").integer(1, 65535);
            if (u64(g.per_event) * d.events != g.streams) sn.bad("count 应等于 per_event 乘以事件数");
        } else {
            auto list = sn.items();
            if (list.empty() || list.size() > 65535) sn.bad("应有 1～65535 路");
            for (const Node &s : list) {
                if (!stream_ids.insert(s.req("id").str()).second) s.req("id").bad("标识重复");
                g.stream_event.push_back(s.req("event").integer(0, d.events - 1));
                if (auto t = s.opt("start_delay_ns"); t.present()) t.number();
            }
            g.streams = u32(list.size());
        }
        if (checked_mul(g.samples, g.elem_size) > (16ull << 20)) gn.req("signal").bad("单条波超过 16 MiB");
        if (g.frame_bytes() > (1ull << 30)) gn.bad("单帧超过 1 GiB");
        g.first_stream = u32(streams);
        streams += g.streams;
        d.groups.push_back(std::move(g));
    }
    if (streams > UINT32_MAX) r.req("groups").bad("总流数过多");
    d.total_streams = u32(streams);

    if (auto refs = r.opt("region_refs"); refs.present())
        for (const Node &x : refs.items()) d.region_refs.push_back(x.str());
    if (auto ts = r.opt("reinspection_targets"); ts.present())
        for (const Node &t : ts.items()) {
            ScanDef::Target target{t.req("target_scan_id").str(), std::nullopt};
            t.req("reason").str();
            const Node index = t.opt("target_scan_index"), file = t.opt("target_file_uuid");
            if (index.present() == file.present()) t.bad("应在文件内序号与目标文件号中恰好给出一项");
            if (index.present()) target.scan_index = index.integer(0, UINT32_MAX);
            else file.uuid();
            d.targets.push_back(std::move(target));
        }

    std::unordered_map<std::string, u32> by_name;
    std::unordered_set<std::string> used_roles;
    const Node column_list = r.opt("columns");
    if (column_list.present() && column_list.items().size() > 65535) column_list.bad("列过多");
    auto add_column = [&](const Node &cn) {
        ColumnDef c;
        c.name = cn.req("name").str();
        if (c.name.size() > 63) cn.req("name").bad("不能超过 63 字节");
        c.role = cn.req("role").str();
        c.dtype = parse_dtype(cn.req("dtype"));
        c.elem_size = dtype_size(c.dtype);
        c.components = cn.req("components").integer(1, 16);
        c.scope = uss_scope(cn.req("scope").one_of({"frame", "event", "stream"}));
        c.slots = c.scope == USS_SCOPE_FRAME ? 1 : c.scope == USS_SCOPE_EVENT ? d.events : d.total_streams;
        c.nullable = cn.req("nullable").boolean();
        if (auto a = cn.opt("at_event"); a.present()) {
            if (c.scope != USS_SCOPE_FRAME) a.bad("只用于按帧记录的列");
            a.integer(0, d.events - 1);
        }
        check_role(c, cn);
        static const std::set<std::string_view> once{"cell", "surface_point", "interface_tof_ns", "window_start_ns", "quality", "gap_before", "position_source"};
        if (once.count(c.role) && !used_roles.insert(c.role).second) cn.bad("角色 " + c.role + " 在一个 Scan 里至多一列");
        if (c.role == "cell") d.cell_role_column = u32(d.columns.size());
        if (!by_name.emplace(c.name, u32(d.columns.size())).second) cn.req("name").bad("列名重复");
        d.columns.push_back(std::move(c));
    };
    if (column_list.present())
        for (const Node &cn : column_list.items()) add_column(cn);
    if (auto p = r.opt("position"); p.present()) check_position(p, d, by_name);
    if (auto c = r.opt("cell"); c.present()) {
        auto it = by_name.find(c.req("column").str());
        if (it == by_name.end() || d.columns[it->second].role != "cell") c.req("column").bad("应引用角色为 cell 的列");
        const auto names = c.req("axis_names").items(), origin = c.req("origin").items(), step = c.req("step").items();
        const u32 n = d.columns[it->second].components;
        if (names.size() != n || origin.size() != n || step.size() != n) c.bad("axis_names、origin、step 的长度应等于该列的分量数");
        for (const Node &x : names) x.str();
        for (const Node &x : origin) x.number();
        for (const Node &x : step)
            if (x.number() == 0) x.bad("不能为 0");
    }
    if (auto z = r.opt("zone_stats"); z.present()) {
        auto pick = [&](const char *key, auto &&ok) -> std::optional<u32> {
            Node n = z.opt(key);
            if (!n.present()) return std::nullopt;
            auto it = by_name.find(n.str());
            if (it == by_name.end() || !ok(d.columns[it->second])) n.bad("列不存在或类型不符");
            return it->second;
        };
        d.time_column = pick("time", [](const ColumnDef &c) { return c.dtype == USS_I64 && c.components == 1; });
        d.cell_column = pick("cell", [](const ColumnDef &c) { return c.dtype == USS_I32 && c.components <= 3; });
        d.xyz_column = pick("xyz", [](const ColumnDef &c) { return dtype_is_float(c.dtype) && c.components == 3; });
    }

    return d;
}

bool check_pattern_definition(const ScanDef &d, std::string_view json, uss_status err) {
    const bool single = d.pattern_id == "uss.single-element", phased = d.pattern_id == "uss.phased-array";
    if (d.pattern_major != 1 || !(single || phased)) {
        if (!json.empty()) parse(json, err, "专属定义");
        return false;
    }
    Doc doc = parse(json, err, "专属定义");
    Node n(yyjson_doc_get_root(doc.get()), "专属定义", err);
    single ? check_single_element(n, d) : check_phased_array(n, d);
    return true;
}

RegionDef parse_region_definition(std::string_view json, uss_status err) {
    Doc doc = parse(json, err, "区域定义");
    Node r(yyjson_doc_get_root(doc.get()), "区域定义", err);
    RegionDef d{r.req("region_index").integer(0, UINT32_MAX), r.req("region_id").str()};
    if (auto b = r.opt("bounds"); b.present()) {
        b.req("unit").str();
        auto lo = b.req("min").items(), hi = b.req("max").items();
        if (lo.empty() || lo.size() > 3 || lo.size() != hi.size()) b.bad("min 与 max 应等长，1～3 个分量");
        auto h = hi.begin();
        for (const Node &l : lo) {
            if (l.number() > (*h).number()) b.bad("下限大于上限");
            ++h;
        }
    }
    return d;
}

ScanGroupDef parse_scan_group_definition(std::string_view json, uss_status err) {
    Doc doc = parse(json, err, "拼接组定义");
    Node r(yyjson_doc_get_root(doc.get()), "拼接组定义", err);
    ScanGroupDef d;
    d.index = r.req("group_index").integer(0, UINT32_MAX);
    d.id = r.req("group_id").str();
    r.req("role").one_of({"stitched_composite", "reinspection_set", "multi_pass_set", "custom"});
    if (auto refs = r.opt("region_refs"); refs.present())
        for (const Node &x : refs.items()) d.region_refs.push_back(x.str());
    std::unordered_set<u32> seen;
    for (const Node &m : r.req("members").items()) {
        const u32 i = m.req("scan_index").integer(0, UINT32_MAX);
        if (!seen.insert(i).second) m.bad("成员重复");
        d.members.emplace_back(i, m.req("scan_id").str());
    }
    if (d.members.empty()) r.req("members").bad("至少要有一个成员");
    return d;
}

namespace {
void need(bool ok, uss_status err, const std::string &message) {
    if (!ok) fail(err, message);
}
} // namespace

void Catalog::check(const RegionDef &r, uss_status err) const {
    need(r.index == regions.size(), err, "区域序号应为 " + std::to_string(regions.size()));
    need(!regions.count(r.id), err, "区域标识 " + r.id + " 重复");
}

void Catalog::check(const ScanGroupDef &g, uss_status err) const {
    need(g.index == groups.size(), err, "拼接组序号应为 " + std::to_string(groups.size()));
    need(!groups.count(g.id), err, "拼接组标识 " + g.id + " 重复");
    for (auto &x : g.region_refs) need(regions.count(x), err, "拼接组 " + g.id + " 引用了未声明的区域 " + x);
    for (auto &[i, id] : g.members)
        need(i < scans.size() && scans[i].completed && scans[i].id == id, err, "拼接组 " + g.id + " 的成员应为已完成的 Scan，且序号与标识相符");
}

void Catalog::check(const ScanDef &d, u32 index, uss_status err) const {
    const auto same = first_scan.find(d.scan_id);
    need(same == first_scan.end() || same->second >= index, err, "scan_id " + d.scan_id + " 与文件内已有的 Scan 重复");
    for (auto &x : d.region_refs) need(regions.count(x), err, "Scan " + d.scan_id + " 引用了未声明的区域 " + x);
    for (auto &t : d.targets)
        need(!t.scan_index || (*t.scan_index < index && scans[*t.scan_index].id == t.scan_id), err, "Scan " + d.scan_id + " 的复检目标应为更早的 Scan，且序号与标识相符");
}

void Catalog::add_scan(const std::string &id, bool completed) {
    first_scan.emplace(id, u32(scans.size()));
    scans.push_back({id, completed});
}

namespace {
constexpr std::array<std::string_view, PlaneDef::kCompanions> kCompanionRoles{"status", "source_frame", "source_stream", "source_scan", "source_flags"};
std::optional<std::size_t> companion_role(std::string_view role) {
    const auto it = std::find(kCompanionRoles.begin(), kCompanionRoles.end(), role);
    return it == kCompanionRoles.end() ? std::nullopt : std::optional(std::size_t(it - kCompanionRoles.begin()));
}
} // namespace

std::optional<u32> RasterDef::companion(u32 value_plane, std::string_view role) const { return planes[value_plane].companions[companion_role(role).value()]; }

RasterDef parse_raster_definition(std::string_view json, uss_status err) {
    Doc doc = parse(json, err, "派生图定义");
    Node r(yyjson_doc_get_root(doc.get()), "派生图定义", err);
    RasterDef d;
    d.id = r.req("raster_id").str();
    std::unordered_set<u32> seen;
    for (const Node &s : r.req("source_scans").items()) {
        const u32 i = s.req("scan_index").integer(0, UINT32_MAX);
        if (!seen.insert(i).second) s.bad("来源重复");
        d.sources.emplace_back(i, s.req("scan_id").str());
        d.source_order.push_back(i);
    }
    std::sort(d.source_order.begin(), d.source_order.end());
    if (d.sources.empty()) r.req("source_scans").bad("至少要有一个来源 Scan");

    Node l = r.req("layout");
    l.req("crs_ref").str();
    const bool points = l.req("type").one_of({"grid", "points"}) == 1;
    auto size = [&](const char *key) { return l.req(key).integer(1, UINT32_MAX); };
    if (points) {
        d.height = size("count"), d.width = 1, d.tile_height = size("tile_points"), d.tile_width = 1;
    } else {
        d.height = size("height"), d.width = size("width"), d.tile_height = size("tile_height"), d.tile_width = size("tile_width");
        for (const char *key : {"row_axis", "col_axis"}) {
            Node a = l.req(key);
            a.req("name").str();
            a.req("unit").str();
            a.req("origin").number();
            if (a.req("step").number() == 0) a.req("step").bad("不能为 0");
        }
    }

    auto planes = r.req("planes").items();
    // 头段不超过 256 MiB，瓦片表每项 32 字节；先用它约束各项，后面的乘法就不会溢出。
    constexpr u64 kMaxTiles = kMaxHead / 32;
    if (planes.empty() || planes.size() > kMaxTiles || u64(d.tile_rows()) * d.tile_cols() > kMaxTiles / planes.size()) r.req("planes").bad("至少一个平面，且瓦片总数不能使头段超过 256 MiB");
    std::unordered_map<std::string, u32> by_name;
    for (const Node &pn : planes) {
        PlaneDef p;
        p.name = pn.req("name").str();
        if (p.name.size() > 63) pn.req("name").bad("不能超过 63 字节");
        p.role = pn.req("role").str();
        p.dtype = parse_dtype(pn.req("dtype"));
        p.elem_size = dtype_size(p.dtype);
        if (auto c = pn.opt("components"); c.present()) p.components = c.integer(1, 16);
        auto fixed = [&](uss_dtype t) {
            if (p.dtype != t || p.components != 1) pn.bad("平面角色 " + p.role + " 的类型或分量数不符");
        };
        if (p.role == "value") pn.req("unit").str(), pn.req("quantity_kind").str();
        else if (p.role == "status" || p.role == "source_flags") fixed(USS_U8);
        else if (p.role == "source_frame") fixed(USS_U64);
        else if (p.role == "source_stream" || p.role == "source_scan") fixed(USS_U32);
        else if (p.role == "coord") {
            if (!points || p.components > 3 || (p.dtype != USS_F32 && p.dtype != USS_F64 && p.dtype != USS_I32)) pn.bad("坐标平面只用于 points，1～3 个 f32、f64 或 i32 分量");
        } else pn.req("role").bad("未知的平面角色");
        const u64 rows = std::min(d.height, d.tile_height), cols = std::min(d.width, d.tile_width);
        if (rows * cols > (16ull << 20) || rows * cols * p.components * p.elem_size > (16ull << 20)) pn.bad("单个瓦片超过 16 MiB");
        if (!by_name.emplace(p.name, u32(d.planes.size())).second) pn.req("name").bad("平面名重复");
        d.planes.push_back(std::move(p));
    }
    std::set<std::pair<std::string_view, i64>> used;
    std::array<std::optional<u32>, PlaneDef::kCompanions> shared; // 没有写 of 的状态与来源平面，适用于全部数值平面
    u32 at = 0;
    for (const Node &pn : planes) {
        const u32 i = at++;
        PlaneDef &p = d.planes[i];
        if (auto of = pn.opt("of"); of.present()) {
            auto it = by_name.find(of.str());
            if (p.role == "value" || p.role == "coord" || it == by_name.end() || d.planes[it->second].role != "value") of.bad("应由状态或来源平面引用一个数值平面");
            p.of = it->second;
        }
        if (p.role != "value" && !used.emplace(p.role, p.of ? i64(*p.of) : -1).second) pn.bad("同一角色与 of 重复");
        if (const auto role = companion_role(p.role)) (p.of ? d.planes[*p.of].companions[*role] : shared[*role]) = i;
    }
    u32 values = 0;
    at = 0;
    for (const Node &pn : planes) {
        const u32 v = at++;
        PlaneDef &p = d.planes[v];
        if (p.role != "value") continue;
        ++values;
        for (std::size_t k = 0; k < p.companions.size(); ++k) {
            if ((p.companions[k] && shared[k]) || (k == 0 && !p.companions[k] && !shared[k]))
                pn.bad("应恰好对应一个 status 平面，来源平面至多各一个；不符的角色为 " + std::string(kCompanionRoles[k]));
            if (shared[k]) p.companions[k] = shared[k];
        }
        if (d.sources.size() > 1 && (d.companion(v, "source_frame") || d.companion(v, "source_stream")) && !d.companion(v, "source_scan"))
            pn.bad("有多个来源 Scan 时须给出 source_scan 平面");
    }
    if (!values) r.req("planes").bad("至少要有一个数值平面");
    if (used.count({"coord", -1}) != (points ? 1u : 0u)) r.req("planes").bad("points 必须恰有一个坐标平面");
    return d;
}

} // namespace uss
