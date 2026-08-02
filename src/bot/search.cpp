#include "bot/search.h"

#include <algorithm>
#include <cmath>
#include <random>

namespace bot::search {

namespace {

using battle::calc::DamageContext;
using battle::calc::DamageEstimate;

bool hasType(const std::vector<std::string>& types, const std::string& t) {
    return std::find(types.begin(), types.end(), t) != types.end();
}

// --- poke-engine evaluator weights (see docs/strategy.md) ---
constexpr double kAlive = 30, kHasItem = 10, kHidden = 140;  // hidden = alive+hp+item
constexpr double kSR = 10, kSpikesLayer = 7, kTSpikes = 7, kWeb = 25;
constexpr double kReflect = 20, kLightScreen = 20, kAuroraVeil = 40, kTailwind = 7;
const double kBoostCurve[7] = {0, 1.0, 2.0, 2.5, 3.0, 3.15, 3.3};

double boostValue(int stage, double weight) {
    const double curve = kBoostCurve[std::min(std::abs(stage), 6)];
    return (stage >= 0 ? 1 : -1) * weight * curve;
}

double statusValue(const SimMon& m) {
    const std::string& st = m.c.status;
    if (st.empty()) return 0;
    const std::string& a = m.c.ability;
    if (st == "frz") return -40;
    if (st == "tox" || st == "psn") {
        if (a == "poisonheal") return 15;  // status abusers WANT their status
        if (a == "guts" || a == "marvelscale" || a == "quickfeet" || a == "toxicboost" ||
            a == "magicguard") {
            return 10;
        }
        return st == "tox" ? -30 : -10;
    }
    if (st == "slp" || st == "par") return -25;
    if (st == "brn") {
        if (a == "guts" || a == "marvelscale" || a == "quickfeet") return 50;
        return m.c.stats.atk >= m.c.stats.spa ? -25 : -12;
    }
    return 0;
}

// SR entry damage as % of max HP; also used by applySwitch so the search's
// switch costs agree with the evaluator.
double stealthRockDamage(const SimMon& m, const data::Dex& dex) {
    if (m.c.item == "heavydutyboots" || m.c.ability == "magicguard") return 0;
    return 12.5 * dex.effectiveness("Rock", m.c.types);
}

bool isGrounded(const SimMon& m) {
    return !hasType(m.c.types, "Flying") && m.c.ability != "levitate" &&
           m.c.item != "airballoon";
}

double sideScore(const SimSide& side, const data::Dex& dex) {
    double score = 0;
    for (size_t i = 0; i < side.mons.size(); ++i) {
        const SimMon& m = side.mons[i];
        if (m.fainted()) continue;

        double monScore = m.c.hpPercent;
        if (!m.c.item.empty()) monScore += kHasItem;
        monScore += statusValue(m);

        // Hazard exposure per living mon.
        if (m.c.item != "heavydutyboots" && m.c.ability != "magicguard") {
            if (side.cond.stealthRock) {
                monScore -= kSR * std::min(4.0, dex.effectiveness("Rock", m.c.types) * 2);
            }
            if (isGrounded(m)) {
                monScore -= kSpikesLayer * side.cond.spikes;
                monScore -= kTSpikes * side.cond.toxicSpikes;
                if (side.cond.stickyWeb) monScore -= kWeb;
            }
        }

        // Clamp before adding kAlive: a badly-statused low-HP mon must never
        // score negative, or the search would prefer NOT finishing it off.
        score += kAlive + std::max(0.0, monScore);

        if (i == side.active) {
            const auto& b = m.c.boosts;
            score += boostValue(b.atk, 30) + boostValue(b.spa, 30) + boostValue(b.spe, 30) +
                     boostValue(b.def, 15) + boostValue(b.spd, 15);
            if (m.substitute) score += 40;
            if (m.leechSeed) score -= 30;
            if (m.confused) score -= 20;
        }
    }
    if (side.cond.reflect) score += kReflect;
    if (side.cond.lightScreen) score += kLightScreen;
    if (side.cond.auroraVeil) score += kAuroraVeil;
    if (side.cond.tailwind) score += kTailwind;
    if (side.teraUsed) score -= 75;  // poke-engine USED_TERA: tera is a resource
    score += side.hiddenCount * kHidden;
    return score;
}

bool statusImmune(const SimMon& target, const std::string& st) {
    const std::vector<std::string> types =
        target.c.teraType.empty() ? target.c.types
                                  : std::vector<std::string>{target.c.teraType};
    if ((st == "psn" || st == "tox") &&
        (hasType(types, "Poison") || hasType(types, "Steel"))) {
        return true;
    }
    if (st == "brn" && hasType(types, "Fire")) return true;
    if (st == "par" && hasType(types, "Electric")) return true;
    return false;
}

int clampStage(int v) {
    return std::clamp(v, -6, 6);
}

// Apply one side's move to the state. Returns true if the defender fainted.
bool applyMove(SimSide& atkSide, SimSide& defSide, const std::string& moveId,
               const std::string& weather, const std::string& terrain, const data::Dex& dex,
               bool defenderSwitchedIn = false) {
    SimMon& attacker = atkSide.mons[atkSide.active];
    SimMon& defender = defSide.mons[defSide.active];
    const data::MoveData* move = dex.move(moveId);
    if (!move || attacker.fainted() || defender.fainted()) return false;
    attacker.lastMove = moveId;

    // Confusion as expected value (no RNG): 33% of turns are a 40-BP typeless
    // self-hit with the user's own (boosted) Atk into its own Def.
    if (attacker.confused) {
        const double atk =
            attacker.c.stats.atk * battle::calc::boostMultiplier(attacker.c.boosts.atk);
        const double def = std::max(
            1.0, attacker.c.stats.def * battle::calc::boostMultiplier(attacker.c.boosts.def));
        const double selfHit =
            std::floor(std::floor(std::floor(2.0 * attacker.c.level / 5.0 + 2.0) * 40.0 *
                                  atk / def) /
                       50.0) +
            2.0;
        attacker.c.hpPercent -=
            static_cast<int>(0.33 * selfHit * 100.0 / std::max(1, attacker.c.stats.hp));
        if (attacker.fainted()) return false;
    }

    if (move->category == data::MoveCategory::Status) {
        // Self boosts.
        auto& b = attacker.c.boosts;
        b.atk = clampStage(b.atk + move->selfBoostAtk);
        b.spa = clampStage(b.spa + move->selfBoostSpa);
        b.def = clampStage(b.def + move->selfBoostDef);
        b.spd = clampStage(b.spd + move->selfBoostSpd);
        b.spe = clampStage(b.spe + move->selfBoostSpe);
        // Healing.
        if (move->heals) attacker.c.hpPercent = std::min(100, attacker.c.hpPercent + 50);
        // Status infliction (accuracy-scaled would be probabilistic; apply if likely).
        if (!move->inflictsStatus.empty() && defender.c.status.empty() &&
            !statusImmune(defender, move->inflictsStatus) && move->accuracyFraction() >= 0.7) {
            defender.c.status = move->inflictsStatus;
        }
        // Hazards / removal / screens / key volatiles.
        const std::string& id = moveId;
        if (id == "substitute" && !attacker.substitute && attacker.c.hpPercent > 25) {
            attacker.substitute = true;
            attacker.c.hpPercent -= 25;
        } else if (id == "leechseed" && !hasType(defender.c.types, "Grass")) {
            defender.leechSeed = true;
        }
        if (id == "stealthrock") defSide.cond.stealthRock = true;
        else if (id == "spikes") defSide.cond.spikes = std::min(defSide.cond.spikes + 1, 3);
        else if (id == "toxicspikes") {
            defSide.cond.toxicSpikes = std::min(defSide.cond.toxicSpikes + 1, 2);
        } else if (id == "stickyweb") defSide.cond.stickyWeb = true;
        else if (id == "rapidspin" || id == "defog") {
            atkSide.cond.stealthRock = false;
            atkSide.cond.spikes = atkSide.cond.toxicSpikes = 0;
            atkSide.cond.stickyWeb = false;
            if (id == "defog") {
                defSide.cond.stealthRock = false;
                defSide.cond.spikes = defSide.cond.toxicSpikes = 0;
                defSide.cond.stickyWeb = false;
            }
        } else if (id == "reflect") atkSide.cond.reflect = true;
        else if (id == "lightscreen") atkSide.cond.lightScreen = true;
        else if (id == "auroraveil") atkSide.cond.auroraVeil = true;
        else if (id == "tailwind") atkSide.cond.tailwind = true;
        return false;
    }

    DamageContext ctx;
    ctx.weather = weather;
    ctx.terrain = terrain;
    ctx.defenderSide = &defSide.cond;
    ctx.defenderSwitchedIn = defenderSwitchedIn;  // Stakeout doubling
    const DamageEstimate est =
        battle::calc::estimateDamage(attacker.c, defender.c, *move, dex, ctx);
    double dealt = est.expected() * move->accuracyFraction();
    if (attacker.confused) dealt *= 0.67;  // the self-hit chance above
    defender.c.hpPercent = static_cast<int>(defender.c.hpPercent - dealt);

    // Recoil/drain are fractions of damage dealt in real HP; convert across HP pools.
    const double hpRatio =
        defender.c.stats.hp > 0 && attacker.c.stats.hp > 0
            ? static_cast<double>(defender.c.stats.hp) / attacker.c.stats.hp
            : 1.0;
    if (move->recoilFraction > 0) {
        attacker.c.hpPercent =
            static_cast<int>(attacker.c.hpPercent - dealt * move->recoilFraction * hpRatio);
    }
    if (move->drainFraction > 0) {
        attacker.c.hpPercent = std::min(
            100,
            static_cast<int>(attacker.c.hpPercent + dealt * move->drainFraction * hpRatio));
    }
    // Contact punishment (Rocky Helmet 1/6, Rough Skin / Iron Barbs 1/8).
    if (move->makesContact && !attacker.fainted()) {
        if (defender.c.item == "rockyhelmet") attacker.c.hpPercent -= 16;
        if (defender.c.ability == "roughskin" || defender.c.ability == "ironbarbs") {
            attacker.c.hpPercent -= 12;
        }
    }
    // High-probability secondary statuses stick in the simulation.
    if (!move->secondaryStatus.empty() && move->secondaryChance >= 0.5 &&
        defender.c.status.empty() && !statusImmune(defender, move->secondaryStatus)) {
        defender.c.status = move->secondaryStatus;
    }
    return defender.fainted();
}

// Greedy replacement after a faint: best expected damage into their active.
void replaceFainted(SimSide& side, const SimSide& other, const std::string& weather, const std::string& terrain,
                    const data::Dex& dex) {
    if (!side.mons[side.active].fainted()) return;
    double best = -1;
    size_t bestIdx = side.active;
    for (size_t i = 0; i < side.mons.size(); ++i) {
        if (i == side.active || side.mons[i].fainted()) continue;
        double score = 0;
        const SimMon& oppActive = other.mons[other.active];
        for (const auto& mId : side.mons[i].moves) {
            if (const data::MoveData* m = dex.move(mId)) {
                DamageContext ctx;
                ctx.weather = weather;
    ctx.terrain = terrain;
                score = std::max(score,
                                 battle::calc::estimateDamage(side.mons[i].c, oppActive.c,
                                                              *m, dex, ctx)
                                     .expected());
            }
        }
        if (score > best) {
            best = score;
            bestIdx = i;
        }
    }
    if (bestIdx != side.active) {
        side.active = bestIdx;
        side.mons[side.active].c.boosts.reset();
    }
}

void endOfTurn(SimSide& side) {
    SimMon& m = side.mons[side.active];
    if (m.fainted()) return;
    if (m.c.status == "brn" || m.c.status == "psn") m.c.hpPercent -= 6;
    if (m.c.status == "tox") m.c.hpPercent -= 10;  // averaged ramp
    if (m.leechSeed) m.c.hpPercent -= 12;          // (drain to the other side ignored)
    if (m.c.item == "leftovers" || m.c.item == "blacksludge") {
        m.c.hpPercent = std::min(100, m.c.hpPercent + 6);
    }
}

double actionPriority(const SimSide& side, const Action& a, const data::Dex& dex) {
    if (a.kind == Action::Switch) return 100;  // switches resolve before moves
    const data::MoveData* m = dex.move(a.moveId);
    return m ? m->priority : 0;
}

void applySwitch(SimSide& side, SimSide& otherSide, const Action& a, const data::Dex& dex) {
    if (a.kind != Action::Switch || a.switchTo >= side.mons.size()) return;
    if (side.mons[a.switchTo].fainted()) return;
    SimMon& out = side.mons[side.active];
    out.substitute = out.leechSeed = out.confused = out.encored = false;  // volatiles end
    out.lastMove.clear();
    if (out.c.ability == "regenerator" && !out.fainted()) {
        out.c.hpPercent = std::min(100, out.c.hpPercent + 33);
    }
    side.active = a.switchTo;
    side.mons[side.active].c.boosts.reset();
    // Entry hazards chip the incoming mon — same math as the evaluator.
    SimMon& m = side.mons[side.active];
    if (side.cond.stealthRock) {
        m.c.hpPercent -= static_cast<int>(stealthRockDamage(m, dex));
    }
    if (m.c.item != "heavydutyboots" && m.c.ability != "magicguard" && isGrounded(m) &&
        side.cond.spikes > 0) {
        m.c.hpPercent -= side.cond.spikes == 1 ? 12 : side.cond.spikes == 2 ? 16 : 25;
    }
    // Toxic Spikes: a grounded Poison-type absorbs the layers; other grounded
    // non-Steel mons without Boots are poisoned (badly at 2 layers).
    if (side.cond.toxicSpikes > 0 && isGrounded(m)) {
        if (hasType(m.c.types, "Poison")) {
            side.cond.toxicSpikes = 0;
        } else if (!hasType(m.c.types, "Steel") && m.c.item != "heavydutyboots" &&
                   m.c.status.empty()) {
            m.c.status = side.cond.toxicSpikes >= 2 ? "tox" : "psn";
        }
    }
    // Intimidate greets the opposing active.
    if (m.c.ability == "intimidate" && !m.fainted()) {
        SimMon& opp = otherSide.mons[otherSide.active];
        if (!opp.fainted() && opp.c.ability != "unaware") {
            opp.c.boosts.atk = std::max(-6, opp.c.boosts.atk - 1);
        }
    }
}

std::vector<Action> legalActions(const SimSide& side, bool allowSwitch,
                                 const data::Dex& dex) {
    std::vector<Action> actions;
    const SimMon& active = side.mons[side.active];
    if (!active.fainted()) {
        for (const auto& mId : active.moves) {
            actions.push_back({Action::Move, mId, 0, false});
            // Terastallizing is a search action: only worthwhile alongside a
            // damaging move (defensive tera emerges from opponent-threat rows).
            if (side.teraAvailable && !side.teraUsed &&
                !active.pendingTeraType.empty()) {
                const data::MoveData* m = dex.move(mId);
                if (m && m->basePower > 0) actions.push_back({Action::Move, mId, 0, true});
            }
        }
    }
    if (allowSwitch) {
        for (size_t i = 0; i < side.mons.size(); ++i) {
            if (i != side.active && !side.mons[i].fainted() &&
                !side.mons[i].rootSwitchVeto) {
                actions.push_back({Action::Switch, "", i, false});
            }
        }
    }
    return actions;
}

// Quick 1-turn heuristic for pruning deeper plies.
double quickScore(const SimState& s, const Action& a, bool ours, const data::Dex& dex) {
    const SimSide& atk = ours ? s.us : s.them;
    const SimSide& def = ours ? s.them : s.us;
    if (a.kind == Action::Switch) return 20;  // keep switches competitive but not dominant
    const data::MoveData* m = dex.move(a.moveId);
    if (!m) return 0;
    if (m->category == data::MoveCategory::Status) return 25;
    DamageContext ctx;
    ctx.weather = s.weather;
    ctx.terrain = s.terrain;
    return battle::calc::estimateDamage(atk.mons[atk.active].c, def.mons[def.active].c, *m,
                                        dex, ctx)
        .expected();
}

void pruneActions(std::vector<Action>& actions, const SimState& s, bool ours, size_t keep,
                  const data::Dex& dex) {
    if (actions.size() <= keep) return;
    std::stable_sort(actions.begin(), actions.end(), [&](const Action& a, const Action& b) {
        return quickScore(s, a, ours, dex) > quickScore(s, b, ours, dex);
    });
    actions.resize(keep);
}

double searchValue(const SimState& s, const data::Dex& dex, int depth);

// A move that provably does nothing from this position (Glare on a paralyzed
// target, hazards already up, healing at full...). These pollute the search:
// under maximin their worst case often equals a real move's, so they must be
// filtered out, not out-scored.
bool uselessMove(const SimState& s, bool ours, const std::string& moveId,
                 const data::Dex& dex) {
    const data::MoveData* m = dex.move(moveId);
    if (!m) return false;
    const SimSide& atkSide = ours ? s.us : s.them;
    const SimSide& defSide = ours ? s.them : s.us;
    const SimMon& user = atkSide.mons[atkSide.active];
    const SimMon& target = defSide.mons[defSide.active];

    // Damaging move that provably does ZERO into the current target (type or
    // revealed-ability immunity): hard-veto. Observed: EQ into a Levitate
    // Weezing ten turns straight because all-lines-lost noise let it win UCB.
    if (m->category != data::MoveCategory::Status) {
        battle::calc::DamageContext ctx;
        ctx.weather = s.weather;
        ctx.terrain = s.terrain;
        return battle::calc::estimateDamage(user.c, target.c, *m, dex, ctx).maxDamage == 0;
    }

    // What incoming damage does the user face this turn? Setup and recovery
    // while losing the race were clicked ~10 times across the audited games.
    double incoming = 0;
    for (const auto& mid : target.moves) {
        if (const data::MoveData* tm = dex.move(mid)) {
            battle::calc::DamageContext ctx;
            ctx.weather = s.weather;
            ctx.terrain = s.terrain;
            incoming = std::max(
                incoming,
                battle::calc::estimateDamage(target.c, user.c, *tm, dex, ctx).maxPercent);
        }
    }

    if (m->heals) {
        if (user.c.hpPercent >= 100 || incoming >= user.c.hpPercent + 45) return true;
        // Rest's 2-turn self-sleep is a free setup window: never click it while
        // a healthy opponent may carry a boosting move (audit: Rest as a Swords
        // Dance Sawsbuck entered let it reach +6 and sweep four mons).
        if (moveId == "rest" && target.c.hpPercent > 50) {
            if (target.setupThreat) return true;
            for (const auto& mid : target.moves) {
                const data::MoveData* tm = dex.move(mid);
                if (tm && tm->selfBoostSum > 0) return true;
            }
        }
        return false;
    }
    // Near-death boosting is still a losing race (Shiftry SD'd into a ~92% hit).
    if (m->selfBoostSum > 0 && incoming >= 0.85 * user.c.hpPercent) return true;
    if (!m->inflictsStatus.empty()) {
        // A known Lum Berry cures anything the same turn; Chesto wakes sleep.
        if (target.c.item == "lumberry") return true;
        if (target.c.item == "chestoberry" && m->inflictsStatus == "slp") return true;
        return !target.c.status.empty() || statusImmune(target, m->inflictsStatus);
    }
    if (m->selfBoostSum > 0) {
        // Offensive boosts are wasted against an Unaware wall.
        if (target.c.ability == "unaware" &&
            (m->selfBoostAtk > 0 || m->selfBoostSpa > 0) && m->selfBoostSpe <= 0) {
            return true;
        }
        const auto& b = user.c.boosts;
        const bool maxed = (m->selfBoostAtk <= 0 || b.atk >= 6) &&
                           (m->selfBoostSpa <= 0 || b.spa >= 6) &&
                           (m->selfBoostDef <= 0 || b.def >= 6) &&
                           (m->selfBoostSpd <= 0 || b.spd >= 6) &&
                           (m->selfBoostSpe <= 0 || b.spe >= 6);
        return maxed;
    }
    if (moveId == "encore") {
        // Locking a mon INTO its setup/status move helps it (audit: Encored a
        // +3 Comfey's Calm Mind); re-Encore and no-last-move are guaranteed fails.
        if (target.encored || target.lastMove.empty()) return true;
        if (const data::MoveData* lm = dex.move(target.lastMove)) {
            if (lm->category == data::MoveCategory::Status || lm->selfBoostSum > 0) {
                return true;
            }
        }
        return false;
    }
    if (moveId == "stealthrock") return defSide.cond.stealthRock;
    if (moveId == "spikes") return defSide.cond.spikes >= 3;
    if (moveId == "toxicspikes") return defSide.cond.toxicSpikes >= 2;
    if (moveId == "stickyweb") return defSide.cond.stickyWeb;
    if (moveId == "substitute") return user.substitute || user.c.hpPercent <= 25;
    if (moveId == "leechseed") return target.leechSeed || hasType(target.c.types, "Grass");
    if (moveId == "reflect") return atkSide.cond.reflect;
    if (moveId == "lightscreen") return atkSide.cond.lightScreen;
    if (moveId == "auroraveil") return atkSide.cond.auroraVeil;
    if (moveId == "tailwind") return atkSide.cond.tailwind;
    if (moveId == "rapidspin" || moveId == "defog") {
        const auto& c = atkSide.cond;
        return !(c.stealthRock || c.spikes > 0 || c.toxicSpikes > 0 || c.stickyWeb);
    }
    return false;
}

void dropUselessMoves(std::vector<Action>& actions, const SimState& s, bool ours,
                      const data::Dex& dex) {
    std::vector<Action> kept;
    for (const auto& a : actions) {
        if (a.kind == Action::Move && uselessMove(s, ours, a.moveId, dex)) continue;
        kept.push_back(a);
    }
    if (!kept.empty()) actions = std::move(kept);
}

// Maximin over the action matrix at this depth. At the root, instead of a
// deterministic argmax, sample among near-best rows (foul-play's band) so the
// policy can't be read and exploited by repeat opponents.
SearchResult maximin(const SimState& s, const data::Dex& dex, int depth, bool root) {
    std::vector<Action> ours = legalActions(s.us, true, dex);
    std::vector<Action> theirs = legalActions(s.them, true, dex);
    SearchResult result;
    if (ours.empty()) return result;
    dropUselessMoves(ours, s, true, dex);
    dropUselessMoves(theirs, s, false, dex);
    if (theirs.empty()) theirs.push_back({Action::Move, "", 0, false});

    if (depth > 1) {
        pruneActions(ours, s, true, root ? 10 : 6, dex);
        // NEVER prune the opponent's moves at the root: a coverage move that
        // only punishes our switch-in (Shadow Ball vs our benched Psychic-type)
        // scores low against our CURRENT active and would vanish from the
        // matrix — exactly the blind spot that loses games.
        if (!root) pruneActions(theirs, s, false, 5, dex);
    }

    if (!root) {
        double bestWorst = -1e18;
        for (const auto& a : ours) {
            double worst = 1e18;
            for (const auto& b : theirs) {
                const SimState next = simulateTurn(s, a, b, dex);
                const double v =
                    depth <= 1 ? evaluate(next, dex) : searchValue(next, dex, depth - 1);
                worst = std::min(worst, v);
                if (worst < bestWorst) break;  // alpha cut: row already dominated
            }
            if (worst > bestWorst) {
                bestWorst = worst;
                result.action = a;
                result.value = worst;
            }
        }
        return result;
    }

    // Root: full matrix, then drop "guaranteed" opponent columns — columns the
    // opponent controls regardless of our action (spread ~ 0). Without this,
    // one unavoidable bad outcome flattens every row's worst case and the
    // decision degenerates into arbitrary play (research: pick_safest filter).
    std::vector<std::vector<double>> matrix(ours.size(),
                                            std::vector<double>(theirs.size()));
    for (size_t i = 0; i < ours.size(); ++i) {
        for (size_t j = 0; j < theirs.size(); ++j) {
            const SimState next = simulateTurn(s, ours[i], theirs[j], dex);
            matrix[i][j] =
                depth <= 1 ? evaluate(next, dex) : searchValue(next, dex, depth - 1);
        }
    }
    std::vector<size_t> cols;
    for (size_t j = 0; j < theirs.size(); ++j) {
        double lo = 1e18, hi = -1e18;
        for (size_t i = 0; i < ours.size(); ++i) {
            lo = std::min(lo, matrix[i][j]);
            hi = std::max(hi, matrix[i][j]);
        }
        if (hi - lo > 15.0) cols.push_back(j);  // we can influence this outcome
    }
    if (cols.empty()) {
        for (size_t j = 0; j < theirs.size(); ++j) cols.push_back(j);
    }

    std::vector<double> rowValues(ours.size());
    double bestWorst = -1e18;
    for (size_t i = 0; i < ours.size(); ++i) {
        double worst = 1e18;
        for (size_t j : cols) worst = std::min(worst, matrix[i][j]);
        rowValues[i] = worst;
        if (worst > bestWorst) {
            bestWorst = worst;
            result.action = ours[i];
            result.value = worst;
        }
    }

    // Narrow anti-exploitation band: near-ties only (8 points), sharply weighted.
    static thread_local std::mt19937 rng{std::random_device{}()};
    std::vector<size_t> band;
    std::vector<double> weights;
    for (size_t i = 0; i < ours.size(); ++i) {
        if (rowValues[i] >= bestWorst - 8.0) {
            band.push_back(i);
            const double d = bestWorst - rowValues[i];
            weights.push_back(1.0 / (1.0 + d));  // best ~5x more likely than -8
        }
    }
    if (band.size() > 1) {
        std::discrete_distribution<size_t> dist(weights.begin(), weights.end());
        const size_t pick = band[dist(rng)];
        result.action = ours[pick];
        result.value = rowValues[pick];
    }
    return result;
}

double searchValue(const SimState& s, const data::Dex& dex, int depth) {
    // Terminal: someone is out of mons. Deeper remaining depth = sooner = better
    // (or worse) — the search prefers faster wins and slower losses.
    const auto alive = [](const SimSide& side) {
        for (const auto& m : side.mons) {
            if (!m.fainted()) return true;
        }
        return false;
    };
    // Capped at +-2500 (not +-10000): simulated "wins" rest on predicted sets
    // and expected rolls, so saturation just destroys move discrimination
    // (a claimed forced win preceded 5 real losses last session).
    if (!alive(s.us)) return -2500 - 25.0 * depth + evaluate(s, dex);
    if (!alive(s.them) && s.them.hiddenCount == 0) {
        return 2500 + 25.0 * depth + evaluate(s, dex);
    }
    return maximin(s, dex, depth, false).value;
}

}  // namespace

double evaluate(const SimState& s, const data::Dex& dex) {
    double score = sideScore(s.us, dex) - sideScore(s.them, dex);
    // Fear boosted opposing sweepers well beyond the symmetric boost value:
    // 3/5 losses last session came from unpriced boost chains (incl. Iron
    // Defense feeding Body Press, which the old atk/spa-only term missed).
    const auto& oppActive = s.them.mons[s.them.active];
    if (!oppActive.fainted()) {
        int offStages = std::max(oppActive.c.boosts.atk, oppActive.c.boosts.spa);
        // Body Press turns Def stages offensive. The threat flag comes from the
        // role-narrowed possible-move UNION: in MCTS each world holds a concrete
        // sampled 4-move set, so checking moves alone missed it half the time.
        bool bodyPress = oppActive.bodyPressThreat;
        for (const auto& mid : oppActive.moves) {
            if (mid == "bodypress") bodyPress = true;
        }
        if (bodyPress) offStages = std::max(offStages, oppActive.c.boosts.def);
        // Speed boosts turn a breaker into a sweeper: count them halfway.
        offStages += std::max(0, oppActive.c.boosts.spe) / 2;
        if (offStages >= 2) score -= std::min(400.0, 70.0 * (offStages - 1));
    }
    // High-ladder tera discipline: "the first one to tera often loses" — being
    // the only side to have spent tera is worth a bit extra beyond USED_TERA.
    if (s.us.teraUsed && !s.them.teraUsed) score -= 15;
    if (s.them.teraUsed && !s.us.teraUsed) score += 15;
    return score;
}

SimState simulateTurn(const SimState& s, const Action& ours, const Action& theirs,
                      const data::Dex& dex) {
    SimState next = s;

    applySwitch(next.us, next.them, ours, dex);
    applySwitch(next.them, next.us, theirs, dex);

    // Terastallization happens at turn start, before moves resolve.
    auto applyTera = [](SimSide& side, const Action& a) {
        if (a.kind == Action::Move && a.tera && side.teraAvailable && !side.teraUsed) {
            SimMon& m = side.mons[side.active];
            if (!m.pendingTeraType.empty()) {
                m.c.teraType = m.pendingTeraType;
                side.teraUsed = true;
                side.teraAvailable = false;
            }
        }
    };
    applyTera(next.us, ours);
    applyTera(next.them, theirs);

    struct Turn {
        bool us;
        const Action* action;
        double priority;
        double speed;
    };
    const double ourSpe = battle::calc::effectiveSpeed(next.us.mons[next.us.active].c,
                                                       next.us.cond.tailwind, next.weather);
    const double theirSpe = battle::calc::effectiveSpeed(
        next.them.mons[next.them.active].c, next.them.cond.tailwind, next.weather);
    std::vector<Turn> order{{true, &ours, actionPriority(next.us, ours, dex), ourSpe},
                            {false, &theirs, actionPriority(next.them, theirs, dex), theirSpe}};
    std::stable_sort(order.begin(), order.end(), [](const Turn& a, const Turn& b) {
        if (a.priority != b.priority) return a.priority > b.priority;
        return a.speed > b.speed;
    });

    for (const auto& turn : order) {
        if (turn.action->kind != Action::Move || turn.action->moveId.empty()) continue;
        SimSide& atk = turn.us ? next.us : next.them;
        SimSide& def = turn.us ? next.them : next.us;
        if (atk.mons[atk.active].fainted()) continue;  // died before moving: move cancelled
        // Sucker Punch only works if the target chose a damaging move.
        const Action* defAct = turn.us ? &theirs : &ours;
        if (turn.action->moveId == "suckerpunch") {
            const data::MoveData* dm =
                defAct->kind == Action::Move ? dex.move(defAct->moveId) : nullptr;
            if (!dm || dm->category == data::MoveCategory::Status) continue;  // fails
        }
        applyMove(atk, def, turn.action->moveId, next.weather, next.terrain, dex,
                  /*defenderSwitchedIn=*/defAct->kind == Action::Switch);
        // Replacements happen at end of turn (replaceFainted below), so a
        // KO'd side's queued move stays cancelled.
    }

    endOfTurn(next.us);
    endOfTurn(next.them);
    replaceFainted(next.us, next.them, next.weather, next.terrain, dex);
    replaceFainted(next.them, next.us, next.weather, next.terrain, dex);
    return next;
}

SearchResult bestAction(const SimState& s, const data::Dex& dex, int depth) {
    return maximin(s, dex, std::max(1, depth), true);
}

std::vector<Action> legalActionsFor(const SimSide& side, bool allowSwitch,
                                    const data::Dex& dex) {
    return legalActions(side, allowSwitch, dex);
}

void filterUselessMoves(std::vector<Action>& actions, const SimState& s, bool ours,
                        const data::Dex& dex) {
    dropUselessMoves(actions, s, ours, dex);
}

}  // namespace bot::search
