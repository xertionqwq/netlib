#include <netlib/tcpServer.h>
#include <netlib/eventloopthread.h>
#include <netlib/http/httpContext.h>
#include <netlib/http/httpRequest.h>
#include <netlib/http/httpResponse.h>

#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>

static_assert(__cplusplus >= 201703L, "netlib must propagate C++17");

netlib::EventLoop* peerCurrentLoop();
std::string peerBuffer();
netlib::http::HttpRequest peerRequest();
bool parsePeerHttpStart(netlib::http::HttpContext& context, netlib::Buffer& input);
netlib::http::HttpResponse peerResponse();

namespace {

void require(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

} // namespace

int main() {
    try {
        require(peerCurrentLoop() == nullptr, "unexpected initial EventLoop");
        netlib::EventLoop base;
        require(peerCurrentLoop() == &base, "EventLoop state differs between translation units");
        require(peerBuffer() == std::string("a\0b", 3), "binary Buffer data changed");
        auto request = peerRequest();
        require(request.method() == netlib::http::Method::kGet && request.path() == "/health" &&
                request.getHeader("hOsT") == "localhost", "installed HttpRequest fields changed");

        netlib::http::HttpContext context;
        netlib::Buffer input;
        require(parsePeerHttpStart(context, input) && !context.gotAll() && context.request().body() == "a",
                "installed HttpContext did not keep a partial request");
        input.append("\0b", 2);
        require(context.parseRequest(&input, netlib::Timestamp(2)) && context.gotAll() && input.readableBytes() == 0 &&
                context.request().path() == "/echo" && context.request().query() == "q=x" &&
                context.request().body() == std::string("a\0b", 3) &&
                context.request().receiveTime() == netlib::Timestamp(1), "installed HttpContext lost request data");

        const auto response = peerResponse();
        netlib::Buffer output;
        response.appendToBuffer(&output);
        const std::string expected = std::string("HTTP/1.1 201 Created\r\nConnection: close\r\nContent-Length: 3\r\n"
                                                 "Content-Type: application/octet-stream\r\n\r\n") +
                                     std::string("o\0k", 3);
        require(output.retrieveAllAsString() == expected, "installed HttpResponse changed serialized bytes");

        std::promise<bool> completed;
        auto ready = completed.get_future();
        {
            netlib::EventLoopThread worker;
            auto* loop = worker.startLoop();
            loop->queueInLoop([loop, &completed] {
                loop->assertInLoopThread();
                completed.set_value(peerCurrentLoop() == loop);
            });
            require(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
                    "worker task timed out");
            require(ready.get(), "worker EventLoop state differs between translation units");
        }
        require(peerCurrentLoop() == &base, "worker changed the control thread EventLoop");
        std::cout << "installed netlib: C++17, multi-TU, Buffer, HTTP and worker task passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "installed netlib: " << error.what() << '\n';
        return 1;
    }
}
