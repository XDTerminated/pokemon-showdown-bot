#!/usr/bin/env python3
"""Mutation harness over named guards (master plan Step 4, Q18).

A decision-logic fix is only trusted once a mutation that inverts or
neutralizes it makes a SPECIFIC check fail (CLAUDE.md "Build & test"). This
script makes that ritual repeatable: each named mutation is (file, exact old
text, replacement, ctest target, expected failing check substring). Running
one applies the mutation, rebuilds the suite, runs it, asserts the named
check failed, and restores the source byte-exact (also on any error).

    python tools/ops/mutate.py --list
    python tools/ops/mutate.py sack-earn-pass          # one mutation
    python tools/ops/mutate.py --all                   # every mutation
    python tools/ops/mutate.py --build build/release --data data sack-earn-pass

Exit code 0 = every requested mutation was caught by its named check.
Never run this against a tree with uncommitted edits to the mutated files:
the restore is byte-exact, but a crash between apply and restore (Ctrl-C
during the build) leaves the mutation on disk — `git diff` shows it.
"""
import argparse
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# name -> (relative file, exact old text, new text, ctest target/exe, expected
# substring of a FAIL line). `old` must occur exactly once.
MUTATIONS = {
    # Q5 divergence (b): after a sack, the revenge pass must still run with
    # the earn filter instead of skipping straight to the best revenge row.
    "sack-earn-pass": (
        "src/bot/agent/sack.h",
        "if (out.pick) break;  // only fall back to revenge killers if forced",
        "if (out.pick || sackedBefore) break;  // MUTATION",
        "agent-test",
        "earned.pick->index == 0 && !earned.revengeFallback",
    ),
    # Q5 divergence (a): a chipper counts only if it survives to move.
    "sack-survives-to-move": (
        "src/bot/agent/sack.h",
        "const bool aChips = a.chip > 0 && a.survivesToMove;",
        "const bool aChips = a.chip > 0;",
        "agent-test",
        "pickSackCandidate(sc, 100, false).pick->index == 1",
    ),
    # The stochastic solver's paralysis act chance: 0.75, not 1.0.
    "act-chance-par": (
        "src/bot/search/search_internal.h",
        'if (m.c.status == "par") return 0.75;',
        'if (m.c.status == "par") return 1.0;',
        "search-test",
        "",  # any failure of the suite counts (the act-chance checks are many)
    ),
}


def run(cmd, cwd=ROOT):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)


def mutate(name, build_dir, data_dir):
    rel, old, new, target, expect = MUTATIONS[name]
    path = os.path.join(ROOT, rel)
    with open(path, "rb") as f:
        original = f.read()
    text = original.decode("utf-8")
    if text.count(old) != 1:
        print(f"[{name}] old text occurs {text.count(old)}x in {rel} (want 1)")
        return False
    try:
        with open(path, "wb") as f:
            f.write(text.replace(old, new).encode("utf-8"))
        build = run(["cmake", "--build", build_dir, "--target", target, "-j", "4"])
        if build.returncode != 0:
            print(f"[{name}] build failed:\n{build.stdout[-2000:]}{build.stderr[-2000:]}")
            return False
        exe = os.path.join(ROOT, build_dir, target + (".exe" if os.name == "nt" else ""))
        res = run([exe, data_dir])
        out = res.stdout + res.stderr
        caught = res.returncode != 0 and (expect == "" or expect in out)
        fails = [l for l in out.splitlines() if l.startswith("FAIL")]
        verdict = "CAUGHT" if caught else "SURVIVED"
        print(f"[{name}] {verdict}: exit={res.returncode}, {len(fails)} FAIL line(s)")
        for l in fails[:5]:
            print("    " + l)
        return caught
    finally:
        with open(path, "wb") as f:
            f.write(original)
        # Rebuild the unmutated suite so the tree is not left stale.
        run(["cmake", "--build", build_dir, "--target", target, "-j", "4"])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("names", nargs="*", help="mutation names (see --list)")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--build", default="build/release", help="CMake build dir (relative to the repo)")
    ap.add_argument("--data", default="data", help="dex data dir passed to the suite")
    args = ap.parse_args()
    if args.list:
        for n, (rel, _, _, target, _) in MUTATIONS.items():
            print(f"{n:24s} {rel} -> {target}")
        return 0
    names = list(MUTATIONS) if args.all else args.names
    if not names:
        ap.error("give mutation names, --all or --list")
    unknown = [n for n in names if n not in MUTATIONS]
    if unknown:
        ap.error("unknown mutation(s): " + ", ".join(unknown))
    ok = all([mutate(n, args.build, args.data) for n in names])
    print("ALL CAUGHT" if ok else "SOME SURVIVED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
