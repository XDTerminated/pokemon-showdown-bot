#include "bot/agent/smart_agent.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "battle/belief_tracker.h"
#include "bot/agent/smart_agent_internal.h"
#include "bot/eval/policy_prior.h"
#include "bot/eval/win_prob.h"
#include "bot/search/endgame.h"
#include "bot/search/mcts.h"
#include "bot/search/search.h"
#include "util/ids.h"
#include "util/parallel.h"

// Heuristic thresholds and weights come from the strategy research (see
// docs/internal/archive/strategy.md): poke-env SimpleHeuristicsPlayer, poke-engine's
// evaluator, foul-play, and the Smogon randbats guides.

namespace bot {

SmartAgent::SmartAgent(const data::Dex& dex, const SmartAgentOptions& opts)
    : dex_(dex),
      rng_(opts.seed != 0 ? opts.seed : std::random_device{}()),
      searchDepth_(opts.searchDepth),
      useMcts_(opts.useMcts),
      searchTimeMs_(opts.searchTimeMs),
      sampleWorlds_(std::max(1, opts.sampleWorlds)),
      searchIterations_(std::max(0, opts.searchIterations)),
      searchThreads_(std::max(0, opts.searchThreads)),
      gates_(opts.gates) {
    if (gates_.trustSearch) {
        gates_.priorityFinisher = gates_.rootSwitchVeto = gates_.scoredSack = false;
        gates_.antiChurn = gates_.teraRewrite = gates_.withdrawBlock = false;
    }
}

SmartAgent::SmartAgent(const data::Dex& dex, int searchDepth, bool useMcts, int searchTimeMs,
                       int sampleWorlds)
    : SmartAgent(dex, [&] {
          SmartAgentOptions o;
          o.searchDepth = searchDepth;
          o.useMcts = useMcts;
          o.searchTimeMs = searchTimeMs;
          o.sampleWorlds = sampleWorlds;
          return o;
      }()) {}

namespace {
// The reveals predictSet reads: a cache hit must match on all of them, so a
// stale pointer (a temporary reused for a different mon, a test's fresh
// state at a recycled address) can never return the wrong set.
bool sameReveals(const battle::ObservedPokemon& a, const battle::ObservedPokemon& b) {
    return a.species == b.species && a.moves == b.moves && a.moveUses == b.moveUses &&
           a.moveUsesPressured == b.moveUsesPressured && a.ability == b.ability &&
           a.item == b.item && a.originalItem == b.originalItem && a.itemSwapped == b.itemSwapped &&
           a.lastItem == b.lastItem && a.teraType == b.teraType &&
           a.transformedInto == b.transformedInto && a.active == b.active && a.fainted == b.fainted;
}
}  // namespace

const battle::PredictedSet& SmartAgent::predictFor(const battle::ObservedPokemon& mon) const {
    for (const auto& e : predictCache_) {
        if (e.key == &mon && sameReveals(e.reveals, mon)) return e.set;
    }
    if (predictCache_.size() >= 32) predictCache_.clear();  // helper-only callers (tests)
    predictCache_.push_back({&mon, mon, battle::predictSet(mon, dex_)});
    return predictCache_.back().set;
}

namespace {

// The stay's volatiles the damage calc prices, and the live battle forme.
void importCalcVolatiles(Combatant& c, const battle::MonTimers& t, const data::Dex& dex) {
    c.flashFire = t.flashFire;
    c.charged = t.charged;
    c.paradoxStat = t.paradoxStat;
    c.glaiveRush = t.glaiveRush;
    c.magnetRise = t.magnetRiseTurns > 0;
    if (t.forme == "Morpeko-Hangry" || t.forme == "Morpeko") c.species = t.forme;
    if (t.forme == "Meloetta-Pirouette" && c.species == "Meloetta") {
        search::changeForme(c, "Meloetta-Pirouette", dex);
    }
}

}  // namespace

Combatant SmartAgent::ourCombatant(const battle::TeamSlot& slot, const battle::BattleState& state,
                                   bool active) const {
    Combatant c;
    c.level = slot.level();
    c.species = slot.speciesName();
    c.stats = {slot.maxHp(),   slot.stats.atk, slot.stats.def,
               slot.stats.spa, slot.stats.spd, slot.stats.spe};
    if (const data::Species* s = dex_.species(slot.speciesName())) {
        c.types = s->types;
        c.nfe = s->nfe;
        c.weightKg = s->weightkg;
    }
    if (slot.terastallized) c.teraType = data::typeFromName(slot.teraType);
    if (active) c.boosts = state.ourBoosts();
    if (active && state.ourBoosterPopped()) c.boosterActivated = true;
    c.status = data::statusFromName(slot.statusToken());
    // Ceil with a floor of 1 while alive: integer truncation turned 2/262 HP
    // into hpPercent 0, which read as "fainted" downstream — the recoil veto
    // then dropped EVERY move and the bot played blind server-picked turns.
    c.hpPercent =
        slot.fainted() ? 0 : std::max(1, static_cast<int>(std::ceil(slotHpPercent(slot))));
    c.ability = slot.ability;
    c.item = slot.item;
    // Our own side is exact: the request lists the item, so empty really is
    // "holding nothing" rather than "not yet known".
    c.itemGone = slot.item.empty();
    c.disguiseBusted = battle::calc::shieldBroken(c);
    // Our transformed Ditto (S7): the request keeps reporting Ditto's own
    // baseStoredStats, but Transform copied the TARGET's stats (at the
    // target's level), types and weight — HP stays Ditto's. The moves,
    // ability and boosts already arrive copied (request / |-transform|).
    if (active && !state.ourTransformedInto().empty()) {
        if (const data::Species* ts = dex_.species(state.ourTransformedInto())) {
            const int hpStat = c.stats.hp;
            const int level =
                state.ourTransformedLevel() > 0 ? state.ourTransformedLevel() : c.level;
            c.stats = battle::calc::estimateRandbatsStats(ts->baseStats, level);
            c.stats.hp = hpStat;
            c.types = ts->types;
            c.weightKg = ts->weightkg;
            c.nfe = ts->nfe;
        }
    }
    if (active) importCalcVolatiles(c, state.ourTimers(), dex_);
    // Our active's live typechange (Protean / Libero, Soak): the request
    // never states types, so battle_state tracks the server's |-start|
    // typechange line for our side too. A standing change means the
    // once-per-stay Protean fire is burned — the calc must not STAB the next
    // move as if it were fresh.
    if (active && !state.ourTypesOverride().empty()) {
        c.types = data::TypeList(state.ourTypesOverride());
        c.proteanUsed = true;
    }
    return c;
}

const battle::OpponentBelief* SmartAgent::beliefOf(const battle::ObservedPokemon& mon,
                                                   const battle::BattleState& state) const {
    if (!gates_.belief) return nullptr;
    const auto& team = state.opponentTeam();
    if (&mon < team.data() || &mon >= team.data() + team.size()) return nullptr;
    return state.beliefs().beliefAt(static_cast<size_t>(&mon - team.data()));
}

namespace {

// What the belief still allows: the items / abilities with non-zero mass and
// P(Choice Scarf). The gate_belief replacement for predictSet's possibleItems
// / possibleAbilities in the root pins.
struct BeliefSupport {
    std::vector<std::string> items;  // "" = the known-itemless hypothesis
    std::vector<std::string> abilities;
    double pScarf = 0;
};
BeliefSupport beliefSupportOf(const battle::OpponentBelief& belief) {
    BeliefSupport s;
    const auto m = belief.marginals();
    for (const auto& [k, v] : m.item) {
        if (v > 1e-9) s.items.push_back(k);
    }
    for (const auto& [k, v] : m.ability) {
        if (v > 1e-9) s.abilities.push_back(k);
    }
    const auto it = m.item.find("choicescarf");
    if (it != m.item.end()) s.pScarf = it->second;
    return s;
}

}  // namespace

Combatant SmartAgent::opponentCombatant(const battle::ObservedPokemon& mon,
                                        const battle::BattleState& state,
                                        const battle::PredictedSet& predicted) const {
    Combatant c;
    c.level = mon.level();
    c.species = mon.species;
    if (const data::Species* s = dex_.species(mon.species)) {
        c.types = s->types;
        // The role is not known here; a 0-Atk / 0-Spe spread every role of
        // the species shares (Blissey) still applies (the set overload).
        const data::RandbatsSet* set = dex_.randbats(mon.species);
        c.stats = set ? battle::calc::estimateRandbatsStats(s->baseStats, c.level, *set)
                      : battle::calc::estimateRandbatsStats(s->baseStats, c.level);
        for (const auto& id : mon.moves) {
            if (id == "trickroom" || id == "gyroball") {  // no Speed investment
                c.stats.spe =
                    battle::generatedStats(mon.species, c.level, mon.moves, "", "", dex_).spe;
            }
        }
        c.nfe = s->nfe;
        c.weightKg = s->weightkg;
    }
    c.teraType = data::typeFromName(mon.teraType);
    if (mon.active) c.boosts = state.opponentBoosts();
    c.status = data::statusFromName(mon.status);
    c.hpPercent = mon.hpPercent();
    // Known for sure, or pinned down to a single possibility.
    c.ability =
        !mon.ability.empty()
            ? mon.liveAbility()
            : (predicted.possibleAbilities.size() == 1 ? predicted.possibleAbilities[0] : "");
    // Only a CONSUMED or knocked-off item proves they are holding nothing; an
    // unknown item is still an item (every randbats set carries one), so an
    // unpinned c.item must not read as "no item" to Knock Off.
    c.itemGone = mon.item.empty() && !mon.lastItem.empty();
    // ...except the sets the generator gives NO item (Jumpluff: an EMPTY
    // role item list is "known itemless", not "unknown item"): Acrobatics
    // reads 110 and Knock Off gains nothing.
    if (mon.item.empty() && mon.lastItem.empty() && predicted.knownItemless) c.itemGone = true;
    // The single-candidate pin only while the item is UNKNOWN: a knocked-off
    // Scarf re-pinned as held gave an itemless mon 1.5x Speed and a Choice
    // lock in every world (S6). itemGone and a non-empty item never coexist.
    c.item = !mon.item.empty()                                      ? mon.item
             : (!c.itemGone && predicted.possibleItems.size() == 1) ? predicted.possibleItems[0]
                                                                    : "";
    // gate_belief: the same two pins read the belief's support instead of
    // predictSet's lists (a revealed item / ability, the Boots read and a
    // known-itemless set all collapse it to one entry), plus the Scarf read
    // the manager used to write as a hard reveal: a soft pin once the
    // turn-order channel puts P(Scarf) at 0.5 or above (the root prices the
    // speed; the worlds re-draw it, buildRootSim flags it pessimistic).
    if (const battle::OpponentBelief* belief = beliefOf(mon, state)) {
        const BeliefSupport s = beliefSupportOf(*belief);
        if (mon.ability.empty()) c.ability = s.abilities.size() == 1 ? s.abilities[0] : "";
        if (mon.item.empty() && !c.itemGone) {
            c.item = s.items.size() == 1 ? s.items[0] : s.pScarf >= 0.5 ? "choicescarf" : "";
        }
    }
    // Terastallizing replaced these two's ability for good.
    if (c.teraType != data::Type::None) {
        if (data::startsWith(mon.species, "Ogerpon")) c.ability = "embodyaspectteal";
        if (mon.species == "Terapagos-Stellar") c.ability = "teraformzero";
    }
    // A Booster Energy popped THIS stay keeps its Protosynthesis / Quark
    // Drive boost until the mon leaves the field; a re-entry has no booster
    // to pop (S6 — lastItem alone re-armed it on every stay).
    if (mon.active && mon.boosterPoppedThisStay) c.boosterActivated = true;
    if (mon.active) importCalcVolatiles(c, mon.timers, dex_);
    // Seen in its first form and gone back: it returns as the Hero.
    if (!mon.active && c.species == "Palafin") search::changeForme(c, "Palafin-Hero", dex_);
    c.disguiseBusted = battle::calc::shieldBroken(c);
    // Transformed Ditto IS our mon: stats (not HP), types, weight copied at
    // our mon's level; its item stays its own (Scarf) and its boosts are
    // already mirrored by battle_state on |-transform|. Audit: the unmodeled
    // copy cost 2 of 8 worst losses in one session — search read 0.77 into a
    // scarf Ditto wielding our own boosted attacker and fed it 4 mons.
    if (!mon.transformedInto.empty()) {
        if (const data::Species* ts = dex_.species(mon.transformedInto)) {
            const int hpStat = c.stats.hp;  // Transform keeps the user's HP
            c.stats = battle::calc::estimateRandbatsStats(
                ts->baseStats, mon.transformedLevel > 0 ? mon.transformedLevel : c.level);
            c.stats.hp = hpStat;
            c.types = ts->types;
            c.weightKg = ts->weightkg;
            c.ability = "";  // copied ability unknown-safe (it is NOT Imposter)
        }
    }
    // Live typechange (Protean/Libero burn, Soak, ...) overrides everything
    // above — including a Transform copy, since the typechange message
    // arrived after the copy took its types.
    if (!mon.typesOverride.empty()) c.types = data::TypeList(mon.typesOverride);
    // A live typechange means the once-per-stay Protean / Libero change is
    // already burned: the calc STABs only the typing it sees.
    c.proteanUsed = !mon.typesOverride.empty();
    return c;
}

// The logistic calibration (win_prob.h) is the one live P(win) model. It is
// used both for absolute reads and for counterfactual deltas
// (P(win|v) - P(win|v - penalty)), which need a curve that responds smoothly
// and monotonically to v alone.
double SmartAgent::contextPWin(const battle::Request& req, const battle::BattleState& state,
                               double v) const {
    int ourAlive = 0;
    double ourHp = 0;
    for (const auto& slot : req.team) {
        if (!slot.fainted()) ++ourAlive;
        if (slot.active && !slot.fainted()) ourHp = slotHpPercent(slot);
    }
    // A forced switch has no living active: read the healthiest bench mon
    // (the likely arrival) instead of a 0% context the calibration never saw.
    if (ourHp <= 0) {
        for (const auto& slot : req.team) {
            if (!slot.fainted()) ourHp = std::max(ourHp, slotHpPercent(slot));
        }
    }
    const int hidden = std::max(0, 6 - static_cast<int>(state.opponentTeam().size()));
    int oppAlive = hidden;
    for (const auto& mon : state.opponentTeam()) {
        if (!mon.fainted) ++oppAlive;
    }
    const battle::ObservedPokemon* opp = state.opponentActive();
    const double oppHp = opp ? opp->hpPercent() : 100.0;
    return winProbability(v, ourAlive, oppAlive, ourHp, oppHp, state.turn(), hidden,
                          hazardScore(state.ourConditions()),
                          hazardScore(state.opponentConditions()));
}

int SmartAgent::pickEndgameRow(const std::vector<std::pair<search::Action, double>>& rows,
                               const search::SimState& sim, const data::Dex& dex, bool onlyMoves,
                               const search::RootContext& ctx) {
    // The opponent's reply is not what separates tied rows — what OUR action
    // leaves behind is — so the tie eval runs our row against their no-action
    // filler (the same one the maximin uses for a side with no usable action).
    const search::Action noop = search::Action::noop();
    int best = -1;
    double bestTie = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (onlyMoves && rows[i].first.kind == search::Action::Switch) continue;
        if (best >= 0 && rows[i].second < rows[best].second) continue;
        const double tie =
            search::evaluate(search::simulateTurn(sim, rows[i].first, noop, dex), dex, ctx);
        if (best < 0 || rows[i].second > rows[best].second || tie > bestTie) {
            best = static_cast<int>(i);
            bestTie = tie;
        }
    }
    return best;
}

search::SimState SmartAgent::buildRootSim(const battle::Request& req,
                                          const battle::BattleState& state,
                                          search::RootContext* ctx) const {
    std::vector<std::string> ids;
    for (const auto& option : req.moves) {
        if (!option.disabled && option.pp > 0) ids.push_back(option.id);
    }
    return buildRootSim(req, state, ids, ctx);
}

namespace {

// The server's sleep counter as far as the log exposes it (SimMon::
// sleepTurns): Rest starts at 3, an inflicted sleep at 2-4 (3 stands for it
// until sampleWorld draws one), and each served |cant|X|slp takes one off
// (two with Early Bird). 1 = wakes and acts on its next click; the status
// stays until then, as on the server.
int sleepTurnsLeft(const battle::SleepTimer& s, bool earlyBird) {
    if (earlyBird) return std::max(1, 3 - 2 * s.failed);
    if (s.rest) return std::max(1, 3 - s.failed);
    return s.failed == 0 ? 3 : s.failed <= 2 ? 2 : 1;
}

// Confused attempts left (plus the snap-out attempt) for the sim's
// per-click countdown: the server rolls 1-4 confused attempts, so given
// `attempts` already served the expected remainder is 2.5, 1.5, 1, 0.5, 0.
int confusedTurnsLeft(int attempts) {
    static constexpr int kLeft[5] = {3, 3, 2, 2, 1};
    return kLeft[std::clamp(attempts, 0, 4)];
}

// The stay's counted volatiles onto a root SimMon.
void importTimers(search::SimMon& m, const battle::MonTimers& t) {
    m.tauntTurns = t.tauntTurns;
    m.encoreTurns = t.encoreTurns;
    m.yawnTurns = t.yawnTurns;
    m.healBlockTurns = t.healBlockTurns;
    m.throatChopTurns = t.throatChopTurns;
    m.protectCount = t.protectCount;
    m.saltCure = t.saltCure;
    m.mustRecharge = t.mustRecharge;
    m.destinyBond = t.destinyBond;
    m.disabledMove = t.disabledMove;
    m.disabledTurns = t.disabledTurns;
    m.magnetRiseTurns = t.magnetRiseTurns;
    m.gulp = t.forme == "Cramorant-Gulping" ? 1 : t.forme == "Cramorant-Gorging" ? 2 : 0;
    if (m.c.status == data::Status::Tox) m.toxCounter = t.toxTicks;
    if (m.confused) m.confusedTurns = confusedTurnsLeft(t.confusionAttempts);
    // No move executed last turn: the Protect chain is broken, so lastMove is
    // stale for the sim (an Encore still targets it; a Choice lock is set
    // from the observed lastMove separately and survives a |cant|).
    if (t.cantLastTurn && !m.encored) m.lastMove.clear();
}

void importSleep(search::SimMon& m, const battle::SleepTimer& s, bool rollWake) {
    if (m.c.status != data::Status::Slp) return;
    // The server's 1-3 lost turns leave a 1/3 then 1/2 chance to wake after
    // the first and second: 0 with the status kept is the sim's per-click roll.
    if (rollWake && !s.rest && (s.failed == 1 || s.failed == 2) && m.c.ability != "earlybird") {
        m.sleepTurns = 0;
        return;
    }
    m.sleepTurns = sleepTurnsLeft(s, m.c.ability == "earlybird");
    if (!s.rest && m.c.ability != "earlybird") m.sleepServed = s.failed;
}

}  // namespace

search::SimState SmartAgent::buildRootSim(const battle::Request& req,
                                          const battle::BattleState& state,
                                          const std::vector<std::string>& activeMoves,
                                          search::RootContext* ctx) const {
    const battle::ObservedPokemon* opp = state.opponentActive();
    std::vector<search::ThreatFlags> themFlags;
    search::SimState sim;
    sim.turn = state.turn();
    sim.weather = data::weatherFromName(state.weather());
    sim.terrain = data::terrainFromName(state.terrain());
    // Counted field / side durations (S18): remaining turns as the log
    // exposes them; 0 keeps the sim's "unknown, never expires".
    sim.weatherTurns = state.weatherTurns();
    sim.terrainTurns = state.terrainTurns();
    sim.trickRoomTurns = state.trickRoomTurns();
    sim.us.cond = state.ourConditions();
    sim.them.cond = state.opponentConditions();
    for (search::SimSide* side : {&sim.us, &sim.them}) {
        side->reflectTurns = side->cond.reflectTurns;
        side->lightScreenTurns = side->cond.lightScreenTurns;
        side->auroraVeilTurns = side->cond.auroraVeilTurns;
        side->tailwindTurns = side->cond.tailwindTurns;
    }

    // Our side: the full team; the active mon only gets its currently-usable moves.
    size_t activeIdx = 0;
    for (size_t i = 0; i < req.team.size(); ++i) {
        const auto& slot = req.team[i];
        search::SimMon m;
        m.c = ourCombatant(slot, state, slot.active);
        m.pendingTeraType = data::typeFromName(slot.teraType);
        m.swordShieldFired = state.ourSwordShieldFired(slot.ident);
        if (slot.baseAbility == "trace" && slot.ability != "trace") m.baseAbility = "trace";
        m.c.timesAttacked = state.ourTimesAttacked(slot.ident);  // Rage Fist
        if (slot.active) {
            activeIdx = i;
            // A standing typechange on our active (Protean burned this stay)
            // ends when it leaves: give the sim the base typing to restore.
            if (!state.ourTypesOverride().empty()) {
                if (const data::Species* base = dex_.species(slot.speciesName());
                    base && !base->types.empty()) {
                    m.baseTypes = base->types;
                }
            }
            m.moves = activeMoves;
            // What it can still click after a switch-out-and-back-in (S17):
            // the full moveset minus whatever the request says is out of PP
            // (Encore / Taunt / lock disables end with the stay).
            for (const auto& id : slot.moves) {
                bool out = false;
                for (const auto& option : req.moves) {
                    if (option.id == id) out = option.pp <= 0;
                }
                // A replay-reconstructed slot (tools) can list more than four
                // moves (Transform, Metronome callees); the sim's list is fixed
                // at four, and a live request never exceeds it.
                if (!out && m.fullMoves.size() < m.fullMoves.capacity()) m.fullMoves.push_back(id);
            }
            // Once-per-stay moves already spent this stay fail in the sim too.
            for (const auto& usedOnce : usedOnceThisStay_) {
                if (m.usedOnceMoves.size() < m.usedOnceMoves.capacity()) {
                    m.usedOnceMoves.push_back(usedOnce);
                }
            }
            m.substitute = state.ourSubstitute();
            m.leechSeed = state.ourLeechSeed();
            m.confused = state.ourConfused();
            m.encored = state.ourEncored();
            m.lastMove = state.ourLastMove();
            m.turnsOnField = std::max(1, state.ourActiveTurnsOnField());
            search::seedFieldCounters(m);
            if (search::isChoiceItem(m.c.item) && !state.ourLastMove().empty() &&
                !state.ourItemNewSinceMove()) {
                m.choiceLock = state.ourLastMove();
            }
            importTimers(m, state.ourTimers());
            if (!state.ourTransformedInto().empty()) {
                // The Ditto it turns back into when it leaves.
                m.transformed = true;
                m.preTransformStats = {slot.maxHp(),   slot.stats.atk, slot.stats.def,
                                       slot.stats.spa, slot.stats.spd, slot.stats.spe};
                if (const data::Species* own = dex_.species(slot.speciesName())) {
                    m.preTransformTypes = own->types;
                }
                m.preTransformMoves = {data::MoveId("transform")};
                m.preTransformAbility = "imposter";
                m.fullMoves = m.preTransformMoves;
            }
            // The request states a rampage lock itself: nothing else is enabled.
            if (const std::string& locked = state.ourTimers().lockedMove;
                !locked.empty() && activeMoves.size() == 1 && activeMoves[0] == locked) {
                m.lockedMove = locked;
                m.lockedMoveTurns = 1;
            }
        } else {
            // A benched mon's PP is what the last request that had it active
            // reported (the request carries PP for the active slot only).
            for (const auto& id : slot.moves) {
                if (state.ourKnownPp(slot.ident, id) != 0) m.moves.push_back(id);
            }
            if (m.moves.empty()) m.moves = slot.moves;
        }
        importSleep(m, state.ourSleep(slot.ident), gates_.sleepOdds);
        if (slot.terastallized) sim.us.teraUsed = true;
        sim.us.mons.push_back(std::move(m));
    }
    sim.us.active = activeIdx;
    // The request offers the tera only with a free move choice; after a faint
    // or mid-rampage it is still there for later.
    if (state.ourTeraUsed()) sim.us.teraUsed = true;
    const bool notAsked =
        req.forceSwitch || (activeIdx < sim.us.mons.size() &&
                            sim.us.mons[activeIdx].lockedMoveTurns > 0);
    sim.us.teraAvailable = (!req.teraType.empty() || notAsked) && !sim.us.teraUsed;
    sim.us.healingWishPending = state.ourHealingWish();
    sim.them.healingWishPending = state.theirHealingWish();
    // Delayed-move locks observed from the protocol: the sim's uselessMove
    // veto drops the illegal re-click at the root, not just in lookahead.
    sim.us.futureSightPending = state.ourFutureSightPending();
    if (sim.us.futureSightPending > 0) {
        sim.us.futureSightMove = state.ourFutureSightMove();
        for (size_t i = 0; i < req.team.size(); ++i) {
            const std::string& ident = req.team[i].ident;
            const size_t colon = ident.find(": ");
            if (colon != std::string::npos &&
                ident.substr(colon + 2) == state.ourFutureSightUser()) {
                sim.us.futureSightBy = static_cast<int>(i);
            }
        }
    }
    if (state.theirFutureSightPending() > 0) {
        sim.them.futureSightPending = state.theirFutureSightPending();
        sim.them.futureSightBy = state.theirFutureSightBy();
        sim.them.futureSightMove = state.theirFutureSightMove();
    }
    sim.us.wishPending = state.ourWishPending();
    if (sim.us.wishPending > 0) {
        for (const auto& slot : req.team) {
            const size_t colon = slot.ident.find(": ");
            if (colon != std::string::npos && slot.ident.substr(colon + 2) == state.ourWisher()) {
                sim.us.wishHeal = slot.maxHp() / 2;
            }
        }
    }

    // Their side: revealed mons with predicted movesets; hidden ones count in eval.
    size_t oppIdx = 0;
    for (size_t i = 0; i < state.opponentTeam().size() && sim.them.mons.size() < 6; ++i) {
        const auto& mon = state.opponentTeam()[i];
        const battle::PredictedSet p = predictFor(mon);
        search::SimMon m;
        m.c = opponentCombatant(mon, state, p);
        if (mon.fainted) m.c.hpPercent = 0;
        // A live typechange means the once-per-stay Protean/Libero change is
        // already burned this stay (opponentCombatant set c.proteanUsed) —
        // the sim must not fire it again...
        if (!mon.tracedAbility.empty()) m.baseAbility = "trace";
        m.bondTriggered = mon.ability == "battlebond";  // it is announced as it fires
        m.swordShieldFired = mon.swordShieldFired;  // the once-per-battle +1 is spent
        // ...and the retype ENDS when its user leaves the field, so the search
        // needs the pre-retype typing to put back. applyMove only fills
        // baseTypes for retypes it fires ITSELF; a mon that entered the search
        // already retyped has none, and without this the phantom single typing
        // followed it onto the bench for the rest of the search (Stealth Rock
        // multiplier, Spikes grounding, Toxic Spikes absorption all read it).
        if (!mon.typesOverride.empty() && !mon.species.empty()) {
            if (const data::Species* base = dex_.species(mon.species);
                base && !base->types.empty()) {
                m.baseTypes = base->types;
            }
        }
        // Pessimism: give an unknown-item attacker its scariest possible item.
        // Flagged as a GUESS: sampleWorld re-draws it per world, and the
        // Choice lock below never reads it (S1 — a guessed Band locked every
        // world into the first click, Setup roles included).
        const battle::OpponentBelief* belief = beliefOf(mon, state);
        std::vector<std::string> itemSupport = p.possibleItems;
        if (belief) itemSupport = beliefSupportOf(*belief).items;
        if (m.c.item.empty()) {
            for (const char* offensive : {"choiceband", "choicespecs", "lifeorb"}) {
                if (contains(itemSupport, offensive)) {
                    m.c.item = offensive;
                    m.itemPessimistic = true;
                    break;
                }
            }
        } else if (belief && mon.item.empty() && !m.c.itemGone && itemSupport.size() > 1) {
            m.itemPessimistic = true;  // the belief's soft Scarf pin: a guess, re-drawn per world
        }
        m.moves = p.possibleMoves;  // PP-filtered at the source (predictSet)
        // A transformed Ditto's real moves are OUR copied mon's moves, not
        // its predicted set ({transform}). Matched by species off our team.
        if (!mon.transformedInto.empty()) {
            for (const auto& slot : req.team) {
                const std::string slotSpecies = slot.details.substr(0, slot.details.find(','));
                if (slotSpecies == mon.transformedInto) {
                    m.moves = slot.moves;
                    // Transform copies the ability too (Volt Absorb, Levitate ...).
                    if (m.c.ability.empty()) m.c.ability = slot.ability;
                    break;
                }
            }
        }
        // From the possible-move UNION: survives world sampling replacing m.moves
        // with a concrete 4-move set (evaluate() fears Def stages either way).
        // Drain-as-recovery: their ACTIVE's live boosts make union drain
        // moves Roost-pace recovery (the evaluator re-checks concrete sets
        // per sim state; this flag covers worlds that sample the drain out).
        const battle::Boosts liveBoosts = mon.active ? state.opponentBoosts() : battle::Boosts{};
        const int liveOffStages = std::max(0, liveBoosts.atk) + std::max(0, liveBoosts.spa);
        const search::ThreatFlags tf = search::threatFlagsOf(p.possibleMoves, liveOffStages, dex_);
        m.substitute = mon.substitute;
        m.leechSeed = mon.leechSeed;
        m.confused = mon.confused;
        m.encored = mon.encored;
        m.lastMove = mon.lastMove;
        m.c.timesAttacked = mon.timesAttacked;  // Rage Fist
        // A REVEALED Choice item (mon.item, from the log) locks them into
        // their last move until they leave the field; legalActions honours
        // it in every world. A pinned or pessimistic c.item is not evidence
        // of a lock — worlds that draw a Choice item lock themselves (S1).
        if (mon.active && search::isChoiceItem(mon.item) && !mon.lastMove.empty() &&
            !mon.itemNewSinceMove) {
            m.choiceLock = mon.lastMove;
        }
        if (mon.active) {
            importTimers(m, mon.timers);
            if (!mon.timers.lockedMove.empty()) {
                m.lockedMove = mon.timers.lockedMove;
                m.lockedMoveTurns = 1;  // one or two clicks left: the sim's own EV pick
            }
        }
        if (!mon.transformedInto.empty()) {
            m.transformed = true;
            if (const data::Species* own = dex_.species(mon.species)) {
                m.preTransformStats =
                    battle::calc::estimateRandbatsStats(own->baseStats, mon.level());
                m.preTransformTypes = own->types;
            }
            m.preTransformMoves = {data::MoveId("transform")};
            m.preTransformAbility = "imposter";
        }
        importSleep(m, mon.sleep, gates_.sleepOdds);
        if (!mon.teraType.empty()) sim.them.teraUsed = true;
        if (&mon == opp) oppIdx = i;
        sim.them.mons.push_back(std::move(m));
        themFlags.push_back(tf);
    }
    sim.them.active = oppIdx;
    const auto importTrap = [](search::SimSide& held, const battle::MonTimers& t, size_t by) {
        if (t.trapTurns <= 0 || held.active >= held.mons.size()) return;
        search::SimMon& m = held.mons[held.active];
        m.partialTrapTurns = t.trapTurns;
        m.partialTrapDivisor = t.trapDivisor;
        m.partialTrapBy = t.trapSelf ? search::kTrappedSelf : static_cast<int>(by);
    };
    importTrap(sim.us, state.ourTimers(), oppIdx);
    if (opp) importTrap(sim.them, opp->timers, sim.us.active);
    // max(0, ...) like contextPWin: a 7th observed entry (forme/
    // Illusion bookkeeping) must not go negative and silently disable the
    // hiddenCount == 0 solver gates.
    sim.them.hiddenCount = std::max(0, static_cast<int>(6 - state.opponentTeam().size()));

    // Live opponent profile: their logged decisions -> tendency rates the
    // policy prior reweights toward (how THIS opponent actually plays, not
    // the population average). Post-faint switches are rule-forced, never a
    // read. Setup and status are exclusive classes (Swords Dance is setup,
    // not status — matching the prior's reweight classification). Under 5
    // decisions the profile stays at its -1 unknowns: too few observations.
    {
        const auto& log = state.oppActionLog();
        // Decisions = records where someone CHOSE something. A called record
        // (Sleep Talk callee, locked continuation, Struggle) is not one:
        // counting them doubled the denominator on Rest-Talk turns and
        // depressed pivotRate ~20% against such teams.
        int decisions = 0;
        for (const auto& rec : log) {
            if (!rec.called) ++decisions;
        }
        // Stay streak: trailing run of non-switch records, counted as DISTINCT
        // TURNS — a Rest-Talk turn emits two |move| lines but is one stay (the
        // double-count marched a resting mon to the 0.31 deep-commit
        // multiplier in half the real turns). Called records DO count here:
        // a locked Outrage continuation is still a turn they held the field.
        // A switch record (voluntary OR post-faint) restarts the run. Unlike
        // the rates below this is a POPULATION regularity, not an estimate of
        // this opponent — no minimum evidence needed.
        {
            int streak = 0;
            int prevTurn = -1;
            for (auto it = log.rbegin(); it != log.rend(); ++it) {
                if (it->isSwitch) break;
                if (it->turn != prevTurn) {
                    ++streak;
                    prevTurn = it->turn;
                }
            }
            sim.themStayStreak = streak;
            // The server's activeTurns: 1 on its first turn out.
            if (oppIdx < sim.them.mons.size()) {
                sim.them.mons[oppIdx].turnsOnField = streak + 1;
                search::seedFieldCounters(sim.them.mons[oppIdx]);
            }
        }
        if (decisions >= 5) {
            int voluntarySwitches = 0, moveCount = 0, setupMoves = 0, statusMoves = 0;
            int threatDecisions = 0, threatPivots = 0;
            for (const auto& rec : log) {
                if (rec.called) continue;  // stays, not decisions: rates skip them
                // Conditional context: was THEIR active type-threatened by
                // ours when they decided? Both species must have been known
                // (post-faint replacements log no outgoing active). Same
                // speciesThreatens definition the prior's threatened-context
                // check uses — type pressure only, HP was never logged.
                if (!rec.ourActiveSpecies.empty() && !rec.theirActiveSpecies.empty() &&
                    policy::speciesThreatens(rec.ourActiveSpecies, rec.theirActiveSpecies, dex_)) {
                    ++threatDecisions;
                    if (rec.isSwitch && !rec.afterOwnFaint) ++threatPivots;
                }
                if (rec.isSwitch) {
                    if (!rec.afterOwnFaint) ++voluntarySwitches;
                    continue;
                }
                ++moveCount;
                const data::MoveData* md = dex_.move(rec.moveId);
                if (!md) continue;
                if (search::isSetupMoveId(rec.moveId))
                    ++setupMoves;
                else if (md->category == data::MoveCategory::Status)
                    ++statusMoves;
            }
            sim.themProfile.decisions = decisions;
            sim.themProfile.moveDecisions = moveCount;
            sim.themProfile.pivotRate = voluntarySwitches / double(std::max(1, decisions));
            sim.themProfile.setupRate = setupMoves / double(std::max(1, moveCount));
            sim.themProfile.statusRate = statusMoves / double(std::max(1, moveCount));
            // The conditional rate needs its own evidence bar: 3 threatened
            // decisions before the prior may condition on it.
            if (threatDecisions >= 3) {
                sim.themProfile.threatDecisions = threatDecisions;
                sim.themProfile.threatPivotRate = threatPivots / double(threatDecisions);
            }
        }
    }

    if (ctx) {
        ctx->themFlags = std::move(themFlags);
        ctx->usSwitchVeto.assign(sim.us.mons.size(), false);
    }
    return sim;
}

namespace {

// The candidate-table key of a root action ("m<move>[T]" / "s<slot>"): the
// aggregation key across worlds and the decision log's row id.
std::string actionKey(const search::Action& a) {
    return a.kind == search::Action::Switch ? "s" + std::to_string(a.switchTo)
                                            : "m" + a.moveId.str() + (a.tera ? "T" : "");
}

CandidateRow& rowFor(std::vector<CandidateRow>& rows, const std::string& key, size_t worlds) {
    for (auto& r : rows) {
        if (r.key == key) return r;
    }
    rows.push_back(CandidateRow{});
    rows.back().key = key;
    rows.back().worlds.resize(worlds);
    return rows.back();
}

// Endgame sheet -> readout table: one column per world (visits 1 = solved,
// avgScore = the row's worst-case value there), the row's avgScore the mean
// over solved worlds — exactly the sheet choose() picks from.
void fillEndgameTable(DecisionReadout& out, const std::vector<search::EndgameResult>& results) {
    out.candidates.clear();
    for (size_t w = 0; w < results.size(); ++w) {
        if (!results[w].solved) continue;
        for (const auto& e : results[w].entries) {
            CandidateRow& r = rowFor(out.candidates, actionKey(e.action), results.size());
            r.worlds[w] = CandidateWorld{1.0, e.value, 0.0};
            r.visits += 1;
            r.avgScore += e.value;
        }
    }
    for (auto& r : out.candidates) {
        if (r.visits > 0) r.avgScore /= r.visits;
    }
}

}  // namespace

// MCTS policies -> readout table: per-world visits / mean value / mix, the
// row's visits and mix world-summed, avgScore visit-weighted — the same
// aggregation the pick below uses.
void fillMctsTable(DecisionReadout& out,
                   const std::vector<std::vector<mcts::PolicyEntry>>& policies,
                   const std::vector<unsigned>& seeds, const std::vector<int>& iterations,
                   const std::vector<double>& weights) {
    out.candidates.clear();
    for (size_t w = 0; w < policies.size(); ++w) {
        for (const auto& e : policies[w]) {
            CandidateRow& r = rowFor(out.candidates, actionKey(e.action), policies.size());
            r.worlds[w] = CandidateWorld{e.weight, e.avgScore, e.mixProb, weights[w]};
            r.visits += e.weight;
            r.mixProb += e.mixProb * weights[w];
            r.avgScore += e.avgScore * e.weight;
        }
    }
    for (auto& r : out.candidates) {
        if (r.visits > 0) r.avgScore /= r.visits;
    }
    out.worldSeeds = seeds;
    out.worldWeights = weights;
    out.worldIterations = iterations;
}

std::string SmartAgent::choose(const battle::Request& req, const battle::BattleState& state) {
    predictCache_.clear();
    worldSets_.clear();
    readout_ = DecisionReadout{};
    if (req.wait) {
        readout_.decide(Stage::Wait);
        return "";
    }
    if (req.teamPreview) {
        readout_.decide(Stage::TeamPreview);
        return "default";
    }
    if (req.forceSwitch) {
        if (req.reviving) return pickRevive(req, state);
        if (gates_.searchReplacement && useMcts_) {
            if (std::string pick = searchSwitch(req, state); !pick.empty()) return pick;
        }
        return pickSwitch(req, state);
    }
    if (req.moves.empty()) {
        readout_.stage = Stage::Bailout;
        readout_.reason = "bailout: no moves in request";
        return "default";
    }

    // Hyper Beam-class recharge turns offer a single pseudo-move "recharge"
    // with no dex entry: it is a known no-op — pick it directly instead of
    // dropping through every filter to a blind "default".
    for (size_t i = 0; i < req.moves.size(); ++i) {
        if (req.moves[i].id == "recharge" && !req.moves[i].disabled) {
            readout_.decide(Stage::Recharge);
            // Forced turn, but log a real pwin instead of the -1 sentinel
            // (it polluted the training rows and every pwin-trace audit).
            readout_.pwin = contextPWin(req, state, 0.0);
            return "move " + std::to_string(i + 1);
        }
    }

    ++turnsSinceSwitch_;

    const battle::TeamSlot* activeSlot = nullptr;
    for (const auto& slot : req.team) {
        if (slot.active) activeSlot = &slot;
    }
    const battle::ObservedPokemon* opp = state.opponentActive();
    // Provisional P(win) at v=0 so shortcut decisions (guaranteed KO, priority
    // finisher, opening) log a calibrated pwin too; the search path overwrites
    // it with P at the chosen action's value.
    readout_.pwin = contextPWin(req, state, 0.0);

    // Opponent unknown (first request of the game): strongest STAB by power.
    if (!activeSlot || !opp) {
        double bestScore = -1;
        size_t bestIdx = 0;
        for (size_t i = 0; i < req.moves.size(); ++i) {
            const auto& option = req.moves[i];
            if (option.disabled || option.pp <= 0) continue;
            const data::MoveData* m = dex_.move(option.id);
            if (!m || m->category == data::MoveCategory::Status) continue;
            double score = m->basePower * m->accuracyFraction();
            if (activeSlot) {
                if (const data::Species* s = dex_.species(activeSlot->speciesName())) {
                    if (hasType(s->types, m->type)) score *= 1.5;
                }
            }
            if (score > bestScore) {
                bestScore = score;
                bestIdx = i;
            }
        }
        if (bestScore >= 0) {
            readout_.stage = Stage::Opening;
            readout_.reason = "opening: strongest STAB";
            return "move " + std::to_string(bestIdx + 1);
        }
        readout_.stage = Stage::Bailout;
        readout_.reason = "bailout: opening with no damaging move";
        return "default";
    }

    const battle::PredictedSet predicted = predictFor(*opp);
    const Combatant us = ourCombatant(*activeSlot, state, true);
    const Combatant them = opponentCombatant(*opp, state, predicted);
    const int oppHp = opp->hpPercent();
    const double ourHp = us.hpPercent;

    // Once-per-stay bookkeeping (No Retreat class): a fresh switch-in clears
    // the set; otherwise the last move joins it (the bot clicked No Retreat
    // 4x — 3 -fails — in one audited game).
    if (state.ourActiveTurnsOnField() <= 1) {
        usedOnceThisStay_.clear();
    } else if (search::isOncePerStayMove(state.ourLastMove())) {
        usedOnceThisStay_.insert(state.ourLastMove());
    }

    // No-progress detector: record {our last move, opp HP, our HP, opp
    // positive boost stages, opp species} each decision. Three-plus turns of
    // the same move while opp HP didn't fall = churning in place when EITHER
    // our HP fell (the original bleed loop) OR — same opp mon on the field —
    // their boosts rose or their HP rose: a "we chip, they Roost it all back,
    // we take zero damage" loop is invisible to the ourHp-only test (a
    // Magnezone clicked the same move 13 flat-HP turns while a Dunsparce
    // Coiled to +6). Drop that row and re-open the switch rows this turn.
    // Also note when their active out-healed our damage last turn (a 9-HP
    // Moltres Roosted to 236 while switches stayed vetoed). Same-mon only:
    // comparing HP across their switch would read a fresh switch-in as an
    // out-heal and suppress finish discipline on a nearly-dead target.
    const bool oppOutHealedUs = !recentTurns_.empty() && oppHp > recentTurns_.back().oppHp &&
                                recentTurns_.back().oppSpecies == util::toId(opp->species);
    const battle::Boosts& oppBoostsNow = state.opponentBoosts();
    const int oppBoostSum = std::max(0, oppBoostsNow.atk) + std::max(0, oppBoostsNow.def) +
                            std::max(0, oppBoostsNow.spa) + std::max(0, oppBoostsNow.spd) +
                            std::max(0, oppBoostsNow.spe);
    recentTurns_.push_back({state.ourLastMove(), oppHp, static_cast<int>(ourHp), oppBoostSum,
                            util::toId(opp->species)});
    while (recentTurns_.size() > 4) recentTurns_.pop_front();
    bool noProgress = false;
    std::string stuckMove;
    if (recentTurns_.size() >= 3) {
        const TurnRecord& oldest = recentTurns_[recentTurns_.size() - 3];
        const TurnRecord& middle = recentTurns_[recentTurns_.size() - 2];
        const TurnRecord& newest = recentTurns_.back();
        if (!newest.move.empty() && newest.move == middle.move && middle.move == oldest.move &&
            newest.oppHp >= oldest.oppHp) {
            const bool weBleed = newest.ourHp < oldest.ourHp;
            const bool sameOppMon =
                newest.oppSpecies == oldest.oppSpecies && newest.oppSpecies == middle.oppSpecies;
            const bool theyGain =
                sameOppMon && (newest.oppBoosts > oldest.oppBoosts || newest.oppHp > oldest.oppHp);
            // Net-zero stalemate: the same DAMAGING move three times into the
            // same mon whose HP never net-dropped is no progress even when
            // nobody is bleeding — the out-heal loop the gain/bleed tests
            // can't see (audit: 8 turns of EQ into Morning Sun, pwin bled
            // 0.53->0.05 with no single-turn alarm while our HP stayed full).
            // Status clicks are excluded: repeating setup is not a stall.
            const data::MoveData* clickMd = dex_.move(newest.move);
            const bool stalemate =
                sameOppMon && clickMd && clickMd->category != data::MoveCategory::Status;
            if (weBleed || theyGain || stalemate) {
                noProgress = true;
                stuckMove = newest.move;
            }
        }
    }

    // Failed-move evidence: our last click produced |-fail| or |-immune| —
    // instant no-progress evidence (no 3-turn wait), and the SECOND fail of
    // the same row drops it for the rest of the battle. Rows whose failure is
    // CONDITIONAL on the target are tracked per target species ("id|species"),
    // so a new target starts clean while two fails vs the SAME one still veto
    // it there: Sucker Punch (status click, no attack queued) and every
    // |-immune| (a type/ability immunity belongs to the mon in front of us,
    // not to the move — two mispredicted Earthquakes into Flying switch-ins
    // used to kill Earthquake battle-wide, grounded targets included).
    // Protect-class moves, Rest and Substitute fail on our own state (a
    // chain, full HP), which the search prices itself: never counted.
    const std::string& failed = state.ourLastMove();
    if (state.ourLastMoveFailed() && !failed.empty() && failed != "rest" &&
        failed != "substitute" && !search::isProtectMove(data::MoveId(failed))) {
        // The target the verdict was recorded AGAINST, captured at |-fail| /
        // |-immune| time. Their active at THIS request is a different mon
        // whenever anything pivoted in between (U-turn, Eject Button,
        // post-faint replacement), and charging the immunity to the arrival —
        // typically the grounded mon our Earthquake OHKOs — is exactly the
        // misattribution the per-target key exists to prevent.
        const data::MoveData* failedMove = dex_.move(failed);
        const bool perTarget =
            state.ourLastMoveImmune() || (failedMove && failedMove->targetsFoe);
        const auto keyFor = [&](const std::string& species) {
            return perTarget ? state.ourLastMove() + "|" + util::toId(species)
                             : state.ourLastMove();
        };
        const std::string& failTarget = state.ourLastMoveFailTarget();
        // An EMPTY capture means nobody was standing there at |-fail| time —
        // their active fainted mid-turn before our slower Sucker Punch
        // resolved — so a target-conditional verdict has no target to name.
        // Falling back to their CURRENT active charged the failure to the
        // replacement, a mon that had nothing to do with it: exactly what the
        // per-target key exists to prevent. Count nothing instead. The bare
        // (unconditional) key is unaffected — it names only the move.
        const bool countable = !perTarget || !failTarget.empty();
        if (countable && state.turn() != lastFailCountedTurn_) {
            lastFailCountedTurn_ = state.turn();
            MoveFails& fails = moveFailCounts_[keyFor(failTarget)];
            if (!fails.immune && state.turn() - fails.lastTurn > kFailVetoTurns) fails.count = 0;
            ++fails.count;
            fails.lastTurn = state.turn();
            fails.immune = fails.immune || state.ourLastMoveImmune();
        }
        noProgress = true;  // the click provably did nothing
        // ...but the row counts as STUCK only where the veto actually applies:
        // a target-conditional verdict recorded against a mon that has since
        // pivoted out says nothing about the one in front of us now, and
        // stuckMove drops the row from the eval list outright.
        if (failVetoed(keyFor(opp->species), state.turn())) {
            stuckMove = state.ourLastMove();
        }
    }

    // Evaluate all usable moves (pessimistic over their hidden ability/item).
    const battle::SideConditions& oppCond = state.opponentConditions();
    std::vector<MoveEval> evals;
    for (size_t i = 0; i < req.moves.size(); ++i) {
        const auto& option = req.moves[i];
        if (option.disabled || option.pp <= 0) continue;
        // First-turn-only moves are wasted turns after that.
        if ((option.id == "fakeout" || option.id == "firstimpression") &&
            state.ourActiveTurnsOnField() > 1) {
            continue;
        }
        // Consecutive Protect very likely fails; a pending Wish makes a second
        // Wish fail outright (observed -fail losing a mon).
        if (((option.id == "protect" && !gates_.trustSearch) || option.id == "wish") &&
            state.ourLastMove() == option.id) {
            continue;
        }
        // Hard no-op filters: clicks that provably do nothing from this
        // position (the sim vetoes them too, but the agent's non-search paths
        // must never see them as options at all).
        if (option.id == "leechseed" && opp->leechSeed) continue;
        if (option.id == "stealthrock" && oppCond.stealthRock) continue;
        if (option.id == "spikes" && oppCond.spikes >= 3) continue;
        if (option.id == "toxicspikes" && oppCond.toxicSpikes >= 2) continue;
        if (option.id == "substitute" && state.ourSubstitute()) continue;
        // Once-per-stay moves fail on a repeat during the same stay (No
        // Retreat / Belly Drum / Fillet Away / Clangorous Soul).
        if (search::isOncePerStayMove(option.id) && usedOnceThisStay_.count(option.id)) {
            continue;
        }
        // Evidence-driven drop: this row -failed/-immuned twice. Both keys are
        // consulted — the bare id for unconditional fails and "id|species" for
        // the target-conditional ones (Sucker Punch, immunities), so an
        // immunity only vetoes the row against the mon that was immune. The
        // evals-empty fallback below re-admits everything if this vetoes the
        // whole set.
        {
            const auto vetoed = [&](const std::string& key) {
                return failVetoed(key, state.turn());
            };
            if (vetoed(option.id) || vetoed(option.id + "|" + util::toId(opp->species))) {
                continue;
            }
        }
        const data::MoveData* m = dex_.move(option.id);
        if (!m) continue;
        MoveEval e;
        e.index = i;
        e.option = &option;
        e.data = m;
        // Future Sight does nothing this turn: no KO to count on.
        if (!m->delayed) e.damage = ourDamage(us, *opp, state, *m);
        // Recoil/crash hard-veto: never pick a move whose expected self-damage
        // is lethal from our current HP — unless the move guarantees the KO
        // (trading the last sliver for a kill is fine; suiciding into a
        // survivor is not).
        if (!e.damage.guaranteedKO(oppHp)) {
            double selfPct = 0;
            if (m->recoilFraction > 0) {
                const double oppMaxHp = std::max(1, them.stats.hp);
                const double expectedRaw = std::min((e.damage.minDamage + e.damage.maxDamage) / 2.0,
                                                    oppMaxHp * oppHp / 100.0);
                selfPct = expectedRaw * m->recoilFraction * 100.0 / std::max(1, us.stats.hp);
            } else if (m->hasCrashDamage) {
                selfPct = (1.0 - m->accuracyFraction()) * 50.0;  // miss = half max HP
            }
            // selfPct > 0 guard: a zero-recoil estimate must never veto (the
            // old hpPercent-truncation bug made 0 >= 0 drop EVERY move).
            if (selfPct > 0 && selfPct >= ourHp && !gates_.trustSearch) continue;
        }
        evals.push_back(e);
    }
    if (evals.empty()) {
        // Every move was vetoed (lethal recoil from a sliver of HP, all clicks
        // no-ops...). A blind "default" hands the server the pick and logs
        // nothing — re-admit every usable move and decide among them instead.
        for (size_t i = 0; i < req.moves.size(); ++i) {
            const auto& option = req.moves[i];
            if (option.disabled || option.pp <= 0) continue;
            const data::MoveData* m = dex_.move(option.id);
            if (!m) continue;
            MoveEval e;
            e.index = i;
            e.option = &option;
            e.data = m;
            if (!m->delayed) e.damage = ourDamage(us, *opp, state, *m);
            evals.push_back(e);
        }
    }
    if (evals.empty()) {
        readout_.stage = Stage::Bailout;
        readout_.reason = "bailout: no usable moves";
        return "default";
    }

    // No-progress: drop the churned row — three turns of it moved nothing
    // while we bled (or they healed/boosted through it) — as long as any
    // other option remains.
    if (noProgress && evals.size() > 1 && !gates_.trustSearch) {
        std::vector<MoveEval> kept;
        for (const auto& e : evals) {
            if (e.option->id != stuckMove) kept.push_back(e);
        }
        if (!kept.empty()) evals = std::move(kept);
    }

    // Finish rule for MOVES (the switch veto below already covers switches):
    // their active is nearly dead and a damaging move's expected*accuracy
    // already covers its HP — veto every zero-damage click outright, even if
    // they threaten a KO back (audit: Toxic Spikes into a 12.9% Drifblim that
    // then swept 6-0; "opp <= 20% + zero-damage move" stuck at 16.9%).
    // Neither with a Destiny Bond up: the KO would cost us our own mon.
    const bool theirBond = opp->timers.destinyBond;
    if (gates_.finishRule && oppHp < 15 && !theirBond) {
        bool haveFinisher = false;
        for (const auto& e : evals) {
            if (e.damage.expected() * e.data->accuracyFraction() >= oppHp) {
                haveFinisher = true;
                break;
            }
        }
        if (haveFinisher) {
            std::vector<MoveEval> damaging;
            for (const auto& e : evals) {
                if (e.damage.expected() * e.data->accuracyFraction() > 0) {
                    damaging.push_back(e);
                }
            }
            if (!damaging.empty()) evals = std::move(damaging);
        }
    }

    const Threat threat = opponentThreat(*opp, *activeSlot, state);

    // Speed comparison. `them` carries their CURRENT boosts and any revealed
    // tera type, so a +1 Spe or tera'd attacker is priced as such.
    const double ourSpe = battle::calc::effectiveSpeed(us, state.ourConditions().tailwind,
                                                       data::weatherFromName(state.weather()),
                                                       data::terrainFromName(state.terrain()));
    const double oppSpe = battle::calc::effectiveSpeed(them, state.opponentConditions().tailwind,
                                                       data::weatherFromName(state.weather()),
                                                       data::terrainFromName(state.terrain()));
    // Trick Room inverts the race for both shortcut gates.
    const bool outspeedMaybe = state.trickRoom() ? ourSpe < oppSpe : ourSpe > oppSpe;
    const bool theyCanKOUs = threat.maxPercent >= ourHp;

    // Effective priority of a click: the data value plus Grassy Glide's +1 in
    // grassy terrain and Gale Wings' +1 on a full-HP Flying user (the same
    // rules the sim's movePriorityOf applies).
    const auto effectivePriority = [&](const data::MoveData& md, const std::string& id,
                                       const Combatant& user) {
        double p = md.priority;
        if (id == "grassyglide" && state.terrain() == "grassyterrain") p += 1;
        if (user.ability == "galewings" && md.type == data::Type::Flying && user.hpPercent >= 100)
            p += 1;
        return p;
    };
    // A possible priority move that KOs us moves first regardless of speed, so
    // it must void the "we outspeed" safety of the guaranteed-KO shortcut —
    // and the priority finisher must out-prioritize it (their +2 Extreme
    // Speed lands before our +1 Aqua Jet).
    bool theyCanPriorityKOUs = false;
    double theirLethalPriority = -100;
    {
        DamageContext prioCtx;
        prioCtx.weather = data::weatherFromName(state.weather());
        prioCtx.terrain = data::terrainFromName(state.terrain());
        const battle::SideConditions& ourSide = state.ourConditions();
        prioCtx.defenderSide = &ourSide;
        prioCtx.attackerFallen = fallenCount(state.opponentTeam());  // Supreme Overlord
        for (const auto& moveId : predicted.possibleMoves) {
            const data::MoveData* pm = dex_.move(moveId);
            if (!pm || pm->category == data::MoveCategory::Status) continue;
            Combatant prioAttacker = them;
            applyProteanType(prioAttacker, *opp, *pm);  // priority click STABs too
            const double prio = effectivePriority(*pm, moveId, prioAttacker);
            if (prio <= 0) continue;
            const DamageEstimate est =
                battle::calc::estimateDamage(prioAttacker, us, *pm, dex_, prioCtx);
            if (est.maxPercent * pm->accuracyFraction() >= ourHp) {
                theyCanPriorityKOUs = true;
                theirLethalPriority = std::max(theirLethalPriority, prio);
            }
        }
    }

    const bool teraAvailable = !req.teraType.empty();
    const bool lastMon = countRemaining(req.team) == 1;

    // Tera discipline: tera pays when it converts a non-KO into a KO or flips
    // a possible incoming super-effective hit to neutral-or-better. The flip
    // check runs over the possible-move UNION — the revealed-only version was
    // satisfiable on 9% of turns (vs 39%) — and the old "opens a worse
    // weakness" sub-clause is gone (measured blocking 0/105: pure dead code
    // that only cost cycles).
    const bool teraFlipsDefense =
        teraAvailable && teraFlipsDefenseFor(*opp, us.types, req.teraType);

    // Defensive tera spend: converting their best incoming 2HKO (over the
    // possible-move union) into a 3HKO-or-worse is worth the resource even
    // without a KO conversion — tera went unused in 72% of audited games.
    bool teraBreaks2HKO = false;
    if (teraAvailable) {
        DamageContext inCtx;
        inCtx.weather = data::weatherFromName(state.weather());
        inCtx.terrain = data::terrainFromName(state.terrain());
        const battle::SideConditions& ourSide = state.ourConditions();
        inCtx.defenderSide = &ourSide;
        inCtx.attackerFallen = fallenCount(state.opponentTeam());
        // Incoming worst case: unless we provably outspeed, their click lands
        // last (Analytic / Payback / Avalanche boosted).
        inCtx.movesLast = !outspeedMaybe;
        Combatant teraUs = us;
        teraUs.teraType = data::typeFromName(req.teraType);
        double incNow = 0, incTera = 0;
        for (const auto& mid : predicted.possibleMoves) {
            const data::MoveData* md = dex_.move(mid);
            if (!md || md->category == data::MoveCategory::Status) continue;
            Combatant inAttacker = them;
            applyProteanType(inAttacker, *opp, *md);  // incoming click STABs too
            incNow = std::max(
                incNow, battle::calc::estimateDamage(inAttacker, us, *md, dex_, inCtx).expected() *
                            md->accuracyFraction());
            incTera = std::max(
                incTera,
                battle::calc::estimateDamage(inAttacker, teraUs, *md, dex_, inCtx).expected() *
                    md->accuracyFraction());
        }
        teraBreaks2HKO = 2.0 * incNow >= ourHp && 3.0 * incTera < ourHp;
    }

    // Sweep denial (clause "sweepDenial"): their active is >=2 offensive
    // stages up AND the census says it beats >=2 of our remaining mons — a
    // defensive tera is allowed independent of every other threshold.
    const bool sweepDenial = teraAvailable && teraSweepDenial(*opp, req, state);

    auto withTera = [&](const MoveEval& e) {
        std::string choice = "move " + std::to_string(e.index + 1);
        if (!teraAvailable) return choice;
        // A move that already guarantees the KO never PROPOSES tera: the
        // shortcut paths reach here with exactly that, and flagging every one
        // of them "proposed" inflated the audit's tera-proposal rate.
        if (e.data->category != data::MoveCategory::Status && e.damage.guaranteedKO(oppHp)) {
            readout_.teraClause = "alreadyKO";
            return choice;
        }
        // Tera came up — record it BEFORE discipline rules, like the search
        // path does, so a declined tera still logs proposed=true alongside
        // the clause teraDiscipline writes (header contract: readout_.teraClause
        // is non-empty only when tera actually came up).
        readout_.teraProposed = true;
        Combatant teraUs = us;
        teraUs.teraType = data::typeFromName(req.teraType);
        const DamageEstimate teraDmg = ourDamage(teraUs, *opp, state, *e.data);
        if (teraDiscipline(*e.data, e.damage, teraDmg, oppHp, teraFlipsDefense, teraBreaks2HKO,
                           sweepDenial, /*gateBlocked=*/false)) {
            choice += " terastallize";
        }
        return choice;
    };

    // While asleep/frozen we only act 45%/20% of the time: nothing is
    // "guaranteed" — route those turns through the search, whose act-chance
    // scaling prices the likely whiff (122 phantom turns audited; a Smeargle
    // reached +4 during our "guaranteed KO" sleep turns).
    const bool mayNotAct = us.status == data::Status::Slp || us.status == data::Status::Frz;

    // A Ditto is a transformed copy of one of OUR mons by the time we can hit
    // it: its predicted stats/moves are the pre-transform blob and every
    // "guaranteed" number about it is fiction — never shortcut into it, let
    // the search price the mirror (11% of audited gKO firings were wrong;
    // Ditto whiffs were a recurring class).
    const bool dittoTarget = util::toId(opp->species) == "ditto";

    // One option and no way out: a TRAPPED mon with a single usable move has
    // nothing to search — an Outrage lock or a Choice lock while trapped used
    // to spend the full budget on a one-row tree. (An untrapped last mon
    // still goes through the search: its root sim feeds the decision log and
    // the tera decision.)
    if (evals.size() == 1 && req.trapped) {
        readout_.decide(Stage::Forced);
        return withTera(evals[0]);
    }

    // Behind a Substitute nothing is "guaranteed": the hit pops the sub and
    // they keep the turn — the shortcut and the finisher both defer to the
    // search, which models the sub.
    const bool oppBehindSub = opp->substitute;

    // (a) Guaranteed KO while safe -> take it (highest accuracy among them).
    if (gates_.gko && !mayNotAct && !dittoTarget && !oppBehindSub && !theirBond) {
        // Possible Triage gives their drain moves priority: they can heal back
        // above our KO range before we act, so only a KO with a wide margin
        // still counts as guaranteed (audit: healed through a "guaranteed" KO).
        const bool triagePossible =
            them.ability == "triage" ||
            (them.ability.empty() && contains(predicted.possibleAbilities, "triage"));
        const bool triageHeal =
            triagePossible && (contains(predicted.possibleMoves, "drainingkiss") ||
                               contains(predicted.possibleMoves, "drainpunch") ||
                               contains(predicted.possibleMoves, "gigadrain"));

        // All-recovery extension of the Triage guard: ANY recovery move in
        // the possible-move union can land before our hit when we don't
        // clearly outspeed, and the "guaranteed" KO evaporates mid-heal —
        // require the KO to hold THROUGH the heal (oppHp + healFrac). Pain
        // Split is priced at a 25-point proxy, the true heals at 50.
        // IMMEDIATE list only: Wish heals the turn AFTER the click, so it
        // can never beat this turn's KO and must not disarm the shortcut.
        int unionHealPct = 0;
        for (const auto& mid : predicted.possibleMoves) {
            if (search::isImmediateRecoveryId(mid)) {
                unionHealPct = std::max(unionHealPct, mid == "painsplit" ? 25 : 50);
            }
        }

        // Defensive-tera realism: only an un-tera'd opponent side can still
        // flip the target's typing out from under our KO move.
        bool oppTeraSpent = false;
        for (const auto& mon : state.opponentTeam()) {
            if (!mon.teraType.empty()) oppTeraSpent = true;
        }
        const bool oppCanTera = opp->teraType.empty() && !oppTeraSpent;

        // Locking into an Outrage-class move hands the rest of their team free
        // setup turns (audit: a locked Outrage gave a Lapras a free Dragon
        // Dance and the game). Unrevealed mons count as possible setup.
        const auto isLockMove = [](const std::string& id) {
            return id == "outrage" || id == "ragingfury" || id == "thrash" || id == "petaldance";
        };
        int oppAlive = 6;
        bool benchSetupRisk = state.opponentTeam().size() < 6;
        for (const auto& mon : state.opponentTeam()) {
            if (mon.fainted) --oppAlive;
            if (mon.fainted || &mon == opp || benchSetupRisk) continue;
            const battle::PredictedSet bp = predictFor(mon);
            for (const auto& mid : bp.possibleMoves) {
                if (search::isSetupMoveId(mid)) {
                    benchSetupRisk = true;
                    break;
                }
            }
        }

        struct KOPick {
            const MoveEval* e = nullptr;
            bool lockRisky = false;    // Outrage-class lock while setup lurks
            bool teraSafe = true;      // SE/neutral across their possible teras
            bool teraBlanked = false;  // some plausible tera makes it immune
        };
        KOPick bestKO;
        for (const auto& e : evals) {
            // Conditional: never "guaranteed".
            if (e.option->id == "suckerpunch" || e.option->id == "focuspunch") continue;
            // Confused + lock-in: confusion self-hits use the (boosted) Atk and
            // the lock keeps offering them (audit: +4 Outrage killed our own mon).
            if (state.ourConfused() && isLockMove(e.option->id)) continue;
            if (!e.damage.guaranteedKO(oppHp) || e.damage.maxDamage <= 0) continue;
            if (triageHeal && e.data->priority <= 0 &&
                !e.damage.guaranteedKO(std::min(100, oppHp + 40))) {
                continue;  // they heal first; the "KO" evaporates
            }
            // Union recovery + they plausibly move first (we don't clearly
            // outspeed, and this isn't a priority move): the KO must hold
            // through the heal (b15-class whiffs: Roost turned a "guaranteed"
            // KO into a free turn for them).
            if (unionHealPct > 0 && !outspeedMaybe && e.data->priority <= 0 &&
                !e.damage.guaranteedKO(std::min(100, oppHp + unionHealPct))) {
                continue;
            }
            if (e.data->accuracyFraction() < 0.95) continue;  // a miss = a dead mon
            // When they can KO us back, a whiff IS the game: only a true
            // 100%-accuracy move counts as guaranteed (audit: 90%-acc
            // "guaranteed" KOs missed and died on the counter-hit).
            if (theyCanKOUs && e.data->accuracyFraction() < 1.0) continue;
            if (e.data->recoilFraction > 0 && ourHp < 40) continue;  // recoil suicide
            // Life Orb recoil (10% max HP) self-KOs on the "free" turn too.
            if (us.item == "lifeorb" && ourHp <= 10) continue;

            KOPick cand;
            cand.e = &e;
            cand.lockRisky = isLockMove(e.option->id) && oppAlive >= 2 && benchSetupRisk;
            if (oppCanTera) {
                // Tera-blank veto (re-added): RECOMPUTE the KO against every
                // defensive tera they might pick; if the worst case no longer
                // guarantees it, this is not a free KO turn — fall through to
                // the search, which prices the tera branch properly.
                DamageContext teraCtx;
                teraCtx.weather = data::weatherFromName(state.weather());
                teraCtx.terrain = data::terrainFromName(state.terrain());
                teraCtx.defenderSide = &oppCond;
                teraCtx.attackerFallen = fallenCount(req.team);
                for (const auto& t : predicted.possibleTeraTypes) {
                    const data::Type tt = data::typeFromName(t);
                    const double eff = dex_.effectiveness(e.data->type, data::TypeList{tt});
                    if (eff < 1.0) cand.teraSafe = false;
                    Combatant teraDef = them;
                    teraDef.teraType = tt;
                    if (!battle::calc::estimateDamage(us, teraDef, *e.data, dex_, teraCtx)
                             .guaranteedKO(oppHp)) {
                        cand.teraBlanked = true;
                    }
                }
            }
            // Prefer: not lock-risky > not tera-BLANKED (a blanked pick nulls
            // the whole shortcut below, so any non-blanked candidate must
            // outrank every blanked one — teraSafe alone is weaker: a 2x hit
            // dropped to 1x is "safe" yet can still be blanked) > tera-neutral
            // > accuracy.
            const auto better = [](const KOPick& a, const KOPick& b) {
                if (a.lockRisky != b.lockRisky) return !a.lockRisky;
                if (a.teraBlanked != b.teraBlanked) return !a.teraBlanked;
                if (a.teraSafe != b.teraSafe) return a.teraSafe;
                return a.e->data->accuracyFraction() > b.e->data->accuracyFraction();
            };
            if (!bestKO.e || better(cand, bestKO)) bestKO = cand;
        }
        // A lock-risky pick, or a KO a plausible defensive tera blanks, goes
        // through the search instead (3 of 21 gKO firings were
        // tera-falsified, each losing the pivotal mon).
        if (bestKO.e && bestKO.lockRisky) bestKO.e = nullptr;
        if (bestKO.e && bestKO.teraBlanked) bestKO.e = nullptr;
        // A revealed teammate that's immune to the chosen move (by type, or by
        // an ability that is its only possibility) can turn the "free" KO turn
        // into a free switch-in for them — but only abandon the shortcut when
        // that would leave us HELPLESS: none of our other moves touches the
        // immune mon either. If we do have an answer, take the free KO; if
        // they switch the immune mon in instead, we just use the other move
        // next turn (audit: the blanket version suppressed real KOs).
        bool immuneSwitchIn = false;
        if (bestKO.e) {
            DamageContext benchCtx;
            benchCtx.weather = data::weatherFromName(state.weather());
            benchCtx.terrain = data::terrainFromName(state.terrain());
            for (const auto& mon : state.opponentTeam()) {
                if (mon.fainted || mon.active) continue;
                const battle::PredictedSet benchPredicted = predictFor(mon);
                const Combatant bench = opponentCombatant(mon, state, benchPredicted);
                if (battle::calc::estimateDamage(us, bench, *bestKO.e->data, dex_, benchCtx)
                        .maxDamage != 0) {
                    continue;  // the KO move itself threatens this bench mon
                }
                bool haveAnswer = false;
                for (const auto& e : evals) {
                    if (battle::calc::estimateDamage(us, bench, *e.data, dex_, benchCtx).maxDamage >
                        0) {
                        haveAnswer = true;
                        break;
                    }
                }
                if (!haveAnswer) {
                    immuneSwitchIn = true;
                    break;
                }
            }
        }
        // Relaxed KO-race gate: even when they can KO us back and we might be
        // slower, still take the KO — a 1-for-1 trade beats dying for free
        // (audit: the old possible-Scarf worst-casing refused the KO, clicked
        // something else, and the bot died anyway). A possible priority KO on
        // us still blocks — they act first regardless of speed — and the
        // guards above (immunity, tera-blank, Triage heal, Outrage lock,
        // accuracy, recoil) are unchanged.
        // Slower + KO-able back is a 0-for-1 donation, not a trade: our move
        // never executes. Only shortcut when we plausibly move first or they
        // can't kill us — and "can't kill us" needs 15% HEADROOM when we're
        // slower, because the threat number is an estimate: a +2 Fillet Away
        // tera Veluza it under-read OHKO'd the "safe" clicker first (S25
        // seq230). Being wrong while slower is a free death.
        if (bestKO.e && !immuneSwitchIn &&
            ((outspeedMaybe && !theyCanPriorityKOUs) || threat.maxPercent < ourHp - 15)) {
            readout_.decide(Stage::GuaranteedKO);
            return withTera(*bestKO.e);
        }
    }

    // (b) Slower and about to be KO'd: a priority move that finishes them wins.
    // Same sleep/freeze, Ditto and Substitute exclusions as (a) — a 45%-act
    // "finisher" is a coin flip the search prices — and our priority must
    // beat their best LETHAL priority (their +2 Extreme Speed / Fake Out
    // resolves before our +1 Aqua Jet).
    if (gates_.priorityFinisher && !mayNotAct && !outspeedMaybe && theyCanKOUs && !dittoTarget &&
        !oppBehindSub && !theirBond) {
        for (const auto& e : evals) {
            // Sucker Punch is NEVER a guaranteed finisher: it fails outright
            // if the target picks a status move — which is exactly what a
            // setup mon does with its free turn (S25 seq233: seven straight
            // fast-path Sucker Punches, two -fails, a Nasty Plot Gengar set
            // up on them and swept 4). The search models that failure mode;
            // let it price the click instead.
            if (e.option->id == "suckerpunch") continue;
            const double prio = effectivePriority(*e.data, e.option->id, us);
            if (prio > 0 && prio > theirLethalPriority && e.damage.maxDamage > 0 &&
                e.damage.guaranteedKO(oppHp)) {
                readout_.decide(Stage::PriorityFinisher);
                return withTera(e);
            }
        }
    }

    // --- Deep decision: the search root (stochastic / chance-free endgame
    // solvers, then MCTS over sampled worlds; depth-N maximin when useMcts_
    // is off). Durations the protocol does not expose (weather / screen /
    // Tailwind turns) stay 0 = "unknown, does not expire in the search";
    // Trick Room is read as ~3 turns left. ---
    std::vector<std::string> activeMoveIds;
    activeMoveIds.reserve(evals.size());
    for (const auto& e : evals) activeMoveIds.push_back(e.option->id);
    search::RootContext ctx;  // union threat flags + the switch vetoes below
    search::SimState sim = buildRootSim(req, state, activeMoveIds, &ctx);
    // Step 7 (gate_tree_replacement): every sampled world's context copies
    // this, so MCTS and both solvers decide replacements / pivot targets.
    applyGates(ctx);
    const size_t activeIdx = sim.us.active;

    // Root switch veto: never generate a switch into a bench mon the opponent's
    // EXPECTED best hit kills on arrival. If every candidate is doomed and
    // staying in doesn't survive either, rank by survival margin and keep only
    // the best-surviving bench mon(s) — the veto must never fully disable
    // (audit: 4 full-HP mons fed on arrival once every candidate failed the
    // old worst-case test vs a boosted opponent).
    std::vector<size_t> doomedIdx;  // bench mons that die on arrival (sack accounting)
    {
        struct Doomed {
            size_t index;
            double margin;
        };
        std::vector<Doomed> doomed;
        // Staying in counts as a candidate, judged by the SAME max-leaning
        // veto bar every bench candidate gets (the old typical-only read
        // rated staying structurally safer than any switch).
        bool anySafe = threat.vetoPercent < ourHp;
        for (size_t i = 0; i < req.team.size(); ++i) {
            const auto& slot = req.team[i];
            if (slot.active || slot.fainted()) continue;
            const Threat t = opponentThreat(*opp, slot, state, /*targetSwitchingIn=*/true);
            // Blended veto bar (0.35*typical + 0.65*max): the pure typical
            // discount priced OHKOs-on-arrival at ~25% weight.
            const double margin =
                slotHpPercent(slot) - t.vetoPercent - hazardEntryCost(slot, state);
            if (margin <= 0) {
                doomed.push_back({i, margin});
                doomedIdx.push_back(i);
            } else {
                anySafe = true;
            }
        }
        // Sack-chain cap (mirrors pickSwitch): TWO scored sacks already fed
        // to this same enemy species close the scored-sack branch for the
        // rest of the battle — the survival-margin else below holds instead
        // of opening another donation row.
        const auto sackIt = sacksAgainst_.find(util::toId(opp->species));
        const bool sackCapped = sackIt != sacksAgainst_.end() && sackIt->second >= 2;
        if (!gates_.rootSwitchVeto) {
            // Gated off: every bench row stays open (doomedIdx still feeds
            // the sack accounting of a search-chosen switch).
        } else if (anySafe) {
            for (const auto& d : doomed) ctx.usSwitchVeto[d.index] = true;
        } else if (gates_.scoredSack && !doomed.empty() && !sackCapped &&
                   sweepCostsPWin(*opp, req, state, 0.0) && !unbreakableWall(*opp, req, state)) {
            // (The unbreakable-wall case — no living mon out-chips the
            // threat's per-turn recovery — skips this scored-sack branch
            // entirely and takes the survival-margin else below: feeding the
            // wall is pure donation, so hold with the sturdiest option. The
            // no-progress veto-clear further down exempts the wall case, so
            // this hold survives a detected stall loop.)
            // All-doomed vs a census-confirmed sweeper — census-implied
            // P(win) cost > 0.08, the calibrated form of the old raw
            // sweepPenalty > 80 (mirrors pickSwitch's
            // sack policy): the LOWEST-HP mon that still chips goes; never a
            // >=90%-HP mon while any alternative exists; revenge killers are
            // preserved for the free turn after the sack. The CURRENT ACTIVE
            // is a candidate too — when it is the best answer, stay and
            // attack: every switch row is vetoed instead of feeding a bench
            // mon.
            const Combatant oppNow = opponentCombatant(*opp, state, predicted);
            const auto outspeedsOpp = [&](const battle::TeamSlot& slot) {
                Combatant c = ourCombatant(slot, state, slot.active);
                if (!slot.active) applyStickyWebOnEntry(c, state.ourConditions());
                return outspeedsAtRoot(c, oppNow, state);
            };
            const auto fourXWeakTo = [&](const battle::TeamSlot& slot) {
                const Combatant c = ourCombatant(slot, state, slot.active);
                for (const auto& mid : opp->moves) {
                    const data::MoveData* md = dex_.move(mid);
                    if (!md || md->category == data::MoveCategory::Status) continue;
                    if (!hasType(oppNow.types, md->type)) continue;  // STAB only
                    if (dex_.effectiveness(md->type, c.types) >= 4.0) return true;
                }
                return false;
            };
            // Every candidate here is doomed on arrival, so "survives to
            // move" means outspeeding (sack.h).
            const auto sackCand = [&](size_t index, bool isActive, const battle::TeamSlot& slot,
                                      double hp) {
                const bool fast = outspeedsOpp(slot);
                return SackCandidate{
                    .index = index,
                    .isActive = isActive,
                    .hp = hp,
                    .chip = bestAttackFrom(slot, *opp, state, isActive ? &req : nullptr),
                    .revenge = revengeBonus(slot, *opp, state),
                    .outspeeds = fast,
                    .fourXWeak = fourXWeakTo(slot),
                    .survivesToMove = fast};
            };
            std::vector<SackCandidate> sc;
            sc.push_back(sackCand(activeIdx, true, *activeSlot, ourHp));
            for (const auto& d : doomed) {
                sc.push_back(
                    sackCand(d.index, false, req.team[d.index], slotHpPercent(req.team[d.index])));
            }
            // Sack memory: after ONE feed to this enemy mon the next candidate
            // must earn the turn; otherwise the best revenge candidate's row
            // stays open instead of another donation.
            const std::string oppId = util::toId(opp->species);
            const auto sbIt = sacksAgainst_.find(oppId);
            const bool sackedBefore = sbIt != sacksAgainst_.end() && sbIt->second >= 1;
            const SackCandidate* pick = pickSackCandidate(sc, oppHp, sackedBefore).pick;
            for (const auto& d : doomed) {
                if (!pick || pick->isActive || d.index != pick->index) {
                    ctx.usSwitchVeto[d.index] = true;
                }
            }
            // Do not bump sacksAgainst_ here: this path only sets veto flags;
            // the search may not actually pick the sack. The emission below
            // counts a search-chosen switch into a doomed mon (doomedIdx),
            // pickSwitch() counts forced-switch sacks.
        } else {
            double bestMargin = -1e9;
            for (const auto& d : doomed) bestMargin = std::max(bestMargin, d.margin);
            for (const auto& d : doomed) {
                if (d.margin < bestMargin - 5.0) ctx.usSwitchVeto[d.index] = true;
            }
        }
    }

    // Finish discipline: their active is nearly dead — hard-veto every switch
    // row unless staying in is lethal (six audited losses turned on refusing
    // to finish off a sub-5%-HP mon). Suppressed when their active healed
    // back more than we damaged it last turn: "nearly dead" is a mirage then
    // (a 9-HP Moltres Roosted to 236 while every switch stayed vetoed).
    if (gates_.finishDiscipline && oppHp < 15 && !theyCanKOUs && !oppOutHealedUs) {
        for (size_t i = 0; i < sim.us.mons.size(); ++i) {
            if (i != activeIdx) ctx.usSwitchVeto[i] = true;
        }
    }

    // No-progress: churning in place — every switch row reopens this turn
    // (the die-on-arrival and finish-discipline vetoes were exactly what kept
    // forcing the repeated move). EXCEPT vs an unbreakable wall: there the
    // vetoes ARE the hold that stops feeding mons into it — clearing them
    // would re-open the exact donation the wall contract just closed (the
    // stuck-move loop vs a wall is a stall, not a churn to escape by sacking).
    if (noProgress && !unbreakableWall(*opp, req, state)) {
        std::fill(ctx.usSwitchVeto.begin(), ctx.usSwitchVeto.end(), false);
    }
    // Trapped: switch rows are illegal, so they must not exist in the tree —
    // the emission block used to catch the switch only after the whole
    // budget had been spent evaluating an escape we cannot make.
    ctx.trappedNow = req.trapped;

    // Root eval BEFORE acting: log values as deltas so they're calibrated
    // (maximin's worst-casing gives absolute values a pessimistic offset).
    // For MCTS the root eval is computed PER SAMPLED WORLD, never on the
    // unsampled sim: there, hidden opponents are flat kHidden placeholders
    // while the uncapped census taxes our real mons — that skewed turn-1
    // root evals to a −111 median (monotone −168-point drift by hidden
    // count) and starved the tera gate. Root and leaves must price the same
    // phantom-populated worlds.
    double rootEval = 0;
    search::SearchResult best;

    // --- Endgame solvers, BEFORE the MCTS path, both under sampled worlds
    // and both aggregating per-action WORST-CASE values across the worlds
    // (a row a world's useless-filter dropped counts 0 there — it provably
    // does nothing in that world, which IS its worst case):
    //   1. the STOCHASTIC solver at <= 3 living mons in total, everything
    //      revealed: chance is enumerated, values are honest probabilities,
    //      and it may act on a losing sheet (best available gamble);
    //   2. the CHANCE-FREE <= 2v2 solver otherwise: exact 0/1 only on
    //      provably diceless lines, and it may preempt only with a sheet
    //      >= 0.5 (its sub-0.5 sheets are usually EV artifacts).
    // Both fall through to MCTS when the position doesn't qualify or a solve
    // blows its budget. The audited blown leads live here (1v1/2v2
    // heal-races misjudged, speed-order errors). ---
    for (size_t i = 0; i < ctx.usSwitchVeto.size(); ++i) {
        if (ctx.usSwitchVeto[i] || (ctx.trappedNow && i != activeIdx)) {
            readout_.vetoedSwitches.push_back(i);
        }
    }
    bool endgameDecided = false;
    Stage searchStage = Stage::Maximin;  // which search stage answered
    // Sampled worlds are shared between the endgame solvers and the MCTS: a
    // solve that declines (sub-0.5 sheet, blown budget) hands its worlds on,
    // and the MCTS samples only the indices the solvers never reached.
    // World w keeps its meaning across both (w == 0: their pending tera,
    // w == 1: the Zoroark world).
    std::vector<search::SimState> sampledWorlds;
    std::vector<search::RootContext> worldCtx;  // parallel: each world's flags
    const auto worldAt = [&](int w) -> const search::SimState& {
        while (static_cast<int>(sampledWorlds.size()) <= w) {
            worldCtx.push_back(ctx);
            sampledWorlds.push_back(
                sampleWorld(sim, state, static_cast<int>(sampledWorlds.size()), &worldCtx.back()));
        }
        return sampledWorlds[w];
    };
    if (useMcts_) {
        int ourAliveCount = 0, oppAliveCount = 0;
        for (const auto& slot : req.team) {
            if (!slot.fainted()) ++ourAliveCount;
        }
        for (const auto& mon : state.opponentTeam()) {
            if (!mon.fainted) ++oppAliveCount;
        }
        // Stochastic-solver scope: at most 3 living mons total (1v1, 2v1,
        // 1v2), everything revealed. The solver owns these outright: its
        // values are honest win probabilities (chance is enumerated, not
        // refused — act-chance, accuracy, KO-straddles, speed ties, Protect
        // success), so unlike the chance-free sheet below it may act on a
        // LOSING sheet too — the maximin row is the best available gamble,
        // and falling back to MCTS sampling noise from an exactly-solved
        // position can only be worse. With a bench mon the machinery is
        // unchanged: switches are deterministic clicks, a faint's
        // replacement is forced (one bench mon), and the memo key already
        // carries full bench identity. Measured motivation: 13.2% of games
        // end 1v1 at 35.8% pre-solver WR (S33-S36; paired v3 measured the
        // solver at 33% vs 17% conversion); 2v1-ahead WR is only 67.4%.
        // One world loop for both solvers (Q6): sample K <= 4 worlds serially
        // (the agent rng), solve them in parallel, average the per-row worst
        // cases across the SOLVED worlds (policies over rows, never a single
        // value), and let the row pick preempt the MCTS when its averaged
        // value clears `preemptMin`. The wall-clock share is a BONUS pass —
        // whenever the sheet declines to preempt, the MCTS below still runs
        // its full budget on top — so it may only spend a fraction of the
        // decision, split across the worlds; `floorMs` keeps the small
        // positions the solver exists for solvable at test-scale budgets.
        const auto endgameSweep = [&](int floorMs, int divisor, auto solve, double preemptMin,
                                      Stage stage) {
            struct EgAgg {
                double sum = 0;
                search::Action action;
            };
            std::map<std::string, EgAgg> agg;
            double rootEvalSum = 0;
            int solvedWorlds = 0;
            const int worlds = std::min(sampleWorlds_, 4);
            const int egBudgetMs =
                searchIterations_ > 0 ? 0 : std::max(floorMs, searchTimeMs_ / divisor / worlds);
            worldAt(worlds - 1);
            std::vector<search::EndgameResult> results(worlds);
            util::parallelFor(worlds, util::threadsFor(searchThreads_, worlds), [&](int w) {
                results[w] = solve(sampledWorlds[w], egBudgetMs, worldCtx[w]);
            });
            for (int w = 0; w < worlds; ++w) {
                const search::SimState& world = sampledWorlds[w];
                const search::EndgameResult& res = results[w];
                if (!res.solved) continue;
                ++solvedWorlds;
                rootEvalSum += search::evaluate(world, dex_, worldCtx[w]);
                for (const auto& e : res.entries) {
                    const std::string key = actionKey(e.action);
                    auto& slot = agg[key];
                    slot.sum += e.value;
                    slot.action = e.action;
                }
            }
            if (solvedWorlds == 0 || agg.empty()) return;
            fillEndgameTable(readout_, results);
            rootEval = rootEvalSum / solvedWorlds;
            std::vector<std::pair<search::Action, double>> rows;
            rows.reserve(agg.size());
            for (const auto& [k, v] : agg) rows.push_back({v.action, v.sum});
            const int pick = pickEndgameRow(rows, sim, dex_, /*onlyMoves=*/false, ctx);
            const int movePick = pickEndgameRow(rows, sim, dex_, /*onlyMoves=*/true, ctx);
            if (pick < 0 || rows[pick].second / solvedWorlds < preemptMin) return;
            // Same [0,1] -> eval-scale mapping the MCTS path uses (200 pts ~
            // certain), so the pwin/tera/anti-churn plumbing below reads
            // endgame values like any search value.
            best.action = rows[pick].first;
            best.value = search::probToEval(gates_.rootCentre * rootEval, rows[pick].second / solvedWorlds);
            if (movePick >= 0) {
                best.hasBestMove = true;
                best.bestMove = rows[movePick].first;
                best.bestMoveValue =
                    search::probToEval(gates_.rootCentre * rootEval, rows[movePick].second / solvedWorlds);
            }
            searchStage = stage;
            endgameDecided = true;
        };
        if (gates_.solverDepth < 0) {
            // No solver: the MCTS decides endgames too.
        } else if (ourAliveCount + oppAliveCount <= 3 && sim.them.hiddenCount == 0) {
            // The stochastic solver's values are honest win probabilities, so
            // it may act on a losing sheet too (best available gamble).
            endgameSweep(
                150, 3,
                [&](const search::SimState& world, int budgetMs, const search::RootContext& wctx) {
                    if (gates_.solverDepth > 0) {
                        return search::endgameSolveDeepening(world, dex_, gates_.solverDepth,
                                                             /*maxDepth=*/24, budgetMs, wctx);
                    }
                    return search::endgameSolve1v1(world, dex_, /*maxDepth=*/24, budgetMs, wctx);
                },
                /*preemptMin=*/-1.0, Stage::Endgame1v1);
        } else if (gates_.solverHidden && sim.them.hiddenCount > 0 && ourAliveCount <= 2 &&
                   oppAliveCount + sim.them.hiddenCount <= 2) {
            // gate_solver_hidden (round 2): the position is endgame-small
            // once the UNREVEALED slot is counted (<= 2 ours, <= 2 theirs
            // revealed + hidden), so the stochastic solver runs per sampled
            // world exactly as above — every world materializes the hidden
            // slot as a concrete phantom set (species / role / item /
            // ability / moves drawn by sampleWorld, hiddenCount 0 in the
            // world), and the per-world sheets average like the revealed
            // sweep's. The phantom carries only what the world sampled: full
            // HP (a never-seen mon), no pessimistic item guess, no lock, so
            // every KO / item read the solver makes about it is the world's
            // draw, never a "revealed" fact; across worlds those draws
            // average out. Motivation: paired run #1 game 2672032604 t22 —
            // 2v2 with one hidden fell to MCTS in its saturated regime (every
            // root row 0.014-0.020) and the 100% "switch" mix was noise; the
            // solver's honest probabilities rank the real gamble. The
            // chance-free solver is NOT extended: its exact 0/1 claims must
            // not rest on a sampled phantom.
            //
            // Depth: the <= 3-mon scope keeps its 24 (a 1v1 + one hidden is
            // a 1v2, the trees the cap was sized for). A 2v2 (four living,
            // both benches real) does not converge through the memo the way
            // a 1v1 heal-race does: measured on the motivating position,
            // depth 4 solves in ~50 ms / world, depth 6 in 3-6 s, depth 8
            // blows even a 4M-node budget — so a 2v2 gets 4 turns of
            // enumerated chance and the sigmoid leaf beyond, which is what
            // resolves the KO race the MCTS was flat on. `solved` stays the
            // honest verdict: a world that blows its node / wall budget is
            // dropped and the sweep falls through to MCTS.
            const int hiddenDepth =
                ourAliveCount + oppAliveCount + sim.them.hiddenCount <= 3 ? 24 : 4;
            endgameSweep(
                150, 3,
                [&](const search::SimState& world, int budgetMs, const search::RootContext& wctx) {
                    return search::endgameSolve1v1(world, dex_, hiddenDepth, budgetMs, wctx);
                },
                /*preemptMin=*/-1.0, Stage::Endgame1v1);
        } else if (ourAliveCount <= 2 && oppAliveCount <= 2 && sim.them.hiddenCount == 0) {
            // The chance-free sheet may PREEMPT the MCTS only when it found a
            // winning or holding line. An exact-looking LOSS is far more often
            // an EV-smearing artifact than a real forced loss (the chance-free
            // gate in endgame.cpp catches most of it, not all of it), and
            // playing the solver's move there hands the game away with no
            // search at all — fall through to MCTS instead.
            endgameSweep(
                100, 4,
                [&](const search::SimState& world, int budgetMs, const search::RootContext& wctx) {
                    return search::endgameSolve(world, dex_, /*maxDepth=*/14, budgetMs, wctx);
                },
                /*preemptMin=*/0.5, Stage::EndgameChanceFree);
        }
    }

    if (endgameDecided) {
        // Decision already made above; the emission path below applies the
        // usual anti-churn/tera discipline and labels it "endgame solve".
    } else if (!useMcts_) {
        rootEval = search::evaluate(sim, dex_, ctx);
        best = search::bestAction(sim, dex_, searchDepth_, &rng_, ctx);
    } else {
        // K sampled opponent worlds -> aggregate root POLICIES (never values).
        struct Agg {
            double weight = 0, scoreSum = 0;
            double mixSum = 0;  // regret-matching probability, summed over worlds
            search::Action action;
        };
        std::map<std::string, Agg> agg;
        const int budget = std::max(20, searchTimeMs_ / sampleWorlds_);
        double rootEvalSum = 0;
        // Sample every world, then draw every world's search seed, THEN
        // search: the agent's generator is consumed in a fixed order that
        // does not depend on how (or on which thread) the searches run.
        worldAt(sampleWorlds_ - 1);  // every world sampled (solver-shared ones reused)
        std::vector<unsigned> worldSeeds(sampleWorlds_);
        for (unsigned& sd : worldSeeds) sd = static_cast<unsigned>(rng_());
        // The K searches are independent (thread-local rng / damage memo /
        // prior cache, a per-world RootContext, a read-only dex): run them
        // on a thread pool, each with its own per-world budget, and
        // aggregate in world order afterwards — bit-identical to serial.
        std::vector<std::vector<mcts::PolicyEntry>> policies(sampleWorlds_);
        std::vector<int> worldIterations(sampleWorlds_, 0);
        std::vector<mcts::RootMatrix> matrices(gates_.jointRoot ? sampleWorlds_ : 0);
        if (gates_.sharedTree || gates_.sharedInformed) {
            // --- Step 7 (gate_shared_tree): ONE information-set tree over
            // the K worlds; the "world loop" runs once. The pooled policy
            // lands in slot 0 (the other slots stay empty, so the
            // aggregation below is unchanged); the whole decision budget
            // is one search, iterations are the per-world count times K,
            // and `search_threads` replicas merge at the root. ---
            std::vector<const search::SimState*> roots;
            std::vector<const search::RootContext*> ctxs;
            for (int w = 0; w < sampleWorlds_; ++w) {
                roots.push_back(&sampledWorlds[w]);
                ctxs.push_back(&worldCtx[w]);
            }
            mcts::SearchOptions opts;
            opts.timeBudgetMs = searchIterations_ > 0 ? 0 : searchTimeMs_;
            opts.maxIterations = searchIterations_ * sampleWorlds_;
            opts.seed = worldSeeds[0];
            opts.interiorRm = gates_.interiorRm;
            opts.informedOpponent = gates_.sharedInformed;
            opts.threads = util::threadsFor(searchThreads_, 64);
            policies[0] = mcts::runSharedSearch(roots, ctxs, dex_, opts, &worldIterations[0]);
        } else {
            util::parallelFor(sampleWorlds_, util::threadsFor(searchThreads_, sampleWorlds_),
                              [&](int w) {
                                  mcts::SearchOptions opts;
                                  opts.timeBudgetMs = searchIterations_ > 0 ? 0 : budget;
                                  opts.maxIterations = searchIterations_;
                                  opts.seed = worldSeeds[w];
                                  opts.interiorRm = gates_.interiorRm;
                                  if (gates_.jointRoot) opts.matrixOut = &matrices[w];
                                  policies[w] = mcts::runSearch(sampledWorlds[w], dex_, opts,
                                                                &worldIterations[w], worldCtx[w]);
                              });
        }
        // Weighted worlds: each world's regret-matching mix enters the
        // average by the world's likelihood (the product of its revealed
        // mons' draw likelihoods, sampleWorld -> RootContext::worldWeight),
        // normalized to mean 1 so an unweighted decision is bit-identical.
        // Visits and values stay unweighted (the fallback band / pwin).
        std::vector<double> worldWeights(sampleWorlds_, 1.0);
        {
            double sum = 0;
            for (int w = 0; w < sampleWorlds_; ++w) sum += worldCtx[w].worldWeight;
            if (sum > 0) {
                for (int w = 0; w < sampleWorlds_; ++w) {
                    worldWeights[w] = worldCtx[w].worldWeight * sampleWorlds_ / sum;
                }
            }
        }
        if (gates_.jointRoot && !gates_.sharedTree && !gates_.sharedInformed) {
            mcts::solveJointRoot(policies, matrices, worldWeights);
        }
        for (int w = 0; w < sampleWorlds_; ++w) {
            const search::SimState& world = sampledWorlds[w];
            // MUST match the evaluator runSearch centers its sigmoid on: the
            // avg below is sigmoid-of-(leaf - THAT root), so mapping it back
            // through a rootEval from a DIFFERENT evaluator mis-centers every
            // downstream eval-unit consumer (pwin, tera gates, anti-churn) by
            // the two evaluators' disagreement — the fix10 scale-mixing.
            rootEvalSum += search::evaluate(world, dex_, worldCtx[w]);
            for (const auto& e : policies[w]) {
                const std::string key = actionKey(e.action);
                auto& slot = agg[key];
                slot.weight += e.weight;
                slot.scoreSum += e.avgScore * e.weight;
                slot.mixSum += e.mixProb * worldWeights[w];
                slot.action = e.action;
            }
        }
        fillMctsTable(readout_, policies, worldSeeds, worldIterations, worldWeights);
        readout_.worldSets.assign(
            worldSets_.begin(),
            worldSets_.begin() +
                std::min(worldSets_.size(), static_cast<size_t>(std::max(0, sampleWorlds_))));
        rootEval = rootEvalSum / sampleWorlds_;
        // The visit-best row (first in key order on ties).
        const Agg* top = nullptr;
        for (const auto& [k, v] : agg) {
            if (!top || v.weight > top->weight) top = &v;
        }
        // Empty agg (no world completed a single sim — starved budget, or every
        // root action filtered): degrade to the deterministic maximin, which
        // always yields an action, rather than crashing mid-battle.
        if (!top) {
            rootEval = search::evaluate(sim, dex_, ctx);
            best = search::bestAction(sim, dex_, searchDepth_, &rng_, ctx);
        } else {
            // Fragile position (sweep census on their active > 80): an
            // off-best sample is a donated turn to a sweeper — play the
            // top-weight row, no randomization.
            const Agg* pick = nullptr;
            if (search::activeSweepCensus(sim, dex_, ctx) > search::EvalScale::kFragileCensus) {
                pick = top;
            } else if (top->weight <= 0) {
                // Every row weightless (all-zero weights are UB for
                // discrete_distribution): nothing distinguishes them, take
                // the first.
                pick = &agg.begin()->second;
            } else {
                // Calibrated mix: the world-averaged regret-matching
                // equilibrium (policies aggregated, never values). Decoupled
                // UCT's visit shares converge to a best-response spiral —
                // readable and exploitable in Protect / Sucker Punch /
                // double-switch spots — while the equilibrium mix is
                // unexploitable by construction. Rows under a 0.10 floor are
                // noise from sparse joint samples and are dropped; if nothing
                // clears the floor (or the mix never materialized) the
                // visit-weighted band stands in.
                std::vector<const Agg*> mixRows;
                std::vector<double> mixWs;
                double mixTotal = 0;
                for (const auto& [k, v] : agg) mixTotal += v.mixSum;
                if (mixTotal > 0 && !gates_.visitPick) {
                    for (const auto& [k, v] : agg) {
                        const double p = v.mixSum / mixTotal;
                        if (p >= (gates_.firmPick ? 0.30 : search::EvalScale::kMixFloor)) {
                            mixRows.push_back(&v);
                            mixWs.push_back(p);
                        }
                    }
                }
                if (!mixRows.empty()) {
                    std::discrete_distribution<size_t> dist(mixWs.begin(), mixWs.end());
                    pick = mixRows[dist(rng_)];
                } else {
                    // Visit-weighted band: rows within kVisitBand of the top
                    // visit count, sampled by weight.
                    std::vector<const Agg*> band;
                    std::vector<double> ws;
                    for (const auto& [k, v] : agg) {
                        if (v.weight >= search::EvalScale::kVisitBand * top->weight) {
                            band.push_back(&v);
                            ws.push_back(v.weight);
                        }
                    }
                    std::discrete_distribution<size_t> dist(ws.begin(), ws.end());
                    pick = band[dist(rng_)];
                }
            }
            best.action = pick->action;
            // Audit flag: did the calibrated mix deviate from the visit-best row?
            readout_.mixedPick = top != pick;
            searchStage = readout_.mixedPick ? Stage::MctsMix : Stage::Mcts;
            // Map [0,1] win-prob back onto the eval scale (200 pts ~ certain).
            const double avg = pick->weight > 0 ? pick->scoreSum / pick->weight : 0.5;
            best.value = search::probToEval(gates_.rootCentre * rootEval, avg);
            // Best non-switch entry for the anti-churn tiebreak below.
            const Agg* bestMovePick = nullptr;
            for (const auto& [k, v] : agg) {
                if (v.action.kind == search::Action::Switch) continue;
                if (!bestMovePick || v.weight > bestMovePick->weight) bestMovePick = &v;
            }
            if (bestMovePick) {
                best.hasBestMove = true;
                best.bestMove = bestMovePick->action;
                const double mAvg =
                    bestMovePick->weight > 0 ? bestMovePick->scoreSum / bestMovePick->weight : 0.5;
                best.bestMoveValue = search::probToEval(gates_.rootCentre * rootEval, mAvg);
            }
        }
    }
    readout_.v = best.value;
    readout_.d = best.value - rootEval;
    readout_.pwin = contextPWin(req, state, best.value);
    readout_.stage = searchStage;
    readout_.chosenKey = actionKey(best.action);
    const std::string decisionTag =
        endgameDecided ? "endgame solve" : (readout_.mixedPick ? "search mix" : "search");
    std::string fallbackReason = "search empty";
    if (best.action.kind == search::Action::Switch) {
        // Anti-churn tiebreak: a repeat switch (turnsSinceSwitch_ <= 1) is
        // still allowed when the search rates it clearly above the best move
        // row — a calibrated P(win) improvement of more than 0.04 (the old
        // raw-value margin was > 40 points) — or when staying in is lethal;
        // the old blanket veto blocked 18% of chosen switches and fed mons in
        // 2 audited losses. A detected no-progress loop also unblocks it: the
        // loop IS the churn.
        const bool clearEdge =
            best.hasBestMove &&
            contextPWin(req, state, best.value) - contextPWin(req, state, best.bestMoveValue) >
                0.04;
        const bool stayingLethal = threat.maxPercent >= ourHp;
        // Never voluntarily withdraw the ONLY mon whose best attack covers
        // >=90% of a live enemy win-condition's HP — unless staying is lethal
        // (losing the answer to a KO helps nobody).
        bool withdrawBlocked = false;
        if (gates_.withdrawBlock && !stayingLethal &&
            bestAttackFrom(*activeSlot, *opp, state, &req) >= 0.9 * oppHp &&
            sweepCostsPWin(*opp, req, state, rootEval)) {
            bool otherAnswer = false;
            for (const auto& slot : req.team) {
                if (slot.active || slot.fainted()) continue;
                if (bestAttackFrom(slot, *opp, state) >= 0.9 * oppHp) otherAnswer = true;
            }
            if (!otherAnswer) withdrawBlocked = true;
        }
        if (!req.trapped && !withdrawBlocked &&
            (!gates_.antiChurn || turnsSinceSwitch_ > 1 || clearEdge || stayingLethal ||
             noProgress)) {
            turnsSinceSwitch_ = 0;
            // A search-chosen switch into a mon that dies on arrival is a
            // sack: it counts against the per-enemy cap exactly like a
            // pickSwitch sack (the cap used to see only forced-switch feeds).
            if (std::find(doomedIdx.begin(), doomedIdx.end(), best.action.switchTo) !=
                doomedIdx.end()) {
                ++sacksAgainst_[util::toId(opp->species)];
            }
            readout_.reason = decisionTag +
                              " switch v=" + std::to_string(static_cast<int>(best.value)) +
                              " d=" + std::to_string(static_cast<int>(best.value - rootEval));
            // The switch may be refused (server hint; S15): the log explains
            // the "[Unavailable choice]" re-request that follows.
            if (maybeTrappedApplies(req, dex_)) readout_.reason += " maybe-trapped";
            if (best.action.switchTo < req.team.size()) {
                const Threat swThreat = opponentThreat(*opp, req.team[best.action.switchTo], state,
                                                       /*targetSwitchingIn=*/true);
                readout_.threatTypical = swThreat.typicalPercent;
                readout_.threatMax = swThreat.maxPercent;
            }
            return "switch " + std::to_string(best.action.switchTo + 1);
        }
        // Blocked: play the search's best NON-SWITCH row instead of the raw
        // max-damage fallback (they disagree exactly when it matters).
        fallbackReason = req.trapped       ? "switch while trapped"
                         : withdrawBlocked ? "switch would give up the only answer"
                                           : "switch churn";
        if (best.hasBestMove) {
            best.action = best.bestMove;
            best.value = best.bestMoveValue;
            readout_.chosenKey = actionKey(best.action);
            // Every logged number describes the move actually played.
            readout_.v = best.value;
            readout_.d = best.value - rootEval;
            readout_.pwin = contextPWin(req, state, best.value);
        } else {
            best.action = search::Action{};
        }
    }
    if (best.action.kind == search::Action::Move && !best.action.moveId.empty()) {
        const int delta = static_cast<int>(best.value - rootEval);
        fallbackReason = "root move not usable";
        for (const auto& e : evals) {
            if (e.option->id == best.action.moveId) {
                // The search decides tera, then the unified discipline chain
                // (teraDiscipline) rules on the spend: alreadyKO > sweep
                // denial (bypasses gate/status/thresholds) > the calibrated
                // P(win) gate (< 0.10 = nearly lost, or nothing revealed) >
                // status > convertsKO/flipsDefense/breaks2HKO > noBenefit.
                // Each decision records WHICH clause decided it for the log.
                // Sweep denial also FORCES the proposal onto a move row the
                // search left un-tera'd: the audited games with a 4+-kill
                // sweeper ended with tera unspent because no row proposed it.
                bool tera =
                    (best.action.tera || (gates_.teraRewrite && sweepDenial)) && teraAvailable;
                if (tera) readout_.teraProposed = true;
                if (tera && !gates_.teraRewrite) {
                    readout_.teraClause = "search";  // gated off: the search's tera stands
                } else if (tera) {
                    const bool gateBlocked = teraGateBlocks(contextPWin(req, state, best.value),
                                                            state.opponentTeam().size(), lastMon);
                    Combatant teraUs = us;
                    teraUs.teraType = data::typeFromName(req.teraType);
                    const DamageEstimate teraDmg = ourDamage(teraUs, *opp, state, *e.data);
                    tera = teraDiscipline(*e.data, e.damage, teraDmg, oppHp, teraFlipsDefense,
                                          teraBreaks2HKO, sweepDenial, gateBlocked);
                }
                std::string choice = "move " + std::to_string(e.index + 1);
                if (tera) choice += " terastallize";
                readout_.reason = decisionTag +
                                  " v=" + std::to_string(static_cast<int>(best.value)) +
                                  " d=" + std::to_string(delta) + (tera ? " +tera" : "");
                return choice;
            }
        }
    }

    // Fallback: highest expected damage. e.damage was computed from `us`, whose
    // boosts are the live stat stages, so a -2 SpA Draco Meteor already ranks
    // below a neutral Hurricane here.
    const MoveEval* fallback = &evals[0];
    for (const auto& e : evals) {
        if (e.damage.expected() * e.data->accuracyFraction() >
            fallback->damage.expected() * fallback->data->accuracyFraction()) {
            fallback = &e;
        }
    }
    readout_.stage = Stage::Fallback;
    readout_.reason = "fallback (" + fallbackReason + "): best expected damage";
    return withTera(*fallback);
}

}  // namespace bot
