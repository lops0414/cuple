# §6.10 门禁：在具备 8 个同构大核的机器上验收「8 核 ≥6.5×」。
#
# 为什么只在"具备条件时"判：开发机形态是 6P(SMT) + 8E + 2LP-E，唯一能对照 8 核的
# 组合是 8 个 E 核（实测 3.30×）——那是硬件形态，不是调度器缺陷（已排除调度器与派发）。
# 用户 2026-11-28 裁定：本项转 CI 硬件验收，开发机不再投入。
#
# 因此脚本对"机器不具备条件"给出 **SKIP（退出码 0，不算失败）**，
# 只有"确实有 8 个同构核但加速比不达标"才判红（退出码 1）。
if(NOT DEFINED BENCH)
    message(FATAL_ERROR "需要 -D BENCH=<cupel-bench 可执行文件>")
endif()
if(NOT DEFINED SCRIPTS)
    message(FATAL_ERROR "需要 -D SCRIPTS=<含 indep_8.cc2 的目录>")
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/../../tools/ci/check_thread_scaling.py"
            --bench "${BENCH}" --scripts "${SCRIPTS}" --require 6.5
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err)
message(STATUS "${out}${err}")
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "§6.10 线程扩展性门禁失败（退出码 ${rc}）")
endif()
