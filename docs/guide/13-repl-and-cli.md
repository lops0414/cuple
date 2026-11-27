# 13 · REPL 与 CLI

> 适用版本：v0.1（CLI 全部可用；REPL 未交付，见 4.7）　｜　对应设计章节：§24　｜　前置章节：01

## 1. 本章目标

- 用 `cupel` 的五个选项把「跑一下 / 只检查 / 看指令量 / 看字节码 / 要帮助」五件事分开做。
- 把四条退出码（`0`/`1`/`2`/`65`）接进 shell 脚本，让 CI 能分辨「编译不过」和「跑崩了」。
- 说清 REPL 的当前状态：**v0.1 没有**，无参数时立刻报错退出 `2`，不会静默等 stdin。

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
用法：cupel <脚本.cc2> [脚本参数...] [选项]      有参数 → 直跑脚本（§24.1）
      cupel                                     无参数 → REPL（v0.2 交付）

选项：
  --check           只做词法/语法/语义/校验，不执行
  --opt             常量折叠（快速优化路径的最小实现）
  --checked-bounds  越界插桩：越界抛 std::error，可被 catch(e: std::error) 捕获
  --opt-stats       同 --opt，并把折叠次数打到 stderr
  --stats           打印指令数、调用栈峰值、操作数栈峰值
  --max-steps=N     指令预算（默认 200000000，防死循环）
  --dump-wasm       把编出的模块以 wat 形式打印到 stderr
  --repl            从 stdin 逐行执行（基础 REPL，无跨行状态）
  -h, --help        显示本帮助

输出流：stdout 只有脚本输出；诊断/反汇编/统计/提示全走 stderr。
退出码：0 成功 / 1 运行时错误 / 2 用法错误 / 65 编译期诊断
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

### 4.7 REPL：v0.1 没有，而且不装样子

```bash
$ cupel
cupel: 未给出脚本路径。REPL 将在 v0.2 交付，当前请用：cupel <脚本.cc2>
...（随后打印完整帮助）
$ echo $?
2
```

为什么不干脆「读 stdin 直到 EOF」：那样 `echo '' | cupel` 和 CI 里少写一个文件名都会**挂住**，
挂住比报错难查十倍（§18.7 的同一条判据）。所以缺参数时立刻说清楚、退 `2`。

REPL 要真交付，至少得先有三块地基（§24.3）：

1. **会话模块**：每输入一行就产出一个独立模块，历史里的符号要能被后续行看见（需要符号表跨模块存活）。
2. **保留线性内存**：今天的 `Vm::load` 是「一个模块一块内存」，REPL 得让多轮输入共用一块。
3. **表达式回显**：一行只写 `1 + 2` 时该打印 `3`——这需要一条「最后一条表达式自动打印」的规则，而 cupel 目前没有。

在那之前，想交互地试东西就这么做：写个十几行的小文件，反复 `cupel --check t.cc2 && cupel t.cc2`。
`--check` 快得多，语法错不必等执行。

### 4.8 两个调试开关（环境变量）

| 变量 | 作用 | 什么时候用 |
|---|---|---|
| `CUPEL_DUMP_ON_ERROR=1` | lowering 产物没通过类型栈校验时，把（非法的）wat 打到 stderr | 报「内部错误：lowering 产物未通过类型栈校验」时，看是哪条指令栈不等高 |
| `CUPEL_NO_SORT` | 跳过 lowering 里的排序步骤 | 内部诊断开关，**不保证长期存在**，不要写进脚本 |

第一个是给用户准备的（也是给报 bug 用的：附上那段 wat 基本就能定位）；第二个属于实现内幕。

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| 什么都没输出，退出码 `2` | 忘了给脚本路径（REPL 未交付）| `cupel 你的脚本.cc2` |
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
| 交互式 | 无（编译型）| REPL 定在 v0.2 | 交互需要会话级模块与保留内存，不能拿"每次重新加载"糊过去 |

## 7. 延伸阅读

- 错误码全表：[../reference/errors.md](../reference/errors.md)（`E_SYN` / `E_SEMA` / `E_LOW` / `E_RT` / `E_LINK`）
- 内建函数与格式串：[../reference/builtins.md](../reference/builtins.md)
- 退出码的门禁：`Tests/cli/cli_exit_codes.cmake`（`ctest -R cupel_cli`）
- 构建与预设：[01-install-and-run.md](01-install-and-run.md)
- 相关设计章节：§24（REPL 与 CLI）、§1.3（执行通路）
