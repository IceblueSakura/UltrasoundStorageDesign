# 文档索引

[返回项目入口](../README.md)。项目尚未发布，格式（0.1）与接口都未冻结。文档只写现状和现行决定，规则改变时直接修改，不保留旧说法。

| 想知道什么 | 看哪里 |
|---|---|
| 为谁做、做什么、不做什么 | [DESIGN](DESIGN.md) |
| 数据代表什么，失败后哪些事实成立 | [DATA_SPEC](DATA_SPEC.md) |
| 怎样解释磁盘上的每个字节 | [WIRE_FORMAT](WIRE_FORMAT.md) |
| 怎样调用、怎样取得发行包、出错时怎么办 | [SDK_CONTRACT](SDK_CONTRACT.md) |
| 为什么这样定，放弃了什么 | [DECISIONS](DECISIONS.md) |
| 做到哪一步，接下来做什么 | [IMPLEMENTATION_PLAN](IMPLEMENTATION_PLAN.md) |
| 测过什么，没测什么 | [SPEC_TEST_PLAN](SPEC_TEST_PLAN.md) |
| 还有什么没定 | [DECISION_DIRECTIONS](DECISION_DIRECTIONS.md) |
| 需求来自哪些真实场景 | [SCENARIO_AUDIT](SCENARIO_AUDIT.md) |

一条规则只在一处维护，其他文档引用它。数据含义以 DATA_SPEC 为准，字节布局以 WIRE_FORMAT 为准，函数签名以 [`uss_core.h`](../include/uss_core.h) 为准。

**第一次读**：先看 [DESIGN](DESIGN.md) 前两节，再看[逻辑模型](DATA_SPEC.md#logical-model)和[写入流程](SDK_CONTRACT.md#waveform-io)。要自己写读取程序，只需 [WIRE_FORMAT](WIRE_FORMAT.md)，可对照 `tools/uss_ref.py`。
