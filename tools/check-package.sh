#!/usr/bin/env bash
# 用打好的发行包编译并运行 examples/，确认包拿到手就能用。
# nix build .#uss-release && nix develop .#dotnet -c tools/check-package.sh result
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
release=$(realpath "${1:?用法：check-package.sh <发行目录>}")
version=$(cat "$root/VERSION")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1

quiet() { "$@" >"$work/log" 2>&1 || { cat "$work/log"; exit 1; }; } # 只在失败时显示输出

(cd "$release" && sha256sum --quiet -c SHA256SUMS)
cp -r "$root/examples" "$work/examples"

echo "== C：find_package"
tar xzf "$release/uss-$version-linux-x64.tar.gz" -C "$work"
prefix=$work/uss-$version-linux-x64
quiet cmake -S "$work/examples/c" -B "$work/c" -G Ninja -DCMAKE_PREFIX_PATH="$prefix"
quiet cmake --build "$work/c"
"$work/c/quickstart" "$work/examples" "$work/c.uss"

echo "== C：pkg-config"
PKG_CONFIG_PATH=$prefix/lib/pkgconfig
export PKG_CONFIG_PATH
# shellcheck disable=SC2046
cc "$work/examples/c/quickstart.c" -o "$work/pc" $(pkg-config --cflags --libs uss) -lm
LD_LIBRARY_PATH=$prefix/lib "$work/pc" "$work/examples" "$work/pc.uss"

echo "== .NET：NuGet 包"
cat >"$work/nuget.config" <<XML
<configuration>
  <packageSources><clear /><add key="release" value="$release" /><add key="nuget.org" value="https://api.nuget.org/v3/index.json" /></packageSources>
  <packageSourceMapping>
    <packageSource key="release"><package pattern="Uss.Core" /></packageSource>
    <packageSource key="nuget.org"><package pattern="*" /></packageSource>
  </packageSourceMapping>
  <config><add key="globalPackagesFolder" value="$work/packages" /></config>
</configuration>
XML
quiet dotnet build "$work/examples/dotnet/Quickstart.csproj" -c Release --artifacts-path "$work/dotnet" --disable-build-servers -v q
dotnet "$work/dotnet/bin/Quickstart/release_net10.0/Quickstart.dll" "$work/net10.uss"
net48=$work/dotnet/bin/Quickstart/release_net48
[ -f "$net48/uss.dll" ] || { echo "net48 的输出目录里没有 uss.dll"; exit 1; }
if command -v mono >/dev/null; then LD_LIBRARY_PATH=$prefix/lib mono "$net48/Quickstart.exe" "$work/net48.uss"; fi
if dotnet build "$work/examples/dotnet/Quickstart.csproj" -c Release -f net48 -p:PlatformTarget=x86 --artifacts-path "$work/x86" --disable-build-servers -v q >"$work/x86.log"; then
  echo "32 位程序应当编译失败"; exit 1
fi
grep -q "只支持 64 位进程" "$work/x86.log"

echo "== 命令行"
if [ -e /lib64/ld-linux-x86-64.so.2 ]; then
  "$prefix/bin/uss-cli" --version
  "$prefix/bin/uss-cli" verify "$work/c.uss" >/dev/null
else
  echo "本机没有标准位置的装载器，没有运行 uss-cli"
fi
echo "全部通过"
