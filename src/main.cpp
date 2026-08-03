#include <atomic>
#include <chrono>
#include <csignal>
#include <fstream>
#include <iostream>
#include <thread>

#include <ixwebsocket/IXNetSystem.h>

#include "battle/battle_manager.h"
#include "data/dex.h"
#include "net/login.h"
#include "net/showdown_client.h"
#include "util/config.h"

namespace {

std::atomic<bool> g_running{true};

void handleSignal(int) {
    g_running = false;
}

}  // namespace

int main(int argc, char** argv) {
    // Flush every line so logs survive redirection and abrupt shutdown.
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;

    const std::string configPath = argc > 1 ? argv[1] : "config/config.json";

    Config cfg;
    try {
        cfg = Config::load(configPath);
    } catch (const std::exception& e) {
        std::cerr << "[config] " << e.what() << "\n";
        return 1;
    }

    data::Dex dex;
    try {
        dex = data::Dex::load(cfg.data_dir);
    } catch (const std::exception& e) {
        std::cerr << "[data] " << e.what() << "\n";
        return 1;
    }
    std::cout << "[data] Loaded " << dex.speciesCount() << " species, " << dex.moveCount()
              << " moves, " << dex.randbatsCount() << " randbats sets, " << dex.itemCount()
              << " items, " << dex.abilityCount() << " abilities\n";

    ix::initNetSystem();  // WSAStartup on Windows

    net::ShowdownClient client(cfg.server_url, cfg.insecure_tls);

    battle::BattleManager battles(client, cfg, dex);

    // The server re-sends |updateuser| on idle-status changes, renames, etc.,
    // so post-login actions must only run once per login handshake.
    bool loggedIn = false;

    client.setMessageHandler([&](const protocol::Message& msg) {
        if (cfg.log_protocol) {
            std::cout << (msg.room.empty() ? "" : "[" + msg.room + "] ") << msg.raw << "\n";
        }
        if (msg.type == "popup") {
            // Server-side rejections (bad challenge, rate limit, ...) arrive as popups.
            std::cerr << "[server] " << protocol::joinArgs(msg.args) << "\n";
        } else if (msg.type == "pm" && msg.args.size() > 2 &&
                   msg.args[2].rfind("/error", 0) == 0) {
            // Command failures are delivered as PMs from the server user (~).
            std::cerr << "[server] " << protocol::joinArgs(msg.args, 2) << "\n";
        }

        battles.handleMessage(msg);

        if (msg.type == "challstr") {
            loggedIn = false;  // a challstr means a fresh connection/handshake
            // The challstr itself contains '|', so rejoin the args.
            const std::string challstr = protocol::joinArgs(msg.args);
            std::cout << "[login] Received challstr, logging in as " << cfg.username << "...\n";
            if (cfg.local) {
                // Local server started with --no-security: names are trusted
                // without an assertion, so skip the login-server round trip.
                client.sendRaw("|/trn " + cfg.username + ",0");
                return;
            }
            auto assertion = net::fetchAssertion(cfg, challstr);
            if (!assertion) {
                std::cerr << "[login] Could not obtain a login assertion; giving up.\n";
                g_running = false;
                return;
            }
            client.sendRaw("|/trn " + cfg.username + ",0," + *assertion);
        } else if (msg.type == "updateuser") {
            // |updateuser|USER|NAMED|AVATAR|SETTINGS — NAMED is "1" once we're logged in.
            const bool named = msg.args.size() > 1 && msg.args[1] == "1";
            if (named && !loggedIn) {
                loggedIn = true;
                std::cout << "[login] Logged in. Connection is fully up.\n";
                if (!cfg.avatar.empty()) {
                    client.sendGlobal("/avatar " + cfg.avatar);
                }
                battles.onLoggedIn();
            }
        } else if (msg.type == "nametaken") {
            std::cerr << "[login] Name rejected: " << msg.raw << "\n";
            g_running = false;
        }
    });

    std::signal(SIGINT, handleSignal);
    client.connect();

    while (g_running && !battles.done()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        battles.tick();  // choice watchdog: resend a throttled-away /choose
        // Graceful stop: once stop.grind exists and all battles have finished,
        // exit without abandoning anyone mid-game.
        if (battles.idle() && std::ifstream("stop.grind").good()) {
            std::cout << "[battle] stop.grind honored; exiting after live games finished\n";
            break;
        }
    }
    if (battles.done()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));  // let /leave flush
    }

    std::cout << "Shutting down...\n";
    client.close();
    ix::uninitNetSystem();
    return 0;
}
