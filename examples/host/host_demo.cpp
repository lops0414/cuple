// ===========================================================================
// examples/host/host_demo.cpp —— 10_interop.cc2 的宿主侧（§9 Facade）
// 编译：随 examples 的 CMake target 一起构建（链接 libcupel）
// 说明：本文件演示"宿主把自由函数与常量注册给脚本用"的完整形态；
//       所有注册项在编译期生成 extern "C" thunk，调用期零反射。
//
// ★ v1 的边界（docs/deviations.md 已登记）：
//   自由函数 + 常量 + 标量参数（bool / int / long long / double）。
//   宿主类型（class/struct 实例）、枚举、属性、宿主 → 脚本回调
//   随 §9.3 / §9.6 的 handle 路径交付。
//
// ★ 为什么是 struct + register_into 而不是宏：
//   C++20 模块不导出宏，脚本侧要 include 这个头的形态在模块化构建下不可行；
//   改成"一个带静态成员函数的类型"，VM 用模板参数接住它，语义等价且可导出。
//
// ★ 本文件连一个 #include 都没有：标准库全部走 `import std;`（§17.5 混用禁令），
//   宿主程序与编译器内部代码受同一条约束——示范就该示范对的写法。
// ===========================================================================
import std;                   // 伞模块不转出口 std：宿主自己引一次（§17.2 第 5 条）
import cupel;                 // 伞模块：VM / 运行时 / interop

namespace {

// --- 被注册的自由函数 ------------------------------------------------------
// 参数与返回值只需落在标量集合 {bool, 各种整型, float, double} 内。
double host_sqrt(double x) { return std::sqrt(x); }

long long host_add(long long a, long long b) { return a + b; }

// 返回 bool：验证 i32 ← bool 的窄化回写
bool host_is_even(long long n) { return n % 2 == 0; }

// 无参数版本：验证空形参表也能注册
long long host_answer() { return 42; }

// --- 被注册的宿主类型（§9.3 handle 路径）-----------------------------------
struct Point {
    double x = 0.0;
    double y = 0.0;

    [[nodiscard]] double norm() const { return std::sqrt(x * x + y * y); }
};

}  // namespace

// ---------------------------------------------------------------------------
// 声明式注册：一个结构体把整个模块的形状描述出来
// ---------------------------------------------------------------------------
struct host_demo {
    static void register_into(cupel::interop::HostRegistry& reg) {
        cupel::interop::ModuleBuilder m{reg, "host_demo"};

        m.function<&host_sqrt>("sqrt");       // cpp.host_demo::sqrt(double) -> double
        m.function<&host_add>("add");         // cpp.host_demo::add(long long, long long) -> long long
        m.function<&host_is_even>("is_even"); // cpp.host_demo::is_even(long long) -> bool
        m.function<&host_answer>("answer");   // cpp.host_demo::answer() -> long long

        // 宿主类型：构造 / 字段读写 / 方法（对象以 4 字节句柄跨边界）
        m.class_<Point>("Point")
            .field<&Point::x>("x")
            .field<&Point::y>("y")
            .constructor<double, double>()
            .method<&Point::norm>("norm");

        // 常量：编译进脚本，取用时是立即数（不产生调用）
        m.constant("MAX_BUFFER", 4096);
        m.constant("EPSILON", 1e-9);
    }
};

int main(int argc, char** argv) {
    if (argc < 2) {
        std::println("usage: host_demo <script.cc2>");
        return 2;
    }

    cupel::VM vm;
    vm.register_module<host_demo>();          // 绑定注册表 → 脚本 import cpp.host_demo

    auto result = vm.run_file(argv[1]);
    if (!result) {
        // 诊断带错误码与行列信息：宿主第一眼要看到的是"缺注册（E_LINK_0500）"
        // 这类可由宿主侧修掉的问题，而不是一句"运行失败"。
        std::println("{}: {}", cupel::to_code_string(result.error().code),
                     result.error().message);
        return 1;
    }
    std::print("{}", result->output);                     // 脚本的 stdout
    return static_cast<int>(result->code);
}
