#include "netlib/http/httpServer.h"

#include <string>
#include <utility>

void addRouteInPeer(netlib::http::HttpServer& server, netlib::http::Method method,
                    std::string path, netlib::http::HttpServer::HttpCallback cb) {
    server.addRoute(method, std::move(path), std::move(cb));
}

void stopHttpServerInPeer(netlib::http::HttpServer& server, double timeout, netlib::TcpServer::StopCallback cb) {
    server.stop(timeout, std::move(cb));
}
