#!/usr/bin/env python3
"""Download York's CC0 PBR materials (ambientCG) and plant/rock/tree models
(Poly Haven) into assets/materials and assets/models.

    tools/fetch_assets.py                 # everything, 4K
    tools/fetch_assets.py --res 2K        # smaller (about 1/4 the disk and VRAM)
    tools/fetch_assets.py --only Brick Bark --no-models
    tools/fetch_assets.py --scene city    # just what a scene uses
    tools/fetch_assets.py --list
    tools/fetch_assets.py --project game/projects/realism --res 2K
        # import the small ("import": true) models into a York project, with
        # a .yorkasset sidecar per file (stable IDs, so scenes can reference them)

Every material lands as assets/materials/<Name>/{albedo,normal,roughness,
height,ao,metalness}.jpg (normal is OpenGL/+Y; missing maps are simply absent)
plus material.json. Re-running skips what is already on disk. Stdlib only.
"""
import argparse, hashlib, json, shutil, sys, tempfile, threading, urllib.request, uuid, zipfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "assets" / "asset_manifest.json"
MAT_DIR = ROOT / "assets" / "materials"
MODEL_DIR = ROOT / "assets" / "models"
PROJECT_ROOT = None       # set by --project
PROJECT_MODEL_DIR = None
UA = {"User-Agent": "york-engine-asset-fetch/1.0"}
# ambientCG map suffix -> our canonical file name
MAPS = {"Color": "albedo", "NormalGL": "normal", "Roughness": "roughness",
        "Displacement": "height", "AmbientOcclusion": "ao", "Metalness": "metalness",
        "Opacity": "opacity", "Emission": "emission"}
lock = threading.Lock()

def log(msg):
    with lock: print(msg, flush=True)

def open_url(url, tries=4):
    for i in range(tries):
        try:
            return urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=60)
        except Exception as e:
            if i == tries - 1: raise
    
def get_json(url):
    with open_url(url) as r: return json.load(r)

def download(url, dest: Path, md5=None):
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_suffix(dest.suffix + ".part")
    h = hashlib.md5()
    with open_url(url) as r, open(part, "wb") as f:
        while chunk := r.read(1 << 20):
            f.write(chunk); h.update(chunk)
    if md5 and h.hexdigest() != md5:
        part.unlink(missing_ok=True)
        raise IOError(f"md5 mismatch for {url}")
    part.replace(dest)

def write_meta(out, meta, spec):
    """material.json is read by the engine (PbrMaterialStore): tile_metres is
    the real-world size of one texture repeat, height_metres the parallax relief
    depth, porosity how much rain darkens it, emission_strength how bright an
    emission map glows (lit windows). Written last, so its presence marks a
    complete download."""
    for key in ("tile_metres", "height_metres", "porosity", "emission_strength"):
        if key in spec: meta[key] = spec[key]
    (out / "material.json").write_text(json.dumps(meta, indent=2))

def fetch_material(name, spec, res):
    out = MAT_DIR / name
    if (out / "material.json").exists():
        # Already downloaded: just refresh the tuning fields from the manifest.
        meta = json.loads((out / "material.json").read_text())
        write_meta(out, meta, spec)
        return name, "cached"
    aid = spec["id"]
    zname = f"{aid}_{res}-JPG.zip"
    with tempfile.TemporaryDirectory() as td:
        zpath = Path(td) / zname
        download(f"https://ambientcg.com/get?file={zname}", zpath)
        out.mkdir(parents=True, exist_ok=True)
        found = {}
        with zipfile.ZipFile(zpath) as z:
            for member in z.namelist():
                stem = Path(member).stem                    # ID_4K-JPG_Color
                suffix = stem.rsplit("_", 1)[-1]
                if suffix in MAPS and member.lower().endswith(".jpg"):
                    target = out / f"{MAPS[suffix]}.jpg"
                    with z.open(member) as src, open(target, "wb") as dst:
                        shutil.copyfileobj(src, dst)
                    found[MAPS[suffix]] = target.name
        if "albedo" not in found or "normal" not in found:
            shutil.rmtree(out, ignore_errors=True)
            raise RuntimeError(f"{aid}: archive missing albedo/normal ({sorted(found)})")
    meta = {"name": name, "source": f"https://ambientcg.com/a/{aid}", "license": "CC0-1.0",
            "id": aid, "resolution": res, "scenes": spec.get("scenes", []), "maps": found}
    write_meta(out, meta, spec)
    return name, f"ok ({len(found)} maps)"

def stable_id(relative_path):
    """A UUID-v4-shaped ID (the asset database insists on that shape) derived
    from the project-relative path, so it is the same on every machine."""
    digest = hashlib.sha256(("york-asset:" + relative_path).encode()).digest()
    return str(uuid.UUID(bytes=digest[:16], version=4))


def write_sidecars(folder, base):
    """Every file under a project asset root needs a .yorkasset sidecar. The ID
    is derived from the file's path so re-running (or another machine) yields
    the same IDs and saved scenes keep resolving."""
    for path in sorted(folder.rglob("*")):
        if not path.is_file() or path.name.endswith(".yorkasset"):
            continue
        side = path.with_name(path.name + ".yorkasset")
        if side.exists(): continue
        rel = path.relative_to(base).as_posix()
        ident = stable_id(rel)
        side.write_text('{"schemaVersion":1,"id":"%s"}\n' % ident)

def fetch_model(aid, spec, res):
    out = (PROJECT_MODEL_DIR or MODEL_DIR) / aid
    if (out / "model.json").exists() or (PROJECT_MODEL_DIR and (out / f"{aid}.gltf").exists()):
        if PROJECT_MODEL_DIR: write_sidecars(out, PROJECT_ROOT)
        return aid, "cached"
    files = get_json(f"https://api.polyhaven.com/files/{aid}")["gltf"]
    pick = res.lower()
    if pick not in files:  # fall back to the closest lower resolution on offer
        order = ["1k", "2k", "4k", "8k"]
        lower = [r for r in order if r in files and order.index(r) <= order.index(pick)]
        pick = lower[-1] if lower else sorted(files)[0]
    entry = files[pick]["gltf"]
    out.mkdir(parents=True, exist_ok=True)
    download(entry["url"], out / f"{aid}.gltf")
    for rel, f in entry.get("include", {}).items():
        download(f["url"], out / rel, f.get("md5"))
    meta = {"name": aid, "source": f"https://polyhaven.com/a/{aid}", "license": "CC0-1.0",
            "resolution": pick, "scenes": spec.get("scenes", []), "gltf": f"{aid}.gltf"}
    if PROJECT_MODEL_DIR:
        write_sidecars(out, PROJECT_ROOT)  # model.json would just be one more asset to hash
    else:
        (out / "model.json").write_text(json.dumps(meta, indent=2))
    return aid, f"ok ({pick})"

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--res", default="4K", choices=["1K", "2K", "4K", "8K"])
    ap.add_argument("--only", nargs="*", help="material/model names to fetch")
    ap.add_argument("--scene", help="only assets tagged with this scene (terrain, city, home, forest, night-forest, pond)")
    ap.add_argument("--no-models", action="store_true")
    ap.add_argument("--no-materials", action="store_true")
    ap.add_argument("--jobs", type=int, default=3)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--project", help="York project dir: import the small models into <dir>/assets/source/polyhaven")
    a = ap.parse_args()
    global PROJECT_ROOT, PROJECT_MODEL_DIR
    if a.project:
        PROJECT_ROOT = Path(a.project).resolve()
        PROJECT_MODEL_DIR = PROJECT_ROOT / "assets" / "source" / "polyhaven"
        a.no_materials = True

    man = json.loads(MANIFEST.read_text())
    def want(n, s):
        if a.only and n not in a.only: return False
        if a.scene and a.scene not in s.get("scenes", []): return False
        return True
    mats = {} if a.no_materials else {n: s for n, s in man["materials"].items() if want(n, s)}
    mods = {} if a.no_models else {n: s for n, s in man["models"].items()
                                   if want(n, s) and (not a.project or s.get("import"))}
    if a.list:
        for n, s in mats.items(): print(f"material {n:18} {s['id']:20} {','.join(s['scenes'])}")
        for n, s in mods.items():  print(f"model    {n:18} {'':20} {','.join(s['scenes'])}")
        return
    jobs = [(fetch_material, n, s) for n, s in mats.items()] + [(fetch_model, n, s) for n, s in mods.items()]
    log(f"fetching {len(mats)} materials + {len(mods)} models at {a.res} -> {ROOT/'assets'}")
    failed = []
    with ThreadPoolExecutor(a.jobs) as ex:
        futs = {ex.submit(fn, n, s, a.res): n for fn, n, s in jobs}
        for f in as_completed(futs):
            n = futs[f]
            try: log(f"  {n}: {f.result()[1]}")
            except Exception as e:
                failed.append(n); log(f"  {n}: FAILED {e}")
    log(f"done, {len(jobs) - len(failed)}/{len(jobs)} ok")
    if failed: log("failed: " + ", ".join(failed)); sys.exit(1)

if __name__ == "__main__":
    main()
