#include "netlib/http/httpRequest.h"

#include <string_view>

using netlib::Timestamp;
using netlib::http::HttpRequest;

HttpRequest makePeerRequest() {
    HttpRequest request;
    request.setMethod("POST");
    request.setVersion(HttpRequest::Version::kHttp11);
    request.setPath("/peer");
    request.setQuery("?id=7");
    request.setReceiveTime(Timestamp(735));
    request.setBody("x\0y", 3);
    request.addHeader("X-Peer", " test ");
    return request;
}

bool checkPeerRequest(const HttpRequest& request) {
    return request.method() == HttpRequest::Method::kPost &&
           std::string_view(request.methodString()) == "POST" &&
           request.version() == HttpRequest::Version::kHttp11 &&
           std::string_view(request.versionString()) == "HTTP/1.1" &&
           request.path() == "/peer" && request.query() == "id=7" && request.receiveTime() == Timestamp(735) &&
           request.body() == std::string_view("x\0y", 3) && request.headers().size() == 1 &&
           request.hasHeader("X-PEER") && request.getHeader("x-peer") == "test";
}
