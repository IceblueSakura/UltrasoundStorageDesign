# 验证计划、独立数值样例与 Batch 1–4 验收门禁

状态：已依据 [ADR-0024](decisions/0024-native-append-only-container-sharding-and-layered-views.md) 更新，对应原生单文件架构（Spec `0.4-draft` + [WIRE_FORMAT.md](WIRE_FORMAT.md) `1.0-draft` + [IMPLEMENTATION_PLAN.md](IMPLEMENTATION_PLAN.md)）。产品实现尚未开始，以下 `UC` 与 `T` 均处于 `NOT_RUN` 状态；早期 `experiments/m1/` 为 HDF5 对比历史归档，不作为新引擎验收证据。

---

## 1. 四类分离验证目标

| 类型 | 验证目标 | 边界与说明 |
|---|---|---|
| **符合性** | 语义、两级分块、确定性打包、引用约束、错误拒绝与双层 API 逐位一致 | 先用小型可逐项手算核对的独立夹具 `H`/`P`/`W` 推进 |
| **规模与并发** | `O(1)` 打开、>100 GB 超 RAM、无锁多线程 `pread`/`ReadFile`、同/跨进程 `LIVE_READ` 快照隔离与 `CellIndex` $O(\log N)$ | 默认分块与带宽门槛随 `D-02`/`D-03`/`D-04` 实机输入校准 |
| **崩溃与安全** | 双槽 `Superblock` 随机 `SIGKILL` 原地直读恢复（原件哈希不变）、低频 `fsync` 屏障、尾部扩展不改原始区指纹与 `libFuzzer` 畸形文件零崩溃 | 高频 Flush 覆盖进程崩溃；Fuzz 替代原 HDF5 恢复子进程安全门禁 |
| **GPU 直通加速** | Batch 1 验字节对齐（4 KiB / 16B / `uint32` / `std430`）；Batch 4 验 Vulkan Compute（优先）与 CUDA `nvCOMP`/GDS 全链路逐位一致与吞吐 | 不阻塞 Batch 1–3 核心交付 |

---

## 2. 小型独立期望夹具（逐项可手算核对）

基础正例覆盖 `valid=1`、`valid=0`、有效全 0、全无效空 Sub-Chunk 哨兵、重复位置、`pos_valid=0`、`ENCODER_I64` 单轴无效、`f32` 按位保真（`-0.0` 与自定义 `NaN` payload）、`msb`/`lsb` 符号扩展与 `log_db` 换算；损坏样例在隔离临时目录生成。

### 2.1 异构单晶样例 H

3 个异构流组（`W0 u8[4] none`、`W1 u16[3] shuffle_lz4`、`W2 i32[5] shuffle_zstd`），均 `K_g = 1`：

| 流 | dtype / 长度 | Frame 0 | Frame 1 |
|---|---|---|---|
| W0 | u8 / 4 | `[0, 127, 128, 255]` | `[1, 126, 129, 254]` |
| W1 | u16 / 3 | `[0, 256, 65535]` | `[1, 257, 65534]` |
| W2 | i32 / 5 | `[-2147483648, -1, 0, 65536, 2147483647]` | `[-2147483647, -2, 1, 65537, 2147483646]` |

### 2.2 常规相控阵样例 P

2 帧、3 声束、`u16`、8 样本：`W[n, b, s] = 1000*n + 100*b + s`（`K_0 = 3`, `shuffle_lz4`）。每帧共享 `ENCODER_I64`（含 `pos_valid` + `pos_axis_valid_mask`）+ `CellCoord` + `nullable` 理论坐标、`interface_tof_ns` 与 `pass_index` 列（打包入 `FrameMeta` Zone）。另有大束数变体 `P_64`（`K_0 = 64, K_tile = 16, N = 256`）专用于验证束主序 `[K_tile, F_sub, S]` 的 B/D 扫读放大下降与 S 扫并发读。

### 2.3 多 Scan 容器样例 W

4 个单晶 Scan（`A/B/C/D`，`A/B/C` 构成逻辑拼接组 `ScanGroup`，`D` 为多目标复检 Scan 引用 `A/B`），并在 `A` 与 `B` 之间插入一个经 `cancel_empty_scan()` 废弃的空 Scan `E`。用于验证跨 Scan `n/k` 独立、拒 `CANCELLED_EMPTY` 悬空引用、伴生快照多次追加与尾部扩展追加。

### 2.4 FMC 样例 F（Batch 4 启用）

2 帧、3×3 Tx/Rx、8 样本，`X[n, i, j, s] = 1000*n + 100*i + 10*j + s`，保留 `FMC-01` 五类映射反例。

---

<a id="risk-verification"></a>
## 3. 核心用例回归矩阵（`UC-01`–`UC-28`）

| 用例 | 批次 | 场景与核心断言 | 规则追踪 |
|---|---|---|---|
| UC-01～05 | Batch 1 | `H` 异构三流组（含 `f32` 按位、有效全 0、`valid=0` 零填充、全空 Sub-Chunk 哨兵省略、`uint32` 位图尾部位清零）写读逐位一致；类别/长度/dtype 错整批拒 | U-01/02/04/08 |
| UC-06～08 | Batch 1 | `P` / `P_64` PA 唯一帧位置 `P_n`、DMA 双阵、`0-based` 阵元、`wedge_delay_one_way_ns`、束主序两级 Shard 写读与任意 `(frame_sel, k_range, s_range)` 裁切一致 | U-03/05/09 |
| UC-09～13 | **Batch 4** | `F` 全矩阵、子矩阵、配对与映射反例（FMC 模式） | U-06/07、FMC-01/02 |
| UC-14 | Batch 1 | 连续与离散帧清单（保序保重复、按 Sub-Chunk 去重并发 `pread`）、`staging_budget` 损坏目标不变、超预算默认拒与两遍/流式标志、`.NET` >2 GiB 非托管缓冲 | U-09/11、READ-01–03 |
| UC-15 | Batch 1 | GPU 压缩直通：`read_raw_subchunks_push()` 验证 4 KiB Shard 对齐、16B Sub-Chunk 对齐、`uint32` 位图、`std430` 32B 描述表与 raw LZ4 / RFC 8878 Zstd 载荷独立可解 | U-11、CMP-01 |
| UC-16 | Batch 1 | 重复位置不同帧不合并；`position.mode == NONE` 且无附加列时 `row_size == 0` 合法省略 `FrameMeta` Zone；`ENCODER_I64` 单轴有效掩码；`Zone Map` Min/Max 剪枝不漏召回 | U-10、POS-01/02 |
| UC-17～19 | Batch 1 | `W` 多 Scan、轻量 M:N `Region`、`ScanGroup`、多目标/跨文件复检引线、`cancel_empty_scan()` 拒被引用、拒 0 帧完成与 0-Scan 封存、合法空 `Region` | U-13/14、SCAN-01/02 |
| UC-20 | Batch 1 | 分块校验 `CellIndex` $O(\log N)$ 点查（0~N 帧），破坏单个 `CELL_INDEX_BLOCK` 立即报损坏不返回错误帧号 | U-10、POS-02 |
| UC-21 | Batch 1 | **双区单文件与同构旁路**：原始区伴生快照多次追加；封存后向尾部纯追加多版离线快照（含 `NOT_DETECTED` 波形追溯），验证原始区 `[8 KiB..AcqEnd)` 字节哈希与 `acquisition_seal_xxh3` 永不变；`ARCHIVE_LOCKED` 禁再追加；`uss-cli compact` 导出精简副本；同构旁路显式挂载验 UUID（错配拒绝） | U-12/14、SNAP-01、LIF-01 |
| UC-22 | Batch 1 | **同/跨进程 `LIVE_READ` 边写边读**：Writer 持续写入并 `flush()`，同进程与独立读进程以 `LIVE_READ` 打开并循环 `refresh()`，验证快照隔离且读回数据逐位一致；普通 `open` 拒绝打开未封存文件 | U-16、CORE-01 |
| UC-23 | Batch 1 | **双槽 `Superblock` 随机 `SIGKILL` 与写失败态**：写入/Flush/完成/追加扩展期间随机 `SIGKILL`，以 `RECOVER_READONLY` 原地零拷贝直读已提交前缀（原件哈希零变化）；`WriteFailed` 禁重试，`seal_with_failure` 毫秒级封存单文件可交普通 Reader，未完成 Scan 查 `CellIndex` 报 `USS_ERR_INDEX_NOT_BUILT` | U-15、WRT-01–03、LIF-01/02 |
| UC-24 | Batch 1 | **`uss-cli` 与跨平台**：`inspect`/`verify`/`recover`/`compact` 全命令验证；Windows MSVC `/MT` + `.NET 4.8` & `net10.0` 中文路径、排他写锁与无死锁退出；Linux 导出符号隐藏检查 | API-01、SDK_CONTRACT |
| UC-25 | **Batch 2** | **`uss_views` 五视图与物理换算**：`ReadAScan`（含快照像素追 A 波与 `NOT_DETECTED`）、`ReadSScan`、`ReadBScan`、`ReadDScan`（验证拼接图联动限于来源 Scan）、`ReadCScanSnapshot`；SIMD `SignalDecoder`（`msb`/`lsb`/符号扩展/`linear`/`log_db`/饱和）与 `crs_transforms` 核对 | U-04/05/07、ACCESS-01 |
| UC-26 | **Batch 2** | **3D 空间索引与多回波选择**：`uss_views` 构建 3D 索引并追加至文件尾部（或旁路），验证原始区指纹不变、按 `(x,y,z)` 返回 `0~N` 候选及内置/自定义代表策略正确 | U-12、ACCESS-01、D-17 |
| UC-27 | **Batch 3** | **Python 生态、超 100 GB 与 Fuzz 安全**：Python `numpy` 零拷贝视图；>100 GB 超 RAM 流式读写与 `O(1)` 打开；`libFuzzer` + ASan/UBSan 畸形/截断/整数溢出文件零崩溃 | U-09/11/15、CAP-01 |
| UC-28 | **Batch 4** | **多保留模式与 Vulkan 优先 / CUDA 其次 GPU 解压**：`FeatureOnly`/`wave_and_feature` 闭环；跨厂商 Vulkan Compute（`LZ4`/可选 `GDeflate` + `unshuffle`）与 CUDA `nvCOMP`/GDS 与 CPU 解码逐位一致及端到端吞吐对比 | U-06、RET-01、CMP-02 |

---

## 4. Batch 1–4 阶段验收门禁

| 批次 | 硬性通过门禁 |
|---|---|
| **Batch 1（`uss_core` + `uss-cli` + `.NET` 核心）** | `UC-01～08`、`UC-14～24` 在 Linux x64 与 Windows x64（MSVC `/MT` + `.NET 4.8` & `net10.0`）全部 `PASS`；单库导出符号洁净（无第三方符号泄漏、无 HDF5/Vulkan/CUDA 动态依赖）；随机 `SIGKILL`（>=100 次）原地恢复零违背 `WRT-03` 且原件哈希不变；同/跨进程 `LIVE_READ` 边写边读零错误 |
| **Batch 2（`uss_views` 上层领域层）** | `UC-25`、`UC-26` 全部 `PASS`；CMake 编译期确认 `uss_views` 零引用 `src/core/` 私有头；`P_64` 实测 `K_tile=16` 较 `K_tile=64` B/D 扫读盘字节显著降低；3D 索引追加前后原始区 `acquisition_seal_xxh3` 不变 |
| **Batch 3（Python + 规模/Fuzz + `1.0-rc`）** | `UC-27` 全部 `PASS`；`libFuzzer` 连续运行无崩溃/内存越界；>100 GB 单文件超 RAM `O(1)` 打开达标；完成首批实机 `D-02`/`D-09`/`D-03`/`D-04` 核对并冻结 `1.0-rc` C11 ABI（启用 `SONAME` + `abidiff`） |
| **Batch 4（全模式 + GPU 伴随层）** | `UC-09～13`、`UC-28` 全部 `PASS`；Vulkan Compute（优先，跨厂商验证）与 CUDA `nvCOMP`（其次）全链路解码与 CPU 逐位一致 |
