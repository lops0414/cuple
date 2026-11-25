# cupel-bench 冒烟：每个基准脚本编译+跑 1 次，必须退出 0 且输出 steps 字段。
if(NOT DEFINED BENCH OR NOT DEFINED BENCH_DIR)
    message(FATAL_ERROR "需要 -DBENCH=... -DBENCH_DIR=...")
endif()

set(scripts fib method_call binary_trees thread_scaling thread_scaling_independent thread_alloc_scaling gc_stress stw_park)
foreach(name IN LISTS scripts)
    execute_process(
        COMMAND "${BENCH}" "${BENCH_DIR}/${name}.cc2" --iterations=1 --json
        RESULT_VARIABLE rc
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err
        TIMEOUT 120)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "bench ${name} 退出码 ${rc}\nstdout: ${out}\nstderr: ${err}")
    endif()
    string(FIND "${out}" "\"steps\"" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "bench ${name} 输出缺少 steps 字段：${out}")
    endif()
    string(FIND "${out}" "\"rss_kb\"" rss)
    if(rss EQUAL -1)
        message(FATAL_ERROR "bench ${name} 输出缺少 rss_kb 字段：${out}")
    endif()
    message(STATUS "  ✓ bench ${name}")
endforeach()
message(STATUS "bench 冒烟：${scripts} 全部通过")