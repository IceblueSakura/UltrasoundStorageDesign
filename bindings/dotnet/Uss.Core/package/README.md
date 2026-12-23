# Uss.Core

超声检测采集数据的单文件存储（`.uss`）：连续写入、边写边读、封存、核验与恢复。

支持 `net10.0` 与 `net48`，自带 Windows x64 和 Linux x64（glibc 2.27 起）的本机库，不需要另外安装。只支持 64 位进程；`.NET Framework` 程序请把 `PlatformTarget` 设为 `x64`。

```csharp
using UssWriter writer = UssWriter.Create("scan.uss");
writer.BeginScan(new UssScanOptions(publicJson, patternJson));
writer.Append(frameCount, groups, columns);      // 已接收，原始数据先别丢
writer.Flush();                                  // 已落盘
long safe = writer.Progress.CommittedFrames;     // 此前的帧可以释放
writer.CompleteScan();
writer.Seal();
```

完整示例见[项目仓库](https://github.com/IceblueSakura/UltrasoundStorageDesign)的 `examples/`，接口说明与文件格式见 `docs/`。

**格式与接口尚未冻结**：不同版本之间不保证能互相读取文件，请只用于开发和测试。
