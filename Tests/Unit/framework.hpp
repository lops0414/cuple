// 测试宏（§18.4）。本文件是"工具代码"而非业务代码：
// 它不含任何标准库 #include，只把宏转发到已 import 的 cupel.test 接口上。
// 用法：测试 .cpp 顶部依次写 import std; import cupel.test; #include "framework.hpp"
#pragma once

#define CUPEL_TEST(suite_name, case_name)                                            \
    static void cupel_test_##suite_name##_##case_name();                             \
    static ::cupel::test::Registrar cupel_reg_##suite_name##_##case_name{            \
        #suite_name, #case_name, &cupel_test_##suite_name##_##case_name};            \
    static void cupel_test_##suite_name##_##case_name()

#define CUPEL_CHECK(expr) \
    ::cupel::test::check(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

#define CUPEL_CHECK_EQ(a, b)                                                          \
    do {                                                                              \
        const auto& cupel_lhs_ = (a);                                                  \
        const auto& cupel_rhs_ = (b);                                                  \
        ::cupel::test::check_eq(cupel_lhs_, cupel_rhs_, #a " == " #b, __FILE__,        \
                                __LINE__);                                            \
    } while (0)

#define CUPEL_CHECK_NE(a, b)                                                          \
    do {                                                                              \
        const auto& cupel_lhs_ = (a);                                                  \
        const auto& cupel_rhs_ = (b);                                                  \
        ::cupel::test::check_ne(cupel_lhs_, cupel_rhs_, #a " != " #b, __FILE__,        \
                                __LINE__);                                            \
    } while (0)

/// 断言"取第一个诊断并校验错误码 + 行号"。
#define CUPEL_CHECK_DIAG(diags, code, line)                                           \
    do {                                                                              \
        const auto& cupel_diags_ = (diags);                                            \
        std::optional<std::decay_t<decltype(cupel_diags_.front())>> cupel_d0_{};       \
        if (!cupel_diags_.empty()) cupel_d0_ = cupel_diags_.front();                   \
        ::cupel::test::check_diag(cupel_d0_, code, static_cast<unsigned>(line),        \
                                  __FILE__, __LINE__);                                 \
    } while (0)
