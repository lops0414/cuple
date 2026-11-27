# 实现架构

> 适用版本：v0.4　｜　读者：要读/改编译器本体的人　｜　对应设计章节：§1.3、§17

## 1. 一句话

cupel 是**一条直通 wasm 的编译流水线 + 一个 wasm 解释器**：没有自定义 IR，
`lower` 直接产出符合规范的 wasm 字节，`interp` 逐条执行这些字节。
"能不能跑"由 `wasm::validate`（类型栈校验）保证，"跑得对不对"由 933 条单元用例与 Golden 快照保证（2026-11-28 实测，`ctest` 27 项 / 50 个测试文件）。

```
  源文件 .cpp2
      │
      ▼  cupel.syntax :lex → :parser（C++20 对称协程 + Pratt）
    AST（Arena 分配，NodeId 索引）
      │
      ▼  cupel.sema            类型检查 / 作用域 / 契约 / 内建解析
   带类型的 AST + FuncInfo 表
      │
      ▼  cupel.lower           直接发字节（ModuleBuilder / CodeBuilder）
   模块骨架 + 函数体 + 数据段
      │
      ▼  cupel.wasm            finish() → bytes → decode → validate（类型栈）
   .wasm 字节
      │
      ├──► cupelc        落盘（标准 wasm，任何工具可读）
      └──► cupel.interp  装载并执行 _start
```

## 1.5 脚本存储与 C++ 对象模型（§4.1 的落地形态）

初稿 §4.1 要求"在 `std::byte` 存储上显式开启生存期"。当前实现把它落成**两类访问**：

| 访问方式 | 用在哪 | 代价 |
|---|---|---|
| **类型化视图**（`typed_span<T>` / `typed_span_mut<T>`）| 同构元素的一整段：容器元素、算法读、`fill/reverse/assign/insert/erase/swap` | 一次 `alignof(T)` 对齐检查 + 一次界内检查，随后 `std::start_lifetime_as_array<T>` 建对象并直接下标访问 |
| **逐字节**（`load_mem`/`store_mem`）| 异构布局：GC 对象载荷、单字段读写 | 每字节一次边界检查 |

两者的差距不是洁癖问题，是数量级问题：200k 元素 × 100 轮 `fill+reverse`，
逐字节路径 **8.4 s**、类型化路径 **29 ms**（≈290×，见 `performance.md`）。
句柄槽的 SATB 写屏障不受影响——它由 lowering 在调用前单独发射，不依赖运行时逐字节 store。

**没做类型化的地方与原因**：GC 对象载荷是 lower 按脚本类型排的**异构**布局，
要类型化就得为每个脚本类型生成一份 C++ 镜像（模板膨胀 + 编译期成本），收益不足以抵消，因此保持逐字节；
容器缓冲、字符串正文这类**同构**存储才是类型化的目标。对齐不变式在 `typed_span` 里是**硬前置**——
不满足就回退逐字节路径（而不是做未对齐的 `start_lifetime_as`，那是 UB）。

## 2. 单元清单（26 个，25,868 行）

| 文件 | 职责 | 行数 |
|---|---|---|
| `cupel.core.types` | `ErrCode`/`Diagnostic`/`SourceFile`/`Span`/`StringInterner` | 269 |
| `cupel.core.leb128` | 无符号/有符号 LEB128 编解码（wasm 的字节层）| 171 |
| `cupel.core.sanitize` | 内部不变式检查（可关，默认开在 Debug）| 51 |
| `cupel.core.fatal` | 致命断言设施（§18.7）：零弹窗、就地符号化、退出码 3/4 | 564 |
| `cupel.syntax:lex` | 词法：token 流、关键字表、字符串插值切分 | 860 |
| `cupel.syntax:ast` | `NodeKind`/`TypeRef`/Arena 版 AST | 465 |
| `cupel.syntax:coro` | `Arena` / `Task<T>` / `Generator<T>`（对称协程）| 266 |
| `cupel.syntax:parser` | 递归下降 + Pratt；panic-mode 恢复；λ-lifting | 2031 |
| `cupel.sema` | 类型检查、作用域、契约、内建与宿主符号解析、容器/通道/GC 规则 | 3684 |
| `cupel.abi` | 导入 ABI：`enum class Rt`（完整运行时导入表）+ `HostSchema` 形状 | 576 |
| `cupel.lower` | 降级：AST → wasm 指令；帧布局、sret、异常、循环、select | 8036 |
| `cupel.wasm:types` | 类型/指令/节的数据模型（`Op` 全表）| 704 |
| `cupel.wasm:binary` | 编码 + 解码 + 反汇编（wat 文本）| 1622 |
| `cupel.wasm:validate` | 类型栈校验（逐条指令核对出入栈）| 480 |
| `cupel.rt:memory` | 线性内存（页增长、越界检查）| 134 |
| `cupel.rt:heap` | 64 KiB Slab + bump + quarantine + poison | 317 |
| `cupel.rt:object` | 对象头位布局（8 字节字的位操作）| 103 |
| `cupel.interp` | 执行器：分派循环、帧、异常、GC、通道、宿主调用 | 4552 |
| `cupel.interop` | 宿主互操作：`HostRegistry` / `ModuleBuilder` / 标量封送 | 707 |
| `cupel.driver` | 把四段串成 `compile_text` / `compile_file` + 诊断打印 | 152 |
| `cupel.host` | 宿主门面 `cupel::VM` | 88 |
| `cupel.{core,syntax,rt,wasm}.cppm` | 各域的聚合模块（只 `export import` 分区）| 6–15 |
| `cupel.cppm` | 伞模块（只给宿主用，内部代码禁止 import）| 15 |

## 3. 五个关键决定

### 3.1 解析器用 C++20 对称协程

递归下降的每个产生式都是 `coro::Task<NodeId>`，`co_await` 子产生式时通过
`await_suspend` 把控制权**对称转移**给子协程（不增长宿主栈）。
`coro::Arena` 负责 AST/临时对象的生存期：256 KiB 分段，LIFO 归还走 O(1) 指针回退，
非 LIFO 归还记进 chunk 的 graveyard 账，chunk 弹栈时统一释放。

好处是"语法错在哪一层"可以用 `co_return kNoNode` 直接表达，不需要异常；
深度预算（默认 65536）与内存预算在 `DepthGuard` 里统一收口，超了报 `E_SYN_0102` / `E_SYN_0103`。

### 3.2 没有独立 IR：`lower` 直接发字节

看 `lower.cppm` 会看到 `ModuleBuilder`（攒节）与 `CodeBuilder`（攒指令）两个游标对象。
`lower_expr` 返回的是**栈上的值类型**（`ValType`），调用方负责 `coerce`。
没有 SSA、没有基本块图；优化只做到 `--opt` 的常量折叠/代数恒等式/常量分支与
panic 后死代码消除这一档（默认路径仍是直接发字节，完整优化器见 F5/§26）。

这么做换来三件事：产物可以直接喂任何 wasm 工具；编译器只有一条码路，bug 不会"只在优化后才出现"；
`--dump-wasm` 看到的和真正执行的是同一份东西。

### 3.3 校验是产物的一部分

`driver::compile_text` 在 `lower` 之后**一定**跑一次 `decode` + `validate`：

```
lower 产出 bytes → decode（结构合法）→ validate（类型栈合法）→ 才交给调用方
```

任何一步失败都变成 `E_WASM_0304` 级别的内部诊断，而不是"运行期莫名崩"。
`CUPEL_DUMP_ON_ERROR=1` 会把那份非法 wat 打到 stderr——这是定位降级 bug 的最短路径。

### 3.4 执行器是 wasm 解释器，不是 AST 解释器

`interp` 只认字节：`(opcode, 立即数)` 的 switch 分派 + 三个栈（值栈、局部、控制帧）。
所以 `cupel x.cc2` 与"别处编出的同语义 wasm"在执行层没有区别——`Vm::load(bytes)` 能吃任何合法模块
（前提是实现完整的运行时导入表）。

### 3.5 错误只有两类出口

| 出口 | 形态 | 谁用 |
|---|---|---|
| 可恢复 | `std::vector<Diagnostic>` + `expected<T, Diagnostic>` | 编译期错误、运行期 trap、宿主缺注册 |
| 不可恢复 | `cupel::fatal::die(Kind, Site)` → 写现场 + 立刻退出（3/4）| 断言的内部不变式被打破 |

没有第三种（不抛 C++ 异常跨模块、不返回裸 `bool`）。这条纪律让"错误在哪一层产生、由谁负责修"始终可判定。

## 4. 一次编译的数据流

```cpp
// driver::compile_text 的骨架（简化）
auto src = make_shared<SourceFile>(text, name);
auto parsed = syntax::parse(src, popt);          // AST + 语法诊断
if (!parsed.diagnostics.empty()) return {…};
sema::analyze(parsed.ast, opt.host);              // 类型 + 注册表形状
lower::lower_module(parsed.ast, sema_result);     // wasm 字节
decode(bytes) → validate();                       // 自检
```

- `SourceFile` 用 `shared_ptr` 持有：诊断要回到源码行上打脱字符，生命周期必须比 AST 长。
- `StringInterner` 把标识符变成 `u32`，AST 里只存 id。
- `FuncInfo`（sema 产出）是 lower 的唯一输入契约：sret 标记、形参槽位、捕获的全局…都在里面。

## 5. 构建图

| CMake 目标 | 内容 |
|---|---|
| `cupel_core` / `cupel_syntax` / `cupel_sema` / `cupel_wasm` / `cupel_abi` / `cupel_lower` / `cupel_rt` / `cupel_interp` / `cupel_interop` / `cupel_driver` / `cupel_host` | 一个域一个静态库 |
| `cupel_umbrella` | 伞模块，宿主与 `examples/host` 用 |
| `cupel` / `cupelc` / `cupel-wat` / `cupel-golden` / `cupel-bench` / `cupel-doccheck` / `cupel-docexec` | 工具 |
| `cupel_unit_<domain>` | 测试可执行文件（一个域一个）|

依赖方向由 `tools/ci/check_deps.py` 的 `ALLOWED` 表逐条落表并**禁止环**；
`tools/ci/check_include.py` 禁止 `modules/`、`src/`、`tools/` 里出现任何 `#include <…>`
（`cupel.core.fatal` 是唯一的例外，它必须在全局模块片段里拿系统头）。

## 6. 数字（v0.4 快照）

| 指标 | 值 |
|---|---|
| 模块单元 | 26 |
| 合法依赖边 | 32 |
| C++ 行数（模块）| 25,868 |
| 特性条目（feature_map）| 371 |
| 单元用例 | 901（`ctest` 27 项 / 49 个测试文件 / 569 条特性）|
| CTest 条目 | 22 |
| 文档可执行示例 | 57 |

这些数字都可由门禁复算：`python tools/ci/check_deps.py .`、`python tools/ci/check_feature_map.py .`、
`ctest -N`、`cupel-doccheck --dir=docs`。

## 7. 相关文档

- 模块清单与依赖规则：[modules.md](modules.md)
- GC 实现：[gc.md](gc.md)
- 调度与并发：[scheduler.md](scheduler.md)
- 测试体系：[testing.md](testing.md)
- 字节码映射：[../reference/bytecode.md](../reference/bytecode.md)
