# examples/ —— 示例语料的构建侧
#
# 01–09 是纯脚本（tools/docexec 进程内解释执行即可）；
# 10_interop 需要宿主注册表，因此这里编出宿主可执行文件 host_demo，
# 由 docexec 的 --host= 参数把它挂到同一个逐字节门禁上。
#
# ⚠ 暂缓（设计稿 §13 v0.5 互操作 v2）：新 10_interop.cc2 与 host_demo.cpp
# 用到的宿主类型构造/方法/字段/回调尚未实现。host_demo 只在开关打开时构建，
# 与 Tests/CMakeLists.txt 的两条 10 号测试保持同一判据（CUPEL_INTEROP_V2）。

if(CUPEL_INTEROP_V2)
    add_executable(host_demo ${CMAKE_CURRENT_SOURCE_DIR}/host/host_demo.cpp)
    target_link_libraries(host_demo PRIVATE cupel_umbrella)
endif()