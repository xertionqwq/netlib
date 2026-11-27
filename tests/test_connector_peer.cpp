#include "netlib/connector.h"

netlib::ConnectorPtr makeConnectorInOtherTranslationUnit(
    netlib::EventLoop* loop, const netlib::InetAddress& address,
    netlib::Connector::NewConnectionCallback callback) {
    auto connector = std::make_shared<netlib::Connector>(loop, address);
    connector->setNewConnectionCallback(std::move(callback));
    return connector;
}

void startConnectorInOtherTranslationUnit(netlib::Connector& connector) {
    connector.start();
}

void stopConnectorInOtherTranslationUnit(netlib::Connector& connector) {
    connector.stop();
}

void restartConnectorInOtherTranslationUnit(netlib::Connector& connector) {
    connector.restart();
}
