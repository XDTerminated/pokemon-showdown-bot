#pragma once

// The ONE sack policy (Q5): which mon goes when every option dies to their
// active. Both the forced-switch path (pickSwitch) and choose()'s root
// switch-veto branch used to carry their own copy of this ordering; they
// diverged in two undocumented places. The intended behaviour, fixed here:
//
//  * a chipper's chip counts only if it SURVIVES TO MOVE Ã¢â‚¬â€ the caller says
//    what that means for its candidates (`survivesToMove`: outspeeding, or
//    living the arrival hit when there is an arrival);
//  * after one feed to the same enemy mon (`sackedBefore`) every candidate
//    must EARN the turn (chip >= 15% or outspeed-and-threaten); revenge
//    killers are preserved unless nobody else qualifies, and when nobody at
//    all earns it the best revenge candidate goes (`revengeFallback`).
//
// Ordering (betterSack): never a 4x-weak mon while an alternative exists;
// never a >= 90%-HP mon first; prefer one that still chips; lowest HP goes.
// The ONLY mon whose best attack covers >= 90% of the threat's HP is never
// sacked while an alternative exists.

#include <cstddef>
#include <vector>

namespace bot {

struct SackCandidate {
    size_t index = 0;             // team slot
    bool isActive = false;        // the current active (choose() root only)
    double hp = 0;                // HP %
    double chip = 0;              // best expected attack into their active (%)
    int revenge = 0;              // revengeBonus vs their active (> 0: preserve)
    bool outspeeds = false;       // faster than their active (after Sticky Web)
    bool fourXWeak = false;       // 4x weak to their active's revealed STAB
    bool survivesToMove = false;  // gets a move off before dying
};

struct SackPick {
    const SackCandidate* pick = nullptr;  // null only for an empty candidate list
    bool revengeFallback = false;         // nobody earned the feed: best revenge goes
};

inline bool betterSack(const SackCandidate& a, const SackCandidate& b) {
    if (a.fourXWeak != b.fourXWeak) return !a.fourXWeak;  // never feed 4x-weak first
    const bool aFresh = a.hp >= 90, bFresh = b.hp >= 90;
    if (aFresh != bFresh) return !aFresh;  // never sack a healthy mon first
    const bool aChips = a.chip > 0 && a.survivesToMove;
    const bool bChips = b.chip > 0 && b.survivesToMove;
    if (aChips != bChips) return aChips;  // prefer a sack that still chips
    return a.hp < b.hp;                   // lowest HP goes
}

inline bool earnsSackTurn(const SackCandidate& c) {
    return c.chip >= 15.0 || (c.outspeeds && c.chip > 0);
}

inline SackPick pickSackCandidate(const std::vector<SackCandidate>& sc, double oppHp,
                                  bool sackedBefore) {
    SackPick out;
    int answers = 0;
    for (const auto& c : sc) {
        if (c.chip >= 0.9 * oppHp) ++answers;
    }
    const auto isOnlyAnswer = [&](const SackCandidate& c) {
        return answers == 1 && c.chip >= 0.9 * oppHp;
    };
    for (const bool preserveRevenge : {true, false}) {
        for (const auto& c : sc) {
            if (preserveRevenge && c.revenge > 0) continue;
            if (sc.size() > 1 && isOnlyAnswer(c)) continue;
            if (sackedBefore && !earnsSackTurn(c)) continue;
            if (!out.pick || betterSack(c, *out.pick)) out.pick = &c;
        }
        if (out.pick) break;  // only fall back to revenge killers if forced
    }
    if (!out.pick) {  // nobody earns it: best revenge goes, even if doomed
        for (const auto& c : sc) {
            if (!out.pick || c.revenge > out.pick->revenge ||
                (c.revenge == out.pick->revenge && c.chip > out.pick->chip)) {
                out.pick = &c;
            }
        }
        out.revengeFallback = out.pick != nullptr;
    }
    return out;
}

}  // namespace bot
