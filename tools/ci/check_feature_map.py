#!/usr/bin/env python3
"""§18.3/§18.5 feature_map 完整性门禁。

零第三方依赖（纯 TSV，不引入 YAML 解析器的原因见设计稿 §18.3）。

用法：
    python tools/ci/check_feature_map.py [仓库根]

校验项（任一不满足即 fail）：

1. 表头必须是 `feature_id 章节 特性 状态 测试文件 用例数` 六列。
2. feature_id 唯一；状态只能是 done / pending。
3. 测试文件必须存在；章节必须形如 §17 或 §17.2。
4. 状态为 done 的行，用例数必须 > 0（"done 但零用例"是无效声明）。
5. 同一测试文件上各行用例数之和不得超过该文件实际的 CUPEL_TEST 数量
   （防止"把 1 个用例复制成 10 行 done"）。
6. `Tests/Unit/**/*_test.cpp` 的每个文件至少被一行引用（特性不得漏登）。
"""

from __future__ import annotations

import re
import sys
from collections import defaultdict
from pathlib import Path

HEADER = ["feature_id", "章节", "特性", "状态", "测试文件", "用例数"]
STATUS = {"done", "pending"}
SECTION = re.compile(r"^§\d+(\.\d+)*$")
TEST_CASE = re.compile(r"^CUPEL_TEST\(", re.MULTILINE)


def count_cases(path: Path) -> int:
    return len(TEST_CASE.findall(path.read_text(encoding="utf-8-sig", errors="replace")))


def main(argv: list[str]) -> int:
    root = Path(argv[1]).resolve() if len(argv) > 1 else Path(__file__).resolve().parents[2]
    mapfile = root / "Tests" / "Unit" / "feature_map.tsv"
    if not mapfile.is_file():
        print(f"找不到 {mapfile}（§18.3 要求每个已交付特性必须登记）")
        return 1

    problems: list[str] = []
    seen: dict[str, int] = {}
    per_file: dict[str, int] = defaultdict(int)
    rows = 0

    lines = mapfile.read_text(encoding="utf-8-sig").splitlines()
    if not lines or lines[0].split("\t") != HEADER:
        print(f"表头不合规：期望 {chr(9).join(HEADER)}")
        return 1

    for lineno, raw in enumerate(lines[1:], 2):
        if not raw.strip():
            continue
        cols = raw.split("\t")
        if len(cols) != len(HEADER):
            problems.append(f"feature_map.tsv:{lineno}: 列数 {len(cols)} != {len(HEADER)}")
            continue
        fid, section, _name, status, testfile, count = cols
        rows += 1
        if fid in seen:
            problems.append(f"feature_map.tsv:{lineno}: feature_id 重复 '{fid}'（首见于第 {seen[fid]} 行）")
        seen[fid] = lineno
        if status not in STATUS:
            problems.append(f"feature_map.tsv:{lineno}: 状态 '{status}' 非法（只允许 done/pending）")
        if not SECTION.match(section):
            problems.append(f"feature_map.tsv:{lineno}: 章节 '{section}' 不合规（应形如 §17.2）")
        try:
            n = int(count)
        except ValueError:
            problems.append(f"feature_map.tsv:{lineno}: 用例数 '{count}' 不是整数")
            continue
        if status == "done" and n <= 0:
            problems.append(f"feature_map.tsv:{lineno}: '{fid}' 声明 done 但用例数为 {n}")
        path = root / testfile
        if not path.is_file():
            problems.append(f"feature_map.tsv:{lineno}: 测试文件不存在 {testfile}")
            continue
        per_file[testfile] += n

    actual = {
        str(p.relative_to(root)).replace("\\", "/"): count_cases(p)
        for p in sorted((root / "Tests" / "Unit").rglob("*_test.cpp"))
    }
    for testfile, declared in sorted(per_file.items()):
        real = actual.get(testfile, 0)
        if declared > real:
            problems.append(
                f"{testfile}: 登记用例数 {declared} 超过文件内实际 CUPEL_TEST 数 {real}"
            )
    for testfile, real in sorted(actual.items()):
        if testfile not in per_file:
            problems.append(f"{testfile}: 有 {real} 个用例但未在 feature_map.tsv 登记")

    for p in problems:
        print(p)
    if problems:
        print(f"\nfeature_map 门禁失败：{len(problems)} 处问题（{rows} 行登记）")
        return 1
    print(
        f"feature_map 门禁通过：{rows} 条特性，{len(per_file)} 个测试文件，"
        f"{sum(actual.values())} 个实际用例全部有归属"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
