# cupel 测试体系（§18）：Tests/Unit 是语言特性的唯一落点，其余目录为辅。
# 每个域一个可执行文件（cupel_unit_<domain>），统一注册进 CTest。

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
