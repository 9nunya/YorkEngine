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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project", type=Path, default=ROOT.parent / "YkGames/Human")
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
        entry = "src/human_ffa.luau"
        manifest = json.loads((args.project / "project.yorkproj").read_text())
        manifest["entryScript"] = entry
        if args.build:
            manifest["name"] = "HumanFFA"
        project = scene / "project.yorkproj"
        project.write_text(json.dumps(manifest))
        script = Path(__file__).with_name("human_ffa.luau").read_text()
        if args.sun:
            script = script.replace("local faceSun = false", "local faceSun = true")
        if args.capture:
            script += """
local saved = false
run.Heartbeat:Connect(function()
    if not saved and shots > 0 and strikes > 0 then
        saved = true
        game.Graphics:Screenshot("fight.png", nil, 2560, 1440)
    end
end)
"""
        (scene / entry).write_text(script)
        if args.build:
            subprocess.run([ROOT / "cmake-build-release/editor/york", "build", project, args.build.resolve()], check=True)
            return
        command = [args.player.resolve(), project]
        if not args.show:
            command += ["--bench", str(args.frames)]
        windows = []
        failed = False
        env = dict(os.environ, YORK_FRAME_TIMING="1", YORK_RENDER_SCALE="1")
        with subprocess.Popen(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as player:
            for line in player.stdout:
                print(line, end="", flush=True)
                if match := WINDOW.search(line):
                    windows.append(tuple(map(float, match.groups())))
                if "stack backtrace:" in line or "script execution budget exceeded" in line:
                    failed = True
        if args.capture and (scene / "fight.png").is_file():
            shutil.copyfile(scene / "fight.png", args.capture)
        if player.returncode or failed or not windows or min(windows[-1][2:4]) == 0:
            raise SystemExit("Incomplete run. Check player diagnostics and combat counters.")
        if args.capture and not args.capture.exists():
            raise SystemExit("No capture was produced.")
        steady = [w for w in windows if w[0] > 4.0]
        if not steady:
            raise SystemExit("Run longer to measure sustained performance.")
        fps = [w[4] for w in steady]
        worst = max(w[5] for w in steady)
        slowest = min(w[6] for w in steady)
        print(f"{len(fps)} windows after 4s, median {statistics.median(fps):.1f} FPS, "
              f"minimum {min(fps):.1f} FPS, worst p95 {worst:.2f} ms, slowest physics {slowest:.3f}x")
        if args.check and (min(fps) < 120 or worst > 1000 / 120 or slowest < 0.99):
            raise SystemExit("Frame or physics target missed.")


if __name__ == "__main__":
    main()
