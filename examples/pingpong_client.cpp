#include "pingpong_client.h"

// 配套 echo_server 的多连接字节流乒乓客户端：到时或按 Ctrl+C 半关闭排空并输出吞吐摘要。
int main(int argc, char* argv[]) {
    using namespace netlib;
    using namespace netlib::example;
    netlib::Logger::setLevel(netlib::LogLevel::WARN); // 关闭热路径 INFO/DEBUG 日志，避免阻塞吞吐。

    PingPongOptions options;
    try {
        options = parsePingPongOptions(argc, argv);
    } catch (const std::invalid_argument& error) {
        std::cerr << error.what() << '\n';
        printPingPongUsage(std::cerr);
        return 2;
    }
    if (options.help) {
        printPingPongUsage(std::cout);
        return 0;
    }

    try {
        EventLoop loop;
        SignalStop stop(&loop); // 先屏蔽 SIGINT/SIGTERM，再启动工作线程池。
        PingPongClient client(&loop, InetAddress(options.host, options.port), options, "PingPong-01");
        client.stopOnSignal(stop, options.stopTimeout);
        client.start([&loop] { loop.quit(); });
        loop.loop();
        // 退出事件循环后输出汇总，随后按顺序析构 client（同步回收工作线程会话）、stop 与 loop。
        client.printSummary(std::cout);
    } catch (const std::exception& error) {
        std::cerr << "pingpong_client: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
