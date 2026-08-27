"""Re-measure the population pivot / setup / status rates of OUR ladder
opponents under the live BattleState's `called` definition (Step 3 / S10).

Sources: the paired-run replay caches (acctA + acctB, main + challenger
accounts, ~1600 games). Two definitions per rate:

  before  every opponent |move| (Sleep Talk callees, locked continuations,
          Struggle included) and every non-lead |switch| (item/ability-forced
          ones counted as voluntary) is a decision; |drag| and |cant| absent —
          how the shipped constants were measured (S27 rows, pre-`called`).
  after   the live definition: called records ([from]-tagged moves, Struggle,
          |cant| turns, |drag| arrivals, Eject/Emergency-Exit switches) are
          not decisions; post-faint switches stay in the denominator but are
          not pivots.

pivotRate  = voluntary switches / decisions
setupRate  = setup moves (search::isSetupMoveId) / move decisions
statusRate = Status-category non-setup moves / move decisions
"""
import json
import os
import re
import sys

ROOT = "C:/ProgramFolder/pokemon-showdown-bot"
SCRATCH = ("C:/Users/sgupt/AppData/Local/Temp/claude/c--ProgramFolder-pokemon-showdown-bot/"
           "e650a5f2-53e7-45f5-a484-14c9035cd74e/scratchpad")
BOTS = {"existingbalance376", "existingbalance377"}

SETUP = set("""acidarmor agility autotomize bellydrum bulkup calmmind clangoroussoul coil
cosmicpower curse dragondance filletaway flamecharge growth honeclaws howl irondefense
meteorbeam nastyplot noretreat poweruppunch quiverdance rockpolish shellsmash shiftgear
swordsdance tailglow takeheart tidyup trailblaze victorydance workup geomancy shelter
amnesia""".split())


def to_id(s):
    return re.sub(r"[^a-z0-9]", "", s.lower())


moves = json.load(open(os.path.join(ROOT, "data/moves.json"), encoding="utf8"))
category = {k: v.get("category", "") for k, v in moves.items()}


class Tally:
    def __init__(self):
        self.decisions = 0
        self.voluntary = 0
        self.move_decisions = 0
        self.setup = 0
        self.status = 0

    def rates(self):
        return (self.voluntary / max(1, self.decisions),
                self.setup / max(1, self.move_decisions),
                self.status / max(1, self.move_decisions))


before, after = Tally(), Tally()
games = 0


def walk(log, opp):
    global games
    games += 1
    lead_seen = False
    turn = 0
    awaiting_replacement = False
    forced_next = False
    for line in log.split("\n"):
        if not line.startswith("|"):
            continue
        args = line.split("|")[1:]
        t = args[0]
        rest = args[1:]
        if t == "turn":
            turn = int(rest[0]) if rest and rest[0].isdigit() else turn + 1
            forced_next = False
            continue
        ident = rest[0] if rest else ""
        theirs = ident.startswith(opp)
        if t == "faint" and theirs:
            awaiting_replacement = True
            continue
        if t == "-enditem" and theirs and len(rest) > 1 and to_id(rest[1]) in ("ejectbutton", "ejectpack"):
            forced_next = True
            continue
        if t == "-activate" and theirs and len(rest) > 1 and to_id(rest[1]) in ("abilityemergencyexit", "abilitywimpout"):
            forced_next = True
            continue
        if not theirs:
            continue
        if t == "switch":
            if not lead_seen:
                lead_seen = True
                continue
            from_tag = next((a for a in rest[2:] if "[from]" in a), None)
            forced = forced_next or (from_tag is not None and ("item:" in from_tag or "ability:" in from_tag))
            forced_next = False
            post_faint = awaiting_replacement
            awaiting_replacement = False
            before.decisions += 1
            if not post_faint:
                before.voluntary += 1
            if forced:
                continue  # called
            after.decisions += 1
            if not post_faint:
                after.voluntary += 1
        elif t == "drag":
            awaiting_replacement = False
            # before: absent; after: called -> not a decision
        elif t == "cant":
            pass  # before: absent; after: called
        elif t == "move" and len(rest) > 1:
            forced_next = False
            mid = to_id(rest[1])
            from_tag = next((a for a in rest[2:] if "[from]" in a), None)
            if from_tag is not None and "ability:" in from_tag:
                continue  # not their move at all (both definitions)
            called = from_tag is not None or mid == "struggle"
            for tally, include in ((before, True), (after, not called)):
                if not include:
                    continue
                tally.decisions += 1
                tally.move_decisions += 1
                if mid in SETUP:
                    tally.setup += 1
                elif category.get(mid) == "Status":
                    tally.status += 1


for acct in ("acctA", "acctB"):
    d = os.path.join(SCRATCH, acct, "replays")
    for f in sorted(os.listdir(d)):
        try:
            r = json.load(open(os.path.join(d, f), encoding="utf8"))
        except Exception:
            continue
        players = [to_id(p) for p in r.get("players", [])]
        if len(players) != 2:
            continue
        if players[0] in BOTS and players[1] not in BOTS:
            opp = "p2"
        elif players[1] in BOTS and players[0] not in BOTS:
            opp = "p1"
        else:
            continue
        walk(r.get("log", ""), opp)

print(f"games={games}")
for name, t in (("before", before), ("after", after)):
    p, s, st = t.rates()
    print(f"{name}: decisions={t.decisions} voluntary={t.voluntary} moveDecisions={t.move_decisions} "
          f"setup={t.setup} status={t.status}")
    print(f"{name}: pivotRate={p:.4f} setupRate={s:.4f} statusRate={st:.4f}")
