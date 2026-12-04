#include "../../examples/http_server.h"
#include "http_server_test_support.h"

#include <chrono>
#include <exception>
#include <future>
#include <initializer_list>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

using netlib::EventLoop;
using netlib::InetAddress;
using netlib::example::DemoHttpServer;
using netlib::example::SignalStop;
using netlib::example::parseHttpServerOptions;
using namespace netlib::test::http_demo;
using namespace std::chrono_literals;
using namespace std::string_view_literals;

namespace {

void testOptions() {
    const char* defaults[]{"http_server"};
    const auto options = parseHttpServerOptions(1, defaults);
    check(options.port == 8080 && options.threads == 3 && options.stopTimeout == 0.5 && !options.help,
          "default HTTP demo options changed");

    const char* custom[]{"http_server", "--port", "0", "--threads", "0", "--stop-timeout", "0", "--help"};
    const auto configured = parseHttpServerOptions(8, custom);
    check(configured.port == 0 && configured.threads == 0 && configured.stopTimeout == 0 && configured.help,
          "ephemeral port, zero workers, immediate stop or help was rejected");
    const char* limits[]{"http_server", "--port", "65535", "--threads", "2147483647", "--stop-timeout", "1.25"};
    const auto maximum = parseHttpServerOptions(7, limits);
    check(maximum.port == 65535 && maximum.threads == INT_MAX && maximum.stopTimeout == 1.25,
          "valid bounds or fractional stop timeout were rejected");

    for (const auto& args : std::vector<std::vector<const char*>>{
             {"http_server", "--bad"}, {"http_server", "--port"}, {"http_server", "--threads"},
             {"http_server", "--port", "65536"}, {"http_server", "--port", "-1"}, {"http_server", "--port", "12x"},
             {"http_server", "--threads", "-1"}, {"http_server", "--threads", "2147483648"},
             {"http_server", "--stop-timeout"}, {"http_server", "--stop-timeout", "-0.1"},
             {"http_server", "--stop-timeout", "nan"}, {"http_server", "--stop-timeout", "inf"},
             {"http_server", "--stop-timeout", "1e300"}, {"http_server", "--stop-timeout", "0.5s"},
             {"http_server", "--stop-timeout", ""}, {"http_server", "--stop-timeout", "+0.5"}}) {
        bool rejected = false;
        try {
            parseHttpServerOptions(static_cast<int>(args.size()), args.data());
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        check(rejected, "an invalid HTTP demo option was accepted");
    }
}

void checkHome(LoopbackClient& client) {
    const auto home = client.exchange("GET / HTTP/1.1\r\nHost: localhost\r\n\r\n");
    check(home.status == "HTTP/1.1 200 OK" && home.header("Content-Type") == "text/html; charset=utf-8" &&
          home.body.find("<title>") != std::string::npos && home.body.find("POST /echo") != std::string::npos &&
          home.body.find("wrk -t") != std::string::npos, "home page is missing its title or usage examples");
    for (const char* path : {"/ping", "/health", "/cache", "/cookie"})
        check(home.body.find(std::string("href=\"") + path + '"') != std::string::npos, "home page lost a demo link");

    const auto head = client.exchange("HEAD / HTTP/1.1\r\nHost: localhost\r\n\r\n", true);
    check(head.status == home.status && head.header("Content-Type") == home.header("Content-Type") &&
          head.header("Content-Length") == std::to_string(home.body.size()) && head.body.empty(),
          "HEAD did not preserve GET metadata");
    // 随后的 Keep-Alive 响应会检测 HEAD 是否偷偷输出了正文。
}

void checkExtraRoutes(LoopbackClient& client) {
    const std::string prefix = "GET /cache HTTP/1.1\r\nHost: localhost\r\nIf-None-Match: ";
    for (auto tags : {"W/\"netlib-demo-v1\"", "\"a,b\" , \t W/\"netlib-demo-v1\" , \"other\"", " \t* \t"})
        checkNotModified(client.exchange(prefix + tags + "\r\n\r\n"));
    for (auto tags : {"\"something-else\"", "\"NETLIB-DEMO-V1\"", "\"netlib-demo-v1,suffix\"", "\"netlib-demo-v1\" junk"}) {
        const auto cache = client.exchange(prefix + tags + "\r\n\r\n");
        checkCacheHeaders(cache);
        check(cache.status == "HTTP/1.1 200 OK" && !cache.body.empty(), "unmatched or invalid ETag suppressed the response");
    }

    const auto cookie = client.exchange("GET /cookie HTTP/1.1\r\nHost: localhost\r\n"
                                        "Cookie: netlib_session=demo; netlib_theme=dark\r\n\r\n");
    check(cookie.status == "HTTP/1.1 200 OK" && cookie.headers.count("Set-Cookie") == 2 &&
          cookie.body.find("netlib_session=demo; netlib_theme=dark") != std::string::npos,
          "request cookies were not echoed in the response body");

    const auto typeDefault = client.exchange("POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n\r\n\0x"sv);
    check(typeDefault.status == "HTTP/1.1 200 OK" && typeDefault.body == "\0x"sv &&
          typeDefault.header("Content-Type") == "application/octet-stream" && typeDefault.headers.count("X-Query") == 0,
          "echo did not default the media type for a request without Content-Type");
    const auto invalidType = client.exchange("POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Type: invalid\r\n\r\n");
    check(invalidType.status == "HTTP/1.1 200 OK" && invalidType.header("Content-Type") == "application/octet-stream",
          "invalid echo media type did not fall back");
    const auto quotedType = client.exchange("POST /echo HTTP/1.1\r\nHost: localhost\r\n"
                                           "Content-Type: text/plain; note=\"a;b, c\"\r\n\r\n");
    check(quotedType.status == "HTTP/1.1 200 OK" && quotedType.header("Content-Type") == "text/plain; note=\"a;b, c\"",
          "valid media type with a quoted parameter was not preserved");

    const auto favicon = client.exchange("GET /favicon.ico HTTP/1.1\r\nHost: localhost\r\n\r\n");
    check(favicon.status == "HTTP/1.1 204 No Content" && favicon.headers.count("Content-Length") == 0 && favicon.body.empty(),
          "favicon response was not a bodyless 204");

    const auto method = client.exchange("DELETE /health HTTP/1.1\r\nHost: localhost\r\n\r\n");
    check(method.status == "HTTP/1.1 405 Method Not Allowed" && method.header("Allow") == "GET, HEAD",
          "405 response did not list allowed methods");
    const auto missing = client.exchange("GET /missing HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    check(missing.status == "HTTP/1.1 404 Not Found", "unknown path did not return 404");
    client.expectEof();
}

struct ReadyBuffer : std::stringbuf {
    int flushes = 0;
    int sync() override { ++flushes; return std::stringbuf::sync(); }
};

void testRoutes() {
    EventLoop loop;
    DemoHttpServer server(&loop, InetAddress(0), "http-demo-support", 0);
    server.start();
    const auto port = server.listenAddress().port();
    ReadyBuffer ready;
    std::ostream output(&ready);
    server.printReady(output);
    check(port != 0 && ready.str() == "READY 0.0.0.0:" + std::to_string(port) + "\n" && ready.flushes == 1,
          "READY did not report and flush the actual bound address");

    bool stopped = false;
    loop.runAfter(5.0, [&] { loop.quit(); });
    auto client = std::async(std::launch::async, [&] {
        try {
            LoopbackClient http(port);
            checkHome(http);
            checkCommonRoutes(http);
            checkExtraRoutes(http);
            server.stop(0.5, [&] { stopped = true; loop.quit(); });
        } catch (...) {
            loop.quit();
            throw;
        }
    });
    loop.loop();
    client.get();
    check(stopped, "route test server did not finish stopping");
}

sigset_t signalMask() {
    sigset_t mask{};
    check(::pthread_sigmask(SIG_SETMASK, nullptr, &mask) == 0, "reading the signal mask failed");
    return mask;
}

void testSignalStop(bool sendSecond) {
    using Clock = std::chrono::steady_clock;
    const auto before = signalMask();
    {
        EventLoop loop;
        SignalStop signals(&loop);
        const auto blocked = signalMask();
        check(::sigismember(&blocked, SIGINT) == 1 && ::sigismember(&blocked, SIGTERM) == 1,
              "stop signals were not blocked before workers start");
        DemoHttpServer server(&loop, InetAddress(0), "http-demo-signals", 1);
        server.stopOnSignal(signals, sendSecond ? 5.0 : 0.3);
        server.start();
        const auto port = server.listenAddress().port();

        std::promise<void> exited;
        auto finished = exited.get_future();
        auto firstSignal = Clock::time_point{};
        bool timedOut = false;
        loop.runAfter(3.0, [&] { timedOut = true; loop.quit(); });
        auto client = std::async(std::launch::async, [&] {
            try {
                LoopbackClient http(port);
                check(http.exchange("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n").body == "pong", "signal test connection failed");
                firstSignal = Clock::now();
                check(::kill(::getpid(), SIGINT) == 0, "could not send the first stop signal");
                http.expectEof(); // 监听关闭后，存量连接先半关闭写端。
                if (sendSecond) {
                    check(finished.wait_for(0s) == std::future_status::timeout, "first signal skipped graceful stopping");
                    check(::kill(::getpid(), SIGTERM) == 0, "could not send the second stop signal");
                }
                // 此处保留客户端写端，只有停机期限或第二次信号能使 loop 退出。
                check(finished.wait_for(3s) == std::future_status::ready, "signal stop did not exit the event loop");
            } catch (...) {
                loop.quit();
                throw;
            }
        });
        loop.loop();
        const auto end = Clock::now();
        exited.set_value();
        client.get();

        check(!timedOut, "signal stop reached the test watchdog");
        if (sendSecond)
            check(end - firstSignal < 3s, "second signal waited for the first signal's deadline");
        else
            check(end - firstSignal >= 250ms, "first signal did not wait for the active connection deadline");
        bool listenerClosed = false;
        try {
            server.listenAddress();
        } catch (const std::logic_error&) {
            listenerClosed = true;
        }
        check(listenerClosed, "first stop signal left the listener active");
    }

    const auto restored = signalMask();
    for (int signal = 1; signal < NSIG; ++signal)
        check(::sigismember(&before, signal) == ::sigismember(&restored, signal), "signal mask was not restored");
}

} // namespace

int main() {
    netlib::Logger::setLevel(netlib::LogLevel::WARN);
    try {
        testOptions();
        testRoutes();
        testSignalStop(false);
        testSignalStop(true);
    } catch (const std::exception& error) {
        std::cerr << "test_http_server_support: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
