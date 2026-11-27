// ===========================================================================
// examples/host/host_demo.cpp —— 10_interop.cc2 的宿主侧（§9.2 Facade）
// 编译：随 examples 的 CMake target 一起构建（链接 libcupel）
// 说明：本文件演示"宿主注册类型与函数给脚本用"的完整形态；
//       所有注册项在编译期生成 extern "C" thunk，调用期零反射。
// 注意：无宏（C++20 模块不导出宏，宏会逼迫宿主 #include）——
//       host_module<"name", lambda> 即 CUPEL_HOST_MODULE 的零宏等价物。
// ===========================================================================
import std;
import cupel;         // 宿主侧唯一入口（§9.2；禁止 #include 本项目头）

// ---------------------------------------------------------------------------
// 被注册的宿主类型：必须是可平凡布局的聚合（inline 映射的前提，§9.3）
// ---------------------------------------------------------------------------
struct Point {
    double x = 0.0;
    double y = 0.0;

    [[nodiscard]] double norm() const noexcept {
        return std::sqrt(x * x + y * y);
    }
};

// 宿主→脚本回调：宿主保存 std::function，由宿主函数触发；VM 在安全点执行脚本回调。
inline std::function<void(std::string)> g_logger = [](std::string) {};
inline void host_set_logger(std::function<void(std::string)> cb) { g_logger = std::move(cb); }
inline void host_run_logging(std::string msg) { g_logger(std::move(msg)); }

// ---------------------------------------------------------------------------
// 枚举跨边界（§2.2 × §9）：宿主侧**不区分枚举类型**——脚本里的
//   `Color: @enum type = { red; green; blue; };`
// 传到宿主就是底层 int（wasm i32 车道）；宿主返回的 int 由脚本显式 `as Color`
// 转回枚举。所以这三个函数的签名就是普通 int，没有 cupel::enum_ 之类的注册项。
// 这就是本轮的边界：跨边界只有整数，枚举的类型安全只在脚本侧编译期成立。
// ---------------------------------------------------------------------------
inline int enum_code(int v) { return v * 10; }
inline int enum_next(int v) { return (v + 1) % 3; }

// ---------------------------------------------------------------------------
// 宿主重载（§9）：**同一个脚本名**注册多个形参签名。
//   fmt_i64(42)      → i64 形参那条
//   fmt_string("x")  → string 形参那条
// 脚本侧按实参类型在 sema（编译期）选唯一一条；线上是两条不同的 import
// （链接名 `fmt$(i64)` / `fmt$(string)`），调用点零反射。
// ---------------------------------------------------------------------------
inline std::string fmt_i64(long long v) { return "i64:" + std::to_string(v); }
inline std::string fmt_string(std::string s) { return "str:" + s; }

// ---------------------------------------------------------------------------
// 类型式模块注册（Facade 形态 A）：lambda 参数必须写具体类型 cupel::Module&，
// 不能 auto& —— 依赖类型的 m.function<...> 会把 < 解析成小于号。
// builder 成员全部返回 Module&，链式/分号写法任选。
// ---------------------------------------------------------------------------
inline constexpr auto kRegisterHost = [](cupel::Module& m) {
    m.function<static_cast<double (*)(double)>(&std::sqrt)>("sqrt");

    m.class_<Point>("Point")
        .field<&Point::x>("x")
        .field<&Point::y>("y")
        .constructor<double, double>()
        .method<&Point::norm>("norm");

    m.global<int>("MAX_BUFFER", 4096);
    // 枚举跨边界（§9.2）：宿主枚举值注册成"命名空间常量"，脚本侧写 mod::Color::Red。
    m.global<int>("Color::Red", 1);
    m.global<int>("Color::Green", 2);

    // 脚本自定义枚举 ↔ 宿主：按底层整数进出（见上面的 enum_code / enum_next 注释）
    m.function<&enum_code>("enum_code");
    m.function<&enum_next>("enum_next");

    // 宿主重载：同名、不同形参类型。脚本调 host_demo::fmt(42) / fmt("x") 各选一条。
    m.function<&fmt_i64>("fmt");
    m.function<&fmt_string>("fmt");

    // 宿主→脚本回调（std::function<void(std::string)>）
    m.function<&host_set_logger>("set_logger");
    m.function<&host_run_logging>("run_with_logging");
};
using host_demo = cupel::host_module<cupel::FixedString{"host_demo"}, kRegisterHost>;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::println("usage: host_demo <script.cc2>");
        return 2;
    }

    cupel::VM vm;
    vm.register_module<host_demo>();          // 绑定注册表 → 脚本 import cpp.host_demo

    auto result = vm.run_file(argv[1]);
    if (!result) {
        std::println("{}", result.error().format());   // 诊断已带行列与错误码
        return 1;
    }
    // 把脚本 stdout 原样转发（VM 捕获输出，宿主决定去哪）。
    std::print("{}", result->output);
    return static_cast<int>(result->code);
}
