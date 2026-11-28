# 测试与门禁

> 适用版本：v0.4　｜　读者：要加用例、要改门禁、或要判断"这个改动该被谁拦住"的人　｜　对应设计章节：§18、§20、§21

## 1. 一张表：谁在拦什么

| 门禁 | 数量（v0.4）| 拦住什么 | 命令 |
|---|---|---|---|
| 单元测试 | 10 个可执行文件 / 933 个用例 / 50 个测试文件 | 语言与各域的行为 | `ctest` |
| Golden 快照 | 1 项（token / AST / wat 三类）| 编译器**行为漂移**（产物变了）| `ctest -R golden` |
| 文档示例 | 1 项 / 58 个 `cpp2 run` 块 | 文档腐烂（示例编不过、输出过期）| `ctest -R docs` |
| 示例语料 | 3 项（01–09/11/12 经 docexec；10 经宿主；host_demo）| 端到端可运行 + 输出逐字节 | `ctest -R examples` |
| CLI 契约 | 1 项 / 16 个断言 | 退出码 0/1/2/65 与 `stdout` 纯净 | `ctest -R cli` |
| 静态门禁 | 5 项（include / deps / feature_map / hygiene / feature_links）| 纪律问题（见 §7）| `ctest -R "ci\|feature_links"` |

合计 27 项 CTest（2026-11-27 实测）。所有单元测试都是**进程内**跑（不需要起子进程），只有两类例外需要子进程：
`cupel_unit_harness`（验尸自测）与 `cupel_host_demo`（真宿主程序）。

## 2. 单元测试

### 2.0.1 sanitizer 预设的本机可验证范围（2026-11-28）

| 预设 | Windows 本机 | 依据 |
|---|---|---|
| `dev`（Release） | ✅ 27/27 | 2026-11-28 实测 |
| `debug`（Debug） | ✅ 27/27 | 2026-11-28 实测 |
| `ci`（Release + `/WX`） | ✅ 27/27 | 2026-11-28 实测（**此前连编译都过不去**，见下） |
| `asan` | ✅ 31/31（除 F5 全量门禁）| MSVC ASan；**GC 压力 + 慢速用例也跑过**：`CUPEL_GC_STRESS=1 CUPEL_SLOW_TESTS=1 --filter=gc` = 53 用例 / 289 断言 / **0 条 ASan 报告**（含并发标记与 4×30 万分配的慢速锁序用例）|
| `asan-strict` | ✅ 27/27 | MSVC ASan + 严格选项（`abort_on_error`/`detect_stack_use_after_return` 等）|
| `asan-strict`（**预设** `ctest --preset asan-strict`） | ✅ 27/27 | 预设自带 `CUPEL_GC_STRESS=1`；CI 里只在 nightly 跑 |
| `ubsan` / `tsan` / `coverage` | ⛔ 预设不适用 | `CMakePresets.json` 里带 `hostSystemName != Windows` 条件：MSVC 没有 TSan、UBSan 与 gcov 那套工具链 |

**关于 `ci` 预设**：它带 `CUPEL_WERROR=ON`，而这条线长期是红的（`getenv` 的 C4996 ×18、`_putenv` 的 C4273、
嵌套类型访问的 C4240、参数遮蔽的 C4457、u64→u32 的 C4244、`if constexpr` 的 C4702），
外加一条**只在 Debug 下成立**的 GC 压力用例（300 节点在 Release 下跑完时异步回收还没完成）。
2026-11-28 已全部修掉：环境变量读取统一到 `env_get`/`env_flag` 两个入口（豁免只维护一处）、
前向声明移进 private 区、`typed_span` 先判 u32 上限、压力用例改用 20000 节点（Release 实测 26 轮 vs 2 轮）。

所以"全预设门禁绿灯"在 Windows 上能核对的是 `dev`/`debug`/`ci`/`asan`/`asan-strict` 五个（后者此前**连 test preset 都没有**，
`ctest --preset asan-strict` 直接报错——已补上并本机跑通 27/27）；另外三个只能由 Linux CI 给出证据，
这一点写进 TODO 对应条目，避免下一次又用"本机跑不了"当结论而没记录。

### 2.0.2 wasm 规范一致性（`.wast` 驱动，2026-11-28）

新工具 `cupel-wast`（`tools/cupel-wast.cpp` + `tools/wast_driver.hpp`）直接读 `ref/wasm-spec/test/core/*.wast`
（**只读**），把 `assert_return` / `assert_trap` / `assert_invalid` 子集跑在解释器上：

```bash
./build/tools/cupel-wast.exe --dir=ref/wasm-spec/test/core --files=i32,i64,f32,f64
./build/tools/cupel-wast.exe --dir=ref/wasm-spec/test/core --all     # 全 97 个文件
```

**这条已经进了 `ctest`**（`cupel_wast_core`，1.7 秒）：20 个核心文件必须 **0 失败**，
判据只看工具输出的**纯 ASCII 机读行** `TOTAL pass=N fail=N skip=N`；语料是 gitignored 的施工参照，所以门禁**只在语料存在时注册**
（`if(EXISTS ref/wasm-spec/test/core)`）——CI 上没有语料不能因此判红，而本地/带语料的环境
用它把"0 失败"这件事锁住，避免以后改坏而没人发现。

> **这条门禁真的抓到过东西**：它在 `ci`（Release）预设下挂了 8 条，而 Debug 全绿——
> 根因是 `/O2` 把 `f32.trunc` 直接编成 `roundss`，x86 这几条指令会**原样带出 sNaN 载荷、不置 quiet 位**，
> 而 Debug 下 `std::trunc` 走 CRT 的 double 版本、中转时顺带 quiet 了。规范要求算术结果的 NaN 必须是**算术 NaN**。
> 修法是显式置位（FEAT-INTERP-NAN-001）。**教训：只跑 Debug 会漏掉"优化级别相关"的语义缺陷**，
> 所以 `ci` 预设必须和 Debug 一起跑。

> 为什么门禁解析 ASCII 行而不是中文"合计"行：CMake 捕获子进程输出时会按控制台码页转码
> （Windows GBK 下 UTF-8 中文会被打散），门禁于是报"找不到合计行"——那是**解析不可靠**，不是真的失败。

**当前真实数字**（20 个文件，2026-11-28）：

| | 通过 | 失败 | 跳过 |
|---|---:|---:|---:|
| 20 个文件合计 | **7387** | **0** | 333 |

纯数值核心是**全绿**的：`i32` 457/0、`i64` 413/0、`f32` 2511/0、`f64` 2511/0、`local_get/set` 87/0、
`nop` 87/0、`unreachable` 63/0、`call` 82/0。失败集中在**控制流校验**（`br_if`、`func`、`br`、`loop`、`select`），
已归出 10 个根因并各有最小复现，登记在 `TODO.md`。

**已修 3 个根因**（462 → **95**）：
- 解码器**隐式函数 label**（函数体自身是一层 label，`br 0` 在最外层合法）——`br_if` 25→114、`func` 40→55；
- 解码器 `f32.const` **signaling NaN 按位往返**（不再经 `float` 中转被 quiet）；
- 校验器**多态栈与分支元数**重写（每帧独立 `unreachable` + `kBot` 哨兵、`select` 不默认 i32、
  loop 用**参数**元数作分支元数、end 要求精确栈高、`br`/`return` 不能越过当前帧高度）——
  `block` 169→173、`if` 138→145、`loop` 13→80、`return` 62→83、`select` 25→113；
- 解释器 `finish_frame` 改从**栈顶**取结果（`return` 之前留着多余值时返回旧值）。

**已修第 4 个根因**：函数**多值返回上限 4 → 16**（`wasm::kMaxFuncResults` 统一常量）——
`func` 55→**124**（69 条 `E_WASM_0304` 全消失），20 文件合计 7292→**7361**。

**这 20 个文件现在是 0 失败**（剩余 333 条全是驱动不支持而**跳过**的，不计入通过率）。最后收掉的是：
`global` 初值表达式校验（10）、`memory` limits 与 data-without-memory（10）、
`br`/`br_if` 的"解码期拒 vs 规范要求 validate 期拒"（6）。
宿主多返回值上限仍是 **4**（`abi::kMaxHostResults`）——那是 thunk 结果打包的独立 ABI 边界。

**全语料（97 个 `.wast`）**：`--all` → **18765 通过 / 1 失败 / 1297 跳过**（21 秒跑完）。
> `--files` 有**默认子集**（20 个）。不传参数时工具会在 stderr 打一句"只跑了默认 20 个，要看全语料请加 `--all`"
> —— 这行提示是**踩过坑之后加的**：曾把"20 个文件 0 失败"当成"全语料 0 失败"。

失败最集中的文件（这就是下一批目标）：

| 文件 | 失败 | 典型根因 |
|---|---:|---|
| `elem` | **1** | wasm 3.0 typed-refs（`(ref func)` 表类型 + 表达式形 elem 段）——v0.2 范围外，唯一保留 |

**尾调用指标（2026-11-28）**：`return_call` 0→43 通过、`return_call_indirect` 1→23（全链路落地，解释器是真尾调用：复用当前帧基址、`frames.size()` 不增长）。

最后收掉的几条里有两个值得记的：
- `binary.wast:1237` 原先是**病态输入**：type 段把 `0x63`（`ref null`）后的 s33 堆类型当成"结果个数"，
  读出 **2^31 个结果**——该单例耗时 **71 秒、约 2GB 内存**。补 `s33()` 解码后即时通过。
- `data.wast:543` 不是 skip，而是 `memory.init`/`data.drop`（0xFC 0x08/0x09）**整条链没实现**；
  这次补齐了 Op/解码/校验/解释器/驱动，并加了 `data.drop` 后段长视为 0 的语义。

**`assert_malformed`（1292 条转正）**：1370 条里 1292 条现在**真的判定**、0 失败、78 仍 skip。
两种载体分开判：`module binary` 直接把字节交 `wasm::decode`（拒绝=pass，接受=**fail**，不许塞回 skip）；
`module quote` 走四段流水线（严格 token → 注解 → 文本子集编译 → 重编码 decode），
关键在编译失败时**首次定性优先**区分"我们已实现的文本规则判它非法"（pass）与"能力缺口"（skip）——
两套通道互不覆盖，所以不能拿"没实现"冒充"畸形"。
> 这一项最大的价值不是 −1292 skip，而是**顺带暴露了 13 类解码器缺陷**（UTF-8 完全不校验、
> 段内解析错误被 `if (!sub.ok()) break;` 静默吞掉、LEB 末字节未使用位不校验、未知 section id 当自定义段、
> **data count 段完全没实现**、我们自己的编码器从不发 data count…）。判据收紧是全局生效的，
> `--all` 回归证明 pass 只升不降、fail 不变。

**已收掉的类别**（每类都留下了定向单测）：`align` 44→0（根因是**校验器不消费对齐提示**，
不是运行时把非对齐当非法）、`conversions` 35→0（含 8 条 `trunc_sat` 实现）、`exports` 29→0、
`elem`/`data`/`table` 29→1、`linking` 10→0（**诚实降级为 skip**：没有多模块链接，不拿未改写的共享表/内存状态硬判）。

**"跳过"不算通过**：333 条跳过里有多值 block（驱动不支持）、`assert_malformed`（未实现）、
非 spectest 导入等，驱动会按类别计数打印——宁可报"跳过"也不把它混进通过率。

### 2.1 一个域一个可执行文件

`Tests/Unit/CMakeLists.txt` 里每个域一行 `cupel_add_unit_test(cupel_unit_<domain> …)`。
用例文件按域分组，**一个特性至少一个落点**（§18.1）。

### 2.2 宏

```cpp
import std;
import cupel.test;
#include "framework.hpp"          // 只转发宏，不含任何标准库头

CUPEL_TEST(arith, add_wraps_i32) {
    auto r = run_source("main: () -> int = { … }");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK_EQ(r.output, std::string{"42\n"});
    CUPEL_CHECK_DIAG(r.diagnostics, ErrCode::sema_type_mismatch, 3);
}
```

| 宏 | 用途 |
|---|---|
| `CUPEL_TEST(suite, case)` | 注册一个用例（静态注册，名字 `suite.case`）|
| `CUPEL_CHECK(expr)` | 布尔断言 |
| `CUPEL_CHECK_EQ/NE(a, b)` | 相等/不等（含格式化输出）|
| `CUPEL_CHECK_DIAG(diags, code, line)` | 断言"第一条诊断 = 某错误码 + 某行" |

### 2.3 失败怎么收尾

- **fail-fast**：断言失败立即走 `fatal::die(Kind::check, …)`，写现场（stderr + 同目录
  `fatal_trap.txt`）并以**码 3** 退出。
- 唯一聚合模式是 `--collect`：跑完全部用例，仍然以码 3 收尾——判据只看"非 0 且是 3/4"，
  不靠解析输出文本。

```bash
build/Tests/Unit/cupel_unit_lang.exe --filter=interop      # 只跑一个子集
build/Tests/Unit/cupel_unit_lang.exe --list                # 列出全部用例名
```

### 2.4 并发与 GC 压力用例

- `thread_test.cpp` 覆盖 WorkerPool 的完成计数、`wait_idle` 重复使用、析构排空、
  16 线程压力；这些用例曾抓住 `pending_++` 与入队顺序的竞态。
- `chan_test.cpp` 覆盖无缓冲 `chan<T>(0)` 的发送/接收会合。
- `gc_test.cpp` / `interop_test.cpp` 覆盖 `CUPEL_GC_STRESS=1` 下的强制回收、
  宿主 root 保活/释放、返回值逃逸存活。
- ASan 预设把 `CUPEL_GC_STRESS=1` 注入测试环境，因此 `ctest --preset asan`
  同时是 GC 压力套件。
- ASan 优化档位一致性：`build/asan-o1` / `build/asan-o2`（Release + `/O1`/`/O2`
  + `CUPEL_SANITIZE=address`）在 `ASAN_OPTIONS=abort_on_error=1:symbolize=1:exitcode=4`
  下均 **22/22**，无非预期 ASan 报告；harness 的 `av_read/av_write` 是预期的
  access-violation 用例，按 ASan 的 exitcode=4 收尾。

### 2.5 `feature_map.tsv` 是"用例的账本"

`Tests/Unit/feature_map.tsv` 一行一条特性：

```
feature_id   章节   特性   状态   测试文件   用例数
FEAT-INT-004 §9.4  编译时有注册、运行期未绑 → E_LINK_0500  done  Tests/Unit/lang/interop_test.cpp  1
```

门禁（`tools/ci/check_feature_map.py`）核对三件事：

1. 源码里每个 `CUPEL_TEST` 都能被某个 `feature_id` 认领（按测试文件 + 用例数）；
2. 表里写的用例数 = 实际扫出来的用例数；
3. `status` 只能是 `done` / `pending` / `partial`，`pending` 的条目必须真的没有用例。

所以"删了一个用例忘了改表"和"加了一个用例没登记"都会在 `cupel_ci_feature_map` 上失败。

## 2.9 挂起/崩溃怎么查（cdb）

**工具**：`cdb`（Windows Debugging Tools，本机 `~/bin/cdb`，版本 10.0.29680）。它给出**完整符号化栈**，
所以定位挂起/崩溃不再需要自造探针。此前我为查一个并发 GC 死锁临时加过
`CUPEL_GC_WATCHDOG=<秒>`（超时打印协调面状态 + 标记线程阶段）——它仍有价值（拿不到线程栈时的替代品），
但**首选 cdb**。

**① 崩溃**（用仓库自带的自测入口验证过）：

```bash
cdb -c "g; ~*k; q" ./build/Tests/Unit/cupel_unit_lang.exe --die=av_read
```

`-c "g"` 先跑、`~*k` 打**所有线程**的栈、`q` 退出。实测输出（已符号化）：

```
(b4f4.b578): Access violation - code c0000005 (first chance)
  cupel_unit_lang!cupel.core.fatal::cupel::fatal::die_by_name+0x721
  cupel_unit_lang!cupel.test::cupel::test::run_all+0x301
  cupel_unit_lang!main+0x1c
```

**② 挂起**（附着到活进程——这是挂起唯一可靠的诊断方式）：

```bash
# 1) 找 Windows PID（Git Bash 的 $! 是 MSYS 的 PID，不是 Windows 的，别用）
MSYS_NO_PATHCONV=1 cmd /c "tasklist /FO CSV /NH" | grep -i cupel
# 2) 附着并 dump 全部线程栈
cdb -p <PID> -c "~*k 10; q"
# 3) 收尾
MSYS_NO_PATHCONV=1 cmd /c "taskkill /F /PID <PID>"
```

实测（附着到正在跑慢速锁序用例的 `cupel_unit_lang`）：8 条线程，主线程停在 `Vm::invoke_host`、
一个 worker 停在 `Vm::exec` —— **一眼看出谁在等谁**，不用猜。
看单个线程完整栈：`cdb -p <PID> -c "~3s; ~3k; q"`（`~Ns` 选线程）。

**③ 两个坑**：
- Git Bash 里 `cmd //c` 与 `MSYS_NO_PATHCONV=1 cmd /c` **不一样**——带 `MSYS_NO_PATHCONV=1` 时必须用
  **单斜杠** `/c`，否则 `cmd` 进交互模式（我踩过，表现为只回显版本号）。
- `cdb` 启动时会打一堆 `Repository/Nuget` 环境准备噪声，过滤掉或重定向到文件再看。

## 3. Golden 快照

`Tests/Golden/*.cpp2` 每个源文件配三类文本快照：`*.tokens.txt` / `*.ast.txt` / `*.wat.txt`。

```bash
build/tools/cupel-golden.exe --dir=Tests/Golden              # 比对
build/tools/cupel-golden.exe --dir=Tests/Golden --update     # 更新（改完必须人工 review diff）
```

差异意味着"编译器的产物变了"，**不是"测试过期了"**。`--update` 之后要人工读一遍 diff：
多了一条指令、少了一个 `local_set`，背后往往是语义变化。

## 4. 文档示例（doccheck）

`docs/**/*.md` 里所有标记 ` ```cpp2 run ` 的代码块会被抽出来编译执行，
输出写在紧随其后的 `**预期输出**：` 代码块里，做 **逐字节**比对（去尾部空行；门禁的格式解析待工具侧跟进）。

```
build/tools/cupel-doccheck.exe --dir=docs --filter=13 -v
```

要求：写伪代码、输出过期、用了未实现特性，三种情况都会红。所以文档里的每段示例都是"能跑的"。

## 5. 示例语料（docexec）

`examples/*.cc2` 的期望输出写在**文件头注释**里：

```
// 期望输出：
//   hello, world
//   exit code = 0
```

`docexec` 额外校验**退出码**这一行；并发生序不确定的示例用 `// 输出：不确定顺序` 声明，
此时只校验"跑通 + 退出码 0"。

```bash
build/tools/cupel-docexec.exe --dir=examples --only=01,02
build/tools/cupel-docexec.exe --dir=examples --only=10 --host=host_demo   # 需要宿主注册表的那一个
```

`CUPEL_EXAMPLES` 是"本里程碑承诺全绿的编号前缀"，**不用 CACHE 变量**：否则第一次 configure 的值
会被永久记住，加了新示例也不会真的跑。

## 6. CLI 契约（`Tests/cli/`）

`cli_exit_codes.cmake` 用 CMake 脚本（不是 CTest 属性）精确断言退出码：

| 用例 | 期望 |
|---|---|
| `cupel ok.cc2` | 0，且 stdout 只有 `cli ok\n` |
| `--stats` | 0，stdout 仍只有程序输出 |
| `--check` | 0，stdout 为空 |
| 语法错 | 65，stderr 有 `E_SYN_` |
| 运行时 trap | 1，stderr 有 `E_RT_0401` |
| `--max-steps=1` | 1，stderr 有 `E_RT_0400` |
| 无参数 | 2，stderr 有 `REPL`，且**立刻返回**（不挂住）|
| `--max-steps=abc` / `=0` / 未知选项 / 两个脚本 | 2 |

> 为什么用 CMake 脚本：CTest 只能判"过/不过"，判不了"具体是哪个码"。而这里要的正是精确的码。
> 同理，`stderr` 里只比对 ASCII 片段（错误码、选项名）——CMake 的 `execute_process` 在 Windows 上
> 会按控制台代码页解码子进程输出，中文子串比不中，这是工具链限制而不是被检查的行为。

## 7. 静态门禁

| 门禁 | 规则 | 为什么 |
|---|---|---|
| `check_include.py` | `modules/`、`src/`、`tools/` 禁止任何 `#include <…>`（`cupel.core.fatal` 例外）| 全项目模块化，禁止"混着头文件用" |
| `check_deps.py` | 只允许 `ALLOWED` 表里的依赖边；无环；分区不对外 | 依赖图塌陷成完全图就再也拆不开 |
| `check_feature_map.py` | 每个 `CUPEL_TEST` 都有归属、数量一致 | "有用例但没人知道它测的是哪条特性"等于没有 |
| `check_hygiene.py` | §18.7.9 的禁止清单 | 见下 |
| `check_links.py` | `docs/**/*.md` 与根 `README.md` 的相对链接必须指向存在的文件（`_template.md` 的占位符跳过）| 文档里指向已改名文件，读者点进去就是 404 |
| `check_feat_refs.py` | 文档/示例里出现的 `FEAT-...` 编号必须在 `feature_map.tsv` 里登记（通配 `FEAT-STR-*` 与区间 `..` 跳过）| 挂着不存在的编号，读者按图索骥会扑空 |

**已知缺口**（2026-11-24 实测，见 `bytecode.md` §10）：编译器日常只发射 **58 种助记符**
（190 个操作码的约 30%）；`f32.*` 全套、`f64` 子宽 load、`memory.atomic.wait32/64`
等指令**解释器支持但没有脚本层触发**，也就没有测试走过那些解释器分支。

**`br_table` 的情况不同，要单独说**：它不是「没测试」，而是**解码器直接拒绝**——
`wasm.binary.cppm:958` 读完标签表后 `r.fail(ErrCode::wasm_bad_opcode)`（注释写着「v0.1 不降低 br_table」）。
所以编译器发不出来（自校验会失败）、解释器里那个 `case wasm::Op::br_table` 是**不可达代码**。
这是「wasm-spec core 全量一致性」（TODO §3 第 56 项）的**实质缺口**，补它需要：
`Instr` 增加标签表旁路池（当前只有 `op/a/b` 三个 u32）→ 解码/编码 → 校验 → 解释器接线，
再让 `select_stmt` 用它替换顺序 `if` 链。这是一轮做不完的活。
| `tools/gate/feature_links.py` | 每个 `examples/*.cc2` 头部的特性编号都必须在 `feature_map.tsv` 里且为 `done`；README 清单要列出该文件 | 示例是规范：头部的特性编号回链断了，示例就退化成宣传材料 |

`check_hygiene.py` 的禁止清单（命中即失败）：

1. `DebugBreak` / `__debugbreak` / `int 3`——无调试器时变错误对话框；
2. `MessageBox*`；
3. 直调 `_CrtDbgReport`（绕过统一出口，证据格式不一致）；
4. `system("pause")` / `getchar()` / `std::cin.get()` 收尾——挂死 CI；
5. `Tests/` 下 `catch (...)` 后继续跑——把"崩了"变成"静默跑完"；
6. CTest 用 `PASS_REGULAR_EXPRESSION` 判成败——崩了的进程可能因输出里恰好有某个词被判通过；
7. 测试 TU 里自写 SEH（`__try` / `__except` / `AddVectoredExceptionHandler`）——与设施抢接管权；
8. 抑制白名单（`no_sanitize` / `ASAN_OPTIONS=…suppressions`）——§21.9 要求必须为空。

豁免只有两处：`Tests/support/`（它就是那个统一出口）与 `modules/cupel.core.fatal.cppm`。

## 8. 致命路径怎么被验证（harness 自测）

`Tests/Unit/harness/` 不是语言特性测试，它测的是"**断言失败会不会把 CI 挂死**"：

| 文件 | 验什么 |
|---|---|
| `fatal_trap_test.cpp` | 起子进程 `--die=<kind>` 故意死一次，父进程检查退出码（3/4）与现场文件内容 |
| `exit_code_test.cpp` | 用环境变量强制失败，验证"失败 → 码 3"、"信号 → 码 4"两条契约 |

这条链路存在的理由很实际：MSVC Debug 运行库在 `assert` / `_STL_VERIFY` / 越界上会走 `_CrtDbgReport`，
默认弹模态框把进程挂住——脚本拿不到退出码，CI 卡死且无法自动判因。设施把这七条路径全部接管，
统一成"写现场 → 立刻退出"。

## 9. 本地跑门禁的姿势（以及两个坑）

```powershell
# 1) 配置一次（Ninja 不在默认 PATH 时先补上）
$env:PATH = 'C:\Users\xiaoy\.workbuddy\binaries\python\versions\3.13.12\Scripts;' + $env:PATH
cmake -S . -B build

# 2) 构建 + 全量门禁（27 项：单元测试 + golden + docs + examples + CLI + 9 项静态审计）
cmake --build build
ctest --test-dir build

# 3) Sanitizer（每次都要先 dot-source，PATH 不跨进程继承）
. .\tools\ci\sanitizer_env.ps1
ctest --preset asan
```

**坑 1：`cmake --preset dev` 配置的是 `build/dev`，不是 `build`。**
preset 的 `binaryDir` 是 `build/${presetName}`，而门禁跑的是 `build`——用 preset 重新配置后，
`ctest --test-dir build` 仍然用旧配置（新增的 `add_test` 不生效）。要更新 `build` 就写 `cmake -S . -B build`。

**坑 2：改 `Tests/CMakeLists.txt` 时，`add_test` 不能放进 `foreach(gate ...)` 循环体。**
它会被注册 N 次，第二次就报 `test NAME ... already exists in this directory`，整个 configure 失败。
新门禁要么进 `foreach` 的 `ITEMS` 列表（前提是脚本名符合 `check_<gate>.py`），要么放在 `endforeach()` 之后。

## 10. 加一条用例的完整流程

1. 在对应域的测试文件里写 `CUPEL_TEST(suite, case)`；`import` 需要的域模块。
2. 若该用例属于**新特性**：在 `feature_map.tsv` 加一行（`feature_id` / 章节 / 描述 / `done` / 文件 / 用例数 1）。
   若属于已有特性：把那一行的用例数 +1。
3. 跑 `python tools/ci/check_feature_map.py .` 确认账本对得上。
4. `ctest` 全绿后提交（pre-commit hook 会重跑静态门禁）。

## 11. 相关文档

- 架构与数据流：[architecture.md](architecture.md)
- 模块与依赖纪律：[modules.md](modules.md)
- 错误码全表：[../reference/errors.md](../reference/errors.md)
- 设计章节：§18（测试）、§18.7（致命断言设施）、§20（文档纪律）、§21（插桩与抑制）

## 2026-11-26：ASan 抓到分区堆的毒化窗口

分区堆（§14 阶段 A）落地后跑 `ctest --test-dir build/asan`（`CUPEL_GC_STRESS=1`）时，
`cupel_unit_lang` 在 `LinearMemory::write` 上报 **use-after-poison**：
worker 线程写自己刚分配的对象时，地址落在**有效区内**却带毒化影子。

根因是 `LinearMemory::reserve` 的顺序：为了把“未暴露的容量”也毒化，先
`poison(raw_, capacity_)` 再 `unpoison(raw_, size_bytes())`。多 worker 并发访存时，
这两步之间存在一个窗口：另一个线程正写有效区，就会撞上毒化。
修法：只毒化 `[size_bytes, capacity)`，有效区在任何时刻都不被毒化
（新增页在 `unpoison` 后才 `memset`）。

**结论**：这类“顺序窗口”缺陷只有 ASan + 并发用例才能暴露；普通构建
（`build/`）全绿不代表没有内存问题。分区堆之后的每次并发改动都必须补跑
`build/asan` 全套（本次修后 27/27、58s 全绿）。

## 2026-11-26 复核：ASan 全套在分区堆 + stdlib 修复之后仍全绿

本日先后落地：分区堆（§14 阶段 A）、join 期间 solo 回收、`map<f64>/map<bool>` 键、
`set<f64>` 元素与迭代、`optional<f64>`、`sizeof` 概念谓词、嵌套函数类型返回值。
每轮主构建 + `ctest` 全绿；ASan 预设在毒化窗口修复后又完整跑过一次：

| 预设 | 结果 | 用时 | 备注 |
|---|---|---:|---|
| `build`（Debug） | 27/27 | ~92s | 含文档/示例/基准冒烟 |
| `build/asan`（`CUPEL_GC_STRESS=1`） | 27/27 | ~60s | 0 条 ASan 报告 |

结论：并发（分区锁/无全局分配锁）与 GC 数据面在当前改动集下没有内存缺陷；
后续任何并发改动仍按上面的规则补跑 ASan。
