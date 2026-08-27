#include "battle/belief_tracker.h"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <utility>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "data/dex.h"
#include "util/ids.h"

namespace battle {

namespace {

bool hasFromTag(const std::vector<std::string>& args) {
    return protocol::fromTag(args) != nullptr;
}

// "123/263 par" -> 46.77, "0 fnt" -> 0, "100/100" -> 100.
double hpPercentOf(const std::string& cond) {
    if (cond.empty() || cond[0] == '0') return 0;
    const size_t slash = cond.find('/');
    if (slash == std::string::npos) return 0;
    const double cur = std::atof(cond.c_str());
    const double mx = std::atof(cond.c_str() + slash + 1);
    return mx > 0 ? 100.0 * cur / mx : 0;
}

// "p1a: Nick" -> "p1"
std::string sideOf(const std::string& ident) {
    return ident.size() >= 2 && ident[0] == 'p' ? ident.substr(0, 2) : std::string();
}

// "p1a: Nick" -> "Nick"
std::string nickOf(const std::string& ident) {
    const size_t colon = ident.find(": ");
    return colon == std::string::npos ? ident : ident.substr(colon + 2);
}

// Our request slot whose ident ("p1: Nick") names `nick`, or nullptr.
const TeamSlot* slotNamed(const BattleState& state, const std::string& nick) {
    const Request* req = state.latestRequest();
    if (!req || nick.empty()) return nullptr;
    for (const auto& slot : req->team) {
        if (nickOf(slot.ident) == nick) return &slot;
    }
    return nullptr;
}

size_t indexOf(const BattleState& state, const ObservedPokemon* mon) {
    const auto& team = state.opponentTeam();
    return mon >= team.data() && mon < team.data() + team.size()
               ? static_cast<size_t>(mon - team.data())
               : team.size();
}

}  // namespace

calc::Combatant observedCombatant(const ObservedPokemon& p, const Boosts& boosts,
                                  const data::Dex& dex) {
    calc::Combatant c;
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
        c.stats = calc::estimateRandbatsStats(sp->baseStats, c.level);
        c.weightKg = sp->weightkg;
        c.nfe = sp->nfe;
    }
    if (!p.typesOverride.empty()) c.types = data::TypeList(p.typesOverride);
    c.itemGone = p.item.empty() && !p.lastItem.empty();
    if (p.active && p.boosterPoppedThisStay) c.boosterActivated = true;
    if (c.hpPercent < 100) c.disguiseBusted = true;
    c.proteanUsed = !p.typesOverride.empty();
    c.timesAttacked = p.timesAttacked;
    return c;
}

BeliefTrackerBox::BeliefTrackerBox() : p_(std::make_unique<BeliefTracker>()) {}
BeliefTrackerBox::~BeliefTrackerBox() = default;
BeliefTrackerBox::BeliefTrackerBox(const BeliefTrackerBox& o)
    : p_(std::make_unique<BeliefTracker>(*o.p_)) {}
BeliefTrackerBox& BeliefTrackerBox::operator=(const BeliefTrackerBox& o) {
    if (this != &o) *p_ = *o.p_;
    return *this;
}
BeliefTrackerBox::BeliefTrackerBox(BeliefTrackerBox&& o) noexcept
    : p_(std::make_unique<BeliefTracker>(std::move(*o.p_))) {}
BeliefTrackerBox& BeliefTrackerBox::operator=(BeliefTrackerBox&& o) noexcept {
    if (this != &o) *p_ = std::move(*o.p_);
    return *this;
}

BeliefTracker::BeliefTracker() = default;
BeliefTracker::~BeliefTracker() = default;
BeliefTracker::BeliefTracker(const BeliefTracker&) = default;
BeliefTracker& BeliefTracker::operator=(const BeliefTracker&) = default;
BeliefTracker::BeliefTracker(BeliefTracker&&) noexcept = default;
BeliefTracker& BeliefTracker::operator=(BeliefTracker&&) noexcept = default;

const OpponentBelief* BeliefTracker::beliefAt(size_t index) const {
    if (index >= beliefs_.size() || !beliefs_[index].valid()) return nullptr;
    return &beliefs_[index];
}

OpponentBelief* BeliefTracker::ensure(size_t i, const BattleState& state) {
    if (!dex_ || i >= state.opponentTeam().size()) return nullptr;
    const ObservedPokemon& mon = state.opponentTeam()[i];
    if (mon.species.empty()) return nullptr;
    if (beliefs_.size() <= i) beliefs_.resize(i + 1);
    if (beliefs_[i].species() != mon.species) beliefs_[i] = OpponentBelief(mon.species, *dex_);
    return beliefs_[i].valid() ? &beliefs_[i] : nullptr;
}

void BeliefTracker::refresh(const BattleState& state) {
    if (!dex_) return;
    for (size_t i = 0; i < state.opponentTeam().size(); ++i) {
        const ObservedPokemon& mon = state.opponentTeam()[i];
        if (mon.fainted) continue;
        if (OpponentBelief* b = ensure(i, state)) {
            b->onReveal(mon);
            b->onHazards(mon);
        }
    }
}

void BeliefTracker::onRequest(const BattleState& state) {
    if (!dex_) return;
    if (const Request* req = state.latestRequest()) {
        for (const auto& slot : req->team) {
            if (!slot.active) continue;
            ourNick_ = nickOf(slot.ident);
            ourHp_ = slot.maxHp() > 0 ? 100.0 * slot.currentHp() / slot.maxHp() : 100.0;
        }
    }
    refresh(state);
}

void BeliefTracker::resetTurn() {
    movesThisTurn_ = 0;
    turnTainted_ = false;
    firstMoverWasOpp_ = false;
    firstMoveId_.clear();
    ourActedThisTurn_ = ourSwitchedThisTurn_ = false;
}

double BeliefTracker::ourEffectiveSpeed(const BattleState& state) const {
    const TeamSlot* slot = slotNamed(state, ourNick_);
    if (!slot || !state.ourTransformedInto().empty()) return 0;
    calc::Combatant c;
    c.stats.spe = slot->stats.spe;
    c.boosts = state.ourBoosts();
    c.status = data::statusFromName(slot->statusToken());
    c.item = slot->item;
    c.itemGone = slot->item.empty();
    c.ability = slot->ability;
    return calc::effectiveSpeed(c, state.ourConditions().tailwind,
                                data::weatherFromName(state.weather()),
                                data::terrainFromName(state.terrain()));
}

void BeliefTracker::flushDamage(const BattleState& state) {
    if (!pending_.live) return;
    pending_.live = false;
    if (!pending_.sawDamage || pending_.crit) return;
    pending_.obs.hpAfter = pending_.hpNow;
    if (pending_.obs.hpBefore - pending_.obs.hpAfter <= 0.01) return;
    if (pending_.attackerIndex >= beliefs_.size()) return;
    OpponentBelief& b = beliefs_[pending_.attackerIndex];
    if (!b.valid() || !dex_) return;
    // Refresh the hard channels first: onDamage skips hypotheses the reveals
    // already ruled out (it never rescues a contradicted one).
    if (pending_.attackerIndex < state.opponentTeam().size()) {
        b.onReveal(state.opponentTeam()[pending_.attackerIndex]);
    }
    // The screens pointer must be THIS state's: a snapshot copy of the state
    // carries the pending observation but not the original's address.
    pending_.obs.ctx.defenderSide = &state.ourConditions();
    b.onDamage(pending_.obs, *dex_);
    ++damageEvents_;
}

void BeliefTracker::beforeObserve(const protocol::Message& msg, const BattleState& state) {
    if (!dex_) return;
    const auto& args = msg.args;
    const std::string ourSide = state.ourSide();
    const std::string side = args.empty() ? std::string() : sideOf(args[0]);
    const bool ours = !ourSide.empty() && side == ourSide;
    const bool theirs = !ourSide.empty() && !side.empty() && side != ourSide;

    // The pending hit's verdict: our slot's -damage (no [from]: a hazard /
    // item / status tick is not the move), a -crit on us, or anything that
    // proves the move did not land normally.
    if (pending_.live && ours) {
        if (msg.type == "-crit") pending_.crit = true;
        if (msg.type == "-damage" && args.size() > 1 && !hasFromTag(args)) {
            pending_.hpNow = hpPercentOf(args[1]);
            pending_.sawDamage = true;
        }
    }
    if (msg.type == "turn" || msg.type == "-miss" || msg.type == "-immune" || msg.type == "-fail" ||
        msg.type == "move" || msg.type == "switch" || msg.type == "drag" || msg.type == "faint") {
        flushDamage(state);
    }
    if (msg.type == "turn") {
        resetTurn();
        return;
    }
    if (msg.type == "switch" || msg.type == "drag" || msg.type == "replace" || msg.type == "cant") {
        turnTainted_ = true;
        if (ours && msg.type != "cant") ourActedThisTurn_ = ourSwitchedThisTurn_ = true;
    }
    if (msg.type == "move" && args.size() > 1) {
        onMoveLine(msg, state);
        if (ours) ourActedThisTurn_ = true;
    }
    (void)theirs;
}

void BeliefTracker::afterObserve(const protocol::Message& msg, const BattleState& state) {
    if (!dex_) return;
    const auto& args = msg.args;
    const std::string ourSide = state.ourSide();
    if (args.empty() || ourSide.empty() || sideOf(args[0]) != ourSide) {
        if (msg.type == "turn") refresh(state);
        return;
    }
    // Our active's identity and live HP, from the lines the server prints
    // on our slot (absolute "cur/max" for our own side).
    if ((msg.type == "switch" || msg.type == "drag" || msg.type == "replace") && args.size() > 2) {
        ourNick_ = nickOf(args[0]);
        if (msg.type != "replace") ourHp_ = hpPercentOf(args[2]);
    }
    if ((msg.type == "-damage" || msg.type == "-heal" || msg.type == "-sethp") && args.size() > 1 &&
        nickOf(args[0]) == ourNick_) {
        ourHp_ = hpPercentOf(args[1]);
    }
    if (msg.type == "faint" && nickOf(args[0]) == ourNick_) ourHp_ = 0;
}

void BeliefTracker::onMoveLine(const protocol::Message& msg, const BattleState& state) {
    const auto& args = msg.args;
    const std::string ourSide = state.ourSide();
    if (ourSide.empty()) return;
    const std::string side = sideOf(args[0]);
    if (side.empty()) return;
    const bool isOpp = side != ourSide;
    const std::string moveId = util::toId(args[1]);
    const bool called = hasFromTag(args);

    // --- turn order (the manager's observeTurnOrder rules) ---
    ++movesThisTurn_;
    if (movesThisTurn_ == 1) {
        firstMoverWasOpp_ = isOpp;
        firstMoveId_ = moveId;
    } else if (movesThisTurn_ == 2 && !turnTainted_ && firstMoverWasOpp_ != isOpp && !called) {
        turnOrderRead(state, firstMoverWasOpp_, firstMoveId_, moveId);
    }

    // --- damage: their attack into our active ---
    if (!isOpp || args.size() < 3 || called) return;
    if (sideOf(args[2]) != ourSide) return;
    const data::MoveData* md = dex_->move(moveId);
    if (!md || md->category == data::MoveCategory::Status || md->basePower <= 0) return;
    if (md->variableMultihit || md->fixedDamage > 0 || md->damageIsLevel || md->willCrit) return;
    const ObservedPokemon* atk = state.opponentActive();
    if (!atk || atk->species.empty() || !atk->transformedInto.empty()) return;
    const size_t atkIndex = indexOf(state, atk);
    if (!ensure(atkIndex, state)) return;
    const TeamSlot* slot = slotNamed(state, ourNick_);
    if (!slot || slot->fainted() || !state.ourTransformedInto().empty()) return;
    if (state.ourSubstitute()) return;
    // A Disguise / Ice Face still up takes no real damage from the first hit.
    if ((slot->ability == "disguise" || slot->ability == "iceface") && ourHp_ >= 100) return;

    DamageObservation obs;
    obs.move = md;
    obs.attacker = observedCombatant(*atk, state.opponentBoosts(), *dex_);
    calc::Combatant d;
    d.level = slot->level();
    d.species = slot->speciesName();
    d.stats = {slot->maxHp(),   slot->stats.atk, slot->stats.def,
               slot->stats.spa, slot->stats.spd, slot->stats.spe};
    if (const data::Species* s = dex_->species(slot->speciesName())) {
        d.types = s->types;
        d.nfe = s->nfe;
        d.weightKg = s->weightkg;
    }
    if (slot->terastallized) d.teraType = data::typeFromName(slot->teraType);
    d.boosts = state.ourBoosts();
    d.status = data::statusFromName(slot->statusToken());
    d.hpPercent = std::max(1, static_cast<int>(ourHp_));
    d.ability = slot->ability;
    d.item = slot->item;
    d.itemGone = slot->item.empty();
    if (ourHp_ < 100) d.disguiseBusted = true;
    if (!state.ourTypesOverride().empty()) {
        d.types = data::TypeList(state.ourTypesOverride());
        d.proteanUsed = true;
    }
    d.timesAttacked = state.ourTimesAttacked(slot->ident);
    obs.defenders.push_back(d);
    obs.ctx.weather = data::weatherFromName(state.weather());
    obs.ctx.terrain = data::terrainFromName(state.terrain());
    obs.ctx.defenderSide = &state.ourConditions();
    obs.ctx.movesLast = ourActedThisTurn_;
    obs.ctx.defenderSwitchedIn = ourSwitchedThisTurn_;
    int fallen = 0;
    for (const auto& mon : state.opponentTeam()) {
        if (mon.fainted) ++fallen;
    }
    obs.ctx.attackerFallen = fallen;
    obs.hpBefore = ourHp_;
    pending_.live = true;
    pending_.attackerIndex = atkIndex;
    pending_.obs = std::move(obs);
    pending_.hpNow = ourHp_;
    pending_.sawDamage = false;
    pending_.crit = false;
}

void BeliefTracker::turnOrderRead(const BattleState& state, bool theyFirst,
                                  const std::string& firstMove, const std::string& secondMove) {
    if (state.trickRoom()) return;
    const data::MoveData* a = dex_->move(firstMove);
    const data::MoveData* b = dex_->move(secondMove);
    if (!a || !b || a->priority != b->priority) return;
    // Priority the dex numbers do not carry: Prankster (status moves), Gale
    // Wings (Flying), Triage (healing / drain), Grassy Glide under terrain.
    for (const data::MoveData* m : {a, b}) {
        if (m->category == data::MoveCategory::Status || m->type == data::Type::Flying ||
            m->heals || m->drainFraction > 0) {
            return;
        }
    }
    if (state.terrain() == "grassyterrain" &&
        (firstMove == "grassyglide" || secondMove == "grassyglide")) {
        return;
    }
    const ObservedPokemon* opp = state.opponentActive();
    if (!opp || opp->species.empty() || !opp->transformedInto.empty()) return;
    const size_t idx = indexOf(state, opp);
    OpponentBelief* belief = ensure(idx, state);
    if (!belief) return;
    const double spe = ourEffectiveSpeed(state);
    if (spe <= 0) return;
    TurnOrderObservation obs;
    obs.theyMovedFirst = theyFirst;
    obs.ourSpeedMin = obs.ourSpeedMax = spe;
    obs.attacker = observedCombatant(*opp, state.opponentBoosts(), *dex_);
    obs.theirTailwind = state.opponentConditions().tailwind;
    obs.weather = state.weather();
    obs.terrain = state.terrain();
    belief->onReveal(*opp);
    belief->onTurnOrder(obs);
    ++turnOrderEvents_;
}

}  // namespace battle
