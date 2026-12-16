# 扫描场景、业务事实留档与历史基准局限

状态：已同步至 [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md) 基线（原生 Append-Only 双区单文件容器 + `uss_core`/`uss_views` 双层 API + Vulkan 优先 GPU 直通）。本文仅留档真实业务/设备事实输入（`A-01` UMS 扫描流程、`A-03～A-07`/`A-12` UMS 架构收敛输入）、后续设备核查模板及早期归档微基准局限，不新增规范。

总体架构见 [DESIGN.md](DESIGN.md)，唯一数据契约见 [DATA_SPEC.md](DATA_SPEC.md)，原生二进制格式见 [WIRE_FORMAT.md](WIRE_FORMAT.md)，工程合同见 [SDK_CONTRACT.md](SDK_CONTRACT.md)，分批实施计划见 [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)。

---

## 1. 先对齐四种“顺序”

| 对象 | 现行契约落点 | 待随实机样本核对的缺口 |
|---|---|---|
| Frame 索引 `n` | Scan 内唯一记录身份与权威前缀，缺失槽位以 `uint32` 对齐 LSB-first `valid=0` + 零填充（全缺失子块哨兵省略）表达 | 上游位图来源、各模式帧结构与最大帧字节规模（`D-02`） |
| 设备来源 trigger/event ID | `FrameMeta` `aux_columns`（`required`/`nullable`），上游适配层消化硬件回绕 | 跳号/重复语义、多事件来源说明 |
| 原始采集位置 | Frame 绑定历史位置，PA 同帧共用 `P_n`，带显式 `pos_valid`、编码器逐轴掩码、同步等级与 Zone Map 包围盒 | 参考系、单位与实际同步等级覆盖（`D-09`） |
| 空间网格/算法顺序 | 可选定长 `CellCoord[Frame]` + 分块校验排序 `CellIndex`（$O(\log N)$）；3D 空间索引归 Batch 2 `uss_views` | 往返/蛇形扫描线与 A/B/D/S 实际视窗权重（`D-03`） |

位置值相等不合并 Frame，帧相邻不证明空间邻接，共同 Frame 不证明同时激发；采集层保证原始绑定准确性，SDK 不做时间配准。

---

## 2. 扫描场景与实机核查清单

| 主题 | 现行契约入口 | 需补充的真实设备/业务事实（`D-02`/`D-09`/`D-03`） |
|---|---|---|
| A-01 一次扫描边界 | [SCAN-01/02](DATA_SPEC.md#scan-01)、[LIF-01](DATA_SPEC.md#lif-01)：双区单文件、轻量 M:N `Region`、`ScanGroup`、`EndStatus`、`cancel_empty_scan`、原始区禁续扫 | UMS 流程见 [ums-scan-flow](#ums-scan-flow)；外部写入方多区域拼接与复检样本 |
| A-02 轨迹与触发方式 | [REC-01](DATA_SPEC.md#rec-01)、[POS-02](DATA_SPEC.md#pos-02)：记录轴非网格、`FrameMeta` Zone Map + 分块 `CellIndex` | 非等距触发、往返/蛇形扫描方向、编码器来源与步进-触发时序 |
| A-03 输出与物理测点 | [WAV-01](DATA_SPEC.md#wav-01)、[REL-01](DATA_SPEC.md#rel-01)：单晶/PA 独立 Schema、Open NDE `(U,V,W)`、区分阵元与合成输出 | 首批单晶/PA 设备真实事件—接收输出—通道/声束映射与最大 Frame 字节数 |
| A-04 位置及异常 | [POS-01/02](DATA_SPEC.md#pos-01)：无位置合法（0 字段省略）、`pos_valid=0` 保全波形、编码器逐轴掩码、姿态约定、`crs_transforms` | 首批设备具体位置模式与 `nullable` 附加列（含水浸 `interface_tof_ns`）清单 |
| A-05 已有数据解释 | [REL-01](DATA_SPEC.md#rel-01)、[META-01](DATA_SPEC.md#meta-01)：最小解码核 + ASTM E2339/E2663 可选物理表（水浸/2D-TCG/PCS）+ 参数化曲面几何 + `VendorExtension` | 单晶/PA 首批设备物理字段与单位逐项核对 |
| A-06 存储阻塞、并发与中断 | [MAP-02](DATA_SPEC.md#map-02)、[WRT-01–03](DATA_SPEC.md#wrt-01)、[LIF-02](DATA_SPEC.md#lif-02)：双槽 `Superblock`、零外部 `.wal`、无锁 `LIVE_READ`、`RECOVER_READONLY` 原地直读 | 调用方 `flush()` 频率、可接受损失窗口与退场超时参数 |

<a id="ums-scan-flow"></a>
### UMS 扫描流程实证输入（A-01）

| 模板项 | UMS 输入及适用范围 |
|---|---|
| 场景 | UMS 按段日程顺序采集；同一区域可有多遍，一遍可分次执行，无位置实验不虚构区域 |
| 证据来源 | SpatialNdt `37353e1` 工艺、段日程与存储规格，2026-12-16 联合评审；更新此前“每区域一段、仅速度变化”的样例，不代表实机验证 |
| 实际动作与预期 | Start 冻结日程；段间排空后可切换兼容的增益、TCG、采样延迟和法则等，按段记录实际生效值。暂停继续不拆段；Stop 时保留已有数据，区分未执行、取消空段和提前结束。未执行的第二遍可能与已完成的第一遍共用区域，不能仅靠空 `Region` 判断。无自洽数据不交付空文件 |
| 复检与续扫 | 复检是另一次独立 Run，写新文件；没有封存后原文件续扫的需求。派生结果如何存储是 SDK 的设计选择，见 [SNAP-01](DATA_SPEC.md#snap-01) |
| 容器与实体映射 | UMS 候选为一次 Run 一个主文件、每个有数据的段一个 Scan；遍次、实物、任务覆盖及整束保存由 UMS 核对，不是第三方写入的前提 |

<a id="line-evidence"></a>
### 单晶行扫：触发、实收与空间对应（A-02 / A-04）

用户提供的现场场景，不是所有设备的时序约束。运动控制器按位置触发收发仪，收发仪同步输出触发采集卡。控制器回读的脉冲总数只用于核对，采集卡序号也未必能对应运动点号。平面等距点列和曲面轨迹点列都可能与实收记录不等长。

| UMS 场景 | 独立读取要能分辨什么 |
|---|---|
| 计划 200 点，控制器报告 198 次，收到 198 条，无逐波定位 | 原计划不变。按扫描起点暂排，尾部两个空位是推定，不证明少了哪两次发射，更不是两条实收零波。 |
| 计划 200 点，实收 203 条，随后调整整行对应 | 默认图用第 1–200 条，调整后可用第 3–202 条。无论当前图选哪一段，仍能按原顺序查到全部 203 条。 |
| 可靠逐波依据给出位置 `1,2,2,4,5` | 位置 2 有两条来源，位置 3 无命中。后到值覆盖像素不删除先到记录；按采集顺序浏览则两条都在。 |

这些例子用于[核对公共模型](DECISION_DIRECTIONS.md#frame-review)。对齐、补偿和显示由应用决定，不推定每个 Scan 有行，也不要求 SDK 实施运动控制或换行判断。

### 联合交付反例（2026-12-16）

- **异机复核**：外部工具只提供 `.uss`，无 UMS 数据库或成果目录束。接收端按现有证据分析，不伪造现场执行。在线图可选；作为正式依据时须能按范围追到实际设置，只有变更标志的图不足以证明这一点。
- **曲面单文件**：科研程序按工件表面入射点查回对应 A 扫。通常利用在线定位结果随采集文件封存，也可扫后交付独立副本。原波及定位输入已保存、部分束求交失败时仍可复核原波。帧位置索引不证明能逐束查询，见 [D-24](DECISION_DIRECTIONS.md#frame-review)。
- **另存**：连续两批 `append_frames` 已接收但未发布，下一次 Flush 回执丢失，停止后还有尾帧。原目标已发布部分可验读时，调用方要能补齐所有待确认范围，不只保留最后一次调用。SDK 提供提交与恢复证据，不提供整盘失联后的第二份数据。

<a id="ums-arch-inputs"></a>
### UMS 架构收敛补充输入（A-03～A-07、A-12）

1. **原始整数码分叉与 `SignalDescriptor`（A-03 / A-07 → D-02 / D-09）**：UMS 在 `Ingress Decode` 前分叉落盘，提交紧凑硬件原始位宽码（如 PA 8/16-bit、X1078 原码），离线需要复现物理标度并保留 ADC 饱和证据；SDK 的对应能力见 [WAV-01](DATA_SPEC.md#wav-01)。
2. **参数分层与标准核对（A-05 → D-09）**：采用“最小解码核 + ASTM DICONDE（E2339 / E2663）& NeXus 可选物理表 + `VendorExtension`”，单 Scan 内结构冻结。
3. **帧号回绕消化与同步等级（A-02 / A-04 → REC-01）**：UMS 采集适配层内部消化硬件 8/16-bit 回绕并提交单调帧序；帧元显式记录同步可靠性等级。
4. **Scan 特征结构冻结与硬件直出特征（A-01 / A-03 → RET-01，Batch 4）**：在线扫描期间冻结输出特征结构；“仅特征 + 硬件直出特征”走预留的不可变 Schema，封存后不可被离线重算覆盖。
5. **异常退场、`EndStatus` 与原地恢复（A-06 → LIF-01/02）**：外设故障进程健康时保留重试/另存/显式放弃；主干异常退场只在有界超时内尽力封存；失败则留痕，重启后只读核验。该流程不规定 SDK 的封存时延，也不授权对写失败句柄重试（见 [LIF-01/02](DATA_SPEC.md#lif-01)）。
6. **上位机内存池、GPU 供给与职责排除（A-12 → `SDK_CONTRACT.md` / BUS-01）**：UMS 采用预分配 `Batch-of-SoA` 非托管池与离线分块重算；SDK 的供数边界见 [BUF-01](DATA_SPEC.md#buf-01)。GPU 后端优先级不是此项上游事实。窗口选峰算法、自包含目录索引、崩溃 `Tombstone`、激光点云、在线分发租约池与标注/缺陷成果均明确留在 UMS 侧。

<a id="waveform-evidence"></a>
### 从一条 A 波核对可知事实

以下 PA 反例取自本地未跟踪的 `testdata/inspection.json`、`testdata/metadata.json` 和 `testdata/adtx_structure.md`，仅代表这一份导出。此次核对的是已有记录及算术关系，不是板卡处理链、原始文件重验或 USS 互读结果。下表保留无需分发样本也能复核的输入。

| 已有证据 | 可手算的结论 | 不能推出的事实 |
|---|---|---|
| 2995 帧 × 125 束，374369 条记录；源帧 476、1004、1507、2032、2509、2995 各缺零基束 124 | `374375 − 374369 = 6` 个缺槽。零基第 1 行按源帧 1004 → 513 排列，行首缺第 125 束，不应挪用下一帧的波形 | 不知道缺失原因；黑色像素、真实全零波和缺失不是同一件事 |
| 每条 1000 个 16 位字，配置 100 MHz、20 μs 窗、38 μs 延迟 | 若保存点频率为 100 MHz，`s=900` 距首点 9 μs；若 20 μs 分成 1000 个等宽窗则为 18 μs | 未证实保存点间隔、抽取与端点约定，不能二选一或擅加 38 μs |
| 观察值 0..255，配置 `envelope=true`，缺处理链和完整法则 | 能保留现有 16 位表示；不能仅凭这份记录确认正式 PA 写入所需的全部事实 | 不能认定 8 位 ADC、未处理 RF、具体包络类型或设备过载 |

首版准入见 [WAV-01](DATA_SPEC.md#wav-01)。以上文件不能直接充当合格 PA 正例；缺槽用独立、信号定义已知的夹具复现。单晶计数波和已确认跟踪的水浸波是用户核对过的边界情景，不是本次设备实测，见[波形验例](SPEC_TEST_PLAN.md#waveform-cases)。

---

## 3. 真实工作负载审计模板

后续补齐真实设备或算法负载时，按以下字段留档：

```text
场景/设备名称：
证据来源与适用版本：
输入来源与阶段（LIVE_READ / 已封存 / RECOVER_READONLY）：
典型与最大规模（K_g, S_g, 单帧字节, 帧率/带宽, 视窗尺寸）：
解释依赖（SignalDescriptor / 物理表 / UVW 与 crs_transforms）：
输出与所有权（uss_core push / GPU raw subchunks / uss_views 视图）：
全链路峰值内存预算（区分调用方缓冲、staging_budget 与托管绑定）：
对应规则 / 待定项 D-xx 与结论（已覆盖 / 需校准默认值 / 存在冲突）：
最小独立期望样例：
```

---

<a id="historical-benchmark-limits"></a>
## 4. 历史微基准与早期 HDF5 实验局限说明

> **状态：归档历史探索，不作为现行原生容器（`ADR-0024`）的性能基线、格式符合性证据或验收依据。**（归档脚本见 [archive/benchmarks/ultrasound_storage_baseline/](../archive/benchmarks/ultrasound_storage_baseline/README.md) 与 [experiments/m1/REPORT.md](../experiments/m1/REPORT.md)。）

| 历史实验局限 | 不能据此得出的结论 |
|---|---|
| 基于早期合成 RF 与 HDF5 原型，非现行两级分块原生单文件引擎 | 现行引擎压缩率、写入吞吐或 A/B/D/S 切片延迟 |
| 读取页缓存热、数据量小于 RAM，无真实设备持续流 | 百 GB 超 RAM 冷盘带宽、尾延迟或生产默认块尺寸 |
| 无 Vulkan Compute / CUDA `nvCOMP` 端到端实测 | GPU 解压吞吐与端到端收益 |

后续所需的设备事实见[待决清单](DECISION_DIRECTIONS.md)；未来验收场景见[验证计划](SPEC_TEST_PLAN.md)。
