# 01 · 安装、构建与第一个程序

> 适用版本：v0.1　｜　对应设计章节：§17（工程组织）、§1.3（执行通路）　｜　前置章节：无

## 1. 本章目标

- 用一条 `cmake --preset` 命令完成配置与构建，并解释各预设的用途。
- 写出、编译并运行第一个 cupel 程序，看见它产出的真实 `.wasm` 字节码。
- 会用 `cupelc` / `cupel` / `cupel-wat` 三个工具，并知道各自属于哪条执行通路。

## 2. 前置知识

- 需要一个支持 `import std;` 的 C++23 工具链：**MSVC 19.40+ / CMake ≥ 3.30 / Ninja**（本项目主推基线）。
- 需要知道 wasm 模块是什么（不知道也能读，第 12 章会补）。

## 3. 可运行示例

```cpp2 run
main: () -> int = {
    std::println("hello, cupel");
    return 0;
}
```

**预期输出**：

```text
hello, cupel
```

三行要点：`main` 是入口（按 cpp2 写法，类型在右）；`std::println` 是内建输出原语（第 08 章前只有它
和 `std::print`、`std::sqrt`）；`return 0` 让进程退出码为 0。

把它存成 `hello.cpp2`，然后：

```bash
# ① 编译成标准 wasm（产物可直接喂给 wasm-tools / wasmtime 校验）
cupelc hello.cpp2 -o hello.wasm

# ② 用内置解释器直接跑（编译 + 加载 + 执行一条龙）
cupel hello.cpp2

# ③ 反汇编看字节码（等价于 wasm2wat，但只覆盖本实现用到的指令）
cupel-wat hello.wasm
```

## 4. 要点讲解

### 4.1 构建：预设即合同

```bash
cmake --preset dev          # 日常开发（Release，无插桩）
cmake --build --preset dev
ctest --preset dev          # 单元 + Golden 快照
```

| 预设 | 用途 | 关键开关 | 能否跑基准 |
|---|---|---|---|
| `dev` | 日常开发 | Release | 否 |
| `release` | 发布 | Release + LTO | 否 |
| `bench` | 基准（§19.2 唯一合法构建）| Release，**禁止任何插桩** | **是** |
| `asan` | 内存安全检查（§21 日常必跑）| `-fsanitize=address` | 否 |
| `asan-strict` | nightly 严格版 | + use-after-scope + 64 MiB quarantine | 否 |
| `tsan` | 并发检查（MSVC 不支持，需 Clang/GCC）| `-fsanitize=thread` | 否 |
| `coverage` | 覆盖率（需 GCC/Clang）| `--coverage` | 否 |
| `ci` | CI | Ninja + 警告即错误 | 否 |

> **基准与检测必须物理分离**：ASan 会把分配器变慢一个数量级，任何 `t_cupel/t_wren` 比值
> 在插桩构建下都没有意义。`bench` 预设刻意不链接任何 sanitizer（§19.2）。

### 4.2 两条执行通路（§1.3）

```
源文件 .cpp2
   │  前端：tokenize → parse（对称协程 + Pratt）
   ▼
   AST ──sema──► 带类型信息的 AST ──lower──► wasm 字节码（校验通过）
                                                │
                        ┌───────────────────────┴──────────────────────┐
                        ▼                                              ▼
              cupel（内置解释器直跑）                        cupelc（落盘 .wasm）
```

- **解释通路**（`cupel`）不需要外部 wasm 运行时，加载期已完成解码 + 类型栈校验，运行期只做 trap 检查。
- **产物通路**（`cupelc`）产出的 `.wasm` 是标准二进制，可交给任何合规运行时。

### 4.3 三个工具的边界

| 工具 | 输入 | 输出 | 典型用途 |
|---|---|---|---|
| `cupelc` | `.cpp2` | `.wasm`（或 `--emit=ast/wat/tokens`）| 编译、看中间产物 |
| `cupel` | `.cpp2` | 进程 stdout + 退出码 | 直接运行 |
| `cupel-wat` | `.wasm` | 反汇编文本 | 排查编码问题 |

```bash
cupelc --emit=wat hello.cpp2 | head -20   # 只看指令，不落盘
cupelc --check hello.cpp2                 # 只做编译期检查（不写文件）
cupelc --emit=ast hello.cpp2              # 看 AST 结构（写语法检查时很顺手）
```

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `错误 C2039: "println" 不是 "std" 的成员` | 工具链不支持 `import std;` | 换 MSVC 19.40+/Clang 18+，不要退回 `#include` |
| `CMake Error: could not find CMAKE_CXX_COMPILER` | 没在开发者命令提示符里，或环境变量未设置 | 用 `vcvars64.bat` 初始化后再 `cmake --preset dev` |
| `E_SYN_0101 expected ';'` | 语句/声明缺少分号 | 补分号；注意 `}` 前最后一条语句也要分号 |
| `E_LOW_0300 v0.1 不支持只声明不定义的函数` | 写了 `f: () -> int;` 却没给函数体 | 补 `= { ... }`；v0.1 没有链接期符号表 |
| `cupel: 编译失败（N 条诊断）` | 前端报错 | 逐条看 `文件:行:列: E_XXX_0000 说明` + 源码行 + 脱字符 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| 入口签名 | `int main(int, char**)` | `main: () -> int`（无参；带参数会报 `E_SEMA_0209`）| 脚本层不需要 argv |
| 标准库 | `#include <iostream>` | `import std;`（模块化，全项目同一写法）| 避免头文件与模块混用 |
| 编译产物 | 本机可执行文件 | **标准 wasm 模块**（可跨运行时）| 1:1 对齐 wasm Core |
| 构建系统 | 各项目自定 | CMake preset 固定矩阵 | 检测/基准物理分离是硬约束 |

## 7. 延伸阅读

- 语言参考：[../reference/grammar.md](../reference/grammar.md)
- 字节码与工具链：[15-bytecode-and-wasm.md](15-bytecode-and-wasm.md)
- 测试体系：[../internals/testing.md](../internals/testing.md)
- 相关设计章节：§1.3、§17.4、§18.4、§19.2
