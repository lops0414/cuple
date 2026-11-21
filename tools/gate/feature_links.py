#!/usr/bin/env python3
"""§25.3 门禁 3：示例 ↔ 特性映射（示例头部的特性编号必须登记且 done）。

设计稿写的是 `FEAT-xxx-nnn`；当前 feature_map 还有 `EXC-*` / `VAL-*` / `SEM-*`
等同样格式的编号，这里按"特性编号"的通用格式校验（登记表是事实来源）。

用法：
    python tools/gate/feature_links.py [仓库根]
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

FEAT = re.compile(r"[A-Z][A-Z0-9]*(?:-[A-Z0-9]+)+")


def main(argv: list[str]) -> int:
    root = Path(argv[1]).resolve() if len(argv) > 1 else Path(__file__).resolve().parents[2]
    mapfile = root / "Tests" / "Unit" / "feature_map.tsv"
    if not mapfile.is_file():
        print(f"找不到 {mapfile}")
        return 1

    status: dict[str, str] = {}
    for line in mapfile.read_text(encoding="utf-8-sig").splitlines()[1:]:
        cols = line.split("\t")
        if len(cols) >= 4:
            status[cols[0]] = cols[3]

    problems: list[str] = []
    examples = sorted((root / "examples").glob("*.cc2"))
    if not examples:
        print("examples/ 下没有 .cc2 示例")
        return 1

    readme = (root / "examples" / "README.md").read_text(encoding="utf-8")
    for p in examples:
        header: list[str] = []
        for line in p.read_text(encoding="utf-8").splitlines():
            if not line.startswith("//"):
                break
            header.append(line)
        ids = FEAT.findall("\n".join(header))
        if not ids:
            problems.append(f"{p.name}: 头注释里没有特性编号")
        for fid in ids:
            state = status.get(fid)
            if state is None:
                problems.append(f"{p.name}: {fid} 未登记在 feature_map.tsv")
            elif state != "done":
                problems.append(f"{p.name}: {fid} 状态是 {state}（示例要求 done）")
        if p.name not in readme:
            problems.append(f"{p.name}: examples/README.md 的清单里没有它")

    for problem in problems:
        print(problem)
    if problems:
        print(f"\nfeature_links 门禁失败：{len(problems)} 处问题")
        return 1
    print(f"feature_links 门禁通过：{len(examples)} 个示例的特性回链全部有效")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))