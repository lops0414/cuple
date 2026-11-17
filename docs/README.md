# cupel 使用指南 · 总目录

> cupel 是一门语法复刻 [cppfront/Cpp2]、字节码 1:1 对齐 WebAssembly、
> 运行时内置 Go 风格并发 GC 与原生多线程的脚本语言。
>
> 本目录是**唯一正式文档入口**：一章一个 Markdown 文件，示例代码可执行、与发布版本同步。

当前版本：**v0.9（设计草案）**　指南状态：**框架就绪，正文随实现逐章交付**

> 三章基调（务必先读）：**11 所有权与 RAII**、**12 异常**、**13 REPL 与 CLI**。
> 它们决定了这门语言的性格——销毁是确定的、失败是可选的通道、交互与批处理走同一条执行路径。

---

## 一、按读者选择阅读路径

| 你是谁 | 建议路径 |
|---|---|
| **第一次接触**（想先跑起来） | 01（含 REPL 十分钟上手）→ 02 → 03 → 08 |
| **C++ 程序员**（想快速上手） | 02 → 04 → 05 → 11 → 12 → 07 → 09 → 10 → 16（重点看"与 C++ 的差异"小节）|
| **脚本语言用户**（Python/Lua 背景） | 01 → 02 → 03 → 06 → 08 → 11 → 09 |
| **要嵌入到自己程序里** | 01 → 10 → 14 → 15 → 16 |
| **想读实现/贡献代码** | 见 [`internals/`](internals/)（架构、GC、调度器、模块划分、测试规范）|

---

## 二、章节清单（`docs/guide/`）

| 章 | 文件 | 内容 | 对应设计章节 | 状态 |
|---|---|---|---|---|
| 01 | [01-install-and-run.md](guide/01-install-and-run.md) | 安装、构建、`cupel x.cp2`、REPL 十分钟、第一个程序 | §17 §24 | 待写（v0.1）|
| 02 | [02-basic-syntax.md](guide/02-basic-syntax.md) | cpp2 语法基础：`:=`、类型右置、表达式导向、模块 import | §2.1 §2.2 | 待写（v0.1）|
| 03 | [03-types-and-values.md](guide/03-types-and-values.md) | 内建类型、字面量、string、内存布局与 C++ 的对齐关系 | §2.3 §4 | 待写（v0.1）|
| 04 | [04-functions-and-parameters.md](guide/04-functions-and-parameters.md) | `in/inout/move/out/forward`、函数值、lambda、重载 | §2.1 §2.2 | 待写（v0.1）|
| 05 | [05-classes-and-objects.md](guide/05-classes-and-objects.md) | class、`this`、`operator=` 三形态、继承、`@value`/`@interface` 元函数 | §2.1 §4 | 待写（v0.2）|
| 06 | [06-control-flow.md](guide/06-control-flow.md) | if/while/for、`is`/`as`、表达式化控制流、契约 `pre/post` | §2.1 §12 | 待写（v0.2）|
| 07 | [07-errors-and-safety.md](guide/07-errors-and-safety.md) | 四通道错误模型、`expected`、trap 不可捕获、`unsafe` 块边界 | §10 §23.5 | 待写（v0.2）|
| 08 | [08-collections-and-stdlib.md](guide/08-collections-and-stdlib.md) | vector/map/set/string/slice、std 模块、字符串插值 | §8 | 待写（v0.4）|
| 09 | [09-concurrency.md](guide/09-concurrency.md) | `go` 与 `thread`、mutex/condvar/rwlock/semaphore/atomic、chan、内存序、死锁排查 | **§6** | 待写（v0.3）|
| 10 | [10-host-interop.md](guide/10-host-interop.md) | 宿主注册类型与函数、`CUPEL_HOST_MODULE`、handle 生命周期、异常边界 | **§9** | 待写（v0.4）|
| **11** | [11-ownership-and-raii.md](guide/11-ownership-and-raii.md) | **RAII 是唯一销毁机制**：三类对象、销毁时机与顺序、`defer` 脱糖、GC 边界、反例集 | **§22** | 待写（v0.1）|
| **12** | [12-exceptions.md](guide/12-exceptions.md) | **cppfront 原生异常**：`throw(x)`/`catch`/`rethrow()`、异常安全、展开与析构、零成本和它的代价 | **§23** | 待写（v0.1）|
| **13** | [13-repl-and-cli.md](guide/13-repl-and-cli.md) | REPL 用法与命令、续行判定、`Ctrl-C` 中断、CLI 选项与退出码 | **§24** | 待写（v0.1）|
| 14 | [14-embedding.md](guide/14-embedding.md) | 把 VM 嵌进宿主程序、线程 attach、多 VM 隔离、热重载 | §9.5 §6.6 | 待写（v0.5）|
| 15 | [15-bytecode-and-wasm.md](guide/15-bytecode-and-wasm.md) | 产出 `.wasm`、与 wasm 工具链互操作、wasm32 限制与 EH/threads 依赖 | §3 §7 | 待写（v0.5）|
| 16 | [16-performance-tuning.md](guide/16-performance-tuning.md) | 性能写法建议、基准方法、与 Wren 的对比口径 | **§19** | 待写（v0.6）|

> 状态说明：`待写（vX.Y）` 表示该章在对应里程碑交付；标 **粗体设计章节** 的四章
> （09 并发、10 互操作、11 RAII、12 异常）是项目基底能力，要求与实现同批复审。
> 11–13 之所以排在前面的版本交付，是因为**它们描述的是"默认路径"**：
> 用户第一天写的代码就走这条路径，晚交付等于让用户先学错。

## 三、其它文档区

| 目录 | 内容 | 读者 |
|---|---|---|
| [`reference/`](reference/) | 语言参考：`grammar.md`（EBNF 全文）、`builtins.md`、`bytecode.md`（指令表 + 规范章节对照）| 查手册的人 |
| [`internals/`](internals/) | 实现内幕：`architecture.md`、`gc.md`、`scheduler.md`、`modules.md`、`testing.md` | 贡献者 |
| [`features/`](features/) | 特性提案与设计记录，文件名与 `Tests/Unit/feature_map.tsv` 的 `feature_id` 对应 | 评审者 |

## 四、写作规范（贡献文档前必读）

1. **一章一文件**，文件名 `NN-kebab-case.md`，编号连续；新增章须同步更新本目录表格。
2. 每章严格采用 [`guide/_template.md`](guide/_template.md) 的七段结构
   （目标 / 前置 / 可运行示例 / 要点讲解 / 常见错误 / 与 C++ 的差异 / 延伸阅读）。
3. **示例必须可执行**：标注 ` ```cpp2 run ` 的代码块会被 `tools/docexec` 抽取编译运行，
   并与紧邻的 `<!-- output: ... -->` 期望输出比对；写伪代码一律不合格。
4. **不得描述未实现特性**：章节引用的 `feature_id` 必须在 `feature_map.tsv` 中为 `done`。
5. 中文正文 + 英文术语首现对照（如"写屏障（write barrier）"）；每章顶部标注"适用版本"。

## 五、示例语料（[`examples/`](../examples/)）

`examples/NN_*.cp2` 是**可执行规范**：每个文件既是最小完整示例，也是 CI 验收用例。
文件头注释里写着"期望输出"，由 `cupel-docexec` 抽取并与实际输出逐行比对
（CTest 用例 `cupel_examples`，按里程碑用 `-DCUPEL_EXAMPLES=` 分批开启）。

| 编号 | 主题 | 覆盖特性 | v0.1 状态 |
|---|---|---|---|
| 01 | 最小程序 + 字符串插值 `(expr)$` + 退出码 | `FEAT-MAIN-001`、`FEAT-STR-INTERP-001` | ✅ 全绿 |
| 02 | 零开销 RAII（`operator=(move this)`、逆序销毁、栈展开、move）| `FEAT-RAII-001..005` | 待 v0.1 收尾（需 `@value`/成员函数/异常）|
| 03 | 异常模型（`throw(x)`/`catch`/`rethrow()`/`expected`）| `FEAT-EXC-001..005`、`FEAT-ERR-001` | 待 v0.1 收尾 |
| 04 | 值类型（`@value`、拷贝/移动计数、无堆返回）| `FEAT-VAL-001..005` | 待 v0.1 收尾 |
| 05–10 | 接口、容器、GC、线程、通道、宿主互操作 | 见 `examples/README.md` | v0.2–v0.5 |

## 六、构建文档站点（可选）

```bash
# 纯离线阅读：直接看 Markdown 即可，无需任何构建
# 生成静态站点（dev-only 依赖，不影响运行时零依赖原则）：
pip install mkdocs-material
mkdocs serve -f docs/mkdocs.yml
```

发布时归档 `docs-<version>.zip`，保证用户拿到的指南与二进制同版本。
