#!/usr/bin/env python3
"""§12.1 快速路径门禁：**所有** `examples/*.cc2` 必须走 `pipeline=direct`，
且与 AST 路径的 stdout / 退出码**逐字节一致**。

用户 2026-11-28 明确要求：**不是"至少一半"，是"必须全量都一致"**。
所以这条门禁现在就是**红的**——它把目标钉成机器判据，随直发器子集扩张而逐步变绿，
`EXPECTED_FALLBACK` 必须最终清零（清不掉就是没做完，不许改判据）。

用法：
    python tools/ci/check_direct_coverage.py --cupel build/tools/cupel.exe
退出码：0 = 全部 direct 且输出一致；1 = 仍有回退或不一致（初期必然为 1）。
"""
from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys

# 已知尚未覆盖、当前会回退的示例。**这个集合只许变小，不许变大。**
# 每清掉一个就从这里删一行；删空的当天，§12.1 才算真正达标。
EXPECTED_FALLBACK: set[str] = {
    "02_raii.cc2", "03_exceptions.cc2", "04_value_types.cc2",
    "05_interfaces.cc2", "06_containers.cc2", "07_managed_graph.cc2", "08_threads.cc2",
    "09_channels.cc2", "10_interop.cc2",
    "12_generics.cc2",
    "13_v020_syntax.cc2", "14_concurrency_stress.cc2", "15_interop_advanced.cc2",
    "16_stdlib_extras.cc2", "17_v021_features.cc2",
}


def run(cmd: list[str]) -> tuple[int, str, str]:
    # **必须显式 utf-8**：Windows 默认按 ANSI 代码页（中文机器是 GBK）解码子进程输出，
    # 而这个仓库的 CLI 全用 UTF-8 输出中文诊断 —— 默认解码会抛 UnicodeDecodeError，
    # 把 `err` 变成 None，接着在下面抛 TypeError，于是门禁"红"得毫无道理（不是覆盖率问题）。
    # 这是本脚本第一版的真 bug，被 cupelc 那个 agent 撞出来。
    p = subprocess.run(cmd, capture_output=True, text=True, check=False,
                       encoding="utf-8", errors="replace")
    if p.returncode != 0 and not p.stderr and not p.stdout:
        raise RuntimeError(f"子进程无输出且返回 {p.returncode}: {cmd}")
    return p.returncode, p.stdout, p.stderr


def main() -> int:
    # Windows 控制台默认 GBK：本脚本输出含中文与 emoji，直接 print 会抛
    # UnicodeEncodeError（曾把"进度报告"变成 Traceback）。显式切到 UTF-8。
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--cupel", required=True)
    ap.add_argument("--examples", default="examples")
    args = ap.parse_args()

    files = sorted(pathlib.Path(args.examples).glob("*.cc2"))
    if not files:
        print(f"找不到示例：{args.examples}")
        return 1

    still_fallback: list[str] = []
    mismatched: list[str] = []
    direct: list[str] = []
    for f in files:
        rc_d, out_d, err_d = run([args.cupel, "--dump-pipeline", str(f)])
        piped = "direct" if "pipeline=direct" in err_d else "ast"
        rc_a, out_a, _ = run([args.cupel, "--pipeline=ast", str(f)])
        if rc_d != rc_a or out_d != out_a:
            mismatched.append(f"{f.name}: direct rc={rc_d} / ast rc={rc_a}")
        if piped == "direct":
            direct.append(f.name)
        else:
            still_fallback.append(f.name)

    print(f"示例总数 {len(files)}：direct {len(direct)}，回退 {len(still_fallback)}")
    if mismatched:
        print("❌ 双路输出不一致：")
        for m in mismatched:
            print("   ", m)
    if still_fallback:
        print("仍回退的示例：")
        for n in still_fallback:
            mark = "（已知，待清）" if n in EXPECTED_FALLBACK else "（**新增回退，不允许**）"
            print(f"    {n} {mark}")
        grew = [n for n in still_fallback if n not in EXPECTED_FALLBACK]
        if grew:
            print(f"❌ 回退集合变大了（{grew}）——只许变小")
            return 1
        print(f"⏳ 进度：还剩 {len(still_fallback)}/{len(files)} 个示例未走 direct。"
              f"用户要求**全量**，因此本门禁在清零前判红。")
        return 1
    if mismatched:
        return 1
    print("✅ 全部示例走 direct，且与 AST 路径输出逐字节一致")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
