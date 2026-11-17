# cupel 模块划分（§17.2：一个功能域 = 一个模块；域内细分用分区）
# 依赖方向（禁止环）：core → syntax → sema → lower → wasm；core → rt → interp → interop → stdlib

add_library(cupel_core ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_core PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.core.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.core.types.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.core.sanitize.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.core.leb128.cppm
)
target_link_libraries(cupel_core PUBLIC cupel_flags)

add_library(cupel_syntax ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_syntax PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.ast.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.coro.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.lex.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.parser.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.syntax.cppm
)
target_link_libraries(cupel_syntax PUBLIC cupel_core)

# 自研测试框架也作为独立模块（§18.4：零第三方依赖）
add_library(cupel_test_module ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_test_module PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.test.cppm)
target_link_libraries(cupel_test_module PUBLIC cupel_flags)

add_library(cupel_wasm ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_wasm PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wasm.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wasm.types.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wasm.binary.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.wasm.validate.cppm
)
target_link_libraries(cupel_wasm PUBLIC cupel_core)

add_library(cupel_sema ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_sema PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.sema.cppm)
target_link_libraries(cupel_sema PUBLIC cupel_syntax cupel_wasm)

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

# 伞模块（§17.2 第 5 条）：仅供宿主一次性使用；内部代码禁止 import cupel;
add_library(cupel_umbrella ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_umbrella PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.cppm)
target_link_libraries(cupel_umbrella PUBLIC
    cupel_core cupel_syntax cupel_sema cupel_lower cupel_wasm cupel_abi cupel_rt cupel_interp)

# 编译驱动：把各域串成流水线，只被 tools/ 使用（不属于运行时域）。
add_library(cupel_driver ${CMAKE_CURRENT_SOURCE_DIR}/anchor.cpp)
target_sources(cupel_driver PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/cupel.driver.cppm)
target_link_libraries(cupel_driver PUBLIC cupel_lower cupel_interp)
