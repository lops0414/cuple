# cupel 语法参考（EBNF）

> 适用版本：v0.4　｜　描述范围：**已实现的产生式**（未交付的单个标出来，不混在正文里）
>
> 这份文法是"从实现里抄出来的"，不是"设计稿希望的样子"：每条产生式都在
> `modules/cupel.syntax.parser.cppm` 里有对应分支，配套的可运行示例见 §9。
> 约定：`{ x }` 表示 0 次或多次，`[ x ]` 表示可选，`( a | b )` 表示择一，`'lit'` 是字面记号。

## 1. 记号（词法层）

| 类别 | 形式 | 备注 |
|---|---|---|
| 标识符 | `[A-Za-z_][A-Za-z0-9_]*` | 关键字见 §2 |
| 整数字面量 | 十进制，可带后缀 `i8`/`i16`/`i32`/`i64`/`u8`…`u64` | 默认 `i32`；超范围报 `E_LEX_0002` |
| 浮点字面量 | `1.5`、`1e-9`、`1.0f` | 默认 `f64` |
| 字符/字符串 | `'a'`、`"text"` | 字符串是 UTF-8 |
| 字符串插值 | `"前缀 (expr)$ 后缀"` | `(expr)$` 里的表达式单独解析；可带格式说明 `(x:.2f)$` |
| 注释 | `//…`、`/* … */` | 块注释不嵌套，未闭合报 `E_LEX_0006` |
| 运算符 | `+ - * / % == != < <= > >= <=> && \|\| ! ~ & \| ^ << >>` | `<=>` 是三路比较 |
| 赋值 | `= += -= *= /= %=` | 右结合 |
| 其它 | `:= -> <- ..< ..= . , : ; :: ( ) [ ] { } @` | `..` 与 `<` / `=` 是两个记号（`..<` / `..=` 由解析器拼）|

## 2. 关键字

```
module import export                       (* export 保留未用 *)
if else while for return break continue
true false
class public protected private this
unsafe is as new delete fiber defer
in inout move out forward copy const override
void bool
i8 i16 i32 i64 u8 u16 u32 u64
short ushort int uint long ulong longlong ulonglong
float double char char8_t char16_t _schar _uchar
type
(* 等宽别名：int8..uint64 / float32 / float64 / char8 / char16 / f32 / f64 *)
```

其中 `defer` 是**保留但未实现**的产生式（见 §8）；`new` / `delete` 已实现（映射到 `unique_ptr`，见 §3）；
`export`、`class`、`public/protected/private`、`char8/char16/string` 目前只在词法层被识别，
没有对应语法分支——写出来会得到语法错误，而不是"悄悄忽略"。

## 3. 顶层与声明

```
file        = { item } EOF ;
item        = module_decl | import_decl | declaration ;

module_decl = 'module' ';' ;                       (* 单文件编译下无副作用 *)
import_decl = 'import' dotted_name ';' ;
dotted_name = name { ( '.' | '::' ) name } ;        (* std / std.thread / cpp.host_demo *)

declaration = [ 'shared' ] decl_name decl_tail ;
decl_name   = name | 'operator' op_symbol ;         (* 运算符重载，§2.6 *)
op_symbol   = '+' | '-' | '*' | '/' | '%' | '==' | '!=' | '<' | '<=' | '>' | '>='
            | '<=>' | '+=' | '-=' | '*=' | '/=' | '%=' | '&' | '|' | '^' | '~' | '!'
            | '&&' | '||' | '<<' | '>>' | '=' | '[]' ;  (* 与 operator 无空白相邻 *)

decl_tail   = ':=' expression ';'                                        (* 类型推导 *)
            | ':' [ type_params ] annotations 'type' type_body           (* 类型声明（可泛型）*)
            | ':' [ type_params ] '(' param_list ')' contracts [ '->' type | '->' '_' ]
              [ 'requires' expression ] func_rhs                            (* 编译期约束 *)
            | ':' 'namespace' '=' '{' { declaration } '}' [ ';' ]          (* 成员名加 `名字::` 前缀 *)
            | ':' type [ '=' expression ] ';' ;                          (* 变量 *)

(* 参数：`name [ '...' ] ':' type`；`...` 是变长参数，函数内类型为 std::vector<T> *)

type_params = '<' name ':' 'type' { ',' name ':' 'type' } '>' ;           (* §2.9，v1 只支持 type 约束 *)
(* 函数参数的 `name` 可省略类型（deduced）；`-> _` 表示返回类型在实例化点推导 *)

annotations = { '@' ( 'value' | 'interface' | 'managed' ) } ;

type_body   = ';'                                                        (* 前置声明 *)
            | '=' '{' { declaration } '}' [ ';' ] ;

func_rhs    = '=' ( block | 'unsafe' block | expression ) [ ';' ]
            | ';' ;                                                      (* 无体：仅 @interface 允许 *)
```

**函数体三形态**：块 `{ … }`、整个函数都是 unsafe 的 `unsafe { … }`、
以及 cpp2 的表达式简写 `f: (x: i32) -> x * x;`。

```
param_list  = '(' [ param { ',' param } ] ')' ;
param       = [ pass_qual ] ( 'this' | name [ ':' type ] ) ;
pass_qual   = 'in' | 'inout' | 'move' | 'out' | 'forward' | 'copy' | 'override' ;

contracts   = { 'pre' '(' expression ')'
              | 'post' '(' [ name ':' ] expression ')' } ;
```

- `pass_qual` 缺省是 `in`；`override this` 是**静态**标注（签名必须与基类一致，运行期零成本）。
- 契约写在参数表之后、`->` 之前：`f: (x: i32) pre(x > 0) -> i32 = { … }`。
- 成员函数的接收者必须显式写：`(this)` 只读、`(inout this)` 可写、`(move this)` 析构、`(out this)` 构造。
- 基类不是语法层的"继承子句"，而是类型体里的一个成员：`this: Shape = ();`（见 §9）。

## 4. 类型

```
type       = '*' type | 'const' type | prim_type | named_type ;

prim_type  = 'void' | 'bool'
           | 'i8' | 'i16' | 'i32' | 'i64' | 'u8' | 'u16' | 'u32' | 'u64'
           | 'short' | 'ushort' | 'int' | 'uint' | 'long' | 'ulong' | 'longlong' | 'ulonglong'
           | 'float' | 'double' | 'char' | 'char8_t' | 'char16_t' | '_schar' | '_uchar'
           | 'f32' | 'f64' | 'float32' | 'float64' | 'char8' | 'char16' ;   (* 等宽别名 *)

named_type = dotted_name [ '<' type { ',' type } '>' ] ;
```

- `const` 只是标记（`parse_type` 里直接放过），不改变类型标识。
- 泛型实参个数在语法层就校验：`std::vector<T>`（1 个）、`std::unique_ptr<T>`（1 个）、
  `std::expected<T, E>`（2 个）、`chan<T>`（1 个）。
- `std::vector<std::vector<i64>>` 的 `>>` 会被拆成两个 `>`（`parse_type` 支持）；
  容器套容器要求最内层是数值标量（中间层只能是容器），内层元素带析构责任时
  降级层报 `E_LOW_0300`（递归销毁簿记尚未实现，见 §8/§22.11）。

## 5. 语句

```
block       = '{' { stmt } '}' ;

stmt        = block
            | while_stmt | for_stmt | if_stmt [ ';' ]
            | label ':' ( while_stmt | for_stmt )
            | 'return' [ expression ] ';'
            | 'break' [ label ] ';' | 'continue' [ label ] ';'
            | unsafe_block | fiber_stmt | select_stmt
            | throw_stmt | try_stmt
            | inspect_stmt | delete_stmt
            | declaration
            | expression ';' ;                       (* 块尾最后一个表达式可省 ';' → 块的值 *)

while_stmt  = 'while' expression block ;             (* 没有 do，也没有 do-while *)
for_stmt    = 'for' expression 'do' '(' name ')' block ;
if_stmt     = 'if' expression block [ 'else' ( if_stmt | block ) ] ;

unsafe_block = 'unsafe' block ;
fiber_stmt      = 'fiber' call ';' ;

delete_stmt = 'delete' expression ';' ;                (* 提前析构 unique_ptr 并置空 *)
inspect_stmt = 'inspect' '(' expression ')' '{' { inspect_arm } '}' [ ';' ] ;
inspect_arm  = 'is' ( literal | type | '_' ) '=>' block ;
```

- `for` 的范围既可以是整数区间 `0 ..< n` / `0 ..= n`（后者含终点），
  也可以是容器/通道（`for ch do (v)` 排空通道）。
  区间起点在 v0.4 只允许**字面量或单个标识符**（复合表达式会与 `.` 成员访问歧义，见 §8）。
- `if` 是**表达式**：可以出现在表达式位置，`else` 分支同理；但每个分支必须是块。
- `break` / `continue` 可带循环标签：`outer: for … { break outer; }` 跳到该循环的出口；
  `continue outer` 落到该循环的自增之前。不带标签时目标是**最内层**循环。
- `continue` 在 `for 0 ..< n` 里落到自增之前。

### 5.1 `select`

```
select_stmt = 'select' '{' { select_case } '}' [ ';' ] ;
select_case = 'case' 'default' ':' case_body
            | 'case' '<-' expression ':' case_body             (* 接收并丢弃 *)
            | 'case' expression '<-' expression ':' case_body ;(* 方向由类型定：收或发 *)
case_body   = block | { stmt } ;                             (* 花括号可省：到下一个 case / } *)
```

## 6. 表达式

Pratt 解析，下表就是 `binding_power()` 里的真实数字（越大越紧）：

| 绑定力 | 运算符 | 结合性 |
|---|---|---|
| 130 | `( )` 调用、`[ ]` 索引、`.` 成员、`->` 成员 | 尾缀 |
| 120 | `- + ! ~ * &`（一元前缀）| 前缀 |
| 90/100 等（见下） | 见下 | 左 |
| 5 | `= += -= *= /= %=` | **右** |

二元层从松到紧：`\|\|`(10) → `&&`(20) → `\|`(30) → `^`(40) → `&`(50) → `== !=`(60) →
`< <= > >= <=>`(70) → `<< >>`(80) → `+ -`(90) → `* / %`(100)。

三个**不在二元表里**的尾缀：

- `x as T`（显式转换，只有数值/字符串之间的合法组合）；
- `ch <- v`（发送，方向由 sema 判）；
- `T{ ... }` / `T{}`（花括号初始化：逐成员 `T{ .f = v }` 或容器初值表 `T{ a, b }`）；
- `a + b` / `a += b` / `a[i]` 在**用户类型**上按运算符记法派发到成员 `operator@`（§2.6）；
  `operator<=>` / `operator==` 省略函数体时按成员逐个字典序生成；
- `:(params) -> T = { ... }`（cpp2 lambda：无捕获列表；`[]` 形态保留给旧脚本）。

```
primary   = int_lit | float_lit | string_lit | 'true' | 'false'
          | dotted_name
          | '(' expression ')'
          | interpolated_string ;

postfix   = primary { '(' [ arg { ',' arg } ] ')'
                    | '[' expression ']'
                    | ( '.' | '->' ) name
                    | 'as' type
                    | '{' '}' | '{' '.' name '=' expression { ',' '.' name '=' expression } '}' } ;
```

`is`（类型判定）在关键字表里但**没有产生式**，写出来会报 `E_SYN_0101`（见 §8）。

## 7. 上下文关键字（不进关键字表）

这些名字只在特定位置被当成关键字，因此还能当普通标识符用：

| 名字 | 位置 | 为什么这样 |
|---|---|---|
| `shared` | 声明开头，且后跟 `名字 :` | `shared: i64 = 0;` 仍然合法 |
| `do` | `for <范围>` 之后 | — |
| `pre` / `post` | 参数表之后 | 该位置本来只允许 `->` / `=`，无歧义 |
| `throw` / `try` | 语句开头，后跟 `(` / `{` | 实现为"库函数形态"，不是关键字 |
| `catch` | `try` 块之后 | — |
| `select` | 语句开头，且后跟 `{` | — |
| `inspect` | 语句开头（关键字表内）| 按书写顺序取第一个匹配分支 |
| `requires` | 返回类型之后、`=` 之前 | 编译期常量约束（FEAT-REQ-001）|
| `case` / `default` | `select { … }` 内 | — |
| `namespace` | `名字 : namespace = { … }` | 成员名加 `名字::` 前缀（FEAT-NS-002）|
| `final` / `virtual` | `this` 参数前 | `final this` 等价 final override（FEAT-VIRT-001）|

`rethrow()` 是普通调用名（由 sema 识别），不是关键字。

## 8. 未实现的产生式（写出来会报错，不是被忽略）

| 写法 | 现状 | 报错 |
|---|---|---|
| `new T(args)` | **已交付**：映射为 `std::make_unique<T>(args)`（FEAT-NEW-001）| — |
| `delete p;` | **已交付**：提前析构 + 置空（FEAT-DEL-001）；操作数必须是 `unique_ptr` | `E_SEMA_0201` |
| `defer { … }` | 未交付 | `E_LOW_0300 defer 尚未实现` |
| `for (0 + 1) ..< n do (i)` | 起点只允许单记号 | 语法错误（`..` 被吃成成员访问，随后级联）|
| 一等函数值 / 闭包 | 未交付；只有局部函数与内联 lambda（λ-lifting）| `E_SEMA_0201 缺少类型且无法推导` |
| `std::vector<std::vector<i64>>` | 支持（中间层只能是容器、最内层必须是数值标量；内层元素带析构责任时拒绝）| `E_LOW_0300 容器套容器目前只支持最内层元素是数值标量` |
| 文件作用域的"只声明不定义"函数（`f: () -> i32;`）| 只有 `@interface` 与类型体内允许 | `E_LOW_0300 v0.1 不支持只声明不定义的函数` |

## 9. 一段覆盖性示例

下面这段把 §3–§6 的主要产生式都用了一遍（`@value` 类型、`@interface` + `override`、
表达式简写函数、契约、区间 `for`、`while` + `continue`、异常、`as`）：

```cpp2 run
import std;

// @value 类型：字段 + 两参构造 + 方法（成员函数必须显式写接收者）
Pair: @value type = {
    a: i64 = 0;
    b: i64 = 0;
    operator=: (out this, x: i64, y: i64) = { a = x; b = y; }
    sum: (this) -> i64 = { return a + b; }
}

// @interface：只能有声明（无体），基类是类型体里的一个成员
Named: @interface type = {
    label: (this) -> std::string;
}

Item: type = {
    this: Named = ();
    p: Pair = ();
    operator=: (out this, n: i64) = { p = Pair(n, n * 2); }
    label: (override this) -> std::string = { return "item"; }
}

// 表达式简写 + 契约
clamp01: (x: i64) pre(x >= 0) -> i64 = {
    if x > 1 {
        return 1;
    }
    return x;
}

main: () -> int = {
    total: i64 = 0;
    for 0 ..< 4 do (i) {
        if i == 2 {
            continue;
        }
        total += clamp01(i);
    }
    std::println("total = (total)$");

    it := Item(3);
    n := it.label().size() as i64;
    std::println("item (it.label())$ len=(n)$ sum=(it.p.sum())$");
    return 0;
}
```

**预期输出**：

```text
total = 2
item item len=4 sum=9
```

## 10. 与 cppfront 的差异（语法层）

| 议题 | cppfront | cupel |
|---|---|---|
| `is` / `as` | 都有 | 只有 `as`（`is` 待交付）|
| 一等函数 / 闭包 | 有（`:(x) -> …` 形态）| 无；lambda 只能内联传给接受函数的 API |
| 编译期元函数 | `@value`/`@interface` 之外还能自定义 | 只有两个内置注解（`@value`/`@interface`）；`@managed` 已删除（§2.5，图类型自动判定）|
| 泛型 | 模板式 | 函数级 `<T: type>` / deduced 参数 / `-> _`，以及泛型类型 `T<...> type`；编译期单态化，无运行期泛型税 |
| `for` 起点 | 任意表达式 | 字面量或单个标识符（消歧的临时限制）|
| 模块 | 有 `module;` | `module;` 被接受但无副作用（单文件编译）|

> 每条"未实现"都对应 `Tests/Unit/feature_map.tsv` 里一条状态不是 `done` 的特性，
> 修一条就删一行——这份文档的价值在于"哪些写法现在会失败"是可查的。
