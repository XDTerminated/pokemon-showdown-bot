// belief-eval: the offline gate of the opponent belief state (master plan
// Step 7, docs/internal/belief-state-2026-08-27.md).
//
// Walks every corpus replay from BOTH players' perspectives, keeps one
// OpponentBelief per opponent mon updated turn by turn from the same
// protocol lines BattleState::observe consumes, and at every |turn| scores
// the mon's EVENTUAL truth (item / ability / role as revealed by replay end)
// under three models:
//   sampler  - what sampleRevealedSet draws today: reveals only (role uniform
//              over the compatible roles, item uniform within the role, the
//              generator's ability marginal);
//   predict  - predictSet's marginals: uniform over possibleItems /
//              possibleAbilities (Boots read included), roles as above;
//   belief   - reveals + hazards + clicks + damage bands + turn order.
// Only mons whose item AND ability are eventually revealed count (the
// sim-fidelity oracle slice), only facts still hidden at scoring time are
// scored, and a role fact exists only when exactly one role fits the final
// reveals. Held-out protocol: the corpus is split 50/50 by replay id and
// both halves are reported (nothing is fitted yet, so they should agree).
//
//   build/release/belief-eval <data dir> <corpus dir | files...>
//                              [--limit N] [--json out.json] [--verbose]
//                              [--no-hazards] [--no-clicks] [--no-damage] [--no-turnorder]

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/opponent_belief.h"
#include "battle/opponent_model.h"
#include "data/dex.h"
#include "protocol/message.h"
#include "replay_common.h"
#include "util/ids.h"

using nlohmann::json;

namespace {

// Ablations (--no-<source>): the belief skips that channel, everything else
// unchanged, so each source's contribution is measurable on its own.
bool g_use[static_cast<int>(battle::BeliefSource::Count)] = {true, true, true, true, true};
bool use(battle::BeliefSource s) {
    return g_use[static_cast<int>(s)];
}
// Species whose eventual truth the belief put at ~0 (contradicted reveals:
// a set the data file no longer carries, Illusion, ...).
std::map<std::string, long> g_zeroSpecies;

int sideOf(const std::string& ident) {
    if (ident.size() < 2 || ident[0] != 'p') return -1;
    if (ident[1] == '1') return 0;
    if (ident[1] == '2') return 1;
    return -1;
}

bool hasFromTag(const std::vector<std::string>& args) {
    return protocol::fromTag(args) != nullptr;
}

double hpPercentOf(const std::string& cond) {  // "123/263 par" -> 46.77, "0 fnt" -> 0
    if (cond.empty() || cond[0] == '0') return 0;
    const size_t slash = cond.find('/');
    if (slash == std::string::npos) return 0;
    const double cur = std::atof(cond.c_str());
    const double mx = std::atof(cond.c_str() + slash + 1);
    return mx > 0 ? 100.0 * cur / mx : 0;
}

battle::calc::Combatant toCombatant(const battle::ObservedPokemon& p, const battle::Boosts& boosts,
                                    const data::Dex& dex) {
    battle::calc::Combatant c;
    c.level = p.level();
    c.species = p.species;
    c.hpPercent = p.hpPercent();
    c.status = data::statusFromName(p.status);
    c.teraType = data::typeFromName(p.teraType);
    c.ability = p.ability;
    c.item = p.item;
    c.boosts = boosts;
    if (const data::Species* sp = p.species.empty() ? nullptr : dex.species(p.species)) {
        c.types = sp->types;
        c.stats = battle::calc::estimateRandbatsStats(sp->baseStats, c.level);
        c.weightKg = sp->weightkg;
        c.nfe = sp->nfe;
    }
    if (!p.typesOverride.empty()) c.types = data::TypeList(p.typesOverride);
    c.itemGone = p.item.empty() && !p.lastItem.empty();
    if (p.active && p.lastItem == "boosterenergy") c.boosterActivated = true;
    c.disguiseBusted = battle::calc::shieldBroken(c);
    c.proteanUsed = !p.typesOverride.empty();
    return c;
}

// Strict role fit (every reveal honoured, no relaxation): the roles a mon's
// final evidence leaves. Exactly one = the truth role.
std::vector<std::string> strictRoles(const battle::ObservedPokemon& mon, const data::Dex& dex) {
    std::vector<std::string> out;
    const data::RandbatsSet* set = dex.randbats(mon.species);
    if (!set) return out;
    const std::string item = battle::generatedItemEvidence(mon);
    for (const auto& role : set->roles) {
        bool ok = true;
        for (const auto& m : mon.moves) {
            ok = ok && std::find(role.moves.begin(), role.moves.end(), m) != role.moves.end();
        }
        auto hasId = [](const std::vector<std::string>& names, const std::string& id) {
            for (const auto& n : names) {
                if (util::toId(n) == id) return true;
            }
            return false;
        };
        if (!mon.ability.empty() && !hasId(role.abilities, mon.ability)) ok = false;
        if (!item.empty() && !hasId(role.items, item)) ok = false;
        if (!mon.teraType.empty() && std::find(role.teraTypes.begin(), role.teraTypes.end(),
                                               mon.teraType) == role.teraTypes.end()) {
            ok = false;
        }
        if (ok) out.push_back(role.name);
    }
    return out;
}

// ---- scoring -----------------------------------------------------------------

enum Model { kSampler = 0, kPredict, kBelief, kModels };
const char* const kModelNames[kModels] = {"sampler", "predict", "belief"};
enum Fact { kItem = 0, kAbility, kRole, kFacts };
const char* const kFactNames[kFacts] = {"item", "ability", "role"};
constexpr int kBuckets = 3;  // turn 1-3 / 4-8 / 9+
const char* const kBucketNames[kBuckets] = {"t1-3", "t4-8", "t9+"};
int bucketOf(int turn) {
    return turn <= 3 ? 0 : turn <= 8 ? 1 : 2;
}

struct Cell {
    long n = 0;
    double nll = 0;    // sum of -ln P(truth), P floored at 1e-6
    double brier = 0;  // sum over classes (p - y)^2
    long top1 = 0;
    long zero = 0;  // truth had P < 1e-6 (contradicted)
    void add(double pTruth, double brierScore, bool top) {
        ++n;
        nll += -std::log(std::max(pTruth, 1e-6));
        brier += brierScore;
        if (top) ++top1;
        if (pTruth < 1e-6) ++zero;
    }
    json toJson() const {
        return {{"n", n},
                {"nll", n ? nll / n : 0.0},
                {"brier", n ? brier / n : 0.0},
                {"top1", n ? static_cast<double>(top1) / n : 0.0},
                {"zero", zero}};
    }
};

struct Tally {
    // [half][model][fact][bucket]
    Cell cell[2][kModels][kFacts][kBuckets];
    long replays = 0, skipped = 0, monsScored = 0;
    long damageEvents = 0, turnOrderEvents = 0;
    long changes[static_cast<int>(battle::BeliefSource::Count)] = {};
    // Facts scored while the source had changed that mon's belief at least once.
    long factsTouched[static_cast<int>(battle::BeliefSource::Count)] = {};
};

void score(const std::map<std::string, double>& marg, const std::string& truth, Cell& c) {
    double p = 0, brier = 0, best = -1;
    std::string top;
    for (const auto& [k, v] : marg) {
        const double y = k == truth ? 1.0 : 0.0;
        brier += (v - y) * (v - y);
        if (k == truth) p = v;
        if (v > best) {
            best = v;
            top = k;
        }
    }
    if (marg.find(truth) == marg.end()) brier += 1.0;  // the truth is not even a class
    c.add(p, brier, top == truth && best > 0);
}

// ---- the walk ----------------------------------------------------------------

struct MonBeliefs {
    battle::OpponentBelief sampler, belief;
    bool touched[static_cast<int>(battle::BeliefSource::Count)] = {};
};

struct Truth {
    std::string item, ability, role;
};

class Walker {
public:
    Walker(const data::Dex& dex, Tally& tally, bool verbose)
        : dex_(dex), tally_(tally), verbose_(verbose) {}

    void run(const json& replay, int half) {
        if (!replay.contains("log") || !replay.contains("players")) return;
        const std::string log = replay::logOf(replay);
        const auto& players = replay["players"];
        if (!players.is_array() || players.size() < 2) return;
        userIds_[0] = util::toId(players[0].get<std::string>());
        userIds_[1] = util::toId(players[1].get<std::string>());
        if (userIds_[0].empty() || userIds_[1].empty() || userIds_[0] == userIds_[1]) {
            ++tally_.skipped;
            return;
        }
        const std::vector<protocol::Message> msgs = protocol::parseFrame(log);
        ++tally_.replays;
        oraclePass(msgs);
        for (int i = 0; i < 2; ++i) {
            view_[i] = battle::BattleState{};
            beliefs_[i].clear();
        }
        half_ = half;
        turn_ = 0;
        resetTurn();
        for (const protocol::Message& m : msgs) {
            if (m.type == "player" && m.args.size() > 1 &&
                (m.args[0] == "p1" || m.args[0] == "p2")) {
                const int side = m.args[0] == "p1" ? 0 : 1;
                const std::string uid = util::toId(m.args[1]);
                for (int i = 0; i < 2; ++i) {
                    if (uid == userIds_[i]) sideToPlayer_[side] = i;
                }
            }
            beforeObserve(m);
            view_[0].observe(m, userIds_[0]);
            view_[1].observe(m, userIds_[1]);
            afterObserve(m);
            if (m.type == "turn" && m.args.size() > 0) {
                turn_ = std::atoi(m.args[0].c_str());
                refreshAndScore();
                resetTurn();
            }
        }
    }

private:
    // ---- oracle: the eventual truth per (player, species) ----
    void oraclePass(const std::vector<protocol::Message>& msgs) {
        battle::BattleState pre[2];
        bool tricked[2] = {false, false};
        int sideToPlayer[2] = {0, 1};
        for (const protocol::Message& m : msgs) {
            if (m.type == "player" && m.args.size() > 1 &&
                (m.args[0] == "p1" || m.args[0] == "p2")) {
                const int side = m.args[0] == "p1" ? 0 : 1;
                const std::string uid = util::toId(m.args[1]);
                for (int i = 0; i < 2; ++i) {
                    if (uid == userIds_[i]) sideToPlayer[side] = i;
                }
            }
            if ((m.type == "-item" || m.type == "-enditem") && !m.args.empty()) {
                for (const auto& a : m.args) {
                    if (a.find("Trick") != std::string::npos ||
                        a.find("Switcheroo") != std::string::npos ||
                        a.find("Thief") != std::string::npos ||
                        a.find("Covet") != std::string::npos ||
                        a.find("Magician") != std::string::npos ||
                        a.find("Pickpocket") != std::string::npos) {
                        tricked[0] = tricked[1] = true;  // both sides swapped
                    }
                }
            }
            pre[0].observe(m, userIds_[0]);
            pre[1].observe(m, userIds_[1]);
        }
        for (int p = 0; p < 2; ++p) {
            truth_[p].clear();
            for (const auto& mon : pre[p].opponentTeam()) {
                if (mon.species.empty() || tricked[p] || mon.itemSwapped) continue;
                Truth t;
                t.item = battle::generatedItemEvidence(mon);
                t.ability = mon.ability;
                if (t.item.empty() || t.ability.empty()) continue;
                const std::vector<std::string> roles = strictRoles(mon, dex_);
                if (roles.size() == 1) t.role = roles[0];
                truth_[p][mon.species] = t;
            }
        }
        (void)sideToPlayer;
    }

    MonBeliefs* beliefFor(int player, const std::string& species) {
        auto it = beliefs_[player].find(species);
        if (it == beliefs_[player].end()) {
            MonBeliefs mb;
            mb.sampler = battle::OpponentBelief(species, dex_);
            mb.belief = battle::OpponentBelief(species, dex_);
            it = beliefs_[player].emplace(species, std::move(mb)).first;
        }
        return it->second.belief.valid() ? &it->second : nullptr;
    }

    // ---- per-turn state for the damage and turn-order channels ----
    struct Pending {
        bool live = false;
        int defSide = -1;
        std::string defIdent;  // "p1a"
        battle::DamageObservation obs;
        int owner = -1;  // the player whose belief this feeds
        std::string attackerSpecies;
        double hpNow = 0;
        bool sawDamage = false, crit = false;
    } pending_;
    int movesThisTurn_ = 0;
    bool turnTainted_ = false;
    int firstMoverSide_ = -1;
    std::string firstMoveId_;
    bool actedThisTurn_[2] = {false, false};
    bool switchedThisTurn_[2] = {false, false};

    void resetTurn() {
        movesThisTurn_ = 0;
        turnTainted_ = false;
        firstMoverSide_ = -1;
        firstMoveId_.clear();
        actedThisTurn_[0] = actedThisTurn_[1] = false;
        switchedThisTurn_[0] = switchedThisTurn_[1] = false;
    }

    void flushDamage() {
        if (!pending_.live) return;
        pending_.live = false;
        if (!pending_.sawDamage || pending_.crit) return;
        pending_.obs.hpAfter = pending_.hpNow;
        if (pending_.obs.hpBefore - pending_.obs.hpAfter <= 0.01) return;
        MonBeliefs* mb = beliefFor(pending_.owner, pending_.attackerSpecies);
        if (!mb) return;
        if (!use(battle::BeliefSource::Damage)) return;
        const int before = mb->belief.changes(battle::BeliefSource::Damage);
        mb->belief.onDamage(pending_.obs, dex_);
        ++tally_.damageEvents;
        if (mb->belief.changes(battle::BeliefSource::Damage) != before) {
            mb->touched[static_cast<int>(battle::BeliefSource::Damage)] = true;
        }
    }

    // Lines read BEFORE the views observe them (the pre-event state is what
    // a damage band and a speed read are computed against).
    void beforeObserve(const protocol::Message& m) {
        const auto& args = m.args;
        if (pending_.live && m.type == "-crit" && !args.empty() &&
            args[0].substr(0, 3) == pending_.defIdent) {
            pending_.crit = true;
        }
        if (pending_.live && m.type == "-damage" && args.size() > 1 &&
            args[0].substr(0, 3) == pending_.defIdent && !hasFromTag(args)) {
            pending_.hpNow = hpPercentOf(args[1]);
            pending_.sawDamage = true;
        }
        if (m.type == "turn" || m.type == "-miss" || m.type == "-immune" || m.type == "-fail" ||
            m.type == "move" || m.type == "switch" || m.type == "drag" || m.type == "faint") {
            flushDamage();
        }
        if ((m.type == "switch" || m.type == "drag" || m.type == "replace" || m.type == "cant") &&
            !args.empty()) {
            turnTainted_ = true;
            const int side = sideOf(args[0]);
            if (side >= 0 && m.type != "cant")
                actedThisTurn_[side] = switchedThisTurn_[side] = true;
        }
        if (m.type == "move" && args.size() > 1) {
            onMoveLine(args);
            const int side = sideOf(args[0]);
            if (side >= 0) actedThisTurn_[side] = true;
        }
    }

    void afterObserve(const protocol::Message& m) { (void)m; }

    void onMoveLine(const std::vector<std::string>& args) {
        const int aSide = sideOf(args[0]);
        if (aSide < 0) return;
        const std::string moveId = util::toId(args[1]);
        const data::MoveData* md = dex_.move(moveId);
        const bool called = hasFromTag(args);
        // --- turn order (the manager's observeTurnOrder rules, both perspectives) ---
        ++movesThisTurn_;
        if (movesThisTurn_ == 1) {
            firstMoverSide_ = aSide;
            firstMoveId_ = moveId;
        } else if (movesThisTurn_ == 2 && !turnTainted_ && firstMoverSide_ >= 0 &&
                   firstMoverSide_ != aSide && !called) {
            turnOrderRead(firstMoverSide_, firstMoveId_, aSide, moveId);
        }
        // --- damage: the attacker is an opponent of the defender's player ---
        if (args.size() < 3 || called || !md) return;
        const int dSide = sideOf(args[2]);
        if (dSide < 0 || dSide == aSide) return;
        if (md->category == data::MoveCategory::Status || md->basePower <= 0) return;
        if (md->variableMultihit || md->fixedDamage > 0 || md->damageIsLevel || md->willCrit)
            return;
        const int aP = sideToPlayer_[aSide];
        const int dP = sideToPlayer_[dSide];
        const battle::BattleState& aView = view_[dP];  // the attacker as its opponent sees it
        const battle::BattleState& dView = view_[aP];  // the defender as ITS opponent sees it
        const auto* atk = aView.opponentActive();
        const auto* def = dView.opponentActive();
        if (!atk || !def || atk->species.empty() || def->species.empty()) return;
        if (def->substitute || !atk->transformedInto.empty() || !def->transformedInto.empty()) {
            return;
        }
        if (truth_[dP].find(atk->species) == truth_[dP].end()) return;  // never scored anyway
        battle::DamageObservation obs;
        obs.move = md;
        obs.attacker = toCombatant(*atk, aView.opponentBoosts(), dex_);
        // The defender is only observed too: every configuration it may be
        // in. Items that change damage TAKEN (Assault Vest, Eviolite) and its
        // possible abilities; anything else prices the same.
        const battle::calc::Combatant base = toCombatant(*def, dView.opponentBoosts(), dex_);
        const battle::PredictedSet pd = battle::predictSet(*def, dex_);
        std::vector<std::string> items;
        if (!def->item.empty())
            items = {def->item};
        else {
            items = {""};
            for (const auto& i : pd.possibleItems) {
                if (i == "assaultvest" || i == "eviolite") items.push_back(i);
            }
        }
        std::vector<std::string> abilities;
        if (!def->ability.empty())
            abilities = {def->ability};
        else
            abilities = pd.possibleAbilities;
        if (abilities.empty()) abilities = {""};
        if (abilities.size() > 4) abilities.resize(4);
        for (const auto& i : items) {
            for (const auto& a : abilities) {
                battle::calc::Combatant d = base;
                d.item = i;
                d.ability = a;
                obs.defenders.push_back(d);
            }
        }
        obs.ctx.weather = data::weatherFromName(view_[0].weather());
        obs.ctx.terrain = data::terrainFromName(view_[0].terrain());
        obs.ctx.defenderSide = &dView.opponentConditions();
        obs.ctx.movesLast = actedThisTurn_[dSide];
        obs.ctx.defenderSwitchedIn = switchedThisTurn_[dSide];
        int fallen = 0;
        for (const auto& mon : aView.opponentTeam()) {
            if (mon.fainted) ++fallen;
        }
        obs.ctx.attackerFallen = fallen;
        obs.hpBefore = def->hpPercent();
        pending_.live = true;
        pending_.defSide = dSide;
        pending_.defIdent = args[2].substr(0, 3);
        pending_.obs = std::move(obs);
        pending_.owner = dP;
        pending_.attackerSpecies = atk->species;
        pending_.hpNow = pending_.obs.hpBefore;
        pending_.sawDamage = false;
        pending_.crit = false;
    }

    // Our own speed band, as the observing player knows it offline: the
    // neutral estimate up to every speed source the mon may still hold.
    static void speedBand(const battle::ObservedPokemon& mon, const battle::Boosts& boosts,
                          bool tailwind, const std::string& weather, const std::string& terrain,
                          const data::Dex& dex, double& lo, double& hi) {
        battle::calc::Combatant c = toCombatant(mon, boosts, dex);
        const battle::PredictedSet ps = battle::predictSet(mon, dex);
        std::vector<std::string> items = {c.item.str()};
        if (c.item.empty() && !c.itemGone) {
            for (const auto& i : ps.possibleItems) {
                if (i == "choicescarf" || i == "boosterenergy") items.push_back(i);
            }
        }
        std::vector<std::string> abilities = {c.ability.str()};
        if (c.ability.empty()) {
            for (const auto& a : ps.possibleAbilities) abilities.push_back(a);
        }
        lo = 1e9;
        hi = 0;
        for (const auto& i : items) {
            for (const auto& a : abilities) {
                battle::calc::Combatant v = c;
                v.item = i;
                v.ability = a;
                const double s = battle::calc::effectiveSpeed(
                    v, tailwind, data::weatherFromName(weather), data::terrainFromName(terrain));
                lo = std::min(lo, s);
                hi = std::max(hi, s);
            }
        }
    }

    void turnOrderRead(int firstSide, const std::string& firstMove, int secondSide,
                       const std::string& secondMove) {
        (void)secondSide;  // the first mover's side already fixes both
        if (view_[0].trickRoom()) return;
        const data::MoveData* a = dex_.move(firstMove);
        const data::MoveData* b = dex_.move(secondMove);
        if (!a || !b || a->priority != b->priority) return;
        // Priority the dex numbers do not carry: Prankster (status moves),
        // Gale Wings (Flying), Triage (healing / drain), Grassy Glide.
        for (const data::MoveData* m : {a, b}) {
            if (m->category == data::MoveCategory::Status || m->type == data::Type::Flying ||
                m->heals || m->drainFraction > 0) {
                return;
            }
        }
        if (view_[0].terrain() == "grassyterrain" &&
            (firstMove == "grassyglide" || secondMove == "grassyglide")) {
            return;
        }
        // Both perspectives: for player p the opponent is the mover on the
        // other side.
        for (int p = 0; p < 2; ++p) {
            const int oppSide = sideToPlayer_[0] == p ? 1 : 0;
            const int ourSide = 1 - oppSide;
            const bool theyFirst = firstSide == oppSide;
            const battle::BattleState& oppView = view_[p];      // their mon as we see it
            const battle::BattleState& ourView = view_[1 - p];  // our mon as THEY see it
            const auto* opp = oppView.opponentActive();
            const auto* our = ourView.opponentActive();
            if (!opp || !our || opp->species.empty() || our->species.empty()) continue;
            if (!opp->transformedInto.empty() || !our->transformedInto.empty()) continue;
            if (truth_[p].find(opp->species) == truth_[p].end()) continue;
            MonBeliefs* mb = beliefFor(p, opp->species);
            if (!mb) continue;
            battle::TurnOrderObservation obs;
            obs.theyMovedFirst = theyFirst;
            obs.attacker = toCombatant(*opp, oppView.opponentBoosts(), dex_);
            obs.theirTailwind = oppView.opponentConditions().tailwind;
            obs.weather = view_[0].weather();
            obs.terrain = view_[0].terrain();
            speedBand(*our, ourView.opponentBoosts(), ourView.opponentConditions().tailwind,
                      obs.weather, obs.terrain, dex_, obs.ourSpeedMin, obs.ourSpeedMax);
            (void)ourSide;
            if (!use(battle::BeliefSource::TurnOrder)) continue;
            const int before = mb->belief.changes(battle::BeliefSource::TurnOrder);
            mb->belief.onTurnOrder(obs);
            ++tally_.turnOrderEvents;
            if (mb->belief.changes(battle::BeliefSource::TurnOrder) != before) {
                mb->touched[static_cast<int>(battle::BeliefSource::TurnOrder)] = true;
            }
        }
    }

    // ---- at every |turn|: refresh the idempotent channels and score ----
    void refreshAndScore() {
        for (int p = 0; p < 2; ++p) {
            for (const auto& mon : view_[p].opponentTeam()) {
                if (mon.species.empty() || mon.fainted) continue;
                const auto tit = truth_[p].find(mon.species);
                if (tit == truth_[p].end()) continue;
                MonBeliefs* mb = beliefFor(p, mon.species);
                if (!mb) continue;
                mb->sampler.onReveal(mon);
                auto touch = [&](battle::BeliefSource s, auto&& call) {
                    const int before = mb->belief.changes(s);
                    call();
                    if (mb->belief.changes(s) != before) mb->touched[static_cast<int>(s)] = true;
                };
                touch(battle::BeliefSource::Reveal, [&] { mb->belief.onReveal(mon); });
                if (use(battle::BeliefSource::Hazards)) {
                    touch(battle::BeliefSource::Hazards, [&] { mb->belief.onHazards(mon); });
                }
                if (use(battle::BeliefSource::Clicks)) {
                    touch(battle::BeliefSource::Clicks, [&] { mb->belief.onClicks(mon); });
                }
                scoreMon(p, mon, tit->second, *mb);
            }
        }
    }

    void scoreMon(int p, const battle::ObservedPokemon& mon, const Truth& truth, MonBeliefs& mb) {
        const int b = bucketOf(turn_);
        const battle::PredictedSet ps = battle::predictSet(mon, dex_);
        const auto ms = mb.sampler.marginals();
        const auto mbf = mb.belief.marginals();
        bool scoredAny = false;
        // Item: hidden while no generated-item evidence exists.
        if (battle::generatedItemEvidence(mon).empty()) {
            score(ms.item, truth.item, tally_.cell[half_][kSampler][kItem][b]);
            std::map<std::string, double> uni;
            for (const auto& i : ps.possibleItems) uni[i] = 1.0 / ps.possibleItems.size();
            if (ps.knownItemless) uni[""] = 1.0;
            score(uni, truth.item, tally_.cell[half_][kPredict][kItem][b]);
            score(mbf.item, truth.item, tally_.cell[half_][kBelief][kItem][b]);
            if (!mbf.item.count(truth.item) || mbf.item.at(truth.item) < 1e-6) {
                ++g_zeroSpecies[mon.species + " item=" + truth.item];
            }
            scoredAny = true;
        }
        if (mon.ability.empty()) {
            score(ms.ability, truth.ability, tally_.cell[half_][kSampler][kAbility][b]);
            std::map<std::string, double> uni;
            for (const auto& a : ps.possibleAbilities) uni[a] = 1.0 / ps.possibleAbilities.size();
            score(uni, truth.ability, tally_.cell[half_][kPredict][kAbility][b]);
            score(mbf.ability, truth.ability, tally_.cell[half_][kBelief][kAbility][b]);
            if (!mbf.ability.count(truth.ability) || mbf.ability.at(truth.ability) < 1e-6) {
                ++g_zeroSpecies[mon.species + " ability=" + truth.ability];
            }
            scoredAny = true;
        }
        if (!truth.role.empty() && strictRoles(mon, dex_).size() > 1) {
            score(ms.role, truth.role, tally_.cell[half_][kSampler][kRole][b]);
            score(ms.role, truth.role, tally_.cell[half_][kPredict][kRole][b]);  // same prior
            score(mbf.role, truth.role, tally_.cell[half_][kBelief][kRole][b]);
            scoredAny = true;
        }
        if (scoredAny) {
            ++tally_.monsScored;
            for (int s = 0; s < static_cast<int>(battle::BeliefSource::Count); ++s) {
                if (mb.touched[s]) ++tally_.factsTouched[s];
            }
        }
        if (verbose_ && scoredAny) {
            std::printf("  t%d p%d %s item=%s P=%.3f/%.3f ability=%s P=%.3f/%.3f\n", turn_, p,
                        mon.species.c_str(), truth.item.c_str(),
                        ms.item.count(truth.item) ? ms.item.at(truth.item) : 0.0,
                        mbf.item.count(truth.item) ? mbf.item.at(truth.item) : 0.0,
                        truth.ability.c_str(),
                        ms.ability.count(truth.ability) ? ms.ability.at(truth.ability) : 0.0,
                        mbf.ability.count(truth.ability) ? mbf.ability.at(truth.ability) : 0.0);
        }
    }

    const data::Dex& dex_;
    Tally& tally_;
    bool verbose_;
    std::string userIds_[2];
    int sideToPlayer_[2] = {0, 1};
    battle::BattleState view_[2];  // view_[i] = player i's view of THEIR opponent
    std::unordered_map<std::string, MonBeliefs> beliefs_[2];
    std::unordered_map<std::string, Truth> truth_[2];
    int half_ = 0;
    int turn_ = 0;
};

void printTable(const Tally& t) {
    std::printf("%-8s %-8s %-6s | %8s %8s %8s %6s | per model\n", "half", "fact", "bucket", "n",
                "nll", "brier", "top1");
    for (int h = 0; h < 2; ++h) {
        for (int f = 0; f < kFacts; ++f) {
            for (int b = -1; b < kBuckets; ++b) {
                for (int m = 0; m < kModels; ++m) {
                    Cell c;
                    if (b < 0) {
                        for (int bb = 0; bb < kBuckets; ++bb) {
                            const Cell& x = t.cell[h][m][f][bb];
                            c.n += x.n;
                            c.nll += x.nll;
                            c.brier += x.brier;
                            c.top1 += x.top1;
                            c.zero += x.zero;
                        }
                    } else {
                        c = t.cell[h][m][f][b];
                    }
                    std::printf("%-8s %-8s %-6s | %8ld %8.4f %8.4f %6.3f | %s (zero %ld)\n",
                                h == 0 ? "A" : "B", kFactNames[f], b < 0 ? "all" : kBucketNames[b],
                                c.n, c.n ? c.nll / c.n : 0.0, c.n ? c.brier / c.n : 0.0,
                                c.n ? static_cast<double>(c.top1) / c.n : 0.0, kModelNames[m],
                                c.zero);
                }
            }
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr,
                     "usage: belief-eval <data dir> <corpus dir | files...> [--limit N] "
                     "[--json out] [--verbose]\n");
        return 2;
    }
    std::vector<std::filesystem::path> inputs;
    long limit = 0;
    std::string jsonOut;
    bool verbose = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--limit" && i + 1 < argc)
            limit = std::atol(argv[++i]);
        else if (a == "--json" && i + 1 < argc)
            jsonOut = argv[++i];
        else if (a == "--verbose")
            verbose = true;
        else if (a == "--no-hazards")
            g_use[static_cast<int>(battle::BeliefSource::Hazards)] = false;
        else if (a == "--no-clicks")
            g_use[static_cast<int>(battle::BeliefSource::Clicks)] = false;
        else if (a == "--no-damage")
            g_use[static_cast<int>(battle::BeliefSource::Damage)] = false;
        else if (a == "--no-turnorder") {
            g_use[static_cast<int>(battle::BeliefSource::TurnOrder)] = false;
        } else
            inputs.emplace_back(a);
    }
    data::Dex dex = data::Dex::load(argv[1]);
    std::vector<std::filesystem::path> files = replay::collectFiles(inputs);
    if (limit > 0 && static_cast<long>(files.size()) > limit) files.resize(limit);
    Tally tally;
    Walker walker(dex, tally, verbose);
    long done = 0;
    for (const auto& f : files) {
        try {
            const json replay = replay::load(f);
            // Half by the replay id's hash: stable across runs and machines.
            const std::string id = replay.contains("id") && replay["id"].is_string()
                                       ? replay["id"].get<std::string>()
                                       : f.filename().string();
            unsigned long hsh = 5381;
            for (unsigned char c : id) hsh = hsh * 33 + c;
            walker.run(replay, static_cast<int>(hsh % 2));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "%s\n", e.what());
            ++tally.skipped;
        }
        if (++done % 500 == 0) std::fprintf(stderr, "  %ld / %zu replays\n", done, files.size());
    }
    std::printf(
        "replays %ld (skipped %ld), mon-turns scored %ld, damage events %ld, "
        "turn-order events %ld\n",
        tally.replays, tally.skipped, tally.monsScored, tally.damageEvents, tally.turnOrderEvents);
    std::printf("mon-turns scored with the source having changed that mon's belief:");
    for (int s = 0; s < static_cast<int>(battle::BeliefSource::Count); ++s) {
        std::printf(" %s=%ld", battle::toString(static_cast<battle::BeliefSource>(s)),
                    tally.factsTouched[s]);
    }
    std::printf("\n");
    printTable(tally);
    {
        std::vector<std::pair<long, std::string>> top;
        for (const auto& [k, v] : g_zeroSpecies) top.emplace_back(v, k);
        std::sort(top.rbegin(), top.rend());
        std::printf("truth at P~0 under the belief (mon-turns), top 12:\n");
        for (size_t i = 0; i < top.size() && i < 12; ++i) {
            std::printf("  %6ld  %s\n", top[i].first, top[i].second.c_str());
        }
    }
    if (!jsonOut.empty()) {
        json out;
        out["replays"] = tally.replays;
        out["monTurnsScored"] = tally.monsScored;
        out["damageEvents"] = tally.damageEvents;
        out["turnOrderEvents"] = tally.turnOrderEvents;
        for (int s = 0; s < static_cast<int>(battle::BeliefSource::Count); ++s) {
            out["touched"][battle::toString(static_cast<battle::BeliefSource>(s))] =
                tally.factsTouched[s];
        }
        for (int h = 0; h < 2; ++h) {
            for (int m = 0; m < kModels; ++m) {
                for (int f = 0; f < kFacts; ++f) {
                    for (int b = 0; b < kBuckets; ++b) {
                        out["cells"][h == 0 ? "A" : "B"][kModelNames[m]][kFactNames[f]]
                           [kBucketNames[b]] = tally.cell[h][m][f][b].toJson();
                    }
                }
            }
        }
        std::ofstream(jsonOut) << out.dump(1) << "\n";
    }
    return 0;
}
