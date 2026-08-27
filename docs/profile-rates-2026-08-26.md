# Population profile rates re-measured under the `called` definition (Step 3A)

The live `OpponentProfile` (smart_agent.cpp) computes this opponent's
pivot / setup / status rates over their logged decisions and the policy
prior shrinks them toward population constants (`kPopPivotRate` 0.152,
`kPopSetupRate` 0.07, `kPopStatusRate` 0.18, `kPopThreatPivotRate` 0.192 in
src/bot/eval/policy_prior.cpp, measured over the S27 live rows). The audit
(docs/state-audit-2026-08-26.md, LOW list) noted the constants predate the
`called` records: Sleep Talk callees, locked continuations, Struggle,
forced switches — and since Step 3A also `|drag|` arrivals and `|cant|`
turns — are no longer decisions, so the live denominator shrank and every
opponent read as "pivots slightly more than average".

## Measurement

`tools/audit/profile_rates.py` re-walks the raw replay logs of our ladder
opponents (paired-run caches acctA + acctB, main + challenger accounts,
1601 games; the S22-37 decisions.jsonl carries only OUR decisions and
cannot yield opponent rates) with both definitions:

| definition | decisions | voluntary | move decisions | setup | status | pivotRate | setupRate | statusRate |
|---|---|---|---|---|---|---|---|---|
| before (every move/switch, no drag/cant) | 35039 | 4341 | 25590 | 2589 | 4568 | 0.1239 | 0.1012 | 0.1785 |
| after (`called` skipped) | 34904 | 4341 | 25455 | 2575 | 4540 | 0.1244 | 0.1012 | 0.1784 |

## Decision: constants unchanged

The `called` definition moves the rates by < 0.001 (135 of 35k records
were called): the audit's concern is real but immaterial. The gap to the
shipped constants (pivot 0.124 vs 0.152, setup 0.101 vs 0.070) is a SAMPLE
difference — paired-run opponents of both accounts (1250-1440 band) vs the
S27 single-account session — not a definition artifact, and changing a
prior's anchor on a different population without a paired measurement is
exactly the "no shipping on noise" trap. `kPopThreatPivotRate` was not
re-measured: it needs `policy::speciesThreatens` (dex movepool typing),
which the replay-only script does not reproduce cheaply. If the anchors
are ever revisited, do it as a pre-registered A/B on the pooled rate over
all ladder caches, not by hand.
