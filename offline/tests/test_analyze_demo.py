"""Unit tests for bench/analyze_demo.py camera math, terrain clearance, and orbit selection."""

from __future__ import annotations

import math
from pathlib import Path
import struct
import sys
import tempfile
import unittest
import zlib

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT / "bench") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "bench"))

import analyze_demo as ad  # noqa: E402


def _qmul(a: tuple[float, float, float, float], b: tuple[float, float, float, float]) -> tuple[float, float, float, float]:
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return (
        aw * bx + ax * bw + ay * bz - az * by,
        aw * by - ax * bz + ay * bw + az * bx,
        aw * bz + ax * by - ay * bx + az * bw,
        aw * bw - ax * bx - ay * by - az * bz,
    )


def _rotate_row_major(q: tuple[float, float, float, float], v: tuple[float, float, float]) -> tuple[float, float, float]:
    """OpenBF2 row-major Quat::toMat applies v' = q^-1 * v * q."""
    qi = (-q[0], -q[1], -q[2], q[3])
    r = _qmul(_qmul(qi, (v[0], v[1], v[2], 0.0)), q)
    return (r[0], r[1], r[2])


def _make_synthetic_scene(
    hm_fn,
    buildings: list[tuple[float, float, float]] | None = None,
    props: list[tuple[float, float, float]] | None = None,
    veg: list[tuple[float, float, float]] | None = None,
    water_level: float = 0.0,
) -> ad.MapScene:
    w = h = 65
    sx = sz = 16.0  # [-512, +512]
    sy = 0.01
    hx = (w - 1) * sx * 0.5
    hz = (h - 1) * sz * 0.5
    vals = []
    for iz in range(h):
        z = iz * sz - hz
        for ix in range(w):
            x = ix * sx - hx
            y = max(0.0, hm_fn(x, z))
            vals.append(min(65535, int(round(y / sy))))
    return ad.MapScene(
        map_name="synthetic_test",
        hm_w=w,
        hm_h=h,
        sx=sx,
        sy=sy,
        sz=sz,
        hm_vals=tuple(vals),
        water_level=water_level,
        buildings=buildings or [],
        props=props or [],
        veg=veg or [],
        gpo_points=[],
    )


class TestAnalyzeDemo(unittest.TestCase):
    def test_look_at_quat_roundtrip_and_zero_roll(self) -> None:
        eye = (10.0, 50.0, -20.0)
        for deg in range(0, 360, 15):
            rad = math.radians(deg)
            for dy in (-35.0, -10.0, 0.0, 15.0):
                aim = (eye[0] + math.sin(rad) * 80.0, eye[1] + dy, eye[2] + math.cos(rad) * 80.0)
                yaw, pitch = ad._look_at_yaw_pitch(eye, aim)
                q = ad._euler_deg_to_quat(yaw, pitch, 0.0)
                fwd = _rotate_row_major(q, (0.0, 0.0, 1.0))
                right = _rotate_row_major(q, (1.0, 0.0, 0.0))

                dx, ddy, dz = aim[0] - eye[0], aim[1] - eye[1], aim[2] - eye[2]
                ln = math.sqrt(dx * dx + ddy * ddy + dz * dz)
                dot = max(-1.0, min(1.0, (fwd[0] * dx + fwd[1] * ddy + fwd[2] * dz) / ln))
                err_deg = math.degrees(math.acos(dot))
                self.assertLess(err_deg, 0.05, f"deg={deg} dy={dy} yaw={yaw} pitch={pitch}")
                self.assertAlmostEqual(right[1], 0.0, places=5, msg="Camera horizon must have zero roll")

    def test_orbit_prefers_urban_open_vista_over_cliff_wall(self) -> None:
        # Flat city on the +Z (North) side, steep 140m mountain cliff on the -Z (South) side.
        scene = _make_synthetic_scene(
            hm_fn=lambda x, z: 20.0 if z >= -60.0 else 20.0 + min(140.0, (-60.0 - z) * 1.2),
            buildings=[(x, 20.0, z) for x in range(-120, 140, 30) for z in range(40, 340, 40)],
            veg=[(x, 20.0, z) for x in range(-100, 120, 40) for z in range(80, 300, 50)],
        )
        # Combat centered around (0, 20, 0) with slightly more action to the North
        samples = [
            ad.CombatSample(1000 + i * 30, "death", (i % 5 - 2) * 15.0, 20.0, 20.0 + (i % 4) * 20.0, 12.0, i % 10)
            for i in range(40)
        ]

        def sample_tgt(u: float) -> tuple[float, float, float]:
            return (0.0, 20.0, 0.0)

        az, signed_arc, _, bd = ad._pick_best_camera_orbit(
            sample_tgt,
            samples,
            start_tick=1000,
            end_tick=4000,
            radius=75.0,
            arc_deg=60.0,
            height_agl=24.0,
            scene=scene,
        )
        # Looking North (+Z) means eye is on the South/SE/SW side? Wait: cliff is at z < -60,
        # so camera should NOT be buried in the cliff or looking South into the cliff!
        # Verify forward vector at u=0.15 points generally North (fz > 0) and LOS is clear!
        mid_az = math.radians(az + signed_arc * 0.15)
        fz = -math.cos(mid_az)
        self.assertGreater(fz, 0.25, f"Expected northward city view, got az={az} arc={signed_arc} bd={bd}")
        self.assertEqual(bd["los_blocked_probes"], 0)
        self.assertGreater(bd["avg_buildings_in_view"], 20.0)

    def test_generate_battle_cam_enforces_terrain_and_roof_clearance(self) -> None:
        # Steep hill right under the camera orbit radius + building directly under one point
        scene = _make_synthetic_scene(
            hm_fn=lambda x, z: 20.0 + 35.0 * math.exp(-((x - 75.0) ** 2 + z ** 2) / (45.0 ** 2)),
            buildings=[(0.0, 20.0, 75.0)],
        )
        samples = [ad.CombatSample(3000 + i * 30, "death", 0.0, 20.0, 0.0, 12.0, i % 6) for i in range(20)]
        zone = {
            "start_tick": 3000,
            "end_tick": 4500,
            "centroid": [0.0, 20.0, 0.0],
            "zone_samples": samples,
            "win_samples": samples,
            "dyn_live_points": [],
        }
        with tempfile.TemporaryDirectory() as td:
            out_cam = Path(td) / "test.bf2cam"
            meta = ad.generate_battle_cam(
                zone,
                out_cam,
                height_agl=24.0,
                radius=75.0,
                arc_deg=120.0,
                start_azimuth_deg=0.0,
                pre_roll_sec=5.0,
                scene=scene,
            )
            self.assertGreaterEqual(meta["min_terrain_clearance_m"], 8.0)
            self.assertEqual(meta["los_blocked_sec"], 0)
            raw = zlib.decompress(out_cam.read_bytes())
            self.assertEqual(len(raw), meta["samples"] * 36)
            for idx in range(0, meta["samples"], 15):
                _, _, _, _, _, _, ex, ey, ez = struct.unpack_from("<Ii4f3f", raw, idx * 36)
                self.assertGreaterEqual(ey - scene.surface_y(ex, ez), 7.9)

    def test_ground_filtered_y_rejects_aircraft_outliers(self) -> None:
        scene = _make_synthetic_scene(hm_fn=lambda x, z: 25.0)
        samples = [
            ad.CombatSample(100, "spawn", 0.0, 26.0, 0.0, 2.5),
            ad.CombatSample(110, "spawn", 5.0, 27.0, 5.0, 2.5),
            # 10 aircraft spawns 150m in the air must not drag centroid sky-high
            *[ad.CombatSample(120 + i, "spawn", 0.0, 175.0, 0.0, 2.5) for i in range(10)],
        ]
        y = ad._ground_filtered_y(samples, 0.0, 0.0, scene)
        self.assertLessEqual(y, 30.0)
        self.assertGreaterEqual(y, 25.0)

    def test_static_template_classifier(self) -> None:
        self.assertEqual(ad._classify_static_template("tree_deciduous_4", "/objects/vegitation/pr/tree.con"), "veg")
        self.assertEqual(ad._classify_static_template("me_house_04", "/objects/staticobjects/middle_east/buildings/me_house_04.con"), "building")
        self.assertEqual(ad._classify_static_template("sandbagwall_4m", "/objects/staticobjects/pr/military/sandbags/sandbagwall_4m.con"), "prop")
        self.assertEqual(ad._classify_static_template("woodencrate_4m", "/objects/staticobjects/common/crates/woodencrate_4m.con"), "prop")


if __name__ == "__main__":
    unittest.main()
