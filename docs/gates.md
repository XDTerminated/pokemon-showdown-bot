# Gate flags (Step 2 / Phase 0c)

`choose()` is a search wrapped in ~900 lines of heuristics that pre-empt it
(guaranteed KO, priority finisher, finish rules, root switch vetoes, scored
sacks) or rewrite its answer (anti-churn, tera discipline, withdraw block).
None of those stages had ever been A/B'd on or off
(docs/architecture-review-2026-08-26.md F5). Every one now has a config
switch, default `true` = the shipped behaviour (`bot::Gates`,
`src/bot/agent/gates.h`; parsed from `gate_*` keys in the config JSON;
`SmartAgentOptions::gates` in code).

| Key | Stage | What `false` does |
| --- | --- | --- |
| `gate_gko` | 2, guaranteed-KO shortcut | The position goes through the search like any other; the KO move is still a root row. |
| `gate_priority_finisher` | 3, priority finisher | Same: the search prices the finisher. |
| `gate_finish_rule` | pre-search move filter | Opp < 15% with a covering finisher no longer strips the zero-damage rows from the root move list. |
| `gate_finish_discipline` | root switch veto (finish) | Opp < 15% and safe no longer vetoes every switch row. |
| `gate_root_switch_veto` | root switch veto (die on arrival) | No bench row is vetoed at the root (the survival-margin hold and the scored-sack branch are part of this block and go with it); `doomedIdx` still feeds the sack accounting of a search-chosen switch. |
| `gate_scored_sack` | 4, scored sack | The all-doomed scored-sack branch is skipped in both places (choose()'s root mirror falls to the survival-margin hold; pickSwitch falls to its score ranking). |
| `gate_anti_churn` | 8, emission | A repeat switch (turnsSinceSwitch <= 1) is played whenever the search chose it; no calibrated-edge test. |
| `gate_tera_rewrite` | 8, emission | The search's tera decision stands as chosen: no teraDiscipline clause chain, no sweep-denial forcing (clause logged as `search`). Shortcut/fallback paths (`withTera`) are unchanged — they have no search answer to rewrite. |
| `gate_withdraw_block` | 8, emission | A search-chosen switch is never refused for giving up the only answer to a win-condition. |

Gates change nothing about what is logged: the `reason` string and the
`stage` id of the decision log say which stage actually decided, so a gated
run's log shows the fall-through stage.

## Pre-registered off-experiments

Rules (CLAUDE.md "Validation methodology"): pool gauntlet first (2 legs x 60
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

Later candidates, in no fixed order: `gate_tera_rewrite` (the played action
is not the evaluated one), `gate_withdraw_block`, `gate_scored_sack`,
`gate_priority_finisher`, `gate_root_switch_veto` (the largest: the search
would then see every switch row and price the arrival itself).
