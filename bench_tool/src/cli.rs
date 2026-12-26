use std::path::PathBuf;
use std::sync::atomic::AtomicBool;
use std::sync::Arc;

use crate::constants::{APP_NAME, APP_VERSION, CURATED_MAPS, DEFAULT_BENCH_SUITE_TAG, DEFAULT_GITHUB_REPO};
use crate::detect::{discover_pr_installs, inspect_install_dir};
use crate::manifest::{prepare_assets, AssetSourceConfig};
use crate::report::export_results;
use crate::runner::{execute_benchmark_suite, RunPlanConfig, RunnerProgress};
use crate::sysinfo::{collect_system_info, resolve_video_mode, ResolutionChoice};

#[derive(Debug, Default)]
pub struct CliOptions {
    pub headless: bool,
    pub show_help: bool,
    pub show_version: bool,
    pub dry_run: bool,
    pub pr_dir: Option<PathBuf>,
    pub suite: String, // "quick" | "full"
    pub maps: Vec<String>,
    pub repeats: u32,
    pub res: ResolutionChoice,
    pub target_fps: u32,
    pub max_frames: u32,
    pub no_screenshots: bool,
    pub repo: String,
    pub suite_tag: String,
    pub local_runtime: Option<PathBuf>,
    pub local_suite: Option<PathBuf>,
    pub out_dir: Option<PathBuf>,
    pub wine_bin: Option<PathBuf>,
    pub wineserver_bin: Option<PathBuf>,
    pub wine_prefix: Option<PathBuf>,
}

impl Default for ResolutionChoice {
    fn default() -> Self {
        Self::Auto
    }
}

pub fn parse_args(args: &[String]) -> Result<CliOptions, String> {
    let mut opts = CliOptions {
        suite: "quick".to_string(),
        repeats: 1,
        res: ResolutionChoice::Auto,
        target_fps: 60,
        repo: std::env::var("PR_BENCH_REPO").unwrap_or_else(|_| DEFAULT_GITHUB_REPO.to_string()),
        suite_tag: std::env::var("PR_BENCH_SUITE_TAG")
            .unwrap_or_else(|_| DEFAULT_BENCH_SUITE_TAG.to_string()),
        ..Default::default()
    };

    let mut i = 1usize;
    while i < args.len() {
        let a = args[i].as_str();
        let next_val = |idx: &mut usize, flag: &str| -> Result<String, String> {
            *idx += 1;
            if *idx >= args.len() {
                return Err(format!("Missing value for {}", flag));
            }
            Ok(args[*idx].clone())
        };

        match a {
            "-h" | "--help" => opts.show_help = true,
            "-V" | "--version" => opts.show_version = true,
            "--no-gui" | "--cli" | "--headless" => opts.headless = true,
            "--dry-run" => {
                opts.headless = true;
                opts.dry_run = true;
            }
            "--pr-dir" => opts.pr_dir = Some(PathBuf::from(next_val(&mut i, a)?)),
            "--suite" => {
                opts.headless = true;
                opts.suite = next_val(&mut i, a)?.to_ascii_lowercase();
            }
            "--maps" => {
                opts.headless = true;
                let v = next_val(&mut i, a)?;
                opts.maps = v
                    .split(',')
                    .map(|s| s.trim().to_string())
                    .filter(|s| !s.is_empty())
                    .collect();
            }
            "--repeats" => {
                opts.repeats = next_val(&mut i, a)?
                    .parse::<u32>()
                    .map_err(|_| "Invalid --repeats integer".to_string())?
                    .clamp(1, 5);
            }
            "--res" => {
                let v = next_val(&mut i, a)?.to_ascii_lowercase();
                opts.res = match v.as_str() {
                    "auto" => ResolutionChoice::Auto,
                    "720" | "720p" | "1280x720" => ResolutionChoice::R720p,
                    "1080" | "1080p" | "1920x1080" => ResolutionChoice::R1080p,
                    "1440" | "1440p" | "2560x1440" => ResolutionChoice::R1440p,
                    "native" => ResolutionChoice::Native,
                    _ => return Err(format!("Unsupported --res '{}'", v)),
                };
            }
            "--fps" => {
                opts.target_fps = next_val(&mut i, a)?
                    .parse::<u32>()
                    .map_err(|_| "Invalid --fps integer".to_string())?
                    .clamp(30, 120);
            }
            "--max-frames" => {
                opts.max_frames = next_val(&mut i, a)?
                    .parse::<u32>()
                    .map_err(|_| "Invalid --max-frames integer".to_string())?;
            }
            "--no-screenshots" => opts.no_screenshots = true,
            "--repo" => opts.repo = next_val(&mut i, a)?,
            "--suite-tag" => opts.suite_tag = next_val(&mut i, a)?,
            "--local-runtime" => opts.local_runtime = Some(PathBuf::from(next_val(&mut i, a)?)),
            "--local-suite" => opts.local_suite = Some(PathBuf::from(next_val(&mut i, a)?)),
            "--out" => opts.out_dir = Some(PathBuf::from(next_val(&mut i, a)?)),
            "--wine" => opts.wine_bin = Some(PathBuf::from(next_val(&mut i, a)?)),
            "--wineserver" => opts.wineserver_bin = Some(PathBuf::from(next_val(&mut i, a)?)),
            "--wine-prefix" => opts.wine_prefix = Some(PathBuf::from(next_val(&mut i, a)?)),
            other => return Err(format!("Unknown argument: {} (try --help)", other)),
        }
        i += 1;
    }

    Ok(opts)
}

pub fn print_help() {
    println!(
        "{} v{} — Standalone PR:BF2 Retail vs PR Opti Fullstack Benchmark Tool\n\n\
         USAGE:\n\
           pr-opti-bench [OPTIONS]\n\n\
         OPTIONS:\n\
           --no-gui                 Run headlessly in terminal (no GUI window)\n\
           --dry-run                Detect system/PR install, resolve assets, and print plan only\n\
           --pr-dir <PATH>          Path to PR:BF2 installation folder (auto-detected if omitted)\n\
           --suite <quick|full>     Benchmark preset: quick=3 maps (~55MB), full=5 maps (~107MB)\n\
           --maps <id1,id2,...>     Explicit comma-separated hotzone map IDs\n\
           --repeats <1..5>         Repeats per map (1=alternating A/B, 2=ABBA; default 1)\n\
           --res <auto|720p|1080p|1440p|native>\n\
                                    Resolution mode (default: auto)\n\
           --max-frames <N>         Override recorded frames per run (0=auto full hotzone track)\n\
           --no-screenshots         Skip visual sanity screenshots\n\
           --repo <owner/repo>      GitHub repo slug (default: {})\n\
           --suite-tag <tag>        GitHub release tag hosting bench_manifest.json (default: {})\n\
           --local-runtime <DIR>    Use local runtime/build directory instead of downloading\n\
           --local-suite <DIR>      Use local bench/ directory (or packaged suite) instead of downloading\n\
           --out <DIR>              Output directory for HTML report & telemetry ZIP\n\
           --wine <PATH>            (Linux) Override wine executable\n\
           --wineserver <PATH>      (Linux) Override wineserver executable\n\
           --wine-prefix <PATH>     (Linux) Override WINEPREFIX\n\
           -V, --version            Print version\n\
           -h, --help               Print this help",
        APP_NAME, APP_VERSION, DEFAULT_GITHUB_REPO, DEFAULT_BENCH_SUITE_TAG
    );
}

pub fn default_output_root() -> PathBuf {
    if let Some(docs) = dirs::document_dir() {
        return docs.join("PR-Opti-Bench");
    }
    std::env::current_dir()
        .unwrap_or_else(|_| PathBuf::from("."))
        .join("pr_bench_results")
}

pub fn run_headless(opts: &CliOptions) -> i32 {
    if opts.show_version {
        println!("{} v{}", APP_NAME, APP_VERSION);
        return 0;
    }
    if opts.show_help {
        print_help();
        return 0;
    }

    let pr_dir = match &opts.pr_dir {
        Some(p) => p.clone(),
        None => match discover_pr_installs().into_iter().next() {
            Some(p) => p,
            None => {
                eprintln!("[error] Could not auto-detect PR:BF2 installation. Pass --pr-dir <path>.");
                return 2;
            }
        },
    };

    println!("[bench] PR:BF2 directory : {}", pr_dir.display());
    let inspect = inspect_install_dir(&pr_dir);
    for w in &inspect.warnings {
        println!("[warn]  {}", w);
    }
    if !inspect.is_ready() {
        eprintln!("[error] PR:BF2 installation is not ready for clean A/B benchmarking.");
        return 3;
    }

    let sys = collect_system_info(Some(&pr_dir));
    let video = resolve_video_mode(&sys, opts.res);
    println!(
        "[bench] System          : {} ({}T) | {} | {} {}",
        sys.cpu_brand, sys.cpu_logical_cores, sys.gpu_name, sys.os_name, sys.os_build
    );
    println!(
        "[bench] Display / Mode  : {}x{} @ {}Hz -> {}x{} ({}) [{}]",
        sys.monitor_width,
        sys.monitor_height,
        sys.monitor_hz,
        video.width,
        video.height,
        if video.borderless { "borderless" } else { "windowed" },
        video.reason
    );

    let selected_maps: Vec<String> = if !opts.maps.is_empty() {
        opts.maps.clone()
    } else if opts.suite == "full" {
        CURATED_MAPS.iter().map(|m| m.id.to_string()).collect()
    } else {
        CURATED_MAPS
            .iter()
            .filter(|m| m.in_quick_suite)
            .map(|m| m.id.to_string())
            .collect()
    };
    println!(
        "[bench] Plan            : {} maps x {} repeat(s) x 2 variants = {} runs",
        selected_maps.len(),
        opts.repeats,
        selected_maps.len() * (opts.repeats as usize) * 2
    );

    let src_cfg = AssetSourceConfig {
        github_repo: opts.repo.clone(),
        suite_tag: opts.suite_tag.clone(),
        local_runtime_dir: opts.local_runtime.clone(),
        local_suite_dir: opts.local_suite.clone(),
    };

    let assets = match prepare_assets(&src_cfg, &selected_maps, |msg| println!("[asset] {}", msg)) {
        Ok(a) => a,
        Err(e) => {
            eprintln!("[error] Asset preparation failed: {}", e);
            return 4;
        }
    };

    println!(
        "[bench] Assets ready    : runtime v{} (QoL v{}) | suite {}",
        assets.runtime_version, assets.qol_version, assets.suite_version
    );
    if opts.dry_run {
        println!("[bench] --dry-run complete. Exiting without launching PRBF2.exe.");
        return 0;
    }

    let out_root = opts.out_dir.clone().unwrap_or_else(default_output_root);
    let plan = RunPlanConfig {
        pr_dir: pr_dir.clone(),
        output_root: out_root,
        video_mode: video.clone(),
        repeats: opts.repeats,
        target_fps: opts.target_fps,
        capture_screenshots: !opts.no_screenshots,
        max_frames_override: opts.max_frames,
        wine_bin: opts.wine_bin.clone(),
        wineserver_bin: opts.wineserver_bin.clone(),
        wine_prefix: opts.wine_prefix.clone(),
    };

    let cancel = Arc::new(AtomicBool::new(false));
    let exec = match execute_benchmark_suite(&plan, &sys, &inspect, &assets, cancel, |ev| match ev {
        RunnerProgress::Log(msg) => println!("[run]   {}", msg),
        RunnerProgress::StepStarted {
            step_index,
            total_steps,
            map_display,
            variant_display,
            repeat,
        } => {
            println!(
                "[run]   [{}/{}] {} — {} (repeat {})",
                step_index, total_steps, map_display, variant_display, repeat
            );
        }
        RunnerProgress::PhaseUpdate { .. } => {}
        RunnerProgress::StepFinished(r) => {
            if let Some(s) = &r.summary {
                println!(
                    "[done]  {} ({}) -> avg={:.1} fps, 1%={:.1} fps, frames={}, taint={}",
                    r.map_display, r.variant, s.avg_fps, s.p1_low_fps, s.frames, r.tainted
                );
            } else {
                println!(
                    "[fail]  {} ({}) -> {} (exit={})",
                    r.map_display,
                    r.variant,
                    r.error_message.as_deref().unwrap_or("failed"),
                    r.exit_code_hex
                );
            }
        }
    }) {
        Ok(res) => res,
        Err(e) => {
            eprintln!("[error] Benchmark execution failed: {}", e);
            return 5;
        }
    };

    match export_results(
        &exec.session_dir,
        &sys,
        &inspect,
        &assets,
        &video,
        opts.repeats,
        exec.cancelled,
        &exec.runs,
        &exec.comparison,
        &exec.visual_thumbs,
        &pr_dir,
    ) {
        Ok(exp) => {
            println!("\n{}", exp.discord_summary);
            println!("[out]   HTML report : {}", exp.html_report_path.display());
            println!("[out]   Telemetry   : {}", exp.zip_path.display());
            0
        }
        Err(e) => {
            eprintln!("[error] Failed exporting report/zip: {}", e);
            6
        }
    }
}
