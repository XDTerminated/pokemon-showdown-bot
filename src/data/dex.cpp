#include "data/dex.h"

#include <fstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "util/ids.h"

namespace data {

namespace {

nlohmann::json loadJsonFile(const std::string& path) {
    std::ifstream file(path);
    if (!file) {
        throw std::runtime_error("Could not open data file '" + path +
                                 "'. Run tools/data/update_data.py to download game data.");
    }
    nlohmann::json j;
    try {
        file >> j;
    } catch (const nlohmann::json::parse_error& e) {
        throw std::runtime_error("Data file '" + path + "' is not valid JSON: " + e.what());
    }
    return j;
}

std::vector<std::string> stringList(const nlohmann::json& j) {
    std::vector<std::string> out;
    if (j.is_array()) {
        for (const auto& v : j) {
            if (v.is_string()) out.push_back(v.get<std::string>());
        }
    }
    return out;
}

}  // namespace

std::vector<std::string> RandbatsSet::allMoves() const {
    std::vector<std::string> all;
    for (const auto& role : roles) {
        for (const auto& m : role.moves) {
            bool seen = false;
            for (const auto& existing : all) {
                if (existing == m) {
                    seen = true;
                    break;
                }
            }
            if (!seen) all.push_back(m);
        }
    }
    return all;
}

void Dex::loadPokedex(const std::string& dataDir) {
    Dex& dex = *this;
    const auto pokedex = loadJsonFile(dataDir + "/pokedex.json");
    for (const auto& [id, entry] : pokedex.items()) {
        Species s;
        s.name = entry.value("name", id);
        s.types = TypeList(stringList(entry.value("types", nlohmann::json::array())));
        s.weightkg = entry.value("weightkg", 0.0);
        s.nfe = entry.contains("evos") && entry["evos"].is_array() && !entry["evos"].empty();
        if (entry.contains("baseStats")) {
            const auto& bs = entry["baseStats"];
            s.baseStats = {bs.value("hp", 0),  bs.value("atk", 0), bs.value("def", 0),
                           bs.value("spa", 0), bs.value("spd", 0), bs.value("spe", 0)};
        }
        dex.species_.emplace(id, std::move(s));
    }
}

void Dex::loadMoves(const std::string& dataDir) {
    Dex& dex = *this;
    const auto moves = loadJsonFile(dataDir + "/moves.json");
    for (const auto& [id, entry] : moves.items()) {
        MoveData m;
        m.name = entry.value("name", id);
        m.id = MoveId::intern(id);
        m.type = typeFromName(entry.value("type", "Normal"));
        m.basePower = entry.value("basePower", 0);
        m.pp = entry.value("pp", 0);
        m.priority = entry.value("priority", 0);
        // "accuracy": true means the move can't miss (absent treated the same)
        m.accuracy = entry.contains("accuracy") && entry["accuracy"].is_number()
                         ? entry["accuracy"].get<int>()
                         : -1;
        const std::string cat = entry.value("category", "Status");
        m.category = cat == "Physical"  ? MoveCategory::Physical
                     : cat == "Special" ? MoveCategory::Special
                                        : MoveCategory::Status;
        m.inflictsStatus = statusFromName(entry.value("status", ""));
        m.heals = entry.contains("flags") && entry["flags"].contains("heal");
        if (entry.contains("flags")) {
            const auto& f = entry["flags"];
            m.makesContact = f.contains("contact");
            m.isBite = f.contains("bite");
            m.isPunch = f.contains("punch");
            m.isSlicing = f.contains("slicing");
            m.isPulse = f.contains("pulse");
            m.isPowder = f.contains("powder");
            m.isBullet = f.contains("bullet");
            m.isSound = f.contains("sound");
            m.isWind = f.contains("wind");
            m.isDance = f.contains("dance");
            m.failEncore = f.contains("failencore");
            m.delayed = f.contains("futuremove");
            m.needsRecharge = f.contains("recharge");
            m.protectable = f.contains("protect");
            m.cantUseTwice = f.contains("cantusetwice");
            m.defrost = f.contains("defrost");
            m.reflectable = f.contains("reflectable");
            m.bypassSub = f.contains("bypasssub");
            m.charge = f.contains("charge");
        }
        m.thawsTarget = entry.value("thawsTarget", false);
        m.ignoreDefensive = entry.value("ignoreDefensive", false);
        m.ignoreAbility = entry.value("ignoreAbility", false);
        m.stallingMove = entry.value("stallingMove", false);
        m.forceSwitch = entry.value("forceSwitch", false);
        // "selfSwitch": true (U-turn), "copyvolatile" (Baton Pass), "shedtail".
        m.selfSwitch = entry.contains("selfSwitch") &&
                       (entry["selfSwitch"].is_string() ||
                        (entry["selfSwitch"].is_boolean() && entry["selfSwitch"].get<bool>()));
        m.partialTrap = entry.value("volatileStatus", "") == "partiallytrapped";
        m.locksUser = entry.contains("self") && entry["self"].is_object() &&
                      entry["self"].value("volatileStatus", "") == "lockedmove";
        m.willCrit = entry.value("willCrit", false);
        m.critRatio = entry.value("critRatio", 1);
        m.multiaccuracy = entry.value("multiaccuracy", false);
        // "selfdestruct": "always" (Explosion) or "ifHit" (Memento, Healing
        // Wish, Final Gambit) — either way the user faints when the move runs.
        m.userFaints = entry.contains("selfdestruct") && entry["selfdestruct"].is_string();
        m.hasSecondaries = (entry.contains("secondary") && entry["secondary"].is_object()) ||
                           (entry.contains("secondaries") && entry["secondaries"].is_array() &&
                            !entry["secondaries"].empty());
        // Foe-targeting: single-target and spread moves aimed at the other
        // side (Good as Gold / Prankster-vs-Dark checks); "self"/"allySide"/
        // "foeSide" (hazards) and field moves are not blocked by those.
        {
            const std::string tgt = entry.value("target", "normal");
            m.targetsFoe = tgt == "normal" || tgt == "adjacentFoe" || tgt == "allAdjacent" ||
                           tgt == "allAdjacentFoes" || tgt == "any" || tgt == "randomNormal" ||
                           tgt == "scripted";
            m.targetsSelfOrAlly = tgt == "self" || tgt == "adjacentAlly" ||
                                  tgt == "adjacentAllyOrSelf" || tgt == "allySide" ||
                                  tgt == "allyTeam" || tgt == "allies";
            m.targetsSide = tgt == "foeSide" || tgt == "allySide" || tgt == "all";
        }
        // Status moves ignore type immunity UNLESS the data says otherwise
        // (Thunder Wave ships "ignoreImmunity": false).
        if (m.category == MoveCategory::Status && entry.contains("ignoreImmunity") &&
            entry["ignoreImmunity"].is_boolean() && !entry["ignoreImmunity"].get<bool>()) {
            m.respectsTypeImmunity = true;
        }
        // Self stat changes: status moves with target "self" (Swords Dance)
        // carry top-level boosts; damaging moves carry them under "self"
        // (Leaf Storm's -2 SpA, Superpower's -1/-1). Both land in the same
        // fields so the sim can apply them — and invert them for Contrary.
        // Top-level "selfBoost" (Scale Shot +1 Spe/-1 Def, Clanging Scales
        // -1 Def) lands after the last hit like a `self` block; "self" may
        // carry its own "chance" (Diamond Storm: 50% +2 Def).
        const nlohmann::json* selfBoosts = nullptr;
        if (entry.value("target", "") == "self" && entry.contains("boosts") &&
            entry["boosts"].is_object()) {
            selfBoosts = &entry["boosts"];
        } else if (entry.contains("self") && entry["self"].is_object() &&
                   entry["self"].contains("boosts") && entry["self"]["boosts"].is_object()) {
            selfBoosts = &entry["self"]["boosts"];
            if (entry["self"].contains("chance") && entry["self"]["chance"].is_number()) {
                const double c = entry["self"]["chance"].get<double>() / 100.0;
                if (c < 1.0) m.selfBoostChance = c;
            }
        } else if (entry.contains("selfBoost") && entry["selfBoost"].is_object() &&
                   entry["selfBoost"].contains("boosts") &&
                   entry["selfBoost"]["boosts"].is_object()) {
            selfBoosts = &entry["selfBoost"]["boosts"];
        }
        if (selfBoosts) {
            const auto& b = *selfBoosts;
            m.selfBoostAtk = b.value("atk", 0);
            m.selfBoostSpa = b.value("spa", 0);
            m.selfBoostDef = b.value("def", 0);
            m.selfBoostSpd = b.value("spd", 0);
            m.selfBoostSpe = b.value("spe", 0);
            m.selfBoostSum =
                m.selfBoostAtk + m.selfBoostSpa + m.selfBoostDef + m.selfBoostSpd + m.selfBoostSpe;
        }
        m.hasCrashDamage = entry.value("hasCrashDamage", false);
        // Guaranteed target stage changes of foe-targeted moves (Charm, Parting
        // Shot, Strength Sap ...): top-level "boosts" on a non-self target.
        if (entry.value("target", "") != "self" && entry.contains("boosts") &&
            entry["boosts"].is_object()) {
            const auto& b = entry["boosts"];
            m.targetBoostAtk = b.value("atk", 0);
            m.targetBoostDef = b.value("def", 0);
            m.targetBoostSpa = b.value("spa", 0);
            m.targetBoostSpd = b.value("spd", 0);
            m.targetBoostSpe = b.value("spe", 0);
        }
        // Stage changes the server applies in a move callback, not in the data.
        if (id == "strengthsap") m.targetBoostAtk = -1;
        if (id == "partingshot") m.targetBoostAtk = m.targetBoostSpa = -1;
        if (id == "takeheart") {
            m.selfBoostSpa = m.selfBoostSpd = 1;
            m.selfBoostSum = 2;
        }
        if (id == "tidyup") {
            m.selfBoostAtk = m.selfBoostSpe = 1;
            m.selfBoostSum = 2;
        }
        // Secondary effects: single object or "secondaries" array (Ice Fang etc).
        auto readSecondary = [&m](const nlohmann::json& sec) {
            const double chance = sec.value("chance", 0) / 100.0;
            if (sec.contains("status") && sec["status"].is_string()) {
                if (chance > m.secondaryChance) {
                    m.secondaryChance = chance;
                    m.secondaryStatus = statusFromName(sec["status"].get<std::string>());
                }
            }
            if (sec.value("volatileStatus", "") == "flinch") m.flinchChance = chance;
            if (sec.value("volatileStatus", "") == "confusion") m.confusionChance = chance;
            if (sec.contains("boosts") && sec["boosts"].is_object()) {
                const auto& b = sec["boosts"];
                int sum = 0;
                for (const auto& [stat, amt] : b.items()) {
                    if (amt.is_number()) sum += amt.get<int>();
                }
                if (sum < 0) {
                    m.targetDropChance = chance;
                    m.secondaryTargetAtk = b.value("atk", 0);
                    m.secondaryTargetDef = b.value("def", 0);
                    m.secondaryTargetSpa = b.value("spa", 0);
                    m.secondaryTargetSpd = b.value("spd", 0);
                    m.secondaryTargetSpe = b.value("spe", 0);
                }
            }
            // Self boosts riding a secondary: guaranteed ones (Rapid Spin +1
            // Spe, Flame Charge, Trailblaze, Power-Up Punch) fold into the
            // selfBoost fields like any self boost; sub-100% ones (Fiery
            // Dance 50% +1 SpA, Meteor Mash 20% +1 Atk) fold in too and
            // carry their chance in selfBoostChance for the sim to gate/roll.
            if (sec.contains("self") && sec["self"].is_object() && sec["self"].contains("boosts") &&
                sec["self"]["boosts"].is_object()) {
                if (chance < 1.0) m.selfBoostChance = chance;
                const auto& b = sec["self"]["boosts"];
                m.selfBoostAtk += b.value("atk", 0);
                m.selfBoostSpa += b.value("spa", 0);
                m.selfBoostDef += b.value("def", 0);
                m.selfBoostSpd += b.value("spd", 0);
                m.selfBoostSpe += b.value("spe", 0);
                m.selfBoostSum = m.selfBoostAtk + m.selfBoostSpa + m.selfBoostDef + m.selfBoostSpd +
                                 m.selfBoostSpe;
            }
        };
        if (entry.contains("secondary") && entry["secondary"].is_object()) {
            readSecondary(entry["secondary"]);
        }
        if (entry.contains("secondaries") && entry["secondaries"].is_array()) {
            for (const auto& sec : entry["secondaries"]) {
                if (sec.is_object()) readSecondary(sec);
            }
        }
        // Random-status secondaries the data encodes in onHit callbacks: Dire
        // Claw (50%: psn / par / slp), Tri Attack (20%: brn / par / frz).
        // (their "secondary" is a bare {"chance": N} — no status key — so
        // readSecondary left secondaryChance at 0: set it here.)
        if (id == "direclaw") {
            m.secondaryStatusPool = {Status::Psn, Status::Par, Status::Slp};
            m.secondaryChance = 0.5;
        } else if (id == "triattack") {
            m.secondaryStatusPool = {Status::Brn, Status::Par, Status::Frz};
            m.secondaryChance = 0.2;
        }
        if (entry.contains("recoil") && entry["recoil"].is_array() && entry["recoil"].size() == 2) {
            m.recoilFraction = entry["recoil"][0].get<double>() / entry["recoil"][1].get<double>();
        }
        if (entry.contains("drain") && entry["drain"].is_array() && entry["drain"].size() == 2) {
            m.drainFraction = entry["drain"][0].get<double>() / entry["drain"][1].get<double>();
        }
        // Fixed-damage moves: "damage": "level" (Seismic Toss) or a number
        // (Dragon Rage). Their basePower is 0, so without this they price as zero.
        if (entry.contains("damage")) {
            const auto& dmg = entry["damage"];
            if (dmg.is_number())
                m.fixedDamage = dmg.get<int>();
            else if (dmg.is_string() && dmg.get<std::string>() == "level")
                m.damageIsLevel = true;
        }
        // Boosts the data encodes in callbacks rather than fields: Belly Drum
        // (+6 Atk for half HP), Curse for non-Ghosts (+1 Atk/+1 Def/-1 Spe).
        // Meteor Beam's +1 SpA belongs to its CHARGE turn: the sim applies it
        // there (search_sim.cpp), not as an on-hit self boost.
        if (id == "bellydrum") {
            m.selfBoostAtk = 6;
            m.selfBoostSum = 6;
        } else if (id == "curse") {
            m.selfBoostAtk = 1;
            m.selfBoostDef = 1;
            m.selfBoostSpe = -1;
            m.selfBoostSum = 1;
        }
        if (entry.contains("multihit")) {
            const auto& mh = entry["multihit"];
            if (mh.is_number()) {
                m.expectedHits = mh.get<double>();
            } else if (mh.is_array() && mh.size() == 2) {
                // Gen 5+ 2-5 hit distribution is 35/35/15/15:
                // 2*.35 + 3*.35 + 4*.15 + 5*.15 = 3.1 (3.1667 is the gen 1-4 value).
                m.expectedHits = 3.1;
                m.variableMultihit = true;  // Loaded Dice / Skill Link raise the count
            }
        }
        dex.moves_.emplace(id, std::move(m));
    }
}

void Dex::loadRandbats(const std::string& dataDir) {
    Dex& dex = *this;
    // Optional: per-role ability frequencies (species id -> role name ->
    // {ability display name: probability}); absent = uniform.
    nlohmann::json roleAbilities = nlohmann::json::object();
    try {
        roleAbilities = loadJsonFile(dataDir + "/gen9_role_abilities.json");
    } catch (const std::exception&) {
        roleAbilities = nlohmann::json::object();
    }
    const auto randbats = loadJsonFile(dataDir + "/gen9randombattle.json");
    for (const auto& [speciesName, entry] : randbats.items()) {
        RandbatsSet set;
        set.level = entry.value("level", 0);
        // "roles" is a LIST of {"role": name, ...} since 2026-08-26
        // (tools/data/merge_randbats.py: duplicate role names such as
        // Forretress's two Bulky Supports stay separate sets, as in the
        // generator's own sets.json); the older pkmn shape — an OBJECT keyed
        // by role name — still loads. .items() must be called on an lvalue:
        // a temporary would be destroyed before the loop body runs.
        const auto roles = entry.value("roles", nlohmann::json::array());
        for (const auto& [roleKey, role] : roles.items()) {
            RandbatsRole r;
            r.name = roles.is_array() ? role.value("role", "") : roleKey;
            for (const auto& mv : stringList(role.value("moves", nlohmann::json::array()))) {
                r.moves.push_back(util::toId(mv));  // stored as ids to match battle protocol
            }
            r.teraTypes = stringList(role.value("teraTypes", nlohmann::json::array()));
            r.abilities = stringList(role.value("abilities", nlohmann::json::array()));
            r.items = stringList(role.value("items", nlohmann::json::array()));
            if (r.abilities.size() > 1) {
                const auto sp = roleAbilities.find(util::toId(speciesName));
                if (sp != roleAbilities.end() && sp->contains(r.name)) {
                    const auto& table = (*sp)[r.name];
                    for (const auto& a : r.abilities) {
                        r.abilityWeights.push_back(table.value(a, 0.0));
                    }
                    double sum = 0;
                    for (double w : r.abilityWeights) sum += w;
                    if (sum <= 0) r.abilityWeights.clear();
                }
            }
            // Per-role EV / IV deviations from the 85 / 31 defaults (0 Atk on
            // sets without a physical attack, 0 Spe on Trick Room sets).
            const auto readSpread = [&role](const char* key, auto& out) {
                if (!role.contains(key) || !role[key].is_object()) return;
                const auto& o = role[key];
                out.hp = o.value("hp", out.hp);
                out.atk = o.value("atk", out.atk);
                out.def = o.value("def", out.def);
                out.spa = o.value("spa", out.spa);
                out.spd = o.value("spd", out.spd);
                out.spe = o.value("spe", out.spe);
            };
            readSpread("evs", r.evs);
            readSpread("ivs", r.ivs);
            set.roles.push_back(std::move(r));
        }
        dex.randbats_.emplace(util::toId(speciesName), std::move(set));
    }
    // Greninja-Bond shows itself as plain "Greninja" and is as common as it: its
    // one role goes into Greninja's list, twice against the other two.
    const auto bond = dex.randbats_.find("greninjabond");
    const auto plain = dex.randbats_.find("greninja");
    if (bond != dex.randbats_.end() && plain != dex.randbats_.end()) {
        for (const auto& role : bond->second.roles) {
            plain->second.roles.push_back(role);
            plain->second.roles.push_back(role);
        }
    }
}

void Dex::loadItems(const std::string& dataDir) {
    Dex& dex = *this;
    const auto items = loadJsonFile(dataDir + "/items.json");
    for (const auto& [id, entry] : items.items()) {
        ItemData item;
        item.name = entry.value("name", id);
        dex.items_.emplace(id, std::move(item));
    }
}

void Dex::loadAbilities(const std::string& dataDir) {
    Dex& dex = *this;
    const auto abilities = loadJsonFile(dataDir + "/abilities.json");
    for (const auto& [id, entry] : abilities.items()) {
        AbilityData ability;
        ability.name = entry.value("name", id);
        if (entry.contains("flags") && entry["flags"].is_object()) {
            ability.breakable = entry["flags"].value("breakable", 0) != 0;
            ability.noTrace = entry["flags"].value("notrace", 0) != 0;
        }
        dex.abilities_.emplace(id, std::move(ability));
    }
}

void Dex::loadTypeChart(const std::string& dataDir) {
    const auto chart = loadJsonFile(dataDir + "/typechart.json");
    for (auto& row : typeChart_) {
        for (double& cell : row) cell = 1.0;
    }
    for (const auto& [attacker, row] : chart.items()) {
        const Type a = typeFromName(attacker);
        if (a == Type::Unknown) continue;
        for (const auto& [defender, mult] : row.items()) {
            const Type d = typeFromName(defender);
            if (d == Type::Unknown) continue;
            typeChart_[static_cast<int>(a)][static_cast<int>(d)] = mult.get<double>();
        }
    }
}

// Symbol indexes: every id AND display name the dex carries is interned
// (so Sym::str() prints it back) and mapped to its entry by hash. A 32-bit
// collision inside a namespace is refused by symIntern (throws).
void Dex::indexSymbols() {
    for (auto& [id, m] : moves_) {
        movesBySym_[MoveId::intern(id).h] = &m;
        movesBySym_.emplace(MoveId::intern(m.name).h, &m);
    }
    for (const auto& [id, sp] : species_) {
        // Same answer species(id) gives: a typed entry is itself, a typeless
        // forme resolves to its memoized base (or stays itself without one).
        const Species* resolved = species(id);
        if (!resolved) continue;
        speciesBySym_[SpeciesId::intern(id).h] = resolved;
        speciesBySym_.emplace(SpeciesId::intern(sp.name).h, resolved);
    }
    for (auto& [id, it] : items_) {
        itemsBySym_[ItemId::intern(id).h] = &it;
        itemsBySym_.emplace(ItemId::intern(it.name).h, &it);
    }
    for (auto& [id, ab] : abilities_) {
        abilitiesBySym_[AbilityId::intern(id).h] = &ab;
        abilitiesBySym_.emplace(AbilityId::intern(ab.name).h, &ab);
    }
}

// Memoize the typeless-forme prefix walk (F1): every cosmetic forme that
// has a typed base-species prefix resolves to it once, here, instead of
// on every species() call from the search. Same walk, same answer.
void Dex::indexFormeBases() {
    for (const auto& [id, sp] : species_) {
        if (!sp.types.empty()) continue;
        auto base = walkToTypedBase(id);
        if (base != species_.end()) speciesBase_.emplace(id, base->first);
    }
}

Dex Dex::load(const std::string& dataDir) {
    Dex dex;
    dex.loadPokedex(dataDir);
    dex.loadMoves(dataDir);
    dex.loadRandbats(dataDir);
    dex.loadItems(dataDir);
    dex.loadAbilities(dataDir);
    dex.loadTypeChart(dataDir);
    dex.indexFormeBases();
    dex.indexSymbols();
    return dex;
}

std::unordered_map<std::string, Species>::const_iterator Dex::walkToTypedBase(
    const std::string& id) const {
    if (id.empty()) return species_.end();  // else `id.size() - 1` underflows to SIZE_MAX
    for (size_t len = id.size() - 1; len >= 4; --len) {
        auto base = species_.find(id.substr(0, len));
        if (base != species_.end() && !base->second.types.empty()) return base;
    }
    return species_.end();
}

const Species* Dex::species(const std::string& nameOrId) const {
    const std::string id = util::toId(nameOrId);
    if (id.empty()) return nullptr;
    auto it = species_.find(id);
    if (it != species_.end() && !it->second.types.empty()) return &it->second;
    // Cosmetic formes (miniorgreen, gastrodoneast...) ship without types in the
    // client dex; fall back to the longest base-species prefix that has them —
    // resolved at load for known formes (speciesBase_), walked here only for
    // ids the dex does not carry at all.
    if (it != species_.end()) {
        auto alias = speciesBase_.find(id);
        if (alias != speciesBase_.end()) return &species_.find(alias->second)->second;
        return &it->second;
    }
    auto base = walkToTypedBase(id);
    return base == species_.end() ? nullptr : &base->second;
}

const MoveData* Dex::move(const std::string& nameOrId) const {
    auto it = moves_.find(util::toId(nameOrId));
    return it == moves_.end() ? nullptr : &it->second;
}

const RandbatsSet* Dex::randbats(const std::string& nameOrId) const {
    const std::string id = util::toId(nameOrId);
    if (id.empty()) return nullptr;  // else the prefix walk below underflows to SIZE_MAX
    auto it = randbats_.find(id);
    if (it != randbats_.end()) return &it->second;
    for (size_t len = id.size() - 1; len >= 4; --len) {  // forme -> base species
        auto base = randbats_.find(id.substr(0, len));
        if (base != randbats_.end()) return &base->second;
    }
    return nullptr;
}

const ItemData* Dex::item(const std::string& nameOrId) const {
    auto it = items_.find(util::toId(nameOrId));
    return it == items_.end() ? nullptr : &it->second;
}

const AbilityData* Dex::ability(const std::string& nameOrId) const {
    auto it = abilities_.find(util::toId(nameOrId));
    return it == abilities_.end() ? nullptr : &it->second;
}

}  // namespace data
