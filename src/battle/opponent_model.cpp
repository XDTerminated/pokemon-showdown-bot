#include "battle/opponent_model.h"

#include <algorithm>
#include <cstddef>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>

#include "bot/search/search.h"
#include "util/ids.h"

namespace battle {

namespace {

void addUnique(std::vector<std::string>& list, const std::string& value) {
    if (std::find(list.begin(), list.end(), value) == list.end()) list.push_back(value);
}

bool contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

// Role lists hold display names; compare by id.
bool containsId(const std::vector<std::string>& displayNames, const std::string& id) {
    for (const auto& name : displayNames) {
        if (util::toId(name) == id) return true;
    }
    return false;
}

// Which reveals a compatibility check may IGNORE (S5 relaxation order).
enum Relax : unsigned { kRelaxNone = 0, kRelaxItem = 1, kRelaxAbility = 2, kRelaxTera = 4 };

bool roleCompatible(const data::RandbatsRole& role, const ObservedPokemon& mon,
                    unsigned relax = kRelaxNone) {
    for (const auto& moveId : mon.moves) {
        if (!contains(role.moves, moveId)) return false;  // role.moves already ids
    }
    if (!(relax & kRelaxAbility) && !mon.ability.empty() &&
        !containsId(role.abilities, mon.ability)) {
        return false;
    }
    // Item evidence is the item the SET was generated with: the first item
    // revealed outside a Trick (originalItem). A Tricked-in item says nothing
    // about the set; an item never seen before a Trick leaves no evidence.
    const std::string& itemId = !mon.originalItem.empty() ? mon.originalItem
                                : mon.itemSwapped         ? std::string()
                                : !mon.item.empty()       ? mon.item
                                                          : mon.lastItem;
    if (!(relax & kRelaxItem) && !itemId.empty() && !containsId(role.items, itemId)) return false;
    if (!(relax & kRelaxTera) && !mon.teraType.empty() && !contains(role.teraTypes, mon.teraType)) {
        return false;
    }
    return true;
}

// The roles a revealed mon can be running. Contradictory evidence (a stale
// data file, a wrong Scarf read, an item that reached them from us) used to
// leave NO role and collapse the mon to its revealed moves with no ability
// and no item -- a one-move, no-threat model of a full set (S5). Constraints
// are dropped in order -- item, then ability, then tera -- before the whole
// role list stands in: the revealed MOVES are the one reading that cannot
// be wrong, and the species' role union is the floor for what it can throw.
std::vector<const data::RandbatsRole*> compatibleRoles(const data::RandbatsSet& set,
                                                       const ObservedPokemon& mon) {
    std::vector<const data::RandbatsRole*> out;
    constexpr unsigned kOrder[] = {kRelaxNone, kRelaxItem, kRelaxItem | kRelaxAbility,
                                   kRelaxItem | kRelaxAbility | kRelaxTera};
    // An ability no role lists came with a forme change (Embody Aspect, Tera
    // Shell): it says nothing about the set, so the item still counts.
    bool listed = mon.ability.empty();
    for (const auto& role : set.roles) listed = listed || containsId(role.abilities, mon.ability);
    for (unsigned relax : kOrder) {
        if (!listed) relax |= kRelaxAbility;
        for (const auto& role : set.roles) {
            if (roleCompatible(role, mon, relax)) out.push_back(&role);
        }
        if (!out.empty()) return out;
    }
    for (const auto& role : set.roles) out.push_back(&role);
    return out;
}

// Species clause spans formes ("Zoroark-Hisui" vs "Zoroark") and sister
// species (Chansey/Blissey): collapse a display name to its family key.
std::string familyKey(const std::string& displayName) {
    std::string id = util::toId(displayName.substr(0, displayName.find('-')));
    if (id == "blissey" || id == "happiny") id = "chansey";
    return id;
}
// The generator's baseSpecies bucket (what its forme weight counts).
std::string baseSpeciesKey(const std::string& displayName) {
    return util::toId(displayName.substr(0, displayName.find('-')));
}

constexpr const char* kAllTypes[] = {
    "Normal", "Fire",    "Water", "Electric", "Grass", "Ice",    "Fighting", "Poison", "Ground",
    "Flying", "Psychic", "Bug",   "Rock",     "Ghost", "Dragon", "Dark",     "Steel",  "Fairy"};

// The generated-item evidence roleCompatible reads.
const std::string& generatedItemOf(const ObservedPokemon& mon) {
    static const std::string none;
    return !mon.originalItem.empty() ? mon.originalItem
           : mon.itemSwapped         ? none
           : !mon.item.empty()       ? mon.item
                                     : mon.lastItem;
}

// What the entry hazards say about an unknown item: 1 = it holds Heavy-Duty
// Boots, -1 = it does not, 0 = nothing. Entering over our hazards without a
// chip means Boots (barring Magic Guard); a chip rules them out. Spikes miss an
// ungrounded arrival, Stealth Rock chips everything (S13).
int bootsRead(const ObservedPokemon& mon, const std::vector<std::string>& items,
              const std::vector<std::string>& abilities, const data::Dex& dex) {
    // A consumed or knocked-off item is not re-pinned as held (S6).
    if (!mon.item.empty() || !mon.lastItem.empty()) return 0;
    if (mon.tookEntryHazardDamage) return -1;
    if (!mon.enteredWithHazards || !contains(items, "heavydutyboots") ||
        containsId(abilities, "magicguard")) {
        return 0;
    }
    bool grounded = !containsId(abilities, "levitate") && !contains(items, "airballoon");
    if (const data::Species* sp = dex.species(mon.species)) {
        for (const data::Type t : sp->types) grounded = grounded && t != data::Type::Flying;
    }
    return mon.enteredWithStealthRock || grounded ? 1 : 0;
}

bool isChoice(const std::string& item) {
    return item == "choiceband" || item == "choicespecs" || item == "choicescarf";
}

double binomial(int n, int k) {
    if (k < 0 || k > n) return 0;
    double r = 1;
    for (int i = 1; i <= k; ++i) r = r * (n - k + i) / i;
    return r;
}

// P(reveals | role): the chance the generator's 4-set from this role's
// n-move pool contains the k revealed moves (C(n-k, 4-k) / C(n, 4), 1 for a
// pool of 4), times the tera reveal's. (What the ability and item say is
// measured by the draw itself, sampleRevealedSet.) Enforcement
// makes the true move term non-uniform; this is the documented approximation
// the weighted-worlds average uses (docs/internal/architecture-review Phase 2b).
double revealLikelihood(const data::RandbatsRole& role, const ObservedPokemon& mon) {
    const int n = static_cast<int>(role.moves.size());
    int k = 0;
    for (const auto& m : mon.moves) {
        if (contains(role.moves, m)) ++k;
    }
    double p = 1.0;
    if (n > 4 && k > 0) p *= binomial(n - k, 4 - k) / binomial(n, 4);
    if (!mon.teraType.empty() && contains(role.teraTypes, mon.teraType) &&
        !role.teraTypes.empty()) {
        p /= static_cast<double>(role.teraTypes.size());
    }
    return p;
}

// A revealed move whose self-initiated clicks (BattleState's moveUses ledger)
// have reached randbats max PP (base * 8/5 — randbats hands out full PP Ups)
// cannot be pressed again. Clicks made into our Pressure (moveUsesPressured)
// cost a second PP unless the move only targets the user/its side. std::min
// guards: test-built ObservedPokemon may carry moves without parallel ledgers.
bool ppExhausted(const ObservedPokemon& mon, const std::string& moveId, const data::Dex& dex) {
    // |cant|X|nopp|Move: the server's own proof, whatever the ledger says.
    for (const auto& out : mon.ppOut) {
        if (out == moveId) return true;
    }
    const size_t n = std::min(mon.moves.size(), mon.moveUses.size());
    for (size_t i = 0; i < n; ++i) {
        if (mon.moves[i] != moveId) continue;
        const data::MoveData* md = dex.move(moveId);
        if (md == nullptr || md->maxPp() <= 0) return false;
        int spent = mon.moveUses[i];
        if (!md->targetsSelfOrAlly && i < mon.moveUsesPressured.size()) {
            spent += mon.moveUsesPressured[i];
        }
        return spent >= md->maxPp();
    }
    return false;
}

// Filter applied ONCE, at the source both the search and every heuristic draw
// from — NOT at individual consumers. The first cut bolted it onto two of the
// ~ten consumers of possibleMoves, so unbreakableWall kept charging a
// Skarmory for the Roost it could no longer click and the SimMon threat flags
// disagreed with the moveset next to them. Never returns empty: a mon out of
// everything Struggles, which the sim does not model, and an empty moveset
// reads as harmless to the threat census, sweep penalty and gKO shortcut.
void dropExhaustedMoves(std::vector<std::string>& moves, const ObservedPokemon& mon,
                        const data::Dex& dex) {
    std::vector<std::string> kept;
    kept.reserve(moves.size());
    for (const auto& m : moves) {
        if (!ppExhausted(mon, m, dex)) kept.push_back(m);
    }
    if (!kept.empty() && kept.size() != moves.size()) moves = std::move(kept);
}

}  // namespace

PredictedSet predictSet(const ObservedPokemon& mon, const data::Dex& dex) {
    PredictedSet predicted;

    const data::RandbatsSet* set = dex.randbats(mon.species);
    if (set) {
        bool firstRole = true;
        bool anyNonFourPool = false;
        bool anyRole = false, anyRoleWithItems = false;
        for (const data::RandbatsRole* rolePtr : compatibleRoles(*set, mon)) {
            const data::RandbatsRole& role = *rolePtr;
            anyRole = true;
            if (!role.items.empty()) anyRoleWithItems = true;
            for (const auto& m : role.moves) addUnique(predicted.possibleMoves, m);
            // role.items is COMPLETE, despite looking like a mere fallback
            // pool next to the generator's getItem/getPriorityItem chain: the
            // item a mon is later revealed to hold is in this list 101/102 =
            // 0.990 of the time. A port of that chain was written, wired in and
            // then reverted — it raised coverage by exactly nothing and only
            // widened the candidate set. See tools/cpp/sim_fidelity.cpp.
            for (const auto& i : role.items) addUnique(predicted.possibleItems, util::toId(i));
            for (const auto& a : role.abilities) {
                addUnique(predicted.possibleAbilities, util::toId(a));
            }
            for (const auto& t : role.teraTypes) addUnique(predicted.possibleTeraTypes, t);
            // Guaranteed moves: the intersection across compatible roles — but
            // role.moves is the POOL the generator draws 4 from, so a role only
            // pins its moves with certainty when the pool is exactly 4.
            if (role.moves.size() != 4) {
                anyNonFourPool = true;
                continue;
            }
            if (firstRole) {
                predicted.guaranteedMoves = role.moves;
                firstRole = false;
            } else {
                predicted.guaranteedMoves.erase(
                    std::remove_if(
                        predicted.guaranteedMoves.begin(), predicted.guaranteedMoves.end(),
                        [&role](const std::string& m) { return !contains(role.moves, m); }),
                    predicted.guaranteedMoves.end());
            }
        }
        // Any compatible role whose pool isn't exactly 4 means they might be
        // running a draw we can't pin anything from: no certainty at all.
        // (Revealed moves are seeded separately by the world sampler.)
        if (anyNonFourPool) predicted.guaranteedMoves.clear();
        // An EMPTY item list on every surviving role is the generator saying
        // "no item" (Jumpluff), not "unknown": known itemless.
        predicted.knownItemless = anyRole && !anyRoleWithItems;
    }

    // Species unknown: trust what we've actually seen. The revealed moves are
    // always in the union (a relaxed role fit is a superset of them by
    // construction; a species missing from the data has nothing else).
    for (const auto& m : mon.moves) addUnique(predicted.possibleMoves, m);
    if (!mon.ability.empty()) predicted.possibleAbilities = {mon.ability};
    if (!mon.item.empty()) predicted.possibleItems = {mon.item};
    if (!mon.teraType.empty()) predicted.possibleTeraTypes = {mon.teraType};

    const int boots = bootsRead(mon, predicted.possibleItems, predicted.possibleAbilities, dex);
    auto& items = predicted.possibleItems;
    if (boots > 0) {
        items = {"heavydutyboots"};
    } else if (mon.item.empty() && mon.lastItem.empty()) {
        items.erase(std::remove_if(items.begin(), items.end(),
                                   [&](const std::string& i) {
                                       return (boots < 0 && i == "heavydutyboots") ||
                                              (mon.noChoiceItem && isChoice(i));
                                   }),
                    items.end());
    }

    // A known Choice item locks them into their last-used move until they
    // switch — so only while they are ON the field: a benched Scarf pivot's
    // set is its whole pool again (S12; the bench model collapsed to Volt
    // Switch and read the mon as harmless).
    const std::string& knownItem = mon.item;
    if (mon.active && !mon.lastMove.empty() && !mon.itemNewSinceMove &&
        (knownItem == "choiceband" || knownItem == "choicespecs" || knownItem == "choicescarf")) {
        predicted.possibleMoves = {mon.lastMove};
        predicted.guaranteedMoves = {mon.lastMove};
    }
    // PP exhaustion, LAST so every consumer of possibleMoves sees it —
    // heuristics (unbreakableWall, sweepPenalty, opponentThreat, pickSwitch,
    // the tera gates) and the root SimState alike. guaranteedMoves is left
    // alone: it encodes set MEMBERSHIP ("this move is in its four"), which
    // exhaustion does not change.
    dropExhaustedMoves(predicted.possibleMoves, mon, dex);
    return predicted;
}

bool anyRoleCompatible(const ObservedPokemon& mon, const data::Dex& dex) {
    const data::RandbatsSet* set = dex.randbats(mon.species);
    if (!set) return false;
    for (const auto& role : set->roles) {
        if (roleCompatible(role, mon)) return true;
    }
    return false;
}

bool speedExplainedWithoutScarf(const BattleState& state, const ObservedPokemon& opp,
                                const std::string& firstMoveId, const data::Dex& dex) {
    if (state.trickRoom()) return true;         // order is inverted: the slower mon goes first
    if (!state.weather().empty()) return true;  // Swift Swim / Chlorophyll / Sand Rush / Slush Rush
    if (opp.active && state.opponentBoosts().spe != 0) return true;
    if (opp.status == "par") return true;
    if (state.opponentConditions().tailwind || state.ourConditions().tailwind) return true;
    // Terrain-sourced speed and priority the dex numbers do not carry.
    const std::string& terrain = state.terrain();
    if (terrain == "grassyterrain" && firstMoveId == "grassyglide") return true;
    const PredictedSet predicted = predictSet(opp, dex);
    if (contains(predicted.possibleItems, "boosterenergy")) return true;
    for (const char* a : {"swiftswim", "chlorophyll", "sandrush", "slushrush", "unburden",
                          "quickfeet", "prankster"}) {
        if (containsId(predicted.possibleAbilities, a)) return true;
    }
    if (terrain == "electricterrain") {
        for (const char* a : {"quarkdrive", "surgesurfer"}) {
            if (containsId(predicted.possibleAbilities, a)) return true;
        }
    }
    // Protosynthesis needs sun (weather, above) or Booster Energy (above).
    return false;
}

SampledOpponent sampleRoleSet(const std::string& species, const data::RandbatsRole& role,
                              const std::string& teraType, const std::vector<std::string>& seed,
                              const TeamDetails& team, const data::Dex& dex, std::mt19937& rng) {
    SampledOpponent mon;
    mon.species = species;
    if (const data::Species* s = dex.species(species)) mon.species = s->name;
    if (const data::RandbatsSet* set = dex.randbats(species)) {
        mon.level = set->level > 0 ? set->level : 80;
    }
    mon.role = role.name;
    mon.teraType = teraType;
    GeneratedSet set = generateSet(species, role, seed, "", teraType, team, dex, rng);
    mon.moves = std::move(set.moves);
    mon.ability = std::move(set.ability);
    mon.item = std::move(set.item);
    mon.stats = generatedStats(species, mon.level, mon.moves, mon.ability, mon.item, dex);
    return mon;
}

void noteTeamDetails(TeamDetails& team, const std::vector<std::string>& moves,
                     const std::string& abilityId, const std::string& speciesId,
                     const std::string& role) {
    const auto hasMove = [&](const char* m) { return contains(moves, m); };
    if (abilityId == "drizzle" || hasMove("raindance")) team.rain = true;
    if (abilityId == "drought" || abilityId == "orichalcumpulse" || hasMove("sunnyday")) {
        team.sun = true;
    }
    if (abilityId == "sandstream") team.sand = true;
    if (abilityId == "snowwarning" || hasMove("snowscape") || hasMove("chillyreception")) {
        team.snow = true;
    }
    if (hasMove("healbell")) team.statusCure = true;
    if (hasMove("spikes") || hasMove("ceaselessedge")) ++team.spikes;
    if (hasMove("toxicspikes") || abilityId == "toxicdebris") team.toxicSpikes = true;
    if (hasMove("stealthrock") || hasMove("stoneaxe")) team.stealthRock = true;
    if (hasMove("stickyweb")) team.stickyWeb = true;
    if (hasMove("defog")) team.defog = true;
    if (hasMove("rapidspin") || hasMove("mortalspin")) team.rapidSpin = true;
    if (hasMove("auroraveil") || (hasMove("reflect") && hasMove("lightscreen"))) {
        team.screens = true;
    }
    if (role == "Tera Blast user" || hasMove("terablast") || speciesId == "ogerpon" ||
        speciesId == "ogerponhearthflame" || speciesId == "terapagos") {
        team.teraBlast = true;
    }
}

TeamDetails teamDetailsOf(const std::vector<ObservedPokemon>& revealed,
                          const ObservedPokemon* except) {
    TeamDetails team;
    team.lead = !revealed.empty() && except == &revealed.front();  // no team preview
    for (const auto& mon : revealed) {
        if (&mon == except) continue;
        noteTeamDetails(team, mon.moves, mon.ability, util::toId(mon.species), "");
    }
    return team;
}

SampledRevealed sampleRevealedSet(const ObservedPokemon& mon, const data::Dex& dex,
                                  std::mt19937& rng, const TeamDetails* team) {
    SampledRevealed out;
    out.moves = mon.moves;
    out.ability = mon.ability;
    out.item = mon.item;
    const data::RandbatsSet* set = dex.randbats(mon.species);
    std::vector<const data::RandbatsRole*> compatible;
    if (set) compatible = compatibleRoles(*set, mon);  // relaxed, never empty (S5)
    // Species unknown: revealed info only.
    if (!compatible.empty()) {
        const data::RandbatsRole& role =
            *compatible[std::uniform_int_distribution<size_t>(0, compatible.size() - 1)(rng)];
        out.role = role.name;
        out.likelihood = revealLikelihood(role, mon);
        // The generator's own builder, seeded with the reveals; the tera type
        // only constrains it once revealed (unrevealed tera is sampled
        // separately per world). The sim tracks a Choice lock itself, so the
        // full set is drawn even while locked.
        const TeamDetails none;
        std::vector<std::string> roleItems;
        for (const auto& i : role.items) roleItems.push_back(util::toId(i));
        const std::string& knownItem = generatedItemOf(mon);
        const bool itemCounts = !knownItem.empty() && contains(roleItems, knownItem);
        const bool abilityCounts = !mon.ability.empty() && role.abilities.size() > 1 &&
                                   containsId(role.abilities, mon.ability);
        const int boots = bootsRead(mon, roleItems, role.abilities, dex);
        const bool noChoice = mon.noChoiceItem && knownItem.empty();
        const auto fits = [&](const GeneratedSet& g) {
            if (abilityCounts && g.ability != mon.ability) return false;
            if (itemCounts) return g.item == knownItem;
            if (boots > 0) return g.item == "heavydutyboots";
            return !(boots < 0 && g.item == "heavydutyboots") && !(noChoice && isChoice(g.item));
        };
        // The item follows from the moves, so an item seen (or ruled out) says
        // which moves it has: draw several and keep one that agrees. The share
        // that does is how well this role explains it.
        const bool evidence = itemCounts || abilityCounts || boots != 0 || noChoice;
        const int tries = evidence ? 12 : 1;
        GeneratedSet kept;
        int agreeing = 0;
        for (int i = 0; i < tries; ++i) {
            GeneratedSet g = generateSet(mon.species, role, mon.moves, mon.ability, mon.teraType,
                                         team ? *team : none, dex, rng);
            const bool ok = !evidence || fits(g);
            if (ok) ++agreeing;
            // Each agreeing draw is equally likely to be the one kept.
            if (i == 0 || (ok && std::uniform_int_distribution<int>(1, agreeing)(rng) == 1)) {
                kept = std::move(g);
            }
        }
        if (evidence) out.likelihood *= (agreeing + 0.25) / (tries + 0.5);
        out.moves = std::move(kept.moves);
        if (out.ability.empty()) out.ability = kept.ability;
        // A knocked-off / consumed item is gone: never re-issue one.
        if (out.item.empty() && mon.lastItem.empty()) {
            out.item = boots > 0 ? "heavydutyboots" : kept.item;
            if (agreeing == 0 && (boots < 0 || noChoice)) {
                for (const auto& i : roleItems) {
                    if (!(boots < 0 && i == "heavydutyboots") && !(noChoice && isChoice(i))) {
                        out.item = i;
                    }
                }
            }
            out.itemless = out.item.empty();
        }
        out.stats = generatedStats(mon.species, mon.level(), out.moves, out.ability,
                                   knownItem.empty() ? out.item : knownItem, dex);
    }
    // Same single-source exhaustion filter as predictSet (see
    // dropExhaustedMoves): a drawn set must not contain a move the ledger
    // proves they can no longer click.
    dropExhaustedMoves(out.moves, mon, dex);
    return out;
}

std::vector<std::string> sampleRoleMoves(const ObservedPokemon& mon, const data::RandbatsRole& role,
                                         const data::Dex& dex, std::mt19937& rng,
                                         const TeamDetails* team) {
    const TeamDetails none;
    std::vector<std::string> moves =
        generateMoves(mon.species, role, mon.moves, mon.teraType, team ? *team : none, dex, rng);
    dropExhaustedMoves(moves, mon, dex);
    return moves;
}

std::vector<std::string> sampleMoveset(const ObservedPokemon& mon, const data::Dex& dex,
                                       std::mt19937& rng) {
    return sampleRevealedSet(mon, dex, rng).moves;
}

namespace {

// getPokemonCompatibility (singles): species pairs the generator never puts
// on one team.
bool speciesCompatible(const std::string& id, const std::vector<std::string>& teamIds) {
    static const std::vector<std::string> webSetters = {
        "ariados",    "smeargle", "masquerain", "kricketune", "leavanny",
        "galvantula", "vikavolt", "ribombee",   "araquanid",  "spidops"};
    static const std::vector<std::string> screenSetters = {"meowstic", "grimmsnarl",
                                                           "ninetalesalola", "abomasnow"};
    static const std::vector<std::string> sunSetters = {"ninetales", "torkoal", "groudon",
                                                        "koraidon"};
    static const std::vector<std::pair<std::vector<std::string>, std::vector<std::string>>> pairs =
        {{{"blissey"}, {"chansey"}},
         {{"illumise"}, {"volbeat"}},
         {webSetters, webSetters},
         {screenSetters, screenSetters},
         {{"toxicroak"}, sunSetters}};
    for (const auto& pr : pairs) {
        if (contains(pr.second, id)) {
            for (const auto& t : teamIds) {
                if (contains(pr.first, t)) return false;
            }
        }
        if (contains(pr.first, id)) {
            for (const auto& t : teamIds) {
                if (contains(pr.second, t)) return false;
            }
        }
    }
    return true;
}

bool hasDrySkinOrFluffy(const std::vector<std::string>& abilityIds) {
    return contains(abilityIds, "dryskin") || contains(abilityIds, "fluffy");
}

}  // namespace

std::vector<SampledOpponent> sampleHiddenTeam(const std::vector<ObservedPokemon>& revealed,
                                              int hiddenCount, const data::Dex& dex,
                                              std::mt19937& rng) {
    std::vector<SampledOpponent> out;
    if (hiddenCount <= 0) return out;

    // Team state the generator's constraints are checked against (revealed +
    // sampled): randomTeam's typeCount / typeWeaknesses / typeDoubleWeaknesses
    // / Freeze-Dry / level-100 counters, teamDetails, and the species pairs.
    std::vector<std::string> families, speciesIds;
    std::unordered_map<std::string, int> typeCount;   // members per typing
    std::unordered_map<std::string, int> weakCount;   // members weak to atk type
    std::unordered_map<std::string, int> doubleWeak;  // members 4x weak to atk type
    int freezeDryWeak = 0, level100 = 0;
    TeamDetails team;
    const auto weakToFreezeDry = [&](const data::TypeList& types) {
        const double ice = dex.effectiveness(data::Type::Ice, types);
        return ice > 1.0 || (ice > 0.3 && types.has(data::Type::Water));
    };
    const auto fireNeutral = [&](const data::TypeList& types) {
        const double f = dex.effectiveness(data::Type::Fire, types);
        return f > 0.9 && f < 1.1;
    };
    const auto addMember = [&](const data::Species& sp, const std::string& abilityId,
                               const std::vector<std::string>& abilityUnion, int level) {
        for (const data::Type t : sp.types) ++typeCount[std::string(data::typeName(t))];
        for (const char* atk : kAllTypes) {
            const double e = dex.effectiveness(atk, sp.types);
            if (e > 1.0) ++weakCount[atk];
            if (e > 2.0) ++doubleWeak[atk];
        }
        // Dry Skin / Fluffy count as a Fire weakness (the drawn ability when
        // known, else any role carrying it).
        const bool dsf = !abilityId.empty() ? (abilityId == "dryskin" || abilityId == "fluffy")
                                            : hasDrySkinOrFluffy(abilityUnion);
        if (dsf && fireNeutral(sp.types)) ++weakCount["Fire"];
        if (weakToFreezeDry(sp.types)) ++freezeDryWeak;
        if (level == 100) ++level100;
    };
    for (const auto& mon : revealed) {
        families.push_back(familyKey(mon.species));
        speciesIds.push_back(util::toId(mon.species));
        std::vector<std::string> abilityUnion;
        int level = 0;
        if (const data::RandbatsSet* set = dex.randbats(mon.species)) {
            level = set->level;
            for (const auto& r : set->roles) {
                for (const auto& a : r.abilities) addUnique(abilityUnion, util::toId(a));
            }
        }
        if (const data::Species* sp = dex.species(mon.species)) {
            addMember(*sp, mon.ability, abilityUnion, level);
        }
        noteTeamDetails(team, mon.moves, mon.ability, util::toId(mon.species), "");
    }

    // Species prior: the generator's base-species draw — each base species
    // weighted min(ceil(formes / 3), 3) (Squawkabilly 1), then a uniform
    // forme. A flat draw over the 509 forme keys handed Arceus (18 keys) 3.5%
    // of every hidden slot; a flat family draw under-weighted it 3x.
    using SetEntry = std::pair<const std::string, data::RandbatsSet>;
    std::vector<std::string> familyNames;
    std::vector<double> familyWeights;
    std::unordered_map<std::string, std::vector<const SetEntry*>> byFamily;
    std::unordered_map<std::string, int> formesPerBase;
    for (const auto& kv : dex.allRandbats()) {
        const data::Species* sp = dex.species(kv.first);
        if (!sp || sp->types.empty() || kv.second.roles.empty()) continue;
        byFamily[familyKey(sp->name)].push_back(&kv);
        ++formesPerBase[baseSpeciesKey(sp->name)];
    }
    for (auto& [family, formes] : byFamily) {
        // Deterministic order for a fixed seed (unordered_map iteration is not).
        std::sort(formes.begin(), formes.end(),
                  [](const SetEntry* a, const SetEntry* b) { return a->first < b->first; });
        std::vector<std::string> seen;
        double w = 0;
        for (const SetEntry* e : formes) {
            const std::string base = baseSpeciesKey(dex.species(e->first)->name);
            if (contains(seen, base)) continue;
            seen.push_back(base);
            const int n = formesPerBase[base];
            w += base == "squawkabilly" ? 1 : std::min(3, (n + 2) / 3);
        }
        familyNames.push_back(family);
        familyWeights.push_back(w);
    }
    if (familyNames.empty()) return out;
    {
        std::vector<size_t> idx(familyNames.size());
        for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
        std::sort(idx.begin(), idx.end(),
                  [&](size_t a, size_t b) { return familyNames[a] < familyNames[b]; });
        std::vector<std::string> n2;
        std::vector<double> w2;
        for (size_t i : idx) {
            n2.push_back(familyNames[i]);
            w2.push_back(familyWeights[i]);
        }
        familyNames.swap(n2);
        familyWeights.swap(w2);
    }
    std::discrete_distribution<size_t> familyDist(familyWeights.begin(), familyWeights.end());

    for (int slot = 0; slot < hiddenCount; ++slot) {
        for (int attempt = 0; attempt < 120; ++attempt) {
            const std::string& family = familyNames[familyDist(rng)];
            if (contains(families, family)) continue;  // species/sister clause
            const auto& formes = byFamily[family];
            const auto& kv =
                *formes[std::uniform_int_distribution<size_t>(0, formes.size() - 1)(rng)];
            const data::RandbatsSet& set = kv.second;
            const data::Species* sp = dex.species(kv.first);
            // (Greninja's entry carries the Battle Bond role: see Dex::load.)
            if (!sp || kv.first == "greninjabond") continue;
            const std::string id = util::toId(sp->name);
            // Ogerpon / Terapagos count as Tera Blast users.
            if ((id == "ogerpon" || id == "ogerponhearthflame" || id == "terapagos") &&
                team.teraBlast) {
                continue;
            }
            bool ok = true;
            for (const data::Type t : sp->types) {  // <= 2 mons per type
                if (typeCount[std::string(data::typeName(t))] >= 2) ok = false;
            }
            for (const char* atk : kAllTypes) {  // <= 3 weak, <= 1 double weak
                const double e = dex.effectiveness(atk, sp->types);
                if (e > 1.0 && weakCount[atk] >= 3) ok = false;
                if (e > 2.0 && doubleWeak[atk] >= 1) ok = false;
            }
            std::vector<std::string> abilityUnion;
            for (const auto& r : set.roles) {
                for (const auto& a : r.abilities) addUnique(abilityUnion, util::toId(a));
            }
            if (ok && hasDrySkinOrFluffy(abilityUnion) && fireNeutral(sp->types) &&
                weakCount["Fire"] >= 3) {
                ok = false;
            }
            if (ok && weakToFreezeDry(sp->types) && freezeDryWeak >= 4) ok = false;
            if (ok && set.level == 100 && level100 >= 1) ok = false;
            if (ok && !speciesCompatible(id, speciesIds)) ok = false;
            if (!ok) continue;

            // Role: uniform, minus the Tera Blast role once the team has one.
            std::vector<const data::RandbatsRole*> roles;
            for (const auto& r : set.roles) {
                if (team.teraBlast && r.name == "Tera Blast user") continue;
                roles.push_back(&r);
            }
            if (roles.empty()) continue;
            const data::RandbatsRole& role =
                *roles[std::uniform_int_distribution<size_t>(0, roles.size() - 1)(rng)];
            std::string tera;
            if (!role.teraTypes.empty()) {
                tera = role.teraTypes[std::uniform_int_distribution<size_t>(
                    0, role.teraTypes.size() - 1)(rng)];
            }
            SampledOpponent mon = sampleRoleSet(sp->name, role, tera, {}, team, dex, rng);
            families.push_back(family);
            speciesIds.push_back(id);
            addMember(*sp, mon.ability, abilityUnion, set.level);
            noteTeamDetails(team, mon.moves, mon.ability, id, role.name);
            out.push_back(std::move(mon));
            break;
        }
    }
    return out;
}

}  // namespace battle
