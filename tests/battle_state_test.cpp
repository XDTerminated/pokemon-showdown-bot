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

    if (failures == 0) {
        std::printf("OK: all battle-state checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
