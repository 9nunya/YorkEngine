"""Benchmark a copy of Human at native 2560x1440. Run after building york-player."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
WINDOW = re.compile(r"FFA t=([\d.]+) actors=(\d+) strikes=(\d+) shots=(\d+) fps=([\d.]+) p95=([\d.]+)ms sim=([\d.]+)x")

EXTENT = re.compile(r"\[extent\] scene (\d+)x(\d+) output (\d+)x(\d+)")


def read_windows(lines, refined):
    """Two-second windows as dicts holding per-window activity, for either fixture."""
    windows, before = [], (0, 0)
    for line in lines:
        if refined and line.startswith("REFINED "):
            w = {key: float(value) for key, value in (item.split("=") for item in line.split()[1:])}
            w["melee"], w["shots"] = w["starts"] + w["kicks"], w["shots_a"] + w["shots_b"]
            windows.append(w)
        elif not refined and (match := WINDOW.search(line)):
            t, actors, strikes, shots, fps, p95, sim = map(float, match.groups())
            # This fixture prints running totals.
            windows.append({"t": t, "span": 2.0, "actors": actors, "melee": strikes - before[0],
                            "shots": shots - before[1], "fps": fps, "p95": p95, "sim": sim})
            before = (strikes, shots)
    return windows


def problems(steady, refined, extents):
    """Why these windows do not measure the fight they are meant to."""
    found = []
    if len(steady) < 5:
        found.append(f"{len(steady)} complete windows after the first 4 s, 5 needed")
    if steady and min(w["actors"] for w in steady) < 7:
        found.append("fewer than seven live actors in a window")
    if sum(w["melee"] > 0 and w["shots"] > 0 for w in steady) < 2:
        found.append("melee and shooting overlap in fewer than two windows")
    if refined:
        for shooter in ("shots_a", "shots_b"):
            if not any(w[shooter] for w in steady):
                found.append(f"{shooter[-1]} never fired")
    if any(extent[:2] != (2560, 1440) for extent in extents[-1:]):
        found.append(f"the scene was rendered at {extents[-1][0]}x{extents[-1][1]}")
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project", type=Path, default=ROOT.parent / "YkGames/Human")
    parser.add_argument("--refined", action="store_true", help="run the Human-Refined free-for-all fixture (five melee, two shooters)")
    parser.add_argument("--player", type=Path, default=ROOT / "cmake-build-release/game/york-player")
    parser.add_argument("--frames", type=int, default=7200)
    parser.add_argument("--build", type=Path, metavar="OUTPUT", help="package a standalone HumanFFA in a new directory")
    parser.add_argument("--sun", action="store_true", help="face the low afternoon sun in Park")
    parser.add_argument("--show", action="store_true", help="play visibly until the window is closed")
    parser.add_argument("--capture", type=Path, help="save a 2K PNG during the fight (adds a hitch)")
    parser.add_argument("--check", action="store_true", help="require 120 FPS and real-time physics after spawning")
    args = parser.parse_args()
    if args.build and (args.build.exists() or args.capture or args.show or args.check):
        parser.error("--build needs a new output directory and cannot be combined with playback options")
    if args.frames < 2:
        parser.error("--frames must be at least 2")
    if args.capture and args.capture.exists():
        parser.error("capture file already exists")
    with tempfile.TemporaryDirectory(prefix="york-ffa-") as tmp:
        scene = Path(tmp)
        for folder in ("src", "assets", "scenes"):
            shutil.copytree(args.project / folder, scene / folder)
        entry = "src/refined_ffa.luau" if args.refined else "src/human_ffa.luau"
        manifest = json.loads((args.project / "project.yorkproj").read_text())
        manifest["entryScript"] = entry
        if args.build:
            manifest["name"] = "HumanFFA"
        project = scene / "project.yorkproj"
        project.write_text(json.dumps(manifest))
        script = Path(__file__).with_name("refined_ffa.luau" if args.refined else "human_ffa.luau").read_text()
        if args.sun:
            script = script.replace("local faceSun = false", "local faceSun = true")
        if args.capture:
            ready = "roster[6].fighter.gun and wall > 4" if args.refined else "shots > 0 and strikes > 0"
            script += """
local saved = false
run.Heartbeat:Connect(function()
    if not saved and READY then
        saved = true
        game.Graphics:Screenshot("fight.png", nil, 2560, 1440)
    end
end)
""".replace("READY", ready)
        (scene / entry).write_text(script)
        if args.build:
            subprocess.run([ROOT / "cmake-build-release/editor/york", "build", project, args.build.resolve()], check=True)
            return
        command = [args.player.resolve(), project]
        if not args.show:
            command += ["--bench", str(args.frames)]
        lines = []
        failed = False
        env = dict(os.environ, YORK_FRAME_TIMING="1", YORK_RENDER_SCALE="1")
        with subprocess.Popen(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as player:
            for line in player.stdout:
                print(line, end="", flush=True)
                lines.append(line)
                if "stack backtrace:" in line or "script execution budget exceeded" in line:
                    failed = True
        if args.capture and (scene / "fight.png").is_file():
            shutil.copyfile(scene / "fight.png", args.capture)
        windows = read_windows(lines, args.refined)
        extents = [tuple(map(int, m.groups())) for m in map(EXTENT.search, lines) if m]
        # A window counts when all of it lies after the first four seconds.
        steady = [w for w in windows if w["t"] - w["span"] >= 4.0]
        if steady:
            print(f"{len(steady)} windows after 4s, median {statistics.median(w['fps'] for w in steady):.1f} FPS, "
                  f"minimum {min(w['fps'] for w in steady):.1f} FPS, worst p95 {max(w['p95'] for w in steady):.2f} ms, "
                  f"slowest physics {min(w['sim'] for w in steady):.3f}x, melee {sum(w['melee'] for w in steady):.0f}, "
                  f"shots {sum(w['shots'] for w in steady):.0f}")
        if player.returncode or failed:
            raise SystemExit("INVALID RUN: the player or a script failed. See the log above.")
        if args.capture and not args.capture.exists():
            raise SystemExit("No capture was produced.")
        if not args.show and (found := problems(steady, args.refined, extents)):
            raise SystemExit("INVALID RUN: " + "; ".join(found))
        if args.check and (min(w["fps"] for w in steady) < 120 or max(w["p95"] for w in steady) > 1000 / 120 or
                           min(w["sim"] for w in steady) < 0.99):
            raise SystemExit("Frame or physics target missed.")


if __name__ == "__main__":
    main()
