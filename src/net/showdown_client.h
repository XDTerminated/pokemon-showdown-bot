#pragma once

#include <functional>
#include <string>

#include <ixwebsocket/IXWebSocket.h>

#include "protocol/message.h"

namespace net {

// Thin wrapper around the websocket connection to a Showdown server.
// Runs its own background thread; handlers are invoked from that thread.
class ShowdownClient {
public:
    using MessageHandler = std::function<void(const protocol::Message&)>;

    ShowdownClient(const std::string& url, bool insecureTls);

    void setMessageHandler(MessageHandler handler) { onMessage_ = std::move(handler); }

    void connect();  // non-blocking; auto-reconnects on drop
    void close();

    // Raw protocol send, e.g. "|/trn Name,0,assertion" or "room|/choose move 1".
    void sendRaw(const std::string& text);
    // Global command: sendGlobal("/search gen9randombattle")
    void sendGlobal(const std::string& command);
    // Command/chat into a specific room (battles): sendRoom("battle-...", "/choose move 1")
    void sendRoom(const std::string& room, const std::string& text);

private:
    ix::WebSocket ws_;
    MessageHandler onMessage_;
};

}  // namespace net
