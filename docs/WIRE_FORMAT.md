# USS 原生单文件二进制格式规范（Wire Format 1.0-draft）

状态：`1.0-draft`，尚未证明互操作或冻结。逻辑语义归 [DATA_SPEC.md](DATA_SPEC.md)，调用语义归 [SDK_CONTRACT.md](SDK_CONTRACT.md)。[D-20/21](DECISION_DIRECTIONS.md#pattern-wire) 未定：§5.1、§6.4 和 §8.1 对应部分只约束边界，不是完整编码，不能据此固化旧模式枚举或忽略质量。

本格式综合吸收了 **LMDB（双槽 4 KiB 元页）**、**MCAP（顺序追加单文件）**、**Zarr v3 / Blosc2（两级 Shard + Sub-Chunk + 哨兵省略）**、**Parquet / Vortex（Zone Map 剪枝）**、**Vulkan Compute / `nvCOMP` + GDS（4 KiB / 16B / `uint32` / `std430` 原生对齐）** 以及 **Open NDE `.nde`（`(U,V,W)` 坐标系与轴自描述）** 的成熟机制。

---

## 目录

1. [全局编码与安全解析硬规](#global-rules)
2. [双槽 4 KiB `Superblock`（偏移 `0x0000` / `0x1000`）](#superblock)
3. [通用 Record 信封头与 Record 类型表](#record-envelope)
4. [双区文件布局与元数据 JSON Records](#metadata-records)
5. [Scan 公共定义与 Pattern（SingleProbe / PhasedArray）](#scan-schemas)
6. [两级波形 Shard、16B Sub-Chunk、`uint32` 位图与内置编解码](#waveform-shards)
7. [`FrameMeta` Zone（确定性打包 + Zone Map）与分块 `CellIndex`](#frame-meta)
8. [采集目录根与分页索引、尾部 Overlay 与独立旁路](#index-and-overlay)
9. [写入、Flush、SWMR 边写边读与崩溃恢复精确协议](#durability-protocol)
10. [标准最小样例（Fixture H / Fixture P）](#worked-examples)

---

<a id="global-rules"></a>
## 1. 全局编码与安全解析硬规

1. **显式小端（Little-Endian）**：全格式所有整型与 IEEE-754 浮点均为小端编码；字段位置以字节表为准，不序列化编译器隐式 padding；紧跟变长字节的标量按小端字节读取，不假设地址自然对齐，写端将 `reserved*` 字段置 `0`；校验范围以各表为准。
2. **唯一校验算法（`XXH3-64`）**：全格式所有 64 位校验和均为无种子（`seed = 0`）标准 `XXH3_64bits(bytes, len)`；空字节常量 `XXH3_EMPTY_64 = 0x2D06800538D394C2ULL`。
3. **UTF-8 JSON 元数据**：元数据 JSON 均为无 BOM 的 RFC 8259 UTF-8 字节流；解析器必须拒绝重复键并强制施加上限（单条 JSON Record 默认 `<= 64 MiB`、嵌套深度 `<= 64`）。
4. **防越界与内存安全硬规（零解析器崩溃）**：
   - 绝对偏移及长度计算使用受检 64 位运算；磁盘字段以各表位宽为准（如子块相对偏移是 `u32`）。写入时拒绝不可表示的值，不得截断；读端在任何读盘或指针偏移计算前**必须使用防溢出校验**：`offset <= limit && len <= limit - offset`（其中 `limit = superblock.committed_file_size`）；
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
| `64` | `8` | `optional_features` | `u64` | 可选提示位（`bit 0`: workpiece/run、`bit 1`: regions、`bit 2`: scan_groups、`bit 3`: companion_snapshots、`bit 4`: overlay_tail、`bit 5`: vendor_extensions、`bit 6`: 旁路声明目标 seal，含摘要值恰为零的情形） |
| `72` | `8` | `committed_file_size` | `u64` | 当前逻辑已提交文件末尾绝对偏移（`>= 8192`），读者严禁越过此边界读取 |
| `80` | `8` | `acquisition_end_offset` | `u64` | `LIVE_WRITING` 为 `0`；封存后永久锁定原始采集区 `[8192 .. acquisition_end_offset)`（`OverlaySidecar` 恒为 `8192`） |
| `88` | `8` | `acquisition_seal_xxh3` | `u64` | 主文件封存时为 Manifest **96B 载荷**的 XXH3-64，通过目录摘要间接绑定可达对象；封存后不变，采集期为 `0`。旁路可记录目标主文件指纹供配对核对 |
| `96` | `8` | `manifest_offset` | `u64` | 封存后指向 `AcquisitionManifest` Record 偏移；`LIVE_WRITING` 或 `OverlaySidecar` 为 `0` |
| `104` | `8` | `live_root_offset` | `u64` | 主文件采集期指向本次提交的 `ACQUISITION_ROOT`（含初始空目录）；封存后及旁路为 `0` |
| `112` | `8` | `overlay_head_offset` | `u64` | 尾部/旁路扩展链最新 `OverlayEntry` Record 偏移（反向单链表，按 `prev_overlay_offset` 回溯全部版本）；无则 `0` |
| `120` | `8` | `container_meta_offset` | `u64` | `ContainerMeta` Record 偏移（`>= 8192`） |
| `128` | `4` | `n_regions` | `u32` | 已提交 `Region` 数量 |
| `132` | `4` | `n_scan_groups` | `u32` | 已提交 `ScanGroup` 数量 |
| `136` | `4` | `n_scans_created` | `u32` | 已创建 Scan 总数（含 `CANCELLED_EMPTY`） |
| `140` | `4` | `n_scans_completed` | `u32` | 存储状态为 `COMPLETED`（`N >= 1`）的 Scan 数，不限于 `EndStatus == NORMAL_COMPLETE`；`file_role==1 && state==SEALED` 时必须 `>= 1` |
| `144` | `4` | `active_scan_index` | `i32` | 当前活动 Scan 序号；无活动 Scan 或 `SEALED` 时为 `-1` |
| `148` | `4` | `n_companion_snapshots` | `u32` | 原始采集区内伴生快照数 |
| `152` | `4` | `n_overlay_entries` | `u32` | 尾部或旁路已提交扩展对象数（`OverlaySidecar` 封存时须 `>= 1`） |
| `156` | `4` | `failure_error_code` | `i32` | `SEALED_WITH_FAILURE` 对应 C ABI 错误码（正常为 `0`） |
| `160` | `8` | `created_utc_ns` | `i64` | 文件创建 UTC Unix 纳秒时间戳（不可用写 `0`） |
| `168` | `8` | `committed_utc_ns` | `i64` | 本次提交 UTC Unix 纳秒时间戳 |
| `176` | `32` | `writer_sdk_version` | `UTF-8[32]` | 信息性写入 SDK SemVer（`NULLPAD`，不参与兼容判定） |
| `208` | `8` | `live_root_xxh3` | `u64` | `live_root_offset != 0` 时为该根载荷的 `XXH3-64`，否则为 `0` |
| `216` | `8` | `overlay_head_xxh3` | `u64` | 头节点载荷的期望 XXH3；无头节点时为 `0` |
| `224` | `24` | `reserved1` | `u8[24]` | 恒为 `0` |
| `248` | `8` | `record_xxh3` | `u64` | 前 `248` 字节（`[0..248)`）的 `XXH3-64` |
| `256` | `3840` | `padding_zero` | `u8[3840]` | 恒为 `0x00`（单槽占满 4096 字节单页） |

**权威槽裁决与打开门禁**：
1. 读取 Slot 0 与 Slot 1，分别校验 `magic == "USSF0001"`、`commit_seq >= 1`、`record_xxh3` 与 `8192 <= committed_file_size <= physical_file_size` 及槽位与序号匹配；取有效槽中 `commit_seq` 最大者；双槽均无效报 `USS_ERR_CORRUPT_HEADER`。
2. 校验 `format_major == 1`、`(required_features & ~SUPPORTED_REQUIRED_MASK) == 0`、`file_role ∈ {1, 2}`（角色 2 须 `source_file_uuid` 非全 0）。
3. 核对打开意图：普通 `open` 拒绝 `lifecycle_state == LIVE_WRITING`；`USS_OPEN_LIVE_READ` 允许 `LIVE_WRITING` 及已封存；`USS_OPEN_RECOVER_READONLY` 允许所有状态。

---

<a id="record-envelope"></a>
## 3. 通用 Record 信封头与 Record 类型表

从偏移 `8192` 起，文件内一切数据均以顺序追加的 **Record** 存放；每条 Record 由固定 **32 字节 `RecordHeader`** 开头，后接 `payload_len` 字节载荷（普通 Record 尾补零至 8B，`flags bit 1` 置位时补至 4096B；填充不计入 `payload_len` 或 `payload_xxh3`）：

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
| `0x0050` | `ACQUISITION_ROOT` | 原始区（采集期） | 定长提交根，直接定位本提交的完整逻辑目录 |
| `0x0051` | `ACQUISITION_MANIFEST` | 原始区末尾 | 与采集根同布局；封存时绑定最终目录，不内嵌全量数组 |
| `0x0052` | `INDEX_PAGE` | 原始区 | 不可变目录页，叶页存条目，分支页存子树上界与引用 |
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
## 5. Scan 公共定义与 Pattern（`SingleProbe 1.0` / `PhasedArray 1.0`）

### 5.1 `SCAN_DEF` Record（`0x0020`）与读取顺序

按 [PAT-01](DATA_SPEC.md#pat-01) 先解析公共定义，再尝试解释专属部分。原先 `mode_type` 封闭枚举与根 `mode_mask` 的联合准入规则已撤销。以下沿用 24B 前缀作为草案工作布局；Pattern 身份的具体编码和定义分界见 [D-20](DECISION_DIRECTIONS.md#pattern-wire)，不得假定仅靠一个 `u16` 能标识全部 Pattern。

- `0..3: scan_index (u32)`、`4..5: 原模式字段，待定`、`6..7: schema_major (u16)`、`8..9: schema_minor (u16)`、`10..11: reserved (u16=0)`、`12..15: json_len (u32)`、`16..23: def_xxh3 (u64)`，后接 `json_len` 字节 JSON。版本相对于显式 Pattern 标识解释，不用于决定公共波形字节如何解码。
- `scan_id` 须非空且全文件（含 `CANCELLED_EMPTY`）唯一；`region_refs[]` 可为空。`reinspection_targets[]` 各项含 `target_scan_id`、`target_scan_index`、可选 `target_region_id`、`target_file_uuid` 和 `reason`。文件内目标的 index 须 `< scan_index`、与 ID 相符且非 `CANCELLED_EMPTY`；指定区域须存在。跨文件只保存目标 UUID 与标识（index 可空），不在当前文件解析外部对象。
- `payload_len == 24 + json_len`；`def_xxh3` 只校验实际 JSON 字节，不重排键或重新序列化。打开按 §2 和 §8.1 检查入口，不扫描定义。访问 Scan 时先验信封、长度、摘要、JSON 安全限制和公共约束；缺 Pattern 或不支持其版本时仍可读公共数据和原定义，不能声称专属校验通过。未知公共必需编码与数据损坏按 [ID-01](DATA_SPEC.md#id-01) 分报。
- 全波公共定义必须能独立取到 `scan_id`、逻辑组与流表、`SignalDescriptor` 和流级起点覆盖、位置/格坐标/附加列声明以及质量与原报告的绑定。组的逻辑轴固定为 `frame, stream, sample`，长度分别取所选根的 `n_frames`、组的 `k_count` 和 `signal_descriptor.sample_count`，不另存重复长度。组号、流号与逻辑下标不依赖 `signal_kind`、聚焦法则或物理块序。专属约束见 §5.3。
- `K_tile`、目标块长、codec 偏好、严格输入检查等是写入策略，不是采集事实。实际编码和边界按 §6–8 的记录解析，不以创建时的目标大小或默认策略反推。

<a id="signal-descriptor"></a>
### 5.2 `SignalDescriptor` 公共解释核

| 字段 | 必填 | 精确语义与防歧义规则 |
|---|---|---|
| `dtype` | 是 | `"i8"\|"u8"\|"i16"\|"u16"\|"i32"\|"u32"\|"f32"`（拒 `f64` 与复数） |
| `adc_effective_bits` | 是 | `u8`（整型 `1..container_bits`；`f32` 写 `0`） |
| `adc_bit_alignment` | 是 | 整型 `"lsb"` 或 `"msb"`；先抽取低位或高位的 `adc_effective_bits` 个 bit，`adc_signed=true` 时将抽取结果按该位宽作二补码符号扩展，否则作无符号数。再用 `raw_aligned` 判断触限及换算标度；未用位不进入物理量，原始样本仍逐位保留。`f32` 为 `"none"`，直接取浮点值 |
| `adc_signed` | 是 | `bool` |
| `amplitude_scale_mode` | 是 | `"linear"`（`phys = (raw_aligned - raw_zero_offset) * amplitude_scale`）或 `"log_db"`（`phys_db = (raw_aligned - raw_zero_offset) * amplitude_scale + ref_db`；仅当 `signal_representation == "log_db"` 时允许且必须选用 `"log_db"`，消除双字段冲突） |
| `raw_zero_offset` / `amplitude_scale` | 是 | `f64`（`amplitude_scale != 0`，允许负值表达反相） |
| `ref_db` / `full_scale_raw` | 条件 | `"log_db"` 必填 `ref_db`（`0 dB` 对应物理基准）；可选 `full_scale_raw`（用于 `%FSH` 满量程归一化换算） |
| `amplitude_unit` | 是 | `"percent_fsh"` / `"volt"` / `"raw_counts"` / `"dB"` 等。已知码值但无物理幅度标定可用 `raw_counts`；不得以默认比例冒充伏特或满屏百分比 |
| `saturation_min_val` / `saturation_max_val` | 否 | 标度前数值域的有限 `f64`；两侧各自可省略或为 `null`（该侧未知），同时给出须 `min ≤ max`。仅作[数值触限](DATA_SPEC.md#qual-01)阈值，不编码设备过载报告 |
| `signal_representation` | 是 | `"raw_rf"` \| `"rectified_full"` \| `"rectified_pos"` \| `"rectified_neg_positive"` \| `"rectified_neg_signed"` \| `"analytic_envelope"` \| `"log_db"` |
| `sample_count` (`S_g`) | 是 | `u32`（`>= 1`；若 `compression_mode == "min_max"` 则必须为偶数） |
| `sample_interval_ns` | 是 | `f64`（`> 0`；常规模式为相邻样点时间步长；`compression_mode == "min_max"` 时明确定义为**每个 `(min, max)` 压缩时间窗的总宽度**，且偶下标 `2i` 恒为窗内 `min`、奇下标 `2i+1` 恒为窗内 `max`） |
| `adc_sample_rate_hz` / `compression_mode` | 条件 | 前者 `u64` 或 `null`，不能代替保存点步长；后者 `"none"\|"decimation"\|"peak_hold"\|"min_max"`，启用硬件处理时必填，与磁盘无损 codec 无关。时间窗不能明确时不得猜测，见 [D-22](DECISION_DIRECTIONS.md#pattern-wire) |
| `start_delay_ns` / `time_zero_ref` | 是 | `f64` 与 `"trigger"\|"surface_interface"\|"wedge_exit"\|"calibrated_zero"`。`start_delay_ns_override` 只替代起点，不替代参考。已知相对界面轴时可缺触发到界面的换算量，见 [WAV-01](DATA_SPEC.md#wav-01) |

### 5.3 内置 Pattern 的专属约束及可选物理表

下面的 `streams[q]` 是对公共流表的专属解释。`stream_id`、`local_index` 和起点覆盖值只定义一次；没有相应解释器的读端不必识别 `event_id`、`beam_id` 或阵元映射才能定位样本。

1. **`SingleProbe 1.0`**：
   - `probes[]`: `[{probe_id, name}]`；`events[]`: `[{event_id, tx_probe_id, tx_channel_id}]`；
   - `groups[g].signal_kind == "single_element"`（流组级单一真理源），`streams[q]`: `{stream_id, local_index (==q), event_id, rx_probe_id, rx_channel_id, start_delay_ns_override?, gain_db_override?, gain_override_mode? ("absolute"|"delta")}`（仅当对应 `pulser_receiver` 存在基准总增益时允许 `"delta"`）。
2. **`PhasedArray 1.0`**：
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
- `0..3`: `rel_offset (u32)`（相对 `shard_offset` 偏移，16B 对齐；**全缺失块哨兵 = `0`**）
- `4..7`: `stored_len (u32)`（压缩磁盘字节长；**全缺失块哨兵 = `0`**）
- `8..11`: `raw_len (u32)`（解压后未压缩精确字节长 `= k_count * frame_count * S_g * elem_size`）
- `12..15`: `frame_offset_in_shard (u32)`（相对 `shard.frame_start` 的帧偏移）
- `16..19`: `frame_count (u32)`（本 Sub-Chunk 帧数 `F_sub`）
- `20..23`: `k_packed (u32)`（低 16 位 `k_start = k_packed & 0xFFFF`，高 16 位 `k_count = k_packed >> 16`）
- `24..27`: `stored_xxh3_lo (u32)`（`XXH3-64` 低 32 位；空块为 `0`）
- `28..31`: `stored_xxh3_hi (u32)`（`XXH3-64` 高 32 位；空块为 `0`）

### 6.2 Sub-Chunk 块内数据排布与空块省略

- **块内束主序 `[K_tile, F_sub, S_g]`**：每个 Sub-Chunk 未压缩字节按局部流 `q' ∈ [0, k_count)` 为最外维、局部帧 `f' ∈ [0, frame_count)` 为中维、样本 `s ∈ [0, S_g)` 为最内维连续排布。显式缺失槽位（`valid == 0`）样本一律零填充。
- **全缺失块哨兵（Zarr v3 启发）**：若某 Sub-Chunk 内全部 `(k_count × frame_count)` 槽位的 `valid == 0`，写入端不写其压缩载荷，直接将 `SubChunkEntry` 的 `rel_offset = 0, stored_len = 0, stored_xxh3 = 0`（保留逻辑 `raw_len`/`frame_offset`/`k_packed`）。读端须先核 Shard 位图、尾表及该矩形全缺失；命中哨兵只跳过**子块载荷** I/O 与解压，直接零填充对应目标区。
- 所有条目的逻辑矩形须无重叠、无缺口铺满该 Shard 的 `[frame_count,K_g]`，条目的实际 `k_count`、帧数均须大于 0。非哨兵的物理区间须互不重叠、完全位于 `[shard_offset+64, shard_offset+V_off)`；`V_off`、`T_off`、位图和尾表总长须与 §6.1 一致再读。已留存的全零波不能用哨兵省略。
- **默认分块参数〔参考〕**：外层 Shard 目标未压缩 `2–8 MiB`；`K_tile` 在 `K_g <= 16` 时默认等于 `K_g`，`K_g > 16` 时默认 `16`（或 `32`）；内层 Sub-Chunk 未压缩目标为 **`shuffle_lz4`: `32–64 KiB`**（适配 Vulkan 48–64 KiB Shared Memory）、**`shuffle_zstd`: `128–512 KiB`**，同 Shard 内各子块大小尽量均匀（单 Sub-Chunk 上限 `16 MiB` 以兼容 `nvCOMP`）。

### 6.3 内置无损编解码精确格式（零私有封装头）

| `codec_id` | 名称 | 精确磁盘载荷格式 | CPU / GPU 适配定位 |
|---:|---|---|---|
| `0` | `none` | 原始小端 `[K_tile, F_sub, S_g]` 字节 | 不需解压的对照基线 |
| `1` | `shuffle_lz4` | 按 `elem_size` 执行 Byte-Shuffle（`1` 为恒等）→ **原生 raw LZ4 block**（`LZ4_compress_default`，无任何 frame/大端头；`raw_len` 由 `SubChunkEntry` 提供） | **Vulkan 优先主力 GPU 直通编码**（32–64 KiB 驻留 LDS）+ CUDA `nvCOMP` + CPU `liblz4` 三端通吃 |
| `2` | `shuffle_zstd` | 按 `elem_size` 执行 Byte-Shuffle → **单帧标准 RFC 8878 Zstd**（`ZSTD_compress`，帧头携带精确 `Frame_Content_Size == raw_len`，默认 level `1–3`） | 高压缩比归档 / CPU 多核解压 + CUDA `nvCOMP` |
| `3` | `shuffle_gdeflate` *(预留)* | Byte-Shuffle → 64 KiB tile 32-lane GDeflate（Batch 4 按需启用） | 跨厂商 Vulkan `vkdeflate` / N 卡 `VK_NV_memory_decompression` / CUDA `nvCOMP` |

同一 codec 也适用于非波形块。对 `n` 个宽 `e` 的小端存储单元，shuffle 精确定义为 `out[j*n+i] = raw[i*e+j]`（`i<n, j<e`）。波形和快照数值/坐标以**单个标量**为单元；`FrameMeta` 以完整 `row_size`（含尾填充）、Cell 与来源各以 24B 一条、状态以 1B 为单元。头、压缩块外对齐及校验字不参加。`none` 不 shuffle，`stored_len == raw_len`；1/2 不用字典，分别恰为一个 raw LZ4 block / 一个 RFC 8878 frame，不带私有头或串接帧。先核存储摘要；按 `stored_len` 取完整块，解码必须恰得声明且由形状推导的 `raw_len`，再反 shuffle。

<a id="quality-wire"></a>
### 6.4 整波留存位与质量关联〔编码待定〕

§6.1–6.3 的 `valid` 只表示留存。**包括 `UNUSABLE` 在内的任何完整波都不能写成空块哨兵**；不占用位图高尾位、样本未用位或 `SubChunkEntry` 字段来夹带质量。按 [QUAL-01](DATA_SPEC.md#qual-01) 由公共定义定位对应质量、设备原报告及作用范围；不得以有无位置或 FrameMeta Zone 决定能否记录质量。

上述表只给出波形与位图布局。质量及原报告的物理承载、目录引用、覆盖和摘要尚待 [D-21](DECISION_DIRECTIONS.md#pattern-wire)；须能从同一提交根验证其绑定、范围和数据。不可把无法解析或已损坏的关联降为“未报告”。

---

<a id="frame-meta"></a>
## 7. `FrameMeta` Zone（确定性打包 + Zone Map）与分块 `CellIndex`

### 7.1 `FrameMetaRow` 确定性打包算法（彻底消除歧义）

`ENCODER_I64` 须有 1..8 个轴，`phys = (raw - zero_offset_counts) / counts_per_unit`（分母非零）。`default_sync_level` 和逐帧覆盖值同域：`0=UNAVAILABLE`、`1=HARDWARE_SYNCHRONIZED`、`2=STEP_AND_SHOOT_VERIFIED`、`3=SOFTWARE_TIMESTAMP_PAIRED`。

仅按 `Scan.definition` 启用的字段收集成员列表：
1. **按标量元素自然对齐分 4 个桶**：`8B` 桶（`i64/u64/f64` 标量或定长数组）→ `4B` 桶（`i32/u32/f32`）→ `2B` 桶（`i16/u16`）→ `1B` 桶（`i8/u8` 及位掩码数组）。
2. **每个桶内固定先排内置字段（按下方固定序），再排 `aux_columns[]`（按数组声明下标序）**：
   - `8B` 桶内置序：`pos_enc[n_axes]`（`ENCODER_I64`）| `pos_x, pos_y[, pos_z[, pos_r0..r2 | pos_qx..qw]]`（笛卡尔/姿态）→ 再排 `8B` `aux_columns`；
   - `4B` 桶内置序：`cell_coord[dims]` → 再排 `4B` `aux_columns`；
   - `2B` 桶：按 `aux_columns` 声明序；
   - `1B` 桶内置序：`pos_valid (u8)` → `pos_axis_valid_mask (u8, 仅 ENCODER_I64)` → `sync_level (u8, 仅 per_frame_sync_level)` → `cell_valid (u8)` → `aux_valid_mask[ceil(N_nullable/8)]`（LSB-first，高尾部位清零）→ 再排 `1B` `aux_columns`。
3. **尾部补零至 8 字节倍数**；若启用字段集合为空（`row_size == 0`），则**该 Scan 不写出 `FRAME_META_ZONE` Record**。
4. 标准 `aux_columns.semantic_role`：`timestamp_utc_ns` / `timestamp_mono_ns` / `source_trigger_id` / `interface_tof_ns`（取代旧特例字段，天然支持 `f32`/`f64` 与 `nullable: true`）/ `nominal_position` / `scan_velocity` / `region_index` / `pass_index` / `scan_direction` / `custom`。

`cell_coord.dims` 为 1..3；附加列为 `i8/u8/i16/u16/i32/u32/i64/u64/f32/f64`、1..16 个同型分量。`aux_valid_mask` 按 **nullable 列的声明子序**编号，每列一位而非每分量一位；空列各分量、无效格坐标及行尾填充均写零。`pos_valid` 仅在位置非 `NONE` 时存在，`cell_valid` 仅在启用格坐标时存在。P 样例的位掩码因此只描述 `nominal_uv_mm` 和 `interface_tof_ns` 两列。

### 7.2 `FRAME_META_ZONE`（`0x0031`）与索引项 `MetaZoneEntry`（112 字节，含 Zone Map）

- 每个 `FRAME_META_ZONE` 载荷为 16B 内头（`scan_index u32`, `codec_id u8`, `reserved u8[3]`, `frame_start u64`）+ 压缩/未压缩 `FrameMetaRow[frame_count]`（默认 `4096` 帧/Zone，`flush()` 零头封变长小 Zone；可选 `none`/`shuffle_lz4`/`shuffle_zstd`）。
- 索引条目 **`MetaZoneEntry`（112 字节，8B 对齐）**：`file_offset (u64)`, `stored_len (u32)`, `raw_len (u32)`, `frame_start (u64)`, `frame_count (u32)`, `flags_and_codec (u32: low 8b codec; bit8 has_ts, bit9 has_bbox, bit10 has_cell)`, `stored_xxh3 (u64)`, `ts_min_ns (i64)`, `ts_max_ns (i64)`, `pos_bbox_min (f32[3])`（向下舍入保守下界）, `pos_bbox_max (f32[3])`（向上舍入保守上界）, `cell_min (i32[3])`, `cell_max (i32[3])`, `pos_valid_count (u32)`, `cell_valid_count (u32)`。

`file_offset` 指 Record 起点；`payload_len = 16 + stored_len`，`raw_len = frame_count * row_size`；`stored_xxh3` 仅覆盖内头后的 `stored_len` 字节，信封摘要覆盖内头和这些字节。索引、内头、Scan 定义的身份与 codec 不相符即报错。

Zone Map 是剪枝提示，不能改变结果。`has_ts` 只用于唯一 `timestamp_utc_ns` 的 `i64[1]` 非空值，不混用单调钟；`has_bbox` 仅用于本 Scan 原 CRS 和长度单位下可直接确定的三维平移分量（3D 笛卡尔或姿态），不从未映射的编码轴、二维缺轴推断 Z。`has_cell` 仅统计 `cell_valid=1`，缺轴补零。各统计只包含对应有效观测，范围为闭区间，计数按行；无有效值、无法形成有限保守界或统计不适用时清对应标志并将范围写零。读者只可对同域且要求该值有效的谓词剪枝；若查询包括缺失值或域不匹配，不得借此排除整区。

### 7.3 分块逐块校验 `CellIndex`（`CELL_INDEX_BLOCK`，`0x0032`）

仅当 `cell_coord.enabled == true` 且存在至少 1 帧 `cell_valid == 1` 时，于 `complete_scan()` 经有界内存外排按 `(c0, c1, c2, frame_idx)` 字典升序分块写出（每块至多 `16384` 条 `CellIndexEntry` 24B：`c0 i32, c1 i32, c2 i32, reserved u32=0, frame_idx u64`，支持 `none`/`shuffle_lz4`/`shuffle_zstd`）：
- 每个 `CELL_INDEX_BLOCK` 无内头，`payload` 就是存储块；codec 取目录叶项。`raw_len = 24 * entry_count`，`payload_xxh3` 只覆盖存储块。全验核对全局排序、实际首末键、帧号 `< n_frames`，以及与 `cell_valid=1` 帧及其格坐标一一对应；
- 每块在[采集目录](#acquisition-directory)中有一个 `CELL` 条目；不要求打开文件时加载块表；
- 二分定位首个 `last_key >= key` 的候选块，依次读取并校验，直至 `first_key > key`。同一格可跨任意多个块，必须返回全部命中；对数复杂度只指定位，不含枚举结果。启用格坐标且已完成构建但无有效格时返回空集，不等于未完成 Scan 的索引尚未构建。

---

<a id="index-and-overlay"></a>
## 8. 采集目录、伴生/离线快照、尾部 Overlay 与独立旁路

<a id="acquisition-directory"></a>
### 8.1 采集目录：定长根 → 有序页 → 对象

按 [ADR-0026](decisions/0026-paged-acquisition-directory.md)，每个提交根描述**完整状态**。写者先追加对象，再自叶向根写变化页（未变子树复用旧偏移），写定长根，最后发布槽。没有 Delta 前驱、周期性全量检查点或读端历史回放。本节为未冻结 Wire 草案，不兼容先前同名草案中的 `0x0050/0x0052` 解释。

**入口与预算。** 先按 §2 裁决槽，再按下表进入；每个 Reader 固定 `(file_uuid, commit_seq, committed_file_size, 根引用)`。同一句柄 `refresh()` 只向同一物理文件的更高序号推进，序号相同且视图相同为空操作；出现倒退或同序异根时报错。验通新入口后才整体替换，失败保留原视图；读取旧视图不再查当前槽。

| 已选槽 | 本次读取的入口 | 按需才读 |
|---|---|---|
| 主文件 `LIVE_WRITING`（实时/恢复意图） | `live_root_offset` → `ACQUISITION_ROOT`；根载荷哈希与 `live_root_xxh3` 一致 | 定义、Scan 水位、帧区间、结构诊断或可验证前缀 |
| 主文件 `SEALED` / `SEALED_WITH_FAILURE` | `manifest_offset` → `ACQUISITION_MANIFEST`；根载荷哈希与 `acquisition_seal_xxh3` 一致 | 同一棵采集目录；扩展另从槽内 `overlay_head_offset` 枚举 |
| `OverlaySidecar` | 无采集根；从槽取得来源、容器定义偏移与扩展链头 | 从所选旁路按 §8.3 读条目；不搜索其他文件 |

主文件一次无重试的打开/刷新最多请求 **12,416 B** 格式字节：双槽 `8192` + 选中根 `128` + 至多一张顶层页 `4096`。空目录不读页；旁路只需双槽。该预算含顶层页校验，不含 OS 预读、另行挂载的文件、首次查询、枚举或 `recover` 诊断；不承诺墙钟时限。未通过槽自身校验的撕裂写不参与选举；**合法最高槽**指向的根/顶层页损坏则报错，不静默选择旧提交。更深处的损坏由使用该页或显式验证时报告。

**定长根（Record 共 128 B）。** `ACQUISITION_ROOT` 和 `ACQUISITION_MANIFEST` 均用 §3 信封、`flags=0`、96B 小端载荷。下列偏移相对载荷：

| 偏移 | 字段（按顺序紧排） | 校验约束 |
|---|---|---|
| 0–23 | `file_uuid[16], root_seq:u64` | UUID 匹配；采集期序号等于槽序号；Manifest 记录封存发布序号，尾部提交后仍不变且不大于所选槽序号 |
| 24–39 | `page_offset:u64, page_xxh3:u64` | 顶层 `INDEX_PAGE` 的偏移与载荷哈希；空目录两者为 0 |
| 40–63 | `container_meta_offset:u64, meta_header_xxh3:u64, entry_count:u64` | 元数据偏移与槽一致；摘要绑定 §3 信封及其载荷摘要。`entry_count` 为目录键数，不含单独引用的 ContainerMeta；为 0 当且仅当无顶层页 |
| 64–87 | `n_regions, n_scan_groups, n_scans_created, n_scans_completed`（各 `u32`），`active_scan_index:i32, n_companion_snapshots:u32` | 与所选槽的采集摘要一致，不含可增长的尾部计数 |
| 88–95 | `88..91` 原模式掩码位置（用途待定），`failure_error_code:i32` | 不用位集枚举或拒绝 Pattern；打开预算不依赖 Pattern 数量。故障码与槽一致 |

采集引用仅在 `[8192, committed_file_size)`（LIVE）或 `[8192, acquisition_end_offset)`（封存）解析。根、页与叶对象引用均为绝对 Record 起点；核对目标类型、长度、摘要、对齐及整个范围后才解引用。被引用对象的末尾（含物理补齐）不得晚于引用者起点，Manifest 末尾必须等于 `acquisition_end_offset`。尾部或未提交字节不能冒充采集对象。

**分页与查找。** 每个 `INDEX_PAGE` 是 4096B Record（32B 信封、`flags=0`、4064B 载荷，不要求页起点 4 KiB 对齐）。载荷前 16B 为 `level:u16, count:u16, reserved:u32=0, subtree_entries:u64`，随后 `count` 项，未用字节清零并计入 `page_xxh3`。`level=0` 为叶；父子层差 1，最多 16 层分支。根键数与顶层 `subtree_entries` 一致。键不跨页拆分：

- `Key`（32B）：`kind:u16, reserved:u16=0, scan:u32, group:u32, c0:i32, c1:i32, c2:i32, ordinal:u64`。按字段**数值**字典序比较（不是对 LE 字节做 `memcmp`）；未使用维度置零。
- 分支项 48B：`max_key:Key, child_offset:u64, child_payload_xxh3:u64`。子树键区间不重叠，其最大键就是分支项的键；求 `lower_bound(q)` 时进入首个 `max_key >= q` 的子树。若树为空或 `q` 大于全树最大键，返回树尾游标。页内键严格递增。范围枚举用父页栈走相邻子树，无跨版本的“下一叶”指针。
- 叶项 168B：`key:Key, object_offset:u64, payload_len:u64, header_xxh3:u64, detail[112]`。后两数须与所指 Record 信封一致；`detail` 按下表从字节 0 紧排，未用尾字节置零。分支页最多 84 项、叶页最多 24 项；非根页至少半满（42 / 12），根分支至少 2 项，根叶至少 1 项。分支子树计数是孩子计数之和，叶为 `count`；读路径校验实际访问的页，全量遍历才核对全树计数、键域及对象覆盖。

| kind / 对象 | 键的非零可用维度 | `detail` 与可达内容 |
|---|---|---|
| 1 `REGION_DEF`、2 `SCAN_GROUP_DEF` | `ordinal` = 各集合的零起点序号 | 无额外字段；读 JSON 后核对实体序号。枚举包括未采集的 Region |
| 3 `SCAN_DEF` | `scan` | `n_frames:u64, storage_state:u8`（0 活动/1 已完成/2 已取消），`end_status:u8`（0 进行中/1 正常/2 用户提前/3 故障/4 取消空段），`reserved:u16=0, end_reason_code:i32`。定义 Record 不变；Flush/结束只替换本根中的状态与水位，不改旧页 |
| 4 `WAVE_SHARD` | `scan, group, ordinal=frame_start` | `frame_count:u32, reserved:u32=0, shard_header_xxh3:u64, valid_xxh3:u64, tail_index_xxh3:u64`。分别绑定 §6 的 32B `WaveShardHeader`、位图字节、`SubChunkEntry[M]` 字节（均不含各自外部校验字与尾填充）；尾表再绑定每个非空子块的存储字节 |
| 5 `FRAME_META_ZONE` | `scan, ordinal=frame_start` | §7.2 的 112B `MetaZoneEntry`；偏移、帧起点须与叶项一致。按页读统计即可剪枝，不预读行载荷 |
| 6 `CELL_INDEX_BLOCK` | `scan, (c0,c1,c2)=last_key, ordinal=块序号` | `first_key:i32[3], entry_count:u32, raw_len:u32, codec_id:u8`。块末键由目录键给出，低维格缺轴补零。存储长度即叶项 `payload_len`，存储摘要来自所绑定的信封；按 §7.3 枚举所有同键块 |
| 7 伴生 `SNAPSHOT_DATA` | `ordinal` = 文件内伴生快照序号 | `directory_len:u64, directory_xxh3:u64`：绑定从载荷起点开始的定义和完整瓦片目录前缀；目录再绑定样值、状态、来源和坐标。编码见 §8.2 |

按帧查 Shard/Zone，以 `ordinal=n` 求 `lower_bound`：键相同即用该项，否则取游标前驱（树尾的前驱为末项，树首无前驱）。候选必须是**同种类、Scan、组**，且满足 `n >= frame_start && n - frame_start < frame_count`；不得借用另一组补缺。使用对象时，键及叶项摘要字段须与对象的身份、范围一致。完整目录中，各必需组和已启用帧元须无重叠、无缺口覆盖该 Scan 的 `[0,n_frames)`；零字段帧元无此要求。

**校验的边界。** 根和每一级页都在父引用的期望摘要下核验，而非仅相信页自带校验字。叶项绑定对象信封；普通 Record 再以 `payload_xxh3` 校验载荷。Shard 采用内部校验：解引用偏移前先验 Shard 头，沿位图/尾表既核其内置校验字也核叶项期望摘要，读取子块再核尾表给出的摘要。质量关联同样须受根保护（[§6.4](#quality-wire)，上表尚未给出其编码）。快照的局部读取核目录摘要和命中瓦片，不能用“整 Record 存在一个哈希”代替局部验证。`acquisition_seal_xxh3` 为 Manifest **96B 载荷**的 XXH3，是封存逻辑对象的完整性指纹，不是整个物理区（含历史页和填充）的字节哈希或数字签名。

普通打开只验入口。首次定位另读 `O(树高)` 张目录页（跨叶取前驱可读相邻路径）及命中对象，枚举还与结果数有关。失败封存按 [ADR-0025](decisions/0025-failed-seal-validation-scope.md) 遍历提交根的定义、目录和实际索引，核对范围、覆盖及结构摘要（含 Shard 头/尾索引、CellIndex、快照目录）；不靠只验顶层页证明可达，不重读全部波形。`verify --acq-only` 还流式核对每个可达数据块、位图和子块；全文件 `verify` 另检查已提交的扩展。工作量随被检的索引及载荷字节增长，不计入开盘预算。

<a id="snapshot-record"></a>
### 8.2 统一快照 Record `SNAPSHOT_DATA`（`0x0040`）

伴生、尾部与旁路用同一表示。`flags=0`；`payload = 16B目录头 || definition JSON || 48B条目[tile_count] || 各瓦片存储字节`，各段无隐含填充。只接受读端支持的快照 Schema 版本；前缀头为 `schema_major:u16=1, schema_minor:u16=0, json_len:u32, tile_count:u64`。`directory_len = 16 + json_len + 48*tile_count`，`directory_xxh3` 覆盖该完整前缀。先用父引用约束前缀范围，流式验前缀、检查长度算术与目录覆盖，再按需读瓦片；不可因 ROI 访问而要求先验全图载荷摘要。全验时另核整个 `payload_xxh3`。

`definition` 必含 `snapshot_id`、`source_binding.source_scans[]`（`scan_index,scan_id`）、实际参数来源 `parameter_provenance`、`layout`、有序 `layers[]`（唯一 `name`、数值 `dtype`、`unit`、`quantity_kind`）、`status_mode` 和 `source_mode`（各自独立取 `shared` / `per_layer`）。来源指主文件已完成的 Scan；旁路中的索引不指旁路自身。参数发生过变化须用 `params_changed_during_acquisition`、`params_history_complete` 表明历史是否完整，`gate_param_segments` 只记实际已知段。布局及边缘形状如下：

| `layout.layout_type` | 逻辑形状与瓦片 |
|---|---|
| `regular_grid_2d` | 正整数 `height,width,tile_height,tile_width`，携带 `axis_0,axis_1`（`name,origin,step,unit`）与 `crs_ref`。`(y,x)` 是从零起的**瓦片编号**；瓦片内部行主序，边缘取剩余的实际行列数。无独立坐标块 |
| `sparse_points` | 正整数 `point_count,tile_points`，`coord_dims` 为 1..3、`coord_dtype` 为 `f64` 或 `i32`，声明轴单位与 `crs_ref`。`y=0,x=点块编号`，坐标按 `[点,分量]` 排布，分量不切开 |

一条瓦片目录项依序为 `kind:u8, codec:u8, reserved:u16=0, layer:u32, y:u32, x:u32, rel:u64, stored_len:u64, raw_len:u64, stored_xxh3:u64`。`kind=1 值/2 状态/3 来源/4 坐标`；值与按层对象的 `layer` 为层下标，共享对象和坐标用 `UINT32_MAX`。按 `(kind,layer,y,x)` 严格递增，每个应有的瓦片恰一次；同序从 `rel=directory_len` 紧接排到 `payload_len`，`rel` 相对载荷起点。拒绝坐标不可表示、重复、缺口、越界、块长与边缘元素数不符。值类型取 §7.1 的数值类型集；其余类型见下。codec 只取 §6.3 的 0..2，摘要只计 `stored_len`；单瓦片即连续布局。大快照参考瓦片为 256×256 或 65,536 点，不是硬编码形状。

- **`PointStatus`（`u8`）**：`0=UNPOPULATED, 1=VALID, 2=NOT_DETECTED, 3=INPUT_INVALID, 4=INPUT_NOT_RETAINED, 5=POSITION_INVALID`；**`NOT_DETECTED` 可合法携带 `source_flags bit 0 = 1` 追溯原始 A 波**。
- **`SnapshotSource`（24 字节，8B 对齐）**：`0..7: frame_idx (u64)`, `8..11: scan_index (u32)`, `12..15: stream_local_index (u32)`, `16..17: group_index (u16)`, `18..19: source_flags (u16: bit0 有可追溯波形, bit1 多候选经策略选出, bit2 多来源合成主代表)`, `20..23: reserved (u32=0)`。`source_mode == "per_layer"` 时允许纯计算衍生层显式标注 `has_source = false` 省略 `layer_source`。
- 非 `VALID` 值槽全零；不据此推断有无来源。无来源时四个索引按各自宽度全 1、`source_flags=0`；有来源时核对声明的 Scan、**逻辑**组、帧、组内逻辑流和实际留存位，不使用物理块号或块内下标。复核返回原波和质量，不按当前代表资格另找同格波形。ROI 须验命中的值、对应状态、请求的来源/坐标瓦片；未读的其他瓦片是否完好由全验判定。

<a id="overlay-handoff"></a>
### 8.3 尾部扩展追加区 `OVERLAY_ENTRY`（`0x0060`）与同构独立旁路 `OverlaySidecar`

**链节点。** 先写数据 Record，再写 `OVERLAY_ENTRY`（`flags=0`）。节点载荷前 64B 为八个连续 `u64`：`overlay_version, prev_overlay_offset, prev_overlay_xxh3, data_record_offset, data_payload_len, data_xxh3, directory_len, directory_xxh3`；接 `entry_uuid:u8[16], entry_kind:u16, reserved:u16=0, json_len:u32` 和恰好 `json_len` 字节的 UTF-8 JSON 对象（无注解用 `{}`）。`entry_kind` 即对象 Record 类型。快照使用 §8.2 的前缀长度/摘要，其他类型两字段为 0；`data_xxh3` 是完整对象载荷摘要，须与对象信封的 `payload_xxh3` 一致（局部读取不必验整块）。同步后发布新的链头偏移、链头载荷摘要、计数和提交末尾，再同步槽。

主文件扩展区起于 `acquisition_end_offset`；旁路独立使用双槽、`ContainerMeta` 及同构链，无采集根，封存时至少一项并置 `archive_locked=1`；旁路写者仅在自己的创建会话内追加，不能当作主文件重开追加。链上每个节点和数据的完整 Record 必须位于所选容器的已提交扩展范围内，不得与旁路 ContainerMeta 重叠；数据结束不晚于本节点，非空前驱结束不晚于本次数据起点。由槽的 `overlay_head_xxh3` 逐级对比节点载荷摘要；反向恰走 `n_overlay_entries` 项，末项前驱偏移及摘要为零。版本为正，向链头严格递增但可跳号，`entry_uuid` 在本容器唯一。新计算追加新 UUID，不修改被参考的旧版本；链前驱表示提交次序，不代表算法输入。未知可选类型按信封长度跳过，不解释其内容。

**指定版本与精简交付。** 伴生快照键为 `(主 file_uuid, companion, snapshot_id)`；扩展键为 `(承载容器 file_uuid, overlay, entry_uuid)`。数值版本可在已指定容器内解析，不能跨旁路比较新旧。同源旁路仍须显式挂载；核对 `source_file_uuid`，若 `optional_features.bit6` 置位则还须匹配主文件的 seal。重复挂载同一不可变旁路不增加候选；同 UUID 却内容有歧义的两份旁路拒绝同时挂载，不能按路径顺序覆盖。

`compact` 固定一个已封存主文件视图，只向**新目的文件**输出；不覆盖原件或其硬链接。逐字节复制 `[8192,acquisition_end_offset)`（包括历史目录页及同一 Manifest）；仅重排选择的扩展数据/节点并重建前驱、摘要、计数与偏移，保留数据内容、条目 UUID 及原版本号。目的文件在私有临时路径写好两份 `archive_locked=1` 的有效槽（奇偶槽位、相邻序号及 Manifest 序号约束仍成立），两者均指向同一份精简成果；不得复制一个可回退到的未锁槽；文件 UUID、封存指纹、采集状态不变。完整核对并同步输出后才交付，失败不发布半份目的文件。序号只在各物理文件内解释；未选条目在副本中“未找到”，不证明源文件中不存在。旧旁路仍可挂载，副本的新结果只能另写旁路。

---

<a id="durability-protocol"></a>
## 9. 写入、Flush、SWMR 边写边读与崩溃恢复协议

图示为无孤尾的正常发布路径。失败封存只用已提交前缀生成 Manifest；元数据/索引可达、Manifest 写入并同步后才发布 `SEALED_WITH_FAILURE` 槽，再次同步成功才可报告封存成功（[LIF-01](DATA_SPEC.md#lif-01)）。若最后同步失败，不据返回错误断言槽一定未发布。

<a id="reopen-recovery"></a>
**只读诊断。** `RECOVER_READONLY` 固定一个提交，任何情况下都不写槽、不截尾、不通过搜索裸 Record 猜回已不可达的树。槽、根或顶层页错误按 §8.1 在文件级报告；根可读时逐 Scan 区分：

| 报告项 | 能证明什么 |
|---|---|
| `declared_n`（可未知） | 从经验证的 Scan 状态叶取得的发布水位；若覆盖该键的页不可读，报告该 Scan 序号/键区间未知，不伪造零帧或 Scan ID |
| `verified_prefix_n`（可未知） | 公共定义、水位及逻辑布局可信时，从帧 0 连续验到的帧数：每个必需组的位图、所有相交子块（含实际解码/长度）、已声明的质量及原报告关联和已启用帧元均须验通，取共同前缀。已开始验证而首帧失败为 0；尚未检查或不能解释公共表示则为未知。缺 Pattern 单报，质量告警或明确不可用本身不缩短存储前缀 |
| 首个阻断点及未证实范围 | 记提交序号、Scan/组、帧或目录键区间、偏移与错误类别（I/O、损坏、无法解释等）。已知 `N,P` 时 `[P,N)` 为**未证实**，不宣称全部损坏、丢失或无效。可由独立完好路径到达的其他 Scan 继续诊断；辅助 `CellIndex` 损坏单报，不缩短可由帧号验证的波形前缀 |

**重开写入与孤尾（[ADR-0027](decisions/0027-proven-unpublished-tail.md)）。** 这是已封存主文件的扩展追加或显式修复的准入条件，**不是采集续写**。按以下次序处理：

1. 锁定实际打开文件的 OS 身份并持续持有排他写锁，在同一句柄上重读物理长度和双槽。核对身份、角色、序号与槽位、生命周期、锁档标志和提交上界。重开写者须有两个自身校验有效、同身份、序号相邻且提交末尾单调的槽；当前提交已封存则核对 Manifest，前槽也已封存时两者的 `AcqEnd` 和 seal 必须相同。序号不得回绕，锁档不得倒退。失去冗余时可按 §2 只读，不据单槽恢复写权限。
2. `C = 当前最高有效提交的 committed_file_size`。发现 `physical_size > C` 时，须再核最高提交的**结构可达性**（采集元数据与索引；已提交扩展的整条目录链和数据引用边界）。在既定单写者、提交末尾只增和进程崩溃模型下，以上条件成立才证明 `[C,physical_size)` 从未发布；锁内仅截去该区间并同步，失败立即停写。不得直接从物理 EOF 续写，把残 Record 纳入新提交；任一检查不通过，不试较低槽、不截断、不切槽。锁档文件、未获锁及打开意图不符均在任何修改**之前**拒绝。此证明不覆盖任意外部改写或介质回滚。
3. 扩展写者从 `C` 按 §8.3 发布。`recover --repair-seal` 仅作用于未封存的主文件，**在改动前**按 ADR-0025 验完整个已提交结构及非空条件，再写 Manifest、同步、发布失败封存槽并同步。不以 `verified_prefix_n` 代替水位缩封，不把坏数据改成无效位。始终持锁的采集 Writer 仅在确知残尾是自己在发布前写入且从未发布时才可丢弃它；发布结果 `UNKNOWN` 时先停写关闭，不能盲目重复提交。重开读回只能证明当前看见的提交，不能补证上次同步成功。

```mermaid
sequenceDiagram
    participant App as "Writer Caller"
    participant W as "uss_core Writer (OS 排他写锁)"
    participant F as "Single .uss File"
    participant R as "LIVE_READ Reader (同/跨进程无锁)"

    App->>W: create_acquisition()
    W->>F: 写 ContainerMeta + 空目录 ACQUISITION_ROOT + 同步 + Superblock[0](seq=1, LIVE_WRITING) + fsync + fsync(dir)
    App->>W: begin_scan() -> append_frames(B)
    Note over W: 前置整批校验 -> 锁外多线程打包 Sub-Chunk & 压缩 & XXH3
    W->>F: 满 2–8 MiB 顺序写 4KiB 对齐 WAVE_SHARD；满 4096 帧写 FRAME_META_ZONE
    App->>W: flush(flags)
    W->>F: 写零头 Shard/Zone、变化目录页和 ACQUISITION_ROOT (USS_FLUSH_SYNC 时 fsync)
    W->>F: 发布 Superblock[slot](seq++, committed_file_size, live_root_offset, live_root_xxh3)；USS_FLUSH_SYNC 再 fsync 后返回
    R->>F: open(LIVE_READ) / refresh() [完全无锁!]
    F-->>R: 验最高有效槽、定长根及顶层页 -> 切换快照 -> 按需读命中分支
    alt 0 帧主动取消
        App->>W: cancel_empty_scan()
        W->>F: 写 CANCELLED_EMPTY 状态的新页与根 + fsync + 写 Superblock[slot] + fsync
    else 完成 Scan (N >= 1)
        App->>W: complete_scan(end_status)
        W->>F: 写尾 Shard/Zone、CellIndex、含 COMPLETED 状态的新页与根 + fsync + Superblock[slot] + fsync
    end
    App->>W: seal() [需 n_scans_completed >= 1 且 active == -1]
    W->>F: 写 ACQUISITION_MANIFEST + fsync + 写 Superblock[slot](SEALED, acquisition_end_offset, seal_xxh3) + fsync
    opt 封存后离线追加 3D 索引 / 新版 C 扫快照 (archive_locked == 0)
        App->>W: open_overlay_appender() -> append_overlay(...)
        W->>F: 在无孤尾时自已提交末尾追加扩展数据 + OVERLAY_ENTRY + fsync + 更新 Superblock[slot](overlay_head_offset) + fsync
    end
```

---

<a id="worked-examples"></a>
## 10. SCAN_DEF 编码示例（非完整 Schema）（Fixture H / Fixture P）

以下展示公共字段与内置 Pattern 的逻辑关系，Pattern 身份由各例标题说明，未展示待定的身份与质量编码。示例中的压缩、分块条件是写入选项，不是采集事实；实际解码查对应 Record。

### 10.1 异构单晶样例 H（`SCAN_DEF` JSON）

3 个异构流组（`W0 u8[4] none`、`W1 u16[3] shuffle_lz4`、`W2 i32[5] shuffle_zstd`）；单流 `K_tile = 1`：

```json
{
  "scan_id": "FIXTURE-H-000",
  "retention_mode": "full_wave",
  "region_refs": [],
  "reinspection_targets": [],
  "position": { "mode": "CARTESIAN_2D_F64", "crs_ref": "fixture_h_uvw_mm", "length_unit": "mm", "default_sync_level": 1, "per_frame_sync_level": false },
  "cell_coord": { "enabled": false },
  "aux_columns": [],
  "surface_geometry": null,
  "groups": [
    {
      "group_index": 0, "name": "W0", "signal_kind": "single_element", "k_count": 1,
      "signal_descriptor": {
        "dtype": "u8", "adc_effective_bits": 8, "adc_bit_alignment": "lsb", "adc_signed": false,
        "amplitude_scale_mode": "linear", "raw_zero_offset": 128.0, "amplitude_scale": 1.0,
        "amplitude_unit": "raw_counts", "saturation_min_val": 0.0, "saturation_max_val": 255.0,
        "signal_representation": "raw_rf", "sample_count": 4, "sample_interval_ns": 10.0, "start_delay_ns": 0.0, "time_zero_ref": "trigger"
      },
      "streams": [{ "stream_id": "W0", "local_index": 0, "event_id": "E0", "rx_probe_id": "P0", "rx_channel_id": 0 }]
    },
    {
      "group_index": 1, "name": "W1", "signal_kind": "single_element", "k_count": 1,
      "signal_descriptor": {
        "dtype": "u16", "adc_effective_bits": 16, "adc_bit_alignment": "lsb", "adc_signed": false,
        "amplitude_scale_mode": "linear", "raw_zero_offset": 0.0, "amplitude_scale": 1.0,
        "amplitude_unit": "raw_counts", "saturation_min_val": 0.0, "saturation_max_val": 65535.0,
        "signal_representation": "rectified_full", "sample_count": 3, "sample_interval_ns": 10.0, "start_delay_ns": 0.0, "time_zero_ref": "trigger"
      },
      "streams": [{ "stream_id": "W1", "local_index": 0, "event_id": "E1", "rx_probe_id": "P1", "rx_channel_id": 1 }]
    },
    {
      "group_index": 2, "name": "W2", "signal_kind": "single_element", "k_count": 1,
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
      "group_index": 0, "name": "pa_beams", "signal_kind": "synthesized_beam", "k_count": 3,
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
