# Ops scripts (paired-run operation)

Promoted from session scratchpads 2026-08-25 — these ran the v3-v6 paired
runs. Both scripts take a `param()` block; since 2026-08-26 (master plan
Step 0) `-HomeDir`, `-ExeA`/`-ExeB` and `-OutName` are mandatory — a new
run always names its own home, binaries and log — while the side names
(`acctA`/`acctB`) and `-BinDir` (`ab\bin`) keep their defaults.

Layout both scripts assume: `<HomeDir>\<side>\` holds that side's
`grind.json` (the bot config, positional argument), and receives
`<OutName>.txt` / `err<N>.txt` (stdout/stderr), `pid`, `decisions.jsonl`,
`stop.grind`, `watcher.log`.

- `paired-launch.ps1` — ghost-safe launcher. Parameters: `-HomeDir`
  (mandatory), `-BinDir` (default `ab\bin`), `-ExeA`/`-ExeB` (mandatory),
  `-SideA`/`-SideB`, `-OutName` (mandatory), `-ConfigName`,
  `-LoginWaitSec` (100), `-MaxTries` (20), `-RetryWaitSec` (600).
  A side counts as up when its out file contains `[login] Logged in`
  (the bot retries `|nametaken|` in-process since fix29 — net::LoginRetry,
  config `login_retry_max` / `login_retry_base_s` — so "process still
  alive after 100 s" no longer means "logged in"; a live-but-not-logged-in
  process is waited on, an exited one is relaunched). Writes each side's
  PID to `<side>\pid`.
- `paired-watcher.ps1` — stop-loss. Parameters: `-HomeDir` (mandatory),
  `-SideA`/`-SideB`, `-OutName` (mandatory), `-MinGames` (120), `-StopWR` (0.40), `-PollSec` (300),
  `-DeadlineHours` (16). Creates `stop.grind` in a side's home at
  WR < StopWR after MinGames decided games. Exits when both `pid` files
  exist and neither process is alive (before both exist, zero alive is
  ignored — the launcher may still be bringing a side up). `-Sprt`
  (+ `-SprtMinGames 150 -SprtP0 0.5 -SprtP1 0.55 -SprtAlpha/-SprtBeta
  0.05`) adds an early stop: each side's own W/L is run through
  `tools/audit/sprt.py` every poll, and BOTH sides get `stop.grind` only
  when the two verdicts are opposite (A accepts H1 while B accepts H0 or
  vice versa) — a same-direction crossing is the environment term.
- `paired-run.ps1` (Step 8) — the whole run in one command:
  `powershell -File tools\ops\paired-run.ps1 -HomeDir <dir> -ExeA <a.exe>
  -ExeB <b.exe> -OutName outNN -Games 400 [-AccountA .. -AccountB ..]
  [-Sprt] [-Label "fix32 vs fix30"] [-WhatIf]`. Writes both `grind.json`
  configs (CLAUDE.md "Grind config" values; guest accounts, empty
  passwords, absolute `data_dir`, `seed` 0), runs paired-launch.ps1 then
  paired-watcher.ps1, then `tools/audit/paired.py` (replay fetch +
  implied strengths + paired difference + bootstrap CI + endgame
  conditionals) and `tools/audit/conditionals.py paired`, and appends one
  markdown row (record, implied strengths, diff, p, CI, hours,
  conditionals) to `docs/internal/paired-runs.md` (created with a header on first
  use; `-Ledger` overrides). `-WhatIf` writes the configs and prints the
  commands only. A fragmented run (sleep / outage) is resumed by rerunning
  with a new `-OutName` and the same `-HomeDir`; each fragment gets its
  own ledger row, pooling stays a manual paired.py call over the logs.

Conditional analyses (endgame / lead buckets for pool and paired runs) now
live in `tools/audit/conditionals.py` (`pool <runDir>...` and
`paired --log-a/--decisions-a/--log-b/--decisions-b`); the three
per-round scripts that used to sit here were folded into it.

Ops runbook bits: the grind-config template and the stop-loss / machine-
sleep rules are in CLAUDE.md "Operations" and "Validation"; resuming a
fragmented run is the `paired-run.ps1` recipe above (new `-OutName`, same
`-HomeDir`, pool the fragments with a manual `paired.py` call); the
fragmentation history of v5/v6 (network outage, machine sleep, nametaken
ghosts clearing in ~5-90 min) is in `docs/internal/history.md` "Paired runs".
