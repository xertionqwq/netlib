#include "netlib/tcpConnection.h"
#include "netlib/tcpConnection.h"
#include "netlib/timer.h"

#include <algorithm>
#include <any>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <future>
#include <iostream>
#include <poll.h>
#include <string>
#include <sys/resource.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <thread>
#include <vector>

using namespace netlib;

TcpConnectionPtr makeTcpConnectionInOtherTranslationUnit(EventLoop* loop, int fd);
void shutdownTcpConnectionInOtherTranslationUnit(const TcpConnectionPtr& conn);
void forceCloseTcpConnectionInOtherTranslationUnit(const TcpConnectionPtr& conn);
void forceCloseWithDelayInOtherTranslationUnit(const TcpConnectionPtr& conn, double seconds);
void setWriteDrainTimeoutInOtherTranslationUnit(const TcpConnectionPtr& conn, double seconds);
void setContextInOtherTranslationUnit(TcpConnection& conn, std::any context);
const std::any& getContextInOtherTranslationUnit(const TcpConnection& conn);
std::any* getMutableContextInOtherTranslationUnit(TcpConnection& conn);

namespace {
const char* currentTest = "setup";

void check(bool condition, const char* message) {
    if (!condition) {
        // 错误路径测试会捕获 stderr，失败诊断使用 stdout 避免被一起捕获。
        std::cout << "[FAIL] " << currentTest << ": " << message << std::endl;
        std::exit(EXIT_FAILURE);
    }
}

template <typename Callback>
void expectAbort(Callback callback) {
    const pid_t child = ::fork();
    check(child >= 0, "fork failed");
    if (child == 0) {
        const rlimit limit{0, 0};
        if (::setrlimit(RLIMIT_CORE, &limit) != 0 ||
            std::freopen("/dev/null", "w", stderr) == nullptr)
            ::_exit(2);
        callback();
        ::_exit(0);
    }
    int status = 0;
    pid_t waited;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    check(waited == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
          "wrong-thread context access did not abort");
}

struct IoProbe {
    int fd = -1;
    std::thread::id owner;
    std::vector<int> readErrors, sendErrors;
    size_t nextReadError = 0, nextSendError = 0;
    size_t shortSend = 0;
    int reads = 0, eofs = 0, shutdowns = 0;
    bool blockSends = false;
    bool blockAfterShortSend = false;
    Timestamp shortWriteTime;
};
IoProbe io;

void checkIoThread() {
    check(std::this_thread::get_id() == io.owner, "socket I/O ran outside the owning loop thread");
}
} // namespace

// 只包装当前被测连接，其他 fd 及没有注入的调用使用真实 Linux 接口。
extern "C" ssize_t __real_readv(int, const iovec*, int);
extern "C" ssize_t __wrap_readv(int fd, const iovec* vectors, int count) {
    if (fd == io.fd) {
        checkIoThread();
        ++io.reads;
        if (io.nextReadError < io.readErrors.size()) {
            errno = io.readErrors[io.nextReadError++];
            return -1;
        }
    }
    const ssize_t result = __real_readv(fd, vectors, count);
    if (fd == io.fd && result == 0)
        ++io.eofs;
    return result;
}

extern "C" ssize_t __real_send(int, const void*, size_t, int);
extern "C" ssize_t __wrap_send(int fd, const void* data, size_t length, int flags) {
    if (fd == io.fd) {
        checkIoThread();
        check((flags & MSG_NOSIGNAL) != 0, "socket send omitted MSG_NOSIGNAL");
        if (io.nextSendError < io.sendErrors.size()) {
            errno = io.sendErrors[io.nextSendError++];
            return -1;
        }
        if (io.blockSends) {
            errno = EAGAIN;
            return -1;
        }
        if (io.shortSend != 0) {
            length = std::min(length, io.shortSend);
            io.shortSend = 0;
            const ssize_t n = __real_send(fd, data, length, flags);
            if (n > 0 && io.blockAfterShortSend) {
                io.shortWriteTime = Timestamp::now();
                io.blockSends = true;
            }
            return n;
        }
    }
    return __real_send(fd, data, length, flags);
}

extern "C" int __real_shutdown(int, int);
extern "C" int __wrap_shutdown(int fd, int how) {
    if (fd == io.fd) {
        checkIoThread();
        if (how == SHUT_WR)
            ++io.shutdowns;
    }
    return __real_shutdown(fd, how);
}

namespace {
class SocketPair : private Noncopyable {
public:
    SocketPair() {
        check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                           0, fds_) == 0, "socketpair failed");
        const int size = 4096;
        check(::setsockopt(fds_[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof size) == 0,
              "could not limit kernel send buffer");
    }
    ~SocketPair() {
        if (fds_[0] >= 0)
            ::close(fds_[0]);
        closePeer();
    }
    int releaseConnection() {
        const int result = fds_[0];
        fds_[0] = -1;
        return result;
    }
    int peer() const { return fds_[1]; }
    void closePeer() {
        if (fds_[1] >= 0)
            ::close(fds_[1]);
        fds_[1] = -1;
    }
private:
    int fds_[2]{-1, -1};
};

struct Fixture : private Noncopyable {
    EventLoop loop;
    SocketPair pair;
    TcpConnectionPtr conn;
    const int fd;

    Fixture() : fd(pair.releaseConnection()) {
        io = IoProbe{};
        io.fd = fd;
        io.owner = std::this_thread::get_id();
        conn = makeTcpConnectionInOtherTranslationUnit(&loop, fd);
    }
    ~Fixture() {
        if (conn) {
            // 用例中的局部变量可能已析构，兜底清理不再调用业务通知。
            conn->setConnectionCallback({});
            conn->connectDestroyed();
            conn.reset();
        }
        io.fd = -1;
    }
    void runPending() {
        loop.queueInLoop([this] { loop.quit(); });
        loop.loop();
    }
};

class LogCapture : private Noncopyable {
public:
    LogCapture() {
        std::fflush(stderr);
        saved_ = ::dup(STDERR_FILENO);
        file_ = std::tmpfile();
        check(saved_ >= 0 && file_ != nullptr, "log capture setup failed");
        check(::dup2(::fileno(file_), STDERR_FILENO) >= 0, "log redirection failed");
    }
    ~LogCapture() {
        restore();
        std::fclose(file_);
    }
    std::string finish() {
        restore();
        check(std::fseek(file_, 0, SEEK_SET) == 0, "log rewind failed");
        std::string result;
        char bytes[1024];
        size_t count;
        while ((count = std::fread(bytes, 1, sizeof bytes, file_)) != 0)
            result.append(bytes, count);
        check(!std::ferror(file_), "log read failed");
        return result;
    }
private:
    void restore() {
        if (saved_ >= 0) {
            std::fflush(stderr);
            check(::dup2(saved_, STDERR_FILENO) >= 0, "log restoration failed");
            ::close(saved_);
            saved_ = -1;
        }
    }
    int saved_ = -1;
    std::FILE* file_ = nullptr;
};

bool fdClosed(int fd) {
    return ::fcntl(fd, F_GETFD) == -1 && errno == EBADF;
}

void waitReadable(int fd) {
    pollfd entry{fd, POLLIN, 0};
    int ready;
    do {
        ready = ::poll(&entry, 1, 3000);
    } while (ready < 0 && errno == EINTR);
    check(ready == 1 && (entry.revents & (POLLIN | POLLHUP)), "peer receive timed out");
}

std::string receiveExactly(int fd, size_t length) {
    std::string result(length, '\0');
    size_t received = 0;
    while (received < length) {
        waitReadable(fd);
        const ssize_t n = ::read(fd, result.data() + received, length - received);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        check(n > 0, "peer closed before expected bytes arrived");
        received += static_cast<size_t>(n);
    }
    return result;
}

std::string receiveUntilEof(int fd, size_t maximum) {
    std::string result;
    char bytes[8192];
    for (;;) {
        waitReadable(fd);
        const ssize_t n = ::read(fd, bytes, sizeof bytes);
        if (n == 0)
            return result;
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        check(n > 0, "peer read failed");
        result.append(bytes, static_cast<size_t>(n));
        check(result.size() <= maximum, "peer received unexpected extra bytes");
    }
}

void sendPeer(int fd, const std::string& data) {
    ssize_t n;
    do {
        n = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    check(n >= 0 && static_cast<size_t>(n) == data.size(), "small peer message could not be sent");
}

std::string pattern(size_t length) {
    std::string result(length, '\0');
    for (size_t i = 0; i < length; ++i)
        result[i] = static_cast<char>(i % 251);
    return result;
}

void test_creation_and_optional_callbacks() {
    for (bool establish : {false, true}) {
        Fixture f;
        check(f.conn->getLoop() == &f.loop && f.conn->name() == "tcpconnection-test",
              "connection identity changed");
        check(f.conn->localAddress().port() == 8080 &&
              f.conn->peerAddress().toIpPort() == "127.0.0.1:9000", "address metadata changed");
        check(!f.conn->connected() && !f.conn->disconnected(), "initial state is not Connecting");
        Buffer untouched;
        untouched.append("retained", 8);
        f.conn->send(&untouched);
        check(untouched.readableBytes() == 8, "unestablished send consumed a Buffer");
        if (establish)
            f.conn->connectEstablished(); // 不设置任何回调也应允许建立与清理。
        f.conn->connectDestroyed();
        f.conn->connectDestroyed();
        f.conn->send(&untouched);
        f.conn->shutdown();
        f.conn->forceClose();
        check(f.conn->disconnected() && untouched.readableBytes() == 8 && !fdClosed(f.fd),
              "cleanup state, rejected Buffer, or Socket ownership changed");
        f.conn.reset();
        check(fdClosed(f.fd), "last connection reference did not release fd");
    }
}

void test_context_in_callbacks() {
    struct ParsedInput {
        std::string bytes;
        size_t fragments = 0;
    };
    Fixture f;
    check(!getContextInOtherTranslationUnit(*f.conn).has_value() &&
          std::any_cast<ParsedInput>(f.conn->getMutableContext()) == nullptr,
          "connection context was not initially empty");
    std::thread configure([&] {
        setContextInOtherTranslationUnit(*f.conn, ParsedInput{});
        check(std::any_cast<ParsedInput>(&f.conn->getContext()) != nullptr &&
              std::any_cast<int>(f.conn->getMutableContext()) == nullptr,
              "pre-establishment context had the wrong type");
    });
    configure.join();

    const std::vector<std::string> fragments{"first\r", "\n", std::string("body\0", 5)};
    const std::string expected = fragments[0] + fragments[1] + fragments[2];
    int down = 0;
    f.conn->setConnectionCallback([&](const TcpConnectionPtr& conn) {
        const auto* input = std::any_cast<ParsedInput>(&getContextInOtherTranslationUnit(*conn));
        check(input != nullptr, "connection callback lost its context");
        if (conn->connected()) {
            check(input->fragments == 0 && input->bytes.empty(), "up callback lost the initial state");
        } else if (conn->disconnected()) {
            check(input->fragments == fragments.size() && input->bytes == expected,
                  "down callback did not see the final context");
            ++down;
        }
    });
    f.conn->setMessageCallback([&](const TcpConnectionPtr& conn, Buffer* buffer, Timestamp) {
        auto* input = std::any_cast<ParsedInput>(getMutableContextInOtherTranslationUnit(*conn));
        check(input && input->fragments < fragments.size(), "message callback lost its context");
        const std::string data = buffer->retrieveAllAsString();
        check(data == fragments[input->fragments], "unexpected message fragment");
        input->bytes += data;
        ++input->fragments;
        if (input->fragments < fragments.size())
            sendPeer(f.pair.peer(), fragments[input->fragments]);
        else
            check(::shutdown(f.pair.peer(), SHUT_WR) == 0, "peer half-close failed");
    });
    f.conn->setCloseCallback([&](const TcpConnectionPtr&) { f.loop.quit(); });
    f.conn->connectEstablished();
    sendPeer(f.pair.peer(), fragments.front());
    f.loop.runAfter(2.0, [] { check(false, "context callback test timed out"); });
    f.loop.loop();
    check(down == 1, "context test missed the down callback");
    f.conn->connectDestroyed();
    const auto* input = std::any_cast<ParsedInput>(&f.conn->getContext());
    check(input && input->bytes == expected, "connection cleanup erased the context");

    f.conn->setContext(42);
    const auto* replacement = std::any_cast<int>(&f.conn->getContext());
    check(replacement && *replacement == 42 && std::any_cast<ParsedInput>(f.conn->getMutableContext()) == nullptr,
          "assigning a new context type did not replace the old one");
    f.conn->setContext(std::any{});
    check(!f.conn->getContext().has_value(), "assigning an empty any did not clear the context");
}

void test_context_lifetime() {
    struct TrackedContext {
        explicit TrackedContext(int& destructions) : destructions(destructions) {}
        ~TrackedContext() { ++destructions; }
        int& destructions;
    };
    int destructions = 0;
    Fixture f;
    f.conn->getMutableContext()->emplace<TrackedContext>(destructions);
    auto retained = f.conn;
    int down = 0;
    f.conn->setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->disconnected()) {
            check(std::any_cast<TrackedContext>(&conn->getContext()) != nullptr,
                  "connectDestroyed cleared the context before notifying down");
            ++down;
        }
    });
    f.conn->connectEstablished();
    f.conn->connectDestroyed();
    f.conn.reset();
    check(down == 1 && destructions == 0 && !fdClosed(f.fd),
          "connection cleanup released the context while a reference remained");
    retained.reset();
    check(destructions == 1 && fdClosed(f.fd), "last connection reference did not release the context");
}

void test_context_thread_affinity() {
    using AccessContext = void (*)(TcpConnection&);
    const AccessContext accessors[] = {
        [](TcpConnection& conn) { conn.setContext(1); },
        [](TcpConnection& conn) { (void)conn.getContext(); },
        [](TcpConnection& conn) { (void)conn.getMutableContext(); },
    };
    for (const auto access : accessors) {
        expectAbort([access] {
            Fixture f;
            f.conn->connectEstablished();
            std::thread worker([&] { access(*f.conn); });
            worker.join();
        });
    }
}

void test_read_binary_timestamp_and_eof() {
    Fixture f;
    std::string received, lifecycle;
    int closed = 0;
    f.conn->setConnectionCallback([&](const TcpConnectionPtr& c) {
        lifecycle += c->connected() ? 'U' : 'D';
    });
    f.conn->setMessageCallback([&](const TcpConnectionPtr& c, Buffer* buffer, Timestamp time) {
        check(c == f.conn && f.loop.isInLoopTread(), "message callback owner changed");
        check(time.toString() == f.loop.pollReturnTime().toString(), "receive timestamp was lost");
        received += buffer->retrieveAllAsString();
    });
    f.conn->setCloseCallback([&](const TcpConnectionPtr& c) {
        check(c->disconnected(), "close callback ran before state changed");
        ++closed;
        lifecycle += 'C';
        f.loop.quit();
    });
    f.conn->connectEstablished();
    const std::string payload("before\0EOF", 10);
    sendPeer(f.pair.peer(), payload);
    check(::shutdown(f.pair.peer(), SHUT_WR) == 0, "peer half-close failed");
    f.loop.loop();
    check(received == payload && lifecycle == "UDC" && closed == 1 && io.reads >= 2,
          "EOF lost pending bytes or duplicated lifecycle callbacks");
    check(io.shutdowns == 1 && receiveUntilEof(f.pair.peer(), 0).empty(),
          "EOF did not send FIN while a connection reference remained alive");
    f.conn->connectDestroyed();
    f.conn->connectDestroyed();
    check(lifecycle == "UDC", "final cleanup duplicated down notification");
}

void test_read_error_classification() {
    for (int error : {EINTR, EAGAIN, EWOULDBLOCK, ECONNRESET, EIO, EBADF}) {
        Fixture f;
        const bool terminal = error != EINTR && error != EAGAIN && error != EWOULDBLOCK;
        std::string received;
        int closed = 0;
        f.conn->setMessageCallback([&](const TcpConnectionPtr&, Buffer* b, Timestamp) {
            received += b->retrieveAllAsString();
            f.loop.quit();
        });
        f.conn->setCloseCallback([&](const TcpConnectionPtr&) { ++closed; f.loop.quit(); });
        f.conn->connectEstablished();
        sendPeer(f.pair.peer(), "retry");
        io.readErrors = {error};
        LogCapture log;
        f.loop.loop();
        const std::string output = log.finish();
        check(io.nextReadError == 1, "read error injection did not reach connection");
        if (terminal) {
            check(f.conn->disconnected() && received.empty() && closed == 1 && io.reads == 1,
                  "terminal read error did not close exactly once");
            check(output.find("TcpConnection::handleRead [tcpconnection-test]") != std::string::npos &&
                  output.find("fd=" + std::to_string(f.fd)) != std::string::npos &&
                  output.find("errno=" + std::to_string(error)) != std::string::npos,
                  "read error log lost original errno or connection identity");
        } else {
            check(f.conn->connected() && received == "retry" && closed == 0 && io.reads >= 2 &&
                  output.empty(), "recoverable read error closed connection or prevented retry");
        }
    }
}

void test_send_overloads_and_callback_snapshot() {
    Fixture f;
    f.conn->connectEstablished();
    int completed = 0;
    f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr& c) {
        check(c == f.conn && f.loop.isInLoopTread(), "write completion owner changed");
        if (++completed == 3)
            f.loop.quit();
    });
    const char raw[] = {'r', '\0', 'w'};
    const std::string text("s\0t", 3);
    Buffer buffer;
    buffer.append("prefix", 6);
    buffer.retrieveAll();
    buffer.append("b\0f", 3);
    f.conn->send(raw, sizeof raw);
    f.conn->send(text);
    f.conn->send(&buffer);
    f.conn->send(nullptr, 0);
    f.conn->send(std::string());
    f.conn->send(&buffer);
    check(buffer.readableBytes() == 0 && completed == 0, "Buffer consumption or callback timing changed");
    f.conn->setWriteCompleteCallback({});
    check(receiveExactly(f.pair.peer(), 9) == std::string("r\0ws\0tb\0f", 9),
          "send overloads corrupted binary data or ordering");
    f.loop.loop();
    check(completed == 3, "empty send notified or queued callback lost its snapshot");
}

void test_cross_thread_send_owns_data_and_connection() {
    Fixture f;
    f.conn->connectEstablished();
    const std::weak_ptr<TcpConnection> weak = f.conn;
    int completed = 0;
    f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr& c) {
        check(f.loop.isInLoopTread(), "cross-thread completion ran outside loop");
        if (++completed == 3) {
            c->connectDestroyed();
            f.loop.quit();
        }
    });
    std::thread producer([conn = f.conn] {
        char raw[] = {'r', '\0', 'w'};
        conn->send(raw, sizeof raw);
        std::fill(raw, raw + sizeof raw, 'x');
        std::string text("s\0t", 3);
        conn->send(text);
        text.assign(4096, 'x');
        Buffer buffer;
        buffer.append("b\0f", 3);
        conn->send(&buffer);
        check(buffer.readableBytes() == 0, "cross-thread Buffer consumption was deferred");
        buffer.append("overwritten", 11);
    });
    producer.join();
    f.conn.reset();
    check(!weak.expired(), "queued send did not retain connection");
    f.loop.loop();
    check(completed == 3 && weak.expired(), "queued send leaked or lost connection ownership");
    check(receiveExactly(f.pair.peer(), 9) == std::string("r\0ws\0tb\0f", 9),
          "cross-thread send borrowed caller storage");
    check(fdClosed(f.fd), "queued callbacks retained fd after completion");
}

void test_buffered_send_order_and_retry() {
    {
        Fixture f;
        f.conn->connectEstablished();
        int completed = 0;
        f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; f.loop.quit(); });
        const std::string first = pattern(128 * 1024), second = pattern(96 * 1024);
        const std::string expected = first + second + "tail";
        Buffer tail;
        tail.append("tail", 4);
        io.shortSend = 7;
        f.conn->send(first);
        f.conn->send(second.data(), second.size());
        f.conn->send(&tail);
        std::string received;
        std::thread reader([&] { received = receiveExactly(f.pair.peer(), expected.size()); });
        f.loop.loop();
        reader.join();
        check(received == expected && completed == 1 && tail.readableBytes() == 0,
              "partial write or subsequent buffered send lost message ordering");
    }
    for (const auto& errors : {std::vector<int>{EINTR}, std::vector<int>{EAGAIN, EINTR, EAGAIN}}) {
        Fixture f;
        f.conn->connectEstablished();
        int completed = 0;
        f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; f.loop.quit(); });
        io.sendErrors = errors;
        f.conn->send("retry");
        f.loop.loop();
        check(completed == 1 && f.conn->connected() && io.nextSendError == errors.size() &&
              receiveExactly(f.pair.peer(), 5) == "retry", "retryable send error lost data or closed");
    }
}

void test_terminal_send_errors() {
    for (bool buffered : {false, true}) {
        Fixture f;
        f.conn->connectEstablished();
        int closed = 0, completed = 0;
        f.conn->setCloseCallback([&](const TcpConnectionPtr&) { ++closed; f.loop.quit(); });
        f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
        LogCapture log;
        if (buffered) {
            io.shortSend = 1;
            f.conn->send("buffered");
            io.sendErrors = {ECONNRESET};
            f.loop.loop();
        } else {
            f.pair.closePeer();
            f.conn->send("closed peer"); // 真实 EPIPE，保留默认 SIGPIPE 行为。
        }
        const std::string output = log.finish();
        check(f.conn->disconnected() && closed == 1 && completed == 0,
              "terminal write error did not close once without completion");
        check(output.find(buffered ? "TcpConnection::handleWrite" : "TcpConnection::sendInLoop")
                  != std::string::npos &&
              output.find("errno=" + std::to_string(buffered ? ECONNRESET : EPIPE)) != std::string::npos,
              "write error log lost failing operation or errno");
    }
}

void test_high_water_notification() {
    Fixture f;
    f.conn->connectEstablished();
    const std::weak_ptr<TcpConnection> weak = f.conn;
    const size_t mark = 64 * 1024 * 1024; // 验证公开行为，不修改私有阈值。
    int notifications = 0, completed = 0;
    f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
    f.conn->setHighWaterMarkCallback([&](const TcpConnectionPtr& c, size_t bytes) {
        check(f.loop.isInLoopTread() && bytes == mark, "high-water notification arguments changed");
        ++notifications;
        c->connectDestroyed();
        f.loop.quit();
    });
    io.blockSends = true;
    f.conn->send(std::string(mark, 'h'));
    f.conn->send("above threshold");
    check(notifications == 0, "high-water callback ran inline");
    f.conn->setHighWaterMarkCallback({});
    f.conn.reset();
    check(!weak.expired(), "queued high-water notification did not retain connection");
    f.loop.loop();
    check(notifications == 1 && completed == 0 && weak.expired(),
          "high-water notification repeated above threshold or lost callback snapshot");
}

void test_empty_shutdown_preserves_reading() {
    Fixture f;
    f.conn->connectEstablished();
    shutdownTcpConnectionInOtherTranslationUnit(f.conn);
    f.conn->shutdown();
    std::thread duplicate([conn = f.conn] { conn->shutdown(); });
    duplicate.join();
    char byte;
    check(io.shutdowns == 1 && ::read(f.pair.peer(), &byte, 1) == 0,
          "empty shutdown did not send FIN exactly once");
    check(!f.conn->connected() && !f.conn->disconnected(), "half-close marked connection disconnected");
    std::string received;
    f.conn->setMessageCallback([&](const TcpConnectionPtr&, Buffer* b, Timestamp) {
        received += b->retrieveAllAsString();
        f.loop.quit();
    });
    sendPeer(f.pair.peer(), "after FIN");
    f.loop.loop();
    check(received == "after FIN" && io.shutdowns == 1, "half-close disabled reading");
}

void test_graceful_shutdown_drains_output() {
    Fixture f;
    std::string lifecycle, received, reply;
    int completed = 0;
    f.conn->setConnectionCallback([&](const TcpConnectionPtr& c) {
        lifecycle += c->connected() ? 'U' : 'D';
    });
    f.conn->setCloseCallback([&](const TcpConnectionPtr&) { lifecycle += 'C'; f.loop.quit(); });
    f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
    f.conn->setMessageCallback([&](const TcpConnectionPtr&, Buffer* b, Timestamp) {
        reply += b->retrieveAllAsString();
    });
    f.conn->connectEstablished();
    const std::string payload = pattern(512 * 1024);
    f.conn->send(payload);
    std::thread closer([conn = f.conn] { shutdownTcpConnectionInOtherTranslationUnit(conn); });
    closer.join();
    check(io.shutdowns == 0, "shutdown ran before output drained");
    f.conn->send("late");
    std::thread peer([&] {
        received = receiveUntilEof(f.pair.peer(), payload.size());
        sendPeer(f.pair.peer(), "reply");
        check(::shutdown(f.pair.peer(), SHUT_WR) == 0, "peer half-close failed");
    });
    f.loop.loop();
    peer.join();
    check(received == payload && reply == "reply" && completed == 1 && io.shutdowns == 1 &&
          lifecycle == "UDC" && f.conn->disconnected(), "graceful shutdown lost data or lifecycle");
}

void test_peer_eof_drains_output() {
    for (bool localShutdown : {false, true}) {
        Fixture f;
        std::string lifecycle, received;
        int completed = 0;
        f.conn->setConnectionCallback([&](const TcpConnectionPtr& c) {
            lifecycle += c->connected() ? 'U' : 'D';
        });
        f.conn->setCloseCallback([&](const TcpConnectionPtr&) {
            lifecycle += 'C';
            f.loop.quit();
        });
        f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
        f.conn->connectEstablished();
        const std::string payload = pattern(512 * 1024);
        f.conn->send(payload); // 真实 SO_SNDBUF=4096，读端暂不消费，必然积压。
        if (localShutdown)
            f.conn->shutdown();
        check(::shutdown(f.pair.peer(), SHUT_WR) == 0, "peer half-close failed");

        std::thread peer;
        f.loop.queueInLoop([&] {
            check(io.eofs == 1 && !f.conn->connected() && !f.conn->disconnected() &&
                  lifecycle == "U" && io.shutdowns == 0,
                  "peer EOF closed before buffered output drained");
            Buffer rejected;
            rejected.append("late", 4);
            f.conn->send(&rejected);
            check(rejected.readableBytes() == 4, "peer EOF still accepted a new send");
            const int reads = io.reads;
            f.loop.queueInLoop([&, reads] {
                check(io.reads == reads && io.eofs == 1,
                      "peer EOF left read interest enabled");
                peer = std::thread([&] {
                    // 保留 f.conn 引用，验证 FIN 不依赖最后一个 shared_ptr 析构。
                    received = receiveUntilEof(f.pair.peer(), payload.size());
                });
            });
        });
        f.loop.loop();
        peer.join();
        check(received == payload && lifecycle == "UDC" && completed == 1 &&
              io.eofs == 1 && io.shutdowns == 1 && f.conn->disconnected(),
              "peer EOF truncated output or duplicated completion/close notifications");
    }
}

void test_peer_eof_abort_pending_output() {
    for (bool force : {false, true}) {
        Fixture f;
        std::string lifecycle, received;
        int completed = 0;
        const std::weak_ptr<TcpConnection> weak = f.conn;
        f.conn->setConnectionCallback([&](const TcpConnectionPtr& c) {
            lifecycle += c->connected() ? 'U' : 'D';
        });
        f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
        f.conn->setCloseCallback([&](const TcpConnectionPtr& c) {
            lifecycle += 'C';
            c->connectDestroyed();
            f.conn.reset();
            f.loop.quit();
        });
        f.conn->connectEstablished();
        const std::string payload = pattern(512 * 1024);
        f.conn->send(payload);
        check(::shutdown(f.pair.peer(), SHUT_WR) == 0, "peer half-close failed");
        std::thread peer;
        f.loop.queueInLoop([&] {
            check(io.eofs == 1 && lifecycle == "U", "EOF did not defer pending output close");
            if (force)
                f.conn->forceClose();
            else
                io.sendErrors = {EPIPE};
            peer = std::thread([&] { received = receiveUntilEof(f.pair.peer(), payload.size()); });
        });
        f.loop.loop();
        peer.join();
        check(lifecycle == "UDC" && completed == 0 && io.shutdowns == 0 &&
              received.size() < payload.size() && weak.expired() && fdClosed(f.fd),
              "EOF drain could not be aborted safely by forceClose or a write error");
    }
}

void test_queued_send_and_stale_shutdown() {
    for (bool peerEof : {false, true}) {
        Fixture f;
        f.conn->connectEstablished();
        int completed = 0, closed = 0;
        f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
        f.conn->setCloseCallback([&](const TcpConnectionPtr&) { ++closed; f.loop.quit(); });
        std::thread producer([conn = f.conn] { conn->send("queued"); conn->shutdown(); });
        producer.join();
        if (peerEof) {
            check(::shutdown(f.pair.peer(), SHUT_WR) == 0, "peer half-close failed");
            f.loop.loop(); // 先处理 EOF，再处理已排队的发送和 shutdown。
            check(f.conn->disconnected() && closed == 1 && io.shutdowns == 1,
                  "EOF or stale shutdown duplicated the write shutdown");
        } else {
            f.runPending();
            char byte;
            check(::read(f.pair.peer(), &byte, 1) == 0 && io.shutdowns == 1 && closed == 0,
                  "queued send was accepted after shutdown began");
        }
        check(completed == 0, "discarded queued send reported completion");
    }
}

void test_force_close_discards_pending_output() {
    for (bool crossThread : {false, true}) {
        for (bool afterShutdown : {false, true}) {
            Fixture f;
            std::string lifecycle;
            int completed = 0;
            const std::weak_ptr<TcpConnection> weak = f.conn;
            f.conn->setConnectionCallback([&](const TcpConnectionPtr& c) {
                lifecycle += c->connected() ? 'U' : 'D';
            });
            f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
            f.conn->setCloseCallback([&](const TcpConnectionPtr& c) {
                check(f.loop.isInLoopTread() && !weak.expired(), "forceClose lost owner thread or lifetime");
                lifecycle += 'C';
                c->connectDestroyed();
                f.loop.quit();
            });
            f.conn->connectEstablished();
            const size_t length = 512 * 1024;
            f.conn->send(std::string(length, 'f'));
            if (afterShutdown)
                f.conn->shutdown();
            {
                auto close = [conn = f.conn] {
                    forceCloseTcpConnectionInOtherTranslationUnit(conn);
                    conn->forceClose();
                };
                if (crossThread) {
                    std::thread closer(close);
                    closer.join();
                } else {
                    close();
                }
            }
            check(lifecycle == "U", "forceClose ran inline");
            f.conn.reset();
            check(!weak.expired(), "forceClose task did not retain connection");
            f.loop.loop();
            check(lifecycle == "UDC" && completed == 0 && io.shutdowns == 0 && weak.expired() &&
                  fdClosed(f.fd), "forceClose waited for output, leaked, or notified twice");
            check(receiveUntilEof(f.pair.peer(), length).size() < length,
                  "forceClose unexpectedly drained all output");
        }
    }
}

void test_force_close_with_delay_allows_graceful_shutdown() {
    Fixture f;
    constexpr double delay = 0.05;
    int closed = 0, completed = 0;
    f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
    f.conn->connectEstablished();
    const Timestamp deadline = addTime(Timestamp::now(), delay);
    f.conn->setCloseCallback([&](const TcpConnectionPtr&) {
        check(!(Timestamp::now() < deadline), "delayed force close ran before its deadline");
        ++closed;
        f.loop.quit();
    });
    forceCloseWithDelayInOtherTranslationUnit(f.conn, delay);
    check(f.conn->connected() && closed == 0, "scheduling changed connection state");

    Buffer pending;
    pending.append("pending", 7);
    io.blockSends = true;
    f.conn->send(&pending);
    check(pending.readableBytes() == 0, "delayed force close blocked send");
    f.conn->shutdown();
    check(!f.conn->connected() && !f.conn->disconnected() && io.shutdowns == 0,
          "shutdown did not enter Disconnecting with buffered output");

    f.loop.runAfter(2.0, [] { check(false, "delayed force close did not abort the drain"); });
    f.loop.loop();
    check(f.conn->disconnected() && closed == 1 && completed == 0 && io.shutdowns == 0,
          "delayed force close drained output or did not close exactly once");
    f.conn.reset();
    check(receiveUntilEof(f.pair.peer(), 0).empty(), "peer received discarded output");
}

void test_force_close_with_delay_after_peer_eof() {
    for (bool retainConnection : {false, true}) {
        Fixture f;
        int closed = 0;
        const std::weak_ptr<TcpConnection> weak = f.conn;
        f.conn->setCloseCallback([&](const TcpConnectionPtr& c) {
            check(c->disconnected() && io.eofs == 1 && io.shutdowns == 1,
                  "peer EOF did not close the connection normally");
            ++closed;
            if (!retainConnection)
                f.conn.reset();
        });
        f.conn->connectEstablished();
        if (!retainConnection)
            f.conn->forceCloseWithDelay(5.0);
        f.conn->forceCloseWithDelay(0.03);
        check(::shutdown(f.pair.peer(), SHUT_WR) == 0, "peer half-close failed");
        f.loop.runAfter(0.05, [&] { f.loop.quit(); });
        f.loop.loop();
        check(closed == 1, "short delayed force close missed EOF or duplicated close notification");
        if (retainConnection) {
            check(f.conn->disconnected() && !fdClosed(f.fd), "retained reference lost socket ownership");
        } else {
            // 待办批次的临时强引用已释放，长定时器仍由 EventLoop 持有。
            check(weak.expired() && fdClosed(f.fd), "delayed force close retained the connection or fd");
        }
    }
}

void test_force_close_with_delay_boundaries() {
    for (double seconds : {0.0, -0.03}) {
        Fixture f;
        int closed = 0;
        f.conn->setCloseCallback([&](const TcpConnectionPtr&) { ++closed; });
        f.conn->connectEstablished();
        const auto timersBefore = Timer::numCreated();
        f.conn->forceCloseWithDelay(seconds);
        check(Timer::numCreated() == timersBefore && closed == 0 &&
              !f.conn->connected() && !f.conn->disconnected(),
              "nonpositive delay did not queue an immediate force close");
        f.runPending();
        check(f.conn->disconnected() && closed == 1, "nonpositive delay did not close in pending tasks");
    }

    Fixture f;
    const auto timersBefore = Timer::numCreated();
    for (double seconds : {0.05, 0.0, -0.03})
        f.conn->forceCloseWithDelay(seconds);
    check(!f.conn->connected() && !f.conn->disconnected(), "delayed force close changed Connecting state");
    f.conn->connectDestroyed();
    for (double seconds : {0.05, 0.0, -0.03})
        f.conn->forceCloseWithDelay(seconds);
    check(f.conn->disconnected() && Timer::numCreated() == timersBefore,
          "delayed force close changed Disconnected state or scheduled a timer in an inactive state");
}

void test_cross_thread_force_close_with_delay() {
    Fixture f;
    constexpr double delay = 0.03;
    Timestamp deadline;
    int closed = 0;
    f.conn->setCloseCallback([&](const TcpConnectionPtr&) {
        check(f.loop.isInLoopTread(), "cross-thread delayed close ran outside the owning loop");
        check(!(Timestamp::now() < deadline), "cross-thread delayed close ran before its deadline");
        ++closed;
        f.loop.quit();
    });
    f.conn->connectEstablished();
    f.conn->shutdown(); // 从 Disconnecting 状态注册延迟关闭。
    f.loop.setPollTimeoutMs(-1);
    f.loop.runAfter(2.0, [] { check(false, "cross-thread delayed close did not wake the loop"); });

    std::promise<void> loopRunning;
    auto ready = loopRunning.get_future();
    std::thread closer([&, conn = f.conn] {
        ready.wait();
        conn->forceCloseWithDelay(delay);
    });
    f.loop.queueInLoop([&] {
        deadline = addTime(Timestamp::now(), delay);
        loopRunning.set_value();
    });
    f.loop.loop();
    closer.join();
    check(f.conn->disconnected() && closed == 1, "cross-thread delayed close did not close exactly once");
}

void test_write_drain_timeout_after_peer_eof() {
    for (bool enableAfterEof : {false, true}) {
        Fixture f;
        constexpr double timeout = 0.05;
        if (!enableAfterEof)
            setWriteDrainTimeoutInOtherTranslationUnit(f.conn, timeout);
        int closed = 0, completed = 0;
        Timestamp earliest;
        f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
        f.conn->setCloseCallback([&](const TcpConnectionPtr& c) {
            check(c->disconnected() && io.eofs == 1 && !(Timestamp::now() < earliest),
                  "stalled drain closed before its deadline or before peer EOF");
            ++closed;
            f.loop.quit();
        });
        f.conn->connectEstablished();
        io.blockSends = true;
        f.conn->send("blocked at peer EOF");
        earliest = addTime(Timestamp::now(), timeout);
        check(::shutdown(f.pair.peer(), SHUT_WR) == 0, "peer half-close failed");
        if (enableAfterEof) {
            f.loop.queueInLoop([&] {
                check(io.eofs == 1 && !f.conn->connected() && !f.conn->disconnected(),
                      "peer EOF did not leave the connection draining");
                earliest = addTime(Timestamp::now(), timeout);
                f.conn->setWriteDrainTimeout(timeout);
            });
        }
        f.loop.runAfter(2.0, [] { check(false, "peer EOF drain timeout did not close the connection"); });
        f.loop.loop();
        check(closed == 1 && completed == 0 && io.shutdowns == 0, "stalled output was not abandoned");
        f.conn.reset();
        check(receiveUntilEof(f.pair.peer(), 0).empty(), "stalled output reached the peer");
    }
}

void test_write_drain_progress_and_half_close() {
    for (bool allowDrain : {false, true}) {
        Fixture f;
        constexpr double timeout = 0.06;
        const std::string payload = "partial write followed by buffered output";
        const std::string reply = "after FIN";
        std::string received;
        int closed = 0, completed = 0;
        bool passedInitialDeadline = false;
        f.conn->setWriteDrainTimeout(timeout);
        f.conn->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++completed; });
        f.conn->setMessageCallback([&](const TcpConnectionPtr&, Buffer* buffer, Timestamp) {
            received += buffer->retrieveAllAsString();
        });
        f.conn->setCloseCallback([&](const TcpConnectionPtr&) {
            check(passedInitialDeadline && !(Timestamp::now() < addTime(io.shortWriteTime, timeout)),
                  "partial send failed to extend the drain deadline");
            ++closed;
            f.loop.quit();
        });
        f.conn->connectEstablished();
        io.blockSends = true;
        f.conn->send(payload);

        f.loop.queueInLoop([&] {
            f.conn->shutdown();
            const Timestamp started = Timestamp::now();
            f.loop.runAt(addTime(started, 0.03), [&] {
                io.shortSend = 3;
                io.blockAfterShortSend = true;
                io.blockSends = false;
            });
            f.loop.runAt(addTime(started, timeout + 0.005), [&] {
                check(io.shortWriteTime.valid() && !f.conn->disconnected() && io.shutdowns == 0 && completed == 0,
                      "output was closed or drained at the initial deadline");
                passedInitialDeadline = true;
                if (allowDrain) {
                    io.blockSends = false;
                    f.loop.runAt(addTime(io.shortWriteTime, timeout + 0.02), [&] {
                        check(!f.conn->connected() && !f.conn->disconnected() && io.shutdowns == 1 && completed == 1,
                              "drain deadline closed the read half after FIN or output did not drain");
                        check(receiveUntilEof(f.pair.peer(), payload.size()) == payload,
                              "graceful drain lost output before FIN");
                        sendPeer(f.pair.peer(), reply);
                        check(::shutdown(f.pair.peer(), SHUT_WR) == 0, "peer half-close failed");
                    });
                }
            });
        });
        f.loop.runAfter(2.0, [] { check(false, "write drain test did not complete"); });
        f.loop.loop();
        check(closed == 1 && f.conn->disconnected(), "draining connection did not close exactly once");
        if (allowDrain) {
            check(received == reply && io.eofs == 1, "read half did not deliver data through peer EOF");
        } else {
            check(completed == 0 && io.shutdowns == 0, "renewed deadline did not abort the remaining output");
            f.conn.reset();
            check(receiveUntilEof(f.pair.peer(), 3) == payload.substr(0, 3),
                  "stalled drain sent more than the allowed partial write");
        }
    }
}

void test_write_drain_timeout_configuration() {
    for (bool disableAfterShutdown : {false, true}) {
        Fixture f;
        bool rejected = false;
        try {
            f.conn->setWriteDrainTimeout(-0.05);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        check(rejected, "negative write drain timeout was accepted");
        if (disableAfterShutdown)
            f.conn->setWriteDrainTimeout(0.05);
        f.conn->connectEstablished();
        io.blockSends = true;
        f.conn->send("pending");
        const auto timersBefore = Timer::numCreated();
        f.conn->shutdown();
        if (disableAfterShutdown)
            f.conn->setWriteDrainTimeout(0.0);
        else
            check(Timer::numCreated() == timersBefore, "default write drain timeout armed a timer");
        f.loop.runAfter(0.08, [&] {
            check(!f.conn->connected() && !f.conn->disconnected() && io.shutdowns == 0,
                  "disabled write drain timeout interrupted the shutdown");
            f.loop.quit();
        });
        f.loop.loop();
    }
}

void test_callbacks_release_last_owner() {
    for (bool fromReadEvent : {false, true}) {
        Fixture f;
        const std::weak_ptr<TcpConnection> weak = f.conn;
        int down = 0;
        f.conn->setConnectionCallback([&](const TcpConnectionPtr& c) {
            if (c->disconnected()) {
                ++down;
                f.conn.reset();
                check(!weak.expired(), "down callback lost connection before cleanup finished");
            }
        });
        if (fromReadEvent) {
            f.conn->setMessageCallback([&](const TcpConnectionPtr& c, Buffer* b, Timestamp) {
                check(b->retrieveAllAsString() == "x", "unexpected tie test payload");
                c->connectDestroyed();
                f.loop.queueInLoop([&] {
                    check(weak.expired() && fdClosed(f.fd), "Channel tie retained connection after dispatch");
                    f.loop.quit();
                });
            });
        }
        f.conn->connectEstablished();
        if (fromReadEvent) {
            sendPeer(f.pair.peer(), "x");
            f.loop.loop(); // tie 应保护 Channel，直到 handleEvent 整体返回。
        } else {
            f.conn->connectDestroyed();
        }
        check(down == 1 && weak.expired() && fdClosed(f.fd), "callback release leaked connection or fd");
    }
}

void test_peer_rst_closes_without_shutdown_write() {
    for (bool withPendingOutput : {false, true}) {
        const int listenFd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
        check(listenFd >= 0, "RST test listen socket failed");
        Socket listener(listenFd);
        listener.bindAddress(InetAddress("127.0.0.1", 0));
        listener.listen();
        const InetAddress addr(Socket::getLocalAddr(listener.fd()));

        int clientFd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
        check(clientFd >= 0, "RST test client socket failed");
        check(::connect(clientFd, reinterpret_cast<const sockaddr*>(&addr.addr()), addr.size()) == 0,
              "RST test loopback connect failed");

        InetAddress peerAddr(0);
        int serverFd = -1;
        for (int attempt = 0; attempt < 20 && serverFd < 0; ++attempt) {
            serverFd = listener.accept(&peerAddr);
            if (serverFd < 0 && errno == EAGAIN) {
                pollfd entry{listener.fd(), POLLIN, 0};
                ::poll(&entry, 1, 50);
            }
        }
        check(serverFd >= 0, "RST test accept failed");

        EventLoop loop;
        io = IoProbe{};
        io.fd = serverFd;
        io.owner = std::this_thread::get_id();
        TcpConnectionPtr conn = makeTcpConnectionInOtherTranslationUnit(&loop, serverFd);

        int down = 0, closed = 0;
        bool timedOut = false;
        conn->setConnectionCallback([&](const TcpConnectionPtr& c) {
            if (c->disconnected())
                ++down;
        });
        conn->setCloseCallback([&](const TcpConnectionPtr&) {
            ++closed;
            loop.quit();
        });
        conn->connectEstablished();
        if (withPendingOutput) {
            io.blockSends = true;
            conn->send("pending-before-rst");
        }

        // 用 SO_LINGER{1, 0} 强发真实 TCP RST，模拟客户端强退。
        const linger rst{1, 0};
        check(::setsockopt(clientFd, SOL_SOCKET, SO_LINGER, &rst, sizeof rst) == 0,
              "RST test setsockopt SO_LINGER failed");
        ::close(clientFd);
        clientFd = -1;

        std::string captured;
        {
            LogCapture logs;
            const auto watchdog = loop.runAfter(2.0, [&] { timedOut = true; loop.quit(); });
            loop.loop();
            loop.cancel(watchdog);
            captured = logs.finish();
        }

        check(!timedOut && conn->disconnected() && down == 1 && closed == 1,
              "peer RST did not close connection immediately");
        check(io.shutdowns == 0 && io.reads == 0,
              "peer RST fell through to handleRead or shutdownWrite");
        check(captured.find("SO_ERROR=" + std::to_string(ECONNRESET)) != std::string::npos,
              "peer RST did not log ECONNRESET");
        check(captured.find("shutdownWrite") == std::string::npos &&
              captured.find("\n\n") == std::string::npos,
              "peer RST logged spurious shutdownWrite or extra blank line");

        conn->setConnectionCallback({});
        conn->connectDestroyed();
        conn.reset();
        io.fd = -1;
    }
}

void test_concurrent_close_keeps_terminal_state() {
    for (int iteration = 0; iteration < 16; ++iteration) {
        Fixture f;
        int down = 0, closed = 0;
        f.conn->setConnectionCallback([&](const TcpConnectionPtr& c) {
            if (c->disconnected())
                ++down;
        });
        f.conn->setCloseCallback([&](const TcpConnectionPtr&) { ++closed; });
        f.conn->connectEstablished();
        std::atomic_bool start{false};
        std::vector<std::thread> closers;
        for (int i = 0; i < 4; ++i) {
            closers.emplace_back([&, conn = f.conn, i] {
                while (!start.load())
                    std::this_thread::yield();
                if (i % 2)
                    conn->shutdown();
                else
                    conn->forceClose();
            });
        }
        start.store(true);
        f.conn->connectDestroyed();
        for (auto& closer : closers)
            closer.join();
        f.runPending();
        check(f.conn->disconnected() && down == 1 && closed == 0 && io.shutdowns == 0,
              "concurrent close resurrected state or executed stale tasks");
    }
}
} // namespace

int main() {
    Logger::setLevel(LogLevel::ERROR);
    const struct {
        const char* name;
        void (*run)();
    } tests[] = {
        {"creation_and_optional_callbacks", test_creation_and_optional_callbacks},
        {"context_in_callbacks", test_context_in_callbacks},
        {"context_lifetime", test_context_lifetime},
        {"context_thread_affinity", test_context_thread_affinity},
        {"read_binary_timestamp_and_eof", test_read_binary_timestamp_and_eof},
        {"read_error_classification", test_read_error_classification},
        {"send_overloads_and_callback_snapshot", test_send_overloads_and_callback_snapshot},
        {"cross_thread_send_ownership", test_cross_thread_send_owns_data_and_connection},
        {"buffered_send_order_and_retry", test_buffered_send_order_and_retry},
        {"terminal_send_errors", test_terminal_send_errors},
        {"high_water_notification", test_high_water_notification},
        {"empty_shutdown_preserves_reading", test_empty_shutdown_preserves_reading},
        {"graceful_shutdown_drains_output", test_graceful_shutdown_drains_output},
        {"peer_eof_drains_output", test_peer_eof_drains_output},
        {"peer_eof_abort_pending_output", test_peer_eof_abort_pending_output},
        {"queued_send_and_stale_shutdown", test_queued_send_and_stale_shutdown},
        {"force_close_discards_pending_output", test_force_close_discards_pending_output},
        {"force_close_with_delay_allows_graceful_shutdown", test_force_close_with_delay_allows_graceful_shutdown},
        {"force_close_with_delay_after_peer_eof", test_force_close_with_delay_after_peer_eof},
        {"force_close_with_delay_boundaries", test_force_close_with_delay_boundaries},
        {"cross_thread_force_close_with_delay", test_cross_thread_force_close_with_delay},
        {"write_drain_timeout_after_peer_eof", test_write_drain_timeout_after_peer_eof},
        {"write_drain_progress_and_half_close", test_write_drain_progress_and_half_close},
        {"write_drain_timeout_configuration", test_write_drain_timeout_configuration},
        {"callbacks_release_last_owner", test_callbacks_release_last_owner},
        {"peer_rst_closes_without_shutdown_write", test_peer_rst_closes_without_shutdown_write},
        {"concurrent_close_keeps_terminal_state", test_concurrent_close_keeps_terminal_state},
    };
    for (const auto& test : tests) {
        currentTest = test.name;
        std::cout << "[RUN] " << currentTest << std::endl;
        test.run();
        std::cout << "[PASS] " << currentTest << '\n';
    }
    std::cout << "test_tcpconnection: all passed\n";
}
