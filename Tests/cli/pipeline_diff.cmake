# §12.1 双路一致性门禁：遍历 examples/*.cc2，**凡是走 direct 的**都必须与 AST 路径
# 逐字节同 stdout、同退出码。
#
# 用法（Tests/CMakeLists.txt 里注册）：
#   cmake -DCUPEL=<cupel 可执行文件> -DEXAMPLES=<examples 目录> -P pipeline_diff.cmake
#
# 为什么做成"遍历目录"的用例而不是手工跑一遍：
#   ① 直发子集每扩一块（例如 v0.24 的字符串/插值/println），能走 direct 的示例就变一批；
#      人工挑几个跑，漏掉的那个恰恰是回归最容易发生的地方。
#   ② 覆盖率本身也是可观测产物：本脚本把"direct N/M"打进日志，掉下去看得见。
#
# 判据只有两条（§26.3：快速路径产物的验收是**行为等价**，不是字节相同）：
#   * stdout 逐字节相同；
#   * 退出码相同。
#
# ★ 只匹配 ASCII 片段（`pipeline=direct`）：CMake 的 execute_process 在 Windows 上按控制台
#   代码页解码子进程输出，中文会变乱码——回退原因只计数，不参与比对。
#
# 另外两条防"门禁空转"（vacuous pass）的硬要求：
#   * 至少 1 个示例走 direct，否则整件事等于没验；
#   * 01_hello.cc2 必须走 direct（本里程碑承诺的语料：字符串 + 插值 + println）。

cmake_minimum_required(VERSION 3.30)

if(NOT DEFINED CUPEL OR NOT DEFINED EXAMPLES)
    message(FATAL_ERROR "需要 -DCUPEL=<exe> 与 -DEXAMPLES=<examples 目录>")
endif()

file(GLOB example_files "${EXAMPLES}/*.cc2")
list(SORT example_files)
if(example_files STREQUAL "")
    message(FATAL_ERROR "examples 目录里没有 *.cc2：${EXAMPLES}")
endif()

set(total 0)
set(direct_count 0)
set(mismatch_count 0)
set(fallback_count 0)

foreach(script IN LISTS example_files)
    get_filename_component(name "${script}" NAME)
    math(EXPR total "${total} + 1")

    # 第一步：只编译不执行（--check）就能拿到 pipeline 决定，脚本副作用不参与判路。
    execute_process(COMMAND "${CUPEL}" --check --dump-pipeline "${script}"
                    OUTPUT_VARIABLE probe_out
                    ERROR_VARIABLE probe_err
                    RESULT_VARIABLE probe_rc)

    string(FIND "${probe_err}" "pipeline=direct" is_direct)
    if(is_direct LESS 0)
        math(EXPR fallback_count "${fallback_count} + 1")
        continue()
    endif()
    math(EXPR direct_count "${direct_count} + 1")

    # 强制直发 + 强制 AST 各跑一次：前者确认"没有偷偷回退"，后者是行为基线。
    execute_process(COMMAND "${CUPEL}" --pipeline=direct "${script}"
                    OUTPUT_VARIABLE d_out
                    ERROR_VARIABLE d_err
                    RESULT_VARIABLE d_rc)
    execute_process(COMMAND "${CUPEL}" --pipeline=ast "${script}"
                    OUTPUT_VARIABLE a_out
                    ERROR_VARIABLE a_err
                    RESULT_VARIABLE a_rc)

    if(NOT d_rc EQUAL a_rc)
        math(EXPR mismatch_count "${mismatch_count} + 1")
        message(SEND_ERROR
                "${name}: 退出码不一致（direct=${d_rc} ast=${a_rc}）")
        continue()
    endif()
    if(NOT d_out STREQUAL a_out)
        math(EXPR mismatch_count "${mismatch_count} + 1")
        message(SEND_ERROR
                "${name}: stdout 不一致\n--- direct ---\n${d_out}\n--- ast ---\n${a_out}")
        continue()
    endif()

    message(STATUS "${name}: direct == ast（stdout 与退出码一致，rc=${d_rc}）")
endforeach()

message(STATUS "direct 覆盖率：${direct_count}/${total}（回退 ${fallback_count}）")
if(mismatch_count GREATER 0)
    message(FATAL_ERROR "双路一致性失败：${mismatch_count} 个文件 stdout/退出码不一致")
endif()
if(direct_count EQUAL 0)
    message(FATAL_ERROR "没有任何示例走 direct：门禁会空转，必须修好直发器或示例")
endif()
list(FIND example_files "${EXAMPLES}/01_hello.cc2" hello_index)
if(NOT hello_index EQUAL -1)
    execute_process(COMMAND "${CUPEL}" --check --dump-pipeline "${EXAMPLES}/01_hello.cc2"
                    OUTPUT_VARIABLE hello_out
                    ERROR_VARIABLE hello_err
                    RESULT_VARIABLE hello_rc)
    string(FIND "${hello_err}" "pipeline=direct" hello_direct)
    if(hello_direct LESS 0)
        message(FATAL_ERROR "01_hello.cc2 必须走 direct（字符串 + 插值 + println 是已承诺子集）")
    endif()
endif()
message(STATUS "双路一致性门禁通过：${direct_count} 个 direct 示例，0 不一致")
