#!/usr/bin/env python3
"""Second opinion on our decisions: Foul Play replays our own games from our
side of the board and prices the move we actually made against its choice.

    local/reference/fp-venv/bin/python tools/ops/shadow_judge.py local/runs/run-X \\
        --games 60 --procs 10 --out build/judge.jsonl

Needs a run_ab.py run whose A side logged the protocol ("log_protocol": true).
One JSON row per decision: our move, theirs, and `regret` = their search's
win-chance estimate for its choice minus that for ours. It is one engine's
opinion, useful for finding patterns, not proof that a single move was wrong.
"""
import argparse
import asyncio
import json
import multiprocessing as mp
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "local" / "reference" / "foul-play"))
LINE = re.compile(r"^\[(battle-[^\]]+)\] (\|.*|)$")
DECIDE = re.compile(r"^\[decide\] (battle-\S+): (\S+)(?: (\d+))?( terastallize)? ?\((.*)\)$")
END = re.compile(r"^\[battle\] (WON|LOST|TIED) (battle-\S+)")


def games_of(log):
    """battle -> (events, result); events are ("frame", text) / ("decide", ...)."""
    games, buf = {}, {}
    for raw in log.read_text(errors="replace").splitlines():
        if m := LINE.match(raw):
            ev = games.setdefault(m[1], [[], None])[0]
            lines = buf.setdefault(m[1], [])
            if m[2].startswith("|request|"):
                if lines:
                    ev.append(("frame", "\n".join(lines)))
                    lines.clear()
                ev.append(("frame", m[2]))
            elif m[2].startswith(("|init|", "|title|")):
                pass  # the feed's own header stands in for these
            elif not lines and not any(e[1].startswith("|start") for e in ev if e[0] == "frame") \
                    and not m[2].startswith("|start"):
                ev.append(("frame", m[2]))  # the lobby lines arrive one by one
            else:
                lines.append(m[2])
        elif m := DECIDE.match(raw):
            if m[1] in games:
                games[m[1]][0].append(("decide", m[2], int(m[3] or 0), bool(m[4]), m[5]))
        elif (m := END.match(raw)) and m[2] in games:
            games[m[2]][1] = m[1]
    return games


class Done(Exception):
    pass


class Feed:
    """Stands in for the websocket: serves the recorded frames."""

    def __init__(self, tag, title, events):
        self.head = f">{tag}\n|init|battle\n|title|{title}\n"
        self.tag, self.events, self.i = tag, events, 0

    async def receive_message(self):
        if self.head:
            head, self.head = self.head, None
            return head
        while self.i < len(self.events):
            ev = self.events[self.i]
            self.i += 1
            if ev[0] == "frame":
                return f">{self.tag}\n{ev[1]}"
        raise Done

    def next_decision(self):
        for ev in self.events[self.i:]:
            if ev[0] == "decide":
                return ev
            if ev[1].startswith("|request|") and '"wait":true' not in ev[1]:
                return None
        return None

    async def send_message(self, *_):
        pass


def judge(job):
    tag, events, result, user, opp, ms = job
    sys.argv = ["x", "--websocket-uri", "x", "--ps-username", user, "--bot-mode",
                "accept_challenge", "--pokemon-format", "gen9randombattle", "--search-time-ms",
                str(ms), "--search-parallelism", "1", "--log-level", "CRITICAL"]
    from fp.config import FoulPlayConfig
    FoulPlayConfig.configure()
    import fp.modes.base as base
    import fp.search.main as search
    from fp.run_battle import pokemon_battle
    feed, rows = Feed(tag, f"{user} vs. {opp}", events), []

    def pick(battle):
        ours = feed.next_decision()
        battle = search.deepcopy(battle)
        n, per = battle.mode.search_params(battle)
        share, value, weight = {}, {}, {}
        for b, chance in battle.mode.prepare_battles(battle, n):
            state = search.battle_to_poke_engine_state(b).to_string()
            res = search.monte_carlo_tree_search(search.PokeEngineState.from_string(state), per)
            for o in res.side_one:
                k = o.move_choice
                share[k] = share.get(k, 0) + chance * o.visits / res.total_visits
                if o.visits:
                    value[k] = value.get(k, 0) + chance * o.total_score / o.visits
                    weight[k] = weight.get(k, 0) + chance
        value = {k: v / weight[k] for k, v in value.items()}
        best = max(share, key=share.get)
        if not ours:
            return best
        req, name = battle.request_json, None
        if ours[1] == "move":
            moves = (req.get("active") or [{}])[0].get("moves", [])
            if 0 < ours[2] <= len(moves):
                name = moves[ours[2] - 1]["id"] + ("-tera" if ours[3] else "")
        elif ours[1] == "switch":
            name = next(("switch " + p.name for p in battle.user.reserve if p.index == ours[2]), None)
        me, them = battle.user.active, battle.opponent.active
        rows.append({
            "battle": tag, "result": result, "turn": battle.turn, "force": bool(battle.force_switch),
            "ours": name, "theirs": best, "why": ours[4],
            "regret": value[best] - value[name] if name in value else None,
            "best_value": value[best], "share_ours": share.get(name), "share_theirs": share[best],
            "me": me and [me.name, round(100 * me.hp / (me.max_hp or 1))],
            "them": them and [them.name, round(100 * them.hp / (them.max_hp or 1))],
            "table": {k: [round(share[k], 3), round(value.get(k, 0), 3)] for k in share}})
        return name if name in share else best

    base.find_best_move = pick
    err = None
    try:
        asyncio.run(pokemon_battle(feed, "gen9randombattle", None))
    except Done:
        pass
    except Exception as e:  # one unreadable game must not lose the rest
        err = f"{type(e).__name__}: {e}"
    return tag, rows, err


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run", type=Path)
    ap.add_argument("--games", type=int, default=60)
    ap.add_argument("--procs", type=int, default=8)
    ap.add_argument("--ms", type=int, default=300, help="search time per sampled world")
    ap.add_argument("--out", type=Path, required=True)
    a = ap.parse_args()
    jobs = []
    for log in sorted(a.run.glob("pair*/A/bot.log")):
        k = log.parts[-3][4:]
        for tag, (events, result) in games_of(log).items():
            if result:
                jobs.append((tag, events, result, f"ABBotA{k}", f"ABBotB{k}", a.ms))
    jobs = jobs[:a.games]
    failed = n = 0
    with mp.get_context("spawn").Pool(a.procs) as pool, a.out.open("w") as out:
        for tag, rows, err in pool.imap_unordered(judge, jobs):
            n += len(rows)
            if err:
                failed += 1
                print(f"{tag}: stopped after {len(rows)} decisions: {err}")
            for r in rows:
                out.write(json.dumps(r) + "\n")
    print(f"{len(jobs)} games, {n} decisions judged, {failed} games cut short -> {a.out}")


if __name__ == "__main__":
    main()
