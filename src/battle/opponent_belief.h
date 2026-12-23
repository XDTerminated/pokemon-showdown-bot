#pragma once

// The opponent belief state (master plan Step 7, architecture review Phase
// 2a): one OpponentBelief per opponent mon, a discrete distribution over
// (role, item, ability) hypotheses drawn from the species' randbats roles,
// updated by
//   - reveals   (hard: a revealed move / item / ability / tera zeroes every
//                hypothesis it contradicts, with predictSet's S5 relaxation
//                order when nothing survives),
//   - hazards   (hard: the Heavy-Duty Boots read predictSet makes from
//                entry-hazard chip),
//   - clicks    (soft: P(revealed moves | role) = C(n-k, 4-k) / C(n, 4), the
//                generator's move-inclusion probability that
//                SampledRevealed::likelihood already uses per world),
//   - damage    (soft: the calc's min-max roll band under each hypothesis'
//                item / ability / EV spread vs an observed |-damage| delta),
//   - turn order (soft: each hypothesis' effective speed vs the band our own
//                speed is known to lie in when they moved before / after us).
// The first three are recomputed from the ObservedPokemon (idempotent); the
// last two accumulate per event. weight = prior x reveal x hazards x clicks
// x evidence. Strings throughout, like ObservedPokemon (the integer-id
// refactor is search-side).
//
// This half is OFFLINE only (tools/belief_eval scores it on the replay
// corpus; docs/internal/belief-state-2026-08-27.md). sampleWorld does not draw from
// it yet.

#include <map>
#include <random>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "data/dex.h"

namespace battle {

// One (role, item, ability) hypothesis. `item` is "" for an itemless role.
struct BeliefHypothesis {
    size_t role = 0;      // index into RandbatsSet::roles
    std::string item;     // id
    std::string ability;  // id
    double prior = 0;     // generator prior: 1/|roles| x P(ability | role) x 1/|items|
};

enum class BeliefSource { Reveal = 0, Hazards, Clicks, Damage, TurnOrder, Count };
const char* toString(BeliefSource s);

// One observed hit by the opponent mon into a known defender. `attacker` is
// the TEMPLATE the belief overwrites per hypothesis (item, ability, stats
// from the role's EV spread); level / types / boosts / status / hp / tera /
// itemGone / boosterActivated come from the observation. `defenders` lists
// every configuration the defender may be in (exactly one live, where our
// own set is known; several offline, where the defender is itself only
// observed) â€” the band is the union over them.
struct DamageObservation {
    const data::MoveData* move = nullptr;
    calc::Combatant attacker;
    std::vector<calc::Combatant> defenders;
    calc::DamageContext ctx;
    double hpBefore = 100;  // defender HP % before the hit
    double hpAfter = 100;   // after (0 = fainted: only the band's top is testable)
};

// They moved before / after our mon in a turn where nothing but speed
// decides the order (equal priority, no Trick Room, no switch or |cant| in
// between â€” the caller's job, see tools/cpp/belief_eval.cpp and the manager's
// observeTurnOrder). Our speed is a band: exact live, [neutral, neutral x
// possible-Scarf x possible-speed-ability] offline.
struct TurnOrderObservation {
    bool theyMovedFirst = false;
    double ourSpeedMin = 0;
    double ourSpeedMax = 0;
    calc::Combatant attacker;  // template, as in DamageObservation
    bool theirTailwind = false;
    std::string weather;
    std::string terrain;
};

class OpponentBelief {
public:
    OpponentBelief() = default;
    // Builds the hypothesis table from the species' randbats roles. valid()
    // is false for a species without data (every method is then a no-op
    // and weights() is empty).
    OpponentBelief(const std::string& species, const data::Dex& dex);

    bool valid() const { return set_ != nullptr && !hyps_.empty(); }
    const std::string& species() const { return species_; }
    const std::vector<BeliefHypothesis>& hypotheses() const { return hyps_; }
    const data::RandbatsRole& roleOf(const BeliefHypothesis& h) const {
        return set_->roles[h.role];
    }

    // Idempotent updates, safe to call every turn with the mon's current
    // evidence: they recompute their factor from scratch.
    void onReveal(const ObservedPokemon& mon);   // moves / item / ability / tera
    void onHazards(const ObservedPokemon& mon);  // Boots from entry-hazard chip
    void onClicks(const ObservedPokemon& mon);   // move-inclusion likelihood
    // Accumulating updates (one call per event).
    void onDamage(const DamageObservation& obs, const data::Dex& dex);
    void onTurnOrder(const TurnOrderObservation& obs);

    // Normalized weights, parallel to hypotheses() (empty when !valid()).
    std::vector<double> weights() const;
    // Index of a hypothesis drawn by weight.
    size_t sample(std::mt19937& rng) const;
    struct Marginals {
        std::map<std::string, double> item;     // "" = no item
        std::map<std::string, double> ability;  // id
        std::map<std::string, double> role;     // role name
    };
    Marginals marginals() const;

    // Number of update calls from this source that CHANGED the normalized
    // distribution (max |delta| > 1e-9): the "how many facts each source
    // touched" readout of the offline gate.
    int changes(BeliefSource s) const { return changes_[static_cast<size_t>(s)]; }

    // The soft factors (exposed so tests and the doc quote one number).
    static constexpr double kDamageMiss = 0.1;  // band excludes the observation
    static constexpr double kSpeedMiss = 0.1;   // speed contradicts the order
    // Tolerance around the calc's band, in HP percent: the calc's own median
    // error is 2.3pp (sim-fidelity) and the log reports floored percents.
    static constexpr double kDamageTolerance = 1.0;

private:
    std::vector<double> product() const;  // unnormalized weights
    void noteChange(BeliefSource s, const std::vector<double>& before);
    // The attacker Combatant for hypothesis i (template + item / ability /
    // role EV stats).
    calc::Combatant configure(const calc::Combatant& tmpl, size_t i, const data::Dex& dex) const;

    std::string species_;
    const data::RandbatsSet* set_ = nullptr;
    const data::Species* speciesData_ = nullptr;
    std::vector<BeliefHypothesis> hyps_;
    std::vector<double> reveal_;    // 0/1 (x 1/|teraTypes| once tera is known)
    std::vector<double> hazards_;   // 0/1
    std::vector<double> clicks_;    // move-inclusion probability of the role
    std::vector<double> evidence_;  // accumulated damage / turn-order factors
    int changes_[static_cast<size_t>(BeliefSource::Count)] = {};
};

// The generated-item evidence of a mon, as roleCompatible reads it: the
// original item, nothing after a Trick, else the held or consumed item.
std::string generatedItemEvidence(const ObservedPokemon& mon);

}  // namespace battle
