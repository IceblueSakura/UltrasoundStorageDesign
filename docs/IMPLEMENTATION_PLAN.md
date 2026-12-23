# 实施计划

分四批，每批交付能用的东西。需求见 [DESIGN](DESIGN.md)，验收见[验证计划](SPEC_TEST_PLAN.md)。

## 第一批：可靠的存取核心

先走通一条完整的最小路径，再逐项加宽。

| 步骤 | 内容 | 状态 |
|---|---|---|
| 1 | 单晶波形写入、刷新、封存、重开读回、命令行核验 | 完成（Linux） |
| 2 | 压缩、列、位置查找、多 Scan、区域与拼接组、派生图与旁路 | 完成（Linux） |
| 3 | 掉电枚举、I/O 失败注入、逐字节损坏、随机结束进程、跨进程边写边读 | 完成（Linux） |
| 4 | 只凭格式规范写成的独立读写程序，与本库双向互读 | 完成 |
| 5 | Windows x64 编译与全部测试 | MinGW 交叉编译，核心测试在 Wine 中通过。真实 Windows 与 MSVC 未测，脚本 `tools/windows-check.ps1` 已备好 |
| 6 | `.NET` 绑定（`net10.0`、`net48`），接入主系统首条流程 | 绑定完成，在 Linux 的 .NET 10 与 Mono 上通过测试，`net10.0` 另在 Wine 中跑过；真实 .NET Framework 未测；接入主系统未开始 |
| 7 | 发行包：Linux 与 Windows 压缩包、NuGet 包、示例 | 完成，见 [SDK 合同](SDK_CONTRACT.md#release-package) |
| 8 | 解析入口的模糊测试；连续写入一小时、大于内存的文件 | 完成（Linux），见[验证计划](SPEC_TEST_PLAN.md#fuzzing)与 [DESIGN §4](DESIGN.md#performance) |
| 9 | 用真实设备波形校准默认值 | 等待设备输入 |

接口形状在接入主系统之后再考虑稳定。

## 第二批：`uss_views`

只用 `uss_core.h`。

1. 标度换算与触限判断，编码器与刚体坐标换算。
2. A、S、B、D 视图；从派生图的一格回到来源波形。
3. 按质量筛选的代表选择；三维空间查询。先量在内存中临时建索引的耗时，再决定要不要存盘（[D-17](DECISION_DIRECTIONS.md#pattern-write)）。
4. `.NET` 对应绑定。

## 第三批：生态与规模

1. Python 绑定，直接填充 `numpy` 数组。
2. 冻结格式与接口，发布 `1.0`。条件见[待决清单](DECISION_DIRECTIONS.md#freeze-review)。

## 第四批：更多采集与保留方式

1. 全矩阵的收发阵元表、专用校验与 `[帧, 发射, 接收, 样本]` 视图。
2. 只留特征；特征加选择性整波。
3. 显卡解码与压缩块直读，逐后端验证。

## 代码结构

| 位置 | 内容 |
|---|---|
| `include/uss_core.h` | 公开接口，唯一稳定边界 |
| `src/core/wire.*`、`codec.*` | 字节布局、压缩与摘要 |
| `src/core/definition.*` | JSON 定义的解析与校验 |
| `src/core/directory.*` | 分页目录 |
| `src/core/blocks.*`、`raster.*` | 波形 Shard、列区、派生图 |
| `src/core/writer.*`、`reader.*`、`verify.*` | 写者、读者、核验与补封存 |
| `src/core/os_io.*` | 唯一区分平台的部分 |
| `bindings/dotnet/` | `.NET` 绑定与它的测试 |
| `cli/`、`tests/`、`tools/` | 命令行；测试与模糊测试；独立参考实现和检查脚本 |
| `examples/` | C 与 .NET 示例 |
| `cmake/`、`packaging/` | 固定的依赖版本、安装配置、发行包 |

构建与测试：

```bash
nix develop
cmake -S . -B build -G Ninja && cmake --build build
ctest --test-dir build -j
nix build .#uss-release          # 全部发行包，构建时运行测试，Windows 版在 Wine 中跑
nix develop .#dotnet -c tools/check-package.sh result   # 用成品包编译并运行示例
nix develop .#fuzz -c tools/fuzz.sh 600                 # 模糊测试
nix flake check                  # 库与发行包都能构建并通过测试
```

`reference.*` 测试需要 Python 及 numpy、lz4、zstandard、xxhash，缺少时跳过并提示。`dotnet.*` 测试需要 .NET 10 SDK 与 Mono，用 `nix develop .#dotnet` 进入带有两者的环境；第一次运行会联网取 NuGet 包，没有 `dotnet` 命令时不登记。加 `-DUSS_SANITIZE=ON` 用内存与未定义行为检查构建。吞吐用 `build/tests/uss_bench` 测量。在 Windows 上用 `tools/windows-check.ps1` 编译、测试并生成报告。
