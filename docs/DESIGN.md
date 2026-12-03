# 超声数据 SDK：产品定位、双层架构与需求基线

状态：现行基线已由 [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md) 收敛定型（Spec `0.4-draft` + 原生单文件 [WIRE_FORMAT.md](WIRE_FORMAT.md) `1.0-draft` + 分批 [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)）；尚未开始产品实现。

本文维护产品定位、两层架构全景、A/B/C/D/S 与 GPU 供给模型、需求基线（`R-01`–`R-20`）与排除范围。数据与存储契约唯一定位于 [DATA_SPEC.md](DATA_SPEC.md)，二进制布局位于 [WIRE_FORMAT.md](WIRE_FORMAT.md)，工程与 ABI 合同位于 [SDK_CONTRACT.md](SDK_CONTRACT.md)，可执行实施计划位于 [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)。

---

## 1. 产品全景：超声波形领域的 SQLite

SDK 是面向 **UMS 保存/重开/实时回看**、**其他扫描系统创建扫描数据**、**外部分析与 GPU 计算消费** 的独立开源超声单文件存储引擎与读写产品。它以极简自包含的原生二进制容器（`.uss`）提供高可靠写入、无锁并发读取与直接面向超声 A/B/C/D/S 扫的双层 API：

```text
+-----------------------------------------------------------------------------+
| 上层领域层 uss_views（C++20 实现，导出 uss_views.h；CMake 严格仅依赖 uss_core） |
|  · 超声五视图标准读取：ReadAScan / ReadSScan / ReadBScan / ReadDScan /       |
|                        ReadCScanSnapshot（含像素直接反查来源 A 波）          |
|  · 多核 SIMD 物理换算：SignalDecoder（ADC 位对齐/符号扩展/线性或 dB/饱和检测） |
|  · 几何与坐标系工具：ENCODER_I64 换算 + crs_transforms 刚体链（Open NDE UVW）|
|  · 3D 空间能力：构建/尾部追加 3D 空间索引、按 (x,y,z) 查候选与可插拔多回波选择 |
+--------------------------------------+--------------------------------------+
                                       | 唯一内部依赖边界（不入侵文件格式）
                                       v
+-----------------------------------------------------------------------------+
| 底层引擎层 uss_core（C++20 实现，导出 uss_core.h；静态自包含单库 < 1 MB）      |
|  · 原生 Append-Only 双区单文件（仅依赖 zstd + lz4 + xxhash + yyjson，零 HDF5）|
|    - [0..8 KiB)       LMDB 式双槽 4 KiB Superblock（原子提交 / SWMR / 恢复） |
|    - [8 KiB..AcqEnd)  原始采集不可变区（封存后永久只读 + 独立防篡改指纹）     |
|    - [AcqEnd..EOF)    可选尾部只追加扩展区（3D 索引 / 离线 C 扫快照版本链）  |
|    - [只读介质兜底]   同构独立旁路容器 OverlaySidecar（绑 source_file_uuid）  |
|  · 两级分块 + 束主序：4 KiB 对齐 Shard(2–8 MiB) + 16B 对齐 Sub-Chunk         |
|    (LZ4 32–64 KiB / Zstd 128–512 KiB，[K_tile, F_sub, S]，全空块哨兵省略)   |
|  · 元数据与寻址：独立大块 FrameMeta + Zone Map(Min/Max) + 分块校验 CellIndex  |
|  · 零锁并发读写：普通只读 / LIVE_READ 边写边读(refresh) / RECOVER_READONLY   |
|  · 切片与 GPU 直通：连续+离散按块合并裁切 push + read_raw_subchunks_push     |
|    （优先 Vulkan std430/uvec4/uint32 对齐，其次 CUDA nvCOMP/GDS 4 KiB 对齐）  |
+--------------------------------------+--------------------------------------+
                                       | 薄语言绑定 & 命令行工具
         +-----------------------------+-----------------------------+
         v                             v                             v
   C++20 RAII 头文件        .NET (net10.0 + net48 x64)      uss-cli / Python(B3)
   (header-only)            SafeHandle + >2 GiB push       inspect/verify/recover/compact

[可选 GPU 解压伴随层（Batch 4，独立于 uss_core，无硬链接依赖）]
  · 优先：跨厂商 Vulkan Compute（SPIR-V: LZ4 / 可选 GDeflate + unshuffle；N 卡可选 VK_NV_memory_decompression）
  · 其次：CUDA nvCOMP（LZ4 / Zstd / GDeflate + CUDA unshuffle + 可选 GDS cuFileRead）

[明确排除（留待 UMS / 业务与算法层）]
  · 闸门选峰与离线 C 扫重算算法（SDK 只供数与存快照，不内置选峰判据）
  · UI / 渲染控件 / Workflow / 设备驱动与采集背压 / 执行期进程内分发与上位机内存池
  · 扫描复现 / 激光点云 / 标注与缺陷分析成果 / 额外图片或 CSV 导出打包
```

---

## 2. 从 A/B/C/D/S 扫与 GPU 批量计算反推的访问设计

三维原始超声数据逻辑上为 `[Frame, Beam/Channel, Sample]`，不同视图沿正交维度切片。两级分块与双层 API 专门围绕六类核心负载对齐：

| 访问场景 | 逻辑切片形态 | 底层物理支撑（`uss_core`） | 上层领域体验（`uss_views`） |
|---|---|---|---|
| **A 扫（单点单波形）** | `[1 frame, 1 beam, all S]` | 快照像素直带 `(scan, frame, group, local_stream)`；$O(1)$ 查顶级 Shard 表 + Shard 尾索引只 `pread` 单个 `32–64 KiB` Sub-Chunk | `ReadAScan` / `ReadAScanFromSnapshotPixel` 一步返回样本、有效位、物理时间轴与 `SignalDecoder` 标度/饱和信息 |
| **S 扫（相控阵单帧扇扫）** | `[1 frame, K_range, S_win]` | 无锁并发 `pread` 该帧命中的 1~8 个相邻 `K_tile` Sub-Chunk（毫秒级） | `ReadSScan` 返回 `[K × S_win]` 2D 扇面 + 每束聚焦法则、折射角与 `(U,V)` 入射点偏置 |
| **B 扫（扫查线剖面）** | `[连续帧区间, 1 beam, S_win]` | 自适应 `K_tile`（PA 默认 16/32 束）+ 块内束主序 `[K_tile, F_sub, S]` 使 B 扫读放大降 4–8× 且单束帧连续；`uss_core` 原生支持声束/深度窗口裁切 | `ReadBScan` 按扫查线/帧段直接返回 `[N × S_win]` 矩阵与每列物理位置、有效掩码 |
| **D 扫（跨扫查线端视图）** | `[离散帧清单, 1 beam, S_win]` | 排序 `CellIndex`（或 `FrameMeta` Zone Map）$O(\log N)$ 查出离散帧号 → `uss_core` 按 Sub-Chunk 去重并发 `pread` + 局部裁切 | `ReadDScan` 直接按固定 `U` 坐标切出跨行 `[N_cross × S_win]` 端视图，避免百 GB 读放大 |
| **C 扫（顶视图与像素联动）** | 2D 栅格 / 稀疏点表快照 | 伴生快照存原始区；离线重算快照纯追加至尾部 Overlay（或同构旁路），像素记录不可篡改的来源坐标 | `ReadCScanSnapshot` 秒开全图或 ROI；点选像素独立异步触发 A 波与所属 Scan 的 B/D/S 联动（接缝不跨 Scan 隐式拼接） |
| **GPU 批量计算（TFM / 重算 / AI）** | 批量规整压缩 Sub-Chunk + 位图 + 帧元 | 4 KiB 对齐 Shard + 16B 对齐 Sub-Chunk + `uint32` 对齐位图 + `std430` 32B 描述表；`read_raw_subchunks_push()` 无锁多线程直填 Vulkan Mapped/ReBAR Buffer 或 CUDA Pinned Memory | 零 CPU 解压拷贝直送 Vulkan Compute Shader（优先）或 CUDA `nvCOMP` 批量解压与计算 |

---

## 3. 核心架构决定速查

| 主题域 | 已定架构结论 | 规则与 ADR 入口 |
|---|---|---|
| **原生容器与去 HDF5** | 极简自研 Append-Only 单文件容器（仅依赖 `zstd`/`lz4`/`xxhash`/`yyjson`），彻底消除 HDF5 全局锁、外部 `.wal`、VFD、Windows `Wflock` 自锁与恢复子进程；配 `uss-cli` 提供结构检视与运维 | [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md)、[MAP-01/02](DATA_SPEC.md#map-01) |
| **双区不可变与尾部扩展** | 原始采集区封存后永久只读并带独立 `acquisition_seal_xxh3` 指纹（禁续扫）；尾部允许纯追加 3D 索引/离线快照版本链（含 `compact` 与可选 `ARCHIVE_LOCKED` 最终锁），只读介质/增量交付用同构独立旁路 `OverlaySidecar` | [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md)、[ADR-0023](decisions/0023-explicit-snapshot-handoff.md)、[LIF-01](DATA_SPEC.md#lif-01)、[SNAP-01](DATA_SPEC.md#snap-01) |
| **两级分块与 Zone Map** | 4 KiB 对齐 Shard（2–8 MiB，`flush()` 封变长小 Shard）+ 16B 对齐均匀 Sub-Chunk（LZ4 `32–64 KiB` / Zstd `128–512 KiB`，束主序 `[K_tile, F_sub, S]`，全空块哨兵省略）；独立 `FrameMeta` Zone 带 Min/Max 统计剪枝；`CellIndex` 分块逐块 `XXH3` | [MAP-01](DATA_SPEC.md#map-01)、[POS-02](DATA_SPEC.md#pos-02)、[WIRE_FORMAT.md](WIRE_FORMAT.md#waveform-shards) |
| **SWMR 边写边读与崩溃恢复** | LMDB 双槽 4 KiB `Superblock[0/1]` 交替提交；写者间 OS 排他锁互斥、读写零冲突；普通 `open` 拒未封存、`LIVE_READ` 同/跨进程快照隔离边写边读（`refresh()`）、`RECOVER_READONLY` 原地零拷贝直读最后有效提交点 | [CORE-01](DATA_SPEC.md#core-01)、[WRT-03](DATA_SPEC.md#wrt-03)、[LIF-02](DATA_SPEC.md#lif-02) |
| **Vulkan 优先 GPU 直通** | `shuffle+lz4`（`32–64 KiB` raw block）为跨厂商 Vulkan Compute 主力（预留 `shuffle+gdeflate` 64 KiB 32-lane），`shuffle+zstd` 服务归档与 CUDA `nvCOMP`；`std430` 32B 描述表 + 16B Sub-Chunk + `uint32` 位图零转换喂给 Vulkan/CUDA | [CMP-01/02](DATA_SPEC.md#cmp-01)、[READ-03](DATA_SPEC.md#read-03) |
| **双层 API 与排期 C** | CMake 隔离 `uss_core`（`uss_core.h`）与 `uss_views`（`uss_views.h`），均用 C++20 实现，扁平结构体 + 只读 JSON 元数据读出；Batch 1 专攻完整 `uss_core` + `uss-cli` + `.NET 4.8/10`，Batch 2 整体建 `uss_views`，Batch 3 Python/压测，Batch 4 全模式与 GPU 伴随层 | [SDK_CONTRACT.md](SDK_CONTRACT.md)、[IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md) |
| **领域模型与标准对齐** | 轻量 M:N `Region` + `ScanGroup` + 多目标/跨文件复检轻引线 + `cancel_empty_scan()`；分模式 Schema 对齐 Open NDE `(U,V,W)` 与 ASTM E2339/E2663 & NeXus 可选物理表 | [REL-01](DATA_SPEC.md#rel-01)、[SCAN-01/02](DATA_SPEC.md#scan-01)、[WIRE_FORMAT.md](WIRE_FORMAT.md#scan-schemas) |

---

## 4. 需求基线（`R-01`–`R-20`）

编号用于关联 Spec 与验证追踪，不表示已实现或验收通过。

| 编号 | 已确认需求与产品边界 |
|---|---|
| <a id="r-01"></a>R-01 | 中立交付容器（不变 `file_uuid`、轻量 M:N `Region`、逻辑拼接组 `ScanGroup` 与多 `Scan`，工件与 Run 可选）；原始采集区封存后永久只读且有独立指纹（禁续扫），支持跨文件复检/续扫轻引线（跨文件联合查询归 `D-19`） |
| <a id="r-02"></a>R-02 | 按扫描类型提供独立清晰的 Schema（Batch 1 单晶与相控阵全波，Batch 4 扩展 FMC、仅特征与流式混合留波）；底层共享同一套两级分块物理引擎；同采集流组内长度、dtype、样本表示与采样解释固定 |
| <a id="r-03"></a>R-03 | 采集层归组完整 Frame、波形、位置及关联后同步提交；SDK 不做时间配准、帧号回绕展开、逐流等待拼装或晚到补写 |
| <a id="r-04"></a>R-04 | 底层 `uss_core` 原生提供连续/离散帧清单按 Sub-Chunk 合并并发 `push` 读、声束/样本窗口裁切、有界 `staging_budget`、块几何查询、Zone Map 与 `CellIndex` $O(\log N)$ 查回；上层 `uss_views` 提供 A/B/C/D/S 标准视图与 C 扫像素追 A 波 |
| <a id="r-05"></a>R-05 | 原始波形槽位采用显式提交的 `uint32` 对齐 LSB-first packed bitset：有效非零与真实全 0 均无损保真，无效槽位零填充（全无效 Sub-Chunk 可哨兵省略零 I/O）；SDK 校验结构与类型，不做业务合法性判断 |
| <a id="r-06"></a>R-06 | 同步写入允许阻塞、无取消；高频 `flush()` 将未满零头封为变长小 Shard 落入 OS 页缓存并切换双槽 `Superblock` 保障进程崩溃可恢复，低频 `complete_scan`/`seal`/扩展提交强制 `fsync`；不负责设备背压 |
| <a id="r-07"></a>R-07 | 支持采集期**同/跨进程无锁快照隔离边写边读（`LIVE_READ` + `refresh()`）**；原始采集区封存后永久不可变，离线派生快照与 3D 空间索引支持纯追加至文件尾部扩展区（或写入同构独立旁路容器兜底只读介质） |
| <a id="r-08"></a>R-08 | 主文件无外部 `.wal` 依赖，时刻 100% 自包含；未封存崩溃文件通过显式 `RECOVER_READONLY` 模式原地零拷贝直读最后一个有效 `Superblock` 提交点，逐 Scan 报告可验证前缀，不修改或复制百 GB 原件 |
| <a id="r-09"></a>R-09 | 支持超过 100 GB、远超 RAM 的单文件；单 Scan 帧数在 `u64` 范围、`O(1)` 打开、有界内存、单条 A 波不跨块，无分卷与隐含全局 Frame 轴 |
| <a id="r-10"></a>R-10 | 支持无损压缩与 GPU 批量直通（优先 Vulkan，其次 CUDA）：内置 `none`、`shuffle+lz4`（Vulkan 主力，`32–64 KiB` raw block）、`shuffle+zstd`（归档/CPU+CUDA，`128–512 KiB` RFC 8878 帧），预留 `shuffle+gdeflate`；暴露 `std430` 对齐压缩直通原语与 4 KiB 物理偏移 |
| <a id="r-11"></a>R-11 | 采集设置按 Scan/事件/流组固定保存一次（最小解码核 + ASTM E2339/E2663 & NeXus 可选物理表 + Open NDE `(U,V,W)` 约定 + `VendorExtension`），不存逐帧配置历史；真实变化创建新 Scan |
| <a id="r-12"></a>R-12 | 多 Scan 原始结果在容器内独立并存不隐式融合；支持文件内 M:N `Region`、`ScanGroup` 与多目标复检引线；拼接 C 扫选点联动 B/D 切面默认限于来源 Scan 不自动跨接缝拼补 |
| <a id="r-13"></a>R-13 | 仅凭文件与 SDK（及 `uss-cli`）即可完整解释与访问全部超声数据（无歧义 `SignalDescriptor`、物理表、`crs_transforms` 刚体链、参数化曲面几何与关系），不依赖 UMS 或业务数据库 |
| <a id="r-14"></a>R-14 | 彻底零全局库锁，多线程/多进程自由并发 `pread`/`ReadFile`（不阻塞 `.NET` GC Finalizer）；同一句柄不并发；写者间通过 OS 文件唯一 ID + 排他哨兵锁互斥；双层纯 C11 ABI + C++/`.NET`（`net10.0`/`net48`）/Python 薄封装 |
| <a id="r-15"></a>R-15 | 每次读写调用强原子：`push` 在 `staging_budget` 内遇错目标缓冲逐字节不变；写失败无新增提交、Writer 进失败态禁原位重试、禁补写未提交尾部；独立报告错误码与提交状态（`COMMITTED / NOT_COMMITTED / UNKNOWN`） |
| <a id="r-16"></a>R-16 | 逻辑支持全波、仅特征与流式混合保留（Batch 1 落地 `full_wave`，Batch 4 扩展 `FeatureOnly`/`wave_and_feature`/`FMC`）；`EndStatus`（含 `CANCELLED_EMPTY`）与空 `Region` 如实记录缺口，正常封存拒空壳 |
| <a id="r-17"></a>R-17 | 伴生快照（原始区 `FileOpen` 态多次追加）与离线派生快照（尾部扩展版本链或同构旁路容器）共用同一模型，支持 1..N Scan、共享/按层状态与来源、`NOT_DETECTED` 保留波形追溯、历史来源不可篡改 |
| <a id="r-18"></a>R-18 | `uss_core` 原生提供按帧区间/离散清单/Zone Map/`CellIndex` 查回；`uss_views`（Batch 2）提供 3D 空间索引构建/尾部追加、按 `(x,y,z)` 查 `0~N` 候选与可插拔多回波代表选择 |
| <a id="r-19"></a>R-19 | 配套轻量命令行工具 `uss-cli`，提供无 GUI 场景下的容器结构检视（`inspect`）、全盘流式完整性核验（`verify`）、崩溃原件只读诊断/显式封存修复（`recover`）与尾部历史扩展精简副本导出（`compact`） |
| <a id="r-20"></a>R-20 | 承担跨系统文件数据交付：单文件独立携带原始采集区及尾部追加的索引/快照；只读介质或异地复核指定离线版本时显式挂载主文件与同构旁路文件并按 `file_uuid` 核对，不依赖本地当前指针；执行期分发与内存池归调用方 |

---

## 5. 明确排除范围

- **业务与算法职责（留在 UMS / 上层应用 / GPU 计算层）**：窗口选峰与前沿提取判据（原 `MEAS-01` 已移出 SDK）、离线 C 扫重算算法、包络/滤波/成像引擎、UI 与渲染控件、Workflow 与合格判据、设备驱动/采集归组/背压、执行期进程内分发与上位机内存池（`Batch-of-SoA`）、扫描复现、激光点云、标注与缺陷分析成果、图片/CSV 导出打包。
- **明确拒绝的存储与 ABI 行为**：
  - 封存后向原始采集区续扫追加新 Scan 或改写原始波形（`D-15` 已关闭）；
  - 正常完成 0 帧 Scan（须显式 `cancel_empty_scan`）、正常封存 0-Scan 空壳、写失败态原位重试；
  - 对尾部已追加扩展对象执行原地删除或覆写（精简须经 `compact` 另存新文件）；
  - C ABI 中的 `poll` 借用视图、`CUSTOM_STRUCT`、内嵌 HDF5/外部 `.wal`、内置 `deflate` 以及 `f64`/复数波形样本；
  - 将 Vulkan 或 CUDA 运行时作为 `uss_core` 的硬链接依赖。

<a id="integration-policy"></a>
## 6. 文档维护原则

1. [DATA_SPEC.md](DATA_SPEC.md) 是唯一权威数据与存储契约，[WIRE_FORMAT.md](WIRE_FORMAT.md) 定义精确字节布局，[SDK_CONTRACT.md](SDK_CONTRACT.md) 定义双层工程与 ABI 合同，[IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md) 定义可执行实施任务，架构理由一页一事记于 `decisions/`。
2. 任何实现偏差或需求变化先修订规范与 ADR，禁止在代码或测试中偷加第二套隐含契约。
