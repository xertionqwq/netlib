#ifndef NETLIB_ECHOSERVER_H
#define NETLIB_ECHOSERVER_H

#include <climits>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

#include "signal_stop.h"
#include "netlib/tcpServer.h"

// 示例专用支持代码，不属于安装的公共头文件。
namespace netlib::example {

struct EchoOptions {
    uint16_t port = 12300;
    int threads = 3;
    double stopTimeout = 0.5;
    bool help = false;
};

inline EchoOptions parseEchoOptions(int argc, const char* const argv[]) {
    EchoOptions options;
    for (int i = 1; i < argc; ++i) {
        const std::string option(argv[i]);
        if (option == "--help") {
            options.help = true;
            continue;
        }
        if (option != "--port" && option != "--threads" && option != "--stop-timeout")
            throw std::invalid_argument("unknown option: " + option);
        if (++i == argc)
            throw std::invalid_argument("missing value for " + option);
        const std::string text(argv[i]);
        if (option == "--stop-timeout") {
            options.stopTimeout = parseSecondsOption(option, text, /* allowZero = */ true);
            continue;
        }
        if (option == "--port")
            options.port = static_cast<uint16_t>(parseIntOption(option, text, 0, 65535));
        else
            options.threads = parseIntOption(option, text, 0, INT_MAX);
    }
    return options;
}

inline void printEchoUsage(std::ostream& output) {
    output << "Usage: echo_server [--port 0..65535] [--threads N] [--stop-timeout seconds] [--help]\n"
           << "Defaults: port 12300, threads 3, stop timeout 0.5 seconds.\n"
           << "Port 0 selects an ephemeral port. A stop timeout of 0 forces immediate cleanup.\n"
           << "The first SIGINT/SIGTERM closes the listener and gives pending echoes time to drain.\n"
           << "A second SIGINT/SIGTERM forces immediate shutdown.\n";
}

class EchoServer {
public:
    EchoServer(EventLoop* loop, const InetAddress& addr, const std::string& name, int threads)
        : server_(loop, addr, name) {
        server_.setConnectionCallback([](const TcpConnectionPtr& conn) {
            NETLIB_LOG_INFO << "Connection " << (conn->connected() ? "UP : " : "DOWN : ")
                            << conn->peerAddress().toIpPort();
        });
        server_.setMessageCallback([](const TcpConnectionPtr& conn, Buffer* buf, Timestamp time) {
            const size_t bytes = buf->readableBytes();
            conn->send(buf);
            NETLIB_LOG_DEBUG << "echo " << bytes << " bytes at time: " << time.toString();
        });
        server_.setThreadNum(threads);
    }
    void start() { server_.start(); }
    void stop(double seconds, TcpServer::StopCallback cb = {}) {
        server_.stop(seconds, std::move(cb));
    }
    // 两者共用 baseLoop，运行信号回调时 EchoServer 必须存活。
    void stopOnSignal(SignalStop& signals, double seconds) {
        EventLoop* loop = server_.getLoop();
        loop->assertInLoopThread();
        signals.setCallback([this, loop, seconds, stopping = false]() mutable {
            if (stopping) {
                loop->quit();
                return;
            }
            stopping = true;
            stop(seconds, [loop] { loop->quit(); });
        });
    }
    InetAddress listenAddress() const { return server_.listenAddress(); }
    void printReady(std::ostream& output) const {
        output << "READY " << listenAddress().toIpPort() << std::endl;
    }
private:
    TcpServer server_;
};

} // namespace netlib::example

#endif // NETLIB_ECHOSERVER_H
