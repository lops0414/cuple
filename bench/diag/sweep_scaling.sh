#!/usr/bin/env bash
# 扩展性（**历史口径**）：同一个 N 任务脚本，绑到「1 个核」vs「N 个核」。
# 优点：两次运行的工作量、脚本形状、二进制完全相同，只有亲和性变化 —— 噪声最小，
# 也是 docs/internals/performance.md 历次记录用的口径（便于跨时间对比）。
set -u
EXE=./build/release/tools/cupel-bench.exe
one() { "$EXE" "build/perfrun/indep_$2.cc2" --iterations=3 --affinity="$1" 2>/dev/null \
        | grep "执行中位数" | sed 's/[^0-9.]//g'; }
row() { # $1=簇标签 $2=串行 mask(单核) $3=N 核 mask $4=n
  local pairs=""
  for i in 1 2 3 4 5; do
    local a b
    a=$(one "$2" "$4")     # 同一脚本，但只给 1 个核 → 串行
    b=$(one "$3" "$4")     # 给 N 个核 → 并行
    if [ -n "$a" ] && [ -n "$b" ]; then pairs+="${a} ${b}"$'\n'; fi
  done
  printf '%s' "$pairs" | python bench/diag/sweep_ratio.py "$1" "$4"
}
echo "cluster,n,speedup_median,speedup_min,speedup_max"
for n in 2 3 4 5 6; do row P 0x4 0xffc03 "$n"; done
row P 0x4 0xffc03 12
for n in 2 3 4 5 6 7 8; do row E 0x4 0x3fc "$n"; done
