# 错误码参考

> 适用版本：v0.1　｜　来源：`modules/cupel.core.types.cppm`（`ErrCode` / `to_code_string` / `describe`）

**契约**：错误码一经发布即冻结。测试用例断言"错误码 + 位置"，改号等于破坏兼容（§18.2）。
新增错误必须占用新号段，不允许复用已废弃的号。

## 1. 编号规则

```
E_<域>_<四位数字>
域 ∈ LEX | SYN | SEMA | LOW | WASM | RT | LINK
```

| 段 | 号段 | 产生阶段 | 谁报出 |
|---|---|---|---|
| `E_LEX_00xx` | 1–99 | 词法分析 | `cupel.syntax:lex` |
| `E_SYN_01xx` | 100–199 | 语法分析 | `cupel.syntax:parser` |
| `E_SEMA_02xx` | 200–299 | 语义分析 | `cupel.sema` |
| `E_LOW_03xx` | 300–349 | 降级 / 编码 | `cupel.lower` |
| `E_WASM_03xx` | 350–399 | 二进制解码 / 校验 | `cupel.wasm:binary`、`cupel.wasm:validate` |
| `E_RT_04xx` | 400–499 | 运行时 | `cupel.interp` |
| `E_LINK_05xx` | 500–549 | 链接（导入解析） | `cupel.interp` 的导入分派 |

诊断的统一格式（`Diagnostic::format`）：

```
E_SEMA_0202: 'f' 需要 1 个实参，实际 2 (2:21)
```

CLI 前缀源码位置后更直观（`cupel run` 的默认输出）：

```
file.cpp2:2:21: E_SEMA_0202 'f' 需要 1 个实参，实际 2
  main: () -> int = { f(1, 2); return 0; }
                      ^
```

## 2. 词法 `E_LEX_00xx`

| 码 | 枚举 | 含义 | 典型触发 |
|---|---|---|---|
| `E_LEX_0001` | `lex_illegal_char` | 源码中出现非法字符 | 全角括号 `（）`、不可见控制字符 |
| `E_LEX_0002` | `lex_number_overflow` | 数值字面量超出类型范围 | 往 `i32` 里写 `99999999999999` |
| `E_LEX_0003` | `lex_unterminated_string` | 字符串未闭合 | 行尾缺 `"` |
| `E_LEX_0004` | `lex_bad_escape` | 未知转义序列 | `"\q"` |
| `E_LEX_0005` | `lex_bad_number` | 数字格式非法 | `0x` 后无数字、`1.2.3` |
| `E_LEX_0006` | `lex_unterminated_comment` | 块注释未闭合 | `/*` 无对应 `*/`（块注释不嵌套）|

## 3. 语法 `E_SYN_01xx`

| 码 | 枚举 | 含义 | 典型触发 |
|---|---|---|---|
| `E_SYN_0100` | `syn_unexpected_token` | 意外的记号 | `x := { ... }`（块不能当右值）|
| `E_SYN_0101` | `syn_expected_token` | 缺少期望的记号 | 语句漏 `;`、缺 `)` |
| `E_SYN_0102` | `syn_nesting_too_deep` | 嵌套超预算 | 默认 `max_depth` 之上继续嵌套 |
| `E_SYN_0103` | `syn_parse_budget` | 解析内存预算耗尽 | 超大输入触发 `memory_budget` |
| `E_SYN_0104` | `syn_invalid_decl` | 声明形态非法 | 顶层写了不是声明的语句 |
| `E_SYN_0105` | `syn_unexpected_eof` | 输入意外结束 | 文件截断在表达式中间 |
| `E_SYN_0106` | `syn_bad_assignment_target` | 赋值左侧不是可赋值目标 | 字面量/调用结果作左值 |
| `E_SYN_0107` | `syn_bad_parameter` | 参数形态非法 | 参数缺少名字 |

## 4. 语义 `E_SEMA_02xx`

| 码 | 枚举 | 含义 | 典型触发 |
|---|---|---|---|
| `E_SEMA_0200` | `sema_unknown_identifier` | 引用了未声明的标识符 | 变量名拼错、调用不存在的函数 |
| `E_SEMA_0201` | `sema_type_mismatch` | 类型不匹配 / 未知类型 | `y: int = 1.0`、`x: foo = 1` |
| `E_SEMA_0202` | `sema_arity_mismatch` | 实参个数不符 | `f(1, 2)` 而 `f` 只有一个形参 |
| `E_SEMA_0203` | `sema_call_non_function` | 调用目标不是函数 | `x := 1; x();` |
| `E_SEMA_0204` | `sema_duplicate_symbol` | 同作用域重复声明 | 同名函数/变量（v0.1 无重载）|
| `E_SEMA_0205` | `sema_inout_const` | inout 实参不是变量 | 保留：v0.2 启用 `inout` 时生效 |
| `E_SEMA_0206` | `sema_unsafe_required` | 该操作必须在 `unsafe` 块内 | 块外 `*p` / `&x` |
| `E_SEMA_0207` | `sema_void_misuse` | `void` 表达式被当值用 | 保留 |
| `E_SEMA_0208` | `sema_missing_return` | 非 `void` 函数缺返回值 | 块尾既不是值也没有 `return` |
| `E_SEMA_0209` | `sema_bad_main` | `main` 签名不合约定 | 带参数、返回非 `int`/`void` |
| `E_SEMA_0210` | `sema_closure_capture_type` | 闭包捕获了不支持的类型 | 捕获用户类型/容器/句柄（v0.1 只支持标量、string、指针、函数值）|
| `E_SEMA_0211` | `sema_closure_capture_write` | 试图写捕获变量 | 捕获是**创建时的值拷贝**（v0.1 语义），不可写 |
| `E_SEMA_0212` | `sema_closure_context` | 带捕获闭包用于不支持的上下文 | 作 sort 比较器 / 宿主 callback / `thread::spawn` 入口 / `cv.wait` 谓词 / 按名字直接调用 |
| `E_SEMA_0213` | `sema_concept_unsatisfied` | 类型实参不满足 concept 约束 | `f: <T: integer>(x: T) -> T` 用 `f64` 调用 `f(2.5)` |

## 5. 降级 `E_LOW_03xx`

| 码 | 枚举 | 含义 | 典型触发 |
|---|---|---|---|
| `E_LOW_0300` | `low_unsupported` | 该构造在 v0.1 子集中尚未实现 | `new`/`delete`、带捕获闭包、部分 stdlib/CLI 形态 |

> `E_LOW_0300` 是**故意的**门：v0.1 选择了"明确的子集"而不是"半成品语义"。
> 每条 `E_LOW_0300` 的 message 都必须给出替代写法或里程碑（§2.4.4 健壮性要求）。

## 6. 二进制 `E_WASM_03xx`

| 码 | 枚举 | 含义 | 典型触发 |
|---|---|---|---|
| `E_WASM_0301` | `wasm_magic_mismatch` | 魔数/版本不符 | 拿 ELF 当 wasm 喂 |
| `E_WASM_0302` | `wasm_bad_section` | section 顺序或长度非法 | 自定义节出现在 code 之后 |
| `E_WASM_0303` | `wasm_bad_opcode` | 未知 opcode | 手改字节、或超前提案指令 |
| `E_WASM_0304` | `wasm_validate_failed` | 类型栈校验失败 | 栈高度/类型与 opcode 要求的签名不符 |
| `E_WASM_0305` | `wasm_truncated` | 字节流截断 | LEB128 只读了一半 |

## 7. 运行时 `E_RT_04xx`

| 码 | 枚举 | 含义 | 典型触发 |
|---|---|---|---|
| `E_RT_0400` | `rt_trap` | 通用 trap | 显式调用内建 `trap` |
| `E_RT_0401` | `rt_div_by_zero` | 整数除以零 | `1 / n` 且 `n == 0` |
| `E_RT_0402` | `rt_oob` | 线性内存越界 | 访问超出 `memory.size` 的地址 |
| `E_RT_0403` | `rt_stack_overflow` | 调用栈深度超限 | 无限递归（默认上限 100000 帧）|
| `E_RT_0404` | `rt_missing_import` | 导入无实现 | 宿主未提供 `cupel.print_str` |
| `E_RT_0405` | `rt_bad_handle` | 句柄 generation 过期 | 使用已回收对象的句柄（v0.3 GC 启用后）|
| `E_RT_0406` | `rt_script_io` | 脚本文件打不开 | 宿主调 `cupel::VM::run_file` 传了不存在的路径 |
| `E_RT_0407` | `rt_thread_already_joined` | 重复 `join` | 对同一个线程调用两次 `t.join()`（§6.9） |
| `E_RT_0408` | `rt_thread_cancelled` | 线程被协作式取消 | 目标线程在取消检查点（每 32 条指令，或 `park` 等待中）看到 `t.cancel()` 置的标志（§6.9） |
| `E_RT_0409` | `rt_static_recursion` | `static` 局部递归初始化 | 同一执行体在自己的初值求值过程中又执行到同一声明（`static x: i64 = f()` 而 `f()` 又进到这一行）；C++ 里是未定义行为/死锁，这里给确定性错误（§22.3.1 第 6 条） |

> `E_RT_0406` 与 `E_RT_0404` 必须分开：前者是"路径不对"（宿主查路径），后者是
> "导入没人接"（宿主补注册项）。混成一个码，宿主第一眼就会去查错的地方。

运行时错误统一以 `cupel: 运行时错误 E_RT_04xx：<说明>` 打到 stderr，退出码 1；
`main` 正常返回时退出码就是返回值。

## 7.1 链接 `E_LINK_05xx`

| 码 | 枚举 | 含义 | 典型触发 |
|---|---|---|---|
| `E_LINK_0500` | `link_missing_host` | 脚本要求宿主提供该导入，但注册表里没有 | 编译期带了注册表（`import cpp.host_demo;` 能过），执行期没 `bind_host` |
| `E_LINK_0501` | `link_missing_module` | 脚本模块不在本次链接的输入集合里 | `cupelc a.cc2 --run` 而 `a.cc2` 里有 `import math;`，却没把 `math.cc2`/`math.wasm` 传进来 |
| `E_LINK_0502` | `link_missing_export` | 模块存在，但没有该导出符号 | `math::add(...)` 而 `math` 模块没导出 `add` |
| `E_LINK_0503` | `link_signature_mismatch` | 导入符号与导出符号的类型签名不一致 | `math.wasm` 的 `add` 是 `(i32,i32)->i32`，调用方按 `(i64,i64)->i64` 导入 |
| `E_LINK_0504` | `link_module_undeclared` | 源码缺 `module <名字>;` 声明 | 多文件链接时被 `import` 的那个 `.cc2` 没写 `module math;` |

**模块身份只来自声明**：`import foo;` 匹配的是对方 `module foo;` 里的名字，**不按文件名推断**。
单文件脚本（没有任何 `import`、不导出）可以不写 `module`；一旦作为**被依赖的模块**参与链接，
或编译时要求导出（`--export-all`），就必须有具名声明。

**脚本模块 vs 宿主模块**：`0501`–`0503` 管的是**脚本模块之间**的链接（另一个 `.cc2` 编出的
wasm 模块，经 import/export 段 + 运行时链接器绑定）；`0500` 管的是**宿主导入**（`cpp.*` / `cupel.*`，
宿主注册表里没有）。两者修法完全不同：前者改命令行输入或导出表，后者改宿主 `register_into`。

**为什么单独一段**：这不是"脚本写错了"，也不是"运行时环境坏了"，而是**宿主没接这一棒**。
把它混进 `E_RT_04xx` 会让人去改脚本，而正确的修法在宿主的 `register_into` 里：
补一行 `m.function<&impl>("名字")`，或者给 VM 补上 `register_module<T>()`。

区分方式看模块名前缀：

| 导入模块 | 缺失时 |
|---|---|
| `cupel` | `E_RT_0404`（运行时自身实现缺失 = 解释器版本不匹配）|
| `cpp.<mod>` | `E_LINK_0500`（宿主的注册表里没有这个符号）|
| 其他 | `E_RT_0404`（模块名前缀不合规，v1 只认这两种）|

## 8. 错误处理策略（为什么没有异常）

| 阶段 | 遇到错误怎么办 |
|---|---|
| 词法/语法 | **恢复后继续**：坏语句跳到同步点，一个文件里的多处错误一次报全 |
| 语义 | 继续分析，把 `kInvalidTypeId` 当"已知坏"向上传播，避免级联噪声 |
| 降级 | 报错后停止产出该函数体，但其余函数照常降级（便于一次看到所有不支持点）|
| 运行时 | trap：停止执行，保留调用栈信息供定位 |

不存在异常机制（`throw`/`catch` 不在语义里），因此也没有"异常穿越 wasm 帧"的问题（§9 风险 7）。

## 9. 相关文档

- 语法参考：[grammar.md](grammar.md)
- 内建函数：[builtins.md](builtins.md)
- 字节码与指令：[bytecode.md](bytecode.md)
