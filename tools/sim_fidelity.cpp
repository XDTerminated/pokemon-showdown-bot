// sim-fidelity: how well does our damage model match what actually happened?
//
// The search is only ever as good as the model it searches over, and we have
// measured that MORE search buys nothing (12s vs 6s 27-33, 16 vs 8 worlds
// 32-28, 24 vs 8 30-30). That is the signature of a bot limited by its model
// rather than its depth. This tool tests that directly: replay real games,
// and at every damaging move compare estimateDamage's predicted range against
// the HP the server actually removed.
//
// Both sides are visible in a replay, so each player's own side is the OTHER
// player's BattleState opponent view (same cross-read trick as replay-extract).
// Everything fed to the calc is what was REVEALED by that point in the game -
// this measures the calc as the live bot would run it, unknown items and all.
//
// The headline metric is CONTAINMENT: a correct calc, given correct inputs,
// must bracket the true damage between its min and max roll. Misses are either
// a mechanics error or an unrevealed item/ability, and the breakdown separates
// those two as far as the replay allows.
//
// Usage: sim-fidelity [-d data] <file.json | dir> ...

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/opponent_model.h"
#include "data/dex.h"
#include "protocol/message.h"
#include "util/ids.h"

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

struct Sample {
    double predMin = 0, predMax = 0, predExp = 0, actual = 0;
    // Same move re-priced with every item/ability the replay EVER reveals.
    double oraMin = 0, oraMax = 0, oraExp = 0;
    // ENVELOPE: min/max across every (item, ability) pair predictSet still
    // considers possible for BOTH sides — the bot's actual uncertainty set,
    // which its 8 sampled worlds draw from. If reality falls outside this, no
    // amount of world sampling could have priced the turn correctly, and the
    // miss is a mechanics error rather than an information limit.
    double envMin = 0, envMax = 0;
    bool containedEnv = false;
    // Over-pruning probe: how wide is the defender's hypothesis space, and
    // does it actually CONTAIN the item/ability the mon is later revealed to
    // have? A true set outside the space is a strictly worse failure than a
    // wide space - no sampling can reach it.
    int nPossItems = 0, nPossAbils = 0;
    bool oracleItemTested = false, oracleItemInSet = false;
    bool oracleAbilTested = false, oracleAbilInSet = false;
    std::string missedItem, missedSpecies;
    int missedRolesCompatible = 0;
    bool attackerItemKnown = false, attackerAbilityKnown = false;
    bool defenderItemKnown = false, defenderAbilityKnown = false;
    bool contained = false, containedOracle = false;
    // ORACLE-COMPLETE: after the oracle back-fill BOTH sides' item and
    // ability are known, so the oracle re-pricing has no hidden input left —
    // its containment is the calc's own error rate, the headline number.
    bool oracleComplete = false;
    std::string move, attacker, defender;
};

battle::calc::Combatant toCombatant(const battle::ObservedPokemon& p, const battle::Boosts& boosts,
                                    const data::Dex& dex) {
    battle::calc::Combatant c;
    c.level = p.level();
    c.species = p.species;
    c.hpPercent = p.hpPercent();
    c.status = p.status;
    c.teraType = p.teraType;
    c.ability = p.ability;
    c.item = p.item;
    c.boosts = boosts;
    if (const data::Species* sp = p.species.empty() ? nullptr : dex.species(p.species)) {
        c.types = sp->types;
        c.stats = battle::calc::estimateRandbatsStats(sp->baseStats, c.level);
        c.weightKg = sp->weightkg;
        c.nfe = sp->nfe;
    }
    if (!p.typesOverride.empty()) c.types = p.typesOverride;
    // The same reveal-derived flags SmartAgent::opponentCombatant sets: a
    // consumed / knocked-off item is KNOWN gone (Acrobatics 110, Knock Off
    // plain), a popped Booster Energy keeps its Paradox boost while the mon
    // stays in, HP loss means Disguise / Ice Face is busted, and a standing
    // typechange means Protean is burned. Without these the tool scored every
    // post-Booster Acrobatics and Mimikyu-Busted hit as a calc bug (Acrobatics
    // miss rate 95.7% -> 62.1% with the first line alone).
    c.itemGone = p.item.empty() && !p.lastItem.empty();
    if (p.active && p.lastItem == "boosterenergy") c.boosterActivated = true;
    if (c.hpPercent < 100) c.disguiseBusted = true;
    c.proteanUsed = !p.typesOverride.empty();
    return c;
}

// Side ident prefix of a "p1a: Name" argument, or -1.
int sideOf(const std::string& ident) {
    if (ident.size() < 2 || ident[0] != 'p') return -1;
    if (ident[1] == '1') return 0;
    if (ident[1] == '2') return 1;
    return -1;
}

bool hasFromTag(const std::vector<std::string>& args) {
    return protocol::fromTag(args) != nullptr;  // shared definition, message.h
}

void processReplay(const json& replay, const data::Dex& dex, std::vector<Sample>& out,
                   long& moveCount, long& skipped, long& crits, long& kos) {
    if (!replay.contains("log") || !replay.contains("players")) return;
    const std::string log = replay["log"].get<std::string>();
    const auto& players = replay["players"];
    if (!players.is_array() || players.size() < 2) return;
    const std::string userIds[2] = {util::toId(players[0].get<std::string>()),
                                    util::toId(players[1].get<std::string>())};
    if (userIds[0].empty() || userIds[1].empty() || userIds[0] == userIds[1]) return;

    battle::BattleState state[2];
    int sideToPlayer[2] = {0, 1};

    // Oracle pre-pass: run the log to completion, then snapshot every mon's
    // item and ability AS EVENTUALLY REVEALED. Re-pricing each move with those
    // separates the two ways a prediction can be wrong — a wrong formula
    // (still wrong with perfect inputs) from missing information (right
    // formula, unknown Assault Vest). Only these two fields are back-filled;
    // HP, boosts and status stay strictly as-of-that-turn.
    std::unordered_map<std::string, std::pair<std::string, std::string>> oracle[2];
    {
        battle::BattleState pre[2];
        for (const protocol::Message& m : protocol::parseFrame(log)) {
            // The Trick erase below needs side->player resolved; the main loop
            // hasn't run yet, so map |player| lines here too or the pre-pass
            // erases the wrong side whenever players[] is not p1,p2-ordered.
            if (m.type == "player" && m.args.size() > 1 &&
                (m.args[0] == "p1" || m.args[0] == "p2")) {
                const int side = m.args[0] == "p1" ? 0 : 1;
                const std::string uid = util::toId(m.args[1]);
                for (int i = 0; i < 2; ++i) {
                    if (uid == userIds[i]) sideToPlayer[side] = i;
                }
            }
            pre[0].observe(m, userIds[0]);
            pre[1].observe(m, userIds[1]);
        }
        for (int p = 0; p < 2; ++p) {
            for (const auto& mon : pre[1 - p].opponentTeam()) {
                if (!mon.species.empty()) {
                    oracle[p][mon.species] = {mon.item, mon.ability};
                }
            }
        }
        // An item a mon was HANDED mid-battle is not the item the generator
        // gave it, and scoring predictSet against one is scoring it for failing
        // to predict the opponent's Trick. Every single reveal on the species
        // that dominated the "missing item" list turned out to be a Trick -
        // Soul Dew on a Mismagius, which is not a legal set at all. Drop any
        // species whose item arrived by transfer.
        for (const protocol::Message& m : protocol::parseFrame(log)) {
            if (m.type != "-item" || m.args.empty()) continue;
            bool transferred = false;
            for (const auto& a : m.args) {
                if (a.find("Trick") != std::string::npos ||
                    a.find("Switcheroo") != std::string::npos ||
                    a.find("Thief") != std::string::npos || a.find("Covet") != std::string::npos ||
                    a.find("Magician") != std::string::npos ||
                    a.find("Pickpocket") != std::string::npos ||
                    a.find("Bestow") != std::string::npos) {
                    transferred = true;
                    break;
                }
            }
            if (!transferred) continue;
            const int side = sideOf(m.args[0]);
            if (side < 0) continue;
            const int p = sideToPlayer[side];
            for (const auto& mon : pre[1 - p].opponentTeam()) {
                oracle[p].erase(mon.species);  // whole side: we cannot tell who swapped
            }
        }
    }
    auto applyOracle = [&](battle::calc::Combatant& c, int player) {
        const auto it = oracle[player].find(c.species);
        if (it == oracle[player].end()) return;
        if (c.item.empty()) c.item = it->second.first;
        if (c.ability.empty()) c.ability = it->second.second;
    };

    struct Pending {
        bool live = false;
        std::string defIdent;
        double hpBefore = 0;
        double hpNow = 0;  // running, so multi-hit moves accumulate their hits
        bool sawDamage = false;
        bool crit = false;  // a crit is 1.5x by design, outside any honest range
        Sample s;
    } pending;

    // Resolve whatever is pending: called at every boundary, so a multi-hit
    // move contributes ONE sample totalling all its hits rather than one
    // sample per hit compared against the whole move's prediction.
    auto flush = [&]() {
        if (!pending.live) return;
        pending.live = false;
        if (!pending.sawDamage) {
            ++skipped;
            return;
        }
        if (pending.crit) {
            ++crits;
            return;
        }
        const double actual = pending.hpBefore - pending.hpNow;
        if (actual <= 0.01) {
            ++skipped;
            return;
        }
        // A KO CLIPS the observed damage at whatever HP was left, while the
        // prediction is uncapped: a 150%-of-max hit into a mon on 40% records
        // as 40 and scores as a 110pp over-prediction. That artifact alone
        // produces the one-sided positive bias on exactly the moves that KO
        // (Earthquake, Fire Blast, Brave Bird, Close Combat, Body Press) while
        // the overall MEDIAN signed error stays near zero. Damage into a
        // fainted target carries no information about calc accuracy.
        if (pending.hpNow <= 0.0) {
            ++kos;
            return;
        }
        pending.s.actual = actual;
        pending.s.contained =
            actual >= pending.s.predMin - 0.75 && actual <= pending.s.predMax + 0.75;
        pending.s.containedOracle =
            actual >= pending.s.oraMin - 0.75 && actual <= pending.s.oraMax + 0.75;
        pending.s.containedEnv =
            actual >= pending.s.envMin - 0.75 && actual <= pending.s.envMax + 0.75;
        out.push_back(pending.s);
    };

    // Per side, this turn: has it already acted (move or switch), and did its
    // action bring in a fresh mon? Feeds DamageContext::movesLast /
    // defenderSwitchedIn exactly as the sim would know them.
    bool actedThisTurn[2] = {false, false};
    bool switchedThisTurn[2] = {false, false};

    for (const protocol::Message& msg : protocol::parseFrame(log)) {
        const auto& args = msg.args;

        if (msg.type == "turn") {
            actedThisTurn[0] = actedThisTurn[1] = false;
            switchedThisTurn[0] = switchedThisTurn[1] = false;
        }
        if ((msg.type == "switch" || msg.type == "drag") && !args.empty()) {
            const int side = sideOf(args[0]);
            if (side >= 0) actedThisTurn[side] = switchedThisTurn[side] = true;
        }

        if (msg.type == "player" && args.size() > 1 && (args[0] == "p1" || args[0] == "p2")) {
            const int side = args[0] == "p1" ? 0 : 1;
            const std::string uid = util::toId(args[1]);
            for (int i = 0; i < 2; ++i) {
                if (uid == userIds[i]) sideToPlayer[side] = i;
            }
        }

        // A crit is a deliberate 1.5x that no min..max roll range can contain:
        // count it out rather than scoring the calc against it.
        if (pending.live && msg.type == "-crit" && !args.empty() &&
            args[0].substr(0, 3) == pending.defIdent) {
            pending.crit = true;
        }

        // Accumulate the damage the server applied. Multi-hit moves emit one
        // -damage per hit, so keep folding until a boundary retires the row.
        if (pending.live && msg.type == "-damage" && !args.empty() &&
            args[0].substr(0, 3) == pending.defIdent && !hasFromTag(args)) {
            if (args.size() > 1) {
                const std::string& cond = args[1];
                const size_t slash = cond.find('/');
                if (cond.compare(0, 1, "0") == 0) {
                    pending.hpNow = 0;
                    pending.sawDamage = true;
                } else if (slash != std::string::npos) {
                    const double cur = std::atof(cond.c_str());
                    const double mx = std::atof(cond.c_str() + slash + 1);
                    if (mx > 0) {
                        pending.hpNow = 100.0 * cur / mx;
                        pending.sawDamage = true;
                    }
                }
            }
        }

        // A new move, a turn boundary, or a miss/immunity retires any pending row.
        if (msg.type == "turn" || msg.type == "-miss" || msg.type == "-immune" ||
            msg.type == "-fail" || msg.type == "move") {
            flush();
        }

        if (msg.type == "move" && args.size() > 2) {
            const int aSide = sideOf(args[0]);
            const int dSide = sideOf(args[2]);
            if (aSide >= 0 && dSide >= 0 && aSide != dSide && !hasFromTag(args)) {
                const data::MoveData* md = dex.move(util::toId(args[1]));
                if (md != nullptr && md->category != data::MoveCategory::Status &&
                    md->basePower > 0) {
                    ++moveCount;
                    const int aP = sideToPlayer[aSide];
                    const int dP = sideToPlayer[dSide];
                    const battle::BattleState& aView = state[1 - aP];  // attacker as observed
                    const battle::BattleState& dView = state[1 - dP];  // defender as observed
                    const auto* atk = aView.opponentActive();
                    const auto* def = dView.opponentActive();
                    if (atk != nullptr && def != nullptr && !atk->species.empty() &&
                        !def->species.empty() && !def->substitute) {
                        battle::calc::Combatant A = toCombatant(*atk, aView.opponentBoosts(), dex);
                        battle::calc::Combatant D = toCombatant(*def, dView.opponentBoosts(), dex);
                        battle::calc::DamageContext ctx;
                        ctx.weather = state[0].weather();
                        ctx.terrain = state[0].terrain();
                        ctx.defenderSide = &dView.opponentConditions();
                        // Turn order is in the log: the defender already
                        // moved or switched this turn -> this is the last
                        // action (Analytic / Payback / Avalanche).
                        ctx.movesLast = actedThisTurn[dSide];
                        ctx.defenderSwitchedIn = switchedThisTurn[dSide];
                        int fallen = 0;
                        for (const auto& mon : aView.opponentTeam()) {
                            if (mon.fainted) ++fallen;
                        }
                        ctx.attackerFallen = fallen;  // Supreme Overlord
                        const battle::calc::DamageEstimate est =
                            battle::calc::estimateDamage(A, D, *md, dex, ctx);
                        battle::calc::Combatant Ao = A, Do = D;
                        applyOracle(Ao, aP);
                        applyOracle(Do, dP);
                        const battle::calc::DamageEstimate ora =
                            battle::calc::estimateDamage(Ao, Do, *md, dex, ctx);
                        const bool oracleComplete = !Ao.item.empty() && !Ao.ability.empty() &&
                                                    !Do.item.empty() && !Do.ability.empty();

                        // Envelope over the bot's own uncertainty set. Options
                        // are capped so a wide pool cannot blow up the product;
                        // capping can only NARROW the envelope, so a
                        // containment number reported here is a lower bound on
                        // the true one - it never flatters the model.
                        const battle::PredictedSet pa = battle::predictSet(*atk, dex);
                        const battle::PredictedSet pd = battle::predictSet(*def, dex);
                        auto opts = [](const std::vector<std::string>& v, const std::string& known,
                                       size_t cap) {
                            std::vector<std::string> o;
                            if (!known.empty()) {
                                o.push_back(known);
                                return o;
                            }
                            for (const auto& x : v) {
                                if (o.size() >= cap) break;
                                o.push_back(x);
                            }
                            if (o.empty()) o.push_back("");
                            return o;
                        };
                        const auto aItems = opts(pa.possibleItems, atk->item, 6);
                        const auto aAbils = opts(pa.possibleAbilities, atk->ability, 3);
                        const auto dItems = opts(pd.possibleItems, def->item, 6);
                        const auto dAbils = opts(pd.possibleAbilities, def->ability, 3);
                        double eLo = 1e9, eHi = -1e9;
                        for (const auto& ai : aItems) {
                            for (const auto& aa : aAbils) {
                                for (const auto& di : dItems) {
                                    for (const auto& da : dAbils) {
                                        battle::calc::Combatant Ae = A, De = D;
                                        Ae.item = ai;
                                        Ae.ability = aa;
                                        De.item = di;
                                        De.ability = da;
                                        const auto e =
                                            battle::calc::estimateDamage(Ae, De, *md, dex, ctx);
                                        eLo = std::min(eLo, e.minPercent);
                                        eHi = std::max(eHi, e.maxPercent);
                                    }
                                }
                            }
                        }
                        if (est.maxPercent > 0) {
                            pending.live = true;
                            pending.defIdent = args[2].substr(0, 3);
                            pending.hpBefore = def->hpPercent();
                            pending.hpNow = pending.hpBefore;
                            pending.sawDamage = false;
                            pending.crit = false;
                            pending.s = Sample{};
                            pending.s.oracleComplete = oracleComplete;
                            pending.s.predMin = est.minPercent;
                            pending.s.predMax = est.maxPercent;
                            pending.s.predExp = est.expected();
                            pending.s.oraMin = ora.minPercent;
                            pending.s.oraMax = ora.maxPercent;
                            pending.s.oraExp = ora.expected();
                            pending.s.envMin = eLo;
                            pending.s.envMax = eHi;
                            pending.s.nPossItems = static_cast<int>(pd.possibleItems.size());
                            pending.s.nPossAbils = static_cast<int>(pd.possibleAbilities.size());
                            // Only meaningful while the real value is still
                            // hidden: once revealed, predictSet trivially
                            // contains it.
                            const auto oit = oracle[dP].find(def->species);
                            if (oit != oracle[dP].end()) {
                                if (def->item.empty() && !oit->second.first.empty()) {
                                    pending.s.oracleItemTested = true;
                                    pending.s.oracleItemInSet =
                                        std::find(pd.possibleItems.begin(), pd.possibleItems.end(),
                                                  oit->second.first) != pd.possibleItems.end();
                                    if (!pending.s.oracleItemInSet) {
                                        pending.s.missedItem = oit->second.first;
                                        pending.s.missedSpecies = def->species;
                                        // Was the truth unreachable because the
                                        // rules are approximated, or because
                                        // role filtering threw away the role
                                        // that carries it (i.e. our set data
                                        // disagrees with what was played)?
                                        if (dex.randbats(def->species) != nullptr) {
                                            pending.s.missedRolesCompatible =
                                                static_cast<int>(pd.possibleTeraTypes.empty() &&
                                                                         pd.possibleMoves.empty()
                                                                     ? 0
                                                                     : 1);
                                            // possibleMoves is empty only when
                                            // NO role survived the filter.
                                        }
                                    }
                                }
                                if (def->ability.empty() && !oit->second.second.empty()) {
                                    pending.s.oracleAbilTested = true;
                                    pending.s.oracleAbilInSet =
                                        std::find(pd.possibleAbilities.begin(),
                                                  pd.possibleAbilities.end(),
                                                  oit->second.second) != pd.possibleAbilities.end();
                                }
                            }
                            pending.s.attackerItemKnown = !atk->item.empty();
                            pending.s.attackerAbilityKnown = !atk->ability.empty();
                            pending.s.defenderItemKnown = !def->item.empty();
                            pending.s.defenderAbilityKnown = !def->ability.empty();
                            pending.s.move = md->name;
                            pending.s.attacker = atk->species;
                            pending.s.defender = def->species;
                        }
                    }
                }
            }
        }
        if (msg.type == "move" && !args.empty()) {
            const int side = sideOf(args[0]);
            if (side >= 0) actedThisTurn[side] = true;  // after pricing THIS move
        }

        state[0].observe(msg, userIds[0]);
        state[1].observe(msg, userIds[1]);
    }
    flush();  // the log ends without a boundary; the last move is still pending
}

double pct(std::vector<double>& v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(q * v.size()));
    return v[i];
}

void report(const std::string& label, const std::vector<Sample>& s) {
    if (s.empty()) {
        std::printf("  %-34s (no samples)\n", label.c_str());
        return;
    }
    long contained = 0, containedEnv = 0;
    std::vector<double> absErr, sgnErr, envWidth;
    for (const auto& x : s) {
        if (x.contained) ++contained;
        if (x.containedEnv) ++containedEnv;
        absErr.push_back(std::fabs(x.predExp - x.actual));
        sgnErr.push_back(x.predExp - x.actual);
        envWidth.push_back(x.envMax - x.envMin);
    }
    std::printf(
        "  %-30s n=%-6zu point: contain=%.3f |err|med=%.1f p90=%.1f  ||  "
        "ENVELOPE: contain=%.3f width med=%.1fpp\n",
        label.c_str(), s.size(), double(contained) / s.size(), pct(absErr, 0.5), pct(absErr, 0.9),
        double(containedEnv) / s.size(), pct(envWidth, 0.5));
}

}  // namespace

int main(int argc, char** argv) {
    std::string dataDir = "data";
    std::vector<fs::path> inputs;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-d" && i + 1 < argc) {
            dataDir = argv[++i];
        } else {
            inputs.push_back(a);
        }
    }
    const data::Dex dex = data::Dex::load(dataDir);

    std::vector<fs::path> files;
    for (const auto& in : inputs) {
        if (fs::is_directory(in)) {
            for (const auto& e : fs::directory_iterator(in)) {
                if (e.path().extension() == ".json") files.push_back(e.path());
            }
        } else {
            files.push_back(in);
        }
    }

    std::vector<Sample> samples;
    long moveCount = 0, skipped = 0, crits = 0, kos = 0, parsed = 0, failed = 0;
    for (const auto& f : files) {
        try {
            std::ifstream in(f);
            json j;
            in >> j;
            processReplay(j, dex, samples, moveCount, skipped, crits, kos);
            ++parsed;
        } catch (const std::exception&) {
            ++failed;
        }
    }

    std::printf("replays parsed=%ld failed=%ld\n", parsed, failed);
    std::printf(
        "damaging moves seen=%ld  resolved samples=%zu  unresolved=%ld  "
        "crits excluded=%ld  KOs excluded=%ld\n\n",
        moveCount, samples.size(), skipped, crits, kos);

    std::printf("CONTAINMENT = actual damage fell inside the predicted min..max roll\n");
    std::printf("(a correct calc with correct inputs should be ~1.000)\n\n");

    // HEADLINE: the oracle-complete slice. Every item and ability on both
    // sides is known by the end of the replay, so the oracle re-pricing has
    // no hidden input — its miss rate is the calc's own mechanics error.
    {
        long n = 0, hit = 0;
        std::vector<double> absErr;
        for (const auto& x : samples) {
            if (!x.oracleComplete) continue;
            ++n;
            if (x.containedOracle) ++hit;
            absErr.push_back(std::fabs(x.oraExp - x.actual));
        }
        if (n > 0) {
            std::printf(
                "  ORACLE-COMPLETE (all 4 item+ability known by replay end, oracle inputs):\n"
                "  %-30s n=%-6ld contain=%.3f |err|med=%.1f p90=%.1f\n\n",
                "HEADLINE", n, double(hit) / n, pct(absErr, 0.5), pct(absErr, 0.9));
        }
    }
    report("ALL", samples);

    std::vector<Sample> bothKnown, neitherKnown, atkItemUnknown, defAbilUnknown;
    for (const auto& x : samples) {
        if (x.attackerItemKnown && x.attackerAbilityKnown && x.defenderItemKnown &&
            x.defenderAbilityKnown) {
            bothKnown.push_back(x);
        }
        if (!x.attackerItemKnown && !x.attackerAbilityKnown) neitherKnown.push_back(x);
        if (!x.attackerItemKnown) atkItemUnknown.push_back(x);
        if (!x.defenderAbilityKnown) defAbilUnknown.push_back(x);
    }
    report("all 4 item+ability known", bothKnown);
    report("attacker item+ability unknown", neitherKnown);
    report("attacker item unknown", atkItemUnknown);
    report("defender ability unknown", defAbilUnknown);

    // The buckets that actually bear on mechanics-vs-information: where the
    // defender's modifiers ARE known, a wrong prediction cannot be blamed on
    // hidden information.
    std::vector<Sample> defItemKnown, defAbilKnown, defBothKnown, noKnock;
    for (const auto& x : samples) {
        if (x.defenderItemKnown) defItemKnown.push_back(x);
        if (x.defenderAbilityKnown) defAbilKnown.push_back(x);
        if (x.defenderItemKnown && x.defenderAbilityKnown) defBothKnown.push_back(x);
        if (x.move != "Knock Off") noKnock.push_back(x);
    }
    std::printf("\n");
    report("defender item known", defItemKnown);
    report("defender ability known", defAbilKnown);
    report("defender item+ability known", defBothKnown);
    report("ALL except Knock Off", noKnock);

    // Worst systematic offenders: which moves miss containment most often.
    struct Agg {
        long n = 0, miss = 0;
        double sgn = 0;
    };
    std::vector<std::pair<std::string, Agg>> byMove;
    for (const auto& x : samples) {
        auto it = std::find_if(byMove.begin(), byMove.end(),
                               [&](const auto& p) { return p.first == x.move; });
        if (it == byMove.end()) {
            byMove.push_back({x.move, Agg{}});
            it = byMove.end() - 1;
        }
        ++it->second.n;
        if (!x.containedOracle) ++it->second.miss;
        it->second.sgn += x.oraExp - x.actual;
    }
    // Rank by SYSTEMATIC bias, not by miss rate: a move that is wrong in a
    // consistent direction is a mechanics bug, whereas a move that is merely
    // noisy is hidden information. Weight by n so a rare move with a big bias
    // does not outrank a common one.
    std::sort(byMove.begin(), byMove.end(), [](const auto& a, const auto& b) {
        return std::fabs(a.second.sgn) > std::fabs(b.second.sgn);
    });
    std::printf("\nlargest SYSTEMATIC biases (n >= 100, ranked by n x mean bias):\n");
    std::printf("  %-22s %6s %8s %10s %10s\n", "move", "n", "miss", "mean bias", "total pp");
    int shown = 0;
    for (const auto& [name, g] : byMove) {
        if (g.n < 100 || shown >= 20) continue;
        std::printf("  %-22s %6ld %8.3f %+9.1fpp %+9.0f\n", name.c_str(), g.n, double(g.miss) / g.n,
                    g.sgn / g.n, g.sgn);
        ++shown;
    }

    // Over-pruning: is the truth even inside the hypothesis space?
    long itemTested = 0, itemIn = 0, abilTested = 0, abilIn = 0;
    std::vector<double> possItems, possAbils;
    for (const auto& x : samples) {
        if (x.oracleItemTested) {
            ++itemTested;
            if (x.oracleItemInSet) ++itemIn;
        }
        if (x.oracleAbilTested) {
            ++abilTested;
            if (x.oracleAbilInSet) ++abilIn;
        }
        possItems.push_back(x.nPossItems);
        possAbils.push_back(x.nPossAbils);
    }
    std::printf("\nHYPOTHESIS SPACE (predictSet on the defender):\n");
    std::printf("  possible items    median=%.0f  p90=%.0f\n", pct(possItems, 0.5),
                pct(possItems, 0.9));
    std::printf("  possible abilities median=%.0f  p90=%.0f\n", pct(possAbils, 0.5),
                pct(possAbils, 0.9));
    if (itemTested > 0) {
        std::printf("  later-revealed ITEM was in the candidate list:    %ld/%ld = %.3f\n", itemIn,
                    itemTested, double(itemIn) / itemTested);
    }
    if (abilTested > 0) {
        std::printf("  later-revealed ABILITY was in the candidate list: %ld/%ld = %.3f\n", abilIn,
                    abilTested, double(abilIn) / abilTested);
    }
    // What is still missing, so the next rules to port pick themselves.
    std::vector<std::pair<std::string, long>> missed;
    std::vector<std::pair<std::string, std::string>> examples;
    for (const auto& x : samples) {
        if (x.missedItem.empty()) continue;
        auto it = std::find_if(missed.begin(), missed.end(),
                               [&](const auto& p) { return p.first == x.missedItem; });
        if (it == missed.end()) {
            missed.push_back({x.missedItem, 0});
            it = missed.end() - 1;
            examples.push_back({x.missedItem, x.missedSpecies});
        }
        ++it->second;
    }
    std::sort(missed.begin(), missed.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    std::printf("\n  items still OUTSIDE the candidate list:\n");
    for (const auto& [item, n] : missed) {
        std::string eg;
        for (const auto& e : examples) {
            if (e.first == item) {
                eg = e.second;
                break;
            }
        }
        std::printf("    %-20s %4ld   e.g. %s\n", item.c_str(), n, eg.c_str());
    }
    long noRole = 0, someRole = 0;
    for (const auto& x : samples) {
        if (x.missedItem.empty()) continue;
        if (x.missedRolesCompatible == 0)
            ++noRole;
        else
            ++someRole;
    }
    std::printf(
        "  of those misses: %ld had NO compatible role left (our set data "
        "disagrees with what was played), %ld had one (rule approximation)\n",
        noRole, someRole);
    return 0;
}
