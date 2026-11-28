# cupel 测试体系（§18）：Tests/Unit 是语言特性的唯一落点，其余目录为辅。
# 每个域一个可执行文件（cupel_unit_<domain>），统一注册进 CTest。

# 测试基础设施（§18.7）：只被测试链接。
#   cupel.test       —— 用例注册/过滤/断言宏（失败即致命，fail-fast 到 exit 3）
#   cupel.test.child —— 子进程夹具（自测用）
# 致命路径本身住在 cupel.core.fatal（产品侧也要用它：编译器崩了同样不许弹框）。
add_library(cupel_test_module ${PROJECT_SOURCE_DIR}/modules/anchor.cpp)
target_sources(cupel_test_module PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/support/cupel.test.child.cppm
    ${CMAKE_CURRENT_SOURCE_DIR}/support/cupel.test.cppm)
target_link_libraries(cupel_test_module PUBLIC cupel_flags cupel_core)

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
    cupel_interop
    cupel_host
)

function(cupel_add_unit_test target)
    add_executable(${target} $<TARGET_OBJECTS:cupel_unit_main> ${ARGN})
    target_include_directories(${target} PRIVATE ${PROJECT_SOURCE_DIR}/Tests/Unit)
    target_link_libraries(${target} PRIVATE cupel_unit_libs)
    add_test(NAME ${target} COMMAND ${target})
    # 最后一道防线（§18.7.10）：模态框的表现是"挂死"而不是"失败"，容器里挂死比失败难查十倍。
    # 1800s 而不是 900s：`cupel_unit_lang` 正常 100–150s，但它含线程/GC 压力用例，
    # 在**同机并发构建**时会被拖到 700s 以上。900s 曾导致假超时（单跑 688 用例全绿）。
    # 宽到 1800s 既不会放过真挂起（真挂起是无限等，不是慢），也不会误报。
    set_tests_properties(${target} PROPERTIES TIMEOUT 1800)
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

# 示例语料（§25.3 门禁 1+2）：examples/*.cc2 必须能跑，且输出与文件头注释逐行一致。
# CUPEL_EXAMPLES 是"本里程碑承诺全绿的示例编号前缀"清单——设计稿的分批交付意味着
# 不能一次性把 01–12 全开，但新增一批必须在这里登记。
# 10_interop 不在这个清单里：它要用宿主注册表，判据见下面的 cupel_example_10_interop。
# 注意：这里刻意**不用 CACHE 变量**。用 CACHE 的话，第一次 configure 的值会被永久
# 记住，之后把默认值改大（新增一批示例）也不会生效——表现为"示例明明加了却没跑"，
# 而 ctest 还是全绿。默认值只有这一处事实来源，改这里就够。
set(CUPEL_EXAMPLES "01,02,03,04,05,06,07,08,09,11,12,13,14,17")
add_test(NAME cupel_examples
         COMMAND cupel-docexec --dir=${PROJECT_SOURCE_DIR}/examples --only=${CUPEL_EXAMPLES}
         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cupel_examples PROPERTIES LABELS "examples")

# 10_interop 需要宿主注册表：进程内解释器没有，由 docexec 的 --host= 在本进程内
# 绑一份示例宿主（形状见 examples/host/host_demo.cpp，值见 tools/docexec.cpp）。
# 判据仍是同一套「期望输出」逐字节比对——不另开一条"宽松"的校验路径。
add_test(NAME cupel_example_10_interop
         COMMAND cupel-docexec --dir=${PROJECT_SOURCE_DIR}/examples --only=10 --host=host_demo
         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cupel_example_10_interop PROPERTIES LABELS "examples")

# 15_interop_advanced：同一宿主注册表上的组合用法（多参数/bool/常量/字段/多次回调）。
add_test(NAME cupel_example_15_interop
         COMMAND cupel-docexec --dir=${PROJECT_SOURCE_DIR}/examples --only=15 --host=host_demo
         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cupel_example_15_interop PROPERTIES LABELS "examples")

# 真正的宿主程序（§9.2 / §9.5）：编得出来 + 跑得完 + 退出码 0。
# 只判退出码（§18.7.10）：host_demo 在任一环节失败都会返回非 0，不再用文本匹配。
add_test(NAME cupel_host_demo
         COMMAND host_demo ${PROJECT_SOURCE_DIR}/examples/10_interop.cc2
         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cupel_host_demo PROPERTIES LABELS "examples")

# CLI 契约（§24.1）：退出码 0/1/2/65 + "stdout 只有脚本输出"这两件事被指南 13 章
# 当成 shell 判据来教，所以它们本身也得有门禁。判据写在 cli_exit_codes.cmake 里：
# CTest 只能判过/不过，判不了"具体是哪个码"，所以这里退一步用 CMake 脚本自己比对。
add_test(NAME cupel_cli_exit_codes
         COMMAND ${CMAKE_COMMAND}
                 -DCUPEL=$<TARGET_FILE:cupel>
                 -DCUPELC=$<TARGET_FILE:cupelc>
                 -DOUT=${CMAKE_CURRENT_BINARY_DIR}
                 -DCLI=${CMAKE_CURRENT_SOURCE_DIR}/cli
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/cli_exit_codes.cmake
         WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(cupel_cli_exit_codes PROPERTIES LABELS "ci" TIMEOUT 120)

# §6.10 线程扩展性：**只在具备 8 个同构核 + `indep_8.cc2` 时**注册。
# 开发机（6P(SMT)+8E+2LP-E）不满足条件 → 不注册；CI 的 8 大核机器上自动生效。
# 判据见 tools/ci/check_thread_scaling.py（机器不具备条件时 SKIP 而非失败）。
if(EXISTS ${PROJECT_SOURCE_DIR}/build/perfrun/indep_8.cc2)
    add_test(NAME cupel_thread_scaling
             COMMAND ${CMAKE_COMMAND}
                     -DBENCH=$<TARGET_FILE:cupel-bench>
                     -DSCRIPTS=${PROJECT_SOURCE_DIR}/build/perfrun
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/bench/thread_scaling_gate.cmake)
    set_tests_properties(cupel_thread_scaling PROPERTIES LABELS "ci" TIMEOUT 1800)
endif()

# §12.1 双路一致性门禁（FEAT-F5-STR-001）：遍历 examples/*.cc2，凡是走 direct 的示例，
# direct 与 force_ast 的 stdout + 退出码必须逐字节一致。脚本顺手把 direct 覆盖率打进日志，
# 覆盖率的来源只有这里一处（不是手工数）。
add_test(NAME cupel_pipeline_diff
         COMMAND ${CMAKE_COMMAND}
                 -DCUPEL=$<TARGET_FILE:cupel>
                 -DEXAMPLES=${PROJECT_SOURCE_DIR}/examples
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/pipeline_diff.cmake
         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cupel_pipeline_diff PROPERTIES LABELS "ci" TIMEOUT 300)

# §12.1 **全量**门禁（用户 2026-11-28 明确要求：不是"至少一半"，是"必须全量都一致"）：
# 所有 examples/*.cc2 必须走 `pipeline=direct`，且与 AST 路径 stdout/退出码逐字节一致。
# 在清零之前这条是**红的**——它把用户的要求钉成机器判据，`EXPECTED_FALLBACK` 只许变小。
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME cupel_direct_coverage
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tools/ci/check_direct_coverage.py
                     --cupel $<TARGET_FILE:cupel>
                     --examples ${PROJECT_SOURCE_DIR}/examples)
    set_tests_properties(cupel_direct_coverage PROPERTIES LABELS "ci" TIMEOUT 600)
endif()

# §16.3 wasm 规范一致性：20 个核心 .wast 必须 0 失败。
# 语料 ref/wasm-spec 是 gitignored 的施工参照 → 只在存在时注册（CI 上没有语料，不能因此判红）。
if(EXISTS ${PROJECT_SOURCE_DIR}/ref/wasm-spec/test/core)
    add_test(NAME cupel_wast_core
             COMMAND ${CMAKE_COMMAND}
                     -DWAST=$<TARGET_FILE:cupel-wast>
                     -DWAST_DIR=${PROJECT_SOURCE_DIR}/ref/wasm-spec/test/core
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/wast/wast_gate.cmake)
    set_tests_properties(cupel_wast_core PROPERTIES LABELS "ci" TIMEOUT 900)
endif()

# §19 基准冒烟：bench/ 下每个脚本都要能编译+跑，输出 steps（完整指标由 tools/bench 报告）
add_test(NAME cupel_bench_smoke
         COMMAND ${CMAKE_COMMAND}
                 -DBENCH=$<TARGET_FILE:cupel-bench>
                 -DBENCH_DIR=${PROJECT_SOURCE_DIR}/bench
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/bench/bench_smoke.cmake
         WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cupel_bench_smoke PROPERTIES LABELS "ci" TIMEOUT 180)

# ——— CI 静态门禁（§18.5）———
# 这些检查原来只挂在 git hook 上，意味着"绕过 hook 提交"就没人管；进 CTest 才是同一套判据。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    foreach(gate IN ITEMS include deps feature_map hygiene error_codes links)
        add_test(NAME cupel_ci_${gate}
                 COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/ci/check_${gate}.py
                         ${PROJECT_SOURCE_DIR})
        set_tests_properties(cupel_ci_${gate} PROPERTIES LABELS "ci" TIMEOUT 120)
    endforeach()
    # 文档/示例里引用的 FEAT 编号必须在账本里真实存在（悬空引用会让读者按图索骥扑空）
    add_test(NAME cupel_ci_feat_refs
             COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/ci/check_feat_refs.py
                     ${PROJECT_SOURCE_DIR})
    set_tests_properties(cupel_ci_feat_refs PROPERTIES LABELS "ci" TIMEOUT 120)
    # §8 标准库成员索引：docs/reference/stdlib-index.md 必须与 feature_map 的 §8 行一致
    add_test(NAME cupel_ci_stdlib_index
             COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/ci/gen_stdlib_index.py
                     ${PROJECT_SOURCE_DIR} --check)
    set_tests_properties(cupel_ci_stdlib_index PROPERTIES LABELS "ci" TIMEOUT 120)

    # §25.3 门禁 3：examples 头部的特性编号必须登记且 done（示例不是宣传材料）
    add_test(NAME cupel_feature_links
             COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/gate/feature_links.py
                     ${PROJECT_SOURCE_DIR})
    set_tests_properties(cupel_feature_links PROPERTIES LABELS "ci" TIMEOUT 120)
else()
    message(STATUS "cupel: 未找到 Python3，CI 静态门禁不注册进 CTest（git hook 仍会跑）")
endif()
