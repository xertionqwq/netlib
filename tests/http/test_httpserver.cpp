#include "netlib/http/httpServer.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <future>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>

using netlib::EventLoop;
using netlib::InetAddress;
using netlib::Socket;
using netlib::TcpServer;
using netlib::http::HttpContext;
using netlib::http::HttpRequest;
using netlib::http::HttpResponse;
using netlib::http::HttpServer;
using netlib::http::Method;
using netlib::http::StatusCode;
using namespace std::chrono_literals;
using namespace std::string_view_literals;

static_assert(!std::is_copy_constructible_v<HttpServer>);

void addRouteInPeer(HttpServer& server, Method method, std::string path, HttpServer::HttpCallback cb);
void stopHttpServerInPeer(HttpServer& server, double timeout, TcpServer::StopCallback cb);

namespace {

const char* currentTest = "setup";

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "[FAIL] " << currentTest << ": " << message << '\n';
        std::exit(1);
    }
}

template <typename Exception, typename Callback>
void expectException(Callback callback, const char* message) {
    try {
        callback();
    } catch (const Exception&) {
        return;
    }
    check(false, message);
}

class HttpClient {
public:
    explicit HttpClient(const InetAddress& address)
        : socket_(Socket::adopt(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP))) {
        const timeval timeout{2, 0};
        check(::setsockopt(fd(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == 0 &&
              ::setsockopt(fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0,
              "setting client timeouts failed");
        check(::connect(fd(), reinterpret_cast<const sockaddr*>(&address.addr()), address.size()) == 0,
              "loopback connect failed");
    }

    void send(std::string_view data) {
        ssize_t count;
        do {
            count = ::send(fd(), data.data(), data.size(), MSG_NOSIGNAL);
        } while (count < 0 && errno == EINTR);
        check(count >= 0 && static_cast<std::size_t>(count) == data.size(), "sending a test request failed");
    }

    void expectResponse(std::string_view status, std::string_view body = {},
                        bool close = false, std::string_view headers = {}, bool headOnly = false) {
        std::string expected = "HTTP/1.1 ";
        expected.append(status);
        expected += close ? "\r\nConnection: close\r\n" : "\r\nConnection: keep-alive\r\n";
        expected += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        expected.append(headers);
        expected += "\r\n";
        if (!headOnly)
            expected.append(body);

        std::string actual;
        while (actual.size() < expected.size()) {
            char bytes[512];
            const auto count = receive(bytes, std::min(sizeof bytes, expected.size() - actual.size()));
            check(count > 0, "response ended before the expected header and body bytes arrived");
            actual.append(bytes, static_cast<std::size_t>(count));
            if (expected.compare(0, actual.size(), actual) != 0) {
                std::cerr << "Expected: " << expected << "\nReceived: " << actual << '\n';
                check(false, "HTTP response bytes differed");
            }
        }
    }

    void expectQuiet() {
        pollfd pollFd{fd(), POLLIN, 0};
        int ready;
        do {
            ready = ::poll(&pollFd, 1, 30);
        } while (ready < 0 && errno == EINTR);
        check(ready == 0, "server responded to an incomplete request");
    }

    void expectEof() {
        char byte;
        check(receive(&byte, 1) == 0, "expected FIN without another response");
    }

private:
    int fd() const { return socket_->fd(); }

    ssize_t receive(char* bytes, std::size_t size) {
        ssize_t count;
        do {
            count = ::recv(fd(), bytes, size, 0);
        } while (count < 0 && errno == EINTR);
        check(count >= 0, "receiving on loopback failed or timed out");
        return count;
    }

    std::unique_ptr<Socket> socket_;
};

template <typename Configure, typename Exercise>
void withServer(Configure configure, Exercise exercise) {
    EventLoop loop;
    HttpServer server(&loop, InetAddress("127.0.0.1", 0), "http-test");
    configure(server);
    server.start();
    const auto address = server.listenAddress();
    std::thread client([&] {
        exercise(address);
        stopHttpServerInPeer(server, 0.2, [&] { loop.quit(); });
    });
    loop.runAfter(6.0, [] { check(false, "HTTP server test timed out"); });
    loop.loop();
    client.join();
}

void reply(const HttpRequest&, HttpResponse* response) {
    response->setStatusCode(StatusCode::k200Ok);
    response->setBody("ok");
}

void test_routes() {
    withServer([](HttpServer& server) {
        server.get("/item", reply);
        addRouteInPeer(server, Method::kGet, "/item", [](const HttpRequest& req, HttpResponse* res) {
            res->setStatusCode(StatusCode::k200Ok);
            res->setBody(req.query() + "|" + req.getHeader("X-Client"));
        });
        server.post("/item", [](const HttpRequest& req, HttpResponse* res) {
            res->setStatusCode(StatusCode::k201Created);
            res->setBody(req.body());
        });
        server.del("/item", [](const HttpRequest&, HttpResponse* res) {
            res->setStatusCode(StatusCode::k200Ok);
            res->setBody("deleted");
        });
        server.put("/replace", [](const HttpRequest&, HttpResponse* res) {
            res->setStatusCode(StatusCode::k200Ok);
            res->setBody("replaced");
        });
        server.get("/explicit", reply);
        server.head("/explicit", [](const HttpRequest& req, HttpResponse* res) {
            check(req.method() == Method::kHead, "explicit HEAD handler got the wrong method");
            res->setStatusCode(StatusCode::k200Ok);
            res->setBody("explicit-head");
        });
        server.post("/submit", reply);
    }, [](const InetAddress& address) {
        HttpClient client(address);
        client.send("GET /item?q=red HTTP/1.1\r\nHost: local\r\nx-client: abc\r\n\r\n");
        client.expectResponse("200 OK", "q=red|abc");
        client.send("HEAD /item?q=red HTTP/1.1\r\nHost: local\r\nX-Client: abc\r\n\r\n");
        client.expectResponse("200 OK", "q=red|abc", false, {}, true);
        client.send("POST /item HTTP/1.1\r\nHost: local\r\nContent-Length: 5\r\n\r\na\0\r\nb"sv);
        client.expectResponse("201 Created", "a\0\r\nb"sv);
        client.send("PUT /replace HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("200 OK", "replaced");
        client.send("DELETE /item HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("200 OK", "deleted");
        client.send("HEAD /explicit HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("200 OK", "explicit-head", false, {}, true);
        client.send("PUT /item HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("405 Method Not Allowed", {}, false, "Allow: GET, HEAD, POST, DELETE\r\n");
        client.send("HEAD /submit HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("405 Method Not Allowed", {}, false, "Allow: POST\r\n");
        client.send("GET /Item HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("404 Not Found");
    });
}

void test_callback_modes() {
    const auto fallback = [](const HttpRequest& req, HttpResponse* res) {
        res->setStatusCode(StatusCode::k200Ok);
        res->setBody(req.path());
    };
    withServer([&](HttpServer& server) { server.setHttpCallback(fallback); }, [](const InetAddress& address) {
        HttpClient client(address);
        client.send("PUT /direct HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("200 OK", "/direct");
    });
    withServer([&](HttpServer& server) {
        server.setHttpCallback(fallback);
        server.get("/route", reply);
    }, [](const InetAddress& address) {
        HttpClient client(address);
        client.send("GET /route HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("200 OK", "ok");
        client.send("POST /missing HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("200 OK", "/missing");
        client.send("DELETE /route HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("405 Method Not Allowed", {}, false, "Allow: GET, HEAD\r\n");
    });
}

void test_connection_policy() {
    withServer([](HttpServer& server) {
        server.get("/", reply);
        server.get("/finish", [](const HttpRequest& req, HttpResponse* res) {
            reply(req, res);
            res->setCloseConnection(true);
        });
    }, [](const InetAddress& address) {
        HttpClient modern(address);
        modern.send("GET / HTTP/1.1\r\nHost: local\r\nConnection: disclose\r\n\r\n");
        modern.expectResponse("200 OK", "ok");
        modern.send("GET / HTTP/1.1\r\nHost: local\r\nConnection: kEeP-aLiVe, upgrade, \tClOsE \r\n\r\n");
        modern.expectResponse("200 OK", "ok", true);
        modern.expectEof();

        HttpClient legacy(address);
        legacy.send("GET / HTTP/1.0\r\n\r\n");
        legacy.expectResponse("200 OK", "ok", true);
        legacy.expectEof();

        HttpClient persistent(address);
        persistent.send("GET / HTTP/1.0\r\nConnection: upgrade, \tKeEp-AlIvE\r\n\r\n");
        persistent.expectResponse("200 OK", "ok");
        persistent.send("GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
        persistent.expectResponse("200 OK", "ok");
        persistent.send("GET /finish HTTP/1.1\r\nHost: local\r\n\r\n");
        persistent.expectResponse("200 OK", "ok", true);
        persistent.expectEof();
    });
}

void test_fragments_and_pipeline() {
    std::atomic_int tailRequests{0};
    withServer([&](HttpServer& server) {
        server.post("/body", [](const HttpRequest& req, HttpResponse* res) {
            res->setStatusCode(StatusCode::k201Created);
            res->setBody(req.body());
        });
        server.get("/ordered", [](const HttpRequest& req, HttpResponse* res) {
            res->setStatusCode(StatusCode::k200Ok);
            res->setBody(req.query());
        });
        server.get("/tail", [&](const HttpRequest& req, HttpResponse* res) {
            ++tailRequests;
            reply(req, res);
        });
    }, [](const InetAddress& address) {
        HttpClient client(address);
        client.send("POST /body HTTP/1.1\r");
        client.expectQuiet();
        client.send("\nHost: local\r\nContent-Length: 4\r\n\r\na\0"sv);
        client.expectQuiet();
        client.send("bc");
        client.expectResponse("201 Created", "a\0bc"sv);
        client.send("GET /ordered?1 HTTP/1.1\r\nHost: local\r\n\r\nGET /ordered?2 HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("200 OK", "1");
        client.expectResponse("200 OK", "2");
        client.send("GET /ordered?end HTTP/1.1\r\nHost: local\r\nConnection: close\r\n\r\n"
                    "GET /tail HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("200 OK", "end", true);
        client.expectEof();

        // 收到服务端 FIN 后保留客户端写端，覆盖处于 Disconnecting 的后续读事件。
        client.send("GET /tail HTTP/1.1\r\nHost: local\r\n\r\n");
        HttpClient probe(address);
        probe.send("GET /ordered?still-open HTTP/1.1\r\nHost: local\r\n\r\n");
        probe.expectResponse("200 OK", "still-open");
    });
    check(tailRequests.load() == 0, "server dispatched a request after closing the response stream");
}

void test_bad_requests_and_limits() {
    withServer([](HttpServer& server) {
        server.setContextLimits({48, 3, 4});
        server.setHttpCallback(reply);
    }, [](const InetAddress& address) {
        const std::string_view invalid[] = {
            "get / HTTP/1.0\r\n\r\n",
            "GET / HTTP/1.1\r\n\r\n",
            "POST / HTTP/1.1\r\nHost: local\r\nTransfer-Encoding: chunked\r\n\r\n",
            "POST / HTTP/1.1\r\nHost: local\r\nContent-Length: 5\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: local\r\nA: 1\r\nB: 2\r\nC: 3\r\n\r\n",
            "GET /01234567890123456789012345678901234567890123456789",
        };
        for (auto wire : invalid) {
            HttpClient client(address);
            client.send(wire);
            client.expectResponse("400 Bad Request", {}, true);
            client.expectEof();
        }
        HttpClient client(address);
        client.send("POST / HTTP/1.1\r\nHost: local\r\nContent-Length: 4\r\n\r\ndata");
        client.expectResponse("200 OK", "ok");
    });
}

void test_bad_handlers() {
    withServer([](HttpServer& server) {
        server.get("/missing", [](const HttpRequest&, HttpResponse* res) {
            res->setHeader("X-Partial", "discard");
            res->setBody("discard");
        });
        server.get("/invalid", [](const HttpRequest&, HttpResponse* res) {
            res->setCloseConnection(true);
            res->setStatusCode(static_cast<StatusCode>(600));
            res->setBody("discard");
        });
        server.get("/standard-error", [](const HttpRequest&, HttpResponse* res) {
            res->setStatusCode(StatusCode::k200Ok);
            res->setHeader("X-Partial", "discard");
            res->setBody("discard");
            throw std::runtime_error("test handler exception");
        });
        server.get("/other-error", [](const HttpRequest&, HttpResponse*) { throw 1; });
        server.get("/ok", reply);
    }, [](const InetAddress& address) {
        HttpClient client(address);
        client.send("GET /missing HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("500 Internal Server Error");
        client.send("GET /ok HTTP/1.1\r\nHost: local\r\n\r\n");
        client.expectResponse("200 OK", "ok");

        for (auto path : {"/invalid", "/standard-error", "/other-error"}) {
            HttpClient failing(address);
            failing.send(std::string("GET ") + path + " HTTP/1.1\r\nHost: local\r\n\r\n");
            failing.expectResponse("500 Internal Server Error", {}, true);
            failing.expectEof();
        }
        HttpClient fresh(address);
        fresh.send("GET /ok HTTP/1.1\r\nHost: local\r\n\r\n");
        fresh.expectResponse("200 OK", "ok");
    });
}

void checkFrozen(HttpServer& server) {
    expectException<std::logic_error>([&] { server.setThreadNum(0); }, "thread count remained configurable");
    expectException<std::logic_error>([&] { server.setThreadInitCallback({}); }, "init callback remained configurable");
    expectException<std::logic_error>([&] { server.setWriteDrainTimeout(0.1); }, "write drain timeout remained configurable");
    expectException<std::logic_error>([&] { server.setContextLimits({}); }, "context limits remained configurable");
    expectException<std::logic_error>([&] { server.setHttpCallback(reply); }, "HTTP callback remained configurable");
    expectException<std::logic_error>([&] { server.get("/", reply); }, "routes remained configurable");
    expectException<std::logic_error>([&] { server.start(); }, "server accepted a late start");
}

void test_configuration() {
    EventLoop loop;
    {
        HttpServer server(&loop, InetAddress("127.0.0.1", 0), "configuration");
        check(server.getLoop() == &loop && server.name() == "configuration" && server.ipPort() == "127.0.0.1:0" &&
              server.listenAddress().port() != 0, "underlying server queries were not forwarded");
        expectException<std::invalid_argument>([&] { server.addRoute(Method::kInvalid, "/", reply); }, "invalid method accepted");
        expectException<std::invalid_argument>([&] { server.get("", reply); }, "empty path accepted");
        expectException<std::invalid_argument>([&] { server.get("relative", reply); }, "relative path accepted");
        expectException<std::invalid_argument>([&] { server.get("/", {}); }, "empty route callback accepted");
        expectException<std::invalid_argument>([&] { server.setWriteDrainTimeout(-0.1); }, "negative write drain timeout accepted");
        expectException<std::invalid_argument>([&] { server.stop(-0.1); }, "negative stop timeout accepted");
        server.setWriteDrainTimeout(0.1);
        server.start();
        checkFrozen(server);
    }
    HttpServer stopped(&loop, InetAddress("127.0.0.1", 0), "stop-before-start");
    bool called = false;
    stopped.stop([&] { called = true; loop.quit(); });
    checkFrozen(stopped);
    loop.runAfter(3.0, [] { check(false, "pre-start stop callback timed out"); });
    loop.loop();
    check(called, "pre-start stop callback did not run");
    expectException<std::logic_error>([&] { stopped.listenAddress(); }, "stopped server still exposed a listener");
}

void test_workers_and_stop() {
    EventLoop base;
    std::atomic_int initialized{0};
    std::mutex mutex;
    std::set<std::thread::id> handlerThreads;
    std::promise<void> stopped;
    auto finished = stopped.get_future();
    HttpServer server(&base, InetAddress("127.0.0.1", 0), "workers");
    server.setThreadNum(2);
    server.setThreadInitCallback([&](EventLoop* loop) {
        check(loop != &base && loop->isInLoopTread(), "worker init callback ran on the wrong loop");
        ++initialized;
    });
    server.get("/parallel", [&](const HttpRequest& req, HttpResponse* res) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            handlerThreads.insert(std::this_thread::get_id());
        }
        reply(req, res);
    });
    server.start();
    check(initialized.load() == 2, "did not start two workers");
    const auto address = server.listenAddress();
    std::thread clients([&] {
        std::vector<std::unique_ptr<HttpClient>> connections;
        for (int i = 0; i < 4; ++i)
            connections.push_back(std::make_unique<HttpClient>(address));
        for (int round = 0; round < 2; ++round) {
            for (auto& client : connections)
                client->send("GET /parallel HTTP/1.1\r\nHost: local\r\n\r\n");
            for (auto& client : connections)
                client->expectResponse("200 OK", "ok");
        }
        stopHttpServerInPeer(server, 0.15, [&] {
            check(base.isInLoopTread(), "stop completion ran on the wrong loop");
            stopped.set_value();
            base.quit();
        });
        for (auto& client : connections)
            client->expectEof();
        // 保持客户端写端打开，直到总停机期限清理剩余连接。
        check(finished.wait_for(3s) == std::future_status::ready, "timed stop did not finish with active clients");
    });
    base.runAfter(6.0, [] { check(false, "worker stop test timed out"); });
    base.loop();
    clients.join();
    {
        std::lock_guard<std::mutex> lock(mutex);
        check(handlerThreads.size() == 2 && handlerThreads.count(std::this_thread::get_id()) == 0,
              "HTTP handlers did not run on both workers");
    }
    expectException<std::logic_error>([&] { server.listenAddress(); }, "timed stop left the listener active");
}

} // namespace

int main() {
    netlib::Logger::setLevel(netlib::LogLevel::WARN);
    const struct { const char* name; void (*run)(); } tests[] = {
        {"routes", test_routes},
        {"callback_modes", test_callback_modes},
        {"connection_policy", test_connection_policy},
        {"fragments_and_pipeline", test_fragments_and_pipeline},
        {"bad_requests_and_limits", test_bad_requests_and_limits},
        {"bad_handlers", test_bad_handlers},
        {"configuration", test_configuration},
        {"workers_and_stop", test_workers_and_stop},
    };
    for (const auto& test : tests) {
        currentTest = test.name;
        std::cout << "[RUN] " << test.name << std::endl;
        test.run();
    }
    return 0;
}
