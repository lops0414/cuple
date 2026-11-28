# cupel 模块划分（§17.2：一个功能域 = 一个模块；域内细分用分区）
# 依赖方向（禁止环）：core → syntax → sema → lower → wasm；core → rt → interp → interop → stdlib

add_library(cupel_core ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_core PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.core.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.core.types.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.core.sanitize.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.core.leb128.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.core.fatal.cppm
)
target_link_libraries(cupel_core PUBLIC cupel_flags)
if(WIN32)
    # §18.7.5 就地符号化：致命路径自己把地址换成 文件:行
    target_link_libraries(cupel_core PUBLIC dbghelp)
endif()

add_library(cupel_syntax ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_syntax PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.ast.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.coro.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.lex.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.parser.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.cppm
)
target_link_libraries(cupel_syntax PUBLIC cupel_core)

# 自研测试框架不属于产品域：它住在 Tests/support/（§18.7），由 Tests/CMakeLists.txt 建库。

add_library(cupel_wasm ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_wasm PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wasm.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wasm.types.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wasm.binary.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wasm.inlining.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wasm.validate.cppm
)
target_link_libraries(cupel_wasm PUBLIC cupel_core)

# §12.1 快速路径：Parser 单遍直发（不物化 AST）。
# 依赖边只有这样三条才是"不建树"的编译期证据：core / syntax（只吃词法 token 流）/ wasm（编码器）。
# 它**不能**依赖 cupel_syntax 的 :ast 分区语义（同域 import 不受依赖审计约束，由模块注释与
# 单测的"无 AST 标识符"约束守住），更不能依赖 sema / lower —— 否则 check_deps 会立刻报非法边。
add_library(cupel_direct ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_direct PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.direct.cppm)
target_link_libraries(cupel_direct PUBLIC cupel_core cupel_syntax cupel_wasm)

add_library(cupel_sema ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_sema PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.sema.cppm)
target_link_libraries(cupel_sema PUBLIC cupel_syntax cupel_wasm cupel_abi)

add_library(cupel_abi ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_abi PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.abi.cppm)
target_link_libraries(cupel_abi PUBLIC cupel_core cupel_wasm)

add_library(cupel_lower ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_lower PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.lower.cppm)
target_link_libraries(cupel_lower PUBLIC cupel_sema cupel_abi)

# 运行时域（§4 / §21）：对象头 + Slab bump 堆（poison 协议）+ 线性内存。
add_library(cupel_rt ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_rt PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.rt.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.rt.object.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.rt.heap.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.rt.memory.cppm
)
target_link_libraries(cupel_rt PUBLIC cupel_core)

# 执行引擎（§7）：加载期已完成解码+校验，运行期只做 trap 检查。
add_library(cupel_interp ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_interp PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.interp.cppm)
target_link_libraries(cupel_interp PUBLIC cupel_core cupel_wasm cupel_abi cupel_rt)
if(WIN32)
    # 网络映射（§8）：socket API 在 Winsock2。
    target_link_libraries(cupel_interp PUBLIC ws2_32)
endif()

# 宿主互操作（§9）：注册表 + 宏。只描述形状，不做编译，因此可以被前端读。
add_library(cupel_interop ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_interop PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.interop.cppm)
target_link_libraries(cupel_interop PUBLIC cupel_core cupel_abi)

# 伞模块（§17.2 第 5 条）：仅供宿主一次性使用；内部代码禁止 import cupel;
add_library(cupel_umbrella ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_umbrella PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.cppm)
target_link_libraries(cupel_umbrella PUBLIC
    cupel_core cupel_syntax cupel_sema cupel_lower cupel_wasm cupel_abi cupel_rt cupel_interp
    cupel_interop cupel_driver cupel_host)

# 编译驱动：把各域串成流水线，只被 tools/ 使用（不属于运行时域）。
add_library(cupel_driver ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_driver PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.driver.cppm)
target_link_libraries(cupel_driver PUBLIC cupel_lower cupel_interp cupel_direct)

# wasm 规范测试（.wast）的解析层：只服务 tools/cupel-wast 与它的单测，
# 所以放在 driver 之后（依赖 wasm 的形状词汇，不依赖 interp）。
add_library(cupel_wast_driver ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_wast_driver PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wast.driver.cppm)
target_link_libraries(cupel_wast_driver PUBLIC cupel_flags)

# `assert_malformed` 的判定策略（binary → decode；quote 文本层前置）。
# 要让单测能真的调用它，就必须是模块而不是 tools/ 里的静态函数。
add_library(cupel_wast_malformed ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_wast_malformed PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wast.malformed.cppm)
target_link_libraries(cupel_wast_malformed PUBLIC cupel_wast_driver cupel_wasm cupel_flags)

# 宿主门面（§9.2）：cupel::VM = 编译 + 装载 + 绑定注册表 + 执行。
add_library(cupel_host ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_host PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.host.cppm)
target_link_libraries(cupel_host PUBLIC cupel_core cupel_abi cupel_driver cupel_interop cupel_interp)
