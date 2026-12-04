#include "netlib/http/httpContext.h"

#include <any>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using netlib::Buffer;
using netlib::Timestamp;
using netlib::http::HttpContext;
using netlib::http::HttpRequest;
using netlib::http::Method;
using netlib::http::ParseState;
using netlib::http::Version;
using namespace std::string_view_literals;

static_assert(std::is_same_v<ParseState, HttpContext::ParseState>);

bool parseHttpInPeer(std::any& context, Buffer* input, Timestamp time);

static void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}

template <typename Callback>
static void expectAbort(Callback callback, const char* message) {
    const pid_t child = ::fork();
    check(child >= 0, "fork failed");
    if (child == 0) {
        const rlimit limit{0, 0};
        if (::setrlimit(RLIMIT_CORE, &limit) != 0 ||
            std::freopen("/dev/null", "w", stderr) == nullptr)
            ::_exit(2);
        callback();
        ::_exit(0);
    }
    int status = 0;
    pid_t waited;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    check(waited == child, "waitpid failed");
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, message);
}

static std::string_view readable(const Buffer& input) {
    return {input.peek(), input.readableBytes()};
}

static void test_complete_requests() {
    HttpContext context;
    Buffer input;
    check(context.state() == ParseState::kExpectRequestLine && !context.gotAll(), "wrong initial state");
    check(context.parseRequest(&input, Timestamp(1)) && !context.gotAll(), "empty input should suspend parsing");

    input.append("GET /search?name=a%20b&n=2 HTTP/1.1\r\nHoSt: example.org\r\nX-Trace: ok\r\n\r\n");
    check(context.parseRequest(&input, Timestamp(2)) && context.gotAll() &&
          context.state() == ParseState::kGotAll && input.readableBytes() == 0, "complete GET did not finish");
    const HttpContext& parsed = context;
    check(parsed.request().method() == Method::kGet && parsed.request().version() == Version::kHttp11 &&
          parsed.request().path() == "/search" && parsed.request().query() == "name=a%20b&n=2" &&
          parsed.request().getHeader("host") == "example.org" && parsed.request().getHeader("x-trace") == "ok" &&
          parsed.request().body().empty() && parsed.request().receiveTime() == Timestamp(2), "GET fields changed");

    context.reset();
    input.append("GET /legacy HTTP/1.0\r\n\r\n");
    check(context.parseRequest(&input, Timestamp(3)) && context.gotAll() &&
          context.request().version() == Version::kHttp10 && context.request().path() == "/legacy" &&
          !context.request().hasHeader("Host") && context.request().query().empty(), "HTTP/1.0 GET required Host");

    context.reset();
    input.append("POST /submit HTTP/1.1\r\nHost: localhost\r\nContent-Length:\t 0 \t\r\n\r\n");
    check(context.parseRequest(&input, Timestamp(4)) && context.gotAll() && context.request().body().empty(),
          "explicit zero length required a body");
}

static void test_bytewise_input_in_any() {
    const std::string head = "POST /upload??raw HTTP/1.1\r\nHost: example.org\r\nContent-Length: 0005\r\n\r\n";
    const std::string_view body = "a\0\r\nz"sv;
    const std::string wire = head + std::string(body);
    const std::size_t lineSize = head.find("\r\n") + 2;
    std::any storage = HttpContext{};
    auto* context = std::any_cast<HttpContext>(&storage);
    check(context != nullptr, "HttpContext could not be stored in std::any");
    Buffer input(0);

    for (std::size_t i = 0; i < wire.size(); ++i) {
        input.append(wire.data() + i, 1);
        const Timestamp time(1000 + static_cast<std::int64_t>(i));
        const bool ok = i % 2 == 0 ? context->parseRequest(&input, time) : parseHttpInPeer(storage, &input, time);
        check(ok && context->gotAll() == (i + 1 == wire.size()), "bytewise parse completed at the wrong time");
        if (i + 1 < lineSize) {
            check(context->state() == ParseState::kExpectRequestLine && input.readableBytes() == i + 1 &&
                  !context->request().receiveTime().valid(), "partial request line was consumed or timestamped");
        } else {
            check(context->request().receiveTime() == Timestamp(1000 + static_cast<std::int64_t>(lineSize - 1)),
                  "request line completion timestamp was overwritten");
        }
        if (i + 1 >= head.size() && i + 1 < wire.size()) {
            check(context->state() == ParseState::kExpectBody && input.readableBytes() == 0 &&
                  context->request().body() == body.substr(0, i + 1 - head.size()), "partial body was not consumed");
        }
    }
    check(input.readableBytes() == 0 && context->request().method() == Method::kPost &&
          context->request().path() == "/upload" && context->request().query() == "?raw" &&
          context->request().body() == body, "bytewise POST changed request bytes");
}

static void test_pipelining() {
    const std::string first = "POST /one HTTP/1.1\r\nHost: first\r\nContent-Length: 4\r\n\r\n";
    const std::string_view body = "\r\n\0A"sv;
    const std::string second = "GET /two?q=next HTTP/1.1\r\nHost: second\r\n\r\n";
    HttpContext context;
    Buffer input;
    input.append(first + std::string(body) + second);
    check(context.parseRequest(&input, Timestamp(1)) && context.gotAll() && context.request().body() == body,
          "first pipelined request did not consume exactly its body");
    check(readable(input) == second, "first pipelined request consumed bytes of the second");
    check(context.parseRequest(&input, Timestamp(2)) && readable(input) == second &&
          context.request().receiveTime() == Timestamp(1), "completed context changed on a repeated call");

    context.reset();
    check(context.state() == ParseState::kExpectRequestLine && !context.gotAll() &&
          context.request().body().empty() && context.request().headers().empty(), "reset kept old request fields");
    check(context.parseRequest(&input, Timestamp(3)) && context.gotAll() && input.readableBytes() == 0 &&
          context.request().method() == Method::kGet && context.request().path() == "/two" &&
          context.request().query() == "q=next" && context.request().getHeader("Host") == "second" &&
          context.request().body().empty() && context.request().receiveTime() == Timestamp(3),
          "reset context did not parse the next pipelined request");
}

static void test_body_copy_and_allocation() {
    HttpContext context;
    Buffer input;
    const auto emptyCapacity = context.request().body().capacity();
    input.append("POST / HTTP/1.0\r\nContent-Length: 67108864\r\n\r\n");
    check(context.parseRequest(&input, Timestamp(1)) && context.state() == ParseState::kExpectBody &&
          context.request().body().empty() && context.request().body().capacity() == emptyCapacity,
          "declared body length caused an allocation before bytes arrived");

    context.reset();
    input.append("POST / HTTP/1.0\r\nContent-Length: 3\r\n\r\na");
    check(context.parseRequest(&input, Timestamp(2)) && context.request().body() == "a" && !context.gotAll(),
          "partial body was not available for copying");
    HttpContext copy = context;
    input.append("bc");
    check(copy.parseRequest(&input, Timestamp(3)) && copy.gotAll() && copy.request().body() == "abc" &&
          context.request().body() == "a" && !context.gotAll(), "copy did not preserve independent parse state");
    input.append("de");
    check(context.parseRequest(&input, Timestamp(4)) && context.gotAll() && context.request().body() == "ade",
          "original context could not finish after copying");
}

static void check_rejected(HttpContext& context, Buffer& input, const char* message) {
    check(!context.parseRequest(&input, Timestamp(1)) && !context.gotAll(), message);
    constexpr auto recovery = "GET / HTTP/1.0\r\n\r\n"sv;
    Buffer fresh;
    fresh.append(recovery.data(), recovery.size());
    check(!context.parseRequest(&fresh, Timestamp(2)) && !context.gotAll() && readable(fresh) == recovery,
          "a parse error was not latched or consumed more bytes");
    context.reset();
    check(context.parseRequest(&fresh, Timestamp(3)) && context.gotAll() && fresh.readableBytes() == 0,
          "reset did not recover from a parse error");
}

static void test_invalid_request_lines() {
    constexpr std::string_view invalid[] = {
        "get / HTTP/1.0\r\n", "PATCH / HTTP/1.0\r\n", "GET relative HTTP/1.0\r\n", "GET /a b HTTP/1.0\r\n",
        "GET /a\0b HTTP/1.0\r\n"sv, "GET /a\tb HTTP/1.0\r\n", "GET /a\x1fX HTTP/1.0\r\n", "GET /a\x7fX HTTP/1.0\r\n",
        "GET  HTTP/1.0\r\n", "GET /  HTTP/1.0\r\n", "GET\t/ HTTP/1.0\r\n", "GET / HTTP/1.0 \r\n",
        "GET / HTTP/2.0\r\n", "GET / http/1.1\r\n", "GET /\r\n", "\r\n",
    };
    for (auto line : invalid) {
        HttpContext context;
        Buffer input;
        input.append(line.data(), line.size());
        check_rejected(context, input, "invalid request line was accepted");
        check(readable(input) == line, "invalid request line was consumed");
    }
}

static void test_invalid_headers() {
    constexpr std::string_view invalid[] = {
        "GET / HTTP/1.1\r\n\r\n",
        "GET / HTTP/1.1\r\nHost: \t \r\n\r\n",
        "GET / HTTP/1.1\r\nHost: a\r\nhOSt: a\r\n\r\n",
        "GET / HTTP/1.0\r\nHOST: a\r\nHost: b\r\n\r\n",
        "GET / HTTP/1.0\r\nMissing-Colon\r\n\r\n",
        "GET / HTTP/1.0\r\nHost : a\r\n\r\n",
        "GET / HTTP/1.0\r\nX-Value: a\0b\r\n\r\n"sv,
        "POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n",
        "POST / HTTP/1.0\r\nTransfer-Encoding:\r\nContent-Length: 0\r\n\r\n",
        "POST / HTTP/1.0\r\nContent-Length: 5\r\ncontent-length: 5\r\n\r\n",
        "POST / HTTP/1.0\r\nContent-Length: 5\r\nContent-Length: 10\r\n\r\n",
    };
    for (auto wire : invalid) {
        HttpContext context;
        Buffer input;
        input.append(wire.data(), wire.size());
        check_rejected(context, input, "invalid header block was accepted");
    }
    const std::string badLengths[] = {
        "", "-1", "+1", "1 2", "1\t2", "1x", "5, 5", "0x1",
        std::to_string(std::numeric_limits<std::size_t>::max()) + "0",
    };
    for (const auto& length : badLengths) {
        HttpContext context;
        Buffer input;
        input.append("POST / HTTP/1.0\r\nContent-Length: " + length + "\r\n\r\n");
        check_rejected(context, input, "invalid Content-Length was accepted");
    }
}

static void test_line_limits() {
    const std::string requestLine = "GET / HTTP/1.0";
    const std::size_t limit = requestLine.size();
    const std::string header = "X-A: " + std::string(limit - 5, 'a');
    HttpContext context({limit, 1, 0});
    Buffer input;
    input.append(requestLine + "\r");
    check(context.parseRequest(&input, Timestamp(1)) && !context.gotAll() && readable(input) == requestLine + "\r",
          "request line at the limit lost its trailing CR");
    input.append("\n" + header + "\r");
    check(context.parseRequest(&input, Timestamp(2)) && context.state() == ParseState::kExpectHeaders &&
          readable(input) == header + "\r", "header line at the limit lost its trailing CR");
    input.append("\n\r\n");
    check(context.parseRequest(&input, Timestamp(3)) && context.gotAll() &&
          context.request().getHeader("X-A") == std::string(limit - 5, 'a'), "maximum-length lines were rejected");

    context.reset();
    input.append("GET /x HTTP/1.0\r\n");
    check_rejected(context, input, "complete oversized request line was accepted after reset");
    context.reset();
    input.retrieveAll();
    input.append("GET /x HTTP/1.0\r");
    check_rejected(context, input, "unfinished oversized request line was accepted");

    for (std::string_view suffix : {"\r\n"sv, "\r"sv}) {
        context.reset();
        input.retrieveAll();
        input.append(requestLine + "\r\n" + header + "b" + std::string(suffix));
        check_rejected(context, input, "oversized header line was accepted");
    }

    HttpContext unlimited({std::numeric_limits<std::size_t>::max(), 0, 0});
    input.retrieveAll();
    input.append("GET /");
    check(unlimited.parseRequest(&input, Timestamp(3)) && !unlimited.gotAll(), "line limit overflowed");
}

static void test_header_and_body_limits() {
    HttpContext oneLine({8192, 1, 3});
    Buffer input;
    input.append("POST / HTTP/1.0\r\nContent-Length: 3\r\n\r\nabc");
    check(oneLine.parseRequest(&input, Timestamp(1)) && oneLine.gotAll() && oneLine.request().body() == "abc",
          "request at the configured header and body limits was rejected");

    oneLine.reset();
    input.append("GET / HTTP/1.0\r\nX-A: a\r\nx-a: b\r\n\r\n");
    check_rejected(oneLine, input, "repeated header line bypassed the header count limit");
    oneLine.reset();
    input.retrieveAll();
    input.append("POST / HTTP/1.0\r\nContent-Length: 4\r\n\r\n");
    check_rejected(oneLine, input, "body exceeded the configured length limit");

    HttpContext noBody({8192, 1, 0});
    input.append("POST / HTTP/1.0\r\nContent-Length: 0\r\n\r\n");
    check(noBody.parseRequest(&input, Timestamp(1)) && noBody.gotAll(), "zero body limit rejected a zero length");
    noBody.reset();
    input.append("POST / HTTP/1.0\r\nContent-Length: 1\r\n\r\n");
    check_rejected(noBody, input, "zero body limit allowed a nonempty body");

    HttpContext noHeaders({8192, 0, 0});
    input.append("GET / HTTP/1.0\r\nHost: example.org\r\n\r\n");
    check_rejected(noHeaders, input, "zero header limit allowed a header line");
}

static void test_body_append_and_assertions() {
    HttpRequest request;
    request.setBody("start");
    request.appendBody("\0\r", 2);
    request.appendBody("\nlast"sv);
    request.appendBody(nullptr, 0);
    request.appendBody(std::string_view{});
    check(request.body() == "start\0\r\nlast"sv, "appendBody changed binary bytes or overwrote the existing body");

    expectAbort([] {
        HttpContext context;
        context.parseRequest(nullptr, Timestamp(1));
    }, "null Buffer did not abort");
    expectAbort([] {
        HttpRequest request;
        request.appendBody(nullptr, 1);
    }, "null body fragment with nonzero length did not abort");
}

int main() {
    test_complete_requests();
    test_bytewise_input_in_any();
    test_pipelining();
    test_body_copy_and_allocation();
    test_invalid_request_lines();
    test_invalid_headers();
    test_line_limits();
    test_header_and_body_limits();
    test_body_append_and_assertions();
    return 0;
}
