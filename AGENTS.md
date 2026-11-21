# 协作规则（agent 必读）

## 1. 初稿只由用户修订（硬规则）

- `draft/Cupel设计初稿.md` **只能由用户本人修订**。任何 agent **不得**编辑、格式化、
  追加、删除或回滚这个文件——包括其中的 §15.4 差异登记表。
- 施工中发现的偏差、与初稿不一致的实现选择，一律写进 **`docs/deviations.md`**，
  并在提交信息/回复里引用该文件，而不是改初稿。
- 需要修订初稿时：在回复里给出建议文字与理由，由用户决定并落笔。

## 2. 偏差登记

- 单一事实来源：`docs/deviations.md`。
- 文档、示例、代码注释提到"差异登记"时，指向 `docs/deviations.md`，不要指向初稿。

## 3. 施工参照

- 语法以 `ref/cppfront` 为准，字节码以 `ref/wasm-spec` 为准；`ref/` 只读，不修改。
- 源码扩展名统一为 `.cc2`；示例是规范（`examples/README.md` 的三条门禁）。

## 4. 提交前门禁

```bash
cmake --build build
ctest --test-dir build
python3 tools/ci/check_feature_map.py .
```