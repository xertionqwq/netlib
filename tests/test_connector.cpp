#include "netlib/connector.h"

#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sys/eventfd.h>
#include <thread>
#include <vector>

using namespace netlib;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

ConnectorPtr makeConnectorInOtherTranslationUnit(EventLoop* loop, const InetAddress& address,
                                                  Connector::NewConnectionCallback callback);
void startConnectorInOtherTranslationUnit(Connector& connector);
void stopConnectorInOtherTranslationUnit(Connector& connector);
void restartConnectorInOtherTranslationUnit(Connector& connector);

static void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "test_connector failed: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

static bool fdClosed(int fd) {
    return fd >= 0 && ::fcntl(fd, F_GETFD) == -1 && errno == EBADF;
}

enum class PeerResult { kNative, kSelfConnect, kNotConnected };
enum class DialEvent { kNative, kErrorAndWrite, kHangupOnly, kSuppress };

struct Attempt {
    Clock::time_point time;
    int fd;
    bool previousFdClosed;
};

static struct {
    int socketError = 0;
    int connectError = 0;
    PeerResult peerResult = PeerResult::kNative;
    DialEvent dialEvent = DialEvent::kNative;
    bool dialEventInjected = false;
    int firstReadyFd = -1;
    bool sharedReadyBatch = false;
    std::vector<Attempt> attempts;
} io;

extern "C" int __real_socket(int domain, int type, int protocol);
extern "C" int __real_connect(int fd, const sockaddr* address, socklen_t length);
extern "C" int __real_getpeername(int fd, sockaddr* address, socklen_t* length);
extern "C" int __real_epoll_wait(int epfd, epoll_event* events, int count, int timeout);

extern "C" int __wrap_socket(int domain, int type, int protocol) {
    check(domain == AF_INET && type == (SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC)
          && protocol == IPPROTO_TCP, "incorrect dial socket flags");
    const bool previousFdClosed = io.attempts.empty() || fdClosed(io.attempts.back().fd);
    const int error = std::exchange(io.socketError, 0);
    const int fd = error == 0 ? __real_socket(domain, type, protocol) : -1;
    const int savedErrno = error == 0 ? errno : error;
    io.attempts.push_back({Clock::now(), fd, previousFdClosed});
    errno = savedErrno;
    return fd;
}

extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t length) {
    if (const int error = std::exchange(io.connectError, 0)) {
        errno = error;
        return -1;
    }
    return __real_connect(fd, address, length);
}

extern "C" int __wrap_getpeername(int fd, sockaddr* address, socklen_t* length) {
    switch (std::exchange(io.peerResult, PeerResult::kNative)) {
    case PeerResult::kSelfConnect:
        return ::getsockname(fd, address, length);
    case PeerResult::kNotConnected:
        errno = ENOTCONN;
        return -1;
    default:
        return __real_getpeername(fd, address, length);
    }
}

extern "C" int __wrap_epoll_wait(int epfd, epoll_event* events, int count, int timeout) {
    int ready = __real_epoll_wait(epfd, events, count, timeout);
    const int dialFd = io.attempts.empty() ? -1 : io.attempts.back().fd;
    int dialIndex = -1;
    int firstIndex = -1;
    for (int i = 0; i < ready; ++i) {
        const int fd = static_cast<Channel*>(events[i].data.ptr)->fd();
        if (fd == dialFd)
            dialIndex = i;
        if (fd == io.firstReadyFd)
            firstIndex = i;
    }
    if (dialIndex >= 0 && io.dialEvent != DialEvent::kNative) {
        io.dialEventInjected = true;
        switch (std::exchange(io.dialEvent, DialEvent::kNative)) {
        case DialEvent::kErrorAndWrite:
            check(events[dialIndex].events & EPOLLERR, "refused dial did not report EPOLLERR");
            events[dialIndex].events = EPOLLERR | EPOLLOUT;
            break;
        case DialEvent::kHangupOnly:
            check(events[dialIndex].events & EPOLLHUP, "refused dial did not report EPOLLHUP");
            events[dialIndex].events = EPOLLHUP;
            break;
        case DialEvent::kSuppress:
            events[dialIndex] = events[--ready];
            break;
        default:
            break;
        }
    } else if (dialIndex >= 0 && firstIndex >= 0) {
        io.sharedReadyBatch = true;
        std::swap(events[0], events[firstIndex]);
    }
    return ready;
}

struct Fixture {
    EventLoop loop{-1};
    Socket listener{__real_socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP)};
    InetAddress address{0};

    Fixture() {
        io = {};
        listener.bindAddress(InetAddress("127.0.0.1", 0));
        address.setSockAddrInet(Socket::getLocalAddr(listener.fd()));
    }

    void run() {
        loop.runAfter(4.0, [] { check(false, "EventLoop watchdog expired"); });
        loop.loop();
    }
};

static void waitFor(int fd, short events) {
    pollfd entry{fd, events, 0};
    int ready;
    do {
        ready = ::poll(&entry, 1, 2000);
    } while (ready < 0 && errno == EINTR);
    check(ready == 1 && (entry.revents & events), "socket did not become ready");
}

static int acceptPeer(Socket& listener) {
    waitFor(listener.fd(), POLLIN);
    InetAddress peer(0);
    const int fd = listener.accept(&peer);
    check(fd >= 0 && peer.ip() == "127.0.0.1", "loopback accept failed");
    return fd;
}

static void test_handoff() {
    Fixture f;
    f.listener.listen();
    ConnectorPtr connector;
    std::unique_ptr<Socket> connection;
    std::unique_ptr<Socket> peer;
    std::unique_ptr<Channel> channel;

    auto onConnection = [&](int fd) {
        connection = Socket::adopt(fd);
        check(f.loop.isInLoopTread(), "handoff ran outside the dial loop");
        peer = Socket::adopt(acceptPeer(f.listener));
        const int statusFlags = ::fcntl(fd, F_GETFL);
        const int descriptorFlags = ::fcntl(fd, F_GETFD);
        check(statusFlags >= 0 && (statusFlags & O_NONBLOCK)
              && descriptorFlags >= 0 && (descriptorFlags & FD_CLOEXEC),
              "handed-off fd lost socket flags");
        channel = std::make_unique<Channel>(&f.loop, fd);
        channel->setReadCallback([&](Timestamp) {
            char byte = 0;
            check(::recv(connection->fd(), &byte, 1, 0) == 1 && byte == 'a', "read through new Channel failed");
            check(::send(connection->fd(), "b", 1, MSG_NOSIGNAL) == 1, "reply failed");
            waitFor(peer->fd(), POLLIN);
            check(::recv(peer->fd(), &byte, 1, 0) == 1 && byte == 'b', "peer did not receive reply");
            channel->disableAll();
            channel->remove();
            f.loop.quit();
        });
        channel->enableReading();
        check(::send(peer->fd(), "a", 1, MSG_NOSIGNAL) == 1, "peer send failed");
    };

    std::thread([&] {
        connector = makeConnectorInOtherTranslationUnit(&f.loop, f.address, onConnection);
        startConnectorInOtherTranslationUnit(*connector);
    }).join();
    check(io.attempts.empty(), "cross-thread start dialed outside the loop");
    check(connector->serverAddress().toIpPort() == f.address.toIpPort(), "wrong serverAddress");
    f.run();
    const int fd = connection->fd();
    connector.reset();
    check(::fcntl(fd, F_GETFD) >= 0, "Connector closed the fd after handoff");
    connection.reset();
    check(fdClosed(fd), "recipient did not own the handed-off fd");
}

static void test_missing_callback() {
    Fixture f;
    f.listener.listen();
    auto connector = std::make_shared<Connector>(&f.loop, f.address);
    connector->start();
    Socket peer(acceptPeer(f.listener));
    Channel channel(&f.loop, peer.fd());
    channel.setReadCallback([&](Timestamp) {
        char byte;
        check(::recv(peer.fd(), &byte, 1, 0) == 0, "missing callback did not produce EOF");
        check(fdClosed(io.attempts.front().fd), "missing callback leaked the fd");
        f.loop.quit();
    });
    channel.enableReading();
    f.run();
    channel.disableAll();
    channel.remove();
}

static void verifyRetry(const Fixture& f) {
    check(f.loop.isInLoopTread(), "retry handoff ran outside the loop");
    check(io.attempts.size() == 2, "expected exactly one retry");
    check(io.attempts[1].time - io.attempts[0].time >= 480ms, "retry skipped its initial backoff");
    check(io.attempts[0].fd < 0 || io.attempts[1].previousFdClosed, "retry leaked the previous fd");
}

static void test_refused(DialEvent event) {
    Fixture f;
    int handoffs = 0;
    auto connector = makeConnectorInOtherTranslationUnit(&f.loop, f.address, [&](int fd) {
        Socket connection(fd);
        verifyRetry(f);
        ++handoffs;
        f.loop.quit();
    });
    if (event == DialEvent::kNative)
        io.connectError = ECONNREFUSED;
    else
        io.dialEvent = event;

    connector->start();
    f.loop.runAfter(0.02, [&] { f.listener.listen(); });
    f.run();
    check(handoffs == 1, "retry did not connect when the listener became available");
    check(event == DialEvent::kNative || io.dialEventInjected, "missed the requested async failure path");
}

static void test_recoverable_failure(PeerResult peerResult, int socketError = 0) {
    Fixture f;
    f.listener.listen();
    io.peerResult = peerResult;
    io.socketError = socketError;
    auto connector = makeConnectorInOtherTranslationUnit(&f.loop, f.address, [&](int fd) {
        Socket connection(fd);
        verifyRetry(f);
        check(Socket::getPeerAddr(fd).sin_port == f.address.addr().sin_port, "retry connected to the wrong peer");
        f.loop.quit();
    });
    connector->start();
    f.run();
    check(io.peerResult == PeerResult::kNative && io.socketError == 0, "fault injection was not exercised");
}

static void test_hard_failure() {
    Fixture f;
    auto connector = makeConnectorInOtherTranslationUnit(&f.loop, f.address, [](int) {
        check(false, "hard failure delivered a connection");
    });
    io.connectError = EACCES;
    connector->start();
    check(io.attempts.size() == 1 && fdClosed(io.attempts[0].fd), "hard failure leaked the fd");
    f.loop.runAfter(0.58, [&] {
        check(io.attempts.size() == 1, "hard failure scheduled a retry");
        f.loop.quit();
    });
    f.run();
}

static void test_stop_in_flight(bool fromOtherThread) {
    Fixture f;
    f.listener.listen();
    auto connector = makeConnectorInOtherTranslationUnit(&f.loop, f.address, [](int) {
        check(false, "stopped dial delivered a connection");
    });
    connector->start();
    const int fd = io.attempts[0].fd;
    waitFor(fd, POLLOUT);

    Socket gate(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    Channel gateChannel(&f.loop, gate.fd());
    auto checkStopped = [fd] { check(fdClosed(fd), "stop did not promptly close the in-flight fd"); };
    if (fromOtherThread) {
        io.dialEvent = DialEvent::kSuppress;
        std::thread([&] { stopConnectorInOtherTranslationUnit(*connector); }).join();
        f.loop.queueInLoop(checkStopped);
    } else {
        io.firstReadyFd = gate.fd();
        gateChannel.setReadCallback([&](Timestamp) {
            check(io.sharedReadyBatch, "stop event and pending dial were not in the same poll batch");
            uint64_t value;
            check(::read(gate.fd(), &value, sizeof value) == sizeof value, "read eventfd failed");
            stopConnectorInOtherTranslationUnit(*connector);
            check(!fdClosed(fd), "stop removed an active Channel synchronously");
            f.loop.queueInLoop(checkStopped);
        });
        gateChannel.enableReading();
        const uint64_t one = 1;
        check(::write(gate.fd(), &one, sizeof one) == sizeof one, "write eventfd failed");
    }

    f.loop.runAfter(0.58, [&] {
        check(io.attempts.size() == 1 && fdClosed(fd), "stop leaked or retried the in-flight fd");
        check(!fromOtherThread || io.dialEventInjected, "missed queued stop of kConnecting");
        f.loop.quit();
    });
    f.run();
    gateChannel.disableAll();
    gateChannel.remove();
}

static void test_stop_during_backoff() {
    Fixture f;
    auto connector = std::make_shared<Connector>(&f.loop, f.address);
    io.connectError = ECONNREFUSED;
    connector->start();
    check(io.attempts.size() == 1 && fdClosed(io.attempts[0].fd), "retry did not close the rejected fd");
    std::thread([&] { connector->stop(); }).join();
    f.loop.runAfter(0.58, [&] {
        check(io.attempts.size() == 1, "stop did not cancel the retry");
        f.loop.quit();
    });
    f.run();
}

static void test_restart_in_flight() {
    Fixture f;
    f.listener.listen();
    auto connector = std::make_shared<Connector>(&f.loop, f.address);
    connector->start();
    connector->stop();
    io.dialEvent = DialEvent::kSuppress;
    restartConnectorInOtherTranslationUnit(*connector);
    auto finalCallback = [&](int fd) {
        Socket connection(fd);
        check(io.attempts.size() == 3 && io.attempts[1].previousFdClosed && io.dialEventInjected,
              "restart did not close the old dial or preserve the reentrant dial");
        f.loop.quit();
    };
    connector->setNewConnectionCallback([&](int fd) {
        Socket connection(fd);
        check(io.attempts.size() == 2, "a queued stop interrupted restart");
        connector->setNewConnectionCallback(finalCallback);
        connector->restart();
    });
    f.run();
}

static void test_restart_in_expired_batch() {
    Fixture f;
    f.listener.listen();
    auto connector = makeConnectorInOtherTranslationUnit(&f.loop, f.address, [&](int fd) {
        Socket connection(fd);
        check(io.attempts.size() == 3 && io.attempts[2].previousFdClosed,
              "restart failed to schedule exactly one fresh retry");
        check(io.attempts[2].time - io.attempts[1].time >= 480ms, "a stale timer redialed too soon");
        f.loop.quit();
    });
    f.loop.runAfter(0.01, [&] {
        io.connectError = ECONNREFUSED;
        connector->restart();
        check(io.attempts.size() == 2, "restart did not redial immediately");
        f.loop.queueInLoop([] { check(io.attempts.size() == 2, "canceled timer redialed in the same batch"); });
        f.loop.runAfter(0.8, [] { check(io.attempts.size() == 3, "restart did not reset backoff to 500ms"); });
    });
    io.connectError = ECONNREFUSED;
    connector->start();
    // 第一次进入 loop 时两个定时器都到期，restart 会在旧退避回调前执行。
    std::this_thread::sleep_until(io.attempts[0].time + 550ms);
    f.run();
}

static void test_destroy_during_backoff(bool sameExpiredBatch) {
    Fixture f;
    auto connector = std::make_shared<Connector>(&f.loop, f.address);
    const std::weak_ptr<Connector> observer = connector;
    auto destroyConnector = [&] {
        std::thread([&] { connector.reset(); }).join();
        check(observer.expired(), "retry timer prolonged Connector lifetime");
    };
    if (sameExpiredBatch)
        f.loop.runAfter(0.01, destroyConnector);
    io.connectError = ECONNREFUSED;
    connector->start();
    if (sameExpiredBatch)
        std::this_thread::sleep_until(io.attempts[0].time + 550ms);
    else
        destroyConnector();
    f.loop.runAfter(sameExpiredBatch ? 0.0 : 0.58, [&] {
        check(io.attempts.size() == 1 && fdClosed(io.attempts[0].fd), "retry dialed after destruction");
        f.loop.quit();
    });
    f.run();
}

static void test_destroy_in_flight() {
    Fixture f;
    f.listener.listen();
    auto connector = std::make_shared<Connector>(&f.loop, f.address);
    connector->start();
    const int fd = io.attempts[0].fd;
    check(fd >= 0 && !fdClosed(fd), "no in-flight dial to destroy");
    connector.reset();
    check(fdClosed(fd), "destroying in-flight Connector did not close its fd");
}

int main() {
    Logger::setLevel(LogLevel::WARN);
    try {
        Connector invalid(nullptr, InetAddress(0));
        check(false, "null EventLoop was accepted");
    } catch (const std::invalid_argument&) {
    }
    test_handoff();
    test_missing_callback();
    test_refused(DialEvent::kNative);
    test_refused(DialEvent::kErrorAndWrite);
    test_refused(DialEvent::kHangupOnly);
    test_recoverable_failure(PeerResult::kSelfConnect);
    test_recoverable_failure(PeerResult::kNotConnected);
    test_recoverable_failure(PeerResult::kNative, EMFILE);
    test_recoverable_failure(PeerResult::kNative, ENFILE);
    test_hard_failure();
    test_stop_in_flight(false);
    test_stop_in_flight(true);
    test_stop_during_backoff();
    test_restart_in_flight();
    test_restart_in_expired_batch();
    test_destroy_during_backoff(false);
    test_destroy_during_backoff(true);
    test_destroy_in_flight();
    std::cout << "test_connector: all passed\n";
}
