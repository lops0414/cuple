# cupel 使用指南 · 总目录

> cupel 是一门语法复刻 [cppfront/Cpp2]、字节码 1:1 对齐 WebAssembly、
> 运行时内置 Go 风格并发 GC 与原生多线程的脚本语言。
>
> 本目录是**唯一正式文档入口**：一章一个 Markdown 文件，示例代码可执行、与发布版本同步。

当前版本：**设计初稿 v0.20**　实现覆盖：**examples 01–15 全部可跑、ctest 全绿**
（实现与初稿的边界/偏差见 [`deviations.md`](deviations.md)；初稿本身只由用户修订，见仓库根 `AGENTS.md`）

> 三章基调（务必先读）：**11 所有权与 RAII**、**12 异常**、**13 REPL 与 CLI**。
> 它们决定了这门语言的性格——销毁是确定的、失败是可选的通道、交互与批处理走同一条执行路径。

---

## 一、按读者选择阅读路径

| 你是谁 | 建议路径 |
|---|---|
| **第一次接触**（想先跑起来） | 01（构建 + 第一个程序）→ 13（CLI 用法与退出码）→ 02 → 03 → 08 |
| **C++ 程序员**（想快速上手） | 02 → 04 → 05 → 11 → 12 → 07 → 09 → 10 → 16（重点看"与 C++ 的差异"小节）|
| **脚本语言用户**（Python/Lua 背景） | 01 → 02 → 03 → 06 → 08 → 11 → 09 |
| **要嵌入到自己程序里** | 01 → 10 → 14 → 15 → 16 |
| **想读实现/贡献代码** | 见 [`internals/`](internals/)（架构、GC、调度器、模块划分、测试规范）|

---

## 二、章节清单（`docs/guide/`）

| 章 | 文件 | 内容 | 对应设计章节 | 状态 |
|---|---|---|---|---|
| 01 | [01-install-and-run.md](guide/01-install-and-run.md) | 安装、构建、`cupel x.cc2`、REPL 十分钟、第一个程序 | §17 §24 | ✅ 已交付（v0.1）|
| 02 | [02-basic-syntax.md](guide/02-basic-syntax.md) | cpp2 语法基础：`:=`、类型右置、表达式导向、模块 import | §2.1 §2.2 | ✅ 已交付（v0.1）|
| 03 | [03-types-and-values.md](guide/03-types-and-values.md) | 内建类型、字面量、string、内存布局与 C++ 的对齐关系 | §2.3 §4 | ✅ 已交付（v0.1）|
| 04 | [04-functions-and-parameters.md](guide/04-functions-and-parameters.md) | `in/inout/move/out/forward`、函数值、lambda、重载 | §2.1 §2.2 | ✅ 已交付（v0.1）|
| 05 | [05-classes-and-objects.md](guide/05-classes-and-objects.md) | class、`this`、`operator=` 三形态、继承、`@value`/`@interface` 元函数 | §2.1 §4 | ✅ 已交付（v0.2）|
| 06 | [06-control-flow.md](guide/06-control-flow.md) | if/while/for、`is`/`as`、表达式化控制流、契约 `pre/post` | §2.1 §12 | ✅ 已交付（v0.2；`is` 未交付，见 4.6）|
| 07 | [07-errors-and-safety.md](guide/07-errors-and-safety.md) | 四通道错误模型、`expected`、trap 不可捕获、`unsafe` 块边界 | §10 §23.5 | ✅ 已交付（v0.2；`unsafe` 降级未交付，见 4.5）|
| 08 | [08-collections-and-stdlib.md](guide/08-collections-and-stdlib.md) | vector/string 子集、std 模块、字符串插值、未交付清单 | §8 | ✅ 已交付（v0.4；map/set/optional 未交付，见 4.4）|
| **09** | [09-concurrency.md](guide/09-concurrency.md) | `fiber` 与 `thread`、mutex/condvar/atomic、chan + `select`、`shared`/线程局部、内存序、死锁边界 | **§6** | ✅ 已交付（v0.3）|
| **10** | [10-host-interop.md](guide/10-host-interop.md) | 宿主注册函数与常量、`register_into`、标量封送、`E_LINK_0500`、v1 边界 | **§9** | ✅ 已交付（v0.4，标量路径）|
| **11** | [11-ownership-and-raii.md](guide/11-ownership-and-raii.md) | **RAII 是唯一销毁机制**：三类对象、销毁时机与顺序、`@managed`/GC 边界、finalizer 约束、反例集 | **§22** §5 | ✅ 已交付（v0.2）|
| **12** | [12-exceptions.md](guide/12-exceptions.md) | **cppfront 原生异常**：`throw(x)`/`catch`/`rethrow()`、异常安全、展开与析构、零成本和它的代价 | **§23** | ✅ 已交付（v0.2）|
| **13** | [13-repl-and-cli.md](guide/13-repl-and-cli.md) | CLI 五个选项、`stdout`/`stderr` 分工、四条退出码、`--stats` 口径、REPL 未交付的现状 | **§24** | ✅ 已交付（v0.1 CLI；REPL 待 v0.2，见 4.7）|
| 14 | [14-embedding.md](guide/14-embedding.md) | `cupel::VM` 门面四步、三种调用、诊断与错误码归属、每 VM 一份注册表、每次执行全新内存 | §9.5 §6.6 | ✅ 已交付（v0.4，标量路径）|
| 15 | [15-bytecode-and-wasm.md](guide/15-bytecode-and-wasm.md) | 产出 `.wasm`、节的顺序、导入表、线性内存布局、wasm EH、没有 table、wasm32 边界 | §3 §7 | ✅ 已交付（v0.4）|
| 16 | [16-performance-tuning.md](guide/16-performance-tuning.md) | `bench` 预设、三个可测数（指令数/时间/模块大小）、写法建议（附本机实测）、与 Wren 的对比口径 | **§19** | ✅ 已交付（v0.4）|

> 状态说明：`待写（vX.Y）` 表示该章在对应里程碑交付；标 **粗体设计章节** 的四章
> （09 并发、10 互操作、11 RAII、12 异常）是项目基底能力，要求与实现同批复审。
> 11–13 之所以排在前面的版本交付，是因为**它们描述的是"默认路径"**：
> 用户第一天写的代码就走这条路径，晚交付等于让用户先学错。

## 三、其它文档区

| 目录 | 内容 | 读者 |
|---|---|---|
| [`reference/`](reference/) | 语言参考：[`grammar.md`](reference/grammar.md)（EBNF，已实现子集）、[`builtins.md`](reference/builtins.md)（内建与导入 ABI）、[`bytecode.md`](reference/bytecode.md)（构造 → 指令序列）、[`errors.md`](reference/errors.md)（错误码全表）| 查手册的人 |
| [`internals/`](internals/) | 实现内幕：[`architecture.md`](internals/architecture.md)（数据流与关键决定）、[`modules.md`](internals/modules.md)（依赖纪律）、[`gc.md`](internals/gc.md)（托管堆与回收）、[`scheduler.md`](internals/scheduler.md)（执行体与调度现状）、[`testing.md`](internals/testing.md)（测试与门禁）| 贡献者 |
| [`features/`](features/) | 未交付特性的设计记录（一条特性一个文件，文件名 = `feature_id`）；约定见 [`features/README.md`](features/README.md) | 评审者 |

## 四、写作规范（贡献文档前必读）

1. **一章一文件**，文件名 `NN-kebab-case.md`，编号连续；新增章须同步更新本目录表格。
2. 每章严格采用 [`guide/_template.md`](guide/_template.md) 的七段结构
   （目标 / 前置 / 可运行示例 / 要点讲解 / 常见错误 / 与 C++ 的差异 / 延伸阅读）。
3. **示例必须可执行**：标注 ` ```cpp2 run ` 的代码块会被 `tools/docexec` 抽取编译运行，
   并与紧邻的 `<!-- output: ... -->` 期望输出比对；写伪代码一律不合格。
4. **不得描述未实现特性**：章节引用的 `feature_id` 必须在 `feature_map.tsv` 中为 `done`。
5. 中文正文 + 英文术语首现对照（如"写屏障（write barrier）"）；每章顶部标注"适用版本"。
6. **初稿只由用户修订**：`draft/Cupel设计初稿.md` 不接受 agent 直接编辑；施工偏差一律写
   [`deviations.md`](deviations.md)（见仓库根 `AGENTS.md`）。

## 五、构建文档站点（可选）

```bash
# 纯离线阅读：直接看 Markdown 即可，无需任何构建
# 生成静态站点（dev-only 依赖，不影响运行时零依赖原则）：
pip install mkdocs-material
mkdocs serve -f docs/mkdocs.yml
```

发布时归档 `docs-<version>.zip`，保证用户拿到的指南与二进制同版本。
