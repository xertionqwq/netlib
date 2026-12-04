#include "http_server.h"

#include <exception>
#include <iostream>
#include <stdexcept>

int main(int argc, char* argv[]) {
    using namespace netlib;
    using namespace netlib::example;
    netlib::Logger::setLevel(netlib::LogLevel::WARN);
    HttpServerOptions options;
    try {
        options = parseHttpServerOptions(argc, argv);
    } catch (const std::invalid_argument& error) {
        std::cerr << error.what() << '\n';
        printHttpServerUsage(std::cerr);
        return 2;
    }
    if (options.help) {
        printHttpServerUsage(std::cout);
        return 0;
    }

    try {
        {
            EventLoop loop;
            SignalStop stop(&loop); // 在启动工作线程前屏蔽停止信号。
            DemoHttpServer server(&loop, InetAddress(options.port), "HttpServer-demo", options.threads);
            server.stopOnSignal(stop, options.stopTimeout);
            server.start();
            server.printReady(std::cout);
            loop.loop();
        }
        std::cout << "STOPPED" << std::endl;
    } catch (const std::exception& error) {
        std::cerr << "http_server: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
