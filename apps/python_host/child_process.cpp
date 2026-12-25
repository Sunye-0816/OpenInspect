// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "child_process.h"

#include <cstring>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cwchar>
#include <map>

#include "local_service.h"
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>

extern char** environ;  // macOS 的头文件里没有声明
#endif

namespace oi {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kReadBytes = 64 * 1024;

Status systemError(const std::string& what, int code) {
    return Status(StatusCode::kInternal, what + ": " + std::system_category().message(code));
}

}  // namespace

std::string quoteWindowsArg(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) return arg;
    std::string out;
    out.push_back('"');
    for (std::size_t i = 0; i < arg.size(); ++i) {
        std::size_t backslashes = 0;
        while (i < arg.size() && arg[i] == '\\') {
            ++backslashes;
            ++i;
        }
        if (i == arg.size()) {
            out.append(backslashes * 2, '\\');
            break;
        }
        if (arg[i] == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back('"');
    return out;
}

// ---------------------------------------------------------------------------
// 拆行
// ---------------------------------------------------------------------------

void LineSplitter::append(const char* data, std::size_t size) {
    if (too_long_) return;
    // 多留一个字节给行尾的 \r。
    if (line_.size() + size > max_bytes_ + 1) {
        too_long_ = true;
        line_.clear();
        return;
    }
    line_.append(data, size);
}

void LineSplitter::emit() {
    if (!line_.empty() && line_.back() == '\r') line_.pop_back();
    if (!too_long_ && line_.size() <= max_bytes_ && on_line_) on_line_(line_);
    line_.clear();
    too_long_ = false;
}

void LineSplitter::add(const char* data, std::size_t size) {
    while (size > 0) {
        const auto* end = static_cast<const char*>(std::memchr(data, '\n', size));
        if (end == nullptr) {
            append(data, size);
            return;
        }
        const auto length = static_cast<std::size_t>(end - data);
        append(data, length);
        emit();
        data += length + 1;
        size -= length + 1;
    }
}

void LineSplitter::finish() {
    if (!line_.empty()) emit();
    too_long_ = false;
}

#if defined(_WIN32)

// ---------------------------------------------------------------------------
// Windows
// ---------------------------------------------------------------------------

namespace {

Status lastError(const std::string& what) {
    return systemError(what, static_cast<int>(GetLastError()));
}

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE h) : h_(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    Handle(Handle&& other) noexcept : h_(other.h_) { other.h_ = nullptr; }
    Handle& operator=(Handle&& other) noexcept {
        std::swap(h_, other.h_);
        return *this;
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { reset(); }

    void reset() {
        if (h_ != nullptr) CloseHandle(h_);
        h_ = nullptr;
    }
    HANDLE get() const { return h_; }
    explicit operator bool() const { return h_ != nullptr; }

private:
    HANDLE h_ = nullptr;
};

std::wstring wide(const std::string& utf8) { return fs::u8path(utf8).wstring(); }

// 环境变量名不分大小写。
struct NameLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                    static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
    }
};

// 服务的环境变量加上 extra，按 CreateProcessW 要的格式：“名=值\0……\0\0”，按名字排序。
std::wstring environmentBlock(const std::vector<std::pair<std::string, std::string>>& extra) {
    std::map<std::wstring, std::wstring, NameLess> vars;
    if (wchar_t* all = GetEnvironmentStringsW()) {
        for (const wchar_t* p = all; *p != L'\0'; p += std::wcslen(p) + 1) {
            const std::wstring entry(p);
            // “=C:=C:\目录”这种记当前目录的，名字以 = 开头。
            const std::size_t eq = entry.find(L'=', 1);
            if (eq != std::wstring::npos) vars[entry.substr(0, eq)] = entry.substr(eq + 1);
        }
        FreeEnvironmentStringsW(all);
    }
    for (const auto& kv : extra) vars[wide(kv.first)] = wide(kv.second);
    std::wstring block;
    for (const auto& kv : vars) {
        block += kv.first;
        block += L'=';
        block += kv.second;
        block += L'\0';
    }
    block += L'\0';
    return block;
}

// 管子里能放下多少，和 Linux 一样；默认只有 4 KB。
constexpr DWORD kPipeBytes = 64 * 1024;

// 一根管子；child_reads 为 true 时子进程读，否则子进程写。只有给子进程的那一头能继承。
Status makePipe(bool child_reads, Handle* ours, Handle* child) {
    SECURITY_ATTRIBUTES inherit{};
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    HANDLE read = nullptr;
    HANDLE write = nullptr;
    if (!CreatePipe(&read, &write, &inherit, kPipeBytes)) return lastError("cannot create a pipe");
    *ours = Handle(child_reads ? write : read);
    *child = Handle(child_reads ? read : write);
    if (!SetHandleInformation(ours->get(), HANDLE_FLAG_INHERIT, 0)) {
        return lastError("cannot set up a pipe");
    }
    return Status::Ok();
}

class WindowsChild final : public ChildProcess {
public:
    ~WindowsChild() override {
        if (process_) {
            kill();
            wait();
        }
    }

    Status launch(ChildOptions options);

    Status writeLine(const std::string& line) override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        const std::string text = line + "\n";
        DWORD written = 0;
        if (!input_ || !WriteFile(input_.get(), text.data(), static_cast<DWORD>(text.size()),
                                  &written, nullptr)) {
            return Status(StatusCode::kUnavailable, "the child process does not read its input");
        }
        return Status::Ok();
    }

    void closeInput() override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        input_.reset();
    }

    void kill() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (finished_) return;
        killed_ = true;
        TerminateJobObject(job_.get(), 1);
    }

    ChildResult wait() override {
        if (waited_) return result_;
        WaitForSingleObject(process_.get(), INFINITE);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            finished_ = true;
            result_.killed = killed_;
            // 它开的进程可能还在，也占着管子。
            TerminateJobObject(job_.get(), 1);
        }
        reader_.join();
        // 结束是异步的：等作业里的进程都没了，它们打开的文件才能删。
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
        for (int i = 0; i < 500; ++i) {
            if (!QueryInformationJobObject(job_.get(), JobObjectBasicAccountingInformation, &info,
                                           sizeof(info), nullptr) ||
                info.ActiveProcesses == 0) {
                break;
            }
            Sleep(10);
        }
        DWORD code = 0;
        GetExitCodeProcess(process_.get(), &code);
        result_.exit_code = static_cast<int>(code);
        std::lock_guard<std::mutex> lock(input_mutex_);
        input_.reset();
        waited_ = true;
        return result_;
    }

private:
    Handle job_;
    Handle process_;
    Handle input_;
    Handle output_;
    std::thread reader_;
    std::mutex input_mutex_;
    std::mutex mutex_;  // 下面两个
    bool finished_ = false;
    bool killed_ = false;
    bool waited_ = false;
    ChildResult result_;
};

Status WindowsChild::launch(ChildOptions options) {
    // 作业对象的句柄只有这一个，不能继承：服务一退出（崩溃也算），系统就关掉它，里面的进程全部结束。
    job_ = Handle(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (!job_ || !SetInformationJobObject(job_.get(), JobObjectExtendedLimitInformation, &limits,
                                          sizeof(limits))) {
        return lastError("cannot create a job object");
    }

    Handle token;
    if (options.as_local_service) {
        void* raw = nullptr;
        const Status st = localServiceToken(&raw);
        if (!st.ok()) return st;
        token = Handle(raw);
    }

    Handle child_in;
    Handle child_out;
    Status st = makePipe(true, &input_, &child_in);
    if (st.ok()) st = makePipe(false, &output_, &child_out);
    if (!st.ok()) return st;
    SECURITY_ATTRIBUTES inherit{};
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    // 只有追加的权限：几个进程一起写也不会互相盖掉。
    Handle log(CreateFileW(wide(options.log_path).c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!log) return lastError("cannot open " + options.log_path);

    // 只让它继承这三个句柄，服务的端口、别的文件都不给。
    HANDLE inherited[] = {child_in.get(), child_out.get(), log.get()};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> buffer(size);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) {
        return lastError("cannot prepare the child process");
    }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = child_in.get();
    startup.StartupInfo.hStdOutput = child_out.get();
    startup.StartupInfo.hStdError = log.get();
    startup.lpAttributeList = attributes;
    // 服务的桌面别的账号打不开，空的就是由系统给它一个。
    wchar_t own_desktop[] = L"";
    if (token) startup.StartupInfo.lpDesktop = own_desktop;

    std::string command = quoteWindowsArg(options.program);
    for (const std::string& arg : options.args) command += " " + quoteWindowsArg(arg);
    std::wstring command_line = wide(command);
    std::wstring environment = environmentBlock(options.env);
    // 先停着起来，放进作业对象再让它跑，免得它抢先开了别的进程。
    DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT |
                  CREATE_NO_WINDOW;
    if (options.low_priority) flags |= BELOW_NORMAL_PRIORITY_CLASS;
    const std::wstring program = wide(options.program);
    const std::wstring work_dir = wide(options.work_dir);
    PROCESS_INFORMATION info{};
    bool started = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                             inherited, sizeof(inherited), nullptr, nullptr) != 0;
    if (started && token) {
        started = CreateProcessAsUserW(token.get(), program.c_str(), command_line.data(), nullptr,
                                       nullptr, TRUE, flags, environment.data(), work_dir.c_str(),
                                       &startup.StartupInfo, &info) != 0;
    } else if (started) {
        started =
            CreateProcessW(program.c_str(), command_line.data(), nullptr, nullptr, TRUE, flags,
                           environment.data(), work_dir.c_str(), &startup.StartupInfo, &info) != 0;
    }
    if (!started) st = lastError("cannot start " + options.program);
    DeleteProcThreadAttributeList(attributes);
    if (!st.ok()) return st;

    Handle thread(info.hThread);
    Handle process(info.hProcess);
    if (!AssignProcessToJobObject(job_.get(), process.get()) ||
        ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
        st = lastError("cannot start " + options.program);
        TerminateProcess(process.get(), 1);
        return st;
    }
    process_ = std::move(process);
    // 我们这边不留子进程那头，不然它退出了也读不到末尾。
    child_in.reset();
    child_out.reset();
    reader_ = std::thread([this, on_end = std::move(options.on_end),
                           lines = LineSplitter(options.max_line_bytes,
                                                std::move(options.on_line))]() mutable {
        std::vector<char> data(kReadBytes);
        DWORD n = 0;
        while (ReadFile(output_.get(), data.data(), static_cast<DWORD>(data.size()), &n, nullptr)) {
            lines.add(data.data(), n);
        }
        lines.finish();
        if (on_end) on_end();
    });
    return Status::Ok();
}

using PlatformChild = WindowsChild;

}  // namespace

#else

// ---------------------------------------------------------------------------
// macOS、Linux
// ---------------------------------------------------------------------------

namespace {

class Fd {
public:
    Fd() = default;
    explicit Fd(int fd) : fd_(fd) {}
    Fd(Fd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    Fd& operator=(Fd&& other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }

    void reset() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
    }
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

// 管子的两头都不给子进程，要给的在 fork 以后用 dup2 接到 0、1、2。都不会是 0、1、2，免得 dup2
// 时互相盖掉。
Status makePipe(Fd* read, Fd* write) {
    int fds[2];
    if (::pipe(fds) != 0) return systemError("cannot create a pipe", errno);
    Fd ends[2] = {Fd(fds[0]), Fd(fds[1])};
    for (Fd& end : ends) {
        const int moved = ::fcntl(end.get(), F_DUPFD_CLOEXEC, 3);
        if (moved < 0) return systemError("cannot set up a pipe", errno);
        end = Fd(moved);
    }
    *read = std::move(ends[0]);
    *write = std::move(ends[1]);
    return Status::Ok();
}

std::vector<std::string> environmentList(
    const std::vector<std::pair<std::string, std::string>>& extra) {
    std::vector<std::string> list;
    for (char** p = environ; p != nullptr && *p != nullptr; ++p) {
        const std::string entry(*p);
        const std::string name = entry.substr(0, entry.find('='));
        if (std::none_of(extra.begin(), extra.end(),
                         [&](const auto& kv) { return kv.first == name; })) {
            list.push_back(entry);
        }
    }
    for (const auto& kv : extra) list.push_back(kv.first + "=" + kv.second);
    return list;
}

std::vector<char*> pointers(std::vector<std::string>* strings) {
    std::vector<char*> out;
    for (std::string& s : *strings) out.push_back(s.data());
    out.push_back(nullptr);
    return out;
}

class PosixChild final : public ChildProcess {
public:
    ~PosixChild() override {
        if (pid_ > 0) {
            kill();
            wait();
        }
    }

    Status launch(ChildOptions options);

    Status writeLine(const std::string& line) override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        const std::string text = line + "\n";
        std::size_t done = 0;
        while (input_ && done < text.size()) {
            const ssize_t n = ::write(input_.get(), text.data() + done, text.size() - done);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) break;
            done += static_cast<std::size_t>(n);
        }
        if (done < text.size()) {
            return Status(StatusCode::kUnavailable, "the child process does not read its input");
        }
        return Status::Ok();
    }

    void closeInput() override {
        std::lock_guard<std::mutex> lock(input_mutex_);
        input_.reset();
    }

    void kill() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (finished_) return;
        killed_ = true;
        ::kill(-pid_, SIGKILL);
    }

    ChildResult wait() override {
        if (waited_) return result_;
        // 先等它退出、不回收：没回收以前它的编号不会给别的进程用，下面按进程组结束不会错杀。
        siginfo_t info{};
        while (::waitid(P_PID, static_cast<id_t>(pid_), &info, WEXITED | WNOWAIT) != 0 &&
               errno == EINTR) {
        }
        int status = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // 它开的进程可能还在，也占着管子。
            ::kill(-pid_, SIGKILL);
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
            }
            finished_ = true;
            result_.killed = killed_;
        }
        // 管子的另一头都关了才读得到末尾，所以读完输出时它开的进程也退出了。
        reader_.join();
        result_.exit_code = WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
        std::lock_guard<std::mutex> lock(input_mutex_);
        input_.reset();
        waited_ = true;
        return result_;
    }

private:
    pid_t pid_ = -1;
    Fd input_;
    Fd output_;
    std::thread reader_;
    std::mutex input_mutex_;
    std::mutex mutex_;  // 下面两个
    bool finished_ = false;
    bool killed_ = false;
    bool waited_ = false;
    ChildResult result_;
};

Status PosixChild::launch(ChildOptions options) {
    // 子进程退出以后往它的标准输入写会收到 SIGPIPE，默认会结束整个服务。cpp-httplib
    // 起服务时也这样设。
    static std::once_flag ignore_sigpipe;
    std::call_once(ignore_sigpipe, [] { std::signal(SIGPIPE, SIG_IGN); });

    Fd child_in;
    Fd child_out;
    Fd error_out;  // 子进程起不来时从这里报 errno；起来了就自动关掉
    Fd error_in;
    Status st = makePipe(&child_in, &input_);
    if (st.ok()) st = makePipe(&output_, &child_out);
    if (st.ok()) st = makePipe(&error_out, &error_in);
    if (!st.ok()) return st;
    Fd log(::open(options.log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644));
    if (!log) return systemError("cannot open " + options.log_path, errno);

    // fork 以后只能调用信号处理函数里也能用的系统调用（别的线程可能正拿着 malloc
    // 的锁），要用的先准备好。
    std::vector<std::string> args = {options.program};
    args.insert(args.end(), options.args.begin(), options.args.end());
    std::vector<std::string> env = environmentList(options.env);
    const std::vector<char*> argv = pointers(&args);
    const std::vector<char*> envp = pointers(&env);
    const char* work_dir = options.work_dir.c_str();
    rlimit files{};
    // 上限可能非常大，服务不会真的打开那么多。
    int max_fd = 65536;
    if (::getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < 65536) {
        max_fd = static_cast<int>(files.rlim_cur);
    }

    const pid_t pid = ::fork();
    if (pid < 0) return systemError("cannot start " + options.program, errno);
    if (pid == 0) {
        ::setpgid(0, 0);
        if (options.low_priority) ::setpriority(PRIO_PROCESS, 0, 10);
        struct sigaction action {};
        action.sa_handler = SIG_DFL;
        ::sigaction(SIGPIPE, &action, nullptr);
        ::sigaction(SIGINT, &action, nullptr);
        ::sigaction(SIGTERM, &action, nullptr);
        sigset_t none;
        sigemptyset(&none);  // macOS 上是宏
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        if (::dup2(child_in.get(), 0) >= 0 && ::dup2(child_out.get(), 1) >= 0 &&
            ::dup2(log.get(), 2) >= 0 && ::chdir(work_dir) == 0) {
            // 服务的端口、别的文件都不给它：不然服务重启时端口还被它占着。
            for (int fd = 3; fd < max_fd; ++fd) {
                if (fd != error_in.get()) ::close(fd);
            }
            ::execve(argv[0], argv.data(), envp.data());
        }
        const int code = errno;
        const ssize_t ignored = ::write(error_in.get(), &code, sizeof(code));
        static_cast<void>(ignored);
        ::_exit(127);
    }
    // 两边都设：不管谁先跑到，之后按进程组结束都管用。
    ::setpgid(pid, pid);
    child_in.reset();
    child_out.reset();
    error_in.reset();
    int code = 0;
    ssize_t n = 0;
    while ((n = ::read(error_out.get(), &code, sizeof(code))) < 0 && errno == EINTR) {
    }
    if (n > 0) {
        while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
        return systemError("cannot start " + options.program + " in " + options.work_dir, code);
    }
    pid_ = pid;
    reader_ = std::thread(
        [this, on_end = std::move(options.on_end),
         lines = LineSplitter(options.max_line_bytes, std::move(options.on_line))]() mutable {
            std::vector<char> data(kReadBytes);
            for (;;) {
                const ssize_t got = ::read(output_.get(), data.data(), data.size());
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) break;
                lines.add(data.data(), static_cast<std::size_t>(got));
            }
            lines.finish();
            if (on_end) on_end();
        });
    return Status::Ok();
}

using PlatformChild = PosixChild;

}  // namespace

#endif

Status ChildProcess::start(ChildOptions options, std::unique_ptr<ChildProcess>* child) {
    auto started = std::make_unique<PlatformChild>();
    Status st = started->launch(std::move(options));
    if (st.ok()) *child = std::move(started);
    return st;
}

}  // namespace oi
