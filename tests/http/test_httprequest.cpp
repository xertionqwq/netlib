#include "netlib/http/httpRequest.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using netlib::Timestamp;
using netlib::http::HttpRequest;
using netlib::http::Method;
using netlib::http::Version;

static_assert(std::is_same_v<HttpRequest::Method, Method>);
static_assert(std::is_same_v<HttpRequest::Version, Version>);
static_assert(std::is_same_v<HttpRequest::HeaderMap::key_compare::is_transparent, void>);
static_assert(noexcept(std::declval<HttpRequest&>().swap(std::declval<HttpRequest&>())));

HttpRequest makePeerRequest();
bool checkPeerRequest(const HttpRequest& request);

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

static void check_default_request(const HttpRequest& request) {
    check(request.method() == Method::kInvalid && std::string_view(request.methodString()) == "INVALID",
          "default method was not invalid");
    check(request.version() == Version::kUnknown && std::string_view(request.versionString()) == "UNKNOWN",
          "default version was not unknown");
    check(request.path().empty() && request.query().empty() && request.body().empty(),
          "default request contained path, query or body bytes");
    check(request.receiveTime() == Timestamp::invalid(), "default receive time was not invalid");
    check(request.headers().empty() && !request.hasHeader("Host") && request.getHeader("Host").empty(),
          "default request had headers");
}

static void test_request_fields() {
    HttpRequest request;
    check_default_request(request);

    const struct {
        Method method;
        std::string_view text;
    } methods[] = {
        {Method::kGet, "GET"}, {Method::kPost, "POST"}, {Method::kHead, "HEAD"},
        {Method::kPut, "PUT"}, {Method::kDelete, "DELETE"},
    };
    for (const auto& entry : methods) {
        check(request.setMethod(entry.text) && request.method() == entry.method &&
              request.methodString() == entry.text, "method or string mapping was incorrect");
        const std::string padded = " " + std::string(entry.text) + " ";
        check(request.setMethod(padded.data() + 1, padded.data() + padded.size() - 1) &&
              request.method() == entry.method, "method range was not respected");
    }
    for (std::string_view text : {std::string_view("get"), std::string_view("OPTIONS"),
                                  std::string_view("GET "), std::string_view("GET\0", 4), std::string_view{}}) {
        check(request.setMethod("GET"), "GET was rejected");
        check(!request.setMethod(text) && request.method() == Method::kInvalid &&
              std::string_view(request.methodString()) == "INVALID", "invalid method kept the previous method");
    }

    request.setVersion(Version::kHttp10);
    check(request.version() == Version::kHttp10 && std::string_view(request.versionString()) == "HTTP/1.0",
          "HTTP/1.0 version mapping failed");
    request.setVersion(HttpRequest::Version::kHttp11);
    check(request.version() == Version::kHttp11 && std::string_view(request.versionString()) == "HTTP/1.1",
          "HTTP/1.1 version mapping failed");
    request.setVersion(Version::kUnknown);
    check(request.version() == Version::kUnknown && std::string_view(request.versionString()) == "UNKNOWN",
          "unknown version mapping failed");

    constexpr std::string_view target = "/search?q=a%20b&n=2";
    const char* const delimiter = target.data() + target.find('?');
    request.setPath(target.data(), delimiter);
    request.setQuery(delimiter, target.data() + target.size());
    check(request.path() == "/search" && request.query() == "q=a%20b&n=2", "target ranges were split incorrectly");
    request.setPath("/next");
    request.setQuery("item=2");
    check(request.path() == "/next" && request.query() == "item=2", "target views were not copied");
    request.setQuery("??item=2");
    check(request.query() == "?item=2", "query lost a question mark belonging to its contents");
    request.setQuery("?");
    request.setPath(delimiter, delimiter);
    check(request.path().empty() && request.query().empty(), "empty path or query kept old data");

    const Timestamp received(1234567);
    request.setReceiveTime(received);
    check(request.receiveTime() == received, "request receive timestamp changed");

    const std::string binary("a\0b\xff", 4);
    request.setBody(binary);
    check(request.body() == binary, "string body lost binary data");
    request.setBody(binary.data() + 1, 2);
    check(request.body() == std::string("\0b", 2), "pointer body ignored the explicit length");
    request.setBody(std::string_view(binary));
    check(request.body() == binary, "view body lost binary data");
    request.setBody("text");
    check(request.body() == "text", "C string body was incorrect");
    request.setBody(nullptr, 0);
    check(request.body().empty(), "zero-length body did not clear old data");
}

static void test_headers() {
    HttpRequest request;
    constexpr std::string_view line = "Host:\t example.org \t";
    check(request.addHeader(line.data(), line.data() + 4, line.data() + line.size()), "header line was rejected");
    constexpr std::string_view wrappedName = "[hOsT]";
    const auto field = wrappedName.substr(1, 4);
    check(request.hasHeader(field) && request.headers().find(field) != request.headers().end() &&
          request.getHeader(field) == "example.org", "header lookup was not case-insensitive or OWS was retained");
    check(request.addHeader("HOST", "\t example.net \t") &&
          request.getHeader("host") == "example.org, example.net", "duplicate header was not joined in order");
    check(request.headers().size() == 1, "different field name casing made a duplicate map entry");

    constexpr std::string_view emptyLine = "X-Empty:   \t";
    check(request.addHeader(emptyLine.data(), emptyLine.data() + 7, emptyLine.data() + emptyLine.size()) &&
          request.hasHeader("x-empty") && request.getHeader("X-Empty").empty(), "empty header was lost");
    check(!request.hasHeader("X-Missing") && request.getHeader("X-Missing").empty(),
          "missing header was confused with an empty value");
    check(request.addHeader("Cookie", " a=1\t") && request.addHeader("cOoKiE", " b=2") &&
          request.getHeader("cookie") == "a=1; b=2", "Cookie values were not joined with semicolons");
    check(request.addHeader("X-!#$%&'*+-.^_`|~012", "token"), "legal tchar punctuation was rejected");
    const std::string text = u8"\u4f60\u597d\t" "\x80\xff";
    check(request.addHeader("X-Text", " \t" + text + "\t ") && request.getHeader("x-text") == text,
          "header lost UTF-8, obs-text or an interior tab");

    const std::string longValue(128, 'a');
    check(request.addHeader("X-Long", longValue), "long header was rejected");
    const auto stored = request.headers().find(std::string_view("x-long"));
    check(stored != request.headers().end(), "long header was not stored");
    check(request.addHeader(stored->first, stored->second) &&
          request.getHeader("x-long") == longValue + ", " + longValue, "merging an aliased header changed bytes");
}

static void test_invalid_headers() {
    HttpRequest request;
    check(request.addHeader("Host", "original"), "initial header was rejected");
    const auto originalHeaders = request.headers();
    constexpr std::string_view invalidFields[] = {
        "", "Host ", "X/Y", "X@Y", "X:Y", "X\tY", "X\x1fY", "X\x80Y", std::string_view("X\0Y", 3),
    };
    for (auto field : invalidFields)
        check(!request.addHeader(field, "value"), "illegal field name was accepted");

    constexpr std::string_view invalidValues[] = {
        std::string_view("x\0y", 3), "x\ry", "x\ny", "x\x01y", "\vbad", "x\x7fy",
    };
    for (auto value : invalidValues)
        check(!request.addHeader("HOST", value), "illegal value was merged into an existing field");

    constexpr std::string_view invalidLines[] = {"Host : a", ": x", "Host: a\r\n", "Host= a"};
    for (auto line : invalidLines) {
        const char* const colon = line.data() + line.find_first_of(":=");
        check(!request.addHeader(line.data(), colon, line.data() + line.size()), "malformed header line was accepted");
    }
    check(request.headers() == originalHeaders, "rejected headers modified the request");
}

static void test_value_semantics() {
    HttpRequest request = makePeerRequest();
    check(checkPeerRequest(request), "request constructed in the peer translation unit was incorrect");

    HttpRequest copy(request);
    HttpRequest assigned;
    assigned = copy;
    check(checkPeerRequest(copy) && checkPeerRequest(assigned), "copy lost request fields");

    HttpRequest moved(std::move(copy));
    HttpRequest moveAssigned;
    moveAssigned.setPath("/old");
    moveAssigned = std::move(assigned);
    check(checkPeerRequest(moved) && checkPeerRequest(moveAssigned), "move lost request fields");

    check(moveAssigned.setMethod("PUT"), "replacement method was rejected");
    moveAssigned.setVersion(Version::kHttp10);
    moveAssigned.setPath("/next");
    moveAssigned.setQuery("n=3");
    moveAssigned.setReceiveTime(Timestamp(42));
    moveAssigned.setBody(std::string("next"));
    check(moveAssigned.addHeader("X-Peer", "more"), "copy modification was rejected");
    check(checkPeerRequest(request) && checkPeerRequest(moved), "modifying a copy changed the original request");
    request.swap(moveAssigned);
    check(checkPeerRequest(moveAssigned) && request.method() == Method::kPut &&
          request.version() == Version::kHttp10 && request.path() == "/next" && request.query() == "n=3" &&
          request.receiveTime() == Timestamp(42) && request.body() == "next" &&
          request.headers().size() == 1 && request.getHeader("x-peer") == "test, more", "swap lost request fields");

    request.reset();
    check_default_request(request);
    check(request.setMethod("HEAD") && request.addHeader("Host", "example.org") &&
          request.method() == Method::kHead && request.headers().size() == 1 &&
          request.getHeader("host") == "example.org", "reset request could not be reused");
}

static void test_pointer_ranges() {
    expectAbort([] {
        const char text[] = "GET";
        HttpRequest request;
        request.setMethod(text + 3, text);
    }, "reversed method range did not abort");
    expectAbort([] {
        const char text[] = "/";
        HttpRequest request;
        request.setPath(text + 1, text);
    }, "reversed path range did not abort");
    expectAbort([] {
        const char text[] = "?x";
        HttpRequest request;
        request.setQuery(text + 2, text);
    }, "reversed query range did not abort");
    expectAbort([] {
        const char line[] = ":Host";
        HttpRequest request;
        request.addHeader(line + 1, line, line + 5);
    }, "colon before the header range did not abort");
    expectAbort([] {
        const char line[] = "Host: value";
        HttpRequest request;
        request.addHeader(line, line + 4, line + 4);
    }, "colon at the header range end did not abort");
    expectAbort([] {
        const char line[] = "Host: value";
        HttpRequest request;
        request.addHeader(line, line + 4, line + 3);
    }, "colon beyond the header range end did not abort");
    expectAbort([] {
        HttpRequest request;
        request.setBody(nullptr, 1);
    }, "null body with nonzero length did not abort");
}

int main() {
    test_request_fields();
    test_headers();
    test_invalid_headers();
    test_value_semantics();
    test_pointer_ranges();
    return 0;
}
