"""生成 tests/fixtures/ 下的样例文件和 expected.json；也可以在命令行给出别的目录。

全部内容确定：UUID、时间、随机种子固定。expected.json 与 uss_ref.dump() 的结构相同，但由生成时的
源数组和写端状态算出，不读回文件；最后再用 RefReader 读回比对，并跑一遍 verify()。

    single.uss    单晶，两个流组（u8、i16）、五种列，多次刷新，目录三层
    phased.uss    24 路相控阵，LZ4 与 Zstd，取消的空 Scan，f32 波形含 -0.0 与 NaN 载荷
    fmc_like.uss  规则写法的 1025 路流，规范之外的 Pattern
    regions.uss   两个区域、两个已完成的 Scan、一个取消的 Scan、一个拼接组
    live.uss      没有封存，有活动 Scan，已提交末尾之后有残留字节；用 --live 或 --recover 打开
    failed.uss    带失败标记封存，活动 Scan 未完成
    sidecar.uss   single.uss 的旁路：一张 grid、一张 points 派生图
"""
import hashlib
import json
import math
import pathlib
import sys
import uuid

import numpy as np

import uss_ref as u

OUT = pathlib.Path(__file__).resolve().parent.parent / "tests" / "fixtures"
UTC0 = 1_797_900_000_000_000_000


def sha(b) -> str:
    return hashlib.sha256(b).hexdigest()


def compact(d) -> bytes:
    return b"" if d is None else json.dumps(d, ensure_ascii=False, separators=(",", ":")).encode()


class Recorder:
    """包一层写端：同样的数组一份交给 RefWriter，一份留作期望值的来源。"""

    def __init__(self, path, tail: int, meta=None, **kw):
        path.unlink(missing_ok=True)
        self.uuid, self.meta = uuid.UUID(f"018f0000-0000-7000-8000-{tail:012x}"), meta or {}
        self.w = u.RefWriter(path, self.uuid, self.meta, clock=lambda seq: UTC0 + seq * 1_000_000_000, sync=False, **kw)
        self.scans, self.regions, self.sgroups, self.rasters = [], [], [], []

    def region(self, d):
        self.regions.append({"region_index": len(self.regions), **d})
        self.w.declare_region(d)

    def sgroup(self, d):
        self.sgroups.append({"group_index": len(self.sgroups), **d})
        self.w.declare_scan_group(d)

    def begin(self, public, pattern=None, check="checked", **kw):
        self.w.begin_scan(public, pattern, **kw)
        self.scans.append(dict(public=public, pattern=pattern, check=check, frames=[], pending=[], kw=kw,
                               shards=0, zones=0, state=0, end=0, reason=0))

    def append(self, groups, columns):
        self.w.append(groups, columns)
        self.scans[-1]["pending"].append((groups, columns))

    def _committed(self):
        s = self.scans[-1]
        n = sum(len(g[0][0]) for g, _ in s["pending"])
        s["shards"] += math.ceil(n / s["kw"].get("shard_frames", 4096))
        s["zones"] += math.ceil(n / s["kw"].get("zone_frames", 4096))
        s["frames"] += s["pending"]
        s["pending"] = []

    def flush(self):
        assert self.w.flush()
        self._committed()

    def complete(self, end=1, reason=0):
        self.w.complete_scan(end, reason)
        self._committed()
        self.scans[-1].update(state=1, end=end, reason=reason)

    def cancel(self, reason=0):
        self.w.cancel_empty_scan(reason)
        self.scans[-1].update(state=2, end=4, reason=reason)

    def raster(self, d, arrays, codec):
        self.w.add_raster(d, arrays, codec)
        self.rasters.append((d, arrays))

    def column(self, name):
        """第 0 个 Scan 某一列的全部源数据。"""
        return np.concatenate([f[1][name][0] for f in self.scans[0]["frames"]])

    # ---- 期望值

    @staticmethod
    def _digest(parts, shape):
        """源数组接起来，无效处清零，按 [帧, 流或格, 样本或分量] 求摘要。"""
        h, hv, n, valid_count = hashlib.sha256(), hashlib.sha256(), 0, 0
        for data, valid in parts:
            valid = np.ones(data.shape[:2], bool) if valid is None else valid
            raw = data.copy().view(f"<u{data.dtype.itemsize}")
            raw[~valid] = 0
            h.update(raw.tobytes())
            hv.update(valid.astype(np.uint8).tobytes())
            n, valid_count = n + len(data), valid_count + int(valid.sum())
        return [n, *shape], valid_count, h.hexdigest(), hv.hexdigest()

    def _scan(self, i, s):
        pub, frames, groups, columns, total = s["public"], s["frames"], [], [], 0
        for gi, g in enumerate(pub["groups"]):
            k = g["streams"]["count"] if isinstance(g["streams"], dict) else len(g["streams"])
            total += k
            shape, kept, a, b = self._digest([f[0][gi] for f in frames], (k, g["signal"]["sample_count"]))
            groups.append({"name": g["name"], "dtype": g["signal"]["dtype"], "shape": shape, "shards": s["shards"],
                           "retained": kept, "samples_sha256": a, "validity_sha256": b})
        for c in pub["columns"]:
            slots = {"frame": 1, "event": len(pub["events"]), "stream": total}[c["scope"]]
            shape, kept, a, b = self._digest([f[1][c["name"]] for f in frames], (slots, c["components"]))
            columns.append({"name": c["name"], "dtype": c["dtype"], "shape": shape, "non_null": kept,
                            "data_sha256": a, "validity_sha256": b})
        return {"scan_index": i, "scan_id": pub["scan_id"], "n_frames": sum(len(f[0][0][0]) for f in frames),
                "storage_state": s["state"], "end_status": s["end"], "end_reason_code": s["reason"], "pattern_check": s["check"],
                "public": pub, "public_json_sha256": sha(compact(pub)), "pattern": s["pattern"],
                "pattern_json_sha256": sha(compact(s["pattern"])), "zones": s["zones"] if pub["columns"] else 0,
                "groups": groups, "columns": columns}

    @staticmethod
    def _raster(d, arrays):
        lay = d["layout"]
        h, w, th, tw = ((lay["count"], 1, lay["tile_points"], 1) if lay["type"] == "points"
                        else [lay[k] for k in ("height", "width", "tile_height", "tile_width")])
        planes = [{"name": p["name"], "role": p["role"], "dtype": p["dtype"], "shape": [p.get("components", 1), h, w],
                   "data_sha256": sha(arrays[p["name"]].tobytes())} for p in d["planes"]]
        return {"raster_id": d["raster_id"], "definition": d, "definition_json_sha256": sha(compact(d)),
                "tiles": len(planes) * math.ceil(h / th) * math.ceil(w / tw), "planes": planes}

    def expected(self):
        w, levels, pages, stack = self.w, 0, 0, [self.w.top]
        while stack:
            levels, pages = levels + 1, pages + len(stack)
            stack = [c for n in stack if n.level for c in n.items]
        scans = [self._scan(i, s) for i, s in enumerate(self.scans)]
        entries = len(self.regions) + len(self.sgroups) + len(self.rasters) + len(scans)
        entries += sum(s["zones"] + sum(g["shards"] for g in s["groups"]) for s in scans)
        return {"selected_slot": (w.base["commit_seq"] - 1) % 2, "slots": [{"valid": True, **u.show(s)} for s in w.slots],
                "root": u.show(w.root), "directory": {"levels": levels, "pages": pages, "entries": entries},
                "container_meta": self.meta, "regions": self.regions, "scan_groups": self.sgroups, "scans": scans,
                "rasters": [self._raster(*x) for x in self.rasters]}


# ---------------------------------------------------------------- 定义与数据的小工具

def signal(dtype, n, **kw):
    return {"dtype": dtype, "sample_count": n, "sample_interval_ns": 10, "start_delay_ns": 2500.5,
            "time_zero_ref": "trigger", "signal_representation": "raw_rf",
            "adc_effective_bits": 0 if dtype == "f32" else int(dtype[1:]),
            "adc_bit_alignment": "none" if dtype == "f32" else "lsb", "adc_signed": dtype[0] != "u",
            "amplitude_scale_mode": "linear", "raw_zero_offset": 128 if dtype == "u8" else 0,
            "amplitude_scale": 0.5, "amplitude_unit": "raw_counts", **kw}


def column(name, role, dtype, comps=1, scope="frame", nullable=False, **kw):
    return {"name": name, "role": role, "dtype": dtype, "components": comps, "scope": scope, "nullable": nullable, **kw}


def public(scan_id, pattern, events, groups, columns, **kw):
    return {"scan_id": scan_id, "pattern": {"id": pattern, "version": "1.0"}, "retention": "full_wave",
            "region_refs": [], "reinspection_targets": [], "events": events, "groups": groups, "columns": columns,
            "position": None, "cell": None, "zone_stats": {}, "surface_geometry": None, "vendor_extensions": [], **kw}


def waves(rng, dtype, f0, n, k, s, noise=4):
    """有规律的整数波形加少量噪声；全部用整数运算，跨平台结果一致。"""
    f, q, t = np.ogrid[f0:f0 + n, 0:k, 0:s]
    top = 1 << (int(dtype[1:]) - 2)
    out = np.abs((t * 5 + f + q * 3) % 40 - 20) * (top // 40) + rng.integers(0, noise, (n, k, s))
    if dtype[0] == "i":
        out = np.where(t % 2, -out, out)
    return out.astype(u.np_dtype(dtype))


def mono(f0, n):
    return (np.arange(f0, f0 + n, dtype="<i8") * 1_000_000 + 81_234_000_000).reshape(n, 1, 1)


PULSE_ECHO = {"probes": [{"probe_id": "P0", "name": "5 MHz"}], "events": [{"tx_probe_id": "P0", "tx_channel_id": 0}],
              "streams": [[{"rx_probe_id": "P0", "rx_channel_id": 0}]], "physics": {}}


def small_scan(r, rng, sid, frames, flush_every, codec, **kw):
    """单晶小扫描：一路 i16、一列时间，不结束。live、failed、regions 共用。"""
    r.begin(public(sid, "uss.single-element", [{"id": "E0"}], [{"name": "W0", "signal": signal("i16", 40, adc_effective_bits=12),
                   "streams": [{"id": "W0", "event": 0}]}], [column("mono", "timestamp_mono_ns", "i64")], **kw),
            PULSE_ECHO, codecs=codec, column_codec=codec)
    for f0 in range(0, frames, flush_every):
        n = min(flush_every, frames - f0)
        r.append([(waves(rng, "i16", f0, n, 1, 40), rng.random((n, 1)) > 0.1)], {"mono": (mono(f0, n), None)})
        r.flush()


def uncommitted(r, rng, f0):
    """追加几帧但不提交；它们不应出现在文件里。"""
    r.append([(waves(rng, "i16", f0, 5, 1, 40), None)], {"mono": (mono(f0, 5), None)})


# ---------------------------------------------------------------- 各样例

def single(path, _):
    rng = np.random.default_rng(101)
    r = Recorder(path, 1, {"producer": {"system_name": "uss_ref 样例", "system_version": "1.0"}, "workpiece": None,
                           "time_anchor": {"mono_ns": 81_234_000_000, "utc_ns": UTC0}, "vendor_extensions": []},
                 leaf_cap=10, branch_cap=6)
    r.region({"region_id": "R1", "name": "平板", "crs_ref": "workpiece_uvw_mm",
              "bounds": {"unit": "mm", "min": [0, 0, 0], "max": [250, 120, 18]}})
    axis = lambda c, n: {"column": c, "name": n, "unit": "mm", "counts_per_unit": 100, "zero_offset_counts": 0}
    r.begin(public("S1", "uss.single-element", [{"id": "E0", "time_offset_ns": 0}],
                   [{"name": "reflect", "signal": signal("u8", 64, start_delay_ns=2500, saturation_max_val=255),
                     "streams": [{"id": "PE", "event": 0}]},
                    {"name": "through", "signal": signal("i16", 48, adc_effective_bits=14, adc_bit_alignment="msb"),
                     "streams": [{"id": "TT", "event": 0, "start_delay_ns": 3100.25}]}],
                   [column("mono", "timestamp_mono_ns", "i64"), column("enc_u", "position", "i64", nullable=True),
                    column("enc_v", "position", "i32", nullable=True), column("cell", "cell", "i32", 2),
                    column("quality", "quality", "u8", scope="stream")],
                   region_refs=["R1"],
                   position={"kind": "encoder_counts", "crs_ref": "workpiece_uvw_mm", "source": "hardware_synchronized",
                             "axes": [axis("enc_u", "U"), axis("enc_v", "V")]},
                   cell={"column": "cell", "axis_names": ["U", "V"], "origin": [0, 0], "step": [1, 1], "unit": "mm",
                         "crs_ref": "workpiece_uvw_mm"}, zone_stats={"time": "mono", "cell": "cell"}),
            {"probes": [{"probe_id": "P0", "name": "5 MHz"}, {"probe_id": "P1", "name": "5 MHz 接收"}],
             "events": [{"tx_probe_id": "P0", "tx_channel_id": 0}],
             "streams": [[{"rx_probe_id": "P0", "rx_channel_id": 0}], [{"rx_probe_id": "P1", "rx_channel_id": 1, "gain_db": 12.5}]],
             "physics": {}}, codecs=[0x11, 0x21], sub_frames=8, zone_frames=5)
    f0 = 0
    for i, n in enumerate((50, 47, 53, 49, 51, 50)):
        a, b = waves(rng, "u8", f0, n, 1, 64), waves(rng, "i16", f0, n, 1, 48, 300)
        va, vb = rng.random((n, 1)) > 0.06, rng.random((n, 1)) > 0.04
        if i == 1:
            va[8:16] = False                                               # 第 2 个子块整块缺失
        if i == 2:
            va[:4], a[:4] = True, 0                                        # 真实的全零波，照常留存
        if i == 4:
            vb[:] = False                                                  # 另一组整个 Shard 没有波形
        f = np.arange(f0, f0 + n)
        eu = (f % 60 * 100 - 3000 + rng.integers(-3, 4, n)).astype("<i8").reshape(n, 1, 1)
        ev = (f // 60 * 100).astype("<i4").reshape(n, 1, 1)
        cell = np.stack([f % 60 - 30, f // 60], axis=1).astype("<i4").reshape(n, 1, 2)
        vv = np.ones((n, 1), bool)
        vv[5:15] = i != 3                                                  # 有两个列区的 enc_v 整列为空
        r.append([(a, va), (b, vb)], {"mono": (mono(f0, n), None), "enc_u": (eu, rng.random((n, 1)) > 0.1), "enc_v": (ev, vv),
                                      "cell": (cell, None), "quality": (rng.integers(0, 4, (n, 2, 1)).astype(np.uint8), None)})
        f0 += n
        r.flush() if f0 < 300 else r.complete()
    r.w.seal()
    return r


def phased(path, _):
    rng, k = np.random.default_rng(202), 24
    r = Recorder(path, 2, {"producer": {"system_name": "uss_ref 样例"}, "vendor_extensions": [{"x-note": "未知键应原样保留"}]})
    delays = [j * 12.5 for j in range(8)]
    law = lambda i: {"law_id": f"L{i}", "tx_probe_id": "A0", "rx_probe_id": "A0", "tx_elements": list(range(i, i + 8)),
                     "tx_delays_ns": delays, "rx_elements": list(range(i, i + 8)), "rx_delays_ns": delays, "refracted_angle_deg": 40 + i}
    pattern = {"array_probes": [{"probe_id": "A0", "name": "32 阵元", "element_count": 32, "topology": "linear_1d",
                                 "origin_convention": "element_0_center"}],
               "focal_laws": [law(i) for i in range(k)], "events": [{"tx_focal_law_id": f"L{i}"} for i in range(k)],
               "streams": [[{"rx_focal_law_id": f"L{i}"} for i in range(k)]]}
    events = [{"id": f"E{i}", "time_offset_ns": i * 200_000} for i in range(k)]
    streams = [{"id": f"B{i}", "event": i, **({"start_delay_ns": 1000.5 + i} if i % 2 else {})} for i in range(k)]
    cols = [column("mono", "timestamp_mono_ns", "i64", at_event=0), column("status", "device_status", "u16", scope="event"),
            column("quality", "quality", "u8", scope="stream"),
            column("entry", "surface_point", "f32", 3, "stream", True, unit="mm", crs_ref="workpiece_uvw_mm"),
            column("win", "window_start_ns", "f64", 1, "stream", True, unit="ns")]
    beams = lambda sid: public(sid, "uss.phased-array", events, [{"name": "beams", "signal": signal("u16", 32, adc_effective_bits=12),
                               "streams": streams}], cols, zone_stats={"time": "mono", "xyz": "entry"})

    def block(f0, n):
        d, v = waves(rng, "u16", f0, n, k, 32), rng.random((n, k)) > 0.05
        if f0 == 0:
            v[8:16, 16:] = False                                           # 第 2 段帧、第 2 段流的子块整块缺失
            v[20, 3], d[20, 3] = True, 0                                   # 全零波照常留存
        f, q = np.ogrid[f0:f0 + n, 0:k]
        entry = np.stack(np.broadcast_arrays(f * 0.1, q * 0.3 - 3, 0.01 * (f + q)), axis=2).astype("<f4")
        win = (1000 + f * 0.125 + q).astype("<f8")[:, :, None]
        r.append([(d, v)], {"mono": (mono(f0, n), None), "status": (rng.integers(0, 9, (n, k, 1)).astype("<u2"), None),
                            "quality": (np.where(v, rng.integers(1, 4, (n, k)), 0).astype(np.uint8)[:, :, None], None),
                            "entry": (entry, rng.random((n, k)) > 0.2), "win": (win, rng.random((n, k)) > 0.1)})

    r.begin(beams("S1"), pattern, codecs=0x22, column_codec=0x12, sub_frames=8)
    block(0, 25)
    r.flush()
    block(25, 15)
    r.complete()
    r.begin(beams("S2-取消"), pattern)
    r.cancel(reason=-7)
    r.begin(beams("S3"), pattern, codecs=0x21, column_codec=0x11, shard_frames=10, zone_frames=16, sub_frames=5, sub_streams=9)
    block(0, 33)
    r.complete(end=2, reason=3)
    r.begin(public("S4-f32", "uss.phased-array", events, [
        {"name": "beams", "signal": signal("f32", 16), "streams": [{"id": f"B{i}", "event": i} for i in range(k)]}],
        [column("xyz", "position", "f64", 3, nullable=True, unit="mm")],
        position={"kind": "cartesian", "column": "xyz", "crs_ref": "workpiece_uvw_mm", "unit": "mm", "source": "planned_trajectory"},
        zone_stats={"xyz": "xyz"}), pattern, codecs=0x12, column_codec=0x22, zone_frames=6, sub_frames=6)
    bits = np.full((18, k, 16), 0x80000000, "<u4")                         # -0.0
    bits[:6] = rng.integers(0, 1 << 32, (6, k, 16), dtype=np.uint32)       # 任意位型，几乎压不小
    bits[6:12, :, ::3], bits[6:12, :, 1::3] = 0x7FC01234, 0xFFA00001       # 安静 NaN 与信号 NaN，都带载荷
    bits[12:, :, 5] = np.arange(6 * k, dtype="<u4").reshape(6, k) + 1      # 非规格化数
    xyz = (np.arange(54, dtype="<f8").reshape(18, 1, 3) - 20) / 3          # f32 表示不了，统计须定向取整
    xyz[2, 0, 1] = np.nan                                                  # 第 1 个列区含 NaN，不置位
    ok = np.ones((18, 1), bool)
    ok[[7, 8]] = False
    r.append([(bits.view("<f4"), rng.random((18, k)) > 0.1)], {"xyz": (xyz, ok)})
    r.complete()
    r.w.seal()
    return r


def fmc_like(path, _):
    rng, per, shots, s = np.random.default_rng(303), 41, 25, 16
    k, r = per * shots, Recorder(path, 3)                                  # 1025 路，位图末字有 31 个空位
    r.begin(public("FMC-1", "org.example.matrix-capture", [{"id": f"T{i}", "time_offset_ns": None} for i in range(shots)],
                   [{"name": "matrix", "signal": signal("u16", s, adc_effective_bits=14), "streams": {"count": k, "per_event": per}}],
                   [column("mono", "timestamp_mono_ns", "i64"), column("status", "device_status", "i32", 2, "event", True),
                    column("quality", "quality", "u8", scope="stream")], zone_stats={"time": "mono"}),
            {"任意": ["读端不认识", {"k": 1}]}, check="not_checked:unknown_pattern", codecs=0x12)
    for f0, n in ((0, 4), (4, 2)):
        v = rng.random((n, k)) > 0.02
        if f0 == 0:
            v[:, 1024], v[:, 32:48] = [True, False, True, False], False    # 末路的位在最后一个字；第 3 块整块缺失
        r.append([(waves(rng, "u16", f0, n, k, s, 64), v)],
                 {"mono": (mono(f0, n), None), "status": (rng.integers(-5, 5, (n, shots, 2)).astype("<i4"), rng.random((n, shots)) > 0.3),
                  "quality": (v.astype(np.uint8)[:, :, None], None)})
        r.flush() if f0 == 0 else r.complete()
    r.w.seal()
    return r


def regions(path, _):
    rng, r = np.random.default_rng(606), Recorder(path, 6)
    r.region({"region_id": "R1", "name": "左侧焊缝", "crs_ref": "workpiece_uvw_mm",
              "bounds": {"unit": "mm", "min": [0, 0, 0], "max": [250, 120, 18]}})
    r.region({"region_id": "R2", "name": "右侧焊缝", "bounds": {"unit": "mm", "min": [250.5, 0], "max": [500, 120]}})
    small_scan(r, rng, "S1", 16, 16, 0x22, region_refs=["R1"])
    r.complete()
    small_scan(r, rng, "S2", 0, 1, 0x22, region_refs=["R2"])
    r.cancel(reason=1)
    small_scan(r, rng, "S3", 12, 12, 0x12, region_refs=["R1", "R2"],
               reinspection_targets=[{"target_scan_id": "S1", "target_scan_index": 0, "reason": "复核"},
                                     {"target_scan_id": "X9", "target_file_uuid": "018f0000-0000-7000-8000-0000000000ff", "reason": "上次检测"}])
    r.complete(end=3, reason=-2)
    r.sgroup({"group_id": "G1", "role": "stitched_composite", "crs_ref": "workpiece_uvw_mm", "region_refs": ["R1", "R2"],
              "members": [{"scan_index": 0, "scan_id": "S1", "member_role": "primary"},
                          {"scan_index": 2, "scan_id": "S3", "member_role": "secondary"}]})
    r.w.seal()
    return r


def live(path, _):
    rng, r = np.random.default_rng(404), Recorder(path, 4)
    small_scan(r, rng, "S1", 20, 20, 0x00)
    r.complete()
    small_scan(r, rng, "S2", 24, 8, 0x12)
    uncommitted(r, rng, 24)
    r.w.close()
    with open(path, "ab") as f:
        f.write(rng.bytes(5001))                                           # 已提交末尾之后的残留
    return r


def failed(path, _):
    rng, r = np.random.default_rng(505), Recorder(path, 5)
    small_scan(r, rng, "S1", 30, 12, 0x21)
    uncommitted(r, rng, 30)
    r.w.seal_with_failure(28)
    return r


def sidecar(path, made):
    """由 single.uss 的源数组算出底波幅值和穿透波声时，再写一张稀疏点图。"""
    main, none64, none32 = made["single"], 2**64 - 1, 2**32 - 1
    r = Recorder(path, 7, source=(main.uuid.bytes, main.w.base["root_xxh3"]))
    frames = main.scans[0]["frames"]
    (a, va), (b, vb) = [tuple(np.concatenate([f[0][g][i] for f in frames])[:, 0] for i in (0, 1)) for g in (0, 1)]
    cell = main.column("cell")[:, 0]
    at, h, w = (cell[:, 1], cell[:, 0] + 30), 6, 60                        # 第 6 行没有扫到，状态为“未填”
    empty = lambda dtype, fill=0: np.full((1, h, w), fill, dtype)
    amp, tof, s_amp, s_tof = empty("<f4"), empty("<u2"), empty("u1"), empty("u1")
    frame, stream, flags = empty("<u8", none64), empty("<u4", none32), empty("u1")
    peak, late = np.abs(a.astype("<i4") - 128).max(axis=1), np.abs(b.astype("<i4")).argmax(axis=1)
    found = vb & (late > 10)
    s_amp[0][at], s_tof[0][at] = np.where(va, 1, 4), np.where(found, 1, np.where(vb, 2, 4))
    amp[0][at], tof[0][at] = np.where(va, peak / 1.28, 0), np.where(found, late, 0)
    frame[0][at], stream[0][at], flags[0][at] = np.arange(300), 0, 1
    axis = lambda name, origin: {"name": name, "origin": origin, "step": 1, "unit": "mm"}
    r.raster({"raster_id": "C1", "name": "底波幅值与穿透声时", "source_scans": [{"scan_index": 0, "scan_id": "S1"}],
              "layout": {"type": "grid", "height": h, "width": w, "tile_height": 4, "tile_width": 32, "crs_ref": "workpiece_uvw_mm",
                         "row_axis": axis("V", 0), "col_axis": axis("U", -30)},
              "planes": [{"name": "amp", "role": "value", "dtype": "f32", "unit": "percent_fsh", "quantity_kind": "amplitude"},
                         {"name": "tof", "role": "value", "dtype": "u16", "unit": "sample", "quantity_kind": "time_of_flight"},
                         {"name": "amp_status", "role": "status", "dtype": "u8", "of": "amp"},
                         {"name": "tof_status", "role": "status", "dtype": "u8", "of": "tof"},
                         {"name": "frame", "role": "source_frame", "dtype": "u64"},
                         {"name": "stream", "role": "source_stream", "dtype": "u32", "of": "amp"},
                         {"name": "flags", "role": "source_flags", "dtype": "u8"}],
              "parameters": {"gate": [0, 64], "说明": "本规范不解释"}},
             {"amp": amp, "tof": tof, "amp_status": s_amp, "tof_status": s_tof, "frame": frame, "stream": stream, "flags": flags}, 0x22)

    n, rng = 37, np.random.default_rng(707)                                # 37 点，每瓦片 16 点，末瓦片 5 点
    ok = (rng.random(n) > 0.2).astype("u1")
    status = np.where(ok, 1, 5).astype("u1").reshape(1, n, 1)
    coord = np.stack([np.arange(n) * 0.1, np.arange(n) // 7 * 2.5, -np.arange(n) / 3]).astype("<f8").reshape(3, n, 1)
    vec = np.where(ok, np.stack([np.arange(n) * 3 - 50, 7 - np.arange(n)]), 0).astype("<i2").reshape(2, n, 1)
    r.raster({"raster_id": "P1", "source_scans": [{"scan_index": 0, "scan_id": "S1"}],
              "layout": {"type": "points", "count": n, "tile_points": 16, "crs_ref": "workpiece_uvw_mm"},
              "planes": [{"name": "xyz", "role": "coord", "dtype": "f64", "components": 3},
                         {"name": "shift", "role": "value", "dtype": "i16", "components": 2, "unit": "um", "quantity_kind": "displacement"},
                         {"name": "status", "role": "status", "dtype": "u8"},
                         {"name": "scan", "role": "source_scan", "dtype": "u32"},
                         {"name": "frame", "role": "source_frame", "dtype": "u64"}]},
             {"xyz": coord, "shift": vec, "status": status, "scan": np.where(ok, 0, none32).astype("<u4").reshape(1, n, 1),
              "frame": np.where(ok, np.arange(n, dtype="<u8") * 8, np.uint64(none64)).astype("<u8").reshape(1, n, 1)}, 0x21)
    r.w.seal()
    return r


FIXTURES = {"single": single, "phased": phased, "fmc_like": fmc_like, "regions": regions, "live": live, "failed": failed,
            "sidecar": sidecar}
INTENT = {"live": "recover"}                                               # 其余都按已封存文件打开


def first_difference(a, b, path="$"):
    """找出两份结果第一处不同，便于定位；相同则返回 None。"""
    if type(a) is type(b) and isinstance(a, dict) and a.keys() == b.keys():
        return next((d for k in a if (d := first_difference(a[k], b[k], f"{path}.{k}"))), None)
    if type(a) is type(b) and isinstance(a, list) and len(a) == len(b):
        return next((d for i in range(len(a)) if (d := first_difference(a[i], b[i], f"{path}[{i}]"))), None)
    return None if a == b else f"{path}: 期望 {a!r}，读回 {b!r}"


def main():
    out = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else OUT
    out.mkdir(parents=True, exist_ok=True)
    made, expected = {}, {}
    for name, make in FIXTURES.items():
        path, intent = out / f"{name}.uss", INTENT.get(name, "sealed")
        made[name] = make(path, made)
        want, reader = made[name].expected(), u.RefReader(path, intent)
        report = reader.verify()
        if name == "sidecar":
            reader.verify_source(u.RefReader(out / "single.uss"))
        diff = first_difference(want, json.loads(json.dumps(u.dump(path, intent))))
        assert diff is None, f"{name}: {diff}"
        assert not report["warnings"], report["warnings"]
        expected[path.name] = want
        print(f"{path.name} {path.stat().st_size} 字节，目录 {report['levels']} 层 {report['entries']} 项，"
              f"{report['waves']} 条波，{report['rasters']} 张派生图，sha256 {sha(path.read_bytes())[:16]}")
    (out / "expected.json").write_text(json.dumps(expected, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
