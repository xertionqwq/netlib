#ifndef NETLIB_HTTPCONTEXT_H
#define NETLIB_HTTPCONTEXT_H

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <string_view>
#include <system_error>

#include "netlib/buffer.h"
#include "netlib/http/httpRequest.h"
#include "netlib/log.h"
#include "netlib/timestamp.h"

namespace netlib::http {

enum class ParseState { kExpectRequestLine, kExpectHeaders, kExpectBody, kGotAll };

class HttpContext {
    /*
    ** HTTP/1.0 与 HTTP/1.1 请求增量解析状态机：专治 TCP 流式传输下的半包等待与流水线粘包切分
    ** 纯值语义（支持直接存入 TcpConnection::context_ 的 std::any），与所属连接的单线程事件回调同生命周期
    ** 依次推进“请求行 -> 头字段 -> 空行定界 -> 定长消息体”，内置单行长度、头行数与消息体上限保护
    */
public:
    using ParseState = netlib::http::ParseState;

    struct Limits {
        std::size_t maxLineSize = 8192;              // 单行最大字节数（不含结尾 "\r\n"）
        std::size_t maxHeaderCount = 128;            // 单条请求允许的最大非空头字段行数
        std::size_t maxBodySize = 64 * 1024 * 1024;  // 允许的最大 Content-Length 字节数（0 表示禁止非空消息体）
    };

    HttpContext() = default;
    explicit HttpContext(Limits limits) : limits_(limits) {}

    // 增量解析核心入口：返回 false 表示语法或限制违规（需回 400 并关闭流）；
    // 返回 true 表示当前已收数据合法，再由 gotAll() 区分“整条请求已就绪”还是“半包待续传”
    bool parseRequest(Buffer* buf, Timestamp receiveTime);

    // 解析进度查询、请求结果访问与状态机复位系列（reset 保留构造时配置的 Limits，供长连接下一单复用）
    bool gotAll() const { return !failed_ && state_ == ParseState::kGotAll; }
    ParseState state() const { return state_; }
    const HttpRequest& request() const { return request_; }
    HttpRequest& request() { return request_; }
    void reset();

private:
    bool parseRequestLine(std::string_view line);           // 切分并校验 "METHOD SP TARGET SP HTTP/1.x"
    bool parseHeader(const char* start, const char* end);   // 解析单行头字段并拦截重复 Host 头
    bool finishHeaders();                                   // 撞见空行后校验 Host/Transfer-Encoding/Content-Length
    bool rejectRequest() {                                  // 闩锁错误状态并返回失败
        failed_ = true;
        return false;
    }

private:
    Limits limits_;                                     // 单行、头数量与消息体保护上限（reset 时保留）
    HttpRequest request_;                               // 当前正在装配的结构化请求对象
    ParseState state_ = ParseState::kExpectRequestLine; // 当前状态机所处阶段
    std::size_t headerCount_ = 0;                       // 当前请求已接收的非空头字段行数
    std::size_t remainingBody_ = 0;                     // 定长消息体尚待从 Buffer 读取的剩余字节数
    bool sawHost_ = false;                              // 当前请求是否已出现过 Host 头（防重复 Host 走私）
    bool failed_ = false;                               // 错误闩锁：一旦置位，reset() 前所有后续调用均拒绝
};

inline bool HttpContext::parseRequest(Buffer* buf, Timestamp receiveTime) {
    NETLIB_ASSERT(buf != nullptr);
    if (failed_)
        return false;

    // 阶段一：按 "\r\n" 逐行推进请求行与请求头解析
    while (state_ == ParseState::kExpectRequestLine || state_ == ParseState::kExpectHeaders) {
        const char* const start = buf->peek();
        const char* const crlf = buf->findCRLF();
        if (!crlf) {
            // 尚未收齐完整一行：多留 1 字节给末尾可能待配对 LF 的孤立 CR，同时用减法避免 maxLineSize + 1 溢出；
            // 若未完结行已超限则当场拒绝，无需傻等对端发来 "\r\n"
            const std::size_t readable = buf->readableBytes();
            if (readable != 0 && readable - 1 > limits_.maxLineSize)
                return rejectRequest();
            return true;
        }

        const auto lineSize = static_cast<std::size_t>(crlf - start);
        if (lineSize > limits_.maxLineSize)
            return rejectRequest();

        if (state_ == ParseState::kExpectRequestLine) {
            // 1. 起始行分支：解析方法/路径/版本，并以起始行收齐时刻作为本条请求的接收时间戳
            if (!parseRequestLine(std::string_view(start, lineSize)))
                return rejectRequest();
            request_.setReceiveTime(receiveTime);
            state_ = ParseState::kExpectHeaders;
        } else if (lineSize == 0) {
            // 2. 空行分支：请求头全部收齐，先划掉空行再核定消息体长度，随后跳出行循环
            buf->retrieveUntil(crlf + 2);
            if (!finishHeaders())
                return rejectRequest();
            break;
        } else if (!parseHeader(start, crlf)) {
            // 3. 普通头字段行分支：校验失败则闩锁报错
            return rejectRequest();
        }
        // 划掉刚解析成功的起始行或普通头字段行（含结尾 "\r\n"），继续看下一行
        buf->retrieveUntil(crlf + 2);
    }

    // 阶段二：按 Content-Length 剩余字节数增量搬运消息体（不找 CRLF，也不多吃下一条流水线请求的字节）
    if (state_ == ParseState::kExpectBody) {
        const std::size_t take = std::min(buf->readableBytes(), remainingBody_);
        if (take > 0) {
            request_.appendBody(buf->peek(), take);
            buf->retrieve(take);
            remainingBody_ -= take;
        }
        if (remainingBody_ == 0)
            state_ = ParseState::kGotAll;
    }
    return true;
}

inline bool HttpContext::parseRequestLine(std::string_view line) {
    // 严格按单个 ASCII 空格切出三段：METHOD SP TARGET SP VERSION
    const auto methodEnd = line.find(' ');
    if (methodEnd == std::string_view::npos)
        return false;
    const auto targetEnd = line.find(' ', methodEnd + 1);
    if (targetEnd == std::string_view::npos || targetEnd == methodEnd + 1)
        return false;

    // 校验请求目标须以 '/' 开头，且不含空格、控制字符或内嵌 NUL
    const auto target = line.substr(methodEnd + 1, targetEnd - methodEnd - 1);
    if (target.front() != '/' || std::any_of(target.begin(), target.end(), [](unsigned char byte) {
            return byte <= 0x20 || byte == 0x7f;
        }))
        return false;

    const auto version = line.substr(targetEnd + 1);
    if (version != "HTTP/1.1" && version != "HTTP/1.0")
        return false;
    if (!request_.setMethod(line.substr(0, methodEnd)))
        return false;

    const auto query = target.find('?');
    request_.setPath(target.substr(0, query));
    // 连同首个 '?' 分隔符一并交给 setQuery() 剥离，避免把查询内容本身开头的第二个 '?' 误剥掉
    request_.setQuery(query == std::string_view::npos ? std::string_view{} : target.substr(query));
    request_.setVersion(version == "HTTP/1.1" ? Version::kHttp11 : Version::kHttp10);
    return true;
}

inline bool HttpContext::parseHeader(const char* start, const char* end) {
    if (headerCount_ >= limits_.maxHeaderCount)
        return false;
    const char* const colon = std::find(start, end, ':');
    if (colon == end)
        return false;

    // RFC 9112 §3.2：无论 HTTP/1.0 还是 HTTP/1.1，出现多个 Host 头一律视为非法请求
    const std::string_view field(start, static_cast<std::size_t>(colon - start));
    const detail::CaseInsensitiveLess less;
    const bool isHost = !less(field, "Host") && !less("Host", field);
    if ((isHost && sawHost_) || !request_.addHeader(start, colon, end))
        return false;
    sawHost_ = sawHost_ || isHost;
    ++headerCount_;
    return true;
}

inline bool HttpContext::finishHeaders() {
    const auto& headers = request_.headers();
    // 1. HTTP/1.1 强制要求携带单个非空 Host 头；HTTP/1.0 允许缺省
    if (request_.version() == Version::kHttp11) {
        const auto host = headers.find(std::string_view("Host"));
        if (!sawHost_ || host == headers.end() || host->second.empty())
            return false;
    }
    // 2. 当前不支持分块传输编码，显式拒绝 Transfer-Encoding 防止被误当成空消息体造成请求走私
    if (request_.hasHeader("Transfer-Encoding"))
        return false;

    // 3. 解析可选的定长 Content-Length（不提前按声明值 reserve 内存，防止伪造超大长度引发 OOM）
    std::size_t bodyLength = 0;
    const auto length = headers.find(std::string_view("Content-Length"));
    if (length != headers.end()) {
        const auto& value = length->second;
        const char* const end = value.data() + value.size();
        const auto result = std::from_chars(value.data(), end, bodyLength);
        // 要求整个头值为合法非负十进制整数，同时天然拦截重复 Content-Length 拼接出的 "5, 5"
        if (result.ec != std::errc{} || result.ptr != end || bodyLength > limits_.maxBodySize)
            return false;
    }

    remainingBody_ = bodyLength;
    state_ = bodyLength == 0 ? ParseState::kGotAll : ParseState::kExpectBody;
    return true;
}

inline void HttpContext::reset() {
    request_.reset();
    state_ = ParseState::kExpectRequestLine;
    headerCount_ = 0;
    remainingBody_ = 0;
    sawHost_ = false;
    failed_ = false;
}

} // namespace netlib::http

#endif // NETLIB_HTTPCONTEXT_H
