# 文档索引

[返回项目入口](../README.md)。架构基线是 [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md)；Spec `0.4-draft` 与 Wire `1.0-draft` 仍在设计审阅，尚无产品实现或验收结果。

## 按审阅问题找正文

| 我想确认什么？ | 权威位置与边界 |
|---|---|
| 为谁解决什么问题，哪些事不做？ | [DESIGN](DESIGN.md)：角色、访问场景、两层职责、需求 R-01～R-20 |
| 数据代表什么，失败时哪些事实仍成立？ | [DATA_SPEC](DATA_SPEC.md)：领域模型、存储可见性及 U-01～U-16 不变量；不靠样例推断通用规则 |
| 独立读者如何解释磁盘字节？ | [WIRE_FORMAT](WIRE_FORMAT.md)：字段、偏移、对齐、校验及提交顺序；H/P 是编码示例 |
| 调用者能做什么，如何知道成功或失败？ | [SDK_CONTRACT](SDK_CONTRACT.md)：C11 ABI、句柄、状态机、并发、绑定和 CLI |
| 哪些已经决定，哪些仍有两种答案？ | [ADR 索引](decisions/README.md)记录理由及替代关系；[待决清单](DECISION_DIRECTIONS.md)集中记录冻结证据、实机输入和后置项 |
| 需求来自哪里，未来如何判断满足？ | [SCENARIO_AUDIT](SCENARIO_AUDIT.md)保留上游事实和历史证据边界；[SPEC_TEST_PLAN](SPEC_TEST_PLAN.md)维护独立期望与 UC 门禁（均未运行） |
| 将来按什么依赖顺序交付？ | [IMPLEMENTATION_PLAN](IMPLEMENTATION_PLAN.md)：Batch 1–4 任务与建议验证命令；不是当前启动指令，不定义格式或 ABI |

按 [ADR-0007](decisions/0007-documentation-structure.md)，一项规则在所属正文维护，其他文稿引用。发现冲突先对照采纳决定的替代范围；若不能据此判定，进入待决清单，不以实现计划或测试中的单个例子定案。

## 沿一条 A 波审阅

- **当前评审：[哪些技术需要不同的采集模型？](DECISION_DIRECTIONS.md#frame-review)** 先比较收发关系和实收输出，再讨论哪些事实归 Pattern。
  - 记录是什么：[设备事实](SCENARIO_AUDIT.md#waveform-evidence) → [公共原语](DATA_SPEC.md#pat-01) → [全波准入](DATA_SPEC.md#wav-01)。
  - 在哪里取得：[行扫反例](SCENARIO_AUDIT.md#line-evidence) → [记录身份](DATA_SPEC.md#rec-01) → [位置依据](DATA_SPEC.md#pos-01)。
  - 如何复核：[质量和默认代表](DATA_SPEC.md#qual-01) → [公共访问与专属解释](SDK_CONTRACT.md#pattern-access) → [写入与查回](SDK_CONTRACT.md#waveform-io) → [独立验例](SPEC_TEST_PLAN.md#waveform-cases)。

[D-20～22](DECISION_DIRECTIONS.md#pattern-wire) 是仍需审阅的编码与设备边界，不能把 H/P 样例当成完整格式。

## 契约锚点快速入口

- **数据与存储契约（`DATA_SPEC.md`）**：
  - 边界与模型：[DOC-01](DATA_SPEC.md#doc-01) · [CORE-01](DATA_SPEC.md#core-01) · [API-01](DATA_SPEC.md#api-01) · [BUS-01](DATA_SPEC.md#bus-01) · [PAT-01](DATA_SPEC.md#pat-01) · [RET-01](DATA_SPEC.md#ret-01) · [REL-01](DATA_SPEC.md#rel-01) · [SNAP-01](DATA_SPEC.md#snap-01) · [ACCESS-01](DATA_SPEC.md#access-01)
  - 采集实体与编码：[逻辑模型](DATA_SPEC.md#logical-model) · [SCAN-01/02](DATA_SPEC.md#scan-01) · [REC-01/02](DATA_SPEC.md#rec-01) · [ID-01/02](DATA_SPEC.md#id-01) · [META-01](DATA_SPEC.md#meta-01) · [WAV-01/02](DATA_SPEC.md#wav-01) · [STA-01](DATA_SPEC.md#sta-01) · [QUAL-01](DATA_SPEC.md#qual-01) · [POS-01/02](DATA_SPEC.md#pos-01) · [PA-01](DATA_SPEC.md#pa-01) · [PAR-01](DATA_SPEC.md#par-01) · [FMC-01/02](DATA_SPEC.md#fmc-01)
  - 容器、耐久、并发与 GPU：[MAP-01/02](DATA_SPEC.md#map-01) · [WRT-01–03](DATA_SPEC.md#wrt-01) · [IO-01](DATA_SPEC.md#io-01) · [LIF-01/02](DATA_SPEC.md#lif-01) · [READ-01–03](DATA_SPEC.md#read-01) · [BUF-01](DATA_SPEC.md#buf-01) · [CAP-01](DATA_SPEC.md#cap-01) · [CMP-01/02](DATA_SPEC.md#cmp-01) · [VAL-01](DATA_SPEC.md#val-01) · [不变量 U-01–U-16](DATA_SPEC.md#invariants) · [待定项](DECISION_DIRECTIONS.md)
- **原生二进制格式（`WIRE_FORMAT.md`）**：[全局约定](WIRE_FORMAT.md#global-rules) · [双槽 Superblock](WIRE_FORMAT.md#superblock) · [Record 信封](WIRE_FORMAT.md#record-envelope) · [双区层次与元数据](WIRE_FORMAT.md#metadata-records) · [分模式 Schema](WIRE_FORMAT.md#scan-schemas) · [两级 Shard/Sub-Chunk 与编解码](WIRE_FORMAT.md#waveform-shards) · [FrameMeta Zone 与 CellIndex](WIRE_FORMAT.md#frame-meta) · [索引、Overlay Tail 与旁路](WIRE_FORMAT.md#index-and-overlay) · [写入/SWMR/崩溃协议](WIRE_FORMAT.md#durability-protocol) · [H/P 样例](WIRE_FORMAT.md#worked-examples)
- **工程合同与执行入口**：[SDK_CONTRACT.md](SDK_CONTRACT.md) · [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)
