#pragma once

#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "protocol/message.h"

namespace battle {

// Everything we've observed about one of the OPPONENT's Pokémon.
// (Our own team comes fully-known from every |request| — see TeamSlot.)
struct ObservedPokemon {
    std::string species;                  // from switch-in details, e.g. "Great Tusk"
    std::string details;                  // "Great Tusk, L77"
    std::string condition = "100/100";    // server sends opponent HP in percent
    std::vector<std::string> moves;       // move ids revealed so far (max 4)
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
    std::string ability;                  // ability id, "" until revealed
    std::string item;                     // item id, "" until revealed
    std::string lastItem;                 // item id that was consumed/knocked off
    std::string status;                   // "par", "brn", ... "" if healthy
    std::string teraType;                 // set once it terastallizes
    bool active = false;
    bool fainted = false;
    std::string lastMove;                 // last move id used (choice-lock tracking)
    // Transform (Impostor Ditto): the species OF OURS it copied and the level
    // that species' stats should be computed at (our mon's level — Transform
    // copies the target's actual stats). Empty = not transformed; cleared on
    // switch-out. Audit: unmodeled Transform cost 2 of 8 worst losses in one
    // session — the search kept reading 0.77 into a scarf Ditto wielding our
    // own boosted attacker.
    std::string transformedInto;
    int transformedLevel = 0;
    bool enteredWithHazards = false;      // switched in while our hazards were up
    bool tookEntryHazardDamage = false;   // ever chipped by SR/Spikes (rules out Boots)
    bool substitute = false;              // behind a Substitute right now
    bool leechSeed = false;
    bool confused = false;
    bool encored = false;                 // locked into lastMove by Encore
    // |-start|...|typechange|<Type(s)>: the server-stated live typing
    // (Protean/Libero burn, Soak, a transformed mon's copy, ...) that
    // overrides the species types until switch-out. The arg is slash-joined
    // ("Ice", "Water/Flying"); empty = no override.
    std::vector<std::string> typesOverride;

    // 0..100, parsed from condition ("62/100 par" -> 62).
    int hpPercent() const;

    int level() const {  // from details "Great Tusk, L77"
        size_t pos = details.find(", L");
        return pos == std::string::npos ? 100 : std::atoi(details.c_str() + pos + 3);
    }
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
    int turn = 0;               // battle turn the action happened on
    bool isSwitch = false;      // |switch| (voluntary or post-faint); else |move|
    std::string moveId;         // move id for moves, "" for switches
    bool afterOwnFaint = false; // switch replaced their FAINTED active: forced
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
};

// Tracks one battle room's observable state from protocol events.
// V1 focuses on the opponent's side; boosts/hazards/weather come later.
class BattleState {
public:
    // Feed every message for this battle room through here.
    void observe(const protocol::Message& msg, const std::string& ourUserId);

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
    // Turns until OUR Future Sight / Wish click is legal again (re-clicking
    // while one is pending -fails; observed: Future Sight twice in a row).
    // Set on our |move|, decremented on each |turn|.
    int ourFutureSightPending() const { return ourFutureSightPending_; }
    int ourWishPending() const { return ourWishPending_; }

    // Every opponent decision in order: |move| lines and |switch| lines
    // (|drag| and |replace| are not decisions). Raw material for the agent's
    // live opponent profile.
    const std::vector<OppActionRecord>& oppActionLog() const { return oppActions_; }

    // Manager-driven inference (e.g. Choice Scarf from turn order).
    ObservedPokemon* opponentActiveMutable();
    const SideConditions& ourConditions() const { return ourConditions_; }
    const SideConditions& opponentConditions() const { return oppConditions_; }
    const std::string& weather() const { return weather_; }  // "RainDance", "" for none
    const std::string& terrain() const { return terrain_; }  // "psychicterrain", ...

private:
    bool isOpponent(const std::string& identArg) const;
    ObservedPokemon* upsertOpponent(const std::string& identArg, const std::string& details);
    ObservedPokemon* findOpponent(const std::string& identArg);
    void applyBoost(const std::string& identArg, const std::string& stat, int delta);
    void applySideCondition(const std::string& sideArg, const std::string& what, bool start);

    std::string ourSide_;
    std::vector<ObservedPokemon> opponents_;                // reveal order
    std::vector<OppActionRecord> oppActions_;               // their decisions in order
    std::unordered_map<std::string, size_t> byNickname_;    // ident nickname -> index

    Boosts ourBoosts_, oppBoosts_;                          // active mons only
    SideConditions ourConditions_, oppConditions_;
    std::string weather_;
    std::string terrain_;
    bool ourSubstitute_ = false, ourLeechSeed_ = false, ourConfused_ = false;
    bool ourEncored_ = false;
    int ourTurnsOnField_ = 0;
    int turn_ = 0;
    int ourFutureSightPending_ = 0;
    int ourWishPending_ = 0;
    // Our active's species/level (from our own |switch| details): the
    // -transform handler snapshots these into the transformed opponent.
    std::string ourActiveSpecies_;
    // Our active's ability as the server announced it (|-ability| on OUR
    // mon: Pressure/Intimidate/... announce on entry). Cleared on our switch.
    std::string ourActiveAbility_;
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
};

}  // namespace battle
