#include <netlib/tcpServer.h>
#include <netlib/eventloopthread.h>
#include <netlib/http/httpContext.h>
#include <netlib/http/httpRequest.h>
#include <netlib/http/httpResponse.h>
#include <netlib/http/httpServer.h>

#include <string>

netlib::EventLoop* peerCurrentLoop() {
    return netlib::loopPtr;
}

std::string peerBuffer() {
    netlib::Buffer buffer;
    buffer.append("a\0b", 3);
    return buffer.retrieveAllAsString();
}

netlib::http::HttpRequest peerRequest() {
    netlib::http::HttpRequest request;
    request.setMethod("GET");
    request.setPath("/health");
    request.addHeader("Host", "localhost");
    return request;
}

bool parsePeerHttpStart(netlib::http::HttpContext& context, netlib::Buffer& input) {
    input.append("POST /echo?q=x HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\na");
    return context.parseRequest(&input, netlib::Timestamp(1));
}

netlib::http::HttpResponse peerResponse() {
    netlib::http::HttpResponse response(true);
    response.setStatusCode(netlib::http::StatusCode::k201Created);
    response.setContentType("application/octet-stream");
    response.setBody("o\0k", 3);
    return response;
}

void configurePeerHttpServer(netlib::http::HttpServer& server) {
    server.setThreadNum(1);
    server.get("/installed", [](const netlib::http::HttpRequest& req, netlib::http::HttpResponse* res) {
        res->setStatusCode(netlib::http::StatusCode::k200Ok);
        res->setBody(req.query());
    });
}
