#pragma once

// The protocol's tiny field grammars, parsed in ONE place (Q11): the
// `details` string ("Great Tusk, L77, M") and the `condition` string
// ("62/100 par", "0 fnt"). Request slots, observed opponent mons, the
// battle-state observer and the replay tools all read through these.

#include <string>
#include <string_view>

#include "util/parse.h"

namespace battle {

// "Pikachu, L82, M" -> "Pikachu".
inline std::string speciesFromDetails(const std::string& details) {
    const size_t comma = details.find(',');
    return comma == std::string::npos ? details : details.substr(0, comma);
}

// "Pikachu, L82, M" -> 82; no L token = level 100.
inline int levelFromDetails(const std::string& details) {
    const size_t pos = details.find(", L");
    return pos == std::string::npos ? 100
                                    : util::parseInt(std::string_view(details).substr(pos + 3));
}

// "45/100 par" -> "par"; "100/100" and "0 fnt" -> "". The status token rides
// on every condition the server sends, so each HP line is also a status read
// (a missed |-status|/|-curestatus| self-heals on the next one).
inline std::string statusFromCondition(const std::string& condition) {
    const size_t space = condition.find(' ');
    if (space == std::string::npos) return "";
    const std::string tok = condition.substr(space + 1);
    return tok == "fnt" ? "" : tok;
}

}  // namespace battle
