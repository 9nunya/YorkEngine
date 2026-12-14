"""Profile Human at native 2560x1440 in a hidden window (york-player --bench).

Runs a copy of the project with tools/perf/human_scenario.luau as its entry script
(mode stand, fight or pan), with YORK_FRAME_TIMING=1, and averages the per-second
[gpu] pass, [cpu] section and BENCH frame-time lines after a warm-up.
"""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
BENCH = re.compile(r"BENCH mode=(\w+) t=([\d.]+) actors=(\d+) strikes=(\d+) shots=(\d+) fps=([\d.]+) "
                   r"p50=([\d.]+)ms p95=([\d.]+)ms p99=([\d.]+)ms sim=([\d.]+)x")
GPU = re.compile(r"\[gpu\] ([\d.]+) ms/frame \(p50 ([\d.]+) p95 ([\d.]+) p99 ([\d.]+)\) \|(.*)")
CPU = re.compile(r"\[cpu\] ([\d.]+) fps frame p50 ([\d.]+) p95 ([\d.]+) p99 ([\d.]+) max ([\d.]+) ms \|(.*)")
PAIRS = re.compile(r" (\S+) (-?[\d.]+)")


def mean_fields(rows):
    keys = []
    for row in rows:
        for key in row:
            if key not in keys:
                keys.append(key)
    return {key: round(statistics.mean(row.get(key, 0.0) for row in rows), 3) for key in keys}


def busy():
    """Other engine processes (other sessions' runs, tests, builds) that would share the GPU or CPU."""
    out = subprocess.run(["ps", "-Ao", "pid=,pcpu=,command="], capture_output=True, text=True).stdout
    names = ("york ", "york-player", "york-test", "RagdollTest", "Test ", "clang", "ninja")
    found = []
    for line in out.splitlines():
        pid, pcpu, command = line.strip().split(None, 2)
        if int(pid) == os.getpid() or "human_bench.py" in command:
            continue
        exe = command.split()[0].rsplit("/", 1)[-1]
        if float(pcpu) > 20.0 and any(exe.startswith(n.strip()) or n in command[:120] for n in names):
            found.append(f"{pid} {pcpu}% {command[:80]}")
    return found


def wait_quiet(limit):
    """Wait (up to `limit` s) until nothing else heavy runs for 10 s straight."""
    deadline = time.time() + limit
    quiet_since = None
    while time.time() < deadline:
        others = busy()
        if others:
            quiet_since = None
            print("waiting for:", "; ".join(others), flush=True)
            time.sleep(10)
            continue
        quiet_since = quiet_since or time.time()
        if time.time() - quiet_since >= 10:
            return True
        time.sleep(2)
    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["stand", "fight", "pan"])
    parser.add_argument("--project", type=Path, default=ROOT.parent / "YkGames/Human")
    parser.add_argument("--player", type=Path, default=ROOT / "out/build/perf/game/york-player")
    parser.add_argument("--scene", default="scenes/Park.yorkscene")
    parser.add_argument("--frames", type=int, default=2400)
    parser.add_argument("--warmup", type=float, default=4.0, help="seconds of BENCH time to skip")
    parser.add_argument("--log", type=Path, help="write the raw output here")
    parser.add_argument("--json", type=Path, help="write the summary here")
    parser.add_argument("--env", action="append", default=[], help="extra KEY=VALUE for the player")
    parser.add_argument("--quiet-wait", type=float, default=1800, help="max seconds to wait for a quiet machine")
    args = parser.parse_args()
    quiet = wait_quiet(args.quiet_wait)
    with tempfile.TemporaryDirectory(prefix="york-bench-") as tmp:
        copy = Path(tmp)
        for folder in ("src", "assets", "scenes"):
            shutil.copytree(args.project / folder, copy / folder)
        entry = "src/human_scenario.luau"
        manifest = json.loads((args.project / "project.yorkproj").read_text())
        manifest["entryScript"] = entry
        manifest["startupScene"] = args.scene
        (copy / "project.yorkproj").write_text(json.dumps(manifest))
        script = Path(__file__).with_name("human_scenario.luau").read_text()
        (copy / entry).write_text(script.replace('local MODE = "stand"', f'local MODE = "{args.mode}"'))
        env = dict(os.environ, YORK_FRAME_TIMING="1", YORK_RENDER_SCALE="1")
        for pair in args.env:
            key, _, value = pair.partition("=")
            env[key] = value
        lines = []
        started = False
        # Whether other heavy processes overlapped each 2 s BENCH window.
        contended = {"now": False, "windows": 0}
        done = threading.Event()

        def watch():
            while not done.wait(1.0):
                if busy():
                    contended["now"] = True
        watcher = threading.Thread(target=watch, daemon=True)
        watcher.start()
        bench, gpu, cpu = [], [], []
        with subprocess.Popen([args.player.resolve(), copy / "project.yorkproj", "--bench", str(args.frames)],
                              env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as player:
            for line in player.stdout:
                lines.append(line)
                if match := BENCH.search(line):
                    t = float(match.group(2))
                    started = t > args.warmup
                    dirty, contended["now"] = contended["now"], False
                    if started and dirty:
                        contended["windows"] += 1
                    if started:
                        bench.append(match.groups())
                    continue
                if not started:
                    continue
                if match := GPU.search(line):
                    row = {"total": float(match.group(1)), "p50": float(match.group(2)),
                           "p95": float(match.group(3)), "p99": float(match.group(4))}
                    row.update({k: float(v) for k, v in PAIRS.findall(match.group(5))})
                    gpu.append(row)
                elif match := CPU.search(line):
                    row = {"fps": float(match.group(1)), "p50": float(match.group(2)), "p95": float(match.group(3)),
                           "p99": float(match.group(4)), "max": float(match.group(5))}
                    row.update({k: float(v) for k, v in PAIRS.findall(match.group(6))})
                    cpu.append(row)
        done.set()
        if args.log:
            args.log.write_text("".join(lines))
        if not bench:
            print("".join(lines[-60:]))
            raise SystemExit("no BENCH windows after warm-up")
        others = busy()
        summary = {
            "mode": args.mode,
            "quiet_before": quiet,
            "busy_after": others,
            "contended_windows": contended["windows"],
            "load": os.getloadavg(),
            "scene": args.scene,
            "windows": len(bench),
            "fps_median": statistics.median(float(b[5]) for b in bench),
            "fps_min": min(float(b[5]) for b in bench),
            "frame_p50_ms": statistics.median(float(b[6]) for b in bench),
            "frame_p95_ms_worst": max(float(b[7]) for b in bench),
            "frame_p99_ms_worst": max(float(b[8]) for b in bench),
            "sim_rate_min": min(float(b[9]) for b in bench),
            "strikes": int(bench[-1][3]), "shots": int(bench[-1][4]),
            "gpu": mean_fields(gpu) if gpu else {},
            "cpu": mean_fields(cpu) if cpu else {},
        }
        text = json.dumps(summary, indent=1)
        print(text)
        if args.json:
            args.json.write_text(text)


if __name__ == "__main__":
    main()
