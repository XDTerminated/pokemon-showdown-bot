#include "net/showdown_client.h"

#include <iostream>

namespace net {

ShowdownClient::ShowdownClient(const std::string& url, bool insecureTls, int reconnectMax)
    : sendQueue_([this](const std::string& text) { ws_.sendText(text); }) {
    ws_.setUrl(url);
    // A dead socket shows up as a missed pong, not as minutes of silence.
    ws_.setPingInterval(15);
    reconnect_.maxRetries = reconnectMax;

    ix::SocketTLSOptions tls;
    tls.caFile = insecureTls ? "NONE" : "SYSTEM";
    ws_.setTLSOptions(tls);

    // ixwebsocket retries a failed connect on its own thread with a doubling
    // wait; the library default starts at 1 ms, which hammers a resolver
    // that is down. 1 s .. 10 s keeps a live battle's timer reachable.
    ws_.enableAutomaticReconnection();
    ws_.setMinWaitBetweenReconnectionRetries(1000);
    ws_.setMaxWaitBetweenReconnectionRetries(10000);

    ws_.setOnMessageCallback([this](const ix::WebSocketMessagePtr& msg) {
        switch (msg->type) {
            case ix::WebSocketMessageType::Message: {
                if (!onMessage_) break;
                for (const auto& parsed : protocol::parseFrame(msg->str)) {
                    onMessage_(parsed);
                }
                break;
            }
            case ix::WebSocketMessageType::Open: {
                const ReconnectTracker::Open open = reconnect_.onOpen();
                if (open.reconnected) {
                    std::cout << "[net] Reconnected (attempt " << open.attempt << ")\n";
                    emit(ConnectionEvent::Kind::Reconnected, open.attempt);
                } else {
                    std::cout << "[net] Connected to " << ws_.getUrl() << "\n";
                    emit(ConnectionEvent::Kind::Open);
                }
                break;
            }
            case ix::WebSocketMessageType::Error: {
                // A failed connect (DNS down, refused, TLS): the library
                // sleeps errorInfo.wait_time ms and tries again unless we
                // turn that off here.
                const bool spent = reconnect_.onError();
                std::cerr << "[net] Connection error: " << msg->errorInfo.reason << " (attempt "
                          << reconnect_.failures;
                if (reconnect_.maxRetries > 0) std::cerr << "/" << reconnect_.maxRetries;
                if (spent) {
                    std::cerr << "; giving up)\n";
                    ws_.disableAutomaticReconnection();
                    gaveUp_ = true;
                    emit(ConnectionEvent::Kind::GaveUp, reconnect_.failures);
                } else {
                    std::cerr << "; retrying in " << (msg->errorInfo.wait_time / 1000.0) << "s)\n";
                }
                break;
            }
            case ix::WebSocketMessageType::Close:
                std::cout << "[net] Connection closed (" << msg->closeInfo.code << " "
                          << msg->closeInfo.reason << "); reconnecting\n";
                reconnect_.onClose();
                emit(ConnectionEvent::Kind::Lost);
                break;
            default:
                break;
        }
    });
}

void ShowdownClient::emit(ConnectionEvent::Kind kind, int attempt) {
    if (onConnection_) onConnection_(ConnectionEvent{kind, attempt});
}

void ShowdownClient::connect() {
    ws_.start();  // background thread; reconnects automatically on drop
}

void ShowdownClient::close() {
    sendQueue_.flush();  // don't drop a queued /savereplay or /leave
    ws_.stop();
}

void ShowdownClient::sendRaw(const std::string& text) {
    if (sendObserver_) sendObserver_(text);
    sendQueue_.push(text);
}

void ShowdownClient::sendGlobal(const std::string& command) {
    sendRaw("|" + command);
}

void ShowdownClient::sendRoom(const std::string& room, const std::string& text) {
    sendRaw(room + "|" + text);
}

}  // namespace net
