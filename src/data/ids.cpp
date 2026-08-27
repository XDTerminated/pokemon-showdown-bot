#include "data/ids.h"

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace data {

namespace detail {

namespace {

// Write-once, lock-free-to-read intern table: an open-addressing array of
// (namespace|hash, string*) slots. Writers (the dex loader, the protocol
// boundary) serialise on a mutex and publish a slot's key with release
// semantics AFTER its string pointer; readers (Sym::str() from every search
// thread) probe with acquire loads and never block. Strings live in a deque
// so their addresses are stable. Capacity is fixed: ~5k names fill a
// fraction of it; a full table throws rather than resizing under readers.
constexpr size_t kSlotBits = 17;
constexpr size_t kSlots = size_t{1} << kSlotBits;  // 131072
constexpr uint64_t kEmpty = 0;

struct Slot {
    std::atomic<uint64_t> key{kEmpty};
    std::atomic<const std::string*> value{nullptr};
};

struct Table {
    std::unique_ptr<Slot[]> slots{new Slot[kSlots]};
    std::deque<std::string> storage;
    std::mutex writeMutex;
    size_t used = 0;
};

Table& table() {
    static Table t;
    return t;
}

uint64_t keyOf(int ns, uint32_t h) {
    return (static_cast<uint64_t>(ns + 1) << 32) | h;  // never kEmpty: ns + 1 >= 1
}

size_t firstProbe(uint64_t key) {
    // Spread the 32-bit hash over the table; the namespace lands in the high
    // bits so the same hash in two namespaces starts at different slots.
    const uint64_t x = key * 0x9E3779B97F4A7C15ull;
    return static_cast<size_t>(x >> (64 - kSlotBits));
}

}  // namespace

const std::string& symName(int ns, uint32_t h) {
    static const std::string kEmptyString;
    static const std::string kUnknown = "?";
    if (h == 0) return kEmptyString;
    const Table& t = table();
    const uint64_t key = keyOf(ns, h);
    for (size_t i = firstProbe(key), n = 0; n < kSlots; i = (i + 1) & (kSlots - 1), ++n) {
        const uint64_t k = t.slots[i].key.load(std::memory_order_acquire);
        if (k == kEmpty) return kUnknown;
        if (k == key) return *t.slots[i].value.load(std::memory_order_acquire);
    }
    return kUnknown;
}

void symIntern(int ns, uint32_t h, std::string_view s) {
    Table& t = table();
    const uint64_t key = keyOf(ns, h);
    // Fast path (the common case: a spelling the dex already interned): a
    // lock-free probe, no writer mutex.
    for (size_t i = firstProbe(key), n = 0; n < kSlots; i = (i + 1) & (kSlots - 1), ++n) {
        const uint64_t k = t.slots[i].key.load(std::memory_order_acquire);
        if (k == kEmpty) break;
        if (k == key) {
            const std::string& have = *t.slots[i].value.load(std::memory_order_acquire);
            if (have == s) return;
            throw std::runtime_error("symbol hash collision: '" + have + "' vs '" + std::string(s) +
                                     "'");
        }
    }
    const std::lock_guard<std::mutex> lock(t.writeMutex);
    for (size_t i = firstProbe(key), n = 0; n < kSlots; i = (i + 1) & (kSlots - 1), ++n) {
        const uint64_t k = t.slots[i].key.load(std::memory_order_acquire);
        if (k == key) {
            const std::string& have = *t.slots[i].value.load(std::memory_order_acquire);
            if (have == s) return;
            throw std::runtime_error("symbol hash collision: '" + have + "' vs '" + std::string(s) +
                                     "'");
        }
        if (k == kEmpty) {
            if (t.used + 1 > kSlots / 2) throw std::runtime_error("symbol table full");
            t.storage.emplace_back(s);
            t.slots[i].value.store(&t.storage.back(), std::memory_order_release);
            t.slots[i].key.store(key, std::memory_order_release);
            ++t.used;
            return;
        }
    }
    throw std::runtime_error("symbol table full");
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
