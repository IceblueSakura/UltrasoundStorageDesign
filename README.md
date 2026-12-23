# UltrasoundStorageDesign

超声采集数据的单文件存储格式（`.uss`）与读写库。面向工业无损检测：连续数小时写入波形，崩溃或掉电后不丢已确认的数据，多年后仍能按位置取回原始 A 扫并核验完整。

- 一次采集一个文件，自带解释波形所需的信息，不依赖数据库。
- 每次刷新都落盘；采集中即可由其他进程读取。
- 波形逐位无损，缺失、全零和质量不可用分开记录。
- C++20 实现，公开接口是一份 [C11 头文件](include/uss_core.h)，附 `.NET` 绑定（`net10.0`、`net48`）和命令行工具 `uss-cli`。

**状态：开发中，尚未发布。**存取核心、`.NET` 绑定和发行包在 Linux x64 上可用并有自动测试；Windows 版只在 Wine 中测过；视图层尚未开始。文件格式与接口都可能不兼容地改变，现在写出的文件只用于开发和测试。

## 使用

```bash
nix build .#uss-release        # 生成 Linux、Windows 压缩包和 NuGet 包，在 result/
```

Linux 包需要 glibc 2.27 以上，Windows 包需要 Windows 10 以上，都不带其他运行库。怎样在 C 与 .NET 项目里引用见 [`examples/`](examples/)，文件内容见[发行包说明](docs/SDK_CONTRACT.md#release-package)。

## 开发

```bash
nix develop                    # 或自备 CMake、Ninja；依赖可用 -DUSS_BUNDLED_DEPS=ON 自动下载
cmake -S . -B build -G Ninja && cmake --build build
ctest --test-dir build -j
build/uss-cli inspect tests/fixtures/single.uss
```

从[产品设计](docs/DESIGN.md)开始读，其余见[文档索引](docs/README.md)。

## 许可证

[Apache-2.0](LICENSE)。发行包静态链接的第三方库的许可证见包内 `THIRD_PARTY_NOTICES.txt`。
