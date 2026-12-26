pub const APP_NAME: &str = "PR Opti Benchmark";
pub const APP_VERSION: &str = env!("CARGO_PKG_VERSION");

/// Default GitHub repo slug (`owner/repo`).
/// Override at runtime via `PR_BENCH_REPO` / `--repo`.
pub const DEFAULT_GITHUB_REPO: &str = "eonflux7/prbf2-opti";

/// Default release tag hosting the benchmark demo suite + hook (`bench_manifest.json`).
/// Keeping the suite tag independent from the runtime DLL tag lets users update runtime DLLs
/// without re-downloading 100 MB of demo files.
pub const DEFAULT_BENCH_SUITE_TAG: &str = "bench-suite-v1";

pub const RUNTIME_MANIFEST_NAME: &str = "manifest.json";
pub const BENCH_MANIFEST_NAME: &str = "bench_manifest.json";

pub const BACKUP_DIR_NAME: &str = ".pr_opti_backup";
pub const MEMORY_BACKUP_NAME: &str = "Memory.dll.stock";
pub const OPENAL_BACKUP_NAME: &str = "BF2OpenAL.dll.stock";
pub const STAGE_DIR_NAME: &str = "_prbench_stage";

pub const DLL_PR_OPTI: &str = "pr_opti.dll";
pub const DLL_PR_QOL: &str = "pr_qol.dll";
pub const DLL_MEMORY: &str = "Memory.dll";
pub const DLL_D3D9: &str = "d3d9.dll";
pub const DLL_BF2_OPENAL: &str = "BF2OpenAL.dll";

/// Verified retail binary SHA-256 hashes for Project Reality: BF2 v1.9.0.1.
pub struct KnownGameVersion {
    pub label: &'static str,
    pub prbf2_exe_sha256: &'static str,
    pub renddx9_dll_sha256: &'static str,
    pub stock_memory_dll_sha256: &'static str,
    pub stock_bf2openal_dll_sha256: &'static str,
}

pub const KNOWN_GAME_VERSIONS: &[KnownGameVersion] = &[KnownGameVersion {
    label: "PR:BF2 v1.9.0.1 (Retail)",
    prbf2_exe_sha256: "aa27cf11a1f6710109c41fe9894f6fce8491dc1391fe909e9ec89aa7a53c384d",
    renddx9_dll_sha256: "96d95a5753abd02ce48e8c06f63fe20a8d98353bbc96f39fcfaa9257df210e8e",
    stock_memory_dll_sha256: "db02f11f2213e95079f4c948ae8c3ced3a0f7b536f39d00f888739930b2328be",
    stock_bf2openal_dll_sha256: "b4c9787c1250b7b73260b95aeddd74c60602f55592f740c5fcb40845b6ddc74d",
}];

/// Curated benchmark map descriptor (Quick = first 3 maps ~55 MB; Full = all 5 maps ~107 MB).
#[derive(Debug, Clone, Copy)]
pub struct CuratedMap {
    pub id: &'static str,
    pub display_name: &'static str,
    pub biome: &'static str,
    pub approx_mb: f32,
    pub in_quick_suite: bool,
}

pub const CURATED_MAPS: &[CuratedMap] = &[
    CuratedMap {
        id: "reichswald_battle_gpm_cq_32",
        display_name: "Reichswald",
        biome: "Dense Forest / Overgrowth",
        approx_mb: 5.7,
        in_quick_suite: true,
    },
    CuratedMap {
        id: "omaha_beach_battle_gpm_cq_64",
        display_name: "Omaha Beach",
        biome: "Coastal / Mixed Combined Arms",
        approx_mb: 19.0,
        in_quick_suite: true,
    },
    CuratedMap {
        id: "fallujah_west_battle_gpm_insurgency_64",
        display_name: "Fallujah West",
        biome: "Dense Urban CQB",
        approx_mb: 30.7,
        in_quick_suite: true,
    },
    CuratedMap {
        id: "donbas_battle_gpm_cq_32",
        display_name: "Donbas",
        biome: "Fields & Forest Heavy Battle",
        approx_mb: 20.0,
        in_quick_suite: false,
    },
    CuratedMap {
        id: "beirut_battle_gpm_cq_64",
        display_name: "Beirut",
        biome: "High-Rise Urban & Coastline",
        approx_mb: 31.2,
        in_quick_suite: false,
    },
];

pub fn runtime_manifest_url(repo: &str) -> String {
    let trimmed = repo.trim().trim_matches('/');
    format!(
        "https://github.com/{}/releases/latest/download/{}",
        trimmed, RUNTIME_MANIFEST_NAME
    )
}

pub fn bench_manifest_url(repo: &str, suite_tag: &str) -> String {
    let trimmed = repo.trim().trim_matches('/');
    let tag = suite_tag.trim();
    if tag.is_empty() || tag.eq_ignore_ascii_case("latest") {
        format!(
            "https://github.com/{}/releases/latest/download/{}",
            trimmed, BENCH_MANIFEST_NAME
        )
    } else {
        format!(
            "https://github.com/{}/releases/download/{}/{}",
            trimmed, tag, BENCH_MANIFEST_NAME
        )
    }
}
