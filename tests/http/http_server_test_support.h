#ifndef NETLIB_HTTP_SERVER_TEST_SUPPORT_H
#define NETLIB_HTTP_SERVER_TEST_SUPPORT_H

#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <sys/socket.h>
#include <sys/time.h>

#include "netlib/inetAddress.h"
#include "netlib/socket.h"

namespace netlib::test::http_demo {

inline void check(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

struct Reply {
    std::string status;
    std::multimap<std::string, std::string, std::less<>> headers;
    std::string body;

    std::string_view header(std::string_view name) const {
        const auto it = headers.find(name);
        return it == headers.end() ? std::string_view{} : std::string_view(it->second);
    }
};

class LoopbackClient {
public:
    explicit LoopbackClient(std::uint16_t port) {
        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
        check(fd >= 0, "creating loopback socket failed");
        socket_ = Socket::adopt(fd);
        const timeval timeout{2, 0};
        check(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == 0 &&
              ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0, "setting socket timeout failed");
        const InetAddress address("127.0.0.1", port);
        check(::connect(fd, reinterpret_cast<const sockaddr*>(&address.addr()), address.size()) == 0,
              "connecting to the HTTP demo failed");
    }

    Reply exchange(std::string_view request, bool headOnly = false) {
        while (!request.empty()) {
            const auto sent = ::send(socket_->fd(), request.data(), request.size(), MSG_NOSIGNAL);
            if (sent < 0 && errno == EINTR)
                continue;
            check(sent > 0, "sending HTTP request failed or timed out");
            request.remove_prefix(static_cast<std::size_t>(sent));
        }

        auto end = pending_.find("\r\n\r\n");
        while (end == std::string::npos) {
            readMore();
            end = pending_.find("\r\n\r\n");
        }

        Reply reply;
        const auto first = pending_.find("\r\n");
        reply.status = pending_.substr(0, first);
        for (auto start = first + 2; start < end; ) {
            const auto next = pending_.find("\r\n", start);
            const auto colon = pending_.find(':', start);
            check(colon > start && colon < next, "malformed response field");
            const auto line = std::string_view(pending_).substr(colon + 1, next - colon - 1);
            const auto value = line.find_first_not_of(" \t");
            reply.headers.emplace(pending_.substr(start, colon - start),
                                  value == std::string_view::npos ? std::string_view{} : line.substr(value));
            start = next + 2;
        }
        pending_.erase(0, end + 4);

        if (!headOnly) {
            const auto length = reply.headers.find("Content-Length");
            std::size_t count = 0;
            if (length != reply.headers.end()) {
                const auto& text = length->second;
                const char* last = text.data() + text.size();
                const auto parsed = std::from_chars(text.data(), last, count);
                check(parsed.ec == std::errc{} && parsed.ptr == last && count <= kResponseLimit,
                      "invalid response content length");
            }
            while (pending_.size() < count)
                readMore();
            reply.body = pending_.substr(0, count);
            pending_.erase(0, count);
        }
        return reply;
    }

    void expectEof() {
        char byte;
        check(pending_.empty() && receive(&byte, 1) == 0, "expected server EOF without extra response bytes");
    }

private:
    ssize_t receive(char* bytes, std::size_t size) {
        ssize_t count;
        do {
            count = ::recv(socket_->fd(), bytes, size, 0);
        } while (count < 0 && errno == EINTR);
        check(count >= 0, "receiving HTTP response failed or timed out");
        return count;
    }

    void readMore() {
        char bytes[4096];
        const auto count = receive(bytes, sizeof bytes);
        check(count > 0, "unexpected EOF in HTTP response");
        pending_.append(bytes, static_cast<std::size_t>(count));
        check(pending_.size() <= kResponseLimit, "oversized demo response");
    }

    static constexpr std::size_t kResponseLimit = 64 * 1024;
    std::unique_ptr<Socket> socket_;
    std::string pending_;
};

inline void checkCacheHeaders(const Reply& reply) {
    check(reply.header("Cache-Control") == "no-cache" && reply.header("ETag") == "\"netlib-demo-v1\"",
          "cache response lost validation headers");
}

inline void checkNotModified(const Reply& reply) {
    checkCacheHeaders(reply);
    check(reply.status == "HTTP/1.1 304 Not Modified" && reply.headers.count("Content-Length") == 0 && reply.body.empty(),
          "matching cache request did not produce a bodyless 304");
}

inline void checkCommonRoutes(LoopbackClient& client) {
    using namespace std::string_view_literals;

    const auto ping = client.exchange("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
    check(ping.status == "HTTP/1.1 200 OK" && ping.header("Connection") == "keep-alive" &&
          ping.header("Content-Type") == "text/plain; charset=utf-8" && ping.body == "pong", "ping response changed");

    const auto health = client.exchange("GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n");
    check(health.status == "HTTP/1.1 200 OK" && health.header("Content-Type") == "application/json; charset=utf-8" &&
          health.body == R"JSON({"status":"ok","server":"netlib"})JSON", "health response changed");

    const auto cache = client.exchange("GET /cache HTTP/1.1\r\nHost: localhost\r\n\r\n");
    checkCacheHeaders(cache);
    check(cache.status == "HTTP/1.1 200 OK" && cache.header("Content-Type") == "text/plain; charset=utf-8" &&
          !cache.body.empty(), "initial cache request failed");
    checkNotModified(client.exchange("GET /cache HTTP/1.1\r\nHost: localhost\r\nIf-None-Match: \"netlib-demo-v1\"\r\n\r\n"));

    const auto cookie = client.exchange("GET /cookie HTTP/1.1\r\nHost: localhost\r\n\r\n");
    const auto cookies = cookie.headers.equal_range("Set-Cookie");
    check(cookie.status == "HTTP/1.1 200 OK" && cookie.header("Content-Type") == "text/plain; charset=utf-8" &&
          cookie.headers.count("Set-Cookie") == 2, "cookie response did not send two separate headers");
    auto it = cookies.first;
    check(it->second == "netlib_session=demo; Path=/; HttpOnly" &&
          (++it)->second == "netlib_theme=dark; Path=/", "cookie values changed");

    const auto echo = client.exchange("POST /echo?q=demo HTTP/1.1\r\nHost: localhost\r\n"
                                      "Content-Type: text/plain; charset=utf-8\r\nContent-Length: 3\r\n\r\na\0b"sv);
    check(echo.status == "HTTP/1.1 200 OK" && echo.header("Content-Type") == "text/plain; charset=utf-8" &&
          echo.header("X-Query") == "q=demo" && echo.body == "a\0b"sv, "echo lost type, query or binary bytes");
}

} // namespace netlib::test::http_demo

#endif // NETLIB_HTTP_SERVER_TEST_SUPPORT_H
