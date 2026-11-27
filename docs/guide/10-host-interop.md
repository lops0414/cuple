# 10 · 宿主互操作

> 适用版本：v0.4　｜　对应设计章节：§9　｜　前置章节：01、03、04

## 1. 本章目标

- 能写出**成对**的两半代码：宿主侧的注册（C++）与脚本侧的 `import cpp.<mod>;`。
- 能解释一条宿主调用要过的三道接缝：**形状**（注册表 → 语义）→ **降级**（一条 import + 一次 call）→ **执行**（落到 thunk）。
- 能排查两类典型失败：`E_LINK_0500`（宿主没接这一棒）与 `E_SEMA_02xx`（形状对不上）。

## 2. 前置知识

- 需要先读：[03-types-and-values.md](03-types-and-values.md)（标量类型与它们的宽度）、[04-functions-and-parameters.md](04-functions-and-parameters.md)（函数值与调用）。
- 需要知道的 C++ 背景：会写自由函数、知道 `bool` / `int` / `long long` / `double` 的内存宽度即可；
  模板只需要"看得懂 `f<&impl>("名字")` 是把函数**本身**当模板实参传进去"，不需要会写。

## 3. 可运行示例

先看**纯 cupel 版**——它和后面的宿主版签名完全一样，脚本侧一个字符都不用改：

```cpp2 run
import std;

sqrt_like: (x: f64) -> f64 = {
    return std::sqrt(x);
}

add_like: (a: i64, b: i64) -> i64 = {
    return a + b;
}

is_even_like: (n: i64) -> bool = {
    return n % 2 == 0;
}

main: () -> int = {
    std::println("sqrt_like(16) = (sqrt_like(16.0))$");
    std::println("add_like(40, 2) = (add_like(40, 2))$");
    std::println("is_even_like(42) = (is_even_like(42))$");
    return 0;
}
```

**预期输出**：

```text
sqrt_like(16) = 4
add_like(40, 2) = 42
is_even_like(42) = true
```

现在把这三个函数**搬到宿主里**注册，名字换成 `host_demo::` 前缀。v0.19 用 **Facade 形态 A**（无宏、无 include）：

```cpp
// examples/host/host_demo.cpp（宿主侧，C++）
import cupel;

inline constexpr auto kRegister = [](cupel::Module& m) {
    m.function<&host_sqrt>("sqrt");        // f64 -> f64
    m.function<&host_add>("add");          // i64,i64 -> i64
    m.function<&host_is_even>("is_even");  // i64    -> bool
    m.global<int>("MAX_BUFFER", 4096);     // 常量：编译进脚本
};
using host_demo = cupel::host_module<cupel::FixedString{"host_demo"}, kRegister>;

int main(int argc, char** argv) {
    cupel::VM vm;
    vm.register_module<host_demo>();
    auto result = vm.run_file(argv[1]);
    ...
}
```

> lambda 形参必须写具体类型 `cupel::Module&`（不能 `auto&`），否则
> `m.function<...>` 的 `<` 会被当成小于号，调用点要写 `.template`。

脚本侧就变成了两个 token 的差别（`import` + `前缀::`）：

```cpp2
// examples/10_interop.cc2（脚本侧）
import std;
import cpp.host_demo;

main: () -> int = {
    r := host_demo::sqrt(16.0);
    std::println("sqrt(16) = (r)$");
    check(r == 4.0, "sqrt 结果错误");
    return 0;
}
```

真正能跑起来的完整版本在 [`examples/10_interop.cc2`](../../examples/10_interop.cc2)，
由 [`examples/host/host_demo.cpp`](../../examples/host/host_demo.cpp) 提供注册表；
`ctest -R cupel_host_demo` 会把它跑一遍。

## 4. 要点讲解

### 4.1 一条宿主调用过三道接缝

```
注册表（宿主，C++）      语义（cupel.sema）        降级（cupel.lower）        执行（cupel.interp）
──────────────────      ────────────────────      ──────────────────────      ──────────────────────
m.function<&f>("sqrt")   host_demo::sqrt 解析成     发一条 import             调用落到那条 thunk，
  ↓ abi::HostSymbol      SymKind::host + 类型        cpp.host_demo / sqrt       实参是 64 位位模式
  name/params/result       并检查实参个数与类型       实参按形参宽度转换          返回值按 result 回写
```

关键点是**形状只有一份**：宿主注册时算出的 `abi::HostSymbol`（名字、形参表、返回类型、常量位模式）
既喂给语义分析，也喂给执行期的分派表，中间没有任何反射或字符串查找。

> 为什么形状住在 `cupel.abi` 而不是 `cupel.interop`：前端（sema/lower）必须能看见形状，
> 但它不该依赖"注册表的实现"（那会把 `std::function` 分发拖进编译器前端）。依赖方向上
> `core → wasm → abi → sema/lower/interp`，`interop` 只在宿主侧出现。

### 4.2 标量车道：宽度与符号

宿主函数的形参与返回值只允许落在四条车道上，宽度必须记牢——超范围不是"截断"而是**错值**：

| cupel 类型 | 寄存器宽度 | 宿主 C++ 类型 | 交换格式 |
|---|---|---|---|
| `bool` | i32 | `bool` | 0 / 1 |
| `i32` | i32 | `int` | 低 32 位，按**符号位**解释 |
| `i64` | i64 | `long long` | 完整 64 位 |
| `f64` | f64 | `double` | IEEE-754 位模式 |

实参在降级时按形参宽度**显式转换**，所以脚本里写 `host_demo::sqrt(4)`（字面量是 `i32`）也能到 `f64` 形参上：

```cpp2 run
import std;

main: () -> int = {
    // 整型字面量喂给 f64 形参：降级侧插一条 f64_convert_i32
    quarter := 1.0 / 4.0;
    std::println("1/4 = (quarter)$");

    // i32 与 i64 的宽度差：同一个数在两条车道上
    narrow: i32 = 100;
    wide: i64 = 100;
    std::println("narrow = (narrow)$ wide = (wide)$");

    // bool 落到 i32 车道上就是 0/1
    flag := narrow > 50;
    std::println("flag = (flag)$");
    return 0;
}
```

**预期输出**：

```text
1/4 = 0.25
narrow = 100 wide = 100
flag = true
```

> 反过来（`f64` → `i32` 形参）同样是显式转换，但**会丢小数**：`host_demo::negate(1.7)` 得到 `-1`。
> 这不是 bug，是"按形参类型转换"的定义；要避免就在脚本侧把类型写明确。

### 4.3 常量是立即数，不是函数

`m.constant("MAX_BUFFER", 4096)` 注册的项在编译期就折成一条常量指令，运行期**不产生调用**：

```cpp2 run
import std;

// 常量取用与字面量没有区别：可以出现在任意表达式里，也可以参与常量折叠
MAX_BUFFER: i32 = 4096;

main: () -> int = {
    std::println("max = (MAX_BUFFER)$");
    std::println("half = (MAX_BUFFER / 2)$");
    check(MAX_BUFFER == 4096, "常量值错误");
    return 0;
}
```

**预期输出**：

```text
max = 4096
half = 2048
```

所以常量不能带参数、不能当函数调用（`host_demo::MAX_BUFFER()` 会得到 `E_SEMA_02xx`：
"是宿主常量，不能调用"）。好处是它没有调用开销，也能被降级器直接折进 `i32_const`。

### 4.4 注册表的两半：schema 给的形状 + invoker 给的实现

宿主能改的只有一处——`register_into`。VM 内部把它拆成两份：

| 半边 | 类型 | 谁用 | 缺了会怎样 |
|---|---|---|---|
| `schema()` | `abi::HostSchema` | 语义分析、降级（决定"能不能写"） | 编译期就报"未声明的标识符" |
| `invoker()` | `abi::HostInvoker` | 执行期（真正调用） | `E_LINK_0500` |

这就是 `bind_host(schema, invoker)` 为什么要**两个参数一起给**：只给 schema 会让合法导入
调用到空实现（静默返回 0），只给 invoker 则在编译期就过不去。

### 4.5 同名重载：编译期按实参选签名

宿主可以给**同一个脚本名**注册多个形参签名：

```cpp
inline std::string fmt_i64(long long v) { return "i64:" + std::to_string(v); }
inline std::string fmt_string(std::string s) { return "str:" + s; }

m.function<&fmt_i64>("fmt");        // 链接名 fmt$(i64)
m.function<&fmt_string>("fmt");     // 链接名 fmt$(string)
```

脚本侧照常调用，sema 在**编译期**按实参类型/个数选唯一一条：

```cpp2
a := host_demo::fmt(42);        // i32 实参 → i64 形参（加宽）→ 选 fmt(i64)
b := host_demo::fmt("cupel");   // string 实参 → 选 fmt(string)
```

规则与诊断：

- 每个实参打分：类型完全相同 2 分，可隐式转换 1 分（`i32 → i64/f64`）；总分唯一最高者胜出。
- 并列 ⇒ `E_SEMA_0201` 歧义；类型都不匹配 ⇒ `E_SEMA_0201`；个数都不匹配 ⇒ `E_SEMA_0202`。
  三种诊断都会附「可用重载」列表（如 `fmt(i64) -> string、fmt(string) -> string`），
  **不会**静默选注册顺序里的第一条。
- 同名重载必须**形参签名不同**；同名同签名、或常量与函数同名，注册期直接抛 `std::logic_error`
  （静默覆盖/不可达比编译错误更难查）。
- 链接名：非重载符号仍等于脚本名（既有 wasm 产物不变）；重载符号是 `名字$(签名)`。
  `HostRegistry::thunk_of` 只能用链接名；用重载的脚本名查会返回 `nullptr`（不猜）。

边界：`handle`（脚本对象）与 `callback` 形参在脚本侧没有更细的类型信息，只按"能接受"计 1 分；
两个重载只差这两种形参时会判歧义，需要改成语义不同的名字或在前端另加约束。

### 4.6 v1 的边界

本节实现的是**自由函数 + 常量 + 标量 + 宿主类型（构造/字段/方法）**这条路径。
宿主类型的对象以 **4 字节句柄**跨边界（§9.3 handle 路径）；字段与方法在注册期摊平成
宿主符号（`Point.x.get` / `Point.norm`），脚本侧看不到运行期反射。剩余缺口随 §9.6 交付：

| 能力 | 状态 | 现在的替代写法 |
|---|---|---|
| 自由函数、常量 | ✅ | —— |
| 同名重载（按实参类型/个数编译期决议） | ✅ | 同名同签名、常量与函数同名在注册期拒绝（`std::logic_error`） |
| 标量形参/返回值（`bool`/`int`/`long long`/`double`） | ✅ | —— |
| 宿主 `class`/`struct` 实例（字段 get/set、方法、构造） | ✅ | —— |
| 宿主对象生命周期（脚本作用域出口自动 `__release`） | ✅ | generation 校验让旧句柄失效 |
| 宿主 → 脚本回调（`std::function<...>` 形参、无捕获 lambda） | ✅ | VM 回调队列在安全点执行；带捕获闭包待交付 |
| 字符串跨边界（`std::string` 形参/返回值） | ✅ | 线性内存偏移 + `HostContext` 编组 |
| `script_ref` / `gc::root`（宿主持有脚本对象） | ✅ | `gc::root<cupel::script_ref>` RAII 登记为强根；裸句柄是弱引用 |
| 枚举值（命名空间常量） | ✅ **部分** | 宿主侧 `m.constant("Color::Red", 1)`，脚本侧 `mod::Color::Red`（整数立即数）；没有独立枚举类型、无 `is` 类型检查 |
| 属性（property） | 待交付 | 用方法代替 |

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `E_LINK_0500`：脚本 import 了宿主符号，但注册表里没有 | 编译时带了注册表，执行期没 `bind_host` / 没 `register_module<T>()` | 宿主侧补 `vm.register_module<host_demo>()`；或检查两边的符号名是否拼得一样 |
| `E_SEMA_0200`：未声明的标识符 `host_demo` | 忘了写 `import cpp.host_demo;` | 补 import；模块名要与 `ModuleBuilder{reg, "host_demo"}` 的第一个参数一致 |
| `E_SEMA_0202`：宿主函数需要 2 个实参，实际 1 | 实参个数与注册时的形参表不一致 | 改脚本，或改注册项的形参 |
| `E_SEMA_0201`：第 1 个实参应为 i64，实际 string | 标量车道之外的实参（`string` 还不在 v1 边界内） | 改成整数 id，或在宿主侧把字符串处理掉 |
| `E_SEMA_02xx`：`host_demo::MAX_BUFFER` 是宿主常量，不能调用 | 常量没有形参表 | 去掉括号 |
| 宿主函数"返回 0"但看起来跑过了 | 只调了 `bind_host(schema, {})`，invoker 是空的 | 两个参数一起给：`bind_host(&reg.schema(), reg.invoker())` |

## 6. 与 C++ 的差异

| 议题 | C++（原稿 §9.2 的形态） | cupel（v1 落地） | 为什么 |
|---|---|---|---|
| 注册入口 | 宏 `CUPEL_HOST_MODULE(host_demo, m) { ... }` | `struct host_demo { static void register_into(HostRegistry&); }` | **C++20 模块不导出宏**：宏在模块接口单元的 TU 里有效，import 方看不到；要让它工作就得 `#include` 一个头，而那违背"宿主侧唯一入口" |
| 调用期开销 | 虚函数 / `std::function` 分发 | 编译期生成的 `extern "C"` thunk + 直接调用 | 零反射：形状在编译期已知，执行期只搬位模式 |
| 值传递 | 引用、指针、`const&` | **只有标量**，按位模式传 | 跨语言边界的引用没有生命期保证；v1 先守住"能证明安全"的那部分 |
| 字符串 | `std::string` 直接传 | 待交付（§9.3 handle 路径） | 字符串要么复制要么共享，两条都需要生命期规则 |
| 错误传播 | 异常可以穿越边界 | 边界上只有返回值；失败走 trap 或返回码 | §23 的异常不穿越 wasm 帧（§9 风险 7） |

## 7. 延伸阅读

- 语言参考：[../reference/builtins.md](../reference/builtins.md)（宿主导入与 `cpp.<mod>` 前缀规则）
- 错误码：[../reference/errors.md](../reference/errors.md)（`E_LINK_0500` 与 `E_SEMA_02xx`）
- 示例：[`examples/10_interop.cc2`](../../examples/10_interop.cc2) + [`examples/host/host_demo.cpp`](../../examples/host/host_demo.cpp)
- 相关设计章节：§9（互操作）、§22（RAII 与 handle 生命期）、§23（异常边界）
