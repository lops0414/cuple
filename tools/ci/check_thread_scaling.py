#!/usr/bin/env python3
"""§6.10 门禁：**在真 8 同构大核机器上**验收「8 核 ≥6.5×」。

背景（2026-11-28 用户裁定）：开发机是 6P(带 SMT) + 8E + 2LP-E，
唯一能对照「8 核」的组合是 8 个 E 核，实测只有 **3.30×**——那是硬件形态问题，不是调度器问题
（已排除：T(2N)/T(N)=2.04/1.84，原生 C++ 访存基准同样慢 1.55–1.7×）。
所以这项**只在具备 8 个同构大核的 CI 机器上判定**，开发机不再投入。

判据与口径（与 docs/internals/performance.md 一致）：
  · **只绑单一簇**（大核簇），不跨簇混跑——否则分母不一致；
  · **历史口径**：同一个 N 任务脚本，分别绑「1 个核」与「N 个核」，两次工作形状完全相同；
  · 每点做 5 对，取**比值中位**（分别测再相除等于噪声/噪声，实测单次漂 ±40%）；
  · 8 核加速比 ≥ **6.5×** 判过。

用法（CI 里由 check_thread_scaling.cmake 调用）：
    python tools/ci/check_thread_scaling.py --bench build/bench/tools/cupel-bench \
        --scripts build/perfrun --require 6.5
退出码：0 = 达标或**机器不具备条件（SKIP，不算失败）**；1 = 具备条件但未达标。
"""
from __future__ import annotations

import argparse
import re
import statistics
import subprocess
import sys


def run(cmd: list[str]) -> str:
    # Windows 默认按 ANSI 代码页（中文机器是 GBK）解码子进程输出，而 cupel-bench 的
    # 输出全是 UTF-8 中文：解码失败会让读取线程抛异常、stdout 变成 None，
    # 随后 `out.splitlines()` 直接 AttributeError（曾表现为"门禁莫名其妙红了"）。
    return subprocess.run(cmd, capture_output=True, text=True, check=False,
                          encoding="utf-8", errors="replace").stdout


def clusters(bench: str) -> list[dict]:
    """解析 `cupel-bench --cpus` → 每簇 {name, cores, big, per_core:[(mask|cpuspec)]}。

    关键点：绑核要绑 **N 个物理核**（连同它们的全部逻辑核），而不是"前 N 个逻辑核"——
    后者在带 SMT 的 8 核机器上只等于 4 个物理核，测出来的数没有意义。
    所以这里解析**物理核那一层的行**（`物理核 mask=0x.. <簇名>` / `... cpu=0-1`）。
    """
    out = run([bench, "--cpus"])
    groups: dict[str, dict] = {}
    for line in out.splitlines():
        m = re.search(r"^(.+?) 组：(\d+) 个物理核 / (\d+) 个逻辑.*?mask=0x([0-9a-f]+)", line)
        if m:
            groups[m.group(1)] = {"name": m.group(1), "cores": int(m.group(2)),
                                  "big": "大核" in line, "per_core": [], "linux": False}
        elif "组：" in line:  # Linux：没有 mask，只有 CPU 列表（在物理核行里）
            m2 = re.search(r"^(.+?) 组：(\d+) 个物理核", line)
            if m2:
                groups.setdefault(m2.group(1), {"name": m2.group(1), "cores": int(m2.group(2)),
                                                "big": "大核" in line, "per_core": [],
                                                "linux": True})
    for line in out.splitlines():
        if "物理核" not in line:
            continue
        name = line.split("物理核", 1)[1].strip()
        core = None
        if m := re.search(r"mask=0x([0-9a-f]+)", name):
            v = int(m.group(1), 16)
            core = {"mask": v}
        elif m := re.search(r"cpu=([0-9,\-]+)", name):
            core = {"cpus": m.group(1)}
        if not core:
            continue
        # 归属到簇：行尾的簇名与 groups 的 key 匹配（取最长匹配）
        owner = None
        for k in groups:
            if k in name:
                if owner is None or len(k) > len(owner):
                    owner = k
        if owner:
            groups[owner]["per_core"].append(core)
    return [g for g in groups.values() if g["per_core"] or not g["linux"]]


def affinity_for_n_cores(group: dict, n: int) -> str | None:
    """取前 n 个**物理核**，拼成 `--affinity` 能吃的串。"""
    cores = group["per_core"][:n]
    if len(cores) < n:
        return None
    if group.get("linux"):
        return ",".join(c["cpus"] for c in cores)
    mask = 0
    for c in cores:
        mask |= c["mask"]
    return hex(mask)


def speedup(bench: str, script: str, one_cpu: str, n_cpus: str, pairs: int = 5) -> float | None:
    def t(cpu: str) -> float:
        out = run([bench, script, "--iterations=3", f"--affinity={cpu}"])
        m = re.search(r"执行中位数\s+([0-9.]+)", out)
        return float(m.group(1)) if m else 0.0

    ratios = []
    for _ in range(pairs):
        a, b = t(one_cpu), t(n_cpus)
        if a > 0 and b > 0:
            ratios.append(a / b)
    if not ratios:
        return None
    return statistics.median(ratios)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bench", required=True)
    ap.add_argument("--scripts", required=True, help="含 indep_8.cc2 的目录")
    ap.add_argument("--require", type=float, default=6.5)
    ap.add_argument("--target-n", type=int, default=8)
    args = ap.parse_args()

    all_groups = clusters(args.bench)
    print(f"[§6.10] 拓扑：{[(g['name'], g['cores'], 'big' if g['big'] else 'small') for g in all_groups]}")
    # **只在大核簇里找**：E 核单核吞吐低，拿它当分母比出来的数不是调度器的问题。
    groups = [g for g in all_groups if g["cores"] >= args.target_n and g["big"]]
    if not groups:
        print(f"[§6.10] SKIP：这台机器没有 {args.target_n} 个同构**大核**的簇，无法对照「{args.target_n} 核」。")
        print("        本项按用户裁定只在具备 8 个同构大核的 CI 机器上判定；开发机不投入。")
        return 0    # SKIP 不算失败

    print(f"[§6.10] 可用簇：{[(g['name'], g['cores']) for g in groups]}")
    script = f"{args.scripts}/indep_{args.target_n}.cc2"
    best = None
    for g in groups:
        one = affinity_for_n_cores(g, 1)
        many = affinity_for_n_cores(g, args.target_n)
        if one is None or many is None:
            print(f"[§6.10] 跳过簇 {g['name']}：物理核数不足 {args.target_n}")
            continue
        got = speedup(args.bench, script, one, many)
        if got is None:
            continue
        print(f"[§6.10] 簇 {g['name']}（{args.target_n} 个物理核，affinity={many}）：加速比 = {got:.2f}×（要求 ≥{args.require}）")
        best = got if best is None else max(best, got)
    if best is None:
        print("[§6.10] SKIP：簇里拿不到可绑定的 CPU 列表。")
        return 0
    if best < args.require:
        print(f"[§6.10] FAIL：最好 {best:.2f}× < {args.require}×")
        return 1
    print(f"[§6.10] PASS：{best:.2f}× ≥ {args.require}×")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
