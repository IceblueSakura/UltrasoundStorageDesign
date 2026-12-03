# USS 原生单文件二进制格式规范（Wire Format 1.0-draft）

状态：`1.0-draft`（依据 [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md) 全新定稿，脱离 HDF5，尚未冻结至 `1.0.0`）；配套 [DATA_SPEC.md](DATA_SPEC.md) 与 [SDK_CONTRACT.md](SDK_CONTRACT.md)。

本格式综合吸收了 **LMDB（双槽 4 KiB 元页）**、**MCAP（顺序追加单文件）**、**Zarr v3 / Blosc2（两级 Shard + Sub-Chunk + 哨兵省略）**、**Parquet / Vortex（Zone Map 剪枝）**、**Vulkan Compute / `nvCOMP` + GDS（4 KiB / 16B / `uint32` / `std430` 原生对齐）** 以及 **Open NDE `.nde`（`(U,V,W)` 坐标系与轴自描述）** 的成熟机制。

---

## 目录

1. [全局编码与安全解析硬规](#global-rules)
2. [双槽 4 KiB `Superblock`（偏移 `0x0000` / `0x1000`）](#superblock)
3. [通用 Record 信封头与 Record 类型表](#record-envelope)
4. [双区文件布局与元数据 JSON Records](#metadata-records)
5. [分模式 Scan `definition` Schema（SingleProbe / PhasedArray）](#scan-schemas)
6. [两级波形 Shard、16B Sub-Chunk、`uint32` 位图与内置编解码](#waveform-shards)
7. [`FrameMeta` Zone（确定性打包 + Zone Map）与分块 `CellIndex`](#frame-meta)
8. [索引链（`IndexDelta` / `AcquisitionManifest`）、尾部 Overlay 与独立旁路](#index-and-overlay)
9. [写入、Flush、SWMR 边写边读与崩溃恢复精确协议](#durability-protocol)
10. [标准最小样例（Fixture H / Fixture P）](#worked-examples)

---

<a id="global-rules"></a>
## 1. 全局编码与安全解析硬规

1. **显式小端（Little-Endian）**：全格式所有整型与 IEEE-754 浮点均为小端编码；所有结构体字段严格按自然对齐排布、无隐式编译器 padding，全部 `reserved*` 字段恒置 `0`（读端 v1.0 对未知保留字段忽略但 `record_xxh3` 覆盖全字节）。
2. **唯一校验算法（`XXH3-64`）**：全格式所有 64 位校验和均为无种子（`seed = 0`）标准 `XXH3_64bits(bytes, len)`；空字节常量 `XXH3_EMPTY_64 = 0x2D06800538D394C2ULL`。
3. **UTF-8 JSON 元数据**：元数据 JSON 均为无 BOM 的 RFC 8259 UTF-8 字节流；解析器必须拒绝重复键并强制施加上限（单条 JSON Record 默认 `<= 64 MiB`、嵌套深度 `<= 64`）。
4. **防越界与内存安全硬规（零解析器崩溃）**：
   - 所有偏移 `offset` 与长度 `len` 均为 `uint64_t`；读端在任何读盘或指针偏移计算前**必须使用防溢出校验**：`offset <= limit && len <= limit - offset`（其中 `limit = superblock.committed_file_size`）；
   - 所有压缩解码必须使用带精确输出上界的接口（`LZ4_decompress_safe` / `ZSTD_decompress`），并核对返回值严格等于 `raw_len`；
   - 任何哈希不匹配、魔数错、长度越界或解压长度不符均立刻返回稳定硬错误码，绝不降格为 `valid=0` 或继续解析不可信指针。
5. **对齐基线（Vulkan 优先，其次 CUDA/GDS）**：
   - 双槽 `Superblock`：4096B（4 KiB）页对齐；
   - 外层 `WAVE_SHARD` 起始偏移与总长：4096B 对齐（兼容 Direct I/O 与 GDS `cuFileRead`）；
   - 内层 Sub-Chunk 载荷与尾索引偏移：16B 对齐（匹配 Vulkan `uvec4` 合并加载）；
   - 有效位图每帧行长度：`uint32`（4B）对齐（GLSL/SPIR-V 无需 `VK_KHR_8bit_storage`）；
   - `SubChunkEntry`（32B）：纯 `uint32` 自然对齐布局，100% 兼容 Vulkan `std430`。

---

<a id="superblock"></a>
## 2. 双槽 4 KiB `Superblock`（`[0x0000..0x1000)` & `[0x1000..0x2000)`）

文件开头固定保留 **8192 字节（8 KiB）** 存放两个交替槽：`Slot 0` 在偏移 `0`，`Slot 1` 在偏移 `4096`。有效荷载占前 `256` 字节，剩余 `[256..4096)` 填 `0x00`：

| 字节偏移 | 长度 | 字段名 | 类型 | 精确语义与不变量 |
|---:|---:|---|---|---|
| `0` | `8` | `magic` | `ASCII[8]` | 固定 `"USSF0001"`（`0x55 53 53 46 30 30 30 31`） |
| `8` | `2` | `format_major` | `u16` | 容器格式主版本；本规范为 `1` |
| `10` | `2` | `format_minor` | `u16` | 容器格式次版本；本规范为 `0` |
| `12` | `1` | `file_role` | `u8` | `1 = Acquisition`（主单文件）；`2 = OverlaySidecar`（同构独立旁路文件） |
| `13` | `1` | `lifecycle_state` | `u8` | `0 = LIVE_WRITING`；`1 = SEALED`；`2 = SEALED_WITH_FAILURE`（`OverlaySidecar` 封存后恒为 `1`） |
| `14` | `1` | `archive_locked` | `u8` | `0 = 封存后允许尾部纯追加扩展`；`1 = ARCHIVE_LOCKED`（彻底禁止一切写入） |
| `15` | `1` | `reserved0` | `u8` | 恒为 `0` |
| `16` | `8` | `commit_seq` | `u64` | 单调递增提交序号，从 `1` 起；写入槽位 **`slot = (commit_seq - 1) % 2`**（`0` 为未初始化） |
| `24` | `16` | `file_uuid` | `u8[16]` | SDK 分配的 RFC 9562 UUID（UUIDv4/UUIDv7）原始 16 字节，永久不可变 |
| `40` | `16` | `source_file_uuid` | `u8[16]` | 仅 `file_role == 2` 必填（绑定主采集文件 `file_uuid`）；`file_role == 1` 全 `0` |
| `56` | `8` | `required_features` | `u64` | 必要能力位掩码（`ID-02`）；v1.0 基线恒为 `0`（遇未知置位立即拒绝打开） |
| `64` | `8` | `optional_features` | `u64` | 可选提示位（`bit 0`: workpiece/run、`bit 1`: regions、`bit 2`: scan_groups、`bit 3`: companion_snapshots、`bit 4`: overlay_tail、`bit 5`: vendor_extensions） |
| `72` | `8` | `committed_file_size` | `u64` | 当前逻辑已提交文件末尾绝对偏移（`>= 8192`），读者严禁越过此边界读取 |
| `80` | `8` | `acquisition_end_offset` | `u64` | `LIVE_WRITING` 为 `0`；封存后永久锁定原始采集区 `[8192 .. acquisition_end_offset)`（`OverlaySidecar` 恒为 `8192`） |
| `88` | `8` | `acquisition_seal_xxh3` | `u64` | 原始采集区封存独立防篡改指纹（覆盖 `AcquisitionManifest` 字节及其包含的全部元数据与块校验摘要）；封存后永不变（`OverlaySidecar` 可记录目标主文件指纹供强核对） |
| `96` | `8` | `manifest_offset` | `u64` | 封存后指向 `AcquisitionManifest` Record 偏移；`LIVE_WRITING` 或 `OverlaySidecar` 为 `0` |
| `104` | `8` | `live_checkpoint_offset` | `u64` | 采集期最新 `IndexDelta` / `IndexCheckpoint` Record 偏移（支持 $O(1)$ `LIVE_READ` 与崩溃恢复）；无则 `0` |
| `112` | `8` | `overlay_head_offset` | `u64` | 尾部/旁路扩展链最新 `OverlayEntry` Record 偏移（反向单链表，按 `prev_overlay_offset` 回溯全部版本）；无则 `0` |
| `120` | `8` | `container_meta_offset` | `u64` | `ContainerMeta` Record 偏移（`>= 8192`） |
| `128` | `4` | `n_regions` | `u32` | 已提交 `Region` 数量 |
| `132` | `4` | `n_scan_groups` | `u32` | 已提交 `ScanGroup` 数量 |
| `136` | `4` | `n_scans_created` | `u32` | 已创建 Scan 总数（含 `CANCELLED_EMPTY`） |
| `140` | `4` | `n_scans_completed` | `u32` | 已正常完成（`N >= 1`）的 Scan 数；`file_role==1 && state==SEALED` 时必须 `>= 1` |
| `144` | `4` | `active_scan_index` | `i32` | 当前活动 Scan 序号；无活动 Scan 或 `SEALED` 时为 `-1` |
| `148` | `4` | `n_companion_snapshots` | `u32` | 原始采集区内伴生快照数 |
| `152` | `4` | `n_overlay_entries` | `u32` | 尾部或旁路已提交扩展对象数（`OverlaySidecar` 封存时须 `>= 1`） |
| `156` | `4` | `failure_error_code` | `i32` | `SEALED_WITH_FAILURE` 对应 C ABI 错误码（正常为 `0`） |
| `160` | `8` | `created_utc_ns` | `i64` | 文件创建 UTC Unix 纳秒时间戳（不可用写 `0`） |
| `168` | `8` | `committed_utc_ns` | `i64` | 本次提交 UTC Unix 纳秒时间戳 |
| `176` | `32` | `writer_sdk_version` | `UTF-8[32]` | 信息性写入 SDK SemVer（`NULLPAD`，不参与兼容判定） |
| `208` | `40` | `reserved1` | `u8[40]` | 恒为 `0` |
| `248` | `8` | `record_xxh3` | `u64` | 前 `248` 字节（`[0..248)`）的 `XXH3-64` |
| `256` | `3840` | `padding_zero` | `u8[3840]` | 恒为 `0x00`（单槽占满 4096 字节单页） |

**权威槽裁决与打开门禁**：
1. 读取 Slot 0 与 Slot 1，分别校验 `magic == "USSF0001"`、`commit_seq >= 1`、`record_xxh3` 与 `committed_file_size <= physical_file_size`；取有效槽中 `commit_seq` 最大者；双槽均无效报 `USS_ERR_CORRUPT_HEADER`。
2. 校验 `format_major == 1`、`(required_features & ~SUPPORTED_REQUIRED_MASK) == 0`、`file_role ∈ {1, 2}`（角色 2 须 `source_file_uuid` 非全 0）。
3. 核对打开意图：普通 `open` 拒绝 `lifecycle_state == LIVE_WRITING`；`USS_OPEN_LIVE_READ` 允许 `LIVE_WRITING` 及已封存；`USS_OPEN_RECOVER_READONLY` 允许所有状态。

---

<a id="record-envelope"></a>
## 3. 通用 Record 信封头与 Record 类型表

从偏移 `8192` 起，文件内一切数据均以顺序追加的 **Record** 存放；每条 Record 由固定 **32 字节 `RecordHeader`** 开头，后接 `payload_len` 字节载荷（及可选对齐填充至 8B/4096B 边界）：

| 偏移 | 长度 | 字段名 | 类型 | 说明 |
|---:|---:|---|---|---|
| `0` | `4` | `magic` | `u32` | 固定 `0x52535355`（小端 ASCII `"USSR"`） |
| `4` | `2` | `record_type` | `u16` | 见下表 |
| `6` | `2` | `flags` | `u16` | `bit 0`: 载荷采用内部分块校验（`payload_xxh3 == 0`，如 `WAVE_SHARD`）；`bit 1`: 整条 Record 已 4 KiB 尾部补零对齐；其余预留置 `0` |
| `8` | `8` | `payload_len` | `u64` | 紧随本头之后的有效载荷字节数（不含末尾对齐填充） |
| `16` | `8` | `payload_xxh3` | `u64` | `payload[0..payload_len)` 的 `XXH3-64`（若 `flags bit 0 == 1` 置 `0`） |
| `24` | `8` | `header_xxh3` | `u64` | `[0..24)` 的 `XXH3-64` |

| `record_type` | 名称 | 所在区域 | 说明 |
|---:|---|---|---|
| `0x0001` | `PADDING` | 任意 | 用于将下一条 `WAVE_SHARD` 起点推齐至 4096B 边界（`payload` 全 `0x00`） |
| `0x0010` | `CONTAINER_META` | 原始区 / 旁路 | 容器级 UTF-8 JSON 元数据（`workpiece`/`run`/`crs_transforms` 等） |
| `0x0011` | `REGION_DEF` | 原始区 | 轻量 `Region` UTF-8 JSON 定义 |
| `0x0012` | `SCAN_GROUP_DEF` | 原始区 | 逻辑拼接组 `ScanGroup` UTF-8 JSON 定义 |
| `0x0020` | `SCAN_DEF` | 原始区 | `Scan` 不可变头部 + `definition` UTF-8 JSON |
| `0x0030` | `WAVE_SHARD` | 原始区 | **4 KiB 对齐**两级波形 Shard（含 Sub-Chunks + `uint32` 位图 + `std430` 尾索引） |
| `0x0031` | `FRAME_META_ZONE` | 原始区 | 压缩/未压缩 `FrameMetaRow` 独立大块（默认 4096 帧，可含变长 Flush 小块） |
| `0x0032` | `CELL_INDEX_BLOCK` | 原始区 | `complete_scan()` 写出的排序 `CellIndexEntry` 独立块（16384 条/块，每块独立 `XXH3`） |
| `0x0040` | `SNAPSHOT_DATA` | 原始区 / 扩展区 | 伴生或离线派生快照（JSON 定义 + 各层/状态/来源/坐标数据块） |
| `0x0050` | `INDEX_DELTA` | 原始区（采集期） | 采集期每次 `flush()` / 里程碑追加的增量索引节点（带 `prev_checkpoint_offset`） |
| `0x0051` | `ACQUISITION_MANIFEST` | 原始区末尾 | `seal()` / `seal_with_failure()` 一次性写出的完整紧凑总索引表与校验摘要 |
| `0x0052` | `INDEX_CHECKPOINT` | 原始区（采集期） | 每累积 64 条 `INDEX_DELTA` 自动追加的全量合并索引检查点（确保 `LIVE_READ` 与崩溃恢复跳数有界 $O(1)$） |
| `0x0060` | `OVERLAY_ENTRY` | 扩展区 / 旁路 | 尾部扩展版本链头节点（指向本次追加的 `SNAPSHOT_DATA`、`SPATIAL_INDEX_3D` 等扩展数据块及 `prev_overlay_offset`） |
| `0x0061` | `SPATIAL_INDEX_3D` | 扩展区 / 旁路 | Batch 2 `uss_views` 构建的 3D 空间索引数据块（纯消费 `uss_core` 追加存储） |

---

<a id="metadata-records"></a>
## 4. 双区文件布局与元数据 JSON Records

### 4.1 `CONTAINER_META`（`0x0010`）

```json
{
  "producer": { "system_name": "UMS", "system_version": "2.4.0", "operator": null, "notes": null },
  "workpiece": { "workpiece_id": "WP-2026-001", "name": "Ti-6Al-4V Wing Spar", "part_number": "PN-8841", "serial_number": "SN-0042", "material": "Ti-6Al-4V" },
  "run": { "run_id": "RUN-20261202-01", "label": "Initial UT Inspection" },
  "continuation_of_file_uuid": null,
  "crs_transforms": [
    {
      "from_crs": "probe_local_uvw_mm",
      "to_crs": "scanner_flange_mm",
      "matrix_4x4_row_major": [1,0,0,0, 0,1,0,0, 0,0,1,25.0, 0,0,0,1],
      "description": "Probe reference origin to flange"
    }
  ],
  "vendor_extensions": []
}
```

- 坐标系约定对齐 Open NDE (`.nde`)：工件局部标准坐标为 **`(U=主扫查轴, V=步进轴, W=深度/表面法向)`**；`matrix_4x4_row_major` 表示 $p_{\text{to}} = M \cdot p_{\text{from}}$。

### 4.2 `REGION_DEF`（`0x0011`）与 `SCAN_GROUP_DEF`（`0x0012`）

- **`REGION_DEF`**：`{ "region_index": 0, "region_id": "REG-ZONE-A1", "name": "...", "description": null, "crs_ref": "workpiece_uvw_mm", "bounds": { "dims": 3, "unit": "mm", "min": [0,0,0], "max": [250,120,18] }, "vendor_extensions": [] }`。
- **`SCAN_GROUP_DEF`**：`{ "group_index": 0, "group_id": "WHOLE-SPAR", "name": "...", "role": "stitched_composite", "crs_ref": "workpiece_uvw_mm", "region_refs": ["REG-ZONE-A1", "REG-ZONE-A2"], "members": [{ "scan_index": 0, "scan_id": "SCAN-0001", "member_role": "primary" }], "vendor_extensions": [] }`。
  - `role ∈ {"stitched_composite", "reinspection_set", "multi_pass_set", "custom"}`；**成员严禁引用 `CANCELLED_EMPTY` 的 Scan**。

---

<a id="scan-schemas"></a>
## 5. 分模式 Scan `definition` Schema（`SingleProbe 1.0` / `PhasedArray 1.0`）

### 5.1 `SCAN_DEF` Record（`0x0020`）二进制前缀（24 字节）+ UTF-8 JSON

- `0..3: scan_index (u32)`、`4..5: mode_type (u16: 1=SingleProbe, 2=PhasedArray, 3=FMC[reserved], 4=FeatureOnly[reserved])`、`6..7: schema_major (u16=1)`、`8..9: schema_minor (u16=0)`、`10..11: reserved (u16=0)`、`12..15: json_len (u32)`、`16..23: def_xxh3 (u64)`，后接 `json_len` 字节 JSON。
- `scan_id` 须非空且全文件（含 `CANCELLED_EMPTY`）唯一；`reinspection_targets[]` 文件内引用须 `< scan_index` 且目标非 `CANCELLED_EMPTY`。

### 5.2 `SignalDescriptor` 必填核（全消除互操作歧义）

| 字段 | 必填 | 精确语义与防歧义规则 |
|---|---|---|
| `dtype` | 是 | `"i8"\|"u8"\|"i16"\|"u16"\|"i32"\|"u32"\|"f32"`（拒 `f64` 与复数） |
| `adc_effective_bits` | 是 | `u8`（整型 `1..container_bits`；`f32` 写 `0`） |
| `adc_bit_alignment` | 是 | `"lsb"` \| `"msb"` \| `"none"`（`f32` 为 `"none"`）。**确定换算顺序**：`"msb"` 时先右移 `container_bits - adc_effective_bits` 位（`adc_signed` 算术右移、否则逻辑右移）得 `raw_aligned`；`"lsb"` 且 `adc_signed==true` 时一律先按低 `adc_effective_bits` 位掩码截断并按第 `adc_effective_bits-1` 位做二补码符号扩展（清除任何硬件高未使用位标志）；然后再代入标度与饱和比较 |
| `adc_signed` | 是 | `bool` |
| `amplitude_scale_mode` | 是 | `"linear"`（`phys = (raw_aligned - raw_zero_offset) * amplitude_scale`）或 `"log_db"`（`phys_db = (raw_aligned - raw_zero_offset) * amplitude_scale + ref_db`；仅当 `signal_representation == "log_db"` 时允许且必须选用 `"log_db"`，消除双字段冲突） |
| `raw_zero_offset` / `amplitude_scale` | 是 | `f64`（`amplitude_scale != 0`，允许负值表达反相） |
| `ref_db` / `full_scale_raw` | 条件 | `"log_db"` 必填 `ref_db`（`0 dB` 对应物理基准）；可选 `full_scale_raw`（用于 `%FSH` 满量程归一化换算） |
| `amplitude_unit` | 是 | `"percent_fsh"` / `"volt"` / `"raw_counts"` / `"dB"` 等 |
| `saturation_min_val` / `saturation_max_val` | 否 | `f64 | null`（基于 `raw_aligned` 或 `f32` 数值域） |
| `signal_representation` | 是 | `"raw_rf"` \| `"rectified_full"` \| `"rectified_pos"` \| `"rectified_neg_positive"` \| `"rectified_neg_signed"` \| `"analytic_envelope"` \| `"log_db"` |
| `sample_count` (`S_g`) | 是 | `u32`（`>= 1`；若 `compression_mode == "min_max"` 则必须为偶数） |
| `sample_interval_ns` | 是 | `f64`（`> 0`；常规模式为相邻样点时间步长；`compression_mode == "min_max"` 时明确定义为**每个 `(min, max)` 压缩时间窗的总宽度**，且偶下标 `2i` 恒为窗内 `min`、奇下标 `2i+1` 恒为窗内 `max`） |
| `adc_sample_rate_hz` / `compression_mode` | 否 | `u64 | null` 与 `"none"\|"decimation"\|"peak_hold"\|"min_max"`（启用硬件压缩时必填） |
| `start_delay_ns` / `time_zero_ref` | 是 | `f64` 与 `"trigger"\|"surface_interface"\|"wedge_exit"\|"calibrated_zero"`（`"surface_interface"` 配合标准可空附加列 `interface_tof_ns`） |

### 5.3 `SingleProbe 1.0` 与 `PhasedArray 1.0` 必填核及可选物理表

1. **`SingleProbe 1.0`（`mode_type = 1`）**：
   - `probes[]`: `[{probe_id, name}]`；`events[]`: `[{event_id, tx_probe_id, tx_channel_id}]`；
   - `groups[g].signal_kind == "single_element"`（流组级单一真理源），`streams[q]`: `{stream_id, local_index (==q), event_id, rx_probe_id, rx_channel_id, start_delay_ns_override?, gain_db_override?, gain_override_mode? ("absolute"|"delta")}`（仅当对应 `pulser_receiver` 存在基准总增益时允许 `"delta"`）。
2. **`PhasedArray 1.0`（`mode_type = 2`）**：
   - `array_probes[]`: `{probe_id, name, element_count, topology: "linear_1d"|"matrix_2d"|"annular"|"custom", origin_convention: "element_0_center"|"array_center", pitch_mm?, pitch_secondary_mm?, n_primary?, n_secondary?, matrix_order?, annular_radii_mm?, element_positions_mm?}`；
   - `focal_laws[]`: `{law_id, law_index, tx_probe_id, rx_probe_id, tx_elements[], tx_delays_ns[], rx_elements[], rx_delays_ns[], tx_apodization?, rx_apodization?, wedge_delay_one_way_ns?, refracted_angle_deg?, skew_angle_deg?, u_exit_offset_mm?, v_exit_offset_mm?, focal_type?, focal_depth_mm?, wave_mode?}`：
     - **0-based 强制约定**：`tx_elements[]`/`rx_elements[]` 恒为 **0-based**（`0 <= elem < element_count`）；
     - **延迟约定**：`tx_delays_ns[]`/`rx_delays_ns[]` 分别与对应阵元列表等长、非负，正值表示晚触发/晚采样延迟；`wedge_delay_one_way_ns` 显式为**单程楔块声时**（`start_delay_ns` 已相对于 `time_zero_ref` 独立定义，不隐式重复扣除）；`(u_exit_offset_mm, v_exit_offset_mm)` 对齐 Open NDE 入射点偏置。
   - `events[]`: `[{event_id, tx_focal_law_id}]`；
   - `groups[g].signal_kind ∈ {"synthesized_beam", "single_element"}`（单一真理源，不再在流级重复 `rx_output_kind`）；`streams[q]`: `{stream_id, beam_id, local_index (==q), event_id, rx_focal_law_id, start_delay_ns_override?, gain_db_override?, gain_override_mode?}`。
3. **可选物理表 `mode_schema.physics`（ASTM E2339 / E2663 + NeXus，v0.x 宽容 JSON）**：覆盖 `coupling`（水浸/喷水/接触声速与水程）、`probe_specs[probe_id]`（含 `disabled_elements[]`）、`wedges[probe_id]`、`tofd_or_pitch_catch`（`pcs_mm` 与 6-DOF）、`pulser_receiver[group_index | law_id]`（增益三分解 `reference_gain_db` / `scan_gain_offset_db` / `transfer_correction_db`、`law_prf_hz`/`frame_rate_hz`、2D-TCG 与 `time_ref`、DAC）及 `specimen_and_calibration`。
4. **参数化曲面几何 `surface_geometry`**（`plane`/`cylinder`/`sphere`/`cone`/`torus`/`external_ref` 带 `content_xxh3`，行优先 `pose_matrix_4x4`，禁点云网格）与 **`VendorExtension`**（`{vendor_id, schema_uri, schema_version, payload}`）。

---

<a id="waveform-shards"></a>
## 6. 两级波形 Shard、16B Sub-Chunk、`uint32` 位图与内置编解码

### 6.1 `WAVE_SHARD`（`0x0030`）物理布局（4 KiB 对齐）

写者先用 `PADDING` Record 使 `WAVE_SHARD` 起始绝对偏移满足 `shard_offset % 4096 == 0`；整条 Record 总字节数尾部补零至 `4096` 倍数：

```text
[shard_offset + 0   .. +32)   RecordHeader (32B, flags bit0=1 内部校验, bit1=1 4KiB对齐)
[shard_offset + 32  .. +64)   WaveShardHeader (32B)
[shard_offset + 64  .. V_off) Sub-Chunk 压缩载荷区（每个非空子块起始 16B 对齐，尾部补 0..15 字节）
[shard_offset + V_off .. T_off) ValidBitset 块（uint32 对齐 LSB-first 位图，每帧 ceil(K_g/32)*4 B，后附 8B valid_xxh3 及 0..15B 补零对齐至 16B）
[shard_offset + T_off .. end) SubChunkEntry[M]（每项 32B，std430 原生兼容）+ 8B tail_index_xxh3 + 4KiB 零填充
```

**`WaveShardHeader`（32 字节）**：
- `0..3`: `scan_index (u32)`
- `4..5`: `group_index (u16)`
- `6`: `codec_id (u8: 0=none, 1=shuffle_lz4, 2=shuffle_zstd, 3=shuffle_gdeflate[reserved])`
- `7`: `elem_size (u8: 1 | 2 | 4)`
- `8..15`: `frame_start (u64)`
- `16..19`: `frame_count (u32 >= 1)`（允许 `flush()` 生成变长小 Shard）
- `20..23`: `subchunk_count (u32 = M >= 1)`
- `24..27`: `valid_bitset_rel_offset (u32, 16B 对齐)`
- `28..31`: `tail_index_rel_offset (u32, 16B 对齐)`

**`SubChunkEntry`（32 字节，全 `uint32` 布局，100% Vulkan `std430` 零扩展兼容）**：
- `0..3`: `rel_offset (u32)`（相对 `shard_offset` 偏移，16B 对齐；**全无效空块哨兵 = `0`**）
- `4..7`: `stored_len (u32)`（压缩磁盘字节长；**全无效空块哨兵 = `0`**）
- `8..11`: `raw_len (u32)`（解压后未压缩精确字节长 `= k_count * frame_count * S_g * elem_size`）
- `12..15`: `frame_offset_in_shard (u32)`（相对 `shard.frame_start` 的帧偏移）
- `16..19`: `frame_count (u32)`（本 Sub-Chunk 帧数 `F_sub`）
- `20..23`: `k_packed (u32)`（低 16 位 `k_start = k_packed & 0xFFFF`，高 16 位 `k_count = k_packed >> 16`）
- `24..27`: `stored_xxh3_lo (u32)`（`XXH3-64` 低 32 位；空块为 `0`）
- `28..31`: `stored_xxh3_hi (u32)`（`XXH3-64` 高 32 位；空块为 `0`）

### 6.2 Sub-Chunk 块内数据排布与空块省略

- **块内束主序 `[K_tile, F_sub, S_g]`**：每个 Sub-Chunk 未压缩字节按局部流 `q' ∈ [0, k_count)` 为最外维、局部帧 `f' ∈ [0, frame_count)` 为中维、样本 `s ∈ [0, S_g)` 为最内维连续排布。无效槽位（`valid == 0`）样本一律零填充。
- **全无效空块哨兵（Zarr v3 启发）**：若某 Sub-Chunk 内全部 `(k_count × frame_count)` 槽位的 `valid == 0`，写入端不写其压缩载荷，直接将 `SubChunkEntry` 的 `rel_offset = 0, stored_len = 0, stored_xxh3 = 0`（保留逻辑 `raw_len`/`frame_offset`/`k_packed`）。读端命中哨兵跳过磁盘 I/O 与解压，直接零填充对应目标区。
- **默认分块参数〔参考〕**：外层 Shard 目标未压缩 `2–8 MiB`；`K_tile` 在 `K_g <= 16` 时默认等于 `K_g`，`K_g > 16` 时默认 `16`（或 `32`）；内层 Sub-Chunk 未压缩目标为 **`shuffle_lz4`: `32–64 KiB`**（适配 Vulkan 48–64 KiB Shared Memory）、**`shuffle_zstd`: `128–512 KiB`**，同 Shard 内各子块大小尽量均匀（单 Sub-Chunk 上限 `16 MiB` 以兼容 `nvCOMP`）。

### 6.3 内置无损编解码精确格式（零私有封装头）

| `codec_id` | 名称 | 精确磁盘载荷格式 | CPU / GPU 适配定位 |
|---:|---|---|---|
| `0` | `none` | 原始小端 `[K_tile, F_sub, S_g]` 字节 | 零 CPU/GPU 延迟基线 |
| `1` | `shuffle_lz4` | 按 `elem_size` 执行 Byte-Shuffle（`1` 为恒等）→ **原生 raw LZ4 block**（`LZ4_compress_default`，无任何 frame/大端头；`raw_len` 由 `SubChunkEntry` 提供） | **Vulkan 优先主力 GPU 直通编码**（32–64 KiB 驻留 LDS）+ CUDA `nvCOMP` + CPU `liblz4` 三端通吃 |
| `2` | `shuffle_zstd` | 按 `elem_size` 执行 Byte-Shuffle → **单帧标准 RFC 8878 Zstd**（`ZSTD_compress`，帧头携带精确 `Frame_Content_Size == raw_len`，默认 level `1–3`） | 高压缩比归档 / CPU 多核解压 + CUDA `nvCOMP` |
| `3` | `shuffle_gdeflate` *(预留)* | Byte-Shuffle → 64 KiB tile 32-lane GDeflate（Batch 4 按需启用） | 跨厂商 Vulkan `vkdeflate` / N 卡 `VK_NV_memory_decompression` / CUDA `nvCOMP` |

---

<a id="frame-meta"></a>
## 7. `FrameMeta` Zone（确定性打包 + Zone Map）与分块 `CellIndex`

### 7.1 `FrameMetaRow` 确定性打包算法（彻底消除歧义）

仅按 `Scan.definition` 启用的字段收集成员列表：
1. **按标量元素自然对齐分 4 个桶**：`8B` 桶（`i64/u64/f64` 标量或定长数组）→ `4B` 桶（`i32/u32/f32`）→ `2B` 桶（`i16/u16`）→ `1B` 桶（`i8/u8` 及位掩码数组）。
2. **每个桶内固定先排内置字段（按下方固定序），再排 `aux_columns[]`（按数组声明下标序）**：
   - `8B` 桶内置序：`pos_enc[n_axes]`（`ENCODER_I64`）| `pos_x, pos_y[, pos_z[, pos_r0..r2 | pos_qx..qw]]`（笛卡尔/姿态）→ 再排 `8B` `aux_columns`；
   - `4B` 桶内置序：`cell_coord[dims]` → 再排 `4B` `aux_columns`；
   - `2B` 桶：按 `aux_columns` 声明序；
   - `1B` 桶内置序：`pos_valid (u8)` → `pos_axis_valid_mask (u8, 仅 ENCODER_I64)` → `sync_level (u8, 仅 per_frame_sync_level)` → `cell_valid (u8)` → `aux_valid_mask[ceil(N_nullable/8)]`（LSB-first，高尾部位清零）→ 再排 `1B` `aux_columns`。
3. **尾部补零至 8 字节倍数**；若启用字段集合为空（`row_size == 0`），则**该 Scan 不写出 `FRAME_META_ZONE` Record**。
4. 标准 `aux_columns.semantic_role`：`timestamp_utc_ns` / `timestamp_mono_ns` / `source_trigger_id` / `interface_tof_ns`（取代旧特例字段，天然支持 `f32`/`f64` 与 `nullable: true`）/ `nominal_position` / `scan_velocity` / `region_index` / `pass_index` / `scan_direction` / `custom`。

### 7.2 `FRAME_META_ZONE`（`0x0031`）与索引项 `MetaZoneEntry`（112 字节，含 Zone Map）

- 每个 `FRAME_META_ZONE` 载荷为 16B 内头（`scan_index u32`, `codec_id u8`, `reserved u8[3]`, `frame_start u64`）+ 压缩/未压缩 `FrameMetaRow[frame_count]`（默认 `4096` 帧/Zone，`flush()` 零头封变长小 Zone；可选 `none`/`shuffle_lz4`/`shuffle_zstd`）。
- 索引条目 **`MetaZoneEntry`（112 字节，8B 对齐）**：`file_offset (u64)`, `stored_len (u32)`, `raw_len (u32)`, `frame_start (u64)`, `frame_count (u32)`, `flags_and_codec (u32: low 8b codec; bit8 has_ts, bit9 has_bbox, bit10 has_cell)`, `stored_xxh3 (u64)`, `ts_min_ns (i64)`, `ts_max_ns (i64)`, `pos_bbox_min (f32[3])`（向下舍入保守下界）, `pos_bbox_max (f32[3])`（向上舍入保守上界）, `cell_min (i32[3])`, `cell_max (i32[3])`, `pos_valid_count (u32)`, `cell_valid_count (u32)`。

### 7.3 分块逐块校验 `CellIndex`（`CELL_INDEX_BLOCK`，`0x0032`）

仅当 `cell_coord.enabled == true` 且存在至少 1 帧 `cell_valid == 1` 时，于 `complete_scan()` 经有界内存外排按 `(c0, c1, c2, frame_idx)` 字典升序分块写出（每块至多 `16384` 条 `CellIndexEntry` 24B：`c0 i32, c1 i32, c2 i32, reserved u32=0, frame_idx u64`，支持 `none`/`shuffle_lz4`/`shuffle_zstd`）：
- 每个 `CELL_INDEX_BLOCK` 具备独立 `RecordHeader.payload_xxh3`；
- Manifest 中记录 `CellIndexBlockEntry[]`（`file_offset, stored_len, raw_len, entry_count, first_key[3], last_key[3], stored_xxh3`）；
- $O(\log N)$ 二分点查按 `first_key..last_key` 直接定位命中的 1~2 个索引块，读出并验证该块独立 `stored_xxh3` 后块内二分，彻底消除无校验点查盲区。

---

<a id="index-and-overlay"></a>
## 8. 索引链、伴生/离线快照、尾部 Overlay 与独立旁路

### 8.1 采集期增量索引 `INDEX_DELTA`（`0x0050`）与封存总表 `ACQUISITION_MANIFEST`（`0x0051`）

- **`INDEX_DELTA`**：每次 `flush()`（或每累积若干 Shard / 完成 Scan / 取消空 Scan / 追加伴生快照）顺序追加一条紧凑二进制索引增量，携带 `prev_checkpoint_offset`（反向单链表）及自上次检查点以来新增的 `ShardEntry`（`file_offset, total_len, scan_index, group_index, frame_start, frame_count, subchunk_count, valid_rel_off, tail_index_rel_off, tail_index_xxh3`）、`MetaZoneEntry`、`CellIndexBlockEntry`、Scan 状态变更（`EndStatus`, `n_frames`）与新伴生快照偏移。为防止超长扫描拉长链表，每累积 64 条 `INDEX_DELTA` 自动追加一条全量合并快照 `INDEX_CHECKPOINT`（`0x0052`，使 `LIVE_READ` 首次打开与崩溃恢复始终 $O(1)$ 有界跳数！）。
- **`ACQUISITION_MANIFEST`**：`seal()` 或 `seal_with_failure()` 时一次性写出全部 `Region`/`ScanGroup`/`Scan`（含完整排序的 `ShardEntry[]`、`MetaZoneEntry[]`、`CellIndexBlockEntry[]` 及诊断信息）与伴生快照总表。`Superblock.acquisition_seal_xxh3` 记为 `ACQUISITION_MANIFEST` 载荷的 `XXH3-64`（其内部汇总了全部元数据、块与索引校验和，构成原始采集区不可篡改根指纹）。

### 8.2 统一快照 Record `SNAPSHOT_DATA`（`0x0040`）

伴生快照与离线派生快照逐字节同构：载荷包含定长块目录头 + UTF-8 JSON `definition` + 分块/连续二进制数据区（`layers/<name>`、`status`/`layer_status`、`source`/`layer_source`、`coords`）。
- **全层可选压缩与逐块校验**：不仅 `layers`，`status`、`source`（24B `SnapshotSource`）与 `coords` 均支持 `none`/`shuffle_lz4`/`shuffle_zstd`；大快照（> 4 MiB）默认按 2D 瓦片 `[min(H,256), min(W,256)]` 或 1D 块 `[min(P,65536)]` 存储并在快照目录头记录每瓦片 `(rel_offset, stored_len, raw_len, stored_xxh3)`，实现 ROI 局部校验读取。
- **`PointStatus`（`u8`）**：`0=UNPOPULATED, 1=VALID, 2=NOT_DETECTED, 3=INPUT_INVALID, 4=INPUT_NOT_RETAINED, 5=POSITION_INVALID`；**`NOT_DETECTED` 可合法携带 `source_flags bit 0 = 1` 追溯原始 A 波**。
- **`SnapshotSource`（24 字节，8B 对齐）**：`0..7: frame_idx (u64)`, `8..11: scan_index (u32)`, `12..15: stream_local_index (u32)`, `16..17: group_index (u16)`, `18..19: source_flags (u16: bit0 有可追溯波形, bit1 多候选经策略选出, bit2 多来源合成主代表)`, `20..23: reserved (u32=0)`。`source_mode == "per_layer"` 时允许纯计算衍生层显式标注 `has_source = false` 省略 `layer_source`。

### 8.3 尾部扩展追加区 `OVERLAY_ENTRY`（`0x0060`）与同构独立旁路 `OverlaySidecar`

- 每一次离线追加（新建 3D 空间索引 `0x0061` 或新版离线 C 扫快照 `0x0040`）先顺序写出扩展数据 Record，再追加一条 `OVERLAY_ENTRY`（含 `overlay_version u64`, `prev_overlay_offset u64`, `entry_kind u16`, `entry_uuid u8[16]`, `data_record_offset u64`, `data_record_len u64`, `data_xxh3 u64`, `meta_json`），`fsync` 后原子切换 `Superblock` 交替槽推进 `overlay_head_offset` 与 `committed_file_size`（**绝不修改 `acquisition_end_offset` 之前任何字节，也不修改 `acquisition_seal_xxh3`**）。
- **`OverlaySidecar`（`file_role = 2`）**：拥有相同的 8 KiB 双槽 `Superblock`（带 `source_file_uuid`、`acquisition_end_offset = 8192`）+ `ContainerMeta` + 1..N 条 `OVERLAY_ENTRY` 链，与单文件尾部扩展共享同一套编解码与读取代码。

---

<a id="durability-protocol"></a>
## 9. 写入、Flush、SWMR 边写边读与崩溃恢复精确协议

```mermaid
sequenceDiagram
    participant App as "Writer Caller"
    participant W as "uss_core Writer (OS 排他写锁)"
    participant F as "Single .uss File"
    participant R as "LIVE_READ Reader (同/跨进程无锁)"

    App->>W: create_acquisition()
    W->>F: 写 ContainerMeta(8192..) + Superblock[0](seq=1, LIVE_WRITING) + fsync + fsync(dir)
    App->>W: begin_scan() -> append_frames(B)
    Note over W: 前置整批校验 -> 锁外多线程打包 Sub-Chunk & 压缩 & XXH3
    W->>F: 满 2–8 MiB 顺序写 4KiB 对齐 WAVE_SHARD；满 4096 帧写 FRAME_META_ZONE
    App->>W: flush(flags)
    W->>F: 将未满零头封为变长小 Shard/Zone 顺序写盘 + 写 INDEX_DELTA (可选 USS_FLUSH_SYNC 时 fsync)
    W->>F: 原子写 Superblock[slot](seq++, committed_file_size, live_checkpoint_offset)
    R->>F: open(LIVE_READ) / refresh() [完全无锁!]
    F-->>R: 读 Superblock[0/1] 取最高有效 seq 槽 -> 加载新增 INDEX_DELTA -> 并发 pread
    alt 0 帧主动取消
        App->>W: cancel_empty_scan()
        W->>F: 写 INDEX_DELTA(CANCELLED_EMPTY) + fsync + 写 Superblock[slot] + fsync
    else 完成 Scan (N >= 1)
        App->>W: complete_scan(end_status)
        W->>F: 写尾 Shard/Zone + 分块排序 CellIndex + INDEX_DELTA(COMPLETED) + fsync + Superblock[slot] + fsync
    end
    App->>W: seal() [需 n_scans_completed >= 1 且 active == -1]
    W->>F: 写 ACQUISITION_MANIFEST + fsync + 写 Superblock[slot](SEALED, acquisition_end_offset, seal_xxh3) + fsync
    opt 封存后离线追加 3D 索引 / 新版 C 扫快照 (archive_locked == 0)
        App->>W: open_overlay_appender() -> append_overlay(...)
        W->>F: 仅在 EOF 后追加扩展数据 + OVERLAY_ENTRY + fsync + 更新 Superblock[slot](overlay_head_offset) + fsync
    end
```

---

<a id="worked-examples"></a>
## 10. 标准最小样例 JSON Schema 参考（Fixture H / Fixture P）

### 10.1 异构单晶样例 H（`SCAN_DEF` JSON）

3 个异构流组（`W0 u8[4] none`、`W1 u16[3] shuffle_lz4`、`W2 i32[5] shuffle_zstd`）；单流 `K_tile = 1`：

```json
{
  "scan_id": "FIXTURE-H-000",
  "retention_mode": "full_wave",
  "region_refs": [],
  "reinspection_targets": [],
  "chunk_config": { "target_shard_bytes": 4194304, "target_subchunk_bytes": 65536, "meta_zone_frames": 4096, "meta_codec": "none", "strict_invalid_zero": false },
  "position": { "mode": "CARTESIAN_2D_F64", "crs_ref": "fixture_h_uvw_mm", "length_unit": "mm", "default_sync_level": 1, "per_frame_sync_level": false },
  "cell_coord": { "enabled": false },
  "aux_columns": [],
  "surface_geometry": null,
  "groups": [
    {
      "group_index": 0, "name": "W0", "signal_kind": "single_element", "k_count": 1, "k_tile": 1, "codec": "none", "codec_params": {},
      "signal_descriptor": {
        "dtype": "u8", "adc_effective_bits": 8, "adc_bit_alignment": "lsb", "adc_signed": false,
        "amplitude_scale_mode": "linear", "raw_zero_offset": 128.0, "amplitude_scale": 1.0,
        "amplitude_unit": "raw_counts", "saturation_min_val": 0.0, "saturation_max_val": 255.0,
        "signal_representation": "raw_rf", "sample_count": 4, "sample_interval_ns": 10.0, "start_delay_ns": 0.0, "time_zero_ref": "trigger"
      },
      "streams": [{ "stream_id": "W0", "local_index": 0, "event_id": "E0", "rx_probe_id": "P0", "rx_channel_id": 0 }]
    },
    {
      "group_index": 1, "name": "W1", "signal_kind": "single_element", "k_count": 1, "k_tile": 1, "codec": "shuffle_lz4", "codec_params": {},
      "signal_descriptor": {
        "dtype": "u16", "adc_effective_bits": 16, "adc_bit_alignment": "lsb", "adc_signed": false,
        "amplitude_scale_mode": "linear", "raw_zero_offset": 0.0, "amplitude_scale": 1.0,
        "amplitude_unit": "raw_counts", "saturation_min_val": 0.0, "saturation_max_val": 65535.0,
        "signal_representation": "rectified_full", "sample_count": 3, "sample_interval_ns": 10.0, "start_delay_ns": 0.0, "time_zero_ref": "trigger"
      },
      "streams": [{ "stream_id": "W1", "local_index": 0, "event_id": "E1", "rx_probe_id": "P1", "rx_channel_id": 1 }]
    },
    {
      "group_index": 2, "name": "W2", "signal_kind": "single_element", "k_count": 1, "k_tile": 1, "codec": "shuffle_zstd", "codec_params": { "level": 3 },
      "signal_descriptor": {
        "dtype": "i32", "adc_effective_bits": 32, "adc_bit_alignment": "lsb", "adc_signed": true,
        "amplitude_scale_mode": "linear", "raw_zero_offset": 0.0, "amplitude_scale": 1.0,
        "amplitude_unit": "raw_counts", "saturation_min_val": -2147483648.0, "saturation_max_val": 2147483647.0,
        "signal_representation": "raw_rf", "sample_count": 5, "sample_interval_ns": 10.0, "start_delay_ns": 0.0, "time_zero_ref": "trigger"
      },
      "streams": [{ "stream_id": "W2", "local_index": 0, "event_id": "E2", "rx_probe_id": "P2", "rx_channel_id": 2 }]
    }
  ],
  "mode_schema": {
    "probes": [{ "probe_id": "P0", "name": "Probe 0" }, { "probe_id": "P1", "name": "Probe 1" }, { "probe_id": "P2", "name": "Probe 2" }],
    "events": [{ "event_id": "E0", "tx_probe_id": "P0", "tx_channel_id": 0 }, { "event_id": "E1", "tx_probe_id": "P1", "tx_channel_id": 1 }, { "event_id": "E2", "tx_probe_id": "P2", "tx_channel_id": 2 }],
    "physics": {}
  },
  "vendor_extensions": []
}
```

### 10.2 常规相控阵样例 P（`SCAN_DEF` JSON）

1 个 PA 声束集流组（`K_0 = 3`, `K_tile = 3`, `S_0 = 8`, `u16`, `shuffle_lz4`）；2 帧共用 `ENCODER_I64`（含逐轴掩码）+ `CellCoord` + `nullable` 理论坐标、`interface_tof_ns` 与 `pass_index` 列：

```json
{
  "scan_id": "FIXTURE-P-000",
  "retention_mode": "full_wave",
  "region_refs": ["REG-P-DEMO"],
  "reinspection_targets": [],
  "chunk_config": { "target_shard_bytes": 4194304, "target_subchunk_bytes": 65536, "meta_zone_frames": 4096, "meta_codec": "shuffle_lz4", "strict_invalid_zero": false },
  "position": {
    "mode": "ENCODER_I64", "crs_ref": "workpiece_uvw_mm", "default_sync_level": 1, "per_frame_sync_level": false,
    "encoder_axes": [
      { "name": "U", "counts_per_unit": 100.0, "unit": "mm", "zero_offset_counts": 0 },
      { "name": "V", "counts_per_unit": 100.0, "unit": "mm", "zero_offset_counts": 0 }
    ]
  },
  "cell_coord": { "enabled": true, "dims": 2, "axis_names": ["U", "V"], "origin": [0.0, 0.0], "step": [1.0, 1.0], "unit": "mm", "crs_ref": "workpiece_uvw_mm" },
  "aux_columns": [
    { "name": "nominal_uv_mm",    "semantic_role": "nominal_position", "dtype": "f64", "components": 2, "unit": "mm",    "nullable": true },
    { "name": "interface_tof_ns", "semantic_role": "interface_tof_ns", "dtype": "f32", "components": 1, "unit": "ns",    "nullable": true },
    { "name": "pass_index",       "semantic_role": "pass_index",       "dtype": "u16", "components": 1, "unit": "count", "nullable": false }
  ],
  "surface_geometry": { "type": "plane", "origin_mm": [0.0, 0.0, 0.0], "normal": [0.0, 0.0, 1.0], "nominal_thickness_mm": 20.0, "crs_ref": "workpiece_uvw_mm" },
  "groups": [
    {
      "group_index": 0, "name": "pa_beams", "signal_kind": "synthesized_beam", "k_count": 3, "k_tile": 3, "codec": "shuffle_lz4", "codec_params": {},
      "signal_descriptor": {
        "dtype": "u16", "adc_effective_bits": 12, "adc_bit_alignment": "lsb", "adc_signed": false,
        "amplitude_scale_mode": "linear", "raw_zero_offset": 2048.0, "amplitude_scale": 0.048828125, "full_scale_raw": 4095.0,
        "amplitude_unit": "percent_fsh", "saturation_min_val": 0.0, "saturation_max_val": 4095.0,
        "signal_representation": "raw_rf", "sample_count": 8, "sample_interval_ns": 20.0, "adc_sample_rate_hz": 50000000,
        "compression_mode": "none", "start_delay_ns": 500.0, "time_zero_ref": "surface_interface"
      },
      "streams": [
        { "stream_id": "b0", "beam_id": 0, "local_index": 0, "event_id": "E0", "rx_focal_law_id": "L0" },
        { "stream_id": "b1", "beam_id": 1, "local_index": 1, "event_id": "E1", "rx_focal_law_id": "L1" },
        { "stream_id": "b2", "beam_id": 2, "local_index": 2, "event_id": "E2", "rx_focal_law_id": "L2" }
      ]
    }
  ],
  "mode_schema": {
    "array_probes": [{ "probe_id": "PA64", "name": "5L64-A12", "element_count": 64, "topology": "linear_1d", "origin_convention": "element_0_center", "pitch_mm": 0.6 }],
    "focal_laws": [
      { "law_id": "L0", "law_index": 0, "tx_probe_id": "PA64", "rx_probe_id": "PA64", "tx_elements": [0,1,2,3], "tx_delays_ns": [0,0,0,0], "rx_elements": [0,1,2,3], "rx_delays_ns": [0,0,0,0], "wedge_delay_one_way_ns": 4200.0, "refracted_angle_deg": 0.0, "u_exit_offset_mm": 0.0, "v_exit_offset_mm": 0.0, "focal_type": "unfocused", "wave_mode": "L" },
      { "law_id": "L1", "law_index": 1, "tx_probe_id": "PA64", "rx_probe_id": "PA64", "tx_elements": [4,5,6,7], "tx_delays_ns": [0,10,20,30], "rx_elements": [4,5,6,7], "rx_delays_ns": [0,10,20,30], "wedge_delay_one_way_ns": 4250.0, "refracted_angle_deg": 15.0, "u_exit_offset_mm": 2.4, "v_exit_offset_mm": 0.0, "focal_type": "true_depth", "focal_depth_mm": 15.0, "wave_mode": "L" },
      { "law_id": "L2", "law_index": 2, "tx_probe_id": "PA64", "rx_probe_id": "PA64", "tx_elements": [8,9,10,11], "tx_delays_ns": [0,20,40,60], "rx_elements": [8,9,10,11], "rx_delays_ns": [0,20,40,60], "wedge_delay_one_way_ns": 4320.0, "refracted_angle_deg": 30.0, "u_exit_offset_mm": 4.8, "v_exit_offset_mm": 0.0, "focal_type": "true_depth", "focal_depth_mm": 15.0, "wave_mode": "L" }
    ],
    "events": [{ "event_id": "E0", "tx_focal_law_id": "L0" }, { "event_id": "E1", "tx_focal_law_id": "L1" }, { "event_id": "E2", "tx_focal_law_id": "L2" }],
    "physics": {
      "coupling": { "coupling_mode": "immersion", "couplant": "Water", "water_velocity_m_s": 1480.0, "nominal_water_path_mm": 25.0 },
      "specimen_and_calibration": { "material_name": "Carbon Steel", "longitudinal_velocity_m_s": 5900.0, "shear_velocity_m_s": 3240.0 }
    }
  },
  "vendor_extensions": []
}
```
