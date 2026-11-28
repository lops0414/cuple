#!/usr/bin/env python3
"""生成 N 个**独立计算**线程的 §6.10 验收脚本（N = 1..12）。

为什么需要它：`thread_scaling.cc2` 让 N 个线程对同一个 shared 原子 `fetch_add`，
那测的是 cache line 争用，不是调度器扩展性。§6.10 的「N 核 ≥X×」必须用**独立工作**
（每线程只做局部算术、结束时各写自己的一组）来测。

用法：
    python bench/diag/gen_indep.py --out build/perfrun --tasks 1,2,3,4,5,6
    ./build/release/tools/cupel-bench.exe build/perfrun/indep_6.cc2 --iterations=5 --affinity=0xffc03

绑核见 `cupel-bench --cpus`（P 组 = 带超线程的核，E 组 = 不带）。
"""
from __future__ import annotations

import argparse
import pathlib

TEMPLATE = """// 由 bench/diag/gen_indep.py 生成：{n} 个**独立**计算线程（§6.10 验收基准）。
// 每个线程只做局部算术、不共享写；结束各写自己的一次，争用可忽略。
import std;

shared sink: std::atomic<i64> = 0;

work: (n: i64) -> i64 = {{
    acc: i64 = 0;
    for 0 ..< n do (i) {{ acc = (acc * 31 + i) % 1000003; }}
    return acc;
}}

main: () -> int = {{
{spawn}
{join}
    sink.store(1);
    std::println("done");
    return 0;
}}
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="build/perfrun")
    ap.add_argument("--tasks", default="1,2,3,4,5,6")
    ap.add_argument("--work", type=int, default=200000, help="每个线程的循环次数")
    args = ap.parse_args()

    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for n in (int(x) for x in args.tasks.split(",") if x.strip()):
        spawn = "\n".join(f"    t{i} := thread::spawn(work, {args.work});" for i in range(1, n + 1))
        join = "    " + " ".join(f"t{i}.join();" for i in range(1, n + 1))
        (out / f"indep_{n}.cc2").write_text(
            TEMPLATE.format(n=n, spawn=spawn, join=join), encoding="utf-8")
        print(out / f"indep_{n}.cc2")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
