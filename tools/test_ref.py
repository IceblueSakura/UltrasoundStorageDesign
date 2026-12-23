"""uss_ref 的自检：可重现性、局部读取、头部与封存、定义规则、派生图、损坏用例和两种随机改写。

    python3 test_ref.py [-v] [用例名 …]

不写用例名就全部运行；-v 打印每个损坏用例的报错文字。损坏用例分两类：只改字节，应被摘要挡住；
改字节后把沿途摘要全部重算，应被结构或语义规则挡住。整个测试在 memlimit 的内存上限之内运行。
"""
import memlimit  # noqa: F401  须在 numpy 之前
import copy
import fcntl
import json
import pathlib
import struct
import subprocess
import sys
import tempfile
import time
import uuid

import numpy as np

import make_fixtures as mk
import uss_ref as u

HERE = pathlib.Path(__file__).resolve().parent
FIX = HERE.parent / "tests" / "fixtures"


class Patcher:
    """记下原文件的结构；改动字节后可按原结构自下而上重算全部摘要。"""

    def __init__(self, path, intent="sealed"):
        self.buf, self.r = bytearray(pathlib.Path(path).read_bytes()), u.RefReader(path, intent)
        self.entries, self.root = self.r.walk(), self.r.head["root_offset"]
        self.pages = [p for p in self.r._cache.values() if isinstance(p, u.Page)]
        self.place = {e.off: p.off + 48 + i * 128 for p in self.pages if p.level == 0 for i, e in enumerate(p.items)}

    def leaf(self, *key):
        """叶项在文件中的偏移。"""
        return self.place[self.obj(*key)]

    def obj(self, *key):
        """对象信封在文件中的偏移。"""
        return next(e.off for e in self.entries if e.key == key)

    def put(self, off, fmt, *values):
        struct.pack_into("<" + fmt, self.buf, off, *values)

    def slots(self, field, fmt, *values):
        """两个槽写入同样的值。"""
        for i in (0, 1):
            self.put(i * 4096 + field, fmt, *values)

    def replace(self, key, old: bytes, new: bytes):
        """在对象里做一次等长替换。"""
        i = self.buf.find(old, self.obj(*key))
        assert len(old) == len(new) and i >= 0, old
        self.buf[i:i + len(old)] = new

    def _hash(self, at, off, n):
        self.put(at, "Q", u.xxh(bytes(self.buf[off:off + n])))

    def _envelope(self, off, plen, segmented=False):
        if not segmented:
            self._hash(off + 16, off + 32, plen)
        self._hash(off + 24, off, 24)

    def _segments(self, e):
        """分段对象里每个数据段的 (摘要在文件中的位置, 段偏移, 段长)。"""
        if e.key[0] == u.K_RASTER:
            r = self.r.raster(e.key[3])
            table = u.D_DATA.unpack_from(e.detail)[1] - 32 * len(r.tiles)
            return [(32 + table + 32 * i + 16, t[5][0], t[5][1]) for i, t in enumerate(r.tiles)]
        scan = self.r.scan(e.key[2])
        if e.key[0] == u.K_SHARD:
            return [(64 + 32 * i + 24, s[0], s[1]) for i, s in enumerate(self.r._shard(e, scan).subs)]
        return [(64 + 48 * i + at, off, n) for i, it in enumerate(self.r._zone(e, scan).items)
                for at, off, n in ((32, it[4], it[5]), (40, it[7], it[8]))]

    def reseal(self):
        b = self.buf
        for e in self.entries:
            segmented = u.TYPE_OF_KIND[e.key[0]] in u.SEGMENTED
            if segmented:
                for at, off, n in self._segments(e):
                    if n:
                        self._hash(e.off + at, e.off + off, n)
                self._hash(self.place[e.off] + 48, e.off + 32, u.D_DATA.unpack_from(e.detail)[1])
            elif e.key[0] == u.K_SCAN:
                a = len(self.r.scan(e.key[2]).public_raw)
                self._hash(e.off + 48, e.off + 64, a)
                self._hash(e.off + 56, e.off + 64 + a, e.payload_len - 32 - a)
            self._envelope(e.off, e.payload_len, segmented)
            b[self.place[e.off] + 32:self.place[e.off] + 40] = b[e.off + 24:e.off + 32]
        for p in sorted(self.pages, key=lambda p: p.level):
            for i, item in enumerate(p.items if p.level else ()):
                b[p.off + 72 + 32 * i:p.off + 80 + 32 * i] = b[item[0] + 16:item[0] + 24]
            self._envelope(p.off, u.PAGE_SIZE - 32)
        root, meta = self.root, self.r.root["container_meta_offset"]
        self._envelope(meta, self.r.meta_end - meta - 32)
        b[root + 80:root + 88] = b[meta + 24:meta + 32]
        if self.r.top:
            b[root + 64:root + 72] = b[self.r.top.off + 16:self.r.top.off + 24]
        self._envelope(root, 96)
        for i, s in enumerate(self.r.slots):
            if s["valid"] and s["root_offset"] == root:
                b[i * 4096 + 88:i * 4096 + 96] = b[root + 16:root + 24]
            self._hash(i * 4096 + 248, i * 4096, 248)
        return self


def rejected(path, buf, intent="sealed"):
    """写出改动后的文件并核对；返回报错文字，没有报错返回 None。其他类型的异常直接抛出。"""
    path.write_bytes(buf)
    error = None
    for run in (lambda: u.RefReader(path, intent).verify(), lambda: u.dump(path, intent)):   # 不先核对就读，也只许抛 UssFormatError
        try:
            run()
        except u.UssFormatError as err:
            error = error or str(err)
    return error


def must_fail(run, text, name):
    try:
        run()
    except u.UssFormatError as err:
        assert text in str(err), f"{name}：报错是「{err}」，应含「{text}」"
        if "-v" in sys.argv:
            print(f"    {name} -> {err}")
        return
    raise AssertionError(f"没有拒绝：{name}")


# ---------------------------------------------------------------- 正常路径

def test_fixtures(tmp):
    subprocess.run([sys.executable, str(HERE / "make_fixtures.py"), str(tmp / "again")], check=True, stdout=subprocess.DEVNULL)
    names = sorted(p.name for p in FIX.iterdir())
    assert names == sorted(p.name for p in (tmp / "again").iterdir())
    assert all((FIX / n).read_bytes() == (tmp / "again" / n).read_bytes() for n in names)
    want = json.loads((FIX / "expected.json").read_text(encoding="utf-8"))
    cli = lambda *args: subprocess.run([sys.executable, str(HERE / "uss_ref.py"), *map(str, args)], capture_output=True)
    for name in mk.FIXTURES:
        extra = ["--recover"] if name == "live" else []
        got = cli("dump", FIX / f"{name}.uss", *extra)
        assert got.returncode == 0 and mk.first_difference(want[f"{name}.uss"], json.loads(got.stdout)) is None, name
    assert cli("dump", FIX / "live.uss").returncode == 1 and cli("verify", FIX / "live.uss", "--live").returncode == 0
    assert cli("verify", FIX / "sidecar.uss", "--source", FIX / "single.uss").returncode == 0
    assert cli("verify", FIX / "sidecar.uss", "--source", FIX / "regions.uss").returncode == 1
    return f"{len(names)} 个文件可重现，命令行 dump 与 expected.json 一致"


def test_partial_reads(tmp):
    """任意帧段、流段的读取等于整读后切片。"""
    rng, n = np.random.default_rng(7), 0
    for name in mk.FIXTURES:
        r = u.RefReader(FIX / f"{name}.uss", "recover")
        for s in r.scans():
            for gi, g in enumerate(s.layout.groups):
                full, ok = r.read_waves(s, gi)
                for _ in range(12):
                    f0, f1 = sorted(rng.integers(0, s.n_frames + 1, 2).tolist())
                    q0, q1 = sorted(rng.integers(0, g.streams + 1, 2).tolist())
                    a, b = r.read_waves(s, gi, f0, f1, q0, q1)
                    assert a.tobytes() == full[f0:f1, q0:q1].tobytes() and (b == ok[f0:f1, q0:q1]).all()
                    n += 1
            for c in s.layout.columns:
                full, ok = r.read_column(s, c.name)
                for _ in range(4):
                    f0, f1 = sorted(rng.integers(0, s.n_frames + 1, 2).tolist())
                    a, b = r.read_column(s, c.name, f0, f1)
                    assert a.tobytes() == full[f0:f1].tobytes() and (b == ok[f0:f1]).all()
                    n += 1
    return f"{n} 次局部读取与整读一致"


def small_writer(path, tiles=None):
    """6 路 8 帧的小文件，数据不压缩，便于直接改字节。tiles 给出时替换子块铺法。"""
    cls = type("W", (u.RefWriter,), {"_tiles": lambda *_: tiles}) if tiles else u.RefWriter
    w = cls(path, uuid.UUID(int=9), sync=False)
    w.begin_scan(mk.public("S1", "org.example.x", [{"id": "E0"}], [{"name": "g", "signal": mk.signal("i16", 16),
                 "streams": {"count": 6, "per_event": 6}}], [mk.column("q", "quality", "u8", scope="stream")]),
                 codecs=0, column_codec=0)
    data = np.random.default_rng(8).integers(-99, 99, (8, 6, 16)).astype("<i2")
    valid = np.ones((8, 6), bool)
    valid[3, 2] = False
    w.append([(data, valid)], {"q": (np.ones((8, 6, 1), np.uint8), None)})
    return w, np.where(valid[:, :, None], data, 0)


def test_tiling(tmp):
    """各帧带可以有不同高度和不同的流切法；不成帧带的铺法要拒绝。"""
    bands = [(0, 3, 0, 2), (0, 3, 2, 4), (3, 1, 0, 6), (4, 4, 0, 1), (4, 4, 1, 1), (4, 4, 2, 4)]
    w, data = small_writer(tmp / "bands.uss", bands)
    w.complete_scan()
    w.seal()
    r = u.RefReader(tmp / "bands.uss")
    r.verify()
    assert (r.read_waves(r.scan(0), 0)[0] == data).all() and (r.read_waves(r.scan(0), 0, 2, 5, 1, 4)[0] == data[2:5, 1:4]).all()
    for i, tiles in enumerate(([(0, 4, 0, 3), (0, 8, 3, 3), (4, 4, 0, 3)], [(0, 8, 0, 3), (0, 8, 3, 2)], [(0, 8, 0, 6), (0, 8, 0, 6)])):
        w, _ = small_writer(tmp / f"bad{i}.uss", tiles)
        w.complete_scan()
        w.seal()
        must_fail(u.RefReader(tmp / f"bad{i}.uss").verify, "首尾相接" if i != 1 else "没有铺满", f"非法铺法 {i}")
    return "帧带铺法可读，砖形、缺角、重复三种铺法被拒绝"


def test_head_and_seal(tmp):
    """写锁、空刷新、写槽中断、两次封存、单槽损坏、截断。"""
    path = tmp / "a.uss"
    w, _ = small_writer(path)
    with open(path, "r+b") as f:
        try:
            fcntl.fcntl(f, fcntl.F_OFD_SETLK, struct.pack("hhqqi", fcntl.F_WRLCK, 0, 2**63 - 2, 1, 0))
            raise AssertionError("第二个写者拿到了锁")
        except OSError:
            pass
    assert u.RefReader(path, "live").verify()["entries"] == 0            # 刚创建：目录为空
    assert w.flush() and not w.flush() and w.base["commit_seq"] == 2     # 没有新内容时不产生提交
    states = [path.read_bytes()]
    w.complete_scan()
    states.append(path.read_bytes())
    w.seal()
    final = path.read_bytes()
    assert w.slots[0]["lifecycle"] == w.slots[1]["lifecycle"] == 1 and len(final) == len(states[1])

    def torn(new, old, slot):                                            # 槽只写了前 100 字节
        buf = bytearray(new)
        buf[slot * 4096 + 100:slot * 4096 + 4096] = old[slot * 4096 + 100:slot * 4096 + 4096]
        return buf

    def check(buf, intent, seq, lifecycle, warned):
        (tmp / "x.uss").write_bytes(buf)
        r = u.RefReader(tmp / "x.uss", intent)
        r.verify()
        assert (r.head["commit_seq"], r.head["lifecycle"]) == (seq, lifecycle)
        assert any("失去冗余" in x for x in r.warnings) == warned, r.warnings
    check(torn(states[1], states[0], 0), "recover", 2, 0, True)          # 第 3 次提交写槽中断，退回第 2 次
    first = states[1][:4096] + final[4096:8192] + states[1][8192:]       # 第一次封存写完（序号 4），第二次还没开始
    check(first, "sealed", 4, 1, True)
    check(torn(final, first, 0), "sealed", 4, 1, True)                   # 第二次封存写槽中断
    check(final, "sealed", 5, 1, False)
    for i in (0, 1):                                                     # 封存后任一槽损坏都照常打开
        buf = bytearray(final)
        buf[i * 4096 + 30] ^= 1
        check(buf, "sealed", 5 - (i == 0), 1, True)
    for name, intent in (("live", "live"), ("live", "recover"), ("single", "sealed")):
        r, raw = u.RefReader(FIX / f"{name}.uss", intent), (FIX / f"{name}.uss").read_bytes()
        (tmp / "x.uss").write_bytes(raw[:r.head["committed_file_size"] - 1])
        must_fail(lambda: u.RefReader(tmp / "x.uss", intent), "被截断", f"{name} 截断后以 {intent} 打开")
    return "写锁、空刷新、写槽中断、两次封存的各个中间状态、单槽损坏、截断"


def test_rasters(tmp):
    """整平面读取、配对，以及内容规则。"""
    r = u.RefReader(FIX / "sidecar.uss")
    c, p = r.rasters()
    amp, status, frame = (r.read_plane(c, n)[0] for n in ("amp", "amp_status", "frame"))
    main = u.RefReader(FIX / "single.uss")
    waves, kept = main.read_waves(main.scan(0), 0)
    y, x = 3, 17                                                         # 由来源帧号回到波形，重算这一格
    f = int(frame[y, x])
    peak = np.abs(waves[f, 0].astype(int) - 128).max() / 1.28
    assert (status[y, x], bool(kept[f, 0])) in ((1, True), (4, False)) and np.float32(peak if kept[f, 0] else 0) == amp[y, x]
    assert (status[5] == 0).all() and r.read_plane(p, "xyz").shape == (3, 37, 1)
    r.verify_source(main)

    d = {"raster_id": "T", "source_scans": [{"scan_index": 0, "scan_id": "S1"}],
         "layout": {"type": "points", "count": 5, "tile_points": 4, "crs_ref": "c"},
         "planes": [{"name": "x", "role": "coord", "dtype": "i32"}, {"name": "s", "role": "status", "dtype": "u8"},
                    {"name": "v", "role": "value", "dtype": "f32", "unit": "mm", "quantity_kind": "depth"},
                    {"name": "f", "role": "source_flags", "dtype": "u8"}, {"name": "n", "role": "source_frame", "dtype": "u64"}]}
    column = lambda dtype, *v: np.array(v, dtype).reshape(1, 5, 1)
    good = {"x": column("<i4", 1, 2, 3, 4, 5), "s": column("u1", 1, 1, 0, 5, 1), "v": column("<f4", 1, 2, 0, 0, 5),
            "f": column("u1", 1, 0, 0, 0, 7), "n": column("<u8", 0, 299, 2**64 - 1, 2**64 - 1, 5)}
    root = main.head["root_xxh3"]

    def build(change, source=(main.head["file_uuid"], root)):
        path = tmp / "side.uss"
        path.unlink(missing_ok=True)
        w = u.RefWriter(path, uuid.UUID(int=3), source=source, sync=False)
        w.add_raster(d, good | change, 0)
        w.seal()
        r = u.RefReader(path)
        r.verify()
        r.verify_source(main)
    build({})
    build({}, (main.head["file_uuid"], None))
    for name, change, text in (("状态值越界", {"s": column("u1", 1, 1, 6, 5, 1)}, "表外"), ("来源标志越界", {"f": column("u1", 8, 0, 0, 0, 0)}, "表外"),
                               ("无效格有数值", {"v": column("<f4", 1, 2, 0, 1, 5)}, "不为 0"), ("来源帧越界", {"n": column("<u8", 0, 300, 0, 0, 0)}, "超出 Scan")):
        must_fail(lambda: build(change), text, name)
    must_fail(lambda: build({}, (main.head["file_uuid"], root ^ 1)), "source_root_xxh3", "主文件指纹不符")
    must_fail(lambda: build({}, (uuid.UUID(int=5).bytes, root)), "source_file_uuid", "主文件不符")

    # 新建旁路时主文件还没有封存，封存旁路时才补填主文件指纹
    path = tmp / "late.uss"
    w = u.RefWriter(path, uuid.UUID(int=4), source=(main.head["file_uuid"], None), sync=False)
    w.add_raster(d, good, 0)
    before = path.read_bytes()
    w.seal(root)
    final = path.read_bytes()
    late = u.RefReader(path)
    late.verify()
    late.verify_source(main)
    assert not late.warnings and all(s["optional_features"] == 1 and s["source_root_xxh3"] == root for s in late.slots)
    half = tmp / "x.uss"                                                 # 只写完第一次封存（序号 3，在槽 0），另一个槽还没有指纹
    assert before[u.DATA_START:] == final[u.DATA_START:]
    half.write_bytes(final[:4096] + before[4096:])
    r = u.RefReader(half)
    r.verify()
    r.verify_source(main)
    assert r.head["commit_seq"] == 3 and r.slots[1]["optional_features"] == 0 and any("失去冗余" in x for x in r.warnings)
    for name, off, fmt, v in (("只有一个封存槽填了指纹", 64, "Q", 0), ("两个封存槽指纹不同", 96, "Q", root ^ 1)):
        p = Patcher(path)
        p.put(off, fmt, v)
        half.write_bytes(p.reseal().buf)
        must_fail(u.RefReader(half).verify, "主文件指纹不一致", name)
    return "平面读回、按来源回查波形、配对、4 种非法内容、2 种错配、封存时补填主文件指纹"


# ---------------------------------------------------------------- 定义规则

def edit(path, value):
    """返回一个改动函数：把 path 指向的键改成 value；value 为 ... 时删除该键。"""
    def change(d):
        for k in path[:-1]:
            d = d[k]
        if value is ...:
            del d[path[-1]]
        elif isinstance(d, list) and path[-1] == len(d):
            d.append(value)
        else:
            d[path[-1]] = value
    return change


SIG = ("groups", 0, "signal")
BAD_PUBLIC = {
    "缺 retention": (("retention",), ...), "retention 不认识": (("retention",), "summary"), "events 为空": (("events",), []),
    "events.id 重复": (("events", 1), {"id": "E0"}), "缺 events.id": (("events", 0), {}), "groups 为空": (("groups",), []),
    "事件下标越界": (("groups", 0, "streams", 0, "event"), 1), "streams.id 重复": (("groups", 1, "streams", 0, "id"), "PE"),
    "规则写法路数不符": (("groups", 0, "streams"), {"count": 3, "per_event": 2}), "scan_id 为 null": (("scan_id",), None),
    "f32 的 adc_signed": (SIG, mk.signal("f32", 8, adc_signed=False)), "log_db 只用一边": (SIG + ("signal_representation",), "log_db"),
    "log_db 缺 ref_db": (SIG, mk.signal("f32", 8, signal_representation="log_db", amplitude_scale_mode="log_db")),
    "一条波超过 16 MiB": (SIG + ("sample_count",), (16 << 20) + 1), "采样间隔为 0": (SIG + ("sample_interval_ns",), 0),
    "整数写成小数": (SIG + ("sample_count",), 64.0), "有效位过多": (SIG + ("adc_effective_bits",), 9),
    "触限上下限颠倒": (SIG + ("saturation_min_val",), 256), "单位为空": (SIG + ("amplitude_unit",), ""),
    "抽取而无 ADC 频率": (SIG + ("compression_mode",), "peak_hold"), "ADC 频率为 0": (SIG + ("adc_sample_rate_hz",), 0),
    "时间戳两分量": (("columns", 0, "components"), 2), "列名过长": (("columns", 5), mk.column("名" * 22, "custom", "u8")),
    "编码器列不是整数": (("columns", 1, "dtype"), "f64"), "编码器缺零点": (("position", "axes", 0, "zero_offset_counts"), ...),
    "没有轴": (("position", "axes"), []), "位置来源为空": (("position", "source"), None), "位置是空对象": (("position",), {}),
    "网格步距为 0": (("cell", "step", 1), 0), "网格轴名缺一个": (("cell", "axis_names"), ["U"]), "版本号缺次版本": (("pattern", "version"), "1"),
    "角色不认识": (("columns", 0, "role"), "timestamp"), "cell 按事件": (("columns", 3, "scope"), "event"),
    "quality 可空": (("columns", 4, "nullable"), True), "quality 两列": (("columns", 5), mk.column("q2", "quality", "u8")),
    "窗口起点两分量": (("columns", 5), mk.column("w", "window_start_ns", "f32", 2)), "列名重复": (("columns", 1, "name"), "mono"),
    "at_event 用于按流的列": (("columns", 4, "at_event"), 0), "gap_before 不可空": (("columns", 5), mk.column("g", "gap_before", "u32")),
    "编码器列不存在": (("position", "axes", 0, "column"), "enc_x"), "来源不认识": (("position", "source"), "guess"),
    "统计列类型不符": (("zone_stats", "time"), "enc_v"), "cell 数组长度": (("cell", "step"), [1]),
    "重检目标两种写法并存": (("reinspection_targets", 0), {"target_scan_id": "S0", "reason": "x", "target_scan_index": 0,
                                                "target_file_uuid": "018f0000-0000-7000-8000-000000000001"}),
    "文件号大写": (("reinspection_targets", 0), {"target_scan_id": "S0", "reason": "x", "target_file_uuid": "018F0000-0000-7000-8000-000000000001"})}
BAD_RASTER = {
    "缺 status": (("planes", 2), {"name": "z", "role": "source_flags", "dtype": "u8", "of": "amp"}), "status 重复": (("planes", 3), {"name": "s", "role": "status", "dtype": "u8"}),
    "value 带 of": (("planes", 0, "of"), "tof"), "of 指向状态平面": (("planes", 5, "of"), "amp_status"),
    "通用与专用来源帧并存": (("planes", 7), {"name": "f2", "role": "source_frame", "dtype": "u64", "of": "amp"}), "分量过多": (("planes", 0, "components"), 17),
    "瓦片总数超过头段上限": (("layout", "height"), 2**31), "来源重复": (("source_scans", 1), {"scan_index": 0, "scan_id": "S1"}),
    "of 不存在": (("planes", 5, "of"), "none"), "grid 带 coord": (("planes", 7), {"name": "c", "role": "coord", "dtype": "f32"}),
    "来源帧 dtype": (("planes", 4, "dtype"), "u32"), "平面名重复": (("planes", 1, "name"), "amp"), "value 缺单位": (("planes", 0, "unit"), ...),
    "来源 Scan 为空": (("source_scans",), []), "多来源缺 source_scan": (("source_scans", 1), {"scan_index": 2, "scan_id": "S3"}),
    "尺寸为 0": (("layout", "height"), 0), "尺寸超界": (("layout", "width"), 2**32), "缺轴": (("layout", "row_axis"), None),
    "布局不认识": (("layout", "type"), "mesh"), "瓦片超过 16 MiB": (("layout",), {"type": "grid", "height": 5000, "width": 5000, "tile_height": 5000,
        "tile_width": 5000, "crs_ref": "c", "row_axis": {"name": "V", "origin": 0, "step": 1, "unit": "mm"}, "col_axis": {"name": "U", "origin": 0, "step": 1, "unit": "mm"}})}


LAW = ("focal_laws", 0)
BAD_PATTERN = {
    "single": {"缺 probes": (("probes",), ...), "探头重复": (("probes", 1, "probe_id"), "P0"), "发射探头未声明": (("events", 0, "tx_probe_id"), "P9"),
               "接收探头未声明": (("streams", 1, 0, "rx_probe_id"), "P9"), "通道号为负": (("events", 0, "tx_channel_id"), -1), "事件数不符": (("events",), []),
               "流组数不符": (("streams", 2), []), "流数不符": (("streams", 0), []), "通道号是字符串": (("streams", 0, 0, "rx_channel_id"), "0"),
               "增益不是数": (("streams", 1, 0, "gain_db"), "12")},
    "phased": {"法则未声明": (("events", 0, "tx_focal_law_id"), "X"), "阵元越界": (LAW + ("tx_elements", 0), 32), "阵元重复": (LAW + ("rx_elements", 0), 1),
               "没有阵元": (LAW + ("tx_elements",), []), "延迟不等长": (LAW + ("tx_delays_ns",), [0]), "延迟为负": (LAW + ("rx_delays_ns", 0), -1),
               "法则重复": (("focal_laws", 1, "law_id"), "L0"), "探头未声明": (LAW + ("rx_probe_id",), "A9"), "没有拓扑": (("array_probes", 0, "topology"), ...),
               "阵元数为 0": (("array_probes", 0, "element_count"), 0), "标识为空": (LAW + ("law_id",), "")}}


def test_definitions(tmp):
    base, raster = u.RefReader(FIX / "single.uss").scan(0), u.RefReader(FIX / "sidecar.uss").raster(0)
    for cases, good, check in ((BAD_PUBLIC, base.public, u.check_public), (BAD_RASTER, raster.definition, u.check_raster)):
        check(good, "原定义")
        for name, (path, value) in cases.items():
            d = copy.deepcopy(good)
            edit(path, value)(d)
            must_fail(lambda: check(d, "定义"), "", name)
    for name, cases in BAD_PATTERN.items():
        s = u.RefReader(FIX / f"{name}.uss").scan(0)
        for case, (path, value) in cases.items():
            d = copy.deepcopy(s.pattern)
            edit(path, value)(d)
            verdict = u.check_pattern(s.public, s.layout, mk.compact(d), "专属定义")[1]
            assert verdict.startswith("invalid"), f"没有拒绝：{case}"
    bad = {"BOM": b"\xef\xbb\xbf{}", "NaN": b'{"a":NaN}', "嵌套 65 层": b'{"a":' + b"[" * 64 + b"]" * 64 + b"}",
           "转义后重复": b'{"a":1,"\\u0061":1}', "非 UTF-8": b'{"a":"\xff"}', "尾随内容": b"{} x", "顶层数组": b"[]",
           "5000 位整数": b'{"a":' + b"9" * 5000 + b"}"}
    for name, raw in bad.items():
        must_fail(lambda: u.parse_json(raw, "JSON"), "", name)
    u.parse_json(b'{"a":' + b"[" * 63 + b"]" * 63 + b',"b":"]]}}[[\\""}', "t")
    # 专属定义不成立：报告出来，但波形和列照常可读
    p = Patcher(FIX / "phased.uss")
    p.replace((u.K_SCAN, 0, 0, 0), b'"tx_focal_law_id":"L7"', b'"tx_focal_law_id":"X7"')
    (tmp / "x.uss").write_bytes(p.reseal().buf)
    report = u.RefReader(tmp / "x.uss").verify()
    assert "X7" in report["patterns"]["S1"] and report["patterns"]["S1"].startswith("invalid") and report["patterns"]["S3"] == "checked"
    want, got = u.dump(FIX / "phased.uss")["scans"][0], u.dump(tmp / "x.uss")["scans"][0]
    assert want["groups"] == got["groups"] and want["columns"] == got["columns"]
    assert u.check_pattern(base.public, base.layout, b"", "t")[1].startswith("invalid")
    return f"{len(BAD_PUBLIC)} 种公共定义、{len(BAD_RASTER)} 种派生图定义、{sum(map(len, BAD_PATTERN.values()))} 种专属定义、{len(bad)} 种 JSON 被拒绝；专属定义不成立不妨碍读取"


# ---------------------------------------------------------------- 损坏用例

SHARD0, ZONE0, SCAN0 = (u.K_SHARD, 0, 0, 0), (u.K_ZONE, 0, 0, 0), (u.K_SCAN, 0, 0, 0)


def flip(where):
    def change(p):
        p.buf[where(p)] ^= 0x10
    return change


def empty_with_kept(p):
    """找一个整块缺失的子块，把其中一条波标为留存。"""
    e, sh = next((e, sh) for e in p.entries if e.key[0] == u.K_SHARD for sh in [p.r._shard(e, p.r.scan(0))] if any(s[1] == 0 for s in sh.subs))
    p.buf[e.off + 64 + 32 * len(sh.subs) + 4 * next(s for s in sh.subs if s[1] == 0)[3]] |= 1


def last_leaf_of_first_branch(p):
    """目录第一个分支之下最后一个叶项的 ordinal 字段；改大后仍在本页内递增，只是越过了相邻分支。"""
    branch = p.r._cache[p.r.top.items[0][0]]
    return p.leaf(*p.r._cache[branch.items[-1][0]].keys[-1]) + 8


def leaf_page(p, kind):
    return next(q.off for q in p.pages if q.level == 0 and q.keys[0][0] == kind)


def swap_role(role, source):
    """改两个槽里的文件角色和主文件号。"""
    return lambda p: (p.slots(12, "B", role), p.slots(40, "16s", source))


# 只改字节：(文件, 改动, 报错应含)
RAW = {
    "两个槽都损坏": ("single", lambda p: (flip(lambda p: 20)(p), flip(lambda p: 4116)(p)), "两个槽都不可用"),
    "根载荷": ("single", flip(lambda p: p.root + 90), "payload_xxh3"),
    "顶层页": ("single", flip(lambda p: p.r.top.off + 60), "payload_xxh3"),
    "叶页": ("single", flip(lambda p: leaf_page(p, 4) + 2000), "payload_xxh3"),
    "对象信封": ("single", flip(lambda p: p.obj(*SHARD0) + 8), "header_xxh3"),
    "Shard 头段": ("single", flip(lambda p: p.obj(*SHARD0) + 70), "head_xxh3"),
    "波形子块": ("single", flip(lambda p: p.obj(*SHARD0) + p._segments(p.entries[2])[0][1] + 3), "存储摘要"),
    "列数据": ("single", flip(lambda p: p.obj(*ZONE0) + 64 + 48 * 5 + 1), "存储摘要"),
    "定义 JSON": ("single", flip(lambda p: p.obj(*SCAN0) + 80), "payload_xxh3"),
    "派生图头段": ("sidecar", flip(lambda p: p.obj(6, 0, 0, 0) + 60), "head_xxh3"),
    "派生图瓦片": ("sidecar", flip(lambda p: p.obj(6, 0, 0, 1) + p._segments(p.entries[1])[4][1]), "存储摘要")}

# 改字节并重算全部摘要
RESEALED = {
    "主版本不支持": ("single", lambda p: p.slots(8, "H", 1), "格式版本"),
    "另一个格式版本": ("single", lambda p: p.slots(10, "H", 2), "格式版本"),
    "未知必要能力位": ("single", lambda p: p.slots(56, "Q", 1 << 9), "必要能力位"),
    "两个槽 file_uuid 不同": ("single", lambda p: p.put(24, "B", 0xEE), "file_uuid 不同"),
    "两个槽创建时间不同": ("single", lambda p: p.put(104, "Q", 5), "不变的字段"),
    "提交末尾不是根的末尾": ("live", lambda p: p.slots(72, "Q", p.root + 136), "根 Record 的末尾"),
    "写入中文件的 root_seq": ("live", lambda p: p.put(p.root + 48, "Q", 5), "root_seq"),
    "封存文件的 root_seq": ("single", lambda p: p.put(p.root + 48, "Q", 5), "root_seq"),
    "信封 flags 未定义的位": ("single", lambda p: p.put(p.obj(*SHARD0) + 6, "H", 3), "flags"),
    "不认识的 kind": ("single", lambda p: p.put(p.leaf(*p.entries[-1].key), "H", 8), "kind 8"),
    "保留的 kind 6": ("single", lambda p: p.put(p.leaf(*p.entries[-1].key), "H", 6), "kind 6"),
    "键中未使用的字段": ("failed", lambda p: p.put(p.leaf(*SCAN0) + 8, "Q", 1), "未使用的字段"),
    "键越过右侧相邻的子树": ("single", lambda p: p.put(last_leaf_of_first_branch(p), "Q", 1 << 40), "右侧相邻"),
    "页内键不递增": ("single", lambda p: p.put(leaf_page(p, 4) + 48 + 8, "Q", 1 << 40), "递增"),
    "子树计数不符": ("single", lambda p: p.put(next(q for q in p.pages if q.level == 1).off + 40, "Q", 3), "subtree_entries"),
    "分支键不等于子树首键": ("single", lambda p: p.put(p.r.top.off + 48 + 32 + 8, "Q", p.r.top.keys[1][3] - 1), "首键"),
    "子页位于引用者之后": ("single", lambda p: p.put(p.r.top.off + 64, "Q", p.root), "上限"),
    "已完成 Scan 计数": ("single", lambda p: p.put(p.root + 108, "I", 0), "n_scans_completed"),
    "active_scan": ("live", lambda p: p.put(p.root + 112, "i", 0), "active_scan"),
    "封存文件仍有活动 Scan": ("failed", lambda p: (p.slots(13, "B", 1), p.slots(120, "i", 0)), "有活动 Scan"),
    "完成与空段取消组合": ("single", lambda p: p.put(p.leaf(*SCAN0) + 49, "B", 4), "不能同时出现"),
    "Scan 帧数多 1": ("single", lambda p: p.put(p.leaf(*SCAN0) + 40, "Q", 301), "覆盖"),
    "主文件里有派生图": ("sidecar", swap_role(1, bytes(16)), "派生图只能在旁路里"),
    "旁路里有 Scan": ("single", swap_role(2, b"\1" * 16), "旁路里只能有派生图"),
    "JSON 重复键": ("single", lambda p: p.replace(SCAN0, b'"events":[{"id"', b'"groups":[{"id"'), "重复键"),
    "拼接组成员已取消": ("regions", lambda p: (p.replace((2, 0, 0, 0), b'"scan_index":2', b'"scan_index":1'), p.replace((2, 0, 0, 0), b'"S3"', b'"S2"')), "已完成"),
    "拼接组成员重复": ("regions", lambda p: (p.replace((2, 0, 0, 0), b'"scan_index":2', b'"scan_index":0'), p.replace((2, 0, 0, 0), b'"S3"', b'"S1"')), "重复"),
    "区域没有声明": ("regions", lambda p: p.replace(SCAN0, b'"region_refs":["R1"]', b'"region_refs":["R7"]'), "没有声明的区域"),
    "bounds 下限大于上限": ("regions", lambda p: p.replace((1, 0, 0, 0), b'"max":[250,120,18]', b'"max":[250,120,-1]'), "不大于"),
    "bounds 不等长": ("regions", lambda p: p.replace((1, 0, 0, 0), b'"min":[0,0,0]', b'"min":[0,000]'.replace(b"000", b"0  ")), "等长"),
    "region_index 不符": ("regions", lambda p: p.replace((1, 0, 0, 1), b'"region_index":1', b'"region_index":0'), "目录序号"),
    "Shard 帧数与叶项不符": ("single", lambda p: p.put(p.obj(*SHARD0) + 48, "I", 3), "叶项"),
    "codec 不合法": ("phased", lambda p: p.put(p.obj(*SHARD0) + 38, "B", 0x10), "codec"),
    "位图高位不为 0": ("single", lambda p: p.put(p.obj(*SHARD0) + 64 + 32 * 7 + 1, "B", 0x80), "高位不为 0"),
    "空子块含留存的波": ("single", empty_with_kept, "空子块"),
    "子块矩形重叠": ("phased", lambda p: p.put(p.obj(*SHARD0) + 64 + 32 + 20, "I", 15 | 9 << 16), "首尾相接"),
    "子块载荷次序颠倒": ("phased", lambda p: p.put(p.obj(*SHARD0) + 64 + 32, "I", p._segments(p.entries[4])[0][1]), "按次序"),
    "stored_len 大于 raw_len": ("phased", lambda p: p.put(p.obj(*SHARD0) + 68, "I", 8 * 16 * 64 + 1), "stored_len"),
    "列区时间统计": ("single", lambda p: p.put(p.leaf(*ZONE0) + 64, "q", 5), "统计"),
    "统计未定义的位": ("single", lambda p: p.put(p.leaf(*ZONE0) + 56, "I", 11), "统计"),
    "不可空的列写成全空": ("single", lambda p: p.put(p.obj(*ZONE0) + 67, "B", 2), "不可空"),
    "没有位图却填了长度": ("single", lambda p: p.put(p.obj(*ZONE0) + 64 + 28, "I", 20), "位图字段"),
    "瓦片次序颠倒": ("sidecar", lambda p: p.put(p.obj(6, 0, 0, 1) + p._segments(p.entries[1])[1][0] - 16, "Q", p._segments(p.entries[1])[0][1]), "按次序"),
    "瓦片 raw_len": ("sidecar", lambda p: p.put(p.obj(6, 0, 0, 0) + p._segments(p.entries[0])[0][0] - 4, "I", 8), "raw_len"),
    "tile_count": ("sidecar", lambda p: p.replace((6, 0, 0, 0), b'"height":6', b'"height":9'), "tile_count")}


def test_corruption(tmp):
    for cases, fix in ((RAW, False), (RESEALED, True)):
        for name, (base, change, text) in cases.items():
            intent = "recover" if base == "live" else "sealed"
            p = Patcher(FIX / f"{base}.uss", intent)
            change(p)
            (tmp / "x.uss").write_bytes(p.reseal().buf if fix else p.buf)
            must_fail(lambda: u.RefReader(tmp / "x.uss", intent).verify(), text, name)
    return f"{len(RAW)} 个只改字节、{len(RESEALED)} 个重算摘要的用例全部被拒绝，原因相符"


# ---------------------------------------------------------------- 声明的数量与实际内容不符

COUNTS = {"entry_count": (88, "Q"), "n_regions": (96, "I"), "n_scan_groups": (100, "I"), "n_scans": (104, "I"), "n_rasters": (116, "I")}


def test_declared_counts(tmp):
    """计数字段写成离谱的值并重算摘要：应当报格式错误，不能按它分配内存。

    曾有一次随机改写把 n_regions 改成 2147483648，核对时据此建列表，吃光了整台机器的内存。
    """
    path, total = tmp / "x.uss", 0

    def attempts(p, text, name):
        nonlocal total
        path.write_bytes(p.reseal().buf)
        for run in (lambda: u.RefReader(path).verify(), lambda: u.dump(path), lambda: u.RefReader(path).regions(), lambda: u.RefReader(path).scans(),
                    lambda: u.RefReader(path).scan_groups(), lambda: u.RefReader(path).rasters()):
            must_fail(run, text, name)
        total += 1
    for base in ("single", "regions", "sidecar"):
        for field, (at, fmt) in COUNTS.items():
            for value in (0x80000000, 0xFFFFFFFF, 0x7F000000) + ((1 << 40, 2**64 - 1) if fmt == "Q" else ()):
                p = Patcher(FIX / f"{base}.uss")
                p.put(p.root + at, fmt, value)
                attempts(p, "" if field == "entry_count" else "计数超过", f"{base} {field} = {value}")
            if fmt == "I":                                               # 只多一个：打开时看不出来，核对时须发现
                p = Patcher(FIX / f"{base}.uss")
                p.put(p.root + at, fmt, p.r.root[field] + 1)
                path.write_bytes(p.reseal().buf)
                must_fail(lambda: u.RefReader(path).verify(), "计数超过" if base == "sidecar" else field, f"{base} {field} 多 1")
                total += 1
    p = Patcher(FIX / "single.uss")                                      # 顶层页与根的叶项总数写成同一个大数，彼此相符
    p.put(p.r.top.off + 40, "Q", 1 << 40)
    p.put(p.root + 88, "Q", 1 << 40)
    p.put(p.root + 104, "I", 1 << 31)
    attempts(p, "计数超过", "叶项总数两处一致地写大")

    # 整列为空的列区没有数据段，帧数写成 2^29 也只有一百多字节：能照常读一小段，不展开整区
    w = u.RefWriter(path.with_name("null.uss"), uuid.UUID(int=10), sync=False)
    w.begin_scan(mk.public("S1", "org.example.x", [{"id": "E0"}], [{"name": "g", "signal": mk.signal("i8", 1), "streams": [{"id": "a", "event": 0}]}],
                           [mk.column("c", "custom", "u8", nullable=True)]), codecs=0, column_codec=0)
    w.append([(np.ones((8, 1, 1), "i1"), None)], {"c": (np.zeros((8, 1, 1), "u1"), np.zeros((8, 1), bool))})
    w.complete_scan()
    w.seal()
    p, n = Patcher(path.with_name("null.uss")), 1 << 29
    zone = p.obj(*ZONE0)
    p.put(p.leaf(*ZONE0) + 40, "I", n)
    p.put(p.leaf(*SCAN0) + 40, "Q", n)
    p.put(zone + 48, "I", n)
    p.put(zone + 64 + 16, "I", n)
    path.write_bytes(p.reseal().buf)
    r = u.RefReader(path)
    data, ok = r.read_column(r.scan(0), "c", 5, 9)[0], r.read_column(r.scan(0), "c", n - 3, n)[1]
    assert data.shape == (4, 1, 1) and not data.any() and ok.shape == (3, 1) and not ok.any()
    must_fail(r.verify, "覆盖到 8", "波形只覆盖 8 帧")
    return f"{total} 种离谱的计数被拒绝；2^29 帧的空列区照常局部读取"


# ---------------------------------------------------------------- 随机改写

def test_random_flips(tmp):
    """随机翻转一位。核对时读过的数据字节都必须被发现；没被引用的字节可以不报错。"""
    class Trace(u.RefReader):
        spans = None

        def _read(self, off, n, limit, where):
            if self.spans is not None and where != "对齐空隙":
                self.spans.append((off, off + n))
            return super()._read(off, n, limit, where)
    rng, caught, silent = np.random.default_rng(11), 0, 0
    for name, rounds in (("phased", 150), ("single", 100), ("fmc_like", 50), ("sidecar", 200), ("regions", 100)):
        path, Trace.spans = FIX / f"{name}.uss", []
        Trace(path).verify()
        raw = path.read_bytes()
        covered = np.zeros(len(raw), bool)
        for a, b in Trace.spans:
            covered[a:b] = True
        covered[:u.DATA_START] = False                                   # 封存后单个槽损坏只给警告
        for pos in rng.integers(0, len(raw), rounds).tolist() + rng.choice(np.flatnonzero(covered), rounds).tolist():
            buf = bytearray(raw)
            buf[pos] ^= 1 << int(rng.integers(8))
            got = rejected(tmp / "x.uss", buf)
            assert got or not covered[pos], f"{name} 偏移 {pos} 的改动没有被发现"
            caught, silent = caught + bool(got), silent + (not got)
    return f"{caught + silent} 次位翻转：{caught} 次报错，其余 {silent} 次都落在槽、空隙或未引用的字节"


def mutations(seed, rounds):
    """随机改一个元数据字节并重算全部摘要，依次给出 (说明, 打开意图, 文件内容)。cross_check 也用它。"""
    rng = np.random.default_rng(seed)
    for name in mk.FIXTURES:
        intent = "recover" if name == "live" else "sealed"
        src = Patcher(FIX / f"{name}.uss", intent)
        raw, head = bytes(src.buf), [*range(248), *range(4096, 4344), *range(src.root, src.root + 128)]
        pages, objects = [], []
        for q in src.pages:
            pages += range(q.off, q.off + 48 + len(q.items) * (32 if q.level else 128))
        for e in src.entries:
            objects += range(e.off, e.off + 32 + (u.D_DATA.unpack_from(e.detail)[1] if e.key[0] in (4, 5, 7) else min(e.payload_len, 4000)))
        for i in range(rounds):
            spots = (head, pages, objects)[i % 3]                          # 三类位置大小悬殊，轮流取才都改得到
            src.buf[:] = raw
            pos = int(spots[rng.integers(len(spots))])
            src.buf[pos] = int(rng.choice([0, 1, 0x7F, 0x80, 0xFF, src.buf[pos] ^ 1, src.buf[pos] + 1 & 255]))
            yield f"{name} 偏移 {pos} 改为 0x{src.buf[pos]:02x}（种子 {seed}）", intent, bytes(src.reseal().buf)


def test_random_metadata(tmp):
    """随机改元数据字节并重算摘要：可以通过，也可以报 UssFormatError，但不得出现其他异常，包括内存不足。"""
    passed, total = 0, 0
    for _, intent, buf in mutations(12, 150):
        passed, total = passed + (rejected(tmp / "x.uss", buf, intent) is None), total + 1
    return f"{total} 次改写元数据并重算摘要：{total - passed} 次报 UssFormatError，{passed} 次仍合法，无其他异常"


TESTS = (test_fixtures, test_partial_reads, test_tiling, test_head_and_seal, test_rasters, test_definitions, test_corruption,
         test_declared_counts, test_random_flips, test_random_metadata)


def main():
    wanted = [x for x in sys.argv[1:] if not x.startswith("-")]
    known = {fn.__name__.removeprefix("test_"): fn for fn in TESTS}
    if set(wanted) - set(known):
        raise SystemExit(f"没有这些用例：{sorted(set(wanted) - set(known))}；可选 {sorted(known)}")
    with tempfile.TemporaryDirectory(prefix="uss-ref-") as folder:
        for name in wanted or known:
            t = time.perf_counter()
            print(f"{name}：{known[name](pathlib.Path(folder))}（{time.perf_counter() - t:.1f} s）", flush=True)


if __name__ == "__main__":
    main()
