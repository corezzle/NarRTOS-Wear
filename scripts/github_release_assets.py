#!/usr/bin/env python3
"""Turn scripts/release.py output into a flat file list for a GitHub Release.

GitHub Release assets cannot live in folders, and every board produces files with
the same names (bootloader.bin, firmware.bin, ...). This script prefixes each part
with its board name, rewrites the per-board manifests to match, and writes:

  <env>-manifest.json      parts (file name + flash offset) and flash flags for one board
  <env>-<part>.bin         the parts listed in that manifest
  narrtos-wear-<env>-<version>-full.bin   single image for esptool users (written at 0x0)
  boards.json              index of the release: tag, firmware version, boards
  SHA256SUMS               checksums of every file above

Corezzle Imager reads boards.json, lets the user pick a board, downloads the parts of
<env>-manifest.json, checks them against SHA256SUMS and writes them over USB. Writing
the parts (not the full image) keeps the settings partition (NVS) intact.

Usage (several release.py output folders can be merged, e.g. one per CI job):
  python3 scripts/github_release_assets.py --tag v0.3.0 --out dist out-a out-b ...
"""
import argparse
import hashlib
import json
import os
import shutil
import sys


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for blk in iter(lambda: f.read(1 << 20), b""):
            h.update(blk)
    return h.hexdigest()


def load(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def dump(obj, path):
    with open(path, "w", encoding="utf-8") as f:
        json.dump(obj, f, indent=2, ensure_ascii=False)
        f.write("\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tag", required=True, help="git tag of the release, e.g. v0.3.0")
    ap.add_argument("--out", required=True, help="output folder (must be empty or missing)")
    ap.add_argument("src", nargs="+", help="release.py output folder(s) (the --out of release.py)")
    a = ap.parse_args()

    if os.path.isdir(a.out) and os.listdir(a.out):
        sys.exit(f"!! {a.out} is not empty")
    os.makedirs(a.out, exist_ok=True)

    info = None
    boards = {}
    for src in a.src:
        man = load(os.path.join(src, "manifest.json"))
        if info is None:
            info = man
        elif (man.get("version"), man.get("commit")) != (info.get("version"), info.get("commit")):
            sys.exit(f"!! {src}: version/commit {man.get('version')}/{man.get('commit')} "
                     f"does not match {info.get('version')}/{info.get('commit')}")

        for env, b in sorted(man.get("builds", {}).items()):
            if env in boards:
                sys.exit(f"!! board {env} appears twice")
            if "web_manifest" not in b:
                sys.exit(f"!! {src}: {env} has no web manifest")
            web_path = os.path.join(src, b["web_manifest"])
            web_dir = os.path.dirname(web_path)
            web = load(web_path)

            parts = []
            for p in web["builds"][0]["parts"]:
                name = f"{env}-{os.path.basename(p['path'])}"
                shutil.copyfile(os.path.join(web_dir, p["path"]), os.path.join(a.out, name))
                parts.append({"path": name, "offset": p["offset"]})
            web["builds"][0]["parts"] = parts
            web["tag"] = a.tag
            manifest_name = f"{env}-manifest.json"
            dump(web, os.path.join(a.out, manifest_name))

            full = b["full_image"]["file"]
            shutil.copyfile(os.path.join(src, full), os.path.join(a.out, full))

            boards[env] = {"name": web.get("name", env), "manifest": manifest_name, "full_image": full}

    if not boards:
        sys.exit("!! no boards found")

    dump({
        "product": info.get("product", "NarRTOS Wear"),
        "tag": a.tag,
        "version": info["version"],
        "version_code": info.get("version_code"),
        "commit": info.get("commit"),
        "date": info.get("date"),
        "chip": "esp32s3",
        "boards": boards,
    }, os.path.join(a.out, "boards.json"))

    files = sorted(f for f in os.listdir(a.out) if f != "SHA256SUMS")
    with open(os.path.join(a.out, "SHA256SUMS"), "w") as f:
        for name in files:
            f.write(f"{sha256(os.path.join(a.out, name))}  {name}\n")

    print(f"{a.tag} (firmware {info['version']}, {info.get('commit')}) -> {a.out}/")
    for name in files + ["SHA256SUMS"]:
        print(f"  {name}  ({os.path.getsize(os.path.join(a.out, name)) // 1024} KB)")


if __name__ == "__main__":
    main()
