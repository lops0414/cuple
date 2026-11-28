// cupel.interop —— 宿主互操作 Facade（§9）：声明式注册表 + 零反射的调用 thunk。
//
// 宿主程序的唯一入口。脚本侧看到的是 `import cpp.<模块名>;` 之后的
// `<模块名>::函数(...)` / `<模块名>::常量`，与用 cupel 自己的函数没有区别。
//
// 分两半实现（依赖图要求）：
//   · 形状（abi::HostSchema / HostSymbol）：前端与执行器都要看，放在 cupel.abi；
//   · 实现（本模块）：std::function 分发表 + 宏 + 模板推导，宿主才用得到。
// 因此 sema/lower 永远不会依赖本模块。
export module cupel.interop;

import std;
import cupel.core;
import cupel.abi;

/// 宿主持有的脚本对象句柄（§9.6）：裸句柄是弱引用；用 `gc::root<script_ref>` 保活。
export namespace cupel {
struct script_ref {
    std::uint32_t handle{};
};
}  // namespace cupel

export namespace cupel::interop {

// ————————————————————————————————————————————————————————————————————————
// 标量映射：C++ 类型 → abi::Scalar（只支持能进 wasm 标量车道的那几类）
// ————————————————————————————————————————————————————————————————————————

namespace detail {

template <class T>
struct scalar_map {
    // 没有特化 = 这个 C++ 类型不能直接注册（比如 std::string / 指针 / 聚合）。
    // 不用 static_assert 卡在这里，而是让下面的 static_assert 给出带类型名的消息。
    static constexpr bool supported = false;
    static constexpr abi::Scalar value = abi::Scalar::i32;
};

template <>
struct scalar_map<bool> {
    static constexpr bool supported = true;
    static constexpr abi::Scalar value = abi::Scalar::boolean;
};
template <>
struct scalar_map<int> {
    static constexpr bool supported = true;
    static constexpr abi::Scalar value = abi::Scalar::i32;
};
template <>
struct scalar_map<unsigned int> {
    static constexpr bool supported = true;
    static constexpr abi::Scalar value = abi::Scalar::i32;
};
template <>
struct scalar_map<long long> {
    static constexpr bool supported = true;
    static constexpr abi::Scalar value = abi::Scalar::i64;
};
template <>
struct scalar_map<unsigned long long> {
    static constexpr bool supported = true;
    static constexpr abi::Scalar value = abi::Scalar::i64;
};
template <>
struct scalar_map<double> {
    static constexpr bool supported = true;
    static constexpr abi::Scalar value = abi::Scalar::f64;
};
template <>
struct scalar_map<float> {
    static constexpr bool supported = true;
    static constexpr abi::Scalar value = abi::Scalar::f64;
};
/// 字符串只支持**函数形参/返回值**（按线性内存偏移编组），字段/成员仍是标量。
template <>
struct scalar_map<std::string> {
    static constexpr bool supported = true;
    static constexpr abi::Scalar value = abi::Scalar::string;
};
/// 多返回值载体（§9.4）：宿主函数返回 `std::pair<A, B>`，脚本侧拿到 `std::pair<A',B'>`。
/// 只有 `pair_function` 走这条；普通 `function` 仍只接受标量返回。
template <class>
struct pair_traits {
    static constexpr bool is_pair = false;
    using first = void;
    using second = void;
};
template <class A, class B>
struct pair_traits<std::pair<A, B>> {
    static constexpr bool is_pair = true;
    using first = std::remove_cvref_t<A>;
    using second = std::remove_cvref_t<B>;
};
template <class T>
inline constexpr bool is_pair_v = pair_traits<std::remove_cvref_t<T>>::is_pair;
/// 宿主→脚本回调形参：std::function<void(标量/字符串...)>（§9.5）。
template <class R, class... A>
struct scalar_map<std::function<R(A...)>> {
    static constexpr bool supported = std::is_void_v<R>;
    static constexpr abi::Scalar value = abi::Scalar::callback;
};
/// 脚本对象句柄（§9.6）：必须是 managed 句柄。
template <>
struct scalar_map<cupel::script_ref> {
    static constexpr bool supported = true;
    static constexpr abi::Scalar value = abi::Scalar::handle;
};

template <class T>
inline constexpr bool supported_v = scalar_map<std::remove_cvref_t<T>>::supported;

template <class T>
inline constexpr auto scalar_of = scalar_map<std::remove_cvref_t<T>>::value;

/// 函数形态：返回类型与形参表（成员函数指针、函数指针、无捕获 lambda 都归一到这里）。
template <class>
struct fn_traits;

template <class R, class... A>
struct fn_traits<R (*)(A...)> {
    using ret = R;
    using args = std::tuple<A...>;
};

template <class R, class... A>
struct fn_traits<R(A...)> : fn_traits<R (*)(A...)> {};

template <class C, class R, class... A>
struct fn_traits<R (C::*)(A...)> : fn_traits<R (*)(A...)> {};

template <class C, class R, class... A>
struct fn_traits<R (C::*)(A...) const> : fn_traits<R (*)(A...)> {};
template <class C, class R, class... A>
struct fn_traits<R (C::*)(A...) noexcept> : fn_traits<R (*)(A...)> {};
template <class C, class R, class... A>
struct fn_traits<R (C::*)(A...) const noexcept> : fn_traits<R (*)(A...)> {};

/// 位模式 → C++ 标量。i32 必须先符号扩展：wasm 车道上它是 32 位，高位是脏的。
template <class T>
[[nodiscard]] auto from_bits(std::uint64_t w) noexcept -> T {
    if constexpr (std::is_same_v<T, double>) {
        return std::bit_cast<double>(w);
    } else if constexpr (std::is_same_v<T, float>) {
        return static_cast<float>(std::bit_cast<double>(w));
    } else if constexpr (std::is_same_v<T, bool>) {
        return w != 0;
    } else if constexpr (std::is_signed_v<T>) {
        const auto bits = scalar_of<T> == abi::Scalar::i32
                              ? static_cast<std::uint64_t>(static_cast<std::int64_t>(
                                    static_cast<std::int32_t>(static_cast<std::uint32_t>(w))))
                              : w;
        return static_cast<T>(static_cast<std::int64_t>(bits));
    } else {
        return static_cast<T>(w);
    }
}

/// C++ 标量 → 位模式（i32 车道只留低 32 位）。
template <class T>
[[nodiscard]] auto to_bits(T v) noexcept -> std::uint64_t {
    if constexpr (std::is_same_v<T, double>) {
        return std::bit_cast<std::uint64_t>(v);
    } else if constexpr (std::is_same_v<T, float>) {
        return std::bit_cast<std::uint64_t>(static_cast<double>(v));
    } else if constexpr (std::is_same_v<T, bool>) {
        return v ? 1u : 0u;
    } else if constexpr (scalar_of<T> == abi::Scalar::i32) {
        return static_cast<std::uint32_t>(static_cast<std::int32_t>(v));
    } else if constexpr (std::is_signed_v<T>) {
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(v));
    } else {
        return static_cast<std::uint64_t>(v);
    }
}

/// 脚本线性内存 + (ptr,len) → 只读 std::span（§9.5）。零拷贝：
/// 直接指向脚本缓冲，不复制元素。地址/长度/对齐不合法时返回空 span（不 trap）。
template <class T>
[[nodiscard]] auto script_span(std::uint64_t addr, std::uint64_t len) -> std::span<const T> {
    static_assert(std::is_trivially_copyable_v<T>, "span 元素必须可平凡复制");
    if (abi::tls_host_ctx == nullptr || !abi::tls_host_ctx->memory) return {};
    auto mem = abi::tls_host_ctx->memory();
    const auto elem_bytes = static_cast<std::uint64_t>(sizeof(T));
    if (len != 0 && len > std::numeric_limits<std::uint64_t>::max() / elem_bytes) return {};
    const auto bytes = len * elem_bytes;
    if (addr > mem.size() || bytes > mem.size() - addr) return {};
    if (alignof(T) > 1 && (addr % alignof(T)) != 0) return {};
    return std::span<const T>{reinterpret_cast<const T*>(mem.data() + addr),
                              static_cast<std::size_t>(len)};
}

/// 可写版本（宿主写回脚本缓冲；生命周期约束同上）。
template <class T>
[[nodiscard]] auto script_span_mut(std::uint64_t addr, std::uint64_t len) -> std::span<T> {
    static_assert(std::is_trivially_copyable_v<T>, "span 元素必须可平凡复制");
    if (abi::tls_host_ctx == nullptr || !abi::tls_host_ctx->memory) return {};
    auto mem = abi::tls_host_ctx->memory();
    const auto elem_bytes = static_cast<std::uint64_t>(sizeof(T));
    if (len != 0 && len > std::numeric_limits<std::uint64_t>::max() / elem_bytes) return {};
    const auto bytes = len * elem_bytes;
    if (addr > mem.size() || bytes > mem.size() - addr) return {};
    if (alignof(T) > 1 && (addr % alignof(T)) != 0) return {};
    return std::span<T>{reinterpret_cast<T*>(mem.data() + addr), static_cast<std::size_t>(len)};
}

/// 宿主函数形参里的 `std::span<T>` / `std::span<const T>` → 元素类型与可写性。
template <class>
struct span_arg {
    static constexpr bool supported = false;
    static constexpr bool writable = false;
    using element = std::byte;  // 仅用于让 static_assert 先行失败
};
template <class T>
struct span_arg<std::span<T>> {
    static constexpr bool supported = true;
    static constexpr bool writable = !std::is_const_v<T>;
    using element = std::remove_cv_t<T>;
};

template <class>
inline constexpr bool is_std_function_v = false;
template <class R, class... A>
inline constexpr bool is_std_function_v<std::function<R(A...)>> = true;

/// 回调实参 → 位模式（字符串在脚本内存里分配）。
template <class T>
[[nodiscard]] auto callback_arg_bits(T&& v) -> std::uint64_t {
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>) {
        if (abi::tls_host_ctx != nullptr && abi::tls_host_ctx->alloc_string) {
            return abi::tls_host_ctx->alloc_string(std::string_view{v});
        }
        return 0;
    } else {
        return to_bits<U>(std::forward<T>(v));
    }
}

/// 把脚本函数索引包装成宿主侧 std::function：调用时投递到 VM 回调队列。
template <class Fn>
[[nodiscard]] auto make_host_callback(std::uint32_t func_index) -> Fn {
    return Fn{[func_index](auto&&... args) {
        std::vector<std::uint64_t> bits{};
        bits.reserve(sizeof...(args));
        (bits.push_back(callback_arg_bits(std::forward<decltype(args)>(args))), ...);
        if (abi::tls_host_ctx != nullptr && abi::tls_host_ctx->post_callback) {
            abi::tls_host_ctx->post_callback(func_index, bits);
        }
    }};
}

/// 重载符号的模块内唯一链接名：`名字$(形参签名)`，零形参写 `名字$()`。
/// 例：`fmt$(i64)`、`fmt$(f64,i64)`、`Point.norm$(f64)`。
/// 只依赖 schema 形状（与注册顺序无关），所以同一份宿主代码跨进程稳定。
[[nodiscard]] inline auto overload_link_name(std::string_view name,
                                             std::span<const abi::Scalar> params)
    -> std::string {
    std::string out{name};
    out += "$(";
    for (std::size_t i = 0; i < params.size(); ++i) {
        if (i != 0) out += ',';
        out += abi::scalar_name(params[i]);
    }
    out += ')';
    return out;
}

}  // namespace detail

/// 宿主侧便利入口（§9.5）：从脚本传来的 `(ptr,len)` 重建零拷贝 span。
/// 用于手写 thunk（`m.function` 收两个 long long）时，不必自己碰线性内存。
using detail::script_span;
using detail::script_span_mut;

/// 实参转换：std::string 走 VM 线程局部的字符串上下文，其余走位模式。
template <class T>
[[nodiscard]] auto from_arg(std::uint64_t w) -> T {
    if constexpr (std::is_same_v<std::remove_cvref_t<T>, std::string>) {
        if (abi::tls_host_ctx != nullptr && abi::tls_host_ctx->read_string) {
            return abi::tls_host_ctx->read_string(static_cast<std::uint32_t>(w));
        }
        return {};
    } else if constexpr (std::is_same_v<std::remove_cvref_t<T>, cupel::script_ref>) {
        return cupel::script_ref{static_cast<std::uint32_t>(w)};
    } else if constexpr (detail::is_std_function_v<std::remove_cvref_t<T>>) {
        using Fn = std::remove_cvref_t<T>;
        return detail::make_host_callback<Fn>(static_cast<std::uint32_t>(w));
    } else {
        return detail::from_bits<T>(w);
    }
}

/// 返回值转换：std::string 分配进脚本内存，返回字符串头偏移。
template <class T>
[[nodiscard]] auto to_result(T&& v) -> std::uint64_t {
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>) {
        if (abi::tls_host_ctx != nullptr && abi::tls_host_ctx->alloc_string) {
            return abi::tls_host_ctx->alloc_string(std::string_view{v});
        }
        return 0;
    } else {
        return detail::to_bits<U>(std::forward<T>(v));
    }
}

// ————————————————————————————————————————————————————————————————————————
// 注册：ModuleBuilder（宏里那个 `m`）+ HostRegistry（VM 持有的表）
// ————————————————————————————————————————————————————————————————————————

/// 一个可调用的宿主实现：实参是位模式数组，返回结果位模式集合（§9.4 多返回值）。
/// 宿主符号实现。**类型住在 `abi`**（解释器要按 §9.8 直连 thunk，而 interp 不依赖 interop），
/// 这里只做别名，两边是同一个类型。
using HostThunk = abi::HostThunk;

class HostRegistry;

/// 宏 `CUPEL_HOST_MODULE(name, m) { ... }` 里的那个 `m`。
/// 只活在一次注册过程中：析构时把攒下的描述与实现交给 registry。
class ModuleBuilder {
public:
    ModuleBuilder(HostRegistry& reg, std::string_view module_name);
    ModuleBuilder(const ModuleBuilder&) = delete;
    auto operator=(const ModuleBuilder&) -> ModuleBuilder& = delete;
    ~ModuleBuilder();

    /// 注册自由函数 / 成员函数指针 / 无捕获 lambda（`+[](int a) { return a; }`）。
    /// 形参与返回类型必须是 §9.3 允许的标量（`bool` / `int` / `long long` / `double`）。
    template <auto F>
    void function(std::string_view name) {
        using Tr = detail::fn_traits<decltype(F)>;
        using Ret = typename Tr::ret;
        check_args<typename Tr::args>();
        check_one<Ret>();

        abi::HostSymbol sym{};
        sym.name = std::string{name};
        if constexpr (!std::is_void_v<Ret>) sym.results.push_back(detail::scalar_of<Ret>);
        add_params<typename Tr::args>(sym);
        push_symbol(std::move(sym));

        auto* self = this;
        impl_.push_back(Impl{desc_.name, std::string{name},
                             [self](std::span<const std::uint64_t> a) -> abi::HostResult {
                                 return self->template call<F, Tr>(a);
                             }});
    }

    /// 注册"形参是 std::span<const T> / std::span<T>"的宿主函数（§9.5）。
    ///
    /// ABI 上仍然只有标量：脚本调用点必须把视图拆成 `(ptr,len)` 两个 i64 实参
    /// （`host::f(s.data(), s.len())`）。本方法在宿主侧把这两格重新拼回真正的
    /// `std::span`（零拷贝、指向脚本线性内存），因此**宿主函数的 C++ 签名可以
    /// 照常写 `std::span<const T>` / `std::span<T>`**，不需要在业务代码里手写指针算术。
    /// `std::span<T>` 的 thunk 用可写视图，宿主写入对脚本立即可见（反向验证）。
    ///
    /// 目前只支持"唯一形参就是 span、返回标量"的形态；带其它标量形参的版本
    /// 需要扩展 schema 的按位展开，尚未交付（边界见交付报告）。
    template <auto F>
    void span_function(std::string_view name) {
        using Tr = detail::fn_traits<decltype(F)>;
        using Ret = typename Tr::ret;
        using Args = typename Tr::args;
        static_assert(std::tuple_size_v<Args> == 1,
                      "span_function 目前只支持单个 std::span<T> / std::span<const T> 形参");
        using Arg = std::remove_cvref_t<std::tuple_element_t<0, Args>>;
        using Elem = typename detail::span_arg<Arg>::element;
        static_assert(detail::span_arg<Arg>::supported,
                      "span_function 的形参必须是 std::span<const T> 或 std::span<T>");
        check_one<Ret>();

        abi::HostSymbol sym{};
        sym.name = std::string{name};
        if constexpr (!std::is_void_v<Ret>) sym.results.push_back(detail::scalar_of<Ret>);
        // 线上表示是 (ptr,len) 两个 i64；脚本侧据此把 span 拆成两格传出来。
        sym.params.push_back(abi::Scalar::i64);
        sym.params.push_back(abi::Scalar::i64);
        push_symbol(std::move(sym));

        const auto fn = F;
        impl_.push_back(Impl{desc_.name, std::string{name},
                             [fn](std::span<const std::uint64_t> a) -> abi::HostResult {
                                 if (a.size() < 2) return 0;
                                 if constexpr (detail::span_arg<Arg>::writable) {
                                     auto s = detail::script_span_mut<Elem>(a[0], a[1]);
                                     if constexpr (std::is_void_v<Ret>) {
                                         fn(s);
                                         return {};  // 无结果：count = 0
                                     } else {
                                         return to_result(fn(s));
                                     }
                                 } else {
                                     auto s = detail::script_span<Elem>(a[0], a[1]);
                                     if constexpr (std::is_void_v<Ret>) {
                                         fn(s);
                                         return {};  // 无结果：count = 0
                                     } else {
                                         return to_result(fn(s));
                                     }
                                 }
                             }});
    }

    /// 注册"一次调用交回**两个**标量"的宿主函数（§9.4 多返回值）。
    ///
    /// 宿主 C++ 签名写成 `std::pair<A, B> f(标量...)`，脚本侧这次调用的类型就是
    /// `std::pair<A', B'>`，`.first` / `.second` 各按**自己的真实类型**取值：
    ///   `q := mod::divmod(17, 5);  q.first + q.second`
    /// 线上表示是 wasm 的 multi-value（导入签名有两个结果），**不是**把两个值塞进
    /// 一个 i64 再在脚本侧拆位；每个结果的宽度由 schema 的 `results` 决定。
    ///
    /// 边界（v0.3）：只支持 2 个标量结果（`std::pair` 载体）；形参仍只支持标量，
    /// 不支持 `std::span` 形参与多返回值组合（要组合得先有 sret + multi-value 的统一约定）。
    template <auto F>
    void pair_function(std::string_view name) {
        using Tr = detail::fn_traits<decltype(F)>;
        using Ret = std::remove_cvref_t<typename Tr::ret>;
        static_assert(detail::is_pair_v<Ret>,
                      "pair_function 的宿主函数必须返回 std::pair<A, B>（多返回值载体）");
        using First = typename detail::pair_traits<Ret>::first;
        using Second = typename detail::pair_traits<Ret>::second;
        static_assert(detail::supported_v<First> && detail::supported_v<Second>,
                      "pair_function 的两个结果只支持 bool / int / long long / double / "
                      "std::string");
        static_assert(detail::scalar_of<First> != abi::Scalar::callback &&
                          detail::scalar_of<Second> != abi::Scalar::callback &&
                          detail::scalar_of<First> != abi::Scalar::handle &&
                          detail::scalar_of<Second> != abi::Scalar::handle,
                      "pair_function 的结果不支持 callback / handle 载体"
                      "（多返回值只承载标量/字符串）");
        check_args<typename Tr::args>();

        abi::HostSymbol sym{};
        sym.name = std::string{name};
        sym.results.push_back(detail::scalar_of<First>);
        sym.results.push_back(detail::scalar_of<Second>);
        add_params<typename Tr::args>(sym);
        push_symbol(std::move(sym));

        auto* self = this;
        impl_.push_back(Impl{desc_.name, std::string{name},
                             [self](std::span<const std::uint64_t> a) -> abi::HostResult {
                                 return self->template call_pair<F, Tr>(a);
                             }});
    }

    /// 注册常量：脚本侧写 `<模块名>::<名字>`，类型取自 C++ 实参。
    template <class T>
    void constant(std::string_view name, T value) {
        static_assert(detail::supported_v<T>,
                      "宿主常量只支持 bool / int / long long / double（§9.3 的 inline 标量路径）");
        abi::HostSymbol sym{};
        sym.name = std::string{name};
        sym.is_constant = true;
        sym.results.push_back(detail::scalar_of<T>);
        sym.const_bits = detail::to_bits<T>(value);
        push_symbol(std::move(sym));
    }

    /// v0.19 Facade：`m.global<T>("NAME", value)`（等价于 constant，宿主更自然的叫法）。
    template <class T>
    auto global(std::string_view name, T value) -> ModuleBuilder& {
        constant<T>(name, value);
        return *this;
    }

/// 注册宿主类型（§9.3 handle 路径）：字段/方法/构造都摊平成宿主符号。
    ///   m.class_<Point>("Point")
    ///       .field<&Point::x>("x")
    ///       .constructor<double, double>()
    ///       .method<&Point::norm>("norm");
    template <class T>
    class ClassBuilder {
    public:
        ClassBuilder(ModuleBuilder& owner, std::string_view name)
            : owner_(owner), objects_(std::make_shared<std::vector<std::unique_ptr<T>>>()),
              gens_(std::make_shared<std::vector<std::uint16_t>>()) {
            abi::HostClass c{};
            c.name = std::string{name};
            owner_.desc_.classes.push_back(std::move(c));
            cls_ = static_cast<std::uint32_t>(owner_.desc_.classes.size() - 1);

            // 句柄 = (generation << 16) | (index + 1)；release 后 generation++，
            // 旧句柄在 thunk 入口直接失效（§9.6 的 generation 校验）。
            abi::HostSymbol rel{};
            rel.name = class_name() + ".__release";
            rel.params.push_back(abi::Scalar::i32);
            auto objs = objects_;
            auto gens = gens_;
            owner_.add_symbol(std::move(rel),
                              [objs, gens](std::span<const std::uint64_t> a) -> abi::HostResult {
                                  const auto idx = static_cast<std::size_t>(a[0] & 0xFFFFu);
                                  const auto gen = static_cast<std::uint16_t>(a[0] >> 16);
                                  if (idx == 0 || idx > objs->size()) return {};
                                  if (gen != (*gens)[idx - 1]) return {};
                                  (*objs)[idx - 1].reset();
                                  (*gens)[idx - 1] = static_cast<std::uint16_t>(
                                      (*gens)[idx - 1] == 0xFFFFu ? 1 : (*gens)[idx - 1] + 1);
                                  return {};
                              });
        }

        template <auto F>
        auto field(std::string_view fname) -> ClassBuilder& {
            using FT = std::remove_cvref_t<decltype(std::declval<T&>().*F)>;
            static_assert(detail::supported_v<FT>,
                          "宿主字段只支持 bool / int / long long / double（§9.3）");
            const auto fptr = F;  // NTTP 不能被 lambda 直接捕获，先落成局部变量
            const auto base = class_name() + "." + std::string{fname};
            owner_.desc_.classes[cls_].fields.push_back(
                abi::HostClassField{std::string{fname}, detail::scalar_of<FT>});

            abi::HostSymbol get{};
            get.name = base + ".get";
            get.results.push_back(detail::scalar_of<FT>);
            get.params.push_back(abi::Scalar::i32);
            auto objs = objects_;
            auto gens = gens_;
            owner_.add_symbol(std::move(get),
                              [objs, gens, fptr](std::span<const std::uint64_t> a)
                                  -> abi::HostResult {
                                  const auto idx = static_cast<std::size_t>(a[0] & 0xFFFFu);
                                  const auto gen = static_cast<std::uint16_t>(a[0] >> 16);
                                  if (idx == 0 || idx > objs->size()) return 0;
                                  if (gen != (*gens)[idx - 1]) return 0;
                                  return detail::to_bits<FT>((*objs)[idx - 1].get()->*fptr);
                              });

            abi::HostSymbol set{};
            set.name = base + ".set";
            set.params.push_back(abi::Scalar::i32);
            set.params.push_back(detail::scalar_of<FT>);
            owner_.add_symbol(std::move(set),
                              [objs, gens, fptr](std::span<const std::uint64_t> a)
                                  -> abi::HostResult {
                                  const auto idx = static_cast<std::size_t>(a[0] & 0xFFFFu);
                                  const auto gen = static_cast<std::uint16_t>(a[0] >> 16);
                                  if (idx == 0 || idx > objs->size()) return {};
                                  if (gen != (*gens)[idx - 1]) return {};
                                  (*objs)[idx - 1].get()->*fptr = detail::from_bits<FT>(a[1]);
                                  return {};
                              });
            return *this;
        }

        template <class... A>
        auto constructor() -> ClassBuilder& {
            abi::HostSymbol ctor{};
            ctor.name = class_name();
            ctor.is_constructor = true;
            ctor.class_name = class_name();
            ctor.results.push_back(abi::Scalar::i32);
            (ctor.params.push_back(detail::scalar_of<A>), ...);
            auto objs = objects_;
            auto gens = gens_;
            owner_.add_symbol(std::move(ctor),
                              [objs, gens](std::span<const std::uint64_t> a) -> std::uint64_t {
                                  make_object<A...>(objs, a, std::index_sequence_for<A...>{});
                                  gens->push_back(1);
                                  const auto idx = static_cast<std::uint32_t>(objs->size());
                                  if (idx >= 0xFFFFu) return 0;
                                  return (std::uint64_t{1} << 16) | idx;
                              });
            return *this;
        }

        template <auto M>
        auto method(std::string_view mname) -> ClassBuilder& {
            using Tr = detail::fn_traits<decltype(M)>;
            using Ret = typename Tr::ret;
            abi::HostSymbol ms{};
            ms.name = class_name() + "." + std::string{mname};
            if constexpr (!std::is_void_v<Ret>) ms.results.push_back(detail::scalar_of<Ret>);
            ms.params.push_back(abi::Scalar::i32);  // 隐藏的对象句柄
            add_arg_types<typename Tr::args>(ms);
            auto objs = objects_;
            auto gens = gens_;
            owner_.add_symbol(
                std::move(ms), [objs, gens](std::span<const std::uint64_t> a) -> abi::HostResult {
                    return call_method<M, Tr>(
                        objs, gens, a,
                        std::make_index_sequence<std::tuple_size_v<typename Tr::args>>{});
                });
            return *this;
        }

    private:
        [[nodiscard]] auto class_name() -> std::string& {
            return owner_.desc_.classes[cls_].name;
        }

        template <class... A, std::size_t... I>
        static void make_object(const std::shared_ptr<std::vector<std::unique_ptr<T>>>& objs,
                                std::span<const std::uint64_t> a, std::index_sequence<I...>) {
            objs->push_back(std::make_unique<T>(detail::from_bits<A>(a[I])...));
        }

        template <class Tuple, std::size_t... I>
        static void add_arg_types_impl(abi::HostSymbol& sym, std::index_sequence<I...>) {
            (sym.params.push_back(detail::scalar_of<std::tuple_element_t<I, Tuple>>), ...);
        }
        template <class Tuple>
        static void add_arg_types(abi::HostSymbol& sym) {
            add_arg_types_impl<Tuple>(sym,
                                      std::make_index_sequence<std::tuple_size_v<Tuple>>{});
        }

        template <auto M, class Tr, std::size_t... I>
        static auto call_method(const std::shared_ptr<std::vector<std::unique_ptr<T>>>& objs,
                                const std::shared_ptr<std::vector<std::uint16_t>>& gens,
                                std::span<const std::uint64_t> a, std::index_sequence<I...>)
            -> abi::HostResult {
            const auto idx = static_cast<std::size_t>(a[0] & 0xFFFFu);
            const auto gen = static_cast<std::uint16_t>(a[0] >> 16);
            if (idx == 0 || idx > objs->size()) return {};
            if (gen != (*gens)[idx - 1]) return {};
            using Args = typename Tr::args;
            using Ret = typename Tr::ret;
            auto& o = *(*objs)[idx - 1];
            if constexpr (std::is_void_v<Ret>) {
                (o.*M)(detail::from_bits<std::tuple_element_t<I, Args>>(a[I + 1])...);
                return {};
            } else {
                return detail::to_bits<Ret>(
                    (o.*M)(detail::from_bits<std::tuple_element_t<I, Args>>(a[I + 1])...));
            }
        }

        ModuleBuilder& owner_;
        std::shared_ptr<std::vector<std::unique_ptr<T>>> objects_;
        std::shared_ptr<std::vector<std::uint16_t>> gens_;
        std::uint32_t cls_{};
    };

    /// `m.class_<Point>("Point")`：进入宿主类型的登记。
    template <class T>
    auto class_(std::string_view name) -> ClassBuilder<T> {
        return ClassBuilder<T>{*this, name};
    }

    /// 内部：ClassBuilder 逐项添加符号（描述与实现按同一顺序追加）。
    void add_symbol(abi::HostSymbol sym, HostThunk thunk) {
        const auto name = sym.name;
        push_symbol(std::move(sym));
        impl_.push_back(Impl{desc_.name, name, std::move(thunk)});
    }

private:
    /// 登记一个符号。同名重载只允许「形参签名互不相同」的可调用符号：
    /// - 常量与函数不能同名（脚本侧 `mod::x` 与 `mod::x()` 会指向不同候选）；
    /// - 形参签名重复的同名函数直接拒绝，而不是让后注册的静默覆盖/不可达。
    void push_symbol(abi::HostSymbol sym) {
        for (const auto& old : desc_.symbols) {
            if (old.name != sym.name) continue;
            if (old.is_constant || sym.is_constant) {
                throw std::logic_error(std::format(
                    "宿主模块 '{}'：符号 '{}' 已经注册为{}，不能同时注册为{}（脚本侧无法区分）",
                    desc_.name, sym.name, old.is_constant ? "常量" : "函数",
                    sym.is_constant ? "常量" : "函数"));
            }
            if (old.params == sym.params) {
                throw std::logic_error(std::format(
                    "宿主模块 '{}'：宿主函数 '{}' 的形参签名重复注册（脚本侧无法区分）；"
                    "同名重载必须形参类型不同",
                    desc_.name, sym.name));
            }
        }
        desc_.symbols.push_back(std::move(sym));
    }

    struct Impl {
        std::string module{};
        std::string name{};
        HostThunk thunk{};
    };

    template <class Tuple, std::size_t... I>
    void add_params_impl(abi::HostSymbol& sym, std::index_sequence<I...>) {
        (sym.params.push_back(detail::scalar_of<std::tuple_element_t<I, Tuple>>), ...);
    }
    template <class Tuple>
    void add_params(abi::HostSymbol& sym) {
        if constexpr (std::tuple_size_v<Tuple> == 0) {
            (void)sym;
        } else {
            add_params_impl<Tuple>(sym, std::make_index_sequence<std::tuple_size_v<Tuple>>{});
        }
    }

    template <class T>
    static constexpr void check_one() {
        if constexpr (!std::is_void_v<T>) {
            static_assert(detail::supported_v<T>,
                          "宿主函数只支持 bool / int / long long / double 及其组合（§9.3）");
        }
    }
    template <class Tuple, std::size_t... I>
    static constexpr void check_args_impl(std::index_sequence<I...>) {
        (check_one<std::tuple_element_t<I, Tuple>>(), ...);
    }
    template <class Tuple>
    static constexpr void check_args() {
        check_args_impl<Tuple>(std::make_index_sequence<std::tuple_size_v<Tuple>>{});
    }

    template <auto F, class Tr, std::size_t... I>
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4702)  // `if constexpr` 的两个分支各自 return；某些实例化下另一分支被
                                // 判为不可达。这是模板实例化的正常产物，不是死代码缺陷。
#endif
    auto call_impl(std::span<const std::uint64_t> a, std::index_sequence<I...>)
        -> abi::HostResult {
        using Ret = typename Tr::ret;
        using Args = typename Tr::args;
        if constexpr (std::is_void_v<Ret>) {
            F(from_arg<std::tuple_element_t<I, Args>>(a[I])...);
            return {};  // count = 0：导入签名没有结果
        } else {
            return to_result(F(from_arg<std::tuple_element_t<I, Args>>(a[I])...));
        }
    }
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    template <auto F, class Tr>
    auto call(std::span<const std::uint64_t> a) -> abi::HostResult {
        return call_impl<F, Tr>(a, std::make_index_sequence<std::tuple_size_v<typename Tr::args>>{});
    }

    /// 多返回值载体：宿主 `std::pair<A,B>` → 两个位模式结果（顺序 = schema.results）。
    /// 每个结果按自己的标量宽度编码，不拼接、不截断。
    template <auto F, class Tr, std::size_t... I>
    auto call_pair_impl(std::span<const std::uint64_t> a, std::index_sequence<I...>)
        -> abi::HostResult {
        using Ret = std::remove_cvref_t<typename Tr::ret>;
        auto pair = F(from_arg<std::tuple_element_t<I, typename Tr::args>>(a[I])...);
        abi::HostResult out{};
        // 每个结果走与单返回值相同的编组：标量走位模式，字符串在脚本内存里分配。
        out.values[0] =
            to_result<typename detail::pair_traits<Ret>::first>(std::move(pair.first));
        out.values[1] =
            to_result<typename detail::pair_traits<Ret>::second>(std::move(pair.second));
        out.count = 2;
        return out;
    }
    template <auto F, class Tr>
    auto call_pair(std::span<const std::uint64_t> a) -> abi::HostResult {
        return call_pair_impl<F, Tr>(
            a, std::make_index_sequence<std::tuple_size_v<typename Tr::args>>{});
    }

    HostRegistry& reg_;
    abi::HostModuleDesc desc_{};
    std::vector<Impl> impl_{};
};

/// VM 持有的宿主符号表：一份描述（给编译期）+ 一份实现（给执行期）。
class HostRegistry {
public:
    void add(abi::HostModuleDesc desc, std::vector<HostThunk> thunks);

    [[nodiscard]] auto schema() const noexcept -> const abi::HostSchema& { return schema_; }

    /// 按链接名取实现。名字还可以是脚本名：只有在**不重载**（该名字只对应一条
    /// 实现）时才回退匹配，重载名回退会静默选第一条，因此这里明确返回 nullptr。
    [[nodiscard]] auto thunk_of(std::string_view module, std::string_view symbol) const
        -> const HostThunk* {
        const Bound* by_script = nullptr;
        bool script_ambiguous = false;
        for (const auto& t : thunks_) {
            if (t.module != module) continue;
            if (t.symbol == symbol) return &t.thunk;
            if (t.script == symbol) {
                if (by_script != nullptr) script_ambiguous = true;
                by_script = &t;
            }
        }
        return (!script_ambiguous) && by_script != nullptr ? &by_script->thunk : nullptr;
    }

    [[nodiscard]] auto symbol_count() const noexcept -> std::size_t { return thunks_.size(); }

    /// 给 interp 用的分发器：一次调用落到某个注册项的实现上。
    ///
    /// **慢路径**：它内部还要 `thunk_of(mod, sym)` —— 逐调用做线性扫描 + 字符串比较。
    /// 保留它是为了"只给 invoker、不给 resolver"的宿主（含测试）行为逐字节不变。
    [[nodiscard]] auto invoker() const -> abi::HostInvoker;

    /// **快路径**用的解析器：`bind_host` 时逐导入调用一次，把 (模块名, 链接名) 换成 thunk 指针，
    /// 解释器缓存到导入下标上，之后每次调用直接间接调用，不再查表（§9.8）。
    [[nodiscard]] auto resolver() const -> abi::HostThunkResolver;

private:
    friend class ModuleBuilder;
    struct Bound {
        std::string module{};
        std::string symbol{};   ///< 模块内唯一链接名（import field / thunk 键）
        std::string script{};   ///< 脚本侧名字（重载时同一个名字对应多条 Bound）
        HostThunk thunk{};
    };
    abi::HostSchema schema_{};
    std::vector<Bound> thunks_{};
};

// —— 实现（模块内部，非导出名字）——

inline ModuleBuilder::ModuleBuilder(HostRegistry& reg, std::string_view module_name)
    : reg_(reg) {
    desc_.name = std::string{module_name};
}

inline ModuleBuilder::~ModuleBuilder() {
    if (desc_.name.empty()) return;
    std::vector<HostThunk> out;
    out.reserve(impl_.size());
    for (auto& i : impl_) out.push_back(std::move(i.thunk));
    // 描述与实现的顺序必须一一对应：find 出的是第 k 个宿主函数，就要调第 k 个实现。
    reg_.add(std::move(desc_), std::move(out));
    desc_ = abi::HostModuleDesc{};
    impl_.clear();
}

inline void HostRegistry::add(abi::HostModuleDesc desc, std::vector<HostThunk> thunks) {
    // 宿主重载（§9）：同名符号在线上必须有不同的 import field，thunk 表也按它做键。
    // 这里在提交前统一分配链接名——没重名的符号保持原名（既有 wasm 产物逐字节
    // 不变），重名的按形参签名生成 `名字$(签名)`。手写 `HostModuleDesc` 直接调
    // `add` 的宿主也走同一条规则。
    for (auto& s : desc.symbols) {
        std::size_t same = 0;
        for (const auto& o : desc.symbols) {
            if (o.name == s.name) ++same;
        }
        s.link_name = same > 1 ? detail::overload_link_name(s.name, s.params) : s.name;
    }
    // 实现按 desc.symbols 里"非常量"的顺序排（常量没有实现），注册期就对一遍。
    std::size_t k = 0;
    for (const auto& s : desc.symbols) {
        if (s.is_constant) continue;
        Bound b{};
        b.module = desc.name;
        b.symbol = std::string{abi::link_name_of(s)};
        b.script = s.name;
        b.thunk = k < thunks.size() ? std::move(thunks[k]) : HostThunk{};
        ++k;
        thunks_.push_back(std::move(b));
    }
    schema_.modules.push_back(std::move(desc));
}

inline auto HostRegistry::resolver() const -> abi::HostThunkResolver {
    return [this](std::string_view mod, std::string_view sym) { return thunk_of(mod, sym); };
}

inline auto HostRegistry::invoker() const -> abi::HostInvoker {
    return [this](std::string_view mod, std::string_view sym,
                  std::span<const std::uint64_t> args) -> abi::HostResult {
        if (const auto* t = thunk_of(mod, sym); t != nullptr && *t) return (*t)(args);
        // 没有实现：count = 0，由 interp 按"结果个数与签名不符"报 rt_trap；
        // 正常路径在 invoke_host 里已经先判过 link_missing_host。
        return {};
    };
}

// ————————————————————————————————————————————————————————————————————————
// 宿主侧模块的形态（§9.2）：
//
//   struct host_demo {
//       static void register_into(::cupel::interop::HostRegistry& reg) {
//           ::cupel::interop::ModuleBuilder m{reg, "host_demo"};
//           m.function<&host_sqrt>("sqrt");
//           m.constant("MAX_BUFFER", 4096);
//       }   // ← m 在这里析构，整张表交给 registry
//   };
//
// 原稿写的是 `CUPEL_HOST_MODULE(host_demo, m) { ... }` 宏。**C++20 模块不导出宏**：
// 宏在模块接口单元的 TU 里有效，import 方看不到，宿主必须 `#include` 一个头文件才行，
// 而那违背 §9.2「宿主侧唯一入口，禁止 #include 本项目头」。所以 v1 用上面这个
// 两行模板代替宏——`m.register_module<host_demo>()` 的调用形态与设计稿完全一致。
// 差异已登记在 docs/deviations.md。
// ————————————————————————————————————————————————————————————————————————

// ---------------------------------------------------------------------------
// v0.19 Facade（§9.2）：FixedString + 无捕获 lambda NTTP，零宏。
//   using host_demo = cupel::host_module<"host_demo", [](cupel::Module& m) { ... }>;
//   vm.register_module<host_demo>();
// ---------------------------------------------------------------------------

/// 编译期字符串（Structural Type，可作 NTTP）。
template <std::size_t N>
struct FixedString {
    char value[N]{};
    consteval FixedString(const char (&str)[N]) noexcept { std::copy_n(str, N, value); }
    [[nodiscard]] constexpr auto view() const noexcept -> std::string_view {
        return {value, N - 1};
    }
};

/// 类型式模块：`CUPEL_HOST_MODULE` 的零宏等价物。
template <FixedString Name, auto Fn>
    requires std::invocable<decltype(Fn), ModuleBuilder&>
struct host_module {
    static void register_into(HostRegistry& reg) {
        ModuleBuilder m{reg, Name.view()};
        Fn(m);
    }
};

/// 值语义模块描述器（支持有捕获 lambda）。
template <FixedString Name, std::invocable<ModuleBuilder&> Fn>
struct ModuleSpec {
    [[no_unique_address]] Fn fn;
    constexpr void register_into(HostRegistry& reg) const {
        ModuleBuilder m{reg, Name.view()};
        fn(m);
    }
};
template <FixedString Name, std::invocable<ModuleBuilder&> Fn>
[[nodiscard]] constexpr auto define_module(Fn&& fn) noexcept {
    return ModuleSpec<Name, std::decay_t<Fn>>{std::forward<Fn>(fn)};
}

}  // namespace cupel::interop

// 宿主侧短名（§9.2 的 `cupel::Module` / `cupel::host_module`）。
export namespace cupel {
using interop::define_module;
using interop::FixedString;
using interop::host_module;
using Module = interop::ModuleBuilder;
}  // namespace cupel

/// 宿主侧 GC root（§9.6）：RAII 登记/解除 managed 句柄。
export namespace cupel::gc {
template <class T>
class root {
public:
    explicit root(T v) : value_(v) { acquire(); }
    root(const root&) = delete;
    auto operator=(const root&) -> root& = delete;
    root(root&& other) noexcept : value_(other.value_), active_(other.active_) {
        other.active_ = false;
    }
    auto operator=(root&& other) noexcept -> root& {
        if (this != &other) {
            release();
            value_ = other.value_;
            active_ = other.active_;
            other.active_ = false;
        }
        return *this;
    }
    ~root() { release(); }
    [[nodiscard]] auto get() const noexcept -> const T& { return value_; }
    [[nodiscard]] auto handle() const noexcept -> std::uint32_t { return value_.handle; }

private:
    void acquire() {
        if (abi::tls_host_ctx != nullptr && abi::tls_host_ctx->root_handle) {
            abi::tls_host_ctx->root_handle(value_.handle);
            active_ = true;
        }
    }
    void release() {
        if (active_ && abi::tls_host_ctx != nullptr && abi::tls_host_ctx->unroot_handle) {
            abi::tls_host_ctx->unroot_handle(value_.handle);
            active_ = false;
        }
    }
    T value_{};
    bool active_{false};
};
}  // namespace cupel::gc
