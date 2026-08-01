#pragma once

#include <cstdlib>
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

struct SlotStats {
    int atk = 0, def = 0, spa = 0, spd = 0, spe = 0;  // actual stats (HP is in condition)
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
    SlotStats stats;                 // exact, from the server

    int level() const {  // "Pikachu, L82, M" -> 82 (no L token = level 100)
        size_t pos = details.find(", L");
        return pos == std::string::npos ? 100 : std::atoi(details.c_str() + pos + 3);
    }
    int currentHp() const { return std::atoi(condition.c_str()); }
    int maxHp() const {
        size_t slash = condition.find('/');
        return slash == std::string::npos ? 0 : std::atoi(condition.c_str() + slash + 1);
    }
    std::string statusToken() const {  // "150/211 par" -> "par", "" if healthy
        size_t space = condition.find(' ');
        if (space == std::string::npos) return "";
        std::string tok = condition.substr(space + 1);
        return tok == "fnt" ? "" : tok;
    }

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
