#!/usr/bin/env python3
"""Generate the Human project's spoken lines (taunts, callouts, crowd, random
park chatter) with the ElevenLabs text-to-speech API and import them as York
project assets.

    tools/gen_speech.py                      # DRY RUN: the plan + credit cost, spends nothing
    tools/gen_speech.py --go                 # generate what is missing (spends credits)
    tools/gen_speech.py --only taunt help --go
    tools/gen_speech.py --table              # only rewrite src/audio/voice.luau from what is on disk

Every line is spoken by one or more personas (a persona is one ElevenLabs
voice). An NPC is given a persona when it spawns and says the lines voiced in
it; view/speech.luau falls back to another persona of the same kind when its
own has no take of a line kind. Files land in
<project>/assets/source/speech/<kind>_<persona>_<n>.mp3 with path-derived
.yorkasset IDs (the same scheme as gen_sfx.py), and the table the game reads,
src/audio/voice.luau, is rewritten from the files on disk after every run.

The model is eleven_v3, whose inline audio tags ([whispers], [shouts],
[laughs]) carry the delivery. Cost is about one credit per character. The key
is read from $ELEVENLABS_API_KEY or tools/.elevenlabs_key (gitignored), sent
only to api.elevenlabs.io and never printed. Stdlib only.
"""
import argparse, json, os, sys, urllib.error, urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from gen_sfx import read_key, stable_id, KEY_FILE  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
API = "https://api.elevenlabs.io/v1/text-to-speech"
MODELS = ("eleven_v3", "eleven_multilingual_v2")
FORMAT = "mp3_44100_128"
BITRATE = 128000

# persona: (ElevenLabs premade voice ID, kind). Kinds: player, thug, civilian.
PERSONAS = {
    "player": ("TX3LPaxmHKxFdv7VOQHJ", "player"),    # Liam: young, energetic
    "thug_a": ("SOYHLrjzK2X1ezoPC6cr", "thug"),      # Harry: young, rough
    "thug_b": ("N2lVS1w4EtoT3dr4eOWO", "thug"),      # Callum: husky trickster
    "thug_c": ("pNInz6obpgDQGcFmaJgB", "thug"),      # Adam: dominant, firm
    "civ_a": ("iP95p4xoKVk53GoZ742B", "civilian"),   # Chris: down to earth
    "civ_b": ("bIHbv24MWmeRgasZH58o", "civilian"),   # Will: relaxed
    "civ_c": ("CwhRBWXzGAHq8TQ4Fs17", "civilian"),   # Roger: laid back
}

T = ("thug_a", "thug_b", "thug_c")
C = ("civ_a", "civ_b", "civ_c")

# kind: [(text, personas)]. Each (line, persona) pair is one take.
LINES = {
    # Someone stared back too long.
    "mug": [
        ("[annoyed] Fuck you lookin' at?", T[:2]),
        ("You good, bro? You good?", T[1:]),
        ("Keep it movin'.", (T[0], T[2])),
        ("[aggressive] You got a problem or somethin'?", T[:2]),
    ],
    # Squaring up, inviting the fade.
    "taunt": [
        ("You want a fade? [shouts] Run it then!", T[:2]),
        ("Square up, lil bro.", T[1:]),
        ("I'ma put you to sleep out here.", (T[0], T[2])),
        ("[laughs] You ain't built like that.", T[:2]),
        ("Come on then. Come on!", T[1:]),
        ("Hands up. Let's go.", (T[0], T[2])),
    ],
    # Accepting a challenge.
    "accept": [
        ("Bet.", T),
        ("Say less.", T[:2]),
        ("Aight. Run it.", T[1:]),
    ],
    # The player backed off.
    "decline": [
        ("[laughs] Yeah, keep walkin'.", T[:2]),
        ("That's what I thought.", T[1:]),
        ("Scary ass.", (T[0], T[2])),
        ("[mocking] Bye bye.", T[:2]),
    ],
    # Beat the player.
    "gloat": [
        ("Stay down.", T),
        ("[laughs] That was light work.", T[:2]),
        ("Who's next?", T[1:]),
    ],
    # Got beat; leaving.
    "lose": [
        ("[breathless] Aight, aight. You got that.", T[:2]),
        ("This ain't over.", T[1:]),
        ("[spits] I'ma see you.", (T[0], T[2])),
    ],
    # The one getting jumped.
    "help": [
        ("[shouts] Yo! Help!", C[:2]),
        ("[panicked] Get off me!", C[1:]),
        ("[shouts] Somebody help me!", (C[0], C[2])),
        ("Bro, help me out!", C[:2]),
    ],
    # Saved.
    "thanks": [
        ("[breathless] Good lookin' out.", C[:2]),
        ("Appreciate you, bro. For real.", C[1:]),
        ("I owe you one.", (C[0], C[2])),
    ],
    # The ring around a fade.
    "cheer": [
        ("[shouts] Ohhh!", T + C),
        ("Beat his ass!", T[:2] + C[:1]),
        ("[shouts] Get him! Get him!", T[1:] + C[1:2]),
        ("Fight! Fight! Fight!", T[:1] + C[2:]),
        ("[shouts] He rocked him!", T[2:] + C[:1]),
        ("[laughs] Ayo, he hurt!", T[:2]),
    ],
    # A crew at the fire, sizing you up.
    "crew": [
        ("Ayo. You tryna fade one of us?", T[:2]),
        ("[shouts] Yo! You want smoke?", T[1:]),
        ("Who you with, bro?", (T[0], T[2])),
    ],
    "spar_offer": [
        ("Yo, you tryna run one? Just a spar.", C[:2]),
        ("Light work, no hard feelings. Run one?", C[1:]),
    ],
    "spar_end": [
        ("[breathless] Good shit, bro.", C[:2]),
        ("[laughs] You nice with it.", C[1:]),
    ],
    # Kreepers closing in (whispered), then the jump.
    "whisper": [
        ("[whispers] That's him.", T[:2]),
        ("[whispers] Go. Go now.", T[1:]),
        ("[whispers] He don't even see us.", (T[0], T[2])),
    ],
    "ambush": [
        ("[shouts] Caught you lackin'!", T),
        ("[shouts] Yeah! What now?", T[:2]),
        ("[aggressive] You thought you was safe?", T[1:]),
    ],
    "shooter": [
        ("[shouts] You thought!", T[:2]),
        ("[shouts] Yeah! Run!", T[1:]),
    ],
    "rematch": [
        ("Remember me?", T),
        ("Told you this wasn't over.", T[:2]),
        ("[shouts] That's him right there!", T[1:]),
    ],
    "join": [
        ("[shouts] I got you, bro!", C[:2] + T[:1]),
        ("[shouts] Two on one, let's go!", T[1:]),
    ],
    # Passers-by.
    "greet": [
        ("How you doin'.", C),
        ("Mornin'.", C[:2]),
        ("What's good.", C[1:] + T[:1]),
    ],
    "chatter": [
        ("Beautiful day out here.", C[:1]),
        ("Nah, I told him already. He ain't listen.", C[1:2]),
        ("[quietly] You hear them shots last night?", C[2:]),
        ("I'm just tryna get my steps in, man.", C[:1]),
        ("Yeah, yeah. I'll call you back.", C[1:2]),
        ("This park was way nicer when we was kids.", C[2:]),
        ("Watch your step, it's muddy up there.", C[:1]),
        ("[quietly] They say it ain't safe out here after dark.", C[1:2]),
        ("[laughs] Nah, that's crazy. That's crazy.", C[2:]),
        ("Who left all this trash out here?", C[:1]),
    ],
    "flee": [
        ("[scared] Oh hell nah!", C),
        ("[shouts] I ain't in it! I ain't in it!", C[:2]),
        ("[panicked] Yo, chill! Chill!", C[1:]),
    ],
    # The player's own voice (B: call out).
    "callout": [
        ("What's good?", ("player",)),
        ("[aggressive] You lookin' at me?", ("player",)),
        ("Run it then.", ("player",)),
        ("Say somethin'.", ("player",)),
        ("[shouts] What's up, then?", ("player",)),
    ],
    "player_win": [
        ("[breathless] Stay down.", ("player",)),
        ("[breathless] Light work.", ("player",)),
    ],
}


def takes(only):
    """Every (kind, persona, n, text) take, n numbering a persona's lines of a kind."""
    out = []
    for kind, lines in LINES.items():
        if only and kind not in only:
            continue
        count = {}
        for text, personas in lines:
            for persona in personas:
                count[persona] = count.get(persona, 0) + 1
                out.append((kind, persona, count[persona], text))
    return out


def speak(key, voice, text, model):
    body = json.dumps({"text": text, "model_id": model}).encode()
    req = urllib.request.Request(f"{API}/{voice}?output_format={FORMAT}", data=body, method="POST",
                                 headers={"xi-api-key": key, "Content-Type": "application/json",
                                          "Accept": "audio/mpeg"})
    with urllib.request.urlopen(req, timeout=120) as r:
        return r.read()


def write_table(project_root, out_dir):
    """src/audio/voice.luau from the takes on disk (all kinds, not just --only)."""
    rows = []
    for kind, persona, n, text in takes(None):
        dest = out_dir / f"{kind}_{persona}_{n}.mp3"
        if not dest.exists():
            continue
        ident = stable_id(dest.relative_to(project_root).as_posix())
        seconds = dest.stat().st_size * 8 / BITRATE
        rows.append((kind, persona, ident, seconds, text))
    lines = [
        "--!nonstrict",
        "-- Spoken lines by kind, generated by tools/gen_speech.py (do not edit by hand:",
        "-- re-run `python3 tools/gen_speech.py --table`). Each take: the asset ID, the",
        "-- persona (one ElevenLabs voice), its length in seconds and what is said.",
        "-- view/speech.luau picks a take of the speaker's own persona when it has one.",
        "return {",
    ]
    by_kind = {}
    for row in rows:
        by_kind.setdefault(row[0], []).append(row)
    for kind in LINES:
        if kind not in by_kind:
            continue
        lines.append(f"    {kind} = {{")
        for _, persona, ident, seconds, text in by_kind[kind]:
            said = text.replace("\\", "\\\\").replace('"', '\\"')
            lines.append(f'        {{ id = "{ident}", persona = "{persona}", seconds = {seconds:.2f}, text = "{said}" }},')
        lines.append("    },")
    lines.append("    -- persona -> kind (player / thug / civilian)")
    lines.append("    personas = {")
    for persona, (_, kind) in PERSONAS.items():
        lines.append(f'        {persona} = "{kind}",')
    lines.append("    },")
    lines.append("}")
    path = project_root / "src" / "audio" / "voice.luau"
    path.write_text("\n".join(lines) + "\n")
    print(f"wrote {path.relative_to(ROOT)} ({len(rows)} takes)")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--go", action="store_true", help="actually call the API and spend credits")
    ap.add_argument("--only", nargs="*", help="only these kinds")
    ap.add_argument("--project", default="game/projects/human")
    ap.add_argument("--table", action="store_true", help="only rewrite src/audio/voice.luau")
    a = ap.parse_args()
    for kind in a.only or ():
        if kind not in LINES:
            sys.exit(f"unknown kind: {kind}")
    project_root = (ROOT / a.project).resolve()
    out_dir = project_root / "assets" / "source" / "speech"
    if a.table:
        write_table(project_root, out_dir)
        return

    plan = [(k, p, n, t, out_dir / f"{k}_{p}_{n}.mp3") for k, p, n, t in takes(a.only)]
    plan = [entry for entry in plan if not entry[4].exists()]
    credits = sum(len(t) for _, _, _, t, _ in plan)
    print(f"target: {out_dir}")
    print(f"{len(plan)} takes to generate, ~{credits} credits (about 1 per character)")
    for kind, persona, n, text, _ in plan:
        print(f"  {'GEN ' if a.go else 'plan'} {kind}_{persona}_{n}: {text}")
    if not a.go:
        print("\nDRY RUN. Re-run with --go to generate.")
        return
    key = read_key()
    if not key:
        sys.exit(f"no API key: set $ELEVENLABS_API_KEY or write it to {KEY_FILE}")

    out_dir.mkdir(parents=True, exist_ok=True)
    model = MODELS[0]
    done, failed = 0, 0
    for kind, persona, n, text, dest in plan:
        voice = PERSONAS[persona][0]
        try:
            try:
                audio = speak(key, voice, text, model)
            except urllib.error.HTTPError as e:
                if e.code in (400, 422) and model != MODELS[-1]:
                    detail = e.read().decode("utf-8", "replace")[:200]
                    print(f"  {model} refused ({e.code}: {detail}); falling back to {MODELS[-1]}")
                    model = MODELS[-1]
                    audio = speak(key, voice, text, model)
                else:
                    raise
            if len(audio) < 256:
                raise IOError(f"suspiciously small response ({len(audio)} bytes)")
            dest.write_bytes(audio)
            ident = stable_id(dest.relative_to(project_root).as_posix())
            dest.with_name(dest.name + ".yorkasset").write_text('{"schemaVersion":1,"id":"%s"}\n' % ident)
            done += 1
            print(f"  ok  {dest.name}  {len(audio) // 1024}KB")
        except urllib.error.HTTPError as e:
            failed += 1
            print(f"  ERR {dest.name}  HTTP {e.code}: {e.read().decode('utf-8', 'replace')[:300]}")
            if e.code in (401, 403):
                break
        except Exception as e:  # network hiccup: keep going, a re-run resumes
            failed += 1
            print(f"  ERR {dest.name}  {e}")
    print(f"\ndone, {done}/{len(plan)} ok" + (f", {failed} failed" if failed else "") + f" (model {model})")
    write_table(project_root, out_dir)
    if failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
