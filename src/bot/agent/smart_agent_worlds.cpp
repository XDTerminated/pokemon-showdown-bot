// SmartAgent: sampled opponent worlds for the MCTS.
// Split from smart_agent.cpp; pure relocation.

#include <algorithm>
#include <utility>

#include "battle/belief_tracker.h"
#include "battle/opponent_model.h"
#include "bot/agent/smart_agent.h"
#include "bot/agent/smart_agent_internal.h"
#include "bot/search/search.h"
#include "util/ids.h"

namespace bot {

search::SimState SmartAgent::sampleWorld(const search::SimState& sim,
                                         const battle::BattleState& state, int w,
                                         search::RootContext* ctx) {
    search::SimState world = sim;
    double weight = 1.0;  // product of the revealed mons' draw likelihoods
    // An inflicted sleep lasts 1-3 lost turns, equally likely: draw what is
    // left of it given the turns already served.
    for (search::SimSide* side : {&world.us, &world.them}) {
        for (search::SimMon& mon : side->mons) {
            if (mon.c.status != data::Status::Slp || mon.sleepServed < 0) continue;
            const int most = std::max(1, 4 - mon.sleepServed);
            const int least = mon.sleepServed == 0 ? 2 : 1;
            mon.sleepTurns = std::uniform_int_distribution<int>(std::min(least, most), most)(rng_);
        }
    }
    // What this world drew per revealed mon (log-only: DecisionReadout::worldSets).
    std::vector<DecisionReadout::WorldSet> sets;
    if (worldSets_.size() <= static_cast<size_t>(w)) worldSets_.resize(w + 1);
    for (size_t i = 0; i < world.them.mons.size() && i < state.opponentTeam().size(); ++i) {
        const auto& obs = state.opponentTeam()[i];
        sets.push_back(
            {obs.species, "", world.them.mons[i].c.item.str(), world.them.mons[i].c.ability.str()});
        // A transformed mon (Imposter Ditto) IS our copied mon: the root sim
        // already carries the copied moveset, stats and item override.
        // Resampling from its own randbats role here — Ditto's sole pool is
        // {Transform} — replaced that override in EVERY searched world, so the
        // whole search read a full-stats copy of our own sweeper as harmless
        // and stayed in losing matchups. Leave the root override untouched.
        if (!obs.transformedInto.empty()) continue;
        const battle::PredictedSet p = predictFor(obs);
        auto& mon = world.them.mons[i];
        // One role draws the set, the ability AND the item together (the
        // generator's order); a knocked-off / consumed item is never
        // re-issued (mon.c.itemGone — the root builder's contract).
        const battle::TeamDetails team = battle::teamDetailsOf(state.opponentTeam(), &obs);
        battle::SampledRevealed drawn;
        if (const battle::OpponentBelief* belief = beliefOf(obs, state)) {
            // gate_belief: the (role, item, ability) hypothesis comes from
            // the live belief (reveals x hazards x damage bands x turn
            // order), the moves from the generator's builder for that role.
            // The belief IS the proposal, so the importance weight is 1 —
            // the worlds are averaged uniformly (Step 3's likelihood weight
            // corrected the uniform-over-roles proposal, which is gone).
            const battle::BeliefHypothesis& h = belief->hypotheses()[belief->sample(rng_)];
            const data::RandbatsRole& role = belief->roleOf(h);
            drawn.role = role.name;
            drawn.item = obs.item.empty() ? h.item : obs.item;
            drawn.ability = obs.ability.empty() ? h.ability : obs.ability;
            drawn.moves = battle::sampleRoleMoves(obs, role, dex_, rng_, &team);
            drawn.likelihood = 1.0;
        } else {
            drawn = battle::sampleRevealedSet(obs, dex_, rng_, &team);
        }
        weight *= drawn.likelihood;
        if (!drawn.moves.empty()) mon.moves = drawn.moves;  // PP-filtered at the source
        if (mon.c.ability.empty() && !drawn.ability.empty()) mon.c.ability = drawn.ability;
        // Regenerator and Natural Cure work as the mon leaves, and the log says
        // nothing until it comes back: the last HP and status seen are stale.
        if (!obs.active && !obs.fainted) {
            if (mon.c.ability == "regenerator") {
                mon.c.hpPercent = std::min(100, mon.c.hpPercent + 33);
            } else if (mon.c.ability == "naturalcure") {
                mon.c.status = data::Status::None;
                mon.sleepTurns = 0;
                mon.sleepServed = -1;
            }
        }
        // The root's damage-pessimism item is a guess, not a reveal: each
        // world draws its own item from the role it sampled (S1). Only an
        // observed item (obs.item, which sampleRevealedSet returns as-is)
        // stays fixed across worlds.
        if ((mon.c.item.empty() || mon.itemPessimistic) && !mon.c.itemGone && !drawn.item.empty()) {
            mon.c.item = drawn.item;
            mon.itemPessimistic = false;
        }
        if (drawn.itemless && obs.item.empty() && !mon.c.itemGone) {
            mon.c.item = "";
            mon.c.itemGone = true;
            mon.itemPessimistic = false;
        }
        // No Speed with Trick Room, no Attack without a physical move ...
        if (drawn.stats.hp > 0) {
            mon.c.stats = battle::generatedStats(mon.c.species.str(), mon.c.level, drawn.moves,
                                                 mon.c.ability.str(), mon.c.item.str(), dex_);
        }
        // World-local Choice lock: a world that drew a Choice item for the
        // active is locked into the move it already clicked this stay; a
        // world that drew Boots for the same reveals keeps the full set. The
        // root sets the lock only from a revealed item.
        if (obs.active && mon.choiceLock.empty() && search::isChoiceItem(mon.c.item) &&
            !obs.lastMove.empty() && !obs.itemNewSinceMove) {
            mon.choiceLock = obs.lastMove;
        }
        sets.back() = {obs.species, drawn.role, mon.c.item.str(), mon.c.ability.str()};

        // Opponent tera: model their un-spent tera in AT MOST one of
        // the K sampled worlds, on the active mon only, so their real
        // current typing dominates the aggregated policy (audit: a
        // speculative defensive tera flipped our move choice twice).
        // gate_opp_tera: any revealed mon, in every world.
        if ((gates_.oppTera || (w == 0 && i == world.them.active)) && !world.them.teraUsed &&
            obs.teraType.empty() &&
            !p.possibleTeraTypes.empty()) {
            mon.pendingTeraType =
                data::typeFromName(p.possibleTeraTypes[std::uniform_int_distribution<size_t>(
                    0, p.possibleTeraTypes.size() - 1)(rng_)]);
            world.them.teraAvailable = true;
        }
    }
    // Zoroark Illusion (minimum viable): while their team still has
    // unrevealed slots and no Zoroark FAMILY member has been revealed (the
    // generator allows one per family: a revealed Zoroark-Hisui rules the
    // Unova one out too, S9), ONE sampled world models "the active" as that
    // Zoroark — otherwise Illusion is a permanent blind spot and gKOs walk
    // into the wrong typing. The world is only built when a Zoroark set is
    // STRICTLY compatible with everything the active has revealed (moves,
    // item, ability, tera — anyRoleCompatible, not the relaxed predictSet):
    // an active that has shown Earthquake, Rough Skin or a Frisked Rocky
    // Helmet is provably not a Zoroark, and that world was 1/8 of the budget
    // spent on a falsehood. The Zoroark then counts as a revealed family for
    // the phantom bench below (no second Zoroark), and the DISGUISE species
    // — the real last-slot teammate Illusion copies — stays on the bench.
    std::vector<battle::ObservedPokemon> revealedForBench = state.opponentTeam();
    if (w == 1 && sim.them.hiddenCount > 0 && !world.them.mons.empty() &&
        !world.them.mons[world.them.active].fainted() &&
        world.them.active < state.opponentTeam().size()) {
        const battle::ObservedPokemon& activeObs = state.opponentTeam()[world.them.active];
        bool familyRevealed = false;
        for (const auto& obs : state.opponentTeam()) {
            if (util::toId(obs.species).rfind("zoroark", 0) == 0) familyRevealed = true;
        }
        const char* zoroId = nullptr;
        for (const char* z : {"zoroarkhisui", "zoroark"}) {
            if (familyRevealed || !dex_.randbats(z) || !dex_.species(z)) continue;
            // Compatibility: the active's reveals, re-attributed to Zoroark.
            battle::ObservedPokemon asZoro = activeObs;
            asZoro.species = dex_.species(z)->name;
            if (asZoro.ability == "illusion") asZoro.ability.clear();
            if (!battle::anyRoleCompatible(asZoro, dex_)) continue;
            zoroId = z;
            break;
        }
        const data::Species* zs = zoroId ? dex_.species(zoroId) : nullptr;
        const data::RandbatsSet* zset = zoroId ? dex_.randbats(zoroId) : nullptr;
        if (zs && zset) {
            auto& active = world.them.mons[world.them.active];
            // The disguise is a real teammate: keep it as a fresh bench mon
            // (Illusion copies the last party slot, whose true HP / status
            // we have never seen) in the hidden slot the Zoroark occupies.
            search::SimMon disguise = active;
            disguise.c.hpPercent = 100;
            disguise.c.status = data::Status::None;
            disguise.c.boosts = {};
            disguise.choiceLock.clear();
            disguise.pendingTeraType = data::Type::None;
            battle::ObservedPokemon asZoro = activeObs;
            asZoro.species = zs->name;
            if (asZoro.ability == "illusion") asZoro.ability.clear();
            const battle::SampledRevealed drawn = battle::sampleRevealedSet(asZoro, dex_, rng_);
            weight *= drawn.likelihood;
            search::SimMon zoro;
            zoro.c.level = zset->level;
            zoro.c.species = zs->name;
            zoro.c.types = zs->types;
            zoro.c.stats = drawn.stats.hp > 0
                               ? drawn.stats
                               : battle::calc::estimateRandbatsStats(zs->baseStats, zset->level);
            zoro.c.nfe = zs->nfe;
            zoro.c.weightKg = zs->weightkg;
            zoro.c.ability = "illusion";
            zoro.c.hpPercent = active.c.hpPercent;  // what the fake shows
            zoro.c.boosts = active.c.boosts;
            zoro.c.status = active.c.status;
            zoro.c.item = active.c.itemGone ? std::string() : drawn.item;
            zoro.c.itemGone = active.c.itemGone;
            zoro.moves = drawn.moves.empty() ? zset->allMoves() : drawn.moves;
            if (ctx) {
                if (ctx->themFlags.size() <= world.them.active) {
                    ctx->themFlags.resize(world.them.active + 1);
                }
                ctx->themFlags[world.them.active] = search::threatFlagsOf(zoro.moves, 0, dex_);
            }
            world.them.mons[world.them.active] = std::move(zoro);
            if (ctx) {
                ctx->themFlags.resize(world.them.mons.size());
                ctx->themFlags.push_back(search::threatFlagsOf(disguise.moves, 0, dex_));
            }
            world.them.mons.push_back(std::move(disguise));
            world.them.hiddenCount -= 1;  // the Zoroark fills one unrevealed slot
            battle::ObservedPokemon stub;
            stub.species = zs->name;
            revealedForBench.push_back(stub);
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
        const std::vector<battle::SampledOpponent> hidden =
            battle::sampleHiddenTeam(revealedForBench, world.them.hiddenCount, dex_, rng_);
        for (const auto& hm : hidden) {
            search::SimMon m;
            m.c.level = hm.level;
            m.c.species = hm.species;
            if (const data::Species* sp = dex_.species(hm.species)) {
                m.c.types = sp->types;
                m.c.stats = hm.stats;
                m.c.nfe = sp->nfe;
                m.c.weightKg = sp->weightkg;
            }
            m.c.ability = hm.ability;
            m.c.item = hm.item;
            m.c.itemGone = hm.item.empty();
            m.pendingTeraType = data::typeFromName(hm.teraType);
            m.moves = hm.moves;
            if (ctx) {
                ctx->themFlags.resize(world.them.mons.size());  // one entry per mon
                ctx->themFlags.push_back(search::threatFlagsOf(m.moves, 0, dex_));
            }
            world.them.mons.push_back(std::move(m));
        }
        world.them.hiddenCount -= static_cast<int>(hidden.size());
    }
    if (ctx) ctx->worldWeight = weight;
    worldSets_[w] = std::move(sets);
    return world;
}

}  // namespace bot
