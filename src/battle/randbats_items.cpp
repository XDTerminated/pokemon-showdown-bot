#include "battle/randbats_items.h"

#include <algorithm>

#include "util/ids.h"

namespace battle::randbats {

namespace {

bool has(const std::vector<std::string>& v, const std::string& id) {
    return std::find(v.begin(), v.end(), id) != v.end();
}

void add(std::vector<std::string>& out, const std::string& item) {
    const std::string id = util::toId(item);
    if (!has(out, id)) out.push_back(id);
}

bool hasAbility(const data::RandbatsRole& role, const std::string& name) {
    const std::string want = util::toId(name);
    for (const auto& a : role.abilities) {
        if (util::toId(a) == want) return true;
    }
    return false;
}

// Pool-level move counters. The generator counts over the CONCRETE 4-move set;
// we only know the role's pool, so these answer "could a drawn set have this
// property?" rather than "does it".
struct Counters {
    int physical = 0, special = 0, status = 0;
    bool setup = false, priority = false, recovery = false, recoil = false;
    bool skillLink = false, sheerForceable = false, speedSetup = false,
         physicalSetup = false;
    size_t pool = 0;
};

Counters countPool(const data::RandbatsRole& role, const data::Dex& dex) {
    Counters c;
    c.pool = role.moves.size();
    for (const auto& mid : role.moves) {
        const data::MoveData* m = dex.move(mid);
        if (m == nullptr) continue;
        if (m->category == data::MoveCategory::Physical) ++c.physical;
        else if (m->category == data::MoveCategory::Special) ++c.special;
        else ++c.status;
        if (m->selfBoostSum > 0) {
            c.setup = true;
            if (m->selfBoostSpe > 0) c.speedSetup = true;
            if (m->selfBoostAtk > 0) c.physicalSetup = true;
        }
        if (m->priority > 0 && m->category != data::MoveCategory::Status) c.priority = true;
        if (m->heals) c.recovery = true;
        if (m->recoilFraction > 0) c.recoil = true;
        if (m->variableMultihit) c.skillLink = true;
        if (m->hasSecondaryEffect()) c.sheerForceable = true;
    }
    return c;
}

// "A drawn 4-move set could be entirely physical/special": the generator's
// `counter.get('Physical') >= moves.size` test. A set is 4 moves unless the
// pool itself is smaller.
bool couldBeAll(int n, size_t pool) {
    const size_t setSize = std::min<size_t>(4, pool);
    return static_cast<size_t>(n) >= setSize;
}

}  // namespace

std::vector<std::string> possibleItems(const std::string& speciesId,
                                       const data::RandbatsRole& role,
                                       const data::Dex& dex) {
    std::vector<std::string> out;
    // The role's own pool is always reachable: the generator falls back to it
    // whenever the rule chain declines.
    for (const auto& i : role.items) add(out, i);

    const data::Species* sp = speciesId.empty() ? nullptr : dex.species(speciesId);
    if (sp == nullptr) return out;

    // PRECEDENCE. getItem() only runs when getPriorityItem() returns nothing.
    // A priority rule that fires for the whole ROLE — not for some drawn
    // 4-move set, not on a coin flip — therefore DECIDES the item, and every
    // getItem candidate below is unreachable. Unioning both stages instead
    // handed Magnezone an Air Balloon it can never generate (all three of its
    // roles terminate in getPriorityItem, and its one getItem role is blocked
    // by !counter.get('setup')), which silently killed a real guaranteed KO.
    {
        std::string decided;
        auto onlyAbility = [&](const char* name) {
            return role.abilities.size() == 1 && hasAbility(role, name);
        };
        if (role.name == "Fast Bulky Setup" &&
            (onlyAbility("Quark Drive") || onlyAbility("Protosynthesis"))) {
            decided = "Booster Energy";
        } else if (speciesId == "pikachu") {
            decided = "Light Ball";
        } else if (role.name == "AV Pivot") {
            decided = "Assault Vest";
        } else if (speciesId == "regieleki") {
            decided = "Magnet";
        } else if (speciesId == "smeargle") {
            decided = "Focus Sash";
        } else if (onlyAbility("Imposter") ||
                   (speciesId == "magnezone" && role.name == "Fast Attacker") ||
                   (speciesId == "rampardos" && role.name == "Fast Attacker")) {
            decided = "Choice Scarf";
        } else if (speciesId == "luvdisc") {
            decided = "Heavy-Duty Boots";
        } else if (onlyAbility("Poison Heal") || onlyAbility("Quick Feet")) {
            decided = "Toxic Orb";
        } else if (sp->nfe) {
            decided = "Eviolite";
        } else if (onlyAbility("Magic Guard")) {
            decided = "Life Orb";
        }
        if (!decided.empty()) {
            std::vector<std::string> only;
            add(only, decided);
            return only;
        }
    }
    const std::vector<std::string>& types = sp->types;
    const Counters c = countPool(role, dex);
    const std::string& r = role.name;
    auto move = [&](const char* id) { return has(role.moves, id); };

    const double rockEff = dex.effectiveness("Rock", types);
    const double groundEff = dex.effectiveness("Ground", types);

    // ---- getPriorityItem (teams.ts:1135-1232) ----
    if (r == "Fast Bulky Setup" &&
        (hasAbility(role, "Quark Drive") || hasAbility(role, "Protosynthesis"))) {
        add(out, "Booster Energy");
    }
    if (has(types, "Normal") && move("doubleedge") && move("fakeout")) add(out, "Silk Scarf");
    if (speciesId == "froslass" || move("populationbomb") || hasAbility(role, "Hustle")) {
        add(out, "Wide Lens");
    }
    if (move("clangoroussoul") || (speciesId == "toxtricity" && move("shiftgear"))) {
        add(out, "Throat Spray");
    }
    if (move("dragonenergy") || move("lastrespects") || move("waterspout")) {
        add(out, "Choice Scarf");
    }
    // Ability-keyed rules that did NOT decide above (the role can roll a
    // different ability) stay candidates rather than verdicts.
    if (hasAbility(role, "Imposter")) add(out, "Choice Scarf");
    if (move("courtchange") || (speciesId == "terapagos" && !move("rest"))) {
        add(out, "Heavy-Duty Boots");
    }
    if (hasAbility(role, "Cheek Pouch") || hasAbility(role, "Cud Chew") ||
        hasAbility(role, "Harvest") || hasAbility(role, "Ripen") || move("bellydrum") ||
        move("filletaway")) {
        add(out, "Sitrus Berry");
    }
    if (move("healingwish") || move("switcheroo") || move("trick")) {
        // Both arms: the speed window decides, and the Band/Specs split depends
        // on the drawn set's physical/special balance.
        if (sp->baseStats.spe >= 60 && sp->baseStats.spe <= 108 && r != "Wallbreaker") {
            add(out, "Choice Scarf");
        }
        if (c.physical > 0) add(out, "Choice Band");
        if (c.special > 0) add(out, "Choice Specs");
    }
    if (c.status > 0 && (speciesId == "latias" || speciesId == "latios")) add(out, "Soul Dew");
    if (speciesId == "scyther") {
        add(out, "Eviolite");
        add(out, "Heavy-Duty Boots");
    }
    if (hasAbility(role, "Poison Heal") || hasAbility(role, "Quick Feet")) add(out, "Toxic Orb");
    if ((hasAbility(role, "Guts") || move("facade")) && !move("sleeptalk")) {
        if (has(types, "Fire") || hasAbility(role, "Toxic Boost")) add(out, "Toxic Orb");
        else add(out, "Flame Orb");
    }
    if (hasAbility(role, "Magic Guard") ||
        (hasAbility(role, "Sheer Force") && c.sheerForceable)) {
        add(out, "Life Orb");
    }
    if (hasAbility(role, "Anger Shell")) {
        add(out, "Expert Belt");
        add(out, "Lum Berry");
        add(out, "Scope Lens");
        add(out, "Sitrus Berry");
    }
    if (c.skillLink && !hasAbility(role, "Skill Link") && speciesId != "breloom") {
        add(out, "Loaded Dice");
    }
    if (hasAbility(role, "Unburden")) {
        if (move("closecombat") || move("leafstorm")) add(out, "White Herb");
        else add(out, "Sitrus Berry");
    }
    if (move("shellsmash") && !hasAbility(role, "Weak Armor")) add(out, "White Herb");
    if (move("meteorbeam") || move("electroshot")) add(out, "Power Herb");
    // Acrobatics sets are generated holding NOTHING - that is the whole point
    // of the move, and the calc's 110-BP branch depends on knowing it.
    if (move("acrobatics") && !hasAbility(role, "Protosynthesis")) add(out, "");
    if (move("auroraveil") || (move("lightscreen") && move("reflect"))) add(out, "Light Clay");
    if (speciesId == "giratina" && move("rest") && !move("sleeptalk")) add(out, "Leftovers");
    if (move("rest") && !move("sleeptalk") && !hasAbility(role, "Natural Cure") &&
        !hasAbility(role, "Shed Skin")) {
        add(out, "Chesto Berry");
    }
    if (speciesId != "yanmega" && rockEff >= 4.0) add(out, "Heavy-Duty Boots");

    // ---- getItem (teams.ts:1325-1418) ----
    const bool lifeOrbReqs = !move("flamecharge") && !move("nuzzle") && !move("rapidspin");
    if (speciesId != "jirachi" && couldBeAll(c.physical, c.pool) && !move("dragontail") &&
        !move("fakeout") && !move("firstimpression") && !move("flamecharge") &&
        !move("rapidspin") && !move("trailblaze")) {
        add(out, "Choice Band");
        if (r != "Wallbreaker" && sp->baseStats.atk >= 100 && sp->baseStats.spe >= 60 &&
            sp->baseStats.spe <= 108 && !c.priority) {
            add(out, "Choice Scarf");
        }
    }
    if (couldBeAll(c.special, c.pool) ||
        (c.special > 0 && (move("flipturn") || move("uturn")))) {
        add(out, "Choice Specs");
        if (r != "Wallbreaker" && sp->baseStats.spa >= 100 && sp->baseStats.spe >= 60 &&
            sp->baseStats.spe <= 108 && !move("uturn") && !c.priority) {
            add(out, "Choice Scarf");
        }
    }
    if (c.speedSetup && !c.physicalSetup && r == "Bulky Setup") add(out, "Weakness Policy");
    // A drawn set can be status-free whenever the pool holds enough attacks.
    if (couldBeAll(c.physical + c.special, c.pool) && r != "Fast Attacker" &&
        r != "Wallbreaker" && r != "Tera Blast user") {
        add(out, "Assault Vest");
    }
    if (move("substitute")) add(out, "Leftovers");
    if (move("stickyweb") &&
        (sp->baseStats.hp + sp->baseStats.def + sp->baseStats.spd) <= 235) {
        add(out, "Focus Sash");
    }
    if (rockEff >= 2.0) add(out, "Heavy-Duty Boots");
    if (move("chillyreception") ||
        (r == "Fast Support" && (move("uturn") || move("voltswitch") || move("flipturn") ||
                                 move("defog") || move("mortalspin") || move("rapidspin")) &&
         !has(types, "Flying") && !hasAbility(role, "Levitate"))) {
        add(out, "Heavy-Duty Boots");
    }
    if (move("dragondance") && r == "Bulky Setup") add(out, "Weakness Policy");
    if (hasAbility(role, "Rough Skin") ||
        (hasAbility(role, "Regenerator") && (r == "Bulky Support" || r == "Bulky Attacker") &&
         (sp->baseStats.hp + sp->baseStats.def) >= 180) ||
        // getEffectiveness returns STEPS, not a multiplier: "< 1" is "not weak
        // to Fighting", i.e. a multiplier below 2x. Same conversion as the
        // Rock (>= 1 -> 2x, >= 2 -> 4x) and Ground checks above.
        (!c.setup && c.recovery && dex.effectiveness("Fighting", types) < 2.0 &&
         (sp->baseStats.hp + sp->baseStats.def) > 200)) {
        add(out, "Rocky Helmet");
    }
    if (move("outrage") && c.setup) add(out, "Lum Berry");
    if (move("protect")) add(out, "Leftovers");
    if (r == "Fast Support" && !c.recovery && !c.recoil &&
        (sp->baseStats.hp + sp->baseStats.def + sp->baseStats.spd) < 258) {
        add(out, "Focus Sash");
    }
    if (!c.setup && !hasAbility(role, "Levitate") && groundEff >= 4.0) add(out, "Air Balloon");
    if (r == "Bulky Attacker" || r == "Bulky Support" || r == "Bulky Setup") {
        add(out, "Leftovers");
    }
    if (r == "Fast Support" || r == "Fast Bulky Setup") {
        if (lifeOrbReqs) add(out, "Life Orb");
        add(out, "Leftovers");
    }
    if (lifeOrbReqs && (r == "Fast Attacker" || r == "Setup Sweeper" ||
                        r == "Tera Blast user" || r == "Wallbreaker")) {
        add(out, "Life Orb");
    }
    add(out, "Leftovers");  // final fall-through
    return out;
}

}  // namespace battle::randbats
