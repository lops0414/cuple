#!/usr/bin/env python3
"""§25.3 门禁：文档/示例里引用的特性编号必须真实存在于特性账本。

用法：
    python tools/ci/check_feat_refs.py [根目录]

规则：
1. 扫描 `docs/**/*.md`、`examples/**/*.cc2`、`README.md` 里出现的 `FEAT-...` 编号；
2. 每个编号都必须能在 `Tests/Unit/feature_map.tsv` 的第一列找到；
3. 找不到即失败——文档里挂一个不存在的编号，读者按图索骥会扑空。

`FEAT-XXXX` 这种占位写法（含 `XXXX`/`NNN`/`xxx`）跳过。
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

REF = re.compile(r"\bFEAT(?:-[A-Z0-9]+)+-?")
PLACEHOLDER = re.compile(r"XXXX|NNN|xxx|XXX")


def main(argv: list[str]) -> int:
    root = Path(argv[1]).resolve() if len(argv) > 1 else Path(__file__).resolve().parents[2]
    ledger = root / "Tests/Unit/feature_map.tsv"
    if not ledger.is_file():
        print(f"找不到特性账本：{ledger}")
        return 1
    known: set[str] = set()
    for line in ledger.read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#") or line.startswith("feature_id"):
            continue
        known.add(line.split("\t", 1)[0])

    files: list[Path] = [root / "README.md"] if (root / "README.md").is_file() else []
    for sub in ("docs", "examples"):
        base = root / sub
        if base.is_dir():
            files.extend(sorted(base.rglob("*.md")))
            files.extend(sorted(base.rglob("*.cc2")))

    findings: list[str] = []
    scanned = 0
    for path in files:
        scanned += 1
        text = path.read_text(encoding="utf-8")
        for m in REF.finditer(text):
            ref = m.group(0).rstrip("-")
            tail = text[m.end() : m.end() + 2]
            if PLACEHOLDER.search(ref):
                continue
            # 区间写法 `FEAT-VAL-001..005`：逐个展开会让文档写法绑死账本，只要求人保证两端
            if tail == "..":
                continue
            # `FEAT-STR-*` 这类通配前缀（正则只吃到 `FEAT-STR`）：段数不足 3 即视为前缀
            if ref.count("-") < 2:
                continue
            if ref not in known:
                line = text.count("\n", 0, m.start()) + 1
                findings.append(f"{path.relative_to(root)}:{line}: 未登记的特性编号 {ref}")

    for f in findings:
        print(f)
    if findings:
        print(f"\n特性编号检查失败：{len(findings)} 处引用了未登记的编号（扫描 {scanned} 个文件）")
        return 1
    print(f"特性编号检查通过：{scanned} 个文件，0 处悬空引用")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
