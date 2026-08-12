// SmartAgent: sampled opponent worlds for the MCTS.
// Split from smart_agent.cpp; pure relocation.

#include "bot/agent/smart_agent.h"

#include <utility>

#include "battle/opponent_model.h"
#include "bot/search/search.h"
#include "bot/agent/smart_agent_internal.h"
#include "util/ids.h"

namespace bot {

search::SimState SmartAgent::sampleWorld(const search::SimState& sim,
                                         const battle::BattleState& state, int w) {
    search::SimState world = sim;
    for (size_t i = 0; i < world.them.mons.size() && i < state.opponentTeam().size();
         ++i) {
        const auto& obs = state.opponentTeam()[i];
        // A transformed mon (Imposter Ditto) IS our copied mon: the root sim
        // already carries the copied moveset, stats and item override.
        // Resampling from its own randbats role here — Ditto's sole pool is
        // {Transform} — replaced that override in EVERY searched world, so the
        // whole search read a full-stats copy of our own sweeper as harmless
        // and stayed in losing matchups. Leave the root override untouched.
        if (!obs.transformedInto.empty()) continue;
        const battle::PredictedSet p = battle::predictSet(obs, dex_);
        auto& mon = world.them.mons[i];
        if (obs.item.empty() && !p.possibleItems.empty()) {
            mon.c.item = p.possibleItems[std::uniform_int_distribution<size_t>(
                0, p.possibleItems.size() - 1)(rng_)];
        }
        if (obs.ability.empty() && !p.possibleAbilities.empty()) {
            mon.c.ability = p.possibleAbilities[std::uniform_int_distribution<size_t>(
                0, p.possibleAbilities.size() - 1)(rng_)];
        }
        // Concrete 4-move set drawn from ONE compatible role's pool,
        // seeded with the revealed moves. Filling from the cross-role
        // union built sets no real mon runs, and pinning the whole
        // pool of >4-move roles made every sampled world identical.
        const std::vector<std::string> moves = battle::sampleMoveset(obs, dex_, rng_);
        if (!moves.empty()) mon.moves = moves;  // PP-filtered at the source

        // Opponent tera: model their un-spent tera in AT MOST one of
        // the K sampled worlds, on the active mon only, so their real
        // current typing dominates the aggregated policy (audit: a
        // speculative defensive tera flipped our move choice twice).
        if (w == 0 && !world.them.teraUsed && i == world.them.active &&
            obs.teraType.empty() && !p.possibleTeraTypes.empty()) {
            mon.pendingTeraType = p.possibleTeraTypes[std::uniform_int_distribution<size_t>(
                0, p.possibleTeraTypes.size() - 1)(rng_)];
            world.them.teraAvailable = true;
        }
    }
    // Zoroark Illusion (minimum viable): while their team still has
    // unrevealed slots and no Zoroark form has been revealed, ONE
    // sampled world models "the active" as that Zoroark — otherwise
    // Illusion is a permanent blind spot and gKOs walk into the
    // wrong typing.
    if (w == 1 && sim.them.hiddenCount > 0 && !world.them.mons.empty() &&
        !world.them.mons[world.them.active].fainted()) {
        const char* zoroId = nullptr;
        for (const char* z : {"zoroarkhisui", "zoroark"}) {
            if (!dex_.randbats(z)) continue;
            bool revealed = false;
            for (const auto& obs : state.opponentTeam()) {
                if (util::toId(obs.species) == z) revealed = true;
            }
            if (!revealed) {
                zoroId = z;
                break;
            }
        }
        const data::Species* zs = zoroId ? dex_.species(zoroId) : nullptr;
        const data::RandbatsSet* zset = zoroId ? dex_.randbats(zoroId) : nullptr;
        if (zs && zset) {
            auto& active = world.them.mons[world.them.active];
            search::SimMon zoro;
            zoro.c.level = zset->level;
            zoro.c.species = zs->name;
            zoro.c.types = zs->types;
            zoro.c.stats = battle::calc::estimateRandbatsStats(zs->baseStats, zset->level);
            zoro.c.nfe = zs->nfe;
            zoro.c.weightKg = zs->weightkg;
            zoro.c.ability = "illusion";
            zoro.c.hpPercent = active.c.hpPercent;  // what the fake shows
            zoro.c.boosts = active.c.boosts;
            zoro.c.status = active.c.status;
            zoro.moves = zset->allMoves();
            // Same population as the phantom-bench path below: a sampled role
            // item, and the union threat flags the evaluator reads — an
            // itemless, flagless Zoroark was invisible to the setup/heal/
            // phaze terms and weightless for weight-based damage.
            if (!zset->roles.empty()) {
                const auto& role = zset->roles[std::uniform_int_distribution<size_t>(
                    0, zset->roles.size() - 1)(rng_)];
                if (!role.items.empty()) {
                    zoro.c.item = util::toId(role.items[std::uniform_int_distribution<size_t>(
                        0, role.items.size() - 1)(rng_)]);
                }
            }
            for (const auto& mid : zoro.moves) {
                if (mid == "bodypress") zoro.bodyPressThreat = true;
                if (search::isPhazeMove(mid)) zoro.phazeThreat = true;
                if (mid == "painsplit") zoro.painSplitThreat = true;
                if (search::isSustainedRecoveryId(mid) && mid != "painsplit") {
                    zoro.healThreat = true;
                }
                const data::MoveData* md = dex_.move(mid);
                if (md && md->selfBoostSum > 0) zoro.setupThreat = true;
            }
            world.them.mons[world.them.active] = std::move(zoro);
        }
    }
    // Phantom bench (round 2): give each world a CONCRETE sampled bench
    // for the opponent's unrevealed slots — species/role/tera/moves/
    // ability/item drawn per docs/randbats-generation-rules.md — so
    // their switch rows are real search actions instead of a flat
    // hiddenCount*140 eval term. hiddenCount drops to 0 in the world:
    // the material now stands on the field, and the flat kHidden
    // placeholder is never consulted in a sampled world.
    if (world.them.hiddenCount > 0) {
        const std::vector<battle::SampledOpponent> hidden = battle::sampleHiddenTeam(
            state.opponentTeam(), world.them.hiddenCount, dex_, rng_);
        for (const auto& hm : hidden) {
            search::SimMon m;
            m.c.level = hm.level;
            m.c.species = hm.species;
            if (const data::Species* sp = dex_.species(hm.species)) {
                m.c.types = sp->types;
                m.c.stats = battle::calc::estimateRandbatsStats(sp->baseStats, hm.level);
                m.c.nfe = sp->nfe;
                m.c.weightKg = sp->weightkg;
            }
            m.c.ability = hm.ability;
            m.c.item = hm.item;
            m.pendingTeraType = hm.teraType;
            m.moves = hm.moves;
            for (const auto& mid : m.moves) {
                if (mid == "bodypress") m.bodyPressThreat = true;
                if (search::isPhazeMove(mid)) m.phazeThreat = true;
                if (mid == "painsplit") m.painSplitThreat = true;
                // Allowlist (sustained: Wish counts), not md->heals: drain
                // moves aren't recovery.
                if (search::isSustainedRecoveryId(mid) && mid != "painsplit") {
                    m.healThreat = true;
                }
                const data::MoveData* md = dex_.move(mid);
                if (!md) continue;
                if (md->selfBoostSum > 0) m.setupThreat = true;
            }
            world.them.mons.push_back(std::move(m));
        }
        world.them.hiddenCount -= static_cast<int>(hidden.size());
    }
    return world;
}

}  // namespace bot
