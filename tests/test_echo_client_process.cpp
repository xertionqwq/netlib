#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

#include "netlib/noncopyable.h"

extern char** environ;

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

void checkError(int error, const char* operation) {
    if (error != 0)
        throw std::system_error(error, std::generic_category(), operation);
}

class Fd : private netlib::Noncopyable {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() { reset(); }
    int get() const { return fd_; }
    void reset(int fd = -1) {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = fd;
    }
private:
    int fd_;
};

struct Pipe {
    Pipe() {
        int fds[2];
        if (::pipe2(fds, O_CLOEXEC) < 0)
            checkError(errno, "pipe2");
        reader.reset(fds[0]);
        writer.reset(fds[1]);
    }
    Fd reader;
    Fd writer;
};

class TempFile : private netlib::Noncopyable {
public:
    TempFile() {
        if (!file_)
            checkError(errno, "tmpfile");
        if (::fcntl(fd(), F_SETFD, FD_CLOEXEC) < 0) {
            const int error = errno;
            std::fclose(file_);
            checkError(error, "set temporary file CLOEXEC");
        }
    }
    ~TempFile() { std::fclose(file_); }
    int fd() const { return ::fileno(file_); }

    std::string contents() const {
        std::string result;
        char bytes[16384];
        for (;;) {
            // pread 不改变子进程用于重定向的写入偏移。
            const auto n = ::pread(fd(), bytes, sizeof bytes, static_cast<off_t>(result.size()));
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0)
                checkError(errno, "read child output");
            if (n == 0)
                return result;
            result.append(bytes, static_cast<std::size_t>(n));
        }
    }
private:
    std::FILE* file_ = std::tmpfile();
};

class SpawnActions : private netlib::Noncopyable {
public:
    SpawnActions() { checkError(::posix_spawn_file_actions_init(&actions_), "spawn actions init"); }
    ~SpawnActions() { ::posix_spawn_file_actions_destroy(&actions_); }
    void duplicate(int fd, int target) {
        checkError(::posix_spawn_file_actions_adddup2(&actions_, fd, target), "spawn dup2");
    }
    posix_spawn_file_actions_t* get() { return &actions_; }
private:
    posix_spawn_file_actions_t actions_{};
};

class IgnoreSigpipe : private netlib::Noncopyable {
public:
    IgnoreSigpipe() {
        struct sigaction ignored{};
        ignored.sa_handler = SIG_IGN;
        ::sigemptyset(&ignored.sa_mask);
        if (::sigaction(SIGPIPE, &ignored, &previous_) < 0)
            checkError(errno, "ignore parent SIGPIPE");
    }

    ~IgnoreSigpipe() { ::sigaction(SIGPIPE, &previous_, nullptr); }

private:
    struct sigaction previous_{};
};

class Child : private netlib::Noncopyable {
public:
    Child(const std::string& executable, std::vector<std::string> arguments, int input, int output = -1) {
        SpawnActions actions;
        actions.duplicate(input, STDIN_FILENO);
        actions.duplicate(output < 0 ? output_.fd() : output, STDOUT_FILENO);
        actions.duplicate(errors_.fd(), STDERR_FILENO);

        arguments.insert(arguments.begin(), executable);
        std::vector<char*> argv;
        for (auto& arg : arguments)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        checkError(::posix_spawn(&pid_, executable.c_str(), actions.get(), nullptr, argv.data(), environ),
                   "posix_spawn");
    }

    ~Child() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }

    const TempFile& output() const { return output_; }
    std::string errors() const { return errors_.contents(); }

    std::string waitForPort() {
        const auto deadline = Clock::now() + 4s;
        for (;;) {
            const std::string bytes = output_.contents();
            const auto end = bytes.find('\n');
            if (end != std::string::npos) {
                constexpr std::string_view prefix = "READY 0.0.0.0:";
                check(bytes.compare(0, prefix.size(), prefix) == 0, "unexpected server READY line: " + bytes);
                const auto port = bytes.substr(prefix.size(), end - prefix.size());
                int value = 0;
                const auto parsed = std::from_chars(port.data(), port.data() + port.size(), value);
                check(parsed.ec == std::errc{} && parsed.ptr == port.data() + port.size() &&
                      value >= 1 && value <= 65535, "invalid READY port");
                return port;
            }
            check(!reap(), "echo_server exited before READY: " + errors());
            check(Clock::now() < deadline, "echo_server READY timed out: " + errors());
            std::this_thread::sleep_for(5ms);
        }
    }

    void sendSignal(int signal) {
        check(!reap(), "child exited before signal: " + errors());
        if (::kill(pid_, signal) < 0)
            checkError(errno, "signal child");
    }

    void waitExit(int code) {
        const auto deadline = Clock::now() + 5s;
        while (!reap()) {
            check(Clock::now() < deadline, "child exit timed out: " + errors());
            std::this_thread::sleep_for(5ms);
        }
        check(WIFEXITED(status_) && WEXITSTATUS(status_) == code,
              "unexpected child exit status " + std::to_string(status_) + ": " + errors());
    }

private:
    bool reap() {
        if (pid_ < 0)
            return true;
        pid_t result;
        do {
            result = ::waitpid(pid_, &status_, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result < 0)
            checkError(errno, "waitpid");
        if (result == 0)
            return false;
        pid_ = -1;
        return true;
    }

    TempFile output_;
    TempFile errors_;
    pid_t pid_ = -1;
    int status_ = 0;
};

void writeAll(int fd, std::string_view bytes) {
    const auto deadline = Clock::now() + 4s;
    while (!bytes.empty()) {
        const auto n = ::write(fd, bytes.data(), bytes.size());
        if (n > 0) {
            bytes.remove_prefix(static_cast<std::size_t>(n));
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd writable{fd, POLLOUT, 0};
            if (::poll(&writable, 1, 20) < 0 && errno != EINTR)
                checkError(errno, "poll input writer");
        } else if (n == 0 || errno != EINTR) {
            checkError(n < 0 ? errno : EIO, "write child input");
        }
        check(Clock::now() < deadline, "writing child input timed out");
    }
}

void testCli(const std::string& binary, int nullInput) {
    {
        Child help(binary, {"--help"}, nullInput);
        help.waitExit(0);
        check(help.output().contents().find("Usage: echo_client") == 0 && help.errors().empty(),
              "--help did not print usage to stdout");
    }
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"--port", "0"}, {"--host", "localhost"}, {"--stop-timeout", "-1"},
             {"--stop-timeout", "inf"}, {"--stop-timeout"}, {"--unknown"}}) {
        Child invalid(binary, args, nullInput);
        invalid.waitExit(2);
        check(invalid.output().contents().empty() &&
              invalid.errors().find("Usage: echo_client") != std::string::npos,
              "invalid arguments did not print usage to stderr");
    }
}

void testEcho(const std::string& serverBinary, const std::string& clientBinary, int nullInput) {
    Child server(serverBinary, {"--port", "0", "--threads", "1"}, nullInput);
    const std::vector<std::string> args{"--port", server.waitForPort()};
    {
        Pipe input;
        const int flags = ::fcntl(input.writer.get(), F_GETFL);
        check(flags >= 0 && ::fcntl(input.writer.get(), F_SETFL, flags | O_NONBLOCK) == 0,
              "could not make parent pipe writer nonblocking");
        Child client(clientBinary, args, input.reader.get());
        // 若客户端提前退出，让父进程通过异常清理仍在运行的子进程。
        IgnoreSigpipe ignoreSigpipe;
        input.reader.reset();
        const std::string data = u8"终端回声" + std::string("\0\xfe\xff\n", 4);
        const std::string_view bytes(data);
        writeAll(input.writer.get(), bytes.substr(0, 2));
        std::this_thread::sleep_for(10ms);
        writeAll(input.writer.get(), bytes.substr(2, 4));
        writeAll(input.writer.get(), bytes.substr(6));
        input.writer.reset();
        client.waitExit(0);
        check(client.output().contents() == data, "piped child input did not echo byte for byte");
    }
    {
        Child client(clientBinary, args, nullInput);
        client.waitExit(0);
        check(client.output().contents().empty(), "/dev/null produced unexpected stdout");
    }
    {
        TempFile input;
        std::string data(1024 * 1024 + 11, '\0');
        for (std::size_t i = 0; i < data.size(); ++i)
            data[i] = static_cast<char>(i % 251);
        writeAll(input.fd(), data);
        check(::lseek(input.fd(), 0, SEEK_SET) == 0, "could not rewind redirected stdin");
        Child client(clientBinary, args, input.fd());
        client.waitExit(0);
        check(client.output().contents() == data, "redirected child file did not echo byte for byte");
    }
    {
        TempFile input;
        writeAll(input.fd(), "broken output");
        check(::lseek(input.fd(), 0, SEEK_SET) == 0, "could not rewind input for output error");
        Pipe output;
        output.reader.reset();
        Child client(clientBinary, args, input.fd(), output.writer.get());
        output.writer.reset();
        client.waitExit(1);
        check(client.errors().find("echo_client: write output") != std::string::npos,
              "broken stdout did not report the runtime error");
    }
    server.sendSignal(SIGTERM);
    server.waitExit(0);
    check(server.output().contents().find("STOPPED\n") != std::string::npos, "echo_server did not print STOPPED");
}
} // namespace

int main(int argc, char* argv[]) {
    try {
        check(argc == 3, "expected echo_server and echo_client paths");
        Fd nullInput(::open("/dev/null", O_RDONLY | O_CLOEXEC));
        if (nullInput.get() < 0)
            checkError(errno, "open /dev/null");
        testCli(argv[2], nullInput.get());
        testEcho(argv[1], argv[2], nullInput.get());
    } catch (const std::exception& error) {
        std::cerr << "test_echo_client_process: " << error.what() << '\n';
        return 1;
    }
    std::cout << "test_echo_client_process: all passed\n";
    return 0;
}
