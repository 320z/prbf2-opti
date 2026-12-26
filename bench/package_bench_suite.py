#!/usr/bin/env python3
"""Package bench hook d3d9.dll + curated 5-map battle suite into a GitHub Release directory with bench_manifest.json."""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
from pathlib import Path
import shutil
import zipfile

CURATED_MAPS = [
    {
        "id": "reichswald_battle_gpm_cq_32",
        "display_name": "Reichswald",
        "biome": "Dense Forest / Overgrowth",
        "in_quick_suite": True,
    },
    {
        "id": "omaha_beach_battle_gpm_cq_64",
        "display_name": "Omaha Beach",
        "biome": "Coastal / Mixed Combined Arms",
        "in_quick_suite": True,
    },
    {
        "id": "fallujah_west_battle_gpm_insurgency_64",
        "display_name": "Fallujah West",
        "biome": "Dense Urban CQB",
        "in_quick_suite": True,
    },
    {
        "id": "donbas_battle_gpm_cq_32",
        "display_name": "Donbas",
        "biome": "Fields & Forest Heavy Battle",
        "in_quick_suite": False,
    },
    {
        "id": "beirut_battle_gpm_cq_64",
        "display_name": "Beirut",
        "biome": "High-Rise Urban & Coastline",
        "in_quick_suite": False,
    },
]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description="Package benchmark suite zips + bench_manifest.json for GitHub Releases")
    ap.add_argument("--suite-version", default="bench-suite-v1", help="Release tag & suite version (default: bench-suite-v1)")
    ap.add_argument("--repo", default="eonflux7/prbf2-opti", help="GitHub owner/repo slug")
    ap.add_argument("--hook-dll", default="bench/build/d3d9.dll", help="Path to built bench hook d3d9.dll")
    ap.add_argument("--battle-dir", default="bench/demos/battle", help="Directory containing battle demos/cams/hotzones")
    ap.add_argument("--tool-dist", default="bench_tool/dist", help="Optional directory containing built pr-opti-bench binaries")
    ap.add_argument("--out", default="dist/bench-suite-v1", help="Output directory for release assets")
    ap.add_argument("--base-url", default="", help="Override asset download base URL")
    args = ap.parse_args()

    hook_dll = Path(args.hook_dll)
    if not hook_dll.is_file():
        raise SystemExit(f"Missing bench hook DLL: {hook_dll} (run `bash bench/hook/build.sh` first)")

    battle_dir = Path(args.battle_dir)
    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)

    tag = args.suite_version.strip()
    base_url = (
        args.base_url.rstrip("/")
        if args.base_url
        else f"https://github.com/{args.repo.strip('/')}/releases/download/{tag}"
    )

    # 1. Package bench_hook.zip (containing d3d9.dll)
    hook_zip_name = f"pr-opti-bench-hook-{tag}.zip"
    hook_zip = out_dir / hook_zip_name
    with zipfile.ZipFile(hook_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        zf.write(hook_dll, arcname="d3d9.dll")

    hook_entry = {
        "url": f"{base_url}/{hook_zip_name}",
        "sha256": sha256_file(hook_zip),
        "dll_sha256": sha256_file(hook_dll),
        "size_bytes": hook_zip.stat().st_size,
    }

    # 2. Package each curated map into its own zip so Quick Suite only downloads 3 maps (~55 MB)
    map_entries = []
    for m in CURATED_MAPS:
        mid = m["id"]
        demo = battle_dir / f"{mid}.bf2demo"
        cam = battle_dir / f"{mid}.bf2cam"
        hz = battle_dir / f"{mid}_hotzone.json"
        for p in (demo, cam, hz):
            if not p.is_file():
                raise SystemExit(f"Missing battle asset: {p}")

        # .bf2demo/.bf2cam are already zlib-compressed, so ZIP_STORED is fast & avoids double-compressing
        map_zip_name = f"pr-opti-bench-map-{mid}.zip"
        map_zip = out_dir / map_zip_name
        with zipfile.ZipFile(map_zip, "w", compression=zipfile.ZIP_STORED) as zf:
            zf.write(demo, arcname=demo.name)
            zf.write(cam, arcname=cam.name)
            zf.write(hz, arcname=hz.name)

        map_entries.append(
            {
                "id": mid,
                "display_name": m["display_name"],
                "biome": m["biome"],
                "in_quick_suite": m["in_quick_suite"],
                "url": f"{base_url}/{map_zip_name}",
                "sha256": sha256_file(map_zip),
                "size_bytes": map_zip.stat().st_size,
                "demo_file": demo.name,
                "cam_file": cam.name,
                "hotzone_file": hz.name,
            }
        )

    # 3. Copy standalone pr-opti-bench binaries if already built
    tool_dist = Path(args.tool_dist)
    for bin_name in ("pr-opti-bench-windows-x64.exe", "pr-opti-bench-linux-x64"):
        src = tool_dist / bin_name
        if src.is_file():
            shutil.copy2(src, out_dir / bin_name)

    manifest = {
        "schema_version": 1,
        "suite_version": tag,
        "released_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%d"),
        "hook": hook_entry,
        "maps": map_entries,
    }
    (out_dir / "bench_manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8"
    )

    checksums = []
    for f in sorted(out_dir.iterdir()):
        if f.is_file() and f.name != "SHA256SUMS.txt":
            checksums.append(f"{sha256_file(f)}  {f.name}")
    (out_dir / "SHA256SUMS.txt").write_text("\n".join(checksums) + "\n", encoding="utf-8")

    print(f"Packaged benchmark suite '{tag}' into {out_dir}:")
    for line in checksums:
        print(f"  {line}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
