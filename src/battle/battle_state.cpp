#include "battle/battle_state.h"

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "battle/belief_tracker.h"
#include "battle/request.h"
#include "data/dex.h"
#include "util/ids.h"
#include "util/parse.h"

namespace battle {

namespace {

// "p2a: Skarmory" -> "Skarmory". The side prefix is what isOpponent() reads
// straight off the arg; position letters (a/b) only matter in doubles.
std::string nicknameOf(const std::string& identArg) {
    size_t colon = identArg.find(':');
    if (colon == std::string::npos) return "";
    size_t nameStart = colon + 1;
    while (nameStart < identArg.size() && identArg[nameStart] == ' ') ++nameStart;
    return identArg.substr(nameStart);
}

// "moveprotect" (from "move: Protect") -> "protect".
std::string stripMove(const std::string& id) {
    return id.rfind("move", 0) == 0 ? id.substr(4) : id;
}

// The moves sharing the server's `stall` counter.
bool isStallMove(const std::string& id) {
    return id == "protect" || id == "detect" || id == "endure" || id == "spikyshield" ||
           id == "banefulbunker" || id == "silktrap" || id == "burningbulwark" ||
           id == "kingsshield" || id == "obstruct";
}

// The arg carrying "[of] p2a: X", or nullptr.
const std::string* ofTag(const std::vector<std::string>& args) {
    for (const auto& a : args) {
        if (a.rfind("[of] ", 0) == 0) return &a;
    }
    return nullptr;
}

}  // namespace

int ObservedPokemon::hpPercent() const {
    if (fainted) return 0;
    size_t slash = condition.find('/');
    if (slash == std::string::npos) return isFaintedCondition(condition) ? 0 : 100;
    int num = util::parseInt(condition);
    int den = util::parseInt(std::string_view(condition).substr(slash + 1));
    if (den <= 0) return 100;
    return num > 0 ? std::max(1, num * 100 / den) : 0;  // alive is never 0%
}

void BattleState::noteItem(ObservedPokemon& mon, const std::string& itemId) {
    mon.item = itemId;
    if (!mon.itemSwapped && mon.originalItem.empty()) mon.originalItem = itemId;
}

void BattleState::observe(const protocol::Message& msg, const std::string& ourUserId) {
    beliefs_.get().beforeObserve(msg, *this);  // reads the pre-event state
    observeLine(msg, ourUserId);
    beliefs_.get().afterObserve(msg, *this);
}

void BattleState::observeLine(const protocol::Message& msg, const std::string& ourUserId) {
    const auto& args = msg.args;

    if (observeFieldLine(msg, ourUserId)) return;
    if (args.empty()) return;
    observeActiveLine(msg);
    if (!isOpponent(args[0])) {
        observeOurSideLine(msg);
        return;
    }
    observeOpponentLine(msg);
}

void BattleState::reset() {
    const data::Dex* dex = beliefs_.get().dex();
    const data::Dex* setData = setData_;
    *this = BattleState{};
    setData_ = setData;
    beliefs_.get().setDex(dex);
}

void BattleState::setDex(const data::Dex* dex) {
    beliefs_.get().setDex(dex);
}

// Battle-wide lines that carry no side: player mapping, turn, weather,
// terrain, side conditions, boost lines (both sides). True = consumed.
bool BattleState::observeFieldLine(const protocol::Message& msg, const std::string& ourUserId) {
    const auto& args = msg.args;

    if (msg.type == "player") {
        // |player|p1|username|avatar|rating
        if (args.size() > 1 && util::toId(args[1]) == ourUserId) ourSide_ = args[0];
        return true;
    }

    if (msg.type == "turn") {
        ++ourTurnsOnField_;
        lastMoveWasOurs_ = false;  // nobody has clicked yet this turn
        oppSwitchForced_ = false;
        ourMovedThisTurn_ = oppMovedThisTurn_ = false;
        ourSwitchedThisTurn_ = oppSwitchedThisTurn_ = false;
        turn_ = args.empty() ? turn_ + 1 : util::parseInt(args[0]);
        if (ourFutureSightPending_ > 0) --ourFutureSightPending_;
        if (theirFutureSightPending_ > 0) --theirFutureSightPending_;
        if (ourWishPending_ > 0) --ourWishPending_;
        tickTimers();
        betweenTurns_ = false;
        return true;
    }
    if (msg.type == "upkeep") {
        betweenTurns_ = true;
        return true;
    }
    if (msg.type == "-weather") {
        // |-weather|RainDance / |-weather|none  ([upkeep] repeats keep it set)
        // |-weather|SunnyDay|[from] ability: Drought|[of] p2a: Torkoal
        // Gen 9 announces snow as "Snowscape" (legacy logs: "Snow"); the calc
        // and the sim key every snow effect on "Snow", so alias at the source
        // (audit M1: observed snow did nothing — Falinks CC into Abomasnow
        // priced 260-308 vs the server's 174-206).
        if (!args.empty()) {
            const std::string next = (args[0] == "none")                             ? ""
                                     : (args[0] == "Snowscape" || args[0] == "Hail") ? "Snow"
                                                                                     : args[0];
            bool upkeep = false;
            for (const auto& a : args) upkeep = upkeep || a == "[upkeep]";
            // A fresh weather runs 5 turns (8 with a rock, read retroactively
            // in tickTimers when it outlives 5); upkeep lines change nothing.
            if (next.empty()) {
                weatherTurns_ = 0;
            } else if (!upkeep && next != weather_) {
                weatherTurns_ = betweenTurns_ ? 6 : 5;
            }
            weather_ = next;
        }
        harvestSourceTags(msg);
        return true;
    }
    if (msg.type == "-fieldstart" || msg.type == "-fieldend") {
        // |-fieldstart|move: Psychic Terrain  /  |-fieldstart|move: Trick Room|[of] ...
        if (!args.empty()) {
            const bool start = msg.type == "-fieldstart";
            std::string id = util::toId(args[0]);  // "movepsychicterrain"
            if (id.rfind("move", 0) == 0) id = id.substr(4);
            if (id.find("terrain") != std::string::npos) {
                terrain_ = start ? id : "";
                // 8 with Terrain Extender (tickTimers)
                terrainTurns_ = !start ? 0 : betweenTurns_ ? 6 : 5;
            } else if (id == "trickroom") {
                trickRoom_ = start;
                trickRoomTurns_ = start ? 5 : 0;
            }
        }
        return true;
    }
    if (msg.type == "-sidestart" || msg.type == "-sideend") {
        // |-sidestart|p1: name|move: Stealth Rock
        if (args.size() > 1) applySideCondition(args[0], args[1], msg.type == "-sidestart");
        return true;
    }
    if (msg.type == "-swapsideconditions") {
        // Court Change: every side condition changes sides. The line has NO
        // args, so it must be handled before the empty-args return below.
        std::swap(ourConditions_, oppConditions_);
        return true;
    }
    if (msg.type == "-boost" || msg.type == "-unboost") {
        if (args.size() > 2) {
            int delta = util::parseInt(args[2]);
            applyBoost(args[0], args[1], msg.type == "-boost" ? delta : -delta);
        }
        harvestSourceTags(msg);  // |-boost|...|[from] ability: Intimidate|[of] ...
        return true;
    }
    if (msg.type == "-setboost") {
        // |-setboost|p2a: Eiscue|atk|6 (Belly Drum, Anger Point): an absolute
        // stage, not a delta.
        if (args.size() > 2) setBoost(args[0], args[1], util::parseInt(args[2]));
        return true;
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
        return true;
    }
    if (msg.type == "-clearboost" || msg.type == "-clearallboost") {
        // Rare enough that clearing everything for the affected side(s) is fine.
        if (msg.type == "-clearallboost") {
            ourBoosts_.reset();
            oppBoosts_.reset();
        } else if (!args.empty()) {
            (isOpponent(args[0]) ? oppBoosts_ : ourBoosts_).reset();
        }
        return true;
    }
    if (msg.type == "-invertboost") {
        // |-invertboost|p2a: X|[from] move: Topsy-Turvy: every stage flips sign.
        if (!args.empty()) {
            Boosts& b = isOpponent(args[0]) ? oppBoosts_ : ourBoosts_;
            b = Boosts{-b.atk, -b.def, -b.spa, -b.spd, -b.spe};
        }
        return true;
    }
    if (msg.type == "-copyboost") {
        // |-copyboost|SOURCE|TARGET|[from] move: Psych Up: SOURCE takes
        // TARGET's stages. Both actives in singles, so it is a side copy.
        if (args.size() > 1) {
            Boosts& src = isOpponent(args[0]) ? oppBoosts_ : ourBoosts_;
            const Boosts& tgt = isOpponent(args[1]) ? oppBoosts_ : ourBoosts_;
            src = tgt;
        }
        return true;
    }
    if (msg.type == "-swapboost") {
        // |-swapboost|SOURCE|TARGET|atk, spa|[from] move: Power Swap — the
        // listed stats swap (Heart Swap lists none: all of them).
        if (args.size() > 1) {
            Boosts& a = isOpponent(args[0]) ? oppBoosts_ : ourBoosts_;
            Boosts& b = isOpponent(args[1]) ? oppBoosts_ : ourBoosts_;
            const std::string list =
                args.size() > 2 && args[2].rfind("[", 0) != 0 ? args[2] : "atk, def, spa, spd, spe";
            const auto listed = [&](const char* stat) {
                return list.find(stat) != std::string::npos;
            };
            if (listed("atk")) std::swap(a.atk, b.atk);
            if (listed("def")) std::swap(a.def, b.def);
            if (listed("spa")) std::swap(a.spa, b.spa);
            if (listed("spd")) std::swap(a.spd, b.spd);
            if (listed("spe")) std::swap(a.spe, b.spe);
        }
        return true;
    }

    return false;
}

// Lines about whichever ACTIVE slot they name: switch-in resets, Transform,
// volatile starts / ends, [from] / [of] source tags.
void BattleState::observeActiveLine(const protocol::Message& msg) {
    const auto& args = msg.args;

    // Boosts and volatiles belong to the active slot: switches reset them.
    // NOT |replace|: Illusion breaking changes the species label, not the
    // mon — its boosts, volatiles and time on the field all stay.
    // Shed Tail hands its Substitute to the arrival (|switch|...|[from] Shed
    // Tail); Baton Pass hands over boosts and the volatiles it passes.
    if ((msg.type == "switch" || msg.type == "drag") && !ourSide_.empty()) {
        const std::string* from = protocol::fromTag(args, 2);
        const bool shedTail = from && from->find("Shed Tail") != std::string::npos;
        const bool batonPass = from && from->find("Baton Pass") != std::string::npos;
        if (!batonPass) (isOpponent(args[0]) ? oppBoosts_ : ourBoosts_).reset();
        if (!isOpponent(args[0])) {
            const bool keepSub = ourSubstitute_ && (shedTail || batonPass);
            const bool keepPassed = batonPass;
            ourSubstitute_ = keepSub;
            ourLeechSeed_ = keepPassed && ourLeechSeed_;
            ourConfused_ = keepPassed && ourConfused_;
            ourEncored_ = false;
            ourTypesOverride_.clear();  // typechange reverts on switch-out
            ourTimers_.leaveField();
            ourBoosterPopped_ = ourItemNewSinceMove_ = false;
            ourTransformedInto_.clear();  // Transform ends on switch-out
            ourTransformedLevel_ = 0;
            ourSwitchedThisTurn_ = true;
            ourMovedThisTurn_ = false;
            ourActiveNick_ = nicknameOf(args[0]);
            ourTurnsOnField_ = 0;
            ourActiveAbility_.clear();
            if (args.size() > 1) {  // -transform snapshots these
                ourActiveSpecies_ = speciesFromDetails(args[1]);
                ourActiveLevel_ = levelFromDetails(args[1]);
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
            // Our Ditto copies THEIR active: species and level for the stat
            // rebuild (the request keeps sending Ditto's baseStoredStats, S7).
            if (const ObservedPokemon* target = findOpponent(args[1])) {
                ourTransformedInto_ = target->species;
                ourTransformedLevel_ = target->level();
            }
        }
        harvestSourceTags(msg);  // [from] ability: Imposter
    }

    // Volatile starts/ends (both sides).
    if ((msg.type == "-start" || msg.type == "-end") && args.size() > 1) {
        const bool start = msg.type == "-start";
        const std::string what = util::toId(args[1]);  // "Substitute", "move: Leech Seed"...
        const bool opponentSide = isOpponent(args[0]);
        auto apply = [&](bool& sub, bool& leech, bool& conf, bool& enc) {
            if (what.find("substitute") != std::string::npos)
                sub = start;
            else if (what.find("leechseed") != std::string::npos)
                leech = start;
            else if (what == "confusion")
                conf = start;
            else if (what.find("encore") != std::string::npos)
                enc = start;
        };
        // Type change (Protean/Libero, Soak, ...): the server states the FULL
        // new typing, slash-joined ("Water/Flying"). Every typechange start
        // looks the same regardless of its [from]. Tracked for BOTH sides:
        // the request never states our own types either.
        // A start line with no types arg (the next field is a "[from]" tag)
        // states nothing: fall back to the species typing rather than
        // parsing the tag as a type.
        const auto applyTypechange = [&](std::vector<std::string>& override) {
            if (what != "typechange") return;
            override.clear();
            if (start && args.size() > 2 && args[2].rfind("[", 0) != 0) {
                const std::string& joined = args[2];
                for (size_t pos = 0; pos < joined.size();) {
                    size_t slash = joined.find('/', pos);
                    if (slash == std::string::npos) slash = joined.size();
                    if (slash > pos) override.push_back(joined.substr(pos, slash - pos));
                    pos = slash + 1;
                }
            }
        };
        if (opponentSide) {
            if (ObservedPokemon* mon = findOpponent(args[0])) {
                apply(mon->substitute, mon->leechSeed, mon->confused, mon->encored);
                applyTypechange(mon->typesOverride);
            }
        } else {
            apply(ourSubstitute_, ourLeechSeed_, ourConfused_, ourEncored_);
            applyTypechange(ourTypesOverride_);
        }
        harvestSourceTags(msg);  // |-start|...|confusion|[from] ability: Poison Puppeteer|[of]
    }

    // Turn-counted volatiles, sleep / toxic counters, recharge, |cant| — for
    // whichever side the line names.
    observeTimers(msg);

    if (!args.empty() && !ourSide_.empty() && args[0].size() > 2) {
        const bool theirs = isOpponent(args[0]);
        bool& wish = theirs ? theirHealingWish_ : ourHealingWish_;
        const std::string id = args.size() > 1 ? util::toId(args[1]) : "";
        if (msg.type == "-terastallize" && !theirs) ourTeraUsed_ = true;
        if (msg.type == "move") {
            healingWishClick_ = id == "healingwish" || id == "lunardance";
            if (healingWishClick_) wish = true;
        } else if (msg.type == "-fail" && healingWishClick_) {
            wish = false;
        } else if (msg.type == "-heal") {
            const std::string* from = protocol::fromTag(args, 2);
            if (from && (from->find("Healing Wish") != std::string::npos ||
                         from->find("Lunar Dance") != std::string::npos)) {
                wish = false;
            }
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
    // |-start|p2a: Slowking|move: Future Sight
    if (msg.type == "-start" && args.size() > 1 && isOpponent(args[0])) {
        const std::string started = stripMove(util::toId(args[1]));
        if (started == "futuresight" || started == "doomdesire") {
            const auto it = byNickname_.find(nicknameOf(args[0]));
            theirFutureSightPending_ = 3;
            theirFutureSightBy_ = it == byNickname_.end() ? -1 : static_cast<int>(it->second);
            theirFutureSightMove_ = started;
        }
    }
    if (msg.type == "-end" && args.size() > 1) {
        const std::string ended = util::toId(args[1]);
        if (ended == "movefuturesight" || ended == "movedoomdesire") {
            lastMoveWasOurs_ = false;
        }
    }

    // Item/ability evidence rides on lines of every type and on EITHER
    // side's ident (Rocky Helmet chip lands on OUR mon with "[of] p2a: X").
    // Switch lines are excluded: their [from] names the OUTGOING mon's item
    // (Eject Button) and is read in handleOpponentSwitch.
    if (msg.type == "-heal" || msg.type == "-damage" || msg.type == "-status" ||
        msg.type == "-curestatus" || msg.type == "-fail" || msg.type == "-activate" ||
        msg.type == "-immune" || msg.type == "-enditem" || msg.type == "-block" ||
        msg.type == "-item") {
        harvestSourceTags(msg);
    }
}

// Lines about OUR mon (the request carries the rest of our side).
void BattleState::observeOurSideLine(const protocol::Message& msg) {
    const auto& args = msg.args;
    // A bounced or Dancer-copied move is nobody's click.
    const std::string* moveFrom = msg.type == "move" ? protocol::fromTag(args, 2) : nullptr;
    const bool copied = moveFrom && moveFrom->find("ability:") != std::string::npos;
    if (msg.type == "-enditem" && args.size() > 1 && util::toId(args[1]) == "boosterenergy") {
        ourBoosterPopped_ = true;
    }
    // A Sleep Talk callee is not a click either: its failure says nothing
    // about choosing that move awake.
    const bool called = moveFrom && moveFrom->find("Sleep Talk") != std::string::npos;
    if (copied || called) {
        lastMoveWasOurs_ = false;
    } else if (msg.type == "move" && args.size() > 1) {
        ourItemNewSinceMove_ = false;
        ourLastMove_ = util::toId(args[1]);
        ourLastMoveFailed_ = false;  // fresh click: no verdict yet
        ourLastMoveImmune_ = false;
        ourLastMoveFailTarget_.clear();
        lastMoveWasOurs_ = true;
        ourMovedThisTurn_ = true;
        // Delayed-move locks: legal again on the 3rd (FS) / 2nd (Wish)
        // |turn| after the click. Don't extend on a re-click that -failed
        // against an existing pending (would push the window out).
        if ((ourLastMove_ == "futuresight" || ourLastMove_ == "doomdesire") &&
            ourFutureSightPending_ == 0) {
            ourFutureSightPending_ = 3;
            ourFutureSightUser_ = nicknameOf(args[0]);
            ourFutureSightMove_ = ourLastMove_;
        } else if (ourLastMove_ == "wish" && ourWishPending_ == 0) {
            ourWishPending_ = 2;
            ourWisher_ = nicknameOf(args[0]);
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
    // |replace|p1a: Zoroark|Zoroark, L80: OUR Illusion broke. Nothing
    // switched (boosts, volatiles, turn counters all stay); only the
    // species the -transform snapshot reads changes.
    // |detailschange|p1a: Us|Terapagos-Terastal, L80: same mon, new
    // forme — what an Impostor would copy from now on (LOW list).
    if ((msg.type == "replace" || msg.type == "detailschange") && args.size() > 1) {
        ourActiveSpecies_ = speciesFromDetails(args[1]);
        ourActiveLevel_ = levelFromDetails(args[1]);
    }
    if (msg.type == "-damage" && args.size() > 1 && protocol::fromTag(args, 2) == nullptr) {
        ++ourTimesAttacked_[nicknameOf(args[0])];  // Rage Fist, our side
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
        // Its action is spent, like a |move| (not on "ability: X|...|[of]",
        // which names the holder that stopped the other side).
        if (args.size() < 2 || args[1].rfind("ability: ", 0) != 0) ourMovedThisTurn_ = true;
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
        // Our Trace copied it from their active: that names THEIR ability.
        const std::string* from = protocol::fromTag(args, 2);
        const std::string* of = ofTag(args);
        if (from && from->find("Trace") != std::string::npos && of) {
            if (ObservedPokemon* foe = findOpponent(of->substr(5));
                foe && foe->transformedInto.empty()) {
                foe->noteAbility(ourActiveAbility_);
            }
        }
        if (ourActiveAbility_ == "intrepidsword" || ourActiveAbility_ == "dauntlessshield") {
            ourSwordShieldFired_.push_back(nicknameOf(args[0]));
        }
    }
    // |-item|p1a: Us|Leftovers|[from] move: Trick — the item that just
    // landed on OUR slot is the one THEIR active was generated with.
    if (msg.type == "-item" && args.size() > 1) {
        const std::string* from = protocol::fromTag(args, 2);
        const bool trick = from && (from->find("Trick") != std::string::npos ||
                                    from->find("Switcheroo") != std::string::npos);
        if (trick) {
            ourItemNewSinceMove_ = true;
            if (ObservedPokemon* them = opponentActiveMutable()) {
                if (them->originalItem.empty()) them->originalItem = util::toId(args[1]);
            }
        }
    }
}

// Lines about THEIR mon: the reveal ledger (species, moves, items,
// abilities, tera, HP, status, faints).
void BattleState::observeOpponentLine(const protocol::Message& msg) {
    const auto& args = msg.args;
    if (msg.type == "switch" || msg.type == "drag") {
        handleOpponentSwitch(msg);
    } else if (msg.type == "replace") {
        handleReplace(args);
    } else if (msg.type == "detailschange") {
        // |detailschange|p2a: X|Ogerpon-Wellspring-Tera, L80: full details.
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->details = args[1];
            mon->species = speciesFromDetails(args[1]);
        }
    } else if (msg.type == "-formechange") {
        // |-formechange|p2a: X|Cramorant-Gorging| carries the BARE species —
        // taking it as the details dropped the level token and level() read
        // 100 (Cramorant, Minior, Morpeko, Darmanitan, Cherrim, Meloetta).
        // Only the species token of the existing details changes.
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            const std::string species = speciesFromDetails(args[1]);
            const size_t comma = mon->details.find(',');
            mon->details =
                comma == std::string::npos ? species : species + mon->details.substr(comma);
            mon->species = species;
        }
    } else if (msg.type == "cant") {
        // |cant|p2a: X|slp / par / flinch / recharge / nopp|Move / move:
        // Taunt|Move ... — a turn they held the field without choosing (the
        // stay streak counts it, the tendency rates skip it: `called`), and
        // no executed move: a stale lastMove would price their next Protect
        // as a 1/3 repeat. A named move is a reveal (no PP spent); "nopp"
        // is the server's proof that its PP is gone. The sleep / recharge
        // counters are kept by observeTimers.
        // |cant|p2a: Tsareena|ability: Queenly Majesty|Fake Out|[of] p1a: Us
        // names the HOLDER, and the move is the other side's.
        if (args.size() > 1 && args[1].rfind("ability: ", 0) == 0 && ofTag(args)) {
            if (ObservedPokemon* mon = findOpponent(args[0])) {
                mon->noteAbility(util::toId(args[1].substr(9)));
            }
        } else if (ObservedPokemon* mon = findOpponent(args[0])) {
            oppMovedThisTurn_ = true;  // a spent action, for Taunt's and Encore's +1
            std::string revealed;
            if (args.size() > 2 && !args[2].empty() && args[2][0] != '[') {
                revealed = util::toId(args[2]);
                if (mon->transformedInto.empty() && revealed != "struggle") {
                    bool known = false;
                    for (const auto& m : mon->moves) known = known || m == revealed;
                    if (!known) {
                        mon->moves.push_back(revealed);
                        mon->moveUses.push_back(0);
                        mon->moveUsesPressured.push_back(0);
                    }
                    if (args[1] == "nopp") {
                        bool listed = false;
                        for (const auto& m : mon->ppOut) listed = listed || m == revealed;
                        if (!listed) mon->ppOut.push_back(revealed);
                    }
                }
            }
            oppActions_.push_back({turn_, /*isSwitch=*/false, revealed, false, ourActiveSpecies_,
                                   mon->species, /*called=*/true});
            // lastMove itself is kept: a Choice lock still keys on it. The
            // root import blanks the SIM's lastMove off timers.cantLastTurn.
        }
    } else if (msg.type == "move") {
        // |move|p2a: Nick|Knock Off|p1a: Us[|[from] ...]
        ObservedPokemon* mon = findOpponent(args[0]);
        lastMoveWasOurs_ = false;  // their click is now the most recent action
        oppSwitchForced_ = false;  // they acted: whatever popped is resolved
        oppMovedThisTurn_ = true;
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
            //   - a TRANSFORMED mon (Impostor Ditto) is clicking OUR copied
            //     moves: recording them would file our moveset under Ditto
            //     for the rest of the game (the copy ends on switch-out).
            const std::string* from = protocol::fromTag(args, 2);
            const bool fromAbility = from != nullptr && from->find("ability:") != std::string::npos;
            const bool isStruggle = moveId == "struggle";
            if (!fromAbility) {
                oppActions_.push_back({turn_, /*isSwitch=*/false, moveId, false, ourActiveSpecies_,
                                       mon->species,
                                       /*called=*/from != nullptr || isStruggle});
                // A Sleep Talk callee is not what they are locked into: the
                // Sleep Talk line before it already set lastMove.
                const bool sleepTalkCallee = from && from->find("Sleep Talk") != std::string::npos;
                if (!from && !isStruggle && !mon->lastMove.empty() && mon->lastMove != moveId &&
                    mon->lastMove != "struggle" && !mon->itemNewSinceMove && !mon->itemSwapped &&
                    mon->lastItem.empty()) {
                    mon->noChoiceItem = true;
                }
                if (!sleepTalkCallee) mon->lastMove = moveId;
                mon->itemNewSinceMove = false;
                if (!isStruggle && mon->transformedInto.empty()) {
                    size_t idx = mon->moves.size();
                    for (size_t i = 0; i < mon->moves.size(); ++i) {
                        if (mon->moves[i] == moveId) {
                            idx = i;
                            break;
                        }
                    }
                    if (idx == mon->moves.size()) {
                        mon->moves.push_back(moveId);
                        mon->moveUses.push_back(0);
                        mon->moveUsesPressured.push_back(0);
                    }
                    if (from == nullptr) {
                        ++mon->moveUses[idx];
                        // Pressure's extra PP needs a target on our side or the
                        // `mustpressure` flag (Stealth Rock / Spikes / Toxic
                        // Spikes carry it; Sticky Web does not: 1 PP).
                        if (ourActiveAbility_ == "pressure" && moveId != "stickyweb") {
                            ++mon->moveUsesPressured[idx];
                        }
                        unmaskIllusion(moveId);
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
                immuneMon->noteAbility(util::toId(args[1].substr(kPrefix.size())));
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
    } else if (msg.type == "-fail") {
        // |-fail|p2a: Foe|par (Thunder Wave into a paralyzed mon), |-fail|p2a:
        // Foe|move: Substitute — a fizzle reported on THEIR slot right after
        // OUR click is our click's verdict just like |-immune| is; it used to
        // fall through, so a re-applied status never counted as no-progress.
        // Their own moves failing on their own slot (Protect, Substitute at
        // low HP) arrive after their |move| line, which retired our claim.
        if (lastMoveWasOurs_) {
            ourLastMoveFailed_ = true;
            if (const ObservedPokemon* mon = findOpponent(args[0])) {
                ourLastMoveFailTarget_ = mon->species;
            }
        }
    } else if (msg.type == "-ability") {
        // |-ability|p2a: Foe|Intimidate|boost. A traced ability is announced
        // as |-ability|p2a: Foe|<copied>|Trace|[from] ability: Trace|[of] ...:
        // the mon's OWN ability is Trace, which is what set inference wants.
        // A transformed mon (Imposter Ditto) announces the COPIED ability
        // (Intimidate, Pressure, Drought): file nothing on its own record —
        // Ditto's only role would become incompatible and the set collapse
        // (S5/S8). The `move` handler carries the same guard.
        if (ObservedPokemon* mon = findOpponent(args[0]);
            mon && args.size() > 1 && mon->transformedInto.empty()) {
            const std::string* from = protocol::fromTag(args, 2);
            const std::string named = util::toId(args[1]);
            if (from && from->find("Trace") != std::string::npos) {
                mon->ability = "trace";
                mon->tracedAbility = named;
            } else {
                mon->noteAbility(named);
            }
            if (named == "intrepidsword" || named == "dauntlessshield") {
                mon->swordShieldFired = true;  // once per battle
            }
        }
    } else if (msg.type == "-item") {
        // |-item|p2a: Foe|Choice Scarf ([from] ability: Frisk|[of] p1a: Us)
        // reveals the held item. With "[from] move: Trick" the item shown is
        // the one they just RECEIVED — the live item, not the generated one.
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            const std::string id = util::toId(args[1]);
            const std::string* from = protocol::fromTag(args, 2);
            const bool trick = from && (from->find("Trick") != std::string::npos ||
                                        from->find("Switcheroo") != std::string::npos);
            // A STOLEN item (Magician / Pickpocket / Thief / Covet) came from
            // our mon: it is held now but says nothing about the generated
            // set (S14 — it used to become originalItem and collapse every
            // role, S5).
            const bool stolen = from && (from->find("Magician") != std::string::npos ||
                                         from->find("Pickpocket") != std::string::npos ||
                                         from->find("Thief") != std::string::npos ||
                                         from->find("Covet") != std::string::npos);
            if (trick || stolen) {
                mon->item = id;
                mon->itemSwapped = true;
                mon->itemNewSinceMove = true;
            } else {
                noteItem(*mon, id);
            }
        }
    } else if (msg.type == "-enditem") {
        // |-enditem|p2a: Foe|Sitrus Berry|[eat] / |[from] move: Knock Off /
        // |[silent]|[from] move: Trick (they tricked it away and got nothing).
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            const std::string id = util::toId(args[1]);
            mon->noteItemConsumed(id);
            if (id == "boosterenergy") mon->boosterPoppedThisStay = true;
            const std::string* from = protocol::fromTag(args, 2);
            if (from && (from->find("Trick") != std::string::npos ||
                         from->find("Switcheroo") != std::string::npos)) {
                mon->itemSwapped = true;
            }
            // Eject Button / Eject Pack pop right before the switch they
            // force: that switch is the rules' doing, not a decision.
            if (id == "ejectbutton" || id == "ejectpack") oppSwitchForced_ = true;
        }
    } else if (msg.type == "-damage" || msg.type == "-heal" || msg.type == "-sethp") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            // A |-damage| with no [from] tag is a move's damage: Rage Fist.
            if (msg.type == "-damage" && protocol::fromTag(args, 2) == nullptr) {
                ++mon->timesAttacked;
            }
            mon->condition = args[1];
            mon->status = statusFromCondition(args[1]);
            // Revival Blessing in singles arrives as a |-heal| on the BENCHED
            // slot with no |switch| at all, so clearing `fainted` only in the
            // switch handler left a live 50%-HP mon reading as dead until it
            // came in — which also gated the endgame solver's alive count.
            // Any HP line that parses to nonzero HP means this mon is alive.
            if (mon->fainted) {
                mon->fainted = false;  // hpPercent() shortcuts on it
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
    } else if (msg.type == "-activate") {
        // |-activate|p2a: Foe|ability: Emergency Exit — the switch that
        // follows is forced. (Bare "ability: X" / "item: X" reveals are
        // harvested above for every -activate line.)
        if (args.size() > 1) {
            const std::string what = util::toId(args[1]);
            if (what == "abilityemergencyexit" || what == "abilitywimpout") {
                oppSwitchForced_ = true;
            }
        }
    } else if (msg.type == "faint") {
        if (ObservedPokemon* mon = findOpponent(args[0])) {
            mon->fainted = true;
            mon->active = false;
            mon->condition = "0 fnt";
        }
    }
}

void BattleState::handleOpponentSwitch(const protocol::Message& msg) {
    const auto& args = msg.args;
    // THEIR active changing ends our click's claim on the lines that
    // follow it. An Intimidate replacement's |-fail|p1a: Us|unboost|[from]
    // ability: Clear Body and a Toxic Spikes |-immune| on the incoming mon
    // both arrive after our move already resolved, and charging them to it
    // vetoed a move on the very turn it scored the KO. The standing verdict
    // itself is kept: it is pinned to the species it was recorded against
    // (ourLastMoveFailTarget_), so it cannot land on the arriving mon.
    lastMoveWasOurs_ = false;
    // |switch|p2a: Nick|Great Tusk, L77|100/100[|[from] U-turn]
    const std::string* from = protocol::fromTag(args, 2);
    // Item/ability-forced switches. The live server announces the trigger
    // on the line BEFORE the switch (|-enditem| Eject Button/Pack, see
    // oppSwitchForced_); a sim build that tags the switch itself with
    // "[from] item: Eject Button" / "[from] ability: Emergency Exit" is read
    // here too, and that tag names the OUTGOING mon's item/ability.
    const bool fromItem = from && from->find("item:") != std::string::npos;
    const bool fromAbility = from && from->find("ability:") != std::string::npos;
    const bool shedTail = from && from->find("Shed Tail") != std::string::npos;
    const bool batonPass = from && from->find("Baton Pass") != std::string::npos;
    const bool forced = oppSwitchForced_ || fromItem || fromAbility;
    oppSwitchForced_ = false;

    bool hadActive = false;
    bool passedSub = false;
    ObservedPokemon* outgoing = nullptr;
    for (auto& mon : opponents_) {
        if (mon.active) {
            hadActive = true;
            outgoing = &mon;
            passedSub = mon.substitute && (shedTail || batonPass);
        }
    }
    if (outgoing && (fromItem || fromAbility)) {
        const std::string named = util::toId(from->substr(from->find(':') + 1));
        if (fromItem) {
            outgoing->noteItemConsumed(named);  // Eject Button/Pack are consumed
        } else {
            outgoing->noteAbility(named);
        }
    }
    // Profile log: a |switch| is one of their decisions (|drag| is forced
    // by a phaze, |replace| is Illusion bookkeeping — neither is). It's a
    // pivot READ only if their previous active was still standing; a
    // fainted previous active (its faint handler cleared the active flag,
    // so nobody is active now) makes the switch rule-forced.
    const std::string outgoingSpecies = outgoing ? outgoing->species : "";
    if (msg.type == "switch") {
        const bool afterOwnFaint = !hadActive && !opponents_.empty();
        // Their LEAD is not a decision anyone can read (no team preview in
        // randbats) — the offline extractor skips it, so the population
        // pivot baseline the profile is scored against was measured with
        // leads excluded. Logging it gave every opponent one phantom pivot.
        if (oppLeadSwitchSeen_) {
            oppActions_.push_back({turn_, /*isSwitch=*/true, "", afterOwnFaint, ourActiveSpecies_,
                                   outgoingSpecies,
                                   /*called=*/forced});
        }
        oppLeadSwitchSeen_ = true;
    } else {
        // |drag| (Roar / Whirlwind / Dragon Tail / Circle Throw): nobody
        // decided, but their active DID change — logged as a called switch
        // so the stay streak and the arrival's turnsOnField restart (S10:
        // the Roar'd-in mon inherited the departed mon's streak, and the
        // fix15 multiplier was applied at the wrong index right after we
        // phazed).
        oppActions_.push_back({turn_, /*isSwitch=*/true, "", false, ourActiveSpecies_,
                               outgoingSpecies, /*called=*/true});
    }
    oppSwitchedThisTurn_ = true;
    oppMovedThisTurn_ = false;
    for (auto& mon : opponents_) {
        mon.active = false;
        mon.substitute = mon.leechSeed = mon.confused = mon.encored = false;
        mon.timers.leaveField();
        mon.transformedInto.clear();  // Transform ends on switch-out
        mon.transformedLevel = 0;
        mon.tracedAbility.clear();  // it traces again on the next entry
        mon.boosterPoppedThisStay = false;  // the Booster boost ends with the stay (S6)

        mon.typesOverride.clear();  // typechange reverts on switch-out
        // Leaving the field ends a Choice lock: the OUTGOING mon's lastMove
        // must not follow it to the bench (S12; predictSet collapsed a
        // benched Scarf pivot to its last click).
        mon.lastMove.clear();
    }
    // Remember the arrival's entry as it stands BEFORE this switch touches
    // it: if the arrival is a disguised Zoroark, |replace| restores exactly
    // this (see handleReplace).
    activeIsDisguised_ = false;
    if (ObservedPokemon* existing = findOpponent(args[0])) {
        preSwitchSnapshot_ = *existing;
    } else {
        preSwitchSnapshot_.reset();
    }
    ObservedPokemon* mon = upsertOpponent(args[0], args.size() > 1 ? args[1] : "");
    if (args.size() > 2) {
        mon->condition = args[2];
        mon->status = statusFromCondition(args[2]);
    }
    // Revival Blessing: a previously-fainted mon can re-enter alive. The
    // stale fainted flag made hpPercent() return 0 forever — the gKO
    // fast-path fired "guaranteed" KOs into a phantom 0%-HP target (S31
    // g154: Rampardos at 3% clicked Life Orb EQ and died to recoil).
    if (mon->fainted && args.size() > 2 && !isFaintedCondition(args[2])) {
        mon->fainted = false;
    }
    mon->active = true;
    mon->substitute = passedSub;
    mon->lastMove.clear();  // switching breaks a choice lock
    if (oppConditions_.stealthRock || oppConditions_.spikes > 0) {
        mon->enteredWithHazards = true;  // if no chip follows -> likely Boots
    }
    if (oppConditions_.stealthRock) mon->enteredWithStealthRock = true;
}

void BattleState::unmaskIllusion(const std::string& moveId) {
    ObservedPokemon* mon = opponentActiveMutable();
    if (!setData_ || !mon || mon->itemSwapped) return;
    const auto knows = [&](const std::string& species, const std::string& move) {
        const data::RandbatsSet* set = setData_->randbats(species);
        if (!set) return false;
        for (const auto& role : set->roles) {
            if (std::find(role.moves.begin(), role.moves.end(), move) != role.moves.end()) {
                return true;
            }
        }
        return false;
    };
    if (!setData_->randbats(mon->species) || knows(mon->species, moveId)) return;
    const bool isZoroark = mon->species.rfind("Zoroark", 0) == 0;
    // Everything it clicked this stay has to fit.
    std::vector<std::string> clicked;
    for (size_t i = 0; i < mon->moves.size(); ++i) {
        int before = 0;
        if (preSwitchSnapshot_ && !isZoroark) {
            for (size_t j = 0; j < preSwitchSnapshot_->moves.size(); ++j) {
                if (preSwitchSnapshot_->moves[j] == mon->moves[i]) {
                    before = preSwitchSnapshot_->moveUses[j];
                }
            }
        }
        if (mon->moveUses[i] > before) clicked.push_back(mon->moves[i]);
    }
    for (const auto& other : opponents_) {
        if (&other != mon && other.species.rfind("Zoroark", 0) == 0) return;  // one per team
    }
    for (const char* species : {"Zoroark", "Zoroark-Hisui"}) {
        const data::RandbatsSet* set = setData_->randbats(species);
        if (!set || mon->species == species ||
            !std::all_of(clicked.begin(), clicked.end(),
                         [&](const std::string& m) { return knows(species, m); })) {
            continue;
        }
        const std::string details = std::string(species) + ", L" + std::to_string(set->level);
        if (isZoroark) {  // the other of the two
            if (!activeIsDisguised_) return;
            mon->species = species;
            mon->details = details;
            return;
        }
        if (opponents_.size() >= 6) return;
        const std::string condition = mon->condition;
        handleReplace({ourSide_ == "p1" ? "p2a: Zoroark" : "p1a: Zoroark", details, condition});
        activeIsDisguised_ = true;
        return;
    }
}

void BattleState::handleReplace(const std::vector<std::string>& args) {
    activeIsDisguised_ = false;
    // |replace|p2a: Zoroark|Zoroark-Hisui, L80, F[|<condition>]: the active
    // slot was a Zoroark wearing another party member's species and
    // nickname. Everything recorded on the disguise entry since it "switched
    // in" — moves, PP clicks, HP, status, volatiles, item/ability evidence —
    // was really Zoroark's; the disguise entry goes back to what it was
    // before that switch (it is still a real, unrevealed party member).
    // Boosts, our field counters and the profile log are untouched: nothing
    // switched.
    size_t disguiseIdx = opponents_.size();
    for (size_t i = 0; i < opponents_.size(); ++i) {
        if (opponents_[i].active) disguiseIdx = i;
    }
    const std::string details = args.size() > 1 ? args[1] : "";
    if (disguiseIdx == opponents_.size()) {  // nothing was active: plain reveal
        ObservedPokemon* mon = upsertOpponent(args[0], details);
        mon->active = true;
        if (args.size() > 2) mon->condition = args[2];
        return;
    }
    const std::string realNick = nicknameOf(args[0]);
    auto sameEntry = byNickname_.find(realNick);
    if (sameEntry != byNickname_.end() && sameEntry->second == disguiseIdx) {
        // Disguise and real mon share a nickname (both unnamed "Zoroark"?):
        // nothing to migrate, just relabel.
        ObservedPokemon& mon = opponents_[disguiseIdx];
        if (!details.empty()) {
            mon.details = details;
            mon.species = speciesFromDetails(details);
        }
        if (args.size() > 2) mon.condition = args[2];
        return;
    }

    const ObservedPokemon evidence = opponents_[disguiseIdx];
    // Restore the disguise entry (pristine if this switch created it).
    ObservedPokemon base;
    if (preSwitchSnapshot_) {
        base = *preSwitchSnapshot_;
    } else {
        base.species = evidence.species;
        base.details = evidence.details;
    }
    base.active = false;
    opponents_[disguiseIdx] = base;

    // upsert may reallocate opponents_: index into it afterwards.
    upsertOpponent(args[0], details);
    ObservedPokemon& real = opponents_[byNickname_[realNick]];
    const ObservedPokemon& disguise = opponents_[disguiseIdx];

    real.active = true;
    real.fainted = false;
    real.condition = args.size() > 2 ? args[2] : evidence.condition;
    real.status = evidence.status;
    real.substitute = evidence.substitute;
    real.leechSeed = evidence.leechSeed;
    real.confused = evidence.confused;
    real.encored = evidence.encored;
    real.typesOverride = evidence.typesOverride;
    real.lastMove = evidence.lastMove;
    if (!evidence.teraType.empty()) real.teraType = evidence.teraType;
    real.enteredWithHazards = real.enteredWithHazards || evidence.enteredWithHazards;
    real.tookEntryHazardDamage = real.tookEntryHazardDamage || evidence.tookEntryHazardDamage;
    real.timers = evidence.timers;
    real.noChoiceItem = real.noChoiceItem || (evidence.noChoiceItem && !disguise.noChoiceItem);
    real.timesAttacked += std::max(0, evidence.timesAttacked - disguise.timesAttacked);
    // Item/ability evidence that appeared while disguised (differs from what
    // the disguise entry had before) belongs to the real mon.
    if (evidence.item != disguise.item && !evidence.item.empty()) real.item = evidence.item;
    if (evidence.lastItem != disguise.lastItem && !evidence.lastItem.empty()) {
        real.lastItem = evidence.lastItem;
        real.item.clear();
    }
    if (evidence.originalItem != disguise.originalItem && real.originalItem.empty()) {
        real.originalItem = evidence.originalItem;
    }
    if (evidence.itemSwapped && !disguise.itemSwapped) real.itemSwapped = true;
    if (evidence.ability != disguise.ability && !evidence.ability.empty()) {
        real.ability = evidence.ability;
    }
    if (real.ability.empty()) real.ability = "illusion";  // the |replace| proves it
    // Moves clicked while disguised: whatever exceeds the disguise entry's
    // prior ledger.
    for (size_t i = 0; i < evidence.moves.size(); ++i) {
        const std::string& moveId = evidence.moves[i];
        int baseUses = 0, basePressured = 0;
        bool baseKnew = false;
        for (size_t j = 0; j < disguise.moves.size(); ++j) {
            if (disguise.moves[j] == moveId) {
                baseKnew = true;
                baseUses = disguise.moveUses[j];
                basePressured = disguise.moveUsesPressured[j];
            }
        }
        const int uses = evidence.moveUses[i] - baseUses;
        const int pressured = evidence.moveUsesPressured[i] - basePressured;
        if (baseKnew && uses <= 0) continue;  // known before the disguise: not new evidence
        size_t idx = real.moves.size();
        for (size_t j = 0; j < real.moves.size(); ++j) {
            if (real.moves[j] == moveId) idx = j;
        }
        if (idx == real.moves.size()) {
            real.moves.push_back(moveId);
            real.moveUses.push_back(0);
            real.moveUsesPressured.push_back(0);
        }
        real.moveUses[idx] += std::max(0, uses);
        real.moveUsesPressured[idx] += std::max(0, pressured);
    }
    preSwitchSnapshot_.reset();
}

void BattleState::harvestSourceTags(const protocol::Message& msg) {
    const auto& args = msg.args;
    if (msg.type == "switch" || msg.type == "drag" || msg.type == "replace") return;
    // Bare |-activate|p2a: Foe|ability: Supreme Overlord / item: Custap
    // Berry|[consumed]: the holder is the line's own ident (a Mummy line's
    // [of] is the mon whose ability got replaced, not the holder).
    if (msg.type == "-activate" && args.size() > 1) {
        const std::string& what = args[1];
        if (isOpponent(args[0])) {
            if (ObservedPokemon* mon = findOpponent(args[0])) {
                if (what.rfind("ability: ", 0) == 0) {
                    mon->noteAbility(util::toId(what.substr(9)));
                } else if (what.rfind("item: ", 0) == 0) {
                    const std::string id = util::toId(what.substr(6));
                    bool consumed = false;
                    for (const auto& a : args) consumed = consumed || a == "[consumed]";
                    if (consumed) {
                        mon->noteItemConsumed(id);
                    } else {
                        noteItem(*mon, id);
                    }
                } else if (what == "move: Poltergeist" && args.size() > 2) {
                    noteItem(*mon, util::toId(args[2]));  // it names the target's item
                }
            }
        }
    }
    // |-start|p2a: Foe|ability: Flash Fire: the first absorb.
    if (msg.type == "-start" && args.size() > 1 && isOpponent(args[0]) &&
        args[1].rfind("ability: ", 0) == 0) {
        if (ObservedPokemon* mon = findOpponent(args[0])) {
            mon->noteAbility(util::toId(args[1].substr(9)));
        }
    }
    const std::string* from = protocol::fromTag(args, 0);
    if (!from) return;
    const bool isItem = from->find("[from] item: ") != std::string::npos;
    const bool isAbility = from->find("[from] ability: ") != std::string::npos;
    if (!isItem && !isAbility) return;
    const std::string named = util::toId(from->substr(from->find(':') + 1));
    // |-enditem|VICTIM|Leftovers|[silent]|[from] ability: Pickpocket|[of] VICTIM
    if (isAbility && named == "pickpocket" && msg.type == "-enditem") return;
    if (isAbility && named == "trace") return;  // [of] is the TRACED mon, not a holder
    if (isAbility && msg.type == "-item" && (named == "magician" || named == "pickpocket")) {
        // |-item|THIEF|Lum Berry|[from] ability: Magician|[of] VICTIM, and no
        // |-enditem| for the victim.
        if (ObservedPokemon* thief = isOpponent(args[0]) ? findOpponent(args[0]) : nullptr) {
            thief->noteAbility(named);
        }
        const std::string* victim = ofTag(args);
        if (victim && isOpponent(victim->substr(5))) {
            if (ObservedPokemon* mon = findOpponent(victim->substr(5))) {
                mon->noteItemConsumed(util::toId(args[1]));
            }
        }
        return;
    }
    // Who holds it: "[of] p2a: X" when present (Rocky Helmet / Rough Skin /
    // Static chip our mon and name the holder there; Drought's -weather has
    // no ident of its own), else the line's ident. On -heal and -immune the
    // [of] is the mon whose move was absorbed (Water Absorb) — the holder is
    // the line's own ident there.
    const std::string* of = ofTag(args);
    const bool ofIsSource = msg.type == "-heal" || msg.type == "-immune";
    std::string holder;
    if (of && !ofIsSource) {
        holder = of->substr(5);
    } else if (!args.empty() && args[0].size() > 2 && args[0][0] == 'p' && args[0][2] == 'a') {
        holder = args[0];
    } else if (of) {
        holder = of->substr(5);
    }
    if (holder.empty() || !isOpponent(holder)) return;
    ObservedPokemon* mon = findOpponent(holder);
    if (!mon) return;
    if (isAbility) {
        // Transformed: the sourced ability is the copied one (S8). Imposter
        // itself is announced on the |-transform| line and IS Ditto's own.
        if (mon->transformedInto.empty() || named == "imposter") mon->noteAbility(named);
    } else if (msg.type != "-enditem" && !(mon->item.empty() && mon->lastItem == named)) {
        // (An eaten Sitrus Berry still sources its |-heal|: it is not back.)
        noteItem(*mon, named);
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

int BattleState::ourTimesAttacked(const std::string& ident) const {
    const auto it = ourTimesAttacked_.find(nicknameOf(ident));
    return it == ourTimesAttacked_.end() ? 0 : it->second;
}

bool BattleState::isOpponent(const std::string& identArg) const {
    if (ourSide_.empty() || identArg.size() < 2 || identArg[0] != 'p') return false;
    return identArg.substr(0, 2) != ourSide_;
}

ObservedPokemon* BattleState::upsertOpponent(const std::string& identArg,
                                             const std::string& details) {
    const std::string nickname = nicknameOf(identArg);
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

bool BattleState::ourSwordShieldFired(const std::string& ident) const {
    const std::string nick = nicknameOf(ident);
    return std::find(ourSwordShieldFired_.begin(), ourSwordShieldFired_.end(), nick) !=
           ourSwordShieldFired_.end();
}

ObservedPokemon* BattleState::findOpponent(const std::string& identArg) {
    if (activeIsDisguised_ && identArg.size() > 2 && identArg[2] == 'a') {
        return opponentActiveMutable();
    }
    auto it = byNickname_.find(nicknameOf(identArg));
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

void BattleState::setBoost(const std::string& identArg, const std::string& stat, int value) {
    Boosts& b = isOpponent(identArg) ? oppBoosts_ : ourBoosts_;
    int* target = stat == "atk"   ? &b.atk
                  : stat == "def" ? &b.def
                  : stat == "spa" ? &b.spa
                  : stat == "spd" ? &b.spd
                  : stat == "spe" ? &b.spe
                                  : nullptr;
    if (!target) return;
    *target = std::clamp(value, -6, 6);
}

void BattleState::applySideCondition(const std::string& sideArg, const std::string& what,
                                     bool start) {
    // sideArg is "p1: username"; what is "move: Stealth Rock" or "Reflect".
    if (ourSide_.empty() || sideArg.size() < 2) return;
    SideConditions& side = (sideArg.substr(0, 2) == ourSide_) ? ourConditions_ : oppConditions_;

    std::string name = what;
    if (size_t colon = name.find(": "); colon != std::string::npos) {
        name = name.substr(colon + 2);
    }
    const std::string id = util::toId(name);
    const bool ours = &side == &ourConditions_;

    // Screen duration: 5, or 8 when the setter (that side's active) holds
    // Light Clay — ours from the stored request, theirs only when revealed
    // (an unrevealed one is read retroactively when the screen outlives 5).
    const auto screenTurns = [&]() {
        if (!start) return 0;
        bool clay = false;
        if (ours) {
            if (latestRequest_) {
                for (const auto& slot : latestRequest_->team) {
                    if (slot.active) clay = slot.item == "lightclay";
                }
            }
        } else if (const ObservedPokemon* them = opponentActive()) {
            clay = them->item == "lightclay";
        }
        return clay ? 8 : 5;
    };

    if (id == "reflect") {
        side.reflect = start;
        side.reflectTurns = screenTurns();
    } else if (id == "lightscreen") {
        side.lightScreen = start;
        side.lightScreenTurns = screenTurns();
    } else if (id == "auroraveil") {
        side.auroraVeil = start;
        side.auroraVeilTurns = screenTurns();
    } else if (id == "stealthrock")
        side.stealthRock = start;
    else if (id == "stickyweb")
        side.stickyWeb = start;
    else if (id == "tailwind") {
        side.tailwind = start;
        side.tailwindTurns = start ? 4 : 0;
    } else if (id == "safeguard") {
        side.safeguard = start;
        side.safeguardTurns = start ? 5 : 0;
    } else if (id == "mist") {
        side.mist = start;
        side.mistTurns = start ? 5 : 0;
    } else if (id == "spikes")
        side.spikes = start ? std::min(side.spikes + 1, 3) : 0;
    else if (id == "toxicspikes")
        side.toxicSpikes = start ? std::min(side.toxicSpikes + 1, 2) : 0;
}

void BattleState::tickTimers() {
    // A timed condition still flagged when its count runs out was set with
    // the long duration (Light Clay / weather rock / Terrain Extender: 8)
    // we could not see at the time — `extended` is what is left of 8.
    const auto tick = [](bool up, int& turns, int extended) {
        if (!up) {
            turns = 0;
            return;
        }
        if (turns > 0 && --turns == 0) turns = extended;
    };
    for (SideConditions* side : {&ourConditions_, &oppConditions_}) {
        tick(side->reflect, side->reflectTurns, 3);
        tick(side->lightScreen, side->lightScreenTurns, 3);
        tick(side->auroraVeil, side->auroraVeilTurns, 3);
        tick(side->tailwind, side->tailwindTurns, 0);
        tick(side->safeguard, side->safeguardTurns, 0);
        tick(side->mist, side->mistTurns, 0);
    }
    tick(!weather_.empty(), weatherTurns_, 3);
    tick(!terrain_.empty(), terrainTurns_, 3);
    tick(trickRoom_, trickRoomTurns_, 0);
    const auto tickMon = [](MonTimers& t) {
        t.tauntTurns = std::max(0, t.tauntTurns - 1);
        t.encoreTurns = std::max(0, t.encoreTurns - 1);
        t.yawnTurns = std::max(0, t.yawnTurns - 1);
        t.healBlockTurns = std::max(0, t.healBlockTurns - 1);
        t.throatChopTurns = std::max(0, t.throatChopTurns - 1);
        t.magnetRiseTurns = std::max(0, t.magnetRiseTurns - 1);
        if (t.trapDivisor > 0 && t.trapTurns > 1) --t.trapTurns;  // 5 or 6: |-end| says when
        if (t.disabledTurns > 0 && --t.disabledTurns == 0) t.disabledMove.clear();
    };
    tickMon(ourTimers_);
    if (ObservedPokemon* them = opponentActiveMutable()) tickMon(them->timers);
}

MonTimers* BattleState::timersFor(const std::string& identArg) {
    if (identArg.size() < 2 || identArg[0] != 'p') return nullptr;
    if (!isOpponent(identArg)) return ourSide_.empty() ? nullptr : &ourTimers_;
    ObservedPokemon* mon = findOpponent(identArg);
    return mon ? &mon->timers : nullptr;
}

SleepTimer* BattleState::sleepFor(const std::string& identArg) {
    if (identArg.size() < 2 || identArg[0] != 'p') return nullptr;
    if (!isOpponent(identArg)) return ourSide_.empty() ? nullptr : &ourSleep_[nicknameOf(identArg)];
    ObservedPokemon* mon = findOpponent(identArg);
    return mon ? &mon->sleep : nullptr;
}

SleepTimer BattleState::ourSleep(const std::string& ident) const {
    auto it = ourSleep_.find(nicknameOf(ident));
    return it == ourSleep_.end() ? SleepTimer{} : it->second;
}

void BattleState::setRequest(const Request& req) {
    latestRequest_ = req;
    for (const auto& slot : req.team) {
        if (!slot.active) continue;
        auto& ledger = ourPp_[nicknameOf(slot.ident)];
        for (const auto& option : req.moves) ledger[option.id] = option.pp;
    }
    beliefs_.get().onRequest(*this);
}

int BattleState::ourKnownPp(const std::string& ident, const std::string& moveId) const {
    auto mon = ourPp_.find(nicknameOf(ident));
    if (mon == ourPp_.end()) return -1;
    auto pp = mon->second.find(moveId);
    return pp == mon->second.end() ? -1 : pp->second;
}

void BattleState::observeTimers(const protocol::Message& msg) {
    const auto& args = msg.args;
    if (args.empty()) return;
    const bool opponentSide = isOpponent(args[0]);
    const std::string* from = protocol::fromTag(args, 1);
    // An Outrage-class click locks its user once it hits the target (or its
    // Substitute). A miss, an immunity or a Protect leaves the user free.
    if (args[0].size() > 2 && args[0][2] == 'a') {
        const std::string what = args.size() > 1 ? util::toId(args[1]) : "";
        const bool onSub = (msg.type == "-activate" || msg.type == "-end") &&
                           what.find("substitute") != std::string::npos;
        const bool hit = (msg.type == "-damage" && !from) || onSub;
        const bool blocked = msg.type == "-immune" ||
                             (msg.type == "-activate" && isStallMove(stripMove(what)));
        ObservedPokemon* them = opponentActiveMutable();
        MonTimers* attacker = opponentSide ? &ourTimers_ : them ? &them->timers : nullptr;
        if (attacker && hit && !attacker->lockPending.empty()) {
            attacker->lockedMove = attacker->lockPending;
            attacker->lockPending.clear();
        } else if (attacker && blocked) {
            attacker->lockedMove.clear();
            attacker->lockPending.clear();
        } else if (msg.type == "-miss") {  // |-miss|USER|TARGET
            if (MonTimers* t = timersFor(args[0])) {
                t->lockedMove.clear();
                t->lockPending.clear();
            }
        }
    }
    // Whoever leaves lets go of the mon it was holding.
    if (msg.type == "switch" || msg.type == "drag" || msg.type == "faint") {
        ObservedPokemon* them = opponentActiveMutable();
        MonTimers* held = opponentSide ? &ourTimers_ : them ? &them->timers : nullptr;
        if (held && !held->trapSelf) held->trapTurns = held->trapDivisor = 0;
        return;
    }
    if (msg.type == "-activate" && args.size() > 1) {
        const std::string what = util::toId(args[1]);
        static const char* const kBinds[] = {"magmastorm", "whirlpool", "firespin",
                                             "sandtomb",   "infestation", "bind",
                                             "wrap",       "clamp",     "snaptrap",
                                             "thundercage"};
        const bool binds = std::any_of(std::begin(kBinds), std::end(kBinds), [&](const char* id) {
            return stripMove(what) == id;
        });
        MonTimers* t = binds || what == "trapped" ? timersFor(args[0]) : nullptr;
        if (t) {
            t->trapTurns = binds ? 5 : 99;
            t->trapDivisor = binds ? 8 : 0;
            return;
        }
    }
    if ((msg.type == "-start" || msg.type == "-end") && args.size() > 1) {
        MonTimers* t = timersFor(args[0]);
        if (!t) return;
        if (msg.type == "-end" && t->trapDivisor > 0 &&
            std::find(args.begin(), args.end(), "[partiallytrapped]") != args.end()) {
            t->trapTurns = t->trapDivisor = 0;
            return;
        }
        if (msg.type == "-start" && util::toId(args[1]) == "movenoretreat") {
            t->trapTurns = 99;
            t->trapDivisor = 0;
            t->trapSelf = true;
            return;
        }
        const bool start = msg.type == "-start";
        const std::string what = util::toId(args[1]);  // "movetaunt", "encore", ...
        const bool moved = opponentSide ? oppMovedThisTurn_ : ourMovedThisTurn_;
        const bool entered = opponentSide ? oppSwitchedThisTurn_ : ourSwitchedThisTurn_;
        if (what == "movetaunt") {
            // Server: 3, +1 when the target has already moved this turn (that
            // turn costs it nothing), unless it only just switched in.
            t->tauntTurns = start ? (moved && !entered ? 4 : 3) : 0;
        } else if (what == "encore") {
            t->encoreTurns = start ? (moved ? 4 : 3) : 0;  // same +1 rule
        } else if (what == "movehealblock" || what == "healblock") {
            t->healBlockTurns = start ? 2 : 0;
        } else if (what == "throatchop" || what == "movethroatchop") {
            t->throatChopTurns = start ? 2 : 0;
        } else if (what == "moveyawn") {
            t->yawnTurns = start ? 2 : 0;
        } else if (what == "saltcure") {
            t->saltCure = start;
        } else if (what == "abilityflashfire") {
            t->flashFire = start;
        } else if (what.rfind("protosynthesis", 0) == 0 || what.rfind("quarkdrive", 0) == 0) {
            // |-start|X|protosynthesisspe, |-end|X|Protosynthesis
            static const char* const kStats[] = {"atk", "def", "spa", "spd", "spe"};
            const std::string stat = what.substr(what[0] == 'p' ? 14 : 10);
            t->paradoxStat = 0;
            for (int i = 0; start && i < 5; ++i) {
                if (stat == kStats[i]) t->paradoxStat = i + 1;
            }
        } else if (what == "charge") {
            t->charged = start;
        } else if (what == "magnetrise") {
            t->magnetRiseTurns = start ? 5 : 0;
        } else if (what == "disable") {
            // Server: 5, one less when this turn already counts against it.
            t->disabledMove = start && args.size() > 2 ? util::toId(args[2]) : "";
            t->disabledTurns = !start ? 0 : (from || !moved) ? 4 : 5;
        } else if (what == "confusion") {
            t->confusionAttempts = 0;
            t->lockedMove.clear();  // fatigue ends an Outrage
        }
        return;
    }
    if (msg.type == "-activate" && args.size() > 1 && util::toId(args[1]) == "confusion") {
        if (MonTimers* t = timersFor(args[0])) ++t->confusionAttempts;
        return;
    }
    if (msg.type == "-status" && args.size() > 1) {
        if (args[1] == "slp") {
            if (SleepTimer* s = sleepFor(args[0])) {
                s->rest = from && from->find("Rest") != std::string::npos;
                s->failed = 0;
            }
        } else if (args[1] == "tox") {
            if (MonTimers* t = timersFor(args[0])) t->toxTicks = 0;
        }
        return;
    }
    if (msg.type == "-curestatus") {
        if (SleepTimer* s = sleepFor(args[0])) *s = SleepTimer{};
        if (MonTimers* t = timersFor(args[0])) t->toxTicks = 0;
        return;
    }
    // Toxic residual: |-damage|X|70/100 tox|[from] psn, or the Poison Heal
    // |-heal| that replaces it (the server's stage still advances).
    if ((msg.type == "-damage" || msg.type == "-heal") && args.size() > 2 &&
        statusFromCondition(args[1]) == "tox") {
        const bool residual = args[2].find("[from] psn") != std::string::npos ||
                              args[2].find("[from] tox") != std::string::npos ||
                              args[2].find("Poison Heal") != std::string::npos;
        if (residual) {
            if (MonTimers* t = timersFor(args[0])) ++t->toxTicks;
        }
        return;
    }
    if (msg.type == "-mustrecharge") {
        if (MonTimers* t = timersFor(args[0])) t->mustRecharge = true;
        return;
    }
    if (msg.type == "move") {
        if (MonTimers* t = timersFor(args[0])) {
            t->cantLastTurn = false;
            t->mustRecharge = false;
            t->destinyBond = t->glaiveRush = false;
            const std::string* moveFrom = protocol::fromTag(args, 2);
            if (moveFrom && moveFrom->find("ability:") != std::string::npos) return;
            const std::string id = args.size() > 1 ? util::toId(args[1]) : "";
            const bool rampage = id == "outrage" || id == "petaldance" || id == "ragingfury" ||
                                 id == "thrash";
            t->lockPending = rampage ? id : "";
            if (!rampage || t->lockedMove != id) t->lockedMove.clear();
            t->stallBefore = isStallMove(id) ? t->protectCount : 0;
            t->protectCount = 0;  // |-singleturn| restores it
        }
        return;
    }
    if (msg.type == "-singlemove" && args.size() > 1) {
        const std::string what = util::toId(args[1]);
        if (MonTimers* t = timersFor(args[0])) {
            if (what == "destinybond") t->destinyBond = true;
            if (what == "glaiverush") t->glaiveRush = true;
        }
        return;
    }
    if (msg.type == "-formechange" && args.size() > 1) {
        if (MonTimers* t = timersFor(args[0])) t->forme = args[1];
        return;
    }
    if (msg.type == "-singleturn" && args.size() > 1) {
        const bool stall = isStallMove(stripMove(util::toId(args[1])));
        if (MonTimers* t = stall ? timersFor(args[0]) : nullptr) {
            t->protectCount = t->stallBefore + 1;
        }
        return;
    }
    if (msg.type == "cant" && args.size() > 1) {
        if (MonTimers* t = timersFor(args[0])) {
            t->cantLastTurn = true;
            t->destinyBond = t->glaiveRush = false;
            t->protectCount = 0;
            t->lockedMove.clear();
            if (args[1] == "recharge") t->mustRecharge = false;
        }
        if (args[1] == "slp") {
            if (SleepTimer* s = sleepFor(args[0])) ++s->failed;
        }
    }
}

}  // namespace battle
