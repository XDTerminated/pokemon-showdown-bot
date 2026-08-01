#pragma once

#include <string>
#include <vector>

namespace protocol {

// One parsed line from the server.
// "|challstr|4|abc..."  ->  type "challstr", args {"4", "abc..."}
// ">battle-gen9randombattle-123\n|move|..." -> room carries the battle id
struct Message {
    std::string room;               // empty for global/lobby messages
    std::string type;               // empty for plain-text lines (no leading '|')
    std::vector<std::string> args;  // pipe-separated fields after the type
    std::string raw;                // original line (without the ">room" header)
};

// A websocket frame can hold many lines, optionally prefixed by a ">room" line.
std::vector<Message> parseFrame(const std::string& payload);

// Rejoin args with '|' — needed where a value itself contains pipes (e.g. challstr).
std::string joinArgs(const std::vector<std::string>& args, size_t fromIndex = 0);

}  // namespace protocol
