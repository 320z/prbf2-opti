use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};

use crate::visual::VisualCheckResult;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct CpuSubsystemEntry {
    pub name: String,
    pub category: String,
    pub avg_self_ms: f64,
    pub self_pct: f64,
    pub avg_incl_ms: f64,
    pub incl_pct: f64,
    #[serde(default)]
    pub max_frame_self_ms: f64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct CpuCategoryEntry {
    pub category: String,
    pub avg_ms: f64,
    pub frame_pct: f64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct RawHookSummary {
    #[serde(default)]
    pub label: String,
    #[serde(default)]
    pub frames: u32,
    #[serde(default)]
    pub total_sec: f64,
    #[serde(default)]
    pub avg_fps: f64,
    #[serde(default)]
    pub p1_low_fps: f64,
    #[serde(default)]
    pub p01_low_fps: f64,
    #[serde(default)]
    pub avg_frame_ms: f64,
    #[serde(default)]
    pub median_frame_ms: f64,
    #[serde(default)]
    pub p95_frame_ms: f64,
    #[serde(default)]
    pub p99_frame_ms: f64,
    #[serde(default)]
    pub min_frame_ms: f64,
    #[serde(default)]
    pub max_frame_ms: f64,
    #[serde(default)]
    pub avg_cpu_submit_ms: f64,
    #[serde(default)]
    pub avg_gpu_ms: f64,
    #[serde(default)]
    pub avg_draw_calls: f64,
    #[serde(default)]
    pub avg_triangles: f64,
    #[serde(default)]
    pub avg_unique_textures: f64,
    #[serde(default)]
    pub avg_shader_switches: f64,
    #[serde(default)]
    pub created_tex_mb: f64,
    #[serde(default)]
    pub created_geom_mb: f64,
    #[serde(default)]
    pub unfocused_frames: u32,
    #[serde(default)]
    pub focus_transitions: u32,
    #[serde(default)]
    pub present_errors: u32,
    #[serde(default)]
    pub assert_count: u32,
    #[serde(default)]
    pub device_reset_errors: u32,
    #[serde(default)]
    pub gpu_queries_supported: bool,
    #[serde(default)]
    pub peak_working_set_mb: f64,
    #[serde(default)]
    pub peak_private_mb: f64,
    #[serde(default)]
    pub min_free_va_mb: f64,
    #[serde(default)]
    pub cpu_categories: Vec<CpuCategoryEntry>,
    #[serde(default)]
    pub cpu_subsystems: Vec<CpuSubsystemEntry>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SingleRunOutcome {
    pub map_id: String,
    pub map_display: String,
    pub variant: String, // "retail" | "opti"
    pub repeat_index: u32,
    pub run_order_index: u32,
    pub label: String,
    pub succeeded: bool,
    pub crashed: bool,
    pub hung: bool,
    pub exit_code: i32,
    pub exit_code_hex: String,
    pub last_phase: String,
    pub wall_sec: f64,
    pub load_time_sec: Option<f64>,
    pub stutter_gt33ms: u32,
    pub stutter_gt50ms: u32,
    pub fps_cap_detected: Option<u32>,
    pub tainted: bool,
    pub taint_reasons: Vec<String>,
    pub crash_dump_captured: bool,
    pub error_message: Option<String>,
    pub peak_private_mb_external: f64,
    pub summary: Option<RawHookSummary>,
    /// Downsampled frametime trace (~180 points) for smooth inline SVG plots in report.html
    pub frametime_sparkline_ms: Vec<f32>,
    #[serde(skip)]
    pub out_dir: PathBuf,
    #[serde(skip)]
    pub screenshot_paths: Vec<(u32, PathBuf)>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct CpuDeltaItem {
    pub name: String,
    pub category: String,
    pub retail_ms: f64,
    pub opti_ms: f64,
    pub delta_ms: f64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct MapComparison {
    pub map_id: String,
    pub map_display: String,
    pub retail_avg_fps: Option<f64>,
    pub opti_avg_fps: Option<f64>,
    pub avg_fps_delta_pct: Option<f64>,
    pub retail_p1_fps: Option<f64>,
    pub opti_p1_fps: Option<f64>,
    pub p1_fps_delta_pct: Option<f64>,
    pub retail_p01_fps: Option<f64>,
    pub opti_p01_fps: Option<f64>,
    pub retail_avg_ms: Option<f64>,
    pub opti_avg_ms: Option<f64>,
    pub retail_gpu_ms: Option<f64>,
    pub opti_gpu_ms: Option<f64>,
    pub retail_draw_calls: Option<f64>,
    pub opti_draw_calls: Option<f64>,
    pub retail_triangles: Option<f64>,
    pub opti_triangles: Option<f64>,
    pub retail_stutter_gt33: u32,
    pub opti_stutter_gt33: u32,
    pub retail_load_sec: Option<f64>,
    pub opti_load_sec: Option<f64>,
    pub load_delta_pct: Option<f64>,
    pub retail_peak_private_mb: Option<f64>,
    pub opti_peak_private_mb: Option<f64>,
    pub opti_min_free_va_mb: Option<f64>,
    pub any_crashed: bool,
    pub any_tainted: bool,
    pub regression_flags: Vec<String>,
    pub taint_notes: Vec<String>,
    pub top_cpu_deltas: Vec<CpuDeltaItem>,
    pub visual_checks: Vec<VisualCheckResult>,
    pub retail_sparkline_ms: Vec<f32>,
    pub opti_sparkline_ms: Vec<f32>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SuiteComparison {
    pub maps: Vec<MapComparison>,
    pub geomean_avg_fps_gain_pct: Option<f64>,
    pub geomean_p1_fps_gain_pct: Option<f64>,
    pub total_runs: usize,
    pub succeeded_runs: usize,
    pub crashed_runs: usize,
    pub tainted_runs: usize,
    pub regression_count: usize,
    pub visual_anomaly_count: usize,
}

/// Parse `prbench_frames.csv` for stutter counts (`>33.3ms`, `>50ms`), FPS cap detection,
/// and a ~180-point downsampled frametime trace for report charts.
pub fn analyze_frames_csv(csv_path: &Path) -> (u32, u32, Option<u32>, Vec<f32>) {
    let Ok(text) = fs::read_to_string(csv_path) else {
        return (0, 0, None, Vec::new());
    };
    let mut fms: Vec<f64> = Vec::new();
    let mut gt33 = 0u32;
    let mut gt50 = 0u32;

    for (idx, line) in text.lines().enumerate() {
        if idx == 0 {
            continue;
        }
        let mut cols = line.split(',');
        let _frame = cols.next();
        let _elapsed = cols.next();
        if let Some(ms_str) = cols.next() {
            if let Ok(ms) = ms_str.trim().parse::<f64>() {
                if ms.is_finite() && ms > 0.0 {
                    fms.push(ms);
                    if ms > 33.333 {
                        gt33 += 1;
                    }
                    if ms > 50.0 {
                        gt50 += 1;
                    }
                }
            }
        }
    }

    if fms.is_empty() {
        return (0, 0, None, Vec::new());
    }

    // Detect flat-topped FPS cap (e.g. VSync/RTSS/driver limiter at 30/60/75/120/144/165/240 Hz)
    let mut sorted = fms.clone();
    sorted.sort_by(|a, b| a.total_cmp(b));
    let p05_ms = sorted[(sorted.len() as f64 * 0.05) as usize];
    let p50_ms = sorted[sorted.len() / 2];
    let p05_fps = 1000.0 / p05_ms;
    let p50_fps = 1000.0 / p50_ms;

    let mut cap_detected = None;
    if (p05_fps - p50_fps).abs() <= 1.8 {
        for cap in [30u32, 60, 75, 100, 120, 144, 165, 180, 240] {
            if (p50_fps - cap as f64).abs() <= 1.5 {
                cap_detected = Some(cap);
                break;
            }
        }
    }

    // Downsample to <= 180 points (bucket max/avg blend so spikes remain visible)
    let max_pts = 180usize;
    let sparkline = if fms.len() <= max_pts {
        fms.iter().map(|&v| v as f32).collect()
    } else {
        let mut out = Vec::with_capacity(max_pts);
        for i in 0..max_pts {
            let a = (i * fms.len()) / max_pts;
            let b = (((i + 1) * fms.len()) / max_pts).max(a + 1).min(fms.len());
            let slice = &fms[a..b];
            let avg = slice.iter().sum::<f64>() / slice.len() as f64;
            out.push(avg as f32);
        }
        out
    };

    (gt33, gt50, cap_detected, sparkline)
}

/// Parse total time from launch to 3D scene active from `prbench_load.log`.
/// Matches `[prbench][load] milestone 3D_scene_active: t=46103.8ms (pre_d3d9=1989.0ms, total_wall=48092.8ms)`.
pub fn parse_load_time_sec(load_log_path: &Path) -> Option<f64> {
    let text = fs::read_to_string(load_log_path).ok()?;
    for line in text.lines() {
        let lower = line.to_ascii_lowercase();
        if lower.contains("3d_scene_active") || lower.contains("3d scene active") {
            let mut fallback_t_sec = None;
            for tok in line.split_whitespace() {
                let clean = tok.trim_matches(|c: char| c == ',' || c == ';' || c == '(' || c == ')');
                if let Some(v) = clean.strip_prefix("total_wall=").and_then(|s| s.strip_suffix("ms")) {
                    if let Ok(ms) = v.parse::<f64>() {
                        if ms > 500.0 && ms < 600_000.0 {
                            return Some(((ms / 1000.0) * 100.0).round() / 100.0);
                        }
                    }
                }
                if let Some(v) = clean.strip_prefix("t=").and_then(|s| s.strip_suffix("ms")) {
                    if let Ok(ms) = v.parse::<f64>() {
                        if ms > 500.0 && ms < 600_000.0 {
                            fallback_t_sec = Some(((ms / 1000.0) * 100.0).round() / 100.0);
                        }
                    }
                }
            }
            if fallback_t_sec.is_some() {
                return fallback_t_sec;
            }
        }
    }
    None
}

fn median(vals: &[f64]) -> Option<f64> {
    if vals.is_empty() {
        return None;
    }
    let mut s = vals.to_vec();
    s.sort_by(|a, b| a.total_cmp(b));
    let n = s.len();
    if n % 2 == 1 {
        Some(s[n / 2])
    } else {
        Some((s[n / 2 - 1] + s[n / 2]) * 0.5)
    }
}

fn pct_delta(base: Option<f64>, opti: Option<f64>) -> Option<f64> {
    match (base, opti) {
        (Some(b), Some(o)) if b > 0.0001 => Some(((o - b) / b) * 100.0),
        _ => None,
    }
}

pub fn build_suite_comparison(
    runs: &[SingleRunOutcome],
    visual_by_map: &BTreeMap<String, Vec<VisualCheckResult>>,
) -> SuiteComparison {
    // Preserve map display order from runs
    let mut map_order: Vec<(String, String)> = Vec::new();
    for r in runs {
        if !map_order.iter().any(|(id, _)| id == &r.map_id) {
            map_order.push((r.map_id.clone(), r.map_display.clone()));
        }
    }

    let mut maps = Vec::new();
    let mut avg_fps_ratios: Vec<f64> = Vec::new();
    let mut p1_fps_ratios: Vec<f64> = Vec::new();
    let mut regression_count = 0usize;
    let mut visual_anomaly_count = 0usize;

    for (map_id, map_display) in map_order {
        let retail_runs: Vec<&SingleRunOutcome> = runs
            .iter()
            .filter(|r| r.map_id == map_id && r.variant == "retail")
            .collect();
        let opti_runs: Vec<&SingleRunOutcome> = runs
            .iter()
            .filter(|r| r.map_id == map_id && r.variant == "opti")
            .collect();

        fn pick_clean<'a>(list: &[&'a SingleRunOutcome]) -> Vec<&'a SingleRunOutcome> {
            let clean: Vec<&'a SingleRunOutcome> = list
                .iter()
                .copied()
                .filter(|r| r.succeeded && !r.tainted && r.summary.is_some())
                .collect();
            if !clean.is_empty() {
                clean
            } else {
                list.iter()
                    .copied()
                    .filter(|r| r.succeeded && r.summary.is_some())
                    .collect()
            }
        }

        let r_use = pick_clean(&retail_runs);
        let o_use = pick_clean(&opti_runs);

        let r_avg_fps = median(&r_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.avg_fps)).collect::<Vec<_>>());
        let o_avg_fps = median(&o_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.avg_fps)).collect::<Vec<_>>());
        let r_p1_fps = median(&r_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.p1_low_fps)).collect::<Vec<_>>());
        let o_p1_fps = median(&o_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.p1_low_fps)).collect::<Vec<_>>());
        let r_p01_fps = median(&r_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.p01_low_fps)).collect::<Vec<_>>());
        let o_p01_fps = median(&o_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.p01_low_fps)).collect::<Vec<_>>());
        let r_avg_ms = median(&r_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.avg_frame_ms)).collect::<Vec<_>>());
        let o_avg_ms = median(&o_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.avg_frame_ms)).collect::<Vec<_>>());
        let r_gpu_ms = median(
            &r_use
                .iter()
                .filter_map(|r| r.summary.as_ref().map(|s| s.avg_gpu_ms))
                .filter(|&v| v >= 0.0)
                .collect::<Vec<_>>(),
        );
        let o_gpu_ms = median(
            &o_use
                .iter()
                .filter_map(|r| r.summary.as_ref().map(|s| s.avg_gpu_ms))
                .filter(|&v| v >= 0.0)
                .collect::<Vec<_>>(),
        );
        let r_dc = median(&r_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.avg_draw_calls)).collect::<Vec<_>>());
        let o_dc = median(&o_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.avg_draw_calls)).collect::<Vec<_>>());
        let r_tri = median(&r_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.avg_triangles)).collect::<Vec<_>>());
        let o_tri = median(&o_use.iter().filter_map(|r| r.summary.as_ref().map(|s| s.avg_triangles)).collect::<Vec<_>>());
        let r_load = median(&r_use.iter().filter_map(|r| r.load_time_sec).collect::<Vec<_>>());
        let o_load = median(&o_use.iter().filter_map(|r| r.load_time_sec).collect::<Vec<_>>());

        let r_priv = median(
            &r_use
                .iter()
                .filter_map(|r| {
                    let h = r.summary.as_ref().map(|s| s.peak_private_mb).unwrap_or(0.0);
                    let m = h.max(r.peak_private_mb_external);
                    if m > 0.0 { Some(m) } else { None }
                })
                .collect::<Vec<_>>(),
        );
        let o_priv = median(
            &o_use
                .iter()
                .filter_map(|r| {
                    let h = r.summary.as_ref().map(|s| s.peak_private_mb).unwrap_or(0.0);
                    let m = h.max(r.peak_private_mb_external);
                    if m > 0.0 { Some(m) } else { None }
                })
                .collect::<Vec<_>>(),
        );
        let o_min_va = o_use
            .iter()
            .filter_map(|r| r.summary.as_ref().map(|s| s.min_free_va_mb))
            .filter(|&v| v > 0.0)
            .fold(None::<f64>, |acc, v| Some(acc.map_or(v, |a| a.min(v))));

        let avg_fps_delta_pct = pct_delta(r_avg_fps, o_avg_fps);
        let p1_fps_delta_pct = pct_delta(r_p1_fps, o_p1_fps);
        let load_delta_pct = pct_delta(r_load, o_load);

        if let (Some(r), Some(o)) = (r_avg_fps, o_avg_fps) {
            if r > 0.1 && o > 0.1 {
                avg_fps_ratios.push(o / r);
            }
        }
        if let (Some(r), Some(o)) = (r_p1_fps, o_p1_fps) {
            if r > 0.1 && o > 0.1 {
                p1_fps_ratios.push(o / r);
            }
        }

        // Top CPU subsystem deltas between Retail and Opti
        let top_cpu_deltas = compute_cpu_deltas(&r_use, &o_use);

        let visual_checks = visual_by_map.get(&map_id).cloned().unwrap_or_default();
        let any_visual_anomaly = visual_checks.iter().any(|v| v.anomaly_detected);
        if any_visual_anomaly {
            visual_anomaly_count += 1;
        }

        let any_crashed = retail_runs.iter().chain(opti_runs.iter()).any(|r| r.crashed || r.hung);
        let any_tainted = retail_runs.iter().chain(opti_runs.iter()).any(|r| r.tainted);

        let mut regression_flags = Vec::new();
        if let Some(d) = avg_fps_delta_pct {
            if d < -3.0 {
                regression_flags.push(format!("Avg FPS regressed ({:+.1}%)", d));
            }
        }
        if let Some(d) = p1_fps_delta_pct {
            if d < -5.0 {
                regression_flags.push(format!("1% Low FPS regressed ({:+.1}%)", d));
            }
        }
        if let Some(d) = load_delta_pct {
            if d > 12.0 {
                regression_flags.push(format!("Map load time regressed ({:+.1}%)", d));
            }
        }
        if let Some(va) = o_min_va {
            if va < 450.0 {
                regression_flags.push(format!("Low 32-bit VA headroom ({:.0} MB free)", va));
            }
        }
        if any_visual_anomaly {
            regression_flags.push("Visual sanity check flagged anomaly".to_string());
        }
        if opti_runs.iter().any(|r| r.crashed || r.hung) {
            regression_flags.push("Opti run crashed or hung".to_string());
        }
        if !regression_flags.is_empty() {
            regression_count += 1;
        }

        let mut taint_notes = Vec::new();
        for r in retail_runs.iter().chain(opti_runs.iter()) {
            for t in &r.taint_reasons {
                let entry = format!("{}: {}", r.variant, t);
                if !taint_notes.contains(&entry) {
                    taint_notes.push(entry);
                }
            }
        }

        let retail_stutter_gt33 = r_use.first().map(|r| r.stutter_gt33ms).unwrap_or(0);
        let opti_stutter_gt33 = o_use.first().map(|r| r.stutter_gt33ms).unwrap_or(0);
        let retail_sparkline_ms = r_use.first().map(|r| r.frametime_sparkline_ms.clone()).unwrap_or_default();
        let opti_sparkline_ms = o_use.first().map(|r| r.frametime_sparkline_ms.clone()).unwrap_or_default();

        maps.push(MapComparison {
            map_id,
            map_display,
            retail_avg_fps: r_avg_fps,
            opti_avg_fps: o_avg_fps,
            avg_fps_delta_pct,
            retail_p1_fps: r_p1_fps,
            opti_p1_fps: o_p1_fps,
            p1_fps_delta_pct,
            retail_p01_fps: r_p01_fps,
            opti_p01_fps: o_p01_fps,
            retail_avg_ms: r_avg_ms,
            opti_avg_ms: o_avg_ms,
            retail_gpu_ms: r_gpu_ms,
            opti_gpu_ms: o_gpu_ms,
            retail_draw_calls: r_dc,
            opti_draw_calls: o_dc,
            retail_triangles: r_tri,
            opti_triangles: o_tri,
            retail_stutter_gt33,
            opti_stutter_gt33,
            retail_load_sec: r_load,
            opti_load_sec: o_load,
            load_delta_pct,
            retail_peak_private_mb: r_priv,
            opti_peak_private_mb: o_priv,
            opti_min_free_va_mb: o_min_va,
            any_crashed,
            any_tainted,
            regression_flags,
            taint_notes,
            top_cpu_deltas,
            visual_checks,
            retail_sparkline_ms,
            opti_sparkline_ms,
        });
    }

    let geomean_pct = |ratios: &[f64]| -> Option<f64> {
        if ratios.is_empty() {
            return None;
        }
        let log_sum: f64 = ratios.iter().map(|r| r.ln()).sum();
        Some(((log_sum / ratios.len() as f64).exp() - 1.0) * 100.0)
    };

    SuiteComparison {
        maps,
        geomean_avg_fps_gain_pct: geomean_pct(&avg_fps_ratios),
        geomean_p1_fps_gain_pct: geomean_pct(&p1_fps_ratios),
        total_runs: runs.len(),
        succeeded_runs: runs.iter().filter(|r| r.succeeded).count(),
        crashed_runs: runs.iter().filter(|r| r.crashed || r.hung).count(),
        tainted_runs: runs.iter().filter(|r| r.tainted).count(),
        regression_count,
        visual_anomaly_count,
    }
}

fn compute_cpu_deltas(
    retail_runs: &[&SingleRunOutcome],
    opti_runs: &[&SingleRunOutcome],
) -> Vec<CpuDeltaItem> {
    let mut r_map: BTreeMap<String, (String, Vec<f64>)> = BTreeMap::new();
    let mut o_map: BTreeMap<String, (String, Vec<f64>)> = BTreeMap::new();

    for r in retail_runs {
        if let Some(s) = &r.summary {
            for sub in &s.cpu_subsystems {
                r_map
                    .entry(sub.name.clone())
                    .or_insert_with(|| (sub.category.clone(), Vec::new()))
                    .1
                    .push(sub.avg_self_ms);
            }
        }
    }
    for o in opti_runs {
        if let Some(s) = &o.summary {
            for sub in &s.cpu_subsystems {
                o_map
                    .entry(sub.name.clone())
                    .or_insert_with(|| (sub.category.clone(), Vec::new()))
                    .1
                    .push(sub.avg_self_ms);
            }
        }
    }

    let mut all_names: BTreeMap<String, String> = BTreeMap::new();
    for (k, (cat, _)) in &r_map {
        all_names.insert(k.clone(), cat.clone());
    }
    for (k, (cat, _)) in &o_map {
        all_names.entry(k.clone()).or_insert_with(|| cat.clone());
    }

    let mut items = Vec::new();
    for (name, category) in all_names {
        let rms = r_map.get(&name).and_then(|(_, v)| median(v)).unwrap_or(0.0);
        let oms = o_map.get(&name).and_then(|(_, v)| median(v)).unwrap_or(0.0);
        let delta = oms - rms;
        if rms.max(oms) >= 0.05 {
            items.push(CpuDeltaItem {
                name,
                category,
                retail_ms: (rms * 1000.0).round() / 1000.0,
                opti_ms: (oms * 1000.0).round() / 1000.0,
                delta_ms: (delta * 1000.0).round() / 1000.0,
            });
        }
    }
    items.sort_by(|a, b| b.delta_ms.abs().total_cmp(&a.delta_ms.abs()));
    items.truncate(10);
    items
}
