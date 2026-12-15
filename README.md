# UltrasoundStorageDesign

这是面向超声采集与复核的单文件存储格式及读写 SDK **设计仓库**。优先保证内部系统的波形和关联事实无损存取，同时面向双向交付：外部实验程序按位置取波，简化扫描工具写文件供 UMS 导入分析。规划中的官方轻量分析工具也只使用公开 SDK。

[ADR-0024](docs/decisions/0024-native-append-only-container-sharding-and-layered-views.md) 已选定原生 `.uss` 容器：`uss_core` 负责采集、快照隔离读取、恢复与扩展存取；`uss_views` 只通过 Core 公开接口提供 A/B/C/D/S 视图、物理换算与空间查询。采集区封存后不续扫，离线结果可追加到文件尾部或单独交付旁路。闸门选峰、离线重算算法与 UI 由调用方负责。

[Pattern 与公共原语](docs/DATA_SPEC.md#pat-01)把单晶通道、相控阵声束等领域解释与分块、压缩分开。首版全波要求信号和时间轴可解释；完整异常波保留原码，[缺失与质量分开记录](docs/DATA_SPEC.md#qual-01)。

**当前是设计审阅阶段**：数据契约为 `0.4-draft`，Wire 为 `1.0-draft`，未冻结文件格式或 ABI，尚无产品实现。建议先读[产品设计与需求](docs/DESIGN.md)，再对照[冻结前所缺的证据与实机输入](docs/DECISION_DIRECTIONS.md)审阅；各规范的职责与规则入口见[文档索引](docs/README.md)。[分批实施计划](docs/IMPLEMENTATION_PLAN.md)留作后续交接，不代表已启动或已通过验收。

`experiments/m1/` 与 `archive/` 保留早期 HDF5 原型和压缩微基准；它们不是现行原生容器的实现或性能证据。
