#!/usr/bin/env python3
"""§12.1 直发覆盖率账本（F5 验收的机器判据，按示例逐个清）。

用法（在仓库根目录）：
    python Tests/cli/direct_coverage.py .
    python Tests/cli/direct_coverage.py . --cupel build-s49/tools/cupel.exe

判据（三条，任何一条不满足即红）：
  1. 不在 `EXPECTED_FALLBACK` 里的 examples/*.cc2 必须走 `pipeline=direct`
     （目前只有 01_hello.cc2 满足）；
  2. 走 direct 的示例：`--pipeline=direct` 与 `--pipeline=ast` 的 **stdout 逐字节相同**、
     **退出码相同**（§26.3：快速路径的验收是行为等价，不是字节相同）；
  3. `EXPECTED_FALLBACK` **只许变小**：清单里的文件一旦已经能走 direct，必须从清单里删掉，
     否则本条判红——把"已知豁免"机械化地变成"必须偿还的债"。

为什么单独成脚本而不是挂进 CTest：全量直发还没达成，挂进 CTest 就是一条常红用例；
它的职责是**报告差距**，不是判绿。CTest 里的双路一致性门禁是 `cupel_pipeline_diff`
（只对能走 direct 的示例验 stdout/退出码，永远应当绿）。

零第三方依赖；stdout/stderr 一律按**字节**比较（Windows 控制台代码页会毁掉中文解码）。
"""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

# 还没进直发子集的示例 → 缺的语法族（这张表只许变小；每清掉一个就删一行）。
EXPECTED_FALLBACK: dict[str, str] = {
    "02_raii.cc2": "用户类型（@value/成员/构造析构/this 修饰符）",
    "03_exceptions.cc2": "用户类型 + throw/try/catch + expected",
    "04_value_types.cc2": "全局标量 + 用户类型 + @value 比较 + vector",
    "05_interfaces.cc2": "@interface 动态派发 + unique_ptr + vector",
    "06_containers.cc2": "map/vector/string 成员 + 契约 pre/post + lambda",
    "07_managed_graph.cc2": "图类型 + optional + fs.File + runtime.debug_gc",
    "08_threads.cc2": "shared 全局 + atomic + fiber",
    "09_channels.cc2": "chan<T> + in 参数 + fiber + select",
    "10_interop.cc2": "iterator + 格式化说明符 + std::map/set/vector 成员",
    "11_operators.cc2": "用户类型 + operator 重载 + <=>",
    "12_generics.cc2": "泛型函数/类型（单态化）+ 类型参数表",
    "13_v020_syntax.cc2": "用户类型 + 枚举 + concept + 多值返回 + out 参数",
    "14_concurrency_stress.cc2": "shared 全局 + atomic + 多 fiber 压测",
    "15_interop_advanced.cc2": "宿主导入（cpp.host_demo 注册表）+ 格式化说明符",
    "16_stdlib_extras.cc2": "std::to_string/min/max/abs + string 成员 + map/set",
    "17_v021_features.cc2": "@enum + concept + 多值返回 + out 参数 + static 局部 + try/catch",
}


def run(cupel: Path, args: list[str]) -> tuple[int, bytes, bytes]:
    proc = subprocess.run([str(cupel), *args], capture_output=True, timeout=600)
    return proc.returncode, proc.stdout, proc.stderr


def main() -> int:
    # Windows 上 stdout 默认按 ANSI 代码页编码，中文在管道里会变成乱码；统一成 UTF-8。
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    ap = argparse.ArgumentParser(description="§12.1 直发覆盖率账本")
    ap.add_argument("root", nargs="?", default=".", help="仓库根目录")
    ap.add_argument("--cupel", default="build-s49/tools/cupel.exe", help="cupel 可执行文件")
    args = ap.parse_args()

    root = Path(args.root).resolve()
    cupel = (root / args.cupel).resolve()
    if not cupel.exists():
        print(f"cupel 不存在：{cupel}", file=sys.stderr)
        return 2
    examples = sorted((root / "examples").glob("*.cc2"))
    if not examples:
        print("examples 目录里没有 *.cc2", file=sys.stderr)
        return 2

    failures: list[str] = []
    direct: list[str] = []
    fell_back: list[str] = []

    for script in examples:
        name = script.name
        rc_check, _, err = run(cupel, ["--check", "--dump-pipeline", str(script)])
        is_direct = b"pipeline=direct" in err
        if not is_direct:
            fell_back.append(name)
            if name not in EXPECTED_FALLBACK:
                failures.append(f"{name}: 期望走 direct，实际回退（不在 EXPECTED_FALLBACK 里）")
            continue
        direct.append(name)
        # 判据 3：已经能走 direct 的必须从清单里删掉。
        if name in EXPECTED_FALLBACK:
            failures.append(
                f"{name}: 已经能走 direct，请从 EXPECTED_FALLBACK 删除"
                f"（原记录的缺口：{EXPECTED_FALLBACK[name]}）"
            )
        # 判据 2：双路 stdout + 退出码逐字节一致。
        rc_d, out_d, _ = run(cupel, ["--pipeline=direct", str(script)])
        rc_a, out_a, _ = run(cupel, ["--pipeline=ast", str(script)])
        if rc_d != rc_a:
            failures.append(f"{name}: 退出码不一致（direct={rc_d} ast={rc_a}）")
        elif out_d != out_a:
            failures.append(f"{name}: stdout 不一致（direct {len(out_d)}B vs ast {len(out_a)}B）")
        else:
            print(f"  ok  {name}: direct == ast（rc={rc_d}）")

    print()
    for name in fell_back:
        if name in EXPECTED_FALLBACK:
            print(f"  ..  {name}: 回退（缺口：{EXPECTED_FALLBACK[name]}）")
    remaining = [n for n in fell_back if n in EXPECTED_FALLBACK]
    print(f"\ndirect 覆盖率：{len(direct)}/{len(examples)}；仍在 EXPECTED_FALLBACK：{len(remaining)}")

    # 清单里的文件必须真实存在（防止改名后留下幽灵条目）。
    names = {p.name for p in examples}
    for stale in sorted(set(EXPECTED_FALLBACK) - names):
        failures.append(f"EXPECTED_FALLBACK 里的 {stale} 不存在于 examples/")

    # 账本本身的判据：只要还有"已知回退"，就不是全量直发（F5 未清零）。
    # 这条让脚本可以当门禁用：17/17 全 direct 才会绿。
    if remaining:
        failures.append(f"仍有 {len(remaining)} 个示例回退，F5 未达成（见上方缺口清单）")

    if failures:
        print("\n未通过：", file=sys.stderr)
        for f in failures:
            print(f"  ✗ {f}", file=sys.stderr)
        return 1
    print(f"\n全量直发达成：{len(examples)}/{len(examples)} 走 direct 且双路一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
