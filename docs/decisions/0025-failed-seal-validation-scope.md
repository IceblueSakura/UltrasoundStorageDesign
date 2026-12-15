# ADR-0025：失败封存证明结构可达，波形另行深验

- 状态：已采纳（原生容器草案审阅，用户确认）。
- 替代范围：仅替代 [ADR-0002](0002-durability-and-failure.md) 决定 5、[ADR-0018](0018-storage-engine-swmr-and-strict-lifecycle.md) 决定 3 中“全部已提交数据通过深验才允许失败封存”的前提；不改变 Flush 后条件、失败禁重试或普通 Reader 的逐块校验。
- 规则：[LIF-01](../DATA_SPEC.md#lif-01)、[VAL-01](../DATA_SPEC.md#val-01)；验收：[UC-23](../SPEC_TEST_PLAN.md#risk-verification)。

采集写盘出错时，调用方需要在有限的退场时间内尽力保住已提交成果。逐块重读此前已完成的百 GB 波形才能封存，会把退场与全文件体检绑在一起；反过来，仅能写头槽也不足以交付，因为封存槽引用的 Manifest 必须存在。

因此 `SEALED_WITH_FAILURE` 的成功条件是已提交前缀的元数据与索引可达，且对应 Manifest 和封存槽按同步协议成功发布。它不证明每个波形块均已深验，也不保证固定耗时。普通 Reader 在实际读取时检查所读块；需要全文件完整性结论时单独执行 `verify`。若不能安全封存，则保留原件供只读诊断，不把不确定结果当作成功交付。
