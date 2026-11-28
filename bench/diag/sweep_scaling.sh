#!/usr/bin/env bash
# 扩展性：**成对比值**法。每个 N 做 5 对 (1 线程, N 线程) 交替测量，取比值中位。
# 为什么不用"分别测再相除"：本机外部负载会让单次测量漂 ±40%，两个不同时刻的数相除
# 等于噪声／噪声。成对交替让负载对分子分母等价，比值本身才稳。
set -u
EXE=./build/release/tools/cupel-bench.exe
one() {
  "$EXE" "build/perfrun/indep_$2.cc2" --iterations=3 --affinity="$1" 2>/dev/null \
    | grep "执行中位数" | sed 's/[^0-9.]//g'
}
row() {
  local mask="$1" n="$2" pairs=""
  for i in 1 2 3 4 5; do
    local a b
    a=$(one "$mask" 1)
    b=$(one "$mask" "$n")
    if [ -n "$a" ] && [ -n "$b" ]; then pairs+="${a} ${b}"$'\n'; fi
  done
  printf '%s' "$pairs" | python bench/diag/sweep_ratio.py "$3" "$n"
}
echo "cluster,n,speedup_median,speedup_min,speedup_max"
for n in 2 3 4 5 6; do row 0xffc03 "$n" P; done
row 0xffc03 12 P
for n in 2 3 4 5 6 7 8; do row 0x3fc "$n" E; done
