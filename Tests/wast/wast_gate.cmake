# wasm 规范一致性门禁（§16.3）：20 个核心 .wast 必须 **0 失败**。
#
# 语料 `ref/wasm-spec/` 是 gitignored 的施工参照（不随仓库分发），所以这个门禁
# 只在**语料存在时**注册（见 Tests/CMakeLists.txt 的 if(EXISTS)）——CI 上没有语料，
# 不能因此判红；本地/带语料的环境则用它把"20 个核心文件 0 失败"这件事**锁住**。
#
# 判据只看 `合计` 那一行的第三列（失败数）必须为 0；跳过数不参与判定
# （330+ 条跳过是驱动明确不支持的语法，如多值 block / assert_malformed）。
if(NOT DEFINED WAST)
    message(FATAL_ERROR "需要 -DWAST=<cupel-wast 可执行文件>")
endif()
if(NOT DEFINED WAST_DIR)
    message(FATAL_ERROR "需要 -DWAST_DIR=<core 目录>")
endif()

set(core_files i32,i64,f32,f64,block,br,br_if,loop,if,call,local_get,local_set,local_tee,global,memory,select,nop,unreachable,return,func)
execute_process(
    COMMAND "${WAST}" "--dir=${WAST_DIR}" "--files=${core_files}" --max-failures=200
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    TIMEOUT 600)

# 输出里同时有 stdout（文件表/合计）与 stderr（默认子集提示），拼起来找合计行。
set(all "${out}\n${err}")
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "cupel-wast 退出码 ${rc}\n${all}")
endif()

# 优先解析**纯 ASCII** 的机读行 `TOTAL pass=N fail=N skip=N`。
# 为什么不用中文"合计"行：CMake 捕获子进程输出时按控制台码页转码（Windows GBK 下 UTF-8 中文会被打散），
# 门禁于是报"找不到合计行"——那是解析不可靠，不是真的失败。
string(REGEX MATCH "TOTAL pass=([0-9]+) fail=([0-9]+) skip=([0-9]+)" _m "${all}")
if(NOT _m)
    message(FATAL_ERROR "cupel-wast 输出里找不到合计行：\n${all}")
endif()
set(pass "${CMAKE_MATCH_1}")
set(fail "${CMAKE_MATCH_2}")
set(skip "${CMAKE_MATCH_3}")
message(STATUS "wast 20 核心文件：通过 ${pass}，失败 ${fail}，跳过 ${skip}")
if(NOT fail EQUAL 0)
    message(FATAL_ERROR "wast 核心文件出现 ${fail} 条失败（必须为 0）：\n${all}")
endif()
