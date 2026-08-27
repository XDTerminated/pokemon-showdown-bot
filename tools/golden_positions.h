// Seeded synthetic positions shared by golden-replay (the behaviour-
// preservation dump) and think-calibration (the pool think-time
// calibration). Moved verbatim out of golden_replay.cpp in Step 8: the RNG
// draw sequence is part of the golden contract, so nothing here may change
// the order or the number of draws for a given seed.
#pragma once

#include <algorithm>
#include <random>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/request.h"
#include "bot/search/search.h"
#include "data/dex.h"
#include "protocol/message.h"

namespace golden {

struct Gen {
    const data::Dex& dex;
    std::vector<std::string> ids;  // sorted randbats species ids
    std::mt19937 rng;

    Gen(const data::Dex& d, unsigned seed) : dex(d), rng(seed) {
        for (const auto& [id, set] : dex.allRandbats()) {
            if (dex.species(id) && !set.roles.empty()) ids.push_back(id);
        }
        std::sort(ids.begin(), ids.end());
    }
    int uni(int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); }
    bool coin(double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; }

    struct Pick {
        const data::Species* sp;
        const data::RandbatsSet* set;
        std::vector<std::string> moves;
    };
    Pick pick(int nMoves) {
        const std::string& id = ids[uni(0, static_cast<int>(ids.size()) - 1)];
        Pick p{dex.species(id), dex.randbats(id), {}};
        std::vector<std::string> pool = p.set->allMoves();
        std::shuffle(pool.begin(), pool.end(), rng);
        pool.resize(std::min<size_t>(pool.size(), nMoves));
        p.moves = pool;
        return p;
    }
    battle::Boosts boosts() {
        battle::Boosts b;
        if (coin(0.3)) b.atk = uni(-2, 3);
        if (coin(0.2)) b.spa = uni(-2, 3);
        if (coin(0.2)) b.def = uni(-1, 2);
        if (coin(0.2)) b.spe = uni(-1, 2);
        return b;
    }
    std::string status() {
        if (!coin(0.2)) return "";
        const char* s[] = {"brn", "par", "psn", "tox", "slp"};
        return s[uni(0, 4)];
    }
    bot::search::SimMon simMon(bool active) {
        const Pick p = pick(uni(2, 4));
        bot::search::SimMon m;
        m.c.level = p.set->level;
        m.c.species = p.sp->name;
        m.c.types = p.sp->types;
        m.c.stats = battle::calc::estimateRandbatsStats(p.sp->baseStats, p.set->level);
        m.c.nfe = p.sp->nfe;
        m.c.weightKg = p.sp->weightkg;
        m.c.hpPercent = coin(0.3) ? 100 : uni(3, 100);
        m.moves = p.moves;
        if (active) {
            m.c.boosts = boosts();
            m.c.status = data::statusFromName(status());
        }
        if (!p.set->roles[0].items.empty() && coin(0.5)) {
            std::string item = p.set->roles[0].items[0];
            std::transform(item.begin(), item.end(), item.begin(), [](char ch) {
                return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
            });
            item.erase(std::remove(item.begin(), item.end(), ' '), item.end());
            m.c.item = data::ItemId::intern(item);
        }
        return m;
    }
    bot::search::SimState simState() {
        bot::search::SimState s;
        const int nu = uni(1, 3), nt = uni(1, 3);
        for (int i = 0; i < nu; ++i) s.us.mons.push_back(simMon(i == 0));
        for (int i = 0; i < nt; ++i) s.them.mons.push_back(simMon(i == 0));
        if (coin(0.3)) s.them.hiddenCount = uni(1, 2);
        if (coin(0.15)) s.us.cond.stealthRock = true;
        if (coin(0.15)) s.them.cond.stealthRock = true;
        if (coin(0.2)) s.us.teraAvailable = true;
        if (coin(0.1)) s.weather = data::weatherFromName("sunnyday");  // (sic: Unknown)
        s.turn = uni(1, 30);
        return s;
    }
};

inline battle::TeamSlot makeSlot(const data::Dex& dex, const std::string& species, int level,
                                 std::vector<std::string> moves, int hpPercent, bool active) {
    battle::TeamSlot slot;
    slot.ident = "p1: " + species;
    slot.details = species + ", L" + std::to_string(level);
    battle::calc::Stats stats;
    if (const data::Species* s = dex.species(species)) {
        stats = battle::calc::estimateRandbatsStats(s->baseStats, level);
    }
    slot.stats = {stats.atk, stats.def, stats.spa, stats.spd, stats.spe};
    const int maxHp = stats.hp > 0 ? stats.hp : 100;
    slot.condition = hpPercent <= 0
                         ? "0 fnt"
                         : std::to_string(maxHp * hpPercent / 100) + "/" + std::to_string(maxHp);
    slot.active = active;
    slot.moves = std::move(moves);
    return slot;
}

// Agent-level position k of the golden dump (Section B): a request and the
// BattleState the synthetic protocol frame produces. `g` must be a fresh
// Gen(dex, 5000 + k) for the dump to match.
inline void buildAgentPosition(Gen& g, const data::Dex& dex, int k, battle::Request& req,
                               battle::BattleState& state) {
    const int nOurs = g.uni(1, 4);
    std::string frame = ">battle-gen9randombattle-golden" + std::to_string(k) + "\n";
    frame += "|player|p1|ourbot|169|\n";
    for (int i = 0; i < nOurs; ++i) {
        const Gen::Pick p = g.pick(4);
        const int hp =
            i == 0 ? (g.coin(0.3) ? 100 : g.uni(3, 100)) : (g.coin(0.15) ? 0 : g.uni(10, 100));
        req.team.push_back(makeSlot(dex, p.sp->name, p.set->level, p.moves, hp, i == 0));
        if (i == 0) {
            frame += "|switch|p1a: " + p.sp->name + "|" + p.sp->name + ", L" +
                     std::to_string(p.set->level) + "|100/100\n";
            for (const auto& mid : p.moves) req.moves.push_back({mid, 16, false});
            if (g.coin(0.4) && !p.sp->types.empty())
                req.teraType = std::string(data::typeName(p.sp->types[0]));
        }
    }
    // A third of the positions reveal the whole opposing team with most
    // of it fainted: the endgame solvers only qualify at hidden == 0.
    const bool endgame = g.coin(0.33);
    const int nTheirs = endgame ? 6 : g.uni(1, 3);
    for (int i = 0; i < nTheirs; ++i) {
        const Gen::Pick p = g.pick(2);
        const std::string tag = "p2a: Foe" + std::to_string(i);
        frame += "|switch|" + tag + "|" + p.sp->name + ", L" + std::to_string(p.set->level) +
                 "|100/100\n";
        if (const data::MoveData* md = dex.move(p.moves[0]); md && g.coin(0.6)) {
            frame += "|move|" + tag + "|" + md->name + "|p1a: X\n";
        }
        if (i + 1 < nTheirs) {
            if (endgame ? i < 4 || g.coin(0.5) : g.coin(0.3)) {
                frame += "|faint|" + tag + "\n";
            } else {
                frame += "|-damage|" + tag + "|" + std::to_string(g.uni(5, 95)) + "/100\n";
            }
        } else {
            if (g.coin(0.6))
                frame += "|-damage|" + tag + "|" + std::to_string(g.uni(3, 99)) + "/100\n";
            if (g.coin(0.25))
                frame += "|-boost|" + tag + "|atk|" + std::to_string(g.uni(1, 3)) + "\n";
            if (g.coin(0.15)) frame += "|-boost|" + tag + "|spa|2\n";
        }
    }
    if (g.coin(0.2)) frame += "|-sidestart|p1: ourbot|move: Stealth Rock\n";
    frame += "|turn|" + std::to_string(g.uni(1, 25)) + "\n";
    for (const auto& msg : protocol::parseFrame(frame)) state.observe(msg, "ourbot");
}

}  // namespace golden
