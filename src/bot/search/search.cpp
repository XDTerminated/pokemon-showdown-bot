#include "bot/search/search.h"

#include <algorithm>
#include <cmath>
#include <random>

#include "bot/search/learned_eval.h"
#include "bot/search/value_net.h"
#include "bot/search/search_internal.h"

namespace bot::search {

namespace {

using battle::calc::DamageContext;
using battle::calc::DamageEstimate;

// --- poke-engine evaluator weights (see docs/internal/archive/strategy.md) ---
constexpr double kAlive = 30, kHasItem = 10;
constexpr double kHidden = EvalScale::kHidden;  // hidden = alive+hp+item
constexpr double kSR = 10, kSpikesLayer = 7, kTSpikes = 7, kWeb = 25;
constexpr double kReflect = 20, kLightScreen = 20, kAuroraVeil = 40, kTailwind = 7;
constexpr double kBoostCurve[7] = {0, 1.0, 2.0, 2.5, 3.0, 3.15, 3.3};

double boostValue(int stage, double weight) {
    const double curve = kBoostCurve[std::min(std::abs(stage), 6)];
    return (stage >= 0 ? 1 : -1) * weight * curve;
}

double statusValue(const SimMon& m) {
    const data::Status st = m.c.status;
    if (st == data::Status::None) return 0;
    const data::AbilityId a = m.c.ability;
    if (st == data::Status::Frz) return -40;
    if (st == data::Status::Tox || st == data::Status::Psn) {
        if (a == "poisonheal") return 15;  // status abusers WANT their status
        if (a == "guts" || a == "marvelscale" || a == "quickfeet" || a == "toxicboost" ||
            a == "magicguard") {
            return 10;
        }
        return st == data::Status::Tox ? -30 : -10;
    }
    if (st == data::Status::Slp || st == data::Status::Par) return -25;
    if (st == data::Status::Brn) {
        if (a == "guts" || a == "marvelscale" || a == "quickfeet") return 50;
        return m.c.stats.atk >= m.c.stats.spa ? -25 : -12;
    }
    return 0;
}

double sideScore(const SimSide& side, const data::Dex& dex) {
    double score = 0;
    for (size_t i = 0; i < side.mons.size(); ++i) {
        const SimMon& m = side.mons[i];
        if (m.fainted()) continue;

        double monScore = m.c.hpPercent;
        // "Has an item" is keyed on itemGone, never item.empty(): the
        // opponent's item is usually just unknown, and in randbats every set
        // carries one (calc.h's contract) — the old key handed our six +10
        // each and their unpinned six nothing, and priced Knock Off at zero.
        if (!m.c.itemGone) monScore += kHasItem;
        monScore += statusValue(m);

        // Hazard exposure per living mon, by CURRENT typing (tera persists on
        // the bench). Magic Guard blanks the damage hazards only: Sticky Web
        // and Toxic Spikes still land, as the sim applies them. Toxic Spikes
        // charge nothing to Poison / Steel types and already-statused mons.
        if (m.c.heldItem() != "heavydutyboots") {
            const bool magicGuard = m.c.ability == "magicguard";
            const data::TypeList types = effectiveTypes(m.c);
            if (side.cond.stealthRock && !magicGuard) {
                monScore -= kSR * std::min(4.0, dex.effectiveness(data::Type::Rock, types) * 2);
            }
            if (isGrounded(m)) {
                if (!magicGuard) monScore -= kSpikesLayer * side.cond.spikes;
                if (side.cond.toxicSpikes > 0 && m.c.status == data::Status::None &&
                    !hasType(types, data::Type::Poison) && !hasType(types, data::Type::Steel)) {
                    monScore -= kTSpikes * side.cond.toxicSpikes;
                }
                if (side.cond.stickyWeb) monScore -= kWeb;
            }
        }

        // Clamp before adding kAlive: a badly-statused low-HP mon must never
        // score negative, or the search would prefer NOT finishing it off.
        score += kAlive + std::max(0.0, monScore);

        if (i == side.active) {
            const auto& b = m.c.boosts;
            // Boosts on a mon about to die are mostly phantom value: scale the
            // bonus by survival so a 17%-HP mon's Take Heart isn't worth the
            // same +45 as a healthy sweeper's.
            const double survival = std::min(1.0, std::max(0, m.c.hpPercent) / 50.0);
            score +=
                survival * (boostValue(b.atk, 30) + boostValue(b.spa, 30) + boostValue(b.spe, 30) +
                            boostValue(b.def, 15) + boostValue(b.spd, 15));
            if (m.substitute) score += 40;
            if (m.leechSeed) score -= 30;
            if (m.confused) score -= 20;
        }
    }
    if (side.cond.reflect) score += kReflect;
    if (side.cond.lightScreen) score += kLightScreen;
    if (side.cond.auroraVeil) score += kAuroraVeil;
    if (side.cond.tailwind) score += kTailwind;
    // poke-engine USED_TERA: tera is a resource — but 75 pts priced starting a
    // tera row at p=0.28 in the MCTS sigmoid and starved every tera line; 25
    // keeps the resource priced without forbidding it.
    if (side.teraUsed) score -= EvalScale::kTeraUsed;
    score += side.hiddenCount * kHidden;
    // Hidden mons pay a typical hazard fee too (neutral SR, ~70% grounded):
    // without it hazards were worth nothing against a mostly unrevealed team,
    // exactly when setting them matters most.
    if (side.hiddenCount > 0) {
        double fee = side.cond.stealthRock ? 2.0 * kSR : 0.0;
        fee += 0.7 * (kSpikesLayer * side.cond.spikes + kTSpikes * side.cond.toxicSpikes +
                      (side.cond.stickyWeb ? kWeb : 0.0));
        score -= side.hiddenCount * fee;
    }
    return score;
}

// Legal actions for one side. Locks the sim tracks narrow the move list: a
// Choice item locks its holder into the move it used, Encore into the
// target's last move, Taunt bars status moves, a recharge turn allows
// nothing, Fake Out / First Impression only work on the entry turn. A lock
// that would leave NO move falls back to the full list (the sim's contract
// is "never an empty side", and Struggle is not modeled).
std::vector<Action> legalActions(const SimSide& side, bool allowSwitch, const data::Dex& dex,
                                 const std::vector<bool>* switchVeto, const SimMon* trapper) {
    std::vector<Action> actions;
    const SimMon& active = side.mons[side.active];
    if (!active.fainted()) {
        const auto pushMove = [&](data::MoveId mId) {
            actions.push_back({Action::Move, mId, 0, false});
            // Terastallizing is a search action for EVERY move: defensive tera
            // alongside a status/utility click is a real line (the old
            // basePower>0 gate hid it from the search entirely).
            // (Not in the middle of a rampage or a charge: the server refuses.)
            if (side.teraAvailable && !side.teraUsed && active.lockedMoveTurns == 0 &&
                active.chargingMove.empty() &&
                active.pendingTeraType != data::Type::None) {
                actions.push_back({Action::Move, mId, 0, true});
            }
        };
        if (active.mustRecharge) {
            actions.push_back(Action::noop());  // the turn is lost
        } else {
            data::MoveList pool = active.moves;
            // Hard locks, strongest first (search_internal.h lockedClick —
            // the sim resolves any other click as this move): a two-turn
            // move mid-charge and an Outrage-class rampage allow nothing
            // else at all (not even a switch — see below); Encore and a
            // held Choice item narrow the pool.
            if (const data::MoveId locked = lockedClick(active); !locked.empty()) {
                pool = {locked};
            }
            const size_t before = actions.size();
            for (const auto& mId : pool) {
                const data::MoveData* m = dex.move(mId);
                if (m && active.tauntTurns > 0 && m->category == data::MoveCategory::Status) {
                    continue;
                }
                // Heal Block disables heal-flagged moves (drain moves too);
                // Throat Chop disables sound moves.
                if (m && active.healBlockTurns > 0 && m->heals) continue;
                if (m && active.throatChopTurns > 0 && m->isSound) continue;
                if (active.disabledTurns > 0 && active.disabledMove == mId) continue;
                if ((mId == "fakeout" || mId == "firstimpression") && active.turnsOnField > 1) {
                    continue;
                }
                // Gigaton Hammer / Blood Moon can't be selected two turns in
                // a row (flags.cantusetwice: the move used last is disabled).
                if (m && m->cantUseTwice && active.lastMove == mId) continue;
                pushMove(mId);
            }
            if (actions.size() == before) {
                for (const auto& mId : active.moves) pushMove(mId);
            }
        }
    }
    // A rampaging (Outrage) or charging (Meteor Beam) active cannot switch;
    // a partially trapped one cannot either unless it is a Ghost-type or
    // holds a Shed Shell (server: tryTrap / Ghost immunity to trapping).
    const bool cannotSwitch =
        !active.fainted() &&
        (active.lockedMoveTurns > 0 || !active.chargingMove.empty() || active.mustRecharge ||
         (active.partialTrapTurns > 0 && !hasType(effectiveTypes(active.c), data::Type::Ghost) &&
          active.c.heldItem() != "shedshell") ||
         isTrappedBy(active, trapper));
    if (allowSwitch && !cannotSwitch) {
        for (size_t i = 0; i < side.mons.size(); ++i) {
            const bool vetoed = switchVeto && i < switchVeto->size() && (*switchVeto)[i];
            if (i != side.active && !side.mons[i].fainted() && !vetoed) {
                actions.push_back({Action::Switch, "", i, false});
            }
        }
    }
    return actions;
}

// Quick 1-turn heuristic for pruning deeper plies.
double quickScore(const SimState& s, const Action& a, bool ours, const data::Dex& dex) {
    const SimSide& atk = s.side(ours);
    const SimSide& def = s.other(ours);
    // Keep switches competitive but not dominant. OPPONENT switches are worth
    // more (30): with the sampled bench their pivots are real rows now, and at
    // 20 they were pruned before deeper plies could see the counter-switch.
    if (a.kind == Action::Switch) return ours ? 20 : 30;
    const data::MoveData* m = dex.move(a.moveId);
    if (!m) return 0;
    if (m->category == data::MoveCategory::Status) {
        // Opponent setup must survive depth pruning: a flat 25 let Swords
        // Dance rows get culled, so deeper plies never saw the sweep coming.
        if (!ours && m->selfBoostSum > 0) return 45;
        return 25;
    }
    const DamageContext ctx = attackContext(s, atk, def);  // screens count here too
    double v =
        battle::calc::estimateDamage(atk.mons[atk.active].c, def.mons[def.active].c, *m, dex, ctx)
            .expected();
    // A Contrary mon's Leaf Storm-class drop is really setup: give the row
    // the same pruning protection a Swords Dance gets.
    if (atk.mons[atk.active].c.ability == "contrary" && m->selfBoostSum < 0) v += 45;
    return v;
}

void pruneActions(std::vector<Action>& actions, const SimState& s, bool ours, size_t keep,
                  const data::Dex& dex) {
    if (actions.size() <= keep) return;
    std::vector<double> score(actions.size());
    for (size_t i = 0; i < actions.size(); ++i) score[i] = quickScore(s, actions[i], ours, dex);
    std::vector<size_t> idx(actions.size());
    for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(),
                     [&](size_t a, size_t b) { return score[a] > score[b]; });
    std::vector<Action> kept;
    kept.reserve(keep);
    for (size_t i = 0; i < keep; ++i) kept.push_back(actions[idx[i]]);
    actions = std::move(kept);
}

double searchValue(const SimState& s, const data::Dex& dex, int depth, const RootContext& ctx);

// The foe acts first this turn and can damage the user before `move` resolves.
bool hitBeforeActing(const SimState& s, bool ours, const data::MoveData& move, data::MoveId moveId,
                     const data::Dex& dex) {
    const SimSide& mine = s.side(ours);
    const SimSide& theirs = s.other(ours);
    const SimMon& user = mine.mons[mine.active];
    const SimMon& foe = theirs.mons[theirs.active];
    if (foe.fainted()) return false;
    const double mySpeed = battle::calc::effectiveSpeed(user.c, mine.cond.tailwind, s.weather,
                                                        s.terrain);
    const double foeSpeed = battle::calc::effectiveSpeed(foe.c, theirs.cond.tailwind, s.weather,
                                                         s.terrain);
    const bool slower = s.trickRoomTurns > 0 ? mySpeed >= foeSpeed : mySpeed <= foeSpeed;
    const double myPriority = movePriorityOf(user, move, moveId, s.terrain);
    for (const data::MoveId id : foe.moves) {
        const data::MoveData* m = dex.move(id);
        if (!m || m->category == data::MoveCategory::Status || m->delayed) continue;
        const double p = movePriorityOf(foe, *m, id, s.terrain);
        if (p > myPriority || (p == myPriority && slower)) return true;
    }
    return false;
}

// A move that provably does nothing from this position (Glare on a paralyzed
// target, hazards already up, healing at full...). These pollute the search:
// under maximin their worst case often equals a real move's, so they must be
// filtered out, not out-scored.
bool uselessMove(const SimState& s, bool ours, data::MoveId moveId, const data::Dex& dex,
                 const RootContext& root) {
    const data::MoveData* m = dex.move(moveId);
    if (!m) return false;
    const SimSide& atkSide = s.side(ours);
    const SimSide& defSide = s.other(ours);
    const SimMon& user = atkSide.mons[atkSide.active];
    const SimMon& target = defSide.mons[defSide.active];
    // Root union flags exist for THEIR mons only (the target of OUR click).
    const ThreatFlags& targetFlags = ours ? root.them(defSide.active) : kNoFlags;

    // The sim's own before-act fails (a delayed move re-clicked while one is
    // pending, Sleep Talk awake). Checked before the damage branch: Future
    // Sight is a damaging move.
    if (moveFailsBeforeAct(atkSide, user, moveId)) return true;

    // Damaging move that provably does ZERO into the current target (type or
    // revealed-ability immunity): hard-veto. Observed: EQ into a Levitate
    // Weezing ten turns straight because all-lines-lost noise let it win UCB.
    if (m->delayed) return false;  // it hits whoever stands there in two turns
    if (m->category != data::MoveCategory::Status) {
        if (terrainBlocks(s, user, target, *m, moveId)) return true;
        // Moves the calc prices at 0 and the sim resolves: a hit thrown back,
        // Endeavor, Beat Up, and a physical hit that breaks an Ice Face.
        const bool typeHits =
            dex.effectiveness(battle::calc::effectiveMoveType(*m, user.c, s.weather),
                              effectiveTypes(target.c)) > 0.0;
        if (typeHits && (moveId == "counter" || moveId == "mirrorcoat" ||
                         moveId == "metalburst" || moveId == "beatup")) {
            return false;
        }
        if (typeHits && moveId == "endeavor") {
            return user.c.hpPercent * user.c.stats.hp >= target.c.hpPercent * target.c.stats.hp;
        }
        if (typeHits && m->category == data::MoveCategory::Physical &&
            !target.c.disguiseBusted && target.c.ability == "iceface") {
            return false;
        }
        return battle::calc::estimateDamage(user.c, target.c, *m, dex, fieldContext(s)).maxDamage ==
               0;
    }

    // The sim's provable status-move fails (statusMoveFails: Good as Gold /
    // Soundproof / Prankster-into-Dark, once-per-stay repeats, the HP-priced
    // setups, Rest at full or un-sleepable): ONE predicate, so the tree never
    // carries a click the turn simulator would refuse (S31 g267: Rest clicked
    // at full HP x7).
    if (statusMoveFails(s, ours, moveId, *m, dex)) return true;

    // Heuristic vetoes from here on. Fake Out and First Impression only work
    // on the entry turn; Yawn / Taunt into a target already under them fail.
    if ((moveId == "fakeout" || moveId == "firstimpression") && user.turnsOnField > 1) {
        return true;
    }
    if (moveId == "yawn" && (target.c.status != data::Status::None || target.yawnTurns > 0))
        return true;
    if (moveId == "taunt" && target.tauntTurns > 0) return true;

    // Powder moves: Grass-types, Overcoat, and Safety Goggles are immune
    // (audit: Spored a Grass-type twice in one loss).
    if (m->isPowder) {
        const data::TypeList tTypes = effectiveTypes(target.c);
        if (hasType(tTypes, data::Type::Grass) || target.c.ability == "overcoat" ||
            target.c.heldItem() == "safetygoggles") {
            return true;
        }
    }

    // Reflectable status (hazards, Thunder Wave, Spore, Taunt, Encore ...)
    // into a Magic Bounce target comes straight back at the user: never a
    // useful click (the sim reflects it too; this keeps it out of the tree).
    if (m->reflectable && target.c.ability == "magicbounce") return true;

    if (root.trustSearch && (m->heals || m->selfBoostSum > 0)) {
        if (moveId == "revivalblessing") return fallenCount(atkSide) == 0;
        // These act on somebody else at full HP: the next mon in, or their Attack.
        if (moveId == "wish" || moveId == "strengthsap" || moveId == "healingwish" ||
            moveId == "lunardance") {
            return false;
        }
        // Healing at full HP fails, unless the foe's hit lands first.
        if (m->heals) return user.c.hpPercent >= 100 && !hitBeforeActing(s, ours, *m, moveId, dex);
        const auto& b = user.c.boosts;
        return (m->selfBoostAtk <= 0 || b.atk >= 6) && (m->selfBoostSpa <= 0 || b.spa >= 6) &&
               (m->selfBoostDef <= 0 || b.def >= 6) && (m->selfBoostSpd <= 0 || b.spd >= 6) &&
               (m->selfBoostSpe <= 0 || b.spe >= 6);
    }

    // What incoming damage does the user face this turn? Setup and recovery
    // while losing the race were clicked ~10 times across the audited games.
    double incoming = 0;         // worst case (max roll) — lethal-race checks
    double incomingTypical = 0;  // expected roll — heal-vs-chip arithmetic
    for (const auto& mid : target.moves) {
        if (const data::MoveData* tm = dex.move(mid)) {
            // Incoming lands through OUR screens; their fallen count applies.
            const battle::calc::DamageContext ctx = attackContext(s, defSide, atkSide);
            const battle::calc::DamageEstimate est =
                battle::calc::estimateDamage(target.c, user.c, *tm, dex, ctx);
            incoming = std::max(incoming, est.maxPercent);
            incomingTypical = std::max(incomingTypical, est.expected() * tm->accuracyFraction());
        }
    }

    // Status-move healing (drain moves are damaging and never reach here;
    // Wish is priced at the same 50 although it lands a turn late).
    if (m->heals) {
        if (user.c.hpPercent >= 100 || incoming >= user.c.hpPercent + 45) return true;
        // Attrition arithmetic: healing that can't outpace the per-turn chip
        // (toxic ramp + Leech Seed + their expected hit) is a death loop, not
        // recovery (audit: Recover repeated under Toxic until the mon dropped).
        const int healFrac = moveId == "rest" ? 100 : moveId == "strengthsap" ? 40 : 50;
        const double gain = std::min(100, user.c.hpPercent + healFrac) - user.c.hpPercent;
        const double chip = incomingTypical + residualChipPct(user);
        if (gain <= chip) return true;
        // Rest's 2-turn self-sleep is a free setup window: never click it while
        // a healthy opponent may carry a boosting move (audit: Rest as a Swords
        // Dance Sawsbuck entered let it reach +6 and sweep four mons).
        if (moveId == "rest" && target.c.hpPercent > 50) {
            if (targetFlags.setup) return true;
            for (const auto& mid : target.moves) {
                if (isSetupMoveId(mid)) return true;
            }
        }
        return false;
    }
    // Near-death boosting is still a losing race (Shiftry SD'd into a ~92% hit).
    if (m->selfBoostSum > 0 && incoming >= 0.85 * user.c.hpPercent) return true;
    if (m->inflictsStatus != data::Status::None) {
        if (target.substitute) return true;  // status moves fail against a Sub
        // A known Lum Berry cures anything the same turn; Chesto wakes sleep.
        if (target.c.heldItem() == "lumberry") return true;
        if (target.c.heldItem() == "chestoberry" && m->inflictsStatus == data::Status::Slp)
            return true;
        return target.c.status != data::Status::None ||
               statusImmune(target, *m, m->inflictsStatus, dex, user.c.ability, s.terrain,
                            s.weather);
    }
    if (m->selfBoostSum > 0) {
        // Boost shelf-life vs a phazer: stacking a SECOND-plus stage into a
        // revealed-or-union Roar/Whirlwind/Dragon Tail/Circle Throw donates
        // the whole stack to one phaze click (the bot clicked Dragon Dance 7x
        // into a thrice-revealed Roar). The first stage may still bait the
        // phaze; further stacking is shelf-life illusion.
        {
            bool targetPhazes = targetFlags.phaze;
            for (const auto& mid : target.moves) {
                if (isPhazeMove(mid)) targetPhazes = true;
            }
            const auto& ub = user.c.boosts;
            const bool alreadyBoosted =
                ub.atk > 0 || ub.spa > 0 || ub.def > 0 || ub.spd > 0 || ub.spe > 0;
            if (targetPhazes && alreadyBoosted) return true;
        }
        // Offensive boosts are wasted against an Unaware wall.
        if (target.c.ability == "unaware" && (m->selfBoostAtk > 0 || m->selfBoostSpa > 0) &&
            m->selfBoostSpe <= 0) {
            return true;
        }
        const auto& b = user.c.boosts;
        const bool maxed =
            (m->selfBoostAtk <= 0 || b.atk >= 6) && (m->selfBoostSpa <= 0 || b.spa >= 6) &&
            (m->selfBoostDef <= 0 || b.def >= 6) && (m->selfBoostSpd <= 0 || b.spd >= 6) &&
            (m->selfBoostSpe <= 0 || b.spe >= 6);
        return maxed;
    }
    if (moveId == "encore") {
        // Locking a mon INTO its setup/status move helps it (audit: Encored a
        // +3 Comfey's Calm Mind); re-Encore and no-last-move are guaranteed fails.
        if (target.encored) return true;
        if (root.trustSearch) {
            // A fresh arrival can still be encored once it has moved first.
            return target.lastMove.empty() &&
                   battle::calc::effectiveSpeed(user.c, atkSide.cond.tailwind, s.weather,
                                                s.terrain) >
                       battle::calc::effectiveSpeed(target.c, defSide.cond.tailwind, s.weather,
                                                    s.terrain);
        }
        if (target.lastMove.empty()) return true;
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
    if (moveId == "leechseed") {
        // Current typing decides the Grass immunity (tera included).
        return target.leechSeed || target.substitute ||
               hasType(effectiveTypes(target.c), data::Type::Grass);
    }
    if (moveId == "reflect") return atkSide.cond.reflect;
    if (moveId == "lightscreen") return atkSide.cond.lightScreen;
    if (moveId == "auroraveil") return atkSide.cond.auroraVeil;
    if (moveId == "tailwind") return atkSide.cond.tailwind;
    if (moveId == "defog") {
        // Defog also strips the target's screens and the terrain (Rapid Spin
        // is damaging and never reaches here).
        const auto& c = atkSide.cond;
        const auto& d = defSide.cond;
        return !(c.stealthRock || c.spikes > 0 || c.toxicSpikes > 0 || c.stickyWeb || d.reflect ||
                 d.lightScreen || d.auroraVeil || s.terrain != data::Terrain::None);
    }
    return false;
}

void dropUselessMoves(std::vector<Action>& actions, const SimState& s, bool ours,
                      const data::Dex& dex, const RootContext& ctx) {
    std::vector<Action> kept;
    for (const auto& a : actions) {
        if (a.kind == Action::Move && uselessMove(s, ours, a.moveId, dex, ctx)) {
            // A Tera Blast is judged as the type it will have.
            if (!a.tera) continue;
            const data::MoveData* m = dex.move(a.moveId);
            if (!m || m->category == data::MoveCategory::Status) continue;
            const Action none = Action::noop();
            const SimState after = applyTurnPrelude(s, ours ? a : none, ours ? none : a, dex);
            if (uselessMove(after, ours, a.moveId, dex, ctx)) continue;
        }
        kept.push_back(a);
    }
    if (!kept.empty()) actions = std::move(kept);
}

// Best expected damage (accuracy-weighted %) attacker's moves can do to
// defender. Extracted from evaluate() so the sweep census is computable
// outside it (root-band tightening, tests).
double bestMoveDamagePct(const SimState& s, const SimMon& attacker, const SimMon& defender,
                         const data::MoveList& moves, const battle::SideConditions* defSide,
                         const data::Dex& dex) {
    double best = 0;
    const data::Weather effWeather =
        battle::calc::weatherNegated(attacker.c, defender.c) ? data::Weather::None : s.weather;
    for (const auto& mid : moves) {
        const data::MoveData* md = dex.move(mid);
        if (!md || md->category == data::MoveCategory::Status) continue;
        DamageContext ctx = fieldContext(s);
        ctx.defenderSide = defSide;
        const double share = md->delayed ? 1.0 / 3.0 : 1.0;  // one hit in three turns
        best = std::max(
            best, share * battle::calc::estimateDamage(attacker.c, defender.c, *md, dex, ctx).expected() *
                      battle::calc::moveAccuracy(*md, effWeather, attacker.c));
    }
    return best;
}

// Sweep census (see the long rationale comment at evaluate()'s call site):
// a threat is priced by what it DOES — how many of the victims' living mons
// its best hit OHKOs (full stake) or 2HKOs (45%), scaled by its boosts and
// its own survivability. Extracted from evaluate() so maximin's root band
// and the agent's MCTS band can consult the same number.
double sweepCensusOf(const SimState& s, const SimMon& threat, const ThreatFlags& threatFlags,
                     const SimSide& victims, const data::Dex& dex) {
    int offStages = std::max(threat.c.boosts.atk, threat.c.boosts.spa);
    bool bodyPress = threatFlags.bodyPress;
    for (const auto& mid : threat.moves) {
        if (mid == "bodypress") bodyPress = true;
    }
    if (bodyPress) offStages = std::max(offStages, threat.c.boosts.def);
    // Stored Power / Power Trip scale with EVERY positive stage: a CM +
    // Stored Power Deoxys-D at +2/+2 hits like a +4 attacker while the
    // atk/spa-only read said +2 (audit: defensive-boost sweeps evaded the
    // census scale until unbreakable).
    if (contains(threat.moves, "storedpower") || contains(threat.moves, "powertrip")) {
        const auto& b = threat.c.boosts;
        const int totalPos = std::max(0, b.atk) + std::max(0, b.def) + std::max(0, b.spa) +
                             std::max(0, b.spd) + std::max(0, b.spe);
        offStages = std::max(offStages, totalPos / 2);
    }
    if (threat.c.boosts.spe > 0) {
        offStages += std::max(1, threat.c.boosts.spe / 2);
    }
    const data::MoveList* moves = &threat.moves;
    data::MoveList withBodyPress;
    if (bodyPress && !contains(threat.moves, "bodypress")) {
        withBodyPress = threat.moves;
        withBodyPress.push_back("bodypress");  // union threat, not in the sampled set
        moves = &withBodyPress;
    }
    double penalty = 0;
    for (const auto& mon : victims.mons) {
        if (mon.fainted()) continue;
        const double dmg = bestMoveDamagePct(s, threat, mon, *moves, &victims.cond, dex);
        // Each victim's fear equals its stake (alive bonus + HP): an OHKO
        // is a whole mon on the ledger, a 2HKO nearly half of one. Bounded
        // by the stake, so the fee can never reward sacking the victim.
        const double stake = kAlive + std::max(0, mon.c.hpPercent);
        if (dmg >= mon.c.hpPercent)
            penalty += stake;
        else if (2 * dmg >= mon.c.hpPercent)
            penalty += 0.45 * stake;
    }
    const double scale = std::clamp(0.45 + 0.15 * offStages, 0.45, 1.0);
    const double survival = std::clamp(threat.c.hpPercent / 60.0, 0.15, 1.0);
    return penalty * scale * survival;
}

// Maximin over the action matrix at this depth. At the root, instead of a
// deterministic argmax, sample among near-best rows (foul-play's band) so the
// policy can't be read and exploited by repeat opponents.
SearchResult maximin(const SimState& s, const data::Dex& dex, int depth, bool root,
                     std::mt19937* bandRng, const RootContext& ctx) {
    std::vector<Action> ours =
        legalActions(s.us, !(root && ctx.trappedNow), dex, &ctx.usSwitchVeto, &s.them.mons[s.them.active]);
    std::vector<Action> theirs = legalActions(s.them, true, dex, nullptr, &s.us.mons[s.us.active]);
    SearchResult result;
    if (ours.empty()) return result;
    dropUselessMoves(ours, s, true, dex, ctx);
    dropUselessMoves(theirs, s, false, dex, ctx);
    if (theirs.empty()) theirs.push_back(Action::noop());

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
                    depth <= 1 ? evaluate(next, dex, ctx) : searchValue(next, dex, depth - 1, ctx);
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
    std::vector<std::vector<double>> matrix(ours.size(), std::vector<double>(theirs.size()));
    for (size_t i = 0; i < ours.size(); ++i) {
        for (size_t j = 0; j < theirs.size(); ++j) {
            const SimState next = simulateTurn(s, ours[i], theirs[j], dex);
            matrix[i][j] =
                depth <= 1 ? evaluate(next, dex, ctx) : searchValue(next, dex, depth - 1, ctx);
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
        // Track the best NON-SWITCH row for the agent's anti-churn tiebreak.
        if (ours[i].kind == Action::Move && (!result.hasBestMove || worst > result.bestMoveValue)) {
            result.hasBestMove = true;
            result.bestMove = ours[i];
            result.bestMoveValue = worst;
        }
    }

    // Narrow anti-exploitation band: near-ties only (8 points), sharply weighted.
    // FRAGILE positions opt out entirely: when the sweep census on their
    // active exceeds 80, an off-best sample is a donated turn to a sweeper —
    // best-only there (the anti-exploitation value of variance is nil in a
    // position we might not survive).
    static thread_local std::mt19937 threadRng{std::random_device{}()};
    std::mt19937& rng = bandRng ? *bandRng : threadRng;
    const double census = activeSweepCensus(s, dex, ctx);
    std::vector<size_t> band;
    std::vector<double> weights;
    for (size_t i = 0; i < ours.size(); ++i) {
        if (rowValues[i] >= bestWorst - 8.0) {
            band.push_back(i);
            const double d = bestWorst - rowValues[i];
            weights.push_back(1.0 / (1.0 + d));  // best 9x more likely than -8
        }
    }
    if (band.size() > 1 && census <= EvalScale::kFragileCensus) {
        std::discrete_distribution<size_t> dist(weights.begin(), weights.end());
        const size_t pick = band[dist(rng)];
        result.action = ours[pick];
        result.value = rowValues[pick];
    }
    return result;
}

double searchValue(const SimState& s, const data::Dex& dex, int depth, const RootContext& ctx) {
    // Terminal: someone is out of mons. Deeper remaining depth = sooner = better
    // (or worse) — the search prefers faster wins and slower losses.
    // Capped at +-2500 (not +-10000): simulated "wins" rest on predicted sets
    // and expected rolls, so saturation just destroys move discrimination
    // (a claimed forced win preceded 5 real losses last session).
    if (!sideAlive(s.us)) return -2500 - 25.0 * depth + evaluate(s, dex, ctx);
    if (themDefeated(s)) {
        return 2500 + 25.0 * depth + evaluate(s, dex, ctx);
    }
    return maximin(s, dex, depth, false, nullptr, ctx).value;
}

}  // namespace

double evaluate(const SimState& s, const data::Dex& dex, const RootContext& ctx) {
    // A Future Sight on its way is damage the position already holds.
    if (s.us.futureSightPending > 0 || s.them.futureSightPending > 0) {
        SimState landed = s;
        settleFutureSight(landed, dex);
        return evaluate(landed, dex, ctx);
    }
    if (ctx.net && s.us.hiddenCount == 0 && s.them.hiddenCount == 0) return ctx.net->score(s, dex);
    if (ctx.learnedEval && s.us.hiddenCount == 0 && s.them.hiddenCount == 0) {
        return ctx.planEval ? planEval(s, dex) : learnedEval(s, dex);
    }
    double score = sideScore(s.us, dex) - sideScore(s.them, dex);
    if (ctx.teraDear) {
        score -= (EvalScale::kTeraDear - EvalScale::kTeraUsed) *
                 (static_cast<int>(s.us.teraUsed) - static_cast<int>(s.them.teraUsed));
    }
    if (ctx.leanEval) return score;
    // Their active's root union flags (their bench mons' via ctx.them(i)).
    const ThreatFlags& oppTf = ctx.them(s.them.active);

    // Best expected damage (accuracy-weighted %) attacker's moves can do.
    const auto bestMoveDamage = [&s, &dex](const SimMon& attacker, const SimMon& defender,
                                           const data::MoveList& moves,
                                           const battle::SideConditions* defSide) {
        return bestMoveDamagePct(s, attacker, defender, moves, defSide, dex);
    };

    // Sweep census: a mon is priced by what it DOES — how many of the other
    // side's living mons its best hit OHKOs or 2HKOs — instead of a flat stage
    // fee (the old -70/stage priced a +2/+2/+2 Shell Smasher at half a mon;
    // its 140-BP Stored Power swept five). The census is CONTINUOUS: it runs
    // even at zero boosts (43% of audited sweeps were UNBOOSTED), charging
    // REAL MATERIAL: an OHKO fees the victim's full stake (alive bonus + HP),
    // a 2HKO 45% of it — the old min(90/40, stake) caps made a team-wide OHKO
    // threat cost less than a single mon. Boosts scale the fee from 45% up to
    // full; NO cap and NO soft-saturation (the 200*raw/(raw+200) form made
    // fees WEAKER than the old cap below raw 340). A survivability gate scales
    // it by the threat's own HP — a 6-16%-HP "sweeper" that dies to any chip
    // must score low. Body Press counts Def stages via the role-union threat
    // flag; any positive Speed counts at least +1 (the old /2 rounded +1 Spe
    // to zero).
    const auto sweepPenalty = [&](const SimMon& threat, const ThreatFlags& tf,
                                  const SimSide& victims) {
        return sweepCensusOf(s, threat, tf, victims, dex);
    };
    // MIRRORED: both actives and both benches are priced. The one-sided
    // version charged only us and shifted the turn-1 median eval to -18,
    // biasing every root decision toward panic (target ~0 on symmetric
    // openings). Bench threats count at 0.15 weight, picking the bench mon
    // by its computed fee — the old highest-HP pick priced the wrong mon.
    const auto& oppActive = s.them.mons[s.them.active];
    const auto& ourActive = s.us.mons[s.us.active];
    if (!oppActive.fainted()) score -= sweepPenalty(oppActive, oppTf, s.us);
    if (!ourActive.fainted()) score += sweepPenalty(ourActive, kNoFlags, s.them);
    const auto benchFee = [&](const SimSide& threats, bool theirs, const SimSide& victims) {
        double fee = 0;
        for (size_t i = 0; i < threats.mons.size(); ++i) {
            if (i == threats.active || threats.mons[i].fainted()) continue;
            fee = std::max(fee,
                           sweepPenalty(threats.mons[i], theirs ? ctx.them(i) : kNoFlags, victims));
        }
        return fee;
    };
    score -= 0.15 * benchFee(s.them, true, s.us);
    score += 0.15 * benchFee(s.us, false, s.them);

    // No-progress: our active can't out-damage the opposing active's per-turn
    // recovery and can't KO within 3 turns — the position is a stall loss in
    // disguise, so switch/Encore/phaze rows must win over shuffling in place
    // (audit: an Arboliva Sub/Protect/Leech loop and an Illumise Roost loop
    // took 10 mons across 2 games at positive eval).
    if (!ourActive.fainted() && !oppActive.fainted()) {
        const double ourBest = bestMoveDamage(ourActive, oppActive, ourActive.moves, &s.them.cond);
        bool oppHeals = oppTf.heal;
        // Drain-as-recovery: a >=2-offensive-stage attacker's drain moves
        // sustain it at Roost pace (the +3 SpA Draining Kiss sweep).
        const auto& obNow = oppActive.c.boosts;
        const int oppOffNow = std::max(0, obNow.atk) + std::max(0, obNow.spa);
        for (const auto& mid : oppActive.moves) {
            // Allowlist, not md->heals: drain moves are damage, not recovery
            // (unless boosted — see isDrainSustainedRecovery above).
            // SUSTAINED list: Wish lands a turn late but is Roost-pace for
            // the attrition math here. 50/turn is correct for Wish: all 11
            // randbats Wish carriers also run Protect, and a Wish+Protect
            // cycle is +50 per 2 turns with chip landing once per 2 turns —
            // the same 50%/turn break-even as Roost.
            if (isSustainedRecoveryId(mid) && mid != "painsplit") oppHeals = true;
            if (isDrainSustainedRecovery(dex.move(mid), oppOffNow)) oppHeals = true;
        }
        const double recovery = oppHeals ? 50.0 : 6.0;  // heal move, else Leftovers pace
        // Attrition: residual damage on OUR active (poison, toxic ramp, Leech
        // Seed) is part of the no-progress ledger — out-chipping their
        // Leftovers while bleeding faster than that is still a stall loss.
        const double ourResidual = residualChipPct(ourActive);
        if (ourBest < recovery + ourResidual && 3.0 * ourBest < oppActive.c.hpPercent) {
            score -= 120;
        }

        // Positive OFFENSIVE stages already on their active (Body Press adds
        // Def via the role-union flag) — hoisted: the free-setup penalty
        // below and the race term's union-fallback clamp share it.
        const auto& ob = oppActive.c.boosts;
        bool oppBodyPress = oppTf.bodyPress;
        for (const auto& mid : oppActive.moves) {
            if (mid == "bodypress") oppBodyPress = true;
        }
        int offSum = std::max(0, ob.atk) + std::max(0, ob.spa) + std::max(0, ob.spe);
        if (oppBodyPress) offSum += std::max(0, ob.def);

        // Multi-turn race term: their per-turn recovery — 50 for a union/set
        // heal move, +6 Leftovers-class item, +25 Pain Split proxy — against
        // our active's best per-turn damage. When the net is <= 0 AND they
        // carry setup in the union, every stay-turn donates a boost while our
        // chip evaporates: the race is lost BEFORE the boosts land (audit:
        // Coil+Roost Dunsparce reached +6 during a 13-turn flat-HP loop;
        // Bulk Up vs Moonlight and Pain Split stall lost the same way). The
        // penalty scales with how fast the boosts accrue over a 3-turn
        // horizon and depends on OUR active, so switch rows to a mon that
        // out-damages the recovery escape it.
        {
            double perTurnRecovery = 0;
            if (oppHeals) perTurnRecovery += 50.0;
            bool oppPainSplit = oppTf.painSplit;
            for (const auto& mid : oppActive.moves) {
                if (mid == "painsplit") oppPainSplit = true;
            }
            if (oppPainSplit) perTurnRecovery += 25.0;
            if (oppActive.c.heldItem() == "leftovers" || oppActive.c.heldItem() == "blacksludge") {
                perTurnRecovery += 6.0;
            }
            bool oppSetsUp = oppTf.setup;
            int stagesPerTurn = 0;
            // Headroom clamp (per-stat, per move): stages cap at +6 per stat,
            // and only the stats a setup move ACTUALLY raises have headroom —
            // a +6 Atk/+6 Def Coil user has zero Coil headroom even though
            // SpA/Spe sit at 0 (the old shared offensive-basket clamp still
            // charged it the full -240 for stages Coil can never reach; same
            // for Swords Dance, whose basket trip needed offSum > 12 — an
            // impossible state for a one-stat move). Each move's 3-turn
            // projection is clamped by ITS OWN remaining headroom; landed
            // stages belong to the free-setup penalty below (without a clamp
            // the two terms plus no-progress stacked -570 on maxed sweepers).
            int projectedStages = 0;
            for (const auto& mid : oppActive.moves) {
                const data::MoveData* md = dex.move(mid);
                if (md && md->selfBoostSum > 0) {
                    oppSetsUp = true;
                    stagesPerTurn = std::max(stagesPerTurn, md->selfBoostSum);
                    int headroom = 0;
                    if (md->selfBoostAtk > 0) headroom += std::max(0, 6 - ob.atk);
                    if (md->selfBoostSpa > 0) headroom += std::max(0, 6 - ob.spa);
                    if (md->selfBoostDef > 0) headroom += std::max(0, 6 - ob.def);
                    if (md->selfBoostSpd > 0) headroom += std::max(0, 6 - ob.spd);
                    if (md->selfBoostSpe > 0) headroom += std::max(0, 6 - ob.spe);
                    projectedStages =
                        std::max(projectedStages, std::min({9, 3 * md->selfBoostSum, headroom}));
                }
            }
            // Union setup sampled out of this world's set: assume a 2-stage
            // move. Its boosted stats are unknown, so clamp with the shared
            // offensive basket (Def counts only via Body Press) instead of
            // per-stat headroom.
            if (oppSetsUp && stagesPerTurn == 0) {
                stagesPerTurn = 2;
                const int numBoostable = oppBodyPress ? 4 : 3;
                projectedStages = std::min(std::min(9, 3 * stagesPerTurn),
                                           std::max(0, 6 * numBoostable - offSum));
            }
            // perTurnRecovery > 0: the term is about the setup-vs-RECOVERY
            // race specifically. A recovery-less setup mon we can't scratch
            // is the (reverted) anticipatory-fee case — the post-boost
            // penalty BELOW handles it once stages actually land.
            if (perTurnRecovery > 0 && oppSetsUp && ourBest <= perTurnRecovery) {
                score -= 40.0 * projectedStages;
            }
        }

        // Free-setup penalty, post-boost only. Count only POSITIVE offensive
        // stages (drops must not cancel: +2 Atk / -1 Spe is still a sweep in
        // progress), and use a bar that scales with OUR damage — the old
        // ourBest < 0.25*currentHP bar FELL as the sweeper got chipped, so
        // the penalty vanished exactly when the chipped sweeper still had us
        // helpless. If we can't remove half its current HP per turn, every
        // stall turn donates another boost. (offSum/oppBodyPress hoisted
        // above the race term, which shares them for its headroom clamp.)
        if (offSum > 0 && 2.0 * ourBest < oppActive.c.hpPercent) {
            score -= 60 + 25.0 * offSum;
        }
    }

    // Setup denial, priced as AVERTED CENSUS: holding a usable Taunt/Encore/
    // Haze/phaze/status answer against a setup threat is worth exactly the
    // sweep census the NEXT boost stage would add — clamp(sweepPenalty(enemy
    // one stage up) − sweepPenalty(enemy now), 0, 150). The old flat ±25
    // never moved a decision (2 denial clicks in 109 audited games vs the
    // opponents' 26). Mirrored so symmetric openings stay at ~0.
    const auto denialBonus = [&](const SimMon& own, const SimMon& enemy, const ThreatFlags& enemyTf,
                                 const SimSide& ownSide) {
        if (own.fainted() || enemy.fainted()) return 0.0;
        bool enemySetsUp = enemyTf.setup;
        for (const auto& mid : enemy.moves) {
            if (isSetupMoveId(mid)) enemySetsUp = true;
        }
        if (!enemySetsUp) return 0.0;
        bool hasAnswer = false;
        for (const auto& mid : own.moves) {
            if (isDenialMoveId(mid)) {
                hasAnswer = true;
                break;
            }
            const data::MoveData* md = dex.move(mid);
            if (md && md->inflictsStatus != data::Status::None &&
                enemy.c.status == data::Status::None &&
                !statusImmune(enemy, *md, md->inflictsStatus, dex, own.c.ability, s.terrain,
                              s.weather) &&
                dex.effectiveness(md->type, effectiveTypes(enemy.c)) > 0) {
                hasAnswer = true;
                break;
            }
        }
        if (!hasAnswer) return 0.0;
        // Project the enemy one boost stage up and price the census delta:
        // that's what the answer averts. Offensive stats only (a stage the
        // census's scale and the damage calc both see); Body Press threats
        // also project Def.
        SimMon boosted = enemy;
        boosted.c.boosts.atk = clampStage(boosted.c.boosts.atk + 1);
        boosted.c.boosts.spa = clampStage(boosted.c.boosts.spa + 1);
        bool bodyPress = enemyTf.bodyPress;
        for (const auto& mid : enemy.moves) {
            if (mid == "bodypress") bodyPress = true;
        }
        if (bodyPress) boosted.c.boosts.def = clampStage(boosted.c.boosts.def + 1);
        return std::clamp(
            sweepPenalty(boosted, enemyTf, ownSide) - sweepPenalty(enemy, enemyTf, ownSide), 0.0,
            150.0);
    };
    if (!ourActive.fainted() && !oppActive.fainted()) {
        score += denialBonus(ourActive, oppActive, oppTf, s.us);
        score -= denialBonus(oppActive, ourActive, kNoFlags, s.them);
    }

    // High-ladder tera discipline: "the first one to tera often loses" — being
    // the only side to have spent tera is worth a bit extra beyond USED_TERA.
    if (s.us.teraUsed && !s.them.teraUsed) score -= EvalScale::kTeraFirst;
    // ...but hoarding tera in a clearly lost position is no virtue: the
    // hold-tera bonus only applies while the game is still close.
    if (s.them.teraUsed && !s.us.teraUsed && score >= -100) score += EvalScale::kTeraFirst;
    return score;
}

double activeSweepCensus(const SimState& s, const data::Dex& dex, const RootContext& ctx) {
    if (s.them.mons.empty()) return 0;
    const SimMon& oppActive = s.them.mons[s.them.active];
    if (oppActive.fainted()) return 0;
    return sweepCensusOf(s, oppActive, ctx.them(s.them.active), s.us, dex);
}

SearchResult bestAction(const SimState& s, const data::Dex& dex, int depth, std::mt19937* rng,
                        const RootContext& ctx) {
    return maximin(s, dex, std::max(1, depth), true, rng, ctx);
}

std::vector<Action> legalActionsFor(const SimSide& side, bool allowSwitch, const data::Dex& dex,
                                    const std::vector<bool>* switchVeto, const SimMon* trapper) {
    return legalActions(side, allowSwitch, dex, switchVeto, trapper);
}

void filterUselessMoves(std::vector<Action>& actions, const SimState& s, bool ours,
                        const data::Dex& dex, const RootContext& ctx) {
    dropUselessMoves(actions, s, ours, dex, ctx);
}

}  // namespace bot::search
