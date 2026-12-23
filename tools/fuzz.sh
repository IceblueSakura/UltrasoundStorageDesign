#!/usr/bin/env bash
# 构建并运行模糊测试，需要 Clang：nix develop .#fuzz -c tools/fuzz.sh [每个目标的秒数] [进程数] [目标…]
# 语料累积在 build-fuzz/corpus/，出问题的输入留在 build-fuzz/findings/。
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
seconds=${1:-600} jobs=${2:-$(($(nproc) / 2))}
targets=("${@:3}")
[ ${#targets[@]} -gt 0 ] || targets=(file definition codec)
build=$root/build-fuzz

CC=clang CXX=clang++ cmake -S "$root" -B "$build" -G Ninja -DUSS_BUILD_TESTS=OFF -DUSS_FUZZ=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null
cmake --build "$build"
"$build/tests/fuzz/uss_fuzz_seeds" "$build/tests/fuzz/seeds"

# 程序自带的上限每秒才检查一次；有 systemd 时另由内核限制整组进程的内存。
limit=()
if systemd-run --user --scope -q true 2>/dev/null; then
  limit=(systemd-run --user --scope -q -p "MemoryMax=$((jobs + 2))G" -p MemorySwapMax=0)
else
  echo "警告：没有可用的 systemd 用户会话，内存只由程序自己限制" >&2
fi

status=0
for target in "${targets[@]}"; do
  mkdir -p "$build/corpus/$target" "$build/findings"
  # 多进程方式默认只数超时和内存超限、不报错退出，须关掉。
  options=(-fork="$jobs" -ignore_ooms=0 -ignore_timeouts=0 -max_total_time="$seconds" -max_len=65536 -timeout=20 -rss_limit_mb=1024 -malloc_limit_mb=256
    -artifact_prefix="$build/findings/$target-")
  [ "$target" != definition ] || options+=(-dict="$build/tests/fuzz/seeds/json.dict")
  echo "== $target：$seconds 秒，$jobs 个进程"
  USS_FUZZ_SEEDS=$build/tests/fuzz/seeds/$target "${limit[@]}" nice -n 19 "$build/tests/fuzz/uss_fuzz_$target" "${options[@]}" \
    "$build/corpus/$target" "$build/tests/fuzz/seeds/$target" >"$build/findings/$target.log" 2>&1 || status=1
  grep -E "^#[0-9]+: cov" "$build/findings/$target.log" | tail -1 || true
  grep -E "^SUMMARY|runtime error|不变量" "$build/findings/$target.log" | sort | uniq -c | head -20 || true
done
exit $status
