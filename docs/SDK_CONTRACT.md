# SDK 双层工程合同、C11 ABI 边界与交付规格

状态：对应 Spec `0.4-draft` / Wire `1.0-draft`。本文规定调用方可依赖的接口、生命周期和发行边界；下列函数为接口草案，尚未冻结 ABI。

<a id="scope-matrix"></a>
## 1. 交付边界

`uss_core` 先覆盖单晶/PA 全波、CLI 和核心绑定；`uss_views` 建立在公开 Core 接口之上。其余模式和绑定的交付顺序见[实施计划](IMPLEMENTATION_PLAN.md)，门禁见[验证计划](SPEC_TEST_PLAN.md)。GPU 压缩直通是 Core 的供数合同，不要求调用机安装 GPU 运行时。

<a id="pattern-access"></a>
### 公共访问与专属解释

按 [PAT-01](DATA_SPEC.md#pat-01) 分离**当前库支持什么**与**当前 Scan 可做什么**。库能力查询描述前者，枚举与 Scan 摘要须让调用方得知后者（包括 Pattern 身份、版本、专属支持状态及公共布局）。不为此在 `open` 预读全部定义。行为如下，名称和 C 结构尚未冻结：

| 遇到的情况 | 公开行为 |
|---|---|
| 未知容器主版本或必要能力 | 拒绝打开；不是缺少 Pattern |
| 公共表示受支持，Pattern 未安装或不支持该版本 | 可枚举该 Scan、导出原定义、按逻辑身份读样本、留存位、质量、设备报告及启用的帧元。依赖专属解释的请求明确报不支持，不把流号猜作阵元号或声束角度 |
| 可以解释信号，缺某项标定、坐标或时间转换依据 | 仍可读已知单位和参考下的数据，只将相应换算标为不可用；不以零、单位矩阵或名义参数冒充实测 |
| 必需公共编码不受支持 | 不返回猜解的数据；必要能力位在打开时检查，其他在使用该表示前报不支持 |
| 公共结构损坏、校验不符或已支持 Pattern 违反约束 | 在相应验证点报错；不得以“未安装”、缺失位或质量告警绕过 |

`inspect`、`verify` 和恢复报告须区分公共存储检查与专属校验。缺解释器时明确指出哪些 Scan 的专属校验未执行；不能把“可达数据全部验通”写成“全部领域约束通过”。本轮只确定第三方 Pattern 的读取边界，创建与注册见 [D-23](DECISION_DIRECTIONS.md#pattern-write)。

<a id="build-architecture"></a>
## 2. CMake 双层物理隔离与静态自包含分发

1. **双模块严格解耦**：
   - `uss_core`（静态库 target）：实现单文件容器、编码、索引、并发 I/O 与验证，对外公开唯一纯 C11 头文件 `include/uss_core.h`。
   - `uss_views`（静态库 target）：实现 A/B/C/D/S 视图、SIMD 物理换算与 3D 空间索引，**在 CMake 中严格仅链接 `uss_core` 公开接口**（严禁 `#include` `uss_core` 内部私有头，不触碰磁盘布局），对外公开 `include/uss_views.h`。
   - 发行共享单库（Linux `libuss.so` / Windows `uss.dll`）：将 `uss_core` + `uss_views` 与静态依赖打包为一个自包含单库（体积参考目标：Core 静态库 <1 MB、发行共享库约 1–2 MB；尚无实测，不是格式符合性门槛），仅导出 `uss_core_*` 与 `uss_views_*` 符号，隐藏全部第三方符号。
2. **极简第三方依赖（零 HDF5 / 零 Vulkan / 零 CUDA 硬链接）**：
   - 仅静态链接 `libzstd`、`liblz4`、`xxhash` 与轻量 JSON 解析器（如 `yyjson`）；
   - GPU 解压伴随层（Batch 4）作为独立可选动态模块或按需加载组件，绝不让无独显工控机无法加载 `uss.dll`/`libuss.so`。
3. **跨平台发行基线**：
   - Linux x64：锁定低 `glibc` 容器（如 `manylinux_2_28`），启用 `-static-libstdc++ -static-libgcc -fvisibility=hidden -Wl,--exclude-libs,ALL`；
   - Windows x64：MSVC **`/MT` 静态 CRT** + `.def` 显式导出表，全路径统一以 UTF-8 转 UTF-16 调用 Win32 `*W` API（支持非 ASCII 中文路径与 `\\?\` 长路径）。

---

<a id="c-abi-lifecycle"></a>
## 3. 双层纯 C11 ABI 契约与生命周期状态机

### 3.1 C11 ABI 通用铁律（`API-01` / `ADR-0010`）
1. 不透明句柄（`uss_writer_t*`、`uss_appender_t*`、`uss_reader_t*`、`uss_sidecar_writer_t*`），不暴露任何 C++ 类型或异常（全部 `extern "C"` 入口内捕获异常转错误码）。
2. 调用参数的逻辑偏移、帧号、计数与缓冲字节数统一用 `uint64_t` / `int64_t`；调用方缓冲统一用 `(void* ptr, uint64_t byte_len)` 描述并校验容量；定长 GPU 描述符的局部 u32 字段不用于表示整批长度（适配 >2 GiB 非托管缓冲与 Vulkan/CUDA 映射内存）。
3. 全部选项结构体以 `uint32_t struct_size` 开头，尾部追加演进；未识别 `flags` 位立即报错 `USS_ERR_UNSUPPORTED_FLAG`。
4. **错误码与提交状态分离**：稳定错误码按大类分段（`0 = OK`, `1xx = 参数/状态`, `2xx = 边界/容量/暂存预算`, `3xx = I/O/锁`, `4xx = 格式/版本/能力不支持`, `5xx = 校验/损坏`）；全部写入与提交类函数均通过 `uss_commit_status_t* out_commit` 独立返回 `USS_COMMIT_COMMITTED / NOT_COMMITTED / UNKNOWN`。
5. **元数据传入与读出**：写入方通过强类型 C11 结构传入最小解码必填核，可选物理表与 `VendorExtension` 走 UTF-8 JSON。读出时，高频标量/定长描述（容器摘要、Scan 摘要、流组布局、`SignalDescriptor`、位置声明）直接填调用方栈结构体；含嵌套变长数组的完整定义（`ContainerMeta`、`Region`、`ScanGroup`、`ScanDefinition`、`SnapshotDefinition`）通过两段查长/填充接口导出只读 UTF-8 JSON 字节，彻底避免纯 C11 嵌套指针树内存释放负担。

### 3.2 句柄生命周期

图中转换描述调用结果，不展开两道同步屏障；写入顺序以 [Wire 提交协议](WIRE_FORMAT.md#durability-protocol) 为准。

```mermaid
stateDiagram-v2
    state "① 原始采集容器 (uss_writer_t)" as Acq {
        [*] --> FileOpen: create_acquisition (发布含 ContainerMeta 的初始空目录)
        FileOpen --> FileOpen: declare_region / declare_scan_group / write_companion_snapshot
        FileOpen --> ScanActive: begin_scan (发布新定义及活动 Scan)
        ScanActive --> ScanActive: append_frames (接收帧，不承诺发布)
        ScanActive --> ScanActive: flush (发布含新帧和水位的目录根)
        ScanActive --> FileOpen: complete_scan (需 N>=1; 写尾块+CellIndex + fsync + SB)
        ScanActive --> FileOpen: cancel_empty_scan (仅 N==0; 标记 CANCELLED_EMPTY + fsync + SB)
        FileOpen --> Sealed: seal (需 n_scans_completed>=1; 写 Manifest + 锁采集区指纹 + fsync)
        ScanActive --> WriteFailed: 任一写/Flush/完成 I/O 错
        FileOpen --> WriteFailed: 任一写/快照/封存 I/O 错
        WriteFailed --> SealedWithFailure: seal_with_failure (非空且满足 LIF-01; Manifest + 同步发布失败封存槽)
        WriteFailed --> Aborted: abort_and_close / 无法安全失败封存 (交 RECOVER_READONLY)
        FileOpen --> Aborted: abort_and_close
        ScanActive --> Aborted: abort_and_close
    }

    state "② 尾部扩展追加 (uss_appender_t)" as Ovl {
        [*] --> OverlayOpen: open_overlay_appender (仅主文件; 要求 SEALED/SEALED_WITH_FAILURE 且 archive_locked==0 + 排他写锁)
        OverlayOpen --> OverlayOpen: append_snapshot / append_spatial_index_3d (同步发布扩展条目)
        OverlayOpen --> ArchiveLocked: lock_archive (同步发布 archive_locked=1)
        OverlayOpen --> OverlayClosed: close
        OverlayOpen --> OverlayFailed: 写 I/O 错 (禁重试，仅 close；旧提交完好)
    }

    state "③ 同构独立旁路 (uss_sidecar_writer_t)" as Sidecar {
        [*] --> SidecarOpen: create_overlay_sidecar (强绑 source_file_uuid + 可选 seal_xxh3)
        SidecarOpen --> SidecarOpen: append_snapshot / append_spatial_index_3d
        SidecarOpen --> SidecarSealed: seal (需 n_overlay_entries>=1; 同步封存并锁档)
        SidecarOpen --> SidecarAborted: abort_and_close / I/O 错
    }
```

- **④ 只读视图（`uss_reader_t`）三种显式打开意图**：
  - `USS_OPEN_SEALED_ONLY`（默认）：仅接受 `SEALED` 与 `SEALED_WITH_FAILURE`，拒绝 `LIVE_WRITING`；支持可选挂载 0..N 个同构旁路文件（核对 `source_file_uuid`）。
  - `USS_OPEN_LIVE_READ`：接受 `LIVE_WRITING` 或已封存状态。`uss_core_reader_refresh()` 直接验证并切到新提交（含从采集根切到 Manifest），不要求保留或回放中间提交。未刷新或刷新失败时，原句柄仍使用旧视图。
  - `USS_OPEN_RECOVER_READONLY`：原地只读诊断（含未封存崩溃文件，也接受已封存状态），按最新有效 `Superblock` 槽读取已提交前缀并可逐 Scan 输出诊断报告。

---

<a id="api-surface"></a>
## 4. `uss_core.h` 与 `uss_views.h` 核心接口分区

### 4.1 底层 `uss_core.h`（Batch 1 完整落地）
- **自省与错误**：`uss_core_get_version()`、`uss_core_query_capabilities()`、`uss_core_error_name()`。
- **采集写入**：`create_acquisition`、`declare_region`、`declare_scan_group`、`begin_scan`、`append_frames`、`flush`、`complete_scan`、`cancel_empty_scan`、`write_companion_snapshot`、`seal`、`seal_with_failure`、`abort_and_close`。
- **尾部扩展与同构旁路**：`open_overlay_appender`、`appender_write_snapshot`、`appender_write_extension_blob`（供 `uss_views` 写入 3D 索引）、`appender_lock_archive`、`appender_close`；以及 `create_overlay_sidecar` 对应写/封存接口。
- **读取、刷新与旁路挂载**：`open_reader(path, open_flags, ...)`、`reader_attach_sidecar(reader, sidecar_path)`、`reader_refresh(reader)`、`reader_close`。公开接口须能枚举伴生快照与已选扩展容器中的条目，并按显式快照 ID / 扩展条目读指定版本；`source_file_uuid` 仅作来源校验。
- **元数据与寻址查询**：`get_container_info`、`get_scan_summary`、`get_group_layout`、`get_signal_descriptor`、`get_json_metadata`（ContainerMeta/Region/ScanGroup/ScanDef/SnapshotDef）、`query_frame_meta_zones`（Zone Map 剪枝）、`query_cell_index`（二分定位并枚举全部匹配帧）、`query_read_buffer_sizes`。
- **通用切片 `push` 与 GPU 直通**：
  - `read_frames_push(reader, scan_idx, frame_sel /*连续或离散*/, group_sel, k_range, s_range, dst_buffers, staging_budget, flags)`；
  - `read_raw_subchunks_push(reader, scan_idx, group_idx, frame_sel, k_range, raw_dst_ptr, raw_dst_cap, UssSubChunkDesc* desc_out, desc_cap, ...)`（`UssSubChunkDesc` 严格 `std430` 32B，16B 载荷对齐，直接通吃 Vulkan Staging/ReBAR Buffer 与 CUDA Pinned Memory）；
  - `query_subchunk_extents(...)`（区分 4 KiB 对齐的 Shard 范围与其中 16B 对齐的子块偏移，不保证每个子块独立满足直接 I/O 对齐）；
  - `read_snapshot_tile_push(...)` 与 `read_extension_blob_push(...)`；先按[交付键](WIRE_FORMAT.md#overlay-handoff)解析到所选容器和不可变对象，不接受隐式“最新”。
- **核验与运维**：`verify_file(path, verify_flags, out_report)`、`compact_file(src_path, dst_path, selected_overlays)`、`repair_seal_crashed_file(path, ...)`。

<a id="waveform-io"></a>
#### 从写入到查回一条波形

1. `begin_scan` 分别接收逻辑定义、Pattern 专属参数及写入选项。按 [WAV-01](DATA_SPEC.md#wav-01) 和首批 Pattern 校验；未知信号、无可解释时间轴、缺必要映射均在发布 Scan 前拒绝。已知计数不要求附加物理标定。SDK 能验证声明与约束，不能从原码检测出写入方虚构的采样率。
2. `append_frames` 按声明的逻辑组交付样本、逐行完整留存位和已启用的关联数据。采集方保证样本完整，提交质量结论及设备原报告与范围；不能用 `valid=0` 表达一条需要保留的异常波。短缓冲、作用范围越界等可检测的前置错误返回错误与 `NOT_COMMITTED`，整批不接收。正常接收与发布仍按 [IO-01](DATA_SPEC.md#io-01) 区分。
3. `read_frames_push` 与 `read_raw_subchunks_push` 都须能按同一固定视图、同一逻辑选择取得质量及原报告关联；查长包含所请求的附加输出。质量对应请求行与逻辑流，不按物理子块去重；重复请求保留对应关系，共享原报告可通过引用取得。质量和原报告目标同样适用[预算及失败后条件](#read-delivery)。物理块接口不改变逻辑来源。
4. `uss_views` 按位置选代表时执行 [QUAL-01](DATA_SPEC.md#qual-01)，返回选择结果的质量，告警不能静默丢弃。无候选与读取出错分报。按原始身份或快照实际来源查回时不重选；即使质量明确不可用，也可读取留存原码供复核。

<a id="raw-batch"></a>
#### 同一次选择的解码输出与压缩直通

固定 Reader 的提交。CPU 输出每组为 `[请求行 i, 所选局部流, 所选样本]`，位图保留全组 `q` 编号与逐行 32 位字，裁切样本时也不把有效位重新编号；离散帧按调用方的原顺序重复。raw 路径则选**一组**，交付命中的完整物理子块（包括块中的其他帧/流及全长 S），不把压缩字节冒充裁切后的样本。以下 `k_range` 是逻辑组内流范围，不需要已安装 Pattern。推导目标视窗需要以下公开输出：

| 输出 | 含义 |
|---|---|
| `raw_bytes`、32B `UssSubChunkDesc[]` | 按 `(Shard.frame_start, 子块在尾表中的序号)` 升序，命中的同一物理子块只交付一次。描述符的 8 个 `u32` 按 [Wire §6.1](WIRE_FORMAT.md#waveform-shards) 排列，**仅第一个字改为在输出段内的偏移**；非空块起点和段起点 16B 对齐，每块末尾补零至 16B（含最后一块），`stored_len/hash` 不含补齐。哨兵 `stored_len=0, offset=0`，不占字节，保留几何；非空首块也可从偏移 0 开始，故不能单凭 offset 判空 |
| Shard 段表 | 每段给出 `raw_base`（相对整份 `raw_bytes` 的 **u64 字节偏移**）、`first_desc, desc_count, shard_frame_start`（u64）、`codec_id, elem_size`。整段内相对偏移可用 u32 表示；不能表示时必须分段或报不可表示，不能截断。组布局/描述提供 `K_g,S_g,dtype`。磁盘 extent 只从 `query_subchunk_extents` 取得，不使用输出段偏移发磁盘 I/O |
| 行与有效性 | 行 `i` 的绝对帧号即 `frame_indices[i]` 或 `start+i`，与返回的**全组**有效位图行 `ceil(K_g/32)*4` 及所请求的帧元行一一对应。令 `f0=shard_frame_start+desc.frame_offset_in_shard`；在描述符的帧区间和束区间内，用 `(q-k_start, frame[i]-f0, s)` 索引 `[k_count,F_sub,S_g]`。重复请求复用同一描述符，不省略重复的逻辑行 |

查长与填充使用同一提交、同一选择和输出选项；查询分别返回**含填充**的 raw 字节数、段数、描述符数、位图字节数、所请求的帧元及质量关联输出容量和所需对齐。填充时重验水位、参数、每个容量与地址对齐；两次调用之间刷新过视图须重新查询或拒过期计划。raw 成功表明所交付的存储字节、目录、位图及所请求的关联验通，不等于 SDK 已替 GPU 解码。留存的全零波不能因值为零被转成哨兵。

### 4.2 上层 `uss_views.h`（Batch 2 整体建设，仅消费 `uss_core.h`）
- **超声五视图标准读取**：`read_ascan`、`read_ascan_from_snapshot_pixel`、`read_sscan`、`read_bscan`、`read_dscan`、`read_cscan_snapshot`。
- **物理换算与坐标系**：`decode_signal_to_f32` 执行位提取、符号扩展及线性或 dB 标度。触限输出必须区分每侧的可判断范围和逐点命中结果（[QUAL-01](DATA_SPEC.md#qual-01)）；无阈值仍可换算，不能只返回一张全零掩码。设备原报告另行读取。`decode_encoder_positions` 和 `transform_points_3d` 处理编码器与已声明的刚体链。
- **3D 空间索引与多回波**：`build_spatial_index_3d`（写入 `uss_core` 尾部扩展或旁路）、`query_spatial_candidates_3d`（按 `(x,y,z)` 与半径/包围盒返回 `0~N` 候选）、`select_representative_waveforms`（内置策略 + 可插拔 C 函数回调）。

---

<a id="concurrency-io"></a>
## 5. OS 写者排他锁与无锁并发 I/O 协议

1. **仅写者间互斥（读写零阻塞）**：
   - 进程内按 OS 文件唯一身份登记（Linux `(st_dev, st_ino)`；Windows `GetFileInformationByHandle` 的 `(dwVolumeSerialNumber, nFileIndexHigh, nFileIndexLow)`），禁止按路径字符串查重；
   - 跨进程在写者独立常驻 OS 句柄上对文件数据区外单字节哨兵偏移（`offset = INT64_MAX - 1, len = 1`）加排他锁：Linux 用 `F_OFD_SETLK(F_WRLCK)`，Windows 用 `LockFileEx(LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY)`；
   - Reader 打开文件**不加任何阻塞锁**（Linux `O_RDONLY`；Windows `CreateFileW(..., GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, ...)`），写者也使用相同共享标志，因此 Windows/Linux 均原生支持边写边读与尾部追加。
2. **多核并发读盘**：
   - Linux 用多线程并发 `pread(fd, ...)`；Windows 读句柄使用 `FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS`（每次并发 `ReadFile` 配独立 `OVERLAPPED` 或每工作线程独立只读句柄），避免同步句柄内核串行化。

<a id="read-delivery"></a>
**调用级预算和交付点（[ADR-0029](decisions/0029-push-delivery-modes.md)）。** `staging_budget` 限制本调用所有 worker 同时占用的临时内存之和，包括读入的压缩数据、目录/重排临时表、解码工作区和待交付各输出；不含调用方提供的目标。不得借全局缓存或临时文件隐藏本调用的暂存。交付阶段只向有效的调用方内存复制，不在此时发起设备传输或回调。调用期间目标须可写、互不重叠且不与输入别名；GPU 映射内存的可写性和消费同步由调用方保证。

| 公开模式 | 接收与失败后条件 |
|---|---|
| 默认原子 | 预检范围、容量和预算；可降低并发以适配预算。所有可能失败的 I/O、校验、必要解码、长度核对和绑定封送须在第一次写数据目标前完成；最后仅复制已就绪的结果。若峰值无法满足预算，在改动目标前拒绝。错误码、所需容量等诊断非数据目标 |
| 显式 `USS_READ_FLAG_STREAMING_NO_ROLLBACK` | 仍预检选择、容量、溢出并遵守工作区预算；允许分块直写。中途失败须报错，整次输出不可当成功结果消费，不承诺有效部分的长度。工作区连一个必需块也容不下则拒绝 |

大于 2 GiB 是 64 位寻址能力，不是单次默认请求必能放进预算的保证。默认可分批，每批独立原子；不定义公开 `TWO_PASS` 标志，不用“先验一遍”放宽失败后条件。

---

<a id="bindings-cli"></a>
## 6. 语言绑定与 `uss-cli` 合同

- **C++20 便利层**：header-only（`include/uss/core.hpp`、`include/uss/views.hpp`），RAII 句柄管理 + `std::span`，以 C++20 可用的返回类型透传错误与提交状态。
- **`.NET` 多目标绑定（`net10.0` + `net48` x64，Batch 1 落 `uss_core`，Batch 2 补 `uss_views`）**：
  - 全句柄 `SafeHandle` 封装（同时文档要求 `using`/`Dispose`）；
  - 原生写入前先完成全部可失败托管封送，原生返回 `COMMITTED` 后封装异常仍透出已提交状态；
  - 底层 `push` 暴露 `(IntPtr/void*, ulong)` 突破 `.NET 4.8` 单数组 ~2 GiB 上限并无缝对接 UMS `Batch-of-SoA` 非托管池与 Vulkan/CUDA 映射内存；另提供 `Span<T>`/`T[]` 安全便利重载。
- **Python 绑定（Batch 3）**：基于 C ABI 封装，直接写入 `numpy.ndarray`（支持零拷贝缓冲协议）返回 A/B/C/D/S 视图。
- **`uss-cli` 命令行工具（Batch 1 同步交付）**：
  - `uss-cli inspect <file> [--json]`：打印 Superblock 状态、双区偏移、原始区指纹、Region/ScanGroup/Scan/快照/扩展版本链摘要；
  - `uss-cli verify <file> [--acq-only]`：有界内存流式全盘核验 `XXH3` 与原始采集区完整性指纹；
  - `uss-cli recover <file> [--repair-seal]`：原地只读诊断崩溃未封存文件（零修改），仅显式 `--repair-seal` 才允许修改；先取得同一写者锁并复查未封存状态，再按失败封存协议处理已提交前缀与残尾。活动写者持锁时拒绝修复；
  - `uss-cli compact <src> <dst> [--keep-overlay <id>...]`：从固定的已封存主文件向新路径导出原始区与显式选择的扩展（`id` 为该主文件内的 `entry_uuid`，不指定则不保留尾部扩展）。输出为[同身份锁档副本](WIRE_FORMAT.md#overlay-handoff)，不打包旁路、不修改源文件。

---

<a id="versioning"></a>
## 7. 版本解耦与 `1.0` 冻结门禁

| 版本轴 | 格式 | 兼容规则与演进门禁 |
|---|---|---|
| **容器格式版本** | `format_major.format_minor` | 同 `format_major` 下新 `minor` 仅允许向后兼容扩展或声明 `required_features`；未知 `format_major` 或未知必要位强制拒绝 |
| **Pattern Schema 版本** | 每个 Pattern 的 `schema_major.schema_minor` | 按 [Scan 的支持状态](#pattern-access) 分派，不能把专属版本不支持当成公共数据不可读。不得在同一版本下重解释旧字段；改变存储策略不升级 Pattern。具体兼容范围待 D-20 |
| **SDK 库版本** | SemVer `lib_major.lib_minor.lib_patch` | `0.x` 允许快速迭代不启重型 ABI 门禁；自 **`1.0-rc` / `1.0.0`** 起冻结 `uss_core.h` 与 `uss_views.h`，启用 Linux `SONAME`/版本脚本（`USS_1.0`）/ CI `abidiff` 与 Windows 固定 `.def` 导出表 |
