# Unit 测试按 modules/ 的功能域镜像分组（§18.1：每个语法特性必备一个用例落点）

cupel_add_unit_test(cupel_unit_core
    core/leb128_test.cpp
)

cupel_add_unit_test(cupel_unit_syntax
    syntax/lex_number_test.cpp
    syntax/lex_punctuator_test.cpp
    syntax/lex_string_test.cpp
    syntax/parser_decl_test.cpp
    syntax/pratt_precedence_test.cpp
    syntax/coro_arena_test.cpp
    syntax/deep_nesting_test.cpp
    syntax/token_stream_rewind_test.cpp
    syntax/parse_function_test.cpp
    syntax/parse_control_flow_test.cpp
    syntax/parse_unsafe_test.cpp
    syntax/parse_error_recovery_test.cpp
    syntax/parse_interp_string_test.cpp
)

cupel_add_unit_test(cupel_unit_wasm
    wasm/binary_section_test.cpp
    wasm/binary_instr_test.cpp
    wasm/validate_stack_test.cpp
    wasm/module_roundtrip_test.cpp
    wasm/eh_test.cpp
)

cupel_add_unit_test(cupel_unit_rt
    rt/heap_test.cpp
    rt/memory_test.cpp
    rt/wast_test.cpp
)
# wast 驱动的解析层是模块 `cupel.wast.driver`（`tools/` 禁止 include，所以共用逻辑只能做成模块）。
# `assert_malformed` 的判定策略在 `cupel.wast.malformed`，单测直接吃它（不是复制一份策略）。
target_link_libraries(cupel_unit_rt PRIVATE cupel_wast_driver cupel_wast_malformed)

cupel_add_unit_test(cupel_unit_sema
    sema/scope_test.cpp
    sema/type_test.cpp
)

cupel_add_unit_test(cupel_unit_lower
    lower/control_flow_test.cpp
    lower/print_lower_test.cpp
)

cupel_add_unit_test(cupel_unit_interp
    interp/arith_test.cpp
    interp/control_test.cpp
    interp/call_test.cpp
    interp/e2e_test.cpp
    interp/table_test.cpp
    interp/eh_test.cpp
    interp/futex_test.cpp
)

cupel_add_unit_test(cupel_unit_lang
    lang/exception_test.cpp
    lang/interface_test.cpp
    lang/container_test.cpp
    lang/net_test.cpp
    lang/gc_test.cpp
    lang/thread_test.cpp
    lang/scheduler_test.cpp
    lang/worker_pool_test.cpp
    lang/chan_test.cpp
    lang/interop_test.cpp
    lang/loop_test.cpp
    lang/operator_test.cpp
    lang/func_test.cpp
    lang/generics_test.cpp
    lang/driver_diff_test.cpp
)

cupel_add_unit_test(cupel_unit_host
    host/vm_test.cpp
)

# 测试设施自测（§18.7.8）：不是语言特性测试，测的是"断言失败会不会把 CI 挂死"。
cupel_add_unit_test(cupel_unit_harness
    harness/fatal_trap_test.cpp
    harness/exit_code_test.cpp
)
