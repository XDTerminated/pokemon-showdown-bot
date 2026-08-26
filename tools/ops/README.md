# Ops scripts (paired-run operation + conditional analyses)

Promoted from session scratchpads 2026-08-25 — these ran the v3-v6 paired
runs. They hardcode the acctA/acctB paired-run homes and per-attempt log
names (outN.txt) at the top of each file: EDIT THOSE FIRST for a new run.

- paired-launch.ps1 — ghost-safe launcher: starts both bots, verifies the
  login survives >= 100s (a slow |nametaken| rejection fooled a 45s check),
  retries up to 20x with 10-min waits while server-side ghost sessions
  clear. Set the two exe names + out file per run/attempt.
- paired-watcher.ps1 — stop-loss: creates stop.grind in a side's working
  dir at WR < 0.40 after 120+ games (16h deadline). Set the out file.
- endgame_conditional_pool.py / lead_conditional_pool.py — pool-run (A/B
  harness layout) conditionals: <=3-mon endgame WR, 2v1-ahead, held-lead,
  +1-mon@t25. Args: run dirs.
- endgame_conditional_acct.py — the same buckets (incl. true-1v1) for
  paired-run (acct dir layout) logs; edit the hardcoded paths/log names.

Ops runbook bits that live in CLAUDE.md: resume recipes, machine-sleep
warning (disable sleep for overnight runs; hung bots after wake need
killing; nametaken ghosts clear in ~5-90 min). Since 2026-08-25 the bot
itself retries |nametaken| with backoff (net::LoginRetry, config
login_retry_max / login_retry_base_s), so the launcher's 100s-restart
loop is a fallback rather than the mechanism.
