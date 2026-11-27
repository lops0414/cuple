# cppfront §2.8 覆盖核对表

> 适用版本：v0.20 ｜ 来源：`ref/cppfront/docs/cpp2` 十个 md × 初稿 §2.8 覆盖矩阵
> 口径：✅ 已实现且有 `Tests/Unit/feature_map.tsv` 的 done 行；◐ 部分覆盖；❌ 未实现/未登记。
> 本表只做**核对**：❌ 项是施工缺口，不代表初稿失效；每项的账本位置见「证据/缺口」列。

## 1. `common.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| `main` 入口 | ✅ | FEAT-MAIN-001 |
| 注释 / 列表与尾逗号 / 上下文关键字 / 基本类型表 / 类型限定符 | ✅ | lexer/parser 语法测试 |
| 字符串转义 | ✅ | `lex_string_test.cpp` |
| raw string（`R"delim(...)delim"` / `r"..."`）| ✅ | lexer `scan_raw_cpp_string` + 不插值；`lex_string_test.cpp` |
| 数字分隔符（`1'000` / `0xFF'FF` / `1.5'2`）| ✅ | lexer 与 `parse_int/float_literal` 均跳过 `'`；`lex_number_test.cpp` |
| 前缀/后缀一元、二元优先级表 | ✅ | `pratt_precedence_test.cpp` |
| 三元 `?:` | ✅ | FEAT-TERNARY-001 |
| `...` pack 展开 | ❌ | TODO「pack 展开与 requires/variadic」 |

## 2. `declarations.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| 统一声明 `name: type = value` / `name := value` | ✅ | parser + sema 测试 |
| 类型别名 `name : type == Target` | ✅ | FEAT-ALIAS-001（解析期展开；内建/用户类型/别名链）|
| 对象别名 `name : type == value` | ✅ | FEAT-ALIAS-002（模块级常量，赋值编译期拒绝）|
| 参数默认值 | ✅ | FEAT-OVERLOAD-002 / 默认参数用例 |
| `requires` 尾随约束 | ❌ | TODO「concept 定义与 is 约束」 |
| 可变参数 `name...` / `Ts...: type` | ◐ | 值参数变长 `xs...: T` 已实现（FEAT-VAR-001：函数内是 `vector<T>`，调用点收集实参、支持空变长）；**类型参数包 `Ts...: type` 与 pack 展开**未实现 |

## 3. `expressions.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| UFCS：`f(x)` / `x.f()` / `x..f()` | ✅ | 自由调用；成员调用未命中时回退 `f(x, ...)`（FEAT-UFCS-002）；`x..f()` 仅成员（FEAT-UFCS-001）|
| `_` 通配与显式丢弃 | ✅ | parser 支持 `_` 参数/丢弃 |
| `is` 类型/值查询 | ✅ | 静态与运行时向下判断（feature_map `is` 相关行）|
| `as` 安全转换 | ◐ | `s as i64` 与数值转换可用；完整转换族未系统覆盖 |
| `inspect` 模式匹配 | ✅ | `is 字面量` / `is _`（FEAT-INSPECT-001）、`is 类型`（FEAT-INSPECT-002 静态 / FEAT-INSPECT-003 运行时 vptr）|
| `..<` / `..=` | ✅ | `for 0 ..< n` 用例 |
| `$` 捕获与字符串插值 | ✅ | FEAT-STR-INTERP-001 |

## 4. `functions.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| 参数修饰 `in/copy/inout/out/move/forward` | ◐ | v0.20 已支持 in/copy/inout/out/move/forward；个别组合仍拒绝 |
| deduced 参数 `(x)` / `(x: _)` | ✅ | FEAT-GEN-001 |
| 约束 `(x: _ is C)` | ❌ | 未实现 |
| 显式类型表 `<T: type, U: type>` | ✅ | FEAT-GEN-002 |
| 返回类型推导 `-> _` | ✅ | FEAT-GEN-001/004（按第一个参数推导 + 一致性拒绝）|
| `-> forward _` / `-> forward_ref _` | ❌ | 未实现 |
| 泛型 lambda | ❌ | 未实现 |
| 返回 `->` 与语句函数 | ✅ | parser/sema 测试 |
| 函数类型（一等函数值）| ❌ | TODO「一等函数值 / 闭包」 |
| 控制流全集 | ✅ | 各控制流用例 |
| definite last-use 自动 `move` | ◐ | 部分场景（move 参数/返回值），完整 last-use 分析未交付 |

## 5. `types.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| `this` 参数 | ✅ | 成员函数用例 |
| `this: Base` 继承 | ✅ | `@interface` + 用户类型基类 |
| `virtual` / `override` / `final` | ◐ | `override this` 与 `final this`（等价 override，FEAT-VIRT-001）已支持，`virtual this` 接受语法；基类只能是 @interface，故 final 的「阻止再覆盖」暂无触发路径 |
| `implicit` 转换控制 | ◐ | 语法接受（FEAT-IMPLICIT-001），**无语义影响**：cupel 的转换一律写 `as`，不做隐式转换 |
| `operator=` 三形态与生成规则 | ✅ | FEAT-COPY-008/009 |
| `operator<=>` / `operator==` | ✅ | SEM-VAL-001 |

## 6. `objects.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| 保证初始化（无未初始化对象）| ✅ | 声明必须带初始化器/默认构造 |
| `new` 堆对象 | ✅ | `new T(args)` 映射为 `std::make_unique<T>(args)`（FEAT-NEW-001）；`delete p` 提前析构并置空（FEAT-DEL-001）；返回的是 unique_ptr 而非裸指针（deviation） |

## 7. `namespaces.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| `namespace` 嵌套与限定 | ✅ | `n::f: ...` 限定名声明与 `n: namespace = { ... }` 块（FEAT-NS-001/002）；**不做作用域嵌套**（成员名加前缀），嵌套 namespace 与 `using` 未实现 |
| `using` | ◐ | 名字导入 `using n::f;` 已支持（FEAT-USING-001，含插值表达式）；`using namespace` 未实现（cupel 的 namespace 是前缀命名，无作用域可引入）|

## 8. `contracts.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| `pre` / `post` / `assert` | ✅ | FEAT-CONTRACT-001 |
| 契约组 | ◐ | 多个 pre/post 可用；契约组命名/聚合未系统覆盖 |
| violation handler | ✅ | 违反打印消息后陷阱（`--contracts` 选项未实现）|

## 9. `safety.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| 整数混合符号比较编译期拒绝 | ◐ | 部分比较规则；未系统核对 |
| 除零运行期检查 | ✅ | `E_RT_0401` |
| 空解引用检查 | ✅ | `E_RT_0400` / bad_handle |
| `unchecked_cmp_*` / `unchecked_div` / `unchecked_dereference` | ◐ | `unchecked_cmp_less`/`unchecked_cmp_greater`/`unchecked_div` 已支持（FEAT-UNCHECKED-002）；`unchecked_dereference` 未实现（无裸指针） |
| `unchecked_narrow<T>` / `unchecked_cast<T>` | ◐ | 已支持（FEAT-UNCHECKED-001，语义同 `as`；窄化只改类型标签，存储时按宽度截断）|

## 10. `metafunctions.md`

| 特性 | 状态 | 证据/缺口 |
|---|---|---|
| `@` 应用机制 | ✅ | `@value` / `@interface`（`@managed` 已删除，图类型由类型形状自动判定） |
| `@value` 成员生成 | ✅ | FEAT-VAL-001..005 |
| `@interface` 虚表生成 | ✅ | FEAT-IFACE-001 |
| 图类型 GC 语义 | ✅ | FEAT-GC-001（无语法标注，§22.2） |
| 其余内建元函数全集 | ❌ | TODO「编译期反射/元函数」 |

## 11. 结论

- ✅ 项：已在 feature_map 有 done 行，示例/测试有证据。
- ◐ 项：部分覆盖，需逐条补测试或补齐语法。
- ❌ 项：初稿 §2.8 要求「全量实现」，这些是**施工缺口**；已在 `TODO.md` 单列盘点项跟踪。
- 本表与 `Tests/Unit/feature_map.tsv` 的缺口（矩阵有、tsv 无）以 ❌/◐ 行标注，补实现时同步补 tsv 行。
