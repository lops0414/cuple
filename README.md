# Cupel

Cupel 是一门 **cpp2 风格**的系统级语言：语法以 [Cppfront](https://github.com/hsutter/cppfront) 为准，
编译器用 **C++23 模块**实现（`import std;`、无宏），后端产出标准 **WebAssembly**（Core 2.0 + EH），
内置解释器可直接运行 `.cc2` 脚本。

```cpp2
main: () -> int = {
    names := std::vector<std::string>{"a", "b"};
    for names do (n) { std::println("hello, (n)$"); }
    return 0;
}
```

## 快速开始

```powershell
# 构建（Ninja + MSVC；首次配置需要可用的 cl.exe 与 ninja）
cmake --preset dev
cmake --build build

# 运行示例
.\build\tools\cupel.exe examples\13_v020_syntax.cc2

# 单文件编译到 wasm
.\build\tools\cupelc.exe examples\13_v020_syntax.cc2 -o out.wasm --stats
```

## 门禁（提交前必跑）

```powershell
cmake --build build                # 全部目标
ctest --test-dir build             # 27 项（含 9 项 CI 静态审计）
python tools\ci\check_feature_map.py .   # 特性账本：声明用例数 <= 实际、示例回链
ctest --preset asan                # ASan + CUPEL_GC_STRESS=1
```

## 目录

| 路径 | 内容 |
|---|---|
| `modules/` | 编译器与运行时（词法/语法/语义/降级/编码/校验、解释器、GC、互操作）|
| `tools/` | `cupel`（运行器）、`cupelc`（编译器）、`cupel-wat`、`cupel-golden`、`cupel-bench`、`interop-bench` 等 |
| `examples/` | 16 个可运行示例（每个都带逐字节期望输出，是示例门禁的输入）|
| `Tests/` | 单元测试 + `feature_map.tsv`（特性账本：489 条特性 / 735 个用例）|
| `docs/` | 用户指南（`guide/`）、参考（`reference/`）、实现说明（`internals/`）|
| `ref/` | 只读参照：cppfront 文档与 wasm 规范 |
| `draft/` | 设计初稿（**只由用户修订**，agent 不得改动）|

## 文档入口

- 语言与用法：[`docs/guide/README.md`](docs/guide/README.md)（16 章，从安装到性能调优）
- 语法参考：[`docs/reference/grammar.md`](docs/reference/grammar.md)
- cppfront 覆盖对照：[`docs/reference/cppfront-coverage.md`](docs/reference/cppfront-coverage.md)
- 标准库成员索引：[`docs/reference/stdlib-index.md`](docs/reference/stdlib-index.md)
- 错误码：[`docs/reference/errors.md`](docs/reference/errors.md)
- 与 C++ / cppfront 的差异：[`docs/deviations.md`](docs/deviations.md)
- 实现说明：[`docs/internals/`](docs/internals/)（架构、GC、调度器、性能、测试）

## 当前状态（v0.1.0）

- 主构建与 ASan 预设均 **25/25** 通过；
- 特性账本 489 条 / 735 用例全部有归属；
- **2 条 FAIL 仍未清零**（详见 `TODO.md` 的 FAIL 区）：
  - **F4 真 M:N 调度器**：执行体迁移与抢占未实现、TSan 仅 Linux 可跑、8 核 ≥6.5× 在本机异构核未达标；
  - **F5 快速路径**：单遍直发（跳过 AST）未实现，编译时间预算 -O1 120 ms 未达标（当前 ~150–170 ms）。
- 互操作调用开销已从 241.9 ns/op 降到 **68.1 ns/op**，但 §9.8 预算（<10/<25 ns）仍未达标。

这些数字与证据都在 `docs/internals/performance.md` 与 `docs/deviations.md` 里，可复现。
