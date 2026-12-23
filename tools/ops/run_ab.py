#!/usr/bin/env python3
"""Offline A/B match: two bot binaries on a private local Showdown server.

    python tools/ops/run_ab.py local/bin/new local/bin/old --games 60
    python tools/ops/run_ab.py BIN BIN --games 60 --extra-a '{"gate_belief": true}'
    python tools/ops/run_ab.py BIN BIN --games 6 --time-ms 500 --worlds 4   # smoke
    python tools/ops/run_ab.py BIN foul-play --games 60 --time-ms 1000

B = foul-play plays local/reference/foul-play on one core. It searches two
sampled worlds in turn for the full time setting each, so it is given half of
--time-ms: both sides then get the same search time per move.

--pairs independent A/B pairs play at once (one server, separate accounts), so
throughput scales with cores while every bot keeps a core to itself. Each pair
lives in local/runs/run-<stamp>/pair<k>/{A,B}/ with its config, bot.log and
decisions.jsonl. Only processes started here are ever stopped.

The server is cloned by tools/setup.sh and bound to 127.0.0.1.
"""
import argparse
import json
import math
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SERVER = ROOT / "local" / "server" / "pokemon-showdown"
sys.path.insert(0, str(ROOT / "tools" / "audit"))
import sprt  # noqa: E402

FOUL_PLAY_PY = ROOT / "local" / "reference" / "fp-venv" / "bin" / "python"

RESULT = re.compile(r"^\[battle\] (WON|LOST|TIED) ", re.M)


def tally(logs):
    n = {"WON": 0, "LOST": 0, "TIED": 0}
    for p in logs:
        if p.exists():
            for m in RESULT.finditer(p.read_text(errors="replace")):
                n[m[1]] += 1
    return n["WON"], n["LOST"], n["TIED"]


def binomial_p(w, n):
    """Exact two-sided p against 0.5, ties dropped."""
    if n == 0:
        return 1.0
    pmf = [math.comb(n, k) / 2 ** n for k in range(n + 1)]
    return min(1.0, sum(x for x in pmf if x <= pmf[w] * (1 + 1e-7)))


def elo(w, n):
    """(point, low, high) Elo difference with a Wilson 95% interval."""
    def f(p):
        return float("inf") if p >= 1 else float("-inf") if p <= 0 else 400 * math.log10(p / (1 - p))
    z, p = 1.96, w / n
    mid = (p + z * z / (2 * n)) / (1 + z * z / n)
    half = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n)) / (1 + z * z / n)
    return f(p), f(mid - half), f(mid + half)


def wait_for(cond, seconds, what, procs):
    end = time.time() + seconds
    while time.time() < end:
        if cond():
            return
        for p in procs:
            if p.poll() is not None:
                sys.exit(f"[ab] a process exited while waiting for {what}")
        time.sleep(0.25)
    sys.exit(f"[ab] timed out waiting for {what}")


def port_open(port):
    with socket.socket() as s:
        s.settimeout(0.5)
        return s.connect_ex(("127.0.0.1", port)) == 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("a", type=Path)
    ap.add_argument("b", type=Path)
    ap.add_argument("--games", type=int, default=60)
    ap.add_argument("--pairs", type=int, default=max(1, (os.cpu_count() or 4) // 3),
                    help="A/B pairs playing at once (default: cores / 3)")
    ap.add_argument("--time-ms", type=int, default=6000)
    ap.add_argument("--worlds", type=int, default=8)
    ap.add_argument("--extra-a", type=json.loads, default={}, help="JSON merged into A's config")
    ap.add_argument("--extra-b", type=json.loads, default={}, help="JSON merged into B's config")
    ap.add_argument("--sprt", action="store_true",
                    help="stop early at a 0.50-vs-0.55 SPRT boundary (alpha = beta = 0.05)")
    ap.add_argument("--port", type=int, default=8123)
    ap.add_argument("--timeout-min", type=float, default=0, help="0 = estimate from the settings")
    args = ap.parse_args()

    foul_play = str(args.b) == "foul-play"
    bins = {"A": args.a.resolve(), "B": FOUL_PLAY_PY if foul_play else args.b.resolve()}
    for p in bins.values():
        if not p.is_file():
            sys.exit(f"no such binary: {p}")
    if not (SERVER / "dist").is_dir():
        sys.exit("local server missing: run tools/setup.sh")
    if port_open(args.port):
        sys.exit(f"port {args.port} is already in use; pass --port")
    pairs = max(1, min(args.pairs, args.games))
    share = [args.games // pairs + (k < args.games % pairs) for k in range(pairs)]
    timeout = args.timeout_min * 60 or 300 + 2 * max(share) * (60 + 0.1 * args.time_ms)

    run = ROOT / "local" / "runs" / time.strftime("run-%Y%m%d-%H%M%S")
    procs, logs_a, bots_a, bots_b = [], [], [], []
    orphaned = {}  # pair -> when its B was first seen gone while A still played

    def start(cmd, cwd, log):
        p = subprocess.Popen([str(c) for c in cmd], cwd=cwd, stdout=open(log, "wb"),
                             stderr=subprocess.STDOUT, start_new_session=True)
        procs.append(p)
        return p

    def bot(side, k):
        home = run / f"pair{k}" / side
        home.mkdir(parents=True)
        if side == "B" and foul_play:
            return start([bins["B"], ROOT / "tools" / "ops" / "foul_play_local.py",
                          "--websocket-uri", f"ws://127.0.0.1:{args.port}/showdown/websocket",
                          "--ps-username", f"ABBotB{k}", "--bot-mode", "accept_challenge",
                          "--pokemon-format", "gen9randombattle", "--search-parallelism", 1,
                          "--search-time-ms", args.time_ms // 2, "--run-count", share[k],
                          "--log-level", "INFO"], home, home / "bot.log"), home / "bot.log"
        cfg = {"server_url": f"ws://127.0.0.1:{args.port}/showdown/websocket", "local": True,
               "username": f"ABBot{side}{k}", "password": "", "format": "gen9randombattle",
               "agent": "mcts", "search_time_ms": args.time_ms, "sample_worlds": args.worlds,
               "ladder": False, "max_battles": share[k], "concurrent_battles": 1,
               "data_dir": str(ROOT / "data")}
        cfg.update({"challenge_user": f"ABBotB{k}"} if side == "A"
                   else {"accept_from": [f"ABBotA{k}"]})
        cfg.update(args.extra_a if side == "A" else args.extra_b)
        (home / "config.json").write_text(json.dumps(cfg, indent=2))
        return start([bins[side], "config.json"], home, home / "bot.log"), home / "bot.log"

    login_line = "Waiting for a" if foul_play else "Logged in"
    verdict = ""
    try:
        run.mkdir(parents=True)
        for side, p in bins.items():  # the binary may be rebuilt mid-run: play a copy
            if side == "B" and foul_play:
                continue  # a venv's Python only works in place
            bins[side] = Path(shutil.copy2(p, run / f"bin{side}"))
        srv = start(["node", "pokemon-showdown", "start", args.port, "--no-security"],
                    SERVER, run / "server.log")
        wait_for(lambda: port_open(args.port), 120, "the server", [srv])
        for k in range(pairs):
            p, log = bot("B", k)
            bots_b.append(p)
            wait_for(lambda: login_line in log.read_text(errors="replace"), 60, f"B{k} login", [p])
            p, log = bot("A", k)
            bots_a.append(p)
            logs_a.append(log)
        print(f"[ab] {run.relative_to(ROOT)}: {args.games} games, {pairs} pairs", flush=True)
        end, last = time.time() + timeout, -1
        while time.time() < end:
            # A crashed B leaves A challenging nobody until the timeout: after a
            # minute's grace, stop that pair and keep what it finished.
            for k, (a, b) in enumerate(zip(bots_a, bots_b)):
                if a.poll() is None and b.poll() is not None:
                    if time.time() - orphaned.setdefault(k, time.time()) > 60:
                        print(f"[ab] pair {k}: B exited early (code {b.returncode}), see "
                              f"{(logs_a[k].parent.parent / 'B' / 'bot.log').relative_to(ROOT)}; "
                              "the game it left may count as a win for A", flush=True)
                        os.killpg(a.pid, signal.SIGTERM)
                        a.wait(10)
            running = any(p.poll() is None for p in bots_a)
            w, l, t = tally(logs_a)
            if w + l + t != last:
                last = w + l + t
                print(f"[ab] {last}/{args.games}: {w}-{l}-{t}", flush=True)
                if args.sprt and w + l:
                    verdict = sprt_verdict(w, l)
                    if verdict:
                        break
            if not running:
                break
            time.sleep(2)
        else:
            print("[ab] TIMEOUT: tallying the games that finished", flush=True)
    finally:
        for p in reversed(procs):
            if p.poll() is None:
                os.killpg(p.pid, signal.SIGTERM)
        for p in procs:
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                os.killpg(p.pid, signal.SIGKILL)

    w, l, t = tally(logs_a)
    lines = [f"A = {args.a} {args.extra_a or ''}", f"B = {args.b} {args.extra_b or ''}",
             f"time_ms={args.time_ms} worlds={args.worlds} pairs={pairs}",
             f"A vs B: {w}-{l}-{t} (W-L-T), {w + l + t} of {args.games} games completed"]
    if w + l:
        e, lo, hi = elo(w, w + l)
        lines.append(f"A win rate {w / (w + l):.1%}, Elo {e:+.0f} [{lo:+.0f}, {hi:+.0f}] (95%), "
                     f"p = {binomial_p(w, w + l):.3f}")
    if args.sprt:
        lines.append("SPRT: " + (verdict or "no boundary crossed"))
    (run / "summary.txt").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if w + l + t == args.games or verdict else 1


def sprt_verdict(w, l):
    r = subprocess.run([sys.executable, sprt.__file__, "--wins", str(w), "--losses", str(l)],
                       capture_output=True, text=True)
    return r.stdout.strip() if r.returncode in (1, 2) else ""


if __name__ == "__main__":
    sys.exit(main())
