use std::env;
use std::fs;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=Cargo.toml");
    println!("cargo:rerun-if-changed=build.rs");

    let target_os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    if target_os != "windows" {
        return;
    }

    let version = env::var("CARGO_PKG_VERSION").unwrap_or_else(|_| "0.1.0".to_string());
    let parts: Vec<u32> = version
        .split('.')
        .take(3)
        .map(|p| p.parse::<u32>().unwrap_or(0))
        .collect();
    let maj = parts.first().copied().unwrap_or(0);
    let min = parts.get(1).copied().unwrap_or(1);
    let pat = parts.get(2).copied().unwrap_or(0);

    let out_dir = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR not set"));
    let manifest_path = out_dir.join("pr_opti_bench.manifest");
    let rc_path = out_dir.join("bench_ver.rc");
    let res_path = out_dir.join("bench_ver.o");

    // Per-Monitor V2 DPI awareness so physical monitor pixels are queried accurately on 125%/150% laptops,
    // plus asInvoker execution level (zero admin privileges required).
    let manifest_xml = r#"<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0"
          xmlns:asmv3="urn:schemas-microsoft-com:asm.v3">
  <assemblyIdentity version="0.1.0.0" processorArchitecture="*" name="PROpti.Benchmark" type="win32"/>
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3">
    <security>
      <requestedPrivileges>
        <requestedExecutionLevel level="asInvoker" uiAccess="false"/>
      </requestedPrivileges>
    </security>
  </trustInfo>
  <asmv3:application>
    <asmv3:windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2, PerMonitor</dpiAwareness>
    </asmv3:windowsSettings>
  </asmv3:application>
</assembly>
"#;
    if fs::write(&manifest_path, manifest_xml).is_err() {
        return;
    }

    let manifest_rc_path = manifest_path.display().to_string().replace('\\', "\\\\");
    let rc_content = format!(
        r#"#include <winver.h>
1 24 "{manifest_rc_path}"

VS_VERSION_INFO VERSIONINFO
FILEVERSION {maj},{min},{pat},0
PRODUCTVERSION {maj},{min},{pat},0
FILEFLAGSMASK 0x3fL
FILEFLAGS 0x0L
FILEOS VOS_NT_WINDOWS32
FILETYPE VFT_APP
FILESUBTYPE 0x0L
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904b0"
    BEGIN
      VALUE "CompanyName", "PR Opti Project\0"
      VALUE "FileDescription", "PR Opti Benchmark - Community Telemetry & A/B Runner for PR:BF2\0"
      VALUE "FileVersion", "{version}\0"
      VALUE "InternalName", "pr-opti-bench\0"
      VALUE "LegalCopyright", "MIT License\0"
      VALUE "OriginalFilename", "pr-opti-bench-windows-x64.exe\0"
      VALUE "ProductName", "PR:BF2 Performance & QoL Suite\0"
      VALUE "ProductVersion", "{version}\0"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x0409, 1200
  END
END
"#,
        manifest_rc_path = manifest_rc_path,
        maj = maj,
        min = min,
        pat = pat,
        version = version
    );

    if fs::write(&rc_path, rc_content).is_err() {
        return;
    }

    let target_env = env::var("CARGO_CFG_TARGET_ENV").unwrap_or_default();
    if target_env == "gnu" {
        for tool in ["x86_64-w64-mingw32-windres", "windres"] {
            if let Ok(status) = Command::new(tool)
                .arg(&rc_path)
                .arg("-O")
                .arg("coff")
                .arg("-o")
                .arg(&res_path)
                .status()
            {
                if status.success() {
                    println!("cargo:rustc-link-arg={}", res_path.display());
                    return;
                }
            }
        }
    } else if target_env == "msvc" {
        let msvc_res = out_dir.join("bench_ver.res");
        if let Ok(status) = Command::new("rc.exe")
            .arg("/fo")
            .arg(&msvc_res)
            .arg(&rc_path)
            .status()
        {
            if status.success() {
                println!("cargo:rustc-link-arg={}", msvc_res.display());
            }
        }
    }
}
