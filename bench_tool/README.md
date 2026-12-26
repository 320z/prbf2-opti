# PR Opti Benchmark (`pr-opti-bench`)

Standalone cross-platform (Windows x64 & Linux x64) Rust + `egui` benchmark & telemetry runner for **Project Reality: BF2** (`Retail Stock` vs `PR Opti Fullstack` default settings).

## What It Does
1. **Auto-detects & verifies** your retail PR:BF2 v1.9.0.1 install (and automatically finds backed-up stock `Memory.dll` / `BF2OpenAL.dll` if `pr-opti-manager` is already installed).
2. **Downloads & SHA-256 verifies** the latest runtime fullstack (`manifest.json`) and curated battle demo suite (`bench_manifest.json`, cached locally so re-runs don't re-download).
3. **Never modifies retail files or `Documents\Project Reality`:**
   - Stages into `<PR_ROOT>\_prbench_stage\` using NTFS directory junctions (zero admin required) on Windows and symlinks on Linux.
   - Redirects `SHGetFolderPath` / `SHGetKnownFolderPath` inside `bench/hook/d3d9.dll` (`PRBENCH_DOCS_DIR`) to an isolated benchmark profile.
4. **Smart Auto-Resolution & DPI Handling:**
   - Queries true physical monitor dimensions (Per-Monitor V2 DPI-aware manifest + `__COMPAT_LAYER=HIGHDPIAWARE`).
   - Screens `>= 1920x1080` -> `1920x1080` (borderless if exact 1080p, centered windowed on 1440p/4K).
   - Screens `< 1920x1080` -> `1280x720` (borderless on 1366x768/720p laptops to prevent taskbar clipping).
5. **Crash, Hang, Regression & Visual Sanity Catching:**
   - Suppresses blocking WER error dialogs (`SEM_NOGPFAULTERRORBOX`).
   - Phase-aware watchdog (`prbench_phase.txt`) captures an out-of-process all-thread `MiniDumpWriteDump` if `PRBF2.exe` deadlocks, and harvests `pr_opti_crash.{log,dmp}` + logs on crashes.
   - Tracks 66-scope CPU profiles (`--cpu-profile`), load times, stutter counts (`>33.3ms` / `>50ms`), 32-bit VA headroom, FPS-cap detection, and Retail vs Opti visual sanity screenshots.
6. **Outputs:**
   - Self-contained offline `report.html` (inline SVG charts, frametime curves, CPU deltas, visual thumbnails).
   - Privacy-scrubbed `pr_opti_bench_*.zip` (usernames & personal paths redacted) + one-click **Copy Discord Summary**.

## Building
```bash
bash bench/hook/build.sh
bash bench_tool/build.sh all
```

## Packaging a Benchmark Suite Release
```bash
python3 bench/package_bench_suite.py --suite-version bench-suite-v1 --out dist/bench-suite-v1
```

## Aggregating Community Submissions
```bash
python3 bench/aggregate_community.py path/to/submitted_zips/
```
