# ADR-0022：写失败后区分可交付封存与原件只读恢复

- 状态：已被 [ADR-0024](0024-native-append-only-container-sharding-and-layered-views.md) 替代（2026-12-02：转向原生 Append-Only 变长 Shard 容器后不再存在外部 `.wal` 依赖，主文件始终 100% 自包含可单文件交付或原地恢复）。原状态：已采纳。
- 范围：补充 [ADR-0009](0009-review-contract-clarifications.md) 的失败封存承诺与 [ADR-0021](0021-hdf5-simplification-wal-push-only-and-ndt-fixes.md) 的外部 WAL 回收条件。

一次成功的 Flush 可以把未满块的帧仅提交在 WAL。此时 `.h5` 和 WAL 联合验通，不能证明只交付 `.h5` 也能读到那一帧。

首版接受“未封存，保留原件供只读恢复”作为存储写错后的退路；不要求现场有第二块介质，也不要求 SDK 另存交付副本。代价是调用方须保留原件，通过恢复入口读取，而不能把它作为普通封存文件移交。若仍能安全带失败标记封存，则保留原有单文件交付承诺。操作员 Stop 或外设故障而存储仍健康时，仍走 `complete_scan(end_status)`。

契约见 [LIF-01/02](../DATA_SPEC.md#lif-01)，正反验例见 [T-14](../SPEC_TEST_PLAN.md#risk-verification)。这是首版验收要求，不是 M1 的实测结论。
