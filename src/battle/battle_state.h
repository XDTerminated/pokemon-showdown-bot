#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "protocol/message.h"

namespace battle {

// Everything we've observed about one of the OPPONENT's Pokémon.
// (Our own team comes fully-known from every |request| — see TeamSlot.)
struct ObservedPokemon {
    std::string species;                  // from switch-in details, e.g. "Great Tusk"
    std::string details;                  // "Great Tusk, L77"
    std::string condition = "100/100";    // server sends opponent HP in percent
    std::vector<std::string> moves;       // move ids revealed so far (max 4)
    std::string ability;                  // ability id, "" until revealed
    std::string item;                     // item id, "" until revealed
    std::string lastItem;                 // item id that was consumed/knocked off
    std::string status;                   // "par", "brn", ... "" if healthy
    std::string teraType;                 // set once it terastallizes
    bool active = false;
    bool fainted = false;

    // 0..100, parsed from condition ("62/100 par" -> 62).
    int hpPercent() const;
};

// Tracks one battle room's observable state from protocol events.
// V1 focuses on the opponent's side; boosts/hazards/weather come later.
class BattleState {
public:
    // Feed every message for this battle room through here.
    void observe(const protocol::Message& msg, const std::string& ourUserId);

    const std::string& ourSide() const { return ourSide_; }  // "p1"/"p2", "" if unknown

    // Opponent mons in reveal order; the active one, or nullptr if none yet.
    const std::vector<ObservedPokemon>& opponentTeam() const { return opponents_; }
    const ObservedPokemon* opponentActive() const;

private:
    bool isOpponent(const std::string& identArg) const;
    ObservedPokemon* upsertOpponent(const std::string& identArg, const std::string& details);
    ObservedPokemon* findOpponent(const std::string& identArg);

    std::string ourSide_;
    std::vector<ObservedPokemon> opponents_;                // reveal order
    std::unordered_map<std::string, size_t> byNickname_;    // ident nickname -> index
};

}  // namespace battle
