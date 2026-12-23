// Shared im2 feature builder. Every arithmetic expression here is the exact
// code that lived inline in policy_prior.cpp's opponentActionPriors loop
// (moved, not rewritten) — live priors must stay bit-identical across the
// refactor, and policy_prior_test pins golden output vectors to prove it.
#include "bot/eval/policy_features.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "bot/eval/policy_net.h"
#include "util/ids.h"

namespace bot::policy {

static_assert(kFeatureCount == pn::kFeatures, "feature count out of sync");

namespace {

// Feature indices, matching bot/eval/policy_net.h's exported order exactly
// (im2_build.py FEATS + im2_train.py PRIOR_FEATS).
enum Feat {
    kIsMove,
    kIsSwitch,
    kMvPhysical,
    kMvSpecial,
    kMvStatus,
    kMvPriorityPos,
    kMvBp,
    kMvStab,
    kMvEff,
    kMvEffLog2,
    kMvImmune,
    kMvDmgScore,
    kMvRepeat,
    kSwBestStabEff,
    kSwOppThreat,
    kSwCandDmg,
    kSwThreatDelta,
    kSwDmgDelta,
    kOurHp,
    kOppHp,
    kOurBoosts,
    kOppBoosts,
    kOurAlive,
    kOppAlive,
    kTurn,
    kHazOur,
    kHazOpp,
    kOppLastStatus,
    kOurStatusBad,
    kStOurBestDmg,
    kStOppThreatUs,
    kSwxOurHp,
    kSwxOurBoosts,
    kSwxHazOur,
    kSwxTurn,
    kSwxOurStatus,
    kSwxOppLastStatus,
    kSwxOurBestDmg,
    kSwxOppThreatUs,
    kSwTgtHp,
    kSwTgtStatus,
    kSwOppRevmoveEff,
    kSwOppRevmoveKnown,
    kPrSpActLog,
    kPrSpActFreq,
    kPrSwTargetPop,
    kPrMvPop,
};
static_assert(kPrMvPop + 1 == pn::kFeatures, "feature order out of sync");

class BakedTables final : public PriorTables {
public:
    int spActCount(const std::string& speciesId, const std::string& actionId,
                   bool isSwitch) const override {
        return pn::spActCount(speciesId, actionId, isSwitch);
    }
    int spTot(const std::string& speciesId) const override { return pn::spTot(speciesId); }
    int swPop(const std::string& speciesId) const override { return pn::swPop(speciesId); }
    int mvPop(const std::string& moveId) const override { return pn::mvPop(moveId); }
};

}  // namespace

const PriorTables& bakedPriorTables() {
    static const BakedTables t;
    return t;
}

// Pokedex types by species, im2_build.py's species_types (Normal fallback).
// Empty ids (test fixtures without a species name) skip the dex entirely —
// Dex::species("")'s prefix-fallback loop underflows on an empty string.
const data::TypeList& speciesTypes(const std::string& species, const data::Dex& dex) {
    static const data::TypeList kNormalOnly = {data::Type::Normal};
    const data::Species* sp = species.empty() ? nullptr : dex.species(species);
    return (sp != nullptr && !sp->types.empty()) ? sp->types : kNormalOnly;
}

const ThreatTable& threatTable(const std::string& speciesId, const data::Dex& dex) {
    static thread_local std::unordered_map<std::string, ThreatTable> cache;
    auto it = cache.find(speciesId);
    if (it != cache.end()) return it->second;
    const data::TypeList& stypes = speciesTypes(speciesId, dex);
    std::unordered_map<data::Type, double> best;
    const data::RandbatsSet* rb = speciesId.empty() ? nullptr : dex.randbats(speciesId);
    if (rb != nullptr) {
        for (const std::string& mid : rb->allMoves()) {
            const data::MoveData* md = dex.move(mid);
            if (md == nullptr || md->category == data::MoveCategory::Status) continue;
            const int bp = md->basePower > 0 ? md->basePower : 60;
            const bool stab = std::find(stypes.begin(), stypes.end(), md->type) != stypes.end();
            const double v = bp / 100.0 * (stab ? 1.5 : 1.0);
            double& cur = best[md->type];
            if (v > cur) cur = v;
        }
    }
    ThreatTable tt(best.begin(), best.end());
    return cache.emplace(speciesId, std::move(tt)).first->second;
}

double bestEffDamage(const ThreatTable& tt, const data::TypeList& defTypes, const data::Dex& dex) {
    double best = 0.0;
    for (const auto& [type, v] : tt) {
        best = std::max(best, v * dex.effectiveness(type, defTypes));
    }
    return best;
}

void setLiveContext(const DecisionView& v, DecisionContext& ctx) {
    ctx.ourHp = std::max(0, v.actHpPct) / 100.0;
    ctx.oppHp = std::max(0, v.oppHpPct) / 100.0;
    ctx.ourBoosts = v.actBoostSum;
    ctx.oppBoosts = v.oppBoostSum;
    ctx.ourAlive = v.actAlive / 6.0;
    ctx.oppAlive = v.oppAlive / 6.0;
    ctx.turn = std::min(v.turn, 40) / 20.0;
    ctx.hazOur = v.hazAct;
    ctx.hazOpp = v.hazOpp;
    ctx.ourStatusBad = v.actStatus.empty() ? 0.0 : 1.0;
}

void setLiveFeatures(const DecisionContext& ctx, const CandidateView& a, double* f) {
    f[kOurHp] = ctx.ourHp;
    f[kOppHp] = ctx.oppHp;
    f[kOurBoosts] = ctx.ourBoosts;
    f[kOppBoosts] = ctx.oppBoosts;
    f[kOurAlive] = ctx.ourAlive;
    f[kOppAlive] = ctx.oppAlive;
    f[kTurn] = ctx.turn;
    f[kHazOur] = ctx.hazOur;
    f[kHazOpp] = ctx.hazOpp;
    f[kOurStatusBad] = ctx.ourStatusBad;
    if (a.isSwitch) {
        f[kSwxOurHp] = ctx.ourHp;
        f[kSwxOurBoosts] = ctx.ourBoosts;
        f[kSwxHazOur] = ctx.hazOur;
        f[kSwxTurn] = ctx.turn;
        f[kSwxOurStatus] = ctx.ourStatusBad;
        f[kSwTgtHp] = std::max(0, a.tgtHpPct) / 100.0;
        f[kSwTgtStatus] = a.tgtStatus.empty() ? 0.0 : 1.0;
    }
}

DecisionContext makeDecisionContext(const DecisionView& v, const data::Dex& dex) {
    DecisionContext ctx;
    ctx.actSid = util::toId(v.actSpecies);
    ctx.oppSid = util::toId(v.oppSpecies);
    ctx.actTypes = &speciesTypes(ctx.actSid, dex);
    ctx.oppTypes = &speciesTypes(ctx.oppSid, dex);
    const ThreatTable& actTt = threatTable(ctx.actSid, dex);
    ctx.oppTt = &threatTable(ctx.oppSid, dex);
    ctx.stOurBestDmg = bestEffDamage(actTt, *ctx.oppTypes, dex);
    ctx.stOppThreatUs = bestEffDamage(*ctx.oppTt, *ctx.actTypes, dex);

    setLiveContext(v, ctx);

    // The acting side's opponent's last move: category flag plus the revealed
    // damaging type the switch-target features price incoming hits with.
    ctx.oppLastMv = v.oppLastMove.empty() ? nullptr : dex.move(v.oppLastMove);
    ctx.oppLastStatus =
        (ctx.oppLastMv != nullptr && ctx.oppLastMv->category == data::MoveCategory::Status) ? 1.0
                                                                                            : 0.0;
    ctx.oppRevKnown =
        ctx.oppLastMv != nullptr && ctx.oppLastMv->category != data::MoveCategory::Status;
    ctx.actLastMove = v.actLastMove;
    return ctx;
}

void candidateFeatures(const DecisionContext& ctx, const CandidateView& a, const data::Dex& dex,
                       const PriorTables& tables, double* out) {
    double* f = out;
    std::fill(f, f + pn::kFeatures, 0.0);
    setLiveFeatures(ctx, a, f);
    f[kOppLastStatus] = ctx.oppLastStatus;
    f[kStOurBestDmg] = ctx.stOurBestDmg;
    f[kStOppThreatUs] = ctx.stOppThreatUs;

    const double spTot = tables.spTot(ctx.actSid);
    int cnt = 0;  // leave-one-out species-action count (full at inference)
    if (!a.isSwitch) {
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
            const int bp = (md->basePower <= 0 && !status) ? 60 : std::max(md->basePower, 0);
            f[kMvBp] = bp / 100.0;
            const bool stab = std::find(ctx.actTypes->begin(), ctx.actTypes->end(), md->type) !=
                              ctx.actTypes->end();
            f[kMvStab] = stab ? 1.0 : 0.0;
            if (!status) {
                const double e = dex.effectiveness(md->type, *ctx.oppTypes);
                f[kMvEff] = e;
                f[kMvEffLog2] = std::log2(std::max(e, 0.125));
                if (e == 0) f[kMvImmune] = 1.0;
                f[kMvDmgScore] = bp / 100.0 * e * (stab ? 1.5 : 1.0);
            }
            if (a.moveId == ctx.actLastMove) f[kMvRepeat] = 1.0;
        }
        cnt = tables.spActCount(ctx.actSid, a.moveId, /*isSwitch=*/false);
        f[kPrMvPop] = std::log1p(tables.mvPop(a.moveId));
    } else {
        const std::string tgtSid = util::toId(a.tgtSpecies);
        const data::TypeList& tgtTypes = speciesTypes(tgtSid, dex);
        f[kIsSwitch] = 1.0;
        double bestStab = 0.0;
        for (const data::Type t : tgtTypes) {
            bestStab = std::max(bestStab, dex.effectiveness(t, *ctx.oppTypes));
        }
        f[kSwBestStabEff] = tgtTypes.empty() ? 1.0 : bestStab;
        const double threat = bestEffDamage(*ctx.oppTt, tgtTypes, dex);
        const double candDmg = bestEffDamage(threatTable(tgtSid, dex), *ctx.oppTypes, dex);
        f[kSwOppThreat] = threat;
        f[kSwCandDmg] = candDmg;
        f[kSwThreatDelta] = threat - ctx.stOppThreatUs;
        f[kSwDmgDelta] = candDmg - ctx.stOurBestDmg;
        f[kSwxOurBestDmg] = ctx.stOurBestDmg;
        f[kSwxOppThreatUs] = ctx.stOppThreatUs;
        f[kSwxOppLastStatus] = ctx.oppLastStatus;
        if (ctx.oppRevKnown) {
            f[kSwOppRevmoveEff] = dex.effectiveness(ctx.oppLastMv->type, tgtTypes);
            f[kSwOppRevmoveKnown] = 1.0;
        }
        cnt = tables.spActCount(ctx.actSid, tgtSid, /*isSwitch=*/true);
        f[kPrSwTargetPop] = std::log1p(tables.swPop(tgtSid));
    }
    f[kPrSpActLog] = std::log1p(cnt);
    f[kPrSpActFreq] = cnt / (1.0 + spTot);
}

bool speciesThreatens(const std::string& attacker, const std::string& defender,
                      const data::Dex& dex) {
    const std::string atkSid = util::toId(attacker);
    const std::string defSid = util::toId(defender);
    if (atkSid.empty() || defSid.empty()) return false;
    // threatTable's keys are exactly the types of the pool's damaging moves;
    // the >= 2.0 bar is the same one the S27 baseline was measured under.
    const data::TypeList& defTypes = speciesTypes(defSid, dex);
    for (const auto& [type, v] : threatTable(atkSid, dex)) {
        if (dex.effectiveness(type, defTypes) >= 2.0) return true;
    }
    return false;
}

}  // namespace bot::policy
