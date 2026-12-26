use flate2::write::GzEncoder;
use flate2::Compression;
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::fs::{self, File};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};
use zip::write::SimpleFileOptions;
use zip::ZipWriter;

use crate::analysis::{MapComparison, SingleRunOutcome, SuiteComparison};
use crate::constants::APP_VERSION;
use crate::detect::InstallInspection;
use crate::manifest::PreparedAssets;
use crate::sysinfo::{PrivacyScrubber, ResolvedVideoMode, SystemInfo};
use crate::visual::png_to_data_uri;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct TelemetryMeta {
    pub schema_version: u32,
    pub tool_version: String,
    pub runtime_version: String,
    pub qol_version: String,
    pub suite_version: String,
    pub timestamp_utc_epoch: u64,
    pub game_version_label: String,
    pub prbf2_exe_sha256: Option<String>,
    pub renddx9_sha256: Option<String>,
    pub existing_pr_opti_installed: bool,
    pub existing_third_party_d3d9: bool,
    pub resolution: ResolvedVideoMode,
    pub repeats: u32,
    pub cancelled: bool,
    pub geomean_avg_fps_gain_pct: Option<f64>,
    pub geomean_p1_fps_gain_pct: Option<f64>,
    pub crashed_runs: usize,
    pub tainted_runs: usize,
    pub regression_count: usize,
    pub visual_anomaly_count: usize,
}

#[derive(Debug, Clone)]
pub struct ExportedArtifacts {
    pub html_report_path: PathBuf,
    pub zip_path: PathBuf,
    pub zip_entries: Vec<(String, u64)>,
    pub discord_summary: String,
}

pub fn export_results(
    session_dir: &Path,
    sys: &SystemInfo,
    inspect: &InstallInspection,
    assets: &PreparedAssets,
    video_mode: &ResolvedVideoMode,
    repeats: u32,
    cancelled: bool,
    runs: &[SingleRunOutcome],
    comparison: &SuiteComparison,
    visual_thumbs: &BTreeMap<String, Vec<u8>>,
    pr_dir: &Path,
) -> Result<ExportedArtifacts, String> {
    let scrubber = PrivacyScrubber::new(Some(pr_dir));
    let ts = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);

    let meta = TelemetryMeta {
        schema_version: 1,
        tool_version: APP_VERSION.to_string(),
        runtime_version: assets.runtime_version.clone(),
        qol_version: assets.qol_version.clone(),
        suite_version: assets.suite_version.clone(),
        timestamp_utc_epoch: ts,
        game_version_label: inspect
            .matched_version_label
            .clone()
            .unwrap_or_else(|| "Unverified".to_string()),
        prbf2_exe_sha256: inspect.prbf2_exe_sha256.clone(),
        renddx9_sha256: inspect.renddx9_sha256.clone(),
        existing_pr_opti_installed: inspect.existing_pr_opti_installed,
        existing_third_party_d3d9: inspect.existing_third_party_d3d9,
        resolution: video_mode.clone(),
        repeats,
        cancelled,
        geomean_avg_fps_gain_pct: comparison.geomean_avg_fps_gain_pct,
        geomean_p1_fps_gain_pct: comparison.geomean_p1_fps_gain_pct,
        crashed_runs: comparison.crashed_runs,
        tainted_runs: comparison.tainted_runs,
        regression_count: comparison.regression_count,
        visual_anomaly_count: comparison.visual_anomaly_count,
    };

    let html = render_html_report(&meta, sys, comparison, runs, visual_thumbs);
    let html_report_path = session_dir.join("report.html");
    fs::write(&html_report_path, &html)
        .map_err(|e| format!("Failed writing report.html: {}", e))?;

    let discord_summary = build_discord_summary(&meta, sys, comparison);

    let slug_cpu = sanitize_slug(&sys.cpu_brand, 18);
    let slug_gpu = sanitize_slug(&sys.gpu_name, 18);
    let zip_name = format!("pr_opti_bench_{}_{}_{}.zip", ts, slug_cpu, slug_gpu);
    let zip_path = session_dir.join(&zip_name);

    let mut zip_entries: Vec<(String, u64)> = Vec::new();
    {
        let file = File::create(&zip_path)
            .map_err(|e| format!("Failed creating {}: {}", zip_path.display(), e))?;
        let mut zw = ZipWriter::new(file);
        let opts = SimpleFileOptions::default()
            .compression_method(zip::CompressionMethod::Deflated)
            .compression_level(Some(6));

        let mut add_bytes = |name: &str, bytes: &[u8]| -> Result<(), String> {
            zw.start_file(name, opts)
                .map_err(|e| format!("Zip start_file {}: {}", name, e))?;
            zw.write_all(bytes)
                .map_err(|e| format!("Zip write {}: {}", name, e))?;
            zip_entries.push((name.to_string(), bytes.len() as u64));
            Ok(())
        };

        let meta_json = serde_json::to_string_pretty(&meta).unwrap_or_default();
        add_bytes("meta.json", scrubber.scrub(&meta_json).as_bytes())?;

        let sys_json = serde_json::to_string_pretty(sys).unwrap_or_default();
        add_bytes("system_info.json", scrubber.scrub(&sys_json).as_bytes())?;

        let cmp_json = serde_json::to_string_pretty(comparison).unwrap_or_default();
        add_bytes("comparison.json", scrubber.scrub(&cmp_json).as_bytes())?;

        let runs_json = serde_json::to_string_pretty(runs).unwrap_or_default();
        add_bytes("runs_index.json", scrubber.scrub(&runs_json).as_bytes())?;

        add_bytes("report.html", scrubber.scrub(&html).as_bytes())?;
        add_bytes("discord_summary.md", discord_summary.as_bytes())?;

        // Bundle per-run telemetry, gzipped frame CSV, scrubbed logs, and crash dumps (if any)
        for r in runs {
            let prefix = format!("runs/{}", r.label);
            for text_file in [
                "prbench_summary.json",
                "prbench.log",
                "prbench_load.log",
                "pr_opti.log",
                "pr_qol.log",
                "pr_opti_crash.log",
                "timedemo_report.txt",
            ] {
                let p = r.out_dir.join(text_file);
                if p.is_file() {
                    if let Ok(raw) = fs::read_to_string(&p) {
                        let cleaned = scrubber.scrub(&raw);
                        add_bytes(&format!("{}/{}", prefix, text_file), cleaned.as_bytes())?;
                    }
                }
            }

            // Gzip prbench_frames.csv so raw frametimes stay ~60-90 KB per run
            let csv_p = r.out_dir.join("prbench_frames.csv");
            if csv_p.is_file() {
                if let Ok(raw_csv) = fs::read(&csv_p) {
                    let mut gz = GzEncoder::new(Vec::new(), Compression::default());
                    if gz.write_all(&raw_csv).is_ok() {
                        if let Ok(gz_bytes) = gz.finish() {
                            add_bytes(&format!("{}/prbench_frames.csv.gz", prefix), &gz_bytes)?;
                        }
                    }
                }
            }

            // Include crash / hang minidumps when present (critical for Windows debugging!)
            for dmp_file in ["pr_opti_crash.dmp", "pr_bench_hang.dmp"] {
                let p = r.out_dir.join(dmp_file);
                if p.is_file() {
                    if let Ok(bytes) = fs::read(&p) {
                        // Cap dump inclusion at 25 MB safety limit
                        if bytes.len() <= 25 * 1024 * 1024 {
                            add_bytes(&format!("{}/{}", prefix, dmp_file), &bytes)?;
                        }
                    }
                }
            }
        }

        // Compact PNG visual sanity thumbnails
        for (fname, png_bytes) in visual_thumbs {
            add_bytes(&format!("visual/{}", fname), png_bytes)?;
        }

        zw.finish()
            .map_err(|e| format!("Failed finalizing zip: {}", e))?;
    }

    Ok(ExportedArtifacts {
        html_report_path,
        zip_path,
        zip_entries,
        discord_summary,
    })
}

pub fn build_discord_summary(
    meta: &TelemetryMeta,
    sys: &SystemInfo,
    cmp: &SuiteComparison,
) -> String {
    let mut s = String::new();
    s.push_str(&format!(
        "**PR:BF2 Opti Benchmark** (`runtime v{}` / `QoL v{}` / `{}`)\n",
        meta.runtime_version, meta.qol_version, meta.resolution.bucket
    ));
    s.push_str(&format!(
        "- **Rig:** {} ({}T) | {} ({} MB, drv {}) | {:.1} GB RAM | {}\n",
        sys.cpu_brand,
        sys.cpu_logical_cores,
        sys.gpu_name,
        sys.gpu_vram_mb,
        sys.gpu_driver,
        (sys.ram_total_mb as f64) / 1024.0,
        sys.os_name
    ));
    s.push_str(&format!(
        "- **Mode:** {}x{} {} | Geomean Avg FPS: **{}** | Geomean 1% Low: **{}**\n",
        meta.resolution.width,
        meta.resolution.height,
        if meta.resolution.borderless { "Borderless" } else { "Windowed" },
        fmt_pct(cmp.geomean_avg_fps_gain_pct),
        fmt_pct(cmp.geomean_p1_fps_gain_pct),
    ));
    s.push_str("```\n");
    s.push_str(&format!(
        "{:<16} {:>10} {:>10} {:>8} | {:>10} {:>10} {:>8}\n",
        "Map", "Ret Avg", "Opt Avg", "Delta", "Ret 1%", "Opt 1%", "Delta"
    ));
    s.push_str(&"-".repeat(79));
    s.push('\n');
    for m in &cmp.maps {
        s.push_str(&format!(
            "{:<16} {:>10} {:>10} {:>8} | {:>10} {:>10} {:>8}\n",
            truncate_str(&m.map_display, 16),
            fmt_fps(m.retail_avg_fps),
            fmt_fps(m.opti_avg_fps),
            fmt_pct(m.avg_fps_delta_pct),
            fmt_fps(m.retail_p1_fps),
            fmt_fps(m.opti_p1_fps),
            fmt_pct(m.p1_fps_delta_pct),
        ));
    }
    s.push_str("```\n");
    if cmp.crashed_runs > 0 || cmp.regression_count > 0 || cmp.tainted_runs > 0 {
        s.push_str(&format!(
            "Flags: crashes={}, regressions={}, tainted_runs={}\n",
            cmp.crashed_runs, cmp.regression_count, cmp.tainted_runs
        ));
    }
    s
}

fn render_html_report(
    meta: &TelemetryMeta,
    sys: &SystemInfo,
    cmp: &SuiteComparison,
    runs: &[SingleRunOutcome],
    visual_thumbs: &BTreeMap<String, Vec<u8>>,
) -> String {
    let mut h = String::with_capacity(32768);
    h.push_str(
        r#"<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>PR:BF2 Opti Benchmark Report</title>
<style>
  :root {
    --bg: #10141a; --card: #1a212b; --sub: #141921; --border: #2c3645;
    --text: #ebf0f8; --muted: #9aa7ba; --blue: #38a8d4; --green: #4cc280;
    --amber: #e2a43b; --red: #e06060; --retail: #7889a2; --opti: #4cc280;
  }
  * { box-sizing: border-box; }
  body { margin: 0; padding: 24px; background: var(--bg); color: var(--text);
         font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; line-height: 1.45; }
  .wrap { max-width: 1120px; margin: 0 auto; }
  h1 { margin: 0 0 6px; font-size: 24px; }
  h2 { margin: 22px 0 10px; font-size: 17px; color: var(--text); border-bottom: 1px solid var(--border); padding-bottom: 6px; }
  h3 { margin: 12px 0 6px; font-size: 14px; color: var(--muted); }
  .sub { color: var(--muted); font-size: 13px; margin-bottom: 18px; }
  .grid4 { display: grid; grid-template-columns: repeat(auto-fit, minmax(210px, 1fr)); gap: 12px; margin-bottom: 18px; }
  .card { background: var(--card); border: 1px solid var(--border); border-radius: 10px; padding: 14px 16px; }
  .kpi-label { color: var(--muted); font-size: 12px; text-transform: uppercase; letter-spacing: 0.5px; }
  .kpi-val { font-size: 26px; font-weight: 700; margin-top: 4px; }
  .pos { color: var(--green); } .neg { color: var(--red); } .warn { color: var(--amber); } .neutral { color: var(--blue); }
  table { width: 100%; border-collapse: collapse; font-size: 13px; margin-top: 8px; }
  th, td { padding: 8px 10px; text-align: right; border-bottom: 1px solid var(--border); }
  th:first-child, td:first-child { text-align: left; }
  th { color: var(--muted); font-weight: 600; background: var(--sub); }
  .badge { display: inline-block; padding: 2px 8px; border-radius: 999px; font-size: 11px; font-weight: 600; margin-right: 4px; }
  .b-ok { background: rgba(76,194,128,.16); color: var(--green); }
  .b-warn { background: rgba(226,164,59,.18); color: var(--amber); }
  .b-err { background: rgba(224,96,96,.18); color: var(--red); }
  .specs { display: grid; grid-template-columns: repeat(auto-fit, minmax(280px, 1fr)); gap: 8px 18px; font-size: 13px; }
  .specs div b { color: var(--muted); font-weight: 600; }
  .map-card { background: var(--card); border: 1px solid var(--border); border-radius: 10px; padding: 14px 16px; margin-bottom: 14px; }
  .thumbs { display: grid; grid-template-columns: 1fr 1fr; gap: 12px; margin-top: 10px; }
  .thumbs figure { margin: 0; background: var(--sub); border: 1px solid var(--border); border-radius: 8px; padding: 8px; }
  .thumbs img { width: 100%; height: auto; border-radius: 4px; display: block; }
  .thumbs figcaption { font-size: 12px; color: var(--muted); margin-top: 6px; }
  .legend { font-size: 12px; color: var(--muted); margin-top: 6px; }
  .dot { display: inline-block; width: 10px; height: 10px; border-radius: 2px; margin-right: 5px; vertical-align: middle; }
</style>
</head>
<body>
<div class="wrap">
"#,
    );

    h.push_str(&format!(
        "<h1>PR:BF2 Opti Benchmark Report</h1>\n<div class=\"sub\">PR Opti Runtime <b>v{}</b> + PR QoL <b>v{}</b> &middot; Suite <b>{}</b> &middot; {}x{} ({}) &middot; Tool v{}</div>\n",
        esc(&meta.runtime_version),
        esc(&meta.qol_version),
        esc(&meta.suite_version),
        meta.resolution.width,
        meta.resolution.height,
        if meta.resolution.borderless { "Borderless" } else { "Windowed" },
        esc(&meta.tool_version),
    ));

    // Top KPI cards
    h.push_str("<div class=\"grid4\">\n");
    h.push_str(&kpi_card(
        "Geomean Avg FPS Gain",
        &fmt_pct(cmp.geomean_avg_fps_gain_pct),
        delta_class(cmp.geomean_avg_fps_gain_pct),
    ));
    h.push_str(&kpi_card(
        "Geomean 1% Low Gain",
        &fmt_pct(cmp.geomean_p1_fps_gain_pct),
        delta_class(cmp.geomean_p1_fps_gain_pct),
    ));
    let health_label = if cmp.crashed_runs > 0 {
        format!("{} Crash(es)", cmp.crashed_runs)
    } else if cmp.regression_count > 0 {
        format!("{} Regression(s)", cmp.regression_count)
    } else if cmp.tainted_runs > 0 {
        format!("{} Tainted", cmp.tainted_runs)
    } else {
        "Clean Pass".to_string()
    };
    let health_cls = if cmp.crashed_runs > 0 || cmp.regression_count > 0 {
        "neg"
    } else if cmp.tainted_runs > 0 {
        "warn"
    } else {
        "pos"
    };
    h.push_str(&kpi_card("Validation Status", &health_label, health_cls));
    h.push_str(&kpi_card(
        "Completed Runs",
        &format!("{} / {}", cmp.succeeded_runs, cmp.total_runs),
        "neutral",
    ));
    h.push_str("</div>\n");

    // Hardware & Environment Card
    h.push_str("<div class=\"card\"><h2>System &amp; Environment</h2><div class=\"specs\">\n");
    h.push_str(&format!("<div><b>CPU:</b> {} ({} threads)</div>", esc(&sys.cpu_brand), sys.cpu_logical_cores));
    h.push_str(&format!("<div><b>GPU:</b> {} ({} MB, driver {})</div>", esc(&sys.gpu_name), sys.gpu_vram_mb, esc(&sys.gpu_driver)));
    h.push_str(&format!("<div><b>RAM:</b> {:.1} GB</div>", (sys.ram_total_mb as f64) / 1024.0));
    h.push_str(&format!("<div><b>OS:</b> {} {}</div>", esc(&sys.os_name), esc(&sys.os_build)));
    h.push_str(&format!("<div><b>Display:</b> {}x{} @ {}Hz</div>", sys.monitor_width, sys.monitor_height, sys.monitor_hz));
    h.push_str(&format!("<div><b>Power / Storage:</b> {} ({}) &middot; {}</div>",
        esc(&sys.power_plan),
        if sys.on_battery { "BATTERY" } else { "AC" },
        esc(&sys.pr_storage_type)
    ));
    if !sys.running_overlays.is_empty() {
        h.push_str(&format!(
            "<div><b>Detected Overlays:</b> <span class=\"warn\">{}</span></div>",
            esc(&sys.running_overlays.join(", "))
        ));
    }
    h.push_str("</div></div>\n");

    // Summary Table + Inline SVG Bar Chart
    h.push_str("<div class=\"card\" style=\"margin-top:16px;\"><h2>Summary: Retail vs PR Opti Fullstack</h2>\n");
    h.push_str(&render_bar_chart_svg(&cmp.maps));
    h.push_str("<div class=\"legend\"><span class=\"dot\" style=\"background:#7889a2\"></span>Retail (Stock) &nbsp;&nbsp; <span class=\"dot\" style=\"background:#4cc280\"></span>PR Opti Fullstack</div>\n");

    h.push_str("<table><thead><tr><th>Map</th><th>Retail Avg</th><th>Opti Avg</th><th>Avg &Delta;</th><th>Retail 1%</th><th>Opti 1%</th><th>1% &Delta;</th><th>Stutters &gt;33ms</th><th>Load (s)</th><th>Status</th></tr></thead><tbody>\n");
    for m in &cmp.maps {
        let status_html = if m.any_crashed {
            "<span class=\"badge b-err\">CRASH/HANG</span>".to_string()
        } else if !m.regression_flags.is_empty() {
            "<span class=\"badge b-err\">REGRESSION</span>".to_string()
        } else if m.any_tainted {
            "<span class=\"badge b-warn\">TAINTED</span>".to_string()
        } else {
            "<span class=\"badge b-ok\">CLEAN</span>".to_string()
        };
        let load_cell = match (m.retail_load_sec, m.opti_load_sec) {
            (Some(r), Some(o)) => format!("{:.1} &rarr; {:.1}", r, o),
            _ => "-".to_string(),
        };
        h.push_str(&format!(
            "<tr><td><b>{}</b></td><td>{}</td><td>{}</td><td class=\"{}\"><b>{}</b></td><td>{}</td><td>{}</td><td class=\"{}\"><b>{}</b></td><td>{} &rarr; {}</td><td>{}</td><td>{}</td></tr>\n",
            esc(&m.map_display),
            fmt_fps(m.retail_avg_fps),
            fmt_fps(m.opti_avg_fps),
            delta_class(m.avg_fps_delta_pct),
            fmt_pct(m.avg_fps_delta_pct),
            fmt_fps(m.retail_p1_fps),
            fmt_fps(m.opti_p1_fps),
            delta_class(m.p1_fps_delta_pct),
            fmt_pct(m.p1_fps_delta_pct),
            m.retail_stutter_gt33,
            m.opti_stutter_gt33,
            load_cell,
            status_html,
        ));
    }
    h.push_str("</tbody></table></div>\n");

    // Per-Map Deep Dive Cards (Frametime Curves + CPU Deltas + Visual Thumbnails)
    h.push_str("<h2>Per-Map Deep Dive</h2>\n");
    for m in &cmp.maps {
        h.push_str("<div class=\"map-card\">\n");
        h.push_str(&format!(
            "<div style=\"display:flex;justify-content:space-between;align-items:center;\"><h3 style=\"margin:0;font-size:16px;color:#ebf0f8;\">{}</h3><span class=\"sub\" style=\"margin:0;\">Draw Calls: {} &rarr; {} &middot; Peak RAM: {} &rarr; {} MB</span></div>\n",
            esc(&m.map_display),
            fmt_num(m.retail_draw_calls),
            fmt_num(m.opti_draw_calls),
            fmt_num(m.retail_peak_private_mb),
            fmt_num(m.opti_peak_private_mb),
        ));
        if !m.regression_flags.is_empty() {
            h.push_str(&format!(
                "<p class=\"neg\" style=\"font-size:13px;\"><b>Regression flags:</b> {}</p>\n",
                esc(&m.regression_flags.join(" | "))
            ));
        }
        if !m.taint_notes.is_empty() {
            h.push_str(&format!(
                "<p class=\"warn\" style=\"font-size:13px;\"><b>Taint notes:</b> {}</p>\n",
                esc(&m.taint_notes.join(" | "))
            ));
        }

        if !m.retail_sparkline_ms.is_empty() || !m.opti_sparkline_ms.is_empty() {
            h.push_str("<h3>Frametime Timeline (ms — lower is faster &amp; smoother)</h3>\n");
            h.push_str(&render_frametime_svg(&m.retail_sparkline_ms, &m.opti_sparkline_ms));
        }

        if !m.top_cpu_deltas.is_empty() {
            h.push_str("<h3>Top CPU Subsystem Changes (ms/frame self time)</h3>\n<table><thead><tr><th>Subsystem</th><th>Category</th><th>Retail (ms)</th><th>Opti (ms)</th><th>Delta (ms)</th></tr></thead><tbody>\n");
            for c in m.top_cpu_deltas.iter().take(8) {
                let cls = if c.delta_ms < -0.05 { "pos" } else if c.delta_ms > 0.05 { "neg" } else { "" };
                h.push_str(&format!(
                    "<tr><td>{}</td><td>{}</td><td>{:.3}</td><td>{:.3}</td><td class=\"{}\">{:+.3}</td></tr>\n",
                    esc(&c.name),
                    esc(&c.category),
                    c.retail_ms,
                    c.opti_ms,
                    cls,
                    c.delta_ms,
                ));
            }
            h.push_str("</tbody></table>\n");
        }

        // Visual sanity thumbnails (embedded base64 PNGs)
        for vc in &m.visual_checks {
            if let (Some(rn), Some(on)) = (&vc.retail_thumb_png_name, &vc.opti_thumb_png_name) {
                if let (Some(rb), Some(ob)) = (visual_thumbs.get(rn), visual_thumbs.get(on)) {
                    h.push_str(&format!(
                        "<h3>Visual Sanity Check (Frame {} &mdash; {}, luma diff {:.1})</h3>\n<div class=\"thumbs\">\n\
                         <figure><img src=\"{}\" alt=\"Retail\"><figcaption>Retail (mean luma {:.1})</figcaption></figure>\n\
                         <figure><img src=\"{}\" alt=\"Opti\"><figcaption>PR Opti Fullstack (mean luma {:.1})</figcaption></figure>\n\
                         </div>\n",
                        vc.frame_index,
                        esc(&vc.note),
                        vc.mean_abs_luma_diff,
                        png_to_data_uri(rb),
                        vc.retail_mean_luma,
                        png_to_data_uri(ob),
                        vc.opti_mean_luma,
                    ));
                }
            }
        }
        h.push_str("</div>\n");
    }

    // Raw run log table (including any crashes/hangs)
    h.push_str("<div class=\"card\"><h2>Run Execution Log</h2><table><thead><tr><th>#</th><th>Map</th><th>Variant</th><th>Exit</th><th>Phase</th><th>Frames</th><th>Wall (s)</th><th>Notes</th></tr></thead><tbody>\n");
    for r in runs {
        let frames = r.summary.as_ref().map(|s| s.frames).unwrap_or(0);
        let note = if let Some(err) = &r.error_message {
            err.clone()
        } else if !r.taint_reasons.is_empty() {
            r.taint_reasons.join("; ")
        } else {
            "OK".to_string()
        };
        h.push_str(&format!(
            "<tr><td>{}</td><td>{}</td><td>{}</td><td>{}</td><td>{}</td><td>{}</td><td>{:.1}</td><td>{}</td></tr>\n",
            r.run_order_index,
            esc(&r.map_display),
            esc(&r.variant),
            esc(&r.exit_code_hex),
            esc(&r.last_phase),
            frames,
            r.wall_sec,
            esc(&note),
        ));
    }
    h.push_str("</tbody></table></div>\n</div></body></html>\n");
    h
}

fn render_bar_chart_svg(maps: &[MapComparison]) -> String {
    if maps.is_empty() {
        return String::new();
    }
    let max_fps = maps
        .iter()
        .flat_map(|m| [m.retail_avg_fps, m.opti_avg_fps])
        .flatten()
        .fold(60.0f64, f64::max)
        * 1.12;

    let row_h = 44.0;
    let pad_l = 140.0;
    let pad_r = 70.0;
    let width = 960.0;
    let bar_max_w = width - pad_l - pad_r;
    let height = (maps.len() as f64) * row_h + 16.0;

    let mut svg = format!(
        "<svg viewBox=\"0 0 {:.0} {:.0}\" width=\"100%\" style=\"max-height:320px;display:block;\">\n",
        width, height
    );
    for (i, m) in maps.iter().enumerate() {
        let y0 = (i as f64) * row_h + 8.0;
        let r = m.retail_avg_fps.unwrap_or(0.0);
        let o = m.opti_avg_fps.unwrap_or(0.0);
        let rw = (r / max_fps) * bar_max_w;
        let ow = (o / max_fps) * bar_max_w;

        svg.push_str(&format!(
            "<text x=\"{:.1}\" y=\"{:.1}\" fill=\"#ebf0f8\" font-size=\"13\" text-anchor=\"end\">{}</text>\n",
            pad_l - 10.0,
            y0 + 21.0,
            esc(&m.map_display),
        ));
        svg.push_str(&format!(
            "<rect x=\"{:.1}\" y=\"{:.1}\" width=\"{:.1}\" height=\"14\" rx=\"3\" fill=\"#7889a2\"/>\n\
             <text x=\"{:.1}\" y=\"{:.1}\" fill=\"#9aa7ba\" font-size=\"11\">{:.1}</text>\n",
            pad_l, y0 + 2.0, rw.max(2.0), pad_l + rw + 6.0, y0 + 13.0, r
        ));
        svg.push_str(&format!(
            "<rect x=\"{:.1}\" y=\"{:.1}\" width=\"{:.1}\" height=\"14\" rx=\"3\" fill=\"#4cc280\"/>\n\
             <text x=\"{:.1}\" y=\"{:.1}\" fill=\"#4cc280\" font-size=\"11\" font-weight=\"600\">{:.1}</text>\n",
            pad_l, y0 + 19.0, ow.max(2.0), pad_l + ow + 6.0, y0 + 30.0, o
        ));
    }
    svg.push_str("</svg>\n");
    svg
}

fn render_frametime_svg(retail: &[f32], opti: &[f32]) -> String {
    let w = 960.0;
    let h = 140.0;
    let pad_l = 42.0;
    let pad_r = 12.0;
    let pad_t = 10.0;
    let pad_b = 20.0;
    let plot_w = w - pad_l - pad_r;
    let plot_h = h - pad_t - pad_b;

    let max_ms = retail
        .iter()
        .chain(opti.iter())
        .copied()
        .fold(16.6f32, f32::max)
        .min(80.0)
        .max(10.0) as f64;

    let build_poly = |pts: &[f32]| -> String {
        if pts.is_empty() {
            return String::new();
        }
        let n = (pts.len() - 1).max(1) as f64;
        let mut s = String::new();
        for (i, &ms) in pts.iter().enumerate() {
            let x = pad_l + ((i as f64) / n) * plot_w;
            let clamped = (ms as f64).min(max_ms).max(0.0);
            let y = pad_t + plot_h - (clamped / max_ms) * plot_h;
            if i > 0 {
                s.push(' ');
            }
            s.push_str(&format!("{:.1},{:.1}", x, y));
        }
        s
    };

    let y16 = pad_t + plot_h - (16.67f64.min(max_ms) / max_ms) * plot_h;
    format!(
        "<svg viewBox=\"0 0 {:.0} {:.0}\" width=\"100%\" style=\"background:#141921;border:1px solid #2c3645;border-radius:6px;display:block;\">\n\
         <line x1=\"{:.1}\" y1=\"{:.1}\" x2=\"{:.1}\" y2=\"{:.1}\" stroke=\"#2c3645\" stroke-dasharray=\"4,4\"/>\n\
         <text x=\"{:.1}\" y=\"{:.1}\" fill=\"#7889a2\" font-size=\"10\" text-anchor=\"end\">{:.0}ms</text>\n\
         <text x=\"{:.1}\" y=\"{:.1}\" fill=\"#7889a2\" font-size=\"10\" text-anchor=\"end\">16.7</text>\n\
         <text x=\"{:.1}\" y=\"{:.1}\" fill=\"#7889a2\" font-size=\"10\" text-anchor=\"end\">0ms</text>\n\
         <polyline fill=\"none\" stroke=\"#7889a2\" stroke-width=\"1.6\" opacity=\"0.85\" points=\"{}\"/>\n\
         <polyline fill=\"none\" stroke=\"#4cc280\" stroke-width=\"1.8\" points=\"{}\"/>\n\
         </svg>\n",
        w, h,
        pad_l, y16, w - pad_r, y16,
        pad_l - 4.0, pad_t + 9.0, max_ms,
        pad_l - 4.0, y16 + 3.0,
        pad_l - 4.0, pad_t + plot_h,
        build_poly(retail),
        build_poly(opti),
    )
}

fn kpi_card(label: &str, value: &str, cls: &str) -> String {
    format!(
        "<div class=\"card\"><div class=\"kpi-label\">{}</div><div class=\"kpi-val {}\">{}</div></div>\n",
        esc(label),
        cls,
        esc(value),
    )
}

fn delta_class(v: Option<f64>) -> &'static str {
    match v {
        Some(x) if x >= 3.0 => "pos",
        Some(x) if x <= -3.0 => "neg",
        _ => "neutral",
    }
}

fn fmt_fps(v: Option<f64>) -> String {
    v.map(|x| format!("{:.1}", x)).unwrap_or_else(|| "-".to_string())
}

fn fmt_num(v: Option<f64>) -> String {
    v.map(|x| format!("{:.0}", x)).unwrap_or_else(|| "-".to_string())
}

fn fmt_pct(v: Option<f64>) -> String {
    v.map(|x| format!("{:+.1}%", x)).unwrap_or_else(|| "n/a".to_string())
}

fn truncate_str(s: &str, max_chars: usize) -> String {
    s.chars().take(max_chars).collect()
}

fn sanitize_slug(s: &str, max_len: usize) -> String {
    let mut out = String::new();
    let mut prev_us = false;
    for ch in s.chars() {
        if ch.is_ascii_alphanumeric() {
            out.push(ch.to_ascii_lowercase());
            prev_us = false;
        } else if !prev_us && !out.is_empty() {
            out.push('_');
            prev_us = true;
        }
        if out.len() >= max_len {
            break;
        }
    }
    out.trim_matches('_').to_string()
}

fn esc(s: &str) -> String {
    s.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
        .replace('"', "&quot;")
}
