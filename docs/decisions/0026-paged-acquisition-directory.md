# ADR-0026：每次提交发布完整采集目录，只追加变化页

- 状态：已采纳（本轮索引审阅，用户确认）。细化 [ADR-0024](0024-native-append-only-container-sharding-and-layered-views.md) 的“增量索引”：增量指物理写入量，不要求读者回放提交历史。
- 规则：[Wire §8.1](../WIRE_FORMAT.md#acquisition-directory)、[CAP-01](../DATA_SPEC.md#cap-01)。不改变双槽提交、Overlay 版本链或 [ADR-0025](0025-failed-seal-validation-scope.md) 的失败封存后条件。

旧草案每 64 次 Flush 合并一次全量检查点。若每次新增一个 Shard，第 `j` 次检查点至少要写 `64j` 个 Shard 条目。限制 Delta 跳数既不能限制累计写量，也不能限制打开时读取一个全量索引所需的字节。

选择定长提交根和不可变有序目录页。写者先追加数据，再自叶向根追加变化页，最后切换槽；未变子树仍由原页承载。一个根足以查到该提交的全部采集对象，落后任意多次提交的 Reader 可直接换根。Manifest 使用同一目录，不在封存时复制全部条目。代价是小 Flush 也有路径页写放大，过时目录页留在原始区；不承诺每次 Flush 固定写一页或固定时延。

另一可行方案是分页检查点加短 Delta 链。它可以减少小提交的页写入，但点查、枚举与恢复都需要合并两种结构，本次不选。分支页导航到叶页可参照 [SQLite 文件格式 §1.6](https://www.sqlite.org/fileformat2.html#b_tree_pages)；把索引与大载荷分开、只在查询时读取可参照 [Parquet Page Index](https://parquet.apache.org/docs/file-format/pageindex/)。借用的是访问方式，不引入两者的文件格式、运行库或事务机制。
