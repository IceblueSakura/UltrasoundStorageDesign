# 文档索引

[返回项目入口](../README.md)。现行基线：[ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md)（Spec `0.4-draft` + 原生单文件 [WIRE_FORMAT.md](WIRE_FORMAT.md) `1.0-draft` + [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)）；所有历史 HDF5/外部 `.wal`/子进程/选峰扩展方案已退役，仅在 `decisions/` 保留溯源记录。

## 文档清单与唯一职责

按 [ADR-0007](decisions/0007-documentation-structure.md) 遵循单一职责原则，不在多份文档间重复维护第二套规范：

### 核心设计文档（必读）

| 顺序 | 文档 | 唯一职责 |
|---|---|---|
| 1 | [DESIGN.md](DESIGN.md) | 产品全景、双层架构（`uss_core` + `uss_views`）、A/B/C/D/S 与 GPU 访问模型、需求基线（`R-01`–`R-20`）与排除范围 |
| 2 | [DATA_SPEC.md](DATA_SPEC.md) | 唯一权威**数据与存储契约**：逻辑模型、双区不可变+扩展尾区、两级分块、无锁 SWMR 与崩溃恢复、不变量（`U-01`–`U-16`）与剩余待定项 |
| 3 | [WIRE_FORMAT.md](WIRE_FORMAT.md) | **原生单文件二进制格式 `1.0-draft`**：双槽 4 KiB Superblock、Record 信封、4 KiB Shard + 16B Sub-Chunk、`FrameMeta` Zone Map、Overlay Tail / Sidecar、分模式 Schema 与 H/P 样例 |
| 4 | [SDK_CONTRACT.md](SDK_CONTRACT.md) | **双层工程合同**：CMake `uss_core`/`uss_views` 隔离、纯 C11 ABI（`uss_core.h`/`uss_views.h`）、生命周期状态机、写者哨兵锁、GPU 直通对齐、`.NET`/Python/`uss-cli` 合同与版本门禁 |
| 5 | [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md) | **可执行分批实施计划（排期 C：Batch 1–4）**：目标文件与接口映射、逐任务交付物/依赖/验证命令及高风险失败模式清单（直接交执行会话使用） |
| 决策记录 | [decisions/](decisions/README.md) | 一页一事，记录现行与历史架构决定的背景、理由、证据与替代关系 |

### 验证、输入与事实留档（按需查阅）

| 文档 | 唯一职责 |
|---|---|
| [SPEC_TEST_PLAN.md](SPEC_TEST_PLAN.md) | 小型独立数值夹具（`H`/`P`/`W`/`F`）、`UC`/`T` 验证追踪、Fuzz 与崩溃/SWMR 压测要求、Batch 1–4 验收门禁 |
| [DECISION_DIRECTIONS.md](DECISION_DIRECTIONS.md) | 仅列剩余待补真实设备事实输入（`D-02`/`D-09`/`D-03`/`D-04`）与 Batch 3/4 后置演进项 |
| [SCENARIO_AUDIT.md](SCENARIO_AUDIT.md) | UMS 扫描流程与架构收敛输入事实留档、设备审计模板与历史微基准局限 |

## 契约锚点快速入口

- **数据与存储契约（`DATA_SPEC.md`）**：
  - 边界与模型：[DOC-01](DATA_SPEC.md#doc-01) · [CORE-01](DATA_SPEC.md#core-01) · [API-01](DATA_SPEC.md#api-01) · [BUS-01](DATA_SPEC.md#bus-01) · [RET-01](DATA_SPEC.md#ret-01) · [REL-01](DATA_SPEC.md#rel-01) · [SNAP-01](DATA_SPEC.md#snap-01) · [ACCESS-01](DATA_SPEC.md#access-01)
  - 采集实体与编码：[逻辑模型](DATA_SPEC.md#logical-model) · [SCAN-01/02](DATA_SPEC.md#scan-01) · [REC-01/02](DATA_SPEC.md#rec-01) · [ID-01/02](DATA_SPEC.md#id-01) · [META-01](DATA_SPEC.md#meta-01) · [WAV-01/02](DATA_SPEC.md#wav-01) · [STA-01](DATA_SPEC.md#sta-01) · [POS-01/02](DATA_SPEC.md#pos-01) · [PA-01](DATA_SPEC.md#pa-01) · [PAR-01](DATA_SPEC.md#par-01) · [FMC-01/02](DATA_SPEC.md#fmc-01)
  - 容器、耐久、并发与 GPU：[MAP-01/02](DATA_SPEC.md#map-01) · [WRT-01–03](DATA_SPEC.md#wrt-01) · [IO-01](DATA_SPEC.md#io-01) · [LIF-01/02](DATA_SPEC.md#lif-01) · [READ-01–03](DATA_SPEC.md#read-01) · [BUF-01](DATA_SPEC.md#buf-01) · [CAP-01](DATA_SPEC.md#cap-01) · [CMP-01/02](DATA_SPEC.md#cmp-01) · [VAL-01](DATA_SPEC.md#val-01) · [不变量 U-01–U-16](DATA_SPEC.md#invariants) · [待定项](DATA_SPEC.md#open-items)
- **原生二进制格式（`WIRE_FORMAT.md`）**：[全局约定](WIRE_FORMAT.md#global-rules) · [双槽 Superblock](WIRE_FORMAT.md#superblock) · [Record 信封](WIRE_FORMAT.md#record-envelope) · [双区层次与元数据](WIRE_FORMAT.md#metadata-records) · [分模式 Schema](WIRE_FORMAT.md#scan-schemas) · [两级 Shard/Sub-Chunk 与编解码](WIRE_FORMAT.md#waveform-shards) · [FrameMeta Zone 与 CellIndex](WIRE_FORMAT.md#frame-meta) · [索引、Overlay Tail 与旁路](WIRE_FORMAT.md#index-and-overlay) · [写入/SWMR/崩溃协议](WIRE_FORMAT.md#durability-protocol) · [H/P 样例](WIRE_FORMAT.md#worked-examples)
- **工程合同与执行入口**：[SDK_CONTRACT.md](SDK_CONTRACT.md) · [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)
