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

// First arg at/after fromIndex carrying a "[from]" tag (what CAUSED this line:
// an ability reflecting/copying a move, Sleep Talk calling one, a locked move
// continuing), or nullptr. ONE definition shared by the live BattleState and
// the offline tools (replay-extract, sim-fidelity): they compare live-derived
// rates against replay-derived baselines, so "was this click forced" must not
// be decided by separately maintained scans.
inline const std::string* fromTag(const std::vector<std::string>& args,
                                  size_t fromIndex = 0) {
    for (size_t i = fromIndex; i < args.size(); ++i) {
        if (args[i].find("[from]") != std::string::npos) return &args[i];
    }
    return nullptr;
}

}  // namespace protocol
