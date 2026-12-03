# SDK 双层工程合同、C11 ABI 边界与交付规格

状态：已依据 [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md) 定型（配套 Spec `0.4-draft`、[WIRE_FORMAT.md](WIRE_FORMAT.md) `1.0-draft` 与 [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)）。本文集中规定分批交付矩阵、CMake 双层构建隔离、`uss_core.h` / `uss_views.h` 边界与状态机、OS 写锁与并发 I/O、`.NET`/Python/`uss-cli` 规范及版本门禁。

---

<a id="scope-matrix"></a>
## 1. 分批次交付矩阵（排期 C）

| 批次 | 目标模块与核心交付 | 验收重点 |
|---|---|---|
| **Batch 1** | **完整 `uss_core` 底层引擎 + `uss-cli` + Linux/Windows `.NET 4.8` & `net10.0` 闭环** | 原生 Append-Only 双区单文件、两级 Shard/Sub-Chunk、连续+离散裁切 `push` 读、GPU 原始压缩直通原语、`LIVE_READ` 边写边读、`RECOVER_READONLY` 崩溃直读、单晶/PA 全波、伴生/尾部/旁路快照、`CellIndex` + Zone Map、`ARCHIVE_LOCKED`、`uss-cli`（`inspect`/`verify`/`recover`/`compact`） |
| **Batch 2** | **完整上层 `uss_views` 领域层（含 C++ / `.NET` 薄封装）** | `ReadAScan` / `ReadSScan` / `ReadBScan` / `ReadDScan` / `ReadCScanSnapshot`（像素追 A 波）、多核 SIMD `SignalDecoder`、`crs_transforms` 刚体链工具、3D 空间索引构建（追加至尾部或旁路）与可插拔多回波代表选择 |
| **Batch 3** | **Python 生态 + 规模/可靠极限验收** | 官方 Python 绑定（零拷贝 `numpy` A/B/C/D/S 视图）、>100 GB 超 RAM / 随机 `SIGKILL` / 跨进程 SWMR / `libFuzzer` 解析安全压测、可选 `.nde` 互转工具 |
| **Batch 4** | **全模式家族 + Vulkan 优先 / CUDA 其次 GPU 解压伴随层** | `FMC`、`FeatureOnly` / `wave_and_feature`（流式硬件特征与选择性留波）；跨厂商 Vulkan Compute（SPIR-V：`LZ4`/可选 `GDeflate` + `unshuffle`，N 卡可选 `VK_NV_memory_decompression`）及 CUDA `nvCOMP` + GDS 端到端一致性与吞吐基准 |

---

<a id="build-architecture"></a>
## 2. CMake 双层物理隔离与静态自包含分发

1. **双模块严格解耦**：
   - `uss_core`（静态库 target）：实现单文件容器、编码、索引、并发 I/O 与验证，对外公开唯一纯 C11 头文件 `include/uss_core.h`。
   - `uss_views`（静态库 target）：实现 A/B/C/D/S 视图、SIMD 物理换算与 3D 空间索引，**在 CMake 中严格仅链接 `uss_core` 公开接口**（严禁 `#include` `uss_core` 内部私有头，不触碰磁盘布局），对外公开 `include/uss_views.h`。
   - 发行共享单库（Linux `libuss.so` / Windows `uss.dll`）：将 `uss_core` + `uss_views` 与静态依赖打包为一个自包含单库（库体积目标 `< 1–2 MB`），仅导出 `uss_core_*` 与 `uss_views_*` 符号，隐藏全部第三方符号。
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
2. 所有偏移、帧号、计数与缓冲字节数统一用 `uint64_t` / `int64_t`；调用方缓冲统一用 `(void* ptr, uint64_t byte_len)` 描述并校验容量（适配 >2 GiB 非托管缓冲与 Vulkan/CUDA 映射内存）。
3. 全部选项结构体以 `uint32_t struct_size` 开头，尾部追加演进；未识别 `flags` 位立即报错 `USS_ERR_UNSUPPORTED_FLAG`。
4. **错误码与提交状态分离**：稳定错误码按大类分段（`0 = OK`, `1xx = 参数/状态`, `2xx = 边界/容量/暂存预算`, `3xx = I/O/锁`, `4xx = 格式/版本/能力不支持`, `5xx = 校验/损坏`）；全部写入与提交类函数均通过 `uss_commit_status_t* out_commit` 独立返回 `USS_COMMIT_COMMITTED / NOT_COMMITTED / UNKNOWN`。
5. **元数据对称读出原则**：高频标量/定长描述（容器摘要、Scan 摘要、流组布局、`SignalDescriptor`、位置声明）直接填调用方栈结构体；含嵌套变长数组的完整定义（`ContainerMeta`、`Region`、`ScanGroup`、`ScanDefinition`、`SnapshotDefinition`）通过两段查长/填充接口导出只读 UTF-8 JSON 字节，彻底避免纯 C11 嵌套指针树内存释放负担。

### 3.2 四条完整生命周期状态机

```mermaid
stateDiagram-v2
    state "① 原始采集容器 (uss_writer_t)" as Acq {
        [*] --> FileOpen: create_acquisition (写 ContainerMeta + SB[0])
        FileOpen --> FileOpen: declare_region / declare_scan_group / write_companion_snapshot
        FileOpen --> ScanActive: begin_scan (写 SCAN_DEF + INDEX_DELTA + SB)
        ScanActive --> ScanActive: append_frames / flush (变长 Shard/Zone + INDEX_DELTA + SB)
        ScanActive --> FileOpen: complete_scan (需 N>=1; 写尾块+CellIndex + fsync + SB)
        ScanActive --> FileOpen: cancel_empty_scan (仅 N==0; 标记 CANCELLED_EMPTY + fsync + SB)
        FileOpen --> Sealed: seal (需 n_scans_completed>=1; 写 Manifest + 锁采集区指纹 + fsync)
        ScanActive --> WriteFailed: 任一写/Flush/完成 I/O 错
        FileOpen --> WriteFailed: 任一写/快照/封存 I/O 错
        WriteFailed --> SealedWithFailure: seal_with_failure (非空; 毫秒级验索引链 + 写失败封存 SB)
        WriteFailed --> Aborted: abort_and_close / seal_with_failure 写 SB 再失败 (交 RECOVER_READONLY)
        FileOpen --> Aborted: abort_and_close
        ScanActive --> Aborted: abort_and_close
    }

    state "② 尾部扩展追加 (uss_appender_t)" as Ovl {
        [*] --> OverlayOpen: open_overlay_appender (要求 SEALED/SEALED_WITH_FAILURE 且 archive_locked==0 + 排他写锁)
        OverlayOpen --> OverlayOpen: append_snapshot / append_spatial_index_3d (EOF 后纯追加 + fsync + 切 SB)
        OverlayOpen --> ArchiveLocked: lock_archive (置 archive_locked=1 + fsync + 切 SB)
        OverlayOpen --> OverlayClosed: close
        OverlayOpen --> OverlayFailed: 写 I/O 错 (禁重试，仅 close；旧提交完好)
    }

    state "③ 同构独立旁路 (uss_sidecar_writer_t)" as Sidecar {
        [*] --> SidecarOpen: create_overlay_sidecar (强绑 source_file_uuid + 可选 seal_xxh3)
        SidecarOpen --> SidecarOpen: append_snapshot / append_spatial_index_3d
        SidecarOpen --> SidecarSealed: seal (需 n_overlay_entries>=1 + fsync)
        SidecarOpen --> SidecarAborted: abort_and_close / I/O 错
    }
```

- **④ 只读视图（`uss_reader_t`）三种显式打开意图**：
  - `USS_OPEN_SEALED_ONLY`（默认）：仅接受 `SEALED` 与 `SEALED_WITH_FAILURE`，拒绝 `LIVE_WRITING`；支持可选挂载 0..N 个同构旁路文件（核对 `source_file_uuid`）。
  - `USS_OPEN_LIVE_READ`：允许打开 `LIVE_WRITING`（同/跨进程无锁快照隔离），调用 `uss_core_reader_refresh()` 原子加载最新 `Superblock` 与新增 `INDEX_DELTA`。
  - `USS_OPEN_RECOVER_READONLY`：原地零修改打开任意未封存崩溃文件，按最新有效 `Superblock` 槽读取已提交前缀并可逐 Scan 输出诊断报告。

---

<a id="api-surface"></a>
## 4. `uss_core.h` 与 `uss_views.h` 核心接口分区

### 4.1 底层 `uss_core.h`（Batch 1 完整落地）
- **自省与错误**：`uss_core_get_version()`、`uss_core_query_capabilities()`、`uss_core_error_name()`。
- **采集写入**：`create_acquisition`、`declare_region`、`declare_scan_group`、`begin_scan`、`append_frames`、`flush`、`complete_scan`、`cancel_empty_scan`、`write_companion_snapshot`、`seal`、`seal_with_failure`、`abort_and_close`。
- **尾部扩展与同构旁路**：`open_overlay_appender`、`appender_write_snapshot`、`appender_write_extension_blob`（供 `uss_views` 写入 3D 索引）、`appender_lock_archive`、`appender_close`；以及 `create_overlay_sidecar` 对应写/封存接口。
- **读取、刷新与旁路挂载**：`open_reader(path, open_flags, ...)`、`reader_attach_sidecar(reader, sidecar_path)`、`reader_refresh(reader)`、`reader_close`。
- **元数据与寻址查询**：`get_container_info`、`get_scan_summary`、`get_group_layout`、`get_signal_descriptor`、`get_json_metadata`（ContainerMeta/Region/ScanGroup/ScanDef/SnapshotDef）、`query_frame_meta_zones`（Zone Map 剪枝）、`query_cell_index`（$O(\log N)$ 查回 `0~N` 帧）、`query_read_buffer_sizes`。
- **通用切片 `push` 与 GPU 直通**：
  - `read_frames_push(reader, scan_idx, frame_sel /*连续或离散*/, group_sel, k_range, s_range, dst_buffers, staging_budget, flags)`；
  - `read_raw_subchunks_push(reader, scan_idx, group_idx, frame_sel, k_range, raw_dst_ptr, raw_dst_cap, UssSubChunkDesc* desc_out, desc_cap, ...)`（`UssSubChunkDesc` 严格 `std430` 32B，16B 载荷对齐，直接通吃 Vulkan Staging/ReBAR Buffer 与 CUDA Pinned Memory）；
  - `query_subchunk_extents(...)`（返回 4 KiB 对齐物理偏移，供未来 GDS/DirectStorage）；
  - `read_snapshot_tile_push(...)` 与 `read_extension_blob_push(...)`。
- **核验与运维**：`verify_file(path, verify_flags, out_report)`、`compact_file(src_path, dst_path, selected_overlays)`、`repair_seal_crashed_file(path, ...)`。

### 4.2 上层 `uss_views.h`（Batch 2 整体建设，仅消费 `uss_core.h`）
- **超声五视图标准读取**：`read_ascan`、`read_ascan_from_snapshot_pixel`、`read_sscan`、`read_bscan`、`read_dscan`、`read_cscan_snapshot`。
- **物理换算与坐标系**：`decode_signal_to_f32`（多核 SIMD 执行位对齐/符号扩展/线性或 dB 标度 + 输出逐点饱和位掩码）、`decode_encoder_positions`、`transform_points_3d`（按 `crs_transforms` 刚体矩阵链换算）。
- **3D 空间索引与多回波**：`build_spatial_index_3d`（写入 `uss_core` 尾部扩展或旁路）、`query_spatial_candidates_3d`（按 `(x,y,z)` 与半径/包围盒返回 `0~N` 候选）、`select_representative_waveforms`（内置策略 + 可插拔 C 函数回调）。

---

<a id="concurrency-io"></a>
## 5. OS 写者排他锁与无锁并发 I/O 协议

1. **仅写者间互斥（读写零阻塞）**：
   - 进程内按 OS 文件唯一身份登记（Linux `(st_dev, st_ino)`；Windows `GetFileInformationByHandle` 的 `(dwVolumeSerialNumber, nFileIndexHigh, nFileIndexLow)`），禁止按路径字符串查重；
   - 跨进程在写者独立常驻 OS 句柄上对文件数据区外单字节哨兵偏移（`offset = INT64_MAX - 1, len = 1`）加排他锁：Linux 用 `F_OFD_SETLK(F_WRLCK)`，Windows 用 `LockFileEx(LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY)`；
   - Reader 打开文件**不加任何阻塞锁**（Linux `O_RDONLY`；Windows `CreateFileW(..., GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, ...)`），写者打开同样带 `FILE_SHARE_READ | FILE_SHARE_WRITE`，因此 Windows/Linux 均原生支持边写边读与尾部追加。
2. **多核并发读盘与 `staging_budget`**：
   - Linux 用多线程并发 `pread(fd, ...)`；Windows 读句柄使用 `FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS`（每次并发 `ReadFile` 配独立 `OVERLAPPED` 或每工作线程独立只读句柄），避免同步句柄内核串行化。
   - `staging_budget`（默认 `64–128 MiB`）内先并发读入并验完全部 `XXH3` 再解码写入目标（单遍读盘 + 失败目标逐字节不变）；超预算默认返回 `USS_ERR_EXCEEDS_STAGING_BUDGET`，或按显式标志走 `USS_READ_FLAG_TWO_PASS` / `USS_READ_FLAG_STREAMING_NO_ROLLBACK`。

---

<a id="bindings-cli"></a>
## 6. 语言绑定与 `uss-cli` 合同

- **C++20 便利层**：header-only（`include/uss/core.hpp`、`include/uss/views.hpp`），RAII 句柄管理 + `std::span` / `std::expected` 零开销封装。
- **`.NET` 多目标绑定（`net10.0` + `net48` x64，Batch 1 落 `uss_core`，Batch 2 补 `uss_views`）**：
  - 全句柄 `SafeHandle` 封装（同时文档要求 `using`/`Dispose`）；
  - 原生写入前先完成全部可失败托管封送，原生返回 `COMMITTED` 后封装异常仍透出已提交状态；
  - 底层 `push` 暴露 `(IntPtr/void*, ulong)` 突破 `.NET 4.8` 单数组 ~2 GiB 上限并无缝对接 UMS `Batch-of-SoA` 非托管池与 Vulkan/CUDA 映射内存；另提供 `Span<T>`/`T[]` 安全便利重载。
- **Python 绑定（Batch 3）**：基于 C ABI 封装，直接写入 `numpy.ndarray`（支持零拷贝缓冲协议）返回 A/B/C/D/S 视图。
- **`uss-cli` 命令行工具（Batch 1 同步交付）**：
  - `uss-cli inspect <file> [--json]`：打印 Superblock 状态、双区偏移、原始区指纹、Region/ScanGroup/Scan/快照/扩展版本链摘要；
  - `uss-cli verify <file> [--acq-only]`：有界内存流式全盘核验 `XXH3` 与原始采集区防篡改指纹；
  - `uss-cli recover <file> [--repair-seal]`：原地只读诊断崩溃未封存文件（零修改），加 `--repair-seal` 时显式补写 `SEALED_WITH_FAILURE` 并截去未提交尾部；
  - `uss-cli compact <src> <dst> [--keep-overlay <id>...]`：无损导出原始区 + 选定尾部扩展的精简副本（原件不动）。

---

<a id="versioning"></a>
## 7. 版本解耦与 `1.0` 冻结门禁

| 版本轴 | 格式 | 兼容规则与演进门禁 |
|---|---|---|
| **容器格式版本** | `format_major.format_minor` | 同 `format_major` 下新 `minor` 仅允许向后兼容扩展或声明 `required_features`；未知 `format_major` 或未知必要位强制拒绝 |
| **模式 Schema 版本** | `schema_major.schema_minor` | `0.x` 随 Batch 1–2 实机样本磨合；`1.0` 冻结必填核与已核对标准物理表 |
| **SDK 库版本** | SemVer `lib_major.lib_minor.lib_patch` | `0.x` 允许快速迭代不启重型 ABI 门禁；自 **`1.0-rc` / `1.0.0`** 起冻结 `uss_core.h` 与 `uss_views.h`，启用 Linux `SONAME`/版本脚本（`USS_1.0`）/ CI `abidiff` 与 Windows 固定 `.def` 导出表 |
