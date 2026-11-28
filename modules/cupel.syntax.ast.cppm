// cupel.syntax:ast —— 手写 AST（arena 索引，零 new）。
// 设计依据：draft §2.4.3「AST 构建零冗余：std::vector 索引而非指针」。
// 约定：节点一旦分配不可移动；子节点用 first_child / next_sibling 单链，parent 由 last_child 维护。
export module cupel.syntax:ast;

import std;
import cupel.core;

export namespace cupel::syntax {

/// 节点种类（v0.1 子集；新增种类必须同步 feature_map.tsv）。
enum class NodeKind : std::uint8_t {
    file = 0,
    import_decl,
    func_decl,
    param,
    /// 类型参数（`<T: type>`）：a = 名字；只在模板声明里出现（§2.9）
    type_param,
    decl,        // 局部变量声明
    return_stmt,
    break_stmt,
    continue_stmt,
    expr_stmt,
    while_stmt,
    unsafe_block,
    block,
    if_expr,
    int_lit,
    float_lit,
    bool_lit,
    string_lit,
    name,
    unary,
    binary,
    assign,
    call,
    member,
    index,
    deref,
    address_of,
    interp_string,  // 字符串插值："前(a)$后" → children 交替 [string_lit | 表达式]
    type_decl,      // 类型定义：`T: [@value] type = { 成员/成员函数 }`
    throw_stmt,     // `throw(e)`（§23.1）
    try_stmt,       // `try { } catch(e: T) { }`：children = [try-block, catch_clause*]
    catch_clause,   // `catch(e: T) { }`：a = 异常变量名，b = 类型，child0 = 块
    default_init,   // `()`：默认构造（cpp2 的 `x: T = ();`，§2.1）
    brace_init,     // 指定初始化：`T{ .f = v, .g = w }`（children 交替 [字段名, 值]）
    as_expr,        // `x as T`（§2.4 显式转换）：child0 = 表达式，b = 目标类型
    is_expr,        // `x is T`：child0 = 表达式，b = 目标类型；a = 静态判定结果
    ternary_expr,   // `c ? a : b`（v0.20）：child0=条件，child1=then，child2=else
    for_range,      // `for xs do (i) { }`：children = [范围表达式, 名字, 块]
    make_unique,    // `std::make_unique<T>(args...)`：b = T，children = 构造实参
    vector_init,    // `std::vector<T>{ e1, e2, ... }`：b = 元素类型，children = 元素表达式
    range_expr,     // `a ..< b`（§2.1 整数范围）：children = [起点, 终点]（终点不含）
    contract,       // `pre(...)` / `post(...)`（§2.1 契约）：flags 位 0=pre、1=post，child0 = 条件
    format_spec,    // 插值里的格式说明符 `(x:.2f)$`：a = 格式串，child0 = 表达式
    // —— 通道与协程（§6.3）——
    chan_new,       // `chan<T>(cap)`：b = 元素类型，child0 = 容量表达式
    chan_send,      // `ch <- v`：child0 = 通道，child1 = 值
    chan_recv,      // `<-ch`：child0 = 通道（表达式值 = 收到的元素）
    fiber_stmt,        // `fiber f(args);`：child0 = 调用表达式（进入新执行体后立刻运行）
    select_stmt,    // `select { case ... }`：children = select_case*
    // —— inspect 模式匹配（§2.4 expressions.md）——
    namespace_decl, // `n: namespace = { ... }`：a = 名字，children = 成员声明（名字已带 `n::` 前缀）
    delete_stmt,    // 释放语句（§2.2）：提前析构 unique_ptr 指向的对象并置空，child0 = 表达式
    concept_decl,   // `C: concept = (T) -> bool = { return ...; };`（§2.9）：a = 名字，
                    // b = 概念参数名（老形态 `C: concept = <expr>;` 为 0），child0 = 条件表达式
    is_type_test,   // `T is X`（concept 条件）：a = 类型参数名，b = 目标类型
    sizeof_type,    // `sizeof(T)`（concept 谓词，§2.9）：a = 类型参数名（求值时取实参类型的尺寸）
    requires_clause,// `requires <条件>`（declarations.md）：child0 = 条件表达式
    inspect_stmt,   // `inspect (e) { is p => { ... } ... }`：children = [被检表达式, inspect_arm*]
    inspect_arm,    // 一个分支：a = InspectPatternKind，children = [模式字面量?, 块]
    select_case,    // 一个分支：a = SelectCaseKind，children = [通道, 值/绑定名, 块]
    /// 枚举成员（`red;`，只在 `T: @enum type = { ... }` 的类型体里出现）：
    /// a = 成员名；b 未用。值是**声明顺序**（0 起），由 sema 分配。
    enum_member,
    /// 多值解包声明：`(q, r) := f(...);`
    /// children = [name*, init]，前 n-1 个是 `NodeKind::name`（各分量的绑定名），
    /// 最后一个 child 是产生多值结果的调用表达式（类型为 `Prim::multi_`）。
    /// 一次调用、多个结果：lowering 只发一次 `call`，再按逆序把结果写进各名字的局部。
    multi_decl,
};

/// inspect 分支的模式种类（存 Node::a）。
enum class InspectPatternKind : std::uint8_t {
    literal = 0,   // `is 42` / `is "x"` / `is true`
    catchall = 1,  // `is _`
    type = 2,      // `is T`（运行时类型判断；v0.21 先拒绝，登记 TODO）
};

/// select 分支的种类（存 Node::a）。
/// `pending` 是语法层的初始态：`case X <- Y:` 的方向要靠类型判定（哪一侧是 `chan<T>`），
/// 解析器不知道类型，所以先挂 pending，由 sema 改写成 recv / send。
enum class SelectCaseKind : std::uint8_t {
    pending = 0,     // `case X <- Y:`：方向待定（children = [X, Y, 块]）
    recv = 1,        // `case v <- ch:`：接收并写入 v（children = [通道, 绑定名, 块]）
    recv_discard = 2,// `case <- ch:`：接收后丢弃（children = [通道, 块]）
    send = 3,        // `case ch <- v:`：发送（children = [通道, 值, 块]）
    default_ = 4,    // `case default:`：都不就绪时执行（children = [块]）
};

/// 运算符（含复合赋值）。
enum class Op : std::uint8_t {
    none = 0,
    add, sub, mul, div, mod,
    shl, shr,
    bit_and, bit_or, bit_xor,
    logical_and, logical_or,
    eq, ne, lt, le, gt, ge,
    neg, logical_not, bit_not,
    assign,
    add_assign, sub_assign, mul_assign, div_assign, mod_assign,
};

/// 参数/变量修饰符（cppfront 语义，§2.1）。
enum class Pass : std::uint8_t { in = 0, inout, move_, out, forward, copy, const_ };

/// 内建标量类型 + 受控指针。v0.1 不含 class（其布局见 §4，v0.2 交付）。
enum class Prim : std::uint8_t {
    invalid = 0,
    void_,
    bool_,
    int8, int16, int32, int64,
    uint8, uint16, uint32, uint64,
    float32, float64,
    char8, char16,
    string_,
    pointer,
    type_,
    // 用户自定义类型：pointee 存 type_decl 的 NodeId（§4 对象模型，v0.1 子集）
    user,
    // 宿主原生资源句柄（§8 标准库映射）：不透明 i32 句柄，由运行时导入操作
    file_,
    mutex_,
    lock_,
    /// `std::expected<T, E>`（§23.5）：宿主堆上 `{ flag, value, error }` 三格的句柄（i32）。
    expected_,
    /// `std::unexpected(x)` 的中间类型：只在 `return`/赋值处被 expected 吸收，不可落变量。
    unexpected_,
    /// `std::vector<T>`（§8 标准库映射、§15.4 施工差异）：帧内 `{ptr,len,cap}` 三格
    /// （12 字节），元素本体连续存放在宿主堆上，逐元素构造/析构由降级出的代码完成。
    vector_,
    /// `std::span<T>`（§9.5 参数语义映射）：非拥有视图。帧内同样是 12 字节
    /// `{ptr, len, cap}` 头（cap 恒为 0，保留宽度以便复用容器通路），
    /// 底层元素仍属于 `std::vector<T>`；销毁视图**不**释放缓冲、不析构元素。
    span_,
    /// `std::optional<T>`（§8）：可空值。v0.3 只支持 `T` 为 `@managed` 类型——
/// 此时它就是一个 4 字节句柄，0 = 空（与托管引用同一宽度，成员/容器里直接扫描）。
optional_,
    /// `std::pair<A, B>`（§8）：两字段聚合，按 A/B 的真实布局排布（first 在 0）。
    pair_,
    /// `std::map<K, V>`（§8）：宿主侧有序表的 4 字节句柄（键限 string，值限标量）。
    map_,
    /// `std::set<T>`（§8）：宿主侧有序集合的 4 字节句柄（元素限 i64）。
    set_,
    /// `std::unique_ptr<T>`（§22「无 GC 的多态」、FEAT-VAL-005）：4 字节独占句柄
    /// （i32 = 对象地址；0 = 空）。move-only，析构走**虚析构**（对象头里的方法表），
    /// 所以"通过基类指针销毁派生对象"是正确的那一半。
    unique_ptr_,
    /// `std::atomic<T>`（§6）：可变标量格。v0.3 只支持 `std::atomic<i64>`，
    /// 全局位置用一格 wasm global 承载（fetch_add/load/store 由 lowering 直接展开）。
    atomic_,
    /// `std::condition_variable`（§6.2）：宿主资源句柄（i32），与 mutex 同形。
    condvar_,
    /// `thread::spawn` 返回的线程句柄（i32）：join 消费它（v0.3 为确定性执行体）。
    thread_,
    /// `chan<T>`（§6.3）：宿主侧不透明句柄（4 字节 i32），元素槽固定 8 字节。
    /// 是**引用类型**：赋值/传参只搬句柄，多个变量看到的是同一条通道。
    chan_,
    /// 宿主类型实例（§9.3 handle 路径）：4 字节句柄；`pointee` = `mod::Class` 名字。
    host_object_,
    /// 函数类型 `(T1, T2) -> R`（§2.8 / generics-plan §6）：`args` 依次是参数类型
    /// 与最后一个返回类型。值表示（funcref table 槽 + call_indirect）尚未实现。
    function_,
    /// `std::error`（§10 错误模型）：宿主堆上 `{ code:i64, category:i32, message:i32 }`
    /// 16 字节块的 **4 字节句柄**。与 string 同宽度，但语义独立：
    /// `code()` / `category()` / `message()` 是三个内置方法，`message()` 返回字符串。
    /// 对象不回收（与 expected 箱同策略）；记入 §22.1 第二本账 `stats_storage_bytes`
    /// （expected 箱子走 `alloc_runtime`，记第三本账，二者口径不同）。
    error_,
    /// 脚本枚举（`Color: @enum type = { red; green; blue; }`）：
    /// `pointee` 存枚举**名字**（名字池下标，与 `user` 同形），底层是 4 字节有符号整数
    /// （与 `int32` 同 wasm 车道）。它**不是**聚合：不进对象槽、不拷贝构造、不析构。
    /// 与整数之间只能显式 `as` 转换，跨枚举禁止（sema 的 assignable 负责）。
    enum_,
    /// 脚本函数的**多值返回**类型：`-> (q: i64, r: i64)`。
    /// `args` 依次是各个分量的类型（2..16 个，与 wasm multi-value 结果一一对应；
    /// 上限见 `cupel::wasm::kMaxFuncResults`）。
    /// 它只允许出现在**函数返回类型**位置上；表达式里的类型由多值调用产生，
    /// 必须立刻解包（`(q, r) := f(...)`），不能落变量/当单值用（sema 统一拦截）。
    /// 与 `pair_` **不是**同一条通路：pair 是 16 字节聚合、按值返回走 sret；
    /// multi_ 直接映射成 wasm 函数签名的多个 result，零打包开销。
    multi_,
};

/// 类型引用：Prim + 可选的被指向类型（指针）。TypeId 0 表示"未定型"。
struct TypeRef {
    Prim prim{Prim::invalid};
    std::uint32_t pointee{0};
    /// 泛型实参池下标 + 1（`std::expected<i64, std::string>` 的 A/E）；0 = 非泛型实例。
    std::uint32_t args{0};

    [[nodiscard]] constexpr auto is_pointer() const noexcept -> bool { return prim == Prim::pointer; }
    [[nodiscard]] constexpr auto operator==(const TypeRef&) const noexcept -> bool = default;
};

using TypeId = std::uint32_t;
inline constexpr TypeId kInvalidType = 0;

/// 节点标志位（Node::flags）。
inline constexpr std::uint16_t kFlagInferred = 1u << 0;   // 声明用 `:=` 推导类型
inline constexpr std::uint16_t kFlagTailValue = 1u << 1;  // 表达式语句是所在块的值
inline constexpr std::uint8_t kFlagValueType = 1u << 2;  // 类型声明带 `@value`
inline constexpr std::uint8_t kFlagThisParam = 1u << 3;  // 参数是 `this`
inline constexpr std::uint8_t kFlagForward = 1u << 4;    // 类型声明是前置声明（`T: type;`）
inline constexpr std::uint8_t kFlagInterface = 1u << 5;  // 类型声明带 `@interface`（§8 动态派发）
inline constexpr std::uint16_t kFlagCatchAll = 1u << 6;
/// 函数只有声明没有定义（@interface 的纯虚成员，§2.1）。
inline constexpr std::uint16_t kFlagNoBody = 1u << 7;
/// 成员函数声明了 `override this`：它实现的是基类虚函数（§2.1）。
inline constexpr std::uint16_t kFlagOverride = 1u << 8;   // `catch(_)`：捕获一切、不绑定名字（§23.2）
/// 成员访问用的是 `->`（`p->f`）：先取出指针里的地址，再在其上做成员查找。
inline constexpr std::uint16_t kFlagArrowAccess = 1u << 9;
/// 类型声明带 `@managed`（§5/§22.5：引用语义 + 由 GC 回收）。
/// 变量/成员里存的是 4 字节句柄，析构不调用、由 finalizer 取代（§22.6）。
inline constexpr std::uint16_t kFlagManaged = 1u << 10;
/// 模块级变量带 `shared`（§6.3）：跨线程共享；不写则每线程一份（thread-local）。
inline constexpr std::uint16_t kFlagShared = 1u << 11;
/// `for ch do (v)`（§6.3）：范围表达式是 `chan<T>`，收口条件是"已关闭且缓冲已空"。
inline constexpr std::uint16_t kFlagChanRange = 1u << 12;
/// 成员函数声明了 `final this`（§2.2）：final override，派生类不能再覆盖。
inline constexpr std::uint16_t kFlagFinal = 1u << 13;
/// 参数是变长参数（`xs...: T`，declarations.md）：函数内它是 `std::vector<T>`。
inline constexpr std::uint16_t kFlagVariadic = 1u << 15;
/// 成员函数声明了 `virtual this`（§2.2）：显式虚；cupel 里 @interface 已默认虚，
/// 普通类型暂不支持虚派发，这里只接受语法并记录标记。
inline constexpr std::uint16_t kFlagVirtual = 1u << 14;
/// `range_expr` 是闭区间 `a ..= b`（终点含）；开区间 `a ..< b` 不带此位（§2.1）
inline constexpr std::uint16_t kFlagRangeInclusive = 1u << 13;
/// while/for 带标签（`outer: while ...`）；node.a 是标签名。break/continue 复用它表示目标标签
inline constexpr std::uint16_t kFlagHasLabel = 1u << 14;
/// 二元/下标/复合赋值节点走了用户类型的运算符重载；node.b 是选中的 `operator@` 声明
inline constexpr std::uint16_t kFlagOperatorCall = 1u << 15;
/// 类型声明带 `@enum`（`Color: @enum type = { red; green; blue; }`）。
/// flags 的 16 位已按**结点种类**复用（13/14/15 分别被 final/range、virtual/label、
/// variadic/operator-call 占着），这条只在 `type_decl` 上解释，与它们不冲突。
inline constexpr std::uint16_t kFlagEnum = 1u << 14;
/// 局部声明带 `static`（`static n: i64 = 0;`）：进程内一份存储，首次执行到声明时
/// 初始化一次（C++11 magic statics 语义）。只在 `decl` 上解释；`decl` 目前只用到
/// 位 0（`:=` 推导）与位 11（`shared`），位 15 与它们不冲突（variadic 只查 `param`）。
inline constexpr std::uint16_t kFlagStatic = 1u << 15;

/// 一个 AST 节点。字段刻意扁平化：48 字节、无指针、可整体 memcpy。
struct Node {
    NodeKind kind{NodeKind::file};
    Op op{Op::none};
    Pass pass{Pass::in};
    std::uint16_t flags{};         // 见 kFlag* 常量（推导 / 块尾值 / @value / this / 纯虚 …）
    std::uint32_t first_child{};
    std::uint32_t last_child{};
    std::uint32_t next_sibling{};
    std::uint32_t a{};             // 名字 id / 字面量池下标 / 修饰符
    std::uint32_t b{};             // 第二个载荷（如声明的类型 id、if 的 else 分支）
    Span span{};
    TypeId type{kInvalidType};
};

using NodeId = std::uint32_t;
inline constexpr NodeId kNoNode = 0;

/// AST 容器：节点 arena + 字符串/浮点字面量池 + 类型池。
class Ast {
public:
    Ast() {
        nodes_.push_back(Node{});  // 0 号哨兵，kNoNode
        names_.push_back(std::string{});  // 0 号哨兵
        types_.push_back(TypeRef{});
    }

    // —— 节点 ——
    [[nodiscard]] auto make(NodeKind kind, Span span) -> NodeId {
        Node n{};
        n.kind = kind;
        n.span = span;
        nodes_.push_back(n);
        return static_cast<NodeId>(nodes_.size() - 1);
    }

    // —— 模块声明（`module foo;`）——
    //
    // **模块身份只来自这条声明，绝不按文件名推断**（用户 2026-11-28 裁定）。
    // 用字段而不是新增节点：AST dump 的 golden 快照不能因为"多了一个 module 节点"而变，
    // 而 `module;`（无名）在单文件编译里本来就没有副作用。
    void set_module_name(std::string name) {
        module_name = std::move(name);
        has_module_decl = true;
    }
    /// 是否出现了 `module` 声明（含无名的 `module;`）。
    [[nodiscard]] auto declared_module() const noexcept -> bool { return has_module_decl; }
    /// 声明的模块名；无名 `module;` 或没有声明时为空。
    [[nodiscard]] auto module() const noexcept -> const std::string& { return module_name; }

    [[nodiscard]] auto node(NodeId id) noexcept -> Node& { return nodes_[id]; }
    [[nodiscard]] auto node(NodeId id) const noexcept -> const Node& { return nodes_[id]; }
    [[nodiscard]] auto node_count() const noexcept -> std::size_t { return nodes_.size(); }

    /// 追加子节点（维护 last_child，均摊 O(1)）。
    void add_child(NodeId parent, NodeId child) {
        if (parent == kNoNode || child == kNoNode) return;
        auto& p = nodes_[parent];
        if (p.last_child == kNoNode) {
            p.first_child = child;
            p.last_child = child;
        } else {
            nodes_[p.last_child].next_sibling = child;
            p.last_child = child;
        }
    }

    [[nodiscard]] auto children(NodeId id) const -> std::vector<NodeId> {
        std::vector<NodeId> out;
        if (id == kNoNode) return out;
        for (auto c = nodes_[id].first_child; c != kNoNode; c = nodes_[c].next_sibling) {
            out.push_back(c);
        }
        return out;
    }

    [[nodiscard]] auto child_count(NodeId id) const noexcept -> std::uint32_t {
        std::uint32_t n = 0;
        if (id == kNoNode) return 0;
        for (auto c = nodes_[id].first_child; c != kNoNode; c = nodes_[c].next_sibling) ++n;
        return n;
    }

    [[nodiscard]] auto root() const noexcept -> NodeId { return root_; }
    void set_root(NodeId id) noexcept { root_ = id; }

    // —— 名字 interning ——
    [[nodiscard]] auto intern(std::string_view s) -> std::uint32_t {
        if (s.empty()) return 0;
        if (auto it = name_index_.find(std::string{s}); it != name_index_.end()) return it->second;
        names_.push_back(std::string{s});
        auto id = static_cast<std::uint32_t>(names_.size() - 1);
        name_index_.emplace(names_.back(), id);
        return id;
    }

    [[nodiscard]] auto name_text(std::uint32_t id) const noexcept -> std::string_view {
        return id < names_.size() ? std::string_view{names_[id]} : std::string_view{};
    }

    // —— 字面量池 ——
    [[nodiscard]] auto add_int(std::int64_t v) -> std::uint32_t {
        ints_.push_back(v);
        return static_cast<std::uint32_t>(ints_.size() - 1);
    }
    [[nodiscard]] auto int_at(std::uint32_t i) const noexcept -> std::int64_t { return ints_[i]; }

    [[nodiscard]] auto add_float(double v) -> std::uint32_t {
        floats_.push_back(v);
        return static_cast<std::uint32_t>(floats_.size() - 1);
    }
    [[nodiscard]] auto float_at(std::uint32_t i) const noexcept -> double { return floats_[i]; }

    [[nodiscard]] auto add_string(std::string_view s) -> std::uint32_t {
        for (std::uint32_t i = 0; i < strings_.size(); ++i) {
            if (strings_[i] == s) return i;
        }
        strings_.push_back(std::string{s});
        return static_cast<std::uint32_t>(strings_.size() - 1);
    }
    [[nodiscard]] auto string_at(std::uint32_t i) const noexcept -> std::string_view {
        return i < strings_.size() ? std::string_view{strings_[i]} : std::string_view{};
    }

    // —— 类型池（去重）——
    [[nodiscard]] auto add_type(TypeRef t) -> TypeId {
        for (TypeId i = 1; i < types_.size(); ++i) {
            if (types_[i] == t) return i;
        }
        types_.push_back(t);
        return static_cast<TypeId>(types_.size() - 1);
    }
    [[nodiscard]] auto type(TypeId id) const noexcept -> TypeRef {
        return id < types_.size() ? types_[id] : TypeRef{};
    }

    /// 类型池条目数（含 0 号哨兵）。
    [[nodiscard]] auto type_count() const noexcept -> std::size_t { return types_.size(); }

    /// 就地改写类型池的某一项（**只给 sema 的枚举类型规范化用**）。
    /// 调用方必须保证改写后的 `TypeRef` 与池里已有条目等值或唯一，
    /// 否则 `add_type` 的去重前提被破坏（同一类型会有两个 TypeId）。
    void set_type(TypeId id, TypeRef t) noexcept {
        if (id != kInvalidType && id < types_.size()) types_[id] = t;
    }

    // —— 泛型实参池（去重）：`std::expected<i64, std::string>` 的 `<...>` 部分 ——
    // TypeRef::args 存的是「下标 + 1」，0 表示"不是泛型实例"。
    [[nodiscard]] auto add_type_args(std::vector<TypeId> args) -> std::uint32_t {
        if (args.empty()) return 0;
        for (std::size_t i = 0; i < type_args_.size(); ++i) {
            if (type_args_[i] == args) return static_cast<std::uint32_t>(i + 1);
        }
        type_args_.push_back(std::move(args));
        return static_cast<std::uint32_t>(type_args_.size());
    }
    [[nodiscard]] auto type_args_at(std::uint32_t slot) const -> const std::vector<TypeId>& {
        static const std::vector<TypeId> kEmpty{};
        if (slot == 0 || slot > type_args_.size()) return kEmpty;
        return type_args_[slot - 1];
    }

    /// 稳定的 s-expression dump，供 Golden 快照与调试使用（顺序固定、不含地址）。
    [[nodiscard]] auto dump() const -> std::string {
        std::string out;
        dump_node(out, root_);
        return out;
    }

    [[nodiscard]] auto dump_from(NodeId id) const -> std::string {
        std::string out;
        dump_node(out, id);
        return out;
    }

private:
    static auto kind_name(NodeKind k) -> std::string_view {
        switch (k) {
            case NodeKind::file: return "file";
            case NodeKind::import_decl: return "import";
            case NodeKind::func_decl: return "func";
            case NodeKind::param: return "param";
        case NodeKind::type_param: return "type_param";
            case NodeKind::decl: return "decl";
            case NodeKind::return_stmt: return "return";
            case NodeKind::break_stmt: return "break";
            case NodeKind::continue_stmt: return "continue";
            case NodeKind::expr_stmt: return "exprstmt";
            case NodeKind::while_stmt: return "while";
            case NodeKind::unsafe_block: return "unsafe";
            case NodeKind::block: return "block";
            case NodeKind::if_expr: return "if";
            case NodeKind::int_lit: return "int";
            case NodeKind::float_lit: return "float";
            case NodeKind::bool_lit: return "bool";
            case NodeKind::string_lit: return "string";
            case NodeKind::name: return "name";
            case NodeKind::unary: return "unary";
            case NodeKind::binary: return "binary";
            case NodeKind::assign: return "assign";
            case NodeKind::call: return "call";
            case NodeKind::member: return "member";
            case NodeKind::index: return "index";
            case NodeKind::deref: return "deref";
            case NodeKind::address_of: return "addrof";
            case NodeKind::interp_string: return "interp";
            case NodeKind::type_decl: return "type";
            case NodeKind::throw_stmt: return "throw";
            case NodeKind::try_stmt: return "try";
            case NodeKind::catch_clause: return "catch";
            case NodeKind::default_init: return "defaultinit";
            case NodeKind::brace_init: return "braceinit";
            case NodeKind::as_expr: return "as";
            case NodeKind::enum_member: return "enum_member";
            case NodeKind::multi_decl: return "multidecl";
        }
        return "?";
    }

    static auto op_name(Op o) -> std::string_view {
        switch (o) {
            case Op::none: return "none";
            case Op::add: return "+";
            case Op::sub: return "-";
            case Op::mul: return "*";
            case Op::div: return "/";
            case Op::mod: return "%";
            case Op::shl: return "<<";
            case Op::shr: return ">>";
            case Op::bit_and: return "&";
            case Op::bit_or: return "|";
            case Op::bit_xor: return "^";
            case Op::logical_and: return "&&";
            case Op::logical_or: return "||";
            case Op::eq: return "==";
            case Op::ne: return "!=";
            case Op::lt: return "<";
            case Op::le: return "<=";
            case Op::gt: return ">";
            case Op::ge: return ">=";
            case Op::neg: return "neg";
            case Op::logical_not: return "not";
            case Op::bit_not: return "bnot";
            case Op::assign: return "=";
            case Op::add_assign: return "+=";
            case Op::sub_assign: return "-=";
            case Op::mul_assign: return "*=";
            case Op::div_assign: return "/=";
            case Op::mod_assign: return "%=";
        }
        return "?";
    }

    static auto prim_name(Prim p) -> std::string_view {
        switch (p) {
            case Prim::invalid: return "invalid";
            case Prim::void_: return "void";
            case Prim::bool_: return "bool";
            case Prim::int8: return "int8";
            case Prim::int16: return "int16";
            case Prim::int32: return "int32";
            case Prim::int64: return "int64";
            case Prim::uint8: return "uint8";
            case Prim::uint16: return "uint16";
            case Prim::uint32: return "uint32";
            case Prim::uint64: return "uint64";
            case Prim::float32: return "float32";
            case Prim::float64: return "float64";
            case Prim::char8: return "char8";
            case Prim::char16: return "char16";
            case Prim::string_: return "string";
            case Prim::pointer: return "*";
            case Prim::type_: return "type";
            case Prim::user: return "user";
            case Prim::file_: return "std::fs::File";
            case Prim::mutex_: return "std::mutex";
            case Prim::lock_: return "std::unique_lock";
            case Prim::enum_: return "enum";
            case Prim::multi_: return "multi";
        }
        return "?";
    }

    auto type_name(TypeId id) const -> std::string {
        if (id == kInvalidType || id >= types_.size()) return "?";
        auto t = types_[id];
        if (t.prim == Prim::pointer) return "*" + type_name(t.pointee);
        // 用户类型的 pointee 是**名字池下标**（不是结点号）：parser 只 intern 名字，
        // 类型是否存在由 sema 判（§2.2）。枚举同形，只是 prim 不同。
        if (t.prim == Prim::user || t.prim == Prim::enum_)
            return std::string{name_text(t.pointee)};
        return std::string{prim_name(t.prim)};
    }

    void dump_node(std::string& out, NodeId id) const {
        if (id == kNoNode) return;
        const auto& n = nodes_[id];
        out += '(';
        out += kind_name(n.kind);
        switch (n.kind) {
            case NodeKind::name:
            case NodeKind::member:
            case NodeKind::enum_member:
                out += ' ';
                out += name_text(n.a);
                break;
            case NodeKind::int_lit:
                out += ' ';
                out += std::to_string(ints_[n.a]);
                break;
            case NodeKind::float_lit:
                out += ' ';
                out += std::format("{}", floats_[n.a]);
                break;
            case NodeKind::bool_lit:
                out += n.a ? " true" : " false";
                break;
            case NodeKind::string_lit:
                out += " \"";
                out += strings_[n.a];
                out += '"';
                break;
            case NodeKind::unary:
            case NodeKind::binary:
            case NodeKind::assign:
                out += ' ';
                out += op_name(n.op);
                break;
            case NodeKind::decl:
            case NodeKind::param:
            case NodeKind::func_decl:
                out += ' ';
                out += name_text(n.a);
                if ((n.kind == NodeKind::decl || n.kind == NodeKind::func_decl) &&
                    (n.flags & kFlagStatic) != 0) {
                    out += " static";
                }
                if (n.b != kInvalidType) {
                    out += ':';
                    out += type_name(n.b);
                }
                if (n.kind == NodeKind::param) {
                    // 传参修饰符是语义的一部分（§2.1），dump 必须显示，否则调试时看不见
                    switch (n.pass) {
                        case Pass::in: break;
                        case Pass::inout: out += " inout"; break;
                        case Pass::move_: out += " move"; break;
                        case Pass::out: out += " out"; break;
                        case Pass::forward: out += " forward"; break;
                        case Pass::copy: out += " copy"; break;
                    }
                }
                break;
            case NodeKind::import_decl:
            case NodeKind::type_decl:
                out += ' ';
                out += name_text(n.a);
                if ((n.flags & kFlagValueType) != 0) out += " @value";
                if ((n.flags & kFlagManaged) != 0) out += " @managed";
                if ((n.flags & kFlagEnum) != 0) out += " @enum";
                break;
            default:
                break;
        }
        if (n.type != kInvalidType && n.kind != NodeKind::func_decl && n.kind != NodeKind::param &&
            n.kind != NodeKind::decl) {
            out += " :";
            out += type_name(n.type);
        }
        if (nodes_[id].first_child != kNoNode) {
            for (auto c = nodes_[id].first_child; c != kNoNode; c = nodes_[c].next_sibling) {
                out += ' ';
                dump_node(out, c);
            }
        }
        out += ')';
    }

    /// 节点池用 deque：泛型实例化会在分析途中追加节点，vector 扩容会让
    /// 分析器手里持有的 `Node&` 悬垂（`n.type` 写坏是那种 bug 的表现）。
    std::string module_name{};
    bool has_module_decl{false};

    std::deque<Node> nodes_{};
    std::vector<std::string> names_{};
    std::unordered_map<std::string, std::uint32_t> name_index_{};
    std::vector<std::int64_t> ints_{};
    std::vector<double> floats_{};
    std::vector<std::string> strings_{};
    std::vector<TypeRef> types_{};
    std::vector<std::vector<TypeId>> type_args_{};
    NodeId root_{kNoNode};
};

}  // namespace cupel::syntax
