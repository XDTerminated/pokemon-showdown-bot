// Opponent action priors from the im2 imitation policy. Every feature mirrors
// im2_build.py's semantics with "our" = the ACTING side (here: them) and
// "opp" = their opponent (here: us). Sim-side approximations, each set to the
// value the training pipeline would have produced:
//  - turn comes from SimState::turn (0 in unit tests; ladder roots set it from
//    BattleState and simulateTurn increments it per simulated turn).
//  - our_alive/opp_alive count non-fainted SimMons plus hiddenCount —
//    unrevealed teammates are alive by definition, matching the extractor's
//    teamSize-minus-fainted count.
//  - ourLastMove/oppLastMove map to the active SimMons' lastMove fields; when
//    empty (nothing observed yet) the derived features stay at the training
//    missing-value default of 0 (mv_repeat, opp_last_status,
//    sw_opp_revmove_eff/known).
//  - tera move variants share the base move's features: training had no tera
//    dimension, and the model should not distinguish them.
//  - the empty placeholder action ("" move id, no dex entry) gets only
//    is_move = 1, like a pool move the dex cannot resolve.
// Threat tables use the full randbats role-union pool (training's
// threat_table), NOT the sim's sampled concrete movesets — the model was fit
// on pool unions and its calibration depends on that.
#include "bot/eval/policy_prior.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <utility>

#include "bot/eval/policy_net.h"
#include "bot/eval/win_prob.h"
#include "util/ids.h"

namespace bot::policy {

namespace {

using search::Action;
using search::SimMon;
using search::SimSide;
using search::SimState;

// Feature indices, matching bot/policy_net.h's exported order exactly
// (im2_build.py FEATS + im2_train.py PRIOR_FEATS).
enum Feat {
    kIsMove, kIsSwitch,
    kMvPhysical, kMvSpecial, kMvStatus, kMvPriorityPos, kMvBp,
    kMvStab, kMvEff, kMvEffLog2, kMvImmune, kMvDmgScore, kMvRepeat,
    kSwBestStabEff, kSwOppThreat, kSwCandDmg, kSwThreatDelta, kSwDmgDelta,
    kOurHp, kOppHp, kOurBoosts, kOppBoosts, kOurAlive, kOppAlive,
    kTurn, kHazOur, kHazOpp, kOppLastStatus, kOurStatusBad,
    kStOurBestDmg, kStOppThreatUs,
    kSwxOurHp, kSwxOurBoosts, kSwxHazOur, kSwxTurn, kSwxOurStatus,
    kSwxOppLastStatus, kSwxOurBestDmg, kSwxOppThreatUs,
    kSwTgtHp, kSwTgtStatus, kSwOppRevmoveEff, kSwOppRevmoveKnown,
    kPrSpActLog, kPrSpActFreq, kPrSwTargetPop, kPrMvPop,
};
static_assert(kPrMvPop + 1 == pn::kFeatures, "feature order out of sync");

// Pokedex types by species, im2_build.py's species_types (Normal fallback).
// Empty ids (test fixtures without a species name) skip the dex entirely —
// Dex::species("")'s prefix-fallback loop underflows on an empty string.
const std::vector<std::string>& speciesTypes(const std::string& species,
                                             const data::Dex& dex) {
    static const std::vector<std::string> kNormalOnly = {"Normal"};
    const data::Species* sp = species.empty() ? nullptr : dex.species(species);
    return (sp != nullptr && !sp->types.empty()) ? sp->types : kNormalOnly;
}

// Best pool damage proxy per attack type: bp/100 (60 for variable-power) with
// a 1.5x STAB factor, maximized over the species' randbats role-union pool —
// training's threat_table. Cached: MCTS calls this per initNode.
using ThreatTable = std::vector<std::pair<std::string, double>>;
const ThreatTable& threatTable(const std::string& speciesId, const data::Dex& dex) {
    static thread_local std::unordered_map<std::string, ThreatTable> cache;
    auto it = cache.find(speciesId);
    if (it != cache.end()) return it->second;
    const std::vector<std::string>& stypes = speciesTypes(speciesId, dex);
    std::unordered_map<std::string, double> best;
    const data::RandbatsSet* rb =
        speciesId.empty() ? nullptr : dex.randbats(speciesId);
    if (rb != nullptr) {
        for (const std::string& mid : rb->allMoves()) {
            const data::MoveData* md = dex.move(mid);
            if (md == nullptr || md->category == data::MoveCategory::Status) continue;
            const int bp = md->basePower > 0 ? md->basePower : 60;
            const bool stab =
                std::find(stypes.begin(), stypes.end(), md->type) != stypes.end();
            const double v = bp / 100.0 * (stab ? 1.5 : 1.0);
            double& cur = best[md->type];
            if (v > cur) cur = v;
        }
    }
    ThreatTable tt(best.begin(), best.end());
    return cache.emplace(speciesId, std::move(tt)).first->second;
}

// max over the table of value x type effectiveness into defTypes.
double bestEffDamage(const ThreatTable& tt, const std::vector<std::string>& defTypes,
                     const data::Dex& dex) {
    double best = 0.0;
    for (const auto& [type, v] : tt) {
        best = std::max(best, v * dex.effectiveness(type, defTypes));
    }
    return best;
}

// Population base rates of the profiled action classes, measured over the
// S27 live rows (share of all opponent decisions that were voluntary
// switches, and of move clicks that were setup / non-setup status). The
// per-opponent tendency reweight shrinks observed rates toward these.
constexpr double kPopPivotRate = 0.152;
constexpr double kPopSetupRate = 0.07;
constexpr double kPopStatusRate = 0.18;

// P(voluntary switch | their active type-threatened by ours), measured over
// the S27 live-ladder opponent rows (scratchpad threat_pivot_rate.py, same
// speciesThreatens definition, forced rows dropped): 98/510 = 0.192
// (non-threatened rows: 72/547 = 0.132). Baseline the CONDITIONAL
// threat-pivot reweight shrinks toward.
constexpr double kPopThreatPivotRate = 0.192;

// P(voluntary switch | consecutive stay streak) / P(voluntary switch),
// indexed by min(streak, 7). Measured over all 8052 opponent decision turns of
// session 33 (scratchpad s33_streak.py: turns where their active was already
// on the field at turn start and did not faint — post-faint replacements are
// neither decisions nor stays), then Bayesian-shrunk toward the pooled rate
// with 100 pseudo-observations so the thin middle buckets (n=188 at streak 6)
// cannot swing the prior on noise. Raw pooled rate 0.1571 confirms the
// independently measured kPopPivotRate above.
//
// The shape is a real behavioural regularity, not an artifact: opponents pivot
// hardest right after settling in for one turn (0.263 at streak 1) and a mon
// that has held the field 7+ turns is committed — a sweeper mid-setup, a wall,
// or their last mon — switching only 0.036 of the time. It replicates
// separately in our wins (0.244 -> 0.031) and our losses (0.275 -> 0.037), so
// it is not an echo of us winning. No policy-net feature captures it: the net
// sees `turn`, never how long THIS mon has been out.
constexpr double kStayStreakMult[8] = {0.711, 1.640, 1.356, 1.025,
                                       0.702, 0.894, 0.657, 0.310};

double stayStreakMultiplier(int streak) {
    if (streak < 0) return 1.0;
    return kStayStreakMult[std::min(streak, 7)];
}

// Multiplier for one action class from the live profile: Bayesian shrink of
// the observed rate toward the population rate (8 pseudo-observations), then
// the ratio to population, clamped — the profile may steer, never dominate.
// rate < 0 = unknown: no reweight. The clamp widens with evidence only for
// the threat-conditional caller (see opponentActionPriors).
double tendencyMultiplier(double observed, double pop, int decisions,
                          double lo = 0.5, double hi = 2.0) {
    if (observed < 0) return 1.0;
    const double shrunk = (8.0 * pop + observed * decisions) / (8.0 + decisions);
    return std::clamp(shrunk / pop, lo, hi);
}

// Positive stages of the five battle stats (the extractor's boostsSum).
int positiveBoostSum(const battle::Boosts& b) {
    int s = 0;
    for (int v : {b.atk, b.def, b.spa, b.spd, b.spe}) s += std::max(0, v);
    return s;
}

// Non-fainted mons plus unrevealed teammates (alive by definition).
int aliveCount(const SimSide& side) {
    int n = side.hiddenCount;
    for (const SimMon& m : side.mons) {
        if (!m.fainted()) ++n;
    }
    return n;
}

}  // namespace

bool speciesThreatens(const std::string& attacker, const std::string& defender,
                      const data::Dex& dex) {
    const std::string atkSid = util::toId(attacker);
    const std::string defSid = util::toId(defender);
    if (atkSid.empty() || defSid.empty()) return false;
    // threatTable's keys are exactly the types of the pool's damaging moves;
    // the >= 2.0 bar is the same one the S27 baseline was measured under.
    const std::vector<std::string>& defTypes = speciesTypes(defSid, dex);
    for (const auto& [type, v] : threatTable(atkSid, dex)) {
        if (dex.effectiveness(type, defTypes) >= 2.0) return true;
    }
    return false;
}

std::vector<double> opponentActionPriors(const SimState& s,
                                         const std::vector<Action>& theirActions,
                                         const data::Dex& dex) {
    const size_t n = theirActions.size();
    if (n == 0) return {};
    const double uniform = 1.0 / static_cast<double>(n);
    if (n == 1) return {1.0};

    // Acting side = them; "opp" from their perspective = us.
    const SimMon& act = s.them.mons[s.them.active];
    const SimMon& opp = s.us.mons[s.us.active];
    const std::string actSid = util::toId(act.c.species);
    const std::string oppSid = util::toId(opp.c.species);
    const std::vector<std::string>& actTypes = speciesTypes(actSid, dex);
    const std::vector<std::string>& oppTypes = speciesTypes(oppSid, dex);
    const ThreatTable& actTt = threatTable(actSid, dex);
    const ThreatTable& oppTt = threatTable(oppSid, dex);
    const double stOurBestDmg = bestEffDamage(actTt, oppTypes, dex);
    const double stOppThreatUs = bestEffDamage(oppTt, actTypes, dex);

    const double ourHp = std::max(0, act.c.hpPercent) / 100.0;
    const double oppHp = std::max(0, opp.c.hpPercent) / 100.0;
    const double ourBoosts = positiveBoostSum(act.c.boosts);
    const double oppBoosts = positiveBoostSum(opp.c.boosts);
    const double ourAlive = aliveCount(s.them) / 6.0;
    const double oppAlive = aliveCount(s.us) / 6.0;
    const double turn = std::min(s.turn, 40) / 20.0;
    const double hazOur = hazardScore(s.them.cond);
    const double hazOpp = hazardScore(s.us.cond);
    const double ourStatusBad = act.c.status.empty() ? 0.0 : 1.0;

    // Their opponent's (= our) last move: category flag plus the revealed
    // damaging type the switch-target features price incoming hits with.
    const data::MoveData* oppLastMv =
        opp.lastMove.empty() ? nullptr : dex.move(opp.lastMove);
    const double oppLastStatus =
        (oppLastMv != nullptr && oppLastMv->category == data::MoveCategory::Status)
            ? 1.0
            : 0.0;
    const bool oppRevKnown =
        oppLastMv != nullptr && oppLastMv->category != data::MoveCategory::Status;

    const double spTot = pn::spTot(actSid);

    std::vector<double> scores(n);
    for (size_t ai = 0; ai < n; ++ai) {
        const Action& a = theirActions[ai];
        double f[pn::kFeatures] = {};
        f[kOurHp] = ourHp;
        f[kOppHp] = oppHp;
        f[kOurBoosts] = ourBoosts;
        f[kOppBoosts] = oppBoosts;
        f[kOurAlive] = ourAlive;
        f[kOppAlive] = oppAlive;
        f[kTurn] = turn;
        f[kHazOur] = hazOur;
        f[kHazOpp] = hazOpp;
        f[kOppLastStatus] = oppLastStatus;
        f[kOurStatusBad] = ourStatusBad;
        f[kStOurBestDmg] = stOurBestDmg;
        f[kStOppThreatUs] = stOppThreatUs;

        int cnt = 0;  // leave-one-out species-action count (full at inference)
        if (a.kind == Action::Move) {
            f[kIsMove] = 1.0;
            if (const data::MoveData* md = dex.move(a.moveId)) {
                const bool status = md->category == data::MoveCategory::Status;
                if (md->category == data::MoveCategory::Physical) {
                    f[kMvPhysical] = 1.0;
                } else if (md->category == data::MoveCategory::Special) {
                    f[kMvSpecial] = 1.0;
                } else {
                    f[kMvStatus] = 1.0;
                }
                if (md->priority > 0) f[kMvPriorityPos] = 1.0;
                const int bp =
                    (md->basePower <= 0 && !status) ? 60 : std::max(md->basePower, 0);
                f[kMvBp] = bp / 100.0;
                const bool stab = std::find(actTypes.begin(), actTypes.end(),
                                            md->type) != actTypes.end();
                f[kMvStab] = stab ? 1.0 : 0.0;
                if (!status) {
                    const double e = dex.effectiveness(md->type, oppTypes);
                    f[kMvEff] = e;
                    f[kMvEffLog2] = std::log2(std::max(e, 0.125));
                    if (e == 0) f[kMvImmune] = 1.0;
                    f[kMvDmgScore] = bp / 100.0 * e * (stab ? 1.5 : 1.0);
                }
                if (a.moveId == act.lastMove) f[kMvRepeat] = 1.0;
            }
            cnt = pn::spActCount(actSid, a.moveId, /*isSwitch=*/false);
            f[kPrMvPop] = std::log1p(pn::mvPop(a.moveId));
        } else {
            const SimMon& tgt = s.them.mons[a.switchTo];
            const std::string tgtSid = util::toId(tgt.c.species);
            const std::vector<std::string>& tgtTypes = speciesTypes(tgtSid, dex);
            f[kIsSwitch] = 1.0;
            double bestStab = 0.0;
            for (const std::string& t : tgtTypes) {
                bestStab = std::max(bestStab, dex.effectiveness(t, oppTypes));
            }
            f[kSwBestStabEff] = tgtTypes.empty() ? 1.0 : bestStab;
            const double threat = bestEffDamage(oppTt, tgtTypes, dex);
            const double candDmg =
                bestEffDamage(threatTable(tgtSid, dex), oppTypes, dex);
            f[kSwOppThreat] = threat;
            f[kSwCandDmg] = candDmg;
            f[kSwThreatDelta] = threat - stOppThreatUs;
            f[kSwDmgDelta] = candDmg - stOurBestDmg;
            f[kSwxOurBestDmg] = stOurBestDmg;
            f[kSwxOppThreatUs] = stOppThreatUs;
            f[kSwxOurHp] = ourHp;
            f[kSwxOurBoosts] = ourBoosts;
            f[kSwxHazOur] = hazOur;
            f[kSwxTurn] = turn;
            f[kSwxOurStatus] = ourStatusBad;
            f[kSwxOppLastStatus] = oppLastStatus;
            f[kSwTgtHp] = std::max(0, tgt.c.hpPercent) / 100.0;
            f[kSwTgtStatus] = tgt.c.status.empty() ? 0.0 : 1.0;
            if (oppRevKnown) {
                f[kSwOppRevmoveEff] = dex.effectiveness(oppLastMv->type, tgtTypes);
                f[kSwOppRevmoveKnown] = 1.0;
            }
            cnt = pn::spActCount(actSid, tgtSid, /*isSwitch=*/true);
            f[kPrSwTargetPop] = std::log1p(pn::swPop(tgtSid));
        }
        f[kPrSpActLog] = std::log1p(cnt);
        f[kPrSpActFreq] = cnt / (1.0 + spTot);

        scores[ai] = pn::policyScoreNet(f);
    }

    // Row softmax over the candidate set, then blend 35/65 with uniform (the
    // 50/50 first cut LOST its fix5 pool leg 28-32 — a heavier prior starves
    // exploration of off-script opponent lines the model down-weights): the
    // model may steer the search but must never zero-out an action.
    const double mx = *std::max_element(scores.begin(), scores.end());
    double z = 0.0;
    std::vector<double> p(n);
    for (size_t i = 0; i < n; ++i) {
        p[i] = std::exp(scores[i] - mx);
        z += p[i];
    }
    for (size_t i = 0; i < n; ++i) p[i] /= z;

    // Live per-opponent tendency reweight, on the softmax mass BEFORE the
    // uniform blend (so the floor below survives untouched): each profiled
    // class — switches, setup moves (selfBoostSum>0), non-setup status moves
    // — gets its mass scaled by how much more/less often THIS opponent picks
    // that class than the population, then renormalized. Unknown profile
    // (rates -1, under 5 logged decisions) multiplies by exactly 1.
    const search::OpponentProfile& prof = s.themProfile;
    // Switch class: when the CURRENT actives are a threatened context (they
    // are type-threatened by our active — the same definition the agent's
    // conditional rate was logged under) and that conditional rate is known,
    // use it instead of the context-free pivotRate, with an evidence-scaled
    // clamp: [0.5, 2.0] at 3-9 threatened decisions, [0.3, 2.5] at >= 10 —
    // a proven stayer (threatPivotRate 0 over 10+ threatened turns) may push
    // switch mass below the v1 0.5 floor that kept us insuring against
    // pivots they never make. Non-threatened context, or no conditional
    // data: the v1 global-pivotRate path, unchanged.
    const bool threatened =
        speciesThreatens(opp.c.species, act.c.species, dex);
    double swMult;
    if (threatened && prof.threatPivotRate >= 0) {
        const bool strong = prof.threatDecisions >= 10;
        swMult = tendencyMultiplier(prof.threatPivotRate, kPopThreatPivotRate,
                                    prof.threatDecisions, strong ? 0.3 : 0.5,
                                    strong ? 2.5 : 2.0);
    } else {
        swMult = tendencyMultiplier(prof.pivotRate, kPopPivotRate, prof.decisions);
    }
    // Stay-streak conditioning, multiplied ON TOP of whichever per-opponent
    // read applies: the two are near-orthogonal (WHO they are vs WHERE in a
    // stay they are), and the log the rates were measured from is the same one
    // feeding prof. The product is clamped so a strong read and a strong
    // streak cannot compound into a near-deterministic prediction — the
    // uniform blend below still floors every action regardless.
    swMult = std::clamp(swMult * stayStreakMultiplier(s.themStayStreak), 0.2, 3.0);
    const double setupMult =
        tendencyMultiplier(prof.setupRate, kPopSetupRate, prof.decisions);
    const double statusMult =
        tendencyMultiplier(prof.statusRate, kPopStatusRate, prof.decisions);
    double zr = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const Action& a = theirActions[i];
        if (a.kind == Action::Switch) {
            p[i] *= swMult;
        } else if (const data::MoveData* md = dex.move(a.moveId)) {
            if (md->selfBoostSum > 0) {  // setup only — never double-counted
                p[i] *= setupMult;
            } else if (md->category == data::MoveCategory::Status) {
                p[i] *= statusMult;
            }
        }
        zr += p[i];
    }
    // Blend weight scales with how much of THIS opponent we have seen: the
    // default 0.35/0.65 model/uniform (50/50 first cut lost its fix5 pool
    // leg), but at >= 15 logged decisions the reads are backed by real
    // evidence — trust them at 0.5/0.5. The uniform floor still guarantees
    // every action (1-model)/n mass.
    const double modelW = prof.decisions >= 15 ? 0.5 : 0.35;
    for (size_t i = 0; i < n; ++i) {
        p[i] = modelW * (p[i] / zr) + (1.0 - modelW) * uniform;
    }
    return p;
}

}  // namespace bot::policy
