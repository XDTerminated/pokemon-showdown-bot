// turn-fidelity: how well does the TURN MODEL match what actually happened?
//
// sim-fidelity bounds the damage calc (one hit at a time). This tool replays
// real games through `search::simulateTurnForced` one whole turn at a time:
// for every turn whose clicks and dice can be read back from the log, it
// builds the pre-turn SimState from both sides' observed state (the same
// cross-read trick as sim-fidelity: each player's team is the other
// player's BattleState opponent view), forces the two clicks with the dice
// the log shows (act / full-turn loss / miss, the damage each hit dealt,
// Protect success), and diffs the simulated post-turn state against the
// log's: HP, status, boosts, volatiles, faints, weather, terrain, hazards
// and screens. Because the damage is forced, an HP mismatch is never the
// calc's roll — it is residual damage / recovery / recoil / drain / hazard /
// item / ability handling, i.e. the turn model itself.
//
// Items and abilities are back-filled with what the replay EVENTUALLY
// reveals (the oracle of sim-fidelity), so the turn model is measured with
// the most complete inputs the log offers; the "all-known" slice restricts
// to turns where both actives' item and ability are actually known.
//
// Many turns are NOT reconstructible and are reported as such: pivot / Eject
// / Emergency Exit switches inside the turn, drags, Sleep Talk / locked-move
// continuations, Illusion / Transform / forme changes, no active on a side.
//
// Usage: turn-fidelity [-d data] [--limit N] [--verbose] <file.json | dir> ...

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/request.h"
#include "bot/search/search.h"
#include "data/dex.h"
#include "protocol/message.h"
#include "replay_common.h"
#include "util/ids.h"

namespace fs = std::filesystem;
using bot::search::Action;
using bot::search::ForcedClick;
using bot::search::SimMon;
using bot::search::SimSide;
using bot::search::SimState;
using nlohmann::json;

namespace {

int sideOf(const std::string& ident) {
    if (ident.size() < 2 || ident[0] != 'p') return -1;
    return ident[1] == '1' ? 0 : ident[1] == '2' ? 1 : -1;
}

std::string nickOf(const std::string& ident) {  // "p1a: Foo" -> "Foo"
    const size_t colon = ident.find(':');
    if (colon == std::string::npos) return ident;
    size_t s = colon + 1;
    while (s < ident.size() && ident[s] == ' ') ++s;
    return ident.substr(s);
}

bool hasFrom(const std::vector<std::string>& args) {
    return protocol::fromTag(args) != nullptr;
}

int hpPercentOf(const std::string& cond) {  // "123/263 par" -> 46 (floor), "0 fnt" -> 0
    if (battle::isFaintedCondition(cond)) return 0;
    const size_t slash = cond.find('/');
    if (slash == std::string::npos) return 100;
    const int cur = std::atoi(cond.c_str());
    const int mx = std::atoi(cond.c_str() + slash + 1);
    return mx > 0 ? (cur * 100) / mx : 100;
}

// Per-field tallies.
struct Field {
    long checked = 0;
    long mismatch = 0;
    std::map<std::string, long> causes;  // "cause" -> count
    double rate() const { return checked ? 100.0 * mismatch / checked : 0.0; }
};

struct Tally {
    long replays = 0, turns = 0, reconstructed = 0, allKnown = 0, exactTurns = 0, exactAllKnown = 0;
    std::map<std::string, long> skipped;  // reason -> count
    std::map<std::string, Field> fields;  // field -> tallies
    long crits = 0;
};

const char* const kFieldOrder[] = {"hp",      "status",  "boosts",  "faint",  "volatiles",
                                   "weather", "terrain", "hazards", "screens"};

struct Click {
    bool present = false;  // a switch or move line was found for this side
    bool cant = false;     // |cant|: the click was lost to status
    Action action;
    ForcedClick forced;
    bool missed = false;
    std::string moveName;
    bool newArrival = false;          // a switch click that revealed the arrival
    battle::ObservedPokemon arrival;  // its post-turn observation (enters fresh)
};

SimMon toSimMon(const battle::ObservedPokemon& p, const battle::Boosts* boosts,
                const data::Dex& dex, const std::string& oracleItem,
                const std::string& oracleAbility, int toxCounter) {
    SimMon m;
    m.c.level = p.level();
    m.c.species = p.species;
    if (const data::Species* s = dex.species(p.species)) {
        m.c.types = s->types;
        m.c.stats = battle::calc::estimateRandbatsStats(s->baseStats, m.c.level);
        m.c.nfe = s->nfe;
        m.c.weightKg = s->weightkg;
    }
    if (!p.typesOverride.empty()) {
        m.baseTypes = m.c.types;
        m.c.types = data::TypeList(p.typesOverride);
        m.c.proteanUsed = true;
    }
    m.c.teraType = data::typeFromName(p.teraType);
    if (boosts) m.c.boosts = *boosts;
    m.c.status = data::statusFromName(p.status);
    m.c.hpPercent = p.fainted ? 0 : p.hpPercent();
    m.c.ability = !p.ability.empty() ? p.liveAbility() : oracleAbility;
    if (m.c.ability.empty()) {  // a species whose every set has the same one
        std::vector<std::string> all;
        if (const data::RandbatsSet* set = dex.randbats(p.species)) {
            for (const auto& role : set->roles) {
                for (const auto& a : role.abilities) all.push_back(util::toId(a));
            }
        }
        if (!all.empty() && std::count(all.begin(), all.end(), all[0]) == std::ssize(all)) {
            m.c.ability = all[0];
        }
    }
    if (p.active) {
        m.yawnTurns = p.timers.yawnTurns;
        m.c.paradoxStat = p.timers.paradoxStat;
        if (p.boosterPoppedThisStay) m.c.boosterActivated = true;
        m.saltCure = p.timers.saltCure;
        m.tauntTurns = p.timers.tauntTurns;
        m.healBlockTurns = p.timers.healBlockTurns;
        m.throatChopTurns = p.timers.throatChopTurns;
        m.protectCount = p.timers.protectCount;
        m.turnsOnField = 2;  // approximate: past its entry turn
    }
    if (!p.tracedAbility.empty()) m.baseAbility = "trace";
    m.c.item = !p.item.empty() ? p.item : (p.lastItem.empty() ? oracleItem : "");
    m.c.itemGone = p.item.empty() && !p.lastItem.empty();
    m.moves = p.moves;
    m.substitute = p.substitute;
    m.leechSeed = p.leechSeed;
    m.confused = p.confused;
    m.encored = p.encored;
    m.lastMove = p.lastMove;
    m.toxCounter = std::max(toxCounter, p.timers.toxTicks);  // (nicknames drop the forme)
    m.swordShieldFired = p.swordShieldFired;
    return m;
}

struct Snapshot {
    battle::BattleState view[2];  // view[i] = player i's view (their OPPONENT's team)
};

class Replay {
public:
    Replay(const data::Dex& dex, Tally& tally, bool verbose)
        : dex_(dex), tally_(tally), verbose_(verbose) {}

    void run(const json& replay) {
        if (!replay.contains("log") || !replay.contains("players")) return;
        const std::string log = replay["log"].get<std::string>();
        const auto& players = replay["players"];
        if (!players.is_array() || players.size() < 2) return;
        userIds_[0] = util::toId(players[0].get<std::string>());
        userIds_[1] = util::toId(players[1].get<std::string>());
        if (userIds_[0].empty() || userIds_[1].empty() || userIds_[0] == userIds_[1]) return;
        const std::vector<protocol::Message> msgs = protocol::parseFrame(log);
        ++tally_.replays;
        oraclePass(msgs);

        std::vector<protocol::Message> turnMsgs;
        bool inTurn = false;
        for (const protocol::Message& m : msgs) {
            if (m.type == "player" && m.args.size() > 1 &&
                (m.args[0] == "p1" || m.args[0] == "p2")) {
                const int side = m.args[0] == "p1" ? 0 : 1;
                const std::string uid = util::toId(m.args[1]);
                for (int i = 0; i < 2; ++i) {
                    if (uid == userIds_[i]) sideToPlayer_[side] = i;
                }
            }
            if (m.type == "turn" || m.type == "win" || m.type == "tie") {
                if (inTurn) evaluateTurn(turnMsgs);
                turnMsgs.clear();
                inTurn = m.type == "turn";
            }
            trackLine(m);
            for (int i = 0; i < 2; ++i) live_.view[i].observe(m, userIds_[i]);
            if (m.type == "turn") {
                pre_ = live_;
                preTox_ = tox_;
                preHp_ = hp_;
            } else if (inTurn) {
                turnMsgs.push_back(m);
            }
        }
    }

private:
    // Item / ability as eventually revealed per (player, species).
    void oraclePass(const std::vector<protocol::Message>& msgs) {
        battle::BattleState pre[2];
        int sideToPlayer[2] = {0, 1};
        bool tricked = false;
        for (const protocol::Message& m : msgs) {
            if (m.type == "player" && m.args.size() > 1 &&
                (m.args[0] == "p1" || m.args[0] == "p2")) {
                const int side = m.args[0] == "p1" ? 0 : 1;
                const std::string uid = util::toId(m.args[1]);
                for (int i = 0; i < 2; ++i) {
                    if (uid == userIds_[i]) sideToPlayer[side] = i;
                }
            }
            if (m.type == "-item" || m.type == "-enditem") {
                for (const auto& a : m.args) {
                    if (a.find("Trick") != std::string::npos ||
                        a.find("Switcheroo") != std::string::npos) {
                        tricked = true;
                    }
                }
            }
            pre[0].observe(m, userIds_[0]);
            pre[1].observe(m, userIds_[1]);
        }
        for (int p = 0; p < 2; ++p) {
            oracle_[p].clear();
            if (tricked) continue;  // a transferred item is not the generated one
            for (const auto& mon : pre[1 - p].opponentTeam()) {
                if (!mon.species.empty()) {
                    oracle_[p][mon.species] = {mon.item.empty() ? mon.lastItem : mon.item,
                                               mon.ability};
                }
            }
        }
        (void)sideToPlayer;
    }

    // Running per-nickname HP% and toxic counters (things BattleState does
    // not carry at the granularity the forced clicks need).
    void trackLine(const protocol::Message& m) {
        const auto& args = m.args;
        if (args.empty()) return;
        const int side = sideOf(args[0]);
        if (side < 0) return;
        const std::string key = std::to_string(side) + ":" + nickOf(args[0]);
        if ((m.type == "switch" || m.type == "drag" || m.type == "replace") && args.size() > 2) {
            hp_[key] = hpPercentOf(args[2]);
            tox_[key] = 0;
        } else if ((m.type == "-damage" || m.type == "-heal" || m.type == "-sethp") &&
                   args.size() > 1) {
            hp_[key] = hpPercentOf(args[1]);
            if (m.type == "-damage" && args.size() > 2 &&
                args[2].find("psn") != std::string::npos) {
                ++tox_[key];
            }
        } else if (m.type == "faint") {
            hp_[key] = 0;
        } else if (m.type == "-status" || m.type == "-curestatus") {
            tox_[key] = 0;
        }
    }

    std::string key(int side, const std::string& ident) const {
        return std::to_string(side) + ":" + nickOf(ident);
    }

    // player index whose team sits on protocol side `side`
    int playerOnSide(int side) const { return sideToPlayer_[side]; }
    // the BattleState that OBSERVES side `side` (the other player's view)
    const battle::BattleState& viewOf(const Snapshot& s, int side) const {
        return s.view[1 - playerOnSide(side)];
    }

    void skip(const char* reason) { ++tally_.skipped[reason]; }

    void evaluateTurn(const std::vector<protocol::Message>& msgs) {
        ++tally_.turns;
        // ---- 1. read the clicks and the dice ------------------------------
        Click clicks[2];
        bool anyMoveSeen = false;
        int firstMover = -1;
        int currentAttacker = -1;     // side whose move's damage lines we are folding
        std::string currentDefender;  // ident prefix "p2a"
        bool crit = false;
        for (size_t i = 0; i < msgs.size(); ++i) {
            const protocol::Message& m = msgs[i];
            const auto& args = m.args;
            if (m.type == "replace" || m.type == "-transform" || m.type == "detailschange" ||
                m.type == "-formechange") {
                skip("illusion/transform/forme change");
                return;
            }
            if (m.type == "drag") {
                skip("drag (phaze)");
                return;
            }
            if (m.type == "switch" && !args.empty()) {
                const int side = sideOf(args[0]);
                if (side < 0) continue;
                if (hasFrom(args) || anyMoveSeen || clicks[side].present) {
                    // Pivot / Eject / Emergency Exit / post-faint replacement:
                    // a replacement after a faint is fine (compared below), an
                    // in-turn switch is not reconstructible.
                    bool afterFaint = false;
                    for (size_t j = 0; j < i; ++j) {
                        if (msgs[j].type == "faint" && !msgs[j].args.empty() &&
                            sideOf(msgs[j].args[0]) == side) {
                            afterFaint = true;
                        }
                    }
                    if (afterFaint && !hasFrom(args)) continue;
                    skip("in-turn switch (pivot/eject/emergency exit)");
                    return;
                }
                // A switch click: the target is the arriving mon.
                clicks[side].present = true;
                clicks[side].action.kind = Action::Switch;
                clicks[side].moveName = "switch";
                const std::string species =
                    args.size() > 1 ? args[1].substr(0, args[1].find(',')) : "";
                const auto& team = viewOf(pre_, side).opponentTeam();
                size_t idx = team.size();
                for (size_t k = 0; k < team.size(); ++k) {
                    // (Morpeko-Hangry, Cramorant-Gulping ... are the same mon.)
                    if (team[k].species == species ||
                        data::startsWith(team[k].species, (species + "-").c_str())) {
                        idx = k;
                    }
                }
                if (idx == team.size()) {
                    // First reveal: the mon exists in the post-turn view (it
                    // is what the switch line revealed) and enters fresh.
                    for (const auto& mon : viewOf(live_, side).opponentTeam()) {
                        if (mon.species == species) {
                            clicks[side].arrival = mon;
                            clicks[side].newArrival = true;
                        }
                    }
                    if (!clicks[side].newArrival) {
                        skip("switch to an unknown mon");
                        return;
                    }
                }
                clicks[side].action.switchTo = idx;
                continue;
            }
            if (m.type == "cant" && !args.empty()) {
                const int side = sideOf(args[0]);
                if (side >= 0 && !clicks[side].present) {
                    clicks[side].present = true;
                    clicks[side].cant = true;
                    clicks[side].action.kind = Action::Move;
                    clicks[side].forced.acts = false;
                    clicks[side].moveName = "cant:" + (args.size() > 1 ? args[1] : "");
                }
                continue;
            }
            if (m.type == "move" && args.size() > 1) {
                const int side = sideOf(args[0]);
                if (side < 0) continue;
                if (hasFrom(args)) {
                    skip("[from]-sourced move (Sleep Talk / locked continuation)");
                    return;
                }
                const std::string id = util::toId(args[1]);
                if (id == "struggle") {
                    skip("struggle");
                    return;
                }
                if (clicks[side].present) {
                    skip("two clicks on one side (Dancer / Instruct?)");
                    return;
                }
                anyMoveSeen = true;
                if (firstMover < 0) firstMover = side;
                clicks[side].present = true;
                clicks[side].action.kind = Action::Move;
                clicks[side].action.moveId = id;
                clicks[side].moveName = args[1];
                currentAttacker = side;
                currentDefender = args.size() > 2 ? args[2].substr(0, 3) : "";
                continue;
            }
            if (m.type == "-terastallize" && !args.empty()) {
                const int side = sideOf(args[0]);
                if (side >= 0) clicks[side].action.tera = true;
                continue;
            }
            if (currentAttacker >= 0 && !args.empty()) {
                Click& c = clicks[currentAttacker];
                if (m.type == "-miss" && sideOf(args[0]) == currentAttacker) {
                    c.forced.acts = false;
                    c.missed = true;
                } else if (m.type == "-activate" && args.size() > 1 &&
                           args[0].substr(0, 3) == currentDefender) {
                    const std::string what = util::toId(args[1]);
                    if (what.rfind("move", 0) == 0 && bot::search::isProtectMove(what.substr(4))) {
                        c.forced.blocked = true;
                    }
                } else if (m.type == "-crit" && args[0].substr(0, 3) == currentDefender) {
                    crit = true;
                } else if (m.type == "-damage" && args.size() > 1 &&
                           args[0].substr(0, 3) == currentDefender && !hasFrom(args)) {
                    // Fold every hit: damage = HP before the move - HP now.
                    const int dside = sideOf(args[0]);
                    const std::string k = key(dside, args[0]);
                    const int before = c.forced.damagePercent >= 0 ? damageBase_[currentAttacker]
                                                                   : hpAt(k, msgs, i);
                    if (c.forced.damagePercent < 0) damageBase_[currentAttacker] = before;
                    c.forced.damagePercent = std::max(0, before - hpPercentOf(args[1]));
                }
            }
        }
        if (crit) ++tally_.crits;
        // ---- 2. build the pre-turn state ----------------------------------
        SimState pre;
        size_t activeIdx[2];
        for (int side = 0; side < 2; ++side) {
            const battle::BattleState& v = viewOf(pre_, side);
            const auto& team = v.opponentTeam();
            SimSide& s = side == 0 ? pre.us : pre.them;
            size_t act = team.size();
            for (size_t k = 0; k < team.size(); ++k) {
                if (team[k].active) act = k;
            }
            if (act == team.size()) {
                skip("no active mon at turn start");
                return;
            }
            activeIdx[side] = act;
            const int p = playerOnSide(side);
            for (size_t k = 0; k < team.size(); ++k) {
                const auto& mon = team[k];
                std::string oi, oa;
                if (const auto it = oracle_[p].find(mon.species); it != oracle_[p].end()) {
                    oi = it->second.first;
                    oa = it->second.second;
                }
                const std::string tk = std::to_string(side) + ":" + mon.species;
                const auto tox = preTox_.find(tk);
                SimMon sm = toSimMon(mon, k == act ? &v.opponentBoosts() : nullptr, dex_, oi, oa,
                                     tox == preTox_.end() ? 0 : tox->second);
                if (k == act && !clicks[side].cant && clicks[side].action.kind == Action::Move) {
                    if (std::find(sm.moves.begin(), sm.moves.end(), clicks[side].action.moveId) ==
                        sm.moves.end()) {
                        sm.moves.push_back(clicks[side].action.moveId);
                    }
                }
                s.mons.push_back(std::move(sm));
            }
            if (clicks[side].newArrival) {
                const battle::ObservedPokemon& mon = clicks[side].arrival;
                std::string oi, oa;
                if (const auto it = oracle_[p].find(mon.species); it != oracle_[p].end()) {
                    oi = it->second.first;
                    oa = it->second.second;
                }
                SimMon sm = toSimMon(mon, nullptr, dex_, oi, oa, 0);
                sm.c.hpPercent = 100;  // never seen before this turn: fresh
                sm.c.status = data::Status::None;
                sm.substitute = sm.leechSeed = sm.confused = sm.encored = false;
                sm.lastMove.clear();
                sm.c.teraType = data::Type::None;
                s.mons.push_back(std::move(sm));
            }
            s.active = act;
            s.cond = v.opponentConditions();
            s.hiddenCount = 0;
            s.teraAvailable = true;
            for (const auto& mon : team) {
                if (!mon.teraType.empty()) {
                    s.teraUsed = true;
                    s.teraAvailable = false;
                }
            }
            if (!dex_.species(team[act].species)) {
                skip("species missing from the dex");
                return;
            }
            // A move click whose mon fainted before acting shows no |move|
            // line at all: force a non-acting placeholder.
            if (!clicks[side].present) {
                clicks[side].present = true;
                clicks[side].cant = true;
                clicks[side].action.kind = Action::Move;
                clicks[side].forced.acts = false;
                clicks[side].moveName = "no-click";
            }
            if (clicks[side].cant) {
                clicks[side].action.moveId =
                    s.mons[act].moves.empty() ? "splash" : s.mons[act].moves[0];
            }
        }
        pre.weather = data::weatherFromName(pre_.view[0].weather());
        pre.terrain = data::terrainFromName(pre_.view[0].terrain());
        pre.trickRoomTurns = pre_.view[0].trickRoom() ? 5 : 0;
        pre.weatherTurns = pre_.view[0].weatherTurns();
        pre.terrainTurns = pre_.view[0].terrainTurns();
        for (int side = 0; side < 2; ++side) {
            // `view[p].ourWishPending` is that player's own Wish.
            SimSide& s = side == 0 ? pre.us : pre.them;
            s.wishPending = pre_.view[playerOnSide(side)].ourWishPending();
        }
        // Tera: the pending type is the one the log shows it terastallizing into.
        for (int side = 0; side < 2; ++side) {
            if (!clicks[side].action.tera) continue;
            SimSide& s = side == 0 ? pre.us : pre.them;
            const auto& team = viewOf(live_, side).opponentTeam();
            for (const auto& mon : team) {
                if (mon.species == s.mons[s.active].c.species && !mon.teraType.empty()) {
                    s.mons[s.active].pendingTeraType = data::typeFromName(mon.teraType);
                    s.mons[s.active].c.teraType = data::Type::None;
                    s.teraAvailable = true;
                    s.teraUsed = false;
                }
            }
        }
        ++tally_.reconstructed;
        const bool allKnown = [&] {
            for (int side = 0; side < 2; ++side) {
                const SimSide& s = side == 0 ? pre.us : pre.them;
                const SimMon& m = s.mons[s.active];
                if (m.c.ability.empty() || (m.c.item.empty() && !m.c.itemGone)) return false;
            }
            return true;
        }();
        if (allKnown) ++tally_.allKnown;

        // ---- 3. simulate --------------------------------------------------
        const bool themFirstOnTie = firstMover == 1;
        const SimState post = bot::search::simulateTurnForced(
            pre, clicks[0].action, clicks[1].action, clicks[0].forced, clicks[1].forced, dex_,
            themFirstOnTie);

        // ---- 4. diff against the log's post-turn state ----------------------
        bool exact = true;
        const std::string causeMoves = clicks[0].moveName + " / " + clicks[1].moveName;
        auto check = [&](const char* field, bool ok, const std::string& cause) {
            Field& f = tally_.fields[field];
            ++f.checked;
            if (ok) return;
            ++f.mismatch;
            ++f.causes[cause];
            exact = false;
            if (verbose_) std::printf("  mismatch %s: %s\n", field, cause.c_str());
        };
        for (int side = 0; side < 2; ++side) {
            const battle::BattleState& v = viewOf(live_, side);
            const auto& team = v.opponentTeam();
            const SimSide& s = side == 0 ? post.us : post.them;
            // The mon that was active at turn start — or, on a switch click,
            // the arrival (which paid entry hazards / entry effects) INSTEAD:
            // the log does not show the outgoing mon's HP again until it
            // re-enters (a Regenerator heal is invisible until then), so its
            // benched state cannot be checked.
            std::vector<size_t> toCheck{activeIdx[side]};
            if (clicks[side].action.kind == Action::Switch &&
                clicks[side].action.switchTo != activeIdx[side]) {
                toCheck = {clicks[side].action.switchTo};
            }
            for (const size_t a : toCheck) {
                if (a >= team.size() || a >= s.mons.size()) continue;
                const battle::ObservedPokemon& real = team[a];
                const SimMon& sim = s.mons[a];
                const std::string who = sim.c.species.str() + " (" +
                                        (sim.c.item.empty() ? "-" : sim.c.item.str()) + "/" +
                                        (sim.c.ability.empty() ? "-" : sim.c.ability.str()) + ")";
                const int realHp = real.fainted ? 0 : real.hpPercent();
                const bool realFaint = real.fainted;
                check("faint", realFaint == sim.fainted(),
                      std::string(realFaint ? "log fainted, sim alive" : "sim fainted, log alive") +
                          ": " + who + " | " + causeMoves);
                if (!realFaint && !sim.fainted()) {
                    const int d = realHp - sim.c.hpPercent;
                    check("hp", std::abs(d) <= 1,
                          (d > 0 ? "sim over-damaged " : "sim under-damaged ") + who + " by " +
                              std::to_string(std::abs(d)) + "pp | " + causeMoves);
                    check("status", real.status == data::statusName(sim.c.status),
                          "log '" + real.status + "' sim '" +
                              std::string(data::statusName(sim.c.status)) + "' on " + who + " | " +
                              causeMoves);
                    // Boosts / volatiles only while the mon is still the active one.
                    if (real.active && s.active == a) {
                        const battle::Boosts& rb = v.opponentBoosts();
                        const battle::Boosts& sb = sim.c.boosts;
                        const bool sameBoosts = rb.atk == sb.atk && rb.def == sb.def &&
                                                rb.spa == sb.spa && rb.spd == sb.spd &&
                                                rb.spe == sb.spe;
                        check("boosts", sameBoosts,
                              "log " + std::to_string(rb.atk) + "/" + std::to_string(rb.def) + "/" +
                                  std::to_string(rb.spa) + "/" + std::to_string(rb.spd) + "/" +
                                  std::to_string(rb.spe) + " sim " + std::to_string(sb.atk) + "/" +
                                  std::to_string(sb.def) + "/" + std::to_string(sb.spa) + "/" +
                                  std::to_string(sb.spd) + "/" + std::to_string(sb.spe) + " on " +
                                  who + " | " + causeMoves);
                        check("volatiles",
                              real.substitute == sim.substitute &&
                                  real.leechSeed == sim.leechSeed && real.confused == sim.confused,
                              std::string("sub/seed/conf log ") + (real.substitute ? "1" : "0") +
                                  (real.leechSeed ? "1" : "0") + (real.confused ? "1" : "0") +
                                  " sim " + (sim.substitute ? "1" : "0") +
                                  (sim.leechSeed ? "1" : "0") + (sim.confused ? "1" : "0") +
                                  " on " + who + " | " + causeMoves);
                    }
                }
            }
        }
        const battle::BattleState& v0 = live_.view[0];
        check("weather", v0.weather() == data::weatherName(post.weather),
              "log '" + v0.weather() + "' sim '" + std::string(data::weatherName(post.weather)) +
                  "' | " + causeMoves);
        check("terrain", v0.terrain() == data::terrainName(post.terrain),
              "log '" + v0.terrain() + "' sim '" + std::string(data::terrainName(post.terrain)) +
                  "' | " + causeMoves);
        for (int side = 0; side < 2; ++side) {
            const battle::SideConditions& rc = viewOf(live_, side).opponentConditions();
            const battle::SideConditions& sc = (side == 0 ? post.us : post.them).cond;
            check("hazards",
                  rc.stealthRock == sc.stealthRock && rc.spikes == sc.spikes &&
                      rc.toxicSpikes == sc.toxicSpikes && rc.stickyWeb == sc.stickyWeb,
                  "side " + std::to_string(side + 1) + " SR/spk/tspk/web log " +
                      std::to_string(rc.stealthRock) + std::to_string(rc.spikes) +
                      std::to_string(rc.toxicSpikes) + std::to_string(rc.stickyWeb) + " sim " +
                      std::to_string(sc.stealthRock) + std::to_string(sc.spikes) +
                      std::to_string(sc.toxicSpikes) + std::to_string(sc.stickyWeb) + " | " +
                      causeMoves);
            check("screens",
                  rc.reflect == sc.reflect && rc.lightScreen == sc.lightScreen &&
                      rc.auroraVeil == sc.auroraVeil && rc.tailwind == sc.tailwind,
                  "side " + std::to_string(side + 1) + " refl/ls/veil/tw log " +
                      std::to_string(rc.reflect) + std::to_string(rc.lightScreen) +
                      std::to_string(rc.auroraVeil) + std::to_string(rc.tailwind) + " sim " +
                      std::to_string(sc.reflect) + std::to_string(sc.lightScreen) +
                      std::to_string(sc.auroraVeil) + std::to_string(sc.tailwind) + " | " +
                      causeMoves);
        }
        if (!exact && verbose_) {
            for (const auto& m : msgs) {
                std::printf("    |%s", m.type.c_str());
                for (const auto& a : m.args) std::printf("|%s", a.c_str());
                std::printf("\n");
            }
        }
        if (exact) {
            ++tally_.exactTurns;
            if (allKnown) ++tally_.exactAllKnown;
        }
    }

    // HP% of `k` as it stood right before message index `at` in this turn:
    // the pre-turn tracker value, advanced through the turn's earlier lines.
    int hpAt(const std::string& k, const std::vector<protocol::Message>& msgs, size_t at) const {
        int hp = 100;
        if (const auto it = preHp_.find(k); it != preHp_.end()) hp = it->second;
        for (size_t j = 0; j < at; ++j) {
            const auto& m = msgs[j];
            if (m.args.empty() || sideOf(m.args[0]) < 0) continue;
            if (key(sideOf(m.args[0]), m.args[0]) != k) continue;
            if ((m.type == "switch" || m.type == "drag") && m.args.size() > 2) {
                hp = hpPercentOf(m.args[2]);
            } else if ((m.type == "-damage" || m.type == "-heal" || m.type == "-sethp") &&
                       m.args.size() > 1) {
                hp = hpPercentOf(m.args[1]);
            }
        }
        return hp;
    }

    const data::Dex& dex_;
    Tally& tally_;
    bool verbose_;
    std::string userIds_[2];
    int sideToPlayer_[2] = {0, 1};
    std::unordered_map<std::string, std::pair<std::string, std::string>> oracle_[2];
    Snapshot live_, pre_;
    std::unordered_map<std::string, int> hp_, preHp_;    // "side:nick" -> hp%
    std::unordered_map<std::string, int> tox_, preTox_;  // "side:nick" -> tox ticks served
    int damageBase_[2] = {0, 0};
};

void report(const Tally& t) {
    std::printf(
        "turn-fidelity: %ld replays, %ld turns, %ld reconstructed (%.1f%%), "
        "%ld all-known (%.1f%% of reconstructed), %ld with a crit\n",
        t.replays, t.turns, t.reconstructed, t.turns ? 100.0 * t.reconstructed / t.turns : 0.0,
        t.allKnown, t.reconstructed ? 100.0 * t.allKnown / t.reconstructed : 0.0, t.crits);
    std::printf("skipped:\n");
    for (const auto& [reason, n] : t.skipped) {
        std::printf("  %-52s %6ld (%.1f%% of turns)\n", reason.c_str(), n,
                    t.turns ? 100.0 * n / t.turns : 0.0);
    }
    std::printf("\n%-10s %8s %8s %7s\n", "field", "checked", "mismatch", "rate");
    for (const char* f : kFieldOrder) {
        const auto it = t.fields.find(f);
        if (it == t.fields.end()) continue;
        std::printf("%-10s %8ld %8ld %6.2f%%\n", f, it->second.checked, it->second.mismatch,
                    it->second.rate());
    }
    std::printf(
        "\nturns with every field exact: %ld/%ld = %.1f%%  (all-known slice %ld/%ld = "
        "%.1f%%)\n",
        t.exactTurns, t.reconstructed,
        t.reconstructed ? 100.0 * t.exactTurns / t.reconstructed : 0.0, t.exactAllKnown, t.allKnown,
        t.allKnown ? 100.0 * t.exactAllKnown / t.allKnown : 0.0);
    // Top causes per field, aggregated by the move pair (the mon-specific
    // detail is dropped for the ranking so the same mechanic sums up).
    for (const char* f : kFieldOrder) {
        const auto it = t.fields.find(f);
        if (it == t.fields.end() || it->second.mismatch == 0) continue;
        std::map<std::string, long> byMoves;
        for (const auto& [cause, n] : it->second.causes) {
            const size_t bar = cause.rfind(" | ");
            byMoves[bar == std::string::npos ? cause : cause.substr(bar + 3)] += n;
        }
        std::vector<std::pair<long, std::string>> top;
        for (const auto& [k, n] : byMoves) top.push_back({n, k});
        std::sort(top.begin(), top.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        std::printf("\ntop %s mismatch causes (click pair p1 / p2):\n", f);
        for (size_t i = 0; i < top.size() && i < 12; ++i) {
            std::printf("  %5ld  %s\n", top[i].first, top[i].second.c_str());
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string dataDir = "data";
    std::vector<std::string> inputs;
    long limit = 0;
    bool verbose = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "-d") && i + 1 < argc) {
            dataDir = argv[++i];
        } else if (!std::strcmp(argv[i], "--limit") && i + 1 < argc) {
            limit = std::atol(argv[++i]);
        } else if (!std::strcmp(argv[i], "--verbose")) {
            verbose = true;
        } else {
            inputs.push_back(argv[i]);
        }
    }
    if (inputs.empty()) {
        std::fprintf(
            stderr,
            "usage: turn-fidelity [-d data] [--limit N] [--verbose] <file.json | dir> ...\n");
        return 2;
    }
    data::Dex dex;
    try {
        dex = data::Dex::load(dataDir);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "cannot load dex from %s: %s\n", dataDir.c_str(), e.what());
        return 2;
    }
    std::vector<fs::path> files =
        replay::collectFiles(std::vector<fs::path>(inputs.begin(), inputs.end()));
    if (limit > 0 && static_cast<long>(files.size()) > limit) files.resize(limit);
    Tally tally;
    for (const auto& f : files) {
        json replay;
        try {
            replay = replay::load(f);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "skip %s: %s\n", f.string().c_str(), e.what());
            continue;
        }
        if (verbose) std::printf("# %s\n", f.string().c_str());
        Replay r(dex, tally, verbose);
        r.run(replay);
    }
    report(tally);
    return 0;
}
