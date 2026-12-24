"""Compare two PhysicsBenchmark builds: every state hash of every mode must match.

    python3 tools/perf/physics_compare.py REFERENCE CANDIDATE

Hashes cover each tick's poses, velocities, sleep state, impulses and diagnostics, and for
queries the full hit. Contact events are compared in order through the traces, and the first
record that differs is printed. Timings are not compared.
"""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

# Only queries depend on the seed, so only they are repeated for each one.
MODES = ["ties", "wakes", "figures 7", "figures 64 {workers} 240", "rigged", "world-edits", "static-world"]
TAKES_WORKERS = {"wakes", "figures 7", "rigged", "world-edits", "static-world", "queries"}


def run(binary, command, *extra):
    env = {k: v for k, v in os.environ.items() if not k.startswith("YORK_")}
    if not command[0] == "static-world":
        env["YORK_PHYSICS_SUBSTEPS"] = "4"  # as the player runs
    return subprocess.run([binary, *command, *extra], env=env, capture_output=True, text=True)


def hashes(result):
    if result.returncode:
        raise SystemExit(f"{' '.join(map(str, result.args))} failed: {result.stderr.strip()}")
    found = re.findall(r"\bhash=([0-9a-f]+)", result.stdout)
    if not found:
        raise SystemExit(f"{' '.join(map(str, result.args))} printed no hash")
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    reference, candidate = args.reference.resolve(), args.candidate.resolve()
    commands = []
    for workers in (1, 4):
        for mode in MODES:
            if mode == "ties" and workers != 1:
                continue
            extra = ["--workers", str(workers)] if mode in TAKES_WORKERS else []
            commands.append(mode.format(workers=workers).split() + extra)
        for seed in (7, 17, 37):
            commands.append(["queries", "--seed", str(seed), "--workers", str(workers)])
    total = wrong = records = 0
    folder = tempfile.TemporaryDirectory()
    trace = str(Path(folder.name) / "trace")
    for command in commands:
        # Traced runs attach contact listeners and compare every record, events included.
        want = hashes(run(reference, command, "--trace", trace))
        result = run(candidate, command, "--expect", trace)
        if "first difference" in result.stderr or "trace ends early" in result.stderr:
            total += len(want)
            wrong += len(want)
            print(f"DIFFERENT {' '.join(command)}\n{result.stderr.strip()}", flush=True)
            continue
        got = hashes(result)
        same = want == got
        records += int(re.search(r"trace records=(\d+)", result.stdout)[1])
        total += len(want)
        wrong += sum(a != b for a, b in zip(want, got)) + abs(len(want) - len(got))
        print(f"{'same' if same else 'DIFFERENT':9} {len(want)} hashes  {' '.join(command)}", flush=True)
    print(f"{total - wrong}/{total} hashes match, {records} trace records identical")
    raise SystemExit(wrong != 0)


if __name__ == "__main__":
    main()
