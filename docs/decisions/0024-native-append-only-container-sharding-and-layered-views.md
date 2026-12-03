# ADR-0024：转向原生 Append-Only 两级分块单文件容器、双层 API（`uss_core` / `uss_views`）与 Vulkan 优先 GPU 直通

- **状态**：已采纳（2026-12-02，现行核心架构基线）。
- **替代与吸收范围**：
  - **替代**：[ADR-0005](0005-file-format-range.md)（HDF5 1.10–1.14 写出限制）、[ADR-0018](0018-storage-engine-swmr-and-strict-lifecycle.md)（HDF5 `MAP-02` + SWMR）、[ADR-0021](0021-hdf5-simplification-wal-push-only-and-ndt-fixes.md) 中全部 HDF5 容器/外部 `.wal`/恢复子进程条款、[ADR-0022](0022-failed-seal-handoff.md)（外部 `.wal` 引发的失败封存无法单文件交付退路）；
  - **修订并升级**：[ADR-0004](0004-concurrency-and-borrow-scope.md)（升级为无锁跨进程 SWMR 快照隔离边写边读）、[ADR-0006](0006-core-io-and-selection-layer.md)（恢复离散帧合并与声束/样本窗口裁切至底层，并拆分 `uss_core` + `uss_views` 双层 C11 ABI）、[ADR-0016](0016-tiered-core-mode-schemas-and-immutable-seal.md)（移除选峰扩展 `MEAS-01` 出 SDK 范围；升级为“原始采集区 Write-Once 锁定 + 尾部只追加扩展区 + 同构旁路”双区模型）、[ADR-0019](0019-wire-encoding-and-core-io-contracts.md) & [ADR-0020](0020-implementation-stack-bindings-and-versioning.md)（两级分块、Vulkan 优先 GPU 直通、`uss-cli` 与 Batch 1–4 实施排期）；
  - **保留并继承**：[ADR-0003](0003-explicit-validity-bitmap.md)（显式有效位图）、[ADR-0007](0007-documentation-structure.md)（文档单一职责）、[ADR-0008](0008-process-crash-scope.md)（高频 Flush 保进程崩溃、低频里程碑 `fsync`）、[ADR-0010](0010-public-api-stability.md)（纯 C11 ABI 稳定边界）、[ADR-0014](0014-configurable-selection-and-snapshot-source.md)（快照来源不可篡改）、[ADR-0015](0015-cross-system-data-delivery.md)（跨系统交付边界）、[ADR-0023](0023-explicit-snapshot-handoff.md)（显式版本复核原则）。
- **规则落点**：全部核心文档（[DESIGN.md](../DESIGN.md)、[DATA_SPEC.md](../DATA_SPEC.md)、[SDK_CONTRACT.md](../SDK_CONTRACT.md)、[WIRE_FORMAT.md](../WIRE_FORMAT.md)、[SPEC_TEST_PLAN.md](../SPEC_TEST_PLAN.md)、[IMPLEMENTATION_PLAN.md](../IMPLEMENTATION_PLAN.md)）。
- **来源**：2026-12-02 设计审阅、HDF5 2.2.0 源码核实、跨 8 类存储方案调研（MCAP、LMDB、Zarr v3、Blosc2、Parquet/Vortex、Lance v2、OpenVDS、Open NDE `.nde`、Vulkan Compute & `nvCOMP`/GDS）以及 `/grill-me` 需求重收敛的用户拍板。

## 背景

对 `WIRE_FORMAT.md r2`（基于 HDF5 2.2.0）进行源码级审阅发现三项结构性阻断缺陷：
1. **HDF5 固定等大 Chunk 与流式 Flush 冲突**：为了不原地重写半满压缩块而被迫引入外部 `.wal`，但波形 `F_chunk`（典型 16 帧）、帧元 `F_meta_chunk`（8192 帧）与校验表 `chunks=[256]` 水位线不同步，导致外部 `.wal` 既面临数据丢失/无限膨胀，又使 `seal_with_failure()` 在活动 Scan 期间几乎无法单文件交付。
2. **HDF5 `2.2.0` 公开块查表为 $O(N)$ 线性遍历**：实查 `H5Dchunk.c:8292` 与 `H5EA.c:985`，`H5Dget_chunk_info_by_coord()` 在全局互斥锁内线性扫描整个 Extensible Array，百 GB 文件锁外并发读退化为 $O(N^2)$。
3. **Windows 哨兵锁与 HDF5 默认 `Wflock` 自锁**：实查 `H5system.c:428-466` 与 `H5Fint.c:1703-1727`，HDF5 在 Windows 默认锁 `[0, UINT64_MAX)` 且环境变量优先于 FAPL，必然与独立句柄哨兵锁冲突。

更本质的账目显示：在已放弃 `h5py` 裸读与 HDF5 1.14 双实现门禁的前提下，为了满足高可靠、多核并发与校验契约，SDK 已绕开了 HDF5 的压缩、块缓存、块索引和文件锁，却仍须背负自定义 VFD、双槽外部 `.wal`、全局大锁、`H5dont_atexit`、20 MB 静态库与独立恢复子进程（防 HDF5 解析器 CVE）等巨额工程复杂度；而上层却为“克制维护面”砍掉了面向超声工程师的 A/B/C/D/S 视图能力。

## 决定

1. **产品定位重塑为“超声波形领域的 SQLite”**：
   - 脱离 HDF5 容器壳，采用**极简自研 Append-Only 单文件二进制容器（`USS` Wire 1.0）**，静态自包含单库仅依赖 `libzstd`、`liblz4`、`xxhash` 与轻量 JSON 解析器（如 `yyjson`），无 HDF5/Vulkan/CUDA 硬链接依赖。
   - **明确产品边界**：纳入 A/B/C/D/S 扫上层视图、物理标度/坐标系换算、多模式 Schema（单晶/PA/FMC/仅特征与混合留波）、采集期同/跨进程边写边读、3D 空间索引与多回波代表选择、GPU 批量直通原语与轻量 `uss-cli`；**将窗口选峰与离线 C 扫重算算法（原 `MEAS-01`）移出 SDK 范围**，交由上层业务或 GPU 计算层实现。
2. **双区单文件模型 + LMDB 双槽 4 KiB `Superblock`**：
   - 文件头 `[0 .. 8 KiB)` 为两个 4 KiB 对齐交替槽 `Superblock[0/1]`（`commit_seq + XXH3-64`），先顺序追加数据与增量索引再原子切换槽位，**彻底消灭外部 `.wal` 文件**。
   - `[8 KiB .. acquisition_end_offset)` 为**原始采集不可变区**：封存（`seal_acquisition`）后永久只读且携带独立防篡改指纹 `acquisition_seal_xxh3`，不支持续扫修改原始 Scan 集合。
   - `[acquisition_end_offset .. EOF)` 为**可选尾部扩展追加区（Append-Only Overlay）**：仅允许纯追加 3D 空间索引、离线 C 扫快照版本链等非原始派生对象（支持 `uss-cli compact` 另存精简与可选 `ARCHIVE_LOCKED` 最终封锁）；同时支持**同构独立旁路容器（`OverlaySidecar`）**兜底只读归档介质与跨系统轻量增量交付（显式挂载并核对 `source_file_uuid`）。
3. **两级分块（Zarr v3 启发）+ 束主序 + `FrameMeta` Zone Map**：
   - **外层 Shard**：物理偏移 **4 KiB 对齐**，典型未压缩 2–8 MiB（`flush()` 时直接将零头封成变长小 Shard 顺序追加，永不覆写旧块）。
   - **内层 Sub-Chunk**：`S` 维不切，自适应 `K_tile` 瓦片（小通道 `K <= 16` 不切，多束 PA 默认 16/32 束），块内采用**束主序 `[K_tile, F_sub, S]`** 兼顾 B/D 扫连续性与压缩率；全无效/空 Sub-Chunk 以哨兵标记零磁盘、零解码；Shard 尾部附定长偏移与 `XXH3` 索引表。
   - **`FrameMeta` 独立大块 + Zone Map**：帧级定长元数据与波形物理分离，确定性字段对齐打包（0 字段省略，`interface_tof_ns` 并入 `aux_columns`），每 Zone 索引附 `Min/Max` 统计（帧号、时间、空间包围盒 `xyz`、`CellCoord`）实现无索引时的粗粒度剪枝；`CellCoord` 排序索引 `CellIndex` 改为分块逐块 `XXH3` 校验。
4. **同/跨进程快照隔离边写边读（SWMR）与零子进程原地崩溃恢复**：
   - 写者与写者间仅以单字节 OS 排他锁互斥；读者零锁并发 `pread`/`ReadFile`（Windows 用 `FILE_FLAG_OVERLAPPED` + `FILE_SHARE_READ | FILE_SHARE_WRITE`）。
   - 显式打开意图守卫：普通 `open` 只接受已封存文件；`USS_OPEN_LIVE_READ` 允许同/跨进程快照隔离边写边读并经 `refresh()` 原子推进水位线；`USS_OPEN_RECOVER_READONLY` 直接原地零拷贝读取崩溃文件最后一个完好 `Superblock` 提交点。因极简二进制格式仅 5 类定长头且全程可 Fuzz 验证，**取消强制独立恢复子进程架构**（`uss-cli verify/recover` 仍可作离线独立体检工具）。
5. **GPU 批量直通规划（优先 Vulkan，其次 CUDA）**：
   - 编解码分层：**`shuffle + lz4`**（raw LZ4 block，Sub-Chunk `32–64 KiB` 适配 GPU 48–64 KiB Shared Memory）为 **Vulkan 优先主力 GPU 直通编码**（跨 AMD/Intel/NVIDIA Compute Shader 可控，且 1:1 兼容 CUDA `nvCOMP`）；**`shuffle + zstd`**（RFC 8878 帧，`128–512 KiB`）定位为高压缩比归档/CPU 多核 + CUDA `nvCOMP`；预留 **`shuffle + gdeflate`**（64 KiB 32-lane 并行，适配跨厂商 Vulkan `vkdeflate` / `VK_NV_memory_decompression` / CUDA `nvCOMP`）；保留 **`none`**。
   - 原生对齐 Vulkan `SSBO`：Sub-Chunk 起始 **16B（`uvec4`）对齐**、有效位图按 **`uint32`（4B）对齐**（无需 `VK_KHR_8bit_storage`）、`read_raw_subchunks_push()` 输出 **`std430` 兼容 32B 描述表**，一套 `void*` 接口通吃 Vulkan Mapped/ReBAR Buffer 与 CUDA Pinned Memory。
6. **双层 API 与分批实施（排期 C）**：
   - CMake 物理分离 **`uss_core`**（底层引擎，导出 `uss_core.h`）与 **`uss_views`**（上层超声领域层，严格只消费 `uss_core` 公开接口，导出 `uss_views.h`），均以 C++20 实现，元数据读出采用“扁平栈结构体 + 只读 UTF-8 JSON”，C++ / `.NET`（`net10.0` + `net48`）/ Python 仅做极薄封装零重复实现。
   - 领域元数据对齐 **Open NDE (`.nde`)** 的 `(U, V, W)` 坐标系与 `dimensions[]` 语义，并一次性修补审阅发现的 `min_max`、0-based 阵元、`wedge_delay_ns` 单双程、去 `data_level`/`rx_output_kind` 冲突与 `NOT_DETECTED` 波形追溯歧义。
   - **排期 C**：Batch 1 专攻完整 `uss_core` + `uss-cli` + Linux/Windows `.NET 4.8` & `net10.0` 闭环；Batch 2 整体建设 `uss_views`（A/B/C/D/S 全五视图 + `SignalDecoder` + `crs_transforms` + 3D 空间索引与多回波选择）；Batch 3 Python 绑定与百 GB/崩溃/Fuzz 压测；Batch 4 全模式（`FMC`/`FeatureOnly`/`wave_and_feature`）与 Vulkan 优先 / CUDA 其次 GPU 解压伴随层。

## 理由与接受的代价

- **核心收益**：底层代码量与跨平台打包风险骤降（彻底摆脱 HDF5 20 MB 静态库、VFD、全局锁、外部 `.wal`、Windows `Wflock` 与恢复子进程），把工程火力集中到真正创造价值的 A/B/C/D/S 读取性能、SWMR 边写边读、Vulkan/CUDA GPU 批量供给与多语言体验。
- **接受的代价**：文件不再是 `.h5` 格式，不能用 `HDFView`/`h5ls` 直接打开，须由本 SDK 与配套 `uss-cli`（及 Batch 3 可选 `.nde` 互转工具）提供结构检视与跨生态互操作；历史 `experiments/m1/` 仅保留为 HDF5 机制对比归档，不再作为新引擎验收基线。
