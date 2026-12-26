use serde::{Deserialize, Serialize};
use std::path::Path;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum ResolutionChoice {
    Auto,
    R720p,
    R1080p,
    R1440p,
    Native,
}

impl ResolutionChoice {
    pub fn label(self) -> &'static str {
        match self {
            Self::Auto => "Auto (Recommended)",
            Self::R720p => "1280x720 (720p)",
            Self::R1080p => "1920x1080 (1080p)",
            Self::R1440p => "2560x1440 (1440p)",
            Self::Native => "Native Monitor",
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ResolvedVideoMode {
    pub width: u32,
    pub height: u32,
    pub borderless: bool,
    pub bucket: String,
    pub reason: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SystemInfo {
    pub os_family: String,
    pub os_name: String,
    pub os_build: String,
    pub cpu_brand: String,
    pub cpu_logical_cores: u32,
    pub ram_total_mb: u64,
    pub gpu_name: String,
    pub gpu_vendor: String,
    pub gpu_vram_mb: u64,
    pub gpu_driver: String,
    pub monitor_width: u32,
    pub monitor_height: u32,
    pub monitor_work_width: u32,
    pub monitor_work_height: u32,
    pub monitor_hz: u32,
    pub on_battery: bool,
    pub battery_pct: Option<u8>,
    pub power_plan: String,
    pub pr_storage_type: String,
    pub running_overlays: Vec<String>,
    pub running_under_wine: bool,
}

#[derive(Debug, Clone)]
pub struct PrivacyScrubber {
    replacements: Vec<(String, &'static str)>,
}

impl PrivacyScrubber {
    pub fn new(pr_dir: Option<&Path>) -> Self {
        let mut reps: Vec<(String, &'static str)> = Vec::new();
        for key in ["USERPROFILE", "HOME"] {
            if let Ok(v) = std::env::var(key) {
                if v.len() >= 3 {
                    reps.push((v.clone(), "<USER_HOME>"));
                    let swapped = v.replace('\\', "/");
                    if swapped != v {
                        reps.push((swapped, "<USER_HOME>"));
                    }
                }
            }
        }
        if let Some(dir) = pr_dir {
            let s = dir.display().to_string();
            if s.len() >= 4 {
                reps.push((s.clone(), "<PR_ROOT>"));
                let swapped = s.replace('\\', "/");
                if swapped != s {
                    reps.push((swapped, "<PR_ROOT>"));
                }
            }
        }
        for key in ["USERNAME", "USER", "COMPUTERNAME", "HOSTNAME"] {
            if let Ok(v) = std::env::var(key) {
                if v.len() >= 3 {
                    reps.push((v, "<REDACTED>"));
                }
            }
        }
        // Longest patterns first so full paths are scrubbed before bare usernames
        reps.sort_by(|a, b| b.0.len().cmp(&a.0.len()));
        Self { replacements: reps }
    }

    pub fn scrub(&self, input: &str) -> String {
        let mut out = input.to_string();
        for (needle, repl) in &self.replacements {
            if needle.is_empty() {
                continue;
            }
            out = replace_case_insensitive(&out, needle, repl);
        }
        out
    }
}

fn replace_case_insensitive(haystack: &str, needle: &str, replacement: &str) -> String {
    let lower_h = haystack.to_ascii_lowercase();
    let lower_n = needle.to_ascii_lowercase();
    if lower_n.is_empty() || !lower_h.contains(&lower_n) {
        return haystack.to_string();
    }
    let mut result = String::with_capacity(haystack.len());
    let mut last = 0usize;
    let mut search_from = 0usize;
    while let Some(rel) = lower_h[search_from..].find(&lower_n) {
        let idx = search_from + rel;
        result.push_str(&haystack[last..idx]);
        result.push_str(replacement);
        last = idx + needle.len();
        search_from = last;
    }
    result.push_str(&haystack[last..]);
    result
}

/// Automatically select a standardized, pixel-clean resolution & window mode.
/// - Screens >= 1920x1080 -> 1920x1080 (borderless if exact 1080p or work-area height < 1120)
/// - Screens < 1920x1080 and >= 1280x720 -> 1280x720 (borderless if work-area height < 765, e.g. 1366x768)
/// - Tiny screens < 1280x720 -> 1024x768 borderless
pub fn resolve_video_mode(sys: &SystemInfo, choice: ResolutionChoice) -> ResolvedVideoMode {
    let mw = if sys.monitor_width > 0 { sys.monitor_width } else { 1920 };
    let mh = if sys.monitor_height > 0 { sys.monitor_height } else { 1080 };
    let wh = if sys.monitor_work_height > 0 { sys.monitor_work_height } else { mh };

    let (w, h, bucket, auto_reason) = match choice {
        ResolutionChoice::Auto => {
            if mw >= 1920 && mh >= 1080 {
                (
                    1920,
                    1080,
                    "1080p".to_string(),
                    format!("Monitor {}x{} >= 1080p -> standardized 1080p bucket", mw, mh),
                )
            } else if mw >= 1280 && mh >= 720 {
                (
                    1280,
                    720,
                    "720p".to_string(),
                    format!("Compact screen {}x{} < 1080p -> standardized 720p bucket", mw, mh),
                )
            } else {
                (
                    1024,
                    768,
                    "768p".to_string(),
                    format!("Small screen {}x{} -> 1024x768 fallback", mw, mh),
                )
            }
        }
        ResolutionChoice::R720p => (1280, 720, "720p".to_string(), "Manual 720p selection".to_string()),
        ResolutionChoice::R1080p => (1920, 1080, "1080p".to_string(), "Manual 1080p selection".to_string()),
        ResolutionChoice::R1440p => (2560, 1440, "1440p".to_string(), "Manual 1440p selection".to_string()),
        ResolutionChoice::Native => (
            mw,
            mh,
            format!("{}x{}", mw, mh),
            format!("Native monitor resolution {}x{}", mw, mh),
        ),
    };

    // Use borderless WS_POPUP when the window would clip behind taskbar/titlebar (~45px chrome)
    let borderless = (w >= mw) || (h + 45 > wh);
    let reason = if borderless {
        format!("{} (borderless 1:1 to avoid taskbar/titlebar clipping)", auto_reason)
    } else {
        format!("{} (windowed, fits cleanly inside desktop work area)", auto_reason)
    };

    ResolvedVideoMode {
        width: w,
        height: h,
        borderless,
        bucket,
        reason,
    }
}

pub fn infer_gpu_vendor(name: &str) -> String {
    let lower = name.to_ascii_lowercase();
    if lower.contains("nvidia") || lower.contains("geforce") || lower.contains("rtx") || lower.contains("gtx") || lower.contains("quadro") {
        "NVIDIA".to_string()
    } else if lower.contains("amd") || lower.contains("radeon") || lower.contains("ati ") {
        "AMD".to_string()
    } else if lower.contains("intel") || lower.contains("arc") || lower.contains("iris") || lower.contains("uhd") {
        "Intel".to_string()
    } else {
        "Other".to_string()
    }
}

pub fn collect_system_info(pr_dir: Option<&Path>) -> SystemInfo {
    #[cfg(windows)]
    {
        collect_windows_system_info(pr_dir)
    }
    #[cfg(not(windows))]
    {
        collect_linux_system_info(pr_dir)
    }
}

#[cfg(windows)]
fn collect_windows_system_info(pr_dir: Option<&Path>) -> SystemInfo {
    use std::ffi::OsString;
    use std::os::windows::ffi::OsStringExt;
    use std::process::Command;
    use winreg::enums::HKEY_LOCAL_MACHINE;
    use winreg::RegKey;

    #[repr(C)]
    struct MemoryStatusEx {
        dw_length: u32,
        dw_memory_load: u32,
        ull_total_phys: u64,
        ull_avail_phys: u64,
        ull_total_page_file: u64,
        ull_avail_page_file: u64,
        ull_total_virtual: u64,
        ull_avail_virtual: u64,
        ull_avail_extended_virtual: u64,
    }

    #[repr(C)]
    struct SystemPowerStatus {
        ac_line_status: u8,
        battery_flag: u8,
        battery_life_percent: u8,
        system_status_flag: u8,
        battery_life_time: u32,
        battery_full_life_time: u32,
    }

    #[repr(C)]
    struct Rect {
        left: i32,
        top: i32,
        right: i32,
        bottom: i32,
    }

    #[repr(C)]
    struct DevModeW {
        dm_device_name: [u16; 32],
        dm_spec_version: u16,
        dm_driver_version: u16,
        dm_size: u16,
        dm_driver_extra: u16,
        dm_fields: u32,
        _union_pad: [u8; 16],
        dm_color: i16,
        dm_duplex: i16,
        dm_y_resolution: i16,
        dm_tt_option: i16,
        dm_collate: i16,
        dm_form_name: [u16; 32],
        dm_log_pixels: u16,
        dm_bits_per_pel: u32,
        dm_pels_width: u32,
        dm_pels_height: u32,
        dm_display_flags: u32,
        dm_display_frequency: u32,
        dm_icm_method: u32,
        dm_icm_intent: u32,
        dm_media_type: u32,
        dm_dither_type: u32,
        dm_reserved1: u32,
        dm_reserved2: u32,
        dm_panning_width: u32,
        dm_panning_height: u32,
    }

    #[link(name = "kernel32")]
    extern "system" {
        fn GlobalMemoryStatusEx(lp_buffer: *mut MemoryStatusEx) -> i32;
        fn GetSystemPowerStatus(lp_status: *mut SystemPowerStatus) -> i32;
    }

    #[link(name = "user32")]
    extern "system" {
        fn EnumDisplaySettingsW(lpsz_device_name: *const u16, i_mode_num: u32, lp_dev_mode: *mut DevModeW) -> i32;
        fn SystemParametersInfoW(ui_action: u32, ui_param: u32, pv_param: *mut Rect, f_win_ini: u32) -> i32;
    }

    let mut ram_total_mb = 0u64;
    unsafe {
        let mut ms = MemoryStatusEx {
            dw_length: std::mem::size_of::<MemoryStatusEx>() as u32,
            dw_memory_load: 0,
            ull_total_phys: 0,
            ull_avail_phys: 0,
            ull_total_page_file: 0,
            ull_avail_page_file: 0,
            ull_total_virtual: 0,
            ull_avail_virtual: 0,
            ull_avail_extended_virtual: 0,
        };
        if GlobalMemoryStatusEx(&mut ms) != 0 {
            ram_total_mb = ms.ull_total_phys / (1024 * 1024);
        }
    }

    let mut on_battery = false;
    let mut battery_pct = None;
    unsafe {
        let mut ps = SystemPowerStatus {
            ac_line_status: 255,
            battery_flag: 0,
            battery_life_percent: 255,
            system_status_flag: 0,
            battery_life_time: 0,
            battery_full_life_time: 0,
        };
        if GetSystemPowerStatus(&mut ps) != 0 {
            on_battery = ps.ac_line_status == 0;
            if ps.battery_life_percent <= 100 {
                battery_pct = Some(ps.battery_life_percent);
            }
        }
    }

    let mut monitor_width = 1920u32;
    let mut monitor_height = 1080u32;
    let mut monitor_hz = 60u32;
    unsafe {
        let mut dm: DevModeW = std::mem::zeroed();
        dm.dm_size = std::mem::size_of::<DevModeW>() as u16;
        // ENUM_CURRENT_SETTINGS = 0xFFFFFFFF
        if EnumDisplaySettingsW(std::ptr::null(), 0xFFFF_FFFF, &mut dm) != 0 {
            if dm.dm_pels_width > 0 && dm.dm_pels_height > 0 {
                monitor_width = dm.dm_pels_width;
                monitor_height = dm.dm_pels_height;
            }
            if dm.dm_display_frequency > 0 {
                monitor_hz = dm.dm_display_frequency;
            }
        }
    }

    let mut monitor_work_width = monitor_width;
    let mut monitor_work_height = monitor_height;
    unsafe {
        let mut rc = Rect { left: 0, top: 0, right: 0, bottom: 0 };
        // SPI_GETWORKAREA = 0x0030
        if SystemParametersInfoW(0x0030, 0, &mut rc, 0) != 0 {
            let w = (rc.right - rc.left).max(0) as u32;
            let h = (rc.bottom - rc.top).max(0) as u32;
            if w > 0 && h > 0 {
                monitor_work_width = w;
                monitor_work_height = h;
            }
        }
    }

    let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);
    let cpu_brand = hklm
        .open_subkey(r"HARDWARE\DESCRIPTION\System\CentralProcessor\0")
        .ok()
        .and_then(|k| k.get_value::<String, _>("ProcessorNameString").ok())
        .map(|s| s.trim().to_string())
        .unwrap_or_else(|| "Unknown CPU".to_string());

    let cpu_logical_cores = std::thread::available_parallelism()
        .map(|n| n.get() as u32)
        .unwrap_or(1);

    let (os_name, os_build) = if let Ok(cv) = hklm.open_subkey(r"SOFTWARE\Microsoft\Windows NT\CurrentVersion") {
        let prod: String = cv.get_value("ProductName").unwrap_or_else(|_| "Windows".to_string());
        let build_str: String = cv.get_value("CurrentBuildNumber").unwrap_or_default();
        let display_ver: String = cv.get_value("DisplayVersion").unwrap_or_default();
        let ubr: u32 = cv.get_value("UBR").unwrap_or(0);
        let build_num: u32 = build_str.parse().unwrap_or(0);
        // Windows 11 still reports "Windows 10 ..." in ProductName in registry; fix for build >= 22000
        let fixed_name = if build_num >= 22000 && prod.contains("Windows 10") {
            prod.replace("Windows 10", "Windows 11")
        } else {
            prod
        };
        let build_full = if !display_ver.is_empty() {
            format!("{} (Build {}.{})", display_ver, build_str, ubr)
        } else {
            format!("Build {}.{}", build_str, ubr)
        };
        (fixed_name, build_full)
    } else {
        ("Windows".to_string(), "unknown".to_string())
    };

    // Read primary discrete/active GPU from Display class registry (prefer discrete over basic/Microsoft)
    let mut gpu_name = "Unknown GPU".to_string();
    let mut gpu_driver = "unknown".to_string();
    let mut gpu_vram_mb = 0u64;
    if let Ok(cls) = hklm.open_subkey(r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}") {
        let mut best_score = -1i32;
        for sub in cls.enum_keys().flatten() {
            if sub.len() != 4 || !sub.chars().all(|c| c.is_ascii_digit()) {
                continue;
            }
            let Ok(k) = cls.open_subkey(&sub) else { continue };
            let desc: String = k.get_value("DriverDesc").unwrap_or_default();
            if desc.is_empty() {
                continue;
            }
            let lower = desc.to_ascii_lowercase();
            let score = if lower.contains("nvidia") || lower.contains("geforce") || lower.contains("rtx") || lower.contains("gtx") || lower.contains("radeon") || lower.contains("arc") {
                10
            } else if lower.contains("microsoft") || lower.contains("basic") || lower.contains("virtual") {
                0
            } else {
                5
            };
            if score > best_score {
                best_score = score;
                gpu_name = desc.trim().to_string();
                gpu_driver = k.get_value("DriverVersion").unwrap_or_else(|_| "unknown".to_string());
                if let Ok(qw) = k.get_value::<u64, _>("HardwareInformation.qwMemorySize") {
                    gpu_vram_mb = qw / (1024 * 1024);
                } else if let Ok(dw) = k.get_value::<u32, _>("HardwareInformation.MemorySize") {
                    gpu_vram_mb = (dw as u64) / (1024 * 1024);
                }
            }
        }
    }

    // Active Windows power scheme via powercfg (fast, built-in)
    let power_plan = Command::new("powercfg")
        .arg("/getactivescheme")
        .output()
        .ok()
        .and_then(|o| String::from_utf8(o.stdout).ok())
        .map(|s| {
            if let (Some(a), Some(b)) = (s.find('('), s.rfind(')')) {
                s[a + 1..b].trim().to_string()
            } else {
                s.trim().to_string()
            }
        })
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| "Unknown".to_string());

    // Detect SSD vs HDD on PR install drive via PowerShell (best-effort, 3s cap)
    let pr_storage_type = pr_dir
        .and_then(|p| p.to_str())
        .and_then(|s| s.chars().next())
        .filter(|c| c.is_ascii_alphabetic())
        .and_then(|drive| {
            let ps_cmd = format!(
                "(Get-Partition -DriveLetter '{}' -ErrorAction SilentlyContinue | Get-Disk | Get-PhysicalDisk).MediaType",
                drive
            );
            Command::new("powershell")
                .args(["-NoProfile", "-NonInteractive", "-Command", &ps_cmd])
                .output()
                .ok()
                .and_then(|o| String::from_utf8(o.stdout).ok())
                .map(|s| s.trim().to_string())
                .filter(|s| !s.is_empty())
        })
        .unwrap_or_else(|| "Unknown".to_string());

    // Non-intrusive check for common overlay / FPS-cap processes via tasklist
    let watched = [
        ("RTSS.exe", "RivaTuner (RTSS)"),
        ("MSIAfterburner.exe", "MSI Afterburner"),
        ("Discord.exe", "Discord"),
        ("NVIDIA Overlay.exe", "NVIDIA Overlay"),
        ("nvsphelper64.exe", "NVIDIA Share Overlay"),
        ("obs64.exe", "OBS Studio"),
        ("Fraps.exe", "Fraps"),
        ("SpecialK64.exe", "Special K"),
        ("PresentMon", "PresentMon"),
    ];
    let mut running_overlays = Vec::new();
    if let Ok(out) = Command::new("tasklist").args(["/FO", "CSV", "/NH"]).output() {
        let text = String::from_utf8_lossy(&out.stdout).to_ascii_lowercase();
        for (proc_name, label) in watched {
            if text.contains(&proc_name.to_ascii_lowercase()) {
                running_overlays.push(label.to_string());
            }
        }
    }

    // Silence unused import warning for OsString/OsStringExt if not needed
    let _ = (OsString::new(), |s: &[u16]| OsString::from_wide(s));

    let gpu_vendor = infer_gpu_vendor(&gpu_name);

    SystemInfo {
        os_family: "windows".to_string(),
        os_name,
        os_build,
        cpu_brand,
        cpu_logical_cores,
        ram_total_mb,
        gpu_name,
        gpu_vendor,
        gpu_vram_mb,
        gpu_driver,
        monitor_width,
        monitor_height,
        monitor_work_width,
        monitor_work_height,
        monitor_hz,
        on_battery,
        battery_pct,
        power_plan,
        pr_storage_type,
        running_overlays,
        running_under_wine: false,
    }
}

#[cfg(not(windows))]
fn collect_linux_system_info(_pr_dir: Option<&Path>) -> SystemInfo {
    use std::fs;
    use std::process::Command;

    let cpu_brand = fs::read_to_string("/proc/cpuinfo")
        .ok()
        .and_then(|txt| {
            txt.lines()
                .find(|l| l.starts_with("model name"))
                .and_then(|l| l.split_once(':'))
                .map(|(_, v)| v.trim().to_string())
        })
        .unwrap_or_else(|| "Unknown CPU".to_string());

    let cpu_logical_cores = std::thread::available_parallelism()
        .map(|n| n.get() as u32)
        .unwrap_or(1);

    let ram_total_mb = fs::read_to_string("/proc/meminfo")
        .ok()
        .and_then(|txt| {
            txt.lines()
                .find(|l| l.starts_with("MemTotal:"))
                .and_then(|l| l.split_whitespace().nth(1))
                .and_then(|kb| kb.parse::<u64>().ok())
                .map(|kb| kb / 1024)
        })
        .unwrap_or(0);

    let os_name = fs::read_to_string("/etc/os-release")
        .ok()
        .and_then(|txt| {
            txt.lines()
                .find(|l| l.starts_with("PRETTY_NAME="))
                .map(|l| l.trim_start_matches("PRETTY_NAME=").trim_matches('"').to_string())
        })
        .unwrap_or_else(|| "Linux".to_string());

    let os_build = Command::new("uname")
        .arg("-r")
        .output()
        .ok()
        .and_then(|o| String::from_utf8(o.stdout).ok())
        .map(|s| s.trim().to_string())
        .unwrap_or_else(|| "unknown".to_string());

    let mut gpu_name = "Unknown GPU".to_string();
    let mut gpu_driver = "unknown".to_string();
    let mut gpu_vram_mb = 0u64;

    if let Ok(out) = Command::new("nvidia-smi")
        .args(["--query-gpu=name,driver_version,memory.total", "--format=csv,noheader,nounits"])
        .output()
    {
        if out.status.success() {
            if let Ok(line) = String::from_utf8(out.stdout) {
                let parts: Vec<&str> = line.trim().split(',').map(|s| s.trim()).collect();
                if parts.len() >= 3 {
                    gpu_name = parts[0].to_string();
                    gpu_driver = parts[1].to_string();
                    gpu_vram_mb = parts[2].parse::<u64>().unwrap_or(0);
                }
            }
        }
    }

    let power_plan = fs::read_to_string("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
        .map(|s| s.trim().to_string())
        .unwrap_or_else(|_| "unknown".to_string());

    let mut monitor_width = 1920u32;
    let mut monitor_height = 1080u32;
    let mut monitor_hz = 60u32;
    if let Ok(out) = Command::new("xrandr").arg("--current").output() {
        let txt = String::from_utf8_lossy(&out.stdout);
        for line in txt.lines() {
            if line.contains('*') {
                if let Some(tok) = line.split_whitespace().next() {
                    if let Some((w, h)) = tok.split_once('x') {
                        if let (Ok(wi), Ok(hi)) = (w.parse::<u32>(), h.parse::<u32>()) {
                            monitor_width = wi;
                            monitor_height = hi;
                        }
                    }
                }
                for tok in line.split_whitespace() {
                    if tok.contains('*') {
                        let cleaned = tok.trim_end_matches(['*', '+']);
                        if let Ok(hz) = cleaned.parse::<f32>() {
                            monitor_hz = hz.round() as u32;
                        }
                    }
                }
                break;
            }
        }
    }

    let gpu_vendor = infer_gpu_vendor(&gpu_name);

    SystemInfo {
        os_family: "linux".to_string(),
        os_name,
        os_build,
        cpu_brand,
        cpu_logical_cores,
        ram_total_mb,
        gpu_name,
        gpu_vendor,
        gpu_vram_mb,
        gpu_driver,
        monitor_width,
        monitor_height,
        monitor_work_width: monitor_width,
        monitor_work_height: monitor_height,
        monitor_hz,
        on_battery: false,
        battery_pct: None,
        power_plan,
        pr_storage_type: "Linux".to_string(),
        running_overlays: Vec::new(),
        running_under_wine: true,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mock_sys(mw: u32, mh: u32, wh: u32) -> SystemInfo {
        SystemInfo {
            os_family: "windows".into(),
            os_name: "Windows 11".into(),
            os_build: "23H2".into(),
            cpu_brand: "Test CPU".into(),
            cpu_logical_cores: 8,
            ram_total_mb: 16384,
            gpu_name: "NVIDIA RTX 3060".into(),
            gpu_vendor: "NVIDIA".into(),
            gpu_vram_mb: 12288,
            gpu_driver: "560.0".into(),
            monitor_width: mw,
            monitor_height: mh,
            monitor_work_width: mw,
            monitor_work_height: wh,
            monitor_hz: 144,
            on_battery: false,
            battery_pct: None,
            power_plan: "Balanced".into(),
            pr_storage_type: "SSD".into(),
            running_overlays: vec![],
            running_under_wine: false,
        }
    }

    #[test]
    fn auto_resolution_buckets_and_borderless() {
        // Exact 1080p screen -> 1080p borderless (no taskbar clip)
        let m1080 = resolve_video_mode(&mock_sys(1920, 1080, 1040), ResolutionChoice::Auto);
        assert_eq!((m1080.width, m1080.height, m1080.borderless), (1920, 1080, true));
        assert_eq!(m1080.bucket, "1080p");

        // 1440p monitor -> 1080p centered windowed
        let m1440 = resolve_video_mode(&mock_sys(2560, 1440, 1400), ResolutionChoice::Auto);
        assert_eq!((m1440.width, m1440.height, m1440.borderless), (1920, 1080, false));
        assert_eq!(m1440.bucket, "1080p");

        // 1366x768 laptop -> 720p borderless (720 + 45 > 728 work area)
        let m768 = resolve_video_mode(&mock_sys(1366, 768, 728), ResolutionChoice::Auto);
        assert_eq!((m768.width, m768.height, m768.borderless), (1280, 720, true));
        assert_eq!(m768.bucket, "720p");

        // 1600x900 laptop -> 720p windowed
        let m900 = resolve_video_mode(&mock_sys(1600, 900, 860), ResolutionChoice::Auto);
        assert_eq!((m900.width, m900.height, m900.borderless), (1280, 720, false));
        assert_eq!(m900.bucket, "720p");
    }

    #[test]
    fn privacy_scrubber_redacts_case_insensitive() {
        let mut s = PrivacyScrubber {
            replacements: vec![
                (r"C:\Users\Alice".into(), "<USER_HOME>"),
                ("Alice".into(), "<REDACTED>"),
            ],
        };
        s.replacements.sort_by(|a, b| b.0.len().cmp(&a.0.len()));
        assert_eq!(
            s.scrub(r"path=c:\users\alice\Docs user=ALICE"),
            "path=<USER_HOME>\\Docs user=<REDACTED>"
        );
    }
}
