#ifndef NETLIB_HTTPSERVER_H
#define NETLIB_HTTPSERVER_H

#include <any>
#include <exception>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "netlib/http/detail/headerFields.h"
#include "netlib/http/httpContext.h"
#include "netlib/http/httpResponse.h"
#include "netlib/log.h"
#include "netlib/noncopyable.h"
#include "netlib/tcpServer.h"

namespace netlib::http {

class HttpServer : private Noncopyable {
    /*
    ** HTTP/1.1 服务端：在 TcpServer 之上装配 HttpContext/HttpRequest/HttpResponse，将字节流转为请求-响应回调
    ** 每条连接在所属 I/O 线程独享一份存于 TcpConnection::context_ 的 HttpContext，实现无锁状态机解析与流水线处理
    ** 支持启动前配置精确路由（含 HEAD 自动复用 GET 与 405 Allow）、兜底回调、长短连接策略、400/500 容错与异步停机
    */
public:
    using HttpCallback = std::function<void(const HttpRequest&, HttpResponse*)>;

    HttpServer(EventLoop* loop, const InetAddress& listenAddr, const std::string& name,
               TcpServer::Option option = TcpServer::Option::kNoReusePort);

    // 基础信息查询系列（listenAddress() 查询实际绑定地址，支持端口 0 动态分配）
    EventLoop* getLoop() const { return server_.getLoop(); }
    const std::string& name() const { return server_.name(); }
    const std::string& ipPort() const { return server_.ipPort(); }
    InetAddress listenAddress() const { return server_.listenAddress(); }

    // 底层 Reactor 参数配置与启停控制系列（配置类接口仅允许在 start/stop 前于 baseLoop 线程调用）
    void setThreadNum(int numThreads) { server_.setThreadNum(numThreads); }
    void setThreadInitCallback(TcpServer::ThreadInitCallback cb) { server_.setThreadInitCallback(std::move(cb)); }
    void setWriteDrainTimeout(double seconds) { server_.setWriteDrainTimeout(seconds); }
    void setContextLimits(HttpContext::Limits limits);
    void start() { server_.start(); }
    void stop(TcpServer::StopCallback cb = {}) { server_.stop(std::move(cb)); }
    void stop(double maxWaitSeconds, TcpServer::StopCallback cb = {}) { server_.stop(maxWaitSeconds, std::move(cb)); }

    // 请求分发与轻量精确路由注册系列（启动后只读无锁查找；未命中路由时回落至 httpCallback_ 或默认 404）
    void setHttpCallback(HttpCallback cb);
    void addRoute(Method method, std::string path, HttpCallback cb);
    void get(std::string path, HttpCallback cb) { addRoute(Method::kGet, std::move(path), std::move(cb)); }
    void post(std::string path, HttpCallback cb) { addRoute(Method::kPost, std::move(path), std::move(cb)); }
    void head(std::string path, HttpCallback cb) { addRoute(Method::kHead, std::move(path), std::move(cb)); }
    void put(std::string path, HttpCallback cb) { addRoute(Method::kPut, std::move(path), std::move(cb)); }
    void del(std::string path, HttpCallback cb) { addRoute(Method::kDelete, std::move(path), std::move(cb)); }

private:
    using MethodRoutes = std::map<Method, HttpCallback>;

    static bool shouldClose(const HttpRequest& request);                         // 按版本与 Connection 列表判定默认长短连接
    static std::string allowedMethods(const MethodRoutes& methods);              // 按固定顺序生成 405 响应所需的 Allow 头值
    void dispatchRequest(const HttpRequest& request, HttpResponse* response) const; // 路由查找、HEAD 复用、405/404 与兜底分发
    void onConnection(const TcpConnectionPtr& conn);                             // 新连接上线时绑定专属 HttpContext 状态机
    void onMessage(const TcpConnectionPtr& conn, Buffer* buf, Timestamp receiveTime); // 循环拆解半包/流水线请求并处理 400 错误
    bool onRequest(const TcpConnectionPtr& conn, const HttpRequest& request) const;   // 执行业务回调（含 500 容错）并序列化发送，返回是否关连接

private:
    std::unordered_map<std::string, MethodRoutes> routes_; // 精确路径 -> 方法回调映射表（start 后只读，多线程零锁访问）
    HttpCallback httpCallback_;                            // 通用/未命中路由时的兜底回调（可选）
    HttpContext::Limits limits_;                           // 新建连接时传递给 HttpContext 的解析上限配置
    // 必须声明在最后：确保析构时最先销毁 TcpServer 并同步排空所有工作线程，再释放上述回调与路由配置
    TcpServer server_;
};

inline HttpServer::HttpServer(EventLoop* loop, const InetAddress& listenAddr, const std::string& name,
                             TcpServer::Option option)
    : server_(loop, listenAddr, name, option) {
    // 将底层连接上下线与可读字节流事件托管给 HttpServer 协议层回调
    server_.setConnectionCallback([this](const TcpConnectionPtr& conn) { onConnection(conn); });
    server_.setMessageCallback([this](const TcpConnectionPtr& conn, Buffer* buf, Timestamp receiveTime) {
        onMessage(conn, buf, receiveTime);
    });
}

inline void HttpServer::setContextLimits(HttpContext::Limits limits) {
    // 复用 TcpServer 的配置冻结检查，确保仅在 baseLoop 线程且 start/stop 前修改
    server_.checkConfigurable();
    limits_ = limits;
}

inline void HttpServer::setHttpCallback(HttpCallback cb) {
    server_.checkConfigurable();
    httpCallback_ = std::move(cb);
}

inline void HttpServer::addRoute(Method method, std::string path, HttpCallback cb) {
    server_.checkConfigurable();
    if (method == Method::kInvalid || path.empty() || path.front() != '/' || !cb)
        throw std::invalid_argument("HttpServer route requires a valid method, absolute path and callback");

    // 区分“覆盖已有路径”与“新建路径条目”：先构造完整的 MethodRoutes 再插入，
    // 避免分配失败时在 routes_ 中留下空条目导致后续误回 405
    const auto existing = routes_.find(path);
    if (existing != routes_.end()) {
        existing->second.insert_or_assign(method, std::move(cb));
    } else {
        MethodRoutes methods;
        methods.emplace(method, std::move(cb));
        routes_.emplace(std::move(path), std::move(methods));
    }
}

inline bool HttpServer::shouldClose(const HttpRequest& request) {
    // 按 RFC 9112 §9.3 解析逗号分隔的 Connection 选项列表（大小写无关）
    const auto& headers = request.headers();
    const auto connection = headers.find(std::string_view("Connection"));
    bool keepAlive = false;
    if (connection != headers.end()) {
        std::string_view options = connection->second;
        while (!options.empty()) {
            const auto comma = options.find(',');
            const auto token = detail::trimOWS(options.substr(0, comma));
            // 只要包含 close，无论 HTTP/1.0 还是 HTTP/1.1 一律在本轮响应后关闭连接
            if (detail::asciiCaseEqual(token, "close"))
                return true;
            keepAlive = keepAlive || detail::asciiCaseEqual(token, "keep-alive");
            if (comma == std::string_view::npos)
                break;
            options.remove_prefix(comma + 1);
        }
    }
    // HTTP/1.0 默认短连接（除非显式带 keep-alive）；HTTP/1.1 默认长连接
    return request.version() == Version::kHttp10 && !keepAlive;
}

inline std::string HttpServer::allowedMethods(const MethodRoutes& methods) {
    constexpr std::pair<Method, std::string_view> order[] = {
        {Method::kGet, "GET"}, {Method::kHead, "HEAD"}, {Method::kPost, "POST"},
        {Method::kPut, "PUT"}, {Method::kDelete, "DELETE"},
    };
    // 只要注册了 GET，dispatchRequest 会自动支持 HEAD 复用，因此 Allow 头同步宣告 HEAD
    const bool hasGet = methods.find(Method::kGet) != methods.end();
    std::string allow;
    for (const auto& entry : order) {
        if (methods.find(entry.first) != methods.end() || (entry.first == Method::kHead && hasGet)) {
            if (!allow.empty())
                allow += ", ";
            allow += entry.second;
        }
    }
    return allow;
}

inline void HttpServer::dispatchRequest(const HttpRequest& request, HttpResponse* response) const {
    const auto route = routes_.find(request.path());
    if (route == routes_.end()) {
        // 1. 路径未命中任何路由：有兜底回调则交由其处理（兼容纯 muduo 单回调模式），否则回默认 404
        if (httpCallback_)
            httpCallback_(request, response);
        else
            response->setStatusCode(StatusCode::k404NotFound);
        return;
    }

    // 2. 路径命中：优先找精确方法，HEAD 未显式注册时自动复用同路径 GET handler
    const auto& methods = route->second;
    auto handler = methods.find(request.method());
    if (handler == methods.end() && request.method() == Method::kHead)
        handler = methods.find(Method::kGet);
    if (handler != methods.end()) {
        handler->second(request, response);
    } else {
        // 3. 路径存在但方法不支持：按 RFC 9110 §15.5.6 返回 405 及 Allow 响应头
        response->setStatusCode(StatusCode::k405MethodNotAllowed);
        response->setHeader("Allow", allowedMethods(methods));
    }
}

inline void HttpServer::onConnection(const TcpConnectionPtr& conn) {
    // 仅在连接建立时绑定专属 HttpContext；断线后随 TcpConnection 析构自动释放
    if (conn->connected())
        conn->setContext(HttpContext(limits_));
}

inline void HttpServer::onMessage(const TcpConnectionPtr& conn, Buffer* buf, Timestamp receiveTime) {
    // 若连接已进入半关闭/断开态（如前一条响应已触发 shutdown），丢弃后续到达的残留字节，防止重复触发业务
    if (!conn->connected()) {
        buf->retrieveAll();
        return;
    }
    auto* context = std::any_cast<HttpContext>(conn->getMutableContext());
    NETLIB_ASSERT(context != nullptr);

    // 循环榨取同一接收缓冲内的所有完整请求，兼容 HTTP/1.1 流水线（pipelining）粘包场景
    while (buf->readableBytes() > 0 && conn->connected()) {
        if (!context->parseRequest(buf, receiveTime)) {
            // 1. 解析语法或上限违规：回 400 + Connection: close，丢弃脏缓冲并半关闭写端排空发送
            HttpResponse response(true);
            response.setStatusCode(StatusCode::k400BadRequest);
            Buffer output;
            response.appendToBuffer(&output);
            conn->send(&output);
            buf->retrieveAll();
            conn->shutdown();
            return;
        }
        if (!context->gotAll())
            break; // 2. 半包尚未收齐：剩余字节保留在 buf，等待下次可读事件继续拼装

        // 3. 整条请求就绪：分发业务并发送响应；若决定关闭则丢弃同包后续流水线字节并半关闭，否则复位状态机继续下一条
        if (onRequest(conn, context->request())) {
            buf->retrieveAll();
            conn->shutdown();
            return;
        }
        context->reset();
    }
}

inline bool HttpServer::onRequest(const TcpConnectionPtr& conn, const HttpRequest& request) const {
    HttpResponse response(shouldClose(request));
    // 捕获业务路由/兜底回调可能抛出的任意异常：回空 500 并强制关停当前连接，避免拖垮同线程其他正常连接
    try {
        dispatchRequest(request, &response);
    } catch (const std::exception& error) {
        NETLIB_LOG_ERROR << "HttpServer::onRequest [" << name() << "] " << error.what();
        response.reset(true);
        response.setStatusCode(StatusCode::k500InternalServerError);
    } catch (...) {
        NETLIB_LOG_ERROR << "HttpServer::onRequest [" << name() << "] unknown callback exception";
        response.reset(true);
        response.setStatusCode(StatusCode::k500InternalServerError);
    }

    // 兜底保护：若业务漏设状态码（仍为 kUnknown）或越界，清空半成品响应并改回 500，防止 appendToBuffer 断言中止进程
    const int code = static_cast<int>(response.statusCode());
    if (code < 100 || code > 599) {
        NETLIB_LOG_ERROR << "HttpServer::onRequest [" << name() << "] invalid response status " << code;
        response.reset(response.closeConnection());
        response.setStatusCode(StatusCode::k500InternalServerError);
    }

    // HEAD 请求透传 headOnly=true，保留 Content-Length 且不输出正文；由 TcpConnection::send 接管缓冲数据
    Buffer output;
    response.appendToBuffer(&output, request.method() == Method::kHead);
    conn->send(&output);
    return response.closeConnection();
}

} // namespace netlib::http

#endif // NETLIB_HTTPSERVER_H
