#include "bot/search/net_features.h"

#include <algorithm>
#include <set>

#include "bot/search/search_internal.h"
#include "util/ids.h"

namespace bot::search {

namespace {

int lookup(const std::unordered_map<uint32_t, int>& at, uint32_t h) {
    const auto it = at.find(h);
    return it == at.end() ? 0 : it->second;
}

// A forme the sets do not list ("Terapagos-Terastal") reads as its base.
int speciesIndex(const std::unordered_map<uint32_t, int>& at, const std::string& name) {
    std::string id = util::toId(name);
    if (const int i = lookup(at, data::symHash(id)); i != 0) return i;
    for (size_t dash = name.rfind('-'); dash != std::string::npos && dash > 0;
         dash = name.rfind('-', dash - 1)) {
        if (const int i = lookup(at, data::symHash(util::toId(name.substr(0, dash)))); i != 0) {
            return i;
        }
    }
    return 0;
}

float share(int turns, float full) { return std::min(1.0f, static_cast<float>(turns) / full); }

}  // namespace

NetVocab NetVocab::fromDex(const data::Dex& dex) {
    std::set<std::string> species, abilities, items, moves;
    for (const auto& [id, set] : dex.allRandbats()) {
        species.insert(id);
        for (const auto& role : set.roles) {
            for (const auto& m : role.moves) moves.insert(util::toId(m));
            for (const auto& a : role.abilities) abilities.insert(util::toId(a));
            for (const auto& i : role.items) items.insert(util::toId(i));
        }
    }
    NetVocab v;
    const auto fill = [](std::vector<std::string>& out, std::set<std::string>& names) {
        names.erase("");
        out.assign(1, "");
        out.insert(out.end(), names.begin(), names.end());
    };
    fill(v.species, species);
    fill(v.abilities, abilities);
    fill(v.items, items);
    fill(v.moves, moves);
    v.index();
    return v;
}

void NetVocab::index() {
    const auto fill = [](std::unordered_map<uint32_t, int>& at,
                         const std::vector<std::string>& names) {
        at.clear();
        for (size_t i = 1; i < names.size(); ++i) at[data::symHash(names[i])] = static_cast<int>(i);
    };
    fill(speciesAt_, species);
    fill(abilityAt_, abilities);
    fill(itemAt_, items);
    fill(moveAt_, moves);
}

int NetVocab::speciesOf(data::SpeciesId id) const {
    if (id.empty()) return 0;
    // Display names do not hash like ids: remember each resolved once.
    struct Cache {
        const NetVocab* owner = nullptr;
        std::unordered_map<uint32_t, int> at;
    };
    static thread_local Cache cache;
    if (cache.owner != this) cache = {this, {}};
    const auto it = cache.at.find(id.h);
    if (it != cache.at.end()) return it->second;
    return cache.at[id.h] = speciesIndex(speciesAt_, id.str());
}
int NetVocab::abilityOf(data::AbilityId id) const { return lookup(abilityAt_, id.h); }
int NetVocab::itemOf(data::ItemId id) const { return lookup(itemAt_, id.h); }
int NetVocab::moveOf(data::MoveId id) const { return lookup(moveAt_, id.h); }

void netInput(const SimState& s, const data::Dex& dex, const NetVocab& vocab, NetInput& out) {
    out = NetInput{};
    out.team.fill(-1);
    std::array<const SimMon*, kNetSlots> at{};
    std::array<double, kNetSlots> speed{};
    for (int k = 0; k < 2; ++k) {
        const SimSide& side = s.side(k == 0);
        const size_t base = k == 0 ? 0 : 6;
        size_t next = 1;
        for (size_t i = 0; i < side.mons.size(); ++i) {
            const size_t slot = base + (i == side.active ? 0 : next++);
            if (slot >= base + 6) break;  // an `active` past the team: nobody is out
            if (side.mons[i].fainted()) continue;
            at[slot] = &side.mons[i];
            out.team[slot] = static_cast<int8_t>(i);
        }
        for (size_t slot = base; slot < base + 6; ++slot) {
            if (!at[slot]) continue;
            const SimMon& m = *at[slot];
            const bool active = slot == base;
            auto& ids = out.ids[slot];
            ids[0] = static_cast<int16_t>(vocab.speciesOf(m.c.species));
            ids[1] = static_cast<int16_t>(vocab.abilityOf(m.c.ability));
            ids[2] = static_cast<int16_t>(vocab.itemOf(m.c.heldItem()));
            for (size_t j = 0; j < std::min<size_t>(4, m.moves.size()); ++j) {
                ids[3 + j] = static_cast<int16_t>(vocab.moveOf(m.moves[j]));
            }

            size_t n = 0;
            const auto put = [&](double v) { out.mon[slot][n++] = static_cast<float>(v); };
            const data::Status st = m.c.status;
            const bool canTera =
                side.teraAvailable && !side.teraUsed && m.pendingTeraType != data::Type::None;
            put(1);
            put(active);
            put(m.c.hpPercent / 100.0);
            put(std::min(m.c.hpPercent, 50) / 50.0);
            put(st == data::Status::Par);
            put(st == data::Status::Brn);
            put(st == data::Status::Tox);
            put(st == data::Status::Psn);
            put(st == data::Status::Slp);
            put(st == data::Status::Frz);
            put(st == data::Status::Tox ? share(m.toxCounter, 8) : 0);
            put(st == data::Status::Slp ? share(m.sleepTurns, 3) : 0);
            put(m.c.itemGone);
            put(m.c.teraType != data::Type::None);
            put(canTera);
            const data::TypeList types = effectiveTypes(m.c);
            for (int t = static_cast<int>(data::Type::Normal);
                 t <= static_cast<int>(data::Type::Fairy); ++t) {
                put(hasType(types, static_cast<data::Type>(t)));
            }
            for (int t = static_cast<int>(data::Type::Normal);
                 t <= static_cast<int>(data::Type::Fairy); ++t) {
                put(canTera && m.pendingTeraType == static_cast<data::Type>(t));
            }
            put(canTera && m.pendingTeraType == data::Type::Stellar);
            put(m.c.stats.hp / 400.0);
            put(m.c.stats.atk / 300.0);
            put(m.c.stats.def / 300.0);
            put(m.c.stats.spa / 300.0);
            put(m.c.stats.spd / 300.0);
            put(m.c.stats.spe / 300.0);
            put(m.c.boosts.atk / 6.0);
            put(m.c.boosts.def / 6.0);
            put(m.c.boosts.spa / 6.0);
            put(m.c.boosts.spd / 6.0);
            put(m.c.boosts.spe / 6.0);
            put(m.substitute);
            put(m.leechSeed);
            put(m.confused);
            put(m.encored || m.encoreTurns > 0);
            put(m.tauntTurns > 0);
            put(!m.choiceLock.empty());
            put(m.mustRecharge);
            put(m.yawnTurns > 0);
            put(m.saltCure);
            put(m.partialTrapTurns > 0);
            put(m.lockedMoveTurns > 0 || !m.chargingMove.empty());
            put(m.protectCount > 0);
            put((m.c.ability == "disguise" || m.c.ability == "iceface") && !m.c.disguiseBusted);
            put(share(m.c.timesAttacked, 6));
            put(active && m.turnsOnField <= 1);
            put(m.healBlockTurns > 0);
            put(isGrounded(m));
            static_assert(kNetMon == 15 + 18 + 19 + 28);

            const double v =
                battle::calc::effectiveSpeed(m.c, side.cond.tailwind, s.weather, s.terrain);
            speed[slot] = s.trickRoomTurns > 0 ? -v : v;
        }

        size_t n = 0;
        const auto put = [&](double v) { out.side[k][n++] = static_cast<float>(v); };
        const battle::SideConditions& c = side.cond;
        put(c.stealthRock);
        put(c.spikes / 3.0);
        put(c.toxicSpikes / 2.0);
        put(c.stickyWeb);
        put(c.reflect);
        put(c.lightScreen);
        put(c.auroraVeil);
        put(c.tailwind);
        put(c.reflect ? share(side.reflectTurns, 8) : 0);
        put(c.lightScreen ? share(side.lightScreenTurns, 8) : 0);
        put(c.auroraVeil ? share(side.auroraVeilTurns, 8) : 0);
        put(c.tailwind ? share(side.tailwindTurns, 4) : 0);
        put(side.teraUsed);
        put(side.futureSightPending > 0);
        put(side.wishPending > 0);
        put(side.healingWishPending);
        static_assert(kNetSide == 16);
    }

    for (size_t i = 0; i < kNetSlots; ++i) {
        if (!at[i]) continue;
        const size_t foe = i < 6 ? 6 : 0;
        battle::calc::DamageContext ctx = fieldContext(s);
        ctx.defenderSide = &s.side(i >= 6).cond;
        for (size_t j = 0; j < 6; ++j) {
            const SimMon* t = at[foe + j];
            if (!t) continue;
            // Share of what the target has left, as the linear score reads it.
            out.pair[i][j][0] = static_cast<float>(
                std::min(1.5, battle::calc::bestExpectedDamage(at[i]->c, t->c, at[i]->moves, dex, ctx) /
                                  std::max(1, t->c.hpPercent)));
            out.pair[i][j][1] = speed[i] > speed[foe + j] ? 1.0f : speed[i] < speed[foe + j] ? 0 : 0.5f;
        }
    }

    size_t n = 0;
    const auto put = [&](double v) { out.field[n++] = static_cast<float>(v); };
    put(s.weather == data::Weather::RainDance);
    put(s.weather == data::Weather::SunnyDay);
    put(s.weather == data::Weather::Sandstorm);
    put(s.weather == data::Weather::Snow);
    put(s.terrain == data::Terrain::Electric);
    put(s.terrain == data::Terrain::Grassy);
    put(s.terrain == data::Terrain::Psychic);
    put(s.terrain == data::Terrain::Misty);
    put(s.trickRoomTurns > 0);
    put(s.weather != data::Weather::None ? share(s.weatherTurns, 8) : 0);
    put(s.terrain != data::Terrain::None ? share(s.terrainTurns, 8) : 0);
    put(share(s.trickRoomTurns, 5));
    put(share(s.turn, 50));
    static_assert(kNetField == 13);
}

}  // namespace bot::search
