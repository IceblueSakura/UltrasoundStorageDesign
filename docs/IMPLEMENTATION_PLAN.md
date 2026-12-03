# 超声读写 SDK 分批实施计划（排期 C：Batch 1–4）

> **执行交接状态**：本计划已按 [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md) 定稿，**当前等待用户审阅确认，尚未启动代码实现**。后续执行会话可直接按 Batch 1 从 Task 1.0 顺次落地，无需重做前期调研或重新引入 HDF5。

---

## 0. 面向零上下文执行会话的必读入口

开始写任何代码前，按以下顺序阅读权威规范（总计不到 1500 行，每份单一职责）：
1. [DESIGN.md](DESIGN.md)：产品定位、双层架构（`uss_core` + `uss_views`）、A/B/C/D/S 与 GPU 供给全景、排除范围。
2. [DATA_SPEC.md](DATA_SPEC.md)：数据与存储契约、双区单文件、两级分块、无锁 SWMR、不变量 `U-01`–`U-16`。
3. [WIRE_FORMAT.md](WIRE_FORMAT.md)：原生单文件二进制格式 `1.0-draft` 精确字节表（Superblock、RecordHeader、WaveShard/SubChunk、FrameMeta Zone Map、CellIndex、Overlay Tail）。
4. [SDK_CONTRACT.md](SDK_CONTRACT.md)：CMake 隔离、纯 C11 ABI（`uss_core.h`/`uss_views.h`）、四条状态机、OS 写锁与并发 I/O、`.NET`/`uss-cli` 合同。
5. [SPEC_TEST_PLAN.md](SPEC_TEST_PLAN.md)：夹具 `H`/`P`/`W` 精确数值期望、`UC`/`T` 追踪与 Batch 1–4 验收门禁。

**三条执行硬红线**：
- 绝不引入 HDF5、外部 `.wal` 文件、C ABI `poll` 借用或窗口选峰算法；
- `uss_views` 在 CMake 中严格仅链接 `uss_core` 公开头文件 `include/uss_core.h`，禁止访问 `src/core/` 私有头；
- `uss_core` 禁止硬链接 Vulkan 或 CUDA 运行时库，仅通过字节对齐与 `std430` 原语零拷贝服务 GPU（优先 Vulkan，其次 CUDA）。

---

## 1. File & Boundary Map（Batch 1–2 目标仓库结构）

```markdown
- `flake.nix` (modify in Task 1.0): 移除 HDF5/h5py，声明 C++20 工具链（CMake/Ninja/clang/gcc）、`zstd`、`lz4`、`xxHash`、`yyjson`（或 CMake FetchContent 锁定版本）、`dotnet-sdk_10`。
- `CMakeLists.txt` (create): 顶层构建；定义严格隔离的静态库 target `uss_core`、`uss_views`，发行共享库 `uss`（导出 `uss_core_*`/`uss_views_*`，Linux 隐藏内部符号，Windows `/MT` + `.def`），以及 CLI `uss-cli` 与 `ctest` 套件。
- `include/uss_core.h` (create): 纯 C11 底层引擎稳定 ABI（不透明句柄、`struct_size`、64 位缓冲、错误码+提交状态、扁平标量结构体+JSON 元数据、连续/离散裁切 `push`、`UssSubChunkDesc` `std430` GPU 直通）。
- `include/uss_views.h` (create in Batch 2): 纯 C11 上层领域 ABI（A/B/C/D/S 五视图、`SignalDecoder`、`crs_transforms`、3D 空间索引与多回波选择）。
- `include/uss/core.hpp` & `include/uss/views.hpp` (create in Batch 1/2): Header-only C++20 RAII 薄包装。
- `src/core/os_io.{hpp,cpp}` (create): 跨平台文件句柄封装（Linux `pread`/`pwrite`/`F_OFD_SETLK`/`fsync(dir)`；Windows UTF-8→UTF-16 `CreateFileW` + `FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE` + `FILE_FLAG_OVERLAPPED` 并发 `ReadFile` + `LockFileEx` 哨兵锁 + 进程内 OS File ID 写者注册表）。
- `src/core/wire_format.hpp` (create): `Superblock`(4096B)、`RecordHeader`(32B)、`WaveShardHeader`(32B)、`SubChunkEntry`(32B `std430`)、`MetaZoneEntry`(112B)、`CellIndexEntry`(24B)、`SnapshotSource`(24B) 精确小端编解码与防溢出边界校验。
- `src/core/codec.{hpp,cpp}` (create): `none`、`shuffle+lz4`（raw block）、`shuffle+zstd`（RFC 8878 帧）、`XXH3-64`、`uint32` 对齐 LSB-first 位图校验与 SIMD byte-shuffle/unshuffle。
- `src/core/schema.{hpp,cpp}` (create): `ContainerMeta`/`Region`/`ScanGroup`/`ScanDefinition`（`SingleProbe`/`PhasedArray`）与 `SnapshotDefinition` JSON 校验与序列化（`yyjson` 拒重复键/深度限额）。
- `src/core/frame_meta.{hpp,cpp}` (create): `FrameMetaRow` 确定性四桶对齐编译器（含 0 字段省略）、`MetaZone` 读写与 Zone Map Min/Max 统计计算、有界内存外排生成分块 `CellIndex` 与 $O(\log N)$ 二分查回。
- `src/core/shard_io.{hpp,cpp}` (create): 两级 Shard/Sub-Chunk 组装器（4 KiB 对齐、16B Sub-Chunk、束主序 `[K_tile, F_sub, S]`、全空块哨兵省略、变长 Flush Shard）与多线程并发解包/裁切/GPU 直通读取器。
- `src/core/writer.{hpp,cpp}` (create): `uss_writer_t`、`uss_appender_t`、`uss_sidecar_writer_t` 状态机、`INDEX_DELTA`/`INDEX_CHECKPOINT`/`ACQUISITION_MANIFEST`/`OVERLAY_ENTRY` 写出与双槽 `Superblock` 原子切换。
- `src/core/reader.{hpp,cpp}` (create): `uss_reader_t`（`SEALED_ONLY`/`LIVE_READ`+`refresh()`/`RECOVER_READONLY`）、同构旁路挂载、`staging_budget` 原子控制、流式 `verify_file`、`compact_file` 与 `repair_seal`。
- `src/core/c_api.cpp` (create): `uss_core.h` 全量 `extern "C"` 入口（全异常捕获映射为错误码与 `uss_commit_status_t`）。
- `cli/main.cpp` (create): `uss-cli`（`inspect` / `verify` / `recover` / `compact`）。
- `bindings/dotnet/Uss.Core/` (create in Batch 1): 多目标 `.NET` 库（`net10.0;net48` x64，`SafeHandle`、`push` 非托管指针与 `Span<T>` 重载）。
- `src/views/` (create in Batch 2): `signal_decoder.{hpp,cpp}`、`crs_transform.{hpp,cpp}`、`scan_views.{hpp,cpp}`、`spatial_index_3d.{hpp,cpp}`、`c_api_views.cpp`（严格仅包含 `uss_core.h`）。
- `bindings/dotnet/Uss.Views/` (create in Batch 2): 上层五视图与 3D 空间查询 `.NET` 封装。
- `tests/core/`、`tests/views/`、`tests/dotnet/`、`tests/fuzz/` (create): CTest C++ 单元/集成/崩溃/并发测试、`.NET` 烟雾与契约测试及 `libFuzzer` 解析器目标。
```

---

## 2. Batch 1：完整 `uss_core` 底层引擎 + `uss-cli` + `.NET 4.8`/`net10.0` 闭环

### Task 1.0：升级开发环境与建立 CMake 双层构建脚手架
- **Files:** `flake.nix`, `CMakeLists.txt`, `cmake/exports.map`, `cmake/uss.def`, `include/uss_core.h`（初始版本/能力自省骨架）
- **Interfaces:**
  - *Consumes:* Nix flake / MSVC CMake 工具链
  - *Produces:* CMake targets `uss_core` (STATIC)、`uss` (SHARED 仅导出 `uss_core_*`)；`uss_core_get_version()`、`uss_core_query_capabilities()`
- **Implementation notes:**
  - 更新 `flake.nix` 移除 `hdf5`/`h5py`，提供 `cmake`、`ninja`、`zstd`、`lz4`、`xxHash`、`yyjson`（或 CMake 锁定源码）、`dotnet-sdk_10`；
  - Linux 发行配置隐藏非导出符号（`-fvisibility=hidden -Wl,--exclude-libs,ALL` + 版本脚本占位）；Windows 配置 `/MT` + `.def`；
  - 严禁在 `uss_core` 引入 HDF5/Vulkan/CUDA 依赖。
- **Verification:**
  - Linux: `nix develop -c cmake -B build -G Ninja && nix develop -c cmake --build build && nm -D --defined-only build/libuss.so | grep -v " uss_core_"`（预期：无任何第三方符号泄漏）
  - Windows (MSVC x64): `cmake -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build-win && dumpbin /EXPORTS build-win/uss.dll`（预期仅导出 `uss_core_*`）。

### Task 1.1：定稿 `include/uss_core.h` 纯 C11 ABI 头文件与错误码体系
- **Files:** `include/uss_core.h`, `src/core/c_api.cpp`, `tests/core/test_c11_abi.c`
- **Interfaces:**
  - *Consumes:* Task 1.0 构建骨架与 [SDK_CONTRACT.md §3–§4](SDK_CONTRACT.md#c-abi-lifecycle)
  - *Produces:* 完整纯 C11 `include/uss_core.h`（所有不透明句柄、选项 `struct_size`、错误码分段枚举、`uss_commit_status_t`、扁平元数据结构体、`UssSubChunkDesc` 32B `std430` 结构体、写入/追加/旁路/读取/校验/压缩全函数签名）
- **Implementation notes:**
  - 用严格纯 C11 编译器编译 `tests/core/test_c11_abi.c`（`-std=c11 -Wall -Wextra -Werror -Wpedantic`）并通过 `_Static_assert` 锁定 `sizeof(UssSubChunkDesc) == 32`、全部字段自然对齐偏移；
  - 所有标志参数检查未识别位返回 `USS_ERR_UNSUPPORTED_FLAG`。
- **Verification:** `ctest --test-dir build -R test_c11_abi --output-on-failure`（预期 C11 编译与静态断言全部通过）。

### Task 1.2：实现跨平台 OS I/O、写者哨兵锁、双槽 `Superblock` 与 Record 信封层
- **Files:** `src/core/os_io.{hpp,cpp}`, `src/core/wire_format.hpp`, `tests/core/test_superblock_and_lock.cpp`
- **Interfaces:**
  - *Consumes:* `include/uss_core.h` 错误码与 [WIRE_FORMAT.md §1–§3](WIRE_FORMAT.md#global-rules)
  - *Produces:* `OsFile`（跨平台 UTF-8 路径、无锁并发 `pread`/Windows `FILE_FLAG_OVERLAPPED` `ReadFile`、`pwrite`、`fsync`+POSIX 父目录 `fsync`）、`WriterLockGuard`（OS File ID 进程内表 + `F_OFD_SETLK`/`LockFileEx` 哨兵字节 `INT64_MAX-1`）、`Superblock` 读写裁决器与 `RecordHeader` 防溢出读写器
- **Implementation notes:**
  - Windows `CreateFileW` 读写双方均启用 `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`，确保边写边读与尾部追加不触发共享冲突；
  - 写单元测试显式覆盖：双槽损坏其一时正确选高 `commit_seq` 完好槽、双槽全毁报 `USS_ERR_CORRUPT_HEADER`、同进程与子进程写-写冲突被拒而写-读放行、中文非 ASCII 路径读写。
- **Verification:** `ctest --test-dir build -R test_superblock_and_lock --output-on-failure`（预期全部通过）。

### Task 1.3：实现无损编解码、`uint32` 位图校验与两级 Shard/Sub-Chunk 引擎
- **Files:** `src/core/codec.{hpp,cpp}`, `src/core/shard_io.{hpp,cpp}`, `tests/core/test_codec_and_shard.cpp`
- **Interfaces:**
  - *Consumes:* Task 1.2 `OsFile` / `RecordHeader` 与 [WIRE_FORMAT.md §6](WIRE_FORMAT.md#waveform-shards)
  - *Produces:* `encode_subchunk` / `decode_subchunk`（`none` / `shuffle_lz4` raw block / `shuffle_zstd` RFC 8878）、`validate_valid_bitset_u32`、`ShardBuilder`（4 KiB 对齐、16B Sub-Chunk、束主序 `[K_tile, F_sub, S]`、全空块哨兵省略、变长 Flush Shard）、`ShardReader`（按目标帧/束/样本窗口仅读取命中 Sub-Chunk + 校验 `XXH3`）
- **Implementation notes:**
  - `f32` 测试必须包含 `-0.0f` 与自定义 `NaN` payload 按位逐 bit 一致性校验；
  - 校验 `SubChunkEntry` 字节布局严格符合 `std430`（全 `uint32` 等价偏移）且每非空子块起始偏移 `rel_offset % 16 == 0`、外层 Shard 起始与总长 `% 4096 == 0`；
  - 覆盖有效全 0 保真、`valid=0` 零填充、严格模式拒非零、全无效 Sub-Chunk 哨兵跳过磁盘 I/O。
- **Verification:** `ctest --test-dir build -R test_codec_and_shard --output-on-failure`（预期全部通过，覆盖 `H`/`P` 核心样本与对齐断言）。

### Task 1.4：实现 Schema 校验、`FrameMeta` 确定性打包 + Zone Map 与分块 `CellIndex`
- **Files:** `src/core/schema.{hpp,cpp}`, `src/core/frame_meta.{hpp,cpp}`, `tests/core/test_schema_and_meta.cpp`
- **Interfaces:**
  - *Consumes:* Task 1.2–1.3 与 [WIRE_FORMAT.md §4–§5, §7](WIRE_FORMAT.md#metadata-records)
  - *Produces:* JSON 解析/序列化与业务校验（`SingleProbe`/`PhasedArray` 必填核、拒重复键、0-based 阵元、`min_max` 偶数、`log_db` 联动、`cancel_empty_scan` 悬空引用守卫）、`FrameMetaLayout`（确定性四桶排序 + 0 字段省略）、`MetaZoneWriter`/`Reader`（Zone Map 保守 `f32` 包围盒与时间/格子范围）、外排分块 `CellIndex` 写出与逐块校验 $O(\log N)$ 点查
- **Implementation notes:**
  - 必须测试 `position.mode == NONE` 且无附加列（`row_size == 0`）时正确省略 `FRAME_META_ZONE`；
  - 必须测试 `ENCODER_I64` 单轴有效掩码校验（`pos_valid=1` 高尾部位清零、非全 0、无效轴零填充）以及 `CellIndex` 破坏单个块时点查立即报损坏（验证逐块 `XXH3` 生效）。
- **Verification:** `ctest --test-dir build -R test_schema_and_meta --output-on-failure`（预期全部通过）。

### Task 1.5：实现采集 Writer 生命周期、增量索引链、伴生快照与封存
- **Files:** `src/core/writer.{hpp,cpp}`, `tests/core/test_writer_lifecycle.cpp`
- **Interfaces:**
  - *Consumes:* Task 1.2–1.4 与 [SDK_CONTRACT.md §3.2](SDK_CONTRACT.md#c-abi-lifecycle)
  - *Produces:* `uss_writer_t` 全套操作（`create_acquisition`、`declare_region`/`declare_scan_group`、`begin_scan`、`append_frames`、`flush`、`complete_scan`、`cancel_empty_scan`、`write_companion_snapshot`、`seal`、`seal_with_failure`、`abort_and_close`）
- **Implementation notes:**
  - 每累积 64 条 `INDEX_DELTA` 自动写一条合并 `INDEX_CHECKPOINT`，确保 `LIVE_READ` 和崩溃恢复跳数恒定 $O(1)$；
  - 严格落实 `WRT-01`（前置整批校验失败返回 `NOT_COMMITTED`、I/O 错进入 `WriteFailed` 禁重试）、`LIF-01`（拒 0 帧 `complete_scan`、拒 0-Scan `seal`、`seal()` 锁死 `acquisition_end_offset` 与 `acquisition_seal_xxh3`、`seal_with_failure()` 毫秒级校验索引链不重扫前序已完成 Scan）；
  - 伴生快照支持 1..N 已完成 Scan、共享/按层 `status`/`source`、分块压缩与 `NOT_DETECTED` 波形追溯。
- **Verification:** `ctest --test-dir build -R test_writer_lifecycle --output-on-failure`（覆盖 Fixture `H`/`P`/`W` 完整写入、异常状态迁移与注入 I/O 错失败态测试）。

### Task 1.6：实现并发 Reader、离散裁切 `push`、GPU 压缩直通、`LIVE_READ` 与原地崩溃恢复
- **Files:** `src/core/reader.{hpp,cpp}`, `tests/core/test_reader_swmr_crash.cpp`
- **Interfaces:**
  - *Consumes:* Task 1.2–1.5 与 [DATA_SPEC.md READ-01–03 / LIF-02](DATA_SPEC.md#read-01)
  - *Produces:* `uss_reader_t` 全套读取与查询（`SEALED_ONLY`/`LIVE_READ`+`refresh()`/`RECOVER_READONLY`、连续与离散保序保重复按 Sub-Chunk 去重并发 `push`、声束/样本窗口裁切、`staging_budget` 原子/两遍/流式模式、`read_raw_subchunks_push` `std430` GPU 直通、`query_subchunk_extents`、Zone Map 剪枝、流式 `verify_file`）
- **Implementation notes:**
  - 多线程并发 `pread`/`ReadFile` 在无任何全局锁下运行；
  - 损坏块测试必须验证：`staging_budget` 内遇单字节翻转目标缓冲逐字节不变；
  - **进程崩溃与 SWMR 必测**：① 子进程写多 Scan + 频繁 `flush()` 时在随机时刻 `SIGKILL`，父进程以 `RECOVER_READONLY` 原地直读验通全部已 `flush()` 帧且原文件 BLAKE3/SHA-256 哈希零变化；② Writer 持续写入期间，同进程与另一独立进程以 `LIVE_READ` 打开并循环 `refresh()`，验证快照隔离且读取数据与源逐位一致。
- **Verification:** `ctest --test-dir build -R test_reader_swmr_crash --output-on-failure`（预期全部通过）。

### Task 1.7：实现尾部 Overlay 追加、同构 `OverlaySidecar`、`ARCHIVE_LOCKED`、`compact` 与 `uss-cli`
- **Files:** `src/core/writer.cpp`, `src/core/reader.cpp`, `cli/main.cpp`, `tests/core/test_overlay_and_cli.cpp`
- **Interfaces:**
  - *Consumes:* Task 1.5–1.6 与 [WIRE_FORMAT.md §8.3](WIRE_FORMAT.md#index-and-overlay)、[SDK_CONTRACT.md §6](SDK_CONTRACT.md#bindings-cli)
  - *Produces:* `uss_appender_t`、`uss_sidecar_writer_t`、`reader_attach_sidecar()`、`compact_file()`、`repair_seal_crashed_file()` 与可执行文件 `uss-cli`（`inspect`/`verify`/`recover`/`compact`）
- **Implementation notes:**
  - 必测关键不变量：向已封存主文件尾部连续追加 3 个版本扩展后，① 主文件 `[8192 .. acquisition_end_offset)` 原始区字节哈希与 `acquisition_seal_xxh3` 逐字节不变；② 旧 Reader 边看边追加不中断；③ `lock_archive()` 后拒绝再次打开 `uss_appender_t`；④ 同构旁路 `OverlaySidecar` 显式挂载时 UUID 匹配成功、换错主文件立即拒绝（`UC-21`）；⑤ `uss-cli compact` 导出精简副本后原件不变且校验通过。
- **Verification:** `ctest --test-dir build -R test_overlay_and_cli --output-on-failure`（预期全部通过）。

### Task 1.8：交付 `.NET`（`net10.0` + `net48`）核心绑定与 Linux/Windows 烟雾闭环
- **Files:** `include/uss/core.hpp`, `bindings/dotnet/Uss.Core/*`, `tests/dotnet/Uss.Core.Tests/*`
- **Interfaces:**
  - *Consumes:* Task 1.1–1.7 发行共享库 `libuss.so` / `uss.dll`
  - *Produces:* C++20 RAII 头文件 `include/uss/core.hpp`、`.NET` 多目标包 `Uss.Core`（`SafeHandle`、非托管 `IntPtr`/`ulong` >2 GiB 缓冲与 `Span<T>` 重载、提交状态透传）
- **Implementation notes:**
  - 验证 `.NET` 托管封送失败时若原生已 `COMMITTED` 仍如实透出提交状态；
  - Windows x64 MSVC `/MT` 下用 `.NET Framework 4.8` 运行端到端测试：中文路径创建、写入、边写边读、封存、尾部追加快照、多线程并发读与进程正常退出（验证无死锁、无句柄泄漏）。
- **Verification:**
  - Linux: `dotnet test tests/dotnet/Uss.Core.Tests -f net10.0`
  - Windows: `dotnet test tests/dotnet/Uss.Core.Tests -f net48` & `-f net10.0`（预期全部通过）。

---

## 3. Batch 2：完整上层 `uss_views` 领域层（严禁触碰 `uss_core` 私有实现）

### Task 2.1：定稿 `include/uss_views.h` 并验证 CMake 物理隔离
- **Files:** `include/uss_views.h`, `CMakeLists.txt`, `src/views/c_api_views.cpp`, `tests/views/test_views_abi.c`
- **Interfaces:**
  - *Consumes:* `include/uss_core.h`（唯一允许的依赖头）
  - *Produces:* 纯 C11 `uss_views.h`（A/S/B/D/C 视图、`SignalDecoder`、`crs_transforms`、3D 空间索引与多回波选择签名）与隔离的 `uss_views` CMake target
- **Implementation notes:** 在 CMake 中明确不向 `uss_views` 暴露 `src/core/` include 路径，从编译期锁死架构边界。
- **Verification:** `ctest --test-dir build -R test_views_abi --output-on-failure`。

### Task 2.2：实现 SIMD `SignalDecoder` 与 `crs_transforms` / 编码器几何工具
- **Files:** `src/views/signal_decoder.{hpp,cpp}`, `src/views/crs_transform.{hpp,cpp}`, `tests/views/test_signal_and_crs.cpp`
- **Interfaces:**
  - *Consumes:* `uss_core_get_signal_descriptor` / `uss_core_get_json_metadata`
  - *Produces:* `uss_views_decode_signal_to_f32`（覆盖 `msb` 移位、`lsb` 掩码+符号扩展、`linear`/`log_db` 标度、逐点饱和位掩码）、`uss_views_decode_encoder_positions`、`uss_views_transform_points_3d`（行优先 4×4 链与 `POSE_6D_EULER`/`QUAT` 严格数学约定）
- **Implementation notes:** 构造边界正反例：12-bit `msb` 带低位脏标志、12-bit `lsb` 带高位脏标志有符号负数、`log_db`、`f32` 饱和与 `ENCODER_I64` 单轴无效。
- **Verification:** `ctest --test-dir build -R test_signal_and_crs --output-on-failure`。

### Task 2.3：实现 A / S / B / D / C 五视图标准读取与像素联动
- **Files:** `src/views/scan_views.{hpp,cpp}`, `tests/views/test_abcds_views.cpp`
- **Interfaces:**
  - *Consumes:* `uss_core_read_frames_push`、`uss_core_query_cell_index`、`uss_core_query_frame_meta_zones`、`uss_core_read_snapshot_tile_push`
  - *Produces:* `uss_views_read_ascan`、`uss_views_read_ascan_from_snapshot_pixel`（含 `NOT_DETECTED` 波形追溯）、`uss_views_read_sscan`、`uss_views_read_bscan`、`uss_views_read_dscan`、`uss_views_read_cscan_snapshot`
- **Implementation notes:** 验证多 Scan 拼接 C 扫选点时 B/D 视图默认限于来源 Scan 不跨接缝拼补；对比 `K_tile=16` vs `K_tile=128` 实测 B/D 扫实际磁盘读字节数下降倍数。
- **Verification:** `ctest --test-dir build -R test_abcds_views --output-on-failure`。

### Task 2.4：实现 3D 空间索引构建/尾部追加与可插拔多回波代表选择
- **Files:** `src/views/spatial_index_3d.{hpp,cpp}`, `tests/views/test_spatial_3d.cpp`
- **Interfaces:**
  - *Consumes:* `uss_core_appender_write_extension_blob` / `uss_core_sidecar_write_extension_blob` / `uss_core_read_extension_blob_push`、`crs_transform`
  - *Produces:* `uss_views_build_spatial_index_3d`（支持追加至单文件尾部或只读介质独立旁路）、`uss_views_query_spatial_candidates_3d`（返回 `0~N` 候选）、`uss_views_select_representative`（内置最强幅值/最近距离/最新复检策略 + C 回调扩展）
- **Implementation notes:** 构建索引不得修改原始采集区（验证追加前后 `acquisition_seal_xxh3` 不变）；候选数 `0`、重复坐标与跨 Scan 场景均须有独立测试。
- **Verification:** `ctest --test-dir build -R test_spatial_3d --output-on-failure`。

### Task 2.5：交付 C++20 `uss/views.hpp` 与 `.NET` `Uss.Views` 强类型绑定
- **Files:** `include/uss/views.hpp`, `bindings/dotnet/Uss.Views/*`, `tests/dotnet/Uss.Views.Tests/*`
- **Interfaces:**
  - *Consumes:* Task 2.1–2.4 `uss_views.h` 与 `Uss.Core`
  - *Produces:* C++20 header-only 视图封装与 `.NET`（`net10.0;net48`）强类型 A/B/C/D/S 与 3D 空间查询 API
- **Verification:** `dotnet test tests/dotnet/Uss.Views.Tests`（Linux `net10.0` + Windows `net48`/`net10.0`）。

---

## 4. Batch 3 与 Batch 4 后续里程碑路线

### Batch 3：Python 生态、极限可靠性与规模验收
- **Python 绑定（`bindings/python/`）**：经 `ctypes`/`cffi` 或薄 C 扩展包装 `uss_core.h` + `uss_views.h`，直接填充 `numpy.ndarray` 交付 A/B/C/D/S 视图与 3D 空间查询。
- **极限压测与安全加固（`tests/fuzz/` & `tests/stress/`）**：
  - `libFuzzer` 对 `Superblock`、`RecordHeader`、`WaveShard`、`FrameMetaZone`、`Manifest` 与 JSON 解析器执行畸形/截断/越界字节模糊测试（零崩溃、零 ASan/UBSan 报告）；
  - >100 GB 超 RAM 流式读写、`O(1)` 打开内存监控、千次随机 `SIGKILL` 与跨进程高频 `LIVE_READ` 压测；
  - 结合 `D-02`/`D-03`/`D-04`/`D-09` 首批真实设备样本校准默认参数并可选交付 `.nde` ↔ `.uss` 转换工具；达标后于 `1.0-rc` 启用 `SONAME` / `abidiff` ABI 门禁。

### Batch 4：全模式 Schema 扩展与 Vulkan 优先 / CUDA 其次 GPU 解压伴随层
- **扩展采集模式**：启用 `mode_type = 3 (FMC)` 全矩阵映射校验与 `[B, Tx, Rx, S]` 视图、`mode_type = 4 (FeatureOnly)` 及 `wave_and_feature`（流式硬件特征表 + 选择性留波多态状态）。
- **可选 GPU 解压伴随层（独立模块，零反向污染 `uss_core`）**：
  - **第一优先级（跨厂商 Vulkan Compute）**：提供 SPIR-V Compute Shader 消费 `uss_core_read_raw_subchunks_push()` 输出的 `std430` 描述表 + 16B 对齐 Sub-Chunk + `uint32` 位图，实现跨 AMD/Intel/NVIDIA 的 `shuffle+lz4`（32–64 KiB LDS 解码）与可选 `shuffle+gdeflate`（64 KiB 32-lane，N 卡支持 `VK_NV_memory_decompression` 快路径）+ GPU `unshuffle`；
  - **第二优先级（CUDA `nvCOMP` + GDS）**：基于 `nvCOMP` 实现 `LZ4` / `Zstd` / `GDeflate` 批量解压 + CUDA `unshuffle` + 可选 `cuFileBatchIOSetUp` 4 KiB 对齐直读；全链路通过与 CPU 解码逐位一致性核对（`CMP-02`）。

---

## 5. 执行会话五点高风险核查清单

1. **整数溢出防线**：所有来自磁盘的 `offset` / `len` / `subchunk_count` / `frame_count` 在乘法或加法前必须使用安全边界检查（`offset <= committed_file_size && len <= committed_file_size - offset`），防止畸形文件触发越界读。
2. **双槽提交落盘序**：低频里程碑必须严格按“写载荷 + 写索引 → `fsync` → 覆写非活动 `Superblock` 槽 → `fsync`”两段刷盘顺序执行，绝不可合并省掉第一道屏障。
3. **Windows 共享与重叠 I/O**：`CreateFileW` 读写双方必须声明 `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`；单句柄多线程并发 `ReadFile` 必须开启 `FILE_FLAG_OVERLAPPED`（或每工作线程持独立句柄），防止内核隐式串行化。
4. **`std430` 与位图对齐校验**：`SubChunkEntry` / `UssSubChunkDesc` 不得出现 `uint16_t` 独立槽位（须打包进 `uint32`）、非空子块偏移须 `16B` 对齐、位图行长须 `uint32` 对齐且尾部位清零校验。
5. **原始区不可变铁律**：`uss_appender_t` 任何写路径必须断言写入偏移 `>= acquisition_end_offset` 且禁止修改 `Superblock.acquisition_end_offset` 与 `Superblock.acquisition_seal_xxh3`。
