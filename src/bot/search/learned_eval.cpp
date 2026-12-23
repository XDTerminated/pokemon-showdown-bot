#include "bot/search/learned_eval.h"

#include <algorithm>
#include <cmath>

#include "bot/search/learned_eval_weights.h"
#include "bot/search/plan_eval_weights.h"
#include "bot/search/search_internal.h"

namespace bot::search {

static_assert(kLearnedWeights.size() == kEvalFeatures, "refit: tools/ml/fit_eval.py");

namespace {

constexpr float kStageCurve[7] = {0, 1.0f, 2.0f, 2.5f, 3.0f, 3.15f, 3.3f};
float stageValue(int stage) {
    const float v = kStageCurve[std::min(std::abs(stage), 6)];
    return stage >= 0 ? v : -v;
}

// Statuses the holder profits from (Guts class, Poison Heal, Magic Guard).
bool wantsStatus(const SimMon& m) {
    const data::AbilityId a = m.c.ability;
    const data::Status st = m.c.status;
    if (a == "guts" || a == "marvelscale" || a == "quickfeet") return st != data::Status::Frz;
    if (st == data::Status::Tox || st == data::Status::Psn) {
        return a == "poisonheal" || a == "toxicboost" || a == "magicguard";
    }
    return st == data::Status::Brn && a == "magicguard";
}

// Adds one side's features to `f`, scaled by `sign` (+1 ours, -1 theirs).
void addSide(EvalFeatures& f, float sign, const SimState& s, bool ours, const data::Dex& dex) {
    const SimSide& side = s.side(ours);
    size_t k = 0;
    const auto put = [&](double v) { f[k++] += sign * static_cast<float>(v); };

    int alive = 0, item = 0, par = 0, brnPhys = 0, brnOther = 0, tox = 0, psn = 0, slp = 0, frz = 0;
    int wanted = 0, spikes = 0, tspikes = 0, web = 0;
    double hp = 0, lowHalf = 0, rocks = 0;
    for (const SimMon& m : side.mons) {
        if (m.fainted()) continue;
        ++alive;
        hp += m.c.hpPercent / 100.0;
        lowHalf += std::min(m.c.hpPercent, 50) / 50.0;
        item += !m.c.itemGone;
        if (m.c.status != data::Status::None) {
            if (wantsStatus(m)) {
                ++wanted;
            } else {
                switch (m.c.status) {
                    case data::Status::Par: ++par; break;
                    case data::Status::Brn:
                        ++(m.c.stats.atk >= m.c.stats.spa ? brnPhys : brnOther);
                        break;
                    case data::Status::Tox: ++tox; break;
                    case data::Status::Psn: ++psn; break;
                    case data::Status::Slp: ++slp; break;
                    case data::Status::Frz: ++frz; break;
                    default: break;
                }
            }
        }
        if (m.c.heldItem() == "heavydutyboots") continue;
        const bool magicGuard = m.c.ability == "magicguard";
        if (side.cond.stealthRock && !magicGuard) {
            rocks += dex.effectiveness(data::Type::Rock, effectiveTypes(m.c));
        }
        if ((side.cond.spikes > 0 || side.cond.toxicSpikes > 0 || side.cond.stickyWeb) &&
            isGrounded(m)) {
            if (!magicGuard) spikes += side.cond.spikes;
            const data::TypeList types = effectiveTypes(m.c);
            if (m.c.status == data::Status::None && !hasType(types, data::Type::Poison) &&
                !hasType(types, data::Type::Steel)) {
                tspikes += side.cond.toxicSpikes;
            }
            web += side.cond.stickyWeb;
        }
    }
    put(alive);
    put(hp);
    put(lowHalf);
    put(item);
    put(par);
    put(brnPhys);
    put(brnOther);
    put(tox);
    put(psn);
    put(slp);
    put(frz);
    put(wanted);

    const SimMon& a = side.mons[side.active];
    const bool up = !a.fainted();
    const double survival = up ? std::min(1.0, a.c.hpPercent / 50.0) : 0.0;
    put(survival * stageValue(a.c.boosts.atk));
    put(survival * stageValue(a.c.boosts.spa));
    put(survival * stageValue(a.c.boosts.spe));
    put(survival * stageValue(a.c.boosts.def));
    put(survival * stageValue(a.c.boosts.spd));
    put(up && a.substitute);
    put(up && a.leechSeed);
    put(up && a.confused);
    put(rocks);
    put(spikes);
    put(tspikes);
    put(web);
    put(side.cond.reflect);
    put(side.cond.lightScreen);
    put(side.cond.auroraVeil);
    put(side.cond.tailwind);
    put(side.teraUsed);
    put(up ? a.c.hpPercent / 100.0 : 0.0);

    // The actives' matchup: what our best hit takes of their remaining HP,
    // and who swings first.
    const SimSide& other = s.other(ours);
    const SimMon& t = other.mons[other.active];
    double hit = 0;
    bool faster = false;
    if (up && !t.fainted()) {
        battle::calc::DamageContext ctx = fieldContext(s);
        ctx.defenderSide = &other.cond;
        hit = std::min(1.0, battle::calc::bestExpectedDamage(a.c, t.c, a.moves, dex, ctx) /
                                std::max(1, t.c.hpPercent));
        const double mine =
            battle::calc::effectiveSpeed(a.c, side.cond.tailwind, s.weather, s.terrain);
        const double theirs =
            battle::calc::effectiveSpeed(t.c, other.cond.tailwind, s.weather, s.terrain);
        faster = s.trickRoomTurns > 0 ? mine < theirs : mine > theirs;
    }
    put(hit);
    put(hit >= 1.0);
    put(faster);
    put(faster && hit >= 1.0);
    put(alive == 1);
    put(up && a.c.teraType != data::Type::None);
}

}  // namespace

EvalFeatures evalFeatures(const SimState& s, const data::Dex& dex) {
    EvalFeatures f{};
    addSide(f, 1.0f, s, true, dex);
    addSide(f, -1.0f, s, false, dex);
    return f;
}

PlanFeatures planFeatures(const SimState& s, const data::Dex& dex) {
    PlanFeatures f{};
    double hp[2] = {0, 0};
    int alive[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
        for (const SimMon& m : s.side(i == 0).mons) {
            alive[i] += !m.fainted();
            hp[i] += m.c.hpPercent / 100.0;
        }
    }
    if (alive[0] == 0 || alive[1] == 0) return f;
    // dmg[i][x][y]: the best expected hit of side i's mon x on the other's y.
    const auto hitOf = [&](int i, const SimMon& a, const SimMon& t) {
        battle::calc::DamageContext ctx = fieldContext(s);
        ctx.defenderSide = &s.side(i != 0).cond;
        return battle::calc::bestExpectedDamage(a.c, t.c, a.moves, dex, ctx);
    };
    const auto speedOf = [&](int i, const SimMon& m) {
        const double v = battle::calc::effectiveSpeed(m.c, s.side(i == 0).cond.tailwind, s.weather,
                                                      s.terrain);
        return s.trickRoomTurns > 0 ? -v : v;
    };
    const auto turns = [](double dmg, int left) {
        return dmg <= 0 ? 9.0 : std::min(9.0, std::ceil(left / dmg));
    };
    for (int i = 0; i < 2; ++i) {
        const float sign = i == 0 ? 1.0f : -1.0f;
        const SimSide& side = s.side(i == 0);
        const SimSide& other = s.side(i != 0);
        double wins = 0, margin = 0, hits = 0, kos = 0, fast = 0, best = 0;
        std::array<bool, 12> covered{};
        int recovery = 0, setup = 0, removal = 0, regen = 0;
        for (const SimMon& a : side.mons) {
            if (a.fainted()) continue;
            double mine = 0;
            for (size_t j = 0; j < other.mons.size(); ++j) {
                const SimMon& t = other.mons[j];
                if (t.fainted()) continue;
                const double give = hitOf(i, a, t), take = hitOf(1 - i, t, a);
                const double n = turns(give, t.c.hpPercent), m = turns(take, a.c.hpPercent);
                const bool faster = speedOf(i, a) > speedOf(1 - i, t);
                const bool win = n < m || (n == m && faster && n < 9);
                mine += win;
                margin += std::clamp((m - n) / 4.0, -1.0, 1.0);
                hits += std::min(1.0, give / std::max(1, t.c.hpPercent));
                kos += n <= 1;
                fast += faster;
                if (win && j < covered.size()) covered[j] = true;
            }
            wins += mine;
            best = std::max(best, mine);
            bool heals = false, boosts = false, clears = false;
            for (const data::MoveId id : a.moves) {
                const data::MoveData* m = dex.move(id);
                heals = heals || (m && m->heals && m->category == data::MoveCategory::Status);
                boosts = boosts || isSetupMoveId(id);
                clears = clears || id == "rapidspin" || id == "defog" || id == "mortalspin" ||
                         id == "tidyup" || id == "courtchange";
            }
            recovery += heals;
            setup += boosts;
            removal += clears;
            regen += a.c.ability == "regenerator";
        }
        const double pairs = alive[0] * alive[1];
        const bool hazards = side.cond.stealthRock || side.cond.spikes > 0 ||
                             side.cond.toxicSpikes > 0 || side.cond.stickyWeb;
        const double v[] = {wins / pairs,
                            std::count(covered.begin(), covered.end(), true) /
                                static_cast<double>(alive[1 - i]),
                            best / alive[1 - i],
                            margin / pairs,
                            hits / pairs,
                            kos / pairs,
                            fast / pairs,
                            alive[i] / static_cast<double>(alive[0] + alive[1]),
                            hp[i] / (hp[0] + hp[1]),
                            static_cast<double>(recovery),
                            static_cast<double>(setup),
                            hazards && removal > 0 ? 1.0 : 0.0,
                            static_cast<double>(regen),
                            recovery / static_cast<double>(alive[i])};
        static_assert(std::size(v) == kPlanFeatureNames.size());
        for (size_t k = 0; k < std::size(v); ++k) f[k] += sign * static_cast<float>(v[k]);
    }
    return f;
}

double planEval(const SimState& s, const data::Dex& dex) {
    const EvalFeatures f = evalFeatures(s, dex);
    const PlanFeatures g = planFeatures(s, dex);
    double score = 0;
    for (size_t i = 0; i < f.size(); ++i) score += kPlanWeights[i] * f[i];
    for (size_t i = 0; i < g.size(); ++i) score += kPlanWeights[f.size() + i] * g[i];
    return score;
}

double learnedEval(const SimState& s, const data::Dex& dex) {
    const EvalFeatures f = evalFeatures(s, dex);
    double score = 0;
    for (size_t i = 0; i < kEvalFeatures; ++i) score += kLearnedWeights[i] * f[i];
    return score;
}

}  // namespace bot::search
