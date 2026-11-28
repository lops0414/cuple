# cupel CLI 退出码契约（§24.1）——指南 13 章把这些码当成 shell 判据来教，
# 所以"码"本身也要有门禁：码一漂，文档就从教程变成谎言。
#
# 用法（Tests/CMakeLists.txt 里注册）：
#   cmake -DCUPEL=<cupel 可执行文件> -DCLI=<本目录> -P cli_exit_codes.cmake
#
# 校验三件事：
#   ① 退出码（0 成功 / 1 运行时错误 / 2 用法错误 / 65 编译期诊断）；
#   ② stdout 只放脚本输出（工具自己说的话全在 stderr）；
#   ③ stderr 里有该有的关键句（不是逐字节比对：诊断文案允许调整）。
#
# ★ STDERR_HAS 只用**纯 ASCII** 片段（错误码、选项名、`[cupel]` 前缀）。
#   原因不在文案：CMake 的 execute_process 在 Windows 上会按"控制台代码页"解码子进程输出，
#   再转成 UTF-8，于是子进程（MSVC /utf-8 编出的 UTF-8 中文）在 err 变量里已经变成乱码。
#   拿中文子串去比必然不命中——这是工具链的限制，不是被检查的行为。
#
# 为什么用 CMake 脚本而不是 CTest 属性：CTest 只能判"过/不过"，
# 判不了"具体是哪个码"，而这里要的正是精确的码（§18.7.10 同理：不靠文本匹配判成败）。

cmake_minimum_required(VERSION 3.30)

if(NOT DEFINED CUPEL OR NOT DEFINED CLI)
    message(FATAL_ERROR "需要 -DCUPEL=<exe> 与 -DCLI=<目录>")
endif()

set(checks 0)
set(failures 0)

# cli_expect(<名字> <期望退出码>
#            [STDOUT <stdout 精确内容>]     # 去掉尾部换行后逐字符比对
#            [STDERR_HAS <stderr 必含的 ASCII 片段>]
#            CMD <参数...>)
function(cli_expect name want_code)
    cmake_parse_arguments(P "" "STDOUT;STDERR_HAS" "CMD" ${ARGN})
    execute_process(COMMAND "${CUPEL}" ${P_CMD}
                    OUTPUT_VARIABLE out
                    ERROR_VARIABLE err
                    RESULT_VARIABLE rc
                    WORKING_DIRECTORY "${CLI}")

    set(problem "")
    if(NOT rc EQUAL want_code)
        string(APPEND problem " 退出码 ${rc}（期望 ${want_code}）;")
    endif()
    if(DEFINED P_STDOUT)
        string(REGEX REPLACE "\r?\n+$" "" got "${out}")
        string(REGEX REPLACE "\r?\n+$" "" want "${P_STDOUT}")
        if(NOT got STREQUAL want)
            string(APPEND problem " stdout=\"${got}\"（期望 \"${want}\"）;")
        endif()
    endif()
    if(DEFINED P_STDERR_HAS)
        string(FIND "${err}" "${P_STDERR_HAS}" at)
        if(at EQUAL -1)
            string(APPEND problem " stderr 里没有 \"${P_STDERR_HAS}\";")
        endif()
    endif()

    math(EXPR n "${checks} + 1")
    set(checks ${n} PARENT_SCOPE)

    if(problem STREQUAL "")
        message(STATUS "  ✓ ${name}")
        return()
    endif()
    message(SEND_ERROR "  ✗ ${name}:${problem}")
    math(EXPR f "${failures} + 1")
    set(failures ${f} PARENT_SCOPE)
endfunction()

# ① 正常跑：退出码 0，stdout 就是程序输出本身
cli_expect("run ok.cc2" 0 STDOUT "cli ok\n" CMD ok.cc2)
# ② --stats：统计走 stderr，stdout 仍然只有程序输出（管道才不用过滤）
cli_expect("run --stats" 0 STDOUT "cli ok\n" STDERR_HAS "[cupel]" CMD ok.cc2 --stats)
# ③ --check：只检查不执行 → stdout 必须为空（去掉尾换行后是空串）
cli_expect("--check" 0 STDOUT "" STDERR_HAS "wasm" CMD --check ok.cc2)
# ③b --opt：常量折叠后行为不变
cli_expect("--opt" 0 STDOUT "cli ok\n" CMD ok.cc2 --opt)
# ③c --opt-stats：折叠次数走 stderr，stdout 仍只有程序输出
cli_expect("--opt-stats" 0 STDOUT "cli ok\n" STDERR_HAS "opt folds" CMD ok.cc2 --opt-stats)
# ④ 语法错：编译期诊断 = 65
cli_expect("语法错" 65 STDERR_HAS "E_SYN_" CMD syntax_error.cc2)
# ⑤ 运行时 trap：= 1（不是 65——编译是过的）
cli_expect("运行时 trap" 1 STDERR_HAS "E_RT_0401" CMD runtime_error.cc2)
# ⑥ 指令预算耗尽：= 1，且带上错误码（--max-steps 的作用必须看得见）
cli_expect("--max-steps=1" 1 STDERR_HAS "E_RT_0400" CMD ok.cc2 --max-steps=1)
# ⑦ 无参数：**直接进 REPL**（§24.1）。管道喂一行脚本 + :quit，必须正常执行并退出 0。
file(WRITE "${OUT}/_noarg_in.txt" "std::println(\"noarg ok\");
:quit
")
execute_process(COMMAND "${CUPEL}" INPUT_FILE "${OUT}/_noarg_in.txt"
                OUTPUT_VARIABLE _noarg_out ERROR_VARIABLE _noarg_err RESULT_VARIABLE _noarg_rc)
if(NOT _noarg_rc EQUAL 0)
    message(FATAL_ERROR "无参数 → REPL: 退出码 ${_noarg_rc}，期望 0")
elseif(NOT _noarg_out MATCHES "noarg ok")
    message(FATAL_ERROR "无参数 → REPL: stdout 里没有脚本输出：${_noarg_out}")
endif()
# ⑧ 用法错误：垃圾数字不再抛异常，走 2
cli_expect("--max-steps=abc" 2 STDERR_HAS "--max-steps" CMD ok.cc2 --max-steps=abc)
cli_expect("--max-steps=0" 2 STDERR_HAS "--max-steps" CMD ok.cc2 --max-steps=0)
cli_expect("未知选项" 2 STDERR_HAS "--nope" CMD ok.cc2 --nope)
# ⑨ main(args)：脚本路径之后的非选项参数注入 argv
cli_expect("main(args)" 0 STDOUT "argc=2\n[one]\n[two]\n" CMD argv.cc2 one two)

# ⑩ cupelc -O1：优化档位必须可观察（产物更小）
# 两侧都钉在 `--pipeline=ast` 上：本条量的是"折叠/内联让产物变小"，不是"直发 vs AST"
# （§12.1 明确允许两条前端的产物不同；v0.24 起这段脚本已能被单遍直发接手，不钉住的话
# O0 是直发产物、O1 是 AST 产物，尺寸对比就变成两条前端比大小了）。
if(DEFINED CUPELC AND DEFINED OUT)
    file(WRITE "${OUT}/_cupelc_opt.cc2"
         "import std;\nmain: () -> int = {\n    x := 7;\n    a := x + 0;\n    std::println(\"(a)$\");\n    return 0;\n}\n")
    execute_process(COMMAND "${CUPELC}" "${OUT}/_cupelc_opt.cc2" --pipeline=ast
                            -o "${OUT}/_cupelc_o0.wasm"
                    RESULT_VARIABLE rc0 OUTPUT_QUIET ERROR_QUIET)
    execute_process(COMMAND "${CUPELC}" "${OUT}/_cupelc_opt.cc2" -O1 --pipeline=ast
                            -o "${OUT}/_cupelc_o1.wasm"
                    RESULT_VARIABLE rc1 OUTPUT_QUIET ERROR_QUIET)
    math(EXPR n "${checks} + 1")
    set(checks ${n})
    if(NOT rc0 EQUAL 0 OR NOT rc1 EQUAL 0)
        message(SEND_ERROR "  ✗ cupelc -O1: 编译失败（${rc0}/${rc1}）")
        math(EXPR f "${failures} + 1")
        set(failures ${f})
    else()
        file(SIZE "${OUT}/_cupelc_o0.wasm" size0)
        file(SIZE "${OUT}/_cupelc_o1.wasm" size1)
        if(NOT size1 LESS size0)
            message(SEND_ERROR "  ✗ cupelc -O1: O1=${size1} 不小于 O0=${size0}")
            math(EXPR f "${failures} + 1")
            set(failures ${f})
        else()
            message(STATUS "  ✓ cupelc -O1（${size0} -> ${size1}）")
        endif()
    endif()
    file(REMOVE "${OUT}/_cupelc_opt.cc2" "${OUT}/_cupelc_o0.wasm" "${OUT}/_cupelc_o1.wasm")
endif()

# ⑪ cupelc --cache：同源码第二次应命中缓存且产物一致
if(DEFINED CUPELC AND DEFINED OUT)
    file(WRITE "${OUT}/_cupelc_cache.cc2"
         "import std;\nmain: () -> int = { std::println(\"cache ok\"); return 0; }\n")
    execute_process(COMMAND "${CUPELC}" "${OUT}/_cupelc_cache.cc2" --cache=${OUT}/_cupelc_cache -o "${OUT}/_cupelc_c0.wasm"
                    RESULT_VARIABLE cc0 OUTPUT_VARIABLE co0 ERROR_QUIET)
    execute_process(COMMAND "${CUPELC}" "${OUT}/_cupelc_cache.cc2" --cache=${OUT}/_cupelc_cache -o "${OUT}/_cupelc_c1.wasm"
                    RESULT_VARIABLE cc1 OUTPUT_VARIABLE co1 ERROR_QUIET)
    math(EXPR n "${checks} + 1")
    set(checks ${n})
    if(NOT cc0 EQUAL 0 OR NOT cc1 EQUAL 0)
        message(SEND_ERROR "  ✗ cupelc --cache: 编译失败（${cc0}/${cc1}）")
        math(EXPR f "${failures} + 1")
        set(failures ${f})
    elseif(NOT co1 MATCHES "cache.*hit")
        message(SEND_ERROR "  ✗ cupelc --cache: 第二次未命中（${co1}）")
        math(EXPR f "${failures} + 1")
        set(failures ${f})
    else()
        file(SIZE "${OUT}/_cupelc_c0.wasm" cs0)
        file(SIZE "${OUT}/_cupelc_c1.wasm" cs1)
        if(NOT cs0 EQUAL cs1)
            message(SEND_ERROR "  ✗ cupelc --cache: 产物大小不一致 ${cs0}/${cs1}")
            math(EXPR f "${failures} + 1")
            set(failures ${f})
        else()
            message(STATUS "  ✓ cupelc --cache（${cs0} 字节）")
        endif()
    endif()
    file(REMOVE "${OUT}/_cupelc_cache.cc2" "${OUT}/_cupelc_c0.wasm" "${OUT}/_cupelc_c1.wasm")
    file(REMOVE_RECURSE "${OUT}/_cupelc_cache")
endif()

# ⑫ cupel --repl：从 stdin 逐行执行（基础 REPL）
if(DEFINED CUPEL AND DEFINED OUT)
    file(WRITE "${OUT}/_repl_in.txt" "std::println(\"repl ok\");\n:quit\n")
    execute_process(COMMAND "${CUPEL}" --repl
                    INPUT_FILE "${OUT}/_repl_in.txt"
                    OUTPUT_VARIABLE ro
                    ERROR_VARIABLE re
                    RESULT_VARIABLE rr)
    math(EXPR n "${checks} + 1")
    set(checks ${n})
    string(REGEX REPLACE "\r?\n+$" "" ro_trim "${ro}")
    if(NOT rr EQUAL 0 OR NOT ro_trim STREQUAL "repl ok")
        message(SEND_ERROR "  ✗ cupel --repl: rc=${rr} out=\"${ro}\" err=\"${re}\"")
        math(EXPR f "${failures} + 1")
        set(failures ${f})
    else()
        message(STATUS "  ✓ cupel --repl")
    endif()
    file(REMOVE "${OUT}/_repl_in.txt")
endif()

# ⑬ cupelc 多模块（§8 / TODO §24 "cupelc 模块编译/链接"）：
#   a) 两文件 `--run` 必须真的跑出正确输出（运行时链接，不是"编译通过"）；
#   b) 产物链路 `--export-all` → 编译依赖方 → `--link` 三件套都能走通。
if(DEFINED CUPELC AND DEFINED OUT)
    file(WRITE "${OUT}/linkcli_math.cc2"
         "module linkcli_math;
import std;\n\nadd: (a: int, b: int) -> int = {\n    return a + b;\n}\n\nmul: (a: int, b: int) -> int = {\n    return a * b;\n}\n")
    file(WRITE "${OUT}/linkcli_app.cc2"
         "module linkcli_app;
import std;\nimport linkcli_math;\n\nmain: () -> int = {\n    std::println(\"add = {}\", linkcli_math::add(2, 3));\n    std::println(\"mul = {}\", linkcli_math::mul(4, 5));\n    return 0;\n}\n")
    math(EXPR n "${checks} + 1")
    set(checks ${n})
    execute_process(COMMAND "${CUPELC}" "${OUT}/linkcli_app.cc2" "${OUT}/linkcli_math.cc2" --run
                    OUTPUT_VARIABLE lo ERROR_VARIABLE le RESULT_VARIABLE lrc)
    if(NOT lrc EQUAL 0 OR NOT lo MATCHES "add = 5" OR NOT lo MATCHES "mul = 20")
        message(SEND_ERROR "  ✗ cupelc 多模块 --run: rc=${lrc} out=\"${lo}\" err=${le}")
        math(EXPR f "${failures} + 1")
        set(failures ${f})
    else()
        message(STATUS "  ✓ cupelc 多模块 --run（add=5 mul=20）")
    endif()

    # b) 文件化链路：模块单独编（--export-all）→ 依赖方带着 .wasm 编 → --link 校验。
    math(EXPR n "${checks} + 1")
    set(checks ${n})
    execute_process(COMMAND "${CUPELC}" "${OUT}/linkcli_math.cc2" --export-all
                            -o "${OUT}/linkcli_math.wasm"
                    RESULT_VARIABLE mrc OUTPUT_QUIET ERROR_VARIABLE me)
    execute_process(COMMAND "${CUPELC}" "${OUT}/linkcli_app.cc2" "${OUT}/linkcli_math.wasm"
                            -o "${OUT}/linkcli_app.wasm"
                    RESULT_VARIABLE arc OUTPUT_QUIET ERROR_VARIABLE ae)
    execute_process(COMMAND "${CUPELC}" --link "${OUT}/linkcli_app.wasm" "${OUT}/linkcli_math.wasm"
                    RESULT_VARIABLE krc OUTPUT_VARIABLE ko ERROR_VARIABLE ke)
    if(NOT mrc EQUAL 0 OR NOT arc EQUAL 0 OR NOT krc EQUAL 0)
        message(SEND_ERROR "  ✗ cupelc 模块产物链路: ${mrc}/${arc}/${krc}; ${me}${ae}${ke}")
        math(EXPR f "${failures} + 1")
        set(failures ${f})
    else()
        message(STATUS "  ✓ cupelc 模块产物链路（--export-all → 依赖方 → --link）")
    endif()
    file(REMOVE "${OUT}/linkcli_math.cc2" "${OUT}/linkcli_app.cc2"
                "${OUT}/linkcli_math.wasm" "${OUT}/linkcli_app.wasm")
endif()

if(failures GREATER 0)
    message(FATAL_ERROR "CLI 契约：${checks} 项里 ${failures} 项不符")
endif()
message(STATUS "CLI 契约：${checks}/${checks} 通过（退出码 0/1/2/65）")
