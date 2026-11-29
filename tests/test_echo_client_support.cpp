#include "../examples/echo_client.h"
#include "../examples/echo_server.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <string_view>
#include <thread>
#include <vector>

using namespace netlib;
using namespace netlib::example;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {
const char* currentTest = "setup";

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "test_echo_client_support [" << currentTest << "]: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

struct IoProbe {
    int inputFd = -1;
    int outputFd = -1;
    int clientFd = -1;
    int acceptedFd = -1;
    int addError = 0;
    int epollDenied = 0;
    int interruptedWrites = 0;
    int shortWrites = 0;
    bool requireBackpressure = false;
    bool blockedSend = false;
    std::size_t readBytes = 0;
    std::size_t sentBytes = 0;
} io;
} // namespace

extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t size) {
    if (io.requireBackpressure) {
        io.clientFd = fd;
        const int smallBuffer = 4096;
        check(::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &smallBuffer, sizeof smallBuffer) == 0,
              "could not limit the real TCP send buffer");
    }
    return __real_connect(fd, address, size);
}

extern "C" int __real_accept4(int, sockaddr*, socklen_t*, int);
extern "C" int __wrap_accept4(int fd, sockaddr* address, socklen_t* size, int flags) {
    const int accepted = __real_accept4(fd, address, size, flags);
    if (io.requireBackpressure && accepted >= 0)
        io.acceptedFd = accepted;
    return accepted;
}

extern "C" ssize_t __real_readv(int, const iovec*, int);
extern "C" ssize_t __wrap_readv(int fd, const iovec* vectors, int count) {
    // 先让回声服务端暂缓读取，直到真正的 send 受内核缓冲限制。
    if (io.requireBackpressure && fd == io.acceptedFd && !io.blockedSend) {
        errno = EAGAIN;
        return -1;
    }
    return __real_readv(fd, vectors, count);
}

extern "C" ssize_t __real_read(int, void*, size_t);
extern "C" ssize_t __wrap_read(int fd, void* data, size_t size) {
    if (!io.requireBackpressure || fd != io.inputFd)
        return __real_read(fd, data, size);
    check(io.readBytes == io.sentBytes, "input advanced while an earlier chunk still had unsent bytes");
    const ssize_t n = __real_read(fd, data, size);
    if (n > 0)
        io.readBytes += static_cast<std::size_t>(n);
    return n;
}

extern "C" ssize_t __real_send(int, const void*, size_t, int);
extern "C" ssize_t __wrap_send(int fd, const void* data, size_t size, int flags) {
    const ssize_t n = __real_send(fd, data, size, flags);
    if (io.requireBackpressure && fd == io.clientFd) {
        if (n >= 0)
            io.sentBytes += static_cast<std::size_t>(n);
        if ((n >= 0 && static_cast<std::size_t>(n) < size) || (n < 0 && errno == EAGAIN))
            io.blockedSend = true;
    }
    return n;
}

extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* data, size_t size) {
    if (fd == io.outputFd) {
        if (io.interruptedWrites == 0) {
            ++io.interruptedWrites;
            errno = EINTR;
            return -1;
        }
        if (size > 5) {
            ++io.shortWrites;
            return __real_write(fd, data, 5);
        }
    }
    return __real_write(fd, data, size);
}

extern "C" int __real_epoll_ctl(int, int, int, epoll_event*);
extern "C" int __wrap_epoll_ctl(int epfd, int operation, int fd, epoll_event* event) {
    const bool inputAdd = operation == EPOLL_CTL_ADD && fd == io.inputFd;
    if (inputAdd && io.addError != 0) {
        errno = io.addError;
        return -1;
    }
    const int result = __real_epoll_ctl(epfd, operation, fd, event);
    if (inputAdd && result < 0 && errno == EPERM)
        ++io.epollDenied;
    return result;
}

namespace {
class Fd : private Noncopyable {
public:
    ~Fd() { reset(); }
    int get() const { return fd_; }
    void reset(int fd = -1) {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = fd;
    }
private:
    int fd_ = -1;
};

struct Pipe {
    Pipe() {
        int fds[2];
        check(::pipe2(fds, O_CLOEXEC) == 0, "pipe2 failed");
        reader.reset(fds[0]);
        writer.reset(fds[1]);
    }
    Fd reader;
    Fd writer;
};

class TempFile : private Noncopyable {
public:
    TempFile() { check(file_ != nullptr, "tmpfile failed"); }
    ~TempFile() { std::fclose(file_); }
    int fd() const { return ::fileno(file_); }

    void rewind() { check(::lseek(fd(), 0, SEEK_SET) == 0, "rewind failed"); }
    std::string contents() {
        rewind();
        std::string result;
        char buffer[16384];
        for (;;) {
            const ssize_t n = ::read(fd(), buffer, sizeof buffer);
            if (n < 0 && errno == EINTR)
                continue;
            check(n >= 0, "read temporary output failed");
            if (n == 0)
                return result;
            result.append(buffer, static_cast<std::size_t>(n));
        }
    }
private:
    std::FILE* file_ = std::tmpfile();
};

void writeAll(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const ssize_t n = ::write(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR)
            continue;
        check(n > 0, "could not write test input");
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
}

std::string binaryData(std::size_t size) {
    std::string data(size, '\0');
    for (std::size_t i = 0; i < size; ++i)
        data[i] = static_cast<char>(i % 251);
    return data;
}

EchoClientOptions target(const InetAddress& address) {
    EchoClientOptions options;
    options.port = address.port();
    return options;
}

void runLoop(EventLoop& loop) {
    loop.runAfter(6.0, [] { check(false, "EventLoop watchdog expired"); });
    loop.loop();
}

void testOptions() {
    const char* defaults[]{"echo_client"};
    const auto def = parseEchoClientOptions(1, defaults);
    check(def.host == "127.0.0.1" && def.port == 12300 && def.stopTimeout == 0.5 &&
          !def.retry && !def.help, "unexpected defaults");

    const char* custom[]{"echo_client", "--host", "192.0.2.1", "--port", "65535",
                         "--stop-timeout", "0", "--retry", "--help"};
    const auto cfg = parseEchoClientOptions(9, custom);
    check(cfg.host == "192.0.2.1" && cfg.port == 65535 && cfg.stopTimeout == 0.0 &&
          cfg.retry && cfg.help, "could not parse valid options");
    const char* fraction[]{"echo_client", "--port", "1", "--stop-timeout", "0.125"};
    const auto fractional = parseEchoClientOptions(5, fraction);
    check(fractional.port == 1 && fractional.stopTimeout == 0.125, "invalid lower port or fractional timeout");

    for (const auto& bad : std::vector<std::vector<const char*>>{
             {"--unknown"}, {"--host"}, {"--host", ""}, {"--host", "localhost"}, {"--host", "256.0.0.1"},
             {"--host", "::1"}, {"--port"}, {"--port", "0"}, {"--port", "65536"}, {"--port", "-1"},
             {"--port", "1a"}, {"--port", "+1"}, {"--stop-timeout"}, {"--stop-timeout", ""},
             {"--stop-timeout", "-0.1"}, {"--stop-timeout", "nan"}, {"--stop-timeout", "inf"},
             {"--stop-timeout", "1s"}, {"--stop-timeout", "1e99"}, {"--stop-timeout", " 1"},
             {"--stop-timeout", "+1"}}) {
        auto args = bad;
        args.insert(args.begin(), "echo_client");
        bool rejected = false;
        try {
            (void)parseEchoClientOptions(static_cast<int>(args.size()), args.data());
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        check(rejected, "invalid argument was accepted");
    }
}

void testPipe(const std::string& data, bool large) {
    Pipe input;
    TempFile output;
    const int inputFlags = ::fcntl(input.reader.get(), F_GETFL);
    const int outputFlags = ::fcntl(output.fd(), F_GETFL);
    check(inputFlags >= 0 && outputFlags >= 0, "could not read original fd flags");
    io.inputFd = input.reader.get();
    io.requireBackpressure = large;
    if (!large && !data.empty())
        io.outputFd = output.fd();

    {
        EventLoop loop(-1);
        SignalStop signals(&loop);
        EchoServer server(&loop, InetAddress("127.0.0.1", 0), "echo", large ? 0 : 1);
        server.start();
        EchoClient client(&loop, target(server.listenAddress()), input.reader.get(), output.fd());
        client.stopOnSignal(signals);
        client.start();

        if (data.empty())
            input.writer.reset(); // 进入事件循环前就制造只带 HUP 的空管道。
        std::thread writer([&] {
            if (data.empty())
                return;
            const std::string_view bytes(data);
            if (large) {
                writeAll(input.writer.get(), bytes);
            } else {
                writeAll(input.writer.get(), bytes.substr(0, 2));
                std::this_thread::sleep_for(10ms);
                writeAll(input.writer.get(), bytes.substr(2));
            }
            input.writer.reset();
        });
        runLoop(loop);
        writer.join();
    }

    check(output.contents() == data, "pipe echo differs from the original bytes");
    check(::fcntl(input.reader.get(), F_GETFL) == inputFlags && ::fcntl(output.fd(), F_GETFL) == outputFlags,
          "client changed the flags or closed borrowed descriptors");
    if (large) {
        check(io.blockedSend && io.readBytes == data.size() && io.sentBytes == data.size(),
              "the client did not recover from real TCP send backpressure");
    } else if (!data.empty()) {
        check(io.interruptedWrites == 1 && io.shortWrites > 0, "did not exercise EINTR and partial output");
    }
}

void testFileFallback() {
    TempFile input;
    TempFile output;
    const std::string data = binaryData(2 * 1024 * 1024 + 13);
    writeAll(input.fd(), data);
    input.rewind();
    io.inputFd = input.fd();
    {
        EventLoop loop(-1);
        SignalStop signals(&loop);
        EchoServer server(&loop, InetAddress("127.0.0.1", 0), "echo", 1);
        server.start();
        EchoClient client(&loop, target(server.listenAddress()), input.fd(), output.fd());
        client.stopOnSignal(signals);
        client.start();
        runLoop(loop);
    }
    check(io.epollDenied == 1, "regular file did not use the EPERM fallback");
    check(output.contents() == data, "file echo differs from the original bytes");
    check(::fcntl(input.fd(), F_GETFL) >= 0, "client closed the borrowed input file");
}

void testRegistrationFailure() {
    Pipe input;
    TempFile output;
    io.inputFd = input.reader.get();
    io.addError = EIO;
    EventLoop loop(-1);
    EchoServer server(&loop, InetAddress("127.0.0.1", 0), "echo", 0);
    server.start();
    EchoClient client(&loop, target(server.listenAddress()), input.reader.get(), output.fd());
    client.start();
    bool failed = false;
    try {
        runLoop(loop);
    } catch (const std::system_error& error) {
        failed = error.code().value() == EIO;
    }
    check(failed, "non-EPERM registration failure did not escape the loop");
}

void testRetry() {
    Pipe input;
    TempFile output;
    EventLoop loop(-1);
    SignalStop signals(&loop);
    TcpServer server(&loop, InetAddress("127.0.0.1", 0), "rotate");
    const std::string remainder = std::string("after retry\0", 12) + u8"剩余数据";
    int connections = 0;
    server.setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected() && ++connections == 2) {
            writeAll(input.writer.get(), remainder);
            input.writer.reset();
        }
    });
    server.setMessageCallback([&](const TcpConnectionPtr& conn, Buffer* buffer, Timestamp) {
        if (connections == 1) {
            if (buffer->readableBytes() < 6)
                return;
            check(buffer->retrieveAllAsString() == "rotate", "first pipe segment did not reach the server");
            conn->forceClose();
        } else {
            conn->send(buffer);
        }
    });
    server.start();
    auto options = target(server.listenAddress());
    options.retry = true;
    EchoClient client(&loop, options, input.reader.get(), output.fd());
    client.stopOnSignal(signals);
    writeAll(input.writer.get(), "rotate");
    client.start();
    runLoop(loop);
    check(connections == 2 && output.contents() == remainder, "reconnect lost the remaining pipe input");
}

void testSignalStop(double timeout, bool sendSecondSignal) {
    Pipe input;
    TempFile output;
    Fd accepted;
    EventLoop loop(-1);
    SignalStop signals(&loop);
    Acceptor listener(&loop, InetAddress("127.0.0.1", 0), false);
    listener.setNewConnectionCallback([&](int fd, const InetAddress&) { accepted.reset(fd); });
    listener.listen();

    auto options = target(listener.listenAddress());
    options.stopTimeout = timeout;
    auto firstSignal = Clock::time_point{};
    bool sawFin = false;
    EchoClient client(&loop, options, input.reader.get(), output.fd());
    client.stopOnSignal(signals);
    writeAll(input.writer.get(), "x");
    client.start();
    loop.runEvery(0.005, [&] {
        if (accepted.get() < 0 || sawFin)
            return;
        char byte;
        const ssize_t n = ::recv(accepted.get(), &byte, 1, MSG_DONTWAIT);
        if (n > 0 && firstSignal == Clock::time_point{}) {
            check(byte == 'x', "client did not forward the input marker before signaling");
            firstSignal = Clock::now();
            check(::raise(SIGTERM) == 0, "could not send first signal");
        } else if (n == 0) {
            sawFin = true;
            if (sendSecondSignal)
                check(::raise(SIGINT) == 0, "could not send second signal");
            // 保持对端 fd 打开，客户端须靠死线或二次信号退出。
        }
    });
    runLoop(loop);
    check(firstSignal != Clock::time_point{} && output.contents().empty(), "black-hole signal path was not exercised");
    const auto elapsed = Clock::now() - firstSignal;
    if (sendSecondSignal || timeout == 0.0)
        check(elapsed < 1s && (!sendSecondSignal || sawFin), "force stop did not exit before the deadline");
    else
        check(sawFin && elapsed >= 45ms && elapsed < 1s, "client did not wait for its stop timeout");
}

void testSignalBeforeConnect() {
    Pipe input;
    TempFile output;
    EventLoop loop(-1);
    SignalStop signals(&loop);
    Acceptor bound(&loop, InetAddress("127.0.0.1", 0), false); // 绑定端口但不监听。
    auto options = target(bound.listenAddress());
    options.stopTimeout = 5.0;
    EchoClient client(&loop, options, input.reader.get(), output.fd());
    client.stopOnSignal(signals);
    writeAll(input.writer.get(), "x");
    input.writer.reset();
    client.start();
    check(::raise(SIGTERM) == 0, "could not signal before the connection was established");
    const auto start = Clock::now();
    runLoop(loop);
    char pending;
    check(Clock::now() - start < 1s && ::read(input.reader.get(), &pending, 1) == 1 && pending == 'x',
          "a stop before connect waited for the deadline or consumed input");
}

int countEntries(const char* path) {
    DIR* dir = ::opendir(path);
    check(dir != nullptr, "could not inspect /proc");
    int count = 0;
    while (const auto* entry = ::readdir(dir)) {
        if (entry->d_name[0] != '.')
            ++count;
    }
    ::closedir(dir);
    return count;
}

template<typename Callback>
void runTest(const char* name, Callback test) {
    currentTest = name;
    io = {};
    const int fds = countEntries("/proc/self/fd");
    const int tasks = countEntries("/proc/self/task");
    sigset_t before{};
    check(::pthread_sigmask(SIG_SETMASK, nullptr, &before) == 0, "could not read the original signal mask");
    test();
    check(countEntries("/proc/self/fd") == fds, "descriptor leak");
    const auto deadline = Clock::now() + 1s;
    while (countEntries("/proc/self/task") != tasks && Clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    check(countEntries("/proc/self/task") == tasks, "worker thread leak");
    sigset_t after{};
    check(::pthread_sigmask(SIG_SETMASK, nullptr, &after) == 0, "could not read the restored signal mask");
    for (int signal = 1; signal < NSIG; ++signal)
        check(::sigismember(&before, signal) == ::sigismember(&after, signal), "signal mask was not restored");
}
} // namespace

int main() {
    Logger::setLevel(LogLevel::WARN);
    runTest("options", testOptions);
    runTest("empty pipe", [] { testPipe({}, false); });
    runTest("fragmented UTF-8 and binary pipe", [] {
        testPipe(u8"分片回声" + std::string("\0\xff\n", 3), false);
    });
    runTest("large pipe with backpressure", [] { testPipe(binaryData(2 * 1024 * 1024 + 31), true); });
    runTest("regular file fallback", testFileFallback);
    runTest("non-EPERM registration error", testRegistrationFailure);
    runTest("passive disconnect and retry", testRetry);
    runTest("signal before connect", testSignalBeforeConnect);
    runTest("signal deadline", [] { testSignalStop(0.05, false); });
    runTest("zero signal timeout", [] { testSignalStop(0.0, false); });
    runTest("second signal", [] { testSignalStop(5.0, true); });
    std::cout << "test_echo_client_support: all passed\n";
}
