#pragma once

#include <functional>
#include <string>

#include <ixwebsocket/IXWebSocket.h>

#include "net/send_queue.h"
#include "protocol/message.h"

namespace net {

// Thin wrapper around the websocket connection to a Showdown server.
// Runs its own background thread; handlers are invoked from that thread.
// Outbound messages go through a SendQueue that spaces them under the
// server's untrusted-user throttle and prioritizes /choose payloads.
class ShowdownClient {
public:
    using MessageHandler = std::function<void(const protocol::Message&)>;

    ShowdownClient(const std::string& url, bool insecureTls);

    void setMessageHandler(MessageHandler handler) { onMessage_ = std::move(handler); }

    void connect();  // non-blocking; auto-reconnects on drop
    void close();    // flushes the outbound queue first

    // Raw protocol send, e.g. "|/trn Name,0,assertion" or "room|/choose move 1".
    void sendRaw(const std::string& text);
    // Global command: sendGlobal("/search gen9randombattle")
    void sendGlobal(const std::string& command);
    // Command/chat into a specific room (battles): sendRoom("battle-...", "/choose move 1")
    void sendRoom(const std::string& room, const std::string& text);

private:
    ix::WebSocket ws_;
    MessageHandler onMessage_;
    SendQueue sendQueue_;  // declared after ws_: it writes into the socket
};

}  // namespace net
