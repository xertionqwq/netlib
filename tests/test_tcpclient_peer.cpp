#include "netlib/tcpClient.h"

std::unique_ptr<netlib::TcpClient> makeClientInOtherTranslationUnit(
    netlib::EventLoop* loop, const netlib::InetAddress& address, const std::string& name) {
    return std::make_unique<netlib::TcpClient>(loop, address, name);
}

void connectClientInOtherTranslationUnit(netlib::TcpClient& client) {
    client.connect();
}

void disconnectClientInOtherTranslationUnit(netlib::TcpClient& client) {
    client.disconnect();
}

void stopClientInOtherTranslationUnit(netlib::TcpClient& client) {
    client.stop();
}

void setClientDrainTimeoutInOtherTranslationUnit(netlib::TcpClient& client, double seconds) {
    client.setWriteDrainTimeout(seconds);
}
