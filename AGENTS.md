# 协作规则（agent 必读）

## 0.0 回复语言：一律中文（最高优先级）

- **所有面向用户的回复必须使用中文**：进度汇报、结论、问题、建议、提交说明都是中文。
- 代码、命令、路径、标识符、错误码、日志原文保持原样（不要为了"中文化"去改代码/输出）。
- 该规则由用户明确要求，优先级与"初稿是规范"同级；后续新增的 agent 会话同样适用。

## 0.0.1 禁止臆想「时间紧」：先推演、再动手（用户明确要求）

- **不得**以「时间紧」「来不及」「先改再说」为由：跳过推演、降低验证标准、留半成品、
  或仓促回退。**上下文预算充足时，必须把论证做扎实再落手。**
- 每次改动前先推演四件事，写出来（哪怕只在回复里一两句）：
  1. **影响面**：哪些调用点 / 数据结构 / 导出边界会被牵动；
  2. **失败模式**：编译失败、语义变化、并发/GC 的正确性风险各是什么；
  3. **验证方式**：哪个用例、哪项门禁、哪条基准能证明它对；
  4. **回退成本**：如果错了，一键回退是否干净（`git checkout` 能否恢复）。
- 推演不充分时的正确动作是**缩小改动范围**或**先写验证**，而不是硬上。
- 本条是过程规则：**它的优先级高于「尽快出结果」**；违反它的表现是「改了→编译失败→回退」的循环，
  这种循环在本会话里已出现多次（搬类型三次、mpmc 一次、pack 展开一次），必须终止。

## 0. 初稿是规范：违反即失败（最高优先级）

- `draft/Cupel设计初稿.md` 的**语义、API 表面、命名、性能边界、门禁要求**都是硬约束。
  任何已落地的实现只要与初稿冲突，立即判定为 **FAIL**，不是"可接受的偏差"。
- 发现冲突时的动作顺序：
  1. **停止**在该方向继续扩展；
  2. 在 `TODO.md` 的 FAIL 区与 `docs/deviations.md` 记录：章节、当前实现、证据、修复方案；
  3. 立即修复到符合初稿；若当轮修不完，如实报告为失败/阻塞，**不得宣称完成**。
- `docs/deviations.md` 的登记**不构成豁免**：登记只是留痕，只有用户明确批准豁免或修订初稿，
  才能解除 FAIL。
- 每一轮回复必须报告 FAIL 区数量；FAIL 未清零时，禁止说"目标完成"。

## 0.1 同步原语：轻量优先（性能硬规则）

- **默认禁止**在源码中无理由引入重量级同步原语：`std::mutex`、`std::recursive_mutex`、
  `std::condition_variable`、`std::shared_mutex`、`std::future`/`promise` 等。
- **优先使用**：`std::atomic`（明确 `memory_order`）、`std::counting_semaphore` /
  `std::binary_semaphore`，以及在 wasm 线性内存上实现的 futex（wait/notify）；
  调度器、通道、GC 屏障、宿主句柄表等热路径必须走轻量原语。
- 只有在"跨线程共享的宿主表/GC 元数据"等确实无法用无锁结构安全表达时才允许 mutex，
  且必须同时满足：
  1. 临界区尽可能小，绝不在持锁时做解释器调用、分配或等待；
  2. 代码处写明为何不能用 atomic/semaphore；
  3. 在 `docs/deviations.md` 登记（性能边界），并在 `TODO.md` 有迁移项。
- 新增/修改调度、并发、GC、互操作代码时，review 的第一条就是"这里为什么不是
  atomic/semaphore/futex"。违反本条的改动视为性能缺陷，不得合入。

## 0.2 静默运行：禁止弹窗打扰用户

- 自动化执行**不得**打开新的控制台窗口、终端窗口、GUI 程序或系统对话框。
  用户在工作，任何黑窗/弹窗都视为严重干扰。
- Windows 下启动任何可执行文件（测试、示例、工具）必须：
  1. 优先在当前 harness 的 pwsh 里直接运行并把 stdout/stderr 重定向到文件；
  2. 确需 `Start-Process` 时，必须带 `-WindowStyle Hidden` 且重定向
     `-RedirectStandardOutput` / `-RedirectStandardError`，禁止默认 `-NoNewWindow` 之外
     会新建窗口的写法；
  3. 禁止 `cmd /c start`、`explorer`、`wt`、`start-process` 打开 GUI、`Invoke-Item`。
- 禁止打开浏览器、记事本、图片查看器、Office 等应用来"查看结果"；
  需要看图就用 `read_image`，需要看文件就用 `read`。
- 一旦发现弹窗：立即关闭并改用静默方式，不得重复。
- 这条规则优先级高于"方便调试"；任何测试/示例都必须支持无窗口运行。

## 0.3 Sanitizer：PATH 必须先就绪（禁止弹窗）

- 在任何 `ctest --preset asan|asan-strict|ubsan`、或直接运行 sanitizer 构建出的
  `*.exe` **之前**，必须在**同一个 pwsh 会话**里先执行：
  ```powershell
  Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
  . tools/ci/sanitizer_env.ps1
  ```
  它把 MSVC `bin\Hostx64\x64` 与 Windows SDK `bin\10.0.26100.0\x64` 放进
  `$env:PATH`，同时设置 `LIB`/`INCLUDE`（link 需要 `dbghelp.lib` 等），并检查
  `clang_rt.asan_dynamic-x86_64.dll` 存在；缺任何一个立即 `exit 1`，**不得**再启动
  测试二进制。`Set-ExecutionPolicy` 只改当前进程，不碰机器/用户策略。
- **禁止**把 ASan DLL 或 `Microsoft.VC*.DebugCRT/*.dll` 复制到
  `build/asan`、`tools`、`Tests/Unit`、`examples` 或仓库内任何路径；
  这属于污染仓库。运行期 DLL 只由 `sanitizer_env.ps1` 设置的 `PATH` 提供。
- 每个 `pwsh` 调用都是新进程，父会话的 PATH 不会自动继承；**每次**跑 sanitizer
  都要重新 dot-source，不能假设“上次设过了”。
- 不允许通过弹窗/对话框补 DLL；缺运行库时只允许静默失败并报告路径。
- Windows/MSVC **没有 TSan**；`tsan` preset 在 Windows 上是 disabled（见
  CMakePresets 条件）。Windows 本机不得尝试运行 TSan；TSan 验收只走 Linux CI。
- 若已经出现系统弹窗：立即关闭，停止该命令，先修 PATH/脚本，再重跑；
  禁止重复触发。

## 0.4 长任务必须轮询，禁止傻等（用户明确要求）

- 任何可能超过 **60 秒**的命令（构建、`ctest` 全套、ASan 套件、基准、多线程压力脚本）
  **必须**用后台方式启动（`run_in_background`），随后**主动轮询** `job_output`
  （`wait: true` + 明确超时）看进度；不得用一次前台调用干等，也不得"发出去就不管"。
- 前台命令若在没有预期输出的情况下迟迟不返回，**2 分钟**即视为可疑，必须依次：
  ①`job_list` / `job_output` 查状态；②必要时 `job_kill`；
  ③把"该命令会挂/空转"的结论与最小复现条件记进 `docs/deviations.md`；
  ④缩小输入（`--filter=` 单用例、单示例、`CUPEL_WORKERS=1`）重新定位。
- 用户看不到工具输出，只在回合结束时看到结论。因此长任务期间**必须持续产出进度**
  （每次轮询用一句话说明：到哪一步、多少用例、有无失败），禁止长时间静默。
- **禁止重复执行已知会挂的命令**。挂起类问题优先怀疑：自旋/死锁、信号量计数泄漏、
  STW 停车协议、跨 worker join——先用单线程/单用例把范围切小。
- 结论不变：挂起不是"再跑一次就好"，而是缺陷；未定位前不得宣称该项完成。

## 1. 初稿只由用户修订（硬规则）

- `draft/Cupel设计初稿.md` **只能由用户本人修订**。任何 agent **不得**编辑、格式化、
  追加、删除或回滚这个文件——包括其中的 §15.4 差异登记表。
- 施工中发现的偏差、与初稿不一致的实现选择，一律写进 **`docs/deviations.md`**，
  并在提交信息/回复里引用该文件，而不是改初稿。
- 需要修订初稿时：在回复里给出建议文字与理由，由用户决定并落笔。

## 2. 偏差登记

- 单一事实来源：`docs/deviations.md`；进度账本：`TODO.md`（每完成一项打勾）。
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