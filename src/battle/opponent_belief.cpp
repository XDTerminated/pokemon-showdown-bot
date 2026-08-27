#include "battle/opponent_belief.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "util/ids.h"

namespace battle {

namespace {

bool contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

double binomial(int n, int k) {
    if (k < 0 || k > n) return 0;
    double r = 1;
    for (int i = 1; i <= k; ++i) r = r * (n - k + i) / i;
    return r;
}

// Which reveals a compatibility pass may IGNORE: predictSet's S5 relaxation
// order (item, then ability, then tera, then the whole role list), mirrored
// here because compatibleRoles is not part of opponent_model's public API.
enum Relax : unsigned { kRelaxNone = 0, kRelaxItem = 1, kRelaxAbility = 2, kRelaxTera = 4 };

}  // namespace

const char* toString(BeliefSource s) {
    switch (s) {
        case BeliefSource::Reveal:
            return "reveal";
        case BeliefSource::Hazards:
            return "hazards";
        case BeliefSource::Clicks:
            return "clicks";
        case BeliefSource::Damage:
            return "damage";
        case BeliefSource::TurnOrder:
            return "turnOrder";
        default:
            return "?";
    }
}

std::string generatedItemEvidence(const ObservedPokemon& mon) {
    return !mon.originalItem.empty() ? mon.originalItem
           : mon.itemSwapped         ? std::string()
           : !mon.item.empty()       ? mon.item
                                     : mon.lastItem;
}

OpponentBelief::OpponentBelief(const std::string& species, const data::Dex& dex)
    : species_(species), set_(dex.randbats(species)), speciesData_(dex.species(species)) {
    if (set_ == nullptr || set_->roles.empty()) return;
    const double rolePrior = 1.0 / static_cast<double>(set_->roles.size());
    for (size_t r = 0; r < set_->roles.size(); ++r) {
        const data::RandbatsRole& role = set_->roles[r];
        // The generator's per-role ability marginal (data/gen9_role_abilities
        // .json, drawAbility's table); uniform where the table has nothing.
        std::vector<double> aw(role.abilities.size(), 1.0);
        if (role.abilityWeights.size() == role.abilities.size()) aw = role.abilityWeights;
        double awSum = 0;
        for (double w : aw) awSum += w;
        std::vector<std::string> items;
        for (const auto& i : role.items) items.push_back(util::toId(i));
        if (items.empty()) items.push_back("");  // a known-itemless role (Jumpluff)
        const double itemPrior = 1.0 / static_cast<double>(items.size());
        for (size_t a = 0; a < role.abilities.size(); ++a) {
            const double abilityPrior = awSum > 0 ? aw[a] / awSum : 0.0;
            if (abilityPrior <= 0) continue;  // the generator never draws it
            for (const auto& item : items) {
                BeliefHypothesis h;
                h.role = r;
                h.item = item;
                h.ability = util::toId(role.abilities[a]);
                h.prior = rolePrior * abilityPrior * itemPrior;
                hyps_.push_back(std::move(h));
            }
        }
    }
    const size_t n = hyps_.size();
    reveal_.assign(n, 1.0);
    hazards_.assign(n, 1.0);
    clicks_.assign(n, 1.0);
    evidence_.assign(n, 1.0);
}

std::vector<double> OpponentBelief::product() const {
    std::vector<double> w(hyps_.size());
    for (size_t i = 0; i < hyps_.size(); ++i) {
        w[i] = hyps_[i].prior * reveal_[i] * hazards_[i] * clicks_[i] * evidence_[i];
    }
    return w;
}

std::vector<double> OpponentBelief::weights() const {
    std::vector<double> w = product();
    double sum = 0;
    for (double x : w) sum += x;
    if (sum <= 0) {
        // Every hypothesis contradicted (damage / speed evidence on top of a
        // wrong reveal): fall back to the reveal-only distribution, never to
        // "nothing".
        for (size_t i = 0; i < w.size(); ++i) w[i] = hyps_[i].prior * reveal_[i];
        sum = 0;
        for (double x : w) sum += x;
        if (sum <= 0) {
            for (size_t i = 0; i < w.size(); ++i) w[i] = hyps_[i].prior;
            sum = 0;
            for (double x : w) sum += x;
        }
    }
    if (sum > 0) {
        for (double& x : w) x /= sum;
    }
    return w;
}

void OpponentBelief::noteChange(BeliefSource s, const std::vector<double>& before) {
    const std::vector<double> after = weights();
    for (size_t i = 0; i < after.size() && i < before.size(); ++i) {
        if (std::fabs(after[i] - before[i]) > 1e-9) {
            ++changes_[static_cast<size_t>(s)];
            return;
        }
    }
}

void OpponentBelief::onReveal(const ObservedPokemon& mon) {
    if (!valid()) return;
    const std::vector<double> before = weights();
    const std::string itemId = generatedItemEvidence(mon);
    constexpr unsigned kOrder[] = {kRelaxNone, kRelaxItem, kRelaxItem | kRelaxAbility,
                                   kRelaxItem | kRelaxAbility | kRelaxTera};
    bool any = false;
    for (unsigned relax : kOrder) {
        any = false;
        for (size_t i = 0; i < hyps_.size(); ++i) {
            const BeliefHypothesis& h = hyps_[i];
            const data::RandbatsRole& role = set_->roles[h.role];
            double f = 1.0;
            for (const auto& moveId : mon.moves) {
                if (!contains(role.moves, moveId)) f = 0;  // role.moves are ids
            }
            if (!(relax & kRelaxAbility) && !mon.ability.empty() && h.ability != mon.ability) {
                f = 0;
            }
            if (!(relax & kRelaxItem) && !itemId.empty() && h.item != itemId) f = 0;
            if (!(relax & kRelaxTera) && !mon.teraType.empty()) {
                if (!contains(role.teraTypes, mon.teraType)) {
                    f = 0;
                } else {
                    // P(this tera type | role): the generator's uniform draw.
                    f /= static_cast<double>(role.teraTypes.size());
                }
            }
            reveal_[i] = f;
            if (f > 0 && h.prior > 0) any = true;
        }
        if (any) break;
    }
    if (!any) std::fill(reveal_.begin(), reveal_.end(), 1.0);  // the whole role list stands in
    noteChange(BeliefSource::Reveal, before);
}

void OpponentBelief::onHazards(const ObservedPokemon& mon) {
    if (!valid()) return;
    const std::vector<double> before = weights();
    std::fill(hazards_.begin(), hazards_.end(), 1.0);
    // predictSet's read, only while the item is UNKNOWN (a consumed item is
    // not re-pinned, S6) and only when the hazards could have chipped it at
    // all (S13): Spikes miss an ungrounded arrival, Stealth Rock chips
    // everything that is not Boots / Magic Guard.
    if (!mon.item.empty() || !mon.lastItem.empty() || !mon.originalItem.empty()) return;
    if (mon.tookEntryHazardDamage) {
        for (size_t i = 0; i < hyps_.size(); ++i) {
            if (hyps_[i].item == "heavydutyboots") hazards_[i] = 0;
        }
    } else if (mon.enteredWithHazards) {
        bool bootsPossible = false, grounded = true;
        for (const auto& h : hyps_) {
            if (h.item == "heavydutyboots") bootsPossible = true;
            if (h.ability == "levitate" || h.item == "airballoon") grounded = false;
        }
        if (speciesData_) {
            for (const auto& t : speciesData_->types)
                grounded = grounded && t != data::Type::Flying;
        }
        if (bootsPossible && (mon.enteredWithStealthRock || grounded)) {
            for (size_t i = 0; i < hyps_.size(); ++i) {
                // Magic Guard takes no chip either: the read cannot tell them apart.
                if (hyps_[i].item != "heavydutyboots" && hyps_[i].ability != "magicguard") {
                    hazards_[i] = 0;
                }
            }
        }
    }
    // Never zero everything: the read is a heuristic on top of the reveals.
    bool any = false;
    for (size_t i = 0; i < hyps_.size(); ++i) {
        if (hazards_[i] > 0 && reveal_[i] > 0 && hyps_[i].prior > 0) any = true;
    }
    if (!any) std::fill(hazards_.begin(), hazards_.end(), 1.0);
    noteChange(BeliefSource::Hazards, before);
}

void OpponentBelief::onClicks(const ObservedPokemon& mon) {
    if (!valid()) return;
    const std::vector<double> before = weights();
    // P(the k revealed moves are in the 4 the generator drew from this role's
    // n-move pool) = C(n-k, 4-k) / C(n, 4); 1 for a pool of 4 (everything is
    // in) and for k = 0. Moves outside the pool are the reveal mask's job.
    std::vector<double> perRole(set_->roles.size(), 1.0);
    for (size_t r = 0; r < set_->roles.size(); ++r) {
        const data::RandbatsRole& role = set_->roles[r];
        const int n = static_cast<int>(role.moves.size());
        int k = 0;
        for (const auto& m : mon.moves) {
            if (contains(role.moves, m)) ++k;
        }
        if (n > 4 && k > 0) perRole[r] = binomial(n - k, 4 - k) / binomial(n, 4);
    }
    for (size_t i = 0; i < hyps_.size(); ++i) clicks_[i] = perRole[hyps_[i].role];
    noteChange(BeliefSource::Clicks, before);
}

calc::Combatant OpponentBelief::configure(const calc::Combatant& tmpl, size_t i,
                                          const data::Dex& dex) const {
    calc::Combatant c = tmpl;
    const BeliefHypothesis& h = hyps_[i];
    c.item = h.item;
    c.ability = h.ability;
    if (speciesData_) {
        c.stats =
            calc::estimateRandbatsStats(speciesData_->baseStats, c.level, set_->roles[h.role]);
    }
    (void)dex;
    return c;
}

void OpponentBelief::onDamage(const DamageObservation& obs, const data::Dex& dex) {
    if (!valid() || obs.move == nullptr || obs.defenders.empty()) return;
    const double observed = obs.hpBefore - obs.hpAfter;
    if (observed <= 0) return;
    const bool ko = obs.hpAfter <= 0;
    const std::vector<double> before = weights();
    // Hypotheses that share (item, ability, EV spread) share a band.
    std::unordered_map<std::string, double> memo;
    for (size_t i = 0; i < hyps_.size(); ++i) {
        if (hyps_[i].prior * reveal_[i] * hazards_[i] <= 0) continue;  // already out
        const calc::Combatant a = configure(obs.attacker, i, dex);
        const std::string key = a.item.str() + "|" + a.ability.str() + "|" +
                                std::to_string(a.stats.atk) + "|" + std::to_string(a.stats.spa);
        auto it = memo.find(key);
        if (it == memo.end()) {
            double lo = 1e9, hi = -1e9;
            for (const calc::Combatant& d : obs.defenders) {
                const calc::DamageEstimate e = calc::estimateDamage(a, d, *obs.move, dex, obs.ctx);
                lo = std::min(lo, e.minPercent);
                hi = std::max(hi, e.maxPercent);
            }
            // A KO clips the observation at the HP that was left: only "the
            // band reaches that far" is testable. Otherwise the delta must
            // sit inside [lo, hi] up to the tolerance.
            const bool inside =
                ko ? hi + kDamageTolerance >= observed
                   : observed >= lo - kDamageTolerance && observed <= hi + kDamageTolerance;
            it = memo.emplace(key, inside ? 1.0 : kDamageMiss).first;
        }
        evidence_[i] *= it->second;
    }
    noteChange(BeliefSource::Damage, before);
}

void OpponentBelief::onTurnOrder(const TurnOrderObservation& obs) {
    if (!valid() || obs.ourSpeedMax <= 0) return;
    const std::vector<double> before = weights();
    for (size_t i = 0; i < hyps_.size(); ++i) {
        if (hyps_[i].prior * reveal_[i] * hazards_[i] <= 0) continue;
        calc::Combatant c = obs.attacker;
        c.item = hyps_[i].item;
        c.ability = hyps_[i].ability;
        if (speciesData_) {
            c.stats = calc::estimateRandbatsStats(speciesData_->baseStats, c.level,
                                                  set_->roles[hyps_[i].role]);
        }
        const double spe =
            calc::effectiveSpeed(c, obs.theirTailwind, data::weatherFromName(obs.weather),
                                 data::terrainFromName(obs.terrain));
        // Moving first with a speed below everything ours could be, or
        // second with a speed above everything ours could be, contradicts
        // the hypothesis (ties are a coin flip: no evidence).
        const bool miss = obs.theyMovedFirst ? spe < obs.ourSpeedMin : spe > obs.ourSpeedMax;
        if (miss) evidence_[i] *= kSpeedMiss;
    }
    noteChange(BeliefSource::TurnOrder, before);
}

size_t OpponentBelief::sample(std::mt19937& rng) const {
    const std::vector<double> w = weights();
    if (w.empty()) return 0;
    std::discrete_distribution<size_t> dist(w.begin(), w.end());
    return dist(rng);
}

OpponentBelief::Marginals OpponentBelief::marginals() const {
    Marginals m;
    const std::vector<double> w = weights();
    for (size_t i = 0; i < w.size(); ++i) {
        m.item[hyps_[i].item] += w[i];
        m.ability[hyps_[i].ability] += w[i];
        m.role[set_->roles[hyps_[i].role].name] += w[i];
    }
    return m;
}

}  // namespace battle
