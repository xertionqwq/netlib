#include "../examples/pingpong_client.h"
#include "../examples/pingpong_client.h"
#include "../examples/echo_server.h"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <dirent.h>
#include <iostream>
#include <poll.h>
#include <sstream>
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
        std::cerr << "test_pingpong_support [" << currentTest << "]: " << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

int countEntries(const char* path) {
    DIR* directory = ::opendir(path);
    check(directory != nullptr, "could not inspect /proc");
    int count = 0;
    while (const auto* entry = ::readdir(directory)) {
        if (entry->d_name[0] != '.')
            ++count;
    }
    ::closedir(directory);
    return count;
}

void waitCleanResources(int expectedFds, int expectedTasks) {
    check(countEntries("/proc/self/fd") == expectedFds, "fd leak detected");
    const auto deadline = Clock::now() + 1s;
    while (countEntries("/proc/self/task") != expectedTasks && Clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    check(countEntries("/proc/self/task") == expectedTasks, "worker thread leak detected");
}

void testOptions() {
    currentTest = "options";
    const char* defaults[]{"pingpong_client"};
    const auto def = parsePingPongOptions(1, defaults);
    check(def.host == "127.0.0.1" && def.port == 12300 && def.threads == 1 &&
          def.connections == 4 && def.blockSize == 1024 && def.duration == 3.0 &&
          def.stopTimeout == 0.5 && !def.retry && !def.help,
          "unexpected default options");

    const char* custom[]{
        "pingpong_client", "--host", "127.0.0.1", "--port", "23456",
        "--threads", "0", "--connections", "8", "--block-size", "4096",
        "--duration", "0.25", "--stop-timeout", "0", "--retry", "--help"
    };
    const auto cfg = parsePingPongOptions(17, custom);
    check(cfg.host == "127.0.0.1" && cfg.port == 23456 && cfg.threads == 0 &&
          cfg.connections == 8 && cfg.blockSize == 4096 && cfg.duration == 0.25 &&
          cfg.stopTimeout == 0.0 && cfg.retry && cfg.help,
          "valid custom options were not parsed properly");

    for (const auto& bad : std::vector<std::vector<const char*>>{
             {"pingpong_client", "--unknown"},
             {"pingpong_client", "--host"},
             {"pingpong_client", "--host", ""},
             {"pingpong_client", "--host", "999.1.1.1"},
             {"pingpong_client", "--host", "localhost"},
             {"pingpong_client", "--port", "0"},
             {"pingpong_client", "--port", "65536"},
             {"pingpong_client", "--threads", "-1"},
             {"pingpong_client", "--connections", "0"},
             {"pingpong_client", "--connections", "65536"},
             {"pingpong_client", "--block-size", "0"},
             {"pingpong_client", "--block-size", "16777217"},
             {"pingpong_client", "--duration", "0"},
             {"pingpong_client", "--duration", "-0.5"},
             {"pingpong_client", "--duration", "nan"},
             {"pingpong_client", "--stop-timeout", "-0.1"},
             {"pingpong_client", "--stop-timeout", "inf"}}) {
        bool rejected = false;
        try {
            (void)parsePingPongOptions(static_cast<int>(bad.size()), bad.data());
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        check(rejected, "invalid option was accepted");
    }
}

void testRoundTripAndDrain(int clientWorkers) {
    currentTest = clientWorkers == 0 ? "round trip workers=0" : "round trip workers=2";
    const int fds = countEntries("/proc/self/fd");
    const int tasks = countEntries("/proc/self/task");

    {
        EventLoop loop(-1);
        SignalStop signals(&loop);
        EchoServer server(&loop, InetAddress("127.0.0.1", 0), "EchoSrv", 1);
        server.start();

        PingPongOptions options;
        options.port = server.listenAddress().port();
        options.threads = clientWorkers;
        options.connections = 4;
        options.blockSize = 16384;
        options.duration = 0.08;
        options.stopTimeout = 1.0;

        PingPongClient client(&loop, server.listenAddress(), options, "PPClient");
        client.stopOnSignal(signals, options.stopTimeout);
        client.start([&] {
            server.stop(0.5, [&loop] { loop.quit(); });
        });
        loop.runAfter(4.0, [] { check(false, "watchdog expired in testRoundTripAndDrain"); });
        loop.loop();

        const auto s = client.stats();
        check(s.configuredConnections == 4 && s.connectedSessions == 4,
              "not all pingpong sessions connected");
        check(s.roundTrips >= 4, "too few round trips completed");
        check(s.bytesRead == s.roundTrips * options.blockSize,
              "half-close drain lost or truncated an in-flight block");
        check(s.qps() > 0.0 && s.mibPerSecond() > 0.0, "throughput metrics were zero");

        std::ostringstream summary;
        client.printSummary(summary);
        check(summary.str().find("SUMMARY connections=4 connected=4 round_trips=") == 0,
              "unexpected summary format");
    }

    waitCleanResources(fds, tasks);
}

void testServerStopsEarlyWithoutRetry() {
    currentTest = "early server stop";
    const int fds = countEntries("/proc/self/fd");
    const int tasks = countEntries("/proc/self/task");

    const auto start = Clock::now();
    {
        EventLoop loop(-1);
        EchoServer server(&loop, InetAddress("127.0.0.1", 0), "EarlyStopSrv", 0);
        server.start();

        PingPongOptions options;
        options.port = server.listenAddress().port();
        options.threads = 1;
        options.connections = 2;
        options.blockSize = 1024;
        options.duration = 5.0; // 若未检测对端全关，将傻等 5 秒
        options.retry = false;

        PingPongClient client(&loop, server.listenAddress(), options, "EarlyClient");
        client.start([&loop] { loop.quit(); });
        loop.runAfter(0.05, [&] { server.stop(0.0); });
        loop.runAfter(3.0, [] { check(false, "client hung after server stopped early"); });
        loop.loop();

        const auto s = client.stats();
        check(s.connectedSessions == 2 && s.roundTrips > 0, "sessions did not exchange before server stop");
    }
    check(Clock::now() - start < 2s, "client waited for full duration instead of exiting on EOF");
    waitCleanResources(fds, tasks);
}

void testRetryAcrossDropAndForcedStop() {
    currentTest = "retry and forced timeout";
    const int fds = countEntries("/proc/self/fd");
    const int tasks = countEntries("/proc/self/task");

    // 1. 开启 --retry 时：服务端强踢一轮存量连接后，客户端应自动重连继续收发直到持续时间结束
    {
        EventLoop loop(-1);
        TcpServer server(&loop, InetAddress("127.0.0.1", 0), "DropOnceSrv");
        std::atomic_int totalAccepted{0};
        bool droppedFirstWave = false;
        std::vector<TcpConnectionPtr> firstWave;
        server.setConnectionCallback([&](const TcpConnectionPtr& conn) {
            if (conn->connected()) {
                ++totalAccepted;
                if (!droppedFirstWave && firstWave.size() < 2) {
                    firstWave.push_back(conn);
                    if (firstWave.size() == 2) {
                        droppedFirstWave = true;
                        for (auto& c : firstWave)
                            c->forceClose();
                        firstWave.clear();
                    }
                }
            }
        });
        server.setMessageCallback([](const TcpConnectionPtr& conn, Buffer* buf, Timestamp) {
            conn->send(buf);
        });
        server.start();

        PingPongOptions options;
        options.port = server.listenAddress().port();
        options.threads = 1;
        options.connections = 2;
        options.blockSize = 512;
        options.duration = 0.12;
        options.stopTimeout = 0.5;
        options.retry = true;

        PingPongClient client(&loop, server.listenAddress(), options, "RetryClient");
        client.start([&] {
            server.stop(0.2, [&loop] { loop.quit(); });
        });
        loop.runAfter(4.0, [] { check(false, "watchdog expired in retry test"); });
        loop.loop();

        check(totalAccepted.load() >= 4, "retry-enabled sessions did not reconnect after server drop");
        check(client.stats().roundTrips > 0, "reconnected sessions completed zero round trips");
    }

    // 2. 对端只接入不回显时：首个信号触发半关闭等待，stopTimeout 到期后应自动强关退出
    {
        EventLoop loop(-1);
        SignalStop signals(&loop);
        Socket blackhole(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP));
        blackhole.bindAddress(InetAddress("127.0.0.1", 0));
        blackhole.listen();
        const InetAddress addr(Socket::getLocalAddr(blackhole.fd()));
        std::vector<std::unique_ptr<Socket>> accepted;

        PingPongOptions options;
        options.port = addr.port();
        options.threads = 1;
        options.connections = 2;
        options.blockSize = 2048;
        options.duration = 5.0;
        options.stopTimeout = 0.05;

        PingPongClient client(&loop, addr, options, "StalledClient");
        client.stopOnSignal(signals, options.stopTimeout);
        client.start([&loop] { loop.quit(); });

        loop.runEvery(0.01, [&] {
            InetAddress peer(0);
            const int fd = blackhole.accept(&peer);
            if (fd >= 0) {
                accepted.push_back(Socket::adopt(fd));
                if (accepted.size() == 2)
                    check(::kill(::getpid(), SIGTERM) == 0, "SIGTERM failed");
            }
        });
        const auto start = Clock::now();
        loop.runAfter(3.0, [] { check(false, "stop-timeout did not force stalled sessions to close"); });
        loop.loop();
        check(Clock::now() - start < 1500ms, "stalled client took too long to force-stop");
        check(client.stats().connectedSessions == 2 && client.stats().roundTrips == 0,
              "blackhole peer unexpectedly produced round trips");
    }

    waitCleanResources(fds, tasks);
}
} // namespace

int main() {
    Logger::setLevel(LogLevel::ERROR);
    testOptions();
    testRoundTripAndDrain(0);
    testRoundTripAndDrain(2);
    testServerStopsEarlyWithoutRetry();
    testRetryAcrossDropAndForcedStop();
    std::cout << "test_pingpong_support: all passed\n";
    return 0;
}
