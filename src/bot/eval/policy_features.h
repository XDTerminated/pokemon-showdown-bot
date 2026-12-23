#pragma once
// The ONE per-candidate feature builder for the im2 opponent-imitation
// policy, shared by live inference (bot/eval/policy_prior.cpp scoring THEIR
// candidate actions with the baked policy_net.h tables) and the offline
// featurizer (tools/cpp/policy_featurize.cpp rebuilding training rows from
// replay-extract schema-2 JSONL with train-split tables + leave-one-out
// debias). The original Python build pipeline (im2_build.py) was lost and
// the C++ featurizer was its hand-mirrored twin; keeping exactly one
// implementation is what removes that drift risk permanently.
//
// Perspective: "act"/"our" = the ACTING side (live: them, the opponent),
// "opp" = the acting side's opponent (live: us). Feature order and
// semantics are documented in policy_net.h's header comment; the count is
// pinned against pn::kFeatures by a static_assert in the .cpp.

#include <string>
#include <utility>
#include <vector>

#include "data/dex.h"

namespace bot::policy {

// == pn::kFeatures (policy_net.h); duplicated so tools depending only on
// the featurizer do not pull in the exported net.
inline constexpr int kFeatureCount = 47;

// Best pool damage proxy per attack type: bp/100 (60 for variable-power)
// with a 1.5x STAB factor, maximized over the species' randbats role-union
// pool — training's threat_table. Cached per species (thread_local): MCTS
// calls this per initNode.
using ThreatTable = std::vector<std::pair<data::Type, double>>;
const ThreatTable& threatTable(const std::string& speciesId, const data::Dex& dex);

// Pokedex types by species id or display name, im2_build.py's species_types
// (Normal fallback; empty ids skip the dex entirely).
const data::TypeList& speciesTypes(const std::string& species, const data::Dex& dex);

// max over the table of value x type effectiveness into defTypes.
double bestEffDamage(const ThreatTable& tt, const data::TypeList& defTypes, const data::Dex& dex);

// Prior-count tables backing the pr_* features. Live inference binds the
// baked policy_net.h arrays (bakedPriorTables); the offline featurizer binds
// tables counted from the train split, wrapped per-row in a leave-one-out
// adjuster for train rows. A count of 0 for unknown keys IS the training
// missing-value semantics (policy_net.h header comment).
class PriorTables {
public:
    virtual ~PriorTables() = default;
    // species|m|moveid / species|s|targetspeciesid -> train-set count.
    virtual int spActCount(const std::string& speciesId, const std::string& actionId,
                           bool isSwitch) const = 0;
    // species -> total train decisions (freq denominator, unthresholded).
    virtual int spTot(const std::string& speciesId) const = 0;
    // switch-target / move popularity across all species.
    virtual int swPop(const std::string& speciesId) const = 0;
    virtual int mvPop(const std::string& moveId) const = 0;
};

// The baked policy_net.h tables — what live inference uses.
const PriorTables& bakedPriorTables();

// Acting-side decision snapshot, neutral of search::SimState so the offline
// tool can fill it straight from a schema-2 row. Species are display names
// or ids; last moves are move ids ("" = nothing observed yet, the derived
// features stay at the training missing-value default of 0).
struct DecisionView {
    std::string actSpecies;  // acting side's active
    int actHpPct = 100;
    std::string actStatus;    // "" = healthy
    int actBoostSum = 0;      // positive stages of the five battle stats
    std::string actLastMove;  // last move id THIS active used
    std::string oppSpecies;   // their opponent's active
    int oppHpPct = 100;
    int oppBoostSum = 0;
    std::string oppLastMove;
    int actAlive = 6;  // living mons incl. unrevealed teammates
    int oppAlive = 6;
    int turn = 0;         // battle turn number
    double hazAct = 0.0;  // hazardScore on the acting side
    double hazOpp = 0.0;
};

// One candidate action. A move candidate whose id the dex cannot resolve
// (or the "" placeholder) gets only is_move = 1 — training semantics.
struct CandidateView {
    bool isSwitch = false;
    std::string moveId;      // move candidates
    std::string tgtSpecies;  // switch candidates
    int tgtHpPct = 100;
    std::string tgtStatus;
};

// Per-decision precomputation shared across the candidate loop. Pointer
// members reference dex-owned or thread_local-cached storage that outlives
// the decision; a context must not outlive its Dex.
struct DecisionContext {
    std::string actSid, oppSid;
    const data::TypeList* actTypes = nullptr;
    const data::TypeList* oppTypes = nullptr;
    const ThreatTable* oppTt = nullptr;
    double stOurBestDmg = 0.0, stOppThreatUs = 0.0;
    double ourHp = 0.0, oppHp = 0.0;
    double ourBoosts = 0.0, oppBoosts = 0.0;
    double ourAlive = 0.0, oppAlive = 0.0;
    double turn = 0.0, hazOur = 0.0, hazOpp = 0.0;
    double ourStatusBad = 0.0, oppLastStatus = 0.0;
    const data::MoveData* oppLastMv = nullptr;
    bool oppRevKnown = false;
    std::string actLastMove;
};

DecisionContext makeDecisionContext(const DecisionView& v, const data::Dex& dex);

// The two halves of the builders that depend on the live position (HP,
// boosts, alive counts, turn, hazards, status) rather than on which species
// and moves are involved. The live prior caches the species/move half per
// matchup and refreshes these; both builders above call them too.
void setLiveContext(const DecisionView& v, DecisionContext& ctx);
void setLiveFeatures(const DecisionContext& ctx, const CandidateView& a, double* f);

// Raw (unscaled) features for one candidate, in policy_net.h order. out
// must hold kFeatureCount doubles; it is zero-filled first.
void candidateFeatures(const DecisionContext& ctx, const CandidateView& a, const data::Dex& dex,
                       const PriorTables& tables, double* out);

}  // namespace bot::policy
