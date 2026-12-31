// sampler_check — the bot's opponent-model sampler measured against the real
// generator (Step 3 "sampler validation", docs/internal/sampler-validation-*.md).
//
//   sampler_check <data-dir> <gen_sample.json> [draws-per-role=200] [out.json]
//
// gen_sample.json is tools/js/gen_sample.js's output: per (species, role name)
// the concrete sets a 30k-team run of the vendored generator produced. For
// every (species, role name) with >= minSets generator sets the tool draws N
// sets from battle::sampleRoleSet (a fresh team, an unrevealed tera drawn
// uniformly from the role's list — the world sampler's hidden-slot path; a
// species with two same-named sets draws each uniformly, as the generator
// does) and reports:
//
//   1. impossible sets — a drawn set containing a move PAIR the generator
//      never produced for that role (with >= 100 generator sets a legal pair
//      appears ~(4/n)^2 of the time; an unseen pair is a cull the port lacks),
//      plus the M9 named predicates (double physical setup, Tera Blast user
//      without a setup move, no STAB attack outside Bulky Support, setup +
//      hazard, setup + pivot, Rest without Sleep Talk) wherever the generator's
//      own sample never shows the predicate for that role;
//   2. per-role move frequency deviation: max |P_bot(move) - P_gen(move)|
//      over moves, summarized as a distribution over roles;
//   3. per-role ability and item frequency deviation the same way.
//
// Roles whose generator sets carry a move outside the data file's pool (the
// bot's data comes from Showdown's upstream sets.json, the server's from its
// own) are counted as "data-pool mismatches" and not scored.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "battle/opponent_model.h"
#include "data/dex.h"
#include "util/ids.h"

namespace {

using Set = std::vector<std::string>;  // sorted move ids

bool has(const Set& s, const char* m) {
    return std::find(s.begin(), s.end(), m) != s.end();
}

const std::vector<std::string> kPhysicalSetup = {
    "bellydrum", "bulkup",   "coil",         "curse",       "dragondance", "honeclaws",
    "howl",      "meditate", "poweruppunch", "swordsdance", "tidyup",      "victorydance"};
const std::vector<std::string> kSetup = {
    "acidarmor",      "agility",      "autotomize",  "bellydrum",   "bulkup",      "calmmind",
    "clangoroussoul", "coil",         "cosmicpower", "curse",       "dragondance", "flamecharge",
    "growth",         "honeclaws",    "howl",        "irondefense", "meditate",    "nastyplot",
    "noretreat",      "poweruppunch", "quiverdance", "rockpolish",  "shellsmash",  "shelter",
    "shiftgear",      "swordsdance",  "tailglow",    "takeheart",   "tidyup",      "trailblaze",
    "workup",         "victorydance"};
const std::vector<std::string> kHazards = {"spikes", "stealthrock", "stickyweb", "toxicspikes"};
const std::vector<std::string> kPivot = {"chillyreception", "flipturn", "partingshot", "shedtail",
                                         "teleport",        "uturn",    "voltswitch"};

int countIn(const Set& s, const std::vector<std::string>& list) {
    int n = 0;
    for (const auto& m : s) {
        if (std::find(list.begin(), list.end(), m) != list.end()) ++n;
    }
    return n;
}

// The M9 predicates. Returns the name of the first violated one, or "".
std::string namedViolation(const Set& s, const std::string& role, const data::Species* sp,
                           const std::string& teraType, const data::Dex& dex) {
    if (countIn(s, kPhysicalSetup) >= 2) return "double physical setup";
    if (role == "Tera Blast user" && countIn(s, kSetup) == 0) return "TB user without setup";
    if (countIn(s, kSetup) > 0 && countIn(s, kHazards) > 0) return "setup + hazard";
    if (countIn(s, kSetup) > 0 && countIn(s, kPivot) > 0) return "setup + pivot";
    if (has(s, "rest") && !has(s, "sleeptalk")) return "Rest without Sleep Talk";
    if (role != "Bulky Support" && sp) {
        bool stab = false;
        for (const auto& m : s) {
            const data::MoveData* md = dex.move(m);
            if (!md || md->category == data::MoveCategory::Status) continue;
            const std::string t =
                m == "terablast" ? teraType : std::string(data::typeName(md->type));
            for (const data::Type st : sp->types) stab = stab || data::typeName(st) == t;
        }
        if (!stab) return "no STAB attack";
    }
    return "";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: sampler_check <data-dir> <gen_sample.json> [draws] [out]\n");
        return 2;
    }
    const int draws = argc > 3 ? std::atoi(argv[3]) : 200;
    const int minSets = 100;
    data::Dex dex = data::Dex::load(argv[1]);
    std::ifstream in(argv[2]);
    if (!in) {
        std::fprintf(stderr, "cannot open %s\n", argv[2]);
        return 2;
    }
    const nlohmann::json sample = nlohmann::json::parse(in);
    const auto& sets = sample["sets"];

    std::mt19937 rng(20260826);
    int rolesChecked = 0, rolesSkipped = 0, rolesMismatched = 0, setsDrawn = 0, impossible = 0,
        unseenPair = 0;
    std::map<std::string, int> byPredicate;
    std::map<std::string, int> unseenPairExamples;  // "species/role: a+b" -> count
    std::vector<double> moveDev, abilityDev, itemDev;
    std::vector<std::pair<double, std::string>> worstMove, worstItems;
    nlohmann::json perRole = nlohmann::json::array();

    for (const auto& [sid, roles] : sets.items()) {
        const data::RandbatsSet* rb = dex.randbats(sid);
        const data::Species* sp = dex.species(sid);
        if (!rb || !sp) {
            ++rolesSkipped;
            continue;
        }
        for (const auto& [roleName, list] : roles.items()) {
            if (list.size() < static_cast<size_t>(minSets)) {
                ++rolesSkipped;
                continue;
            }
            // Every data role of that name (Forretress has two Bulky Supports;
            // the sample merges them, the draw below picks one uniformly).
            std::vector<const data::RandbatsRole*> named;
            for (const auto& r : rb->roles) {
                if (r.name == roleName) named.push_back(&r);
            }
            if (named.empty()) {
                ++rolesSkipped;
                continue;
            }
            Set poolUnion;
            for (const auto* r : named) {
                for (const auto& m : r->moves) poolUnion.push_back(m);
            }
            // Generator marginals, pair table, and the predicates the
            // generator itself produces for this role.
            std::map<std::string, double> genMove, genAbility, genItem;
            std::set<std::pair<std::string, std::string>> pairs;
            std::set<std::string> genPredicates;
            bool poolMismatch = false;
            for (const auto& s : list) {
                Set moves;
                for (const auto& m : s["m"]) moves.push_back(m.get<std::string>());
                std::sort(moves.begin(), moves.end());
                for (const auto& m : moves) {
                    if (std::find(poolUnion.begin(), poolUnion.end(), m) == poolUnion.end()) {
                        poolMismatch = true;
                    }
                }
                const std::string why =
                    namedViolation(moves, roleName, sp, s["t"].get<std::string>(), dex);
                if (!why.empty()) genPredicates.insert(why);
                for (size_t i = 0; i < moves.size(); ++i) {
                    genMove[moves[i]] += 1.0 / list.size();
                    for (size_t j = i + 1; j < moves.size(); ++j) {
                        pairs.insert({moves[i], moves[j]});
                    }
                }
                genItem[util::toId(s["i"].get<std::string>())] += 1.0 / list.size();
                genAbility[util::toId(s["a"].get<std::string>())] += 1.0 / list.size();
            }
            if (poolMismatch) {
                ++rolesMismatched;
                continue;
            }
            // Bot draws.
            std::map<std::string, double> botMove, botAbility, botItem;
            int roleImpossible = 0;
            for (int d = 0; d < draws; ++d) {
                const data::RandbatsRole* role =
                    named[std::uniform_int_distribution<size_t>(0, named.size() - 1)(rng)];
                std::string tera;
                if (!role->teraTypes.empty()) {
                    tera = role->teraTypes[std::uniform_int_distribution<size_t>(
                        0, role->teraTypes.size() - 1)(rng)];
                }
                const battle::TeamDetails team;
                const battle::SampledOpponent mon =
                    battle::sampleRoleSet(sp->name, *role, tera, {}, team, dex, rng);
                Set moves = mon.moves;
                std::sort(moves.begin(), moves.end());
                ++setsDrawn;
                bool bad = false;
                for (size_t i = 0; i < moves.size(); ++i) {
                    botMove[moves[i]] += 1.0 / draws;
                    for (size_t j = i + 1; j < moves.size(); ++j) {
                        if (!pairs.count({moves[i], moves[j]})) {
                            bad = true;
                            ++unseenPair;
                            unseenPairExamples[sid + "/" + roleName + ": " + moves[i] + "+" +
                                               moves[j]]++;
                        }
                    }
                }
                const std::string why = namedViolation(moves, roleName, sp, tera, dex);
                if (!why.empty() && !genPredicates.count(why)) {
                    bad = true;
                    byPredicate[why]++;
                }
                if (bad) {
                    ++impossible;
                    ++roleImpossible;
                }
                botAbility[mon.ability] += 1.0 / draws;
                botItem[mon.item] += 1.0 / draws;
            }
            double md = 0, ad = 0;
            std::string worstId;
            for (const auto& [m, p] : genMove) {
                const double dv = std::fabs(p - botMove[m]);
                if (dv > md) {
                    md = dv;
                    worstId = m;
                }
            }
            for (const auto& [m, p] : botMove) {
                if (!genMove.count(m) && p > md) {
                    md = p;
                    worstId = m;
                }
            }
            for (const auto& [a, p] : genAbility) ad = std::max(ad, std::fabs(p - botAbility[a]));
            double id = 0;
            std::string worstItem;
            for (const auto* side : {&genItem, &botItem}) {
                for (const auto& [i, p] : *side) {
                    const double dv = std::fabs(genItem[i] - botItem[i]);
                    if (dv > id) id = dv, worstItem = i;
                }
            }
            itemDev.push_back(id);
            worstItems.push_back({id, sid + "/" + roleName + ": " + worstItem});
            moveDev.push_back(md);
            abilityDev.push_back(ad);
            worstMove.push_back({md, sid + "/" + roleName + ": " + worstId});
            perRole.push_back({{"species", sid},
                               {"role", roleName},
                               {"genSets", list.size()},
                               {"impossible", roleImpossible},
                               {"maxMoveDev", md},
                               {"maxAbilityDev", ad}});
            ++rolesChecked;
        }
    }
    std::sort(moveDev.begin(), moveDev.end());
    std::sort(abilityDev.begin(), abilityDev.end());
    std::sort(itemDev.begin(), itemDev.end());
    std::sort(worstMove.rbegin(), worstMove.rend());
    std::sort(worstItems.rbegin(), worstItems.rend());
    const auto q = [](const std::vector<double>& v, double f) {
        return v.empty() ? 0.0 : v[std::min(v.size() - 1, static_cast<size_t>(f * v.size()))];
    };
    std::printf(
        "roles checked %d (skipped %d: < %d generator sets or no data; %d data-pool mismatches), "
        "sets drawn %d (%d per role)\n",
        rolesChecked, rolesSkipped, minSets, rolesMismatched, setsDrawn, draws);
    std::printf("impossible sets: %d (%.3f%%) - unseen pairs %d\n", impossible,
                100.0 * impossible / std::max(1, setsDrawn), unseenPair);
    for (const auto& [k, v] : byPredicate) std::printf("  predicate %-28s %d\n", k.c_str(), v);
    std::printf("move-frequency max deviation per role: median %.3f  p90 %.3f  max %.3f\n",
                q(moveDev, 0.5), q(moveDev, 0.9), q(moveDev, 1.0));
    std::printf("ability-frequency max deviation per role: median %.3f  p90 %.3f  max %.3f\n",
                q(abilityDev, 0.5), q(abilityDev, 0.9), q(abilityDev, 1.0));
    std::printf("item-frequency max deviation per role: median %.3f  p90 %.3f  max %.3f\n",
                q(itemDev, 0.5), q(itemDev, 0.9), q(itemDev, 1.0));
    for (size_t i = 0; i < std::min<size_t>(15, worstItems.size()); ++i) {
        std::printf("  %.3f %s\n", worstItems[i].first, worstItems[i].second.c_str());
    }
    std::printf("worst move deviations:\n");
    for (size_t i = 0; i < std::min<size_t>(15, worstMove.size()); ++i) {
        std::printf("  %.3f %s\n", worstMove[i].first, worstMove[i].second.c_str());
    }
    std::printf("most frequent unseen pairs:\n");
    std::vector<std::pair<int, std::string>> ex;
    for (const auto& [k, v] : unseenPairExamples) ex.push_back({v, k});
    std::sort(ex.rbegin(), ex.rend());
    for (size_t i = 0; i < std::min<size_t>(15, ex.size()); ++i) {
        std::printf("  %4d %s\n", ex[i].first, ex[i].second.c_str());
    }
    if (argc > 4) {
        std::ofstream out(argv[4]);
        out << nlohmann::json{{"rolesChecked", rolesChecked},
                              {"rolesMismatched", rolesMismatched},
                              {"setsDrawn", setsDrawn},
                              {"impossible", impossible},
                              {"unseenPair", unseenPair},
                              {"byPredicate", byPredicate},
                              {"perRole", perRole}}
                   .dump(1);
    }
    return 0;
}
