#include "echo_client.h"

#include <iostream>
#include <signal.h>

int main(int argc, char* argv[]) {
    using namespace netlib;
    using namespace netlib::example;
    Logger::setLevel(LogLevel::WARN);
    EchoClientOptions options;
    try {
        options = parseEchoClientOptions(argc, argv);
    } catch (const std::invalid_argument& error) {
        std::cerr << error.what() << '\n';
        printEchoClientUsage(std::cerr);
        return 2;
    }
    if (options.help) {
        printEchoClientUsage(std::cout);
        return 0;
    }
    try {
        // 管道下游提前退出时，让 write 返回 EPIPE 交给正常错误出口。
        struct sigaction ignorePipe{};
        ignorePipe.sa_handler = SIG_IGN;
        ::sigemptyset(&ignorePipe.sa_mask);
        if (::sigaction(SIGPIPE, &ignorePipe, nullptr) < 0) {
            const int error = errno;
            throw std::system_error(error, std::generic_category(), "sigaction SIGPIPE");
        }
        EventLoop loop;
        SignalStop signals(&loop);
        EchoClient client(&loop, options);
        client.stopOnSignal(signals);
        client.start();
        loop.loop();
    } catch (const std::exception& error) {
        std::cerr << "echo_client: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
