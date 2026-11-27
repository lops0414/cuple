# 泛型四项的实施方案（pack / concept / 特化 / 一等函数）

> 2026-11-24 制定。目标是把 TODO 里剩下的四项泛型工作拆成可验证的小步。
> 顺序按**依赖关系**排：后面的项依赖前面的基础设施。

## 0. 现状盘点

| 能力 | 现状 | 证据 |
|---|---|---|
| 泛型**函数** `<T: type>` | ✅ 单态化克隆（`instantiate_function_call`）| `FEAT-GEN-001` |
| 泛型**类型** `Stack<T>` | ✅ 单态化（`instantiate_generic_type` + `clone_tree`）| `FEAT-GEN-003` |
| deduced 参数（参数省略类型）| ✅ | `FEAT-GEN-001` |
| 返回类型 `-> _` | ◐ **按第一个参数**推导；return 不一致时报错 | `FEAT-GEN-004` |
| 变长**值**参数 `xs...: T` | ✅ 形参变成 `std::vector<T>` | `FEAT-VAR-001` |
| 编译期约束 `requires <expr>` | ✅ 常量布尔表达式（`&&`/`\|\|`/`!`/比较）| `FEAT-REQ-001` |
| 内联 lambda + λ-lifting | ✅ 无捕获 lambda 提升为子函数 | `FEAT-LAMBDA-001` |

缺的四项：**类型参数包**、**concept**、**特化/偏特化 + 全 return 推导**、**一等函数值**。

## 1. 依赖关系

```text
全 return 推导（小，独立）
        │
        ▼
concept 定义 + <T: C> 约束（中，需要类型谓词）
        │
        ▼
类型参数包 Ts...: type + ... 展开（大，需要类型列表替换）
        │
        ▼
特化/偏特化（大，需要「先匹配、再实例化」的规则）

一等函数值（独立于我，但要 funcref table + call_indirect）
```

**理由**：

- **全 return 推导**不改任何共享结构，只动 `analyze_function` 的返回类型确定时机；
- **concept** 要能在约束表达式里写类型谓词（`T is i64`），这需要 sema 已经有「类型的静态属性」概念；
- **类型参数包**要求 `subst`（名字→TypeId）扩展成「名字→TypeId 列表」，影响 `clone_tree`/`subst_type` 全部调用点；
- **特化**要求实例化前先「匹配最特化的候选」，是 pack 之上的匹配算法；
- **一等函数值**与泛型无关，但工作量独立且大（table + 调用约定）。

## 2. 全 return 统一推导 —— **已交付（FEAT-GEN-005，2026-11-24）**

**目标**：`f: (a: i64, b: i64) -> _ = { ... }` 的类型由**全部 return 表达式**决定，而不是第一个参数。

**难点（本轮已定位）**：`analyze_function` 在**分析函数体之前**就要确定返回类型（sret 判断、`slot_types` 布局、`FuncInfo.return_type`），
而推导需要函数体的 return 类型——鸡生蛋。

**方案**：实例化克隆后，先做一遍**轻量 return 扫描**：

1. 建一个最小作用域，声明形参（只需名字与类型，不建槽）；
2. 遍历函数体 AST 的 `return_stmt`，对每个 return 表达式调 `analyze_expr`（用现有分析器，副作用是符号表/诊断）；
3. 收集类型集合 → 全一致则用它；都是数值则取最宽者（i32<i64<f64）；否则报错「请显式标注返回类型」；
4. 再走正式 `analyze_function`（此时返回类型已定，sret/布局都正确）。

**风险**：第 2 步会让 `return` 表达式被分析两次（第二次在正式分析里）。需要确认 `analyze_expr` 的两次调用是幂等的——
若发现副作用（如重复登记 lambda 实例），就把第 2 步限制为「只看 AST 的字面量/名字/调用返回类型」，不做完整分析。

**验收**：`FEAT-GEN-005`（已交付）：`-> _` 的两条 return 路径类型一致时推导成功；数值取最宽者；
无法统一（如 i64 与 string）时在**被调用时**报错；与第一个参数类型无关。

**2026-11-24 实测：一步做不完，卡在「调用点需要返回类型」**。

尝试 A（已回退）：在 `analyze_function` 里、sret 判断之前扫描 return → 发现**永远不会触发**，
因为 `instantiate_function_call` 在克隆时已经把 `ast_.node(clone).b` 预设成「第一个参数类型」
（`ret = effective.front()`），`kInvalidTypeId` 的判据不成立。

尝试 B（未实施，本次定位到的真正障碍）：若让实例化**不预设**返回类型，那么克隆一出场 `b` 就是 invalid，
而**调用点的表达式类型立刻要用它**（`ast_.node(call).type = ret`）——于是实例化必须**立即分析函数体**才能拿到类型，
而函数体分析又可能触发新的泛型实例化（递归）。这就是「鸡生蛋」的准确位置。

**已按路线 1 落地**（2026-11-24）：

1. 前置重构：`current_func_`（指针）→ `current_func_index_` + `cur_func()`（立即分析会让
   `result_.funcs` 重分配、裸指针失效）；
2. `analyzed_` 集合让 `analyze_function` 幂等（立即分析与 `run()` 循环会重复遇到同一 clone）；
3. `instantiate_function_call`：`-> _` 时**不预设**返回类型，克隆后立即分析并**保存/恢复**
   分析器状态（`scopes_`/`current_return_`/`current_type_`/`current_func_index_`/`in_unsafe_`），
   再用推导出的类型回填调用点；
4. `analyze_function` 里在 sret 判断**之前**扫描全部 `return` 表达式（`collect_return_types`
   + `common_numeric`：全同取自身、数值取最宽、无法统一则报错）；扫描期诊断回滚，正式分析重报。

实测：`pick: (a: i64, b: f64, flag: bool) -> _` 推导为 **f64**（不再被第一个参数 i64 绑定），
`pick(3, 4.5, false)` 输出 `3`；`mix`（i64 与 string）在被调用时报 `E_SEMA_0201`。
一个语义细节：**未被调用的函数不做实例化**，所以冲突诊断只在它被调用时出现（与 cppfront 按需实例化一致）。

可行路线（从这里选）：

1. **递归实例化**：`instantiate_function_call` 里克隆后立刻 `analyze_function(clone)`，拿到 `b` 再回填调用点。
   需要防重入（同一声明 + 同一组实参只实例化一次）与深度上限；
2. **两段式**：先做「声明收集」——克隆时只收集 return 类型（不依赖调用点），再在调用点前批量分析；
3. **保留第一个参数作为初值，但允许事后修正**：只对「调用点尚未定型」的场景（如 `auto` 变量初始化）生效，
   覆盖面小但风险最低。

## 2.9 顺序调整（2026-11-24 实测后）

concept 的体需要**类型层表达式**：`T is i64`、`sizeof(T)`、`T is numeric`。但当前语法里：

- `is` **只出现在 `inspect` 的 arm**（`is literal/type/_ => block`），普通表达式里没有 `x is T`；
- 类型不能作为函数实参（`std::is_integral(T)` 不合法），所以 concept 体无法用「内置谓词调用」凑出来。

也就是说 concept 的真实依赖是「**类型层表达式**」这一层基础设施，而不是「sema 已有的类型属性」。

**调整后的执行顺序**：

1. **类型参数包（§4）**——只需把 `subst` 的值从 `TypeId` 改成列表（`subst_type`/`clone_tree`
   共约 10 个调用点），是纯机制改动，**不需要**类型层表达式；
2. **concept（§3）**——引入类型层表达式（`T is X` / `sizeof(T)`）后再接约束求值；
3. 特化（§5）；
4. 一等函数值（§6，与本线独立）。

## 3. concept 定义与 `<T: C>` 约束

> **现状（2026-11-27，FEAT-GENERIC-008）**：本节描述的路径已经落地，且比原计划多走了一步。
> 实际实现与本文早期设想的三处差异，读下文时以这段为准：
>
> 1. **签名式与表达式形态都支持**：`C: concept = (T) -> bool = { return <谓词>; };` 与早期的
>    `C: concept = <表达式>;` 并存（后者是前者的简写，保留兼容）；
> 2. **谓词比原计划丰富**：`T is X`（精确 / is-a / 内置类型类 `integer`·`floating`·`numeric`·
>    `bool`·`string`·`signed`·`unsigned`）、`sizeof(T)` 六种比较、`has_member(T, v)`（含继承字段）、
>    `&&` / `||` / `!`、常量布尔；
> 3. **约束不满足有独立错误码 `E_SEMA_0213`**（原计划复用 `sema_type_mismatch`）；
>    未定义的约束名走 `E_SEMA_0200`。函数**与泛型类型**的约束都在实例化点检查。
>
> 仍然**没有**做的（诚实边界）：概念体只允许单条 `return`（多语句报 `E_SYN_0104`）、
> 概念体里不能调用另一个 concept、`has_member` 只查字段不查方法、没有成员类型级反射。
> 另外 `is` 的运行期判定仍是**单继承 vptr 比较**；且已修掉一个静默错误——值语义类型之间
> 不再把第一个字段当 vptr 读（只有静态类型本身多态才走 vptr 比较）。


### 3.0 最小实现路径（2026-11-24 细化）

| 步 | 内容 | 落点 |
|---|---|---|
| 1 | **语法**：`C: concept = (T: type) -> bool = { return T is i64; }`（简写 `C: concept = T is i64;` 也可）| `parse_declaration` 的声明分支（`concept` 是上下文关键字，按名字识别）|
| 2 | **AST**：`NodeKind::concept_decl`（`a`=名字、child0=类型参数、child1=条件）；条件里的 `T is X` 用新节点 `NodeKind::is_type_test`（`a`=`T` 的 intern、`b`=目标 `TypeId`）| `cupel.syntax.ast.cppm` |
| 3 | **解析 `T is X`**：现有 `is` 只出现在 `inspect` 的 arm 里，需要一个独立的「类型谓词」解析入口（`parse_type_predicate`），只接受 `名字 is 类型` 与 `&&`/`\|\|`/`!` 组合 | `cupel.syntax.parser.cppm` |
| 4 | **sema 注册**：`concepts_[名字] = decl` | `cupel.sema.cppm` |
| 5 | **求值**：`<T: C>` 实例化时 `eval_concept(decl, actual_type)`：`is_type_test` → `actual_type == b`；`&&`/`\|\|`/`!` 递归 | 同上 |
| 6 | **错误**：不满足时报「类型 `int64` 不满足约束 `Small`」 | `ErrCode::sema_type_mismatch` |

**为什么先写字面量 `true`/`false` 也有价值**：它打通「定义 → 注册 → 求值 → 报错」整条链路，
之后把条件从「常量布尔」换成「类型谓词」只是替换求值器的一处 switch。

**语法**（按 cppfront）：

```cpp2
Small: concept = (T: type) -> bool = { return T.size() <= 4; }
f: <T: Small>(x: T) -> T = { return x; }
```

**最小可行子集**：concept 体允许「类型谓词」原子：`T is i64`、`T is std::vector`、`sizeof(T) <= N`。
需要 sema 先有 `is_type_predicate(expr)` 与 `size_of_type(type)`。

**步骤**：

1. parser：`name: concept = (T: type) -> bool = { ... }` → `NodeKind::concept_decl`；
2. sema：注册 concept（名字 → 声明）；`<T: C>` 的 `C` 若是 concept → 实例化时**用实参类型代入**求值；
3. 求值失败 → 报错（带 concept 名与失败原因）。

**验收**：`CONCEPT-001`（计划）。

## 4. 类型参数包 `Ts...: type` 与 `...` 展开

**语法**：

```cpp2
first_of: <Ts...: type>(xs: Ts...) -> _ = { ... }
Pair: <A: type, B: type> type = { ... }
```

**核心改动**：`subst`（`unordered_map<uint32, TypeId>`）→ `unordered_map<uint32, vector<TypeId>>`；
`subst_type` 遇到包名时**要求**上下文是展开位置；`clone_tree` 处理 `type_param` 的 variadic 标记。

**步骤**：

1. parser：`<Ts...: type>` 接受 `...`（已有 `kFlagVariadic`）；
2. sema：`tnames` 区分「普通参数」与「包参数」；实例化时按位置收集剩余类型进包；
3. `subst_type`：包名在非展开位置 → 报错「类型包必须展开」；
4. 展开位置：`Ts...` 在类型实参列表、参数列表、`...` 在调用实参列表。

**验收**：`PACK-001`（类型包）、`PACK-002`（实参展开）（均为计划编号）。

**2026-11-24 实测：展开函数插错了位置**

试写了一版：参数循环里按「形参是类型包 + `tpack[ti]`」把**剩余实参类型**收进
`SubstEntry{is_pack=true}` 并 `break`；`clone_tree` 之后调 `expand_pack_params(clone, subst)`，
把该 param 节点替换成 N 个（空包则摘掉）。

编译失败：`expand_pack_params` 的插入锚点命中了**另一处同名注释**，函数被插进了别的函数体内部，
报 `it`/`subst` 未声明。改动已整体回退，主门禁 27/27。

**2026-11-24 二次实测：位置修对了，编译通过，但 sema 还剩一处**

把 `expand_pack_params` 移到 `clone_tree` **之后**（`SubstMap` 定义之后，否则类型不可见）后：

- **编译通过**（不再有 `error C`）；
- 但 `show(1, 2.5)` 报 `E_SEMA_0201 参数缺少类型`（位置在 `show` 的 `xs: Ts...` 上）。

推断：`analyze_function` 会对**模板声明本身**（`show` 未实例化的那份）也走一遍参数类型检查，
此时 `xs` 的类型仍是包名 `Ts`（`kInvalidTypeId` 或未知类型），于是报「参数缺少类型」。

**2026-11-24 三次实测：sema 已通，卡在 lower 的预扫描**

用 `std::stacktrace` 定位「参数缺少类型」的路径，确认是 `run()` → `analyze_function` 在处理**模板声明本身**
（`show` 未实例化的那份），`xs` 带 `kFlagVariadic`、类型无效。

修法：`analyze_function` 里遇到「`kFlagVariadic` 且类型无效」的形参**跳过类型检查**（展开时会被替换成
N 个具体类型的参数）。

结果：**sema 通过**，进入 lower 后报：

```
E_LOW_0300 内部错误：变长调用需要 1 个临时局部，预扫描没算够
```

即 lower 的 `prescan_locals` 仍把该函数当成「值变长调用」（需要 1 个 vector 临时局部），而实例化后的
克隆其实已经**展开成 N 个普通参数**、不需要临时。下一步要在预扫描里按「形参是否已展开」区分，
而不是只看 `kFlagVariadic`。

**进展小结**：pack 展开这条链已经走到 sema 全通、lower 只差预扫描一处。改动已回退，主门禁 27/27。

## 5. 特化 / 偏特化 —— 下一步（前置已齐）

**2026-11-24 状态**：pack 展开已打通（FEAT-PACK-001/002），concept 求值（含 `T is X`）也已可用，
特化的两个前置都具备了。

**语法缺口**：`requires` 目前只接在**函数声明**的返回类型之后（`parser.cppm:1075` 附近），
**类型声明**（`parse_type_decl`）还不接受它。要做的第一步是把它也接上：

```cpp2
Box: <T: type> type = { v: T; };                    // 主模板
Box: <T: type> type requires T is i32 = { w: T; };  // 特化
```

**后续步骤**：

1. ✅ `parse_type_decl` 接受 `requires <条件>`（FEAT-SPEC-001）；
2. ✅ `generic_types_` 改为 `vector<NodeId>`，同名多声明按声明顺序收集；
3. ◐ `instantiate_generic_type` 已按「优先满足条件的特化、否则主模板」挑选，但**实测没选中特化**：
   `Box<i32>()` 与 `Box<f64>()` 都走了主模板（两者的 `kind()` 都返回 1）。
   下一步要在挑选处打印 `cond`、`args.front()`、`eval_concept` 的返回值，确认是条件没取到还是求值返回 false；
4. ✅ 没有匹配时报「类型 'X' 没有匹配的声明（特化条件都不满足）」。

**✅ 已打通（2026-11-24，FEAT-SPEC-002）**

失效的根因是**语法解析**：`requires T is i32` 用 `parse_expression` 只能解析到 `T`（表达式里的 `is` 不被识别），
所以条件节点是 `name` 而不是 `is_type_test`（打印对比 `condkind=35` vs `is_type_test=51` 时一目了然）。

修法：类型声明的 `requires` 条件也走**类型谓词**解析（与 concept 体同形）。实测：

```
Box<i32>().kind()  → 2（命中 requires T is i32 的特化）
Box<f64>().kind()  → 1（回落到主模板）
```

**至此五项语言工作全部交付**：全 return 推导（GEN-005）、一等函数值（FNVAL-000~003）、
concept（CONCEPT-000~004）、类型参数包与展开（PACK-001/002）、特化（SPEC-001/002）。

**语法**（cppfront 用 `requires` 约束表达特化，没有 `template<>`）：

```cpp2
Stack: <T: type> type = { ... };          // 主模板
Stack: <T: type> type requires T is i64 = { ... };  // 特化
```

**步骤**：

1. 类型注册时，同名的多个声明按 `requires` 条件分组；
2. 实例化时**先匹配最特化**（按「约束强度」排序——先精确、再约束、最后主模板）；
3. 都不匹配 → 报错。

**验收**：`SPEC-001`（计划）。

## 6. 一等函数值 / 闭包

**语义**：`f: (i64) -> i64` 是类型；函数名/无捕获 lambda 可赋给它；`f(x)` 通过 `call_indirect` 调用。

**步骤**：

1. `Prim::function_` + `parse_type` 接受 `(T) -> R`；
2. `Func` 池 + funcref table：所有「可取值为函数值」的函数登记一个槽；
3. 函数值表达式 = `i32.const <table 槽>`；
4. 调用 = `local.get f; <args>; call_indirect(type_idx)`（校验：签名匹配）；
5. 捕获闭包 → 环境指针（**已交付，2026-11-27，FEAT-CLOSURE-001**）：函数值仍是单 i32，闭包 = `0x8000_0000 | 环境记录地址`（bit31 标签）；记录 `+0 代码入口 / +8.. 捕获值`，分配走 `closure_env_new` 并计入 `runtime_bytes`；调用点用 `select` 拆标签、环境写进一个非 shared 全局、被调方序言立刻读进本帧局部——**`call_indirect` 永远拿到真正的表槽**，解释器零特判。捕获是创建时的**值拷贝**（写捕获报 `E_SEMA_0211`），环境记录 v0.1 **不回收**（与 expected 箱子同策略）。

**验收**：`FNVAL-001`（函数名作值 + 调用）、`FNVAL-002`（无捕获 lambda 作值）（均为计划编号）。

## 6.5 实施状态（2026-11-24，精确到断点）

| 项 | 已交付 | 剩余 | 下一步断点 |
|---|---|---|---|
| 全 return 推导 | ✅ **FEAT-GEN-005**（真语义）| — | — |
| 类型参数包 | 语法 + 守卫（**FEAT-PACK-001**）；`SubstEntry` 机制（`pack`/`is_pack`）| 展开 | ①`parse_param_list` 接受类型后的 `...`（`xs: Ts...`）；②`clone_tree` 后按 `pack` 把 param 节点展开成 N 个；③调用点 arity 放宽 |
| concept | 使用侧语法 + 守卫（**FEAT-CONCEPT-000**）| 定义语法 + 求值 | ①新增 `NodeKind::concept_decl` 与解析分支（`concept` 在声明位置目前被当类型名报错）；②类型谓词 `T is X` 的 AST 与求值 |
| 函数类型 | 语法 + 守卫（**FEAT-FNVAL-000**）；`call_indirect(type, table)` 已支持 | 值表示 + 调用 | ①`ElemSegment` 加 `table_index`（见下方实测）；②lower 建 funcref table + `func_slot_`；③sema 允许函数名转 function_ 类型；④`f(x)` 走 `call_indirect(sig, 1)` |
| 特化 / 偏特化 | 未开始 | 全部 | 依赖 pack 的展开机制 |

**轮次估算**（按每轮约 60 分钟的节奏）：pack 展开 2–3 轮；concept 2–3 轮；函数值 2–3 轮；特化 2 轮。

**2026-11-24 实测：函数值卡在 elem 段的 table index**

尝试：在 `build_vtables()` 之后建第二张 funcref table（每个用户函数一槽，`func_slot_` 记录槽号）。
编译通过、`examples/01_hello.cc2` 正常，但 `container.is_operator_dynamic_downcast` **运行时失败**。

原因：`ElemSegment` 只有 `{offset, funcs}`，**没有 table index**——新表的 elem 段被写进了 table 0，
**覆盖了 vtable 的槽**，于是虚派发跳到错误的函数。改动已整体回退（不留破坏）。

**修复路径（第 1–3 步已交付，2026-11-24）**：

1. ✅ `ElemSegment` 增加 `table_index`（默认 0）；
2. ✅ 编码器：`table_index == 0` 写 flags=0（MVP 形态，vtable 走这条），否则写 flags=2 + `tableidx` + `elemkind`；
   解码器两种形态都接受（其它 flags 明确报错）；
3. ✅ 解释器加载：表 0（vtable）与表 1（funcref）**分开装载**，elem 段按 `table_index` 落到各自数组；
   装载期越界诊断会带表号/偏移/大小（`funcref_funcs_` 成员）；
4. ✅ **已启用**（2026-11-24）：lower 建 funcref 表（槽 0 留空、elem 从偏移 1 开始）；
   表 0 **恒建**（即使没有虚函数也建一张空表），保证「表 1 = funcref」的编号稳定——
   否则没有 `@interface` 的模块里 funcref 会落到表 0，装载时被当成 vtable；
5. ✅ 解释器按 `table_index` 分离装载（`table_funcs_` / `funcref_funcs_`）；
6. ✅ golden 快照与 `opt_golden_snapshot`（262 → 284 字节、hash 更新）。

**已交付**：嵌套函数类型返回值（`() -> ((i64) -> i64)`，2026-11-26，FEAT-FNVAL-004）。
**`sizeof(T)` 尺寸谓词（2026-11-26，FEAT-CONCEPT-005/006）**：concept 条件支持
`sizeof(T) == 4` / `sizeof(i32) == 8` 这类尺寸比较（`T` 取被检查实参类型的尺寸，
具体标量取宽度），可与 `T is X`、`&&`/`||` 组合。

**剩余**：捕获闭包（环境指针，见 §6）。

**✅ `FEAT-FNVAL-003`（2026-11-24）**：函数值可存进变量——`f := dbl;` 时没有期望类型，
sema 的 name 分支改为**按函数声明自身构造函数类型**（参数类型 + 返回类型），于是 `f` 有 `function_` 类型、
`f(21)` 走既有的间接调用路径。`apply(dbl,21)=42`、`f := dbl; f(21)=42` 都通过。

**2026-11-24 实测：间接调用的 sema 分支未命中**

按「call 分支入口处先探测 callee 是不是 function_ 类型局部变量」插入判断后，`apply(dbl, 21)` 里
`return f(x)` 仍报 `E_SEMA_0203 调用目标不是函数`——说明探测条件没成立（`ft.prim` 或 symbol kind 与预期不符），
分支被跳过、落到原有的「按名字找函数」路径。改动已回退。

**2026-11-24 二次实测（带打印）：条件本身成立，分支却未生效**

在 call 分支入口打印得到：

```
[dbg] callee=f kind=18 symkind=1 type=2 prim=35
[dbg] Prim::function_=35 args=1
```

- `symkind=1` 正是 `SymKind::local`（枚举顺序：none=0, local=1, func=2, builtin=3, global=4, …）；
- `prim=35` 正是 `Prim::function_`；
- `args=1` 说明类型实参池里有 1 个 entry（参数 + 返回共 2 个类型被压在一起，符合设计）。

**但把同样的条件写成 `if (...) { ... return n.type; }` 后，仍然报 `E_SEMA_0203`。**

结论：探测条件没问题，**问题在控制流**——这段代码要么被放在某个更早的 `return`/分支之后，
要么 `E_SEMA_0203` 来自 call 分支之外的路径（例如 `analyze_call` 的另一个入口）。

**2026-11-24 三次实测：分支**确实进入**，但同一个 call 被分析了两次**

```
[dbg] probe f sk=1 pr=35 fn=35
[dbg] ENTERED indirect call     ← 分支进了、return 了
[dbg] probe apply sk=2 pr=0
[dbg] probe std::println sk=3 pr=0
E_SEMA_0203 调用目标不是函数    ← 仍报错（位置 3:52 = f(x) 的 f）
```

`probe f` 只打印一次、`ENTERED` 只打印一次，说明第一次分析走的是新分支并正确返回；
但随后仍有一条诊断，来自 **3070-3072 的兜底路径**（`functions_` 里没有 `f` 而 `lookup` 命中局部变量 →
「'f' 不是函数」）。也就是说**同一个 `f(x)` 节点被分析了第二次**，且第二次没有走新分支。

**2026-11-24 四次实测：call 只分析一次；带打印时分支出效果，去掉打印又不进**

给 `case NodeKind::call:` 入口加节点编号打印后：

```
[dbg] call e=16 callee=f        ← 只有这一次
[dbg] call e=21 callee=apply
[dbg] call e=26 callee=std::println
```

所以「同一 call 被分析两次」的假设**不成立**——`f(x)` 只被分析一次。

但两种形态的结果互相矛盾：

| 形态 | 结果 |
|---|---|
| 分支里带 `[dbg] ENTERED` 打印 | 打印出现（进了分支），但 `E_SEMA_0203` **仍然报出** |
| 去掉打印的同一分支 | 不打印、直接走 3070 兜底报错 |

**这说明真正的问题既不是「条件不成立」也不是「分析两次」，而是「分支进入后仍有诊断产生」**——
最可能是 `analyze_expr(cs[0], …)` 这一步在分析 callee 时**重入了同一个 call 节点**（例如 `cs[0]` 与
`e` 的关系在某些 AST 形态下不是「callee ↔ call」而是别的），于是在内层走到了 3070。

**2026-11-24 五次实测：找到了——报错来自 lower，不是 sema**

在前几轮的打印里，`ENTERED` 出现过、`FALLBACK` 却从没出现。用 `grep 调用目标不是函数` 全模块搜索：

```
modules/cupel.lower.cppm:6584: error(ErrCode::sema_call_non_function, callee, "调用目标不是函数");
```

**这条文案只存在于 lower**（sema 的对应报错文案是 `'f' 不是函数`）。也就是说：

- sema 的间接调用分支**一直是好的**（`ENTERED` 出现、正确返回了函数类型的返回类型）；
- 报错来自 **`lower_call`** 的兜底：callee 的 symbol 不是 `SymKind::func` → 「调用目标不是函数」。

**前四轮一直在 sema 里找，方向错了。**教训：错误码的**文案**要全仓库 grep，不能只看手边那个模块——
`ErrCode` 是共享的，lower 复用 `sema_call_non_function` 完全合法。

**本轮 lower 侧的实测进展**：补了 `funcref_sig_index(TypeId)` 与 `lower_call` 的间接调用分支
（栈序 `[实参..., funcref]` + `call_indirect(sig, funcref_table_)`）后，sema/lower 都通过，
进展到**运行时**：`E_RT_0400 call_indirect 表槽 1 越界（表大小 0）`——说明 funcref 表没被登记
（`build_funcref_table` 里 `func_index_` 当时还没填满，`slots.empty()` 提前返回）。

同时该改动让 `gc.managed_is_reference_semantics` 与 `cupel_unit_host` 回归失败，**已整体回退**。

**2026-11-24 六次实测：找到了运行时根因——`call_indirect` 的执行层不区分 table index**

重新加上 sema/lower 两侧改动后，打印显示表**建对了**：

```
[dbg] funcref: funcs=3 slots=3 func_index=3
```

（`sema_.funcs` 3 个、`slots` 3 个、`func_index_` 3 个 —— `build_funcref_table` 完全正常，
不存在「时机太早」的问题。）编码端 `encode_tables()` 也正确遍历所有表。

但运行时仍报 `E_RT_0400 call_indirect 表槽 1 越界（表大小 0）`。追到 `interp` 的 `call_indirect`
执行分支：它拿 `slot` 去查 **`table_funcs_`（表 0 = vtable）**，**完全不看指令里的 table index**。

也就是说：lower 发的是 `call_indirect(sig, table=1)`，而解释器只认表 0——两者对不上。

**✅ 已打通（2026-11-24，FEAT-FNVAL-002）**

1. `interp` 的 `call_indirect` 按 `ins.b`（table index）选表：表 0 = `table_funcs_`（vtable），
   表 1 = `funcref_funcs_`；越界诊断也带上表号与表大小；
2. sema 的间接调用探测**必须先判断是不是局部变量**（`lookup(name)` 命中）——否则 `Guard("x")`
   这类**类型名构造调用**会被 `analyze_expr` 当成「未声明的标识符」，造成
   `exc.dtors_run_in_lifo_order_during_unwind` 与 `cupel_unit_host` 回归；
3. 端到端：`apply(dbl, 21)` → **42**、`apply(add3, 39)` → **42**（两个不同函数、两次间接调用）。

主/ASan **27/27**，`cupel_unit_lang` **386** 用例，`feature_map` 491 条 / 737 用例。

## 6.6 函数值：一条「查错方向」的记录（教训）

这一段 bug 一共花了 6 轮，前 4 轮都错在**在同一模块里找**。事后看，四次都能用一句话避免：

| 轮次 | 错误假设 | 真相 |
|---|---|---|
| 1 | 实例化预设了返回类型 → 改 `analyze_function` | 与返回类型无关 |
| 2 | 语义分析的分支条件不成立 | 条件一直成立 |
| 3 | 同一个 call 被分析两次 | 只分析一次 |
| 4 | 分支进入后又产生诊断 | 诊断来自 **lower**，不是 sema |
| 5 | lower 的间接调用分支写对了 | 写对了，但**执行层**（interp）不区分 table index |
| 6 | — | 修 interp + 收窄 sema 探测（只认局部变量），一次通过 |

两条可迁移的教训：

1. **`ErrCode` 是共享枚举**——看到错误码先 `grep` 文案全仓库，别假设它只出自手边那个模块；
2. **用 `std::stacktrace::current()` 打印调用栈**（用户提醒），比逐个分支加打印快一个数量级。

**调试方法上的教训**（用户提醒）：一直靠手工打印猜路径效率太低，**应该直接用
`std::stacktrace::current()` 打印调用栈**——一处打印就能看清是谁在报错、走了哪条路径。
本轮已把这条写进工具箱，后续定位优先用它。

主/ASan 27/27 保持绿（vtable 仍走 flags=0，行为不变）。

## 7. 执行顺序建议

| 轮次 | 内容 | 可验证产出 |
|---|---|---|
| 1 | 全 return 推导（§2）| `GEN-005`（计划） |
| 2–3 | concept（§3）| `CONCEPT-001`（计划） |
| 4–6 | 类型参数包（§4）| `PACK-001/002` |
| 7–8 | 特化（§5）| `SPEC-001`（计划） |
| 9–11 | 一等函数值（§6）| `FNVAL-001/002` |

每轮都要求：主/ASan 门禁绿、`feature_map` 登记、文档同步。
