# ref/ 施工参照基线索引

本目录存放 cupel 编译器/运行时的**唯一权威参照材料**。任何实现细节与本文档冲突时，以本目录内容为准。

| 依赖 | 版本 | 位置 |
|---|---|---|
| cppfront（Cpp2 语法与参考实现） | commit `086c43d`（2026-10-28，main） | `ref/cppfront/` |
| WebAssembly 规范（Core 1.0/2.0/3.0） | commit `d0b2e8d`（2026-11-16，main） | `ref/wasm-spec/` |
| cppfront 官网（已渲染文档） | 2026-11 抓取 | `ref/cppfront-site.html` |

## cppfront 关键文件

| 路径 | 行数 | 用途 |
|---|---|---|
| `source/lex.h` | 2133 | 手写 tokenizer：token 定义、扫描、注释/字符串/数字字面量 |
| `source/parse.h` | 10995 | 手写递归下降 + 优先级爬升 parser（`expression(precedence)`） |
| `source/sema.h` | 2943 | 语义分析：类型检查、move/forward、作用域 |
| `source/to_cpp1.h` | — | AST → Cpp1 代码生成（可类比我们的 AST → wasm lowering） |
| `source/common.h` | — | 公共设施：`id_string`、`source_position`、诊断 |
| `docs/cpp2/*.md` | — | 语言规范文档：declarations / expressions / functions / types / objects / safety 等 |
| `regression-tests/` | — | 语法与语义回归用例（可作为 golden 测试素材） |

## wasm-spec 关键文件

| 路径 | 用途 |
|---|---|
| `document/core/syntax/*.rst` | 抽象语法：types / instructions / modules / values |
| `document/core/binary/*.rst` | **二进制格式（字节码 1:1 依据）**：conventions(LEB128) / types / instructions / modules / values |
| `document/core/valid/*.rst` | 校验规则（类型栈校验，1:1 实现依据） |
| `document/core/exec/*.rst` | 执行语义：numerics / instructions / modules / runtime |
| `document/core/appendix/` | 附录：算法（LEB128、类型匹配）、自定义节、实现限制 |
| `spectec/` | 形式化规范（可机检），用于校验实现是否偏离 |
| `interpreter/` | OCaml 参考解释器——行为不一致时的最终仲裁 |
| `test/core/` | 官方一致性测试（.wast），可直接作为 VM 验收测试 |

## 更新方式

```bash
cd ref/cppfront   && git pull --depth 1 && git log -1 --oneline
cd ref/wasm-spec  && git pull --depth 1 && git log -1 --oneline
```

更新后需同步修订设计文档 §15「施工参照基线」中的 commit 记录。
