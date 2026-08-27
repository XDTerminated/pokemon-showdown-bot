# Roadmap — next build rounds

> **ARCHIVED 2026-08-27 (master plan Step 5). Historical: dated August
> 2026, written before round 1.** Do not plan from this file. Where the
> live content went: the current pipeline is `docs/pipeline.md`, the
> lineage and every resolved item `docs/history.md`, what is still not
> modeled `docs/known-gaps.md`, the plan `docs/master-plan-2026-08-26.md`.
> Items below are annotated DONE / CLOSED / OPEN with a pointer; the
> compute items (17) are closed by the saturation verdict (auto-memory
> `compute-saturation-verdict`), whose caveat — it measured more *time*,
> never more *nodes per unit time* — is `docs/architecture-review-2026-08-26.md`
> F1 / Phase 1.

Ordered by expected win-rate impact (per the research in strategy.md). The reference
target is foul-play: 88% GXE / ~2340 Elo with MCTS + set sampling.

## Round 1 — search architecture (the big lever)

1. **Replace root maximin with a mixed strategy.** — DONE: MCTS-DUCT
   (`src/bot/search/mcts.cpp`) replaced maximin as the default agent, and the
   root's joint child table is solved by regret matching (RM+) into an
   equilibrium mix, world-averaged and sampled with a 0.10 floor (fix28,
   paired v6 +57 Elo at p=0.027 — see CLAUDE.md). Original text: either solve
   the root payoff matrix as a zero-sum game (LP/fictitious play over a ~9×9
   matrix) and sample the Nash mix, or move to **MCTS with decoupled UCT**
   (what foul-play uses; reaches depth 10+ on promising lines). Pure maximin
   is exploitable and structurally over-switches.
2. **Sampled opponent worlds** — DONE: K=8 worlds per decision
   (`sampleWorld` in `src/bot/agent/smart_agent_worlds.cpp`), the search budget
   split across them, root **aggregates policies, not values** (CLAUDE.md
   pipeline stage 7). The early-many/late-few schedule was NOT adopted:
   worlds and think-time are closed-by-measurement (compute saturation
   verdict, auto-memory). Original text: instead of one pessimistic state,
   sample N full opponent sets consistent with observations, search each,
   and aggregate policies (not values).
3. **Probabilistic branching** at the root/depth-1 — PARTLY DONE: the
   stochastic endgame solver (`endgameSolve1v1`, fix23/fix25) enumerates
   act-chance, accuracy, speed ties, KO-straddling damage rolls and Protect
   success as real probability branches for <=3 living mons; MCTS playouts
   sample the dice (open-loop). The general maximin/EV path still smears
   chance into expectations (see the "EV mode lies about coin flips" note in
   CLAUDE.md). Original text: branch damage rolls by faint/no-faint boundary,
   and branch hit/miss for <100% accuracy moves on game-deciding turns.
4. **Sigmoid value normalization** — DONE: MCTS leaves are
   `sigmoid(0.0125 * (evaluate(s) - rootEval))` (CLAUDE.md stage 7).

## Round 2 — inference completions

5. **Reverse damage calc**: after each observed hit, discard opponent sets whose damage
   range couldn't produce it (foul-play bounds: [0.85·max, max] ±2.5%, HP-error
   allowance level/20; never empty the candidate list). Detects Band/Specs, Eviolite, etc.
6. **Count-weighted set predictions** from pkmn's stats dump
   (data.pkmn.cc/randbats/stats/gen9randombattle.json — per-species P(item), P(ability),
   P(tera), P(move) from 100k generated teams/hour). Turns role-filtering into
   probability-weighted prediction.
7. **Item-priority-chain deduction** — CLOSED: `role.items` in the randbats
   data is complete (verified 101/102), and the attempted port of the
   generator's item rules was a measurement artifact (CLAUDE.md
   closed-by-measurement ledger). Original text: Rock-weak without Boots
   provably holds a higher-priority item (Choice/AV/Life Orb/orb); AV Pivot ⇒
   never status moves + has pivot move; Trick/Switcheroo ⇒ Choice item;
   4× Rock-weak ⇒ always Boots.
8. **Speed bounds both directions** — PARTLY DONE: the Choice Scarf inference
   from turn order exists (review 2026-08-11 item 15 hardened its false-pin
   case; it writes through `noteItem` since fix31); general min/max speed
   bounds remain open (docs/known-gaps.md, opponent model). The |replace|
   Illusion ledger is DONE (fix30: `handleReplace` migrates the disguise's
   evidence to the real species; the Zoroark world keeps the disguise on
   the bench since Step 3B). Original text:
   min and max from every turn-order observation, not just the Scarf
   trigger; Zoroark detection (move outside movepool / level mismatch on
   reveal).
9. **Team-composition constraints** on unrevealed mons — DONE for what the
   generator enforces: `sampleHiddenTeam` honours the generator's team rules
   (CLAUDE.md opponent modeling). Original text: ≤2 of any type, ≤3 weak to
   any type, ≤1 double-weak, ≤1 level-100, one SR setter, one Web setter per team.

## Round 3 — play-quality details

10. **Wincon logic**: identify both sides' win conditions; keep our check to theirs
    alive (sack-eligibility penalty for hazard setters/removers and last checks);
    don't choice-lock into their last unrevealed mon; "never winning until all 6 revealed".
    (Partly covered by the sack logic and the sweep/wall analysis in
    `smart_agent_threat.cpp`; the hidden-mon/banked-tera lead discount is an
    open long-game mechanism — docs/longgame-mining-2026-08-18.md.)
11. **Post-faint switch prior**: 0.8 revealed / 0.2 unrevealed when modeling their
    replacement (high-ladder observation). (Superseded by the imitation policy
    prior + live profile + stay-streak conditioning, fix15.)
12. **Pivot moves** (U-turn/Volt Switch): model the momentum value (damage + free switch).
    (DONE in the sim: U-turn class / Baton Pass / Shed Tail pivot and bring
    in the greedy replacement — `search_sim.cpp`; the replacement as a tree
    decision is architecture Phase 3a, docs/known-gaps.md.)
13. **Double-down rule** on mutual KOs: send the mon whose weaknesses a teammate covers,
    else an already-revealed mon.
14. **Opponent tera actions in the search** (their tera candidates are known from the
    role data — 21% of species have exactly one option). (Their unspent tera is
    modeled in the gKO veto and tera discipline; full tera actions in playouts
    remain open.)
15. **Missing calc pieces**: Serene Grace secondary doubling, Intimidate on switch-in,
    contact-punish abilities (Rocky Helmet/Rough Skin/Flame Body), sand/hail chip,
    Protect usage, terrain effects, Booster Energy stat boosts. (ALL DONE:
    Serene Grace, sand chip, terrain effects, Intimidate on switch-in,
    Booster Energy, contact-punish chip and Protect are in `search_sim.cpp` /
    `calc.cpp`; Flame Body / Static class contact status landed in Step 3C.
    Damage model: envelope containment 0.947 at fix31 — docs/history.md
    "Measured baselines".)

## Round 4 — operations

16. **Batch evaluation harness** — DONE: `ab/run-ab.ps1` (local A/B against a
    vendored Showdown server, exact binomial p) plus `tools/audit/` for ladder
    sessions and paired runs; per-decision search values go to
    `decisions.jsonl`. Original text: run N rated games unattended, log W/L +
    Elo + GXE, and per-decision search values for post-game analysis.
17. **Timer awareness** — CLOSED by measurement: adaptive time and larger
    budgets (12s / 16 / 24 worlds) were null (compute saturation verdict).
    Original text: scale search_depth/sampling to the remaining clock (210s
    bank, 150s/turn; foul-play budgets ~7s/decision).
18. **Data freshness**: re-run scripts/update-data.ps1 on a schedule — role/item
    reassignments in the monthly changelog silently flip items.
19. **Registered account** for the bot (removes the ISP guest restrictions on sending
    challenges; keeps rating persistent). (Still guest names; the bot now
    retries |nametaken| in-process instead — fix29.)
