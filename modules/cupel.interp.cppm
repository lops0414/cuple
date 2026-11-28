// cupel.interp —— wasm 执行引擎（栈机解释器）。
// 设计依据：draft §7（switch 分发、加载期已平坦化）+ §19.5-①（预解码到 Instr 数组）。
// 校验在 load() 阶段完成，因此解释循环内不做类型检查，只做规范要求的 trap 检查
// （除零、整数溢出、内存越界、调用栈/预算耗尽）。
//
// 关键约定（与 cupel.wasm.binary 的 decode_body 严格对齐）：
//   · Instr.a/b 已预解析：local/global/const 池下标、call 的函数索引；
//   · block/loop/if 的 Instr.a = ctrl 表下标，else 的 Instr.a = 所属 if 的 end_pc；
//   · br/br_if 的 Instr.a = 目标落点 pc（已回填），Instr.b = 标签深度；
//   · 载入/存储的 Instr.a = memarg.offset，Instr.b = memarg.align（仅用于校验）。
// 帧模型：显式帧栈 + 扁平操作数栈 + 扁平局部栈，不依赖 C++ 递归，
// 因此深递归只会撞 RunOptions::max_frames（可控 trap），而不是宿主栈溢出。
module;
// 网络映射（§8）需要平台 socket API：与 System V/BSD 一致的最小集合。
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>
#endif

export module cupel.interp;

import std;
import cupel.core;
import cupel.wasm;
import cupel.abi;
import cupel.rt;

#if defined(_WIN32)
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4273)  // 自带声明与 ucrt 的 _putenv 链接属性不同；只在这一处声明豁免
#endif
extern "C" int _putenv(const char*);
#ifdef _MSC_VER
#pragma warning(pop)
#endif
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentProcessId();
extern "C" __declspec(dllimport) int __stdcall GetComputerNameA(char*, unsigned long*);
extern "C" __declspec(dllimport) char* __stdcall GetEnvironmentStringsA();
extern "C" __declspec(dllimport) int __stdcall FreeEnvironmentStringsA(char*);
#else
extern char** environ;
#endif

export namespace cupel::interp {

/// `/WX`（ci 预设）下 MSVC 对 `getenv` 报 C4996"不安全"。这些调用**只读**环境变量、不写缓冲，
/// 所以就地豁免；抽成一处助手是为了**一次豁免、全部使用**，避免 11 处各写 pragma。
[[nodiscard]] inline auto env_get(const char* name) noexcept -> const char* {
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    const char* v = std::getenv(name);
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    return v;
}


/// 执行预算：脚本会跑不可信代码，必须能在有限步内被打断（§6.4）。
struct RunOptions {
    std::uint64_t max_steps{200'000'000};    // 指令预算
    std::uint32_t max_frames{100'000};       // 调用栈深度上限
    std::size_t max_stack_values{1u << 20};  // 操作数栈上限
    /// 首轮自动 GC 的分配目标（GOGC 目标的可配置起点；后续轮次按存活量重算）。
    std::uint64_t gc_goal_bytes{64 * 1024};
};

/// 一次执行的统计信息（供 CLI 输出与测试断言）。
struct RunStats {
    std::uint64_t steps{};
    std::uint32_t max_frames{};
    std::uint32_t peak_stack{};
};

/// 展开处理器：进入 try_table 时压栈，异常按「最内层优先」匹配。
struct Handler {
    const wasm::CatchTable* table{};
    std::uint32_t frame_index{};
    std::uint32_t ctrl_depth{};
    std::uint32_t local_size{};
    std::uint32_t stack_size{};
    std::uint32_t end_pc{};
};

/// 调用帧。
struct Frame {
    const wasm::Func* fn{};
    std::uint32_t pc{};
    std::uint32_t local_base{};
    std::uint32_t ctrl_base{};
    std::uint32_t stack_base{};
};
/// 控制帧：块/循环/if 的进入信息（跨 worker 队列需要，提到命名空间层）。
struct CtrlFrame {
    const wasm::CtrlInfo* info{};
    std::uint32_t height{};
};

/// 建帧时压入函数体自身的隐式 label（spec §3.3 valid/instructions.rst）。
/// 解码器把它放在 `f.ctrl[0]`，校验器也把它当最外层 ControlFrame，解释器这里必须
/// 同样压一帧，否则 `br 0`（函数最外层）的深度解析与解码/校验口径不一致。
/// 它的 height = 该帧的操作数栈基址，arity = 函数结果个数（分支到它 = return）。
inline void push_func_label(std::vector<CtrlFrame>& ctrls, const wasm::Func& fn,
                            std::uint32_t stack_base) {
    if (fn.ctrl.empty()) return;  // 非 decode 产物（例如手工构造）：保持旧行为
    ctrls.push_back(CtrlFrame{&fn.ctrl[0], stack_base});
}

/// 异常对象（§23.4）：tag + 参数（v0.1 恰好一个 64 位槽）。
struct ExnObject {
    std::uint32_t tag{};
    std::uint64_t payload{};
};

/// §6.9 线程控制位：**token 表与线程 Vm 共享同一份**的取消标志。
/// 放宿主堆（`shared_ptr`）而不是 `Vm` 的原子成员：`Vm` 必须可移动（原子成员会删掉
/// 移动构造），而 `t.cancel()` 只拿到 token 下标，必须能定位到线程 Vm 正在轮询的那个
/// 对象。`cancel` 由取消方写、目标线程在取消检查点读，单布尔用 relaxed 就够
/// （真正的同步点是线程结束时的 `done` 信号量）。
struct ThreadFlags {
    std::atomic<bool> cancel{false};
};
/// 虚拟机：一个实例 = 一份独立的线性内存 + 全局变量 + 执行栈。
/// 多个实例可以并存（§6.3 实例隔离），同一实例不适合并发调用。
class Vm {
public:
    Vm() = default;
    Vm(Vm&& other) noexcept;
    auto operator=(Vm&& other) noexcept -> Vm&;
    ~Vm();
    Vm(const Vm&) = delete;
    auto operator=(const Vm&) -> Vm& = delete;

    /// 加载：解码 → 校验 → 实例化。任一步失败返回诊断，不抛异常（§10）。
    [[nodiscard]] static auto load(std::vector<std::byte> bytes) -> Result<Vm>;

    /// 加载已解码模块（测试与嵌入场景，跳过解码）。
    [[nodiscard]] static auto load_module(wasm::WasmModule module) -> Result<Vm>;

    /// F4-b2：为 worker 线程准备一个私有 `Vm`：模块/host 绑定/普通全局复制，
    /// 但线性内存与 GC 走同一个 `SharedState`（调用方负责在 worker 上 invoke）。
    [[nodiscard]] auto fork_for_thread() const -> Vm;

    /// 执行导出函数（默认 "_start"），返回其整数返回值（void 视为 0）。
    [[nodiscard]] auto run(std::string_view entry = "_start", RunOptions options = {})
        -> Result<std::int64_t>;

    /// 直接按函数索引调用（单元测试用来单点验证指令语义）。
    /// 实参按值类型逐个以 64 位槽传入（i32 取低 32 位，f32/f64 传位模式）。
    [[nodiscard]] auto invoke(std::uint32_t func_index, std::span<const std::uint64_t> args,
                              RunOptions options = {}) -> Result<std::uint64_t>;

    /// 捕获的 stdout 内容（CLI 负责转发到真实 stdout）。
    [[nodiscard]] auto output() const noexcept -> std::string_view { return shared_->output; }
    void clear_output() { shared_->output.clear(); }
    /// 运行时链接器（§8）用：把被调实例本次产生的输出并入调用者，保持输出顺序。
    /// 只由链接器在同一执行线程上调用（脚本里的打印仍走解释器自己的 out_begin/out_end）。
    void link_output(std::string_view text) { append_output(text); }
    /// 设置脚本 `main(args)` 的命令行参数（argv 不含程序名）。
    void set_argv(std::vector<std::string> args) {
        argv_ = std::move(args);
        argv_header_ = 0;
    }

    // 前向声明放在 **private** 区：它们的完整定义在私有区，若这里放 public 会触发
    // MSVC C4240（"访问由 public 改为 private"是非标准扩展）。/WX 的 ci 预设下这是硬错误。
private:
    struct FiberState;  // 前向声明：迁移接口在类开头就要用到（完整定义在私有区）
    struct SharedState;  // 前向声明：退役接口（§14 墓地）在类开头就要用到
public:

    [[nodiscard]] auto run_stats() const noexcept -> const RunStats& { return stats_; }
    /// §7.2/§19.5：本模块里被融合的指令对数（0 = 未融合：无成对可融合序列，
    /// 或 `CUPEL_NO_SUPER=1` 关掉了）。给测试与诊断一个**可观测**的证据，
    /// 否则“融合到底生效没有”只能靠跑基准猜。
    [[nodiscard]] auto fused_pairs() const noexcept -> std::size_t { return fused_pairs_; }
    /// F4 可观测性：本次执行**阻塞宿主线程**的次数（协作式调度下目标为 0）。
    [[nodiscard]] auto blocked_host_waits() const noexcept -> std::uint64_t {
        return shared_ ? shared_->blocked_host_waits.load(std::memory_order_relaxed) : 0;
    }
    /// 它等的那个执行体是否还在本 worker 上、且尚未结束。
    /// 找不到（说明被迁移到别的 worker）时返回 false —— 保守地把当前执行体当作「可运行」，
    /// 避免「等待对象不在本地队列」导致永远不被调度（活锁）。
    [[nodiscard]] auto is_waiting_for_live(std::uint64_t id) const -> bool {
        for (const auto& fp : fibers_) {
            if (fp && fp->id == id) return !fp->done;
        }
        return false;
    }
    /// F4 迁移：接管一个**已有状态**的执行体并继续跑，直到它让出或结束。
    /// 与 `invoke` 的区别：`invoke` 按函数索引新建执行体，这里沿用它的 `ctx`（pc/帧/栈）。
    auto resume_fiber(FiberState& f, RunOptions opt) -> Result<std::uint64_t> {
        // §22.1 第三本账：旧 `ctx_` 若还挂着栈字节，随这次覆盖释放（只减当前账）；
        // 接手执行体的栈容量随 vector 搬进 `ctx_`，当前占用不变。
        note_runtime_release(ctx_stack_live_);
        ctx_ = std::move(f.ctx);
        f.ctx = ExecCtx{};
        ctx_stack_live_ = f.stack_bytes;
        f.stack_bytes = 0;
        if (f.id == 0) f.id = next_fiber_id_++;
        // 全局视图必须与执行体类型匹配：thread 执行体带自己的 globals 快照，
        // fiber/main 则共享 `base_globals_`（与 switch_to_runnable 的处理一致）。
        if (f.is_thread) {
            globals_ = std::move(f.globals);
        } else {
            globals_ = base_globals_;
        }
        fibers_.push_back(std::make_unique<FiberState>(std::move(f)));
        current_fiber_ = static_cast<std::uint32_t>(fibers_.size() - 1);
        return exec(0, {}, opt, /*ctx_ready=*/true);
    }
    /// F4：从共享池取一个执行体并接着跑；池空返回 false。
    /// **注意**：目前只在主执行体空闲时调用才安全——worker 上跑 `exec` 会与主执行体
    /// 竞争 `SharedState` 的 GC 状态（`gc_jobs`/`gc_tick_`/`stats_`），要等 GC 协同落地。
    auto steal_and_resume(RunOptions opt) -> bool {
        auto* raw = steal_take();
        if (raw == nullptr) return false;
        std::unique_ptr<FiberState> owned(raw);
        (void)resume_fiber(*owned, opt);
        if (shared_) shared_->handoff_pending.fetch_sub(1, std::memory_order_acq_rel);
        return true;
    }
    /// F4 迁移接口：把执行体从本 worker 的队列**摘出**（交出所有权）。
    /// 摘出后槽位为空，调度器会跳过它；调用方可以把它交给另一个 worker。
    [[nodiscard]] auto take_fiber(std::uint32_t idx) -> std::unique_ptr<FiberState> {
        if (idx >= fibers_.size() || !fibers_[idx]) return nullptr;
        return std::move(fibers_[idx]);
    }
    /// F4 迁移接口：把执行体**放回**队列（取回所有权），返回它占的新槽位。
    [[nodiscard]] auto adopt_fiber(std::unique_ptr<FiberState> f) -> std::uint32_t {
        fibers_.push_back(std::move(f));
        return static_cast<std::uint32_t>(fibers_.size() - 1);
    }
    /// 队列里执行体的槽数（含空槽，测试用）。
    [[nodiscard]] auto fiber_slots() const noexcept -> std::size_t { return fibers_.size(); }
    /// 造一个空执行体（迁移接口的配套工厂；`FiberState` 本身是私有类型）。
    [[nodiscard]] static auto make_fiber() -> std::unique_ptr<FiberState> {
        return std::make_unique<FiberState>();
    }
    /// F4 跨 worker 交接的**待取池**：放进去的是执行体的裸指针，所有权随之转移。
    /// 交接是低频事件（只在 worker 空闲/负载不均时发生），所以这里用互斥量保护；
    /// 热路径（每次让出）不走它，符合 AGENTS §0.1「热路径必须轻量」。
    void steal_push(FiberState* f) {
        if (!shared_) return;
        // 交接是低频事件（只在 worker 空闲/负载不均时发生），热路径（每次让出）不走这里；
        // 与 worker 间共享的待取池用互斥量保护最简单、也足够快。
        std::lock_guard lk(shared_->steal_mu);
        shared_->steal_pool.push_back(static_cast<void*>(f));
    }
    /// 从待取池取一个执行体；空池返回 nullptr（调用方继续用本地队列）。
    [[nodiscard]] auto steal_take() -> FiberState* {
        if (!shared_) return nullptr;
        std::lock_guard lk(shared_->steal_mu);
        if (shared_->steal_pool.empty()) return nullptr;
        auto* f = shared_->steal_pool.front();
        shared_->steal_pool.pop_front();
        return static_cast<FiberState*>(f);
    }
    /// 一次取走一批（迁移落地时 worker 用它批量补货）。
    void steal_take_chunk(std::vector<void*>& out, std::size_t max = 16) {
        if (!shared_) return;
        std::lock_guard lk(shared_->steal_mu);
        while (out.size() < max && !shared_->steal_pool.empty()) {
            out.push_back(shared_->steal_pool.front());
            shared_->steal_pool.pop_front();
        }
    }
    [[nodiscard]] auto steal_pool_size() -> std::size_t {
        if (!shared_) return 0;
        std::lock_guard lk(shared_->steal_mu);
        return shared_->steal_pool.size();
    }
    /// F4 可观测性：执行体切换次数（让出后成功切到另一个可运行执行体）。
    [[nodiscard]] auto context_switches() const noexcept -> std::uint64_t {
        return shared_ ? shared_->context_switches.load(std::memory_order_relaxed) : 0;
    }
    [[nodiscard]] auto module() const noexcept -> const wasm::WasmModule& { return *module_; }
    [[nodiscard]] auto memory_size() const noexcept -> std::size_t { return shared_->memory.size_bytes(); }
    /// GC 只读统计（调试/单测；脚本侧不暴露，§5.2）。
    /// §22.1 **三本账**（分开计数、各自机器可查、互不重叠）：
    ///   - `graph_bytes`：**用户图类型对象**的载荷（走 `cupel.alloc_graph`，带对象头、
    ///     被 GC 扫描）——这是"用户选择了 GC 语义"的唯一来源。**累计分配（只增）**，
    ///     在分配点独立累加，不再是从 GC 分区总量派生的别名。lower 产物里的
    ///     `@managed` 构造点与 `make_unique` 的"用户对象"都走这个入口；手工模块
    ///     直调 `gc_alloc` 的字节不计入这里（因此 `graph_bytes <= total_bytes`）。
    ///   - `storage_bytes`：容器/字符串的原始存储（`cupel.alloc` 与解释器内部
    ///     `str_*`/`vector_*` 的缓冲分配，无对象头）——有容器就有它，与"用户选了 GC"正交。
    ///     **累计分配（只增）**。所有落点都走 `host_alloc_storage()`，不再有绕过记账的
    ///     `host_alloc` 容器分配；
    ///   - `runtime_bytes`：运行时内部对象。**累计分配（只增）**，覆盖清单：
    ///     ① 闭包环境记录（`closure_env_new`，线性内存）；
    ///     ② channel 缓冲（`cap × 8`）与通道宿主对象（`ChanObj` + 两个信号量，估算）；
    ///     ③ 执行体栈：fiber / 主执行体的 `ExecCtx` 各 vector **容量**（估算，
    ///        见 `exec_ctx_bytes()`），在创建时与每次调度落盘时按增长累加；
    ///     ④ 线程任务的 `ThreadTask` 宿主对象（估算）；
    ///     ⑤ 宿主 mutex 对象与 cv / atomic.wait 的等待信号量（懒创建时计）；
    ///     ⑥ `optional<T>` 的 16 字节箱子（`optional_new` / find / min_element）；
    ///     ⑦ `alloc_runtime` 分配的一切**运行时内部表示对象**（全部在 lower 侧）：
    ///        `expected<T,E>` 的 24 字节箱子（`emit_expected_box`）、`std::error` 的
    ///        16 字节块（`emit_error_object`）、throw 用户类型载荷箱、fiber /
    ///        `thread::spawn` 的实参缓冲（`nargs×8`）、`select` 的等待表（`branches×8`）。
    ///        判据：脚本侧只拿到句柄（或完全不持有地址）、又不是容器/字符串存储。
    ///   三者互斥：运行时对象的分配不写入前两本账，容器存储也不写入第三本账。
    ///   `runtime_live_bytes` 是同一本账的**当前占用**：累计分配里尚未随执行体
    ///   销毁而释放的部分。v0.1 的闭包环境 / 通道 / 宿主表本来就不回收，所以它们
    ///   同时出现在累计与当前里；只有 fiber 栈会在执行体队列清空 / FiberState 销毁
    ///   时从当前账扣回。
    ///   **两个字段语义不同，不得互相冒充**：累计可以只增，当前必须能减。
    ///
    /// **明确不计入第三本账**（宿主堆，无法可靠测量，或不属"运行时对象"）：
    ///   - 宿主容器自身的节点分配（脚本 `std::map`/`std::set` 背后的 `maps_`/`sets_`）；
    ///     注意 `ExecCtx` 的 vector **容量**已在第 ③ 项计入，这里指的是其它宿主容器
    ///     与 vector 控制块（24 字节，内联在对象里）；
    ///   - `std::thread` 的 OS 线程栈（通常 ~1 MiB，Windows 上不可移植地查询）；
    ///   - GC 分区元数据（`GcObject` 表 / `index` / `free` / 页属主位图）：GC 簿记，
    ///     不是脚本可见的运行时对象，计入会与线性内存 heap 的口径重叠；
    ///   - `SharedState` 的固定成员（256 个 futex 桶、`park_ready` 信号量、通道 deque
    ///     的块分配）——实例级固定开销，不随脚本对象数量增长；
    ///   - 文件句柄的 `std::fstream`、线程名字符串、进程级 worker 池（队列与唤醒
    ///     信号量）、GC 线程对象——宿主资源/实例元数据，不是 §22.1 的运行时对象；
    ///   - 诊断消息里的 `std::string` 缓冲、宿主字符串 intern 缓冲；
    ///   - 模块只读数据、`Vm`/`HostContext` 对象本身（实例/编译产物，不是运行时对象）。
    struct GcStats {
        std::uint64_t total_bytes{};
        std::uint64_t graph_bytes{};    ///< 用户图类型对象的载荷字节（§22.1 第一本账，累计）
        std::uint64_t storage_bytes{};  ///< 容器/字符串存储字节（§22.1 第二本账，累计）
        std::uint64_t runtime_bytes{};  ///< 运行时内部对象（§22.1 第三本账，累计分配）
        std::uint64_t runtime_live_bytes{};  ///< 第三本账的当前占用（累计里尚未释放的部分）
        std::uint64_t live_bytes{};
        std::uint64_t goal_bytes{};  ///< 下一次自动回收的分配目标（GOGC）
        std::uint32_t runs{};
        std::uint32_t concurrent_cycles{};
        std::uint64_t assist_marks{};  ///< 分配者/安全点分摊的标记对象数
        std::uint64_t assist_calls{};  ///< 分摊入口被调用的次数（诊断）
        std::uint64_t stw_wait_us{};   ///< 最近一次"停车到齐"的等待耗时（微秒）
        std::uint64_t stw_max_us{};    ///< 历史最大等待（微秒，STW 硬目标用）
        std::uint32_t stw_runs{};      ///< 进入停止世界的轮数
        std::uint64_t mark_steals{};    ///< 阶段 B：跨 Vm 偷取灰色任务的次数
        std::uint64_t mark_by_others{};  ///< 阶段 B：非发起者完成的标记数（并行标记直接证据）
        std::uint64_t concurrent_starts{};  ///< 阶段 B：worker 活跃期发起的并发标记轮数
        std::uint64_t barrier_calls{}; ///< 阶段 B：屏障被调用次数（接线证据）
        std::uint64_t fiber_handoffs{};  ///< F4：执行体交给其它 worker 的次数
        std::uint64_t vm_retired{};      ///< §14：退役进墓地的 worker Vm 数
        std::uint64_t vm_reaped{};       ///< §14：已被真正销毁的退役 Vm 数
        std::uint64_t distinct_threads{};  ///< §6.1：观测到的不同宿主线程数
        std::uint64_t vm_reused{};       ///< §6.1：复用退役 Vm 的次数
        std::uint64_t satb_items{};    ///< 阶段 B：SATB 屏障记录的条目总数
        std::uint64_t satb_flushes{};  ///< 阶段 B：SATB 批量发布次数（远小于条目数即说明在批量）
        std::uint64_t color_flips{};  ///< §4.2 染色反转：堆级颜色翻转次数（应等于标记轮数）
        int phase{};  ///< 0 idle / 1 marking / 2 sweeping
    };
    [[nodiscard]] auto gc_stats() -> GcStats;
    [[nodiscard]] auto memory() const noexcept -> std::span<const std::uint8_t> {
        return shared_->memory.bytes();
    }

private:
    /// 控制帧：一个进入中的 block/loop/if。height 用于 br 时恢复操作数栈。
    // CtrlFrame 已提到命名空间层（跨 worker 队列需要）

    // ExnObject 已提到命名空间层

    // Handler 已提到命名空间层

    // Frame 已提到命名空间层

    /// 托管对象（§5 GC）：对象头 16 字节 + 载荷。句柄 = 载荷的线性内存偏移。
    struct GcObject {
        std::uint32_t offset{};  ///< 载荷偏移（对脚本可见的句柄）
        std::uint32_t size{};    ///< 载荷字节
        std::uint32_t fin{};     ///< finalizer 的 wasm 函数索引（0 = 没有）
        std::uint32_t layout{};  ///< `cupel.gcmap` 的 layout id（0 = 保守扫描）
        bool marked{};           ///< 本轮标记位
        bool pending_final{};    ///< 已判定不可达、等 finalizer 跑完再释放
        bool freed{};            ///< 已释放（块在 free 列表里）
    };

    /// 一次待执行的 finalizer（安全点执行，不重入解释器）。
    struct FinalizerJob {
        std::uint32_t fn{};
        std::uint32_t handle{};
    };

    auto instantiate() -> Status;
    /// `ctx_ready = true` 表示「ctx_ 里已经装好了一个执行体的状态」（F4 迁移接手用）：
    /// 跳过清空与建首帧，直接从 `ctx_.frames.back().pc` 继续跑。默认路径行为不变。
    auto exec(std::uint32_t entry, std::span<const std::uint64_t> args, RunOptions& opt,
              bool ctx_ready = false)
        -> Result<std::uint64_t>;
    /// 弹出一个帧并把返回值交还给调用者；返回 true 表示整个执行结束。
    auto finish_frame(std::uint64_t& result) -> bool;
    auto invoke_host(std::uint32_t import_index) -> Status;
    /// 抛出：按 handler 栈匹配，回退帧/标签/操作数栈，转到 catch 落点。
    /// 返回 false 表示无人捕获（已写入 ctx_.trap）。
    auto do_throw(std::uint32_t tag, std::uint64_t payload, std::uint32_t reuse_ref = 0) -> bool;
    /// 找匹配的 catch 子句；返回 nullptr 表示这个 handler 不接这个 tag。
    [[nodiscard]] auto match_catch(const wasm::CatchTable& table, std::uint32_t tag) const
        -> const wasm::CatchClause*;
    /// §9.4：把宿主 thunk 抛出的 C++ 异常转成脚本侧 `std::error`（16 字节块，
    /// 布局与 lowering 的 `kErrorBytes` 一致）并用 `std::error` 的 tag 抛进脚本。
    ///
    /// 返回 true 表示“已经处理”：要么交给了某个 catch（`host_raised_` 置真，调用方
    /// 必须 `continue` 重取帧），要么无人捕获时已写入 `ctx_.trap`；调用方**不得**
    /// 再用 trap 覆盖。返回 false 只发生在模块里没有 `std::error` tag 时（手工构造、
    /// 未经 lowering 的模块）——那是唯一退化成 trap 的路径。
    ///
    /// `ex == nullptr` 表示非 `std::exception` 派生类型（`catch (...)`）。
    auto raise_host_exception(std::string_view mod, std::string_view name,
                              const std::exception* ex) -> bool;
    auto host_print_str(std::uint32_t hdr) -> Status;
    /// 宿主资源表（§8 标准库映射的 v0.1 子集）：句柄 = 表下标 + 1，0 表示无效。
    auto host_file_open(std::uint32_t path_hdr) -> std::uint32_t;
    auto host_file_read_all(std::uint32_t handle) -> std::uint32_t;
    /// 把一段字节写成运行时的字符串（长度前缀 + 内容 + NUL），返回头部偏移。
    auto alloc_string(std::string_view s) -> std::uint32_t;
    void append_output(std::string_view s);
    void append_output(char c);
    void host_file_write(std::uint32_t handle, std::uint32_t str_hdr);
    void host_file_close(std::uint32_t handle);
    [[nodiscard]] auto host_file_is_open(std::uint32_t handle) const -> bool;
    /// 线性内存堆：起点固定在线性内存"初始大小"处（数据段与帧区都在它下面），
    /// 只增不减、8 字节对齐；不够就 memory.grow。这是字符串拼接、容器缓冲与
    /// expected 装箱的唯一分配来源，脚本侧看不到分配器。
    auto host_alloc(std::uint32_t size) -> std::uint32_t;
    /// 容器/字符串**原始存储**的带账目分配（§22.1 第二本账）：等价于
    /// `host_alloc(size)` + 把 size 累加进 `stats_storage_bytes`（累计）。
    /// `cupel.alloc` 导入与解释器内部所有 `str_*` / `vector_*` 的缓冲分配都走这里，
    /// 保证"只要分配了容器/字符串存储，第二本账就有数"。陷阱时（`ctx_.trap`）
    /// 不记帐——否则失败的分配会污染账目。
    auto host_alloc_storage(std::uint32_t size) -> std::uint32_t;
    /// 分区 arena 的慢路径：向全局堆要一个 16 KiB 对齐的新 slab（§14 阶段 A）。
    auto alloc_new_slab(std::uint32_t need) -> std::uint32_t;
    // —— 托管堆（§5：标记-清除，保守扫描根）——
    /// 分配一个托管对象：返回载荷句柄；`fin` 是 finalizer 的函数索引（0 = 无）。
    auto gc_alloc(std::uint32_t size, std::uint32_t fin, std::uint32_t layout) -> std::uint32_t;
    /// 递归 trace 一个 vector 头指向的元素缓冲（§5.4：容器里的句柄也是根）。
    void gc_trace_vector(std::uint32_t hdr, std::uint32_t depth, std::vector<std::uint32_t>& gray);
    /// 显式回收：启动一轮标记（异步），并**等待**它完成（`runtime.debug_gc()` 的实现）。
    void gc_collect();
    /// 启动一轮并发标记（§5.1）：立即返回，标记线程与 mutator 并行；已有周期则忽略。
    void gc_start_async();
    /// 等待当前周期结束（没有周期时立即返回）。
    void gc_join();
    /// 标记线程主体：SATB 屏障队列 + 标记栈，最后并发清扫。
    void gc_mark_worker();
    /// 分配者分摊标记（GC assist）：标记至多 `size/64` 个对象（至少 1 个）。
    void gc_assist(std::uint32_t size);
    /// 标记一个句柄并把它的子引用压进共享灰队列（worker/assist 共用）。
    void gc_mark_handle(std::uint32_t h);
    /// SATB 写屏障：把 [addr, addr+n) 覆盖前后的 4 字节字塞进屏障队列（标记期有效）。
    void gc_barrier_range(std::uint32_t addr, std::uint32_t n);
    /// 把"看起来像句柄"的 32 位值当作根标记（保守扫描，docs/deviations.md）。
    void gc_mark_word(std::uint64_t w);
    /// 阶段 B：从别的 Vm 的灰色队列偷活（调用方持 gc_mu）。
    auto gc_steal_gray() -> std::uint32_t;
    void gc_mark_object(std::uint32_t idx);
    /// 释放一个对象块（进入 free 列表，供后续分配复用）。
    void gc_release_block(std::uint32_t offset);
    /// 容器深拷贝（§22.11）：把 src 的 12 字节头与元素缓冲复制到 dst（递归嵌套容器）。
    auto vector_clone_into(std::uint32_t dst, std::uint32_t src, std::uint32_t esize,
                           std::uint32_t nesting, std::uint32_t scalar_size, int depth) -> bool;
    /// 循环顶部的安全点：跑完一个 finalizer 再释放它保护的对象。
    void gc_safe_point();
    void gc_mark_roots_of(Vm& v);
    /// 停止世界：在解释器安全点检查 GC 请求并停车。
    void gc_poll_stop();
    /// `CUPEL_GC_WATCHDOG=<秒>`：超时把 GC 协调面状态打到 stderr（排查挂起用）。
    void gc_watchdog_start();
    /// 阶段 B：本地 SATB 批大小与发布函数。
    static constexpr std::size_t kSatbBatch = 64;
    /// 一个 SATB chunk 能装多少个 4 字节字（1 KiB）。发布时一次装一个 chunk。
    static constexpr std::size_t kSatbChunkCap = 256;
    void flush_satb();
    /// 线性内存 futex（§6.4）：0=ok / 1=not-equal / 2=timed-out；notify 返回唤醒数。
    auto futex_wait(std::uint32_t addr, std::uint64_t expected, bool wide,
                    std::int64_t timeout_ns) -> std::uint32_t;
    auto futex_notify(std::uint32_t addr, std::uint32_t count) -> std::uint32_t;
    /// 网络句柄表（§8）：0 表示无效；fd 是 1 起的下标。
    auto net_socket_of(std::uint64_t fd) -> std::intptr_t;
    auto net_add_socket(std::intptr_t s) -> std::uint64_t;
    void net_remove_socket(std::uint64_t fd);
    /// 主动停止世界回收（只在主执行体上发起；超时回退为 deferred）。
    void gc_stw_collect();
    std::unique_ptr<std::binary_semaphore> gc_park_sem_{
        std::make_unique<std::binary_semaphore>(0)};
    bool stw_owner_{false};
    bool gc_stress_{false};
    std::uint64_t gc_stress_tick_{0};
    /// 宿主→脚本回调队列（§9.5）：宿主 thunk 投递，解释器在安全点执行。
    struct PendingCallback {
        std::uint32_t func{};
        std::vector<std::uint64_t> args{};
    };
    /// 当前回调根帧的 local_base（kNoSlot = 没有回调在跑）。
    void start_host_callback();

    /// 一个执行体（fiber/线程）的全部解释器状态；可在调度点整体换入换出。
    struct ExecCtx {
        std::vector<std::uint64_t> stack{};
        std::vector<std::uint8_t> stack_tags{};
        std::vector<std::uint64_t> locals{};
        std::vector<std::uint8_t> local_tags{};
        std::vector<CtrlFrame> ctrls{};
        std::vector<Frame> frames{};
        std::vector<Handler> handlers{};
        std::vector<ExnObject> exns{};
        std::optional<Diagnostic> trap{};
        bool finalizer_active{};
        std::uint32_t finalizer_offset{};
        std::uint32_t finalizer_base{};
        std::vector<PendingCallback> pending_callbacks{};
        std::uint32_t host_callback_base{0xFFFF'FFFFu};
        std::vector<std::vector<std::uint64_t>> thread_globals{};
        /// §22.3.1 第 6 条：本执行体**正在求值**的 static 初值（guard 全局下标，LIFO）。
        /// 只给两件事用：①递归初始化检测（重入自己正在初始化的 static → 确定性错误）；
        /// ②trap 终止执行体时把 guard 回滚到 0（否则其它线程会一直等到 30s 兜底）。
        /// 挂在 ExecCtx 上而不是 Vm 上：fiber 换出/迁移时它跟着执行体走。
        std::vector<std::uint32_t> static_inits{};
        bool yield_requested{false};
    };
    /// §22.1 第三本账（fiber 栈）：把 `ExecCtx` 里各 vector 的**容量**换算成宿主字节数。
    /// 口径：`capacity() × sizeof(元素类型)`，不是 `size()`——宿主堆按容量分配。
    /// 这是**估算**：allocator 的头部/对齐开销、`vector` 对象自身的 24 字节控制块
    /// （在 `ExecCtx`/`FiberState` 对象内，随对象生命周期分配）都不可见。但执行体
    /// 创建/销毁与容量变化能一一对应，账目因此可核对。
    static auto exec_ctx_bytes(const ExecCtx& c) noexcept -> std::uint64_t;
    ExecCtx ctx_{};
    /// 协作式执行体（§6.3）：每个 fiber 一份 ExecCtx；current_fiber_ 是正在跑的下标。
    struct FiberState {
        ExecCtx ctx{};
        bool done{false};
        bool is_thread{false};
        std::vector<std::uint64_t> globals{};
        /// 正在等待的目标执行体的**全局 id**（0 = 没在等）。
        /// 用 id 而不是本地下标：执行体可能被迁移到别的 worker，下标在那里毫无意义。
        std::uint64_t waiting_on{0};
        /// 跨 worker 的完成信号（F4 迁移）：执行体被交出时，`join` 方仍持有同一份，
        /// 靠它判断「在别的 worker 上跑完了没有」。本地路径不使用它。
        std::shared_ptr<std::atomic<bool>> finished{};
        /// F4 迁移的身份追踪：全局唯一的执行体 id 与「当前在哪个 worker 上跑」。
        /// 迁移落地后，`worker_id` 会在换出/换入时更新，可用它验证「执行体真的换了 worker」。
        std::uint64_t id{0};
        std::uint32_t worker_id{0};
        /// §22.1 第三本账：该执行体**当前**占用的栈容量字节（`exec_ctx_bytes(ctx)`）。
        /// 执行体在跑时它的 ctx 被搬进 `Vm::ctx_`，这里为 0，字节记在 `ctx_stack_live_`
        /// 名下；落盘（`save_current_fiber`）时再搬回来。销毁时从当前账扣回。
        std::uint64_t stack_bytes{0};
        /// 该执行体附带的固定宿主对象（完成信号 `finished`）字节；随 FiberState 释放。
        std::uint64_t fixed_bytes{0};
    };
    std::vector<std::unique_ptr<FiberState>> fibers_{};
    /// 当前 `ctx_` 中已经计入 `stats_runtime_live_bytes` 的栈容量字节。
    /// 不变式：第三本账的当前占用 = `ctx_stack_live_` + 所有 `FiberState::stack_bytes`
    /// + 不回收对象（闭包/通道/宿主表）的字节。
    std::uint64_t ctx_stack_live_{0};
    /// 第三本账：记一笔运行时对象分配（累计与当前同时加）。
    void note_runtime_alloc(std::uint64_t n);
    /// 第三本账：只从**当前占用**扣回（累计不回溯）。
    void note_runtime_release(std::uint64_t n);
    /// 把 `ctx_` 的栈容量变化记入第三本账：增长计累计+当前，收缩只减当前。
    void account_ctx_stack();
    /// 执行体销毁前把它占的栈/固定字节从当前账扣回（累计不回溯）。
    void release_fiber_stack(FiberState& f);
    /// 已交出给别的 worker 的执行体：**本地槽位** → 它的完成信号。
    /// 交出时槽位保留（置空），所以 `token`（槽位+1）仍然有效，`join` 能据此找到它。
    std::unordered_map<std::uint32_t, std::shared_ptr<std::atomic<bool>>> outbound_{};
    /// 执行体 id 分配器（F4 迁移追踪；从 1 开始，0 留给「无」）。
    std::uint64_t next_fiber_id_{1};
    // 待取池在 SharedState 里（所有 worker 共享）——见 SharedState::steal_pool。
    /// 非 thread 执行体（main/fiber）共享的全局视图。
    std::vector<std::uint64_t> base_globals_{};
    /// `shared` 全局的共享单元（所有执行体读写同一格；§6.3）。
    std::uint32_t current_fiber_{0};
    std::uint32_t quantum_{1000};
    std::uint32_t quantum_left_{1000};
    std::uint64_t main_result_{0};
    bool main_finished_{false};
    void save_current_fiber();
    /// §22.3.1 第 6 条：本执行体是否**正在**初始化 `gi`（= 自己就是 guard 的赢家）。
    /// 只在 `once_begin` 看到 guard==1 时用：命中就说明是递归初始化，立即报错。
    [[nodiscard]] auto is_own_static_init(std::uint32_t gi) const -> bool {
        return std::ranges::find(ctx_.static_inits, gi) != ctx_.static_inits.end();
    }
    /// 从"本执行体正在初始化"的记录里移除 `gi`（正常路径是栈顶；非栈顶时删最后一条）。
    void pop_static_init(std::uint32_t gi);
    /// 执行体 trap 终止时回滚它名下**未完成**的 static 初始化：guard 1→0 并唤醒等待方。
    /// trap 不是 wasm 异常，lowering 的 catch 清理块不会运行，所以必须有这个收口，
    /// 否则 guard 永远停在 1、其它线程要等 30s 兜底。
    void rollback_static_inits(ExecCtx& c);
    /// §22.3.1 第 6 条：程序退出时按**初始化顺序的逆序**销毁已成功初始化的 static 对象。
    /// 正常路径由 `run()` 在 `_start` 返回后调用；`~Vm` 作为兜底（对象由 `invoke` 直接
    /// 跑过、没走 `run()` 时）。只有 `owns_shared_` 的 Vm 执行，worker Vm 不执行。
    void finalize_statics();
    auto switch_to_runnable() -> bool;
    /// F4-b2e 协作量子计数：每 1024 条指令检查一次「是否该让出」。
    std::uint32_t quantum_tick_{0};
    [[nodiscard]] auto has_other_runnable() const -> bool;
    auto fiber_create(std::uint32_t args, std::uint32_t func, std::uint32_t nargs,
                      bool is_thread) -> std::uint32_t;
    /// §13：执行体交接是否可用（需要 worker 池 > 1 且没被 `CUPEL_FIBER_HANDOFF=0` 关掉）。
    [[nodiscard]] auto handoff_ok_() const -> bool;
    /// §13：接手一个**外部**执行体并跑完。
    /// `src_funcs` 是产出方模块的 `funcs` 首地址：执行体帧里存的是"指向产出方模块副本"
    /// 的 `Code*`，而本 Vm 用的是自己那份副本（`fork_for_thread` 按值复制模块），
    /// 所以必须按"下标"重定位，否则帧指针悬垂。
    void run_handed_fiber(std::shared_ptr<FiberState> f, const wasm::Func* src_funcs);
    /// §14：worker Vm 退役/墓地清理（推迟销毁，避免扫描侧读到已释放对象）。
    static void retire_into(const std::shared_ptr<SharedState>& shared, std::shared_ptr<Vm> vm);
    /// §6.1：从自由表取可复用 Vm（取不到返回 nullptr）与对应的状态重置。
    auto acquire_reused() -> std::shared_ptr<Vm>;
    void reset_for_reuse();
    auto drain_graveyard() -> std::size_t;
    /// §6.1：运行结束时释放复用池（不再复用）。
    auto release_vm_pool() -> std::size_t;
    /// 句柄 → 互斥量：低位段是局部表（1 起），高位标记段是全局下标。
    [[nodiscard]] auto mutex_for(std::uint32_t handle) -> std::mutex*;
    [[nodiscard]] static constexpr auto is_global_handle(std::uint32_t h) noexcept -> bool {
        return (h & 0x4000'0000u) != 0;
    }
    [[nodiscard]] static constexpr auto handle_index(std::uint32_t h) noexcept -> std::uint32_t {
        return h & 0x3FFF'FFFFu;
    }

    /// 取字符串头里的长度与正文起点；越界返回 false（调用方转 trap）。
    [[nodiscard]] auto str_view(std::uint32_t hdr, std::string_view& out) -> bool;

    // —— vector 算法的元素语义（§8：std::find/count/unique/min_element/max_element）——
    /// 元素的比较语义，与 `abi::Rt` 的 `kind` 实参一一对应。
    /// 加这一层的原因：导入签名只有标量，元素类型只能在编译期编码成一个小整数，
    /// 运行期据此决定"符号扩展 / 浮点比较 / 字符串按内容比较"。
    enum class ElemKind : std::uint32_t {
        signed_int = 0,    // 有符号整数：按 esize 做符号扩展
        unsigned_int = 1,  // 无符号整数 / bool：零扩展
        f64_ = 2,          // 8 字节 IEEE 位型
        f32_ = 3,          // 低 32 位是 IEEE 位型
        string_ = 4,       // 4 字节字符串句柄（按内容比较）
    };
    /// 取 vector 头的 (元素缓冲, 长度)；头无效（0 / 越界）返回 false，不置 trap。
    [[nodiscard]] auto vec_parts(std::uint32_t hdr, std::uint32_t& data, std::uint32_t& len)
        -> bool;
    /// 第 i 个元素的**规范化位型**：整数按 kind 做符号/零扩展到 64 位，浮点与句柄原样。
    [[nodiscard]] auto elem_bits(std::uint32_t data, std::uint32_t i, std::uint32_t esize,
                                 ElemKind kind) -> std::uint64_t;
    /// 三路比较（-1 / 0 / 1）：整数按值、浮点按数值、字符串按字节字典序。
    /// 字符串句柄非法时返回 false（`ctx_.trap` 已置）。浮点用**数值**相等
    /// （-0.0 == 0.0、NaN != NaN），与 `vector.index_of/contains` 的按位比较有意不同。
    [[nodiscard]] auto elem_cmp(std::uint64_t a, std::uint64_t b, ElemKind kind, int& out) -> bool;

    /// §4.1 的硬不变式：把脚本线性内存里**同构元素**的一段当作 C++ 类型化数组。
    /// 前置条件（违反即返回空 span，调用方回退到逐字节路径）：
    ///   ①`addr` 按 `alignof(T)` 对齐；②`[addr, addr + n*sizeof(T))` 在界内。
    /// 满足时用 `std::start_lifetime_as_array<T>` 显式开启对象生存期——
    /// 这正是初稿「所有标量/聚合的内存表示与宿主 C++ 逐位一致，热点可直接 reinterpret」
    /// 那条不变式的落地点：**先有对象、再做类型化访问**，而不是永远按字节读写。
    template <class T>
    [[nodiscard]] auto typed_span(std::uint32_t addr, std::size_t n) -> std::span<const T> {
        if (n == 0) return {};
        const auto bytes = static_cast<std::uint64_t>(n) * sizeof(T);
        // `in_bounds` 的字节数参数是 u32：超过 4 GiB 的视图本来就不该存在（线性内存 < 4 GiB），
        // 显式收口而不是让它隐式截断（/WX 下 C4244 是错误）。
        if (bytes > std::numeric_limits<std::uint32_t>::max()) return {};
        if (addr % alignof(T) != 0) return {};
        if (!shared_->memory.in_bounds(addr, static_cast<std::uint32_t>(bytes))) return {};
        auto* raw = shared_->memory.bytes().data() + addr;
        const auto* objs = std::start_lifetime_as_array<T>(raw, n);
        return {objs, n};
    }
    /// 同上，但取**可写**视图（写路径必须先有对象，§4.1）。
    template <class T>
    [[nodiscard]] auto typed_span_mut(std::uint32_t addr, std::size_t n) -> std::span<T> {
        if (n == 0) return {};
        const auto bytes = static_cast<std::uint64_t>(n) * sizeof(T);
        if (bytes > std::numeric_limits<std::uint32_t>::max()) return {};
        if (addr % alignof(T) != 0) return {};
        if (!shared_->memory.in_bounds(addr, static_cast<std::uint32_t>(bytes))) return {};
        auto* raw = shared_->memory.bytes().data() + addr;
        auto* objs = std::start_lifetime_as_array<T>(raw, n);
        return {objs, n};
    }

    /// §4.1 的配套：整段字节搬运。原先这些地方是「逐字节 load/store」循环——
    /// 每个字节一次边界检查 + SATB 记账，200k 元素 × 100 轮就是 1.6 亿次调用
    /// （实测 fill+reverse 8.4 s）。容器元素是**同构字节块**，安全的做法是一次
    /// 界内检查 + `std::memcpy`；句柄槽的写屏障由 lowering 在调用前单独发射，
    /// 不依赖这里的逐字节 store。
    auto mem_copy_bytes(std::uint32_t dst, std::uint32_t src, std::uint32_t n) -> bool {
        if (n == 0) return true;
        if (!shared_->memory.in_bounds(dst, n) || !shared_->memory.in_bounds(src, n)) return false;
        auto bytes = shared_->memory.bytes();
        std::memcpy(bytes.data() + dst, bytes.data() + src, n);
        return true;
    }
    /// 同指针方向可能重叠的搬运用它（插入/删除的挪位）。
    auto mem_move_bytes(std::uint32_t dst, std::uint32_t src, std::uint32_t n) -> bool {
        if (n == 0) return true;
        if (!shared_->memory.in_bounds(dst, n) || !shared_->memory.in_bounds(src, n)) return false;
        auto bytes = shared_->memory.bytes();
        std::memmove(bytes.data() + dst, bytes.data() + src, n);
        return true;
    }

    auto check_range(std::uint64_t addr, std::uint32_t n) -> bool;
    [[nodiscard]] auto load_mem(std::uint32_t addr, std::uint32_t offset, std::uint32_t n)
        -> std::uint64_t;
    auto store_mem(std::uint32_t addr, std::uint32_t offset, std::uint32_t n, std::uint64_t v)
        -> void;
    /// 原子访存（§6.4）的有效地址检查：**地址**必须按访问宽度自然对齐，否则 trap。
    /// 这是运行期规则，与校验期 memarg 的 align 立即数无关；越界仍按普通访存 trap。
    [[nodiscard]] auto atomic_check(std::uint32_t base, std::uint32_t offset, std::uint32_t width)
        -> bool;
    /// 原子读：先做 `atomic_check`，再读 width 字节并零扩展到 64 位（窄形态即 _u 语义）。
    [[nodiscard]] auto atomic_load_mem(std::uint32_t base, std::uint32_t offset,
                                       std::uint32_t width) -> std::uint64_t;
    /// 原子写：先做 `atomic_check`，再只写 width 字节（高位被丢弃，即部分写语义）。
    auto atomic_store_mem(std::uint32_t base, std::uint32_t offset, std::uint32_t width,
                          std::uint64_t v) -> void;

    auto push(std::uint64_t v, bool handle = false) {
        ctx_.stack.push_back(v);
        ctx_.stack_tags.push_back(handle ? std::uint8_t{1} : std::uint8_t{0});
    }
    [[nodiscard]] auto pop() -> std::uint64_t {
        const auto v = ctx_.stack.back();
        ctx_.stack.pop_back();
        ctx_.stack_tags.pop_back();
        return v;
    }

    /// §6.1：模块在 fork 之间**共享**（worker 线程/每次 spawn 都复制整份模块是
    /// 350µs/spawn 的主因，也让墓地里的 Vm 各持一份副本）。
    std::shared_ptr<const wasm::WasmModule> module_{};
    /// 线性内存走 cupel.rt（§4/§21.6）：64 KiB 页语义 + 末尾警戒页毒化都收敛在那里，
    /// 解释器只负责"先 in_bounds 再读写"，不再自己索引 vector。
    std::vector<std::uint64_t> globals_{};
    RunStats stats_{};
    /// §7.2：加载期融合了多少条指令对（0 = 未融合）。只增不减，跨 fork 复制。
    std::size_t fused_pairs_{};

    // —— 执行期状态（run 开始时清空）——
    std::vector<std::unique_ptr<std::fstream>> files_{};
    /// 宿主侧有序表（std::map<K,V> 的句柄是 1 起的下标；v0.3 键限 string、值限 i64）。
    /// **§22.1 第三本账不计**：`std::map`/`std::set` 的节点由宿主分配器分配，标准库
    /// 不暴露真实占用；把它们按容量硬估会与容器存储账混淆。所以只在 `GcStats`
    /// 的"不计入"清单里登记，不假装统计。
    std::vector<std::map<std::string, std::int64_t>> maps_{};
    /// 宿主侧有序集合（std::set<i64> 的句柄是 1 起的下标）。同样不计入第三本账（见上）。
    std::vector<std::set<std::int64_t>> sets_{};
    /// 命令行参数（main(args) 用）。
    std::vector<std::string> argv_{};
    /// §9.8 快路径：与 `import_syms_` 平行的 thunk 指针表（`bind_host` 时解析，非空即直连）。
    std::vector<const abi::HostThunk*> import_thunks_{};
    abi::HostThunkResolver host_thunk_resolver_{};
    std::uint32_t argv_header_{0};
    /// thread_begin 保存的非 shared 全局快照栈（嵌套 spawn 安全）。
    // —— 宿主互操作（§9）——

public:
    /// 绑定宿主注册表：`schema` 决定"哪些导入合法"，`invoker` 负责真正调用。
    /// 两者一起给：只给 schema 会让合法导入调用到空实现（静默返回 0）。
    /// `resolver` 可选：给了就启用 §9.8 的**快路径**——`bind_host` 时逐导入把链接名换成
    /// thunk 指针，之后每次宿主调用直接间接调用，**不再逐调用做线性扫描 + 字符串比较**
    ///（那正是预算里 68ns → 目标 10ns 的主要固定成本）。不给则退回按名字查表的慢路径，
    /// 行为与诊断逐字节不变。
    void bind_host(const abi::HostSchema* schema, abi::HostInvoker invoker,
                   abi::HostThunkResolver resolver = {}) {
        host_schema_ = schema;
        host_invoker_ = std::move(invoker);
        host_thunk_resolver_ = std::move(resolver);
        init_host_ctx();
        resolve_host_imports();
    }

    /// 运行时链接（§8）：把**脚本模块**导入（模块名既不是 `cupel` 也不是 `cpp.*`）
    /// 交给这个分发器。`invoker` 形如 `(模块名, 导出名, 实参位模式) -> 结果位模式`，
    /// 由链接器（`cupel::host::run_program`）实现为"调用依赖模块实例里的导出函数"。
    ///
    /// 不调用它时，脚本模块导入按"导入没有实现"失败（E_RT_0404）——这正是
    /// 单独运行一个未链接的多模块入口产物时应有的诊断。
    void bind_modules(abi::HostInvoker invoker) { module_invoker_ = std::move(invoker); }

    /// 构造一次 HostContext（捕获 this 的 6 个回调），之后每次宿主调用复用。
    void init_host_ctx() {
        host_ctx_ = abi::HostContext{};
        host_ctx_.read_string = [this](std::uint32_t hdr) -> std::string {
            std::string_view v{};
            if (!str_view(hdr, v)) return {};
            return std::string{v};
        };
        host_ctx_.alloc_string = [this](std::string_view s) { return alloc_string(s); };
        // §9.5：宿主 thunk 通过 (ptr,len) 重建 std::span 时需要的线性内存视图。
        // 只在宿主调用期间有效；视图内不 grow（宿主应在本次调用内完成读写）。
        host_ctx_.memory = [this]() { return shared_->memory.bytes(); };
        host_ctx_.post_callback = [this](std::uint32_t func,
                                          std::span<const std::uint64_t> a) {
            PendingCallback cb{};
            cb.func = func;
            cb.args.assign(a.begin(), a.end());
            ctx_.pending_callbacks.push_back(std::move(cb));
        };
        host_ctx_.root_handle = [this](std::uint32_t h) {
            std::lock_guard lk(shared_->gc_mu);
            shared_->gc_roots.insert(h);
        };
        host_ctx_.unroot_handle = [this](std::uint32_t h) {
            std::lock_guard lk(shared_->gc_mu);
            shared_->gc_roots.erase(h);
        };
        host_ctx_.is_live = [this](std::uint32_t h) {
            auto* pp = shared_->part_of_handle(h);
            if (pp == nullptr) return false;
            auto& p = *pp;
            std::lock_guard lk(p.mu);
            std::uint32_t slot = 0;
            return p.index.find(h, slot) && !p.objects[slot].freed;
        };
    }

    /// 预解析全部 `cpp.*` 导入：限定名与符号指针缓存到导入下标上。
    /// **按链接名查**（重载时脚本名不唯一）：import field 就是 `HostSymbol::link_name`，
    /// 非重载符号的链接名等于脚本名，所以既有产物走同一条路径。
    void resolve_host_imports() {
        import_qualified_.assign(module_->imports.size(), std::string{});
        import_syms_.assign(module_->imports.size(), nullptr);
        // 快路径的 thunk 指针表与导入下标一一对应；没有 resolver 时全是 nullptr。
        import_thunks_.assign(module_->imports.size(), nullptr);
        if (host_schema_ == nullptr) return;
        constexpr std::string_view kHostPrefix = "cpp.";
        for (std::size_t i = 0; i < module_->imports.size(); ++i) {
            const auto& imp = module_->imports[i];
            if (!imp.module.starts_with(kHostPrefix)) continue;
            const auto mod = std::string_view{imp.module}.substr(kHostPrefix.size());
            import_qualified_[i] = std::format("{}::{}", mod, imp.name);
            import_syms_[i] = host_schema_->find_link(mod, imp.name);
            // 逐导入解析一次（不是逐调用）：``thunk_of`` 的线性扫描只在这里发生。
            if (host_thunk_resolver_) import_thunks_[i] = host_thunk_resolver_(mod, imp.name);
        }
    }

private:
    /// 通道对象（§6.3）：句柄是 1 起的下标，元素槽固定 8 字节（abi::kChanElemBytes）。
    /// 缓冲用 deque 而不是手工环形数组：v0.3 的通道是语义先行，性能随 §6.6 的
    /// futex 唤醒一起做（届时才需要"两个等待队列 + 环形缓冲"）。
    struct ChanObj {
        std::size_t cap{};
        std::deque<std::int64_t> buf{};
        bool closed{};
        /// 定时通道（`std::after(ms)`）：到点后第一次接收返回 0 并自动关闭。
        bool timer{};
        std::int64_t deadline_ms{};
        /// 无缓冲通道（cap=0）的会合槽：发送方放入，接收方取走。
        bool slot_ready{};
        std::int64_t slot{};
        /// 跨 worker 的阻塞唤醒（元素就绪 / 空位就绪）。
        std::shared_ptr<std::counting_semaphore<1000000>> data_sem{};
        std::shared_ptr<std::counting_semaphore<1000000>> space_sem{};
    };
    /// §22.1 第三本账估算：一个通道的**宿主对象**（`ChanObj` + 两个信号量）。
    /// 只数对象本身；`std::deque` 的块分配、`shared_ptr` 控制块、通道表的扩容
    /// 都不可见（见 `GcStats` 的"不计入"清单），所以这是下界估算。
    static constexpr std::uint64_t kChanHostBytes =
        sizeof(ChanObj) + 2 * sizeof(std::counting_semaphore<1000000>);

    /// 多个执行体/worker 共享的状态（F4-b2a）：线性内存、堆、宿主同步表、通道表。
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // alignas(64) 隔离 cache line 造成的填充是预期的
#endif
    
struct SharedState {
        rt::LinearMemory memory{};
        std::uint32_t heap_top{};
        std::vector<std::unique_ptr<std::mutex>> mutexes{};
        /// 全局资源（§6.2）：带 0x40000000 标记的句柄按全局下标懒创建。
        std::unordered_map<std::uint32_t, std::unique_ptr<std::mutex>> global_mutexes{};
        std::unordered_map<std::uint32_t, std::unique_ptr<std::condition_variable>> global_cvs{};
        std::deque<ChanObj> chans{};
        /// 通道表操作锁（deque 的引用稳定；临界区只做 buf 进出）。
        /// 以下高频原子字段各自占一条 cache line（alignas(64)）：否则 worker 的
        /// 每指令安全点读取会因相邻字段被别的线程写而反复失效（异构核上尤其明显）。
        alignas(64) std::atomic_flag chan_lock{};
        void lock_chan() {
            while (chan_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
        }
        void unlock_chan() { chan_lock.clear(std::memory_order_release); }
        /// F4-b2c：thread 型执行体任务（池任务完成时 release）。
        struct ThreadTask {
            std::binary_semaphore done{0};
            /// §6.1：`thread::spawn` 是宿主 `std::thread` 的投影——一个 spawn 一个真 OS 线程。
            std::thread th{};
            std::atomic<bool> joined{false};
            /// §6.9：线程 id（宿主线程 id 的哈希），线程启动时写入。
            std::atomic<std::uint64_t> tid{0};
            /// §6.9：线程名（`t.set_name` / `t.name`）；用共享指针避免与列表遍历竞争。
            std::shared_ptr<std::string> name{};
            /// §6.1 `park()/unpark()`：每线程一个"许可"（Go 语义：可以先给许可再 park）。
            /// 许可上限 1 由 `park_permits` 保证（unpark 只做 0→1 的 CAS），信号量只负责
            /// 唤醒——**不能**直接靠 release 计数，否则多次 unpark 会让后续 park 连醒几次。
            /// 这两个字段就放在槽位里（而不是按 token 索引的共享 map）：槽位插入发生在
            /// token 交给脚本之前，park/unpark 只需按下标定位，天然不需要新锁；
            /// 槽位销毁（thread_tasks 生命周期结束）时许可对象一起析构，不会悬垂。
            std::atomic<int> park_permits{0};
            std::shared_ptr<std::counting_semaphore<1000000>> park_sem{};
            /// §6.9：取消标志（token 表是唯一事实来源）。线程的 `Vm` 持有同一份
            /// `shared_ptr`，在解释器主循环的取消检查点上轮询。
            std::shared_ptr<ThreadFlags> flags{std::make_shared<ThreadFlags>()};
            /// §6.9：结束形态——线程因子取消而结束（`invoke` 返回 `E_RT_0408`）。
            /// `join()` 在 ABI 层把它作为返回值（0/1）交回；脚本层 `t.join()` 仍是 void
            /// （lower 对 `fiber_join` 的结果 `drop`，见 `thread_join` 的降级）。
            std::atomic<bool> cancelled{false};
        };
        std::vector<std::shared_ptr<ThreadTask>> thread_tasks{};
        /// 所有执行体共享的 stdout 缓冲（serialized worker 下无锁）。
        std::string output{};
        alignas(64) std::atomic_flag out_lock{};
        /// 线性内存堆分配锁（host_alloc 可能 grow；临界区只做游标/建页）。
        alignas(64) std::atomic_flag mem_lock{};
        void lock_mem() {
            while (mem_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
        }
        void unlock_mem() { mem_lock.clear(std::memory_order_release); }
        /// 当前有任务的 worker 数（GC 在 >0 时暂缓自动回收，b2d 换停止世界）。
        alignas(64) std::atomic<int> workers_active{0};
        /// 已提交但尚未完成的 thread 任务数（含排队中，用于跨线程通道阻塞）。
        alignas(64) std::atomic<int> threads_pending{0};
        /// worker 活跃期间被推迟的 GC 请求：等最后一个 worker 结束后补做。
        alignas(64) std::atomic<bool> gc_deferred{false};
        /// 停止世界（b2d3b2b2）：请求、已停车数。
        alignas(64) std::atomic<bool> gc_stop_request{false};
        alignas(64) std::atomic<int> gc_parked{0};
        /// 阶段 B：STW 轮次号。停车与"为哪一轮停的"必须绑定——全局 gc_parked 计数
        /// 在两次 STW 交叠时无法区分"这个 Vm 是为本轮停的，还是还停在上一轮"，
        /// 于是扫描可能落到一个已经在恢复执行的 Vm 上（ASan: container-overflow）。
        std::atomic<std::uint64_t> gc_stw_seq{0};
        /// F4 可观测性：**阻塞宿主线程**的次数（cv.wait/atomic.wait/futex/定时睡眠）。
        /// 协作式调度的目标是 0；这个计数让「哪些路径真的阻塞了」从推测变成可测数据，
        /// 也让 F4 改造前后可以直接对比（`--stats` 会打印）。
        alignas(64) std::atomic<std::uint64_t> blocked_host_waits{0};
        /// F4 可观测性：**执行体切换次数**（让出 → 选另一个可运行执行体）。
        /// 迁移/抢占落地前后，这个数字是判断「调度器真的在切换」的直接依据。
        alignas(64) std::atomic<std::uint64_t> context_switches{0};
        /// F4 跨 worker 待取池：所有 worker 共享（`FiberState` 是 Vm 私有类型，所以存 void*）。
        /// 用 MPMC 无锁队列（用户提供的 utils 实现）：交接虽是低频事件，但多 worker 并发读写，
        /// 无锁结构避免了「持锁时长」与「锁竞争」两类问题。
        std::deque<void*> steal_pool{};
        std::mutex steal_mu{};
        /// GC 事件纪元：stop 请求 / deferred / finalizer 入队时 +1。
        /// 执行体每指令只读它（relaxed，一条缓存行只读），变化时才进完整安全点，
        /// 把"每指令 4 次共享原子读 + 两次函数调用"降到一次读 + 本地比较。
        alignas(64) std::atomic<std::uint32_t> gc_epoch{0};
        /// 主执行体是否阻塞在 `join` 上（此时它的 ctx 稳定、不再 mutate）。
        /// worker 在「只有自己在跑 + 主执行体在 join」时可以**不停车**直接做完整回收
        /// （2026-11-26：否则长并行阶段的垃圾只能等主执行体下次分配才回收）。
        alignas(64) std::atomic<bool> main_blocked_in_join{false};
        /// 停车完成通知（§5.4）：每个执行体 park 后 release，STW 方按计数唤醒，
        /// 不再用 1ms 轮询（Mark/Sweep termination 收尾目标 < 0.5ms，TODO §4）。
        alignas(64) std::counting_semaphore<1000000> park_ready{0};
        /// 最近一次 STW 等待耗时（微秒）与轮数，供 gc_stats()/基准观测。
        std::atomic<std::uint64_t> gc_last_stw_us{0};
        /// 历史最大"停车到齐"等待（微秒）：STW 硬目标（<0.5ms）用它做验收，
        /// 只看"最近一次"会被恰好很短的那一轮掩盖。
        std::atomic<std::uint64_t> gc_max_stw_us{0};
        std::atomic<std::uint32_t> gc_stw_runs{0};
        /// cv 等待用信号量（按全局 cv 句柄懒创建；b2d 接 notify/wait）。
        std::unordered_map<std::uint32_t, std::shared_ptr<std::counting_semaphore<1000000>>> cv_sems{};
        /// F4-b2c：线性内存 futex（memory.atomic.wait/notify，§6.4）。
        /// AGENTS §0.1：每桶只有"原子等待计数 + counting_semaphore"，不用 mutex。
        /// 地址按 4 字节字哈希到固定桶；不同地址落到同一桶会产生**允许的**虚假唤醒
        /// （wasm 规范的 wait 本就要在调用方循环里重查）。
        static constexpr std::uint32_t kFutexBuckets = 256;
        struct FutexBucket {
            std::atomic<int> waiters{0};
            std::counting_semaphore<1000000> sem{0};
        };
        std::array<FutexBucket, kFutexBuckets> futex{};
        /// 网络句柄表（§8）：1 起下标；0 表示已关闭。跨 worker 共享（socket 属于进程）。
        std::vector<std::intptr_t> net_sockets{};
        alignas(64) std::atomic_flag net_lock{};
        void lock_net() {
            while (net_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
        }
        void unlock_net() { net_lock.clear(std::memory_order_release); }
        /// 当前在 exec 中的 Vm（停止世界 GC 的根集来源；b2d3b2b 用）。
        std::vector<Vm*> vms{};
        alignas(64) std::atomic_flag vm_lock{};
        void register_vm(Vm* vm) {
            while (vm_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
            vms.push_back(vm);
            vm_lock.clear(std::memory_order_release);
        }
        void unregister_vm(Vm* vm) {
            while (vm_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
            for (auto it = vms.begin(); it != vms.end(); ++it) {
                if (*it == vm) {
                    vms.erase(it);
                    break;
                }
            }
            vm_lock.clear(std::memory_order_release);
        }
        /// shared 全局：位图 + 共享单元（所有执行体/worker 同一格）。
        std::vector<bool> shared_global{};
        std::vector<std::uint64_t> shared_values{};
        /// GC 数据面的**唯一**锁：数据面下面这些容器是所有 worker 共享的，
        /// 锁必须跟着数据走。曾经锁在 `Vm::gc_thread_->mu`（每 Vm 一把），
        /// 两个 worker 并发分配 `@managed` 时用两把不同的锁保护同一个 vector ——
        /// 实测直接堆损坏（0xC0000374，FEAT-F4-GC-001 的最小复现 4×400）。
        /// AGENTS 0.1 例外：对象表/free 表/内存增长必须在同一临界区里保持一致，
        /// 且临界区内会调用 host_alloc（递归）；已登记 docs/deviations.md。
        std::recursive_mutex gc_mu{};
        /// 分区堆（§14 阶段 A）：每个执行线程一个分区。对象表/索引/自由表都是
        /// **分区私有**的，分配只取本分区锁（无争用），绝不出现保护所有分区的全局锁。
        /// §6.10：分区数不足时多线程**共享**分区（分区锁串行化，语义安全）；
        /// **0 号分区是正常分区**，不再是"兜底特例"（见 `publish_pages` 的 id+1 编码）。
        /// 锁序固定：分区锁 → `gc_mu`（`gc_mu` 只保护 finalizer/灰色队列/根集）。
        struct GcPartition {
            /// handle（载荷偏移）→ `objects` 下标。**开放寻址 + 线性探测**，刻意不用
            /// `std::unordered_map`：后者每插一条要 malloc 一个节点，而这张表只在
            /// "bump 一块新载荷"时写一次——分配热路径上的**逐条 malloc** 实测是
            /// 单次分配成本的大头（10 万级对象时有数百纳秒/条），而且表增长时还要
            /// 反复 rehash 搬节点。开放寻址只在装填率超 70% 时整体翻倍重建，
            /// 平摊 O(1)，且全程没有分配器调用。
            /// 语义与旧表**完全一致**：键 = 载荷偏移（不会是 0，故 0 当空槽），
            /// 值 = objects 下标；条目**只增不删**（对象释放后偏移与下标都不变，
            /// 复用时沿用同一条），因此不需要删除/tombstone。
            struct GcIndex {
                std::vector<std::uint32_t> keys{};
                std::vector<std::uint32_t> vals{};
                std::size_t used{};
                static constexpr std::size_t kMinCap = 64;
                [[nodiscard]] static auto hash_of(std::uint32_t k) noexcept -> std::size_t {
                    auto h = static_cast<std::uint64_t>(k);
                    h ^= h >> 16;
                    h *= 0x9E37'79B1'7F4A'7C15ull;
                    return static_cast<std::size_t>(h ^ (h >> 32));
                }
                void place(std::uint32_t k, std::uint32_t v) {
                    const auto mask = keys.size() - 1;
                    auto i = hash_of(k) & mask;
                    while (keys[i] != 0) {
                        if (keys[i] == k) {
                            vals[i] = v;  // 同键覆盖（防御性：正常不会发生）
                            return;
                        }
                        i = (i + 1) & mask;
                    }
                    keys[i] = k;
                    vals[i] = v;
                    ++used;
                }
                void rehash(std::size_t cap) {
                    const auto old_keys = std::move(keys);
                    const auto old_vals = std::move(vals);
                    keys.assign(cap, 0);
                    vals.assign(cap, 0);
                    used = 0;
                    for (std::size_t i = 0; i < old_keys.size(); ++i) {
                        if (old_keys[i] == 0) continue;
                        place(old_keys[i], old_vals[i]);
                    }
                }
                void insert(std::uint32_t k, std::uint32_t v) {
                    if (keys.empty()) rehash(kMinCap);
                    else if ((used + 1) * 10 >= keys.size() * 7) rehash(keys.size() * 2);
                    place(k, v);
                }
                [[nodiscard]] auto find(std::uint32_t k, std::uint32_t& out) const -> bool {
                    if (keys.empty()) return false;
                    const auto mask = keys.size() - 1;
                    auto i = hash_of(k) & mask;
                    while (keys[i] != 0) {
                        if (keys[i] == k) {
                            out = vals[i];
                            return true;
                        }
                        i = (i + 1) & mask;
                    }
                    return false;
                }
            };
            std::recursive_mutex mu{};
            std::vector<GcObject> objects{};
            GcIndex index{};
            /// 自由块队列（存 `objects` 下标）。**FIFO + 环形游标**：
            /// 取块从 `free_head` 走、放块 `push_back`，两者都是 O(1)。
            /// 旧实现是"从头线性找第一个够大的 + erase(begin+k)"——取空 N 块要
            /// 搬 N²/2 次元素（每块 4 字节），一轮清扫后动辄上万块，是 GB 级 memmove。
            /// 之所以仍然保持**先进先出**（而不是从尾部 LIFO 弹）：取块顺序会改变
            /// 句柄偏移的复用次序，而根扫描对栈上的**陈旧句柄**是保守的——顺序一变，
            /// 恰好被陈旧字"指到"的活对象就变了。实测（CUPEL_GC_STRESS=1，
            /// `gc.automatic_collection_on_pressure`）：LIFO 下 2 万次短命分配
            /// 结束时残留 66 个对象（528 字节），FIFO 下为 0，与改动前一致。
            /// 语义与旧实现完全一致：任何 `size ≥ 请求` 的块都能复用。
            std::vector<std::uint32_t> free{};
            std::size_t free_head{};
            [[nodiscard]] auto free_count() const noexcept -> std::size_t {
                return free.size() - free_head;
            }
            void free_push(std::uint32_t slot) {
                free.push_back(slot);
                // 已消费的前缀按需压实（否则"稳态下永不清空"会无界增长）。
                // 摊还 O(1)：每次搬运至少摊到 512 次 push 上。
                if (free_head >= 512 && free_head * 2 >= free.size()) {
                    free.erase(free.begin(),
                               free.begin() + static_cast<std::ptrdiff_t>(free_head));
                    free_head = 0;
                }
            }
            /// 弹出队首（FIFO）。调用方保证 `free_count() > 0`。
            [[nodiscard]] auto free_pop_front() -> std::uint32_t {
                const auto slot = free[free_head++];
                if (free_head == free.size()) {
                    free.clear();
                    free_head = 0;
                }
                return slot;
            }
            /// 从队中删除第 `pos` 个（相对 `free_head`）已选中的块：与队尾交换后弹尾，
            /// 仍是 O(1)，且不移动其余元素。
            void free_take_at(std::size_t pos) {
                free[pos] = free.back();
                free.pop_back();
                if (free_head >= free.size()) {
                    free.clear();
                    free_head = 0;
                }
            }
            std::uint32_t arena_cur{};
            std::uint32_t arena_end{};
            /// 分区下标（= 在 `gc_parts` 里的位置）。**不是**页属主的编码值：
            /// `publish_pages` 存的是 `id + 1`，因为 0 要留给"非托管页"。
            std::uint32_t id{};
            std::uint64_t total_bytes{};
            std::uint64_t live_bytes{};
            std::uint64_t alloc_since{};
        };
        /// §6.1：线程数上限的默认值（`CUPEL_MAX_THREADS` 可覆盖）。
        static constexpr std::int64_t kDefaultMaxThreads = 256;
        /// §6.10：分区数上限 = 线程上限 + 主执行体 = 257。分区**不再有 0 号兜底特例**：
        /// 0 号与其它分区完全等价（页属主编码 id+1），因此"线程数 > 分区数"只会让
        /// 多个线程**共享**分区（分区锁串行化），不会再把对象放进一个
        /// "标记阶段被整体忽略"的分区。
        static constexpr std::uint32_t kGcPartitionMax =
            static_cast<std::uint32_t>(kDefaultMaxThreads) + 1;
        static_assert(kGcPartitionMax > static_cast<std::uint32_t>(kDefaultMaxThreads),
                      "§6.10：分区数必须 > 线程上限（否则只能靠共享分区，失去无争用分配）");
        static_assert(kGcPartitionMax + 1u <= 0xFFFFu,
                      "页属主表用 uint16 存 id+1，分区数必须留出可编码余量");
        static constexpr std::uint32_t kGcPageShift = 14;       // 16 KiB 页属主粒度
        static constexpr std::uint32_t kGcPageCount = 1u << (32u - kGcPageShift);
        /// 实际分区数（构造时定；`CUPEL_GC_PARTITIONS` 只能**下调**，测试用）。
        std::uint32_t gc_partition_count{kGcPartitionMax};
        /// 分区数组：**一次分配、就地构造**。`GcPartition` 含 `recursive_mutex`
        /// （不可移动），所以不能用 `std::vector<GcPartition>`；`unique_ptr<T[]>` 只
        /// 付一次分配器调用，`std::array<unique_ptr<...>>` 则是每个元素一次 malloc。
        std::unique_ptr<GcPartition[]> gc_parts{};
        /// 轮转取模的起点（0 号分区也是正常分区，所以从 0 开始）。
        std::atomic<std::uint32_t> gc_next_part{0};
        /// handle（线性内存偏移）→ 分区 id **+1**：分配时 release 发布，标记时 acquire 读。
        /// 0 = 该页**从未**由 GC 分区分配（非托管页）。0 号分区编码成 1，于是
        /// "分区 0"与"非托管"不再混淆——这正是 §6.10 65+ 线程隐患的根因。
        std::vector<std::uint16_t> page_owner{};
        /// 进程内唯一实例号：`part()` 的线程局部缓存用它做身份校验。
        /// 不能用 `this` 指针——SharedState 释放后地址会被下一个实例复用（ABA），
        /// 缓存会命中**已释放**的旧分区（2026-11-26 实测：整份 lang 套件跑完即随机崩溃）。
        static inline std::atomic<std::uint64_t> s_next_instance{1};
        std::uint64_t instance_id{s_next_instance.fetch_add(1, std::memory_order_relaxed)};
        SharedState() {
            gc_partition_count = partitions_from_env();
            gc_parts = std::make_unique<GcPartition[]>(gc_partition_count);
            for (std::uint32_t i = 0; i < gc_partition_count; ++i) {
                gc_parts[i].id = i;
            }
            page_owner.assign(kGcPageCount, 0);
        }
        /// §6.10：分区数 = 线程上限 + 主执行体（257）。`CUPEL_GC_PARTITIONS` 只允许
        /// **下调**，让"线程多于分区"能在 8 个线程、上限 4 下确定性复现（测试用）；
        /// 下调后线程按 `i % N` 共享分区——安全但有争用，生产别低于并发线程数。
        [[nodiscard]] static auto partitions_from_env() -> std::uint32_t {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)  // getenv 只读环境变量，无需 _dupenv_s 分配
#endif
            std::uint32_t n = kGcPartitionMax;
            if (const char* env = std::getenv("CUPEL_GC_PARTITIONS"); env != nullptr) {
                try {
                    const auto v = std::stoll(env);
                    if (v >= 1) {
                        n = static_cast<std::uint32_t>(std::min<std::int64_t>(
                            v, static_cast<std::int64_t>(kGcPartitionMax)));
                    }
                } catch (...) {
                    // 非法值按默认处理，不改变语义
                }
            }
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
            return n;
        }
        /// 页属主的原始编码（id+1；0 = 非托管）。
        [[nodiscard]] auto page_owner_of(std::uint32_t handle) -> std::uint16_t {
            const auto idx = handle >> kGcPageShift;
            if (idx >= page_owner.size()) return 0;
            return std::atomic_ref<std::uint16_t>(page_owner[idx]).load(std::memory_order_acquire);
        }
        /// handle 所属的分区；`nullptr` = 非托管页（从未由 GC 分区分配）。
        /// 所有"这对象归哪个分区"的判定都走这里，避免各处自己解释 0 的含义。
        [[nodiscard]] auto part_of_handle(std::uint32_t handle) -> GcPartition* {
            const auto tag = page_owner_of(handle);
            if (tag == 0) return nullptr;
            const auto id = static_cast<std::uint32_t>(tag - 1);
            if (id >= gc_partition_count) return nullptr;  // 防御：不属于本实例的页
            return &gc_parts[id];
        }
        void publish_pages(std::uint32_t begin, std::uint32_t end, std::uint32_t id) {
            if (end <= begin) return;
            const auto first = begin >> kGcPageShift;
            const auto last = (end - 1) >> kGcPageShift;
            // id+1：0 号分区发布成 1，`0` 于是只表示"非托管页"（§6.10）。
            const auto tag = static_cast<std::uint16_t>(id + 1);
            for (auto pg = first; pg <= last && pg < page_owner.size(); ++pg) {
                std::atomic_ref<std::uint16_t>(page_owner[pg]).store(tag, std::memory_order_release);
            }
        }
        std::vector<FinalizerJob> gc_jobs{};
        /// finalizer 队列长度（原子发布）：安全点在每条指令上先读它，
        /// 队列为空时不再每指令去抢 `shared_->gc_mu`（22 worker 下的热点）。
        alignas(64) std::atomic<std::uint32_t> gc_jobs_pending{0};
        std::atomic<std::uint64_t> gc_total_bytes{0};
        std::atomic<std::uint64_t> gc_live_bytes{0};
        /// 阶段 B：根快照的分片轮转下标（只在持 gc_mu 的根快照里改）。
        std::size_t gc_root_shard{0};
        /// 阶段 B：跨 Vm 成功偷取灰色任务次数（>0 说明标记确实并行，而不是只有一个
        /// 发起者在跑）。供 GcStats/测试观测。
        std::atomic<std::uint64_t> gc_mark_steals{0};
        /// 阶段 B：本轮标记的发起者（共享状态实例号），用于统计"别的执行体参与了多少标记"。
        std::atomic<std::uint64_t> gc_starter_id{0};
        /// 阶段 B：非发起者完成的标记对象数——>0 就是"标记真的并行"的直接证据。
        std::atomic<std::uint64_t> gc_mark_by_others{0};
        /// **写屏障原子化（F4-b2d）**：SATB 批次的共享发布改成**无锁 chunk 栈**。
        ///
        /// 旧实现是 `std::vector<uint32_t> gc_satb_shared` + `gc_mu`：标记期间每 64 次屏障
        /// 就要抢一次**全局锁**，等于给 mutator 的句柄写操作串行化——这是"并发标记反而更慢"
        /// 的主因。现在：各 Vm 把本地批次装进 chunk，用 CAS 压进 `satb_head`；
        /// 标记线程一次 `exchange(nullptr)` 取走整串。**热路径上没有锁**。
        struct SatbChunk {
            std::atomic<SatbChunk*> next{nullptr};
            std::uint32_t n{0};
            std::uint32_t words[Vm::kSatbChunkCap]{};
        };
        std::atomic<SatbChunk*> satb_head{nullptr};   ///< 待标记（MPSC 压入，单消费者整串取走）
        std::atomic<SatbChunk*> satb_free{nullptr};   ///< 回收池（标记线程归还，发布者取用）
        /// 在途屏障调用数。**关闸协议**的两端之一：标记线程决定收尾时先置 `satb_closing`，
        /// 再等它归零，然后做最后一次 drain——保证"已经读到 phase==1 的屏障"不会被漏掉。
        std::atomic<std::uint32_t> satb_inflight{0};
        /// 关闸标志：置位后新的屏障调用直接返回（它们看到的是"标记已结束"的语义）。
        std::atomic<bool> satb_closing{false};
        /// 诊断探针：标记线程当前停在哪个阶段（阶段*100000 + 分区号）。
        /// `std::stacktrace` 只能打**当前**线程的栈，拿不到"卡住的另一条线程"；
        /// 所以改成让卡住的那条线程**把自己的位置写进原子量**，看门狗读它即可定位。
        std::atomic<std::uint64_t> gc_marker_stage{0};
        /// chunk 的所有权池：只在**回收栈为空**时才追加（低频），因此可以用一把
        /// 已有的低频锁保护，不进热路径。chunk 本身由 unique_ptr 持有，随 SharedState 释放。
        std::vector<std::unique_ptr<SatbChunk>> satb_arena{};
        /// §4.2/§5.1（v0.21 硬约束）：**染色反转**的堆级颜色位。
        /// 三色 = 「对象 1 bit 标记位 × 本翻转位」：`marked == color` 即本轮已标（黑），
        /// 不等即白。每轮 GC 只 `color ^= 1`（O(1)），**禁止**遍历对象清零标记位。
        std::atomic<std::uint32_t> gc_color{0};
        /// 翻轮次数（= 已完成标记轮数，供测试与诊断）。
        std::atomic<std::uint64_t> gc_color_flips{0};
        /// F4：交接出去但还没跑完的执行体数。main 侧的通道接收靠它判断"是否还有外部
        /// 生产者"——否则会在 producer 还没被 worker 取走时就报"通道为空且未关闭"。
        std::atomic<std::int64_t> handoff_pending{0};
        /// §14：墓地机制的可观测计数（退役数 / 真正销毁数）。
        std::atomic<std::uint64_t> gc_vm_retired{0};
        std::atomic<std::uint64_t> gc_vm_reaped{0};
        /// §6.1：复用退役 Vm 的次数（spawn 固定开销的证据）。
        std::atomic<std::uint64_t> gc_vm_reused{0};
        /// §6.1：观测到的**不同宿主线程**数（"spawn 是真 OS 线程投影"的机器证据）。
        std::atomic<std::uint64_t> distinct_threads{0};
        std::atomic_flag thread_ids_lock{};
        std::vector<std::size_t> thread_ids{};
        /// §6.3：已 detach、可能还在跑的线程数。进程/运行退出前要等它们结束
        /// （否则 SharedState 先销毁、线程还在用）。
        std::atomic<std::int64_t> detached_running{0};
        /// §6.1：当前存活线程数（默认上限 256，`CUPEL_MAX_THREADS` 可覆盖）。
        std::atomic<std::int64_t> live_threads{0};
        std::int64_t max_threads{kDefaultMaxThreads};
        /// §14：退役的 worker Vm。GC 快照/根扫描持有裸 `Vm*`，若 worker Vm 在运行期销毁，
        /// 扫描侧就会读到已释放内存（ASan 实测 heap-use-after-free：`gc_start_async`
        /// 遍历快照读 `v->gc_thread_`）。所以 worker Vm 在任务结束时**不销毁**，
        /// 而是退役到这里；只有"无标记、无快照、无活跃 worker"时才清空。
        std::vector<std::shared_ptr<Vm>> vm_graveyard{};
        /// §6.1：退役 Vm 的**可复用**自由表。spawn 的全部固定开销里，"新建 Vm +
        /// 重新分配它的一堆 vector"占大头；复用退役对象能把这块摊掉。
        std::vector<std::shared_ptr<Vm>> vm_free{};
        /// 退役列表的互斥（低频：每个 thread 任务一次，不在热路径上）。
        std::atomic_flag graveyard_lock{};
        /// F4：执行体**交接**给其它 worker 的次数（调度器 §13 的"池不再是空的"证据）。
        std::atomic<std::uint64_t> fiber_handoffs{0};
        /// 阶段 B：屏障被调用的总次数（不管是否在标记期）——验证"代码生成确实接线了"。
        std::atomic<std::uint64_t> gc_barrier_calls{0};
        /// 阶段 B：SATB 屏障批量发布的观测（条目数 / 发布次数）。
        std::atomic<std::uint64_t> gc_satb_items{0};
        std::atomic<std::uint64_t> gc_satb_flushes{0};
        /// 阶段 B：worker 活跃期启动的并发标记轮数。
        std::atomic<std::uint64_t> gc_concurrent_starts{0};
        /// 阶段 B：**全局** STW 归属。原先 `stw_owner_` 是每 Vm 的局部标记，两个 worker
        /// 同时发起回收时会互相等对方停车，白等 200ms 再退避。这里用 CAS 抢一把。
        std::atomic<bool> gc_stw_owner{false};
        /// 阶段 B：worker 主动发起 STW 的节流阀（字节）。worker 每次分配都检查目标，
        /// 不加节流会在 8 worker 下退化成"一直在停车"。每跨过 4×goal 才允许发起一次。
        std::atomic<std::uint64_t> gc_stw_allow_bytes{4 * 1024 * 1024};
        /// §22.1 第二本账：容器/字符串存储的累计字节（`cupel.alloc`）。
        std::atomic<std::uint64_t> stats_storage_bytes{0};
        /// §22.1 第一本账：**用户图类型对象**的累计分配字节（只增），由
        /// `cupel.alloc_graph` 在分配点累加。语义上不再等于 GC 分区累计
        /// （`total_bytes` 仍是"GC 堆里一切 gc_alloc 的载荷"；lower 产物全部走
        /// `alloc_graph`，所以二者相等；手工模块直调 `gc_alloc` 时 graph 会更小）。
        std::atomic<std::uint64_t> stats_graph_bytes{0};
        /// §22.1 第三本账：运行时内部对象的**累计分配**字节（只增）。
        /// 覆盖：闭包环境 / channel 缓冲与宿主对象 / fiber 栈容量 / ThreadTask /
        /// 宿主 mutex 与信号量 / optional 箱子。口径见 `GcStats` 的注释。
        std::atomic<std::uint64_t> stats_runtime_bytes{0};
        /// §22.1 第三本账的**当前占用**字节：累计分配里尚未释放的部分。
        /// 不回收的对象（闭包环境/通道/宿主表）同时计入累计与当前；fiber 栈在
        /// `FiberState` 销毁或执行体队列清空时从这里扣回，因此本值可以下降。
        std::atomic<std::uint64_t> stats_runtime_live_bytes{0};
        std::atomic<std::uint32_t> gc_runs{0};
        std::unordered_set<std::uint32_t> gc_roots{};
        // —— §22.3.1 第 6 条：`static` 局部的退出期逆序析构 ——
        /// 一次登记：静态槽地址 + 析构 thunk 的 wasm 函数索引。
        struct StaticDtor {
            std::uint32_t addr{};
            std::uint32_t fn{};
        };
        /// 按**初始化完成顺序**追加；退出期从尾部往前调用（LIFO）。
        /// 为什么放在 `SharedState`（而不是每个 `Vm` 各一份）：静态槽在线性内存里，
        /// 而线性内存与 `SharedState` 同寿——`fork_for_thread` 出来的 worker Vm 共享
        /// 同一份内存、同一个静态对象，所以"每个 worker 各销毁一份"会双重析构。
        /// 归属规则：只有**创建** SharedState 的 Vm（`owns_shared_`）在 `_start`
        /// 返回后/析构时执行析构；worker Vm 只登记、从不收尾。
        std::vector<StaticDtor> static_dtors{};
        /// 保护 `static_dtors` 与 `statics_finalized`。登记每个 static 只发生一次
        /// （guard 的 CAS 0→1 只有一个赢家），不在热路径上；用 atomic_flag 自旋锁
        /// 而不是 mutex：临界区只有一次 push_back，且不与任何解释器调用/等待重叠。
        std::atomic_flag static_lock{};
        /// 收尾只跑一次（正常 `run()` 一次；`~Vm` 再调用时直接返回）。
        bool statics_finalized{false};
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    /// 从回收栈取一个 SATB chunk（池空则新建，低频）。
    [[nodiscard]] auto acquire_satb_chunk() -> SharedState::SatbChunk*;
    /// 把一串 chunk 的字并入 `ts.gray`，并把 chunk 归还回收栈（单消费者）。
    auto drain_satb_chunks() -> std::size_t;

    std::shared_ptr<SharedState> shared_{std::make_shared<SharedState>()};
    /// §22.3.1 第 6 条：本 Vm 是否**拥有** `shared_`（只有 `instantiate()` 造出来的
    /// 主 Vm 是 true）。worker Vm 由 `fork_for_thread` 共享同一份 SharedState，
    /// 不能各自跑一遍 static 退出析构（静态对象全局只有一份）。
    bool owns_shared_{false};
    /// 本执行线程的 GC 分区：分配只碰它（无全局锁）。线程 ↔ 分区按需绑定一次，
    /// 下标 = **轮转取模**：分区数不足时多个线程共享一个分区（由分区锁串行化，
    /// 语义安全）；0 号分区与其它分区等价，因此**没有**"超限回落到特殊分区"的路径
    /// —— 那条路径曾把对象放进 `page_owner == 0` 的页，标记阶段整片忽略（§6.10）。
    [[nodiscard]] auto part() -> SharedState::GcPartition& {
        struct Cache {
            std::uint64_t id{};
            SharedState::GcPartition* part{};
        };
        static thread_local Cache cache{};
        if (cache.id != shared_->instance_id) {
            cache.id = shared_->instance_id;
            const auto i = shared_->gc_next_part.fetch_add(1, std::memory_order_relaxed) %
                           shared_->gc_partition_count;
            cache.part = &shared_->gc_parts[i];
        }
        return *cache.part;
    }
    [[nodiscard]] static auto now_ms() -> std::int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    /// 阻塞到定时通道的截止点（顺序执行体下"等待"就是睡在就绪检查里，§15.4）。
    static void wait_timer(const ChanObj& c) {
        const auto now = now_ms();
        if (now < c.deadline_ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds(c.deadline_ms - now));
        }
    }
    /// 宿主注册表（§9）：为空 = 这个 VM 不认识任何宿主模块。
    const abi::HostSchema* host_schema_{nullptr};
    abi::HostInvoker host_invoker_{};
    /// 运行时链接器（§8）：脚本模块导入的分发器（`bind_modules` 安装；为空 = 未链接）。
    abi::HostInvoker module_invoker_{};
    /// 导入的宿主符号在 bind_host 时解析一次：避免每次调用都 std::format + 线性查找
    /// （§9.8 调用开销预算的第一刀）。
    std::vector<std::string> import_qualified_{};
    std::vector<const abi::HostSymbol*> import_syms_{};
    /// 宿主调用的上下文：bind_host 时构造一次，之后只切换 TLS 指针。
    abi::HostContext host_ctx_{};
    [[nodiscard]] auto chan_of(std::uint32_t handle) -> ChanObj* {
        if (handle == 0 || handle > shared_->chans.size()) return nullptr;
        return &shared_->chans[handle - 1];
    }
    /// cv 等待信号量（按句柄懒创建，锁保护 map）。
    auto cv_sem_of(std::uint32_t handle)
        -> std::shared_ptr<std::counting_semaphore<1000000>> {
        shared_->lock_chan();
        auto& slot = shared_->cv_sems[handle];
        if (!slot) {
            slot = std::make_shared<std::counting_semaphore<1000000>>(0);
            // §22.1 第三本账：cv / atomic.wait 的等待信号量（懒创建，每句柄一个）。
            note_runtime_alloc(sizeof(std::counting_semaphore<1000000>));
        }
        auto sem = slot;
        shared_->unlock_chan();
        return sem;
    }
    auto atomic_sem_of(std::uint32_t gi)
        -> std::shared_ptr<std::counting_semaphore<1000000>> {
        return cv_sem_of(0x2000'0000u | gi);
    }
    /// 与 ctx_.stack 平行的"可能是 GC 句柄"标记（F3 操作数栈根位图）。
    /// 与 ctx_.locals 平行的句柄标记（参数/局部）。
    static constexpr std::uint32_t kNoFunc = 0xFFFF'FFFFu;
    static constexpr std::uint32_t kNoCallback = 0xFFFF'FFFFu;
    /// thread 型任务的 token 标记（低位是 thread_tasks 下标）。
    static constexpr std::uint32_t kThreadTokenBit = 0x4000'0000u;
    std::vector<std::uint32_t> table_funcs_{};  // 表 0：vtable（虚派发的 call_indirect 目标）
    /// 表 1：funcref（函数值 `(T) -> R` 的槽）。槽 0 是「空函数值」。
    std::vector<std::uint32_t> funcref_funcs_{};
    /// bulk memory：被动数据段是否已被 `data.drop` 丢弃（下标与 `module_->data` 对齐）。
    /// 丢弃后该段长度视为 0：`memory.init` 从它取任何非零字节数都会 OOB trap（§3.3.1.9）。
    std::vector<bool> data_dropped_{};
    /// mutator 进度的本地刻度：每 64 条指令才发布一次 steps（跨核 RMW 太贵）。
    std::uint32_t gc_tick_{0};
    std::uint32_t reap_tick_{0};  ///< §14：墓地清理的节流计数
    /// 已处理到的 GC 事件纪元（每指令比较，避免重复进入安全点）。
    std::uint32_t gc_seen_epoch_{0};
    /// §6.9 当前线程的取消标志（spawn 出来的线程指向自己 `ThreadTask` 的那一份；
    /// 主执行体持有自己的一份，永远不会被 `t.cancel()` 置位）。取消检查点每 32 条
    /// 指令读一次 `flags_->cancel`。
    std::shared_ptr<ThreadFlags> flags_{std::make_shared<ThreadFlags>()};
    /// §6.9 entersyscall 的"下一跳是系统调用"标记：`t.blocking()` 在**本线程**的
    /// 宿主调用边界上置真；紧随其后的那次宿主导入调用进入时消费它并置
    /// `gc_thread_->blocking_active`（只有本线程读写，不需要原子）。
    bool blocking_armed_{false};
    /// §9.4：本次宿主导入调用已经把异常交给了脚本 catch（`do_throw` 成功）。
    /// call / call_indirect 看到它必须 `continue` —— 此时 `ctx_.frames` 已经被
    /// `do_throw` 回退到 catch 所在帧，调用点手里的 `fr` 引用已悬垂。
    bool host_raised_{false};
    /// 阶段 B：本 Vm 自上次主动发起 STW 以来累计分配的对象字节（节流用；Vn 本地，
    /// 分配热路径上只做一次加法）。分区里的 `alloc_since` 每次清扫都会清零，
    /// 不能用来做"每 4 MiB 才停一次车"的节流判据。
    std::chrono::steady_clock::time_point gc_last_stw_try_{};
    /// STW 期间的 Vm 快照（停车计数与根扫描必须针对同一批执行体）。
    std::vector<Vm*> vms_snapshot_{};
    /// 快照是否有效：只有 STW 路径会设它，扫描后立即清除。
    bool snapshot_valid_{false};

    /// 本 Vm 的身份号（阶段 B：判断"这轮标记是我发起的吗"，用来统计并行参与度）。
    std::uint64_t vm_id_{[] {
        static std::atomic<std::uint64_t> seq{1};
        return seq.fetch_add(1, std::memory_order_relaxed);
    }()};
    /// 阶段 B 的偷取起点：轮转避免所有 assist 都盯着同一个受害者。
    std::size_t gc_victim_{0};

    // —— GC 状态（§5）：数据面 + 并发控制面 ——
    /// 并发 GC 的控制面。放在 unique_ptr 里，Vm 仍可移动（移动前先 join）。
    /// **锁不在这里**：数据面是 `SharedState` 的，锁也必须是（`SharedState::gc_mu`）——
    /// 每 Vm 一把锁保护共享容器等于没有保护（见 FEAT-F4-GC-001）。
    struct GcThreadState {
        std::thread worker{};            ///< 标记线程（每轮一个，join 后复位）
        std::atomic<int> phase{0};       ///< 0 idle / 1 marking / 2 sweeping
        std::vector<std::uint32_t> barrier{};  ///< SATB 屏障缓冲（shared_->gc_mu 保护）
        std::atomic<std::uint64_t> steps{0};   ///< mutator 已执行指令数（重叠判定）
        std::atomic<std::uint32_t> concurrent_cycles{0};
        /// 阶段 B：本 Vm 的 SATB 本地批次缓冲（只有本 Vm 写，因此无需加锁）。
        std::vector<std::uint32_t> satb_local{};
        /// 阶段 B：本 Vm 当前"为第几轮 STW"停着（0 = 没停）。停车到齐按它逐 Vm 判定。
        std::atomic<std::uint64_t> parked_seq{0};
        /// 阶段 B：本 Vm 正在退出（已解注册、即将销毁）。
        /// STW 若持有更早的 Vm 快照，里面的指针会悬垂（ASan: unknown-crash 读到已释放内存）。
        /// 退出时置位，STW 把它当成"已满足停车"且**不扫描**它。
        std::atomic<bool> leaving{false};
        /// 本 Vm 当前是否阻塞在 `join` 上（停车到齐的计数必须逐个 Vm 判断）。
        /// 放在这里而不是 Vm 里：Vm 要可移动，std::atomic 成员会删掉移动构造。
        std::atomic<bool> in_join{false};
        /// §6.9 entersyscall：本 Vm 正处在一个**已申报的**系统调用里。
        /// `t.blocking()` 之后的那次宿主导入调用进入时置真、返回时置假（见
        /// `invoke_host` 的 `SyscallScope`）。STW 的停车达成判定可以跳过本 Vm：
        /// 此刻解释器不在跑、`ctx_` 是冻结的（根扫描安全），而该调用承诺不碰堆。
        std::atomic<bool> blocking_active{false};
        std::uint64_t mark_start_steps{};
        /// 共享灰色队列（worker 与 GC assist 都从这里取活）。
        std::vector<std::uint32_t> gray{};
        /// 正在扫描的 assist 数量：worker 必须等它归零才能切 sweep。
        std::uint32_t assist_active{0};
        std::uint64_t assist_marks{0};
        std::uint64_t assist_calls{0};
        /// GOGC：下一次触发的分配目标 = 上次存活 × (100+percent)/100，下限 64 KiB。
        std::uint64_t goal_bytes{64 * 1024};
        std::uint32_t gogc_percent{100};
    };
    std::unique_ptr<GcThreadState> gc_thread_{std::make_unique<GcThreadState>()};
};

/// F4-b2e：每 worker 一个本地双端队列 + 空闲时从别人**前端**偷任务。
/// AGENTS §0.1：队列锁用 atomic_flag 自旋，唤醒用 counting_semaphore，
/// 完成用 binary_semaphore；不使用 mutex/condition_variable。
class WorkerPool {
public:
    explicit WorkerPool(unsigned workers = 0) {
        if (workers == 0) {
            workers = std::thread::hardware_concurrency();
            if (workers == 0) workers = 1;
        }
        queues_.reserve(workers);
        wake_.reserve(workers);
        for (unsigned i = 0; i < workers; ++i) {
            queues_.push_back(std::make_unique<WorkerQueue>());
            wake_.push_back(std::make_unique<std::counting_semaphore<>>(0));
        }
        threads_.reserve(workers);
        for (unsigned i = 0; i < workers; ++i) {
            threads_.emplace_back([this, i] { worker_loop(i); });
        }
    }
    WorkerPool(const WorkerPool&) = delete;
    auto operator=(const WorkerPool&) -> WorkerPool& = delete;
    ~WorkerPool() {
        stop_.store(true, std::memory_order_release);
        for (auto& w : wake_) w->release();
        for (auto& t : threads_) {
            if (t.joinable()) t.join();
        }
    }

    void submit(std::function<void()> fn) {
        const auto n = queues_.size();
        const auto idx = static_cast<std::size_t>(next_.fetch_add(1, std::memory_order_relaxed)) % n;
        // 先计数再入队：否则 worker 可能在 pending_++ 之前就执行并 fetch_sub，
        // 把计数减到下溢，wait_idle 会提前返回（FEAT-SCHED-003 偶发 399/400）。
        pending_.fetch_add(1, std::memory_order_acq_rel);
        submitted_.fetch_add(1, std::memory_order_acq_rel);
        {
            auto& q = *queues_[idx];
            q.lock();
            q.tasks.push_back(std::move(fn));
            q.unlock();
        }
        // 唤醒必须与队列配对：用全局信号量时，被唤醒的 worker 可能不是队列主人，
        // 它于是去偷别人**还没开始**的任务，导致一个 worker 连跑两个任务、makespan 翻倍
        // （2026-11-27 实测：8 任务 makespan 在 85–449ms 之间乱跳，而 8 个独立进程稳定在 108–126ms）。
        wake_[idx]->release();
    }

    /// 等所有已提交任务完成（单等待者语义；调度器只有一个消费者）。
    void wait_idle() {
        // 完成计数 + 信号量：每完成一个任务释放一次，直到 done 覆盖调用时的已提交数。
        // 不依赖 pending==0 的瞬时值，避免最后一条任务与等待者之间的竞态。
        const auto target = submitted_.load(std::memory_order_acquire);
        while (done_.load(std::memory_order_acquire) < target) {
            idle_.acquire();
        }
    }

    [[nodiscard]] auto size() const noexcept -> std::size_t { return threads_.size(); }
    [[nodiscard]] auto stolen() const noexcept -> std::uint64_t {
        return stolen_.load(std::memory_order_relaxed);
    }

private:
    struct WorkerQueue {
        std::deque<std::function<void()>> tasks{};
        std::atomic_flag flag{};
        void lock() {
            while (flag.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
        }
        void unlock() { flag.clear(std::memory_order_release); }
    };

    /// 可选的 CPU 亲和（`CUPEL_PIN_CPUS=1`）：把每个 worker 钉到不同的物理核上。
    /// 本机是 6P+8E+2LP 异构核，不钉核时 8 个 worker 可能挤在 E/LP-E 上，
    /// 扩展比测出来毫无意义（见 docs/internals/performance.md）；钉核只影响测量，不改语义。
    static void pin_worker(unsigned me) {
        const char* env = env_get("CUPEL_PIN_CPUS");
        if (env == nullptr || env[0] == '0' || env[0] == 0) return;
        const auto ncpu = std::thread::hardware_concurrency();
        if (ncpu == 0) return;
        // 取值语义：
        //   1          → 历史行为：worker i 钉到逻辑 CPU i（异构机上会挤在 P/E 混合位置）；
        //   2,3,...,9  → 逗号分隔的显式 CPU 列表，第 i 个 worker 取 list[i % n]。
        // 后者是为了把 8 个 worker 钉到**同一类核**上（本机 E 核 = CPU 2..9），
        // 这样扩展比才是在同构 8 核上测的（见 docs/internals/performance.md）。
        std::vector<unsigned> pin_list{};
        if (!(env[0] == '1' && env[1] == 0)) {
            const std::string_view spec{env};
            std::size_t i = 0;
            while (i < spec.size()) {
                std::size_t j = spec.find(',', i);
                if (j == std::string_view::npos) j = spec.size();
                unsigned v = 0;
                bool digits = false;
                for (std::size_t k = i; k < j; ++k) {
                    if (spec[k] < '0' || spec[k] > '9') return;  // 非法列表：不钉核
                    v = v * 10 + static_cast<unsigned>(spec[k] - '0');
                    digits = true;
                }
                if (digits) pin_list.push_back(v);
                i = j + 1;
            }
            if (pin_list.empty()) return;
        }
        const auto pinned_cpu = [&] {
            if (pin_list.empty()) return me % ncpu;
            return pin_list[me % pin_list.size()];
        }();
#if defined(_WIN32)
        // 逻辑 CPU 0..11 = 6 个 P 核（含 SMT），隔一个取一个避开 SMT 兄弟。
        SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << pinned_cpu);
#elif defined(__linux__)
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(pinned_cpu, &set);
        (void)pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
        (void)me;
#endif
    }

    void worker_loop(unsigned me) {
        pin_worker(me);
        while (true) {
            // stop 后不再依赖 wake token：直接排空队列，空则退出。
            // 否则析构只释放 N 个 token，部分 worker 会在 acquire 上永久阻塞。
            if (!stop_.load(std::memory_order_acquire)) {
                wake_[me]->acquire();
            }
            auto fn = pop_local(me);
            if (!fn) fn = steal(me);
            if (!fn) {
                if (stop_.load(std::memory_order_acquire)) return;
                continue;
            }
            (*fn)();
            done_.fetch_add(1, std::memory_order_acq_rel);
            idle_.release();
            pending_.fetch_sub(1, std::memory_order_acq_rel);
        }
    }

    auto pop_local(unsigned me) -> std::optional<std::function<void()>> {
        auto& q = *queues_[me];
        q.lock();
        if (q.tasks.empty()) {
            q.unlock();
            return std::nullopt;
        }
        auto fn = std::move(q.tasks.back());
        q.tasks.pop_back();
        q.unlock();
        return fn;
    }

    /// 从其他 worker 的**前端**偷（与本地后端相反，降低争用）。
    auto steal(unsigned me) -> std::optional<std::function<void()>> {
        const auto n = queues_.size();
        for (std::size_t k = 1; k < n; ++k) {
            const auto victim = (me + k) % n;
            auto& q = *queues_[victim];
            q.lock();
            if (q.tasks.empty()) {
                q.unlock();
                continue;
            }
            auto fn = std::move(q.tasks.front());
            q.tasks.pop_front();
            q.unlock();
            stolen_.fetch_add(1, std::memory_order_relaxed);
            if (env_get("CUPEL_SCHED_DEBUG") != nullptr) {
                std::println(std::cerr, "[steal] worker={} victim={}", me, victim);
            }
            return fn;
        }
        return std::nullopt;
    }

    [[nodiscard]] auto empty() -> bool {
        for (auto& qp : queues_) {
            auto& q = *qp;
            q.lock();
            const bool e = q.tasks.empty();
            q.unlock();
            if (!e) return false;
        }
        return true;
    }

    std::vector<std::unique_ptr<WorkerQueue>> queues_{};
    std::vector<std::thread> threads_{};
    std::atomic<unsigned> next_{0};
    std::atomic<bool> stop_{false};
    std::atomic<unsigned> pending_{0};
    std::atomic<unsigned> submitted_{0};
    std::atomic<unsigned> done_{0};
    std::atomic<std::uint64_t> stolen_{0};
    /// 每 worker 一个唤醒信号量（下标 = worker 编号 = 它的本地队列下标）。
    /// 全局信号量会让"唤醒"与"队列归属"脱钩，见 submit 里的说明。
    std::vector<std::unique_ptr<std::counting_semaphore<>>> wake_{};
    std::binary_semaphore idle_{0};
};

/// F4-b2c：默认 worker 池。
auto default_worker_pool() -> WorkerPool&;

/// 解析 worker 池大小（§6.6：P 默认 = hardware_concurrency）。
/// 空串 / 非法 / 0 = 跟随 hardware；硬上限 64（防呆，避免一个笔误起几千个线程）。
[[nodiscard]] auto resolve_worker_count(std::string_view env_value, unsigned hardware)
    -> unsigned;

/// 当前线程是否正在执行 worker 任务（嵌套 spawn 时避免池内自等待）。
inline thread_local bool t_on_worker = false;

}  // namespace cupel::interp

// ============================================================================
// 实现
// ============================================================================
namespace cupel::interp {

/// 本线程是否正持有输出锁（`out_begin`/`out_end` 事务内）。
/// 事务内 append 必须直写（调用方已持锁），否则会自旋死锁。

namespace {
thread_local bool t_out_held = false;
}

/// `CUPEL_NO_TLAB=1`：关掉 per-P 的本地分配缓冲（TLAB），让**所有** worker 的
/// 托管对象分配都排队在同一把 `SharedState::gc_mu` 上——即"分区 arena + 分区锁"
/// 落地之前的单锁形态。它只用于 A/B 对照与故障排查（可观测性硬要求），
/// 常态下必须为 false：真正的并发分配扩展性来自"每线程一块本地缓冲、零共享锁"。
/// 进程级只读一次（模块初始化时），热路径上只是一次 `const bool` 读。
namespace {
const bool kLocalAllocBuf = [] {
    const char* env = env_get("CUPEL_NO_TLAB");
    return !(env != nullptr && std::string_view{env} == "1");
}();
}  // namespace

auto resolve_worker_count(std::string_view env_value, unsigned hardware) -> unsigned {
    constexpr unsigned kMaxWorkers = 64;
    unsigned value = 0;
    bool digits = false;
    for (const char ch : env_value) {
        if (ch < '0' || ch > '9') {
            digits = false;
            break;
        }
        digits = true;
        value = value * 10 + static_cast<unsigned>(ch - '0');
        if (value >= kMaxWorkers) {
            value = kMaxWorkers;
            break;
        }
    }
    if (!digits || value == 0) value = hardware == 0 ? 1u : hardware;
    if (value == 0) value = 1;
    return std::min(value, kMaxWorkers);
}

auto default_worker_pool() -> WorkerPool& {
    static WorkerPool pool{[] {
        const auto hw = std::thread::hardware_concurrency();
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
        const char* env = env_get("CUPEL_WORKERS");
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
        return resolve_worker_count(env != nullptr ? std::string_view{env} : std::string_view{},
                                    hw);
    }()};
    return pool;
}

namespace {

#if defined(_WIN32)
using NativeSocket = SOCKET;
constexpr NativeSocket kNoSocket = INVALID_SOCKET;
#else
using NativeSocket = int;
constexpr NativeSocket kNoSocket = -1;
#endif

/// Winsock 初始化（进程内一次；Linux 无需）。
void net_runtime_init() {
#if defined(_WIN32)
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA wsa{};
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    });
#endif
}

void net_close_socket(NativeSocket s) {
#if defined(_WIN32)
    closesocket(s);
#else
    ::close(s);
#endif
}

// 页大小与上限由 cupel.rt:memory 定义（§4/§21.6），这里不再重复一份常量。

[[nodiscard]] auto as_u32(std::uint64_t v) noexcept -> std::uint32_t {
    return static_cast<std::uint32_t>(v);
}
[[nodiscard]] auto as_i32(std::uint64_t v) noexcept -> std::int32_t {
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(v));
}
[[nodiscard]] auto as_i64(std::uint64_t v) noexcept -> std::int64_t {
    return static_cast<std::int64_t>(v);
}
[[nodiscard]] auto zero_extend(std::uint32_t v) noexcept -> std::uint64_t { return v; }

[[nodiscard]] auto bits_of_f32(float f) noexcept -> std::uint64_t {
    std::uint32_t u{};
    std::memcpy(&u, &f, sizeof u);
    return u;
}
[[nodiscard]] auto f32_of_bits(std::uint64_t v) noexcept -> float {
    const auto u = as_u32(v);
    float f{};
    std::memcpy(&f, &u, sizeof f);
    return f;
}
[[nodiscard]] auto bits_of_f64(double d) noexcept -> std::uint64_t {
    std::uint64_t u{};
    std::memcpy(&u, &d, sizeof u);
    return u;
}
[[nodiscard]] auto f64_of_bits(std::uint64_t v) noexcept -> double {
    double d{};
    std::memcpy(&d, &v, sizeof d);
    return d;
}

/// wasm 的整数截断：NaN 与超范围一律 trap（不是 saturating）。
///
/// 边界必须按**目标类型的位宽**算，不能统一用 `double(UINT64_MAX)`：
///   · 有符号 I（bits = digits+1）：合法区间是 [-2^(bits-1), 2^(bits-1))；
///     `double(INT64_MAX)` 会向上取整成 2^63，用它当上界会漏掉 2^63（该 trap）——这正是
///     conversions.wast:178/223 曾经"该 trap 却成功"的根因；
///   · 无符号 I：合法区间是 [0, 2^bits)；统一用 2^64 会让 i32.trunc_*_u 放行 2^32..2^64，
///     随后 `static_cast<uint32_t>(double)` 是未定义行为（MSVC 上返回 0）——conversions.wast:100
///     等 4 条就是这样漏掉的。
template <class I, class F>
[[nodiscard]] auto trunc_in_range(F v) noexcept -> bool {
    const auto d = static_cast<double>(v);
    if (!std::isfinite(d)) return false;
    const auto n = std::trunc(d);
    const double limit = std::ldexp(1.0, std::numeric_limits<I>::digits);
    if constexpr (std::is_signed_v<I>) {
        return n >= -limit && n < limit;
    } else {
        return n >= 0.0 && n < limit;
    }
}

/// `trunc_sat_*` 的语义：NaN → 0，±inf / 超范围 → 目标类型的最小/最大值。
/// 与 `trunc_in_range` 共用同一套位宽边界；落在区间内才做转换（此时 C++ 转换有定义）。
template <class I, class F>
[[nodiscard]] auto trunc_sat(F v) noexcept -> I {
    if (std::isnan(static_cast<double>(v))) return I{0};
    const auto d = std::trunc(static_cast<double>(v));
    const double limit = std::ldexp(1.0, std::numeric_limits<I>::digits);
    if constexpr (std::is_signed_v<I>) {
        if (d <= -limit) return std::numeric_limits<I>::min();
        if (d >= limit) return std::numeric_limits<I>::max();
    } else {
        if (d <= 0.0) return I{0};
        if (d >= limit) return std::numeric_limits<I>::max();
    }
    return static_cast<I>(d);
}

/// 非饱和截断的 trap 消息：规范区分两种原因（NaN → "invalid conversion to integer"，
/// 超范围 → "integer overflow"），消息里保留这两个关键词，驱动/宿主才能按规范文案区分。
template <class F>
[[nodiscard]] auto trunc_trap_message(std::string_view name, F v) -> std::string {
    if (std::isnan(static_cast<double>(v))) {
        return std::format("{} 的参数是 NaN（invalid conversion to integer）", name);
    }
    return std::format("{} 参数超出目标整数范围（整数溢出）", name);
}

/// wasm 的 min/max：NaN 传播，±0 取负零（fmin/fmax 语义不同，不能用 std::min）。
/// §11.3：wasm 要求浮点**算术**结果里的 NaN 必须是**算术 NaN**（quiet 位置 1）。
///
/// 这个助手存在的原因是一次 **Release-only 的假绿**：`std::trunc(a)` / `a + b` 之类在 `/O2` 下
/// 被 MSVC 直接编译成 `roundss`/`addss`，x86 的这些指令**原样带出输入 sNaN 的载荷**、
/// 不置 quiet 位；而 Debug 下 `std::trunc` 走 CRT 的 double 版本，double 中转时顺带 quiet 了。
/// 于是同一份源码 Debug 通过、**Release 失败**（`f32.wast:2496` 的 `nan:0x200000`，8 条）。
///
/// 规范只要求"结果是算术 NaN"，所以这里显式置位——**不依赖编译器恰好怎么做**。
/// 入参出参都用 `uint64_t`，与 `bits_of_f32`/`bits_of_f64`、`push` 的宽度一致
/// （`bits_of_f32` 返回 u64；先转 u32 再返回会触发 C4244，而 `/WX` 下那是一条编译错误）。
[[nodiscard]] constexpr auto quiet_nan32(std::uint64_t bits) noexcept -> std::uint64_t {
    const auto u = static_cast<std::uint32_t>(bits);
    const bool nan = (u & 0x7F80'0000u) == 0x7F80'0000u && (u & 0x007F'FFFFu) != 0;
    return nan ? static_cast<std::uint64_t>(u | 0x0040'0000u) : static_cast<std::uint64_t>(u);
}
[[nodiscard]] constexpr auto quiet_nan64(std::uint64_t bits) noexcept -> std::uint64_t {
    const bool nan = (bits & 0x7FF0'0000'0000'0000ull) == 0x7FF0'0000'0000'0000ull &&
                     (bits & 0x000F'FFFF'FFFF'FFFFull) != 0;
    return nan ? (bits | 0x0008'0000'0000'0000ull) : bits;
}

template <class T>
[[nodiscard]] auto wasm_min(T a, T b) noexcept -> T {
    if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<T>::quiet_NaN();
    if (a == b) return std::signbit(a) ? a : b;
    return a < b ? a : b;
}
template <class T>
[[nodiscard]] auto wasm_max(T a, T b) noexcept -> T {
    if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<T>::quiet_NaN();
    if (a == b) return std::signbit(a) ? b : a;
    return a > b ? a : b;
}

/// §9.4：宿主异常消息的字节上限（`what()` 可能很长，脚本不应当被一条宿主日志撑爆
/// 线性内存）。截断点落在 UTF-8 字符边界上，并在末尾标注"已截断"，避免脚本侧看到
/// 半个汉字/半个多字节序列。
inline constexpr std::size_t kHostErrMaxMessage = 512;

[[nodiscard]] auto clamp_host_message(std::string_view s) -> std::string {
    if (s.size() <= kHostErrMaxMessage) return std::string{s};
    std::size_t n = kHostErrMaxMessage;
    // 切点后第一个字节若是 UTF-8 续字节（10xxxxxx），说明切在了一个字符中间：
    // 一路回退到该字符的首字节，把它整段排除。
    while (n > 0 && n < s.size() &&
           (static_cast<unsigned char>(s[n]) & 0xC0u) == 0x80u) {
        --n;
    }
    std::string out{s.substr(0, n)};
    out += "…（消息已截断）";
    return out;
}

// —— 纯运算助手：单条指令路径与超指令路径**共用同一实现**，避免两份代码漂移 ——
// 只覆盖不 trap 的运算（div/rem 单独走 trap 路径，不在此列）。
[[nodiscard]] constexpr auto binop_i32(wasm::Op op, std::uint32_t a, std::uint32_t b) noexcept
    -> std::uint32_t {
    switch (op) {
        case wasm::Op::i32_add: return a + b;
        case wasm::Op::i32_sub: return a - b;
        case wasm::Op::i32_mul: return a * b;
        case wasm::Op::i32_and: return a & b;
        case wasm::Op::i32_or: return a | b;
        case wasm::Op::i32_xor: return a ^ b;
        case wasm::Op::i32_shl: return a << (b & 31u);
        case wasm::Op::i32_shr_s:
            return static_cast<std::uint32_t>(static_cast<std::int32_t>(a) >> static_cast<int>(b & 31u));
        case wasm::Op::i32_shr_u: return a >> (b & 31u);
        case wasm::Op::i32_rotl: return std::rotl(a, static_cast<int>(b & 31u));
        case wasm::Op::i32_rotr: return std::rotr(a, static_cast<int>(b & 31u));
        default: return 0;
    }
}
[[nodiscard]] constexpr auto binop_i64(wasm::Op op, std::uint64_t a, std::uint64_t b) noexcept
    -> std::uint64_t {
    switch (op) {
        case wasm::Op::i64_add: return a + b;
        case wasm::Op::i64_sub: return a - b;
        case wasm::Op::i64_mul: return a * b;
        case wasm::Op::i64_and: return a & b;
        case wasm::Op::i64_or: return a | b;
        case wasm::Op::i64_xor: return a ^ b;
        case wasm::Op::i64_shl: return a << (b & 63u);
        case wasm::Op::i64_shr_s:
            return static_cast<std::uint64_t>(static_cast<std::int64_t>(a) >> static_cast<int>(b & 63u));
        case wasm::Op::i64_shr_u: return a >> (b & 63u);
        case wasm::Op::i64_rotl: return std::rotl(a, static_cast<int>(b & 63u));
        case wasm::Op::i64_rotr: return std::rotr(a, static_cast<int>(b & 63u));
        default: return 0;
    }
}
[[nodiscard]] constexpr auto cmp_i32(wasm::Op op, std::uint32_t a, std::uint32_t b) noexcept
    -> bool {
    const auto sa = static_cast<std::int32_t>(a);
    const auto sb = static_cast<std::int32_t>(b);
    switch (op) {
        case wasm::Op::i32_eq: return a == b;
        case wasm::Op::i32_ne: return a != b;
        case wasm::Op::i32_lt_s: return sa < sb;
        case wasm::Op::i32_lt_u: return a < b;
        case wasm::Op::i32_gt_s: return sa > sb;
        case wasm::Op::i32_gt_u: return a > b;
        case wasm::Op::i32_le_s: return sa <= sb;
        case wasm::Op::i32_le_u: return a <= b;
        case wasm::Op::i32_ge_s: return sa >= sb;
        case wasm::Op::i32_ge_u: return a >= b;
        default: return false;
    }
}
[[nodiscard]] constexpr auto cmp_i64(wasm::Op op, std::uint64_t a, std::uint64_t b) noexcept
    -> bool {
    const auto sa = static_cast<std::int64_t>(a);
    const auto sb = static_cast<std::int64_t>(b);
    switch (op) {
        case wasm::Op::i64_eq: return a == b;
        case wasm::Op::i64_ne: return a != b;
        case wasm::Op::i64_lt_s: return sa < sb;
        case wasm::Op::i64_lt_u: return a < b;
        case wasm::Op::i64_gt_s: return sa > sb;
        case wasm::Op::i64_gt_u: return a > b;
        case wasm::Op::i64_le_s: return sa <= sb;
        case wasm::Op::i64_le_u: return a <= b;
        case wasm::Op::i64_ge_s: return sa >= sb;
        case wasm::Op::i64_ge_u: return a >= b;
        default: return false;
    }
}

// ---------------------------------------------------------------------------
// §19.5 超指令融合（解释器内部 peephole）
// ---------------------------------------------------------------------------
// 目标：把**解码后**的高频指令对合成一条"合成指令"，让两条指令共享一次主循环
// 迭代（少一次派发、少一次循环头部的 GC 纪元/预算/边界检查）。wasm 字节、`lower`
// 发码、`validate` 结果都不变——融合只发生在 `Vm::load_module` 拿到的解释器私有副本上。
//
// 安全性（三重保证，任一成立即足以保证语义不变）：
//  1) **槽位保留**：合成指令占据 `code[pc]`，而 `code[pc+1]` 保留原始指令。合成执行时
//     两条都做掉后 `fr.pc += 2`；而任何**从 pc+1 进入**的执行（分支落点、调用返回点、
//     让出重放点）仍会按原样单条执行第二条指令，语义与未融合完全一致。
//  2) **落点预扫**：`collect_entries` 保守地把所有可能的 pc 落点标出来（结构化控制、
//     跳转、调用返回点、catch 落点……），融合规则额外要求 `entry[pc+1] == 0`。
//     现实中每个非控制指令的前驱若不是控制指令就不会是落点，所以这一条几乎不损收益，
//     但它把"从中间进入"的可能性在加载期就排除掉，便于审计。
//  3) **首条必须是白名单**：`kFuseRules` 的 first 只列无控制流语义的指令；控制/调用/
//     异常类指令永远不做 first（它们的前驱关系涉及帧与标签栈，融合收益小、风险大）。
//
// 不作为的方向（TOS 缓存）：栈顶值放进局部变量需要同步 `call`/`local.set`/`br`/trap/
// catch/fiber 换出/GC 根扫描等 60+ 处访问点，任一处漏同步就是内存错误；本轮不做，
// 理由见交付报告。

/// 融合时立即数的打包方式。`Instr` 只有 a/b 两个 u32 槽，两条指令的立即数必须塞进去。
enum class FusePack : std::uint8_t {
    a1_b2,   ///< a = first.a,        b = second.a
    a1_op2,  ///< a = first.a,        b = static_cast<u32>(second.op)
    a2_op1,  ///< a = second.a,       b = static_cast<u32>(first.op)
    /// br_if 需要三个值（落点 / 标签深度 / 比较 opcode），只能把后两个挤进一个 u32：
    /// a = second.a（落点 pc）, b = (second.b << 16) | static_cast<u32>(first.op)。
    a2_brif,
    a1,      ///< a = first.a,        b = 0
    a2,      ///< a = second.a,       b = 0
};

struct FuseRule {
    wasm::Op first{};
    wasm::Op second{};
    wasm::Op fused{};
    FusePack pack{FusePack::a1_b2};
    /// 第一条指令是否**增加**操作数栈深度（决定是否需要在中途补记 peak/上限）。
    bool first_pushes{};
};

/// 只列"不产生 trap、不碰控制流"的二元运算：div/rem 会 trap（属于异常路径，不融合）。
/// 规则表里直接用这些 opcode 列表构造，保证 first/second 的白名单是封闭的。

/// 融合规则表。顺序无关（每条规则的首/次指令组合互不重叠），查表是线性扫描，
/// 只在加载期跑一次。
[[nodiscard]] auto fuse_rules() -> const std::vector<FuseRule>& {
    static const std::vector<FuseRule> rules = [] {
        std::vector<FuseRule> r{};
        const auto add = [&](wasm::Op a, wasm::Op b, wasm::Op f, FusePack p, bool push) {
            r.push_back(FuseRule{a, b, f, p, push});
        };
        // local.get + X（最高频的一类：取局部变量后立刻用掉）
        add(wasm::Op::local_get, wasm::Op::local_get, wasm::Op::fused_get_get, FusePack::a1_b2,
            true);
        add(wasm::Op::local_get, wasm::Op::i32_const, wasm::Op::fused_get_i32const,
            FusePack::a1_b2, true);
        add(wasm::Op::local_get, wasm::Op::i64_const, wasm::Op::fused_get_i64const,
            FusePack::a1_b2, true);
        add(wasm::Op::local_get, wasm::Op::i32_load, wasm::Op::fused_get_i32load,
            FusePack::a1_b2, true);
        add(wasm::Op::local_get, wasm::Op::i64_load, wasm::Op::fused_get_i64load,
            FusePack::a1_b2, true);
        add(wasm::Op::local_get, wasm::Op::local_set, wasm::Op::fused_get_set, FusePack::a1_b2,
            true);
        for (const auto op : {wasm::Op::i32_add, wasm::Op::i32_sub, wasm::Op::i32_mul,
                              wasm::Op::i32_and, wasm::Op::i32_or, wasm::Op::i32_xor,
                              wasm::Op::i32_shl, wasm::Op::i32_shr_s, wasm::Op::i32_shr_u,
                              wasm::Op::i32_rotl, wasm::Op::i32_rotr}) {
            add(wasm::Op::local_get, op, wasm::Op::fused_get_i32bin, FusePack::a1_op2, true);
        }
        for (const auto op : {wasm::Op::i64_add, wasm::Op::i64_sub, wasm::Op::i64_mul,
                              wasm::Op::i64_and, wasm::Op::i64_or, wasm::Op::i64_xor,
                              wasm::Op::i64_shl, wasm::Op::i64_shr_s, wasm::Op::i64_shr_u,
                              wasm::Op::i64_rotl, wasm::Op::i64_rotr}) {
            add(wasm::Op::local_get, op, wasm::Op::fused_get_i64bin, FusePack::a1_op2, true);
        }
        for (const auto op : {wasm::Op::i32_eq, wasm::Op::i32_ne, wasm::Op::i32_lt_s,
                              wasm::Op::i32_lt_u, wasm::Op::i32_gt_s, wasm::Op::i32_gt_u,
                              wasm::Op::i32_le_s, wasm::Op::i32_le_u, wasm::Op::i32_ge_s,
                              wasm::Op::i32_ge_u}) {
            add(wasm::Op::local_get, op, wasm::Op::fused_get_i32cmp, FusePack::a1_op2, true);
        }
        for (const auto op : {wasm::Op::i64_eq, wasm::Op::i64_ne, wasm::Op::i64_lt_s,
                              wasm::Op::i64_lt_u, wasm::Op::i64_gt_s, wasm::Op::i64_gt_u,
                              wasm::Op::i64_le_s, wasm::Op::i64_le_u, wasm::Op::i64_ge_s,
                              wasm::Op::i64_ge_u}) {
            add(wasm::Op::local_get, op, wasm::Op::fused_get_i64cmp, FusePack::a1_op2, true);
        }
        // local.set + local.get / i32.const + X / X + local.set
        add(wasm::Op::local_set, wasm::Op::local_get, wasm::Op::fused_set_get, FusePack::a1_b2,
            false);
        for (const auto op : {wasm::Op::i32_add, wasm::Op::i32_sub, wasm::Op::i32_mul,
                              wasm::Op::i32_and, wasm::Op::i32_or, wasm::Op::i32_xor,
                              wasm::Op::i32_shl, wasm::Op::i32_shr_s, wasm::Op::i32_shr_u,
                              wasm::Op::i32_rotl, wasm::Op::i32_rotr}) {
            add(wasm::Op::i32_const, op, wasm::Op::fused_i32const_bin, FusePack::a1_op2, true);
            add(op, wasm::Op::local_set, wasm::Op::fused_i32bin_set, FusePack::a2_op1, false);
            add(op, wasm::Op::i32_store, wasm::Op::fused_i32bin_store, FusePack::a2_op1, false);
        }
        for (const auto op : {wasm::Op::i64_add, wasm::Op::i64_sub, wasm::Op::i64_mul,
                              wasm::Op::i64_and, wasm::Op::i64_or, wasm::Op::i64_xor,
                              wasm::Op::i64_shl, wasm::Op::i64_shr_s, wasm::Op::i64_shr_u,
                              wasm::Op::i64_rotl, wasm::Op::i64_rotr}) {
            add(wasm::Op::i64_const, op, wasm::Op::fused_i64const_bin, FusePack::a1_op2, true);
            add(op, wasm::Op::local_set, wasm::Op::fused_i64bin_set, FusePack::a2_op1, false);
            add(op, wasm::Op::i64_store, wasm::Op::fused_i64bin_store, FusePack::a2_op1, false);
        }
        for (const auto op : {wasm::Op::i32_eq, wasm::Op::i32_ne, wasm::Op::i32_lt_s,
                              wasm::Op::i32_lt_u, wasm::Op::i32_gt_s, wasm::Op::i32_gt_u,
                              wasm::Op::i32_le_s, wasm::Op::i32_le_u, wasm::Op::i32_ge_s,
                              wasm::Op::i32_ge_u}) {
            add(wasm::Op::i32_const, op, wasm::Op::fused_i32const_cmp, FusePack::a1_op2, true);
        }
        for (const auto op : {wasm::Op::i64_eq, wasm::Op::i64_ne, wasm::Op::i64_lt_s,
                              wasm::Op::i64_lt_u, wasm::Op::i64_gt_s, wasm::Op::i64_gt_u,
                              wasm::Op::i64_le_s, wasm::Op::i64_le_u, wasm::Op::i64_ge_s,
                              wasm::Op::i64_ge_u}) {
            add(wasm::Op::i64_const, op, wasm::Op::fused_i64const_cmp, FusePack::a1_op2, true);
        }
        // 载入/存储的组合
        add(wasm::Op::i32_load, wasm::Op::drop, wasm::Op::fused_i32load_drop, FusePack::a1, true);
        add(wasm::Op::i64_load, wasm::Op::drop, wasm::Op::fused_i64load_drop, FusePack::a1, true);
        add(wasm::Op::local_tee, wasm::Op::drop, wasm::Op::fused_tee_drop, FusePack::a1, false);
        add(wasm::Op::i32_store, wasm::Op::local_get, wasm::Op::fused_i32store_get,
            FusePack::a1_b2, false);
        add(wasm::Op::i64_store, wasm::Op::local_get, wasm::Op::fused_i64store_get,
            FusePack::a1_b2, false);
        add(wasm::Op::i64_load, wasm::Op::i64_const, wasm::Op::fused_i64load_i64const,
            FusePack::a1_b2, true);
        add(wasm::Op::i32_const, wasm::Op::local_set, wasm::Op::fused_i32const_set,
            FusePack::a1_b2, true);
        add(wasm::Op::i32_const, wasm::Op::i32_const, wasm::Op::fused_i32const_i32const,
            FusePack::a1_b2, true);
        add(wasm::Op::drop, wasm::Op::local_get, wasm::Op::fused_drop_get, FusePack::a2, false);
        add(wasm::Op::local_get, wasm::Op::i32_store, wasm::Op::fused_get_i32store,
            FusePack::a1_b2, true);
        add(wasm::Op::local_get, wasm::Op::i64_store, wasm::Op::fused_get_i64store,
            FusePack::a1_b2, true);
        add(wasm::Op::i32_const, wasm::Op::i32_store, wasm::Op::fused_i32const_store,
            FusePack::a1_b2, true);
        add(wasm::Op::i64_const, wasm::Op::i64_store, wasm::Op::fused_i64const_store,
            FusePack::a1_b2, true);
        add(wasm::Op::i32_load, wasm::Op::local_set, wasm::Op::fused_i32load_set,
            FusePack::a1_b2, true);
        add(wasm::Op::i64_load, wasm::Op::local_set, wasm::Op::fused_i64load_set,
            FusePack::a1_b2, true);
        add(wasm::Op::local_set, wasm::Op::local_set, wasm::Op::fused_set_set,
            FusePack::a1_b2, false);
        // 条件分支 + 取数：走 false 分支时第二条根本不执行（见 handler 里的取消计数）。
        add(wasm::Op::if_, wasm::Op::local_get, wasm::Op::fused_if_get, FusePack::a1_b2, false);
        // 比较 + 分支（比较结果只用来分支，是最典型的 cb 形态）
        const auto add_cmp_branch = [&](wasm::Op cmp) {
            add(cmp, wasm::Op::if_, wasm::Op::fused_cmp_if, FusePack::a2_op1, false);
            add(cmp, wasm::Op::br_if, wasm::Op::fused_cmp_br_if, FusePack::a2_brif, false);
        };
        for (const auto op : {wasm::Op::i32_eq, wasm::Op::i32_ne, wasm::Op::i32_lt_s,
                              wasm::Op::i32_lt_u, wasm::Op::i32_gt_s, wasm::Op::i32_gt_u,
                              wasm::Op::i32_le_s, wasm::Op::i32_le_u, wasm::Op::i32_ge_s,
                              wasm::Op::i32_ge_u, wasm::Op::i64_eq, wasm::Op::i64_ne,
                              wasm::Op::i64_lt_s, wasm::Op::i64_lt_u, wasm::Op::i64_gt_s,
                              wasm::Op::i64_gt_u, wasm::Op::i64_le_s, wasm::Op::i64_le_u,
                              wasm::Op::i64_ge_s, wasm::Op::i64_ge_u, wasm::Op::i32_eqz,
                              wasm::Op::i64_eqz}) {
            add_cmp_branch(op);
        }
        return r;
    }();
    return rules;
}

/// `fused_cmp_br_if` 的 b 槽打包：(标签深度 << 16) | 比较 opcode。
[[nodiscard]] constexpr auto pack_cmp_br_if(std::uint32_t depth, std::uint32_t op) noexcept
    -> std::uint32_t {
    return (depth << 16) | (op & 0xFFFFu);
}

/// 保守预扫：标出所有"可能从别处跳进来"的 pc。over-approximate 只损失融合机会，不影响正确性。
[[nodiscard]] auto collect_entries(const wasm::Func& fn) -> std::vector<std::uint8_t> {
    auto entry = std::vector<std::uint8_t>(fn.code.size(), 0);
    if (entry.empty()) return entry;
    entry[0] = 1;
    const auto mark = [&](std::uint32_t pc) {
        if (pc < entry.size()) entry[pc] = 1;
    };
    // 结构化控制：块尾、else、以及分支落点
    for (const auto& ci : fn.ctrl) {
        mark(ci.end_pc);
        mark(ci.end_pc + 1);
        mark(ci.jump_pc);
        mark(ci.jump_pc + 1);
        if (ci.else_pc != 0) {
            mark(ci.else_pc);
            mark(ci.else_pc + 1);
        }
    }
    // 异常：catch 后的落点
    for (const auto& table : fn.catches) {
        mark(table.end_pc);
        mark(table.end_pc + 1);
        for (const auto& clause : table.clauses) {
            mark(clause.target_pc);
            mark(clause.target_pc + 1);
        }
    }
    for (std::size_t i = 0; i < fn.code.size(); ++i) {
        const auto& in = fn.code[i];
        switch (in.op) {
            case wasm::Op::br:
            case wasm::Op::br_if: mark(in.a); break;
            case wasm::Op::else_: mark(in.a); break;
            // 调用之后的指令是**返回地址**，也是最典型的"从别处落进来"。
            case wasm::Op::call:
            case wasm::Op::call_indirect: mark(static_cast<std::uint32_t>(i) + 1); break;
            default: break;
        }
        // 其余控制流指令之后再无落点：块/循环/if/else/end 的落点已由 `fn.ctrl`
        // （end_pc / jump_pc / else_pc）覆盖，br/return/throw 根本不落到下一条。
    }
    return entry;
}

/// 把一条函数体的指令数组就地融合。返回被融合的指令对数（统计/报告用）。
auto fuse_function(wasm::Func& fn) -> std::size_t {
    if (fn.code.size() < 2) return 0;
    const auto entry = collect_entries(fn);
    const auto& rules = fuse_rules();
    std::size_t fused = 0;
    for (std::size_t pc = 0; pc + 1 < fn.code.size(); ++pc) {
        // 规则 2：第二条不能是可从别处进入的落点（槽位保留已能兜住，这条是审计用）
        if (entry[pc + 1] != 0) continue;
        const auto& first = fn.code[pc];
        const auto& second = fn.code[pc + 1];
        for (const auto& rule : rules) {
            if (rule.first != first.op || rule.second != second.op) continue;
            wasm::Instr merged{};
            merged.op = rule.fused;
            switch (rule.pack) {
                case FusePack::a1_b2:
                    merged.a = first.a;
                    merged.b = second.a;
                    break;
                case FusePack::a1_op2:
                    merged.a = first.a;
                    merged.b = static_cast<std::uint32_t>(second.op);
                    break;
                case FusePack::a2_op1:
                    merged.a = second.a;
                    merged.b = static_cast<std::uint32_t>(first.op);
                    break;
                case FusePack::a2_brif:
                    merged.a = second.a;
                    merged.b = pack_cmp_br_if(second.b, static_cast<std::uint32_t>(first.op));
                    break;
                case FusePack::a1:
                    merged.a = first.a;
                    merged.b = 0;
                    break;
                case FusePack::a2:
                    merged.a = second.a;
                    merged.b = 0;
                    break;
            }
            // 第二条指令**原样保留**在 pc+1：任何从 pc+1 进入的执行仍然单条正确。
            fn.code[pc] = merged;
            ++fused;
            ++pc;  // 跳过已融合的第二条（它保留为回退槽位）
            break;
        }
    }
    return fused;
}

/// 对整份模块做融合。返回融合条数。
auto fuse_module(wasm::WasmModule& module) -> std::size_t {
    std::size_t total = 0;
    for (auto& fn : module.funcs) total += fuse_function(fn);
    return total;
}

/// §19.5 超指令融合的逃生门：`CUPEL_NO_SUPER=1` 时完全关闭融合（A/B 对照与故障排查用）。
/// 只读一次环境变量（进程内语义固定），因此开关不会在两次 `Vm::load` 之间漂移。
[[nodiscard]] auto super_disabled() -> bool {
    static const bool off = [] {
        const char* env = env_get("CUPEL_NO_SUPER");
        return env != nullptr && env[0] != '\0' && env[0] != '0';
    }();
    return off;
}

}  // namespace

// ---------------------------------------------------------------------------
// 加载
// ---------------------------------------------------------------------------

auto Vm::load(std::vector<std::byte> bytes) -> Result<Vm> {
    auto decoded = wasm::decode(bytes);
    if (!decoded) return std::unexpected(decoded.error());
    return load_module(std::move(*decoded));
}

auto Vm::load_module(wasm::WasmModule module) -> Result<Vm> {
    if (auto st = wasm::validate(module)) return std::unexpected(*st);

    // §19.5：超指令融合。**只改这份解释器私有的解码副本**——wasm 字节、`lower` 发码、
    // 校验结果都不受影响；模块一旦封成 `shared_ptr<const>`，运行期再无写入。
    // `CUPEL_NO_SUPER=1` 可整体关掉（A/B 对照 + 逃生门）。
    const std::size_t fused = super_disabled() ? 0 : fuse_module(module);

    Vm vm;
    vm.fused_pairs_ = fused;
    vm.module_ = std::make_shared<const wasm::WasmModule>(std::move(module));
    if (auto st = vm.instantiate()) return std::unexpected(*st);
    return vm;
}

auto Vm::fork_for_thread() const -> Vm {
    Vm vm;
    vm.module_ = module_;  // 共享同一份模块（不再按值复制）
    vm.shared_ = shared_;
    // 共享内存/静态对象 ⇒ 这个 Vm 不拥有 SharedState，**不**执行 static 退出析构。
    vm.owns_shared_ = false;
    vm.host_schema_ = host_schema_;
    vm.host_invoker_ = host_invoker_;
    vm.host_thunk_resolver_ = host_thunk_resolver_;
    vm.globals_ = globals_;
    // F4 迁移：worker 接手 fiber 执行体时，`resume_fiber` 会把 `globals_` 设成 `base_globals_`，
    // 这里必须一并复制，否则接手过来的 fiber 看不到任何全局变量。
    vm.base_globals_ = base_globals_;
    vm.argv_ = argv_;
    vm.argv_header_ = 0;
    for (std::size_t i = 0; i < vm.globals_.size(); ++i) {
        if (i < shared_->shared_global.size() && shared_->shared_global[i]) continue;
        if (i < module_->globals.size()) vm.globals_[i] = module_->globals[i].init;
    }
    if (shared_->shared_values.size() != globals_.size()) {
        shared_->shared_values = globals_;
    }
    return vm;
}

/// **GC 协调看门狗**（`CUPEL_GC_WATCHDOG=<秒>` 开启，默认关闭）。
///
/// 为什么需要它：并发 GC 挂住时进程没有任何输出（CLI 模式），也拿不到线程栈，
/// 只能靠"把协调面的所有原子状态打出来"来判定卡在哪个条件上。
/// 这是排查「多线程 GC 协同」缺陷的唯一低成本手段，保留在代码里供以后复用。
///
/// 只读原子量与 size()（size 在挂起时是稳定的），**不取任何锁**——不能因为看门狗
/// 自己把要观察的对象再锁死一次。
void Vm::gc_watchdog_start() {
    auto& sh = *shared_;
    const char* raw = env_get("CUPEL_GC_WATCHDOG");   // 单点豁免的入口（见 env_get 定义）
    if (raw == nullptr || *raw == '0' || *raw == '\0') return;
    long long secs = 0;
    const auto [ptr, ec] = std::from_chars(raw, raw + std::strlen(raw), secs);
    if (ec != std::errc{} || secs <= 0) secs = 10;
    std::thread([&sh, secs] {
        std::this_thread::sleep_for(std::chrono::seconds(secs));
        std::println(std::cerr, "\n[gc-watchdog] 触发（{}s）：协调面状态", secs);
        std::println(std::cerr, "  stop_request={} stw_seq={} parked={} stw_owner={} deferred={}",
                     sh.gc_stop_request.load(), sh.gc_stw_seq.load(), sh.gc_parked.load(),
                     sh.gc_stw_owner.load(), sh.gc_deferred.load());
        std::println(std::cerr, "  workers_active={} live_threads={} detached={} satb_inflight={} closing={}",
                     sh.workers_active.load(), sh.live_threads.load(), sh.detached_running.load(),
                     sh.satb_inflight.load(), sh.satb_closing.load());
        std::println(std::cerr, "  marker_stage={} （1=关闸 2=gc_mu 3=等分区锁 4=扫分区；后两者 +分区号）",
                     sh.gc_marker_stage.load());
        std::println(std::cerr, "  vms={} graveyard={} free={} root_shard={}", sh.vms.size(),
                     sh.vm_graveyard.size(), sh.vm_free.size(), sh.gc_root_shard);
        std::size_t i = 0;
        for (Vm* v : sh.vms) {
            if (v == nullptr || v->gc_thread_ == nullptr) { ++i; continue; }
            const auto& t = *v->gc_thread_;
            std::println(std::cerr,
                         "  vm[{}] phase={} parked_seq={} blocking={} leaving={} assist={} "
                         "gray={} satb_local={} barrier={} frames={} pc={}",
                         i, t.phase.load(), t.parked_seq.load(), t.blocking_active.load(),
                         t.leaving.load(), t.assist_active, t.gray.size(), t.satb_local.size(),
                         t.barrier.size(), v->ctx_.frames.size(),
                         v->ctx_.frames.empty() ? 0U : v->ctx_.frames.back().pc);
            ++i;
        }
        std::cerr.flush();
    }).detach();
}

auto Vm::instantiate() -> Status {
    shared_ = std::make_shared<SharedState>();
    gc_watchdog_start();
    // 本 Vm 创建了这份 SharedState ⇒ 它拥有静态对象与退出期析构的收尾权。
    owns_shared_ = true;
    // 1) 线性内存：页数上限来自 memory 段（未声明 max 时按规范上限 65536 页）
    std::uint32_t min_pages = 0;
    std::uint32_t max_pages = rt::kMaxPages;
    if (module_->has_memory) {
        if (module_->memory_min_pages > rt::kMaxPages) {
            return failure(ErrCode::wasm_bad_section, SourcePos{},
                           std::format("初始内存页数 {} 超过规范上限 {}", module_->memory_min_pages,
                                       rt::kMaxPages));
        }
        min_pages = module_->memory_min_pages;
        if (module_->memory_max_pages != 0) max_pages = module_->memory_max_pages;
        if (max_pages > rt::kMaxPages) max_pages = rt::kMaxPages;
        if (min_pages > max_pages) {
            return failure(ErrCode::wasm_bad_section, SourcePos{},
                           std::format("内存下限 {} 页大于上限 {} 页", min_pages, max_pages));
        }
    }
    shared_->memory = rt::LinearMemory{min_pages, max_pages};

    // 2) 数据段（越界即实例化失败，规范要求 trap）。passive 段只供 memory.init，
    //    实例化时不写内存（§3.4.10 / bulk-memory）。
    data_dropped_.assign(module_->data.size(), false);
    for (const auto& seg : module_->data) {
        if (seg.passive) continue;
        const auto begin = static_cast<std::uint64_t>(seg.offset);
        if (!shared_->memory.in_bounds(begin, static_cast<std::uint32_t>(seg.bytes.size()))) {
            return failure(ErrCode::rt_oob, SourcePos{},
                           std::format("数据段 [{:#x}, {:#x}) 超出初始内存 {} 字节", begin,
                                       begin + seg.bytes.size(), shared_->memory.size_bytes()));
        }
        shared_->memory.write_bytes(begin, seg.bytes);
    }

    // 3) 全局变量（初值在解码期已求值为常量）
    globals_.clear();
    globals_.reserve(module_->globals.size());
    for (const auto& g : module_->globals) globals_.push_back(g.init);

    // 3.5) 函数表：元素段把函数索引写进槽位，其余槽保持"未初始化"
    table_funcs_.clear();
    funcref_funcs_.clear();
    if (!module_->tables.empty()) {
        table_funcs_.assign(module_->tables[0].min, kNoFunc);
        if (module_->tables.size() > 1) funcref_funcs_.assign(module_->tables[1].min, kNoFunc);
        for (const auto& seg : module_->elems) {
            // passive / declarative 段不写表（declarative 只为 ref.func 的声明性检查）。
            if (seg.passive || seg.declarative) continue;
            std::vector<std::uint32_t>* slots = nullptr;
            if (seg.table_index == 0) {
                slots = &table_funcs_;
            } else if (seg.table_index == 1) {
                slots = &funcref_funcs_;
            } else {
                return failure(ErrCode::wasm_bad_section, SourcePos{},
                               std::format("元素段指向不存在的表 {}", seg.table_index));
            }
            if (static_cast<std::uint64_t>(seg.offset) + seg.funcs.size() > slots->size()) {
                // 规范 §4.5.4：元素段越出表范围是**实例化期 trap**（不是模块非法），
                // 所以用 rt_oob 而不是 wasm_bad_section；elem.wast 的
                // "(assert_trap (module ...) "out of bounds table access")" 依赖这一点。
                return failure(ErrCode::rt_oob, SourcePos{},
                               std::format("元素段越出函数表范围（out of bounds table access；"
                                           "表 {}，偏移 {}，{} 项，表大小 {}）",
                                           seg.table_index, seg.offset, seg.funcs.size(),
                                           slots->size()));
            }
            for (std::size_t i = 0; i < seg.funcs.size(); ++i) {
                (*slots)[seg.offset + i] = seg.funcs[i];
            }
        }
    }

    // 4) 堆游标：数据段与帧区都在初始内存内，堆从初始末尾向上长
    shared_->heap_top = static_cast<std::uint32_t>(shared_->memory.size_bytes());

    // 4.5) 线程隔离的元数据：cupel.threads 节列出的全局是 shared，其余每线程一份。
    shared_->shared_global.assign(globals_.size(), false);
    for (auto g : module_->shared_globals) {
        if (g < shared_->shared_global.size()) shared_->shared_global[g] = true;
    }

    return std::nullopt;
}

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------

auto Vm::run(std::string_view entry, RunOptions options) -> Result<std::int64_t> {
    #if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)  // getenv 只读环境变量，无需 _dupenv_s 分配
#endif
    gc_stress_ = env_get("CUPEL_GC_STRESS") != nullptr;
    // §6.1：线程数上限，默认 256；`CUPEL_MAX_THREADS` 覆盖（0/非法值按默认处理）。
    if (const char* mt = env_get("CUPEL_MAX_THREADS"); mt != nullptr) {
        try {
            const auto v = std::stoll(mt);
            if (v > 0) shared_->max_threads = v;
        } catch (...) {
            // 非法值保持默认，不改变语义
        }
    }
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    const auto* e = module_->find_export(entry);
    if (e == nullptr) {
        return fail<std::int64_t>(ErrCode::rt_trap, SourcePos{},
                                  std::format("找不到导出项 '{}'", entry));
    }
    if (e->kind != wasm::ExternKind::func) {
        return fail<std::int64_t>(ErrCode::rt_trap, SourcePos{},
                                  std::format("导出项 '{}' 不是函数", entry));
    }
    shared_->output.clear();
    auto raw = invoke(e->index, {}, options);
    // §6.3：等待 detach 的线程结束（进程退出前必须等，否则 SharedState 先没了）。
    while (shared_->detached_running.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
    }
    // §14：一次运行结束、所有 join 都已完成——把退役的 worker Vm 真正销毁。
    // 放在这里而不是只靠安全点：安全点由 GC 纪元驱动，短脚本可能一次都不触发。
    (void)release_vm_pool();
    // §22.3.1 第 6 条：`_start` 返回后（正常或 trap 终止）按初始化顺序的**逆序**
    // 销毁已成功初始化的 `static` 对象。trap 路径同样要收尾：成功初始化的那些
    // 已经登记在表里，失败的那次初始化 guard 已被回滚、不会出现在表里
    // （"只销毁已成功初始化的那些"）。
    // 只有主 Vm 收尾（worker Vm 共享同一份静态对象，各自再跑一遍就是双重析构）。
    finalize_statics();
    if (!raw) return std::unexpected(raw.error());

    const auto& ft = module_->func_type(e->index);
    if (ft.results.empty()) return std::int64_t{0};
    switch (ft.results[0]) {
        case wasm::ValType::i32: return static_cast<std::int64_t>(as_i32(*raw));
        case wasm::ValType::i64: return as_i64(*raw);
        case wasm::ValType::f32: return static_cast<std::int64_t>(f32_of_bits(*raw));
        case wasm::ValType::f64: return static_cast<std::int64_t>(f64_of_bits(*raw));
        case wasm::ValType::empty: return std::int64_t{0};
    }
    return std::int64_t{0};
}

auto Vm::invoke(std::uint32_t func_index, std::span<const std::uint64_t> args,
                RunOptions options) -> Result<std::uint64_t> {
    if (func_index >= module_->imported_func_count() + module_->funcs.size()) {
        return fail<std::uint64_t>(ErrCode::rt_trap, SourcePos{},
                                   std::format("函数索引 {} 超出范围", func_index));
    }
    if (func_index < module_->imported_func_count()) {
        return fail<std::uint64_t>(ErrCode::rt_missing_import, SourcePos{},
                                   std::format("函数 {} 是导入函数，不能作为入口", func_index));
    }
    const auto& ft = module_->funcs[func_index - module_->imported_func_count()].type;
    if (args.size() != ft.params.size()) {
        return fail<std::uint64_t>(
            ErrCode::rt_trap, SourcePos{},
            std::format("入口实参个数 {} 与签名 {} 不符", args.size(), ft.to_string()));
    }
    return exec(func_index, args, options);
}

// ---------------------------------------------------------------------------
// 内存访问
// ---------------------------------------------------------------------------

auto Vm::check_range(std::uint64_t addr, std::uint32_t n) -> bool {
    if (!shared_->memory.in_bounds(addr, n)) {
        ctx_.trap = Diagnostic{ErrCode::rt_oob, SourcePos{},
                           Span{0, 0},
                           std::format("线性内存越界：访问 [{:#x}, {:#x})，当前大小 {:#x}", addr,
                                       addr + n, shared_->memory.size_bytes())};
        return false;
    }
    return true;
}

auto Vm::load_mem(std::uint32_t addr, std::uint32_t offset, std::uint32_t n) -> std::uint64_t {
    const auto a = static_cast<std::uint64_t>(addr) + offset;
    if (!check_range(a, n)) return 0;
    return shared_->memory.read(a, n);
}

auto Vm::store_mem(std::uint32_t addr, std::uint32_t offset, std::uint32_t n, std::uint64_t v)
    -> void {
    const auto a = static_cast<std::uint64_t>(addr) + offset;
    if (!check_range(a, n)) return;
    // SATB 写屏障（§5.1）：标记期间先记旧值、写后再记新值；非标记期零开销。
    const bool marking = gc_thread_->phase.load(std::memory_order_acquire) == 1;
    if (marking) gc_barrier_range(static_cast<std::uint32_t>(a), n);
    shared_->memory.write(a, n, v);
    if (marking) gc_barrier_range(static_cast<std::uint32_t>(a), n);
}

auto Vm::atomic_check(std::uint32_t base, std::uint32_t offset, std::uint32_t width) -> bool {
    // threads 提案 §6.4：原子访问的有效地址必须按访问宽度自然对齐，否则 trap。
    // 注意 align 立即数（校验期已要求精确）只是编码提示，运行期仍按真实地址判断。
    const auto ea = static_cast<std::uint64_t>(base) + offset;
    if (ea > 0xFFFF'FFFFull) {
        // 32 位线性内存：有效地址越过 4 GiB 就是越界，与"地址未对齐"分开报。
        ctx_.trap = Diagnostic{ErrCode::rt_oob, SourcePos{}, Span{0, 0},
                               std::format("原子访存地址溢出：addr={:#x}+{}", base, offset)};
        return false;
    }
    if ((ea % width) != 0) {
        ctx_.trap = Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                               std::format("原子访存地址 {:#x} 未按 {} 字节对齐"
                                           "（unaligned atomic memory access）",
                                           ea, width)};
        return false;
    }
    return check_range(ea, width);
}

auto Vm::atomic_load_mem(std::uint32_t base, std::uint32_t offset, std::uint32_t width)
    -> std::uint64_t {
    if (!atomic_check(base, offset, width)) return 0;
    // 小端读 width 字节并零扩展：线程提案的窄形态只有 `_u`（没有 atomic.load8_s）。
    return load_mem(base, offset, width);
}

auto Vm::atomic_store_mem(std::uint32_t base, std::uint32_t offset, std::uint32_t width,
                          std::uint64_t v) -> void {
    if (!atomic_check(base, offset, width)) return;
    // 只写 width 字节（部分写）：store8 不得碰相邻 3 字节；屏障范围同样只覆盖 width。
    store_mem(base, offset, width, v);
}

// ---------------------------------------------------------------------------
// vector 算法的元素语义（std::find / count / unique / min_element / max_element）
// ---------------------------------------------------------------------------
// 共同约定：`kind` 由 lowering 按元素类型编码（见 ElemKind），`esize` 是元素字节宽度。
// 元素一律先规范化成 64 位位型再比较，所以同一个实现覆盖 i8..i64 / u8..u64 / bool /
// f32 / f64 / string 七类元素。

auto Vm::vec_parts(std::uint32_t hdr, std::uint32_t& data, std::uint32_t& len) -> bool {
    if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) return false;
    data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
    len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
    return true;
}

auto Vm::elem_bits(std::uint32_t data, std::uint32_t i, std::uint32_t esize, ElemKind kind)
    -> std::uint64_t {
    // esize 只可能是 4 或 8（sema 已把算法限制在数值/布尔/字符串元素上）；
    // 0 与 >8 只是防御，避免把越界宽度带进 read/write。
    if (esize == 0) esize = 4;
    if (esize > 8) esize = 8;
    // §4.1：元素存储是**同构数组**，按宽度取类型化视图后直接下标读，
    // 而不是"每元素走一次字节读写"。视图建立失败（未对齐/越界）才回退到逐字节路径。
    std::uint64_t raw = 0;
    bool typed = false;
    switch (esize) {
        case 1: {
            const auto sp = typed_span<std::uint8_t>(data, i + 1);
            if (!sp.empty()) { raw = sp[i]; typed = true; }
            break;
        }
        case 2: {
            const auto sp = typed_span<std::uint16_t>(data, i + 1);
            if (!sp.empty()) { raw = sp[i]; typed = true; }
            break;
        }
        case 4: {
            const auto sp = typed_span<std::uint32_t>(data, i + 1);
            if (!sp.empty()) { raw = sp[i]; typed = true; }
            break;
        }
        default: {
            const auto sp = typed_span<std::uint64_t>(data, i + 1);
            if (!sp.empty()) { raw = sp[i]; typed = true; }
            break;
        }
    }
    if (!typed) {
        raw = load_mem(data, i * esize, esize);
        if (ctx_.trap) return 0;
    }
    if (kind != ElemKind::signed_int) return raw;  // 无符号/浮点/句柄：零扩展即可
    // 有符号整数：按元素宽度符号扩展（i32 元素里的 -1 必须读回 -1，而不是 4294967295）
    switch (esize) {
        case 1: return static_cast<std::uint64_t>(static_cast<std::int64_t>(
                    static_cast<std::int8_t>(raw)));
        case 2: return static_cast<std::uint64_t>(static_cast<std::int64_t>(
                    static_cast<std::int16_t>(raw)));
        case 4: return static_cast<std::uint64_t>(static_cast<std::int64_t>(
                    static_cast<std::int32_t>(raw)));
        default: return raw;
    }
}

auto Vm::elem_cmp(std::uint64_t a, std::uint64_t b, ElemKind kind, int& out) -> bool {
    switch (kind) {
        case ElemKind::signed_int:
        case ElemKind::unsigned_int:
            out = a == b ? 0 : (a < b ? -1 : 1);
            return true;
        case ElemKind::f64_: {
            const auto x = f64_of_bits(a);
            const auto y = f64_of_bits(b);
            out = x == y ? 0 : (x < y ? -1 : 1);
            return true;
        }
        case ElemKind::f32_: {
            const auto x = f32_of_bits(a & 0xFFFF'FFFFu);
            const auto y = f32_of_bits(b & 0xFFFF'FFFFu);
            out = x == y ? 0 : (x < y ? -1 : 1);
            return true;
        }
        case ElemKind::string_: {
            std::string_view x{};
            std::string_view y{};
            if (!str_view(static_cast<std::uint32_t>(a), x)) return false;
            if (!str_view(static_cast<std::uint32_t>(b), y)) return false;
            // string_view 的字典序（按字节无符号比较）——与 `str_compare` 的语义一致
            out = x == y ? 0 : (x < y ? -1 : 1);
            return true;
        }
    }
    out = 0;
    return true;
}

// ---------------------------------------------------------------------------
// 帧
// ---------------------------------------------------------------------------

auto Vm::finish_frame(std::uint64_t& result) -> bool {
    auto& top = ctx_.frames.back();
    const auto arity = top.fn->type.results.size();
    // F22：wasm multi-value —— 脚本函数可以带多个 result（与宿主导入同机制）。
    // **结果在栈顶**：`[stack.size()-arity, stack.size())`，最后一个分量在栈顶。
    // 旧实现从 `stack_base` 取（"函数体恰好只留结果"时才等价），于是 `(i32.const 0) (return (i32.const 6))`
    // 这类"return 之前还留着多余值"的函数会返回**旧的栈底值**——`.wast` 驱动抓到 15 条
    // （return 14 + if 1）。规范里 return/br 不弹栈，多余值随后被丢弃，结果只看栈顶。
    if (arity != 0 && ctx_.stack.size() < top.stack_base + arity) {
        ctx_.trap = Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                           std::format("函数返回时操作数栈不足：需要 {} 个返回值，实际 {}",
                                       arity, ctx_.stack.size() - top.stack_base)};
        ctx_.frames.clear();
        return true;
    }
    // 上限由校验器保证（`wasm::kMaxFuncResults`）。这里再兜一次底：手工构造、
    // 跳过校验的模块也不能让下面的定长数组越界。
    if (arity > wasm::kMaxFuncResults) {
        ctx_.trap = Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                           std::format("函数结果个数 {} 超过解释器上限 {}", arity,
                                       wasm::kMaxFuncResults)};
        ctx_.frames.clear();
        return true;
    }
    // 定长数组 = 脚本 wasm 多值的搬运缓冲：16 是编译期上限，与**宿主**的
    // `abi::kMaxHostResults`（4）无关——宿主结果由 thunk 打进 `HostResult`，
    // 脚本结果走 wasm multi-value，两条路径互不共用这个数组。
    std::array<std::uint64_t, wasm::kMaxFuncResults> rv{};
    std::array<std::uint8_t, wasm::kMaxFuncResults> rv_tag{};
    const auto result_base = ctx_.stack.size() - arity;   // 结果在栈顶，不在栈底
    for (std::size_t i = 0; i < arity && i < rv.size(); ++i) {
        rv[i] = ctx_.stack[result_base + i];
        rv_tag[i] = ctx_.stack_tags[result_base + i];
    }
    // 本帧的 try_table 保护随帧一起消失（正常 return 不触发 handler）
    while (!ctx_.handlers.empty() && ctx_.handlers.back().frame_index + 1 == ctx_.frames.size()) {
        ctx_.handlers.pop_back();
    }
    ctx_.stack.resize(top.stack_base);
    ctx_.stack_tags.resize(top.stack_base);
    ctx_.locals.resize(top.local_base);
    ctx_.local_tags.resize(top.local_base);
    ctx_.ctrls.resize(top.ctrl_base);
    const bool cb_root = ctx_.host_callback_base != kNoCallback &&
                         top.local_base == ctx_.host_callback_base;
    ctx_.frames.pop_back();
    if (cb_root) {
        ctx_.host_callback_base = kNoCallback;  // 回调返回值丢弃，继续外层脚本
        return false;
    }

    if (ctx_.frames.empty()) {
        // 公共 API 只暴露一个整数结果：多值入口取最后一个分量（与"栈顶"一致）。
        result = arity != 0 ? rv[arity - 1] : std::uint64_t{0};
        return true;
    }
    for (std::size_t i = 0; i < arity && i < rv.size(); ++i) push(rv[i], rv_tag[i] != 0);
    return false;
}

/// §22.1 第三本账（fiber 栈）估算器：只数各 vector 的**容量**，不数已用长度。
/// `pending_callbacks` / `thread_globals` 是"容器套容器"，内外两层容量都要算。
/// 不计：`vector` 控制块自身（24 字节，随 `ExecCtx`/`FiberState` 对象分配）、
/// `optional<Diagnostic>` 里 `std::string` 的堆缓冲（宿主堆，大小不可靠测量）。
auto Vm::exec_ctx_bytes(const ExecCtx& c) noexcept -> std::uint64_t {
    std::uint64_t n = 0;
    n += static_cast<std::uint64_t>(c.stack.capacity()) * sizeof(std::uint64_t);
    n += static_cast<std::uint64_t>(c.stack_tags.capacity()) * sizeof(std::uint8_t);
    n += static_cast<std::uint64_t>(c.locals.capacity()) * sizeof(std::uint64_t);
    n += static_cast<std::uint64_t>(c.local_tags.capacity()) * sizeof(std::uint8_t);
    n += static_cast<std::uint64_t>(c.ctrls.capacity()) * sizeof(CtrlFrame);
    n += static_cast<std::uint64_t>(c.frames.capacity()) * sizeof(Frame);
    n += static_cast<std::uint64_t>(c.handlers.capacity()) * sizeof(Handler);
    n += static_cast<std::uint64_t>(c.exns.capacity()) * sizeof(ExnObject);
    n += static_cast<std::uint64_t>(c.pending_callbacks.capacity()) *
         sizeof(PendingCallback);
    for (const auto& cb : c.pending_callbacks) {
        n += static_cast<std::uint64_t>(cb.args.capacity()) * sizeof(std::uint64_t);
    }
    n += static_cast<std::uint64_t>(c.thread_globals.capacity()) *
         sizeof(std::vector<std::uint64_t>);
    for (const auto& g : c.thread_globals) {
        n += static_cast<std::uint64_t>(g.capacity()) * sizeof(std::uint64_t);
    }
    n += static_cast<std::uint64_t>(c.static_inits.capacity()) * sizeof(std::uint32_t);
    return n;
}

void Vm::note_runtime_alloc(std::uint64_t n) {
    if (n == 0) return;
    shared_->stats_runtime_bytes.fetch_add(n, std::memory_order_relaxed);
    shared_->stats_runtime_live_bytes.fetch_add(n, std::memory_order_relaxed);
}

void Vm::note_runtime_release(std::uint64_t n) {
    if (n == 0) return;
    // 只回退"当前占用"；累计分配按定义不回溯。
    // 用饱和减法而不是裸 fetch_sub：当前账是"活着的字节数"，任何记账路径重复释放
    // 都不该把它回绕成 18 EB（那会让所有依赖该账的门禁静默失效）。饱和到 0 至少
    // 保持"当前 ≤ 累计"这一不变量可核对。
    auto& live = shared_->stats_runtime_live_bytes;
    auto cur = live.load(std::memory_order_relaxed);
    while (true) {
        const auto next = cur > n ? cur - n : std::uint64_t{0};
        if (live.compare_exchange_weak(cur, next, std::memory_order_relaxed,
                                       std::memory_order_relaxed)) {
            break;
        }
    }
}

void Vm::account_ctx_stack() {
    const auto now = exec_ctx_bytes(ctx_);
    if (now >= ctx_stack_live_) {
        note_runtime_alloc(now - ctx_stack_live_);
    } else {
        note_runtime_release(ctx_stack_live_ - now);
    }
    ctx_stack_live_ = now;
}

void Vm::release_fiber_stack(FiberState& f) {
    note_runtime_release(f.stack_bytes + f.fixed_bytes);
    f.stack_bytes = 0;
    f.fixed_bytes = 0;
}

void Vm::pop_static_init(std::uint32_t gi) {
    auto& inits = ctx_.static_inits;
    if (inits.empty()) return;
    if (inits.back() == gi) {
        inits.pop_back();
        return;
    }
    const auto it = std::ranges::find(inits, gi);
    if (it != inits.end()) inits.erase(it);
}

void Vm::rollback_static_inits(ExecCtx& c) {
    if (c.static_inits.empty()) return;
    // 只动**本执行体**记录在案的 guard：别的执行体正在初始化的 static 不归我们回滚。
    for (const auto gi : c.static_inits) {
        if (gi >= shared_->shared_values.size()) continue;
        std::uint64_t expected = 1;
        if (std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                .compare_exchange_strong(expected, 0, std::memory_order_acq_rel,
                                         std::memory_order_acquire)) {
            // 与 once_abort 完全一致：唤醒等待方，让它们按"未初始化"重试。
            atomic_sem_of(gi)->release(1024);
        }
    }
    c.static_inits.clear();
}

void Vm::save_current_fiber() {
    if (current_fiber_ < fibers_.size()) {
        if (fibers_[current_fiber_]->is_thread) {
            fibers_[current_fiber_]->globals = globals_;
        } else {
            base_globals_ = globals_;
        }
        auto& f = *fibers_[current_fiber_];
        // §22.1 第三本账：先把 `ctx_` 的栈增长记进账（创建后脚本继续用栈会扩容），
        // 再把 vector 搬进执行体名下。**所有权转移不改变当前占用**：字节已经记过，
        // 只是记账位置从 `ctx_stack_live_` 换成 `FiberState::stack_bytes`。
        account_ctx_stack();
        f.ctx = std::move(ctx_);
        f.stack_bytes = ctx_stack_live_;
        ctx_stack_live_ = 0;
    }
}

auto Vm::switch_to_runnable() -> bool {
    const bool was_done = ctx_.frames.empty() || ctx_.trap.has_value();
    if (was_done) {
        // 当前执行体已结束：先落盘并标记 done，等待它的 join 才能被唤醒。
        save_current_fiber();
        if (current_fiber_ < fibers_.size()) {
            fibers_[current_fiber_]->done = true;
            // 完成信号（迁移后由别的 worker 观察到）。
            if (fibers_[current_fiber_]->finished) {
                fibers_[current_fiber_]->finished->store(true, std::memory_order_release);
            }
        }
    }
    // 先找目标；找不到且当前未结束时绝不能动 ctx_（否则调用方持有的 fr 引用会悬垂）。
    std::size_t target = fibers_.size();
    for (std::size_t k = 1; k < fibers_.size(); ++k) {
        const auto idx = (current_fiber_ + k) % fibers_.size();
        if (idx == current_fiber_) continue;
        if (!fibers_[idx]) continue;  // 已交出给别的 worker
        const auto& f = *fibers_[idx];
        if (f.done || f.ctx.frames.empty()) continue;
        if (f.waiting_on != 0 && is_waiting_for_live(f.waiting_on)) continue;
        target = idx;
        break;
    }
    if (target >= fibers_.size()) return false;

    if (!was_done) {
        save_current_fiber();
        if (current_fiber_ < fibers_.size()) fibers_[current_fiber_]->done = false;
    }
    auto& f = *fibers_[target];
    if (f.waiting_on != 0) f.waiting_on = 0;
    current_fiber_ = static_cast<std::uint32_t>(target);
    ctx_ = std::move(f.ctx);
    f.ctx = ExecCtx{};
    // §22.1：执行体栈的字节随 vector 一起搬进 `ctx_`，当前占用不变。
    ctx_stack_live_ = f.stack_bytes;
    f.stack_bytes = 0;
    if (f.is_thread) {
        globals_ = std::move(f.globals);
    } else {
        globals_ = base_globals_;
    }
    quantum_left_ = quantum_;
    return true;
}

auto Vm::has_other_runnable() const -> bool {
    for (std::size_t i = 0; i < fibers_.size(); ++i) {
        if (i == current_fiber_) continue;
        if (!fibers_[i]) continue;  // 已交出给别的 worker
        const auto& f = *fibers_[i];
        if (f.done || f.ctx.frames.empty()) continue;
        if (f.waiting_on != 0 && is_waiting_for_live(f.waiting_on)) continue;
        return true;
    }
    return false;
}

auto Vm::fiber_create(std::uint32_t args, std::uint32_t func, std::uint32_t nargs,
                      bool is_thread) -> std::uint32_t {
    const auto imported = module_->imported_func_count();
    const auto total = imported + static_cast<std::uint32_t>(module_->funcs.size());
    if (func < imported || func >= total) return 0;
    const auto& callee = module_->funcs[func - imported];
    if (is_thread) {
        // §6.1：线程数上限（默认 256，`CUPEL_MAX_THREADS` 覆盖）。
        if (shared_->live_threads.fetch_add(1, std::memory_order_acq_rel) + 1 >
            shared_->max_threads) {
            shared_->live_threads.fetch_sub(1, std::memory_order_acq_rel);
            ctx_.trap = failure(ErrCode::rt_trap, SourcePos{},
                                std::format("线程数超过上限 {}（CUPEL_MAX_THREADS）",
                                            shared_->max_threads));
            return 0;
        }
        auto task = std::make_shared<SharedState::ThreadTask>();
        // §6.1 park/unpark：许可信号量与槽位同寿命，创建时建好——park/unpark 就能无锁查找。
        task->park_sem = std::make_shared<std::counting_semaphore<1000000>>(0);
        shared_->thread_tasks.push_back(task);
        // §22.1 第三本账：线程任务的宿主对象（ThreadTask + park 信号量）。
        // **不计** OS 线程栈（通常 ~1 MiB）：那是宿主分配、不可移植地测量，
        // 而且不是运行时"对象"（见 GcStats 的"不计入"清单）。
        note_runtime_alloc(sizeof(SharedState::ThreadTask) +
                           sizeof(std::counting_semaphore<1000000>));
        // §6.1：优先复用退役的 Vm（省掉构造 + 一堆 vector 分配），取不到再 fork。
        auto worker = acquire_reused();
        if (!worker) worker = std::make_shared<Vm>(fork_for_thread());
        // §6.9：把 token 槽的取消标志接到线程的 Vm 上——`t.cancel()` 只拿得到 token
        // 下标（写 `task->flags->cancel`），线程的取消检查点轮询的是同一个对象。
        worker->flags_ = task->flags;
        std::vector<std::uint64_t> argv(nargs);
        for (std::uint32_t i = 0; i < nargs; ++i) {
            argv[i] = load_mem(args, i * 8u, 8);
        }
        const auto fidx = func;
        const auto token = kThreadTokenBit | static_cast<std::uint32_t>(shared_->thread_tasks.size());
        shared_->threads_pending.fetch_add(1, std::memory_order_acq_rel);
        if (t_on_worker) {
            // 嵌套 spawn：没有空闲 worker 可等，直接在独立 Vm 上同步跑完。
            const auto rc = worker->invoke(fidx, argv);
            if (!rc && rc.error().code == ErrCode::rt_thread_cancelled) {
                task->cancelled.store(true, std::memory_order_release);
            }
            shared_->threads_pending.fetch_sub(1, std::memory_order_acq_rel);
            task->done.release();
            return token;
        }
        auto shared = shared_;
        // §6.1：真 `std::thread` 投影（不再投递到 worker 池）。T 不占 P、不被偷取，
        // 与 F 只共享 GC 参与协议（safepoint / gcmap / 写屏障）。
        task->th = std::thread([worker = std::move(worker), fidx, argv = std::move(argv), task,
                                shared]() mutable {
            const bool prev = t_on_worker;
            t_on_worker = true;
            shared->workers_active.fetch_add(1, std::memory_order_acq_rel);
            const auto self_tid =
                static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
            task->tid.store(self_tid, std::memory_order_release);
            // 记录宿主线程 id：用于证明"一个 spawn 一个真 OS 线程"。
            {
                const auto tid = std::hash<std::thread::id>{}(std::this_thread::get_id());
                while (shared->thread_ids_lock.test_and_set(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                if (std::ranges::find(shared->thread_ids, tid) == shared->thread_ids.end()) {
                    shared->thread_ids.push_back(tid);
                    shared->distinct_threads.store(shared->thread_ids.size(),
                                                   std::memory_order_relaxed);
                }
                shared->thread_ids_lock.clear(std::memory_order_release);
            }
            const auto rc = worker->invoke(fidx, argv);
            // §6.9：记录结束形态（取消 → join 的 ABI 返回值 1，见 fiber_join）。
            if (!rc && rc.error().code == ErrCode::rt_thread_cancelled) {
                task->cancelled.store(true, std::memory_order_release);
            }
            if (shared->workers_active.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                // 最后一个线程退出：推进纪元，让主执行体在下一个安全点补做 deferred GC。
                shared->gc_epoch.fetch_add(1, std::memory_order_release);
            }
            shared->threads_pending.fetch_sub(1, std::memory_order_acq_rel);
            // 被 detach 的线程在这里把计数还回去（join 路径由 join 方减）。
            if (task->joined.load(std::memory_order_acquire)) {
                shared->detached_running.fetch_sub(1, std::memory_order_acq_rel);
            }
            t_on_worker = prev;
            // 延迟销毁：VmScope 已在 `invoke` 返回时注销过它，这里只是**推迟**，
            // 避免"快照/偷取正在用它、对象已被 free"（见 `vm_graveyard` 说明）。
            Vm::retire_into(shared, std::move(worker));
            task->done.release();
        });
        return token;
    }
    FiberState f{};
    f.is_thread = is_thread;
    // 跨 worker 完成信号：创建时分配，结束时置位（本地路径只看 `done`，不受影响）。
    f.finished = std::make_shared<std::atomic<bool>>(false);
    if (is_thread) {
        f.globals = globals_;
        for (std::size_t i = 0; i < f.globals.size(); ++i) {
            if (i < shared_->shared_global.size() && shared_->shared_global[i]) continue;
            if (i < module_->globals.size()) f.globals[i] = module_->globals[i].init;
        }
    }
    f.ctx.locals.assign(callee.total_locals(), 0);
    f.ctx.local_tags.assign(callee.total_locals(), 0);
    for (std::uint32_t i = 0; i < nargs && i < callee.type.params.size(); ++i) {
        f.ctx.locals[i] = load_mem(args, i * 8u, 8);
    }
    f.ctx.frames.push_back(Frame{&callee, 0, 0, 0, 0});
    push_func_label(f.ctx.ctrls, callee, 0);
    f.id = next_fiber_id_++;
    f.worker_id = 0;
    // §22.1 第三本账：新执行体的栈容量（locals/frames 已就绪）与完成信号是运行时
    // 内部对象。栈容量按 vector capacity 估算，固定字节算 `finished` 的原子量。
    f.stack_bytes = exec_ctx_bytes(f.ctx);
    f.fixed_bytes = sizeof(std::atomic<bool>);
    note_runtime_alloc(f.stack_bytes + f.fixed_bytes);
    // §13 交接策略：主执行体创建的 fiber 直接放进**待取池**，由空闲 worker 接手执行。
    // 这样 worker 的 steal_and_resume 才有活可干（旧实现从不 push，池永远是空的，
    // "能接手"等于"永远不接手"）。
    // 只在主执行体侧交接：worker 上创建的 fiber 留在自己的队列（避免把自己的执行体
    // 交给别人后本地 ctx 失效）。
    if (handoff_ok_() && !t_on_worker) {
        const auto idx = static_cast<std::uint32_t>(fibers_.size());
        fibers_.push_back(nullptr);  // 槽位空：所有权已交出去
        outbound_[idx] = f.finished;
        shared_->fiber_handoffs.fetch_add(1, std::memory_order_relaxed);
        shared_->handoff_pending.fetch_add(1, std::memory_order_acq_rel);
        // 直接包装成**池任务**：worker 取到任务就会新建自己的 Vm 跑它，
        // 空闲 worker 天然会来取（`steal_pool` 那条路只有"刚跑完 thread 任务"的
        // worker 才会碰，空闲 worker 阻塞在 wake_ 上永远不取）。
        {
            auto owned = std::make_shared<FiberState>(std::move(f));
            auto worker = std::make_shared<Vm>(fork_for_thread());
            const auto* src_funcs = module_->funcs.data();
            auto shared = shared_;
            default_worker_pool().submit(
                [worker = std::move(worker), owned = std::move(owned), src_funcs,
                 shared]() mutable {
                    const bool prev = t_on_worker;
                    t_on_worker = true;
                    shared->workers_active.fetch_add(1, std::memory_order_acq_rel);
                    worker->run_handed_fiber(std::move(owned), src_funcs);
                    shared->handoff_pending.fetch_sub(1, std::memory_order_acq_rel);
                    if (shared->workers_active.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        shared->gc_epoch.fetch_add(1, std::memory_order_release);
                    }
                    t_on_worker = prev;
                });
        }
        return idx + 1u;
    }
    fibers_.push_back(std::make_unique<FiberState>(std::move(f)));
    return static_cast<std::uint32_t>(fibers_.size());
}

/// §14：把退役的 worker Vm 放进墓地（不析构）。低频（每个 thread 任务一次）。
/// 静态形式：池任务的 lambda 没有 `this`（它就是 worker 自己）。
/// §6.1：从自由表取一个可复用的 Vm（同一 SharedState、同一模块），并把它重置到
/// "可以重新 invoke"的状态。取不到返回 nullptr（调用方 fork 一个新的）。
auto Vm::acquire_reused() -> std::shared_ptr<Vm> {
    for (;;) {
        std::shared_ptr<Vm> cand{};
        {
            while (shared_->graveyard_lock.test_and_set(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            if (shared_->vm_free.empty()) {
                shared_->graveyard_lock.clear(std::memory_order_release);
                return nullptr;
            }
            cand = std::move(shared_->vm_free.back());
            shared_->vm_free.pop_back();
            shared_->graveyard_lock.clear(std::memory_order_release);
        }
        if (!cand) continue;
        // 必须是同一份共享状态与同一模块，否则状态不兼容（直接丢弃）。
        if (cand->shared_.get() != shared_.get() || cand->module_.get() != module_.get()) {
            continue;
        }
        cand->reset_for_reuse();
        shared_->gc_vm_reused.fetch_add(1, std::memory_order_relaxed);
        return cand;
    }
}

/// §6.1：把 Vm 重置到"可以再次 invoke"的状态。`invoke` 自己会重置大部分执行期状态，
/// 这里清的是**跨程序残留**：执行体队列、宿主表、GC 线程标志（尤其 `leaving`——
/// 上一个 VmScope 退出时置过它，不清就会让根扫描跳过这个 Vm）。
void Vm::reset_for_reuse() {
    // 用 clear() 而不是 `ctx_ = ExecCtx{}`：后者会把复用对象的 vector 容量全部释放，
    // 复用就白做了（实测 acquire 段 10µs 主要花在这里）。
    ctx_.stack.clear();
    ctx_.stack_tags.clear();
    ctx_.locals.clear();
    ctx_.local_tags.clear();
    ctx_.ctrls.clear();
    ctx_.frames.clear();
    ctx_.handlers.clear();
    ctx_.exns.clear();
    ctx_.trap.reset();
    ctx_.finalizer_active = false;
    ctx_.finalizer_offset = 0;
    ctx_.finalizer_base = 0;
    ctx_.pending_callbacks.clear();
    ctx_.host_callback_base = 0xFFFF'FFFFu;
    ctx_.thread_globals.clear();
    ctx_.static_inits.clear();
    ctx_.yield_requested = false;
    // §22.1 第三本账：执行体队列被销毁 → 各执行体占的栈字节从**当前占用**扣回
    // （累计分配按定义保留）；`ctx_` 的 vector 容量被刻意保留（复用目的），
    // 所以随后用 `account_ctx_stack()` 只对内层容器被清掉的部分做收缩记账。
    for (auto& up : fibers_) {
        if (up) release_fiber_stack(*up);
    }
    fibers_.clear();
    account_ctx_stack();
    outbound_.clear();
    files_.clear();
    maps_.clear();
    sets_.clear();
    stats_ = RunStats{};
    current_fiber_ = 0;
    main_finished_ = false;
    main_result_ = 0;
    gc_tick_ = 0;
    reap_tick_ = 0;
    gc_seen_epoch_ = 0;
    // §6.9：复用的 Vm 不能带上一个线程的取消标志/entersyscall 申报。
    flags_ = std::make_shared<ThreadFlags>();
    blocking_armed_ = false;
    if (gc_thread_) {
        gc_thread_->leaving.store(false, std::memory_order_release);
        gc_thread_->in_join.store(false, std::memory_order_release);
        gc_thread_->blocking_active.store(false, std::memory_order_release);
        gc_thread_->parked_seq.store(0, std::memory_order_release);
        gc_thread_->phase.store(0, std::memory_order_release);
        gc_thread_->satb_local.clear();
        gc_thread_->barrier.clear();
        gc_thread_->gray.clear();
        gc_thread_->assist_active = 0;
    }
}

void Vm::retire_into(const std::shared_ptr<SharedState>& shared, std::shared_ptr<Vm> vm) {
    if (!vm || !shared) return;
    while (shared->graveyard_lock.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    // 进自由表（可复用）；自由表超过上限时转入墓地（只等销毁，不再复用）。
    if (shared->vm_free.size() < 64) {
        shared->vm_free.push_back(std::move(vm));
    } else {
        shared->vm_graveyard.push_back(std::move(vm));
    }
    shared->gc_vm_retired.fetch_add(1, std::memory_order_relaxed);
    shared->graveyard_lock.clear(std::memory_order_release);
}

/// §14：清空墓地。**只允许在没有标记、没有停车快照、没有活跃 worker 时调用**——
/// 那些时刻才保证没有任何线程还持有墓地里的 `Vm*`。
auto Vm::drain_graveyard() -> std::size_t {
    if (!shared_) return 0;
    if (shared_->workers_active.load(std::memory_order_acquire) != 0) return 0;
    if (shared_->gc_stw_owner.load(std::memory_order_acquire)) return 0;
    if (gc_thread_ != nullptr && gc_thread_->phase.load(std::memory_order_acquire) != 0) return 0;
    std::vector<std::shared_ptr<Vm>> doomed{};
    while (shared_->graveyard_lock.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    doomed.swap(shared_->vm_graveyard);
    shared_->gc_vm_reaped.fetch_add(doomed.size(), std::memory_order_relaxed);
    shared_->graveyard_lock.clear(std::memory_order_release);
    return doomed.size();  // doomed 在这里析构 —— 此时无人持有它们的裸指针
}

/// §6.1：一次运行结束时释放自由表（不再复用，直接销毁；此时已无 worker 在跑）。
auto Vm::release_vm_pool() -> std::size_t {
    if (!shared_) return 0;
    std::vector<std::shared_ptr<Vm>> doomed{};
    while (shared_->graveyard_lock.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    for (auto& up : shared_->vm_free) doomed.push_back(std::move(up));
    shared_->vm_free.clear();
    for (auto& up : shared_->vm_graveyard) doomed.push_back(std::move(up));
    shared_->vm_graveyard.clear();
    shared_->graveyard_lock.clear(std::memory_order_release);
    shared_->gc_vm_reaped.fetch_add(doomed.size(), std::memory_order_relaxed);
    return doomed.size();
}

void Vm::run_handed_fiber(std::shared_ptr<FiberState> f,
                          const wasm::Func* src_funcs) {
    if (!f) return;
    const auto rebase = [&](Frame& fr) {
        if (fr.fn == nullptr || src_funcs == nullptr) return;
        const auto idx = static_cast<std::size_t>(fr.fn - src_funcs);
        if (idx < module_->funcs.size()) fr.fn = &module_->funcs[idx];
    };
    for (auto& fr : f->ctx.frames) rebase(fr);
    (void)resume_fiber(*f, RunOptions{});
}

/// 执行体交接是否可用：至少要有一个 worker，且用户没关掉（`CUPEL_FIBER_HANDOFF=0`）。
auto Vm::handoff_ok_() const -> bool {
    // 默认**关闭**：交接后 main 不再能把执行体当"本地 fiber"协作调度，而 main 侧的
    // 通道接收目前还不能挂起等待外部生产者（docs/guide/09 的生产者/消费者示例立刻失败）。
    // 打开方式 `CUPEL_FIBER_HANDOFF=1`；等"main 侧通道可挂起"落地后再默认开启。
    static const bool enabled = [] {
        const char* env = env_get("CUPEL_FIBER_HANDOFF");
        return env != nullptr && env[0] == '1';
    }();
    if (!enabled) return false;
    if (!shared_) return false;
    const auto hw = default_worker_pool().size();
    return hw > 1;
}

void Vm::start_host_callback() {
    if (ctx_.pending_callbacks.empty()) return;
    auto cb = std::move(ctx_.pending_callbacks.front());
    ctx_.pending_callbacks.erase(ctx_.pending_callbacks.begin());
    const auto imported = module_->imported_func_count();
    const auto total = imported + static_cast<std::uint32_t>(module_->funcs.size());
    if (cb.func < imported || cb.func >= total) return;
    const auto& callee = module_->funcs[cb.func - imported];
    const auto local_base = static_cast<std::uint32_t>(ctx_.locals.size());
    const auto stack_base = static_cast<std::uint32_t>(ctx_.stack.size());
    ctx_.locals.resize(local_base + callee.total_locals(), 0);
    ctx_.local_tags.resize(local_base + callee.total_locals(), 0);
    const auto n = std::min<std::size_t>(cb.args.size(), callee.type.params.size());
    for (std::size_t k = 0; k < n; ++k) ctx_.locals[local_base + k] = cb.args[k];
    ctx_.frames.push_back(
        Frame{&callee, 0, local_base, static_cast<std::uint32_t>(ctx_.ctrls.size()), stack_base});
    push_func_label(ctx_.ctrls, callee, stack_base);
    ctx_.host_callback_base = local_base;
}

// ---------------------------------------------------------------------------
// 宿主导入（§9 ABI）
// ---------------------------------------------------------------------------

void Vm::append_output(std::string_view s) {
    if (t_out_held) {
        shared_->output.append(s);  // 事务内：调用方已持锁
        return;
    }
    while (shared_->out_lock.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    shared_->output.append(s);
    shared_->out_lock.clear(std::memory_order_release);
}

void Vm::append_output(char c) {
    if (t_out_held) {
        shared_->output.push_back(c);  // 事务内：调用方已持锁
        return;
    }
    while (shared_->out_lock.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    shared_->output.push_back(c);
    shared_->out_lock.clear(std::memory_order_release);
}

auto Vm::host_print_str(std::uint32_t hdr) -> Status {
    const auto len = static_cast<std::uint32_t>(load_mem(hdr, 0, abi::kStringLenBytes));
    if (ctx_.trap) return ctx_.trap;
    const auto begin = static_cast<std::uint64_t>(hdr) + abi::kStringLenBytes;
    if (!check_range(begin, len)) return ctx_.trap;
    append_output(std::string_view{reinterpret_cast<const char*>(shared_->memory.bytes().data() + begin), len});
    return std::nullopt;
}

auto Vm::host_file_open(std::uint32_t path_hdr) -> std::uint32_t {
    const auto len = static_cast<std::uint32_t>(load_mem(path_hdr, 0, abi::kStringLenBytes));
    const auto begin = static_cast<std::uint64_t>(path_hdr) + abi::kStringLenBytes;
    if (!check_range(begin, len)) return 0;
    std::string path{reinterpret_cast<const char*>(shared_->memory.bytes().data() + begin), len};
    // 先按"读写"打开（read_all 需要读）；文件不存在时退回"截断创建"（写用例）。
    auto f = std::make_unique<std::fstream>(path, std::ios::in | std::ios::out);
    if (!f->is_open()) {
        f->clear();
        f->open(path, std::ios::out | std::ios::trunc);
    }
    if (!f->is_open()) return 0;
    files_.push_back(std::move(f));
    return static_cast<std::uint32_t>(files_.size());
}

void Vm::host_file_write(std::uint32_t handle, std::uint32_t str_hdr) {
    if (handle == 0 || handle > files_.size()) return;
    const auto len = static_cast<std::uint32_t>(load_mem(str_hdr, 0, abi::kStringLenBytes));
    const auto begin = static_cast<std::uint64_t>(str_hdr) + abi::kStringLenBytes;
    if (!check_range(begin, len)) return;
    auto& f = files_[handle - 1];
    if (!f || !f->is_open()) return;
    f->write(reinterpret_cast<const char*>(shared_->memory.bytes().data() + begin), len);
    f->flush();
}

void Vm::host_file_close(std::uint32_t handle) {
    if (handle == 0 || handle > files_.size()) return;
    auto& f = files_[handle - 1];
    if (f && f->is_open()) f->close();
}

auto Vm::host_file_is_open(std::uint32_t handle) const -> bool {
    if (handle == 0 || handle > files_.size()) return false;
    const auto& f = files_[handle - 1];
    return f && f->is_open();
}

auto Vm::host_file_read_all(std::uint32_t handle) -> std::uint32_t {
    if (handle == 0 || handle > files_.size()) return 0;
    auto& f = files_[handle - 1];
    if (!f || !f->is_open()) return 0;
    f->clear();
    f->seekg(0, std::ios::beg);
    std::stringstream ss{};
    ss << f->rdbuf();
    const auto text = ss.str();
    const auto n = static_cast<std::uint32_t>(text.size());
    const auto dst = host_alloc_storage(n + abi::kStringLenBytes + 1);
    if (ctx_.trap) return 0;
    store_mem(dst, 0, abi::kStringLenBytes, n);
    if (ctx_.trap) return 0;
    auto buf = shared_->memory.bytes();
    std::memcpy(buf.data() + dst + abi::kStringLenBytes, text.data(), n);
    buf[dst + abi::kStringLenBytes + n] = 0;
    return dst;
}

auto Vm::alloc_string(std::string_view s) -> std::uint32_t {
    const auto n = static_cast<std::uint32_t>(s.size());
    const auto dst = host_alloc_storage(n + abi::kStringLenBytes + 1);
    if (ctx_.trap) return 0;
    store_mem(dst, 0, abi::kStringLenBytes, n);
    if (ctx_.trap) return 0;
    auto buf = shared_->memory.bytes();
    std::memcpy(buf.data() + dst + abi::kStringLenBytes, s.data(), n);
    buf[dst + abi::kStringLenBytes + n] = 0;
    return dst;
}

auto Vm::mutex_for(std::uint32_t handle) -> std::mutex* {
    if (handle == 0) return nullptr;
    if (is_global_handle(handle)) {
        auto& slot = shared_->global_mutexes[handle_index(handle)];
        if (!slot) {
            slot = std::make_unique<std::mutex>();
            // §22.1 第三本账：全局 mutex 懒创建（乱序 map 的节点开销不可见）。
            note_runtime_alloc(sizeof(std::mutex));
        }
        return slot.get();
    }
    if (handle > shared_->mutexes.size()) return nullptr;
    return shared_->mutexes[handle - 1].get();
}

auto Vm::host_alloc(std::uint32_t size) -> std::uint32_t {
    // 快路径：本分区 arena 里切一块，**不取任何跨线程锁**（§14 阶段 A）。
    constexpr std::uint32_t kAlign = 8;
    const auto need = (size + kAlign - 1) / kAlign * kAlign;
    auto& p = part();
    if (p.arena_cur + need <= p.arena_end) {
        const auto out = p.arena_cur;
        p.arena_cur += need;
        return out;
    }
    return alloc_new_slab(need);
}

/// §22.1 第二本账（容器/字符串存储）：所有 `str_*` / `vector_*` 的缓冲分配都从这里走，
/// 不再直接调 `host_alloc`。语义与 `cupel.alloc` 完全一致（同一 bump arena、同一对齐），
/// 唯一区别是**记账**：请求的字节数累加进 `stats_storage_bytes`（累计、只增）。
/// 记的是请求值而不是对齐后的 slab 字节：与 `cupel.alloc` 的口径保持一致，
/// 这样"脚本申请了多少存储"在三本账里可直接核对。
auto Vm::host_alloc_storage(std::uint32_t size) -> std::uint32_t {
    const auto out = host_alloc(size);
    if (ctx_.trap) return out;  // 分配失败（堆耗尽）不记账
    if (size != 0) {
        shared_->stats_storage_bytes.fetch_add(size, std::memory_order_relaxed);
    }
    return out;
}

/// 慢路径（每 16 KiB 一次）：向全局堆要一个新 slab，并把它登记到本分区的页属主。
auto Vm::alloc_new_slab(std::uint32_t need) -> std::uint32_t {
    std::lock_guard lk(shared_->gc_mu);
    shared_->lock_mem();
    constexpr std::uint32_t kSlab = 16 * 1024;
    constexpr std::uint32_t kAlign = 16 * 1024;  // slab 必须按页属主粒度对齐
    const auto slab = need > kSlab ? ((need + kSlab - 1) / kSlab) * kSlab : kSlab;
    const std::uint64_t begin =
        (static_cast<std::uint64_t>(shared_->heap_top) + kAlign - 1) / kAlign * kAlign;
    const std::uint64_t end = begin + slab;
    if (end > shared_->memory.size_bytes()) {
        const std::uint64_t shortfall = end - shared_->memory.size_bytes();
        const auto pages = static_cast<std::uint32_t>((shortfall + rt::kPageSize - 1) / rt::kPageSize);
        if (shared_->memory.grow(pages) < 0) {
            shared_->unlock_mem();
            ctx_.trap = failure(ErrCode::rt_oob, SourcePos{},
                            std::format("堆耗尽：申请 {} 字节，线性内存已到上限", need));
            return 0;
        }
    }
    shared_->heap_top = static_cast<std::uint32_t>(end);
    shared_->unlock_mem();
    // 线性内存的新字节由 LinearMemory::reserve 清零；slab 归属在锁外发布。
    shared_->publish_pages(static_cast<std::uint32_t>(begin), static_cast<std::uint32_t>(end),
                           part().id);
    auto& p = part();
    p.arena_cur = static_cast<std::uint32_t>(begin) + need;
    p.arena_end = static_cast<std::uint32_t>(end);
    return static_cast<std::uint32_t>(begin);
}

// ---------------------------------------------------------------------------
// 托管堆（§5）：标记-清除 + 保守根扫描 + 安全点 finalizer
// ---------------------------------------------------------------------------

// ============================================================================
// 并发 GC（§5.1）：SATB 屏障 + 快照根 + 后台标记 + 并发清扫
// ============================================================================

void Vm::finalize_statics() {
    if (!shared_ || !module_ || !owns_shared_ || gc_thread_ == nullptr) return;
    // 收尾只跑一次：正常路径由 `run()` 在 `_start` 返回后调用；`~Vm` 只是兜底
    // （对象由 `invoke` 直接跑过、没走 `run()` 时），此时这里直接返回。
    {
        while (shared_->static_lock.test_and_set(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        if (shared_->statics_finalized) {
            shared_->static_lock.clear(std::memory_order_release);
            return;
        }
        shared_->statics_finalized = true;
        shared_->static_lock.clear(std::memory_order_release);
    }
    // 反复取空登记表：析构函数自己也可能首次进入某个 static（合法），那会在
    // finalize 期间追加新条目；按同样的 LIFO 规则把它们也销毁掉，直到表空。
    // `invoke` 会重置 `stats_`（每次 exec 都把它清零）：析构是退出收尾，不能把
    // 脚本本体的执行统计（`--stats` 读的就是它）覆盖成最后一次析构的数字。
    const auto saved_stats = stats_;
    for (;;) {
        std::vector<SharedState::StaticDtor> batch{};
        {
            while (shared_->static_lock.test_and_set(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            batch.swap(shared_->static_dtors);
            shared_->static_lock.clear(std::memory_order_release);
        }
        if (batch.empty()) break;
        // **LIFO**：后初始化的先销毁（表按初始化完成顺序追加）。
        for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
            const std::array<std::uint64_t, 1> args{it->addr};
            // 析构抛异常/trap 不能打断其余对象的销毁（C++ 语义是 terminate，
            // 这里选择"继续按 LIFO 销毁，不掩盖原始退出状态"）；错误已写入
            // `ctx_.trap`，下一次 `invoke` 会在 exec 入口清掉它。
            (void)invoke(it->fn, args);
        }
    }
    // 收尾不是"脚本本体"：把执行统计还原回 `_start` 的数字（`--stats` 可观测）。
    stats_ = saved_stats;
}

Vm::~Vm() {
    gc_join();
    // §22.3.1 第 6 条兜底：若调用方直接用 `invoke` 跑过脚本、没有走 `run()`，
    // static 对象仍然要在 Vm 销毁前按 LIFO 析构。worker Vm（`owns_shared_ == false`）
    // 在这里什么都不做——静态对象属于创建 SharedState 的主 Vm。
    finalize_statics();
    // §22.1 第三本账：销毁前把本实例仍持有的运行时对象从**当前占用**里扣回；
    // 累计分配不回溯（它记的是"曾经分配过多少"）。`shared_` 是成员，
    // 在函数体执行期间仍然有效。
    if (shared_) {
        for (auto& up : fibers_) {
            if (up) release_fiber_stack(*up);
        }
        note_runtime_release(ctx_stack_live_);
        ctx_stack_live_ = 0;
    }
}
// `inline`：这两个特殊成员是 `= default` 的**类外**定义，不加 inline 就不是隐式内联，
// 于是在每个"用到 Vm 移动"的 TU 里各发射一份 → 与模块里的定义多重符号（LNK2005）。
// 这类问题只在**另一个 TU 也移动 Vm** 时出现（例如新工具用 make_unique 构造含有 Vm 的包装），
// 加 inline 是正确修法，而不是在工具侧规避。
inline Vm::Vm(Vm&& other) noexcept = default;
inline auto Vm::operator=(Vm&& other) noexcept -> Vm& = default;

auto Vm::gc_alloc(std::uint32_t size, std::uint32_t fin, std::uint32_t layout)
    -> std::uint32_t {
    // GC stress：在分配**之前**每 64 次启动一轮异步回收，放大写屏障/根覆盖问题。
    // 不能放返回前——新对象还没被调用方存入根，同步回收会把它清掉。
    if (gc_stress_ && (++gc_stress_tick_ % 64u) == 0) gc_start_async();
    if (size == 0) size = 4;
    size = (size + 7u) & ~7u;
    std::uint32_t payload = 0;
    bool should_start = false;
    bool stw_due = false;
    bool assisting = false;
    auto& p = part();
    {
        // 只锁本分区：worker 之间不再有共享的分配锁（§14 阶段 A）。
        std::lock_guard lk(p.mu);
        // A/B 逃生门（`CUPEL_NO_TLAB=1`）：关掉 per-P 本地分配缓冲时，再取一把
        // **全局** gc_mu，让所有 worker 的分配在这里排队——即"单锁分配"的旧形态。
        // 锁序与其它路径一致（p.mu → gc_mu，见 alloc_new_slab 也是这个顺序），
        // 因此不会与清扫（分区锁 → gc_mu）产生反向加锁。
        std::optional<std::lock_guard<std::recursive_mutex>> global_lk{};
        if (!kLocalAllocBuf) global_lk.emplace(shared_->gc_mu);
        const auto phase = gc_thread_->phase.load(std::memory_order_relaxed);
        const bool concurrent = phase != 0;
        assisting = phase == 1;
        // §4.2：新对象的"黑"是相对**当前**颜色说的（染色反转）。
        const bool color_now = (shared_->gc_color.load(std::memory_order_acquire) & 1u) != 0;

        // 从自由队列取块：**队首优先、全程 O(1)**（`free_head` 游标 + swap-remove）。
        // 旧实现是"从头线性找第一个够大的 + erase(begin+k)"：erase 会搬走后面的
        // 全部元素。一轮清扫之后自由队列里有 N 块时，取空它就要 N²/2 次元素搬运
        // （每块 4 字节），成千上万块的规模下是 GB 级 memmove——它把"分配"变成了
        // 与自由队列长度平方相关的操作，也让 GC 越晚、单次分配越慢。
        // 语义与旧实现一致：任何 `size ≥ 请求` 的块都能复用；只有"不够大的块"才
        // 需要往后扫（同尺寸负载下几乎不发生），扫到后 swap 到队尾再弹，仍不搬元素。
        std::uint32_t idx = 0xFFFF'FFFFu;
        if (p.free_count() > 0) {
            if (p.objects[p.free[p.free_head]].size >= size) {
                idx = p.free_pop_front();
            } else {
                for (std::size_t k = p.free_head; k < p.free.size(); ++k) {
                    if (p.objects[p.free[k]].size < size) continue;
                    idx = p.free[k];
                    p.free_take_at(k);
                    break;
                }
            }
        }

        if (idx != 0xFFFF'FFFFu) {
            payload = p.objects[idx].offset;
            p.objects[idx].size = size;
            p.objects[idx].fin = fin;
            p.objects[idx].layout = layout;
            // 出生即黑：新对象的标记位直接等于**当前**颜色，因此本轮不会被 sweep 当白回收
            // （下一轮翻轮后它自然变白，无需清零）。
            p.objects[idx].marked = color_now;
            (void)concurrent;
            p.objects[idx].pending_final = false;
            p.objects[idx].freed = false;
        } else {
            const auto base = host_alloc(size + abi::kGcHeaderBytes);
            if (ctx_.trap) return 0;
            payload = base + abi::kGcHeaderBytes;
            GcObject o{};
            o.offset = payload;
            o.size = size;
            o.fin = fin;
            o.layout = layout;
            o.marked = color_now;
            p.objects.push_back(o);
            idx = static_cast<std::uint32_t>(p.objects.size() - 1);
            p.index.insert(payload, idx);
        }

        for (std::uint32_t k = 0; k < size; k += 4) shared_->memory.write(payload + k, 4, 0);
        shared_->memory.write(payload - abi::kGcHeaderBytes, 4, size);
        shared_->memory.write(payload - abi::kGcHeaderBytes + 4, 4, 0);
        shared_->memory.write(payload - abi::kGcHeaderBytes + 8, 4, fin);
        shared_->memory.write(payload - abi::kGcHeaderBytes + 12, 4, 0);

        p.total_bytes += size;
        p.live_bytes += size;
        p.alloc_since += size;
        // 统计走分区本地计数（stats 时求和）：分配热路径上**不碰任何共享原子**。
        should_start = !concurrent && p.alloc_since >= gc_thread_->goal_bytes;
        // 阶段 B：worker 主动发起并发回收的节流判据也用**分区本地**计数，
        // 分配热路径上不碰共享原子（GC 总字节不在每次分配时更新）。
        // 阶段 B 的时间节流：worker 每 200ms 最多主动发起一次停车快照，
        // 既能让回收与 mutator 重叠，又不会在 8 worker 下退化成一直停车。
        // （曾经用"每 4 MiB 分配"做节流，但分区计数每次清扫都清零，判据不可靠。）
        (void)size;
        stw_due = !concurrent && gc_last_stw_try_ + std::chrono::milliseconds(200) <=
                                     std::chrono::steady_clock::now();
    }
    // GOGC 触发是**异步**的：启动后台标记后立刻返回，mutator 继续执行。
    if (should_start) {
        static const bool dbg = env_get("CUPEL_GC_DBG") != nullptr;
        // 只有一个执行体在跑、且主执行体阻塞在 join 上（ctx 稳定）时，
        // 直接做完一轮回收，不必停车（没有别的 mutator 需要停）。
        // 主执行体在 join 里不会碰 wasm 状态，扫描它的 ctx 是安全的。
        const bool solo = shared_->workers_active.load(std::memory_order_acquire) == 1 &&
                          shared_->main_blocked_in_join.load(std::memory_order_relaxed);
        if (solo && !stw_owner_) {
            stw_owner_ = true;
            gc_start_async();  // stw_owner_ 为真：绕开 deferred，正常标记
            gc_join();
            stw_owner_ = false;
        } else if (t_on_worker && stw_due &&
                   shared_->workers_active.load(std::memory_order_acquire) > 0) {
            // 阶段 B：worker 主动发起"停车快照 + 并发标记"——**默认关闭**。
            // 2026-11-27 实测：开启后 ASan 报 `gc_mark_roots_of` 读到正被 mutator
            // 修改的 locals（并发扫描未真正停车的 Vm），debug 构建下还会踩 CRT assert。
            // 停车到齐的计数已按 Vm 精确化（in_join），但仍有其它窗口未封住，
            // 因此先做成开关，等"标记只读已固定分区"这条彻底落地再默认打开。
            gc_last_stw_try_ = std::chrono::steady_clock::now();
            gc_stw_collect();
        } else {
            gc_start_async();
        }
    }
    // 分配者 assist：标记期按分配量分摊标记工作（§5.2）。
    if (assisting) gc_assist(size);
    return payload;
}

void Vm::gc_mark_word(std::uint64_t w) {
    const auto h = static_cast<std::uint32_t>(w & 0xFFFF'FFFFull);
    if (h == 0) return;
    // §14 阶段 B（并行标记）：根快照不全部堆进"发起者"的队列，而是按轮转**分片**
    // 到各参与 Vm 的灰色队列。否则其它 worker 的 assist 一上来就空转，
    // 实际只有发起者在标记（旧实现的真实现状）。
    // 调用方持 gc_mu（根快照期间），所以这里直接改别的 Vm 的队列是安全的。
    auto& vms = shared_->vms;
    if (vms.size() <= 1) {
        gc_thread_->gray.push_back(h);
        return;
    }
    for (std::size_t k = 0; k < vms.size(); ++k) {
        const auto idx = (shared_->gc_root_shard++) % vms.size();
        Vm* target = vms[idx];
        if (target == nullptr || target->gc_thread_ == nullptr) continue;
        target->gc_thread_->gray.push_back(h);
        return;
    }
    gc_thread_->gray.push_back(h);
}

/// 从**其它** Vm 的灰色队列偷一个句柄（阶段 B 的 work stealing）。调用方持 gc_mu。
auto Vm::gc_steal_gray() -> std::uint32_t {
    auto& vms = shared_->vms;
    if (vms.empty()) return 0;
    for (std::size_t k = 1; k < vms.size(); ++k) {
        const auto idx = (gc_victim_ + k) % vms.size();
        Vm* target = vms[idx];
        if (target == nullptr || target->gc_thread_ == nullptr) continue;
        auto& q = target->gc_thread_->gray;
        if (q.empty()) continue;
        const auto h = q.back();
        q.pop_back();
        gc_victim_ = idx;
        shared_->gc_mark_steals.fetch_add(1, std::memory_order_relaxed);
        return h;
    }
    return 0;
}

void Vm::gc_barrier_range(std::uint32_t addr, std::uint32_t n) {
    shared_->gc_barrier_calls.fetch_add(1, std::memory_order_relaxed);
    if (gc_thread_->phase.load(std::memory_order_acquire) != 1) return;
    if (shared_->satb_closing.load(std::memory_order_acquire)) return;
    // **关闸协议**（去掉全局锁之后正确性的关键）：
    //   mutator：inflight++ → 再读一次 closing → 干活 → inflight--（全部 acq_rel）
    //   marker ：closing=true → 读 inflight → 等 0 → 最后一次 drain → 才 phase=2
    // 两个 acq_rel 组成 Dekker 式的互相可见：要么 marker 看到 inflight>0 并等我们，
    // 要么我们看到 closing=true 直接返回 —— 不会出现"两边都没看到对方"的漏标窗口。
    shared_->satb_inflight.fetch_add(1, std::memory_order_acq_rel);
    if (shared_->satb_closing.load(std::memory_order_acquire)) {
        shared_->satb_inflight.fetch_sub(1, std::memory_order_release);
        return;
    }
    struct InflightGuard {
        std::atomic<std::uint32_t>* counter;
        ~InflightGuard() { counter->fetch_sub(1, std::memory_order_release); }
    } inflight_guard{&shared_->satb_inflight};
    // SATB：覆盖前把旧字记下来（新值由调用方在写后再次调用本函数记录）。
    const auto base = static_cast<std::uint64_t>(addr);
    if (!shared_->memory.in_bounds(base, n)) return;
    // 阶段 B：先写**本 Vm 的**本地缓冲（无锁），攒够一批再发布到共享屏障。
    // 旧实现在每次屏障调用上都取 `gc_mu`——标记期间这等于给 mutator 的每条
    // 句柄写操作加了一把全局锁，是"并发标记反而更慢"的主因。
    auto& local = gc_thread_->satb_local;
    for (std::uint32_t k = 0; k + 4 <= n; k += 4) {
        const auto w = static_cast<std::uint32_t>(shared_->memory.read(base + k, 4));
        if (w != 0) local.push_back(w);
    }
    if (local.size() >= kSatbBatch) flush_satb();
}

/// 把本地 SATB 缓冲发布到**共享**屏障队列（唯一需要 gc_mu 的地方，且按批）。
/// 注意：必须发到共享队列——发到本 Vm 自己的 `barrier` 只有本 Vm 的标记线程会取，
/// 而标记线程通常不是这一台（会漏标，活对象被回收）。
void Vm::flush_satb() {
    auto& local = gc_thread_->satb_local;
    while (!local.empty()) {
        auto* c = acquire_satb_chunk();
        if (c == nullptr) return;   // 极端情况下拿不到 chunk：留在本地，下次再发（不会漏标）
        const auto take = std::min(local.size(), kSatbChunkCap);
        c->n = static_cast<std::uint32_t>(take);
        for (std::size_t i = 0; i < take; ++i) c->words[i] = local[i];
        local.erase(local.begin(), local.begin() + static_cast<std::ptrdiff_t>(take));
        shared_->gc_satb_items.fetch_add(take, std::memory_order_relaxed);
        shared_->gc_satb_flushes.fetch_add(1, std::memory_order_relaxed);
        // MPSC 压栈：`exchange` 也能保证不丢（单消费者整串取走），CAS 版更省一次全序。
        auto* head = shared_->satb_head.load(std::memory_order_relaxed);
        do {
            c->next.store(head, std::memory_order_relaxed);
        } while (!shared_->satb_head.compare_exchange_weak(
            head, c, std::memory_order_release, std::memory_order_relaxed));
    }
}

/// 从回收池取一个 chunk；池空则新建并记进 `satb_arena`。
/// **不进热路径的锁**：只有在池空时才取一次 `graveyard_lock`（已有的低频锁）。
auto Vm::acquire_satb_chunk() -> SharedState::SatbChunk* {
    auto* c = shared_->satb_free.load(std::memory_order_acquire);
    while (c != nullptr) {
        auto* next = c->next.load(std::memory_order_relaxed);
        if (shared_->satb_free.compare_exchange_weak(c, next, std::memory_order_acq_rel,
                                                     std::memory_order_relaxed)) {
            c->next.store(nullptr, std::memory_order_relaxed);
            c->n = 0;
            return c;
        }
    }
    // 池空：低频路径，用已有的低频锁保护 arena 的追加。
    while (shared_->graveyard_lock.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    auto owned = std::make_unique<SharedState::SatbChunk>();
    auto* raw = owned.get();
    shared_->satb_arena.push_back(std::move(owned));
    shared_->graveyard_lock.clear(std::memory_order_release);
    return raw;
}

/// 把共享 chunk 栈上的字并入本 Vm 的灰队列，并把 chunk 归还回收栈。
/// **单消费者**：调用方必须是持 `gc_mu` 的标记线程（或 STW 收尾路径），
/// 因此 `exchange(nullptr)` 一次取走整串即可，不需要逐节点 CAS。
auto Vm::drain_satb_chunks() -> std::size_t {
    auto* list = shared_->satb_head.exchange(nullptr, std::memory_order_acq_rel);
    std::size_t taken = 0;
    while (list != nullptr) {
        auto* next = list->next.load(std::memory_order_relaxed);
        for (std::uint32_t i = 0; i < list->n; ++i) {
            gc_thread_->gray.push_back(list->words[i]);
            ++taken;
        }
        list->n = 0;
        auto* free_head = shared_->satb_free.load(std::memory_order_relaxed);
        do {
            list->next.store(free_head, std::memory_order_relaxed);
        } while (!shared_->satb_free.compare_exchange_weak(
            free_head, list, std::memory_order_release, std::memory_order_relaxed));
        list = next;
    }
    return taken;
}

void Vm::gc_mark_roots_of(Vm& v) {
        // 根快照（§5.3）：全局 + 所有帧局部 + 操作数栈 + 活动异常载荷。
        // 全局：gcmap 给出句柄位图时只扫列出的槽；局部/操作数栈仍保守（F3 剩余）。
        if (v.module_->gc_global_map) {
            for (auto gi : v.module_->gc_global_handles) {
                if (gi < v.globals_.size()) gc_mark_word(v.globals_[gi]);
            }
        } else {
            for (auto w : v.globals_) gc_mark_word(w);
        }
        // 帧局部：有 gcmap 的函数只扫句柄局部槽；没有元数据的函数保守扫整段。
        if (!v.module_->gc_func_locals.empty()) {
            const auto imported = v.module_->imported_func_count();
            for (std::size_t fi = 0; fi < v.ctx_.frames.size(); ++fi) {
                const auto& fr = v.ctx_.frames[fi];
                const auto start = fr.local_base;
                const auto end = fi + 1 < v.ctx_.frames.size() ? v.ctx_.frames[fi + 1].local_base
                                                          : static_cast<std::uint32_t>(v.ctx_.locals.size());
                const auto func_index =
                    static_cast<std::uint32_t>(fr.fn - v.module_->funcs.data()) + imported;
                const wasm::GcFuncLocals* loc = nullptr;
                for (const auto& e : v.module_->gc_func_locals) {
                    if (e.func_index == func_index) {
                        loc = &e;
                        break;
                    }
                }
                if (loc != nullptr) {
                    for (auto slot : loc->slots) {
                        const auto idx = start + slot;
                        if (idx < end && idx < v.ctx_.locals.size()) gc_mark_word(v.ctx_.locals[idx]);
                    }
                } else {
                    for (auto i = start; i < end && i < v.ctx_.locals.size(); ++i) {
                        gc_mark_word(v.ctx_.locals[i]);
                    }
                }
            }
        } else {
            for (auto w : v.ctx_.locals) gc_mark_word(w);
        }
        // 宿主 root（§9.6）：宿主持有的脚本对象句柄也必须是强根。
        for (auto h : shared_->gc_roots) gc_mark_word(h);
        // shared 全局与普通全局都是根。
        for (auto w : shared_->shared_values) gc_mark_word(w);
        // 操作数栈：只扫描动态标记为"可能是句柄"的槽（F3 栈位图）。
        for (std::size_t i = 0; i < v.ctx_.stack.size() && i < v.ctx_.stack_tags.size(); ++i) {
            if (v.ctx_.stack_tags[i] != 0) gc_mark_word(v.ctx_.stack[i]);
        }
        for (const auto& e : v.ctx_.exns) gc_mark_word(e.payload);
    // 挂起 fiber 的根：fiber 被换出后 ctx 不在 ctx_ 里，只扫当前 ctx 会漏。
    for (const auto& fp : v.fibers_) {
        if (!fp) continue;
        const auto& f = *fp;
        for (auto w : f.ctx.locals) gc_mark_word(w);
        for (auto w : f.ctx.stack) gc_mark_word(w);
        for (const auto& e : f.ctx.exns) gc_mark_word(e.payload);
        if (f.is_thread) {
            for (auto w : f.globals) gc_mark_word(w);
        }
    }
}

void Vm::gc_start_async() {
    if (!stw_owner_ && shared_->workers_active.load(std::memory_order_acquire) > 0 &&
        !t_on_worker) {
        gc_stw_collect();
        return;
    }
    // b2d3b2：worker 活跃时不做并发回收，记为 deferred，最后一个 worker 结束后补做。
    if (shared_->workers_active.load(std::memory_order_acquire) > 0 ||
        shared_->threads_pending.load(std::memory_order_acquire) > 0) {
        if (!stw_owner_) {
            shared_->gc_deferred.store(true, std::memory_order_release);
            shared_->gc_epoch.fetch_add(1, std::memory_order_release);
            return;
        }
    }
    if (gc_thread_->phase.load(std::memory_order_relaxed) != 0) return;
    // 阶段 B：这一轮是不是在 worker 活跃期启动的（并发标记的证据之一）。
    if (shared_->workers_active.load(std::memory_order_acquire) > 0) {
        shared_->gc_concurrent_starts.fetch_add(1, std::memory_order_relaxed);
    }
    {
        // `alloc_since` 仍是每分区 O(1) 的节流计数，与标记位无关，照旧清零。
        for (std::uint32_t i = 0; i < shared_->gc_partition_count; ++i) {
            auto& p = shared_->gc_parts[i];
            std::lock_guard plk(p.mu);
            p.alloc_since = 0;
        }
    }
    {
        std::lock_guard lk(shared_->gc_mu);
        if (gc_thread_->phase.load(std::memory_order_relaxed) != 0) return;
        // §4.2/§5.1：**染色反转**——每轮只翻转一个堆级颜色位（O(1)），
        // 不再遍历分区把 `marked` 清零（那是 O(存活对象数) 的隐藏全停顿）。
        // 位置很关键：必须在本轮**确实要开始标记**之后（phase 检查通过）、任何标记之前。
        // 否则被拒绝的启动也会翻轮，`color_flips` 就会多于实际回收轮数。
        shared_->gc_color.fetch_xor(1u, std::memory_order_acq_rel);
        shared_->gc_color_flips.fetch_add(1, std::memory_order_relaxed);
        gc_thread_->barrier.clear();
        gc_thread_->satb_local.clear();
        // 上一轮可能残留未取的共享批次：并进灰队列再清，别把它们留在栈上
        // （否则下一轮会当成"本轮新屏障"重复标记——重复标不会漏标，但会让统计虚高）。
        (void)drain_satb_chunks();
        shared_->satb_closing.store(false, std::memory_order_release);
        gc_thread_->gray.clear();
        gc_thread_->assist_active = 0;
        if (snapshot_valid_) {
            // STW 路径：只能扫"停车到齐"时那批执行体（快照）。STW 期间新注册的
            // Vm 不在这批里——它自己的根在注册时会补扫（见 register_vm 之后那段）。
            snapshot_valid_ = false;
            for (Vm* v : vms_snapshot_) {
                if (v == nullptr || v->gc_thread_ == nullptr) continue;
                if (v->gc_thread_->leaving.load(std::memory_order_acquire)) continue;
                gc_mark_roots_of(*v);
            }
        } else {
            // solo / deferred 路径：此时没有别的 mutator 在跑（workers_active==0 或
            // 主执行体阻塞在 join），扫活列表是安全的——**不能**用快照，
            // 否则这批 Vm 的根会被整体漏掉（ASan 实测：活对象被 finalize）。
            for (Vm* v : shared_->vms) {
                if (v != nullptr) gc_mark_roots_of(*v);
            }
        }
        gc_thread_->mark_start_steps = gc_thread_->steps.load(std::memory_order_relaxed);
        shared_->gc_starter_id.store(vm_id_, std::memory_order_relaxed);
        gc_thread_->phase.store(1, std::memory_order_release);
    }
    if (gc_thread_->worker.joinable()) gc_thread_->worker.join();
    gc_thread_->worker = std::thread(&Vm::gc_mark_worker, this);
}

void Vm::gc_join() {
    if (gc_thread_ != nullptr && gc_thread_->worker.joinable()) gc_thread_->worker.join();
}

void Vm::gc_collect() {
    // `runtime.debug_gc()` 的语义是"**保证**回收一次"，而不是"等后台那轮结束"。
    // 旧实现只 `gc_start_async(); gc_join();`：若此刻后台正有一轮在跑，
    // `gc_start_async` 会直接返回（phase != 0），于是这次调用退化成 join——
    // 而那一轮**翻轮之后**才分配的对象是"出生即黑"，本轮扫不掉，`live_bytes`
    // 因此残留。CUPEL_GC_STRESS=1（每 64 次分配起一轮）下稳定复现：
    // 2 万次短命分配后残留 528 字节（`gc.automatic_collection_on_pressure` 偶发失败）。
    // 现在先等掉在飞的一轮，再**重新**起一轮：翻轮发生在本调用之后，所以调用前
    // 分配的所有对象都会按本轮颜色重新判活，`debug_gc()` 之后"不可达即清零"。
    // 常态（没有在飞的轮次）下行为与旧实现完全一致：仍然只有一轮。
    gc_join();
    gc_start_async();
    gc_join();
}

auto Vm::gc_stats() -> GcStats {
    std::uint64_t total = 0;
    std::uint64_t live = 0;
    for (std::uint32_t i = 0; i < shared_->gc_partition_count; ++i) {
        auto& p = shared_->gc_parts[i];
        std::lock_guard plk(p.mu);
        total += p.total_bytes;
        live += p.live_bytes;
    }
    std::lock_guard lk(shared_->gc_mu);
    // §22.1 三本账：
    //   - `graph_bytes` 现在是在**分配点**独立累加的第一本账（`cupel.alloc_graph`），
    //     语义 = 用户图类型对象的载荷字节，不再是从 GC 分区总量派生的别名；
    //   - `total_bytes` 仍是 GC 分区累计（一切 `gc_alloc` 的载荷，含未走 alloc_graph
    //     的直调分配）。lower 产物全部走 alloc_graph ⇒ 两者相等；手工模块直调
    //     `gc_alloc` 时 `graph_bytes < total_bytes`，差额就是那些"非用户语义"的 GC 对象；
    //   - `storage_bytes` / `runtime_bytes` 分别来自 bump arena 与宿主堆，**不在**
    //     GC 分区账里，因此"三本账相加 == total_bytes"并不成立（见 --gc-stats 输出）。
    // `runtime_bytes` 是**累计**、`runtime_live_bytes` 是**当前**；两者语义不同，
    // 不得互换（累计只增，当前可因执行体销毁而下降）。
    return GcStats{total,
                   shared_->stats_graph_bytes.load(std::memory_order_relaxed),
                   shared_->stats_storage_bytes.load(std::memory_order_relaxed),
                   shared_->stats_runtime_bytes.load(std::memory_order_relaxed),
                   shared_->stats_runtime_live_bytes.load(std::memory_order_relaxed),
                   live,
                   gc_thread_->goal_bytes,
                   shared_->gc_runs.load(std::memory_order_relaxed),
                   gc_thread_->concurrent_cycles.load(std::memory_order_relaxed),
                   gc_thread_->assist_marks,
                   gc_thread_->assist_calls,
                   shared_->gc_last_stw_us.load(std::memory_order_relaxed),
                   shared_->gc_max_stw_us.load(std::memory_order_relaxed),
                   shared_->gc_stw_runs.load(std::memory_order_relaxed),
                   shared_->gc_mark_steals.load(std::memory_order_relaxed),
                   shared_->gc_mark_by_others.load(std::memory_order_relaxed),
                   shared_->gc_concurrent_starts.load(std::memory_order_relaxed),
                   shared_->gc_barrier_calls.load(std::memory_order_relaxed),
                   shared_->fiber_handoffs.load(std::memory_order_relaxed),
                   shared_->gc_vm_retired.load(std::memory_order_relaxed),
                   shared_->gc_vm_reaped.load(std::memory_order_relaxed),
                   shared_->distinct_threads.load(std::memory_order_relaxed),
                   shared_->gc_vm_reused.load(std::memory_order_relaxed),
                   shared_->gc_satb_items.load(std::memory_order_relaxed),
                   shared_->gc_satb_flushes.load(std::memory_order_relaxed),
                   shared_->gc_color_flips.load(std::memory_order_relaxed),
                   gc_thread_->phase.load(std::memory_order_relaxed)};
}

void Vm::gc_trace_vector(std::uint32_t hdr, std::uint32_t depth,
                         std::vector<std::uint32_t>& gray) {
    if (depth == 0 || depth > 8 || !shared_->memory.in_bounds(hdr, 12)) return;
    const auto ptr = static_cast<std::uint32_t>(shared_->memory.read(hdr, 4));
    const auto len = static_cast<std::uint32_t>(shared_->memory.read(hdr + 4, 4));
    if (len == 0 || ptr == 0) return;
    if (depth == 1) {
        if (!shared_->memory.in_bounds(ptr, len * 4u)) return;
        for (std::uint32_t i = 0; i < len; ++i) {
            const auto w = static_cast<std::uint32_t>(shared_->memory.read(ptr + i * 4u, 4));
            if (w != 0) gray.push_back(w);
        }
    } else {
        if (!shared_->memory.in_bounds(ptr, len * 12u)) return;
        for (std::uint32_t i = 0; i < len; ++i) {
            gc_trace_vector(ptr + i * 12u, depth - 1, gray);
        }
    }
}

void Vm::gc_mark_handle(std::uint32_t h) {
    auto& ts = *gc_thread_;
    auto* pp = shared_->part_of_handle(h);
    if (pp == nullptr) return;
    auto& part = *pp;
    std::vector<std::uint32_t> children{};
    std::lock_guard lk(part.mu);
    std::uint32_t slot = 0;
    if (!part.index.find(h, slot)) return;
    auto& o = part.objects[slot];
    const bool color = (shared_->gc_color.load(std::memory_order_acquire) & 1u) != 0;
    if (o.freed || o.pending_final || o.marked == color) return;
    o.marked = color;  // §4.2：标记 = 写成本轮颜色
    if (vm_id_ != shared_->gc_starter_id.load(std::memory_order_relaxed)) {
        shared_->gc_mark_by_others.fetch_add(1, std::memory_order_relaxed);
    }
    if (!shared_->memory.in_bounds(h, o.size)) return;
    // 有 gcmap → 只扫描登记过的句柄字段/容器；没有 → 旧模块保守回退。
    if (o.layout != 0 && o.layout <= module_->gc_layouts.size()) {
        for (const auto& f : module_->gc_layouts[o.layout - 1]) {
            if (f.kind == 0) {
                if (f.offset + 4u > o.size) continue;
                const auto w = static_cast<std::uint32_t>(shared_->memory.read(h + f.offset, 4));
                if (w != 0) children.push_back(w);
            } else {
                if (f.offset + 12u > o.size) continue;
                gc_trace_vector(h + f.offset, f.kind == 1 ? 1u : f.depth, children);
            }
        }
        {
            std::lock_guard glk(shared_->gc_mu);
            ts.gray.insert(ts.gray.end(), children.begin(), children.end());
        }
        return;
    }
    // 保守回退：扫描载荷里的每个 4 字节字。
    for (std::uint32_t k = 0; k + 4 <= o.size; k += 4) {
        const auto w = static_cast<std::uint32_t>(shared_->memory.read(h + k, 4));
        if (w != 0) children.push_back(w);
    }
    {
        std::lock_guard glk(shared_->gc_mu);
        ts.gray.insert(ts.gray.end(), children.begin(), children.end());
    }
}

void Vm::gc_assist(std::uint32_t size) {
    auto& ts = *gc_thread_;
    if (ts.phase.load(std::memory_order_acquire) != 1) return;
    ts.assist_calls += 1;
    // 每 64 字节分配分摊 1 个对象；上限防止一次超大分配把 mutator 卡太久。
    std::uint64_t quota = static_cast<std::uint64_t>(size) / 64 + 1;
    if (quota > 64) quota = 64;
    for (std::uint64_t k = 0; k < quota; ++k) {
        std::uint32_t h = 0;
        bool have = false;
        {
            std::lock_guard lk(shared_->gc_mu);
            if (ts.phase.load(std::memory_order_relaxed) != 1) break;
            if (ts.gray.empty()) {
                if (!ts.barrier.empty()) {
                    ts.gray.swap(ts.barrier);
                } else if (drain_satb_chunks() == 0) {
                    // 共享 chunk 栈空：保持 gray 空，下面走偷取/收尾判定。
                }
            }
            if (ts.gray.empty()) {
                // 阶段 B：本 Vm 的队列空了就去偷别人的（并行标记的关键）。
                const auto stolen = gc_steal_gray();
                if (stolen != 0) {
                    ts.assist_active += 1;
                    ts.assist_marks += 1;
                    h = stolen;
                    have = true;
                } else {
                    break;
                }
            } else {
                h = ts.gray.back();
                ts.gray.pop_back();
            }
            ts.assist_active += 1;
            ts.assist_marks += 1;
            have = true;
        }
        if (have) gc_mark_handle(h);
        {
            std::lock_guard lk(shared_->gc_mu);
            if (ts.assist_active > 0) ts.assist_active -= 1;
        }
    }
}

void Vm::gc_mark_worker() {
    auto& ts = *gc_thread_;
    for (;;) {
        std::uint32_t h = 0;
        bool have = false;
        bool finished = false;
        bool sweep_now = false;
        {
            std::lock_guard lk(shared_->gc_mu);
            if (!ts.gray.empty()) {
                h = ts.gray.back();
                ts.gray.pop_back();
                have = true;
            } else if (!ts.barrier.empty()) {
                ts.gray.swap(ts.barrier);
            } else if (drain_satb_chunks() != 0) {
                // 共享批次已并入 ts.gray，下一轮取。
            } else {
                // 阶段 B：自己的队列与屏障都空了，先去别的 Vm 偷（并行标记），
                // 全局都空了、且没有 assist 在跑，才进入**关闸收尾**。
                const auto stolen = gc_steal_gray();
                if (stolen != 0) {
                    h = stolen;
                    have = true;
                } else if (ts.assist_active == 0) {
                    sweep_now = true;
                }
            }
        }
        if (sweep_now) {
            // **关闸收尾**：先把 closing 置起来（release），再等所有在途屏障退出，
            // 然后做最后一次 drain。任何"读到过 phase==1"的屏障都在这之前完成发布，
            // 所以这一次 drain 之后不会再有本轮的新条目进栈。
            shared_->gc_marker_stage.store(1, std::memory_order_relaxed);  // 1=关闸等待
            shared_->satb_closing.store(true, std::memory_order_release);
            while (shared_->satb_inflight.load(std::memory_order_acquire) != 0) {
                std::this_thread::yield();
            }
            shared_->gc_marker_stage.store(2, std::memory_order_relaxed);  // 2=等 gc_mu 收尾
            {
                // **`gc_mu` 只保护"最后一次 drain"这一小段，绝不能被带进清扫循环。**
                // 踩过的死锁：旧写的 `lock_guard` 作用域包住了整个清扫，
                // 于是清扫变成 `gc_mu → p.mu`，而分配路径（`gc_alloc` / `alloc_new_slab`）
                // 是 `p.mu → gc_mu` —— 标准 ABBA，4 个 worker 分配 30 万次必挂。
                // 看门狗（`CUPEL_GC_WATCHDOG`）+ `gc_marker_stage=3000003` 一眼定位到这里。
                std::lock_guard lk(shared_->gc_mu);
                if (drain_satb_chunks() != 0 || !ts.barrier.empty()) {
                    // 关闸前还有发布/本地批次：**不开闸不标记**，把 closing 撤回，
                    // 把活干完再来一轮收尾判定。撤回是安全的：此刻已没有在途屏障，
                    // 新屏障会看到 closing==false 继续工作，与正常标记期一致。
                    shared_->satb_closing.store(false, std::memory_order_release);
                    continue;
                }
            }
            // 标记结束：逐分区清扫（**锁序 p.mu → gc_mu**，与分配路径一致；
            // 每个分区在循环内单独加锁、单独释放，互不嵌套）。
            ts.phase.store(2, std::memory_order_release);
            for (std::uint32_t pi = 0; pi < shared_->gc_partition_count; ++pi) {
                auto& p = shared_->gc_parts[pi];
                shared_->gc_marker_stage.store(3'000'000u + pi, std::memory_order_relaxed);  // 3=等分区锁
                std::lock_guard plk(p.mu);
                shared_->gc_marker_stage.store(4'000'000u + pi, std::memory_order_relaxed);  // 4=扫该分区
                const bool sweep_color =
                    (shared_->gc_color.load(std::memory_order_acquire) & 1u) != 0;
                for (std::size_t i = 0; i < p.objects.size(); ++i) {
                    auto& o = p.objects[i];
                    // §4.2：存活判据 = 标记位等于本轮颜色；清扫**不清位**（翻轮代替清零）。
                    if (o.freed || o.pending_final || o.marked == sweep_color) continue;
                    if (o.fin != 0) {
                        o.pending_final = true;
                        p.live_bytes = p.live_bytes > o.size ? p.live_bytes - o.size : 0;
                        {
                            std::lock_guard jlk(shared_->gc_mu);
                            shared_->gc_jobs.push_back(FinalizerJob{o.fin, o.offset});
                        }
                        shared_->gc_jobs_pending.fetch_add(1, std::memory_order_release);
                        // 推进纪元：各执行体下一个安全点会来处理队列（常态每指令只读纪元）。
                        shared_->gc_epoch.fetch_add(1, std::memory_order_release);
                    } else {
                        o.freed = true;
                        o.pending_final = false;
                        // 刻意保留 `o.marked`：翻轮语义下它已经不代表"黑色"。
                        p.live_bytes = p.live_bytes > o.size ? p.live_bytes - o.size : 0;
                        p.free_push(static_cast<std::uint32_t>(i));
                    }
                }
                p.alloc_since = 0;
            }
            shared_->gc_runs.fetch_add(1, std::memory_order_relaxed);
            // GOGC（§5.2）：下一轮的分配目标 = 本轮存活 × (100+GOGC)/100，下限 64 KiB。
            std::uint64_t live = 0;
            for (std::uint32_t pi = 0; pi < shared_->gc_partition_count; ++pi) {
                live += shared_->gc_parts[pi].live_bytes;
            }
            auto goal = live + live * ts.gogc_percent / 100;
            if (goal < 64u * 1024u) goal = 64u * 1024u;
            ts.goal_bytes = goal;
            ts.phase.store(0, std::memory_order_release);
            finished = true;
        }
        if (finished) break;
        if (!have) {
            std::this_thread::yield();  // 等 assist 把活推回来
            continue;
        }
        gc_mark_handle(h);
        // 让出一次：否则 worker 可能一直抢到锁，mutator 的 assist 永远拿不到灰对象。
        std::this_thread::yield();
    }

    if (ts.steps.load(std::memory_order_relaxed) != ts.mark_start_steps) {
        ts.concurrent_cycles.fetch_add(1, std::memory_order_relaxed);
    }
}

auto Vm::vector_clone_into(std::uint32_t dst, std::uint32_t src, std::uint32_t esize,
                           std::uint32_t nesting, std::uint32_t scalar_size, int depth) -> bool {
    if (depth > 8 || esize == 0) {
        ctx_.trap = Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                           "容器深拷贝：嵌套层数/元素大小非法"};
        return false;
    }
    const auto ptr = static_cast<std::uint32_t>(load_mem(src, 0, 4));
    const auto len = static_cast<std::uint32_t>(load_mem(src, 4, 4));
    if (len == 0) {
        shared_->memory.write(dst, 4, 0);
        shared_->memory.write(dst + 4, 4, 0);
        shared_->memory.write(dst + 8, 4, 0);
        return true;
    }
    const auto bytes = static_cast<std::uint64_t>(len) * esize;
    if (!check_range(ptr, static_cast<std::uint32_t>(bytes))) return false;
    const auto buf = host_alloc_storage(static_cast<std::uint32_t>(bytes));
    if (ctx_.trap) return false;
    auto mem = shared_->memory.bytes();
    std::memcpy(mem.data() + buf, mem.data() + ptr, static_cast<std::size_t>(bytes));
    if (nesting > 1) {
        for (std::uint32_t i = 0; i < len; ++i) {
            const auto inner = buf + i * 12u;
            if (!vector_clone_into(inner, ptr + i * 12u, 12, nesting - 1, scalar_size, depth + 1)) {
                return false;
            }
        }
    }
    shared_->memory.write(dst, 4, buf);
    shared_->memory.write(dst + 4, 4, len);
    shared_->memory.write(dst + 8, 4, len);
    return true;
}

void Vm::gc_release_block(std::uint32_t offset) {
    auto* pp = shared_->part_of_handle(offset);
    if (pp == nullptr) return;
    auto& p = *pp;
    std::lock_guard lk(p.mu);
    std::uint32_t slot = 0;
    if (!p.index.find(offset, slot)) return;
    auto& o = p.objects[slot];
    if (o.freed) return;
    // live 已在 sweep 时按分区扣减；这里只做块回收（不再碰全局计数）。
    o.freed = true;
    o.pending_final = false;
    o.marked = false;
    p.free_push(slot);
}

auto Vm::net_socket_of(std::uint64_t fd) -> std::intptr_t {
    if (fd == 0) return 0;
    shared_->lock_net();
    const auto s = fd <= shared_->net_sockets.size()
                       ? shared_->net_sockets[static_cast<std::size_t>(fd - 1)]
                       : 0;
    shared_->unlock_net();
    return s;
}

auto Vm::net_add_socket(std::intptr_t s) -> std::uint64_t {
    shared_->lock_net();
    shared_->net_sockets.push_back(s);
    const auto fd = shared_->net_sockets.size();
    shared_->unlock_net();
    return fd;
}

void Vm::net_remove_socket(std::uint64_t fd) {
    if (fd == 0) return;
    shared_->lock_net();
    if (fd <= shared_->net_sockets.size()) shared_->net_sockets[static_cast<std::size_t>(fd - 1)] = 0;
    shared_->unlock_net();
}

auto Vm::futex_notify(std::uint32_t addr, std::uint32_t count) -> std::uint32_t {
    auto& bucket = shared_->futex[(addr >> 2) & (SharedState::kFutexBuckets - 1)];
    const auto waiters = bucket.waiters.load(std::memory_order_acquire);
    if (waiters <= 0) return 0;
    const auto n = count == 0
                       ? waiters
                       : static_cast<int>(std::min<std::uint32_t>(
                             count, static_cast<std::uint32_t>(waiters)));
    for (int i = 0; i < n; ++i) bucket.sem.release();
    return static_cast<std::uint32_t>(n);
}

auto Vm::futex_wait(std::uint32_t addr, std::uint64_t expected, bool wide,
                    std::int64_t timeout_ns) -> std::uint32_t {
    const auto width = wide ? 8u : 4u;
    if ((addr % width) != 0) {
        ctx_.trap = Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                               std::format("memory.atomic.wait 地址 {:#x} 未按 {} 字节对齐",
                                           addr, width)};
        return 0;
    }
    if (!shared_->memory.in_bounds(addr, width)) {
        ctx_.trap = Diagnostic{ErrCode::rt_oob, SourcePos{}, Span{0, 0},
                               std::format("memory.atomic.wait 越界：addr={:#x} width={}",
                                           addr, width)};
        return 0;
    }
    const auto cur = load_mem(addr, 0, width);
    const auto mismatch = wide
                              ? cur != expected
                              : static_cast<std::uint32_t>(cur) !=
                                    static_cast<std::uint32_t>(expected);
    if (mismatch) return 1;
    auto& bucket = shared_->futex[(addr >> 2) & (SharedState::kFutexBuckets - 1)];
    bucket.waiters.fetch_add(1, std::memory_order_acq_rel);
    bool ok = true;
    if (timeout_ns < 0) {
        shared_->blocked_host_waits.fetch_add(1, std::memory_order_relaxed);
        bucket.sem.acquire();
    } else {
        const auto capped = std::min<std::int64_t>(timeout_ns, 1'000'000'000'000LL);
        ok = bucket.sem.try_acquire_for(std::chrono::nanoseconds(capped));
    }
    bucket.waiters.fetch_sub(1, std::memory_order_acq_rel);
    return ok ? 0u : 2u;
}

void Vm::gc_poll_stop() {
    if (!shared_->gc_stop_request.load(std::memory_order_acquire)) return;
    if (stw_owner_) return;
    // 记录"我为第几轮停"：STW 方只认本轮轮次。
    const auto my_seq = shared_->gc_stw_seq.load(std::memory_order_acquire);
    gc_thread_->parked_seq.store(my_seq, std::memory_order_release);
    shared_->gc_parked.fetch_add(1, std::memory_order_acq_rel);
    shared_->park_ready.release();  // 叫醒 STW 方的等待循环（只是提示，判定仍看 parked_seq）
    // 等待本轮结束。**不用**每 Vm 的二进制信号量：上一轮的收尾会遍历 shared_->vms
    // 逐个 release，把"为下一轮刚停好"的执行体也放走，于是它在被扫描时已经在跑
    // （ASan: gc_mark_roots_of unknown-crash）。改成按轮次条件自旋，谁也不会被误放。
    while (shared_->gc_stop_request.load(std::memory_order_acquire) &&
           shared_->gc_stw_seq.load(std::memory_order_acquire) == my_seq) {
        std::this_thread::yield();
    }
    shared_->gc_parked.fetch_sub(1, std::memory_order_acq_rel);
    gc_thread_->parked_seq.store(0, std::memory_order_release);
}

void Vm::gc_stw_collect() {
    if (stw_owner_) return;
    // 抢全局 STW 归属：抢不到说明别的执行体正在做，直接退避成本轮 deferred。
    bool expected_owner = false;
    if (!shared_->gc_stw_owner.compare_exchange_strong(expected_owner, true,
                                                       std::memory_order_acq_rel)) {
        shared_->gc_deferred.store(true, std::memory_order_release);
        shared_->gc_epoch.fetch_add(1, std::memory_order_release);
        return;
    }
    stw_owner_ = true;
    // 先推进轮次号，再发停车请求：这样被叫停的执行体读到的一定是本轮号。
    const auto my_seq = shared_->gc_stw_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
    shared_->gc_stop_request.store(true, std::memory_order_release);
    shared_->gc_epoch.fetch_add(1, std::memory_order_release);
    std::size_t expected = 0;
    // 快照必须**同时**定下来：停车计数按这批 Vm 算，根扫描也只能扫这批。
    // 否则 STW 期间新起的线程（新 Vm 注册）会在"停车到齐"之后被扫到——它正在跑，
    // 读它的 locals/stack 就是数据竞争（ASan 实测：gc_mark_roots_of 读越界/脏字）。
    vms_snapshot_.clear();
    {
        while (shared_->vm_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
        vms_snapshot_ = shared_->vms;
        snapshot_valid_ = true;
        expected = vms_snapshot_.size();
        shared_->vm_lock.clear(std::memory_order_release);
    }
    // 停车到齐用信号量唤醒（不再 1ms 轮询）：每个执行体 park 后 release 一次，
    // 这里按"还需几台"消耗 token；超时上限仍是 200ms（否则回退 deferred）。
    bool stopped = false;
    const auto stw_begin = std::chrono::steady_clock::now();
    std::size_t need = expected > 1 ? expected - 1 : 0;
    const auto parked_for_this_seq = [&] {
        std::size_t n = 1;  // 自己
        for (Vm* v : vms_snapshot_) {
            if (v == nullptr || v == this || v->gc_thread_ == nullptr) continue;
            if (v->gc_thread_->leaving.load(std::memory_order_acquire)) {
                ++n;  // 正在退出：不会再改 ctx，视为已满足停车
                continue;
            }
            // §6.9 entersyscall：已申报在系统调用里的线程不参与停车协议。它此刻不在
            // 解释器循环里（`ctx_` 冻结，根快照读它是安全的），且它承诺不碰堆——
            // 于是不必为它等停车（旧的 200ms 超时正是被这种睡眠线程拖出来的）。
            // 注意：只"不等它"，它的根仍然会被 `gc_start_async` 正常扫描（宁可多扫）。
            if (v->gc_thread_->blocking_active.load(std::memory_order_acquire)) {
                ++n;
                continue;
            }
            if (v->gc_thread_->parked_seq.load(std::memory_order_acquire) == my_seq) ++n;
        }
        return n;
    };
    while (true) {
        if (parked_for_this_seq() >= expected) {
            stopped = true;
            break;
        }
        if (std::chrono::steady_clock::now() - stw_begin >
            std::chrono::milliseconds(200)) {
            break;
        }
        if (need > 0 && shared_->park_ready.try_acquire_for(std::chrono::microseconds(500))) {
            --need;
        }
    }
    const auto stw_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                                             stw_begin)
            .count());
    shared_->gc_last_stw_us.store(stw_us, std::memory_order_relaxed);
    {
        auto prev = shared_->gc_max_stw_us.load(std::memory_order_relaxed);
        while (stw_us > prev &&
               !shared_->gc_max_stw_us.compare_exchange_weak(prev, stw_us,
                                                             std::memory_order_relaxed)) {
        }
    }
    shared_->gc_stw_runs.fetch_add(1, std::memory_order_relaxed);
    if (stopped) {
        gc_start_async();  // stw_owner_ 为真：绕开 deferred，正常标记
        // **先放开停车者再等标记结束**：停车只用于拍根快照，标记本身必须与 mutator
        // 并发（否则"并发标记"实际等于 stop-the-world —— 实测屏障一条记录都没有）。
        shared_->gc_stop_request.store(false, std::memory_order_release);
        gc_join();
    } else {
        shared_->gc_deferred.store(true, std::memory_order_release);
        shared_->gc_epoch.fetch_add(1, std::memory_order_release);
    }
    // 放开所有停车者：它们按"轮次 + stop_request"自旋，这里清标志即可（不再逐个 release）。
    shared_->gc_stop_request.store(false, std::memory_order_release);
    stw_owner_ = false;
    shared_->gc_stw_owner.store(false, std::memory_order_release);
}

void Vm::gc_safe_point() {
    // 延迟的 GC：最后一个 worker 结束后的安全点补做一轮（根集此时是静止的）。
    // 快路径只读一次 relaxed 标记：每指令一次跨核 atomic exchange 在 8+ worker 下
    // 会把这行 cache line 变成串行点（实测 8 worker 比 1 worker 还慢）。
    if (shared_->gc_deferred.load(std::memory_order_relaxed) &&
        shared_->workers_active.load(std::memory_order_acquire) == 0 &&
        shared_->gc_deferred.exchange(false, std::memory_order_acq_rel)) {
        gc_start_async();
    }
    // §14：这里没有标记、没有停车快照、没有活跃 worker —— 可以把退役的 worker Vm 真正销毁。
    if ((++reap_tick_ & 63u) == 0) {
        (void)drain_graveyard();
    }
    // 上一个 finalizer 已经返回：它保护的对象现在可以真正释放了。
    if (ctx_.finalizer_active && ctx_.frames.size() <= ctx_.finalizer_base) {
        gc_release_block(ctx_.finalizer_offset);
        ctx_.finalizer_active = false;
        ctx_.finalizer_offset = 0;
    }
    if (ctx_.finalizer_active) return;

    // 快路径：没有待跑 finalizer 时连锁都不碰（安全点是每指令路径）。
    // relaxed 足够：真正取任务时仍会拿锁并在锁内重查队列。
    if (shared_->gc_jobs_pending.load(std::memory_order_relaxed) == 0) return;

    FinalizerJob job{};
    {
        std::lock_guard lk(shared_->gc_mu);
        if (shared_->gc_jobs.empty()) return;  // 计数可能领先于可见队列：下一轮再取
        job = shared_->gc_jobs.front();
        shared_->gc_jobs.erase(shared_->gc_jobs.begin());
        shared_->gc_jobs_pending.fetch_sub(1, std::memory_order_acq_rel);
    }
    const auto imported = module_->imported_func_count();
    const auto total = imported + static_cast<std::uint32_t>(module_->funcs.size());
    if (job.fn < imported || job.fn >= total) {
        gc_release_block(job.handle);  // finalizer 索引无效：直接释放，不让内存泄漏
        return;
    }
    const auto& callee = module_->funcs[job.fn - imported];
    const auto local_base = static_cast<std::uint32_t>(ctx_.locals.size());
    const auto stack_base = static_cast<std::uint32_t>(ctx_.stack.size());
    ctx_.locals.resize(local_base + callee.total_locals(), 0);
    ctx_.local_tags.resize(local_base + callee.total_locals(), 0);
    if (!ctx_.locals.empty() && callee.total_locals() > 0) {
        ctx_.locals[local_base] = job.handle;
        ctx_.local_tags[local_base] = 1;
    }
    ctx_.finalizer_base = static_cast<std::uint32_t>(ctx_.frames.size());
    ctx_.frames.push_back(
        Frame{&callee, 0, local_base, static_cast<std::uint32_t>(ctx_.ctrls.size()), stack_base});
    push_func_label(ctx_.ctrls, callee, stack_base);
    ctx_.finalizer_active = true;
    ctx_.finalizer_offset = job.handle;
}

auto Vm::str_view(std::uint32_t hdr, std::string_view& out) -> bool {    const auto len = static_cast<std::uint32_t>(load_mem(hdr, 0, abi::kStringLenBytes));
    if (ctx_.trap) return false;
    const auto begin = static_cast<std::uint64_t>(hdr) + abi::kStringLenBytes;
    if (!check_range(begin, len)) return false;
    out = std::string_view{reinterpret_cast<const char*>(shared_->memory.bytes().data() + begin), len};
    return true;
}

auto Vm::raise_host_exception(std::string_view mod, std::string_view name,
                              const std::exception* ex) -> bool {
    // 模块里没有（或带了一个越界的）`std::error` tag ⇒ 没有可匹配的 catch 键，
    // 只能由调用方报 trap。lowering 会给所有含宿主函数导入的模块补这个 tag，
    // 所以这条路径只对手工构造 / 未经 lowering 的模块（例如测试里直接拼的 wasm）成立。
    const auto tag = module_->error_tag;
    if (tag == wasm::WasmModule::kNoErrorTag || tag >= module_->tags.size()) return false;

    // 分类/码（稳定契约，见 docs/deviations.md 的 §9.4 条目）：
    //   std::system_error                        → "io"      / error_code().value()
    //   std::invalid_argument / std::out_of_range → "bounds" / ScriptErrCode::bounds (1)
    //   其余 std::exception 派生                  → "runtime" / ScriptErrCode::runtime (2)
    //   非 std::exception 派生（catch(...)）      → "runtime" / ScriptErrCode::runtime，
    //                                              固定 message（拿不到 what()）
    auto code = static_cast<std::int64_t>(ScriptErrCode::runtime);
    auto category = error_category_of(ScriptErrCode::runtime);
    std::string message{};
    if (ex == nullptr) {
        message = std::format(
            "宿主函数 '{}::{}' 抛出了非 std::exception 派生类型的异常（无法读取 what()）", mod,
            name);
    } else {
        if (const auto* se = dynamic_cast<const std::system_error*>(ex); se != nullptr) {
            category = error_category_of(ScriptErrCode::io);
            code = static_cast<std::int64_t>(se->code().value());
        } else if (dynamic_cast<const std::invalid_argument*>(ex) != nullptr ||
                   dynamic_cast<const std::out_of_range*>(ex) != nullptr) {
            category = error_category_of(ScriptErrCode::bounds);
            code = static_cast<std::int64_t>(ScriptErrCode::bounds);
        }
        const auto* what = ex->what();
        message = clamp_host_message(what != nullptr ? std::string_view{what}
                                                     : std::string_view{});
    }

    // 16 字节 error 块，布局与 cupel.lower 的 `kErrorBytes` 完全一致：
    //   +0  i64 code / +8 i32 category 字符串句柄 / +12 i32 message 字符串句柄。
    // 走 `alloc_runtime` 同一口径：运行时内部对象 → 第三本账 runtime_bytes；
    // v0.1 不回收（与脚本 throw 的 error 块、expected 箱同策略）。
    constexpr std::uint32_t kErrorBytes = 16;
    constexpr std::uint32_t kCodeOff = 0;
    constexpr std::uint32_t kCategoryOff = 8;
    constexpr std::uint32_t kMessageOff = 12;
    note_runtime_alloc(kErrorBytes);
    const auto block = host_alloc(kErrorBytes);
    if (ctx_.trap) return true;  // 堆耗尽：保留分配器写入的诊断
    const auto cat = alloc_string(category);
    if (ctx_.trap) return true;
    const auto msg = alloc_string(message);
    if (ctx_.trap) return true;
    store_mem(block, kCodeOff, 8, static_cast<std::uint64_t>(code));
    store_mem(block, kCategoryOff, 4, cat);
    store_mem(block, kMessageOff, 4, msg);
    if (ctx_.trap) return true;

    if (do_throw(tag, block)) {
        host_raised_ = true;
        return true;
    }
    // 无人捕获：do_throw 已写"未捕获的异常（tag #N）"，这里补上宿主来源与三个字段，
    // 否则脚本以未捕获异常收场时看不到宿主那句 what()。
    ctx_.trap = Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                           std::format("宿主函数 '{}::{}' 抛出的 C++ 异常未被脚本捕获"
                                       "（category=[{}] code={}）：{}",
                                       mod, name, category, code, message)};
    return true;
}

auto Vm::invoke_host(std::uint32_t import_index) -> Status {
    // §6.9 entersyscall / leavesyscall（Go 的 runtime.entersyscall/leavesyscall 语义）。
    // `t.blocking()` 申报的是"**紧随其后的那一次**宿主调用是系统调用"：
    //   - 进入：若上一指令 `t.blocking()` 已申报（`blocking_armed_`），消费申报并把
    //     `blocking_active` 置真 —— 本次调用期间 STW 的停车到齐判定可以跳过本线程。
    //     安全性依据：此刻解释器不在跑（`ctx_` 冻结，根扫描不会读到并发修改），
    //     而申报方承诺这次调用不碰线性内存/GC 对象（进入 blocking 的语义边界）。
    //   - 退出：先清 `blocking_active`，再补一次 `gc_poll_stop()` —— exitsyscall 握手：
    //     回到解释器之前重新参与停车协议，**绝不在根快照进行中继续改 `ctx_`**
    //     （否则就是停车协议最怕的"被扫的 Vm 正在跑"，ASan 下表现为 container-overflow）。
    // 申报位只在本次调用里有效（消费即清），因此 `.blocking()` 之后的下一次宿主调用
    // 就是被豁免的那一次；再下一次回到正常停车协议。
    struct SyscallScope {
        Vm* vm{nullptr};
        bool entered{false};
        /// 显式退出系统调用窗口（正常返回/异常路径都走它；幂等）。
        /// 宿主抛异常时**必须**在构造 `std::error` 之前调用：那一步会 `host_alloc`
        /// 甚至 `memory.grow`，而 blocking 豁免让 STW 不等本线程——边标记边扩容
        /// 会踩坏标记线程持有的内存视图。
        void leave() {
            if (vm == nullptr || !entered) return;
            entered = false;
            vm->gc_thread_->blocking_active.store(false, std::memory_order_release);
            vm->gc_poll_stop();
        }
        ~SyscallScope() { leave(); }
    };
    const bool syscall_entered = blocking_armed_;
    if (syscall_entered) {
        blocking_armed_ = false;
        gc_thread_->blocking_active.store(true, std::memory_order_release);
    }
    SyscallScope syscall_scope{this, syscall_entered};
    const auto& imp = module_->imports[import_index];
    if (imp.module != abi::kRuntimeModule) {
        // 宿主模块（§9）：`cpp.<mod>`。先看注册表里有没有这个符号——没有就是
        // 链接错误（E_LINK_0500），不是运行错误：宿主该做的是补注册，不是改脚本。
        constexpr std::string_view kHostPrefix = "cpp.";
        const bool host_module = imp.module.starts_with(kHostPrefix);
        if (!host_module && !module_invoker_) {
            // 脚本模块导入（§8）：模块名不是 `cpp.*`，要有运行时链接器把它绑到依赖模块实例。
            // 没有链接器就单独跑入口模块 —— 这不是"未知模块"，而是"产物没被链接"。
            // 码沿用 E_RT_0404（导入没有实现），与"未知导入模块"是同一类运行时缺失；
            // 链接期（编译期）的模块/符号缺失另有 E_LINK_0500。
            return failure(ErrCode::rt_missing_import, SourcePos{},
                           std::format("脚本模块 '{}' 的导入 '{}' 尚未链接——多模块产物需要先"
                                       "装载依赖模块并绑定链接器（cupel::host::run_program 负责），"
                                       "单独运行入口模块不构成一个可执行程序",
                                       imp.module, imp.name));
        }
        const auto mod = host_module ? std::string_view{imp.module}.substr(kHostPrefix.size())
                                     : std::string_view{imp.module};
        // §9.8 快路径：`bind_host` 时已经把链接名解析成了 thunk 指针。
        // 非空就说明"这个导入确实有宿主实现"，于是整个慢路径（线性扫描 + 3 次字符串比较 +
        // `std::function` 分发）都可以跳过，直接间接调用 thunk。
        const abi::HostThunk* fast_thunk = import_index < import_thunks_.size()
                                               ? import_thunks_[import_index]
                                               : nullptr;
        const auto* sym = import_index < import_syms_.size() ? import_syms_[import_index] : nullptr;
        if (host_module && fast_thunk == nullptr &&
            (sym == nullptr || host_invoker_ == nullptr)) {
            const auto& qualified = import_index < import_qualified_.size()
                                        ? import_qualified_[import_index]
                                        : imp.name;
            return failure(ErrCode::link_missing_host, SourcePos{},
                           std::format("脚本 import 了宿主符号 '{}::{}'，但注册表里没有——"
                                       "宿主侧需要注册同名项（m.function / m.constant）",
                                       mod, qualified));
        }
        // 实参按 wasm 签名逆序弹出（栈顶是最后一个实参），再交给宿主分发器。
        // 小实参数走栈上数组，避免每次调用都分配一个 vector。
        const auto& ft = imp.type;
        const auto nargs = ft.params.size();
        abi::HostResult out{};
        try {
            // §9.4：`try` 覆盖**整段宿主调用** —— 实参编码（大实参数组）、thunk 本体
            // （含 from_arg/to_result 编组）、结果解码（个数校验 + 压栈）都在里面。
            // 宿主抛出的 C++ 异常一律在下面转成脚本 `std::error`，绝不穿过解释器边界。
            // 注意：下面的 `return failure(...)` 是**解释器自己的**诊断（ABI 错位 /
            // 结果个数不符），不是宿主异常，`catch` 不会改写它们。
            std::array<std::uint64_t, 8> small_args{};
            std::vector<std::uint64_t> big_args{};
            std::uint64_t* aptr = small_args.data();
            if (nargs > small_args.size()) {
                big_args.resize(nargs);
                aptr = big_args.data();
            }
            for (std::size_t i = nargs; i-- > 0;) aptr[i] = pop();
            // HostContext 只在 bind_host 时构造一次（6 个 std::function 逐调用构造
            // 是 §9.8 预算里剩余的主要固定成本），这里只切换 TLS 指针。
            // TLS 用 RAII 恢复：thunk 抛异常时 guard 在展开中析构，指针不会残留。
            struct TlsGuard {
                abi::HostContext* prev{};
                ~TlsGuard() { abi::tls_host_ctx = prev; }
            } tls_guard{abi::tls_host_ctx};
            abi::tls_host_ctx = &host_ctx_;
            if (fast_thunk != nullptr) {
                out = (*fast_thunk)(std::span<const std::uint64_t>{aptr, nargs});
            } else if (host_module) {
                out = host_invoker_(mod, imp.name, std::span<const std::uint64_t>{aptr, nargs});
            } else {
                out = module_invoker_(mod, imp.name, std::span<const std::uint64_t>{aptr, nargs});
            }
            // §9.4 多返回值：结果个数必须与导入签名一致。不一致说明宿主 thunk 与
            // schema 不是同一份形状（ABI 错位）——明确 trap，不补零、不截断。
            if (ft.results.size() > abi::kMaxHostResults) {
                return failure(ErrCode::rt_trap, SourcePos{},
                               std::format("宿主函数 '{}::{}' 的导入签名要求 {} 个结果，"
                                           "超过 HostResult 的上限 {}",
                                           mod, imp.name, ft.results.size(),
                                           abi::kMaxHostResults));
            }
            if (static_cast<std::size_t>(out.count) != ft.results.size()) {
                return failure(ErrCode::rt_trap, SourcePos{},
                               std::format("宿主函数 '{}::{}' 交了 {} 个结果，导入签名要求 "
                                           "{} 个（宿主注册项与脚本侧载体不一致）",
                                           mod, imp.name, out.count, ft.results.size()));
            }
            for (std::size_t i = 0; i < ft.results.size(); ++i) push(out.values[i]);
            return std::nullopt;
        } catch (const std::exception& ex) {
            // §6.9：宿主调用已经结束，先退出 blocking 窗口，再由解释器构造 error 对象。
            syscall_scope.leave();
            try {
                if (raise_host_exception(mod, imp.name, &ex)) return std::nullopt;
            } catch (...) {
                // 构造 std::error 时的二次失败（极端 OOM）也不能穿出解释器。
            }
            return failure(ErrCode::rt_trap, SourcePos{},
                           std::format("宿主函数 '{}::{}' 抛出异常：{}（模块没有 std::error "
                                       "的 tag，无法交给脚本 catch）",
                                       mod, imp.name, ex.what()));
        } catch (...) {
            syscall_scope.leave();
            try {
                if (raise_host_exception(mod, imp.name, nullptr)) return std::nullopt;
            } catch (...) {
            }
            return failure(ErrCode::rt_trap, SourcePos{},
                           std::format("宿主函数 '{}::{}' 抛出非 std::exception 派生类型的"
                                       "异常（模块没有 std::error 的 tag，无法交给脚本 catch）",
                                       mod, imp.name));
        }
    }
    for (const auto rt : {abi::Rt::once_begin, abi::Rt::once_end, abi::Rt::once_abort,
                          abi::Rt::alloc_graph, abi::Rt::static_register,
                          abi::Rt::print_str, abi::Rt::print_i32, abi::Rt::print_i64,
                          abi::Rt::print_f64, abi::Rt::print_bool, abi::Rt::print_nl,
                          abi::Rt::out_begin, abi::Rt::out_end, abi::Rt::gc_barrier, abi::Rt::thread_detach, abi::Rt::thread_joinable, abi::Rt::thread_id, abi::Rt::thread_current_id, abi::Rt::thread_list, abi::Rt::thread_name, abi::Rt::thread_set_name,
                          abi::Rt::thread_park, abi::Rt::thread_unpark,
                          abi::Rt::thread_cancel, abi::Rt::thread_blocking,
                          abi::Rt::trap, abi::Rt::file_open, abi::Rt::file_write,
                          abi::Rt::file_close, abi::Rt::file_is_open, abi::Rt::str_size,
                          abi::Rt::mutex_new, abi::Rt::mutex_lock, abi::Rt::mutex_unlock,
                          abi::Rt::alloc, abi::Rt::alloc_runtime, abi::Rt::closure_env_new, abi::Rt::str_concat, abi::Rt::str_eq,
                          abi::Rt::str_to_i64, abi::Rt::mem_copy, abi::Rt::print_f64_fixed,
                          abi::Rt::str_from_i64, abi::Rt::str_to_f64,
                          abi::Rt::map_new, abi::Rt::map_size, abi::Rt::map_add,
                          abi::Rt::map_get, abi::Rt::map_key_at, abi::Rt::map_val_at,
                          abi::Rt::str_split_ws, abi::Rt::file_read_all, abi::Rt::str_cmp,
                          abi::Rt::gc_alloc, abi::Rt::gc_collect, abi::Rt::gc_live_bytes,
                          abi::Rt::gc_total_bytes, abi::Rt::gc_count,
                          abi::Rt::gc_phase,
                          abi::Rt::gc_concurrent_cycles, abi::Rt::vector_clone, abi::Rt::gc_tag_handle, abi::Rt::fiber_new, abi::Rt::select_wait, abi::Rt::fiber_join, abi::Rt::atomic_rmw, abi::Rt::str_find, abi::Rt::str_substr, abi::Rt::str_starts_with, abi::Rt::str_ends_with, abi::Rt::str_contains, abi::Rt::str_replace, abi::Rt::str_trim, abi::Rt::str_trim_left, abi::Rt::str_trim_right, abi::Rt::str_count, abi::Rt::str_replace_first, abi::Rt::str_replace_last, abi::Rt::str_find_last_of, abi::Rt::str_find_first_of, abi::Rt::str_find_first_not_of, abi::Rt::str_find_last_not_of, abi::Rt::str_compare, abi::Rt::str_upper, abi::Rt::str_lower, abi::Rt::str_insert, abi::Rt::str_erase, abi::Rt::str_split_sep, abi::Rt::str_split_limit, abi::Rt::str_find_from, abi::Rt::str_rfind, abi::Rt::str_repeat, abi::Rt::atomic_wait, abi::Rt::atomic_notify, abi::Rt::atomic_exchange, abi::Rt::atomic_cas, abi::Rt::atomic_and, abi::Rt::atomic_or, abi::Rt::atomic_xor, abi::Rt::str_pad, abi::Rt::str_pad_fill, abi::Rt::str_from_i64_sign, abi::Rt::str_from_i64_hex_prefix, abi::Rt::str_from_i64_bin_prefix, abi::Rt::str_from_i64_oct_prefix, abi::Rt::str_from_i64_char, abi::Rt::fs_exists, abi::Rt::fs_is_directory, abi::Rt::fs_current_path, abi::Rt::fs_file_size, abi::Rt::fs_create_directory, abi::Rt::fs_remove, abi::Rt::fs_read_text, abi::Rt::fs_write_text, abi::Rt::fs_rename, abi::Rt::fs_copy_file, abi::Rt::env_get, abi::Rt::env_set, abi::Rt::process_id, abi::Rt::process_sleep_ms, abi::Rt::time_now_ms, abi::Rt::time_unix_ms, abi::Rt::fs_read_dir, abi::Rt::fs_join, abi::Rt::fs_parent, abi::Rt::fs_filename, abi::Rt::fs_extension, abi::Rt::fs_stem, abi::Rt::fs_absolute, abi::Rt::fs_is_file, abi::Rt::fs_relative, abi::Rt::fs_canonical, abi::Rt::fs_temp_directory, abi::Rt::fs_remove_all, abi::Rt::fs_copy_directory, abi::Rt::fs_create_directories, abi::Rt::fs_hard_link, abi::Rt::fs_resize_file, abi::Rt::fs_last_write_ms, abi::Rt::fs_is_symlink, abi::Rt::fs_read_symlink, abi::Rt::fs_is_empty, abi::Rt::fs_set_current_path, abi::Rt::net_hostname, abi::Rt::fs_read_lines, abi::Rt::fs_append_text, abi::Rt::fs_write_lines, abi::Rt::env_names, abi::Rt::env_remove, abi::Rt::env_has, abi::Rt::str_from_f64_sci, abi::Rt::str_from_f64_general, abi::Rt::str_from_f64_fixed, abi::Rt::str_from_i64_bin, abi::Rt::str_from_i64_oct, abi::Rt::str_from_i64_hex, abi::Rt::str_from_f64_prec, abi::Rt::str_from_f64, abi::Rt::set_new, abi::Rt::set_insert, abi::Rt::set_contains, abi::Rt::set_size, abi::Rt::set_value_at, abi::Rt::set_erase, abi::Rt::set_clear, abi::Rt::set_values, abi::Rt::map_contains, abi::Rt::map_erase, abi::Rt::map_set, abi::Rt::map_clear, abi::Rt::map_clone, abi::Rt::map_get_or, abi::Rt::map_keys, abi::Rt::map_values, abi::Rt::set_clone, abi::Rt::vector_index_of, abi::Rt::vector_contains, abi::Rt::vector_contains_str, abi::Rt::vector_index_of_str, abi::Rt::vector_reserve, abi::Rt::vector_insert, abi::Rt::vector_erase, abi::Rt::vector_reverse, abi::Rt::vector_swap, abi::Rt::vector_assign, abi::Rt::vector_fill, abi::Rt::vector_grow, abi::Rt::vector_find, abi::Rt::vector_count, abi::Rt::vector_sum_i64, abi::Rt::vector_sum_f64, abi::Rt::vector_min_max, abi::Rt::vector_unique, abi::Rt::vector_take, abi::Rt::vector_skip, abi::Rt::argv_vector, abi::Rt::optional_new, abi::Rt::thread_begin,
                          abi::Rt::thread_end, abi::Rt::cv_wait, abi::Rt::cv_notify,
                          abi::Rt::chan_new, abi::Rt::chan_send, abi::Rt::chan_recv,
                          abi::Rt::chan_close, abi::Rt::chan_len, abi::Rt::chan_cap,
                          abi::Rt::chan_ready, abi::Rt::chan_writable, abi::Rt::chan_done,
                          abi::Rt::timer_after,
                          abi::Rt::net_resolve, abi::Rt::net_tcp_connect,
                          abi::Rt::net_tcp_listen, abi::Rt::net_tcp_accept,
                          abi::Rt::net_tcp_send, abi::Rt::net_tcp_recv,
                          abi::Rt::net_tcp_close, abi::Rt::net_tcp_port,
                          abi::Rt::net_poll}) {
        if (imp.name != abi::rt_name(rt)) continue;
        switch (rt) {
            case abi::Rt::print_str: {
                const auto hdr = as_u32(pop());
                return host_print_str(hdr);
            }
            case abi::Rt::print_i32: {
                append_output(std::to_string(as_i32(pop())));
                return std::nullopt;
            }
            case abi::Rt::print_i64: {
                append_output(std::to_string(as_i64(pop())));
                return std::nullopt;
            }
            case abi::Rt::print_f64: {
                append_output(std::format("{}", f64_of_bits(pop())));
                return std::nullopt;
            }
            case abi::Rt::print_f64_fixed: {
                // 插值里的 `(x:.2f)$`：定点位数由脚本侧给（§2.1）
                const auto digits = static_cast<int>(as_u32(pop()));
                const auto v = f64_of_bits(pop());
                append_output(std::format("{:.{}f}", v, digits));
                return std::nullopt;
            }
            case abi::Rt::gc_alloc: {
                const auto layout = as_u32(pop());
                const auto fin = as_u32(pop());
                const auto size = as_u32(pop());
                push(gc_alloc(size, fin, layout), true);
                return std::nullopt;
            }
            case abi::Rt::gc_collect: {
                gc_collect();
                return std::nullopt;
            }
            case abi::Rt::gc_phase: {
                push(static_cast<std::uint64_t>(gc_thread_->phase.load(std::memory_order_relaxed)));
                return std::nullopt;
            }
            case abi::Rt::gc_concurrent_cycles: {
                push(static_cast<std::uint64_t>(
                    gc_thread_->concurrent_cycles.load(std::memory_order_relaxed)));
                return std::nullopt;
            }
            case abi::Rt::gc_live_bytes: {
                std::uint64_t sum = 0;
                for (std::uint32_t i = 0; i < shared_->gc_partition_count; ++i) {
                    auto& p = shared_->gc_parts[i];
                    std::lock_guard plk(p.mu);
                    sum += p.live_bytes;
                }
                push(sum);
                return std::nullopt;
            }
            case abi::Rt::gc_total_bytes: {
                std::uint64_t sum = 0;
                for (std::uint32_t i = 0; i < shared_->gc_partition_count; ++i) {
                    auto& p = shared_->gc_parts[i];
                    std::lock_guard plk(p.mu);
                    sum += p.total_bytes;
                }
                push(sum);
                return std::nullopt;
            }
            case abi::Rt::gc_count: {
                push(shared_->gc_runs.load(std::memory_order_relaxed));
                return std::nullopt;
            }
            case abi::Rt::print_bool: {
                append_output((as_u32(pop()) != 0) ? "true" : "false");
                return std::nullopt;
            }
            case abi::Rt::print_nl: {
                append_output('\n');
                return std::nullopt;
            }
            case abi::Rt::gc_barrier: {
                // §5.1 SATB：覆盖前记录旧句柄。**只在标记期**真正记账（其它时候直接返回）。
                const auto n = as_u32(pop());
                const auto addr = as_u32(pop());
                gc_barrier_range(addr, n);
                return std::nullopt;
            }
            case abi::Rt::out_begin: {
                // 一次 print/println 的全部片段进入同一临界区：两个 worker 并发打印
                // 时不再交错到单词内部（2026-11-26 压测：150 次出现 5 次）。
                if (!t_out_held) {
                    while (shared_->out_lock.test_and_set(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                    t_out_held = true;
                }
                return std::nullopt;
            }
            case abi::Rt::out_end: {
                if (t_out_held) {
                    t_out_held = false;
                    shared_->out_lock.clear(std::memory_order_release);
                }
                return std::nullopt;
            }
            case abi::Rt::trap: {
                const auto code = as_i32(pop());
                auto msg = std::format("脚本调用 trap({})", code);
                // 逻辑回溯：函数索引栈（符号名需 name section，暂未接入）。
                if (!module_->funcs.empty()) {
                    const auto* base = module_->funcs.data();
                    for (std::size_t i = ctx_.frames.size(); i-- > 0;) {
                        const auto* fn = ctx_.frames[i].fn;
                        if (fn == nullptr) continue;
                        const auto idx = static_cast<std::size_t>(fn - base);
                        if (idx < module_->funcs.size()) {
                            const auto abs = idx + module_->imported_func_count();
                            if (abs < module_->func_names.size() &&
                                !module_->func_names[abs].empty()) {
                                msg += std::format("\n  at {}", module_->func_names[abs]);
                            } else {
                                msg += std::format("\n  at func#{}", idx);
                            }
                        }
                    }
                }
                return failure(ErrCode::rt_trap, SourcePos{}, std::move(msg));
            }
            case abi::Rt::file_open: {
                push(host_file_open(as_u32(pop())));
                return std::nullopt;
            }
            case abi::Rt::file_write: {
                const auto hdr = as_u32(pop());
                const auto h = as_u32(pop());
                host_file_write(h, hdr);
                return std::nullopt;
            }
            case abi::Rt::file_close: {
                host_file_close(as_u32(pop()));
                return std::nullopt;
            }
            case abi::Rt::file_is_open: {
                push(host_file_is_open(as_u32(pop())) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::str_size: {
                const auto hdr = as_u32(pop());
                push(static_cast<std::uint64_t>(
                    load_mem(hdr, 0, abi::kStringLenBytes)));
                return std::nullopt;
            }
            case abi::Rt::str_rfind: {
                const auto needle = as_u32(pop());
                const auto hay = as_u32(pop());
                std::string_view h{};
                std::string_view n{};
                if (!str_view(hay, h) || !str_view(needle, n)) return ctx_.trap;
                const auto pos = h.rfind(n);
                push(static_cast<std::uint64_t>(
                    pos == std::string_view::npos ? static_cast<std::uint64_t>(-1)
                                                  : static_cast<std::uint64_t>(pos)));
                return std::nullopt;
            }
            case abi::Rt::str_find_from: {
                const auto start = as_u32(pop());
                const auto needle = as_u32(pop());
                const auto hay = as_u32(pop());
                std::string_view h{};
                std::string_view n{};
                if (!str_view(hay, h) || !str_view(needle, n)) return ctx_.trap;
                const auto pos = h.find(n, start);
                push(static_cast<std::uint64_t>(
                    pos == std::string_view::npos ? static_cast<std::uint64_t>(-1)
                                                  : static_cast<std::uint64_t>(pos)));
                return std::nullopt;
            }
            case abi::Rt::str_find: {
                const auto needle = as_u32(pop());
                const auto hay = as_u32(pop());
                std::string_view h{};
                std::string_view n{};
                if (!str_view(hay, h) || !str_view(needle, n)) return ctx_.trap;
                const auto pos = h.find(n);
                push(pos == std::string_view::npos
                         ? static_cast<std::uint64_t>(-1)
                         : static_cast<std::uint64_t>(pos));
                return std::nullopt;
            }
            case abi::Rt::str_substr: {
                const auto len = as_u32(pop());
                const auto start = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view s{};
                if (!str_view(hdr, s)) return ctx_.trap;
                const auto b = std::min<std::size_t>(start, s.size());
                const auto e = std::min<std::size_t>(b + len, s.size());
                const std::string tmp{s.substr(b, e - b)};  // 先拷贝，alloc 可能 grow 内存
                push(alloc_string(tmp));
                return std::nullopt;
            }
            case abi::Rt::str_starts_with: {
                const auto sub = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view s{};
                std::string_view p{};
                if (!str_view(hdr, s) || !str_view(sub, p)) return ctx_.trap;
                push(s.starts_with(p) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::str_ends_with: {
                const auto sub = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view s{};
                std::string_view p{};
                if (!str_view(hdr, s) || !str_view(sub, p)) return ctx_.trap;
                push(s.ends_with(p) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::str_contains: {
                const auto sub = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view s{};
                std::string_view p{};
                if (!str_view(hdr, s) || !str_view(sub, p)) return ctx_.trap;
                push(s.find(p) != std::string_view::npos ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::str_compare: {
                const auto b = as_u32(pop());
                const auto a = as_u32(pop());
                std::string_view x{};
                std::string_view y{};
                if (!str_view(a, x) || !str_view(b, y)) return ctx_.trap;
                const auto c = x.compare(y);
                push(static_cast<std::uint64_t>(static_cast<std::int64_t>(c)));
                return std::nullopt;
            }
            case abi::Rt::str_find_first_not_of: {
                const auto chars = as_u32(pop());
                const auto hay = as_u32(pop());
                std::string_view h{};
                std::string_view c{};
                if (!str_view(hay, h) || !str_view(chars, c)) return ctx_.trap;
                const auto pos = h.find_first_not_of(c);
                push(static_cast<std::uint64_t>(
                    pos == std::string_view::npos ? static_cast<std::uint64_t>(-1)
                                                  : static_cast<std::uint64_t>(pos)));
                return std::nullopt;
            }
            case abi::Rt::str_find_last_not_of: {
                const auto chars = as_u32(pop());
                const auto hay = as_u32(pop());
                std::string_view h{};
                std::string_view c{};
                if (!str_view(hay, h) || !str_view(chars, c)) return ctx_.trap;
                const auto pos = h.find_last_not_of(c);
                push(static_cast<std::uint64_t>(
                    pos == std::string_view::npos ? static_cast<std::uint64_t>(-1)
                                                  : static_cast<std::uint64_t>(pos)));
                return std::nullopt;
            }
            case abi::Rt::str_find_first_of: {
                const auto chars = as_u32(pop());
                const auto hay = as_u32(pop());
                std::string_view h{};
                std::string_view c{};
                if (!str_view(hay, h) || !str_view(chars, c)) return ctx_.trap;
                const auto pos = h.find_first_of(c);
                push(static_cast<std::uint64_t>(
                    pos == std::string_view::npos ? static_cast<std::uint64_t>(-1)
                                                  : static_cast<std::uint64_t>(pos)));
                return std::nullopt;
            }
            case abi::Rt::str_find_last_of: {
                const auto chars = as_u32(pop());
                const auto hay = as_u32(pop());
                std::string_view h{};
                std::string_view c{};
                if (!str_view(hay, h) || !str_view(chars, c)) return ctx_.trap;
                const auto pos = h.find_last_of(c);
                push(static_cast<std::uint64_t>(
                    pos == std::string_view::npos ? static_cast<std::uint64_t>(-1)
                                                  : static_cast<std::uint64_t>(pos)));
                return std::nullopt;
            }
            case abi::Rt::str_replace_last: {
                const auto to = as_u32(pop());
                const auto from = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view s{};
                std::string_view f{};
                std::string_view t{};
                if (!str_view(hdr, s) || !str_view(from, f) || !str_view(to, t)) {
                    return ctx_.trap;
                }
                const auto pos = s.rfind(f);
                std::string out{s};
                if (pos != std::string_view::npos) out.replace(pos, f.size(), t);
                push(alloc_string(out));
                return std::nullopt;
            }
            case abi::Rt::str_replace_first: {
                const auto to = as_u32(pop());
                const auto from = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view s{};
                std::string_view f{};
                std::string_view t{};
                if (!str_view(hdr, s) || !str_view(from, f) || !str_view(to, t)) {
                    return ctx_.trap;
                }
                const auto pos = s.find(f);
                std::string out{s};
                if (pos != std::string_view::npos) out.replace(pos, f.size(), t);
                push(alloc_string(out));
                return std::nullopt;
            }
            case abi::Rt::str_replace: {
                const auto to = as_u32(pop());
                const auto from = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view s{};
                std::string_view f{};
                std::string_view t{};
                if (!str_view(hdr, s) || !str_view(from, f) || !str_view(to, t)) return ctx_.trap;
                std::string out{};
                if (f.empty()) {
                    out = s;
                } else {
                    std::size_t pos = 0;
                    while (true) {
                        const auto hit = s.find(f, pos);
                        if (hit == std::string_view::npos) {
                            out.append(s.substr(pos));
                            break;
                        }
                        out.append(s.substr(pos, hit - pos));
                        out.append(t);
                        pos = hit + f.size();
                    }
                }
                push(alloc_string(out));
                return std::nullopt;
            }
            case abi::Rt::str_count: {
                const auto needle = as_u32(pop());
                const auto hay = as_u32(pop());
                std::string_view h{};
                std::string_view n{};
                if (!str_view(hay, h) || !str_view(needle, n)) return ctx_.trap;
                std::uint64_t count = 0;
                if (!n.empty()) {
                    std::size_t pos = 0;
                    while ((pos = h.find(n, pos)) != std::string_view::npos) {
                        ++count;
                        pos += n.size();
                    }
                }
                push(count);
                return std::nullopt;
            }
            case abi::Rt::str_trim_left: {
                const auto hdr = as_u32(pop());
                std::string_view s{};
                if (!str_view(hdr, s)) return ctx_.trap;
                std::size_t b = 0;
                while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])) != 0) ++b;
                const std::string tmp{s.substr(b)};
                push(alloc_string(tmp));
                return std::nullopt;
            }
            case abi::Rt::str_trim_right: {
                const auto hdr = as_u32(pop());
                std::string_view s{};
                if (!str_view(hdr, s)) return ctx_.trap;
                std::size_t e = s.size();
                while (e > 0 && std::isspace(static_cast<unsigned char>(s[e - 1])) != 0) --e;
                const std::string tmp{s.substr(0, e)};
                push(alloc_string(tmp));
                return std::nullopt;
            }
            case abi::Rt::str_trim: {
                const auto hdr = as_u32(pop());
                std::string_view s{};
                if (!str_view(hdr, s)) return ctx_.trap;
                std::size_t b = 0;
                std::size_t e = s.size();
                while (b < e && std::isspace(static_cast<unsigned char>(s[b])) != 0) ++b;
                while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])) != 0) --e;
                const std::string tmp{s.substr(b, e - b)};
                push(alloc_string(tmp));
                return std::nullopt;
            }
            case abi::Rt::str_insert: {
                const auto text = as_u32(pop());
                const auto pos = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view s{};
                std::string_view t{};
                if (!str_view(hdr, s) || !str_view(text, t)) return ctx_.trap;
                const auto p = std::min<std::size_t>(pos, s.size());
                std::string out{};
                out.append(s.substr(0, p));
                out.append(t);
                out.append(s.substr(p));
                push(alloc_string(out));
                return std::nullopt;
            }
            case abi::Rt::str_erase: {
                const auto len = as_u32(pop());
                const auto pos = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view s{};
                if (!str_view(hdr, s)) return ctx_.trap;
                const auto p = std::min<std::size_t>(pos, s.size());
                const auto e = std::min<std::size_t>(p + len, s.size());
                std::string out{};
                out.append(s.substr(0, p));
                out.append(s.substr(e));
                push(alloc_string(out));
                return std::nullopt;
            }
            case abi::Rt::str_upper: {
                const auto hdr = as_u32(pop());
                std::string_view s{};
                if (!str_view(hdr, s)) return ctx_.trap;
                std::string out{s};
                for (auto& c : out) {
                    const auto uc = static_cast<unsigned char>(c);
                    if (uc >= 'a' && uc <= 'z') c = static_cast<char>(uc - 32);
                }
                push(alloc_string(out));
                return std::nullopt;
            }
            case abi::Rt::str_lower: {
                const auto hdr = as_u32(pop());
                std::string_view s{};
                if (!str_view(hdr, s)) return ctx_.trap;
                std::string out{s};
                for (auto& c : out) {
                    const auto uc = static_cast<unsigned char>(c);
                    if (uc >= 'A' && uc <= 'Z') c = static_cast<char>(uc + 32);
                }
                push(alloc_string(out));
                return std::nullopt;
            }
            case abi::Rt::alloc: {
                // §22.1 第二本账：容器/字符串的原始存储（无对象头，与用户是否用图类型无关）。
                // 走带账目的助手，与解释器内部 str_*/vector_* 的分配同一口径。
                const auto n = as_u32(pop());
                push(host_alloc_storage(n));
                return std::nullopt;
            }
            case abi::Rt::alloc_runtime: {
                // §22.1 第三本账：**运行时内部对象**（当前唯一使用方 = expected 箱子）。
                // 与闭包环境/optional 箱子同策略：v0.1 不回收，所以 `note_runtime_alloc`
                // 同时加累计与当前占用（`runtime_live_bytes`），不动它的既有语义。
                const auto n = as_u32(pop());
                note_runtime_alloc(n);
                push(host_alloc(n));
                return std::nullopt;
            }
            case abi::Rt::closure_env_new: {
                // §2.9 闭包：环境记录 `[code_slot][pad][captures...]`。
                // §22.1 第三本账：闭包环境是**运行时内部对象**（不是用户类型、也不是容器
                // 存储），计入 runtime_bytes；与 expected 的箱子同策略，v0.1 不回收。
                const auto n = as_u32(pop());
                if (n == 0) {
                    push(0);
                    return std::nullopt;
                }
                // §22.1 第三本账（累计 + 当前）：闭包环境 v0.1 不回收，两本都记。
                note_runtime_alloc(n);
                push(host_alloc(n));
                return std::nullopt;
            }
            case abi::Rt::mem_copy: {
                // 语义等同 memmove：sret 拷回目的对象、容器扩容搬旧元素都走这里。
                const auto n = as_u32(pop());
                const auto src = as_u32(pop());
                const auto dst = as_u32(pop());
                if (!shared_->memory.in_bounds(dst, n) || !shared_->memory.in_bounds(src, n)) {
                    return failure(ErrCode::rt_oob, SourcePos{},
                                   std::format("mem_copy 越界：dst={} src={} n={}", dst, src, n));
                }
                if (n == 0) return std::nullopt;
                // 块搬运同样要过 SATB：旧内容（被覆盖）与新内容（拷进来的句柄）都登记。
                const bool marking =
                    gc_thread_->phase.load(std::memory_order_acquire) == 1;
                if (marking) gc_barrier_range(dst, n);
                auto buf = shared_->memory.bytes();
                std::memmove(buf.data() + dst, buf.data() + src, n);
                if (marking) gc_barrier_range(dst, n);
                return std::nullopt;
            }
            case abi::Rt::vector_clone: {
                const auto scalar = as_u32(pop());
                const auto nesting = as_u32(pop());
                const auto esize = as_u32(pop());
                const auto src = as_u32(pop());
                const auto dst = as_u32(pop());
                if (!vector_clone_into(dst, src, esize, nesting, scalar, 0)) {
                    return failure(ErrCode::rt_oob, SourcePos{},
                                   std::format("vector_clone 失败：dst={} src={}", dst, src));
                }
                return std::nullopt;
            }
            case abi::Rt::gc_tag_handle: {
                const auto v = pop();
                push(v, true);
                return std::nullopt;
            }
            case abi::Rt::fiber_new: {
                const auto is_thread = as_u32(pop());
                const auto nargs = as_u32(pop());
                const auto func = as_u32(pop());
                const auto buf = as_u32(pop());
                push(fiber_create(buf, func, nargs, is_thread != 0));
                return std::nullopt;
            }
            case abi::Rt::thread_detach: {
                const auto token = as_u32(pop());
                if ((token & kThreadTokenBit) != 0) {
                    const auto idx = (token & ~kThreadTokenBit) - 1u;
                    if (idx < shared_->thread_tasks.size()) {
                        auto& tt = *shared_->thread_tasks[idx];
                        if (tt.th.joinable() && !tt.joined.exchange(true)) {
                            tt.th.detach();
                            shared_->detached_running.fetch_add(1, std::memory_order_acq_rel);
                        }
                        shared_->live_threads.fetch_sub(1, std::memory_order_acq_rel);
                    }
                }
                return std::nullopt;
            }
            case abi::Rt::thread_name: {
                const auto token = as_u32(pop());
                std::string nm{};
                if ((token & kThreadTokenBit) != 0) {
                    const auto idx = (token & ~kThreadTokenBit) - 1u;
                    if (idx < shared_->thread_tasks.size()) {
                        if (auto& nm_ptr = shared_->thread_tasks[idx]->name; nm_ptr) nm = *nm_ptr;
                    }
                }
                const auto h = alloc_string(nm);
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::thread_set_name: {
                const auto h = as_u32(pop());
                const auto token = as_u32(pop());
                if ((token & kThreadTokenBit) != 0) {
                    const auto idx = (token & ~kThreadTokenBit) - 1u;
                    if (idx < shared_->thread_tasks.size()) {
                        auto& slot = shared_->thread_tasks[idx]->name;
                        if (!slot) slot = std::make_shared<std::string>();
                        std::string_view sv{};
                        if (str_view(h, sv)) *slot = std::string{sv};
                    }
                }
                return std::nullopt;
            }
            case abi::Rt::thread_park: {
                // §6.1：阻塞**当前宿主线程**，直到有人对该 token 调 `unpark()`。
                // 许可可以先给（unpark 早于 park）：快路径直接消费并返回。
                const auto token = as_u32(pop());
                if ((token & kThreadTokenBit) == 0) return std::nullopt;
                const auto idx = (token & ~kThreadTokenBit) - 1u;
                if (idx >= shared_->thread_tasks.size()) return std::nullopt;
                auto& tt = *shared_->thread_tasks[idx];
                if (tt.park_permits.exchange(0, std::memory_order_acq_rel) > 0) {
                    // 吃掉与许可对应的唤醒 token；即使被并发的另一个 park 先吃掉也不影响
                    // 语义（那一方同样拿到了这个许可）。
                    (void)tt.park_sem->try_acquire();
                    return std::nullopt;
                }
                shared_->blocked_host_waits.fetch_add(1, std::memory_order_relaxed);
                // 阻塞期间必须**能响应停车请求**：与 `fiber_join` 同一协议——把长等待拆成
                // 2ms 轮询，循环里调用 `gc_poll_stop()` 参与 STW（否则 GC 根扫描会与
                // 这个线程的 ctx 并发，见 fiber_join 处的说明）。
                while (!tt.park_sem->try_acquire_for(std::chrono::milliseconds(2))) {
                    // §6.9：取消也要能打断 park（否则被取消的线程要等一次 unpark 才结束）。
                    if (flags_ != nullptr && flags_->cancel.load(std::memory_order_acquire)) {
                        ctx_.trap = Diagnostic{ErrCode::rt_thread_cancelled, SourcePos{},
                                               Span{0, 0},
                                               "线程已被协作式取消（park 等待中）"};
                        return std::nullopt;
                    }
                    gc_poll_stop();
                }
                // 唤醒已消费 → 许可归零，下一次 park 必须重新等 unpark（不会累积）。
                tt.park_permits.store(0, std::memory_order_release);
                return std::nullopt;
            }
            case abi::Rt::thread_cancel: {
                // §6.9：协作式取消——置目标线程的取消标志（幂等，重复调用无副作用）。
                // 目标线程在解释器主循环的取消检查点（每 32 条指令）看到标志后以
                // `E_RT_0408 rt_thread_cancelled` 结束本次 run/invoke：
                // `run()`/`invoke()` 返回明确的错误，`join()` 照常返回（`done` 总会被
                // release），token 槽位保留（`thread_tasks` 只增不删，与 park/unpark 一致）。
                // 注意：取消是**协作式**的——阻塞在宿主调用（含 sleep/park 之外的
                // 不可打断调用）里的线程要等该调用返回才生效。
                const auto token = as_u32(pop());
                if ((token & kThreadTokenBit) != 0) {
                    const auto idx = (token & ~kThreadTokenBit) - 1u;
                    if (idx < shared_->thread_tasks.size()) {
                        shared_->thread_tasks[idx]->flags->cancel.store(true,
                                                                      std::memory_order_release);
                    }
                }
                return std::nullopt;
            }
            case abi::Rt::thread_blocking: {
                // §6.9：entersyscall —— 申报**当前线程**紧随其后的那次宿主调用是系统调用
                // （接收者只提供 API 形状，与 `t.park()` 一致：脚本层拿不到自己的 token，
                // 见 thread_park 用例的注释）。真正的窗口在 `invoke_host` 的
                // `SyscallScope` 里：进入下一次宿主调用时置 `blocking_active`，
                // 返回时清掉并补一次停车应答（leavesyscall）。
                // 语义边界：窗口内**不得**访问线性内存/GC 对象（只能做真正的系统调用）。
                (void)as_u32(pop());
                blocking_armed_ = true;
                return std::nullopt;
            }
            case abi::Rt::thread_unpark: {
                // §6.1：给目标线程一个许可（0→1 的 CAS 保证幂等；重复 unpark 不累积）。
                const auto token = as_u32(pop());
                if ((token & kThreadTokenBit) == 0) return std::nullopt;
                const auto idx = (token & ~kThreadTokenBit) - 1u;
                if (idx >= shared_->thread_tasks.size()) return std::nullopt;
                auto& tt = *shared_->thread_tasks[idx];
                int expected = 0;
                if (tt.park_permits.compare_exchange_strong(expected, 1,
                                                            std::memory_order_acq_rel)) {
                    tt.park_sem->release();
                }
                return std::nullopt;
            }
            case abi::Rt::thread_list: {
                // §6.9：一行一个线程：`id=<...> name=<...> joined=<0|1>`
                std::string out{};
                for (std::size_t i = 0; i < shared_->thread_tasks.size(); ++i) {
                    const auto& tt = *shared_->thread_tasks[i];
                    out += "id=";
                    out += std::to_string(tt.tid.load(std::memory_order_acquire));
                    out += " name=";
                    if (tt.name) out += *tt.name;
                    out += " joined=";
                    out += tt.joined.load(std::memory_order_acquire) ? "1" : "0";
                    out.push_back(static_cast<char>(10));
                }
                const auto h = alloc_string(out);
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::thread_id: {
                const auto token = as_u32(pop());
                std::uint64_t tid = 0;
                if ((token & kThreadTokenBit) != 0) {
                    const auto idx = (token & ~kThreadTokenBit) - 1u;
                    if (idx < shared_->thread_tasks.size()) {
                        tid = shared_->thread_tasks[idx]->tid.load(std::memory_order_acquire);
                    }
                }
                push(tid);
                return std::nullopt;
            }
            case abi::Rt::thread_current_id: {
                push(static_cast<std::uint64_t>(
                    std::hash<std::thread::id>{}(std::this_thread::get_id())));
                return std::nullopt;
            }
            case abi::Rt::thread_joinable: {
                const auto token = as_u32(pop());
                bool ok = false;
                if ((token & kThreadTokenBit) != 0) {
                    const auto idx = (token & ~kThreadTokenBit) - 1u;
                    if (idx < shared_->thread_tasks.size()) {
                        const auto& tt = *shared_->thread_tasks[idx];
                        ok = tt.th.joinable() && !tt.joined.load(std::memory_order_acquire);
                    }
                }
                push(ok ? 1 : 0);
                return std::nullopt;
            }
            case abi::Rt::fiber_join: {
                const auto token = as_u32(pop());
                if ((token & kThreadTokenBit) != 0) {
                    const auto idx = (token & ~kThreadTokenBit) - 1u;
                    bool was_cancelled = false;
                    if (idx < shared_->thread_tasks.size()) {
                        // §6.9：重复 join 必须 trap `thread_already_joined`。
                        // 旧实现第二次进到这里会等一个已经被消耗掉的 `done` 信号量——
                        // 直接死锁（实测：`t.join(); t.join();` 挂住不返回）。
                        if (shared_->thread_tasks[idx]->joined.load(std::memory_order_acquire)) {
                            ctx_.trap = Diagnostic{ErrCode::rt_thread_already_joined, SourcePos{},
                                                   Span{0, 0}, "线程已经 join 过"};
                            return std::nullopt;
                        }
                        gc_thread_->in_join.store(true, std::memory_order_release);
                        shared_->main_blocked_in_join.store(true, std::memory_order_release);
                        // join 等待期间必须**能响应停车请求**：把"阻塞在 join"当成
                        // 可停车状态，用轮询（2ms）+ gc_poll_stop 参与 STW 协议。
                        // 曾经把 join 中的 Vm 排除在"需要停车"之外、直接扫描它的 ctx，
                        // 结果扫描与恢复执行并发（ASan：gc_mark_roots_of 读到正在被
                        // 修改/重分配的 locals，debug 下踩 vector 越界断言）。
                        while (!shared_->thread_tasks[idx]->done.try_acquire_for(
                            std::chrono::milliseconds(2))) {
                            gc_poll_stop();
                        }
                        // `done` 只是"函数体跑完"的信号；真线程还要 join 掉（§6.1 投影语义）。
                        auto& tt = *shared_->thread_tasks[idx];
                        if (tt.th.joinable() && !tt.joined.exchange(true)) {
                            tt.th.join();
                            shared_->live_threads.fetch_sub(1, std::memory_order_acq_rel);
                        }
                        // §6.9：join 的返回值 = 线程的结束形态（0 = 正常结束，
                        // 1 = 在取消检查点上被取消）。脚本层 `t.join()` 的签名是 void，
                        // lower 会 `drop` 这个值；这里保留它是为了让 ABI 层/宿主能拿到
                        // 取消状态（`ThreadTask::cancelled` 同源）。**绝不 trap**：
                        // 取消是预期内的协作式结束，join 方不该被它打断。
                        was_cancelled = tt.cancelled.load(std::memory_order_acquire);
                        shared_->main_blocked_in_join.store(false, std::memory_order_release);
                        gc_thread_->in_join.store(false, std::memory_order_release);
                    }
                    push(was_cancelled ? 1 : 0);
                    return std::nullopt;
                }
                const auto idx = token == 0 ? 0xFFFF'FFFFu : token - 1u;
                // 情形一：执行体已被**交出**给别的 worker（本地槽位置空）——
                // 靠 `outbound_` 里的完成信号轮询等待，直到它跑完。
                if (idx < fibers_.size() && !fibers_[idx]) {
                    const auto it = outbound_.find(idx);
                    if (it != outbound_.end() && it->second &&
                        !it->second->load(std::memory_order_acquire)) {
                        // 还没跑完：让出并重放（与其它等待原语同一手法）。
                        outbound_.erase(it);           // 本对象不随执行体迁移，重放时再注册
                        push(static_cast<std::uint64_t>(token));
                        ctx_.yield_requested = true;
                        return std::nullopt;
                    }
                    // 已跑完（或找不到信号）：按完成处理。
                    if (current_fiber_ < fibers_.size()) fibers_[current_fiber_]->waiting_on = 0;
                    push(0);
                    return std::nullopt;
                }
                if (idx >= fibers_.size() || fibers_[idx]->done) {
                    if (current_fiber_ < fibers_.size()) fibers_[current_fiber_]->waiting_on = 0;
                    push(0);
                    return std::nullopt;
                }
                if (!has_other_runnable()) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   "join 等待的执行体永远不会结束（没有其它可运行执行体）");
                }
                if (current_fiber_ < fibers_.size()) {
                    fibers_[current_fiber_]->waiting_on = fibers_[idx]->id;  // 全局 id，跨 Vm 稳定
                }
                push(static_cast<std::uint64_t>(token));
                ctx_.yield_requested = true;
                return std::nullopt;
            }
            case abi::Rt::select_wait: {
                const auto n = as_u32(pop());
                const auto cases = as_u32(pop());
                bool ready = false;
                std::int64_t next_deadline = 0;
                for (std::uint32_t i = 0; i < n; ++i) {
                    const auto h = static_cast<std::uint32_t>(load_mem(cases, i * 8u, 4));
                    const auto kind = static_cast<std::uint32_t>(load_mem(cases, i * 8u + 4u, 4));
                    auto* c = chan_of(h);
                    if (c == nullptr) continue;
                    if (kind == 0) {
                        ready = !c->buf.empty() || c->closed ||
                                (c->timer && now_ms() >= c->deadline_ms);
                        if (!ready && c->timer && !c->closed) {
                            if (next_deadline == 0 || c->deadline_ms < next_deadline) {
                                next_deadline = c->deadline_ms;
                            }
                        }
                    } else {
                        ready = !c->closed && !c->timer && c->buf.size() < c->cap;
                    }
                    if (ready) break;
                }
                if (ready) {
                    push(0);
                    return std::nullopt;
                }
                if (has_other_runnable()) {
                    push(static_cast<std::uint64_t>(cases));
                    push(static_cast<std::uint64_t>(n));
                    ctx_.yield_requested = true;
                    return std::nullopt;
                }
                if (next_deadline > 0) {
                    // 只有定时分支：没有其它执行体可跑，直接睡到截止点。
                    const auto now = now_ms();
                    if (next_deadline > now) {
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(next_deadline - now));
                    }
                    push(0);
                    return std::nullopt;
                }
                push(1);
                return std::nullopt;
            }
            // —— `static` 局部的一次性初始化（§22.3.1 第 6 条）——
            // guard：0 = 未初始化，1 = 正在初始化，2 = 完成。语义对齐 C++11 magic
            // statics：并发首次进入时只有一个执行体求值初值，其余等它完成。
            case abi::Rt::alloc_graph: {
                // §22.1 第一本账（用户语义账）：带对象头的用户图类型对象载荷。
                // 与 `gc_alloc` 是**同一个 GC 堆**（同一套对象头/扫描/回收），差别只在
                // 记账：载荷字节（按 gc_alloc 的 8 字节对齐口径）累加进 `graph_bytes`。
                const auto layout = as_u32(pop());
                const auto fin = as_u32(pop());
                auto size = as_u32(pop());
                if (size == 0) size = 4;
                size = (size + 7u) & ~7u;
                const auto handle = gc_alloc(size, fin, layout);
                if (!ctx_.trap && handle != 0) {
                    shared_->stats_graph_bytes.fetch_add(size, std::memory_order_relaxed);
                }
                push(handle, true);
                return std::nullopt;
            }
            case abi::Rt::static_register: {
                // §22.3.1 第 6 条：首次初始化**成功后**登记（槽地址, 析构函数索引）。
                // 登记表在 SharedState 上（与线性内存/静态对象同寿），退出期由
                // 拥有它的主 Vm 按 LIFO 调用；worker Vm 只登记、不收尾。
                const auto fn = as_u32(pop());
                const auto addr = as_u32(pop());
                const auto total_funcs =
                    module_->imported_func_count() + static_cast<std::uint32_t>(module_->funcs.size());
                if (fn >= total_funcs) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   std::format("static 析构登记的函数索引 {} 越界（内部错误）", fn));
                }
                if (addr == 0) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   "static 析构登记的静态槽地址为 0（内部错误）");
                }
                while (shared_->static_lock.test_and_set(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                shared_->static_dtors.push_back(SharedState::StaticDtor{addr, fn});
                shared_->static_lock.clear(std::memory_order_release);
                return std::nullopt;
            }
            case abi::Rt::once_begin: {
                const auto gi = as_u32(pop());
                if (gi >= shared_->shared_values.size()) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   std::format("static 初始化的 guard 全局 {} 越界（内部错误）",
                                               gi));
                }
                std::atomic_ref<std::uint64_t> guard(shared_->shared_values[gi]);
                for (;;) {
                    const auto cur = guard.load(std::memory_order_acquire);
                    if (cur == 2) {
                        push(0);  // 已完成：直接复用上次的值
                        return std::nullopt;
                    }
                    if (cur == 0) {
                        std::uint64_t expected = 0;
                        if (guard.compare_exchange_strong(expected, 1,
                                                          std::memory_order_acq_rel,
                                                          std::memory_order_acquire)) {
                            // 赢家登记"本执行体正在初始化它"：递归检测与 trap 收口
                            // 都靠这份记录。CAS 0→1 只有一个赢家 ⇒ 不会并行重试。
                            ctx_.static_inits.push_back(gi);
                            push(1);  // 本执行体负责求值初值
                            return std::nullopt;
                        }
                        continue;  // 竞争失败：按 guard 的新值重新判定
                    }
                    // cur == 1。先判递归初始化：本执行体自己就是赢家时，等下去只有
                    // 死路（C++ 里是未定义行为/死锁）。给确定性错误，不落到 30s 兜底。
                    if (is_own_static_init(gi)) {
                        return failure(
                            ErrCode::rt_static_recursion, SourcePos{},
                            std::format("static 局部递归初始化（guard 全局 #{}）：本执行体在自己"
                                        "的初值求值过程中又执行到了同一声明——C++ 里这是"
                                        "未定义行为/死锁，这里给出确定性错误；把初值里的返回"
                                        "路径与 static 本身解耦（例如先算好再赋值）",
                                        gi));
                    }
                    // 别的执行体正在初始化。
                    // 同 Vm 还有可运行的执行体（协作式 fiber）→ 让出并重放本导入，
                    // 让它先跑完；否则阻塞宿主线程等 once_end 的许可（真跨线程 do-await）。
                    if (has_other_runnable()) {
                        push(static_cast<std::uint64_t>(gi));
                        ctx_.yield_requested = true;
                        return std::nullopt;
                    }
                    auto sem = atomic_sem_of(gi);
                    shared_->blocked_host_waits.fetch_add(1, std::memory_order_relaxed);
                    // 带超时的轮询：即使错过来自另一个执行体的许可，也只会晚 100ms
                    // 重新观察 guard，不会永久挂住（once_end/once_abort 一次性放足够
                    // 多的许可）。兜底期限：初始化者若 trap（而不是 throw），guard 本
                    // 应在收口处被回滚；这里仍留 30s 兜底，避免任何遗漏把进程挂死
                    // （CI 的 ctest 超时是 900s）。
                    const auto deadline =
                        std::chrono::steady_clock::now() + std::chrono::seconds(30);
                    while (gi < shared_->shared_values.size() &&
                           guard.load(std::memory_order_acquire) == 1) {
                        if (std::chrono::steady_clock::now() >= deadline) {
                            return failure(ErrCode::rt_trap, SourcePos{},
                                           "static 局部初始化等待超时（30s）：初始化者所在的"
                                           "执行体可能已不再推进（例如它正等待本执行体）");
                        }
                        // STW 协议：阻塞在导入里也必须能停车。否则初始化者的 GC 在等
                        // 这台 Vm 停车、这台 Vm 又在等初始化者 once_end —— 互等死锁
                        // （fiber_join 的等待循环出于同一原因每 2ms poll 一次）。
                        gc_poll_stop();
                        (void)sem->try_acquire_for(std::chrono::milliseconds(100));
                    }
                }
            }
            case abi::Rt::once_end: {
                const auto gi = as_u32(pop());
                if (gi >= shared_->shared_values.size()) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   std::format("static 初始化的 guard 全局 {} 越界（内部错误）",
                                               gi));
                }
                // 赢家的初值求值成功：从"正在初始化"记录里弹出（递归检测与 trap
                // 收口都依赖它，留在表里会让同一执行体后续的合法重入被误判）。
                pop_static_init(gi);
                // 初值已经写进存储全局：先 release 置 2，再唤醒等待方（acquire 侧
                // 因此能看到初值）。每个 guard 只会有一次 once_end，所以一次性给的
                // 许可不会累积（信号量上限 1'000'000，线程数上限默认 256）。
                std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                    .store(2, std::memory_order_release);
                atomic_sem_of(gi)->release(1024);
                return std::nullopt;
            }
            // §22.3.1 第 6 条：初值求值失败（throw / 栈展开）后的回滚，对齐
            // `__cxa_guard_abort`。lowering 在初值的 catch_all_ref 清理块里调用它，
            // 然后 throw_ref 原样重抛，所以异常照常到达调用方的 `catch`。
            case abi::Rt::once_abort: {
                const auto gi = as_u32(pop());
                if (gi >= shared_->shared_values.size()) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   std::format("static 初始化的 guard 全局 {} 越界（内部错误）",
                                               gi));
                }
                pop_static_init(gi);
                // 只做 1→0 的 CAS：若 guard 已被别人推进（例如重复清理），把它写回 0
                // 会造出"两个赢家同时求值"，所以用 CAS 而不是 store。
                std::uint64_t expected = 1;
                if (std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                        .compare_exchange_strong(expected, 0, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
                    // 等待方被唤醒后重新观察 guard：看到 0 ⇒ 按"未初始化"重试，
                    // 仍然只有一个执行体能 CAS 成功（不会并行重试）。
                    atomic_sem_of(gi)->release(1024);
                }
                return std::nullopt;
            }
            case abi::Rt::atomic_rmw: {
                const auto delta = static_cast<std::int64_t>(pop());
                const auto gi = as_u32(pop());
                std::uint64_t old = 0;
                if (gi < shared_->shared_global.size() && shared_->shared_global[gi]) {
                    std::atomic_ref<std::uint64_t> cell(shared_->shared_values[gi]);
                    old = cell.fetch_add(static_cast<std::uint64_t>(delta),
                                         std::memory_order_acq_rel);
                } else if (gi < globals_.size()) {
                    old = globals_[gi];
                    globals_[gi] = old + static_cast<std::uint64_t>(delta);
                }
                push(old);
                return std::nullopt;
            }
            case abi::Rt::set_new: {
                sets_.push_back({});
                push(static_cast<std::uint64_t>(sets_.size()));
                return std::nullopt;
            }
            case abi::Rt::set_insert: {
                const auto v = as_i64(pop());
                const auto h = as_u32(pop());
                if (h == 0 || h > sets_.size()) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   std::format("无效的 set 句柄 {}", h));
                }
                sets_[h - 1].insert(v);
                return std::nullopt;
            }
            case abi::Rt::set_contains: {
                const auto v = as_i64(pop());
                const auto h = as_u32(pop());
                push(h != 0 && h <= sets_.size() && sets_[h - 1].contains(v) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::set_erase: {
                const auto v = as_i64(pop());
                const auto h = as_u32(pop());
                if (h != 0 && h <= sets_.size()) sets_[h - 1].erase(v);
                return std::nullopt;
            }
            case abi::Rt::set_values: {
                const auto h = as_u32(pop());
                const auto n = (h != 0 && h <= sets_.size())
                                   ? static_cast<std::uint32_t>(sets_[h - 1].size())
                                   : 0u;
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 8);
                if (ctx_.trap) return ctx_.trap;
                if (n != 0) {
                    std::uint32_t k = 0;
                    for (const auto v : sets_[h - 1]) {
                        store_mem(buf + k * 8, 0, 8, static_cast<std::uint64_t>(v));
                        ++k;
                    }
                }
                const auto hdr = host_alloc_storage(12);
                if (ctx_.trap) return ctx_.trap;
                store_mem(hdr, 0, 4, buf);
                store_mem(hdr, 4, 4, n);
                store_mem(hdr, 8, 4, n);
                push(hdr);
                return std::nullopt;
            }
            case abi::Rt::set_clear: {
                const auto h = as_u32(pop());
                if (h != 0 && h <= sets_.size()) sets_[h - 1].clear();
                return std::nullopt;
            }
            case abi::Rt::set_size: {
                const auto h = as_u32(pop());
                push(h != 0 && h <= sets_.size()
                         ? static_cast<std::uint64_t>(sets_[h - 1].size())
                         : 0u);
                return std::nullopt;
            }
            case abi::Rt::set_value_at: {
                const auto idx = as_u32(pop());
                const auto h = as_u32(pop());
                if (h == 0 || h > sets_.size() || idx >= sets_[h - 1].size()) {
                    push(0);
                    return std::nullopt;
                }
                auto it = sets_[h - 1].begin();
                std::advance(it, idx);
                push(static_cast<std::uint64_t>(*it));
                return std::nullopt;
            }
            case abi::Rt::map_set: {
                const auto v = as_i64(pop());
                const auto key = as_u32(pop());
                const auto h = as_u32(pop());
                std::string_view k{};
                if (!str_view(key, k)) return ctx_.trap;
                if (h == 0 || h > maps_.size()) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   std::format("无效的 map 句柄 {}", h));
                }
                maps_[h - 1][std::string{k}] = v;
                push(static_cast<std::uint64_t>(v));
                return std::nullopt;
            }
            case abi::Rt::optional_new: {
                const auto value = as_i64(pop());
                const auto ptr = host_alloc(16);
                if (ctx_.trap) return ctx_.trap;
                // §22.1 第三本账：optional<T> 的 16 字节箱子是**运行时表示对象**
                // （不是容器/字符串存储，也不是用户图类型），v0.1 不回收，累计与当前都记。
                note_runtime_alloc(16);
                store_mem(ptr, 0, 4, 1);
                store_mem(ptr, 8, 8, static_cast<std::uint64_t>(value));
                push(ptr);
                return std::nullopt;
            }
            case abi::Rt::argv_vector: {
                if (argv_header_ != 0) {
                    push(argv_header_);
                    return std::nullopt;
                }
                std::vector<std::uint32_t> handles{};
                handles.reserve(argv_.size());
                for (const auto& s : argv_) {
                    handles.push_back(alloc_string(s));
                    if (ctx_.trap) return ctx_.trap;
                }
                const auto n = static_cast<std::uint32_t>(handles.size());
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 4);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    store_mem(buf + k * 4, 0, 4, handles[k]);
                }
                const auto hdr = host_alloc_storage(12);
                if (ctx_.trap) return ctx_.trap;
                store_mem(hdr, 0, 4, buf);
                store_mem(hdr, 4, 4, n);
                store_mem(hdr, 8, 4, n);
                argv_header_ = hdr;
                push(hdr);
                return std::nullopt;
            }
            case abi::Rt::map_get_or: {
                const auto def = as_i64(pop());
                const auto key = as_u32(pop());
                const auto h = as_u32(pop());
                if (h == 0 || h > maps_.size()) {
                    push(static_cast<std::uint64_t>(def));
                    return std::nullopt;
                }
                std::string_view k{};
                if (!str_view(key, k)) return ctx_.trap;
                auto& m = maps_[h - 1];
                if (auto it = m.find(std::string{k}); it != m.end()) {
                    push(static_cast<std::uint64_t>(it->second));
                } else {
                    push(static_cast<std::uint64_t>(def));
                }
                return std::nullopt;
            }
            case abi::Rt::map_clone: {
                const auto h = as_u32(pop());
                if (h == 0 || h > maps_.size()) {
                    push(0);
                    return std::nullopt;
                }
                maps_.push_back(maps_[h - 1]);
                push(static_cast<std::uint64_t>(maps_.size()));
                return std::nullopt;
            }
            case abi::Rt::set_clone: {
                const auto h = as_u32(pop());
                if (h == 0 || h > sets_.size()) {
                    push(0);
                    return std::nullopt;
                }
                sets_.push_back(sets_[h - 1]);
                push(static_cast<std::uint64_t>(sets_.size()));
                return std::nullopt;
            }
            case abi::Rt::map_values: {
                const auto kind = as_u32(pop());
                const auto h = as_u32(pop());
                const auto n = (h != 0 && h <= maps_.size())
                                   ? static_cast<std::uint32_t>(maps_[h - 1].size())
                                   : 0u;
                const auto esize = kind == 2 ? 4u : 8u;
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * esize);
                if (ctx_.trap) return ctx_.trap;
                if (n != 0) {
                    std::uint32_t k = 0;
                    for (const auto& [key, val] : maps_[h - 1]) {
                        (void)key;
                        if (kind == 2) {
                            store_mem(buf + k * 4, 0, 4, static_cast<std::uint32_t>(val));
                        } else {
                            store_mem(buf + k * 8, 0, 8, static_cast<std::uint64_t>(val));
                        }
                        ++k;
                    }
                }
                const auto hdr = host_alloc_storage(12);
                if (ctx_.trap) return ctx_.trap;
                store_mem(hdr, 0, 4, buf);
                store_mem(hdr, 4, 4, n);
                store_mem(hdr, 8, 4, n);
                push(hdr);
                return std::nullopt;
            }
            case abi::Rt::map_keys: {
                const auto as_i64key = as_u32(pop());
                const auto h = as_u32(pop());
                const auto n = (h != 0 && h <= maps_.size())
                                   ? static_cast<std::uint32_t>(maps_[h - 1].size())
                                   : 0u;
                const auto esize = as_i64key != 0 ? 8u : 4u;
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * esize);
                if (ctx_.trap) return ctx_.trap;
                if (n != 0) {
                    std::uint32_t k = 0;
                    for (const auto& [key, val] : maps_[h - 1]) {
                        (void)val;
                        if (as_i64key == 1) {
                            const auto v = std::strtoll(key.c_str(), nullptr, 10);
                            store_mem(buf + k * 8, 0, 8, static_cast<std::uint64_t>(v));
                        } else if (as_i64key == 3) {
                            // bool 键：文本 "1"/"0" → 4 字节布尔槽（vector<bool> 的元素宽度）
                            const auto bit = key == "1" ? 1u : 0u;
                            store_mem(buf + k * 4, 0, 4, bit);
                        } else if (as_i64key == 2) {
                            // f64 键：文本解析回 double，按位型存 8 字节
                            // （否则 keys() 交回的是字符串句柄，被当 f64 读成 0.0）。
                            const auto d = std::strtod(key.c_str(), nullptr);
                            std::uint64_t bits = 0;
                            std::memcpy(&bits, &d, sizeof(bits));
                            store_mem(buf + k * 8, 0, 8, bits);
                        } else {
                            const auto sh = alloc_string(key);
                            if (ctx_.trap) return ctx_.trap;
                            store_mem(buf + k * 4, 0, 4, sh);
                        }
                        ++k;
                    }
                }
                const auto hdr = host_alloc_storage(12);
                if (ctx_.trap) return ctx_.trap;
                store_mem(hdr, 0, 4, buf);
                store_mem(hdr, 4, 4, n);
                store_mem(hdr, 8, 4, n);
                push(hdr);
                return std::nullopt;
            }
            case abi::Rt::map_clear: {
                const auto h = as_u32(pop());
                if (h != 0 && h <= maps_.size()) maps_[h - 1].clear();
                return std::nullopt;
            }
            case abi::Rt::map_contains: {
                const auto key = as_u32(pop());
                const auto h = as_u32(pop());
                std::string_view k{};
                if (!str_view(key, k)) return ctx_.trap;
                const bool has = h != 0 && h <= maps_.size() &&
                                 maps_[h - 1].contains(std::string{k});
                push(has ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::map_erase: {
                const auto key = as_u32(pop());
                const auto h = as_u32(pop());
                std::string_view k{};
                if (!str_view(key, k)) return ctx_.trap;
                if (h != 0 && h <= maps_.size()) maps_[h - 1].erase(std::string{k});
                return std::nullopt;
            }
            case abi::Rt::vector_contains_str:
            case abi::Rt::vector_index_of_str: {
                const auto needle = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::string_view n{};
                if (!str_view(needle, n)) return ctx_.trap;
                std::uint64_t found = 0;
                const bool want_bool = rt == abi::Rt::vector_contains_str;
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) {
                    push(want_bool ? 0u : static_cast<std::uint64_t>(-1));
                    return std::nullopt;
                }
                const auto data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                const auto len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
                found = want_bool ? 0u : static_cast<std::uint64_t>(-1);
                for (std::uint32_t i = 0; i < len; ++i) {
                    const auto h = static_cast<std::uint32_t>(load_mem(data + i * 4, 0, 4));
                    std::string_view s{};
                    if (!str_view(h, s)) return ctx_.trap;
                    if (s == n) {
                        found = want_bool ? 1u : i;
                        break;
                    }
                }
                push(found);
                return std::nullopt;
            }
            case abi::Rt::vector_index_of: {
                const auto esize = as_u32(pop());
                const auto value = pop();
                const auto hdr = as_u32(pop());
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) {
                    push(static_cast<std::uint64_t>(-1));
                    return std::nullopt;
                }
                const auto data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                const auto len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
                for (std::uint32_t i = 0; i < len; ++i) {
                    if (load_mem(data, i * esize, static_cast<int>(esize)) == value) {
                        push(i);
                        return std::nullopt;
                    }
                }
                push(static_cast<std::uint64_t>(-1));
                return std::nullopt;
            }
            case abi::Rt::vector_contains: {
                const auto esize = as_u32(pop());
                const auto value = pop();
                const auto hdr = as_u32(pop());
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) {
                    push(0);
                    return std::nullopt;
                }
                const auto data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                const auto len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
                for (std::uint32_t i = 0; i < len; ++i) {
                    if (load_mem(data, i * esize, static_cast<int>(esize)) == value) {
                        push(1);
                        return std::nullopt;
                    }
                }
                push(0);
                return std::nullopt;
            }
            case abi::Rt::vector_reserve: {
                const auto esize = as_u32(pop());
                const auto newcap = as_u32(pop());
                const auto hdr = as_u32(pop());
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) return std::nullopt;
                const auto cap = static_cast<std::uint32_t>(load_mem(hdr, 8, 4));
                if (newcap <= cap) return std::nullopt;
                const auto len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
                const auto old = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                const auto buf = host_alloc_storage(newcap * esize);
                if (ctx_.trap) return ctx_.trap;
                if (len > 0 && old != 0) {
                    for (std::uint32_t i = 0; i < len * esize; ++i) {
                        store_mem(buf + i, 0, 1, load_mem(old, i, 1));
                    }
                }
                store_mem(hdr, 0, 4, buf);
                store_mem(hdr, 8, 4, newcap);
                return std::nullopt;
            }
            case abi::Rt::vector_grow: {
                const auto esize = as_u32(pop());
                const auto n = as_u32(pop());
                const auto hdr = as_u32(pop());
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) return std::nullopt;
                auto data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                const auto len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
                auto cap = static_cast<std::uint32_t>(load_mem(hdr, 8, 4));
                if (n > cap) {
                    const auto ncap = std::max<std::uint32_t>(n, cap == 0 ? 4 : cap * 2);
                    const auto ndata = host_alloc_storage(ncap * esize);
                    if (ctx_.trap) return ctx_.trap;
                    if (len != 0) {
                        for (std::uint32_t b = 0; b < len * esize; ++b) {
                            store_mem(ndata + b, 0, 1, load_mem(data + b, 0, 1));
                        }
                    }
                    data = ndata;
                    cap = ncap;
                    store_mem(hdr, 0, 4, data);
                    store_mem(hdr, 8, 4, cap);
                }
                if (n > len) {
                    for (std::uint32_t i = len; i < n; ++i) {
                        for (std::uint32_t b = 0; b < esize; ++b) {
                            store_mem(data + i * esize + b, 0, 1, 0);
                        }
                    }
                }
                store_mem(hdr, 4, 4, n);
                return std::nullopt;
            }
            case abi::Rt::vector_fill: {
                const auto esize = as_u32(pop());
                const auto value = pop();
                const auto hdr = as_u32(pop());
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) return std::nullopt;
                const auto data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                const auto len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
                // §4.1：整段填充走**类型化视图**（先建对象再写），未对齐/越界才回退逐字节。
                if (esize == 8) {
                    auto sp = typed_span_mut<std::uint64_t>(data, len);
                    if (!sp.empty()) {
                        std::ranges::fill(sp, value);
                        return std::nullopt;
                    }
                } else if (esize == 4) {
                    auto sp = typed_span_mut<std::uint32_t>(data, len);
                    if (!sp.empty()) {
                        std::ranges::fill(sp, static_cast<std::uint32_t>(value));
                        return std::nullopt;
                    }
                }
                for (std::uint32_t i = 0; i < len; ++i) {
                    for (std::uint32_t b = 0; b < esize && b < 8; ++b) {
                        store_mem(data + i * esize + b, 0, 1, value >> (b * 8));
                    }
                }
                return std::nullopt;
            }
            case abi::Rt::vector_find: {
                const auto kind = static_cast<ElemKind>(as_u32(pop()));
                const auto esize = as_u32(pop());
                const auto needle = pop();
                const auto hdr = as_u32(pop());
                std::uint32_t data = 0;
                std::uint32_t len = 0;
                if (!vec_parts(hdr, data, len)) {
                    push(0);  // 空容器 / 无效头 → 空 optional
                    return std::nullopt;
                }
                for (std::uint32_t i = 0; i < len; ++i) {
                    int c = 0;
                    if (!elem_cmp(needle, elem_bits(data, i, esize, kind), kind, c)) {
                        return ctx_.trap;
                    }
                    if (c != 0) continue;
                    const auto box = host_alloc(16);
                    if (ctx_.trap) return ctx_.trap;
                    // §22.1 第三本账：find 命中的 optional 箱子（16 字节，宿主堆）。
                    note_runtime_alloc(16);
                    store_mem(box, 0, 4, 1);
                    store_mem(box, 8, 8, i);
                    if (ctx_.trap) return ctx_.trap;
                    push(box);
                    return std::nullopt;
                }
                push(0);
                return std::nullopt;
            }
            case abi::Rt::vector_count: {
                const auto kind = static_cast<ElemKind>(as_u32(pop()));
                const auto esize = as_u32(pop());
                const auto needle = pop();
                const auto hdr = as_u32(pop());
                std::uint32_t data = 0;
                std::uint32_t len = 0;
                std::uint64_t n = 0;
                if (vec_parts(hdr, data, len)) {
                    for (std::uint32_t i = 0; i < len; ++i) {
                        int c = 0;
                        if (!elem_cmp(needle, elem_bits(data, i, esize, kind), kind, c)) {
                            return ctx_.trap;
                        }
                        if (c == 0) ++n;
                    }
                }
                if (ctx_.trap) return ctx_.trap;
                push(n);
                return std::nullopt;
            }
            case abi::Rt::vector_sum_i64: {
                const auto kind = static_cast<ElemKind>(as_u32(pop()));
                const auto esize = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::uint32_t data = 0;
                std::uint32_t len = 0;
                std::uint64_t acc = 0;
                if (vec_parts(hdr, data, len)) {
                    for (std::uint32_t i = 0; i < len; ++i) {
                        const auto bits = elem_bits(data, i, esize, kind);
                        if (ctx_.trap) return ctx_.trap;
                        acc += bits;  // 二进制补码：有符号/无符号共用一个加法
                    }
                }
                if (ctx_.trap) return ctx_.trap;
                push(acc);
                return std::nullopt;
            }
            case abi::Rt::vector_sum_f64: {
                const auto kind = static_cast<ElemKind>(as_u32(pop()));
                const auto esize = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::uint32_t data = 0;
                std::uint32_t len = 0;
                double acc = 0.0;
                if (vec_parts(hdr, data, len)) {
                    for (std::uint32_t i = 0; i < len; ++i) {
                        const auto bits = elem_bits(data, i, esize, kind);
                        if (ctx_.trap) return ctx_.trap;
                        acc += (kind == ElemKind::f32_)
                                   ? static_cast<double>(f32_of_bits(bits & 0xFFFF'FFFFu))
                                   : f64_of_bits(bits);
                    }
                }
                if (ctx_.trap) return ctx_.trap;
                push(bits_of_f64(acc));
                return std::nullopt;
            }
            case abi::Rt::vector_min_max: {
                const auto want_max = as_u32(pop()) != 0;
                const auto kind = static_cast<ElemKind>(as_u32(pop()));
                const auto esize = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::uint32_t data = 0;
                std::uint32_t len = 0;
                if (!vec_parts(hdr, data, len) || len == 0) {
                    push(0);  // 空容器 → 空 optional
                    return std::nullopt;
                }
                auto best = elem_bits(data, 0, esize, kind);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t i = 1; i < len; ++i) {
                    const auto cur = elem_bits(data, i, esize, kind);
                    if (ctx_.trap) return ctx_.trap;
                    int c = 0;
                    if (!elem_cmp(cur, best, kind, c)) return ctx_.trap;
                    // 严格比较：相等时保留**先出现的**那个（std::min_element 语义）
                    if (want_max ? c > 0 : c < 0) best = cur;
                }
                const auto box = host_alloc(16);
                if (ctx_.trap) return ctx_.trap;
                // §22.1 第三本账：min/max_element 返回的 optional 箱子（16 字节）。
                note_runtime_alloc(16);
                store_mem(box, 0, 4, 1);
                store_mem(box, 8, 8, best);
                if (ctx_.trap) return ctx_.trap;
                push(box);
                return std::nullopt;
            }
            case abi::Rt::vector_unique: {
                const auto kind = static_cast<ElemKind>(as_u32(pop()));
                const auto esize = as_u32(pop());
                const auto hdr = as_u32(pop());
                std::uint32_t data = 0;
                std::uint32_t len = 0;
                if (!vec_parts(hdr, data, len)) {
                    if (ctx_.trap) return ctx_.trap;
                    push(0);
                    return std::nullopt;
                }
                std::uint32_t out = 0;
                std::uint64_t last = 0;
                for (std::uint32_t i = 0; i < len; ++i) {
                    const auto bits = elem_bits(data, i, esize, kind);
                    if (ctx_.trap) return ctx_.trap;
                    if (out != 0) {
                        int c = 0;
                        if (!elem_cmp(bits, last, kind, c)) return ctx_.trap;
                        if (c == 0) continue;  // 与上一个保留的元素相同 → 丢弃
                    }
                    if (out != i) {
                        // 就地左移：逐字节搬（与 vector_insert/erase 同一手法）
                        for (std::uint32_t b = 0; b < esize; ++b) {
                            store_mem(data + out * esize + b, 0, 1,
                                      load_mem(data + i * esize + b, 0, 1));
                        }
                        if (ctx_.trap) return ctx_.trap;
                    }
                    last = bits;
                    ++out;
                }
                store_mem(hdr, 4, 4, out);
                if (ctx_.trap) return ctx_.trap;
                push(out);
                return std::nullopt;
            }
            case abi::Rt::vector_take:
            case abi::Rt::vector_skip: {
                const auto dst = as_u32(pop());
                const auto esize = as_u32(pop());
                const auto n = as_i64(pop());
                const auto hdr = as_u32(pop());
                const bool want_skip = rt == abi::Rt::vector_skip;
                if (dst == 0 || dst + 12 > shared_->memory.size_bytes()) return std::nullopt;
                std::uint32_t data = 0;
                std::uint32_t len = 0;
                if (!vec_parts(hdr, data, len)) len = 0;  // 无效源按空容器处理
                if (ctx_.trap) return ctx_.trap;
                // 钳位（不是 trap）：n < 0 → 0，n > len → len。理由见 API 说明——
                // views::take 的 n 是"至多取几个"，负值在 C++ 里就是空序列。
                const auto from = want_skip
                                      ? static_cast<std::uint32_t>(
                                            std::clamp<std::int64_t>(n, 0, static_cast<std::int64_t>(len)))
                                      : 0u;
                const auto to = want_skip
                                    ? len
                                    : static_cast<std::uint32_t>(
                                          std::clamp<std::int64_t>(n, 0, static_cast<std::int64_t>(len)));
                const auto count = to > from ? to - from : 0u;
                std::uint32_t buf = 0;
                if (count != 0) {
                    buf = host_alloc_storage(count * esize);
                    if (ctx_.trap) return ctx_.trap;
                    // §4.1：整段搬运（一次界内检查 + memcpy），不再逐字节。
                    if (!mem_copy_bytes(buf, data + from * esize, count * esize)) {
                        return std::nullopt;
                    }
                }
                store_mem(dst, 0, 4, buf);
                store_mem(dst, 4, 4, count);
                store_mem(dst, 8, 4, count);
                return std::nullopt;
            }
            case abi::Rt::vector_assign: {
                const auto esize = as_u32(pop());
                const auto value = pop();
                const auto n = as_u32(pop());
                const auto hdr = as_u32(pop());
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) return std::nullopt;
                auto cap = static_cast<std::uint32_t>(load_mem(hdr, 8, 4));
                auto data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                if (n > cap) {
                    const auto ncap = std::max<std::uint32_t>(n, cap == 0 ? 4 : cap * 2);
                    data = host_alloc_storage(ncap * esize);
                    if (ctx_.trap) return ctx_.trap;
                    cap = ncap;
                    store_mem(hdr, 0, 4, data);
                    store_mem(hdr, 8, 4, cap);
                }
                // §4.1：填充走类型化视图（与 vector_fill 同一路径），未对齐/越界才回退。
                if (esize == 8) {
                    auto sp = typed_span_mut<std::uint64_t>(data, n);
                    if (!sp.empty()) {
                        std::ranges::fill(sp, value);
                        store_mem(hdr, 4, 4, n);
                        return std::nullopt;
                    }
                } else if (esize == 4) {
                    auto sp = typed_span_mut<std::uint32_t>(data, n);
                    if (!sp.empty()) {
                        std::ranges::fill(sp, static_cast<std::uint32_t>(value));
                        store_mem(hdr, 4, 4, n);
                        return std::nullopt;
                    }
                }
                for (std::uint32_t i = 0; i < n; ++i) {
                    for (std::uint32_t b = 0; b < esize && b < 8; ++b) {
                        store_mem(data + i * esize + b, 0, 1, value >> (b * 8));
                    }
                }
                store_mem(hdr, 4, 4, n);
                return std::nullopt;
            }
            case abi::Rt::vector_swap: {
                const auto b = as_u32(pop());
                const auto a = as_u32(pop());
                if (a == 0 || b == 0 || a + 12 > shared_->memory.size_bytes() ||
                    b + 12 > shared_->memory.size_bytes()) {
                    return std::nullopt;
                }
                // §4.1：12 字节头 = ptr/len/cap 三个 u32，按类型化视图整体交换（不再逐字节）。
                {
                    auto va = typed_span_mut<std::uint32_t>(a, 3);
                    auto vb = typed_span_mut<std::uint32_t>(b, 3);
                    if (!va.empty() && !vb.empty()) {
                        for (std::size_t k = 0; k < 3; ++k) std::swap(va[k], vb[k]);
                        return std::nullopt;
                    }
                }
                for (int i = 0; i < 12; ++i) {
                    const auto va = load_mem(a, i, 1);
                    const auto vb = load_mem(b, i, 1);
                    store_mem(a, i, 1, vb);
                    store_mem(b, i, 1, va);
                }
                return std::nullopt;
            }
            case abi::Rt::vector_reverse: {
                const auto esize = as_u32(pop());
                const auto hdr = as_u32(pop());
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) return std::nullopt;
                const auto data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                const auto len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
                // §4.1：反转是"同构元素整体翻转"，正好用类型化视图 + std::ranges::reverse。
                if (esize == 8) {
                    auto sp = typed_span_mut<std::uint64_t>(data, len);
                    if (!sp.empty()) {
                        std::ranges::reverse(sp);
                        return std::nullopt;
                    }
                } else if (esize == 4) {
                    auto sp = typed_span_mut<std::uint32_t>(data, len);
                    if (!sp.empty()) {
                        std::ranges::reverse(sp);
                        return std::nullopt;
                    }
                }
                for (std::uint32_t i = 0; i < len / 2; ++i) {
                    const auto j = len - 1 - i;
                    for (std::uint32_t b = 0; b < esize; ++b) {
                        const auto a = load_mem(data + i * esize + b, 0, 1);
                        const auto c = load_mem(data + j * esize + b, 0, 1);
                        store_mem(data + i * esize + b, 0, 1, c);
                        store_mem(data + j * esize + b, 0, 1, a);
                    }
                }
                return std::nullopt;
            }
            case abi::Rt::vector_insert: {
                const auto esize = as_u32(pop());
                const auto value = pop();
                const auto index = as_u32(pop());
                const auto hdr = as_u32(pop());
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) return std::nullopt;
                auto data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                auto len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
                auto cap = static_cast<std::uint32_t>(load_mem(hdr, 8, 4));
                if (index > len) return std::nullopt;
                if (len == cap) {
                    const auto ncap = std::max<std::uint32_t>(4, cap == 0 ? 4 : cap * 2);
                    const auto nd = host_alloc_storage(ncap * esize);
                    if (ctx_.trap) return ctx_.trap;
                    // §4.1：扩容搬运用 memcpy（原先逐字节 1.6 万次 store_mem）
                    if (!mem_copy_bytes(nd, data, len * esize)) return std::nullopt;
                    data = nd;
                    cap = ncap;
                    store_mem(hdr, 0, 4, data);
                    store_mem(hdr, 8, 4, cap);
                }
                // §4.1：整段挪位用 memmove（区间重叠，不能 memcpy）
                if (!mem_move_bytes(data + index * esize + esize, data + index * esize,
                                    (len - index) * esize)) {
                    return std::nullopt;
                }
                for (std::uint32_t b = 0; b < esize && b < 8; ++b) {
                    store_mem(data + index * esize + b, 0, 1, value >> (b * 8));
                }
                store_mem(hdr, 4, 4, len + 1);
                return std::nullopt;
            }
            case abi::Rt::vector_erase: {
                const auto esize = as_u32(pop());
                const auto index = as_u32(pop());
                const auto hdr = as_u32(pop());
                if (hdr == 0 || hdr + 12 > shared_->memory.size_bytes()) return std::nullopt;
                const auto data = static_cast<std::uint32_t>(load_mem(hdr, 0, 4));
                const auto len = static_cast<std::uint32_t>(load_mem(hdr, 4, 4));
                if (index >= len) return std::nullopt;
                // §4.1：删除是整段左移，memmove 一次搞定（原先逐字节 store/load）
                if (!mem_move_bytes(data + index * esize, data + (index + 1) * esize,
                                    (len - 1 - index) * esize)) {
                    return std::nullopt;
                }
                store_mem(hdr, 4, 4, len - 1);
                return std::nullopt;
            }
            case abi::Rt::str_concat: {
                const auto hdr_b = as_u32(pop());
                const auto hdr_a = as_u32(pop());
                std::string_view va{};
                std::string_view vb{};
                if (!str_view(hdr_a, va) || !str_view(hdr_b, vb)) return ctx_.trap;
                const auto total = static_cast<std::uint32_t>(va.size() + vb.size());
                // 先分配（可能 memory.grow 让旧视图失效），再重新取一次视图
                const auto dst = host_alloc_storage(total + abi::kStringLenBytes + 1);
                if (ctx_.trap) return ctx_.trap;
                if (!str_view(hdr_a, va) || !str_view(hdr_b, vb)) return ctx_.trap;
                store_mem(dst, 0, abi::kStringLenBytes, total);
                if (ctx_.trap) return ctx_.trap;
                auto buf = shared_->memory.bytes();
                std::memcpy(buf.data() + dst + abi::kStringLenBytes, va.data(), va.size());
                std::memcpy(buf.data() + dst + abi::kStringLenBytes + va.size(), vb.data(),
                            vb.size());
                buf[dst + abi::kStringLenBytes + total] = 0;
                push(dst);
                return std::nullopt;
            }
            case abi::Rt::str_eq: {
                const auto hdr_b = as_u32(pop());
                const auto hdr_a = as_u32(pop());
                std::string_view va{};
                std::string_view vb{};
                if (!str_view(hdr_a, va) || !str_view(hdr_b, vb)) return ctx_.trap;
                push(va == vb ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::str_to_i64: {
                std::string_view v{};
                if (!str_view(as_u32(pop()), v)) return ctx_.trap;
                std::int64_t out{};
                const auto* first = v.data();
                const auto* last = v.data() + v.size();
                const auto r = std::from_chars(first, last, out);
                if (r.ec != std::errc{} || r.ptr != last) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   std::format("`as i64` 转换失败：'{}' 不是合法整数", v));
                }
                push(static_cast<std::uint64_t>(out));
                return std::nullopt;
            }
            case abi::Rt::str_to_f64: {
                std::string_view v{};
                if (!str_view(as_u32(pop()), v)) return ctx_.trap;
                double out{};
                const auto* first = v.data();
                const auto* last = v.data() + v.size();
                const auto r = std::from_chars(first, last, out);
                if (r.ec != std::errc{} || r.ptr != last) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   std::format("`std::to_f64` 转换失败：'{}' 不是合法浮点数", v));
                }
                push(bits_of_f64(out));
                return std::nullopt;
            }
            case abi::Rt::atomic_and: {
                const auto v = pop();
                const auto gi = as_u32(pop());
                if (gi >= shared_->shared_values.size()) { push(0); return std::nullopt; }
                const auto old = std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                                     .fetch_and(v, std::memory_order_acq_rel);
                push(old);
                return std::nullopt;
            }
            case abi::Rt::atomic_or: {
                const auto v = pop();
                const auto gi = as_u32(pop());
                if (gi >= shared_->shared_values.size()) { push(0); return std::nullopt; }
                const auto old = std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                                     .fetch_or(v, std::memory_order_acq_rel);
                push(old);
                return std::nullopt;
            }
            case abi::Rt::atomic_xor: {
                const auto v = pop();
                const auto gi = as_u32(pop());
                if (gi >= shared_->shared_values.size()) { push(0); return std::nullopt; }
                const auto old = std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                                     .fetch_xor(v, std::memory_order_acq_rel);
                push(old);
                return std::nullopt;
            }
            case abi::Rt::atomic_exchange: {
                const auto v = pop();
                const auto gi = as_u32(pop());
                if (gi >= shared_->shared_values.size()) {
                    push(0);
                    return std::nullopt;
                }
                const auto old = std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                                     .exchange(v, std::memory_order_acq_rel);
                push(old);
                return std::nullopt;
            }
            case abi::Rt::atomic_cas: {
                const auto desired = pop();
                const auto expected = pop();
                const auto gi = as_u32(pop());
                if (gi >= shared_->shared_values.size()) {
                    push(0);
                    return std::nullopt;
                }
                auto exp = expected;
                const bool ok = std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                                    .compare_exchange_strong(exp, desired,
                                                             std::memory_order_acq_rel);
                push(ok ? 1 : 0);
                return std::nullopt;
            }
            case abi::Rt::atomic_notify: {
                const auto count = as_u32(pop());
                const auto gi = as_u32(pop());
                auto sem = atomic_sem_of(gi);
                sem->release(static_cast<std::ptrdiff_t>(count == 0 ? 1 : count));
                return std::nullopt;
            }
            case abi::Rt::atomic_wait: {
                // F4：有其它可运行执行体时**让出**，而不是阻塞宿主线程。
                // 做法是把 (gi, expected, timeout) 原样压回操作数栈再 yield——
                // `call` 指令处理 yield 时会 `--fr.pc` 回退，恢复后重放同一条调用，
                // 于是本指令被重新执行（此时值可能已变或 notify 已发生）。
                // 语义上是轮转重试：没有等待队列，靠调度器把执行体重新选回来。
                const auto timeout = as_i32(pop());
                const auto expected = as_i64(pop());
                const auto gi = as_u32(pop());
                if (gi < shared_->shared_values.size()) {
                    const auto cur = std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                                         .load(std::memory_order_acquire);
                    if (static_cast<std::int64_t>(cur) == expected && has_other_runnable()) {
                        push(static_cast<std::uint64_t>(gi));
                        push(static_cast<std::uint64_t>(expected));
                        push(static_cast<std::uint64_t>(static_cast<std::int64_t>(timeout)));
                        ctx_.yield_requested = true;
                        return std::nullopt;
                    }
                }
                auto sem = atomic_sem_of(gi);
                while (true) {
                    if (gi >= shared_->shared_values.size()) return std::nullopt;
                    const auto cur = std::atomic_ref<std::uint64_t>(shared_->shared_values[gi])
                                         .load(std::memory_order_acquire);
                    if (static_cast<std::int64_t>(cur) != expected) return std::nullopt;
                    if (timeout < 0) {
                        shared_->blocked_host_waits.fetch_add(1, std::memory_order_relaxed);
                        sem->acquire();
                    } else if (!sem->try_acquire_for(std::chrono::milliseconds(timeout))) {
                        return std::nullopt;
                    }
                }
            }
            case abi::Rt::str_repeat: {
                const auto count = as_u32(pop());
                const auto h = as_u32(pop());
                std::string_view s{};
                if (!str_view(h, s)) return ctx_.trap;
                if (count == 0 || s.empty()) {
                    push(alloc_string(""));
                    return std::nullopt;
                }
                std::string out{};
                if (s.size() <= (1u << 20) / count) out.reserve(s.size() * count);
                for (std::uint32_t i = 0; i < count; ++i) out.append(s);
                const auto nh = alloc_string(out);
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::str_from_f64_fixed: {
                const auto v = f64_of_bits(pop());
                const auto h = alloc_string(std::format("{:f}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_f64_general: {
                const auto v = f64_of_bits(pop());
                const auto h = alloc_string(std::format("{:g}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_f64_sci: {
                const auto v = f64_of_bits(pop());
                const auto h = alloc_string(std::format("{:e}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::env_has: {
                const auto h = as_u32(pop());
                std::string_view name{};
                if (!str_view(h, name)) return ctx_.trap;
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
                const char* v = env_get(std::string{name}.c_str());
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
                push(v != nullptr ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::env_remove: {
                const auto h = as_u32(pop());
                std::string_view name{};
                if (!str_view(h, name)) return ctx_.trap;
#if defined(_WIN32)
                const std::string kv = std::format("{}=", name);
                const int rc = _putenv(kv.c_str());
#else
                const int rc = unsetenv(std::string{name}.c_str());
#endif
                push(rc == 0 ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::env_names: {
                const auto addr = as_u32(pop());
                std::vector<std::string> names{};
#if defined(_WIN32)
                char* env = GetEnvironmentStringsA();
                if (env != nullptr) {
                    for (const char* p = env; *p != '\0'; p += std::strlen(p) + 1) {
                        std::string entry{p};
                        if (!entry.empty() && entry.front() != '=') {
                            names.push_back(entry.substr(0, entry.find('=')));
                        }
                    }
                    FreeEnvironmentStringsA(env);
                }
#else
                for (char** p = environ; p != nullptr && *p != nullptr; ++p) {
                    std::string entry{*p};
                    names.push_back(entry.substr(0, entry.find('=')));
                }
#endif
                const auto n = static_cast<std::uint32_t>(names.size());
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 4);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    const auto handle = alloc_string(names[k]);
                    store_mem(buf + k * 4, 0, 4, handle);
                    if (ctx_.trap) return ctx_.trap;
                }
                store_mem(addr, 0, 4, buf);
                store_mem(addr, 4, 4, n);
                store_mem(addr, 8, 4, n);
                return std::nullopt;
            }
            case abi::Rt::fs_write_lines: {
                const auto vec = as_u32(pop());
                const auto path_h = as_u32(pop());
                std::string_view path{};
                if (!str_view(path_h, path)) return ctx_.trap;
                const auto ptr = as_u32(load_mem(vec, 0, 4));
                const auto len = as_u32(load_mem(vec, 4, 4));
                std::string text{};
                for (std::uint32_t i = 0; i < len; ++i) {
                    const auto h = as_u32(load_mem(ptr + i * 4, 0, 4));
                    std::string_view line{};
                    if (!str_view(h, line)) return ctx_.trap;
                    if (i != 0) text.push_back('\n');
                    text.append(line);
                }
                std::ofstream f{std::filesystem::path{path},
                               std::ios::binary | std::ios::trunc};
                if (f) f.write(text.data(), static_cast<std::streamsize>(text.size()));
                push(f ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_append_text: {
                const auto text_h = as_u32(pop());
                const auto path_h = as_u32(pop());
                std::string_view path{};
                std::string_view text{};
                if (!str_view(path_h, path) || !str_view(text_h, text)) return ctx_.trap;
                std::ofstream f{std::filesystem::path{path},
                               std::ios::binary | std::ios::app};
                if (f) f.write(text.data(), static_cast<std::streamsize>(text.size()));
                push(f ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_read_lines: {
                const auto addr = as_u32(pop());
                const auto path_h = as_u32(pop());
                std::string_view path{};
                if (!str_view(path_h, path)) return ctx_.trap;
                std::ifstream f{std::filesystem::path{path}, std::ios::binary};
                std::string text{};
                if (f) {
                    text.assign(std::istreambuf_iterator<char>{f},
                                std::istreambuf_iterator<char>{});
                }
                std::vector<std::string> lines{};
                std::size_t pos = 0;
                while (pos <= text.size()) {
                    const auto hit = text.find('\n', pos);
                    auto line = text.substr(pos, hit == std::string::npos ? std::string::npos
                                                                         : hit - pos);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    lines.push_back(std::move(line));
                    if (hit == std::string::npos) break;
                    pos = hit + 1;
                }
                if (text.empty()) lines.clear();
                const auto n = static_cast<std::uint32_t>(lines.size());
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 4);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    const auto handle = alloc_string(lines[k]);
                    store_mem(buf + k * 4, 0, 4, handle);
                    if (ctx_.trap) return ctx_.trap;
                }
                store_mem(addr, 0, 4, buf);
                store_mem(addr, 4, 4, n);
                store_mem(addr, 8, 4, n);
                return std::nullopt;
            }
            case abi::Rt::net_hostname: {
                std::string name{};
#if defined(_WIN32)
                char buf[256]{};
                unsigned long n = sizeof(buf);
                if (GetComputerNameA(buf, &n)) name.assign(buf, n);
#else
                char buf[256]{};
                if (gethostname(buf, sizeof(buf)) == 0) name.assign(buf);
#endif
                const auto h = alloc_string(name);
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::net_resolve: {
                const auto addr = as_u32(pop());
                const auto host_h = as_u32(pop());
                std::string_view host{};
                if (!str_view(host_h, host)) return ctx_.trap;
                net_runtime_init();
                std::vector<std::string> ips{};
                addrinfo hints{};
                hints.ai_family = AF_UNSPEC;
                hints.ai_socktype = SOCK_STREAM;
                addrinfo* res = nullptr;
                const auto host_s = std::string{host};
                if (getaddrinfo(host_s.c_str(), nullptr, &hints, &res) == 0) {
                    for (auto* p = res; p != nullptr; p = p->ai_next) {
                        char buf[INET6_ADDRSTRLEN]{};
                        const void* src = nullptr;
                        if (p->ai_family == AF_INET) {
                            src = &reinterpret_cast<sockaddr_in*>(p->ai_addr)->sin_addr;
                        } else if (p->ai_family == AF_INET6) {
                            src = &reinterpret_cast<sockaddr_in6*>(p->ai_addr)->sin6_addr;
                        }
                        if (src == nullptr) continue;
                        if (inet_ntop(p->ai_family, src, buf, sizeof(buf)) == nullptr) continue;
                        std::string ip{buf};
                        if (std::find(ips.begin(), ips.end(), ip) == ips.end()) {
                            ips.push_back(std::move(ip));
                        }
                    }
                    freeaddrinfo(res);
                }
                const auto n = static_cast<std::uint32_t>(ips.size());
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 4);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    const auto h = alloc_string(ips[k]);
                    if (ctx_.trap) return ctx_.trap;
                    store_mem(buf + k * 4, 0, 4, h);
                }
                store_mem(addr, 0, 4, buf);
                store_mem(addr, 4, 4, n);
                store_mem(addr, 8, 4, n);
                return std::nullopt;
            }
            case abi::Rt::net_tcp_connect: {
                const auto port = static_cast<long long>(pop());
                const auto host_h = as_u32(pop());
                std::string_view host{};
                if (!str_view(host_h, host)) return ctx_.trap;
                net_runtime_init();
                addrinfo hints{};
                hints.ai_family = AF_UNSPEC;
                hints.ai_socktype = SOCK_STREAM;
                const auto port_s = std::to_string(port);
                const auto host_s = std::string{host};
                addrinfo* res = nullptr;
                std::intptr_t out = 0;
                if (getaddrinfo(host_s.c_str(), port_s.c_str(), &hints, &res) == 0) {
                    for (auto* p = res; p != nullptr && out == 0; p = p->ai_next) {
                        const auto s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
                        if (s == kNoSocket) continue;
                        if (::connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0) {
                            out = static_cast<std::intptr_t>(s);
                        } else {
                            net_close_socket(s);
                        }
                    }
                    freeaddrinfo(res);
                }
                push(out == 0 ? static_cast<std::uint64_t>(-1LL)
                              : static_cast<std::uint64_t>(net_add_socket(out)));
                return std::nullopt;
            }
            case abi::Rt::net_tcp_listen: {
                const auto port = static_cast<long long>(pop());
                const auto host_h = as_u32(pop());
                std::string_view host{};
                if (!str_view(host_h, host)) return ctx_.trap;
                net_runtime_init();
                addrinfo hints{};
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_STREAM;
                hints.ai_flags = AI_PASSIVE;
                const auto port_s = std::to_string(port);
                const auto host_s = std::string{host};
                const bool any = host_s.empty() || host_s == "0.0.0.0";
                addrinfo* res = nullptr;
                std::intptr_t out = 0;
                if (getaddrinfo(any ? nullptr : host_s.c_str(), port_s.c_str(), &hints, &res) ==
                    0) {
                    for (auto* p = res; p != nullptr && out == 0; p = p->ai_next) {
                        const auto s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
                        if (s == kNoSocket) continue;
                        int yes = 1;
                        setsockopt(s, SOL_SOCKET, SO_REUSEADDR,
                                   reinterpret_cast<const char*>(&yes), sizeof(yes));
                        if (::bind(s, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0 &&
                            ::listen(s, 16) == 0) {
                            out = static_cast<std::intptr_t>(s);
                        } else {
                            net_close_socket(s);
                        }
                    }
                    freeaddrinfo(res);
                }
                push(out == 0 ? static_cast<std::uint64_t>(-1LL)
                              : static_cast<std::uint64_t>(net_add_socket(out)));
                return std::nullopt;
            }
            case abi::Rt::net_tcp_accept: {
                const auto fd = pop();
                const auto s = net_socket_of(fd);
                std::intptr_t c = 0;
                if (s != 0) {
                    const auto ns = ::accept(static_cast<NativeSocket>(s), nullptr, nullptr);
                    if (ns != kNoSocket) c = static_cast<std::intptr_t>(ns);
                }
                push(c == 0 ? static_cast<std::uint64_t>(-1LL)
                            : static_cast<std::uint64_t>(net_add_socket(c)));
                return std::nullopt;
            }
            case abi::Rt::net_tcp_send: {
                const auto text = as_u32(pop());
                const auto fd = pop();
                std::string_view v{};
                if (!str_view(text, v)) return ctx_.trap;
                const auto s = net_socket_of(fd);
                if (s == 0) {
                    push(static_cast<std::uint64_t>(-1LL));
                    return std::nullopt;
                }
                const auto n = ::send(static_cast<NativeSocket>(s), v.data(),
                                      static_cast<int>(v.size()), 0);
                push(static_cast<std::uint64_t>(static_cast<std::int64_t>(n)));
                return std::nullopt;
            }
            case abi::Rt::net_tcp_recv: {
                const auto maxb = static_cast<std::int64_t>(pop());
                const auto fd = pop();
                const auto s = net_socket_of(fd);
                std::string data{};
                if (s != 0 && maxb > 0) {
                    const auto want = static_cast<std::size_t>(
                        std::min<std::int64_t>(maxb, 1 << 20));
                    std::string buf(want, '\0');
                    const auto n = ::recv(static_cast<NativeSocket>(s), buf.data(),
                                          static_cast<int>(want), 0);
                    if (n > 0) data.assign(buf.data(), static_cast<std::size_t>(n));
                }
                const auto h = alloc_string(data);
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::net_tcp_close: {
                const auto fd = pop();
                const auto s = net_socket_of(fd);
                if (s == 0) {
                    push(0u);
                    return std::nullopt;
                }
                net_remove_socket(fd);
                net_close_socket(static_cast<NativeSocket>(s));
                push(1u);
                return std::nullopt;
            }
            case abi::Rt::net_tcp_port: {
                const auto fd = pop();
                const auto s = net_socket_of(fd);
                std::uint16_t port = 0;
                if (s != 0) {
                    sockaddr_storage ss{};
                    int len = sizeof(ss);
                    if (getsockname(static_cast<NativeSocket>(s),
                                    reinterpret_cast<sockaddr*>(&ss), &len) == 0) {
                        if (ss.ss_family == AF_INET) {
                            port = ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
                        } else if (ss.ss_family == AF_INET6) {
                            port = ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port);
                        }
                    }
                }
                push(static_cast<std::uint64_t>(port));
                return std::nullopt;
            }
            case abi::Rt::net_poll: {
                const auto timeout = static_cast<std::int64_t>(pop());
                const auto vec = as_u32(pop());
                const auto addr = as_u32(pop());
                const auto ptr = as_u32(load_mem(vec, 0, 4));
                const auto len = as_u32(load_mem(vec, 4, 4));
                std::vector<std::int64_t> ready{};
                if (len > 0 && len <= 4096) {
                    std::vector<std::int64_t> raw(len);
                    for (std::uint32_t i = 0; i < len; ++i) {
                        raw[i] = static_cast<std::int64_t>(load_mem(ptr + i * 8, 0, 8));
                    }
#if defined(_WIN32)
                    std::vector<WSAPOLLFD> fds(len);
                    for (std::uint32_t i = 0; i < len; ++i) {
                        fds[i].fd = static_cast<SOCKET>(
                            net_socket_of(static_cast<std::uint64_t>(raw[i])));
                        fds[i].events = POLLIN | POLLOUT;
                        fds[i].revents = 0;
                    }
                    const auto rc = WSAPoll(fds.data(), static_cast<ULONG>(len),
                                            static_cast<int>(timeout));

#else
                    std::vector<struct pollfd> fds(len);
                    for (std::uint32_t i = 0; i < len; ++i) {
                        fds[i].fd = static_cast<int>(
                            net_socket_of(static_cast<std::uint64_t>(raw[i])));
                        fds[i].events = POLLIN | POLLOUT;
                        fds[i].revents = 0;
                    }
                    const auto rc = ::poll(fds.data(), static_cast<nfds_t>(len),
                                           static_cast<int>(timeout));
#endif
                    if (rc > 0) {
                        for (std::uint32_t i = 0; i < len; ++i) {
                            if (fds[i].revents != 0) ready.push_back(raw[i]);
                        }
                    }
                }
                const auto n = static_cast<std::uint32_t>(ready.size());
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 8);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    store_mem(buf + k * 8, 0, 8, static_cast<std::uint64_t>(ready[k]));
                }
                store_mem(addr, 0, 4, buf);
                store_mem(addr, 4, 4, n);
                store_mem(addr, 8, 4, n);
                return std::nullopt;
            }
            case abi::Rt::fs_set_current_path: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                std::filesystem::current_path(std::filesystem::path{path}, ec);
                push(ec ? 0u : 1u);
                return std::nullopt;
            }
            case abi::Rt::fs_is_empty: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const bool empty = std::filesystem::is_empty(std::filesystem::path{path}, ec);
                push((!ec && empty) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_read_symlink: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const auto target = std::filesystem::read_symlink(std::filesystem::path{path}, ec);
                const auto nh = alloc_string(ec ? std::string{} : target.string());
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_is_symlink: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                push(std::filesystem::is_symlink(std::filesystem::path{path}, ec) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_last_write_ms: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const auto ft = std::filesystem::last_write_time(std::filesystem::path{path}, ec);
                if (ec) {
                    push(static_cast<std::uint64_t>(-1));
                    return std::nullopt;
                }
                const auto delta = ft - std::filesystem::file_time_type::clock::now();
                const auto sys = std::chrono::system_clock::now() +
                                 std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                     delta);
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    sys.time_since_epoch())
                                    .count();
                push(static_cast<std::uint64_t>(ms));
                return std::nullopt;
            }
            case abi::Rt::fs_resize_file: {
                const auto size = as_i64(pop());
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                std::filesystem::resize_file(std::filesystem::path{path},
                                             static_cast<std::uintmax_t>(std::max<std::int64_t>(size, 0)),
                                             ec);
                push(ec ? 0u : 1u);
                return std::nullopt;
            }
            case abi::Rt::fs_hard_link: {
                const auto to_h = as_u32(pop());
                const auto from_h = as_u32(pop());
                std::string_view from{};
                std::string_view to{};
                if (!str_view(from_h, from) || !str_view(to_h, to)) return ctx_.trap;
                std::error_code ec{};
                std::filesystem::create_hard_link(std::filesystem::path{from},
                                                  std::filesystem::path{to}, ec);
                push(ec ? 0u : 1u);
                return std::nullopt;
            }
            case abi::Rt::fs_create_directories: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const bool ok =
                    std::filesystem::create_directories(std::filesystem::path{path}, ec);
                push((ok || !ec) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_copy_directory: {
                const auto to_h = as_u32(pop());
                const auto from_h = as_u32(pop());
                std::string_view from{};
                std::string_view to{};
                if (!str_view(from_h, from) || !str_view(to_h, to)) return ctx_.trap;
                std::error_code ec{};
                std::filesystem::copy(std::filesystem::path{from},
                                      std::filesystem::path{to},
                                      std::filesystem::copy_options::recursive |
                                          std::filesystem::copy_options::overwrite_existing,
                                      ec);
                push(ec ? 0u : 1u);
                return std::nullopt;
            }
            case abi::Rt::fs_remove_all: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const auto n = std::filesystem::remove_all(std::filesystem::path{path}, ec);
                push(ec ? static_cast<std::uint64_t>(-1) : static_cast<std::uint64_t>(n));
                return std::nullopt;
            }
            case abi::Rt::fs_temp_directory: {
                std::error_code ec{};
                const auto dir = std::filesystem::temp_directory_path(ec);
                const auto nh = alloc_string(ec ? std::string{} : dir.string());
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_canonical: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const auto canon =
                    std::filesystem::canonical(std::filesystem::path{std::string{path}}, ec);
                const auto nh = alloc_string(ec ? std::string{} : canon.string());
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_relative: {
                const auto base_h = as_u32(pop());
                const auto path_h = as_u32(pop());
                std::string_view path{};
                std::string_view base{};
                if (!str_view(path_h, path) || !str_view(base_h, base)) return ctx_.trap;
                std::error_code ec{};
                const auto rel = std::filesystem::relative(std::filesystem::path{path},
                                                           std::filesystem::path{base}, ec);
                const auto nh = alloc_string(ec ? std::string{} : rel.string());
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_is_file: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                push(std::filesystem::is_regular_file(std::filesystem::path{path}, ec) ? 1u
                                                                                       : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_absolute: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const auto abs = std::filesystem::absolute(std::filesystem::path{std::string{path}}, ec);
                const auto nh = alloc_string(ec ? std::string{} : abs.string());
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_stem: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                const auto stem = std::filesystem::path{std::string{path}}.stem().string();
                const auto nh = alloc_string(stem);
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_extension: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                const auto ext =
                    std::filesystem::path{std::string{path}}.extension().string();
                const auto nh = alloc_string(ext);
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_filename: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                const auto name =
                    std::filesystem::path{std::string{path}}.filename().string();
                const auto nh = alloc_string(name);
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_parent: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                const auto parent =
                    std::filesystem::path{std::string{path}}.parent_path().string();
                const auto nh = alloc_string(parent);
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_join: {
                const auto b_h = as_u32(pop());
                const auto a_h = as_u32(pop());
                std::string_view a{};
                std::string_view b{};
                if (!str_view(a_h, a) || !str_view(b_h, b)) return ctx_.trap;
                const auto joined = (std::filesystem::path{std::string{a}} /
                                     std::filesystem::path{std::string{b}})
                                        .string();
                const auto h = alloc_string(joined);
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::fs_read_dir: {
                const auto addr = as_u32(pop());
                const auto path_h = as_u32(pop());
                std::string_view path{};
                if (!str_view(path_h, path)) return ctx_.trap;
                std::vector<std::string> names{};
                std::error_code ec{};
                for (std::filesystem::directory_iterator it{std::filesystem::path{path}, ec}, end;
                     !ec && it != end; it.increment(ec)) {
                    names.push_back(it->path().filename().string());
                }
                std::ranges::sort(names);
                const auto n = static_cast<std::uint32_t>(names.size());
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 4);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    const auto handle = alloc_string(names[k]);
                    store_mem(buf + k * 4, 0, 4, handle);
                    if (ctx_.trap) return ctx_.trap;
                }
                store_mem(addr, 0, 4, buf);
                store_mem(addr, 4, 4, n);
                store_mem(addr, 8, 4, n);
                return std::nullopt;
            }
            case abi::Rt::time_unix_ms: {
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count();
                push(static_cast<std::uint64_t>(now));
                return std::nullopt;
            }
            case abi::Rt::time_now_ms: {
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
                push(static_cast<std::uint64_t>(now));
                return std::nullopt;
            }
            case abi::Rt::process_sleep_ms: {
                const auto ms = as_i64(pop());
                if (ms > 0) {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds{std::min<std::int64_t>(ms, 60'000)});
                }
                return std::nullopt;
            }
            case abi::Rt::process_id: {
#if defined(_WIN32)
                const auto pid = GetCurrentProcessId();
#else
                const auto pid = getpid();
#endif
                push(static_cast<std::uint64_t>(pid));
                return std::nullopt;
            }
            case abi::Rt::env_set: {
                const auto value_h = as_u32(pop());
                const auto name_h = as_u32(pop());
                std::string_view name{};
                std::string_view value{};
                if (!str_view(name_h, name) || !str_view(value_h, value)) return ctx_.trap;
#if defined(_WIN32)
                const std::string kv = std::format("{}={}", name, value);
                const int rc = _putenv(kv.c_str());
#else
                const int rc = setenv(std::string{name}.c_str(), std::string{value}.c_str(), 1);
#endif
                push(rc == 0 ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::env_get: {
                const auto h = as_u32(pop());
                std::string_view name{};
                if (!str_view(h, name)) return ctx_.trap;
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
                const char* v = env_get(std::string{name}.c_str());
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
                const auto nh = alloc_string(v != nullptr ? std::string_view{v} : std::string_view{});
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_copy_file: {
                const auto to_h = as_u32(pop());
                const auto from_h = as_u32(pop());
                std::string_view from{};
                std::string_view to{};
                if (!str_view(from_h, from) || !str_view(to_h, to)) return ctx_.trap;
                std::error_code ec{};
                std::filesystem::copy_file(std::filesystem::path{from},
                                           std::filesystem::path{to},
                                           std::filesystem::copy_options::overwrite_existing, ec);
                push(ec ? 0u : 1u);
                return std::nullopt;
            }
            case abi::Rt::fs_rename: {
                const auto to_h = as_u32(pop());
                const auto from_h = as_u32(pop());
                std::string_view from{};
                std::string_view to{};
                if (!str_view(from_h, from) || !str_view(to_h, to)) return ctx_.trap;
                std::error_code ec{};
                std::filesystem::rename(std::filesystem::path{from}, std::filesystem::path{to}, ec);
                push(ec ? 0u : 1u);
                return std::nullopt;
            }
            case abi::Rt::fs_write_text: {
                const auto text_h = as_u32(pop());
                const auto path_h = as_u32(pop());
                std::string_view path{};
                std::string_view text{};
                if (!str_view(path_h, path) || !str_view(text_h, text)) return ctx_.trap;
                std::ofstream f{std::filesystem::path{path},
                               std::ios::binary | std::ios::trunc};
                if (f) f.write(text.data(), static_cast<std::streamsize>(text.size()));
                push(f ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_read_text: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::ifstream f{std::filesystem::path{path}, std::ios::binary};
                std::string text{};
                if (f) {
                    text.assign(std::istreambuf_iterator<char>{f},
                                std::istreambuf_iterator<char>{});
                }
                const auto nh = alloc_string(text);
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::fs_remove: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const bool ok = std::filesystem::remove(std::filesystem::path{path}, ec);
                push(ok ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_create_directory: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const bool ok = std::filesystem::create_directory(std::filesystem::path{path}, ec);
                push(ok ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_file_size: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                const auto n = std::filesystem::file_size(std::filesystem::path{path}, ec);
                push(ec ? static_cast<std::uint64_t>(-1) : static_cast<std::uint64_t>(n));
                return std::nullopt;
            }
            case abi::Rt::fs_current_path: {
                std::error_code ec{};
                const auto p = std::filesystem::current_path(ec);
                const auto h = alloc_string(ec ? std::string{} : p.string());
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::fs_is_directory: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                push(std::filesystem::is_directory(std::filesystem::path{path}, ec) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::fs_exists: {
                const auto h = as_u32(pop());
                std::string_view path{};
                if (!str_view(h, path)) return ctx_.trap;
                std::error_code ec{};
                push(std::filesystem::exists(std::filesystem::path{path}, ec) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::str_from_i64_char: {
                const auto v = static_cast<std::uint32_t>(as_i64(pop()) & 0xFF);
                std::string s(1, static_cast<char>(v));
                push(alloc_string(s));
                return std::nullopt;
            }
            case abi::Rt::str_from_i64_bin_prefix: {
                const auto v = as_i64(pop());
                const auto h = alloc_string(std::format("{:#b}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_i64_oct_prefix: {
                const auto v = as_i64(pop());
                const auto h = alloc_string(std::format("{:#o}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_i64_hex_prefix: {
                const auto v = as_i64(pop());
                const auto h = alloc_string(std::format("{:#x}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_i64_sign: {
                const auto v = as_i64(pop());
                const auto h = alloc_string(std::format("{:+}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_pad_fill: {
                const auto fill = static_cast<char>(as_u32(pop()) & 0xFF);
                const auto align = as_u32(pop());
                const auto width = as_u32(pop());
                const auto h = as_u32(pop());
                std::string_view s{};
                if (!str_view(h, s)) return ctx_.trap;
                if (s.size() >= width) {
                    push(h);
                    return std::nullopt;
                }
                const auto pad = width - s.size();
                std::string out{};
                out.reserve(width);
                if (align == 1) out.append(pad, fill);
                else if (align == 2) out.append(pad / 2, fill);
                out.append(s);
                if (align == 2) out.append(pad - pad / 2, fill);
                if (align == 0) out.append(pad, fill);
                const auto nh = alloc_string(out);
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::str_pad: {
                const auto align = as_u32(pop());
                const auto width = as_u32(pop());
                const auto h = as_u32(pop());
                std::string_view s{};
                if (!str_view(h, s)) return ctx_.trap;
                if (s.size() >= width) {
                    push(h);
                    return std::nullopt;
                }
                const auto pad = width - s.size();
                std::string out{};
                out.reserve(width);
                if (align == 1) out.append(pad, ' ');
                else if (align == 2) out.append(pad / 2, ' ');
                out.append(s);
                if (align == 2) out.append(pad - pad / 2, ' ');
                if (align == 0) out.append(pad, ' ');
                const auto nh = alloc_string(out);
                if (ctx_.trap) return ctx_.trap;
                push(nh);
                return std::nullopt;
            }
            case abi::Rt::str_from_i64_oct: {
                const auto v = as_i64(pop());
                const auto h = alloc_string(std::format("{:o}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_i64_bin: {
                const auto v = as_i64(pop());
                const auto h = alloc_string(std::format("{:b}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_i64_hex: {
                const auto v = as_i64(pop());
                const auto h = alloc_string(std::format("{:x}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_f64_prec: {
                const auto prec = as_u32(pop());
                const auto v = f64_of_bits(pop());
                const auto h = alloc_string(std::format("{:.{}f}", v, prec));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_f64: {
                const auto v = f64_of_bits(pop());
                const auto h = alloc_string(std::format("{}", v));
                if (ctx_.trap) return ctx_.trap;
                push(h);
                return std::nullopt;
            }
            case abi::Rt::str_from_i64: {
                const auto v = as_i64(pop());
                char tmp[24]{};
                const auto r = std::to_chars(tmp, tmp + sizeof tmp, v);
                const auto n = static_cast<std::uint32_t>(r.ptr - tmp);
                const auto dst = host_alloc_storage(n + abi::kStringLenBytes + 1);
                if (ctx_.trap) return ctx_.trap;
                store_mem(dst, 0, abi::kStringLenBytes, n);
                if (ctx_.trap) return ctx_.trap;
                auto buf = shared_->memory.bytes();
                std::memcpy(buf.data() + dst + abi::kStringLenBytes, tmp, n);
                buf[dst + abi::kStringLenBytes + n] = 0;
                push(dst);
                return std::nullopt;
            }
            case abi::Rt::map_new: {
                maps_.emplace_back();
                push(maps_.size());
                return std::nullopt;
            }
            case abi::Rt::map_size: {
                const auto h = as_u32(pop());
                push(h != 0 && h <= maps_.size() ? maps_[h - 1].size() : 0u);
                return std::nullopt;
            }
            case abi::Rt::map_add: {
                const auto delta = as_i64(pop());
                const auto key = as_u32(pop());
                const auto h = as_u32(pop());
                std::string_view k{};
                if (h == 0 || h > maps_.size() || !str_view(key, k)) return ctx_.trap;
                auto& v = maps_[h - 1][std::string{k}];
                v += delta;
                push(static_cast<std::uint64_t>(v));
                return std::nullopt;
            }
            case abi::Rt::map_get: {
                const auto key = as_u32(pop());
                const auto h = as_u32(pop());
                std::string_view k{};
                if (h == 0 || h > maps_.size() || !str_view(key, k)) return ctx_.trap;
                push(static_cast<std::uint64_t>(maps_[h - 1][std::string{k}]));
                return std::nullopt;
            }
            case abi::Rt::map_key_at: {
                const auto i = as_i32(pop());
                const auto h = as_u32(pop());
                if (h == 0 || h > maps_.size() || i < 0 ||
                    static_cast<std::size_t>(i) >= maps_[h - 1].size()) {
                    push(0u);
                    return std::nullopt;
                }
                auto it = maps_[h - 1].begin();
                std::advance(it, i);
                push(alloc_string(it->first));
                return std::nullopt;
            }
            case abi::Rt::map_val_at: {
                const auto i = as_i32(pop());
                const auto h = as_u32(pop());
                if (h == 0 || h > maps_.size() || i < 0 ||
                    static_cast<std::size_t>(i) >= maps_[h - 1].size()) {
                    push(0);
                    return std::nullopt;
                }
                auto it = maps_[h - 1].begin();
                std::advance(it, i);
                push(static_cast<std::uint64_t>(it->second));
                return std::nullopt;
            }
            case abi::Rt::str_split_ws: {
                const auto addr = as_u32(pop());
                const auto text = as_u32(pop());
                std::string_view s{};
                if (!str_view(text, s)) return ctx_.trap;
                std::vector<std::string> words{};
                std::size_t i = 0;
                while (i < s.size()) {
                    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
                    const auto start = i;
                    while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i]))) ++i;
                    if (i > start) words.emplace_back(s.substr(start, i - start));
                }
                const auto n = static_cast<std::uint32_t>(words.size());
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 4);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    const auto handle = alloc_string(words[k]);
                    store_mem(buf + k * 4, 0, 4, handle);
                    if (ctx_.trap) return ctx_.trap;
                }
                store_mem(addr, 0, 4, buf);
                store_mem(addr, 4, 4, n);
                store_mem(addr, 8, 4, n);
                return std::nullopt;
            }
            case abi::Rt::str_split_limit: {
                const auto addr = as_u32(pop());
                const auto limit = as_u32(pop());
                const auto sep = as_u32(pop());
                const auto src = as_u32(pop());
                std::string_view s{};
                std::string_view d{};
                if (!str_view(src, s) || !str_view(sep, d)) return ctx_.trap;
                std::vector<std::string> parts{};
                if (d.empty()) {
                    parts.emplace_back(s);
                } else {
                    std::size_t pos = 0;
                    while (pos <= s.size()) {
                        if (limit != 0 && parts.size() + 1 >= limit) {
                            parts.emplace_back(s.substr(pos));
                            break;
                        }
                        const auto hit = s.find(d, pos);
                        if (hit == std::string_view::npos) {
                            parts.emplace_back(s.substr(pos));
                            break;
                        }
                        parts.emplace_back(s.substr(pos, hit - pos));
                        pos = hit + d.size();
                    }
                }
                const auto n = static_cast<std::uint32_t>(parts.size());
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 4);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    const auto handle = alloc_string(parts[k]);
                    if (ctx_.trap) return ctx_.trap;
                    store_mem(buf + k * 4, 0, 4, handle);
                }
                store_mem(addr, 0, 4, buf);
                store_mem(addr, 4, 4, n);
                store_mem(addr, 8, 4, n);
                return std::nullopt;
            }
            case abi::Rt::str_split_sep: {
                const auto addr = as_u32(pop());
                const auto seph = as_u32(pop());
                const auto text = as_u32(pop());
                std::string_view s{};
                std::string_view sep{};
                if (!str_view(text, s) || !str_view(seph, sep)) return ctx_.trap;
                const std::string src{s};
                const std::string delim{sep};
                std::vector<std::string> parts{};
                if (delim.empty()) {
                    parts.push_back(src);
                } else {
                    std::size_t pos = 0;
                    while (true) {
                        const auto hit = src.find(delim, pos);
                        if (hit == std::string::npos) {
                            parts.push_back(src.substr(pos));
                            break;
                        }
                        parts.push_back(src.substr(pos, hit - pos));
                        pos = hit + delim.size();
                    }
                }
                const auto n = static_cast<std::uint32_t>(parts.size());
                const auto buf = n == 0 ? 0u : host_alloc_storage(n * 4);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    const auto handle = alloc_string(parts[k]);
                    store_mem(buf + k * 4, 0, 4, handle);
                    if (ctx_.trap) return ctx_.trap;
                }
                store_mem(addr, 0, 4, buf);
                store_mem(addr, 4, 4, n);
                store_mem(addr, 8, 4, n);
                return std::nullopt;
            }
            case abi::Rt::file_read_all: {
                push(host_file_read_all(as_u32(pop())));
                return std::nullopt;
            }
            case abi::Rt::str_cmp: {
                const auto hb = as_u32(pop());
                const auto ha = as_u32(pop());
                std::string_view a{};
                std::string_view b{};
                if (!str_view(ha, a) || !str_view(hb, b)) return ctx_.trap;
                const auto c = a.compare(b);
                push(static_cast<std::uint64_t>(c < 0 ? -1 : (c > 0 ? 1 : 0)));
                return std::nullopt;
            }
            case abi::Rt::mutex_new: {
                shared_->mutexes.push_back(std::make_unique<std::mutex>());
                // §22.1 第三本账：每个 mutex 句柄对应一个宿主 `std::mutex` 对象。
                note_runtime_alloc(sizeof(std::mutex));
                push(static_cast<std::uint64_t>(shared_->mutexes.size()));
                return std::nullopt;
            }
            case abi::Rt::mutex_lock: {
                const auto h = as_u32(pop());
                if (auto* m = mutex_for(h); m != nullptr) {
                    if (!m->try_lock()) {
                        if (has_other_runnable()) {
                            push(static_cast<std::uint64_t>(h));
                            ctx_.yield_requested = true;
                            return std::nullopt;
                        }
                        m->lock();  // 没有其它执行体可让：只能阻塞等待
                    }
                }
                return std::nullopt;
            }
            case abi::Rt::mutex_unlock: {
                if (auto* m = mutex_for(as_u32(pop())); m != nullptr) m->unlock();
                return std::nullopt;
            }
            case abi::Rt::thread_begin: {
                // §6.3：未标 shared 的全局在进入新执行体时重置为初值，退出时恢复。
                std::vector<std::uint64_t> saved = globals_;
                for (std::size_t i = 0; i < globals_.size(); ++i) {
                    if (i < shared_->shared_global.size() && shared_->shared_global[i]) continue;
                    if (i < module_->globals.size()) globals_[i] = module_->globals[i].init;
                }
                ctx_.thread_globals.push_back(std::move(saved));
                push(ctx_.thread_globals.size());
                return std::nullopt;
            }
            case abi::Rt::thread_end: {
                const auto token = as_u32(pop());
                if (token == 0 || token != ctx_.thread_globals.size()) return std::nullopt;
                const auto& saved = ctx_.thread_globals.back();
                for (std::size_t i = 0; i < globals_.size() && i < saved.size(); ++i) {
                    if (i < shared_->shared_global.size() && shared_->shared_global[i]) continue;
                    globals_[i] = saved[i];
                }
                ctx_.thread_globals.pop_back();
                return std::nullopt;
            }
            case abi::Rt::cv_wait: {
                const auto ready = as_u32(pop());
                const auto cv = as_u32(pop());
                if (ready != 0) return std::nullopt;
                // F4：**先看有没有别的可运行执行体**——有就让出（参数压回栈，call 指令
                // 回退重放）。前提是等待者已经释放了 unique_lock（FEAT-F4-LOCK-001），
                // 否则会「持锁让出 → 唤醒方抢不到锁」而死锁。
                if (has_other_runnable()) {
                    push(static_cast<std::uint64_t>(cv));
                    push(0);
                    ctx_.yield_requested = true;
                    return std::nullopt;
                }
                if (shared_->workers_active.load(std::memory_order_acquire) > 0 ||
                    shared_->threads_pending.load(std::memory_order_acquire) > 0) {
                    shared_->blocked_host_waits.fetch_add(1, std::memory_order_relaxed);
                    cv_sem_of(cv)->acquire();
                    return std::nullopt;
                }
                if (has_other_runnable()) {
                    push(static_cast<std::uint64_t>(cv));
                    push(0);
                    ctx_.yield_requested = true;
                    return std::nullopt;
                }
                return failure(ErrCode::rt_trap, SourcePos{},
                               "condition_variable::wait 的谓词为假，但当前执行体没有"
                               "其它可运行线程（无法挂起）");
            }
            case abi::Rt::cv_notify: {
                const auto cv = as_u32(pop());
                cv_sem_of(cv)->release();
                return std::nullopt;
            }
            case abi::Rt::chan_new: {
                const auto cap = as_i32(pop());
                if (cap < 0) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   "chan<T>(cap) 的容量不能为负");
                }
                shared_->chans.push_back(ChanObj{});
                auto& cnew = shared_->chans.back();
                cnew.data_sem = std::make_shared<std::counting_semaphore<1000000>>(0);
                cnew.space_sem = std::make_shared<std::counting_semaphore<1000000>>(0);
                cnew.cap = static_cast<std::size_t>(cap);
                // §22.1 第三本账：通道缓冲（cap × 8，deque 实际节点开销不可见，
                // 按容量估算）**加上**宿主对象（ChanObj + 两个信号量）。
                note_runtime_alloc(static_cast<std::uint64_t>(cap) * abi::kChanElemBytes +
                                   kChanHostBytes);
                push(shared_->chans.size());  // 句柄 = 1 起的下标
                return std::nullopt;
            }
            case abi::Rt::chan_send: {
                const auto v = as_i64(pop());
                const auto h = as_u32(pop());
                while (true) {
                    shared_->lock_chan();
                    auto* c = chan_of(h);
                    if (c == nullptr) {
                        shared_->unlock_chan();
                        return failure(ErrCode::rt_trap, SourcePos{},
                                       std::format("无效的通道句柄 {}", h));
                    }
                    if (c->closed) {
                        shared_->unlock_chan();
                        return failure(ErrCode::rt_trap, SourcePos{},
                                       "向已关闭的通道发送（§6.3：关闭是单向的）");
                    }
                    if (c->timer) {
                        shared_->unlock_chan();
                        return failure(ErrCode::rt_trap, SourcePos{},
                                       "std::after 返回的是只读定时通道，不能发送");
                    }
                    if (c->cap == 0) {
                        if (!c->slot_ready) {
                            c->slot = v;
                            c->slot_ready = true;
                            shared_->unlock_chan();
                            c->data_sem->release();
                            // 等接收方取走；close 也会唤醒（此时发送视为完成/丢弃）。
                            c->space_sem->acquire();
                            return std::nullopt;
                        }
                        shared_->unlock_chan();
                        c->space_sem->acquire();
                        continue;
                    }
                    if (c->buf.size() < c->cap) {
                        c->buf.push_back(v);
                        shared_->unlock_chan();
                        c->data_sem->release();
                        return std::nullopt;
                    }
                    shared_->unlock_chan();
                    if (has_other_runnable()) {
                        push(h);
                        push(static_cast<std::uint64_t>(v));
                        ctx_.yield_requested = true;
                        return std::nullopt;
                    }
                    if (shared_->workers_active.load(std::memory_order_acquire) > 0 ||
                        shared_->threads_pending.load(std::memory_order_acquire) > 0 ||
                        shared_->handoff_pending.load(std::memory_order_acquire) > 0) {
                        shared_->blocked_host_waits.fetch_add(1, std::memory_order_relaxed);
                        c->space_sem->acquire();
                        continue;
                    }
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   std::format("通道已满（cap={}）且没有可运行执行体："
                                               "无法挂起发送方（§6.3）",
                                               c->cap));
                }
            }
            case abi::Rt::chan_recv: {
                const auto h = as_u32(pop());
                while (true) {
                    shared_->lock_chan();
                    auto* c = chan_of(h);
                    if (c == nullptr) {
                        shared_->unlock_chan();
                        return failure(ErrCode::rt_trap, SourcePos{},
                                       std::format("无效的通道句柄 {}", h));
                    }
                    if (!c->buf.empty()) {
                        const auto v = static_cast<std::uint64_t>(c->buf.front());
                        c->buf.pop_front();
                        shared_->unlock_chan();
                        c->space_sem->release();
                        push(v);
                        return std::nullopt;
                    }
                    if (c->cap == 0 && c->slot_ready) {
                        const auto v = static_cast<std::uint64_t>(c->slot);
                        c->slot_ready = false;
                        shared_->unlock_chan();
                        c->space_sem->release(1024);  // 唤醒所有等待的发送方
                        push(v);
                        return std::nullopt;
                    }
                    if (c->closed) {
                        shared_->unlock_chan();
                        push(0);
                        return std::nullopt;
                    }
                    shared_->unlock_chan();
                    if (c->timer) {
                        wait_timer(*c);
                        c->closed = true;
                        push(0);
                        return std::nullopt;
                    }
                    if (has_other_runnable()) {
                        push(static_cast<std::uint64_t>(h));
                        ctx_.yield_requested = true;
                        return std::nullopt;
                    }
                    if (shared_->workers_active.load(std::memory_order_acquire) > 0 ||
                        shared_->threads_pending.load(std::memory_order_acquire) > 0 ||
                        shared_->handoff_pending.load(std::memory_order_acquire) > 0) {
                        // 与 chan_send 对齐：这条路径阻塞的是宿主线程，计数要记上。
                        shared_->blocked_host_waits.fetch_add(1, std::memory_order_relaxed);
                        c->data_sem->acquire();
                        continue;
                    }
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   "通道为空且未关闭：v0.3 无法挂起接收方"
                                   "（生产者是否忘了 ch.close()？§15.4）");
                }
            }
            case abi::Rt::chan_close: {
                const auto h = as_u32(pop());
                shared_->lock_chan();
                if (auto* c = chan_of(h); c != nullptr) {
                    c->closed = true;
                    c->data_sem->release(1024);
                    c->space_sem->release(1024);
                }
                shared_->unlock_chan();
                return std::nullopt;
            }
            case abi::Rt::chan_len: {
                const auto* c = chan_of(as_u32(pop()));
                push(c == nullptr ? 0u : static_cast<std::uint64_t>(c->buf.size()));
                return std::nullopt;
            }
            case abi::Rt::chan_cap: {
                const auto* c = chan_of(as_u32(pop()));
                push(c == nullptr ? 0u : static_cast<std::uint64_t>(c->cap));
                return std::nullopt;
            }
            case abi::Rt::chan_ready: {
                const auto h = as_u32(pop());
                auto* c = chan_of(h);
                if (c != nullptr && c->timer) {
                    wait_timer(*c);
                    push(1u);
                    return std::nullopt;
                }
                push((c != nullptr && (!c->buf.empty() || c->closed)) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::chan_writable: {
                const auto* c = chan_of(as_u32(pop()));
                push((c != nullptr && !c->timer && !c->closed && c->buf.size() < c->cap) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::chan_done: {
                const auto* c = chan_of(as_u32(pop()));
                if (c != nullptr && c->timer) {
                    push((c->closed || now_ms() >= c->deadline_ms) ? 1u : 0u);
                    return std::nullopt;
                }
                push((c != nullptr && c->closed && c->buf.empty()) ? 1u : 0u);
                return std::nullopt;
            }
            case abi::Rt::timer_after: {
                const auto ms = as_i32(pop());
                shared_->chans.push_back(ChanObj{});
                auto& c = shared_->chans.back();
                c.data_sem = std::make_shared<std::counting_semaphore<1000000>>(0);
                c.space_sem = std::make_shared<std::counting_semaphore<1000000>>(0);
                c.cap = 1;
                c.timer = true;
                c.deadline_ms = now_ms() + (ms > 0 ? ms : 0);
                // §22.1 第三本账：定时通道同样占一份宿主通道对象（无缓冲，cap 只是语义）。
                note_runtime_alloc(kChanHostBytes);
                push(shared_->chans.size());  // 句柄 = 1 起的下标
                return std::nullopt;
            }
        }
    }
    return failure(ErrCode::rt_missing_import, SourcePos{},
                   std::format("未知导入 '{}.{}'", imp.module, imp.name));
}

// ---------------------------------------------------------------------------
// 异常（§23.4）
// ---------------------------------------------------------------------------

auto Vm::match_catch(const wasm::CatchTable& table, std::uint32_t tag) const
    -> const wasm::CatchClause* {
    for (const auto& c : table.clauses) {
        switch (c.kind) {
            case wasm::CatchClause::Kind::catch_:
            case wasm::CatchClause::Kind::catch_ref:
                if (c.tag == tag) return &c;
                break;
            case wasm::CatchClause::Kind::catch_all:
            case wasm::CatchClause::Kind::catch_all_ref:
                return &c;  // 兜底子句：任何 tag 都接
        }
    }
    return nullptr;
}

auto Vm::do_throw(std::uint32_t tag, std::uint64_t payload, std::uint32_t reuse_ref) -> bool {
    // 异常对象进表，exnref = 下标 + 1（重抛复用原引用，保证身份不变）
    std::uint64_t exn_ref = reuse_ref;
    if (exn_ref == 0) {
        ctx_.exns.push_back(ExnObject{tag, payload});
        exn_ref = ctx_.exns.size();
    }

    for (auto hi = ctx_.handlers.size(); hi > 0; --hi) {
        // 注意：下面会 resize(ctx_.handlers)，必须先**拷贝** handler，不能留引用（悬垂后
        // frame_index 会读到已析构元素，ASan 下表现为 ctx_.frames 的 container-overflow）。
        const auto h = ctx_.handlers[hi - 1];
        const auto* hit = match_catch(*h.table, tag);
        if (hit == nullptr) continue;

        // 这个 try_table 已经交棒给 catch 代码，本身不再保护；
        // 它之上的 handler（更内层的）随展开一起消失。
        ctx_.handlers.resize(hi - 1);

        // 跨帧回退：异常穿过的帧的局部、标签、操作数栈全部丢弃。
        ctx_.frames.resize(h.frame_index + 1);
        ctx_.locals.resize(h.local_size);
        ctx_.local_tags.resize(h.local_size);
        ctx_.ctrls.resize(h.ctrl_depth);
        ctx_.stack.resize(h.stack_size);
        ctx_.stack_tags.resize(h.stack_size);

        if (hit->label_depth >= ctx_.ctrls.size()) {
            ctx_.trap = Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                               "catch 的标签深度越界"};
            return false;
        }
        const auto idx = ctx_.ctrls.size() - 1 - hit->label_depth;
        const auto height = ctx_.ctrls[idx].height;
        const auto jump = ctx_.ctrls[idx].info->jump_pc;

        ctx_.stack.resize(height);
        ctx_.stack_tags.resize(height);
        switch (hit->kind) {
            case wasm::CatchClause::Kind::catch_: push(payload, true); break;
            case wasm::CatchClause::Kind::catch_ref:
                push(payload, true);
                push(exn_ref, false);
                break;
            case wasm::CatchClause::Kind::catch_all: break;
            case wasm::CatchClause::Kind::catch_all_ref: push(exn_ref, false); break;
        }
        ctx_.ctrls.resize(idx);
        ctx_.frames.back().pc = jump;
        return true;
    }

    // 无人捕获：按 §23.3-5 报一条干净诊断（调用方据此以退出码 70 结束）
    ctx_.trap = Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                       std::format("未捕获的异常（tag #{}），异常穿出了入口函数", tag)};
    return false;
}

// ---------------------------------------------------------------------------
// 解释循环
// ---------------------------------------------------------------------------

auto Vm::exec(std::uint32_t entry, std::span<const std::uint64_t> args, RunOptions& opt,
              bool ctx_ready) -> Result<std::uint64_t> {
    const auto imported = module_->imported_func_count();

    if (!ctx_ready) {
    ctx_.stack.clear();
    ctx_.stack_tags.clear();
    ctx_.locals.clear();
    ctx_.local_tags.clear();
    ctx_.ctrls.clear();
    ctx_.frames.clear();
    ctx_.handlers.clear();
    ctx_.exns.clear();
    ctx_.trap.reset();
    // §9.4：上一轮若在宿主异常展开中途收场，标记位不能留给下一次执行。
    host_raised_ = false;
    stats_ = {};
    gc_tick_ = 0;
    // 上一轮若以 trap 收场，名下未完成的 static 初始化已在收口处回滚；这里再清一次
    // 记录，保证复用的 Vm 不会把旧记录当成"正在初始化"（递归检测会误报）。
    ctx_.static_inits.clear();
    }  // !ctx_ready
    // 上一次运行残留的 finalizer 队列不能跨入口：它们指向的对象可能已经被释放。
    // **F4 迁移**：`ctx_ready == true`（接手别的执行体）时不能做这一步——
    // `gc_jobs` 是 `SharedState` 级的，清空会丢掉主执行体正在排队的 finalizer。
    if (!ctx_ready) {
        gc_join();  // 先把上一轮异步标记收干净，再重置队列/状态
    }
    // 每个 `Vm` 自己注册/注销：worker 的 Vm 与主执行体的 Vm 是不同实例，注册表按实例记录。
    struct VmScope {
        SharedState* shared;
        Vm* vm;
        ~VmScope() {
            // 先宣告"我要走了"：STW 可能还持有包含本 Vm 的快照，不能让它扫一个正在销毁的对象。
            if (vm->gc_thread_ != nullptr) {
                vm->gc_thread_->leaving.store(true, std::memory_order_release);
            }
            while (shared->gc_stw_owner.load(std::memory_order_acquire)) {
                std::this_thread::yield();  // 等本轮快照结束（STW 最多 200ms 超时）
            }
            shared->unregister_vm(vm);
        }
    } vm_scope{shared_.get(), this};
    shared_->register_vm(this);
    if (!ctx_ready) {
        std::lock_guard lk(shared_->gc_mu);
        shared_->gc_jobs.clear();
        shared_->gc_jobs_pending.store(0, std::memory_order_release);
        gc_thread_->goal_bytes = opt.gc_goal_bytes;
    }
    ctx_.finalizer_active = false;
    ctx_.host_callback_base = kNoCallback;
    ctx_.pending_callbacks.clear();
    ctx_.thread_globals.clear();
    // 通道句柄只在一次运行内有效：跨运行残留的句柄表会让旧句柄意外命中新通道。
    // 通道表属于 SharedState，不随某个执行体的 run 清空（worker 共享）。

    if (!ctx_ready) {
    const auto& entry_fn = module_->funcs[entry - imported];
    ctx_.locals.assign(entry_fn.total_locals(), 0);
    ctx_.local_tags.assign(entry_fn.total_locals(), 0);
    for (std::size_t i = 0; i < args.size() && i < ctx_.locals.size(); ++i) ctx_.locals[i] = args[i];
    ctx_.frames.push_back(Frame{&entry_fn, 0, 0, 0, 0});
    push_func_label(ctx_.ctrls, entry_fn, 0);
    stats_.max_frames = 1;
    }  // !ctx_ready：已有的 frames/locals 保持原样

    auto result = std::uint64_t{0};
    if (!ctx_ready) {
    // §22.1 第三本账：上一轮的执行体队列要销毁，它们的栈字节先从当前占用扣回。
    for (auto& up : fibers_) {
        if (up) release_fiber_stack(*up);
    }
    fibers_.clear();
    {
        FiberState main_fiber{};
        main_fiber.id = next_fiber_id_++;
        main_fiber.worker_id = 0;
        fibers_.push_back(std::make_unique<FiberState>(std::move(main_fiber)));
    }
    current_fiber_ = 0;
    }  // !ctx_ready：接手别人的执行体时不能清空队列
    // §22.1 第三本账：主执行体（或接手的执行体）已就绪，把活动 `ctx_` 的栈容量
    // 记入账（`ctx_ready` 时 resume_fiber 已把字节转过来，这里通常只差增量）。
    account_ctx_stack();
    main_finished_ = false;
    main_result_ = 0;
    quantum_left_ = quantum_;
    base_globals_ = globals_;
    if (shared_->shared_values.size() != globals_.size()) {
        shared_->shared_values = globals_;
    }

    auto trap_now = [this](ErrCode code, std::string msg) {
        ctx_.trap = Diagnostic{code, SourcePos{}, Span{0, 0}, std::move(msg)};
    };

    // —— 尾调用（tail-call 提案，§3.3.2.7）：**替换当前帧**，帧栈不增长 ——
    //
    // `return_call` 的语义 = 调用 + 立即 return；但如果按"call 之后再 return"实现，
    // 被调帧会压在当前帧之上，尾递归的帧数仍随深度线性增长（压力用例必然撞
    // `max_frames`）。规范允许实现直接复用调用者的帧，这里就是这么做：
    //   ① 栈顶 nparams 个值 = 被调函数的实参，先搬进**当前帧的 locals 区**
    //      （两块缓冲独立，搬完才能裁剪，否则会被新帧的 locals 覆盖）；
    //   ② 把操作数栈 / 局部区 / 控制栈裁回当前帧的三个基址，弹出当前帧；
    //   ③ 以**同样的基址**压入被调帧 → frames.size() 不变，尾递归恒定 1 帧。
    // 被调函数的结果类型由校验器保证与当前函数一致，所以结果会原样落回调用者。
    auto tail_enter = [this, &trap_now](const wasm::Func& callee) {
        auto& top = ctx_.frames.back();
        const auto nparams = callee.type.params.size();
        const auto stack_base = top.stack_base;
        const auto local_base = top.local_base;
        const auto ctrl_base = top.ctrl_base;
        if (nparams > ctx_.stack.size() || ctx_.stack.size() - nparams < stack_base) {
            trap_now(ErrCode::rt_trap, "尾调用的实参不足");
            return;
        }
        const auto args_at = ctx_.stack.size() - nparams;
        // ① 先扩充/裁剪 locals 到被调函数的局部空间，再搬运实参（栈尚未动）。
        ctx_.locals.resize(local_base + callee.total_locals(), 0);
        ctx_.local_tags.resize(local_base + callee.total_locals(), 0);
        for (std::size_t k = 0; k < nparams; ++k) {
            ctx_.locals[local_base + k] = ctx_.stack[args_at + k];
            ctx_.local_tags[local_base + k] = ctx_.stack_tags[args_at + k];
        }
        // ② 当前帧的 try_table 保护随帧一起消失（与 finish_frame 的正常返回一致）。
        while (!ctx_.handlers.empty() &&
               ctx_.handlers.back().frame_index + 1 == ctx_.frames.size()) {
            ctx_.handlers.pop_back();
        }
        ctx_.stack.resize(stack_base);
        ctx_.stack_tags.resize(stack_base);
        ctx_.ctrls.resize(ctrl_base);
        ctx_.frames.pop_back();
        // ③ 同一深度上换成被调帧：基址全部沿用，帧栈规模不变。
        ctx_.frames.push_back(Frame{&callee, 0, local_base, ctrl_base, stack_base});
        push_func_label(ctx_.ctrls, callee, stack_base);
    };

    while (true) {
        if (ctx_.frames.empty()) {
            if (current_fiber_ == 0 && !main_finished_) {
                main_result_ = result;
                main_finished_ = true;
            }
            if (!switch_to_runnable()) break;
            continue;
        }
        if (quantum_left_ > 0) --quantum_left_;
        if (quantum_left_ == 0 && fibers_.size() > 1 && switch_to_runnable()) continue;
        // 安全点（§5.1）：刚被判定不可达的托管对象的 finalizer 在这里执行。
        // 用"压一个普通调用帧"的方式跑，而不是重入 exec —— 解释器的状态只有一套，
        // 重入会让外层 exec 持有的 ctx_.frames 引用失效（曾经在别处踩过同样的坑）。
        // GC 事件纪元快路径：常态只读一个 relaxed 原子（只读缓存行，各核各持副本），
        // stop 请求 / deferred / finalizer 入队都会推进纪元，届时才进完整安全点。
        // **必须每指令检查**：批量化会让 finalizer 在程序退出前得不到执行
        // （2026-11-27 实测：docs 的 @managed 环示例因此丢掉两行 finalize 输出）。
        const auto gc_epoch_now = shared_->gc_epoch.load(std::memory_order_relaxed);
        if (gc_epoch_now != gc_seen_epoch_ || ctx_.finalizer_active) {
            gc_seen_epoch_ = gc_epoch_now;
            gc_poll_stop();
            gc_safe_point();
        }
        if (ctx_.frames.empty()) break;
        if (ctx_.host_callback_base == kNoCallback && !ctx_.pending_callbacks.empty()) {
            start_host_callback();
        }
        // 每 32 条指令批量做两件**每 Vm 私有**的事：发布 mutator 进度、检查标记相位
        // （assist）。这两个原子都在本 Vm 自己的缓存行上，且都不影响停车/终结的及时性，
        // 批量做可少两条每指令访问（2026-11-27）。
        if ((++gc_tick_ & 31u) == 0) {
            // 标记期：把攒下的 SATB 条目发布出去（低频、批量）。
            if (!gc_thread_->satb_local.empty()) flush_satb();
            gc_thread_->steps.fetch_add(32, std::memory_order_relaxed);
            // 标记期的安全点 assist：mutator 顺带分摊对象（§5.2）。
            if (gc_thread_->phase.load(std::memory_order_relaxed) == 1) gc_assist(0);
            // §6.9 取消检查点（N = 32 条指令）：只看本线程的取消标志。
            // 复用上面这个"每 32 条指令"的 GC 批量点，**不新增每指令开销**（本块之外
            // 没有任何取消相关指令）。取 N=32 的理由：解释器每条指令本来就要读一次
            // GC 纪元，32 条指令 ≈ 亚微秒级的取消延迟，远低于"有限时间内结束"的
            // 任何判据；检查成本被既有的批量分支摊掉（实测见交付报告 / bench）。
            // 取消是协作式的：置 `E_RT_0408` 后走与其它 trap 相同的收尾路径，
            // 与其它 trap 相同的收尾路径，`run()/invoke()` 返回 ErrCode::rt_thread_cancelled。
            if (flags_ != nullptr && flags_->cancel.load(std::memory_order_relaxed)) {
                trap_now(ErrCode::rt_thread_cancelled,
                         "线程已被协作式取消（取消检查点：每 32 条指令）");
                break;
            }
        }
        auto& fr = ctx_.frames.back();

        if (fr.pc >= fr.fn->code.size()) {
            trap_now(ErrCode::rt_trap, "pc 超出函数体范围（缺少 end）");
            break;
        }
        if (++stats_.steps > opt.max_steps) {
            trap_now(ErrCode::rt_trap, std::format("指令预算耗尽（上限 {} 步）", opt.max_steps));
            break;
        }
        // 正常走出 try_table：它的 end 属于它自己（try_table 不占标签栈），
        // 必须在这里消费掉，否则 end 会误弹外层 block。
        while (!ctx_.handlers.empty() && ctx_.handlers.back().frame_index + 1 == ctx_.frames.size() &&
               ctx_.handlers.back().end_pc == fr.pc) {
            ctx_.handlers.pop_back();
            ++fr.pc;
        }
        if (fr.pc >= fr.fn->code.size()) {
            trap_now(ErrCode::rt_trap, "pc 超出函数体范围（缺少 end）");
            break;
        }

        // F4-b2e：抢占式安全点——协作量子每 1024 条指令检查一次，纯计算循环
        // （没有通道/锁/join）也能被调度器打断。让出时 pc 不动，恢复后重放本条指令。
        if ((++quantum_tick_ & 1023u) == 0 && has_other_runnable()) {
            if (switch_to_runnable()) continue;
        }

        const auto ins = fr.fn->code[fr.pc];
        const auto& consts = fr.fn->consts;

        // 常用取值助手（均假设校验已通过）
        const auto pop_u32 = [this] { return as_u32(pop()); };
        const auto pop_i32 = [this] { return as_i32(pop()); };
        const auto pop_f32 = [this] { return f32_of_bits(pop()); };
        const auto pop_f64 = [this] { return f64_of_bits(pop()); };

        // 跳到 ctrl 栈第 idx 层：把操作数栈收敛成"帧高 + 该结构的结果"，再落到 target。
        // 结果个数可能 >1（函数体的隐式 label：arity = 函数结果个数），因此按分量搬运，
        // 不能只保留栈顶一个值。源区间 [size-arity, size) 在目标区间 [height, height+arity)
        // 右侧，正向拷贝安全。
        const auto branch_to = [&](std::size_t idx, std::uint32_t target) {
            if (idx >= ctx_.ctrls.size()) {
                // 校验已保证深度合法；这里兜底把"控制栈下溢"变成 trap 而不是越界访问。
                trap_now(ErrCode::rt_trap,
                         std::format("内部错误：br 目标控制帧下标 {} 越界（ctrls {}）", idx,
                                     ctx_.ctrls.size()));
                return;
            }
            const auto height = ctx_.ctrls[idx].height;
            const auto is_loop = ctx_.ctrls[idx].info->kind == wasm::CtrlInfo::Kind::loop;
            // 标签类型：loop 的标签是**参数**（跳到循环头会重新开始下一轮迭代），
            // 其余结构（block/if/else/函数体）的标签是**结果**。
            // 本实现不接受块参数（blocktype 只能编码 0/1 个结果），所以 loop 标签的
            // 元数恒为 0——`(loop (result i32) ... (br 0))` 里的 `br 0` 不携带任何值，
            // 校验器（label_types：loop ⇒ {nullptr, 0}）已经这么判，解释器必须一致，
            // 否则 labels.wast 的 loop1/loop2/loop4 会误报"br 目标缺少结果值"。
            // 注意：这不影响 loop 自身 `end` 处的栈高校验（那里仍按 info->arity 收结果）。
            const auto arity = is_loop ? std::uint32_t{0} : ctx_.ctrls[idx].info->arity;
            const auto size = ctx_.stack.size();
            if (size < static_cast<std::size_t>(height) + arity) {
                const auto have = size > height ? size - height : std::size_t{0};
                trap_now(ErrCode::rt_trap,
                         std::format("br 目标缺少结果值（需要 {} 个，栈上只有 {}）", arity, have));
                return;
            }
            for (std::uint32_t k = 0; k < arity; ++k) {
                const auto src = size - arity + k;
                ctx_.stack[height + k] = ctx_.stack[src];
                ctx_.stack_tags[height + k] = ctx_.stack_tags[src];
            }
            ctx_.stack.resize(static_cast<std::size_t>(height) + arity);
            ctx_.stack_tags.resize(static_cast<std::size_t>(height) + arity);
            ctx_.ctrls.resize(is_loop ? idx + 1 : idx);
            fr.pc = target;
        };

        // 执行 br：按标签深度恢复栈并跳到预解析落点。
        // 参数化是为了让超指令（cmp+br_if）复用同一段语义，避免两份实现漂移。
        const auto do_br_to = [&](std::uint32_t depth, std::uint32_t target) {
            // 本帧的标签层数（含函数体的隐式 label）。ctrls 下溢时按 0 处理，
            // 避免无符号回绕把越界深度算成合法（随后 branch_to 的兜底也会 trap）。
            const auto levels = ctx_.ctrls.size() > fr.ctrl_base
                                    ? ctx_.ctrls.size() - static_cast<std::size_t>(fr.ctrl_base)
                                    : std::size_t{0};
            if (depth >= levels) {
                trap_now(ErrCode::rt_trap, std::format("br 标签深度 {} 越界", depth));
                return;
            }
            branch_to(ctx_.ctrls.size() - 1 - depth, target);
        };
        const auto do_br = [&] { do_br_to(ins.b, ins.a); };

        // —— 超指令的公共收尾（§19.5）——
        // 逐条执行时，两条指令之间还会经过"主循环尾部 + 循环头部"这两处检查；融合后
        // 必须在两条之间原样重放它们，才能保证可观测行为（trap、预算、peak_stack）不变：
        //  * mid_pair()  = 循环尾部的 max_stack_values + stats_.peak_stack
        //  * next_step() = 循环头部的指令预算（计第二条指令；超预算则第二条不执行）
        const auto mid_pair = [&]() -> bool {
            if (ctx_.stack.size() > opt.max_stack_values) {
                trap_now(ErrCode::rt_stack_overflow,
                         std::format("操作数栈超过上限 {} 个值", opt.max_stack_values));
                return false;
            }
            stats_.peak_stack =
                std::max(stats_.peak_stack, static_cast<std::uint32_t>(ctx_.stack.size()));
            return true;
        };
        // 超指令里第一条的值被第二条直接消费掉时（例如 get+cmp），栈上其实没有那一次
        // push；用"若逐条执行此刻应有的深度"喂给同一套检查，行为才完全一致。
        const auto mid_pair_at = [&](std::size_t height_after_first) -> bool {
            if (height_after_first > opt.max_stack_values) {
                trap_now(ErrCode::rt_stack_overflow,
                         std::format("操作数栈超过上限 {} 个值", opt.max_stack_values));
                return false;
            }
            stats_.peak_stack = std::max(stats_.peak_stack,
                                         static_cast<std::uint32_t>(height_after_first));
            return true;
        };
        const auto next_step = [&]() -> bool {
            if (++stats_.steps > opt.max_steps) {
                trap_now(ErrCode::rt_trap,
                         std::format("指令预算耗尽（上限 {} 步）", opt.max_steps));
                return false;
            }
            return true;
        };
        // 局部变量槽定位（保留与单条 local.get/local.set 相同的越界 trap）。
        constexpr auto no_slot = 0xFFFF'FFFFu;
        const auto slot_of = [&](std::uint32_t a) -> std::uint32_t {
            const auto idx = fr.local_base + a;
            if (idx >= ctx_.locals.size()) {
                trap_now(ErrCode::rt_trap, std::format("局部变量索引 {} 越界", a));
                return no_slot;
            }
            return idx;
        };

        switch (ins.op) {
            case wasm::Op::unreachable:
                trap_now(ErrCode::rt_trap, "执行到 unreachable");
                break;

            case wasm::Op::nop:
                ++fr.pc;
                break;

            // —— 控制结构 ——
            case wasm::Op::block:
            case wasm::Op::loop: {
                ctx_.ctrls.push_back(
                    CtrlFrame{&fr.fn->ctrl[ins.a], static_cast<std::uint32_t>(ctx_.stack.size())});
                ++fr.pc;
                break;
            }
            case wasm::Op::if_: {
                const auto cond = pop_u32();
                const auto& ci = fr.fn->ctrl[ins.a];
                ctx_.ctrls.push_back(CtrlFrame{&ci, static_cast<std::uint32_t>(ctx_.stack.size())});
                if (cond != 0) {
                    ++fr.pc;
                } else {
                    // 有 else → 落到 else 体的第一条指令（跳过 else 标记本身）
                    // 无 else → 直接落到 end（由 end 弹帧）
                    fr.pc = ci.else_pc != 0 ? ci.else_pc + 1 : ci.end_pc;
                }
                break;
            }
            case wasm::Op::else_:
                ctx_.ctrls.pop_back();
                fr.pc = ins.a + 1;  // ins.a 已回填为该 if 的 end_pc
                break;
            case wasm::Op::end: {
                // 函数体的隐式 label 也占一层 ctrl 帧：比它更深的才是块/loop/if 的 end。
                // 落到这里时若只剩函数 label（== ctrl_base+1），或分支到函数 label 时
                // 已把它弹掉（== ctrl_base），这条 end 就是函数体结束。
                const auto func_label_depth = fr.fn->ctrl.empty() ? std::size_t{0} : std::size_t{1};
                if (ctx_.ctrls.size() > fr.ctrl_base + func_label_depth) {
                    ctx_.ctrls.pop_back();
                    ++fr.pc;
                } else {
                    (void)finish_frame(result);
                }
                break;
            }
            case wasm::Op::br:
                do_br();
                break;
            case wasm::Op::br_if: {
                const auto cond = pop_u32();
                if (cond != 0) {
                    do_br();
                } else {
                    ++fr.pc;
                }
                break;
            }
            case wasm::Op::return_:
                (void)finish_frame(result);
                break;

            // —— 异常（§23.4）——
            case wasm::Op::try_table: {
                if (ins.a >= fr.fn->catches.size()) {
                    trap_now(ErrCode::rt_trap, "catch 表索引越界");
                    break;
                }
                const auto& table = fr.fn->catches[ins.a];
                ctx_.handlers.push_back(Handler{&table,
                                            static_cast<std::uint32_t>(ctx_.frames.size() - 1),
                                            static_cast<std::uint32_t>(ctx_.ctrls.size()),
                                            static_cast<std::uint32_t>(ctx_.locals.size()),
                                            static_cast<std::uint32_t>(ctx_.stack.size()),
                                            table.end_pc});
                ++fr.pc;
                break;
            }
            case wasm::Op::throw_: {
                if (ins.a >= module_->tags.size()) {
                    trap_now(ErrCode::rt_trap, std::format("throw 的 tag {} 越界", ins.a));
                    break;
                }
                const auto payload = pop();
                if (!do_throw(ins.a, payload)) break;  // ctx_.trap 已设
                continue;                              // 帧/标签已回退，重取 fr
            }
            case wasm::Op::throw_ref: {
                const auto ref = as_u32(pop());
                if (ref == 0 || ref > ctx_.exns.size()) {
                    trap_now(ErrCode::rt_trap, "throw_ref 的 exnref 无效");
                    break;
                }
                const auto exn = ctx_.exns[ref - 1];
                if (!do_throw(exn.tag, exn.payload, ref)) break;
                continue;
            }

            // —— 调用 ——
            case wasm::Op::call: {
                const auto target = ins.a;
                const auto total = imported + static_cast<std::uint32_t>(module_->funcs.size());
                if (target >= total) {
                    trap_now(ErrCode::rt_trap,
                             std::format("call 目标索引 {} 超出函数空间 {}", target, total));
                    break;
                }
                ++fr.pc;  // 返回点
                if (target < imported) {
                    if (auto st = invoke_host(target)) ctx_.trap = *st;
                    // §9.4：宿主异常已交给脚本 catch —— do_throw 回退了帧/标签/操作数栈，
                    // `fr` 已悬垂，必须 `continue` 让循环重新取当前帧。
                    if (host_raised_) {
                        host_raised_ = false;
                        continue;
                    }
                    if (ctx_.trap) break;  // 无人捕获（诊断已写）或分配失败
                    if (ctx_.yield_requested) {
                        ctx_.yield_requested = false;
                        --fr.pc;
                        if (switch_to_runnable()) {
                            shared_->context_switches.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                        ++fr.pc;
                    }
                    break;
                }
                const auto& callee = module_->funcs[target - imported];
                const auto nparams = callee.type.params.size();
                if (ctx_.stack.size() < nparams) {
                    trap_now(ErrCode::rt_trap, "call 实参不足");
                    break;
                }
                if (ctx_.frames.size() >= opt.max_frames) {
                    trap_now(ErrCode::rt_stack_overflow,
                             std::format("调用栈深度超过上限 {}（疑似无限递归）", opt.max_frames));
                    break;
                }

                const auto local_base = static_cast<std::uint32_t>(ctx_.locals.size());
                const auto stack_base = static_cast<std::uint32_t>(ctx_.stack.size() - nparams);
                const auto ctrl_base = static_cast<std::uint32_t>(ctx_.ctrls.size());

                ctx_.locals.resize(local_base + callee.total_locals(), 0);
                ctx_.local_tags.resize(local_base + callee.total_locals(), 0);
                for (std::size_t k = 0; k < nparams; ++k) {
                    ctx_.locals[local_base + k] = ctx_.stack[stack_base + k];
                    ctx_.local_tags[local_base + k] = ctx_.stack_tags[stack_base + k];
                }
                ctx_.stack.resize(stack_base);
                ctx_.stack_tags.resize(stack_base);

                ctx_.frames.push_back(Frame{&callee, 0, local_base, ctrl_base, stack_base});
                push_func_label(ctx_.ctrls, callee, stack_base);
                stats_.max_frames =
                    std::max(stats_.max_frames, static_cast<std::uint32_t>(ctx_.frames.size()));
                // fr 已失效，此分支结束即重新取 ctx_.frames.back()
                break;
            }
            case wasm::Op::call_indirect: {
                // 栈顶是表槽下标；其下是实参（§8 动态派发）
                const auto slot = as_u32(pop());
                if (ins.b >= module_->tables.size()) {
                    trap_now(ErrCode::rt_trap, std::format("表索引 {} 越界", ins.b));
                    break;
                }
                // 按指令里的 table index 选表（表 0 = vtable，表 1 = funcref）。
                const auto& slot_table = (ins.b == 0) ? table_funcs_ : funcref_funcs_;
                if (slot >= slot_table.size()) {
                    trap_now(ErrCode::rt_trap, std::format(
                                                  "call_indirect 表槽 {} 越界（表 {} 大小 {}）",
                                                  slot, ins.b, slot_table.size()));
                    break;
                }
                const auto target = slot_table[slot];
                const auto total = imported + static_cast<std::uint32_t>(module_->funcs.size());
                if (target >= total) {
                    trap_now(ErrCode::rt_trap,
                             std::format("call_indirect 表槽 {} 未初始化", slot));
                    break;
                }
                // 规范 §4.4.8：运行期类型必须与指令的类型索引一致
                if (ins.a >= module_->types.size() ||
                    !(module_->func_type(target) == module_->types[ins.a])) {
                    trap_now(ErrCode::rt_trap,
                             std::format("call_indirect 类型不匹配（表槽 {} → 函数 {}；"
                                         "指令类型 ${} = {}，实际 {}）",
                                         slot, target, ins.a,
                                         ins.a < module_->types.size()
                                             ? module_->types[ins.a].to_string()
                                             : std::string{"<越界>"},
                                         module_->func_type(target).to_string()));
                    break;
                }
                ++fr.pc;
                if (target < imported) {
                    if (auto st = invoke_host(target)) ctx_.trap = *st;
                    // §9.4：同 call 分支——宿主异常交给脚本 catch 后帧已被回退。
                    if (host_raised_) {
                        host_raised_ = false;
                        continue;
                    }
                    if (ctx_.trap) break;
                    if (ctx_.yield_requested) {
                        ctx_.yield_requested = false;
                        --fr.pc;
                        if (switch_to_runnable()) {
                            shared_->context_switches.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                        ++fr.pc;
                    }
                    break;
                }
                const auto& callee = module_->funcs[target - imported];
                const auto nparams = callee.type.params.size();
                if (ctx_.stack.size() < nparams) {
                    trap_now(ErrCode::rt_trap, "call_indirect 实参不足");
                    break;
                }
                if (ctx_.frames.size() >= opt.max_frames) {
                    trap_now(ErrCode::rt_stack_overflow,
                             std::format("调用栈深度超过上限 {}（疑似无限递归）", opt.max_frames));
                    break;
                }
                const auto local_base = static_cast<std::uint32_t>(ctx_.locals.size());
                const auto stack_base = static_cast<std::uint32_t>(ctx_.stack.size() - nparams);
                const auto ctrl_base = static_cast<std::uint32_t>(ctx_.ctrls.size());
                ctx_.locals.resize(local_base + callee.total_locals(), 0);
                ctx_.local_tags.resize(local_base + callee.total_locals(), 0);
                for (std::size_t k = 0; k < nparams; ++k) {
                    ctx_.locals[local_base + k] = ctx_.stack[stack_base + k];
                    ctx_.local_tags[local_base + k] = ctx_.stack_tags[stack_base + k];
                }
                ctx_.stack.resize(stack_base);
                ctx_.stack_tags.resize(stack_base);
                ctx_.frames.push_back(Frame{&callee, 0, local_base, ctrl_base, stack_base});
                push_func_label(ctx_.ctrls, callee, stack_base);
                stats_.max_frames =
                    std::max(stats_.max_frames, static_cast<std::uint32_t>(ctx_.frames.size()));
                break;
            }

            // —— 尾调用（tail-call 提案）——
            // 与 call/call_indirect 的区别只有一处：**不压新帧**，而是用被调帧替换当前帧
            // （tail_enter）；宿主导入没法"替换"成脚本帧，但它本身就是一次调用，
            // 于是"调用后立刻收掉当前帧"等价于尾调用，也不会多留一层。
            case wasm::Op::return_call: {
                const auto target = ins.a;
                const auto total = imported + static_cast<std::uint32_t>(module_->funcs.size());
                if (target >= total) {
                    trap_now(ErrCode::rt_trap,
                             std::format("return_call 目标索引 {} 超出函数空间 {}", target, total));
                    break;
                }
                if (target < imported) {
                    // 宿主导入：结果已在栈顶 ⇒ 直接收当前帧（= call + return，帧数不增）。
                    if (auto st = invoke_host(target)) ctx_.trap = *st;
                    if (host_raised_) {
                        host_raised_ = false;
                        continue;  // 帧已被 do_throw 回退，重取当前帧
                    }
                    if (ctx_.trap) break;
                    if (ctx_.yield_requested) {
                        ctx_.yield_requested = false;
                        // pc 未前进：让出后恢复会重放这条尾调用（与 call 分支同语义）。
                        if (switch_to_runnable()) {
                            shared_->context_switches.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    }
                    (void)finish_frame(result);
                    break;
                }
                tail_enter(module_->funcs[target - imported]);
                break;
            }
            case wasm::Op::return_call_indirect: {
                // 栈顶是表槽下标；其下是实参（与 call_indirect 相同）。
                const auto slot = as_u32(pop());
                if (ins.b >= module_->tables.size()) {
                    trap_now(ErrCode::rt_trap,
                             std::format("return_call_indirect 的表索引 {} 越界", ins.b));
                    break;
                }
                const auto& slot_table = (ins.b == 0) ? table_funcs_ : funcref_funcs_;
                if (slot >= slot_table.size()) {
                    trap_now(ErrCode::rt_trap,
                             std::format("return_call_indirect 表槽 {} 越界（表 {} 大小 {}）", slot,
                                         ins.b, slot_table.size()));
                    break;
                }
                const auto target = slot_table[slot];
                const auto total = imported + static_cast<std::uint32_t>(module_->funcs.size());
                if (target >= total) {
                    trap_now(ErrCode::rt_trap,
                             std::format("return_call_indirect 表槽 {} 未初始化", slot));
                    break;
                }
                if (ins.a >= module_->types.size() ||
                    !(module_->func_type(target) == module_->types[ins.a])) {
                    trap_now(ErrCode::rt_trap,
                             std::format("return_call_indirect 类型不匹配（表槽 {} → 函数 {}）", slot,
                                         target));
                    break;
                }
                if (target < imported) {
                    if (auto st = invoke_host(target)) ctx_.trap = *st;
                    if (host_raised_) {
                        host_raised_ = false;
                        continue;
                    }
                    if (ctx_.trap) break;
                    if (ctx_.yield_requested) {
                        ctx_.yield_requested = false;
                        if (switch_to_runnable()) {
                            shared_->context_switches.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    }
                    (void)finish_frame(result);
                    break;
                }
                tail_enter(module_->funcs[target - imported]);
                break;
            }

            // —— 局部/全局 ——
            case wasm::Op::local_get:
            case wasm::Op::local_set:
            case wasm::Op::local_tee: {
                const auto idx = fr.local_base + ins.a;
                if (idx >= ctx_.locals.size()) {
                    trap_now(ErrCode::rt_trap, std::format("局部变量索引 {} 越界", ins.a));
                    break;
                }
                if (ins.op == wasm::Op::local_get) {
                    push(ctx_.locals[idx], ctx_.local_tags[idx] != 0);
                } else {
                    const auto tag = ctx_.stack_tags.back();
                    const auto v = pop();
                    ctx_.locals[idx] = v;
                    ctx_.local_tags[idx] = tag;
                    if (ins.op == wasm::Op::local_tee) push(v, tag != 0);
                }
                ++fr.pc;
                break;
            }
            case wasm::Op::global_get:
            case wasm::Op::global_set: {
                if (ins.a >= globals_.size()) {
                    trap_now(ErrCode::rt_trap, std::format("全局变量索引 {} 越界", ins.a));
                    break;
                }
                if (ins.op == wasm::Op::global_get) {
                    const bool shared = ins.a < shared_->shared_global.size() && shared_->shared_global[ins.a];
                    bool handle = false;
                    for (auto gi : module_->gc_global_handles) {
                        if (gi == ins.a) {
                            handle = true;
                            break;
                        }
                    }
                    const auto v = shared
                                    ? std::atomic_ref<std::uint64_t>(shared_->shared_values[ins.a])
                                          .load(std::memory_order_relaxed)
                                    : globals_[ins.a];
                    push(v, handle);
                } else {
                    const auto v = pop();
                    if (ins.a < shared_->shared_global.size() && shared_->shared_global[ins.a]) {
                        std::atomic_ref<std::uint64_t>(shared_->shared_values[ins.a])
                            .store(v, std::memory_order_release);
                    } else {
                        globals_[ins.a] = v;
                    }
                }
                ++fr.pc;
                break;
            }

            // —— 常量 ——
            case wasm::Op::i32_const:
                push(zero_extend(static_cast<std::uint32_t>(consts.get_i32(ins.a))));
                ++fr.pc;
                break;
            case wasm::Op::i64_const:
                push(static_cast<std::uint64_t>(consts.get_i64(ins.a)));
                ++fr.pc;
                break;
            case wasm::Op::f32_const:
                // 位型直通：不经过 float 寄存器（sNaN 会被硬件 quiet）
                push(zero_extend(consts.get_f32_bits(ins.a)));
                ++fr.pc;
                break;
            case wasm::Op::f64_const:
                push(consts.get_f64_bits(ins.a));
                ++fr.pc;
                break;

            // —— 载入（Instr.a = offset）——
            case wasm::Op::i32_load: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 4);
                if (!ctx_.trap) push(zero_extend(static_cast<std::uint32_t>(v)));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_load: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 8);
                if (!ctx_.trap) push(v);
                ++fr.pc;
                break;
            }
            case wasm::Op::f32_load: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 4);
                if (!ctx_.trap) push(v);
                ++fr.pc;
                break;
            }
            case wasm::Op::f64_load: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 8);
                if (!ctx_.trap) push(v);
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_load8_s: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 1);
                if (!ctx_.trap) {
                    const auto s = static_cast<std::int32_t>(static_cast<std::int8_t>(v & 0xFF));
                    push(zero_extend(static_cast<std::uint32_t>(s)));
                }
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_load8_u: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 1);
                if (!ctx_.trap) push(zero_extend(static_cast<std::uint32_t>(v & 0xFF)));
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_load16_s: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 2);
                if (!ctx_.trap) {
                    const auto s = static_cast<std::int32_t>(static_cast<std::int16_t>(v & 0xFFFF));
                    push(zero_extend(static_cast<std::uint32_t>(s)));
                }
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_load16_u: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 2);
                if (!ctx_.trap) push(zero_extend(static_cast<std::uint32_t>(v & 0xFFFF)));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_load8_s: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 1);
                if (!ctx_.trap) push(static_cast<std::uint64_t>(static_cast<std::int64_t>(
                    static_cast<std::int8_t>(v & 0xFF))));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_load8_u: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 1);
                if (!ctx_.trap) push(v & 0xFF);
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_load16_s: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 2);
                if (!ctx_.trap) push(static_cast<std::uint64_t>(static_cast<std::int64_t>(
                    static_cast<std::int16_t>(v & 0xFFFF))));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_load16_u: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 2);
                if (!ctx_.trap) push(v & 0xFFFF);
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_load32_s: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 4);
                if (!ctx_.trap) push(static_cast<std::uint64_t>(static_cast<std::int64_t>(
                    static_cast<std::int32_t>(v & 0xFFFF'FFFFu))));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_load32_u: {
                const auto addr = pop_u32();
                const auto v = load_mem(addr, ins.a, 4);
                if (!ctx_.trap) push(v & 0xFFFF'FFFFu);
                ++fr.pc;
                break;
            }

            // —— 存储（先取值再取地址：栈上是 [addr, value]）——
            case wasm::Op::i32_store:
            case wasm::Op::i64_store:
            case wasm::Op::f32_store:
            case wasm::Op::f64_store: {
                const auto v = pop();
                const auto addr = pop_u32();
                const auto n = (ins.op == wasm::Op::i32_store || ins.op == wasm::Op::f32_store)
                                   ? 4u
                                   : 8u;
                store_mem(addr, ins.a, n, v);
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_store8:
            case wasm::Op::i32_store16:
            case wasm::Op::i64_store8:
            case wasm::Op::i64_store16:
            case wasm::Op::i64_store32: {
                const auto v = pop();
                const auto addr = pop_u32();
                const auto n = (ins.op == wasm::Op::i32_store8 || ins.op == wasm::Op::i64_store8)
                                   ? 1u
                                   : (ins.op == wasm::Op::i32_store16 ||
                                      ins.op == wasm::Op::i64_store16)
                                         ? 2u
                                         : 4u;
                store_mem(addr, ins.a, n, v);
                ++fr.pc;
                break;
            }

            case wasm::Op::memory_size:
                push(static_cast<std::uint64_t>(shared_->memory.pages()));
                ++fr.pc;
                break;
            case wasm::Op::memory_grow: {
                const auto delta = pop_u32();
                const auto old = shared_->memory.grow(delta);  // 上限由 memory 段决定（§3.4）
                push(old < 0 ? static_cast<std::uint64_t>(0xFFFF'FFFFu)
                             : zero_extend(static_cast<std::uint32_t>(old)));
                ++fr.pc;
                break;
            }
            case wasm::Op::memory_init: {
                // bulk memory §3.3.1.9：`memory.init x y`，栈 [d, s, n]（n 在栈顶）。
                // 段已被 data.drop 时长度按 0 计。越界是实例化/执行期 trap（不是非法模块），
                // 且必须按 64 位比 `s+n`/`d+n`——32 位相加会回绕成"看似合法"的区间。
                const auto n = pop_u32();
                const auto src = pop_u32();
                const auto dst = pop_u32();
                const auto dropped =
                    ins.a < data_dropped_.size() && data_dropped_[ins.a];
                const std::vector<std::uint8_t>* seg =
                    (ins.a < module_->data.size() && !dropped) ? &module_->data[ins.a].bytes
                                                               : nullptr;
                const auto seg_size =
                    seg != nullptr ? static_cast<std::uint64_t>(seg->size()) : std::uint64_t{0};
                if (static_cast<std::uint64_t>(src) + n > seg_size ||
                    static_cast<std::uint64_t>(dst) + n > shared_->memory.size_bytes()) {
                    trap_now(ErrCode::rt_oob,
                             std::format("memory.init 越界（数据段 {}，源 {}+{}，段长 {}，"
                                         "目标 {}+{}，内存 {} 字节；out of bounds memory access）",
                                         ins.a, src, n, seg_size, dst, n,
                                         shared_->memory.size_bytes()));
                    ++fr.pc;
                    break;
                }
                if (n != 0) {
                    const std::span<const std::uint8_t> whole{seg->data(), seg->size()};
                    shared_->memory.write_bytes(dst, whole.subspan(src, n));
                }
                ++fr.pc;
                break;
            }
            case wasm::Op::data_drop: {
                if (ins.a < data_dropped_.size()) data_dropped_[ins.a] = true;
                ++fr.pc;
                break;
            }

            // =================================================================
            // threads 提案：线性内存原子访存（§6.4）
            //
            // **这是顺序一致（seq_cst）模拟**：每条原子指令在一个不可分割的解释步骤里
            // 完成"读 → 改 → 写"，不模拟弱内存序；因此 C++ 侧不引入互斥锁，也不做
            // 跨核重排。若将来同一块 shared memory 真的被多个宿主线程并发执行，
            // 这三个 helper 应改成 std::atomic_ref（TODO，见 docs/deviations.md）。
            //
            // 窄形态（load8_u/16_u/32_u、store8/16/32、rmw8/16/32）：
            //   · load ：读 width 字节并**零扩展**到 i32/i64（提案只有 _u，没有 _s）；
            //   · store：只写 width 字节（高位于是被丢弃，即"部分写"）；
            //   · rmw  ：旧值零扩展返回；新值 = op(旧值, 操作数) 截断到 width 位再写回；
            //   · cmpxchg：expected / replacement 都先按 width 截断，再比较/写入。
            // 原子访问的**有效地址**必须自然对齐，否则 trap（proposal §Alignment）。
            // =================================================================
            case wasm::Op::i32_atomic_load:
            case wasm::Op::i64_atomic_load:
            case wasm::Op::i32_atomic_load8_u:
            case wasm::Op::i32_atomic_load16_u:
            case wasm::Op::i64_atomic_load8_u:
            case wasm::Op::i64_atomic_load16_u:
            case wasm::Op::i64_atomic_load32_u: {
                const auto width = wasm::atomic_mem_width(ins.op);
                const auto addr = pop_u32();
                const auto v = atomic_load_mem(addr, ins.a, width);
                if (!ctx_.trap) push(v);  // 读出的值已按 width 零扩展
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_atomic_store:
            case wasm::Op::i64_atomic_store:
            case wasm::Op::i32_atomic_store8:
            case wasm::Op::i32_atomic_store16:
            case wasm::Op::i64_atomic_store8:
            case wasm::Op::i64_atomic_store16:
            case wasm::Op::i64_atomic_store32: {
                const auto width = wasm::atomic_mem_width(ins.op);
                const auto value = pop();
                const auto addr = pop_u32();
                atomic_store_mem(addr, ins.a, width, value);  // 只写低 width 字节
                ++fr.pc;
                break;
            }
            // rmw.add / sub / and / or / xor（宽 + 窄共 35 条）：栈 [addr, value]。
            // 组内 opcode 连号，操作由子操作码区间决定，避免 35 段重复实现。
            case wasm::Op::i32_atomic_rmw_add:
            case wasm::Op::i64_atomic_rmw_add:
            case wasm::Op::i32_atomic_rmw8_add_u:
            case wasm::Op::i32_atomic_rmw16_add_u:
            case wasm::Op::i64_atomic_rmw8_add_u:
            case wasm::Op::i64_atomic_rmw16_add_u:
            case wasm::Op::i64_atomic_rmw32_add_u:
            case wasm::Op::i32_atomic_rmw_sub:
            case wasm::Op::i64_atomic_rmw_sub:
            case wasm::Op::i32_atomic_rmw8_sub_u:
            case wasm::Op::i32_atomic_rmw16_sub_u:
            case wasm::Op::i64_atomic_rmw8_sub_u:
            case wasm::Op::i64_atomic_rmw16_sub_u:
            case wasm::Op::i64_atomic_rmw32_sub_u:
            case wasm::Op::i32_atomic_rmw_and:
            case wasm::Op::i64_atomic_rmw_and:
            case wasm::Op::i32_atomic_rmw8_and_u:
            case wasm::Op::i32_atomic_rmw16_and_u:
            case wasm::Op::i64_atomic_rmw8_and_u:
            case wasm::Op::i64_atomic_rmw16_and_u:
            case wasm::Op::i64_atomic_rmw32_and_u:
            case wasm::Op::i32_atomic_rmw_or:
            case wasm::Op::i64_atomic_rmw_or:
            case wasm::Op::i32_atomic_rmw8_or_u:
            case wasm::Op::i32_atomic_rmw16_or_u:
            case wasm::Op::i64_atomic_rmw8_or_u:
            case wasm::Op::i64_atomic_rmw16_or_u:
            case wasm::Op::i64_atomic_rmw32_or_u:
            case wasm::Op::i32_atomic_rmw_xor:
            case wasm::Op::i64_atomic_rmw_xor:
            case wasm::Op::i32_atomic_rmw8_xor_u:
            case wasm::Op::i32_atomic_rmw16_xor_u:
            case wasm::Op::i64_atomic_rmw8_xor_u:
            case wasm::Op::i64_atomic_rmw16_xor_u:
            case wasm::Op::i64_atomic_rmw32_xor_u: {
                const auto width = wasm::atomic_mem_width(ins.op);
                const auto sub = static_cast<std::uint16_t>(ins.op) & 0xFFu;
                const auto mask = width == 8
                                      ? ~std::uint64_t{0}
                                      : ((std::uint64_t{1} << (width * 8)) - 1);
                const auto value = pop();
                const auto addr = pop_u32();
                const auto old = atomic_load_mem(addr, ins.a, width);
                if (!ctx_.trap) {
                    std::uint64_t next{};
                    if (sub <= 0x24) {
                        next = old + value;  // rmw.add（mod 2^width，由 mask 收尾）
                    } else if (sub <= 0x2B) {
                        next = old - value;  // rmw.sub
                    } else if (sub <= 0x32) {
                        next = old & value;  // rmw.and
                    } else if (sub <= 0x39) {
                        next = old | value;  // rmw.or
                    } else {
                        next = old ^ value;  // rmw.xor
                    }
                    atomic_store_mem(addr, ins.a, width, next & mask);
                    push(old);  // 返回**读到的旧值**（已零扩展）
                }
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_atomic_rmw_xchg:
            case wasm::Op::i64_atomic_rmw_xchg:
            case wasm::Op::i32_atomic_rmw8_xchg_u:
            case wasm::Op::i32_atomic_rmw16_xchg_u:
            case wasm::Op::i64_atomic_rmw8_xchg_u:
            case wasm::Op::i64_atomic_rmw16_xchg_u:
            case wasm::Op::i64_atomic_rmw32_xchg_u: {
                const auto width = wasm::atomic_mem_width(ins.op);
                const auto mask = width == 8
                                      ? ~std::uint64_t{0}
                                      : ((std::uint64_t{1} << (width * 8)) - 1);
                const auto value = pop();
                const auto addr = pop_u32();
                const auto old = atomic_load_mem(addr, ins.a, width);
                if (!ctx_.trap) {
                    atomic_store_mem(addr, ins.a, width, value & mask);
                    push(old);
                }
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_atomic_rmw_cmpxchg:
            case wasm::Op::i64_atomic_rmw_cmpxchg:
            case wasm::Op::i32_atomic_rmw8_cmpxchg_u:
            case wasm::Op::i32_atomic_rmw16_cmpxchg_u:
            case wasm::Op::i64_atomic_rmw8_cmpxchg_u:
            case wasm::Op::i64_atomic_rmw16_cmpxchg_u:
            case wasm::Op::i64_atomic_rmw32_cmpxchg_u: {
                // 栈序 [addr, expected, replacement]：replacement 在栈顶。
                // 窄形态的 expected / replacement 都要先按 width 截断（proposal 表格：
                // "expected wrapped from i32 to i8, 8-bit compare equal"）。
                const auto width = wasm::atomic_mem_width(ins.op);
                const auto mask = width == 8
                                      ? ~std::uint64_t{0}
                                      : ((std::uint64_t{1} << (width * 8)) - 1);
                const auto replacement = pop() & mask;
                const auto expected = pop() & mask;
                const auto addr = pop_u32();
                const auto old = atomic_load_mem(addr, ins.a, width);
                if (!ctx_.trap) {
                    if (old == expected) atomic_store_mem(addr, ins.a, width, replacement);
                    push(old);  // 无论是否写入，都返回读到的旧值
                }
                ++fr.pc;
                break;
            }
            case wasm::Op::memory_atomic_fence: {
                // 顺序一致模拟下没有可观察的重排，fence 是 no-op；但保留指令位形
                // （含"没有 memory 也合法"这条规范特例）。
                ++fr.pc;
                break;
            }
            case wasm::Op::memory_atomic_notify: {
                const auto count = as_u32(pop());
                const auto base = pop_u32();
                const auto addr64 = static_cast<std::uint64_t>(base) + ins.a;
                if (addr64 > 0xFFFF'FFFFu || !shared_->memory.in_bounds(
                                                 static_cast<std::uint32_t>(addr64), 4)) {
                    trap_now(ErrCode::rt_oob,
                             std::format("memory.atomic.notify 越界：addr={:#x}+{}", base, ins.a));
                    break;
                }
                // proposal §Wait and Notify：notify 要求 32 位对齐，地址错位同样 trap。
                if ((addr64 % 4) != 0) {
                    trap_now(ErrCode::rt_trap,
                             std::format("memory.atomic.notify 地址 {:#x} 未按 4 字节对齐",
                                         addr64));
                    break;
                }
                push(futex_notify(static_cast<std::uint32_t>(addr64), count));
                ++fr.pc;
                break;
            }
            case wasm::Op::memory_atomic_wait32: {
                const auto timeout = as_i64(pop());
                const auto expected = pop_u32();
                const auto base = pop_u32();
                const auto addr64 = static_cast<std::uint64_t>(base) + ins.a;
                if (addr64 > 0xFFFF'FFFFu) {
                    trap_now(ErrCode::rt_oob, "memory.atomic.wait32 地址溢出");
                    break;
                }
                // F4：有其它可运行执行体时让出（参数压回栈、不推进 pc → 恢复后重放本指令）。
                // 与 atomic.wait 同一套「恢复即重试」语义；单执行体才退回阻塞宿主线程。
                if (has_other_runnable()) {
                    push(addr64);
                    push(expected);
                    push(static_cast<std::uint64_t>(static_cast<std::int64_t>(timeout)));
                    ctx_.yield_requested = true;
                    break;
                }
                push(futex_wait(static_cast<std::uint32_t>(addr64), expected, false, timeout));
                if (ctx_.trap) break;
                ++fr.pc;
                break;
            }
            case wasm::Op::memory_atomic_wait64: {
                const auto timeout = as_i64(pop());
                const auto expected = pop();
                const auto base = pop_u32();
                const auto addr64 = static_cast<std::uint64_t>(base) + ins.a;
                if (addr64 > 0xFFFF'FFFFu) {
                    trap_now(ErrCode::rt_oob, "memory.atomic.wait64 地址溢出");
                    break;
                }
                if (has_other_runnable()) {
                    push(addr64);
                    push(expected);
                    push(static_cast<std::uint64_t>(static_cast<std::int64_t>(timeout)));
                    ctx_.yield_requested = true;
                    break;
                }
                push(futex_wait(static_cast<std::uint32_t>(addr64), expected, true, timeout));
                if (ctx_.trap) break;
                ++fr.pc;
                break;
            }

            case wasm::Op::select: {
                const auto cond = pop_u32();
                const auto tb = ctx_.stack_tags.back();
                const auto b = pop();
                const auto ta = ctx_.stack_tags.back();
                const auto a = pop();
                push(cond != 0 ? a : b, (cond != 0 ? ta : tb) != 0);
                ++fr.pc;
                break;
            }
            case wasm::Op::drop:
                (void)pop();
                ++fr.pc;
                break;

            // =================================================================
            // 超指令（§19.5）：由 `fuse_module` 在加载期生成，执行两条指令后 pc += 2。
            // 每个 case 的固定结构：第一条 → 补做两条之间的边界检查（mid_pair/next_step）
            // → 第二条。trap 时立即 break（pc 不再前进），与逐条执行完全一致。
            // =================================================================
            case wasm::Op::fused_get_get: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                push(ctx_.locals[s1], ctx_.local_tags[s1] != 0);
                if (!mid_pair() || !next_step()) break;
                const auto s2 = slot_of(ins.b);
                if (s2 == no_slot) break;
                push(ctx_.locals[s2], ctx_.local_tags[s2] != 0);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i32const: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                push(ctx_.locals[s1], ctx_.local_tags[s1] != 0);
                if (!mid_pair() || !next_step()) break;
                push(zero_extend(static_cast<std::uint32_t>(consts.get_i32(ins.b))));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i64const: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                push(ctx_.locals[s1], ctx_.local_tags[s1] != 0);
                if (!mid_pair() || !next_step()) break;
                push(static_cast<std::uint64_t>(consts.get_i64(ins.b)));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i32load: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto addr = as_u32(ctx_.locals[s1]);
                const auto v = load_mem(addr, ins.b, 4);
                if (!ctx_.trap) push(zero_extend(static_cast<std::uint32_t>(v)));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i64load: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto addr = as_u32(ctx_.locals[s1]);
                const auto v = load_mem(addr, ins.b, 8);
                if (!ctx_.trap) push(v);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i32bin: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto rhs = as_u32(ctx_.locals[s1]);
                const auto lhs = as_u32(pop());
                push(zero_extend(binop_i32(static_cast<wasm::Op>(ins.b), lhs, rhs)));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i64bin: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto rhs = ctx_.locals[s1];
                const auto lhs = pop();
                push(binop_i64(static_cast<wasm::Op>(ins.b), lhs, rhs));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i32cmp: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto rhs = as_u32(ctx_.locals[s1]);
                const auto lhs = as_u32(pop());
                push(cmp_i32(static_cast<wasm::Op>(ins.b), lhs, rhs) ? 1u : 0u);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i64cmp: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto rhs = ctx_.locals[s1];
                const auto lhs = pop();
                push(cmp_i64(static_cast<wasm::Op>(ins.b), lhs, rhs) ? 1u : 0u);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_set: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                const auto v = ctx_.locals[s1];
                const auto tag = ctx_.local_tags[s1];
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto s2 = slot_of(ins.b);
                if (s2 == no_slot) break;
                ctx_.locals[s2] = v;
                ctx_.local_tags[s2] = tag;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_set_get: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                const auto tag = ctx_.stack_tags.back();
                const auto v = pop();
                ctx_.locals[s1] = v;
                ctx_.local_tags[s1] = tag;
                if (!next_step()) break;
                const auto s2 = slot_of(ins.b);
                if (s2 == no_slot) break;
                push(ctx_.locals[s2], ctx_.local_tags[s2] != 0);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32const_bin: {
                const auto rhs = static_cast<std::uint32_t>(consts.get_i32(ins.a));
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto lhs = as_u32(pop());
                push(zero_extend(binop_i32(static_cast<wasm::Op>(ins.b), lhs, rhs)));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i64const_bin: {
                const auto rhs = static_cast<std::uint64_t>(consts.get_i64(ins.a));
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto lhs = pop();
                push(binop_i64(static_cast<wasm::Op>(ins.b), lhs, rhs));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32const_cmp: {
                const auto rhs = static_cast<std::uint32_t>(consts.get_i32(ins.a));
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto lhs = as_u32(pop());
                push(cmp_i32(static_cast<wasm::Op>(ins.b), lhs, rhs) ? 1u : 0u);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i64const_cmp: {
                const auto rhs = static_cast<std::uint64_t>(consts.get_i64(ins.a));
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto lhs = pop();
                push(cmp_i64(static_cast<wasm::Op>(ins.b), lhs, rhs) ? 1u : 0u);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32bin_set: {
                const auto b = as_u32(pop());
                const auto a = as_u32(pop());
                const auto r = binop_i32(static_cast<wasm::Op>(ins.b), a, b);
                if (!next_step()) break;
                const auto s = slot_of(ins.a);
                if (s == no_slot) break;
                ctx_.locals[s] = zero_extend(r);
                ctx_.local_tags[s] = 0;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i64bin_set: {
                const auto b = pop();
                const auto a = pop();
                const auto r = binop_i64(static_cast<wasm::Op>(ins.b), a, b);
                if (!next_step()) break;
                const auto s = slot_of(ins.a);
                if (s == no_slot) break;
                ctx_.locals[s] = r;
                ctx_.local_tags[s] = 0;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32bin_store: {
                const auto b = as_u32(pop());
                const auto a = as_u32(pop());
                const auto r = binop_i32(static_cast<wasm::Op>(ins.b), a, b);
                if (!next_step()) break;
                const auto addr = as_u32(pop());
                store_mem(addr, ins.a, 4, zero_extend(r));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i64bin_store: {
                const auto b = pop();
                const auto a = pop();
                const auto r = binop_i64(static_cast<wasm::Op>(ins.b), a, b);
                if (!next_step()) break;
                const auto addr = as_u32(pop());
                store_mem(addr, ins.a, 8, r);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32load_drop: {
                const auto addr = as_u32(pop());
                (void)load_mem(addr, ins.a, 4);
                if (ctx_.trap) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i64load_drop: {
                const auto addr = as_u32(pop());
                (void)load_mem(addr, ins.a, 8);
                if (ctx_.trap) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_tee_drop: {
                const auto s = slot_of(ins.a);
                if (s == no_slot) break;
                const auto tag = ctx_.stack_tags.back();
                const auto v = pop();
                ctx_.locals[s] = v;
                ctx_.local_tags[s] = tag;
                if (!next_step()) break;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32store_get: {
                const auto v = pop();
                const auto addr = as_u32(pop());
                store_mem(addr, ins.a, 4, v);
                if (ctx_.trap) break;
                if (!next_step()) break;
                const auto s = slot_of(ins.b);
                if (s == no_slot) break;
                push(ctx_.locals[s], ctx_.local_tags[s] != 0);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i64store_get: {
                const auto v = pop();
                const auto addr = as_u32(pop());
                store_mem(addr, ins.a, 8, v);
                if (ctx_.trap) break;
                if (!next_step()) break;
                const auto s = slot_of(ins.b);
                if (s == no_slot) break;
                push(ctx_.locals[s], ctx_.local_tags[s] != 0);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i64load_i64const: {
                const auto addr = as_u32(pop());
                const auto v = load_mem(addr, ins.a, 8);
                if (ctx_.trap) break;
                push(v);
                if (!mid_pair() || !next_step()) break;
                push(static_cast<std::uint64_t>(consts.get_i64(ins.b)));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32const_set: {
                const auto v = zero_extend(static_cast<std::uint32_t>(consts.get_i32(ins.a)));
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto s = slot_of(ins.b);
                if (s == no_slot) break;
                ctx_.locals[s] = v;
                ctx_.local_tags[s] = 0;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32const_i32const: {
                push(zero_extend(static_cast<std::uint32_t>(consts.get_i32(ins.a))));
                if (!mid_pair() || !next_step()) break;
                push(zero_extend(static_cast<std::uint32_t>(consts.get_i32(ins.b))));
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_drop_get: {
                (void)pop();
                if (!next_step()) break;
                const auto s = slot_of(ins.a);
                if (s == no_slot) break;
                push(ctx_.locals[s], ctx_.local_tags[s] != 0);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i32store: {
                const auto s = slot_of(ins.a);
                if (s == no_slot) break;
                const auto v = ctx_.locals[s];
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto addr = as_u32(pop());
                store_mem(addr, ins.b, 4, v);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_get_i64store: {
                const auto s = slot_of(ins.a);
                if (s == no_slot) break;
                const auto v = ctx_.locals[s];
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto addr = as_u32(pop());
                store_mem(addr, ins.b, 8, v);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32const_store: {
                const auto v = zero_extend(static_cast<std::uint32_t>(consts.get_i32(ins.a)));
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto addr = as_u32(pop());
                store_mem(addr, ins.b, 4, v);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i64const_store: {
                const auto v = static_cast<std::uint64_t>(consts.get_i64(ins.a));
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto addr = as_u32(pop());
                store_mem(addr, ins.b, 8, v);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i32load_set: {
                const auto addr = as_u32(pop());
                const auto v = load_mem(addr, ins.a, 4);
                if (ctx_.trap) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto s = slot_of(ins.b);
                if (s == no_slot) break;
                ctx_.locals[s] = zero_extend(static_cast<std::uint32_t>(v));
                ctx_.local_tags[s] = 0;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_i64load_set: {
                const auto addr = as_u32(pop());
                const auto v = load_mem(addr, ins.a, 8);
                if (ctx_.trap) break;
                if (!mid_pair_at(ctx_.stack.size() + 1)) break;
                if (!next_step()) break;
                const auto s = slot_of(ins.b);
                if (s == no_slot) break;
                ctx_.locals[s] = v;
                ctx_.local_tags[s] = 0;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_set_set: {
                const auto s1 = slot_of(ins.a);
                if (s1 == no_slot) break;
                const auto tag1 = ctx_.stack_tags.back();
                const auto v1 = pop();
                ctx_.locals[s1] = v1;
                ctx_.local_tags[s1] = tag1;
                if (!next_step()) break;
                const auto s2 = slot_of(ins.b);
                if (s2 == no_slot) break;
                const auto tag2 = ctx_.stack_tags.back();
                const auto v2 = pop();
                ctx_.locals[s2] = v2;
                ctx_.local_tags[s2] = tag2;
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_cmp_if: {
                const auto cmp_op = static_cast<wasm::Op>(ins.b);
                bool cond = false;
                if (cmp_op == wasm::Op::i32_eqz || cmp_op == wasm::Op::i64_eqz) {
                    cond = cmp_op == wasm::Op::i32_eqz ? as_u32(pop()) == 0 : pop() == 0;
                } else if (static_cast<std::uint16_t>(cmp_op) >=
                               static_cast<std::uint16_t>(wasm::Op::i32_eq) &&
                           static_cast<std::uint16_t>(cmp_op) <=
                               static_cast<std::uint16_t>(wasm::Op::i32_ge_u)) {
                    const auto b = as_u32(pop());
                    const auto a = as_u32(pop());
                    cond = cmp_i32(cmp_op, a, b);
                } else {
                    const auto b = pop();
                    const auto a = pop();
                    cond = cmp_i64(cmp_op, a, b);
                }
                if (!next_step()) break;
                const auto& ci = fr.fn->ctrl[ins.a];
                ctx_.ctrls.push_back(
                    CtrlFrame{&ci, static_cast<std::uint32_t>(ctx_.stack.size())});
                if (cond) {
                    fr.pc += 2;
                } else {
                    fr.pc = ci.else_pc != 0 ? ci.else_pc + 1 : ci.end_pc;
                }
                break;
            }
            case wasm::Op::fused_if_get: {
                // 注意：`if` 走 false 分支时**第二条不执行**——此时不能给第二条计预算步数，
                // pc 直接落到 if 自己的落点（else_pc+1 或 end_pc）。
                const auto cond = as_u32(pop());
                const auto& ci = fr.fn->ctrl[ins.a];
                ctx_.ctrls.push_back(
                    CtrlFrame{&ci, static_cast<std::uint32_t>(ctx_.stack.size())});
                if (cond == 0) {
                    fr.pc = ci.else_pc != 0 ? ci.else_pc + 1 : ci.end_pc;
                    break;
                }
                if (!next_step()) break;
                const auto s = slot_of(ins.b);
                if (s == no_slot) break;
                push(ctx_.locals[s], ctx_.local_tags[s] != 0);
                fr.pc += 2;
                break;
            }
            case wasm::Op::fused_cmp_br_if: {
                const auto cmp_op = static_cast<wasm::Op>(ins.b & 0xFFFFu);
                const auto depth = ins.b >> 16;
                bool cond = false;
                if (cmp_op == wasm::Op::i32_eqz || cmp_op == wasm::Op::i64_eqz) {
                    cond = cmp_op == wasm::Op::i32_eqz ? as_u32(pop()) == 0 : pop() == 0;
                } else if (static_cast<std::uint16_t>(cmp_op) >=
                               static_cast<std::uint16_t>(wasm::Op::i32_eq) &&
                           static_cast<std::uint16_t>(cmp_op) <=
                               static_cast<std::uint16_t>(wasm::Op::i32_ge_u)) {
                    const auto b = as_u32(pop());
                    const auto a = as_u32(pop());
                    cond = cmp_i32(cmp_op, a, b);
                } else {
                    const auto b = pop();
                    const auto a = pop();
                    cond = cmp_i64(cmp_op, a, b);
                }
                if (!next_step()) break;
                if (cond) {
                    do_br_to(depth, ins.a);
                } else {
                    fr.pc += 2;
                }
                break;
            }

            // —— i32 比较 ——
            case wasm::Op::i32_eqz:
                push(pop_u32() == 0 ? 1u : 0u);
                ++fr.pc;
                break;
            case wasm::Op::i32_eq:
            case wasm::Op::i32_ne:
            case wasm::Op::i32_lt_s:
            case wasm::Op::i32_lt_u:
            case wasm::Op::i32_gt_s:
            case wasm::Op::i32_gt_u:
            case wasm::Op::i32_le_s:
            case wasm::Op::i32_le_u:
            case wasm::Op::i32_ge_s:
            case wasm::Op::i32_ge_u: {
                const auto b = pop_u32();
                const auto a = pop_u32();
                const auto sa = static_cast<std::int32_t>(a);
                const auto sb = static_cast<std::int32_t>(b);
                bool r = false;
                switch (ins.op) {
                    case wasm::Op::i32_eq: r = a == b; break;
                    case wasm::Op::i32_ne: r = a != b; break;
                    case wasm::Op::i32_lt_s: r = sa < sb; break;
                    case wasm::Op::i32_lt_u: r = a < b; break;
                    case wasm::Op::i32_gt_s: r = sa > sb; break;
                    case wasm::Op::i32_gt_u: r = a > b; break;
                    case wasm::Op::i32_le_s: r = sa <= sb; break;
                    case wasm::Op::i32_le_u: r = a <= b; break;
                    case wasm::Op::i32_ge_s: r = sa >= sb; break;
                    case wasm::Op::i32_ge_u: r = a >= b; break;
                    default: break;
                }
                push(r ? 1u : 0u);
                ++fr.pc;
                break;
            }

            // —— i64 比较 ——
            case wasm::Op::i64_eqz:
                push(pop() == 0 ? 1u : 0u);
                ++fr.pc;
                break;
            case wasm::Op::i64_eq:
            case wasm::Op::i64_ne:
            case wasm::Op::i64_lt_s:
            case wasm::Op::i64_lt_u:
            case wasm::Op::i64_gt_s:
            case wasm::Op::i64_gt_u:
            case wasm::Op::i64_le_s:
            case wasm::Op::i64_le_u:
            case wasm::Op::i64_ge_s:
            case wasm::Op::i64_ge_u: {
                const auto b = pop();
                const auto a = pop();
                const auto sa = as_i64(a);
                const auto sb = as_i64(b);
                bool r = false;
                switch (ins.op) {
                    case wasm::Op::i64_eq: r = a == b; break;
                    case wasm::Op::i64_ne: r = a != b; break;
                    case wasm::Op::i64_lt_s: r = sa < sb; break;
                    case wasm::Op::i64_lt_u: r = a < b; break;
                    case wasm::Op::i64_gt_s: r = sa > sb; break;
                    case wasm::Op::i64_gt_u: r = a > b; break;
                    case wasm::Op::i64_le_s: r = sa <= sb; break;
                    case wasm::Op::i64_le_u: r = a <= b; break;
                    case wasm::Op::i64_ge_s: r = sa >= sb; break;
                    case wasm::Op::i64_ge_u: r = a >= b; break;
                    default: break;
                }
                push(r ? 1u : 0u);
                ++fr.pc;
                break;
            }

            // —— f32/f64 比较 ——
            case wasm::Op::f32_eq:
            case wasm::Op::f32_ne:
            case wasm::Op::f32_lt:
            case wasm::Op::f32_gt:
            case wasm::Op::f32_le:
            case wasm::Op::f32_ge: {
                const auto b = pop_f32();
                const auto a = pop_f32();
                bool r = false;
                switch (ins.op) {
                    case wasm::Op::f32_eq: r = a == b; break;
                    case wasm::Op::f32_ne: r = a != b; break;
                    case wasm::Op::f32_lt: r = a < b; break;
                    case wasm::Op::f32_gt: r = a > b; break;
                    case wasm::Op::f32_le: r = a <= b; break;
                    case wasm::Op::f32_ge: r = a >= b; break;
                    default: break;
                }
                push(r ? 1u : 0u);
                ++fr.pc;
                break;
            }
            case wasm::Op::f64_eq:
            case wasm::Op::f64_ne:
            case wasm::Op::f64_lt:
            case wasm::Op::f64_gt:
            case wasm::Op::f64_le:
            case wasm::Op::f64_ge: {
                const auto b = pop_f64();
                const auto a = pop_f64();
                bool r = false;
                switch (ins.op) {
                    case wasm::Op::f64_eq: r = a == b; break;
                    case wasm::Op::f64_ne: r = a != b; break;
                    case wasm::Op::f64_lt: r = a < b; break;
                    case wasm::Op::f64_gt: r = a > b; break;
                    case wasm::Op::f64_le: r = a <= b; break;
                    case wasm::Op::f64_ge: r = a >= b; break;
                    default: break;
                }
                push(r ? 1u : 0u);
                ++fr.pc;
                break;
            }

            // —— i32 位运算/算术 ——
            case wasm::Op::i32_clz:
                push(std::countl_zero(pop_u32()));
                ++fr.pc;
                break;
            case wasm::Op::i32_ctz:
                push(std::countr_zero(pop_u32()));
                ++fr.pc;
                break;
            case wasm::Op::i32_popcnt:
                push(static_cast<std::uint64_t>(std::popcount(pop_u32())));
                ++fr.pc;
                break;
            case wasm::Op::i32_add:
            case wasm::Op::i32_sub:
            case wasm::Op::i32_mul:
            case wasm::Op::i32_and:
            case wasm::Op::i32_or:
            case wasm::Op::i32_xor:
            case wasm::Op::i32_shl:
            case wasm::Op::i32_shr_s:
            case wasm::Op::i32_shr_u:
            case wasm::Op::i32_rotl:
            case wasm::Op::i32_rotr: {
                const auto b = pop_u32();
                const auto a = pop_u32();
                std::uint32_t r = 0;
                switch (ins.op) {
                    case wasm::Op::i32_add: r = a + b; break;
                    case wasm::Op::i32_sub: r = a - b; break;
                    case wasm::Op::i32_mul: r = a * b; break;
                    case wasm::Op::i32_and: r = a & b; break;
                    case wasm::Op::i32_or: r = a | b; break;
                    case wasm::Op::i32_xor: r = a ^ b; break;
                    case wasm::Op::i32_shl: r = a << (b & 31u); break;
                    case wasm::Op::i32_shr_s:
                        r = static_cast<std::uint32_t>(static_cast<std::int32_t>(a) >>
                                                       static_cast<int>(b & 31u));
                        break;
                    case wasm::Op::i32_shr_u: r = a >> (b & 31u); break;
                    case wasm::Op::i32_rotl: r = std::rotl(a, static_cast<int>(b & 31u)); break;
                    case wasm::Op::i32_rotr: r = std::rotr(a, static_cast<int>(b & 31u)); break;
                    default: break;
                }
                push(zero_extend(r));
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_div_s:
            case wasm::Op::i32_div_u:
            case wasm::Op::i32_rem_s:
            case wasm::Op::i32_rem_u: {
                const auto b = pop_u32();
                const auto a = pop_u32();
                if (b == 0) {
                    trap_now(ErrCode::rt_div_by_zero, std::format("{} 除零", wasm::op_name(ins.op)));
                    break;
                }
                std::uint32_t r = 0;
                if (ins.op == wasm::Op::i32_div_u) {
                    r = a / b;
                } else if (ins.op == wasm::Op::i32_rem_u) {
                    r = a % b;
                } else {
                    const auto sa = static_cast<std::int32_t>(a);
                    const auto sb = static_cast<std::int32_t>(b);
                    if (sa == std::numeric_limits<std::int32_t>::min() && sb == -1) {
                        // div 溢出 trap；rem 按规范定义为 0
                        if (ins.op == wasm::Op::i32_div_s) {
                            trap_now(ErrCode::rt_trap, "i32.div_s 溢出（INT32_MIN / -1）");
                            break;
                        }
                        r = 0;
                    } else if (ins.op == wasm::Op::i32_div_s) {
                        r = static_cast<std::uint32_t>(sa / sb);
                    } else {
                        r = static_cast<std::uint32_t>(sa % sb);
                    }
                }
                push(zero_extend(r));
                ++fr.pc;
                break;
            }

            // —— i64 位运算/算术 ——
            case wasm::Op::i64_clz:
                push(std::countl_zero(pop()));
                ++fr.pc;
                break;
            case wasm::Op::i64_ctz:
                push(std::countr_zero(pop()));
                ++fr.pc;
                break;
            case wasm::Op::i64_popcnt:
                push(static_cast<std::uint64_t>(std::popcount(pop())));
                ++fr.pc;
                break;
            case wasm::Op::i64_add:
            case wasm::Op::i64_sub:
            case wasm::Op::i64_mul:
            case wasm::Op::i64_and:
            case wasm::Op::i64_or:
            case wasm::Op::i64_xor:
            case wasm::Op::i64_shl:
            case wasm::Op::i64_shr_s:
            case wasm::Op::i64_shr_u:
            case wasm::Op::i64_rotl:
            case wasm::Op::i64_rotr: {
                const auto b = pop();
                const auto a = pop();
                std::uint64_t r = 0;
                switch (ins.op) {
                    case wasm::Op::i64_add: r = a + b; break;
                    case wasm::Op::i64_sub: r = a - b; break;
                    case wasm::Op::i64_mul: r = a * b; break;
                    case wasm::Op::i64_and: r = a & b; break;
                    case wasm::Op::i64_or: r = a | b; break;
                    case wasm::Op::i64_xor: r = a ^ b; break;
                    case wasm::Op::i64_shl: r = a << (b & 63u); break;
                    case wasm::Op::i64_shr_s:
                        r = static_cast<std::uint64_t>(as_i64(a) >> static_cast<int>(b & 63u));
                        break;
                    case wasm::Op::i64_shr_u: r = a >> (b & 63u); break;
                    case wasm::Op::i64_rotl: r = std::rotl(a, static_cast<int>(b & 63u)); break;
                    case wasm::Op::i64_rotr: r = std::rotr(a, static_cast<int>(b & 63u)); break;
                    default: break;
                }
                push(r);
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_div_s:
            case wasm::Op::i64_div_u:
            case wasm::Op::i64_rem_s:
            case wasm::Op::i64_rem_u: {
                const auto b = pop();
                const auto a = pop();
                if (b == 0) {
                    trap_now(ErrCode::rt_div_by_zero, std::format("{} 除零", wasm::op_name(ins.op)));
                    break;
                }
                std::uint64_t r = 0;
                if (ins.op == wasm::Op::i64_div_u) {
                    r = a / b;
                } else if (ins.op == wasm::Op::i64_rem_u) {
                    r = a % b;
                } else {
                    const auto sa = as_i64(a);
                    const auto sb = as_i64(b);
                    if (sa == std::numeric_limits<std::int64_t>::min() && sb == -1) {
                        if (ins.op == wasm::Op::i64_div_s) {
                            trap_now(ErrCode::rt_trap, "i64.div_s 溢出（INT64_MIN / -1）");
                            break;
                        }
                        r = 0;
                    } else if (ins.op == wasm::Op::i64_div_s) {
                        r = static_cast<std::uint64_t>(sa / sb);
                    } else {
                        r = static_cast<std::uint64_t>(sa % sb);
                    }
                }
                push(r);
                ++fr.pc;
                break;
            }

            // —— f32 运算 ——
            // abs / neg 只改符号位：规范要求它们对 signaling NaN **不 quiet**，
            // 所以必须按位处理（走 std::fabs 的 float→double→float 中转会把 sNaN quiet 成
            // 0x7fc0f1e2，ref 语料 float_misc.wast 的 f32.abs 用例正是靠这条判定）。
            case wasm::Op::f32_abs:
            case wasm::Op::f32_neg: {
                auto bits = zero_extend(pop_u32());
                bits = (ins.op == wasm::Op::f32_abs) ? (bits & 0x7FFF'FFFFu)
                                                     : (bits ^ 0x8000'0000u);
                push(bits);
                ++fr.pc;
                break;
            }
            case wasm::Op::f32_ceil:
            case wasm::Op::f32_floor:
            case wasm::Op::f32_trunc:
            case wasm::Op::f32_nearest:
            case wasm::Op::f32_sqrt: {
                const auto a = pop_f32();
                float r = 0.0F;
                switch (ins.op) {
                    case wasm::Op::f32_ceil: r = std::ceil(a); break;
                    case wasm::Op::f32_floor: r = std::floor(a); break;
                    case wasm::Op::f32_trunc: r = std::trunc(a); break;
                    case wasm::Op::f32_nearest: r = std::nearbyint(a); break;
                    case wasm::Op::f32_sqrt: r = std::sqrt(a); break;
                    default: break;
                }
                push(quiet_nan32(bits_of_f32(r)));
                ++fr.pc;
                break;
            }
            case wasm::Op::f32_add:
            case wasm::Op::f32_sub:
            case wasm::Op::f32_mul:
            case wasm::Op::f32_div:
            case wasm::Op::f32_min:
            case wasm::Op::f32_max:
            case wasm::Op::f32_copysign: {
                const auto b = pop_f32();
                const auto a = pop_f32();
                float r = 0.0F;
                switch (ins.op) {
                    case wasm::Op::f32_add: r = a + b; break;
                    case wasm::Op::f32_sub: r = a - b; break;
                    case wasm::Op::f32_mul: r = a * b; break;
                    case wasm::Op::f32_div: r = a / b; break;
                    case wasm::Op::f32_min: r = wasm_min(a, b); break;
                    case wasm::Op::f32_max: r = wasm_max(a, b); break;
                    case wasm::Op::f32_copysign: break;  // 下面按位算，不经 float
                    default: break;
                }
                // copysign 是**纯位操作**（规范如此定义）：保留 payload 原样，连 sNaN 也不 quiet；
                // 且不能走 `std::copysign`——它在某些优化级别会经 double 中转静默 quiet。
                if (ins.op == wasm::Op::f32_copysign) {
                    push((bits_of_f32(a) & 0x7FFF'FFFFull) |
                         (bits_of_f32(b) & 0x8000'0000ull));
                } else {
                    push(quiet_nan32(bits_of_f32(r)));
                }
                ++fr.pc;
                break;
            }

            // —— f64 运算 ——
            // 同 f32：abs/neg 只改符号位，按位处理（sNaN 不 quiet）。
            case wasm::Op::f64_abs:
            case wasm::Op::f64_neg: {
                auto bits = pop();
                bits = (ins.op == wasm::Op::f64_abs) ? (bits & 0x7FFF'FFFF'FFFF'FFFFull)
                                                     : (bits ^ 0x8000'0000'0000'0000ull);
                push(bits);
                ++fr.pc;
                break;
            }
            case wasm::Op::f64_ceil:
            case wasm::Op::f64_floor:
            case wasm::Op::f64_trunc:
            case wasm::Op::f64_nearest:
            case wasm::Op::f64_sqrt: {
                const auto a = pop_f64();
                double r = 0.0;
                switch (ins.op) {
                    case wasm::Op::f64_ceil: r = std::ceil(a); break;
                    case wasm::Op::f64_floor: r = std::floor(a); break;
                    case wasm::Op::f64_trunc: r = std::trunc(a); break;
                    case wasm::Op::f64_nearest: r = std::nearbyint(a); break;
                    case wasm::Op::f64_sqrt: r = std::sqrt(a); break;
                    default: break;
                }
                push(quiet_nan64(bits_of_f64(r)));
                ++fr.pc;
                break;
            }
            case wasm::Op::f64_add:
            case wasm::Op::f64_sub:
            case wasm::Op::f64_mul:
            case wasm::Op::f64_div:
            case wasm::Op::f64_min:
            case wasm::Op::f64_max:
            case wasm::Op::f64_copysign: {
                const auto b = pop_f64();
                const auto a = pop_f64();
                double r = 0.0;
                switch (ins.op) {
                    case wasm::Op::f64_add: r = a + b; break;
                    case wasm::Op::f64_sub: r = a - b; break;
                    case wasm::Op::f64_mul: r = a * b; break;
                    case wasm::Op::f64_div: r = a / b; break;
                    case wasm::Op::f64_min: r = wasm_min(a, b); break;
                    case wasm::Op::f64_max: r = wasm_max(a, b); break;
                    case wasm::Op::f64_copysign: break;  // 下面按位算，不经 double
                    default: break;
                }
                if (ins.op == wasm::Op::f64_copysign) {
                    push((bits_of_f64(a) & 0x7FFF'FFFF'FFFF'FFFFull) |
                         (bits_of_f64(b) & 0x8000'0000'0000'0000ull));
                } else {
                    push(quiet_nan64(bits_of_f64(r)));
                }
                ++fr.pc;
                break;
            }

            // —— 转换 ——
            case wasm::Op::i32_wrap_i64:
                push(zero_extend(static_cast<std::uint32_t>(pop())));
                ++fr.pc;
                break;
            case wasm::Op::i64_extend_i32_s:
                push(static_cast<std::uint64_t>(static_cast<std::int64_t>(
                    static_cast<std::int32_t>(pop_u32()))));
                ++fr.pc;
                break;
            case wasm::Op::i64_extend_i32_u:
                push(zero_extend(pop_u32()));
                ++fr.pc;
                break;
            case wasm::Op::i32_extend8_s:
                push(zero_extend(static_cast<std::uint32_t>(
                    static_cast<std::int32_t>(static_cast<std::int8_t>(pop_u32() & 0xFF)))));
                ++fr.pc;
                break;
            case wasm::Op::i32_extend16_s:
                push(zero_extend(static_cast<std::uint32_t>(
                    static_cast<std::int32_t>(static_cast<std::int16_t>(pop_u32() & 0xFFFF)))));
                ++fr.pc;
                break;
            case wasm::Op::i64_extend8_s:
                push(static_cast<std::uint64_t>(
                    static_cast<std::int64_t>(static_cast<std::int8_t>(pop() & 0xFF))));
                ++fr.pc;
                break;
            case wasm::Op::i64_extend16_s:
                push(static_cast<std::uint64_t>(
                    static_cast<std::int64_t>(static_cast<std::int16_t>(pop() & 0xFFFF))));
                ++fr.pc;
                break;
            case wasm::Op::i64_extend32_s:
                push(static_cast<std::uint64_t>(static_cast<std::int64_t>(
                    static_cast<std::int32_t>(static_cast<std::uint32_t>(pop() & 0xFFFF'FFFFu)))));
                ++fr.pc;
                break;

            case wasm::Op::i32_trunc_f32_s:
            case wasm::Op::i32_trunc_f32_u: {
                const auto v = pop_f32();
                const auto is_s = ins.op == wasm::Op::i32_trunc_f32_s;
                if (is_s ? !trunc_in_range<std::int32_t>(v) : !trunc_in_range<std::uint32_t>(v)) {
                    trap_now(ErrCode::rt_trap, trunc_trap_message(wasm::op_name(ins.op), v));
                    break;
                }
                push(zero_extend(is_s ? static_cast<std::uint32_t>(static_cast<std::int32_t>(v))
                                      : static_cast<std::uint32_t>(v)));
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_trunc_f64_s:
            case wasm::Op::i32_trunc_f64_u: {
                const auto v = pop_f64();
                const auto is_s = ins.op == wasm::Op::i32_trunc_f64_s;
                if (is_s ? !trunc_in_range<std::int32_t>(v) : !trunc_in_range<std::uint32_t>(v)) {
                    trap_now(ErrCode::rt_trap, trunc_trap_message(wasm::op_name(ins.op), v));
                    break;
                }
                push(zero_extend(is_s ? static_cast<std::uint32_t>(static_cast<std::int32_t>(v))
                                      : static_cast<std::uint32_t>(v)));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_trunc_f32_s:
            case wasm::Op::i64_trunc_f32_u: {
                const auto v = static_cast<double>(pop_f32());
                const auto is_s = ins.op == wasm::Op::i64_trunc_f32_s;
                if (is_s ? !trunc_in_range<std::int64_t>(v) : !trunc_in_range<std::uint64_t>(v)) {
                    trap_now(ErrCode::rt_trap, trunc_trap_message(wasm::op_name(ins.op), v));
                    break;
                }
                push(is_s ? static_cast<std::uint64_t>(static_cast<std::int64_t>(v))
                          : static_cast<std::uint64_t>(v));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_trunc_f64_s:
            case wasm::Op::i64_trunc_f64_u: {
                const auto v = pop_f64();
                const auto is_s = ins.op == wasm::Op::i64_trunc_f64_s;
                if (is_s ? !trunc_in_range<std::int64_t>(v) : !trunc_in_range<std::uint64_t>(v)) {
                    trap_now(ErrCode::rt_trap, trunc_trap_message(wasm::op_name(ins.op), v));
                    break;
                }
                push(is_s ? static_cast<std::uint64_t>(static_cast<std::int64_t>(v))
                          : static_cast<std::uint64_t>(v));
                ++fr.pc;
                break;
            }
            // —— 非陷阱饱和转换（0xFC 0x00..0x07）：NaN→0，±inf/超范围→min/max ——
            case wasm::Op::i32_trunc_sat_f32_s: {
                const auto v = pop_f32();
                push(zero_extend(static_cast<std::uint32_t>(trunc_sat<std::int32_t>(v))));
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_trunc_sat_f32_u: {
                const auto v = pop_f32();
                push(zero_extend(trunc_sat<std::uint32_t>(v)));
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_trunc_sat_f64_s: {
                const auto v = pop_f64();
                push(zero_extend(static_cast<std::uint32_t>(trunc_sat<std::int32_t>(v))));
                ++fr.pc;
                break;
            }
            case wasm::Op::i32_trunc_sat_f64_u: {
                const auto v = pop_f64();
                push(zero_extend(trunc_sat<std::uint32_t>(v)));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_trunc_sat_f32_s: {
                const auto v = pop_f32();
                push(static_cast<std::uint64_t>(trunc_sat<std::int64_t>(v)));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_trunc_sat_f32_u: {
                const auto v = pop_f32();
                push(trunc_sat<std::uint64_t>(v));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_trunc_sat_f64_s: {
                const auto v = pop_f64();
                push(static_cast<std::uint64_t>(trunc_sat<std::int64_t>(v)));
                ++fr.pc;
                break;
            }
            case wasm::Op::i64_trunc_sat_f64_u: {
                const auto v = pop_f64();
                push(trunc_sat<std::uint64_t>(v));
                ++fr.pc;
                break;
            }
            case wasm::Op::f32_convert_i32_s:
                push(bits_of_f32(static_cast<float>(static_cast<std::int32_t>(pop_u32()))));
                ++fr.pc;
                break;
            case wasm::Op::f32_convert_i32_u:
                push(bits_of_f32(static_cast<float>(pop_u32())));
                ++fr.pc;
                break;
            case wasm::Op::f32_convert_i64_s:
                push(bits_of_f32(static_cast<float>(as_i64(pop()))));
                ++fr.pc;
                break;
            case wasm::Op::f32_convert_i64_u:
                push(bits_of_f32(static_cast<float>(pop())));
                ++fr.pc;
                break;
            case wasm::Op::f64_convert_i32_s:
                push(bits_of_f64(static_cast<double>(static_cast<std::int32_t>(pop_u32()))));
                ++fr.pc;
                break;
            case wasm::Op::f64_convert_i32_u:
                push(bits_of_f64(static_cast<double>(pop_u32())));
                ++fr.pc;
                break;
            case wasm::Op::f64_convert_i64_s:
                push(bits_of_f64(static_cast<double>(as_i64(pop()))));
                ++fr.pc;
                break;
            case wasm::Op::f64_convert_i64_u:
                push(bits_of_f64(static_cast<double>(pop())));
                ++fr.pc;
                break;
            case wasm::Op::f32_demote_f64:
                push(bits_of_f32(static_cast<float>(pop_f64())));
                ++fr.pc;
                break;
            case wasm::Op::f64_promote_f32:
                push(bits_of_f64(static_cast<double>(pop_f32())));
                ++fr.pc;
                break;
            case wasm::Op::i32_reinterpret_f32:
                push(zero_extend(pop_u32()));
                ++fr.pc;
                break;
            case wasm::Op::i64_reinterpret_f64:
            case wasm::Op::f64_reinterpret_i64:
                push(pop());
                ++fr.pc;
                break;
            case wasm::Op::f32_reinterpret_i32:
                push(zero_extend(pop_u32()));
                ++fr.pc;
                break;

            case wasm::Op::br_table: {
                // 索引取标签表里的第 idx 项；越界落到末尾的 default（wasm 语义）。
                // 跳转复用 do_br，但 ins 是 const，所以这里手动按同一套规则算落点。
                const auto idx = pop_u32();
                if (ins.a >= fr.fn->br_tables.size()) {
                    trap_now(ErrCode::rt_trap, "br_table 标签表下标越界");
                    break;
                }
                const auto& labels = fr.fn->br_tables[ins.a];
                if (labels.empty()) {
                    trap_now(ErrCode::rt_trap, "br_table 标签表为空");
                    break;
                }
                // 索引越界（含 i32 负数，即位模式下 >= 标签数）一律落到末尾的 default。
                // 注意不能写成 `idx + 1 < labels.size()`：idx = 0xFFFF'FFFF 时 +1 回绕成 0，
                // 反而命中 labels[0xFFFF'FFFF]（调试 STL 直接 vector 越界断言）。
                const auto label = idx < labels.size() - 1 ? labels[idx] : labels.back();
                const auto levels = ctx_.ctrls.size() > fr.ctrl_base
                                        ? ctx_.ctrls.size() - static_cast<std::size_t>(fr.ctrl_base)
                                        : std::size_t{0};
                if (label >= levels) {
                    trap_now(ErrCode::rt_trap,
                             std::format("br_table 标签深度 {} 越界", label));
                    break;
                }
                // 落点与 ctrl 栈收缩必须与 br 完全一致：复用 branch_to，避免两份实现漂移。
                const auto cidx = static_cast<std::size_t>(ctx_.ctrls.size() - 1 - label);
                const auto is_loop = ctx_.ctrls[cidx].info->kind == wasm::CtrlInfo::Kind::loop;
                // 函数 label（最外层）的落点是它的收尾 end 本身，不是 end+1——后者已经在
                // 函数体之外（解释器会按 pc 越界 trap）；落到 end 才能正常收帧。
                const bool is_func_label =
                    !is_loop && cidx == static_cast<std::size_t>(fr.ctrl_base);
                const auto jump = is_loop ? ctx_.ctrls[cidx].info->jump_pc
                                          : (is_func_label ? ctx_.ctrls[cidx].info->end_pc
                                                           : ctx_.ctrls[cidx].info->end_pc + 1);
                branch_to(cidx, jump);
                break;
            }
        }

        if (ctx_.trap) break;
        if (ctx_.stack.size() > opt.max_stack_values) {
            trap_now(ErrCode::rt_stack_overflow,
                     std::format("操作数栈超过上限 {} 个值", opt.max_stack_values));
            break;
        }
        stats_.peak_stack =
            std::max(stats_.peak_stack, static_cast<std::uint32_t>(ctx_.stack.size()));
    }

    // §22.1 第三本账：收尾补记**活动**执行体的栈容量变化。长执行期间若一次都没换出，
    // 只在创建/换出点记过账；这里保证 `run()`/`invoke()` 返回后 `gc_stats()` 的
    // 当前占用与真实容量一致（累计账只会因这一笔增长）。
    account_ctx_stack();
    if (ctx_.trap) {
        // §22.3.1 第 6 条：trap 终止执行体时把名下未完成的 static 初始化回滚
        // （wasm trap 不是异常，lowering 的 catch 清理块不会运行）。当前执行体的
        // ctx_ 还没落盘，其余 fiber 的记录在各自的 FiberState 里——一起回滚，
        // 否则共享同一模块的其它线程会一直等到 30s 兜底。
        rollback_static_inits(ctx_);
        for (auto& up : fibers_) {
            if (up) rollback_static_inits(up->ctx);
        }
        return std::unexpected(*ctx_.trap);
    }
    return main_finished_ ? main_result_ : result;
}

}  // namespace cupel::interp
