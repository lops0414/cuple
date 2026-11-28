#!/usr/bin/env python3
"""§17.2/§17.3 模块依赖审计：单向依赖、禁止环、伞模块位置。

零第三方依赖。用法：
    python tools/ci/check_deps.py

设计稿规定的依赖方向（只允许下表中的边，且必须无环）：

    core → syntax → sema → lower → wasm
    core → rt → gc → sched → interp → interop → stdlib
    lower → wasm, abi；interp → wasm, abi

任何一个未登记的 `import cupel.x;` 都会让依赖图退化成完全图，因此在这里 fail。
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

IMPORT = re.compile(r"^\s*(?:export\s+)?import\s+cupel\.([a-z_]+)\s*[;:]")
MODULE = re.compile(r"^\s*(?:export\s+)?module\s+cupel(?::([a-z_]+)|\.([a-z_]+))?")

# 允许的依赖边（domain → 可依赖的 domain 集合，§17.3 依赖图逐条落表）
#
# 例外说明（已在 draft §15.4 差异登记表登记）：
#   * sema → wasm、abi → wasm 只用 `cupel.wasm:types` 的 ValType/FuncType 作为"槽位词汇"，
#     不使用编码器与校验器；wasm 只依赖 core，因此不构成环。
#   * abi / driver 是本项目新增的域（原 §17.2 清单未列），理由见差异登记表。
ALLOWED: dict[str, set[str]] = {
    "core": set(),
    "syntax": {"core"},
    # sema / interop 都只读 `cupel.abi` 里的**形状**（HostSchema 等），不碰运行时；
    # abi 只依赖 core + wasm，因此不构成环（§9 分两半实现的直接原因）。
    "sema": {"core", "syntax", "wasm", "abi"},
    "wasm": {"core"},
    "abi": {"core", "wasm"},
    "lower": {"core", "syntax", "sema", "wasm", "abi"},
    # 单遍直发快速路径（§12.1）：只吃词法 token 流 + 编码器，**不碰** sema/lower/ast——
    # 这条边本身就是"不物化 AST"的编译期证据，任何想让它 import cupel.sema 的改动都会在这里失败。
    "direct": {"core", "syntax", "wasm"},
    "rt": {"core", "wasm"},
    "gc": {"core", "rt"},
    "sched": {"core", "rt", "gc"},
    "interp": {"core", "wasm", "abi", "rt", "gc", "sched"},
    "interop": {"core", "abi", "interp", "rt"},
    "stdlib": {"core", "interop", "rt"},
    # host 是宿主侧门面（cupel::VM）：把 driver / interop / interp 黏在一起，
    # 只被伞模块与宿主程序使用，领域模块不得依赖它。
    "host": {"core", "abi", "driver", "interp", "interop"},
    # driver 不是运行时域：只服务 tools/，因此可以横跨前端与执行器
    "driver": {"core", "syntax", "sema", "wasm", "abi", "lower", "interp", "direct"},
    # wast：.wast 解析层（tools/cupel-wast 与它的单测共用）；只服务于工具，不依赖运行时域。
    # `cupel.wast.malformed` 需要把 binary 载体的字节交给 `wasm::decode` 才能判
    # `assert_malformed`，所以 wast → wasm 是一条真实依赖（不含 interp）。
    "wast": {"core", "wasm"},
    "test": set(),
}

UMBRELLA = "cupel"


def domain_of(path: Path) -> str:
    name = path.name
    if name == "cupel.cppm":
        return UMBRELLA
    parts = name.split(".")
    return parts[1] if len(parts) > 1 else ""


def main(argv: list[str]) -> int:
    root = Path(argv[1]).resolve() if len(argv) > 1 else Path(__file__).resolve().parents[2]
    moddir = root / "modules"
    if not moddir.is_dir():
        print(f"找不到 modules/ 目录：{moddir}")
        return 1

    edges: dict[str, set[str]] = {}
    problems: list[str] = []
    files = sorted(p for p in moddir.iterdir() if p.suffix == ".cppm")

    for path in files:
        domain = domain_of(path)
        if not domain:
            problems.append(f"{path.name}: 文件名不符合 cupel.<domain>[.<part>].cppm 约定")
            continue
        if domain != UMBRELLA and domain not in ALLOWED:
            problems.append(f"{path.name}: 未登记的域 '{domain}'（先在 check_deps.py 的 ALLOWED 里声明）")
            continue
        for lineno, raw in enumerate(path.read_text(encoding="utf-8-sig").splitlines(), 1):
            m = IMPORT.match(raw)
            if not m:
                continue
            dep = m.group(1)
            if dep == domain:
                continue          # 域内分区互相 import，天然允许
            if domain == UMBRELLA:
                if dep not in ALLOWED:
                    problems.append(f"{path.name}:{lineno}: 伞模块转发了未登记的域 '{dep}'")
                continue
            if dep not in ALLOWED[domain]:
                problems.append(
                    f"{path.name}:{lineno}: 非法依赖 {domain} → {dep}"
                    f"（允许：{', '.join(sorted(ALLOWED[domain])) or '无'}）"
                )
                continue
            edges.setdefault(domain, set()).add(dep)

    # 环检测（DFS 三色）
    state: dict[str, int] = {}

    def visit(node: str, stack: list[str]) -> None:
        state[node] = 1
        stack.append(node)
        for nxt in sorted(edges.get(node, ())):
            if state.get(nxt) == 1:
                cycle = " → ".join(stack[stack.index(nxt):] + [nxt])
                problems.append(f"检测到模块依赖环：{cycle}")
            elif state.get(nxt, 0) == 0:
                visit(nxt, stack)
        stack.pop()
        state[node] = 2

    for node in sorted(ALLOWED):
        if state.get(node, 0) == 0:
            visit(node, [])

    for p in problems:
        print(p)
    if problems:
        print(f"\n依赖审计失败：{len(problems)} 处问题（扫描 {len(files)} 个模块单元）")
        return 1
    total_edges = sum(len(v) for v in edges.values())
    print(f"依赖审计通过：{len(files)} 个模块单元，{total_edges} 条合法依赖边，无环")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
