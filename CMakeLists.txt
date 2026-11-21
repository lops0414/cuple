cmake_minimum_required(VERSION 3.30)     # 3.30 起原生支持 import std;（§17.5）

project(cupel VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)            # 关掉 gnu++23，保证 import std 行为一致
set(CMAKE_CXX_MODULE_STD ON)             # 关键：允许并预构建 std 模块
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# —— 构建模式开关（CMakePresets.json 与 CI 唯一入口，见 §17.4 / §21.9）——
set(CUPEL_SANITIZE "" CACHE STRING
    "Sanitizer 组合：空 / address / address,undefined / thread（须显式指定，基准构建必须为空）")
set_property(CACHE CUPEL_SANITIZE PROPERTY STRINGS "" address address,undefined thread)
option(CUPEL_COVERAGE "覆盖率插桩（仅 GCC/Clang 支持）" OFF)
option(CUPEL_WERROR "把警告当错误（CI 预设开启）" OFF)
option(CUPEL_LTO "链接期优化（release 预设开启）" OFF)

# 全项目统一警告与硬化（§17.4）
add_library(cupel_flags INTERFACE)
target_compile_options(cupel_flags INTERFACE
    $<$<CXX_COMPILER_ID:MSVC>:/W4 /permissive- /utf-8 /EHsc /Zc:preprocessor /Zc:__cplusplus>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic -Werror=return-type>)

if(MSVC)
    target_compile_definitions(cupel_flags INTERFACE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    if(CUPEL_WERROR)
        target_compile_options(cupel_flags INTERFACE /WX)
    endif()
else()
    if(CUPEL_WERROR)
        target_compile_options(cupel_flags INTERFACE -Werror)
    endif()
endif()

# —— Sanitizer / 覆盖率：全局生效（模块目标也必须被插桩，故用目录级选项）——
# 注意：MSVC 只实现 ASan，没有 UBSan / TSan。这里不做"静默降级"，
# 而是明确报错并指向 Clang，避免出现"以为跑了 tsan 其实什么都没测"的假绿灯（§21.8）。
if(CUPEL_SANITIZE)
    string(TOLOWER "${CUPEL_SANITIZE}" _cupel_san)
    if(MSVC)
        if(_cupel_san MATCHES "thread")
            message(FATAL_ERROR
                "CUPEL_SANITIZE=thread 在 MSVC 上不可用（MSVC 未实现 TSan）。"
                "请用 Clang/GCC 配置 tsan 预设，见 §21.9。")
        endif()
        if(_cupel_san MATCHES "undefined")
            message(FATAL_ERROR
                "CUPEL_SANITIZE 含 undefined，但 MSVC 未实现 UBSan。"
                "请去掉 undefined 或用 Clang/GCC，见 §21.8 诚实边界。")
        endif()
        add_compile_options(/fsanitize=address /Zi)
        add_link_options(/fsanitize=address)
        # ASan 运行库必须能被 Windows 加载器找到；否则缺 PATH 时会弹系统错误框。
        # 把 DLL 复制到各可执行文件目录（优先于 PATH 搜索），从根上避免弹窗。
        get_filename_component(_cupel_cl_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
        set(_cupel_asan_dll "${_cupel_cl_dir}/clang_rt.asan_dynamic-x86_64.dll")
        if(EXISTS "${_cupel_asan_dll}")
            file(GLOB _cupel_crt_candidates
                 "${_cupel_cl_dir}/../../../../../../Redist/MSVC/*/debug_nonredist/x64/Microsoft.VC*.DebugCRT/vcruntime140d.dll")
            list(SORT _cupel_crt_candidates)
            set(_cupel_crt_dir "")
            if(_cupel_crt_candidates)
                list(GET _cupel_crt_candidates -1 _cupel_crt_probe)
                get_filename_component(_cupel_crt_dir "${_cupel_crt_probe}" DIRECTORY)
            endif()
            set(_cupel_asan_dests
                "${CMAKE_BINARY_DIR}" "${CMAKE_BINARY_DIR}/tools"
                "${CMAKE_BINARY_DIR}/Tests/Unit" "${CMAKE_BINARY_DIR}/examples")
            add_custom_target(cupel_asan_runtime ALL
                COMMAND ${CMAKE_COMMAND}
                        "-DASAN_DLL=${_cupel_asan_dll}"
                        "-DCRT_DIR=${_cupel_crt_dir}"
                        "-DDESTS=${_cupel_asan_dests}"
                        -P "${CMAKE_SOURCE_DIR}/tools/ci/copy_asan_runtime.cmake"
                COMMENT "copy ASan + debug CRT next to executables")
        else()
            message(WARNING
                "找不到 ASan 运行库：${_cupel_asan_dll}；"
                "测试前必须 dot-source tools/ci/sanitizer_env.ps1。")
        endif()
    else()
        add_compile_options(-fsanitize=${_cupel_san} -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=${_cupel_san})
    endif()
    message(STATUS "cupel: sanitizer = ${_cupel_san}")
endif()

if(CUPEL_COVERAGE)
    if(MSVC)
        message(FATAL_ERROR "CUPEL_COVERAGE 需要 GCC/Clang 的 --coverage，MSVC 不支持（见 §21.9）。")
    endif()
    add_compile_options(--coverage -O0 -g)
    add_link_options(--coverage)
endif()

if(CUPEL_LTO)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    # MSVC 的 IPO 走 /GL + /LTCG，体积/时间代价大，仅在 release 预设启用
endif()

# 线程库（宿主侧 rs 不需要，但工具与测试要）
find_package(Threads REQUIRED)

enable_testing()

add_subdirectory(modules)
add_subdirectory(src)
add_subdirectory(tools)
add_subdirectory(examples)
add_subdirectory(Tests)
