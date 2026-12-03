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

- **双层产品模型与分期范围**：本规范确立 **`uss_core`（底层单文件存储引擎）+ `uss_views`（上层超声领域视图层）** 双层架构（[ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md)），并配套轻量命令行工具 `uss-cli`。Batch 1 专攻完整 `uss_core`（单晶与相控阵全波、两级分块、无锁 SWMR、崩溃原地恢复、GPU 压缩直通、快照与尾部/旁路扩展）及 `uss-cli`；Batch 2 整体建设 `uss_views`（A/B/C/D/S 全五视图、`SignalDecoder`、`crs_transforms`、3D 空间索引与多回波代表选择）；Batch 3 交付 Python 绑定与百 GB 压测；Batch 4 扩展 `FMC`/`FeatureOnly`/`wave_and_feature` 及可选 Vulkan/CUDA GPU 解压伴随层。
- **原生自包含单文件（脱离 HDF5）**：底层采用公开规范的原生 Append-Only 二进制容器（`.uss`，`WIRE_FORMAT 1.0-draft`），静态单库仅依赖 `libzstd`、`liblz4`、`xxhash` 与轻量 JSON 解析器。自描述指“仅凭文件与本 SDK（及 `uss-cli`）即可完整解释和访问全部超声数据，不依赖 UMS 或业务数据库”。
- **三轴版本解耦**：文件容器格式版本（`format_major.format_minor`）、分模式 Schema 版本（`schema_major.schema_minor`）与 SDK 库 SemVer 彼此独立演进；`0.x` 允许受控迭代，`1.0-rc`/`1.0.0` 起冻结（[SDK_CONTRACT.md](SDK_CONTRACT.md#versioning)）。

<a id="core-01"></a>
### CORE-01：双层架构职责与无锁并发边界〔确定〕

- **底层 `uss_core` 职责**：双区单文件容器外壳、分模式独立 Schema、双槽 4 KiB `Superblock` 原子提交、两级分块（Shard/Sub-Chunk）与 `FrameMeta` Zone Map / `CellIndex`、同步帧写入、通用切片 `push` 读（支持连续帧区间、离散帧清单按 Sub-Chunk 去重合并、声束/样本窗口裁切）、GPU 压缩直通 `read_raw_subchunks_push()`、伴生与尾部/旁路扩展存取、流式完整性核验与原地崩溃只读恢复。
- **上层 `uss_views` 职责**：在 CMake 中严格仅消费 `uss_core` 公开接口，不入侵文件格式；提供 A/B/C/D/S 五视图标准读取、多核 SIMD `SignalDecoder` 物理标度/饱和换算、`crs_transforms` 刚体坐标变换，以及 3D 空间索引构建（写入尾部扩展区或旁路）与可插拔多回波代表选择。
- **零全局库锁与 SWMR 并发模型**：
  - 引擎内部**无全局互斥锁**；所有只读数据 I/O 经独立 OS 句柄无锁并发 `pread`/`ReadFile` 执行（Windows 并发读使用 `FILE_FLAG_OVERLAPPED` 或每线程独立只读句柄），绝不阻塞 `.NET` GC Finalizer 或多视图并行渲染。
  - **写者间互斥、读写零冲突**：同一文件同一时刻仅允许一个写者（采集 Writer 或封存后的尾部扩展追加 Writer），由进程内 OS 文件唯一 ID 注册表 + 跨进程 OS 排他哨兵字节锁强制互斥；读者不阻塞写者，写者不阻塞读者。
  - **显式打开意图守卫**：普通只读 `open` 默认仅接受已封存文件；`USS_OPEN_LIVE_READ` 允许同/跨进程对正在采集的文件执行无锁快照隔离读取，经 `refresh()` 原子推进至最新提交点；`USS_OPEN_RECOVER_READONLY` 允许对崩溃未封存文件原地零拷贝读取最后有效提交点。同一句柄对象不得跨线程并发调用。

<a id="api-01"></a>
### API-01：双层纯 C11 ABI 稳定边界〔确定〕

原生库以两份纯 C11 头文件（`uss_core.h`、`uss_views.h`）作为唯一 ABI 稳定边界：不透明句柄、64 位偏移/长度、`(void* ptr, uint64_t byte_len)` 显式缓冲、`struct_size` 可扩展参数、未识别 `flags` 报错、错误码与写入提交状态（`COMMITTED / NOT_COMMITTED / UNKNOWN`）分离、零 C++ 类型或异常泄漏（[ADR-0010](decisions/0010-public-api-stability.md)、[ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md)）。高频元数据读出走扁平栈结构体，含嵌套变长数组的完整定义与物理表以只读 UTF-8 JSON 字节导出。

<a id="bus-01"></a>
### BUS-01：超声专用产品边界与明确排除〔确定〕

- **跨系统文件交付（[ADR-0015](decisions/0015-cross-system-data-delivery.md)）**：面向 UMS、其他扫描系统与外部科研/GPU 分析系统；读写契约与调用方的 Run、工件、Workflow 或业务数据库完全解耦（工件与 Run 为可选元数据）。
- **明确排除**：窗口选峰与前沿提取算法（原 `MEAS-01` 已移出 SDK，交由上层业务或 GPU 计算层实现）、离线 C 扫重算引擎、包络/滤波/成像引擎、UI/渲染、Workflow/合格判据、设备驱动与采集背压、执行期进程内分发与上位机内存池（`Batch-of-SoA`）、扫描复现、激光点云、标注与缺陷成果、额外导出（图片/CSV/打包）。

<a id="ret-01"></a>
### RET-01：保留模式、结束状态与部分成果〔确定〕

- **保留模式分期**：逻辑架构支持 `full_wave`（全波）、`FeatureOnly`（仅特征）与 `wave_and_feature`（流式硬件特征与选择性留波）；Batch 1 落地 `full_wave` + 伴生/尾部/旁路 C 扫快照，`FeatureOnly`、`wave_and_feature` 与 `FMC` 在枚举中保留预留口，于 Batch 4 统一展开。仅特征采集封存后不可被离线重算覆盖。
- **状态分离与部分成果**：`full_wave` 下原始波形槽位使用 [STA-01](#sta-01) 单一有效位区分有效（含有效全 0）与无效/缺失。`Scan` 显式记录结束状态（`NORMAL_COMPLETE / USER_EARLY_STOP / FAULT_ABORTED / CANCELLED_EMPTY`），配合文件内已声明未采集的空 `Region` 如实表达缺口。正常封存须满足非空约束（[LIF-01](#lif-01)）。

<a id="rel-01"></a>
### REL-01：区域、逻辑拼接组、复检与自包含超声解释〔确定〕

- **轻量 M:N `Region`、`ScanGroup` 与多目标复检**：
  - `Region` 为文件内轻量独立实体（`region_id`、`name`、可选包围盒/参考系与扩展），与 `Scan` 构成 **M:N 引用**（未采集区域合法留空）。
  - `ScanGroup` 在容器层显式声明多个 `Scan` 构成逻辑拼接整体（含公共 `crs_ref` 与成员角色），底层各 Scan 原始波形保持独立不隐式融合。
  - `reinspection_targets[]` 支持多目标文件内复检（拒悬空引用及引用 `CANCELLED_EMPTY` Scan），并预留可选跨文件 `target_file_uuid` 与容器级 `continuation_of_file_uuid` 元数据轻引线（多文件联合查询引擎归 `D-19`）。
- **自包含分模式 Schema 与工业标准对齐**：实行“**最小解码必填核 + ASTM E2339/E2663 & NeXus 可选物理表（水浸/喷水、多探头楔块、2D-TCG、TOFD PCS、增益三分解）+ Open NDE `(U, V, W)` 工件坐标系与 `dimensions[]` 轴约定 + 容器级 `crs_transforms` 刚体链 + 参数化曲面几何（平面/柱/球/锥/环面/带哈希外部引用，禁点云网格）+ `VendorExtension`**”。

<a id="snap-01"></a>
### SNAP-01：双区伴生快照、尾部扩展版本链与同构旁路〔确定〕

- **统一快照模型**：采集期伴生快照（写于原始采集区 `FileOpen` 态，支持按 Scan 多次不可变追加）与离线派生快照共用同一模型——支持规则 2D 栅格或稀疏点表、绑定 `1..N` 个已完成源 `Scan`（拒引用 `CANCELLED_EMPTY`）、支持共享或按层独立 `status`/`source`、记录实际采用参数（含分段参数记录）。
- **来源不可篡改与 `NOT_DETECTED` 追溯**：已保存快照追溯实际来源，多回波策略变化不得反向篡改历史来源；在线设置曾变更且无分段历史时不得用最后一组冒充全图。**`PointStatus == NOT_DETECTED`（波形有效但未过闸门阈值）允许且鼓励携带 `source_flags bit 0 = 1`**，确保复核点击底波缺失或无缺陷区可直接追回原始 A 波。
- **尾部纯追加版本链与只读介质旁路兜底（[ADR-0023](decisions/0023-explicit-snapshot-handoff.md)、[ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md)）**：
  - 原始采集区封存后，离线重算的新版 C 扫快照与 3D 空间索引可直接纯追加至**同一文件的尾部扩展区（Overlay Tail）**，带单调版本与唯一 ID（不碰原始区、不打断并发 Reader；历史过多可通过 `uss-cli compact` 另存精简副本；启用 `ARCHIVE_LOCKED` 后彻底禁止继续尾部追加）。
  - 当原始文件位于只读归档盘/NAS 或异地增量交付指定版本时，同一套扩展二进制记录可写为**同构独立旁路容器（`file_role = OverlaySidecar`）**，头部强绑定 `source_file_uuid`（及可选 `acquisition_seal_xxh3`）。跨系统复核时调用方显式指定主文件与旁路文件（或单文件内明确快照 ID/版本），UUID 不匹配则拒绝配对。

<a id="access-01"></a>
### ACCESS-01：双层寻址、A/B/C/D/S 视图与 3D 空间扩展〔确定〕

- **底层 `uss_core` 原生寻址**：按 `(Scan, 连续帧区间 | 离散帧清单, 流组, 可选声束区间, 可选样本窗口)` 交付切片，内部按两级 Shard/Sub-Chunk 去重并发读盘并裁切；提供 `FrameMeta` Zone Map（Min/Max 粗剪枝）与 `complete_scan()` 写出的分块校验排序 `CellIndex`（$O(\log N)$ 查回 `0~N` 帧号）；提供 GPU 压缩直通 `read_raw_subchunks_push()` 与 4 KiB 偏移查询。
- **上层 `uss_views` 领域访问（Batch 2）**：
  - **A / S / B / D / C 五视图**：`ReadAScan`（支持从 C 扫像素直追来源 A 波，不以同格其他波形替代）、`ReadSScan`、`ReadBScan`、`ReadDScan`、`ReadCScanSnapshot`；多 Scan 拼接 C 扫选点联动 B/D 切面默认限于来源 Scan，不自动跨接缝拼补；各视图可异步独立刷新。
  - **3D 空间索引与多回波代表选择**：基于原始 3D 坐标与 `crs_transforms` 构建 3D 空间索引并纯追加至 Overlay Tail（或旁路文件），按 `(x, y, z)` 查出 `0~N` 条候选并执行可插拔代表策略（最强幅值/最近距离/最新复检等）。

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
│   │   ├─ ModeSchema：SingleProbe / PhasedArray（Batch 1 full_wave）；预留 FMC / FeatureOnly
│   │   ├─ EndStatus：NORMAL_COMPLETE / USER_EARLY_STOP / FAULT_ABORTED / CANCELLED_EMPTY
│   │   ├─ 固定定义（不可变）：最小解码核 + E2339/E2663 可选物理表 + Open NDE UVW + 曲面几何
│   │   ├─ 波形两级 Shards（4 KiB 对齐）：内含 16B 对齐 Sub-Chunks（束主序 [K_tile, F_sub, S]）
│   │   │   + uint32 对齐 LSB-first ValidBitset + std430 定长尾索引（含全空块哨兵）
│   │   ├─ 帧元 FrameMeta Zones（独立大块 + Zone Map Min/Max 统计；0 字段时省略）
│   │   └─ 排序索引 CellIndex（启用 CellCoord 时于 complete_scan 写出，逐块 XXH3）
│   └─ 采集期伴生 C 扫快照（FileOpen 态按 Scan 多次追加）
└─ [AcqEnd .. EOF)   可选尾部扩展追加区（Append-Only Overlay，受 ARCHIVE_LOCKED 门控）
    ├─ 离线派生 C 扫快照版本链（与伴生快照逐字节同构）
    ├─ 3D 空间索引扩展对象（Batch 2，供 uss_views 空间查询）
    └─ 未来可选扩展（如 OpenVDS 风格 LOD 预览金字塔）

OverlaySidecar (.uss.ext，file_role = OverlaySidecar；强绑定 source_file_uuid)
└─ 独立文件承载与上述 Overlay Tail 100% 同构的扩展记录链（服务只读归档盘与异地增量交付）
```

### 2.2 原始波形物理引擎参考抽象

| 符号/术语 | 含义 |
|---|---|
| `Scan` | 一次扫描主体；持有固定模式定义、局部 Frame 轴、`EndStatus` 与独立块索引 |
| `EventDefinition` / `e` | 固定方案中的发射事件槽位；跨帧复用 |
| `WaveformStream` / `k` | 固定事件下固定接收输出的跨帧序列，Scan 内唯一；组内局部下标 `q` |
| `StreamGroup` / `g` | 同构流组：组内 dtype `τ_g`、样本数 `S_g`、样本表示与采样间隔固定；单流可独占 `K_g = 1` |
| `Shard` / `Sub-Chunk` | 两级物理块：4 KiB 对齐外层 Shard（2–8 MiB，支持 `flush()` 变长）与 16B 对齐内层 Sub-Chunk（束主序 `[K_tile, F_sub, S]`） |
| `FrameMeta` Zone | 帧级定长元数据独立大块（默认 4096 帧），索引条目内置 Zone Map Min/Max 统计 |
| `Frame` / `n` / `N` | 结构闭合的组合记录及零起点 `u64` 索引；`N` 为最新有效 `Superblock`/索引确立的权威可见帧数 |

---

## 3. 实体身份、波形、位置与采集定义契约

<a id="scan-01"></a>
### SCAN-01：中立容器、多 Scan 独立与禁续扫〔确定〕

文件枚举独立的 `Region`、`ScanGroup` 与 `Scan` 集合；每个 `Scan` 独立持有模式定义、`EndStatus`、局部 Frame 轴与块索引，不隐式跨 Scan 复用定义。分块、停机重扫、复检、换探头、重标定或固定定义变更须创建新 Scan；段内暂停留在同一 Scan 内。同一采集 Writer 会话内按序完成当前 Scan 后再建下一 Scan（禁交错写多活动 Scan）。**原始采集区封存后严禁重开追加原始波形或新 Scan**（`D-15` 已关闭）；跨文件续扫与复检经 `continuation_of_file_uuid` / `reinspection_targets[].target_file_uuid` 留痕。

<a id="scan-02"></a>
### SCAN-02：轻量 `Region`、`ScanGroup` 与引用约束〔确定〕

`Region` 为文件内轻量元数据实体（不内置 CAD/树形环检测），与 `Scan` 为 M:N 引用（空 `Region` 合法）。`scan_id`、`region_id`、`group_id`、`snapshot_id` 须非空且在各自文件作用域内唯一（`scan_id` 含已取消的空 Scan）。**`ScanGroup.members`、文件内 `reinspection_targets[]` 与 `snapshots.source_scans` 一律拒绝悬空引用及引用 `CANCELLED_EMPTY` 的 Scan**。

<a id="rec-01"></a>
### REC-01：共同记录身份〔确定〕

原始波形路径下 Scan 内所有流共用 Frame 轴；采集层归组提交完整 Frame 或批次，SDK 不做时间配准、帧号回绕展开或晚到补写。共同 Frame 轴与重复位置值不合并 Frame 身份，也不隐含规则网格或运动同步。

<a id="rec-02"></a>
### REC-02：64 位计数与边界〔确定〕

帧索引 `n` 与总帧数 `N` 均为 `u64`（`0 <= n < N`），所有字节偏移、切片与容量运算必须防 32/64 位整数溢出。物理文件长度可大于 `committed_file_size`（未提交尾部），读者严格以有效 `Superblock` 确立的 `N` 和 `committed_file_size` 为界，绝不暴露未提交尾部。

<a id="id-01"></a>
### ID-01：解释身份与单一真理源〔确定〕

容器头携带 `file_role`、`format_major.format_minor`、不变 `file_uuid`（旁路绑定 `source_file_uuid`）、`required_features`、`optional_features` 与 `acquisition_seal_xxh3`；每个 Scan 携带 `mode_type` 与独立 `schema_major.schema_minor`。遵循单一真理源原则，不在 JSON 中重复编码已由二进制头唯一确立的字段（如 `OverlaySidecar` 的 `source_file_uuid` 须与头一致或省略）。遇未知 `format_major`、未知 `required_features` 位或未知 `mode_type` 必须立即拒绝。

<a id="id-02"></a>
### ID-02：必要能力与可选扩展〔确定〕

`required_features` 任何未识别置位必须拒绝打开；同 `format_major` 下高 `format_minor` 若无未知 `required_features` 位，则可安全跳过未知 `optional_features`、未知可选 JSON 键及未知可选尾部扩展类型。

<a id="meta-01"></a>
### META-01：元数据分层〔确定〕

采用“最小解码必填核 + ASTM E2339/E2663 & NeXus 可选物理表（JSON Schema，v0.x 宽容演进、`1.0` 冻结）+ Open NDE `(U,V,W)` 与 `dimensions[]` + 带 `(vendor_id, schema_uri, schema_version)` 的 `VendorExtension`”。严禁将影响解码或采样轴解释的字段藏入无约定扩展字典。

<a id="wav-01"></a>
### WAV-01：流组内固定、支持 `dtype` 与无歧义 `SignalDescriptor`〔确定〕

每个流组 `g` 的逻辑样本形状为 `[N, K_g, S_g]`；首版支持 `dtype ∈ {i8, u8, i16, u16, i32, u32, f32}`，显式拒绝 `f64` 与复数类型。`SignalDescriptor` 必须无歧义声明：
- 位宽、`adc_effective_bits`、`adc_bit_alignment`（`"msb"` 先算术/逻辑右移再标度；`"lsb"` 且 `adc_signed==true` 统一按低 `adc_effective_bits` 位掩码后执行二补码符号扩展，消除高未使用位含硬件标志时的歧义）；
- 标度模式（`"linear"` 或 `"log_db"`，与 `signal_representation` 明确联动无冲突）、`raw_zero_offset`、`amplitude_scale`、`full_scale_raw`、`saturation_min_val`/`saturation_max_val`；
- 采样时间步长 `sample_interval_ns`、`adc_sample_rate_hz`、`compression_mode`（`min_max` 明确约定 `sample_count` 须为偶数、偶下标为 `min` / 奇下标为 `max`、`sample_interval_ns` 为每个 `(min, max)` 压缩时间窗的总宽度，见 [WIRE_FORMAT.md §5.2](WIRE_FORMAT.md#scan-schemas)）、`start_delay_ns` 与 `time_zero_ref`（`"surface_interface"` 配合标准可空附加列 `interface_tof_ns`）。

<a id="wav-02"></a>
### WAV-02：严格接收与按位无损〔确定〕

`valid=1` 的波形必须与所属流组的 `S_g` 和 `τ_g` 严格一致；不做隐式截断、补齐、重采样或类型转换。`valid=0` 的槽位在输入缓冲中忽略（严格模式下遇非零拒绝整批写入），磁盘与回读逻辑呈零填充。整数原生无损，**`f32` 按 IEEE-754 逐位无损保真**（不改写 `-0.0` 或 `NaN` payload）。

<a id="sta-01"></a>
### STA-01：`uint32` 对齐 LSB-first 有效性位图〔确定〕

每个原始波形槽位 `(Scan, n, k)` 占 1 bit（`1=有效含有效全0, 0=无效零填充`）。存储与 C11 ABI 统一采用 **`uint32`（4 字节）对齐的 LSB-first packed bitset**（每帧每组 `ceil(K_g / 32) * 4` 字节，高尾部位 `>= K_g` 强制清零并校验），原生匹配 Vulkan/CUDA GPU `uint` 位测试且无需 `8bit_storage` 扩展。写入须显式提交完整位图；存储损坏或 I/O 错误绝不降级为 `valid=0`。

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

<a id="fmc-01"></a>
### FMC-01 / FMC-02：固定 Tx/Rx 矩阵语义〔确定语义，Batch 4 落地〕

Tx×Rx 矩阵属流组解释（`mode_type = 3` 预留）：有序发射集合 `I`、接收集合 `J` 与显式唯一映射 $\pi$ 定义全矩阵覆盖，禁互易对复用或目录顺序推断；单矩阵首版限于单流组（部分/跨组矩阵归 `D-14`）。同构时 `uss_views` 可交付 `[B, Tx, Rx, S]` 视图。

---

## 4. 物理容器、写入保护、生命周期与 GPU 直通契约

<a id="map-01"></a>
### MAP-01：两级分块、束主序与对齐契约〔确定〕

- **外层 Shard**：文件起始偏移与总长度均按 **4 KiB（4096B）对齐**，目标未压缩 2–8 MiB；写入一次，永不改写；`flush()` 时将未满零头直接封成变长小 Shard 顺序追加。
- **内层 Sub-Chunk**：`S` 维不切；声束维自适应 `K_tile`（`K_g <= 16` 默认不切，`K_g > 16` 默认 `16` 或 `32`，可配置覆写）；子块目标未压缩大小按编码适配（`shuffle+lz4` 默认 **`32–64 KiB`** 匹配 Vulkan Shared Memory；`shuffle+zstd` 默认 **`128–512 KiB`**），同 Shard 内大小均匀；块内样本采用**束主序 `[K_tile, F_sub, S]`**；物理偏移 **16B 对齐**；全无效槽位子块采用哨兵省略零磁盘占用、零解码开销。
- **独立 `FrameMeta` Zone**：与波形 Shard 解耦，默认 4096 帧写一 Zone（`flush()` 时零头封变长小 Zone），彻底无微块碎裂。

<a id="map-02"></a>
### MAP-02：双槽 `Superblock` 原子提交与零外部 `.wal`〔确定〕

文件头 `[0 .. 8 KiB)` 为双槽 4 KiB 对齐 `Superblock[0/1]`（LMDB 交替提交）：
1. 每次提交（`flush`、`complete_scan`、`cancel_empty_scan`、伴生快照、`seal` 或封存后尾部扩展追加）先顺序写完所有新数据 Record 与增量索引 Record（`IndexDelta` / `AcquisitionManifest` / `OverlayEntry`），在低频里程碑执行 `fsync`/`FlushFileBuffers`；
2. 最后原子覆写非活动槽 `Superblock[slot]`（`slot = (commit_seq - 1) % 2`，含 `XXH3-64`），完成逻辑发布。
3. **零外部临时文件**：主文件时刻 100% 自包含，崩溃后未提交尾部自动位于 `committed_file_size` 之外被直接忽略。

<a id="wrt-01"></a><a id="wrt-02"></a><a id="wrt-03"></a>
### WRT-01 / WRT-02 / WRT-03：前置校验、写失败态与同步分层〔确定〕

- **前置整批校验（`WRT-01`）**：批次输入在写盘或推进提交前整批校验，任一不合格整体拒绝，返回 `NOT_COMMITTED`。发生任何 I/O 错误即进入 `WriteFailed` 态，**严禁原位重试、继续追加或补写未 Flush 内存尾部**。
- **提交唯一权威（`WRT-02`）**：双槽 `Superblock` 中 `XXH3` 有效且 `commit_seq` 最大槽确立的 `committed_file_size` 与索引链为唯一权威；已提交物理块永不修改。
- **崩溃与同步分层（`WRT-03`，[ADR-0008](decisions/0008-process-crash-scope.md)）**：普通 `append` 不承诺落盘；高频 `flush()` 将零头封成变长小 Shard 并更新 `Superblock` 至 OS 页缓存（覆盖任意时刻进程崩溃，可选 `USS_FLUSH_SYNC` 强制落盘）；**低频 `complete_scan()`、`cancel_empty_scan()`、伴生快照、`seal()`、尾部扩展提交及旁路提交强制 `fsync`/`FlushFileBuffers`**（含 POSIX 创建/重命名父目录同步）。

<a id="io-01"></a>
### IO-01：调用级强原子性〔确定〕

每次读写调用整体成功或整体失败，绝不静默截断交付部分结果：
- 写失败不推进 `Superblock`，独立返回错误码与提交状态（`COMMITTED / NOT_COMMITTED / UNKNOWN`）；托管绑定封装失败不得将已提交伪装成未提交。
- `push` 读在 `staging_budget` 内先并发读入并验完全部相关 Sub-Chunk / Zone 的 `XXH3` 再解码写入调用方缓冲，保证遇错目标缓冲逐字节不变；超预算默认返回 `USS_ERR_EXCEEDS_STAGING_BUDGET`，或按显式标志走有界两遍读 / 无回滚流式读。

<a id="lif-01"></a><a id="lif-02"></a>
### LIF-01 / LIF-02：双区生命周期与零子进程原地恢复〔确定〕

- **采集区封存与 `cancel_empty_scan`（`LIF-01`）**：`complete_scan` 要求 `N >= 1`；`N == 0` 活动 Scan 通过 `cancel_empty_scan()` 安全废弃回退 `FileOpen`；正常 `seal()` 要求 `n_scans_completed >= 1` 且无活动 Scan（允许保留空 `Region`）。`seal()` 写出 `AcquisitionManifest`、计算并永久锁定 `acquisition_end_offset` 与 `acquisition_seal_xxh3`。
- **`WriteFailed` 下的 `seal_with_failure()`**：因无外部 `.wal` 依赖，只要文件存在至少 1 个已完成 Scan 或已有已提交帧（且文件句柄仍可写 `Superblock` 槽），即可在**毫秒级**校验元数据与最新索引链可达后（不重扫百 GB 早已封死的前序 Scan）写入 `SEALED_WITH_FAILURE` 槽并 `fsync` 关闭，主文件立即可单文件交付（未完成 `ACTIVE` Scan 缺失 `CellIndex` 时查索引返回 `USS_ERR_INDEX_NOT_BUILT`，仍支持按帧号与 Zone Map 读取）；若写槽本身再报错则直接关闭交 `LIF-02`。
- **尾部扩展追加与 `ARCHIVE_LOCKED`**：已封存文件（`archive_locked == 0`）允许获取写者排他锁后向 `EOF` 后纯追加 `OverlayEntry`（3D 索引 / 离线快照）并原子推进 `Superblock.overlay_head_offset`；调用 `lock_archive()` 置 `archive_locked = 1` 后彻底禁止任何写入。
- **零子进程原地崩溃恢复（`LIF-02`）**：未封存崩溃文件由显式 `USS_OPEN_RECOVER_READONLY` 原地只读打开（绝不修改或复制源文件），直接定位最新完好 `Superblock` 槽并逐 Scan 验通可验证前缀（取波形、帧元连续完好前缀最小值，坏块不降格为 `valid=0`）。极简二进制格式仅 5 类定长头，全程做防溢出边界校验并纳入 Fuzz 测试，无需额外独立恢复子进程；`uss-cli recover` 另提供独立进程命令行体检与可选显式封存修复（补写 `SEALED_WITH_FAILURE` 并截去未提交残缺尾）。

<a id="read-01"></a><a id="read-02"></a><a id="read-03"></a><a id="buf-01"></a><a id="cap-01"></a>
### READ-01 / READ-02 / READ-03 / BUF-01 / CAP-01：读取、切片、暂存与规模〔确定〕

- **独立访问与防越界（`READ-01/02`）**：显式指定 `Scan`（禁默认第一个或最新 Scan，不跨 Scan 隐式拼接）；支持连续帧区间 `(start_frame, count)` 与离散帧清单 `frame_indices[count]`（保序保重复，内部按 Sub-Chunk 去重并发读盘），支持可选声束区间 `[k_start, k_count)` 与样本窗口 `[s_start, s_count)` 裁切；空选择、越界或目标缓冲容量不足整体拒绝。
- **双路径 `push`（`READ-03` / `BUF-01`）**：全量采用 `push` 所有权（无 `poll` 借用状态机），调用方提供可写缓冲与 64 位长度（适配 >2 GiB 非托管缓冲及 Vulkan/CUDA 映射内存）：① CPU 解码切片 `uss_core_read_frames_push()`（每组独立稠密缓冲 + 可选帧元输出）；② GPU 压缩直通 `uss_core_read_raw_subchunks_push()`（输出 16B 对齐压缩字节 + `std430` 32B 描述表）及块几何/容量查询。
- **超 RAM 与 `O(1)` 打开（`CAP-01`）**：支持 >100 GB 单文件，`open` 仅读 `Superblock` 与轻量 Manifest/顶级表（`O(1)` 耗时、有界内存），内部暂存严格受 `staging_budget`（默认 64–128 MiB）控制。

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

运行时库提供：① `open` 级 `Superblock`/版本/能力位校验；② 每次 `push` 读逐 Sub-Chunk / Zone 核验 `XXH3-64`、边界长度、位图尾部位清零与 `*_valid` 域值；③ 有界 $O(1)$ 内存流式 `uss_core_verify_file()`（可单独校验原始采集区指纹 `acquisition_seal_xxh3` 与全部块哈希）。任何校验不匹配均为硬文件错误，绝不降格为 `valid=0`。测试报告格式仅归测试套件（[SPEC_TEST_PLAN.md](SPEC_TEST_PLAN.md)）。

---

<a id="invariants"></a>
## 5. 统一逻辑不变量（`U-01`–`U-16`）

| 规则 | 必须保持的不变性质 | 入口 |
|---|---|---|
| U-01 | 原生 Append-Only 双区单文件容器；按扫描类型提供独立清晰 Schema，不靠 shape 猜测模式；无 HDF5/Vulkan/CUDA 硬依赖 | DOC-01、ID-01、MAP-01 |
| U-02 | Scan/事件/流组定义在 Scan 内固定只存一次；固定程序循环不产生逐帧配置历史 | PAR-01 |
| U-03 | 原始波形可追溯至 Frame、事件与接收输出（区分单阵元与波束合成）；流静态属于唯一流组 | 逻辑模型、REC-01 |
| U-04 | 流组内 dtype/长度/采样解释固定，组间可异构；整数原生无损、`f32` 按位无损，`SignalDescriptor` 无歧义 | WAV-01/02 |
| U-05 | PA 同帧共用唯一帧位置 `P_n`；显式 `pos_valid`/逐轴掩码、姿态约定、Open NDE `(U,V,W)` 与 `crs_transforms` | POS-01/02、PA-01 |
| U-06 | FMC 显式固定 Tx/Rx 映射，行列不互换、互易对独立、单矩阵限单流组（Batch 4 启用） | FMC-01 |
| U-07 | `uss_views` 与 `uss_core` 共享同一原始来源；B/D/S/A 视图与底层切片逐值一致，不改写原始数据 | ACCESS-01、FMC-02 |
| U-08 | `uint32` 对齐 LSB-first 位图显式提交并验尾部位零；有效全 0 保真、无效零填充、空子块哨兵等价全零；损坏不降格为无效位 | STA-01、MAP-01 |
| U-09 | 连续/离散 `push` 边界与容量校验整体拒绝；离散清单保序保重复；`staging_budget` 内失败目标逐字节不变 | IO-01、READ-01–03 |
| U-10 | 波形、位图、`FrameMeta` Zone Map、分块校验 `CellIndex` 与固定定义关联一致；位置失效保全波形禁 `NaN` 猜无效 | POS-01/02、READ-01 |
| U-11 | 全走 `push` 所有权（无 `poll`）；`O(1)` 打开、有界内存；GPU 直通严格满足 4 KiB Shard / 16B Sub-Chunk / `std430` / `uint32` 位图对齐 | BUF-01、CAP-01、CMP-01 |
| U-12 | 原始采集区封存后永久只读且 `acquisition_seal_xxh3` 不变（禁续扫）；尾部扩展纯追加不可覆写历史；快照来源不可篡改 | SNAP-01、LIF-01 |
| U-13 | 中立容器分配不变 UUID，承载轻量 M:N `Region`、`ScanGroup` 与多 `Scan`；支持 `cancel_empty_scan`，正常封存拒空壳，引线拒 `CANCELLED_EMPTY` | ID-01、SCAN-01/02 |
| U-14 | 多 Scan 原始结果独立并存不隐式融合；拼接图联动 B/D 切面限于来源 Scan；跨系统复核显式指定版本/旁路并验 UUID | SCAN-01、SNAP-01、ACCESS-01 |
| U-15 | 双槽 `Superblock[0/1]` 为提交唯一权威；零外部 `.wal`；高频 Flush 覆盖进程崩溃、低频里程碑强制 `fsync`；写失败禁重试；`RECOVER_READONLY` 不改原件 | MAP-02、WRT-01–03、LIF-02 |
| U-16 | 零全局库锁，多线程/多进程自由并发 `pread`/`ReadFile`；写者间 OS 排他哨兵锁互斥；同/跨进程 `LIVE_READ` 快照隔离零阻塞 | CORE-01 |

---

<a id="open-items"></a>
## 6. 剩余待补输入与后置项总表

随 HDF5 退役与 `ADR-0024` 拍板，原 `D-01`/`D-05`/`D-07`/`D-08`/`D-10`/`D-11`/`D-12`/`D-15`/`D-16`/`D-18` 均已闭合或移出范围；仅保留以下待补真实设备输入与 Batch 3/4 后置演进项（推进细节见 [DECISION_DIRECTIONS.md](DECISION_DIRECTIONS.md)）：

| 编号 | 状态 | 剩余内容 | 目标批次 |
|---|---|---|---|
| **D-02** | **待实机事实输入** | 首批单晶/PA 设备典型与最大 `K_g`、`S_g`、单帧字节数、写入峰值带宽及全链路内存门槛 | Batch 1–2 校准上限常量 |
| **D-03 / D-04** | **机制已闭 / 待实测校准** | 两级 Shard/Sub-Chunk 默认粒度（`K_tile`、`32–64 KiB` LZ4 vs `128–512 KiB` Zstd）在真实 A/B/D/S 负载上的实测微调 | Batch 1–2 实测校准 |
| **D-09** | **必填核已闭 / 物理表待核对** | 对照首批真实单晶与相控阵（含水浸/喷水）采集方案核对 E2339/E2663 可选物理表完备性，供 `1.0` 冻结 | Batch 1–2 联调冻结 |
| **D-06** | **Batch 4 可选加速** | Vulkan Compute（优先：`LZ4`/可选 `GDeflate` + `unshuffle` + `VK_NV_memory_decompression`）与 CUDA `nvCOMP`/GDS 伴随层端到端验收 | Batch 4 |
| **D-17** | **Batch 2 内部落地** | 3D 空间索引数据结构（如量化网格/R-Tree/BVH 序列化格式）与默认内置多回波代表策略清单 | Batch 2（`uss_views`） |
| **D-13 / D-14 / D-19** | **明确后置** | 多独立运动探头（`D-13`）、部分/跨组 FMC 矩阵（`D-14`）、多文件联合查询引擎（`D-19`，容器已留轻量 UUID 指针） | Batch 4+ 按需 |
