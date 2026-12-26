#!/usr/bin/env python3
"""
Offline PR:BF2 .bf2demo Battle Analyzer & Hot-Zone Camera Generator.

Decodes BF2's GameEventManager bitstream directly from retail .bf2demo files
(using OpenBF2's exact wire layouts) to build a spatiotemporal combat heatmap:
  - KilledByEvent (deaths with exact world XYZ + killer/victim/weapon)
  - CreateObjectEvent (spawned projectiles, smoke, rockets, vehicles, kits, craters with XYZ)
  - DestroyObjectEvent (detonations & destroyed vehicles/projectiles at tracked XYZ)
  - ArtilleryEvent / SpottedEvent / EnterVehicleEvent / CreateKitEvent / HandleDropEvent

Automatically picks the highest-intensity sustained combat window (default 105s / 1.75 min)
and generates:
  1. A medium-height slow-pan + slow-turn .bf2cam track (synced to world ticks via
     demo.syncCameraAndDemo 1) that smoothly tracks the drifting combat centroid.
  2. An optional tail-truncated .bf2demo ending right after the battle window.
  3. A JSON metadata sidecar with exact tick ranges and fast-forward frame counts.
"""

from __future__ import annotations

import argparse
from collections import Counter, defaultdict, deque
from dataclasses import dataclass
import getpass
import json
import math
import os
from pathlib import Path
import re
import struct
import sys
from typing import Any
import zipfile
import zlib

REPO_ROOT = Path(__file__).resolve().parent.parent


def _detect_default_pr_dir() -> Path | None:
    """Locate read-only retail PR:BF2 mods/pr directory from env or standard locations."""
    pr_dir_env = os.environ.get("PRBF2_DIR")
    if pr_dir_env:
        p = Path(pr_dir_env).expanduser()
        if (p / "levels").is_dir():
            return p
    for env_key in ("PRBENCH_PR_ROOT", "PRBF2_ROOT"):
        val = os.environ.get(env_key)
        if val:
            p = Path(val).expanduser() / "mods" / "pr"
            if (p / "levels").is_dir():
                return p
    for cand in (
        Path("/run/media") / getpass.getuser() / "ssd1" / "games" / "prbf2" / "mods" / "pr",
        Path.home() / "games" / "pr" / "game" / "mods" / "pr",
        REPO_ROOT / "bench" / "runtime" / "mods" / "pr",
        Path("mods/pr"),
    ):
        if (cand / "levels").is_dir():
            return cand
    return None


def _to_repo_rel(p: Path) -> str:
    """Return repo-relative POSIX path if under REPO_ROOT, else str(p)."""
    rp = p.resolve()
    try:
        return rp.relative_to(REPO_ROOT).as_posix()
    except ValueError:
        return str(rp)


# ---------------------------------------------------------------------------
# Read-only map scene loader (Heightmap + StaticObjects + Overgrowth + GPO)
# ---------------------------------------------------------------------------

_VEG_TOKENS = (
    "tree", "palm", "bush", "pine", "spruce", "birch", "oak", "hedge", "fern",
    "shrub", "foliage", "crop", "field", "reed", "bamboo", "cypress", "poplar",
    "willow", "acacia", "olive", "maple", "aspen", "cedar", "juniper", "ivy",
)

_PROP_EXCLUDE_TOKENS = (
    "crate", "barrel", "drum", "trash", "rubbish", "garbage", "sign", "lamp",
    "light", "pole", "wire", "cable", "fence", "wall", "post", "bench", "chair",
    "table", "box", "pallet", "sandbag", "tire", "rock", "rubble", "debris",
    "cone", "barrier", "bollard", "grave", "flower", "pot", "window", "door",
    "curtain", "plank", "beam", "pipe", "duct", "vent", "dish", "antenna",
    "flag", "cloth", "carpet", "bed", "mattress", "wreck", "truck", "jeep",
    "container", "tent", "camo", "ladder", "stair", "rail", "curb", "pavement",
    "decal", "puddle", "statue", "cart", "wheel", "hay", "stump", "woodpile",
    "berm", "trench", "foxhole", "crater", "razor", "barbed", "gate", "pillar",
    "column", "awning", "umbrella", "stall", "dumpster", "hydrant", "generator",
    "transformer", "boiler", "bag", "car_", "_car", "boat", "road", "bridge_railing",
)

_BUILDING_TOKENS = (
    "house", "build", "bldg", "apart", "apt", "hangar", "factory", "warehouse",
    "mosque", "church", "tower", "bunker", "barn", "school", "hospital", "hotel",
    "terminal", "office", "compound", "ruin", "shed", "silo", "bridge", "castle",
    "palace", "shop", "store", "depot", "barrack", "garage", "villa", "hut",
    "cabin", "block", "shack", "hall", "station", "clinic", "bank", "mill",
    "chapel", "temple", "minaret", "fort", "citadel", "pier", "dock", "plant",
    "refinery", "reactor", "radar", "guardhouse", "outpost", "farm", "stable",
    "manor", "mansion", "flat", "tenement", "kiosk", "pavilion", "stadium",
    "theater", "cinema", "bakery", "cafe", "market", "bazaar", "courtyard",
    "embassy", "police", "prison", "hq", "city", "village", "suburb", "civ_",
)

_RE_TRANS_POS = re.compile(
    r"Object\.absoluteTransformation\s+\[[^\]]+\]\[[^\]]+\]\[[^\]]+\]\[([0-9.eE+-]+)/([0-9.eE+-]+)/([0-9.eE+-]+)/",
    re.I,
)


def _classify_static_template(tpl: str, run_path: str = "") -> str:
    """Classify a StaticObjects.con template as 'veg', 'building', or 'prop'."""
    tl = tpl.lower()
    rl = run_path.lower()
    if "/vegitation/" in rl or "/vegetation/" in rl or "/trees/" in rl or "/foliage/" in rl:
        return "veg"
    if any(tok in tl for tok in _VEG_TOKENS):
        return "veg"
    if any(tok in tl for tok in _PROP_EXCLUDE_TOKENS):
        return "prop"
    if "/buildings/" in rl or "/house" in rl or "/village" in rl or "/city" in rl:
        return "building"
    if any(tok in tl for tok in _BUILDING_TOKENS):
        return "building"
    return "prop"


class MapScene:
    """Read-only PR:BF2 map geometry & terrain index for terrain- and density-aware cameras."""

    def __init__(
        self,
        map_name: str,
        hm_w: int,
        hm_h: int,
        sx: float,
        sy: float,
        sz: float,
        hm_vals: tuple[int, ...],
        water_level: float,
        buildings: list[tuple[float, float, float]],
        props: list[tuple[float, float, float]],
        veg: list[tuple[float, float, float]],
        gpo_points: list[tuple[float, float, float]],
        source_path: str = "",
    ) -> None:
        self.map_name = map_name
        self.hm_w = hm_w
        self.hm_h = hm_h
        self.sx = sx
        self.sy = sy
        self.sz = sz
        self.hm_vals = hm_vals
        self.water_level = water_level
        self.half_x = (hm_w - 1) * sx * 0.5
        self.half_z = (hm_h - 1) * sz * 0.5
        self.map_half_extent = max(self.half_x, self.half_z)
        self.buildings = buildings
        self.props = props
        self.veg = veg
        self.gpo_points = gpo_points
        self.source_path = source_path

        # 64m spatial hash grids for proximity queries + 32m aggregated clusters for fast frustum scoring
        self.grid_size = 64.0
        self.bldg_grid: dict[tuple[int, int], list[tuple[float, float, float]]] = defaultdict(list)
        self.prop_grid: dict[tuple[int, int], list[tuple[float, float, float]]] = defaultdict(list)
        self.veg_grid: dict[tuple[int, int], list[tuple[float, float, float]]] = defaultdict(list)
        gs = self.grid_size
        for p in buildings:
            self.bldg_grid[(int(math.floor(p[0] / gs)), int(math.floor(p[2] / gs)))].append(p)
        for p in props:
            self.prop_grid[(int(math.floor(p[0] / gs)), int(math.floor(p[2] / gs)))].append(p)
        for p in veg:
            self.veg_grid[(int(math.floor(p[0] / gs)), int(math.floor(p[2] / gs)))].append(p)

        self.bldg_clusters = self._build_clusters(buildings, cell=32.0)
        self.prop_clusters = self._build_clusters(props, cell=32.0)
        self.veg_clusters = self._build_clusters(veg, cell=32.0)

    @staticmethod
    def _build_clusters(
        pts: list[tuple[float, float, float]], cell: float = 32.0
    ) -> dict[tuple[int, int], list[tuple[float, float, float, int]]]:
        """Aggregate points into 32m micro-cell centroids (cx, cy_max, cz, count) bucketed by 64m super-cell."""
        micro: dict[tuple[int, int], list[float]] = {}
        for x, y, z in pts:
            mk = (int(math.floor(x / cell)), int(math.floor(z / cell)))
            rec = micro.get(mk)
            if rec is None:
                micro[mk] = [x, y, z, 1.0]
            else:
                rec[0] += x
                if y > rec[1]:
                    rec[1] = y
                rec[2] += z
                rec[3] += 1.0
        super_grid: dict[tuple[int, int], list[tuple[float, float, float, int]]] = defaultdict(list)
        for (mx, mz), (sx_, ymax, sz_, cnt) in micro.items():
            icnt = int(cnt)
            super_grid[(mx >> 1, mz >> 1)].append((sx_ / cnt, ymax, sz_ / cnt, icnt))
        return super_grid

    def in_bounds(self, x: float, z: float, margin: float = 32.0) -> bool:
        return (
            abs(x) <= max(64.0, self.half_x - margin)
            and abs(z) <= max(64.0, self.half_z - margin)
        )

    def terrain_y(self, x: float, z: float) -> float:
        """Bilinearly sampled BF2 HeightmapPrimary elevation at world (x, z)."""
        fx = (x + self.half_x) / self.sx
        fz = (z + self.half_z) / self.sz
        ix = max(0, min(self.hm_w - 2, int(math.floor(fx))))
        iz = max(0, min(self.hm_h - 2, int(math.floor(fz))))
        tx = max(0.0, min(1.0, fx - ix))
        tz = max(0.0, min(1.0, fz - iz))
        row0 = iz * self.hm_w + ix
        row1 = row0 + self.hm_w
        vals = self.hm_vals
        v0 = vals[row0] + (vals[row0 + 1] - vals[row0]) * tx
        v1 = vals[row1] + (vals[row1 + 1] - vals[row1]) * tx
        return (v0 + (v1 - v0) * tz) * self.sy

    def surface_y(self, x: float, z: float) -> float:
        """Terrain or sea water surface elevation, whichever is higher."""
        ty = self.terrain_y(x, z)
        return ty if ty >= self.water_level else self.water_level

    def is_visible_from(
        self,
        ex: float,
        ey: float,
        ez: float,
        px: float,
        py: float,
        pz: float,
        obj_height: float = 6.0,
    ) -> bool:
        """Fast 3-point terrain occlusion check between camera eye and an object's upper body."""
        dx = px - ex
        dz = pz - ez
        if dx * dx + dz * dz < 8100.0:  # < 90m: skip mid-ray check
            return True
        ty_obj = max(py, self.surface_y(px, pz)) + obj_height
        dy = ty_obj - ey
        for t in (0.25, 0.5, 0.75):
            if self.terrain_y(ex + dx * t, ez + dz * t) > ey + dy * t + 2.0:
                return False
        return True

    def nearby_building_roof(self, x: float, z: float, horiz_radius: float = 15.0) -> float | None:
        """Return highest estimated building roof Y within horiz_radius of (x, z), or None."""
        gs = self.grid_size
        cx = int(math.floor(x / gs))
        cz = int(math.floor(z / gs))
        r2 = horiz_radius * horiz_radius
        best: float | None = None
        for gx in (cx - 1, cx, cx + 1):
            for gz in (cz - 1, cz, cz + 1):
                for bx, by, bz in self.bldg_grid.get((gx, gz), ()):
                    dx = bx - x
                    dz = bz - z
                    if dx * dx + dz * dz <= r2:
                        roof = max(by, self.surface_y(bx, bz)) + 16.0
                        if best is None or roof > best:
                            best = roof
        return best

    def local_density_counts(self, cx: float, cz: float, radius: float = 200.0) -> tuple[int, int, int]:
        """Count (buildings, props, veg) within radius meters of (cx, cz)."""
        gs = self.grid_size
        span = int(math.ceil(radius / gs))
        gx0 = int(math.floor(cx / gs))
        gz0 = int(math.floor(cz / gs))
        r2 = radius * radius
        nb = np_ = nv = 0
        for gx in range(gx0 - span, gx0 + span + 1):
            for gz in range(gz0 - span, gz0 + span + 1):
                key = (gx, gz)
                for p in self.bldg_grid.get(key, ()):
                    if (p[0] - cx) ** 2 + (p[2] - cz) ** 2 <= r2:
                        nb += 1
                for p in self.prop_grid.get(key, ()):
                    if (p[0] - cx) ** 2 + (p[2] - cz) ** 2 <= r2:
                        np_ += 1
                for p in self.veg_grid.get(key, ()):
                    if (p[0] - cx) ** 2 + (p[2] - cz) ** 2 <= r2:
                        nv += 1
        return (nb, np_, nv)

    def query_grid_frustum(
        self,
        clusters: dict[tuple[int, int], list[tuple[float, float, float, int]]],
        ex: float,
        ey: float,
        ez: float,
        fx: float,
        fz: float,
        cos_half: float,
        max_dist: float,
        obj_height: float,
        check_los: bool = True,
    ) -> tuple[float, int]:
        """Return (distance-weighted score, visible count) of 32m clusters in camera frustum."""
        gs = self.grid_size
        span = int(math.ceil(max_dist / gs))
        gx0 = int(math.floor(ex / gs))
        gz0 = int(math.floor(ez / gs))
        max_d2 = max_dist * max_dist
        cell_pad = gs * 0.75
        score = 0.0
        count = 0
        for gx in range(gx0 - span, gx0 + span + 1):
            cell_cx = (gx + 0.5) * gs - ex
            for gz in range(gz0 - span, gz0 + span + 1):
                pts = clusters.get((gx, gz))
                if not pts:
                    continue
                cell_cz = (gz + 0.5) * gs - ez
                cd = math.hypot(cell_cx, cell_cz)
                if cd > max_dist + cell_pad:
                    continue
                if cd > cell_pad:
                    if (cell_cx * fx + cell_cz * fz + cell_pad) / cd < cos_half:
                        continue
                for px, py, pz, cnt in pts:
                    dx = px - ex
                    dz = pz - ez
                    d2 = dx * dx + dz * dz
                    if d2 < 225.0 or d2 > max_d2:
                        continue
                    dist = math.sqrt(d2)
                    if (dx * fx + dz * fz) / dist < cos_half:
                        continue
                    if check_los and not self.is_visible_from(ex, ey, ez, px, py, pz, obj_height):
                        continue
                    score += cnt / (1.0 + (dist / 260.0) ** 2)
                    count += cnt
        return (score, count)

    @classmethod
    def load(
        cls,
        pr_dir: Path | None,
        map_name: str,
        gamemode: str | None = None,
        layer: int | None = None,
    ) -> MapScene | None:
        if pr_dir is None:
            return None
        szp = pr_dir / "levels" / map_name / "server.zip"
        if not szp.is_file():
            # Case-insensitive fallback for level folder
            lvls = pr_dir / "levels"
            if lvls.is_dir():
                for cand in lvls.iterdir():
                    if cand.name.lower() == map_name.lower() and (cand / "server.zip").is_file():
                        szp = cand / "server.zip"
                        break
        if not szp.is_file():
            return None

        with zipfile.ZipFile(szp, "r") as sz:
            names = {n.lower(): n for n in sz.namelist()}
            if "heightdata.con" not in names or "heightmapprimary.raw" not in names:
                return None
            hd = sz.read(names["heightdata.con"]).decode("latin1", errors="ignore")
            m_blk = re.search(
                r"heightmapcluster\.addHeightmap\s+Heightmap\s+0\s+0(.*?)"
                r"(?:heightmapcluster\.addHeightmap|heightmapcluster\.setSeaWaterLevel|$)",
                hd,
                re.S | re.I,
            )
            if not m_blk:
                return None
            blk = m_blk.group(1)
            msz = re.search(r"heightmap\.setSize\s+(\d+)\s+(\d+)", blk, re.I)
            msc = re.search(
                r"heightmap\.setScale\s+([0-9.eE+-]+)/([0-9.eE+-]+)/([0-9.eE+-]+)",
                blk,
                re.I,
            )
            mbt = re.search(r"heightmap\.setBitResolution\s+(\d+)", blk, re.I)
            mwl = re.search(r"heightmapcluster\.setSeaWaterLevel\s+([0-9.eE+-]+)", hd, re.I)
            if not msz or not msc:
                return None
            hm_w, hm_h = int(msz.group(1)), int(msz.group(2))
            sx, sy, sz_s = float(msc.group(1)), float(msc.group(2)), float(msc.group(3))
            bits = int(mbt.group(1)) if mbt else 16
            water_level = float(mwl.group(1)) if mwl else -1000.0
            raw = sz.read(names["heightmapprimary.raw"])
            n_samples = hm_w * hm_h
            bsize = 2 if bits == 16 else 1
            if len(raw) < n_samples * bsize:
                return None
            hm_vals = struct.unpack(f"<{n_samples}{'H' if bits == 16 else 'B'}", raw[: n_samples * bsize])

            # Discover which static con files are loaded by init.con (plus standard defaults)
            static_files: list[str] = []
            for base_fn in ("staticobjects.con", "fields.con", "staticobjects_overgrowth.con"):
                if base_fn in names:
                    static_files.append(base_fn)
            if "init.con" in names:
                init_txt = sz.read(names["init.con"]).decode("latin1", errors="ignore")
                for line in init_txt.splitlines():
                    ls = line.strip()
                    if ls.lower().startswith("run "):
                        toks = ls.split()
                        if len(toks) >= 2:
                            rel = toks[1].replace("\\", "/").lstrip("/").lower()
                            if rel in names and ("staticobjects" in rel or "fields" in rel) and rel not in static_files:
                                static_files.append(rel)

            tpl_paths: dict[str, str] = {}
            buildings: list[tuple[float, float, float]] = []
            props: list[tuple[float, float, float]] = []
            veg: list[tuple[float, float, float]] = []

            for fn in static_files:
                txt = sz.read(names[fn]).decode("latin1", errors="ignore")
                is_og_file = "overgrowth" in fn or "fields" in fn
                cur_tpl = ""
                for line in txt.splitlines():
                    ls = line.strip()
                    if not ls or ls.startswith("rem "):
                        continue
                    low = ls.lower()
                    if low.startswith("run "):
                        toks = ls.split()
                        if len(toks) >= 2:
                            rpath = toks[1].replace("\\", "/")
                            stem = Path(rpath).stem.lower()
                            tpl_paths[stem] = rpath
                    elif low.startswith("object.create "):
                        cur_tpl = ls.split(None, 1)[1].strip()
                    elif low.startswith("object.absoluteposition "):
                        parts = ls.split(None, 1)[1].strip().split("/")
                        if len(parts) == 3:
                            try:
                                pt = (float(parts[0]), float(parts[1]), float(parts[2]))
                            except ValueError:
                                continue
                            cat = "veg" if is_og_file else _classify_static_template(cur_tpl, tpl_paths.get(cur_tpl.lower(), ""))
                            if cat == "building":
                                buildings.append(pt)
                            elif cat == "veg":
                                veg.append(pt)
                            else:
                                props.append(pt)
                    elif low.startswith("object.absolutetransformation "):
                        mm = _RE_TRANS_POS.search(ls)
                        if mm:
                            try:
                                pt = (float(mm.group(1)), float(mm.group(2)), float(mm.group(3)))
                            except ValueError:
                                continue
                            cat = "veg" if is_og_file else _classify_static_template(cur_tpl, tpl_paths.get(cur_tpl.lower(), ""))
                            if cat == "building":
                                buildings.append(pt)
                            elif cat == "veg":
                                veg.append(pt)
                            else:
                                props.append(pt)

            # OvergrowthCollision.con (uses Object.absoluteTransformation)
            if "overgrowth/overgrowthcollision.con" in names:
                og_txt = sz.read(names["overgrowth/overgrowthcollision.con"]).decode("latin1", errors="ignore")
                for mm in _RE_TRANS_POS.finditer(og_txt):
                    try:
                        veg.append((float(mm.group(1)), float(mm.group(2)), float(mm.group(3))))
                    except ValueError:
                        pass

            # Optional gamemode ControlPoints / ObjectSpawners
            gpo_points: list[tuple[float, float, float]] = []
            if gamemode and layer:
                gpo_key = f"gamemodes/{gamemode.lower()}/{layer}/gameplayobjects.con"
                if gpo_key in names:
                    gpo_txt = sz.read(names[gpo_key]).decode("latin1", errors="ignore")
                    for line in gpo_txt.splitlines():
                        ls = line.strip()
                        if ls.lower().startswith("object.absoluteposition "):
                            parts = ls.split(None, 1)[1].strip().split("/")
                            if len(parts) == 3:
                                try:
                                    gpo_points.append((float(parts[0]), float(parts[1]), float(parts[2])))
                                except ValueError:
                                    pass

        return cls(
            map_name=map_name,
            hm_w=hm_w,
            hm_h=hm_h,
            sx=sx,
            sy=sy,
            sz=sz_s,
            hm_vals=hm_vals,
            water_level=water_level,
            buildings=buildings,
            props=props,
            veg=veg,
            gpo_points=gpo_points,
            source_path=str(szp),
        )


# ---------------------------------------------------------------------------
# BitStream reader matching OpenBF2 IO/BitStream.cpp
# ---------------------------------------------------------------------------

_COMP_VEC_TABLE = (32, 20, 16, 12)


class BitReader:
    __slots__ = ("data", "bitpos", "total")

    def __init__(self, data: bytes) -> None:
        self.data = data
        self.bitpos = 0
        self.total = len(data) * 8

    def read_bits(self, n: int) -> int:
        if n <= 0:
            return 0
        if self.bitpos + n > self.total:
            raise EOFError("BitStream underrun")
        val = 0
        bp = self.bitpos
        data = self.data
        for i in range(n):
            b = data[bp >> 3]
            if (b >> (bp & 7)) & 1:
                val |= 1 << i
            bp += 1
        self.bitpos = bp
        return val

    def skip_bits(self, n: int) -> None:
        if self.bitpos + n > self.total:
            raise EOFError("BitStream underrun")
        self.bitpos += n

    def read_float(self) -> float:
        u = self.read_bits(32)
        return struct.unpack("<f", struct.pack("<I", u))[0]

    def read_compressed_vec(self, ref: tuple[float, float, float] = (0.0, 0.0, 0.0), scale: float = 0.01) -> tuple[float, float, float]:
        sel = self.read_bits(2)
        if sel == 0:
            return (self.read_float(), self.read_float(), self.read_float())
        width = _COMP_VEC_TABLE[sel]
        coords = []
        for i in range(3):
            sign = self.read_bits(1)
            mag = self.read_bits(width - 1)
            q = float(-mag if sign else mag)
            coords.append(q * scale + ref[i])
        return (coords[0], coords[1], coords[2])


# ---------------------------------------------------------------------------
# GameEventManager decoder (OpenBF2 Game/Main/Game.cpp + GameEvents/*.cpp)
# ---------------------------------------------------------------------------

def _skip_player_actions(br: BitReader) -> bool:
    present = br.read_bits(1)
    if present != 1:
        return True
    # Server -> client demo packets should never contain client player actions.
    return False


def _decode_event(br: BitReader, ev_type: int) -> tuple[str, dict[str, Any]] | None:
    """Decode one BF2 GameEvent from BitReader. Returns (name, fields) or None on unknown."""
    if ev_type == 1:  # ChallengeEvent
        br.skip_bits(10 * 8)
        ln = br.read_bits(8)
        br.skip_bits(ln * 8)
        return ("Challenge", {})
    if ev_type == 2:  # ChallengeResponseEvent
        br.skip_bits(32 * 8 + 32 + 32 + 32)
        return ("ChallengeResponse", {})
    if ev_type == 3:  # ConnectionTypeEvent
        br.skip_bits(3)
        return ("ConnectionType", {})
    if ev_type == 4:  # DataBlockEvent
        is_new = br.read_bits(1)
        if not is_new:
            sz = br.read_bits(8)
            br.skip_bits(sz * 8)
        else:
            br.skip_bits(64)
        return ("DataBlock", {})
    if ev_type == 5:  # CreatePlayerEvent
        team = br.read_bits(3)
        br.skip_bits(4 + 1)
        pid = br.read_bits(8)
        nid = br.read_bits(16)
        br.skip_bits(16 + 1 + 256)
        return ("CreatePlayer", {"player_id": pid, "team": team, "net_id": nid})
    if ev_type == 6:  # CreateObjectEvent
        tid = br.read_bits(32)
        nid = br.read_bits(16)
        team = br.read_bits(2)
        exp = br.read_bits(1)
        pos: tuple[float, float, float] | None = None
        if exp:
            br.skip_bits(8)
        else:
            if br.read_bits(1):
                pos = (br.read_float(), br.read_float(), br.read_float())
            if br.read_bits(1):
                br.skip_bits(96)
        return ("CreateObject", {"tid": tid, "nid": nid, "team": team, "pos": pos})
    if ev_type == 7:  # DestroyObjectEvent
        nid = br.read_bits(16)
        return ("DestroyObject", {"nid": nid})
    if ev_type == 8:  # DestroyPlayerEvent
        pid = br.read_bits(8)
        return ("DestroyPlayer", {"player_id": pid})
    if ev_type == 9:  # EnterVehicleEvent
        pid = br.read_bits(8)
        nid = br.read_bits(16)
        br.skip_bits(1)
        return ("EnterVehicle", {"player_id": pid, "nid": nid})
    if ev_type == 10:  # ExitVehicleEvent
        pid = br.read_bits(8)
        br.skip_bits(1)
        return ("ExitVehicle", {"player_id": pid})
    if ev_type == 11:  # PostRemoteEvent
        cat = br.read_bits(4)
        eid = br.read_bits(32)
        br.skip_bits(32)
        cnt = br.read_bits(8)
        if cnt:
            br.skip_bits(cnt * 8)
        return ("PostRemote", {"cat": cat, "eid": eid, "bytes": cnt})
    if ev_type == 12:  # ChangePlayerNameEvent
        br.skip_bits(8 + 32 * 8)
        return ("ChangePlayerName", {})
    if ev_type == 13:  # HandleDropEvent
        pid = br.read_bits(8)
        kit_nid = br.read_bits(16)
        veh_nid = br.read_bits(16)
        pos = (br.read_float(), br.read_float(), br.read_float())
        return ("HandleDrop", {"player_id": pid, "kit_nid": kit_nid, "veh_nid": veh_nid, "pos": pos})
    if ev_type == 14:  # HandlePickupEvent
        pid = br.read_bits(8)
        kit_nid = br.read_bits(16)
        veh_nid = br.read_bits(16)
        return ("HandlePickup", {"player_id": pid, "kit_nid": kit_nid, "veh_nid": veh_nid})
    if ev_type == 15:  # StringBlockEvent
        is_new = br.read_bits(1)
        if not is_new:
            sz = br.read_bits(8)
            br.skip_bits(sz * 8)
        else:
            br.skip_bits(8)
        return ("StringBlock", {})
    if ev_type == 16:  # JoinSquadEvent
        br.skip_bits(24)
        return ("JoinSquad", {})
    if ev_type == 17:  # LeaveSquadEvent
        br.skip_bits(25)
        return ("LeaveSquad", {})
    if ev_type == 19:  # CommanderEvent
        br.skip_bits(4 + 8 + 1 + 15)
        return ("Commander", {})
    if ev_type == 20:  # RadioMessageEvent
        br.skip_bits(8 + 8 + 2 + 8 + 5 + 3)
        return ("RadioMessage", {})
    if ev_type == 21:  # KilledByEvent
        killer = br.read_bits(8)
        victim = br.read_bits(8)
        br.skip_bits(1 + 16)
        weapon_tid = br.read_bits(32)
        veh_tid = br.read_bits(32)
        br.skip_bits(8)
        pos = br.read_compressed_vec()
        return ("KilledBy", {
            "killer": killer,
            "victim": victim,
            "weapon_tid": weapon_tid,
            "veh_tid": veh_tid,
            "pos": pos,
        })
    if ev_type == 22:  # ChangeSquadNameEvent
        br.skip_bits(24)
        ln = br.read_bits(8)
        br.skip_bits(ln * 8)
        return ("ChangeSquadName", {})
    if ev_type == 23:  # SetPrivateSquadEvent
        br.skip_bits(25)
        return ("SetPrivateSquad", {})
    if ev_type == 24:  # IssueSquadOrderEvent
        br.skip_bits(24)
        has_target = br.read_bits(1)
        if has_target:
            br.skip_bits(16)
        # 3 points * 3 floats
        br.skip_bits(9 * 32)
        br.skip_bits(8 + 1)
        return ("IssueSquadOrder", {})
    if ev_type == 25:  # InviteEvent
        br.skip_bits(25)
        return ("Invite", {})
    if ev_type == 26:  # RankEvent
        # bitsToHold(2)=2, bitsToHold(32)=6, 32, 8
        br.skip_bits(2 + 6 + 32 + 8)
        return ("Rank", {})
    if ev_type == 27:  # SetAcceptOrderEvent
        br.skip_bits(8 + 8 + 1 + 8 + 8)
        return ("SetAcceptOrder", {})
    if ev_type == 28:  # SetSquadLeaderEvent (inherits JoinSquadEvent)
        br.skip_bits(24)
        return ("SetSquadLeader", {})
    if ev_type == 29:  # SpottedEvent
        br.skip_bits(16)
        target_nid = br.read_bits(16)
        x = br.read_float()
        z = br.read_float()
        team = br.read_bits(8)
        vtype = br.read_bits(32)
        br.skip_bits(32)
        return ("Spotted", {"target_nid": target_nid, "x": x, "z": z, "team": team, "vtype": vtype})
    if ev_type == 30:  # ArtilleryEvent
        atype = br.read_bits(2)
        team = br.read_bits(32)
        if atype == 0:  # RequestFire
            tx = br.read_float()
            tz = br.read_float()
            return ("Artillery", {"team": team, "x": tx, "z": tz})
        if atype == 1:  # DidFire
            br.skip_bits(16 + 32)
        return ("Artillery", {"team": team})
    if ev_type == 31:  # CreateKitEvent
        ktid = br.read_bits(32)
        nid = br.read_bits(16)
        pos = (br.read_float(), br.read_float(), br.read_float())
        br.skip_bits(4 + 4)
        return ("CreateKit", {"tid": ktid, "nid": nid, "pos": pos})
    if ev_type == 32:  # StickyProjectileEvent
        pnid = br.read_bits(16)
        tnid = br.read_bits(16)
        if tnid != 0:
            br.skip_bits(8 + 8)
        br.skip_bits(8)
        br.skip_bits(4 * 3 * 32)
        return ("StickyProjectile", {"nid": pnid, "target_nid": tnid})
    if ev_type == 34:  # AmbientEffectAreaEvent
        br.skip_bits(16 + 8 + 16)
        pos = (br.read_float(), br.read_float(), br.read_float())
        return ("AmbientEffectArea", {"pos": pos})
    if ev_type == 35:  # VoipOnOffEvent
        br.skip_bits(9)
        return ("VoipOnOff", {})
    if ev_type == 36:  # CommanderCamEvent
        br.skip_bits(96)
        return ("CommanderCam", {})
    if ev_type == 37:  # SupplyDropEvent
        br.skip_bits(32)
        x = br.read_float()
        z = br.read_float()
        return ("SupplyDrop", {"x": x, "z": z})
    if ev_type == 38:  # VoipPlayerMuteEvent
        br.skip_bits(1 + 8 + 8)
        return ("VoipPlayerMute", {})
    if ev_type == 39:  # VoteEvent
        br.skip_bits(9 * 8 + 32)
        return ("Vote", {})
    if ev_type == 40:  # ToggleFreeCameraEvent
        return ("ToggleFreeCamera", {})
    if ev_type == 41:  # MedalEvent
        br.skip_bits(32 + 8 + 4)
        return ("Medal", {})
    if ev_type == 42:  # UnlockEvent
        br.skip_bits(2 + 8 + 2 * 7 * 4)
        return ("Unlock", {})
    if ev_type == 43:  # MissileInitEvent
        pnid = br.read_bits(16)
        pid = br.read_bits(8)
        br.skip_bits(4 + 1)
        return ("MissileInit", {"nid": pnid, "player_id": pid})
    if ev_type == 45:  # UAVEvent
        br.skip_bits(32 + 32 + 8 + 1)
        return ("UAV", {})
    if ev_type == 46:  # ContentCheckEvent
        br.skip_bits(3 * 16 * 8)
        return ("ContentCheck", {})
    if ev_type == 47:  # TargetDirectionEvent
        br.skip_bits(16 + 8 + 6 * 32)
        return ("TargetDirection", {})
    if ev_type == 48:  # EndOfRoundEvent
        br.skip_bits(96)
        return ("EndOfRound", {})
    if ev_type == 49:  # PythonCommandEvent
        br.skip_bits(32 + 8)
        argc = br.read_bits(4)
        br.skip_bits(argc * 32)
        return ("PythonCommand", {})
    if ev_type == 50:  # RequestEvent
        br.skip_bits(8 + 8 + 3)
        return ("Request", {})
    if ev_type == 51:  # DropVehicleEvent
        br.skip_bits(32 + 32 + 8 + 1)
        return ("DropVehicle", {})
    if ev_type == 54:  # VoipSessionEvent
        br.skip_bits(16)
        return ("VoipSession", {})
    if ev_type == 55:  # KickBanEvent
        br.skip_bits(8 + 1 + 8)
        return ("KickBan", {})
    if ev_type == 56:  # BeginRoundEvent
        br.skip_bits(64)
        return ("BeginRound", {})
    if ev_type == 57:  # CreateSpawnGroupEvent
        br.skip_bits(8 + 4 + 1 + 1 + 1 + 8 + 8 + 16)
        return ("CreateSpawnGroup", {})
    if ev_type == 58:  # RemoveSpawnGroupEvent
        br.skip_bits(8 + 16)
        return ("RemoveSpawnGroup", {})
    if ev_type == 59:  # UpdateTriggerEvent
        br.skip_bits(32 + 16 + 6 * 32 + 16)
        return ("UpdateTrigger", {})
    if ev_type == 60:  # GrapplingHookContainerCreateEvent
        br.skip_bits(8 + 16 + 8 + 32 + 32)
        return ("GrappleContainerCreate", {})
    if ev_type == 61:  # GrapplingHookContainerUpdateEvent
        br.skip_bits(8 + 8 + 64)
        return ("GrappleContainerUpdate", {})
    if ev_type == 62:  # GrapplingHookContainerDetachEvent
        br.skip_bits(8 + 96)
        return ("GrappleContainerDetach", {})
    if ev_type == 63:  # GrapplingHookCreateEvent
        br.skip_bits(16 + 8 + 32 + 6 * 32)
        return ("GrappleCreate", {})
    if ev_type == 64:  # GrapplingHookUpdateEvent
        br.skip_bits(16 + 8)
        br.read_compressed_vec()
        br.read_compressed_vec()
        br.skip_bits(1)
        return ("GrappleUpdate", {})
    if ev_type == 65:  # PlayerTearGassedEvent
        br.skip_bits(8 + 96)
        return ("TearGassed", {})
    if ev_type == 66:  # SetNightVisionEvent
        br.skip_bits(9)
        return ("SetNightVision", {})
    if ev_type == 68:  # VerifyPlayerTeamEvent
        br.skip_bits(32)
        return ("VerifyPlayerTeam", {})
    if ev_type == 69:  # FixPlayerTeamEvent
        br.skip_bits(32)
        return ("FixPlayerTeam", {})
    return None


def _is_valid_pos(x: float, y: float, z: float, map_bound: float = 2500.0) -> bool:
    if not (math.isfinite(x) and math.isfinite(y) and math.isfinite(z)):
        return False
    if abs(x) < 1e-3 and abs(y) < 1e-3 and abs(z) < 1e-3:
        return False
    if abs(x) > map_bound or abs(z) > map_bound or y < -100.0 or y > 1500.0:
        return False
    return True


@dataclass
class CombatSample:
    tick: int
    kind: str  # death, spawn, destroy, missile, arty, spot, veh, kit
    x: float
    y: float
    z: float
    weight: float
    player_id: int = -1


@dataclass
class DynamicObjectSpan:
    create_tick: int
    destroy_tick: int  # very large sentinel if still alive at demo EOF
    x: float
    y: float
    z: float
    tid: int
    team: int


_TICK_INF = 1 << 30


def parse_demo_events(demo_path: Path, map_bound: float = 2500.0) -> dict[str, Any]:
    raw = zlib.decompress(demo_path.read_bytes())
    off = 0
    ver = struct.unpack_from("<I", raw, off)[0]
    off += 4
    strs: list[str] = []
    for _ in range(3):
        ln = struct.unpack_from("<I", raw, off)[0]
        off += 4
        strs.append(raw[off : off + ln].decode("latin1", errors="replace"))
        off += ln
    server_name, date_str, map_name = strs

    samples: list[CombatSample] = []
    dynamic_objects: list[DynamicObjectSpan] = []
    event_counts: Counter[str] = Counter()
    unknown_events: Counter[int] = Counter()
    nid_pos: dict[int, tuple[float, float, float]] = {}
    nid_dyn_idx: dict[int, int] = {}
    # player_id -> (tick, (x, y, z)) from true world-pos events (HandleDrop, MissileInit, EnterVehicle, HandlePickup)
    player_pos: dict[int, tuple[int, tuple[float, float, float]]] = {}
    global_deaths: list[int] = []

    min_tick: int | None = None
    max_tick: int | None = None
    total_packets = 0
    ge_packets = 0
    ge_ok_packets = 0

    while off + 8 <= len(raw):
        tick, sz = struct.unpack_from("<ii", raw, off)
        off += 8
        if tick == -2:
            continue
        if sz < 0 or off + sz > len(raw):
            break
        payload = raw[off : off + sz]
        off += sz
        total_packets += 1

        if tick >= 0:
            if min_tick is None or tick < min_tick:
                min_tick = tick
            if max_tick is None or tick > max_tick:
                max_tick = tick

        if sz == 0:
            continue

        br = BitReader(payload)
        try:
            if not _skip_player_actions(br):
                continue
            ge_present = br.read_bits(1)
            if not ge_present:
                continue
            ge_packets += 1
            count = br.read_bits(8)
            _block = br.read_bits(5)
            _unused = br.read_bits(1)
            ok = True
            for _ in range(count):
                ev_type = br.read_bits(7)
                res = _decode_event(br, ev_type)
                if res is None:
                    unknown_events[ev_type] += 1
                    ok = False
                    break
                name, fields = res
                event_counts[name] += 1

                if tick < 0:
                    continue

                if name == "CreateObject":
                    pos = fields["pos"]
                    nid = fields["nid"]
                    if pos is not None and _is_valid_pos(*pos, map_bound=map_bound):
                        # Close previous lifetime if BF2 recycled this net_id
                        prev_idx = nid_dyn_idx.get(nid)
                        if prev_idx is not None and dynamic_objects[prev_idx].destroy_tick == _TICK_INF:
                            dynamic_objects[prev_idx].destroy_tick = tick
                        nid_pos[nid] = pos
                        nid_dyn_idx[nid] = len(dynamic_objects)
                        dynamic_objects.append(
                            DynamicObjectSpan(
                                create_tick=tick,
                                destroy_tick=_TICK_INF,
                                x=pos[0],
                                y=pos[1],
                                z=pos[2],
                                tid=fields["tid"],
                                team=fields["team"],
                            )
                        )
                        samples.append(CombatSample(tick, "spawn", pos[0], pos[1], pos[2], 2.5))
                elif name == "DestroyObject":
                    nid = fields["nid"]
                    pos = nid_pos.pop(nid, None)
                    prev_idx = nid_dyn_idx.pop(nid, None)
                    if prev_idx is not None and dynamic_objects[prev_idx].destroy_tick == _TICK_INF:
                        dynamic_objects[prev_idx].destroy_tick = tick
                    if pos is not None:
                        samples.append(CombatSample(tick, "destroy", pos[0], pos[1], pos[2], 4.0))
                elif name == "DestroyPlayer":
                    player_pos.pop(fields["player_id"], None)
                elif name == "KilledBy":
                    # NOTE: KilledByEvent's compressed vector is lastHitDirection (impulse), NOT world XYZ!
                    global_deaths.append(tick)
                    vic = fields["victim"]
                    kil = fields["killer"]
                    for pid, w in ((vic, 12.0), (kil, 6.0)):
                        rec = player_pos.get(pid)
                        if rec is not None and (tick - rec[0]) <= 30 * 90:
                            px, py, pz = rec[1]
                            samples.append(CombatSample(tick, "death", px, py, pz, w, pid))
                            break
                    # Clear victim's stale pre-respawn position so a later death isn't misattributed
                    player_pos.pop(vic, None)
                elif name == "MissileInit":
                    pid = fields["player_id"]
                    pos = nid_pos.get(fields["nid"])
                    if pos is not None:
                        player_pos[pid] = (tick, pos)
                        samples.append(CombatSample(tick, "missile", pos[0], pos[1], pos[2], 6.0, pid))
                elif name == "Artillery" and "x" in fields:
                    x, z = fields["x"], fields["z"]
                    if _is_valid_pos(x, 0.0, z, map_bound=map_bound):
                        samples.append(CombatSample(tick, "arty", x, 0.0, z, 25.0))
                elif name == "Spotted":
                    x, z = fields["x"], fields["z"]
                    if _is_valid_pos(x, 0.0, z, map_bound=map_bound):
                        samples.append(CombatSample(tick, "spot", x, 0.0, z, 4.0))
                elif name == "EnterVehicle":
                    pid = fields["player_id"]
                    pos = nid_pos.get(fields["nid"])
                    if pos is not None:
                        player_pos[pid] = (tick, pos)
                        samples.append(CombatSample(tick, "veh", pos[0], pos[1], pos[2], 5.0, pid))
                elif name == "CreateKit":
                    pos = fields["pos"]
                    nid = fields["nid"]
                    if _is_valid_pos(*pos, map_bound=map_bound):
                        nid_pos[nid] = pos
                        samples.append(CombatSample(tick, "kit", pos[0], pos[1], pos[2], 5.0))
                elif name == "HandleDrop":
                    pid = fields["player_id"]
                    pos = fields["pos"]
                    if _is_valid_pos(*pos, map_bound=map_bound):
                        nid_pos[fields["kit_nid"]] = pos
                        player_pos[pid] = (tick, pos)
                        samples.append(CombatSample(tick, "kit", pos[0], pos[1], pos[2], 8.0, pid))
                elif name == "HandlePickup":
                    pid = fields["player_id"]
                    pos = nid_pos.get(fields["kit_nid"])
                    if pos is not None:
                        player_pos[pid] = (tick, pos)
                        samples.append(CombatSample(tick, "kit", pos[0], pos[1], pos[2], 3.0, pid))
            if ok:
                ge_ok_packets += 1
        except EOFError:
            pass

    return {
        "version": ver,
        "server_name": server_name,
        "date": date_str,
        "map_name": map_name,
        "min_tick": min_tick or 0,
        "max_tick": max_tick or 0,
        "total_packets": total_packets,
        "ge_packets": ge_packets,
        "ge_ok_packets": ge_ok_packets,
        "event_counts": dict(event_counts.most_common()),
        "unknown_events": dict(unknown_events.most_common()),
        "samples": samples,
        "dynamic_objects": dynamic_objects,
        "global_deaths": global_deaths,
    }


def _ground_filtered_y(
    samples: list[CombatSample],
    cx: float,
    cz: float,
    scene: MapScene | None,
    fallback_y: float = 30.0,
) -> float:
    """Compute robust ground-level Y for combat samples, rejecting airborne outliers."""
    if scene is not None:
        hm_y = scene.surface_y(cx, cz)
        # Filter out 2D wire events (arty/spot at y=0) and high-altitude aircraft (>30m AGL)
        ground_ys = sorted(
            s.y for s in samples
            if s.kind not in ("arty", "spot")
            and abs(s.y) > 0.05
            and (s.y - scene.surface_y(s.x, s.z)) <= 30.0
        )
        if ground_ys:
            med = ground_ys[len(ground_ys) // 2]
            # Stay anchored near terrain surface (allow elevated roofs/bridges up to +12m)
            return max(hm_y, min(med, hm_y + 12.0))
        return hm_y
    ys = sorted(s.y for s in samples if s.kind not in ("arty", "spot") and abs(s.y) > 0.05)
    return ys[len(ys) // 2] if ys else fallback_y


def _active_dynamic_objects_in_window(
    parsed: dict[str, Any],
    start_tick: int,
    end_tick: int,
    scene: MapScene | None = None,
) -> list[tuple[float, float, float]]:
    """
    Return (x, y, z) of player-created persistent dynamic objects (FOBs, emplacements,
    wrecks, crates, smoke, rallies) alive during [start_tick, end_tick].
    Excludes initial match-start burst (< 45s after min_tick) where main-base vehicles spawn
    and immediately drive away.
    """
    min_tick = int(parsed.get("min_tick", 0))
    init_cutoff = min_tick + 30 * 45
    dyn_objs: list[DynamicObjectSpan] = parsed.get("dynamic_objects", ())
    pts: list[tuple[float, float, float]] = []
    # Deduplicate near-identical coordinates (e.g. stacked crates/smoke bursts) on a 4m grid
    seen: set[tuple[int, int]] = set()
    for d in dyn_objs:
        if d.create_tick <= init_cutoff:
            continue
        if d.create_tick >= end_tick or d.destroy_tick < start_tick:
            continue
        if scene is not None and (d.y - scene.surface_y(d.x, d.z)) > 40.0:
            continue
        key = (int(round(d.x * 0.25)), int(round(d.z * 0.25)))
        if key in seen:
            continue
        seen.add(key)
        pts.append((d.x, d.y, d.z))
    return pts


def _scene_zone_multiplier(
    cx: float,
    cz: float,
    scene: MapScene | None,
    dyn_pts: list[tuple[float, float, float]],
) -> tuple[float, dict[str, int]]:
    """Gentle 1.0..1.35 richness multiplier favoring built-up/forested/fortified combat zones."""
    dyn_near = sum(1 for px, _, pz in dyn_pts if (px - cx) ** 2 + (pz - cz) ** 2 <= 220.0 ** 2)
    if scene is None:
        boost = 1.0 + 0.08 * (dyn_near / (dyn_near + 20.0))
        return (boost, {"buildings_200m": 0, "props_200m": 0, "veg_200m": 0, "dyn_live_220m": dyn_near})
    nb, np_, nv = scene.local_density_counts(cx, cz, radius=200.0)
    # Smooth saturating curves so dense urban or forest areas get up to +35% boost
    b_term = nb / (nb + 25.0)
    p_term = np_ / (np_ + 120.0)
    v_term = nv / (nv + 120.0)
    d_term = dyn_near / (dyn_near + 20.0)
    boost = 1.0 + 0.18 * b_term + 0.07 * p_term + 0.06 * v_term + 0.04 * d_term
    return (boost, {"buildings_200m": nb, "props_200m": np_, "veg_200m": nv, "dyn_live_220m": dyn_near})


def build_zone_for_window(
    parsed: dict[str, Any],
    start_tick: int,
    end_tick: int,
    cell_size: float = 100.0,
    scene: MapScene | None = None,
) -> dict[str, Any] | None:
    """Build a scored combat hot-zone dict for an exact [start_tick, end_tick) window."""
    tps = 30.0
    min_tick = int(parsed["min_tick"])
    samples: list[CombatSample] = parsed["samples"]
    win_samples = [s for s in samples if start_tick <= s.tick < end_tick]
    if not win_samples:
        return None

    dyn_pts = _active_dynamic_objects_in_window(parsed, start_tick, end_tick, scene=scene)

    cell_score: dict[tuple[int, int], float] = defaultdict(float)
    cell_kinds: dict[tuple[int, int], Counter[str]] = defaultdict(Counter)
    cell_players: dict[tuple[int, int], set[int]] = defaultdict(set)
    for s in win_samples:
        # Dampen high-altitude aircraft events so ground combined-arms battles take priority
        w = s.weight
        if scene is not None and s.kind not in ("arty", "spot"):
            if (s.y - scene.surface_y(s.x, s.z)) > 35.0:
                w *= 0.30
        cx = int(math.floor(s.x / cell_size))
        cz = int(math.floor(s.z / cell_size))
        cell_score[(cx, cz)] += w
        cell_kinds[(cx, cz)][s.kind] += 1
        if s.player_id >= 0:
            cell_players[(cx, cz)].add(s.player_id)

    best_score = -1.0
    best_cell = (0, 0)
    best_kinds: Counter[str] = Counter()
    best_players = 0
    best_scene_counts: dict[str, int] = {}
    for (cx, cz) in cell_score:
        sc = 0.0
        kc: Counter[str] = Counter()
        players: set[int] = set()
        for dx in (-1, 0, 1):
            for dz in (-1, 0, 1):
                nb = (cx + dx, cz + dz)
                if nb in cell_score:
                    mult = 1.0 if (dx == 0 and dz == 0) else 0.75
                    sc += cell_score[nb] * mult
                    kc.update(cell_kinds[nb])
                    players.update(cell_players[nb])
        n_pl = len(players)
        player_factor = math.log2(2.0 + n_pl)
        infantry_act = kc["death"] + kc["kit"]
        combat_fx = kc["spawn"] + kc["destroy"] + kc["missile"] + kc["arty"]
        diversity = 1.0
        if n_pl >= 8 and infantry_act >= 6 and combat_fx >= 20:
            diversity = 1.5
        elif n_pl >= 4 and infantry_act >= 3 and combat_fx >= 10:
            diversity = 1.2
        elif n_pl <= 2:
            diversity = 0.25
        cell_wx = (cx + 0.5) * cell_size
        cell_wz = (cz + 0.5) * cell_size
        scene_mult, sc_counts = _scene_zone_multiplier(cell_wx, cell_wz, scene, dyn_pts)
        total_sc = sc * player_factor * diversity * scene_mult
        if total_sc > best_score:
            best_score = total_sc
            best_cell = (cx, cz)
            best_kinds = kc
            best_players = n_pl
            best_scene_counts = sc_counts

    bx, bz = best_cell
    zone_samples = [
        s for s in win_samples
        if abs(int(math.floor(s.x / cell_size)) - bx) <= 1
        and abs(int(math.floor(s.z / cell_size)) - bz) <= 1
    ]
    if not zone_samples:
        return None
    w_sum = sum(s.weight for s in zone_samples)
    cx_w = sum(s.x * s.weight for s in zone_samples) / w_sum
    cz_w = sum(s.z * s.weight for s in zone_samples) / w_sum
    cy_med = _ground_filtered_y(zone_samples, cx_w, cz_w, scene)
    # Recompute exact nearby scene counts at final centroid
    _, best_scene_counts = _scene_zone_multiplier(cx_w, cz_w, scene, dyn_pts)

    t_start_sec = (start_tick - min_tick) / tps
    t_end_sec = (end_tick - min_tick) / tps
    return {
        "score": round(best_score, 1),
        "start_sec": round(t_start_sec, 1),
        "end_sec": round(t_end_sec, 1),
        "start_tick": int(start_tick),
        "end_tick": int(end_tick),
        "centroid": [round(cx_w, 1), round(cy_med, 1), round(cz_w, 1)],
        "cell": [bx, bz],
        "unique_players": best_players,
        "counts": dict(best_kinds),
        "scene_nearby": best_scene_counts,
        "zone_samples": zone_samples,
        "win_samples": win_samples,
        "dyn_live_points": dyn_pts,
    }


def find_hot_zones(
    parsed: dict[str, Any],
    window_sec: float = 105.0,
    step_sec: float = 10.0,
    cell_size: float = 100.0,
    min_start_sec: float = 120.0,
    top_k: int = 5,
    scene: MapScene | None = None,
) -> list[dict[str, Any]]:
    tps = 30.0
    min_tick = parsed["min_tick"]
    max_tick = parsed["max_tick"]
    samples: list[CombatSample] = parsed["samples"]

    # Bin samples into 5-second time buckets
    bin_sec = 5.0
    bin_ticks = int(round(bin_sec * tps))
    bins: dict[int, list[CombatSample]] = defaultdict(list)
    for s in samples:
        b = (s.tick - min_tick) // bin_ticks
        bins[b].append(s)

    total_sec = max(0.0, (max_tick - min_tick) / tps)
    eff_window_sec = min(window_sec, max(15.0, total_sec))
    win_bins = max(1, int(round(eff_window_sec / bin_sec)))
    step_bins = max(1, int(round(step_sec / bin_sec)))
    max_bin = max(0, int(math.floor(total_sec / bin_sec)) - win_bins)
    start_min_bin = min(int(math.floor(min_start_sec / bin_sec)), max_bin)

    candidates: list[dict[str, Any]] = []
    for b0 in range(start_min_bin, max_bin + 1, step_bins):
        t_start_sec = b0 * bin_sec
        t_start_tick = min_tick + int(round(t_start_sec * tps))
        t_end_tick = t_start_tick + int(round(eff_window_sec * tps))

        # Fast check if window has any samples at all
        has_any = False
        for b in range(b0, b0 + win_bins):
            if bins.get(b):
                has_any = True
                break
        if not has_any:
            continue

        z = build_zone_for_window(parsed, t_start_tick, t_end_tick, cell_size=cell_size, scene=scene)
        if z is not None:
            candidates.append(z)

    # Non-maximum suppression: pick top_k non-overlapping windows (at least 65% apart)
    candidates.sort(key=lambda c: c["score"], reverse=True)
    picked: list[dict[str, Any]] = []
    min_gap = eff_window_sec * 0.65
    for c in candidates:
        if all(abs(c["start_sec"] - p["start_sec"]) >= min_gap for p in picked):
            picked.append(c)
            if len(picked) >= top_k:
                break
    return picked


# ---------------------------------------------------------------------------
# Medium-height slow-pan + slow-turn .bf2cam generator (world-tick synced)
# ---------------------------------------------------------------------------

def _euler_deg_to_quat(yaw_deg: float, pitch_deg: float, roll_deg: float = 0.0) -> tuple[float, float, float, float]:
    hy = math.radians(yaw_deg) * 0.5
    hp = math.radians(pitch_deg) * 0.5
    hr = math.radians(roll_deg) * 0.5

    def qmul(a: tuple[float, float, float, float], b: tuple[float, float, float, float]) -> tuple[float, float, float, float]:
        ax, ay, az, aw = a
        bx, by, bz, bw = b
        return (
            aw * bx + ax * bw + ay * bz - az * by,
            aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw,
            aw * bw - ax * bx - ay * by - az * bz,
        )

    qy = (0.0, math.sin(hy), 0.0, math.cos(hy))
    qx = (math.sin(hp), 0.0, 0.0, math.cos(hp))
    qz = (0.0, 0.0, math.sin(hr), math.cos(hr))
    return qmul(qmul(qz, qx), qy)


def _look_at_yaw_pitch(eye: tuple[float, float, float], target: tuple[float, float, float]) -> tuple[float, float]:
    """Return (yaw_deg, pitch_deg) matching OpenBF2 row-major Quat::toMat (forward = +Z at yaw=0)."""
    dx = target[0] - eye[0]
    dy = target[1] - eye[1]
    dz = target[2] - eye[2]
    horiz = math.hypot(dx, dz)
    if horiz < 1e-4:
        return (0.0, -45.0)
    # In BF2 row-major Quat::toMat (v' = v * M, i.e. q^-1 * v * q) with q = qz * qx * qy:
    # forward = (-sin(yaw)*cos(pitch), +sin(pitch), +cos(yaw)*cos(pitch)) and right.y == 0.
    # Therefore yaw = atan2(-dx, dz) (not +dx) and positive pitch looks UP / negative looks DOWN.
    yaw_deg = math.degrees(math.atan2(-dx, dz))
    pitch_deg = math.degrees(math.atan2(dy, horiz))
    return (yaw_deg, pitch_deg)


_FRUSTUM_KIND_WEIGHT = {
    "veh": 4.5,
    "death": 3.5,
    "kit": 2.5,
    "arty": 2.5,
    "spawn": 1.5,
    "destroy": 1.5,
    "missile": 1.5,
    "spot": 1.0,
}


def _sliding_max(values: list[float], half_win: int) -> list[float]:
    """O(N) centered sliding-window maximum for anticipating terrain/building clearance."""
    n = len(values)
    if n == 0 or half_win <= 0:
        return list(values)
    out = [0.0] * n
    dq: deque[int] = deque()
    # Pre-load [0, min(n-1, half_win)]
    init_end = min(n - 1, half_win)
    for j in range(init_end + 1):
        v = values[j]
        while dq and values[dq[-1]] <= v:
            dq.pop()
        dq.append(j)
    for i in range(n):
        lo = i - half_win
        while dq and dq[0] < lo:
            dq.popleft()
        out[i] = values[dq[0]]
        nxt = i + half_win + 1
        if nxt < n:
            v = values[nxt]
            while dq and values[dq[-1]] <= v:
                dq.pop()
            dq.append(nxt)
    return out


def _box_smooth(values: list[float], half_win: int) -> list[float]:
    """O(N) centered box-filter smoothing with edge clamping."""
    n = len(values)
    if n <= 1 or half_win <= 0:
        return list(values)
    ps = [0.0] * (n + 1)
    acc = 0.0
    for i, v in enumerate(values):
        acc += v
        ps[i + 1] = acc
    out = [0.0] * n
    for i in range(n):
        lo = max(0, i - half_win)
        hi = min(n - 1, i + half_win)
        out[i] = (ps[hi + 1] - ps[lo]) / float(hi - lo + 1)
    return out


def _probe_eye_terrain_quality(
    ex: float,
    ez: float,
    tgt: tuple[float, float, float],
    desired_h: float,
    min_clr: float,
    scene: MapScene | None,
) -> tuple[float, float, float, float, bool]:
    """
    Compute terrain-safe eye Y and quality factors at one camera probe.
    Returns (eye_y, quality_mult, vista_openness, pitch_deg, los_blocked).
    """
    tx, ty, tz = tgt
    if scene is None:
        ey = ty + desired_h
        _, pitch = _look_at_yaw_pitch((ex, ey, ez), (tx, ty + 3.0, tz))
        return (ey, 1.0, 1.0, pitch, False)

    gt = max(ty, scene.surface_y(tx, tz))
    ge = scene.surface_y(ex, ez)
    ey = max(gt + desired_h, ge + min_clr)
    aim_y = gt + 3.0

    # Check nearby building clearance
    bldg_pen = 1.0
    roof = scene.nearby_building_roof(ex, ez, horiz_radius=14.0)
    if roof is not None and ey < roof + 2.0:
        ey = max(ey, roof + 2.0)
        bldg_pen = 0.85

    # In-bounds check
    bounds_pen = 1.0 if scene.in_bounds(ex, ez, margin=32.0) else 0.08

    # Line-of-sight eye -> aim (8 interior steps)
    los_blocked = False
    max_intrusion = 0.0
    for s in range(1, 9):
        t = s / 9.0
        rx = ex + (tx - ex) * t
        rz = ez + (tz - ez) * t
        ray_y = ey + (aim_y - ey) * t
        intr = scene.terrain_y(rx, rz) - (ray_y - 1.5)
        if intr > max_intrusion:
            max_intrusion = intr
    if max_intrusion > 0.0:
        los_blocked = True
        los_pen = max(0.12, 1.0 / (1.0 + max_intrusion * 0.35))
    else:
        los_pen = 1.0

    # Pitch comfort: prefer gentle downward viewing angle [-28, -5] deg so background skyline stays rich
    _, pitch = _look_at_yaw_pitch((ex, ey, ez), (tx, aim_y, tz))
    if pitch < -28.0:
        pitch_pen = max(0.35, 1.0 - (-28.0 - pitch) * 0.03)
    elif pitch > 2.0:
        pitch_pen = max(0.40, 1.0 - (pitch - 2.0) * 0.04)
    else:
        pitch_pen = 1.0

    # Vista depth openness beyond eye along horizontal forward direction
    dx = tx - ex
    dz = tz - ez
    hd = math.hypot(dx, dz)
    vista = 1.0
    if hd > 1e-3:
        fx = dx / hd
        fz = dz / hd
        worst_elev = -90.0
        for d_fwd, limit_deg in ((70.0, 12.0), (130.0, 14.0), (200.0, 16.0), (300.0, 18.0)):
            vx = ex + fx * d_fwd
            vz = ez + fz * d_fwd
            vy = scene.terrain_y(vx, vz)
            elev = math.degrees(math.atan2(vy - ey, d_fwd))
            excess = elev - limit_deg
            if excess > worst_elev:
                worst_elev = excess
        if worst_elev > 0.0:
            vista = max(0.30, 1.0 - worst_elev * 0.035)

    qual = bounds_pen * los_pen * pitch_pen * vista * bldg_pen
    return (ey, qual, vista, pitch, los_blocked)


def _pick_best_camera_orbit(
    sample_target_fn: Any,
    all_samples: list[CombatSample],
    start_tick: int,
    end_tick: int,
    radius: float,
    arc_deg: float,
    height_agl: float = 24.0,
    scene: MapScene | None = None,
    dyn_live_points: list[tuple[float, float, float]] | None = None,
    fov_half_deg: float = 42.0,
    max_dist: float = 580.0,
) -> tuple[float, float, float, dict[str, Any]]:
    """
    Search all 36 start azimuths (10-deg steps) x both sweep directions (+arc, -arc)
    to maximize a scale-normalized combination of:
      - time-coherent active combat events (vehicles, deaths, kits, arty, projectiles)
      - live persistent dynamic objects + gamemode objectives/spawners
      - static architectural density (buildings 3x + static props 1x)
      - overgrowth & static vegetation density
      - terrain visibility (LOS eye->aim, vista depth, pitch comfort, bounds, building clearance)
    Heavily weights the first 35% of the window (standard 30s timedemo) while covering the full orbit.
    Returns (best_start_az_deg, best_signed_arc_deg, best_score, breakdown_dict).
    """
    cos_half = math.cos(math.radians(fov_half_deg))
    min_clr = max(12.0, height_agl * 0.60)
    span_ticks = max(1, end_tick - start_tick)

    # Probe points: dense across the first 35% (30s timedemo core) + full coverage to 100%
    probe_specs = [
        (0.04, 2.0), (0.10, 2.2), (0.16, 2.2), (0.22, 2.2), (0.28, 2.0), (0.35, 1.8),
        (0.46, 1.0), (0.58, 1.0), (0.70, 1.0), (0.84, 1.0), (0.96, 0.9),
    ]
    probe_tgts = [sample_target_fn(u) for u, _ in probe_specs]
    probe_ticks = [start_tick + int(round(u * span_ticks)) for u, _ in probe_specs]
    w_time_sum = sum(wt for _, wt in probe_specs)

    combat_pts = [
        (s.x, s.y, s.z, s.tick, _FRUSTUM_KIND_WEIGHT.get(s.kind, 1.0))
        for s in all_samples
    ]
    dyn_pts: list[tuple[float, float, float, float]] = [
        (p[0], p[1], p[2], 1.0) for p in (dyn_live_points or ())
    ]
    if scene is not None and scene.gpo_points:
        for p in scene.gpo_points:
            dyn_pts.append((p[0], p[1], p[2], 1.5))

    max_d2 = max_dist * max_dist
    cand_rows: list[dict[str, Any]] = []

    for start_deg in range(0, 360, 10):
        for signed_arc in (arc_deg, -arc_deg):
            c_raw = 0.0
            d_raw = 0.0
            s_raw = 0.0
            v_raw = 0.0
            qual_sum = 0.0
            vista_sum = 0.0
            pitch_sum = 0.0
            bldg_cnt_sum = 0.0
            prop_cnt_sum = 0.0
            veg_cnt_sum = 0.0
            dyn_cnt_sum = 0.0
            los_blk = 0

            for (u, wt), tgt, tick_u in zip(probe_specs, probe_tgts, probe_ticks):
                az = math.radians(start_deg + signed_arc * u)
                r = radius * (1.0 + 0.12 * math.sin(u * math.pi))
                h = height_agl + 3.0 * math.sin(u * math.pi * 2.0)
                ex = tgt[0] + math.sin(az) * r
                ez = tgt[2] + math.cos(az) * r
                fx = -math.sin(az)
                fz = -math.cos(az)

                ey, qual, vista, pitch, blocked = _probe_eye_terrain_quality(
                    ex, ez, tgt, h, min_clr, scene
                )
                if blocked:
                    los_blk += 1
                qual_sum += qual * wt
                vista_sum += vista * wt
                pitch_sum += pitch * wt

                # 1. Time-coherent combat events in frustum
                c_probe = 0.0
                for px, py, pz, ptick, pw in combat_pts:
                    dx = px - ex
                    dz = pz - ez
                    d2 = dx * dx + dz * dz
                    if d2 < 25.0 or d2 > max_d2:
                        continue
                    dist = math.sqrt(d2)
                    if (dx * fx + dz * fz) / dist < cos_half:
                        continue
                    if scene is not None and not scene.is_visible_from(ex, ey, ez, px, py, pz, 4.0):
                        continue
                    dt_ticks = abs(ptick - tick_u)
                    time_boost = 2.5 if dt_ticks <= 450 else (1.3 if dt_ticks <= 900 else 0.55)
                    c_probe += (pw * time_boost) / (1.0 + (dist / 250.0) ** 2)
                c_raw += c_probe * wt

                # 2. Live persistent dynamic objects + gamemode objectives in frustum
                d_probe = 0.0
                d_cnt = 0
                for px, py, pz, dw in dyn_pts:
                    dx = px - ex
                    dz = pz - ez
                    d2 = dx * dx + dz * dz
                    if d2 < 100.0 or d2 > max_d2:
                        continue
                    dist = math.sqrt(d2)
                    if (dx * fx + dz * fz) / dist < cos_half:
                        continue
                    if scene is not None and not scene.is_visible_from(ex, ey, ez, px, py, pz, 4.0):
                        continue
                    d_probe += dw / (1.0 + (dist / 260.0) ** 2)
                    d_cnt += 1
                d_raw += d_probe * wt
                dyn_cnt_sum += d_cnt * wt

                # 3 & 4. Map static buildings, static props, and overgrowth/veg in frustum
                if scene is not None:
                    b_sc, b_cnt = scene.query_grid_frustum(
                        scene.bldg_clusters, ex, ey, ez, fx, fz, cos_half, max_dist, obj_height=10.0
                    )
                    p_sc, p_cnt = scene.query_grid_frustum(
                        scene.prop_clusters, ex, ey, ez, fx, fz, cos_half, min(420.0, max_dist), obj_height=4.0
                    )
                    v_sc, v_cnt = scene.query_grid_frustum(
                        scene.veg_clusters, ex, ey, ez, fx, fz, cos_half, min(480.0, max_dist), obj_height=8.0
                    )
                    s_raw += (3.0 * b_sc + 1.0 * p_sc) * wt
                    v_raw += v_sc * wt
                    bldg_cnt_sum += b_cnt * wt
                    prop_cnt_sum += p_cnt * wt
                    veg_cnt_sum += v_cnt * wt

            cand_rows.append({
                "start_deg": float(start_deg),
                "signed_arc": float(signed_arc),
                "c_raw": c_raw / w_time_sum,
                "d_raw": d_raw / w_time_sum,
                "s_raw": s_raw / w_time_sum,
                "v_raw": v_raw / w_time_sum,
                "qual": qual_sum / w_time_sum,
                "vista": vista_sum / w_time_sum,
                "pitch": pitch_sum / w_time_sum,
                "bldg_avg": bldg_cnt_sum / w_time_sum,
                "prop_avg": prop_cnt_sum / w_time_sum,
                "veg_avg": veg_cnt_sum / w_time_sum,
                "dyn_avg": dyn_cnt_sum / w_time_sum,
                "los_blk": los_blk,
            })

    # Scale-normalize each richness channel across the 72 candidate orbits
    max_c = max((r["c_raw"] for r in cand_rows), default=0.0)
    max_d = max((r["d_raw"] for r in cand_rows), default=0.0)
    max_s = max((r["s_raw"] for r in cand_rows), default=0.0)
    max_v = max((r["v_raw"] for r in cand_rows), default=0.0)

    # Channel confidence decays smoothly to 0 when a map/window genuinely lacks that feature
    w_c = 0.42 * (max_c / (max_c + 10.0)) if max_c > 0 else 0.0
    w_d = 0.13 * (max_d / (max_d + 4.0)) if max_d > 0 else 0.0
    w_s = 0.30 * (max_s / (max_s + 12.0)) if (scene is not None and max_s > 0) else 0.0
    w_v = 0.15 * (max_v / (max_v + 15.0)) if (scene is not None and max_v > 0) else 0.0
    w_tot = w_c + w_d + w_s + w_v
    if w_tot <= 1e-6:
        w_c, w_tot = 1.0, 1.0

    best_row = cand_rows[0]
    best_final = -1.0
    for r in cand_rows:
        cn = (r["c_raw"] / max_c) if max_c > 0 else 0.0
        dn = (r["d_raw"] / max_d) if max_d > 0 else 0.0
        sn = (r["s_raw"] / max_s) if max_s > 0 else 0.0
        vn = (r["v_raw"] / max_v) if max_v > 0 else 0.0
        richness = (w_c * cn + w_d * dn + w_s * sn + w_v * vn) / w_tot
        # Blend richness with terrain/sightline quality (never pick a clipped/cliff-blocked view)
        final_sc = (0.15 + 0.85 * richness) * r["qual"]
        if final_sc > best_final:
            best_final = final_sc
            best_row = r

    breakdown = {
        "combined_score": round(best_final * 100.0, 2),
        "combat_raw": round(best_row["c_raw"], 1),
        "dynamic_raw": round(best_row["d_raw"], 1),
        "static_raw": round(best_row["s_raw"], 1),
        "veg_raw": round(best_row["v_raw"], 1),
        "terrain_quality": round(best_row["qual"], 3),
        "vista_openness": round(best_row["vista"], 3),
        "avg_pitch_deg": round(best_row["pitch"], 1),
        "avg_buildings_in_view": round(best_row["bldg_avg"], 1),
        "avg_props_in_view": round(best_row["prop_avg"], 1),
        "avg_veg_in_view": round(best_row["veg_avg"], 1),
        "avg_dyn_in_view": round(best_row["dyn_avg"], 1),
        "los_blocked_probes": int(best_row["los_blk"]),
    }
    return (best_row["start_deg"], best_row["signed_arc"], round(best_row["c_raw"], 1), breakdown)


def _pick_best_combat_azimuth(
    sample_target_fn: Any,
    all_samples: list[CombatSample],
    radius: float,
    arc_deg: float,
    fov_half_deg: float = 42.0,
    max_dist: float = 650.0,
) -> tuple[float, float, float]:
    """Backwards-compatible wrapper around _pick_best_camera_orbit."""
    t0 = min((s.tick for s in all_samples), default=0)
    t1 = max((s.tick for s in all_samples), default=t0 + 3000)
    az, arc, sc, _ = _pick_best_camera_orbit(
        sample_target_fn,
        all_samples,
        start_tick=t0,
        end_tick=max(t0 + 1, t1),
        radius=radius,
        arc_deg=arc_deg,
        fov_half_deg=fov_half_deg,
        max_dist=max_dist,
    )
    return (az, arc, sc)


def generate_battle_cam(
    zone: dict[str, Any],
    out_cam: Path,
    height_agl: float = 24.0,
    radius: float = 75.0,
    arc_deg: float = 80.0,
    start_azimuth_deg: float | None = None,
    pre_roll_sec: float = 5.0,
    scene: MapScene | None = None,
) -> dict[str, Any]:
    """
    Generate a terrain-safe, medium-height slow-pan + slow-turn .bf2cam track synced to exact world ticks.
    Smoothly tracks the 15s-binned combat centroid while honoring terrain clearance, LOS over ridges,
    and building rooftop clearance.
    """
    tps = 30
    start_tick = int(zone["start_tick"])
    end_tick = int(zone["end_tick"])
    cam_start_tick = max(0, start_tick - int(round(pre_roll_sec * tps)))
    total_ticks = max(1, end_tick - cam_start_tick)
    win_ticks = max(1, end_tick - start_tick)
    base_cx, base_cy, base_cz = zone["centroid"]

    # Build 15s-binned smoothed centroid targets inside [start_tick, end_tick]
    zone_samples: list[CombatSample] = zone["zone_samples"]
    sub_ticks = 15 * tps
    n_sub = max(1, (end_tick - start_tick + sub_ticks - 1) // sub_ticks)
    sub_targets: list[tuple[float, float, float]] = []
    for i in range(n_sub):
        t0 = start_tick + i * sub_ticks
        t1 = t0 + sub_ticks
        sub = [s for s in zone_samples if t0 <= s.tick < t1]
        if sub:
            ws = sum(s.weight for s in sub)
            tx = sum(s.x * s.weight for s in sub) / ws
            tz = sum(s.z * s.weight for s in sub) / ws
            # Clamp drift to <= 80m from window centroid for smooth cinematic motion
            dx, dz = tx - base_cx, tz - base_cz
            dist = math.hypot(dx, dz)
            if dist > 80.0:
                tx = base_cx + dx * (80.0 / dist)
                tz = base_cz + dz * (80.0 / dist)
            ty = _ground_filtered_y(sub, tx, tz, scene, fallback_y=base_cy)
            sub_targets.append((tx, ty, tz))
        else:
            ty = scene.surface_y(base_cx, base_cz) if scene is not None else base_cy
            sub_targets.append((base_cx, max(base_cy, ty), base_cz))

    # 3-tap moving average over sub_targets for silky look-at drift
    smoothed: list[tuple[float, float, float]] = []
    for i in range(len(sub_targets)):
        lo = max(0, i - 1)
        hi = min(len(sub_targets), i + 2)
        chunk = sub_targets[lo:hi]
        sx_ = sum(p[0] for p in chunk) / len(chunk)
        sy_ = sum(p[1] for p in chunk) / len(chunk)
        sz_ = sum(p[2] for p in chunk) / len(chunk)
        if scene is not None:
            sy_ = max(sy_, scene.surface_y(sx_, sz_))
        smoothed.append((sx_, sy_, sz_))

    def sample_target(u_win: float) -> tuple[float, float, float]:
        if len(smoothed) == 1:
            return smoothed[0]
        f = max(0.0, min(1.0, u_win)) * (len(smoothed) - 1)
        idx = int(math.floor(f))
        nxt = min(len(smoothed) - 1, idx + 1)
        frac = f - idx
        frac = frac * frac * (3.0 - 2.0 * frac)
        p0, p1 = smoothed[idx], smoothed[nxt]
        tx = p0[0] + (p1[0] - p0[0]) * frac
        ty = p0[1] + (p1[1] - p0[1]) * frac
        tz = p0[2] + (p1[2] - p0[2]) * frac
        if scene is not None:
            ty = max(ty, scene.surface_y(tx, tz))
        return (tx, ty, tz)

    frustum_score = 0.0
    frustum_breakdown: dict[str, Any] = {}
    signed_arc_deg = float(arc_deg)
    all_samples = zone.get("win_samples") or zone_samples
    dyn_live_points = zone.get("dyn_live_points") or []
    if start_azimuth_deg is None:
        start_azimuth_deg, signed_arc_deg, frustum_score, frustum_breakdown = _pick_best_camera_orbit(
            sample_target,
            all_samples,
            start_tick=start_tick,
            end_tick=end_tick,
            radius=radius,
            arc_deg=arc_deg,
            height_agl=height_agl,
            scene=scene,
            dyn_live_points=dyn_live_points,
        )

    # First pass: compute XZ orbit, aim, and terrain/LOS/building-safe raw eye_y for every tick
    min_clr = max(12.0, height_agl * 0.60)
    n_frames = total_ticks + 1
    eyes_xz: list[tuple[float, float]] = []
    aims: list[tuple[float, float, float]] = []
    raw_ey: list[float] = []
    hard_floor_ey: list[float] = []

    for dt in range(n_frames):
        tick = cam_start_tick + dt
        u_cam = dt / float(total_ticks)
        # Align target drift to [start_tick, end_tick] (holds cleanly during pre-roll)
        u_win = max(0.0, min(1.0, (tick - start_tick) / float(win_ticks)))

        az = math.radians(start_azimuth_deg + signed_arc_deg * u_cam)
        r = radius * (1.0 + 0.12 * math.sin(u_cam * math.pi))
        h = height_agl + 3.0 * math.sin(u_cam * math.pi * 2.0)

        tgt = sample_target(u_win)
        ex = tgt[0] + math.sin(az) * r
        ez = tgt[2] + math.cos(az) * r
        aim_y = tgt[1] + 3.0
        desired_ey = tgt[1] + h

        if scene is not None:
            ge = scene.surface_y(ex, ez)
            terrain_floor = ge + min_clr
            # Ensure eye->aim sightline clears any intervening hill crest by >= 3m
            los_floor = desired_ey
            for s in range(1, 8):
                t = s / 8.0
                rx = ex + (tgt[0] - ex) * t
                rz = ez + (tgt[2] - ez) * t
                ty_mid = scene.terrain_y(rx, rz)
                req_ey = (ty_mid + 3.0 - aim_y * t) / (1.0 - t)
                if req_ey > los_floor:
                    los_floor = req_ey
            los_floor = min(los_floor, tgt[1] + height_agl + 45.0)
            bldg_roof = scene.nearby_building_roof(ex, ez, horiz_radius=14.0)
            bldg_floor = (bldg_roof + 2.0) if bldg_roof is not None else -1e9
            req_y = max(desired_ey, terrain_floor, los_floor, bldg_floor)
            hard_y = max(ge + 8.0, (bldg_roof + 1.0) if bldg_roof is not None else -1e9)
        else:
            req_y = desired_ey
            hard_y = desired_ey

        eyes_xz.append((ex, ez))
        aims.append((tgt[0], aim_y, tgt[2]))
        raw_ey.append(req_y)
        hard_floor_ey.append(hard_y)

    # Smooth altitude envelope: sliding max (±1.0s) -> 2x box smooth (±2.0s) -> hard safety floor
    if scene is not None:
        env_ey = _sliding_max(raw_ey, half_win=tps)
        sm_ey = _box_smooth(_box_smooth(env_ey, half_win=tps * 2), half_win=tps * 2)
        final_ey = [max(s, hf) for s, hf in zip(sm_ey, hard_floor_ey)]
    else:
        final_ey = raw_ey

    buf = bytearray()
    MODE_FREE = 0
    min_terrain_clr = 999.0
    los_blocked_ticks = 0
    pitches: list[float] = []
    for dt in range(n_frames):
        tick = cam_start_tick + dt
        ex, ez = eyes_xz[dt]
        ey = final_ey[dt]
        aim = aims[dt]

        if scene is not None:
            clr = ey - scene.surface_y(ex, ez)
            if clr < min_terrain_clr:
                min_terrain_clr = clr
            if dt % 30 == 0:
                for s in range(1, 8):
                    t = s / 8.0
                    rx = ex + (aim[0] - ex) * t
                    ry = ey + (aim[1] - ey) * t
                    rz = ez + (aim[2] - ez) * t
                    if scene.terrain_y(rx, rz) > ry - 1.0:
                        los_blocked_ticks += 1
                        break

        yaw, pitch = _look_at_yaw_pitch((ex, ey, ez), aim)
        pitch = max(-42.0, min(5.0, pitch))
        pitches.append(pitch)
        q = _euler_deg_to_quat(yaw, pitch, 0.0)
        buf += struct.pack(
            "<Ii4f3f",
            tick, MODE_FREE,
            q[0], q[1], q[2], q[3],
            ex, ey, ez,
        )

    out_cam.parent.mkdir(parents=True, exist_ok=True)
    compressed = zlib.compress(bytes(buf), level=6)
    out_cam.write_bytes(compressed)
    out_meta: dict[str, Any] = {
        "cam_path": _to_repo_rel(out_cam),
        "cam_start_tick": cam_start_tick,
        "cam_end_tick": end_tick,
        "samples": n_frames,
        "duration_sec": round(total_ticks / float(tps), 2),
        "height_agl": height_agl,
        "radius": radius,
        "start_azimuth_deg": start_azimuth_deg,
        "arc_deg": signed_arc_deg,
        "frustum_combat_score": frustum_score,
        "avg_pitch_deg": round(sum(pitches) / max(1, len(pitches)), 1),
        "smoothed_targets": [[round(p[0], 1), round(p[1], 1), round(p[2], 1)] for p in smoothed],
    }
    if frustum_breakdown:
        out_meta["frustum_breakdown"] = frustum_breakdown
    if scene is not None:
        out_meta["min_terrain_clearance_m"] = round(min_terrain_clr, 1)
        out_meta["los_blocked_sec"] = los_blocked_ticks
    return out_meta


def truncate_demo_tail(demo_path: Path, out_demo: Path, end_tick: int, pad_sec: float = 5.0) -> dict[str, Any]:
    """Copy .bf2demo up to end_tick + pad_sec (preserving all init/state packets) and append EOF."""
    raw = zlib.decompress(demo_path.read_bytes())
    off = 4
    for _ in range(3):
        ln = struct.unpack_from("<I", raw, off)[0]
        off += 4 + ln
    cutoff_tick = end_tick + int(round(pad_sec * 30.0))
    out = bytearray(raw[:off])
    kept = 0
    last_tick = 0
    while off + 8 <= len(raw):
        tick, sz = struct.unpack_from("<ii", raw, off)
        off += 8
        if tick == -2:
            out += struct.pack("<ii", tick, sz)
            continue
        if sz < 0 or off + sz > len(raw):
            break
        payload = raw[off : off + sz]
        off += sz
        if tick >= 0 and tick > cutoff_tick:
            break
        out += struct.pack("<ii", tick, sz)
        if sz > 0:
            out += payload
        kept += 1
        if tick >= 0:
            last_tick = tick
    # Append valid BF2 end-of-stream empty packet
    out += struct.pack("<ii", last_tick + 1, 0)
    out_demo.parent.mkdir(parents=True, exist_ok=True)
    comp = zlib.compress(bytes(out), level=6)
    out_demo.write_bytes(comp)
    return {
        "demo_path": _to_repo_rel(out_demo),
        "kept_frames": kept,
        "cutoff_tick": cutoff_tick,
        "compressed_mb": round(len(comp) / 1e6, 2),
    }


def _parse_layer_suffix(stem: str) -> tuple[str, str | None, int | None]:
    m = re.search(r"_(gpm_[a-z0-9]+)_(\d+)$", stem, re.I)
    if not m:
        return ("", None, None)
    gm = m.group(1).lower()
    layer = int(m.group(2))
    return (f"_{gm}_{layer}", gm, layer)


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze PR:BF2 .bf2demo files for peak battle hot zones & timings")
    ap.add_argument("demos", nargs="+", help="Path(s) to .bf2demo file(s)")
    ap.add_argument("--pr-dir", default=None, help="Read-only PR:BF2 mods/pr dir for terrain/static/overgrowth scene awareness")
    ap.add_argument("--no-map", action="store_true", help="Disable map server.zip terrain/static/overgrowth loading")
    ap.add_argument("--window", type=float, default=105.0, help="Hot window duration in seconds (default 105 = 1.75 min)")
    ap.add_argument("--step", type=float, default=10.0, help="Sliding window step in seconds (default 10)")
    ap.add_argument("--min-start-sec", type=float, default=120.0, help="Skip first N seconds of match (default 120)")
    ap.add_argument("--top", type=int, default=5, help="Number of top non-overlapping hot zones to report")
    ap.add_argument("--height-agl", type=float, default=24.0, help="Camera height above combat centroid (default 24m)")
    ap.add_argument("--radius", type=float, default=75.0, help="Camera orbit radius around centroid (default 75m)")
    ap.add_argument("--arc-deg", type=float, default=80.0, help="Slow turn arc in degrees over window (default 80)")
    ap.add_argument("--start-azimuth", type=float, default=None, help="Optional fixed start azimuth in degrees (eye bearing from target)")
    ap.add_argument("--pre-roll", type=float, default=5.0, help="Seconds of pre-roll before peak window (default 5)")
    ap.add_argument("--emit-dir", default=None, help="If set, emit hot-zone .bf2cam, truncated .bf2demo, and JSON metadata here")
    ap.add_argument("--cam-only", action="store_true", help="Only regenerate .bf2cam & metadata if truncated .bf2demo already exists")
    ap.add_argument("--keep-window", action="store_true", help="With --cam-only, preserve existing *_hotzone.json tick window while re-optimizing camera")
    ap.add_argument("--pick", type=int, default=0, help="Which ranked hot zone (0-based) to emit (default 0 = hottest)")
    ap.add_argument("--json", action="store_true", help="Print JSON summary")
    args = ap.parse_args()

    pr_dir: Path | None = None
    if not args.no_map:
        pr_dir = Path(args.pr_dir).expanduser() if args.pr_dir else _detect_default_pr_dir()

    scene_cache: dict[tuple[str, str | None, int | None], MapScene | None] = {}
    all_reports: list[dict[str, Any]] = []
    for d in args.demos:
        demo_path = Path(d).expanduser().resolve()
        if not demo_path.is_file():
            print(f"[analyze_demo] ERROR: not found: {demo_path}", file=sys.stderr)
            return 1
        parsed = parse_demo_events(demo_path)
        layer_suf, gamemode, layer = _parse_layer_suffix(demo_path.stem)
        base_name = f"{parsed['map_name']}_battle{layer_suf}"

        scene_key = (parsed["map_name"].lower(), gamemode, layer)
        if scene_key not in scene_cache:
            scene_cache[scene_key] = MapScene.load(pr_dir, parsed["map_name"], gamemode=gamemode, layer=layer)
        scene = scene_cache[scene_key]

        existing_meta: dict[str, Any] | None = None
        emit_dir = Path(args.emit_dir).expanduser().resolve() if args.emit_dir else None
        if emit_dir is not None:
            meta_path = emit_dir / f"{base_name}_hotzone.json"
            if meta_path.is_file():
                try:
                    existing_meta = json.loads(meta_path.read_text(encoding="utf-8"))
                except Exception:
                    existing_meta = None

        zones: list[dict[str, Any]]
        chosen_zone: dict[str, Any] | None = None
        chosen_rank = args.pick
        if args.keep_window and existing_meta and "cam" in existing_meta:
            ex_cam = existing_meta["cam"]
            ex_start = int(ex_cam["cam_start_tick"]) + int(round(args.pre_roll * 30))
            ex_end = int(ex_cam["cam_end_tick"])
            z_keep = build_zone_for_window(parsed, ex_start, ex_end, scene=scene)
            zones = [z_keep] if z_keep is not None else []
            chosen_zone = z_keep
            chosen_rank = int(existing_meta.get("zone_rank", 0))
        else:
            zones = find_hot_zones(
                parsed,
                window_sec=args.window,
                step_sec=args.step,
                min_start_sec=args.min_start_sec,
                top_k=args.top,
                scene=scene,
            )
            if zones:
                chosen_rank = min(args.pick, len(zones) - 1)
                chosen_zone = zones[chosen_rank]

        ge_pct = (100.0 * parsed["ge_ok_packets"] / parsed["ge_packets"]) if parsed["ge_packets"] else 0.0
        dur_sec = (parsed["max_tick"] - parsed["min_tick"]) / 30.0

        emitted: dict[str, Any] | None = None
        if emit_dir is not None and chosen_zone is not None:
            cam_info = generate_battle_cam(
                chosen_zone,
                emit_dir / f"{base_name}.bf2cam",
                height_agl=args.height_agl,
                radius=args.radius,
                arc_deg=args.arc_deg,
                start_azimuth_deg=args.start_azimuth,
                pre_roll_sec=args.pre_roll,
                scene=scene,
            )
            demo_out = emit_dir / f"{base_name}.bf2demo"
            if args.cam_only and demo_out.is_file():
                prev_demo = (existing_meta or {}).get("demo", {})
                kept_frames = int(prev_demo.get("kept_frames", 0))
                if kept_frames <= 0 and demo_path == demo_out.resolve():
                    kept_frames = int(parsed["total_packets"])
                cutoff_tick = int(prev_demo.get("cutoff_tick", chosen_zone["end_tick"] + 150))
                demo_info = {
                    "demo_path": _to_repo_rel(demo_out),
                    "kept_frames": kept_frames,
                    "cutoff_tick": cutoff_tick,
                    "compressed_mb": round(demo_out.stat().st_size / 1e6, 2),
                }
            else:
                demo_info = truncate_demo_tail(demo_path, demo_out, chosen_zone["end_tick"])
            skip_ticks = max(0, cam_info["cam_start_tick"] - parsed["min_tick"])
            emitted = {
                "base_name": base_name,
                "cam": cam_info,
                "demo": demo_info,
                "demo_start_tick": parsed["min_tick"],
                "skip_ticks_to_cam": skip_ticks,
                "zone_rank": chosen_rank,
                "zone_score": chosen_zone["score"],
                "zone_counts": chosen_zone["counts"],
                "zone_centroid": chosen_zone["centroid"],
            }
            if chosen_zone.get("scene_nearby"):
                emitted["zone_scene_nearby"] = chosen_zone["scene_nearby"]
            meta_path = emit_dir / f"{base_name}_hotzone.json"
            meta_path.write_text(json.dumps(emitted, indent=2) + "\n", encoding="utf-8")

        report = {
            "file": demo_path.name,
            "map": parsed["map_name"],
            "scene_loaded": scene is not None,
            "scene_totals": (
                {
                    "buildings": len(scene.buildings),
                    "props": len(scene.props),
                    "veg": len(scene.veg),
                    "gpo": len(scene.gpo_points),
                }
                if scene is not None
                else None
            ),
            "duration_sec": round(dur_sec, 1),
            "min_tick": parsed["min_tick"],
            "max_tick": parsed["max_tick"],
            "ge_decode_pct": round(ge_pct, 2),
            "unknown_events": parsed["unknown_events"],
            "top_events": dict(list(parsed["event_counts"].items())[:10]),
            "zones": [
                {k: v for k, v in z.items() if k not in ("zone_samples", "win_samples", "dyn_live_points")}
                for z in zones
            ],
            "emitted": emitted,
        }
        all_reports.append(report)

        if not args.json:
            print("=" * 84)
            scene_tag = (
                f"scene: {len(scene.buildings)} bldg, {len(scene.props)} prop, {len(scene.veg)} veg, {len(scene.gpo_points)} gpo"
                if scene is not None
                else "scene: none"
            )
            print(f"Map: {parsed['map_name']}  ({demo_path.name})  [{scene_tag}]")
            print(f"  Duration: {dur_sec/60:.1f} min ({parsed['min_tick']}..{parsed['max_tick']}) | "
                  f"GameEvent decode: {parsed['ge_ok_packets']:,}/{parsed['ge_packets']:,} ({ge_pct:.2f}%)")
            if parsed["unknown_events"]:
                print(f"  Unknown event IDs: {parsed['unknown_events']}")
            print(f"  Match totals: deaths={parsed['event_counts'].get('KilledBy',0):,}, "
                  f"obj_spawns={parsed['event_counts'].get('CreateObject',0):,}, "
                  f"obj_destroys={parsed['event_counts'].get('DestroyObject',0):,}, "
                  f"missiles={parsed['event_counts'].get('MissileInit',0):,}, "
                  f"arty={parsed['event_counts'].get('Artillery',0):,}, "
                  f"spotted={parsed['event_counts'].get('Spotted',0):,}")
            print(f"  Top {len(zones)} hot zones ({args.window:.0f}s window):")
            for idx, z in enumerate(zones):
                c = z["counts"]
                sn = z.get("scene_nearby", {})
                m0, s0 = divmod(int(z["start_sec"]), 60)
                m1, s1 = divmod(int(z["end_sec"]), 60)
                print(
                    f"    #{idx}: {m0:02d}:{s0:02d}..{m1:02d}:{s1:02d} (ticks {z['start_tick']}..{z['end_tick']}) "
                    f"score={z['score']:7.1f}  pl={z['unique_players']:2d}  centroid={z['centroid']}  "
                    f"deaths={c.get('death',0)} kits={c.get('kit',0)} spawns={c.get('spawn',0)} "
                    f"veh={c.get('veh',0)} | bldg={sn.get('buildings_200m',0)} veg={sn.get('veg_200m',0)} dyn={sn.get('dyn_live_220m',0)}"
                )
            if emitted:
                ci = emitted["cam"]
                fb = ci.get("frustum_breakdown", {})
                print(
                    f"  -> Emitted {ci['cam_path']} (az={ci['start_azimuth_deg']}° arc={ci['arc_deg']:+.0f}° "
                    f"pitch={ci.get('avg_pitch_deg')}° clr>={ci.get('min_terrain_clearance_m','-')}m "
                    f"losBlk={ci.get('los_blocked_sec',0)}s "
                    f"inView: bldg={fb.get('avg_buildings_in_view','-')} prop={fb.get('avg_props_in_view','-')} "
                    f"veg={fb.get('avg_veg_in_view','-')} dyn={fb.get('avg_dyn_in_view','-')} comb={fb.get('combat_raw','-')})"
                )

    if args.json:
        print(json.dumps(all_reports, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
