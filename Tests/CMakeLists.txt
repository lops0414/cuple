# cupel 测试体系（§18）：Tests/Unit 是语言特性的唯一落点，其余目录为辅。
# 每个域一个可执行文件（cupel_unit_<domain>），统一注册进 CTest。

# 测试基础设施（§18.7）：只被测试链接，产品模块永不依赖。
#   cupel.test.fatal —— 致命路径接管：零弹窗、立即退出、就地符号化
#   cupel.test       —— 用例注册/过滤/断言宏（失败即致命，fail-fast 到 exit 3）
add_library(cupel_test_module ${PROJECT_SOURCE_DIR}/modules/anchor.cpp)
target_sources(cupel_test_module PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/support/cupel.test.fatal.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/support/cupel.test.child.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/support/cupel.test.cppm)
target_link_libraries(cupel_test_module PUBLIC cupel_flags)
if(WIN32)
    # 就地符号化（§18.7.5）：RtlCaptureStackBackTrace + SymFromAddr
    target_link_libraries(cupel_test_module PUBLIC dbghelp)
endif()

# 统一 main（每个测试 exe 各链接一份，测试注册表按可执行文件隔离）
add_library(cupel_unit_main OBJECT Unit/test_main.cpp)
target_link_libraries(cupel_unit_main PRIVATE cupel_test_module)

# 单元测试可用的全部领域模块（测试不是业务代码，允许全量链接）
add_library(cupel_unit_libs INTERFACE)
target_link_libraries(cupel_unit_libs INTERFACE
    cupel_test_module
    cupel_core
    cupel_syntax
    cupel_wasm
    cupel_sema
    cupel_abi
    cupel_lower
    cupel_rt
    cupel_interp
    cupel_driver
)

function(cupel_add_unit_test target)
    add_executable(${target} $<TARGET_OBJECTS:cupel_unit_main> ${ARGN})
    target_include_directories(${target} PRIVATE ${PROJECT_SOURCE_DIR}/Tests/Unit)
    target_link_libraries(${target} PRIVATE cupel_unit_libs)
    add_test(NAME ${target} COMMAND ${target})
    # 最后一道防线（§18.7.10）：模态框的表现是"挂死"而不是"失败"，容器里挂死比失败难查十倍。
    set_tests_properties(${target} PROPERTIES TIMEOUT 120)
endfunction()

add_subdirectory(Unit)

# Golden 快照（§18.4）：*.cpp2 → token / AST / wat 三类文本快照逐字节比对。
# 差异说明"编译器行为变了"，必须人工 review 后 `cupel-golden --update` 再提交。
add_test(NAME cupel_golden
         COMMAND cupel-golden --dir=${CMAKE_CURRENT_SOURCE_DIR}/Golden
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(cupel_golden PROPERTIES LABELS "golden")

# 文档示例（§20.3）：docs/**/*.md 里 ```cpp2 run 的代码块必须编译通过、
# 运行成功、且输出与紧邻的 <!-- output: --> 一致。文档腐烂 = 测试失败。
add_test(NAME cupel_docs
         COMMAND cupel-doccheck --dir=${PROJECT_SOURCE_DIR}/docs
         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cupel_docs PROPERTIES LABELS "docs")

# 示例语料（§25.3 门禁 1+2）：examples/*.cp2 必须能跑，且输出与文件头注释逐行一致。
# CUPEL_EXAMPLES 是"本里程碑承诺全绿的示例编号前缀"清单——设计稿的分批交付意味着
# 不能一次性把 01–10 全开（02 起需要 RAII/异常/GC），但新增一批必须在这里登记。
set(CUPEL_EXAMPLES "01" CACHE STRING "本里程碑应全绿的最简示例编号（逗号分隔前缀，如 01,02）")
add_test(NAME cupel_examples
         COMMAND cupel-docexec --dir=${PROJECT_SOURCE_DIR}/examples --only=${CUPEL_EXAMPLES}
         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cupel_examples PROPERTIES LABELS "examples")

# ——— CI 静态门禁（§18.5）———
# 这些检查原来只挂在 git hook 上，意味着"绕过 hook 提交"就没人管；进 CTest 才是同一套判据。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    foreach(gate IN ITEMS include deps feature_map hygiene)
        add_test(NAME cupel_ci_${gate}
                 COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/ci/check_${gate}.py
                         ${PROJECT_SOURCE_DIR})
        set_tests_properties(cupel_ci_${gate} PROPERTIES LABELS "ci" TIMEOUT 120)
    endforeach()
else()
    message(STATUS "cupel: 未找到 Python3，CI 静态门禁不注册进 CTest（git hook 仍会跑）")
endif()
