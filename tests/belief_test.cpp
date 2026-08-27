// OpponentBelief (src/battle/opponent_belief.*): one case per update rule,
// each with its mutation guard (the opposite evidence leaves the
// distribution alone / moves it the other way), plus the construction and
// sampling invariants. Species are picked from the data at run time so the
// suite survives a set refresh.
#include <cmath>
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "battle/calc.h"
#include "battle/opponent_belief.h"
#include "check.h"
#include "util/ids.h"

using battle::BeliefSource;
using battle::ObservedPokemon;
using battle::OpponentBelief;

namespace {

double sum(const std::vector<double>& v) {
    double s = 0;
    for (double x : v) s += x;
    return s;
}

double at(const std::map<std::string, double>& m, const std::string& k) {
    const auto it = m.find(k);
    return it == m.end() ? 0.0 : it->second;
}

bool roleHasItem(const data::RandbatsRole& r, const char* id) {
    for (const auto& i : r.items) {
        if (util::toId(i) == id) return true;
    }
    return false;
}

// A species with >= 2 roles where some role carries `item` and some does not.
std::string speciesWithItemSplit(const char* item, int minRoles = 2) {
    std::vector<std::string> names;
    for (const auto& [id, set] : testDex().allRandbats()) names.push_back(id);
    std::sort(names.begin(), names.end());  // deterministic pick
    for (const auto& id : names) {
        const data::RandbatsSet& set = *testDex().randbats(id);
        if (static_cast<int>(set.roles.size()) < minRoles) continue;
        bool with = false, without = false;
        for (const auto& r : set.roles) (roleHasItem(r, item) ? with : without) = true;
        if (with && without) return id;
    }
    return "";
}

ObservedPokemon observed(const std::string& species) {
    ObservedPokemon mon;
    if (const data::Species* sp = testDex().species(species))
        mon.species = sp->name;
    else
        mon.species = species;
    mon.details = mon.species + ", L80";
    mon.active = true;
    return mon;
}

battle::calc::Combatant combatantOf(const std::string& species, int level) {
    battle::calc::Combatant c;
    const data::Species* sp = testDex().species(species);
    c.species = sp ? sp->name : species;
    c.level = level;
    if (sp) {
        c.types = sp->types;
        c.stats = battle::calc::estimateRandbatsStats(sp->baseStats, level);
        c.weightKg = sp->weightkg;
        c.nfe = sp->nfe;
    }
    return c;
}

}  // namespace

TEST_CASE(construction_prior_sums_to_one_and_matches_the_generator) {
    const std::string id = speciesWithItemSplit("choiceband");
    CHECK(!id.empty());
    OpponentBelief b(id, testDex());
    CHECK(b.valid());
    const std::vector<double> w = b.weights();
    CHECK(w.size() == b.hypotheses().size());
    CHECK(std::fabs(sum(w) - 1.0) < 1e-9);
    // Role marginal uniform over the roles (the generator's role prior).
    const auto m = b.marginals();
    const data::RandbatsSet& set = *testDex().randbats(id);
    for (const auto& r : set.roles) {
        CHECK(std::fabs(at(m.role, r.name) - 1.0 / static_cast<double>(set.roles.size())) < 1e-9);
    }
    // Item marginal within a role uniform over its list.
    const data::RandbatsRole& r0 = set.roles[0];
    if (r0.items.size() > 1) {
        double first = -1;
        for (const auto& item : r0.items) {
            double p = 0;
            for (size_t i = 0; i < w.size(); ++i) {
                const auto& h = b.hypotheses()[i];
                if (h.role == 0 && h.item == util::toId(item)) p += w[i];
            }
            if (first < 0) first = p;
            CHECK(std::fabs(p - first) < 1e-9);
        }
    }
    // A species without data is inert, not a crash.
    OpponentBelief none("NotAPokemon", testDex());
    CHECK(!none.valid());
    CHECK(none.weights().empty());
    ObservedPokemon mon = observed("NotAPokemon");
    none.onReveal(mon);
    none.onClicks(mon);
    CHECK(none.marginals().item.empty());
}

TEST_CASE(reveal_zeroes_incompatible_hypotheses_and_relaxes_contradictions) {
    const std::string id = speciesWithItemSplit("choiceband");
    const data::RandbatsSet& set = *testDex().randbats(id);
    OpponentBelief b(id, testDex());
    ObservedPokemon mon = observed(id);
    // Item reveal: only Choice Band hypotheses survive.
    battle::BattleState::noteItem(mon, "choiceband");
    b.onReveal(mon);
    auto m = b.marginals();
    CHECK(std::fabs(at(m.item, "choiceband") - 1.0) < 1e-9);
    for (const auto& r : set.roles) {
        if (!roleHasItem(r, "choiceband")) CHECK(at(m.role, r.name) == 0.0);
    }
    CHECK(b.changes(BeliefSource::Reveal) == 1);
    // Idempotent: the same evidence again changes nothing.
    b.onReveal(mon);
    CHECK(b.changes(BeliefSource::Reveal) == 1);
    // Mutation guard: a contradictory item (nothing carries it) relaxes the
    // item constraint instead of leaving an empty belief (S5).
    OpponentBelief c(id, testDex());
    ObservedPokemon bad = observed(id);
    battle::BattleState::noteItem(bad, "notanitem");
    c.onReveal(bad);
    CHECK(std::fabs(sum(c.weights()) - 1.0) < 1e-9);
    CHECK(c.marginals().role.size() == set.roles.size());
    // Move reveal: a move some roles lack zeroes them.
    std::string moveOnlyInSome;
    for (const auto& r : set.roles) {
        for (const auto& mv : r.moves) {
            bool everywhere = true;
            for (const auto& o : set.roles) {
                bool has = false;
                for (const auto& om : o.moves) has = has || om == mv;
                everywhere = everywhere && has;
            }
            if (!everywhere) moveOnlyInSome = mv;
        }
    }
    if (!moveOnlyInSome.empty()) {
        OpponentBelief d(id, testDex());
        ObservedPokemon mv = observed(id);
        mv.moves = {moveOnlyInSome};
        d.onReveal(mv);
        m = d.marginals();
        for (const auto& r : set.roles) {
            bool has = false;
            for (const auto& om : r.moves) has = has || om == moveOnlyInSome;
            if (!has)
                CHECK(at(m.role, r.name) == 0.0);
            else
                CHECK(at(m.role, r.name) > 0.0);
        }
    }
    // Tera reveal: P(tera | role) = 1 / |teraTypes| enters the role weight.
    {
        const data::RandbatsRole* wide = nullptr;
        const data::RandbatsRole* narrow = nullptr;
        for (const auto& r : set.roles) {
            if (r.teraTypes.empty()) continue;
            if (!wide || r.teraTypes.size() > wide->teraTypes.size()) wide = &r;
            if (!narrow || r.teraTypes.size() < narrow->teraTypes.size()) narrow = &r;
        }
        if (wide && narrow && wide != narrow && wide->teraTypes.size() > narrow->teraTypes.size()) {
            std::string shared;
            for (const auto& t : narrow->teraTypes) {
                for (const auto& u : wide->teraTypes) {
                    if (t == u) shared = t;
                }
            }
            if (!shared.empty()) {
                OpponentBelief e(id, testDex());
                ObservedPokemon t = observed(id);
                t.teraType = shared;
                e.onReveal(t);
                m = e.marginals();
                const double ratio = at(m.role, narrow->name) / at(m.role, wide->name);
                const double expected = static_cast<double>(wide->teraTypes.size()) /
                                        static_cast<double>(narrow->teraTypes.size());
                CHECK(std::fabs(ratio - expected) < 1e-9);
            }
        }
    }
}

TEST_CASE(hazard_chip_reads_boots_both_ways) {
    // A species that can hold Boots in some role and something else in another.
    std::string id;
    for (const auto& cand : {speciesWithItemSplit("heavydutyboots")}) id = cand;
    CHECK(!id.empty());
    // Grounded species preferred (no Flying / Levitate / Balloon ambiguity);
    // Stealth Rock on entry settles it regardless.
    OpponentBelief b(id, testDex());
    ObservedPokemon mon = observed(id);
    const double before = at(b.marginals().item, "heavydutyboots");
    CHECK(before > 0 && before < 1);
    mon.enteredWithHazards = true;
    mon.enteredWithStealthRock = true;
    mon.tookEntryHazardDamage = false;
    b.onHazards(mon);
    auto m = b.marginals();
    // Boots (or Magic Guard, indistinguishable) is everything that is left.
    double magicGuard = at(m.ability, "magicguard");
    CHECK(std::fabs(at(m.item, "heavydutyboots") + magicGuard - 1.0) < 1e-9 ||
          at(m.item, "heavydutyboots") == 1.0);
    CHECK(b.changes(BeliefSource::Hazards) == 1);
    // Mutation guard: chip taken -> Boots gone.
    OpponentBelief c(id, testDex());
    mon.tookEntryHazardDamage = true;
    c.onHazards(mon);
    CHECK(at(c.marginals().item, "heavydutyboots") == 0.0);
    // A consumed item is never re-pinned as held (S6).
    OpponentBelief d(id, testDex());
    mon.tookEntryHazardDamage = false;
    mon.noteItemConsumed("sitrusberry");
    d.onHazards(mon);
    CHECK(std::fabs(at(d.marginals().item, "heavydutyboots") - before) < 1e-9);
}

TEST_CASE(clicks_weight_roles_by_move_inclusion_probability) {
    // A species with two roles whose move pools differ in size and share a move.
    std::string id;
    const data::RandbatsRole* big = nullptr;
    const data::RandbatsRole* small = nullptr;
    std::string shared;
    std::vector<std::string> names;
    for (const auto& [sid, set] : testDex().allRandbats()) names.push_back(sid);
    std::sort(names.begin(), names.end());
    for (const auto& sid : names) {
        const data::RandbatsSet& set = *testDex().randbats(sid);
        for (const auto& a : set.roles) {
            for (const auto& c : set.roles) {
                if (a.moves.size() <= c.moves.size() || c.moves.size() < 4) continue;
                for (const auto& mv : a.moves) {
                    for (const auto& cm : c.moves) {
                        if (mv == cm && id.empty()) {
                            id = sid;
                            big = &a;
                            small = &c;
                            shared = mv;
                        }
                    }
                }
            }
        }
        if (!id.empty()) break;
    }
    CHECK(!id.empty());
    if (id.empty()) return;
    OpponentBelief b(id, testDex());
    ObservedPokemon mon = observed(id);
    mon.moves = {shared};
    b.onReveal(mon);
    const auto uniform = b.marginals();
    b.onClicks(mon);
    const auto weighted = b.marginals();
    auto inclusion = [](const data::RandbatsRole& r) {
        const double n = static_cast<double>(r.moves.size());
        return n > 4 ? 4.0 / n : 1.0;  // C(n-1, 3) / C(n, 4) = 4 / n
    };
    const double expected = inclusion(*small) / inclusion(*big);
    const double got = (at(weighted.role, small->name) / at(weighted.role, big->name)) /
                       (at(uniform.role, small->name) / at(uniform.role, big->name));
    CHECK(std::fabs(got - expected) < 1e-9);
    CHECK(expected > 1.0);  // the smaller pool is likelier to have drawn the move
    CHECK(b.changes(BeliefSource::Clicks) == 1);
    // Mutation guard: no revealed moves -> factor 1 everywhere, no change.
    OpponentBelief c(id, testDex());
    c.onClicks(observed(id));
    CHECK(c.changes(BeliefSource::Clicks) == 0);
}

TEST_CASE(damage_band_downweights_items_that_cannot_produce_the_hit) {
    const std::string id = speciesWithItemSplit("choiceband");
    const data::RandbatsSet& set = *testDex().randbats(id);
    // A physical move with power in a Choice Band role.
    const data::MoveData* md = nullptr;
    for (const auto& r : set.roles) {
        if (!roleHasItem(r, "choiceband")) continue;
        for (const auto& mv : r.moves) {
            const data::MoveData* m = testDex().move(mv);
            if (m && m->category == data::MoveCategory::Physical && m->basePower >= 70 &&
                m->expectedHits == 1 && !m->willCrit && (!md || m->basePower > md->basePower)) {
                md = m;
            }
        }
    }
    CHECK(md != nullptr);
    if (!md) return;
    OpponentBelief b(id, testDex());
    battle::DamageObservation obs;
    obs.move = md;
    obs.attacker = combatantOf(id, set.level > 0 ? set.level : 80);
    obs.defenders = {combatantOf("Garganacl", 82)};
    // Per-hypothesis bands, computed through the same public calc.
    double cbHi = -1;
    std::vector<double> hi(b.hypotheses().size());
    for (size_t i = 0; i < b.hypotheses().size(); ++i) {
        const auto& h = b.hypotheses()[i];
        battle::calc::Combatant a = obs.attacker;
        a.item = h.item;
        a.ability = h.ability;
        a.stats = battle::calc::estimateRandbatsStats(testDex().species(id)->baseStats, a.level,
                                                      set.roles[h.role]);
        hi[i] = battle::calc::estimateDamage(a, obs.defenders[0], *md, testDex()).maxPercent;
        if (h.item == "choiceband") cbHi = std::max(cbHi, hi[i]);
    }
    CHECK(cbHi > 0);
    // Observe a hit at the Band's ceiling: everything whose band stops short
    // is down-weighted by kDamageMiss, the Band survives at full weight.
    obs.hpBefore = 100;
    obs.hpAfter = 100 - (cbHi - 0.5);
    const auto before = b.weights();
    b.onDamage(obs, testDex());
    const auto after = b.weights();
    bool sawMiss = false;
    for (size_t i = 0; i < after.size(); ++i) {
        const bool miss = hi[i] + OpponentBelief::kDamageTolerance < cbHi - 0.5;
        if (miss) sawMiss = true;
        const double ratio = (after[i] / before[i]);
        // Relative weight vs the Band: miss -> x kDamageMiss.
        double cbRatio = 0;
        for (size_t j = 0; j < after.size(); ++j) {
            if (b.hypotheses()[j].item == "choiceband" && hi[j] == cbHi)
                cbRatio = after[j] / before[j];
        }
        if (miss)
            CHECK(std::fabs(ratio / cbRatio - OpponentBelief::kDamageMiss) < 1e-9);
        else
            CHECK(std::fabs(ratio / cbRatio - 1.0) < 1e-9);
    }
    CHECK(sawMiss);
    CHECK(at(b.marginals().item, "choiceband") >
          at(OpponentBelief(id, testDex()).marginals().item, "choiceband"));
    CHECK(b.changes(BeliefSource::Damage) == 1);
    // Mutation guard: a tiny observed hit sits inside every band's reach
    // only if below every minimum... a hit inside ALL bands changes nothing:
    // use a KO observation with hpBefore below every band's top.
    OpponentBelief c(id, testDex());
    double minHi = 1e9;
    for (double x : hi) minHi = std::min(minHi, x);
    battle::DamageObservation ko = obs;
    ko.hpBefore = std::max(1.0, minHi - 2.0);
    ko.hpAfter = 0;
    c.onDamage(ko, testDex());
    CHECK(c.changes(BeliefSource::Damage) == 0);
    // And a zero-damage line is not an observation.
    battle::DamageObservation none = obs;
    none.hpAfter = none.hpBefore;
    c.onDamage(none, testDex());
    CHECK(c.changes(BeliefSource::Damage) == 0);
}

TEST_CASE(turn_order_reads_scarf_from_speed_bands) {
    const std::string id = speciesWithItemSplit("choicescarf");
    CHECK(!id.empty());
    const data::RandbatsSet& set = *testDex().randbats(id);
    OpponentBelief b(id, testDex());
    battle::TurnOrderObservation obs;
    obs.attacker = combatantOf(id, set.level > 0 ? set.level : 80);
    const double neutral = battle::calc::effectiveSpeed(obs.attacker, false);
    // They moved first while we are known to be faster than their neutral
    // speed but slower than a Scarfed one: non-Scarf hypotheses lose.
    obs.theyMovedFirst = true;
    obs.ourSpeedMin = obs.ourSpeedMax = neutral * 1.2;
    const double scarfBefore = at(b.marginals().item, "choicescarf");
    b.onTurnOrder(obs);
    const auto m = b.marginals();
    CHECK(at(m.item, "choicescarf") > scarfBefore);
    const auto w = b.weights();
    for (size_t i = 0; i < w.size(); ++i) {
        const auto& h = b.hypotheses()[i];
        // Any hypothesis without a speed source is exactly kSpeedMiss down
        // relative to a Scarf one of the same prior.
        if (h.item == "choicescarf") continue;
        battle::calc::Combatant c = obs.attacker;
        c.item = h.item;
        c.ability = h.ability;
        c.stats = battle::calc::estimateRandbatsStats(testDex().species(id)->baseStats, c.level,
                                                      set.roles[h.role]);
        if (battle::calc::effectiveSpeed(c, false) >= obs.ourSpeedMin) continue;
        for (size_t j = 0; j < w.size(); ++j) {
            const auto& s = b.hypotheses()[j];
            if (s.item == "choicescarf" && s.role == h.role && s.ability == h.ability) {
                CHECK(std::fabs((w[i] / w[j]) / (h.prior / s.prior) - OpponentBelief::kSpeedMiss) <
                      1e-9);
            }
        }
    }
    CHECK(b.changes(BeliefSource::TurnOrder) == 1);
    // Mutation guard: they moved SECOND against the same band -> the Scarf
    // hypotheses are the ones contradicted.
    OpponentBelief c(id, testDex());
    obs.theyMovedFirst = false;
    c.onTurnOrder(obs);
    CHECK(at(c.marginals().item, "choicescarf") < scarfBefore);
    // An unknown band (offline, our speed could be anything) is no evidence.
    OpponentBelief d(id, testDex());
    obs.theyMovedFirst = true;
    obs.ourSpeedMin = 0;
    obs.ourSpeedMax = 1e9;
    d.onTurnOrder(obs);
    CHECK(d.changes(BeliefSource::TurnOrder) == 0);
}

TEST_CASE(sampling_follows_the_weights) {
    const std::string id = speciesWithItemSplit("choiceband");
    OpponentBelief b(id, testDex());
    ObservedPokemon mon = observed(id);
    battle::BattleState::noteItem(mon, "choiceband");
    b.onReveal(mon);
    std::mt19937 rng(7);
    std::map<size_t, int> counts;
    for (int i = 0; i < 2000; ++i) ++counts[b.sample(rng)];
    const auto w = b.weights();
    for (const auto& [i, n] : counts) {
        CHECK(b.hypotheses()[i].item == "choiceband");
        CHECK(w[i] > 0);
        // Within sampling noise of the weight (2000 draws, 5 sd).
        CHECK(std::fabs(n / 2000.0 - w[i]) < 5 * std::sqrt(w[i] * (1 - w[i]) / 2000.0) + 1e-3);
    }
}

int main(int argc, char** argv) {
    const auto dex = loadDexOrFail(argc, argv);
    if (!dex) return 1;
    g_testDex = &*dex;
    return runRegisteredCases("belief", argc, argv);
}
