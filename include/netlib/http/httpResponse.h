#ifndef NETLIB_HTTPRESPONSE_H
#define NETLIB_HTTPRESPONSE_H

#include <charconv>
#include <cstddef>
#include <iterator>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "netlib/buffer.h"
#include "netlib/http/detail/headerFields.h"
#include "netlib/log.h"

namespace netlib::http {

enum class StatusCode {
    kUnknown = 0,
    k200Ok = 200,
    k201Created = 201,
    k204NoContent = 204,
    k301MovedPermanently = 301,
    k302Found = 302,
    k304NotModified = 304,
    k400BadRequest = 400,
    k403Forbidden = 403,
    k404NotFound = 404,
    k405MethodNotAllowed = 405,
    k500InternalServerError = 500,
    k502BadGateway = 502,
    k503ServiceUnavailable = 503,
};

class HttpResponse {
    /*
    ** HTTP/1.1 响应纯值对象：负责承载状态码、状态短语、响应头、二进制消息体并序列化到输出 Buffer
    ** 不持有任何底层句柄或锁，支持自由拷贝、移动与复用；Connection/Content-Length 由序列化阶段权威生成
    ** 响应头支持 setHeader 覆盖与 addHeader 保序多行追加（适配 Set-Cookie），并按 RFC 9112 兜底 HEAD/204/304 边界
    */
public:
    using StatusCode = netlib::http::StatusCode;
    using HeaderMap = std::multimap<std::string, std::string, detail::CaseInsensitiveLess>;

    explicit HttpResponse(bool close = false) : closeConnection_(close) {}

    // 状态码与状态短语读写系列（setStatusCode 同步刷新默认短语；setStatusMessage 拦截非法控制字符防响应拆分）
    static const char* defaultStatusMessage(StatusCode code);
    void setStatusCode(StatusCode code);
    StatusCode statusCode() const { return statusCode_; }
    bool setStatusMessage(std::string_view message);
    const std::string& statusMessage() const { return statusMessage_; }

    // 连接关闭标记读写系列（true 输出 Connection: close 并提示上层发完后关闭连接，false 输出 keep-alive）
    void setCloseConnection(bool close) { closeConnection_ = close; }
    bool closeConnection() const { return closeConnection_; }

    // 消息体读写系列（支持二进制载荷并保留内嵌 '\0'；单参数 const char* 重载按 C 字符串结尾）
    void setBody(std::string body) { body_ = std::move(body); }
    void setBody(const char* data, std::size_t len);
    void setBody(const char* body);
    void setBody(std::string_view body) { body_.assign(body); }
    void appendBody(const char* data, std::size_t len);
    void appendBody(std::string_view chunk) { appendBody(chunk.data(), chunk.size()); }
    const std::string& body() const { return body_; }

    // 响应头增删改查系列：拒绝受管传输头与非法字节；setHeader 覆盖同名头，addHeader 保序追加（如 Set-Cookie）
    bool setHeader(std::string_view field, std::string_view value);
    bool addHeader(std::string_view field, std::string_view value);
    bool setContentType(std::string_view contentType) { return setHeader("Content-Type", contentType); }
    std::size_t removeHeader(std::string_view field);
    std::string getHeader(std::string_view field) const;
    std::vector<std::string> getHeaders(std::string_view field) const;
    bool hasHeader(std::string_view field) const { return headers_.find(field) != headers_.end(); }
    const HeaderMap& headers() const { return headers_; }

    // 对象交换、复位与报文序列化系列（appendToBuffer 追加到输出缓冲末尾，headOnly=true 时保留长度但不发消息体）
    void swap(HttpResponse& that) noexcept;
    void reset(bool close = false);
    void appendToBuffer(Buffer* output, bool headOnly = false) const;

private:
    static bool isAllowedHeader(std::string_view field, std::string_view value); // 校验头名、头值合法性并拦截受管传输控制头

private:
    StatusCode statusCode_ = StatusCode::kUnknown; // HTTP 状态码（序列化前须设为 100..599 合法值）
    std::string statusMessage_;                    // 状态短语（默认随 statusCode_ 同步更新，可自定义覆盖）
    bool closeConnection_;                         // 本次响应后是否关闭底层 TCP 连接
    std::string body_;                             // 响应消息体（二进制安全，1xx/204/304 与 HEAD 序列化时不输出）
    HeaderMap headers_;                            // 大小写无关的多重响应头表（同名字段按插入顺序保留）
};

inline const char* HttpResponse::defaultStatusMessage(StatusCode code) {
    switch (code) {
    case StatusCode::k200Ok: return "OK";
    case StatusCode::k201Created: return "Created";
    case StatusCode::k204NoContent: return "No Content";
    case StatusCode::k301MovedPermanently: return "Moved Permanently";
    case StatusCode::k302Found: return "Found";
    case StatusCode::k304NotModified: return "Not Modified";
    case StatusCode::k400BadRequest: return "Bad Request";
    case StatusCode::k403Forbidden: return "Forbidden";
    case StatusCode::k404NotFound: return "Not Found";
    case StatusCode::k405MethodNotAllowed: return "Method Not Allowed";
    case StatusCode::k500InternalServerError: return "Internal Server Error";
    case StatusCode::k502BadGateway: return "Bad Gateway";
    case StatusCode::k503ServiceUnavailable: return "Service Unavailable";
    case StatusCode::kUnknown: return "";
    }
    return "";
}

inline void HttpResponse::setStatusCode(StatusCode code) {
    // 先刷新短语再改状态码：防止分配异常导致状态码与短语失配，同时避免残留旧状态码的自定义短语
    statusMessage_.assign(defaultStatusMessage(code));
    statusCode_ = code;
}

inline bool HttpResponse::setStatusMessage(std::string_view message) {
    // 拦截 CR/LF/NUL 等非法控制字节，防止向状态行注入伪造响应头
    if (detail::hasInvalidFieldByte(message))
        return false;
    statusMessage_.assign(message);
    return true;
}

inline void HttpResponse::setBody(const char* data, std::size_t len) {
    if (len == 0) {
        body_.clear();
        return;
    }
    NETLIB_ASSERT(data != nullptr);
    setBody(std::string_view(data, len));
}

inline void HttpResponse::setBody(const char* body) {
    NETLIB_ASSERT(body != nullptr);
    setBody(std::string_view(body));
}

inline void HttpResponse::appendBody(const char* data, std::size_t len) {
    if (len == 0)
        return;
    NETLIB_ASSERT(data != nullptr);
    body_.append(data, len);
}

inline bool HttpResponse::isAllowedHeader(std::string_view field, std::string_view value) {
    // 校验 RFC 9110 字段名与头值，并拒绝由 appendToBuffer 统一托管的定界/连接头，防止长连接帧错乱
    return detail::isFieldName(field) && !detail::hasInvalidFieldByte(value) &&
           !detail::asciiCaseEqual(field, "Connection") &&
           !detail::asciiCaseEqual(field, "Content-Length") &&
           !detail::asciiCaseEqual(field, "Transfer-Encoding");
}

inline bool HttpResponse::setHeader(std::string_view field, std::string_view value) {
    value = detail::trimOWS(value);
    if (!isAllowedHeader(field, value))
        return false;

    // 先在临时容器中分配新节点并拆出节点句柄：
    // 1. 若 field/value 指向即将删除的旧条目，提前拷贝避免悬空；
    // 2. 分配失败时原 headers_ 完好无损（强异常安全）；后续 insert 移交节点无二次分配
    HeaderMap replacement;
    auto node = replacement.extract(replacement.emplace(field, value));
    removeHeader(node.key());
    headers_.insert(std::move(node));
    return true;
}

inline bool HttpResponse::addHeader(std::string_view field, std::string_view value) {
    value = detail::trimOWS(value);
    if (!isAllowedHeader(field, value))
        return false;
    // multimap::emplace 在等价键上界插入，天然保持多行同名头（如 Set-Cookie）的添加顺序
    headers_.emplace(field, value);
    return true;
}

inline std::size_t HttpResponse::removeHeader(std::string_view field) {
    // C++17 的 multimap::erase 尚不支持透明 string_view 重载，通过 equal_range 零分配定位并整段擦除
    const auto range = headers_.equal_range(field);
    const auto count = static_cast<std::size_t>(std::distance(range.first, range.second));
    headers_.erase(range.first, range.second);
    return count;
}

inline std::string HttpResponse::getHeader(std::string_view field) const {
    // 使用 lower_bound 而非 find：multimap::find 允许返回任意等价条目，lower_bound 严格保证返回首条插入值
    const auto it = headers_.lower_bound(field);
    return it != headers_.end() && detail::asciiCaseEqual(it->first, field) ? it->second : std::string{};
}

inline std::vector<std::string> HttpResponse::getHeaders(std::string_view field) const {
    const auto range = headers_.equal_range(field);
    std::vector<std::string> values;
    for (auto it = range.first; it != range.second; ++it)
        values.push_back(it->second);
    return values;
}

inline void HttpResponse::swap(HttpResponse& that) noexcept {
    std::swap(statusCode_, that.statusCode_);
    statusMessage_.swap(that.statusMessage_);
    std::swap(closeConnection_, that.closeConnection_);
    body_.swap(that.body_);
    headers_.swap(that.headers_);
}

inline void HttpResponse::reset(bool close) {
    // 与默认空对象交换，一次性清空所有字段并按参数重置连接关闭标记
    HttpResponse empty(close);
    swap(empty);
}

inline void HttpResponse::appendToBuffer(Buffer* output, bool headOnly) const {
    NETLIB_ASSERT(output != nullptr);
    const int code = static_cast<int>(statusCode_);
    NETLIB_ASSERT(code >= 100 && code <= 599);

    const auto append = [output](std::string_view text) {
        output->append(text.data(), text.size());
    };
    // 用无 locale 依赖的 std::to_chars 格式化十进制整数（digits10 + 1 足够容纳任意位宽的无符号整数）
    const auto appendDecimal = [output](std::size_t number) {
        char digits[std::numeric_limits<std::size_t>::digits10 + 1];
        const auto result = std::to_chars(digits, digits + sizeof digits, number);
        NETLIB_ASSERT(result.ec == std::errc{});
        output->append(digits, static_cast<std::size_t>(result.ptr - digits));
    };

    // 1. 写入 HTTP/1.1 状态行与受管 Connection 头
    append("HTTP/1.1 ");
    appendDecimal(static_cast<std::size_t>(code));
    append(" ");
    append(statusMessage_);
    append("\r\n");
    append(closeConnection_ ? "Connection: close\r\n" : "Connection: keep-alive\r\n");

    // 2. 按 RFC 9112 §6.3 处理定界头：1xx/204/304 禁止携带消息体且不自动生成 Content-Length；
    //    其余状态（包括 HEAD 请求）始终输出精确的 Content-Length，确保客户端在长连接上准确断帧
    const bool statusForbidsBody = code < 200 || statusCode_ == StatusCode::k204NoContent ||
                                   statusCode_ == StatusCode::k304NotModified;
    if (!statusForbidsBody) {
        append("Content-Length: ");
        appendDecimal(body_.size());
        append("\r\n");
    }

    // 3. 逐条输出用户响应头与头体分隔空行
    for (const auto& header : headers_) {
        append(header.first);
        append(": ");
        append(header.second);
        append("\r\n");
    }
    append("\r\n");

    // 4. 仅在允许消息体且非 HEAD 请求时追加二进制正文，避免多发字节污染长连接后续帧
    if (!headOnly && !statusForbidsBody && !body_.empty())
        output->append(body_);
}

} // namespace netlib::http

#endif // NETLIB_HTTPRESPONSE_H
