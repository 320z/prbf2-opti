use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

use crate::constants::{
    BACKUP_DIR_NAME, DLL_BF2_OPENAL, DLL_D3D9, DLL_MEMORY, DLL_PR_OPTI, DLL_PR_QOL,
    KNOWN_GAME_VERSIONS, MEMORY_BACKUP_NAME, OPENAL_BACKUP_NAME,
};
use crate::hash::sha256_file;

#[derive(Debug, Clone)]
pub struct InstallInspection {
    pub valid_dir: bool,
    pub matched_version_label: Option<String>,
    pub prbf2_exe_sha256: Option<String>,
    pub renddx9_sha256: Option<String>,
    /// Verified retail `Memory.dll` path (root if stock, or `.pr_opti_backup/Memory.dll.stock`).
    pub stock_memory_path: Option<PathBuf>,
    /// Verified retail `BF2OpenAL.dll` path (root if stock, or `.pr_opti_backup/BF2OpenAL.dll.stock`).
    pub stock_openal_path: Option<PathBuf>,
    pub existing_pr_opti_installed: bool,
    pub existing_third_party_d3d9: bool,
    pub warnings: Vec<String>,
}

impl InstallInspection {
    pub fn is_ready(&self) -> bool {
        self.valid_dir && self.matched_version_label.is_some() && self.stock_memory_path.is_some()
    }
}

pub fn find_file_ci(dir: &Path, filename: &str) -> Option<PathBuf> {
    let direct = dir.join(filename);
    if direct.is_file() {
        return Some(direct);
    }
    let entries = fs::read_dir(dir).ok()?;
    for entry in entries.flatten() {
        if let Some(name) = entry.file_name().to_str() {
            if name.eq_ignore_ascii_case(filename) && entry.path().is_file() {
                return Some(entry.path());
            }
        }
    }
    None
}

pub fn find_dir_ci(dir: &Path, dirname: &str) -> Option<PathBuf> {
    let direct = dir.join(dirname);
    if direct.is_dir() {
        return Some(direct);
    }
    let entries = fs::read_dir(dir).ok()?;
    for entry in entries.flatten() {
        if let Some(name) = entry.file_name().to_str() {
            if name.eq_ignore_ascii_case(dirname) && entry.path().is_dir() {
                return Some(entry.path());
            }
        }
    }
    None
}

pub fn is_pr_install_dir(dir: &Path) -> bool {
    dir.is_dir()
        && find_file_ci(dir, "PRBF2.exe").is_some()
        && find_file_ci(dir, "RendDX9.dll").is_some()
}

pub fn inspect_install_dir(dir: &Path) -> InstallInspection {
    let exe_path = find_file_ci(dir, "PRBF2.exe");
    let rend_path = find_file_ci(dir, "RendDX9.dll");
    let valid_dir = exe_path.is_some() && rend_path.is_some();

    let prbf2_exe_sha256 = exe_path.as_deref().and_then(|p| sha256_file(p).ok());
    let renddx9_sha256 = rend_path.as_deref().and_then(|p| sha256_file(p).ok());

    let mut matched_version_label = None;
    let mut expected_stock_mem = None;
    let mut expected_stock_oal = None;

    if let (Some(eh), Some(rh)) = (&prbf2_exe_sha256, &renddx9_sha256) {
        for v in KNOWN_GAME_VERSIONS {
            if v.prbf2_exe_sha256.eq_ignore_ascii_case(eh)
                && v.renddx9_dll_sha256.eq_ignore_ascii_case(rh)
            {
                matched_version_label = Some(v.label.to_string());
                expected_stock_mem = Some(v.stock_memory_dll_sha256);
                expected_stock_oal = Some(v.stock_bf2openal_dll_sha256);
                break;
            }
        }
    }

    let mut warnings = Vec::new();
    let existing_pr_opti_installed =
        find_file_ci(dir, DLL_PR_OPTI).is_some() || find_file_ci(dir, DLL_PR_QOL).is_some();

    // Locate verified stock Memory.dll (check root first, then PR Opti Manager backup folder)
    let mut stock_memory_path = None;
    let mem_candidates = [
        find_file_ci(dir, DLL_MEMORY),
        Some(dir.join(BACKUP_DIR_NAME).join(MEMORY_BACKUP_NAME)),
        find_file_ci(dir, "Memory.dll.bak"),
    ];
    for cand in mem_candidates.into_iter().flatten() {
        if !cand.is_file() {
            continue;
        }
        if let Ok(h) = sha256_file(&cand) {
            if let Some(exp) = expected_stock_mem {
                if h.eq_ignore_ascii_case(exp) {
                    stock_memory_path = Some(cand);
                    break;
                }
            } else {
                stock_memory_path = Some(cand);
                break;
            }
        }
    }
    if valid_dir && stock_memory_path.is_none() {
        warnings.push(
            "Could not find unmodified retail Memory.dll (neither in game root nor .pr_opti_backup/Memory.dll.stock). \
             If you installed PR Opti manually, restore stock Memory.dll or uninstall via PR Opti Manager first so Retail vs Opti A/B is valid."
                .to_string(),
        );
    }

    // Locate verified stock BF2OpenAL.dll (optional fallback if user replaced OpenAL)
    let mut stock_openal_path = None;
    let oal_candidates = [
        find_file_ci(dir, DLL_BF2_OPENAL),
        Some(dir.join(BACKUP_DIR_NAME).join(OPENAL_BACKUP_NAME)),
    ];
    for cand in oal_candidates.into_iter().flatten() {
        if !cand.is_file() {
            continue;
        }
        if let Ok(h) = sha256_file(&cand) {
            if let Some(exp) = expected_stock_oal {
                if h.eq_ignore_ascii_case(exp) {
                    stock_openal_path = Some(cand);
                    break;
                }
            } else {
                stock_openal_path = Some(cand);
                break;
            }
        }
    }

    let existing_third_party_d3d9 = find_file_ci(dir, DLL_D3D9).is_some() && !existing_pr_opti_installed;
    if existing_third_party_d3d9 {
        warnings.push(
            "Detected a third-party d3d9.dll (e.g. ReShade / DXVK / SpecialK) in your PR folder. \
             It will be automatically excluded from the isolated benchmark staging directory so Retail vs Opti results stay clean."
                .to_string(),
        );
    }
    if existing_pr_opti_installed && stock_memory_path.is_some() {
        warnings.push(
            "Existing PR Opti installation detected — benchmark staging will use your backed-up stock DLLs for Retail and fresh default fullstack DLLs for Opti without touching your live install."
                .to_string(),
        );
    }

    if valid_dir && matched_version_label.is_none() {
        warnings.push(
            "PRBF2.exe / RendDX9.dll SHA-256 did not match verified retail PR:BF2 v1.9.0.1. \
             Update Project Reality via PRLauncher before benchmarking."
                .to_string(),
        );
    }

    InstallInspection {
        valid_dir,
        matched_version_label,
        prbf2_exe_sha256,
        renddx9_sha256,
        stock_memory_path,
        stock_openal_path,
        existing_pr_opti_installed,
        existing_third_party_d3d9,
        warnings,
    }
}

pub fn discover_pr_installs() -> Vec<PathBuf> {
    let mut found = BTreeSet::new();

    for env_key in ["PRBENCH_PR_ROOT", "PRBF2_ROOT"] {
        if let Ok(val) = std::env::var(env_key) {
            let p = PathBuf::from(val);
            if is_pr_install_dir(&p) {
                found.insert(p);
            }
        }
    }

    #[cfg(windows)]
    {
        discover_windows_installs(&mut found);
    }

    #[cfg(unix)]
    {
        discover_unix_installs(&mut found);
    }

    found.into_iter().collect()
}

#[cfg(windows)]
fn discover_windows_installs(found: &mut BTreeSet<PathBuf>) {
    use winreg::enums::{HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    use winreg::RegKey;

    let reg_queries = [
        (HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Project Reality\Project Reality BF2", "InstallDir"),
        (HKEY_LOCAL_MACHINE, r"SOFTWARE\Project Reality\Project Reality BF2", "InstallDir"),
        (HKEY_CURRENT_USER, r"SOFTWARE\Project Reality\Project Reality BF2", "InstallDir"),
        (HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\Project Reality: BF2", "InstallLocation"),
        (HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Project Reality: BF2", "InstallLocation"),
    ];

    for (hive, subkey, value_name) in reg_queries {
        if let Ok(key) = RegKey::predef(hive).open_subkey(subkey) {
            if let Ok(val) = key.get_value::<String, _>(value_name) {
                let p = PathBuf::from(val.trim().trim_matches('"'));
                if is_pr_install_dir(&p) {
                    found.insert(p);
                }
            }
        }
    }

    for drive in ['C', 'D', 'E', 'F', 'G', 'H'] {
        let base = format!("{}:\\", drive);
        if !Path::new(&base).exists() {
            continue;
        }
        let rels = [
            r"Program Files (x86)\Project Reality\Project Reality BF2",
            r"Program Files\Project Reality\Project Reality BF2",
            r"Games\Project Reality\Project Reality BF2",
            r"Games\Project Reality BF2",
            r"Games\PRBF2",
            r"Project Reality\Project Reality BF2",
            r"PRBF2",
        ];
        for rel in rels {
            let cand = PathBuf::from(&base).join(rel);
            if is_pr_install_dir(&cand) {
                found.insert(cand);
            }
        }
    }
}

#[cfg(unix)]
fn discover_unix_installs(found: &mut BTreeSet<PathBuf>) {
    if let Some(home) = dirs::home_dir() {
        let candidates = [
            home.join("games/pr/game"),
            home.join("games/prbf2"),
            home.join("Games/prbf2"),
            home.join("Games/Project Reality/Project Reality BF2"),
            home.join(".wine/drive_c/Program Files (x86)/Project Reality/Project Reality BF2"),
        ];
        for c in candidates {
            if is_pr_install_dir(&c) {
                found.insert(c);
            }
        }
    }
    if let Ok(user) = std::env::var("USER") {
        let media = PathBuf::from("/run/media").join(user);
        if let Ok(entries) = fs::read_dir(media) {
            for e in entries.flatten() {
                for rel in ["games/prbf2", "Games/prbf2", "prbf2"] {
                    let cand = e.path().join(rel);
                    if is_pr_install_dir(&cand) {
                        found.insert(cand);
                    }
                }
            }
        }
    }
}
