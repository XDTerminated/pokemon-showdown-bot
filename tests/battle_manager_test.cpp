// BattleManager without a server (Step 4 Q18): the room lifecycle a real
// session exercises — |init| opens a battle, |deinit| closes it, and lines
// for a closed room must neither resurrect it nor crash. The manager is
// built on a ShowdownClient that is never connected; every send it makes
// lands in the client's outbound queue and is dropped when the client is
// destroyed.
#include "battle/battle_manager.h"

#include <cstdio>
#include <string>

#include "check.h"
#include "net/showdown_client.h"
#include "protocol/message.h"
#include "util/config.h"

namespace {

void feed(battle::BattleManager& bm, const std::string& frame) {
    for (const auto& msg : protocol::parseFrame(frame)) bm.handleMessage(msg);
}

}  // namespace

TEST_CASE(roomLifecycle_initDeinitTombstone) {
    Config cfg;
    cfg.username = "OurBot";
    cfg.agent = "random";  // no search: the choice worker answers instantly
    cfg.max_battles = 1;
    cfg.ladder = false;
    cfg.set_timer = false;
    net::ShowdownClient client("wss://127.0.0.1:1/showdown/websocket", false);
    battle::BattleManager bm(client, cfg, testDex());
    CHECK(bm.idle());
    CHECK(!bm.done());

    const std::string room = ">battle-gen9randombattle-7\n";
    feed(bm, room + "|init|battle\n|title|OurBot vs. Foe\n|player|p1|OurBot|169|1300\n");
    CHECK(!bm.idle());  // a live battle

    // The room closes: the battle is finished, counted, and tombstoned.
    feed(bm, room + "|win|Foe\n");
    feed(bm, room + "|deinit|\n");
    CHECK(bm.idle());
    CHECK(bm.done());  // max_battles reached with nothing live

    // A straggler for the closed room (a late |request| or |turn|) must not
    // reopen it or throw out of the handler.
    feed(bm, room + "|turn|12\n|request|{\"rqid\":3,\"wait\":true}\n");
    CHECK(bm.idle());
    CHECK(bm.done());
    // Unknown-room lines are ignored the same way.
    feed(bm, ">battle-gen9randombattle-999\n|turn|1\n");
    CHECK(bm.idle());
    bm.tick();  // nothing pending: a no-op
    CHECK(bm.idle());
}

int main(int argc, char** argv) {
    std::optional<data::Dex> dexOpt = loadDexOrFail(argc, argv);
    if (!dexOpt) return 1;
    g_testDex = &*dexOpt;
    return runRegisteredCases("battle-manager", argc, argv);
}
