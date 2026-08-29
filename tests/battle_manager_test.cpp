// BattleManager without a server (Step 4 Q18): the room lifecycle a real
// session exercises — |init| opens a battle, |deinit| closes it, and lines
// for a closed room must neither resurrect it nor crash. The manager is
// built on a ShowdownClient that is never connected; every send it makes
// lands in the client's outbound queue and is dropped when the client is
// destroyed.
#include "battle/battle_manager.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "check.h"
#include "net/login_session.h"
#include "net/showdown_client.h"
#include "protocol/message.h"
#include "util/config.h"

namespace {

void feed(battle::BattleManager& bm, const std::string& frame) {
    for (const auto& msg : protocol::parseFrame(frame)) bm.handleMessage(msg);
}

void feed(net::LoginSession& session, const std::string& frame) {
    for (const auto& msg : protocol::parseFrame(frame)) session.handleMessage(msg);
}

int count(const std::vector<std::string>& sent, const std::string& line) {
    return static_cast<int>(std::count(sent.begin(), sent.end(), line));
}

}  // namespace

// The login state machine after a connection drop (2026-08-28 paired run):
// the reconnected socket's challstr must run the whole handshake again
// (/trn, then |updateuser| NAMED fires the logged-in hook a second time),
// and a repeated |updateuser| within one session must not.
TEST_CASE(loginSession_reloginAfterConnectionLoss) {
    std::vector<std::string> trns;
    int logins = 0;
    net::LoginSession session(
        3, 60, "OurBot",
        [&](const std::string& challstr) {
            trns.push_back(challstr);
            return true;
        },
        [&] { ++logins; });
    CHECK(!session.loggedIn());
    feed(session, "|challstr|4|abc\n");
    CHECK(trns == std::vector<std::string>({"4|abc"}));
    feed(session, "|updateuser| OurBot|1|102|{}\n");
    CHECK(session.loggedIn() && logins == 1 && session.logins() == 1);
    feed(session, "|updateuser| OurBot|1|102|{}\n");  // idle-status echo
    CHECK(logins == 1);

    // The socket drops and comes back: a fresh challstr, a fresh /trn, and
    // the logged-in hook again (that is what resumes the ladder search).
    session.onConnectionLost();
    CHECK(!session.loggedIn());
    feed(session, "|challstr|4|def\n");
    CHECK(trns.size() == 2 && trns.back() == "4|def");
    feed(session, "|updateuser| OurBot|1|102|{}\n");
    CHECK(session.loggedIn() && logins == 2 && session.logins() == 2);

    // A failed assertion fetch on the reconnect challstr schedules a paced
    // retry (budget 3) instead of giving up; poll() before it is due is a no-op.
    net::LoginSession flaky(2, 60, "OurBot", [&](const std::string&) { return false; }, [&] {});
    CHECK(flaky.handleMessage(protocol::parseFrame("|challstr|4|ghi\n")[0]));   // attempt 1
    CHECK(flaky.poll());                                                        // not due yet
    CHECK(flaky.handleMessage(protocol::parseFrame("|challstr|4|jkl\n")[0]));   // attempt 2
    CHECK(!flaky.handleMessage(protocol::parseFrame("|challstr|4|mno\n")[0]));  // budget spent
    // Permanent rejections give up at once.
    CHECK(!session.handleMessage(
        protocol::parseFrame("|nametaken|OurBot|This name is registered.\n")[0]));
}

// The manager across a drop: the search/accept state of the dead session is
// forgotten, every room live at the drop is re-joined, a room that answers
// stays live, one that stays silent past the grace is abandoned (tombstoned,
// not counted), and the ladder search resumes up to the concurrency target
// -- the step that never happened on 2026-08-28 (live_ stayed pinned at 2).
TEST_CASE(reconnect_reloginRefillsSearchAndAbandonsSilentRooms) {
    Config cfg;
    cfg.username = "OurBot";
    cfg.format = "gen9randombattle";
    cfg.agent = "random";
    cfg.max_battles = 6;
    cfg.concurrent_battles = 2;
    cfg.ladder = true;
    cfg.set_timer = false;
    net::ShowdownClient client("wss://127.0.0.1:1/showdown/websocket", false);
    std::vector<std::string> sent;
    client.setSendObserver([&](const std::string& line) { sent.push_back(line); });
    battle::BattleManager bm(client, cfg, testDex());
    bm.setReconnectGrace(std::chrono::milliseconds(0));
    const std::string search = "|/search gen9randombattle";

    bm.onLoggedIn();
    CHECK(count(sent, search) == 1);
    const std::string roomA = "battle-gen9randombattle-7";
    const std::string roomB = "battle-gen9randombattle-8";
    const std::string head = "|init|battle\n|title|OurBot vs. Foe\n|player|p1|OurBot|169|1300\n";
    feed(bm, ">" + roomA + "\n" + head);  // consumes the search; refills (1 live < 2)
    CHECK(count(sent, search) == 2);
    feed(bm, ">" + roomB + "\n" + head);  // at the target: no third search
    CHECK(count(sent, search) == 2);
    CHECK(!bm.idle());

    // The socket drops with both rooms live, then the re-login handshake.
    bm.onConnectionLost();
    bm.tick();  // watchdog muted while disconnected: nothing goes out
    CHECK(count(sent, search) == 2);
    bm.onLoggedIn();
    CHECK(count(sent, "|/join " + roomA) == 1);
    CHECK(count(sent, "|/join " + roomB) == 1);
    CHECK(count(sent, search) == 2);  // both rooms still count as live

    // Room A answers the re-join (the server re-|init|s a running battle);
    // room B never does and is abandoned at the (zero) grace.
    feed(bm, ">" + roomA + "\n|init|battle\n");
    bm.tick();
    CHECK(!bm.idle());                // A is live
    CHECK(count(sent, search) == 3);  // ...and the refill searched for B's slot
    // B is tombstoned: a straggler neither resurrects it nor throws.
    feed(bm, ">" + roomB + "\n|turn|9\n|request|{\"rqid\":3,\"wait\":true}\n");
    CHECK(count(sent, search) == 3);
    // The abandoned room was not counted as played: finishing A makes 1.
    feed(bm, ">" + roomA + "\n|win|Foe\n");
    CHECK(bm.idle());
    CHECK(!bm.done());
    CHECK(count(sent, search) == 3);  // search #3 is still pending: no duplicate
}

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
