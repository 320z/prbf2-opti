use std::fs::{self, File};
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use zip::write::SimpleFileOptions;
use zip::{ZipArchive, ZipWriter};

use crate::constants::{
    DLL_BF2_OPENAL, DLL_D3D9, DLL_MEMORY, DLL_PR_OPTI, DLL_PR_QOL, STAGE_DIR_NAME,
};
use crate::detect::{find_dir_ci, find_file_ci, InstallInspection};
use crate::manifest::{HotzoneSpec, PreparedAssets};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RunVariant {
    Retail,
    OptiFullstack,
}

impl RunVariant {
    pub fn slug(self) -> &'static str {
        match self {
            Self::Retail => "retail",
            Self::OptiFullstack => "opti",
        }
    }

    pub fn display(self) -> &'static str {
        match self {
            Self::Retail => "Retail (Stock)",
            Self::OptiFullstack => "PR Opti Fullstack",
        }
    }
}

/// Non-destructive isolated staging workspace inside `<PR_ROOT>\_prbench_stage\`.
/// Uses NTFS directory junctions (zero admin) on Windows and symlinks on Linux.
/// Drops cleanly on exit without ever touching retail files or real user Documents.
pub struct BenchStage {
    pub stage_dir: PathBuf,
    pub docs_dir: PathBuf,
    pub demos_dir: PathBuf,
    pub src_factions_zip: Option<PathBuf>,
    pub stage_factions_zip: PathBuf,
}

impl BenchStage {
    pub fn create(pr_root: &Path, inspect: &InstallInspection, assets: &PreparedAssets) -> Result<Self, String> {
        let stage_dir = pr_root.join(STAGE_DIR_NAME);
        if stage_dir.exists() {
            cleanup_stage_dir(&stage_dir)?;
        }
        fs::create_dir_all(&stage_dir)
            .map_err(|e| format!("Failed creating staging dir {}: {}", stage_dir.display(), e))?;

        let docs_dir = stage_dir.join("_bench_docs");
        fs::create_dir_all(&docs_dir)
            .map_err(|e| format!("Failed creating isolated docs dir: {}", e))?;

        let demos_dir = stage_dir.join("demos");
        fs::create_dir_all(&demos_dir)
            .map_err(|e| format!("Failed creating staging demos dir: {}", e))?;

        // Mirror top-level entries from retail PR root into staging, EXCLUDING mods (handled below),
        // third-party d3d9.dll, existing pr_opti/pr_qol DLLs/INIs/logs, and previous staging dirs.
        let skip_names = [
            "mods",
            "demos",
            STAGE_DIR_NAME,
            ".pr_opti_backup",
            ".pr_opti_state.json",
            "d3d9.dll",
            "d3d9_chain.dll",
            "d3d9_loader.log",
            "pr_opti.dll",
            "pr_opti.ini",
            "pr_opti.log",
            "pr_opti_crash.log",
            "pr_opti_crash.dmp",
            "pr_qol.dll",
            "pr_qol.ini",
            "pr_qol.log",
            "memory.dll",
            "bf2openal.dll",
            "timedemo_report.txt",
            "timedemo_frametimes.csv",
        ];

        let root_entries = fs::read_dir(pr_root)
            .map_err(|e| format!("Failed reading PR root {}: {}", pr_root.display(), e))?;
        for entry in root_entries.flatten() {
            let name = entry.file_name();
            let name_str = name.to_string_lossy();
            if skip_names.iter().any(|s| name_str.eq_ignore_ascii_case(s)) {
                continue;
            }
            let src = entry.path();
            let dst = stage_dir.join(&name);
            let meta = fs::symlink_metadata(&src).map_err(|e| format!("stat {}: {}", src.display(), e))?;
            if meta.is_dir() {
                link_dir(&src, &dst)?;
            } else {
                // Copy executables & small root DLLs directly so Windows app-dir DLL lookup resolves inside stage_dir
                copy_or_hardlink(&src, &dst)?;
            }
        }

        // Mirror `mods/` with `mods/pr/` keeping its own isolated `demos` folder while junctioning heavy subdirs
        let src_mods = find_dir_ci(pr_root, "mods")
            .ok_or_else(|| format!("Missing mods/ directory in {}", pr_root.display()))?;
        let dst_mods = stage_dir.join("mods");
        fs::create_dir_all(&dst_mods)
            .map_err(|e| format!("Failed creating {}: {}", dst_mods.display(), e))?;

        let mut src_factions_zip = None;
        let stage_factions_zip = dst_mods.join("pr").join("content").join("factions_server.zip");

        for entry in fs::read_dir(&src_mods)
            .map_err(|e| format!("Failed reading {}: {}", src_mods.display(), e))?
            .flatten()
        {
            let name = entry.file_name();
            let name_str = name.to_string_lossy();
            let src = entry.path();
            let dst = dst_mods.join(&name);
            if name_str.eq_ignore_ascii_case("pr") && src.is_dir() {
                fs::create_dir_all(&dst)
                    .map_err(|e| format!("Failed creating {}: {}", dst.display(), e))?;
                for pr_entry in fs::read_dir(&src)
                    .map_err(|e| format!("Failed reading {}: {}", src.display(), e))?
                    .flatten()
                {
                    let pname = pr_entry.file_name();
                    let pname_str = pname.to_string_lossy();
                    if pname_str.eq_ignore_ascii_case("demos") {
                        continue;
                    }
                    let psrc = pr_entry.path();
                    let pdst = dst.join(&pname);
                    if pname_str.eq_ignore_ascii_case("content") && psrc.is_dir() {
                        // Mirror content/ so we can swap factions_server.zip per demo layer without touching retail
                        fs::create_dir_all(&pdst)
                            .map_err(|e| format!("Failed creating {}: {}", pdst.display(), e))?;
                        for ce in fs::read_dir(&psrc)
                            .map_err(|e| format!("Failed reading {}: {}", psrc.display(), e))?
                            .flatten()
                        {
                            let cname = ce.file_name();
                            let csrc = ce.path();
                            let cdst = pdst.join(&cname);
                            if cname.to_string_lossy().eq_ignore_ascii_case("factions_server.zip") {
                                src_factions_zip = Some(csrc.clone());
                                copy_or_hardlink(&csrc, &cdst)?;
                            } else if csrc.is_dir() {
                                link_dir(&csrc, &cdst)?;
                            } else {
                                copy_or_hardlink(&csrc, &cdst)?;
                            }
                        }
                    } else if psrc.is_dir() {
                        link_dir(&psrc, &pdst)?;
                    } else {
                        copy_or_hardlink(&psrc, &pdst)?;
                    }
                }
                fs::create_dir_all(dst.join("demos")).ok();
            } else if src.is_dir() {
                link_dir(&src, &dst)?;
            } else {
                copy_or_hardlink(&src, &dst)?;
            }
        }

        // Install bench measurement hook as `d3d9.dll` in staging (used identically by BOTH Retail & Opti)
        fs::copy(&assets.bench_d3d9_dll, stage_dir.join(DLL_D3D9)).map_err(|e| {
            format!(
                "Failed staging bench d3d9.dll from {}: {}",
                assets.bench_d3d9_dll.display(),
                e
            )
        })?;

        // Seed verified stock Memory.dll & BF2OpenAL.dll initially
        let stock_mem = inspect
            .stock_memory_path
            .as_ref()
            .ok_or_else(|| "Verified stock Memory.dll not found".to_string())?;
        fs::copy(stock_mem, stage_dir.join(DLL_MEMORY))
            .map_err(|e| format!("Failed staging stock Memory.dll: {}", e))?;

        if let Some(stock_oal) = &inspect.stock_openal_path {
            fs::copy(stock_oal, stage_dir.join(DLL_BF2_OPENAL))
                .map_err(|e| format!("Failed staging stock BF2OpenAL.dll: {}", e))?;
        } else if let Some(orig_oal) = find_file_ci(pr_root, DLL_BF2_OPENAL) {
            fs::copy(&orig_oal, stage_dir.join(DLL_BF2_OPENAL)).ok();
        }

        Ok(Self {
            stage_dir,
            docs_dir,
            demos_dir,
            src_factions_zip,
            stage_factions_zip,
        })
    }

    /// Pin `setLayerMode.tweak` inside staging's `mods/pr/content/factions_server.zip`
    /// so battle demos load the exact faction/layer templates they were recorded on.
    pub fn apply_demo_layer(&self, map_id: &str) -> Result<(), String> {
        let Some(src_zip) = &self.src_factions_zip else {
            return Ok(());
        };
        let Some((gm, layer)) = parse_demo_layer(map_id) else {
            return Ok(());
        };
        let tweak_body = format!(
            "var v_mode\r\nvar v_layer\r\nv_mode = \"{}\"\r\nv_layer = \"{}\"\r\n",
            gm, layer
        );

        let in_file = File::open(src_zip)
            .map_err(|e| format!("Failed opening {}: {}", src_zip.display(), e))?;
        let mut zin = ZipArchive::new(in_file)
            .map_err(|e| format!("Invalid factions_server.zip: {}", e))?;

        let tmp = self.stage_factions_zip.with_extension("zip.tmp");
        {
            let out_file = File::create(&tmp)
                .map_err(|e| format!("Failed creating {}: {}", tmp.display(), e))?;
            let mut zout = ZipWriter::new(out_file);
            let opts = SimpleFileOptions::default()
                .compression_method(zip::CompressionMethod::Deflated);

            for i in 0..zin.len() {
                let mut entry = zin
                    .by_index(i)
                    .map_err(|e| format!("Read factions_server.zip entry: {}", e))?;
                let ename = entry.name().to_string();
                if entry.is_dir() {
                    zout.add_directory(&ename, opts).ok();
                } else {
                    zout.start_file(&ename, opts)
                        .map_err(|e| format!("Write zip entry {}: {}", ename, e))?;
                    if ename.to_ascii_lowercase().contains("setlayermode.tweak") {
                        zout.write_all(tweak_body.as_bytes())
                            .map_err(|e| format!("Write setLayerMode.tweak: {}", e))?;
                    } else {
                        let mut buf = Vec::new();
                        entry
                            .read_to_end(&mut buf)
                            .map_err(|e| format!("Read entry {}: {}", ename, e))?;
                        zout.write_all(&buf)
                            .map_err(|e| format!("Copy entry {}: {}", ename, e))?;
                    }
                }
            }
            zout.finish().map_err(|e| format!("Finish factions_server.zip: {}", e))?;
        }
        let _ = fs::remove_file(&self.stage_factions_zip);
        fs::rename(&tmp, &self.stage_factions_zip)
            .map_err(|e| format!("Swap factions_server.zip: {}", e))?;
        Ok(())
    }

    /// Seed isolated PR:BF2 profile (VSync OFF, High quality, AA Off, NO stub General.con).
    pub fn seed_profile(&self, docs_root: &Path, width: u32, height: u32) -> Result<(), String> {
        let video_con = format!(
            "VideoSettings.setTerrainQuality 3\r\n\
             VideoSettings.setGeometryQuality 3\r\n\
             VideoSettings.setLightingQuality 3\r\n\
             VideoSettings.setDynamicLightingQuality 3\r\n\
             VideoSettings.setDynamicShadowsQuality 3\r\n\
             VideoSettings.setEffectsQuality 3\r\n\
             VideoSettings.setTextureQuality 3\r\n\
             VideoSettings.setTextureFilteringQuality 3\r\n\
             VideoSettings.setResolution {}x{}@60Hz\r\n\
             VideoSettings.setAntialiasing Off\r\n\
             VideoSettings.setViewDistanceScale 1\r\n\
             VideoSettings.setVideoOptionScheme 2\r\n",
            width, height
        );
        let launcher_con = "\
LauncherSettings.setFullscreen 0\r\n\
LauncherSettings.setVSync 0\r\n\
LauncherSettings.setNoLods 0\r\n\
LauncherSettings.useAdvancedShaders 1\r\n\
LauncherSettings.setStaticsLodScale 1.0\r\n\
LauncherSettings.setOvergrowthLodScale 1.0\r\n\
LauncherSettings.setOvergrowthLodFade 0\r\n\
LauncherSettings.hwMouseEnabled 0\r\n";

        let audio_con = "\
AudioSettings.setVoipEnabled 0\r\n\
AudioSettings.setVoipPlaybackVolume 1\r\n\
AudioSettings.setVoipCaptureVolume 1\r\n\
AudioSettings.setVoipCaptureThreshold 0.1\r\n\
AudioSettings.setVoipBoostEnabled 0\r\n\
AudioSettings.setVoipUsePushToTalk 1\r\n\
AudioSettings.setProvider \"hardware\"\r\n\
AudioSettings.setSoundQuality \"High\"\r\n\
AudioSettings.setEffectsVolume 0.3\r\n\
AudioSettings.setMusicVolume 0.3\r\n\
AudioSettings.setHelpVoiceVolume 1\r\n\
AudioSettings.setEnglishOnlyVoices 0\r\n\
AudioSettings.setEnableEAX 1\r\n\
AudioSettings.setForceNumberOfVoices 128\r\n";

        let global_con = "\
GlobalSettings.setDefaultUser \"0001\"\r\n\
GlobalSettings.setNamePrefix \"\"\r\n";

        let profile_con = "\
LocalProfile.setName \"PRBench\"\r\n\
LocalProfile.setNick \"PRBench\"\r\n\
LocalProfile.setGamespyNick \"\"\r\n\
LocalProfile.setTotalPlayedTime 0\r\n\
LocalProfile.setNumTimesLoggedIn 1\r\n";

        for game_dir in ["ProjectReality", "Battlefield 2"] {
            let prof_root = docs_root.join(game_dir).join("Profiles");
            for slot in ["Default", "0001"] {
                let slot_dir = prof_root.join(slot);
                fs::create_dir_all(&slot_dir)
                    .map_err(|e| format!("Failed creating profile dir {}: {}", slot_dir.display(), e))?;
                fs::write(slot_dir.join("Video.con"), &video_con)
                    .map_err(|e| format!("Failed writing Video.con: {}", e))?;
                fs::write(slot_dir.join("Launcher.con"), launcher_con)
                    .map_err(|e| format!("Failed writing Launcher.con: {}", e))?;
                fs::write(slot_dir.join("Audio.con"), audio_con)
                    .map_err(|e| format!("Failed writing Audio.con: {}", e))?;
                fs::write(slot_dir.join("Profile.con"), profile_con)
                    .map_err(|e| format!("Failed writing Profile.con: {}", e))?;
                // Never leave a stub General.con with setAutoReady 1 (causes exit code 5!)
                let gen = slot_dir.join("General.con");
                if gen.is_file() {
                    let _ = fs::remove_file(gen);
                }
            }
            fs::write(prof_root.join("Global.con"), global_con)
                .map_err(|e| format!("Failed writing Global.con: {}", e))?;
        }
        Ok(())
    }

    /// Configure staging DLLs for either Retail baseline or PR Opti Fullstack (with clean default configs).
    pub fn configure_variant(
        &self,
        variant: RunVariant,
        pr_root: &Path,
        inspect: &InstallInspection,
        assets: &PreparedAssets,
    ) -> Result<(Option<PathBuf>, Option<PathBuf>), String> {
        // Clear stale logs, dumps, INIs, and runtime DLLs from prior run so defaults are guaranteed
        for fname in [
            DLL_PR_OPTI,
            DLL_PR_QOL,
            "pr_opti.ini",
            "pr_qol.ini",
            "pr_opti.log",
            "pr_qol.log",
            "pr_opti_crash.log",
            "pr_opti_crash.dmp",
            "timedemo_report.txt",
            "timedemo_frametimes.csv",
        ] {
            let p = self.stage_dir.join(fname);
            if p.exists() {
                let _ = fs::remove_file(&p);
            }
        }

        match variant {
            RunVariant::Retail => {
                let stock_mem = inspect
                    .stock_memory_path
                    .as_ref()
                    .ok_or_else(|| "Stock Memory.dll missing".to_string())?;
                fs::copy(stock_mem, self.stage_dir.join(DLL_MEMORY))
                    .map_err(|e| format!("Failed copying stock Memory.dll: {}", e))?;

                if let Some(stock_oal) = &inspect.stock_openal_path {
                    fs::copy(stock_oal, self.stage_dir.join(DLL_BF2_OPENAL))
                        .map_err(|e| format!("Failed copying stock BF2OpenAL.dll: {}", e))?;
                } else if let Some(orig_oal) = find_file_ci(pr_root, DLL_BF2_OPENAL) {
                    fs::copy(&orig_oal, self.stage_dir.join(DLL_BF2_OPENAL)).ok();
                }
                Ok((None, None))
            }
            RunVariant::OptiFullstack => {
                fs::copy(&assets.opti_memory_dll, self.stage_dir.join(DLL_MEMORY))
                    .map_err(|e| format!("Failed copying opti Memory.dll: {}", e))?;

                if let Some(opti_oal) = &assets.opti_openal_dll {
                    fs::copy(opti_oal, self.stage_dir.join(DLL_BF2_OPENAL))
                        .map_err(|e| format!("Failed copying opti BF2OpenAL.dll: {}", e))?;
                }

                let opt_dst = self.stage_dir.join(DLL_PR_OPTI);
                fs::copy(&assets.pr_opti_dll, &opt_dst)
                    .map_err(|e| format!("Failed copying pr_opti.dll: {}", e))?;

                let qol_dst = if let Some(qol_src) = &assets.pr_qol_dll {
                    let dst = self.stage_dir.join(DLL_PR_QOL);
                    fs::copy(qol_src, &dst)
                        .map_err(|e| format!("Failed copying pr_qol.dll: {}", e))?;
                    Some(dst)
                } else {
                    None
                };

                // Note: Intentionally omit pr_opti.ini and pr_qol.ini so both DLLs run with their exact
                // compiled-in default settings (full optimization stack + safe QoL defaults, crash_dumps=1).
                Ok((Some(opt_dst), qol_dst))
            }
        }
    }

    /// Stage demo/cam files and write the timedemo `.con` script into `demos/`.
    pub fn stage_demo_run(
        &self,
        map: &HotzoneSpec,
        run_label: &str,
        width: u32,
        height: u32,
        fps: u32,
    ) -> Result<String, String> {
        let demo_name = map
            .demo_path
            .file_name()
            .ok_or_else(|| "Invalid demo path".to_string())?
            .to_string_lossy()
            .to_string();
        let cam_name = map
            .cam_path
            .file_name()
            .ok_or_else(|| "Invalid cam path".to_string())?
            .to_string_lossy()
            .to_string();

        let demo_dst = self.demos_dir.join(&demo_name);
        if !demo_dst.exists() {
            copy_or_hardlink(&map.demo_path, &demo_dst)?;
        }
        let cam_dst = self.demos_dir.join(&cam_name);
        if !cam_dst.exists() {
            copy_or_hardlink(&map.cam_path, &cam_dst)?;
        }

        let con_name = format!("prbench_{}.con", run_label);
        let con_path = self.demos_dir.join(&con_name);
        let con_text = format!(
            "demo.demoMode playback\r\n\
             demo.demoFile demos/{}\r\n\
             demo.cameraMode playback\r\n\
             demo.cameraFile demos/{}\r\n\
             demo.renderWidth {}\r\n\
             demo.renderHeight {}\r\n\
             demo.renderFps {}\r\n\
             demo.renderFieldOfView 85.0\r\n\
             demo.syncCameraAndDemo 1\r\n\
             demo.timedemo 1\r\n",
            demo_name, cam_name, width, height, fps
        );
        fs::write(&con_path, con_text)
            .map_err(|e| format!("Failed writing {}: {}", con_path.display(), e))?;
        Ok(format!("demos/{}", con_name))
    }

    pub fn cleanup(&self) {
        let _ = cleanup_stage_dir(&self.stage_dir);
    }
}

impl Drop for BenchStage {
    fn drop(&mut self) {
        self.cleanup();
    }
}

fn parse_demo_layer(map_id: &str) -> Option<(String, u32)> {
    // Parse trailing `_gpm_<mode>_<layer>` e.g. `reichswald_battle_gpm_cq_32` -> ("gpm_cq", 32)
    let lower = map_id.to_ascii_lowercase();
    let idx = lower.rfind("_gpm_")?;
    let tail = &lower[idx + 1..]; // "gpm_cq_32"
    let (gm, layer_str) = tail.rsplit_once('_')?;
    let layer = layer_str.parse::<u32>().ok()?;
    if gm.starts_with("gpm_") && layer > 0 {
        Some((gm.to_string(), layer))
    } else {
        None
    }
}

fn copy_or_hardlink(src: &Path, dst: &Path) -> Result<(), String> {
    if dst.exists() {
        let _ = fs::remove_file(dst);
    }
    if fs::hard_link(src, dst).is_ok() {
        return Ok(());
    }
    fs::copy(src, dst)
        .map_err(|e| format!("Failed copying {} -> {}: {}", src.display(), dst.display(), e))?;
    Ok(())
}

#[cfg(windows)]
fn link_dir(src: &Path, dst: &Path) -> Result<(), String> {
    use std::os::windows::process::CommandExt;
    use std::process::Command;

    const CREATE_NO_WINDOW: u32 = 0x0800_0000;
    let status = Command::new("cmd")
        .args(["/C", "mklink", "/J"])
        .arg(dst)
        .arg(src)
        .creation_flags(CREATE_NO_WINDOW)
        .output()
        .map_err(|e| format!("Failed running mklink /J: {}", e))?;
    if !status.status.success() {
        return Err(format!(
            "mklink /J {} -> {} failed: {}",
            dst.display(),
            src.display(),
            String::from_utf8_lossy(&status.stderr)
        ));
    }
    Ok(())
}

#[cfg(unix)]
fn link_dir(src: &Path, dst: &Path) -> Result<(), String> {
    std::os::unix::fs::symlink(src, dst)
        .map_err(|e| format!("Failed symlinking {} -> {}: {}", dst.display(), src.display(), e))
}

/// Safely remove a staging dir containing NTFS directory junctions (NEVER recurse into junction targets!).
pub fn cleanup_stage_dir(dir: &Path) -> Result<(), String> {
    if !dir.exists() {
        return Ok(());
    }
    #[cfg(windows)]
    {
        remove_dir_junction_safe(dir)
    }
    #[cfg(not(windows))]
    {
        fs::remove_dir_all(dir)
            .map_err(|e| format!("Failed removing {}: {}", dir.display(), e))
    }
}

#[cfg(windows)]
fn remove_dir_junction_safe(path: &Path) -> Result<(), String> {
    use std::os::windows::fs::MetadataExt;
    const FILE_ATTRIBUTE_REPARSE_POINT: u32 = 0x0400;

    let meta = match fs::symlink_metadata(path) {
        Ok(m) => m,
        Err(_) => return Ok(()),
    };

    if (meta.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT) != 0 {
        // Junction / symlink: unlink the reparse point ONLY, never walk inside target!
        let _ = fs::remove_dir(path).or_else(|_| fs::remove_file(path));
        return Ok(());
    }

    if meta.is_dir() {
        if let Ok(entries) = fs::read_dir(path) {
            for e in entries.flatten() {
                let _ = remove_dir_junction_safe(&e.path());
            }
        }
        fs::remove_dir(path).map_err(|e| format!("Failed removing dir {}: {}", path.display(), e))?;
    } else {
        fs::remove_file(path).map_err(|e| format!("Failed removing file {}: {}", path.display(), e))?;
    }
    Ok(())
}
