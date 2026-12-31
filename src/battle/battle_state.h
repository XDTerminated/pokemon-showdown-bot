#pragma once

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "battle/request.h"
#include "protocol/message.h"

namespace data {
class Dex;
}

namespace battle {

class BeliefTracker;

// Value-semantics holder of the belief tracker (deep copy: the manager's
// per-decision snapshot must not share beliefs with the live state). Defined
// in belief_tracker.cpp, which is where BeliefTracker is complete.
class BeliefTrackerBox {
public:
    BeliefTrackerBox();
    ~BeliefTrackerBox();
    BeliefTrackerBox(const BeliefTrackerBox&);
    BeliefTrackerBox& operator=(const BeliefTrackerBox&);
    BeliefTrackerBox(BeliefTrackerBox&&) noexcept;
    BeliefTrackerBox& operator=(BeliefTrackerBox&&) noexcept;
    BeliefTracker& get() { return *p_; }
    const BeliefTracker& get() const { return *p_; }

private:
    std::unique_ptr<BeliefTracker> p_;
};

// Turn-counted volatiles of a mon ON THE FIELD, as the log exposes them
// (Step 3 / S18). Each countdown is the server's remaining duration as of the
// current |turn| (set from the server's rule at |-start|, decremented on every
// |turn|, ended by |-end|), so the root import can hand the sim a real
// countdown instead of "0 = unknown". Cleared when the mon leaves the field.
struct MonTimers {
    int tauntTurns = 0;   // Taunt: 3 (+1 when the target had already moved)
    int encoreTurns = 0;  // Encore: 3 (+1 likewise)
    int healBlockTurns = 0;   // Psychic Noise: 2
    int throatChopTurns = 0;  // Throat Chop: 2
    // Outrage-class lock: the move it must repeat, "" = free. `lockPending`
    // is the click whose hit has not been seen yet (a miss sets no lock).
    std::string lockedMove;
    std::string lockPending;
    // Successful Protect-class clicks in a row: the next one is 1/3^n. A
    // failure or any other turn starts over. `stallBefore` is the chain the
    // standing click extends once its |-singleturn| proves it worked.
    int protectCount = 0;
    int stallBefore = 0;
    int yawnTurns = 0;    // Yawn: 2 -> falls asleep when it reaches 0
    // |-activate|X|confusion lines since it started (the server's 1-4
    // confused attempts count down per ATTEMPT, not per turn).
    int confusionAttempts = 0;
    // Toxic residual ticks served this stay (the next one is 6.25% x (n+1)).
    int toxTicks = 0;
    bool saltCure = false;      // |-start|X|Salt Cure until switch-out
    bool mustRecharge = false;  // |-mustrecharge|X: the next click is lost
    // The mon's most recent turn on the field ended in a |cant| (no move
    // executed): its Protect chain is broken, so lastMove is stale for the
    // sim (a Choice lock is NOT — the lock keys on the last executed move).
    bool cantLastTurn = false;
    bool destinyBond = false;  // up until it moves again
    bool glaiveRush = false;   // used Glaive Rush: 2x damage until it moves again
    bool flashFire = false;    // absorbed a Fire move
    int paradoxStat = 0;       // Protosynthesis / Quark Drive: 1-5 = atk..spe
    bool charged = false;      // Electromorphosis / Charge
    int magnetRiseTurns = 0;   // 5
    std::string disabledMove;  // Cursed Body / Disable
    int disabledTurns = 0;
    // Held in place: turns left (99 = until the trapper leaves), the share of
    // its HP lost per turn (0 = none) and whether it did it itself (No Retreat).
    int trapTurns = 0;
    int trapDivisor = 0;
    bool trapSelf = false;
    std::string forme;  // |-formechange|: Morpeko-Hangry, Cramorant-Gulping ...
    void leaveField() { *this = MonTimers{}; }
};

// Sleep bookkeeping that SURVIVES switches (the server keeps the counter on
// the status): whether the sleep came from Rest (exactly 2 failing turns)
// and how many |cant|X|slp turns have been served since it started.
struct SleepTimer {
    bool rest = false;
    int failed = 0;
};

// Everything we've observed about one of the OPPONENT's Pokémon.
// (Our own team comes fully-known from every |request| — see TeamSlot.)
struct ObservedPokemon {
    std::string species;                // from switch-in details, e.g. "Great Tusk"
    std::string details;                // "Great Tusk, L77"
    std::string condition = "100/100";  // server sends opponent HP in percent
    std::vector<std::string> moves;     // move ids revealed so far (max 4)
    // Times each revealed move has been CLICKED, parallel to `moves`. Only
    // self-initiated clicks count: a [from]-tagged line (Sleep Talk's callee,
    // an Outrage/Petal Dance continuation, Magic Bounce) spends no PP of its
    // own, and Struggle is never a real move. Measured over 2000 replays,
    // attacks essentially never run dry (Sucker Punch 5 times in 2000 games) -
    // what does is RECOVERY: Roost 30, Recover 28, Rest 8, Moonlight 8,
    // Soft-Boiled 5. A wall out of Roost stops being unbreakable.
    std::vector<int> moveUses;
    // Of those clicks, how many were made while OUR active had announced
    // Pressure (parallel to `moves`). Pressure charges a second PP for every
    // move aimed at us or our side (attacks, hazards, weather) but not for
    // self/ally-targeted ones (Roost, Swords Dance) — the target decides, so
    // the split is resolved where the dex is available (ppExhausted).
    std::vector<int> moveUsesPressured;
    std::string ability;  // its own (generated) ability id, "" until revealed
    // Trace: the ability it copied and really has until it leaves the field.
    // `ability` stays "trace", which is what set inference needs.
    std::string tracedAbility;
    // Evidence that it has ability `id`. While a traced one is in force that
    // evidence is about the copy, never about the generated set.
    void noteAbility(const std::string& id) {
        if (!tracedAbility.empty()) return;
        // A transformed Ditto shows its copy's abilities, never its own.
        if (!transformedInto.empty() && id != "imposter") return;
        // Calyrex announces "As One", then Unnerve and its Neigh by name; the
        // generated ability is the rider form's As One.
        if (ability.rfind("asone", 0) == 0) return;
        ability = id != "asone"                                ? id
                  : species.find("Shadow") != std::string::npos ? "asonespectrier"
                                                               : "asoneglastrier";
    }
    const std::string& liveAbility() const {
        return tracedAbility.empty() ? ability : tracedAbility;
    }
    // |-ability|...|Intrepid Sword / Dauntless Shield|boost has been seen:
    // the once-per-battle +1 is spent (the sim must not re-fire it).
    bool swordShieldFired = false;
    // The item it HOLDS right now (id, "" until revealed / after consumption).
    // After a Trick/Switcheroo this is whatever it received from us.
    std::string item;
    // The item it was GENERATED with: the first item evidence that did not
    // come from a Trick/Switcheroo (a reveal, a consumption, a Knock Off), or
    // the item that appeared on OUR slot via Trick (that one was theirs). Set
    // inference must filter roles on THIS field -- `item` is the live held
    // item, which after a Trick is OUR item and rules out every real role.
    // "" = never learned.
    std::string originalItem;
    // A Trick/Switcheroo has swapped this mon's item: later item evidence is
    // about the swapped-in item and must not be read as the generated one.
    bool itemSwapped = false;
    std::string lastItem;  // item id that was consumed/knocked off

    // The item `id` left this mon (eaten, knocked off, popped): the ONE
    // mutation |-enditem|, an Eject Button/Pack switch and a "[consumed]"
    // reveal all perform. A tricked-in item never becomes set evidence.
    void noteItemConsumed(const std::string& id) {
        lastItem = id;
        if (!itemSwapped && originalItem.empty()) originalItem = id;
        item.clear();
    }
    std::string status;    // "par", "brn", ... "" if healthy
    std::string teraType;  // set once it terastallizes
    bool active = false;
    bool fainted = false;
    std::string lastMove;  // last move id used (choice-lock tracking)
    // Its item arrived (Trick) after lastMove: a Choice item locks nothing yet.
    bool itemNewSinceMove = false;
    // Clicked two different moves in one stay: its own item is no Choice item.
    bool noChoiceItem = false;
    // Transform (Impostor Ditto): the species OF OURS it copied and the level
    // that species' stats should be computed at (our mon's level — Transform
    // copies the target's actual stats). Empty = not transformed; cleared on
    // switch-out. Audit: unmodeled Transform cost 2 of 8 worst losses in one
    // session — the search kept reading 0.77 into a scarf Ditto wielding our
    // own boosted attacker.
    std::string transformedInto;
    int transformedLevel = 0;
    bool enteredWithHazards = false;  // switched in while our hazards were up
    // Stealth Rock was up on that entry (S13): Spikes-only hazards say nothing
    // about an ungrounded arrival (Flying / Levitate / Air Balloon), SR chips
    // everything that is not Boots / Magic Guard.
    bool enteredWithStealthRock = false;
    // Booster Energy popped during the CURRENT stay (S6): the Protosynthesis /
    // Quark Drive boost lasts until it leaves; a later re-entry has no booster.
    bool boosterPoppedThisStay = false;
    bool tookEntryHazardDamage = false;  // ever chipped by SR/Spikes (rules out Boots)
    bool substitute = false;             // behind a Substitute right now
    bool leechSeed = false;
    bool confused = false;
    bool encored = false;  // locked into lastMove by Encore
    // Times a move damaged this mon (|-damage| with no [from] tag): Rage
    // Fist's power. Survives switches (it is per battle on the server).
    int timesAttacked = 0;
    // |-start|...|typechange|<Type(s)>: the server-stated live typing
    // (Protean/Libero burn, Soak, a transformed mon's copy, ...) that
    // overrides the species types until switch-out. The arg is slash-joined
    // ("Ice", "Water/Flying"); empty = no override.
    std::vector<std::string> typesOverride;
    // Turn-counted volatiles of the current stay and the sleep counter.
    MonTimers timers;
    SleepTimer sleep;
    // Moves the server PROVED out of PP (|cant|X|nopp|Move): ppExhausted
    // filters them regardless of the click ledger.
    std::vector<std::string> ppOut;

    // 0..100, parsed from condition ("62/100 par" -> 62).
    int hpPercent() const;

    int level() const { return levelFromDetails(details); }
};

// Stat stages, -6..+6.
struct Boosts {
    int atk = 0, def = 0, spa = 0, spd = 0, spe = 0;
    void reset() { *this = Boosts{}; }
};

// One opponent decision, logged raw (dex-free) for live per-opponent
// profiling: the agent derives pivot/setup/status tendencies from this and
// the policy prior reweights toward how THIS opponent actually plays.
struct OppActionRecord {
    int turn = 0;                // battle turn the action happened on
    bool isSwitch = false;       // |switch| (voluntary or post-faint); else |move|
    std::string moveId;          // move id for moves, "" for switches
    bool afterOwnFaint = false;  // switch replaced their FAINTED active: forced
                                 // by the rules, not a read — not a pivot
    // Decision context, still dex-free: the two actives at record time. For a
    // switch this is the OUTGOING mon (the one that decided to leave); empty
    // when unknown (their lead before ours resolved, post-faint replacements
    // where nobody is active). The agent conditions its threat-pivot rate on
    // these ("do THEY stay when type-threatened?").
    std::string ourActiveSpecies;
    std::string theirActiveSpecies;
    // Not a decision: a Sleep Talk callee, a locked Outrage continuation, or a
    // Struggle — the mon stayed on the field (the stay-streak counts it) but
    // nobody CHOSE anything (the tendency rates must skip it; Rest-Talk was
    // doubling their decision denominator and halving pivotRate).
    bool called = false;
};

// Per-side field conditions that affect damage/switching.
struct SideConditions {
    bool reflect = false, lightScreen = false, auroraVeil = false;
    bool stealthRock = false, stickyWeb = false, tailwind = false;
    int spikes = 0, toxicSpikes = 0;
    bool safeguard = false, mist = false;
    // Remaining turns of each timed condition as of the current |turn| (the
    // server's duration at |-sidestart| — screens 5, Light Clay 8, Tailwind 4,
    // Safeguard / Mist 5 — minus the |turn| lines since; a screen that
    // outlives its 5 is retroactively a Light Clay one). 0 with the flag set =
    // unknown remaining (the sim then never expires it).
    int reflectTurns = 0, lightScreenTurns = 0, auroraVeilTurns = 0;
    int tailwindTurns = 0, safeguardTurns = 0, mistTurns = 0;
};

// Tracks one battle room's observable state from protocol events: the
// opponent's revealed team and per-mon evidence, both sides' boosts,
// volatiles, side conditions, weather/terrain/Trick Room, and our own
// last-move verdicts. Our full side comes from every |request| (see TeamSlot).
class BattleState {
public:
    // Feed every message for this battle room through here.
    void observe(const protocol::Message& msg, const std::string& ourUserId);
    // Back to a never-seen-anything state. A reconnect re-join replays the
    // whole battle log after a second |init|; observing it on top of the live
    // state doubled every counter (PP clicks, spikes layers, action log).
    void reset();

    // The live belief state (Step 7): one OpponentBelief per opponent mon,
    // parallel to opponentTeam(), fed by observe() from the same lines.
    // Inert until a dex is attached (setDex): tests and offline tools that
    // never attach one see exactly the pre-Step-7 state. The pointer
    // survives reset() (a reconnect replays the log into a fresh state).
    void setDex(const data::Dex* dex);
    // The set data, for telling an Illusion from the teammate it copies: a move
    // outside a species' whole pool gives the Zoroark away. Survives reset().
    void setSetData(const data::Dex* dex) { setData_ = dex; }
    const BeliefTracker& beliefs() const { return beliefs_.get(); }

    const std::string& ourSide() const { return ourSide_; }  // "p1"/"p2", "" if unknown

    // Opponent mons in reveal order; the active one, or nullptr if none yet.
    const std::vector<ObservedPokemon>& opponentTeam() const { return opponents_; }
    const ObservedPokemon* opponentActive() const;

    const Boosts& ourBoosts() const { return ourBoosts_; }
    const Boosts& opponentBoosts() const { return oppBoosts_; }
    // Current battle turn number (from |turn|N; 0 before the first turn).
    int turn() const { return turn_; }
    // Turns our active has been on the field (1 = its first turn out;
    // Fake Out / First Impression only work then).
    int ourActiveTurnsOnField() const { return ourTurnsOnField_; }
    // Our own last used move id (consecutive Protect/Wish fail otherwise).
    const std::string& ourLastMove() const { return ourLastMove_; }
    // Our active's announced ability id ("pressure"), "" until announced.
    const std::string& ourActiveAbility() const { return ourActiveAbility_; }
    // OUR mon (request ident "p1: Zacian") has already had its Intrepid
    // Sword / Dauntless Shield announced this battle: the +1 is spent.
    bool ourSwordShieldFired(const std::string& ident) const;
    // ourLastMove() produced |-fail| (on our mon) or |-immune| (on theirs):
    // the click provably did nothing — instant no-progress evidence for the
    // agent, cleared by our next move/switch.
    bool ourLastMoveFailed() const { return ourLastMoveFailed_; }
    // The verdict above came from |-immune| on their mon. Immunity is a
    // property of the TARGET (its typing or its ability), never of the move:
    // callers keeping failed-move evidence must key it per target species, or
    // two mispredicted Earthquakes into Flying switch-ins kill Earthquake for
    // the whole battle — including against the grounded mon it OHKOs.
    bool ourLastMoveImmune() const { return ourLastMoveImmune_; }
    // Species of THEIR mon the standing fail/immune verdict was recorded
    // AGAINST, captured when the verdict landed. Reading their active at our
    // NEXT request instead charged the verdict to whatever pivoted in between
    // (U-turn, Eject Button, post-faint replacement) — including the grounded
    // mon the immune move OHKOs. Empty when no verdict is standing.
    const std::string& ourLastMoveFailTarget() const { return ourLastMoveFailTarget_; }
    bool ourSubstitute() const { return ourSubstitute_; }
    bool ourLeechSeed() const { return ourLeechSeed_; }
    bool ourConfused() const { return ourConfused_; }
    bool ourEncored() const { return ourEncored_; }
    // Our active's live typing from a |-start|...|typechange| line (Protean /
    // Libero, Soak, Reflect Type): the request never states types. Empty when
    // no change is standing; cleared when our active leaves the field.
    const std::vector<std::string>& ourTypesOverride() const { return ourTypesOverride_; }
    // Turns until OUR Future Sight / Wish click is legal again (re-clicking
    // while one is pending -fails; observed: Future Sight twice in a row).
    // Set on our |move|, decremented on each |turn|.
    int ourFutureSightPending() const { return ourFutureSightPending_; }
    // Who used the pending one, and theirs: turns left, index in
    // opponentTeam() (-1 = none) and the move id.
    const std::string& ourFutureSightUser() const { return ourFutureSightUser_; }
    const std::string& ourFutureSightMove() const { return ourFutureSightMove_; }
    int theirFutureSightPending() const { return theirFutureSightPending_; }
    int theirFutureSightBy() const { return theirFutureSightBy_; }
    const std::string& theirFutureSightMove() const { return theirFutureSightMove_; }
    int ourWishPending() const { return ourWishPending_; }
    // Nickname of the mon whose Wish is pending: it heals half ITS max HP.
    const std::string& ourWisher() const { return ourWisher_; }
    // Our tera is spent. Requests only say so on a normal move choice, and a
    // terastallized mon loses the flag when it faints.
    bool ourTeraUsed() const { return ourTeraUsed_; }
    // A Healing Wish waits for the first mon in that needs it.
    bool ourHealingWish() const { return ourHealingWish_; }
    bool theirHealingWish() const { return theirHealingWish_; }
    // Our active popped Booster Energy during this stay: the boost is still up.
    bool ourBoosterPopped() const { return ourBoosterPopped_; }
    // A Trick handed our active its item after its last move.
    bool ourItemNewSinceMove() const { return ourItemNewSinceMove_; }
    // Our active's turn-counted volatiles (Taunt / Encore / Yawn countdowns,
    // confusion attempts, toxic ticks, Salt Cure, recharge, |cant| last turn).
    const MonTimers& ourTimers() const { return ourTimers_; }
    // Sleep counter of OUR mon (request ident "p1: Nick"), persisting across
    // its switches like the server's status counter does.
    SleepTimer ourSleep(const std::string& ident) const;
    // The latest |request| the manager handed in (setRequest), or nullptr:
    // our exact side — items, PP, stats — for the root import and for the
    // Light Clay read at our own |-sidestart|.
    const Request* latestRequest() const { return latestRequest_ ? &*latestRequest_ : nullptr; }
    void setRequest(const Request& req);
    // PP of OUR mon's move as last reported by a request while it was active
    // (the request only carries the ACTIVE slot's PP; a benched mon keeps the
    // last count it was seen with). -1 = never reported.
    int ourKnownPp(const std::string& ident, const std::string& moveId) const;
    // Our Ditto's Transform: the species it copied (empty = not transformed)
    // and that mon's level — Transform copies the target's actual stats, so
    // the copy is priced at the TARGET's level, not Ditto's (S7). Cleared
    // when our active leaves the field.
    const std::string& ourTransformedInto() const { return ourTransformedInto_; }
    int ourTransformedLevel() const { return ourTransformedLevel_; }
    // Remaining turns of weather / terrain / Trick Room as of the current
    // |turn| (5 at start, 8 for a rock / Terrain Extender read retroactively
    // when it outlives 5). 0 = unknown (never expires in the sim); Trick Room
    // reports at least 1 while it is up, since the sim keys "up" on > 0.
    int weatherTurns() const { return weatherTurns_; }
    int terrainTurns() const { return terrainTurns_; }
    int trickRoomTurns() const { return trickRoom_ ? std::max(1, trickRoomTurns_) : 0; }
    // Times OUR mon (request ident nickname) was damaged by a move this
    // battle — Rage Fist's counter, per mon, surviving switches.
    int ourTimesAttacked(const std::string& ident) const;

    // Every opponent action in order: |move| lines, |switch| lines, and the
    // non-decisions that still held the field (|drag| arrivals, |cant| turns,
    // called moves — `called`). Raw material for the agent's live opponent
    // profile and stay streak.
    const std::vector<OppActionRecord>& oppActionLog() const { return oppActions_; }

    // Manager-driven inference (e.g. Choice Scarf from turn order).
    ObservedPokemon* opponentActiveMutable();
    const SideConditions& ourConditions() const { return ourConditions_; }
    const SideConditions& opponentConditions() const { return oppConditions_; }
    const std::string& weather() const { return weather_; }  // "RainDance", "" for none
    const std::string& terrain() const { return terrain_; }  // "psychicterrain", ...
    // Trick Room is up (|-fieldstart|move: Trick Room ... |-fieldend|): turn
    // order is inverted, so nothing about speed can be read from it.
    bool trickRoom() const { return trickRoom_; }
    // Item evidence that is not a Trick/Switcheroo: live item, and the
    // generated item unless a swap already happened. Public so the manager's
    // Scarf inference writes through the same path as a logged reveal (S12).
    static void noteItem(ObservedPokemon& mon, const std::string& itemId);

private:
    bool isOpponent(const std::string& identArg) const;
    ObservedPokemon* upsertOpponent(const std::string& identArg, const std::string& details);
    ObservedPokemon* findOpponent(const std::string& identArg);
    void applyBoost(const std::string& identArg, const std::string& stat, int delta);
    void setBoost(const std::string& identArg, const std::string& stat, int value);
    void applySideCondition(const std::string& sideArg, const std::string& what, bool start);
    // "[from] item: X" / "[from] ability: X" (+ "[of] ident") on any line, and
    // the bare "ability: X" / "item: X" of |-activate|: credit the item or
    // ability to the opponent mon that owns it.
    void harvestSourceTags(const protocol::Message& msg);
    // Their |switch|/|drag| (Illusion-aware bookkeeping lives in handleReplace).
    // observe() dispatches to these by what the line is about.
    bool observeFieldLine(const protocol::Message& msg, const std::string& ourUserId);
    void observeActiveLine(const protocol::Message& msg);
    void observeOurSideLine(const protocol::Message& msg);
    void observeOpponentLine(const protocol::Message& msg);
    // observe() minus the belief tracker's before/after hooks.
    void observeLine(const protocol::Message& msg, const std::string& ourUserId);
    void handleOpponentSwitch(const protocol::Message& msg);
    // |replace|: Illusion broke -- the mon on the field was never the species
    // we had been recording under; move the evidence to the real one.
    void handleReplace(const std::vector<std::string>& args);
    // Their active just clicked `moveId`: unmask it if only a Zoroark could.
    void unmaskIllusion(const std::string& moveId);
    // The timer-bearing lines of either side (|-start|/|-end|/|-activate|
    // volatiles, |-status| sleep, tox residuals, |-mustrecharge|, |cant|).
    void observeTimers(const protocol::Message& msg);
    // Timers of the mon `identArg` names, whichever side; nullptr if unknown.
    MonTimers* timersFor(const std::string& identArg);
    SleepTimer* sleepFor(const std::string& identArg);
    // A |turn| passed: every remaining-turn counter loses one.
    void tickTimers();

    std::string ourSide_;
    std::vector<ObservedPokemon> opponents_;              // reveal order
    std::vector<OppActionRecord> oppActions_;             // their decisions in order
    std::unordered_map<std::string, size_t> byNickname_;  // ident nickname -> index

    Boosts ourBoosts_, oppBoosts_;  // active mons only
    SideConditions ourConditions_, oppConditions_;
    std::string weather_;
    std::string terrain_;
    bool trickRoom_ = false;
    int weatherTurns_ = 0, terrainTurns_ = 0, trickRoomTurns_ = 0;
    bool ourSubstitute_ = false, ourLeechSeed_ = false, ourConfused_ = false;
    bool ourEncored_ = false;
    std::vector<std::string> ourTypesOverride_;
    MonTimers ourTimers_;
    std::unordered_map<std::string, SleepTimer> ourSleep_;  // by nickname
    std::optional<Request> latestRequest_;
    // nickname -> move id -> pp, from requests while that mon was active.
    std::unordered_map<std::string, std::unordered_map<std::string, int>> ourPp_;
    std::string ourActiveNick_;
    std::string ourTransformedInto_;
    int ourTransformedLevel_ = 0;
    // Whether each side's active has already executed a |move| this turn /
    // entered this turn: decides Taunt's and Encore's 3-vs-4 duration.
    bool ourMovedThisTurn_ = false, oppMovedThisTurn_ = false;
    bool ourSwitchedThisTurn_ = false, oppSwitchedThisTurn_ = false;
    int ourTurnsOnField_ = 0;
    int turn_ = 0;
    // Before turn 1 or after |upkeep|: whatever starts now has not been
    // through a residual phase when the next |turn| arrives.
    bool betweenTurns_ = true;
    bool ourBoosterPopped_ = false;
    bool ourItemNewSinceMove_ = false;
    int ourFutureSightPending_ = 0;
    std::string ourFutureSightUser_, ourFutureSightMove_, theirFutureSightMove_;
    int theirFutureSightPending_ = 0;
    int theirFutureSightBy_ = -1;
    int ourWishPending_ = 0;
    std::string ourWisher_;
    bool ourTeraUsed_ = false;
    bool ourHealingWish_ = false;
    bool theirHealingWish_ = false;
    bool healingWishClick_ = false;  // the last |move| line was one
    // Our active's species/level (from our own |switch| details): the
    // -transform handler snapshots these into the transformed opponent.
    std::string ourActiveSpecies_;
    // Our active's ability as the server announced it (|-ability| on OUR
    // mon: Pressure/Intimidate/... announce on entry). Cleared on our switch.
    std::string ourActiveAbility_;
    // Nicknames of OUR mons whose Intrepid Sword / Dauntless Shield fired.
    std::vector<std::string> ourSwordShieldFired_;
    // nickname -> times damaged by a move (Rage Fist), our side.
    std::unordered_map<std::string, int> ourTimesAttacked_;
    int ourActiveLevel_ = 100;
    std::string ourLastMove_;
    bool ourLastMoveFailed_ = false;
    bool ourLastMoveImmune_ = false;
    std::string ourLastMoveFailTarget_;
    // The most recent |move| line belonged to US: a |-fail| on our mon is only
    // OUR click's verdict when our click was the last action. An opponent's
    // Growl into our Clear Body mon -fails on OUR slot too.
    bool lastMoveWasOurs_ = false;
    // Their lead |switch| is not a decision we can read (no team preview in
    // randbats): the offline extractor skips it, so the live log must too or
    // every profile carries a phantom pivot.
    bool oppLeadSwitchSeen_ = false;
    // The entry their latest |switch| landed on, as it was BEFORE that switch
    // (nullopt = the nickname had never been seen). If the arrival turns out
    // to be a disguised Zoroark (|replace|), the entry is put back to exactly
    // this and everything recorded since moves to the real mon.
    std::optional<ObservedPokemon> preSwitchSnapshot_;
    const data::Dex* setData_ = nullptr;
    // Unmasked before the server said so: its lines still carry the disguise's
    // name, and mean the mon on the field.
    bool activeIsDisguised_ = false;
    // Their next |switch| is rule-forced, not a read: an Eject Button / Eject
    // Pack popped (|-enditem| precedes the switch) or Emergency Exit / Wimp
    // Out fired. Cleared by |turn| and by any |move| of theirs.
    bool oppSwitchForced_ = false;
    BeliefTrackerBox beliefs_;
};

}  // namespace battle
