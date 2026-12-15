# ADR-0023：跨系统复核按明确交付的快照版本

- 状态：已采纳并由 [ADR-0024](0024-native-append-only-container-sharding-and-layered-views.md) 吸收延续（适用于尾部扩展版本链指定版本复核及只读介质同构旁路文件显式挂载）。
- 范围：[ADR-0015](0015-cross-system-data-delivery.md) 的跨系统读取与 [ADR-0021](0021-hdf5-simplification-wal-push-only-and-ndt-fixes.md) 的版本化旁路。

发送端在复核期间可能继续重算；“本机现在显示哪张图”与“这次请另一台电脑复核哪张图”并不等价。交付按调用方明确选定的不可变版本，不把 `current.json` 当成交付清单。版本选择靠显式给定的旁路文件，`source_file_uuid` 只回答其来源是哪份主文件，不在多个版本中选新旧。

这样接收方无需 UMS 数据库、目录命名约定或最新版本服务即可复核指定结果。发送方负责选对版本；只交原始文件不能证明某个派生版本不存在。沿用已有文件身份，不新增磁盘字段、打包接口或多文件发现引擎。规则见 [SNAP-01](../DATA_SPEC.md#snap-01)，验收见 [UC-21](../SPEC_TEST_PLAN.md#risk-verification)。
