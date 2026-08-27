#include "data/ids.h"

#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <unordered_map>

namespace data {

namespace detail {

namespace {
std::shared_mutex& symMutex() {
    static std::shared_mutex m;
    return m;
}
std::unordered_map<uint64_t, std::string>& symTable() {
    static std::unordered_map<uint64_t, std::string> t;
    return t;
}
uint64_t key(int ns, uint32_t h) {
    return (static_cast<uint64_t>(ns) << 32) | h;
}
}  // namespace

const std::string& symName(int ns, uint32_t h) {
    static const std::string kEmpty;
    static const std::string kUnknown = "?";
    if (h == 0) return kEmpty;
    std::shared_lock lock(symMutex());
    const auto& t = symTable();
    const auto it = t.find(key(ns, h));
    return it == t.end() ? kUnknown : it->second;
}

void symIntern(int ns, uint32_t h, std::string_view s) {
    {
        std::shared_lock lock(symMutex());
        const auto& t = symTable();
        const auto it = t.find(key(ns, h));
        if (it != t.end()) {
            if (it->second == s) return;
            throw std::runtime_error("symbol hash collision: '" + it->second + "' vs '" +
                                     std::string(s) + "'");
        }
    }
    std::unique_lock lock(symMutex());
    symTable().emplace(key(ns, h), std::string(s));
}

}  // namespace detail

namespace {
constexpr std::string_view kTypeNames[kTypeCount] = {
    "",         "Normal", "Fire",   "Water",  "Electric", "Grass",   "Ice",
    "Fighting", "Poison", "Ground", "Flying", "Psychic",  "Bug",     "Rock",
    "Ghost",    "Dragon", "Dark",   "Steel",  "Fairy",    "Stellar", "???"};
}  // namespace

Type typeFromName(std::string_view name) {
    if (name.empty()) return Type::None;
    for (int i = 1; i < kTypeCount - 1; ++i) {
        if (kTypeNames[i] == name) return static_cast<Type>(i);
    }
    return Type::Unknown;
}

std::string_view typeName(Type t) {
    return kTypeNames[static_cast<int>(t)];
}

Status statusFromName(std::string_view s) {
    if (s.empty()) return Status::None;
    if (s == "brn") return Status::Brn;
    if (s == "par") return Status::Par;
    if (s == "psn") return Status::Psn;
    if (s == "tox") return Status::Tox;
    if (s == "slp") return Status::Slp;
    if (s == "frz") return Status::Frz;
    return Status::Unknown;
}

std::string_view statusName(Status s) {
    switch (s) {
        case Status::None:
            return "";
        case Status::Brn:
            return "brn";
        case Status::Par:
            return "par";
        case Status::Psn:
            return "psn";
        case Status::Tox:
            return "tox";
        case Status::Slp:
            return "slp";
        case Status::Frz:
            return "frz";
        case Status::Unknown:
            break;
    }
    return "?";
}

Weather weatherFromName(std::string_view s) {
    if (s.empty()) return Weather::None;
    if (s == "RainDance") return Weather::RainDance;
    if (s == "SunnyDay") return Weather::SunnyDay;
    if (s == "Sandstorm") return Weather::Sandstorm;
    if (s == "Snow") return Weather::Snow;
    return Weather::Unknown;
}

std::string_view weatherName(Weather w) {
    switch (w) {
        case Weather::None:
            return "";
        case Weather::RainDance:
            return "RainDance";
        case Weather::SunnyDay:
            return "SunnyDay";
        case Weather::Sandstorm:
            return "Sandstorm";
        case Weather::Snow:
            return "Snow";
        case Weather::Unknown:
            break;
    }
    return "?";
}

Terrain terrainFromName(std::string_view s) {
    if (s.empty()) return Terrain::None;
    if (s == "electricterrain") return Terrain::Electric;
    if (s == "grassyterrain") return Terrain::Grassy;
    if (s == "psychicterrain") return Terrain::Psychic;
    if (s == "mistyterrain") return Terrain::Misty;
    return Terrain::Unknown;
}

std::string_view terrainName(Terrain t) {
    switch (t) {
        case Terrain::None:
            return "";
        case Terrain::Electric:
            return "electricterrain";
        case Terrain::Grassy:
            return "grassyterrain";
        case Terrain::Psychic:
            return "psychicterrain";
        case Terrain::Misty:
            return "mistyterrain";
        case Terrain::Unknown:
            break;
    }
    return "?";
}

}  // namespace data
