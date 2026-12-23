"""USS 单文件二进制格式（格式 0.1）的独立参考实现。

只依据格式规范写成，用来检查规范是否完整，并与其他实现互相核对。包含编解码函数、
写主文件和旁路的 RefWriter、读取并逐条核对规则的 RefReader，以及命令行 verify 与 dump。

违反规则一律抛 UssFormatError。以下情况不算错误，记入 RefReader.warnings：保留字段或填充不为 0，
头部只剩一个可用的槽。内置 Pattern 的专属定义不成立时记入核对结论，不妨碍读取波形和列。
"""
from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import math
import os
import re
import struct
import sys
import time
import uuid
from bisect import bisect_right
from collections import Counter, namedtuple

import lz4.block
import numpy as np
import xxhash
import zstandard

# ---------------------------------------------------------------- 常量与字节布局

SLOT = struct.Struct("<8sHHBBHQ16s16sQQQQQQqqiI32s88s")       # 248 字节，后接 slot_xxh3
SLOT_FIELDS = ("magic", "format_major", "format_minor", "file_role", "lifecycle", "_r0", "commit_seq",
               "file_uuid", "source_file_uuid", "required_features", "optional_features",
               "committed_file_size", "root_offset", "root_xxh3", "source_root_xxh3",
               "created_utc_ns", "committed_utc_ns", "failure_code", "_r1", "writer_version", "_r2")
ENV = struct.Struct("<IHHQQ")                                 # 24 字节，后接 header_xxh3
ROOT = struct.Struct("<16sQQQQQQIIIIiIQ")
ROOT_FIELDS = ("file_uuid", "root_seq", "page_offset", "page_xxh3", "container_meta_offset",
               "container_meta_header_xxh3", "entry_count", "n_regions", "n_scan_groups", "n_scans",
               "n_scans_completed", "active_scan", "n_rasters", "_r0")
U64, PAGE_HEAD = struct.Struct("<Q"), struct.Struct("<HHIQ")
BRANCH, LEAF = struct.Struct("<HHIQQQ"), struct.Struct("<HHIQQQQ88s")
D_SCAN, D_DATA, D_STATS = struct.Struct("<QBBHi"), struct.Struct("<IIQ"), struct.Struct("<IIqq3i3i3f3f")
SCAN_HEAD, SHARD_HEAD = struct.Struct("<IIIIQQ"), struct.Struct("<IHBBQIIII")
ZONE_HEAD, COL_ITEM = struct.Struct("<IHHQIIQ"), struct.Struct("<HBBB3xIIIIIIQQ")
RASTER_HEAD, TILE = struct.Struct("<IIQ"), struct.Struct("<QIIQB7x")

FORMAT = (0, 1)                                               # 尚未冻结，只认完全相同的版本
ENV_MAGIC, DATA_START, PAGE_SIZE = 0x52535355, 8192, 4096
T_META, T_REGION, T_SGROUP, T_SCAN, T_SHARD, T_ZONE, T_RASTER, T_ROOT, T_PAGE = (
    0x10, 0x11, 0x12, 0x20, 0x30, 0x31, 0x40, 0x50, 0x51)
SEGMENTED = (T_SHARD, T_ZONE, T_RASTER)                       # 载荷分段校验的类型
K_REGION, K_SGROUP, K_SCAN, K_SHARD, K_ZONE, K_RASTER = 1, 2, 3, 4, 5, 6
TYPE_OF_KIND = {K_REGION: T_REGION, K_SGROUP: T_SGROUP, K_SCAN: T_SCAN, K_SHARD: T_SHARD,
                K_ZONE: T_ZONE, K_RASTER: T_RASTER}
DETAIL_USED = {K_REGION: 0, K_SGROUP: 0, K_SCAN: 16, K_SHARD: 16, K_ZONE: 88, K_RASTER: 16}
CODECS = (0x00, 0x11, 0x12, 0x21, 0x22)
MIB = 1 << 20
MAX_BLOCK, MAX_HEAD, MAX_OBJECT, MAX_JSON, MAX_DEPTH = 16 * MIB, 256 * MIB, 1024 * MIB, 64 * MIB, 64

WIDTH = {"i8": 1, "u8": 1, "i16": 2, "u16": 2, "i32": 4, "u32": 4, "f32": 4, "i64": 8, "u64": 8, "f64": 8}
ANY, FLOATS = tuple(WIDTH), ("f32", "f64")
INTS = tuple(t for t in WIDTH if t not in FLOATS)
SCOPES = ("frame", "event", "stream")
# 列的角色：允许的 dtype、分量数范围、scope、nullable（None 为不限）、是否至多一列
ROLES = {r: (ANY, 1, 16, SCOPES, None, False) for r in (
    "position", "nominal_position", "region_index", "pass_index", "scan_direction", "scan_velocity", "custom")} | {
    "timestamp_utc_ns": (("i64",), 1, 1, SCOPES, None, False),
    "timestamp_mono_ns": (("i64",), 1, 1, SCOPES, None, False),
    "source_trigger_id": (INTS, 1, 1, SCOPES, None, False),
    "device_status": (INTS, 1, 16, SCOPES, None, False),
    "gap_before": (("u32",), 1, 1, ("frame",), True, True),
    "position_source": (("u8",), 1, 1, ("frame",), None, True),
    "cell": (("i32",), 1, 3, ("frame", "stream"), None, True),
    "surface_point": (FLOATS, 3, 3, SCOPES, None, True),
    "interface_tof_ns": (FLOATS, 1, 1, SCOPES, None, True),
    "window_start_ns": (FLOATS, 1, 1, SCOPES, None, True),
    "quality": (("u8",), 1, 1, SCOPES, False, True)}
VALUE_LIMIT = {"quality": 3, "position_source": 5, "status": 5, "source_flags": 7}    # 表内最大值
POSITION_SOURCES = ("unavailable", "hardware_synchronized", "step_and_shoot_verified",
                    "software_timestamp_paired", "planned_trajectory", "order_inferred")
PLANE_ROLES = {"value": ANY, "status": ("u8",), "source_frame": ("u64",), "source_stream": ("u32",),
               "source_scan": ("u32",), "source_flags": ("u8",), "coord": ("f32", "f64", "i32")}


class UssFormatError(Exception):
    """文件不符合规范；消息说明问题和位置。"""


def need(cond, where: str, msg: str) -> None:
    if not cond:
        raise UssFormatError(f"{where}：{msg}")


def unique(items, where: str, what: str) -> None:
    need(len(set(items)) == len(items), where, f"{what} 重复")


def numbered(got: list, declared: int, what: str, field: str) -> None:
    """got 应恰为 0, 1, … declared-1。declared 来自文件，只能用来比较，不能据此分配内存。"""
    need(len(got) == declared, "目录", f"{what}共有 {len(got)} 个，与 {field} = {declared} 不符")
    need(all(i == n for i, n in enumerate(got)), "目录", f"{what}不是从 0 连续")


def xxh(data) -> int:
    return xxhash.xxh3_64_intdigest(data)


def align(n: int, a: int) -> int:
    return -(-n // a) * a


def np_dtype(name: str) -> np.dtype:
    return np.dtype(f"<{name[0]}{WIDTH[name]}")


def uint_dtype(name: str) -> np.dtype:
    """同宽的无符号整数类型；搬运和编解码都用它，浮点数的位型不会改变。"""
    return np.dtype(f"<u{WIDTH[name]}")


# ---------------------------------------------------------------- §6.1 块编码

def bitshuffle(u: np.ndarray) -> bytes:
    """位重排：前 8*(n//8) 个元素拆成位平面，余下的元素原样附在后面。"""
    e, m = u.dtype.itemsize, u.size // 8 * 8
    bits = np.unpackbits(u[:m].view(np.uint8).reshape(m, e), axis=1, bitorder="little")
    return np.packbits(bits.T, axis=1, bitorder="little").tobytes() + u[m:].tobytes()


def bitunshuffle(data: bytes, dtype: np.dtype) -> np.ndarray:
    e = dtype.itemsize
    m, raw = len(data) // e // 8 * 8, np.frombuffer(data, np.uint8)
    bits = np.unpackbits(raw[:m * e].reshape(8 * e, m // 8), axis=1, bitorder="little")
    head = np.packbits(bits.T, axis=1, bitorder="little")
    return np.concatenate([head.reshape(-1), raw[m * e:]]).view(dtype)


def delta_zigzag(u: np.ndarray, r: int) -> np.ndarray:
    """每 r 个元素一段做差分（按无符号取模），再折叠符号。"""
    a = u.reshape(-1, r)
    d = a.copy()
    d[:, 1:] -= a[:, :-1]
    return ((d << 1) ^ np.negative(d >> (8 * u.dtype.itemsize - 1))).reshape(-1)


def undelta_zigzag(z: np.ndarray, r: int) -> np.ndarray:
    d = (z >> 1) ^ np.negative(z & 1)
    return np.cumsum(d.reshape(-1, r), axis=1, dtype=z.dtype).reshape(-1)


def encode_block(raw: bytes, codec: int, dtype: str, r: int) -> bytes:
    """编码一块；压缩后不变小就存原始字节。"""
    if codec == 0:
        return raw
    u = np.frombuffer(raw, uint_dtype(dtype))
    body = bitshuffle(delta_zigzag(u, r) if codec >> 4 == 2 else u)
    if codec & 15 == 1:
        out = lz4.block.compress(body, store_size=False)
    else:
        out = zstandard.ZstdCompressor(level=3, write_checksum=False, write_dict_id=False).compress(body)
    return out if len(out) < len(raw) else raw


def decode_block(stored: bytes, raw_len: int, codec: int, dtype: str, r: int, where: str) -> np.ndarray:
    """解码一块，返回同宽无符号整数的一维数组。调用前应已核对存储摘要。"""
    need(codec in CODECS, where, f"codec 0x{codec:02x} 不合法")
    if len(stored) == raw_len:
        return np.frombuffer(stored, uint_dtype(dtype))
    need(codec and len(stored) < raw_len, where, f"stored_len {len(stored)} 与 raw_len {raw_len} 或 codec 不符")
    try:
        if codec & 15 == 1:
            body = lz4.block.decompress(stored, uncompressed_size=raw_len)
        else:
            need(stored[:4] == b"\x28\xb5\x2f\xfd", where, "不是普通 Zstd 帧")
            p = zstandard.get_frame_parameters(stored)
            need(p.content_size == raw_len and p.dict_id == 0, where, "Zstd 帧头的内容长度或字典号不符")
            body = zstandard.ZstdDecompressor().decompress(stored, max_output_size=raw_len, allow_extra_data=False)
    except (lz4.block.LZ4BlockError, zstandard.ZstdError) as err:
        raise UssFormatError(f"{where}：解压失败：{err}") from None
    need(len(body) == raw_len, where, f"解压得到 {len(body)} 字节，应为 {raw_len}")
    u = bitunshuffle(body, uint_dtype(dtype))
    return undelta_zigzag(u, r) if codec >> 4 == 2 else u


def pack_bits(valid: np.ndarray) -> bytes:
    """[帧, 槽] 布尔阵转成每帧 ceil(槽数/32) 个 u32。"""
    out = np.zeros((valid.shape[0], (valid.shape[1] + 31) // 32 * 4), np.uint8)
    b = np.packbits(valid, axis=1, bitorder="little")
    out[:, :b.shape[1]] = b
    return out.tobytes()


def unpack_bits(raw, frames: int, slots: int, where: str) -> np.ndarray:
    a = np.frombuffer(raw, np.uint8).reshape(frames, (slots + 31) // 32 * 4)
    bits = np.unpackbits(a, axis=1, bitorder="little").astype(bool)
    need(not bits[:, slots:].any(), where, f"位图中超出 {slots} 的高位不为 0")
    return bits[:, :slots]


# ---------------------------------------------------------------- JSON（§1）

def dump_json(obj) -> bytes:
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":"), allow_nan=False).encode()


def parse_json(raw: bytes, where: str) -> dict:
    """严格解析：无 BOM、无重复键、无 NaN，大小和嵌套有上限，顶层是对象。"""
    need(len(raw) <= MAX_JSON and raw[:3] != b"\xef\xbb\xbf", where, "JSON 超过 64 MiB 或带 BOM")

    def pairs(items):
        twice = [k for k, n in Counter(k for k, _ in items).items() if n > 1]
        need(not twice, where, f"JSON 有重复键：{twice}")
        return dict(items)

    def bad(token):
        raise UssFormatError(f"{where}：JSON 含非法数值 {token}")
    try:
        text, depth = raw.decode("utf-8"), 0
        for m in re.finditer(r'"(?:[^"\\]|\\.)*"|[\[{]|[\]}]', text, re.S):
            depth += 1 if m[0] in "[{" else -1 if m[0] in "]}" else 0
            need(depth <= MAX_DEPTH, where, "JSON 嵌套超过 64 层")
        obj = json.loads(text, object_pairs_hook=pairs, parse_constant=bad)
    except ValueError as err:                                        # 包括 UTF-8 解码错误
        raise UssFormatError(f"{where}：JSON 不合法：{err}") from None
    need(isinstance(obj, dict), where, "JSON 顶层不是对象")
    return obj


JSON_KINDS = {
    "int": lambda v: type(v) is int and -2**63 <= v < 2**64,
    "index": lambda v: type(v) is int and 0 <= v < 2**32,
    "num": lambda v: type(v) is int and -2**63 <= v < 2**64 or type(v) is float and math.isfinite(v),
    "str": lambda v: isinstance(v, str) and v != "",
    "uuid": lambda v: isinstance(v, str) and re.fullmatch(r"[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}", v),
    "bool": lambda v: isinstance(v, bool),
    "dict": lambda v: isinstance(v, dict),
    "list": lambda v: isinstance(v, list),
    "names": lambda v: isinstance(v, list) and all(isinstance(x, str) and x for x in v),
    "nums": lambda v: isinstance(v, list) and all(JSON_KINDS["num"](x) for x in v)}


def take(d, where: str, **spec) -> list:
    """按 spec 核对并取出各键。值是类型名（末尾 ? 表示可缺）或允许取值的元组；缺键与 null 等价。"""
    need(isinstance(d, dict), where, f"应为对象，实为 {d!r:.40}")
    out = []
    for key, kind in spec.items():
        v = d.get(key)
        out.append(v)
        if isinstance(kind, tuple):
            need(isinstance(v, str | None) and v in kind, where, f"{key} = {v!r:.40} 不在 {kind} 中")
        elif v is None:
            need(kind[-1] == "?", where, f"缺少 {key}")
        else:
            need(JSON_KINDS[kind.rstrip("?")](v), where, f"{key} 应为 {kind.rstrip('?')}，实为 {v!r:.40}")
    return out


# ---------------------------------------------------------------- 定义的规则（§4、§5、§7、§8.2）

Group = namedtuple("Group", "name dtype samples streams")
Column = namedtuple("Column", "name role dtype components slots nullable scope")
Layout = namedtuple("Layout", "groups columns n_events stats streams")
Plane = namedtuple("Plane", "name role dtype components of")
Grid = namedtuple("Grid", "raster_id sources height width tile_h tile_w planes")


def check_signal(s, where) -> tuple[str, int]:
    """§5.2 的字段表，返回 (dtype, 样本数)。"""
    dt, n, step, bits, signed, scale, mode = take(
        s, where, dtype=("i8", "u8", "i16", "u16", "i32", "u32", "f32"), sample_count="int", sample_interval_ns="num",
        adc_effective_bits="int", adc_signed="bool", amplitude_scale="num", amplitude_scale_mode=("linear", "log_db"))
    rep, comp, *_ = take(
        s, where, signal_representation=("raw_rf", "rectified_full", "rectified_pos", "rectified_neg_positive",
                                         "rectified_neg_signed", "analytic_envelope", "log_db"),
        compression_mode=(None, "none", "decimation", "peak_hold", "min_max"),
        time_zero_ref=("trigger", "surface_interface", "wedge_exit", "calibrated_zero"),
        adc_bit_alignment=("none",) if dt == "f32" else ("lsb", "msb"), start_delay_ns="num", raw_zero_offset="num",
        amplitude_unit="str", ref_db="num" if mode == "log_db" else "num?", adc_sample_rate_hz="num?",
        full_scale_raw="num?", saturation_min_val="num?", saturation_max_val="num?")
    low, high, rate = s.get("saturation_min_val"), s.get("saturation_max_val"), s.get("adc_sample_rate_hz")
    need(rate > 0 if rate is not None else comp in (None, "none"), where, "有硬件抽取时须写明 adc_sample_rate_hz，且应 > 0")
    need(low is None or high is None or low <= high, where, "触限下限大于上限")
    need(1 <= n <= MAX_BLOCK // WIDTH[dt], where, f"sample_count {n} 不合法，或一条波超过 16 MiB")
    need(comp != "min_max" or n % 2 == 0, where, "min_max 的 sample_count 应为偶数")
    need(step > 0 and scale != 0, where, "sample_interval_ns 应 > 0，amplitude_scale 不得为 0")
    need((bits == 0 and signed) if dt == "f32" else 1 <= bits <= 8 * WIDTH[dt], where, "adc_effective_bits 或 adc_signed 不合法")
    need((mode == "log_db") == (rep == "log_db"), where, "log_db 换算与 log_db 表示应同时使用")
    return dt, n


def check_public(d, where) -> Layout:
    """核对公共定义，返回读数据所需的布局。"""
    _, pat, _, events, groups, columns, pos, cell, stats, _, targets = take(
        d, where, scan_id="str", pattern="dict", retention=("full_wave",), events="list", groups="list", columns="list?",
        position="dict?", cell="dict?", zone_stats="dict?", region_refs="names?", reinspection_targets="list?")
    pid, version = take(pat, where, id="str", version="str")
    need(re.fullmatch(r"[a-z0-9.-]{1,64}", pid) and re.fullmatch(r"[0-9]{1,5}\.[0-9]{1,5}", version), where, "pattern 的 id 或 version 不合法")
    need(1 <= len(events) <= 65535 and 1 <= len(groups) <= 65535, where, "事件数或流组数不在 1～65535")
    unique([take(e, f"{where} events[{i}]", id="str", time_offset_ns="num?")[0] for i, e in enumerate(events)], where, "events.id")
    out_groups, stream_ids = [], []
    for i, g in enumerate(groups):
        w = f"{where} groups[{i}]"
        name, signal = take(g, w, name="str", signal="dict")
        if isinstance(g.get("streams"), dict):                       # 规则写法
            k, per = take(g["streams"], w, count="int", per_event="int")
            need(per >= 1 and k == per * len(events), w, "count 应等于 per_event 乘以事件数")
        else:
            items = [take(q, w, id="str", event="int", start_delay_ns="num?") for q in take(g, w, streams="list")[0]]
            k, stream_ids = len(items), stream_ids + [q[0] for q in items]
            need(all(0 <= q[1] < len(events) for q in items), w, "流引用的事件下标越界")
        need(1 <= k <= 65535, w, f"流数 {k} 不在 1～65535")
        out_groups.append(Group(name, *check_signal(signal, w), k))
        need(k * out_groups[-1].samples * WIDTH[out_groups[-1].dtype] <= MAX_OBJECT, w, "一帧超过 1 GiB")
    unique(stream_ids, where, "streams.id")
    total, cols = sum(g.streams for g in out_groups), {}
    need(total < 2**32 and len(columns or []) <= 65535, where, "总流数或列数过多")
    for i, c in enumerate(columns or []):
        w = f"{where} columns[{i}]"
        name, role, dt, comps, scope, nullable, at = take(c, w, name="str", role=tuple(ROLES), dtype=ANY, components="int",
                                                          scope=SCOPES, nullable="bool", at_event="int?")
        dtypes, lo, hi, scopes, null, once = ROLES[role]
        need(name not in cols and len(name.encode()) <= 63, w, f"列名 {name} 重复或超过 63 字节")
        need(dt in dtypes and lo <= comps <= hi and scope in scopes and null in (None, nullable), w, f"不符合角色 {role} 的要求")
        need(not once or all(x.role != role for x in cols.values()), w, f"角色 {role} 至多一列")
        need(at is None or scope == "frame" and 0 <= at < len(events), w, "at_event 只用于按帧的列，且不得越界")
        cols[name] = Column(name, role, dt, comps, {"frame": 1, "event": len(events), "stream": total}[scope], nullable, scope)

    def ref(name, what, comps, dtypes=ANY, scopes=SCOPES):
        c = cols.get(name)
        need(c and c.components in comps and c.dtype in dtypes and c.scope in scopes, where,
             f"{what} 引用的列 {name!r} 不存在，或类型、分量数、scope 不符")
        return c

    if pos is not None:
        kind, *_ = take(pos, where, kind=("encoder_counts", "cartesian", "pose_quat", "pose_euler"), source=POSITION_SOURCES, crs_ref="str")
        if kind == "encoder_counts":
            axes = take(pos, where, axes="list")[0]
            need(axes, where, "position 至少一轴")
            for axis in axes:
                name, per, *_ = take(axis, where, column="str", counts_per_unit="num", zero_offset_counts="num", unit="str")
                need(per != 0, where, "counts_per_unit 不得为 0")
                ref(name, "position", (1,), INTS, ("frame",))
        else:
            comps = {"cartesian": (2, 3), "pose_quat": (7,), "pose_euler": (6,)}[kind]
            ref(take(pos, where, column="str", unit="str")[0], "position", comps, FLOATS, ("frame",))
            if kind != "cartesian":
                take(pos, where, transform_direction="str")
            if kind == "pose_euler":
                take(pos, where, euler_order="str", intrinsic="bool", angle_unit=("deg", "rad"))
    if cell is not None:
        name, *lists = take(cell, where, column="str", axis_names="names", origin="nums", step="nums")
        c = ref(name, "cell", (1, 2, 3))
        need(c.role == "cell" and all(len(x) == c.components for x in lists) and all(lists[2]), where, "cell 的列角色或各数组长度不符，或 step 为 0")
    names = take(stats or {}, where, time="str?", cell="str?", xyz="str?")
    rules = {"time": ((1,), ("i64",)), "cell": ((1, 2, 3), ("i32",)), "xyz": ((3,), FLOATS)}
    stats = {k: ref(name, f"zone_stats.{k}", *rules[k]).name for k, name in zip(rules, names) if name}
    for t in targets or []:
        _, _, index, other = take(t, where, target_scan_id="str", reason="str", target_scan_index="int?", target_file_uuid="uuid?")
        need((index is None) != (other is None), where, "重检目标应在 target_scan_index 与 target_file_uuid 中恰有一项")
    return Layout(out_groups, list(cols.values()), len(events), stats, total)


def check_pattern(public, lay: Layout, raw: bytes, where) -> tuple:
    """§5.4。返回 (专属定义或 None, 结论)；结论为 checked、not_checked:原因 或 invalid:原因。"""
    obj, pid, major = None, public["pattern"]["id"], int(public["pattern"]["version"].split(".")[0])
    try:
        obj = parse_json(raw, where) if raw else None
        if pid not in ("uss.single-element", "uss.phased-array"):
            return obj, "not_checked:unknown_pattern"
        if major != 1:
            return obj, "not_checked:unsupported_version"
        need(obj is not None, where, "内置 Pattern 必须带专属定义")
        events, streams = take(obj, where, events="list", streams="list")
        need(len(events) == lay.n_events and [len(s) if isinstance(s, list) else -1 for s in streams]
             == [g.streams for g in lay.groups], where, "events 或 streams 与公共定义不是逐项对应")
        flat = [q for s in streams for q in s]
        if pid == "uss.single-element":
            ids = [take(p, where, probe_id="str")[0] for p in take(obj, where, probes="list")[0]]
            tx = [take(e, where, tx_probe_id="str", tx_channel_id="index")[0] for e in events]
            rx = [take(q, where, rx_probe_id="str", rx_channel_id="index", gain_db="num?")[0] for q in flat]
        else:
            ids = check_laws(obj, where)
            tx = [take(e, where, tx_focal_law_id="str")[0] for e in events]
            rx = [take(q, where, rx_focal_law_id="str")[0] for q in flat]
        unique(ids, where, "探头或法则的标识")
        missing = {*tx, *rx} - set(ids)
        need(not missing, where, f"引用了未声明的探头或法则 {sorted(missing)[:3]}")
        return obj, "checked"
    except UssFormatError as err:
        return obj, f"invalid:{err}"


def check_laws(obj, where) -> list:
    """相控阵的探头和法则，返回全部 law_id。"""
    probes, ids = {}, []
    for p in take(obj, where, array_probes="list")[0]:
        name, n, *_ = take(p, where, probe_id="str", element_count="int", origin_convention=("element_0_center", "array_center"),
                           topology=("linear_1d", "matrix_2d", "annular", "custom"))
        need(name not in probes and 1 <= n <= 65535, where, f"探头 {name} 重复，或阵元数不在 1～65535")
        probes[name] = n
    for law in take(obj, where, focal_laws="list")[0]:
        ids += take(law, where, law_id="str")
        for side in ("tx", "rx"):
            keys = {f"{side}_probe_id": "str", f"{side}_elements": "nums", f"{side}_delays_ns": "nums"}
            probe, elements, delays = take(law, where, **keys)
            need(all(type(x) is int and 0 <= x < probes.get(probe, 0) for x in elements), where, f"法则 {ids[-1]} 的探头或阵元越界")
            need(elements and len(set(elements)) == len(elements), where, f"法则 {ids[-1]} 没有阵元，或阵元重复")
            need(len(elements) == len(delays) and all(x >= 0 for x in delays), where, f"法则 {ids[-1]} 的延迟应与阵元等长且非负")
    return ids


def check_raster(d, where) -> Grid:
    """§8.2 派生图定义；points 按 height = count、width = 1 的网格处理。"""
    rid, sources, lay, planes = take(d, where, raster_id="str", source_scans="list", layout="dict", planes="list")
    sources = [tuple(take(s, where, scan_index="index", scan_id="str")) for s in sources]
    need(sources, where, "source_scans 至少一项")
    unique([i for i, _ in sources], where, "source_scans")
    kind, _ = take(lay, where, type=("grid", "points"), crs_ref="str")
    if kind == "grid":
        h, w, th, tw, *axes = take(lay, where, height="int", width="int", tile_height="int", tile_width="int",
                                   row_axis="dict", col_axis="dict")
        steps = [take(a, where, step="num", name="str", unit="str", origin="num")[0] for a in axes]
        need(all(steps), where, "轴的 step 不得为 0")
    else:
        (h, th), w, tw = take(lay, where, count="int", tile_points="int"), 1, 1
    need(all(1 <= v < 2**32 for v in (h, w, th, tw)), where, "尺寸应为 1～2^32-1")
    need(len(planes) * -(-h // th) * -(-w // tw) * 32 <= MAX_HEAD, where, "瓦片表超过头段上限 256 MiB")
    out = []
    for i, p in enumerate(planes):
        pw = f"{where} planes[{i}]"
        name, role, dt, comps, of = take(p, pw, name="str", role=tuple(PLANE_ROLES), dtype=ANY, components="int?", of="str?")
        comps = 1 if comps is None else comps
        need(dt in PLANE_ROLES[role], pw, f"{role} 平面不允许 dtype {dt}")
        need(1 <= comps <= {"value": 16, "coord": 3}.get(role, 1), pw, f"components = {comps} 不合法")
        need(len(name.encode()) <= 63 and (of is None or role not in ("value", "coord")), pw, "平面名超过 63 字节，或不该带 of")
        need(min(th, h) * min(tw, w) * comps * WIDTH[dt] <= MAX_BLOCK, pw, "单瓦片超过 16 MiB")
        if role == "value":
            take(p, pw, unit="str", quantity_kind="str")
        out.append(Plane(name, role, dt, comps, of))
    roles, values = {p.role for p in out}, [p.name for p in out if p.role == "value"]
    unique([p.name for p in out], where, "平面名")
    need(values and all(p.of is None or p.of in values for p in out), where, "没有 value 平面，或 of 指向不存在的 value 平面")
    for v in values:
        near = Counter(p.role for p in out if p.role != "value" and p.of in (None, v))
        need(near["status"] == 1 and max(near.values()) == 1, where, f"平面 {v} 应恰有一个 status，其他 role 至多各一个")
        need(len(sources) == 1 or near["source_scan"] or not near["source_frame"] + near["source_stream"], where,
             f"有多个来源 Scan 时，平面 {v} 不得省略 source_scan")
    need(("coord" in roles) == (kind == "points"), where, "points 必须有 coord 平面，grid 不得有")
    return Grid(rid, sources, h, w, th, tw, out)


def raster_tiles(g: Grid):
    """按瓦片表次序给出 (平面, 起始行, 起始列, 行数, 列数)。"""
    for p in g.planes:
        for y in range(0, g.height, g.tile_h):
            for x in range(0, g.width, g.tile_w):
                yield p, y, x, min(g.tile_h, g.height - y), min(g.tile_w, g.width - x)


def zone_stats(lay: Layout, cols: dict) -> tuple:
    """§8.1 列区统计。cols：列名 -> (数据[帧,格,分量], 有值[帧,格])。返回 flags 与 14 个界限值。"""
    flags, out = 0, {"time": [0] * 2, "cell": [0] * 6, "xyz": [0.0] * 6}
    for bit, key in enumerate(out):
        if key not in lay.stats:
            continue
        data, valid = cols[lay.stats[key]]
        v = data[valid]                                              # [有值格数, 分量]
        if len(v) == 0 or (key == "xyz" and np.isnan(v).any()):
            continue
        flags, lo, hi = flags | 1 << bit, v.min(axis=0), v.max(axis=0)
        if key == "xyz":                                             # 换成 f32 时向外取整
            with np.errstate(over="ignore"):
                a, b = lo.astype("<f4"), hi.astype("<f4")
                lo = np.where(a.astype("<f8") > lo, np.nextafter(a, np.float32(-np.inf)), a)
                hi = np.where(b.astype("<f8") < hi, np.nextafter(b, np.float32(np.inf)), b)
        n, half = len(lo), len(out[key]) // 2
        out[key][:n], out[key][half:half + n] = lo.tolist(), hi.tolist()
    return (flags, *out["time"], *out["cell"], *out["xyz"])


# ---------------------------------------------------------------- 写端

class _Node:
    """目录页的内存形态。off 为 0 表示有改动，提交时要重写。"""
    __slots__ = ("level", "keys", "items", "off", "xxh3", "total")

    def __init__(self, level, keys, items):
        self.level, self.keys, self.items, self.off, self.xxh3, self.total = level, keys, items, 0, 0, 0


class _Body:
    """对象的数据段：依次存放，每段从对齐位置开始。pos 是相对 Record 起点的偏移。"""

    def __init__(self, pos: int, step: int):
        self.pos, self.step, self.parts = pos, step, []

    def put(self, raw: bytes, codec: int, dtype: str, r: int):
        """编码并存放一段，返回 (偏移, 存储长度, 存储摘要)。"""
        stored, off = encode_block(raw, codec, dtype, r), align(self.pos, self.step)
        self.parts += [bytes(off - self.pos), stored]
        self.pos = off + len(stored)
        return off, len(stored), xxh(stored)


class RefWriter:
    """写端。构造即创建文件并首次提交。source 给出时写旁路，为 (主文件 UUID 字节, 主文件 root_xxh3 或 None)。"""

    def __init__(self, path, file_uuid: uuid.UUID, meta: dict | None = None, source=None, clock=lambda seq: 0,
                 leaf_cap=31, branch_cap=126, writer_version="uss_ref.py", sync=True):
        assert 2 <= leaf_cap <= 31 and 2 <= branch_cap <= 126
        self.f, self.sync, self.clock, self.caps = open(path, "x+b"), sync, clock, (leaf_cap, branch_cap)
        fcntl.fcntl(self.f, fcntl.F_OFD_SETLK, struct.pack("hhqqi", fcntl.F_WRLCK, 0, 2**63 - 2, 1, 0))
        self.f.write(bytes(DATA_START))
        self.end, self.top, self.slots, self.root, self.dirty = DATA_START, None, [None, None], None, False
        self.regions, self.sgroups, self.scans, self.rasters = [], [], [], []
        role, main, main_root = (2, *source) if source else (1, bytes(16), None)
        self.base = dict(zip(SLOT_FIELDS, (
            b"USSF0001", *FORMAT, role, 0, 0, 0, file_uuid.bytes, main, 0, int(main_root is not None), 0, 0, 0,
            main_root or 0, clock(0), 0, 0, 0, writer_version.encode()[:32], bytes(88))))
        self.meta_off, _, self.meta_hdr = self._append(T_META, dump_json(meta or {}))
        self._commit()
        if sync:
            d = os.open(os.path.dirname(os.path.abspath(path)), os.O_RDONLY)
            os.fsync(d)
            os.close(d)

    # ---- 底层

    def _append(self, rtype, payload: bytes):
        """写一条 Record，返回 (偏移, 载荷长, header_xxh3)。"""
        off, segmented = align(self.end, 4096 if rtype == T_SHARD else 8), rtype in SEGMENTED
        env = ENV.pack(ENV_MAGIC, rtype, segmented, len(payload), 0 if segmented else xxh(payload))
        self.f.seek(self.end)
        self.f.write(bytes(off - self.end) + env + U64.pack(xxh(env)) + payload)
        self.end = off + 32 + len(payload)
        return off, len(payload), xxh(env)

    def _put(self, key, obj, detail=b""):
        """插入或替换一个叶项，沿途的页标为有改动。"""
        entry = LEAF.pack(*key, *obj, detail)

        def put(n):
            n.off, i = 0, bisect_right(n.keys, key)
            if n.level == 0:
                if i and n.keys[i - 1] == key:
                    n.items[i - 1] = entry
                    return None
                new_key, new = key, entry
            else:
                i = max(i - 1, 0)
                new = put(n.items[i])
                n.keys[i] = n.items[i].keys[0]
                if new is None:
                    return None
                i, new_key = i + 1, new.keys[0]
            n.keys.insert(i, new_key)
            n.items.insert(i, new)
            if len(n.keys) <= self.caps[n.level > 0]:
                return None
            cut = len(n.keys) - 1 if i == len(n.keys) - 1 else len(n.keys) // 2   # 末尾追加时让左页保持满
            right = _Node(n.level, n.keys[cut:], n.items[cut:])
            del n.keys[cut:], n.items[cut:]
            return right

        new = put(self.top) if self.top else None
        if self.top is None:
            self.top = _Node(0, [key], [entry])
        elif new:
            self.top = _Node(self.top.level + 1, [self.top.keys[0], new.keys[0]], [self.top, new])
        self.dirty = True

    def _put_scan(self, s):
        self._put((K_SCAN, 0, s["index"], 0), s["obj"], D_SCAN.pack(s["frames"], s["state"], s["end"], 0, s["reason"]))

    def _write_pages(self, n):
        """自下而上写有改动的页，未改动的页沿用旧位置。"""
        if n.off:
            return
        if n.level:
            for c in n.items:
                self._write_pages(c)
            n.total, body = sum(c.total for c in n.items), b"".join(BRANCH.pack(*k, c.off, c.xxh3) for k, c in zip(n.keys, n.items))
        else:
            n.total, body = len(n.items), b"".join(n.items)
        payload = (PAGE_HEAD.pack(n.level, len(n.keys), 0, n.total) + body).ljust(PAGE_SIZE - 32, b"\0")
        (n.off, _, _), n.xxh3 = self._append(T_PAGE, payload), xxh(payload)

    def _commit(self):
        """写目录和根，再发布一个槽。"""
        if self.top:
            self._write_pages(self.top)
        states, top = [s["state"] for s in self.scans], self.top or _Node(0, [], [])
        self.root = dict(zip(ROOT_FIELDS, (
            self.base["file_uuid"], self.base["commit_seq"] + 1, top.off, top.xxh3, self.meta_off, self.meta_hdr, top.total,
            len(self.regions), len(self.sgroups), len(states), states.count(1), states.index(0) if 0 in states else -1,
            len(self.rasters), 0)))
        payload = ROOT.pack(*self.root.values())
        off, _, _ = self._append(T_ROOT, payload)
        self._fsync()
        self._publish(committed_file_size=self.end, root_offset=off, root_xxh3=xxh(payload))
        self.dirty = False

    def _publish(self, **change):
        """§9 第 3、4 步：写槽并同步。调用前根已经落盘。"""
        self.base.update(change, commit_seq=self.base["commit_seq"] + 1)
        self.base["committed_utc_ns"] = self.clock(self.base["commit_seq"])
        raw, i = SLOT.pack(*self.base.values()), (self.base["commit_seq"] - 1) % 2
        self.f.seek(i * 4096)
        self.f.write((raw + U64.pack(xxh(raw))).ljust(4096, b"\0"))
        self._fsync()
        self.slots[i] = dict(self.base)

    def _fsync(self):
        self.f.flush()
        if self.sync:
            os.fsync(self.f.fileno())

    # ---- 定义与 Scan

    def declare_region(self, d: dict):
        need(d["region_id"] not in self.regions, "declare_region", "region_id 重复")
        i = len(self.regions)
        self._put((K_REGION, 0, 0, i), self._append(T_REGION, dump_json({"region_index": i, **d})))
        self.regions.append(d["region_id"])

    def declare_scan_group(self, d: dict):
        for m in d["members"]:
            s = self.scans[m["scan_index"]]
            need(s["scan_id"] == m["scan_id"] and s["state"] == 1, "declare_scan_group", f"成员 {m} 不是已完成的 Scan")
        need(set(d.get("region_refs") or []) <= set(self.regions), "declare_scan_group", "区域没有声明")
        i = len(self.sgroups)
        self._put((K_SGROUP, 0, 0, i), self._append(T_SGROUP, dump_json({"group_index": i, **d})))
        self.sgroups.append(d["group_id"])

    def begin_scan(self, public: dict, pattern: dict | None = None, codecs=0x22, column_codec=0x21,
                   shard_frames=4096, zone_frames=4096, sub_frames=None, sub_streams=None):
        """开始一个 Scan。codecs 可为每组一个；sub_* 不给时按 §6.2 的参考值分块。"""
        pub, pat, where = dump_json(public), dump_json(pattern) if pattern is not None else b"", "begin_scan"
        need(self.base["file_role"] == 1 and all(s["state"] for s in self.scans), where, "旁路不能写 Scan，或已有活动 Scan")
        need(all(s["scan_id"] != public["scan_id"] for s in self.scans), where, "scan_id 重复")
        need(set(public.get("region_refs") or []) <= set(self.regions), where, "区域没有声明")
        lay = check_public(parse_json(pub, where), where)
        verdict = check_pattern(public, lay, pat, where)[1]
        need(not verdict.startswith("invalid"), where, verdict)
        i = len(self.scans)
        obj = self._append(T_SCAN, SCAN_HEAD.pack(i, len(pub), len(pat), 0, xxh(pub), xxh(pat)) + pub + pat)
        self.scans.append(dict(
            index=i, scan_id=public["scan_id"], layout=lay, obj=obj, frames=0, state=0, end=0, reason=0, buf=[],
            codecs=[codecs] * len(lay.groups) if isinstance(codecs, int) else codecs, column_codec=column_codec,
            shard_frames=shard_frames, zone_frames=zone_frames, sub=(sub_frames, sub_streams)))
        self._put_scan(self.scans[-1])

    def _active(self, what):
        need(self.scans and self.scans[-1]["state"] == 0, what, "没有活动 Scan")
        return self.scans[-1]

    def append(self, groups, columns=None):
        """追加若干帧。groups：每组 (数据[帧,流,样本], 留存[帧,流] 或 None)；
        columns：列名 -> (数据[帧,格,分量], 有值[帧,格] 或 None)。无效处的数据会清零。"""
        s, columns, where = self._active("append"), columns or {}, "append"
        lay, n = s["layout"], len(groups[0][0])
        need(len(groups) == len(lay.groups) and set(columns) == {c.name for c in lay.columns}, where, "组或列不齐")
        inputs = [(p, g, (n, g.streams, g.samples)) for p, g in zip(groups, lay.groups)]
        inputs += [(columns[c.name], c, (n, c.slots, c.components)) for c in lay.columns]
        parts = []
        for (data, valid), d, shape in inputs:
            need(data.dtype == np_dtype(d.dtype) and data.shape == shape, where, f"{d.name} 应为 {d.dtype}{shape}")
            valid = np.ones(shape[:2], bool) if valid is None else np.array(valid, bool)
            need(valid.shape == shape[:2] and (getattr(d, "nullable", True) or valid.all()), where, f"{d.name} 的有效位不合法")
            u = np.ascontiguousarray(data).view(uint_dtype(d.dtype)).copy()
            u[~valid] = 0
            parts.append((u, valid))
        if n:
            s["buf"].append(parts)

    def _flush_data(self):
        """把缓存的帧写成 Shard 和列区。"""
        s = self.scans[-1] if self.scans else {"buf": []}
        if not s["buf"]:
            return
        arrays = [tuple(np.concatenate(x) for x in zip(*part)) for part in zip(*s["buf"])]
        lay, f0, n = s["layout"], s["frames"], len(arrays[0][0])
        jobs = [(K_SHARD, i, s["shard_frames"], arrays[i:i + 1], self._build_shard) for i in range(len(lay.groups))]
        jobs += [(K_ZONE, 0, s["zone_frames"], arrays[len(lay.groups):], self._build_zone)] * bool(lay.columns)
        for kind, group, step, arrs, build in jobs:
            for a in range(0, n, step):
                payload, head, stats = build(s, group, f0 + a, [(d[a:a + step], v[a:a + step]) for d, v in arrs])
                self._put((kind, group, s["index"], f0 + a), self._append(TYPE_OF_KIND[kind], payload),
                          D_DATA.pack(min(step, n - a), head, xxh(payload[:head])) + stats)
        s.update(frames=f0 + n, buf=[])
        self._put_scan(s)

    def _tiles(self, s, g, n, codec):
        """把 [n 帧, 全部流] 切成子块，返回 (起始帧, 帧数, 起始流, 流数)，按表中次序排好。"""
        kn = s["sub"][1] or (g.streams if g.streams <= 16 else 16)
        fn = s["sub"][0] or max(1, ((64 if codec & 15 == 1 else 256) << 10) // (kn * g.samples * WIDTH[g.dtype]))
        return [(a, min(fn, n - a), k, min(kn, g.streams - k)) for a in range(0, n, fn) for k in range(0, g.streams, kn)]

    def _build_shard(self, s, gi, f0, arrs):
        g, codec, ((data, valid),) = s["layout"].groups[gi], s["codecs"][gi], arrs
        tiles, bitmap, table = self._tiles(s, g, len(data), codec), pack_bits(valid), b""
        body = _Body(64 + 32 * len(tiles) + len(bitmap), 16)
        for a, fc, k, kc in tiles:
            raw = data[a:a + fc, k:k + kc].transpose(1, 0, 2).tobytes()                # [流, 帧, 样本]
            kept = valid[a:a + fc, k:k + kc].any()
            rel, n, h = body.put(raw, codec, g.dtype, g.samples) if kept else (0, 0, 0)
            table += struct.pack("<8I", rel, n, len(raw), a, fc, k | kc << 16, h & 0xFFFFFFFF, h >> 32)
        head = SHARD_HEAD.pack(s["index"], gi, codec, WIDTH[g.dtype], f0, len(data), len(tiles), 64 + 32 * len(tiles), 0)
        head += table + bitmap
        return head + b"".join(body.parts), len(head), b""

    def _build_zone(self, s, _, f0, arrs):
        lay, n = s["layout"], len(arrs[0][0])
        body, items = _Body(64 + 48 * len(lay.columns), 8), b""
        for i, (c, (data, valid)) in enumerate(zip(lay.columns, arrs)):
            mode, codec = 0 if valid.all() else 1 if valid.any() else 2, s["column_codec"]
            raw, bits = data.transpose(1, 2, 0).tobytes(), pack_bits(valid)            # [格, 分量, 帧]
            do, dl, dx = body.put(raw, codec, c.dtype, n) if mode < 2 else (0, 0, 0)
            vo, vl, vx = body.put(bits, 0x11, "u8", len(bits)) if mode == 1 else (0, 0, 0)
            items += COL_ITEM.pack(i, codec if mode < 2 else 0, mode, 0x11 if mode == 1 else 0, do, dl, len(raw),
                                   vo, vl, len(bits) if mode == 1 else 0, dx, vx)
        head = ZONE_HEAD.pack(s["index"], len(lay.columns), 0, f0, n, 0, 0) + items
        st = zone_stats(lay, {c.name: (d.view(np_dtype(c.dtype)), v) for c, (d, v) in zip(lay.columns, arrs)})
        return head + b"".join(body.parts), len(head), D_STATS.pack(st[0], 0, *st[1:])

    # ---- 提交类操作

    def flush(self) -> bool:
        """提交未提交的内容，返回是否产生了提交；没有新内容时什么也不做。"""
        self._flush_data()
        changed = self.dirty
        if changed:
            self._commit()
        return changed

    def complete_scan(self, end_status=1, reason=0):
        s = self._active("complete_scan")
        need((s["frames"] or s["buf"]) and end_status in (1, 2, 3), "complete_scan", "没有帧，或 end_status 不是 1、2、3")
        self._flush_data()
        s.update(state=1, end=end_status, reason=reason)
        self._put_scan(s)
        self._commit()

    def cancel_empty_scan(self, reason=0):
        s = self._active("cancel_empty_scan")
        need(s["frames"] == 0 and not s["buf"], "cancel_empty_scan", "Scan 已有帧")
        s.update(state=2, end=4, reason=reason)
        self._put_scan(s)
        self._commit()

    def add_raster(self, d: dict, arrays: dict, codec=0x22):
        """写一张派生图并提交。arrays：平面名 -> 数组[分量, 行, 列]。"""
        body, where = dump_json(d), "add_raster"
        g = check_raster(parse_json(body, where), where)
        need(self.base["file_role"] == 2 and g.raster_id not in self.rasters, where, "只能写在旁路里，且 raster_id 不得重复")
        need(all(arrays[p.name].shape == (p.components, g.height, g.width) and arrays[p.name].dtype == np_dtype(p.dtype)
                 for p in g.planes), where, "数组形状或类型不符")
        tiles, table = list(raster_tiles(g)), b""
        head = RASTER_HEAD.pack(len(body), 0, len(tiles)) + body
        head = head.ljust(align(len(head), 8), b"\0")
        data = _Body(32 + len(head) + 32 * len(tiles), 8)
        for p, y, x, rows, cols in tiles:
            raw = arrays[p.name][:, y:y + rows, x:x + cols].tobytes()
            rel, n, h = data.put(raw, codec, p.dtype, rows * cols)
            table += TILE.pack(rel, n, len(raw), h, codec)
        head += table
        self._put((K_RASTER, 0, 0, len(self.rasters)), self._append(T_RASTER, head + b"".join(data.parts)),
                  D_DATA.pack(0, len(head), xxh(head)))
        self.rasters.append(g.raster_id)
        self._commit()

    def seal(self, source_root: int | None = None):
        """正常封存：未提交内容先提交，再把两个槽都写成已封存。
        source_root 用于旁路新建时主文件还没有封存、现在已经封存的情形，补填主文件的 root_xxh3。"""
        need(all(s["state"] for s in self.scans), "seal", "还有活动 Scan")
        need(self.rasters or any(s["state"] == 1 for s in self.scans), "seal", "没有已完成的 Scan 或派生图")
        need(source_root is None or self.base["file_role"] == 2, "seal", "只有旁路能填主文件指纹")
        self.flush()
        self._seal(lifecycle=1, **({} if source_root is None else {"source_root_xxh3": source_root, "optional_features": 1}))

    def seal_with_failure(self, code: int):
        """带失败标记封存：只改头部，未提交的内容作废。"""
        need(self.rasters or any(s["frames"] for s in self.scans), "seal_with_failure", "没有已提交的帧或派生图")
        self._seal(lifecycle=2, failure_code=code)

    def _seal(self, **change):
        self._publish(**change)
        self._publish()
        self.close()

    def close(self):
        self.f.close()


# ---------------------------------------------------------------- 读端

Entry = namedtuple("Entry", "key off payload_len header_xxh3 detail limit")
Page = namedtuple("Page", "level keys items total off")              # items：叶为 Entry，分支为 (偏移, 摘要)
Scan = namedtuple("Scan", "index scan_id layout public public_raw pattern pattern_raw pattern_check n_frames state end_status reason")
Shard = namedtuple("Shard", "entry where group codec f0 fn valid subs")
Zone = namedtuple("Zone", "entry where f0 fn items")
Raster = namedtuple("Raster", "entry where grid definition definition_raw tiles")


class RefReader:
    """读端。intent：sealed 只接受已封存文件；live、recover 另接受写入中的文件。"""

    def __init__(self, path, intent="sealed"):
        assert intent in ("sealed", "live", "recover")
        self.f, self.warnings, self._cache = open(path, "rb"), [], {}
        for attempt in range(3 if intent == "live" else 1):          # 可能恰好读到正在改写的槽
            time.sleep(0.01 * attempt)
            self.slots = [self._slot(i) for i in (0, 1)]
            good = [s for s in self.slots if s["valid"]]
            if good:
                break
        need(good, "头部", "两个槽都不可用：" + "；".join(s["error"] for s in self.slots))
        need(len({s["file_uuid"] for s in good}) == 1, "头部", "两个槽的 file_uuid 不同")
        h = self.head = max(good, key=lambda s: s["commit_seq"])
        self._check_slot(h, intent)
        off, end, behind = h["root_offset"], h["committed_file_size"], (1, 2) if h["lifecycle"] else (0,)
        raw = self._payload(off, end, T_ROOT, "根", h["root_xxh3"])
        need(len(raw) == 96 and end == off + 128, "根", "载荷长不是 96，或 committed_file_size 不是根 Record 的末尾")
        r = self.root = dict(zip(ROOT_FIELDS, ROOT.unpack(raw)))
        need(r["file_uuid"] == h["file_uuid"], "根", "file_uuid 与槽不符")
        need(h["commit_seq"] - r["root_seq"] in behind, "根", f"root_seq {r['root_seq']} 与槽的序号 {h['commit_seq']} 不符")
        raw = self._payload(r["container_meta_offset"], off, T_META, "CONTAINER_META", header_xxh3=r["container_meta_header_xxh3"])
        self.meta, self.meta_end = parse_json(raw, "CONTAINER_META"), r["container_meta_offset"] + 32 + len(raw)
        take(self.meta, "CONTAINER_META", continuation_of_file_uuid="uuid?")
        need(r["page_offset"] or not (r["page_xxh3"] or r["entry_count"]), "根", "空目录的字段不为 0")
        declared = r["n_regions"] + r["n_scan_groups"] + r["n_scans"] + r["n_rasters"]
        need(r["entry_count"] <= end // LEAF.size and declared <= r["entry_count"], "根",
             f"计数超过文件装得下的叶项：声明 {declared} 个对象、{r['entry_count']} 个叶项，已提交 {end} 字节")
        self.top = self._page(r["page_offset"], r["page_xxh3"], off) if r["page_offset"] else None
        need(self.top is None or self.top.total == r["entry_count"], "顶层页", "subtree_entries 与 entry_count 不符")

    # ---- 头部

    def _slot(self, i) -> dict:
        """解析一个槽；valid 表示魔数、摘要、序号和槽位都通过。"""
        out, where = {"valid": False, "error": ""}, f"槽 {i}"
        try:
            raw = self._read(i * 4096, 4096, DATA_START, where)
            out.update(zip(SLOT_FIELDS, SLOT.unpack_from(raw)))
            need(out["magic"] == b"USSF0001" and U64.unpack_from(raw, 248)[0] == xxh(raw[:248]), where, "魔数或 slot_xxh3 不符")
            need(out["commit_seq"] >= 1 and (out["commit_seq"] - 1) % 2 == i, where, "commit_seq 与槽位不符")
            self._warn(out["_r0"] or out["_r1"] or any(out["_r2"]) or any(raw[256:]), where, "保留区不为 0")
            out["valid"] = True
        except UssFormatError as err:
            out["error"] = str(err)
        return out

    def _check_slot(self, h, intent):
        """选定槽之后的核对：版本、能力位、角色、打开意图、是否截断。"""
        self.slot_index, size = (h["commit_seq"] - 1) % 2, os.fstat(self.f.fileno()).st_size
        where = f"槽 {self.slot_index}"
        need((h["format_major"], h["format_minor"]) == FORMAT, where, f"不支持格式版本 {h['format_major']}.{h['format_minor']}")
        need(h["required_features"] == 0, where, f"有不认识的必要能力位 0x{h['required_features']:x}")
        need(h["file_role"] in (1, 2) and (h["file_role"] == 2) == any(h["source_file_uuid"]), where, "file_role 或 source_file_uuid 不合法")
        need(h["lifecycle"] in (0, 1, 2) and (h["lifecycle"] == 2 or h["failure_code"] == 0), where, "lifecycle 或 failure_code 不合法")
        need(h["lifecycle"] or intent != "sealed", where, "文件未封存，普通打开不接受")
        need(h["committed_file_size"] <= size, where, f"文件被截断：已提交 {h['committed_file_size']} 字节，实有 {size}")

    # ---- 底层读取

    def _read(self, off, n, limit, where) -> bytes:
        """§1 第 4 条：先核对范围再读。"""
        need(0 <= off <= limit and 0 <= n <= limit - off, where, f"范围 [{off}, +{n}) 越过上限 {limit}")
        raw = os.pread(self.f.fileno(), n, off)
        need(len(raw) == n, where, f"偏移 {off} 处只读到 {len(raw)} / {n} 字节")
        return raw

    def _warn(self, cond, where, msg):
        if cond and f"{where}：{msg}" not in self.warnings:
            self.warnings.append(f"{where}：{msg}")

    def _envelope(self, off, limit, rtype, where, header_xxh3=None):
        """核对信封，返回 (载荷长, payload_xxh3)。header_xxh3 是引用者记录的摘要。"""
        where = f"{where} 信封@{off}"
        need(off >= DATA_START and off % (4096 if rtype == T_SHARD else 8) == 0, where, "起点位置或对齐不合法")
        raw = self._read(off, 32, limit, where)
        magic, typ, flags, plen, pxx = ENV.unpack_from(raw)
        need(magic == ENV_MAGIC and U64.unpack_from(raw, 24)[0] == xxh(raw[:24]), where, "魔数或 header_xxh3 不符")
        need(header_xxh3 in (None, xxh(raw[:24])), where, "header_xxh3 与引用者记录的不符")
        need(typ == rtype, where, f"type 0x{typ:04x}，应为 0x{rtype:04x}")
        need(flags == (rtype in SEGMENTED) and not (flags and pxx), where, "flags 或 payload_xxh3 不合法")
        need(plen <= limit - off - 32, where, f"载荷长 {plen} 越过上限 {limit}")
        return plen, pxx

    def _payload(self, off, limit, rtype, where, xxh3=None, header_xxh3=None) -> bytes:
        """读整条校验的载荷；xxh3、header_xxh3 是引用者记录的摘要。"""
        plen, pxx = self._envelope(off, limit, rtype, where, header_xxh3)
        raw = self._read(off + 32, plen, limit, where)
        need(xxh(raw) == pxx, f"{where}@{off}", "payload_xxh3 不符")
        need(xxh3 in (None, pxx), f"{where}@{off}", "摘要与引用者记录的不符")
        return raw

    def _object(self, e: Entry, where) -> str:
        """核对叶项与对象信封一致，返回带位置的说明。"""
        plen, _ = self._envelope(e.off, e.limit, TYPE_OF_KIND[e.key[0]], where, e.header_xxh3)
        need(plen == e.payload_len, f"{where}@{e.off}", "payload_len 与叶项不符")
        return f"{where}@{e.off}"

    def _head(self, e: Entry, where, least):
        """读分段对象的头段并核对摘要，返回 (头段, 叶项里的帧数, 说明)。"""
        where, (frames, n, x) = self._object(e, where), D_DATA.unpack_from(e.detail)
        need(least <= n <= min(e.payload_len, MAX_HEAD), where, f"head_len {n} 不合法")
        head = self._read(e.off + 32, n, e.off + 32 + e.payload_len, where)
        need(xxh(head) == x, where, "head_xxh3 不符")
        return head, frames, where

    def _segment(self, e: Entry, off, n, raw, x, codec, dtype, r, where) -> np.ndarray:
        """读对象内的一个数据段：核对存储摘要，解码成无符号整数。"""
        data = self._read(e.off + off, n, e.off + 32 + e.payload_len, where)
        need(xxh(data) == x, where, "存储摘要不符")
        return decode_block(data, raw, codec, dtype, r, where)

    # ---- 目录

    def _page(self, off, xxh3, limit, level=None, first=None, upper=None) -> Page:
        """upper 是右侧相邻子树的首键；本页的键都应小于它，所以每一页只会被引用一次。"""
        page, where = self._cache.get(off), f"目录页@{off}"
        if page is None:
            raw = self._payload(off, limit, T_PAGE, "目录页", xxh3)
            need(len(raw) == PAGE_SIZE - 32, where, f"载荷长 {len(raw)}，应为 4064")
            lv, count, reserved, total = PAGE_HEAD.unpack_from(raw)
            rec = BRANCH if lv else LEAF
            need(lv <= 7 and 1 <= count <= (126 if lv else 31), where, f"level {lv} 或 count {count} 不合法")
            rows = [rec.unpack_from(raw, 16 + i * rec.size) for i in range(count)]
            keys = [r[:4] for r in rows]
            need(all(a < b for a, b in zip(keys, keys[1:])), where, "页内键没有严格递增")
            self._warn(reserved or any(raw[16 + count * rec.size:]), where, "保留字段或页尾填充不为 0")
            if lv == 0:
                need(total == count, where, "叶页 subtree_entries 与 count 不符")
                for kind, group, scan, ordinal in keys:
                    need(kind in TYPE_OF_KIND, where, f"不认识的 kind {kind}")
                    need((kind == K_SHARD or group == 0) and (kind in (K_SCAN, K_SHARD, K_ZONE) or scan == 0)
                         and (kind != K_SCAN or ordinal == 0), where, "键中未使用的字段不为 0")
            page = self._cache[off] = Page(lv, keys, [r[4:] if lv else Entry(r[:4], *r[4:], off) for r in rows], total, off)
        need(level in (None, page.level) and first in (None, page.keys[0]), where, "level 或首键与父页记录的不符")
        need(upper is None or page.keys[-1] < upper, where, "键越过了右侧相邻的子树")
        return page

    def _child(self, page: Page, i, upper):
        """读第 i 个子页，返回 (子页, 它的键上界)。"""
        upper = page.keys[i + 1] if i + 1 < len(page.keys) else upper
        return self._page(*page.items[i], page.off, page.level - 1, page.keys[i], upper), upper

    def find(self, key) -> Entry | None:
        """求键不大于 key 的最后一个叶项；每层只读一页。"""
        page, upper = self.top, None
        while page:
            i = bisect_right(page.keys, key) - 1
            if i < 0:
                return None
            if page.level == 0:
                return page.items[i]
            page, upper = self._child(page, i, upper)
        return None

    def _get(self, *key) -> Entry:
        e = self.find(key)
        need(e and e.key == key, "目录", f"缺少键 {key}")
        return e

    def _cover(self, kind, group, scan: Scan, f0, f1):
        """依次给出覆盖 [f0, f1) 的 Shard 或列区叶项。"""
        while f0 < f1:
            e = self.find((kind, group, scan.index, f0))
            n = D_DATA.unpack_from(e.detail)[0] if e and e.key[:3] == (kind, group, scan.index) else 0
            need(n and f0 - e.key[3] < n, f"Scan {scan.index} kind {kind} 组 {group}", f"帧 {f0} 没有对象覆盖")
            yield e
            f0 = e.key[3] + n

    # ---- 定义

    def regions(self) -> list[dict]:
        return [self._definition(K_REGION, i, "REGION_DEF", "region_index", "region_id") for i in range(self.root["n_regions"])]

    def scan_groups(self) -> list[dict]:
        return [self._definition(K_SGROUP, i, "SCAN_GROUP_DEF", "group_index", "group_id") for i in range(self.root["n_scan_groups"])]

    def _definition(self, kind, i, what, index_key, id_key):
        e = self._get(kind, 0, 0, i)
        where = self._object(e, f"{what} {i}")
        d = parse_json(self._payload(e.off, e.limit, TYPE_OF_KIND[kind], where), where)
        need(take(d, where, **{index_key: "int", id_key: "str"})[0] == i, where, f"{index_key} 与目录序号不符")
        return d

    def scans(self) -> list[Scan]:
        return [self.scan(i) for i in range(self.root["n_scans"])]

    def scan(self, i: int) -> Scan:
        if ("scan", i) in self._cache:
            return self._cache["scan", i]
        e = self._get(K_SCAN, 0, i, 0)
        where = self._object(e, f"SCAN_DEF {i}")
        raw = self._payload(e.off, e.limit, T_SCAN, where)
        need(len(raw) >= 32, where, "载荷不足 32 字节")
        idx, a, b, _, xa, xb = SCAN_HEAD.unpack_from(raw)
        need(idx == i and len(raw) == 32 + a + b, where, "scan_index 或长度不符")
        pub, pat = raw[32:32 + a], raw[32 + a:]
        need(xxh(pub) == xa and xxh(pat) == xb, where, "public_xxh3 或 pattern_xxh3 不符")
        public = parse_json(pub, f"{where} 公共定义")
        lay = check_public(public, f"{where} 公共定义")
        n, state, end, _, reason = D_SCAN.unpack_from(e.detail)
        need((state, end) in ((0, 0), (1, 1), (1, 2), (1, 3), (2, 4)) and (state != 1 or n) and (state != 2 or not n), where,
             f"storage_state {state}、end_status {end}、n_frames {n} 不能同时出现")
        pattern, verdict = check_pattern(public, lay, pat, f"{where} 专属定义")
        s = self._cache["scan", i] = Scan(i, public["scan_id"], lay, public, pub, pattern, pat, verdict, n, state, end, reason)
        return s

    # ---- 波形

    def _shard(self, e: Entry, scan: Scan) -> Shard:
        """读 Shard 头段并核对全部结构规则。"""
        gi = e.key[1]
        head, frames, where = self._head(e, f"WAVE_SHARD Scan {scan.index} 组 {gi} 帧 {e.key[3]}", 32)
        need(gi < len(scan.layout.groups), where, "组号超出公共定义")
        g, end = scan.layout.groups[gi], 32 + e.payload_len
        si, hg, codec, es, f0, fn, m, valid_off, _ = SHARD_HEAD.unpack_from(head)
        need((si, hg, f0, fn, es) == (scan.index, gi, e.key[3], frames, WIDTH[g.dtype]), where, "Shard 头与叶项或公共定义不符")
        need(codec in CODECS and fn >= 1 and valid_off == 64 + 32 * m, where, "codec、frame_count 或 valid_off 不合法")
        need(len(head) == 32 + 32 * m + fn * ((g.streams + 31) // 32) * 4, where, "head_len 与公式不符")
        valid = unpack_bits(head[32 + 32 * m:], fn, g.streams, where)
        subs = np.frombuffer(head, "<u4", 8 * m, 32).reshape(m, 8).tolist()
        band, height, k, pos, total = 0, 0, g.streams, 32 + len(head), 0      # 当前帧带的起点与高度、下一流号
        for i, (rel, stored, raw, fo, n, kk, lo, hi) in enumerate(subs):
            w, ks, kn = f"{where} 子块 {i}", kk & 0xFFFF, kk >> 16
            if k == g.streams:
                band, height, k = band + height, n, 0
            need((fo, n, ks) == (band, height, k) and n >= 1 and kn >= 1 and fo + n <= fn and ks + kn <= g.streams, w, "没有按帧带首尾相接")
            need(raw == kn * n * g.samples * es and raw <= MAX_BLOCK, w, f"raw_len {raw} 与公式不符或超过 16 MiB")
            k, total = k + kn, total + raw
            if stored == 0:
                need(rel == lo == hi == 0 and not valid[fo:fo + n, ks:ks + kn].any(), w, "空子块的字段不为 0 或含留存的波")
                continue
            need(rel % 16 == 0 and pos <= rel <= end and stored <= end - rel, w, "没有按次序存放、没有对齐或越过载荷末尾")
            need(stored == raw or codec and stored < raw, w, "stored_len 不合法")
            pos = rel + stored
        need(band + height == fn and k == g.streams, where, "子块没有铺满")
        need(total <= MAX_OBJECT, where, "raw_len 之和超过 1 GiB")
        return Shard(e, where, g, codec, f0, fn, valid, subs)

    def _subchunk(self, sh: Shard, i) -> np.ndarray:
        """解一个非空子块，返回 [帧, 流, 样本] 的无符号整数视图。"""
        (rel, stored, raw, _, n, kk, lo, hi), s = sh.subs[i], sh.group.samples
        u = self._segment(sh.entry, rel, stored, raw, lo | hi << 32, sh.codec, sh.group.dtype, s, f"{sh.where} 子块 {i}")
        return u.reshape(kk >> 16, n, s).transpose(1, 0, 2)

    def read_waves(self, scan: Scan, group: int, f0=0, f1=None, q0=0, q1=None):
        """读 [f0, f1) 帧、[q0, q1) 路的波形，返回 (数据[帧,流,样本], 留存[帧,流])。"""
        g, f1 = scan.layout.groups[group], scan.n_frames if f1 is None else f1
        q1 = g.streams if q1 is None else q1
        need(0 <= f0 <= f1 <= scan.n_frames and 0 <= q0 <= q1 <= g.streams, "read_waves", "请求范围越界")
        shards = [self._shard(e, scan) for e in self._cover(K_SHARD, group, scan, f0, f1)]   # 先核对，再按大小分配内存
        out = np.zeros((f1 - f0, q1 - q0, g.samples), uint_dtype(g.dtype))
        ok = np.zeros(out.shape[:2], bool)
        for sh in shards:
            a, b = max(f0, sh.f0), min(f1, sh.f0 + sh.fn)
            ok[a - f0:b - f0] = sh.valid[a - sh.f0:b - sh.f0, q0:q1]
            for i, (_, stored, _, fo, n, kk, _, _) in enumerate(sh.subs):
                s0, ks = sh.f0 + fo, kk & 0xFFFF
                x0, x1, y0, y1 = max(a, s0), min(b, s0 + n), max(q0, ks), min(q1, ks + (kk >> 16))
                if stored and x0 < x1 and y0 < y1:
                    out[x0 - f0:x1 - f0, y0 - q0:y1 - q0] = self._subchunk(sh, i)[x0 - s0:x1 - s0, y0 - ks:y1 - ks]
        return out.view(np_dtype(g.dtype)), ok

    # ---- 列

    def _zone(self, e: Entry, scan: Scan) -> Zone:
        """读列区头段并核对全部结构规则。"""
        cols = scan.layout.columns
        head, frames, where = self._head(e, f"COLUMN_ZONE Scan {scan.index} 帧 {e.key[3]}", 32)
        need(cols and len(head) == 32 + 48 * len(cols), where, "没有声明列，或 head_len 与列数不符")
        si, nc, _, f0, fn, _, _ = ZONE_HEAD.unpack_from(head)
        need((si, nc, f0, fn) == (scan.index, len(cols), e.key[3], frames) and fn >= 1, where, "区头与叶项或公共定义不符")
        items = [COL_ITEM.unpack_from(head, 32 + 48 * i) for i in range(nc)]
        total, pos, end = 0, 32 + len(head), 32 + e.payload_len
        for i, (c, (idx, codec, mode, vcodec, do, dl, draw, vo, vl, vraw, dx, vx)) in enumerate(zip(cols, items)):
            w, bits = f"{where} 列 {c.name}", fn * ((c.slots + 31) // 32) * 4
            need(idx == i and codec in CODECS and mode in (0, 1, 2) and vcodec in (0x00, 0x11), w, "列项字段不合法")
            need(c.nullable or mode == 0, w, "不可空的列 valid_mode 应为 0")
            need(draw == c.slots * c.components * fn * WIDTH[c.dtype], w, "data_raw_len 与公式不符")
            need(mode != 2 or codec == do == dl == dx == 0, w, "没有数据段时相应字段应为 0")
            need(vraw == bits if mode == 1 else vcodec == vo == vl == vraw == vx == 0, w, "位图字段不合法")
            for used, off, n, raw in ((mode != 2, do, dl, draw), (mode == 1, vo, vl, vraw)):
                if used:
                    need(off % 8 == 0 and pos <= off <= end and 1 <= n <= raw and n <= end - off, w, "数据段没有按次序存放、没有对齐或越界")
                    pos = off + n
            total += draw + vraw
        need(total <= MAX_OBJECT, where, "raw_len 之和超过 1 GiB")
        return Zone(e, where, f0, fn, items)

    def _zone_column(self, z: Zone, ci, c: Column):
        """解一列，返回 (数据[帧,格,分量], 有值[帧,格])。"""
        _, codec, mode, vcodec, do, dl, draw, vo, vl, vraw, dx, vx = z.items[ci]
        where, n = f"{z.where} 列 {c.name}", z.fn
        if mode == 2:
            zero = np.zeros((), np_dtype(c.dtype)), np.zeros((), bool)      # 没有数据段，帧数只是声明；不按它分配内存
            return np.broadcast_to(zero[0], (n, c.slots, c.components)), np.broadcast_to(zero[1], (n, c.slots))
        u = self._segment(z.entry, do, dl, draw, dx, codec, c.dtype, n, f"{where} 数据")
        valid = np.ones((n, c.slots), bool)
        if mode == 1:
            bits = self._segment(z.entry, vo, vl, vraw, vx, vcodec, "u8", vraw, f"{where} 位图")
            valid = unpack_bits(bits.tobytes(), n, c.slots, where)
        return np.ascontiguousarray(u.reshape(c.slots, c.components, n).transpose(2, 0, 1)).view(np_dtype(c.dtype)), valid

    def read_column(self, scan: Scan, name: str, f0=0, f1=None):
        """读一列，返回 (数据[帧,格,分量], 有值[帧,格])。"""
        f1 = scan.n_frames if f1 is None else f1
        ci = next((i for i, c in enumerate(scan.layout.columns) if c.name == name), None)
        need(ci is not None and 0 <= f0 <= f1 <= scan.n_frames, "read_column", f"没有列 {name} 或请求范围越界")
        c = scan.layout.columns[ci]
        parts = [(np.zeros((0, c.slots, c.components), np_dtype(c.dtype)), np.zeros((0, c.slots), bool))]
        for e in self._cover(K_ZONE, 0, scan, f0, f1):
            z = self._zone(e, scan)
            sel = slice(max(f0 - z.f0, 0), f1 - z.f0)
            parts.append(tuple(x[sel] for x in self._zone_column(z, ci, c)))
        return tuple(np.concatenate(x) for x in zip(*parts))

    # ---- 派生图

    def rasters(self) -> list[Raster]:
        return [self.raster(i) for i in range(self.root["n_rasters"])]

    def raster(self, i: int) -> Raster:
        """读派生图的头段并核对定义与瓦片表。"""
        e = self._get(K_RASTER, 0, 0, i)
        if e.off in self._cache:
            return self._cache[e.off]
        head, _, where = self._head(e, f"RASTER {i}", 16)
        json_len, _, count = RASTER_HEAD.unpack_from(head)
        table, end, body = align(16 + json_len, 8), 32 + e.payload_len, head[16:16 + json_len]
        need(len(head) == table + 32 * count, where, "head_len 与 json_len、tile_count 不符")
        self._warn(any(head[16 + json_len:table]), where, "定义与瓦片表之间的空隙不为 0")
        definition = parse_json(body, where)
        g = check_raster(definition, where)
        need(count == len(g.planes) * -(-g.height // g.tile_h) * -(-g.width // g.tile_w), where, "tile_count 与平面和瓦片数不符")
        tiles, pos = [], 32 + len(head)
        for t, (p, y, x, rows, cols) in enumerate(raster_tiles(g)):
            rel, stored, raw, h, codec = TILE.unpack_from(head, table + 32 * t)
            w = f"{where} 平面 {p.name} 瓦片 ({y // g.tile_h}, {x // g.tile_w})"
            need(raw == rows * cols * p.components * WIDTH[p.dtype], w, "raw_len 与瓦片大小不符")
            need(codec in CODECS and (stored == raw or codec and 1 <= stored < raw), w, "codec 或 stored_len 不合法")
            need(rel % 8 == 0 and pos <= rel <= end and stored <= end - rel, w, "没有按次序存放、没有对齐或越过载荷末尾")
            tiles.append((p, y, x, rows, cols, (rel, stored, raw, h, codec), w))
            pos = rel + stored
        r = self._cache[e.off] = Raster(e, where, g, definition, body, tiles)
        return r

    def _tile(self, r: Raster, t) -> np.ndarray:
        """解一个瓦片，返回同宽无符号整数的 [分量, 行, 列]。"""
        p, _, _, rows, cols, (rel, stored, raw, h, codec), w = t
        return self._segment(r.entry, rel, stored, raw, h, codec, p.dtype, rows * cols, w).reshape(p.components, rows, cols)

    def _tile_sets(self, r: Raster):
        """按位置给出各平面的瓦片：平面名 -> 数组[分量, 行, 列]。全部平面用同一套瓦片，逐块核对不必展开整个平面。"""
        per = len(r.tiles) // len(r.grid.planes)
        for i in range(per):
            yield {t[0].name: self._tile(r, t).view(np_dtype(t[0].dtype)) for t in r.tiles[i::per]}

    def read_plane(self, r: Raster, name: str) -> np.ndarray:
        """读一个完整平面，返回数组[分量, 行, 列]；points 的列数为 1。"""
        p = next((p for p in r.grid.planes if p.name == name), None)
        need(p, "read_plane", f"没有平面 {name}")
        out = np.zeros((p.components, r.grid.height, r.grid.width), uint_dtype(p.dtype))
        for t in r.tiles:
            if t[0] is p:
                _, y, x, rows, cols, *_ = t
                out[:, y:y + rows, x:x + cols] = self._tile(r, t)
        return out.view(np_dtype(p.dtype))

    # ---- 完整核对

    def walk(self) -> list[Entry]:
        """遍历全部目录页，返回按键递增的叶项。"""
        def visit(page, upper):
            if page.level == 0:
                return page.items
            out = [e for i in range(len(page.items)) for e in visit(*self._child(page, i, upper))]
            need(len(out) == page.total, f"目录页@{page.off}", "subtree_entries 与实际叶项数不符")
            return out
        entries = visit(self.top, None) if self.top else []
        need(all(a.key < b.key for a, b in zip(entries, entries[1:])), "目录", "全树键没有严格递增")
        return entries

    def verify(self) -> dict:
        """核对该提交可达的全部内容，返回统计。patterns 中以 invalid 开头的项表示专属定义不成立。"""
        h, r, entries, runs = self.head, self.root, self.walk(), {}
        self._verify_slots()
        for e in entries:
            runs.setdefault(e.key[:3], []).append(e)
            self._warn(any(e.detail[DETAIL_USED[e.key[0]]:]), "目录", f"{e.key} 的 detail 未用部分不为 0")
        for kind, field in ((K_REGION, "n_regions"), (K_SGROUP, "n_scan_groups"), (K_RASTER, "n_rasters")):
            numbered([e.key[3] for e in runs.pop((kind, 0, 0), [])], r[field], f"kind {kind} 的序号", field)
        numbered([k[2] for k in runs if k[0] == K_SCAN], r["n_scans"], "Scan 序号", "n_scans")
        scans = self.scans()
        states, active = [s.state for s in scans], [s.index for s in scans if s.state == 0]
        unique([s.scan_id for s in scans], "目录", "scan_id")
        need(states.count(1) == r["n_scans_completed"], "根", "n_scans_completed 不符")
        need(active == ([] if r["active_scan"] == -1 else [r["active_scan"]]), "根", "active_scan 不符")
        only_rasters = not (scans or r["n_regions"] or r["n_scan_groups"])
        need(only_rasters if h["file_role"] == 2 else not r["n_rasters"], "目录", "派生图只能在旁路里，且旁路里只能有派生图")
        need(h["lifecycle"] != 1 or not active and (1 in states or r["n_rasters"]), "封存", "有活动 Scan，或没有已完成的 Scan 或派生图")
        need(h["lifecycle"] != 2 or any(s.n_frames for s in scans) or r["n_rasters"], "封存", "带失败标记封存但没有已提交的帧或派生图")
        self._verify_definitions(scans)
        waves = sum(self._verify_scan(s, runs) for s in scans)
        need(not runs, "目录", f"叶项 {sorted(runs)} 不属于任何已声明的 Scan 或组")
        unique([x.grid.raster_id for x in self.rasters()], "目录", "raster_id")
        for x in self.rasters():
            self._verify_raster(x)
        self._verify_extents(entries)
        return {"file_role": h["file_role"], "lifecycle": h["lifecycle"], "entries": len(entries),
                "levels": self.top.level + 1 if self.top else 0, "scans": len(scans), "waves": waves, "rasters": r["n_rasters"],
                "patterns": {s.scan_id: s.pattern_check for s in scans}, "warnings": self.warnings}

    def _verify_slots(self):
        """两个槽应是同一文件的相邻提交；封存后应指向同一个根。只剩一个可用的槽时给出警告。
        旁路可以到封存时才填主文件指纹（source_root_xxh3 与 optional_features bit 0），所以只在两个槽都已封存时比较它。"""
        h, o, where = self.head, self.slots[1 - self.slot_index], "两个槽"
        if not o["valid"]:
            self._warn(h["commit_seq"] > 1, "头部", f"已失去冗余，另一个槽不可用（{o['error']}）")
            return

        def same(*keys):
            return all(o[k] == h[k] for k in keys)
        need(o["commit_seq"] == h["commit_seq"] - 1, where, "commit_seq 不相邻")
        need(same("file_role", "source_file_uuid", "created_utc_ns"), where, "创建后不变的字段不一致")
        if not h["lifecycle"]:
            need(o["lifecycle"] == 0 and o["committed_file_size"] < h["committed_file_size"], where, "旧槽已封存，或提交后文件没有变长")
            return
        need(same("root_offset", "root_xxh3", "committed_file_size"), where, "封存后没有指向同一个根")
        fingerprint = o["optional_features"] & 1 == h["optional_features"] & 1 and same("source_root_xxh3")
        need(o["lifecycle"] == 0 or fingerprint and same("lifecycle", "failure_code"), where, "封存标记或主文件指纹不一致")
        need(h["commit_seq"] - self.root["root_seq"] == (2 if o["lifecycle"] else 1), where, "root_seq 与封存次数不符")
        self._warn(o["lifecycle"] == 0, "头部", "已失去冗余，封存标记只写入了一个槽")

    def _verify_definitions(self, scans):
        """§4、§5.1 中区域、拼接组和跨对象的引用。"""
        regions, groups = self.regions(), self.scan_groups()
        rids, done = [d["region_id"] for d in regions], {(s.index, s.scan_id) for s in scans if s.state == 1}
        unique(rids, "目录", "region_id")
        unique([d["group_id"] for d in groups], "目录", "group_id")
        for i, d in enumerate(regions):
            where, bounds = f"REGION_DEF {i}", take(d, f"REGION_DEF {i}", bounds="dict?")[0]
            lo, hi, _ = take(bounds, where, min="nums", max="nums", unit="str") if bounds is not None else ([0], [0], "")
            need(1 <= len(lo) == len(hi) <= 3 and all(a <= b for a, b in zip(lo, hi)), where, "bounds 的 min、max 应等长、为 1～3 个分量，且 min 不大于 max")
        for where, d in [(f"SCAN_DEF {s.index}", s.public) for s in scans] + [(f"SCAN_GROUP_DEF {i}", d) for i, d in enumerate(groups)]:
            need(set(take(d, where, region_refs="names?")[0] or []) <= set(rids), where, "region_refs 引用了没有声明的区域")
        for s in scans:
            for t in s.public.get("reinspection_targets") or []:
                i = t.get("target_scan_index")
                need(i is None or 0 <= i < s.index and scans[i].scan_id == t["target_scan_id"], f"SCAN_DEF {s.index}", f"重检目标 {t} 不合法")
        for i, d in enumerate(groups):
            where = f"SCAN_GROUP_DEF {i}"
            _, members = take(d, where, role=("stitched_composite", "reinspection_set", "multi_pass_set", "custom"), members="list")
            members = [tuple(take(m, where, scan_index="int", scan_id="str")) for m in members]
            unique(members, where, "成员")
            need(members and set(members) <= done, where, f"没有成员，或 {sorted(set(members) - done)} 不是已完成的 Scan")

    def _verify_scan(self, s: Scan, runs) -> int:
        """核对一个 Scan 的覆盖、全部数据和统计，返回留存的波数。"""
        runs.pop((K_SCAN, 0, s.index))
        kept, tasks = 0, [(K_SHARD, g) for g in range(len(s.layout.groups))] + [(K_ZONE, 0)] * bool(s.layout.columns)
        for kind, gi in tasks:
            where, q = f"Scan {s.index} kind {kind} 组 {gi}", 0
            for e in runs.pop((kind, gi, s.index), []):
                need(e.key[3] == q, where, f"帧 {q} 处没有首尾相接，下一块从 {e.key[3]} 开始")
                q += D_DATA.unpack_from(e.detail)[0]
                if kind == K_ZONE:
                    self._verify_zone(self._zone(e, s), s)
                else:
                    kept += self._verify_shard(self._shard(e, s))
            need(q == s.n_frames, where, f"覆盖到 {q}，应为 {s.n_frames}")
        return kept

    def _verify_shard(self, sh: Shard) -> int:
        for i, (_, stored, _, fo, n, kk, _, _) in enumerate(sh.subs):
            missing = ~sh.valid[fo:fo + n, kk & 0xFFFF:(kk & 0xFFFF) + (kk >> 16)]
            need(not stored or not self._subchunk(sh, i)[missing].any(), f"{sh.where} 子块 {i}", "未留存的槽位样本不为 0")
        return int(sh.valid.sum())

    def _verify_zone(self, z: Zone, s: Scan):
        cols = {}
        for i, c in enumerate(s.layout.columns):
            data, valid = cols[c.name] = self._zone_column(z, i, c)
            need(z.items[i][2] != 1 or not data.view(uint_dtype(c.dtype))[~valid].any(), f"{z.where} 列 {c.name}", "空格的数据不为 0")
            need(c.role not in VALUE_LIMIT or data.max() <= VALUE_LIMIT[c.role], f"{z.where} 列 {c.name}", f"{c.role} 有表外的值")
        flags, _, *got = D_STATS.unpack_from(z.entry.detail, 16)
        want = zone_stats(s.layout, cols)
        need((flags, *got) == want, z.where, f"统计 {(flags, *got)} 与列数据算出的 {want} 不符")

    def _verify_raster(self, r: Raster):
        """解出全部瓦片，核对状态、来源标志的取值，以及无效格的数值为 0。"""
        status = {p.name: next(q.name for q in r.grid.planes if q.role == "status" and q.of in (None, p.name))
                  for p in r.grid.planes if p.role == "value"}
        sources = [i for i, _ in r.grid.sources] + [0xFFFFFFFF]
        for tiles in self._tile_sets(r):
            for p in r.grid.planes:
                a, where = tiles[p.name], f"{r.where} 平面 {p.name}"
                need(p.role not in VALUE_LIMIT or a.max() <= VALUE_LIMIT[p.role], where, f"{p.role} 有表外的值")
                if p.role == "value":
                    need(not a.view(uint_dtype(p.dtype))[:, tiles[status[p.name]][0] != 1].any(), where, "状态不是有效的格不为 0")
                if p.role == "source_scan":
                    need(np.isin(a, sources).all(), where, "来源 Scan 不在 source_scans 中")

    def _verify_extents(self, entries):
        """可达 Record 两两不重叠；Record 之后到 8 字节边界的空隙应为 0。"""
        ext = [(e.off, e.off + 32 + e.payload_len) for e in entries]
        ext += [(p.off, p.off + PAGE_SIZE) for p in self._cache.values() if isinstance(p, Page)]
        ext = sorted(ext + [(self.root["container_meta_offset"], self.meta_end), (self.head["root_offset"], self.head["committed_file_size"])])
        for a, b in zip(ext, ext[1:]):
            need(a[1] <= b[0], f"Record@{b[0]}", f"与 Record@{a[0]} 重叠")
            self._warn(any(self._read(a[1], align(a[1], 8) - a[1], b[0], "对齐空隙")), f"Record 末尾 {a[1]}", "对齐空隙不为 0")

    def verify_source(self, main: "RefReader"):
        """§8.3 旁路与主文件配对，并核对派生图引用的 Scan、帧号和流号都存在。"""
        h, m = self.head, main.head
        need(h["file_role"] == 2 and m["file_role"] == 1 and h["source_file_uuid"] == m["file_uuid"], "配对", "source_file_uuid 与主文件不符")
        declared, equal = h["optional_features"] & 1, m["lifecycle"] and h["source_root_xxh3"] == m["root_xxh3"]
        need(equal or not declared, "配对", "source_root_xxh3 与封存后的主文件不符")
        done = {(s.index, s.scan_id): s for s in main.scans() if s.state == 1}
        for r in self.rasters():
            need(set(r.grid.sources) <= set(done), r.where, "source_scans 不是主文件中已完成的 Scan")
            origin = {q.of: q.name for q in r.grid.planes if q.role == "source_scan"}
            tops = {key[0]: {"source_frame": done[key].n_frames, "source_stream": done[key].layout.streams} for key in r.grid.sources}
            checked = [(p, origin.get(p.of, origin.get(None))) for p in r.grid.planes if p.role in ("source_frame", "source_stream")]
            for tiles in self._tile_sets(r) if checked else ():
                for p, name in checked:
                    a, where = tiles[p.name], f"{r.where} 平面 {p.name}"
                    used = a != np.iinfo(a.dtype).max
                    scan = tiles[name] if name else np.full(a.shape, r.grid.sources[0][0], "<u4")
                    need(np.isin(scan[used], list(tops)).all(), where, "有来源帧或流，却没有来源 Scan")
                    for i, top in tops.items():
                        v = a[used & (scan == i)]
                        need(not len(v) or v.max() < top[p.role], where, f"来源超出 Scan {i} 的范围 {top[p.role]}")


# ---------------------------------------------------------------- 命令行

def show(fields: dict) -> dict:
    """把槽或根的字段转成 JSON 可表示的形式：UUID 用标准写法，摘要用十六进制。"""
    out = {}
    for k, v in fields.items():
        if not k.startswith("_") and k not in ("magic", "valid", "error"):
            out[k] = (str(uuid.UUID(bytes=v)) if k.endswith("uuid") else f"0x{v:016x}" if k.endswith("xxh3")
                      else v.rstrip(b"\0").decode("utf-8", "replace") if isinstance(v, bytes) else v)
    return out


def dump(path, intent="sealed") -> dict:
    """列出整个文件，供与其他实现比对。各摘要都是 SHA-256，输入是下列逻辑数组的字节：
    按 C 次序（最后一维变化最快）紧密排列，元素为声明的 dtype、小端，浮点数保持原位型。

      groups[].samples_sha256         [帧, 流, 样本]，未留存的波全为 0
      groups[].validity_sha256        [帧, 流]，每项一个字节，留存为 1、未留存为 0
      columns[].data_sha256           [帧, 格, 分量]，空格全为 0；格的次序同 scope（事件下标或全局流号）
      columns[].validity_sha256       [帧, 格]，每项一个字节，有值为 1、空为 0
      rasters[].planes[].data_sha256  [分量, 行, 列]，points 为 [分量, 点, 1]
      *_json_sha256                   文件中 JSON 原文的字节；没有专属定义时为空字节串
    """
    def sha(b):
        return hashlib.sha256(b).hexdigest()

    def digest(read, kind, group, s, shape):
        """逐块读取并累计摘要，内存只与一个数据块的大小有关。"""
        a, b, n = hashlib.sha256(), hashlib.sha256(), 0
        for e in r._cover(kind, group, s, 0, s.n_frames):
            data, ok = read(e.key[3], min(s.n_frames, e.key[3] + D_DATA.unpack_from(e.detail)[0]))
            a.update(data.tobytes())
            b.update(ok.tobytes())
            n += int(ok.sum())
        return [s.n_frames, *shape], n, a.hexdigest(), b.hexdigest()
    r = RefReader(path, intent)
    entries, scans, rasters = r.walk(), [], []
    count = Counter(e.key[:3] for e in entries)
    for s in r.scans():
        groups, columns = [], []
        for gi, g in enumerate(s.layout.groups):
            shape, n, a, b = digest(lambda f0, f1: r.read_waves(s, gi, f0, f1), K_SHARD, gi, s, (g.streams, g.samples))
            groups.append({"name": g.name, "dtype": g.dtype, "shape": shape, "shards": count[K_SHARD, gi, s.index],
                           "retained": n, "samples_sha256": a, "validity_sha256": b})
        for c in s.layout.columns:
            shape, n, a, b = digest(lambda f0, f1: r.read_column(s, c.name, f0, f1), K_ZONE, 0, s, (c.slots, c.components))
            columns.append({"name": c.name, "dtype": c.dtype, "shape": shape, "non_null": n, "data_sha256": a, "validity_sha256": b})
        scans.append({"scan_index": s.index, "scan_id": s.scan_id, "n_frames": s.n_frames, "storage_state": s.state,
                      "end_status": s.end_status, "end_reason_code": s.reason, "pattern_check": s.pattern_check,
                      "public": s.public, "public_json_sha256": sha(s.public_raw), "pattern": s.pattern,
                      "pattern_json_sha256": sha(s.pattern_raw), "zones": count[K_ZONE, 0, s.index], "groups": groups, "columns": columns})
    for x in r.rasters():
        planes = [{"name": p.name, "role": p.role, "dtype": p.dtype, "shape": [p.components, x.grid.height, x.grid.width],
                   "data_sha256": sha(r.read_plane(x, p.name).tobytes())} for p in x.grid.planes]
        rasters.append({"raster_id": x.grid.raster_id, "definition": x.definition, "definition_json_sha256": sha(x.definition_raw),
                        "tiles": len(x.tiles), "planes": planes})
    pages = sum(isinstance(p, Page) for p in r._cache.values())
    return {"selected_slot": r.slot_index,
            "slots": [{"valid": s["valid"], **(show(s) if s["valid"] else {"error": s["error"]})} for s in r.slots],
            "root": show(r.root), "directory": {"levels": r.top.level + 1 if r.top else 0, "pages": pages, "entries": len(entries)},
            "container_meta": r.meta, "regions": r.regions(), "scan_groups": r.scan_groups(), "scans": scans, "rasters": rasters}


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="USS 参考读端：verify 核对全部规则，dump 列出内容与摘要（JSON）")
    ap.add_argument("command", choices=("verify", "dump"))
    ap.add_argument("file")
    ap.add_argument("--source", help="verify 旁路时一并核对的主文件")
    how = ap.add_mutually_exclusive_group()
    how.add_argument("--recover", dest="intent", action="store_const", const="recover", default="sealed", help="只读恢复，接受未封存文件")
    how.add_argument("--live", dest="intent", action="store_const", const="live", help="边写边读，接受未封存文件")
    args = ap.parse_args(argv)
    try:
        if args.command == "dump":
            out = dump(args.file, args.intent)
        else:
            reader = RefReader(args.file, args.intent)
            out = reader.verify()
            if args.source:
                reader.verify_source(RefReader(args.source))
    except (UssFormatError, OSError) as err:
        print(f"错误：{err}", file=sys.stderr)
        return 1
    except MemoryError:                                              # 文件可能合法，只是解开后的内容比可用内存大
        print("内存不足，无法判断文件是否有误", file=sys.stderr)
        return 2
    json.dump(out, sys.stdout, ensure_ascii=False, indent=1)
    print()
    invalid = [f"{k}：{v}" for k, v in out.get("patterns", {}).items() if v.startswith("invalid")]
    for line in invalid:
        print(f"专属定义不成立，波形和列仍可读取：{line}", file=sys.stderr)
    return 1 if invalid else 0


if __name__ == "__main__":
    sys.exit(main())
