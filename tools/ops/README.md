# Ops scripts

Every script has a full `--help`. Outputs go to `local/` (git-ignored).

- `run_ab.py A B --games N` — offline match on the private local server, several
  pairs in parallel. Prints the record, Elo with a 95% interval and the exact
  p-value; `--sprt` stops early. 60 games only resolve about +/-90 Elo, 400
  about +/-35.
  B can be `foul-play`: the bot then plays a local copy of Foul Play in
  `local/reference/` at equal search time per move.
- `foul_play_local.py` — starts that copy on the private server without an
  outside login; `run_ab.py` calls it.
- `shadow_judge.py` — Foul Play reviews our logged games and lists the moves it
  disagrees with most. Needs `"log_protocol": true` on our side, and runs with
  `local/reference/fp-venv/bin/python`.
- `build_version.py REV --name NAME` — builds any git revision into
  `local/bin/NAME` without touching the working tree.
- `paired_run.py A B --account-1 .. --account-2 ..` — both builds on the real
  ladder at once, with the accounts swapped at half time. The swap matters:
  implied strength follows the ratings of the opponents an account is matched
  with, and earlier unswapped runs put one binary at both 1550 and 1294.
- `mutate.py` — checks that named tests really catch the bug they guard.

Keep the machine plugged in and awake (`caffeinate -i <command>`), and never
run a ladder session and an offline match at the same time: they share the CPU.
