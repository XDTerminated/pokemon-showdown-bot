// The randbats set generator: see set_generator.h.
#include "battle/set_generator.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <unordered_map>
#include <utility>

#include "util/ids.h"

namespace battle {

namespace {
bool contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}
}  // namespace

// ---------------------------------------------------------------------------
// The generator's moveset, ability, item and stat rules, ported from the vendored server's
// data/random-battles/gen9/teams.ts (randomMoveset / addMove / cullMovePool /
// incompatibleMoves / queryMoves / getMoveType, the per-type enforcement
// checkers, getAbility, getPriorityItem, getItem and randomSet's EVs) for gen 9 SINGLES randbats. Doubles-only rules and roles are
// omitted. Every table below is the generator's, verbatim; tools/
// sampler_check.cpp measures the port against a 30k-team sample of the real
// generator (docs/internal/sampler-validation-2026-08-26.md).
// ---------------------------------------------------------------------------
namespace {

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
    const data::Species* data = nullptr;
};
// Damage from a damageCallback: neither Physical, Special nor Status to the
// generator's counter.
const Ids kDamageCallback = {"comeuppance", "counter",    "endeavor",      "finalgambit",
                             "metalburst",  "mirrorcoat", "naturesmadness", "psywave",
                             "ruination",   "superfang"};

bool hasPower(const data::MoveData* md, const std::string& id) {
    return md && (md->basePower > 0 || in(kCallbackPower, id));
}
bool fixedDamage(const data::MoveData* md, const std::string& id) {
    return md && (md->damageIsLevel || md->fixedDamage > 0 || in(kDamageCallback, id));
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
    if (id == "terrainpulse") {
        if (contains(abilities, "Grassy Surge") || contains(abilities, "Seed Sower")) return "Grass";
        if (contains(abilities, "Psychic Surge")) return "Psychic";
        if (contains(abilities, "Electric Surge")) return "Electric";
    }
    if (id == "weatherball") {
        if (contains(abilities, "Chlorophyll") || contains(abilities, "Drought") ||
            contains(abilities, "Orichalcum Pulse")) {
            return "Fire";
        }
        if (contains(abilities, "Drizzle")) return "Water";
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
        if (fixedDamage(md, id)) {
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
            if (md->isPunch) c.n["ironfist"]++;
            if (md->priority > 0 || (id == "grassyglide" && contains(abilities, "Grassy Surge"))) {
                c.n["priority"]++;
            }
        }
        if (md && md->variableMultihit) c.n["skilllink"]++;
        if (md && (md->recoilFraction > 0 || md->hasCrashDamage)) c.n["recoil"]++;
        if (md && (md->hasSecondaries || id == "electroshot")) c.n["sheerforce"]++;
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
        incompatible("closecombat", Ids{"drainpunch", "thunderouskick"});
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
            if (sp.id == "hoopaunbound" && in(pool, "psychic")) return true;
            if (contains(sp.types, "Dark") || contains(sp.types, "Steel")) return false;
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
        // Slow phazers want the rocks up.
        if ((in(pool, "dragontail") || in(pool, "roar") || in(pool, "whirlwind")) && sp.data &&
            sp.data->baseStats.spe <= 60 && in(pool, "stealthrock") && !team.stealthRock) {
            add("stealthrock");
        }
        if (!team.screens && in(pool, "auroraveil")) add("auroraveil");
        if (sp.types.size() == 1 && (sp.types[0] == "Normal" || sp.types[0] == "Fighting")) {
            if (in(pool, "knockoff")) add("knockoff");
        }
        if (sp.id == "smeargle" && in(pool, "spore")) add("spore");
        if (sp.id == "qwilfish" && in(pool, "flipturn")) add("flipturn");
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

SpeciesInfo speciesInfo(const std::string& species, const data::Dex& dex) {
    SpeciesInfo sp;
    sp.name = species;
    if (const data::Species* s = dex.species(species)) {
        sp.name = s->name;
        sp.types = s->types.names();
        sp.baseAtk = s->baseStats.atk;
        sp.data = s;
    }
    sp.id = util::toId(sp.name);
    return sp;
}

// What getAbility and the item rules look at once the moves are settled.
struct Chosen {
    const SpeciesInfo& sp;
    const data::RandbatsRole& role;
    const std::string& teraType;
    const TeamDetails& team;
    const data::Dex& dex;
    std::mt19937& rng;
    const Ids& moves;
    Counter counter;

    bool has(const char* m) const { return in(moves, m); }
    bool hasAny(std::initializer_list<const char*> list) const {
        return std::any_of(list.begin(), list.end(), [this](const char* m) { return has(m); });
    }
    bool is(const char* id) const { return sp.id == id; }
    bool roleIn(std::initializer_list<const char*> list) const {
        return std::any_of(list.begin(), list.end(), [this](const char* r) { return role.name == r; });
    }
    bool type(const char* t) const { return contains(sp.types, t); }
    bool coin() { return std::uniform_int_distribution<int>(0, 1)(rng) == 1; }
    // Type multiplier against the species itself.
    double weakness(data::Type t) const { return sp.data ? dex.effectiveness(t, sp.data->types) : 1.0; }
    const std::string& sample(const Ids& v) {
        return v[std::uniform_int_distribution<size_t>(0, v.size() - 1)(rng)];
    }
    // Counts over the whole set (at most four moves).
    int size() const { return static_cast<int>(moves.size()); }

    bool cullAbility(const std::string& a) const {
        if (a == "Chlorophyll" || a == "Solar Power") return !team.sun;
        if (a == "Defiant") return is("thundurus") && counter.get("Status") > 0;
        if (a == "Hydration" || a == "Swift Swim") return !team.rain;
        if (a == "Iron Fist") return !counter.get("ironfist");
        if (a == "Skill Link") return !counter.get("skilllink");
        if (a == "Overgrow") return !counter.get("Grass");
        if (a == "Prankster") return !counter.get("Status");
        if (a == "Sand Force" || a == "Sand Rush") return !team.sand;
        if (a == "Slush Rush") return !team.snow;
        if (a == "Swarm") return !counter.get("Bug");
        if (a == "Torrent") return !counter.get("Water") && !has("flipturn");
        return false;
    }

    std::string ability() {
        const Ids& all = role.abilities;
        if (all.empty()) return "";
        if (all.size() == 1) return all[0];
        if (is("drifblim")) return has("defog") ? "Aftermath" : "Unburden";
        if (contains(all, "Flash Fire") && !teraType.empty() &&
            dex.effectiveness("Fire", data::TypeList(std::vector<std::string>{teraType})) >= 2.0) {
            return "Flash Fire";
        }
        if ((is("thundurus") || is("tornadus")) && !counter.get("Physical")) return "Prankster";
        if (is("swampert") && (counter.get("Water") || has("flipturn"))) return "Torrent";
        if (is("toucannon") && counter.get("skilllink")) return "Skill Link";
        if (contains(all, "Slush Rush") && has("snowscape")) return "Slush Rush";
        if (is("golduck") && team.rain) return "Swift Swim";
        Ids allowed;
        for (const auto& a : all) {
            if (!cullAbility(a)) allowed.push_back(a);
        }
        if (!allowed.empty()) return sample(allowed);
        for (const auto& a : all) {
            if (a == "Chlorophyll" || a == "Hydration" || a == "Sand Force" || a == "Sand Rush" ||
                a == "Slush Rush" || a == "Solar Power" || a == "Swift Swim") {
                allowed.push_back(a);
            }
        }
        return sample(allowed.empty() ? all : allowed);
    }

    // getPriorityItem. False = no rule applied.
    bool priorityItem(const std::string& a, std::string& out) {
        const auto give = [&out](const char* item) {
            out = item;
            return true;
        };
        const data::BaseStats base = sp.data ? sp.data->baseStats : data::BaseStats{};
        if (role.name == "Fast Bulky Setup" && (a == "Quark Drive" || a == "Protosynthesis")) {
            return give("Booster Energy");
        }
        if (is("lokix")) return give(role.name == "Fast Attacker" ? "Silver Powder" : "Life Orb");
        if (is("pikachu")) return give("Light Ball");
        if (role.name == "AV Pivot") return give("Assault Vest");
        if (is("regieleki")) return give("Magnet");
        if (type("Normal") && has("doubleedge") && has("fakeout")) return give("Silk Scarf");
        if (is("froslass") || has("populationbomb") ||
            (a == "Hustle" && counter.get("setup") && coin())) {
            return give("Wide Lens");
        }
        if (is("smeargle")) return give("Focus Sash");
        if (has("clangoroussoul") || (is("toxtricity") && has("shiftgear"))) {
            return give("Throat Spray");
        }
        if (sp.id.rfind("magearna", 0) == 0 && role.name == "Tera Blast user") {
            return give("Weakness Policy");
        }
        if (hasAny({"dragonenergy", "lastrespects", "waterspout"})) return give("Choice Scarf");
        if (a == "Imposter" || (is("magnezone") && role.name == "Fast Attacker")) {
            return give("Choice Scarf");
        }
        if (is("rampardos") && role.name == "Fast Attacker") return give("Choice Scarf");
        if (is("palkia") && counter.get("Status")) return give("Lustrous Orb");
        if (has("courtchange") || is("luvdisc") || (is("terapagos") && !has("rest"))) {
            return give("Heavy-Duty Boots");
        }
        if (a == "Cheek Pouch" || a == "Cud Chew" || a == "Harvest" || a == "Ripen" ||
            has("bellydrum") || has("filletaway")) {
            return give("Sitrus Berry");
        }
        if (hasAny({"healingwish", "switcheroo", "trick"})) {
            if (base.spe >= 60 && base.spe <= 108 && role.name != "Wallbreaker" &&
                !counter.get("priority")) {
                return give("Choice Scarf");
            }
            return give(counter.get("Physical") > counter.get("Special") ? "Choice Band"
                                                                         : "Choice Specs");
        }
        if (counter.get("Status") && (is("latias") || is("latios"))) return give("Soul Dew");
        if (is("scyther")) return give(team.lead && !has("uturn") ? "Eviolite" : "Heavy-Duty Boots");
        if (a == "Poison Heal" || a == "Quick Feet") return give("Toxic Orb");
        if (sp.data && sp.data->nfe) return give("Eviolite");
        if ((a == "Guts" || has("facade")) && !has("sleeptalk")) {
            return give(type("Fire") || a == "Toxic Boost" ? "Toxic Orb" : "Flame Orb");
        }
        if (a == "Magic Guard" || (a == "Sheer Force" && counter.get("sheerforce"))) {
            return give("Life Orb");
        }
        if (a == "Anger Shell") {
            return give(sample({"Expert Belt", "Lum Berry", "Scope Lens", "Sitrus Berry"}).c_str());
        }
        if (counter.get("skilllink") && a != "Skill Link" && !is("breloom")) {
            return give("Loaded Dice");
        }
        if (a == "Unburden") {
            return give(has("closecombat") || has("leafstorm") ? "White Herb" : "Sitrus Berry");
        }
        if (has("shellsmash") && a != "Weak Armor") return give("White Herb");
        if (has("meteorbeam") || (has("electroshot") && !team.rain)) return give("Power Herb");
        if (has("acrobatics") && a != "Protosynthesis") return give("");
        if (has("auroraveil") || (has("lightscreen") && has("reflect"))) return give("Light Clay");
        if (a == "Gluttony") {
            return give(sample({"Aguav Berry", "Figy Berry", "Iapapa Berry", "Mago Berry",
                                "Wiki Berry"})
                            .c_str());
        }
        if (is("giratina") && has("rest") && !has("sleeptalk")) return give("Leftovers");
        if (has("rest") && !has("sleeptalk") && a != "Natural Cure" && a != "Shed Skin") {
            return give("Chesto Berry");
        }
        if (!is("yanmega") && weakness(data::Type::Rock) >= 4.0) return give("Heavy-Duty Boots");
        return false;
    }

    // getItem.
    std::string item(const std::string& a) {
        const data::BaseStats base = sp.data ? sp.data->baseStats : data::BaseStats{};
        const bool lifeOrbOk = !hasAny({"flamecharge", "nuzzle", "rapidspin"});
        const bool scarfSpeed = base.spe >= 60 && base.spe <= 108 && a != "Speed Boost" &&
                                !counter.get("priority") && role.name != "Wallbreaker";
        const int bulk = base.hp + base.def;
        if (!is("jirachi") && counter.get("Physical") >= size() &&
            !hasAny({"dragontail", "fakeout", "firstimpression", "flamecharge", "rapidspin",
                     "trailblaze"})) {
            const bool scarf =
                scarfSpeed && (base.atk >= 100 || a == "Huge Power" || a == "Pure Power");
            return scarf && coin() ? "Choice Scarf" : "Choice Band";
        }
        if (counter.get("Special") >= size() ||
            (counter.get("Special") >= size() - 1 && hasAny({"flipturn", "uturn"}))) {
            const bool scarf =
                scarfSpeed && base.spa >= 100 && a != "Tinted Lens" && !has("uturn");
            return scarf && coin() ? "Choice Scarf" : "Choice Specs";
        }
        if (counter.get("speedsetup") && !counter.get("physicalsetup") &&
            role.name == "Bulky Setup") {
            return "Weakness Policy";
        }
        if (!counter.get("Status") &&
            !roleIn({"Fast Attacker", "Wallbreaker", "Tera Blast user"})) {
            return "Assault Vest";
        }
        if (is("golem")) return counter.get("speedsetup") ? "Weakness Policy" : "Custap Berry";
        if (has("substitute")) return "Leftovers";
        if (has("stickyweb") && team.lead && bulk + base.spd <= 235) return "Focus Sash";
        if (weakness(data::Type::Rock) >= 2.0) return "Heavy-Duty Boots";
        if (has("chillyreception") ||
            (role.name == "Fast Support" &&
             (std::any_of(kPivot.begin(), kPivot.end(),
                          [this](const std::string& m) { return in(moves, m); }) ||
              hasAny({"defog", "mortalspin", "rapidspin"})) &&
             !type("Flying") && a != "Levitate")) {
            return "Heavy-Duty Boots";
        }
        if (has("dragondance") && role.name == "Bulky Setup") return "Weakness Policy";
        if (a == "Rough Skin" ||
            (a == "Regenerator" && roleIn({"Bulky Support", "Bulky Attacker"}) && bulk >= 180 &&
             coin()) ||
            (a != "Regenerator" && !counter.get("setup") && counter.get("recovery") &&
             weakness(data::Type::Fighting) < 2.0 && bulk > 200 && coin())) {
            return "Rocky Helmet";
        }
        if (has("outrage") && counter.get("setup")) return "Lum Berry";
        if (has("protect") && a != "Speed Boost") return "Leftovers";
        if (role.name == "Fast Support" && team.lead && !counter.get("recovery") &&
            !counter.get("recoil") && (counter.get("hazards") || counter.get("setup")) &&
            bulk + base.spd < 258) {
            return "Focus Sash";
        }
        if (!counter.get("setup") && a != "Levitate" && weakness(data::Type::Ground) >= 4.0) {
            return "Air Balloon";
        }
        if (roleIn({"Bulky Attacker", "Bulky Support", "Bulky Setup"})) return "Leftovers";
        if (is("pawmot") && has("nuzzle")) return "Leppa Berry";
        if (roleIn({"Fast Support", "Fast Bulky Setup"})) {
            return counter.get("Physical") + counter.get("Special") > counter.get("Status") &&
                           lifeOrbOk
                       ? "Life Orb"
                       : "Leftovers";
        }
        if (role.name == "Tera Blast user" &&
            in({"alcremie", "bellossom", "comfey", "fezandipiti", "florges"}, sp.id)) {
            return "Leftovers";
        }
        if (lifeOrbOk &&
            roleIn({"Fast Attacker", "Setup Sweeper", "Tera Blast user", "Wallbreaker"})) {
            return "Life Orb";
        }
        return "Leftovers";
    }
};

}  // namespace

std::vector<std::string> generateMoves(const std::string& species, const data::RandbatsRole& role,
                                       const std::vector<std::string>& seed,
                                       const std::string& teraType, const TeamDetails& team,
                                       const data::Dex& dex, std::mt19937& rng) {
    const SpeciesInfo sp = speciesInfo(species, dex);
    Builder b{sp, role.abilities, teraType, role.name, team, dex, rng, {}, role.moves, {}};
    return b.build(seed);
}

GeneratedSet generateSet(const std::string& species, const data::RandbatsRole& role,
                         const std::vector<std::string>& seed, const std::string& knownAbility,
                         const std::string& teraType, const TeamDetails& team,
                         const data::Dex& dex, std::mt19937& rng) {
    GeneratedSet out;
    out.moves = generateMoves(species, role, seed, teraType, team, dex, rng);
    const SpeciesInfo sp = speciesInfo(species, dex);
    Chosen c{sp, role, teraType, team, dex, rng, out.moves,
             queryMoves(out.moves, sp, teraType, role.abilities, dex)};
    std::string ability = c.ability();
    out.ability = util::toId(ability);
    // The item follows from the ability it is known to have.
    if (!knownAbility.empty()) {
        for (const auto& a : role.abilities) {
            if (util::toId(a) == knownAbility) ability = a;
        }
    }
    // The data lists every item the role was ever given; an empty list means none.
    if (role.items.empty()) return out;
    std::string item;
    if (!c.priorityItem(ability, item)) item = c.item(ability);
    // A required item (plates, masks), or newer data than these rules.
    if (!item.empty() && !contains(role.items, item)) item = c.sample(role.items);
    out.item = util::toId(item);
    return out;
}

calc::Stats generatedStats(const std::string& species, int level,
                           const std::vector<std::string>& moves, const std::string& ability,
                           const std::string& item, const data::Dex& dex) {
    const data::Species* s = dex.species(species);
    if (!s) return {};
    const std::string id = util::toId(s->name);
    const auto has = [&](const char* m) { return contains(moves, m); };
    data::RandbatsRole spread;
    const data::BaseStats& base = s->baseStats;
    // As many Stealth Rock switch-ins as the HP allows.
    const double rock = dex.effectiveness(data::Type::Rock, s->types);
    int weak = ability == "magicguard" || item == "heavydutyboots" ? 0
               : rock >= 4.0                                       ? 2
               : rock >= 2.0                                       ? 1
               : rock >= 1.0                                       ? 0
                                                                   : -1;
    if (has("axekick") || has("highjumpkick") || has("jumpkick") || has("supercellslam")) weak = 2;
    int& hpEv = spread.evs.hp;
    while (hpEv > 1) {
        const int hp = (2 * base.hp + spread.ivs.hp + hpEv / 4 + 100) * level / 100 + 10;
        if ((has("substitute") && item == "sitrusberry") || id == "minior") {
            if (hp % 4 == 0) break;
        } else if ((has("bellydrum") || has("filletaway") || has("shedtail")) &&
                   (item == "sitrusberry" || ability == "gluttony")) {
            if (hp % 2 == 0) break;
        } else if (has("substitute") && has("endeavor")) {
            if (hp % 4 > 0) break;
        } else {
            if (weak <= 0 || ability == "regenerator" || item == "leftovers" ||
                item == "lifeorb") {
                break;
            }
            if ((hp % (4 / weak) > 0) != (item == "sitrusberry")) break;
        }
        hpEv -= 4;
    }
    // No attack that uses Attack: the least confusion damage.
    bool usesAttack = has("transform");
    for (const auto& m : moves) {
        const data::MoveData* md = dex.move(m);
        if (!md || fixedDamage(md, m)) continue;
        if (m == "shellsidearm" ||
            (m == "terablast" && (id == "porygon2" || ability == "contrary" ||
                                  ability == "defiant" || has("shiftgear") || base.atk > base.spa)) ||
            (md->category == data::MoveCategory::Physical && m != "bodypress" &&
             m != "foulplay")) {
            usesAttack = true;
        }
    }
    if (!usesAttack) spread.evs.atk = spread.ivs.atk = 0;
    if (has("gyroball") || has("trickroom")) spread.evs.spe = spread.ivs.spe = 0;
    return calc::estimateRandbatsStats(base, level, spread);
}

bool countsTowardStabRules(const std::string& moveId) { return !in(kNoStab, moveId); }

}  // namespace battle
