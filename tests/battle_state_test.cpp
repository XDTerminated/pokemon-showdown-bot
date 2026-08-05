// Feeds a scripted battle log through BattleState and checks what got tracked.
#include <cstdio>
#include <string>

#include "battle/battle_state.h"
#include "protocol/message.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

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
        battle::BattleState st =
            feed("|move|p1a: Us|Volt Switch|p2a: Foe\n|-immune|p2a: Foe\n");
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
        CHECK(st.opponentBoosts().atk == 2);   // positives survive White Herb
        CHECK(st.opponentBoosts().spe == 2);
        CHECK(st.opponentBoosts().def == 0);   // the negative is cleared

        st = feed(
            "|faint|p2a: Foe\n"
            "|switch|p2a: Blob|Ditto, L86|100/100\n"
            "|faint|p2a: Blob\n"
            "|switch|p2a: Foe|Blastoise, L82|50/100\n");  // Revival Blessing
        CHECK(!st.opponentTeam()[0].fainted);
        CHECK(st.opponentTeam()[0].hpPercent() == 50);
    }

    // --- Opponent action log: every |move| and every |switch| is one logged
    // decision; |drag| is phaze-forced and must NOT log; a switch replacing
    // their FAINTED active is flagged afterOwnFaint (rule-forced, not a
    // pivot read). ---
    {
        const std::string script =
            ">battle-gen9randombattle-3\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Pikachu, L93|100/100\n"
            "|switch|p2a: A|Great Tusk, L77|100/100\n"      // 0: lead switch
            "|turn|1\n"
            "|move|p1a: Us|Surf|p2a: A\n"                   // ours: never logged
            "|move|p2a: A|Headlong Rush|p1a: Us\n"          // 1: move
            "|turn|2\n"
            "|switch|p2a: B|Iron Valiant, L77|100/100\n"    // 2: voluntary (A stood)
            "|turn|3\n"
            "|move|p2a: B|Swords Dance|p2a: B\n"            // 3: move
            "|turn|4\n"
            "|switch|p2a: A|Great Tusk, L77|100/100\n"      // 4: voluntary (B stood)
            "|turn|5\n"
            "|move|p2a: A|Knock Off|p1a: Us\n"              // 5: move
            "|faint|p2a: A\n"
            "|switch|p2a: B|Iron Valiant, L77|100/100\n"    // 6: post-faint (forced)
            "|turn|6\n"
            "|move|p2a: B|Moonblast|p1a: Us\n"              // 7: move
            "|faint|p2a: B\n"
            "|switch|p2a: C|Skarmory, L80|100/100\n"        // 8: post-faint (forced)
            "|turn|7\n"
            "|drag|p2a: D|Corviknight, L80|100/100\n"       // phazed in: NOT logged
            "|switch|p1a: Us|Blissey, L80|100/100\n";       // ours: never logged
        battle::BattleState st;
        for (const auto& msg : protocol::parseFrame(script)) {
            st.observe(msg, "ourbot");
        }
        const auto& log = st.oppActionLog();
        CHECK(log.size() == 9);  // 4 moves + 5 switches; drag and our lines absent
        int voluntary = 0, postFaint = 0, moves = 0;
        for (const auto& rec : log) {
            if (!rec.isSwitch) ++moves;
            else if (rec.afterOwnFaint) ++postFaint;
            else ++voluntary;
        }
        CHECK(moves == 4);
        CHECK(voluntary == 3);
        CHECK(postFaint == 2);
        // Per-record flags and payloads, in decision order.
        CHECK(log[0].isSwitch && !log[0].afterOwnFaint && log[0].turn == 0);
        CHECK(!log[1].isSwitch && log[1].moveId == "headlongrush" && log[1].turn == 1);
        CHECK(log[2].isSwitch && !log[2].afterOwnFaint);
        CHECK(!log[3].isSwitch && log[3].moveId == "swordsdance");
        CHECK(log[4].isSwitch && !log[4].afterOwnFaint);
        CHECK(log[6].isSwitch && log[6].afterOwnFaint);   // A fainted first
        CHECK(!log[7].isSwitch && log[7].moveId == "moonblast");
        CHECK(log[8].isSwitch && log[8].afterOwnFaint);   // B fainted first
        // Decision context: both actives at record time. A switch records the
        // OUTGOING mon (the one that decided to leave); post-faint records
        // have no outgoing active (empty). Ours is tracked from our own
        // |switch| details throughout.
        CHECK(log[0].ourActiveSpecies == "Pikachu");
        CHECK(log[0].theirActiveSpecies.empty());         // lead: nobody out yet
        CHECK(log[1].ourActiveSpecies == "Pikachu" &&
              log[1].theirActiveSpecies == "Great Tusk");
        CHECK(log[2].theirActiveSpecies == "Great Tusk"); // A decided to leave
        CHECK(log[3].theirActiveSpecies == "Iron Valiant");
        CHECK(log[4].theirActiveSpecies == "Iron Valiant");
        CHECK(log[6].theirActiveSpecies.empty());         // post-faint: no context
        CHECK(log[7].ourActiveSpecies == "Pikachu" &&
              log[7].theirActiveSpecies == "Iron Valiant");
        CHECK(log[8].theirActiveSpecies.empty());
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
        battle::BattleState st =
            feed("|-start|p2a: Foe|typechange|Ice|[from] ability: Protean\n");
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

    if (failures == 0) {
        std::printf("OK: all battle-state checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
