// cupel.core:sanitize —— ASan poison 协议的薄封装（§21.2）。
// 唯一允许 #include 的位置：编译器工具链头（§17.5 例外清单第 ② 项）。
// 未启用 ASan 时所有函数都是空的 inline，零成本。
module;
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#define CUPEL_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#define CUPEL_ASAN 1
#endif
#endif
export module cupel.core:sanitize;

import std;

export namespace cupel::san {

/// 编译期可知是否启用 ASan：测试据此跳过/启用特定断言。
inline constexpr bool kEnabled =
#if defined(CUPEL_ASAN)
    true;
#else
    false;
#endif

/// 毒化 [p, p+n)：此后的访问会被 ASan 报告为 UAF/越界。
inline void poison(void* p, std::size_t n) noexcept {
#if defined(CUPEL_ASAN)
    if (p != nullptr && n != 0) __asan_poison_memory_region(p, n);
#else
    (void)p;
    (void)n;
#endif
}

/// 解除毒化：分配（或复用）一段存储时必须调用，否则新对象一写就崩（§21.2 规则 1）。
inline void unpoison(void* p, std::size_t n) noexcept {
#if defined(CUPEL_ASAN)
    if (p != nullptr && n != 0) __asan_unpoison_memory_region(p, n);
#else
    (void)p;
    (void)n;
#endif
}

/// 查询某地址是否被毒化（Debug 断言用）。
[[nodiscard]] inline auto is_poisoned(const void* p) noexcept -> bool {
#if defined(CUPEL_ASAN)
    return __asan_address_is_poisoned(p) != 0;
#else
    (void)p;
    return false;
#endif
}

}  // namespace cupel::san
