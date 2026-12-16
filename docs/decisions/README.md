# 决定记录（ADR）

[返回文档索引](../README.md)。每份记录一页，只写一个决定的背景、内容、理由与证据、后果及仍未决定的部分。本表按条款说明当前适用范围；各 ADR 正文的理由、旧编号与当时的未决项保留作历史记录。当前规则按[文档分工](../README.md)查阅；当前待决状态以[待决清单](../DECISION_DIRECTIONS.md)为准。

> **现行架构基线**：[ADR-0024](0024-native-append-only-container-sharding-and-layered-views.md) 已确立 **原生 Append-Only 两级分块单文件容器 + 双层 API（`uss_core` / `uss_views`）+ Vulkan 优先 GPU 直通** 路线；此前围绕 HDF5 容器、外部 `.wal`、恢复子进程与窗口选峰扩展的决定均已标注替代，仅保留历史记录供溯源。

| 编号 | 决定 | 状态 | 主要影响 |
|---|---|---|---|
| [ADR-0001](0001-stream-groups.md) | 引入同构流组；帧级附加记录统一承载 | 已采纳；经 ADR-0016 降为物理引擎参考抽象，现行数据组织见 ADR-0024 | 逻辑模型、WAV-01、PAR-01 |
| [ADR-0002](0002-durability-and-failure.md) | Flush 崩溃承诺、写失败态、提交记录与校验和 | 进程崩溃承诺保留；断电、HDF5 机制、失败封存全量深验分别由 ADR-0008、0024、0025 修订 | WRT-01/02/03、IO-01、LIF-01/02 |
| [ADR-0003](0003-explicit-validity-bitmap.md) | 显式位图区分真实全零波与缺失零填充 | ADR-0024 升级为 `uint32` 对齐 LSB-first 位图；ADR-0033 将设备质量分开记录 | STA-01、WAV-02、WRT-01 |
| [ADR-0004](0004-concurrency-and-borrow-scope.md) | 进程内串行化、多进程只读与 `poll` 借用 | 已被 ADR-0021 / ADR-0024 替代（无 `poll`、无全局锁、升级为无锁 SWMR 快照隔离） | CORE-01、BUF-01、R-14 |
| [ADR-0005](0005-file-format-range.md) | 限定 HDF5 1.10–1.14 写出格式 | **已被 ADR-0024 替代**（脱离 HDF5 容器壳） | 历史归档 |
| [ADR-0006](0006-core-io-and-selection-layer.md) | Core I/O 与纯选择层分离 | 已被 ADR-0024 演进为 `uss_core`（含离散帧与窗口裁切）+ `uss_views` 双层 C11 ABI | CORE-01、READ-01–03 |
| [ADR-0007](0007-documentation-structure.md) | 引入 ADR 与文档单一职责分工 | **有效** | 全部文档 |
| [ADR-0008](0008-process-crash-scope.md) | 高频 Flush 覆盖进程崩溃不强制 `fsync` | **有效（配合低频 `complete_scan`/`seal`/扩展提交强制 `fsync`）** | WRT-03、IO-01 |
| [ADR-0009](0009-review-contract-clarifications.md) | 单组矩阵、写期互斥检测、失败态活动 Scan 保持未完成 | 部分被 ADR-0024 修订（读端允许显式 `LIVE_READ` 无锁边写边读；写者间仍强制互斥） | FMC-01、CORE-01、LIF-01 |
| [ADR-0010](0010-public-api-stability.md) | 纯 C11 ABI 唯一稳定边界、64 位长度、显式缓冲、错误与提交状态分离 | **有效** | API-01、SDK_CONTRACT |
| [ADR-0011](0011-ultrasound-business-boundary.md) | 收敛超声专用 SDK 业务边界 | 核心边界有效；选峰与快照原地改写部分已由 ADR-0016 / ADR-0024 修订 | BUS-01、POS-01 |
| [ADR-0012](0012-basic-access-confirmed-and-deferred.md) | 仅选有效代表；前沿成对输出 | 同类有效候选仍有效；固定代表规则由 ADR-0014 修订，前沿/选峰由 ADR-0024 移出 SDK | ACCESS-01、BUS-01 |
| [ADR-0013](0013-region-relations-and-subset-scope.md) | 目标区域、复检局部来源、五类访问与四类子集 | **有效**（Region 实体化与 A/B/C/D/S 视图落点见 ADR-0024） | REL-01、SCAN-02、ACCESS-01 |
| [ADR-0014](0014-configurable-selection-and-snapshot-source.md) | 可插拔多回波代表策略；快照历史来源不可篡改 | 有效；选择归 `uss_views`，默认候选质量条件按 ADR-0033 | ACCESS-01、SNAP-01 |
| [ADR-0015](0015-cross-system-data-delivery.md) | 跨系统文件数据交付；执行期分发归调用方 | 有效；写期读见 ADR-0024，主系统导入外部文件的目标见 ADR-0030 | BUS-01、R-20 |
| [ADR-0016](0016-tiered-core-mode-schemas-and-immutable-seal.md) | 两层架构、分模式独立 Schema、Write-Once 原始数据、关闭 `D-15` | ADR-0024 移出选峰、允许尾部追加；分模式 Schema 按 ADR-0031 演进 | DOC-01、LIF-01、SNAP-01 |
| [ADR-0017](0017-core-v1-scope-and-domain-model.md) | 轻量 M:N `Region`、统一快照、最小解码核 + 标准可选物理表 | 业务模型有效；物理分块见 ADR-0024，全波准入见 ADR-0032 | REL-01、SCAN-02、META-01 |
| [ADR-0018](0018-storage-engine-swmr-and-strict-lifecycle.md) | HDF5 `MAP-02` + 按 Scan SWMR + 空对象守卫 | 存储机制由 ADR-0024 替代，失败封存深验前提由 ADR-0025 替代；严格非空与失败禁重试保留 | LIF-01、WRT-01 |
| [ADR-0019](0019-wire-encoding-and-core-io-contracts.md) | 列式位置、位图、`{i8..u32, f32}`、`XXH3-64`、离散合并读 | 编码原则有效；压缩与分块由 ADR-0024 升级为两级分块 + Vulkan 优先直通 | WAV-01、STA-01、CMP-01 |
| [ADR-0020](0020-implementation-stack-bindings-and-versioning.md) | C++20 + C11 ABI 静态单库、`.NET`（`net10.0`/`net48`）与三轴版本解耦 | 核心栈保留；去 HDF5 打包、拆分 `uss_core`/`uss_views` 与排期 C 见 ADR-0024 | API-01、SDK_CONTRACT |
| [ADR-0021](0021-hdf5-simplification-wal-push-only-and-ndt-fixes.md) | HDF5 减痛重构、外部 `.wal`、恢复子进程与 NDT 纠偏 | **HDF5/WAL/子进程部分已被 ADR-0024 替代**；NDT 纠偏、`ScanGroup`、`cancel_empty_scan`、`staging_budget` 保留吸收 | 领域模型、SDK_CONTRACT |
| [ADR-0022](0022-failed-seal-handoff.md) | 外部 `.wal` 导致写失败后无法单文件封存的退路 | **已被 ADR-0024 替代**（无外部 `.wal`，主文件始终 100% 自包含） | 历史归档 |
| [ADR-0023](0023-explicit-snapshot-handoff.md) | 跨系统复核按显式指定的快照版本，不依赖本地指针 | **有效（由 ADR-0024 吸收至尾部版本链与同构旁路文件显式挂载）** | SNAP-01、R-20 |
| [ADR-0024](0024-native-append-only-container-sharding-and-layered-views.md) | **原生 Append-Only 两级分块单文件容器、双区不可变+扩展尾区、无锁 SWMR、双层 API（`uss_core`/`uss_views`）与 Vulkan 优先 GPU 直通** | **已采纳（现行核心基线）** | **全部核心文档与实施计划** |
| [ADR-0025](0025-failed-seal-validation-scope.md) | 失败封存证明结构可达与同步发布，不代替波形深验 | **已采纳**（修订 ADR-0002/0018 的校验前提） | LIF-01、VAL-01、UC-23 |
| [ADR-0026](0026-paged-acquisition-directory.md) | 定长根发布完整逻辑目录，只追加变化页；查询不回放 Delta | **已采纳**（细化 ADR-0024 的采集索引） | MAP-02、CAP-01、Wire §8.1、UC-22/23/27 |
| [ADR-0027](0027-proven-unpublished-tail.md) | 只读选槽与可写重开分离；只回收可证明未发布的尾部 | **已采纳** | LIF-02、UC-23 |
| [ADR-0028](0028-compact-locked-delivery.md) | compact 保留采集身份、条目身份与原始字节，副本锁档 | **已采纳** | SNAP-01、UC-21 |
| [ADR-0029](0029-push-delivery-modes.md) | 默认原子、显式流式；取消公开“两遍读”选项 | **已采纳** | IO-01、BUF-01、UC-14/15 |
| [ADR-0030](0030-public-sdk-and-reference-viewer.md) | 双向交付与仅用公开接口的官方轻量工具 | **已采纳** | BUS-01、R-20 |
| [ADR-0031](0031-patterns-and-common-primitives.md) | Pattern、超声公共原语与物理存储解耦 | **已采纳**；不再按未知 Pattern 拒开整文件 | PAT-01、ID-01 |
| [ADR-0032](0032-waveform-admission.md) | 首版全波须有确定的信号含义和时间轴，不强求定量标定 | **已采纳** | WAV-01/02 |
| [ADR-0033](0033-waveform-presence-and-quality.md) | 整波留存、设备质量与默认代表资格分离 | **已采纳** | STA-01、QUAL-01、ACCESS-01 |
| [ADR-0034](0034-whole-waveform-retention.md) | 波形按整条保留，按需读窗；取消逐门片段归档 | **已采纳** | RET-01、WAV-02、ACCESS-01 |

新增决定按下一个编号追加；被替代的记录保留原文，状态标注“已被 ADR-xxxx 替代”。
