# Ops scripts (paired-run operation)

Promoted from session scratchpads 2026-08-25 — these ran the v3-v6 paired
runs. Both scripts take a `param()` block; the defaults are the v6 values
(the 2026-08 scratchpad as `-HomeDir`, `acctA`/`acctB` side directories,
`out16` log name) so that an old invocation still works, but a new run
should pass its own values rather than editing the files.

Layout both scripts assume: `<HomeDir>\<side>\` holds that side's
`grind.json` (the bot config, positional argument), and receives
`<OutName>.txt` / `err<N>.txt` (stdout/stderr), `pid`, `decisions.jsonl`,
`stop.grind`, `watcher.log`.

- `paired-launch.ps1` — ghost-safe launcher. Parameters: `-HomeDir`,
  `-BinDir` (default `ab\bin`), `-ExeA`/`-ExeB` (default botFix28/botFix25),
  `-SideA`/`-SideB`, `-OutName` (default `out16`), `-ConfigName`,
  `-LoginWaitSec` (100), `-MaxTries` (20), `-RetryWaitSec` (600).
  A side counts as up when its out file contains `[login] Logged in`
  (the bot retries `|nametaken|` in-process since fix29 — net::LoginRetry,
  config `login_retry_max` / `login_retry_base_s` — so "process still
  alive after 100 s" no longer means "logged in"; a live-but-not-logged-in
  process is waited on, an exited one is relaunched). Writes each side's
  PID to `<side>\pid`.
- `paired-watcher.ps1` — stop-loss. Parameters: `-HomeDir`, `-SideA`/`-SideB`,
  `-OutName`, `-MinGames` (120), `-StopWR` (0.40), `-PollSec` (300),
  `-DeadlineHours` (16). Creates `stop.grind` in a side's home at
  WR < StopWR after MinGames decided games. Exits when both `pid` files
  exist and neither process is alive (before both exist, zero alive is
  ignored — the launcher may still be bringing a side up).

Conditional analyses (endgame / lead buckets for pool and paired runs) now
live in `tools/audit/conditionals.py` (`pool <runDir>...` and
`paired --log-a/--decisions-a/--log-b/--decisions-b`); the three
per-round scripts that used to sit here were folded into it.

Ops runbook bits that live in CLAUDE.md: resume recipes, machine-sleep
warning (disable sleep for overnight runs; hung bots after wake need
killing; nametaken ghosts clear in ~5-90 min).
