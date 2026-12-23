#pragma once

// Plain-data identifiers for the hot game state (master plan Step 6 /
// architecture review F1): interned symbols for species / moves / items /
// abilities, dense enums for types / status / weather / terrain, and the
// fixed-capacity containers the search state uses instead of
// std::vector<std::string>. Strings exist only at the protocol boundary
// (BattleState::observe, Request::parse, /choose emission, the logs); the
// dex interns every name it loads so `Sym::str()` can print them back.
//
// Sym<Tag> is a 32-bit FNV-1a of the RAW id string ("" is 0). Equality is
// byte-equality of the strings it stands for, so `ability == "magicguard"`
// keeps its meaning and compiles to one integer compare (the constexpr
// constructor folds the literal). Symbols are NOT dense indices: the
// constant-time literal compare without a generated header is worth more
// than table indexing, and unknown strings (test fixtures, a name the dex
// does not carry) intern like any other. 32 bits keep the move lists small;
// the dex verifies at load that no two names it carries collide (per
// namespace) and throws otherwise.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace data {

constexpr uint32_t symHash(std::string_view s) {
    if (s.empty()) return 0;
    uint32_t h = 2166136261u;
    for (const char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= 16777619u;
    }
    return h == 0 ? 1 : h;  // 0 is reserved for the empty string
}

namespace detail {
// The process-wide intern tables, one per symbol namespace (mutex-protected;
// the dex fills them at load, the protocol boundary adds what it sees).
// Unknown hashes print as "?". Interning a DIFFERENT spelling under an
// already-taken hash throws std::runtime_error: a 32-bit collision inside one
// namespace would silently merge two ids, so it is refused at the source.
const std::string& symName(int ns, uint32_t h);
void symIntern(int ns, uint32_t h, std::string_view s);
}  // namespace detail

template <class Tag>
struct Sym {
    uint32_t h = 0;

    constexpr Sym() = default;
    constexpr Sym(std::string_view s) : h(symHash(s)) {}               // NOLINT: implicit by design
    constexpr Sym(const char* s) : h(symHash(std::string_view(s))) {}  // NOLINT
    // A RUNTIME string is boundary input (a protocol name, a sampled set, a
    // test fixture): intern it so str() can print it and the dex can walk
    // it. Costs one lock-free probe when the spelling is already known.
    Sym(const std::string& s) : h(symHash(s)) {  // NOLINT
        if (h != 0) detail::symIntern(Tag::kNamespace, h, s);
    }

    // Construct AND remember the spelling so str() can print it back.
    static Sym intern(std::string_view s) {
        const Sym x(s);
        if (!x.empty()) detail::symIntern(Tag::kNamespace, x.h, s);
        return x;
    }
    constexpr bool empty() const { return h == 0; }
    constexpr void clear() { h = 0; }
    // The interned spelling ("" for the empty symbol, "?" when nobody
    // interned it — a literal that never met the dex).
    const std::string& str() const { return detail::symName(Tag::kNamespace, h); }

    friend constexpr bool operator==(Sym a, Sym b) { return a.h == b.h; }
    friend constexpr bool operator!=(Sym a, Sym b) { return a.h != b.h; }
    friend constexpr bool operator<(Sym a, Sym b) { return a.h < b.h; }
};

struct SpeciesTag {
    static constexpr int kNamespace = 0;
};
struct MoveTag {
    static constexpr int kNamespace = 1;
};
struct ItemTag {
    static constexpr int kNamespace = 2;
};
struct AbilityTag {
    static constexpr int kNamespace = 3;
};
using SpeciesId = Sym<SpeciesTag>;
using MoveId = Sym<MoveTag>;
using ItemId = Sym<ItemTag>;
using AbilityId = Sym<AbilityTag>;

// --- Types ------------------------------------------------------------------

// The 18 types plus the three sentinels the string form had: None ("" — no
// tera, a typeless move), Stellar (a tera type that is not a defensive
// type) and Unknown (any other spelling: neutral in the chart, equal only to
// itself, never "empty").
enum class Type : uint8_t {
    None = 0,
    Normal,
    Fire,
    Water,
    Electric,
    Grass,
    Ice,
    Fighting,
    Poison,
    Ground,
    Flying,
    Psychic,
    Bug,
    Rock,
    Ghost,
    Dragon,
    Dark,
    Steel,
    Fairy,
    Stellar,
    Unknown,
};
constexpr int kTypeCount = 21;
constexpr int kAttackTypeCount = 19;  // None .. Fairy have chart rows

Type typeFromName(std::string_view name);
std::string_view typeName(Type t);
inline std::string_view typeNameOf(Type t) {
    return typeName(t);
}
inline bool isEmpty(Type t) {
    return t == Type::None;
}

// A mon's typing: up to two types, vector-like API.
struct TypeList {
    std::array<Type, 2> v{};
    uint8_t n = 0;

    TypeList() = default;
    TypeList(std::initializer_list<Type> list) {
        for (const Type t : list) push_back(t);
    }
    TypeList(std::initializer_list<const char*> list) {
        for (const char* s : list) push_back(typeFromName(s));
    }
    explicit TypeList(const std::vector<std::string>& list) {
        for (const auto& s : list) push_back(typeFromName(s));
    }
    size_t size() const { return n; }
    bool empty() const { return n == 0; }
    const Type* begin() const { return v.data(); }
    const Type* end() const { return v.data() + n; }
    Type operator[](size_t i) const { return v[i]; }
    Type& operator[](size_t i) { return v[i]; }
    void clear() { n = 0; }
    void push_back(Type t) {
        if (n >= v.size()) throw std::length_error("TypeList: more than two types");
        v[n++] = t;
    }
    bool has(Type t) const {
        for (size_t i = 0; i < n; ++i) {
            if (v[i] == t) return true;
        }
        return false;
    }
    // Remove every occurrence of `t`.
    void erase(Type t) {
        uint8_t k = 0;
        for (size_t i = 0; i < n; ++i) {
            if (v[i] != t) v[k++] = v[i];
        }
        n = k;
    }
    std::vector<std::string> names() const {
        std::vector<std::string> out;
        for (size_t i = 0; i < n; ++i) out.emplace_back(typeName(v[i]));
        return out;
    }
    friend bool operator==(const TypeList& a, const TypeList& b) {
        if (a.n != b.n) return false;
        for (size_t i = 0; i < a.n; ++i) {
            if (a.v[i] != b.v[i]) return false;
        }
        return true;
    }
    friend bool operator!=(const TypeList& a, const TypeList& b) { return !(a == b); }
};

// --- Status / weather / terrain -------------------------------------------------

enum class Status : uint8_t { None = 0, Brn, Par, Psn, Tox, Slp, Frz, Unknown };
Status statusFromName(std::string_view s);
std::string_view statusName(Status s);

enum class Weather : uint8_t { None = 0, RainDance, SunnyDay, Sandstorm, Snow, Unknown };
Weather weatherFromName(std::string_view s);
std::string_view weatherName(Weather w);

enum class Terrain : uint8_t { None = 0, Electric, Grassy, Psychic, Misty, Unknown };
Terrain terrainFromName(std::string_view s);
std::string_view terrainName(Terrain t);

// --- Fixed-capacity vector ------------------------------------------------------

// std::vector's API on inline storage: no allocation, trivially copyable when
// T is. Overflow throws (a tripwire, never a silent drop).
template <class T, size_t N>
struct FixedVec {
    std::array<T, N> v{};
    uint8_t n = 0;

    FixedVec() = default;
    FixedVec(std::initializer_list<T> list) {
        for (const T& x : list) push_back(x);
    }
    template <class U>
    FixedVec(std::initializer_list<U> list) {  // NOLINT: {"a","b"} for FixedVec<Sym>
        for (const U& x : list) push_back(T(x));
    }
    template <class U>
    FixedVec(const std::vector<U>& list) {  // NOLINT: assign from a boundary vector
        for (const U& x : list) push_back(T(x));
    }
    template <size_t M>
    FixedVec(const FixedVec<T, M>& other) {  // NOLINT: capacity conversion
        for (const T& x : other) push_back(x);
    }
    size_t size() const { return n; }
    bool empty() const { return n == 0; }
    static constexpr size_t capacity() { return N; }
    T* begin() { return v.data(); }
    T* end() { return v.data() + n; }
    const T* begin() const { return v.data(); }
    const T* end() const { return v.data() + n; }
    T* data() { return v.data(); }
    const T* data() const { return v.data(); }
    T& operator[](size_t i) { return v[i]; }
    const T& operator[](size_t i) const { return v[i]; }
    T& at(size_t i) {
        if (i >= n) throw std::out_of_range("FixedVec::at");
        return v[i];
    }
    const T& at(size_t i) const {
        if (i >= n) throw std::out_of_range("FixedVec::at");
        return v[i];
    }
    T& front() { return v[0]; }
    const T& front() const { return v[0]; }
    T& back() { return v[n - 1]; }
    const T& back() const { return v[n - 1]; }
    void clear() { n = 0; }
    void push_back(const T& x) {
        if (n >= N)
            throw std::length_error("FixedVec<" + std::to_string(N) + ">: capacity exceeded");
        v[n++] = x;
    }
    template <class... Args>
    T& emplace_back(Args&&... args) {
        if (n >= N)
            throw std::length_error("FixedVec<" + std::to_string(N) + ">: capacity exceeded");
        v[n] = T(static_cast<Args&&>(args)...);
        return v[n++];
    }
    void pop_back() { --n; }
    void resize(size_t k) {
        if (k > N)
            throw std::length_error("FixedVec<" + std::to_string(N) + ">: capacity exceeded");
        for (size_t i = n; i < k; ++i) v[i] = T();
        n = static_cast<uint8_t>(k);
    }
    // Erase [first, last) and return the new position of `last`.
    T* erase(T* first, T* last) {
        T* out = first;
        for (T* p = last; p != end(); ++p) *out++ = *p;
        n = static_cast<uint8_t>(out - begin());
        return first;
    }
    T* erase(T* pos) { return erase(pos, pos + 1); }
    bool contains(const T& x) const {
        for (size_t i = 0; i < n; ++i) {
            if (v[i] == x) return true;
        }
        return false;
    }
    friend bool operator==(const FixedVec& a, const FixedVec& b) {
        if (a.n != b.n) return false;
        for (size_t i = 0; i < a.n; ++i) {
            if (!(a.v[i] == b.v[i])) return false;
        }
        return true;
    }
    friend bool operator!=(const FixedVec& a, const FixedVec& b) { return !(a == b); }
};

// A mon's clickable moves. 24 slots: a sampled set is 4, but the ROOT
// carries their role-narrowed possible-move UNION (20 for Mew) — the
// evaluator's threat census reads it — until sampleWorld draws a set.
constexpr size_t kMaxMoveUnion = 24;
using MoveList = FixedVec<MoveId, kMaxMoveUnion>;
// Our-side-only lists that never exceed a real move set.
using MoveList4 = FixedVec<MoveId, 4>;

inline bool startsWith(const std::string& s, const char* prefix) {
    // Inline first-character test: the calc asks this for every hit.
    return s[0] == prefix[0] && s.compare(0, std::strlen(prefix), prefix) == 0;
}
inline bool containsStr(const std::string& s, const char* fragment) {
    return s.find(fragment) != std::string::npos;
}

// Item classes the old string code tested by suffix ("...plate", "...mask",
// "...berry"): the data's members, so the calc needs no dex or string.
inline bool isPlateItem(ItemId it) {
    return it == "dracoplate" || it == "dreadplate" || it == "earthplate" || it == "fistplate" ||
           it == "flameplate" || it == "icicleplate" || it == "insectplate" || it == "ironplate" ||
           it == "meadowplate" || it == "mindplate" || it == "pixieplate" || it == "skyplate" ||
           it == "splashplate" || it == "spookyplate" || it == "stoneplate" || it == "toxicplate" ||
           it == "zapplate";
}
inline bool isMaskItem(ItemId it) {
    return it == "cornerstonemask" || it == "hearthflamemask" || it == "wellspringmask";
}
// Any berry in data/items.json (Harvest re-issues it). Checked by spelling:
// the list is long and this only runs when an item is consumed.
inline bool isBerryItem(ItemId it) {
    const std::string& s = it.str();
    return s.size() > 5 && s.compare(s.size() - 5, 5, "berry") == 0;
}

inline std::vector<std::string> names(const MoveList& moves) {
    std::vector<std::string> out;
    for (const MoveId m : moves) out.push_back(m.str());
    return out;
}

}  // namespace data

namespace std {
template <class Tag>
struct hash<data::Sym<Tag>> {
    size_t operator()(data::Sym<Tag> s) const noexcept { return static_cast<size_t>(s.h); }
};
}  // namespace std
