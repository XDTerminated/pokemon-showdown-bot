#include <iostream>

// Entry point. Will eventually:
//   1. Load config (credentials, server URL)
//   2. Connect the WebSocket client (src/net)
//   3. Route incoming protocol messages (src/protocol) into battle state (src/battle)
//   4. Ask the decision engine (src/bot) for choices and send them back
int main() {
    std::cout << "pokemon-showdown-bot: skeleton ok\n";
    return 0;
}
