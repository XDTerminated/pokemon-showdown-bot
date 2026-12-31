// Feeds a scripted battle log through BattleState and checks what got tracked.
#include "battle/battle_state.h"

#include <cstdio>
#include <string>

#include "check.h"
#include "protocol/message.h"

int main() {
    const std::string frame =
        ">battle-gen9randombattle-1\n"
        "|player|p1|OurBot|169|\n"
        "|player|p2|Enemy|170|1200\n"
        "|switch|p1a: Us|Pikachu, L93|100/100\n"
        "|switch|p2a: Foe|Great Tusk, L77|100/100\n"
        "|move|p2a: Foe|Headlong Rush|p1a: Us\n"
        "|move|p2a: Foe|Headlong Rush|p1a: Us\n"
        "|-item|p2a: Foe|Booster Energy\n"
        "|-enditem|p2a: Foe|Booster Energy\n"
        "|-ability|p2a: Foe|Protosynthesis\n"
        "|-damage|p2a: Foe|62/100\n"
        "|-status|p2a: Foe|par\n"
        "|switch|p2a: Valiant|Iron Valiant, L77|100/100\n"
        "|move|p2a: Valiant|Moonblast|p1a: Us\n"
        "|-terastallize|p2a: Valiant|Steel\n"
        "|-start|p2a: Valiant|Substitute\n"
        "|-start|p1a: Us|move: Leech Seed\n"
        "|-boost|p2a: Valiant|atk|2\n"
        "|-unboost|p1a: Us|def|1\n"
        "|-weather|RainDance\n"
        "|-sidestart|p1: OurBot|move: Stealth Rock\n"
        "|-sidestart|p2: Enemy|Reflect\n"
        "|-sidestart|p1: OurBot|Spikes\n"
        "|-sidestart|p1: OurBot|Spikes\n"
        "|faint|p2a: Valiant\n";

    battle::BattleState state;
    for (const auto& msg : protocol::parseFrame(frame)) {
        state.observe(msg, "ourbot");
    }

    CHECK(state.ourSide() == "p1");
    CHECK(state.opponentTeam().size() == 2);  // our own switch must not be tracked

    const auto& tusk = state.opponentTeam()[0];
    CHECK(tusk.species == "Great Tusk");
    CHECK(tusk.moves.size() == 1 && tusk.moves[0] == "headlongrush");  // deduped
    CHECK(tusk.ability == "protosynthesis");
    CHECK(tusk.item.empty() && tusk.lastItem == "boosterenergy");
    CHECK(tusk.condition == "62/100" && tusk.hpPercent() == 62);
    CHECK(tusk.status == "par");
    CHECK(!tusk.active);  // Valiant replaced it

    const auto& valiant = state.opponentTeam()[1];
    CHECK(valiant.species == "Iron Valiant");
    CHECK(valiant.moves.size() == 1 && valiant.moves[0] == "moonblast");
    CHECK(valiant.teraType == "Steel");
    CHECK(valiant.fainted && !valiant.active && valiant.hpPercent() == 0);

    CHECK(state.opponentActive() == nullptr);  // active mon fainted

    // Volatiles.
    CHECK(state.opponentTeam()[1].substitute);
    CHECK(state.ourLeechSeed());
    CHECK(!state.ourSubstitute());

    // Field tracking.
    CHECK(state.opponentBoosts().atk == 2);
    CHECK(state.ourBoosts().def == -1);
    CHECK(state.weather() == "RainDance");
    CHECK(state.ourConditions().stealthRock);
    CHECK(state.ourConditions().spikes == 2);
    CHECK(state.opponentConditions().reflect);
    CHECK(!state.opponentConditions().stealthRock);

    // --- ourLastMoveFailed: |-immune| on THEIR mon or |-fail| on OURS flags
    // the last click as a provable no-op; our next move/switch clears it. ---
    {
        const std::string base =
            ">battle-gen9randombattle-2\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Pikachu, L93|100/100\n"
            "|switch|p2a: Foe|Great Tusk, L77|100/100\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        battle::BattleState st = feed("|move|p1a: Us|Volt Switch|p2a: Foe\n|-immune|p2a: Foe\n");
        CHECK(st.ourLastMoveFailed());
        CHECK(st.ourLastMove() == "voltswitch");

        st = feed(
            "|move|p1a: Us|Volt Switch|p2a: Foe\n|-immune|p2a: Foe\n"
            "|move|p1a: Us|Surf|p2a: Foe\n");
        CHECK(!st.ourLastMoveFailed());  // fresh click: no verdict yet

        st = feed("|move|p1a: Us|No Retreat|p1a: Us\n|-fail|p1a: Us\n");
        CHECK(st.ourLastMoveFailed());

        st = feed(
            "|move|p1a: Us|No Retreat|p1a: Us\n|-fail|p1a: Us\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n");
        CHECK(!st.ourLastMoveFailed());  // switching out clears the evidence

        // A successful move with no -fail/-immune must never flag.
        st = feed("|move|p1a: Us|Surf|p2a: Foe\n|-damage|p2a: Foe|60/100\n");
        CHECK(!st.ourLastMoveFailed());

        // The verdict's SOURCE is tracked: an |-immune| is a property of the
        // target (typing/ability), a plain |-fail| is a property of the click.
        st = feed("|move|p1a: Us|Volt Switch|p2a: Foe\n|-immune|p2a: Foe\n");
        CHECK(st.ourLastMoveFailed() && st.ourLastMoveImmune());
        st = feed("|move|p1a: Us|No Retreat|p1a: Us\n|-fail|p1a: Us\n");
        CHECK(st.ourLastMoveFailed() && !st.ourLastMoveImmune());

        // |-fail| on OUR slot is only OUR verdict when our click was the most
        // recent action: an opponent's Growl fizzling into our Clear Body mon
        // -fails on our slot too, and charging that to our last click blamed
        // innocent rows.
        st = feed(
            "|move|p1a: Us|Swords Dance|p1a: Us\n"
            "|move|p2a: Foe|Growl|p1a: Us\n|-fail|p1a: Us\n");
        CHECK(!st.ourLastMoveFailed());
        CHECK(st.ourLastMove() == "swordsdance");  // the click itself is still known
        // Same across a turn boundary: last turn's click must not absorb it.
        st = feed(
            "|move|p1a: Us|Swords Dance|p1a: Us\n|turn|2\n"
            "|move|p2a: Foe|Growl|p1a: Us\n|-fail|p1a: Us\n");
        CHECK(!st.ourLastMoveFailed());
        // Mutation control: our own -fail, directly after our own click,
        // still counts.
        st = feed("|move|p1a: Us|Swords Dance|p1a: Us\n|-fail|p1a: Us\n");
        CHECK(st.ourLastMoveFailed());

        // The verdict is pinned to the species it was recorded AGAINST. Their
        // active at our next request is a different mon whenever anything
        // pivots in between (U-turn, Eject Button, post-faint replacement),
        // and reading it there charged the immunity to the arrival — typically
        // the grounded mon the move OHKOs.
        st = feed("|move|p1a: Us|Earthquake|p2a: Foe\n|-immune|p2a: Foe\n");
        CHECK(st.ourLastMoveFailTarget() == "Great Tusk");
        st = feed(
            "|move|p1a: Us|Earthquake|p2a: Foe\n|-immune|p2a: Foe\n"
            "|move|p2a: Foe|U-turn|p1a: Us\n|-damage|p1a: Us|80/100\n"
            "|switch|p2a: New|Corviknight, L80|100/100\n");
        CHECK(st.ourLastMoveFailed() && st.ourLastMoveImmune());
        CHECK(st.ourLastMoveFailTarget() == "Great Tusk");  // not the arrival
        // A plain -fail captures it too: Sucker Punch's failure is a property
        // of the mon it was aimed at, not of the move.
        st = feed(
            "|move|p1a: Us|Sucker Punch|p2a: Foe\n|-fail|p1a: Us\n"
            "|switch|p2a: New|Corviknight, L80|100/100\n");
        CHECK(st.ourLastMoveFailed() && st.ourLastMoveFailTarget() == "Great Tusk");

        // THEIR active changing ends our click's claim on the lines that
        // follow it. Our Earthquake KOs, their Intimidate replacement comes in
        // and its boost is refused by our Clear Body — a |-fail| on OUR slot,
        // arriving after our move already worked. Charging it to our click
        // set noProgress and counted a fail on the turn we scored the KO.
        st = feed(
            "|move|p1a: Us|Earthquake|p2a: Foe\n"
            "|-damage|p2a: Foe|0 fnt\n|faint|p2a: Foe\n"
            "|switch|p2a: New|Landorus-Therian, L80|100/100\n"
            "|-ability|p2a: New|Intimidate|boost\n"
            "|-fail|p1a: Us|unboost|[from] ability: Clear Body|[of] p1a: Us\n");
        CHECK(!st.ourLastMoveFailed());
        CHECK(st.ourLastMoveFailTarget().empty());

        // Same gate on |-immune|, which used to set its flags unconditionally:
        // their mon switching into our Toxic Spikes emits |-immune| on THEIR
        // slot, and that is no verdict on whatever we last clicked.
        st = feed(
            "|move|p1a: Us|Toxic Spikes|p2a: Foe\n"
            "|switch|p2a: New|Corviknight, L80|100/100\n"
            "|-immune|p2a: New\n");
        CHECK(!st.ourLastMoveFailed() && !st.ourLastMoveImmune());
        // ...and with the switch a turn later, where only the |-immune| gate
        // itself is left to catch it.
        st = feed(
            "|move|p1a: Us|Toxic Spikes|p2a: Foe\n|turn|2\n"
            "|-immune|p2a: Foe\n");
        CHECK(!st.ourLastMoveFailed() && !st.ourLastMoveImmune());

        // A DELAYED MOVE resolving in the residual phase is its own action.
        // Future Sight / Doom Desire announce the hit with
        // |-end|<slot>|move: Future Sight and then deal it; nothing else clears
        // our click's claim there (no switch, no |move| of theirs, and the
        // |turn| clear comes after residuals), so their immune mon eating a
        // 3-turn-old Future Sight used to veto whatever we clicked this turn.
        st = feed(
            "|move|p1a: Us|Future Sight|p2a: Foe\n|turn|2\n"
            "|move|p1a: Us|Swords Dance|p1a: Us\n|-boost|p1a: Us|atk|2\n|turn|3\n"
            "|move|p1a: Us|Swords Dance|p1a: Us\n|-boost|p1a: Us|atk|2\n"
            "|-end|p2a: Foe|move: Future Sight\n|-immune|p2a: Foe\n");
        CHECK(!st.ourLastMoveFailed() && !st.ourLastMoveImmune());
        // Mutation control: the very same |-immune| with no delayed-move marker
        // in front of it IS our click's verdict.
        st = feed(
            "|move|p1a: Us|Swords Dance|p1a: Us\n|-boost|p1a: Us|atk|2\n"
            "|-immune|p2a: Foe\n");
        CHECK(st.ourLastMoveFailed() && st.ourLastMoveImmune());

        // |cant|: an immobilized turn emits no |move|, so the standing verdict
        // used to survive into the next turn — where the one-count-per-battle-
        // turn throttle had reset and charged the SAME failure twice. With
        // per-target keys that alone reaches the 2-fail veto.
        st = feed(
            "|move|p1a: Us|Sucker Punch|p2a: Foe\n|-fail|p1a: Us\n|turn|2\n"
            "|cant|p1a: Us|par\n");
        CHECK(!st.ourLastMoveFailed());
        CHECK(st.ourLastMoveFailTarget().empty());
        // Mutation control: without the |cant| the verdict is still standing.
        st = feed("|move|p1a: Us|Sucker Punch|p2a: Foe\n|-fail|p1a: Us\n|turn|2\n");
        CHECK(st.ourLastMoveFailed());

        // --- Delayed-move locks: our Future Sight click is illegal for the
        // two turns it is pending (set 3 on |move|, -1 per |turn|; the first
        // |turn| after the click leaves 2). Wish runs the same cycle at 2.
        st = feed("|move|p1a: Us|Future Sight|p2a: Foe\n");
        CHECK(st.ourFutureSightPending() == 3);
        st = feed("|move|p1a: Us|Future Sight|p2a: Foe\n|turn|2\n");
        CHECK(st.ourFutureSightPending() == 2);
        st = feed("|move|p1a: Us|Future Sight|p2a: Foe\n|turn|2\n|turn|3\n|turn|4\n");
        CHECK(st.ourFutureSightPending() == 0);
        // A -failed re-click while pending must NOT extend the lock.
        st = feed(
            "|move|p1a: Us|Future Sight|p2a: Foe\n|turn|2\n"
            "|move|p1a: Us|Future Sight|p2a: Foe\n|-fail|p1a: Us\n|turn|3\n");
        CHECK(st.ourFutureSightPending() == 1);
        st = feed("|move|p1a: Us|Wish|p1a: Us\n|turn|2\n");
        CHECK(st.ourWishPending() == 1);
        st = feed("|move|p1a: Us|Wish|p1a: Us\n|turn|2\n|turn|3\n");
        CHECK(st.ourWishPending() == 0);
        // The opponent's Future Sight must not lock OUR side.
        st = feed("|move|p2a: Foe|Future Sight|p1a: Us\n");
        CHECK(st.ourFutureSightPending() == 0);

        // --- Transform tracking: an opponent Ditto's -transform records WHICH
        // of our mons it copied (species + level) and mirrors our boosts onto
        // it; switching out clears the copy. ---
        st = feed(
            "|-boost|p1a: Us|atk|2\n"
            "|switch|p2a: Blob|Ditto, L86|100/100\n"
            "|-transform|p2a: Blob|p1a: Us\n");
        {
            const auto& blob = st.opponentTeam().back();
            CHECK(blob.transformedInto == "Pikachu");
            CHECK(blob.transformedLevel == 93);
            CHECK(st.opponentBoosts().atk == 2);  // copied our +2
        }
        st = feed(
            "|-boost|p1a: Us|atk|2\n"
            "|switch|p2a: Blob|Ditto, L86|100/100\n"
            "|-transform|p2a: Blob|p1a: Us\n"
            "|switch|p2a: Foe|Great Tusk, L77|100/100\n");
        {
            const auto& blob = st.opponentTeam().back();  // Blob stays last in reveal order
            CHECK(blob.transformedInto.empty());          // ended on switch-out
        }
    }

    // --- White Herb: -clearnegativeboost clears ONLY negative stages (the
    // old catch-all wiped a Shell Smasher's +2/+2/+2 — S31: 8 of 9 hit games
    // lost). Revival Blessing: a fainted mon re-switching in with live HP is
    // alive again. ---
    {
        const std::string base =
            ">battle-gen9randombattle-4\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Pikachu, L93|100/100\n"
            "|switch|p2a: Foe|Blastoise, L82|100/100\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        battle::BattleState st = feed(
            "|-boost|p2a: Foe|atk|2\n|-boost|p2a: Foe|spe|2\n"
            "|-unboost|p2a: Foe|def|1\n"
            "|-clearnegativeboost|p2a: Foe\n");
        CHECK(st.opponentBoosts().atk == 2);  // positives survive White Herb
        CHECK(st.opponentBoosts().spe == 2);
        CHECK(st.opponentBoosts().def == 0);  // the negative is cleared

        st = feed(
            "|faint|p2a: Foe\n"
            "|switch|p2a: Blob|Ditto, L86|100/100\n"
            "|faint|p2a: Blob\n"
            "|switch|p2a: Foe|Blastoise, L82|50/100\n");  // Revival Blessing
        CHECK(!st.opponentTeam()[0].fainted);
        CHECK(st.opponentTeam()[0].hpPercent() == 50);

        // The real singles shape: Revival Blessing arrives as a |-heal| on the
        // BENCHED slot with no |switch| at all. Clearing `fainted` only in the
        // switch handler left a live 50%-HP mon reading as dead until it came
        // in — which also gated the endgame solver's alive-count check.
        st = feed(
            "|faint|p2a: Foe\n"
            "|switch|p2a: Blob|Ditto, L86|100/100\n"
            "|-heal|p2a: Foe|50/100|[from] move: Revival Blessing\n");
        CHECK(!st.opponentTeam()[0].fainted);
        CHECK(st.opponentTeam()[0].hpPercent() == 50);
        // ...and an HP line that parses to ZERO must not resurrect anything.
        st = feed(
            "|faint|p2a: Foe\n"
            "|switch|p2a: Blob|Ditto, L86|100/100\n"
            "|-damage|p2a: Foe|0 fnt\n");
        CHECK(st.opponentTeam()[0].fainted);
        CHECK(st.opponentTeam()[0].hpPercent() == 0);
    }

    // --- Opponent action log: every |move| and every |switch| is one logged
    // decision; |drag| is phaze-forced: logged as a CALLED switch (it resets
    // the stay streak, it is not a pivot read — S10); their LEAD switch
    // must NOT log either (no team preview in randbats — nobody chose it, and
    // the offline extractor that measured the population pivot baseline skips
    // it, so logging it gave every profile one phantom pivot); a switch
    // replacing their FAINTED active is flagged afterOwnFaint (rule-forced,
    // not a pivot read). ---
    {
        const std::string script =
            ">battle-gen9randombattle-3\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Pikachu, L93|100/100\n"
            "|switch|p2a: A|Great Tusk, L77|100/100\n"  // their LEAD: NOT logged
            "|turn|1\n"
            "|move|p1a: Us|Surf|p2a: A\n"           // ours: never logged
            "|move|p2a: A|Headlong Rush|p1a: Us\n"  // 0: move
            "|turn|2\n"
            "|switch|p2a: B|Iron Valiant, L77|100/100\n"  // 1: voluntary (A stood)
            "|turn|3\n"
            "|move|p2a: B|Swords Dance|p2a: B\n"  // 2: move
            "|turn|4\n"
            "|switch|p2a: A|Great Tusk, L77|100/100\n"  // 3: voluntary (B stood)
            "|turn|5\n"
            "|move|p2a: A|Knock Off|p1a: Us\n"  // 4: move
            "|faint|p2a: A\n"
            "|switch|p2a: B|Iron Valiant, L77|100/100\n"  // 5: post-faint (forced)
            "|turn|6\n"
            "|move|p2a: B|Moonblast|p1a: Us\n"  // 6: move
            "|faint|p2a: B\n"
            "|switch|p2a: C|Skarmory, L80|100/100\n"  // 7: post-faint (forced)
            "|turn|7\n"
            "|drag|p2a: D|Corviknight, L80|100/100\n"  // 8: phazed in: called switch
            "|switch|p1a: Us|Blissey, L80|100/100\n";  // ours: never logged
        battle::BattleState st;
        for (const auto& msg : protocol::parseFrame(script)) {
            st.observe(msg, "ourbot");
        }
        const auto& log = st.oppActionLog();
        CHECK(log.size() == 9);  // 4 moves + 4 switches + the drag; lead and ours absent
        int voluntary = 0, postFaint = 0, moves = 0;
        for (const auto& rec : log) {
            if (!rec.isSwitch)
                ++moves;
            else if (rec.called)
                CHECK(rec.turn == 7 && rec.theirActiveSpecies == "Skarmory");  // the drag
            else if (rec.afterOwnFaint)
                ++postFaint;
            else
                ++voluntary;
        }
        CHECK(moves == 4);
        CHECK(voluntary == 2);  // the lead is no longer one of them
        CHECK(postFaint == 2);
        // Per-record flags and payloads, in decision order. The log OPENS on
        // their first real decision — a move, not the lead switch.
        CHECK(!log[0].isSwitch && log[0].moveId == "headlongrush" && log[0].turn == 1);
        CHECK(log[1].isSwitch && !log[1].afterOwnFaint);
        CHECK(!log[2].isSwitch && log[2].moveId == "swordsdance");
        CHECK(log[3].isSwitch && !log[3].afterOwnFaint);
        CHECK(log[5].isSwitch && log[5].afterOwnFaint);  // A fainted first
        CHECK(!log[6].isSwitch && log[6].moveId == "moonblast");
        CHECK(log[7].isSwitch && log[7].afterOwnFaint);  // B fainted first
        // Decision context: both actives at record time. A switch records the
        // OUTGOING mon (the one that decided to leave); post-faint records
        // have no outgoing active (empty). Ours is tracked from our own
        // |switch| details throughout.
        CHECK(log[0].ourActiveSpecies == "Pikachu" && log[0].theirActiveSpecies == "Great Tusk");
        CHECK(log[1].theirActiveSpecies == "Great Tusk");  // A decided to leave
        CHECK(log[2].theirActiveSpecies == "Iron Valiant");
        CHECK(log[3].theirActiveSpecies == "Iron Valiant");
        CHECK(log[5].theirActiveSpecies.empty());  // post-faint: no context
        CHECK(log[6].ourActiveSpecies == "Pikachu" && log[6].theirActiveSpecies == "Iron Valiant");
        CHECK(log[7].theirActiveSpecies.empty());
    }

    // --- Opponent PP + [from] source discrimination. Self-initiated clicks
    // count PP; a move-sourced [from] line (Sleep Talk callee, locked Outrage)
    // is a real reveal but spends no PP and is no fresh decision; an
    // ability-sourced line (Magic Bounce reflecting OUR hazard, Dancer copying
    // OUR move) is not their move at all and must touch nothing — one recorded
    // bounce used to disqualify every randbats role for the rest of the game.
    // Struggle is a stay, never a reveal. ---
    {
        const std::string script =
            "|player|p1|OurBot|1|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: A|Skarmory, L80|100/100\n"
            "|turn|1\n"
            "|move|p2a: A|Roost|p2a: A\n"
            "|turn|2\n"
            "|move|p2a: A|Roost|p2a: A\n"
            "|turn|3\n"
            "|move|p2a: A|Body Press|p1a: Us\n"
            "|turn|4\n"
            "|move|p2a: A|Roost|p2a: A|[from]Sleep Talk\n"  // called: no PP spent
            "|turn|5\n"
            "|move|p2a: A|Outrage|p1a: Us|[from]lockedmove\n"  // continuation
            "|turn|6\n"
            "|move|p2a: A|Struggle|p1a: Us\n"  // never a real move
            "|turn|7\n"
            // Our Stealth Rock bounced back by their ability: NOT their move.
            "|move|p2a: A|Stealth Rock|p1a: Us|[from] ability: Magic Bounce\n";
        battle::BattleState st;
        for (const auto& msg : protocol::parseFrame(script)) {
            st.observe(msg, "ourbot");
        }
        const battle::ObservedPokemon* a = st.opponentActive();
        CHECK(a != nullptr);
        if (a != nullptr) {  // CHECK doesn't abort: guard the dereferences
            CHECK(a->moves.size() == a->moveUses.size());  // stay parallel
            auto usesOf = [&](const std::string& id) {
                const size_t n = std::min(a->moves.size(), a->moveUses.size());
                for (size_t i = 0; i < n; ++i) {
                    if (a->moves[i] == id) return a->moveUses[i];
                }
                return -1;
            };
            CHECK(usesOf("roost") == 2);  // 3rd Roost was Sleep Talk's
            CHECK(usesOf("bodypress") == 1);
            CHECK(usesOf("outrage") == 0);       // revealed, but the click was locked
            CHECK(usesOf("struggle") == -1);     // never recorded as a move at all
            CHECK(usesOf("stealthrock") == -1);  // bounced: not revealed
            CHECK(a->lastMove == "struggle");    // the bounce didn't touch it
        }
        // Decision log: 3 real decisions + 3 called stays (callee, locked
        // continuation, Struggle); the ability-sourced bounce logs NOTHING.
        const auto& log = st.oppActionLog();
        CHECK(log.size() == 6);
        int real = 0, called = 0;
        for (const auto& rec : log) {
            if (rec.called)
                ++called;
            else
                ++real;
        }
        CHECK(real == 3);
        CHECK(called == 3);
    }

    // --- Pressure ledger: clicks made while OUR active has announced Pressure
    // are counted separately (moveUsesPressured, parallel to moves). Called
    // moves never count; our switch clears the announced ability; a new
    // announcement re-arms it. ---
    {
        const std::string script =
            "|player|p1|OurBot|1|\n"
            "|switch|p1a: Us|Corviknight, L80|100/100\n"
            "|-ability|p1a: Us|Pressure\n"
            "|switch|p2a: A|Skarmory, L80|100/100\n"
            "|turn|1\n"
            "|move|p2a: A|Roost|p2a: A\n"  // pressured (target decides later)
            "|turn|2\n"
            "|move|p2a: A|Body Press|p1a: Us\n"  // pressured
            "|turn|3\n"
            "|move|p2a: A|Body Press|p1a: Us|[from]Sleep Talk\n"  // called: no PP at all
            "|turn|4\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"  // Pressure gone
            "|move|p2a: A|Body Press|p1a: Us\n"       // plain click
            "|turn|5\n"
            "|switch|p1a: Us|Corviknight, L80|100/100\n"
            "|-ability|p1a: Us|Pressure\n"        // re-armed
            "|move|p2a: A|Body Press|p1a: Us\n";  // pressured
        battle::BattleState st;
        for (const auto& msg : protocol::parseFrame(script)) {
            st.observe(msg, "ourbot");
        }
        CHECK(st.ourActiveAbility() == "pressure");
        const battle::ObservedPokemon* a = st.opponentActive();
        CHECK(a != nullptr);
        if (a != nullptr) {
            CHECK(a->moves.size() == a->moveUses.size());
            CHECK(a->moves.size() == a->moveUsesPressured.size());
            auto idx = [&](const std::string& id) -> int {
                for (size_t i = 0; i < a->moves.size(); ++i) {
                    if (a->moves[i] == id) return static_cast<int>(i);
                }
                return -1;
            };
            const int r = idx("roost"), b = idx("bodypress");
            CHECK(r >= 0 && b >= 0);
            if (r >= 0 && b >= 0) {
                CHECK(a->moveUses[r] == 1 && a->moveUsesPressured[r] == 1);
                CHECK(a->moveUses[b] == 3);           // called click not counted
                CHECK(a->moveUsesPressured[b] == 2);  // turns 2 and 5 only
            }
        }
    }

    // --- typechange (Protean/Libero burn, Soak, ...): the live typing
    // override is stored verbatim, splits dual-type payloads on the slash,
    // and reverts when the mon switches out. ---
    {
        const std::string base =
            ">battle-gen9randombattle-4\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Pikachu, L93|100/100\n"
            "|switch|p2a: Foe|Greninja, L80|100/100\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        battle::BattleState st = feed("|-start|p2a: Foe|typechange|Ice|[from] ability: Protean\n");
        {
            const auto& ov = st.opponentTeam()[0].typesOverride;
            CHECK(ov.size() == 1 && ov[0] == "Ice");
        }
        // Switch-out clears the override (the typing reverts).
        st = feed(
            "|-start|p2a: Foe|typechange|Ice|[from] ability: Protean\n"
            "|switch|p2a: Other|Great Tusk, L77|100/100\n");
        CHECK(st.opponentTeam()[0].typesOverride.empty());
        // Dual-type payloads (Ditto-style copies) split on the slash.
        st = feed("|-start|p2a: Foe|typechange|Water/Flying\n");
        {
            const auto& ov = st.opponentTeam()[0].typesOverride;
            CHECK(ov.size() == 2 && ov[0] == "Water" && ov[1] == "Flying");
        }
    }

    // --- Audit round (2026-08): forme changes keep the level, reconnect
    // reset, Illusion |replace|, Shed Tail, [from] item/ability harvesting,
    // Trick originals, Court Change, -fail on their slot, -setboost, status
    // tokens, forced switches, Ditto's ledger, Trick Room. ---
    {
        const std::string base =
            ">battle-gen9randombattle-5\n"
            "|player|p1|OurBot|169|\n"
            "|player|p2|Enemy|170|1200\n"
            "|switch|p1a: Us|Pikachu, L93|100/100\n"
            "|switch|p2a: Foe|Cramorant, L86|100/100\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        battle::BattleState st;

        // -formechange carries the BARE species: level must survive it.
        st = feed("|-formechange|p2a: Foe|Cramorant-Gorging|\n");
        CHECK(st.opponentTeam()[0].species == "Cramorant-Gorging");
        CHECK(st.opponentTeam()[0].level() == 86);
        CHECK(st.opponentTeam()[0].details == "Cramorant-Gorging, L86");
        // detailschange carries full details and overwrites them.
        st = feed("|detailschange|p2a: Foe|Cramorant-Gorging, L86, F\n");
        CHECK(st.opponentTeam()[0].details == "Cramorant-Gorging, L86, F");
        CHECK(st.opponentTeam()[0].level() == 86);

        // reset(): replaying the log after a reset equals a single pass.
        {
            const std::string log =
                "|move|p2a: Foe|Surf|p1a: Us\n|turn|2\n"
                "|move|p2a: Foe|Surf|p1a: Us\n"
                "|-sidestart|p1: OurBot|Spikes\n|turn|3\n";
            battle::BattleState once = feed(log);
            battle::BattleState twice;
            for (int pass = 0; pass < 2; ++pass) {
                if (pass == 1) twice.reset();
                for (const auto& msg : protocol::parseFrame(base + log)) {
                    twice.observe(msg, "ourbot");
                }
            }
            CHECK(once.opponentTeam()[0].moveUses.size() == 1 &&
                  once.opponentTeam()[0].moveUses[0] == 2);
            CHECK(twice.opponentTeam()[0].moveUses.size() == 1 &&
                  twice.opponentTeam()[0].moveUses[0] == 2);
            CHECK(twice.oppActionLog().size() == once.oppActionLog().size());
            CHECK(twice.ourConditions().spikes == 1);
            CHECK(twice.turn() == 3 && twice.ourActiveTurnsOnField() == 2);
            CHECK(twice.opponentTeam().size() == 1);
        }

        // Illusion: the "Skarmory" that Nasty Plotted and took our EQ was a
        // Zoroark. Its boosts, moves and HP move to Zoroark; Skarmory goes
        // back to never-seen; nothing about the switch bookkeeping fires.
        st = feed(
            "|switch|p2a: Skarmory|Skarmory, L80|100/100\n"
            "|move|p2a: Skarmory|Nasty Plot|p2a: Skarmory\n"
            "|-boost|p2a: Skarmory|spa|2\n"
            "|move|p1a: Us|Earthquake|p2a: Skarmory\n"
            "|-damage|p2a: Skarmory|40/100\n"
            "|replace|p2a: Zoroark|Zoroark, L80\n"
            "|-end|p2a: Zoroark|Illusion\n");
        {
            const auto* zoro = st.opponentActive();
            CHECK(zoro != nullptr && zoro->species == "Zoroark");
            CHECK(zoro && zoro->level() == 80);
            CHECK(zoro && zoro->hpPercent() == 40);
            CHECK(zoro && zoro->moves.size() == 1 && zoro->moves[0] == "nastyplot");
            CHECK(zoro && zoro->moves.size() == 1 && zoro->moveUses[0] == 1);
            CHECK(zoro && zoro->ability == "illusion");
            CHECK(st.opponentBoosts().spa == 2);  // the disguise's boost stays
            const auto& skarm = st.opponentTeam()[1];
            CHECK(skarm.species == "Skarmory" && !skarm.active);
            CHECK(skarm.moves.empty() && skarm.hpPercent() == 100);
            CHECK(skarm.ability.empty());
            CHECK(st.opponentTeam().size() == 3);  // Cramorant, Skarmory, Zoroark
            // One logged switch (Skarmory's arrival), none for the replace.
            int switches = 0;
            for (const auto& a : st.oppActionLog()) switches += a.isSwitch;
            CHECK(switches == 1);
        }
        // A Skarmory seen BEFORE the disguise keeps its own evidence.
        st = feed(
            "|switch|p2a: Skarmory|Skarmory, L80|100/100\n"
            "|move|p2a: Skarmory|Roost|p2a: Skarmory\n"
            "|switch|p2a: Foe|Cramorant, L86|100/100\n"
            "|switch|p2a: Skarmory|Skarmory, L80|100/100\n"
            "|move|p2a: Skarmory|Nasty Plot|p2a: Skarmory\n"
            "|replace|p2a: Zoroark|Zoroark, L80\n");
        {
            const auto& skarm = st.opponentTeam()[1];
            CHECK(skarm.moves.size() == 1 && skarm.moves[0] == "roost");
            const auto* zoro = st.opponentActive();
            CHECK(zoro && zoro->moves.size() == 1 && zoro->moves[0] == "nastyplot");
        }

        // Shed Tail: the arrival inherits the Substitute, on either side.
        st = feed(
            "|move|p2a: Foe|Shed Tail|p2a: Foe\n"
            "|-start|p2a: Foe|Substitute|[from] move: Shed Tail\n"
            "|switch|p2a: Other|Great Tusk, L77|100/100|[from] Shed Tail\n");
        CHECK(st.opponentActive() && st.opponentActive()->substitute);
        CHECK(!st.opponentTeam()[0].substitute);
        st = feed(
            "|move|p1a: Us|Shed Tail|p1a: Us\n"
            "|-start|p1a: Us|Substitute|[from] move: Shed Tail\n"
            "|switch|p1a: Us2|Blissey, L80|100/100|[from] Shed Tail\n");
        CHECK(st.ourSubstitute());
        // Mutation control: a plain switch drops the sub as before.
        st = feed(
            "|-start|p1a: Us|Substitute\n"
            "|switch|p1a: Us2|Blissey, L80|100/100\n");
        CHECK(!st.ourSubstitute());

        // [from] item / ability harvesting, one shape per line type.
        st = feed("|-heal|p2a: Foe|80/100|[from] item: Leftovers\n");
        CHECK(st.opponentTeam()[0].item == "leftovers");
        CHECK(st.opponentTeam()[0].originalItem == "leftovers");
        st = feed("|-damage|p2a: Foe|90/100|[from] item: Life Orb\n");
        CHECK(st.opponentTeam()[0].item == "lifeorb");
        st = feed("|-status|p2a: Foe|tox|[from] item: Toxic Orb\n");
        CHECK(st.opponentTeam()[0].item == "toxicorb" && st.opponentTeam()[0].status == "tox");
        // Rocky Helmet / Rough Skin chip OUR mon and name the holder in [of].
        st = feed("|-damage|p1a: Us|84/100|[from] item: Rocky Helmet|[of] p2a: Foe\n");
        CHECK(st.opponentTeam()[0].item == "rockyhelmet");
        st = feed("|-damage|p1a: Us|84/100|[from] ability: Rough Skin|[of] p2a: Foe\n");
        CHECK(st.opponentTeam()[0].ability == "roughskin");
        st = feed("|-status|p1a: Us|par|[from] ability: Static|[of] p2a: Foe\n");
        CHECK(st.opponentTeam()[0].ability == "static");
        // Drought on a -weather line (no ident of its own).
        st = feed("|-weather|SunnyDay|[from] ability: Drought|[of] p2a: Foe\n");
        CHECK(st.weather() == "SunnyDay" && st.opponentTeam()[0].ability == "drought");
        st = feed("|-heal|p2a: Foe|100/100|[from] ability: Regenerator\n");
        CHECK(st.opponentTeam()[0].ability == "regenerator");
        st = feed("|-fail|p2a: Foe|unboost|[from] ability: Clear Body|[of] p2a: Foe\n");
        CHECK(st.opponentTeam()[0].ability == "clearbody");
        // OUR Clear Body refusing THEIR Growl must not land on them.
        st = feed("|-fail|p1a: Us|unboost|[from] ability: Clear Body|[of] p1a: Us\n");
        CHECK(st.opponentTeam()[0].ability.empty());
        // Water Absorb: the [of] is the mon whose move was absorbed, the
        // holder is the healed mon.
        st = feed("|-heal|p2a: Foe|100/100|[from] ability: Water Absorb|[of] p1a: Us\n");
        CHECK(st.opponentTeam()[0].ability == "waterabsorb");
        st = feed("|-heal|p1a: Us|100/100|[from] ability: Water Absorb|[of] p2a: Foe\n");
        CHECK(st.opponentTeam()[0].ability.empty());
        // Trace: the [of] mon is the one traced FROM, not a holder; and the
        // tracer's own ability is Trace.
        st = feed("|-ability|p1a: Us|Drought|Trace|[from] ability: Trace|[of] p2a: Foe\n");
        CHECK(st.opponentTeam()[0].ability == "drought");  // what our Trace copied is theirs
        // Their Trace: the copy is live until they leave, and nothing it does
        // in between is evidence about the generated set.
        const std::string traced =
            "|-ability|p2a: Foe|Volt Absorb|Trace|[from] ability: Trace|[of] p1a: Us\n"
            "|-immune|p2a: Foe|[from] ability: Volt Absorb\n"
            "|-heal|p2a: Foe|100/100|[from] ability: Volt Absorb|[of] p1a: Us\n";
        st = feed(traced);
        CHECK(st.opponentTeam()[0].ability == "trace");
        CHECK(st.opponentTeam()[0].liveAbility() == "voltabsorb");
        st = feed(traced + "|switch|p2a: Other|Snorlax, L80|100/100\n");
        CHECK(st.opponentTeam()[0].liveAbility() == "trace");
        // Bare |-activate| reveals.
        st = feed("|-activate|p2a: Foe|ability: Supreme Overlord\n");
        CHECK(st.opponentTeam()[0].ability == "supremeoverlord");
        st = feed("|-activate|p2a: Foe|item: Custap Berry|[consumed]\n");
        CHECK(st.opponentTeam()[0].item.empty() && st.opponentTeam()[0].lastItem == "custapberry");
        // Frisk on OUR side names them as the holder.
        st = feed("|-item|p1a: Us|Light Ball|[from] ability: Frisk|[of] p2a: Foe\n");
        CHECK(st.opponentTeam()[0].ability == "frisk");

        // Trick: `item` is what they hold now, `originalItem` what they
        // were generated with (learned from the mirror line on OUR slot).
        st = feed(
            "|move|p2a: Foe|Trick|p1a: Us\n"
            "|-activate|p2a: Foe|move: Trick|[of] p1a: Us\n"
            "|-item|p1a: Us|Choice Scarf|[from] move: Trick\n"
            "|-item|p2a: Foe|Light Ball|[from] move: Trick\n");
        CHECK(st.opponentTeam()[0].item == "lightball");
        CHECK(st.opponentTeam()[0].originalItem == "choicescarf");
        CHECK(st.opponentTeam()[0].itemSwapped);
        // A later reveal of the swapped-in item must not become the original.
        st = feed(
            "|-item|p2a: Foe|Light Ball|[from] move: Trick\n"
            "|-enditem|p2a: Foe|Light Ball|[from] move: Knock Off|[of] p1a: Us\n");
        CHECK(st.opponentTeam()[0].originalItem.empty());
        CHECK(st.opponentTeam()[0].lastItem == "lightball");
        // Knock Off before any Trick IS the original.
        st = feed("|-enditem|p2a: Foe|Heavy-Duty Boots|[from] move: Knock Off|[of] p1a: Us\n");
        CHECK(st.opponentTeam()[0].originalItem == "heavydutyboots");
        CHECK(st.opponentTeam()[0].item.empty());

        // Court Change swaps every side condition.
        st = feed(
            "|-sidestart|p1: OurBot|move: Stealth Rock\n"
            "|-sidestart|p1: OurBot|Spikes\n"
            "|-sidestart|p2: Enemy|Reflect\n"
            "|-swapsideconditions\n");
        CHECK(!st.ourConditions().stealthRock && st.ourConditions().spikes == 0);
        CHECK(st.ourConditions().reflect);
        CHECK(st.opponentConditions().stealthRock && st.opponentConditions().spikes == 1);
        CHECK(!st.opponentConditions().reflect);

        // -fail on THEIR slot right after our click is our click's verdict
        // (re-applied status, Taunt into a Taunted mon); their own move
        // failing on their own slot is not.
        st = feed("|move|p1a: Us|Thunder Wave|p2a: Foe\n|-fail|p2a: Foe|par\n");
        CHECK(st.ourLastMoveFailed() && !st.ourLastMoveImmune());
        CHECK(st.ourLastMoveFailTarget() == "Cramorant");
        st = feed("|move|p2a: Foe|Substitute|p2a: Foe\n|-fail|p2a: Foe|move: Substitute\n");
        CHECK(!st.ourLastMoveFailed());
        st = feed(
            "|move|p1a: Us|Thunder Wave|p2a: Foe\n|-status|p2a: Foe|par\n"
            "|move|p2a: Foe|Substitute|p2a: Foe\n|-fail|p2a: Foe|move: Substitute\n");
        CHECK(!st.ourLastMoveFailed());

        // -setboost is an absolute stage (Belly Drum +6, a negative target,
        // and clamping).
        st = feed("|-boost|p2a: Foe|atk|2\n|-setboost|p2a: Foe|atk|6\n");
        CHECK(st.opponentBoosts().atk == 6);
        st = feed("|-boost|p2a: Foe|atk|2\n|-setboost|p2a: Foe|atk|-2\n");
        CHECK(st.opponentBoosts().atk == -2);
        st = feed("|-setboost|p2a: Foe|spe|9\n");
        CHECK(st.opponentBoosts().spe == 6);
        st = feed("|-setboost|p1a: Us|def|-8\n");
        CHECK(st.ourBoosts().def == -6);

        // The status token on a switch / HP line is a status read.
        st = feed("|switch|p2a: Other|Great Tusk, L77|45/100 par\n");
        CHECK(st.opponentActive()->status == "par" && st.opponentActive()->hpPercent() == 45);
        st = feed("|-damage|p2a: Foe|60/100 brn\n");
        CHECK(st.opponentTeam()[0].status == "brn");
        st = feed("|-status|p2a: Foe|brn\n|-heal|p2a: Foe|70/100\n");
        CHECK(st.opponentTeam()[0].status == "");  // condition says healthy

        // Eject Button: the switch it forces is `called`, not a pivot read.
        st = feed(
            "|move|p1a: Us|Surf|p2a: Foe\n|-damage|p2a: Foe|60/100\n"
            "|-enditem|p2a: Foe|Eject Button\n"
            "|switch|p2a: Other|Great Tusk, L77|100/100\n");
        CHECK(st.oppActionLog().back().isSwitch && st.oppActionLog().back().called);
        CHECK(st.opponentTeam()[0].lastItem == "ejectbutton");
        // Mutation control: an ordinary switch is a decision.
        st = feed(
            "|move|p1a: Us|Surf|p2a: Foe\n|-damage|p2a: Foe|60/100\n|turn|2\n"
            "|switch|p2a: Other|Great Tusk, L77|100/100\n");
        CHECK(st.oppActionLog().back().isSwitch && !st.oppActionLog().back().called);
        // ...and the flag does not leak across a |turn| or a |move|.
        st = feed(
            "|-enditem|p2a: Foe|Eject Pack\n|turn|2\n"
            "|switch|p2a: Other|Great Tusk, L77|100/100\n");
        CHECK(!st.oppActionLog().back().called);
        // A sim that tags the switch line itself names the OUTGOING mon.
        st = feed("|switch|p2a: Other|Great Tusk, L77|100/100|[from] ability: Emergency Exit\n");
        CHECK(st.oppActionLog().back().called);
        CHECK(st.opponentTeam()[0].ability == "emergencyexit");
        CHECK(st.opponentTeam()[1].ability.empty());

        // A transformed Ditto clicks OUR moves: they stay out of its ledger.
        st = feed(
            "|switch|p2a: Blob|Ditto, L86|100/100\n"
            "|-transform|p2a: Blob|p1a: Us|[from] ability: Imposter\n"
            "|move|p2a: Blob|Volt Switch|p1a: Us\n");
        CHECK(st.opponentTeam()[1].moves.empty());
        CHECK(st.opponentTeam()[1].lastMove == "voltswitch");  // choice-lock tracking still works
        CHECK(st.opponentTeam()[1].ability == "imposter");
        CHECK(st.oppActionLog().back().moveId == "voltswitch");  // still their decision

        // Trick Room.
        st = feed("|-fieldstart|move: Trick Room|[of] p2a: Foe\n");
        CHECK(st.trickRoom());
        st = feed("|-fieldstart|move: Trick Room|[of] p2a: Foe\n|-fieldend|move: Trick Room\n");
        CHECK(!st.trickRoom());
        st = feed("|-fieldstart|move: Psychic Terrain\n");
        CHECK(!st.trickRoom() && st.terrain() == "psychicterrain");

        // S12: leaving the field ends a Choice lock — the OUTGOING mon's
        // lastMove is cleared, so a benched Scarf pivot is not modeled as
        // locked into its last click (predictSet collapses on lastMove).
        st = feed("|move|p2a: Foe|Volt Switch|p1a: Us\n");
        CHECK(st.opponentTeam()[0].lastMove == "voltswitch");  // live lock while active
        st = feed(
            "|move|p2a: Foe|Volt Switch|p1a: Us\n"
            "|switch|p2a: Other|Great Tusk, L77|100/100|[from] Volt Switch\n");
        CHECK(st.opponentTeam()[0].lastMove.empty());  // benched: no lock to carry
        CHECK(st.opponentTeam()[1].lastMove.empty());  // arrival starts unlocked
        // noteItem (public for the manager's Scarf read, S12) records BOTH the
        // live item and the generated item, exactly like a logged reveal.
        battle::ObservedPokemon fresh;
        battle::BattleState::noteItem(fresh, "choicescarf");
        CHECK(fresh.item == "choicescarf" && fresh.originalItem == "choicescarf");
    }

    // --- Audit M1: gen 9 announces snow as |-weather|Snowscape; the calc and
    // the sim key every snow effect on "Snow", so ingestion aliases it (legacy
    // "Snow" logs and "Hail" too). Upkeep repeats keep it; none clears it. ---
    {
        const std::string base =
            ">battle-gen9randombattle-7\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Abomasnow, L85|100/100\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        battle::BattleState st =
            feed("|-weather|Snowscape|[from] ability: Snow Warning|[of] p2a: Foe\n");
        CHECK(st.weather() == "Snow");
        CHECK(st.opponentTeam()[0].ability == "snowwarning");  // source tag still harvested
        st = feed("|-weather|Snowscape\n|turn|1\n|-weather|Snowscape|[upkeep]\n");
        CHECK(st.weather() == "Snow");
        st = feed("|-weather|Snow\n");
        CHECK(st.weather() == "Snow");
        st = feed("|-weather|Snowscape\n|-weather|none\n");
        CHECK(st.weather().empty());
        st = feed("|-weather|RainDance\n");
        CHECK(st.weather() == "RainDance");  // other tokens pass through verbatim
    }

    // --- Our own side's typechange (Protean / Libero, Soak): the request
    // never states our types, so the |-start| line is tracked for us too and
    // reverts when our active leaves the field. ---
    {
        const std::string base =
            ">battle-gen9randombattle-8\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Greninja, L80|100/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        battle::BattleState st = feed("");
        CHECK(st.ourTypesOverride().empty());
        st = feed(
            "|move|p1a: Us|Ice Beam|p2a: Foe\n"
            "|-start|p1a: Us|typechange|Ice|[from] ability: Protean\n");
        CHECK(st.ourTypesOverride() == std::vector<std::string>{"Ice"});
        CHECK(st.opponentTeam()[0].typesOverride.empty());  // ours, not theirs
        st = feed("|-start|p1a: Us|typechange|Water/Flying|[from] move: Soak\n");
        CHECK(st.ourTypesOverride() == (std::vector<std::string>{"Water", "Flying"}));
        st = feed(
            "|-start|p1a: Us|typechange|Ice|[from] ability: Protean\n"
            "|switch|p1a: Us|Corviknight, L80|100/100\n");
        CHECK(st.ourTypesOverride().empty());  // reverts on switch-out
    }

    // --- Step 3 / S18: turn-counted volatiles and sleep / toxic counters for
    // BOTH sides, as the server's duration rules expose them. ---
    {
        const std::string base =
            ">battle-gen9randombattle-9\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Slowking, L82|100/100\n"
            "|turn|1\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        // Rest: sleep counter starts, each |cant|X|slp served counts, and the
        // |cant| turn is a called record that clears the stale lastMove.
        battle::BattleState st = feed(
            "|move|p2a: Foe|Rest|p2a: Foe\n"
            "|-status|p2a: Foe|slp|[from] move: Rest\n"
            "|turn|2\n");
        CHECK(st.opponentTeam()[0].sleep.rest && st.opponentTeam()[0].sleep.failed == 0);
        CHECK(st.opponentTeam()[0].lastMove == "rest");
        st = feed(
            "|move|p2a: Foe|Rest|p2a: Foe\n"
            "|-status|p2a: Foe|slp|[from] move: Rest\n"
            "|turn|2\n"
            "|cant|p2a: Foe|slp\n"
            "|turn|3\n");
        CHECK(st.opponentTeam()[0].sleep.failed == 1);
        CHECK(st.opponentTeam()[0].timers.cantLastTurn);
        CHECK(st.opponentTeam()[0].lastMove == "rest");  // kept: Choice locks key on it
        CHECK(st.oppActionLog().back().called && !st.oppActionLog().back().isSwitch &&
              st.oppActionLog().back().turn == 2);
        // A non-Rest sleep is not flagged rest; the sleep survives a switch
        // and a cure resets it.
        st = feed(
            "|-status|p2a: Foe|slp|[from] move: Spore\n|switch|p2a: Foe2|Garchomp, L80|100/100\n");
        CHECK(!st.opponentTeam()[0].sleep.rest);
        st = feed("|-status|p2a: Foe|slp\n|-curestatus|p2a: Foe|slp\n");
        CHECK(!st.opponentTeam()[0].sleep.rest && st.opponentTeam()[0].sleep.failed == 0);
        // Taunt: 4 when the target had already moved this turn, 3 when it had
        // not (or switched in this turn); |turn| takes one off; |-end| zeroes.
        st = feed("|move|p1a: Us|Taunt|p2a: Foe\n|-start|p2a: Foe|move: Taunt\n");
        CHECK(st.opponentTeam()[0].timers.tauntTurns == 3);
        st = feed(
            "|move|p2a: Foe|Scald|p1a: Us\n"
            "|move|p1a: Us|Taunt|p2a: Foe\n|-start|p2a: Foe|move: Taunt\n|turn|2\n");
        CHECK(st.opponentTeam()[0].timers.tauntTurns == 3);
        st = feed(
            "|switch|p2a: Foe2|Garchomp, L80|100/100\n"
            "|move|p1a: Us|Taunt|p2a: Foe2\n|-start|p2a: Foe2|move: Taunt\n");
        CHECK(st.opponentTeam()[1].timers.tauntTurns == 3);
        st = feed(
            "|move|p1a: Us|Taunt|p2a: Foe\n|-start|p2a: Foe|move: Taunt\n|turn|2\n"
            "|-end|p2a: Foe|move: Taunt\n");
        CHECK(st.opponentTeam()[0].timers.tauntTurns == 0);
        // Encore: same +1 rule; Yawn: 2 then 1; Salt Cure: a flag until the
        // stay ends; a switch clears the whole stay's timers.
        st = feed(
            "|move|p2a: Foe|Scald|p1a: Us\n"
            "|move|p1a: Us|Encore|p2a: Foe\n|-start|p2a: Foe|Encore\n"
            "|-start|p2a: Foe|move: Yawn|[of] p1a: Us\n"
            "|-start|p2a: Foe|Salt Cure\n");
        CHECK(st.opponentTeam()[0].timers.encoreTurns == 4);
        CHECK(st.opponentTeam()[0].timers.yawnTurns == 2);
        CHECK(st.opponentTeam()[0].timers.saltCure);
        CHECK(st.opponentTeam()[0].encored);
        st = feed(
            "|move|p1a: Us|Encore|p2a: Foe\n|-start|p2a: Foe|Encore\n"
            "|-start|p2a: Foe|move: Yawn|[of] p1a: Us\n|turn|2\n");
        CHECK(st.opponentTeam()[0].timers.encoreTurns == 2);  // 3 - 1
        CHECK(st.opponentTeam()[0].timers.yawnTurns == 1);
        st = feed(
            "|-start|p2a: Foe|Salt Cure\n|-start|p2a: Foe|move: Yawn|[of] p1a: Us\n"
            "|switch|p2a: Foe2|Garchomp, L80|100/100\n");
        CHECK(!st.opponentTeam()[0].timers.saltCure && st.opponentTeam()[0].timers.yawnTurns == 0);
        // Toxic: residual ticks served this stay (Poison Heal's heal too);
        // a switch restarts the ramp.
        st = feed(
            "|-status|p2a: Foe|tox\n"
            "|-damage|p2a: Foe|94/100 tox|[from] psn\n|turn|2\n"
            "|-damage|p2a: Foe|82/100 tox|[from] psn\n|turn|3\n");
        CHECK(st.opponentTeam()[0].timers.toxTicks == 2);
        st = feed(
            "|-status|p2a: Foe|tox\n"
            "|-heal|p2a: Foe|100/100 tox|[from] ability: Poison Heal\n|turn|2\n"
            "|switch|p2a: Foe2|Garchomp, L80|100/100\n");
        CHECK(st.opponentTeam()[0].timers.toxTicks == 0);
        // Confusion attempts; recharge.
        st = feed(
            "|-start|p2a: Foe|confusion\n|-activate|p2a: Foe|confusion\n|turn|2\n"
            "|-activate|p2a: Foe|confusion\n");
        CHECK(st.opponentTeam()[0].confused && st.opponentTeam()[0].timers.confusionAttempts == 2);
        st = feed("|move|p2a: Foe|Hyper Beam|p1a: Us\n|-mustrecharge|p2a: Foe\n|turn|2\n");
        CHECK(st.opponentTeam()[0].timers.mustRecharge);
        st = feed(
            "|move|p2a: Foe|Hyper Beam|p1a: Us\n|-mustrecharge|p2a: Foe\n|turn|2\n"
            "|cant|p2a: Foe|recharge\n|turn|3\n");
        CHECK(!st.opponentTeam()[0].timers.mustRecharge);
        // Counters the server hides behind a line or two: the Protect chain,
        // a rampage lock (only once it hits), and weather set between turns.
        st = feed("|move|p2a: Foe|Protect|p2a: Foe\n|-singleturn|p2a: Foe|Protect\n|turn|2\n");
        CHECK(st.opponentTeam()[0].timers.protectCount == 1);
        st = feed("|move|p2a: Foe|Protect|p2a: Foe\n|-singleturn|p2a: Foe|Protect\n|turn|2\n"
                  "|move|p2a: Foe|Protect||[still]\n|-fail|p2a: Foe\n|turn|3\n");
        CHECK(st.opponentTeam()[0].timers.protectCount == 0);  // a failed one is fresh again
        st = feed("|move|p2a: Foe|Outrage|p1a: Us\n|-damage|p1a: Us|50/100\n|turn|2\n");
        CHECK(st.opponentTeam()[0].timers.lockedMove == "outrage");
        st = feed("|move|p2a: Foe|Outrage|p1a: Us\n|-immune|p1a: Us\n|turn|2\n");
        CHECK(st.opponentTeam()[0].timers.lockedMove.empty());
        // Sleep Talk's callee is not our click.
        st = feed("|move|p1a: Us|Sleep Talk|p1a: Us\n"
                  "|move|p1a: Us|Rest||[from] move: Sleep Talk|[still]\n|-fail|p1a: Us\n");
        CHECK(st.ourLastMove() != "rest");
        // OUR side: the same counters, sleep keyed by our request ident.
        st = feed(
            "|move|p1a: Us|Rest|p1a: Us\n|-status|p1a: Us|slp|[from] move: Rest\n|turn|2\n"
            "|cant|p1a: Us|slp\n|turn|3\n"
            "|move|p2a: Foe|Scald|p1a: Us\n|-status|p1a: Us|tox\n"
            "|-damage|p1a: Us|300/320 tox|[from] psn\n");
        CHECK(st.ourSleep("p1: Us").rest && st.ourSleep("p1: Us").failed == 1);
        CHECK(st.ourSleep("p1: Other").failed == 0);
        CHECK(st.ourTimers().cantLastTurn && st.ourTimers().toxTicks == 1);
        st = feed(
            "|move|p2a: Foe|Taunt|p1a: Us\n|-start|p1a: Us|move: Taunt\n"
            "|-start|p1a: Us|Salt Cure\n|turn|2\n");
        CHECK(st.ourTimers().tauntTurns == 2 && st.ourTimers().saltCure);
        st = feed("|-start|p1a: Us|Salt Cure\n|switch|p1a: Us|Garchomp, L80|100/100\n");
        CHECK(!st.ourTimers().saltCure);
    }

    // --- S18: side conditions, weather, terrain and Trick Room count down
    // from the server's durations; a screen that outlives 5 was a Light
    // Clay one (3 left of 8); a revealed / request-known Light Clay starts
    // at 8. ---
    {
        const std::string base =
            ">battle-gen9randombattle-10\n"
            "|player|p1|OurBot|169|\n"
            "|player|p2|Enemy|170|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Grimmsnarl, L82|100/100\n"
            "|turn|1\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        battle::BattleState st = feed(
            "|-sidestart|p2: Enemy|Reflect\n|-sidestart|p2: Enemy|move: Tailwind\n"
            "|-sidestart|p1: OurBot|move: Safeguard\n|-sidestart|p1: OurBot|Mist\n"
            "|-weather|Sandstorm\n|-fieldstart|move: Electric Terrain\n"
            "|-fieldstart|move: Trick Room|[of] p2a: Foe\n");
        CHECK(st.opponentConditions().reflectTurns == 5);
        CHECK(st.opponentConditions().tailwindTurns == 4);
        CHECK(st.ourConditions().safeguard && st.ourConditions().safeguardTurns == 5);
        CHECK(st.ourConditions().mist && st.ourConditions().mistTurns == 5);
        CHECK(st.weatherTurns() == 5 && st.terrainTurns() == 5 && st.trickRoomTurns() == 5);
        st = feed(
            "|-sidestart|p2: Enemy|Reflect\n|-sidestart|p2: Enemy|move: Tailwind\n"
            "|-weather|Sandstorm\n|-fieldstart|move: Electric Terrain\n"
            "|-fieldstart|move: Trick Room|[of] p2a: Foe\n"
            "|turn|2\n|-weather|Sandstorm|[upkeep]\n|turn|3\n");
        CHECK(st.opponentConditions().reflectTurns == 3);
        CHECK(st.opponentConditions().tailwindTurns == 2);
        CHECK(st.weatherTurns() == 3 && st.terrainTurns() == 3 && st.trickRoomTurns() == 3);
        st = feed(
            "|-sidestart|p2: Enemy|Reflect\n|-weather|Sandstorm\n"
            "|-fieldstart|move: Trick Room|[of] p2a: Foe\n"
            "|turn|2\n|turn|3\n|turn|4\n|turn|5\n|-fieldend|move: Trick Room\n"
            "|-weather|none\n|turn|6\n");
        CHECK(st.opponentConditions().reflect && st.opponentConditions().reflectTurns == 3);
        CHECK(!st.trickRoom() && st.trickRoomTurns() == 0);
        CHECK(st.weather().empty() && st.weatherTurns() == 0);
        st = feed(
            "|-sidestart|p2: Enemy|Reflect\n|turn|2\n|turn|3\n|turn|4\n|turn|5\n"
            "|-sideend|p2: Enemy|Reflect\n|turn|6\n");
        CHECK(!st.opponentConditions().reflect && st.opponentConditions().reflectTurns == 0);
        st = feed(
            "|-item|p2a: Foe|Light Clay|[from] ability: Frisk|[of] p1a: Us\n"
            "|-sidestart|p2: Enemy|Reflect\n");
        CHECK(st.opponentConditions().reflectTurns == 8);
        // Ours from the stored request.
        st = feed("");
        battle::Request req;
        battle::TeamSlot slot;
        slot.ident = "p1: Us";
        slot.details = "Blissey, L80";
        slot.condition = "300/320";
        slot.active = true;
        slot.item = "lightclay";
        slot.moves = {"lightscreen", "seismictoss"};
        req.team.push_back(slot);
        req.moves.push_back({"lightscreen", 0, false});
        req.moves.push_back({"seismictoss", 12, false});
        st.setRequest(req);
        CHECK(st.latestRequest() != nullptr && st.latestRequest()->team.size() == 1);
        CHECK(st.ourKnownPp("p1: Us", "lightscreen") == 0);
        CHECK(st.ourKnownPp("p1: Us", "seismictoss") == 12);
        CHECK(st.ourKnownPp("p1: Us", "softboiled") == -1);
        CHECK(st.ourKnownPp("p1: Other", "seismictoss") == -1);
        for (const auto& msg : protocol::parseFrame("|-sidestart|p1: OurBot|Light Screen\n")) {
            st.observe(msg, "ourbot");
        }
        CHECK(st.ourConditions().lightScreenTurns == 8);
    }

    // --- Protocol LOW items: |cant| move-name reveals and the nopp proof;
    // typechange without a types arg; the Sleep Talk callee is not the
    // lastMove; Sticky Web costs 1 PP under Pressure; -invertboost /
    // -swapboost / -copyboost; our Transform and detailschange. ---
    {
        const std::string base =
            ">battle-gen9randombattle-11\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Slowking, L82|100/100\n"
            "|turn|1\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        battle::BattleState st = feed(
            "|cant|p2a: Foe|move: Taunt|Slack Off\n"
            "|turn|2\n|cant|p2a: Foe|nopp|Scald\n");
        CHECK(st.opponentTeam()[0].moves == (std::vector<std::string>{"slackoff", "scald"}));
        CHECK(st.opponentTeam()[0].moveUses == (std::vector<int>{0, 0}));
        CHECK(st.opponentTeam()[0].ppOut == std::vector<std::string>{"scald"});
        st = feed("|-start|p2a: Foe|typechange|[from] ability: Protean\n");
        CHECK(st.opponentTeam()[0].typesOverride.empty());
        st = feed(
            "|move|p2a: Foe|Sleep Talk|p2a: Foe\n"
            "|move|p2a: Foe|Scald|p1a: Us|[from]Sleep Talk\n");
        CHECK(st.opponentTeam()[0].lastMove == "sleeptalk");
        CHECK(st.opponentTeam()[0].moves == (std::vector<std::string>{"sleeptalk", "scald"}));
        st = feed(
            "|-ability|p1a: Us|Pressure\n"
            "|move|p2a: Foe|Sticky Web|p1a: Us\n|move|p2a: Foe|Stealth Rock|p1a: Us\n");
        CHECK(st.opponentTeam()[0].moveUsesPressured == (std::vector<int>{0, 1}));
        st = feed(
            "|-boost|p2a: Foe|atk|2\n|-unboost|p2a: Foe|spe|1\n"
            "|-invertboost|p2a: Foe|[from] move: Topsy-Turvy\n");
        CHECK(st.opponentBoosts().atk == -2 && st.opponentBoosts().spe == 1);
        st = feed(
            "|-boost|p2a: Foe|atk|2\n|-boost|p1a: Us|spa|1\n"
            "|-swapboost|p1a: Us|p2a: Foe|atk, spa|[from] move: Power Swap\n");
        CHECK(st.ourBoosts().atk == 2 && st.ourBoosts().spa == 0);
        CHECK(st.opponentBoosts().atk == 0 && st.opponentBoosts().spa == 1);
        st = feed(
            "|-boost|p2a: Foe|atk|2\n|-boost|p1a: Us|spa|1\n"
            "|-copyboost|p2a: Foe|p1a: Us|[from] move: Psych Up\n");
        CHECK(st.opponentBoosts().atk == 0 && st.opponentBoosts().spa == 1);
        CHECK(st.ourBoosts().spa == 1);
        st = feed(
            "|switch|p1a: Blob|Ditto, L86|100/100\n"
            "|-transform|p1a: Blob|p2a: Foe|[from] ability: Imposter\n");
        CHECK(st.ourTransformedInto() == "Slowking" && st.ourTransformedLevel() == 82);
        st = feed(
            "|switch|p1a: Blob|Ditto, L86|100/100\n"
            "|-transform|p1a: Blob|p2a: Foe|[from] ability: Imposter\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n");
        CHECK(st.ourTransformedInto().empty());
        st = feed(
            "|detailschange|p1a: Us|Terapagos-Terastal, L80\n"
            "|switch|p2a: Blob|Ditto, L86|100/100\n"
            "|-transform|p2a: Blob|p1a: Us|[from] ability: Imposter\n");
        CHECK(st.opponentTeam()[1].transformedInto == "Terapagos-Terastal");
    }

    // --- Step 3 / S8 + S14: a transformed Ditto's announced ability is the
    // copied one (nothing is filed on Ditto's record); a stolen item is held
    // but is not the generated item. ---
    {
        const std::string base =
            ">battle-gen9randombattle-s8\n"
            "|player|p1|OurBot|169|\n"
            "|player|p2|Enemy|170|1200\n"
            "|switch|p1a: Us|Gyarados, L80|100/100\n"
            "|switch|p2a: Foe|Cramorant, L86|100/100\n";
        auto feed = [&](const std::string& extra) {
            battle::BattleState st;
            for (const auto& msg : protocol::parseFrame(base + extra)) {
                st.observe(msg, "ourbot");
            }
            return st;
        };
        battle::BattleState st = feed(
            "|switch|p2a: Blob|Ditto, L87|100/100\n"
            "|-transform|p2a: Blob|p1a: Us|[from] ability: Imposter\n"
            "|-ability|p2a: Blob|Intimidate|boost\n"
            "|-unboost|p1a: Us|atk|1\n");
        CHECK(st.opponentTeam().back().transformedInto == "Gyarados");
        CHECK(st.opponentTeam().back().ability == "imposter");  // Imposter is its own
        // Sourced announcements while transformed: same guard.
        st = feed(
            "|switch|p2a: Blob|Ditto, L87|100/100\n"
            "|-transform|p2a: Blob|p1a: Us|[from] ability: Imposter\n"
            "|-weather|SunnyDay|[from] ability: Drought|[of] p2a: Blob\n");
        CHECK(st.opponentTeam().back().ability == "imposter");
        // Mutation control: an untransformed mon still files its announcement.
        st = feed("|-ability|p2a: Foe|Gulp Missile\n");
        CHECK(st.opponentTeam()[0].ability == "gulpmissile");
        // S14: Magician / Thief.
        st = feed("|-item|p2a: Foe|Leftovers|[from] ability: Magician|[of] p1a: Us\n");
        CHECK(st.opponentTeam()[0].item == "leftovers");
        CHECK(st.opponentTeam()[0].originalItem.empty());
        CHECK(st.opponentTeam()[0].itemSwapped);
        st = feed("|-item|p2a: Foe|Leftovers|[from] move: Thief|[of] p1a: Us\n");
        CHECK(st.opponentTeam()[0].originalItem.empty());
        // Mutation control: a Frisked item IS the generated one.
        st = feed("|-item|p2a: Foe|Leftovers|[from] ability: Frisk|[of] p1a: Us\n");
        CHECK(st.opponentTeam()[0].originalItem == "leftovers");
        // S13 flag: Stealth Rock on entry vs Spikes only.
        st = feed(
            "|-sidestart|p2: Enemy|Spikes\n"
            "|switch|p2a: T|Tornadus-Therian, L79|100/100\n");
        CHECK(st.opponentTeam().back().enteredWithHazards);
        CHECK(!st.opponentTeam().back().enteredWithStealthRock);
        st = feed(
            "|-sidestart|p2: Enemy|move: Stealth Rock\n"
            "|switch|p2a: T|Tornadus-Therian, L79|100/100\n");
        CHECK(st.opponentTeam().back().enteredWithStealthRock);
        // S6 flag: Booster popped this stay, cleared on switch-out.
        st = feed(
            "|switch|p2a: T|Great Tusk, L77|100/100\n"
            "|-enditem|p2a: T|Booster Energy\n");
        CHECK(st.opponentTeam().back().boosterPoppedThisStay);
        st = feed(
            "|switch|p2a: T|Great Tusk, L77|100/100\n"
            "|-enditem|p2a: T|Booster Energy\n"
            "|switch|p2a: Foe|Cramorant, L86|100/100\n");
        CHECK(!st.opponentTeam().back().boosterPoppedThisStay);
        CHECK(st.opponentTeam().back().lastItem == "boosterenergy");
    }

    return finishSuite("battle-state");
}
