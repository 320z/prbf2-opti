use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::fs::{self, File};
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};
use std::time::Duration;
use zip::ZipArchive;

use crate::constants::{
    bench_manifest_url, runtime_manifest_url, CURATED_MAPS, DLL_BF2_OPENAL, DLL_MEMORY,
    DLL_PR_OPTI, DLL_PR_QOL,
};
use crate::hash::sha256_file;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct RuntimeBundleInfo {
    pub url: String,
    #[serde(default)]
    pub sha256: String,
    #[serde(default)]
    pub files: BTreeMap<String, String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct RuntimeManifest {
    pub schema_version: u32,
    pub version: String,
    #[serde(default)]
    pub qol_version: String,
    #[serde(default)]
    pub released_at: String,
    #[serde(default)]
    pub notes: String,
    pub runtime: RuntimeBundleInfo,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BenchHookAsset {
    pub url: String,
    pub sha256: String,
    #[serde(default)]
    pub dll_sha256: String,
    #[serde(default)]
    pub size_bytes: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BenchMapAsset {
    pub id: String,
    pub display_name: String,
    #[serde(default)]
    pub biome: String,
    #[serde(default)]
    pub in_quick_suite: bool,
    pub url: String,
    pub sha256: String,
    #[serde(default)]
    pub size_bytes: u64,
    #[serde(default)]
    pub demo_file: String,
    #[serde(default)]
    pub cam_file: String,
    #[serde(default)]
    pub hotzone_file: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BenchManifest {
    pub schema_version: u32,
    pub suite_version: String,
    #[serde(default)]
    pub released_at: String,
    pub hook: BenchHookAsset,
    pub maps: Vec<BenchMapAsset>,
}

#[derive(Debug, Clone)]
pub struct HotzoneSpec {
    pub id: String,
    pub display_name: String,
    pub demo_path: PathBuf,
    pub cam_path: PathBuf,
    pub skip_ticks_to_cam: u32,
    pub cam_samples: u32,
    #[allow(dead_code)]
    pub duration_sec: f64,
}

#[derive(Debug, Clone)]
pub struct PreparedAssets {
    pub runtime_version: String,
    pub qol_version: String,
    pub suite_version: String,
    pub bench_d3d9_dll: PathBuf,
    pub pr_opti_dll: PathBuf,
    pub pr_qol_dll: Option<PathBuf>,
    pub opti_memory_dll: PathBuf,
    pub opti_openal_dll: Option<PathBuf>,
    pub maps: Vec<HotzoneSpec>,
}

#[derive(Debug, Clone)]
pub struct AssetSourceConfig {
    pub github_repo: String,
    pub suite_tag: String,
    pub local_runtime_dir: Option<PathBuf>,
    pub local_suite_dir: Option<PathBuf>,
}

pub fn cache_root_dir() -> PathBuf {
    if let Some(base) = dirs::data_local_dir() {
        return base.join("pr-opti-bench").join("cache");
    }
    std::env::temp_dir().join("pr-opti-bench-cache")
}

fn http_agent() -> ureq::Agent {
    ureq::AgentBuilder::new()
        .timeout_connect(Duration::from_secs(15))
        .timeout_read(Duration::from_secs(120))
        .user_agent("pr-opti-bench/0.1")
        .build()
}

fn fetch_json_url<T: for<'de> Deserialize<'de>>(url: &str) -> Result<T, String> {
    let resp = http_agent()
        .get(url)
        .call()
        .map_err(|e| format!("GET {} failed: {}", url, e))?;
    let body = resp
        .into_string()
        .map_err(|e| format!("Failed reading {}: {}", url, e))?;
    serde_json::from_str(&body).map_err(|e| format!("Failed parsing JSON from {}: {}", url, e))
}

pub fn download_verified<F: FnMut(u64, u64)>(
    url: &str,
    dest: &Path,
    expected_sha256: &str,
    mut on_progress: F,
) -> Result<(), String> {
    if dest.is_file() && !expected_sha256.is_empty() {
        if let Ok(existing) = sha256_file(dest) {
            if existing.eq_ignore_ascii_case(expected_sha256) {
                let sz = fs::metadata(dest).map(|m| m.len()).unwrap_or(0);
                on_progress(sz, sz);
                return Ok(());
            }
        }
    }

    if let Some(parent) = dest.parent() {
        fs::create_dir_all(parent)
            .map_err(|e| format!("Failed creating cache dir {}: {}", parent.display(), e))?;
    }

    let resp = http_agent()
        .get(url)
        .call()
        .map_err(|e| format!("Download failed ({}): {}", url, e))?;

    let total = resp
        .header("Content-Length")
        .and_then(|v| v.parse::<u64>().ok())
        .unwrap_or(0);

    let tmp = dest.with_extension("download.tmp");
    {
        let mut reader = resp.into_reader();
        let mut out = File::create(&tmp)
            .map_err(|e| format!("Failed creating {}: {}", tmp.display(), e))?;
        let mut buf = [0u8; 65536];
        let mut done = 0u64;
        loop {
            let n = reader
                .read(&mut buf)
                .map_err(|e| format!("Read error from {}: {}", url, e))?;
            if n == 0 {
                break;
            }
            out.write_all(&buf[..n])
                .map_err(|e| format!("Write error to {}: {}", tmp.display(), e))?;
            done += n as u64;
            on_progress(done, total);
        }
        out.flush().ok();
    }

    if !expected_sha256.is_empty() {
        let actual = sha256_file(&tmp).map_err(|e| format!("Hash error: {}", e))?;
        if !actual.eq_ignore_ascii_case(expected_sha256) {
            let _ = fs::remove_file(&tmp);
            return Err(format!(
                "SHA-256 mismatch for {}: expected {}, got {}",
                url, expected_sha256, actual
            ));
        }
    }

    let _ = fs::remove_file(dest);
    fs::rename(&tmp, dest)
        .map_err(|e| format!("Failed moving {} -> {}: {}", tmp.display(), dest.display(), e))?;
    Ok(())
}

pub fn extract_zip(zip_path: &Path, out_dir: &Path) -> Result<(), String> {
    fs::create_dir_all(out_dir)
        .map_err(|e| format!("Failed creating {}: {}", out_dir.display(), e))?;
    let file = File::open(zip_path)
        .map_err(|e| format!("Failed opening {}: {}", zip_path.display(), e))?;
    let mut archive = ZipArchive::new(file)
        .map_err(|e| format!("Invalid zip {}: {}", zip_path.display(), e))?;

    for i in 0..archive.len() {
        let mut entry = archive
            .by_index(i)
            .map_err(|e| format!("Zip read error in {}: {}", zip_path.display(), e))?;
        let Some(rel) = entry.enclosed_name().map(|p| p.to_path_buf()) else {
            continue;
        };
        let target = out_dir.join(rel);
        if entry.is_dir() {
            fs::create_dir_all(&target).ok();
        } else {
            if let Some(p) = target.parent() {
                fs::create_dir_all(p).ok();
            }
            let mut out = File::create(&target)
                .map_err(|e| format!("Failed extracting {}: {}", target.display(), e))?;
            io::copy(&mut entry, &mut out)
                .map_err(|e| format!("Failed writing {}: {}", target.display(), e))?;
        }
    }
    Ok(())
}

pub fn load_hotzone_spec(
    hotzone_json: &Path,
    fallback_id: &str,
    fallback_display: &str,
    search_dirs: &[PathBuf],
) -> Result<HotzoneSpec, String> {
    let raw = fs::read_to_string(hotzone_json)
        .map_err(|e| format!("Failed reading {}: {}", hotzone_json.display(), e))?;
    let v: serde_json::Value = serde_json::from_str(&raw)
        .map_err(|e| format!("Invalid hotzone JSON {}: {}", hotzone_json.display(), e))?;

    let base_name = v
        .get("base_name")
        .and_then(|x| x.as_str())
        .unwrap_or(fallback_id)
        .to_string();

    let demo_raw = v
        .pointer("/demo/demo_path")
        .and_then(|x| x.as_str())
        .unwrap_or("");
    let cam_raw = v
        .pointer("/cam/cam_path")
        .and_then(|x| x.as_str())
        .unwrap_or("");

    let demo_name = Path::new(demo_raw)
        .file_name()
        .map(|s| s.to_string_lossy().to_string())
        .unwrap_or_else(|| format!("{}.bf2demo", base_name));
    let cam_name = Path::new(cam_raw)
        .file_name()
        .map(|s| s.to_string_lossy().to_string())
        .unwrap_or_else(|| format!("{}.bf2cam", base_name));

    let resolve = |raw_p: &str, fname: &str| -> Result<PathBuf, String> {
        let p = Path::new(raw_p);
        if p.is_absolute() && p.is_file() {
            return Ok(p.to_path_buf());
        }
        if let Some(parent) = hotzone_json.parent() {
            let c1 = parent.join(fname);
            if c1.is_file() {
                return Ok(c1);
            }
        }
        for d in search_dirs {
            let c1 = d.join(fname);
            if c1.is_file() {
                return Ok(c1);
            }
            let c2 = d.join(raw_p);
            if c2.is_file() {
                return Ok(c2);
            }
        }
        Err(format!("Could not locate {} for hotzone {}", fname, base_name))
    };

    let demo_path = resolve(demo_raw, &demo_name)?;
    let cam_path = resolve(cam_raw, &cam_name)?;
    let skip_ticks_to_cam = v
        .get("skip_ticks_to_cam")
        .and_then(|x| x.as_u64())
        .unwrap_or(0) as u32;
    let cam_samples = v
        .pointer("/cam/samples")
        .and_then(|x| x.as_u64())
        .unwrap_or(3300) as u32;
    let duration_sec = v
        .pointer("/cam/duration_sec")
        .and_then(|x| x.as_f64())
        .unwrap_or(110.0);

    Ok(HotzoneSpec {
        id: base_name,
        display_name: fallback_display.to_string(),
        demo_path,
        cam_path,
        skip_ticks_to_cam,
        cam_samples,
        duration_sec,
    })
}

/// Resolve and download/verify all runtime DLLs, bench hook DLL, and selected maps.
pub fn prepare_assets<F: FnMut(&str)>(
    cfg: &AssetSourceConfig,
    selected_map_ids: &[String],
    mut status_cb: F,
) -> Result<PreparedAssets, String> {
    if selected_map_ids.is_empty() {
        return Err("No maps selected for benchmarking".to_string());
    }
    let cache = cache_root_dir();
    fs::create_dir_all(&cache).ok();

    // 1. Resolve Runtime fullstack DLLs (local dir OR GitHub latest manifest.json)
    let (runtime_version, qol_version, rt_dir) = if let Some(local_rt) = &cfg.local_runtime_dir {
        status_cb(&format!("Using local runtime DLLs: {}", local_rt.display()));
        let ver = fs::read_to_string(local_rt.join("version.txt"))
            .ok()
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| "local".to_string());
        let qver = fs::read_to_string(local_rt.join("qol_version.txt"))
            .ok()
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| "local".to_string());
        (ver, qver, local_rt.clone())
    } else {
        let url = runtime_manifest_url(&cfg.github_repo);
        status_cb(&format!("Fetching latest runtime manifest from {}...", url));
        let manifest: RuntimeManifest = fetch_json_url(&url)?;
        let rt_cache_zip = cache
            .join("runtime")
            .join(format!("pr-opti-runtime-v{}.zip", manifest.version));
        let rt_extract_dir = cache
            .join("runtime")
            .join(format!("v{}", manifest.version));
        status_cb(&format!("Downloading PR Opti runtime v{}...", manifest.version));
        download_verified(&manifest.runtime.url, &rt_cache_zip, &manifest.runtime.sha256, |_, _| {})?;
        extract_zip(&rt_cache_zip, &rt_extract_dir)?;

        // Verify extracted DLL SHA-256 hashes if listed in manifest
        for (fname, expected) in &manifest.runtime.files {
            let fpath = rt_extract_dir.join(fname);
            if fpath.is_file() && !expected.is_empty() {
                let actual = sha256_file(&fpath)
                    .map_err(|e| format!("Failed hashing {}: {}", fpath.display(), e))?;
                if !actual.eq_ignore_ascii_case(expected) {
                    return Err(format!(
                        "Runtime DLL {} SHA-256 mismatch (expected {}, got {})",
                        fname, expected, actual
                    ));
                }
            }
        }
        (manifest.version, manifest.qol_version, rt_extract_dir)
    };

    let pr_opti_dll = rt_dir.join(DLL_PR_OPTI);
    let opti_memory_dll = rt_dir.join(DLL_MEMORY);
    if !pr_opti_dll.is_file() {
        return Err(format!("Missing {} in {}", DLL_PR_OPTI, rt_dir.display()));
    }
    if !opti_memory_dll.is_file() {
        return Err(format!("Missing {} in {}", DLL_MEMORY, rt_dir.display()));
    }
    let pr_qol_dll = Some(rt_dir.join(DLL_PR_QOL)).filter(|p| p.is_file());
    let opti_openal_dll = Some(rt_dir.join(DLL_BF2_OPENAL)).filter(|p| p.is_file());

    // 2. Resolve Benchmark hook d3d9.dll + selected map hotzones (local dir OR GitHub bench_manifest.json)
    let (suite_version, bench_d3d9_dll, maps) = if let Some(local_suite) = &cfg.local_suite_dir {
        status_cb(&format!("Using local benchmark suite: {}", local_suite.display()));
        // Accept either a packaged suite dir (bench_manifest.json + d3d9.dll + maps) OR repo root / bench/ dir
        let hook_candidates = [
            local_suite.join("bench_d3d9.dll"),
            local_suite.join("d3d9.dll"),
            local_suite.join("build").join("d3d9.dll"),
            local_suite.join("bench").join("build").join("d3d9.dll"),
        ];
        let hook_dll = hook_candidates
            .into_iter()
            .find(|p| p.is_file())
            .ok_or_else(|| {
                format!(
                    "Could not find bench hook d3d9.dll inside {} (run `bash bench/hook/build.sh` first)",
                    local_suite.display()
                )
            })?;

        let search_dirs = vec![
            local_suite.clone(),
            local_suite.join("demos").join("battle"),
            local_suite.join("bench").join("demos").join("battle"),
            local_suite.join("maps"),
        ];

        let mut loaded_maps = Vec::new();
        for map_id in selected_map_ids {
            let disp = CURATED_MAPS
                .iter()
                .find(|m| m.id == map_id)
                .map(|m| m.display_name)
                .unwrap_or(map_id.as_str());
            let hz_name = format!("{}_hotzone.json", map_id);
            let hz_path = search_dirs
                .iter()
                .map(|d| d.join(&hz_name))
                .find(|p| p.is_file())
                .or_else(|| {
                    search_dirs
                        .iter()
                        .map(|d| d.join(map_id).join(&hz_name))
                        .find(|p| p.is_file())
                })
                .ok_or_else(|| {
                    format!(
                        "Hotzone spec {} not found under {}",
                        hz_name,
                        local_suite.display()
                    )
                })?;
            loaded_maps.push(load_hotzone_spec(&hz_path, map_id, disp, &search_dirs)?);
        }
        ("local".to_string(), hook_dll, loaded_maps)
    } else {
        let url = bench_manifest_url(&cfg.github_repo, &cfg.suite_tag);
        status_cb(&format!("Fetching benchmark suite manifest from {}...", url));
        let bman: BenchManifest = fetch_json_url(&url)?;
        let suite_cache = cache.join("suite").join(&bman.suite_version);

        // Download & extract bench hook d3d9.dll
        let hook_zip = suite_cache.join("bench_hook.zip");
        let hook_dir = suite_cache.join("hook");
        status_cb("Downloading benchmark measurement hook (d3d9.dll)...");
        download_verified(&bman.hook.url, &hook_zip, &bman.hook.sha256, |_, _| {})?;
        extract_zip(&hook_zip, &hook_dir)?;
        let hook_dll = if hook_dir.join("d3d9.dll").is_file() {
            hook_dir.join("d3d9.dll")
        } else {
            hook_dir.join("bench_d3d9.dll")
        };
        if !hook_dll.is_file() {
            return Err(format!("bench_hook.zip did not contain d3d9.dll"));
        }
        if !bman.hook.dll_sha256.is_empty() {
            let actual = sha256_file(&hook_dll).map_err(|e| format!("Hash error: {}", e))?;
            if !actual.eq_ignore_ascii_case(&bman.hook.dll_sha256) {
                return Err(format!("bench d3d9.dll SHA-256 mismatch"));
            }
        }

        // Download & extract only selected maps (cached across runs!)
        let mut loaded_maps = Vec::new();
        for (idx, map_id) in selected_map_ids.iter().enumerate() {
            let asset = bman
                .maps
                .iter()
                .find(|m| m.id == *map_id)
                .ok_or_else(|| format!("Map '{}' not found in bench_manifest.json", map_id))?;
            let map_zip = suite_cache.join("maps").join(format!("{}.zip", asset.id));
            let map_dir = suite_cache.join("maps").join(&asset.id);
            let hz_name = if asset.hotzone_file.is_empty() {
                format!("{}_hotzone.json", asset.id)
            } else {
                asset.hotzone_file.clone()
            };
            status_cb(&format!(
                "Downloading map {}/{}: {} ({:.1} MB)...",
                idx + 1,
                selected_map_ids.len(),
                asset.display_name,
                (asset.size_bytes as f64) / (1024.0 * 1024.0)
            ));
            download_verified(&asset.url, &map_zip, &asset.sha256, |_, _| {})?;
            if !map_dir.join(&hz_name).is_file() {
                extract_zip(&map_zip, &map_dir)?;
            }
            loaded_maps.push(load_hotzone_spec(
                &map_dir.join(&hz_name),
                &asset.id,
                &asset.display_name,
                &[map_dir.clone()],
            )?);
        }
        (bman.suite_version, hook_dll, loaded_maps)
    };

    Ok(PreparedAssets {
        runtime_version,
        qol_version,
        suite_version,
        bench_d3d9_dll,
        pr_opti_dll,
        pr_qol_dll,
        opti_memory_dll,
        opti_openal_dll,
        maps,
    })
}
