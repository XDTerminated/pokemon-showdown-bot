#include "battle/battle_state.h"

#include <algorithm>
#include <cstdlib>

#include "util/ids.h"

namespace battle {

namespace {

// "p2a: Skarmory" -> {"p2", "Skarmory"}. Position letters (a/b) only matter
// in doubles; we play singles.
struct Ident {
    std::string side;
    std::string nickname;
};

Ident parseIdent(const std::string& identArg) {
    Ident id;
    size_t colon = identArg.find(':');
    if (colon == std::string::npos) return id;
    id.side = identArg.substr(0, 2);  // "p1"/"p2"
    size_t nameStart = colon + 1;
    while (nameStart < identArg.size() && identArg[nameStart] == ' ') ++nameStart;
    id.nickname = identArg.substr(nameStart);
    return id;
}

std::string speciesFromDetails(const std::string& details) {
    size_t comma = details.find(',');
    return comma == std::string::npos ? details : details.substr(0, comma);
}

}  // namespace

int ObservedPokemon::hpPercent() const {
    if (fainted) return 0;
    size_t slash = condition.find('/');
    if (slash == std::string::npos) return condition.rfind("0", 0) == 0 ? 0 : 100;
    int num = std::atoi(condition.c_str());
    int den = std::atoi(condition.c_str() + slash + 1);
    return den > 0 ? (num * 100) / den : 100;
}

void BattleState::observe(const protocol::Message& msg, const std::string& ourUserId) {
    const auto& args = msg.args;

    if (msg.type == "player") {
        // |player|p1|username|avatar|rating
        if (args.size() > 1 && util::toId(args[1]) == ourUserId) ourSide_ = args[0];
        return;
    }

    if (msg.type == "turn") {
        ++ourTurnsOnField_;
        lastMoveWasOurs_ = false;  // nobody has clicked yet this turn
        turn_ = args.empty() ? turn_ + 1 : std::atoi(args[0].c_str());
        if (ourFutureSightPending_ > 0) --ourFutureSightPending_;
        if (ourWishPending_ > 0) --ourWishPending_;
        return;
    }
    if (msg.type == "-weather") {
        // |-weather|RainDance / |-weather|none  ([upkeep] repeats keep it set)
        if (!args.empty()) weather_ = (args[0] == "none") ? "" : args[0];
        return;
    }
    if (msg.type == "-fieldstart" || msg.type == "-fieldend") {
        // |-fieldstart|move: Psychic Terrain  (Trick Room etc. also arrive here)
        if (!args.empty()) {
            std::string id = util::toId(args[0]);           // "movepsychicterrain"
            if (id.rfind("move", 0) == 0) id = id.substr(4);
            if (id.find("terrain") != std::string::npos) {
                terrain_ = msg.type == "-fieldstart" ? id : "";
            }
        }
        return;
    }
    if (msg.type == "-sidestart" || msg.type == "-sideend") {
        // |-sidestart|p1: name|move: Stealth Rock
        if (args.size() > 1) applySideCondition(args[0], args[1], msg.type == "-sidestart");
        return;
    }
    if (msg.type == "-boost" || msg.type == "-unboost") {
        if (args.size() > 2) {
            int delta = std::atoi(args[2].c_str());
            applyBoost(args[0], args[1], msg.type == "-boost" ? delta : -delta);
        }
        return;
    }
    if (msg.type == "-setboost") {
        // |-setboost|p2a: Eiscue|atk|6 (Belly Drum, Anger Point)
        if (args.size() > 2) {
            applyBoost(args[0], args[1], 12);  // clamp drives it to +6...
            applyBoost(args[0], args[1], std::atoi(args[2].c_str()) - 6);  // ...then set exact
        }
        return;
    }
    if (msg.type == "-clearnegativeboost") {
        // White Herb / Lum-class: ONLY negative stages reset. The old
        // catch-all cleared a Shell Smasher's +2/+2/+2 the instant its White
        // Herb popped — 9 games hit in S31, 8 lost, incl. gKO clicks while
        // "outspeeding" a +2 Blastoise the state showed boost-free.
        auto clearNeg = [](Boosts& b) {
            b.atk = std::max(0, b.atk);
            b.def = std::max(0, b.def);
            b.spa = std::max(0, b.spa);
            b.spd = std::max(0, b.spd);
            b.spe = std::max(0, b.spe);
        };
        if (!args.empty()) clearNeg(isOpponent(args[0]) ? oppBoosts_ : ourBoosts_);
        return;
    }
    if (msg.type == "-clearboost" || msg.type == "-clearallboost") {
        // Rare enough that clearing everything for the affected side(s) is fine.
        if (msg.type == "-clearallboost") {
            ourBoosts_.reset();
            oppBoosts_.reset();
        } else if (!args.empty()) {
            (isOpponent(args[0]) ? oppBoosts_ : ourBoosts_).reset();
        }
        return;
    }

    if (args.empty()) return;

    // Boosts and volatiles belong to the active slot: switches reset them.
    if ((msg.type == "switch" || msg.type == "drag" || msg.type == "replace") &&
        !ourSide_.empty()) {
        (isOpponent(args[0]) ? oppBoosts_ : ourBoosts_).reset();
        if (!isOpponent(args[0])) {
            ourSubstitute_ = ourLeechSeed_ = ourConfused_ = ourEncored_ = false;
            ourTurnsOnField_ = 0;
            ourActiveAbility_.clear();
            if (args.size() > 1) {  // -transform snapshots these
                ourActiveSpecies_ = speciesFromDetails(args[1]);
                size_t pos = args[1].find(", L");
                ourActiveLevel_ =
                    pos == std::string::npos ? 100 : std::atoi(args[1].c_str() + pos + 3);
            }
        }
    }

    // Transform (Impostor): |-transform|p2a: Ditto|p1a: OurMon — the
    // transformer copies the target's stats, types, moves AND CURRENT BOOSTS
    // (no |-boost| messages are emitted for the copy, so mirror them here).
    if (msg.type == "-transform" && args.size() > 1) {
        if (isOpponent(args[0])) {
            if (ObservedPokemon* mon = findOpponent(args[0])) {
                mon->transformedInto = ourActiveSpecies_;
                mon->transformedLevel = ourActiveLevel_;
            }
            oppBoosts_ = ourBoosts_;
        } else {
            ourBoosts_ = oppBoosts_;
        }
    }

    // Volatile starts/ends (both sides).
    if ((msg.type == "-start" || msg.type == "-end") && args.size() > 1) {
        const bool start = msg.type == "-start";
        const std::string what = util::toId(args[1]);  // "Substitute", "move: Leech Seed"...
        const bool opponentSide = isOpponent(args[0]);
        auto apply = [&](bool& sub, bool& leech, bool& conf, bool& enc) {
            if (what.find("substitute") != std::string::npos) sub = start;
            else if (what.find("leechseed") != std::string::npos) leech = start;
            else if (what == "confusion") conf = start;
            else if (what.find("encore") != std::string::npos) enc = start;
        };
        if (opponentSide) {
            if (ObservedPokemon* mon = findOpponent(args[0])) {
                apply(mon->substitute, mon->leechSeed, mon->confused, mon->encored);
                // Type change (Protean/Libero, Soak, ...): the server states
                // the FULL new typing, slash-joined ("Water/Flying"). Every
                // typechange start looks the same regardless of its [from].
                if (what == "typechange") {
                    mon->typesOverride.clear();
                    if (start && args.size() > 2) {
                        const std::string& joined = args[2];
                        for (size_t pos = 0; pos < joined.size();) {
                            size_t slash = joined.find('/', pos);
                            if (slash == std::string::npos) slash = joined.size();
                            if (slash > pos) {
                                mon->typesOverride.push_back(joined.substr(pos, slash - pos));
                            }
                            pos = slash + 1;
                        }
                    }
                }
            }
        } else {
            apply(ourSubstitute_, ourLeechSeed_, ourConfused_, ourEncored_);
        }
    }

    // A delayed move landing is its own action, not ours. Future Sight / Doom
    // Desire resolve in the RESIDUAL phase and announce themselves with
    // |-end|<slot>|move: Future Sight immediately before dealing their damage,
    // so everything after that line belongs to the delayed hit. Nothing else
    // clears our click's claim there — no switch, no |move| of theirs, and the
    // |turn| clear comes after residuals — so their Dark-type eating our
    // 3-turn-old Future Sight emitted an |-immune| that got charged to
    // whatever we clicked THIS turn, vetoing an innocent row.
    if (msg.type == "-end" && args.size() > 1) {
        const std::string ended = util::toId(args[1]);
        if (ended == "movefuturesight" || ended == "movedoomdesire") {
            lastMoveWasOurs_ = false;
        }
    }

    if (!isOpponent(args[0])) {
        if (msg.type == "move" && args.size() > 1) {
            ourLastMove_ = util::toId(args[1]);
            ourLastMoveFailed_ = false;  // fresh click: no verdict yet
            ourLastMoveImmune_ = false;
            ourLastMoveFailTarget_.clear();
            lastMoveWasOurs_ = true;
            // Delayed-move locks: legal again on the 3rd (FS) / 2nd (Wish)
            // |turn| after the click. Don't extend on a re-click that -failed
            // against an existing pending (would push the window out).
            if ((ourLastMove_ == "futuresight" || ourLastMove_ == "doomdesire") &&
                ourFutureSightPending_ == 0) {
                ourFutureSightPending_ = 3;
            } else if (ourLastMove_ == "wish" && ourWishPending_ == 0) {
                ourWishPending_ = 2;
            }
        }
        // |-fail|p1a: Us[|...]: our own action fizzled (once-per-stay repeat,
        // Sucker Punch into no attack, blocked status...) — but ONLY when our
        // click was the most recent action. The line also fires on our slot
        // when THEIR move fizzles against us (Growl into Clear Body), and
        // charging that to our last click blamed innocent rows (5.8% of games).
        if (msg.type == "-fail" && lastMoveWasOurs_) {
            ourLastMoveFailed_ = true;
            // Whether the fizzle is the move's fault or the TARGET's depends on
            // the mon in front of us right now (Sucker Punch fails only against
            // a non-attacking foe), so capture it here instead of reading their
            // active at our next request — they may pivot in between.
            if (const ObservedPokemon* them = opponentActive()) {
                ourLastMoveFailTarget_ = them->species;
            }
        }
        if (msg.type == "switch" || msg.type == "drag") {
            ourLastMove_.clear();
            ourLastMoveFailed_ = false;
            ourLastMoveImmune_ = false;
            ourLastMoveFailTarget_.clear();
            lastMoveWasOurs_ = false;
        }
        // |cant|p1a: Us|par — we were immobilized, so no |move| arrives to
        // retire the standing verdict. It survived into the next turn, where
        // the per-battle-turn throttle had reset and counted the SAME failure
        // a second time; with per-target keys that alone reaches the 2-fail
        // veto. An immobilized turn is a fresh non-click: clear the verdict.
        if (msg.type == "cant") {
            ourLastMoveFailed_ = false;
            ourLastMoveImmune_ = false;
            ourLastMoveFailTarget_.clear();
            lastMoveWasOurs_ = false;
        }
        // |-ability|p1a: Us|Pressure — entry announcements (Pressure,
        // Intimidate, ...) name our active's ability; the Pressure PP ledger
        // reads it.
        if (msg.type == "-ability" && args.size() > 1) {
            ourActiveAbility_ = util::toId(args[1]);
        }
        return;
    }

    if (msg.type == "switch" || msg.type == "drag" || msg.type == "replace") {
        // THEIR active changing ends our click's claim on the lines that
        // follow it. An Intimidate replacement's |-fail|p1a: Us|unboost|[from]
        // ability: Clear Body and a Toxic Spikes |-immune| on the incoming mon
        // both arrive after our move already resolved, and charging them to it
        // vetoed a move on the very turn it scored the KO. The standing verdict
        // itself is kept: it is pinned to the species it was recorded against
        // (ourLastMoveFailTarget_), so it cannot land on the arriving mon.
        lastMoveWasOurs_ = false;
        // |switch|p2a: Nick|Great Tusk, L77|100/100
        // Profile log: a |switch| is one of their decisions (|drag| is forced
        // by a phaze, |replace| is Illusion bookkeeping — neither is). It's a
        // pivot READ only if their previous active was still standing; a
        // fainted previous active (its faint handler cleared the active flag,
        // so nobody is active now) makes the switch rule-forced.
        if (msg.type == "switch") {
            bool hadActive = false;
            std::string outgoingSpecies;  // the mon that DECIDED to leave
            for (const auto& mon : opponents_) {
                if (mon.active) {
                    hadActive = true;
                    outgoingSpecies = mon.species;
                }
            }
            const bool afterOwnFaint = !hadActive && !opponents_.empty();
            // Their LEAD is not a decision anyone can read (no team preview in
            // randbats) — the offline extractor skips it, so the population
            // pivot baseline the profile is scored against was measured with
            // leads excluded. Logging it gave every opponent one phantom pivot.
            if (oppLeadSwitchSeen_) {
                oppActions_.push_back({turn_, /*isSwitch=*/true, "", afterOwnFaint,
                                       ourActiveSpecies_, outgoingSpecies});
            }
            oppLeadSwitchSeen_ = true;
        }
        for (auto& mon : opponents_) {
            mon.active = false;
            mon.substitute = mon.leechSeed = mon.confused = mon.encored = false;
            mon.transformedInto.clear();  // Transform ends on switch-out
            mon.transformedLevel = 0;
            mon.typesOverride.clear();    // typechange reverts on switch-out
        }
        ObservedPokemon* mon = upsertOpponent(args[0], args.size() > 1 ? args[1] : "");
        if (args.size() > 2) mon->condition = args[2];
        // Revival Blessing: a previously-fainted mon can re-enter alive. The
        // stale fainted flag made hpPercent() return 0 forever — the gKO
        // fast-path fired "guaranteed" KOs into a phantom 0%-HP target (S31
        // g154: Rampardos at 3% clicked Life Orb EQ and died to recoil).
        if (mon->fainted && args.size() > 2 && args[2].rfind("0", 0) != 0) {
            mon->fainted = false;
        }
        mon->active = true;
        mon->lastMove.clear();  // switching breaks a choice lock
        if (oppConditions_.stealthRock || oppConditions_.spikes > 0) {
            mon->enteredWithHazards = true;  // if no chip follows -> likely Boots
        }
    } else if (msg.type == "detailschange" || msg.type == "-formechange") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->details = args[1];
            mon->species = speciesFromDetails(args[1]);
        }
    } else if (msg.type == "move") {
        // |move|p2a: Nick|Knock Off|p1a: Us[|[from] ...]
        ObservedPokemon* mon = findOpponent(args[0]);
        lastMoveWasOurs_ = false;  // their click is now the most recent action
        if (mon && args.size() > 1) {
            const std::string moveId = util::toId(args[1]);
            // Classify the line once by its [from] tag (protocol::fromTag —
            // the same definition the offline tools use):
            //   - ability-sourced ("[from] ability: Magic Bounce" reflecting
            //     OUR hazard, Dancer copying OUR move): not their move AT ALL.
            //     Recording it poisoned the revealed set — no Hatterene role
            //     pool carries stealthrock, so one bounce disqualified every
            //     role and collapsed predictSet to revealed-info-only for the
            //     rest of the game. It must touch nothing, lastMove included
            //     (a Choice mon is not "locked into" a bounced move).
            //   - move-sourced ("[from]Sleep Talk", "[from]lockedmove"): their
            //     real move — a legitimate reveal — but not a fresh decision
            //     and not a PP spend of the named move.
            //   - Struggle: never one of their four moves; a stay, not a
            //     reveal.
            const std::string* from = protocol::fromTag(args, 2);
            const bool fromAbility =
                from != nullptr && from->find("ability:") != std::string::npos;
            const bool isStruggle = moveId == "struggle";
            if (!fromAbility) {
                oppActions_.push_back({turn_, /*isSwitch=*/false, moveId, false,
                                       ourActiveSpecies_, mon->species,
                                       /*called=*/from != nullptr || isStruggle});
                mon->lastMove = moveId;
                if (!isStruggle) {
                    size_t idx = mon->moves.size();
                    for (size_t i = 0; i < mon->moves.size(); ++i) {
                        if (mon->moves[i] == moveId) { idx = i; break; }
                    }
                    if (idx == mon->moves.size()) {
                        mon->moves.push_back(moveId);
                        mon->moveUses.push_back(0);
                        mon->moveUsesPressured.push_back(0);
                    }
                    if (from == nullptr) {
                        ++mon->moveUses[idx];
                        if (ourActiveAbility_ == "pressure") ++mon->moveUsesPressured[idx];
                    }
                }
            }
        }
    } else if (msg.type == "-immune") {
        // |-immune|p2a: Nick|[from] ability: Volt Absorb  -> reveals their ability
        ObservedPokemon* immuneMon = findOpponent(args[0]);
        if (immuneMon && args.size() > 1) {
            const std::string kPrefix = "[from] ability: ";
            if (args[1].rfind(kPrefix, 0) == 0) {
                immuneMon->ability = util::toId(args[1].substr(kPrefix.size()));
            }
        }
        // Immunity on THEIR mon means OUR click was blanked — but only when our
        // click was the most recent action, gated exactly like |-fail| above.
        // Their mon switching into our Toxic Spikes emits -immune too, and that
        // is no verdict on whatever we last clicked. The species is taken from
        // the -immune line itself: immunity is a property of the TARGET, not of
        // the move (see BattleState::ourLastMoveImmune).
        if (lastMoveWasOurs_) {
            ourLastMoveFailed_ = true;
            ourLastMoveImmune_ = true;
            if (immuneMon) ourLastMoveFailTarget_ = immuneMon->species;
        }
    } else if (msg.type == "-ability") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->ability = util::toId(args[1]);
        }
    } else if (msg.type == "-item") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->item = util::toId(args[1]);
        }
    } else if (msg.type == "-enditem") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->lastItem = util::toId(args[1]);
            mon->item.clear();
        }
    } else if (msg.type == "-damage" || msg.type == "-heal" || msg.type == "-sethp") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->condition = args[1];
            // Revival Blessing in singles arrives as a |-heal| on the BENCHED
            // slot with no |switch| at all, so clearing `fainted` only in the
            // switch handler left a live 50%-HP mon reading as dead until it
            // came in — which also gated the endgame solver's alive count.
            // Any HP line that parses to nonzero HP means this mon is alive.
            if (mon->fainted) {
                mon->fainted = false;                  // hpPercent() shortcuts on it
                if (mon->hpPercent() == 0) mon->fainted = true;
            }
            // |-damage|p2a: X|88/100|[from] Stealth Rock -> definitely no Boots
            if (args.size() > 2 && (args[2].find("Stealth Rock") != std::string::npos ||
                                    args[2].find("Spikes") != std::string::npos)) {
                mon->tookEntryHazardDamage = true;
            }
        }
    } else if (msg.type == "-status") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->status = args[1];
        }
    } else if (msg.type == "-curestatus") {
        if (ObservedPokemon* mon = findOpponent(args[0])) mon->status.clear();
    } else if (msg.type == "-terastallize") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->teraType = args[1];
        }
    } else if (msg.type == "faint") {
        if (ObservedPokemon* mon = findOpponent(args[0])) {
            mon->fainted = true;
            mon->active = false;
            mon->condition = "0 fnt";
        }
    }
}

const ObservedPokemon* BattleState::opponentActive() const {
    for (const auto& mon : opponents_) {
        if (mon.active) return &mon;
    }
    return nullptr;
}

ObservedPokemon* BattleState::opponentActiveMutable() {
    for (auto& mon : opponents_) {
        if (mon.active) return &mon;
    }
    return nullptr;
}

bool BattleState::isOpponent(const std::string& identArg) const {
    if (ourSide_.empty() || identArg.size() < 2 || identArg[0] != 'p') return false;
    return identArg.substr(0, 2) != ourSide_;
}

ObservedPokemon* BattleState::upsertOpponent(const std::string& identArg,
                                             const std::string& details) {
    const std::string nickname = parseIdent(identArg).nickname;
    auto it = byNickname_.find(nickname);
    if (it != byNickname_.end()) {
        ObservedPokemon* mon = &opponents_[it->second];
        if (!details.empty()) {
            mon->details = details;
            mon->species = speciesFromDetails(details);
        }
        return mon;
    }
    ObservedPokemon mon;
    mon.details = details;
    mon.species = speciesFromDetails(details);
    opponents_.push_back(std::move(mon));
    byNickname_[nickname] = opponents_.size() - 1;
    return &opponents_.back();
}

ObservedPokemon* BattleState::findOpponent(const std::string& identArg) {
    auto it = byNickname_.find(parseIdent(identArg).nickname);
    return it == byNickname_.end() ? nullptr : &opponents_[it->second];
}

void BattleState::applyBoost(const std::string& identArg, const std::string& stat, int delta) {
    Boosts& b = isOpponent(identArg) ? oppBoosts_ : ourBoosts_;
    int* target = stat == "atk"   ? &b.atk
                  : stat == "def" ? &b.def
                  : stat == "spa" ? &b.spa
                  : stat == "spd" ? &b.spd
                  : stat == "spe" ? &b.spe
                                  : nullptr;  // accuracy/evasion: not tracked
    if (!target) return;
    *target = std::clamp(*target + delta, -6, 6);
}

void BattleState::applySideCondition(const std::string& sideArg, const std::string& what,
                                     bool start) {
    // sideArg is "p1: username"; what is "move: Stealth Rock" or "Reflect".
    if (ourSide_.empty() || sideArg.size() < 2) return;
    SideConditions& side =
        (sideArg.substr(0, 2) == ourSide_) ? ourConditions_ : oppConditions_;

    std::string name = what;
    if (size_t colon = name.find(": "); colon != std::string::npos) {
        name = name.substr(colon + 2);
    }
    const std::string id = util::toId(name);

    if (id == "reflect") side.reflect = start;
    else if (id == "lightscreen") side.lightScreen = start;
    else if (id == "auroraveil") side.auroraVeil = start;
    else if (id == "stealthrock") side.stealthRock = start;
    else if (id == "stickyweb") side.stickyWeb = start;
    else if (id == "tailwind") side.tailwind = start;
    else if (id == "spikes") side.spikes = start ? std::min(side.spikes + 1, 3) : 0;
    else if (id == "toxicspikes") side.toxicSpikes = start ? std::min(side.toxicSpikes + 1, 2) : 0;
}

}  // namespace battle
