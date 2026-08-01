#include "battle/battle_state.h"

#include "util/ids.h"

namespace battle {

namespace {

// "p2a: Skarmory" -> {"p2", "Skarmory"}. Position letters (a/b) only matter
// in doubles; we play singles.
struct Ident {
    std::string side;
    std::string nickname;
};

Ident parseIdent(const std::string& identArg) {
    Ident id;
    size_t colon = identArg.find(':');
    if (colon == std::string::npos) return id;
    id.side = identArg.substr(0, 2);  // "p1"/"p2"
    size_t nameStart = colon + 1;
    while (nameStart < identArg.size() && identArg[nameStart] == ' ') ++nameStart;
    id.nickname = identArg.substr(nameStart);
    return id;
}

std::string speciesFromDetails(const std::string& details) {
    size_t comma = details.find(',');
    return comma == std::string::npos ? details : details.substr(0, comma);
}

}  // namespace

int ObservedPokemon::hpPercent() const {
    if (fainted) return 0;
    size_t slash = condition.find('/');
    if (slash == std::string::npos) return condition.rfind("0", 0) == 0 ? 0 : 100;
    int num = std::atoi(condition.c_str());
    int den = std::atoi(condition.c_str() + slash + 1);
    return den > 0 ? (num * 100) / den : 100;
}

void BattleState::observe(const protocol::Message& msg, const std::string& ourUserId) {
    const auto& args = msg.args;

    if (msg.type == "player") {
        // |player|p1|username|avatar|rating
        if (args.size() > 1 && util::toId(args[1]) == ourUserId) ourSide_ = args[0];
        return;
    }

    if (args.empty() || !isOpponent(args[0])) return;

    if (msg.type == "switch" || msg.type == "drag" || msg.type == "replace") {
        // |switch|p2a: Nick|Great Tusk, L77|100/100
        for (auto& mon : opponents_) mon.active = false;
        ObservedPokemon* mon = upsertOpponent(args[0], args.size() > 1 ? args[1] : "");
        if (args.size() > 2) mon->condition = args[2];
        mon->active = true;
    } else if (msg.type == "detailschange" || msg.type == "-formechange") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->details = args[1];
            mon->species = speciesFromDetails(args[1]);
        }
    } else if (msg.type == "move") {
        // |move|p2a: Nick|Knock Off|p1a: Us
        ObservedPokemon* mon = findOpponent(args[0]);
        if (mon && args.size() > 1) {
            const std::string moveId = util::toId(args[1]);
            bool known = false;
            for (const auto& m : mon->moves) {
                if (m == moveId) { known = true; break; }
            }
            if (!known) mon->moves.push_back(moveId);
        }
    } else if (msg.type == "-ability") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->ability = util::toId(args[1]);
        }
    } else if (msg.type == "-item") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->item = util::toId(args[1]);
        }
    } else if (msg.type == "-enditem") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->lastItem = util::toId(args[1]);
            mon->item.clear();
        }
    } else if (msg.type == "-damage" || msg.type == "-heal" || msg.type == "-sethp") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->condition = args[1];
        }
    } else if (msg.type == "-status") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->status = args[1];
        }
    } else if (msg.type == "-curestatus") {
        if (ObservedPokemon* mon = findOpponent(args[0])) mon->status.clear();
    } else if (msg.type == "-terastallize") {
        if (ObservedPokemon* mon = findOpponent(args[0]); mon && args.size() > 1) {
            mon->teraType = args[1];
        }
    } else if (msg.type == "faint") {
        if (ObservedPokemon* mon = findOpponent(args[0])) {
            mon->fainted = true;
            mon->active = false;
            mon->condition = "0 fnt";
        }
    }
}

const ObservedPokemon* BattleState::opponentActive() const {
    for (const auto& mon : opponents_) {
        if (mon.active) return &mon;
    }
    return nullptr;
}

bool BattleState::isOpponent(const std::string& identArg) const {
    if (ourSide_.empty() || identArg.size() < 2 || identArg[0] != 'p') return false;
    return identArg.substr(0, 2) != ourSide_;
}

ObservedPokemon* BattleState::upsertOpponent(const std::string& identArg,
                                             const std::string& details) {
    const std::string nickname = parseIdent(identArg).nickname;
    auto it = byNickname_.find(nickname);
    if (it != byNickname_.end()) {
        ObservedPokemon* mon = &opponents_[it->second];
        if (!details.empty()) {
            mon->details = details;
            mon->species = speciesFromDetails(details);
        }
        return mon;
    }
    ObservedPokemon mon;
    mon.details = details;
    mon.species = speciesFromDetails(details);
    opponents_.push_back(std::move(mon));
    byNickname_[nickname] = opponents_.size() - 1;
    return &opponents_.back();
}

ObservedPokemon* BattleState::findOpponent(const std::string& identArg) {
    auto it = byNickname_.find(parseIdent(identArg).nickname);
    return it == byNickname_.end() ? nullptr : &opponents_[it->second];
}

}  // namespace battle
