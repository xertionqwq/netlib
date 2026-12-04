#include "netlib/http/httpResponse.h"

netlib::http::HttpResponse makePeerResponse() {
    netlib::http::HttpResponse response(true);
    response.setStatusCode(netlib::http::HttpResponse::StatusCode::k201Created);
    response.setStatusMessage("Created by peer");
    response.setHeader("X-Peer", "source");
    response.setBody("x\0y", 3);
    return response;
}

void appendPeerResponse(const netlib::http::HttpResponse& response, netlib::Buffer* output, bool headOnly) {
    response.appendToBuffer(output, headOnly);
}
