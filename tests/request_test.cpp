// Request::parse: every |request| shape the server sends us, plus the
// malformed ones it must survive (it runs on the websocket thread).
#include <cstdio>
#include <string>

#include "battle/request.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

namespace {

const char* kSide =
    "\"side\":{\"name\":\"OurBot\",\"id\":\"p1\",\"pokemon\":["
    "{\"ident\":\"p1: Pikachu\",\"details\":\"Pikachu, L93, M\",\"condition\":\"211/250 par\","
    "\"active\":true,\"stats\":{\"atk\":150,\"def\":120,\"spa\":140,\"spd\":130,\"spe\":210},"
    "\"moves\":[\"thunderbolt\",\"voltswitch\",\"surf\",\"nuzzle\"],\"baseAbility\":\"static\","
    "\"item\":\"lightball\",\"ability\":\"static\",\"teraType\":\"Electric\",\"terastallized\":\"\"},"
    "{\"ident\":\"p1: Blissey\",\"details\":\"Blissey, L80, F\",\"condition\":\"0 fnt\","
    "\"active\":false,\"stats\":{\"atk\":50,\"def\":60,\"spa\":150,\"spd\":250,\"spe\":120},"
    "\"moves\":[\"softboiled\",\"seismictoss\",\"stealthrock\",\"toxic\"],"
    "\"baseAbility\":\"naturalcure\",\"item\":\"leftovers\",\"ability\":\"naturalcure\","
    "\"teraType\":\"Ghost\",\"terastallized\":\"Ghost\"}]}";

std::string withSide(const std::string& head) {
    return "{" + head + "," + kSide + ",\"rqid\":7}";
}

}  // namespace

int main() {
    // --- Wait request: the opponent is choosing; nothing to do. ---
    {
        auto req = battle::Request::parse(withSide("\"wait\":true"));
        CHECK(req.has_value());
        CHECK(req->wait);
        CHECK(!req->forceSwitch);
        CHECK(req->rqid == 7);
        CHECK(req->moves.empty());
        CHECK(req->team.size() == 2);
    }

    // --- Force switch: our active fainted (or was pivoted out). ---
    {
        auto req = battle::Request::parse(withSide("\"forceSwitch\":[true]"));
        CHECK(req.has_value());
        CHECK(req->forceSwitch);
        CHECK(!req->wait);
        CHECK(!req->reviving);
        CHECK(req->moves.empty());
    }

    // --- Move request with the full active block: trapped/maybeTrapped and
    // canTerastallize in its three shapes (absent / false / type string). ---
    {
        const std::string active =
            "\"active\":[{\"moves\":[{\"move\":\"Thunderbolt\",\"id\":\"thunderbolt\","
            "\"pp\":24,\"maxpp\":24,\"target\":\"normal\",\"disabled\":false},"
            "{\"move\":\"Volt Switch\",\"id\":\"voltswitch\",\"pp\":0,\"maxpp\":32,"
            "\"target\":\"normal\",\"disabled\":true}]";
        auto req = battle::Request::parse(withSide(active + "}]"));
        CHECK(req.has_value());
        CHECK(req->moves.size() == 2);
        CHECK(req->moves[0].id == "thunderbolt" && req->moves[0].name == "Thunderbolt");
        CHECK(req->moves[0].pp == 24 && !req->moves[0].disabled);
        CHECK(req->moves[1].pp == 0 && req->moves[1].disabled);
        CHECK(!req->trapped);
        CHECK(req->teraType.empty());  // canTerastallize absent

        req = battle::Request::parse(withSide(active + ",\"canTerastallize\":false}]"));
        CHECK(req.has_value());
        CHECK(req->teraType.empty());  // false: tera already spent

        req = battle::Request::parse(withSide(active + ",\"canTerastallize\":\"Electric\"}]"));
        CHECK(req.has_value());
        CHECK(req->teraType == "Electric");

        req = battle::Request::parse(withSide(active + ",\"trapped\":true}]"));
        CHECK(req.has_value() && req->trapped);
        req = battle::Request::parse(withSide(active + ",\"maybeTrapped\":true}]"));
        CHECK(req.has_value() && req->trapped);
    }

    // --- Struggle: the only move, no pp field, must read as usable. ---
    {
        auto req = battle::Request::parse(withSide(
            "\"active\":[{\"moves\":[{\"move\":\"Struggle\",\"id\":\"struggle\"}]}]"));
        CHECK(req.has_value());
        CHECK(req->moves.size() == 1);
        CHECK(req->moves[0].id == "struggle");
        CHECK(req->moves[0].pp == 1 && !req->moves[0].disabled);
    }

    // --- Team slots: identity, HP, status, fainted, tera flags, stats. ---
    {
        auto req = battle::Request::parse(withSide("\"wait\":true"));
        CHECK(req.has_value());
        const auto& pika = req->team[0];
        CHECK(pika.ident == "p1: Pikachu");
        CHECK(pika.speciesName() == "Pikachu" && pika.level() == 93);
        CHECK(pika.currentHp() == 211 && pika.maxHp() == 250);
        CHECK(pika.statusToken() == "par");
        CHECK(!pika.fainted() && pika.active);
        CHECK(pika.moves.size() == 4 && pika.moves[3] == "nuzzle");
        CHECK(pika.item == "lightball" && pika.ability == "static");
        CHECK(pika.teraType == "Electric" && !pika.terastallized);
        CHECK(pika.stats.spe == 210 && pika.stats.atk == 150);
        const auto& bliss = req->team[1];
        CHECK(bliss.fainted() && bliss.statusToken().empty());
        CHECK(bliss.currentHp() == 0 && bliss.maxHp() == 0);
        CHECK(bliss.terastallized);
        // The shared fainted rule covers the bare "0" a fixture might carry.
        CHECK(battle::isFaintedCondition("0 fnt"));
        CHECK(battle::isFaintedCondition("0"));
        CHECK(!battle::isFaintedCondition("0/100"));
        CHECK(!battle::isFaintedCondition("100/100"));
    }

    // --- Malformed JSON: nullopt, never a throw (websocket thread). ---
    {
        CHECK(!battle::Request::parse("{\"rqid\":").has_value());
        CHECK(!battle::Request::parse("").has_value());
        CHECK(!battle::Request::parse("[1,2,3]").has_value());
        CHECK(!battle::Request::parse("null").has_value());
        // Schema surprises: typed access on the wrong type must not throw.
        CHECK(!battle::Request::parse("{\"rqid\":1,\"forceSwitch\":[\"yes\"]}").has_value());
        CHECK(!battle::Request::parse(
                   "{\"rqid\":1,\"active\":[{\"moves\":[{\"id\":5}]}]}")
                   .has_value());
    }

    // --- Revival Blessing: the forced switch is a REVIVE; only fainted
    // slots are legal, flagged per slot and summarized on the request. ---
    {
        const std::string side =
            "\"side\":{\"name\":\"OurBot\",\"id\":\"p1\",\"pokemon\":["
            "{\"ident\":\"p1: Pawmot\",\"details\":\"Pawmot, L79\",\"condition\":\"200/250\","
            "\"active\":true,\"moves\":[\"revivalblessing\"],\"reviving\":true},"
            "{\"ident\":\"p1: Blissey\",\"details\":\"Blissey, L80\",\"condition\":\"0 fnt\","
            "\"active\":false,\"moves\":[\"softboiled\"]}]}";
        auto req = battle::Request::parse("{\"forceSwitch\":[true]," + side + ",\"rqid\":9}");
        CHECK(req.has_value());
        CHECK(req->forceSwitch);
        CHECK(req->reviving);
        CHECK(req->team[0].reviving && !req->team[1].reviving);
        // A plain force switch carries no reviving flag anywhere.
        req = battle::Request::parse(withSide("\"forceSwitch\":[true]"));
        CHECK(req.has_value() && !req->reviving && !req->team[0].reviving);
    }

    if (failures == 0) {
        std::printf("OK: all request checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
