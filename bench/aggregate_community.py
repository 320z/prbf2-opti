#!/usr/bin/env python3
"""Aggregate user-submitted pr_opti_bench_*.zip telemetry archives into a cross-hardware report."""

from __future__ import annotations

import argparse
from collections import defaultdict
import html
import json
import math
from pathlib import Path
import statistics
import zipfile


def load_submission(zip_path: Path) -> dict | None:
    try:
        with zipfile.ZipFile(zip_path, "r") as zf:
            meta = json.loads(zf.read("meta.json").decode("utf-8"))
            sysinfo = json.loads(zf.read("system_info.json").decode("utf-8"))
            cmp_data = json.loads(zf.read("comparison.json").decode("utf-8"))
            runs = json.loads(zf.read("runs_index.json").decode("utf-8")) if "runs_index.json" in zf.namelist() else []
            has_dumps = [n for n in zf.namelist() if n.endswith(".dmp") or n.endswith("crash.log")]
    except Exception as exc:
        print(f"[skip] {zip_path.name}: {exc}")
        return None

    return {
        "file": zip_path.name,
        "meta": meta,
        "sys": sysinfo,
        "comparison": cmp_data,
        "runs": runs,
        "crash_artifacts": has_dumps,
    }


def geomean_gain(pcts: list[float]) -> float | None:
    ratios = [1.0 + p / 100.0 for p in pcts if (1.0 + p / 100.0) > 0.01]
    if not ratios:
        return None
    return (math.exp(sum(math.log(r) for r in ratios) / len(ratios)) - 1.0) * 100.0


def fmt_pct(v: float | None) -> str:
    return f"{v:+.1f}%" if v is not None else "-"


def render_html(subs: list[dict], summary: dict) -> str:
    rows_html = []
    for s in subs:
        m = s["meta"]
        sysi = s["sys"]
        cmp_d = s["comparison"]
        avg_g = cmp_d.get("geomean_avg_fps_gain_pct")
        p1_g = cmp_d.get("geomean_p1_fps_gain_pct")
        crashes = cmp_d.get("crashed_runs", 0)
        regs = cmp_d.get("regression_count", 0)
        taints = cmp_d.get("tainted_runs", 0)
        status = (
            f"<span class='err'>CRASH({crashes})</span>" if crashes
            else (f"<span class='err'>REGRESS({regs})</span>" if regs
            else (f"<span class='warn'>TAINT({taints})</span>" if taints
            else "<span class='ok'>CLEAN</span>"))
        )
        rows_html.append(
            "<tr>"
            f"<td>{html.escape(s['file'])}</td>"
            f"<td>{html.escape(sysi.get('os_name', '?'))}</td>"
            f"<td>{html.escape(sysi.get('cpu_brand', '?'))}</td>"
            f"<td>{html.escape(sysi.get('gpu_name', '?'))} ({html.escape(sysi.get('gpu_driver', '?'))})</td>"
            f"<td>{html.escape(m.get('resolution', {}).get('bucket', '?'))}</td>"
            f"<td>v{html.escape(m.get('runtime_version', '?'))}</td>"
            f"<td class='{'ok' if (avg_g or 0) >= 0 else 'err'}'><b>{fmt_pct(avg_g)}</b></td>"
            f"<td class='{'ok' if (p1_g or 0) >= 0 else 'err'}'><b>{fmt_pct(p1_g)}</b></td>"
            f"<td>{status}</td>"
            "</tr>"
        )

    vendor_rows = []
    for vendor, stats in sorted(summary["by_gpu_vendor"].items()):
        vendor_rows.append(
            f"<tr><td><b>{html.escape(vendor)}</b></td><td>{stats['submissions']}</td>"
            f"<td>{stats['clean_submissions']}</td><td>{fmt_pct(stats['median_avg_fps_gain_pct'])}</td>"
            f"<td>{fmt_pct(stats['median_p1_fps_gain_pct'])}</td><td>{stats['total_crashes']}</td></tr>"
        )

    map_rows = []
    for mid, stats in sorted(summary["by_map"].items()):
        map_rows.append(
            f"<tr><td><b>{html.escape(stats['display_name'])}</b></td><td>{stats['clean_samples']}</td>"
            f"<td>{fmt_pct(stats['median_avg_fps_gain_pct'])}</td><td>{fmt_pct(stats['min_avg_fps_gain_pct'])}</td>"
            f"<td>{fmt_pct(stats['max_avg_fps_gain_pct'])}</td><td>{fmt_pct(stats['median_p1_fps_gain_pct'])}</td></tr>"
        )

    return f"""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><title>PR:BF2 Opti Community Benchmark Aggregation</title>
<style>
  body {{ background:#10141a; color:#ebf0f8; font-family:-apple-system,Segoe UI,Roboto,sans-serif; padding:24px; }}
  .wrap {{ max-width:1280px; margin:0 auto; }}
  table {{ width:100%; border-collapse:collapse; font-size:13px; margin:12px 0 24px; background:#1a212b; }}
  th, td {{ padding:8px 10px; border-bottom:1px solid #2c3645; text-align:left; }}
  th {{ background:#141921; color:#9aa7ba; }}
  .ok {{ color:#4cc280; }} .warn {{ color:#e2a43b; }} .err {{ color:#e06060; }}
</style></head><body><div class="wrap">
<h1>PR:BF2 Opti — Community Hardware Benchmark Matrix</h1>
<p>Total submissions: <b>{summary['total_submissions']}</b> &middot; Clean: <b>{summary['clean_submissions']}</b>
&middot; Crashes: <b>{summary['total_crashed_runs']}</b> &middot; Regressions: <b>{summary['total_regressions']}</b>
&middot; Overall Clean Median Avg FPS Gain: <b class="ok">{fmt_pct(summary['clean_median_avg_fps_gain_pct'])}</b>
&middot; Clean Median 1% Low Gain: <b class="ok">{fmt_pct(summary['clean_median_p1_fps_gain_pct'])}</b></p>

<h2>By GPU Vendor (Clean Runs)</h2>
<table><thead><tr><th>Vendor</th><th>Total Rigs</th><th>Clean Rigs</th><th>Median Avg FPS Δ</th><th>Median 1% Low Δ</th><th>Total Crashes</th></tr></thead>
<tbody>{''.join(vendor_rows)}</tbody></table>

<h2>By Map (Clean Runs)</h2>
<table><thead><tr><th>Map</th><th>Clean Samples</th><th>Median Avg Δ</th><th>Min Avg Δ</th><th>Max Avg Δ</th><th>Median 1% Low Δ</th></tr></thead>
<tbody>{''.join(map_rows)}</tbody></table>

<h2>All Submissions</h2>
<table><thead><tr><th>Archive</th><th>OS</th><th>CPU</th><th>GPU (Driver)</th><th>Res</th><th>Runtime</th><th>Avg Δ</th><th>1% Δ</th><th>Status</th></tr></thead>
<tbody>{''.join(rows_html)}</tbody></table>
</div></body></html>
"""


def main() -> int:
    ap = argparse.ArgumentParser(description="Aggregate submitted pr_opti_bench_*.zip archives")
    ap.add_argument("input_dir", help="Directory containing submitted .zip files")
    ap.add_argument("--out-dir", default="", help="Output directory (default: same as input_dir)")
    args = ap.parse_args()

    in_dir = Path(args.input_dir)
    out_dir = Path(args.out_dir) if args.out_dir else in_dir
    out_dir.mkdir(parents=True, exist_ok=True)

    zips = sorted(in_dir.glob("*.zip"))
    subs = [s for z in zips if (s := load_submission(z)) is not None]
    if not subs:
        print(f"No valid benchmark ZIP submissions found in {in_dir}")
        return 1

    clean_avgs: list[float] = []
    clean_p1s: list[float] = []
    by_vendor = defaultdict(lambda: {"subs": 0, "clean": 0, "avgs": [], "p1s": [], "crashes": 0})
    by_map = defaultdict(lambda: {"display": "", "avgs": [], "p1s": []})
    total_crashes = 0
    total_regs = 0

    for s in subs:
        cmp_d = s["comparison"]
        vendor = s["sys"].get("gpu_vendor", "Other")
        crashes = int(cmp_d.get("crashed_runs", 0))
        regs = int(cmp_d.get("regression_count", 0))
        taints = int(cmp_d.get("tainted_runs", 0))
        is_clean = (crashes == 0 and taints == 0)

        total_crashes += crashes
        total_regs += regs
        bv = by_vendor[vendor]
        bv["subs"] += 1
        bv["crashes"] += crashes

        avg_g = cmp_d.get("geomean_avg_fps_gain_pct")
        p1_g = cmp_d.get("geomean_p1_fps_gain_pct")
        if is_clean:
            bv["clean"] += 1
            if avg_g is not None:
                clean_avgs.append(avg_g)
                bv["avgs"].append(avg_g)
            if p1_g is not None:
                clean_p1s.append(p1_g)
                bv["p1s"].append(p1_g)

        for m in cmp_d.get("maps", []):
            if m.get("any_crashed") or m.get("any_tainted"):
                continue
            mid = m["map_id"]
            bm = by_map[mid]
            bm["display"] = m.get("map_display", mid)
            if m.get("avg_fps_delta_pct") is not None:
                bm["avgs"].append(m["avg_fps_delta_pct"])
            if m.get("p1_fps_delta_pct") is not None:
                bm["p1s"].append(m["p1_fps_delta_pct"])

    summary = {
        "total_submissions": len(subs),
        "clean_submissions": len(clean_avgs),
        "total_crashed_runs": total_crashes,
        "total_regressions": total_regs,
        "clean_median_avg_fps_gain_pct": round(statistics.median(clean_avgs), 2) if clean_avgs else None,
        "clean_geomean_avg_fps_gain_pct": round(geomean_gain(clean_avgs), 2) if clean_avgs else None,
        "clean_median_p1_fps_gain_pct": round(statistics.median(clean_p1s), 2) if clean_p1s else None,
        "by_gpu_vendor": {
            v: {
                "submissions": d["subs"],
                "clean_submissions": d["clean"],
                "median_avg_fps_gain_pct": round(statistics.median(d["avgs"]), 2) if d["avgs"] else None,
                "median_p1_fps_gain_pct": round(statistics.median(d["p1s"]), 2) if d["p1s"] else None,
                "total_crashes": d["crashes"],
            }
            for v, d in by_vendor.items()
        },
        "by_map": {
            mid: {
                "display_name": d["display"],
                "clean_samples": len(d["avgs"]),
                "median_avg_fps_gain_pct": round(statistics.median(d["avgs"]), 2) if d["avgs"] else None,
                "min_avg_fps_gain_pct": round(min(d["avgs"]), 2) if d["avgs"] else None,
                "max_avg_fps_gain_pct": round(max(d["avgs"]), 2) if d["avgs"] else None,
                "median_p1_fps_gain_pct": round(statistics.median(d["p1s"]), 2) if d["p1s"] else None,
            }
            for mid, d in by_map.items()
        },
    }

    (out_dir / "community_summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    (out_dir / "community_report.html").write_text(render_html(subs, summary), encoding="utf-8")

    print(f"Aggregated {len(subs)} submission(s) -> {out_dir / 'community_report.html'}")
    print(
        f"  Clean: {summary['clean_submissions']}/{len(subs)} | "
        f"Median Avg FPS Δ: {fmt_pct(summary['clean_median_avg_fps_gain_pct'])} | "
        f"Median 1% Low Δ: {fmt_pct(summary['clean_median_p1_fps_gain_pct'])} | "
        f"Crashes: {total_crashes} | Regressions: {total_regs}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
