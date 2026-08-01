# Roadmap — next build rounds

Ordered by expected win-rate impact (per the research in strategy.md). The reference
target is foul-play: 88% GXE / ~2340 Elo with MCTS + set sampling.

## Round 1 — search architecture (the big lever)

1. **Replace root maximin with a mixed strategy.** Either solve the root payoff matrix
   as a zero-sum game (LP/fictitious play over a ~9×9 matrix) and sample the Nash mix,
   or move to **MCTS with decoupled UCT** (what foul-play uses; reaches depth 10+ on
   promising lines). Pure maximin is exploitable and structurally over-switches.
2. **Sampled opponent worlds**: instead of one pessimistic state, sample N full opponent
   sets consistent with observations, search each, and **aggregate policies (not values)**.
   Early game: many shallow samples; late game: few deep ones (foul-play's schedule).
3. **Probabilistic branching** at the root/depth-1: branch damage rolls by faint/no-faint
   boundary, and branch hit/miss for <100% accuracy moves on game-deciding turns
   (currently everything is expectation-averaged).
4. **Sigmoid value normalization** relative to the root eval (poke-engine: 0.0125 scale,
   ~200 points ≈ won) so leaf values are position-independent.

## Round 2 — inference completions

5. **Reverse damage calc**: after each observed hit, discard opponent sets whose damage
   range couldn't produce it (foul-play bounds: [0.85·max, max] ±2.5%, HP-error
   allowance level/20; never empty the candidate list). Detects Band/Specs, Eviolite, etc.
6. **Count-weighted set predictions** from pkmn's stats dump
   (data.pkmn.cc/randbats/stats/gen9randombattle.json — per-species P(item), P(ability),
   P(tera), P(move) from 100k generated teams/hour). Turns role-filtering into
   probability-weighted prediction.
7. **Item-priority-chain deduction**: Rock-weak without Boots provably holds a
   higher-priority item (Choice/AV/Life Orb/orb); AV Pivot ⇒ never status moves + has
   pivot move; Trick/Switcheroo ⇒ Choice item; 4× Rock-weak ⇒ always Boots.
8. **Speed bounds both directions** (min and max from every turn-order observation),
   not just the Scarf trigger; **Zoroark detection** (move outside movepool / level
   mismatch on reveal).
9. **Team-composition constraints** on unrevealed mons: ≤2 of any type, ≤3 weak to any
   type, ≤1 double-weak, ≤1 level-100, one SR setter, one Web setter per team.

## Round 3 — play-quality details

10. **Wincon logic**: identify both sides' win conditions; keep our check to theirs
    alive (sack-eligibility penalty for hazard setters/removers and last checks);
    don't choice-lock into their last unrevealed mon; "never winning until all 6 revealed".
11. **Post-faint switch prior**: 0.8 revealed / 0.2 unrevealed when modeling their
    replacement (high-ladder observation).
12. **Pivot moves** (U-turn/Volt Switch): model the momentum value (damage + free switch)
    — currently valued as plain damage.
13. **Double-down rule** on mutual KOs: send the mon whose weaknesses a teammate covers,
    else an already-revealed mon.
14. **Opponent tera actions in the search** (their tera candidates are known from the
    role data — 21% of species have exactly one option).
15. **Missing calc pieces**: Serene Grace secondary doubling, Intimidate on switch-in,
    contact-punish abilities (Rocky Helmet/Rough Skin/Flame Body), sand/hail chip,
    Protect usage, terrain effects, Booster Energy stat boosts.

## Round 4 — operations

16. **Batch evaluation harness**: run N rated games unattended, log W/L + Elo + GXE,
    and per-decision search values for post-game analysis (kt1120's 33-turn win over us
    is the first replay worth dissecting).
17. **Timer awareness**: scale search_depth/sampling to the remaining clock (210s bank,
    150s/turn; foul-play budgets ~7s/decision).
18. **Data freshness**: re-run scripts/update-data.ps1 on a schedule — role/item
    reassignments in the monthly changelog silently flip items.
19. **Registered account** for the bot (removes the ISP guest restrictions on sending
    challenges; keeps rating persistent).
