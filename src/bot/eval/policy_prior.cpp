// Opponent action priors from the im2 imitation policy. Every feature mirrors
// im2_build.py's semantics with "our" = the ACTING side (here: them) and
// "opp" = their opponent (here: us). The per-candidate feature builder lives
// in policy_features.cpp (ONE implementation, shared with the offline
// featurizer tools/cpp/policy_featurize.cpp); this file owns the SimState ->
// DecisionView mapping and everything downstream of the net scores (softmax,
// tendency reweight, uniform blend). Sim-side approximations, each set to the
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
#include <unordered_map>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "bot/eval/policy_features.h"
#include "bot/eval/policy_net.h"
#include "bot/eval/win_prob.h"

namespace bot::policy {

namespace {

using search::Action;
using search::SimMon;
using search::SimSide;
using search::SimState;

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
constexpr double kStayStreakMult[8] = {0.711, 1.640, 1.356, 1.025, 0.702, 0.894, 0.657, 0.310};

double stayStreakMultiplier(int streak) {
    if (streak < 0) return 1.0;
    return kStayStreakMult[std::min(streak, 7)];
}

// Multiplier for one action class from the live profile: Bayesian shrink of
// the observed rate toward the population rate (8 pseudo-observations), then
// the ratio to population, clamped — the profile may steer, never dominate.
// rate < 0 = unknown: no reweight. The clamp widens with evidence only for
// the threat-conditional caller (see opponentActionPriors).
double tendencyMultiplier(double observed, double pop, int decisions, double lo = 0.5,
                          double hi = 2.0) {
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

// The species/move half of the features, kept per matchup: a search asks for
// the same few matchups at every node, and building them from the dex and
// the count tables is most of the prior's cost.
struct Matchup {
    struct Candidate {
        bool isSwitch = false;
        uint32_t id = 0;  // move, or the switch target's species
        double f[pn::kFeatures];
    };
    DecisionContext ctx;
    bool threatened = false;
    std::vector<Candidate> candidates;

    Candidate* find(bool isSwitch, uint32_t id) {
        for (Candidate& c : candidates) {
            if (c.id == id && c.isSwitch == isSwitch) return &c;
        }
        return nullptr;
    }
};

class MatchupCache {
public:
    using Key = std::array<uint32_t, 4>;  // actives, then their last moves
    template <class Build>
    Matchup& at(const Key& key, Build&& build) {
        if (const auto it = map_.find(key); it != map_.end()) return it->second;
        if (map_.size() >= kCap) map_.clear();
        Matchup& m = map_[key];
        build(m);
        return m;
    }

private:
    static constexpr size_t kCap = 4096;
    struct Hash {
        size_t operator()(const Key& k) const {
            uint64_t h = 1469598103934665603ull;
            for (const uint32_t v : k) {
                h = (h ^ v) * 0x9E3779B97F4A7C15ull;
                h ^= h >> 32;
            }
            return static_cast<size_t>(h);
        }
    };
    std::unordered_map<Key, Matchup, Hash> map_;
};

}  // namespace

std::vector<double> opponentActionPriors(const SimState& s, const std::vector<Action>& theirActions,
                                         const data::Dex& dex, double modelShare) {
    const size_t n = theirActions.size();
    if (n == 0) return {};
    const double uniform = 1.0 / static_cast<double>(n);
    if (n == 1) return {1.0};

    // Acting side = them; "opp" from their perspective = us.
    const SimMon& act = s.them.mons[s.them.active];
    const SimMon& opp = s.us.mons[s.us.active];

    // Only the live numbers here; the names are filled in when a matchup or
    // candidate is seen for the first time (below).
    DecisionView view;
    view.actHpPct = act.c.hpPercent;
    view.actStatus = std::string(data::statusName(act.c.status));
    view.actBoostSum = positiveBoostSum(act.c.boosts);
    view.oppHpPct = opp.c.hpPercent;
    view.oppBoostSum = positiveBoostSum(opp.c.boosts);
    view.actAlive = aliveCount(s.them);
    view.oppAlive = aliveCount(s.us);
    view.turn = s.turn;
    view.hazAct = hazardScore(s.them.cond);
    view.hazOpp = hazardScore(s.us.cond);

    static thread_local MatchupCache cache;
    Matchup& matchup =
        cache.at({act.c.species.h, opp.c.species.h, act.lastMove.h, opp.lastMove.h}, [&](Matchup& m) {
            view.actSpecies = act.c.species.str();
            view.actLastMove = act.lastMove.str();
            view.oppSpecies = opp.c.species.str();
            view.oppLastMove = opp.lastMove.str();
            m.ctx = makeDecisionContext(view, dex);
            m.threatened = speciesThreatens(view.oppSpecies, view.actSpecies, dex);
        });
    DecisionContext& ctx = matchup.ctx;
    setLiveContext(view, ctx);

    std::vector<double> scores(n);
    for (size_t ai = 0; ai < n; ++ai) {
        const Action& a = theirActions[ai];
        CandidateView cand;
        cand.isSwitch = a.kind != Action::Move;
        uint32_t id = a.moveId.h;
        if (cand.isSwitch) {
            const SimMon& tgt = s.them.mons[a.switchTo];
            id = tgt.c.species.h;
            cand.tgtHpPct = tgt.c.hpPercent;
            cand.tgtStatus = std::string(data::statusName(tgt.c.status));
        }
        Matchup::Candidate* row = matchup.find(cand.isSwitch, id);
        if (row != nullptr) {
            setLiveFeatures(ctx, cand, row->f);
        } else {
            if (cand.isSwitch) {
                cand.tgtSpecies = s.them.mons[a.switchTo].c.species.str();
            } else {
                cand.moveId = a.moveId.str();
            }
            row = &matchup.candidates.emplace_back();
            row->isSwitch = cand.isSwitch;
            row->id = id;
            candidateFeatures(ctx, cand, dex, bakedPriorTables(), row->f);
        }
        scores[ai] = pn::policyScoreNet(row->f);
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
    const bool threatened = matchup.threatened;
    double swMult;
    if (threatened && prof.threatPivotRate >= 0) {
        const bool strong = prof.threatDecisions >= 10;
        swMult = tendencyMultiplier(prof.threatPivotRate, kPopThreatPivotRate, prof.threatDecisions,
                                    strong ? 0.3 : 0.5, strong ? 2.5 : 2.0);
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
    // Setup / status rates are rates over MOVE decisions: their evidence is
    // the move count, not the switch-inclusive decision count (a profile
    // built without it — older fixtures — falls back to the decision count).
    const int moveEvidence = prof.moveDecisions > 0 ? prof.moveDecisions : prof.decisions;
    const double setupMult = tendencyMultiplier(prof.setupRate, kPopSetupRate, moveEvidence);
    const double statusMult = tendencyMultiplier(prof.statusRate, kPopStatusRate, moveEvidence);
    double zr = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const Action& a = theirActions[i];
        if (a.kind == Action::Switch) {
            p[i] *= swMult;
        } else if (const data::MoveData* md = dex.move(a.moveId)) {
            if (search::isSetupMoveId(a.moveId)) {  // setup only — never double-counted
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
    const double modelW = modelShare > 0 ? modelShare : prof.decisions >= 15 ? 0.5 : 0.35;
    for (size_t i = 0; i < n; ++i) {
        p[i] = modelW * (p[i] / zr) + (1.0 - modelW) * uniform;
    }
    return p;
}

}  // namespace bot::policy
