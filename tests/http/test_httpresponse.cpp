#include "netlib/http/httpResponse.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using netlib::Buffer;
using netlib::http::HttpResponse;
using netlib::http::StatusCode;
using namespace std::string_view_literals;

static_assert(std::is_same_v<HttpResponse::StatusCode, StatusCode>);
static_assert(std::is_same_v<HttpResponse::HeaderMap::key_compare::is_transparent, void>);
static_assert(noexcept(std::declval<HttpResponse&>().swap(std::declval<HttpResponse&>())));

HttpResponse makePeerResponse();
void appendPeerResponse(const HttpResponse& response, Buffer* output, bool headOnly);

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

static std::string serialize(const HttpResponse& response, bool headOnly = false) {
    Buffer output;
    response.appendToBuffer(&output, headOnly);
    return output.retrieveAllAsString();
}

static void test_status_codes() {
    const struct {
        StatusCode code;
        int number;
        std::string_view message;
    } statuses[] = {
        {StatusCode::kUnknown, 0, ""},
        {StatusCode::k200Ok, 200, "OK"},
        {StatusCode::k201Created, 201, "Created"},
        {StatusCode::k204NoContent, 204, "No Content"},
        {StatusCode::k301MovedPermanently, 301, "Moved Permanently"},
        {StatusCode::k302Found, 302, "Found"},
        {StatusCode::k304NotModified, 304, "Not Modified"},
        {StatusCode::k400BadRequest, 400, "Bad Request"},
        {StatusCode::k403Forbidden, 403, "Forbidden"},
        {StatusCode::k404NotFound, 404, "Not Found"},
        {StatusCode::k405MethodNotAllowed, 405, "Method Not Allowed"},
        {StatusCode::k500InternalServerError, 500, "Internal Server Error"},
        {StatusCode::k502BadGateway, 502, "Bad Gateway"},
        {StatusCode::k503ServiceUnavailable, 503, "Service Unavailable"},
    };
    HttpResponse response;
    check(response.statusCode() == StatusCode::kUnknown && response.statusMessage().empty() &&
          !response.closeConnection(), "default response has the wrong status or connection flag");
    for (const auto& status : statuses) {
        check(response.setStatusMessage("previous"), "valid phrase was rejected");
        response.setStatusCode(status.code);
        check(response.statusCode() == status.code && static_cast<int>(status.code) == status.number &&
              response.statusMessage() == status.message && HttpResponse::defaultStatusMessage(status.code) == status.message,
              "status code or default reason phrase was not updated");
    }

    const auto custom = " \tCustom \x80\xff "sv;
    check(response.setStatusMessage(custom) && response.statusMessage() == custom,
          "valid reason-phrase bytes were rejected or trimmed");
    constexpr std::string_view invalid[] = {"x\ry"sv, "x\ny"sv, "x\0y"sv, "x\x1fY"sv, "x\x7fY"sv};
    for (auto phrase : invalid) {
        check(!response.setStatusMessage(phrase) && response.statusMessage() == custom &&
              response.statusCode() == StatusCode::k503ServiceUnavailable, "invalid phrase changed the status");
    }
    response.setStatusCode(static_cast<StatusCode>(599));
    check(response.statusMessage().empty() &&
          serialize(response) == "HTTP/1.1 599 \r\nConnection: keep-alive\r\nContent-Length: 0\r\n\r\n",
          "unknown in-range status did not serialize with an empty reason phrase");
}

static void test_body_and_connection() {
    HttpResponse response;
    response.setStatusCode(StatusCode::k200Ok);
    check(serialize(response) == "HTTP/1.1 200 OK\r\nConnection: keep-alive\r\nContent-Length: 0\r\n\r\n",
          "empty keep-alive response serialized incorrectly");

    response.setBody("short");
    response.setBody("a\0b"sv);
    response.appendBody("\r", 1);
    response.appendBody("\nc"sv);
    response.appendBody(nullptr, 0);
    check(response.body() == "a\0b\r\nc"sv, "body setters or appenders lost binary data");
    response.setBody(nullptr, 0);
    check(response.body().empty(), "zero-length body did not clear the response");

    response.setBody(std::string("\0b", 2));
    check(response.body() == "\0b"sv, "string body lost binary data");
    response.setBody("a\0b", 3);
    check(serialize(response) == "HTTP/1.1 200 OK\r\nConnection: keep-alive\r\nContent-Length: 3\r\n\r\na\0b"sv,
          "normal keep-alive body serialized incorrectly");

    response.setCloseConnection(true);
    Buffer output(0);
    output.append("old\0data", 8);
    output.retrieve(1);
    response.appendToBuffer(&output);
    check(output.retrieveAllAsString() == "ld\0dataHTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 3\r\n\r\na\0b"sv,
          "close response changed existing bytes or lost its body or length");
}

static void test_header_operations() {
    HttpResponse response;
    response.setStatusCode(StatusCode::k200Ok);
    check(response.addHeader("Set-Cookie", " \t a=1\t ") && response.addHeader("set-cookie", "b=2") &&
          response.addHeader("Set-Cookie", "c=3"), "same-name headers were rejected");
    const auto field = "[sEt-CoOkIe]"sv.substr(1, 10);
    check(response.getHeader(field) == "a=1" && response.getHeaders(field) == std::vector<std::string>{"a=1", "b=2", "c=3"},
          "same-name header lookup lost insertion order or kept OWS");

    check(response.setContentType("text/plain") && response.addHeader("content-type", "legacy") &&
          response.setHeader("Content-Type", " \t application/octet-stream \t"), "Content-Type overwrite failed");
    check(response.getHeaders("content-TYPE") == std::vector<std::string>{"application/octet-stream"},
          "setHeader did not replace all same-name values");
    const auto expected = "HTTP/1.1 200 OK\r\nConnection: keep-alive\r\nContent-Length: 0\r\n"
                          "Content-Type: application/octet-stream\r\n"
                          "Set-Cookie: a=1\r\nset-cookie: b=2\r\nSet-Cookie: c=3\r\n\r\n"sv;
    check(serialize(response) == expected, "Set-Cookie lines were combined or reordered");

    check(response.removeHeader(field) == 3 && response.removeHeader(field) == 0 && !response.hasHeader(field) &&
          response.getHeader(field).empty() && response.getHeaders(field).empty(), "removeHeader returned the wrong count");
    check(response.addHeader("X-Empty", " \t ") && response.hasHeader("x-empty") && response.getHeader("x-empty").empty() &&
          response.getHeaders("x-empty") == std::vector<std::string>{""}, "empty header was confused with a missing field");
    check(response.addHeader("X-Text!", "visible\t\x80\xff") && response.getHeader("x-text!") == "visible\t\x80\xff",
          "legal token, Tab or obs-text was rejected");
}

static void test_aliasing_header_overwrite() {
    HttpResponse response;
    const std::string field = "X-Header-Name-Long-Enough-To-Allocate";
    const std::string original(100, 'a');
    check(response.addHeader(field, original + "b") && response.addHeader(field, "other"), "test headers were rejected");
    const auto stored = response.headers().find(std::string_view(field));
    check(stored != response.headers().end(), "transparent lookup failed");
    check(response.setHeader(stored->first, std::string_view(stored->second).substr(0, original.size())) &&
          response.getHeaders(field) == std::vector<std::string>{original}, "self-referential setHeader lost data");
}

static void test_invalid_headers() {
    HttpResponse response;
    check(response.addHeader("X-Safe", "first") && response.addHeader("x-Safe", "second"), "test headers were rejected");
    const auto original = response.headers();
    constexpr std::string_view invalidFields[] = {
        "", "X Safe", "X:Safe", "X\0Safe"sv, "X\x01Safe"sv,
        "Connection", "cONnEcTiOn", "Content-Length", "content-length", "Transfer-Encoding", "tRaNsFeR-eNCoDiNg",
    };
    for (auto field : invalidFields) {
        check(!response.setHeader(field, "value") && !response.addHeader(field, "value") && response.headers() == original,
              "illegal or managed header was accepted");
    }
    constexpr std::string_view invalidValues[] = {"alpha\r\nbeta"sv, "a\0b"sv, "a\rb"sv, "a\nb"sv, "a\x01Z"sv, "a\x7fZ"sv};
    for (auto value : invalidValues) {
        check(!response.setHeader("x-safe", value) && !response.addHeader("X-SAFE", value) && response.headers() == original,
              "invalid value modified stored headers");
    }
    check(!response.setContentType("text/plain\n") && response.headers() == original, "invalid Content-Type was stored");
}

static void test_body_suppression() {
    HttpResponse response;
    response.setBody("a\0b", 3);
    response.setStatusCode(StatusCode::k200Ok);
    check(serialize(response, true) == "HTTP/1.1 200 OK\r\nConnection: keep-alive\r\nContent-Length: 3\r\n\r\n",
          "HEAD emitted body bytes or lost the length");
    response.setCloseConnection(true);
    check(serialize(response, true) == "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 3\r\n\r\n",
          "HEAD with close lost the length");

    const struct {
        StatusCode code;
        std::string_view statusLine;
    } statuses[] = {
        {static_cast<StatusCode>(100), "HTTP/1.1 100 \r\n"},
        {static_cast<StatusCode>(199), "HTTP/1.1 199 \r\n"},
        {StatusCode::k204NoContent, "HTTP/1.1 204 No Content\r\n"},
        {StatusCode::k304NotModified, "HTTP/1.1 304 Not Modified\r\n"},
    };
    check(response.addHeader("X-Extra", "retained"), "test header was rejected");
    for (const auto& status : statuses) {
        response.setStatusCode(status.code);
        const std::string expected = std::string(status.statusLine) + "Connection: close\r\nX-Extra: retained\r\n\r\n";
        check(serialize(response) == expected && serialize(response, true) == expected && response.body() == "a\0b"sv,
              "body-forbidden status emitted a body or Content-Length, or lost a user header");
    }
}

static void test_value_semantics_and_peer() {
    const auto prefix = "HTTP/1.1 201 Created by peer\r\nConnection: close\r\nContent-Length: 3\r\nX-Peer: source\r\n\r\n"sv;
    const std::string expected = std::string(prefix) + std::string("x\0y", 3);
    const HttpResponse original = makePeerResponse();
    check(serialize(original) == expected, "response constructed by peer did not serialize correctly");
    Buffer peerOutput;
    appendPeerResponse(original, &peerOutput, true);
    check(peerOutput.retrieveAllAsString() == prefix, "peer did not serialize a HEAD response");

    HttpResponse copy(original);
    HttpResponse assigned;
    assigned = original;
    HttpResponse moved(std::move(copy));
    HttpResponse moveAssigned;
    moveAssigned = std::move(assigned);
    check(serialize(moved) == expected && serialize(moveAssigned) == expected, "copy or move lost response fields");

    HttpResponse other;
    other.setStatusCode(StatusCode::k404NotFound);
    const auto otherWire = serialize(other);
    other.swap(moved);
    check(serialize(moved) == otherWire && serialize(other) == expected, "swap did not exchange all response fields");
    check(other.setHeader("X-Peer", "updated") && original.getHeader("X-Peer") == "source", "copied headers were shared");

    other.reset(true);
    check(other.statusCode() == StatusCode::kUnknown && other.statusMessage().empty() && other.body().empty() &&
          other.headers().empty() && other.closeConnection(), "reset did not clear all fields or preserve its argument");
    other.reset();
    check(!other.closeConnection(), "reset did not restore the default connection flag");
}

static void test_assertions() {
    expectAbort([] {
        HttpResponse response;
        response.setStatusCode(StatusCode::k200Ok);
        response.appendToBuffer(nullptr);
    }, "null output did not abort");
    expectAbort([] {
        Buffer output;
        HttpResponse response;
        response.appendToBuffer(&output);
    }, "unset status did not abort");
    for (int code : {99, 600}) {
        expectAbort([code] {
            Buffer output;
            HttpResponse response;
            response.setStatusCode(static_cast<StatusCode>(code));
            response.appendToBuffer(&output);
        }, "out-of-range status did not abort");
    }
    expectAbort([] {
        HttpResponse response;
        response.setBody(nullptr);
    }, "null C string did not abort");
    expectAbort([] {
        HttpResponse response;
        response.setBody(nullptr, 1);
    }, "null nonempty body did not abort");
    expectAbort([] {
        HttpResponse response;
        response.appendBody(nullptr, 1);
    }, "null nonempty body chunk did not abort");
}

int main() {
    test_status_codes();
    test_body_and_connection();
    test_header_operations();
    test_aliasing_header_overwrite();
    test_invalid_headers();
    test_body_suppression();
    test_value_semantics_and_peer();
    test_assertions();
    return 0;
}
