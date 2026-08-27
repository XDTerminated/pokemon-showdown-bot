# Paired ladder runs

One row per run, appended by tools/ops/paired-run.ps1 (A = side acctA / the
candidate, B = side acctB / the baseline; implied strengths from replay
opponent ratings, clipped to the shared battle-id window; the difference is
the drift-free headline, the bootstrap CI resamples games per side).

| date | label | out | games A / B | record A / B | implied A | implied B | diff A-B | 95% CI | hours | conditionals |
|---|---|---|---|---|---|---|---|---|---|---|
| 2026-08-27 | botFix32.exe vs botFix30.exe | out1 | 400 | 88-78 / 97-84 | 1394+/-28 (n=164) | 1418+/-26 (n=180) | -24 (sd 38, z=-0.62, p=0.535) | [-97, +59] | 10.7 | A botFix32.exe: reach<=3: 17/36 = 47.2%  (36/164 = 22.0% of games); A botFix32.exe: 2v1-ahead: 16/22 = 72.7%  (22/164 = 13.4% of games); A botFix32.exe: true 1v1: 8/18 = 44.4%  (18/164 = 11.0% of games); A botFix32.exe: held-lead@0.7: 62/75 = 82.7%  (75/164 = 45.7% of games); A botFix32.exe: +1-mon@t25: 12/22 = 54.5%  (22/164 = 13.4% of games); B botFix30.exe: reach<=3: 15/38 = 39.5%  (38/180 = 21.1% of games); B botFix30.exe: 2v1-ahead: 12/19 = 63.2%  (19/180 = 10.6% of games); B botFix30.exe: true 1v1: 5/16 = 31.2%  (16/180 = 8.9% of games); B botFix30.exe: held-lead@0.7: 57/73 = 78.1%  (73/180 = 40.6% of games); B botFix30.exe: +1-mon@t25: 6/16 = 37.5%  (16/180 = 8.9% of games) |

Note on the 2026-08-27 row: FRAGMENT 1 only (164/180 clipped games of 400/side) — the run was stopped during an unrecovered login-retry loop; not a verdict. Resume with `-OutName out2 -Games 230` and pool.
