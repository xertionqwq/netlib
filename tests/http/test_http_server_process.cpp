// 通过进程的命令行、stdout 和真实 TCP 验证正式 http_server。
#include "http_server_test_support.h"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include "netlib/noncopyable.h"

using namespace netlib::test::http_demo;
using namespace std::chrono_literals;

namespace {

class Fd : private netlib::Noncopyable {
public:
    ~Fd() { reset(); }
    void reset(int fd = -1) noexcept {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = fd;
    }
    int get() const { return fd_; }
private:
    int fd_ = -1;
};

struct Pipe {
    Fd reader, writer;

    Pipe() {
        int fds[2];
        check(::pipe2(fds, O_CLOEXEC) == 0, "creating a child output pipe failed");
        reader.reset(fds[0]);
        writer.reset(fds[1]);
        for (Fd* fd : {&reader, &writer}) {
            if (fd->get() <= STDERR_FILENO) {
                const int copy = ::fcntl(fd->get(), F_DUPFD_CLOEXEC, 3);
                check(copy >= 0, "duplicating an output pipe failed");
                fd->reset(copy);
            }
        }
        const int flags = ::fcntl(reader.get(), F_GETFL);
        check(flags >= 0 && ::fcntl(reader.get(), F_SETFL, flags | O_NONBLOCK) == 0, "making pipe reader nonblocking failed");
    }
};

class Child : private netlib::Noncopyable {
public:
    Child(const std::string& executable, std::vector<std::string> args) {
        args.insert(args.begin(), executable);
        std::vector<char*> argv;
        for (auto& arg : args)
            argv.push_back(arg.data());
        argv.push_back(nullptr);

        pid_ = ::fork();
        check(pid_ >= 0, "fork http_server failed");
        if (pid_ == 0) {
            sigset_t unblocked{};
            ::sigemptyset(&unblocked);
            struct sigaction defaults{};
            defaults.sa_handler = SIG_DFL;
            ::sigemptyset(&defaults.sa_mask);
            if (::dup2(stdoutPipe_.writer.get(), STDOUT_FILENO) < 0 ||
                ::dup2(stderrPipe_.writer.get(), STDERR_FILENO) < 0 ||
                ::sigaction(SIGINT, &defaults, nullptr) < 0 || ::sigaction(SIGTERM, &defaults, nullptr) < 0 ||
                ::sigprocmask(SIG_SETMASK, &unblocked, nullptr) < 0)
                ::_exit(126);
            ::execv(executable.c_str(), argv.data());
            ::_exit(127);
        }
        stdoutPipe_.writer.reset();
        stderrPipe_.writer.reset();
    }

    ~Child() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            while (::waitpid(pid_, &status_, 0) < 0 && errno == EINTR) {}
        }
        if (std::uncaught_exceptions() != 0) {
            try {
                drain(stdoutPipe_.reader, output_);
                drain(stderrPipe_.reader, errors_);
                std::cerr << "http_server stdout:\n" << output_ << "http_server stderr:\n" << errors_;
            } catch (...) {}
        }
    }

    const std::string& output() const { return output_; }
    const std::string& errors() const { return errors_; }

    std::uint16_t waitReady() {
        waitFor([&] { return output_.find('\n') != std::string::npos || pid_ < 0; });
        check(pid_ > 0, "http_server exited before READY");
        const auto line = std::string_view(output_).substr(0, output_.find('\n'));
        constexpr std::string_view prefix = "READY 0.0.0.0:";
        check(line.substr(0, prefix.size()) == prefix, "wrong READY address or marker");
        const auto text = line.substr(prefix.size());
        unsigned port = 0;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, port);
        check(result.ec == std::errc{} && result.ptr == end && port > 0 && port <= 65535, "READY advertised an invalid port");
        return static_cast<std::uint16_t>(port);
    }

    void signal(int signal) {
        reap();
        check(pid_ > 0 && ::kill(pid_, signal) == 0, "could not signal the running http_server");
    }

    void waitExit(int expected) {
        waitFor([&] { return pid_ < 0 && stdoutPipe_.reader.get() < 0 && stderrPipe_.reader.get() < 0; });
        check(WIFEXITED(status_) && WEXITSTATUS(status_) == expected, "http_server exited with unexpected status");
    }

private:
    static void drain(Fd& fd, std::string& output) {
        while (fd.get() >= 0) {
            char bytes[1024];
            const auto count = ::read(fd.get(), bytes, sizeof bytes);
            if (count > 0) {
                output.append(bytes, static_cast<std::size_t>(count));
                check(output.size() <= 32 * 1024, "too much child process output");
            } else if (count == 0) {
                fd.reset();
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            } else {
                check(errno == EINTR, "reading child process output failed");
            }
        }
    }

    void reap() {
        if (pid_ < 0)
            return;
        pid_t result;
        do {
            result = ::waitpid(pid_, &status_, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result < 0) {
            const int error = errno;
            if (error == ECHILD)
                pid_ = -1;
            throw std::system_error(error, std::generic_category(), "waitpid http_server");
        }
        if (result == pid_)
            pid_ = -1;
    }

    template <typename Predicate>
    void waitFor(Predicate done) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!done()) {
            check(std::chrono::steady_clock::now() < deadline, "waiting for http_server timed out");
            pollfd pipes[]{{stdoutPipe_.reader.get(), POLLIN, 0}, {stderrPipe_.reader.get(), POLLIN, 0}};
            const int ready = ::poll(pipes, 2, 20);
            check(ready >= 0 || errno == EINTR, "poll child output failed");
            drain(stdoutPipe_.reader, output_);
            drain(stderrPipe_.reader, errors_);
            reap();
        }
    }

    Pipe stdoutPipe_, stderrPipe_;
    pid_t pid_ = -1;
    int status_ = 0;
    std::string output_, errors_;
};

void testCommandLine(const std::string& executable) {
    {
        Child child(executable, {"--help"});
        child.waitExit(0);
        check(child.output().find("Usage: http_server") == 0 && child.output().find("READY") == std::string::npos &&
              child.errors().empty(), "--help did not use stdout and exit without listening");
    }
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"--port", "65536"}, {"--stop-timeout", "nan"}, {"--threads"}}) {
        Child child(executable, args);
        child.waitExit(2);
        check(child.output().empty() && child.errors().find("Usage: http_server") != std::string::npos,
              "invalid arguments did not produce stderr usage");
    }
}

void testServer(const std::string& executable) {
    Child child(executable, {"--port", "0", "--threads", "2", "--stop-timeout", "0.5"});
    LoopbackClient client(child.waitReady());
    checkCommonRoutes(client);
    child.signal(SIGINT);
    client.expectEof();
    child.waitExit(0);
    const auto line = child.output().find('\n');
    check(line != std::string::npos && child.output().substr(line + 1) == "STOPPED\n", "missing STOPPED notification");
    check(child.errors().empty(), "http_server logged unexpected errors");
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc != 2) {
        std::cerr << "Usage: test_http_server_process /path/to/http_server\n";
        return 2;
    }
    try {
        testCommandLine(argv[1]);
        testServer(argv[1]);
    } catch (const std::exception& error) {
        std::cerr << "test_http_server_process: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
