# 剩余待补输入与后置演进清单

状态：依据 [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md) 完成全新原生单文件容器与双层 API 定型；全部架构级分叉已闭合，可执行开发任务详见 [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)，唯一权威状态总表见 [DATA_SPEC.md#open-items](DATA_SPEC.md#open-items)。

本文仅维护**尚待补充的真实设备事实输入**与 **Batch 3/4 后置演进项**，不重复既定设计。

---

## 1. 待补真实设备与负载事实输入（不阻塞 Batch 1 启动）

| 关联编号 | 所需真实输入 | 归位与作用 |
|---|---|---|
| **D-09**（物理表实机核对） | 首批单晶与相控阵（含水浸/喷水）真实采集方案与单帧样本 | 记录入 [SCENARIO_AUDIT.md](SCENARIO_AUDIT.md)，核对 ASTM E2339/E2663 可选物理表完备性，供 `1.0-rc` 冻结 JSON Schema |
| **D-02**（规模与全链路内存预算） | 首发模式典型/最大 `K_g`、`S_g`、最大单 Frame 字节数、持续/突发写入速率与全链路峰值内存门槛 | 校准 Batch 1–2 的安全上限常量与 Batch 3 超 RAM 验收门槛 |
| **D-03 / D-04**（分块与压缩默认校准） | 真实波形样本上的压缩率与 A/B/D/S 典型视窗访问权重 | 在真实数据上微调外层 Shard（2–8 MiB）、`K_tile`（16/32）与内层 Sub-Chunk（LZ4 32–64 KiB / Zstd 128–512 KiB）默认值，不改二进制格式 |

---

## 2. 明确后置至 Batch 2–4 的演进项（不阻塞 Batch 1 `uss_core`）

| 批次 | 议题与编号 | 说明 |
|---|---|---|
| **Batch 2（`uss_views`）** | **3D 空间索引与可插拔多回波代表策略（`D-17`）** | 基于 `uss_core` 尾部 Overlay 追加接口落地，不改动原始采集区格式 |
| **Batch 3（生态与压测）** | **官方 Python 绑定、Fuzz/百 GB 压测与可选 `.nde` 互转** | 对齐 Open NDE `(U,V,W)` 约定；`1.0-rc` 起启用 `SONAME`/`abidiff` 门禁 |
| **Batch 4（全模式与 GPU）** | **`FMC`、`FeatureOnly`、`wave_and_feature`、`D-06`（Vulkan 优先 / CUDA 其次 GPU 解压伴随层）** | 格式枚举与 4 KiB / 16B / `uint32` / `std430` 对齐已在 Batch 1 预留就位；`shuffle+gdeflate` 按需在 Batch 4 启用 |
| **Batch 4+（按需）** | **多独立运动探头（`D-13`）、部分/跨组 FMC 矩阵（`D-14`）、多文件联合查询引擎（`D-19`）** | Wire 1.0 已预留 `target_file_uuid` 与 `continuation_of_file_uuid` 元数据指针 |
