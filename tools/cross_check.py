"""C++ 库与独立参考实现互相核对。

    python3 cross_check.py <共享库> <部分> [种子]

    samples      参考实现写的样例由 C++ 库读取，与 expected.json 中的摘要比较；派生图改由库写，再由参考实现核对
    definitions  两边都接受原定义，都拒绝同一批不成立的定义
    written      C++ 库写随机文件，由参考实现逐条核对规则，读回后与写入的数组比较
    mutations    随机改写元数据并重算摘要，两边的结论须相同；都接受时读出的内容也须相同
    cli          共享库旁的 uss-cli：各种文件的退出码，以及补封存后两边都接受

两边只通过格式规范发生联系：库经公开的 C 接口调用，参考实现不含任何来自库的代码。
"""
import memlimit  # noqa: F401  须在 numpy 之前

import copy
import ctypes as ct
import hashlib
import json
import pathlib
import subprocess
import sys
import tempfile
import uuid

import numpy as np

import make_fixtures as fx
import test_ref as cases
import uss_ref as ref

U8, U32, I32, U64, I64, P = ct.c_uint8, ct.c_uint32, ct.c_int32, ct.c_uint64, ct.c_int64, ct.c_void_p
DTYPES = ("", "i1", "u1", "<i2", "<u2", "<i4", "<u4", "<i8", "<u8", "<f4", "<f8")
LZ4, ZSTD, NONE = 0, 1, 2
SEALED, LIVE, RECOVER = 0, 1, 2


def struct(name, *fields):
    return type(name, (ct.Structure,), {"_fields_": [("struct_size", U32), *fields]})


WriterOptions = struct("WriterOptions", ("flags", U32), ("meta", ct.c_char_p), ("meta_len", U64), ("uuid", U8 * 16))
ScanOptions = struct("ScanOptions", ("flags", U32), ("public", ct.c_char_p), ("public_len", U64), ("pattern", ct.c_char_p), ("pattern_len", U64),
                     ("compression", U32), ("subchunk_bytes", U32), ("shard_bytes", U32), ("stream_tile", U32), ("zone_frames", U32))
Input = type("Input", (ct.Structure,), {"_fields_": [("data", P), ("data_len", U64), ("valid", P), ("valid_len", U64)]})
Batch = struct("Batch", ("groups_n", U32), ("columns_n", U32), ("reserved", U32), ("frames", U64), ("groups", ct.POINTER(Input)), ("columns", ct.POINTER(Input)))
FileInfo = struct("FileInfo", ("lifecycle", U32), ("role", U32), ("failure_code", I32), ("uuid", U8 * 16), ("source_uuid", U8 * 16), ("commit_seq", U64),
                  ("size", U64), ("root_xxh3", U64), ("created", I64), ("committed", I64), ("regions", U32), ("sgroups", U32), ("scans", U32),
                  ("completed", U32), ("active", I32), ("rasters", U32), ("binds", U32), ("format_major", U32), ("format_minor", U32),
                  ("writer_version", ct.c_char * 32))
VerifyOptions = struct("VerifyOptions", ("flags", U32), ("intent", U32), ("reserved", U32), ("progress", P), ("progress_user", P))
ScanInfo = struct("ScanInfo", ("state", U32), ("end", U32), ("reason", I32), ("frames", U64), ("events", U32), ("groups", U32), ("streams", U32),
                  ("columns", U32), ("pattern_check", U32))
GroupInfo = struct("GroupInfo", ("dtype", U32), ("width", U32), ("streams", U32), ("first", U32), ("samples", U32))
ColumnInfo = struct("ColumnInfo", ("dtype", U32), ("width", U32), ("components", U32), ("scope", U32), ("slots", U32), ("nullable", U32),
                    ("name", ct.c_char * 64), ("role", ct.c_char * 32))
WaveRequest = struct("WaveRequest", ("flags", U32), ("scan", U32), ("group", U32), ("indices", P), ("start", U64), ("count", U64),
                     ("stream_start", U32), ("stream_count", U32), ("sample_start", U32), ("sample_count", U32), ("budget", U64))
RasterInfo = struct("RasterInfo", ("planes", U32), ("height", U32), ("width", U32), ("tile_height", U32), ("tile_width", U32))
PlaneInfo = struct("PlaneInfo", ("dtype", U32), ("width", U32), ("components", U32), ("of", I32), ("name", ct.c_char * 64), ("role", ct.c_char * 32))


class LibError(Exception):
    """库返回的错误：args 为 (错误名, 说明)。"""


class Lib:
    """按名字调用 uss_core_*，出错时抛出库给出的说明。整数参数一律显式给出宽度。"""

    def __init__(self, path):
        self.path = pathlib.Path(path).resolve()
        self.dll = ct.CDLL(str(self.path))
        self.dll.uss_core_version.restype = ct.c_char_p
        ver_str = self.dll.uss_core_version().decode()
        ver_parts = tuple(int(x) for x in ver_str.split(".")[:2])
        if ver_parts < (0, 2):
            raise RuntimeError(f"cross_check 需要库版本 >= 0.2（uss_core_writer_close 返回 uss_status），当前为 {ver_str}")
        self.dll.uss_core_last_error.restype = ct.c_char_p
        self.dll.uss_core_report_json.restype = self.dll.uss_core_error_name.restype = ct.c_char_p
        self.dll.uss_core_report_json.argtypes = self.dll.uss_core_report_free.argtypes = [P]
        self.dll.uss_core_writer_close.argtypes = self.dll.uss_core_reader_close.argtypes = [P]
        self.dll.uss_core_writer_close.restype = ct.c_int32

    def __call__(self, name, *args):
        status = getattr(self.dll, "uss_core_" + name)(*args)
        if status:
            raise LibError(self.dll.uss_core_error_name(status).decode(), f"{name}：{self.dll.uss_core_last_error().decode()}")

    def info(self, kind, name, *args):
        out = kind(struct_size=ct.sizeof(kind))
        self(name, *args, ct.byref(out))
        return out

    def verify(self, path, intent=SEALED):
        report = P()
        self("verify_file", str(path).encode(), ct.byref(VerifyOptions(struct_size=ct.sizeof(VerifyOptions), intent=intent)), ct.byref(report))
        out = json.loads(self.dll.uss_core_report_json(report))
        self.dll.uss_core_report_free(report)
        return out


def pointer(a):
    return a.ctypes.data_as(P)


def bits(words, frames, slots):
    """库返回的位图展开为 [帧, 格] 的布尔数组。"""
    raw = words.view("u1").reshape(frames, (slots + 31) // 32 * 4)           # 帧数可能为 0，形状须写全
    return np.unpackbits(raw, axis=1, bitorder="little")[:, :slots].astype(bool)


def words(valid):
    pad = -valid.shape[1] % 32
    return np.packbits(np.pad(valid, ((0, 0), (0, pad))), axis=1, bitorder="little").copy()


# ---------------------------------------------------------------- 用库读取

class Reader:
    def __init__(self, lib, path, intent=SEALED):
        self.lib, self.h = lib, P()
        lib("reader_open", str(path).encode(), U32(intent), ct.byref(self.h))
        self.file = lib.info(FileInfo, "reader_file_info", self.h)

    def close(self):
        self.lib.dll.uss_core_reader_close(self.h)

    def json(self, kind, index=0):
        n = U64()
        self.lib("reader_json", self.h, U32(kind), U32(index), None, U64(0), ct.byref(n))
        buf = ct.create_string_buffer(n.value + 1)
        self.lib("reader_json", self.h, U32(kind), U32(index), buf, U64(n.value + 1), ct.byref(n))
        return buf.raw[:n.value]

    def scan(self, i):
        return self.lib.info(ScanInfo, "reader_scan_info", self.h, U32(i))

    def waves(self, scan, group):
        g, n = self.lib.info(GroupInfo, "reader_group_info", self.h, U32(scan), U32(group)), self.scan(scan).frames
        data = np.empty((n, g.streams, g.samples), DTYPES[g.dtype])
        valid = np.empty((n, (g.streams + 31) // 32), "<u4")
        q = WaveRequest(ct.sizeof(WaveRequest), 0, scan, group, None, 0, n, 0, g.streams, 0, g.samples, 0)
        self.lib("reader_read_waves", self.h, ct.byref(q), pointer(data), U64(data.nbytes), pointer(valid), U64(valid.nbytes))
        return data, bits(valid, n, g.streams)

    def column(self, scan, i):
        c, n = self.lib.info(ColumnInfo, "reader_column_info", self.h, U32(scan), U32(i)), self.scan(scan).frames
        data = np.empty((n, c.slots, c.components), DTYPES[c.dtype])
        valid = np.empty((n, (c.slots + 31) // 32), "<u4")
        self.lib("reader_read_column", self.h, U32(scan), U32(i), U64(0), U64(n), pointer(data), U64(data.nbytes), pointer(valid), U64(valid.nbytes))
        return c.name.decode(), data, bits(valid, n, c.slots)

    def plane(self, raster, i):
        r = self.lib.info(RasterInfo, "reader_raster_info", self.h, U32(raster))
        p = self.lib.info(PlaneInfo, "reader_plane_info", self.h, U32(raster), U32(i))
        data = np.empty((r.height, r.width, p.components), DTYPES[p.dtype])
        self.lib("reader_read_plane", self.h, U32(raster), U32(i), U32(0), U32(r.height), U32(0), U32(r.width), pointer(data), U64(data.nbytes))
        return p.name.decode(), np.moveaxis(data, 2, 0).copy()


def sha(b):
    return hashlib.sha256(b).hexdigest()


def same(a, b, what):
    if a != b:
        raise AssertionError(f"{what} 不一致：\n  库：{a}\n  参考：{b}")


def check_fixture(lib, path, expected, warned=False):
    """库读出的每一项都与 expected 相符；warned 为真时允许核验带提示。"""
    intent = RECOVER if expected["slots"][expected["selected_slot"]]["lifecycle"] == 0 else SEALED
    r, name, slot, root = Reader(lib, path, intent), path.name, expected["slots"][expected["selected_slot"]], expected["root"]
    f = r.file
    same([f.commit_seq, f.lifecycle, f.role, f.failure_code, f.size, f"0x{f.root_xxh3:016x}", f.regions, f.sgroups, f.scans, f.completed, f.active, f.rasters, f.binds],
         [slot[k] for k in ("commit_seq", "lifecycle", "file_role", "failure_code", "committed_file_size", "root_xxh3")]
         + [root[k] for k in ("n_regions", "n_scan_groups", "n_scans", "n_scans_completed", "active_scan", "n_rasters")] + [slot["optional_features"] & 1], name + " 头部")
    same(json.loads(r.json(0)), expected["container_meta"], name + " 容器信息")
    for kind, key in ((3, "regions"), (4, "scan_groups")):
        same([json.loads(r.json(kind, i)) for i in range(len(expected[key]))], expected[key], f"{name} {key}")
    checks = {"checked": 1, "not_checked:unknown_pattern": 0, "not_checked:unsupported_version": 0}
    for i, s in enumerate(expected["scans"]):
        info, where = r.scan(i), f"{name} Scan {i}"
        same([info.state, info.end, info.reason, info.frames, info.pattern_check], [s["storage_state"], s["end_status"], s["end_reason_code"], s["n_frames"],
             checks[s["pattern_check"]]], where)
        same([sha(r.json(1, i)), sha(r.json(2, i))], [s["public_json_sha256"], s["pattern_json_sha256"]], where + " 定义原文")
        for gi, g in enumerate(s["groups"]):
            data, ok = r.waves(i, gi)
            same([list(data.shape), sha(data.tobytes()), sha(ok.tobytes())], [g["shape"], g["samples_sha256"], g["validity_sha256"]], f"{where} 流组 {gi}")
        for ci, c in enumerate(s["columns"]):
            cname, data, ok = r.column(i, ci)
            same([cname, list(data.shape), sha(data.tobytes()), sha(ok.tobytes())], [c["name"], c["shape"], c["data_sha256"], c["validity_sha256"]], f"{where} 列 {ci}")
    for i, x in enumerate(expected["rasters"]):
        same(sha(r.json(5, i)), x["definition_json_sha256"], f"{name} 派生图 {i} 定义原文")
        for pi, p in enumerate(x["planes"]):
            pname, data = r.plane(i, pi)
            same([pname, list(data.shape), sha(data.tobytes())], [p["name"], p["shape"], p["data_sha256"]], f"{name} 派生图 {i} 平面 {pi}")
    r.close()
    report = lib.verify(path, intent)
    same([report["passed"], report["warnings"] if not warned else []], [True, []], name + " 核验")


# ---------------------------------------------------------------- 用库写入

class Writer:
    """与 RefWriter 同名的一组方法，内部调用 C++ 库；同样的数组留一份供比较。"""

    def __init__(self, lib, path, meta=None, source=None):
        path.unlink(missing_ok=True)
        self.lib, self.h, self.scans, self.rasters = lib, P(), [], []
        raw = b"" if meta is None else fx.compact(meta)
        opt = WriterOptions(ct.sizeof(WriterOptions), 0, raw or None, len(raw))
        args = (str(source).encode(),) if source else ()
        lib("sidecar_create" if source else "writer_create", str(path).encode(), *args, ct.byref(opt), ct.byref(self.h))

    def define(self, name, d):
        raw = fx.compact(d)
        self.lib("writer_" + name, self.h, raw, U64(len(raw)), None)

    def begin(self, public, pattern, compression=LZ4, **layout):
        a, b = fx.compact(public), fx.compact(pattern)
        self.lib("writer_begin_scan", self.h, ct.byref(ScanOptions(ct.sizeof(ScanOptions), 0, a, len(a), b, len(b), compression, **layout)), None)
        self.scans.append((public, a, b, []))

    def append(self, groups, columns):
        keep, inputs = [], []
        for data, valid in [*groups, *columns.values()]:
            data = np.ascontiguousarray(data)
            v = None if valid is None else words(valid)
            keep += [data, v]
            inputs.append(Input(pointer(data), data.nbytes, None if v is None else pointer(v), 0 if v is None else v.nbytes))
        n = len(groups)
        g, c = (Input * n)(*inputs[:n]), (Input * len(columns))(*inputs[n:])
        self.lib("writer_append", self.h, ct.byref(Batch(ct.sizeof(Batch), n, len(columns), 0, len(groups[0][0]), g, c)))
        self.scans[-1][3].append((groups, columns))

    def flush(self):
        self.lib("writer_flush", self.h)

    def complete(self, end=1, reason=0):
        self.lib("writer_complete_scan", self.h, U32(end), I32(reason))

    def cancel(self, reason=0):
        self.lib("writer_cancel_empty_scan", self.h, I32(reason))

    def raster(self, d, arrays, compression=LZ4):
        raw, planes = fx.compact(d), [np.ascontiguousarray(np.moveaxis(arrays[p["name"]], 0, 2)) for p in d["planes"]]
        inputs = (Input * len(planes))(*[Input(pointer(a), a.nbytes, None, 0) for a in planes])
        self.lib("writer_add_raster", self.h, raw, U64(len(raw)), inputs, U32(len(planes)), U32(compression), None)
        self.rasters.append((raw, d, arrays))

    def seal(self):
        self.lib("writer_seal", self.h)
        self.close()

    def close(self):
        if self.h:
            h, self.h = self.h, P()
            self.lib("writer_close", h)


def equal(got, parts, where):
    """parts 是若干批 (数组, 有效性)，无效处应读回 0。"""
    data, ok = got
    want = np.concatenate([a for a, _ in parts]).copy()
    valid = np.concatenate([np.ones(a.shape[:2], bool) if v is None else v for a, v in parts])
    want.view(f"<u{want.dtype.itemsize}")[~valid] = 0
    if data.shape != want.shape or data.tobytes() != want.tobytes() or not (ok == valid).all():
        raise AssertionError(where + " 与写入内容不一致")


def check_written(lib, path, w, source=None, intent="sealed"):
    """参考实现核对全部规则，并读回库写下的每个数组。"""
    r = ref.RefReader(path, intent)
    report = r.verify()
    same([v for v in report.get("patterns", {}).values() if not v.startswith("checked")], [], path.name + " 专属定义")
    same(r.warnings, [], path.name + " 提示")
    if source:
        r.verify_source(ref.RefReader(source))
    scans = r.scans()
    same(len(scans), len(w.scans), path.name + " Scan 数")
    for s, (public, a, b, frames) in zip(scans, w.scans):
        where = f"{path.name} Scan {s.index}"
        same((s.public_raw, s.pattern_raw), (a, b), where + " 定义原文")
        if not frames:
            continue
        for gi in range(len(public["groups"])):
            equal(r.read_waves(s, gi), [g[gi] for g, _ in frames], f"{where} 流组 {gi}")
        for c in public["columns"]:
            equal(r.read_column(s, c["name"]), [cols[c["name"]] for _, cols in frames], f"{where} 列 {c['name']}")
    for x, (raw, d, arrays) in zip(r.rasters(), w.rasters):
        same(x.definition_raw, raw, x.where + " 定义原文")
        for p in d["planes"]:
            if r.read_plane(x, p["name"]).tobytes() != arrays[p["name"]].tobytes():
                raise AssertionError(f"{x.where} 平面 {p['name']} 与写入内容不一致")


def random_scan(rng, sid, big):
    """随机定义：单晶或相控阵、若干流组和列；返回定义与逐批产生数据的函数。"""
    array = bool(rng.integers(2))
    k = [int(rng.integers(1, 70 if big else 5)) for _ in range(1 if array else int(rng.integers(1, 4)))]
    events = k[0] if array else int(rng.integers(1, 4))
    kinds = [str(rng.choice(["i8", "u8", "i16", "u16", "i32", "u32", "f32"])) for _ in k]
    samples = [int(rng.integers(1, 200)) for _ in k]
    owner = [[q if array else int(rng.integers(events)) for q in range(n)] for n in k]
    groups = [{"name": f"G{i}", "signal": fx.signal(kinds[i], samples[i]), "streams": [{"id": f"W{i}-{q}", "event": owner[i][q]} for q in range(k[i])]} for i in range(len(k))]
    total = sum(k)
    spec = [("t", "timestamp_mono_ns", "i64", 1, "frame"), ("cell", "cell", "i32", int(rng.integers(1, 4)), str(rng.choice(["frame", "stream"]))),
            ("hit", "surface_point", str(rng.choice(["f32", "f64"])), 3, "stream"), ("st", "device_status", "u16", 2, "event"),
            ("q", "quality", "u8", 1, str(rng.choice(["frame", "event", "stream"]))), ("x", "custom", str(rng.choice(["i8", "u32", "u64", "f64"])), int(rng.integers(1, 17)), "frame")]
    spec = [c for c in spec if rng.random() < 0.75]
    columns = [fx.column(n, r, d, c, s, nullable=r != "quality" and bool(rng.integers(2))) for n, r, d, c, s in spec]
    names = {c[0] for c in spec}
    public = fx.public(sid, "uss.phased-array" if array else "uss.single-element", [{"id": f"E{i}"} for i in range(events)], groups, columns,
                       zone_stats={key: col for key, col in (("time", "t"), ("cell", "cell"), ("xyz", "hit")) if col in names})
    if array:
        law = lambda i: {"law_id": f"L{i}", "tx_probe_id": "A", "rx_probe_id": "A", "tx_elements": [i % 64], "tx_delays_ns": [0], "rx_elements": [i % 64, 63 - i % 32], "rx_delays_ns": [0, 2.5]}
        pattern = {"array_probes": [{"probe_id": "A", "name": "64", "element_count": 64, "topology": "linear_1d", "origin_convention": "array_center"}],
                   "focal_laws": [law(i) for i in range(events)], "events": [{"tx_focal_law_id": f"L{i}"} for i in range(events)],
                   "streams": [[{"rx_focal_law_id": f"L{q}"} for q in range(k[0])]]}
    else:
        pattern = {"probes": [{"probe_id": "P"}], "events": [{"tx_probe_id": "P", "tx_channel_id": i} for i in range(events)],
                   "streams": [[{"rx_probe_id": "P", "rx_channel_id": q} for q in range(n)] for n in k], "physics": {}}

    def batch(f0, n):
        def noise(dtype, shape):
            dt = ref.np_dtype(dtype)
            if dtype[0] == "f" and rng.random() < 0.8:                       # 其余时候是任意位型，含 NaN
                return (rng.random(shape) * 200 - 100).astype(dt)
            return np.frombuffer(rng.bytes(int(np.prod(shape)) * dt.itemsize), dt).reshape(shape).copy()

        def mask(slots, p=0.15):
            v = rng.random((n, slots)) >= p
            if rng.random() < 0.3:
                v[:] = rng.random() < 0.5                                    # 整批全有或全无
            return v
        g = [(fx.waves(rng, d, f0, n, a, s) if d != "f32" and rng.random() < 0.7 else noise(d, (n, a, s)), None if rng.random() < 0.2 else mask(a))
             for d, a, s in zip(kinds, k, samples)]
        cols = {}
        for c in columns:
            slots = {"frame": 1, "event": events, "stream": total}[c["scope"]]
            shape = (n, slots, c["components"])
            data = rng.integers(0, 4, shape).astype("u1") if c["role"] == "quality" else rng.integers(-40, 40, shape).astype("<i4") if c["role"] == "cell" else noise(c["dtype"], shape)
            cols[c["name"]] = (data, mask(slots) if c["nullable"] else None)
        return g, cols
    return public, pattern, batch


def write_random(lib, path, seed):
    rng = np.random.default_rng(seed)
    w = Writer(lib, path, {"producer": {"system_name": "互读", "system_version": str(seed)}} if seed % 2 else None)
    w.define("add_region", {"region_index": 0, "region_id": "R", "name": "区域"})
    done = []
    for i in range(int(rng.integers(1, 5))):
        public, pattern, batch = random_scan(rng, f"S{i}", seed % 3 == 0)
        public["region_refs"] = ["R"] if i % 2 else []
        w.begin(public, pattern, int(rng.integers(3)), subchunk_bytes=int(rng.choice([0, 300, 5000])), shard_bytes=int(rng.choice([0, 4000, 60000])),
                stream_tile=int(rng.choice([0, 1, 7])), zone_frames=int(rng.choice([0, 1, 13])))
        if rng.random() < 0.15:
            w.cancel(-3)
            continue
        f0 = 0
        for _ in range(int(rng.integers(1, 8))):
            n = int(rng.integers(1, 60))
            w.append(*batch(f0, n))
            f0 += n
            if rng.random() < 0.5:
                w.flush()
        w.complete(int(rng.integers(1, 4)), int(rng.integers(-5, 5)))
        done.append({"scan_index": i, "scan_id": f"S{i}"})
    if len(done) > 1:
        w.define("add_scan_group", {"group_index": 0, "group_id": "G", "role": "multi_pass_set", "members": done})
    if done:
        w.seal()
    else:                                                                     # 全部取消：不能封存，留给只读恢复
        w.close()
    return w, "sealed" if done else "recover"


# ---------------------------------------------------------------- 各部分

def part_samples(lib, work, _):
    expected = json.loads((fx.OUT / "expected.json").read_text(encoding="utf-8"))
    for name, e in expected.items():
        check_fixture(lib, fx.OUT / name, e)
    side, main_file = Reader(lib, fx.OUT / "sidecar.uss"), Reader(lib, fx.OUT / "single.uss")
    lib("reader_match_sidecar", main_file.h, side.h)
    side.close(), main_file.close()

    original, path = ref.RefReader(fx.OUT / "sidecar.uss"), work / "sidecar.uss"
    w = Writer(lib, path, source=fx.OUT / "single.uss")
    for i, x in enumerate(original.rasters()):
        w.raster(x.definition, {p.name: original.read_plane(x, p.name) for p in x.grid.planes}, i)
    w.seal()
    check_written(lib, path, w, source=fx.OUT / "single.uss")
    return f"库读取 {len(expected)} 个样例一致；库写的旁路由参考实现核对一致"


def part_definitions(lib, work, _):
    """不成立的定义取自 test_ref 的用例表，在那里已由参考实现拒绝。"""
    def refused(run, name):
        try:
            run()
        except LibError as err:
            if err.args[0] == "INVALID_DEFINITION":
                return 1
            raise
        accepted.append(name)
        return 0

    def begin(public, pattern):
        w = Writer(lib, work / "x.uss")
        try:
            w.define("add_region", {"region_index": 0, "region_id": "R1"})
            w.begin(public, pattern)
        finally:
            w.close()

    def changed(good, path, value):
        d = copy.deepcopy(good)
        cases.edit(path, value)(d)
        return d
    n, accepted, single = 0, [], ref.RefReader(fx.OUT / "single.uss").scan(0)
    for name, (path, value) in cases.BAD_PUBLIC.items():
        n += refused(lambda: begin(changed(single.public, path, value), single.pattern), name)
    for base, table in cases.BAD_PATTERN.items():
        s = ref.RefReader(fx.OUT / f"{base}.uss").scan(0)
        begin(s.public, s.pattern)
        for name, (path, value) in table.items():
            n += refused(lambda: begin(s.public, changed(s.pattern, path, value)), name)
    grid = ref.RefReader(fx.OUT / "sidecar.uss").raster(0)
    arrays = {name: np.zeros((1, 1, 1), "u1") for name in ("z", "s", "c", "f2", *(p.name for p in grid.grid.planes))}
    w = Writer(lib, work / "side.uss", source=fx.OUT / "single.uss")
    for name, (path, value) in cases.BAD_RASTER.items():
        n += refused(lambda: w.raster(changed(grid.definition, path, value), arrays), name)
    w.close()
    if accepted:
        raise AssertionError(f"库没有拒绝：{accepted}")
    return f"{n} 种不成立的定义两边都拒绝"


def part_written(lib, work, seed):
    rounds = range(seed * 1000, seed * 1000 + 60)
    for i in rounds:
        path = work / f"random{i}.uss"
        w, intent = write_random(lib, path, i)
        check_written(lib, path, w, intent=intent)
        path.unlink()
    return f"库写的 {len(rounds)} 个随机文件由参考实现核对一致"


def part_mutations(lib, work, seed):
    path, both, neither, differ = work / "x.uss", 0, 0, []
    for name, intent, buf in cases.mutations(seed, 150):
        path.write_bytes(buf)
        try:
            report = ref.RefReader(path, intent).verify()
            a = next((v for v in report["patterns"].values() if v.startswith("invalid")), None)
        except ref.UssFormatError as err:
            a = str(err)
        try:
            report = lib.verify(path, RECOVER if intent == "recover" else SEALED)
            b = None if report["passed"] else json.dumps(report["errors"][:1], ensure_ascii=False)
        except LibError as err:
            if err.args[0] in ("OUT_OF_MEMORY", "INTERNAL", "INVALID_ARGUMENT", "IO"):
                raise                                                        # 损坏的文件应得到格式错误
            b = " ".join(err.args)
        if (a is None) != (b is None):
            differ.append(f"{name}\n    参考：{a or '接受'}\n    库：{b or '接受'}")
        elif a is None:
            check_fixture(lib, path, ref.dump(path, intent), warned=True)
            both += 1
        else:
            neither += 1
    if differ:
        raise AssertionError(f"{len(differ)} 处结论不同：\n" + "\n".join(differ))
    return f"{both + neither} 次改写：两边都拒绝 {neither} 次，都接受且内容一致 {both} 次"


def part_cli(lib, work, _):
    def run(code, *args):
        done = subprocess.run([lib.path.with_name("uss-cli"), *map(str, args)], capture_output=True, text=True)
        same(done.returncode, code, f"uss-cli {' '.join(map(str, args))} 的退出码（{done.stderr.strip()[:200]}）")
        return done.stdout
    names = [f"{n}.uss" for n in fx.FIXTURES]
    for name in names:
        run(0, "inspect", fx.OUT / name)
        for flag in ((), ("--structure-only",)):
            run(2 if name == "live.uss" else 0, "verify", fx.OUT / name, *flag)
            run(0, "recover", fx.OUT / name, *flag)
    p, path = cases.Patcher(fx.OUT / "live.uss", "recover"), work / "x.uss"
    p.put(p.root + cases.COUNTS["n_regions"][0], "I", 0x80000000)              # 按它建列表会耗尽内存
    path.write_bytes(p.reseal().buf)
    for command in ("inspect", "recover"):
        run(2, command, path)
    raw = bytearray((fx.OUT / "single.uss").read_bytes())
    good = cases.Patcher(fx.OUT / "single.uss")
    shard = next(e for e in good.entries if e.key == cases.SHARD0)
    raw[shard.off + good._segments(shard)[0][1]] ^= 1                          # 波形数据坏一位
    path.write_bytes(raw)
    run(0, "inspect", path)
    same(json.loads(run(1, "verify", path))["passed"], False, "坏了一位的文件")
    path.write_bytes((fx.OUT / "live.uss").read_bytes())
    run(0, "recover", path, "--repair-seal", 9)
    run(0, "verify", path)
    sealed = path.read_bytes()
    run(0, "recover", path, "--repair-seal", 5)                                # 已封存：可以重复执行，内容不变
    same(sha(path.read_bytes()), sha(sealed), "再次补封存后的文件")
    r = ref.RefReader(path)
    r.verify()
    same([r.head["lifecycle"], r.head["failure_code"], r.warnings], [2, 9, []], "补封存后的头部")
    source, x = fx.OUT / "single.uss", ref.RefReader(fx.OUT / "sidecar.uss").raster(0)
    side, main_head = {p.name: ref.RefReader(fx.OUT / "sidecar.uss").read_plane(x, p.name) for p in x.grid.planes}, ref.RefReader(source).head
    w = Writer(lib, path, source=source)                                       # 旁路没有帧，有派生图就可以带失败标记封存
    w.close()
    run(2, "recover", path, "--repair-seal", 6)
    path.unlink()
    w = Writer(lib, path, source=source)
    w.raster(x.definition, side)
    w.close()
    run(0, "recover", path, "--repair-seal", 6)
    check_written(lib, path, w, source=source)
    for rasters, code in ((1, 0), (0, 1)):
        path.unlink()
        w = ref.RefWriter(path, uuid.UUID(int=77), source=(main_head["file_uuid"], main_head["root_xxh3"]))
        if rasters:
            w.add_raster(x.definition, side)
            w.seal_with_failure(6)
        else:
            w._seal(lifecycle=2, failure_code=6)                               # 不合规：没有任何内容
        run(code, "verify", path)
        try:
            ref.RefReader(path).verify()
        except ref.UssFormatError:
            same(rasters, 0, "参考实现拒绝的旁路")
        else:
            same(rasters, 1, "参考实现接受的旁路")
    run(2, "verify")
    return f"{len(names)} 个样例、离谱计数、坏位、补封存的退出码都相符"


def main(library, part, seed="0"):
    with tempfile.TemporaryDirectory(prefix="uss-cross-") as work:
        print(f"{part}：{globals()['part_' + part](Lib(library), pathlib.Path(work), int(seed))}")


if __name__ == "__main__":
    main(*sys.argv[1:])
