#include <netlib/tcpServer.h>
#include <netlib/eventloopthread.h>
#include <netlib/http/httpRequest.h>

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
