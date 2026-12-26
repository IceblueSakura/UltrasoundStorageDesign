# SDK 接口合同

本文规定调用方能依赖什么。函数签名和错误码以 [`uss_core.h`](../include/uss_core.h) 为准，数据含义见 [DATA_SPEC](DATA_SPEC.md)。接口未冻结。

1. [范围](#scope-matrix)
2. [写入](#waveform-io)
3. [读取](#read-delivery)
4. [并发、锁与平台](#concurrency-io)
5. [构建、绑定与命令行](#build-architecture)
6. [版本](#versioning)

---

<a id="scope-matrix"></a>
## 1. 范围

| 已在 `uss_core.h` 与 `.NET` 绑定 | 之后 |
|---|---|
| 主文件与旁路的写入、封存；三种打开方式；波形、列、派生图读取；按网格查找；核验与补封存 | `uss_views.h`（第二批）；Python 绑定（第三批） |

<a id="pattern-access"></a>
### 不认识或不成立的采集类型

| 情况 | 行为 |
|---|---|
| 格式版本与本库不同，或不认识的必要能力位 | 打开失败 |
| 本库不认识该采集类型 | `pattern_check = NOT_CHECKED`；波形、列、JSON 照常读取 |
| 认识，但专属定义不成立 | `pattern_check = INVALID`；波形和列照常读取，核验报告不通过 |
| 缺标定或坐标依据 | 原始数据照常读取，对应换算不可用；不用 0 或单位矩阵代替 |

写入目前只接受 `uss.single-element` 与 `uss.phased-array`，其他类型返回 `USS_ERR_UNSUPPORTED_PATTERN`。

---

<a id="c-abi-lifecycle"></a><a id="api-surface"></a><a id="waveform-io"></a>
## 2. 写入

```mermaid
stateDiagram-v2
    [*] --> 空闲: create（已提交空目录）
    空闲 --> 空闲: add_region / add_scan_group / add_raster / flush
    空闲 --> 采集中: begin_scan
    采集中 --> 采集中: append / flush
    采集中 --> 空闲: complete_scan（至少一帧）
    采集中 --> 空闲: cancel_empty_scan（0 帧）
    空闲 --> 已封存: seal
    空闲 --> 已失败: 写错误
    采集中 --> 已失败: 写错误
    已失败 --> 已封存: seal_with_failure
```

任何状态都可以查询进度和关闭。没有封存就关闭的文件保持原样，可用只读恢复打开。旁路只接受 `add_raster`、`flush` 和封存。

**典型调用**

```c
uss_core_writer_create(path, &options, &writer);
uss_core_writer_begin_scan(writer, &scan, &scan_index);
while (acquiring) {
    uss_core_writer_append(writer, &batch);          /* 已接收，原始数据先别丢 */
    if (one_second_passed) {
        uss_core_writer_flush(writer);
        uss_core_writer_progress(writer, &progress); /* committed_frames 之前的可以释放 */
    }
}
uss_core_writer_complete_scan(writer, USS_END_NORMAL, 0);
uss_core_writer_seal(writer);
if (uss_core_writer_close(writer) != USS_OK) { /* 处理关闭错误，句柄与写者锁已释放 */ }
```

**输入缓冲**：`append` 返回后不再使用调用方的缓冲。返回不等于已保存。

**定义校验**：`begin_scan` 检查两段 JSON，不成立时返回 `USS_ERR_INVALID_DEFINITION`，`uss_core_last_error()` 指出哪个字段；分块参数过细、写满一块就会超限的，返回 `USS_ERR_OUT_OF_RANGE`。此时什么也没有写入，改正后可以重试。

**批次校验**：长度、位图多余高位、不可空的列等在接收前全部检查。任一不合格就整批拒绝，写者仍可继续。`USS_SCAN_STRICT_MISSING` 另外检查标为缺失的槽位是否全为 0，用来发现上游位图错位。

**失败时怎么办**

| 现象 | 数据状态 | 调用方 |
|---|---|---|
| 参数或批次被拒绝 | 没有变化 | 改正后继续 |
| 写错误，`publish = NOT_PUBLISHED` | 停在 `committed_frames` | 保留其后的原始数据；调用 `seal_with_failure`，余下部分另存 |
| 写错误，`publish = UNKNOWN` | 可能已发布，也可能没有 | 同样保留；关闭后调用 `uss_core_repair_seal`，**成功之后**再重开查看实际帧数 |
| 进程崩溃 | 停在最后一次成功的刷新，或刚好多一次 | 只读恢复；补封存成功后，看到的帧才确定已落盘 |
| 补封存报错 | 已确认的帧仍在 | 排除原因后重复调用 |

写错误后同一个写者不再接收数据，也不会自动重试。`seal_with_failure` 不追加数据，磁盘写满时仍可能成功；上一次发布结果未知时它会拒绝执行，改用 `uss_core_repair_seal`。

**未知时不能只靠重开判断**：同步报错后，没有写成的内容可能还留在系统缓存里，重开看得到，断电就消失。补封存会重写头部并再次同步，成功才说明这些帧已经落盘。

**旁路**：主文件在旁路写者关闭之前一直保持打开。封存旁路时主文件已封存就绑定其内容，读不到则报错，写者保持空闲，处理后可以重试；`uss_file_info.binds_source_content` 说明有没有绑定。失败封存和补封存不保证绑定，此时只按文件标识配对。

**耗时与内存**：压缩和写盘在调用线程上完成。实时采集应使用单独的写线程，由调用方决定排队深度。每个流组最多缓存一个 Shard（默认约 4 MiB），列最多缓存一个列区（不超过 64 MiB），外加编码所需的临时内存。目录在内存里约占每块 130 字节，80 MB/s 连续 8 小时约 80 MB。

**刷新间隔**：每次刷新同步两次磁盘，并把不足一块的数据提前写出。间隔取决于最多愿意丢多少秒，产品取 1 秒。过于频繁会产生很多小块。

---

<a id="read-delivery"></a>
## 3. 读取

| 打开方式 | 接受 | 用途 |
|---|---|---|
| `SEALED_ONLY` | 已封存 | 默认 |
| `LIVE_READ` | 另加正在写入的 | 边写边读，`refresh` 换到最新提交；失败时原视图不变 |
| `RECOVER_READONLY` | 另加未封存的（含崩溃中断或未封存即关闭） | 诊断，不修改文件 |

读者固定在某次提交上，不刷新就看不到新内容，也不会看到半次提交。

- **波形**：`read_waves` 按连续帧或离散清单读一个流组，可只取一段流、一段样本，按 `[请求帧][流][样本]` 写入。位图返回整组，流号不重新编号。
- **列**：`read_column` 按 `[帧][格][分量]` 写入，只解压这一列。
- **按位置**：`query_cells` 返回网格范围内全部命中的帧与流。先传空缓冲查数量，再取结果。
- **派生图**：`read_plane` 读任意矩形。`match_sidecar` 核对旁路属于当前主文件。
- **定义**：`json` 导出原样保存的 JSON，包括不认识的键。

**失败时缓冲不变**：默认先在内部凑齐全部结果再复制。结果大于 `staging_budget`（默认 128 MiB）时返回 `USS_ERR_EXCEEDS_STAGING_BUDGET`，可以分批读，或者用 `USS_READ_STREAMING_NO_ROLLBACK` 直接写入；后者中途报错时整次结果作废。预算之外另需读盘与解码内存，约 8 MiB 加一个子块。`read_column` 与 `read_plane` 没有预算参数，暂存与结果一样大，结果很大时请分段读。理由见[设计决定](DECISIONS.md#atomic-read)。

<a id="raw-batch"></a>
**压缩块直读**：推迟，见 [D-06](DECISION_DIRECTIONS.md#pattern-write)。子块表已按显卡可直接使用的布局定义，以后增加接口不改格式。

**损坏或来历不明的文件**：文件里声明的数量和尺寸先与实际内容核对，再用来分配内存或循环，不符时返回 `CORRUPT_*`。合法文件仍可能很大：一个高度压缩的列区最多解开为 1 GiB，读它需要约两倍的临时内存；内存不足时返回 `USS_ERR_OUT_OF_MEMORY`，不代表文件损坏。

**核验**：`uss_core_verify_file` 返回 `USS_OK` 只表示检查已执行，是否通过看报告。报告是 JSON，列出每个 Scan 声明的帧数、从头连续验通的帧数、首个阻断点、专属定义是否检查过，以及错误和提示；错误达到 1000 个就停止检查，并在提示里说明。磁盘读取出错或内存不足时核验中止，返回对应的错误而不出报告：这时还不知道文件是否完好。

核验要读完整个文件，112 GB 实测约 6 分钟（[测量条件](DESIGN.md#performance)）。选项里可以给出进度回调，它在调用核验的线程上执行，约每 50 毫秒一次；返回非 0 就取消，核验以 `USS_ERR_CANCELLED` 结束，不给报告。只想确认结构时用 `USS_VERIFY_STRUCTURE_ONLY`，它不读波形与列数据。

---

<a id="concurrency-io"></a>
## 4. 并发、锁与平台

- 同一句柄不能同时用于多个线程。并行读取时每个线程各开一个读者，它们之间没有共享锁。
- 写者用文件末端一个字节的排他锁互斥，同一进程内重复打开也会被拒绝。锁随句柄关闭或进程结束释放。读者不加锁。
- 支持 Linux 与 Windows x64 的本地文件系统。网络共享盘上的写入不在支持范围。
- 路径是 UTF-8。Windows 上读写双方都允许共享读、写和删除，完整路径可以超过 260 个字符。

Windows 版在 Wine 中通过了同一套核心测试与 `net10.0` 绑定测试，尚未在真实 Windows 与 .NET Framework 上验证。

---

<a id="build-architecture"></a>
## 5. 构建、绑定与命令行

- C++20 实现，发行一个共享库（`libuss.so`、`uss.dll`），只导出 `uss_core_*`。`uss_views` 加入后只能包含 `uss_core.h`，由构建保证。
- 第三方依赖只有 LZ4、Zstd、xxHash 和 yyjson，发行包静态链接。

<a id="release-package"></a>
**发行包**：`nix build .#uss-release` 生成下列文件和 `SHA256SUMS`。尚未发布到任何网站，由使用者自行构建或拷贝。

| 文件 | 内容 | 运行条件 |
|---|---|---|
| `uss-<版本>-linux-x64.tar.gz` | `libuss.so`、`uss-cli`、头文件、CMake 与 pkg-config 配置、许可证 | glibc 2.27 起（Ubuntu 18.04、Debian 10、RHEL 8 及以后） |
| `uss-<版本>-win-x64.zip` | `uss.dll`、`uss-cli.exe`、头文件、导入库（MSVC 与 MinGW）、CMake 配置、许可证 | Windows 10 起，只用系统自带的 UCRT |
| `uss-<版本>-symbols-*` | 对应的调试信息 | |
| `Uss.Core.<版本>.nupkg` | `net10.0` 与 `net48` 程序集，两个平台的本机库 | 64 位进程 |

用法见 [`examples/`](../examples/)：C 程序用 `find_package(uss)` 或 `pkg-config uss`，.NET 项目把 `.nupkg` 所在目录加为包来源后引用 `Uss.Core`。`tools/check-package.sh` 用打好的包编译并运行这些示例。

**从源码构建**：依赖默认取系统已安装的；`-DUSS_BUNDLED_DEPS=ON` 改为按 `cmake/dependencies.json` 下载固定版本并静态链接，MSVC 默认如此。不能联网时把源码包放进一个目录，用 `-DUSS_DEPS_DIR=<目录>` 指定。

<a id="bindings-cli"></a>
**.NET**（`Uss.Core`，`net10.0` 与 `net48`，x64）与 C 接口逐项对应，行为相同，只有下列差别：

| 类型 | 说明 |
|---|---|
| `UssWriter`、`UssReader`、`UssFile` | 句柄随 `Dispose` 释放（仅 `UssWriter` 另提供显式 `Close()` 以接收底层关闭错误）；释放写者不等于封存 |
| `UssInput` | 地址加 64 位长度，不复制，供已有固定缓冲的调用方使用 |
| `UssArray` | 包装数组或 `Memory<T>`，调用期间自动固定 |
| `ReadWaves<T>` 等 | 核对 `T` 与文件中的类型一致；用 `byte` 可按原始字节读取 |
| `UssException` | `Status` 与 C 错误码同值；`IsCorruption` 只在文件内容有误时为真。参数错误另抛 `ArgumentException` |

能否释放原始数据只看 `UssWriter.Progress.CommittedFrames`。它在写入失败、抛出异常乃至 `Dispose` 之后都可以查询。

本机库随 NuGet 包一起部署，`net48` 项目由包把 `uss.dll` 复制到输出目录。.NET Framework 程序请把 `PlatformTarget` 设为 `x64`；按 32 位编译时直接报错。第一次调用时核对进程是 64 位、本机库的 `主.次` 版本与程序集一致，不符就抛出异常。

`UssFile.Verify` 可带 `IProgress<UssVerifyProgress>` 与 `CancellationToken`，取消时抛出 `OperationCanceledException`。

**`uss-cli`**

| 命令 | 作用 |
|---|---|
| `inspect <文件>` | 显示头部、Scan、流组、列和派生图 |
| `verify <文件> [--structure-only]` | 核验已封存文件，输出 JSON 报告 |
| `recover <文件> [--structure-only]` | 只读诊断未封存文件 |
| `recover <文件> --repair-seal <错误码>` | 没有写者时补上失败封存，会修改头部；已封存的文件只补齐备用头部 |
| `--version` | 显示库的版本 |

退出码：0 通过，1 核验未通过，2 用法或读写错误。

---

<a id="versioning"></a>
## 6. 版本

项目尚未发布，格式和接口都可能不兼容地改变。当前版本写出的文件只用于开发和测试，不保证以后能读。

| 对象 | 规则 |
|---|---|
| 文件格式 `主.次` | 读端只接受与自己完全相同的版本。`uss_file_info` 给出文件的格式版本和写入库版本 |
| 采集类型 `主.次` | 主版本相同即可解释，忽略不认识的可选键；主版本不同按不认识处理。改分块或压缩不改变它 |
| 库 | 语义化版本。`0.x` 的每个次版本都可能改接口，Linux 的共享库名带 `0.次`，不同次版本不会混用 |
| 选项与输出结构 | 开头的 `struct_size` 填 `sizeof`，与库不一致就返回 `USS_ERR_INVALID_ARGUMENT`，说明头文件和库不配套 |

`1.0` 时冻结格式、头文件和导出符号，并确定以后的兼容规则，条件见[待决清单](DECISION_DIRECTIONS.md#freeze-review)。
