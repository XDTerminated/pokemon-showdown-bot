#include "battle/opponent_model.h"

#include <algorithm>
#include <random>
#include <unordered_map>
#include <utility>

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

bool roleCompatible(const data::RandbatsRole& role, const ObservedPokemon& mon) {
    for (const auto& moveId : mon.moves) {
        if (!contains(role.moves, moveId)) return false;  // role.moves already ids
    }
    if (!mon.ability.empty() && !containsId(role.abilities, mon.ability)) return false;
    const std::string& itemId = !mon.item.empty() ? mon.item : mon.lastItem;
    if (!itemId.empty() && !containsId(role.items, itemId)) return false;
    if (!mon.teraType.empty() && !contains(role.teraTypes, mon.teraType)) return false;
    return true;
}

bool isAttackMove(const data::MoveData* m) {
    return m && m->category != data::MoveCategory::Status;
}

// Draw a concrete 4-move set from one role's pool, honoring the role-forced-
// move rules of docs/randbats-generation-rules.md (#1/#2): the Tera Blast
// role always runs Tera Blast; setup roles always include their setup move;
// bulky roles include their recovery when the pool has one; every role except
// Bulky Support carries an attack matching its tera type (when the pool
// offers one) and at least 2 attacks. `seed` holds already-revealed moves;
// `teamExcluded` removes ids (Stealth Rock / Sticky Web already covered by a
// teammate) from the RANDOM fill only — forced/seeded moves stay.
std::vector<std::string> drawRoleMoves(const data::RandbatsRole& role,
                                       std::vector<std::string> moves,
                                       const std::string& teraType,
                                       const std::vector<std::string>& teamExcluded,
                                       const data::Dex& dex, std::mt19937& rng) {
    const bool bulkySupport = role.name == "Bulky Support";
    const auto add = [&moves](const std::string& id) {
        if (moves.size() < 4 && !contains(moves, id)) moves.push_back(id);
    };
    if (role.name == "Tera Blast user" && contains(role.moves, "terablast")) {
        add("terablast");
    }
    if (role.name.find("Setup") != std::string::npos) {
        for (const auto& m : role.moves) {
            const data::MoveData* md = dex.move(m);
            if (md && md->selfBoostSum > 0) add(m);
        }
    }
    // Tera-matching attack before recovery: rule 1 holds for every role
    // except Bulky Support, so it must survive even a crowded forced set.
    if (!bulkySupport && !teraType.empty()) {
        bool haveTeraAttack = false;
        for (const auto& m : moves) {
            const data::MoveData* md = dex.move(m);
            if (isAttackMove(md) && (md->type == teraType || m == "terablast")) {
                haveTeraAttack = true;
            }
        }
        if (!haveTeraAttack) {
            for (const auto& m : role.moves) {
                const data::MoveData* md = dex.move(m);
                if (isAttackMove(md) && md->type == teraType) {
                    add(m);
                    break;
                }
            }
        }
    }
    if (role.name.find("Bulky") != std::string::npos) {
        for (const auto& m : role.moves) {
            const data::MoveData* md = dex.move(m);
            if (md && md->heals) add(m);
        }
    }
    const size_t protectedCount = moves.size();  // seeds + forced: never swapped out

    std::vector<std::string> pool;
    for (const auto& m : role.moves) {
        if (!contains(moves, m) && !contains(teamExcluded, m)) pool.push_back(m);
    }
    std::shuffle(pool.begin(), pool.end(), rng);
    for (const auto& m : pool) {
        if (moves.size() >= 4) break;
        moves.push_back(m);
    }

    // >= 2 attacks everywhere but Bulky Support: swap random status filler
    // for unused pool attacks until satisfied (or the pool runs out).
    if (!bulkySupport) {
        const auto attackCount = [&]() {
            int n = 0;
            for (const auto& m : moves) {
                if (isAttackMove(dex.move(m))) ++n;
            }
            return n;
        };
        for (const auto& candidate : pool) {
            if (attackCount() >= 2) break;
            if (contains(moves, candidate) || !isAttackMove(dex.move(candidate))) continue;
            for (size_t i = protectedCount; i < moves.size(); ++i) {
                if (!isAttackMove(dex.move(moves[i]))) {
                    moves[i] = candidate;
                    break;
                }
            }
        }
    }
    return moves;
}

// Species clause spans formes ("Zoroark-Hisui" vs "Zoroark") and sister
// species (Chansey/Blissey): collapse a display name to its family key.
std::string familyKey(const std::string& displayName) {
    std::string id = util::toId(displayName.substr(0, displayName.find('-')));
    if (id == "blissey" || id == "happiny") id = "chansey";
    return id;
}

constexpr const char* kAllTypes[] = {
    "Normal", "Fire",  "Water",   "Electric", "Grass",  "Ice",    "Fighting",
    "Poison", "Ground", "Flying", "Psychic",  "Bug",    "Rock",   "Ghost",
    "Dragon", "Dark",  "Steel",   "Fairy"};

// A revealed move whose self-initiated clicks (BattleState's moveUses ledger)
// have reached randbats max PP (base * 8/5 — randbats hands out full PP Ups)
// cannot be pressed again. Clicks made into our Pressure (moveUsesPressured)
// cost a second PP unless the move only targets the user/its side. std::min
// guards: test-built ObservedPokemon may carry moves without parallel ledgers.
bool ppExhausted(const ObservedPokemon& mon, const std::string& moveId,
                 const data::Dex& dex) {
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
    predicted.level = mon.level();

    const data::RandbatsSet* set = dex.randbats(mon.species);
    if (set) {
        if (set->level > 0) predicted.level = set->level;
        bool firstRole = true;
        bool anyNonFourPool = false;
        for (const auto& role : set->roles) {
            if (!roleCompatible(role, mon)) continue;
            for (const auto& m : role.moves) addUnique(predicted.possibleMoves, m);
            // role.items is COMPLETE, despite looking like a mere fallback
            // pool next to the generator's getItem/getPriorityItem chain: the
            // item a mon is later revealed to hold is in this list 101/102 =
            // 0.990 of the time. A port of that chain was written, wired in and
            // then reverted — it raised coverage by exactly nothing and only
            // widened the candidate set. See tools/sim_fidelity.cpp.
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
                    std::remove_if(predicted.guaranteedMoves.begin(),
                                   predicted.guaranteedMoves.end(),
                                   [&role](const std::string& m) {
                                       return !contains(role.moves, m);
                                   }),
                    predicted.guaranteedMoves.end());
            }
        }
        // Any compatible role whose pool isn't exactly 4 means they might be
        // running a draw we can't pin anything from: no certainty at all.
        // (Revealed moves are seeded separately by the world sampler.)
        if (anyNonFourPool) predicted.guaranteedMoves.clear();
    }

    // Every role got filtered out (stale data / unusual set) or species unknown:
    // trust what we've actually seen.
    if (predicted.possibleMoves.empty()) predicted.possibleMoves = mon.moves;
    if (!mon.ability.empty()) predicted.possibleAbilities = {mon.ability};
    if (!mon.item.empty()) predicted.possibleItems = {mon.item};
    if (!mon.teraType.empty()) predicted.possibleTeraTypes = {mon.teraType};

    // Heavy-Duty Boots inference from hazard chip (foul-play's trick): entering
    // over our hazards without taking chip means Boots (barring Magic Guard);
    // taking chip rules Boots out.
    if (mon.item.empty()) {
        if (mon.tookEntryHazardDamage) {
            predicted.possibleItems.erase(
                std::remove(predicted.possibleItems.begin(), predicted.possibleItems.end(),
                            std::string("heavydutyboots")),
                predicted.possibleItems.end());
        } else if (mon.enteredWithHazards &&
                   contains(predicted.possibleItems, "heavydutyboots") &&
                   !containsId(predicted.possibleAbilities, "magicguard")) {
            predicted.possibleItems = {"heavydutyboots"};
        }
    }

    // A known Choice item locks them into their last-used move until they switch.
    const std::string& knownItem = mon.item;
    if (!mon.lastMove.empty() &&
        (knownItem == "choiceband" || knownItem == "choicespecs" ||
         knownItem == "choicescarf")) {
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

std::vector<std::string> sampleMoveset(const ObservedPokemon& mon, const data::Dex& dex,
                                       std::mt19937& rng) {
    std::vector<std::string> moves = mon.moves;

    // Choice-locked: only the locked move matters until they switch out, and
    // everything revealed is what we know — no speculative fill.
    const bool choiceLocked =
        !mon.lastMove.empty() &&
        (mon.item == "choiceband" || mon.item == "choicespecs" ||
         mon.item == "choicescarf");
    if (!choiceLocked) {
        const data::RandbatsSet* set = dex.randbats(mon.species);
        std::vector<const data::RandbatsRole*> compatible;
        if (set) {
            for (const auto& role : set->roles) {
                if (roleCompatible(role, mon)) compatible.push_back(&role);
            }
        }
        // Species unknown or every role filtered out: revealed moves only.
        if (!compatible.empty()) {
            const data::RandbatsRole& role =
                *compatible[std::uniform_int_distribution<size_t>(
                    0, compatible.size() - 1)(rng)];
            // Role-forced-move rules apply to the draw; the tera type only
            // constrains it once revealed (unrevealed tera is sampled
            // separately per world).
            moves = drawRoleMoves(role, std::move(moves), mon.teraType, {}, dex, rng);
        }
    }
    // Same single-source exhaustion filter as predictSet (see
    // dropExhaustedMoves): a drawn set must not contain a move the ledger
    // proves they can no longer click.
    dropExhaustedMoves(moves, mon, dex);
    return moves;
}

std::vector<SampledOpponent> sampleHiddenTeam(const std::vector<ObservedPokemon>& revealed,
                                              int hiddenCount, const data::Dex& dex,
                                              std::mt19937& rng) {
    std::vector<SampledOpponent> out;
    if (hiddenCount <= 0) return out;

    // Team state the constraints are checked against (revealed + sampled).
    std::vector<std::string> families;
    std::unordered_map<std::string, int> typeCount;  // members per typing
    std::unordered_map<std::string, int> weakCount;  // members weak to atk type
    bool hasSR = false, hasWeb = false, hasTeraBlast = false;
    const auto addTypes = [&](const std::vector<std::string>& types) {
        for (const auto& t : types) ++typeCount[t];
        for (const char* atk : kAllTypes) {
            if (dex.effectiveness(atk, types) > 1.0) ++weakCount[atk];
        }
    };
    const auto noteMoves = [&](const std::vector<std::string>& moves) {
        for (const auto& m : moves) {
            if (m == "stealthrock") hasSR = true;
            if (m == "stickyweb") hasWeb = true;
            if (m == "terablast") hasTeraBlast = true;
        }
    };
    for (const auto& mon : revealed) {
        families.push_back(familyKey(mon.species));
        if (const data::Species* sp = dex.species(mon.species)) addTypes(sp->types);
        noteMoves(mon.moves);
    }

    // Uniform species prior over everything the format can generate.
    std::vector<const std::pair<const std::string, data::RandbatsSet>*> all;
    all.reserve(dex.allRandbats().size());
    for (const auto& kv : dex.allRandbats()) all.push_back(&kv);
    if (all.empty()) return out;

    for (int slot = 0; slot < hiddenCount; ++slot) {
        for (int attempt = 0; attempt < 80; ++attempt) {
            const auto& kv = *all[std::uniform_int_distribution<size_t>(
                0, all.size() - 1)(rng)];
            const data::RandbatsSet& set = kv.second;
            if (set.roles.empty()) continue;
            const data::Species* sp = dex.species(kv.first);
            if (!sp || sp->types.empty()) continue;
            const std::string family = familyKey(sp->name);
            if (contains(families, family)) continue;  // species/sister clause
            // Intrepid Sword / Dauntless Shield users never generate as the
            // lead; only relevant when nothing has been revealed yet.
            if (revealed.empty() && out.empty() &&
                (family == "zacian" || family == "zamazenta")) {
                continue;
            }
            bool ok = true;
            for (const auto& t : sp->types) {  // <= 2 mons per type
                if (typeCount[t] >= 2) ok = false;
            }
            for (const char* atk : kAllTypes) {  // <= 3 weak per shared type
                if (ok && dex.effectiveness(atk, sp->types) > 1.0 &&
                    weakCount[atk] >= 3) {
                    ok = false;
                }
            }
            if (!ok) continue;

            // Role: uniform, minus the Tera Blast role once the team has one.
            std::vector<const data::RandbatsRole*> roles;
            for (const auto& r : set.roles) {
                if (hasTeraBlast && r.name == "Tera Blast user") continue;
                roles.push_back(&r);
            }
            if (roles.empty()) continue;
            const data::RandbatsRole& role = *roles[std::uniform_int_distribution<size_t>(
                0, roles.size() - 1)(rng)];
            std::string tera;
            if (!role.teraTypes.empty()) {
                tera = role.teraTypes[std::uniform_int_distribution<size_t>(
                    0, role.teraTypes.size() - 1)(rng)];
            }
            // One SR setter + one Web setter per team: exclude from the random
            // fill, and reject roles whose pool can't fill a set without them.
            std::vector<std::string> excluded;
            if (hasSR) excluded.push_back("stealthrock");
            if (hasWeb) excluded.push_back("stickyweb");
            int available = 0;
            for (const auto& m : role.moves) {
                if (!contains(excluded, m)) ++available;
            }
            if (available < static_cast<int>(std::min<size_t>(4, role.moves.size()))) {
                continue;
            }
            std::vector<std::string> moves =
                drawRoleMoves(role, {}, tera, excluded, dex, rng);
            bool violates = false;
            for (const auto& ex : excluded) {
                if (contains(moves, ex)) violates = true;
            }
            if (violates) continue;

            SampledOpponent mon;
            mon.species = sp->name;
            mon.level = set.level > 0 ? set.level : 80;
            mon.role = role.name;
            mon.teraType = std::move(tera);
            mon.moves = std::move(moves);
            if (!role.abilities.empty()) {
                mon.ability = util::toId(role.abilities[std::uniform_int_distribution<size_t>(
                    0, role.abilities.size() - 1)(rng)]);
            }
            if (!role.items.empty()) {
                mon.item = util::toId(role.items[std::uniform_int_distribution<size_t>(
                    0, role.items.size() - 1)(rng)]);
            }
            families.push_back(family);
            addTypes(sp->types);
            noteMoves(mon.moves);
            out.push_back(std::move(mon));
            break;
        }
    }
    return out;
}

}  // namespace battle
