#include "net/showdown_client.h"

#include <iostream>

namespace net {

ShowdownClient::ShowdownClient(const std::string& url, bool insecureTls)
    : sendQueue_([this](const std::string& text) { ws_.sendText(text); }) {
    ws_.setUrl(url);

    ix::SocketTLSOptions tls;
    tls.caFile = insecureTls ? "NONE" : "SYSTEM";
    ws_.setTLSOptions(tls);

    ws_.setOnMessageCallback([this](const ix::WebSocketMessagePtr& msg) {
        switch (msg->type) {
            case ix::WebSocketMessageType::Message: {
                if (!onMessage_) break;
                for (const auto& parsed : protocol::parseFrame(msg->str)) {
                    onMessage_(parsed);
                }
                break;
            }
            case ix::WebSocketMessageType::Open:
                std::cout << "[net] Connected to " << ws_.getUrl() << "\n";
                break;
            case ix::WebSocketMessageType::Error:
                std::cerr << "[net] Connection error: " << msg->errorInfo.reason << "\n";
                break;
            case ix::WebSocketMessageType::Close:
                std::cout << "[net] Connection closed (" << msg->closeInfo.code << " "
                          << msg->closeInfo.reason << ")\n";
                break;
            default:
                break;
        }
    });
}

void ShowdownClient::connect() {
    ws_.start();  // background thread; reconnects automatically on drop
}

void ShowdownClient::close() {
    sendQueue_.flush();  // don't drop a queued /savereplay or /leave
    ws_.stop();
}

void ShowdownClient::sendRaw(const std::string& text) {
    sendQueue_.push(text);
}

void ShowdownClient::sendGlobal(const std::string& command) {
    sendRaw("|" + command);
}

void ShowdownClient::sendRoom(const std::string& room, const std::string& text) {
    sendRaw(room + "|" + text);
}

}  // namespace net
