#!/usr/bin/env python3
"""Freeze the bot binary of any git revision into local/bin/ for A/B runs.

    python tools/ops/build_version.py HEAD --name current
    python tools/ops/build_version.py 55746cf3ffd7 --name fix32

The revision's sources are exported to build/versions/<name>/src and built
there; the working tree is not touched. Revisions that predate the portable
build get today's dependency block patched into their CMakeLists.txt, nothing
else.
"""
import argparse
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OLD_DEPS = ("find_package(ixwebsocket CONFIG REQUIRED)\n"
            "find_package(nlohmann_json CONFIG REQUIRED)\n")


def tool(name):
    local = ROOT / ".venv" / "bin" / name
    return str(local) if local.exists() else name


def dependency_block():
    text = (ROOT / "CMakeLists.txt").read_text()
    return text[text.index("include(FetchContent)"):text.index("if(MINGW)")]


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("rev")
    ap.add_argument("--name", required=True, help="binary name in local/bin/")
    args = ap.parse_args()

    sha = subprocess.check_output(["git", "rev-parse", "--short=12", f"{args.rev}^{{commit}}"],
                                  cwd=ROOT, text=True).strip()
    work = ROOT / "build" / "versions" / args.name
    src, out = work / "src", work / "out"
    shutil.rmtree(work, ignore_errors=True)
    src.mkdir(parents=True)
    archive = subprocess.run(["git", "archive", sha], cwd=ROOT, check=True, capture_output=True)
    subprocess.run(["tar", "-x", "-C", str(src)], input=archive.stdout, check=True)

    cml = src / "CMakeLists.txt"
    text = cml.read_text()
    if OLD_DEPS in text:
        cml.write_text(text.replace(OLD_DEPS, dependency_block()))
    # The export has no .git: stamp the hash the version script would find.
    gv = src / "cmake" / "GitVersion.cmake"
    if gv.exists():
        gv.write_text(f'set(BOT_GIT_HASH "{sha}")\n'
                      'configure_file("${SOURCE_DIR}/src/version.h.in" "${OUTPUT_FILE}" @ONLY)\n')

    cmake = tool("cmake")
    subprocess.run([cmake, "-S", str(src), "-B", str(out), "-G", "Ninja",
                    f"-DCMAKE_MAKE_PROGRAM={shutil.which(tool('ninja')) or 'ninja'}",
                    "-DCMAKE_BUILD_TYPE=Release"], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([cmake, "--build", str(out), "--target", "showdown-bot"], check=True,
                   stdout=subprocess.DEVNULL)
    dest = ROOT / "local" / "bin" / args.name
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(out / "showdown-bot", dest)
    print(f"{dest.relative_to(ROOT)} = {sha}")


if __name__ == "__main__":
    main()
