#include "bot/search/learned_eval.h"

#include <algorithm>
#include <cmath>

#include "bot/search/learned_eval_weights.h"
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

double learnedEval(const SimState& s, const data::Dex& dex) {
    const EvalFeatures f = evalFeatures(s, dex);
    double score = 0;
    for (size_t i = 0; i < kEvalFeatures; ++i) score += kLearnedWeights[i] * f[i];
    return score;
}

}  // namespace bot::search
