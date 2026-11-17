#!/usr/bin/env python3
"""§18.7.9 代码卫生门禁 + §21.9 抑制白名单必须为空。

零第三方依赖。用法：
    python tools/ci/check_hygiene.py [仓库根]

为什么需要静态扫描：致命路径出问题时**不会**表现为"报错"，而是"弹框挂死"或"静默跑完"。
这两种病都不产生编译错误、也不产生测试失败，只能靠扫描源码把它们提前拦下来。

禁止清单（命中即 fail）：

1. `DebugBreak` / `__debugbreak` / `int 3` —— 无调试器时变错误对话框，有调试器时卡住不返回；
2. `MessageBox*` —— 显然；
3. 直调 `_CrtDbgReport` —— 绕过统一出口，证据格式不一致（设施自身除外）；
4. `system("pause")` / `getchar()` / `std::cin.get()` 收尾 —— 挂死 CI；
5. `Tests/` 下 `catch (...)` 后继续跑 —— 把"崩了"变成"静默跑完"，比弹窗更坏；
6. CTest 用 `PASS_REGULAR_EXPRESSION` 判成败 —— 崩了的进程可能因输出里恰好有某个词被判通过；
7. 测试 TU 里自写 SEH / `__try` —— 与设施抢接管权，证据被截断；
8. 抑制白名单（`no_sanitize` / `ASAN_OPTIONS=...suppressions`）—— §21 要求必须为空。

唯一豁免：`Tests/support/`——它就是那个"统一出口"，必须直调 CRT API 才能接管。
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

SOURCE_SUFFIXES = {".cpp", ".cppm", ".hpp", ".h", ".cc", ".cxx"}
CMAKE_SUFFIXES = {".cmake"}

# 豁免：设施自身（它就是那个"统一出口"，必须直调 CRT 才能接管）
EXEMPT = ("Tests/support/", "modules/cupel.core.fatal.cppm")

RULES: list[tuple[str, re.Pattern[str], str]] = [
    ("debug-break", re.compile(r"\bDebugBreak\b|__debugbreak|__asm\s*\{?\s*int\s+3"),
     "禁止 DebugBreak/__debugbreak/int 3（无调试器时弹错误框，见 §18.7.4 铁律 3）"),
    ("message-box", re.compile(r"\bMessageBox[AW]?\s*\("), "禁止 MessageBox（弹框即挂死）"),
    ("crt-report-direct", re.compile(r"\b_CrtDbgReport[AW]?\s*\("),
     "禁止直调 _CrtDbgReport（绕过统一出口，证据格式不一致）"),
    ("pause", re.compile(r"system\s*\(\s*\"pause\"|(?<![\w.])getchar\s*\(|std::cin\.get"),
     "禁止 pause/getchar/cin.get 收尾（挂死 CI）"),
    ("catch-all", re.compile(r"catch\s*\(\s*\.\.\.\s*\)"),
     "Tests/ 下禁止 catch(...) 后继续跑（把崩溃变成静默通过）"),
    ("seh-handler", re.compile(r"\b__try\b|\b__except\b|\bAddVectoredExceptionHandler\b"),
     "测试 TU 禁止自写 SEH（与 §18.7 设施抢接管权）"),
    ("suppression", re.compile(r"no_sanitize|ASAN_OPTIONS\s*=\s*[^\"']*suppressions|__lsan_ignore_object"),
     "抑制白名单必须为空（§21.9）"),
]


def rel(path: Path, root: Path) -> str:
    return path.relative_to(root).as_posix()


def exempt(path: Path, root: Path) -> bool:
    r = rel(path, root)
    return any(r.startswith(e) for e in EXEMPT)


def scan_text(path: Path, root: Path) -> list[str]:
    problems: list[str] = []
    text = path.read_text(encoding="utf-8-sig", errors="replace")
    in_comment_block = False
    is_test = rel(path, root).startswith("Tests/Unit/") and path.name.endswith("_test.cpp")
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw
        if in_comment_block:
            if "*/" in line:
                in_comment_block = False
            continue
        if "/*" in line and "*/" not in line:
            in_comment_block = True
            line = line.split("/*", 1)[0]
        code = line.split("//", 1)[0]
        if not code.strip():
            continue
        for rule, pattern, why in RULES:
            if rule == "catch-all" and not is_test:
                continue
            if rule == "seh-handler" and not rel(path, root).startswith("Tests/"):
                continue
            if exempt(path, root) and rule in {"crt-report-direct", "catch-all"}:
                continue
            if pattern.search(code):
                problems.append(f"{rel(path, root)}:{lineno}: [{rule}] {why}")
    return problems


def scan_cmake(path: Path, root: Path) -> list[str]:
    problems: list[str] = []
    text = path.read_text(encoding="utf-8-sig", errors="replace")
    for lineno, raw in enumerate(text.splitlines(), 1):
        if "PASS_REGULAR_EXPRESSION" in raw and not raw.strip().startswith("#"):
            problems.append(
                f"{rel(path, root)}:{lineno}: [ctest-text-match] "
                "CTest 禁止用 PASS_REGULAR_EXPRESSION 判成败（只看退出码，§18.7.10）"
            )
    return problems


def main(argv: list[str]) -> int:
    root = Path(argv[1]).resolve() if len(argv) > 1 else Path(__file__).resolve().parents[2]
    problems: list[str] = []
    scanned = 0
    for path in sorted(root.rglob("*")):
        if any(part in {"build", "ref", ".git", "out", ".workbuddy"} for part in path.relative_to(root).parts):
            continue
        if path.suffix in SOURCE_SUFFIXES:
            scanned += 1
            problems.extend(scan_text(path, root))
        elif path.suffix in CMAKE_SUFFIXES or path.name == "CMakeLists.txt":
            scanned += 1
            problems.extend(scan_cmake(path, root))

    for p in problems:
        print(p)
    if problems:
        print(f"\n代码卫生门禁失败：{len(problems)} 处违规（扫描 {scanned} 个文件）")
        return 1
    print(f"代码卫生门禁通过：{scanned} 个文件，0 处违规")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
