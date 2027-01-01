# Gate flags (Step 2 / Phase 0c)

`choose()` is a search wrapped in ~900 lines of heuristics that pre-empt it
(guaranteed KO, priority finisher, finish rules, root switch vetoes, scored
sacks) or rewrite its answer (anti-churn, tera discipline, withdraw block).
None of those stages had ever been A/B'd on or off
(docs/internal/architecture-review-2026-08-26.md F5). Every one now has a config
switch (`bot::Gates`, `src/bot/agent/gates.h`; parsed from `gate_*` keys
in the config JSON; `SmartAgentOptions::gates` in code). The default of
each flag IS the shipped behaviour, and since **fix36 (2026-09-06)** that
is no longer uniformly `true`: the guaranteed-KO shortcut and both finish
rules measured null / negative on the results ledger below and ship
**off** — the code stays behind the gate, so `gate_gko: true` +
`gate_finish_rule: true` + `gate_finish_discipline: true` reproduces the
fix35 bot exactly (golden pin `docs/internal/golden-pins/fix36-gates_gko_finish.txt`).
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
| `gate_belief` | 7, world sampling + root import | `false` | **`true`** (Step 7 live half, docs/internal/belief-state-2026-08-27.md): the battle state keeps one live `OpponentBelief` per opponent mon (`BeliefTracker`: reveals, the Boots read, damage bands from their hits into our known active, turn order against our exact speed — never the click term); `sampleWorld` draws each revealed mon's (role, item, ability) from it instead of uniformly over the compatible roles (importance weight 1: the belief is the proposal, so Step 3's likelihood world weights read 1), and the root's item / ability pins read the belief's support — the single-candidate pin, the pessimistic Band / Specs / Life Orb guess over the belief-supported items, and the manager's Choice Scarf read replaced by a soft pin at P(Scarf) >= 0.5 (flagged `itemPessimistic`, re-drawn per world). `false` = the shipped behaviour, byte-identical (golden-replay dump unchanged; the state never builds a belief). `worldSets` is logged either way. |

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

### Search-first flags (2026-12)

**On by default since 2026-12-22:** `gate_lean_eval`, `gate_search_replacement`,
`gate_trust_search`, `gate_firm_pick`, `gate_our_puct` and `gate_learned_eval`,
with `sample_worlds` 16 (32 until 2026-12-23). The rest of this table is off. Set those six to
`false` for the earlier hand-written rules; with `gate_trust_search` on, the
individual rules in the table above stay off whatever their own key says.
In code and tests the old set is `Gates::handRules()`, and `--gates hand` in
`golden-replay` and `selfplay`.

Against Foul Play at equal time (1 s a move, 400 games): 153-209 before the
double-faint fix, 174-220 after it, 210-190 and then 185-202 with the learned
score and 32 worlds: 395-392 together, level within about 25 Elo either way.

On the ladder (2026-12-23, 16 s of search over 8 threads, about 2 s a move):
63-36, displayed rating 1547 -> 2039, implied strength 2014 +/- 39 (one
standard error) from opponent ratings averaging 1891. Conditions differ between
sessions, so this is not a comparison with older builds.

Found by comparing decisions with Foul Play, a strong open-source bot that also
searches without a neural network. Self-play records are the variant's wins
first. A 1000-game match resolves about +/-22 Elo.

| Key | What `true` changes | Self-play |
|---|---|---|
| `gate_lean_eval` | Positions score material, status, hazards and boosts only. Much faster per position. | 459-338 at a fixed 200 iterations, 256-243 at longer time |
| `gate_search_replacement` | Our forced switches (a faint, our pivot move) are chosen by the search, not a hand-written score. | 546-453 |
| `gate_trust_search` | The search's move is played: no switch vetoes, sacks, anti-churn, withdraw block, tera rewrite, priority finisher, or no-progress / recoil / repeat-Protect vetoes. Overrides those individual gates. | 539-456 |
| `gate_firm_pick` | The root mix only draws among moves holding a 0.30 share or more (0.10 otherwise). | 530-462 |
| `gate_our_puct` | Our side explores with PUCT and a flat prior, like the opponent's side, instead of UCB1. | 538-458 |
| `gate_root_explore` | One root visit in four tours our moves in turn, so an early leader cannot starve the rest. | 481-515, no clear effect |
| `gate_sleep_odds` | After its first lost turn, an inflicted sleep can end on any click instead of lasting a fixed turn more. | 501-496, no clear effect |
| `gate_learned_eval` | Positions are scored with weights fitted to 11,600 finished self-play games (`tools/ml/fit_eval.py`), including the actives' damage and speed matchup. | 2094-1888 over two runs, about +18 Elo at equal iterations (roughly 15% slower) |
| `gate_root_centre` | A number, default 1: leaves are scored relative to the current position. 0 scores the win chance of the position reached. | 0: 515-481; 0.5: 513-480; with the learned score 507-488. No clear effect |
| `gate_opp_tera` | The opponent may terastallize any mon in every sampled world. | 507-486, no clear effect |
| `gate_tera_dear` | Spending tera costs 75 eval points, not 25. | 501-496, no clear effect |
| `gate_visit_pick` | The root plays by visit share instead of the regret-matching mix. | 465-528, then 501-494 with `gate_trust_search` |
| `gate_uniform_prior` | Opponent moves lose the imitation prior. | 423-573, keep off |

Second round (2026-12-23), 1000 games each at 2000 iterations x 8 worlds, the
variant's wins first. Nothing here beat the defaults, so all stay off:

| Key | What it changes | Self-play |
|---|---|---|
| `gate_plan_eval` | The learned score also reads who beats whom across both benches. Predicts the winner of self-play games better (held-out log loss 0.5134 against 0.5240 on 12,000 games). | 498-494 (weights from the first 3,000 games) |
| `gate_puct` | Exploration constant, default 1.25. | 0.7: 481-512; 2.5: 448-540 |
| `gate_fpu` | An untried move counts as the node's average minus this, instead of every move being tried once first. | 0: 498-495; 0.1: 474-514; 0.25: 464-533 |
| `gate_leaf_scale` | Steepness of score to win chance, default 1. | 0.7: 478-510; 1.5: 492-506 |
| `gate_our_prior` | The human-move model also steers OUR side, with this share. | 0.35: 465-531; 0.7: 463-533 |
| `gate_their_prior` | Its share for the opponent (default 0.35, later 0.50). | 0.2: 509-486; 0.7: 506-487 |
| `gate_solver_depth` | N > 0 deepens the endgame solver step by step; -1 turns it off. | off against on, 1500 endgames of <= 3 mons from both sides: 33 differed, 19-14; N > 0 not finished |

Third round (2026-12-31), 1000 games each at 2000 iterations x 8 worlds. All off:

| Key | What it changes | Self-play |
|---|---|---|
| `gate_belief` | The sampled sets also weigh damage taken and turn order. | 518-478, then 512-482 on a fresh seed: 1030-960 together, about +12 Elo (+/- 15), not conclusive |
| `gate_joint_root` | One root mix solved against all sampled worlds at once, instead of averaging each world's own answer. | 478-515, no clear effect |
| `gate_shared_tree` | One tree over all worlds. | 17-42 (60 games), as in September |
| `gate_shared_informed` | The same tree, but the opponent's statistics are kept per world, since they know their own team. | 457-534 |

Worlds, at the same total iterations against 8 (32,000 a move): 2 worlds
390-605, 4 worlds 468-526, 16 worlds 532-465, 32 worlds 503-491. Splitting the budget over more sampled opponent teams beats searching
fewer of them deeper.

At 320,000 iterations a move, about a sixteenth of the ladder budget
(2026-12-23, `local/bin/r3-selfplay`), against 32 worlds x 10,000:

| Setting | Result |
|---|---|
| 16 worlds x 20,000 | 218-181, then 320-277 on a fresh seed: 538-458 together, about +28 Elo (+/- 22) |
| 64 worlds x 5,000 | 205-195, no clear effect |
| 32 worlds x 30,000 (3x the thinking) | 203-195, no clear effect |

So `sample_worlds` went from 32 to 16. Not tested at the full ladder budget,
where more worlds could pay better, and the 2039 ladder run used 32.
