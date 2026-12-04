#include <netlib/tcpServer.h>
#include <netlib/eventloopthread.h>
#include <netlib/http/httpContext.h>
#include <netlib/http/httpRequest.h>
#include <netlib/http/httpResponse.h>
#include <netlib/http/httpServer.h>
#include <netlib/tcpClient.h>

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
void configurePeerHttpServer(netlib::http::HttpServer& server);

namespace {

void require(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

void checkHttpServer(netlib::EventLoop& base) {
    std::string wire;
    bool stopped = false;
    netlib::http::HttpServer server(&base, netlib::InetAddress("127.0.0.1", 0), "installed-http");
    configurePeerHttpServer(server);
    server.start();
    netlib::TcpClient client(&base, server.listenAddress(), "installed-http-client");
    client.setConnectionCallback([&](const netlib::TcpConnectionPtr& conn) {
        if (conn->connected()) {
            conn->send("GET /installed?q=ok HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        } else {
            server.stop(0.5, [&] {
                stopped = base.isInLoopTread();
                base.quit();
            });
        }
    });
    client.setMessageCallback([&](const netlib::TcpConnectionPtr&, netlib::Buffer* buf, netlib::Timestamp) {
        wire += buf->retrieveAllAsString();
    });
    auto watchdog = base.runAfter(3.0, [&] { base.quit(); });
    client.connect();
    base.loop();
    base.cancel(watchdog);
    require(stopped, "installed HttpServer stop callback did not run on the base loop");
    require(wire == "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 4\r\n\r\nq=ok",
            "installed HttpServer did not serve the configured route");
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
        checkHttpServer(base);
        std::cout << "installed netlib: C++17, multi-TU, Buffer, HTTP and worker task passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "installed netlib: " << error.what() << '\n';
        return 1;
    }
}
