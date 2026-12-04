#ifndef NETLIB_HTTPREQUEST_H
#define NETLIB_HTTPREQUEST_H

#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include "netlib/log.h"
#include "netlib/timestamp.h"

namespace netlib::http {

enum class Method { kInvalid, kGet, kPost, kHead, kPut, kDelete };
enum class Version { kUnknown, kHttp10, kHttp11 };

namespace detail {

inline unsigned char asciiLower(unsigned char byte) {
    return byte >= 'A' && byte <= 'Z'
        ? static_cast<unsigned char>(byte + ('a' - 'A')) : byte;
}

// ASCII 大小写无关透明比较器：支持直接用 std::string_view 查找 HeaderMap，零临时 string 分配
struct CaseInsensitiveLess {
    using is_transparent = void;

    bool operator()(std::string_view left, std::string_view right) const {
        return std::lexicographical_compare(left.begin(), left.end(), right.begin(), right.end(),
            [](unsigned char a, unsigned char b) { return asciiLower(a) < asciiLower(b); });
    }
};

} // namespace detail

class HttpRequest {
    /*
    ** HTTP 请求纯值对象：承载解析后的请求方法、协议版本、路径、查询串、头字段字典与消息体
    ** 不持有任何底层句柄或锁，支持自由拷贝、移动以及通过 reset()/swap() 在 Keep-Alive 长连接上复用
    ** 头字段遵循 RFC 9110：键名大小写无关、校验合法 token、裁剪首尾空白，并按规范自动拼接同名请求头
    */
public:
    using Method = netlib::http::Method;
    using Version = netlib::http::Version;
    using HeaderMap = std::map<std::string, std::string, detail::CaseInsensitiveLess>;

    // 请求方法读写与转字符串系列（方法名严格区分大小写，非法文本会将方法置回 kInvalid 并返回 false）
    bool setMethod(const char* start, const char* end);
    bool setMethod(std::string_view text);
    Method method() const { return method_; }
    const char* methodString() const;

    // 协议版本读写与转字符串系列（区分 HTTP/1.0 与 HTTP/1.1，供上层决定默认长短连接策略）
    void setVersion(Version version) { version_ = version; }
    Version version() const { return version_; }
    const char* versionString() const;

    // 请求路径、查询参数与接收时间戳读写系列（setQuery 会自动剥离至多一个前导 '?' 分隔符）
    void setPath(const char* start, const char* end);
    void setPath(std::string_view path) { path_.assign(path); }
    const std::string& path() const { return path_; }
    void setQuery(const char* start, const char* end);
    void setQuery(std::string_view query);
    const std::string& query() const { return query_; }
    void setReceiveTime(Timestamp time) { receiveTime_ = time; }
    Timestamp receiveTime() const { return receiveTime_; }

    // 消息体读写系列（支持二进制载荷并保留内嵌 '\0'；单参数 const char* 重载按 C 字符串结尾）
    void setBody(std::string body) { body_ = std::move(body); }
    void setBody(const char* data, std::size_t len);
    void setBody(const char* body);
    void setBody(std::string_view body) { body_.assign(body); }
    void appendBody(const char* data, std::size_t len);
    void appendBody(std::string_view chunk) { appendBody(chunk.data(), chunk.size()); }
    const std::string& body() const { return body_; }

    // 请求头增查系列：校验字段名与值合法性，支持大小写无关查找；同名字段自动用 ", "（Cookie 用 "; "）拼接
    bool addHeader(std::string_view field, std::string_view value);
    bool addHeader(const char* start, const char* colon, const char* end);
    std::string getHeader(std::string_view field) const;
    bool hasHeader(std::string_view field) const { return headers_.find(field) != headers_.end(); }
    const HeaderMap& headers() const { return headers_; }

    // 对象交换与状态复位系列（供长连接处理完一轮请求后清空复用）
    void swap(HttpRequest& that) noexcept;
    void reset();

private:
    static std::string_view viewFromRange(const char* start, const char* end); // 校验指针区间并构造视图
    static bool isTokenChar(unsigned char byte);                               // 校验 RFC 9110 字段名合法字符
    static std::string_view trimOWS(std::string_view value);                   // 剥离头值首尾空格与 Tab

private:
    Method method_ = Method::kInvalid;    // 请求方法（默认非法态）
    Version version_ = Version::kUnknown; // HTTP 协议版本（默认未知态）
    std::string path_;                    // 请求路径（不含 '?' 及查询参数，供路由匹配）
    std::string query_;                   // 查询参数串（不含前导 '?' 分隔符）
    Timestamp receiveTime_;               // 请求首包/完成接收时间戳
    std::string body_;                    // 请求消息体（二进制安全）
    HeaderMap headers_;                   // 大小写无关的请求头键值表（保留首次插入时的键名拼写）
};

inline std::string_view HttpRequest::viewFromRange(const char* start, const char* end) {
    const std::less<const char*> less;
    NETLIB_ASSERT(!less(end, start));
    if (start == end)
        return {};
    NETLIB_ASSERT(start != nullptr && end != nullptr);
    return {start, static_cast<std::size_t>(end - start)};
}

inline bool HttpRequest::setMethod(const char* start, const char* end) {
    return setMethod(viewFromRange(start, end));
}

inline bool HttpRequest::setMethod(std::string_view text) {
    // 按 RFC 9110 严格匹配全大写方法名；未命中时一律回退为 kInvalid 防止残留旧方法
    if (text == "GET")
        method_ = Method::kGet;
    else if (text == "POST")
        method_ = Method::kPost;
    else if (text == "HEAD")
        method_ = Method::kHead;
    else if (text == "PUT")
        method_ = Method::kPut;
    else if (text == "DELETE")
        method_ = Method::kDelete;
    else
        method_ = Method::kInvalid;
    return method_ != Method::kInvalid;
}

inline const char* HttpRequest::methodString() const {
    switch (method_) {
    case Method::kGet: return "GET";
    case Method::kPost: return "POST";
    case Method::kHead: return "HEAD";
    case Method::kPut: return "PUT";
    case Method::kDelete: return "DELETE";
    case Method::kInvalid: return "INVALID";
    }
    return "INVALID";
}

inline const char* HttpRequest::versionString() const {
    switch (version_) {
    case Version::kHttp10: return "HTTP/1.0";
    case Version::kHttp11: return "HTTP/1.1";
    case Version::kUnknown: return "UNKNOWN";
    }
    return "UNKNOWN";
}

inline void HttpRequest::setPath(const char* start, const char* end) {
    setPath(viewFromRange(start, end));
}

inline void HttpRequest::setQuery(const char* start, const char* end) {
    setQuery(viewFromRange(start, end));
}

inline void HttpRequest::setQuery(std::string_view query) {
    // 剥离 URL 切分时可能附带的首个 '?' 分隔符，保留参数内容本身可能含有的 '?'
    if (!query.empty() && query.front() == '?')
        query.remove_prefix(1);
    query_.assign(query);
}

inline void HttpRequest::setBody(const char* data, std::size_t len) {
    if (len == 0) {
        body_.clear();
        return;
    }
    NETLIB_ASSERT(data != nullptr);
    setBody(std::string_view(data, len));
}

inline void HttpRequest::setBody(const char* body) {
    NETLIB_ASSERT(body != nullptr);
    setBody(std::string_view(body));
}

inline void HttpRequest::appendBody(const char* data, std::size_t len) {
    if (len == 0)
        return;
    NETLIB_ASSERT(data != nullptr);
    body_.append(data, len);
}

inline bool HttpRequest::isTokenChar(unsigned char byte) {
    const unsigned char lower = detail::asciiLower(byte);
    return (lower >= 'a' && lower <= 'z') || (byte >= '0' && byte <= '9') ||
           std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(byte)) != std::string_view::npos;
}

inline std::string_view HttpRequest::trimOWS(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
        value.remove_suffix(1);
    return value;
}

inline bool HttpRequest::addHeader(std::string_view field, std::string_view value) {
    // 第一关：字段名必须非空且全为合法 token 字符（拦截 "Host : a" 等冒号前带空格的走私畸形头）
    if (field.empty() || !std::all_of(field.begin(), field.end(), isTokenChar))
        return false;

    // 第二关：剥离首尾空格与 Tab 后，拒绝内嵌 NUL/CR/LF 或其他控制字符（保留内部 Tab 与 UTF-8/obs-text）
    value = trimOWS(value);
    if (std::any_of(value.begin(), value.end(), [](unsigned char byte) {
            return (byte < 0x20 && byte != '\t') || byte == 0x7f;
        }))
        return false;

    // 第三关：写入或按 RFC 9110 §5.3 合并同名请求头
    const auto existing = headers_.find(field);
    if (existing == headers_.end()) {
        // 1. 首次出现的字段名：直接插入并保留首次拼写大小写
        headers_.emplace(field, value);
    } else {
        // 2. 已存在同名字段：Cookie 例外用 "; " 拼接，其余字段统一用 ", " 拼接
        const detail::CaseInsensitiveLess less;
        const bool isCookie = !less(field, "Cookie") && !less("Cookie", field);
        std::string suffix = isCookie ? "; " : ", ";
        // value 可能正指向 existing->second 自身内存，先拼好独立 suffix 再追加，防扩容悬空
        suffix.append(value);
        existing->second.append(suffix);
    }
    return true;
}

inline bool HttpRequest::addHeader(const char* start, const char* colon, const char* end) {
    const std::less<const char*> less;
    NETLIB_ASSERT(start != nullptr && colon != nullptr && end != nullptr &&
                  !less(colon, start) && less(colon, end));
    if (*colon != ':')
        return false;
    return addHeader(viewFromRange(start, colon), viewFromRange(colon + 1, end));
}

inline std::string HttpRequest::getHeader(std::string_view field) const {
    const auto it = headers_.find(field);
    return it != headers_.end() ? it->second : std::string{};
}

inline void HttpRequest::swap(HttpRequest& that) noexcept {
    std::swap(method_, that.method_);
    std::swap(version_, that.version_);
    path_.swap(that.path_);
    query_.swap(that.query_);
    receiveTime_.swap(that.receiveTime_);
    body_.swap(that.body_);
    headers_.swap(that.headers_);
}

inline void HttpRequest::reset() {
    // 与默认空对象交换，一次性回收各字段旧状态供下一轮请求复用
    HttpRequest empty;
    swap(empty);
}

} // namespace netlib::http

#endif // NETLIB_HTTPREQUEST_H
