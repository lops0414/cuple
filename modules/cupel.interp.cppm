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
extern "C" int _putenv(const char*);
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentProcessId();
extern "C" __declspec(dllimport) int __stdcall GetComputerNameA(char*, unsigned long*);
extern "C" __declspec(dllimport) char* __stdcall GetEnvironmentStringsA();
extern "C" __declspec(dllimport) int __stdcall FreeEnvironmentStringsA(char*);
#else
extern char** environ;
#endif

export namespace cupel::interp {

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

/// 异常对象（§23.4）：tag + 参数（v0.1 恰好一个 64 位槽）。
struct ExnObject {
    std::uint32_t tag{};
    std::uint64_t payload{};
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
    /// 设置脚本 `main(args)` 的命令行参数（argv 不含程序名）。
    void set_argv(std::vector<std::string> args) {
        argv_ = std::move(args);
        argv_header_ = 0;
    }

    struct FiberState;  // 前向声明：迁移接口在类开头就要用到（完整定义在私有区）

    [[nodiscard]] auto run_stats() const noexcept -> const RunStats& { return stats_; }
    /// F4 可观测性：本次执行**阻塞宿主线程**的次数（协作式调度下目标为 0）。
    [[nodiscard]] auto blocked_host_waits() const noexcept -> std::uint64_t {
        return shared_ ? shared_->blocked_host_waits.load(std::memory_order_relaxed) : 0;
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
        shared_->steal_pool.push(static_cast<void*>(f));
    }
    /// 从待取池取一个执行体；空池返回 nullptr（调用方继续用本地队列）。
    [[nodiscard]] auto steal_take() -> FiberState* {
        if (!shared_) return nullptr;
        auto item = shared_->steal_pool.pop();
        if (!item) return nullptr;
        return static_cast<FiberState*>(*item);
    }
    /// 一次取走一批（`pop_chunk` 减少 CAS 竞争；迁移落地时 worker 用它批量补货）。
    void steal_take_chunk(std::vector<void*>& out, std::size_t max = 16) {
        if (!shared_) return;
        shared_->steal_pool.pop_chunk(out, max);
    }
    [[nodiscard]] auto steal_pool_size() -> std::size_t {
        if (!shared_) return 0;
        return shared_->steal_pool.size();
    }
    /// F4 可观测性：执行体切换次数（让出后成功切到另一个可运行执行体）。
    [[nodiscard]] auto context_switches() const noexcept -> std::uint64_t {
        return shared_ ? shared_->context_switches.load(std::memory_order_relaxed) : 0;
    }
    [[nodiscard]] auto module() const noexcept -> const wasm::WasmModule& { return module_; }
    [[nodiscard]] auto memory_size() const noexcept -> std::size_t { return shared_->memory.size_bytes(); }
    /// GC 只读统计（调试/单测；脚本侧不暴露，§5.2）。
    struct GcStats {
        std::uint64_t total_bytes{};
        std::uint64_t live_bytes{};
        std::uint64_t goal_bytes{};  ///< 下一次自动回收的分配目标（GOGC）
        std::uint32_t runs{};
        std::uint32_t concurrent_cycles{};
        std::uint64_t assist_marks{};  ///< 分配者/安全点分摊的标记对象数
        std::uint64_t assist_calls{};  ///< 分摊入口被调用的次数（诊断）
        std::uint64_t stw_wait_us{};   ///< 最近一次"停车到齐"的等待耗时（微秒）
        std::uint32_t stw_runs{};      ///< 进入停止世界的轮数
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
    auto exec(std::uint32_t entry, std::span<const std::uint64_t> args, RunOptions& opt)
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
    /// 只增不减、8 字节对齐；不够就 memory.grow。这是 §23.5「expected 装箱」与字符串
    /// 拼接的唯一分配来源，脚本侧看不到分配器。
    auto host_alloc(std::uint32_t size) -> std::uint32_t;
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
        bool yield_requested{false};
    };
    ExecCtx ctx_{};
    /// 协作式执行体（§6.3）：每个 fiber 一份 ExecCtx；current_fiber_ 是正在跑的下标。
    struct FiberState {
        ExecCtx ctx{};
        bool done{false};
        bool is_thread{false};
        std::vector<std::uint64_t> globals{};
        std::uint32_t waiting_on{0};
        /// F4 迁移的身份追踪：全局唯一的执行体 id 与「当前在哪个 worker 上跑」。
        /// 迁移落地后，`worker_id` 会在换出/换入时更新，可用它验证「执行体真的换了 worker」。
        std::uint64_t id{0};
        std::uint32_t worker_id{0};
    };
    std::vector<std::unique_ptr<FiberState>> fibers_{};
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
    auto switch_to_runnable() -> bool;
    /// F4-b2e 协作量子计数：每 1024 条指令检查一次「是否该让出」。
    std::uint32_t quantum_tick_{0};
    [[nodiscard]] auto has_other_runnable() const -> bool;
    auto fiber_create(std::uint32_t args, std::uint32_t func, std::uint32_t nargs,
                      bool is_thread) -> std::uint32_t;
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

    auto check_range(std::uint64_t addr, std::uint32_t n) -> bool;
    [[nodiscard]] auto load_mem(std::uint32_t addr, std::uint32_t offset, std::uint32_t n)
        -> std::uint64_t;
    auto store_mem(std::uint32_t addr, std::uint32_t offset, std::uint32_t n, std::uint64_t v)
        -> void;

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

    wasm::WasmModule module_{};
    /// 线性内存走 cupel.rt（§4/§21.6）：64 KiB 页语义 + 末尾警戒页毒化都收敛在那里，
    /// 解释器只负责"先 in_bounds 再读写"，不再自己索引 vector。
    std::vector<std::uint64_t> globals_{};
    RunStats stats_{};

    // —— 执行期状态（run 开始时清空）——
    std::vector<std::unique_ptr<std::fstream>> files_{};
    /// 宿主侧有序表（std::map<K,V> 的句柄是 1 起的下标；v0.3 键限 string、值限 i64）。
    std::vector<std::map<std::string, std::int64_t>> maps_{};
    /// 宿主侧有序集合（std::set<i64> 的句柄是 1 起的下标）。
    std::vector<std::set<std::int64_t>> sets_{};
    /// 命令行参数（main(args) 用）。
    std::vector<std::string> argv_{};
    std::uint32_t argv_header_{0};
    /// thread_begin 保存的非 shared 全局快照栈（嵌套 spawn 安全）。
    // —— 宿主互操作（§9）——

public:
    /// 绑定宿主注册表：`schema` 决定"哪些导入合法"，`invoker` 负责真正调用。
    /// 两者一起给：只给 schema 会让合法导入调用到空实现（静默返回 0）。
    void bind_host(const abi::HostSchema* schema, abi::HostInvoker invoker) {
        host_schema_ = schema;
        host_invoker_ = std::move(invoker);
        init_host_ctx();
        resolve_host_imports();
    }

    /// 构造一次 HostContext（捕获 this 的 6 个回调），之后每次宿主调用复用。
    void init_host_ctx() {
        host_ctx_ = abi::HostContext{};
        host_ctx_.read_string = [this](std::uint32_t hdr) -> std::string {
            std::string_view v{};
            if (!str_view(hdr, v)) return {};
            return std::string{v};
        };
        host_ctx_.alloc_string = [this](std::string_view s) { return alloc_string(s); };
        host_ctx_.post_callback = [this](std::uint32_t func,
                                          std::span<const std::uint64_t> a) {
            PendingCallback cb{};
            cb.func = func;
            cb.args.assign(a.begin(), a.end());
            ctx_.pending_callbacks.push_back(std::move(cb));
        };
        host_ctx_.root_handle = [this](std::uint32_t h) {
            std::lock_guard lk(gc_thread_->mu);
            shared_->gc_roots.insert(h);
        };
        host_ctx_.unroot_handle = [this](std::uint32_t h) {
            std::lock_guard lk(gc_thread_->mu);
            shared_->gc_roots.erase(h);
        };
        host_ctx_.is_live = [this](std::uint32_t h) {
            std::lock_guard lk(gc_thread_->mu);
            const auto it = shared_->gc_index.find(h);
            return it != shared_->gc_index.end() && !shared_->gc_objects[it->second].freed;
        };
    }

    /// 预解析全部 `cpp.*` 导入：限定名与符号指针缓存到导入下标上。
    void resolve_host_imports() {
        import_qualified_.assign(module_.imports.size(), std::string{});
        import_syms_.assign(module_.imports.size(), nullptr);
        if (host_schema_ == nullptr) return;
        constexpr std::string_view kHostPrefix = "cpp.";
        for (std::size_t i = 0; i < module_.imports.size(); ++i) {
            const auto& imp = module_.imports[i];
            if (!imp.module.starts_with(kHostPrefix)) continue;
            const auto mod = std::string_view{imp.module}.substr(kHostPrefix.size());
            import_qualified_[i] = std::format("{}::{}", mod, imp.name);
            import_syms_[i] = host_schema_->find(import_qualified_[i]);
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

    /// 多个执行体/worker 共享的状态（F4-b2a）：线性内存、堆、宿主同步表、通道表。
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // alignas(64) 隔离 cache line 造成的填充是预期的
#endif
    /// MPMC 无锁队列（Michael-Scott 链表；`std::atomic<std::shared_ptr<node>>`）。
/// 提供方：用户给出的 utils 实现，直接采用——跨 worker 交接执行体是低频但并发的路径，
/// 用无锁队列比「deque + mutex」更符合 AGENTS §0.1「热路径/并发路径必须轻量」。
/// 注意：`pop_chunk`/`pop_all` 用于一次取走一批（减少竞争）。
template <typename T>
class mpmc_queue {
public:
    struct node {
        T value;
        std::atomic<std::shared_ptr<node>> next{nullptr};
        /// 反向指针：work-stealing 需要「从尾部取」（本地 LIFO），单链表做不到，
        /// 所以这里维护双向链。
        std::atomic<std::shared_ptr<node>> prev{nullptr};
        explicit node(T&& val) : value(std::move(val)) {}
        node() : value{} {}
    };

private:
    alignas(64) std::atomic<std::shared_ptr<node>> head;
    alignas(64) std::atomic<std::shared_ptr<node>> tail;
    alignas(64) std::atomic<std::int64_t> m_size{0};

public:
    mpmc_queue() {
        auto dummy = std::make_shared<node>();
        head.store(dummy, std::memory_order_relaxed);
        tail.store(dummy, std::memory_order_relaxed);
    }
    ~mpmc_queue() {
        while (pop()) {}
    }
    mpmc_queue(const mpmc_queue&) = delete;
    auto operator=(const mpmc_queue&) -> mpmc_queue& = delete;
    [[nodiscard]] auto size() const -> std::size_t {
        const auto s = m_size.load(std::memory_order_relaxed);
        return s < 0 ? 0 : static_cast<std::size_t>(s);
    }
    [[nodiscard]] auto empty() const -> bool {
        return head.load(std::memory_order_relaxed) == tail.load(std::memory_order_relaxed);
    }
    template <typename U>
    void push(U&& val) {
        auto new_node = std::make_shared<node>(std::forward<U>(val));
        auto old_tail = tail.load(std::memory_order_relaxed);
        new_node->prev.store(old_tail, std::memory_order_relaxed);
        for (;;) {
            auto next_node = old_tail->next.load(std::memory_order_acquire);
            if (old_tail == tail.load(std::memory_order_relaxed)) {
                if (next_node == nullptr) {
                    std::shared_ptr<node> null_node = nullptr;
                    if (old_tail->next.compare_exchange_weak(null_node, new_node,
                                                            std::memory_order_release,
                                                            std::memory_order_relaxed)) {
                        tail.compare_exchange_strong(old_tail, new_node,
                                                     std::memory_order_release,
                                                     std::memory_order_relaxed);
                        m_size.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                } else {
                    tail.compare_exchange_strong(old_tail, next_node,
                                                 std::memory_order_release,
                                                 std::memory_order_relaxed);
                }
            }
            old_tail = tail.load(std::memory_order_relaxed);
        }
    }
    [[nodiscard]] auto pop() -> std::optional<T> {
        auto old_head = head.load(std::memory_order_relaxed);
        for (;;) {
            auto old_tail = tail.load(std::memory_order_relaxed);
            auto next_node = old_head->next.load(std::memory_order_acquire);
            if (old_head == head.load(std::memory_order_relaxed)) {
                if (old_head == old_tail) {
                    if (next_node == nullptr) return std::nullopt;
                    tail.compare_exchange_strong(old_tail, next_node,
                                                 std::memory_order_release,
                                                 std::memory_order_relaxed);
                } else if (next_node) {
                    if (head.compare_exchange_strong(old_head, next_node,
                                                     std::memory_order_release,
                                                     std::memory_order_relaxed)) {
                        T val = std::move(next_node->value);
                        m_size.fetch_sub(1, std::memory_order_relaxed);
                        old_head->next.store(nullptr, std::memory_order_release);
                        return val;
                    }
                }
            }
            old_head = head.load(std::memory_order_relaxed);
        }
    }
    /// 从**尾部**取（LIFO）：work-stealing 里 victim 自己的取法（最近入队的更可能还在缓存里）。
    [[nodiscard]] auto pop_back() -> std::optional<T> {
        for (;;) {
            auto t = tail.load(std::memory_order_relaxed);
            auto h = head.load(std::memory_order_relaxed);
            if (t == h) return std::nullopt;  // 只有 dummy 节点：空
            auto p = t->prev.load(std::memory_order_acquire);
            if (!p || p == h) return std::nullopt;
            std::shared_ptr<node> expected = t;
            if (p->next.compare_exchange_strong(expected, nullptr,
                                                std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
                tail.compare_exchange_strong(t, p, std::memory_order_release,
                                             std::memory_order_relaxed);
                T val = std::move(t->value);
                m_size.fetch_sub(1, std::memory_order_relaxed);
                return val;
            }
        }
    }
    /// 从尾部取一批（prefetch 用；顺序与 `pop_back` 一致）。
    void pop_back_chunk(std::vector<T>& chunk, std::size_t chunk_size = 256) {
        std::size_t count = 0;
        while (count < chunk_size) {
            auto item = pop_back();
            if (!item) break;
            chunk.push_back(std::move(*item));
            ++count;
        }
    }
    void pop_chunk(std::vector<T>& chunk, std::size_t chunk_size = 256) {
        std::size_t count = 0;
        while (count < chunk_size) {
            auto item = pop();
            if (!item) break;
            chunk.push_back(std::move(*item));
            ++count;
        }
    }
    void pop_all(std::vector<T>& batch) {
        while (auto item = pop()) batch.push_back(std::move(*item));
    }
};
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
        mpmc_queue<void*> steal_pool{};
        /// GC 事件纪元：stop 请求 / deferred / finalizer 入队时 +1。
        /// 执行体每指令只读它（relaxed，一条缓存行只读），变化时才进完整安全点，
        /// 把"每指令 4 次共享原子读 + 两次函数调用"降到一次读 + 本地比较。
        alignas(64) std::atomic<std::uint32_t> gc_epoch{0};
        /// 停车完成通知（§5.4）：每个执行体 park 后 release，STW 方按计数唤醒，
        /// 不再用 1ms 轮询（Mark/Sweep termination 收尾目标 < 0.5ms，TODO §4）。
        alignas(64) std::counting_semaphore<1000000> park_ready{0};
        /// 最近一次 STW 等待耗时（微秒）与轮数，供 gc_stats()/基准观测。
        std::atomic<std::uint64_t> gc_last_stw_us{0};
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
        // GC 数据面（§5）：对象表/索引/自由表/finalizer 队列/统计/root 集。
        std::vector<GcObject> gc_objects{};
        std::unordered_map<std::uint32_t, std::uint32_t> gc_index{};
        std::vector<std::uint32_t> gc_free{};
        std::vector<FinalizerJob> gc_jobs{};
        /// finalizer 队列长度（原子发布）：安全点在每条指令上先读它，
        /// 队列为空时不再每指令去抢 `gc_thread_->mu`（22 worker 下的热点）。
        alignas(64) std::atomic<std::uint32_t> gc_jobs_pending{0};
        std::uint64_t gc_total_bytes{};
        std::uint64_t gc_live_bytes{};
        std::uint32_t gc_runs{};
        std::uint64_t gc_alloc_since{};
        std::unordered_set<std::uint32_t> gc_roots{};
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    std::shared_ptr<SharedState> shared_{std::make_shared<SharedState>()};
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
        if (!slot) slot = std::make_shared<std::counting_semaphore<1000000>>(0);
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
    /// mutator 进度的本地刻度：每 64 条指令才发布一次 steps（跨核 RMW 太贵）。
    std::uint32_t gc_tick_{0};
    /// 已处理到的 GC 事件纪元（每指令比较，避免重复进入安全点）。
    std::uint32_t gc_seen_epoch_{0};

    // —— GC 状态（§5）：数据面 + 并发控制面 ——
    /// 并发 GC 的控制面。放在 unique_ptr 里，Vm 仍可移动（移动前先 join）。
    struct GcThreadState {
        /// AGENTS 0.1 例外：对象表/free 表/内存增长需要在同一临界区里保持一致，
        /// 且临界区内会调用 host_alloc（递归）；尚无法用 atomic/semaphore 安全表达。
        /// 已登记到 docs/deviations.md，并列为 TODO 迁移项（最小化/拆锁）。
        std::recursive_mutex mu{};       ///< 保护对象表 / free 表 / 屏障队列 / finalizer 队列 / 内存增长
        std::thread worker{};            ///< 标记线程（每轮一个，join 后复位）
        std::atomic<int> phase{0};       ///< 0 idle / 1 marking / 2 sweeping
        std::vector<std::uint32_t> barrier{};  ///< SATB 屏障缓冲（mu 保护）
        std::atomic<std::uint64_t> steps{0};   ///< mutator 已执行指令数（重叠判定）
        std::atomic<std::uint32_t> concurrent_cycles{0};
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
        for (unsigned i = 0; i < workers; ++i) {
            queues_.push_back(std::make_unique<WorkerQueue>());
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
        wake_.release(static_cast<std::ptrdiff_t>(threads_.size()));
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
        wake_.release();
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

    void worker_loop(unsigned me) {
        while (true) {
            // stop 后不再依赖 wake token：直接排空队列，空则退出。
            // 否则析构只释放 N 个 token，部分 worker 会在 acquire 上永久阻塞。
            if (!stop_.load(std::memory_order_acquire)) {
                wake_.acquire();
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
    std::counting_semaphore<> wake_{0};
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
        const char* env = std::getenv("CUPEL_WORKERS");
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
template <class I, class F>
[[nodiscard]] auto trunc_in_range(F v) noexcept -> bool {
    const auto d = static_cast<double>(v);
    if (!std::isfinite(d)) return false;
    const auto n = std::trunc(d);
    if constexpr (std::is_signed_v<I>) {
        return n >= static_cast<double>(std::numeric_limits<I>::min()) &&
               n <= static_cast<double>(std::numeric_limits<I>::max());
    } else {
        // 无符号上限不能用 double(max) 比较：double(UINT64_MAX) 会向上取整到 2^64。
        return n > -1.0 && n < 18446744073709551616.0;
    }
}

/// wasm 的 min/max：NaN 传播，±0 取负零（fmin/fmax 语义不同，不能用 std::min）。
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

    Vm vm;
    vm.module_ = std::move(module);
    if (auto st = vm.instantiate()) return std::unexpected(*st);
    return vm;
}

auto Vm::fork_for_thread() const -> Vm {
    Vm vm;
    vm.module_ = module_;
    vm.shared_ = shared_;
    vm.host_schema_ = host_schema_;
    vm.host_invoker_ = host_invoker_;
    vm.globals_ = globals_;
    vm.argv_ = argv_;
    vm.argv_header_ = 0;
    for (std::size_t i = 0; i < vm.globals_.size(); ++i) {
        if (i < shared_->shared_global.size() && shared_->shared_global[i]) continue;
        if (i < module_.globals.size()) vm.globals_[i] = module_.globals[i].init;
    }
    if (shared_->shared_values.size() != globals_.size()) {
        shared_->shared_values = globals_;
    }
    return vm;
}

auto Vm::instantiate() -> Status {
    shared_ = std::make_shared<SharedState>();
    // 1) 线性内存：页数上限来自 memory 段（未声明 max 时按规范上限 65536 页）
    std::uint32_t min_pages = 0;
    std::uint32_t max_pages = rt::kMaxPages;
    if (module_.has_memory) {
        if (module_.memory_min_pages > rt::kMaxPages) {
            return failure(ErrCode::wasm_bad_section, SourcePos{},
                           std::format("初始内存页数 {} 超过规范上限 {}", module_.memory_min_pages,
                                       rt::kMaxPages));
        }
        min_pages = module_.memory_min_pages;
        if (module_.memory_max_pages != 0) max_pages = module_.memory_max_pages;
        if (max_pages > rt::kMaxPages) max_pages = rt::kMaxPages;
        if (min_pages > max_pages) {
            return failure(ErrCode::wasm_bad_section, SourcePos{},
                           std::format("内存下限 {} 页大于上限 {} 页", min_pages, max_pages));
        }
    }
    shared_->memory = rt::LinearMemory{min_pages, max_pages};

    // 2) 数据段（越界即实例化失败，规范要求 trap）
    for (const auto& seg : module_.data) {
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
    globals_.reserve(module_.globals.size());
    for (const auto& g : module_.globals) globals_.push_back(g.init);

    // 3.5) 函数表：元素段把函数索引写进槽位，其余槽保持"未初始化"
    table_funcs_.clear();
    funcref_funcs_.clear();
    if (!module_.tables.empty()) {
        table_funcs_.assign(module_.tables[0].min, kNoFunc);
        if (module_.tables.size() > 1) funcref_funcs_.assign(module_.tables[1].min, kNoFunc);
        for (const auto& seg : module_.elems) {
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
                return failure(ErrCode::wasm_bad_section, SourcePos{},
                               std::format("元素段越出函数表范围（表 {}，偏移 {}，{} 项，表大小 {}）",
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
    for (auto g : module_.shared_globals) {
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
    gc_stress_ = std::getenv("CUPEL_GC_STRESS") != nullptr;
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    const auto* e = module_.find_export(entry);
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
    if (!raw) return std::unexpected(raw.error());

    const auto& ft = module_.func_type(e->index);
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
    if (func_index >= module_.imported_func_count() + module_.funcs.size()) {
        return fail<std::uint64_t>(ErrCode::rt_trap, SourcePos{},
                                   std::format("函数索引 {} 超出范围", func_index));
    }
    if (func_index < module_.imported_func_count()) {
        return fail<std::uint64_t>(ErrCode::rt_missing_import, SourcePos{},
                                   std::format("函数 {} 是导入函数，不能作为入口", func_index));
    }
    const auto& ft = module_.funcs[func_index - module_.imported_func_count()].type;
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

// ---------------------------------------------------------------------------
// 帧
// ---------------------------------------------------------------------------

auto Vm::finish_frame(std::uint64_t& result) -> bool {
    auto& top = ctx_.frames.back();
    const auto arity = top.fn->type.results.size();
    if (arity != 0 && ctx_.stack.size() <= top.stack_base) {
        ctx_.trap = Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                           "函数返回时操作数栈为空（缺少返回值）"};
        ctx_.frames.clear();
        return true;
    }
    const auto rv = arity != 0 ? ctx_.stack.back() : std::uint64_t{0};
    const auto rv_tag = arity != 0 ? ctx_.stack_tags.back() : std::uint8_t{0};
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
        result = rv;
        return true;
    }
    if (arity != 0) push(rv, rv_tag != 0);
    return false;
}

void Vm::save_current_fiber() {
    if (current_fiber_ < fibers_.size()) {
        if (fibers_[current_fiber_]->is_thread) {
            fibers_[current_fiber_]->globals = globals_;
        } else {
            base_globals_ = globals_;
        }
        fibers_[current_fiber_]->ctx = std::move(ctx_);
    }
}

auto Vm::switch_to_runnable() -> bool {
    const bool was_done = ctx_.frames.empty() || ctx_.trap.has_value();
    if (was_done) {
        // 当前执行体已结束：先落盘并标记 done，等待它的 join 才能被唤醒。
        save_current_fiber();
        if (current_fiber_ < fibers_.size()) fibers_[current_fiber_]->done = true;
    }
    // 先找目标；找不到且当前未结束时绝不能动 ctx_（否则调用方持有的 fr 引用会悬垂）。
    std::size_t target = fibers_.size();
    for (std::size_t k = 1; k < fibers_.size(); ++k) {
        const auto idx = (current_fiber_ + k) % fibers_.size();
        if (idx == current_fiber_) continue;
        const auto& f = *fibers_[idx];
        if (f.done || f.ctx.frames.empty()) continue;
        if (f.waiting_on != 0) {
            const auto t = f.waiting_on - 1;
            if (t < fibers_.size() && !fibers_[t]->done) continue;
        }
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
        const auto& f = *fibers_[i];
        if (f.done || f.ctx.frames.empty()) continue;
        if (f.waiting_on != 0) {
            const auto t = f.waiting_on - 1;
            if (t < fibers_.size() && !fibers_[t]->done) continue;
        }
        return true;
    }
    return false;
}

auto Vm::fiber_create(std::uint32_t args, std::uint32_t func, std::uint32_t nargs,
                      bool is_thread) -> std::uint32_t {
    const auto imported = module_.imported_func_count();
    const auto total = imported + static_cast<std::uint32_t>(module_.funcs.size());
    if (func < imported || func >= total) return 0;
    const auto& callee = module_.funcs[func - imported];
    if (is_thread) {
        auto task = std::make_shared<SharedState::ThreadTask>();
        shared_->thread_tasks.push_back(task);
        auto worker = std::make_shared<Vm>(fork_for_thread());
        std::vector<std::uint64_t> argv(nargs);
        for (std::uint32_t i = 0; i < nargs; ++i) {
            argv[i] = load_mem(args, i * 8u, 8);
        }
        const auto fidx = func;
        const auto token = kThreadTokenBit | static_cast<std::uint32_t>(shared_->thread_tasks.size());
        shared_->threads_pending.fetch_add(1, std::memory_order_acq_rel);
        if (t_on_worker) {
            // 嵌套 spawn：没有空闲 worker 可等，直接在独立 Vm 上同步跑完。
            (void)worker->invoke(fidx, argv);
            shared_->threads_pending.fetch_sub(1, std::memory_order_acq_rel);
            task->done.release();
            return token;
        }
        auto shared = shared_;
        default_worker_pool().submit(
            [worker = std::move(worker), fidx, argv = std::move(argv), task,
             shared]() mutable {
                const bool prev = t_on_worker;
                t_on_worker = true;
                shared->workers_active.fetch_add(1, std::memory_order_acq_rel);
                (void)worker->invoke(fidx, argv);
                if (shared->workers_active.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    // 最后一个 worker 退出：推进纪元，让主执行体在下一个安全点补做 deferred GC。
                    shared->gc_epoch.fetch_add(1, std::memory_order_release);
                }
                shared->threads_pending.fetch_sub(1, std::memory_order_acq_rel);
                t_on_worker = prev;
                task->done.release();
            });
        return token;
    }
    FiberState f{};
    f.is_thread = is_thread;
    if (is_thread) {
        f.globals = globals_;
        for (std::size_t i = 0; i < f.globals.size(); ++i) {
            if (i < shared_->shared_global.size() && shared_->shared_global[i]) continue;
            if (i < module_.globals.size()) f.globals[i] = module_.globals[i].init;
        }
    }
    f.ctx.locals.assign(callee.total_locals(), 0);
    f.ctx.local_tags.assign(callee.total_locals(), 0);
    for (std::uint32_t i = 0; i < nargs && i < callee.type.params.size(); ++i) {
        f.ctx.locals[i] = load_mem(args, i * 8u, 8);
    }
    f.ctx.frames.push_back(Frame{&callee, 0, 0, 0, 0});
    f.id = next_fiber_id_++;
    f.worker_id = 0;
    fibers_.push_back(std::make_unique<FiberState>(std::move(f)));
    return static_cast<std::uint32_t>(fibers_.size());
}

void Vm::start_host_callback() {
    if (ctx_.pending_callbacks.empty()) return;
    auto cb = std::move(ctx_.pending_callbacks.front());
    ctx_.pending_callbacks.erase(ctx_.pending_callbacks.begin());
    const auto imported = module_.imported_func_count();
    const auto total = imported + static_cast<std::uint32_t>(module_.funcs.size());
    if (cb.func < imported || cb.func >= total) return;
    const auto& callee = module_.funcs[cb.func - imported];
    const auto local_base = static_cast<std::uint32_t>(ctx_.locals.size());
    const auto stack_base = static_cast<std::uint32_t>(ctx_.stack.size());
    ctx_.locals.resize(local_base + callee.total_locals(), 0);
    ctx_.local_tags.resize(local_base + callee.total_locals(), 0);
    const auto n = std::min<std::size_t>(cb.args.size(), callee.type.params.size());
    for (std::size_t k = 0; k < n; ++k) ctx_.locals[local_base + k] = cb.args[k];
    ctx_.frames.push_back(
        Frame{&callee, 0, local_base, static_cast<std::uint32_t>(ctx_.ctrls.size()), stack_base});
    ctx_.host_callback_base = local_base;
}

// ---------------------------------------------------------------------------
// 宿主导入（§9 ABI）
// ---------------------------------------------------------------------------

void Vm::append_output(std::string_view s) {
    while (shared_->out_lock.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    shared_->output.append(s);
    shared_->out_lock.clear(std::memory_order_release);
}

void Vm::append_output(char c) {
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
    const auto dst = host_alloc(n + abi::kStringLenBytes + 1);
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
    const auto dst = host_alloc(n + abi::kStringLenBytes + 1);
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
        if (!slot) slot = std::make_unique<std::mutex>();
        return slot.get();
    }
    if (handle > shared_->mutexes.size()) return nullptr;
    return shared_->mutexes[handle - 1].get();
}

auto Vm::host_alloc(std::uint32_t size) -> std::uint32_t {
    // 内存增长可能与后台标记线程的载荷扫描重叠：用 GC 锁串行化（递归锁，
    // gc_alloc 已持锁时不会自锁）。
    std::lock_guard lk(gc_thread_->mu);
    shared_->lock_mem();
    constexpr std::uint64_t kAlign = 8;
    const std::uint64_t begin =
        (static_cast<std::uint64_t>(shared_->heap_top) + kAlign - 1) / kAlign * kAlign;
    const std::uint64_t end = begin + size;
    if (end > shared_->memory.size_bytes()) {
        const std::uint64_t shortfall = end - shared_->memory.size_bytes();
        const auto need = static_cast<std::uint32_t>((shortfall + rt::kPageSize - 1) / rt::kPageSize);
        if (shared_->memory.grow(need) < 0) {
            shared_->unlock_mem();
            ctx_.trap = failure(ErrCode::rt_oob, SourcePos{},
                            std::format("堆耗尽：申请 {} 字节，线性内存已到上限", size));
            return 0;
        }
    }
    shared_->heap_top = static_cast<std::uint32_t>(end);
    shared_->unlock_mem();
    // 堆只上长、从不复用：原区尾与新页都由 LinearMemory 建成时清零，
    // 所以这里不需要再写一遍 0（省掉一次全区间 memset）。
    return static_cast<std::uint32_t>(begin);
}

// ---------------------------------------------------------------------------
// 托管堆（§5）：标记-清除 + 保守根扫描 + 安全点 finalizer
// ---------------------------------------------------------------------------

// ============================================================================
// 并发 GC（§5.1）：SATB 屏障 + 快照根 + 后台标记 + 并发清扫
// ============================================================================

Vm::~Vm() { gc_join(); }
Vm::Vm(Vm&& other) noexcept = default;
auto Vm::operator=(Vm&& other) noexcept -> Vm& = default;

auto Vm::gc_alloc(std::uint32_t size, std::uint32_t fin, std::uint32_t layout)
    -> std::uint32_t {
    // GC stress：在分配**之前**每 64 次启动一轮异步回收，放大写屏障/根覆盖问题。
    // 不能放返回前——新对象还没被调用方存入根，同步回收会把它清掉。
    if (gc_stress_ && (++gc_stress_tick_ % 64u) == 0) gc_start_async();
    if (size == 0) size = 4;
    size = (size + 7u) & ~7u;
    std::uint32_t payload = 0;
    bool should_start = false;
    bool assisting = false;
    {
        std::lock_guard lk(gc_thread_->mu);
        const auto phase = gc_thread_->phase.load(std::memory_order_relaxed);
        const bool concurrent = phase != 0;
        assisting = phase == 1;

        std::uint32_t idx = 0xFFFF'FFFFu;
        for (std::size_t k = 0; k < shared_->gc_free.size(); ++k) {
            const auto cand = shared_->gc_free[k];
            if (shared_->gc_objects[cand].size < size) continue;
            idx = cand;
            shared_->gc_free.erase(shared_->gc_free.begin() + static_cast<std::ptrdiff_t>(k));
            break;
        }

        if (idx != 0xFFFF'FFFFu) {
            payload = shared_->gc_objects[idx].offset;
            shared_->gc_objects[idx].size = size;
            shared_->gc_objects[idx].fin = fin;
            shared_->gc_objects[idx].layout = layout;
            // 标记/清扫期间新分配的对象一律先当黑色：本轮还没扫描它，
            // 不能让 sweep 把它当白对象回收（下一轮开始时会统一清零重标）。
            shared_->gc_objects[idx].marked = concurrent;
            shared_->gc_objects[idx].pending_final = false;
            shared_->gc_objects[idx].freed = false;
        } else {
            const auto base = host_alloc(size + abi::kGcHeaderBytes);
            if (ctx_.trap) return 0;
            payload = base + abi::kGcHeaderBytes;
            GcObject o{};
            o.offset = payload;
            o.size = size;
            o.fin = fin;
            o.layout = layout;
            o.marked = concurrent;
            shared_->gc_objects.push_back(o);
            idx = static_cast<std::uint32_t>(shared_->gc_objects.size() - 1);
            shared_->gc_index[payload] = idx;
        }

        for (std::uint32_t k = 0; k < size; k += 4) shared_->memory.write(payload + k, 4, 0);
        shared_->memory.write(payload - abi::kGcHeaderBytes, 4, size);
        shared_->memory.write(payload - abi::kGcHeaderBytes + 4, 4, 0);
        shared_->memory.write(payload - abi::kGcHeaderBytes + 8, 4, fin);
        shared_->memory.write(payload - abi::kGcHeaderBytes + 12, 4, 0);

        shared_->gc_total_bytes += size;
        shared_->gc_live_bytes += size;
        shared_->gc_alloc_since += size;
        should_start = !concurrent && shared_->gc_alloc_since >= gc_thread_->goal_bytes;
    }
    // GOGC 触发是**异步**的：启动后台标记后立刻返回，mutator 继续执行。
    if (should_start) gc_start_async();
    // 分配者 assist：标记期按分配量分摊标记工作（§5.2）。
    if (assisting) gc_assist(size);
    return payload;
}

void Vm::gc_mark_word(std::uint64_t w) {
    const auto h = static_cast<std::uint32_t>(w & 0xFFFF'FFFFull);
    if (h == 0) return;
    gc_thread_->gray.push_back(h);  // 调用方持锁（快照根）
}

void Vm::gc_barrier_range(std::uint32_t addr, std::uint32_t n) {
    if (gc_thread_->phase.load(std::memory_order_acquire) != 1) return;
    std::lock_guard lk(gc_thread_->mu);
    if (gc_thread_->phase.load(std::memory_order_relaxed) != 1) return;
    // SATB：覆盖前把旧字记下来（新值由调用方在写后再次调用本函数记录）。
    const auto base = static_cast<std::uint64_t>(addr);
    if (!shared_->memory.in_bounds(base, n)) return;
    for (std::uint32_t k = 0; k + 4 <= n; k += 4) {
        const auto w = static_cast<std::uint32_t>(shared_->memory.read(base + k, 4));
        if (w != 0) gc_thread_->barrier.push_back(w);
    }
}

void Vm::gc_mark_roots_of(Vm& v) {
        // 根快照（§5.3）：全局 + 所有帧局部 + 操作数栈 + 活动异常载荷。
        // 全局：gcmap 给出句柄位图时只扫列出的槽；局部/操作数栈仍保守（F3 剩余）。
        if (v.module_.gc_global_map) {
            for (auto gi : v.module_.gc_global_handles) {
                if (gi < v.globals_.size()) gc_mark_word(v.globals_[gi]);
            }
        } else {
            for (auto w : v.globals_) gc_mark_word(w);
        }
        // 帧局部：有 gcmap 的函数只扫句柄局部槽；没有元数据的函数保守扫整段。
        if (!v.module_.gc_func_locals.empty()) {
            const auto imported = v.module_.imported_func_count();
            for (std::size_t fi = 0; fi < v.ctx_.frames.size(); ++fi) {
                const auto& fr = v.ctx_.frames[fi];
                const auto start = fr.local_base;
                const auto end = fi + 1 < v.ctx_.frames.size() ? v.ctx_.frames[fi + 1].local_base
                                                          : static_cast<std::uint32_t>(v.ctx_.locals.size());
                const auto func_index =
                    static_cast<std::uint32_t>(fr.fn - v.module_.funcs.data()) + imported;
                const wasm::GcFuncLocals* loc = nullptr;
                for (const auto& e : v.module_.gc_func_locals) {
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
    {
        std::lock_guard lk(gc_thread_->mu);
        if (gc_thread_->phase.load(std::memory_order_relaxed) != 0) return;
        for (auto& o : shared_->gc_objects) {
            if (!o.freed && !o.pending_final) o.marked = false;
        }
        gc_thread_->barrier.clear();
        gc_thread_->gray.clear();
        gc_thread_->assist_active = 0;
        for (Vm* v : shared_->vms) {
            if (v != nullptr) gc_mark_roots_of(*v);
        }
        gc_thread_->mark_start_steps = gc_thread_->steps.load(std::memory_order_relaxed);
        gc_thread_->phase.store(1, std::memory_order_release);
    }
    if (gc_thread_->worker.joinable()) gc_thread_->worker.join();
    gc_thread_->worker = std::thread(&Vm::gc_mark_worker, this);
}

void Vm::gc_join() {
    if (gc_thread_ != nullptr && gc_thread_->worker.joinable()) gc_thread_->worker.join();
}

void Vm::gc_collect() {
    gc_start_async();
    gc_join();
}

auto Vm::gc_stats() -> GcStats {
    std::lock_guard lk(gc_thread_->mu);
    return GcStats{shared_->gc_total_bytes, shared_->gc_live_bytes, gc_thread_->goal_bytes, shared_->gc_runs,
                   gc_thread_->concurrent_cycles.load(std::memory_order_relaxed),
                   gc_thread_->assist_marks,
                   gc_thread_->assist_calls,
                   shared_->gc_last_stw_us.load(std::memory_order_relaxed),
                   shared_->gc_stw_runs.load(std::memory_order_relaxed),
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
    std::lock_guard lk(ts.mu);
    const auto it = shared_->gc_index.find(h);
    if (it == shared_->gc_index.end()) return;
    auto& o = shared_->gc_objects[it->second];
    if (o.freed || o.pending_final || o.marked) return;
    o.marked = true;
    if (!shared_->memory.in_bounds(h, o.size)) return;
    // 有 gcmap → 只扫描登记过的句柄字段/容器；没有 → 旧模块保守回退。
    if (o.layout != 0 && o.layout <= module_.gc_layouts.size()) {
        for (const auto& f : module_.gc_layouts[o.layout - 1]) {
            if (f.kind == 0) {
                if (f.offset + 4u > o.size) continue;
                const auto w = static_cast<std::uint32_t>(shared_->memory.read(h + f.offset, 4));
                if (w != 0) ts.gray.push_back(w);
            } else {
                if (f.offset + 12u > o.size) continue;
                gc_trace_vector(h + f.offset, f.kind == 1 ? 1u : f.depth, ts.gray);
            }
        }
        return;
    }
    // 保守回退：扫描载荷里的每个 4 字节字。
    for (std::uint32_t k = 0; k + 4 <= o.size; k += 4) {
        const auto w = static_cast<std::uint32_t>(shared_->memory.read(h + k, 4));
        if (w != 0) ts.gray.push_back(w);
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
            std::lock_guard lk(ts.mu);
            if (ts.phase.load(std::memory_order_relaxed) != 1) break;
            if (ts.gray.empty()) {
                if (ts.barrier.empty()) break;
                ts.gray.swap(ts.barrier);
            }
            h = ts.gray.back();
            ts.gray.pop_back();
            ts.assist_active += 1;
            ts.assist_marks += 1;
            have = true;
        }
        if (have) gc_mark_handle(h);
        {
            std::lock_guard lk(ts.mu);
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
        {
            std::lock_guard lk(ts.mu);
            if (!ts.gray.empty()) {
                h = ts.gray.back();
                ts.gray.pop_back();
                have = true;
            } else if (!ts.barrier.empty()) {
                ts.gray.swap(ts.barrier);
            } else if (ts.assist_active == 0) {
                // 标记结束：切到 sweep（与 mutator 的分配用同一把锁串行化）。
                ts.phase.store(2, std::memory_order_release);
                for (std::size_t i = 0; i < shared_->gc_objects.size(); ++i) {
                    auto& o = shared_->gc_objects[i];
                    if (o.freed || o.pending_final || o.marked) continue;
                    if (o.fin != 0) {
                        o.pending_final = true;
                        shared_->gc_live_bytes = shared_->gc_live_bytes > o.size ? shared_->gc_live_bytes - o.size : 0;
                        shared_->gc_jobs.push_back(FinalizerJob{o.fin, o.offset});
                        shared_->gc_jobs_pending.fetch_add(1, std::memory_order_release);
                        // 推进纪元：各执行体下一个安全点会来处理队列（常态每指令只读纪元）。
                        shared_->gc_epoch.fetch_add(1, std::memory_order_release);
                    } else {
                        gc_release_block(o.offset);
                    }
                }
                shared_->gc_runs += 1;
                shared_->gc_alloc_since = 0;
                // GOGC（§5.2）：下一轮的分配目标 = 本轮存活 × (100+GOGC)/100，下限 64 KiB。
                auto goal = shared_->gc_live_bytes +
                            shared_->gc_live_bytes * ts.gogc_percent / 100;
                if (goal < 64u * 1024u) goal = 64u * 1024u;
                ts.goal_bytes = goal;
                ts.phase.store(0, std::memory_order_release);
                finished = true;
            }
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
    const auto buf = host_alloc(static_cast<std::uint32_t>(bytes));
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
    std::lock_guard lk(gc_thread_->mu);
    const auto it = shared_->gc_index.find(offset);
    if (it == shared_->gc_index.end()) return;
    auto& o = shared_->gc_objects[it->second];
    if (o.freed) return;
    if (o.marked || !o.pending_final) {
        shared_->gc_live_bytes = shared_->gc_live_bytes > o.size ? shared_->gc_live_bytes - o.size : 0;
    }
    o.freed = true;
    o.pending_final = false;
    o.marked = false;
    shared_->gc_free.push_back(it->second);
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
    shared_->gc_parked.fetch_add(1, std::memory_order_acq_rel);
    // 先让计数对 STW 方可见，再通知：STW 方被唤醒后重查 gc_parked。
    shared_->park_ready.release();
    gc_park_sem_->acquire();
    shared_->gc_parked.fetch_sub(1, std::memory_order_acq_rel);
}

void Vm::gc_stw_collect() {
    if (stw_owner_) return;
    stw_owner_ = true;
    shared_->gc_stop_request.store(true, std::memory_order_release);
    shared_->gc_epoch.fetch_add(1, std::memory_order_release);
    std::size_t expected = 0;
    {
        while (shared_->vm_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
        expected = shared_->vms.size();
        shared_->vm_lock.clear(std::memory_order_release);
    }
    // 停车到齐用信号量唤醒（不再 1ms 轮询）：每个执行体 park 后 release 一次，
    // 这里按"还需几台"消耗 token；超时上限仍是 200ms（否则回退 deferred）。
    bool stopped = false;
    const auto stw_begin = std::chrono::steady_clock::now();
    std::size_t need = expected > 1 ? expected - 1 : 0;
    while (true) {
        if (static_cast<std::size_t>(shared_->gc_parked.load(std::memory_order_acquire)) + 1 >=
            expected) {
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
    shared_->gc_stw_runs.fetch_add(1, std::memory_order_relaxed);
    if (stopped) {
        gc_start_async();  // stw_owner_ 为真：绕开 deferred，正常标记
        gc_join();
    } else {
        shared_->gc_deferred.store(true, std::memory_order_release);
        shared_->gc_epoch.fetch_add(1, std::memory_order_release);
    }
    shared_->gc_stop_request.store(false, std::memory_order_release);
    {
        while (shared_->vm_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
        for (auto* v : shared_->vms) {
            if (v != nullptr) v->gc_park_sem_->release();
        }
        shared_->vm_lock.clear(std::memory_order_release);
    }
    stw_owner_ = false;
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
        std::lock_guard lk(gc_thread_->mu);
        if (shared_->gc_jobs.empty()) return;  // 计数可能领先于可见队列：下一轮再取
        job = shared_->gc_jobs.front();
        shared_->gc_jobs.erase(shared_->gc_jobs.begin());
        shared_->gc_jobs_pending.fetch_sub(1, std::memory_order_acq_rel);
    }
    const auto imported = module_.imported_func_count();
    const auto total = imported + static_cast<std::uint32_t>(module_.funcs.size());
    if (job.fn < imported || job.fn >= total) {
        gc_release_block(job.handle);  // finalizer 索引无效：直接释放，不让内存泄漏
        return;
    }
    const auto& callee = module_.funcs[job.fn - imported];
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

auto Vm::invoke_host(std::uint32_t import_index) -> Status {
    const auto& imp = module_.imports[import_index];
    if (imp.module != abi::kRuntimeModule) {
        // 宿主模块（§9）：`cpp.<mod>`。先看注册表里有没有这个符号——没有就是
        // 链接错误（E_LINK_0500），不是运行错误：宿主该做的是补注册，不是改脚本。
        constexpr std::string_view kHostPrefix = "cpp.";
        if (!imp.module.starts_with(kHostPrefix)) {
            return failure(ErrCode::rt_missing_import, SourcePos{},
                           std::format("未知导入模块 '{}'（运行时只提供 '{}'，宿主模块必须以 "
                                       "'cpp.' 开头）",
                                       imp.module, abi::kRuntimeModule));
        }
        const auto mod = std::string_view{imp.module}.substr(kHostPrefix.size());
        const auto* sym = import_index < import_syms_.size() ? import_syms_[import_index] : nullptr;
        if (sym == nullptr || host_invoker_ == nullptr) {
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
        std::array<std::uint64_t, 8> small_args{};
        std::vector<std::uint64_t> big_args{};
        std::uint64_t* aptr = small_args.data();
        if (nargs > small_args.size()) {
            big_args.resize(nargs);
            aptr = big_args.data();
        }
        for (std::size_t i = nargs; i-- > 0;) aptr[i] = pop();
        std::uint64_t r{};
        try {
            // HostContext 只在 bind_host 时构造一次（6 个 std::function 逐调用构造
            // 是 §9.8 预算里剩余的主要固定成本），这里只切换 TLS 指针。
            auto* prev = abi::tls_host_ctx;
            abi::tls_host_ctx = &host_ctx_;
            std::uint64_t out{};
            try {
                out = host_invoker_(mod, imp.name,
                                    std::span<const std::uint64_t>{aptr, nargs});
            } catch (...) {
                abi::tls_host_ctx = prev;
                throw;
            }
            abi::tls_host_ctx = prev;
            r = out;
        } catch (const std::exception& ex) {
            abi::tls_host_ctx = nullptr;
            return failure(ErrCode::rt_trap, SourcePos{},
                           std::format("宿主函数 '{}::{}' 抛出异常：{}", mod, imp.name,
                                       ex.what()));
        } catch (...) {
            abi::tls_host_ctx = nullptr;
            return failure(ErrCode::rt_trap, SourcePos{},
                           std::format("宿主函数 '{}::{}' 抛出未知异常", mod, imp.name));
        }
        if (!ft.results.empty()) push(r);
        return std::nullopt;
    }
    for (const auto rt : {abi::Rt::print_str, abi::Rt::print_i32, abi::Rt::print_i64,
                          abi::Rt::print_f64, abi::Rt::print_bool, abi::Rt::print_nl,
                          abi::Rt::trap, abi::Rt::file_open, abi::Rt::file_write,
                          abi::Rt::file_close, abi::Rt::file_is_open, abi::Rt::str_size,
                          abi::Rt::mutex_new, abi::Rt::mutex_lock, abi::Rt::mutex_unlock,
                          abi::Rt::alloc, abi::Rt::str_concat, abi::Rt::str_eq,
                          abi::Rt::str_to_i64, abi::Rt::mem_copy, abi::Rt::print_f64_fixed,
                          abi::Rt::str_from_i64, abi::Rt::str_to_f64,
                          abi::Rt::map_new, abi::Rt::map_size, abi::Rt::map_add,
                          abi::Rt::map_get, abi::Rt::map_key_at, abi::Rt::map_val_at,
                          abi::Rt::str_split_ws, abi::Rt::file_read_all, abi::Rt::str_cmp,
                          abi::Rt::gc_alloc, abi::Rt::gc_collect, abi::Rt::gc_live_bytes,
                          abi::Rt::gc_total_bytes, abi::Rt::gc_count,
                          abi::Rt::gc_phase,
                          abi::Rt::gc_concurrent_cycles, abi::Rt::vector_clone, abi::Rt::gc_tag_handle, abi::Rt::fiber_new, abi::Rt::select_wait, abi::Rt::fiber_join, abi::Rt::atomic_rmw, abi::Rt::str_find, abi::Rt::str_substr, abi::Rt::str_starts_with, abi::Rt::str_ends_with, abi::Rt::str_contains, abi::Rt::str_replace, abi::Rt::str_trim, abi::Rt::str_trim_left, abi::Rt::str_trim_right, abi::Rt::str_count, abi::Rt::str_replace_first, abi::Rt::str_replace_last, abi::Rt::str_find_last_of, abi::Rt::str_find_first_of, abi::Rt::str_find_first_not_of, abi::Rt::str_find_last_not_of, abi::Rt::str_compare, abi::Rt::str_upper, abi::Rt::str_lower, abi::Rt::str_insert, abi::Rt::str_erase, abi::Rt::str_split_sep, abi::Rt::str_split_limit, abi::Rt::str_find_from, abi::Rt::str_rfind, abi::Rt::str_repeat, abi::Rt::atomic_wait, abi::Rt::atomic_notify, abi::Rt::atomic_exchange, abi::Rt::atomic_cas, abi::Rt::atomic_and, abi::Rt::atomic_or, abi::Rt::atomic_xor, abi::Rt::str_pad, abi::Rt::str_pad_fill, abi::Rt::str_from_i64_sign, abi::Rt::str_from_i64_hex_prefix, abi::Rt::str_from_i64_bin_prefix, abi::Rt::str_from_i64_oct_prefix, abi::Rt::str_from_i64_char, abi::Rt::fs_exists, abi::Rt::fs_is_directory, abi::Rt::fs_current_path, abi::Rt::fs_file_size, abi::Rt::fs_create_directory, abi::Rt::fs_remove, abi::Rt::fs_read_text, abi::Rt::fs_write_text, abi::Rt::fs_rename, abi::Rt::fs_copy_file, abi::Rt::env_get, abi::Rt::env_set, abi::Rt::process_id, abi::Rt::process_sleep_ms, abi::Rt::time_now_ms, abi::Rt::time_unix_ms, abi::Rt::fs_read_dir, abi::Rt::fs_join, abi::Rt::fs_parent, abi::Rt::fs_filename, abi::Rt::fs_extension, abi::Rt::fs_stem, abi::Rt::fs_absolute, abi::Rt::fs_is_file, abi::Rt::fs_relative, abi::Rt::fs_canonical, abi::Rt::fs_temp_directory, abi::Rt::fs_remove_all, abi::Rt::fs_copy_directory, abi::Rt::fs_create_directories, abi::Rt::fs_hard_link, abi::Rt::fs_resize_file, abi::Rt::fs_last_write_ms, abi::Rt::fs_is_symlink, abi::Rt::fs_read_symlink, abi::Rt::fs_is_empty, abi::Rt::fs_set_current_path, abi::Rt::net_hostname, abi::Rt::fs_read_lines, abi::Rt::fs_append_text, abi::Rt::fs_write_lines, abi::Rt::env_names, abi::Rt::env_remove, abi::Rt::env_has, abi::Rt::str_from_f64_sci, abi::Rt::str_from_f64_general, abi::Rt::str_from_f64_fixed, abi::Rt::str_from_i64_bin, abi::Rt::str_from_i64_oct, abi::Rt::str_from_i64_hex, abi::Rt::str_from_f64_prec, abi::Rt::str_from_f64, abi::Rt::set_new, abi::Rt::set_insert, abi::Rt::set_contains, abi::Rt::set_size, abi::Rt::set_value_at, abi::Rt::set_erase, abi::Rt::set_clear, abi::Rt::set_values, abi::Rt::map_contains, abi::Rt::map_erase, abi::Rt::map_set, abi::Rt::map_clear, abi::Rt::map_clone, abi::Rt::map_get_or, abi::Rt::map_keys, abi::Rt::map_values, abi::Rt::set_clone, abi::Rt::vector_index_of, abi::Rt::vector_contains, abi::Rt::vector_contains_str, abi::Rt::vector_index_of_str, abi::Rt::vector_reserve, abi::Rt::vector_insert, abi::Rt::vector_erase, abi::Rt::vector_reverse, abi::Rt::vector_swap, abi::Rt::vector_assign, abi::Rt::vector_fill, abi::Rt::vector_grow, abi::Rt::argv_vector, abi::Rt::optional_new, abi::Rt::thread_begin,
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
                std::lock_guard lk(gc_thread_->mu);
                push(shared_->gc_live_bytes);
                return std::nullopt;
            }
            case abi::Rt::gc_total_bytes: {
                std::lock_guard lk(gc_thread_->mu);
                push(shared_->gc_total_bytes);
                return std::nullopt;
            }
            case abi::Rt::gc_count: {
                std::lock_guard lk(gc_thread_->mu);
                push(shared_->gc_runs);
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
            case abi::Rt::trap: {
                const auto code = as_i32(pop());
                auto msg = std::format("脚本调用 trap({})", code);
                // 逻辑回溯：函数索引栈（符号名需 name section，暂未接入）。
                if (!module_.funcs.empty()) {
                    const auto* base = module_.funcs.data();
                    for (std::size_t i = ctx_.frames.size(); i-- > 0;) {
                        const auto* fn = ctx_.frames[i].fn;
                        if (fn == nullptr) continue;
                        const auto idx = static_cast<std::size_t>(fn - base);
                        if (idx < module_.funcs.size()) {
                            const auto abs = idx + module_.imported_func_count();
                            if (abs < module_.func_names.size() &&
                                !module_.func_names[abs].empty()) {
                                msg += std::format("\n  at {}", module_.func_names[abs]);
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
                push(host_alloc(as_u32(pop())));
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
            case abi::Rt::fiber_join: {
                const auto token = as_u32(pop());
                if ((token & kThreadTokenBit) != 0) {
                    const auto idx = (token & ~kThreadTokenBit) - 1u;
                    if (idx < shared_->thread_tasks.size()) {
                        shared_->thread_tasks[idx]->done.acquire();
                    }
                    push(0);
                    return std::nullopt;
                }
                const auto idx = token == 0 ? 0xFFFF'FFFFu : token - 1u;
                if (idx >= fibers_.size() || fibers_[idx]->done) {
                    if (current_fiber_ < fibers_.size()) fibers_[current_fiber_]->waiting_on = 0;
                    push(0);
                    return std::nullopt;
                }
                if (!has_other_runnable()) {
                    return failure(ErrCode::rt_trap, SourcePos{},
                                   "join 等待的执行体永远不会结束（没有其它可运行执行体）");
                }
                if (current_fiber_ < fibers_.size()) fibers_[current_fiber_]->waiting_on = token;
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 8);
                if (ctx_.trap) return ctx_.trap;
                if (n != 0) {
                    std::uint32_t k = 0;
                    for (const auto v : sets_[h - 1]) {
                        store_mem(buf + k * 8, 0, 8, static_cast<std::uint64_t>(v));
                        ++k;
                    }
                }
                const auto hdr = host_alloc(12);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 4);
                if (ctx_.trap) return ctx_.trap;
                for (std::uint32_t k = 0; k < n; ++k) {
                    store_mem(buf + k * 4, 0, 4, handles[k]);
                }
                const auto hdr = host_alloc(12);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * esize);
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
                const auto hdr = host_alloc(12);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * esize);
                if (ctx_.trap) return ctx_.trap;
                if (n != 0) {
                    std::uint32_t k = 0;
                    for (const auto& [key, val] : maps_[h - 1]) {
                        (void)val;
                        if (as_i64key != 0) {
                            const auto v = std::strtoll(key.c_str(), nullptr, 10);
                            store_mem(buf + k * 8, 0, 8, static_cast<std::uint64_t>(v));
                        } else {
                            const auto sh = alloc_string(key);
                            if (ctx_.trap) return ctx_.trap;
                            store_mem(buf + k * 4, 0, 4, sh);
                        }
                        ++k;
                    }
                }
                const auto hdr = host_alloc(12);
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
                const auto buf = host_alloc(newcap * esize);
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
                    const auto ndata = host_alloc(ncap * esize);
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
                for (std::uint32_t i = 0; i < len; ++i) {
                    for (std::uint32_t b = 0; b < esize && b < 8; ++b) {
                        store_mem(data + i * esize + b, 0, 1, value >> (b * 8));
                    }
                }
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
                    data = host_alloc(ncap * esize);
                    if (ctx_.trap) return ctx_.trap;
                    cap = ncap;
                    store_mem(hdr, 0, 4, data);
                    store_mem(hdr, 8, 4, cap);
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
                    const auto nd = host_alloc(ncap * esize);
                    if (ctx_.trap) return ctx_.trap;
                    for (std::uint32_t i = 0; i < len * esize; ++i) {
                        store_mem(nd + i, 0, 1, load_mem(data, i, 1));
                    }
                    data = nd;
                    cap = ncap;
                    store_mem(hdr, 0, 4, data);
                    store_mem(hdr, 8, 4, cap);
                }
                for (std::uint32_t i = len; i > index; --i) {
                    for (std::uint32_t b = 0; b < esize; ++b) {
                        store_mem(data + i * esize + b, 0, 1,
                                  load_mem(data + (i - 1) * esize + b, 0, 1));
                    }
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
                for (std::uint32_t i = index; i + 1 < len; ++i) {
                    for (std::uint32_t b = 0; b < esize; ++b) {
                        store_mem(data + i * esize + b, 0, 1,
                                  load_mem(data + (i + 1) * esize + b, 0, 1));
                    }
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
                const auto dst = host_alloc(total + abi::kStringLenBytes + 1);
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
                const char* v = std::getenv(std::string{name}.c_str());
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 4);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 4);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 4);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 8);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 4);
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
                const char* v = std::getenv(std::string{name}.c_str());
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
                const auto dst = host_alloc(n + abi::kStringLenBytes + 1);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 4);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 4);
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
                const auto buf = n == 0 ? 0u : host_alloc(n * 4);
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
                    if (i < module_.globals.size()) globals_[i] = module_.globals[i].init;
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
                    if ((shared_->workers_active.load(std::memory_order_acquire) > 0 || shared_->threads_pending.load(std::memory_order_acquire) > 0)) {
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
                    if ((shared_->workers_active.load(std::memory_order_acquire) > 0 || shared_->threads_pending.load(std::memory_order_acquire) > 0)) {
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

auto Vm::exec(std::uint32_t entry, std::span<const std::uint64_t> args, RunOptions& opt)
    -> Result<std::uint64_t> {
    const auto imported = module_.imported_func_count();

    ctx_.stack.clear();
    ctx_.stack_tags.clear();
    ctx_.locals.clear();
    ctx_.local_tags.clear();
    ctx_.ctrls.clear();
    ctx_.frames.clear();
    ctx_.handlers.clear();
    ctx_.exns.clear();
    ctx_.trap.reset();
    stats_ = {};
    gc_tick_ = 0;
    // 上一次运行残留的 finalizer 队列不能跨入口：它们指向的对象可能已经被释放。
    gc_join();  // 先把上一轮异步标记收干净，再重置队列/状态
    struct VmScope {
        SharedState* shared;
        Vm* vm;
        ~VmScope() { shared->unregister_vm(vm); }
    } vm_scope{shared_.get(), this};
    shared_->register_vm(this);
    {
        std::lock_guard lk(gc_thread_->mu);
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

    const auto& entry_fn = module_.funcs[entry - imported];
    ctx_.locals.assign(entry_fn.total_locals(), 0);
    ctx_.local_tags.assign(entry_fn.total_locals(), 0);
    for (std::size_t i = 0; i < args.size() && i < ctx_.locals.size(); ++i) ctx_.locals[i] = args[i];
    ctx_.frames.push_back(Frame{&entry_fn, 0, 0, 0, 0});
    stats_.max_frames = 1;

    auto result = std::uint64_t{0};
    fibers_.clear();
    {
        FiberState main_fiber{};
        main_fiber.id = next_fiber_id_++;
        main_fiber.worker_id = 0;
        fibers_.push_back(std::make_unique<FiberState>(std::move(main_fiber)));
    }
    current_fiber_ = 0;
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
        // GC 事件纪元快路径：常态只读一个 relaxed 原子；stop 请求 / deferred /
        // finalizer 入队都会推进纪元，届时才进完整的安全点。正在跑 finalizer 时
        // 每指令仍需检查（它的收尾条件是本地的帧深度）。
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
        // 异步 GC 的"mutator 进度"：标记线程用它判定本轮是否与执行重叠。
        // 每 64 条指令发布一次：每条一次跨核 atomic RMW 在 8+ worker 时是主要争用点。
        if ((++gc_tick_ & 63u) == 0) {
            gc_thread_->steps.fetch_add(64, std::memory_order_relaxed);
        }
        // 标记期的安全点 assist：mutator 每个指令顺带分摊 1 个对象（§5.2）。
        if (gc_thread_->phase.load(std::memory_order_relaxed) == 1) gc_assist(0);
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

        // 执行 br：按标签深度恢复栈并跳到预解析落点。
        const auto do_br = [&] {
            if (ins.b >= ctx_.ctrls.size() - fr.ctrl_base) {
                trap_now(ErrCode::rt_trap, std::format("br 标签深度 {} 越界", ins.b));
                return;
            }
            const auto idx = ctx_.ctrls.size() - 1 - ins.b;
            const auto height = ctx_.ctrls[idx].height;
            const auto arity = ctx_.ctrls[idx].info->arity;
            const auto is_loop = ctx_.ctrls[idx].info->kind == wasm::CtrlInfo::Kind::loop;

            auto saved = std::uint64_t{0};
            auto saved_tag = std::uint8_t{0};
            if (arity != 0) {
                if (ctx_.stack.size() <= height) {
                    trap_now(ErrCode::rt_trap, "br 目标是带返回值结构，但操作数栈为空");
                    return;
                }
                saved = ctx_.stack.back();
                saved_tag = ctx_.stack_tags.back();
            }
            ctx_.stack.resize(height);
            ctx_.stack_tags.resize(height);
            if (arity != 0) push(saved, saved_tag != 0);

            ctx_.ctrls.resize(is_loop ? static_cast<std::size_t>(idx) + 1
                                  : static_cast<std::size_t>(idx));
            fr.pc = ins.a;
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
                if (ctx_.ctrls.size() > fr.ctrl_base) {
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
                if (ins.a >= module_.tags.size()) {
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
                const auto total = imported + static_cast<std::uint32_t>(module_.funcs.size());
                if (target >= total) {
                    trap_now(ErrCode::rt_trap,
                             std::format("call 目标索引 {} 超出函数空间 {}", target, total));
                    break;
                }
                ++fr.pc;  // 返回点
                if (target < imported) {
                    if (auto st = invoke_host(target)) ctx_.trap = *st;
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
                const auto& callee = module_.funcs[target - imported];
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
                stats_.max_frames =
                    std::max(stats_.max_frames, static_cast<std::uint32_t>(ctx_.frames.size()));
                // fr 已失效，此分支结束即重新取 ctx_.frames.back()
                break;
            }
            case wasm::Op::call_indirect: {
                // 栈顶是表槽下标；其下是实参（§8 动态派发）
                const auto slot = as_u32(pop());
                if (ins.b >= module_.tables.size()) {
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
                const auto total = imported + static_cast<std::uint32_t>(module_.funcs.size());
                if (target >= total) {
                    trap_now(ErrCode::rt_trap,
                             std::format("call_indirect 表槽 {} 未初始化", slot));
                    break;
                }
                // 规范 §4.4.8：运行期类型必须与指令的类型索引一致
                if (ins.a >= module_.types.size() ||
                    !(module_.func_type(target) == module_.types[ins.a])) {
                    trap_now(ErrCode::rt_trap,
                             std::format("call_indirect 类型不匹配（表槽 {} → 函数 {}；"
                                         "指令类型 ${} = {}，实际 {}）",
                                         slot, target, ins.a,
                                         ins.a < module_.types.size()
                                             ? module_.types[ins.a].to_string()
                                             : std::string{"<越界>"},
                                         module_.func_type(target).to_string()));
                    break;
                }
                ++fr.pc;
                if (target < imported) {
                    if (auto st = invoke_host(target)) ctx_.trap = *st;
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
                const auto& callee = module_.funcs[target - imported];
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
                stats_.max_frames =
                    std::max(stats_.max_frames, static_cast<std::uint32_t>(ctx_.frames.size()));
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
                    for (auto gi : module_.gc_global_handles) {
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
                push(bits_of_f32(consts.get_f32(ins.a)));
                ++fr.pc;
                break;
            case wasm::Op::f64_const:
                push(bits_of_f64(consts.get_f64(ins.a)));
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

            // —— threads 提案：线性内存 futex（§6.4）——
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
            case wasm::Op::f32_abs:
            case wasm::Op::f32_neg:
            case wasm::Op::f32_ceil:
            case wasm::Op::f32_floor:
            case wasm::Op::f32_trunc:
            case wasm::Op::f32_nearest:
            case wasm::Op::f32_sqrt: {
                const auto a = pop_f32();
                float r = 0.0F;
                switch (ins.op) {
                    case wasm::Op::f32_abs: r = std::fabs(a); break;
                    case wasm::Op::f32_neg: r = -a; break;
                    case wasm::Op::f32_ceil: r = std::ceil(a); break;
                    case wasm::Op::f32_floor: r = std::floor(a); break;
                    case wasm::Op::f32_trunc: r = std::trunc(a); break;
                    case wasm::Op::f32_nearest: r = std::nearbyint(a); break;
                    case wasm::Op::f32_sqrt: r = std::sqrt(a); break;
                    default: break;
                }
                push(bits_of_f32(r));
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
                    case wasm::Op::f32_copysign: r = std::copysign(a, b); break;
                    default: break;
                }
                push(bits_of_f32(r));
                ++fr.pc;
                break;
            }

            // —— f64 运算 ——
            case wasm::Op::f64_abs:
            case wasm::Op::f64_neg:
            case wasm::Op::f64_ceil:
            case wasm::Op::f64_floor:
            case wasm::Op::f64_trunc:
            case wasm::Op::f64_nearest:
            case wasm::Op::f64_sqrt: {
                const auto a = pop_f64();
                double r = 0.0;
                switch (ins.op) {
                    case wasm::Op::f64_abs: r = std::fabs(a); break;
                    case wasm::Op::f64_neg: r = -a; break;
                    case wasm::Op::f64_ceil: r = std::ceil(a); break;
                    case wasm::Op::f64_floor: r = std::floor(a); break;
                    case wasm::Op::f64_trunc: r = std::trunc(a); break;
                    case wasm::Op::f64_nearest: r = std::nearbyint(a); break;
                    case wasm::Op::f64_sqrt: r = std::sqrt(a); break;
                    default: break;
                }
                push(bits_of_f64(r));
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
                    case wasm::Op::f64_copysign: r = std::copysign(a, b); break;
                    default: break;
                }
                push(bits_of_f64(r));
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
                    trap_now(ErrCode::rt_trap, std::format("{} 参数超范围", wasm::op_name(ins.op)));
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
                    trap_now(ErrCode::rt_trap, std::format("{} 参数超范围", wasm::op_name(ins.op)));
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
                    trap_now(ErrCode::rt_trap, std::format("{} 参数超范围", wasm::op_name(ins.op)));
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
                    trap_now(ErrCode::rt_trap, std::format("{} 参数超范围", wasm::op_name(ins.op)));
                    break;
                }
                push(is_s ? static_cast<std::uint64_t>(static_cast<std::int64_t>(v))
                          : static_cast<std::uint64_t>(v));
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
                const auto label = (idx + 1 < labels.size()) ? labels[idx] : labels.back();
                if (label >= ctx_.ctrls.size() - fr.ctrl_base) {
                    trap_now(ErrCode::rt_trap,
                             std::format("br_table 标签深度 {} 越界", label));
                    break;
                }
                const auto cidx = ctx_.ctrls.size() - 1 - label;
                const auto height = ctx_.ctrls[cidx].height;
                const auto arity = ctx_.ctrls[cidx].info->arity;
                const auto is_loop = ctx_.ctrls[cidx].info->kind == wasm::CtrlInfo::Kind::loop;
                std::uint64_t saved_value = 0;
                if (arity == 1 && ctx_.stack.size() > height) saved_value = pop();
                while (ctx_.stack.size() > height) pop();
                while (ctx_.ctrls.size() > cidx + 1) ctx_.ctrls.pop_back();
                if (arity == 1) push(saved_value);
                fr.pc = is_loop ? ctx_.ctrls[cidx].info->jump_pc : ctx_.ctrls[cidx].info->end_pc + 1;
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

    if (ctx_.trap) return std::unexpected(*ctx_.trap);
    return main_finished_ ? main_result_ : result;
}

}  // namespace cupel::interp
