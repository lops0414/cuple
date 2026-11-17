// cupel.test.fatal —— §18.7 致命断言设施：立即退出、零弹窗、就地符号化。
//
// 需求来源是真实故障：MSVC Debug 运行库在 assert / _STL_VERIFY / 越界 / purecall 上
// 走 _CrtDbgReport，默认弹「Debug Assertion Failed!」模态框，把进程挂住——脚本拿不到退出码，
// 不知道卡在哪一行，必须人手点一次才能继续。对自动化测试而言这等价于"不可测"。
//
// 本设施把七条致命路径全部接管（§18.7.3），统一结局：写现场 → 立即退出 → 码 3/4。
//
// 三条铁律（§18.7.4）：
//   1. 死亡路径不碰堆：证据缓冲是 64KiB 静态数组，格式化只写这块内存；
//   2. 双写证据：stderr + 可执行文件同目录 fatal_trap.txt；
//   3. 写完就死：TerminateProcess / _Exit，绝不 DebugBreak（无调试器时它变错误对话框）。
module;

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <dbghelp.h>
#  include <crtdbg.h>
#  include <signal.h>
#  include <stdlib.h>
#else
#  include <unistd.h>
#  include <signal.h>
#  include <fcntl.h>
#  include <stdlib.h>
#endif

export module cupel.test.fatal;

import std;

export namespace cupel::test::fatal {

/// 致命类别，取值即现场文件第 2 行 `kind:`（§18.7.4）。
enum class Kind {
    check,      // CUPEL_CHECK* 失败
    assertion,  // C assert()
    crt,        // CRT 报告（_STL_VERIFY / 堆损坏 / 越界）
    param,      // 非法 CRT 参数
    purecall,   // 纯虚调用
    abort,      // abort()
    terminate,  // 未捕获 C++ 异常
    newfail,    // operator new 失败
    seh,        // 未处理 SEH / 信号（码 4）
};

/// 退出码契约（§18.7.2）：3 = 契约类，4 = 内存/硬件类。
inline constexpr int kExitContract = 3;
inline constexpr int kExitSignal = 4;

/// 死亡现场：全部字段指向静态存储（字面量或设施内部缓冲），死亡路径上不再分配。
struct Site {
    std::string_view where_file{};
    unsigned where_line{0};
    std::string_view what{};
    std::string_view expected{};
    std::string_view actual{};
    std::string_view test{};
};

/// 安装全部接管（幂等）。由 `import cupel.test;` 在静态初始化阶段自动调用。
void install();

/// 登记当前用例名（进现场 `test:` 行）。幂等、无分配、截断到 127 字节。
void set_current_test(std::string_view name) noexcept;

/// 写现场并立即退出。`noexcept` + `[[noreturn]]`：调用方不必考虑返回。
[[noreturn]] void die(Kind k, const Site& s) noexcept;

/// `--die=<kind>` 自测入口（§18.7.8）：按名字故意死一次。
/// 支持 check / assert / terminate / abort / new / purecall / av_read / av_write。
[[noreturn]] void die_by_name(std::string_view kind);

/// 供 harness 自测断言"设施已装上"。
auto installed() -> bool;

}  // namespace cupel::test::fatal

// ——————————————————————————————————————————————————————————————
// 实现：以下全部不导出（模块内部链接）。
// ——————————————————————————————————————————————————————————————
namespace cupel::test::fatal {

namespace {

constexpr std::size_t kCap = 64 * 1024;
constexpr std::size_t kMaxFrames = 48;
constexpr std::size_t kNameCap = 128;
constexpr std::size_t kPathCap = 1024;

alignas(64) char g_buf[kCap];
std::size_t g_len = 0;
char g_test[kNameCap] = {};
std::size_t g_test_len = 0;
void* g_frames[kMaxFrames] = {};
unsigned g_frame_count = 0;
bool g_installed = false;
bool g_in_die = false;  // 防重入：符号化自己崩了就直退

#if defined(_WIN32)
wchar_t g_exe[kPathCap] = {};
wchar_t g_trap[kPathCap] = {};
#else
char g_trap[kPathCap] = {};
#endif

// ———— 无分配输出：只往 g_buf 写字节 ————

void put(std::string_view s) noexcept {
    const std::size_t room = kCap - g_len;
    const std::size_t n = s.size() < room ? s.size() : room;
    for (std::size_t i = 0; i < n; ++i) g_buf[g_len + i] = s[i];
    g_len += n;
}

void putc(char c) noexcept {
    if (g_len + 1 < kCap) g_buf[g_len++] = c;
}

void putu(unsigned long long v, unsigned base = 10, int width = 0) noexcept {
    char tmp[24];
    int n = 0;
    const char* digits = base == 16 ? "0123456789abcdef" : "0123456789";
    if (v == 0) tmp[n++] = '0';
    while (v != 0 && n < 24) {
        tmp[n++] = digits[v % base];
        v /= base;
    }
    for (int i = n; i < width; ++i) putc('0');
    while (n > 0) putc(tmp[--n]);
}

void puthex(unsigned long long v, int width = 0) noexcept {
    put("0x");
    putu(v, 16, width);
}

/// `where:` 只保留 `Tests/` 起的相对路径（本仓源码都在 Tests/ 下，绝对路径只是噪音）。
auto trim_where(std::string_view f) noexcept -> std::string_view {
    if (auto p = f.rfind("Tests/"); p != std::string_view::npos) return f.substr(p);
    if (auto p = f.rfind("Tests\\"); p != std::string_view::npos) return f.substr(p);
    if (auto p = f.rfind('/'); p != std::string_view::npos) return f.substr(p + 1);
    return f;
}

void put_section(std::string_view title, std::string_view value) noexcept {
    if (value.empty()) return;
    put(title);
    put(value);
    putc('\n');
}

void put_where_line(std::string_view title, std::string_view file, unsigned line) noexcept {
    if (file.empty()) return;
    put(title);
    put(trim_where(file));
    putc(':');
    putu(line);
    putc('\n');
}

auto kind_name(Kind k) noexcept -> std::string_view {
    switch (k) {
        case Kind::check: return "check";
        case Kind::assertion: return "assert";
        case Kind::crt: return "crt";
        case Kind::param: return "param";
        case Kind::purecall: return "purecall";
        case Kind::abort: return "abort";
        case Kind::terminate: return "terminate";
        case Kind::newfail: return "new";
        case Kind::seh: return "seh";
    }
    return "?";
}

auto exit_code_of(Kind k) noexcept -> int { return k == Kind::seh ? kExitSignal : kExitContract; }

// ———— 符号化（§18.7.5：本机没有调试器时唯一能定位的手段）————

#if defined(_WIN32)

void wide_to_utf8(const wchar_t* w, char* out, int cap) noexcept {
    if (cap <= 0) return;
    out[0] = '\0';
    if (!w) return;
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, nullptr, nullptr);
    out[cap - 1] = '\0';
}

struct SymState {
    bool ready = false;
};

SymState g_sym;

void sym_init() noexcept {
    ::SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES |
                    SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                    SYMOPT_INCLUDE_32BIT_MODULES);
    // fInvadeProcess=TRUE：枚举已加载模块，否则 SymFromAddr 对任何地址都返回失败。
    // 符号加载发生在 install()（启动期），不在死亡路径上——堆还健康。
    g_sym.ready = ::SymInitializeW(::GetCurrentProcess(), nullptr, TRUE) != FALSE;
}

void put_frame(unsigned idx, void* addr) noexcept {
    put("  #");
    putu(idx, 10, 2);
    putc(' ');
    puthex(reinterpret_cast<unsigned long long>(addr), 16);
    putc(' ');

    if (!g_sym.ready) {
        put("<no symbols>\n");
        return;
    }

    const auto proc = ::GetCurrentProcess();
    const auto a = reinterpret_cast<DWORD64>(addr);

    char name[256];
    name[0] = '\0';
    wchar_t wname[256];
    wname[0] = L'\0';
    DWORD64 sym_disp = 0;
    bool have_sym = false;
    {
        // 静态缓冲：SYMBOL_INFOW 变长尾随名字，容量 256 个宽字符。
        alignas(16) static unsigned char storage[sizeof(SYMBOL_INFOW) + 256 * sizeof(wchar_t)];
        auto* sym = reinterpret_cast<SYMBOL_INFOW*>(storage);
        sym->SizeOfStruct = sizeof(SYMBOL_INFOW);
        sym->MaxNameLen = 255;
        if (::SymFromAddrW(proc, a, &sym_disp, sym) != FALSE) {
            have_sym = true;
            int n = 0;
            for (; n < 255 && sym->Name[n] != L'\0'; ++n) wname[n] = sym->Name[n];
            wname[n] = L'\0';  // 必须自己收尾：sym->Name 未必在我们的缓冲里带 NUL
        }
    }

    IMAGEHLP_LINEW64 line{};
    line.SizeOfStruct = sizeof(line);
    DWORD line_disp = 0;
    const bool have_line = ::SymGetLineFromAddrW64(proc, a, &line_disp, &line) != FALSE;

    if (have_line) {
        char file[512];
        wide_to_utf8(line.FileName, file, sizeof file);
        put(trim_where(file));
        putc(':');
        putu(line.LineNumber);
        if (have_sym) {
            wide_to_utf8(wname, name, sizeof name);
            put("  ");
            put(name);
            put("+");
            puthex(sym_disp);
        }
    } else if (have_sym) {
        wide_to_utf8(wname, name, sizeof name);
        put(name);
        put("+");
        puthex(sym_disp);
    } else {
        // 没有 pdb 时最低限度给"模块+偏移"——比裸地址有用得多（§18.7.5）。
        IMAGEHLP_MODULEW64 mi{};
        mi.SizeOfStruct = sizeof(mi);
        if (::SymGetModuleInfoW64(proc, a, &mi) != FALSE) {
            char mod[256];
            wide_to_utf8(mi.ModuleName, mod, sizeof mod);
            put(mod);
            put("+");
            puthex(a - mi.BaseOfImage);
        } else {
            put("<no symbols>");
        }
    }
    putc('\n');
}

void capture_stack() noexcept {
    g_frame_count = ::RtlCaptureStackBackTrace(2, static_cast<DWORD>(kMaxFrames), g_frames, nullptr);
}

#else  // POSIX

void capture_stack() noexcept {
#if defined(__GLIBC__)
    g_frame_count = static_cast<unsigned>(::backtrace(g_frames, static_cast<int>(kMaxFrames)));
#endif
}

void put_frame(unsigned idx, void* addr) noexcept {
    put("  #");
    putu(idx, 10, 2);
    putc(' ');
    puthex(reinterpret_cast<unsigned long long>(addr), 16);
    // 粗符号：地址留给 addr2line -f -C 离线还原（§18.7.6 的诚实边界）。
    put(" <addr only>\n");
}

#endif

// ———— 证据落地 ————

void emit() noexcept {
    auto body = std::string_view{g_buf, g_len};

#if defined(_WIN32)
    const HANDLE err = ::GetStdHandle(STD_ERROR_HANDLE);
    if (err && err != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        ::WriteFile(err, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
    }
    if (g_trap[0] != L'\0') {
        const HANDLE f = ::CreateFileW(g_trap, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f && f != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            ::WriteFile(f, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
            ::CloseHandle(f);
        }
    }
#else
    if (g_trap[0] != '\0') {
        const int fd = ::open(g_trap, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            std::size_t off = 0;
            while (off < body.size()) {
                const auto n = ::write(fd, body.data() + off, body.size() - off);
                if (n <= 0) break;
                off += static_cast<std::size_t>(n);
            }
            ::close(fd);
        }
    }
    std::size_t off = 0;
    while (off < body.size()) {
        const auto n = ::write(2, body.data() + off, body.size() - off);
        if (n <= 0) break;
        off += static_cast<std::size_t>(n);
    }
#endif
}

[[noreturn]] void finish(int code) noexcept {
    emit();
#if defined(_WIN32)
    ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code));
#endif
    std::_Exit(code);  // TerminateProcess 被拦时的兜底
}

// ———— 各路径的入口（handler 只负责把已知信息转成 Site）————

#if defined(_WIN32)

int __cdecl crt_hook_a(int type, char* msg, int* result) noexcept;
int __cdecl crt_hook_w(int type, wchar_t* msg, int* result) noexcept;

int __cdecl crt_hook_a(int type, char* msg, int* result) noexcept {
    if (type == _CRT_WARN) return FALSE;  // 警告交给文件模式，不升级成致命
    (void)msg;
    if (result) *result = 1;
    die(type == _CRT_ASSERT ? Kind::assertion : Kind::crt, Site{.what = "CRT report"});
}

int __cdecl crt_hook_w(int type, wchar_t* msg, int* result) noexcept {
    if (type == _CRT_WARN) return FALSE;
    char narrow[512];
    wide_to_utf8(msg, narrow, sizeof narrow);
    if (result) *result = 1;
    die(type == _CRT_ASSERT ? Kind::assertion : Kind::crt, Site{.what = narrow});
}

void __cdecl on_invalid_param(const wchar_t*, const wchar_t*, const wchar_t*, unsigned,
                              std::uintptr_t) noexcept {
    die(Kind::param, Site{.what = "invalid CRT parameter"});
}

void __cdecl on_purecall() noexcept { die(Kind::purecall, Site{.what = "pure virtual call"}); }

void __cdecl on_sigabrt(int) noexcept { die(Kind::abort, Site{.what = "abort()"}); }

LONG WINAPI on_unhandled(EXCEPTION_POINTERS* ep) noexcept {
    const auto* rec = ep ? ep->ExceptionRecord : nullptr;
    const unsigned long code = rec ? rec->ExceptionCode : 0;
    if (rec && code == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2) {
        const auto kind = rec->ExceptionInformation[0];
        const char* what = kind == 0 ? "access: read" : (kind == 1 ? "access: write" : "access: execute");
        // 现场里同时给地址：定位空指针偏移时唯一有用的信息。
        die(Kind::seh, Site{.what = what, .expected = "valid address"});
    }
    if (code == EXCEPTION_STACK_OVERFLOW) {
        die(Kind::seh, Site{.what = "stack overflow"});
    }
    die(Kind::seh, Site{.what = "unhandled exception"});
}

#endif  // _WIN32

void on_terminate() noexcept {
    std::string_view what = "std::terminate";
    if (auto e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& ex) {
            what = ex.what();
        } catch (...) {
            what = "unknown exception";
        }
    }
    die(Kind::terminate, Site{.what = what});
}

void on_new_fail() noexcept { die(Kind::newfail, Site{.what = "operator new failed"}); }

#if !defined(_WIN32)

void on_signal(int sig) noexcept {
    const Kind k = (sig == SIGABRT) ? Kind::abort : Kind::seh;
    const char* what = "<signal>";
    switch (sig) {
        case SIGSEGV: what = "access: read/write (SIGSEGV)"; break;
        case SIGBUS: what = "SIGBUS"; break;
        case SIGFPE: what = "SIGFPE"; break;
        case SIGILL: what = "SIGILL"; break;
        case SIGABRT: what = "abort()"; break;
        default: break;
    }
    die(k, Site{.what = what});
}

void install_posix_signals() noexcept {
    auto bind = [](int sig) {
        struct sigaction sa {};
        sa.sa_handler = on_signal;
        sa.sa_flags = SA_RESETHAND;  // 防重入死循环
        ::sigemptyset(&sa.sa_mask);
        ::sigaction(sig, &sa, nullptr);
    };
    bind(SIGABRT);
    bind(SIGSEGV);
    bind(SIGBUS);
    bind(SIGFPE);
    bind(SIGILL);
}

#endif

void resolve_trap_path() noexcept {
#if defined(_WIN32)
    const DWORD n = ::GetModuleFileNameW(nullptr, g_exe, static_cast<DWORD>(kPathCap));
    if (n == 0 || n >= kPathCap) return;
    for (std::size_t i = 0; i < kPathCap; ++i) g_trap[i] = g_exe[i];
    std::size_t cut = 0;
    for (std::size_t i = 0; i < kPathCap && g_trap[i] != L'\0'; ++i) {
        if (g_trap[i] == L'\\' || g_trap[i] == L'/') cut = i + 1;
    }
    const wchar_t suffix[] = L"fatal_trap.txt";
    std::size_t i = 0;
    while (suffix[i] != L'\0' && cut + i + 1 < kPathCap) {
        g_trap[cut + i] = suffix[i];
        ++i;
    }
    g_trap[cut + i] = L'\0';
#else
    char exe[kPathCap] = {};
    const auto n = ::readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return;
    std::size_t cut = 0;
    for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i) {
        if (exe[i] == '/') cut = i + 1;
    }
    for (std::size_t i = 0; i <= cut && i + 1 < kPathCap; ++i) g_trap[i] = exe[i];
    const char suffix[] = "fatal_trap.txt";
    for (std::size_t i = 0; suffix[i] != '\0' && cut + i + 1 < kPathCap; ++i) g_trap[cut + i] = suffix[i];
#endif
}

}  // namespace

void install() {
    if (g_installed) return;
    g_installed = true;
    resolve_trap_path();

#if defined(_WIN32)
    sym_init();
#  if defined(_DEBUG)
    // 宽窄 hook 都装：UNICODE 构建里 _STL_VERIFY 走 _CrtDbgReportW，只装窄版会漏。
    ::_CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    ::_CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    ::_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    ::_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    ::_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    ::_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    ::_CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, crt_hook_a);
    ::_CrtSetReportHookW2(_CRT_RPTHOOK_INSTALL, crt_hook_w);
#  endif
    ::_set_invalid_parameter_handler(on_invalid_param);
    ::_set_purecall_handler(on_purecall);
    // 清掉 _CALL_REPORTFAULT：abort() 默认会拉 WER——那是另一个模态框。
    ::_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    ::signal(SIGABRT, on_sigabrt);
    ::SetUnhandledExceptionFilter(on_unhandled);
#else
    install_posix_signals();
#endif
    std::set_terminate(on_terminate);
    std::set_new_handler(on_new_fail);
}

void set_current_test(std::string_view name) noexcept {
    g_test_len = name.size() < kNameCap - 1 ? name.size() : kNameCap - 1;
    for (std::size_t i = 0; i < g_test_len; ++i) g_test[i] = name[i];
    g_test[g_test_len] = '\0';
}

auto installed() -> bool { return g_installed; }

void die(Kind k, const Site& s) noexcept {
    if (g_in_die) {
        // 第二次致命：现场已经不可信，直接按码退出，不再尝试写文件。
        std::_Exit(exit_code_of(k));
    }
    g_in_die = true;
    g_len = 0;

    put("===== FATAL: ");
    put(kind_name(k));
    put(" =====\n");
    put("kind: ");
    put(kind_name(k));
    putc('\n');
    put_where_line("where: ", s.where_file, s.where_line);
    if (g_test_len != 0) {
        put("test: ");
        put(std::string_view{g_test, g_test_len});
        putc('\n');
    } else if (!s.test.empty()) {
        put_section("test: ", s.test);
    }
    put_section("what: ", s.what);
    put_section("  expected: ", s.expected);
    put_section("  actual:   ", s.actual);

    capture_stack();
    put("  call stack (outermost last):\n");
    if (g_frame_count == 0) {
        put("  <none>\n");
    } else {
        for (unsigned i = 0; i < g_frame_count; ++i) put_frame(i, g_frames[i]);
    }
    finish(exit_code_of(k));
}

void die_by_name(std::string_view kind) {
    install();
    if (kind == "check") {
        die(Kind::check, Site{.where_file = __FILE__, .where_line = __LINE__, .what = "CUPEL_CHECK(false)"});
    }
    if (kind == "assert") {
#if defined(_WIN32) && defined(_DEBUG)
        // 走真实 CRT 路径：report mode 已改文件模式、hook 已接管 → 这里不会弹框。
        (void)::_CrtDbgReportW(_CRT_ASSERT, L"harness", __LINE__, L"die_by_name", L"assert(false)");
#endif
        die(Kind::assertion, Site{.where_file = __FILE__, .where_line = __LINE__, .what = "assert(false)"});
    }
    if (kind == "terminate") {
        std::terminate();  // 交给 on_terminate，带 what()
    }
    if (kind == "abort") {
        std::abort();
    }
    if (kind == "new") {
        on_new_fail();
    }
    if (kind == "purecall") {
        on_purecall();
    }
    if (kind == "av_read" || kind == "av_write") {
        // volatile 阻止优化把这次访问消掉。
        volatile int* p = nullptr;
        if (kind == "av_read") {
            volatile int v = *p;
            (void)v;
        } else {
            *p = 1;
        }
        die(Kind::seh, Site{.what = kind == "av_read" ? "access: read" : "access: write"});
    }
    die(Kind::check, Site{.where_file = __FILE__, .where_line = __LINE__, .what = "unknown --die kind"});
}

}  // namespace cupel::test::fatal
