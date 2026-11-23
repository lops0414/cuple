#!/usr/bin/env python3
"""§23.5 错误码完整性门禁：ErrCode 枚举 ↔ docs/reference/errors.md 双向一致。

规则：
1. `modules/cupel.core.types.cppm` 里 `enum class ErrCode` 的每个非 none 值，
   必须在 `docs/reference/errors.md` 的表格中有一条（码 + 枚举名都对得上）；
2. 文档里的每个 `E_<域>_<四位>` 条目，必须能在枚举里找到同名枚举值；
3. 文档码的四位数字必须等于枚举值（码号冻结，§18.2）。

用法：python tools/ci/check_error_codes.py [根目录]
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

ENUM_RE = re.compile(
    r"^\s*(?P<name>[a-z][a-z0-9_]*)\s*=\s*(?P<num>\d+)\s*,?\s*(?://\s*(?P<code>E_[A-Z]+_\d{4}))?",
    re.MULTILINE,
)
DOC_RE = re.compile(r"\|\s*`(?P<code>E_[A-Z]+_(?P<num>\d{4}))`\s*\|\s*`(?P<name>[a-z][a-z0-9_]*)`\s*\|")


def parse_enum(text: str) -> dict[str, int]:
    start = text.find("enum class ErrCode")
    if start < 0:
        raise SystemExit("check_error_codes: 找不到 enum class ErrCode")
    end = text.find("};", start)
    block = text[start:end]
    out: dict[str, int] = {}
    for m in ENUM_RE.finditer(block):
        name = m.group("name")
        num = int(m.group("num"))
        if name == "none":
            continue
        out[name] = num
    return out


def parse_doc(text: str) -> dict[str, tuple[str, int]]:
    out: dict[str, tuple[str, int]] = {}
    for m in DOC_RE.finditer(text):
        out[m.group("name")] = (m.group("code"), int(m.group("num")))
    return out


def main(argv: list[str]) -> int:
    root = Path(argv[1]) if len(argv) > 1 else Path(".")
    enum_src = (root / "modules" / "cupel.core.types.cppm").read_text(encoding="utf-8")
    doc_src = (root / "docs" / "reference" / "errors.md").read_text(encoding="utf-8")
    enum = parse_enum(enum_src)
    doc = parse_doc(doc_src)

    problems: list[str] = []
    for name, num in sorted(enum.items(), key=lambda kv: kv[1]):
        if name not in doc:
            problems.append(f"枚举 {name} = {num} 在 errors.md 中没有条目")
            continue
        code, doc_num = doc[name]
        if doc_num != num:
            problems.append(f"枚举 {name} 的码号 {doc_num:04d} 与枚举值 {num} 不一致（{code}）")

    for name, (code, _num) in sorted(doc.items()):
        if name not in enum:
            problems.append(f"errors.md 的 {code}（{name}）在 ErrCode 枚举中不存在")

    if problems:
        print("错误码门禁失败：")
        for p in problems:
            print(f"  - {p}")
        return 1
    print(f"错误码门禁通过：{len(enum)} 个枚举值全部在 errors.md 有对应条目")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
