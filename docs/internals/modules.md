# 模块划分与依赖纪律

> 适用版本：v0.4　｜　读者：要加/拆模块、或要判断"这行代码该放哪"的人　｜　对应设计章节：§17

## 1. 命名与文件布局

```
modules/
  cupel.core.types.cppm       →  export module cupel.core.types;
  cupel.core.fatal.cppm       →  export module cupel.core.fatal;
  cupel.syntax.lex.cppm       →  export module cupel.syntax:lex;        ← 分区
  cupel.syntax.cppm           →  export module cupel.syntax;            ← 域的聚合模块
  cupel.cppm                  →  export module cupel;                   ← 伞模块
```

| 形态 | 文件名 | 谁可以 import |
|---|---|---|
| 域模块 | `cupel.<domain>.cppm` | 下游域（见 §3 表）|
| 域内分区 | `cupel.<domain>.<part>.cppm` → `module cupel.<domain>:<part>;` | **只有同域内**（分区不对外导出）|
| 域聚合 | `cupel.<domain>.cppm`（同名但无第三段）| 下游域直接 import 聚合即可 |
| 伞模块 | `cupel.cppm` | 只允许宿主程序与 `examples/host` |

`cupel.syntax:lex` / `:ast` / `:coro` / `:parser` 是**分区**：它们不导出到伞模块，
外部只能 `import cupel.syntax;`。这条边界让"词法细节"不可能被 sema 顺手依赖。

## 2. 每个域的职责（一句话判据）

| 域 | 只做这件事 | 不该出现 |
|---|---|---|
| `core` | 错误码、诊断、源码位置、字符串驻留、LEB128、fatal | 任何语法/类型知识 |
| `syntax` | 源码 → AST（含语法诊断）| 类型检查、wasm 概念 |
| `sema` | AST → 类型化 AST（含 `FuncInfo`）| 指令编码 |
| `abi` | 导入名字/签名/宿主 schema 的**形状** | 调用实现（在 `interp` / `interop`）|
| `lower` | 类型化 AST → wasm 指令 | 执行逻辑 |
| `wasm` | 节/指令的数据模型、编码、解码、反汇编、校验 | 语言语义 |
| `rt` | 线性内存、对象堆、对象头位布局 | 语言语义、分派 |
| `interp` | 字节 → 执行（帧、栈、异常、GC、通道、宿主调用）| 源码/AST 概念 |
| `interop` | 宿主注册表、标量封送、thunk | 编译期形状判定（在 `sema`+`abi`）|
| `driver` | 把四段串起来 + 诊断打印 | 任何新语义 |
| `host` | 宿主门面 `cupel::VM` | 被其它域依赖 |

## 3. 依赖只走下表（`check_deps.py` 的 `ALLOWED`）

```
core → syntax → sema → lower → wasm
core → rt → interp → interop
lower → abi；interp → abi；sema → abi（只读形状）
host → driver + interop + interp（只被伞模块/宿主用）
```

| 域 | 允许依赖 |
|---|---|
| `core` | — |
| `syntax` | `core` |
| `wasm` | `core` |
| `abi` | `core`, `wasm` |
| `sema` | `core`, `syntax`, `wasm`, `abi` |
| `lower` | `core`, `syntax`, `sema`, `wasm`, `abi` |
| `rt` | `core`, `wasm` |
| `interp` | `core`, `wasm`, `abi`, `rt` |
| `interop` | `core`, `abi`, `interp`, `rt` |
| `driver` | `core`, `syntax`, `sema`, `wasm`, `abi`, `lower`, `interp` |
| `host` | `core`, `abi`, `driver`, `interp`, `interop` |
| `test`（仅测试）| — |

三点解释：

1. **`sema` 依赖 `abi` 但不依赖 `interp`**：编译期只需要知道"宿主符号长什么样"，
   不需要知道"怎么调用"。这是 §9 把互操作拆成"形状 + 实现"两半的直接原因。
2. **`interp` 不依赖 `lower`**：执行器只认字节，不认识 AST。反过来 `lower` 也不依赖 `interp`。
3. **`host` 是叶子**：领域模块不得 `import cupel.host;`，否则依赖图会塌陷。

## 4. 两条硬禁令

### 4.1 分层代码禁止 `#include`

`tools/ci/check_include.py` 扫描 `modules/`、`src/`、`tools/`，发现任何 `#include <…>` 即失败。
唯一例外是 `cupel.core.fatal`——它必须在**全局模块片段**（`module;` 之后）里拿 `windows.h` / `dbghelp.h`，
因为符号化要用系统 SEH 接口。这个例外在文件头有注释说明，且只有这一个。

### 4.2 工具代码不是模块单元

`tools/*.cpp` 是普通翻译单元（没有 `export module`），所以它们**不能**开全局模块片段，
也就不能 `#include` 系统头。需要系统能力时只有两条路：走 `import std;`，或把能力下沉到某个模块里。

> 这条约束曾直接决定 `cupel-docexec --host=` 的实现方式：它不能 `popen` 子进程，
> 只能在进程内绑一份示例注册表（见 `tools/docexec.cpp` 的注释）。
>
> 同一约束也决定了 `cupel-bench` 的 RSS 读取：它不 `#include <windows.h>`，而是在
> `tools/cupel-bench.cpp` 里写最小的 `K32GetProcessMemoryInfo` 外部声明；Linux 侧读
> `/proc/self/statm`。这样 `check_include.py` 与“工具代码不是模块单元”两条规则同时成立。

## 5. 加一个新模块：清单

1. 建 `modules/cupel.<domain>.cppm`（或 `<domain>:<part>` 分区），写 `export module …;`
   和 `import std;` + 所需 `import cupel.*;`。
2. 在 `modules/CMakeLists.txt` 里加库：

   ```cmake
   add_library(cupel_<domain> ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
   target_sources(cupel_<domain> PUBLIC FILE_SET CXX_MODULES FILES
       ${CMAKE_CURRENT_SOURCE_DIR}/cupel.<domain>.cppm)
   target_link_libraries(cupel_<domain> PUBLIC cupel_<deps…>)
   ```
3. 若它是某个域的**分区**，把它加进该域的聚合模块（`export import cupel.syntax:lex;`）。
4. 在 `tools/ci/check_deps.py` 的 `ALLOWED` 里登记新域与其允许的依赖；否则审计直接失败
   （"未登记的域"）。
5. 若它进了伞模块，把 `export import` 加进 `modules/cupel.cppm`——**故意不进**就不加，
   伞模块不是"全部模块的清单"。
6. 新域若被测试用到，把库名加进 `Tests/CMakeLists.txt` 的 `cupel_unit_libs`。

## 6. 门禁怎么判

| 门禁 | 判据 | 失败信息长什么样 |
|---|---|---|
| `check_deps.py` | 只允许 `ALLOWED` 里的边；无环；伞模块只 import 域聚合 | `cupel.x.cppm → cupel.y 未登记的依赖（允许：…）` |
| `check_include.py` | `modules/`、`src/`、`tools/` 里无 `#include <…>`（fatal 例外）| `path:line: 禁止 #include` |
| `check_hygiene.py` | §18.7.9 的禁止清单（含"CTest 不许用 `PASS_REGULAR_EXPRESSION` 判成败"）| 逐条列出 |
| 编译期 | 模块单元文件名与 `export module` 名字必须一致 | 链接期符号缺失 / CMake 报错 |

## 7. 常见问题

| 现象 | 原因 | 修法 |
|---|---|---|
| `无法解析的外部符号 cupel::...` | 忘了 `target_link_libraries` 或忘了把库加进 `cupel_unit_libs` | 补链接 |
| `import cupel.syntax:lex;` 在 sema 里编不过 | 分区不对外导出 | 改 `import cupel.syntax;`，或把需要的类型提升到聚合模块 |
| `check_deps` 报"未登记的依赖" | 新加了一条跨域边 | 先问"这层该不该知道那层"，真要加就改 `ALLOWED` 并说明理由 |
| 想把 `std::string` 传进模块边界却编不过 | 伞模块不转出口 `std` | 调用方自己 `import std;` |
| 工具里想 `#include <cstdio>` | `tools/*.cpp` 没有全局模块片段 | 用 `import std;`，或把能力下沉进模块 |

## 8. 相关文档

- 数据流与关键决定：[architecture.md](architecture.md)
- 测试与门禁：[testing.md](testing.md)
- 字节码层：[../reference/bytecode.md](../reference/bytecode.md)
