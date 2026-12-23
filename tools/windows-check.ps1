<#
.SYNOPSIS
在 Windows x64 上用 MSVC 编译本库并运行全部测试，结果写进一份报告。

.DESCRIPTION
需要：Visual Studio 2022 或更新版本（含“使用 C++ 的桌面开发”，自带 CMake 与 Ninja）、.NET 10 SDK。
第一次运行会联网下载第三方源码和 NuGet 包。除构建目录外不改动系统。

.PARAMETER BuildDir
构建目录，默认为仓库下的 build-msvc。它所在的磁盘就是被测的文件系统。

.PARAMETER Release
发行目录（nix build .#uss-release 的产物）。给出时再用其中的包编译并运行 examples\，测的是真正交付的 uss.dll。

.EXAMPLE
powershell -ExecutionPolicy Bypass -File tools\windows-check.ps1 -Release C:\uss-release
#>
param([string]$BuildDir, [string]$Release)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (-not $BuildDir) { $BuildDir = Join-Path $root 'build-msvc' }
$version = (Get-Content (Join-Path $root 'VERSION') -TotalCount 1).Trim()
New-Item -ItemType Directory -Force $BuildDir | Out-Null
$BuildDir = (Resolve-Path $BuildDir).Path
$report = Join-Path $BuildDir 'windows-check.txt'
Remove-Item (Join-Path $BuildDir '*.log'), $report -ErrorAction SilentlyContinue # 沿用构建目录时，不让上次的日志混进报告
$results = New-Object System.Collections.Generic.List[string]
$env:DOTNET_CLI_TELEMETRY_OPTOUT = '1'
$env:DOTNET_NOLOGO = '1'

# 运行一步，输出写进各自的日志；返回是否成功。前一步失败不妨碍其余独立的步骤。
function Step([string]$name, [string]$log, [scriptblock]$body) {
    Write-Host "== $name"
    $path = Join-Path $BuildDir $log
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $old = $ErrorActionPreference
    $ErrorActionPreference = 'Continue' # 外部程序写标准错误不算失败，只看退出码
    $global:LASTEXITCODE = 0
    try { & $body 2>&1 | ForEach-Object { "$_" } | Out-File -Encoding utf8 $path; $ok = $LASTEXITCODE -eq 0 }
    catch { "$_" | Out-File -Encoding utf8 -Append $path; $ok = $false }
    $ErrorActionPreference = $old
    $line = '{0}  {1}（{2:n0} 秒，日志 {3}）' -f $(if ($ok) { '通过' } else { '失败' }), $name, $watch.Elapsed.TotalSeconds, $log
    $results.Add($line)
    Write-Host $line
    if (-not $ok) { Get-Content $path -Tail 30 | Write-Host }
    return $ok
}

# 载入 MSVC x64 的编译环境
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { throw '找不到 Visual Studio。请安装 Visual Studio 2022 或 Build Tools，并勾选“使用 C++ 的桌面开发”。' }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio 里没有 C++ x64 编译器。请在安装程序中勾选“使用 C++ 的桌面开发”。' }
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -LiteralPath "env:$($Matches[1])" -Value $Matches[2] }
}
foreach ($tool in 'cl', 'cmake', 'ninja', 'dotnet') {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { throw "找不到 $tool。" }
}

$jobs = [Math]::Max(2, [int][Math]::Min([Environment]::ProcessorCount, 12))
$built = Step 'MSVC 编译' 'compile.log' {
    cmake -S $root -B $BuildDir -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DUSS_BUNDLED_DEPS=ON -DUSS_DOTNET_TESTS=ON
    if ($LASTEXITCODE -eq 0) { cmake --build $BuildDir }
}
if ($built) {
    Step '全部测试' 'tests.log' { ctest --test-dir $BuildDir -j $jobs --output-on-failure } | Out-Null
    $results.Add('未运行  与参考实现互读的测试（reference.*）：参考实现依赖 Linux 的文件锁和内存限制')
    Step '写入与读取速度' 'bench.log' { & (Join-Path $BuildDir 'bin\uss_bench.exe') (Join-Path $BuildDir 'bench.uss') 10 lz4 } | Out-Null
    Remove-Item (Join-Path $BuildDir 'bench.uss') -ErrorAction SilentlyContinue
}

if ($Release) {
    $Release = (Resolve-Path $Release).Path
    $work = Join-Path $BuildDir 'package'
    if (Test-Path $work) { Remove-Item -Recurse -Force $work }
    New-Item -ItemType Directory $work | Out-Null
    Copy-Item -Recurse (Join-Path $root 'examples') (Join-Path $work 'examples')
    $examples = Join-Path $work 'examples'
    Expand-Archive (Join-Path $Release "uss-$version-win-x64.zip") $work
    $prefix = Join-Path $work "uss-$version-win-x64"

    Step '发行包：MSVC 链接 uss.lib' 'package-c.log' {
        cmake -S "$examples\c" -B "$work\c" -G Ninja "-DCMAKE_PREFIX_PATH=$prefix" -DCMAKE_BUILD_TYPE=Release
        if ($LASTEXITCODE -eq 0) { cmake --build "$work\c" }
        if ($LASTEXITCODE -eq 0) { & "$work\c\quickstart.exe" $examples "$work\c.uss" }
        if ($LASTEXITCODE -eq 0) { & "$prefix\bin\uss-cli.exe" verify "$work\c.uss" }
    } | Out-Null

    @"
<configuration>
  <packageSources><clear /><add key="release" value="$Release" /><add key="nuget.org" value="https://api.nuget.org/v3/index.json" /></packageSources>
  <packageSourceMapping>
    <packageSource key="release"><package pattern="Uss.Core" /></packageSource>
    <packageSource key="nuget.org"><package pattern="*" /></packageSource>
  </packageSourceMapping>
  <config><add key="globalPackagesFolder" value="$work\packages" /></config>
</configuration>
"@ | Out-File -Encoding utf8 "$work\nuget.config"
    $compiled = Step '发行包：编译 .NET 示例' 'package-dotnet.log' {
        dotnet build "$examples\dotnet\Quickstart.csproj" -c Release --artifacts-path "$work\dotnet" --disable-build-servers
    }
    if ($compiled) {
        Step '发行包：.NET 10' 'package-net10.log' { dotnet "$work\dotnet\bin\Quickstart\release_net10.0\Quickstart.dll" "$work\net10.uss" } | Out-Null
        Step '发行包：.NET Framework 4.8' 'package-net48.log' { & "$work\dotnet\bin\Quickstart\release_net48\Quickstart.exe" "$work\net48.uss" } | Out-Null
    }
}

$os = Get-CimInstance Win32_OperatingSystem
$drive = Get-Volume -DriveLetter $BuildDir.Substring(0, 1) -ErrorAction SilentlyContinue
$framework = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\NET Framework Setup\NDP\v4\Full' -ErrorAction SilentlyContinue).Release
@(
    "USS $version 在 Windows 上的检查结果，$(Get-Date -Format 'yyyy-MM-dd HH:mm')"
    "系统：$($os.Caption) $($os.Version)；文件系统：$($drive.FileSystem)；.NET Framework 版本号：$framework；.NET SDK：$(dotnet --version)"
    "编译器：$((cmd /c 'cl 2>&1' | Select-Object -First 1))"
    ''
    $results
    ''
    if (Test-Path (Join-Path $BuildDir 'tests.log')) { Get-Content (Join-Path $BuildDir 'tests.log') -Encoding utf8 | Select-String 'tests passed|Failed|Not Run|Timeout' | ForEach-Object { $_.Line } }
    if (Test-Path (Join-Path $BuildDir 'bench.log')) { ''; Get-Content (Join-Path $BuildDir 'bench.log') -Encoding utf8 }
) | Out-File -Encoding utf8 $report
Write-Host "`n报告：$report"
if ($results | Where-Object { $_.StartsWith('失败') }) { exit 1 }
