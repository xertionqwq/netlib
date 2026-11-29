// 黑盒验证正式 echo_server 与 pingpong_client 双进程联调。
#include "netlib/noncopyable.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <exception>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

extern char** environ;

namespace {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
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
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other)
            reset(std::exchange(other.fd_, -1));
        return *this;
    }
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
    Fd read_, write_;
    Pipe() {
        int descriptors[2];
        if (::pipe2(descriptors, O_CLOEXEC) < 0)
            checkError(errno, "pipe2");
        read_.reset(descriptors[0]);
        write_.reset(descriptors[1]);
        for (Fd* endpoint : {&read_, &write_}) {
            if (endpoint->get() <= STDERR_FILENO) {
                const int copy = ::fcntl(endpoint->get(), F_DUPFD_CLOEXEC, 3);
                if (copy < 0)
                    checkError(errno, "duplicate pipe fd");
                endpoint->reset(copy);
            }
        }
        const int flags = ::fcntl(read_.get(), F_GETFL);
        if (flags < 0 || ::fcntl(read_.get(), F_SETFL, flags | O_NONBLOCK) < 0)
            checkError(errno, "make pipe reader nonblocking");
    }
};

struct SpawnSetup : private netlib::Noncopyable {
    posix_spawn_file_actions_t actions_{};
    posix_spawnattr_t attributes_{};
    SpawnSetup() {
        checkError(::posix_spawn_file_actions_init(&actions_), "spawn actions init");
        const int error = ::posix_spawnattr_init(&attributes_);
        if (error != 0) {
            ::posix_spawn_file_actions_destroy(&actions_);
            checkError(error, "spawn attributes init");
        }
    }
    ~SpawnSetup() {
        ::posix_spawnattr_destroy(&attributes_);
        ::posix_spawn_file_actions_destroy(&actions_);
    }
};

class ChildProcess : private netlib::Noncopyable {
public:
    ChildProcess(const std::string& executable, std::vector<std::string> arguments) {
        Pipe output, errors;
        SpawnSetup setup;
        checkError(::posix_spawn_file_actions_addopen(&setup.actions_, STDIN_FILENO,
                   "/dev/null", O_RDONLY, 0), "spawn stdin");
        checkError(::posix_spawn_file_actions_adddup2(&setup.actions_, output.write_.get(),
                   STDOUT_FILENO), "spawn stdout");
        checkError(::posix_spawn_file_actions_adddup2(&setup.actions_, errors.write_.get(),
                   STDERR_FILENO), "spawn stderr");
        for (int fd : {output.read_.get(), output.write_.get(), errors.read_.get(), errors.write_.get()})
            checkError(::posix_spawn_file_actions_addclose(&setup.actions_, fd), "spawn close pipe");

        sigset_t empty{}, defaults{};
        ::sigemptyset(&empty);
        ::sigemptyset(&defaults);
        for (int signal : {SIGINT, SIGTERM, SIGPIPE})
            ::sigaddset(&defaults, signal);
        checkError(::posix_spawnattr_setsigmask(&setup.attributes_, &empty), "spawn signal mask");
        checkError(::posix_spawnattr_setsigdefault(&setup.attributes_, &defaults), "spawn signal defaults");
        checkError(::posix_spawnattr_setflags(&setup.attributes_,
                   POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF), "spawn flags");

        arguments.insert(arguments.begin(), executable);
        std::vector<char*> argv;
        for (auto& argument : arguments)
            argv.push_back(argument.data());
        argv.push_back(nullptr);

        pid_t child = -1;
        checkError(::posix_spawn(&child, executable.c_str(), &setup.actions_, &setup.attributes_,
                   argv.data(), environ), "posix_spawn");
        pid_ = child;
        output_ = std::move(output.read_);
        errors_ = std::move(errors.read_);
    }

    ~ChildProcess() {
        if (!reaped_ && pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int ignored = 0;
            while (::waitpid(pid_, &ignored, 0) < 0 && errno == EINTR) {}
        }
    }

    const std::string& output() const { return stdout_; }
    const std::string& errors() const { return stderr_; }

    uint16_t waitServerReady(Time until) {
        while (stdout_.find('\n') == std::string::npos) {
            step(until);
            check(!reaped_, "echo_server exited before READY");
        }
        const std::string line = stdout_.substr(0, stdout_.find('\n'));
        const std::string prefix = "READY 0.0.0.0:";
        check(line.compare(0, prefix.size(), prefix) == 0, "unexpected READY line: " + line);
        const std::string portText = line.substr(prefix.size());
        int port = 0;
        const auto parsed = std::from_chars(portText.data(), portText.data() + portText.size(), port);
        check(parsed.ec == std::errc{} && parsed.ptr == portText.data() + portText.size() &&
              port > 0 && port <= 65535, "invalid READY port: " + portText);
        return static_cast<uint16_t>(port);
    }

    void signal(int sig) {
        reap();
        check(!reaped_, "target process exited early");
        if (::kill(pid_, sig) < 0)
            checkError(errno, "kill child");
    }

    void waitExit(int expectedCode, Time until) {
        while (!reaped_ || output_.get() >= 0 || errors_.get() >= 0)
            step(until);
        check(WIFEXITED(status_) && WEXITSTATUS(status_) == expectedCode,
              "unexpected exit status (stderr: " + stderr_ + ")");
    }

private:
    void reap() {
        if (reaped_)
            return;
        pid_t res;
        do { res = ::waitpid(pid_, &status_, WNOHANG); } while (res < 0 && errno == EINTR);
        if (res < 0)
            checkError(errno, "waitpid");
        reaped_ = (res == pid_);
    }

    static void drain(Fd& pipe, std::string& buffer) {
        char temp[4096];
        for (;;) {
            const ssize_t n = ::read(pipe.get(), temp, sizeof temp);
            if (n == 0) {
                pipe.reset();
                return;
            }
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    return;
                checkError(errno, "read child pipe");
            }
            buffer.append(temp, static_cast<std::size_t>(n));
        }
    }

    void step(Time until) {
        reap();
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now());
        check(rem.count() > 0, "subprocess deadline exceeded");
        std::vector<pollfd> fds;
        if (output_.get() >= 0)
            fds.push_back({output_.get(), POLLIN, 0});
        if (errors_.get() >= 0)
            fds.push_back({errors_.get(), POLLIN, 0});
        if (!fds.empty()) {
            const int r = ::poll(fds.data(), fds.size(), static_cast<int>(std::min<long long>(rem.count(), 50)));
            if (r < 0 && errno != EINTR)
                checkError(errno, "poll child pipes");
            if (output_.get() >= 0)
                drain(output_, stdout_);
            if (errors_.get() >= 0)
                drain(errors_, stderr_);
        } else {
            std::this_thread::sleep_for(5ms);
        }
        reap();
    }

    pid_t pid_ = -1;
    int status_ = 0;
    bool reaped_ = false;
    Fd output_, errors_;
    std::string stdout_, stderr_;
};

void testCli(const std::string& clientBin) {
    const Time until = Clock::now() + 5s;
    {
        ChildProcess help(clientBin, {"--help"});
        help.waitExit(0, until);
        check(help.output().find("Usage: pingpong_client") != std::string::npos &&
              help.output().find("SUMMARY") == std::string::npos && help.errors().empty(),
              "pingpong_client --help output mismatch");
    }
    for (const auto& bad : std::vector<std::vector<std::string>>{
             {"--port", "0"}, {"--host", "bad"}, {"--duration", "0"}, {"--unknown"}}) {
        ChildProcess invalid(clientBin, bad);
        invalid.waitExit(2, until);
        check(invalid.output().empty() &&
              invalid.errors().find("Usage: pingpong_client") != std::string::npos,
              "invalid CLI did not exit 2 with usage on stderr");
    }
}

void testEndToEndPingPong(const std::string& serverBin, const std::string& clientBin) {
    const Time until = Clock::now() + 10s;
    ChildProcess server(serverBin, {"--port", "0", "--threads", "2"});
    const uint16_t port = server.waitServerReady(until);

    ChildProcess client(clientBin, {
        "--host", "127.0.0.1",
        "--port", std::to_string(port),
        "--threads", "2",
        "--connections", "4",
        "--block-size", "4096",
        "--duration", "0.12"
    });
    client.waitExit(0, until);
    check(client.errors().empty(), "pingpong_client wrote unexpected stderr: " + client.errors());

    std::istringstream line(client.output());
    std::string tag;
    line >> tag;
    check(tag == "SUMMARY", "missing SUMMARY tag: " + client.output());

    std::uint64_t connections = 0, connected = 0, roundTrips = 0, bytes = 0;
    for (std::string token; line >> token;) {
        const auto eq = token.find('=');
        check(eq != std::string::npos, "malformed token in SUMMARY: " + token);
        const std::string key = token.substr(0, eq);
        const std::string val = token.substr(eq + 1);
        if (key == "connections")
            connections = std::stoull(val);
        else if (key == "connected")
            connected = std::stoull(val);
        else if (key == "round_trips")
            roundTrips = std::stoull(val);
        else if (key == "bytes")
            bytes = std::stoull(val);
    }
    check(connections == 4 && connected == 4 && roundTrips >= 4 && bytes == roundTrips * 4096,
          "end-to-end pingpong SUMMARY values invalid: " + client.output());

    server.signal(SIGTERM);
    server.waitExit(0, until);
    check(server.output().find("STOPPED\n") != std::string::npos, "echo_server did not print STOPPED");
}
} // namespace

int main(int argc, char* argv[]) {
    if (argc != 3) {
        std::cerr << "Usage: test_pingpong_process /path/to/echo_server /path/to/pingpong_client\n";
        return 2;
    }
    try {
        testCli(argv[2]);
        testEndToEndPingPong(argv[1], argv[2]);
        std::cout << "test_pingpong_process: all passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[FAIL] " << error.what() << '\n';
        return 1;
    }
}
