# UltrasoundStorageDesign

超声波形领域的单文件存储引擎与规范化读写 SDK（类比超声领域的 SQLite）。当前状态：已依据 [ADR-0024](docs/decisions/0024-native-append-only-container-sharding-and-layered-views.md) 完成全新架构定型（Spec `0.4-draft` + 原生单文件 [WIRE_FORMAT.md](docs/WIRE_FORMAT.md) `1.0-draft` + 可执行分批 [IMPLEMENTATION_PLAN.md](docs/IMPLEMENTATION_PLAN.md)），**尚未开始产品代码实现**，待审阅确认后由执行会话按 Batch 1–4 推进。

本产品由 UMS 实际需求驱动，同时面向其他扫描系统与外部分析，作为包含权威超声 Schema 与读写能力的单一开源产品独立维护：

- **底层存储引擎 `uss_core`（C++20 实现，导出纯 C11 ABI `uss_core.h`）**：
  - **原生 Append-Only 双区单文件容器（`.uss`，脱离 HDF5）**：仅静态依赖 `libzstd`、`liblz4`、`xxhash` 与轻量 JSON 解析器（库体积 `< 1 MB`，零 HDF5/Vulkan/CUDA 硬链接依赖）；
  - **双槽 4 KiB `Superblock[0/1]`（LMDB 交替提交）**：天然无外部 `.wal`、崩溃 $O(1)$ 原地零拷贝只读恢复（`RECOVER_READONLY`，无需独立恢复子进程），且支持**同/跨进程无锁快照隔离边写边读（`LIVE_READ` + `refresh()`）**；
  - **原始区不可变 + 尾部扩展追加**：原始采集区 `[8 KiB .. acquisition_end_offset)` 封存后永久只读并带独立防篡改指纹（不支持续扫）；尾部允许纯追加 3D 空间索引、离线 C 扫快照等扩展版本链（支持 `ARCHIVE_LOCKED` 最终封锁与 `uss-cli compact` 精简），只读归档盘与异地增量交付由**同构独立旁路文件（`OverlaySidecar`）**无缝兜底；
  - **两级分块（Zarr v3 启发）+ 束主序 + Zone Map**：4 KiB 对齐外层 Shard（2–8 MiB，支持 `flush()` 变长小 Shard）+ 均匀内层 Sub-Chunk（LZ4 `32–64 KiB` / Zstd `128–512 KiB`，`S` 维不切、自适应 `K_tile`、块内束主序 `[K_tile, F_sub, S]`、全空块哨兵省略零 I/O）+ 独立大块 `FrameMeta` Zone Map（Min/Max 统计剪枝）+ 逐块校验 `CellCoord` 排序索引；
  - **GPU 批量直通原语（优先 Vulkan，其次 CUDA）**：Sub-Chunk 16B（`uvec4`）对齐、有效位图 `uint32` 对齐、`read_raw_subchunks_push()` 输出 `std430` 兼容 32B 描述表，通吃 Vulkan Mapped/ReBAR Buffer 与 CUDA Pinned Memory（`shuffle+lz4` 为跨厂商 Vulkan 主力，预留 `shuffle+gdeflate`，`shuffle+zstd` 服务归档与 CUDA `nvCOMP`）；
  - **通用切片 `push` 读**：原生支持连续帧区间与离散帧清单（按 Sub-Chunk 去重并发 `pread`/`ReadFile`）及可选声束/样本窗口裁切、`staging_budget` 有界原子暂存与块几何容量查询。
- **上层超声领域层 `uss_views`（C++20 实现，CMake 严格仅消费 `uss_core` 公开接口，导出 `uss_views.h`）**：
  - 面向超声工程师的 A / B / C（快照浏览与像素追 A 波）/ D / S 五视图标准读取 API；
  - 多核 SIMD `SignalDecoder`（位对齐/符号扩展/线性或 dB 标度/饱和检测）与 `crs_transforms` 刚体坐标变换（对齐 Open NDE `(U, V, W)` 约定）；
  - 3D 空间索引构建/尾部追加与可插拔多回波代表选择。
- **跨语言薄封装与配套工具**：C++20 header-only RAII、`.NET`（`net10.0` + `net48` x64，支持 >2 GiB 非托管缓冲）、Python（`numpy`，Batch 3）及轻量命令行工具 **`uss-cli`**（`inspect` / `verify` / `recover` / `compact`）。
- **明确排除**：闸门选峰与离线 C 扫重算算法（留业务/GPU 计算层）、UI/渲染、设备控制与采集背压、执行期进程内分发与上位机内存池、扫描复现、激光点云、标注/缺陷分析成果与额外图片/CSV 导出。

## 文档导航（供审阅与新会话执行）

1. **[DESIGN.md](docs/DESIGN.md)**：产品定位、两层架构全景、A/B/C/D/S 与 GPU 访问模型、需求基线（`R-01`–`R-20`）与排除范围。
2. **[DATA_SPEC.md](docs/DATA_SPEC.md)**：唯一权威数据与存储契约、双区单文件与两级分块语义、SWMR/崩溃契约、不变量（`U-01`–`U-16`）与剩余待定项。
3. **[WIRE_FORMAT.md](docs/WIRE_FORMAT.md)**：原生单文件二进制格式 `1.0-draft` 精确字节布局（双槽 Superblock、Record 信封、Shard/Sub-Chunk、Zone Map、Overlay Tail、分模式 Schema 与 H/P 样例）。
4. **[SDK_CONTRACT.md](docs/SDK_CONTRACT.md)**：工程合同——CMake 双层构建、`uss_core.h` / `uss_views.h` 边界与状态机、OS 写锁与并发 I/O、`.NET`/Python/`uss-cli` 规范与版本门禁。
5. **[IMPLEMENTATION_PLAN.md](docs/IMPLEMENTATION_PLAN.md)**：面向零上下文执行会话的 **Batch 1–4 可执行实施计划**（文件边界映射、任务接口契约、验证命令与高风险自检）。

支撑文档：[SPEC_TEST_PLAN.md](docs/SPEC_TEST_PLAN.md)（独立期望样例、`UC`/`T` 验证矩阵与 Batch 1–4 门禁）、[DECISION_DIRECTIONS.md](docs/DECISION_DIRECTIONS.md)（剩余实机事实输入与后置项）、[SCENARIO_AUDIT.md](docs/SCENARIO_AUDIT.md)（UMS 业务/架构事实留档），完整索引见 [docs/README.md](docs/README.md)，历史与现行决策见 [docs/decisions/](docs/decisions/README.md)。

## 仓库组织

- `docs/`：设计全景、数据契约、原生 Wire 规范、双层工程合同、分批实施计划、验证计划、场景审计与 ADR。
- `experiments/m1/`、`archive/`：早期 HDF5 探索原型与压缩微基准历史归档（不再作为现行原生容器架构的设计或验收依据）。
- `flake.nix` / `flake.lock`：开发环境声明（Batch 1 启动首个任务时将按新依赖更新为 `zstd`/`lz4`/`xxhash`/`yyjson`/`.NET`，移除 HDF5）。
