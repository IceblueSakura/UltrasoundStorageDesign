# USS 原生单文件二进制格式规范（Wire Format 1.0-draft r2）

状态：`1.0-draft r2`，未冻结。逻辑语义归 [DATA_SPEC.md](DATA_SPEC.md)，调用语义归 [SDK_CONTRACT.md](SDK_CONTRACT.md)。r2 与此前同名草案不兼容，改动理由见 [ADR-0035](decisions/0035-every-commit-is-durable.md)～[ADR-0039](decisions/0039-delta-bitshuffle-filter.md)。

本文的目标是让另一方只凭这份文件就能写出读取程序。仍未完整定义的部分在标题注明“编码待定”。

1. [全局规则](#global-rules)
2. [双槽头部](#superblock)
3. [Record 信封](#record-envelope)
4. [容器、区域与拼接组定义](#metadata-records)
5. [Scan 定义](#scan-schemas)
6. [数据块编码与波形 Shard](#waveform-shards)
7. [列区](#column-zone)
8. [目录、派生图与旁路](#index-and-overlay)
9. [提交、封存与恢复](#durability-protocol)
10. [样例](#worked-examples)

---

<a id="global-rules"></a>
## 1. 全局规则

1. 所有整数和 IEEE-754 浮点数均为小端。字段位置以字节表为准。写端将保留字段置 0，读端忽略其值，另有说明者除外。
2. 校验和一律为无种子的 `XXH3_64bits`。空字节串的值是 `0x2D06800538D394C2`。
3. JSON 为无 BOM 的 RFC 8259 UTF-8，顶层必须是对象。按转义解码后比较，读端拒绝重复键。每段 JSON 不超过 64 MiB，嵌套不超过 64 层，顶层算第 1 层。整数字段不带小数点和指数，读端须精确支持 `i64` 与 `u64` 全范围。未知键忽略并在导出时原样保留；缺键与 `null` 等价；枚举值不认识时报错；本规范解释的字符串不得为空。
4. 读端在读盘和计算指针之前，先用不会溢出的写法核对范围：`offset <= limit && len <= limit - offset`。目录引用的上限是所选槽的 `committed_file_size`，块内偏移的上限是所在 Record 的载荷末尾。**文件里写的数量、帧数和尺寸只是待核对的声明，摘要相符也不代表数值可信**：分配内存或按数量循环之前，先确认它与实际存在的内容相符。
5. 摘要、魔数、长度、解码长度任何一项不符，都是硬错误，不降级为“缺失”。不认识的 Record 类型、目录种类和未定义的 `flags` 位也是错误；以后新增这些内容必须占用必要能力位。
6. Record 起点 8 字节对齐，波形 Shard 起点 4096 字节对齐。对齐空隙填 0，不构成 Record。读端只按目录找对象，不靠顺序扫描。
7. 所有指向 Record 的偏移都指向信封起点。对象内部的偏移相对所在 Record 起点。
8. 对齐空隙和每个槽第 256 字节之后的部分不受摘要保护，读端不得使用其内容。

---

<a id="superblock"></a>
## 2. 双槽头部

文件开头 8192 字节是两个 4096 字节的槽。每个槽前 256 字节有意义，其余为 0。

| 偏移 | 类型 | 字段 | 含义 |
|---:|---|---|---|
| 0 | `u8[8]` | `magic` | `"USSF0001"` |
| 8 | `u16` | `format_major` | `1` |
| 10 | `u16` | `format_minor` | `0` |
| 12 | `u8` | `file_role` | `1` 采集主文件，`2` 旁路 |
| 13 | `u8` | `lifecycle` | `0` 写入中，`1` 已封存，`2` 带失败标记封存 |
| 14 | `u16` | 保留 | |
| 16 | `u64` | `commit_seq` | 从 1 递增。该提交写在第 `(commit_seq - 1) % 2` 槽 |
| 24 | `u8[16]` | `file_uuid` | RFC 9562 UUID，创建后不变。16 个字节与 `8-4-4-4-12` 文字写法从左到右一致，不受小端规则影响 |
| 40 | `u8[16]` | `source_file_uuid` | 仅旁路：主文件的 `file_uuid`；主文件为全 0 |
| 56 | `u64` | `required_features` | 必要能力位，当前全 0；遇到不认识的位拒绝打开 |
| 64 | `u64` | `optional_features` | 可忽略的提示位。`bit 0`：旁路声明了 `source_root_xxh3` |
| 72 | `u64` | `committed_file_size` | 已提交末尾，恰为根 Record 的末尾。读端不越过它 |
| 80 | `u64` | `root_offset` | 本次提交的目录根，见 [§8.1](#acquisition-directory) |
| 88 | `u64` | `root_xxh3` | 根载荷的摘要。封存后也是整份采集内容的指纹 |
| 96 | `u64` | `source_root_xxh3` | 仅旁路：主文件封存后的 `root_xxh3` |
| 104 | `i64` | `created_utc_ns` | 创建时间，未知写 0 |
| 112 | `i64` | `committed_utc_ns` | 本次提交时间，未知写 0 |
| 120 | `i32` | `failure_code` | `lifecycle = 2` 时的错误码，其他为 0 |
| 124 | `u32` | 保留 | |
| 128 | `u8[32]` | `writer_version` | 写入库版本，UTF-8，尾部补 0，仅供查看 |
| 160 | `u8[88]` | 保留 | |
| 248 | `u64` | `slot_xxh3` | 前 248 字节的摘要 |

**选槽**：分别检查两个槽的魔数、摘要、`commit_seq >= 1`、槽位与序号相符，取通过者中 `commit_seq` 最大的一个。都不通过，或两者的 `file_uuid` 不同，则报头部损坏；对正在写入的文件，读端先重读几次再下结论，因为可能恰好读到正在改写的槽。

选定后依次核对主版本、必要能力位、角色和打开意图。主文件的 `source_file_uuid` 为全 0，旁路的不为 0；`failure_code` 只有 `lifecycle = 2` 时才可以不为 0。普通打开只接受 `lifecycle` 为 1 或 2；边写边读和只读恢复另接受 0。**选定槽指向的根损坏，或 `committed_file_size` 超过物理长度时报错，不改用另一个槽**：每次提交都先落盘再发布，这两种情形只能是介质损坏、截断或外部改写，悄悄退回旧提交会丢掉已经确认的数据。

封存后两个槽都带封存标记并指向同一个根。只剩一个可用时照常打开，但核验报告须提示头部已失去冗余。

打开只看选定的槽。完整核验在两个槽都可用时还要比较它们，不符即为头部损坏：

- 序号相邻，`file_role`、`source_file_uuid`、`created_utc_ns` 相同；
- 选定槽写入中：另一个槽也是写入中，且 `committed_file_size` 更小；
- 选定槽已封存：两个槽的 `root_offset`、`root_xxh3`、`committed_file_size` 相同。另一个槽也已封存时，`lifecycle`、`failure_code` 和主文件指纹（`optional_features bit 0` 与 `source_root_xxh3`）也相同，且 `root_seq` 比选定槽的序号小 2；另一个槽还没有封存标记时小 1，并提示失去冗余。

---

<a id="record-envelope"></a>
## 3. Record 信封

从偏移 8192 起，每个对象是一条 Record：32 字节信封加载荷。

| 偏移 | 类型 | 字段 | 含义 |
|---:|---|---|---|
| 0 | `u32` | `magic` | `0x52535355`，即 ASCII `"USSR"` |
| 4 | `u16` | `type` | 见下表 |
| 6 | `u16` | `flags` | `bit 0`：载荷分段校验，此时 `payload_xxh3` 为 0。其他位为 0 |
| 8 | `u64` | `payload_len` | 载荷字节数，不含对齐填充 |
| 16 | `u64` | `payload_xxh3` | 整个载荷的摘要 |
| 24 | `u64` | `header_xxh3` | 信封前 24 字节的摘要 |

| `type` | 名称 | 载荷 |
|---:|---|---|
| `0x0010` | `CONTAINER_META` | JSON |
| `0x0011` | `REGION_DEF` | JSON |
| `0x0012` | `SCAN_GROUP_DEF` | JSON |
| `0x0020` | `SCAN_DEF` | [§5.1](#scan-schemas) |
| `0x0030` | `WAVE_SHARD` | [§6.2](#wave-shard)，`flags bit 0 = 1` |
| `0x0031` | `COLUMN_ZONE` | [§7](#column-zone)，`flags bit 0 = 1` |
| `0x0040` | `RASTER` | 派生图，[§8.2](#snapshot-record)，`flags bit 0 = 1` |
| `0x0050` | `ROOT` | [§8.1](#acquisition-directory) |
| `0x0052` | `INDEX_PAGE` | [§8.1](#acquisition-directory) |

分段校验的 Record 由目录叶项给出头段摘要，头段再给出每个数据段的摘要，因此读一小段不必先读完整条。

---

<a id="metadata-records"></a>
## 4. 容器、区域与拼接组定义

`CONTAINER_META`：

```json
{
  "producer": { "system_name": "example", "system_version": "1.0" },
  "workpiece": null,
  "run": null,
  "continuation_of_file_uuid": null,
  "time_anchor": { "mono_ns": 81234000000, "utc_ns": 1797900000000000000 },
  "crs_transforms": [
    { "from_crs": "probe_uvw_mm", "to_crs": "flange_mm", "matrix_4x4_row_major": [1,0,0,0, 0,1,0,0, 0,0,1,25, 0,0,0,1] }
  ],
  "vendor_extensions": []
}
```

- 所有键可选。工件坐标按 Open NDE 约定：`U` 主扫查轴、`V` 步进轴、`W` 深度或表面法向。矩阵表示 `p_to = M · p_from`。
- `time_anchor` 把单调时钟与 UTC 对应一次；没有它时，单调时间只能算间隔。

JSON 里的文件号一律用小写、带连字符的写法。

`REGION_DEF`：

```json
{ "region_index": 0, "region_id": "R1", "name": "左侧焊缝", "crs_ref": "workpiece_uvw_mm",
  "bounds": { "unit": "mm", "min": [0, 0, 0], "max": [250, 120, 18] } }
```

必填 `region_index`（等于目录序号）和 `region_id`（文件内唯一）。`bounds` 必填 `unit`、`min`、`max`；后两者等长，1～3 个分量，`min` 不大于 `max`。

`SCAN_GROUP_DEF`：

```json
{ "group_index": 0, "group_id": "G1", "role": "stitched_composite", "crs_ref": "workpiece_uvw_mm", "region_refs": ["R1"],
  "members": [ { "scan_index": 0, "scan_id": "S1", "member_role": "primary" } ] }
```

必填 `group_index`、`group_id`（文件内唯一）、`role` 和至少一个成员。`role` 取 `stitched_composite`、`reinspection_set`、`multi_pass_set`、`custom`。成员必须是已完成的 Scan，序号与 `scan_id` 相符，不重复；`member_role` 是自由文字。

引用的区域必须先声明。区域、拼接组和 Scan 定义写入后不可改写。

---

<a id="scan-schemas"></a>
## 5. Scan 定义

### 5.1 `SCAN_DEF` 载荷

| 偏移 | 类型 | 字段 |
|---:|---|---|
| 0 | `u32` | `scan_index` |
| 4 | `u32` | `public_len` |
| 8 | `u32` | `pattern_len`，可为 0 |
| 12 | `u32` | 保留 |
| 16 | `u64` | `public_xxh3` |
| 24 | `u64` | `pattern_xxh3` |
| 32 | | 公共定义 JSON，紧接专属定义 JSON |

**公共定义足以读出全部波形和列。**专属定义只说明“这一路是哪个探头、哪条法则”。读端不认识该 Pattern 时原样导出，并报告专属校验没有执行；专属定义不成立时报告错误，但仍允许读取波形和列。`pattern_len = 0` 时 `pattern_xxh3` 是空字节串的摘要；内置 Pattern 必须带专属定义。

```json
{
  "scan_id": "S1",
  "pattern": { "id": "uss.single-element", "version": "1.0" },
  "retention": "full_wave",
  "region_refs": [], "reinspection_targets": [],
  "events": [ { "id": "E0", "time_offset_ns": 0 } ],
  "groups": [
    { "name": "W0", "signal": { }, "streams": [ { "id": "W0", "event": 0 } ] }
  ],
  "columns": [
    { "name": "enc_u", "role": "position", "dtype": "i64", "components": 1, "scope": "frame", "nullable": true }
  ],
  "position": null, "cell": null, "zone_stats": {},
  "surface_geometry": null, "vendor_extensions": []
}
```

| 键 | 必填 | 说明 |
|---|---|---|
| `scan_id` | 是 | 非空，文件内唯一，包括已取消的 Scan |
| `pattern` | 是 | `id` 与 `version` |
| `retention` | 是 | 目前只有 `full_wave` |
| `events` | 是 | 1～65535 项，`id` 必填且不重复 |
| `groups` | 是 | 1～65535 项，每项必填 `name`、`signal`、`streams` |
| `columns` | 否 | 每项必填 `name`、`role`、`dtype`、`components`、`scope`、`nullable`，见 [§7](#column-zone) |
| `position`、`cell`、`zone_stats` | 否 | 见 [§5.3](#position-cell) |
| `region_refs`、`reinspection_targets` | 否 | 引用的区域须先声明 |
| `surface_geometry`、`vendor_extensions` | 否 | 本规范不解释，原样保存 |

- `pattern.id` 是 1～64 个小写字母、数字、点或连字符。`uss.` 前缀归本规范，其他组织用自己的反向域名。`version` 为 `主.次`，各 1～5 位数字。主版本相同即可解释，忽略不认识的可选键；主版本不同视为不支持。
- `events` 是一帧内固定的发射顺序，**一个 Frame 等于这组事件执行一遍**。`time_offset_ns` 是该次发射相对帧起点的名义时间，未知写 `null`。
- `streams` 有两种写法。逐项写法：`event` 是事件下标，可另带 `start_delay_ns` 覆盖组起点。规则写法用于全矩阵等大量流：`{"count":16384,"per_event":128}`，表示第 `q` 路属于事件 `q / per_event`，`count` 必须等于 `per_event` 乘以事件数；此时各流没有单独名称和起点。逐项写法的 `id` 在 Scan 内不重复。
- 组内流数 `K_g` 为 1～65535，一帧内一组的波形不超过 1 GiB。所有组按声明顺序相接，得到全局流号 `k`；总流数不超过 `2^32 - 1`。
- `reinspection_targets[]` 含 `target_scan_id`、`reason`，文件内目标另带 `target_scan_index` 且须小于本 Scan 序号，跨文件目标带 `target_file_uuid`。

<a id="signal-descriptor"></a>
### 5.2 `signal`

| 字段 | 必填 | 含义 |
|---|---|---|
| `dtype` | 是 | `i8 u8 i16 u16 i32 u32 f32` |
| `sample_count` | 是 | 每条波的样本数 `S_g`，`>= 1`，一条波不超过 16 MiB；`min_max` 时为偶数 |
| `sample_interval_ns` | 是 | 保存点间隔，`> 0`。`min_max` 时是一个 `(min, max)` 时间窗的宽度，偶下标为 min、奇下标为 max |
| `start_delay_ns` | 是 | 第 0 个保存点相对 `time_zero_ref` 的时间 |
| `time_zero_ref` | 是 | `trigger`、`surface_interface`、`wedge_exit`、`calibrated_zero` |
| `signal_representation` | 是 | `raw_rf`、`rectified_full`、`rectified_pos`、`rectified_neg_positive`、`rectified_neg_signed`、`analytic_envelope`、`log_db` |
| `adc_effective_bits` | 是 | 整数为 `1..容器位数`，`f32` 为 0 |
| `adc_bit_alignment` | 是 | `lsb` 或 `msb`，`f32` 为 `none` |
| `adc_signed` | 是 | 抽取有效位后是否按二补码解释，与容器类型的符号无关。`f32` 为 `true` |
| `amplitude_scale_mode` | 是 | `linear`：`(x - raw_zero_offset) × amplitude_scale`；`log_db`：再加 `ref_db`，且当且仅当信号表示为 `log_db` 时使用 |
| `raw_zero_offset`、`amplitude_scale` | 是 | `amplitude_scale` 不为 0 |
| `amplitude_unit` | 是 | `raw_counts`、`percent_fsh`、`volt`、`dB` 等。没有标定就写 `raw_counts` |
| `ref_db` | `log_db` 时 | |
| `full_scale_raw`、`saturation_min_val`、`saturation_max_val` | 否 | 都针对 `x`。触限阈值两侧独立，缺哪侧就不能判断哪侧；两侧都有时下限不大于上限 |
| `compression_mode` | 有硬件抽取时 | `none`、`decimation`、`peak_hold`、`min_max`。缺省为 `none` |
| `adc_sample_rate_hz` | `compression_mode` 不为 `none` 时 | 大于 0。ADC 频率不能代替保存点间隔 |

`x` 是按有效位和对齐抽取、符号扩展后的数值；未参与换算的位仍原样保存。

**一条波的时间轴**：`t(s) = 起点 + s × sample_interval_ns`。起点按顺序取第一个存在的来源：角色为 `window_start_ns` 的列、流的 `start_delay_ns`、组的 `start_delay_ns`。声明了该列而本条为空时，本条的时间轴不可确定，不得退回名义值。`peak_hold` 的时间只精确到所在时间窗。

<a id="position-cell"></a>
### 5.3 `position`、`cell` 与 `zone_stats`

`position` 说明哪些列构成帧参考位置，`null` 表示无位置扫描。下列写法里出现的键都必填，`name` 除外；引用的列都是按帧记录的：

- `{"kind":"encoder_counts","crs_ref":"...","source":"hardware_synchronized","axes":[{"column":"enc_u","name":"U","unit":"mm","counts_per_unit":100,"zero_offset_counts":0}]}`。至少一轴，每轴一个单分量整数列，`counts_per_unit` 不为 0；单轴失效由该列自己的空值表示。
- `{"kind":"cartesian","column":"pos","crs_ref":"...","unit":"mm","source":"..."}`，浮点列，2 或 3 个分量。
- `{"kind":"pose_quat",...}` 为 7 个分量 `x y z qx qy qz qw`；`{"kind":"pose_euler",...}` 为 6 个分量，另须声明 `euler_order`、`intrinsic`、`angle_unit`（`deg` 或 `rad`）。两者都是浮点列，都须声明 `transform_direction`。

`source` 是默认来源；逐帧变化时加一列角色为 `position_source` 的 `u8`：

| 值 | 名称 | 含义 |
|---:|---|---|
| 0 | `unavailable` | 没有依据 |
| 1 | `hardware_synchronized` | 硬件同步锁存 |
| 2 | `step_and_shoot_verified` | 停稳后触发，且到位已确认 |
| 3 | `software_timestamp_paired` | 软件按时间配对 |
| 4 | `planned_trajectory` | 按规划轨迹推算，不是实测 |
| 5 | `order_inferred` | 只按实收顺序对应 |

`cell` 说明角色为 `cell` 的列怎样换算成网格：`{"column":"cell","axis_names":["U","V"],"origin":[0,0],"step":[1,1],"unit":"mm","crs_ref":"..."}`。`axis_names`、`origin`、`step` 必填且与该列的分量数等长，`step` 各项不为 0。

`zone_stats` 指定目录里统计哪些列：`{"time":"列名","cell":"列名","xyz":"列名"}`，各项可省略。`time` 须为 1 分量 `i64`，`cell` 为 1～3 分量 `i32`，`xyz` 为 3 分量 `f32` 或 `f64`。

### 5.4 内置 Pattern 的专属定义

数组与公共定义逐项对应，不重复公共字段。`tx_channel_id` 与 `rx_channel_id` 是非负整数，其他 `_id` 都是字符串。

**`uss.single-element` 1.0**，覆盖脉冲反射、一发一收和对穿：

```json
{
  "probes": [ { "probe_id": "P0", "name": "5 MHz" } ],
  "events": [ { "tx_probe_id": "P0", "tx_channel_id": 0 } ],
  "streams": [ [ { "rx_probe_id": "P0", "rx_channel_id": 0 } ] ],
  "physics": {}
}
```

`streams[g][q]` 对应第 `g` 组第 `q` 路，可带 `gain_db`。收发探头不同即为一发一收或对穿；同一次发射同时收反射和透射时，两路指向同一事件。

**`uss.phased-array` 1.0**：

- `array_probes[]`：`probe_id`、`name`、`element_count`（1～65535）、`topology`（`linear_1d`、`matrix_2d`、`annular`、`custom`）、`origin_convention`（`element_0_center`、`array_center`）及可选几何。
- `focal_laws[]`：`law_id`、`tx_probe_id`、`rx_probe_id`、`tx_elements[]`、`tx_delays_ns[]`、`rx_elements[]`、`rx_delays_ns[]`，可选加权、`wedge_delay_one_way_ns`（单程）、`refracted_angle_deg`、`skew_angle_deg`、`u_exit_offset_mm`、`v_exit_offset_mm`、`focal_type`、`focal_depth_mm`、`wave_mode`。收发两侧各至少一个阵元，同侧不重复，从 0 起编号；延迟与阵元等长且非负，正值表示更晚。
- `events[]`：`{"tx_focal_law_id"}`；`streams[g][q]`：`{"rx_focal_law_id"}`。声束的名称就是公共定义里该流的 `id`。

**`uss.fmc`**（编码待定，第四批）：公共部分已由规则写法的 `streams` 表达，第 `q` 路为第 `q / per_event` 次发射、第 `q % per_event` 个接收阵元。专属定义将给出收发阵元表。

`physics` 与 `surface_geometry` 的字段见 [DATA_SPEC](DATA_SPEC.md)，读取波形不需要它们。

---

<a id="waveform-shards"></a>
## 6. 数据块编码与波形 Shard

### 6.1 `codec`

`codec` 是一个字节：高 4 位为预处理，低 4 位为压缩。

| 预处理 | 名称 | 适用 |
|---:|---|---|
| 0 | 无 | 仅与压缩 0 组合 |
| 1 | 位重排 | 任意类型 |
| 2 | 差分、折叠符号、位重排 | 任意类型，按同宽无符号整数处理 |

| 压缩 | 名称 | 存储内容 |
|---:|---|---|
| 0 | 无 | 预处理后的字节，仅与预处理 0 组合 |
| 1 | LZ4 | 单个 raw LZ4 block，无封装头 |
| 2 | Zstd | 单个 RFC 8878 帧，帧头带准确内容长度，不用字典 |

合法值为 `0x00`、`0x11`、`0x12`、`0x21`、`0x22`。**`stored_len == raw_len` 表示该块没有压缩也没有预处理**，写端在压缩不变小时使用，因此存储长度从不超过原始长度。

输入是 `n` 个宽 `e` 字节的元素，每 `R` 个为一段（波形为一条波，列为一个分量的全部帧）：

1. **差分**：按 `8e` 位无符号整数取模，`d[i] = x[i] - x[i-1]`；`i % R == 0` 时 `d[i] = x[i]`。
2. **折叠符号**：把 `d` 看作二补码有符号数，`z = (d << 1) xor (d >> (8e-1))`，右移为算术移位。
3. **位重排**：令 `P = n / 8`（取整），`m = 8P`。输出先是 `8e` 个平面，每个 `P` 字节；平面 `b×8+p` 的第 `i` 字节的第 `j` 位，等于元素 `8i+j` 的第 `b` 个字节（低位字节为 0）的第 `p` 位。然后原样接上剩余 `n - m` 个元素的字节。

解码按相反次序进行。先核对存储摘要，再要求存储内容恰好用完、解压结果恰为 `raw_len`。Zstd 不使用可跳过帧，帧内校验和可有可无。

<a id="wave-shard"></a>
### 6.2 `WAVE_SHARD`

一条 Shard 保存一个流组连续若干帧的全部流。下列偏移都相对 Record 起点：

```text
[0, 32)           信封，flags bit 0 = 1
[32, 64)          Shard 头
[64, 64+32M)      子块表，M 项
[valid_off, …)    留存位图，每帧 ceil(K_g/32) 个 u32
[…]               子块载荷，每个非空子块起点 16 字节对齐
```

头段为 `[32, 位图末尾)`，长度 `head_len = 32 + 32M + frame_count × ceil(K_g/32) × 4`，其摘要 `head_xxh3` 在目录叶项里。

Shard 头：`scan_index u32`、`group_index u16`、`codec u8`、`elem_size u8`、`frame_start u64`、`frame_count u32`、`subchunk_count u32`、`valid_off u32`（恒为 `64 + 32M`）、保留 `u32`。

子块表每项 32 字节，全为 `u32`，与 Vulkan `std430` 布局一致：

| 偏移 | 字段 |
|---:|---|
| 0 | `rel_offset`，全缺失子块为 0 |
| 4 | `stored_len`，全缺失子块为 0 |
| 8 | `raw_len = k_count × frame_count × S_g × elem_size` |
| 12 | `frame_offset`，相对 `frame_start` |
| 16 | `frame_count` |
| 20 | `k_start`（低 16 位）与 `k_count`（高 16 位） |
| 24 | 存储字节摘要的低 32 位，空块为 0 |
| 28 | 存储字节摘要的高 32 位，空块为 0 |

- 子块按 `(frame_offset, k_start)` 严格递增，矩形恰好铺满 `[frame_count, K_g]`：`frame_offset` 相同的子块高度相同，流区间从 0 起首尾相接到 `K_g`；各帧带也首尾相接。
- 存储内容按表中次序存放，互不重叠，止于载荷末尾之内。
- 子块内按 `[流, 帧, 样本]` 排列，样本维不切开。`R = S_g`。
- 位图按位 `q` 表示第 `q` 路是否留存，低位在前，超出 `K_g` 的高位为 0。未留存的槽位样本填 0。只有整块全部未留存时才能写成空块，也可以照常写一块 0；真实的全零波和质量不可用的波都要正常保存。
- 默认分块〔参考〕：子块未压缩约 64 KiB（LZ4）或 256 KiB（Zstd），至少一条波；`K_g <= 16` 不切流维，否则每块 16 路；Shard 未压缩约 4 MiB，刷新时不足也写出。
- 硬上限，超出即报错：子块 `raw_len` 不超过 16 MiB，单 Shard 的 `raw_len` 之和不超过 1 GiB，头段不超过 256 MiB。

<a id="quality-wire"></a>
### 6.3 留存与质量

位图只说明这条波是否留下。设备质量、状态字按 [§7](#column-zone) 的列保存，不占用位图高位或样本未用位。

---

<a id="column-zone"></a><a id="frame-meta"></a>
## 7. 列区 `COLUMN_ZONE`

除波形外，所有随帧产生的数据都是列。每列在公共定义里声明 `name`（Scan 内唯一，UTF-8 不超过 63 字节）、`role`、`dtype`（`i8`～`u64`、`f32`、`f64`）、`components`（1～16）、`scope`、`nullable` 及可选的 `unit`、`crs_ref`、`at_event`。

| `scope` | 每帧几格 | 例子 |
|---|---|---|
| `frame` | 1 | 时间戳、编码器、换行方向 |
| `event` | 事件数 | 每次发射的设备状态字 |
| `stream` | 全部组的流数之和，按全局流号 `k` | 每束质量、工件表面入射点、界面声时 |

按帧的值适用于该帧全部流，按事件的值适用于该事件的全部流。`at_event` 只用于按帧的列，说明数值在哪次发射时锁存，未知就省略。

| 标准 `role` | 要求 | 含义 |
|---|---|---|
| `timestamp_utc_ns`、`timestamp_mono_ns` | `i64`，1 分量 | |
| `source_trigger_id` | 整数，1 分量 | 设备给出的触发号，已消除回绕 |
| `gap_before` | `u32`，1 分量，可空，按帧 | 本帧之前漏了几帧：0 为确认连续，`0xFFFFFFFF` 为确认有漏但数量未知，空为不清楚 |
| `position`、`nominal_position` | | 参考位置、名义位置 |
| `position_source` | `u8`，1 分量，按帧 | 见 [§5.3](#scan-schemas) |
| `cell` | `i32`，1～3 分量 | 网格坐标 |
| `surface_point` | `f32` 或 `f64`，3 分量 | 声束在工件表面的入射点；求不出为空 |
| `interface_tof_ns`、`window_start_ns` | 浮点，1 分量 | 界面声时、逐条变化的采样起点 |
| `quality` | `u8`，1 分量，不可空 | 0 未报告、1 正常、2 告警、3 不可用。未留存的波不看质量 |
| `device_status` | 整数 | 设备原始状态字 |
| `region_index`、`pass_index`、`scan_direction`、`scan_velocity`、`custom` | | |

`cell`、`surface_point`、`interface_tof_ns`、`window_start_ns`、`quality`、`gap_before`、`position_source` 在一个 Scan 里至多各一列。`cell` 按帧或按流记录。`quality` 与 `position_source` 出现表外的值是错误。

没有声明任何列时不写列区。没有 `quality` 列等于全部“未报告”。

**载荷**：32 字节区头，接 `column_count` 个 48 字节列项，接各列数据段。偏移相对 Record 起点，各段按列的次序存放，每列先数据后位图，起点 8 字节对齐，互不重叠。

- 区头：`scan_index u32`、`column_count u16`、保留 `u16`、`frame_start u64`、`frame_count u32`、保留 `u32`、保留 `u64`。
- 头段为区头加全部列项，长度 `32 + 48 × column_count`，摘要 `head_xxh3` 在目录叶项里。
- 列项按声明顺序，每列一项：

| 偏移 | 类型 | 字段 |
|---:|---|---|
| 0 | `u16` | `column_index` |
| 2 | `u8` | `codec` |
| 3 | `u8` | `valid_mode`：0 全部有值；1 见位图；2 全部为空，没有数据段 |
| 4 | `u8` | `valid_codec`，`0x00` 或 `0x11`，`e = 1` |
| 5 | `u8[3]` | 保留 |
| 8 | `u32` | `data_off` |
| 12 | `u32` | `data_len` |
| 16 | `u32` | `data_raw_len = 格数 × components × frame_count × 元素宽` |
| 20 | `u32` | `valid_off` |
| 24 | `u32` | `valid_len` |
| 28 | `u32` | `valid_raw_len = frame_count × ceil(格数/32) × 4` |
| 32 | `u64` | `data_xxh3` |
| 40 | `u64` | `valid_xxh3` |

数据按 `[格, 分量, 帧]` 排列，`R = frame_count`。位图按 `[帧][格]`，规则与 [§6.2](#wave-shard) 相同。空格的数据填 0。不可空的列 `valid_mode` 必为 0。没有数据段时 `codec`、`data_off`、`data_len`、`data_xxh3` 为 0，`data_raw_len` 仍按公式填写；没有位图时 `valid_` 开头的其余各项全为 0。

列区与 Shard 各自分块，默认最多 4096 帧，刷新时不足也写出。单区数据与位图的 `raw_len` 之和不超过 1 GiB。

---

<a id="index-and-overlay"></a>
## 8. 目录、派生图与旁路

<a id="acquisition-directory"></a>
### 8.1 目录

每次提交的根描述完整状态。写端先追加数据对象，再自下而上写变化的目录页，最后写根；没有变化的页沿用旧位置。读端拿到一个根就能找到该提交的全部内容，不需要重放历史。

**`ROOT` 载荷，96 字节：**

| 偏移 | 类型 | 字段 |
|---:|---|---|
| 0 | `u8[16]` | `file_uuid` |
| 16 | `u64` | `root_seq`，写出本根的提交序号。写入中的文件等于所在槽的序号，封存后比槽的序号小 1 或 2 |
| 24 | `u64` | `page_offset`，顶层页；空目录为 0 |
| 32 | `u64` | `page_xxh3`，空目录为 0 |
| 40 | `u64` | `container_meta_offset` |
| 48 | `u64` | `container_meta_header_xxh3`，即该 Record 信封的 `header_xxh3` |
| 56 | `u64` | `entry_count`，叶项总数 |
| 64 | `u32` | `n_regions` |
| 68 | `u32` | `n_scan_groups` |
| 72 | `u32` | `n_scans`，含已取消 |
| 76 | `u32` | `n_scans_completed` |
| 80 | `i32` | `active_scan`，没有则为 -1 |
| 84 | `u32` | `n_rasters` |
| 88 | `u64` | 保留 |

每个文件都有一条 `CONTAINER_META`，没有内容时为 `{}`。区域、拼接组、Scan 和派生图的序号都从 0 起连续，数量与根里的四项计数相符。每个序号都有自己的叶项，每个叶项占 128 字节，所以打开时就能核对：四项计数之和不超过 `entry_count`，`entry_count × 128` 不超过 `committed_file_size`。

**`INDEX_PAGE`** 恒为 4096 字节：32 字节信封，4064 字节载荷。载荷开头为 `level u16`、`count u16`、保留 `u32`、`subtree_entries u64`，随后 `count` 个条目，剩余填 0 并计入摘要。`level = 0` 为叶，父比子大 1，最大为 7。页不得为空。`page_xxh3` 与 `child_xxh3` 等于所指页信封里的 `payload_xxh3`，即 4064 字节载荷的摘要。

- 键 16 字节：`kind u16`、`group u16`、`scan u32`、`ordinal u64`。按这四个字段的数值依次比较，不是按字节比较。全树键严格递增。下表没有列出的键字段填 0。
- 分支项 32 字节，每页最多 126 项：子树第一个键（16）、`child_offset u64`、`child_xxh3 u64`。整棵子树的键都小于右侧相邻分支项的键，因此每一页在一棵树里只被引用一次。
- 叶项 128 字节，每页最多 31 项：键（16）、`object_offset u64`、`payload_len u64`、`header_xxh3 u64`、`detail`（88，未用填 0）。`payload_len` 与 `header_xxh3` 须和对象信封一致。

| `kind` | 对象 | 键 | `detail` |
|---:|---|---|---|
| 1 | `REGION_DEF` | `ordinal` = 区域序号 | |
| 2 | `SCAN_GROUP_DEF` | `ordinal` = 拼接组序号 | |
| 3 | `SCAN_DEF` | `scan` | `n_frames u64`、`storage_state u8`（0 活动、1 完成、2 已取消）、`end_status u8`（0 进行中、1 正常、2 用户提前、3 故障、4 空段取消）、保留 `u16`、`end_reason_code i32` |
| 4 | `WAVE_SHARD` | `group`、`scan`、`ordinal` = 起始帧 | `frame_count u32`、`head_len u32`、`head_xxh3 u64` |
| 5 | `COLUMN_ZONE` | `scan`、`ordinal` = 起始帧 | 同上三项，再接统计：`flags u32`、保留 `u32`、`time_min i64`、`time_max i64`、`cell_min i32[3]`、`cell_max i32[3]`、`xyz_min f32[3]`、`xyz_max f32[3]`，共 88 字节 |
| 6 | 保留 | | 曾用于排序格索引，见 [ADR-0038](decisions/0038-no-persisted-cell-index.md) |
| 7 | `RASTER` | `ordinal` = 派生图序号 | 保留 `u32`、`head_len u32`、`head_xxh3 u64` |

Scan 状态只有以下组合，`active_scan` 指向唯一的活动 Scan：

| `storage_state` | `end_status` | `n_frames` |
|---|---|---|
| 0 活动 | 0 | 任意 |
| 1 完成 | 1、2、3 | 大于 0 |
| 2 已取消 | 4 | 0 |

**查找**：求不大于 `q` 的最大键。每层进入最后一个首键 `<= q` 的子项，叶内取最后一个键 `<= q` 的条目；全程只走一条路径。按帧查 Shard 时，结果还须同种类、同 Scan、同组，且 `n - ordinal < frame_count`。同一组的 Shard 首尾相接覆盖 `[0, n_frames)`，列区亦然。

**统计**：`flags` 的 `bit 0`、`bit 1`、`bit 2` 依次表示时间、网格、空间范围有效。`zone_stats` 声明了的列，只要区内有非空值就必须置位，范围等于非空值的最小值与最大值；按流记录的列统计全部流，缺少的分量填 0。`xyz` 换算为 `f32` 时下界取不大于它的最大 `f32`，上界取不小于它的最小 `f32`；任一非空值含 `NaN` 时整项不置位。不置位的字段填 0。完整核验重算并要求数值相等，`-0` 与 `0` 视为相等。读端只能用统计排除不可能命中的区，命中与否以列数据为准。

**校验链**：槽 → 根 → 页 → 叶项 → 信封与头段 → 数据段，每一级由上一级给出期望摘要。被引用对象整条位于引用者之前；容器元数据、目录页和叶项所指的对象两两不重叠，因此一个对象只属于一个叶项。`root_xxh3` 经由这条链间接覆盖全部可达内容，但不是整个文件的字节哈希，也不是签名。

定位目录只需读两个槽、根和顶层页，共 `8192 + 128 + 4096 = 12416` 字节，与文件大小、Scan 数和漏过的提交数无关。

<a id="snapshot-record"></a>
### 8.2 派生图 `RASTER`

一张派生图是**同一网格上的若干平面**：幅值、声时等数值，以及状态和来源，都按同样的方式分瓦片、压缩和校验。只允许出现在旁路里。

```text
[0, 32)     信封，flags bit 0 = 1
[32, 48)    json_len u32、保留 u32、tile_count u64
[48, …)     定义 JSON
[…]         瓦片表，每项 32 字节，起点 8 字节对齐，空隙填 0
[…]         瓦片数据，起点 8 字节对齐
```

头段从偏移 32 到瓦片表末尾，摘要在目录叶项里，不超过 256 MiB。瓦片项：`rel u64`、`stored_len u32`、`raw_len u32`、`stored_xxh3 u64`、`codec u8`、保留 7 字节。

```json
{
  "raster_id": "C1", "name": "底波幅值",
  "source_scans": [ { "scan_index": 0, "scan_id": "S1" } ],
  "layout": { "type": "grid", "height": 800, "width": 1200, "tile_height": 256, "tile_width": 256,
              "crs_ref": "workpiece_uvw_mm",
              "row_axis": { "name": "V", "origin": 0, "step": 0.5, "unit": "mm" },
              "col_axis": { "name": "U", "origin": 0, "step": 0.5, "unit": "mm" } },
  "planes": [
    { "name": "amp", "role": "value", "dtype": "f32", "unit": "percent_fsh", "quantity_kind": "amplitude" },
    { "name": "status", "role": "status", "dtype": "u8" },
    { "name": "frame", "role": "source_frame", "dtype": "u64" }
  ],
  "parameters": {}
}
```

- 必填 `raster_id`（文件内唯一）、`source_scans`（至少一项，指主文件中已完成的 Scan）、`layout`、`planes`。`parameters` 记录生成参数，本规范不解释。
- `layout.type`：`grid` 必填上例的尺寸、`crs_ref` 和两条轴；`points` 必填 `count`、`tile_points`、`crs_ref`，等同 `height = count`、`width = 1`、`tile_height = tile_points`、`tile_width = 1` 的网格，并且必须有一个 `coord` 平面。尺寸都为 1～`2^32 - 1`。
- 平面必填 `name`（图内唯一，UTF-8 不超过 63 字节）、`role`、`dtype`；`components` 为 1～16，缺省为 1。`status`、`source_*` 只有 1 个分量，可带 `of`，写明只适用于哪个 `value` 平面，缺省适用于全部；其他平面不带 `of`。对每个 `value` 平面，同一个 `role` 至多适用一个平面。

| `role` | `dtype` | 含义 |
|---|---|---|
| `value` | 任意 | 数值，至少一个。`unit`、`quantity_kind` 必填。状态不是“有效”的格填 0 |
| `status` | `u8` | 必须有，每个 `value` 平面恰好对应一个：0 未填、1 有效、2 未检出、3 输入不可用、4 输入未留存、5 位置无效 |
| `source_frame` | `u64` | 来源帧号，没有来源为全 1 |
| `source_stream` | `u32` | 来源的全局流号 `k`，没有来源为全 1 |
| `source_scan` | `u32` | 来源 Scan 序号，没有来源为全 1。来源 Scan 多于一个，且某个 `value` 平面有 `source_frame` 或 `source_stream` 时，该平面必须有它 |
| `source_flags` | `u8` | `bit 0` 可追溯到波形、`bit 1` 多候选中选出、`bit 2` 由多来源合成 |
| `coord` | `f32`、`f64`、`i32` | 仅 `points`，1～3 个分量 |

每个平面按 `tile_height × tile_width` 切开，边缘瓦片取实际剩余大小；瓦片内按 `[分量, 行, 列]` 排列，`R` 为一个分量的元素数，编码同 [§6.1](#waveform-shards)，单瓦片不超过 16 MiB。瓦片表没有编号，**第 `i` 项的含义由次序决定**：先按平面次序，再按瓦片行、瓦片列；`tile_count` 必须等于平面数乘以瓦片行数乘以瓦片列数；乘积可能超出 64 位，应先用头段上限约束再相乘。瓦片数据按同一次序存放，互不重叠。

<a id="overlay-handoff"></a>
### 8.3 旁路

旁路是**同一种容器**：`file_role = 2`，`source_file_uuid` 指向主文件，目录里只有派生图。头部、目录、提交和封存规则都与主文件相同。它没有 Scan，封存时至少有一张派生图。

配对时核对 `source_file_uuid`；`optional_features bit 0` 置位时，还要求 `source_root_xxh3` 等于主文件封存后的 `root_xxh3`。写端在新建和封存旁路时，若主文件已经封存就填写这两项；否则留空，只按文件标识配对。正常封存时读不到主文件应当报错；带失败标记封存以保住内容为先，可以留空；事后补封存没有主文件可读，只沿用已有的值。派生图的身份是 `(所在文件的 file_uuid, raster_id)`。旁路里可以有多张，调用方须明确指定，读端不按时间或挂载顺序代选。

主文件封存后不再改变任何字节。在主文件尾部追加派生图、锁档和精简副本已推迟，见 [ADR-0037](decisions/0037-one-container-one-directory.md)；届时以新的必要能力位引入。

---

<a id="durability-protocol"></a>
## 9. 提交、封存与恢复

**一次提交**：

1. 追加数据对象、变化的目录页和新根；
2. 同步文件；
3. 写入第 `(commit_seq - 1) % 2` 槽；
4. 再次同步，然后才向调用方报告成功。

任何时刻至少有一个槽指向已经落盘的完整状态，所以进程被杀、操作系统崩溃或掉电后，都能回到最后一次报告成功的提交，前提是设备如实执行同步。第 1、2 步失败，确定没有发布；第 3、4 步失败，结果未知。写错误后写端不再继续。

| 操作 | 是否提交 |
|---|---|
| 创建文件 | 是；目录根为空，另同步所在目录 |
| 声明区域、拼接组，开始 Scan，追加帧 | 否，随下一次提交生效 |
| 刷新、完成 Scan、取消空 Scan、写派生图 | 是 |
| 封存 | 是，见下 |

没有新内容时，刷新直接成功，不产生提交。

**封存**只改头部：依次执行两次第 3、4 步，两个槽都写成 `lifecycle = 1`，序号各加 1，根和 `committed_file_size` 不变。两个槽都带封存标记后，任一槽损坏都不会让文件退回“写入中”。此前若有未提交内容，先照常提交。要求没有活动 Scan，且至少一个 Scan 已完成。

**带失败标记封存**的写法相同，`lifecycle = 2` 并写明错误码，要求至少有一帧已提交；活动 Scan 保持未完成。它不追加任何数据，因此磁盘写满后仍可能成功。上一次提交结果未知时不能直接执行，须关闭后走事后补封存。

<a id="reopen-recovery"></a>
**只读恢复**固定一个提交，不改动文件。逐 Scan 报告：

| 项 | 含义 |
|---|---|
| `declared_frames` | 目录记录的帧数；目录页损坏则为未知 |
| `verified_prefix` | 从第 0 帧起连续验通的帧数，取所有组与列区的共同前缀；还没有检查则为未知 |
| 首个阻断点 | 位置、对象和错误类别。其后的帧是“未证实”，不等于全部损坏 |

坏块不改写成缺失，质量告警不缩短前缀，不支持的 Pattern 单独报告。

**事后补封存**只用于没有写者、且至少有一帧已提交的未封存文件：取得写者锁，重读两个槽，沿目录核对全部页、定义、Shard 与列区的头段；**把选中的槽原样重写一遍并同步**，再按失败标记封存。选中的槽可能只在系统缓存里，直接覆盖另一个槽，断电后两个槽就都不可用；只同步而不重写也不够，因为同步曾经报错的页会被系统当作已经写好，不再补写。

已封存的文件也可以执行：核对两个槽后重写选中的槽，再补齐或重写另一个槽，封存状态与错误码不变。因此补封存中途报错或中断后，重复执行即可。物理文件可以比 `committed_file_size` 长，多出的部分没有发布过，读端忽略，补封存也不必截掉它。

**写者互斥**：写者在文件偏移 `2^63 - 2` 处取得 1 字节排他锁并保持到关闭。Linux 用 `F_OFD_SETLK`，Windows 用 `LockFileEx`；两者都按打开的句柄互斥，同一进程内重复打开也会被拒绝。读者不加锁。只支持本地文件系统。

**写端义务**：以下规则在文件里看不出来，读端无法核对——先同步数据再写槽、最后才报告成功；没有变化的旧页不改写；真实的全零波照常留存，未留存的波如实标记；质量、漏帧和位置来源如实填写。

---

<a id="worked-examples"></a>
## 10. 样例

### 10.1 位重排手算

4 个 `u8` 样本不足 8 个，没有平面，原样输出。取 8 个 `u8` 样本 `[1,2,3,4,5,6,7,8]`，一段，预处理 2：

- 差分 `[1,1,1,1,1,1,1,1]`，折叠后 `[2,2,2,2,2,2,2,2]`；
- `P = 1`，8 个平面各 1 字节。只有第 1 位为 1，所以输出 `00 FF 00 00 00 00 00 00`。

`i16` 样本 `[0,-1,0,...]`：差分 `0, 0xFFFF, 1`，折叠后 `0, 1, 2`。

### 10.2 样例文件

`tools/uss_ref.py` 是只凭本文写成的独立 Python 实现，`tests/fixtures/` 是它生成的小文件。两种实现互相读取对方的文件，逐字节比较波形、列和位图，见[验证计划](SPEC_TEST_PLAN.md)。
