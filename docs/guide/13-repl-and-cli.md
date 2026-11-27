# 13 · REPL 与 CLI

> 适用版本：v0.1（CLI 全部可用；REPL 为**回放式最小版**，见 4.7）　｜　对应设计章节：§24　｜　前置章节：01

## 1. 本章目标

- 用 `cupel` 的五个选项把「跑一下 / 只检查 / 看指令量 / 看字节码 / 要帮助」五件事分开做。
- 把四条退出码（`0`/`1`/`2`/`65`）接进 shell 脚本，让 CI 能分辨「编译不过」和「跑崩了」。
- 说清 REPL 的当前状态：**无参数即进会话**（等价 `--repl`），顶层绑定跨行存活、失败不终止会话；
  以及它的实现路线（回放）带来的**明确边界**（重绑定、副作用重放、单行输入）。

## 2. 前置知识

- 需要先读：[01-install-and-run.md](01-install-and-run.md)（构建、`cupel`/`cupelc`/`cupel-wat` 三个工具的分工）。
- 需要知道的 C++ 背景：`main` 的返回值就是进程退出码；会用 shell 的 `$?`、`&&`、`>` 与 `2>`。
- 需要知道的 cupel 背景：脚本拿不到命令行参数，也**没有** `std::exit`/`std::abort`
  （见 [`../reference/builtins.md`](../reference/builtins.md) §3）。

## 3. 可运行示例

脚本没有 argv，也关不掉进程——它能交给调用方的「结论」只有 **`main` 的返回值**。
下面这份自检脚本把这件事当契约用：

```cpp2 run
import std;

// 退出码是脚本唯一的"结论通道"：0 = 通过，非 0 = 有问题（由调用方解释）。
main: () -> int = {
    failed := 2;
    if failed > 0 {
        std::println("自检失败：(failed)$ 处不一致 → 退出码 1");
        return 1;
    }
    std::println("自检通过");
    return 0;
}
```

**预期输出**：

```text
自检失败：2 处不一致 → 退出码 1
```

`return 1` 不是「打印一句话」，而是把 `1` 交给操作系统；上面的输出只是给人看的旁白。
运行器把 `main` 编成导出项 `_start` 并直接调它，`_start` 的返回值再截成低 7 位当退出码。

## 4. 要点讲解

### 4.1 八个选项，各管一件事

| 想做什么 | 命令 | 运行器实际做了什么 |
|---|---|---|
| 跑一遍 | `cupel x.cc2` | 编译 → 校验 → 装载 → 调 `_start` |
| 只验语法/语义 | `cupel --check x.cc2` | 停在校验之后，**不装载不执行**；加 `--stats` 可看编译各阶段耗时 |
| 常量折叠 | `cupel --opt x.cc2` | 降级期折叠常量（快速路径的最小实现）|
| 折叠统计 | `cupel --opt-stats x.cc2` | 同 `--opt`，折叠次数打到 stderr |
| 越界可捕获 | `cupel --checked-bounds x.cc2` | 越界抛 `std::error`（可 `catch(e: std::error)`），默认是 trap |
| 看程序规模 | `cupel --stats x.cc2` | 执行完打两行统计到 stderr：指令数/栈峰值/内存/阻塞次数，以及**编译各阶段耗时**（词法+语法/语义/降级/自校验）|
| 看字节码 | `cupel --dump-wasm x.cc2` | 把模块反汇编成 wat 打到 stderr |
| 防死循环 | `cupel --max-steps=N x.cc2` | 把指令预算从默认的 2 亿改成 `N` |
| 看版本 | `cupel --version` | 打印 `cupel 0.1.0` |
| 快速路径（第一步）| `cupelc --fast x.cc2` | F5 第一步：**跳过产物自校验**（省约 12–15% 编译时间），产物仍逐字节相同（`FEAT-F5-DIFF-001` 守护）；单遍直发是独立里程碑 |

`-h` / `--help` 打印的就是下面这份帮助（走 stdout，方便 `cupel -h | less`）：

```text
用法：cupel <脚本.cc2> [脚本参数...] [选项]   有参数 → 直跑脚本（§24.1）
      cupel                      无参数 → REPL（等价于 --repl）

选项：
  --check           只做词法/语法/语义/校验，不执行
  --opt             常量折叠（快速优化路径的最小实现）
  --checked-bounds  越界插桩：越界抛 std::error，可被 catch(e: std::error) 捕获
  --opt-stats       同 --opt，并把折叠次数打到 stderr
  --stats           打印指令数、调用栈峰值、操作数栈峰值
  --max-steps=N     指令预算（默认 200000000，防死循环）
  --dump-wasm       把编出的模块以 wat 形式打印到 stderr
  --dump-object-kinds 打印每个用户类型的分类（value/resource/graph，§22.4）
  --repl            从 stdin 逐行执行（会话式 REPL：顶层绑定跨行存活）
  -h, --help        显示本帮助
  -V, --version     打印版本号
```

脚本路径之后的非选项参数会作为脚本 argv（`main(args: std::vector<std::string>)` 读取），
不再是用法错误；未知选项仍报 `未知选项` 并退出 `2`。

### 4.2 输出流：stdout 只有脚本的话

这条规则只有一句话：**`stdout` 是脚本的，其余全是 `stderr` 的**。
所以管道用法不需要任何过滤：

```bash
$ cupel examples/01_hello.cc2 --stats > out.txt
[cupel] 指令 20，调用栈峰值 1，操作数栈峰值 2，内存 65536 字节
$ cat out.txt
hello, world
sum = 7
```

统计行、诊断、反汇编、`--check` 的「通过检查」提示，全部只在终端上出现，一个字节都不进 `out.txt`。

| 流 | 内容 | 典型消费者 |
|---|---|---|
| `stdout` | `std::print*` 的输出 | 下一个管道命令、`> file` |
| `stderr` | 诊断、反汇编、统计、`cupel:` 开头的提示 | 人眼、CI 日志 |

### 4.3 四条退出码：让 shell 分得清「编不过」和「跑崩了」

| 码 | 含义 | 什么时候出现 | 谁该关心 |
|---|---|---|---|
| `0` | 成功 | `_start` 返回 0 | 正常路径 |
| `1` | 运行时错误 | trap（除零、越界、预算耗尽…）、模块加载失败、找不到 `_start` | 脚本有 bug |
| `2` | 用法错误 | 没给脚本、未知选项、`--max-steps` 不是正整数、给了两个脚本 | 调用脚本的人写错了命令 |
| `65` | 编译期诊断 | 词法/语法/语义/校验任一环节产出诊断（`EX_DATAERR`）| 写脚本的人改代码 |

真实输出（`Tests/cli/` 下两个门禁用例）：

```bash
$ cupel syntax_error.cc2
syntax_error.cc2:3:5: E_SYN_0101 期望 ';'，实际是 'return'
      return 0
      ^
cupel: 编译失败（1 条诊断）
$ echo $?
65

$ cupel runtime_error.cc2
cupel: 运行时错误 E_RT_0401：i32.div_s 除零
$ echo $?
1
```

两者分开的价值在于脚本可以区别对待：

```bash
for f in examples/*.cc2; do
    cupel --check "$f" || { echo "语法坏了：$f"; exit 65; }
done
```

`--check` 只走前端，因此**通过检查不等于能跑**：它不校验「有没有 `main`」。

### 4.4 `--max-steps`：预算按指令算，不按时间算

```bash
$ cupel loop.cc2 --max-steps=10
cupel: 运行时错误 E_RT_0400：指令预算耗尽（上限 10 步）
$ echo $?
1
```

- 单位是**指令条数**（含导入调用），不是秒。同一份脚本每次都在同一处撞上限，可复现、可对比。
- 默认 `200000000`（2 亿）：足够跑完 `examples/` 里所有示例，又能兜住真死循环。但**它不是一个"小"上限**——
  本机 Debug 构建下一次真死循环要约 17 秒才撞到它（解释器约 1.1 千万步/秒），Release 快数倍。
  所以批量跑脚本时请显式给小值（比如 `--max-steps=5000000`），别让一份坏脚本拖住整批。
- 撞上限属于**运行时错误**（`E_RT_0400`），和除零、越界同一条通道：它是 trap，`catch` 拦不住（见 [07](07-errors-and-safety.md)）。

### 4.5 `--stats` 的四个数字怎么读

```text
[cupel] 指令 20，调用栈峰值 1，操作数栈峰值 2，内存 65536 字节
```

| 字段 | 含义 | 拿它判断什么 |
|---|---|---|
| 指令 | 实际执行过的字节码条数 | 两种写法谁更省（同一份输入对比）|
| 调用栈峰值 | 同时存活的帧数最大值 | 递归深度、是否真的内联 |
| 操作数栈峰值 | 值栈上的最大值个数 | 临时对象是否过多 |
| 内存 | 线性内存字节数（1 页 = 64 KiB）| `(memory 1 17)` 这类预留是否过大 |

四个数字都是**执行完**才打印的，所以它配的是「先跑通，再谈优化」的顺序；
要拿它做性能对比，请按 [16](16-performance-tuning.md) 的口径固定构建预设。

### 4.6 `--dump-wasm`：看见前端到底把你写的代码变成了什么

```bash
$ cupel examples/01_hello.cc2 --dump-wasm 2> hello.wat
$ head -7 hello.wat
(module
  (type $t0 (i32) -> ())
  (type $t1 () -> ())
  (type $t2 () -> i32)
  (import "cupel" "print_str" (func $0 (i32) -> ()))
  (import "cupel" "print_i32" (func $1 (i32) -> ()))
  (import "cupel" "print_nl" (func $2 () -> ()))
```

注意三点：`print_str` 等三个内建变成了 **import**（不是内部函数）；脚本的 `main` 是导出的 `_start`
（函数索引在 import 之后，所以是 `$3` 而不是 `$0`）；常量字符串落在数据段里、靠 `i32.const` 取地址。

反汇编走 stderr，因此 `cupel x.cc2 --dump-wasm > out.txt` 仍然只留程序输出。
它和 `cupel-wat hello.wasm` 的区别是：这里不需要先落盘 `.wasm`。

### 4.7 REPL：无参数即进会话（回放式最小版）

```bash
$ cupel
cupel> x := 3
cupel> x + 1
4
cupel> :quit
```

顶层绑定在下一行仍可见，这正是 §24.3 要求的「上次定义的变量这次还在」。实现走的是**回放**路线
（初稿允许的 v0.1 取舍）：

1. 维护一份「已提交语句」的 transcript；
2. 每输入一行，就把 `transcript + 新行` 整段重新编译成一个 `main` 跑一遍——
   于是 `x := 3` 与下一行 `x + 1` 天然落在同一个块作用域里；
3. 只把相对上次成功回放**新增**的那段 stdout 打出来（前缀截断），同一行不会被重复打印；
4. 任何编译/装载/运行失败**只打诊断、不终止会话**（诊断的位置折回 `<repl>:1`，列号减掉缩进）。

会话命令：

| 命令 | 作用 |
|---|---|
| `:list` | 打印当前会话源码 |
| `:save <path>` | 把会话源码写成可直接 `cupel <path>` 运行的 `.cc2`（输出与 REPL 一致）|
| `:help` | 命令帮助 |
| `:quit` / `:q` | 退出 |

输入规则：语句结尾的 `;` 可省略（块语句以 `}` 结尾则不补）；一行只写表达式时自动回显
（内部包成 `std::println("{}", <expr>)`）。提示符默认**不打印**（管道输出保持干净），
交互时用 `CUPEL_REPL_PROMPT=1` 打开。

**边界（写清楚，不装）**：

| 边界 | 后果 / 用法 |
|---|---|
| 每行重跑历史 | n 行是 O(n²) 的工作量（实测 100 行约 0.1s）；历史里的副作用会被**重放**，只靠 stdout 截断避免重复显示 |
| 非确定性/IO/线程语句 | 重放结果可能与"只执行一次"不同——REPL 里别拿它做基准 |
| 同名 `:=` 重绑定 | 报重复声明（会话不退出）；请改用 `=` |
| 只支持单行输入 | 没有续行 `...>`；多行块请写成一行 |
| `:list`/`:save` 的展示 | 展示的是内部回显包装（例如 `std::println("{}", x + 1);`），不是原始输入行 |
| 行编辑/Tab 补全/Ctrl-C | 尚未实现（§24.4）|

想交互地试东西时，REPL 现在可用；但涉及性能、并发、文件副作用时，仍建议写成脚本跑。

### 4.8 两个调试开关（环境变量）

| 变量 | 作用 | 什么时候用 |
|---|---|---|
| `CUPEL_DUMP_ON_ERROR=1` | lowering 产物没通过类型栈校验时，把（非法的）wat 打到 stderr | 报「内部错误：lowering 产物未通过类型栈校验」时，看是哪条指令栈不等高 |
| `CUPEL_NO_SORT` | 跳过 lowering 里的排序步骤 | 内部诊断开关，**不保证长期存在**，不要写进脚本 |

第一个是给用户准备的（也是给报 bug 用的：附上那段 wat 基本就能定位）；第二个属于实现内幕。

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| 退出码 `2`，提示未知选项 | 选项拼错（选项必须 `--xxx`，`-h`/`-V` 是例外）| 看 `cupel -h` |
| 退出码 `65`，但终端上看不见任何错误 | 诊断在 stderr，被 `2>/dev/null` 吞了 | 别吞 stderr；CI 里单独收集它 |
| 退出码 `1`，消息是 `E_RT_0400：找不到导出项 '_start'` | 脚本没有 `main`（`--check` 能过，所以容易漏）| 补上 `main` |
| `--check` 通过，真正跑起来却很快失败 | `--check` 只走前端，不做链接/运行期检查 | 用它筛语法，用真跑筛行为 |
| 退出码 `1`，只有一行 `E_RT_0400：指令预算耗尽` | 死循环或递归爆栈 | 查循环条件与 `continue` 落点（见 [06](06-control-flow.md)）|
| `cupel: 未知选项 '-x'` | 选项必须写成 `--xxx`；`-h` 是唯一单横线选项 | 看 `-h` |
| `cupel: --max-steps 需要一个正整数` | 给了 `abc`、`0`、`1.5` | 给十进制正整数 |
| 统计行跑到 `out.txt` 里去了 | 用了老版本（统计曾走 stdout）| 升级；现在的约定是 stderr |
| `-h` 的输出被重定向进了文件、还想看 | 帮助刻意走 stdout | 想连帮助一起存就别加 `>`，或接受这一点 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| 命令行参数 | `main(int argc, char** argv)` | 无（v0.1 没有 `std::env`）| 脚本侧入口保持最小；要参数就由宿主注册成函数传进来（[10](10-host-interop.md)）|
| 退出方式 | `return` / `std::exit` / `std::abort` | **只有** `main` 的返回值 | 退出码是唯一结论；中途"想退出"是设计味道，该返回错误通道 |
| 诊断走哪 | 各编译器不一致（MSVC 走 stdout，GCC 走 stderr）| 一律 stderr | 管道友好：`stdout` 只放程序输出 |
| 退出码含义 | 由程序自定 | `0/1/2/65` 由运行器约定（`65` = `EX_DATAERR`）| CI 不必解析文案就能区分"编不过"和"跑崩了" |
| 执行入口 | 链接器找 `main` | 运行器调导出项 `_start`（由 `main` 生成）| 与 wasm 的「导出函数 + start」模型对齐（[15](15-bytecode-and-wasm.md)）|
| 交互式 | 无（编译型）| REPL 已交付（回放式，§24.3 最小版）| 每行重跑历史，代价明确写在 4.7；真·会话模块（保留线性内存 + REPL frame）仍是后续里程碑 |

## 7. 延伸阅读

- 错误码全表：[../reference/errors.md](../reference/errors.md)（`E_SYN` / `E_SEMA` / `E_LOW` / `E_RT` / `E_LINK`）
- 内建函数与格式串：[../reference/builtins.md](../reference/builtins.md)
- 退出码的门禁：`Tests/cli/cli_exit_codes.cmake`（`ctest -R cupel_cli`）
- 构建与预设：[01-install-and-run.md](01-install-and-run.md)
- 相关设计章节：§24（REPL 与 CLI）、§1.3（执行通路）
