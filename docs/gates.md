# Gate flags (Step 2 / Phase 0c)

`choose()` is a search wrapped in ~900 lines of heuristics that pre-empt it
(guaranteed KO, priority finisher, finish rules, root switch vetoes, scored
sacks) or rewrite its answer (anti-churn, tera discipline, withdraw block).
None of those stages had ever been A/B'd on or off
(docs/architecture-review-2026-08-26.md F5). Every one now has a config
switch (`bot::Gates`, `src/bot/agent/gates.h`; parsed from `gate_*` keys
in the config JSON; `SmartAgentOptions::gates` in code). The default of
each flag IS the shipped behaviour, and since **fix36 (2026-09-06)** that
is no longer uniformly `true`: the guaranteed-KO shortcut and both finish
rules measured null / negative on the results ledger below and ship
**off** — the code stays behind the gate, so `gate_gko: true` +
`gate_finish_rule: true` + `gate_finish_discipline: true` reproduces the
fix35 bot exactly (golden pin `docs/golden-pins/fix36-gates_gko_finish.txt`).
The "Shipped" column is the default; a config key overrides it.

| Key | Stage | Shipped (fix36) | What `false` does |
| --- | --- | --- | --- |
| `gate_gko` | 2, guaranteed-KO shortcut | **`false`** since fix36 (ledger: off 30-30; combined 34-26) | The position goes through the search like any other; the KO move is still a root row. |
| `gate_priority_finisher` | 3, priority finisher | `true` | Same: the search prices the finisher. |
| `gate_finish_rule` | pre-search move filter | **`false`** since fix36 (ledger: off 27-33, opp <= 15% conditional 62% vs 58%; combined 34-26) | Opp < 15% with a covering finisher no longer strips the zero-damage rows from the root move list. |
| `gate_finish_discipline` | root switch veto (finish) | **`false`** since fix36 (same legs as `gate_finish_rule`) | Opp < 15% and safe no longer vetoes every switch row. |
| `gate_root_switch_veto` | root switch veto (die on arrival) | `true` | No bench row is vetoed at the root (the survival-margin hold and the scored-sack branch are part of this block and go with it); `doomedIdx` still feeds the sack accounting of a search-chosen switch. |
| `gate_scored_sack` | 4, scored sack | `true` | The all-doomed scored-sack branch is skipped in both places (choose()'s root mirror falls to the survival-margin hold; pickSwitch falls to its score ranking). |
| `gate_anti_churn` | 8, emission | `true` (ledger: off 31-29 but churn games lost more — kept) | A repeat switch (turnsSinceSwitch <= 1) is played whenever the search chose it; no calibrated-edge test. |
| `gate_tera_rewrite` | 8, emission | `true` | The search's tera decision stands as chosen: no teraDiscipline clause chain, no sweep-denial forcing (clause logged as `search`). Shortcut/fallback paths (`withTera`) are unchanged — they have no search answer to rewrite. |
| `gate_withdraw_block` | 8, emission | `true` | A search-chosen switch is never refused for giving up the only answer to a win-condition. |
| `gate_belief` | 7, world sampling + root import | `false` | **`true`** (Step 7 live half, docs/belief-state-2026-08-27.md): the battle state keeps one live `OpponentBelief` per opponent mon (`BeliefTracker`: reveals, the Boots read, damage bands from their hits into our known active, turn order against our exact speed — never the click term); `sampleWorld` draws each revealed mon's (role, item, ability) from it instead of uniformly over the compatible roles (importance weight 1: the belief is the proposal, so Step 3's likelihood world weights read 1), and the root's item / ability pins read the belief's support — the single-candidate pin, the pessimistic Band / Specs / Life Orb guess over the belief-supported items, and the manager's Choice Scarf read replaced by a soft pin at P(Scarf) >= 0.5 (flagged `itemPessimistic`, re-drawn per world). `false` = the shipped behaviour, byte-identical (golden-replay dump unchanged; the state never builds a belief). `worldSets` is logged either way. |

Gates change nothing about what is logged: the `reason` string and the
`stage` id of the decision log say which stage actually decided, so a gated
run's log shows the fall-through stage.

## Pre-registered off-experiments

Rules (CLAUDE.md "Validation"): pool gauntlet first (2 legs x 60
games vs the champion; losing a leg blocks), then a paired ladder run
(~400 games/side, both accounts, same window); the decision rule is fixed
BEFORE the run and the result is reported either way. A flat pool result is
not disqualifying by itself for an exploitability-shaped change; a paired
result at p > 0.05 does not ship.

1. **`gate_gko: false`** (first). The shortcut historically fired wrongly in
   ~11% of its firings (audit: Ditto whiffs, tera-blanked KOs, heal-throughs)
   and each veto added since is a re-derivation of something the sampled
   worlds already price. Hypothesis: the search, which sees every world's
   item/ability/tera, does at least as well. Pre-registered conditionals:
   win rate in games where the shortcut would have fired (log the counterfactual
   via a shadow evaluation before the run), and the `guaranteed KO` share of
   decisions in the control arm.
2. **`gate_finish_rule: false` + `gate_finish_discipline: false`** (second).
   Both were single-game post-mortem rules; the finish-discipline veto is
   known to misfire against out-healers (the 9-HP Moltres case needed its
   own exemption). Conditional: win rate in games with an opponent under 15%
   at some decision.
3. **`gate_anti_churn: false`** (third). The 0.04 edge was calibrated on
   pre-fix28 root statistics and never re-measured after the equilibrium
   mix changed them. Conditional: repeat-switch rate and win rate in games
   with >= 3 switches in 5 turns.

4. **`gate_belief: true`** (the Step 7 experiment; the only gate whose
   shipped value is `false`). Pre-registered in
   docs/belief-state-2026-08-27.md: (i) the decision-flip rate of the
   belief's world weights on logged / corpus positions must sit in the
   3-25% band above the Dirichlet(8) noise floor; (ii) pool gauntlet
   fix34+belief (`gate_belief: true`) vs fix34, 2 legs x 60, must not lose
   a leg; (iii) paired ladder run #2 (~400/side) vs fix33 / fix34, promote
   only on a positive difference whose bootstrap 95% CI excludes -20 Elo
   with the endgame conditionals not regressing. Conditionals: win rate in
   games where a damage observation moved an item marginal before the item
   was revealed (the tracker's `damageEvents`), and the item top-1 of the
   sampled worlds against the eventual reveal.

Later candidates, in no fixed order: `gate_tera_rewrite` (the played action
is not the evaluated one), `gate_withdraw_block`, `gate_scored_sack`,
`gate_priority_finisher`, `gate_root_switch_veto` (the largest: the search
would then see every switch row and price the arrival itself).

## Step 7 search flags (default OFF — the shipped search)

Four search-feature switches, opposite polarity to the heuristic gates
above: `false` is the shipped behaviour and golden-replay is byte-identical
with all four off. Config keys / `Gates` fields / selfplay + golden-replay
short names:

| Key | Short | What `true` does |
| --- | --- | --- |
| `gate_tree_replacement` | `tree` | A faint's replacement and a pivot's incoming mon are decisions of the tree, not the simulator's greedy `bestReplacement`. MCTS expands a forced-choice node after any turn that leaves a side with a fainted active and a living bench (the owing side chooses among its bench, the other passes; our side UCB1, theirs uniform PUCT; the transition is `applyReplacement`, no depth is spent). Both endgame solvers value the same state as an explicit enumeration — theirs a min over their bench, ours a max, both pending a max-min — at no depth cost. Pivot moves (U-turn class) become one row per target (`Action::pivotTo`); the root folds them back into one row per move (`actionKey` ignores the target). Within the solvers' ≤3-mon scope no side ever has more than one bench mon, so the enumeration there is degenerate today; it matters in the MCTS. |
| `gate_shared_tree` | `shared` | One information-set MCTS tree per decision instead of K independent trees (`mcts::runSharedSearch`). Nodes key their action lists by canonical id (move symbol + tera + pivot-target species; a switch by the slot's species), each iteration draws a world by a deterministic quota schedule over `RootContext::worldWeight` (round-robin when equal) and descends re-simulating in that world; union actions illegal in the drawn world are skipped for that iteration. The root joint table pools every world and RM+ runs once on it; the agent's world loop runs once (the pooled policy sits in slot 0 of the readout, `worldIterations[0]` = per-world iterations × K, the whole `search_time_ms` is one search). |
| `gate_interior_rm` | `rm` | Regret matching at interior nodes: once every legal row of a node has a visit and the node has ≥ 4·|A| visits, the descent samples the RM+ strategy (10% uniform exploration) instead of UCB1/PUCT; regrets are updated from the node's joint-table pair means. Works in both the per-world and the shared tree. |
| `gate_solver_hidden` | `solverhidden` | Round 2 (2026-08-29). The stochastic endgame solver (stage 5, `Endgame1v1`) also runs when an opponent slot is still UNREVEALED, provided the position is endgame-small once the hidden slot(s) are counted: ours ≤ 2 living, theirs revealed + hidden ≤ 2 (a 2v2 with one hidden, a 1v2 with one hidden). The agent's world loop is unchanged — each sampled world already materializes the hidden slot as a concrete phantom set (`sampleWorld`: species / role / item / ability / moves / tera drawn per the generation rules, `hiddenCount` 0 in the world), so the solver solves every world at the same budget (`max(150, search_time_ms / 3 / worlds)` ms) and the per-world sheets average exactly like the revealed sweep's; it preempts on losing sheets too (honest probabilities). Depth: 24 when the counted total is ≤ 3 (a 1v1 + one hidden), **4** for a 2v2 — measured on the motivating position, a 2v2 stochastic tree does not converge through the memo the way a 1v1 heal-race does (depth 4: ~50 ms / world, solved; depth 6: 3-6 s; depth 8: unsolved at a 4M-node budget), so a 2v2 gets four turns of enumerated chance and the sigmoid leaf beyond, which is what resolves the KO race the MCTS was flat on; a world that blows its budget is dropped as today. The phantom carries only what the world drew — full HP (a never-seen mon), the sampled item, no pessimistic item guess, no Choice lock — so no KO / item claim the solver makes about it is a "revealed" fact; across worlds those draws average out. The chance-free ≤2v2 solver (stage 6) is NOT extended: its exact 0/1 claims must not rest on a sampled phantom. Motivation: paired run #1 game 2672032604 t22 (2v2, one hidden): both solvers skipped, MCTS saturated (every root row 0.014-0.020), the 100% mix put "switch to Toxapex" over Shadow Ball by 0.005 — noise; the switch-in took the +2 hit and died. The fix32-vs-fix30 conditionals also read true-1v1 30% vs 35% (within noise). Off = both solvers require `hiddenCount == 0`, byte-identical. Regression: `agent_test` rebuilds that turn (flag off: `mcts` stage; flag on: `endgame1v1`, Shadow Ball in three seeded phantom worlds). |

**`gate_solver_hidden` pre-registered experiment** (round 2, 2026-08-29;
the decision rule is fixed here, before the run, and the result is reported
either way). (i) Pool leg: fix34 + `gate_solver_hidden` vs fix34, 60 games,
3 concurrent, 6 s think time (a search change):

```
ab\run-ab.ps1 -BinaryA ab\bin\botFix35.exe -BinaryB ab\bin\botFix34.exe -Games 60 -Concurrent 3 `
    -ExtraConfigA '{"gate_solver_hidden": true}'
```

A lost leg (pooled < 45%) blocks; an even leg is not disqualifying — the
flag fires on a small fraction of decisions (2v2 / 1v2 with a hidden slot),
so the headline cannot resolve it at n = 60. (ii) The conditional that can:
`tools/audit/conditionals.py pool <runDir>` bucket **`2v2-hidden`** (games
with a decision at ourAlive == 2, oppAlive == 2 counting the unrevealed
slot, hidden >= 1) — A's win rate in that bucket vs B's, plus the
`endgame1v1` stage share among those decisions in A (should be well above
0; a share near 0 means the solves blow their budget and the flag is
inert). (iii) Ship only via a paired ladder run (#2/#3 slot, ~400/side)
whose bootstrap 95% CI excludes -20 Elo, with `true 1v1` and `2v1-ahead`
not regressing. Golden pin: `docs/golden-pins/fix34-gate_solver_hidden.txt`
(`golden-replay data out --gates solverhidden`). Selfplay sanity
(`selfplay --games 100 --seed 1 --threads 2 --gates-b solverhidden`) is
recorded in the table below — NOT a decision rule (it cannot see
exploitability and its 300-iteration / 2-world decisions rarely reach a
2v2 with a hidden slot at the solver's budget).

**Parallelism under the shared tree.** `search_threads` keeps its meaning
(1 = serial, 0 = logical CPUs). The per-world tree threads the K worlds
(each with its per-world budget, aggregated in world order: bit-identical
to serial). The shared tree has one tree, so it uses *root-parallel
replicas*: T independent trees, each over all K worlds with the full
budget, seeds derived from the search seed, root tables merged by
canonical key before the single RM+. Chosen over a per-node lock because
the per-visit work is one turn simulation (~15 µs) — a lock per node or a
virtual-loss scheme would serialize on the root's few children and add
memory traffic to a trivially-copyable state — and over copy-and-merge of
subtrees because only the root table is consumed. Consequence: T = 1 is
a pure function of (roots, seed, iterations) (the identity tests), a
given T is deterministic under a seed, but T = 4 is a different (4x
larger) sample than T = 1, not the same one — unlike the per-world tree.
`opts.maxIterations` is the total; replicas split it evenly.

**Bench** (golden-replay `--bench T --gates ...`, agent position 7, 6 s /
8 worlds, fix34 tree at 3f27bcf, this 8-CPU box; one decision each, so ±10%):

| gates | T=1 wall / iterations | T=4 wall / iterations |
| --- | --- | --- |
| none (shipped) | 7.5 s / 482k | 2.0 s / 385k |
| tree | 7.8 s / 493k | 1.9 s / 504k |
| shared | 7.0 s / 500k | 6.6 s / 1,289k |
| shared,tree | 7.6 s / 402k | 6.5 s / 1,286k |
| rm | 7.4 s / 332k | 2.0 s / 262k |
| shared,rm | 7.3 s / 235k | 6.7 s / 613k |

Per iteration the shared tree costs about the same as a per-world tree
(the per-(node, world) view build replaces the per-node init); interior RM
costs ~30% (a regret sweep over both legal lists per visit). The shared
tree banks threads as iterations (2.6x at T=4), the per-world tree as wall
clock — the trade CLAUDE.md's `search_threads` note describes, now with a
mode that can actually use the nodes.

**Pool-leg recipes** (each flag alone vs the champion; 60 games; the
decision rule is CLAUDE.md's — a lost leg blocks, an even leg is not a win;
exploitability-shaped changes want the ladder):

```
ab\run-ab.ps1 -BinaryA ab\bin\botFix35.exe -BinaryB ab\bin\botFix34.exe -Games 60 -Concurrent 3 `
    -ExtraConfigA '{"gate_tree_replacement": true}'
ab\run-ab.ps1 -BinaryA ab\bin\botFix35.exe -BinaryB ab\bin\botFix34.exe -Games 60 -Concurrent 3 `
    -ExtraConfigA '{"gate_shared_tree": true}'
ab\run-ab.ps1 -BinaryA ab\bin\botFix35.exe -BinaryB ab\bin\botFix34.exe -Games 60 -Concurrent 3 `
    -ExtraConfigA '{"gate_shared_tree": true, "gate_interior_rm": true}'
```

(`botFix35` = this branch built; with all flags off it is fix34 behaviour,
so A-with-flag vs B-without is the flag's effect. `search_threads` stays
at its default 1 on both sides unless the leg is about threads.)
Pre-registered conditionals: `tree` — win rate in games with ≥ 3 opponent
faints and the "search mix" rate (pivot rows folded should not change it);
`shared` — the mixedPick rate (the pooled table has 8x the samples; the
0.10 floor may become too coarse) and win rate at ≥ 15 decisions; `rm` —
`interiorRmPicks` share (not logged yet: read it from a golden `--gates rm`
run) and the same headline.

**Selfplay sanity** (`selfplay --games 100 --seed 1 --threads 2 --gates-b
<flag>`, fix34 vs fix34+flag, NOT a decision rule — it cannot see
exploitability and inherits the sim's gaps; 300 iterations x 2 worlds per
decision, ~22 turns / game), run at 3f27bcf, A = fix34, B = fix34 + flag:

| B's flag | A-B-T | B's WR | p (exact binomial) |
| --- | --- | --- | --- |
| tree | 48-52-0 | 52.0% | 0.76 |
| shared | 53-46-1 | 46.5% | 0.55 |
| rm | 55-44-1 | 44.4% | 0.31 |
| solverhidden (round 2, at 8b7402c + the flag) | 52-47-1 | 47.5% | 0.69 |

All inside noise at n = 100 (±10%); the pool legs above are the
first real read, the paired run the judge. (`solverhidden`: 5515
decisions, 251 s wall; the driver's 300-iteration / 2-world decisions
give the solver its node budget only, so 2v2-with-hidden solves run at
depth 4 exactly as in the test.)

**Pins**: `golden-replay data out.txt --gates <flag>` dumps are the
behaviour pin of each flag (reproducible run-to-run under the fixed seeds);
keep them next to the flags-off pin when a refactor touches mcts.cpp.
`fix34-gate_solver_hidden.txt` is byte-equal to the flags-off dump at
8b7402c: the synthetic agent positions reveal the whole opposing team
whenever they are endgame-small (`golden_positions.h`, "the endgame solvers
only qualify at hidden == 0"), so no golden position reaches the hidden
branch — the flag's behaviour pin is the `agent_test` reconstruction of
2672032604 t22, and this dump only proves the flag is inert elsewhere.

## Results ledger

| date | leg | A | B | record A-B | p | conditionals | verdict |
|---|---|---|---|---|---|---|---|
| 2026-09-05 | gate-off 1 | fix35 `gate_gko:false` | fix35 | 30-30 (run-20260905-170446) | 1.00 | control arm: gKO fired on 10.8% of decisions, in 55/60 games (29 won); off arm 2v1-ahead 7/12 vs 3/6, 1v1 4/9 vs 5/9 | NULL at 60 games: the search prices what the shortcut asserts; candidate for deletion / routing into a root prior (A P2) once legs 2-3 are in |
| 2026-09-05 | gate-off 2 | fix35 `gate_finish_rule:false` + `gate_finish_discipline:false` | fix35 | 27-33 (run-20260905-180034) | 0.52 | games with the opponent <=15% at some decision: off arm 24/39 = 62% vs control 23/40 = 58% | not a loss (45.0%, at the line); no regression on the pre-registered conditional; treated as NULL at 60 games — the finish rules neither help nor hurt measurably |
| 2026-09-05 | gate-off 3 | fix35 `gate_anti_churn:false` | fix35 | 31-29 (run-20260905-185520) | 0.59 | repeat-switch rate 21% (off) vs 14% (control); games with >=3 switches in 5 turns 23 (won 26%) vs 18 (won 33%) | overall NULL, but the conditional moves as the rule predicts: churn rises and churn games are lost more often with the veto off — KEEP anti-churn |

**Off-experiment summary (2026-09-05)**: gKO and the finish rules measure null at 60 games with no conditional signal → candidates for defaulting off / deletion (A P2 routing of the gKO facts into the search as a root prior is the planned replacement); anti-churn kept on its conditional. Decision deferred until the flag-ON legs are in, then one combined `gate_gko:false + finish rules off` leg (fix36 candidate) vs fix35.
| 2026-09-05 | flag-on 1 | fix35 `gate_solver_hidden:true` | fix35 | 21-39 (run-20260905-194741) | 0.03 | reach<=3 games won 2/12 vs 11/12; 2v1-ahead 1/4 vs 7/8; 1v1 1/5 vs 4/5; 2v2-hidden 0/2 vs 3/3; solver decided 15 vs 9 decisions | **LOST — REJECTED as built.** The depth-4 per-world sheet preempts MCTS ("even when losing") with worse advice than the search in exactly the endgames it targets. Stays off. Retry only after a redesign: preempt only when the sheet is confident/near-diceless, or feed the sheet as a root prior instead of preempting; re-check the depth-4 leaf. |
| 2026-09-05 | flag-on 2 | fix35 `gate_belief:true` | fix35 | 32-28 (run-20260905-203711) | 0.79 | reach<=3 9/18 vs 11/19; 2v1-ahead 5/7 vs 9/13; 1v1 5/10 vs 5/10; held-lead 85% vs 81% | did not lose, conditionals flat — PASSES the pool gate; eligible for paired run #2 (worldSets logged for the flip metric) |
| 2026-09-06 | flag-on 3 | fix35 `gate_tree_replacement:true` | fix35 | 34-26 (run-20260906-124921) | 0.18 | reach<=3 10/16 vs 10/17; 2v1-ahead 10/10 vs 9/9; 1v1 3/5 vs 2/5; held-lead 84% vs 85% | did not lose (56.7%) — PASSES the pool gate; eligible for paired #3 |
| 2026-09-06 | flag-on 4 | fix35 `gate_shared_tree:true` | fix35 | 16-44 (run-20260906-134107) | 0.0004 | reach<=3 3/11 vs 9/12; 2v1-ahead 2/3 vs 8/9; held-lead 81% vs 95% (and reached a 0.7 lead in 27% of games vs 72%) | **LOST decisively — REJECTED as built.** With search_threads=1 the shared tree is one tree over K worlds (each iteration draws a world); the lead-reach collapse says the info-set abstraction (skipping actions illegal in the drawn world, pooled joint table) is mis-valuing ordinary midgame positions, not just endgames. Stays off; retry only after a diagnosis on golden positions (compare per-world vs shared root tables on the same seeds). |
| 2026-09-06 | flag-on 5 | fix35 `gate_interior_rm:true` | fix35 | 25-35 (run-20260906-143226) | 0.25 | reach<=3 9/19 vs 10/18; 2v1-ahead 9/12 vs 6/6; 1v1 2/7 vs 5/7; held-lead 86% vs 90% | 41.7% — below the 45% line, LOSES the leg; REJECTED (stays off). Interior RM also costs ~30% of the node rate per iteration (bench). |

**Flag-on summary (2026-09-06)**: `gate_belief` PASS (32-28) and `gate_tree_replacement` PASS (34-26) advance to paired runs #2/#3; `gate_solver_hidden`, `gate_shared_tree`, `gate_interior_rm` LOST their legs and stay off. Combined off-candidate leg (gKO + finish rules off) = the fix36 default-flip candidate, running next.
| 2026-09-06 | combined off | fix35 `gate_gko:false` + `gate_finish_rule:false` + `gate_finish_discipline:false` | fix35 | 34-26 (run-20260906-152455) | 0.23 | reach<=3 10/17 vs 8/18; 2v1-ahead 6/8 vs 6/10; 1v1 5/8 vs 3/8; held-lead 87% vs 74% | did not lose (56.7%), conditionals lean the off arm → fix36 = these three defaults flipped to false (the shortcut and the finish rules retire; the search prices what they asserted) |

**fix36 (2026-09-06)** = the three defaults flipped (`gates.h`,
`config.cpp`): `gate_gko`, `gate_finish_rule`, `gate_finish_discipline`
default `false`; the stage code stays behind the gates and `true` on all
three reproduces fix35 byte-exactly. The pre-registered rule ("delete what
measures null") is applied as a default flip rather than a deletion so a
later paired run can still switch the fix35 behaviour back on from the
config. Selfplay sanity (`selfplay --games 100 --seed 1 --threads 2
--gates-b gko,finish`, A = fix36 defaults, B = fix35 gates): A 47-53-0,
WR 47.0%, p = 0.62 — inside noise, NOT a decision rule (the pool legs
above are the measurement). Every gKO / finish-rule pin in `agent_test`
now constructs its agent with those gates explicitly on (`legacyGates()`),
and two new checks pin the shipped defaults: the classic gKO fixture
routes through the search (stage != `gko`, still clicks the KO move) and a
sub-15% opponent with a covering finisher keeps every row (no root switch
veto, the zero-damage row still in the candidate table).

**Golden pins (fix36, `docs/golden-pins/fix36-*.txt`)**: `fix36-flags-off`
is the new behaviour pin; `fix36-gates_gko_finish` (`--gates gko,finish`)
is byte-identical to `fix35-flags-off` (dumped from 1bcec6c, kept for
history) — the legacy path is intact. The flags-off dumps differ, by
design, in **10 of 420** positions (0 of 300 search positions, 10 of 120
agent positions): **9** carried `stage=gko` in the fix35 dump (agent 0, 1,
3, 5, 27, 62, 82, 116, 117 — they now read `mcts` / `mctsMix` /
`endgame1v1`, KO row priced by the search), and **1** (agent 6, Stantler
vs a 7% Tauros with a Squawkabilly behind it) is a finish-rule position:
Stantler's set carries Thunder Wave, the zero-damage row the fix35 finish
rule stripped from the root move list before the search (the root eval and
the tree's numbers move; the three damaging rows the table prints stay).
Attribution was measured, not inferred: `--gates gko` (gKO
on, finish rules off) vs the fix35 dump differs in exactly that one
position, and `--gates finish` vs the fix36 flags-off dump differs only
there and in four of the nine gKO positions (where the shortcut used to
pre-empt the finish rules). The per-flag pins `fix36-gate_tree_replacement`,
`fix36-gate_shared_tree`, `fix36-gate_interior_rm` and
`fix36-gate_solver_hidden` are regenerated on the new base (the fix34 ones
stay for history); `golden-replay` and `selfplay` accept `gko`,
`finishrule`, `finishdiscipline` and `finish` (both) as gate names.
| 2026-09-06 | fix36 gauntlet | fix36 (defaults off) | fix32 (champion) | 34-26 (run-20260906-165303) | 0.14 | reach<=3 12/22 vs 13/24; 2v1-ahead 11/14 vs 10/11; 1v1 4/8 vs 4/8; held-lead 87% vs 88% | PASSES vs the champion; fix36 advances to paired run #2 (with gate_belief on) |
