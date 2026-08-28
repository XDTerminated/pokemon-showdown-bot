# Paired ladder runs

One row per run, appended by tools/ops/paired-run.ps1 (A = side acctA / the
candidate, B = side acctB / the baseline; implied strengths from replay
opponent ratings, clipped to the shared battle-id window; the difference is
the drift-free headline, the bootstrap CI resamples games per side).

| date | label | out | games A / B | record A / B | implied A | implied B | diff A-B | 95% CI | hours | conditionals |
|---|---|---|---|---|---|---|---|---|---|---|
| 2026-08-27 | botFix32.exe vs botFix30.exe | out1 | 400 | 88-78 / 97-84 | 1394+/-28 (n=164) | 1418+/-26 (n=180) | -24 (sd 38, z=-0.62, p=0.535) | [-97, +59] | 10.7 | A botFix32.exe: reach<=3: 17/36 = 47.2%  (36/164 = 22.0% of games); A botFix32.exe: 2v1-ahead: 16/22 = 72.7%  (22/164 = 13.4% of games); A botFix32.exe: true 1v1: 8/18 = 44.4%  (18/164 = 11.0% of games); A botFix32.exe: held-lead@0.7: 62/75 = 82.7%  (75/164 = 45.7% of games); A botFix32.exe: +1-mon@t25: 12/22 = 54.5%  (22/164 = 13.4% of games); B botFix30.exe: reach<=3: 15/38 = 39.5%  (38/180 = 21.1% of games); B botFix30.exe: 2v1-ahead: 12/19 = 63.2%  (19/180 = 10.6% of games); B botFix30.exe: true 1v1: 5/16 = 31.2%  (16/180 = 8.9% of games); B botFix30.exe: held-lead@0.7: 57/73 = 78.1%  (73/180 = 40.6% of games); B botFix30.exe: +1-mon@t25: 6/16 = 37.5%  (16/180 = 8.9% of games) |

Note on the 2026-08-27 row: FRAGMENT 1 only (164/180 clipped games of 400/side) — the run was stopped during an unrecovered login-retry loop; not a verdict. Resume with `-OutName out2 -Games 230` and pool.
| 2026-08-27 | botFix32.exe vs botFix30.exe | out2 | 230 | 35-28 / 31-31 | 1573+/-46 (n=61) | 1433+/-45 (n=62) | +140 (sd 64, z=+2.19, p=0.028) | [+16, +275] | 1.8 | A botFix32.exe: reach<=3: 7/13 = 53.8%  (13/61 = 21.3% of games); A botFix32.exe: 2v1-ahead: 7/11 = 63.6%  (11/61 = 18.0% of games); A botFix32.exe: true 1v1: 1/6 = 16.7%  (6/61 = 9.8% of games); A botFix32.exe: held-lead@0.7: 24/31 = 77.4%  (31/61 = 50.8% of games); A botFix32.exe: +1-mon@t25: 6/8 = 75.0%  (8/61 = 13.1% of games); B botFix30.exe: reach<=3: 9/17 = 52.9%  (17/62 = 27.4% of games); B botFix30.exe: 2v1-ahead: 8/11 = 72.7%  (11/62 = 17.7% of games); B botFix30.exe: true 1v1: 1/4 = 25.0%  (4/62 = 6.5% of games); B botFix30.exe: held-lead@0.7: 21/30 = 70.0%  (30/62 = 48.4% of games); B botFix30.exe: +1-mon@t25: 7/9 = 77.8%  (9/62 = 14.5% of games) |

Pooled fragments 1+2 (inverse-variance, 2026-08-27 21:05): +19 Elo, sd 33, z=+0.57, p=0.57, approx 95% CI [-45, +83] — n=225/242 clipped games of the 400/side target; CI includes -20, NOT a promotion yet. Fragment 3: `-OutName out3 -Games 170`.
| 2026-08-28 | botFix32.exe vs botFix30.exe | out3 | 170 | 19-23 / 17-22 | 1540+/-57 (n=38) | 1368+/-56 (n=39) | +171 (sd 80, z=+2.13, p=0.033) | [+13, +331] | (stopped by user) | A: reach<=3 3/13, 2v1-ahead 1/2, 1v1 1/3; B: reach<=3 5/13, 2v1-ahead 2/5, 1v1 4/9 (audited by hand: the wrapper's audit step exited 4) |

Pooled fragments 1+2+3 (inverse-variance, 2026-08-28): +41 Elo, sd 30, z=+1.34, p=0.18, approx 95% CI [-19, +100] (n=263/281 of 400/side). Positive, CI lower edge at the -20 line — fragment 4 (`-OutName out4 -Games 130`) launched 2026-08-28 13:15 to complete the pre-registered sample. Note: side A's opponent mean is ~130-160 higher than B's in fragments 2-3 (376 climbed); implied strength conditions on it.
