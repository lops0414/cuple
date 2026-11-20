# Cupel 设计初稿

> 一门语法完全复刻 cppfront（Herb Sutter 的 Cpp2）语法、字节码 1:1 对齐 WebAssembly 规范、
> 运行时具备 Go 风格亚毫秒级 STW 并发 GC 的脚本语言。
>
> **命名**：`Cupel` /ˈkjuːpəl/ —— 试金灰皿（灰吹法用的骨灰小皿）：把熔融的贵金属与贱金属分离、提纯。
> 取意「从 C++ 里提纯出轻量脚本形态」；也暗合本项目的验收纪律——去芜存菁，不留"差不多"。
>
> **标识符约定**（全文与后续代码一律遵守）：仓库名 / CMake project / 模块前缀 = `cupel`
> （如 `export module cupel.syntax:parser;`）；CLI = `cupel`（运行器）、`cupelc`（编译器）、
> `cupel-wat`（反汇编）、`cupel-golden`（快照工具）；宏与自定义节前缀 = `CUPEL_` / `cupel.gcmap`；
> 源码扩展名 = `.cp2`（声明 cppfront 语法血统）；字节码 = `.wasm`（1:1 承诺）。
> 名字与扩展名刻意解耦，将来改名不动任何文件后缀。
>
> 实现语言：现代 C++23 · 单机解释/执行 · 本文档为设计草案 **v0.11**（2026-11-18）
>
> 修订记录：v0.1 初稿 → v0.2 增补 ①手写 tokenizer/parser 强约束（§2.4）；②`ref/` 施工参照基线（§15）；
> ③宿主互操作 Facade（§9）→ v0.3 增补 ④工程组织：Git + CMake + C++20 模块逐功能分区 + `import std;`（§17）；
> ⑤测试体系：每个语言特性必备 `Tests/Unit/` 用例与特性映射门禁（§18）→ v0.4 把并发升级为基底章节：
> ⑥双层模型（`go` + `thread::spawn` 真线程）+ 完整同步原语 + futex + wasm threads 原子指令映射 + 多线程 GC（§6）
> → v0.5 增补 ⑦性能硬指标：解释执行看齐 Wren（§19）；⑧文档体系：使用指南按章落入 `docs/`（§20）
> → v0.6 增补 ⑨前端实现形态强制为**对称协程 + Pratt**（§2.4.6）：极深嵌套不爆栈、原型缺陷修正清单
> → v0.7 **定名 Cupel**（原暂定名 cpps 全文替换）：补充命名释义与标识符约定，源码扩展名统一为 `.cp2`
> → v0.8 增补 ⑩**内存正确性硬约束**（§21）：ASan/LSan 零报告零泄漏、自研堆 poison 协议、
> quarantine、协程帧自证、线性内存三层防御、GC 与 poison 时序、检测有效性反证用例、抑制白名单必须为空
> → v0.9 增补 ⑪**销毁模型定为 cppfront 原样的零开销 RAII**（§22）：RAII 是唯一销毁机制、
> `@managed` 为 GC 的显式 opt-in、托管对象不得持有资源类型；
> ⑫**异常模型**（§23）：`throw(x)`/`catch(e: T)`/`catch(_)`/`rethrow()`、wasm `try_table` 零成本落地、
> 异常/`expected`/trap/panic 四通道分工；⑬**REPL 与 CLI**（§24）：`cupel x.cp2` 直跑、无参数进交互、
> 会话模块 + 保留线性内存 + REPL frame；⑭**示例语料库 `examples/`**（§25）作为可执行规范
> → **v0.10 勘误与优化器**：⑮`defer` 是臆造，cppfront 没有它（证据见 §22.7），已删除；
> `@resource` 同样虚构，已改为"写移动构造不写拷贝"；新增 §2.5 **语法增补登记表**（6 项扩展全部登记，
> 未登记即 bug）；⑯新增 §26 **优化器**：优化做在非结构化 SSA MIR 上而非栈式字节码上，
> `-O2` 为默认档、无用变量与永不执行语句必须被看穿、九条合法性规则 + 差分测试 + 反证用例
> → **v0.11 测试可自动化**：⑰新增 §18.7 **致命断言设施**——测试里任何致命路径（`CUPEL_CHECK` 失败、
> `assert`/`_STL_VERIFY`、purecall、`std::terminate`、访问冲突）一律「写现场 → 立即退出 → 码 3/4」，
> **杜绝 MSVC Debug CRT 模态框把进程挂死**；退出码即判据，`fatal_trap.txt` 就地符号化到 `文件:行`；
> 连带修订 §10（第五条通道）、§18.1/18.4/18.5（`Tests/support/` 与 harness 自测、门禁三行）、
> §21.9（ASan 退出码对齐）、§16 风险 20、§13 v0.0 骨架验收

---

## 0. 设计目标一句话

**"用 cpp2 的语法（含零开销 RAII 与原生异常）写字节码级的 wasm 程序，由带 Go 式 GC 的 C++23 VM 执行——
但 GC 只在你显式要求时才出现。"**

三条不可退让的底线：**RAII 是唯一销毁机制**（§22）、**异常是 cppfront 原本那套**（§23）、
**交互与批处理共用一条执行路径**（§24）。

| 维度 | 决策 |
|---|---|
| 语法 | 完全复刻 cppfront/Cpp2：类型右置、表达式导向、`:=`、`is/as`、unsafe 块；**扩展项全部登记在 §2.5**（含"cppfront 没有 defer"的核查结论，未登记即 bug）|
| 字节码 | 完全 1:1 复刻 WASM Core 1.0/2.0 规范（二进制格式 + 校验规则 + 执行语义）|
| GC | Go 风格三色并发标记-清除 + 混合写屏障，STW 目标 < 1ms |
| 对象模型 | 所有标量/聚合对象布局与 C++ 基本类型完全一致，通过 `std::start_lifetime_as` 在 `std::byte` 存储上隐式开启生存期 |
| 实现语言 | C++23（start_lifetime_as / std::byte / span / expected / mdspan / coroutines 等）|
| 并发（基底） | **双层模型**：`go` 绿色协程 + `thread::spawn` 真并行（独占 OS 线程）；完整同步原语（mutex/rwlock/condvar/semaphore/barrier/latch/once/atomic/thread_local/chan）、C++ 内存模型语义、futex 实现、GC 多线程 STW < 1ms（§6）|
| 前端解析 | **全部手写 tokenizer + parser，禁止任何外部解析器/扫描器依赖**（见 §2.4）|
| 宿主互操作 | 声明式 Facade 注册（类型/函数/枚举/运算符/属性），三级映射（inline 零封送 / handle / gc::root），双向调用（§9）|
| 施工参照 | 语法以 `ref/cppfront` 为准，字节码以 `ref/wasm-spec` 为准，逐文件对照清单见 §15 |
| 工程组织 | Git 管理 + CMake（≥3.30）构建；**C++20 模块逐功能分区**，标准库一律 `import std;`（§17）|
| 测试 | **每个语言特性必须有配套测试集**，统一置于 `Tests/Unit/`，特性↔用例映射表强制校验；**断言失败即致命退出（码 3/4）、零弹窗、现场自带符号化调用栈**（§18、§18.7）|
| 性能 | **解释执行必须看齐 Wren**（同机同基准 ≤ 1.00×，JIT 后 ≤ 0.75×）；未达标即视为项目失败（§19）|
| 文档 | 使用指南按章拆分为 `docs/` 下的独立 Markdown，示例代码可执行、与实现同版本（§20）|
| 内存正确性 | **ASan / LSan 下 0 报告、0 泄漏（0 UAF）**；自研堆须实现 poison 协议让 ASan 看得见内部边界；**不接受任何抑制白名单**（§21）|
| 销毁模型 | **cppfront 原样的零开销 RAII：RAII 是唯一销毁机制**；值/资源类型确定销毁、无对象头无屏障；GC 仅服务显式标注的 `@managed` 图结构（§22）|
| 异常 | **保留 cppfront 的原生异常**：`throw(x)` / `catch(e: T)` / `catch(_)` / `rethrow()`；不抛时零开销（wasm `try_table`）；异常与 `expected` 分层使用（§23）|
| REPL / CLI | `cupel x.cp2` 直接运行；`cupel` 无参数进交互 REPL；**REPL 与编译器共用唯一执行路径**，中断走正常展开（§24）|
| 示例 | `examples/` 是**可执行规范**：每个语言特性有对应 `.cp2`，输出即断言，与 `feature_map` / `docs/guide` 三向绑定（§25）|
| 优化 | **被执行的那份字节码必须是优化过的**：`-O2` 为 `cupel run`/`cupelc` 默认，REPL `-O1`；优化做在非结构化 SSA MIR 上（不是栈式字节码上）；无用变量/永不执行语句必须被看穿，并有反证用例（§26）|

---

## 1. 总体架构

### 1.1 分层架构图

```
┌─────────────────────────────────────────────────────────────────────┐
│                        cupel 源码 (.cp2)                     │
└──────────────────────────────┬──────────────────────────────────────┘
                               ▼
┌─────────────────────────────────────────────────────────────────────┐
│ ① 前端 (前端编译器 host 端，纯 C++23)                                │
│   Lexer ──► Parser (cppfront 语法 1:1 文法) ──► AST                  │
│      │                                                              │
│      └──► Semantic: 类型检查 / 生命周期 / move 分析 / unsafe 隔离    │
│              │                                                      │
│              ▼                                                      │
│ ② Lowering：AST ──► HIR ──► MIR（SSA+CFG，非结构化）              │
│       │ 优化器 §26：SCCP / 死分支 / DCE / 无用变量 / 复制传播       │
│       ▼ 结构化重建（CFG → block/loop/if）                          │
│         ──► wasm 栈式发射 ──► 字节码发射器                         │
│ ③ 模块产物：标准 .wasm 二进制（可用 wat2wasm/wasm-tools 直接反汇编） │
└──────────────────────────────┬──────────────────────────────────────┘
                               ▼
┌─────────────────────────────────────────────────────────────────────┐
│ ④ 执行运行时 (cupel VM，纯 C++23)                                     │
│                                                                     │
│  ┌─────────────┐  ┌──────────────────┐  ┌────────────────────────┐  │
│  │ wasm 校验器 │─►│ 解释器 (stack    │─►│ 可选 Baseline JIT      │  │
│  │ (类型/栈)   │  │ machine)         │  │ (模板拼装, v0.3+)      │  │
│  └─────────────┘  └────────┬─────────┘  └────────────────────────┘  │
│                            │                                        │
│  ┌─────────────────────────▼──────────────────────────────────────┐ │
│  │ ⑤ 执行引擎设施                                                  │ │
│  │  ┌────────────┐ ┌───────────────┐ ┌──────────────────────────┐ │ │
│  │  │ 线性内存   │ │ 对象堆 (std:: │ │ GC：三色并发标记清除     │ │ │
│  │  │ (wasm mem) │ │ byte 粒 +     │ │ 混合写屏障 + GC assist   │ │ │
│  │  │            │ │ start_        │ │ STW < 1ms                │ │ │
│  │  │            │ │ lifetime_as)  │ │                          │ │ │
│  │  └────────────┘ └───────────────┘ └──────────────────────────┘ │ │
│  │  ┌────────────────────┐ ┌───────────────────────────────────┐ │ │
│  │  │ 调度器 G-M-P +     │ │ 线程/同步原语：futex(memory.atomic │ │ │
│  │  │ dedicated T(真线程)│ │ .wait/notify) / mutex / condvar /  │ │ │
│  │  │ work stealing      │ │ atomic<T> / thread_local（§6）     │ │ │
│  │  └────────────────────┘ └───────────────────────────────────┘ │ │
│  └────────────────────────────────────────────────────────────────┘ │
│                                                                     │
│  ┌────────────────────────────────────────────────────────────────┐ │
│  │ ⑥ 宿主互操作 Facade（§9）：HostModule 注册表 / extern "C" thunk │ │
│  │     / handle 表(带 generation) / gc::root / 异常屏障            │ │
│  └───────────────────────────────┬────────────────────────────────┘ │
└──────────────────────────────────┼──────────────────────────────────┘
                                   ▼
                    ┌──────────────────────────────┐
                    │ 宿主 C++ 程序（嵌入方）       │
                    │ 注册类型/函数 → 调用脚本函数  │
                    └──────────────────────────────┘
```

### 1.2 进程级模块划分（C++23 工程结构）

```
cupel/                                  # Git 仓库根，CMake 工程根
├── CMakeLists.txt                     # 顶层：C++23 + CXX_MODULE_STD + 子目录
├── CMakePresets.json                  # dev / release / asan / tsan / coverage 预设
├── .clang-format  .gitattributes  .gitignore
├── .github/workflows/ci.yml           # 构建 + 单测 + 一致性测试 + 依赖审计
├── modules/                           # ★ 全部实现以 C++20 模块单元组织（§17）
│   ├── cupel.core.cppm                 # export module cupel.core;   (byte/span/expected/leb128)
│   ├── cupel.core.leb128.cppm          # export module cupel.core:leb128;
│   ├── cupel.syntax.cppm               # export module cupel.syntax;  (aggregate re-export)
│   ├── cupel.syntax.lex.cppm           # export module cupel.syntax:lex;      （手写 tokenizer）
│   ├── cupel.syntax.parser.cppm        # export module cupel.syntax:parser;   （手写递归下降+Pratt，协程形态）
│   ├── cupel.syntax.coro.cppm          # export module cupel.syntax:coro;     （Arena/Task/Generator，不对外导出）
│   ├── cupel.syntax.ast.cppm           # export module cupel.syntax:ast;
│   ├── cupel.sema.cppm                 # export module cupel.sema;
│   ├── cupel.wasm.cppm                 # export module cupel.wasm;
│   ├── cupel.wasm.binary.cppm          # export module cupel.wasm:binary;     （LEB128/section 编码）
│   ├── cupel.wasm.validate.cppm        # export module cupel.wasm:validate;
│   ├── cupel.lower.cppm                # export module cupel.lower;
│   ├── cupel.rt.cppm                   # export module cupel.rt;
│   ├── cupel.rt.heap.cppm              # export module cupel.rt:heap;         （std::byte Slab）
│   ├── cupel.gc.cppm                   # export module cupel.gc;
│   ├── cupel.sched.cppm                # export module cupel.sched;
│   ├── cupel.interp.cppm               # export module cupel.interp;
│   ├── cupel.interop.cppm              # export module cupel.interop;         （§9 Facade）
│   ├── cupel.opt.cppm                  # export module cupel.opt;          （§26 优化器，分区见 §26.8）
│   ├── cupel.stdlib.cppm               # export module cupel.stdlib;
│   ├── cupel.cli.cppm                  # export module cupel.cli;          （参数解析/退出码/诊断渲染）
│   ├── cupel.cli.repl.cppm             # export module cupel.cli:repl;     （会话模块 + REPL frame，§24）
│   ├── cupel.cli.lined.cppm            # export module cupel.cli:lined;    （自研行编辑，零依赖，§24.4）
│   └── cupel.cppm                      # export module cupel;  伞模块（宿主侧 import cupel; 即可）
├── src/                               # 少量无法模块化的实现（C 头适配、main）
├── tools/                             # cupelc / cupel / cupel-wat / cupel-golden（各自 CMake target）
├── Tests/                             # ★ 测试统一目录（§18）
│   ├── Unit/                          # 每个语法特性必备，结构镜像 modules/
│   ├── Conformance/                   # 官方 .wast 一致性测试
│   ├── Golden/                        # 源码→token/AST/字节码 快照
│   └── Integration/                   # 端到端（含宿主嵌入场景）
├── ref/                               # 参照仓库（git submodule，§17.1）
├── examples/                          # ★ 可执行规范：每个特性一个 .cp2（§25）
│   ├── README.md                      # 索引 + 门禁 + stdlib 表面契约
│   ├── 01_hello.cp2 … 10_interop.cp2  # 编号 = 阅读顺序 = 学习顺序（01–06 零 GC）
│   ├── data/words.txt                 # 06 的输入样本
│   └── host/host_demo.cpp             # 10 的宿主侧（CUPEL_HOST_MODULE 示例）
└── docs/                              # 使用指南（§20）、参考手册、内部设计
```

### 1.3 四条执行通路

1. **AOT 编译通路**：`cupelc foo.cp2 -o foo.wasm` → 产出**标准 WASM 模块**。
   该文件在字节层面 100% 符合 WASM 规范——任何符合规范的校验器（wabt、wasm-tools、浏览器）都应接受它。
2. **解释通路**：`cupel foo.cp2` = 编译 + 立即加载进内置 VM 执行（脚本语言的常规形态）。
3. **嵌入通路**：宿主 C++ 程序链接 `libcupel`，先注册符号（§9 的 `CUPEL_HOST_MODULE`）再执行脚本，
   并可反向调用脚本函数——这是把 cupel 当"可编程插件层"用的形态。
4. **交互通路（REPL）**：`cupel` 无参数进交互模式，**复用第 2 条的全部流水线**，
   差别只在 lowering 的顶层绑定模式（落内存槽，§24.3）。REPL 不执行第二套语义。

---

## 2. 语言语法层（复刻 cppfront/Cpp2）

### 2.1 核心语法规则（与 cppfront 1:1）

```cpp2
// 源文件级
module;
import std;

// ==== 普通函数（Cpp2 语法）====
f: (x: int) -> int = { return x * 2; }

// 表达式简写函数体
g: (x: int) -> x * x;

// 带参数修饰符（cppfront 语义：in/inout/move/out/forward）
add_one: (inout x: int) = { x += 1; }

// ==== 声明与初始化：类型右置 ====
x: int    = 42;      // 显式类型
y := 42;             // 类型推导（推断为 int）
z: = 42;             // 显式要求推导，同样推断 int
p: *int = &x;        // unsafe 指针（只能在 unsafe 块中使用解引用）
r := &x;             // 指针推导

// ==== 类 ====
class Point {
    protected x: int = 0;
    protected y: int = 0;
public
    this: (x_: int, y_: int) = { x = x_; y = y_; }   // 构造函数 = operator=(out this, ...)
    dist: (this, o: Point) -> f64 = {
        return std::sqrt( (x-o.x)^2.0 + (y-o.y)^2.0 );
    }
    operator= : (inout this, that: Point) = { ... }  // 赋值
    operator= : (move this) = { ... }                // ★ 析构（cpp2 唯一写法，见 §22）
}

// ==== 销毁与异常（cppfront 原样，§22 / §23）====
// 析构不是 "~T()"，而是 operator= 的 move-this 形式；RAII 是唯一销毁机制
Resource: @value type = {
    h: i32 = -1;
    operator=: (out this, p: std::string) = { h = open(p); if h < 0 { throw(IOError{p}); } }
    operator=: (move this) = { if h >= 0 { close(h); h = -1; } }
}

try { risky(); }
catch(e: IOError) { std::println("io: (e.what)$"); }
catch(_)          { std::println("unknown"); }

// ==== 表达式导向：一切皆是表达式 ====
v := if cond { 1 } else { 2 };
w := x*2;                 // := 语句本身是表达式，返回右值

// ==== is / as ====
if p is *int { ... }
n := s as int;            // 显式转换，失败即异常

// ==== unsafe 块（raw 指针能力被完全隔离）====
unsafe {
    q := new int;         // 堆分配 → **托管对象**（GC 管理，§22.2）；离开 unsafe 即无此能力
    *q = 10;
    raw := std::addressof(x);
}

// ==== 并发（go / channel，§6）====
go worker(i);                       // 启动绿色协程
ch := chan<int>(8);                 // 带缓冲 channel
ch <- 1;                            // 发送
v <- ch;                            // 接收（表达式形式）
```

> **关于 `defer`**：cppfront **没有** `defer`（`source/lex.h:1142-1161` 关键字表无此项，
> `source/` 全文零命中，`docs/` 唯一命中是 `safety.md:86` 的 "null deference"）。
> cupel 曾把它写成"RAII 语法糖"，那是臆造，已删除；作用域清理只由析构函数承担（§22.7）。

### 2.2 文法要点（EBNF 摘录，语义完全跟随 cppfront）

```ebnf
declaration    ::= identifier ":" [ param-modifier ]? type [ "=" expr ] ";"
                 | identifier ":" function-type [ "=" function-body ] ";"
function-type  ::= "(" [ parameter ("," parameter)* ]? ")" [ "->" type ]?
parameter      ::= param-modifier? identifier ":" type
param-modifier ::= "in" | "inout" | "move" | "out" | "forward" | "copy"
type           ::= builtin-type | identifier | "*" type | "[" type "]" 
                 | "(" parameter ("," parameter)* ")" "->" type   // 函数类型
builtin-type   ::= "int8".."int64" | "uint8".."uint64" | "float32" | "float64"
                 | "bool" | "char8" | "char16" | "string" | "void" | "type"
```

**语义规则（逐条对应 cppfront）：**

- 默认参数传递是 `in`（按值/按 const& 由编译器选择），`inout`/`move`/`out` 必须显式。
- `:=` 初始化语句是表达式，其值为右侧值。
- 每个函数的最后一个语句必须是表达式或 `return`；函数调用本身是表达式。
- `unsafe` 之外禁止：解引用 `*`、`std::addressof`、指针算术、`union`、裸 `new/delete`。
- 类型系统为结构化 + 名义混合：内建标量为结构化等价，class 为名义等价。

### 2.3 内建类型 → C++ 类型 → wasm 类型 三方对齐表（核心设计）

| cupel 类型 | C++23 类型 | 内存布局 | wasm 类型 |
|---|---|---|---|
| `int8`  | `std::int8_t`  | 1B | `i8`（经 i32 截断存储）|
| `int16` | `std::int16_t` | 2B | i32 截断 |
| `int32` | `std::int32_t` | 4B | `i32` |
| `int64` | `std::int64_t` | 8B | `i64` |
| `uint8..uint64` | `std::uintN_t` | 同上 | 同上（无符号指令）|
| `float32` | `float` | 4B IEEE754 | `f32` |
| `float64` | `double` | 8B IEEE754 | `f64` |
| `bool` | `bool` | 1B | i32（0/1）|
| `char8/char16` | `char` / `char16_t` | 1B/2B | i32 |
| `*T` | `T*`（受 GC 管辖的受控指针）| 4B 或 8B（见 §4.3）| i32（wasm32 内存模型）|
| `string` | 自定义 SLAB 引用（堆内只读 span）| 4B 句柄 | i32 |
| `class C` | 与 C++ `struct` 相同布局的聚合 | sizeof(C) | （以 i32/i64/f32/f64 打包的多值返回 + 内存对象）|
| `chan<T>` | 运行时句柄 | 4B | i32 |
| `type` | 编译期概念，无运行时表示 | — | — |

**关键不变式**：`std::start_lifetime_as<T>(ptr)` 要求 `ptr` 指向 `sizeof(T)` 对齐的正确存储；
cupel 保证堆对象分配器按 `alignof(T)` 分配，且**所有标量/聚合的内存表示与宿主 C++ 逐位一致**。
这使得 VM 内部所有热点操作可以直接 reinterpret 为 C++ 对象运算，零封送（zero marshalling）。

### 2.4 前端实现强约束：全手写 tokenizer 与 parser（零外部解析依赖）

> **本约束为不可协商的硬性规范**：cupel 的词法分析与语法分析**必须 100% 手写**，
> 禁止引入任何外部解析器、扫描器生成器或语法工具依赖。违反即视为架构回归。

#### 2.4.1 禁止清单（build 系统与第三方依赖层面的硬性红线）

| 禁止引入 | 典型例子 |
|---|---|
| 词法生成器 | flex / lex / re2c / Ragel |
| 解析器生成器 | bison / yacc / ANTLR / Lemon / PEGTL / boost.spirit |
| 解析组合子库 | parsec 类 C++ 移植、cpp-peglib 等 |
| 正则库用于词法 | `std::regex`、RE2、CTRE 用于 token 切分（std 库自带可用的另计，见 2.4.4）|
| 托管/生成的 AST 定义 | protobuf/capnp 生成的 AST schema |

允许的外部依赖仅限：C++23 标准库本身，以及项目内自研的 `cupel::core` 头文件
（Byte/Span/Expected/Leb128 等，全部手写、无第三方传递依赖）。

#### 2.4.2 tokenizer（手写扫描器）设计

```cpp
// 单遍、零回溯、O(n) 的手写扫描器：switch 直译 DFA，不用正则
class Tokenizer {
    std::span<const char> src;      // 源码零拷贝视图
    std::size_t pos = 0, line = 1, col = 1;
public:
    [[nodiscard]] auto next() -> std::expected<Token, SyntaxError>;
private:
    auto skip_trivia() -> void;                 // 空白/注释（cpp2 允许 //、/* */、/** */）
    auto scan_identifier_or_keyword() -> Token; // 最长匹配 + 完美哈希关键字表
    auto scan_number() -> Token;                // 手写状态机：int/float/hex/bin/0o/'_分隔'
    auto scan_string() -> Token;                // "" / u8"" / r""（raw）/ 转义表手写
    auto scan_punctuator() -> Token;            // 最长 munch（如 ":=" 先于 ':'，"->" 先于 '-'）
};
```

实现要点：

1. **最长 munch（maximal munch）**：标点符号表按长度降序手工排序匹配，`:=`、`->`、`<=>`、`&&` 优先于单字符。
2. **关键字表**：编译期 `constexpr` 完美哈希（手写 FNV-1a + 静态表），识别 `if/else/is/as/inout/unsafe/...`。
3. **零堆分配热路径**：Token 只持 `span<const char>` + kind + 位置，字符串 intern 延迟到 AST 构建期。
4. **位置追踪**：line/col 由扫描器维护，`SyntaxError` 携带精确位置（供 IDE/诊断）。
5. **错误恢复**：扫描器遇到非法字符不中断——产出 `ErrorToken` 并跳过，由 parser 统一报告。

#### 2.4.3 parser（手写递归下降 + Pratt）设计

cpp2 文法经 cppfront 验证是 **LL 可处理为主 + 表达式优先级**的结构，因此：

- **主体：递归下降（recursive descent）**——每个非终结符一个手写函数，与 §2.2 EBNF 一一对应，
  文法即代码，注释里直接回链 EBNF 产生式编号。
  **实现形态强制为对称协程**（每个产生式 = 一个 `Task<T>` 协程，`co_await` 走 symmetric transfer），
  以支撑极深嵌套而不爆原生栈，详见 §2.4.6。
- **表达式：Pratt 解析（operator-precedence climbing）**——cpp2 表达式优先级表
  完全对齐 cppfront（`|| < && < == < .. 关系 < .. 移位 < +- < */% < ^` 等），
  以 `(lbp, rbp)` 结合性表驱动，一处定义、全语言生效。**运算符表达式只有 Pratt 一条路径**，
  禁止再出现 `parse_term / parse_factor` 式的分层手写（§2.4.6-D）。
- **消歧决策**：
  - `x : int = ...` vs `x : (args) -> ...`：在 `:` 后用**单 token 前瞻**区分类型/函数签名；
  - lambda 与括号表达式、`is/as` 尾缀、成员访问链均走 Pratt 尾缀循环。
- **错误恢复（panic-mode + 同步集）**：每个语句级函数声明同步集（`;`、`}`、`::`、声明关键字），
  报错后跳到同步点继续解析——一次编译输出多个独立错误，不级联刷屏。
- **AST 构建零冗余**：手写 arena 分配 AST 节点（`std::vector` 索引而非指针），编译器内部遍历零 new。

#### 2.4.4 为什么强约束手写（决策记录）

1. **语法 1:1 复刻 cppfront**：cppfront 本身就是手写递归下降 parser；生成器方案（bison/ANTLR）
   在 cpp2 的"声明与表达式无保留字分隔、类型右置"语法上会产生工具方言偏差，手写才能逐条对齐。
2. **错误信息质量**：脚本语言的用户体验核心是诊断信息；手写 parser 可在任意产生式内注入
   上下文感知的修复建议（"你是否想写 `inout`？"），生成器只能给 LALR 冲突式报错。
3. **零依赖即零供应链风险**：编译器/运行时是本项目全部信任基座，依赖面越窄越好。
4. **性能可控**：单遍扫描 + 零回溯递归下降是解释型语言启动延迟（time-to-first-byte）的最优路径，
   直接服务"脚本语言"定位。
5. **可维护性**：文法即函数，改一处语法只动一个函数；生成器方案需改 .y/.g 文件再重新生成。

#### 2.4.5 验收标准（前端）

- **`Tests/Unit/syntax/` 为唯一落点**（§18）：每个语法产生式至少 1 条正向 + 1 条负向（断言错误码与位置）
  + 1 条快照用例；`Tests/Unit/feature_map.tsv` 登记 `SYN-*` 特性编号，缺一即 CI fail。
- 与 cppfront 交叉验证：对同一 cpp2 源文件，cupel 的 AST 结构（脱糖后语义等价层面）与 cppfront 输出一致。
- 依赖审计：CI 中以 `#include` 白名单 + 构建脚本检查强制执行 2.4.1 禁止清单（发现即 fail）。

#### 2.4.6 对称协程式前端（强制实现形态：tokenizer + parser + Pratt）

> **设计参照**：已有原型 `CoroExpr`（本机 `D:/Repo/CoroExpr/CoroExpr.cpp`，**不纳入本仓库、不放进 `ref/`**，
> 仅作设计思想参照）验证了关键结论——「每个文法产生式写成一个协程 + `co_await` 对称转移
> （symmetric transfer）」可以让 800 万层嵌套括号解析既**不爆原生栈**也**不做逐帧堆分配**。
> cupel 采用同一形态，并**修补原型中的 5 个工程缺陷**（见 F 节）。

##### A. 为什么必须这样做（不是炫技）

递归下降的嵌套深度直接等于 C++ 原生栈深度（每层约 200–400 B，主线程栈 8 MB）——
**几万层就爆栈**。而脚本源码的深嵌套是现实存在的：代码生成器产出、长链式调用
`a.b().c().d()...`、深嵌套括号/初始化列表、宏展开后的表达式（cppfront 本身有元函数/反射，
生成代码是常态）。

对称转移把「调用链」从原生栈搬到**协程帧链**上：`await_suspend` 直接返回被调协程的 handle，
CPU 栈指针不后退也不增长；`final_suspend` 再返回调用者 handle，全程无原生栈增长。
深度上限于是从"栈大小"变成"内存预算"——这才是"最大化支持非常深的语法嵌套"的正确做法。

##### B. 三件基础设施（`cupel.syntax:coro` 分区，约 400 行，对外不导出）

1. **`Arena`（分段 arena，替代原型的 `thread_local SegmentedStack`）**
   - 256 KiB 自适应 chunk（原型 16 MiB 过粗，一次解析就浪费十几 MB），16 B 对齐，bump 分配；
   - LIFO 归还走快路径（指针回退 O(1)）；
   - **非 LIFO 归还**记入 chunk 的 graveyard，chunk 弹栈时统一释放——原型此路径**静默泄漏**，必须修；
   - `ParseContext` 结束时整 arena `reset()`（一次性归还全部 chunk），因此正常路径零碎片、零泄漏；
   - **每 `ParseContext` 独占**（不是 thread_local 全局）：可并行解析多个文件、可嵌套、可单测。
2. **`Task<T>`（下行 + 上行对称转移）**
   ```cpp
   struct Task {
     struct promise_type {
       T value; std::exception_ptr err; std::coroutine_handle<> cont;
       std::suspend_always initial_suspend() noexcept;      // 惰性启动
       struct Final {                                        // 上行：把控制权交回调用者
         std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
           return h.promise().cont ? h.promise().cont : std::noop_coroutine();
         }
       };
       Final final_suspend() noexcept;
       static void* operator new(std::size_t n) { return arena().allocate(n); }  // 帧走 arena
     };
     std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
       coro.promise().cont = caller;
       return coro;                       // ★ 下行：直接跳到被调协程，不压原生栈
     }
   };
   ```
3. **`Generator<Token>`（词法流）**：`yield_value` 挂起返回 token，`operator new/delete` 同样走 arena。

##### C. 词法：双模式共用同一个内核

| 模式 | 场景 | 行为 |
|---|---|---|
| **批量**（默认）| 文件编译 | 一次 `scan_all()` 填 `std::vector<Token>`；无 per-token 挂起，吞吐最高 |
| **流式** | REPL、超大文件、提前报错 | `Generator<Token>` 懒产出，边输入边解析 |

两者都调用同一个 `scan_one(pos) -> Token`（手写状态机，§2.4.2），**单一实现、单一测试**。
Token 结构压到 16 B（`kind:u8 + flags:u8 + len:u16 + off:u32 + line:u32`），
Parser 持有全部 token 的数组 + 游标，因此**回退（rewind）是 O(1)**：
消歧需要 1–3 token 的前瞻/回退时直接改游标，无需重新扫描。

##### D. 表达式：Pratt 是唯一路径（强制）

```cpp
// 绑定力表：一处定义，全语言生效；数值逐项抄 ref/cppfront/source/parse.h 的 expression(precedence)
consteval auto bp(Tok k) -> struct { int l, r; };

Task<Node*> Parser::parse_expression(int min_bp) {
  Node* lhs = co_await parse_prefix();                 // 前缀：字面量/标识符/括号/一元/if 表达式/lambda
  for (;;) {
    auto [l, r] = bp(peek().kind);
    if (l <= min_bp) break;                            // 不在当前上下文结合
    Token op = take();
    Node* rhs = co_await parse_expression(r - 1);      // ★ 递归 = 对称转移，不吃原生栈
    lhs = make_binary(op, lhs, rhs);
  }
  co_return lhs;
}
```

- **结合性**：左结合 `rbp = lbp + 1`；右结合（`=`、`:=`、`^` 幂）`rbp = lbp`；`?:` 单独处理中段。
- **尾缀统一走同一个循环**：`f(x)` 调用、`a[i]` 索引、`a.b` 成员、`a.b()` 链、`is`/`as`、`..` 区间、
  `?` 可选链——全部是 `bp()` 表里的前缀/中缀条目，不另开产生式。
- **禁止分层写法**：不得出现 `parse_term/parse_factor/parse_unary` 这类硬编码层级
  （原型就是这种写法，加一个运算符要改三层；Pratt 只改表一行）。
- **`parse_prefix` 内可再入 `parse_expression(0)`**：括号、调用实参、初始化列表等，
  递归深度同样由协程链承担。

##### E. 错误传播与深度防护（不允许异常穿越协程帧）

1. 产生式返回 `Task<Result<Node*>>`（`Result` = 值或诊断），**不 throw**；
   `promise_type::unhandled_exception` 只兜 OOM/内部断言，转成 `ParseAbort` 后由最外层统一报告。
2. **深度预算**：`ctx.depth` 在每次进入产生式时 +1，超过 `max_depth`
   （默认 **65536** 层，可配 `--max-nesting`）→ 立即产出诊断
   `E_SYN_0001: nesting too deep (limit 65536, at 12:34)`，而不是 OOM 或崩栈。
3. **帧内存预算**：`arena.bytes_used()` 超过 `max_parse_bytes`（默认 256 MiB）同样报错，
   防"深嵌套 + 长输入"造成的 DoS（脚本会跑不可信源码）。
4. 错误恢复：`synchronize()` 跳到同步集后**逐层 `co_return` 错误**，
   协程链自然展开（每层一帧，全部 LIFO，arena 快路径命中）。

##### F. 相对原型 CoroExpr 的 5 处必改（施工时逐条核对）

| # | 原型缺陷 | cupel 的修法 |
|---|---|---|
| 1 | `deallocate` 非 LIFO 时**静默泄漏**（指针不匹配就直接丢弃）| graveyard 记账 + arena 整体 `reset()`，泄漏由测试断言兜底 |
| 2 | 用 `thread_local` 全局栈，无法并行、无法嵌套、难测 | 每 `ParseContext` 独占 arena（`Arena` 不导出，随 ctx 生死）|
| 3 | chunk 固定 16 MiB，小文件也吃满 | 256 KiB 自适应，按需增长 |
| 4 | `unhandled_exception` 直接 `std::terminate()` | 诊断对象 + `Result` 传播，异常只兜 OOM |
| 5 | 无深度/内存预算，无回溯，无稀疏诊断 | 深度 65536 上限 + 内存预算 + token 游标 O(1) 回退 + 多错误恢复 |

##### G. 性能与验收

| 指标 | 目标 |
|---|---|
| 协程帧分配 | arena bump ≈ 5 ns/帧（对比默认 `operator new` 的 ~30–50 ns）|
| 对称转移开销 | ≈ 2–5 ns/次（`await_suspend` 返回 handle，无栈切换）|
| 相对普通递归下降 | 慢 10–20%（换来无栈上限，可接受）|
| 词法吞吐 | ≥ 80 MB/s（批量模式）|
| 解析 | 1 MB cpp2 源码 < 50 ms（含词法）|
| 内存 | 源码的 3–5×（arena 峰值）|
| 极限深度 | **8,000,000 层嵌套不崩**（原型已验证同量级；我们同时要求 < 2 GB 峰值）|

**测试落点（`Tests/Unit/syntax/`，§18）**：

| 文件 | 覆盖点 |
|---|---|
| `coro_arena_test.cpp` | LIFO 快路径、非 LIFO graveyard、`reset()` 后零驻留、跨 ctx 隔离 |
| `deep_nesting_test.cpp` | 1k / 100k / 1M / 8M 层括号；长链 `a.b().c()...` 10 万段；超限诊断断言 |
| `pratt_precedence_test.cpp` | 与 cppfront 优先级表逐级对照；左/右结合；`?:`；`is/as` 尾缀 |
| `token_stream_rewind_test.cpp` | 前瞻 1–3 token、回退、跨行位置还原 |
| `coro_leak_test.cpp` | ASan/Valgrind 下解析 10 万次小文件，RSS 不增长 |

##### H. 与工程约束的关系

- 「全部手写」不变：协程只是**控制流承载方式**，词法与文法逻辑仍 100% 手写，无任何生成器。
- 「C++20 模块」不变：协程基础设施放在 `cupel.syntax:coro` 分区，`Task`/`Generator`/`Arena`
  用 `export module cupel.syntax:coro;` 导出给 `:lex`、`:parser` 使用，对外不导出（伞模块不含）。
- 「工具链」：协程需 MSVC 19.40+ / Clang 17+ / GCC 14+（均已在 §17.5 矩阵内），无需额外配置。

---

### 2.5 语法增补登记表（cupel 相对 cppfront 的全部扩展，零隐藏）

「语法完全复刻 cppfront」不等于"一个字都不加"——并发与 GC 是本项目独有的运行时能力，
必须有语法面暴露。但**任何不在本表登记的元素都算 bug**，包括"顺手加的糖"。

**已删除的两项**（v0.9 遗留，核查后撤销）：

| 曾写 | 核查结果 | 处置 |
|---|---|---|
| `defer stmt;` | `ref/cppfront/source/lex.h:1142-1161` 关键字表无 `defer`；`source/` 零命中 | **删除**。清理只由析构承担（§22.7）|
| `@resource type` | `docs/cpp2/metafunctions.md` 内建清单无 `@resource` | **删除**。move-only 用"写移动构造、不写拷贝"表达（§22.2）|

**保留的语法增补（6 项，逐条给出缺证与理由）**：

| # | 元素 | cppfront 是否有 | cupel 为什么加 | 施工约束 |
|---|---|---|---|---|
| 1 | `go expr;` 语句 | 无（关键字表无 `go`）| Go 式轻量并发是项目基底（§6）| 新增关键字 `go`；仅语句位置；`go` 后必须是可调用表达式 |
| 2 | `chan<T>(cap)` 类型 | 无 | channel 是一等同步原语（§6.3）| 类型构造子，走 `type` 语法位，不新增关键字 |
| 3 | `ch <- v` / `v <- ch` | 无（`<-` 不在运算符表）| 收发语法比 `ch.send(v)` 更能表达阻塞语义 | **唯一新增运算符**；进 Pratt 表，左结合，优先级低于赋值、高于比较（详见 §2.4.6 D）|
| 4 | `select { case ... }` | 无 | 多路复用是 Go 并发的必要部分 | 语句形式；`case <- ch:` / `case v <- ch:` / `case ch <- x:` / `case default:` |
| 5 | `shared` 声明修饰符 | **无**（`lex.h:853` 只把 `shared.new` 当作 `std::make_shared` 的语法糖，不是修饰符）| §6.3：普通全局默认线程局部，跨线程共享必须显式 | 仅可用于 `namespace` 作用域变量与类成员；与 `thread_local` 互斥 |
| 6 | `@managed` / `@deferred_release` 元函数 | 无 | GC 托管类型（§22.6）与"托管持有资源"的显式逃生口 | 元函数属于 AST 层，不动词法；`@deferred_release` 只允许与 `@managed` 同用 |

**不是语法的两项，别混进上表**：

- **预置函数（prelude）**：`check(cond, msg)` 是编译器注入的符号（示例用它做断言，
  失败打印 `file:line: check failed: msg` 并以退出码 1 结束），属于符号而非文法，
  任何脚本都可直接调用，不需要 `import`。
- **脚本侧的 `std::` 是 cupel 标准库命名空间，不是 C++ 标准库**。`std::fs::File`、
  `std::after(ms)`（`select` 超时用的一次性通道）是 cupel stdlib 的 API，C++ 里并没有
  `std::fs::File`（对应物是 `std::fstream`），文档出现时必须标注归属，避免读者误以为是 C++ 的东西。
  映射关系见 §8，权威清单见 `examples/README.md`。

**门禁（写进 CI，§17.6）**：`cupel.syntax:lex` 的关键字数组与本文档表 1 逐项比对——
新增关键字而未登记 → fail；登记了但 lexer 里没有 → fail。
`<-` 在 Pratt 表中的表项同理（缺表项 = 运算符解析不到）。

---

## 3. 字节码层（1:1 复刻 WASM Core 规范）

### 3.1 模块结构

字节码产物就是**合法的 WASM 模块**：

```
magic   : 0x00 0x61 0x73 0x6D   ("\0asm")
version : 0x01 0x00 0x00 0x00

Section 顺序（规范固定，不可交换）：
  1  Type      : 函数签名 (functype) 列表
  2  Import    : 导入函数/全局/内存/表
  3  Function  : 本地函数的类型索引
  4  Table     : 函数指针表（支持 call_indirect → 虚函数/接口分发）
  5  Memory    : 线性内存声明（wasm32：最大 4GiB，页面 64KiB）
  6  Global    : 全局变量（const/mut）
  7  Export    : 导出（cupel 的 main 导出为 "_start"）
  8  Start     : 入口函数
  9  Elem      : 表初始化
 10  Code      : 函数体（局部变量声明 + 指令序列）
 11  Data      : 线性内存数据段（字符串字面量、只读常量）
 12  DataCount : （若使用 memory.init/data.drop）
```

所有整数采用 **LEB128（signed/unsigned）** 编码，向量前缀长度同样 LEB128——与规范逐字节一致。

### 3.2 指令集对齐（cupel → wasm 指令）

| cupel 语言构造 | Lowering 产物（wasm 指令）|
|---|---|
| `x + y`（int32）| `local.get x; local.get y; i32.add` |
| `x * 2.0`（f64）| `f64.const 2.0; local.get x; f64.mul`（常量前置便于折叠）|
| `if c {} else {}` | `block; block; local.get c; br_if 1; ... else 分支 ...; br 0; end; ...; end`（或 `if/else/end` 结构指令）|
| `while` / `for` | `loop; block; 条件判断; br_if 退出; 体; br 0; end; end`（结构化循环，无 goto）|
| 函数调用 | `call $fidx` |
| 虚函数 / 函数值 | `table.set/get` + `call_indirect (type $t)` |
| `p.*`（unsafe 解引用）| `i32.load offset=N align=4` / `i32.store` |
| 聚合访问 `p.x` | 地址算术 + `i32.load offset=offsetof(C,x)` |
| `int32 = int64`（截断）| `i32.wrap_i64` |
| `float64 → int32` | `i32.trunc_f64_s`（溢出即 trap：运行时异常 → 脚本异常）|
| 无符号除法 | `i32.div_u`（除 0 trap）|
| 字符串字面量 | `Data` 段 + `i32.const offset` |
| 栈上临时聚合 | 依赖 wasm 栈值传递；多值返回 `(i32,i32)`（wasm 2.0 multi-value）|

### 3.3 校验（Validation，1:1）

VM 在加载模块时执行与规范完全一致的类型栈校验：

- 每个函数体维护 value stack 类型（i32/i64/f32/f64/valtype）+ 控制帧栈（block/loop/if 及其不可达标记）。
- `br` 目标栈高度与 arity 校验；`br_table` 全目标一致。
- 任何校验失败 → 拒绝加载（这是安全边界：解释器因此无需逐条再校验）。

### 3.4 与 cupel 的映射策略

- **wasm32 内存模型**：cupel 所有指针/引用/句柄 = 32 位偏移量（i32），指向 VM 的线性内存或对象堆。
- **线性内存**（`memory` 段）承载：静态数据、字符串、unsafe 指针可达区域（`std` 缓冲区）。
- **对象堆**（GC 管辖）承载：所有 `go`/new 出来的聚合对象、闭包、channel、slice——见 §4。
- 两个空间统一编址：wasm 指针空间的高位段保留给 GC 堆映射（避免与线性内存冲突）。

---

## 4. 对象模型与内存层（std::byte + start_lifetime_as）

### 4.1 分配器骨架（C++23 实际代码形态）

```cpp
// 堆的基本存储单元：std::byte 数组，绝不直接 new T
struct alignas(16) Slab {
    std::byte storage[64 * 1024];
};

template <class T>
[[nodiscard]] auto heap_emplace(RuntimeHeap& h, std::same_as<T auto>... args)
    -> T* {
    void* raw = h.allocate(sizeof(T), alignof(T));   // bump + 线程本地缓存(TLC)
    // C++23：在 std::byte 存储上隐式创建 T 的生存期（对平凡可拷贝类型）
    T* obj = std::start_lifetime_as<T>(raw);
    std::construct_at(obj, std::forward<decltype(args)>(args)...);
    h.register_object(raw, layout_of<T>());          // 注册到 GC 元数据
    return obj;
}
```

要点：

- `std::start_lifetime_as` 仅适用于 **平凡可拷贝（implicit-lifetime + trivially copyable）** 类型。
  cupel 的运行时对象因此被刻意设计为平凡聚合 + 外置句柄（非平凡逻辑放在运行时 C++ 侧对象中，
  由常规 `std::construct_at` 管理），保证「脚本对象」100% 可走 start_lifetime_as 快路径。
- **零 `new`/`delete`**：堆由连续 Slab + bump 指针构成，清除阶段整 Slab/区间回收，天然利于并发。
- **对 ASan 可见**（§21）：Slab 必须实现 `Poisonable`，分配时 unpoison、回收时 per-object poison，
  否则「零 new/delete」恰好意味着 ASan 永远看不到任何边界——所有 UAF 都会静默。

### 4.2 对象头（隐藏在脚本指针之前）

```
 [ -8B 对象头 ][ T 对象体 ]
 对象头（union 8B）:
   bits[0..47]  size/类型索引 (wasm type idx 或 GC 类型描述符 id)
   bits[48..55] 标记位: grey/black/white, pinned, finalizer 需要否
   bits[56..63] 分配 epoch（用于混合写屏障的 shadow 比对）
```

脚本持有的是"胖句柄"：`i32 offset`（指向含对象头的 Slab 内地址）。

### 4.3 指针宽度

- wasm32 线性内存内指针：4B。
- GC 堆句柄：4B 偏移（堆上限 4GiB，与 wasm32 一致——这是"1:1 复刻 wasm"的代价与收益：
  无 64 位指针，换取指针压缩、快 GC、快比较）。

---

## 5. GC 设计（Go 风格并发标记-清除，STW < 1ms）

### 5.1 算法

**三色并发标记 + 清除，混合写屏障（Go 1.8+ 方案）**：

- **标记阶段（并发）**：后台标记线程（默认 `GOMAXPROCS/4`，至少 1 个）与 mutator 并行。
- **写屏障 = 混合屏障**（Yuasa 删除屏障 + Dijkstra 插入屏障）：
  对任何指针写入 `*dst = src`，lowering 阶段插入：
  ```
  ;; 混合写屏障伪代码（由 lowering 自动插桩，在 mutator 线程内执行）
  shading := *(dst_shadow);              ;; 读旧值的 shadow 标记
  if is_black(current_goroutine_stack) or shading { shade(old_value) }
  *(dst) = new_value;                    ;; 真正写入
  ```
  混合屏障的关键性质：**标记期间删除或插入的指针都会被扫描**，mutator 无需 STW 重扫栈。
- **STW 仅两小段**（目标各 < 0.5ms）：
  1. **Sweep termination STW**：清扫收尾、检查标记是否完成。
  2. **Mark termination STW**：finalizer/清理、开启下一轮清扫。
  栈重扫因混合屏障被取消——这是 Go 达成亚毫秒暂停的核心，直接照搬。

### 5.2 触发与节奏

- **触发与节奏**：堆增长到 `上次存活 × GOGC(默认 100%)` 时触发；**多线程下扩充为**：
  先按分配速率估算并发标记进度，不足时向所有 mutator 分摊 assist 工作（详见 §6.7 多线程 GC）。
- **GC assist**：分配速度超过标记速度时，分配者 mutator 分摊标记工作（避免突发 OOM）。
- 脚本侧无手动 GC API；`runtime.debug_gc()` 仅供调试。

### 5.3 根集合

- 全局变量段（Global section 中 mut 类型）；**多线程下**：每个线程实例的 globals（含其 `thread_local`）
  都是独立根集合，标记时并行扫描。
- 每个线程/G 的**操作数栈 + 调用栈局部变量**（wasm 栈帧中的指针槽位）——线程数增加时按线程并行扫描。
- 每个线程的 **TLAB 已分配区间** `[tlab_start, tlab_end)`（多线程分配器必需，见 §6.7）。
- 线程/锁/chan 等运行时对象内部的指针字（等待队列、句柄表）：由运行时提供 `trace()` 显式声明。
- unsafe 块中逃逸的 `*T`（由编译器标注为 pinned roots）。

### 5.4 与 wasm 字节码的耦合点

1. **写屏障插桩**：lowering 对每个可能含指针的 store（对象字段、全局、堆写入）插入屏障序列。
2. **GC safe-point**：函数调用点 + 循环回边即 safe-point；VM 解释器在每个 call/loop 回边
   检查 `gc_request` 标志，实现协作式挂起。
3. **栈帧指针图**：Code section 旁路附带 cupel 自定义节（custom section，名字 `"cupel.gcmap"`，
   合法 custom section 不破坏 wasm 兼容性），记录每帧指针槽位 bitmap，供标记器精确扫栈。
4. **多线程扩展（§6.7）**：写屏障必须原子化（shade 入队 CAS 或 per-P 缓冲）；
   原子指针 store 也需要屏障；抢占式 safe-point 保证任意线程都能被及时停住。

---

## 6. 并发与多线程模型（项目基底，第一优先级）

> **定位声明**：cupel 的 VM 必须提供与宿主 C++ **对等**的多线程能力——真实并行的 `thread`、
> 完整的同步原语（mutex / rwlock / condvar / semaphore / barrier / latch / once / atomic / thread_local）、
> C++ 内存模型语义。这不是"附加特性"，而是**项目基底**：GC、调度器、互操作、字节码 lowering
> 全部围绕它设计。任何削弱多线程能力的简化方案（例如只做单线程 + 协程）视为架构错误。

### 6.1 双层并发模型：一个运行时，两种执行策略

| 维度 | `go`（绿色协程 G） | `thread::spawn`（真线程 T） | 宿主 `std::thread` |
|---|---|---|---|
| 本质 | 用户态协程，调度器切换 | G + **独占 M（OS 线程）** | OS 线程 |
| 并行性 | 并发，非必然并行 | **真并行**（多核同时执行） | 真并行 |
| 栈 | 8KiB 起，可增长，堆上分配 | 同 G，但栈固定不搬迁 | OS 栈 |
| 创建开销 | < 1 µs | < 25 µs | ~20–30 µs |
| 阻塞语义 | 任何阻塞原语都 park，M 复用 | 阻塞即该 OS 线程阻塞（与 C++ 一致） | 阻塞 OS 线程 |
| 数量上限 | 10⁵–10⁶ | 默认 256（可配 `CUPEL_MAX_THREADS`）| OS 限制 |
| 典型用途 | IO 密集、海量任务 | CPU 密集、需要真并行/绑核 | 宿主既有线程 |

**统一实现**：两者都是 `G`，区别只在调度属性 `affinity = dedicated`。
`thread::spawn` = 分配一个 G + 标记独占 M + 为该 G 创建/绑定一个 OS 线程；
GC、堆、异常、调试器、互操作**只认 G**，因此两套模型共享同一套基础设施（这是能同时做到
"Go 式轻量" 与 "C++ 式真线程" 的关键）。

```
        ┌───────────── Scheduler ─────────────┐
        │  P0        P1        P2     ... Pn  │   P = 逻辑处理器（= 并行度）
        └──┬─────────┬─────────┬──────────────┘
           │         │         │
        ┌──▼──┐   ┌──▼──┐   ┌──▼──┐
        │ M0  │   │ M1  │   │ M2  │   M = OS 线程（std::jthread）
        └──┬──┘   └──┬──┘   └──┬──┘
      ┌────▼───┐ ┌───▼────┐ ┌──▼─────┐
      │ G G G  │ │ G G G  │ │ G(ded) │  ← dedicated G 独占 M，等价 std::thread
      └────────┘ └────────┘ └────────┘
```

### 6.2 脚本侧 API（cpp2 语法，与 std 同名同义）

```cpp2
import std.thread;

// —— 真线程 ——
worker: (id: int) -> void = {
    tid := thread::current_id();
    std::println("worker (id)$ on thread (tid)$");
}

main: () -> int = {
    t := thread::spawn(worker, 1);        // 真并行：独立 OS 线程
    t2 := thread::spawn(worker, 2);
    t.join();                             // 阻塞直到结束（结果可 expected 化）
    t2.join();

    // —— 同步原语 ——
    m: std::mutex = ();
    counter := 0;
    {
        g := std::scoped_lock(m);         // RAII：作用域结束自动 unlock
        counter += 1;
    }

    cv: std::condition_variable = ();
    ready: std::atomic<bool> = false;
    waiter := thread::spawn([&]() {
        g := std::unique_lock(m);         // wait 需要可解锁/重锁的锁类型
        cv.wait(g, []() -> bool { return ready.load(std::memory_order::acquire); });
        // 被唤醒后继续
    });
    ready.store(true, std::memory_order::release);
    cv.notify_one();
    waiter.join();

    rw: std::shared_mutex = ();           // 读写锁（写者优先，防饥饿）
    sem: std::counting_semaphore = std::counting_semaphore(4);   // 计数信号量
    bar: std::barrier = std::barrier(8);  // 栅栏
    once: std::once_flag = ();            // 一次性初始化
    return 0;
}
```

原语清单（全部为**内建类型**，由 VM 直接实现，非 stdlib 模拟）：

| 原语 | 语义要点 |
|---|---|
| `mutex` / `recursive_mutex` / `timed_mutex` | 非递归默认；`try_lock`、`try_lock_for`；futex 实现（§6.5）|
| `shared_mutex`（rwlock） | 多读单写；写者优先策略，避免读饥饿 |
| `condition_variable` | `wait(lock, pred)` / `wait_for` / `wait_until`；`notify_one/all`；**必须持锁等待**（编译期检查）|
| `counting_semaphore` / `binary_semaphore` | 计数 + `acquire/release/try_acquire_for` |
| `barrier` / `latch` | 相位栅栏 / 一次性倒计数 |
| `once_flag` + `call_once` | 幂等初始化 |
| `atomic<T>` | `load/store/exchange/compare_exchange_weak/strong/fetch_add/sub/and/or/xor`；`T ∈ {i8..i64, u8..u64, bool, f32, f64, *T}` |
| `atomic_ref<T>` | 对线性内存中既有对象的原子视图（对应 wasm 原子指令的直接包装）|
| `thread_local` | 线程局部存储（**降级为 per-instance global**，见 §6.4）|
| `chan<T>` | MPMC 有界/无界通道 + `select`（Go 风格，跨线程安全）|
| `thread` | `spawn / join / detach / joinable / id / name / park / unpark / cancel` |

### 6.3 共享与隔离规则（类型系统强制，防数据竞争）

多线程的第一杀手是数据竞争。cupel 采取"**默认隔离 + 显式共享**"：

1. **普通全局变量是线程局部的**：`x: int = 0;` 在模块作用域 → 每个线程一份副本
   （映射到 wasm per-instance global，天然线程私有，零成本）。
2. **跨线程共享必须显式声明**：`shared x: atomic<int> = 0;` 或 `shared cfg: Config = {...};`，
   存放于**共享线性内存**，访问需经锁或原子。
3. **可发送性（Sendable）检查**：`thread::spawn(f, args...)` 的参数与闭包捕获必须 `Sendable`：
   - 允许：内建标量、`atomic<T>`、不可变 `string`、`shared<T>`、`mutex` 等的句柄；
   - 禁止：`*T` 裸指针、`slice<T>` 的可变视图、非 Sendable 的 class 实例（编译期报错）。
4. **锁与数据绑定（可选强约束）**：`shared<T, guarded_by<M>>` 形式，编译器要求访问前
   必须持有对应 `M` 的 guard——把"忘记加锁"变成编译错误（v0.5 引入）。
5. **数据竞争仍是 UB**：类型系统只能拦住常见错误；调试构建提供竞争检测（§6.8）。

```cpp2
shared counter: atomic<int> = 0;         // 显式共享，原子
shared table: HashMap<string, int> = {}; // 显式共享，需配合锁使用
cache: int = 0;                          // 线程局部（每线程独立）
```

### 6.4 字节码层映射（与 wasm threads 提案 1:1）

**规范来源说明（诚实边界）**：WASM Core 规范本身是单线程的；多线程能力来自
**threads 提案**（shared memory + 原子指令 + wait/notify）。因此本项目的"1:1 复刻"承诺范围为
**Core + threads 提案**，两者都是规范文档，不引入任何自定义扩展。

| 脚本语义 | 字节码实现 |
|---|---|
| 共享内存 | `memory` 段 limits 带 **shared 标志（0x03）**，且必须声明 `max`（规范强制）|
| `atomic<T>.load/store` | `i32/i64.atomic.load` / `.store`（0xFE 前缀，align 必须为自然对齐）|
| `fetch_add/sub/and/or/xor` | `*.atomic.rmw.{add,sub,and,or,xor}` |
| `exchange` / `compare_exchange` | `*.atomic.rmw.xchg` / `*.atomic.rmw.cmpxchg`（返回旧值）|
| `fence(order)` | `atomic.fence`（立即数 0x00）|
| mutex/condvar/semaphore 阻塞 | `memory.atomic.wait32/64` + `memory.atomic.notify`（futex 原语）|
| `thread::spawn` | 导入函数 `cupel.thread.spawn(funcidx, arg_ptr, arg_len) -> i32`（返回 thread id）|
| `join` | 导入 `cupel.thread.join(tid)`（内部在 T 的退出字上 wait）|
| `thread_local` | **wasm global（per-instance）**：threads 提案中 global 是实例私有的，正好等价 |
| `shared` 变量 | 线性内存中的固定地址单元（原子或锁保护），**不是** wasm global |
| `chan<T>` | 运行时句柄 + 线性内存环形缓冲 + futex 唤醒 |

**关键架构决策**：脚本 `thread::spawn` = 创建**新的 wasm 实例**（共享 memory/table，独立 globals 与栈），
这正是 threads 提案的实例模型。因此"每个线程拥有自己的 `thread_local`"不是模拟，而是规范语义。

原子指令编码（0xFE 前缀，完整表以 `ref/wasm-spec` / threads 提案文档为准）：

```
0xFE 0x00  memory.atomic.notify   memarg(align=2, offset)  count:i32
0xFE 0x01  memory.atomic.wait32   memarg  expected:i32 timeout:i64 -> i32(0/1/2)
0xFE 0x02  memory.atomic.wait64   memarg  expected:i64 timeout:i64 -> i32
0xFE 0x03  atomic.fence           0x00
0xFE 0x10–0x16  *.atomic.load / load8_u / load16_u / load32_u
0xFE 0x17–0x1D  *.atomic.store / store8 / store16 / store32
0xFE 0x1E–0x4E  *.atomic.rmw.{add,sub,and,or,xor,xchg,cmpxchg}[8|16|32]_u
```

> `align` 必须等于自然对齐（否则校验失败）；`offset` 为静态偏移。这与规范一致，不做放宽。

### 6.5 futex 实现：同步原语的地基（不依赖宿主 mutex）

所有阻塞原语都建立在**线性内存中的 32 位状态字 + wait/notify** 上，而不是宿主 `std::mutex`：

```
mutex 状态字布局（u32）:
  bit0      : locked
  bit1      : woken（唤醒中，防丢失唤醒）
  bit2..15  : waiter count
  bit16..31 : 保留（可做 owner tid 低 16 位，调试用）
```

`lock()` 快路径（无竞争，零系统调用）：

```
loop:
  if cmpxchg(&state, 0, LOCKED) == 0 { return; }     // 一次原子 CAS 成功
  // 慢路径：标记 contested、增加 waiter、wait(expected=LOCKED)
  state |= WOKEN? ...
  memory.atomic.wait32(&state, expected, timeout=-1)
```

`unlock()`：

```
if fetch_sub(&state, LOCKED) == LOCKED { return; }    // 无等待者，快路径
memory.atomic.notify(&state, 1);                      // 有等待者才唤醒
```

为什么不用宿主 mutex：

1. **不能让 M 阻塞**：脚本 mutex 争用若直接阻塞 OS 线程，会把 P 拖死（§6.6）；
   futex 让 G park、M 立刻去跑别的 G。
2. **GC 可感知**：等待队列在 VM 内，标记期可识别"park 在锁上的 G"并安全跳过栈扫描。
3. **可调试**：等待图、持锁者、超时诊断全部可见；宿主 mutex 内部队列不可观测。
4. **跨宿主嵌入**：宿主线程 attach（§9.5）后同样走 futex，不需要两套锁语义。

其余原语均由此构造：`condvar` = 序号计数 + wait/notify_all；`semaphore` = 计数 CAS + wait；
`rwlock` = 读计数 + 写者等待位（写者优先）；`barrier/latch` = 计数 + 相位号；
`chan` = 环形缓冲 + 两个等待队列。

### 6.6 调度器与真线程的协作（G-M-P 细化）

- **M**：OS 线程（`std::jthread`），数量动态（`min(需要的并行度, 上限)`）。
- **P**：逻辑处理器，默认 `std::hardware_concurrency()`，决定**同时执行 G 的上限**。
- **dedicated G（thread）独占 M**：该 M 退出 P 池，不再服务其他 G；因此
  `thread::spawn` 的并行度**不受 P 数量限制**，上限为 `CUPEL_MAX_THREADS`（默认 256）——
  真线程不应因为 GOMAXPROCS 设小了而被饿死。
- **阻塞分级**：

| 阻塞源 | 处理 |
|---|---|
| mutex / condvar / semaphore / channel | G park（futex wait），M 复用 |
| `thread.join()` | G park 在目标 T 的退出字上 |
| 网络 IO | netpoller（epoll/kqueue/IOCP），G park |
| 宿主 `.blocking()` 调用 | `entersyscall`：M 脱离 P，返回时 `exitsyscall` 抢回 P 或新建 M |
| 真线程内的 CPU 长循环 | 该 M 被独占（预期行为，与 C++ 一致）|

- **抢占**：每个函数调用点 + 循环回边 + 每 10 µs 时间片检查 `preempt_requested`；
  dedicated G 同样可被抢占（否则一个死循环 T 会让 GC 无法 STW）。
- **work stealing**：仅对非 dedicated G 生效；dedicated G 不参与偷取（否则并行语义被破坏）。

### 6.7 GC 与多线程（本设计最大的技术难点）

**结论先行**：多线程不破坏 < 1ms STW 目标，因为**暂停时间取决于"所有线程到达安全点的延迟"，
而不是堆大小**。Go 已经在真实多线程 mutator 下验证了这条路，我们照搬并针对 wasm 实例模型调整。

| 问题 | 方案 |
|---|---|
| 多个 mutator 并发改指针 | 混合写屏障（§5.1）在多线程下必须**原子化**：shade 入队用 CAS 或 per-P 无锁缓冲，标记位用原子位操作 |
| 分配竞争 | **TLAB**（每线程 64KiB bump 区）零锁分配；TLAB 用尽才向全局堆申请 |
| TLAB 是根 | 每个线程的 `[tlab_start, tlab_end)` 区间登记到 GC，标记时扫描其中已分配对象 |
| 栈扫描 | 每个 G/T 的栈帧指针图（`cupel.gcmap` custom section）精确扫描；park 中的 G 跳过 |
| 让所有线程停下 | 抢占式 safe-point：置全局 `gc_request`，各 M 在下一个 safe-point 检查并 park；**park 在锁/IO 上的线程天然安全**，不计入延迟 |
| 暂停时长分解 | `pause = max_i(到达 safe-point 延迟) + 根扫描(并行) + 标记终止收尾`；目标：前者 ≤ 300 µs，后者 ≤ 200 µs |
| GC assist | 按各线程分配字节数分摊标记工作，避免分配快的线程把 GC 拖垮 |
| 原子指针写 | `atomic<*T>` 的 store 也需屏障（特殊处理：先 shade 再原子存），否则并发标记会漏对象 |
| 线程退出 | 线程结束前必须 safepoint 并注销 TLAB/栈根，防止残留指针 |

**预算示例**（32 线程、8 GiB 堆）：根扫描 32 × ~50 µs 并行 → ~60 µs；到达安全点 p99 ≤ 300 µs；
标记终止收尾 ≤ 200 µs → 总 p99 ≈ **0.56 ms**，满足 < 1 ms。若线程数暴涨（> 128），
则按 P 数量并行扫描 + 分批停线程（分批 STW，每批 < 1ms），仍可守住预算。

### 6.8 内存模型与竞争检测

- **语义**：完整采用 C++ 内存模型（sequenced-before / synchronizes-with / happens-before）。
- **顺序**：`memory_order::{relaxed, consume*, acquire, release, acq_rel, seq_cst}`，
  默认参数为 `seq_cst`（易用优先），热路径可显式降级；`consume` 按规范视作 `acquire`。
- **映射**：`relaxed` → 无 fence 的原子指令；`acquire/release/acq_rel` → 对应 acquire/release 变体；
  `seq_cst` → 原子指令 + `atomic.fence`（wasm 的 seq_cst 语义由指令集保证）。
- **数据竞争 = UB**（与 C++ 一致），但提供三层防护：
  1. 编译期：`Sendable` 检查 + `guarded_by` 锁绑定（§6.3）；
  2. 调试期：**happens-before 竞争检测器**（vector clock，v0.6，`CUPEL_RACE_DETECT=1`）；
  3. 测试期：TSAN 预设 + 并发压测（§18.1 `Tests/Unit/thread/`）。

### 6.9 生命周期、错误与可观测性

| 场景 | 行为 |
|---|---|
| `join()` | 等待线程结束；重复 join → trap `thread_already_joined` |
| `detach()` | 允许，线程结束自动回收；进程退出时等待所有 detach 线程（可配 `abort_on_exit`）|
| 取消 | `t.cancel()` 置取消标志，线程在 safe-point/阻塞点抛 `cancelled`（协作式，强制终止不安全）|
| 未捕获异常 | 默认：打印该线程栈 + 全进程 abort（与 C++ `std::terminate` 同义）；可配 `thread_abort_only` |
| 死锁 | 调试构建维护等待图，检测到环 → 打印环上每个 G/T 的持锁栈与等待点 |
| 可观测性 | `thread::list()` 枚举所有 G/T（id、name、状态、持锁、当前 wasm pc）供调试器/`cupel-top` 使用 |
| 与宿主线程互操作 | 宿主线程 `vm.attach_thread()` 后可作为 T 执行脚本（§9.5），`thread::current_id()` 返回宿主 tid 映射值 |

### 6.10 性能目标（验收指标）

| 指标 | 目标 |
|---|---|
| `thread::spawn` / `join` | < 25 µs / < 5 µs（已结束线程）|
| `go` 创建 | < 1 µs |
| uncontended `mutex.lock/unlock` | < 20 ns |
| contended 唤醒延迟 | p99 < 10 µs |
| `atomic.fetch_add(relaxed)` | < 10 ns（与 C++ 同量级）|
| `chan` 无竞争往返 | < 200 ns |
| STW 暂停 | **p99 < 1 ms @ 32 线程 / 8 GiB 堆** |
| 线性扩展 | 8 核纯计算负载并行效率 ≥ 6.5× |

### 6.11 检查点清单（评审时逐条核对）

1. `thread::spawn/join/detach/cancel` 全部可用，且 `thread_local` 语义正确（每线程独立）。
2. 原语齐备：mutex / recursive_mutex / shared_mutex / condition_variable / semaphore / barrier / latch / once / atomic / atomic_ref。
3. 原子指令 1:1 编码（0xFE 前缀 + 自然对齐 memarg），通过官方 atomics 测试用例。
4. 共享内存带 shared 标志且声明 max；非共享模块遇原子指令必须校验失败。
5. `shared` 与线程局部变量语义严格区分；跨线程共享必须显式声明（编译期强制）。
6. 数据竞争在调试构建可检出；TSAN 下 `Tests/Unit/thread/` 零告警。
7. GC 在多线程 mutator 下 STW p99 < 1ms（含 dedicated 线程场景），写屏障原子化正确。
8. dedicated G 不被 P 数量限制，且能被抢占（GC 请求可及时送达）。
9. 阻塞原语 park G 而非阻塞 M；宿主 `.blocking()` 调用走 entersyscall。
10. 死锁可诊断、取消可协作、未捕获异常有明确策略。

---

## 7. 解释器（wasm 执行引擎）

### 7.1 主循环骨架

```cpp
// 解释器核心：thread-local 校验后的平坦化字节码 + switch 分发
// （校验阶段已把结构化控制流展开为带 arity 的控制帧，无需逐条重校验）
for (;;) {
    Opcode op = static_cast<Opcode>(*pc++);
    switch (op) {
        case Op::i32_add:  push(pop<i32>() + pop<i32>()); break;
        case Op::local_get: push(frame.locals[*pc++]); break;
        case Op::call:     if (auto g = gc_request.load(acquire)) enter_safepoint(g);
                           push_call(/*funcidx*/ *pc++); break;
        case Op::i32_load: { auto a = pop<i32>(); trap_if_oob(a);
                             push(std::start_lifetime_as<const i32>(mem_at(a))->*0); }
                           // 线性内存读取直接以 start_lifetime_as 开生存期，无 memcpy
        // ... 约 200 条核心指令（Core 1.0 全集 + multi-value + bulk-memory）
    }
}
```

### 7.2 优化路线

- v0.1：纯解释器（switch dispatch，指令已平坦化，去结构化开销）。
- v0.2：`[[likely]]`/间接线程化（computed goto，MSVC 用 switch 回退）。
- v0.3：Baseline JIT——把 wasm 指令序列一对一模板拼装为 x64/A64 机器码
  （栈式字节码天然适合一次性展开为寄存器代码）。
- **编译期优化见 §26**：常量折叠、死分支、无用变量、标量替换等全部在 MIR（SSA）上完成，
  `cupel run` 默认 `-O2`——被解释的那份字节码本来就是优化过的，不是"边跑边优化"。

> **性能约束**：上述路线不是"可选优化"，而是 §19 达标线的必经步骤——
> 逐条优化的收益预估与验收方式见 §19.5，指标见 §19.3。

---

## 8. 标准库（映射 C++ STL）

| cupel API | 底层 |
|---|---|
| `std::println / print` | 写 stdout，行缓冲 |
| `std::vector<T>` / `vector2d<T>` | GC 堆托管连续 buffer（start_lifetime_as 开生存期）|
| `std::string` / `string8`/`string16` | UTF-8/16 SLAB |
| `std::slice<T>` | `{ptr: i32, len: i32, cap: i32}` 三值结构 |
| `std::map<K,V>` / `set<K>` | Swisstable 风格哈希表（GC 感知）|
| `std::expected<T,E>` | C++23 `std::expected` 直通；与异常分层使用（§23.5）|
| `std::unique_ptr<T>` / `std::make_unique<T>(...)` | 独占所有权的 RAII 句柄（§22 FEAT-VAL-005）：4 字节指针，析构走**虚析构**方法表槽，因此「通过基类指针销毁派生对象」成立。move-only（拷贝即类型错误）。**cupel stdlib 的语义子集**：不归还线性堆（见 §15.4），只保证析构语义 |
| `std::chrono` / `time` | C++ chrono 直通 |
| `std::fs::File` | **cupel stdlib 的 API（C++ 没有这个类型，对应物是 `std::fstream`）**：`open`/`is_open`/`read_all`/`read_line`/`write`/`close`，析构必关 |
| `std::after(ms)` | **cupel stdlib**：一次性超时通道，`select` 的超时惯用法（§6.3）|
| `gc::collect` / `gc::stats` | **cupel stdlib**：显式回收与统计；`gc::root` 见 §9.6（宿主侧）|
| `check(cond, msg)` | **编译器注入的 prelude 函数**（不是 stdlib 模块成员）：失败打印 `file:line: check failed: msg` 并以退出码 1 结束（trap 语义），示例用它做断言（§25.3）|
| `std.thread`（`thread`/`mutex`/`rwlock`/`condvar`/`semaphore`/`barrier`/`atomic`/`thread_local`/`chan`） | **内建原语**，由 VM 直接实现（futex + 原子指令），非 stdlib 模拟；详见 §6.2–§6.5 |

**命名与 cppfront 一致**：默认 `import std;`，模块系统映射 wasm import/export section
（跨模块调用 = wasm `import` 函数 + 运行时链接器）。

> 注：`std.thread` 的 API 形态刻意与宿主 `std::thread` 对齐（同名、同语义、同内存序），
> 使 C++ 程序员零成本迁移；差异仅在 `thread_local` 的实现载体（per-instance global，§6.4）。

> **命名归属必须写清**：脚本里的 `std::` 指 **cupel 标准库**，其中绝大多数实体映射到 C++ 标准库
> （`vector`/`string`/`mutex`/`atomic`/`chrono`/`expected`…），但 `std::fs::File` 与 `std::after`
> 是 cupel 独有、C++ 里并不存在的 API。文档与示例里首次出现时必须标注归属，
> 否则读者会误以为 C++ 有这些类型（§2.5 末尾同此规则）。

---

## 9. 宿主互操作 Facade（C++ ↔ cupel 双向绑定）

> 定位：宿主 C++ 程序可以**以声明式方式把类型、函数、常量、枚举、运算符注册进脚本运行时**，
> 脚本侧以原生 cpp2 语法使用；同时宿主可反向调用脚本函数、创建脚本对象。
> 这是本项目的"可嵌入性（embeddability）"核心，优先级等同 GC 与解析器。

### 9.1 设计目标与边界

| 目标 | 具体要求 |
|---|---|
| 声明式注册 | 一行模板调用完成绑定：`m.class_<T>("T").field<&T::x>("x")`，无宏、无外部 IDL、无代码生成器 |
| 零封送快路径 | 平凡可拷贝且不含指针的类型（`Point{x,y}`）**不分配、不装箱**，直接按 wasm 标量/内存布局传递 |
| 类型安全 | 注册期计算签名指纹并静态校验；脚本侧类型不匹配在**编译期**报错，运行期再 trap 兜底 |
| 双向 | host → script 调用、script → host 调用、脚本对象被宿主长期持有 |
| 异常/错误贯通 | C++ 异常不得穿越 wasm 栈帧；统一转为 trap 码，再由脚本层还原为 `std::error` |
| 零全局状态 | 绑定表归属 `HostModule` 对象，随 VM 实例销毁，支持多 VM 并存（测试/热重载） |

**明确不做**：不做 IDL 编译器、不做 C++ 反射（C++23 无静态反射，改用 NTTP 成员指针 + 模板推导）、
脚本不可访问未注册的宿主符号（无 dlopen、无符号表枚举）——安全边界即注册边界。

### 9.2 宿主侧 API 形态

```cpp
import cupel.interop;              // 宿主侧唯一入口（C++20 模块，禁止 #include 本项目头）

struct Point {                       // 平凡聚合 → 走 inline 零封送路径
    double x = 0, y = 0;
    [[nodiscard]] auto norm() const -> double { return std::sqrt(x*x + y*y); }
};

class Counter {                      // 非平凡、有身份 → 走 handle 路径
    int n_ = 0;
public:
    auto inc() -> int { return ++n_; }
    auto get() const -> int { return n_; }
    auto set(int v) -> void { n_ = v; }
};

enum class Color { Red, Green, Blue };

// —— 模块注册：静态注册（编译期），推荐路径 ——
CUPEL_HOST_MODULE(host_demo, m) {
    // 1) 自由函数（成员/函数指针/无捕获 lambda 均可，需 constexpr 可取址）
    m.function<&std::sqrt>("sqrt");
    m.function<+[](int a, int b) { return a + b; }>("add");

    // 2) 常量
    m.constant("PI", 3.14159265358979);
    m.constant("MAX_STEPS", std::int64_t{1'000'000});

    // 3) 枚举
    m.enum_<Color>("Color")
        .value<Color::Red>("Red")
        .value<Color::Green>("Green")
        .value<Color::Blue>("Blue");

    // 4) 平凡类型：字段/方法/构造/运算符，全部零封送
    m.class_<Point>("Point")
        .field<&Point::x>("x")
        .field<&Point::y>("y")
        .method<&Point::norm>("norm")
        .constructor<double, double>()
        .op_add<+[](const Point& a, const Point& b) { return Point{a.x+b.x, a.y+b.y}; }>("+");

    // 5) 非平凡类型：handle + 生命周期策略
    m.class_<Counter>("Counter")
        .constructor<>()
        .method<&Counter::inc>("inc")
        .property<&Counter::get, &Counter::set>("n")   // 生成 getter/setter
        .destructor();                                  // 由 handle 表在释放时调用

    // 6) 文档与可见性（影响脚本侧 IDE 提示与 unsafe 要求）
    m.function<&std::getenv>("getenv").doc("返回环境变量").unsafe_required();
}

// —— 动态注册（插件场景）：同一套 builder，只是名字为运行期字符串 ——
auto* dyn = vm.dynamic_module("plugin_x");
dyn->function_ptr("callback", &my_callback, signature_of<int(int)>());
```

**脚本侧（无额外语法，cpp2 原生风格）：**

```cpp2
import cpp.host_demo;

main: () -> int = {
    p := Point(3.0, 4.0);
    std::println("norm = {}", p.norm());       // 5.0

    c := Counter();
    c.inc(); c.inc();
    std::println("n = {}", c.n);               // 属性语法直接可用

    if Color::Red is Color { std::println("enum ok"); }
    return 0;
}
```

### 9.3 类型映射三级模型（关键决策）

| 级别 | 判定条件 | 传递方式 | 生命周期 | 典型例子 |
|---|---|---|---|---|
| **Inline（零封送）** | `std::is_trivially_copyable_v<T>` 且不含指针/句柄字段，`sizeof(T) ≤ 16` | 按 wasm 标量多值（i32/i64/f32/f64 组合）直接压栈；大聚合按线性内存传地址 | 调用期值语义，无登记 | `Point`、`float3`、`Rect` |
| **Handle（不透明句柄）** | 含非平凡析构 / 有身份 / 含 STL 成员 | `i32` 句柄索引 → 宿主侧 handle 表 `{type_id, generation, T*}` | 引用计数 + generation 防悬垂；可注册 finalizer | `Counter`、`std::string`、`File` |
| **Root（脚本对象被宿主持有）** | 宿主持有脚本 class 实例 | `cupel::gc::root<T>` RAII | 注册为 GC root（§9.6） | 脚本回调对象、观察者 |

选择规则（编译期自动判定，可用 `.force_handle()` / `.force_inline()` 覆盖）：
优先 Inline（最快）；一旦含 GC 指针或非平凡语义，自动降级 Handle。

### 9.4 调用桥（Thunk）生成机制

每次注册在编译期生成一个 **wasm 签名 + extern "C" thunk**：

```cpp
// 概念性生成物（由模板自动产出，用户不可见）
extern "C" auto cupel_thunk_host_demo_Point_norm(Interp& in) -> void {
    // 1) 从解释器栈按 wasm 类型取参（Inline：直接取标量；Handle：取 i32 → 表查 T*）
    Point* self = in.pop_handle<Point>();          // 含 type_id 校验
    // 2) 调 C++，捕获异常
    double r = [&]() -> double {
        try { return self->norm(); }
        catch (...) { throw_trap(in, TrapCode::host_exception); return 0; }
    }();
    // 3) 结果压栈
    in.push_f64(r);
}
```

要点：

1. **签名指纹**：注册时由参数/返回类型序列生成（类型名 + wasm valtype 序列）的 64 位哈希，
   写入模块 import 段的辅助表；脚本侧调用点在做类型检查时使用，**调用期零反射**。
2. **参数语义映射**：`T`→值拷贝；`const T&`→只读视图（Inline 零拷贝）；`T&`/`T*`→Handle 解引用
   （若 T 为 Inline 则传入栈上临时并回写）；`std::span<T>`→`(ptr,len)` 双值。
3. **异常屏障**：thunk 边界禁止 C++ 异常逃逸（`noexcept` 语义），全部转为 wasm trap，
   由 VM 转成脚本 `std::error`，与 §10 错误模型一致。
4. **阻塞调用**：注册时标注 `.blocking()` 的函数，进入时执行 `entersyscall`（G 挂起、M 交还 P），
   返回时 `exitsyscall`；避免宿主 IO 堵死调度器（§6.1）。
5. **线程亲和**：默认在调用方 G 的 M 上直接执行；标注 `.host_thread()` 的函数投递到宿主线程池，
   调用方 G park 等待（用于只能在特定线程运行的宿主 API，如 UI/OpenGL）。

### 9.5 宿主 → 脚本方向

```cpp
cupel::Vm vm;
auto mod = vm.load_module("app.cp2");                 // 返回 std::expected<Module, Error>

// 1) 调用脚本函数（类型在模板上静态给出）
auto fib = mod.function<int(int)>("fib");              // 不存在或签名不符 → 加载期错误
auto r1  = fib(30);                                    // std::expected<int, cupel::Error>

// 2) 创建脚本对象
auto obj = mod.construct("Player", "alice", 100);      // gc::root<script_ref>
obj->call<void>("level_up", 2);

// 3) 读写脚本全局
mod.global<int>("MAX").set(64);
auto cur = mod.global<int>("MAX").get();

// 4) 注册脚本回调给宿主事件循环
auto on_click = mod.function<void(int)>("on_click");
button.set_handler([on_click](int id) { (void)on_click(id); });
```

- **线程要求**：宿主线程首次调用脚本前 `vm.attach_thread()`（RAII `vm::ThreadGuard`），
  未 attach 的线程调用即 UB（调试构建直接 abort）——与 Go 的 cgo 线程约束同构。
- 所有返回值用 `std::expected` 表达，trap/脚本异常不抛 C++ 异常（可配置为抛，默认不抛）。

### 9.6 GC 协同（最容易出错的地方，单列）

1. **handle 表是根集合的一部分**：标记阶段必须扫描 handle 表中所有指向 GC 堆的脚本对象。
2. **宿主持有脚本对象必须显式 root**：`gc::root<script_ref>` RAII，析构即解除；
   裸 `script_ref` 被 GC 视为弱引用（可能被回收，访问即 trap）。
3. **注册类型含 GC 指针时需提供 trace 描述**：
   `m.class_<Node>("Node").field<&Node::next>("next")` 时，若 `next` 为脚本对象指针，
   builder 自动登记该字段偏移到 GC 的字段图（field map）；否则标记器无法追踪 → 悬垂。
4. **finalizer**：Handle 型宿主对象由 handle 表释放时调用析构；脚本对象若注册了 `__drop`，
   由 GC finalizer 线程在标记结束后调用（不保证及时性，不得依赖其释放稀缺资源）。

### 9.7 安全模型

- **注册即权限**：脚本只能看到注册表里的符号；`.unsafe_required()` 标记的宿主函数
  在脚本侧必须写在 `unsafe { }` 块内（§2.1），否则编译期报错。
- **类型混淆防护**：handle 携带 `type_id`，`as` 转换失败 → trap（`TrapCode::bad_cast`），非 UB。
- **边界不信任**：所有来自脚本的 `(ptr, len)` 组合在 thunk 入口做范围校验（线性内存边界），
  越界即 trap；宿主不得直接把脚本传入的指针当合法内存使用。

### 9.8 性能预算

| 路径 | 目标开销 | 说明 |
|---|---|---|
| Inline 调用（`p.norm()`） | < 10 ns | 2 次分支 + 间接跳转，无分配、无锁 |
| Handle 调用（`c.inc()`） | < 25 ns | 含表查找 + generation 校验 |
| 脚本 → 宿主 → 脚本 往返 | < 60 ns | 不含业务逻辑 |
| 注册期成本 | 一次性 | 每符号一次哈希 + 一次表插入，模块加载时完成 |

### 9.9 失败模式表

| 现象 | 根因 | 处理 |
|---|---|---|
| 脚本加载报 "unknown symbol" | 未注册 / 模块名不匹配 | 加载期 `expected` 报错，含候选名建议 |
| 调用即 trap `bad_handle` | 宿主对象已析构 / generation 过期 | 脚本侧 `is` 检查或捕获 `std::error` |
| 脚本对象被提前回收 | 宿主持有裸 `script_ref` 未 root | 调试构建开启 `CUPEL_GC_STRESS` 复现 |
| 死锁 | 宿主在 `.blocking()` 函数内回调脚本 | 文档禁止重入；运行时检测到同 G 重入即 trap |

---

## 10. 错误模型

**四条通道，互不重叠**（完整语义见 §23.5）：

| 通道 | 用于 | 是否可捕获 | 在脚本里长什么样 |
|---|---|---|---|
| `expected<T, E>` | 预期内的失败（文件不存在、解析错误、端口非法）| 不需要 | `f: (x: std::string) -> std::expected<i64, std::error>` |
| `throw` / `try` / `catch` | 意外失败（构造失败、不变量被破坏）| ✅ | `throw(IOError{p});` … `catch(e: IOError) { }` |
| wasm `trap` | 编程错误（越界、除零、`unreachable`、间接调用签名不符）| ❌ **不可捕获** | VM 打印 trap 原因 + 逻辑栈，以码 `70` 退出 |
| `panic()` | 不可恢复（断言、OOM、栈溢出）| ❌ | 打印回溯后终止 |

四条要点：

1. **trap 不是异常**（对 v0.8 表述的更正）：wasm Core 的 trap 无法被 `catch`，
   这与 Java 的 `Error` 不同。它是"1:1 复刻 wasm"的硬代价，必须对用户讲清楚；
   需要可恢复的越界检查时用 `--checked-bounds` 插桩模式（§23.5，仅调试）。
2. **错误码体系**：所有诊断（编译期与运行期）都有稳定错误码，
   `E_SYN_*` / `E_SEM_*` / `E_LINK_*` / `E_IO_*` / `E_CONTRACT_*`；
   负向测试必须断言错误码与行列（§18.2）。
3. **异常跨越边界一律转 trap 或 `expected`**：C++ 异常进不了 wasm 帧（§9.4），
   脚本异常传出宿主时由 thunk 捕获并转 `std::expected`（§23.6）。
4. **第五条通道只存在于实现侧与测试侧：致命终止。** 上表四通道全部是脚本层面的「值」，
   绝不允许把宿主测试进程打死；而宿主自身不变量被破坏（C++ `assert`、`_STL_VERIFY`、purecall、
   `std::terminate`、访问冲突）时必须**立即退出**，码 `3`/`4`，绝不弹模态框（§18.7）。
   两者的边界很清楚：脚本的 trap / 异常能被测试**断言**（`CUPEL_CHECK_TRAP(...)`），
   宿主的致命只能被**观测**（退出码 + `fatal_trap.txt` 现场）。

---

## 11. C++23 特性使用清单（实现侧）

| 特性 | 用途 |
|---|---|
| `std::start_lifetime_as` | 在 std::byte 存储上隐式创建所有脚本对象（§4.1）|
| `std::byte` / `std::to_integer` | 堆/线性内存统一字节表示 |
| `std::span` / `std::span<const std::byte>` | 字节码、内存、栈的零拷贝视图 |
| `std::expected` | 编译器/VM 全链路错误返回；脚本侧 `expected` 的一级通道（§23.5）|
| `std::exception_ptr` / `std::rethrow_exception` | **仅宿主侧**：thunk 捕获 C++ 异常并转 `expected`（§23.6），脚本侧不暴露 |
| `std::jthread` / `stop_token` | M 线程池与 GC 线程的优雅关停 |
| `std::atomic`（含 wait/notify）| 写屏障 grey 队列、调度器；**futex 的宿主侧参考实现**（脚本侧用 wasm 原子指令，不用它）|
| `std::atomic_ref` | 把线性内存中的普通字节当作原子字访问（VM 内部原子指令实现）|
| `std::latch` / `std::barrier` / `std::counting_semaphore` | 作为脚本原语的**语义参考与测试对照**（不作为实现，脚本原语走 futex）|
| `std::hardware_destructive_interference_size` | 避免 GC 标记位、TLAB 指针的伪共享 |
| `std::memory_order` | 脚本内存序与宿主内存序的语义对齐基准 |
| `std::print/println` | 工具链输出 |
| `if consteval` / `constexpr` 更多 | LEB128/模块编码器编译期可测 |
| `std::mdspan`（可选）| 线性内存的二维视图 |
| Coroutines（**强制**，前端）| 对称协程 tokenizer/parser：`Task<T>` + `Generator<T>` + 分段 arena，支撑极深嵌套（§2.4.6）|
| Coroutines（可选，运行时）| netpoller 的 C++ 侧实现细节 |
| `std::flat_map`（可选）| 编译器符号表 |
| Deducing this | 运行时类层次实现 |

---

## 12. 编译器 lowering 流水线细节

> 前置说明：Lexer 与 Parser 全部手写（强约束见 §2.4），本节流水线自 AST 起。

```
AST
 │ 1. HIR 构造：cppfront 语义变换（参数修饰符展开、out/inout 展开、expression 化、
 │    作用域结束点 → 显式销毁点、move 的 definite-last-use 标注）
 ▼
HIR（有类型，仍是树）
 │ 2. 类型检查收尾 + GC 指针可达性分析（哪些类型含指针 → 屏障插桩决策表）
 │ 3. 局部变量分区：标量槽（wasm locals）vs 堆对象（线性内存/GC 堆）
 ▼
MIR（**SSA + CFG，非结构化**：三地址指令、显式 EH 边与清理边、显式 safepoint 指令）
 │ 4. 优化流水线（§26.2，迭代到不动点）
 ▼
优化后的 MIR
 │ 5. 结构化重建：CFG → block/loop/if/try_table（§26.1 第 3 条约束：不可约则回退变换）
 │ 6. 栈式发射 + 指令选择（i64→i32.wrap 等）+ 窥孔 + 超指令融合（§19.5）
 │ 7. 写屏障插桩（对 ptr-holding store 插入 §5.1 序列）
 │ 8. gcmap custom section 生成
 ▼
二进制发射器（LEB128 + section 顺序校验 + 自校验回读 + wasm-tools validate）
```

> **与 v0.9 的差异**：原流水线在"wasm IR（栈式伪指令）"里顺手做常量折叠与窥孔。
> 那是错的层级——栈式结构化字节码无法做跨块数据流，删不掉 `local.get/local.set` 往返，
> 也看不见跨块常量条件。现改为先到非结构化 SSA MIR 上做优化（§26），
> 优化完再结构化回 wasm。**优化器是必经环节，不是 optional。**

---

## 13. 里程碑

| 版本 | 交付 |
|---|---|
| v0.1 | **全手写** Lexer/Tokenizer + 递归下降/Pratt Parser（**对称协程形态**：`Task`/`Generator`/分段 `Arena`，§2.4.6；cpp2 文法核心子集，含 golden 测试、深度压测与依赖审计）→ 校验器 → 解释器，标量算术 + 函数 + 结构化控制流，单线程，bump 分配器 + start_lifetime_as，无 GC（泄漏式 arena）；**销毁与异常同步落地**（§22/§23：`operator=(move this)` 逆序析构、`try_table` 展开、`throw(x)`/`catch`/`rethrow()`）；**CLI 双形态**（`cupel x.cp2` 直跑 + `cupel` 进 REPL 基础版，§24）；本版只有 `-O0`（无 MIR 优化，§26 从 v0.2.5 起）；示例 `01`–`04` 全绿 |
| v0.1 前置（v0.0 骨架） | Git 仓库 + CMake(≥3.30) + `CMakePresets.json` + **C++20 模块骨架**（core/syntax/sema/wasm 空模块可编译）+ `import std;` 工具链实测 + 自研 `cupel.test` + **致命路径设施**（§18.7：零弹窗、`exit 3/4`、`fatal_trap.txt` 就地符号化，含子进程自测）+ `Tests/Unit/feature_map.tsv` 与 CI 门禁（§17、§18）|
| v0.2 | 聚合对象 + 堆 + 三色并发 GC（含混合屏障、gcmap）+ STW 统计上报；**`@managed` 与 finalizer 语义**（§22.6）；**REPL 声明重建**（会话模块 + 保留线性内存 + `:save`，§24.3）；示例 `05`–`07` 全绿 |
| v0.2.5 | **优化器 v1（§26）**：HIR→MIR（SSA+CFG）完整改造 + Pass 3/4/5/6/7/8/9（常量折叠、SCCP、死分支、GVN、DCE、无用变量、复制传播）+ 结构化重建 + `--opt-stats` / `--verify-ir` / `-O0/-O1/-O2` 三档；`opt/` 反证用例全套；差分测试（`-O0` vs `-O2` 逐字节一致）进 CI |
| v0.3 | **多线程地基（第一优先级，§6）**：G-M-P 调度器 + `go` + channel + GC assist；`thread::spawn/join/detach`（dedicated G + 独占 M）；futex（`memory.atomic.wait/notify`）+ `mutex` + `condition_variable` + `atomic<T>`；共享内存（shared 标志 + max）；`Tests/Unit/thread/` 全套 + TSAN 零告警 |
| v0.3.1 | 同步原语补全：`shared_mutex` / `semaphore` / `barrier` / `latch` / `once` / `atomic_ref` / `thread_local` 语义校验；`Sendable` 编译期检查；死锁检测（等待图）|
| v0.3.2 | 多线程 GC 加固：写屏障原子化、TLAB 根扫描、原子指针屏障、分批 STW；STW p99 < 1ms @ 32 线程达标；happens-before 竞争检测（可选）|
| v0.4 | unsafe 块 + 线性内存直通 + stdlib 主力容器 + **宿主互操作 Facade v1**（`HostModule` 注册自由函数/平凡类型/枚举，host→script 调用）；示例 `08`–`09` 全绿 |
| v0.5 | **互操作 v2**（非平凡类型 handle 表 + generation、属性/运算符、`gc::root`、阻塞调用 entersyscall）+ wasm import/export 跨模块链接 + wat 反汇编工具 + 与 wabt 互操作测试；示例 `10` 全绿（含宿主 target）|
| v0.6 | Baseline JIT |
| 横切验收（每版） | 生成物过 `wasm-tools validate`；**`-O0` 与 `-O2` 输出逐字节一致 + `--verify-ir` 无告警**（§26.6）；`ref/wasm-spec/test/core/` 相关用例通过；语法行为与 `ref/cppfront` 对齐（§15.3）；**性能比值不劣化超过 5%**（§19.3）；**已交付特性必须有对应 `docs/guide/` 章节**（§20.4）；**`asan` / `asan-strict` / `tsan` 三构建全绿**（§21.12）；**`examples/` 中标记为该版本覆盖的示例必须全绿且输出与注释一致**（§25.3）；**REPL 与文件模式输出逐字节一致**（§24.2）|

各版本性能门槛（对应 §19.3 阶段目标，**v0.6 前综合分必须 ≤ 1.00×**）：

| 版本 | 综合分（`t_cupel/t_wren` 几何平均）| 判定 |
|---|---|---|
| v0.2 | ≤ 3.5× | 允许（正确性优先）|
| v0.4 | ≤ 1.8× | 允许（优化进行中：v0.2.5 已有 DCE/复制传播，v0.4 加内联与标量替换）|
| v0.5 | ≤ 1.25× | 预警线（须给出收敛计划）|
| **v0.6** | **≤ 1.00×** | **硬性达标，否则视为项目失败（§19.1）** |
| v0.6（JIT 开） | ≤ 0.75× | 目标值 |

---

## 14. 端到端示例

### 脚本（.cp2）

```cpp2
main: () -> int = {
    fib: (n: int) -> int = {
        return if n < 2 { n } else { fib(n-1) + fib(n-2); };
    };
    std::println("fib(10) = {}", fib(10));
    return 0;
}
```

### lowering 后（wat 文本视图，即真实字节码）

```wat
(module
  (type $t0 (func (param i32) (result i32)))
  (type $t1 (func (result i32)))
  (func $fib (type $t0) (param $n i32) (result i32)
    (if (result i32) (i32.lt_s (local.get $n) (i32.const 2))
      (then (local.get $n))
      (else
        (i32.add
          (call $fib (i32.sub (local.get $n) (i32.const 1)))
          (call $fib (i32.sub (local.get $n) (i32.const 2)))))))
  (func $_start (type $t1) (result i32)
    ;; std::println 调用展开为运行时导入 + 格式化
    (call $import.println ...) (drop)
    (i32.const 0))
  (export "_start" (func $_start)))
```

该模块字节可被 `wasm-tools validate` 通过、可被 wabt 反汇编——**这是"1:1 复刻 wasm"的可验证验收标准**。

---

## 15. 施工参照基线（ref/ 强制对照清单）

> **本项目的实现不得凭记忆或常识完成**：语法以 cppfront 源码为准，字节码以 wasm-spec 为准。
> 参照材料已固定在 `ref/` 目录（索引见 `ref/INDEX.md`），本节把每个设计章节绑定到具体文件路径。

### 15.1 基线版本（锁定，变更需记录）

| 依赖 | commit | 日期 | 本地路径 |
|---|---|---|---|
| cppfront | `086c43d` | 2026-10-28 | `ref/cppfront/` |
| WebAssembly/spec | `d0b2e8d` | 2026-11-16 | `ref/wasm-spec/` |
| cppfront 官网渲染文档 | 2026-11 抓取 | — | `ref/cppfront-site.html` |
| **WebAssembly/threads（原子指令 + 共享内存提案）** | **待补** | — | `ref/wasm-threads/`（**v0.3 开工前必须补齐**，见 §16 风险 12）|

更新流程：`git -C ref/cppfront pull --depth 1` + `git -C ref/wasm-spec pull --depth 1`，
随后修订本表并在 §15.4 记录差异影响（新增指令、语法变更）。

### 15.2 设计章节 → 参照文件 对照表

| 设计章节 | 参照文件（相对 `ref/`） | 用法 |
|---|---|---|
| §2.1 核心语法 | `cppfront/docs/cpp2/declarations.md`、`expressions.md`、`functions.md`、`types.md`、`objects.md` | 逐条核对语法形态与语义说明，禁止自创写法 |
| §2.1 unsafe 隔离 | `cppfront/docs/cpp2/safety.md` | unsafe 边界规则的权威表述 |
| §2.2 文法（EBNF） | `cppfront/source/parse.h`（10995 行） | EBNF 由实现反推核对；每个产生式对应一个 `parse_*` 函数 |
| §2.4.2 tokenizer | `cppfront/source/lex.h`（2133 行） | token 类别、最长 munch、字面量扫描逐项对齐 |
| §2.4.3 parser | `cppfront/source/parse.h`，尤其 `expression(precedence)`（约 7573 行）| 优先级爬升表与结合性逐级对齐 |
| §2.5 语义检查 | `cppfront/source/sema.h`（2943 行） | 类型检查、参数修饰符、move/forward 语义 |
| §3.1 模块结构 | `wasm-spec/document/core/binary/modules.rst` | section 顺序、id、长度编码 |
| §3.1 LEB128 | `wasm-spec/document/core/binary/values.rst`、`appendix/` | 有无符号 LEB128 边界与冗余编码规则 |
| §3.2 指令集 | `wasm-spec/document/core/binary/instructions.rst` + `syntax/instructions.rst` | 每条指令的 opcode 与立即数编码 |
| §3.3 校验 | `wasm-spec/document/core/valid/*.rst`（instructions / modules / types / matching）| 类型栈校验规则逐条实现 |
| §7 解释器语义 | `wasm-spec/document/core/exec/*.rst`（numerics / instructions / runtime）| 数值边界（NaN、溢出、除零 trap）以本文件为准 |
| §7 行为仲裁 | `wasm-spec/interpreter/`（OCaml 参考解释器） | 与本文档不一致时以参考解释器输出为准 |
| §7 验收测试 | `wasm-spec/test/core/*.wast` | 直接接入 CI，跑官方一致性测试 |
| §11/§12 lowering | `cppfront/source/to_cpp1.h` | 参考其 AST 遍历与语义脱糖顺序 |
| §2.4.5 golden 测试 | `cppfront/regression-tests/` | 可作为语法回归用例素材（需裁剪为 cupel 子集）|
| §5 GC / §6 并发 | 无外部参照（自研，Go 论文为理论依据）| 见 §5 引用的 Go 1.8 混合屏障方案 |
| §6.4 原子指令 / 共享内存 | `wasm-threads/`（**待补**）；`wasm-spec/document/core/binary/instructions.rst` 中 0xFE 前缀部分若有收录则以其为准 | 原子指令 opcode、memarg 对齐规则、shared limits 编码 |
| §6.7 多线程 GC | 无外部参照（自研）；Go runtime `mgcmark.go` 设计思路 + `std::atomic` 语义 | 屏障原子化、TLAB 根、分批 STW |
| §22 销毁模型（RAII）| `cppfront/docs/cpp2/types.md`（`operator=` 三形态、`move this` 即析构、成员逆序销毁、`this: Base` 基类写法）、`metafunctions.md`（`@value` / `@interface` 生成什么）| **逐一对照**：cupel 的 `operator=(move this)` 必须是 cppfront 那个语义，不许自创 `~T()` |
| §22.7 没有 `defer` | `source/lex.h:1142-1161` 关键字表（无此项）、`docs/cpp2/types.md:39`（清理只有析构）| 核查结论与替代写法（作用域/已有 RAII 类型/自定义守卫）|
| §22.5/§22.6 GC 边界与 finalizer | 无外部参照（自研）| 三条不变式（§22.1）+ 五条 finalizer 约束（§22.6）即规范 |
| §23.2 异常语法 | `cppfront/docs/cpp2/functions.md`（`throw`/`try`/`catch` 一节）、`docs/cpp2/contracts.md`（post 在异常下不求值）、`source/parse.h:7014`（`throw` 必须带括号）| 语法零自创；`rethrow()` 是函数不是语法（§23.2）|
| §23.4 异常字节码 | `wasm-spec/document/core/syntax/instructions.rst`（`try_table`/`throw_ref`/`catch_all`）、`binary/modules.rst`（**tag section id 13**）、`valid/instructions.rst`、`exec/instructions.rst` | 编码与校验逐条实现；`ref/wasm-spec` **已含**该提案（与 threads 不同，无缺口）|
| §24 CLI / REPL | 无外部参照（自研）| 单一执行路径（§24.2）与三路等价测试是唯一验收口径 |
| §25 示例语料 | `cppfront/regression-tests/`、`cppfront/example/`（若有）作为写法风格参照 | 语法写法不许自创；示例输出由我们自己定 |

### 15.3 施工纪律（硬规则）

1. **逐条对照**：实现任一指令/section/校验规则前，必须先打开对应 `.rst` 原文，代码注释标注
   `// spec: binary/instructions.rst §i32.load`，便于回溯。
2. **不得"差不多"**：字节码编码错一个字节就等于不兼容；任何"看起来等价"的简化必须经过
   `wasm-tools validate` + 官方 `.wast` 测试双重验证。
3. **语法零自创**：脚本侧任何新语法糖都要先确认 cppfront 是否有对应写法；没有则进 §16 讨论，
   不得由实现者临时决定。
4. **验收门槛**：v0.5 前必须做到 —— ① 生成的 `.wasm` 通过 `wasm-tools validate`；
   ② 通过 `ref/wasm-spec/test/core/` 中与已实现指令集相关用例；③ cupel 源码解析结果与
   cppfront 对同一文件的 AST 结构（脱糖后）语义等价。
5. **参照即依赖**：`ref/` 目录纳入版本控制（或记录 commit 于 CI 自动拉取），
   禁止在 `ref/` 内做业务修改。
6. **工程规范即门槛**：实现代码必须落在 `modules/` 的对应功能模块（§17.2），标准库一律 `import std;`；
   特性 PR 必须附 `Tests/Unit/` 用例并更新 `feature_map.tsv`（§18.5）。

### 15.4 差异登记表（施工中发现偏差时填写）

| 日期 | 参照文件 | 章节/行 | 偏差描述 | 决策 |
|---|---|---|---|---|
| 2026-11-18 | — | §18.7 | 致命设施落在 `modules/cupel.core.fatal.cppm`，设计稿写在 `Tests/support/cupel.test.fatal.cppm` | 工具侧同样会触发 CRT 弹窗（实测 `std::array::operator[]` 越界把 `cupel.exe` 弹框挂死），设施必须产品侧可用；`cupel.test` 与全部 `tools/*.cpp` 都 import 同一模块，测试侧行为不变 |
| 2026-11-18 | — | §18.7.8 | 新增 `Tests/support/cupel.test.child.cppm`（子进程夹具） | 平台头只许出现在全局模块片段（§17.5），把 `CreateProcess`/`fork` 关进支持模块，测试 TU 只见 std 类型 API |
| 2026-11-18 | — | §18.4 | `cupel.test` 落在 `Tests/support/` 而非 `modules/` | 测试框架不是产品域：放 `modules/` 会被 `check_deps` 算进依赖图，也会诱使业务代码依赖它 |
| 2026-11-19 | wasm-spec `valid/instructions.rst`（`try_table`） | §23.4 | 校验器对 `try_table` 采用「body 终点按 bt 检查 + catch 分支按目标标签 bt 补形」，不逐条重建 catch 分支的类型栈 | 单遍类型栈校验器无法表达「catch 是一个额外入口」；lowering 生成的形态是 body 以 `br` 跳出、catch 落点为目标 block 的 end，补形等价于规范的多入口规则。代价：body 内部若在 `br` 之前留下多余值不会被发现（lowering 已保证栈平衡） |
| 2026-11-19 | — | §23.4 | v0.1 的展开保护是**函数级**（有清理责任且可能抛的函数整体套 `catch_all_ref`），不是设计稿示例的「按作用域嵌套」 | 按作用域嵌套需要 lowering 精确知道每个作用域的清理边界与 catch 目标深度，先把语义跑通（正确性优先）；优化到作用域粒度列入 §26 的 HIR→MIR 阶段，代码体积代价登记在 §23.7 的 +8–15% 预算内 |
| 2026-11-20 | — | §23.2 | `throw` 的用户类型载荷落地为**按值装箱**：`alloc` 出 `size` 字节、成员逐个拷进箱子，tag 参数是箱地址（i32）；`catch(e: T)` 从箱里拷回本地对象槽 | 用户类型是帧内引用语义，不能直接进 tag 参数；装箱后 `throw(ParseError{...})` 与标量载荷共用同一条编解码/校验路径（tag 参数只有 `i32` 一种形态）。箱子不回收，与 expected 同策略（见下行） |
| 2026-11-20 | — | §23.5 | `std::expected<T,E>` 落地为**宿主堆上的 24 字节箱子**（`{flag, value, error}`），脚本侧只持有 i32 句柄，箱子不回收 | wasm MVP 只有单返回值，按值返回聚合要么 sret、要么装箱。装箱让 expected 退化成标量句柄，`return`/赋值/传参/`has_value()` 全部复用既有标量通路，不必引入 sret ABI。回收交给 §17.2 的 `cupel.gc` 域；在此之前 expected 箱子与异常箱子的生命周期等于进程 |
| 2026-11-20 | — | §23.1 | `catch(e: T)` 按 **tag 精确匹配**，不做隐式转换（`throw(42)` 是 i32 tag，`catch(e: i64)` 接不到） | tag 是静态分配的类型标识，抛出方无法枚举接收方的可转换类型；cpp2 的「按第一个可转换类型匹配」在 1:1 wasm 字节码上无法表达。已在 `Tests/Unit/lang/exception_test.cpp` 注明：catch 的类型必须与抛出表达式同一静态类型 |
| 2026-11-20 | — | §2.4 | `as` 转换失败（`"abc" as i64`）走**运行时错误**，不进可捕获异常通道 | v0.1 的 `as` 只允许「标量↔标量」与「string→整数」，失败即契约违反（与 `trap` 同级）；要可恢复请用 `std::expected`。这是 §23.5 四通道分工的直接结果：`as` 本身不是错误通道 |
| 2026-11-20 | — | §15.4 | 按值返回**用户类型**走 sret：参数列表末尾追加一个隐藏的 `i32`（返回地址），函数本身的 wasm 返回值是 `void`；调用点是 `x := f()` 时把 `x` 的存储直接交给 `f`（NRVO），其它位置退回一个帧内临时槽 | wasm MVP 只有一个返回值，聚合按值返回只能靠"调用者提供目的地址"。隐藏形参放**末尾**而不是最前：既不影响"`this` 必须是第一个参数"的判定，也不打乱既有形参的槽号（槽号 = 形参下标，callee 与调用点天然一致）。`expected<T,E>` 不走这条路（它本来就是 i32 句柄） |
| 2026-11-20 | — | §8 | `std::vector<T>` 落地为**帧内 `{ptr,len,cap}` 三格（12 字节）+ 宿主堆上的元素块**；扩容翻倍、`alloc` + `mem_copy` 搬旧元素，逐元素的拷贝构造/析构是**生成的 wasm 代码**（宿主不认识用户类型） | 元素构造/析构必须能被观测（`04_value_types` 的 `ctor_count == dtor_count`），所以不能交给宿主。v0.1 只支持用户类型元素（标量元素随 §17.2 的 `cupel.stdlib` 交付，`push_back` 会报 `E_LOW_0300`）；容器不缩容、不归还内存——等 `cupel.gc` |
| 2026-11-20 | — | §22.7 | 表达式位置的**临时对象**（`f(T{...})`、`xs.push_back(T())`）生命周期**跟随所在作用域**，而不是"语句结束就析构" | 语句级临时析构需要在每条语句后插一段析构序列，而 cpp2 的表达式是值导向的（一个语句可能产生多个临时）。作用域级已经能保证"构造数 == 析构数"这条可观测不变量；语句级收紧留给 §22 的正式生命周期分析 |
| 2026-11-20 | — | §25.3 | `CUPEL_EXAMPLES` 扩到 `01,02,03,04`（04 全绿） | 04 依赖的两件事同批交付：sret ABI（`make_vec`）与容器运行时（`std::vector<Tracked>`） |
| 2026-11-20 | — | §18.5 | 新增调试开关 `CUPEL_DUMP_ON_ERROR=1`：自校验失败时把（非法）产物以 wat 打到 stdout | "pc=N 栈不符"这类消息没有上下文无法定位；有了转储就能直接看到生成的指令序列。默认关闭，不改变正常路径行为 |
| 2026-11-20 | — | §2.1 | `this: Base` 这条成员声明**占 4 字节对象头**（vptr），派生类成员从 offset 4 之后排；此前只登记基类关系、不占位，导致首个成员与 vptr 抢 offset 0（表现为「构造完字段，虚派发读到的是字段位模式」）| vptr 必须固定在 offset 0，这是 `@interface` 派发的前提；基类子对象在本模型里没有独立数据（接口禁止数据成员），所以「继承」= 共享同一份 vptr。已有 `Tests/Unit/lang/interface_test.cpp` 覆盖 |
| 2026-11-20 | — | §22 | `std::unique_ptr<T>` 落地为**帧内一格 i32**：声明位置是「格」（析构负责清空），表达式位置是「值」（指针本身，`p->m` 直接取该指针作 `this`）。`std::make_unique<T>(a...)` = `alloc` + 零初始化 + 写 vptr + 成员默认值 + 构造函数，返回指针| 与 `std::vector<T>` 同构（帧内固定存储 + 宿主堆放本体），但语义是**值**而不是「对象地址」：把 `unique_ptr` 当对象地址会让 `push_back` 把对象头当指针搬（实测踩过）。拷贝被 `assignable` 拒绝（move-only），只有「派生 → 基类」上转放行 |
| 2026-11-20 | — | §22.7 | `delete`（`unique_ptr` 析构）**只跑析构，不把存储还给分配器**：线性堆是单调 bump 分配器，从不复用 | 析构语义（资源释放、计数平衡）已经完整且可观测（`05_interfaces` 打印 `destroyed = 2`）；回收要等 §5 的 GC 域或 §17.2 的 `cupel.stdlib` 分配器。这是「无 GC 的多态」在 v0.1 的诚实边界 |
| 2026-11-20 | — | §2.4 | 嵌套泛型实参的收尾 `>>` 由**语法层**把一个 `shr` 记号就地拆成两个 `>`；词法层仍产单个右移记号 | 词法不感知模板上下文（与 cppfront 的 scanner 一致），拆在语法层能让「`a >> b` 右移」与「`vector<vector<T>>` 收尾」共存，不必在词法里做上下文回退；`looks_like_type_start` 的配平扫描同步按 `shr` 减 2 层 |
| 2026-11-20 | — | §2.1 | `for range do (i) { }` 的循环变量是**元素引用**（每轮把元素地址写进它的槽），不参与析构；v0.1 只接受 `std::vector<T>`（范围表达式，`0 ..< n` 随 §26.3 的优化用例再补）| 引用绑定让 `for xs do (s) { sum += s->area(); }` 不产生拷贝、不产生多余的 ctor/dtor 计数（否则 `05` 的 `destroyed = 2` 会变成 4）。迭代期间不改容器，所以下标法安全，不必引入迭代器失效规则 |
| 2026-11-20 | — | §2.2 | 子类型：`assignable(接口, 派生)` 为真（`in s: Shape` 可以收 `Circle`），而 `assignable(具体类, 派生)` 为假 | 接口只有 vptr、没有数据成员，「切成基类」在这个模型里不丢任何东西（实现上也确实只传地址）；具体类作基类会真的切片，必须显式转换 —— 与其给出一个假的可转换性，不如拒绝 |
| 2026-11-20 | — | §15.4 | wat 转储补齐三类可观测信息：访存指令的静态 `offset=`、`table`/`elem` 段（槽 → funcidx）、以及**存在方法表时**数据段头部 8 个 u32 | 「字段错位」「槽号错位」这类降级期 bug，只看指令序列里裸的 `i32.load` 根本读不出来。数据段头部只在有方法表时打印，避免把普通模块的 golden 快照全部搅动 |
| 2026-11-20 | — | §18.5 | `CUPEL_EXAMPLES` 扩到 `01,02,03,04,05`（05 全绿）| 05 依赖的三件事同批交付：`@interface` 方法表与 `call_indirect` 派发、`std::unique_ptr` 虚析构、范围 for；示例同时把「虚析构确实跑了」变成可执行断言（末尾 `destroyed = 2`） |
| 2026-11-20 | — | §2.1 | 契约落地为 `pre(条件)` / `post(条件)` / `post(r: 条件)` 三种形态：pre 在体前求值；post 在每条 return 路径检查（值 tee 进 r 的槽）；违反 = 打印 `contract pre/post violated: <名>` + 陷阱 | 「可恢复（抛 ContractViolation）」的完整形态需要异常载荷与运行时策略配置（§17.2），v0.1 的可观测行为是「消息 + 陷阱」，示例与测试都按此断言。异常退出不查 post：异常走 throw_ref 直接穿越，天然到不了检查点 |
| 2026-11-20 | — | §2.1 | 无捕获 lambda 以 **λ-lifting** 落地：语法层把 `[](params) -> T = {...}` 造成合成函数 `_lambda_N`（挂在外层函数的子声明里，后序登记——内层先拿到 FuncInfo），表达式处留一个函数名节点 | 捕获列表（`[&]`/`[=]`）需要闭包环境，随 §17.2 交付；无捕获 = 函数指针语义，零开销。`sort` 的比较器校验因此要求 lambda 已分析：collect_functions_in 改为后序 |
| 2026-11-20 | — | §8 | `vector.sort(cmp)` 以标量元素冒泡排序交付（O(n²) 是 v0.1 的诚实边界）；比较器必须 `(T, T) -> bool`，语义「x 应排在 y 之前」，升序写 `x < y` | 用户类型元素的比较需要 `<=>` 与元素交换的拷贝/移动语义（§26.3 ranges 里程碑一起做）；O(n log n) 的实现同样推迟到那时 |
| 2026-11-20 | — | §8 | vector 元素宽度定版：用户类型取 sizeof；64 位标量 8 字节、其余 4 字节（bool 按 4）；push_back 的标量元素**在写入处求值**（64 位值进不了 i32 暂存槽）| 曾把 i64 元素值存进 i32 局部，栈校验当场抓住——顺带把「额外局部按真实类型声明」定版（此前所有 scratch 一律 i32）|
| 2026-11-20 | — | §18.5 | `CUPEL_EXAMPLES` 扩到 `01,02,03,04,05,06`（06 全绿）| 06 交付三件事：契约（pre/post/r 绑定）、无捕获 lambda + sort、标量容器 + 两种 for。原稿里的 `std::map` / `std::pair` / `std::fs::File.read_all` / `split_whitespace` 依赖字符串元素与文件读运行时，随 §17.2 的 cupel.stdlib 域交付（示例已按可实现子集重写，特性表如实登记 vector 子集） |
| 2026-11-20 | — | §5.3 | `@managed` 的 GC 根集合在 v0.2 是**保守扫描**（全局/局部/操作数栈里任何等于对象载荷偏移的 32 位值都当引用），不是 §5.3 的精确 gcmap | 精确 gcmap 需要每个函数每个槽的「是否句柄」位图，那要 HIR 类型信息（§26 的第一步）。保守扫描在本项目里是**安全**的（只会少回收、不会错回收），代价是「假根」：句柄离开作用域时必须显式清零（lowering 已对托管声明与构造暂存槽插桩），否则对象永远可达。已用 `gc_test` 的「环回收」用例把这条约束钉住 |
| 2026-11-20 | — | §4.2 | 托管对象头是 **16 字节** `{size, mark, finalizer, reserved}`，载荷 8 字节对齐；句柄 = 载荷偏移（不是对象头偏移） | 句柄直接可与既有对象模型（帧内地址、`this` 指针、成员偏移）复用同一套算术；对象头只在回收期被读取，脚本侧永远看不到。`finalizer` 存 wasm 函数索引，0 表示没有 |
| 2026-11-20 | — | §6.7 | finalizer 在**安全点**执行（解释器主循环顶部压一个普通调用帧），不重入 `exec`；带 finalizer 的对象分两轮回收：本轮排队、等 finalizer 返回后才释放 | 重入 `exec` 会让外层持有的 `frames_` 引用失效（解释器状态只有一套）。两轮回收保证 finalizer 运行期间对象内存不会被复用，同时不必引入「finalizer 线程」 |
| 2026-11-20 | — | §5.2 | GC 自动触发阈值固定 64 KiB（`Vm::gc_threshold_`），不是 §5.2 的「上次存活 × GOGC」自适应 | 自适应需要稳定的存活量统计与调参数据；v0.2 的目标是「不手动调也能收敛」，固定阈值已经满足（`gc_test` 的压力用例覆盖 2 万次分配）。自适应随 §6.7 的多线程 GC 一起做 |
| 2026-11-20 | — | §8 | `gc::stats()` 落地为四个独立查询 `gc::collect()` / `live_bytes()` / `total_bytes()` / `num_collections()`，而不是返回聚合体 | 导入 ABI 只有标量返回值，聚合要么装箱要么新增类型系统支持；四个查询在示例里读起来更直接（`(gc::live_bytes())$`），也避免「stats 对象的生命周期」这类无谓问题 |
| 2026-11-20 | — | §18.5 | `CUPEL_EXAMPLES` 扩到 `01,02,03,04,05,06,07`（07 全绿）| 07 交付 `@managed` + 标记-清除 + finalizer + `gc::` 统计；原稿里的 `std::optional<Node>` / `std::vector<Node>` 成员改写成「托管句柄成员 + 显式 `link(p, c)`」——句柄成员本身就是可空引用（0 = 空），容器存句柄要等「托管元素容器」这一步（与 vector 的字符串元素同批，§17.2） |
| 2026-11-21 | — | §6.6 | v0.3 的执行体是**确定性顺序调度**：`thread::spawn` 与 `go f(args)` 都在调用点进入新执行体并**当场跑完**（`join` 因此是 no-op），`cv.wait` 谓词为假即陷阱。语言表面（`shared`/`thread_local`/`atomic`/`mutex`/锁守卫/`condition_variable`/`chan`）已完整可用 | G-M-P 调度 + futex 唤醒是独立的一大块工程（§6.5/§6.6），没有它就只能顺序执行；先把语言表面交付，脚本才可写可测，执行体后续替换**不改变语言表面**。副作用是示例/测试的断言比真并发**更强**（没有竞态也能过），代价是"交错"这件事没有被覆盖——TSAN/竞争用例随真调度器补 |
| 2026-11-21 | — | §6.3 | 未标 `shared` 的全局在 `thread_begin` 被重置为初值、`thread_end` 按令牌恢复（快照栈，支持嵌套 spawn）；`shared` 全局名单进自定义节 `cupel.threads` | wasm global 本身是实例私有，而 v0.3 只有一个实例（顺序执行体），所以「每线程一份」由 VM 显式保存/恢复模拟；名单进自定义节是因为 `Global` 段没有「共享标志」位可用，而 VM 需要静态知道哪些不能重置 |
| 2026-11-21 | — | §6.3 | `chan<T>` 落地为**宿主侧句柄 + C++ `deque`**，不是 §6.4 的「线性内存环形缓冲 + futex 唤醒」 | 环形缓冲与等待队列的唯一意义是「能挂起的一方在 futex 上排队」，而 v0.3 不允许挂起（见上一行），此时环形缓冲只是把 deque 用 wasm 指令重写一遍。句柄语义（4 字节、引用类型、可跨执行体传递）与设计稿一致，换成环形缓冲时只有 VM 内部变化 |
| 2026-11-21 | — | §2.4.6-D | `<-` 的绑定力实际是 `{kAssignBp+1, kAssignBp+2}`（**高于**赋值、低于 `||`），不是草案写的「低于赋值、高于比较」 | 草案那句话在自身上就不自洽（赋值是最低档，比它还低就只能低于全表）。落地口径按实际需要选：`ch <- v + 1` 要吃下右侧算术，`v := <-ch` 要吃前缀形态，两者都成立的最简选择是「略高于赋值、左结合」。`<-` 的结果不是左值，放进赋值右侧本身也没有意义 |
| 2026-11-21 | — | §6.3 | 草案的 `v <- ch`（**后缀**接收）不实现：`<-` 只有「左侧是通道 = 发送」与「前缀 = 接收」两个方向；`v <- ch` 报 `E_SEMA_0201` 并提示改写成 `v := <-ch` | 一条运算符两个方向已经需要类型判定（哪一侧是 `chan<T>`），再让「右侧是通道」也成立，`ch1 <- ch2` 的语义就没法就地解释（到底是发还是收？）。前缀接收同时给了 `select` 分支所需的「只有通道」的形态，表达力没损失 |
| 2026-11-21 | — | §6.3 | 通道只支持**带缓冲**（`cap > 0`）：`chan<T>(0)` 报运行时错误；发送满、接收空且未关闭同样是运行时错误（消息里写明原因与建议） | 无缓冲通道的语义就是「发送方与接收方在同一时刻会合」，没有可挂起的调度器时它必然死锁。与其静默丢值/静默返回零值，不如把「这里需要调度器」直接说出来——五条边界（容量 0 / 满 / 空 / 已关闭再发 / 未 close 就想排空）都有对应测试 |
| 2026-11-21 | — | §6.4 | 通道元素槽固定 **8 字节**，元素类型限整数与 `bool`（`chan<std::string>` 报 `E_LOW_0300`） | 导入 ABI 只有标量返回值，槽必须定宽，否则每次收发都要多带一个宽度参数——等于把类型信息搬到运行期。句柄元素（`chan<vector<T>>`）要等「可发送性（Sendable）检查」与容器元素的托管化（§17.2） |
| 2026-11-21 | — | §6.3 | `select` 语义定为**按书写顺序取第一个就绪分支**（不是随机），`case` 体必须写成块 `{ ... }`，`default` 写在哪一行都最后发射；都不就绪且无 `default` 时打印原因并陷阱 | 随机就绪选择的前提是「有多个执行体真的在跑」，v0.3 顺序执行体下随机化只会让输出不可复现、把示例门禁变成掷骰子。`{ }` 是本项目一贯的体形态（`if`/`while`/`for` 都要块），只有 `select` 破例会让「体在哪结束」重新变成缩进问题 |
| 2026-11-21 | — | §18.5 | `CUPEL_EXAMPLES` 从 CACHE 变量改为**普通变量** | 用 CACHE 时第一次 configure 的值会被永久记住：实测 `build/CMakeCache.txt` 里一直停着 `CUPEL_EXAMPLES=01,02`，而 `Tests/CMakeLists.txt` 的默认值早已写到 `08`——也就是说 03–08 的示例门禁**从来没在 ctest 里跑过**，ctest 却是全绿。默认值现在只有一处事实来源 |
| 2026-11-21 | — | §18.5 | `CUPEL_EXAMPLES` 扩到 `01..09`（09 全绿）| 09 交付 `chan<T>` + `<-` + `close` + `for ch do` + `select` + `go`；示例输出在确定性执行体下完全可复现，因此仍按「逐字节比对」入档（08 仍走「以断言为准」）|
| 2026-11-21 | — | §9.2 | 注册入口从宏 `CUPEL_HOST_MODULE(name, m) { ... }` 改成 `struct name { static void register_into(HostRegistry&); }` | **C++20 模块不导出宏**：宏在模块接口单元的 TU 内有效，import 方（宿主程序）看不到它。要让它工作只有一条路——宿主 `#include` 一个头文件，而这恰好违背 §9.2「宿主侧唯一入口、禁止 include 本项目头」。换成带静态成员函数的类型后，`m.register_module<host_demo>()` 的调用形态与设计稿完全一致，宏里那个 `m` 由 `ModuleBuilder` 实例承担 |
| 2026-11-21 | — | §9.2 | v1 只落地**自由函数 + 常量 + 标量参数**（`bool`/`int`/`long long`/`double`）；宿主类型（class/struct 实例）、枚举、属性、宿主 → 脚本回调随 §9.3/§9.6 的 handle 路径交付 | 类型实例跨边界需要「宿主对象在脚本侧的生命期由谁负责」的答案，那是 §9.3/§9.6 handle + GC 根登记的整套机制；先把"能证明安全"的那部分（标量、值语义、无别名）交付，脚本才能开始调用宿主，而后续扩展不改变已交付的语言表面 |
| 2026-11-21 | — | §9.4 | 新增错误号段 `E_LINK_05xx`，首个成员 `E_LINK_0500 = link_missing_host`：编译期带注册表（`import cpp.<mod>` 能过）、执行期没 `bind_host` → 链接错误 | 「宿主没接这一棒」既不是脚本写错（`E_SEMA_02xx`），也不是解释器坏（`E_RT_04xx`）。混进 `E_RT_04xx` 会把人的注意力引向脚本，而正确修法在宿主的 `register_into` 里。前缀即判据：`cupel` 模块缺失是 `E_RT_0404`，`cpp.<mod>` 缺失是 `E_LINK_0500` |
| 2026-11-21 | — | §9.5 | 伞模块 `cupel` **不转出口** `std`：宿主程序要自己写一次 `import std;` | 转出口会让「谁提供了 `std::`」变成两处事实来源，且与 §17.2 第 5 条「伞模块只做转发」的定位冲突。代价是宿主多一行 import——实测漏写时的报错是 `error C2039: "sqrt": 不是 "std" 的成员`，可读性可以接受 |
| 2026-11-21 | — | §25.3 | 示例门禁新增 `docexec --host=<名字>`：10_interop 这类脚本 `import` 了 `cpp.*`，进程内解释器没有注册表，由工具自己绑一份示例宿主；宿主程序本体另有一条门禁 `cupel_host_demo`（`ctest -L examples`） | 起子进程抓 stdout 需要 `popen`/`_spawnv`，而 CRT 这几个入口只能从系统头拿，`tools/*.cpp` 不是模块单元开不了全局模块片段（§17.5 的 include 禁令）。在进程内绑注册表既不破门禁也不破 include 规则；判据仍是**同一套「期望输出」逐字节比对**，没有为 10 放宽标准 |
| 2026-11-21 | — | §9.2 | 宿主函数实参在降级点**按形参宽度显式转换**（`i32 → f64` 插 `f64_convert_i32_s` 等），不是"按值硬塞" | 语义层允许 `assignable` 的隐式转换（`host_demo::sqrt(4)` 合法），降级侧若原样上栈就会与 import 签名不符，产物在加载期被校验打回——那等于"编译通过、装载失败"，比在降级点插一条转换指令难查得多 |
| 2026-11-21 | — | §3.2 | `rt_index_` 的初值必须是 `kNoImport`（0xFFFFFFFF），不能是 0；同时"导入是否需要"的预扫描必须穷尽（新增 `throw` 用户类型载荷 → `alloc`） | 这是两条**同源**的静默错位：0 是合法 funcidx（`print_str`），于是"没预扫描到的导入"会安静地调到别的函数，产物在几十行之外报一句"栈类型不符"，根因与症状隔着一整个函数。填满 `kNoImport` 后，同一种漏登记当场变成一条可读的内部错误；预扫描补齐后，"throw 用户类型 / 函数返回用户类型当实参"这两条路径才真正跑通（回归见 EXC-PAYLOAD-001 / VAL-SRET-002） |

---

## 16. 风险与开放问题

1. **cppfront 语义 ≠ wasm 语义的剩余缺口**：v0.9 之后，**析构与异常已不再是缺口**——
   析构是 lowering 生成的逐层清理（§22），异常走 wasm exception-handling（`try_table`/`tag`，§23.4，
   `ref/wasm-spec` 主分支已含该提案）。真正装不进字节码的是**编译期部分**：
   模板/概念/元函数（`@value`、`@interface` 等）在 sema 阶段展开完毕，运行时不可见；
   以及 C++ 的 RTTI/`dynamic_cast` 语义（cupel 用 `is`/`as` 的显式标签替代）。
   策略：v0.x 目标仍是"Cpp2 结构化子集"，但**子集的边界从"运行时语义"移到了"编译期特性"**。
2. **GC 指针与 unsafe 指针共存**：unsafe 指针逃逸进 GC 堆需要 pinned 机制，性能与安全需权衡。
3. **wasm32 上限**：4GiB 指针空间是硬上限（若要 64 位需 memory64 扩展，不再"1:1 Core"）。
4. **混合写屏障的字节码开销**：插桩会增大 Code section 体积约 10–25%；JIT 阶段可快速内联屏障。
5. **start_lifetime_as 编译器支持**：需 MSVC 19.34+/GCC 14+/Clang 17+；需要polyfill 备选
   （`std::launder` + union 技巧，但会失去部分 UB 消除保证）。
6. **全手写前端的成本**（§2.4）：文法每变更一处需同步修改 parser 函数与 golden 测试；
   缓解手段——EBNF 产生式与 parser 函数一一对应并注释回链、CI 依赖白名单强制执行禁止清单。
7. **互操作边界是最大缺陷源**（§9）：handle 悬垂、未 root 的脚本对象、C++ 异常穿越 wasm 帧
   都是难查的崩溃；缓解手段——generation 校验、调试构建强制 `CUPEL_GC_STRESS`、
   thunk 全量 `noexcept` + 单测覆盖每个注册类型的生命周期。
8. **C++23 无静态反射**：`m.class_<T>()` 无法自动枚举成员，必须逐个 `.field<>` 手工登记；
   缓解手段——登记遗漏由调试期字段图校验（GC 扫描到未登记指针即断言）兜底。
9. **`import std;` 与 C++20 模块的工程成熟度**（§17.5）：编译器/CMake 对 std 模块支持仍在演进，
   版本门槛高（MSVC 19.40+/CMake 3.30+）；缓解手段——v0.0 阶段先做工具链实测再锁定基线，
   支持矩阵不达标平台直接排除而非降级写法。
10. **模块化对增量构建的影响**：BMI 依赖使构建调度更敏感，全量构建可能变慢；
    缓解手段——按模块切 target + ccache/sccache + 预编译 std 模块复用，CI 使用 Ninja。
11. **多线程是本项目最大风险面（§6）**：
    - 数据竞争仍是 UB，类型系统只能挡住常见情况 → 依赖 `guarded_by` + 竞争检测 + TSAN 三重防线；
    - 多线程 GC 的暂停预算与线程数正相关，线程数暴涨（>128）需分批 STW，可能牺牲吞吐换暂停；
    - `thread` 与 G-M-P 共存容易实现成两套调度器（架构腐化风险）→ 强制"thread 就是 dedicated G"这一不变式；
    - `thread_local` 依赖 per-instance global，若未来引入多实例共享 global（wasm 后续提案）需重新审视。
12. **threads 提案的参照缺口**：`ref/wasm-spec` 主仓库当前未包含 threads 章节，
    需补 `https://github.com/WebAssembly/threads`（原子指令与共享内存的权威文本），
    否则 §6.4 的编码表只能凭记忆实现——这是硬性阻塞项，v0.3 开工前必须补齐。
13. **协程前端的三类风险**（§2.4.6）：①调试器对协程帧链支持参差（断点/栈回溯可能不完整，
    需自建"逻辑栈"打印，把协程链还原成源码级调用栈）；②`-O2` 下 inlining 可能改变帧布局，
    arena 归还的 LIFO 假设需在 Debug/Release 双配置跑同一套泄漏测试；③深嵌套解析会给
    不可信输入打开内存放大面（1 字节 `(` = 1 帧），已有深度/内存双预算兜底，
    但预算值需按真实脚本压测标定，不能拍脑袋。
14. **ASan 在自研堆上的失效面（§21）**：默认 ASan 对 slab/bump 分配器、线性内存、协程帧
   三处**完全不可见**——所有 UAF 都发生在同一个合法 `malloc` 块内部，"跑过 ASan 没报"
   在该前提下零信息量。缓解手段——分配器强制实现 `Poisonable`、per-object poison + quarantine
   延迟重用、以及 §21.10 第 9 条「故意注释一条写屏障必须 100% 崩溃」作为检测有效性自证。
   残余风险：①poison 与 quarantine 带来 2–3× 时间/内存开销，故**检测构建与 §19 基准构建
   必须物理分离**，混用会得出错误性能结论；②读到未初始化内存 ASan 不报，需 MSan（暂列 v0.6 后）；
   ③数据竞争型 UAF 只能靠 TSAN，单一工具绿灯不构成 0 UAF 结论。
15. **RAII 与 GC 的边界误用**（§22.5）：把资源类型（fd/socket/锁）放进 `@managed` 对象，
    等于把"确定释放"换成"某次 GC 之后"，但代码语法上完全合法，评审很难靠肉眼抓住。
    缓解手段——编译期禁止该组合（默认报错），逃生通道必须写 `@deferred_release`，
    并把它做成 ``tools/gate/deferred_release_count`` 的**趋势指标**（数量只许降不许升）。
16. **wasm EH 提案的工具链支持面**（§23.4）：`try_table` / `catch_all_ref` / `throw_ref` 在
    wabt、wasm-tools、各浏览器引擎里的落地版本不一致，可能出现"我们能生成、校验器不认"。
    缓解手段——`ref/` 基线锁定 commit（§15.1）、CI 里对同一产物跑两个校验器、
    不支持时 `cupelc` **显式报错退出而不是降级**（两套销毁语义比不支持更糟）。
17. **REPL 状态保持的三类坑**（§24.3）：data 段覆盖活堆、mutable globals 被重置、
    重建成本随会话线性增长。前两个已在设计里给出解（增量写 data / globals 快照），
    第三个在 v0.2 之前会表现为"长会话每次输入都变慢"，需在 v0.3 用增量重建收敛。
    残余风险：REPL 的"重建实例"路径与文件模式路径不同，可能只在这一条路径上暴露 bug——
    因此 §24.2 的**三路输出逐字节一致**测试是硬门禁，不是 nice-to-have。
18. **优化器误编译**（§26）：优化是"把程序改写成另一个程序"，错了就是静默错结果，
    比崩溃更危险（崩溃至少有人报告）。三类高危点——① 在 RAII 下删掉有副作用的析构（§26.4-1）；
    ② 删掉 safepoint 导致 GC 永不 STW（表现为偶发卡死，只在并发压力下复现，§26.4-3）；
    ③ 结构化重建把 `try_table` 边界搞错（校验能过、语义变了）。缓解手段——
    差分测试（`-O0` vs `-O2` 逐字节一致）+ 每 pass 后 `--verify-ir` + 六条反证用例 +
    产物十六进制快照；**任何优化改动必须在 PR 里贴 `--opt-stats` 前后对比**。
    另有一条纪律：优化器不允许"为了跑分"开特例（§19.6 已禁基准特化，此处同样适用）。
19. **示例与实现的漂移**（§25）：当 `examples/` 成为规范后，最容易发生的是
    "实现改了语义、示例没改、但示例仍然能跑"（只是输出变了）。缓解手段——
    输出比对（`tools/docexec`）+ 双向特性回链（§25.3 门禁 3），
    且示例改动必须在 PR 描述里写明"是修示例还是修语义"。
20. **致命路径被模态框拦住，自动化静默失效**（§18.7）：四个来源都会弹窗并挂住进程——
    ① MSVC Debug CRT 的 `_CrtDbgReport`（`assert`/`_STL_VERIFY`/越界）；② `abort()` 默认触发的
    WER `ReportFault`；③ 符号服务器要凭据或找不到 pdb 时的提示；④ 无调试器时的 `__debugbreak`。
    表现不是"失败"而是"挂死"：CI 一路挂到超时，本地要人手点一次才能继续，测试等于不可自动化。
    缓解手段——七条路径全部接管（§18.7.3）、`SYMOPT_NO_PROMPTS`、清 `_CALL_REPORTFAULT`，
    并用**子进程自测**证明"5 秒内必然退出且退出码正确"（§18.7.8）。
    残余风险：第三方库自己弹框管不了，只能在 `Tests/` 的依赖白名单里拒绝这类库。

---

## 17. 工程组织：Git + CMake + C++20 模块（逐功能分区）

> **三条硬约束**（与手写解析器同级，不可协商）：
> ① 项目由 **Git** 版本管理；② 构建由 **CMake** 驱动（唯一构建系统，不引入 Bazel/Meson/自研脚本）；
> ③ 代码以 **C++20 模块**组织，**逐功能划分模块与分区**，标准库使用**一律 `import std;`**。

### 17.1 仓库与 Git 规范

| 项 | 规定 |
|---|---|
| 默认分支 | `main`（受保护：禁直推，必须 PR + CI 绿）|
| 分支模型 | trunk-based：`feat/<area>-<desc>`、`fix/<area>-<desc>`、`test/<area>-<desc>`；生命周期 ≤ 3 天，频繁 rebase |
| 提交信息 | Conventional Commits：`feat(syntax): 支持 inout 参数修饰符`、`fix(wasm): 修正 i64.const 的 LEB128 符号扩展` |
| 提交粒度 | 一提交一件事；**特性提交必须同时包含 `Tests/Unit/` 用例**（否则 CI 拒绝，见 §18.5）|
| 标签 | 每个里程碑打 `v0.x.0`；tag 附变更摘要（新增语法特性清单、新增 wasm 指令清单）|
| 参照仓库 | `ref/cppfront`、`ref/wasm-spec` 以 **git submodule** 固定 commit（`git submodule add <url> ref/cppfront`），保证全员参照基线一致，禁止 clone 漂移 |
| `.gitattributes` | `*.wasm binary`、`*.cppm text eol=lf`、`*.tsv text eol=lf`、`* -text` 仅对生成物 |
| `.gitignore` | `build/`、`out/`、`*.ifc`、`*.pcm`、`*.gcm`、`CMakeUserPresets.json`、`Tests/Golden/tmp/` |
| 钩子（`.githooks/`） | pre-commit：`clang-format --dry-run -Werror` + 模块命名检查 + `feature_map.tsv` 完整性检查；pre-push：增量构建 + 单测 |
| 不可提交物 | 生成的 `.wasm`、编译中间模块（BMI）、`ref/` 内的修改 |

### 17.2 模块划分原则（逐功能，而非逐文件）

1. **一个功能域 = 一个模块**，模块名即域：`cupel.core / cupel.syntax / cupel.sema / cupel.wasm / cupel.lower /
   cupel.rt / cupel.gc / cupel.sched / cupel.interp / cupel.interop / cupel.stdlib`。
2. **域内细分用分区（partition）**，不用子目录堆文件：`export module cupel.syntax:lex;`。
   文件命名：主接口单元 `cupel.<area>.cppm`，分区单元 `cupel.<area>.<part>.cppm`（Windows 路径不允许 `:`）。
   `cupel.syntax` 的分区固定为 `:coro`（协程设施）/`:lex`/`:parser`/`:ast`，`coro` 为内部设施、不对外导出。
3. **单向依赖，禁止环**：依赖方向固定为
   `core → syntax → sema → lower → wasm`、`core → rt → gc → sched → interp`、`interp → interop → stdlib`；
   违反由 CMake target 依赖 + CI 模块图脚本检测（见 §17.3）。
4. **模块只导出接口，不导出实现细节**：头文件私有类型放 `:detail` 分区，且不 `export`。
5. **伞模块 `cupel.cppm`**：`export module cupel; export import cupel.core; export import cupel.syntax; ...`
   供宿主一次性使用；内部代码**禁止** `import cupel;`（防止依赖图塌陷），只能 import 具体域。
6. **全局模块片段（`module;`）只允许出现在平台适配单元**，且只能 `#include` C 头/系统头（`<windows.h>`、
   `<unistd.h>`、`<sys/mman.h>`）。业务代码禁止任何 `#include`。

### 17.3 模块清单与依赖图

```
cupel.core ──────────────────────────────┐
  ├─:leb128  ├─:byte  ├─:expected       │
  ▼                                     │
cupel.syntax ( :lex :parser :ast )       │
  ▼                                     │
cupel.sema                               │
  ▼                                     │
cupel.lower ──► cupel.wasm ( :binary :validate :disasm )
                                        │
cupel.rt ( :heap :memory :object ) ◄─────┘
  ▼
cupel.gc ──► cupel.sched ──► cupel.interp ──► cupel.interop ──► cupel.stdlib
```

CMake 中每个模块对应一个 target，依赖即 `target_link_libraries`，**编译期强制隔离**：

```cmake
add_library(cupel_core)
target_sources(cupel_core PUBLIC FILE_SET CXX_MODULES FILES
    modules/cupel.core.cppm modules/cupel.core.leb128.cppm)

add_library(cupel_syntax)
target_sources(cupel_syntax PUBLIC FILE_SET CXX_MODULES FILES
    modules/cupel.syntax.cppm modules/cupel.syntax.lex.cppm
    modules/cupel.syntax.parser.cppm modules/cupel.syntax.ast.cppm)
target_link_libraries(cupel_syntax PUBLIC cupel_core)   # ← 依赖唯一入口
```

### 17.4 CMake 配置（顶层）

```cmake
cmake_minimum_required(VERSION 3.30)     # 3.28 起支持 FILE_SET CXX_MODULES；3.30 起原生 import std 支持
project(cupel VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)            # 关掉 gnu++23，保证 import std 行为一致
set(CMAKE_CXX_MODULE_STD ON)             # 关键：允许并预构建 std 模块
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 全项目统一警告与硬化
add_library(cupel_flags INTERFACE)
target_compile_options(cupel_flags INTERFACE
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /permissive- /utf-8 /EHsc /Zc:preprocessor>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic -Werror=return-type>)

enable_testing()
add_subdirectory(modules)
add_subdirectory(tools)
add_subdirectory(Tests)                  # → Tests/Unit、Conformance、Golden、Integration
```

`CMakePresets.json` 必备预设：`bench`（`-O2`，**无 sanitizer**，§19 基准唯一合法构建）、
`release`（-O2 + LTO）、`asan`（`-O1 -fsanitize=address,undefined`，§21 日常 CI 必跑）、
`asan-strict`（+ `-fsanitize-address-use-after-scope` + `detect_stack_use_after_return=1` + quarantine 64MiB）、
`tsan`（GC/调度并发）、`coverage`（`--coverage` + llvm-cov）、`ci`（Ninja + 严格警告 + Werror）。
各预设的完整开关与「检测/基准必须物理分离」的约束见 §21.9。

### 17.5 `import std;` 策略（强制，含违规判定）

| 规则 | 说明 |
|---|---|
| 标准库一律 `import std;` | 禁止 `#include <vector>` / `<string>` / `<memory>` / `<thread>` 等一切标准头 |
| 位置 | 放在模块声明之后、首个 `export` 之前：`module; ... export module cupel.x; import std;` |
| 粒度 | 每个模块单元自行 `import std;`（BMIs 共享，编译代价低）；**禁止**为省事把 `import std;` 放进伞模块再转发（会污染依赖图）|
| 混用禁令 | 同一 TU 内**不得**既 `import std;` 又 `#include` 任何标准头（MSVC 直接报错，其他实现 IFNDR）|
| 例外 | C 兼容头（`<cstdio>` 等）同样走 `import std;`；仅两类允许 `#include` 于 `module;` 片段：①平台系统头；②**编译器工具链头**（如 `<sanitizer/asan_interface.h>`、`<sanitizer/tsan_interface.h>`，随编译器提供、非第三方库，见 §21.2）|
| 检测 | CI 脚本扫描 `modules/`、`src/`、`tools/`：命中 `#include <(vector|string|memory|thread|span|expected|...)>` 即 fail |

**工具链矩阵（`import std;` 可用性，施工前必须实测并回填本表）：**

| 编译器 | 最低版本 | `import std;` | CMake | 状态 |
|---|---|---|---|---|
| MSVC | 19.40+（VS 17.10+） | 原生支持（`/std:c++latest`）| 3.30 + `CMAKE_CXX_MODULE_STD` | 主推基线 |
| Clang + libc++ | Clang 18+ | 支持（需 `-stdlib=libc++`）| 3.30 | 次选 |
| GCC | 15+（推测 14 不完整）| **待实测** | 3.30 | 待验证后回填 |

> 若某平台 `import std;` 尚不可用，**不得**用 `#include` 降级——只能把该平台排除出支持矩阵，
> 以保持"全项目同一写法"的一致性。

### 17.6 代码风格与静态检查

- 格式化：`.clang-format`（基于 LLVM 风格，4 空格缩进、`ColumnLimit: 100`、`PointerAlignment: Left`），
  CI 中 `clang-format --dry-run -Werror` 强制。
- 命名：类型 `PascalCase`、函数/变量 `snake_case`、模块 `cupel.lower_case`、常量 `kPascalCase`。
- 静态分析：`clang-tidy`（`bugprone-*`、`performance-*`、`cppcoreguidelines-*` 子集）+ MSVC `/analyze`（可选）。
- 禁用项：裸 `new/delete`（除 `rt:heap` 内部）、`std::regex`、异常穿越模块边界（除 `expected`）。

### 17.7 CI 流水线（GitHub Actions 或等价）

```
job: build-and-test
  1. checkout（含 submodules: recursive，保证 ref/ 基线一致）
  2. 配置（preset ci）→ 构建
  3. ctest --output-on-failure（Unit + Golden + Integration）
  4. Conformance：ref/wasm-spec/test/core 相关用例
  5. 依赖审计：禁止的 include / 第三方包 / parser 生成器残留
  6. feature_map 完整性校验（§18.5）
  7. 覆盖率上传（阈值门禁）
```

---

## 18. 测试体系：每个语言特性必备 `Tests/Unit/`

> **硬约束**：任何进入 `main` 的语言特性（语法、语义、字节码编码、GC 行为、互操作绑定），
> 必须在 `Tests/Unit/` 下有**可追溯的测试集**；无测试 = 特性不存在（CI 拒绝合并）。

### 18.1 目录结构（镜像 modules/ 的功能分区）

```
Tests/
├── CMakeLists.txt
├── Unit/                          # ★ 单元测试唯一入口（本约束指定目录）
│   ├── core/
│   │   ├── leb128_test.cpp        # 边界：0、127、128、INT64_MIN、冗余编码
│   │   └── byte_test.cpp
│   ├── syntax/                    # 语法特性测试的主要战场
│   │   ├── coro_arena_test.cpp        # 分段 arena：LIFO 快路径 / 非 LIFO graveyard / reset 零驻留
│   │   ├── coro_leak_test.cpp         # 10 万次小文件解析，RSS 不增长（ASan 下）
│   │   ├── deep_nesting_test.cpp      # 1k/100k/1M/8M 层嵌套 + 长链调用 + 超限诊断
│   │   ├── pratt_precedence_test.cpp  # 优先级/结合性与 cppfront 表逐级对照
│   │   ├── token_stream_rewind_test.cpp # 前瞻 1–3 token 与 O(1) 回退
│   │   ├── lex_number_test.cpp        # 整/浮/十六进制/分隔符/溢出
│   │   ├── lex_string_test.cpp        # 转义、raw string、非法转义负向
│   │   ├── lex_punctuator_test.cpp    # 最长 munch：:= -> <=> 
│   │   ├── parse_decl_test.cpp        # x: int = 42 / x := 42 / 参数修饰符
│   │   ├── parse_function_test.cpp    # 函数体简写 -> expr、lambda
│   │   ├── parse_class_test.cpp       # class/this/operator=/protected
│   │   ├── parse_expr_precedence_test.cpp  # 优先级与结合性逐级断言
│   │   ├── parse_control_flow_test.cpp     # if 表达式、while、is/as
│   │   ├── parse_unsafe_test.cpp      # unsafe 块边界（含"块外解引用必须报错"）
│   │   └── parse_error_recovery_test.cpp   # 一次编译多个错误、同步集
│   ├── sema/
│   │   ├── type_check_test.cpp
│   │   ├── move_forward_test.cpp
│   │   └── unsafe_isolation_test.cpp
│   ├── lang/                      # ★ 销毁与异常语义（§22 / §23），与 gc/ 同一优先级
│   │   ├── layout_test.cpp            # 值类型无对象头：sizeof/offsetof 与 C++ 逐字节一致（§22.4）
│   │   ├── dtor_order_test.cpp        # 局部/成员逆序销毁、static 退出顺序
│   │   ├── dtor_on_unwind_test.cpp    # 展开逐层析构（含嵌套 try）
│   │   ├── ctor_fail_no_leak_test.cpp # out 参数构造抛出：已构成员被销毁、无泄漏
│   │   ├── moved_from_test.cpp        # 移空对象可安全析构；移动后使用必须编译失败
│   │   ├── scope_guard_test.cpp       # 自定义守卫类型：析构执行一次、不可拷贝、动作 noexcept
│   │   ├── managed_no_resource_test.cpp # @managed 持有资源类型必须编译失败（§22.5）
│   │   ├── finalizer_rules_test.cpp   # finalizer 五条约束（阻塞/访问他人/复活 → trap）
│   │   ├── throw_syntax_neg_test.cpp  # 裸 `throw x;` 必须编译失败（parse.h:7014）
│   │   ├── catch_order_test.cpp       # 首个匹配分支；catch(_) 兜底
│   │   ├── rethrow_identity_test.cpp  # rethrow() 不拷贝、异常对象地址不变
│   │   ├── post_not_on_exception_test.cpp # post 在异常退出时不求值
│   │   ├── contract_violation_test.cpp
│   │   ├── thread_uncaught_test.cpp   # 线程未捕获异常必须落进 join 结果
│   │   └── eh_codesize_test.cpp       # 异常密集代码体积回归 ≤ 15%
│   ├── cli/                       # ★ 命令行与 REPL（§24）
│   │   ├── repl_equivalence_test.cpp  # 文件/管道/REPL 三路输出逐字节一致（§24.2 硬门禁）
│   │   ├── repl_toplevel_test.cpp     # 顶层绑定跨输入存活（REPL frame）
│   │   ├── repl_rebuild_test.cpp      # 声明重建后旧对象仍有效（data 段增量写入）
│   │   ├── repl_incomplete_test.cpp   # 未闭合结构 → need_more_input，不是 error
│   │   ├── repl_interrupt_test.cpp    # Ctrl-C 走展开、析构执行、会话仍可用
│   │   ├── lined_test.cpp             # 行编辑键位/历史/补全（伪终端驱动）
│   │   └── cli_args_test.cpp          # 退出码、--emit、`--` 分隔、stdin 模式
│   ├── wasm/
│   │   ├── binary_section_test.cpp    # section 顺序/长度/LEB128 编码逐字节比对
│   │   ├── binary_instr_test.cpp      # 每条指令 opcode + 立即数
│   │   ├── validate_stack_test.cpp    # 类型栈校验正/负向
│   │   └── module_roundtrip_test.cpp  # 编码→解码→再编码 幂等
│   ├── lower/
│   │   └── control_flow_lower_test.cpp
│   ├── opt/                           # ★ 优化器（§26）：一 pass 一正一反
│   │   ├── ssa_construct_test.cpp     # 支配关系、φ 与入边一致
│   │   ├── sccp_test.cpp              # 跨块常量条件传播
│   │   ├── dead_branch_test.cpp       # if false / while 0 整段消失
│   │   ├── dce_side_effect_test.cpp   # §26.4 九条合法性逐条（最关键）
│   │   ├── unused_local_test.cpp      # 产物 local 数精确相等
│   │   ├── keep_dtor_test.cpp         # 未使用但非平凡析构 ⇒ 析构调用必须仍在
│   │   ├── safepoint_test.cpp         # for(;;) 内抢占检查不可删（GC stress 下有超时断言）
│   │   ├── trap_order_test.cpp        # 除零先于日志，优化后顺序不变
│   │   ├── escape_test.cpp            # 不逃逸 @managed ⇒ GC alloc import 计数 0
│   │   ├── gvn_inline_test.cpp        # 重复计算/内联阈值边界
│   │   ├── structurize_test.cpp       # CFG→block/loop/if，含 try_table 边界
│   │   ├── unreachable_replace_test.cpp # 死区整段替换为单条 unreachable
│   │   ├── differential_o0_o2_test.cpp  # examples/ 全量 -O0 vs -O2 逐字节一致
│   │   └── compile_budget_test.cpp    # 1MB 源码 -O2 ≤ 400ms / -O1 ≤ 120ms
│   ├── gc/
│   │   ├── mark_sweep_test.cpp
│   │   ├── write_barrier_test.cpp     # 混合屏障：删除/插入两路径（含原子指针写）
│   │   ├── gc_assist_test.cpp
│   │   ├── tlab_test.cpp              # 每线程分配缓冲被正确当作根扫描
│   │   └── stw_latency_test.cpp       # STW 时长统计断言（<1ms @ 32 线程）
│   ├── thread/                        # ★ 多线程基底（§6），与 gc/ 同等重要
│   │   ├── thread_spawn_test.cpp      # spawn/join/detach/cancel/joinable
│   │   ├── thread_local_test.cpp      # 每线程独立（per-instance global）
│   │   ├── mutex_test.cpp             # 快路径/慢路径/递归/超时/try_lock
│   │   ├── condvar_test.cpp           # wait(pred)/notify_one/all/丢失唤醒
│   │   ├── rwlock_test.cpp            # 多读单写、写者优先、防饥饿
│   │   ├── semaphore_barrier_test.cpp # 信号量/栅栏/latch/once
│   │   ├── atomic_order_test.cpp      # 六种内存序 + fence + cmpxchg 语义
│   │   ├── shared_memory_test.cpp     # shared 标志 + 原子指令编码
│   │   ├── channel_mt_test.cpp        # MPMC 通道跨线程
│   │   ├── sendable_test.cpp          # 非 Sendable 捕获必须编译失败
│   │   ├── deadlock_detect_test.cpp   # 等待图环检测
│   │   └── stress_test.cpp            # 并发热点压测（CI 中配合 tsan 预设）
│   ├── interop/
│   │   ├── inline_type_test.cpp       # 平凡类型零封送往返
│   │   ├── handle_generation_test.cpp # 悬垂句柄必须 trap
│   │   ├── exception_barrier_test.cpp # C++ 异常→trap→std::error
│   │   └── gc_root_test.cpp           # 未 root 场景在 stress 下必现
│   ├── mem/                          # §21 的 12 类 UAF 场景（asan 预设下必过）
│   │   ├── slab_uaf_test.cpp         # 1 回收后立即写 / 2 quarantine 窗口内读
│   │   ├── handle_dangling_test.cpp  # 3 过期 handle / 11 宿主 handle 悬垂
│   │   ├── coro_frame_uaf_test.cpp   # 4 帧归还后 resume / 帧 magic 校验
│   │   ├── arena_reset_test.cpp      # 5 arena reset 后访问旧对象（epoch 断言）
│   │   ├── linear_mem_oob_test.cpp   # 6 offset 越界 trap / 7 grow 后新页必须合法
│   │   ├── slab_rewind_test.cpp      # 8 rewind 后重分配必须合法（防假阳性）
│   │   ├── write_barrier_neg_test.cpp# 9 注释一条写屏障 → GC stress 必须崩（检测自证）
│   │   ├── tlab_swap_test.cpp        # 10 TLAB 换出后访问旧对象
│   │   └── double_free_test.cpp      # 12 双重释放必须被 redzone/magic 挡住
│   ├── stdlib/
│   └── harness/                       # ★ 设施自测（§18.7），不是语言特性测试
│       ├── fatal_trap_test.cpp        # 子进程 × 5 类致命路径：退出码 3/4 + 现场文件内容
│       └── exit_code_test.cpp         # 0/3/4/70 契约逐条（含 --collect 与 --filter 的交互）
├── Conformance/                   # ref/wasm-spec/test/core 的 .wast 驱动
├── Golden/                        # 源码 → token 流 / AST dump / .wasm 十六进制 快照
├── Integration/                   # 端到端：编译→加载→执行；宿主嵌入→回调
└── support/                       # ★ 测试基础设施：只被测试链接，产品模块永不依赖（§18.7）
    ├── cupel.test.cppm            # 用例注册/过滤/断言宏（`CUPEL_CHECK*` 失败即致命）
    └── cupel.test.fatal.cppm      # 致命路径接管：零弹窗、立即退出、就地符号化
```

### 18.2 一个特性 = 三件套（强制）

| 类型 | 要求 | 示例 |
|---|---|---|
| 正向用例 | 该语法/指令在合法输入下的期望行为 | `x := 1 + 2 * 3;` → AST 中 `+` 为根、`*` 为右子 |
| 负向用例 | 非法输入必须给出**指定错误码 + 指定位置** | `f: (inout x: int) -> x;`（inout 不能用于常量）→ `E_SEMA_0007` @ 3:5 |
| 快照用例 | 稳定产物逐字节/逐字段比对（防回归） | `.wasm` 十六进制、token 流、AST dump |

**负向断言必须校验错误码与位置**，只断言"编译失败"视为无效测试（CI 检查 `CHECK_ERROR` 使用率）。

### 18.3 特性清单与映射表（`Tests/Unit/feature_map.tsv`）

零依赖（纯 TSV，不用 YAML 以免引入解析库），每行一个特性：

```tsv
feature_id	章节	特性	状态	测试文件	用例数
SYN-LEX-001	§2.1	整数字面量（含 '_' 分隔）	done	Tests/Unit/syntax/lex_number_test.cpp	12
SYN-LEX-002	§2.1	浮点字面量后缀 f32/f64	done	Tests/Unit/syntax/lex_number_test.cpp	8
SYN-DECL-001	§2.1	类型右置声明 x: int = 42	done	Tests/Unit/syntax/parse_decl_test.cpp	6
SYN-DECL-002	§2.1	类型推导 x := 42	done	Tests/Unit/syntax/parse_decl_test.cpp	5
SYN-FUNC-001	§2.1	参数修饰符 in/inout/move/out	done	Tests/Unit/syntax/parse_function_test.cpp	10
SYN-UNSAFE-001	§2.1	unsafe 块外禁止解引用	done	Tests/Unit/syntax/parse_unsafe_test.cpp	4
WASM-BIN-001	§3.1	section 顺序与长度编码	pending	Tests/Unit/wasm/binary_section_test.cpp	0
```

规则：`状态=pending` 允许存在（尚未实现），但**实现该特性的 PR 必须同批把状态改 `done` 且用例数 > 0**，
否则 CI 拒绝（脚本比对：新增 `export` 的语法入口 ↔ `feature_map.tsv` 的 `done` 行）。

### 18.4 测试执行方式（自研框架，零第三方依赖）

延续"零外部依赖"原则，测试框架自研（约 300 行，`Tests/support/cupel.test.cppm`）：

```cpp
export module cupel.test;

// 用例注册：静态注册表 + 命令行过滤
CUPEL_TEST("syntax.lex.number.hex_overflow") {
    auto toks = tokenize("0xFFFFFFFFFFFFFFFFFF");
    CUPEL_CHECK(toks.has_error());
    CUPEL_CHECK_EQ(toks.error().code, ErrCode::lex_number_overflow);
    CUPEL_CHECK_EQ(toks.error().pos.line, 1u);
}

CUPEL_CHECK_EQ(ast.dump(), "func(fib) -> block(local n) ...");  // 快照断言的轻量写法
```

- 每个模块域一个测试可执行文件（`cupel_unit_syntax`、`cupel_unit_wasm` …），CMake 注册为 CTest 用例；
- `--filter=<regex>`、`--list` 支持；失败输出含文件:行 + 期望/实际差异；
- Golden 测试通过 `Tests/Golden/run_golden.cmake` 驱动：输入 `*.cp2` → 输出规范化文本 → 与 `*.expected` diff；
- 并发相关（GC/调度）用 `CUPEL_GC_STRESS=1` 在 CI 的 `tsan` 预设下额外跑一遍。
- `CUPEL_CHECK*` 失败 = **致命**：立即写现场并 `exit(3)`，不进入下一个用例（§18.7）。
  默认 fail-fast 换来两件事——**返回值就能判断是否触发了断言**，`where:` 直接给出文件:行，
  不需要人点弹窗、也不担心后续用例把现场踩掉。本地要一次收敛大量失败时才加 `--collect`
  （记录后继续，最终仍以码 `3` 收尾），**CI 不开**。
- 断言宏只有两族，不许互相顶替：**宿主族** `CUPEL_CHECK` / `CUPEL_CHECK_EQ` / `CUPEL_CHECK_NE`
  （失败即致命，写现场后 `exit(3)`，§18.7）；**脚本族** `CUPEL_CHECK_TRAP(expr, trap_code)`
  （断言脚本执行产出指定 trap 码——trap 是**值**不是崩溃，进程不退，§18.7.1）与
  `CHECK_ERROR(code, line:col)`（编译期诊断断言，§18.2）。用 `CUPEL_CHECK_EQ` 去断言 trap 码
  是错的（关不掉 VM 的 trap 输出），用 `CUPEL_CHECK_TRAP` 去断言宿主崩溃同样错（它根本拿不到控制权）。

### 18.5 覆盖门槛与 CI 门禁

| 门禁 | 阈值 | 检查方式 |
|---|---|---|
| 语言特性覆盖 | **100%** 特性在 `feature_map.tsv` 有 `done` 行 + 非空测试文件 | 脚本校验（缺一即 fail）|
| 语法模块行覆盖 | ≥ 95%（`cupel.syntax`）| llvm-cov |
| 字节码编码行覆盖 | ≥ 95%（`cupel.wasm:binary`）| llvm-cov |
| GC / 调度 | ≥ 85%（并发路径允许 `// GCOVR_EXCL` 但需注释理由）| llvm-cov + tsan |
| 多线程（§6） | 原语全覆盖 + **TSAN 零告警** + 竞争检测零报告 | tsan 预设 + `Tests/Unit/thread/` |
| 全项目 | ≥ 85% | 汇总 |
| 负向断言质量 | 每个负向用例必须断言错误码 | 静态扫描 `CUPEL_CHECK_EQ(...code...)` |
| 内存安全（§21）| **ASan / LSan 0 报告、0 泄漏**（`asan-strict` 在 nightly 同标准）| `asan` 预设跑全 `Tests/Unit` |
| 检测装置有效性 | §21.10 第 9 条「注释掉一条写屏障」必须在 `CUPEL_GC_STRESS=1` 下**确实触发 ASan 报告** | 反证用例（防止"跑了半天什么都没测到"）|
| 抑制白名单 | **必须为空**（`__attribute__((no_sanitize))` / `ASAN_OPTIONS=suppressions` 出现即 fail）| 脚本扫描 |
| 致命路径零弹窗 | 5 类致命路径各触发一次，**5s 内必退出**且码为 `3`/`4`（超时即判失败）| `Tests/Unit/harness/fatal_trap_test.cpp`（子进程自测，§18.7.8）|
| 现场证据完备 | `fatal_trap.txt` 必须含 `kind:` / `where:` / `call stack` 三段 | 同上（父进程 grep 子进程产物）|
| 代码卫生 | 无 `DebugBreak` / `MessageBox` / `_CrtDbgReport` / `system("pause")` / 测试内 `catch(...)` | 脚本扫描（清单见 §18.7.9）|

### 18.6 示例：新增一个语法特性时的完整施工清单

以"新增 `is` 表达式（`x is int`）"为例（cppfront 已有关键字，见 `lex.h:1150`）：

1. `docs/features/` 下登记特性说明与语法示例（含 EBNF 片段）。
2. `Tests/Unit/feature_map.tsv` 新增行 `SYN-STMT-00x … pending`。
3. **先写测试**：`Tests/Unit/syntax/parse_is_expression_test.cpp`（正向 3 例 + 负向 2 例 + 快照 1 例），CI 应显示失败。
4. 在 `cupel.syntax:parser` 增加 `parse_is_expression()`，并把 `is` 以正确优先级登记进 Pratt 表（§2.4.6 D）。
5. 在 `cupel.sema` 增加 `is` 的类型判定语义；`:lower` 生成 `ref.test`/`ref.is_null` 或常量真值。
6. 跑通单测 → 更新 `feature_map.tsv` 状态为 `done` → PR 描述附"特性↔测试"对照。
7. CI 全绿（含 Conformance、Golden）后合并；里程碑 tag 中列入该特性。

### 18.7 致命断言：立即退出、零弹窗、就地符号化（硬约束）

> **需求来源是真实故障，不是洁癖**：MSVC Debug 运行库在 `assert`、STL `_STL_VERIFY`、
> `std::vector::operator[]` 越界、非法 CRT 参数、purecall 这些路径上走 `_CrtDbgReport`，
> 默认弹「Debug Assertion Failed!」**模态框**。模态框把进程挂住：脚本拿不到退出码、
> 不知道卡在哪一行，必须有人去点「中止」才能继续。对 cupel 而言这一条等价于「测试不可自动化」，
> 所以它是硬约束——**测试里任何致命路径只许有一种结局：写证据、立刻退出、码非 0**。

#### 18.7.1 先分层：脚本的错误是值，宿主的错误才是退出

| 层 | 例子 | 表现 | 谁负责 |
|---|---|---|---|
| 脚本级 trap | 除零、`unreachable`、线性内存越界、间接调用签名不符 | **值**（§10 通道 3），VM 产出 `Trap` | 测试用 `CUPEL_CHECK_TRAP(...)` 断言，**进程不退** |
| 脚本级异常 / check | 未捕获 `throw`、`check()` 失败 | 诊断 + CLI 码 `70`（§24）| REPL/CLI 打印后按码退出 |
| **宿主级致命** | C++ `assert`、`_STL_VERIFY`、purecall、`std::terminate`、访问冲突 | **进程立即终止，码 `3` / `4`** | 本节设施（`Tests/support/cupel.test.fatal.cppm`）|

两条边界规则，写错任一条都会毁掉可测性：

1. **脚本怎么错都不许把宿主进程打死**。脚本 trap 必须是能被测试断言的返回值；
   一旦 VM 内部把脚本错误升级成 `assert`/`terminate`，测试就只能看「进程没了」，无法定位语义 bug。
2. **宿主不变量一破就立刻死**。继续跑只会让现场被后续用例污染，还可能触发第二次崩溃覆盖第一次的证据——
   这正是要求「立即退出」而不是「记录后继续」的理由。

#### 18.7.2 退出码契约（CI 与人共用一套判据）

| 码 | 含义 | 证据 |
|---|---|---|
| `0` | 全部用例通过 | — |
| `3` | 断言类：`CUPEL_CHECK*` 失败、`assert`、`_STL_VERIFY`、非法参数、purecall、`std::terminate`、`new` 失败 | stderr + `fatal_trap.txt` |
| `4` | 未处理 SEH / 信号：访问冲突、栈溢出、`SIGSEGV`/`SIGBUS`/`SIGFPE`/`SIGILL` | 同上 |
| `70` | 脚本级未捕获异常 / trap（CLI 约定，§10 / §24）| VM 诊断 |
| `124` | CTest `TIMEOUT`（框架级，不属本设施）| CTest 日志 |

判据只有两条，不需要人读日志：

- `exit != 0` ⇒ 有失败；
- `exit ∈ {3,4}` ⇒ 失败发生在**宿主层**（注意 `CUPEL_CHECK` 失败本身就走 `3`，
  细分类靠现场文件第 2 行的 `kind:`，见 18.7.4）。

`3` 与 `4` 不复用、不重叠；ASan 构建下也保持同一含义（18.7.7）。

#### 18.7.3 七条必须接管的路径（少一条就留一个弹窗）

| # | 路径 | 接管手段 | 码 |
|---|---|---|---|
| 1 | CRT 报告（`assert` / `_STL_VERIFY` / 堆损坏）| `_CrtSetReportMode(_CRT_{WARN,ERROR,ASSERT}, _CRTDBG_MODE_FILE)` + `_CrtSetReportFile(..., _CRTDBG_FILE_STDERR)` + `_CrtSetReportHookW2` **和** `_CrtSetReportHook2` | 3 |
| 2 | 非法 CRT 参数 | `_set_invalid_parameter_handler` | 3 |
| 3 | 纯虚调用 | `_set_purecall_handler` | 3 |
| 4 | `abort()` | `_set_abort_behavior(0, _WRITE_ABORT_MSG \| _CALL_REPORTFAULT)` | 3 |
| 5 | 未捕获 C++ 异常 | `std::set_terminate`（handler 内 `std::current_exception()` + `rethrow` 取 `what()`）| 3 |
| 6 | `new` 失败 | `std::set_new_handler(nullptr)` | 3 |
| 7 | 未处理 SEH | `SetUnhandledExceptionFilter`（`EXCEPTION_ACCESS_VIOLATION` 打印读/写 + 地址）| 4 |

四个容易漏的细节：

- **宽窄 hook 都要装**。UNICODE 构建里 `_STL_VERIFY` 走 `_CrtDbgReportW`，只装窄版 `_CrtSetReportHook2` 会漏；
  某些 C 运行库内部路径又只走窄版。两份都装，互不冲突。
- **`_CALL_REPORTFAULT` 必须清掉**。`abort()` 默认会调 `ReportFault` 拉起 Windows 错误报告（WER）——
  那是另一个模态框，只是长得不一样。
- **`_CRT_WARN` 不拦**（hook 返回 `FALSE` 交给文件模式）。否则普通警告会被升级成致命，测试会莫名其妙地死。
- `_CrtSetReportMode` 系列只在 `_DEBUG` 下声明，用 `#ifdef _DEBUG` 包住；
  Release 的 CRT 本来不弹窗，但其余五条照样要装。

#### 18.7.4 死亡现场的三条铁律

1. **整个死亡路径不许碰堆。** 崩溃点上堆可能已经坏了（越界写坏了 `malloc` 元数据、UAF 后已归还）。
   证据缓冲是一块 **64KiB 静态数组**；写字节用 `WriteFile` / `write`；格式化只许 `vsnprintf` 写进这块静态内存。
   **禁止** `std::string`、`std::format`、`iostream`、`fopen`、`std::vector`——任何一个都可能再分配、再抛、再崩。
2. **双写证据。** stderr（有控制台就写）+ 可执行文件同目录的 `fatal_trap.txt`（`CREATE_ALWAYS` 覆盖）。
   双击启动、或 IDE 把 stderr 吞掉时，文件是唯一证据；CI 把它当 artifact 收集。
3. **写完就死，不许返回。** `TerminateProcess(GetCurrentProcess(), code)`，被拦则 `std::_Exit(code)` 兜底。
   **绝不 `DebugBreak()` / `__debugbreak()`**——没有调试器附加时它转成错误对话框，正是「要点弹窗」的另一种形态。

文件格式固定，便于 CI `grep`（第 2 行是机器判据）：

```
===== FATAL: check =====
kind: check
where: Tests/Unit/syntax/parse_decl_test.cpp:88
test: syntax.parse.decl.type_right
what: CUPEL_CHECK_EQ(ast.kind, DeclKind::var)
  expected: var
  actual:   fn
  call stack (outermost last):
  #00 0x00007ff6a1b23c41 parse_decl_test.cpp:88  cupel_unit_syntax!test_body+0x1c
  #01 0x00007ff6a1b2107d cupel.test.cppm:214    cupel_unit_syntax!run_one+0x84
```

`kind:` 取值：`check | assert | crt | param | purecall | abort | terminate | new | seh`。
`where:` 优先取宏里的 `std::source_location`（精确到断言那一行）；栈是给「崩在 STL 内部、没有框架帧」的情况用的。

#### 18.7.5 就地符号化（本机没有调试器时唯一能定位的手段）

- `SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS | SYMOPT_INCLUDE_32BIT_MODULES)`。
  **`SYMOPT_NO_PROMPTS` 与 `SYMOPT_FAIL_CRITICAL_ERRORS` 不是可选项**：符号服务器要凭据、找不到 pdb 要路径，
  两者都会弹框——同一个病，换个地方犯。
- 抓栈用 `RtlCaptureStackBackTrace`（48 帧上限；比 `StackWalk64` 便宜，且不依赖 DBGHELP 的遍历状态），
  逐帧 `SymFromAddrW` + `SymGetLineFromAddrW64` → `文件:行 函数+偏移`。
- pdb 与 exe 同目录（`debug` / `asan` 预设带 `/Zi` + 链接器 `/DEBUG`；`release` 不要求——
  release 崩溃只要码，不要行号）。
- 符号化**自己也可能失败**（`dbghelp.dll` 缺失、pdb 不匹配）：失败就打 `<no symbols>` 并保留原始地址，
  绝不在符号化路径上二次崩溃；地址留给事后 `llvm-symbolizer` / `dumpbin` 离线处理。

#### 18.7.6 POSIX 对等实现（`gcc` / `clang` 预设）

| 路径 | 手段 | 码 |
|---|---|---|
| `SIGABRT`（`assert` / `abort` / 未捕获异常）| `sigaction`，`SA_RESETHAND` 防重入死循环 | 3 |
| `SIGSEGV` / `SIGBUS` / `SIGFPE` / `SIGILL` | 同上 | 4 |
| `std::terminate` / `new` 失败 | 与 Windows 同一份 handler | 3 |

- handler 里只许 `write(2)`（async-signal-safe）。`backtrace_symbols_fd` 有内部分配风险，
  按**尽力而为**使用：失败就退回逐地址 `write`，事后用 `addr2line -f -C -e <bin>` 离线还原。
- 证据文件落在 exe 同目录（`/proc/self/exe` 解析）。
- 诚实边界：POSIX 侧现场比 Windows 精简（地址 + 粗符号），行号靠离线符号化。这是 `sigaction` 的硬限制，不是偷懒。

#### 18.7.7 与 ASan / UBSan 的分工（谁先接管）

- ASan 构建下，UAF / 越界 / SEGV 由 **ASan 先接管**，我们的 SEH 过滤器不会触发。
  此时 ASan 报告就是证据，`fatal_trap.txt` **不会**出现——这不是 bug，是分流规则。
- 统一码：`asan` / `asan-strict` 的 `ASAN_OPTIONS` 追加 `exitcode=4`，
  `ubsan` 的 `UBSAN_OPTIONS` 追加 `halt_on_error=1:exitcode=3`（§21.9 已落进预设）。
- 分流判据（CI 一行脚本即可，不必人读日志）：

  | 退出码 | `fatal_trap.txt` | 结论 |
  |---|---|---|
  | 4 | 不存在 | ASan 报告（去 stderr / sanitizer 日志找）|
  | 4 | 存在 | 我们的 SEH 路径（访问冲突等）|
  | 3 | 存在 | 断言类，`where:` 直接给行号 |

- ASan 会拦住 §18.7.8 自测想触发的那类崩溃，所以**自测用例在 `asan` 预设下用 `handle_segv=0` 单独跑一次**，
  否则 SEH 分支永远测不到（与 §21.10 第 9 条同理：检测装置本身必须有反证）。

#### 18.7.8 自测：设施本身必须有测试

`Tests/Unit/harness/fatal_trap_test.cpp`——**父进程起子进程**，子进程按参数故意死，父进程验尸：

```cpp
// 父进程侧（伪代码）
struct Death { int code; std::string out; std::string file; };

for (std::string_view kind : {"check", "assert", "terminate", "av_read", "av_write"}) {
    Death d = run_child("--die=" + std::string{kind});   // CreateProcess / posix_spawn
    CUPEL_CHECK_EQ(d.code, kind.starts_with("av") ? 4 : 3);
    CUPEL_CHECK(d.out.contains("FATAL:"));
    CUPEL_CHECK(d.file.contains("call stack"));
    if (kind == "av_write") { CUPEL_CHECK(d.file.contains("access: write")); }
}
```

必须覆盖六项：

1. `CUPEL_CHECK` 失败 → 码 `3`，且 `where:` 精确到 `__LINE__`；
2. `assert(false)` → 码 `3`；
3. `std::terminate`（未捕获异常）→ 码 `3` 且带 `what()`；
4. 空指针读 → 码 `4` 且 `access: read`；
5. 空指针写 → 码 `4` 且 `access: write`；
6. **「没有弹窗」**：子进程若 5s 未退出，父进程 `TerminateProcess` 后判失败。
   这是唯一能测出「模态框」的办法——弹窗的表现是「不退出」，不是「报错」。

#### 18.7.9 禁止清单（CI 静态扫描，命中即 fail）

| 禁止 | 理由 |
|---|---|
| `DebugBreak` / `__debugbreak` / `int 3` | 无调试器时变成错误对话框；有调试器时卡住不返回 |
| `MessageBox*` | 显然 |
| 直调 `_CrtDbgReport` | 绕过统一出口，证据格式不一致 |
| `system("pause")` / `getchar()` / `std::cin.get()` 收尾 | 挂死 CI |
| `Tests/` 下 `catch (...)` 后继续跑 | 把「崩了」变成「静默跑完」，比弹窗更坏 |
| CTest 用 `PASS_REGULAR_EXPRESSION` 判成败 | 崩了的进程可能因输出里恰好有某个词被判通过 |
| 测试 TU 里自写 SEH / `__try` | 与设施抢接管权，证据被截断 |

#### 18.7.10 与 CMake / CTest 的接线

```cmake
add_test(NAME unit_syntax COMMAND cupel_unit_syntax)
set_tests_properties(unit_syntax PROPERTIES
    TIMEOUT 120)                    # 最后一道防线：模态框表现为挂死，不是失败
```

- 成败**只看退出码**（`0` 通过，`3`/`4` 失败），CTest 天然如此，不需要额外的文本匹配；
- `TIMEOUT` 不可省——容器里挂死比失败难查十倍；
- 证据回收：`actions/upload-artifact` 收 `**/fatal_trap.txt`，且用 `if: always()`（job 失败时更要收）；
- 每个测试可执行文件 `import cupel.test;` 即自动装上设施（静态初始化阶段安装，`Install()` 幂等）；
  **不提供**「手动 Install」的第二条路——与 §24.2 同一条洁癖：一条执行路径。

---

## 19. 性能达标线：对齐 Wren（硬指标）

> **判定规则（用户定义的失败线）**：同一台机器、同一套基准、解释执行（不做 JIT）下，
> cupel 的耗时**不得高于 Wren**。任何单项基准超过 Wren 的 1.00× 即视为该阶段失败，
> 必须给出优化方案而不是调整目标。

### 19.1 参照数据（Wren 官方基准，原文照录）

| 基准 | wren | luajit(-joff) | ruby | lua | python3 | python |
|---|---|---|---|---|---|---|
| Method Call | **0.12s** | 0.16s | 0.20s | 0.35s | 0.78s | 0.85s |
| DeltaBlue | **0.13s** | — | — | — | 0.48s | 0.57s |
| Binary Trees | **0.22s** | 0.11s | 0.24s | 0.52s | 0.38s | 0.37s |
| Recursive Fibonacci | **0.20s** | 0.10s | 0.22s | 0.28s | 0.57s | 0.51s |

> 原始出处：Wren 官网 Performance 页（MacBook Pro 2.3GHz i7 / 16GB 1600MHz DDR3；
> Lua 5.2.3、LuaJIT 2.0.2、Python 2.7.5/3.3.4、ruby 2.0.0p247；每项跑 10 次取最优；
> **只计基准代码执行时间，不含解释器启动**；LuaJIT 关闭 JIT）。
>
> **重要**：这些数字是 2013 年硬件上的绝对值，**不能直接当作我们的秒数目标**。
> 它们的作用是给出"Wren 相对 Python3 快 2.9–6.5×"的量级感；真正的门禁是
> **在同机、同一天、由同一 harness 跑出来的 Wren 本地基线**（§19.2）。

### 19.2 基准方法学（缺一条则结果作废）

1. **同机对照**：每次评测先本地编译 Wren（锁定 commit，`-O2`），与 cupel（`-O2`，release preset）
   在同一进程外依次运行，机器空闲、插电、关闭节能与超频波动（固定 CPU 频率）。
2. **只测执行**：进程内计时，`timer.start()` 紧贴基准主体，排除加载/编译/启动开销。
3. **10 次取最优**：与 Wren 官方口径一致；同时报告中位数与 p95（防止"最优值侥幸"）。
4. **结果校验**：每个基准必须校验输出（fib 求和、binary_trees 节点数、DeltaBlue 计划结果），
   校验失败的成绩作废——**杜绝被优化掉的空循环**。
5. **禁止基准特化**：不得在编译器里对基准函数名/常量做特判；CI 用混淆后的等价 workload 复跑一次。
6. **可复现**：`tools/bench --json` 输出机器指纹、commit、编译器版本、每项 10 次原始值。

### 19.3 门禁指标

| 指标 | 定义 | 解释器达标 | JIT 后（v0.6+）|
|---|---|---|---|
| 单项比值 | `t_cupel / t_wren`（每基准）| ≤ 1.00 | ≤ 0.75 |
| 综合分 | 4 项比值的**几何平均** | ≤ 1.00 | ≤ 0.75 |
| 最差单项 | max(单项比值) | ≤ 1.15（不得有短板）| ≤ 0.85 |
| 内存峰值 | RSS 对比（binary_trees 场景） | ≤ 1.2× wren | ≤ 1.2× |
| 启动时间 | hello world 到首行输出 | ≤ 3 ms | ≤ 3 ms |
| 回归门禁 | 与上一 tag 相比 | 单项劣化 ≤ 5% | 同 |

阶段目标（诚实排期，允许逐版收敛，但 **v0.6 前必须达到 1.00×**）：

| 版本 | 综合分预期 | 主要手段 |
|---|---|---|
| v0.2 纯 switch 解释器 | 2.5–3.5× | 仅正确性，不做优化 |
| v0.4 平坦化 + 预解码 + TOS 缓存 | 1.4–1.8× | §19.5 ①②③ |
| v0.5 超指令融合 + 内联缓存 + 紧凑对象 | 1.05–1.25× | §19.5 ④⑤⑥⑦ |
| v0.6 Baseline JIT | **0.70–0.90×** | §19.5 ⑧ |

### 19.4 差距分析：为什么栈机会天然慢于 Wren

Wren 的字节码是**槽位式（register-window）**，一条指令可同时指定多个操作数槽；
而我们要 1:1 复刻的 wasm 是**纯栈机**，同一语义需要更多指令与更多次分发：

```wat
;; cupel: a = b + c * d      （wasm 栈机，7 条）
local.get $c ; local.get $d ; i32.mul ; local.get $b ; i32.add ; local.set $a
;; Wren 等价（槽位式，约 4 条）
MUL  r2, r3, r4 ; ADD r1, r2, r5 ; STORE ...
```

量化模型：设 Wren 每条指令平均成本 1.0 单位，我们的额外开销来自

| 开销源 | 倍数贡献 | 说明 |
|---|---|---|
| 指令条数增多（栈机显式 push/pop） | ×1.3–1.5 | 可用**超指令融合**吃回大半 |
| 操作数栈内存往返（spill/reload） | ×1.2–1.4 | 用**栈顶缓存（TOS in host register）**消除 |
| 立即数 LEB128 解码 | ×1.1–1.2 | **一次性预解码**为定长结构体数组 |
| 边界检查 / 校验残留 | ×1.05 | 校验已前置，运行时零校验 |
| 间接调用（call_indirect）| 按场景 | 用**内联缓存**降为单次比较 |

合计理论倍数 ≈ 1.5–2.0×；这也是为什么**必须**做 §19.5 的工程优化，否则"看齐 Wren"不可能达成。

### 19.5 达标技术路线（按性价比排序，逐项有验收）

| # | 技术 | 做法 | 预期收益 |
|---|---|---|---|
| ① | **平坦化 + 预解码** | 加载期把 Code 段解码为 `struct Instr { Op op; u32 a, b; }` 数组；local 索引→帧偏移、分支目标→指令下标、调用→函数指针全部预解析 | 消除 LEB128 与查表，−15~25% |
| ② | **间接线程化分发** | GCC/Clang 用 computed goto（`&&label` 表）；MSVC 用 `switch` + `[[likely]]`（或 tail-call 展开）| −10~20% |
| ③ | **栈顶缓存（TOS caching）** | 解释器维持 `reg acc` 保存栈顶 1–2 个值，`local.get/push/pop` 直接走寄存器；栈只在溢出时写回 | −10~20%，消除大部分内存往返 |
| ④ | **超指令融合** | 窥孔阶段把高频序列合成一条内部超指令（`local.get;local.get;add` → `add_rr`；`local.get;const;add` → `add_ri`；`br_if`+比较 → `cmp_br`）| −15~25% |
| ⑤ | **类型特化快路径** | 为 i32/i64/f64 各生成一套指令实现（模板实例化），避免运行期类型分支 | −5~10% |
| ⑥ | **内联缓存（IC）** | `call_indirect`（虚函数/函数值）与字段访问加 1–2 级 IC：命中即单次比较跳转 | 面向对象基准 −20~40% |
| ⑦ | **分配器与对象布局** | TLAB bump 分配（3 条指令完成 new）、字段偏移编译期常量折叠、对象头与首字段同 cache line | GC 密集基准 −10~20% |
| ⑧ | **Baseline JIT** | 逐条模板拼装为机器码（栈机 → 寄存器映射天然一对一），保留解释器作为回退 | 整体 1.5–2×，反超 Wren |

> 优化纪律：每一项都要有 `Tests/Unit/interp/` 下的**语义等价测试**（同一程序在
> "未优化/优化后"两条路径输出必须逐字节一致），以及 `tools/bench` 的前后对比数据。
> 任何优化若造成语义差异（NaN 传播、trap 时机、求值顺序）一律回滚。

### 19.6 明确禁止的"跑分手段"

1. 对基准函数名/数据规模做编译器特判；2. 跳过 GC 或把 GC 计入"启动时间"；
3. 改变语言语义（如把 `f64` 常量折叠成整数）；4. 用多线程并行化单线程基准；
5. 关闭 trap 检查换取速度（越界必须 trap）；6. 只报最优值不报中位数。

违反任一条，成绩作废并按架构回归处理——**性能口径必须与语义口径同时成立**。

### 19.7 基准套件（`tools/bench/`，随仓库演进）

| 基准 | 移植来源 | 主要压力 | 备注 |
|---|---|---|---|
| `method_call` | Wren bench | 动态分发、调用开销 | 直接对标 0.12s 项 |
| `deltablue` | Wren bench | 对象创建、字段访问、IC | 对标 0.13s 项 |
| `binary_trees` | Wren bench | 分配速率、GC 吞吐 | 对标 0.22s 项，必测 RSS |
| `fib` | Wren bench | 递归调用、i32 快路径 | 对标 0.20s 项 |
| `fannkuch` / `nbody` / `spectral_norm` | benchmarks game | 数组/浮点循环 | 防"只针对 4 项调优" |
| `map_string` / `string_build` | 自建 | 哈希表、字符串拼接 | 覆盖 stdlib 热点 |
| `gc_stress` | 自建 | 短命对象洪流 | 验证 GC 不成为瓶颈 |
| `thread_scaling` | 自建（§6） | 8 核并行效率 ≥ 6.5× | 单独报告，不混入单线程比值 |

CI：每晚跑一次完整套件，结果存 `bench/history/*.json` 并生成趋势图；PR 触及 `interp/`、`lower/`、
`rt/` 时强制跑快速子集（`method_call` + `fib`）做回归门禁。

### 19.8 与 GC / 多线程的交互口径

- **基准默认单线程**（与 Wren 可比），GC 开启（默认参数），**STW 计入执行时间**——
  不允许"暂停不计时"的自欺口径。
- 另设 `--gc=off`（仅泄漏，供分析）与 `--gc=stress`（每次分配都触发）两个对照模式，
  分别用于定位 GC 成本上限与正确性验证。
- 多线程性能单独用 `thread_scaling` 报告（并行效率、锁竞争、STW p99），**不并入** Wren 比值，
  避免用并行度粉饰单线程性能。
- 内存峰值（RSS）与耗时同时门禁：不能靠"多占 5 倍内存"换速度。

---

## 20. 文档体系：使用指南按章落入 `docs/`

> **硬约束**：交付物必须包含一部**可查阅、可执行、与实现同版本**的中文使用指南；
> **每一章是一个独立 Markdown 文件，放在 `docs/` 下**，不得写成一坨巨型单文件。

### 20.1 目录规范

> 落地状态：`docs/README.md`（总目录 + 章节表 + 阅读路径）与 `docs/guide/_template.md`（七段式模板）
> 已建立，后续按章填充正文。

```
docs/
├── README.md                  # 指南总目录（章节导航 + 阅读路径 + 版本对应表）
├── guide/                     # ★ 使用指南正文，一章一文件
│   ├── 01-install-and-run.md          # 安装、构建、hello world、REPL 十分钟上手
│   ├── 02-basic-syntax.md             # cpp2 语法基础：:= / 类型右置 / 表达式导向
│   ├── 03-types-and-values.md         # 内建类型、字面量、string、布局与 C++ 对齐
│   ├── 04-functions-and-parameters.md # in/inout/move/out/forward、函数值、lambda
│   ├── 05-classes-and-objects.md      # class/this/operator=/继承、对象布局
│   ├── 06-control-flow.md             # if/while/for/is/as、表达式化控制流
│   ├── 07-errors-and-safety.md        # expected、四通道错误模型、unsafe 块边界
│   ├── 08-collections-and-stdlib.md   # vector/map/string/slice、std 模块
│   ├── 09-concurrency.md              # go/thread/mutex/condvar/atomic/chan（对应 §6）
│   ├── 10-host-interop.md             # 宿主注册类型与函数、双向调用（对应 §9）
│   ├── 11-ownership-and-raii.md       # ★ RAII 是唯一销毁机制、三类对象、GC 边界（§22）
│   ├── 12-exceptions.md               # ★ throw/try/catch/rethrow、异常安全、trap 不可捕获（§23）
│   ├── 13-repl-and-cli.md             # ★ REPL 用法/命令/续行/中断、CLI 选项与退出码（§24）
│   ├── 14-embedding.md                # 嵌入宿主程序、生命周期、线程 attach
│   ├── 15-bytecode-and-wasm.md        # 产物 .wasm、与 wasm 工具链互操作、限制
│   └── 16-performance-tuning.md       # 性能写法建议、基准方法（对应 §19）
├── reference/                 # 语言参考（按语法条目组织，非教程）
│   ├── grammar.md                     # EBNF 全文（与 parse.h 同步）
│   ├── builtins.md                    # 内建类型/函数/原语清单
│   └── bytecode.md                    # 指令表 + 与 wasm 规范章节对照
├── internals/                 # 实现内幕（供贡献者）
│   ├── architecture.md  ├── gc.md  ├── scheduler.md
│   └── modules.md  ├── testing.md
└── features/                  # 特性提案与设计记录（对应 §18 的 feature_id）
```

### 20.2 写作规则（每章统一结构）

每章必须包含以下小节，缺项即文档不合格：

1. **本章目标**（3 行内说明读者能学到什么）；2. **前置知识**（指向前面章节）；
3. **可运行示例**（每段代码必须能直接 `cupel run` 通过）；4. **要点讲解**（配输出结果）；
5. **常见错误**（错误码 + 报错原文 + 修法）；6. **与 C++ 的差异**（若涉及，避免 C++ 程序员踩坑）；
7. **延伸阅读**（指向 `reference/` 或 `internals/`）。

行文约定：中文正文 + 英文术语首次出现给中文对照（如"写屏障（write barrier）"）；
所有示例用 cpp2 语法，禁止出现与实现不符的伪代码；每章顶部标注"适用版本 vX.Y"。

### 20.3 示例可执行门禁（文档不许腐烂）

- `docs/**/*.md` 中标记为 ```` ```cpp2 run ```` 的代码块由 `tools/docexec` 抽取，
  逐块编译 + 运行，比对紧邻的 `<!-- output: ... -->` 期望输出；
- CI 任务 `docs-check`：① 代码块全部可执行；② 内部链接无死链；③ 每章存在且出现在 `docs/README.md` 目录中；
  ④ 章节引用的 `feature_id` 在 `feature_map.tsv` 中为 `done`（文档不得描述未实现特性）；
- 版本发布时生成 `docs/CHANGELOG-guide.md`（本章新增/修改条目），tag 说明链接之。

### 20.4 文档与实现的同步责任

| 变更 | 必须同批更新的文档 |
|---|---|
| 新增语法/语句 | `docs/reference/grammar.md` + 对应 `docs/guide/NN-*.md` 小节 |
| 新增内建原语/类型 | `docs/reference/builtins.md` + 相关指南章 |
| 字节码指令/编码调整 | `docs/reference/bytecode.md`（含规范章节引用）|
| 并发原语语义变化 | `docs/guide/09-concurrency.md`（**基线特性，改动需评审**）|
| 性能策略/达标线变化 | `docs/guide/13-performance-tuning.md` + §19 |

> 文档优先级等同代码：**没有文档的特性视为未交付**（与 §18"没有测试的特性不存在"同构）。

### 20.5 发布形态

- 主要形态：仓库内 Markdown（离线可读，`docs/README.md` 为入口）。
- 可选形态：用 mkdocs-material 生成静态站点发布到 GitHub Pages（**仅文档构建的 dev 依赖**，
  不影响运行时零依赖原则；若坚持零依赖，可用 `tools/docgen` 自行拼装 HTML）。
- 每个 tag 归档一份 `docs-<version>.zip`，保证用户拿到的指南与二进制同版本。

---

## 21. 内存正确性：ASan 零缺陷硬约束（0 UAF）

> **判定标准**：在 `asan` / `asan-strict` 预设下跑完整测试套件（含 `CUPEL_GC_STRESS=1` 复跑），
> **必须 0 条 ASan 报告、0 字节 LSan 泄漏**。出现 1 条即阻断合并，**不接受任何抑制白名单**——
> 若确实无法修复，只能降级为设计变更（移除该优化/该分配路径），而不是 `__attribute__((no_sanitize))`。

### 21.1 为什么默认 ASan 在本项目基本失效

这是本章存在的唯一理由。ASan 的检出能力建立在「它知道每块内存的分配与释放边界」上，
而本项目的三条内存路径**全部绕过了 ASan 的视野**：

| 路径 | 对 ASan 而言是什么 | 后果 |
|---|---|---|
| Slab/bump 分配器（§4）| 一次巨大的 `malloc`，内部从不再调 `free` | 所有越界与 UAF 都在同一合法块内 → **静默** |
| 线性内存（wasm 64KiB 页）| 一次巨大的 `malloc`，靠 i32 offset 索引 | `i32.load` 越界仍在合法块内 → **静默** |
| 协程帧（arena 切分，§2.4.6）| 一次大 `malloc` 的内部切片 | 帧归还后访问 → **静默** |

结论：**"跑过 ASan 没报"在本项目是零信息量的**。要让 ASan 真正工作，必须主动把自研堆的
内部边界**告知**它——这就是 poison/unpoison 协议，也是本章全部工程量的来源。

### 21.2 让自研堆对 ASan 可见：poison 协议

`cupel.rt:heap` 必须实现 `Poisonable` 概念，把对象级边界翻译成 ASan 的内存标记：

```cpp
// modules/cupel.rt.heap.cppm
module;
// 编译器工具链头（非第三方库），已在 §17.5 例外清单登记
#include <sanitizer/asan_interface.h>
export module cupel.rt:heap;
import std;

namespace cupel::rt::detail {
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
  inline constexpr bool kAsan = true;
#else
  inline constexpr bool kAsan = false;
#endif
  // ASan 未启用时是空 inline，零成本；启用时直接映射到运行时
  inline void poison(void* p, size_t n) noexcept {
      if constexpr (kAsan) { __asan_poison_memory_region(p, n); }
  }
  inline void unpoison(void* p, size_t n) noexcept {
      if constexpr (kAsan) { __asan_unpoison_memory_region(p, n); }
  }
}

// 分配：先把对象区域"解锁"，再交出去
void* Slab::allocate(size_t size, size_t align) noexcept {
    void* p = bump_.allocate(size, align);
    detail::unpoison(p, size);        // ① 必须，否则新对象首次访问即误报
    debug::surround_with_redzone(p, size);   // ② Debug：前后 16B 红区，抓对象内溢出
    return p;
}

// 回收：立刻毒化，任何残留引用下一次访问即 UAF 报告
void Slab::deallocate(void* p, size_t size) noexcept {
    debug::check_redzone(p, size);
    detail::poison(p, size);          // ③ 核心：把"逻辑悬垂"变成"立即可见"
    if (p == bump_.top()) { bump_.rewind(size); }
    else { graveyard_.push(p, size); }        // 非 LIFO（见 §2.4.6 缺陷 F-1）
    quarantine_.push(p, size);        // ④ 延迟重用，见 21.3
}
```

三条必须遵守的配对规则（违反其一就产生假阴性或假阳性）：

1. **allocate 必须 unpoison**，即使这块内存刚从 `deallocate` 的 poison 里回来——
   `bump_.rewind()` 会让地址重新可用，忘记 unpoison 就是「新对象一写就崩」的假阳性。
2. **poison 必须是 per-object 粒度**，不能整 slab 一次 poison。
   整块 poison 只能抓跨 slab 边界的错误，抓不到「同一 slab 内 A 已回收、B 还活着、访问 A」这类最常见的 UAF。
3. **poison 必须在写入生命周期终点之后立即执行**（`deallocate` 内第一步），
   而不是等下次 GC——延迟毒化等于给了 bug 一个存活窗口。

### 21.3 quarantine：把 UAF 窗口从纳秒拉宽到必现

最典型的 UAF 之所以难查，是因为「释放后立刻重新分配」：新对象占据同一地址，
访问它完全合法，bug 静默。ASan 自带 quarantine，但**只对 `malloc/free` 生效**——
我们的 slab 在它眼里是一个永不释放的大块，所以必须自建：

- 释放的对象先进入 **quarantine 环形队列**（默认 256 个对象 / 4 MiB，取大者），
  期间物理内存**不重用、保持 poisoned**。
- 只有队列溢出时才真正回收到可分配池。
- `CUPEL_QUARANTINE_MB` 可调；`asan-strict` 预设下默认拉到 64 MiB，进一步压缩「地址被复用」的概率。
- 代价：内存占用上升（Debug 可接受），吞吐下降（**因此绝不在 ASan 构建下跑 §19 基准**）。

### 21.4 `start_lifetime_as` 与 ASan 的契约

`std::start_lifetime_as<T>` 只开启生存期、不做初始化、不碰 ASan 标记。由此得到两条硬性契约：

| 契约 | 说明 | 违反后果 |
|---|---|---|
| 构造前区域必须 unpoisoned | 用 `__asan_address_is_poisoned(p)` 在 Debug 断言 | 后续访问误报，或编译器把访问折叠导致 UB 静默 |
| 区域内必须 value-initialize | `start_lifetime_as` 不写字节，必须先 `memset`/`std::uninitialized_value_construct` | 读到上一位租客的脏数据（逻辑 bug，ASan 不管）|

```cpp
template <class T, class... Args>
    requires (std::is_aggregate_v<T> || std::is_trivially_copyable_v<T>)
auto make(Args&&... args) -> T* {
    constexpr size_t sz = sizeof(T), al = alignof(T);
    void* raw = heap_.allocate(sz, al);            // 内部已 unpoison
    debug::assert_unpoisoned(raw, sz);             // §21.4 契约一
    std::memset(raw, 0, sz);                       // §21.4 契约二（逐位归零）
    T* obj = std::start_lifetime_as<T>(raw);       // 不调构造函数
    if constexpr (sizeof...(Args) > 0) { *obj = T{std::forward<Args>(args)...}; }
    return obj;
}
```

> 顺带说明：`start_lifetime_as` **要求**指针指向正确对齐的存储（§4 关键不变式）。
> `asan` 预设额外开 `-fsanitize=alignment`，把误对齐从"x86 上碰巧能跑"变成硬失败。

### 21.5 协程帧的 UAF（本项目最危险的一类）

对称转移（§2.4.6）意味着 `await_suspend` 返回的 handle 可能指向**已归还的帧**。
这是本项目最隐蔽的崩溃源，因为它在单线程、小输入下几乎不复现。帧头必须自带自证信息：

```cpp
struct FrameHeader {
    std::uint64_t magic;      // 0xC0FFEE5EED5EEDull
    std::uint32_t state;      // 0=running 1=suspended 2=done 3=freed
    std::uint32_t epoch;      // arena 世代号
    FrameHeader*  continuation;
    std::size_t   bytes;
};
```

- **归还即毒化**：`deallocate` 把 `state=freed` 后 poison 整帧；任何 `resume` 到已毒化帧 → ASan 立即报。
- **magic 校验**：Release 构建（无 ASan）也能在 `resume` 前 `assert(hdr->magic == kMagic)`，
  把「静默跳进垃圾」变成确定性 abort。ASan 下 magic 会随 poison 一起不可读，等价于同一道防线。
- **epoch 检查**：arena 整体 reset 会一次性毒化全部帧，因此**必须**保证 reset 时无存活帧；
  存活帧的 `epoch` 与 arena 世代不符即断言失败（这是 Debug 抓「arena 提前 reset」的唯一手段）。
- **frame registry**（仅 Debug）：线程局部登记活动帧，支持「帧泄漏」「帧重复归还」两类检测。

### 21.6 线性内存：offset 越界是本项目最大的盲区

wasm 线性内存是一个 `std::byte*` + i32 偏移，ASan 完全看不见 offset 越界。
三层防御，缺一不可：

| 层 | 机制 | 生效范围 | 代价 |
|---|---|---|---|
| ① 语义层 | 解释器对每条 `load/store` 做 `effective_addr + width <= mem_size` 检查（wasm 规范本来就要求 trap）| 全构建 | 每条访存 1 次比较（可预测分支，≈0）|
| ② 标记层 | `memory.grow` 后对新增页 unpoison；对 `[mem_size, reserve_limit)` 区域**常驻 poison** | asan 预设 | poison 一次 O(页数) |
| ③ 硬件层 | `CUPEL_MEM_GUARD=1`：每 64KiB 页独立映射，页尾跟 `PROT_NONE` guard page | 仅 Debug | 每次 grow 一次 mmap，慢 |

第 ③ 层是为「①有 bug 时的兜底」准备的——如果解释器漏了一条边界检查，guard page 会给出
确定的 SIGSEGV 而不是静默读写宿主内存。第 ② 层让 ASan 能报出「越界但仍在 reserve 内」这类
最容易被忽略的情况。

### 21.7 GC 与 poison 的时序：把「GC 标记错误」变成「立即崩溃」

这是 ASan 在本项目**最大的附加价值**：三色标记或写屏障写错时，典型症状是「对象被提前回收，
mutator 读到已死对象的内容」——没有 ASan 时这表现为随机脏数据/幽灵 bug；有了 per-object poison，
它变成一条确定的 UAF 报告，直接指向出错的对象地址。

时序约束（写进 `cupel.gc` 的注释与断言）：

1. **标记阶段只读，不 poison**；扫描到的对象必须保持 unpoisoned。
2. **清除阶段才 poison**，且只 poison「本次标记未达」的对象；顺序为：先 flush 写屏障灰队列 → 再判定死亡 → 再 poison。
3. **poison 必须在 STW 窗口内**（或该对象已被证明不可达之后），否则 mutator 的合法访问会被误报。
4. **写屏障正确性验证用例**（§21.10 第 9 条）：故意注释一条 Yuasa/Dijkstra 屏障，
   在 `CUPEL_GC_STRESS=1` 下必须 100% 触发 ASan 报告。**这条用例本身就是 0 UAF 的证据**——
   它证明 poison 确实在生效，而不是我们跑了半天什么都没测到。

### 21.8 诚实边界：ASan 抓不到什么

| 缺陷类型 | ASan 能否检出 | 本项目的应对 |
|---|---|---|
| 自研堆内的 UAF / 溢出 | 仅在实现 §21.2 协议后**能** | §21.2 + §21.3 |
| 线性内存 offset 越界 | **不能** | §21.6 三层 |
| 数据竞争导致的对象提前释放 | **不能**（时序问题）| TSAN 预设 + §6.7，两者必须同时绿 |
| 读到未初始化内存 | **不能**（需 MSan）| 可选 `msan` 预设（需全工具链 instrument，暂列 v0.6 后）|
| 原子操作访问已 poison 区域 | 行为未定义，可能不报 | 规避：共享对象不进 slab poison 路径（§6.3 `shared` 单独管理）|
| 逻辑悬垂（引用已死但地址仍合法）| 仅在对象被 poison 时能 | §21.3 quarantine 拉宽窗口 |

**结论**：0 UAF 是 ASan + TSAN + GC stress 三者叠加的结论，任何一项单独绿都不算数。

### 21.9 构建矩阵（基准与检测必须物理分离）

| 预设 | 关键开关 | 用途 |
|---|---|---|
| `bench` | `-O2`，**无任何 sanitizer** | §19 性能基准的唯一合法构建 |
| `release` | `-O2 -DNDEBUG` | 发布二进制 |
| `asan` | `-O1 -fsanitize=address,undefined -fno-omit-frame-pointer` | 日常 CI 必跑 |
| `asan-strict` | 上面 + `-fsanitize-address-use-after-scope` + `ASAN_OPTIONS=detect_stack_use_after_return=1:quarantine_size_mb=64:strict_string_checks=1:detect_leaks=1` | nightly + 发版前 |
| `tsan` | `-O1 -fsanitize=thread` | 并发用例（§6）|

> **绝不混用**：用 `asan` 构建跑 Wren 对比基准会得出 2–3× 的错误结论，直接违反 §19.2 方法学第 1 条。
> CI 中 `bench` job 与 `asan` job 必须使用不同 build 目录，且 `bench` job 断言
> `CMAKE_CXX_FLAGS` 中不含 `sanitize`（防止误配）。

**退出码对齐（§18.7.7）**：`asan` / `asan-strict` 的 `ASAN_OPTIONS` 追加 `exitcode=4`，
`ubsan` 的 `UBSAN_OPTIONS` 追加 `halt_on_error=1:exitcode=3`，使「`4` = 内存/硬件类、
`3` = 契约类」在两套构建里同义。ASan 死亡时 `fatal_trap.txt` **不产生**（ASan 先接管），
CI 用「退出码 + 文件是否存在」两列就能分流，不必人读日志。

### 21.10 必测 UAF 场景清单（`Tests/Unit/mem/`）

| # | 场景 | 期望 |
|---|---|---|
| 1 | 对象回收后立即写 | ASan UAF 报告 |
| 2 | 对象回收后、quarantine 窗口内读 | ASan UAF 报告（**不能**因地址复用而静默）|
| 3 | handle 过期（generation 不匹配）| 校验失败返回 `Error`，而非崩溃 |
| 4 | 协程帧归还后 `resume` 其 handle | ASan UAF / magic 断言 |
| 5 | arena reset 后访问旧对象 | ASan UAF + epoch 断言 |
| 6 | `i32.load` 越过 `mem_size` | 语义层 trap（非 ASan）|
| 7 | `memory.grow` 后访问新页 | **必须合法**（防 unpoison 遗漏的假阳性）|
| 8 | slab `rewind` 后重新分配并访问 | **必须合法**（防 poison 未解） |
| 9 | 注释掉一条写屏障 → GC stress | 必须 100% 触发 ASan 报告 |
| 10 | TLAB 换出后访问旧 TLAB 对象 | ASan UAF |
| 11 | 宿主 `handle<T>` 指向已回收脚本对象 | generation 校验失败 + 不崩溃 |
| 12 | 双重释放 | Debug 断言（redzone/magic 先挡住），Release 下不得静默双入队 |

每个场景一个文件，注册进 `feature_map.tsv`（前缀 `MEM-`），并**必须在 `asan` 预设下通过才算 done**。

### 21.11 代码级施工规则（可静态检查）

1. 堆对象一律经 `rt::make<T>` / `rt::make_array<T>`，禁止裸 `new`（§17.6 已禁，此处升级为：CI 扫描 `new ` 关键字，白名单仅 `rt:heap` 内部）。
2. 任何自定义分配器类型必须满足 `Poisonable` 概念（`poison_range` / `unpoison_range`），否则**不允许被 `make` 使用**（编译期拒绝）。
3. `start_lifetime_as` 调用点必须紧跟 `debug::assert_unpoisoned`（clang-tidy 自定义检查 / 代码评审清单双保险）。
4. 协程 promise 的 `operator new` 必须写入合法 `FrameHeader`，`operator delete` 必须置 `state=freed` 并 poison。
5. 禁止 `reinterpret_cast` 跨越对象边界读写（unsafe 块内除外），CI 用 clang-tidy `-bugprone-casting-through-void` 等规则拦截。
6. `unsafe` 块内的裸指针访问，Debug 构建**重定向到 checked 版本**（带边界与 poison 校验），Release 才走零开销路径。

### 21.12 验收

- `asan` 预设：全测试套件 0 报告 / 0 泄漏。
- `asan-strict` + `CUPEL_GC_STRESS=1`：同上，且 §21.10 第 9 条用例必须真的崩溃（证明检测有效）。
- `tsan` 预设：0 告警（与 §18.5 同一条门禁）。
- 三个 job 全绿才允许打里程碑 tag；任一红则 tag 不允许创建。
- 每次 GC/调度/分配器相关 PR 必须附「ASan 前后对比」，仅改注释类 PR 可豁免。

---

## 22. 所有权与销毁：零开销 RAII（cppfront 原样保留）

> **定位声明（不可协商）**：cupel 的销毁模型就是 cppfront 的模型——**RAII 是唯一的销毁机制**。
> 不搞"GC + 手动 close"的双轨制，更不允许 GC 成为"忘了写析构"的兜底。
> GC（§5、§7）的地位被严格限定：**它只服务一类对象（`@managed` 图结构），
> 且这类对象的存在必须在源码里显式标注**。默认路径上，cupel 与 C++ 一样：没有 GC、
> 没有写屏障、没有对象头、没有运行时析构注册表。

### 22.1 三条不变式

| 编号 | 不变式 | 违反时的表现 |
|---|---|---|
| **I1** | 存储在词法作用域内的对象，**销毁时刻由作用域决定**，与 GC 无关 | 编译期错误（把资源塞进托管对象，见 §22.5）|
| **I2** | 只有 `@managed` 类型的对象可以没有确定销毁时刻 | 默认 `type` 无此豁免，写不出来 |
| **I3** | **不存在第二种清理机制** | 没有 `defer`（§22.7 核实结论）；finalizer 就是托管对象的析构（§22.6）|

"零开销"的第一含义不是"快"，而是**你不为不用的东西付费**。校验方式很硬：
`examples/01`–`06`、`08`–`10` 里没有任何 `@managed`，因此这些程序的产物里
**不含 GC 分配调用、不含写屏障、栈图（`cupel.gcmap`）为空且 GC 从不启动**——
这一点可以 dump 出 wasm 逐条核对（§22.4），不是口头承诺。

### 22.2 三类对象（语法上就能分清）

| 类别 | 声明 | 存储位置 | 语义 | 销毁 | 额外开销 |
|---|---|---|---|---|---|
| **值类型**（默认）| `type` / `@value type` / 内建标量 | 栈帧、内联在父对象、线性内存 | 值语义：拷贝 = 拷贝对象本体 | **确定**，作用域逆序 | **0**（无头 / 无屏障 / 无注册）|
| **资源类型**（仅可移动）| 写 `operator=: (move this)` 析构 + `operator=: (out this, move that)` 移动构造、**不写拷贝**；要显式声明不可拷贝可加 `@noncopyable` | 同上 | **仅可移动**（C++ 规则：声明了移动构造，拷贝构造不生成），持有 OS 句柄 | **确定**，且析构强制 `noexcept` | **0** |
| **托管类型** | `@managed type` 或 `@managed class`（cupel 元函数，§2.5 登记）| GC 堆，变量是 4B 句柄（§4.3）| 引用语义：拷贝 = 拷贝句柄 | **不确定**，不可达后 sweep 时 finalizer | 分配 + 写屏障 + 扫描 |

> **勘误**：v0.9 在这里写过一个 `@resource` 元函数，说它是"cupel 新增的元函数"。
> 核查 `ref/cppfront` 后确认——cppfront **没有** `@resource`（`docs/cpp2/metafunctions.md`
> 的内建清单里只有 `ordered`/`copyable`/`value`/`basic_value`/`struct`/`hashable`/`interface`/
> `polymorphic_base`/`union`/`encapsulated`/`noncopyable`/`singleton`/`autodiff`/`enum`/`flag_enum`/
> `print`/`regex`/`name` 等），而且**也不需要**：cpp2 的类就是 C++ 的类，
> 写了移动构造不写拷贝，类型自然就是 move-only，`File` 不会被误拷贝。
> 所以 `@resource` 已删除，不再新增这个元函数。

### 22.3 销毁时机（六条规则，与 C++/cppfront 一致）

1. **局部对象**：作用域退出时逆序销毁（含 `break`/`continue`/`return`/`goto` 跳出）。
2. **成员**：按声明顺序构造，**逆序销毁**；基类子对象（`this: Base`）与数据成员在同一个
   声明序列里排序，因此"让成员先于基类声明"就能让它的生命期覆盖基类——cpp2 不需要
   `base_from_member` 这类变通（见 `ref/cppfront/docs/cpp2/types.md`）。
3. **`out` 参数**：由**调用方**提供存储并负责销毁；被调用方负责在其中构造。
   这是"保证初始化"的机制，也是"构造失败必须 throw"的根源（§23.1）。
4. **`move` 参数**：所有权随参数转入被调用方，在**被调用方作用域**结束时销毁。
5. **返回值**：按值返回，直接构造到调用方的目的槽（NRVO），**不经过堆**。
6. **全局 / `static` 局部**：`static` 局部首次执行时线程安全初始化，程序退出时逆序销毁；
   普通全局变量是**线程局部**的（§6.3），随线程结束销毁。

反例（必须写进文档与 lint）：在 `dtor` 里 `throw`。cpp2 的析构是 `noexcept`，
抛出即 `std::terminate` 语义；cupel 把它定义为**编译期错误**，不留到运行时。

### 22.4 "零开销"怎么证明（可验收，不许宣称）

| 断言 | 验证手段 | 落点 |
|---|---|---|
| 值类型无对象头 | `sizeof(Vec2) == 16`，与 C++ 逐字节相同；`offsetof` 对齐一致 | `Tests/Unit/lang/layout_test.cpp` |
| 无 GC 分配 | 扫描产物：`examples/01`–`06` 的 wasm 中 `import "cupel" "alloc"` 计数为 0 | `tools/gate/no_gc_imports` |
| 无写屏障 | 扫描产物：无对 `cupel.wb_*` 的 `call` | 同上 |
| 空栈图 | `cupel.gcmap` 节所有帧 bitmap 全 0 或节缺失 | `Tools/Golden` |
| 析构内联 | 循环体内无额外 bookkeeping 指令（对比 C++ 编译同构代码的指令数，差 ≤ 5%）| `tools/bench/raii_vs_cpp` |
| 无运行时析构队列 | 不存在 finalizer 队列 / 引用计数表（对比 JVM/Go 的 finalizer registry）| 代码评审 + 符号扫描 |

这条表的意义：**"零开销 RAII" 在我们这个"自带 GC 的运行时"里是可疑命题**，
所以它必须能被机器验证，否则就退化成营销词。

### 22.5 GC 边界：谁能持有谁（编译期强制）

| 持有者 ↓ / 被持有 → | 值类型 | 资源类型 | 托管类型 |
|---|---|---|---|
| **值类型** | ✅ 内联 | ✅ 内联（最常见） | ⚠️ 允许（存 4B 句柄），该字段必须登记进字段图，否则 GC 扫不到 → 悬垂 |
| **资源类型** | ✅ | ❌ 禁止（资源不可复制） | ⚠️ 同上 |
| **托管类型** | ✅ 内联在堆对象里 | ❌ **默认禁止**（见下）| ✅ 句柄，随类型描述符扫描 |

**"托管对象不得按值持有资源类型"是硬规则**，理由直白：托管对象的销毁时刻不确定，
把 fd / socket / 锁 放进去，等于把"确定释放"换成"某次 GC 之后再说"——
那就不是 RAII 了。真需要时有两条例外通道，且都必须显式写出来：

```cpp2
// 通道 A（推荐）：资源仍由值类型持有在作用域里，托管对象只持有它的"句柄/ID"
{
    f := std::fs::File.open("log.txt");        // 确定性生命周期
    node := Node(7);
    node.sink = f.id();                        // 托管对象只记一个整数 id
    node.emit("hello");                        // 经宿主导航表写回
}                                              // f 在这里关；node 之后被 GC 回收也没问题

// 通道 B（明确接受不确定性）：打上标记，文档与评审必须说明为什么可以晚释放
FinalizingFile: @managed @deferred_release type = { f: std::fs::File = (); }
```

`@deferred_release` 的作用不是让代码能跑，而是**在代码里留下证据**：
grep 这个标记就能列出全部"靠 GC 收尾的资源"，评审时逐条过。

### 22.6 托管对象的析构 = finalizer（约束清单）

`@managed` 类型的 `operator=(move this)` 语义变为 finalizer。以下五条是**语义要求**，
违反者编译期拒绝（能静态判定的）或运行时 trap（不能静态判定的）：

1. **不得 throw**（与普通析构同一条规则）。
2. **不得阻塞**（不许拿锁、不许等 channel、不许 IO 等待）——finalizer 在标记/清扫线程上跑。
3. **不得访问其它托管对象**：目标对象可能已被 finalize（顺序未定义），只能碰自己的内联成员。
4. **不得复活自己**（不得把 `this` 存进任何可达位置）。
5. **至多执行一次**；进程退出时**不保证**执行（`gc::collect()` 后才保证跑过）。

推论：托管对象里的"资源"实际上只有两种安全形态——句柄/ID（通道 A）或
显式接受不确定释放（通道 B）。这条推论写进 `docs/guide/11_ownership.md` 的反例集。

### 22.7 核实结论：cppfront 没有 `defer`，cupel 也不提供

这一节是**勘误**。v0.9 曾写"`defer` 是 RAII 的语法糖，cupel 保留它"，那是我凭印象加的东西，
在 `ref/cppfront` 里查不到依据。核实结果如下（2026-11-18，commit `086c43d`）：

| 核查项 | 结果 |
|---|---|
| `source/lex.h` 关键字表（1142–1161 行）| 无 `defer`。列表为 `alignas…while` + `is`/`as`/`throws` 等，**没有 defer** |
| `grep -rn "defer" source/` | **0 命中** |
| `grep -rn "defer" docs/` | 1 命中，是 `safety.md:86` 的 "null **deference**"，与之无关 |
| `docs/cpp2/` 有无任何作用域退出语句 | 无。cpp2 的清理手段只有析构（`operator=: (move this)`，`types.md:39`）|

**因此删除 `defer`**：语法 100% 复刻 cppfront 是硬约束，"看起来方便"不构成新增语法的理由。
顺带纠正另一处：`std::scope_exit` 属于 C++26 的 `<scope>`，**C++23 没有**，
所以不能再写"脱糖成 `std::scope_guard`"——那个名字在 C++23 里不存在。

需要"离开作用域时执行某动作"时，只有三种合法写法，都不引入新语法：

```cpp2
// ① 用作用域本身（最常见，零成本）
{
    g := std::unique_lock(m);
    work();
}                       // 块结束即解锁

// ② 用已有的 RAII 类型（scoped_lock / unique_lock / fstream / 自有资源类型）

// ③ 自己写守卫类型 —— 它是一段普通用户代码，不是语言特性
OnExit: type = {
    action: std::move_only_function<void()> = ();      // C++23，仅可移动 ⇒ 守卫不可拷贝，不会双跑
    operator=: (out this, f: std::move_only_function<void()>) = { action = f; }
    operator=: (move this) = { if action { action(); } }   // 析构隐式 noexcept
}
// 用法：
_g := OnExit([]{ std::println("bye"); });
```

写自定义守卫时有两条硬限制，必须写进 `docs/guide/11_ownership.md`：
① **析构是 `noexcept`**，动作里 `throw` 就是 `terminate`——所以只能放不会失败的事（解锁、关句柄、计数）；
② **守卫必须不可拷贝**（用 `std::move_only_function` 而非 `std::function`），否则复制一份就执行两次。


### 22.8 移动语义：definite last use（cppfront 原样）

cpp2 的 `move` 参数接受右值，并且**在实参的"确定最后一次使用"处自动移动**，
调用点因此不需要 `std::move`（`ref/cppfront/docs/cpp2/functions.md` 参数表原文：
"automatically moves from every definite last use"）。由此得到两条对我们极有价值的性质：

- **移动后使用是编译错误**（不是 UB）：`02_raii.cp2` 里被注释掉的那一行就是它。
- **移动后源对象必须处于"可析构"状态**：析构函数必须能安全处理"已被移空"的对象
  （句柄置 `-1` / 指针置空），否则等于把 UB 从使用点挪到析构点。

### 22.9 反例集（评审高频错，逐条进 docs）

| # | 反例 | 为什么错 | 正确写法 |
|---|---|---|---|
| 1 | 把 `File` 放进 `@managed` 对象，等 GC 关 | 销毁时刻不确定 → 句柄泄漏窗口不可控 | 通道 A（作用域持有）|
| 2 | 用 GC 兜底"忘了 delete" | 违反 I3，且掩盖所有权设计缺陷 | 值语义 + 作用域 |
| 3 | `dtor` 里 `throw` | 析构为 `noexcept`，展开中再抛 = terminate | 记录错误状态，由显式 `close()` 返回 `expected` |
| 4 | 循环引用 + 值语义（`vector<Node>` 互相持有）| 值语义表达不了环 | 环必须用 `@managed`（§7）|
| 5 | 自己写的守卫里放会失败的动作（I/O、`throw`）| 析构是 `noexcept`，失败即 `terminate` | 守卫只做不会失败的事：解锁、关句柄、计数 |
| 6 | 手工 `close()` 后又依赖析构 | 双重释放风险 | 析构里 `if (valid) close();` 幂等 |
| 7 | 把 `out` 参数当返回值用（不构造就返回）| 违反"保证初始化" | 每条路径都 `=` 赋值，或 `throw` |
| 8 | 复制资源类型（自己写 `operator=: (out this, that)`）| 两个所有者 = 两个析构 | 只写移动构造、不写拷贝（必要时加 `@noncopyable`）|

### 22.10 检查点（评审逐条核对）

1. 任意一段代码，能指出每个对象的销毁时刻；指不出来即为设计缺陷。
2. `@managed` 出现处必须有注释说明"为什么值语义表达不了"。
3. `@deferred_release` 全仓库可 grep 列举，数量应接近 0。
4. 全仓库无 `defer`（grep 应为 0 命中）；清理点全部是析构或作用域边界。
5. 析构全部 `noexcept`；无析构抛出的静态检查告警。
6. 移动后对象状态合法（`Tests/Unit/lang/moved_from_test.cpp`）。
7. 示例 `02_raii.cp2` / `04_value_types.cp2` 输出与注释逐字节一致。
8. `examples/01`–`06` 的产物中 GC import 计数为 0（§22.4 门禁）。

---

## 23. 异常模型（cppfront 原样语义 + wasm EH 落地）

### 23.1 为什么"坚持 RAII"在逻辑上强制"必须保留异常"

C++/cpp2 的构造函数没有返回值。cpp2 的构造是 `operator=(out this, ...)`，
它同样无法把失败"返回"给调用方。于是构造失败只有三条出路：

| 方案 | 后果 |
|---|---|
| 两阶段构造 + `init() -> expected` | 破坏"对象总是有效"这个前提 → 每个成员函数都要处理半初始化状态，RAII 的前提塌了 |
| 可空/`nil` 对象 | 与值语义冲突，等于引入指针语义，且每次解引用都要判空 |
| **构造失败即 `throw`** | 保持"构造成功 ⇒ 不变量成立"，且调用方无需写检查代码 |

**结论**：RAII 与异常是同一个决定的两面。砍掉异常，`out` 参数与"保证初始化"就不成立，
`02_raii.cp2` 里 `LogFile` 的构造函数也就无法表达失败。因此本项目**不做 `-fno-exceptions` 模式**
（cppfront 虽然提供该开关，但那是给 C++ 宿主代码用的；cupel 语义不支持它，见 §23.4 末尾）。

### 23.2 语法（与 cppfront 1:1，逐条对齐 `ref/cppfront`）

```cpp2
// throw 必须带括号 —— 裸写 `throw x;` 是编译错误
throw(ParseError{ .line = 1, .what = "empty" });

// try / catch 用 cpp2 的参数语法；catch(_) 捕获任何异常
try {
    risky();
}
catch(e: ParseError)   { std::println("parse: (e.what)$"); }
catch(e: std::error)   { std::println("io: (e.message())$"); }
catch(e: i64)          { std::println("int: (e)$"); }
catch(_)               { std::println("unknown"); }
```

对齐依据（施工时必须照抄，不许"差不多"）：

| 规则 | 出处 |
|---|---|
| `throw` 后必须跟 `(`，否则报错 | `ref/cppfront/source/parse.h:7014`（错误信息原文："not allowed without parentheses"）|
| `catch` 用普通参数声明语法、支持 `catch(_)` | `ref/cppfront/docs/cpp2/functions.md`（`throw`, `try`, `catch` 一节）|
| `post` 在异常退出时**不求值** | `ref/cppfront/docs/cpp2/contracts.md` |
| `as` 转换失败走异常通道（不是返回 `optional`）| `ref/cppfront/docs/cpp2/expressions.md`（`as` 语义）|

**一处必要的补充**：因为 cppfront 禁止裸 `throw;`，重抛无法用语法表达。
cupel 提供 **`rethrow()` 运行时内建函数**（是函数调用，不是新语法，因此不破坏 1:1）：
它重抛当前正在处理的异常对象**本身**（不拷贝、保留原始栈回溯）。

### 23.3 语义保证（六条，全部可测）

1. **展开即销毁**：栈展开逐帧调用析构，顺序 = 构造逆序，与正常退出完全一致。
2. **构造失败无泄漏**：`operator=(out this, ...)` 中抛异常时，已构造完成的成员子对象
   会被销毁，`this` 本身不算构造成功（调用方不会去销毁它）。
3. **强保证随手可得**：`operator=(inout this, that)` 用 copy-and-swap 写，天然获得强异常安全。
4. **析构不抛**：析构函数 `noexcept`（编译期强制），违反即编译错误。
5. **未捕获 = 干净退出**：打印异常类型 + `what` + 逐帧逻辑栈（含协程链与 G 编号），
   以退出码 `70`（`EX_SOFTWARE`）结束；不打印 C++ 的 `terminate called after throwing`。
6. **不跨越边界**：异常不得穿越宿主 C++ 帧（§9.4 已规定转 trap），
   也不得穿越 G 边界（一个 G 的未捕获异常只终止该 G，并把错误交给它的 join 点）。

### 23.4 零成本落地：映射到 wasm exception handling

**参照已就位**：`ref/wasm-spec` 主分支**已包含**异常处理（与 threads 的缺口不同，
这点已实测核对）：

- `document/core/syntax/instructions.rst`：`try_table` / `throw` / `throw_ref` / `catch` / `catch_all` / `rethrow`
- `document/core/binary/modules.rst`：**tag section 编号 13**（异常类型即 tag，类型为函数类型）
- `document/core/valid/instructions.rst`、`exec/instructions.rst`：校验与执行语义

**lowering 形态**（把"析构责任"编译成嵌套 `try_table`，不用运行时清理栈）：

```wat
;; 源码：{ a := A(); b := B(); may_throw(); }
;; 只给"有清理责任"的作用域加帧（没有析构、不在 try 内的作用域不加）
block $done
  try_table (catch_all_ref $cleanup_b)          ;; 覆盖 b 的作用域
    try_table (catch_all_ref $cleanup_a)        ;; 覆盖 a 的作用域
      call $may_throw
      br $done
    end
  end
end
;; $cleanup_a: call $dtor_a ; throw_ref           （跑完本层析构，继续向外抛）
;; $cleanup_b: call $dtor_b ; br $cleanup_a        （逐层回退，每层只跑自己的析构）
```

三条关键性质：

1. **不抛时零指令开销**：只有块结构与 tag 表，没有逐作用域的寄存器/链表记账
   （这与 Itanium 的 LSDA 思路同构，只是 wasm 的块标签天然承担了表的角色）。
2. **不引入运行时"清理栈"**：所以异常展开不会与 GC 的栈扫描冲突，也不会出现
   "unwind 到一半被 STW 打断"的额外状态。
3. **代码体积是唯一代价**：每层清理作用域 +1 个 `try_table` + 一个 handler 块。
   按 §19 的 code size 预算，异常密集代码预计 +8–15%；缓解手段是只给有清理责任的作用域加帧
   （多数纯计算函数不加），并把这一点纳入 `tools/bench/codesize` 的回归监控。

**不静默降级**：若目标校验器不支持 EH 提案，`cupelc` 直接报错退出，
**不**退化成 `setjmp/longjmp` 或错误码改写——那会产生两套销毁语义，比不支持更糟。

### 23.5 异常 vs `expected` vs trap vs panic（四通道分工）

| 通道 | 用于 | 代价 | 能否捕获 |
|---|---|---|---|
| `expected<T, E>` | **预期内**的失败：文件不存在、解析错误、端口非法 | 返回值里一个 `bool` + 联合体 | 不需要 |
| `throw` | **意外**且跨越调用层的失败：构造失败、不变量被破坏、第三方库报错 | 不抛时 0，抛出时按帧展开 | ✅ `catch` |
| wasm `trap` | 编程错误：越界、除零、`unreachable`、间接调用签名不符 | 0（硬件/ VM 检查）| ❌ **不可捕获**（1:1 wasm 的硬代价）|
| `panic()` | 不可恢复：断言失败、OOM、栈溢出 | — | ❌ 终止并回溯 |

第 3 行必须对用户讲清楚：**cupel 不能 `catch` 越界**（Java 可以，我们不行）。
这是"字节码 1:1 复刻 wasm"的直接后果，写进 `docs/guide/12_exceptions.md` 的第一段。
想要可恢复的越界检查，用 `--checked-bounds`（插桩版本，显式抛 `BoundsError`），
**但它会改变语义与性能，只用于调试，不进入基准构建**。

**契约违反**（`pre`/`post`，见 `06_containers.cp2`）默认抛 `ContractViolation`；
`--contracts=trap|abort|log` 可切换，与 cppfront 的契约处理口子一致。

### 23.6 与并发、协程、宿主的三处接缝

1. **协程（G）**：协程体内 `throw` 时，先销毁该协程帧内的局部对象，再传播到 `co_await`
   的恢复点；G 的未捕获异常记录在 G 结构上，由 `join` 点以 `expected` 形式交回。
2. **真线程**：`thread::spawn` 的函数体未捕获异常 → 该线程终止，异常存进 `join()` 结果；
   不允许"某个线程静默死掉而主线程不知道"。
3. **宿主边界**：任何 C++ 异常穿越 thunk 立即转 trap（§9.4），因为 wasm 帧无法承载
   C++ 的展开协议；反向（脚本异常传到宿主）由 thunk 捕获并转 `std::expected` 返回。

### 23.7 性能预算与验收

| 指标 | 目标 |
|---|---|
| `try` 块无异常时开销 | 0 条额外指令（可 dump 验证）|
| `throw` + 展开（深度 10 帧）| ≤ 2µs（含析构调用）|
| 异常密集代码体积增幅 | ≤ 15%（`tools/bench/codesize` 监控）|
| 未捕获异常退出 | 打印完整逻辑栈（含协程链），退出码 70 |

### 23.8 测试清单（`Tests/Unit/lang/`）

`dtor_order_test` / `dtor_on_unwind_test` / `ctor_fail_no_leak_test` / `copy_swap_strong_test` /
`throw_syntax_neg_test`（裸 `throw x;` 必须编译失败）/ `catch_order_test` /
`rethrow_identity_test`（重抛对象地址不变）/ `post_not_on_exception_test` /
`contract_violation_test` / `thread_uncaught_test` / `eh_codesize_test`（体积回归）。

---

## 24. 命令行与 REPL

### 24.1 CLI 表面（`cupel` 一个二进制，行为由"有没有位置参数"决定）

```bash
cupel                       # 无参数 + stdin 是终端 → 进入交互 REPL
cupel path/to/x.cp2         # 有脚本路径 → 编译并直接运行（最常用形态）
cupel x.cp2 a b c           # 脚本之后的位置参数原样传给 args（脚本内 args[1..]）
cupel -                     # 从 stdin 读整段脚本执行（支持管道）
echo 'std::println("hi");' | cupel -    # 等价：stdin 非终端时自动按脚本模式
cupel -e 'std::println(1+2);'           # 单表达式/单语句执行，不进 REPL
```

| 选项 | 作用 |
|---|---|
| `--check` | 只做词法/语法/语义/校验，不执行（CI 与编辑器集成用）|
| `--emit wasm\|wat\|ast\|tokens\|mir` | 输出中间产物（`wat` 走 §7 反汇编器；`mir` 是 §26 的优化后 IR，用于核对"没用的代码真被删了"）|
| `--opt=O0\|O1\|O2\|Os` | 优化档位（默认 `-O2`；REPL 用 `-O1`，§26.5）|
| `--opt-stats` | 每个 pass 打印消除的指令/块/局部数量（§26.5 可观测出口）|
| `--verify-ir` | 每个 pass 后校验 IR 不变量（Debug 构建默认开，§26.6）|
| `--time` | 打印编译耗时 / 执行耗时 / GC 暂停统计 |
| `--gc=off\|on\|stress` | 对照实验用（§19.8 要求基准必须能关 GC 复跑）|
| `--gc-stats` | 退出时打印堆与回收统计 |
| `--max-depth N` / `--max-parse-bytes N` | 覆盖 §2.4.6 的前端预算 |
| `--no-color` / `--color=auto\|always\|never` | 诊断着色（尊重 `NO_COLOR`）|
| `--contracts=throw\|trap\|abort\|log` | 契约违反处理（§23.5）|
| `--checked-bounds` | 调试用越界插桩（§23.5，不进基准构建）|
| `--` | 之后的全部参数原样交给脚本，不再被 CLI 解析 |

退出码约定：`0` 成功、`1` 未捕获异常/脚本返回非零、`2` 用法错误、
`65` 编译期诊断（`EX_DATAERR`）、`70` 未捕获异常（`EX_SOFTWARE`）、
`124` 被 Ctrl-C 中断的超时/死循环（与 `timeout(1)` 对齐）。

### 24.2 第一原则：REPL 不许有第二条执行路径

REPL 最容易腐化的方式，是"为交互式单独写一套轻量解释器"。一旦如此，
REPL 里能跑的语法与 `cupel file.cp2` 能跑的语法必然分叉，测试也只覆盖一边。
因此定死：**REPL 复用同一条 `syntax → sema → lower → validate → interp` 流水线**，
唯一差别是 lowering 的一个模式开关（顶层绑定落到内存槽而非栈槽，见 §24.3）。

对应的验收是一条硬测试：同一段代码分别用 `cupel file.cp2` 与
`cat file.cp2 | cupel -` 跑，**stdout 必须逐字节相同**；
再把它逐行喂给 REPL，**最终状态与输出亦须相同**（`Tests/Unit/cli/repl_equivalence_test.cpp`）。

### 24.3 REPL 架构：会话模块 + 保留线性内存 + REPL frame

交互式的本质矛盾：wasm 模块一旦实例化就不可变，而用户想不断追加定义。

```
Session 的三件持久状态
├── module_   持续增长的 wasm 模块（声明累积：type / fn / global）
├── memory_   一块持续存在的线性内存（新实例通过 import memory 接管，堆不重建）
└── toplevel_ 顶层名字 → (REPL frame 偏移, 类型)，实现"上次定义的变量这次还在"
```

三类输入的处理各不相同：

| 输入 | 处理 | 为什么这样做 |
|---|---|---|
| **声明**（`type` / 函数 / 全局）| 追加进会话模块 → **重建实例**（import 旧内存）| 声明改变模块结构，wasm 不支持热加函数 |
| **语句/表达式** | 生成新函数 `__repl_step_N` 追加进模块 → 调用它 | 与脚本顶层语句走同一段 lowering |
| **顶层绑定** `x := 3` | 编译成写 **REPL frame** 的一个槽，而不是栈槽 | 栈帧随调用结束消失；内存槽能活到下一次输入 |

三个必须写进实现的坑（不写就会在第三周返工）：

1. **data 段会覆盖活堆**。wasm 实例化时会把 active data 段写进（哪怕是 import 来的）内存，
   重建实例就会把上一轮的堆对象冲掉。解决办法：会话模块**不使用默认的 active data 段**，
   由 runtime 在重建后只把"本轮新增的常量"增量写入会话分配器划出的新区间。
2. **globals 会被重置**。重建前把 mutable globals 快照到线性内存的保留区，重建后写回；
   `thread_local` 形态的 global 每线程各快照一份（§6.3）。
3. **重建成本随会话增长**。v0.1 直接全量重编译（预算：2000 行会话 < 20ms，用户无感）；
   v0.3 改为增量：只重编新增声明并复用已生成的函数体（BMI/IR 缓存），把重建压到 < 3ms。

### 24.4 行编辑：自研，零依赖（与 §2.4 同一套洁癖）

不引入 readline / libedit / replxx（理由与禁外部解析器同源：供应链与可移植性）。
`modules/cupel.cli.lined.cppm` 约 300 行，只做四件事：

- 原始模式按键读取（Windows `ReadConsoleInputW` / POSIX `termios` + `read`）；
- 光标移动与编辑：`←/→`、`Home/End`、`Ctrl-A/E/B/F/K/U/W`、`Backspace/Delete`；
- 历史：内存环形 + `~/.cupel_history`（默认 1000 条，`CUPEL_HISTORY` 可覆盖路径）；
- Tab 补全：标识符（来自当前会话符号表）、`:` 命令、文件路径（`:load` 用）。

非 TTY（管道/重定向）时**自动禁用行编辑与提示符**，按脚本模式整段读取——
这样 `printf '...' | cupel` 与 CI 里的脚本化测试都不需要伪终端。

### 24.5 多行与续行：由 parser 判定，不许数括号

判定标准只有一条：**parser 在输入结束处仍处于未闭合结构 → 需要更多输入**。

```cpp
enum class ParseStatus { ok, error, incomplete };   // incomplete ≠ error
```

必须由 parser 给出（而不是统计 `{`/`(` 的个数），因为字符串字面量、raw string、
注释、字符串插值 `(expr)$`、块注释都会骗过计数器。REPL 里的表现：

```
cupel> main: () = {
...>     std::println("hi");
...> }
hello from cupel
```

`...>` 提示符即 `incomplete` 状态；一旦解析成功就整体执行并清空缓冲。
若中途出现真错误，立即报错并清空缓冲（不把用户困在续行里），
同时把已输入的文本存入历史，便于用 `↑` 改。

### 24.6 REPL 命令（`:` 前缀，不占用语言语法）

| 命令 | 作用 |
|---|---|
| `:help` | 命令列表 + 键位 |
| `:quit` / `:q` | 退出（同 `Ctrl-D`）|
| `:type <expr>` | 只做语义分析，打印表达式类型（不执行）|
| `:tokens <line>` / `:ast <line>` | 打印 token 流 / AST dump（前端调试）|
| `:wat` | 打印当前会话模块的反汇编（`--emit wat` 的交互版）|
| `:gc` | GC 统计 + 立即 `gc::collect()` |
| `:time on\|off` | 每条输入的编译/执行耗时 |
| `:load <file>` | 读入脚本文件并按行执行（等价于粘贴）|
| `:save <file>` | 把整个会话导出为合法 `.cp2`（声明 + 顶层绑定重放）|
| `:reset` | 清空会话（丢弃模块与内存，重新开始）|
| `:history` | 打印历史（可配合 `:load` 存成脚本）|

`:save` 是刻意设计的：**REPL 只是原型工具，产物必须能落成文件**。
导出的 `.cp2` 必须能被 `cupel file.cp2` 直接跑通且输出一致（同 §24.2 的等价测试）。

### 24.7 中断与信号

- `Ctrl-C`：① 输入行内 → 丢弃当前行，回到空提示符；② 执行中 → 置中断标志，
  VM 在下一个 safe-point（§5.4）触发 `Interrupted`，脚本栈按 §23 正常展开（析构照跑），
  会话保持可用；③ 3 秒内连按两次 → 强制中止进程（避免卡在无 safe-point 的死循环里）。
- `Ctrl-D`：空行时退出；有未提交内容时提示"再按一次退出"。
- `SIGTERM`：同 `Ctrl-C` 的执行中路径，展开后退出码 `143`。

### 24.8 诊断呈现（复用编译器渲染器，不另写）

```
cupel> x := 1 +;
          ^
E_SYN_0002: expected expression after binary operator '+'
  --> <repl>:1:10
  help: 运算符右侧缺少操作数，例如 `1 + 2`
```

REPL 的错误必须与文件编译**同一套错误码（§10）、同一套渲染、同样的行列**，
只是把文件名换成 `<repl>` 并保留输入列偏移。多行输入时行号对应 `...>` 累积缓冲的行号。

### 24.9 实现骨架（C++23，落地时照此起手）

```cpp
// modules/cupel.cli.repl.cppm
export module cupel.cli:repl;

export namespace cupel::cli {

struct ReplOptions {
    bool time_statements = false;
    bool show_gc         = false;
    std::string history_path = default_history_path();
};

enum class EvalOutcome { ok, need_more_input, error, exited };

class Session {
public:
    explicit Session(Options opt);
    auto eval(std::string_view text) -> EvalOutcome;   // 唯一执行入口
private:
    auto rebuild_if_needed() -> std::expected<void, Diagnostic>;  // 声明变更 → 重建实例
    auto bind_toplevel(std::string_view name, sema::Type t) -> std::uint32_t; // 分配 REPL frame 槽

    syntax::ParseContext   ctx_;        // 复用前端（含协程 arena、深度/内存预算）
    wasm::Module           module_;     // 会话模块（持续增长）
    rt::LinearMemory       memory_;     // 跨重建保留
    interp::Instance       inst_;       // 当前实例
    std::vector<Binding>   toplevel_;   // 名字 → 槽位
    std::vector<Snapshot>  globals_;    // 重建前的 global 快照
};

auto run_repl(const ReplOptions&) -> int;   // 读行 → eval → 渲染诊断，循环

} // namespace cupel::cli
```

主循环的关键是"三种结局分别处理"，尤其是 `need_more_input` 必须**保留缓冲**：

```cpp
auto run_repl(const ReplOptions& opt) -> int {
    lineedit::Editor ed{ opt.history_path };
    Session session{ /* ... */ };
    std::string pending;

    for (;;) {
        auto line = ed.read(pending.empty() ? "cupel> " : "...> ");
        if (!line) break;                       // Ctrl-D / EOF
        if (pending.empty() && line->starts_with(':')) {  // 命令
            if (auto rc = run_command(session, *line)) return *rc;
            continue;
        }
        pending += *line; pending += '\n';

        switch (session.eval(pending)) {
        case EvalOutcome::need_more_input: continue;          // 保留 pending
        case EvalOutcome::error:           pending.clear(); continue;
        case EvalOutcome::exited:          return 0;
        case EvalOutcome::ok:              pending.clear(); break;
        }
    }
    return 0;
}
```

### 24.10 性能与验收

| 指标 | 目标 | 备注 |
|---|---|---|
| 启动到第一个提示符 | ≤ 3ms | 与 §19.3 的启动预算一致（不加载示例、不预建 GC 堆）|
| 单行语句回显（`x := 1+2`）| p95 < 5ms | 含编译+实例化；声明类输入放宽到 < 25ms |
| 1000 行会话 | RSS 稳定、`asan`/`lsan` 零泄漏 | 反复声明 1000 次不得线性涨内存 |
| 中断响应 | < 10ms 到达 safe-point | 依赖 §5.4 的抢占检查 |
| 语义等价 | 文件/管道/REPL 三路输出逐字节一致 | §24.2 硬测试 |

### 24.11 失败模式表

| 症状 | 原因 | 处理 |
|---|---|---|
| REPL 里变量"上一行还在，下一行没了" | 顶层绑定落到了栈槽而非 REPL frame | §24.3 第 3 条，改成内存槽 |
| 第二条声明后所有旧对象变垃圾 | 重建实例重新应用了 data 段 | §24.3 坑 1，改增量写入 |
| 分号忘了就卡在续行 | 把 `;` 当成 incomplete 判据 | 判据只能是 parser 状态，不是分号 |
| 粘贴多行代码执行顺序乱 | 逐行执行导致跨行结构被拆散 | 粘贴走"整段解析成功才执行"（同文件模式）|
| `Ctrl-C` 后会话不可用 | 中断走的是强制终止而非展开 | 中断必须走 `Interrupted` 异常路径，让析构跑完 |

---

## 25. 示例语料库 `examples/`（可执行规范）

### 25.1 定位：示例是规范，不是宣传材料

设计文档写"支持 RAII"是**主张**；`examples/02_raii.cp2` 头部的期望输出顺序才是**事实**。
因此 `examples/` 在本项目里有一等公民地位：它同时是
①语言特性的最小完整用法；②CI 验收用例；③`docs/guide/` 各章的可执行附件；
④新贡献者理解设计取舍的最短路径。

### 25.2 清单与覆盖矩阵（已落地文件）

见 `examples/README.md` 的完整表格。摘要：

| 文件 | 主题 | 是否引入 GC |
|---|---|---|
| `01_hello.cp2` | 最小程序、字符串插值、退出码 | 否 |
| `02_raii.cp2` | **零开销 RAII**：逆序析构、栈展开、无 `defer`、`move` | 否 |
| `03_exceptions.cp2` | `throw(x)` / `catch` / `rethrow()` / `expected` 分工 | 否 |
| `04_value_types.cp2` | `@value`、手写 `operator=`、拷贝移动计数、按值返回 | 否 |
| `05_interfaces.cp2` | `@interface` + 虚析构 + `unique_ptr`（无 GC 的多态）| 否 |
| `06_containers.cp2` | vector/map/string、ranges 循环、`pre/post` 契约 | 否 |
| `07_managed_graph.cp2` | **唯一**的 GC 示例：`@managed`、环回收、finalizer | **是** |
| `08_threads.cp2` | 真线程、原子、锁守卫、条件变量、`shared`/线程局部 | 否 |
| `09_channels.cp2` | `go` + `chan` + `select` 管道 | 否 |
| `10_interop.cp2` | 宿主注册类型/函数/常量/回调（配 `host/host_demo.cpp`）| 否 |

**编号顺序本身是设计主张**：`01`–`06` 全部零 GC，`07` 才出现托管对象，
`08`–`09` 引入并发，`10` 跨出语言边界。这条阅读顺序等价于在告诉用户
"GC 是 opt-in，默认路径与 C++ 一样零开销"（§22.4 的可验证断言）。

### 25.3 三条门禁（缺一不可）

1. **可执行**：`cupel examples/NN_*.cp2` 必须成功退出（`10` 需宿主 target）。
2. **输出即断言**：文件头注释里的「期望输出」由 `tools/docexec` 抽取比对；
   偏离一个字符即 CI fail（与 §20.3 的文档示例门禁同一套工具）。
   **例外（必须显式声明）**：并发生序不确定的示例（`08`、`09`）不做逐字节比对，
   改为「内建断言 + 退出码」——示例里用 `check(cond, "msg")` 断言不变量
   （如 `total == 200000`），CI 只校验"全部断言通过且退出码为 0"。
   这类示例必须在文件头写 `// 输出：不确定顺序，以断言为准`，否则门禁按逐字节处理。
3. **特性回链**：示例头部 `FEAT-xxx-nnn` 必须同时满足——存在于 `Tests/Unit/feature_map.tsv`、
   状态为 `done`、且该 `feature_id` 至少有一个单元测试。反向也检查：
   状态为 `done` 的语言级特性如果没有被任何示例覆盖，同样 fail
   （防止"只有测试、没有可读用法"）。

CI 落地命令：

```bash
tools/docexec --examples examples --check-header-output   # 门禁 1+2
tools/gate/feature_links examples Tests/Unit/feature_map.tsv  # 门禁 3
tools/gate/no_gc_imports examples/0[1-6]_*.cp2 examples/08_*.cp2 examples/09_*.cp2  # §22.4
```

### 25.4 示例即 stdlib 表面的契约

示例里用到的 stdlib 成员就是当前里程碑承诺的子集；实现顺序遵循
"**先让示例能跑，再谈 API 齐全**"。本批示例引入的表面（`std::fs::File`、`std::scoped_lock`、
`chan<T>`、`thread::spawn`、`gc::stats` 等）全部登记在 `examples/README.md` 的表里，
新增 API 必须同批补 `docs/reference/builtins.md` 与本表，否则视为未交付（§20.4 同构原则）。

### 25.5 三向绑定（示例 ↔ 特性 ↔ 文档）

```
examples/NN_x.cp2  ──FEAT-id──►  Tests/Unit/feature_map.tsv  ──章节号──►  docs/guide/NN_*.md
        ▲                                    │                                      │
        └──────── tools/docexec 输出比对 ─────┴──── CI：三者任一缺失即 fail ─────────┘
```

一条特性要算"交付完成"，必须三处齐全：**有单元测试、有示例、有指南章节**。
这条规则把"文档不许腐烂"（§20.3）与"没有测试的特性不存在"（§18）合成了一条闭环。

---

## 26. 优化器：被执行的那份字节码，必须是优化过的

> 硬要求（用户原话）：**"最终运行的字节码是优化过的"**。
> 推论一：`cupel x.cp2`、REPL、`cupelc` 三条通路**默认都跑优化器**，不存在"只有 AOT 才优化"。
> 推论二：用户写的大量没用到的变量、永远不执行的语句，**产物里就该不存在**——
> 这不是"能删就删"的尽力而为，而是有反证用例的验收项（§26.6）。

### 26.1 为什么必须在"结构化之前"优化（这是本节的架构决定）

wasm 的字节码是**结构化**的：没有 `goto`，只有嵌套的 `block`/`loop`/`if`/`try_table`。
结构化对校验和解释器友好，但对优化极其不友好——你不能把一个指令从 `if` 的一个臂移到外面，
也不能在 `block` 边界随意重排；栈式表示还让"值从哪来"隐含在栈深里，删除一条指令会牵连一片。

因此**不能"生成 wasm 再优化"**，必须把优化做在中间表示上。这是 LLVM / Binaryen / Cranelift
的共识做法，我们的结论相同：

```
AST ──► HIR（有类型、cpp2 语义，仍是树）
          │ 1. 语义变换：参数修饰符展开、out/inout 展开、复制/移动定式、作用域→显式销毁点
          ▼
        MIR（**SSA + CFG，非结构化**，三地址指令）
          │ 2. 优化流水线（§26.2，迭代到不动点）
          ▼
        优化后的 MIR（仍是 CFG）
          │ 3. 结构化重建：CFG → wasm 的 block/loop/if/try_table（Stackifier/Relooper 类算法）
          ▼
        wasm 栈式指令（线性序列）
          │ 4. 栈化发射 + 窥孔 + 超指令融合（§19.5）
          │ 5. 写屏障插桩（§5.1）、gcmap 生成（§5.3）
          ▼
        二进制发射（LEB128 / section）
```

**这修正了 §12 原来"AST → wasm IR 里顺手做常量折叠"的写法**：那种做法只能做窥孔级别的变换，
删不掉 `local.get/local.set` 往返，也看不见跨块的条件常量——正好是用户抱怨的两类垃圾代码。

三条约束写死：

1. **CFG 必须可约（reducible）**。源程序是结构化 AST，天然可约；但某些优化（块合并、跳转穿线）
   可能造出不可约图 → 每个变换后检查可约性，失败则**回退该变换**，不允许"优化成功但结构化失败"。
2. **EH 边界是屏障**。`try_table` 的进入/离开点不允许被优化跨越（保守但正确，见 §26.4 第 5 条）。
3. **MIR 也在 arena 上分配**，同时接 §21 的 poison 协议：优化期释放的节点立刻 poison，
   让"优化器自己 UAF"在 ASan 下必现——优化器是最容易写出悬垂引用的地方。

### 26.2 Pass 流水线（顺序固定，迭代到不动点，上限 4 轮）

| # | Pass | 作用 | 吃掉的典型代码 |
|---|---|---|---|
| 1 | 内联 | 小函数（≤ 40 IR 指令）、单调用点、`@inline`、生命周期短的小 lambda | 跨函数后 DCE 才有意义 |
| 2 | SSA 构造 | φ 插入 + 重命名（Braun 算法）| 后续所有数据流分析的地基 |
| 3 | 常量折叠/传播 | 纯函数运算、`is` 类型判定、`sizeof`/长度、字面量运算 | `1+2*3` → `7` |
| 4 | **SCCP**（稀疏条件常量传播） | 沿 CFG 传播"这个块里 x 必为 5"，分支条件因此可判 | `n := f(); if n > 0` 其中 `f` 内联后恒为 3 |
| 5 | 死分支 + 不可达块删除 | 常量条件 → 只留活臂；`return` 之后整段删 | `if false {...}` / `while 0 {...}` / `return` 后代码 |
| 6 | GVN + 局部 CSE | 消除重复计算 | `a*b` 出现两次 |
| 7 | DCE | 无副作用且结果未被使用 → 删（含 store 到无人读的局部）| 用户写了一堆赋值 |
| 8 | 无用变量消除 + 局部重编号 | 删除从未被读的 local，重排索引 | 产物里不再有那个变量 |
| 9 | 复制传播 + 局部合并 | 消除 `local.get/local.set` 往返 | **栈机最大的垃圾来源**，§19.4 的 1.5–2× 主要靠它 |
| 10 | LICM + 强度削减 + 归纳变量 | 循环不变量提到循环外；乘法变加法 | `for i: a[i*4]` → 指针递增 |
| 11 | 逃逸分析 + 栈上分配/标量替换 | 不逃逸的 `@managed` 对象拆成标量 | `v := Vec2(1,2)` 完全消失，且不产生 GC 分配 |
| 12 | 未使用函数/全局/类型消除 | 全模块可达性（导出符号、import 保留）| 写了没用的辅助函数不进产物 |
| 13 | 尾调用 | `return f(...)` → `return_call`（**tail-call 提案**，非 Core 1.0，需特性探测；不支持则保持普通调用）| 深递归不涨栈 |
| 14 | 结构化重建 | CFG → `block/loop/if` | — |
| 15 | 栈化 + 窥孔 + 超指令融合 | §19.5 的 ③④ | `local.get+local.get+add` → `add_rr` |

**为什么这个顺序**：内联放最前（否则跨函数什么都看不到）；SSA 在折叠之前（否则 φ 会挡住传播）；
SCCP 在死分支之前（它才产出"常量条件"这个事实）；DCE 放在传播之后（否则先删了后来才被证明可删的东西）；
逃逸分析放在 DCE 之后（否则会为即将消失的对象白做分析）。

### 26.3 "看穿"到什么程度（逐例，可当验收表）

| 用户写的 | 期望产物 | 由谁完成 |
|---|---|---|
| `unused := 42;` | 无 local、无指令 | 4 + 7 + 8 |
| `unused := Vec2(1,2);`（平凡类型）| 完全消失 | 3 + 11 + 7 |
| `unused := File.open(p);` | **保留**：析构有可观测副作用（§26.4-1）| 7 的合法性规则 |
| `if false { ... }` | 整块消失，只留另一臂 | 4 + 5 |
| `if 1 > 2 { a(); } else { b(); }` | 只剩 `b()` | 3 + 5 |
| `while 0 { ... }` | 整段消失（含循环体里的析构，因为从不执行）| 4 + 5 |
| `return x; log();` | `log()` 消失 | 5（后向不可达）|
| `for 0 ..< 0 do (i) { ... }`（cpp2 的循环形态：范围在前、参数在 `do` 后）| 整段消失（空区间 → 条件常量假；体内对象从未构造，故其析构也一并消失）| 4 + 5 |
| `x is int`，`x` 静态类型就是 `int` | 常量 `true`，分支随之消失 | 3 |
| `helper()` 定义但从未调用 | 函数不进模块 | 12 |
| `v := Vec2(1,2); w := Vec2(v.x, v.y);` | 标量化为 `1, 2`，无对象 | 11 |
| `t := tree(); tree = t;`（自赋值无观察）| 删除第二个 store | 6 + 7 |

**反面要求同样重要**：不能为了"看起来优化得好"而删掉有副作用的东西——
`opt/keep_dtor.cp2`、`opt/trap_order.cp2`、`opt/safepoint.cp2` 三个反证用例专门守这条线（§26.6-4）。

### 26.4 合法性规则（RAII / 异常 / GC 下 DCE 会踩的雷）

这一节比 pass 列表更重要：**删错了比不删严重得多**。九条不可协商的规则：

1. **有非平凡析构的变量不能因"值没被用"而删掉**。销毁本身就是副作用。
   判据：`std::is_trivially_destructible_v<T>`——平凡 → 整个变量连同构造一起删；
   非平凡 → 变量与构造保留，只能删"构造后到析构前"的无用 store。
2. **可能抛异常的表达式不可删**：构造函数、普通函数调用、除法、内存访问、`as` 转换。
   维护 `may_throw` 位，DCE 遇到 `may_throw` 一律保守保留。
3. **Safepoint 不可删**。函数入口、循环回边、调用点的 GC 抢占/协作检查属于**必须保留的副作用**。
   这是最隐蔽的"优化把程序优化坏"：把 `for(;;){}` 里的检查删干净，GC 永远等不到 STW，
   表现为"偶发卡死"，且只在并发压力下复现。做法：IR 中 safepoint 是显式指令，
   任何 DCE 都把它当作有副作用（与 alloca/store 同级）。
4. **`unreachable` 之后的死区，整段替换为一条 `unreachable`**。wasm 校验规则规定：
   `unreachable` 之后的栈是**多态**的，因此后续指令删光不会破坏类型校验，
   也不需要保留原来的"产出结果"约定。这是结构化字节码里唯一干净的 DCE 形态。
5. **`try_table` 区域内的删除要保守**：只删"区域内无副作用、不被 catch 使用、不参与清理"的指令；
   跨区域移动一律禁止。理由：EH 边的存在让"指令执行与否"本身可被观察（catch 会被触发）。
6. **写屏障与 store 是原子对**：可以删除无人使用的 `@managed` 分配（分配本身不可观测），
   但不能留下 store 而删掉屏障（§5.1），也不能反过来。
7. **trap 语义不可改变**：`1/0` 不许折叠成任意值；越界访问不许删。
   整数溢出按 wasm 定义是 wrapping，可安全折叠；**浮点不做 `x*0→0`、`x+0→x`**
   （涉及 NaN 与符号零），除非显式 `--fast-math`（默认关，且不用于基准）。
8. **析构顺序不变**：同一作用域的销毁序列在优化后必须保持逆序，且与 `try_table` 的清理路径一致。
9. **调试信息不随指令消失而消失**：行号映射允许有空洞，但 panic 栈回溯必须仍能定位到源行（§23.6）。

### 26.5 优化档位与开关

| 档位 | 内容 | 谁用 |
|---|---|---|
| `-O0` | 不做 SSA、不做 DCE；仅 lowering 必需变换。变量全保留 | 调试、差分测试基线、`--emit=ir` 观察 |
| `-O1` | Pass 1–8 + 15 | **REPL 默认**（每片段编译 ≤ 1 ms，见 §24.5）|
| `-O2` | 全部（1–15，不含 `--fast-math`）| **`cupel run` 与 `cupelc` 默认** |
| `-Os` | 关内联、关展开，Pass 12 加强 | 产物体积优先（嵌入场景）|

配套 CLI（§24.1）：

```bash
cupel --opt=O2 app.cp2          # 显式指定
cupel --opt-stats app.cp2       # 每个 pass 打印：消除指令数 / 块数 / 局部数
cupel --emit=mir app.cp2        # dump 优化前后 MIR（差分对比）
cupel --verify-ir app.cp2       # 每个 pass 后跑 IR 不变量检查（Debug 默认开）
```

`--opt-stats` 是这条要求的**可观测出口**：用户想知道"我那些没用的变量真被删了吗"，
看这份统计即可，不必读 wasm 反汇编。

**编译时间预算**（否则优化器会毁掉脚本语言的启动体验）：1 MB 源码 `-O2` ≤ 400 ms、
`-O1` ≤ 120 ms；不动点迭代上限 4 轮，超限即停（保留当前 MIR，不允许"为收敛而死循环"）。
REPL 每片段有 1 ms 硬预算，超预算自动降级到 `-O1` 的 pass 子集并记录一次 `opt_degraded` 计数。

### 26.6 正确性验证（优化器最容易被过度信任）

1. **差分测试（最重要）**：同一程序在 `-O0` 与 `-O2` 下**输出逐字节一致**。
   语料 = `examples/` 全部 + `Tests/Unit/` 全部 + `ref/wasm-spec/test/core` 可运行子集。
   这条能一次性抓住绝大多数错误优化，且不需要写"预期输出"。
2. **IR 不变量检查**：`--verify-ir`（Debug 默认开）——SSA 支配关系、φ 与入边一致、
   类型匹配、CFG 可达标记、栈深一致性。每条 pass 后跑，失败即定位到具体 pass。
3. **产物仍过 `wasm-tools validate`**，且 `ref/wasm-spec/test/core` 在 `-O2` 下全通过
   （尤其 `block`/`br_table`/多值返回/`try_table` —— 结构化重建最容易在这里出错）。
4. **反证用例（证明优化器真的在工作、也没有过度工作）**：

| 用例 | 断言 |
|---|---|
| `opt/dead_branch.cp2` | 产物中不含死块里任何可识别指令（dump 检索）|
| `opt/unused_local.cp2` | 产物 local 数量**等于**期望值（精确相等，不是"更少"）|
| `opt/keep_dtor.cp2` | 未使用但非平凡析构的变量，其析构调用**必须仍在** |
| `opt/safepoint.cp2` | `for(;;)` 内抢占检查保留：GC stress 下能被中断（有超时断言）|
| `opt/trap_order.cp2` | 先除零后写日志 → 优化后 trap 仍先发生（顺序不可换）|
| `opt/escape.cp2` | 不逃逸的 `@managed` 对象：产物中 GC alloc import 调用计数 = 0 |

5. **`-O2` 下 ASan/TSAN 仍须绿灯**（§21）。注意一个陷阱：若优化把访问整个删掉，
   ASan 会"假绿"——因此 ASan 套件固定跑 `-O1` 与 `-O2` 两档，并比对两次的**报告数**与
   poison 命中数，只允许"报告数相同或更少且都为零"。
6. **Golden 快照**：每个 `opt/` 用例的产物 `.wasm` 十六进制快照入库（§18.2），
   优化器行为变化必须显式更新快照（review 时看得见）。

### 26.7 与 §19 性能线的关系（这笔账要算清）

§19.4 已经诚实承认：wasm 是栈机、Wren 是槽位机，同语义指令数天然多 1.5–2×。
**这个差距主要靠 §26.2 的 9（复制传播）、1（内联）、11（标量替换）、15（超指令融合）吃回来**：

| 手段 | 预期收益 |
|---|---|
| 复制传播 + 局部合并 | 指令数 −20～30%（栈机往返是主要浪费）|
| 内联（小函数为主）| 调用开销降一半；跨函数 DCE 生效后再降一档 |
| 标量替换（不逃逸对象）| 消除分配 + 屏障 + 后续 GC 压力 |
| 超指令融合 | 分派次数 −15～25%（解释器路径）|

验收：`-O2` 相对 `-O0` 指令数减少 **40–60%**；`fib(30)` 类基准提速 **1.6–2.2×**；
`-O2` 是 §19 全部基准的唯一合法档位（与 §21.9 的 `bench` 预设一致：`-O2` + 无 sanitizer）。

### 26.8 模块与测试落点

`cupel.opt` 模块，按 pass 分区（§17.2 的规则：一个功能域一个模块，域内细分用分区）：

```
modules/cupel.opt.cppm              # export module cupel.opt;
modules/cupel.opt.ir.cppm           # :ir     MIR 定义、SSA 构造、φ
modules/cupel.opt.cfg.cppm          # :cfg    基本块、边、可达性、可约性检查
modules/cupel.opt.sccp.cppm         # :sccp
modules/cupel.opt.dce.cppm          # :dce    含 §26.4 的副作用判定表
modules/cupel.opt.gvn.cppm          # :gvn
modules/cupel.opt.inline.cppm       # :inline
modules/cupel.opt.licm.cppm         # :licm
modules/cupel.opt.escape.cppm       # :escape
modules/cupel.opt.structurize.cppm  # :structurize  CFG → block/loop/if
modules/cupel.opt.peephole.cppm     # :peephole
modules/cupel.opt.verify.cppm       # :verify
```

测试落点 `Tests/Unit/opt/`（§18.1 同规则，一 pass 至少一正一反）：
`ssa_construct_test`、`sccp_test`、`dead_branch_test`、`dce_side_effect_test`（**最关键**：九条合法性逐条）、
`unused_local_test`、`gvn_test`、`inline_threshold_test`、`escape_test`、`structurize_test`、
`unreachable_replace_test`、`differential_o0_o2_test`（跑 `examples/` 全量差分）、
`opt_stats_test`、`compile_budget_test`（1 MB ≤ 400 ms）。

---

*本文档为 cupel 设计基准（v0.10），后续实现必须遵守 §2.4 + §2.4.6（手写 + 对称协程 + Pratt 前端）、
§2.5（语法增补登记，含"cppfront 没有 defer"的核实结论）、§6（多线程基底）、§17（Git/CMake/模块）、
§18（特性测试）、§19（Wren 性能线）、§20（分章文档）、§21（ASan 零 UAF）、
§22–§23（RAII 与异常语义，cppfront 原样）、§24（REPL 单一执行路径）、
§25（示例即规范）、§26（优化器：被执行的是优化后的字节码）。*
