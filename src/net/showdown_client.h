#pragma once

#include <atomic>
#include <functional>
#include <string>

#include <ixwebsocket/IXWebSocket.h>

#include "net/reconnect.h"
#include "net/send_queue.h"
#include "protocol/message.h"

namespace net {

// Connection lifecycle as seen by the rest of the bot. Delivered on the
// socket thread, like messages.
struct ConnectionEvent {
    enum class Kind {
        Open,         // first connection established
        Reconnected,  // re-established after a drop (attempt = tries it took)
        Lost,         // closed under us; the client is retrying on its own
        GaveUp,       // reconnect_max consecutive failures: no more retries
    };
    Kind kind;
    int attempt = 0;
};

// Thin wrapper around the websocket connection to a Showdown server.
// Runs its own background thread; handlers are invoked from that thread.
// Outbound messages go through a SendQueue that spaces them under the
// server's untrusted-user throttle and prioritizes /choose payloads.
//
// Reconnection is ixwebsocket's (automatic, 1 s .. 10 s backoff, see
// net/reconnect.h); every retry is logged with its wait and the connection
// handler learns about drops and recoveries. `reconnectMax` caps the
// consecutive failures (0 = retry forever).
class ShowdownClient {
public:
    using MessageHandler = std::function<void(const protocol::Message&)>;
    using ConnectionHandler = std::function<void(const ConnectionEvent&)>;
    using SendObserver = std::function<void(const std::string&)>;

    ShowdownClient(const std::string& url, bool insecureTls, int reconnectMax = 360);

    void setMessageHandler(MessageHandler handler) { onMessage_ = std::move(handler); }
    void setConnectionHandler(ConnectionHandler handler) { onConnection_ = std::move(handler); }
    // Test seam: sees every outbound line as it is queued (the tests run on a
    // client that is never connected, so the queue itself is a black hole).
    void setSendObserver(SendObserver observer) { sendObserver_ = std::move(observer); }

    void connect();  // non-blocking; reconnects automatically on drop
    void close();    // flushes the outbound queue first

    // Raw protocol send, e.g. "|/trn Name,0,assertion" or "room|/choose move 1".
    void sendRaw(const std::string& text);
    // Global command: sendGlobal("/search gen9randombattle")
    void sendGlobal(const std::string& command);
    // Command/chat into a specific room (battles): sendRoom("battle-...", "/choose move 1")
    void sendRoom(const std::string& room, const std::string& text);

    bool gaveUp() const { return gaveUp_.load(); }

private:
    void emit(ConnectionEvent::Kind kind, int attempt = 0);

    ix::WebSocket ws_;
    MessageHandler onMessage_;
    ConnectionHandler onConnection_;
    SendObserver sendObserver_;
    ReconnectTracker reconnect_;  // socket thread only
    std::atomic<bool> gaveUp_{false};
    SendQueue sendQueue_;  // declared after ws_: it writes into the socket
};

}  // namespace net
