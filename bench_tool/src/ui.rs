use eframe::egui::{self, Color32, RichText, Rounding, Stroke, Vec2};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::Arc;

use crate::analysis::{SingleRunOutcome, SuiteComparison};
use crate::cli::{default_output_root, CliOptions};
use crate::constants::{
    APP_NAME, APP_VERSION, CURATED_MAPS, DEFAULT_BENCH_SUITE_TAG, DEFAULT_GITHUB_REPO,
};
use crate::detect::{discover_pr_installs, inspect_install_dir, InstallInspection};
use crate::manifest::{prepare_assets, AssetSourceConfig};
use crate::report::{export_results, ExportedArtifacts};
use crate::runner::{execute_benchmark_suite, RunPlanConfig, RunnerProgress};
use crate::sysinfo::{collect_system_info, resolve_video_mode, ResolutionChoice, SystemInfo};

// Palette matching PR Opti Manager
const BG_CHROME: Color32 = Color32::from_rgb(16, 20, 26);
const BG_CANVAS: Color32 = Color32::from_rgb(22, 27, 34);
const BG_CARD: Color32 = Color32::from_rgb(29, 35, 45);
const BG_SUBCARD: Color32 = Color32::from_rgb(23, 28, 36);
const BORDER_SUBTLE: Color32 = Color32::from_rgb(46, 55, 70);

const TEXT_PRIMARY: Color32 = Color32::from_rgb(235, 240, 248);
const TEXT_SECONDARY: Color32 = Color32::from_rgb(168, 180, 198);
const TEXT_MUTED: Color32 = Color32::from_rgb(134, 147, 166);

const ACCENT_BLUE: Color32 = Color32::from_rgb(49, 124, 214);
const ACCENT_CYAN: Color32 = Color32::from_rgb(56, 168, 212);
const ACCENT_GREEN: Color32 = Color32::from_rgb(76, 194, 128);
const ACCENT_AMBER: Color32 = Color32::from_rgb(226, 164, 59);
const ACCENT_RED: Color32 = Color32::from_rgb(224, 96, 96);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum SuitePreset {
    Quick,
    Full,
    Custom,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Screen {
    Setup,
    Running,
    Results,
}

enum WorkerEvent {
    Status(String),
    Progress(RunnerProgress),
    Finished {
        comparison: SuiteComparison,
        runs: Vec<SingleRunOutcome>,
        exported: ExportedArtifacts,
        cancelled: bool,
    },
    Failed(String),
}

pub struct BenchApp {
    screen: Screen,
    pr_dir_input: String,
    discovered_dirs: Vec<PathBuf>,
    inspection: InstallInspection,
    sys: SystemInfo,

    preset: SuitePreset,
    selected_maps: Vec<bool>,
    repeats: u32,
    res_choice: ResolutionChoice,
    capture_screenshots: bool,

    // Advanced source overrides
    github_repo: String,
    suite_tag: String,
    local_runtime_input: String,
    local_suite_input: String,
    out_dir_input: String,

    // Live execution state
    cancel_flag: Arc<AtomicBool>,
    worker_rx: Option<Receiver<WorkerEvent>>,
    status_line: String,
    current_step: usize,
    total_steps: usize,
    current_map: String,
    current_variant: String,
    current_phase: String,
    phase_progress: u32,
    phase_total: u32,
    phase_elapsed_sec: f64,
    completed_runs: Vec<SingleRunOutcome>,
    log_lines: Vec<String>,
    last_error: Option<String>,

    // Results state
    final_comparison: Option<SuiteComparison>,
    exported: Option<ExportedArtifacts>,
    was_cancelled: bool,
    show_zip_modal: bool,
    copied_notice: bool,
}

impl BenchApp {
    pub fn new(opts: &CliOptions) -> Self {
        let discovered_dirs = discover_pr_installs();
        let initial_dir = opts
            .pr_dir
            .clone()
            .or_else(|| discovered_dirs.first().cloned())
            .unwrap_or_default();
        let pr_dir_input = if initial_dir.as_os_str().is_empty() {
            String::new()
        } else {
            initial_dir.display().to_string()
        };
        let inspection = inspect_install_dir(&initial_dir);
        let sys = collect_system_info(if initial_dir.as_os_str().is_empty() {
            None
        } else {
            Some(&initial_dir)
        });

        let selected_maps: Vec<bool> = CURATED_MAPS.iter().map(|m| m.in_quick_suite).collect();
        let out_dir_input = opts
            .out_dir
            .clone()
            .unwrap_or_else(default_output_root)
            .display()
            .to_string();

        Self {
            screen: Screen::Setup,
            pr_dir_input,
            discovered_dirs,
            inspection,
            sys,
            preset: SuitePreset::Quick,
            selected_maps,
            repeats: opts.repeats.max(1),
            res_choice: opts.res,
            capture_screenshots: !opts.no_screenshots,
            github_repo: if opts.repo.is_empty() {
                DEFAULT_GITHUB_REPO.to_string()
            } else {
                opts.repo.clone()
            },
            suite_tag: if opts.suite_tag.is_empty() {
                DEFAULT_BENCH_SUITE_TAG.to_string()
            } else {
                opts.suite_tag.clone()
            },
            local_runtime_input: opts
                .local_runtime
                .as_ref()
                .map(|p| p.display().to_string())
                .unwrap_or_default(),
            local_suite_input: opts
                .local_suite
                .as_ref()
                .map(|p| p.display().to_string())
                .unwrap_or_default(),
            out_dir_input,
            cancel_flag: Arc::new(AtomicBool::new(false)),
            worker_rx: None,
            status_line: "Ready".to_string(),
            current_step: 0,
            total_steps: 0,
            current_map: String::new(),
            current_variant: String::new(),
            current_phase: String::new(),
            phase_progress: 0,
            phase_total: 0,
            phase_elapsed_sec: 0.0,
            completed_runs: Vec::new(),
            log_lines: Vec::new(),
            last_error: None,
            final_comparison: None,
            exported: None,
            was_cancelled: false,
            show_zip_modal: false,
            copied_notice: false,
        }
    }

    fn refresh_install(&mut self) {
        let p = PathBuf::from(self.pr_dir_input.trim());
        self.inspection = inspect_install_dir(&p);
        self.sys = collect_system_info(if p.as_os_str().is_empty() {
            None
        } else {
            Some(&p)
        });
    }

    fn apply_preset(&mut self, preset: SuitePreset) {
        self.preset = preset;
        match preset {
            SuitePreset::Quick => {
                for (i, m) in CURATED_MAPS.iter().enumerate() {
                    self.selected_maps[i] = m.in_quick_suite;
                }
                self.repeats = 1;
            }
            SuitePreset::Full => {
                for slot in &mut self.selected_maps {
                    *slot = true;
                }
                self.repeats = 1;
            }
            SuitePreset::Custom => {}
        }
    }

    fn selected_map_ids(&self) -> Vec<String> {
        CURATED_MAPS
            .iter()
            .enumerate()
            .filter(|(i, _)| self.selected_maps.get(*i).copied().unwrap_or(false))
            .map(|(_, m)| m.id.to_string())
            .collect()
    }

    fn start_benchmark(&mut self, ctx: egui::Context) {
        let selected_ids = self.selected_map_ids();
        if selected_ids.is_empty() {
            self.last_error = Some("Select at least one map to benchmark.".to_string());
            return;
        }
        let pr_dir = PathBuf::from(self.pr_dir_input.trim());
        let inspect = inspect_install_dir(&pr_dir);
        if !inspect.is_ready() {
            self.last_error = Some("PR:BF2 installation failed verification.".to_string());
            return;
        }

        let sys = self.sys.clone();
        let video_mode = resolve_video_mode(&sys, self.res_choice);
        let out_root = PathBuf::from(self.out_dir_input.trim());
        let repeats = self.repeats;
        let capture_screenshots = self.capture_screenshots;

        let src_cfg = AssetSourceConfig {
            github_repo: self.github_repo.trim().to_string(),
            suite_tag: self.suite_tag.trim().to_string(),
            local_runtime_dir: (!self.local_runtime_input.trim().is_empty())
                .then(|| PathBuf::from(self.local_runtime_input.trim())),
            local_suite_dir: (!self.local_suite_input.trim().is_empty())
                .then(|| PathBuf::from(self.local_suite_input.trim())),
        };

        self.last_error = None;
        self.completed_runs.clear();
        self.log_lines.clear();
        self.final_comparison = None;
        self.exported = None;
        self.copied_notice = false;
        self.current_step = 0;
        self.total_steps = selected_ids.len() * (repeats as usize) * 2;
        self.status_line = "Preparing runtime DLLs and benchmark demos...".to_string();
        self.screen = Screen::Running;

        let cancel = Arc::new(AtomicBool::new(false));
        self.cancel_flag = cancel.clone();

        let (tx, rx): (Sender<WorkerEvent>, Receiver<WorkerEvent>) = mpsc::channel();
        self.worker_rx = Some(rx);

        std::thread::spawn(move || {
            let send = |ev: WorkerEvent| {
                let _ = tx.send(ev);
                ctx.request_repaint();
            };

            let assets = match prepare_assets(&src_cfg, &selected_ids, |msg| {
                send(WorkerEvent::Status(msg.to_string()));
            }) {
                Ok(a) => a,
                Err(e) => {
                    send(WorkerEvent::Failed(e));
                    return;
                }
            };

            let plan = RunPlanConfig {
                pr_dir: pr_dir.clone(),
                output_root: out_root,
                video_mode: video_mode.clone(),
                repeats,
                target_fps: 60,
                capture_screenshots,
                max_frames_override: 0,
                wine_bin: None,
                wineserver_bin: None,
                wine_prefix: None,
            };

            let exec = match execute_benchmark_suite(
                &plan,
                &sys,
                &inspect,
                &assets,
                cancel,
                |p| send(WorkerEvent::Progress(p)),
            ) {
                Ok(r) => r,
                Err(e) => {
                    send(WorkerEvent::Failed(e));
                    return;
                }
            };

            send(WorkerEvent::Status(
                "Generating HTML report and privacy-scrubbed telemetry ZIP...".to_string(),
            ));
            match export_results(
                &exec.session_dir,
                &sys,
                &inspect,
                &assets,
                &video_mode,
                repeats,
                exec.cancelled,
                &exec.runs,
                &exec.comparison,
                &exec.visual_thumbs,
                &pr_dir,
            ) {
                Ok(exported) => {
                    let _ = open::that(&exported.html_report_path);
                    send(WorkerEvent::Finished {
                        comparison: exec.comparison,
                        runs: exec.runs,
                        exported,
                        cancelled: exec.cancelled,
                    });
                }
                Err(e) => send(WorkerEvent::Failed(e)),
            }
        });
    }

    fn poll_worker(&mut self) {
        let mut finished = false;
        if let Some(rx) = &self.worker_rx {
            while let Ok(ev) = rx.try_recv() {
                match ev {
                    WorkerEvent::Status(s) => {
                        self.status_line = s.clone();
                        self.log_lines.push(s);
                    }
                    WorkerEvent::Progress(p) => match p {
                        RunnerProgress::Log(msg) => {
                            self.status_line = msg.clone();
                            self.log_lines.push(msg);
                        }
                        RunnerProgress::StepStarted {
                            step_index,
                            total_steps,
                            map_display,
                            variant_display,
                            repeat,
                        } => {
                            self.current_step = step_index;
                            self.total_steps = total_steps;
                            self.current_map = map_display.clone();
                            self.current_variant = variant_display.clone();
                            self.current_phase = "startup".to_string();
                            self.phase_progress = 0;
                            self.phase_total = 0;
                            self.phase_elapsed_sec = 0.0;
                            self.status_line = format!(
                                "Run {}/{}: {} — {} (repeat {})",
                                step_index, total_steps, map_display, variant_display, repeat
                            );
                        }
                        RunnerProgress::PhaseUpdate {
                            phase,
                            progress,
                            total,
                            elapsed_sec,
                        } => {
                            self.current_phase = phase;
                            self.phase_progress = progress;
                            self.phase_total = total;
                            self.phase_elapsed_sec = elapsed_sec;
                        }
                        RunnerProgress::StepFinished(outcome) => {
                            self.completed_runs.push(outcome);
                        }
                    },
                    WorkerEvent::Finished {
                        comparison,
                        runs,
                        exported,
                        cancelled,
                    } => {
                        self.final_comparison = Some(comparison);
                        self.completed_runs = runs;
                        self.exported = Some(exported);
                        self.was_cancelled = cancelled;
                        self.screen = Screen::Results;
                        finished = true;
                    }
                    WorkerEvent::Failed(err) => {
                        self.last_error = Some(err);
                        self.screen = Screen::Setup;
                        finished = true;
                    }
                }
            }
        }
        if finished {
            self.worker_rx = None;
        }
    }

    fn draw_setup(&mut self, ui: &mut egui::Ui, ctx: &egui::Context) {
        if let Some(err) = &self.last_error {
            card(ui, Color32::from_rgb(56, 26, 28), ACCENT_RED, |ui| {
                ui.colored_label(ACCENT_RED, RichText::new(format!("Error: {}", err)).strong());
            });
            ui.add_space(8.0);
        }

        // Card 1: PR:BF2 Installation
        card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
            ui.label(RichText::new("1. Project Reality: BF2 Installation").strong().size(15.0).color(TEXT_PRIMARY));
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                let edit = ui.add(
                    egui::TextEdit::singleline(&mut self.pr_dir_input)
                        .desired_width(ui.available_width() - 165.0)
                        .hint_text("Select your PR:BF2 game directory (containing PRBF2.exe)..."),
                );
                if edit.lost_focus() {
                    self.refresh_install();
                }
                if ui.button("Browse...").clicked() {
                    if let Some(folder) = rfd::FileDialog::new().pick_folder() {
                        self.pr_dir_input = folder.display().to_string();
                        self.refresh_install();
                    }
                }
                if ui.button("Re-check").clicked() {
                    self.refresh_install();
                }
            });

            if self.discovered_dirs.len() > 1 {
                ui.horizontal_wrapped(|ui| {
                    ui.label(RichText::new("Detected:").size(12.0).color(TEXT_MUTED));
                    let dirs_clone = self.discovered_dirs.clone();
                    for d in dirs_clone {
                        if ui.small_button(d.display().to_string()).clicked() {
                            self.pr_dir_input = d.display().to_string();
                            self.refresh_install();
                        }
                    }
                });
            }

            ui.add_space(4.0);
            if self.inspection.is_ready() {
                let ver = self
                    .inspection
                    .matched_version_label
                    .as_deref()
                    .unwrap_or("Verified");
                ui.colored_label(
                    ACCENT_GREEN,
                    format!("✓ Verified {} + stock baseline DLLs located (non-destructive staging)", ver),
                );
            } else if !self.pr_dir_input.is_empty() {
                ui.colored_label(ACCENT_RED, "✗ PR:BF2 installation not ready (see warnings below)");
            }
            for w in &self.inspection.warnings {
                ui.colored_label(ACCENT_AMBER, format!("⚠ {}", w));
            }
        });

        ui.add_space(10.0);

        // Card 2: Hardware & Auto-Resolution
        let video = resolve_video_mode(&self.sys, self.res_choice);
        card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
            ui.label(RichText::new("2. Detected System & Display Mode").strong().size(15.0).color(TEXT_PRIMARY));
            ui.add_space(4.0);
            egui::Grid::new("sys_grid").num_columns(2).spacing([14.0, 4.0]).show(ui, |ui| {
                ui.label(RichText::new("CPU").color(TEXT_MUTED));
                ui.label(format!("{} ({} threads)", self.sys.cpu_brand, self.sys.cpu_logical_cores));
                ui.end_row();

                ui.label(RichText::new("GPU").color(TEXT_MUTED));
                ui.label(format!(
                    "{} ({} MB, driver {})",
                    self.sys.gpu_name, self.sys.gpu_vram_mb, self.sys.gpu_driver
                ));
                ui.end_row();

                ui.label(RichText::new("OS / RAM").color(TEXT_MUTED));
                ui.label(format!(
                    "{} {} · {:.1} GB RAM · {} storage",
                    self.sys.os_name,
                    self.sys.os_build,
                    (self.sys.ram_total_mb as f64) / 1024.0,
                    self.sys.pr_storage_type
                ));
                ui.end_row();

                ui.label(RichText::new("Monitor").color(TEXT_MUTED));
                ui.label(format!(
                    "{}x{} @ {}Hz (work area {}x{})",
                    self.sys.monitor_width,
                    self.sys.monitor_height,
                    self.sys.monitor_hz,
                    self.sys.monitor_work_width,
                    self.sys.monitor_work_height
                ));
                ui.end_row();

                ui.label(RichText::new("Bench Resolution").color(TEXT_MUTED));
                ui.horizontal(|ui| {
                    ui.colored_label(
                        ACCENT_CYAN,
                        RichText::new(format!(
                            "{}x{} ({})",
                            video.width,
                            video.height,
                            if video.borderless { "Borderless" } else { "Windowed" }
                        ))
                        .strong(),
                    );
                    egui::ComboBox::from_id_salt("res_choice")
                        .selected_text(self.res_choice.label())
                        .show_ui(ui, |ui| {
                            for opt in [
                                ResolutionChoice::Auto,
                                ResolutionChoice::R720p,
                                ResolutionChoice::R1080p,
                                ResolutionChoice::R1440p,
                                ResolutionChoice::Native,
                            ] {
                                ui.selectable_value(&mut self.res_choice, opt, opt.label());
                            }
                        });
                });
                ui.end_row();
            });
            ui.label(RichText::new(&video.reason).size(12.0).color(TEXT_MUTED));

            if self.sys.on_battery {
                ui.add_space(4.0);
                ui.colored_label(
                    ACCENT_AMBER,
                    "⚠ Laptop is on battery power! Plug in AC power for accurate, untainted results.",
                );
            }
            if !self.sys.running_overlays.is_empty() {
                ui.add_space(4.0);
                ui.colored_label(
                    ACCENT_AMBER,
                    format!(
                        "⚠ Detected background overlays/limiters: {}. Consider closing RTSS/FPS limiters before starting.",
                        self.sys.running_overlays.join(", ")
                    ),
                );
            }
        });

        ui.add_space(10.0);

        // Card 3: Benchmark Suite Selection
        card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
            ui.horizontal(|ui| {
                ui.label(RichText::new("3. Benchmark Suite").strong().size(15.0).color(TEXT_PRIMARY));
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    let est_mb: f32 = CURATED_MAPS
                        .iter()
                        .enumerate()
                        .filter(|(i, _)| self.selected_maps[*i])
                        .map(|(_, m)| m.approx_mb)
                        .sum();
                    let run_count = self.selected_map_ids().len() * (self.repeats as usize) * 2;
                    ui.label(
                        RichText::new(format!(
                            "{} runs · ~{:.0} MB demos (cached) · ~{}-{} min",
                            run_count,
                            est_mb,
                            run_count,
                            (run_count as f32 * 1.4).ceil() as usize
                        ))
                        .size(12.0)
                        .color(TEXT_SECONDARY),
                    );
                });
            });
            ui.add_space(6.0);

            ui.horizontal(|ui| {
                if ui
                    .selectable_label(self.preset == SuitePreset::Quick, "Quick Suite (3 Maps · Recommended)")
                    .clicked()
                {
                    self.apply_preset(SuitePreset::Quick);
                }
                if ui
                    .selectable_label(self.preset == SuitePreset::Full, "Full Suite (5 Maps)")
                    .clicked()
                {
                    self.apply_preset(SuitePreset::Full);
                }
                ui.separator();
                ui.label(RichText::new("Repeats:").color(TEXT_MUTED));
                ui.selectable_value(&mut self.repeats, 1, "1x (Alternating)");
                ui.selectable_value(&mut self.repeats, 2, "2x (ABBA)");
            });

            ui.add_space(6.0);
            for (i, m) in CURATED_MAPS.iter().enumerate() {
                ui.horizontal(|ui| {
                    if ui.checkbox(&mut self.selected_maps[i], RichText::new(m.display_name).strong()).changed() {
                        self.preset = SuitePreset::Custom;
                    }
                    ui.label(RichText::new(format!("— {} ({:.1} MB)", m.biome, m.approx_mb)).size(12.0).color(TEXT_MUTED));
                });
            }

            ui.add_space(4.0);
            ui.checkbox(
                &mut self.capture_screenshots,
                "Capture 2 downscaled visual sanity frames per map (checks for black screen / culling regressions)",
            );
        });

        ui.add_space(8.0);

        // Collapsible Advanced / Output settings
        ui.collapsing("Advanced: Output Directory & Asset Sources", |ui| {
            card(ui, BG_SUBCARD, BORDER_SUBTLE, |ui| {
                egui::Grid::new("adv_grid").num_columns(2).spacing([10.0, 6.0]).show(ui, |ui| {
                    ui.label("Output Folder");
                    ui.add(egui::TextEdit::singleline(&mut self.out_dir_input).desired_width(420.0));
                    ui.end_row();

                    ui.label("GitHub Repo");
                    ui.add(egui::TextEdit::singleline(&mut self.github_repo).desired_width(420.0));
                    ui.end_row();

                    ui.label("Suite Release Tag");
                    ui.add(egui::TextEdit::singleline(&mut self.suite_tag).desired_width(420.0));
                    ui.end_row();

                    ui.label("Local Runtime Dir (optional)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.local_runtime_input)
                            .desired_width(420.0)
                            .hint_text("Leave empty to download latest from GitHub"),
                    );
                    ui.end_row();

                    ui.label("Local Suite Dir (optional)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.local_suite_input)
                            .desired_width(420.0)
                            .hint_text("Leave empty to download from GitHub"),
                    );
                    ui.end_row();
                });
            });
        });

        ui.add_space(12.0);
        card(ui, BG_SUBCARD, BORDER_SUBTLE, |ui| {
            ui.label(
                RichText::new(
                    "Safety & Privacy: Your PR:BF2 install and Documents folder are NEVER modified. \
                     All downloads are verified by SHA-256. Usernames and personal paths are scrubbed from the exported ZIP.",
                )
                .size(12.0)
                .color(TEXT_SECONDARY),
            );
        });

        ui.add_space(12.0);
        let can_start = self.inspection.is_ready() && !self.selected_map_ids().is_empty();
        ui.horizontal(|ui| {
            let btn = egui::Button::new(
                RichText::new("  Run Benchmark Suite  ")
                    .strong()
                    .size(15.0)
                    .color(Color32::WHITE),
            )
            .fill(if can_start { ACCENT_BLUE } else { Color32::from_rgb(60, 68, 80) })
            .min_size(Vec2::new(220.0, 38.0));
            if ui.add_enabled(can_start, btn).clicked() {
                self.start_benchmark(ctx.clone());
            }
            if !can_start {
                ui.label(RichText::new("Select a verified PR:BF2 v1.9.0.1 install and at least 1 map.").color(TEXT_MUTED));
            }
        });
    }

    fn draw_running(&mut self, ui: &mut egui::Ui) {
        card(ui, BG_CARD, ACCENT_CYAN, |ui| {
            ui.label(RichText::new("Benchmark In Progress").strong().size(17.0).color(TEXT_PRIMARY));
            ui.add_space(4.0);
            ui.colored_label(
                ACCENT_AMBER,
                "Please avoid clicking or switching windows while PRBF2.exe is active so focus stays untainted.",
            );
            ui.add_space(8.0);

            let overall = if self.total_steps > 0 {
                (self.completed_runs.len() as f32) / (self.total_steps as f32)
            } else {
                0.0
            };
            ui.add(
                egui::ProgressBar::new(overall)
                    .text(format!(
                        "{} / {} runs finished ({:.0}%)",
                        self.completed_runs.len(),
                        self.total_steps,
                        overall * 100.0
                    ))
                    .animate(true),
            );
            ui.add_space(8.0);
            ui.label(RichText::new(&self.status_line).strong().color(ACCENT_CYAN));
            if !self.current_map.is_empty() {
                let prog_txt = if self.phase_total > 0 {
                    format!(
                        "Phase: {} ({}/{}) · {:.0}s elapsed",
                        self.current_phase, self.phase_progress, self.phase_total, self.phase_elapsed_sec
                    )
                } else {
                    format!("Phase: {} · {:.0}s elapsed", self.current_phase, self.phase_elapsed_sec)
                };
                ui.label(RichText::new(prog_txt).color(TEXT_SECONDARY));
            }

            ui.add_space(10.0);
            let cancelling = self.cancel_flag.load(Ordering::Relaxed);
            if ui
                .add_enabled(
                    !cancelling,
                    egui::Button::new(if cancelling { "Cancelling..." } else { "Cancel Benchmark" }),
                )
                .clicked()
            {
                self.cancel_flag.store(true, Ordering::Relaxed);
            }
        });

        ui.add_space(10.0);
        if !self.completed_runs.is_empty() {
            card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
                ui.label(RichText::new("Completed Runs").strong().color(TEXT_PRIMARY));
                ui.add_space(4.0);
                egui::Grid::new("live_runs_grid").striped(true).num_columns(6).spacing([14.0, 4.0]).show(ui, |ui| {
                    for h in ["Map", "Variant", "Avg FPS", "1% Low", "Status", "Wall"] {
                        ui.label(RichText::new(h).strong().color(TEXT_MUTED));
                    }
                    ui.end_row();

                    for r in &self.completed_runs {
                        ui.label(&r.map_display);
                        ui.label(&r.variant);
                        if let Some(s) = &r.summary {
                            ui.label(format!("{:.1}", s.avg_fps));
                            ui.label(format!("{:.1}", s.p1_low_fps));
                        } else {
                            ui.label("-");
                            ui.label("-");
                        }
                        if r.crashed || r.hung {
                            ui.colored_label(ACCENT_RED, "CRASH/HANG");
                        } else if r.tainted {
                            ui.colored_label(ACCENT_AMBER, "TAINTED");
                        } else {
                            ui.colored_label(ACCENT_GREEN, "CLEAN");
                        }
                        ui.label(format!("{:.0}s", r.wall_sec));
                        ui.end_row();
                    }
                });
            });
        }
    }

    fn draw_results(&mut self, ui: &mut egui::Ui, ctx: &egui::Context) {
        let Some(cmp) = self.final_comparison.clone() else {
            return;
        };
        let Some(exp) = self.exported.clone() else {
            return;
        };

        card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
            ui.horizontal(|ui| {
                ui.label(
                    RichText::new(if self.was_cancelled {
                        "Benchmark Partial Results (Cancelled)"
                    } else {
                        "Benchmark Complete!"
                    })
                    .strong()
                    .size(18.0)
                    .color(TEXT_PRIMARY),
                );
            });
            ui.add_space(8.0);

            ui.horizontal(|ui| {
                let avg_txt = cmp
                    .geomean_avg_fps_gain_pct
                    .map(|v| format!("{:+.1}%", v))
                    .unwrap_or_else(|| "n/a".to_string());
                let p1_txt = cmp
                    .geomean_p1_fps_gain_pct
                    .map(|v| format!("{:+.1}%", v))
                    .unwrap_or_else(|| "n/a".to_string());
                mini_kpi(ui, "Geomean Avg FPS", &avg_txt, ACCENT_GREEN);
                mini_kpi(ui, "Geomean 1% Low", &p1_txt, ACCENT_CYAN);
                let (st_txt, st_col) = if cmp.crashed_runs > 0 {
                    (format!("{} Crash(es)", cmp.crashed_runs), ACCENT_RED)
                } else if cmp.regression_count > 0 {
                    (format!("{} Regression(s)", cmp.regression_count), ACCENT_RED)
                } else if cmp.tainted_runs > 0 {
                    (format!("{} Tainted", cmp.tainted_runs), ACCENT_AMBER)
                } else {
                    ("Clean Pass".to_string(), ACCENT_GREEN)
                };
                mini_kpi(ui, "Validation", &st_txt, st_col);
            });

            ui.add_space(10.0);
            ui.horizontal_wrapped(|ui| {
                if ui
                    .button(RichText::new("Open HTML Report").strong().color(ACCENT_CYAN))
                    .clicked()
                {
                    let _ = open::that(&exp.html_report_path);
                }
                if ui.button("Open Output Folder (ZIP)").clicked() {
                    if let Some(parent) = exp.zip_path.parent() {
                        let _ = open::that(parent);
                    }
                }
                if ui.button("Copy Discord Summary").clicked() {
                    ctx.copy_text(exp.discord_summary.clone());
                    self.copied_notice = true;
                }
                if ui.button("Inspect ZIP Contents").clicked() {
                    self.show_zip_modal = true;
                }
                if ui.button("Run Again / Setup").clicked() {
                    self.screen = Screen::Setup;
                }
            });
            if self.copied_notice {
                ui.colored_label(ACCENT_GREEN, "✓ Copied Discord summary to clipboard!");
            }
            ui.add_space(4.0);
            ui.label(
                RichText::new(format!("Telemetry ZIP to share: {}", exp.zip_path.display()))
                    .size(12.0)
                    .color(TEXT_SECONDARY),
            );
        });

        ui.add_space(10.0);
        card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
            ui.label(RichText::new("Per-Map Comparison").strong().color(TEXT_PRIMARY));
            ui.add_space(6.0);
            egui::Grid::new("res_table").striped(true).num_columns(8).spacing([12.0, 5.0]).show(ui, |ui| {
                for h in ["Map", "Retail Avg", "Opti Avg", "Avg Δ", "Retail 1%", "Opti 1%", "1% Δ", "Status"] {
                    ui.label(RichText::new(h).strong().color(TEXT_MUTED));
                }
                ui.end_row();

                for m in &cmp.maps {
                    ui.label(RichText::new(&m.map_display).strong());
                    ui.label(m.retail_avg_fps.map(|v| format!("{:.1}", v)).unwrap_or_else(|| "-".into()));
                    ui.label(m.opti_avg_fps.map(|v| format!("{:.1}", v)).unwrap_or_else(|| "-".into()));
                    let avg_col = match m.avg_fps_delta_pct {
                        Some(v) if v >= 3.0 => ACCENT_GREEN,
                        Some(v) if v <= -3.0 => ACCENT_RED,
                        _ => TEXT_SECONDARY,
                    };
                    ui.colored_label(
                        avg_col,
                        m.avg_fps_delta_pct.map(|v| format!("{:+.1}%", v)).unwrap_or_else(|| "-".into()),
                    );
                    ui.label(m.retail_p1_fps.map(|v| format!("{:.1}", v)).unwrap_or_else(|| "-".into()));
                    ui.label(m.opti_p1_fps.map(|v| format!("{:.1}", v)).unwrap_or_else(|| "-".into()));
                    let p1_col = match m.p1_fps_delta_pct {
                        Some(v) if v >= 3.0 => ACCENT_GREEN,
                        Some(v) if v <= -3.0 => ACCENT_RED,
                        _ => TEXT_SECONDARY,
                    };
                    ui.colored_label(
                        p1_col,
                        m.p1_fps_delta_pct.map(|v| format!("{:+.1}%", v)).unwrap_or_else(|| "-".into()),
                    );
                    if m.any_crashed {
                        ui.colored_label(ACCENT_RED, "CRASH");
                    } else if !m.regression_flags.is_empty() {
                        ui.colored_label(ACCENT_RED, "REGRESS");
                    } else if m.any_tainted {
                        ui.colored_label(ACCENT_AMBER, "TAINTED");
                    } else {
                        ui.colored_label(ACCENT_GREEN, "CLEAN");
                    }
                    ui.end_row();
                }
            });
        });

        if self.show_zip_modal {
            egui::Window::new("Telemetry ZIP Contents (Privacy Verified)")
                .collapsible(false)
                .resizable(true)
                .default_width(540.0)
                .show(ctx, |ui| {
                    ui.label(
                        RichText::new("Every text file inside this archive has had your username and personal folder paths redacted.")
                            .size(12.0)
                            .color(TEXT_SECONDARY),
                    );
                    ui.add_space(6.0);
                    egui::ScrollArea::vertical().max_height(320.0).show(ui, |ui| {
                        for (name, sz) in &exp.zip_entries {
                            ui.horizontal(|ui| {
                                ui.label(name);
                                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                    ui.label(RichText::new(format!("{:.1} KB", (*sz as f64) / 1024.0)).color(TEXT_MUTED));
                                });
                            });
                        }
                    });
                    ui.add_space(8.0);
                    if ui.button("Close").clicked() {
                        self.show_zip_modal = false;
                    }
                });
        }
    }
}

impl eframe::App for BenchApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.poll_worker();

        egui::TopBottomPanel::top("header")
            .frame(egui::Frame::none().fill(BG_CHROME).inner_margin(egui::Margin::symmetric(16.0, 12.0)))
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.label(RichText::new(APP_NAME).strong().size(18.0).color(TEXT_PRIMARY));
                    ui.label(RichText::new(format!("v{}", APP_VERSION)).size(12.0).color(TEXT_MUTED));
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        ui.label(
                            RichText::new("Retail vs PR Opti Fullstack · Community Telemetry")
                                .size(12.0)
                                .color(TEXT_SECONDARY),
                        );
                    });
                });
            });

        egui::CentralPanel::default()
            .frame(egui::Frame::none().fill(BG_CANVAS).inner_margin(egui::Margin::same(16.0)))
            .show(ctx, |ui| {
                egui::ScrollArea::vertical().show(ui, |ui| match self.screen {
                    Screen::Setup => self.draw_setup(ui, ctx),
                    Screen::Running => self.draw_running(ui),
                    Screen::Results => self.draw_results(ui, ctx),
                });
            });
    }
}

fn card(ui: &mut egui::Ui, fill: Color32, stroke_color: Color32, add_contents: impl FnOnce(&mut egui::Ui)) {
    egui::Frame::none()
        .fill(fill)
        .stroke(Stroke::new(1.0_f32, stroke_color))
        .rounding(Rounding::same(8.0))
        .inner_margin(egui::Margin::same(12.0))
        .show(ui, add_contents);
}

fn mini_kpi(ui: &mut egui::Ui, label: &str, value: &str, color: Color32) {
    egui::Frame::none()
        .fill(BG_SUBCARD)
        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
        .rounding(Rounding::same(6.0))
        .inner_margin(egui::Margin::symmetric(14.0, 10.0))
        .show(ui, |ui| {
            ui.vertical(|ui| {
                ui.label(RichText::new(label).size(11.0).color(TEXT_MUTED));
                ui.label(RichText::new(value).strong().size(20.0).color(color));
            });
        });
}

pub fn run_gui(opts: CliOptions) -> Result<(), String> {
    let native_options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([860.0, 740.0])
            .with_min_inner_size([720.0, 580.0])
            .with_title(format!("{} v{}", APP_NAME, APP_VERSION)),
        ..Default::default()
    };

    eframe::run_native(
        APP_NAME,
        native_options,
        Box::new(move |cc| {
            let mut visuals = egui::Visuals::dark();
            visuals.panel_fill = BG_CANVAS;
            visuals.window_fill = BG_CARD;
            cc.egui_ctx.set_visuals(visuals);
            Ok(Box::new(BenchApp::new(&opts)))
        }),
    )
    .map_err(|e| format!("GUI failed: {}", e))
}
