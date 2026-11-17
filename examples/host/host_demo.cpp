// ===========================================================================
// examples/host/host_demo.cpp —— 10_interop.cp2 的宿主侧（§9 Facade）
// 编译：随 examples 的 CMake target 一起构建（链接 libcupel）
// 说明：本文件演示"宿主注册类型与函数给脚本用"的完整形态；
//       所有注册项在编译期生成 extern "C" thunk，调用期零反射。
// ===========================================================================
import std;
import cupel;                 // 伞模块：VM / 运行时 / interop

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

// 宿主侧的日志回调表：脚本注册进来，宿主在 C++ 代码里调用它
inline std::function<void(std::string)> g_logger = [](std::string) {};

// ---------------------------------------------------------------------------
// 声明式注册：一段宏把整个模块的形状描述出来
// ---------------------------------------------------------------------------
CUPEL_HOST_MODULE(host_demo, m) {
    m.function<&std::sqrt>("sqrt");

    m.class_<Point>("Point")
        .field<&Point::x>("x")
        .field<&Point::y>("y")
        .constructor<double, double>()
        .method<&Point::norm>("norm");

    m.global<int>("MAX_BUFFER", 4096);

    // 宿主持有脚本回调：内部登记为 gc 根，并做 Sendable 检查
    m.function<[](std::function<void(std::string)> cb) { g_logger = std::move(cb); }>("set_logger");
    m.function<[](std::string msg) { g_logger(std::move(msg)); }>("run_with_logging");
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::println("usage: host_demo <script.cp2>");
        return 2;
    }

    cupel::VM vm;
    vm.register_module<host_demo>();          // 绑定注册表 → 脚本 import cpp.host_demo

    auto result = vm.run_file(argv[1]);
    if (!result) {
        std::println("{}", result.error().to_string());   // 诊断已带行列与错误码
        return 1;
    }
    return *result;
}
