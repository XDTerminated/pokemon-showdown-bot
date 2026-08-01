#pragma once

#include <optional>
#include <string>
#include <vector>

namespace battle {

struct MoveOption {
    std::string id;    // "thunderbolt"
    std::string name;  // "Thunderbolt"
    int pp = 1;        // moves like Struggle come without a pp field; treat as usable
    bool disabled = false;
};

struct TeamSlot {
    std::string ident;      // "p1: Pikachu"
    std::string details;    // "Pikachu, L82, M"
    std::string condition;  // "211/211", "150/211 par", "0 fnt"
    bool active = false;
    std::vector<std::string> moves;  // move ids, the full moveset
    std::string item;                // item id, "" if none
    std::string ability;             // ability id
    std::string teraType;
    bool terastallized = false;

    bool fainted() const { return condition == "0 fnt" || condition.rfind("0 ", 0) == 0; }
    std::string speciesName() const {  // "Pikachu, L82, M" -> "Pikachu"
        size_t comma = details.find(',');
        return comma == std::string::npos ? details : details.substr(0, comma);
    }
};

// One |request| message: everything the server allows us to do right now.
struct Request {
    int rqid = 0;
    bool wait = false;         // opponent is acting; we must not choose
    bool forceSwitch = false;  // our active fainted (or was phazed out mid-turn)
    bool teamPreview = false;
    bool trapped = false;      // can't switch (Arena Trap, Shadow Tag, trapping moves)
    std::string teraType;          // non-empty if terastallizing is allowed
    std::vector<MoveOption> moves; // active mon's moves (empty on forceSwitch/wait)
    std::vector<TeamSlot> team;    // request order; /choose switch indexes are 1-based

    static std::optional<Request> parse(const std::string& json);
};

}  // namespace battle
