#include "netlib/tcpClient.h"
#include "netlib/tcpServer.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <thread>

using namespace netlib;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

std::unique_ptr<TcpClient> makeClientInOtherTranslationUnit(
    EventLoop* loop, const InetAddress& address, const std::string& name);
void connectClientInOtherTranslationUnit(TcpClient& client);
void disconnectClientInOtherTranslationUnit(TcpClient& client);
void stopClientInOtherTranslationUnit(TcpClient& client);
void setClientDrainTimeoutInOtherTranslationUnit(TcpClient& client, double seconds);

namespace {
const char* currentTest = "setup";

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "test_tcpclient " << currentTest << " failed: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

bool fdClosed(int fd) {
    return fd >= 0 && ::fcntl(fd, F_GETFD) == -1 && errno == EBADF;
}

struct IoProbe {
    int dialFd = -1;
    int dials = 0;
    int connectError = 0;
    bool smallSendBuffer = false;
    bool blockSends = false;
    int blockedSends = 0;
    std::size_t sentBytes = 0;
    Clock::time_point lastWrite;
    bool inspectReads = false;
    std::size_t readBytes = 0;
    bool failNextRegistration = false;
    bool registrationFailed = false;
    bool failedFdClosedBeforeRedial = false;
} io;
} // namespace

extern "C" int __real_connect(int fd, const sockaddr* address, socklen_t length);
extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t length) {
    if (io.registrationFailed && io.dials == 1)
        io.failedFdClosedBeforeRedial = fd == io.dialFd || fdClosed(io.dialFd);
    io.dialFd = fd;
    ++io.dials;
    if (io.smallSendBuffer) {
        const int size = 4096;
        check(::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size) == 0, "SO_SNDBUF failed");
    }
    if (const int error = std::exchange(io.connectError, 0)) {
        errno = error;
        return -1;
    }
    return __real_connect(fd, address, length);
}

extern "C" ssize_t __real_send(int fd, const void* data, size_t length, int flags);
extern "C" ssize_t __wrap_send(int fd, const void* data, size_t length, int flags) {
    if (fd == io.dialFd && io.blockSends) {
        ++io.blockedSends;
        errno = EAGAIN;
        return -1;
    }
    const auto n = __real_send(fd, data, length, flags);
    if (fd == io.dialFd && n > 0) {
        io.sentBytes += static_cast<std::size_t>(n);
        io.lastWrite = Clock::now();
    }
    return n;
}

extern "C" ssize_t __real_readv(int fd, const iovec* buffers, int count);
extern "C" ssize_t __wrap_readv(int fd, const iovec* buffers, int count) {
    const auto n = __real_readv(fd, buffers, count);
    if (fd == io.dialFd && io.inspectReads && n > 0) {
        // 每次成功读取前，默认消息回调都应已消费前一次读到的字节。
        check(count > 0 && buffers[0].iov_len == Buffer::kInitialSize, "client kept unread default input");
        io.readBytes += static_cast<std::size_t>(n);
    }
    return n;
}

extern "C" int __real_epoll_ctl(int epfd, int operation, int fd, epoll_event* event);
extern "C" int __wrap_epoll_ctl(int epfd, int operation, int fd, epoll_event* event) {
    if (fd == io.dialFd && operation == EPOLL_CTL_ADD && (event->events & EPOLLIN)
        && std::exchange(io.failNextRegistration, false)) {
        io.registrationFailed = true;
        errno = EIO;
        return -1;
    }
    return __real_epoll_ctl(epfd, operation, fd, event);
}

namespace {
void runLoop(EventLoop& loop) {
    loop.runAfter(4.0, [] { check(false, "EventLoop watchdog expired"); });
    loop.loop();
}

struct Fixture {
    EventLoop loop{-1};
    TcpServer server{&loop, InetAddress("127.0.0.1", 0), "server"};
    std::unique_ptr<TcpClient> client = makeClientInOtherTranslationUnit(&loop, server.listenAddress(), "client");
};

void test_round_trip_and_half_close() {
    int up = 0;
    int down = 0;
    int writes = 0;
    std::string requestReceived;
    std::string responseReceived;
    const std::string request("request\0data\n", 13);
    const std::string response = std::string("response\0", 9) + std::string(2048, 'a');
    Fixture f;
    check(f.client->name() == "client" && f.client->getLoop() == &f.loop && !f.client->connection(),
          "wrong initial client queries");

    f.server.setMessageCallback([&](const TcpConnectionPtr& conn, Buffer* buffer, Timestamp) {
        requestReceived += buffer->retrieveAllAsString();
        if (requestReceived.size() == request.size())
            conn->send(response);
    });
    f.client->setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected()) {
            ++up;
            check(f.client->connection() == conn && conn->getLoop() == &f.loop,
                  "client did not publish connection before its up callback");
            check(conn->name() == "client:" + f.server.listenAddress().toIpPort() + "#1",
                  "connection name lacks its peer or sequence");
            io.blockSends = true;
            std::thread([&] {
                auto active = f.client->connection();
                check(active == conn, "cross-thread connection snapshot is wrong");
                active->send(request);
            }).join();
            f.loop.queueInLoop([&, conn] {
                check(io.blockedSends > 0 && io.sentBytes == 0, "did not queue output before disconnect");
                std::thread([&] { disconnectClientInOtherTranslationUnit(*f.client); }).join();
                check(!conn->connected() && !conn->disconnected(), "disconnect did not enter half-close");
                io.blockSends = false;
            });
        } else {
            ++down;
            f.loop.queueInLoop([&] {
                check(!f.client->connection(), "closed connection was not removed");
                f.loop.quit();
            });
        }
    });
    f.client->setMessageCallback([&](const TcpConnectionPtr& conn, Buffer* buffer, Timestamp) {
        check(!conn->connected() && !conn->disconnected(), "reply did not arrive during half-close");
        responseReceived += buffer->retrieveAllAsString();
    });
    f.client->setWriteCompleteCallback([&](const TcpConnectionPtr&) { ++writes; });
    f.server.start();
    std::thread([&] { connectClientInOtherTranslationUnit(*f.client); }).join();
    runLoop(f.loop);
    check(up == 1 && down == 1 && writes == 1 && io.dials == 1, "incorrect connection or drain notifications");
    check(requestReceived == request && responseReceived == response, "half-close lost binary request or reply");
}

void test_default_message_callback(bool clearCallback) {
    TcpConnectionPtr serverConn;
    Fixture f;
    io.inspectReads = true;
    f.server.setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected()) {
            serverConn = conn;
            conn->send("first");
        }
    });
    if (clearCallback) {
        f.client->setMessageCallback([](const TcpConnectionPtr&, Buffer*, Timestamp) {
            check(false, "cleared message callback still ran");
        });
        f.client->setMessageCallback({});
    }
    f.client->setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->disconnected())
            f.loop.quit();
    });
    bool sentSecond = false;
    f.loop.runEvery(0.01, [&] {
        if (!sentSecond && io.readBytes == 5) {
            sentSecond = true;
            serverConn->send("second");
            serverConn->shutdown();
        }
    });
    f.server.start();
    f.client->connect();
    runLoop(f.loop);
    check(sentSecond && io.readBytes == 11 && !f.client->connection(), "default receive path lost data or EOF");
    serverConn.reset();
}

void test_automatic_retry(bool stopOnly) {
    unsigned up = 0;
    unsigned down = 0;
    unsigned replies = 0;
    TcpConnectionPtr serverConn;
    Fixture f;
    f.server.setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected())
            serverConn = conn;
        else if (serverConn == conn)
            serverConn.reset();
    });
    f.server.setMessageCallback([](const TcpConnectionPtr& conn, Buffer* buffer, Timestamp) { conn->send(buffer); });
    check(!f.client->retry(), "retry is enabled by default");
    std::thread([&] {
        f.client->enableRetry();
        check(f.client->retry(), "cross-thread enableRetry failed");
        f.client->connect();
    }).join();

    f.client->setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected()) {
            ++up;
            check(up <= 2 && conn->name().back() == static_cast<char>('0' + up) && f.client->connection() == conn,
                  "unexpected automatic connection or id");
            conn->send("ping");
        } else if (++down == 2) {
            f.loop.runAfter(0.05, [&] {
                check(!f.client->connection() && io.dials == 3, "stop/disconnect allowed retry after close");
                f.loop.quit();
            });
        }
    });
    f.client->setMessageCallback([&](const TcpConnectionPtr& conn, Buffer* buffer, Timestamp) {
        if (buffer->readableBytes() < 4)
            return;
        check(buffer->retrieveAllAsString() == "ping", "retry connection did not echo data");
        if (++replies == 1) {
            serverConn->forceClose();
        } else if (stopOnly) {
            std::thread([&] { stopClientInOtherTranslationUnit(*f.client); }).join();
            check(f.client->connection() == conn && conn->connected(), "stop closed the active connection");
            serverConn->forceClose();
        } else {
            f.client->disconnect();
            check(!conn->connected() && !conn->disconnected(), "disconnect did not half-close");
        }
    });
    bool listening = false;
    f.loop.runEvery(0.01, [&] {
        if (!listening && io.dials == 1 && fdClosed(io.dialFd)) {
            listening = true;
            f.server.start();
        }
    });
    runLoop(f.loop);
    check(listening && up == 2 && down == 2 && replies == 2, "late listener or passive reconnect flow failed");
    serverConn.reset();
}

void test_manual_reconnect() {
    unsigned up = 0;
    unsigned down = 0;
    unsigned replies = 0;
    TcpConnectionPtr serverConn;
    Fixture f;
    f.server.setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected())
            serverConn = conn;
        else if (serverConn == conn)
            serverConn.reset();
    });
    f.server.setMessageCallback([](const TcpConnectionPtr& conn, Buffer* buffer, Timestamp) { conn->send(buffer); });
    f.client->setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected()) {
            ++up;
            check(up <= 3 && conn->name().back() == static_cast<char>('0' + up), "unexpected manual connection or id");
            f.client->connect(); // 存量连接仍为 Connected，重复请求不能另起拨号。
            conn->send("ping");
        } else if (++down == 1) {
            f.loop.runAfter(0.05, [&] {
                check(!f.client->connection() && io.dials == 1, "retry-disabled client redialed automatically");
                f.client->connect();
            });
        } else if (down == 3) {
            f.loop.queueInLoop([&] {
                check(!f.client->connection(), "final disconnect left an active connection");
                f.loop.quit();
            });
        }
    });
    f.client->setMessageCallback([&](const TcpConnectionPtr& conn, Buffer* buffer, Timestamp) {
        if (buffer->readableBytes() < 4)
            return;
        check(buffer->retrieveAllAsString() == "ping", "manual reconnect did not recover echo");
        ++replies;
        if (replies == 1) {
            serverConn->forceClose();
        } else {
            f.client->disconnect();
            if (replies == 2) {
                check(!conn->connected() && !conn->disconnected(), "missing the half-close reconnect window");
                f.client->connect();
                check(io.dials == 2 && f.client->connection() == conn,
                      "connect did not wait for old half-closed connection");
            }
        }
    });
    f.server.start();
    f.client->connect();
    runLoop(f.loop);
    check(up == 3 && down == 3 && replies == 3 && io.dials == 3, "manual reconnect flow failed");
    serverConn.reset();
}

void test_write_drain_timeout(bool configureBeforeConnect) {
    EventLoop loop(-1);
    Socket listener(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP));
    const int size = 4096;
    check(::setsockopt(listener.fd(), SOL_SOCKET, SO_RCVBUF, &size, sizeof size) == 0, "SO_RCVBUF failed");
    listener.bindAddress(InetAddress("127.0.0.1", 0));
    listener.listen();
    std::unique_ptr<Socket> peer;
    const std::string payload(2 * 1024 * 1024, 'x');
    Clock::time_point shutdownTime;
    TcpClient client(&loop, InetAddress(Socket::getLocalAddr(listener.fd())), "drain");
    try {
        client.setWriteDrainTimeout(-0.1);
        check(false, "negative drain timeout was accepted");
    } catch (const std::invalid_argument&) {
    }
    if (configureBeforeConnect)
        setClientDrainTimeoutInOtherTranslationUnit(client, 0.05);
    io.smallSendBuffer = true;
    client.setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected()) {
            pollfd ready{listener.fd(), POLLIN, 0};
            int result;
            do {
                result = ::poll(&ready, 1, 1000);
            } while (result < 0 && errno == EINTR);
            check(result == 1 && (ready.revents & POLLIN), "peer listener did not become ready");
            InetAddress peerAddr(0);
            const int fd = listener.accept(&peerAddr);
            check(fd >= 0, "listen socket did not accept the established client");
            peer = Socket::adopt(fd); // 不读 peer，使真实 TCP 接收窗口耗尽。
            conn->send(payload);
            check(io.sentBytes > 0 && io.sentBytes < payload.size(), "client output did not queue");
            shutdownTime = Clock::now();
            client.disconnect();
            if (!configureBeforeConnect)
                client.setWriteDrainTimeout(0.05);
            check(!conn->connected() && !conn->disconnected(), "client closed before drain timeout");
        } else {
            check(Clock::now() - std::max(shutdownTime, io.lastWrite) >= 40ms && io.sentBytes < payload.size(),
                  "client did not time out while writes were stalled");
            loop.queueInLoop([&loop] { loop.quit(); });
        }
    });
    client.connect();
    runLoop(loop);
    check(!client.connection() && fdClosed(io.dialFd), "drain timeout leaked the active connection or fd");
}

void test_establishment_failure() {
    int up = 0;
    int down = 0;
    Fixture f;
    f.server.start();
    f.client->enableRetry();
    f.client->setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected()) {
            ++up;
            check(io.registrationFailed && io.failedFdClosedBeforeRedial && io.dials == 2
                  && conn->name().back() == '2' && f.client->connection() == conn,
                  "failed registration did not roll back and redial cleanly");
            f.client->disconnect();
        } else {
            ++down;
            f.loop.quit();
        }
    });
    io.failNextRegistration = true;
    f.client->connect();
    runLoop(f.loop);
    check(up == 1 && down == 1 && !f.client->connection(), "failure generated extra notifications or leaked connection");
}

void test_destroy_dial(bool backoff) {
    auto loop = std::make_unique<EventLoop>(-1);
    auto server = std::make_unique<TcpServer>(loop.get(), InetAddress("127.0.0.1", 0), "server");
    auto client = makeClientInOtherTranslationUnit(loop.get(), server->listenAddress(), "client");
    if (backoff)
        io.connectError = ECONNREFUSED;
    else
        server->start();
    loop->queueInLoop([&] {
        client->connect();
        loop->quit(); // 尚未来得及分发拨号 Channel 的就绪事件。
    });
    runLoop(*loop);
    check(io.dials == 1 && !client->connection() && fdClosed(io.dialFd) == backoff, "wrong pre-destruction state");
    std::thread([&] { client->stop(); }).join(); // 待办仍持有 Connector，析构也必须同步清理。
    client.reset();
    check(fdClosed(io.dialFd), "TcpClient destructor left a dialing socket open");
    server.reset();
    loop.reset();
}

void test_destroy_queued_connect() {
    EventLoop loop(-1);
    auto client = makeClientInOtherTranslationUnit(&loop, InetAddress("127.0.0.1", 0), "client");
    std::thread([&] { client->connect(); }).join();
    client.reset();
    loop.queueInLoop([&] {
        check(io.dials == 0, "queued request dialed after TcpClient destruction");
        loop.quit();
    });
    runLoop(loop);
}

void test_destroy_connected(bool retainConnection) {
    auto loop = std::make_unique<EventLoop>(-1);
    auto server = std::make_unique<TcpServer>(loop.get(), InetAddress("127.0.0.1", 0), "server");
    auto client = makeClientInOtherTranslationUnit(loop.get(), server->listenAddress(), "client");
    TcpConnectionPtr external;
    int down = 0;
    client->setConnectionCallback([&](const TcpConnectionPtr& conn) {
        if (conn->connected()) {
            if (retainConnection)
                external = conn;
            loop->quit();
        } else {
            ++down;
        }
    });
    server->start();
    client->connect();
    runLoop(*loop);
    check(client->connection() && !fdClosed(io.dialFd), "test did not establish a live connection");
    client.reset();
    check(down == 1 && fdClosed(io.dialFd) != retainConnection, "destructor did not detach or changed fd ownership");
    server.reset();
    loop.reset();
    if (external) {
        check(external->disconnected(), "retained connection still appeared active after loop destruction");
        external.reset();
        check(fdClosed(io.dialFd), "external connection's last reference leaked its socket");
    }
}

template <typename Callback>
void expectAbort(Callback operation) {
    const pid_t child = ::fork();
    check(child >= 0, "fork failed");
    if (child == 0) {
        const rlimit limit{0, 0};
        if (::setrlimit(RLIMIT_CORE, &limit) != 0 || !std::freopen("/dev/null", "w", stderr))
            ::_exit(2);
        operation();
        ::_exit(0);
    }
    int status = 0;
    pid_t waited;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    check(waited == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
          "wrong-thread operation did not abort");
}

void test_thread_affinity() {
    try {
        TcpClient client(nullptr, InetAddress(0), "invalid");
        check(false, "null EventLoop was accepted");
    } catch (const std::invalid_argument&) {
    }
    expectAbort([] {
        EventLoop loop;
        std::thread([&] { TcpClient client(&loop, InetAddress(0), "wrong-thread"); }).join();
    });
    expectAbort([] {
        EventLoop loop;
        auto client = makeClientInOtherTranslationUnit(&loop, InetAddress(0), "wrong-thread");
        std::thread([&] { client.reset(); }).join();
    });
}

template <typename Callback>
void runTest(const char* name, Callback test) {
    currentTest = name;
    io = {};
    test();
}
} // namespace

int main() {
    Logger::setLevel(LogLevel::WARN);
    runTest("round trip and half close", test_round_trip_and_half_close);
    runTest("default message callback", [] { test_default_message_callback(false); });
    runTest("empty message callback", [] { test_default_message_callback(true); });
    runTest("automatic retry and stop", [] { test_automatic_retry(true); });
    runTest("automatic retry and disconnect", [] { test_automatic_retry(false); });
    runTest("manual reconnect", test_manual_reconnect);
    runTest("drain timeout before connect", [] { test_write_drain_timeout(true); });
    runTest("drain timeout on active connection", [] { test_write_drain_timeout(false); });
    runTest("establishment failure", test_establishment_failure);
    runTest("destruction during dial", [] { test_destroy_dial(false); });
    runTest("destruction during backoff", [] { test_destroy_dial(true); });
    runTest("destruction with queued connect", test_destroy_queued_connect);
    runTest("destruction while connected", [] { test_destroy_connected(false); });
    runTest("destruction with external connection", [] { test_destroy_connected(true); });
    runTest("thread affinity", test_thread_affinity);
    std::cout << "test_tcpclient: all passed\n";
}
