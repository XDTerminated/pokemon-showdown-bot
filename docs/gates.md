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

## Experimental flags (default off)

`gate_belief` (Bayesian opponent belief state feeding the sampled worlds),
`gate_tree_replacement` (faint replacement and pivot target as tree
decisions), `gate_shared_tree` (one information-set tree over the sampled
worlds), `gate_interior_rm` (regret matching at interior nodes),
`gate_solver_hidden` (endgame solver per sampled world when an opponent mon
is unrevealed). Each is a config key; `true` turns it on. They are research
switches: the shipped defaults are the measured configuration.
