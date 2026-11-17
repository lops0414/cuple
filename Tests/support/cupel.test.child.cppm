// cupel.test.child —— 子进程夹具（§18.7.8）：父进程起子进程故意死，父进程验尸。
//
// 为什么需要它：致命路径出问题的表现不是"报错"而是"不退出"（模态框挂死）。
// 唯一能测出这种病的办法就是"起子进程 + 设超时"——超时未退即判失败。
//
// 平台头（windows.h / sys/wait.h）只能在全局模块片段里出现（§17.5），
// 所以进程控制住在本模块，测试 TU 只看到 std 类型的干净 API。
module;

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <unistd.h>
#  include <sys/wait.h>
#  include <fcntl.h>
#  include <signal.h>
extern char** environ;
#endif

export module cupel.test.child;

import std;

export namespace cupel::test::child {

/// 一次子进程运行的全部证据。
struct Result {
    bool exited = false;    ///< 是否在超时内自行退出（false = 疑似模态框/挂死）
    int code = -1;          ///< 退出码（超时被杀死时不可信）
    long long ms = 0;       ///< 墙钟耗时
    std::string output;     ///< stdout + stderr 合并
    std::string trap;       ///< 子进程的 fatal_trap.txt（不存在则空）
};

/// 当前测试可执行文件的绝对路径（子进程就是它自己）。
auto exe_path() -> std::string;

/// 与子进程共享的现场文件路径（exe 同目录 fatal_trap.txt，§18.7.4）。
auto trap_path() -> std::string;

/// 起子进程跑 `exe_path()` + args。
/// `env` 覆盖若干环境变量（其余继承）；`timeout_ms` 到期仍未退出 → TerminateProcess 并置 exited=false。
auto run(const std::vector<std::string>& args,
         const std::vector<std::pair<std::string, std::string>>& env = {},
         int timeout_ms = 5000) -> Result;

/// 删除上一次运行留下的现场文件（每次验尸前必须清，否则读到旧证据）。
void clear_trap();

}  // namespace cupel::test::child

namespace cupel::test::child {

namespace {

#if defined(_WIN32)

auto widen(std::string_view s) -> std::wstring {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

auto narrow(const wchar_t* s) -> std::string {
    if (!s) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    return out;
}

auto quote(const std::string& a) -> std::wstring {
    std::wstring w = widen(a);
    if (w.find(L' ') == std::wstring::npos && w.find(L'\t') == std::wstring::npos) return w;
    std::wstring out = L"\"";
    for (wchar_t c : w) {
        if (c == L'"') out += L'\\';
        out += c;
    }
    out += L'"';
    return out;
}

/// 父环境 + 覆盖项，按名字排序（Windows 要求环境块有序，否则 CreateProcess 报 87）。
/// 返回空串表示"完全继承"。
auto build_env_block(const std::vector<std::pair<std::string, std::string>>& over) -> std::wstring {
    if (over.empty()) return {};
    auto lower = [](std::wstring s) {
        for (auto& c : s) c = static_cast<wchar_t>(::towlower(c));
        return s;
    };

    std::vector<std::pair<std::wstring, std::wstring>> items;
    if (wchar_t* block = ::GetEnvironmentStringsW()) {
        for (wchar_t* p = block; *p;) {
            std::wstring entry{p};
            p += entry.size() + 1;
            if (entry.empty()) continue;
            const auto eq = entry.find(L'=');
            if (eq == std::wstring::npos || eq == 0) continue;  // "=C:=..." 这类驱动当前目录项
            items.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
        }
        ::FreeEnvironmentStringsW(block);
    }

    for (const auto& [k, v] : over) {
        const auto key = widen(k);
        const auto key_lower = lower(key);
        bool replaced = false;
        for (auto& [ik, iv] : items) {
            if (lower(ik) == key_lower) {
                iv = widen(v);
                replaced = true;
                break;
            }
        }
        if (!replaced) items.emplace_back(key, widen(v));
    }

    std::ranges::sort(items, [&](const auto& a, const auto& b) {
        return lower(a.first) < lower(b.first);
    });

    std::wstring out;
    for (const auto& [k, v] : items) {
        out += k;
        out += L'=';
        out += v;
        out += L'\0';
    }
    out += L'\0';
    return out;
}

auto exe_dir() -> std::wstring {
    wchar_t buf[MAX_PATH * 4] = {};
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    std::wstring path{buf, n};
    const auto cut = path.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring{} : path.substr(0, cut + 1);
}

#endif

}  // namespace

auto exe_path() -> std::string {
#if defined(_WIN32)
    wchar_t buf[MAX_PATH * 4] = {};
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return narrow(std::wstring{buf, n}.c_str());
#else
    std::string link(4096, '\0');
    const auto n = ::readlink("/proc/self/exe", link.data(), link.size() - 1);
    if (n <= 0) return {};
    link.resize(static_cast<std::size_t>(n));
    return link;
#endif
}

auto trap_path() -> std::string {
#if defined(_WIN32)
    return narrow((exe_dir() + L"fatal_trap.txt").c_str());
#else
    std::string p = exe_path();
    const auto cut = p.find_last_of('/');
    return (cut == std::string::npos ? std::string{} : p.substr(0, cut + 1)) + "fatal_trap.txt";
#endif
}

void clear_trap() { std::error_code ec; std::filesystem::remove(trap_path(), ec); }

auto run(const std::vector<std::string>& args,
         const std::vector<std::pair<std::string, std::string>>& env,
         int timeout_ms) -> Result {
    Result r;
    clear_trap();

#if defined(_WIN32)
    const unsigned long pid_self = ::GetCurrentProcessId();
#else
    const unsigned long pid_self = static_cast<unsigned long>(::getpid());
#endif
    const auto out_file = std::filesystem::temp_directory_path() /
                          ("cupel_child_" + std::to_string(pid_self) + "_" +
                           std::to_string(reinterpret_cast<std::uintptr_t>(&r)) + ".log");

#if defined(_WIN32)
    const std::wstring exe = widen(exe_path());
    std::wstring cmd = quote(exe_path());
    for (const auto& a : args) {
        cmd += L' ';
        cmd += quote(a);
    }
    std::wstring env_block = build_env_block(env);

    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const HANDLE h_out = ::CreateFileW(out_file.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                       &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_out == INVALID_HANDLE_VALUE) return r;
    // 子进程不该读 stdin：给它 NUL，免得任何人对着一个无效句柄拿到奇怪行为。
    const HANDLE h_in = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = h_out;
    si.hStdError = h_out;
    si.hStdInput = (h_in == INVALID_HANDLE_VALUE) ? h_out : h_in;

    PROCESS_INFORMATION pi{};
    const auto t0 = std::chrono::steady_clock::now();
    // 自定义环境块是宽字符的，必须带 CREATE_UNICODE_ENVIRONMENT，否则被当 ANSI 解析报 87。
    DWORD flags = CREATE_NO_WINDOW;
    if (!env_block.empty()) flags |= CREATE_UNICODE_ENVIRONMENT;
    const BOOL ok = ::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags,
                                     env_block.empty() ? nullptr : env_block.data(),
                                     exe_dir().c_str(), &si, &pi);
    ::CloseHandle(h_out);
    if (h_in != INVALID_HANDLE_VALUE) ::CloseHandle(h_in);
    if (!ok) {
        // 起不来就是设施坏了，必须让父进程看见原因（否则只表现为"没退出"）。
        std::println(std::cerr, "[cupel.test.child] CreateProcess 失败，GetLastError={} block={} [{}]",
                     ::GetLastError(), env_block.size(), narrow(env_block.c_str()));
        return r;
    }

    const DWORD waited = ::WaitForSingleObject(pi.hProcess, static_cast<DWORD>(timeout_ms));
    if (waited == WAIT_TIMEOUT) {
        ::TerminateProcess(pi.hProcess, 0xDEAD);
        r.exited = false;
        ::WaitForSingleObject(pi.hProcess, 2000);
    } else {
        DWORD code = 0;
        ::GetExitCodeProcess(pi.hProcess, &code);
        r.code = static_cast<int>(code);
        r.exited = true;
    }
    r.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
               .count();
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
#else
    const std::string out_name = out_file.string();
    const auto t0 = std::chrono::steady_clock::now();
    const pid_t pid = ::fork();
    if (pid == 0) {
        const int fd = ::open(out_name.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            ::dup2(fd, 1);
            ::dup2(fd, 2);
            ::close(fd);
        }
        std::vector<std::string> argv_storage;
        argv_storage.push_back(exe_path());
        for (const auto& a : args) argv_storage.push_back(a);
        std::vector<char*> argv;
        for (auto& s : argv_storage) argv.push_back(s.data());
        argv.push_back(nullptr);
        std::vector<std::string> env_storage;
        for (auto e = environ; e && *e; ++e) env_storage.emplace_back(*e);
        for (const auto& [k, v] : env) env_storage.push_back(k + "=" + v);
        std::vector<char*> envp;
        for (auto& s : env_storage) envp.push_back(s.data());
        envp.push_back(nullptr);
        ::execve(argv_storage[0].c_str(), argv.data(), envp.data());
        ::_exit(127);
    }
    int status = 0;
    for (;;) {
        const pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            r.exited = true;
            r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            break;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();
        if (elapsed > timeout_ms) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
            r.exited = false;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    r.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
               .count();
#endif

    {
        std::ifstream in(out_file, std::ios::binary);
        if (in) r.output.assign(std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{});
    }
    {
        std::ifstream in(trap_path(), std::ios::binary);
        if (in) r.trap.assign(std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{});
    }
    std::error_code ec;
    std::filesystem::remove(out_file, ec);
    return r;
}

}  // namespace cupel::test::child
