#include "battle/request.h"

#include <iostream>

#include <nlohmann/json.hpp>

namespace battle {

std::optional<Request> Request::parse(const std::string& json) {
    auto j = nlohmann::json::parse(json, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        std::cerr << "[battle] Unparseable request JSON: " << json << "\n";
        return std::nullopt;
    }

    // allow_exceptions=false only covers the parse itself; typed access below
    // (get<bool>, value() with a mismatched field type) still throws, and this
    // runs on the websocket thread — a schema surprise must not take the
    // process down, just drop the request like malformed JSON does.
    try {
        Request req;
        req.rqid = j.value("rqid", 0);
        req.wait = j.value("wait", false);
        req.teamPreview = j.value("teamPreview", false);

        if (j.contains("forceSwitch") && j["forceSwitch"].is_array() && !j["forceSwitch"].empty()) {
            req.forceSwitch = j["forceSwitch"][0].get<bool>();
        }

        if (j.contains("active") && j["active"].is_array() && !j["active"].empty()) {
            const auto& active = j["active"][0];
            // maybeTrapped is a hint, not a lock (S15): kept apart so the
            // agent may still try the switch and "forced: only move" cannot
            // fire from it.
            req.trapped = active.value("trapped", false);
            req.maybeTrapped = active.value("maybeTrapped", false);
            // canTerastallize is the tera type as a string when available
            if (active.contains("canTerastallize") && active["canTerastallize"].is_string()) {
                req.teraType = active["canTerastallize"].get<std::string>();
            }
            for (const auto& m : active.value("moves", nlohmann::json::array())) {
                MoveOption move;
                move.id = m.value("id", "");
                move.pp = m.value("pp", 1);
                move.disabled = m.value("disabled", false);
                req.moves.push_back(std::move(move));
            }
        }

        if (j.contains("side") && j["side"].contains("pokemon")) {
            for (const auto& p : j["side"]["pokemon"]) {
                TeamSlot slot;
                slot.ident = p.value("ident", "");
                slot.details = p.value("details", "");
                slot.condition = p.value("condition", "");
                slot.active = p.value("active", false);
                slot.item = p.value("item", "");
                slot.baseAbility = p.value("baseAbility", "");
                slot.ability = p.value("ability", slot.baseAbility);
                slot.teraType = p.value("teraType", "");
                slot.terastallized = !p.value("terastallized", std::string()).empty();
                slot.reviving = p.value("reviving", false);
                if (slot.reviving) req.reviving = true;
                if (p.contains("stats")) {
                    const auto& st = p["stats"];
                    slot.stats = {st.value("atk", 0), st.value("def", 0), st.value("spa", 0),
                                  st.value("spd", 0), st.value("spe", 0)};
                }
                if (p.contains("moves") && p["moves"].is_array()) {
                    for (const auto& m : p["moves"]) {
                        if (m.is_string()) slot.moves.push_back(m.get<std::string>());
                    }
                }
                req.team.push_back(std::move(slot));
            }
        }
        return req;
    } catch (const nlohmann::json::exception& e) {
        std::cerr << "[battle] Request JSON schema surprise (" << e.what() << "): " << json << "\n";
        return std::nullopt;
    }
}

}  // namespace battle
