# cupel 工具集（§17.1：cupelc / cupel / cupel-wat / cupel-golden 各自独立 target）

# 编译器：源码 → 标准 wasm（多模块时还要做运行时链接，因此也要 cupel_host）
add_executable(cupelc cupelc.cpp)
target_link_libraries(cupelc PRIVATE cupel_driver cupel_host cupel_flags)

# 运行器：编译 + 内置 VM 执行
add_executable(cupel cupel.cpp)
target_link_libraries(cupel PRIVATE cupel_driver cupel_flags)

# 反汇编器：wasm → wat
add_executable(cupel-wat cupel-wat.cpp)
target_link_libraries(cupel-wat PRIVATE cupel_driver cupel_flags)

# wasm 规范测试（.wast）最小驱动：文本子集 → wasm 字节 → decode/validate/Vm。
# 只报告 pass/fail/skip，不改解释器；驱动不支持的语法一律计 skip。
add_executable(cupel-wast cupel-wast.cpp)
target_link_libraries(cupel-wast PRIVATE cupel_driver cupel_wast_driver cupel_wast_malformed
                                       cupel_flags)

# 快照工具：Tests/Golden 的 token/AST/wat 文本比对
add_executable(cupel-golden cupel-golden.cpp)
target_link_libraries(cupel-golden PRIVATE cupel_driver cupel_flags)

# 基准工具在 v0.1 只做冒烟（§19 的完整套件随 GC/JIT 里程碑接入）
add_executable(cupel-bench cupel-bench.cpp)
add_executable(interop-bench interop-bench.cpp)
target_link_libraries(interop-bench PRIVATE cupel_driver cupel_interop cupel_flags)
target_link_libraries(cupel-bench PRIVATE cupel_driver cupel_flags)
if(WIN32)
    target_link_libraries(cupel-bench PRIVATE psapi)
endif()

# 文档示例门禁（§20.3）：docs 下 ```cpp2 run 代码块必须能编译、能运行、输出与期望一致
add_executable(cupel-doccheck doccheck.cpp)
target_link_libraries(cupel-doccheck PRIVATE cupel_driver cupel_flags)

# 示例语料门禁（§25.3 门禁 1+2）：examples/*.cc2 必须能跑，输出与头注释逐行一致
add_executable(cupel-docexec docexec.cpp)
# 还要 interop：--host=host_demo 时工具自己搭一份示例宿主注册表（见 docexec.cpp 顶部说明）
target_link_libraries(cupel-docexec PRIVATE cupel_driver cupel_interop cupel_flags)
