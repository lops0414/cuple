#!/usr/bin/env python3
"""§8 标准库成员索引：从 Tests/Unit/feature_map.tsv 生成 docs/reference/stdlib-index.md。

用法：
    python tools/ci/gen_stdlib_index.py .            # 生成/更新
    python tools/ci/gen_stdlib_index.py . --check    # 门禁：文档与 feature_map 是否一致
"""
from __future__ import annotations

import sys
from pathlib import Path


def build(root: Path) -> tuple[str, int]:
    rows: list[list[str]] = []
    text = (root / "Tests/Unit/feature_map.tsv").read_text(encoding="utf-8")
    for line in text.splitlines():
        parts = line.split("\t")
        if len(parts) < 5:
            continue
        if parts[1] != "§8":
            continue
        rows.append(parts)
    out = [
        "# 标准库成员索引（§8）",
        "",
        "> 由 `tools/ci/gen_stdlib_index.py` 从 `Tests/Unit/feature_map.tsv` 生成，**勿手改**。",
        "> 每一行对应一条已登记的标准库能力；状态列与 feature_map 同步。",
        "",
        f"共 {len(rows)} 条。",
        "",
        "| 特性 | 成员/能力 | 状态 | 测试 |",
        "|---|---|---|---|",
    ]
    for parts in rows:
        fid, _sec, name, status, test = parts[0], parts[1], parts[2], parts[3], parts[4]
        out.append(f"| `{fid}` | {name} | {status} | `{test}` |")
    return "\n".join(out) + "\n", len(rows)


def main(argv: list[str]) -> int:
    root = Path(argv[1]) if len(argv) > 1 else Path(".")
    text, count = build(root)
    path = root / "docs/reference/stdlib-index.md"
    if "--check" in argv:
        current = path.read_text(encoding="utf-8") if path.exists() else ""
        if current != text:
            print("stdlib-index 与 feature_map 不一致：请运行 tools/ci/gen_stdlib_index.py .")
            return 1
        print(f"stdlib-index 门禁通过：{count} 条 §8 特性与文档一致")
        return 0
    path.write_text(text, encoding="utf-8")
    print(f"已生成 {path}（{count} 条 §8 特性）")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
