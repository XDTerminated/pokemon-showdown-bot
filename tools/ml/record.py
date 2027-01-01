#!/usr/bin/env python3
"""Record a large self-play data set in shards, so a stop loses one shard at most.

    .venv/bin/python tools/ml/record.py local/net/big --games 200000

Run it again with the same arguments to carry on where it stopped. A file named
stop in the folder ends the run after the current shard.
"""
import argparse
import shutil
import subprocess
from pathlib import Path

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("folder", type=Path)
ap.add_argument("--games", type=int, default=200_000)
ap.add_argument("--shard", type=int, default=5_000)
ap.add_argument("--seed", type=int, default=700)
ap.add_argument("--threads", type=int, default=14)
ap.add_argument("--selfplay", default="build/fast/selfplay")
ap.add_argument("extra", nargs="*", help="after --: more selfplay options")
a = ap.parse_args()
a.folder.mkdir(parents=True, exist_ok=True)
binary = a.folder / "selfplay"  # a rebuild must not change the data halfway
if not binary.exists():
    shutil.copy2(a.selfplay, binary)
for first in range(0, a.games, a.shard):
    done = a.folder / f"{first:07d}.bin"
    if done.exists():
        continue
    if (a.folder / "stop").exists():
        print("stopped")
        break
    part = a.folder / "part"
    subprocess.run([str(binary), "--data", "data", "--games", str(min(a.shard, a.games - first)),
                    "--first-game", str(first), "--seed", str(a.seed), "--iterations", "1000",
                    "--worlds", "4", "--threads", str(a.threads), "--dump-net", str(part), *a.extra],
                   check=True, stdout=subprocess.DEVNULL)
    (a.folder / "part.json").rename(f"{done}.json")
    part.rename(done)
    print(done, flush=True)
