#!/usr/bin/env python3
"""Generate the Human project's combat and movement sound effects with the
ElevenLabs text-to-sound-effects API and import them as York project assets.

    tools/gen_sfx.py                         # DRY RUN: print the plan + credit cost, spend nothing
    tools/gen_sfx.py --go                    # actually generate (spends credits)
    tools/gen_sfx.py --only punch_flesh step_dirt --go
    tools/gen_sfx.py --list
    tools/gen_sfx.py --format wav_44100 --go  # WAV instead of mp3 (needs a Pro tier key)
    tools/gen_sfx.py --project game/projects/human --go

Each category below is generated as several independent takes (the API is
stochastic, so every call differs); take rotation at runtime then stops two
hits in a row from ever sounding identical. Prompts are written dry and
close-miked on purpose: the engine's 3D panning/rolloff and the runtime
layering (flesh + sub, swing before impact) supply the space and the weight,
so baked-in reverb or a long tail would only fight them.

Files land under <project>/assets/source/sfx/<category>_<n>.<ext>, each with a
.yorkasset sidecar whose ID is derived from the path (stable across machines,
same scheme as fetch_assets.py). Re-running skips takes already on disk, so an
interrupted run just resumes. The IDs it prints go straight into
game/projects/human/src/audio/sfx.luau.

The API key is read from $ELEVENLABS_API_KEY, or from tools/.elevenlabs_key
(gitignored) if that is unset. It is sent only to api.elevenlabs.io and is
never printed. Stdlib only.
"""
import argparse, hashlib, json, os, sys, urllib.request, urllib.error, uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KEY_FILE = ROOT / "tools" / ".elevenlabs_key"
API = "https://api.elevenlabs.io/v1/sound-generation"
MODEL = "eleven_text_to_sound_v2"
# output_format -> file extension the bytes are written with.
EXT = {"mp3_44100_128": "mp3", "mp3_44100_192": "mp3", "wav_44100": "wav",
       "wav_48000": "wav", "pcm_44100": "wav", "pcm_48000": "wav"}

# category: (takes, seconds, prompt). Seconds is passed explicitly so cost is
# predictable (20 credits/sec) instead of the ~100-credit auto estimate, and so
# one-shots stay tight. prompt_influence is high (below) to keep them faithful.
SFX = {
    # --- combat: played by Impacts.onStrike, layered and pitch/volume-mapped
    #     to felt energy in view/sounds.luau (see ragdollshit for the pattern) ---
    "punch_flesh": (7, 1.0, "Bare-knuckle punch landing hard on a human torso, deep meaty wet thud, "
        "close-miked and dry, brutal realistic combat foley, one single impact, no music, no reverb, no tail"),
    "blocked": (2, 0.8, "Punch blocked on a raised forearm, dull padded muffled flesh-on-flesh thud, "
        "dry close-mic foley, one hit, no music, no reverb"),
    "bone_crack": (2, 1.0, "Knockout blow, sickening bone crack with heavy flesh impact, brutal dry combat "
        "foley, one single hit, no music, no reverb"),
    "swing_whoosh": (3, 0.7, "A heavy arm swinging fast through the air, short low airy whoosh, dry, "
        "no music, no reverb"),
    "cut": (2, 0.6, "A sharp wet squelch of skin splitting open from a hard punch, brief and dry, "
        "close-mic gore foley, one hit, no music, no reverb"),
    "jump_land": (2, 1.0, "A person landing from a jump onto dirt with both feet, a solid thud with a "
        "cloth rustle, dry close-mic foley, no voice, no music, no reverb"),
    # --- movement: footfalls, scuffs, cloth, falls, getups ---
    "step_dirt": (5, 0.7, "A single footstep on dry dirt and fine gravel, shoe plant with a slight scuff, "
        "close-miked dry realistic foley, one step, no music, no reverb"),
    "step_concrete": (4, 0.7, "A single footstep on hard concrete, soft-soled shoe plant with a faint "
        "scuff, close-miked dry realistic foley, one step, no music, no reverb"),
    "scuff_pivot": (3, 0.6, "A foot pivoting and scuffing on dirt as weight shifts, short gritty scrape, "
        "dry close-mic foley, no music, no reverb"),
    "cloth_move": (3, 0.7, "Quick rustle of clothing fabric as a body moves, hoodie and denim, short dry "
        "close-mic foley, no music, no reverb"),
    "body_fall": (3, 1.4, "A heavy human body collapsing and hitting hard dirt ground, big dull thud with "
        "cloth rustle and limb impact, dry realistic foley, one fall, no music, no reverb"),
    "getup": (2, 1.3, "A person pushing up off the dirt ground, scuffing hands and feet, cloth rustle and "
        "no voice, dry close-mic foley, no music, no reverb"),
    # --- guns and the woods at night (the roam: shootouts, kreepers) ---
    "gunshot_pistol": (4, 1.0, "A single 9mm handgun gunshot fired outdoors, sharp loud crack with a short "
        "punchy report, realistic, one shot only, no music, no voices"),
    "gunshot_distant": (3, 2.0, "A single handgun gunshot far away across a wooded park, distant crack with a "
        "natural outdoor echo rolling off the trees, one shot only, no music, no voices"),
    "bullet_whiz": (2, 0.6, "A bullet passing close by the ear, a fast sharp supersonic snap and whiz, one pass, "
        "no gunshot, no music"),
    "twig_snap": (3, 0.6, "A dry twig snapping underfoot on a forest floor at night, one sharp brittle crack, "
        "close-mic, no music, no reverb"),
}
PROMPT_INFLUENCE = 0.6  # follow the prompt closely; realistic foley, not loose interpretation
# Takes removed from the game: skipped even though they fall inside a category's
# count, so a later --go run does not regenerate them.
RETIRED = {"punch_flesh": {1, 2, 4, 7}, "swing_whoosh": {2}}


def read_key():
    key = os.environ.get("ELEVENLABS_API_KEY", "").strip()
    if not key and KEY_FILE.exists():
        key = KEY_FILE.read_text().strip()
    return key or None


def stable_id(relative_path):
    """UUID-v4-shaped ID derived from the project-relative path, so re-running
    or another machine yields the same ID and saved scenes keep resolving."""
    digest = hashlib.sha256(("york-asset:" + relative_path).encode()).digest()
    return str(uuid.UUID(bytes=digest[:16], version=4))


def generate(key, prompt, seconds, fmt):
    body = json.dumps({"text": prompt, "duration_seconds": seconds,
                       "prompt_influence": PROMPT_INFLUENCE, "model_id": MODEL}).encode()
    req = urllib.request.Request(f"{API}?output_format={fmt}", data=body, method="POST",
        headers={"xi-api-key": key, "Content-Type": "application/json", "Accept": "audio/*"})
    with urllib.request.urlopen(req, timeout=120) as r:
        return r.read()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--go", action="store_true", help="actually call the API and spend credits")
    ap.add_argument("--only", nargs="*", help="only these categories")
    ap.add_argument("--format", default="mp3_44100_128", choices=sorted(EXT),
                    help="output format (wav/pcm need a Pro-tier key); default mp3_44100_128")
    ap.add_argument("--project", default="game/projects/human")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()

    cats = {k: v for k, v in SFX.items() if not a.only or k in a.only}
    if a.only:
        for k in a.only:
            if k not in SFX: sys.exit(f"unknown category: {k} (see --list)")
    ext = EXT[a.format]
    out_dir = (ROOT / a.project / "assets" / "source" / "sfx")
    project_root = (ROOT / a.project).resolve()

    if a.list:
        for k, (n, s, p) in cats.items(): print(f"{k:14} {n} x {s:.1f}s  {p[:70]}...")
        return

    # Plan: what is missing, and what it will cost (20 credits per set second).
    plan, credits = [], 0
    for k, (n, s, prompt) in cats.items():
        for i in range(1, n + 1):
            if i in RETIRED.get(k, ()): continue
            dest = out_dir / f"{k}_{i}.{ext}"
            if dest.exists(): continue
            plan.append((k, i, s, prompt, dest)); credits += round(20 * s)
    print(f"target: {out_dir}")
    print(f"{len(plan)} takes to generate, ~{credits} credits (20/sec), format {a.format}")
    for k, i, s, _, dest in plan:
        print(f"  {'GEN ' if a.go else 'plan'} {k}_{i}.{ext} ({s:.1f}s){'  exists->skip' if dest.exists() else ''}")

    key = read_key()
    if not a.go:
        where = "env ELEVENLABS_API_KEY" if os.environ.get("ELEVENLABS_API_KEY") else \
                (str(KEY_FILE) if KEY_FILE.exists() else "NOT FOUND")
        print(f"\nDRY RUN. key source: {where}. Re-run with --go to generate.")
        return
    if not key:
        sys.exit(f"no API key: set $ELEVENLABS_API_KEY or write it to {KEY_FILE}")

    out_dir.mkdir(parents=True, exist_ok=True)
    done, failed = 0, []
    for k, i, s, prompt, dest in plan:
        try:
            audio = generate(key, prompt, s, a.format)
            if len(audio) < 256:
                raise IOError(f"suspiciously small response ({len(audio)} bytes)")
            dest.write_bytes(audio)
            rel = dest.relative_to(project_root).as_posix()
            ident = stable_id(rel)
            dest.with_name(dest.name + ".yorkasset").write_text(
                '{"schemaVersion":1,"id":"%s"}\n' % ident)
            done += 1
            print(f"  ok  {dest.name}  {len(audio)//1024}KB  id {ident}")
        except urllib.error.HTTPError as e:
            msg = e.read().decode("utf-8", "replace")[:300]
            failed.append(k); print(f"  ERR {dest.name}  HTTP {e.code}: {msg}")
            if e.code in (401, 403): sys.exit("auth/tier error, stopping (check the key and its plan)")
        except Exception as e:
            failed.append(k); print(f"  ERR {dest.name}  {e}")
    print(f"\ndone, {done}/{len(plan)} ok" + (f", {len(failed)} failed" if failed else ""))
    if done:
        print("IDs for game/projects/human/src/audio/sfx.luau are printed above (and in each .yorkasset).")
    if failed: sys.exit(1)


if __name__ == "__main__":
    main()
