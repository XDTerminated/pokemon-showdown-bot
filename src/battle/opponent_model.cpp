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

// ---------------------------------------------------------------------------
// The generator's moveset builder, ported from the vendored server's
// data/random-battles/gen9/teams.ts (randomMoveset / addMove / cullMovePool /
// incompatibleMoves / queryMoves / getMoveType and the per-type enforcement
// checkers) for gen 9 SINGLES randbats. Doubles-only rules and roles are
// omitted. Every table below is the generator's, verbatim; tools/
// sampler_check.cpp measures the port against a 30k-team sample of the real
// generator (docs/internal/sampler-validation-2026-08-26.md).
// ---------------------------------------------------------------------------
namespace gen {

using Ids = std::vector<std::string>;

const Ids kRecovery = {"healorder", "milkdrink", "moonlight",  "morningsun",  "recover",  "roost",
                       "shoreup",   "slackoff",  "softboiled", "strengthsap", "synthesis"};
const Ids kPhysicalSetup = {"bellydrum",    "bulkup",      "coil",   "curse",
                            "dragondance",  "honeclaws",   "howl",   "meditate",
                            "poweruppunch", "swordsdance", "tidyup", "victorydance"};
const Ids kSpeedSetup = {"agility",    "autotomize", "flamecharge",
                         "rockpolish", "snowscape",  "trailblaze"};
const Ids kSetup = {"acidarmor",   "agility",        "autotomize", "bellydrum",   "bulkup",
                    "calmmind",    "clangoroussoul", "coil",       "cosmicpower", "curse",
                    "dragondance", "flamecharge",    "growth",     "honeclaws",   "howl",
                    "irondefense", "meditate",       "nastyplot",  "noretreat",   "poweruppunch",
                    "quiverdance", "rockpolish",     "shellsmash", "shelter",     "shiftgear",
                    "swordsdance", "tailglow",       "takeheart",  "tidyup",      "trailblaze",
                    "workup",      "victorydance"};
// The generator's NO_STAB list: never picked to satisfy a STAB / tera-STAB rule.
const Ids kNoStab = {
    "acidspray",   "accelerock",  "aquajet",       "bounce",      "breakingswipe", "bulletpunch",
    "chatter",     "chloroblast", "clearsmog",     "covet",       "dragontail",    "doomdesire",
    "electroweb",  "eruption",    "explosion",     "fakeout",     "feint",         "flamecharge",
    "flipturn",    "futuresight", "grassyglide",   "iceshard",    "icywind",       "incinerate",
    "infestation", "machpunch",   "meteorbeam",    "mortalspin",  "nuzzle",        "pluck",
    "pursuit",     "quickattack", "rapidspin",     "reversal",    "selfdestruct",  "shadowsneak",
    "skydrop",     "snarl",       "strugglebug",   "suckerpunch", "trailblaze",    "uturn",
    "vacuumwave",  "voltswitch",  "watershuriken", "waterspout"};
const Ids kHazards = {"spikes", "stealthrock", "stickyweb", "toxicspikes"};
const Ids kPivot = {"chillyreception", "flipturn", "partingshot", "shedtail",
                    "teleport",        "uturn",    "voltswitch"};
const std::vector<std::pair<std::string, std::string>> kMovePairs = {{"lightscreen", "reflect"},
                                                                     {"sleeptalk", "rest"},
                                                                     {"protect", "wish"},
                                                                     {"leechseed", "protect"},
                                                                     {"leechseed", "substitute"}};
const Ids kPriorityPokemon = {"breloom", "brutebonnet", "cacturne", "honchkrow",
                              "mimikyu", "ragingbolt",  "scizor"};
// Moves whose power comes from a basePowerCallback with basePower 0 in the
// data (the generator's `move.basePower || move.basePowerCallback`).
const Ids kCallbackPower = {"beatup",    "crushgrip", "electroball",  "flail",     "frustration",
                            "grassknot", "gyroball",  "hardpress",    "heatcrash", "heavyslam",
                            "lowkick",   "pikapapow", "punishment",   "return",    "reversal",
                            "spitup",    "trumpcard", "veeveevolley", "wringout"};

bool in(const Ids& list, const std::string& id) {
    return std::find(list.begin(), list.end(), id) != list.end();
}
void erase(Ids& list, const std::string& id) {
    list.erase(std::remove(list.begin(), list.end(), id), list.end());
}

// The species facts the builder reads.
struct SpeciesInfo {
    std::string id;    // "taurospaldeacombat"
    std::string name;  // "Tauros-Paldea-Combat"
    std::vector<std::string> types;
    int baseAtk = 0;
};

bool hasPower(const data::MoveData* md, const std::string& id) {
    return md && (md->basePower > 0 || in(kCallbackPower, id));
}
bool fixedDamage(const data::MoveData* md) {
    return md && (md->damageIsLevel || md->fixedDamage > 0);
}

// getMoveType: the type a move counts as for STAB / coverage enforcement.
std::string moveType(const std::string& id, const data::MoveData* md, const SpeciesInfo& sp,
                     const std::vector<std::string>& abilities, const std::string& teraType) {
    if (id == "terablast") return teraType;
    if (id == "judgment" || id == "multiattack" || id == "revelationdance") {
        return sp.types.empty() ? std::string() : sp.types[0];
    }
    if (id == "ragingbull" && sp.name.rfind("Tauros-Paldea", 0) == 0) {
        if (sp.name.size() >= 6 && sp.name.compare(sp.name.size() - 6, 6, "Combat") == 0) {
            return "Fighting";
        }
        if (sp.name.size() >= 5 && sp.name.compare(sp.name.size() - 5, 5, "Blaze") == 0) {
            return "Fire";
        }
        if (sp.name.size() >= 4 && sp.name.compare(sp.name.size() - 4, 4, "Aqua") == 0) {
            return "Water";
        }
    }
    if (id == "ivycudgel" && sp.name.rfind("Ogerpon", 0) == 0) {
        if (sp.name.find("Wellspring") != std::string::npos) return "Water";
        if (sp.name.find("Hearthflame") != std::string::npos) return "Fire";
        if (sp.name.find("Cornerstone") != std::string::npos) return "Rock";
    }
    const std::string type = md ? std::string(data::typeName(md->type)) : std::string();
    if (type == "Normal") {
        if (contains(abilities, "Aerilate")) return "Flying";
        if (contains(abilities, "Galvanize")) return "Electric";
        if (contains(abilities, "Pixilate")) return "Fairy";
        if (contains(abilities, "Refrigerate")) return "Ice";
    }
    return type;
}

// queryMoves: the counter the culls and checkers read.
struct Counter {
    std::unordered_map<std::string, int> n;  // per type, "stab", "stabtera", "Physical", ...
    int damagingMoves = 0;
    std::string firstDamagingRawType;  // the coverage rule reads move.type, not getMoveType
    int get(const std::string& k) const {
        auto it = n.find(k);
        return it == n.end() ? 0 : it->second;
    }
};

Counter queryMoves(const Ids& moves, const SpeciesInfo& sp, const std::string& teraType,
                   const std::vector<std::string>& abilities, const data::Dex& dex) {
    Counter c;
    for (const auto& id : moves) {
        const data::MoveData* md = dex.move(id);
        const std::string mt = moveType(id, md, sp, abilities, teraType);
        const auto noteDamaging = [&]() {
            if (c.damagingMoves++ == 0) {
                c.firstDamagingRawType = md ? std::string(data::typeName(md->type)) : "";
            }
        };
        if (fixedDamage(md)) {
            c.n["damage"]++;
            noteDamaging();
        } else if (md) {
            c.n[md->category == data::MoveCategory::Physical  ? "Physical"
                : md->category == data::MoveCategory::Special ? "Special"
                                                              : "Status"]++;
        }
        if (hasPower(md, id)) {
            const bool priorityMon = in(kPriorityPokemon, sp.id) && md->priority > 0;
            if (!in(kNoStab, id) || priorityMon) {
                c.n[mt]++;
                if (contains(sp.types, mt)) c.n["stab"]++;
                if (teraType == mt) c.n["stabtera"]++;
                noteDamaging();
            }
            if (md->priority > 0 || (id == "grassyglide" && contains(abilities, "Grassy Surge"))) {
                c.n["priority"]++;
            }
        }
        if (in(kRecovery, id)) c.n["recovery"]++;
        if (in(kPhysicalSetup, id)) c.n["physicalsetup"]++;
        if (in(kSpeedSetup, id)) c.n["speedsetup"]++;
        if (in(kSetup, id)) c.n["setup"]++;
        if (in(kHazards, id)) c.n["hazards"]++;
    }
    return c;
}

struct Builder {
    const SpeciesInfo& sp;
    const std::vector<std::string>& abilities;  // display names
    const std::string& teraType;
    const std::string& role;
    const TeamDetails& team;
    const data::Dex& dex;
    std::mt19937& rng;
    Ids moves;  // insertion order = the generator's Set iteration order
    Ids pool;
    Counter counter;

    bool full() const { return moves.size() + pool.size() <= 4; }

    template <class T>
    const T& sample(const std::vector<T>& v) {
        return v[std::uniform_int_distribution<size_t>(0, v.size() - 1)(rng)];
    }
    std::string sampleNoReplace(Ids& v) {
        const size_t i = std::uniform_int_distribution<size_t>(0, v.size() - 1)(rng);
        std::string out = v[i];
        v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
        return out;
    }

    // incompatibleMoves: a chosen move from one side removes the other side
    // from the pool (stopping as soon as the pool no longer exceeds a set).
    void incompatible(const Ids& a, const Ids& b) {
        if (full()) return;
        for (size_t i = 0; i < moves.size(); ++i) {
            const std::string m1 = moves[i];
            if (in(b, m1)) {
                for (const auto& m2 : a) {
                    if (m1 != m2 && in(pool, m2)) {
                        erase(pool, m2);
                        if (full()) return;
                    }
                }
            }
            if (in(a, m1)) {
                for (const auto& m2 : b) {
                    if (m1 != m2 && in(pool, m2)) {
                        erase(pool, m2);
                        if (full()) return;
                    }
                }
            }
        }
    }
    void incompatible(const std::string& a, const Ids& b) { incompatible(Ids{a}, b); }
    void incompatible(const Ids& a, const std::string& b) { incompatible(a, Ids{b}); }
    void incompatible(const std::string& a, const std::string& b) { incompatible(Ids{a}, Ids{b}); }

    void cull() {
        if (full()) return;
        // Two unfilled slots and exactly one unpaired pool move: cull it.
        if (moves.size() == 2) {
            Ids unpaired = pool;
            for (const auto& pr : kMovePairs) {
                if (in(pool, pr.first) && in(pool, pr.second)) {
                    erase(unpaired, pr.first);
                    erase(unpaired, pr.second);
                }
            }
            if (unpaired.size() == 1) erase(pool, unpaired[0]);
        }
        // One slot left: a pair needs two.
        if (moves.size() == 3) {
            for (const auto& pr : kMovePairs) {
                if (in(pool, pr.first) && in(pool, pr.second)) {
                    erase(pool, pr.first);
                    erase(pool, pr.second);
                }
            }
        }
        // Team-based culls.
        if (team.screens) {
            erase(pool, "auroraveil");
            if (pool.size() >= 6) {
                erase(pool, "reflect");
                erase(pool, "lightscreen");
            }
        }
        if (team.stickyWeb) {
            erase(pool, "stickyweb");
            if (full()) return;
        }
        if (team.stealthRock) {
            erase(pool, "stealthrock");
            if (full()) return;
        }
        if (team.defog || team.rapidSpin) {
            erase(pool, "defog");
            erase(pool, "rapidspin");
            if (full()) return;
        }
        if (team.toxicSpikes) {
            erase(pool, "toxicspikes");
            if (full()) return;
        }
        if (team.spikes >= 2) {
            erase(pool, "spikes");
            if (full()) return;
        }
        if (team.statusCure) {
            erase(pool, "healbell");
            if (full()) return;
        }

        // General incompatibilities (the generator's table, in its order).
        Ids statusMoves;
        for (const auto& m : moves) {
            const data::MoveData* md = dex.move(m);
            if (md && md->category == data::MoveCategory::Status) statusMoves.push_back(m);
        }
        // [statusMoves, [...]]: any status move already chosen removes the
        // three; those three chosen remove every status move in the pool.
        {
            Ids poolStatus;
            for (const auto& m : pool) {
                const data::MoveData* md = dex.move(m);
                if (md && md->category == data::MoveCategory::Status) poolStatus.push_back(m);
            }
            Ids allStatus = statusMoves;
            for (const auto& m : poolStatus) allStatus.push_back(m);
            incompatible(allStatus, Ids{"healingwish", "switcheroo", "trick"});
        }
        incompatible(kSetup, kPivot);
        incompatible(kSetup, kHazards);
        incompatible(kSetup, Ids{"defog", "nuzzle", "toxic", "yawn", "haze"});
        incompatible(kPhysicalSetup, kPhysicalSetup);
        incompatible("substitute", kPivot);
        incompatible(kSpeedSetup, Ids{"aquajet", "rest", "trickroom"});
        incompatible("curse", Ids{"irondefense", "rapidspin"});
        incompatible("dragondance", "dracometeor");
        incompatible("yawn", "roar");
        incompatible("trick", "uturn");
        incompatible(Ids{"psychic", "psychicnoise"}, Ids{"psyshock", "psychicnoise"});
        incompatible("surf", "hydropump");
        incompatible("liquidation", "wavecrash");
        incompatible("aquajet", "flipturn");
        incompatible("gigadrain", "leafstorm");
        incompatible("powerwhip", "hornleech");
        incompatible("airslash", "hurricane");
        incompatible("knockoff", "foulplay");
        incompatible("throatchop", Ids{"crunch", "lashout"});
        incompatible("doubleedge", Ids{"bodyslam", "headbutt"});
        incompatible(Ids{"fireblast", "magmastorm"},
                     Ids{"fierydance", "flamethrower", "lavaplume"});
        incompatible("thunderpunch", "wildcharge");
        incompatible("thunderbolt", "discharge");
        incompatible("gunkshot", Ids{"direclaw", "poisonjab", "sludgebomb"});
        incompatible("aurasphere", "focusblast");
        incompatible("closecombat", "drainpunch");
        incompatible(Ids{"dragonpulse", "spacialrend"}, "dracometeor");
        incompatible("dragonclaw", "outrage");
        incompatible("heavyslam", "flashcannon");
        incompatible("alluringvoice", "dazzlinggleam");
        incompatible("taunt", "disable");
        incompatible(Ids{"thunderwave", "toxic"}, Ids{"thunderwave", "willowisp"});
        incompatible(Ids{"thunderwave", "toxic", "willowisp"}, "toxicspikes");
        incompatible("nastyplot", Ids{"rockslide", "knockoff"});
        incompatible("switcheroo", "fakeout");
        incompatible("toxic", "clearsmog");
        incompatible("healbell", "stealthrock");
        incompatible("mirrorcoat", Ids{"hydropump", "bodypress"});

        if (!contains(sp.types, "Ice")) incompatible("icebeam", "icywind");
        incompatible("taunt", "encore");  // singles
        if (!contains(sp.types, "Dark") && teraType != "Dark")
            incompatible("knockoff", "suckerpunch");
        if (!contains(abilities, "Prankster")) incompatible("thunderwave", "yawn");
        if (sp.id == "barraskewda") {
            incompatible(Ids{"psychicfangs", "throatchop"}, Ids{"poisonjab", "throatchop"});
        }
        if (sp.id == "quagsire") incompatible("spikes", "icebeam");
        if (sp.id == "cyclizar") incompatible("taunt", "knockoff");
        if (sp.id == "camerupt") incompatible("roar", "willowisp");
        if (sp.id == "coalossal") incompatible("flamethrower", "overheat");
    }

    void add(const std::string& id) {
        if (!contains(moves, id)) moves.push_back(id);
        erase(pool, id);
        counter = queryMoves(moves, sp, teraType, abilities, dex);
        cull();
    }

    // The per-type enforcement checkers (moveEnforcementCheckers).
    bool checker(const std::string& type) {
        if (type == "Bug") {
            return in(pool, "megahorn") || in(pool, "xscissor") ||
                   (!counter.get("Bug") &&
                    (contains(sp.types, "Electric") || contains(sp.types, "Psychic")));
        }
        if (type == "Dark") {
            if (counter.get("Dark") < 2 && in(kPriorityPokemon, sp.id) && role == "Wallbreaker") {
                return true;
            }
            return !counter.get("Dark");
        }
        if (type == "Grass") {
            return !counter.get("Grass") &&
                   (in(pool, "leafstorm") || sp.baseAtk >= 100 || contains(sp.types, "Electric") ||
                    contains(abilities, "Seed Sower"));
        }
        if (type == "Ice") {
            return in(pool, "freezedry") || in(pool, "blizzard") || !counter.get("Ice");
        }
        if (type == "Normal") return in(pool, "boomburst") || in(pool, "hypervoice");
        if (type == "Poison") {
            if (contains(sp.types, "Ground")) return false;
            return !counter.get("Poison");
        }
        if (type == "Psychic") {
            if (sp.id == "bruxish" && in(pool, "psychicfangs")) return true;
            if (sp.id == "hoopaunbound" && in(pool, "psychic")) return true;
            if (contains(sp.types, "Dark") || contains(sp.types, "Steel") ||
                contains(sp.types, "Water")) {
                return false;
            }
            return !counter.get("Psychic");
        }
        if (type == "Rock") return !counter.get("Rock") && sp.baseAtk >= 80;
        if (type == "Steel") {
            return !counter.get("Steel") &&
                   (sp.baseAtk >= 90 || in(pool, "gigatonhammer") || in(pool, "makeitrain"));
        }
        if (type == "Water") return !counter.get("Water") && !contains(sp.types, "Ground");
        // Dragon, Electric, Fairy, Fighting, Fire, Flying, Ghost, Ground
        return !counter.get(type);
    }

    Ids stabMovesOf(const std::string& type) {
        Ids out;
        for (const auto& m : pool) {
            const data::MoveData* md = dex.move(m);
            if (!in(kNoStab, m) && hasPower(md, m) &&
                moveType(m, md, sp, abilities, teraType) == type) {
                out.push_back(m);
            }
        }
        return out;
    }

    // randomMoveset: seeds (the revealed moves) go in first through the same
    // add() so the culls see them, then the enforcement chain, then the
    // random fill with MOVE_PAIRS.
    Ids build(const Ids& seeds) {
        counter = queryMoves(moves, sp, teraType, abilities, dex);
        for (const auto& s : seeds) {
            if (contains(moves, s)) continue;
            if (in(pool, s)) {
                add(s);
            } else {
                moves.push_back(s);  // outside the pool (relaxed role): kept, never culled
                counter = queryMoves(moves, sp, teraType, abilities, dex);
            }
        }
        cull();
        if (full()) {
            for (const auto& m : pool) {
                if (!contains(moves, m)) moves.push_back(m);
            }
            pool.clear();
            return moves;
        }
        if (role == "Tera Blast user" && in(pool, "terablast")) add("terablast");
        if (in(pool, "facade") && contains(abilities, "Guts")) add("facade");
        for (const char* m : {"nightshade", "revelationdance", "revivalblessing", "stickyweb"}) {
            if (in(pool, m)) add(m);
        }
        if (role == "Bulky Support" && !team.defog && !team.rapidSpin) {
            if (in(pool, "rapidspin")) add("rapidspin");
            if (in(pool, "defog")) add("defog");
        }
        if (!team.screens && in(pool, "auroraveil")) add("auroraveil");
        if (sp.types.size() == 1 && (sp.types[0] == "Normal" || sp.types[0] == "Fighting")) {
            if (in(pool, "knockoff")) add("knockoff");
        }
        if (sp.id == "smeargle" && in(pool, "spore")) add("spore");
        // STAB priority.
        if (role == "Bulky Attacker" || role == "Bulky Setup" || role == "Wallbreaker" ||
            in(kPriorityPokemon, sp.id)) {
            Ids priorityMoves;
            for (const auto& m : pool) {
                const data::MoveData* md = dex.move(m);
                if (!md) continue;
                const std::string mt = moveType(m, md, sp, abilities, teraType);
                if (contains(sp.types, mt) &&
                    (md->priority > 0 ||
                     (m == "grassyglide" && contains(abilities, "Grassy Surge"))) &&
                    hasPower(md, m)) {
                    priorityMoves.push_back(m);
                }
            }
            if (!priorityMoves.empty()) add(sample(priorityMoves));
        }
        // STAB per type: the candidate list is built ONCE, the checker
        // re-runs after every add (Normal's never looks at the counter, so
        // every Normal STAB candidate goes in).
        for (const auto& type : sp.types) {
            Ids stab = stabMovesOf(type);
            while (checker(type)) {
                if (stab.empty()) break;
                add(sampleNoReplace(stab));
            }
        }
        // Tera STAB.
        if (!counter.get("stabtera") && role != "Bulky Support") {
            const Ids stab = stabMovesOf(teraType);
            if (!stab.empty()) add(sample(stab));
        }
        // Any STAB at all.
        if (!counter.get("stab")) {
            Ids stab;
            for (const auto& m : pool) {
                const data::MoveData* md = dex.move(m);
                if (!in(kNoStab, m) && hasPower(md, m) &&
                    contains(sp.types, moveType(m, md, sp, abilities, teraType))) {
                    stab.push_back(m);
                }
            }
            if (!stab.empty()) add(sample(stab));
        }
        // Recovery.
        if (role == "Bulky Support" || role == "Bulky Attacker" || role == "Bulky Setup") {
            Ids rec;
            for (const auto& m : pool) {
                if (in(kRecovery, m)) rec.push_back(m);
            }
            if (!rec.empty()) add(sample(rec));
        }
        // AV Pivot.
        if (role == "AV Pivot") {
            Ids piv;
            for (const auto& m : pool) {
                if (m == "uturn" || m == "voltswitch") piv.push_back(m);
            }
            if (!piv.empty()) add(sample(piv));
        }
        // Setup: a non-Speed setup move first, else any.
        if (role.find("Setup") != std::string::npos || role == "Tera Blast user") {
            Ids nonSpeed, any;
            for (const auto& m : pool) {
                if (!in(kSetup, m)) continue;
                any.push_back(m);
                if (!in(kSpeedSetup, m)) nonSpeed.push_back(m);
            }
            if (!nonSpeed.empty()) {
                add(sample(nonSpeed));
            } else if (!any.empty()) {
                add(sample(any));
            }
        }
        // An attack outside the NO_STAB list when nothing damaging is in.
        if (counter.damagingMoves == 0) {
            Ids attacks;
            for (const auto& m : pool) {
                const data::MoveData* md = dex.move(m);
                if (!in(kNoStab, m) && md && md->category != data::MoveCategory::Status) {
                    attacks.push_back(m);
                }
            }
            if (!attacks.empty()) add(sample(attacks));
        }
        // Coverage: a second attack of a different type.
        if (role != "AV Pivot" && role != "Fast Support" && role != "Bulky Support" &&
            counter.damagingMoves == 1) {
            Ids cov;
            for (const auto& m : pool) {
                const data::MoveData* md = dex.move(m);
                if (!in(kNoStab, m) && hasPower(md, m) &&
                    moveType(m, md, sp, abilities, teraType) != counter.firstDamagingRawType) {
                    cov.push_back(m);
                }
            }
            if (!cov.empty()) add(sample(cov));
        }
        // Random fill, honoring MOVE_PAIRS.
        while (moves.size() < 4 && !pool.empty()) {
            if (full()) {
                for (const auto& m : pool) {
                    if (!contains(moves, m)) moves.push_back(m);
                }
                pool.clear();
                break;
            }
            const std::string id = sample(pool);
            add(id);
            for (const auto& pr : kMovePairs) {
                if (id == pr.first && in(pool, pr.second)) add(pr.second);
                if (id == pr.second && in(pool, pr.first)) add(pr.first);
            }
        }
        return moves;
    }
};

}  // namespace gen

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

// The generator's per-role ability draw: getAbility's moves x team-details
// rule chain, marginalized per role into data/gen9_role_abilities.json
// (tools/js/gen_sample.js); uniform where the table has nothing.
std::string drawAbility(const data::RandbatsRole& role, std::mt19937& rng) {
    if (role.abilities.empty()) return "";
    if (role.abilityWeights.size() == role.abilities.size()) {
        std::discrete_distribution<size_t> dist(role.abilityWeights.begin(),
                                                role.abilityWeights.end());
        return util::toId(role.abilities[dist(rng)]);
    }
    return util::toId(
        role.abilities[std::uniform_int_distribution<size_t>(0, role.abilities.size() - 1)(rng)]);
}

// P(this ability | role): the table's weight, else 1/|abilities|.
double abilityProb(const data::RandbatsRole& role, const std::string& abilityId) {
    double total = 0, hit = 0;
    for (size_t i = 0; i < role.abilities.size(); ++i) {
        const double w =
            role.abilityWeights.size() == role.abilities.size() ? role.abilityWeights[i] : 1.0;
        total += w;
        if (util::toId(role.abilities[i]) == abilityId) hit += w;
    }
    return total > 0 ? hit / total : 1.0;
}

// The generated-item evidence roleCompatible reads.
const std::string& generatedItemOf(const ObservedPokemon& mon) {
    static const std::string none;
    return !mon.originalItem.empty() ? mon.originalItem
           : mon.itemSwapped         ? none
           : !mon.item.empty()       ? mon.item
                                     : mon.lastItem;
}

double binomial(int n, int k) {
    if (k < 0 || k > n) return 0;
    double r = 1;
    for (int i = 1; i <= k; ++i) r = r * (n - k + i) / i;
    return r;
}

// P(reveals | role): the chance the generator's 4-set from this role's
// n-move pool contains the k revealed moves (C(n-k, 4-k) / C(n, 4), 1 for a
// pool of 4), times the ability / item / tera reveal probabilities. Enforcement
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
    if (!mon.ability.empty() && containsId(role.abilities, mon.ability)) {
        p *= abilityProb(role, mon.ability);
    }
    const std::string& item = generatedItemOf(mon);
    if (!item.empty() && containsId(role.items, item)) p /= static_cast<double>(role.items.size());
    if (!mon.teraType.empty() && contains(role.teraTypes, mon.teraType) &&
        !role.teraTypes.empty()) {
        p /= static_cast<double>(role.teraTypes.size());
    }
    return p;
}

gen::SpeciesInfo speciesInfo(const std::string& species, const data::Dex& dex) {
    gen::SpeciesInfo sp;
    sp.name = species;
    sp.id = util::toId(species);
    if (const data::Species* s = dex.species(species)) {
        sp.name = s->name;
        sp.id = util::toId(s->name);
        sp.types = s->types.names();
        sp.baseAtk = s->baseStats.atk;
    }
    return sp;
}

// The generator's moveset for one role (see gen::Builder): `seed` holds the
// revealed moves, which go in first so every cull sees them.
std::vector<std::string> drawRoleMoves(const std::string& species, const data::RandbatsRole& role,
                                       const std::vector<std::string>& seed,
                                       const std::string& teraType, const TeamDetails& team,
                                       const data::Dex& dex, std::mt19937& rng) {
    const gen::SpeciesInfo sp = speciesInfo(species, dex);
    gen::Builder b{sp, role.abilities, teraType, role.name, team, dex, rng, {}, role.moves, {}};
    return b.build(seed);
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

    // Heavy-Duty Boots inference from hazard chip (foul-play's trick): entering
    // over our hazards without taking chip means Boots (barring Magic Guard);
    // taking chip rules Boots out. Only while the item is UNKNOWN: a consumed
    // or knocked-off item (lastItem) is not re-pinned as held (S6). And only
    // when the hazards could have chipped it at all (S13): Spikes miss an
    // ungrounded arrival -- Flying type, a possible Levitate or Air Balloon --
    // while Stealth Rock chips everything.
    if (mon.item.empty() && mon.lastItem.empty()) {
        if (mon.tookEntryHazardDamage) {
            predicted.possibleItems.erase(
                std::remove(predicted.possibleItems.begin(), predicted.possibleItems.end(),
                            std::string("heavydutyboots")),
                predicted.possibleItems.end());
        } else if (mon.enteredWithHazards && contains(predicted.possibleItems, "heavydutyboots") &&
                   !containsId(predicted.possibleAbilities, "magicguard")) {
            bool grounded = true;
            if (const data::Species* sp = dex.species(mon.species)) {
                for (const data::Type t : sp->types) grounded = grounded && t != data::Type::Flying;
            }
            if (containsId(predicted.possibleAbilities, "levitate")) grounded = false;
            if (contains(predicted.possibleItems, "airballoon")) grounded = false;
            if (mon.enteredWithStealthRock || grounded) {
                predicted.possibleItems = {"heavydutyboots"};
            }
        }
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
    mon.moves = drawRoleMoves(species, role, seed, teraType, team, dex, rng);
    mon.ability = drawAbility(role, rng);
    if (!role.items.empty()) {
        mon.item = util::toId(
            role.items[std::uniform_int_distribution<size_t>(0, role.items.size() - 1)(rng)]);
    }
    return mon;
}

void noteTeamDetails(TeamDetails& team, const std::vector<std::string>& moves,
                     const std::string& abilityId, const std::string& speciesId,
                     const std::string& role) {
    const auto hasMove = [&](const char* m) { return contains(moves, m); };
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
        // The generator's own moveset builder, seeded with the reveals; the
        // tera type only constrains it once revealed (unrevealed tera is
        // sampled separately per world). The sim tracks a Choice lock itself,
        // so the full set is drawn even while locked.
        const TeamDetails none;
        out.moves = drawRoleMoves(mon.species, role, mon.moves, mon.teraType, team ? *team : none,
                                  dex, rng);
        if (out.ability.empty()) out.ability = drawAbility(role, rng);
        // A knocked-off / consumed item is gone: never re-issue one.
        if (out.item.empty() && mon.lastItem.empty() && !role.items.empty()) {
            out.item = util::toId(
                role.items[std::uniform_int_distribution<size_t>(0, role.items.size() - 1)(rng)]);
        }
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
        drawRoleMoves(mon.species, role, mon.moves, mon.teraType, team ? *team : none, dex, rng);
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
            if (!sp) continue;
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

bool countsTowardStabRules(const std::string& moveId) {
    return !gen::in(gen::kNoStab, moveId);
}

}  // namespace battle
