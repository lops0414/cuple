# 字节码参考（构造 → 指令序列）

> 适用版本：v0.4　｜　规范基线：WebAssembly Core 2.0 + 异常处理提案（EH）
>
> 本文不是 opcode 全表——全表在 `modules/cupel.wasm.types.cppm` 的 `Op` 枚举里（取值即规范 opcode）。
> 这里回答的是另一半问题：**一段 cupel 代码会被编成什么样的指令序列**，以及读 wat 时那些注解是什么。

## 1. 模块的固定骨架

每个 cupel 模块都按下面的顺序产出 section（顺序由规范强制，`validate` 会拒掉乱序）：

| # | section | 本实现里总是/可能有什么 |
|---|---|---|
| 1 | `type` | 所有用到的函数签名（去重后）|
| 2 | `import` | `cupel.*` 的运行时导入（按 `abi::Rt` 顺序前 N 项）+ `cpp.<mod>` 宿主导入 |
| 3 | `function` | 每个脚本函数一条 |
| 5 | `memory` | 恒有一条：`(memory <初始页> <初始页 + 16>)` |
| 13 | `tag` | 每个不同的异常载荷类型一条（只有用到异常时）|
| 6 | `global` | 帧指针（只有确实需要帧内对象时）+ 脚本的模块级全局 |
| 7 | `export` | `_start` 与 `main` 都指向脚本的 `main` |
| 10 | `code` | 函数体 |
| 11 | `data` | 从 `1024` 起：vtable 表 + 字符串池 |
| 0 | `custom` | 可选 `cupel.gcmap`（GC 位图；其他工具必须忽略）|

`table` / `elem` 段**永远不出现**（没有间接调用，见 [指南 15](../guide/15-bytecode-and-wasm.md) §4.6）。

## 2. 栈、帧与局部变量

- 操作数栈：规范的值栈，`validate` 逐条核对类型栈（不等高立即 `E_WASM_0304`）。
- 局部变量：**形参在前，临时槽在后**；临时槽由 `collect_scratch` 在降级前算好，顺序固定。
- 帧内对象（成员字段、临时聚合）不在值栈上，而在线性内存的帧区：
  全局 0 号是**帧指针**（`i32`、可变），函数序言保存/递减、尾声恢复。
- **sret 约定**：按值返回用户类型（聚合）时，调用者提供目的地址，作为**隐藏的第一形参**传进去，
  函数的 wasm 返回值是 `void`。所以"返回一个大对象"在字节码里是 `i32.const <addr>; call $f`，
  而不是"压一个值再传回来"。

## 3. 控制流映射

### 3.1 `if`（表达式）

```cpp2
x: i32 = 3;
if x > 1 { x = 1; }
```

```text
i32.const 3
local_set $0
local_get $0
i32.const 1
i32.gt_s
if (result ())
  i32.const 1
  local_tee $0
  drop
end
```

`if` 是表达式，但它在这里的"结果类型"是 `()`——分支不产生值时就退化成普通条件块。
赋值 `x = 1` 编译成 `const; local_tee; drop`：`local_tee` 保留值是为了让"赋值也是表达式"成立，
不需要值的地方立刻 `drop`。

### 3.2 `while`（block + loop）

```cpp2
i: i32 = 0;
while i < 3 { i += 1; }
```

```text
i32.const 0
local_set $0
block (result ())
  loop (result ())
    local_get $0
    i32.const 3
    i32.lt_s
    i32.eqz                 ; 条件取反
    br_if @17(pop 1)        ; 真 → 跳出 block（@ 后面是相对深度）
    local_get $0
    i32.const 1
    i32.add
    local_tee $0
    drop
    br @4(pop 0)            ; 回到 loop 头
  end
end
```

固定套路：**`block` = 出口，`loop` = 回边**。`break` 编成跳到 `block`，`continue` 编成跳到 `loop`。
条件用 `eqz` 取反 + `br_if` 出循环，因此循环体里不需要再判一次条件。

### 3.3 `for 0 ..< n`（比 while 多一层）

为了 `continue` 仍然执行 `i += 1`，`for` 的body被套在一个**内层 block**（cont 块）里：

```
block(exit) { loop { 条件? br_if exit; 绑定变量; block(cont) { 体 } ; i += 1; br loop } }
```

`continue` 跳到 `cont` 块出口，于是自然落到 `i += 1`（这就是"`continue` 死循环"那个 bug 的修法，
见 `Tests/Unit/lang/loop_test.cpp` 的 `FEAT-LOOP-001`）。

### 3.4 `inspect`（模式匹配）

```
inspect (e) { is 1 => A  is 2 => B  is _ => C }
```

编成「求值一次 + 命中标志 + 顺序 if 链」：

```
<e>; local.set $tmp; i32.const 0; local.set $matched
# 每个字面量分支：
local.get $matched; i32.eqz; local.get $tmp; i32.const 1; i32.eq; i32.and
if; i32.const 1; local.set $matched; <A>; end
…（字符串模式把 `i32.eq` 换成 `call $str_eq`；i64/f64 用对应比较）…
# 兜底分支（`is _` 或静态匹配的 `is T`）：
local.get $matched; i32.eqz; if; <C>; end
```

要点：被检表达式**只求值一次**（进 `$tmp`）；`is T`（静态为真）等价于兜底分支，静态为假的分支整支不发射；
运行时类型模式（`unique_ptr<@interface>`）用 vptr 与目标方法表地址比较。

### 3.5 短路 `&&` / `||`

`a && b` 编成 `a; if(result i32) { b } else { i32.const 0 }`，`||` 同理取反。
没有"两次求值"的中间形态——求值次数必须与源码一致。

## 4. 数据布局

| 东西 | 布局 | 从哪来 |
|---|---|---|
| 字符串 | `[len u32][UTF-8 bytes][0x00]`，头部偏移当句柄 | 数据段（常量）或 `str_concat`（运行期）|
| `std::vector<T>` | 帧内 12 字节：`{ptr:i32@0, len:i32@4, cap:i32@8}` | 句柄指向的三字头 |
| 对象 | 成员按声明顺序，`vptr` 在 offset 0（有虚函数时）| 帧区内 |
| 通道槽 | 定宽 8 字节（窄类型扩到 i64）| 宿主侧环形缓冲 |
| 托管对象头 | `size@0, mark@4, finalizer@8, reserved@12`，句柄 = 载荷地址 | `gc_alloc` |

访存指令**必须带静态偏移**（`i32.load offset=4`），反汇编会把偏移打出来——
"字段错位"类 bug（对象头抢了 offset 0 是典型）全靠它定位。

## 4.1 生命周期：构造、析构与显式释放

| 源码 | 指令序列 | 语义 |
|---|---|---|
| 局部对象的构造 | `local.get $frame; i32.const <size>; i32.sub; global.set $sp`，再零初始化 + 成员默认值 + 构造体 | 帧区向下生长 |
| 作用域出口 | 按**逆序**对每个活跃对象 `local.get $obj; i32.const $dtor; call` | 逆序析构 |
| `new T(args)` | `i32.const <size>; call $alloc; …构造…`（等价 `std::make_unique<T>`）| 返回 `unique_ptr<T>` 的指针格 |
| `delete p;` | `local.get $cell; i32.load; if; <dtor>` 调用 `; end; local.get $cell; i32.const 0; i32.store` | 提前析构 + 置空（幂等）|
| `unique_ptr<T>` 作用域出口 | 同上（`emit_delete_cell`）| 与 `delete` 同一段代码 |

注意：`delete` 的守卫是 **`if (cell != 0)`**，所以重复 `delete` 是安全的（第二次是空操作）；
对象本身在宿主堆上，`i32.store 0` 只清句柄，不归还内存（没有 `free` 通路，与「没有裸指针」一致）。
## 5. 异常映射

| 源码 | 指令 |
|---|---|
| `throw(x)` | `throw $e<k>`（`k` 对应一条 `tag`）|
| `try { … } catch(e: T) { … }` | `try_table (catch $e<k> @L) … end`，跳到 catch 块的标签 |
| `catch(_)` / `catch_all` | `try_table (catch_all @L)` |
| `rethrow()` | `throw_ref` |
| 未捕获 | 执行器报 `E_RT_0400`，退出码 1 |

载荷规则：标量直接进 tag 参数；用户类型先装箱到宿主堆，tag 里只带那个 `i32` 句柄。

### 5.1 展开时的析构补偿

正常路径靠"作用域出口"发析构；异常路径没有出口——`catch` 把控制流直接 `br` 到 handler
的块标签，中间的作用域字节码一条都不执行。所以**每条 handler 的第一条指令**是一段补偿：

```
block $done                                   ; 跳出整个 try 的落点
  block (result <payload>)                    ; 每个 typed catch 一个落点（从外到内）
    try_table (catch $e0 @…) … (catch_all @0)
      <try 体>
      <try 体各层作用域的正常退出析构>
      br $done
    end
  end
  <补偿：归属本 try 体的对象槽逆序销毁>        ; ← 只有异常路径走得到这里
  local_set $payload
  <handler 体>
  <handler 作用域的析构（含 catch 绑定变量）>
  br $done
end
```

两条不变量：

1. **补偿只碰 `try` 体自己的槽**。对象槽由 `collect_frame_slots` 在降级前一次性分好，
   降级过程中不再增长，所以"槽号区间"不能用；归属关系由 AST 子树决定
   （`collect_obj_slots_in`），推入顺序即构造顺序，逆序遍历即 LIFO。
2. **补偿靠"存活标志"去重**。每个槽有一个 `i32` 存活位，`emit_destroy_slot` 的第一条
   指令就是读它做 `if`，销毁前先清零。因此正常路径已经销毁过的对象，在补偿里是空操作，
   不会二次析构；也不会因为"重复发一遍补偿"而漏掉或重复。

跨函数展开是另一套：函数如果"有对象槽 **且** 可能抛"，整个函数体被
`try_table (catch_all_ref)` 包住，异常出口处 `emit_destroy_all_slots()` + `throw_ref`。
两层机制分工不同——函数级兜住"逃出本函数"，handler 级兜住"被本函数捕获"。

**已知限制**：`try` 体内 `return` 走的仍是正常路径（`emit_destroy_scopes_from(0)`），
不会额外触发补偿；但此刻存活标志都还为 1，不会被二次销毁。

## 6. 导入表

39 个 `cupel.*` 导入（`abi::Rt`，顺序即 funcidx），分族见
[指南 15](../guide/15-bytecode-and-wasm.md) §4.3；逐条签名见 [builtins.md](builtins.md) §2。
两条不变量：

1. **funcidx 空间不可变**：所有导入必须在声明任何内部函数**之前**登记（`prescan_imports`）。
   漏登记的表现不是"少一个导入"，而是"某条调用静默落到别的函数上"——所以 `rt_index_` 的初值是
   `kNoImport`（`0xFFFFFFFF`）而不是 `0`。
2. **导入只有标量车道**：`bool`/`int` → `i32`、`long long` → `i64`、`double` → `f64`；
   聚合一律传地址（`i32`）。

## 7. 反汇编注解（`cupel-wat` 的私有格式）

标准 wat 里没有这些写法，它们是本实现为了让 dump 可读而加的：

| 注解 | 含义 |
|---|---|
| `br @17(pop 1)` | 目标相对深度 `17`；跳转时展开的栈值是 `1` 个（`pop` 计数）|
| `(result value)` / `(result ())` | 该 block/loop/if 的结果元数（有值 / 无值）|
| `throw $e0` | 抛到第 0 条 tag |
| `(data (i32.const 1024) "33 bytes")` | 数据段只打字节数（内容混有 vtable 指针，转义文本更难核对）|
| `local_set $3` | 局部槽序号（形参在前，临时槽在后）|

## 8. 自检链

| 环节 | 谁做 | 失败码 |
|---|---|---|
| 结构合法性（section 顺序/长度、LEB128 完整性）| `wasm::decode` | `E_WASM_0302` / `E_WASM_0305` |
| 类型栈校验（每条指令的出入栈）| `wasm::validate` | `E_WASM_0304` |
| 逐字节快照（token/AST/wat）| `cupel-golden` | 快照不一致即失败 |
| 反汇编器自检 | `cupel-wat --check` | 解码/校验失败 |

`E_WASM_0304` 意味着**编译器 bug**，不是脚本写错；带上 `CUPEL_DUMP_ON_ERROR=1` 的产物报 issue。

## 9. 刻意未使用的 wasm 特性

| 特性 | 为什么不用 |
|---|---|
| `table` / `elem` / `call_indirect` | 没有一等函数值（λ-lifting 后全是直接 `call`）|
| SIMD（`v128`） | 脚本层没有向量类型；加了也没有可达路径 |
| threads 指令 / 原子内存 | **wait/notify 已支持**（`memory.atomic.wait32/wait64/notify`，`0xFE` 前缀）；原子 load/store/RMW 与其它并发原语仍由宿主导入实现（`thread_begin` / `mutex_*` / `chan_*`）|
| `memory64` | 指针就是 `i32`，保持 wasm32 |
| wasm GC | `@managed` 的回收在宿主对象表里做，不依赖引擎的 GC 提案 |
| 多内存 / 多表 | 单内存模型足够；数据/帧区/堆用偏移区分 |

## 10. 指令覆盖表

`modules/cupel.wasm.types.cppm` 的 `Op` 枚举共 **190** 个操作码（Core 2.0 + EH + threads 提案）；
解释器 `cupel.interp.cppm` 的分派覆盖 **263** 个 `case`（一个 case 可能处理多个操作码，
如 `memory_atomic_wait32/64` 合并、算术指令成组处理）——**全部 190 个操作码都可执行**。

lower 实际发射的常用指令与文档映射：

| 组 | 指令 | 对应文档 |
|---|---|---|
| 控制流 | `block/loop/if/else/end/br/br_if/br_table/return` | §3 控制流映射 |
| 异常 | `try_table/throw/throw_ref/catch*/delegate` | §5 异常映射 |
| 调用 | `call/call_indirect`（vtable 方法表，§4 数据布局）| §4 |
| 访存 | `i32/i64/f32/f64 load/store`（含 8/16/32 位子宽）| §4 数据布局 |
| 栈 | `local_get/set/tee/global_get/set/drop/select` | §2 栈与帧 |
| 数值 | i32/i64/f32/f64 全套比较、算术、转换、位扩展 | [guide/15](../guide/15-bytecode-and-wasm.md) |
| 原子 | `memory_atomic_notify/wait32/wait64`（futex，§6.4）| [guide/09](../guide/09-concurrency.md) |

未发射但解释器支持的指令（编译器不产生、但语义完整）：`br_table` 的 deep 形态、部分冗余转换。

**实测覆盖（2026-11-24）**：把全部 `examples/*.cc2` 编到 wat，实际出现的助记符共 **58 种**
（上表七组的核心指令 + `unreachable`/`select`/`throw_ref`/`try_table` 等）。也就是说：
190 个操作码里，编译器**日常发射的约 30%**；其余覆盖来自：

- 解释器支持但示例不触发的指令（`br_table`、`f32.*`、`memory.atomic.wait32/64`、`f64.load8/16` 等子宽）；
- 金样语料 `Tests/golden/` 与 `tools/cupel-wat` 的反汇编对不上时兜底。

**这意味着**：「全部 190 个操作码可执行」是**解释器的**能力口径；**编译器发射的**口径要窄得多。
没有专门的测试去触发解释器独有的分支，是登记在 `docs/internals/testing.md` 的已知缺口。

**例外：`br_table` 连解码都不支持**。`wasm.binary.cppm:958` 读完标签表直接
`r.fail(ErrCode::wasm_bad_opcode)`（「v0.1 不降低 br_table」），所以解释器里那个
`case wasm::Op::br_table` 是**不可达代码**。它属于「wasm-spec core 一致性」缺口（TODO 第 56 项），
不是测试缺口——补它要给 `Instr` 加标签表旁路池并打通解码/编码/校验/解释器四处。

## 11. 相关文档

- 指令的全量 opcode 表：`modules/cupel.wasm.types.cppm`（`enum class Op`）+ 规范附录
- 读 wat 的入门：[指南 15 · 字节码与 wasm](../guide/15-bytecode-and-wasm.md)
- 导入签名：[builtins.md](builtins.md) §2
- 错误码：[errors.md](errors.md) §6（`E_WASM_03xx`）
