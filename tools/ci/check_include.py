#!/usr/bin/env python3
"""§17.5 依赖审计：禁止的标准头 #include、禁止的伞模块 import、禁用设施。

零第三方依赖（只用标准库）。用法：
    python tools/ci/check_include.py [根目录]

规则（每条都对应设计稿条款，命中即失败）：

1. `modules/`、`src/`、`tools/` 内**禁止**任何 `#include <...>`，唯一例外是全局模块片段
   `module;` 中的平台系统头与编译器 sanitizer 头（§17.2 第 6 条 + §17.5 例外表）。
2. `Tests/` 内允许 `#include "..."`（测试夹具头），但仍禁止 `#include <...>` 标准头——
   标准库只能 `import std;`，否则同一 TU 内混用是 IFNDR（§17.5 混用禁令）。
3. 内部代码禁止 `import cupel;`（伞模块），只有宿主侧 `src/`、`tools/` 可以（§17.2 第 5 条）。
4. 禁用 `std::regex`（§17.6 禁用项）。
5. 业务代码禁止裸 `new` / `delete`（§17.6；唯一例外是 `cupel.rt` 堆实现的内部单元）。
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

SOURCE_SUFFIXES = {".cppm", ".cpp", ".hpp", ".cc", ".cxx", ".hxx"}
BUSINESS_DIRS = {"modules", "src", "tools"}          # 业务代码：禁止一切 include
# 宿主侧：允许 import 伞模块。examples/host 是"用户自己的 C++ 程序"，与 src/tools 同待遇——
# 它示范的正是宿主怎么写，禁止伞模块反而示范了错误用法（§9.5）。
HOST_DIRS = {"src", "tools", "examples"}

# 全局模块片段里允许的 C/系统/工具链头（前缀匹配）
PLATFORM_HEADERS = (
    "windows.h",
    "winsock2.h",
    "ws2tcpip.h",
    "netdb.h",
    "poll.h",
    "netinet/",
    "arpa/",
    "unistd.h",
    "sys/",
    "sanitizer/",
    "malloc.h",
    "crtdbg.h",
    "dbghelp.h",   # §18.7.5 就地符号化
    "process.h",   # §18.7.8 子进程自测
    "io.h",
)

# 额外放行：只给测试设施（Tests/support/）用。
# 理由——接管致命路径必须调 CRT/信号层入口（_set_abort_behavior、sigaction、open），
# 这些 C 头里的声明 `import std;` 不提供，而死亡路径又只许用 async-signal-safe 的 write。
# 放行范围限定到这两个模块，业务代码与普通测试照旧禁止。
FACILITY_HEADERS = (
    "signal.h",
    "fcntl.h",
    "stdlib.h",
    "string.h",
)

# 设施本体的位置：测试侧（子进程夹具）与产品侧（致命路径接管）各一处
FACILITY_PATHS = ("Tests/support/", "modules/cupel.core.fatal.cppm")

INCLUDE_ANGLE = re.compile(r'^\s*#\s*include\s*<([^>]+)>')
INCLUDE_QUOTE = re.compile(r'^\s*#\s*include\s*"([^"]+)"')
GLOBAL_FRAGMENT = re.compile(r"^\s*module\s*;")
MODULE_DECL = re.compile(r"^\s*(export\s+)?module\s+[A-Za-z_]")
UMBRELLA_IMPORT = re.compile(r"^\s*(export\s+)?import\s+cupel\s*;")
BARE_NEW = re.compile(r"(?<![\w.>])(?:new|delete)\b(?!\s*(?:\)|,|;|$))")
STRING_LITERAL = re.compile(r'"(?:[^"\\]|\\.)*"' + "|" + r"'(?:[^'\\]|\\.)*'")


class Finding:
    __slots__ = ("path", "line", "rule", "text")

    def __init__(self, path: Path, line: int, rule: str, text: str) -> None:
        self.path, self.line, self.rule, self.text = path, line, rule, text

    def __str__(self) -> str:
        return f"{self.path}:{self.line}: [{self.rule}] {self.text.strip()}"


def domain_of(path: Path) -> str:
    """从文件名推断功能域：cupel.core.types.cppm → core；cupel.cppm → umbrella。"""
    name = path.name
    if not name.startswith("cupel"):
        return ""
    if name == "cupel.cppm":
        return "umbrella"
    parts = name.split(".")
    return parts[1] if len(parts) > 1 else ""


def check_file(path: Path, root: Path) -> list[Finding]:
    findings: list[Finding] = []
    rel = path.relative_to(root)
    top = rel.parts[0]
    is_business = top in BUSINESS_DIRS
    in_fragment = False
    domain = domain_of(path)
    # rt 堆实现内部允许裸 new/delete（§17.6 唯一例外）
    bare_alloc_allowed = domain == "rt"

    for lineno, raw in enumerate(path.read_text(encoding="utf-8-sig", errors="replace").splitlines(), 1):
        if GLOBAL_FRAGMENT.match(raw):
            in_fragment = True
            continue
        if in_fragment and MODULE_DECL.match(raw):
            in_fragment = False

        if m := INCLUDE_ANGLE.match(raw):
            header = m.group(1)
            allowed = in_fragment and header.startswith(PLATFORM_HEADERS)
            if not allowed and in_fragment and rel.as_posix().startswith(FACILITY_PATHS):
                allowed = header.startswith(FACILITY_HEADERS)
            if not allowed:
                findings.append(
                    Finding(path, lineno, "include-std", f"#include <{header}>（标准库请用 import std;）")
                )
            continue
        if m := INCLUDE_QUOTE.match(raw):
            if is_business:
                findings.append(
                    Finding(path, lineno, "include-quote", f'#include "{m.group(1)}"（业务代码禁止 include）')
                )
            continue
        if UMBRELLA_IMPORT.match(raw) and top not in HOST_DIRS:
            findings.append(Finding(path, lineno, "umbrella-import", "import cupel;（内部代码禁止伞模块）"))
            continue
        if "std::regex" in raw:
            findings.append(Finding(path, lineno, "banned-facility", "std::regex 属禁用项（§17.6）"))
            continue
        if not bare_alloc_allowed and top in BUSINESS_DIRS:
            stripped = raw.strip()
            # 注释、字符串字面量与 `operator new/delete`（协程帧钩子，必须路由到 arena）
            # 都不构成"裸分配"。
            code = STRING_LITERAL.sub('""', raw)
            if (
                not stripped.startswith(("//", "*", "/*"))
                and "operator new" not in code
                and "operator delete" not in code
                and BARE_NEW.search(code)
            ):
                findings.append(
                    Finding(path, lineno, "bare-alloc", "裸 new/delete（堆分配必须走 cupel.rt）")
                )
    return findings


def main(argv: list[str]) -> int:
    root = Path(argv[1]).resolve() if len(argv) > 1 else Path(__file__).resolve().parents[2]
    findings: list[Finding] = []
    scanned = 0
    for path in sorted(root.rglob("*")):
        if path.suffix not in SOURCE_SUFFIXES:
            continue
        if any(part in {"build", "ref", ".git", "out"} for part in path.relative_to(root).parts):
            continue
        scanned += 1
        findings.extend(check_file(path, root))

    for f in findings:
        print(f)
    if findings:
        print(f"\n依赖审计失败：{len(findings)} 处违规（扫描 {scanned} 个文件）")
        return 1
    print(f"依赖审计通过：{scanned} 个文件，0 处违规")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
