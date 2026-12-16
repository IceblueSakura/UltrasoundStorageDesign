# 超声采集数据 Spec 0.4-draft

状态：`0.4-draft`，依据 [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md) 确立为现行唯一权威数据与存储契约（原生 Append-Only 双区单文件容器 + 两级分块 + 无锁 SWMR + 双层 API + Vulkan 优先 GPU 直通）。精确磁盘字节布局见 [WIRE_FORMAT.md](WIRE_FORMAT.md)，双层工程与 ABI 合同见 [SDK_CONTRACT.md](SDK_CONTRACT.md)，产品全景与需求基线见 [DESIGN.md](DESIGN.md)，分批实施计划见 [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)。

---

## 1. 规范状态、双层边界与核心契约

<a id="doc-01"></a>
### DOC-01：规范状态与声明边界〔确定〕

| 标记 | 含义 |
|---|---|
| 〔确定〕 | 已确认需求及当前架构下的约束性契约；“必须/不得”具有硬约束力 |
| 〔参考〕 | 推荐默认值或实现参考；可随实测校准而不改语义契约 |
| 〔待定〕 | 依赖真实设备样本或后续批次输入；实现不得将其作为已冻结常量 |

- **适用范围**：双层职责见 CORE-01；首批采集仅单晶/PA `full_wave`。其余模式、视图和可选 GPU 解压的分批依赖见[实施计划](IMPLEMENTATION_PLAN.md)。
- **原生自包含单文件**：公开的原生 Append-Only 二进制容器（`.uss`，`WIRE_FORMAT 1.0-draft`）。自描述保证不依赖 UMS 或业务数据库即可还原公共数据及其已声明含义；专属解释和额外物理换算见 [PAT-01](#pat-01)、[WAV-01](#wav-01)。
- **三轴版本解耦**：文件容器格式（含公共原语的编码）、每个 Pattern 自己的 Schema 与 SDK 库 SemVer 独立演进。冻结门禁见 [SDK_CONTRACT](SDK_CONTRACT.md#versioning)；本轮确定逻辑行为，不冻结 [Pattern 与质量的字节编码](DECISION_DIRECTIONS.md#pattern-wire)。

<a id="core-01"></a>
### CORE-01：双层架构职责与无锁并发边界〔确定〕

- **底层 `uss_core` 职责**：双区单文件容器外壳、分模式独立 Schema、双槽 4 KiB `Superblock` 原子提交、两级分块（Shard/Sub-Chunk）与 `FrameMeta` Zone Map / `CellIndex`、同步帧写入、通用切片 `push` 读（支持连续帧区间、离散帧清单按 Sub-Chunk 去重合并、声束/样本窗口裁切）、GPU 压缩直通 `read_raw_subchunks_push()`、伴生与尾部/旁路扩展存取、流式完整性核验与原地崩溃只读恢复。
- **上层 `uss_views` 职责**：在 CMake 中严格仅消费 `uss_core` 公开接口，不入侵文件格式；提供 A/B/C/D/S 五视图标准读取、多核 SIMD `SignalDecoder` 标度换算与触限判断、`crs_transforms` 刚体坐标变换，以及 3D 空间索引构建（写入尾部扩展区或旁路）与可插拔多回波代表选择。
- **零全局库锁与 SWMR 并发模型**：
  - 引擎内部**无全局互斥锁**；所有只读数据 I/O 经独立 OS 句柄无锁并发 `pread`/`ReadFile` 执行（Windows 并发读使用 `FILE_FLAG_OVERLAPPED` 或每线程独立只读句柄），绝不阻塞 `.NET` GC Finalizer 或多视图并行渲染。
  - **写者间互斥、读写零冲突**：同一文件同一时刻仅允许一个写者（采集 Writer 或封存后的尾部扩展追加 Writer），由进程内 OS 文件唯一 ID 注册表 + 跨进程 OS 排他哨兵字节锁强制互斥；读者不阻塞写者，写者不阻塞读者。
  - **显式打开意图守卫**：普通只读 `open` 默认仅接受已封存文件；`USS_OPEN_LIVE_READ` 允许同/跨进程对正在采集的文件执行无锁快照隔离读取，经 `refresh()` 原子推进至最新提交点；`USS_OPEN_RECOVER_READONLY` 允许对崩溃未封存文件原地零拷贝读取最后有效提交点。同一句柄对象不得跨线程并发调用。

<a id="api-01"></a>
### API-01：双层纯 C11 ABI 稳定边界〔确定〕

原生库以两份纯 C11 头文件（`uss_core.h`、`uss_views.h`）作为唯一 ABI 稳定边界：不透明句柄、64 位偏移/长度、`(void* ptr, uint64_t byte_len)` 显式缓冲、`struct_size` 可扩展参数、未识别 `flags` 报错、错误码与写入提交状态（`COMMITTED / NOT_COMMITTED / UNKNOWN`）分离、零 C++ 类型或异常泄漏（[ADR-0010](decisions/0010-public-api-stability.md)、[ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md)）。高频元数据读出走扁平栈结构体，含嵌套变长数组的完整定义与物理表以只读 UTF-8 JSON 字节导出。

<a id="bus-01"></a>
### BUS-01：超声专用产品边界与明确排除〔确定〕

- **跨系统文件交付（[ADR-0030](decisions/0030-public-sdk-and-reference-viewer.md)）**：简化扫描工具与 UMS 都可写受支持的采集数据，主系统、科研程序和官方轻量工具均可用公开 SDK 读取。读写契约与调用方的 Run、工件、Workflow 或业务数据库解耦（工件与 Run 为可选元数据）。
- **明确排除**：窗口选峰与前沿提取算法（原 `MEAS-01` 已移出 SDK，交由上层业务或 GPU 计算层实现）、离线 C 扫重算引擎、包络/滤波/成像引擎、UI/渲染、Workflow/合格判据、设备驱动与采集背压、执行期进程内分发与上位机内存池（`Batch-of-SoA`）、扫描复现、激光点云、标注与缺陷成果、额外导出（图片/CSV/打包）。

<a id="pat-01"></a>
### PAT-01：领域 Pattern、公共原语与物理布局〔确定〕

以一条 A 波为例，文件必须能分别回答以下问题（[ADR-0031](decisions/0031-patterns-and-common-primitives.md)）：

1. **领域解释**：Scan 显式声明 Pattern 身份和独立 Schema 版本。Pattern 定义领域对象、维度、约束及其到公共原语的映射。例如单晶接收通道和 PA 合成束都能指向波形流，但只有匹配的解释器可以确认其专属含义。不得按形状、注册顺序或相似字段猜模式。
2. **公共访问**：即使没有该解释器，受支持的全波原语也必须自带记录和流身份、组内映射、样本描述、留存与质量、已声明的位置及关联列。按逻辑索引可读样本及其上下文，可取原始定义和设备报告；不要求理解阵元法则或私有字典才能解码。**影响公共访问的事实不能只存在于 Pattern 私有字段中**。每项事实只有一个权威定义，专属对象引用它，不复制一套解释。
3. **物理存储**：引擎将逻辑范围映射到分块、校验、压缩和索引。Pattern 不定义私有波形编码或另行接管 I/O。相同采集输入使用不同物理策略时，逻辑身份、数值、状态、位置和来源关系均不变；物理偏移、压缩字节和文件指纹不要求相等。这不是重写已封存原始区的许可。

首批写入支持内置单晶和 PA 的 `full_wave`。**能读未知 Pattern 的公共数据，不等于首版承诺创建第三方 Pattern**。不预设动态插件 ABI，也不把所有未来保留模式强制套成有波形的模型。

<a id="ret-01"></a>
### RET-01：保留模式、结束状态与部分成果〔确定〕

- **保留范围**：`full_wave` 指保留采集时选定采样范围内的完整 A 扫，缺失按 [STA-01](#sta-01) 明示。RF、整流、包络等表示及实际硬件处理另按 [WAV-01](#wav-01) 声明；全波不保证能还原处理前信号。按[样本窗口读取](#access-01)不改变保留范围，不提供逐条按门保存片段的模式（[ADR-0034](decisions/0034-whole-waveform-retention.md)）。
- **分期与来源**：Batch 1 采用 `full_wave`，可另有伴生、尾部或旁路快照。Batch 4 的 `FeatureOnly` 只留特征，`wave_and_feature` 为流式硬件特征与选择性保留的**整条**波形，须区分主动不留与采集缺失。硬件直出特征是不可覆盖的采集记录，不等同于软件计算后仅交付特征。FMC 是采集 Pattern，见 [FMC-01](#fmc-01)。
- **状态分离与部分成果**：`full_wave` 下按 [STA-01](#sta-01) 区分整波留存与缺失，按 [QUAL-01](#qual-01) 记录质量。区分存储状态（活动、已完成、已取消）与业务结束原因：外设故障而存储健康时可正常闭合非空 Scan 并记录故障原因，不等于文件写失败。`Scan` 显式记录结束状态（`NORMAL_COMPLETE / USER_EARLY_STOP / FAULT_ABORTED / CANCELLED_EMPTY`），配合文件内已声明未采集的空 `Region` 如实表达缺口。正常封存须满足非空约束（[LIF-01](#lif-01)）。

<a id="rel-01"></a>
### REL-01：区域、逻辑拼接组、复检与自包含超声解释〔确定〕

- **轻量 M:N `Region`、`ScanGroup` 与多目标复检**：
  - `Region` 为文件内轻量独立实体（`region_id`、`name`、可选包围盒/参考系与扩展），与 `Scan` 构成 **M:N 引用**（每个 Scan 可关联 0..N 个 Region，未采集区域也可独立留空）。
  - `ScanGroup` 在容器层显式声明多个 `Scan` 构成逻辑拼接整体（含公共 `crs_ref` 与成员角色），底层各 Scan 原始波形保持独立不隐式融合。
  - `reinspection_targets[]` 支持指向多个原 Scan 及其具体复检区域（拒悬空引用及引用 `CANCELLED_EMPTY` Scan），并预留可选跨文件 `target_file_uuid` 与容器级 `continuation_of_file_uuid` 元数据轻引线（多文件联合查询引擎归 `D-19`）。
- **自包含分模式 Schema 与工业标准对齐**：实行“**最小解码必填核 + ASTM E2339/E2663 & NeXus 可选物理表（水浸/喷水、多探头楔块、2D-TCG、TOFD PCS、增益三分解）+ Open NDE `(U, V, W)` 工件坐标系与 `dimensions[]` 轴约定 + 容器级 `crs_transforms` 刚体链 + 参数化曲面几何（平面/柱/球/锥/环面/带哈希外部引用，禁点云网格）+ `VendorExtension`**”。

<a id="snap-01"></a>
### SNAP-01：双区伴生快照、尾部扩展版本链与同构旁路〔确定〕

- **统一快照模型**：采集期伴生快照（写于原始采集区 `FileOpen` 态，支持按 Scan 多次不可变追加）与离线派生快照共用同一模型——支持规则 2D 栅格或稀疏点表、绑定 `1..N` 个已完成源 `Scan`（拒引用 `CANCELLED_EMPTY`）、支持共享或按层独立 `status`/`source`、记录实际采用参数（含分段参数记录）。
- **来源不可篡改与 `NOT_DETECTED` 追溯**：已保存快照追溯实际来源，多回波策略变化不得反向篡改历史来源；在线设置曾变更且无分段历史时不得用最后一组冒充全图。**`PointStatus == NOT_DETECTED`（波形有效但未过闸门阈值）允许且鼓励携带 `source_flags bit 0 = 1`**，确保复核点击底波缺失或无缺陷区可直接追回原始 A 波。
- **尾部纯追加版本链与只读介质旁路兜底（[ADR-0023](decisions/0023-explicit-snapshot-handoff.md)、[ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md)）**：
  - 封存后，离线 C 扫快照与 3D 空间索引以唯一 ID 和单调版本纯追加到同一主文件的 Overlay Tail，不改原始区或旧 Reader 视图。`lock_archive()` 禁止后续追加。`compact` 另存同身份锁档交付副本，保留采集区字节、seal 与所选条目身份；已有旁路仍可配对。
  - 当原始文件位于只读归档盘/NAS 或异地增量交付指定版本时，同一套扩展二进制记录可写为**同构独立旁路容器（`file_role = OverlaySidecar`）**，头部强绑定 `source_file_uuid`（及可选 `acquisition_seal_xxh3`）。跨系统复核时调用方显式指定主文件与旁路文件（或单文件内明确快照 ID/版本），来源 UUID 不匹配则拒绝配对。**配对不等于选版**：尾部与一份旁路都可能含多版，复核还须指定该容器中的不可变条目（如 `entry_uuid`）；不可按挂载顺序、本地指针或最新时间代选。

<a id="access-01"></a>
### ACCESS-01：双层寻址、A/B/C/D/S 视图与 3D 空间扩展〔确定〕

- **底层 `uss_core` 原生寻址**：按 `(Scan, 连续帧区间 | 离散帧清单, 流组, 可选声束区间, 可选样本窗口)` 交付切片，内部按两级 Shard/Sub-Chunk 去重并发读盘并裁切；提供 `FrameMeta` Zone Map（Min/Max 粗剪枝）与 `complete_scan()` 写出的分块校验排序 `CellIndex`（二分定位后返回全部匹配帧）；提供 GPU 压缩直通 `read_raw_subchunks_push()` 与块物理范围查询。区域批读与整 Scan 遍历可组合这些原语；按 Scan、空间、通道/束（或收发组合）、样本窗口取得的子集保留来源帧、束、原始样本起点、有效性及解释所需元数据。
- **上层 `uss_views` 领域访问（Batch 2）**：
  - **A / S / B / D / C 五视图**：`ReadAScan`（支持从 C 扫像素直追来源 A 波，不以同格其他波形替代）、`ReadSScan`、`ReadBScan`、`ReadDScan`、`ReadCScanSnapshot`；多 Scan 拼接 C 扫选点联动 B/D 切面默认限于来源 Scan，不自动跨接缝拼补；各视图可异步独立刷新。
  - **3D 空间索引与多回波代表选择**：基于原始 3D 坐标与 `crs_transforms` 构建 3D 空间索引并纯追加至 Overlay Tail（或旁路文件），按 `(x, y, z)` 可查全部命中及其来源。先限定指定扫描、通道/束和声路的同类观测，再按 [QUAL-01](#qual-01) 判断默认候选资格，最后才选择代表。无法确认同类关系时不猜；无合格候选不兜底。相同数据、策略和条件须得一致结果。内置策略及配置作用域归 D-17，不影响快照实际来源。

---

## 2. 逻辑模型与双区单文件组织

<a id="logical-model"></a>
### 2.1 对外中立容器与分模式模型

```text
SingleFile (.uss，file_role = Acquisition；不变 file_uuid)
├─ [0 .. 8 KiB)     双槽 4 KiB Superblock[0/1]（原子提交、状态、原始区锁定位、扩展链头）
├─ [8 KiB .. AcqEnd) 原始采集不可变区（封存后永久只读，携带独立 acquisition_seal_xxh3）
│   ├─ ContainerMeta（可选 workpiece / run / continuation_of_file_uuid / crs_transforms）
│   ├─ Regions（文件内轻量 M:N 独立实体，可留空）与 ScanGroups（可选逻辑拼接组）
│   ├─ Scans[0..S-1]（正常封存需 >=1 个 COMPLETED Scan；允许 cancel_empty_scan）
│   │   ├─ 公共原语定义 + Pattern 身份、版本与专属定义（首批 SingleProbe / PhasedArray）
│   │   ├─ EndStatus：NORMAL_COMPLETE / USER_EARLY_STOP / FAULT_ABORTED / CANCELLED_EMPTY
│   │   ├─ 固定定义（不可变）：最小解码核 + E2339/E2663 可选物理表 + Open NDE UVW + 曲面几何
│   │   ├─ 波形两级 Shards（4 KiB 对齐）：内含 16B 对齐 Sub-Chunks（束主序 [K_tile, F_sub, S]）
│   │   │   + uint32 对齐 LSB-first ValidBitset + std430 定长尾索引（含全空块哨兵）
│   │   ├─ 关联质量及设备原报告（逻辑关系；编码待定）
│   │   ├─ 帧元 FrameMeta Zones（独立大块 + Zone Map Min/Max 统计；0 字段时省略）
│   │   └─ 排序索引 CellIndex（启用 CellCoord 时于 complete_scan 写出，逐块 XXH3）
│   └─ 采集期伴生 C 扫快照（FileOpen 态按 Scan 多次追加）
└─ [AcqEnd .. committed_file_size)   可选尾部扩展追加区（Append-Only Overlay，受 ARCHIVE_LOCKED 门控）
    ├─ 离线派生 C 扫快照版本链（与伴生快照逐字节同构）
    ├─ 3D 空间索引扩展对象（Batch 2，供 uss_views 空间查询）
    └─ 未来可选扩展（如 OpenVDS 风格 LOD 预览金字塔）

OverlaySidecar (.uss.ext，file_role = OverlaySidecar；强绑定 source_file_uuid)
└─ 独立文件承载与上述 Overlay Tail 100% 同构的扩展记录链（服务只读归档盘与异地增量交付）
```

### 2.2 全波的逻辑身份与物理术语

| 符号/术语 | 含义 |
|---|---|
| `Scan` | 一次扫描主体；持有固定模式定义、局部 Frame 轴、`EndStatus` 与独立块索引 |
| `EventDefinition` / `e` | 固定方案中的发射事件槽位；跨帧复用 |
| `WaveformStream` / `k` | Scan 内唯一、跨帧稳定的逻辑流。首批 Pattern 将其映射到固定事件和接收输出；公共层不靠事件名定位 |
| `StreamGroup` / `g` | 同构**逻辑**流组：组内 dtype `τ_g`、样本数 `S_g`、样本表示与采样间隔固定；单流可独占 `K_g = 1`。固定流表使 `(g, q)` 与 `k` 一一对应，`q` 是组内局部下标，不是块内下标 |
| `Shard` / `Sub-Chunk` | 两级物理块：4 KiB 对齐外层 Shard（2–8 MiB，支持 `flush()` 变长）与 16B 对齐内层 Sub-Chunk（束主序 `[K_tile, F_sub, S]`） |
| `FrameMeta` Zone | 帧级定长元数据独立大块（默认 4096 帧），索引条目内置 Zone Map Min/Max 统计 |
| `Frame` / `n` / `N` | 结构闭合的组合记录及零起点 `u64` 索引；`N` 为最新有效 `Superblock`/索引确立的权威可见帧数 |

一条波的文件内逻辑地址是 `(Scan, n, k)`，等价于 `(Scan, n, g, q)`；样本窗口另带原始起点和长度。切片、快照来源及空间索引均使用逻辑地址。改变 `K_tile`、跨帧拼块或落盘顺序不得改变流表。首版不必为此引入额外的逐波映射表。

---

## 3. 实体身份、波形、位置与采集定义契约

<a id="scan-01"></a>
### SCAN-01：中立容器、多 Scan 独立与禁续扫〔确定〕

文件枚举独立的 `Region`、`ScanGroup` 与 `Scan` 集合；每个 `Scan` 独立持有模式定义、`EndStatus`、局部 Frame 轴与块索引，不隐式跨 Scan 复用定义。另起采集段、停机重扫、复检、换探头、重标定或固定采集定义变更须创建新 Scan；段内暂停留在同一 Scan 内。物理分块、压缩和 Flush 边界不划分 Scan。同一采集 Writer 会话内按序结束当前 Scan 后再建下一 Scan（禁交错写多活动 Scan）。**原始采集区封存后严禁重开追加原始波形或新 Scan**（`D-15` 已关闭）；跨文件续扫与复检经 `continuation_of_file_uuid` / `reinspection_targets[].target_file_uuid` 留痕。

<a id="scan-02"></a>
### SCAN-02：轻量 `Region`、`ScanGroup` 与引用约束〔确定〕

`Region` 为文件内轻量元数据实体（不内置 CAD/树形环检测），与 `Scan` 为 M:N 引用（空 `Region` 合法）。`scan_id`、`region_id`、`group_id`、`snapshot_id` 须非空且在各自文件作用域内唯一（`scan_id` 含已取消的空 Scan）。**`ScanGroup.members`、文件内 `reinspection_targets[]` 与 `snapshots.source_scans` 一律拒绝悬空引用及引用 `CANCELLED_EMPTY` 的 Scan**。

<a id="rec-01"></a>
### REC-01：共同记录身份〔确定〕

原始波形路径下 Scan 内所有流共用 Frame 轴。采集层归组提交完整 Frame 或批次。**完整指记录结构闭合，不要求每束都收到**：所有应有槽位均显式声明整波或缺失，按定义提交关联数据。少一束时保留该槽位，不把后续波形前移。SDK 不做时间配准、帧号回绕展开或晚到补写。

同一 Frame 不证明各事件同时激发；位置相同不合并 Frame，帧序相邻也不证明空间相邻。计划点号、控制器脉冲总数和图像列号都不能代替记录身份。图上空位不足以证明某个已知槽位缺波，未入图的实收记录仍按身份可读。见[行扫反例](SCENARIO_AUDIT.md#line-evidence)与 [D-24](DECISION_DIRECTIONS.md#frame-review)。

<a id="rec-02"></a>
### REC-02：64 位计数与边界〔确定〕

帧索引 `n` 与总帧数 `N` 均为 `u64`（`0 <= n < N`），所有字节偏移、切片与容量运算必须防 32/64 位整数溢出。物理文件长度可大于 `committed_file_size`（未提交尾部），读者严格以有效 `Superblock` 确立的 `N` 和 `committed_file_size` 为界，绝不暴露未提交尾部。

<a id="id-01"></a>
### ID-01：解释身份与单一真理源〔确定〕

容器头携带 `file_role`、`format_major.format_minor`、不变 `file_uuid`（旁路绑定 `source_file_uuid`）、`required_features`、`optional_features` 与 `acquisition_seal_xxh3`。Scan 的解释身份是 **Pattern 标识及该 Pattern 的 `schema_major.schema_minor`**。不在 JSON 中重复编码已由二进制头唯一确立的事实。

未知 `format_major` 或未知容器必要能力仍拒绝打开。缺少某个 Pattern 或其对应版本仅限制依赖它的解释与校验，不能据此拒开整文件、隐藏该 Scan 或影响其他 Scan。无法解码必需的公共表示时报不支持；公共定义缺项、映射自相矛盾或校验失败报错。已支持的 Pattern 违反自身约束也须报错，不得退回“未知”绕过验证。

<a id="id-02"></a>
### ID-02：必要能力与可选扩展〔确定〕

`required_features` 任何未识别置位必须拒绝打开；同 `format_major` 下高 `format_minor` 若无未知 `required_features` 位，则可安全跳过未知 `optional_features`、未知可选 JSON 键及未知可选尾部扩展类型。

<a id="meta-01"></a>
### META-01：元数据分层〔确定〕

采用“最小解码必填核 + ASTM E2339/E2663 & NeXus 可选物理表（JSON Schema，v0.x 宽容演进、`1.0` 冻结）+ Open NDE `(U,V,W)` 与 `dimensions[]` + 带 `(vendor_id, schema_uri, schema_version)` 的 `VendorExtension`”。严禁将影响解码或采样轴解释的字段藏入无约定扩展字典。

<a id="wav-01"></a>
### WAV-01：全波准入与可解释的时间轴〔确定〕

每个逻辑流组 `g` 的样本形状为 `[N, K_g, S_g]`。首版支持 `dtype ∈ {i8, u8, i16, u16, i32, u32, f32}`，拒绝 `f64` 与复数。写入方须在建 Scan 时提供可确定解释的公共定义和相应 Pattern 的必要映射。**仅能搬运字节不满足首版全波准入**，不论来自 UMS、外部工具还是历史导入（[ADR-0032](decisions/0032-waveform-admission.md)）。

| 必须能回答 | 最小事实 | 不能据此推出 |
|---|---|---|
| 保存了什么？ | 样本数、标量类型、整数有效位及符号解释、实际信号表示（如 RF、整流、包络） | 不能从取值范围反推 ADC 位数、信号处理或设备饱和 |
| 数值如何解释？ | 确定的标度规则和单位。仅有可信计数时允许 `raw_counts` | 计数不等于伏特或 `%FSH`；缺标定不妨碍按计数复核 |
| 样本对应何时？ | 保存点或时间窗的步长、首点或首窗起点、明确的时间参考和适用的硬件处理方式 | ADC 频率不一定是保存点频率；不能用猜测的抽取率、零点或声速补齐 |

对均匀点采样，原始下标 `s` 的相对时间为 `d + s × sample_interval_ns`，`d` 取流级起点覆盖值，否则取组起点。裁切不重置时间零点。`min_max` 用 `⌊s/2⌋` 定位时间窗，不能把窗内两个极值当成先后两个采样时刻。位提取、幅度公式和时间窗字段见 [Wire §5.2](WIRE_FORMAT.md#signal-descriptor)。

至少一个声明参考下的时间轴须成立。设备已确认跟踪界面时，`surface_interface` 的相对时间不依赖能否取得触发到界面的声时。缺该帧的 `interface_tof_ns` 不等于声时为零或波形缺失，只限制依赖它的换算。若连界面参考自身都不能确认，不得冒用该参考写入。额外幅度标定、工件坐标、材料声速不是全波共同门槛；缺少必要依据的换算必须明确不可用。

<a id="wav-02"></a>
### WAV-02：严格接收与按位无损〔确定〕

`valid=1` 必须提交完整的 `S_g` 个 `τ_g` 样本。首版不支持残波。采集方负责保证整条实收，不得将内部缺段补成实测零值；SDK 无法从等长缓冲识别这种替换。对能观察到的短缓冲、缺段或长度/类型不匹配，SDK 整批前置拒绝，不隐式补零、截断、重采样、转换类型或代改为缺失。只有调用方显式标为 `valid=0` 才按缺失处理；该槽仍须满足批次缓冲布局，内容忽略（严格模式下遇非零整批拒绝），磁盘与回读逻辑呈零填充。

无损对象是实际提交的完整样本字，包括未参与幅度换算的硬件标志位。整数原生无损，`f32` 按 IEEE-754 逐位保真（不改写 `-0.0` 或 `NaN` payload）。物理换算不覆盖原码；硬件已经执行的包络、抽取等处理不因存储无损而可逆。

<a id="sta-01"></a>
### STA-01：`uint32` 对齐 LSB-first 有效性位图只表示整波是否留存〔确定〕

`full_wave` 下每个槽位 `(Scan, n, k)` 占 1 bit。`valid=1` 表示整条已留存，包括真实全零、告警及明确不可用的完整波；`valid=0` 仅表示显式缺失。本文及 Wire 的“有效位”均指这一存储事实，不表示质量、位置有效性或检测结论。损坏或 I/O 错误不降级为缺失。

写入须显式提交完整位图。存储与 C11 ABI 统一采用 `uint32`（4 字节）对齐的 LSB-first packed bitset（每帧每组 `ceil(K_g / 32) * 4` 字节，高尾部位 `>= K_g` 强制清零并校验）。

<a id="qual-01"></a>
### QUAL-01：设备原报告、公共质量结论与默认代表资格〔确定语义〕

逐条留存波能取得下列公共结论。名称为逻辑标签，不指定磁盘枚举值。下表假设位置和同类观测等其他条件已满足（[ADR-0033](decisions/0033-waveform-presence-and-quality.md)）。

| 留存位 | 质量结论 | 按身份读取 | 默认按位置选代表 |
|---|---|---|---|
| 0 | 不适用 | 缺失，样本槽零填充 | 排除 |
| 1 | 未报告 `NOT_REPORTED` | 原码及未报告状态 | 可入选，不声称正常 |
| 1 | 明确正常 `NORMAL` | 原码及正常状态 | 可入选 |
| 1 | 告警 `WARNING` | 原码及告警 | 可入选，须随结果提示 |
| 1 | 明确不可用 `UNUSABLE` | 保留原码供复核 | 排除；不得以此兜底 |

- 采集方按设备约定声明质量；同帧不同流可不同。原状态字或原因及其实际作用范围（如帧、事件或具体流）须保留，不能只留归一化结论。共享报告不要求逐束重复存储。即使报告针对某个事件，公共层也须能从逻辑波形地址找到适用的报告，不得要求先解读聚焦法则。Pattern 负责解释专属含义，不要求跨厂商统一原因字典。未提供公共结论不等于明确正常。
- **数值触限不是设备饱和报告**。对留存波中可比较的样本，以标度前的 `raw_aligned` 或原 `f32` 值 `x` 比较已声明的下限 `x ≤ min`、上限 `x ≥ max`。两侧独立，未声明的一侧不可判断，不以码域端点代填。缺失槽的填充值及 `NaN` 不参与判断。触限不改写质量、设备原报告或留存位，位置异常也不清除留存位。
- 显式查回和历史来源追溯不经过代表筛选；`PointStatus` 不能代替采集质量。设备报告过载、耦合告警和检测不合格并非同一事实。
- 质量、原报告及绑定与对应记录在同一提交中可见，受完整性校验和恢复约束。声明存在的质量数据丢失或损坏须报错，不能当成“未报告”。具体承载见[待决清单](DECISION_DIRECTIONS.md#pattern-wire)。

<a id="pos-01"></a>
### POS-01：位置绑定与缺失保全〔确定〕

支持无空间位置扫描（`NONE`）。启用位置时，**波形有效但位置失效须保全有效波形**，经显式 `pos_valid = 0` 标记并零填充位置槽位（禁用 `NaN` 猜无效）。`ENCODER_I64` 配备 `pos_axis_valid_mask`：`pos_valid == 0` 时全置零；`pos_valid == 1` 时高尾部位 `>= n_axes` 必须为 0 且至少 1 轴有效，无效轴对应计数零填充。位置按 Frame 索引绑定，历史位置不可被后处理静默覆盖。

<a id="pos-02"></a>
### POS-02：`FrameMeta` 确定性打包、Zone Map 与分块 `CellIndex`〔确定〕

- **5 种内置位置模式**：`ENCODER_I64` / `CARTESIAN_2D_F64` / `CARTESIAN_3D_F64` / `POSE_6D_EULER_F64`（强制声明 `euler_order`、`intrinsic`/`extrinsic`、`transform_direction`、`angle_unit`）/ `POSE_6D_QUAT_F64`（强制声明 `transform_direction`），取消 `CUSTOM_STRUCT`。
- **确定性打包与 0 字段省略**：帧元字段按标量元素对齐（`8→4→2→1`）分桶、桶内先按固定内置顺序再按 `aux_columns[]` 下标排列、尾部零填充至 8B 倍数；`interface_tof_ns` 收归标准 `aux_columns`（天然支持 `f32`/`f64` 与 `nullable: true`）。当无任何帧元字段启用时，**合法省略 `FrameMeta` Zone**。
- **Zone Map 与分块 `CellIndex`**：每个 `FrameMeta` Zone（默认 4096 帧）在索引条目内置 Min/Max 统计（时间、物理 3D 包围盒、`CellCoord` 范围、有效计数）；启用 `CellCoord` 时在 `complete_scan()` 写出按 `(c0, c1, c2, frame_idx)` 排序的分块 `CellIndex`（每块 16384 条独立 `stored_xxh3` 校验，支撑百 GB $O(\log N)$ 带校验点查）。

<a id="pa-01"></a>
### PA-01：PA 唯一帧位置与规范化聚焦法则〔确定〕

PA 同帧全部 `N_b` 条声束共用唯一帧位置 `P_n`；声束定位由 `P_n + crs_transforms + 探头/楔块几何 + 聚焦法则` 确定（对齐 Open NDE `(U,V,W)` 入射点偏置）。`focal_laws[]` 显式规定 `tx_elements[]`/`rx_elements[]` 为 **0-based**（`0 <= elem < element_count`）、分离 `tx_probe_id`/`rx_probe_id` 支持 DMA/DLA 双阵、明确延迟正值表示晚激发/晚采样、明确 `wedge_delay_one_way_ns` 为单程楔块声时且不从 `start_delay_ns` 隐式重复扣除；流组与流级仅保留单一信号层级真理源（消除 `data_level` vs `rx_output_kind` 冲突）。多独立运动探头模型归 `D-13`。

<a id="par-01"></a>
### PAR-01：固定采集定义作用域〔确定〕

Scan 共享定义、事件定义、流组定义与流表在所属 Scan 内固定只存一次；预定程序周期循环不产生逐帧配置历史；真实变化须建新 Scan。流级 `gain_override_mode == "delta"` 须明确相对基线（无基线物理表时禁止使用 `"delta"`）。

<a id="fmc-01"></a><a id="fmc-02"></a>
### FMC-01 / FMC-02：固定 Tx/Rx 矩阵语义〔确定语义，Batch 4 落地〕

Tx×Rx 矩阵属 FMC Pattern 的流组解释：有序发射集合 `I`、接收集合 `J` 与显式唯一映射 $\pi$ 定义全矩阵覆盖，禁互易对复用或目录顺序推断；单矩阵首版限于单流组（部分/跨组矩阵归 `D-14`）。同构时 `uss_views` 可交付 `[B, Tx, Rx, S]` 视图。

---

## 4. 物理容器、写入保护、生命周期与 GPU 直通契约

<a id="map-01"></a>
### MAP-01：两级分块、束主序与对齐契约〔确定〕

- **外层 Shard**：文件起始偏移与总长度均按 **4 KiB（4096B）对齐**，目标未压缩 2–8 MiB；写入一次，永不改写；`flush()` 时将未满零头直接封成变长小 Shard 顺序追加。
- **内层 Sub-Chunk**：`S` 维不切；流维自适应 `K_tile`（`K_g <= 16` 默认不切，`K_g > 16` 默认 `16` 或 `32`，可配置覆写）；子块目标未压缩大小按编码适配（`shuffle+lz4` 默认 **`32–64 KiB`** 匹配 Vulkan Shared Memory；`shuffle+zstd` 默认 **`128–512 KiB`**），同 Shard 内大小均匀；块内样本采用**束主序 `[K_tile, F_sub, S]`**；物理偏移 **16B 对齐**。仅当全部槽位显式缺失时才以哨兵省略样本载荷；仍须读取并校验位图和尾表。
- **独立 `FrameMeta` Zone**：与波形 Shard 解耦，默认 4096 帧写一 Zone（`flush()` 时零头封变长小 Zone）。

<a id="map-02"></a>
### MAP-02：双槽 `Superblock` 原子提交与零外部 `.wal`〔确定〕

文件头 `[0 .. 8 KiB)` 为双槽 4 KiB 对齐 `Superblock[0/1]`（LMDB 交替提交）：
1. 采集提交先顺序追加新对象、变化的目录页与定长根；每个根独立描述完整的已提交视图，未变页跨提交共享。封存写 Manifest；封存后的扩展另走 Overlay 链，不动采集根。在低频里程碑执行 `fsync`/`FlushFileBuffers`；
2. 最后原子覆写非活动槽 `Superblock[slot]`（`slot = (commit_seq - 1) % 2`，含 `XXH3-64`），完成逻辑发布；同步 Flush 与低频里程碑须再次同步槽后才可报告同步成功。逻辑原子性依赖旧槽保留及新槽校验，不假设 OS 的 4 KiB 写不可撕裂。
3. **无外部提交日志依赖**：主文件时刻 100% 自包含，崩溃后未提交尾部自动位于 `committed_file_size` 之外被直接忽略。

<a id="wrt-01"></a><a id="wrt-02"></a><a id="wrt-03"></a>
### WRT-01 / WRT-02 / WRT-03：前置校验、写失败态与同步分层〔确定〕

- **前置整批校验（`WRT-01`）**：批次输入在写盘或推进提交前整批校验，任一不合格整体拒绝，返回 `NOT_COMMITTED`。发生任何 I/O 错误即进入 `WriteFailed` 态，**严禁原位重试、继续追加或补写未 Flush 内存尾部**。
- **提交唯一权威（`WRT-02`）**：由最高有效槽固定提交末尾、采集目录根与扩展链头；一次读取不跨根拼接，已提交物理块永不修改。
- **崩溃与同步分层（`WRT-03`，[ADR-0008](decisions/0008-process-crash-scope.md)）**：普通 `append` 不承诺落盘；高频 `flush()` 将零头封成变长小 Shard 并更新 `Superblock` 至 OS 页缓存（覆盖任意时刻进程崩溃，可选 `USS_FLUSH_SYNC` 强制落盘）；**低频 `complete_scan()`、`cancel_empty_scan()`、伴生快照、`seal()`、尾部扩展提交及旁路提交强制 `fsync`/`FlushFileBuffers`**（含 POSIX 创建/重命名父目录同步）。

<a id="io-01"></a>
### IO-01：调用级强原子性〔确定〕

默认路径不交付部分结果；显式无回滚模式即使部分填充也必须报错：
- 前置拒绝或确认未发布时返回 `NOT_COMMITTED`；若发布槽写入或其后同步报错且不能判明提交结果，返回错误与 `UNKNOWN`，不得盲重试。已知提交为 `COMMITTED`，托管封装失败不改变它。`append_frames` 成功接收但不发布槽，返回 `OK + NOT_COMMITTED`；调用方不得因此重送帧。该状态描述本次调用的发布结果，不是“数据未被接收”。
- 默认 `push` 须在交付任何目标字节前完成所有可能失败的读取、校验、解码和长度核对；失败时包括样本、位图、质量、原报告及帧元在内的所有数据目标均逐字节不变。无法在 `staging_budget` 内保证时默认拒绝（`USS_ERR_EXCEEDS_STAGING_BUDGET`）。仅显式流式模式可无回滚；如何计入预算及判定交付点见 [SDK 读取预算](SDK_CONTRACT.md#read-delivery)。

<a id="lif-01"></a><a id="lif-02"></a>
### LIF-01 / LIF-02：双区生命周期与零子进程原地恢复〔确定〕

- **采集区封存与 `cancel_empty_scan`（`LIF-01`）**：`complete_scan` 要求 `N >= 1`；`N == 0` 活动 Scan 通过 `cancel_empty_scan()` 安全废弃回退 `FileOpen`；正常 `seal()` 要求 `n_scans_completed >= 1` 且无活动 Scan（允许保留空 `Region`）。`seal()` 写出 `AcquisitionManifest`、计算并永久锁定 `acquisition_end_offset` 与 `acquisition_seal_xxh3`。
- **失败封存与退路**：`seal_with_failure()` 仅处理已提交前缀，要求至少一个已完成 Scan 或已有已提交帧；不补内存尾，不将活动 Scan 改为已完成。现行 Wire 草案的 `SEALED_WITH_FAILURE` 必须有有效 Manifest，并按同步提交协议发布；仅能写头槽不够，不保证固定时限。不能安全封存时关闭并保留原件，由只读入口按实际有效槽裁决。活动 Scan 无 `CellIndex` 时返回 `USS_ERR_INDEX_NOT_BUILT`。按 [ADR-0025](decisions/0025-failed-seal-validation-scope.md)，失败封存须核对已提交前缀的元数据与索引可达，但不要求重读全部波形；普通 Reader 按块校验，整文件深验另走 [VAL-01](#val-01)。
- **尾部扩展追加与 `ARCHIVE_LOCKED`**：已封存文件（`archive_locked == 0`）允许获取写者排他锁后在已提交尾端纯追加 `OverlayEntry`（3D 索引 / 离线快照）并原子推进 `Superblock.overlay_head_offset`；调用 `lock_archive()` 置 `archive_locked = 1` 后彻底禁止任何写入。
- **原地只读恢复（`LIF-02`）**：`USS_OPEN_RECOVER_READONLY` 不修改或复制源文件，按固定提交逐 Scan 分报发布水位和共同验通前缀；未知不写成 0，坏块不降格为 `valid=0`。一次诊断不改变任何 Scan 的提交状态。写者重新取得排他锁不等于可截尾，只有满足 [Wire 重开协议](WIRE_FORMAT.md#reopen-recovery) 才能原位修复或扩展。

<a id="read-01"></a><a id="read-02"></a><a id="read-03"></a><a id="buf-01"></a><a id="cap-01"></a>
### READ-01 / READ-02 / READ-03 / BUF-01 / CAP-01：读取、切片、暂存与规模〔确定〕

- **独立访问与防越界（`READ-01/02`）**：显式指定 `Scan`（禁默认第一个或最新 Scan，不跨 Scan 隐式拼接）；支持连续帧区间 `(start_frame, count)` 与离散帧清单 `frame_indices[count]`（保序保重复，内部按 Sub-Chunk 去重并发读盘），支持可选声束区间 `(k_start, k_count)` 与样本窗口 `(s_start, s_count)`（均为起点加数量） 裁切；空选择、越界或目标缓冲容量不足整体拒绝。
- **双路径 `push`（`READ-03` / `BUF-01`）**：调用方提供可写缓冲与 64 位长度（适配 >2 GiB 非托管缓冲及 Vulkan/CUDA 映射内存，无 `poll` 借用）。CPU `uss_core_read_frames_push()` 交付每组稠密切片；`uss_core_read_raw_subchunks_push()` 交付[压缩批次](SDK_CONTRACT.md#raw-batch)。两者均按请求行关联留存位、所请求的帧元、质量及设备原报告，见 [SDK 写入与查回](SDK_CONTRACT.md#waveform-io)。
- **超 RAM 与 `O(1)` 打开（`CAP-01`）**：支持 >100 GB 单文件。`open` 与 `LIVE_READ` 的 `refresh()` 只校验槽、定长根及至多一张顶层页；格式读取字节上界见 [Wire §8.1](WIRE_FORMAT.md#acquisition-directory)，与 Scan 数、块数、漏过的提交数无关。首次定位、枚举和恢复时的逐 Scan 前缀验证另计，不在打开时预做。读取暂存受 `staging_budget`（默认 64–128 MiB）控制。

<a id="cmp-01"></a><a id="cmp-02"></a>
### CMP-01 / CMP-02：无损压缩链与 Vulkan 优先 GPU 加速〔确定〕

- **内置无损编码链（`CMP-01`）**：
  - `0 = none`（原始小端未压缩）；
  - `1 = shuffle + lz4`（raw LZ4 block，无封装头，默认 Sub-Chunk **`32–64 KiB`**，**Vulkan 跨厂商 Compute 优先主力 + CUDA `nvCOMP` + CPU `liblz4` 三端通吃**）；
  - `2 = shuffle + zstd`（标准 RFC 8878 独立帧，默认 level `1–3`，Sub-Chunk **`128–512 KiB`**，高压缩比归档 / CPU 多核 + CUDA `nvCOMP`）；
  - `3 = shuffle + gdeflate`（**枚举预留，Batch 4 按需启用**：64 KiB tile 内 32 条独立比特流，面向跨厂商 Vulkan Compute `vkdeflate` / NVIDIA `VK_NV_memory_decompression` / CUDA `nvCOMP`）。
  - 显式不内置 `deflate`。
- **GPU 可选加速声明门槛（`CMP-02`，Batch 4）**：CPU 解码可读是基础保证；GPU 解压伴随层（**优先跨厂商 Vulkan Compute，其次 CUDA `nvCOMP`/GDS**）须验证“磁盘压缩 Sub-Chunk → 主机/设备传输 → GPU 解压 + GPU `unshuffle` + 边缘零填充”全链路与 CPU 逐位一致后方可声明支持。

<a id="val-01"></a>
### VAL-01：运行时核验与测试报告解耦〔确定〕

运行时库提供：① `open` 级 `Superblock`/版本/能力位校验；② 每次 `push` 核对所读块的 `XXH3-64`、边界长度、位图尾部位清零、`*_valid` 域值及所请求的质量与原报告关联；③ 有界 $O(1)$ 内存流式 `uss_core_verify_file()`（可单独校验原始采集区指纹 `acquisition_seal_xxh3` 与全部块哈希）。校验不匹配是硬文件错误，绝不降格为 `valid=0`。未支持的专属校验按 [SDK 分层读取](SDK_CONTRACT.md#pattern-access) 单报。测试报告格式仅归测试套件（[SPEC_TEST_PLAN.md](SPEC_TEST_PLAN.md)）。

---

<a id="invariants"></a>
## 5. 统一逻辑不变量（`U-01`–`U-16`）

| 规则 | 必须保持的不变性质 | 入口 |
|---|---|---|
| U-01 | Pattern 独立于公共原语和物理布局；缺专属支持不妨碍受支持的公共读取。原生双区追加容器无 HDF5/Vulkan/CUDA 硬依赖 | DOC-01、PAT-01、ID-01、MAP-01 |
| U-02 | Scan/事件/流组定义在 Scan 内固定只存一次；固定程序循环不产生逐帧配置历史 | PAR-01 |
| U-03 | 原始波形按 Frame 和逻辑流追溯，不以分块定位身份；单晶/PA 另追溯事件与接收输出（区分单阵元与波束合成） | PAT-01、逻辑模型、REC-01 |
| U-04 | 流组内 dtype/长度/采样解释固定，组间可异构；整波逐位无损，码值、信号表示及至少一个时间参考确定 | WAV-01/02 |
| U-05 | PA 同帧共用唯一帧位置 `P_n`；显式 `pos_valid`/逐轴掩码、姿态约定、Open NDE `(U,V,W)` 与 `crs_transforms` | POS-01/02、PA-01 |
| U-06 | FMC 显式固定 Tx/Rx 映射，行列不互换、互易对独立、单矩阵限单流组（Batch 4 启用） | FMC-01 |
| U-07 | `uss_views` 与 `uss_core` 共享同一原始来源；B/D/S/A 视图与底层切片逐值一致，不改写原始数据 | ACCESS-01、FMC-02 |
| U-08 | 显式 `uint32` 对齐 LSB-first 位图验尾位零；全零及异常整波保真，缺失零填充，损坏不降格；质量与原报告可追溯，默认排除明确不可用波 | STA-01、QUAL-01、MAP-01 |
| U-09 | 连续/离散 `push` 边界与容量校验整体拒绝；离散清单保序保重复；默认原子模式在 `staging_budget` 内失败目标逐字节不变 | IO-01、READ-01–03 |
| U-10 | 波形、位图、`FrameMeta` Zone Map、分块校验 `CellIndex` 与固定定义关联一致；位置失效保全波形禁 `NaN` 猜无效 | POS-01/02、READ-01 |
| U-11 | 全走 `push` 所有权（无 `poll`）；`O(1)` 打开、有界内存；GPU 直通严格满足 4 KiB Shard / 16B Sub-Chunk / `std430` / `uint32` 位图对齐 | BUF-01、CAP-01、CMP-01 |
| U-12 | 原始采集区封存后永久只读且 `acquisition_seal_xxh3` 不变（禁续扫）；尾部扩展纯追加不可覆写历史；快照来源不可篡改 | SNAP-01、LIF-01 |
| U-13 | 中立容器分配不变 UUID，承载轻量 M:N `Region`、`ScanGroup` 与多 `Scan`；支持 `cancel_empty_scan`，正常封存拒空壳，引线拒 `CANCELLED_EMPTY` | ID-01、SCAN-01/02 |
| U-14 | 多 Scan 原始结果独立并存不隐式融合；拼接图联动 B/D 切面限于来源 Scan；跨系统复核显式指定版本/旁路并验 UUID | SCAN-01、SNAP-01、ACCESS-01 |
| U-15 | 双槽 `Superblock[0/1]` 为提交唯一权威；零外部 `.wal`；高频 Flush 覆盖进程崩溃、低频里程碑强制 `fsync`；写失败禁重试；`RECOVER_READONLY` 不改原件 | MAP-02、WRT-01–03、LIF-02 |
| U-16 | 零全局库锁，多线程/多进程自由并发 `pread`/`ReadFile`；写者间 OS 排他哨兵锁互斥；同/跨进程 `LIVE_READ` 快照隔离零阻塞 | CORE-01 |

---

<a id="open-items"></a>
## 6. 未决问题入口

[设计待决问题与实机输入](DECISION_DIRECTIONS.md)统一维护冻结前的证据缺口、D-02/03/04/09 的校准输入与后置范围。原始区不续扫（D-15）等已定事项按正文及对应 ADR 使用，不因参数待测而重开选型。
