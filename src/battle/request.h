#pragma once

#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace battle {

// A condition string ("211/211", "150/211 par", "0 fnt") means fainted. ONE
// definition for our request slots and the opponent's observed conditions --
// the two used to disagree ("0 " vs "0") on the bare "0" a hand-written
// fixture can carry.
inline bool isFaintedCondition(const std::string& condition) {
    return condition == "0" || condition.rfind("0 ", 0) == 0;
}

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
    // Revival Blessing's replacement request: `reviving` on the acting slot
    // means the switch being asked for is a REVIVE -- only fainted slots are
    // legal targets, the live bench is not.
    bool reviving = false;
    SlotStats stats;  // exact, from the server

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

    bool fainted() const { return isFaintedCondition(condition); }
    std::string speciesName() const {  // "Pikachu, L82, M" -> "Pikachu"
        size_t comma = details.find(',');
        return comma == std::string::npos ? details : details.substr(0, comma);
    }
};

// One |request| message: everything the server allows us to do right now.
struct Request {
    int rqid = 0;
    bool wait = false;         // opponent is acting; we must not choose
    bool forceSwitch = false;  // we must send a switch: our active fainted, or a
                               // pivot/Eject Button/Emergency Exit needs its replacement
    bool teamPreview = false;
    bool trapped = false;  // can't switch (Arena Trap, Shadow Tag, trapping moves)
    // The server's "a foe MAY be trapping you" hint (it hides the trapper's
    // ability): sent to every non-Shadow-Tag foe of Gothitelle / Wobbuffet
    // and every grounded foe of Dugtrio, Ghost-types included, who cannot be
    // trapped. NOT folded into `trapped`: a switch is still legal to try; a
    // refusal comes back as "[Unavailable choice]" with a re-sent request
    // carrying trapped:true, which the manager already handles (S15).
    bool maybeTrapped = false;
    // The type our active WOULD tera into if we click tera this turn (the
    // request's `canTerastallize`): non-empty means terastallizing is allowed
    // right now. It is NOT the type it has already tera'd to -- see
    // TeamSlot::teraType / terastallized for that.
    std::string teraType;
    // Revival Blessing: this forced switch is a revive (see TeamSlot::reviving)
    // -- the legal picks are the FAINTED slots, and only they.
    bool reviving = false;
    std::vector<MoveOption> moves;  // active mon's moves (empty on forceSwitch/wait)
    std::vector<TeamSlot> team;     // request order; /choose switch indexes are 1-based

    static std::optional<Request> parse(const std::string& json);
};

}  // namespace battle
