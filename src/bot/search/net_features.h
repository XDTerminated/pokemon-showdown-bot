#pragma once

// What the value network sees of a position (docs/neural-net-plan.md). The
// training data (selfplay --dump-net) and the search both come through here,
// so the two can never disagree about a feature.
//
// Twelve slots: our six, then theirs, each side with its active first and the
// bench in team order. A fainted or missing mon is an all-zero slot.

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "bot/search/search.h"

namespace bot::search {

inline constexpr size_t kNetSlots = 12;
// species, ability, item, then four moves: indices into NetVocab, 0 = other.
inline constexpr size_t kNetIds = 7;

inline constexpr std::array kNetMonNames = {
    "alive", "active", "hp", "hp_low", "par", "brn", "tox", "psn", "slp", "frz", "tox_turns",
    "sleep_turns", "item_gone", "teraed", "can_tera",
    // typing now
    "t_normal", "t_fire", "t_water", "t_electric", "t_grass", "t_ice", "t_fighting", "t_poison",
    "t_ground", "t_flying", "t_psychic", "t_bug", "t_rock", "t_ghost", "t_dragon", "t_dark",
    "t_steel", "t_fairy",
    // what it would terastallize into (only while it still can)
    "p_normal", "p_fire", "p_water", "p_electric", "p_grass", "p_ice", "p_fighting", "p_poison",
    "p_ground", "p_flying", "p_psychic", "p_bug", "p_rock", "p_ghost", "p_dragon", "p_dark",
    "p_steel", "p_fairy", "p_stellar",
    "stat_hp", "stat_atk", "stat_def", "stat_spa", "stat_spd", "stat_spe", "boost_atk",
    "boost_def", "boost_spa", "boost_spd", "boost_spe", "substitute", "leech_seed", "confused",
    "encored", "taunted", "choice_locked", "recharge", "yawn", "salt_cure", "trapped",
    "move_locked", "protected_last", "form_intact", "times_attacked", "first_turn", "heal_block",
    "grounded",
};
inline constexpr size_t kNetMon = kNetMonNames.size();

// Of slot i against the other side's j-th slot.
inline constexpr std::array kNetPairNames = {"hit", "faster"};
inline constexpr size_t kNetPair = kNetPairNames.size();

inline constexpr std::array kNetSideNames = {
    "rocks", "spikes", "tspikes", "web", "reflect", "lightscreen", "auroraveil", "tailwind",
    "reflect_turns", "lightscreen_turns", "auroraveil_turns", "tailwind_turns", "tera_used",
    "future_sight", "wish", "healing_wish",
};
inline constexpr size_t kNetSide = kNetSideNames.size();

inline constexpr std::array kNetFieldNames = {
    "rain", "sun", "sand", "snow", "electric", "grassy", "psychic", "misty", "trick_room",
    "weather_turns", "terrain_turns", "trick_room_turns", "turn",
};
inline constexpr size_t kNetField = kNetFieldNames.size();

// Name -> index per id column, fixed by sorted order of the randbats sets when
// data is written and read back from the network file when it is played.
struct NetVocab {
    std::vector<std::string> species, abilities, items, moves;  // [0] = "" (other)
    static NetVocab fromDex(const data::Dex& dex);
    void index();  // fills the lookups below from the names
    int speciesOf(data::SpeciesId id) const;
    int abilityOf(data::AbilityId id) const;
    int itemOf(data::ItemId id) const;
    int moveOf(data::MoveId id) const;

private:
    std::unordered_map<uint32_t, int> speciesAt_, abilityAt_, itemAt_, moveAt_;
};

struct NetInput {
    std::array<std::array<int16_t, kNetIds>, kNetSlots> ids{};
    std::array<std::array<float, kNetMon>, kNetSlots> mon{};
    std::array<std::array<std::array<float, kNetPair>, 6>, kNetSlots> pair{};
    std::array<std::array<float, kNetSide>, 2> side{};
    std::array<float, kNetField> field{};
    // Team index behind each slot (-1 = empty), for the policy targets.
    std::array<int8_t, kNetSlots> team{};
};

void netInput(const SimState& s, const data::Dex& dex, const NetVocab& vocab, NetInput& out);

}  // namespace bot::search
