# 决定记录（ADR）

[返回文档索引](../README.md)。每份记录一页，只写一个决定的背景、内容、理由与证据、后果及仍未决定的部分。规则正文以 [DATA_SPEC.md](../DATA_SPEC.md) 为唯一权威来源；ADR 记录演进与取舍，不另立第二套规范。

> **现行架构基线**：[ADR-0024](0024-native-append-only-container-sharding-and-layered-views.md) 已确立 **原生 Append-Only 两级分块单文件容器 + 双层 API（`uss_core` / `uss_views`）+ Vulkan 优先 GPU 直通** 路线；此前围绕 HDF5 容器、外部 `.wal`、恢复子进程与窗口选峰扩展的决定均已标注替代，仅保留历史记录供溯源。

| 编号 | 决定 | 状态 | 主要影响 |
|---|---|---|---|
| [ADR-0001](0001-stream-groups.md) | 引入同构流组；帧级附加记录统一承载 | 已采纳；经 ADR-0016 降为物理引擎参考抽象，现行数据组织见 ADR-0024 | 逻辑模型、WAV-01、PAR-01 |
| [ADR-0002](0002-durability-and-failure.md) | Flush 崩溃承诺、写失败态、提交记录与校验和 | 核心契约保留；断电由 ADR-0008 替代，HDF5 实现机制由 ADR-0024 替代 | WRT-01/02/03、IO-01、LIF-01/02 |
| [ADR-0003](0003-explicit-validity-bitmap.md) | 写入显式提交完整有效性位图；有效全 0 与无效零填充分离 | **有效（由 ADR-0024 继承并升级为 `uint32` 对齐 LSB-first bitset）** | STA-01、WAV-02、WRT-01 |
| [ADR-0004](0004-concurrency-and-borrow-scope.md) | 进程内串行化、多进程只读与 `poll` 借用 | 已被 ADR-0021 / ADR-0024 替代（无 `poll`、无全局锁、升级为无锁 SWMR 快照隔离） | CORE-01、BUF-01、R-14 |
| [ADR-0005](0005-file-format-range.md) | 限定 HDF5 1.10–1.14 写出格式 | **已被 ADR-0024 替代**（脱离 HDF5 容器壳） | 历史归档 |
| [ADR-0006](0006-core-io-and-selection-layer.md) | Core I/O 与纯选择层分离 | 已被 ADR-0024 演进为 `uss_core`（含离散帧与窗口裁切）+ `uss_views` 双层 C11 ABI | CORE-01、READ-01–03 |
| [ADR-0007](0007-documentation-structure.md) | 引入 ADR 与文档单一职责分工 | **有效** | 全部文档 |
| [ADR-0008](0008-process-crash-scope.md) | 高频 Flush 覆盖进程崩溃不强制 `fsync` | **有效（配合低频 `complete_scan`/`seal`/扩展提交强制 `fsync`）** | WRT-03、IO-01 |
| [ADR-0009](0009-review-contract-clarifications.md) | 单组矩阵、写期互斥检测、失败态活动 Scan 保持未完成 | 部分被 ADR-0024 修订（读端允许显式 `LIVE_READ` 无锁边写边读；写者间仍强制互斥） | FMC-01、CORE-01、LIF-01 |
| [ADR-0010](0010-public-api-stability.md) | 纯 C11 ABI 唯一稳定边界、64 位长度、显式缓冲、错误与提交状态分离 | **有效** | API-01、SDK_CONTRACT |
| [ADR-0011](0011-ultrasound-business-boundary.md) | 收敛超声专用 SDK 业务边界 | 核心边界有效；选峰与快照原地改写部分已由 ADR-0016 / ADR-0024 修订 | BUS-01、POS-01 |
| [ADR-0012](0012-basic-access-confirmed-and-deferred.md) | 仅选有效代表；前沿成对输出 | 代表选择已由 ADR-0014 修订；窗口选峰已由 ADR-0024 移出 SDK 范围 | 历史归档 |
| [ADR-0013](0013-region-relations-and-subset-scope.md) | 目标区域、复检局部来源、五类访问与四类子集 | **有效**（Region 实体化与 A/B/C/D/S 视图落点见 ADR-0024） | REL-01、SCAN-02、ACCESS-01 |
| [ADR-0014](0014-configurable-selection-and-snapshot-source.md) | 可插拔多回波代表策略；快照历史来源不可篡改 | **有效**（多回波策略落于 `uss_views` + 3D 空间索引） | ACCESS-01、SNAP-01 |
| [ADR-0015](0015-cross-system-data-delivery.md) | 跨系统文件数据交付；执行期分发归调用方 | **有效**（写期读限制由 ADR-0024 放宽为显式 `LIVE_READ`） | BUS-01、R-20 |
| [ADR-0016](0016-tiered-core-mode-schemas-and-immutable-seal.md) | 两层架构、分模式独立 Schema、Write-Once 原始数据、关闭 `D-15` | 部分被 ADR-0024 修订（移除选峰扩展、升级为双区单文件允许尾部只追加扩展对象） | DOC-01、LIF-01、SNAP-01 |
| [ADR-0017](0017-core-v1-scope-and-domain-model.md) | 轻量 M:N `Region`、统一快照、最小解码核 + 标准可选物理表 | 业务模型有效；物理分块升级为两级 Shard/Sub-Chunk（ADR-0024） | REL-01、SCAN-02、META-01 |
| [ADR-0018](0018-storage-engine-swmr-and-strict-lifecycle.md) | HDF5 `MAP-02` + 按 Scan SWMR + 空对象守卫 | **存储机制已被 ADR-0024 替代**；严格非空与写失败禁重试原则保留 | LIF-01、WRT-01 |
| [ADR-0019](0019-wire-encoding-and-core-io-contracts.md) | 列式位置、位图、`{i8..u32, f32}`、`XXH3-64`、离散合并读 | 编码原则有效；压缩与分块由 ADR-0024 升级为两级分块 + Vulkan 优先直通 | WAV-01、STA-01、CMP-01 |
| [ADR-0020](0020-implementation-stack-bindings-and-versioning.md) | C++20 + C11 ABI 静态单库、`.NET`（`net10.0`/`net48`）与三轴版本解耦 | 核心栈保留；去 HDF5 打包、拆分 `uss_core`/`uss_views` 与排期 C 见 ADR-0024 | API-01、SDK_CONTRACT |
| [ADR-0021](0021-hdf5-simplification-wal-push-only-and-ndt-fixes.md) | HDF5 减痛重构、外部 `.wal`、恢复子进程与 NDT 纠偏 | **HDF5/WAL/子进程部分已被 ADR-0024 替代**；NDT 纠偏、`ScanGroup`、`cancel_empty_scan`、`staging_budget` 保留吸收 | 领域模型、SDK_CONTRACT |
| [ADR-0022](0022-failed-seal-handoff.md) | 外部 `.wal` 导致写失败后无法单文件封存的退路 | **已被 ADR-0024 替代**（无外部 `.wal`，主文件始终 100% 自包含） | 历史归档 |
| [ADR-0023](0023-explicit-snapshot-handoff.md) | 跨系统复核按显式指定的快照版本，不依赖本地指针 | **有效（由 ADR-0024 吸收至尾部版本链与同构旁路文件显式挂载）** | SNAP-01、R-20 |
| [ADR-0024](0024-native-append-only-container-sharding-and-layered-views.md) | **原生 Append-Only 两级分块单文件容器、双区不可变+扩展尾区、无锁 SWMR、双层 API（`uss_core`/`uss_views`）与 Vulkan 优先 GPU 直通** | **已采纳（现行核心基线）** | **全部核心文档与实施计划** |

新增决定按下一个编号追加；被替代的记录保留原文，状态标注“已被 ADR-xxxx 替代”。
