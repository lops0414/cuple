#!/usr/bin/env python3
"""§25.3 门禁：文档内部链接必须指向存在的文件。

用法：
    python tools/ci/check_links.py [根目录]

规则：
1. 扫描 `docs/**/*.md`（以及根 `README.md`）里的 Markdown 链接 `[text](target)`；
2. `http(s)://`、`mailto:`、纯锚点 `#...` 一律跳过（外部链接不归本地门禁管）；
3. 相对路径按**当前文件所在目录**解析，允许带 `#anchor` 后缀（只校验路径部分）；
4. 目标不存在即失败——文档里指向已删除/改名的文件，读者点进去就是 404。

代码块（``` 围起来的片段）里的内容不参与扫描：那里的方括号是示例。
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

LINK = re.compile(r"\[([^\]]*)\]\(([^)\s]+)\)")
FENCE = re.compile(r"```.*?```", re.S)


def line_of(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def main(argv: list[str]) -> int:
    root = Path(argv[1]).resolve() if len(argv) > 1 else Path(__file__).resolve().parents[2]
    files: list[Path] = []
    docs = root / "docs"
    if docs.is_dir():
        files.extend(sorted(docs.rglob("*.md")))
    readme = root / "README.md"
    if readme.is_file():
        files.append(readme)
    findings: list[str] = []
    scanned = 0
    for path in files:
        if path.name == "_template.md":
            continue  # 模板里的链接是占位符（NN-xxx.md），不是真链接
        scanned += 1
        raw = path.read_text(encoding="utf-8")
        # 用等长空白替换代码块，保证行号不偏移
        text = FENCE.sub(lambda m: " " * len(m.group(0)), raw)
        for m in LINK.finditer(text):
            target = m.group(2)
            if target.startswith(("http://", "https://", "mailto:", "#")):
                continue
            target = target.split("#", 1)[0]
            if not target:
                continue
            resolved = (path.parent / target).resolve()
            if not resolved.exists():
                findings.append(
                    f"{path.relative_to(root)}:{line_of(raw, m.start())}: "
                    f"链接目标不存在：{target}"
                )
    for f in findings:
        print(f)
    if findings:
        print(f"\n链接检查失败：{len(findings)} 个坏链接（扫描 {scanned} 个文件）")
        return 1
    print(f"链接检查通过：{scanned} 个文件，0 个坏链接")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
