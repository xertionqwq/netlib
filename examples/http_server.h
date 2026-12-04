#ifndef NETLIB_HTTP_SERVER_EXAMPLE_H
#define NETLIB_HTTP_SERVER_EXAMPLE_H

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "signal_stop.h"
#include "netlib/http/httpServer.h"

// 示例专用支持代码，不属于安装的公共头文件。
namespace netlib::example {

struct HttpServerOptions {
    std::uint16_t port = 8080;
    int threads = 3;
    double stopTimeout = 0.5;
    bool help = false;
};

inline HttpServerOptions parseHttpServerOptions(int argc, const char* const argv[]) {
    HttpServerOptions options;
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
        if (option == "--port")
            options.port = static_cast<std::uint16_t>(parseIntOption(option, text, 0, 65535));
        else if (option == "--threads")
            options.threads = parseIntOption(option, text, 0, INT_MAX);
        else
            options.stopTimeout = parseSecondsOption(option, text, /* allowZero = */ true);
    }
    return options;
}

inline void printHttpServerUsage(std::ostream& output) {
    output << "Usage: http_server [--port 0..65535] [--threads N] [--stop-timeout seconds] [--help]\n"
           << "Defaults: port 8080, threads 3, stop timeout 0.5 seconds.\n"
           << "Port 0 selects an ephemeral port. Threads 0 uses the main event loop for I/O.\n"
           << "The first SIGINT/SIGTERM closes the listener and allows pending responses to drain.\n"
           << "A stop timeout of 0 or a second SIGINT/SIGTERM forces immediate shutdown.\n";
}

class DemoHttpServer {
    /*
    ** HTTP/1.1 演示服务端封装：在 HttpServer 上预置浏览器首页、压测 /ping、健康检查、二进制 /echo、
    ** ETag 协商缓存（/cache -> 304）、多行 Set-Cookie（/cookie）与 /favicon.ico（204）七条示例路由
    ** 复用 SignalStop 实现两段式信号优雅停机，并按 READY/STOPPED 协议向 stdout 通知启停状态
    */
public:
    DemoHttpServer(EventLoop* loop, const InetAddress& addr, const std::string& name, int threads);

    // 服务启停、两段式信号绑定与实际监听地址输出系列
    void start() { server_.start(); }
    void stop(double seconds, TcpServer::StopCallback cb = {}) { server_.stop(seconds, std::move(cb)); }
    void stopOnSignal(SignalStop& signals, double seconds);
    InetAddress listenAddress() const { return server_.listenAddress(); }
    void printReady(std::ostream& output) const { output << "READY " << listenAddress().toIpPort() << std::endl; }

private:
    static bool matchesCacheTag(std::string_view value); // 按 RFC 9110 弱比较规则匹配 If-None-Match（支持 *、弱标签与列表）
    static bool isMediaType(std::string_view value);     // 校验请求 Content-Type 是否为合法媒体类型，防止回显畸形类型

private:
    static constexpr std::string_view kCacheTag = "\"netlib-demo-v1\""; // /cache 路由固定的强实体标签
    static constexpr std::string_view kHomePage = R"HTML(<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>netlib HTTP demo</title>
  <style>
    body { max-width: 42rem; margin: 3rem auto; padding: 0 1rem; font: 1rem/1.6 system-ui, sans-serif; }
    li { margin-block: .5rem; }
    pre { overflow-x: auto; padding: .75rem; border: 1px solid #8886; border-radius: .35rem; }
  </style>
</head>
<body>
  <h1>netlib HTTP demo</h1>
  <ul>
    <li><a href="/ping">/ping</a> returns a fixed text response.</li>
    <li><a href="/health">/health</a> returns the server status as JSON.</li>
    <li><a href="/cache">/cache</a> demonstrates ETag revalidation.</li>
    <li><a href="/cookie">/cookie</a> sets two cookies and echoes cookies on reload.</li>
  </ul>
  <h2>POST /echo</h2>
  <p>Send data with curl to receive the same bytes. Replace the port if you used <code>--port 0</code>.</p>
  <pre>curl --data-binary 'hello' http://127.0.0.1:8080/echo</pre>
  <h2>Measure local throughput</h2>
  <pre>wrk -t2 -c64 -d10s http://127.0.0.1:8080/ping</pre>
</body>
</html>
)HTML";

    http::HttpServer server_; // 底层 HTTP/1.1 服务端实例
};

inline DemoHttpServer::DemoHttpServer(EventLoop* loop, const InetAddress& addr, const std::string& name, int threads)
    : server_(loop, addr, name) {
    using http::HttpRequest;
    using http::HttpResponse;
    using http::StatusCode;

    server_.setThreadNum(threads);
    // 1. 首页路由：浏览器可直接访问，同时自动支持 HEAD / 复用
    server_.get("/", [](const HttpRequest&, HttpResponse* response) {
        response->setStatusCode(StatusCode::k200Ok);
        response->setContentType("text/html; charset=utf-8");
        response->setBody(kHomePage);
    });
    // 2. 压测路由：极简固定纯文本响应，供 wrk 测量纯协议吞吐
    server_.get("/ping", [](const HttpRequest&, HttpResponse* response) {
        response->setStatusCode(StatusCode::k200Ok);
        response->setContentType("text/plain; charset=utf-8");
        response->setBody("pong");
    });
    // 3. 健康检查路由：返回固定 JSON 载荷
    server_.get("/health", [](const HttpRequest&, HttpResponse* response) {
        response->setStatusCode(StatusCode::k200Ok);
        response->setContentType("application/json; charset=utf-8");
        response->setBody(R"JSON({"status":"ok","server":"netlib"})JSON");
    });
    // 4. 二进制回显路由：沿用合法 Content-Type（非法或缺省回退为 octet-stream），并透传查询串到 X-Query
    server_.post("/echo", [](const HttpRequest& request, HttpResponse* response) {
        response->setStatusCode(StatusCode::k200Ok);
        const auto& headers = request.headers();
        const auto type = headers.find(std::string_view("Content-Type"));
        if (type == headers.end() || !isMediaType(type->second) || !response->setContentType(type->second))
            response->setContentType("application/octet-stream");
        if (!request.query().empty())
            response->setHeader("X-Query", request.query());
        response->setBody(request.body());
    });
    // 5. 协商缓存路由：始终返回 Cache-Control: no-cache 与 ETag；If-None-Match 命中时回无正文 304
    server_.get("/cache", [](const HttpRequest& request, HttpResponse* response) {
        response->setHeader("Cache-Control", "no-cache");
        response->setHeader("ETag", kCacheTag);
        const auto& headers = request.headers();
        const auto condition = headers.find(std::string_view("If-None-Match"));
        if (condition != headers.end() && matchesCacheTag(condition->second)) {
            response->setStatusCode(StatusCode::k304NotModified);
        } else {
            response->setStatusCode(StatusCode::k200Ok);
            response->setContentType("text/plain; charset=utf-8");
            response->setBody("ETag revalidation demo.\n");
        }
    });
    // 6. 多行 Cookie 路由：通过 addHeader 下发两条独立 Set-Cookie，并回显浏览器带回的 Cookie 头
    server_.get("/cookie", [](const HttpRequest& request, HttpResponse* response) {
        response->setStatusCode(StatusCode::k200Ok);
        response->setContentType("text/plain; charset=utf-8");
        response->addHeader("Set-Cookie", "netlib_session=demo; Path=/; HttpOnly");
        response->addHeader("Set-Cookie", "netlib_theme=dark; Path=/");
        response->setBody("Two cookies were sent. Reload to see them echoed.\n");
        const auto& headers = request.headers();
        const auto cookie = headers.find(std::string_view("Cookie"));
        if (cookie != headers.end()) {
            response->appendBody("Cookie: ");
            response->appendBody(cookie->second);
            response->appendBody("\n");
        }
    });
    // 7. 图标路由：返回 204 No Content，避免浏览器自动请求产生 404 并演示无正文响应
    server_.get("/favicon.ico", [](const HttpRequest&, HttpResponse* response) {
        response->setStatusCode(StatusCode::k204NoContent);
    });
}

inline void DemoHttpServer::stopOnSignal(SignalStop& signals, double seconds) {
    EventLoop* loop = server_.getLoop();
    loop->assertInLoopThread();
    // SignalStop 和 DemoHttpServer 共用 baseLoop，信号回调执行期间两者均须存活；
    // 首次信号触发带期限优雅停机，二次信号直接退出事件循环进入同步强清
    signals.setCallback([this, loop, seconds, stopping = false]() mutable {
        if (stopping) {
            loop->quit();
            return;
        }
        stopping = true;
        stop(seconds, [loop] { loop->quit(); });
    });
}

inline bool DemoHttpServer::matchesCacheTag(std::string_view value) {
    value = http::detail::trimOWS(value);
    if (value == "*")
        return true;

    bool matched = false;
    while (!value.empty()) {
        // 跳过列表中的空项与分隔逗号
        if (value.front() == ',') {
            value = http::detail::trimOWS(value.substr(1));
            continue;
        }
        // RFC 9110 §13.1.2：If-None-Match 使用弱比较，剥离可选的 "W/" 前缀后仅核对引号内字节
        if (value.substr(0, 2) == "W/")
            value.remove_prefix(2);
        if (value.empty() || value.front() != '"')
            return false;

        const auto end = value.find('"', 1);
        if (end == std::string_view::npos)
            return false;
        // 引号内的逗号属于 opaque-tag 内容而非列表分隔符，先截取完整引号串再校验合法 etagc 字节
        const auto tag = value.substr(0, end + 1);
        if (std::any_of(tag.begin() + 1, tag.end() - 1, [](unsigned char byte) {
                return byte <= 0x20 || byte == 0x7f;
            }))
            return false;
        matched = matched || tag == kCacheTag;
        value = http::detail::trimOWS(value.substr(end + 1));
        if (!value.empty() && value.front() != ',')
            return false;
    }
    return matched;
}

inline bool DemoHttpServer::isMediaType(std::string_view value) {
    using http::detail::isFieldName;
    using http::detail::trimOWS;

    // 1. 校验主类型 "type/subtype" 均为合法 RFC 9110 token
    const auto startParams = value.find(';');
    const auto mediaType = trimOWS(value.substr(0, startParams));
    const auto slash = mediaType.find('/');
    if (slash == std::string_view::npos || !isFieldName(mediaType.substr(0, slash)) ||
        !isFieldName(mediaType.substr(slash + 1)))
        return false;
    if (startParams == std::string_view::npos)
        return true;

    // 2. 逐段校验可选 "; name=value" 参数（支持 token 值与带转义字符的 quoted-string）
    auto params = value.substr(startParams);
    while (!params.empty()) {
        if (params.front() != ';')
            return false;
        params = trimOWS(params.substr(1));
        if (params.empty() || params.front() == ';')
            continue;
        const auto equals = params.find('=');
        if (equals == std::string_view::npos || !isFieldName(params.substr(0, equals)))
            return false;
        params.remove_prefix(equals + 1);
        if (!params.empty() && params.front() == '"') {
            std::size_t end = 1;
            while (end < params.size() && params[end] != '"')
                end += params[end] == '\\' && end + 1 < params.size() ? 2 : 1;
            if (end == params.size())
                return false;
            params.remove_prefix(end + 1);
        } else {
            const auto end = params.find_first_of("; \t");
            const auto parameter = params.substr(0, end);
            if (!isFieldName(parameter))
                return false;
            params.remove_prefix(parameter.size());
        }
        params = trimOWS(params);
    }
    return true;
}

} // namespace netlib::example

#endif // NETLIB_HTTP_SERVER_EXAMPLE_H
