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
  ignored — the launcher may still be bringing a side up).

Conditional analyses (endgame / lead buckets for pool and paired runs) now
live in `tools/audit/conditionals.py` (`pool <runDir>...` and
`paired --log-a/--decisions-a/--log-b/--decisions-b`); the three
per-round scripts that used to sit here were folded into it.

Ops runbook bits that live in CLAUDE.md: resume recipes, machine-sleep
warning (disable sleep for overnight runs; hung bots after wake need
killing; nametaken ghosts clear in ~5-90 min).
