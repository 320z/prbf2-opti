use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use crate::analysis::{
    analyze_frames_csv, build_suite_comparison, parse_load_time_sec, RawHookSummary,
    SingleRunOutcome, SuiteComparison,
};
use crate::detect::InstallInspection;
use crate::manifest::{HotzoneSpec, PreparedAssets};
use crate::staging::{BenchStage, RunVariant};
use crate::sysinfo::{ResolvedVideoMode, SystemInfo};
use crate::visual::{compare_frames, downscale_rgb, encode_png, read_bmp, VisualCheckResult};

#[derive(Debug, Clone)]
pub struct RunPlanConfig {
    pub pr_dir: PathBuf,
    pub output_root: PathBuf,
    pub video_mode: ResolvedVideoMode,
    pub repeats: u32, // 1 = alternating A/B per map; 2 = interleaved A/B/B/A per map
    pub target_fps: u32,
    pub capture_screenshots: bool,
    /// Optional explicit max_frames override (0 = auto from hotzone cam track)
    pub max_frames_override: u32,
    /// Optional Wine settings for Linux testing
    #[allow(dead_code)]
    pub wine_bin: Option<PathBuf>,
    #[allow(dead_code)]
    pub wineserver_bin: Option<PathBuf>,
    #[allow(dead_code)]
    pub wine_prefix: Option<PathBuf>,
}

#[derive(Debug, Clone)]
pub enum RunnerProgress {
    Log(String),
    StepStarted {
        step_index: usize,
        total_steps: usize,
        map_display: String,
        variant_display: String,
        repeat: u32,
    },
    PhaseUpdate {
        phase: String,
        progress: u32,
        total: u32,
        elapsed_sec: f64,
    },
    StepFinished(SingleRunOutcome),
}

pub struct SuiteExecutionResult {
    pub runs: Vec<SingleRunOutcome>,
    pub comparison: SuiteComparison,
    pub visual_thumbs: BTreeMap<String, Vec<u8>>, // filename -> PNG bytes
    pub session_dir: PathBuf,
    pub cancelled: bool,
}

#[derive(Debug, Clone)]
struct ScheduledRun {
    map_idx: usize,
    variant: RunVariant,
    repeat: u32,
}

fn build_schedule(num_maps: usize, repeats: u32) -> Vec<ScheduledRun> {
    let mut plan = Vec::new();
    let reps = repeats.max(1);
    for map_idx in 0..num_maps {
        for r in 0..reps {
            // Alternate A->B and B->A across maps and repeats to cancel thermal & OS page-cache drift
            let flip = ((map_idx + r as usize) % 2) == 1;
            let pair = if flip {
                [RunVariant::OptiFullstack, RunVariant::Retail]
            } else {
                [RunVariant::Retail, RunVariant::OptiFullstack]
            };
            for v in pair {
                plan.push(ScheduledRun {
                    map_idx,
                    variant: v,
                    repeat: r + 1,
                });
            }
        }
    }
    plan
}

pub fn execute_benchmark_suite<F: FnMut(RunnerProgress)>(
    cfg: &RunPlanConfig,
    sys: &SystemInfo,
    inspect: &InstallInspection,
    assets: &PreparedAssets,
    cancel: Arc<AtomicBool>,
    mut on_progress: F,
) -> Result<SuiteExecutionResult, String> {
    let ts = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let session_dir = cfg.output_root.join(format!("pr_bench_session_{}", ts));
    fs::create_dir_all(&session_dir)
        .map_err(|e| format!("Failed creating session dir {}: {}", session_dir.display(), e))?;

    on_progress(RunnerProgress::Log(format!(
        "Creating isolated non-destructive staging workspace inside {}...",
        cfg.pr_dir.display()
    )));
    let stage = BenchStage::create(&cfg.pr_dir, inspect, assets)?;

    // Determine where seeded Video.con/Profile.con live
    #[cfg(windows)]
    let effective_docs_dir = stage.docs_dir.clone();
    #[cfg(not(windows))]
    let effective_docs_dir = resolve_linux_wine_docs(cfg.wine_prefix.as_deref())
        .unwrap_or_else(|| stage.docs_dir.clone());

    stage.seed_profile(
        &effective_docs_dir,
        cfg.video_mode.width,
        cfg.video_mode.height,
    )?;

    #[cfg(windows)]
    suppress_windows_error_dialogs();

    let schedule = build_schedule(assets.maps.len(), cfg.repeats);
    let total_steps = schedule.len();
    let mut runs: Vec<SingleRunOutcome> = Vec::with_capacity(total_steps);
    let mut cancelled = false;

    for (idx, item) in schedule.iter().enumerate() {
        if cancel.load(Ordering::Relaxed) {
            cancelled = true;
            on_progress(RunnerProgress::Log("Benchmark cancelled by user.".to_string()));
            break;
        }

        let map = &assets.maps[item.map_idx];
        let run_label = format!(
            "{}_{}_r{}",
            map.id,
            item.variant.slug(),
            item.repeat
        );
        let run_out_dir = session_dir.join("runs").join(&run_label);
        fs::create_dir_all(&run_out_dir)
            .map_err(|e| format!("Failed creating run dir: {}", e))?;

        on_progress(RunnerProgress::StepStarted {
            step_index: idx + 1,
            total_steps,
            map_display: map.display_name.clone(),
            variant_display: item.variant.display().to_string(),
            repeat: item.repeat,
        });

        let outcome = run_single_timedemo(
            cfg,
            sys,
            inspect,
            assets,
            &stage,
            &effective_docs_dir,
            map,
            item.variant,
            item.repeat,
            (idx + 1) as u32,
            &run_label,
            &run_out_dir,
            &cancel,
            &mut on_progress,
        );

        on_progress(RunnerProgress::StepFinished(outcome.clone()));
        runs.push(outcome);

        // Short thermal/process settle cooldown between runs
        if idx + 1 < total_steps && !cancel.load(Ordering::Relaxed) {
            for _ in 0..25 {
                if cancel.load(Ordering::Relaxed) {
                    break;
                }
                thread::sleep(Duration::from_millis(100));
            }
        }
    }

    // Visual sanity comparison + compact PNG thumbnails for Retail vs Opti per map
    let mut visual_by_map: BTreeMap<String, Vec<VisualCheckResult>> = BTreeMap::new();
    let mut visual_thumbs: BTreeMap<String, Vec<u8>> = BTreeMap::new();

    if cfg.capture_screenshots {
        on_progress(RunnerProgress::Log(
            "Running Retail vs Opti visual sanity check & generating thumbnails...".to_string(),
        ));
        for map in &assets.maps {
            let r_run = runs
                .iter()
                .find(|r| r.map_id == map.id && r.variant == "retail" && !r.screenshot_paths.is_empty());
            let o_run = runs
                .iter()
                .find(|r| r.map_id == map.id && r.variant == "opti" && !r.screenshot_paths.is_empty());

            if let (Some(rr), Some(or)) = (r_run, o_run) {
                let mut checks = Vec::new();
                for (frame_idx, r_bmp) in &rr.screenshot_paths {
                    let Some((_, o_bmp)) = or.screenshot_paths.iter().find(|(f, _)| f == frame_idx) else {
                        continue;
                    };
                    if let (Ok(r_img), Ok(o_img)) = (read_bmp(r_bmp), read_bmp(o_bmp)) {
                        let mut chk = compare_frames(*frame_idx, &r_img, &o_img);
                        // Generate compact 480px PNG thumbnails (~40-80 KB each) for the first frame or any anomaly
                        if checks.is_empty() || chk.anomaly_detected {
                            let r_thumb = downscale_rgb(&r_img, 480);
                            let o_thumb = downscale_rgb(&o_img, 480);
                            if let (Ok(r_png), Ok(o_png)) = (encode_png(&r_thumb), encode_png(&o_thumb)) {
                                let rn = format!("{}_f{}_retail.png", map.id, frame_idx);
                                let on = format!("{}_f{}_opti.png", map.id, frame_idx);
                                visual_thumbs.insert(rn.clone(), r_png);
                                visual_thumbs.insert(on.clone(), o_png);
                                chk.retail_thumb_png_name = Some(rn);
                                chk.opti_thumb_png_name = Some(on);
                            }
                        }
                        checks.push(chk);
                    }
                }
                if !checks.is_empty() {
                    visual_by_map.insert(map.id.clone(), checks);
                }
            }
        }
    }

    // Explicitly clean up staging workspace now
    stage.cleanup();

    let comparison = build_suite_comparison(&runs, &visual_by_map);

    Ok(SuiteExecutionResult {
        runs,
        comparison,
        visual_thumbs,
        session_dir,
        cancelled,
    })
}

#[allow(clippy::too_many_arguments)]
fn run_single_timedemo<F: FnMut(RunnerProgress)>(
    cfg: &RunPlanConfig,
    sys: &SystemInfo,
    inspect: &InstallInspection,
    assets: &PreparedAssets,
    stage: &BenchStage,
    docs_dir: &Path,
    map: &HotzoneSpec,
    variant: RunVariant,
    repeat: u32,
    run_order_index: u32,
    run_label: &str,
    run_out_dir: &Path,
    cancel: &Arc<AtomicBool>,
    on_progress: &mut F,
) -> SingleRunOutcome {
    let started = Instant::now();
    let fps = cfg.target_fps.max(30);
    let fps_scale = (fps as f64) / 30.0;
    let skip_render = ((map.skip_ticks_to_cam as f64) * fps_scale).round() as u32;
    let warmup = (150.0 * fps_scale).round() as u32;
    let auto_max = ((map.cam_samples as f64) * fps_scale).round() as i64
        - (warmup as i64)
        - (15.0 * fps_scale).round() as i64;
    let max_frames = if cfg.max_frames_override > 0 {
        cfg.max_frames_override
    } else {
        auto_max.max(300) as u32
    };

    // Configure Retail vs Opti DLLs in staging
    let (opt_dll, qol_dll) = match stage.configure_variant(variant, &cfg.pr_dir, inspect, assets) {
        Ok(pair) => pair,
        Err(e) => {
            return failed_outcome(
                map,
                variant,
                repeat,
                run_order_index,
                run_label,
                run_out_dir,
                "stage_setup",
                -1,
                false,
                false,
                started.elapsed().as_secs_f64(),
                e,
            );
        }
    };

    if let Err(e) = stage.apply_demo_layer(&map.id) {
        return failed_outcome(
            map,
            variant,
            repeat,
            run_order_index,
            run_label,
            run_out_dir,
            "stage_layer",
            -1,
            false,
            false,
            started.elapsed().as_secs_f64(),
            e,
        );
    }

    let con_rel = match stage.stage_demo_run(
        map,
        run_label,
        cfg.video_mode.width,
        cfg.video_mode.height,
        fps,
    ) {
        Ok(p) => p,
        Err(e) => {
            return failed_outcome(
                map,
                variant,
                repeat,
                run_order_index,
                run_label,
                run_out_dir,
                "stage_demo",
                -1,
                false,
                false,
                started.elapsed().as_secs_f64(),
                e,
            );
        }
    };

    let launch_epoch_ms = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);

    // Pick 2 deterministic mid-run frames for visual sanity comparison
    let ss_f1 = (max_frames / 3).max(60);
    let ss_f2 = ((max_frames * 2) / 3).max(ss_f1 + 60);
    let ss_frames_str = if cfg.capture_screenshots {
        format!("{},{}", ss_f1, ss_f2)
    } else {
        String::new()
    };

    let mut cmd = build_game_command(
        cfg,
        stage,
        docs_dir,
        run_out_dir,
        run_label,
        &con_rel,
        skip_render,
        warmup,
        max_frames,
        launch_epoch_ms,
        opt_dll.as_deref(),
        qol_dll.as_deref(),
        &ss_frames_str,
    );

    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            return failed_outcome(
                map,
                variant,
                repeat,
                run_order_index,
                run_label,
                run_out_dir,
                "spawn",
                -1,
                false,
                false,
                started.elapsed().as_secs_f64(),
                format!("Failed spawning PRBF2.exe: {}", e),
            );
        }
    };

    // Phase-aware watchdog loop + external memory polling + hang minidump
    let phase_file = run_out_dir.join("prbench_phase.txt");
    let mut last_phase = "startup".to_string();
    let mut last_phase_change = Instant::now();
    let mut last_progress_val = 0u32;
    let mut last_progress_tick = Instant::now();
    let mut peak_private_mb_external = 0.0f64;
    let mut hung = false;
    let mut exit_code: i32 = -1;

    loop {
        if cancel.load(Ordering::Relaxed) {
            let _ = child.kill();
            let _ = child.wait();
            return failed_outcome(
                map,
                variant,
                repeat,
                run_order_index,
                run_label,
                run_out_dir,
                &last_phase,
                -2,
                false,
                false,
                started.elapsed().as_secs_f64(),
                "Cancelled by user".to_string(),
            );
        }

        if let Some(mem_mb) = poll_child_private_mb(&child) {
            if mem_mb > peak_private_mb_external {
                peak_private_mb_external = mem_mb;
            }
        }

        if let Some((ph, prog, tot)) = read_phase_file(&phase_file) {
            if ph != last_phase {
                last_phase = ph.clone();
                last_phase_change = Instant::now();
                last_progress_val = prog;
                last_progress_tick = Instant::now();
            } else if prog != last_progress_val {
                last_progress_val = prog;
                last_progress_tick = Instant::now();
            }
            on_progress(RunnerProgress::PhaseUpdate {
                phase: ph,
                progress: prog,
                total: tot,
                elapsed_sec: started.elapsed().as_secs_f64(),
            });
        } else {
            on_progress(RunnerProgress::PhaseUpdate {
                phase: last_phase.clone(),
                progress: 0,
                total: 0,
                elapsed_sec: started.elapsed().as_secs_f64(),
            });
        }

        match child.try_wait() {
            Ok(Some(status)) => {
                exit_code = status.code().unwrap_or(-1);
                break;
            }
            Ok(None) => {}
            Err(_) => {
                break;
            }
        }

        // Phase-specific hang timeouts (generous enough for HDDs & older CPUs, tight enough to catch deadlocks)
        let stall_limit_sec: u64 = match last_phase.as_str() {
            "startup" | "loading" => 150,
            "fast_forward" => 210,
            "warmup" => 90,
            "recording" => 150,
            "finished" => 30,
            _ => 150,
        };
        let idle_sec = last_progress_tick
            .elapsed()
            .min(last_phase_change.elapsed())
            .as_secs();
        let total_sec = started.elapsed().as_secs();
        if idle_sec > stall_limit_sec || total_sec > 540 {
            hung = true;
            on_progress(RunnerProgress::Log(format!(
                "WATCHDOG: {} stalled in phase '{}' ({}s idle / {}s total) — capturing hang dump and terminating...",
                run_label, last_phase, idle_sec, total_sec
            )));
            #[cfg(windows)]
            {
                let dump_path = run_out_dir.join("pr_bench_hang.dmp");
                let _ = write_external_minidump(child.id(), &dump_path);
            }
            let _ = child.kill();
            let _ = child.wait();
            exit_code = -999;
            break;
        }

        thread::sleep(Duration::from_millis(400));
    }

    // Harvest runtime DLL logs & crash artifacts from staging into this run's output directory
    let mut crash_dump_captured = run_out_dir.join("pr_bench_hang.dmp").is_file();
    for fname in [
        "pr_opti.log",
        "pr_qol.log",
        "pr_opti_crash.log",
        "pr_opti_crash.dmp",
        "timedemo_report.txt",
    ] {
        let src = stage.stage_dir.join(fname);
        if src.is_file() {
            let dst = run_out_dir.join(fname);
            let _ = fs::copy(&src, &dst);
            if fname.ends_with(".dmp") {
                crash_dump_captured = true;
            }
        }
    }

    let summary_path = run_out_dir.join("prbench_summary.json");
    let csv_path = run_out_dir.join("prbench_frames.csv");
    let load_log_path = run_out_dir.join("prbench_load.log");

    let summary: Option<RawHookSummary> = fs::read_to_string(&summary_path)
        .ok()
        .and_then(|txt| serde_json::from_str(&txt).ok());

    let (stutter_gt33ms, stutter_gt50ms, fps_cap_detected, frametime_sparkline_ms) =
        analyze_frames_csv(&csv_path);
    let load_time_sec = parse_load_time_sec(&load_log_path);

    let crashed = !hung
        && (exit_code != 0
            || run_out_dir.join("pr_opti_crash.log").is_file()
            || run_out_dir.join("pr_opti_crash.dmp").is_file()
            || summary.is_none());

    let succeeded = !hung && !crashed && summary.as_ref().is_some_and(|s| s.frames >= 60);

    // Taint evaluation
    let mut taint_reasons = Vec::new();
    if sys.on_battery {
        taint_reasons.push("Running on laptop battery power".to_string());
    }
    if let Some(cap) = fps_cap_detected {
        taint_reasons.push(format!(
            "Flat FPS ceiling detected (~{} FPS — possible VSync/RTSS/driver limiter)",
            cap
        ));
    }
    if let Some(s) = &summary {
        if s.unfocused_frames > 0 {
            taint_reasons.push(format!(
                "Game window lost focus for {} frames",
                s.unfocused_frames
            ));
        }
        if s.present_errors > 0 {
            taint_reasons.push(format!("{} D3D9 Present() errors", s.present_errors));
        }
        if s.assert_count > 0 {
            taint_reasons.push(format!("{} BF2 Error asserts auto-continued", s.assert_count));
        }
        if s.device_reset_errors > 0 {
            taint_reasons.push(format!("{} D3D9 Reset() errors", s.device_reset_errors));
        }
        if s.frames < 60 {
            taint_reasons.push(format!("Too few recorded frames ({})", s.frames));
        }
    }
    if hung {
        taint_reasons.push(format!("Process hung in phase '{}'", last_phase));
    } else if crashed {
        taint_reasons.push(format!(
            "Process crashed (exit=0x{:08X}, phase='{}')",
            exit_code as u32, last_phase
        ));
    }

    // Collect captured BMP screenshots (`shot_<label>_f<frame>_<idx>.bmp` -> keyed by shot slot 0, 1, ...)
    let mut screenshot_paths = Vec::new();
    if cfg.capture_screenshots {
        if let Ok(entries) = fs::read_dir(run_out_dir) {
            for e in entries.flatten() {
                let p = e.path();
                if let Some(name) = p.file_name().and_then(|s| s.to_str()) {
                    if name.starts_with("shot_") && name.ends_with(".bmp") {
                        let stem = name.trim_end_matches(".bmp");
                        let slot = stem
                            .rsplit('_')
                            .next()
                            .and_then(|s| s.parse::<u32>().ok())
                            .unwrap_or(0);
                        screenshot_paths.push((slot, p));
                    }
                }
            }
            screenshot_paths.sort_by_key(|(slot, _)| *slot);
        }
    }

    let error_message = if hung {
        Some(format!("Hung in phase '{}'", last_phase))
    } else if crashed {
        Some(format!(
            "Exited with code {} (0x{:08X}) in phase '{}'",
            exit_code, exit_code as u32, last_phase
        ))
    } else {
        None
    };

    SingleRunOutcome {
        map_id: map.id.clone(),
        map_display: map.display_name.clone(),
        variant: variant.slug().to_string(),
        repeat_index: repeat,
        run_order_index,
        label: run_label.to_string(),
        succeeded,
        crashed,
        hung,
        exit_code,
        exit_code_hex: format!("0x{:08X}", exit_code as u32),
        last_phase,
        wall_sec: (started.elapsed().as_secs_f64() * 10.0).round() / 10.0,
        load_time_sec,
        stutter_gt33ms,
        stutter_gt50ms,
        fps_cap_detected,
        tainted: !taint_reasons.is_empty(),
        taint_reasons,
        crash_dump_captured,
        error_message,
        peak_private_mb_external: (peak_private_mb_external * 10.0).round() / 10.0,
        summary,
        frametime_sparkline_ms,
        out_dir: run_out_dir.to_path_buf(),
        screenshot_paths,
    }
}

#[allow(clippy::too_many_arguments)]
fn build_game_command(
    cfg: &RunPlanConfig,
    stage: &BenchStage,
    docs_dir: &Path,
    run_out_dir: &Path,
    run_label: &str,
    con_rel: &str,
    skip_render: u32,
    warmup: u32,
    max_frames: u32,
    launch_epoch_ms: u64,
    opt_dll: Option<&Path>,
    qol_dll: Option<&Path>,
    ss_frames_str: &str,
) -> Command {
    let exe_path = stage.stage_dir.join("PRBF2.exe");
    let game_args = vec![
        "+modPath".to_string(),
        "mods/pr".to_string(),
        "+multi".to_string(),
        "1".to_string(),
        "+restart".to_string(),
        "1".to_string(),
        "+fullscreen".to_string(),
        "0".to_string(),
        "+szx".to_string(),
        cfg.video_mode.width.to_string(),
        "+szy".to_string(),
        cfg.video_mode.height.to_string(),
        "+demo".to_string(),
        con_rel.to_string(),
    ];

    #[cfg(windows)]
    let (mut cmd, to_guest_path): (Command, Box<dyn Fn(&Path) -> String>) = {
        let mut c = Command::new(&exe_path);
        c.args(&game_args);
        (c, Box::new(|p: &Path| p.display().to_string()))
    };

    #[cfg(not(windows))]
    let (mut cmd, to_guest_path): (Command, Box<dyn Fn(&Path) -> String>) = {
        let wine = cfg
            .wine_bin
            .clone()
            .unwrap_or_else(|| PathBuf::from("/usr/bin/wine"));
        let mut c = Command::new(wine);
        c.arg(&exe_path);
        c.args(&game_args);
        if let Some(pfx) = &cfg.wine_prefix {
            c.env("WINEPREFIX", pfx);
        } else if let Some(home) = dirs::home_dir() {
            let bench_pfx = home.join(".local/share/pr-bench/winepfx");
            if bench_pfx.is_dir() {
                c.env("WINEPREFIX", bench_pfx);
            }
        }
        if let Some(ws) = &cfg.wineserver_bin {
            c.env("WINESERVER", ws);
        } else if let Some(home) = dirs::home_dir() {
            let prfix = home.join(".local/bin/wineserver-prfix");
            if prfix.is_file() {
                c.env("WINESERVER", prfix);
            }
        }
        c.env(
            "WINEDLLOVERRIDES",
            "d3d9=n,b;d3dx9_24=n,b;d3dx9_43=n,b;d3dcompiler_43=n,b",
        );
        (
            c,
            Box::new(|p: &Path| {
                let s = p.display().to_string().replace('/', "\\");
                format!("Z:{}", s)
            }),
        )
    };

    cmd.current_dir(&stage.stage_dir);
    cmd.stdout(Stdio::null());
    cmd.stderr(Stdio::null());

    // Tell Windows not to DWM-bitmap-scale PRBF2.exe on 125%/150% DPI laptops
    cmd.env("__COMPAT_LAYER", "HIGHDPIAWARE");
    cmd.env("PRBENCH_DPI_AWARE", "1");
    cmd.env(
        "PRBENCH_BORDERLESS",
        if cfg.video_mode.borderless { "1" } else { "0" },
    );
    cmd.env("PRBENCH_FORCE_VSYNC_OFF", "1");
    cmd.env("PRBENCH_DOCS_DIR", to_guest_path(docs_dir));
    cmd.env("PRBENCH_OVERLAY", "0");
    cmd.env("PRBENCH_CPU_PROFILE", "1");
    cmd.env("PRBENCH_LOAD_PROFILE", "1");
    cmd.env("PRBENCH_LAUNCH_EPOCH_MS", launch_epoch_ms.to_string());
    cmd.env("PRBENCH_AUTO_JOIN", "1");
    cmd.env("PRBENCH_HIDE_HUD", "1");
    cmd.env("PRBENCH_HIDE_CURSOR", "1");
    cmd.env("PRBENCH_AUTO_RECORD", "1");
    cmd.env("PRBENCH_SKIP_RENDER_FRAMES", skip_render.to_string());
    cmd.env("PRBENCH_WARMUP_FRAMES", warmup.to_string());
    cmd.env("PRBENCH_MAX_FRAMES", max_frames.to_string());
    cmd.env("PRBENCH_MIN_3D_DC", "100");
    cmd.env("PRBENCH_OUT_DIR", to_guest_path(run_out_dir));
    cmd.env("PRBENCH_LABEL", run_label);
    if !ss_frames_str.is_empty() {
        cmd.env("PRBENCH_SCREENSHOT_FRAMES", ss_frames_str);
    }

    if let Some(p) = opt_dll {
        cmd.env("PRBENCH_OPT_DLL", to_guest_path(p));
    } else {
        cmd.env_remove("PRBENCH_OPT_DLL");
    }
    if let Some(p) = qol_dll {
        cmd.env("PRBENCH_QOL_DLL", to_guest_path(p));
    } else {
        cmd.env_remove("PRBENCH_QOL_DLL");
    }

    cmd
}

#[allow(clippy::too_many_arguments)]
fn failed_outcome(
    map: &HotzoneSpec,
    variant: RunVariant,
    repeat: u32,
    run_order_index: u32,
    run_label: &str,
    run_out_dir: &Path,
    phase: &str,
    exit_code: i32,
    crashed: bool,
    hung: bool,
    wall_sec: f64,
    err: String,
) -> SingleRunOutcome {
    SingleRunOutcome {
        map_id: map.id.clone(),
        map_display: map.display_name.clone(),
        variant: variant.slug().to_string(),
        repeat_index: repeat,
        run_order_index,
        label: run_label.to_string(),
        succeeded: false,
        crashed,
        hung,
        exit_code,
        exit_code_hex: format!("0x{:08X}", exit_code as u32),
        last_phase: phase.to_string(),
        wall_sec,
        load_time_sec: None,
        stutter_gt33ms: 0,
        stutter_gt50ms: 0,
        fps_cap_detected: None,
        tainted: true,
        taint_reasons: vec![err.clone()],
        crash_dump_captured: false,
        error_message: Some(err),
        peak_private_mb_external: 0.0,
        summary: None,
        frametime_sparkline_ms: Vec::new(),
        out_dir: run_out_dir.to_path_buf(),
        screenshot_paths: Vec::new(),
    }
}

fn read_phase_file(path: &Path) -> Option<(String, u32, u32)> {
    let txt = fs::read_to_string(path).ok()?;
    let mut phase = String::new();
    let mut progress = 0u32;
    let mut total = 0u32;
    for tok in txt.split_whitespace() {
        if let Some(v) = tok.strip_prefix("phase=") {
            phase = v.to_string();
        } else if let Some(v) = tok.strip_prefix("progress=") {
            progress = v.parse().unwrap_or(0);
        } else if let Some(v) = tok.strip_prefix("total=") {
            total = v.parse().unwrap_or(0);
        }
    }
    if phase.is_empty() {
        None
    } else {
        Some((phase, progress, total))
    }
}

#[cfg(not(windows))]
fn resolve_linux_wine_docs(explicit_pfx: Option<&Path>) -> Option<PathBuf> {
    let pfx = explicit_pfx.map(|p| p.to_path_buf()).or_else(|| {
        dirs::home_dir().map(|h| h.join(".local/share/pr-bench/winepfx"))
    })?;
    let user = std::env::var("USER").unwrap_or_else(|_| "user".to_string());
    let docs = pfx.join("drive_c/users").join(user).join("Documents");
    if pfx.is_dir() {
        Some(docs)
    } else {
        None
    }
}

#[cfg(windows)]
fn suppress_windows_error_dialogs() {
    #[link(name = "kernel32")]
    extern "system" {
        fn SetErrorMode(u_mode: u32) -> u32;
    }
    const SEM_FAILCRITICALERRORS: u32 = 0x0001;
    const SEM_NOGPFAULTERRORBOX: u32 = 0x0002;
    unsafe {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    }
}

#[cfg(windows)]
fn poll_child_private_mb(child: &Child) -> Option<f64> {
    use std::os::windows::io::AsRawHandle;

    #[repr(C)]
    struct ProcessMemoryCountersEx {
        cb: u32,
        page_fault_count: u32,
        peak_working_set_size: usize,
        working_set_size: usize,
        quota_peak_paged_pool_usage: usize,
        quota_paged_pool_usage: usize,
        quota_peak_non_paged_pool_usage: usize,
        quota_non_paged_pool_usage: usize,
        pagefile_usage: usize,
        peak_pagefile_usage: usize,
        private_usage: usize,
    }

    #[link(name = "psapi")]
    extern "system" {
        fn GetProcessMemoryInfo(
            process: *mut core::ffi::c_void,
            ppsmem_counters: *mut ProcessMemoryCountersEx,
            cb: u32,
        ) -> i32;
    }

    unsafe {
        let mut pmc: ProcessMemoryCountersEx = std::mem::zeroed();
        pmc.cb = std::mem::size_of::<ProcessMemoryCountersEx>() as u32;
        if GetProcessMemoryInfo(child.as_raw_handle(), &mut pmc, pmc.cb) != 0 {
            let bytes = pmc.private_usage.max(pmc.peak_pagefile_usage);
            return Some((bytes as f64) / (1024.0 * 1024.0));
        }
    }
    None
}

#[cfg(not(windows))]
fn poll_child_private_mb(_child: &Child) -> Option<f64> {
    None
}

/// Out-of-process `MiniDumpWriteDump` via dynamic `dbghelp.dll` to capture all-thread deadlock state on hang.
#[cfg(windows)]
fn write_external_minidump(pid: u32, dump_path: &Path) -> bool {
    use std::ffi::CString;
    use std::os::windows::io::AsRawHandle;

    #[link(name = "kernel32")]
    extern "system" {
        fn OpenProcess(access: u32, inherit: i32, pid: u32) -> *mut core::ffi::c_void;
        fn CloseHandle(h: *mut core::ffi::c_void) -> i32;
        fn LoadLibraryA(name: *const i8) -> *mut core::ffi::c_void;
        fn GetProcAddress(hmod: *mut core::ffi::c_void, name: *const i8) -> *mut core::ffi::c_void;
    }

    type FnMiniDumpWriteDump = unsafe extern "system" fn(
        *mut core::ffi::c_void,
        u32,
        *mut core::ffi::c_void,
        u32,
        *mut core::ffi::c_void,
        *mut core::ffi::c_void,
        *mut core::ffi::c_void,
    ) -> i32;

    const PROCESS_QUERY_INFORMATION: u32 = 0x0400;
    const PROCESS_VM_READ: u32 = 0x0010;
    const PROCESS_DUP_HANDLE: u32 = 0x0040;

    let Ok(file) = fs::File::create(dump_path) else {
        return false;
    };

    unsafe {
        let dll = CString::new("dbghelp.dll").unwrap();
        let sym = CString::new("MiniDumpWriteDump").unwrap();
        let hmod = LoadLibraryA(dll.as_ptr());
        if hmod.is_null() {
            return false;
        }
        let proc_ptr = GetProcAddress(hmod, sym.as_ptr());
        if proc_ptr.is_null() {
            return false;
        }
        let write_dump: FnMiniDumpWriteDump = std::mem::transmute(proc_ptr);
        let hproc = OpenProcess(
            PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE,
            0,
            pid,
        );
        if hproc.is_null() {
            return false;
        }
        // MiniDumpWithThreadInfo (0x1000) | MiniDumpNormal (0x0)
        let ok = write_dump(
            hproc,
            pid,
            file.as_raw_handle(),
            0x0000_1000,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            std::ptr::null_mut(),
        );
        CloseHandle(hproc);
        ok != 0
    }
}
