# PR:BF2 Optimization Benchmark & Telemetry Results

Empirical runtime measurements collected in unmodified retail **`PRBF2.exe` v1.9.0.1 + `RendDX9.dll`** via the zero-overlay 32-bit `d3d9.dll` metrics proxy (`bench/prbench.py`, GE-Proton10-34, DXVK, High graphics preset, windowed, clean PR shader cache between retail and staged runs).

---

## 1. Wave 5 Real 100-Player Battle 3-Way Benchmarks (`2560×1440` High, 8 Maps, 30s / 1,800 Frames)

Measured on real 100-player multiplayer `.bf2demo` combat hotzones (`bench/analyze_demo.py`, `demo.renderFps 60`, `1,800` recorded frames after 300-frame full-render warmup), comparing:
1. **Retail** — unmodified retail PR:BF2 v1.9.0.1
2. **Retail + `pr_opti.dll`** — 100% client-side runtime optimization DLLs (`pr_opti.dll` + thread-safe `Memory.dll`, unmodified retail maps & servers)
3. **Offline + `pr_opti.dll`** — offline asset optimization staging (`static-batch`, `hlod`, `lm-repack`, `road-decimate`, `field-slice`, `occ-gen`) + `pr_opti.dll`

| Map (100p Battle Layer) | Build | Avg FPS | 1% Low FPS | 0.1% Low FPS | Frame (ms) | CPU Submit (ms) | GPU Time (ms) | Avg DCs | Avg Tris |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(AAS 64)* | Retail | 63.5 | 53.4 | 47.3 | 15.75 | 9.74 | 6.91 | 4,189 | 779.5K |
| | **Retail + `pr_opti.dll`** | **157.7 (+148%)** | **118.6 (+122%)** | **87.9 (+86%)** | **6.34** | **4.04** | **3.69** | 4,198 | 781.4K |
| | **Offline + `pr_opti.dll`** | **192.4 (+203%)** | **143.2 (+168%)** | **118.2 (+150%)** | **5.20** | **3.16** | **3.00** | **2,565 (-39%)** | 893.0K |
| **`fallujah_west`** *(INS 64)* | Retail | 82.5 | 66.6 | 61.4 | 12.12 | 7.22 | 5.43 | 3,030 | 409.3K |
| | **Retail + `pr_opti.dll`** | **204.7 (+148%)** | **153.2 (+130%)** | **129.6 (+111%)** | **4.88** | **3.09** | **3.10** | 3,040 | 411.4K |
| | **Offline + `pr_opti.dll`** | **271.6 (+229%)** | **179.5 (+170%)** | **157.0 (+156%)** | **3.68** | **2.21** | **2.11** | **1,462 (-52%)** | 426.5K |
| **`kokan`** *(INS 64)* | Retail | 97.7 | 74.5 | 66.3 | 10.24 | 5.64 | 3.05 | 1,679 | 400.9K |
| | **Retail + `pr_opti.dll`** | **293.1 (+200%)** | **179.0 (+140%)** | **152.8 (+130%)** | **3.41** | **1.80** | **2.67** | 1,677 | 400.9K |
| | **Offline + `pr_opti.dll`** | **331.2 (+239%)** | **205.0 (+175%)** | **174.1 (+163%)** | **3.02** | **1.45** | **2.65** | **910 (-46%)** | 411.2K |
| **`donbas`** *(AAS 64)* | Retail | 118.7 | 82.0 | 67.1 | 8.42 | 5.04 | 2.94 | 1,858 | 712.3K |
| | **Retail + `pr_opti.dll`** | **358.9 (+202%)** | **220.1 (+168%)** | **199.5 (+197%)** | **2.79** | **1.64** | **2.08** | 1,858 | 712.3K |
| | **Offline + `pr_opti.dll`** | **394.1 (+232%)** | **244.1 (+198%)** | **210.3 (+213%)** | **2.54** | **1.39** | **1.99** | **1,359 (-27%)** | 626.5K |
| **`korbach_offensive`** *(AAS 32)* | Retail | 130.2 | 95.9 | 89.3 | 7.68 | 4.55 | 3.32 | 2,015 | 1,174.7K |
| | **Retail + `pr_opti.dll`** | **283.7 (+118%)** | **173.0 (+80%)** | **151.8 (+70%)** | **3.52** | **1.76** | 3.37 | 2,013 | 1,174.6K |
| | **Offline + `pr_opti.dll`** | **351.6 (+170%)** | **181.1 (+89%)** | **159.7 (+79%)** | **2.84** | **1.32** | **2.54** | **867 (-57%)** | **755.2K (-36%)** |
| **`masirah`** *(AAS 64)* | Retail | 141.4 | 108.3 | 97.7 | 7.07 | 4.15 | 2.70 | 1,800 | 487.3K |
| | **Retail + `pr_opti.dll`** | **354.7 (+151%)** | **228.2 (+111%)** | **157.5 (+61%)** | **2.82** | **1.67** | **1.75** | 1,800 | 487.3K |
| | **Offline + `pr_opti.dll`** | **390.4 (+176%)** | **267.8 (+147%)** | **240.9 (+147%)** | **2.56** | **1.44** | **1.78** | **1,135 (-37%)** | 593.3K |
| **`belyaevo`** *(AAS 64, GPU-bound)* | Retail | 168.3 | 120.8 | 109.3 | 5.94 | 3.23 | 4.86 | 1,276 | 981.9K |
| | **Retail + `pr_opti.dll`** | **199.6 (+19%)** | **136.5 (+13%)** | **126.6 (+16%)** | **5.01** | **1.47 (-54%)** | 4.63 | 1,280 | 982.5K |
| | **Offline + `pr_opti.dll`** | **218.8 (+30%)** | **149.8 (+24%)** | **138.9 (+27%)** | **4.57** | **1.01 (-69%)** | **4.39** | **615 (-52%)** | **758.0K (-23%)** |
| **`dovre_winter`** *(AAS 64)* | Retail | 264.6 | 176.8 | 158.9 | 3.78 | 1.30 | 1.59 | 818 | 979.2K |
| | **Retail + `pr_opti.dll`** | **490.9 (+86%)** | **252.4 (+43%)** | **214.9 (+35%)** | **2.04** | **0.71** | 1.76 | 827 | 981.2K |
| | **Offline + `pr_opti.dll`** | **502.2 (+90%)** | **233.1 (+32%)** | **176.5 (+11%)** | **1.99** | **0.72** | **1.51** | 822 | 982.0K |

*Key takeaway:* Even with **zero map modifications**, `pr_opti.dll` alone delivers **+86% to +202% Avg FPS** (1.9×–3.0×) and **+43% to +168% 1% Low FPS** on CPU-bound 100-player battle maps (and slashes CPU submit time `-54%` even on GPU-bound `belyaevo`).

---

## 2. Game & Map Load-Time Progression (`omaha_beach`, Warm Shader Cache)

Measured via `bench/prbench.py timedemo ... --load-profile` (full cold process start through 3D scene active; full design in [load_time_optimization.md](../architecture/load_time_optimization.md)):

| Stage | Total Wall Time | Delta vs Prev | Cumulative | Key Measured Scope Reductions |
| :--- | ---: | ---: | ---: | :--- |
| **Retail Baseline** | **80.00 s** | — | — | Unmodified retail `PRBF2.exe` + `RendDX9.dll` |
| **Milestone A** (`L1` GameSpy bypass) | **47.42 s** | **-32.58 s** | **-40.7%** | Bypassed 8× 4 s dead GameSpy availability timeouts |
| **Milestone B** (`L2` shaders + `L5` archive index) | **40.98 s** | **-6.44 s** | **-48.8%** | `FileManager::open` `2,272 → 381 ms` (42,627 O(1) hits); `.cfx` double-read & first-load wipe fixed |
| **Milestone C** (`L6` `OldConsole` fast path) | **33.22 s** | **-7.76 s** | **-58.5% (2.4×)** | `OldConsole::run` `21.65 → 13.54 s`; `loadAllConFiles` `12.16 → 5.85 s` |
| **Milestone D** (`L8` HUD O(1) + `L7` parallel DDS) | **25.97 s** | **-7.25 s** | **-67.5% (3.1×)** | `HudManager::init` `5.82 → 0.24 s` (**24.4×**); `TextureMgr::sweep` `4.06 → 1.19 s` (**3.4×**) |

---

## 3. Offline Asset Optimization Alone: Dense-Area 1080p High Benchmarks (5 Heavy Maps, 45s / 6,600 Frames)

Measured without `pr_opti.dll` (isolating pure offline map/content asset passes on unmodified retail `PRBF2.exe`, Catmull-Rom spline 45-second flyovers through each map's densest towns/compounds/trenches, `demo.renderFps 150`, `6,600` frames):

| Map (Archetype) | Build | Avg FPS | 1% Low FPS | 0.1% Low FPS | CPU Submit (ms) | GPU Time (ms) | Avg / Max DCs | Avg Tris | Shader Switches | Created Tex / Geom (MB) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`fields_of_kassel`** *(4km town/roads/hedgerows)* | Retail | 136.8 | 73.1 | 67.3 | 6.14 | 3.80 | 2,884 / 5,449 | 1,025.8K | 460 | 1,156.8 / 404.0 |
| | **Offline Opti** | **300.8 (+119.9%)** | **143.9 (+96.9%)** | **124.2 (+84.5%)** | **2.45 (-60.1%)** | **1.60 (-57.8%)** | **847 / 1,723 (-70.6%)** | **533.9K (-47.9%)** | **163 (-64.6%)** | **1,132.7 (-24.1) / 590.9** |
| **`kokan`** *(2km Afghan compounds)* | Retail | 267.0 | 155.9 | 114.7 | 2.76 | 2.15 | 1,637 / 2,583 | 362.2K | 192 | 949.2 / 222.1 |
| | **Offline Opti** | **442.4 (+65.7%)** | **234.1 (+50.2%)** | **164.3 (+43.3%)** | **1.45 (-47.5%)** | **1.16 (-46.3%)** | **635 / 946 (-61.2%)** | 387.4K (+7.0%) | **135 (-29.7%)** | **863.9 (-85.3) / 390.4** |
| **`battle_of_kerch`** *(4km village/fences)* | Retail | 215.8 | 106.8 | 90.3 | 3.85 | 3.26 | 2,028 / 4,268 | 1,097.9K | 108 | 1,135.5 / 340.3 |
| | **Offline Opti** | **329.3 (+52.6%)** | **146.1 (+36.8%)** | **127.0 (+40.6%)** | **2.40 (-37.7%)** | **1.75 (-46.3%)** | **1,062 / 2,422 (-47.6%)** | **578.6K (-47.3%)** | **104 (-3.7%)** | **1,122.2 (-13.3) / 456.2** |
| **`stalingrad_summer`** *(2km ruins/trenches)* | Retail | 174.4 | 97.9 | 80.3 | 4.59 | 3.47 | 2,344 / 4,020 | 710.5K | 104 | 1,319.0 / 339.7 |
| | **Offline Opti** | **241.4 (+38.4%)** | **132.1 (+35.0%)** | **108.5 (+35.1%)** | **3.15 (-31.4%)** | **2.23 (-35.7%)** | **1,240 / 1,947 (-47.1%)** | **688.8K (-3.1%)** | **94 (-10.0%)** | 1,324.3 (+5.3) / 549.5 |
| **`ascheberg`** *(4km town/roads)* | Retail | 399.2 | 203.3 | 137.2 | 1.75 | 1.65 | 816 / 1,785 | 1,274.8K | 95 | 1,205.0 / 474.9 |
| | **Offline Opti** | **489.5 (+22.6%)** | **240.4 (+18.2%)** | **186.9 (+36.2%)** | **1.37 (-21.4%)** | **1.07 (-34.9%)** | **536 / 1,091 (-34.3%)** | **868.7K (-31.9%)** | **90 (-5.1%)** | 1,216.6 (+11.6) / 544.2 |

### Offline Staging & Verification Summary (5 Dense Maps)
- **`cli.py verify`:** `status=ok`, **`0` errors, `0` warnings** across `23` zips, `6,825` staticmeshes, `1,770` batched chunks, `372` roads, `768` closed convex `.occ`s, `203` DXT1 `2048×2048` lightmap atlases, and `5` `.tai` files.
- **`static-batch`:** `44,480` objects → `1,770` chunks (`65,210 → 10,071` static DCs, **`-84.6%`**).
- **`lm-repack`:** `243 → 203` pages (**`-40` atlases / ~107 MB VRAM saved**), `.tai` entries `138,995 → 36,851` (e.g. `kokan`: `48 → 16` pages, avg atlases per 128m tile `20.23 → 1.42`).
- **`road-decimate`:** `662` roads decimated (`1.55M → 1.11M` tris, **`-28.3%`**), `397` roads merged into `105` regional meshes.

---

## 4. Original 5-Map Pilot Set & Real-Battle Offline Baseline

### 4.1 5-Map Pilot Set (`1920×1080` High, Offline Assets Alone)

| Pilot Map | Retail Avg / 1% Low | Offline Opti Avg / 1% Low | Draw Call Cut | Key Verification |
| :--- | ---: | ---: | ---: | :--- |
| **`fields_of_kassel`** | 98.8 / 45.3 FPS | **190.3 / 96.9 FPS (+92.6% / +114.0%)** | `-65.4%` (`2,663 → 923`) | Merged regional roads (`176 → 41`), LM pages `62 → 53` |
| **`fallujah_west`** | 182.1 / 117.1 FPS | **244.9 / 164.5 FPS (+34.5% / +40.5%)** | `-49.7%` (`2,184 → 1,099`) | `field-slice` 4 → 66 tiles; prone concealment preserved |
| **`burning_sands`** | 198.8 / 101.4 FPS | **269.2 / 102.3 FPS (+35.4%)** | `-31.8%` (`1,221 → 833`) | `BaseDetail` LOD2 fix verified at 240m CAS altitude |
| **`the_falklands`** | 351.3 / 245.5 FPS | 342.8 / 158.5 FPS* | `-18.7%` (`1,121 → 911`) | CPU `1.64 < 1.67 ms`, GPU `1.07 < 1.12 ms`; 0 Z-fighting at 3000m VD |
| **`operation_soul_rebel`** | 250.5 / 235.5 FPS | 252.4 / 238.8 FPS (+0.8%) | `-4.5%` (`2,645 → 2,526`) | 4M vert VA cap keeps 20.9k jungle trees within 32-bit memory |

### 4.2 Early 100p Battle Offline Baseline (`1280×720`, Before `pr_opti.dll`)

| Map (Layer) | Retail Base Avg / 1% Low | Offline Opti Avg / 1% Low | Avg FPS Gain | GPU Time | Draw Calls |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** (`gpm_cq_64`) | 62.27 / 50.94 FPS | **78.87 / 66.36 FPS** | **+26.7%** | 5.33 → **3.46 ms** (-35.1%) | 3,701 → **1,780** (-51.9%) |
| **`donbas`** (`gpm_cq_32`) | 90.84 / 67.68 FPS | **117.66 / 87.95 FPS** | **+29.5%** | 3.30 → **2.11 ms** (-36.1%) | 2,372 → **1,268** (-46.5%) |
| **`burning_sands`** (`gpm_cq_128`) | 82.63 / 64.72 FPS | **98.11 / 74.15 FPS** | **+18.7%** | 3.70 → **2.87 ms** (-22.4%) | 2,373 → **1,524** (-35.8%) |
| **`operation_falcon`** (`gpm_cq_128`) | 96.29 / 81.37 FPS | **112.00 / 90.36 FPS** | **+16.3%** | 2.67 → **1.74 ms** (-34.8%) | 1,799 → **963** (-46.5%) |

This baseline led to the `--cpu-profile` discovery that **CPU renderer work (`RenderDraw + RenderPrep` = 61.9%–68.6% of frame time)** — not gameplay simulation — was the dominant bottleneck, motivating `runtime/pr_opti.dll` (Section 1).

---

## 5. Key Empirical Discoveries & Safety Guardrails

1. **Preserve retail pixel-shader log-depth (`shaders --mode keep-depth`, default):**
   - Verified in retail `PRBF2.exe` on `fallujah_west`: VS-only log-depth breaks DX9 clip-space near-plane clipping and screen-space depth interpolation on flat/low-tessellated surfaces intersecting the camera, clipping foreground terrain into the skybox when prone at `+25cm`, with zero GPU speedup. `keep-depth` preserves retail PS log-depth while still applying safe dead-code shader fixes.
2. **Overgrowth auto-adoption (`--adopt-overgrowth`) causes severe CPU regression on dense 4km maps:**
   - Flipping `Object.isOvergrowth 0 → 1` on `operation_soul_rebel` dropped FPS `347.1 → 132.7` (`-61.8%`) because Refractor 2's `OverGrowth` cell renderer exploded shader switches `40 → 324` (`+701%`). Kept **OFF by default** in `offline/passes/config_sweep.py`.
3. **32-bit `PRBF2.exe` virtual address cap on 4km vegetation maps:**
   - Uncapped batching of `operation_soul_rebel`'s `20,929` jungle trees exceeded 32-bit VA headroom (`exit code 5`). Enforcing `--max-map-verts 4,000,000` with `1.5×` vegetation weighting and `10×` playable-zone priority keeps every map safely inside 32-bit limits.
4. **BF2 `StaticMeshRenderer` material-pointer sorting vs low-gain chunks:**
   - Batching sparse 2–4 object clusters creates distinct `StaticMeshMaterial*` pointers per chunk, hurting texture-bind reuse. Split profitability gates (`min_dc_saved >= 2` for lightmapped structural clusters, `>= 4` + multiplicity gate for unlightmapped/vegetation clusters) plus singleton pruning eliminated texture-bind regressions.
5. **Zero-rebake lightmap atlas VRAM reduction:**
   - Lossless `DXT5/DXT3` → `DXT1` RGB block extraction, aliased `.tai` deduplication, and tight 16px-aligned chunk tiles reduced total repacked `2048×2048` lightmap pages **below retail** across both the 5-map pilot (`146 → 143`) and 5-map dense (`243 → 203`) sets.
6. **Never strip `Detail` from `BaseDetail*` in HLOD shader-tier collapse:**
   - PR:BF2 assets routinely store white/tint masks in `Base` (`null_c.dds`, `dirty_c.dds`) with the actual color in `Detail`. `offline/passes/hlod.py` preserves `BaseDetail` on both LOD1 and LOD2.
7. **Late-register `_opti` templates for network/demo ID parity:**
   - `static-batch` / `hlod` / `field-slice` templates mount in late-loaded `_opti` archives so vanilla networkable template IDs never shift during `.bf2demo` or multiplayer deserialization.
8. **Silent-server `.bf2demo` tick-teleport fix (`bench/prbench.py`):**
   - `DemoRecorder::internalReadData()` teleports `WorldPref` tick whenever consecutive `.bf2demo` packets are `> 100` ticks apart. `pad_demo_keepalives()` injects empty `(tick, 0)` packets every 30 ticks for deterministic flyovers.

---

## 6. Wave 7 Fullstack Progression (`1920×1080`, Wine 11.23, `pr_opti.dll + pr_qol.dll`, 1,800 Frames)

Measured apples-to-apples with `--fps 60 --opt-dll runtime/build/pr_opti.dll --qol-dll runtime/build/pr_qol.dll` (plus `--fps 30 --cpu-profile` for CPU subsystem breakdown):

| Map (100p Battle) | Stage | Avg FPS | 1% Low FPS | 0.1% Low FPS | Frame (ms) | p99 (ms) | CPU Submit (ms) | GPU (ms) | Avg DCs | Avg Tris |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(AAS 64)* | `w7_base` *(pre-Wave 7)* | 163.7 | 112.8 | 87.8 | 6.11 | 8.86 | 3.86 | 3.13 | 4,194 | 780.7K |
| | **Wave 7A** *(`e6767fd`)* | 171.6 | 125.2 | 88.3 | 5.83 | 7.99 | 3.68 | 3.08 | 4,197 | 781.4K |
| | **Wave 7B** *(`b07a332`)* | 172.0 | 125.2 | 89.3 | 5.81 | 7.98 | 3.67 | 3.10 | 4,195 | 781.4K |
| | **Wave 7C** *(final)* | **172.7 (+5.5%)** | **126.8 (+12.4%)** | **92.0 (+4.9%)** | **5.79** | **7.89 (-11.0%)** | **3.66 (-5.4%)** | **3.01 (-4.1%)** | 4,193 | 780.2K |
| **`donbas`** *(AAS 64)* | `w7_base` *(pre-Wave 7)* | 310.3 | 191.1 | 172.3 | 3.22 | 5.23 | 1.85 | 1.47 | 1,862 | 713.1K |
| | **Wave 7A** *(`e6767fd`)* | 347.3 | 209.4 | 162.8 | 2.88 | 4.78 | 1.66 | 1.40 | 1,862 | 713.1K |
| | **Wave 7B** *(`b07a332`)* | 346.4 | 215.9 | 193.5 | 2.89 | 4.63 | 1.65 | 1.39 | 1,862 | 713.1K |
| | **Wave 7C** *(final)* | **347.4 (+11.9%)** | **210.2 (+10.0%)** | **180.4 (+4.7%)** | **2.88** | **4.76 (-9.1%)** | **1.65 (-11.1%)** | **1.40 (-5.1%)** | 1,861 | 712.9K |

### Key Verified Subsystem & Counter Deltas (`w7_base → w7c`)
- **`pr_qol` / `pr_opti` interoperability & cleanup:** `PrQol_GetRaFastLoopBridge` restored `drawWalkNear` `canFastLoop` under `pr_qol` (`bm_draws=226,544`, `cam_rel_wvp=80,834` preserved); `aniso_writes` dropped **`405,842 → 16`**; `VirtualQuery` pointer caches & plain `uint64_t` counters removed syscalls and >2.5M `lock cmpxchg8b` loops.
- **`RaShader` (`FusedMat4Pair` incl. `psReg >= 0`, bitmask dedup, `drawWalkDefault` fusion):** `constWrites` dropped **`40.24M → 31.86M` (`-20.8%`)** on Omaha (`Ivs=c0[7]+c10[1]`) and **`17.01M → 12.95M` (`-23.9%`)** on Donbas; `drawWalkNear` `3452 → 3263 ms` Omaha (`3202–3216 ms` in 7B) and `1127 → 1100 ms` Donbas; `drawWalkDefault` `390 → 379 ms` (`cpuprof` `flushWorld` `1.796 → 1.748 ms`).
- **`QuadTreeCuller` flat mobile mirror (`quadFast=66,460 / quadFb=3` Omaha; `103,460 / 3` Donbas):** `rootOnly` **`0.246 → 0.068 ms` (`-72.4%`)** Omaha, **`0.228 → 0.092 ms` (`-59.6%`)** Donbas.
- **Incremental `FlatBinTree`:** `flatReb` **`46 → 2` (`-95.7%`)** Omaha, **`10 → 2` (`-80.0%`)** Donbas.
- **`enqueue_opt` (SSE2 WVP + `FrameSnapshot` reuse + fallback QPC removal):** Omaha **`0.562 → 0.433 ms` (`-23%`)**, Donbas **`0.131 → 0.101 ms` (`-23%`)** (`cpuprof` `ObjectDrawer::enqueue` `0.484 → 0.441 ms`).
- **`OverGrowth` (no-scroll `BaseUpdateCells` + p-vertex + prefetch + `fade > 0` shadow skip):** Donbas **`0.382 → 0.343 ms`** (`acq 0.047 → 0.036`, `enq 0.125 → 0.109`, `cull 0.024 → 0.020`, `cells 0.186 → 0.178`).
- **`frame_opt` / `sim_opt` / `overlap_opt`:** `skelExec` `slerp` calls **`578K → 166K` (`-71.3%`)** Omaha / **`239K → 60K` (`-75.0%`)** Donbas; `spritePrep` **`100.1 → 85.2 ms`** Omaha / **`48.8 → 34.1 ms`** Donbas; `geomStream` runs **`545 → 277`** Omaha / **`557 → 232`** Donbas; `FrameInterp::update` **`0.080 → 0.059 ms` (`-26.4%`)**; `FrameInterp::interpolate` **`0.075 → 0.059 ms` (`-21.4%`)**; `BF2Engine::updateInput` **`0.026 → 0.007 ms` (`-73.6%`)**; `visDist` **`0.271 → 0.231 ms`** Omaha / **`0.078 → 0.062 ms`** Donbas.
- **`CpuProfiler` chaining (`b3d9c9e`):** `Renderer::geomStreamTick` now chains cleanly (`hooks=66`), isolating `0.131–0.143 ms/f` (`max 4.58 ms`) out of `Renderer::renderFrame` self-time (`0.335 → 0.182 ms`).
- **Remaining noted follow-ups:** `UserData` on `bmhasuvanimation*` verified as `block=1 kind=0 regSet=2 c78[28] k=5 1x112 excl=1` (`4,159` commits on Omaha); `drawWalkNear` Omaha `w7c` (`3263 ms`) vs `w7b2` (`3216 ms`) worth a focused `psTmp`/copy check if squeezing further; `ragDoll` `runS` on Omaha (`19.9K → 21.7K`) vs Donbas (`9.2K → 6.7K`).

## 7. Wave 8 Fullstack Progression & `--cpu-profile` Deltas (`1920×1080`, Wine 11.23, `pr_opti.dll + pr_qol.dll`, 1,800 Frames)

Measured apples-to-apples with `--fps 60 --opt-dll runtime/build/pr_opti.dll --qol-dll runtime/build/pr_qol.dll` (and `--fps 30 --cpu-profile` for per-scope CPU attribution).

### Fullstack Progression (`w7c → w8c`)

| Map (100p Battle) | Stage | Avg FPS | 1% Low FPS | 0.1% Low FPS | Frame (ms) | p99 (ms) | CPU Submit (ms) | GPU (ms) | Avg DCs | Avg Tris |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(AAS 64)* | `w7c_omaha` *(baseline)* | 172.7 | 126.8 | 92.0 | 5.79 | 7.89 | 3.66 | 3.01 | 4,193 | 780.2K |
| | **Wave 8A** *(`eed2199`)* | 167.8 | 120.8 | 96.0 | 5.96 | 8.28 | 3.79 | 3.10 | 4,189 | 779.6K |
| | **Wave 8B2** *(`a88b452`)* | 171.6 | 121.2 | 87.7 | 5.83 | 8.25 | 3.66 | 3.09 | 4,188 | 779.5K |
| | **Wave 8C** *(final)* | 167.0 | 112.1 | 91.7 | 5.99 | 8.92 | 3.79 | 3.19 | 4,191 | 780.2K |
| **`donbas`** *(AAS 64)* | `w7c_donbas` *(baseline)* | 347.4 | 210.2 | 180.4 | 2.88 | 4.76 | 1.65 | 1.40 | 1,861 | 712.9K |
| | **Wave 8A** *(`eed2199`)* | 347.5 | 205.9 | 187.1 | 2.88 | 4.86 | 1.63 | 1.41 | 1,861 | 712.9K |
| | **Wave 8B2** *(`a88b452`)* | 346.9 | 209.5 | 176.3 | 2.88 | 4.77 | 1.63 | 1.39 | 1,861 | 712.9K |
| | **Wave 8C** *(final)* | **352.0 (+1.3%)** | **210.3** | **182.0** | **2.84** | **4.75** | **1.59 (-3.6%)** | **1.39** | 1,862 | 712.9K |

*(Note: `w8a_omaha` / `w8c_omaha` `--fps 60` runs experienced ~3.9–4.6% host CPU clock slowdown visible in untouched `L6 fastExec` (`5852 → 5992–6119 ms`) and GPU (`3.01 → 3.19 ms`), whereas `w8c_omaha_cpu` improved cleanly over `w7c_omaha_cpu`.)*

### `--cpu-profile` Comparison (`--fps 30`, `hooks=66`, `1,800` frames)

| Scope | Omaha `w7c_cpu → w8c_cpu` | Delta | Donbas `w7c_cpu → w8c_cpu` | Delta |
| :--- | ---: | ---: | ---: | ---: |
| **Avg FPS / Frame ms** | **151.4 → 157.2 (+3.8%)** / 6.606 → 6.361 | **-0.245 ms** | 279.2 → 275.4 / 3.581 → 3.631 | +0.050 ms |
| **CPU Submit (ms)** | **3.635 → 3.500** | **-0.135 ms (-3.7%)** | **1.697 → 1.686** | **-0.011 ms (-0.6%)** |
| `RenderQueues::flushWorld` | **1.7478 → 1.6882 ms** | **-0.0596 ms (-3.4%)** | 0.4727 → 0.4880 ms | +0.0153 ms |
| `OverGrowth::render` | **0.1654 → 0.1490 ms** | **-0.0164 ms (-9.9%)** | **0.3981 → 0.3450 ms** | **-0.0531 ms (-13.3%)** |
| `Terrain::worldBegin` | **0.1854 → 0.1783 ms** | **-0.0071 ms (-3.8%)** | 0.1362 → 0.1513 ms | +0.0151 ms |
| `Terrain::worldEnd` | **0.1042 → 0.0983 ms** | **-0.0059 ms (-5.7%)** | 0.0628 → 0.0641 ms | +0.0013 ms |
| `HudMgr::framePrep` | **0.1026 → 0.0975 ms** | **-0.0051 ms (-5.0%)** | **0.0873 → 0.0858 ms** | **-0.0015 ms (-1.7%)** |
| `HudMgr::render` | **0.1442 → 0.1376 ms** | **-0.0066 ms (-4.6%)** | **0.1068 → 0.1041 ms** | **-0.0027 ms (-2.5%)** |
| `RagDoll::update` | **0.1975 → 0.1938 ms** | **-0.0037 ms (-1.9%)** | **0.1305 → 0.1254 ms** | **-0.0051 ms (-3.9%)** |
| `ObjectDrawer::cullPrep` | **0.5829 → 0.5577 ms** | **-0.0252 ms (-4.3%)** | 0.1213 → 0.1239 ms | +0.0026 ms |
| `ObjectDrawer::enqueue` | **0.4408 → 0.4268 ms** | **-0.0140 ms (-3.2%)** | 0.0695 → 0.0717 ms | +0.0022 ms |

*(Note: `w8c_donbas_cpu` showed ~3–5% host clock variance in untouched scopes: `ObjectMgr::updateObjects` `0.2921 → 0.3079 ms`, `PhysicsNodeMgr::update` `0.1271 → 0.1371 ms`, `BF2Engine::updateInput` `0.0038 → 0.0214 ms`.)*

### Key Wave 8 Telemetry & Safety Verifications
- **`OverGrowth::update` replacement + parallel `lowLodDiff` (`eed2199`, `a88b452`):** Retail `OverGrowth::ctor` sets `+0xD5` (`updateBeforeRender = 1`) permanently, so the no-scroll fast path never ran before Wave 8. Replacing retail `OverGrowth::update` (`0x1015F5E0`) eliminated per-frame dead/duplicate `std::vector` heap allocs, hoisted `objectTemplate->vptr[+0x70]()`, skipped `isBoundsOccluded` when `occluders == 0`, and parallelized read-only `cellLowLodMatchesExact` across workers:
  - Donbas: `OverGrowth` **`0.343 → 0.297 ms` (`-13.4%`)**, `cells` **`0.178 → 0.130 ms` (`-27.0%`)** (`base=0.007 lod=0.100 cull=0.002 rnd=0.004 reb=530`), exact instance parity (`6124.9 / 595.4 / 858.6`).
  - Omaha: `OverGrowth` **`0.174 → 0.164–0.169 ms`**, `cells` **`0.062 → 0.053–0.054 ms`** (`reb=61`), exact instance parity (`1220.7 / 189.9 / 321.4`).
- **`RaShader` `UserData` (`HolderKind::Bytes`) & `FusedMat4Pair` SSE2 codegen (`eed2199`):** Verified all 4 `bmhasuvanimation*` variants use `memberKlass=3` (`D3DXPC_MATRIX_COLUMNS`, `memberElems=7`, `vsTranspose=1`, `c78[28]`). Eliminated **100% of remaining `effectFallbackOps` and `commitRun`s** (`4,159 → 0` Omaha, `1 → 0` Donbas). Replaced `std::memcpy` with inline SSE2 copies and eliminated duplicate 64B reload/re-transpose when `psCount2 == 4 && vsCount2 == 3`.
- **`ragDoll` cache thrashing fix (`eed2199`):** Expanded `g_ragThrottleCache` from `64×2` (128 slots) to `256×4` (1,024 slots) with `(rag >> 4) * 2654435761u >> 24` mixing. Eliminated thrashing variance completely: Omaha `runS` **`21,749 → 8,490–8,528` (`-61.0%`)**, Donbas `runS` **`6,698 → 2,857–2,867` (`-57.2%`)**.
- **`terrain_opt` (`a88b452`):**
  - T2 (`Effect::setTechnique`) initially hit a shared-`ID3DXEffect` mismatch between `Sky/Post` and `QuadDrawer`; fixed by ground-truth checking `ID3DXEffect::GetCurrentTechnique` (`+0xEC`) on cache hit and fast-calling `ID3DXEffect::SetTechnique` (`+0xE8`) when mismatched (`techFastSet=2,178` Omaha / `2,227` Donbas = 1×/frame, restoring 100% `Sky/Post` `1.0 DC / 4.0 tris` and `Unknown` parity on both maps!). Final stats: `techSkip=29,857` Omaha / `13,903` Donbas.
  - T3 (per-patch `m_hTexLayer[0/5]`, `m_hScaleBaseUV`, `m_hColorLightTex` dedup): `paramSkip=172,854 / 141,719` (`54.9%`) Omaha, `62,016 / 62,108` (`50.0%`) Donbas.
  - T1 (`drawDetailPass` empty-lights skip) logs `detailSkip=0` because PR:BF2 runs `Terrain::drawMaskLights` (`0x100DEC10`), which already early-outs when lights are empty.
- **`hud_render` H1–H4 + PR `rhooks.dll` safety audit:** Read-only scan of `/run/media/eon/ssd1/games/prbf2/rhooks.dll` confirmed zero hook conflicts (it reads `0x007AD489` inside `0x007AD450` and registers vars on `g_HudInfoLayer`/`g_HudManager`). Added `patchSlotExpected` guards on all hooked `Ref2System`/`SplitNode` vtable slots and switched counters to plain `uint64_t` with loop-local accumulators. Telemetry: `H1=1/1 H2=2/2(close=1) H3=4/4 H4=4/4`, `quadHit=4,357` Omaha / `4,455` Donbas (100%), `boolSkip=2,179` / `2,228` (100%), `updCullSkip=58,832` / `60,154`, `rndCullSkip=257,121` / `262,902`, `preUpdSkip=1` (safe fallback when input/timer active). Full 100% parity verified across every subsystem on both maps.
- **Note on next remaining `OverGrowth` opportunity:** On Donbas, `lod=0.100 ms` inside `OverGrowth::update` (`lowLodDiff`) is still ~77% of `cells=0.130 ms` because it runs a separate pass over the ~6,125 instances before `ogCullWorkerSlice`; fusing `lowLodDiff` into `ogCullWorkerSlice` (or throttling when camera moved `< ε` with no patch change) could reclaim most of the remaining `0.100 ms/f`.

---

## 8. Post-Wave-8 Runtime Audit, Hardening & Refactor (`1920×1080`, Wine 11.23, `pr_opti.dll + pr_qol.dll`, 1,800 Frames)

4-stage correctness, lifecycle, cross-DLL safety, dead-code pruning, and utility consolidation pass across `runtime/` + `bench/hook/` + `manager/` (**-1,250+ net LOC** removed from `runtime/pr_opti/src/` via shared `timing.h`, `pr_patch.h`, and `pr_vc71.h`).

### Verified Progression (`w8c → ref_s4c`, `--fps 60`)

| Map (100p Battle) | Stage | Avg FPS | 1% Low FPS | 0.1% Low FPS | Frame (ms) | CPU Submit (ms) | GPU (ms) | Avg DCs | Avg Tris |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(AAS 64)* | `w8c_omaha` *(pre-audit)* | 167.0 | 112.1 | 91.7 | 5.99 | 3.79 | 3.19 | 4,191 | 780.2K |
| | `ref_s1_omaha` *(Stage 1)* | 171.8 | 112.6 | — | 5.82 | 3.71 | 3.08 | 4,189 | 779.6K |
| | `ref_s2_omaha` *(Stage 2)* | 176.6 | 124.2 | — | 5.66 | 3.59 | 3.00 | 4,188 | 779.5K |
| | **`ref_s4c_omaha`** *(final)* | **170.7** | **116.7** | 77.3 | **5.86** | **3.72** | **3.07** | 4,189 | 779.6K |
| **`donbas`** *(AAS 64)* | `w8c_donbas` *(pre-audit)* | 352.0 | 210.3 | 182.0 | 2.84 | 1.59 | 1.39 | 1,862 | 712.9K |
| | `ref_s1_donbas` *(Stage 1)* | 353.3 | 206.1 | 130.1 | 2.83 | 1.61 | 1.39 | 1,861 | 712.9K |
| | `ref_s2_donbas` *(Stage 2)* | 357.8 | 208.9 | 132.1 | 2.79 | 1.59 | 1.39 | 1,861 | 712.9K |
| | **`ref_s4c_donbas`** *(final)* | **352.1** | **214.9** | **192.9** | **2.84** | **1.60** | **1.38** | 1,861 | 712.9K |

*(All subsystem/shader draw-call & triangle counts match `w8c` within normal dynamic `ShadowMap` timedemo jitter: `70.6–73.4` Omaha / `5.3–6.2` Donbas; zero errors/prologue mismatches across both `pr_opti.log` and `pr_qol.log`.)*

### Key Bugs Fixed & Hardening Completed
- **Stage 1 (`2fb3c61`) — Concurrency, memory & crash safety:**
  - Fixed stationary exponential `cell->fade` decay in `overgrowth_opt.cpp` (save/restore base `cell->fade` around `render()`), added div-by-zero guards, null checks on `fullGeom`/`lodGeom`, and patch-pointer dedup before parallel `ogCullWorkerSlice`.
  - Removed zero-hit (`pcoSlp=0.0`) dangling-ancestor PCO UAF check in `sim_opt.cpp`; added server/null guards in `hookPhysUpdate`, null `tmpl` guard in `hookFrameInterpObject`, `effDt` clamp in `hookSoldierUpdateAnimSystems`, bounds/null checks in `sampleBoneAnimFast` / `quatToMatFast` / `hookSpriteParticlePrep`.
  - Raised `object_drawer_opt.cpp` `kMaxGridWorkers` `8 → 17` (eliminating `threads=8..16` heap race), invalidated `FlatBinCache` on locked mutations, fixed `QuadMirror` SRW lock lifetime, added `hookBuildOccluders` bounds checks and `buildFlatBinRec` depth cap.
  - Bounded `enqueue_opt.cpp` `bmQualityMasks`, locked `g_findShaderBits` cache misses, added `< 0.0` fade clamps, pool growth forward-progress guards, and tightened `g_cachedSnap` reuse check.
  - Hardened `file_index_opt.cpp` unmount ordering with re-entrancy-safe `SRWLOCK` + `g_looseEpoch`, `tex_prefetch_opt.cpp` `g_pathToJob` locking + `compSize` cap + `vSkip` clamp + EOCD check, `hud_opt.cpp` release-all-keys & prepend `insert_or_assign`, `thread_pool.cpp` timeout UAF/dense workerIdx/re-entrant `parallelFor`, `memory_dll.cpp` `DLL_THREAD_DETACH` `ThreadCache` leak + tag/heap guards, `d3d9_loader.cpp` wedge/hijack guards, and `dllmain.cpp` `logLine()` lock + `InitOnceExecuteOnce`.
- **Stage 2 (`d902216`) — Lifecycle resets & retail-verified hook guards:**
  - Added `lifecycle.h` (`notifyLevelReset()` / `notifyDeviceReset()`) wired to `StateManager::onResetDevice` **vtable slot** (`0x1DFE9C`, zero collision with `pr_qol`'s body detour at `0x026C20`; verified `reset_hook=1`, `device_resets=1`), `hookDeleteAllRegisteredObjects`, and `hookUnmountAll`.
  - Verified all expected retail RVAs against `PRBF2.exe` / `RendDX9.dll` (correcting `kPatch_Terrain_DrawWaterCell` `0x0DCCA1 → 0x0DCCC8` and `kPatch_VideoOpt_DynOptCrash` `0x00FAA4 → 0x00FAA0`), added `patchSlotExpected` / two-phase validate-before-patch guards on `LightManager`, `FileManager`, `OldConsole`, `NameTree*`, `Ref2*`, `Terrain::worldBegin`, `RaShader`, `terrain_opt`, and `load_opt`, flipped `terrain_opt` `g_stubPage` from RWX to RX, and added `LightManager` shadow telemetry (`sampleShadow=358.4K / sampleShadowIO=354.7K` Omaha, `84.0K / 83.4K` Donbas).
  - Fixed `DirectOp::debugName` dangling pointer, `PassPlan::effect` validation, null `blocks[op.blockIdx]` checks, and pre-pass `CommitChanges()` ordering in `ra_shader_opt.cpp` (gated behind `hasTemplateBytesOp` / `hasConstBytesOp` in Stage 4C so non-`UserData` draws skip the pre-pass completely).
- **Stage 3 — Dead-code pruning, hot-path cleanup & shared headers:**
  - Extracted shared `runtime/common/timing.h` (single process-wide `InitOnceExecuteOnce` TSC calibration, eliminating 3× 1 ms startup spins), `runtime/pr_opti/include/pr_patch.h`, and `runtime/pr_opti/include/pr_vc71.h`; removed duplicate `RagDoll` aliases and moved hardcoded RVAs into `pr_offsets.h`.
  - Pruned zero-ROI `terrain_opt` T1 (`drawDetailPass`, `detailSkip=0`), `hud_opt` H1 (`preUpdate`, `preUpdSkip=1`) and dead `updCullFast` branch, `ra_shader_opt` zero-hit `Dedup*` fallback variants and `UserData compiled` log spam, plus dead globals/branches across `object_drawer_opt`, `enqueue_opt`, `overgrowth_opt`, `sim_opt`, `frame_opt`, and `overlap_opt`.
  - Hoisted `canUseFastRaSlots()` outside `drawWalkNear` bucket loop (~855K redundant checks/run saved on Omaha), inlined `g_lightMgrAttached` fast check, gated telemetry `qpcNow()` behind `cfg.logEnabled`, removed duplicate `isActive(co)` virtual call in `console_opt.cpp` (note: negative-caching `nullptr` in `g_coCache` regressed dynamic `.con` registration by 452K calls / +5.3 s and was immediately reverted, restoring `L6` `fastExec=1,691,612` / `5,757 ms`).
- **Stage 4 — `pr_qol.dll` hardening, cross-DLL shutdown safety & `manager/` sync:**
  - Serialized cross-thread `alListenerfv` calls between `pr_opti`'s `g_soundLane` and the main thread via `g_listenerCommitLock` + sequence guard; added `g_bfSoundOpening` barrier in `hookBfSoundOpen`, `SRWLOCK` on `EndpointChangeClient::lastDeviceId_`, and `WAIT_OBJECT_0`-guarded handle/CS teardown in `audio_qol.cpp` and `ergonomics_qol.cpp`.
  - Fixed `precision_qol.cpp` stale projection fields on `RenderView` slot eviction, `graphics_qol.cpp` `g_injectedAtoc` reset, `input_qol.cpp` two-phase MouseDevice verification + `g_rawCs` around `g_sampleQueue` + `kDIERR_INPUTLOST` deferred-key reset, `window_hook.cpp` redundant `forceReRegister`, `net_qol.cpp` `InitOnceExecuteOnce` resolvers + `count == 0` guard, and `bugfixes_qol.cpp` percent-encoded traversal filter.
  - Exported idempotent `PrQol_FlushStats()` from `pr_qol.dll` and updated `bench/hook/src/dllmain.cpp` so `lpvReserved != nullptr` exits flush stats without joining COM threads under the OS loader lock.
  - Hardened `config.cpp` (dynamic line read, UTF-8 BOM, inline comments, `strtol` for `threads`, removed dead `optStaticInv`), synced `manager/` (`terrain`, `hud_render`, `audio_hrtf_id`, BOM/inline comments; `cargo test` **13/13** passing), and improved `runtime/build.sh` (`zlib/*.h` + `.def` staleness checks, `-msse2 -mfpmath=sse`, safe parameterized env vars). `offline/tests`: **31 passed, 18 skipped**.

---

## 9. Stutter / Tail-Latency Reduction Pass (`1920×1080`, Wine 11.23, `pr_opti.dll + pr_qol.dll`, 1,800 Frames)

3-stage tail-latency pass targeting the top CPU frame-time spikes across `omaha_beach` and `donbas` (`--fps 60`, `pr_opti.dll + pr_qol.dll`):

### Clean Non-Profiled Before/After (`ref_s4c → st_final`)

| Map (100p Battle) | Run | Avg FPS | 1% Low FPS | 0.1% Low FPS | p99 (ms) | Max (ms) | CPU Submit (ms) | GPU (ms) | Avg DCs | Avg Tris |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(AAS 64)* | `ref_s4c_omaha` | 170.7 | 116.7 | 77.3 | 8.57 | 15.71 | 3.72 | 3.07 | 4,189 | 779.6K |
| | **`st_final_omaha`** | **170.8** | **124.9** *(+7.1%)* | **109.8** *(+42.0%)* | **8.00** *(-6.6%)* | **11.85** *(-24.6%)* | **3.69** | **3.01** | 4,188 | 779.5K |
| **`donbas`** *(AAS 64)* | `ref_s4c_donbas` | 352.1 | 214.9 | 192.9 | 4.65 | 5.53 | 1.60 | 1.38 | 1,861 | 712.9K |
| | **`st_final_donbas`** | 344.6 | 211.9 | 168.0 *(1 outlier)* | 4.72 | 7.30 | 1.63 | 1.41 | 1,861 | 712.9K |

### CPU-Profiled Top Spike Scopes (`ref_s4_*_cpu → st_s3_*_cpu`, avg / max self ms)

| Map | Overall (Avg / 1% / 0.1% FPS, p99 / Max ms) | `geomStreamTick` | `OverGrowth::render` | `ObjectDrawer::enqueue` | `RagDoll::update` | `Terrain::worldBegin` | `ObjectDrawer::cullPrep` |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Omaha `ref_s4`** | 151.5 / 109.1 / 75.6, 9.17 / 16.31 | 0.113 / 6.37 | 0.156 / 1.53 | 0.446 / 3.54 | 0.202 / 1.51 | 0.181 / 0.79 | 0.588 / 1.92 |
| **Omaha `st_s3`** | **169.0 / 124.6 / 106.2, 8.02 / 9.71** | **0.086 / 4.86** | **0.141 / 0.27** *(-82%)* | **0.420 / 1.37** *(-61%)* | **0.124 / 0.58** *(-62%)* | **0.153 / 0.31** *(-61%)* | **0.601 / 0.99** *(-48%)* |
| **Donbas `ref_s4`** | 276.9 / 153.9 / 128.0, 6.50 / 8.40 | 0.198 / 4.61 | 0.358 / 2.82 | 0.074 / 0.29 | 0.126 / 1.53 | 0.147 / 0.97 | 0.124 / 0.48 |
| **Donbas `st_s3`** | **334.0 / 203.8 / 175.3, 4.91 / 6.34** | **0.061 / 2.93** *(-69% avg)* | **0.202 / 1.07** *(-62%)* | **0.087 / 0.21** | **0.080 / 0.41** *(-73%)* | **0.069 / 0.28** *(-72%)* | **0.155 / 0.31** |

### Changes Implemented
- **Stage 1 (`77cd513`) — Scheduler spin, async overlap & profiler attribution:**
  - `runtime/common/timing.h`: median-of-5 ~1 ms TSC calibration (prevents startup preemption from shrinking spin windows).
  - `runtime/common/thread_pool.cpp`: raised worker/main spin windows `30/50 µs → 350/250 µs` to avoid Wine CV wake stalls across intra-frame barriers.
  - `runtime/pr_opti/src/overlap_opt.cpp`: `THREAD_PRIORITY_ABOVE_NORMAL` + `150 µs` join spin on `g_psmLane`/`g_soundLane`, `maxW`/`maxWait` telemetry, and `launchPendingSoundAsync()` moved to `onEnqueueEndOverlapHook()`. *(Concurrency boundary discovered via Wine crash backtrace: `BF2Audio` runs occlusion raycasts against `CollisionManager`'s shared non-thread-safe ray scratch vector during `BfSound::update`, so `g_soundLane` must never overlap `ObjectDrawer::enqueue`'s height probes.)*
  - `runtime/pr_opti/src/frame_opt.cpp` & `bench/hook/src/cpu_profiler.{h,cpp}`: split `origGeomStreamTick` timing (`origAvg`/`origMax`) from `joinSoundIfNeeded()` and added `RenderQueues::flushWithArg` (`slot +0x08`).
- **Stage 2 (`49b99a3`) — Dynamic-light sphere filtering, `RagDoll` hardening & `sim_opt` mid-add batching:**
  - `runtime/pr_opti/src/enqueue_opt.cpp`: snapshot `LightManager+0x1D0` visible point lights once/frame (exact `0x100F1EB0` sphere test) so only meshes intersecting a visible dynamic light fall back to retail (`dynLights: frames=6 keptFast=17,018 hitFb=206`, `staticFb` `7.6 → 1.1`/f, `skinnedFb` `0.2 → 0.0`/f); enlarged worker shader caches `64 → 256`.
  - `runtime/pr_opti/src/frame_opt.cpp`: capped `m_stepAccumulator` (`rag+0x4C`) to 1 substep for all awake ragdolls (including `stride == 1`), enforced `deadline` with `0.35 ms` floor + `prevAge` anti-starvation guard, and tightened sleeping strides (`6/10/20/30`).
  - `runtime/pr_opti/src/sim_opt.cpp`: batched `g_pendingMidAdds` into a single O(N+M) merge + one `rebuildNonEbIndices()`.
- **Stage 3 — `OverGrowth` cached fast low-LOD cell builder (`overgrowth_opt.cpp`):**
  - Disassembled `OverGrowthCell::addMesh` (`0x100D2090`), `StaticMesh::getTemplate` (`0x101040D0`), and `OverGrowthBatch` (`0x10219498`) to build a zero-alloc, per-`(geomIdx, submesh)` cached atlas/submesh lookup with SSE2 16-byte vertex packing (parallelized across `g_pool` for `>= 2` dirty cells), partial-range `Lock(0, usedBytes, ..., 0)`, empty-batch lock skip, O(1) patch stamp deduplication, and split `lod[diff/reb/maxReb]` telemetry.
  - Hit rates: **59/61 (`96.7%`)** Omaha (`reb` `0.010 → 0.002 ms/f`, `maxReb` `0.76 → 0.13 ms`), **496/530 (`93.6%`)** Donbas (`reb` `0.082 → 0.017 ms/f`, `cells` `0.134 → 0.069 ms/f`); remaining fallbacks are strictly initial VC7.1 `lowLodInsts` capacity growth (`cap=2`/`34`, `geom=0`, `ovf=0`, `upl=0`).

---

## 10. Phase 1F: D3D9 SM 3.0 Hardware Instancing (`1920×1080`, Wine 11.23 + DXVK 3.2.1, `pr_opti.dll + pr_qol.dll`, 1,800 Frames)

Call-level batched `SetStreamSourceFreq` hardware instancing (`runtime/pr_opti/src/ra_instancing.{h,cpp}` + `ra_shader_opt.cpp`, toggleable via `instancing=1`) targeting opaque `drawWalkNear` `stm*`, `leaf`, `trunkstmdetail`, and `trunkstmbase` shaders with generic `vs_3_0` bytecode rewriting, single `Lock/Unlock` per `drawWalkNear` call, zero pixel-shader patching, and `StateManager::onLostDevice` lifecycle cleanup:

| Map (100p Battle) | Mode | Avg FPS | 1% Low FPS | 0.1% Low FPS | p99 (ms) | CPU Submit (ms) | GPU (ms) | Avg Draw Calls | `drawWalkNear` (ms) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(AAS 64)* | `instancing=0` | 159.8 | 113.3 | 69.0 | 8.82 | 3.97 | 3.10 | 4,176 | 3,336.2 |
| | **`instancing=1`** | **173.6 (+8.6%)** | **123.8 (+9.2%)** | **109.3 (+58.5%)** | **8.08 (-8.4%)** | **3.50 (-11.8%)** | **2.59 (-16.4%)** | **1,162 (-72.2%)** | **2,359.0 (-29.3%)** |
| **`fallujah_west`** *(INS 64)* | `instancing=0` | 194.8 | 134.4 | 74.1 | 7.44 | 3.33 | 2.85 | 3,030 | 3,027.1 |
| | **`instancing=1`** | **213.0 (+9.4%)** *(217.7 +11.8% V2)* | **149.5 (+11.3%)** | **128.6 (+73.6%)** | **6.69 (-10.1%)** | **2.91 (-12.8%)** | **2.16 (-24.3%)** | **932 (-69.2%)** | **2,252.3 (-25.6%)** |
| **`donbas`** *(AAS 64)* | `instancing=0` | 317.2 | 199.3 | 167.6 | 5.02 | 1.77 | 1.51 | 1,856 | 1,187.5 |
| | **`instancing=1`** | **328.3 (+3.5%)** | **210.8 (+5.7%)** | **179.2 (+6.9%)** | **4.74 (-5.4%)** | **1.66 (-6.4%)** | **1.27 (-15.6%)** | **710 (-61.8%)** | **990.1 (-16.6%)** |

- **Visual & Shader Verification:** `MAE = 0.000` (bit-for-bit identical screenshots on both `omaha_beach` and `donbas`), `vsBuilt = 10/14/7`, `vsFail = 0`, `fallbacks = 0`, `constWrites` slashed `-82.9%` to `-84.3%`. Gains above are measured under DXVK (fast lockless CS); native Windows D3D9 drivers with higher per-draw-call CPU overhead benefit even more from the `-62%` to `-72%` draw-call reduction.

---

## 11. Phases A–E Runtime Refactor & 3-Map A/B (`1920×1080`, Wine 11.23 + DXVK 3.2.1, 1,800 Frames)

5-phase refactor, bugfix, codegen, load-time, and modularization campaign on `runtime/pr_opti` (`70ef48b` → `430ee2c`: commits `f3b0449`, `9a43c98`, `7a19fa4`, `0683f44`, `430ee2c`):

- **Binary Footprint (`pr_opti.dll`):** **`1.1M (1,065 KB) → 804K (822 KB, -22.7%)`**; `.data` `134.5 → 3.3 KB`; `.tls` `14.5 KB → 28 B`; `.eh_frame` `95.7 → 55.6 KB`; `.rdata` `50.1 → 39.5 KB`; `cmpxchg8b` `83 → 44`; `and $-8,%esp` `69 → 3`; `guard.o = 0`; **`0` raw `VirtualProtect(` calls** in `runtime/pr_opti/src/`; `pr_qol.dll` `511 → 491K`.
- **Modular TU Layout:** Top 5 monoliths (`4,089 / 3,052 / 2,399 / 2,219 / 1,813` LoC) split across **29 focused `.cpp` files** (max `1,360` LoC), sharing `pr_engine_abi.h`, `pr_math_sse.h`, `pr_patch.h`, and `pr_vc71.h`. `DirectOp` shrunk `88 → 32 B` (`drawWalkNear` `13.5 → 7.1 KB`, frame `664 → 216 B`, `0` allocs).

### Same-Clock-State A/B (`ab_base_*` [`70ef48b`] → `ref_phaseE_*_r2` [`430ee2c`], `--no-overlay --cpu-profile --load-profile`, `shots=0`)

| Map (Hotzone) | Run | Avg FPS | 1% Low | 0.1% Low | Frame (ms) | CPU Submit (ms) | GPU (ms) | `drawWalkNear` (ms) | `enqueue` / `cullPrep` / `OverGrowth` (ms) | `OldConsole::run` (ms) | Load (s) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`fallujah_west`** *(INS 64)* | `ab_base_fallujah` | 239.8 | 132.6 | 79.7 | 4.170 | 2.642 | 2.486 | 1,924.9 | 0.420 / 0.372 / 0.086 | 6,600 | 19.66 |
| | **`ref_phaseE_fallujah_r2`** | **240.9 (+0.5%)** | **135.5 (+2.2%)** | **113.5 (+42.3%)** | **4.151 (-0.5%)** | **2.608 (-1.3%)** | 2.480 | **1,862.1 (-3.3%)** | **0.407 / 0.369 / 0.083** | **6,469 (-2.0%)** | 19.73 |
| **`vadso_city`** *(CQ 64)* | `ab_base_vadso` | 270.7 | 142.6 | 117.6 | 3.695 | 2.083 | 1.812 | 1,750.6 | 0.370 / 0.358 / 0.067 | 7,241 | 20.50 |
| | **`ref_phaseE_vadso_r2`** | **272.1 (+0.5%)** | **157.6 (+10.5%)** | **130.0 (+10.6%)** | **3.675 (-0.5%)** | **2.055 (-1.3%)** | 1.798 | 1,754.8 | **0.349 / 0.355 / 0.066** | **7,145 (-1.3%)** | 20.66 |
| **`ascheberg`** *(CQ 32)* | `ab_base_ascheberg` | 273.5 | 116.1 | 109.5 | 3.656 | 2.267 | 1.862 | 1,042.0 | 0.546 / 0.259 / 0.126 | 7,260 | 21.40 |
| | **`ref_phaseE_ascheberg_r2`** | **276.4 (+1.1%)** | 110.3 | 97.4 | **3.618 (-1.0%)** | **2.229 (-1.7%)** | 2.192 | **991.5 (-4.8%)** | 0.551 / **0.239 / 0.119** | 7,289 | 21.82 |

- **Notes:** A mid-session host clock/power-state shift at `04:44:00` lifted both baseline and candidate FPS by ~35%; baseline DLLs (`70ef48b`) were rebuilt and re-run in the same clock state (`ab_base_*`) for strict apples-to-apples comparison. Screenshot parity verified on matching-state `ref_phaseE_*` runs (`MAE`: Fallujah `0.000/0.000/0.157`, Vadso `0.002/0.001/0.001`, Ascheberg `0.004/0.089/0.044`); `L7v2` `fail=0` on all runs (Ascheberg waits `85 → 45`). Tests: `cargo test` **15/15**, `offline/tests` **49/49 (18 skipped)**.

---

## 12. Tracks 1–4 Optimization, Untouched Hot-Paths & Modularization (`24acdfa` → `p4_*`, 3-Map Hotzones)

All runs below share the **same-session `powersave` clock baseline** (`ctrl_e_*` built from `24acdfa` in `/tmp/wt_phaseE`), run with `--no-overlay --cpu-profile --load-profile`, `1920×1080`, `1,800` frames, Wine 11.23 + DXVK 3.2.1.

| Map (Hotzone) | Phase | Avg FPS | 1% Low | 0.1% Low | p99 (ms) | CPU Submit (ms) | GPU (ms) | Avg DC | Warm Load (s) | `L11` (ms) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`fallujah_west`** *(INS 64)* | `ctrl_e` *(24acdfa)* | 171.7 | 113.4 | 88.2 | 8.82 | 3.62 | 2.75 | 930 | 20.88 | 876.0 |
| | `p1` *(Track 1)* | 170.4 | 107.4 | 62.9 | 9.31 | 3.67 | 2.74 | 930 | 21.15 | 871.7 |
| | `p2` *(Track 2)* | 176.5 | 130.8 | 96.7 | 7.65 | 3.47 | 2.55 | 930 | 20.92 | 879.7 |
| | `p34b` *(Track 3+4A)* | 170.3 | 120.5 | 73.3 | 8.30 | 3.64 | 2.70 | 929 | 19.97 | 3.8 |
| | **`p4` *(Final + 4C)*** | **170.5 (-0.7%)** | **122.7 (+8.2%)** | **97.1 (+10.1%)** | **8.15 (-7.5%)** | **3.62** | **2.67 (-2.9%)** | 933 | **19.98 (-0.90 s)** | **3.7 (237×)** |
| **`vadso_city`** *(CQ 64)* | `ctrl_e` *(24acdfa)* | 189.0 | 120.1 | 82.2 | 8.32 | 2.96 | 2.30 | 844 | 22.53 | 843.7 |
| | `p1` *(Track 1)* | 191.1 | 123.5 | 83.5 | 8.10 | 2.96 | 2.29 | 846 | 22.17 | 847.8 |
| | `p2` *(Track 2)* | 193.9 | 140.0 | 89.0 | 7.14 | 2.86 | 2.19 | 846 | 21.98 | 848.1 |
| | `p34b` *(Track 3+4A)* | 192.1 | 134.5 | 121.3 | 7.44 | 2.92 | 2.22 | 847 | 23.34* | 4.9 |
| | **`p4` *(Final + 4C)*** | **190.5 (+0.8%)** | **135.0 (+12.3%)** | **117.7 (+43.3%)** | **7.41 (-11.0%)** | **2.92 (-1.3%)** | **2.24 (-2.8%)** | 846 | **21.26 (-1.27 s)** | **3.8 (222×)** |
| **`ascheberg`** *(CQ 32)* | `ctrl_e` *(24acdfa)* | 184.3 | 94.8 | 81.8 | 10.55 | 3.20 | 3.10 | 492 | 23.58 | 870.1 |
| | `p1` *(Track 1)* | 190.9 | 96.6 | 85.8 | 10.36 | 3.13 | 3.07 | 492 | 23.22 | 877.0 |
| | `p2` *(Track 2)* | 196.5 | 101.9 | 84.4 | 9.82 | 2.83 | 2.72 | 492 | 23.27 | 880.5 |
| | `p34b` *(Track 3+4A)* | 200.5 | 106.5 | 85.9 | 9.39 | 2.77 | 2.75 | 492 | 22.37 | 3.8 |
| | **`p4` *(Final + 4C)*** | **198.1 (+7.5%)** | **104.3 (+10.1%)** | **92.3 (+12.8%)** | **9.58 (-9.1%)** | **2.80 (-12.4%)** | **2.75 (-11.2%)** | 493 | **22.27 (-1.31 s)** | **4.0 (218×)** |

- *Note (`p34b_vadso` load `23.34 s`):* Transient host-load burst during `loadAllConFiles`; `p4_vadso` normalized to `21.26 s` (`loadAllConFiles = 5,205.9 ms`).
- **Key Highlights:** Zero-light `soundLane` gate + `gatherLightsForSphere` short-circuit (Track 2) drove **`ParticleMgr::draw -30% to -42%`** and massive 1%/0.1% low gains across all 3 maps; `L11` `D3DX_DEFAULT_NONPOW2` fast path slashed UI texture loading from **`~844–876 ms → 3.7–4.0 ms`** (`-0.90` to `-1.31 s` total warm load); `OccluderPlaneSoA4` alignment fix eliminated a 32-bit `movaps` fault on maps with occluders (Vadso: `occluders=3,799`, `tested=4.67M`, `hidden=9,601`); `p4_*` confirmed 100% refactor parity vs `p34b_*` with **`vsFail=0`, `fallbacks=0`, `effectFallbackOps=0`**, and `L10 v2` **`42/42`** warm hits on all 3 maps. Visual parity verified on `p34b_fallujah` (`shot_p34b_fallujah_f88157_00.bmp`).
- **DLL Footprint (`runtime/build/`):** `pr_opti.dll` `817 KB`, `pr_qol.dll` `491 KB`, `d3d9.dll` **`52 KB`** (`-236 KB` vs pre-Track 1 `288 KB`), `Memory.dll` `22 KB`.

---

## 13. `pr_opti` Audit & Phases 1–4 Hardening, Tail-Latency, Hot-Path CPU & Refactor (`de507f8` → `ph4b_*`, 5-Map Hotzones)

All runs below share the **same-session `performance` clock baseline** (`base5_*` built from `de507f8`), measured via `bench/prbench.py timedemo` with `--fps 60 --warmup-frames 300 --max-frames 1800 --no-overlay --cpu-profile --power-profile performance`, `1920×1080`, Wine 11.23 Staging + DXVK 3.2.1 (`unfocused=0`, `present_errors=0`, `bad=0`, `vsFail=0`, `fallbacks=0`, `effectFallbackOps=0`, `commitRun=0` across all final runs).

| Map (Hotzone) | Phase | Avg FPS | 1% Low | 0.1% Low | p99 (ms) | max (ms) | CPU (ms) | GPU (ms) | Avg DC | ΔAvg vs `base5` |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`fallujah_west`** *(INS 64)* | `base5` *(de507f8)* | 188.0 | 130.1 | 100.0 | 7.69 | 17.82 | 3.25 | 2.52 | 930 | — |
| | `ph1b` *(Hardening)* | 187.9 | 125.5 | 103.7 | 7.97 | 19.26 | 3.25 | 2.56 | 930 | -0.1% |
| | `ph2b` *(Tail-latency)* | 186.1 | 128.8 | 82.3 | 7.76 | 21.05 | 3.30 | 2.52 | 930 | -1.0% |
| | `ph3` *(Hot-path CPU)* | 189.3 | 132.3 | 109.6 | 7.56 | 23.68 | 3.22 | 2.51 | 930 | +0.7% |
| | **`ph4b` *(Final)*** | 186.7 | **134.3** | 102.5 | **7.44** | 20.38 | 3.25 | 2.52 | 931 | -0.7% |
| **`omaha_beach`** *(CQ 64)* | `base5` *(de507f8)* | 150.8 | 109.8 | 85.6 | 9.11 | 18.32 | 4.02 | 3.05 | 1,161 | — |
| | `ph1b` *(Hardening)* | 149.5 | 104.3 | 85.0 | 9.59 | 25.49 | 4.04 | 3.06 | 1,161 | -0.9% |
| | `ph2b` *(Tail-latency)* | 150.6 | 108.4 | 92.5 | 9.22 | 20.20 | 4.01 | 3.02 | 1,161 | -0.1% |
| | `ph3` *(Hot-path CPU)* | 150.3 | 106.9 | 96.8 | 9.36 | 20.68 | 4.01 | 3.02 | 1,160 | -0.4% |
| | **`ph4b` *(Final)*** | **151.9** | 105.3 | 89.6 | 9.50 | 22.18 | **3.96** | **2.99** | 1,160 | **+0.7%** |
| **`beirut`** *(CQ 64)* | `base5` *(de507f8)* | 221.3 | 151.0 | 128.0 | 6.62 | 21.95 | 2.53 | 2.07 | 983 | — |
| | `ph1b` *(Hardening)* | 220.1 | 147.4 | 120.0 | 6.79 | 21.16 | 2.50 | 2.02 | 989 | -0.5% |
| | `ph2b` *(Tail-latency)* | 217.3 | 143.2 | 110.4 | 6.98 | 22.50 | 2.55 | 2.11 | 986 | -1.8% |
| | `ph3` *(Hot-path CPU)* | 222.4 | 150.3 | 119.8 | 6.65 | 19.49 | 2.46 | 2.05 | 988 | +0.5% |
| | **`ph4b` *(Final, r2)*** | 219.9 | 146.9 | 121.7 | 6.81 | 22.09 | **2.51** | 2.07 | 989 | -0.6% |
| **`vadso_city`** *(CQ 64)* | `base5` *(de507f8)* | 205.3 | 142.1 | 126.8 | 7.04 | 8.30 | 2.69 | 2.13 | 846 | — |
| | `ph1b` *(Hardening)* | 211.5 | 141.9 | 123.3 | 7.05 | 8.80 | 2.61 | 2.09 | 846 | +3.0% |
| | `ph2b` *(Tail-latency)* | 210.4 | 146.8 | 131.1 | 6.81 | 8.67 | 2.61 | 2.08 | 847 | +2.5% |
| | `ph3` *(Hot-path CPU)* | 209.0 | 147.1 | 129.5 | 6.80 | 9.69 | 2.62 | 2.08 | 848 | +1.8% |
| | **`ph4b` *(Final)*** | **212.6** | **145.7** | **128.0** | **6.87** | **8.17** | **2.58** | **2.07** | 846 | **+3.5%** |
| **`ascheberg`** *(CQ 32)* | `base5` *(de507f8)* | 213.9 | 111.7 | 90.9 | 8.96 | 11.40 | 2.62 | 2.66 | 492 | — |
| | `ph1b` *(Hardening)* | 216.5 | 113.0 | 98.0 | 8.85 | 10.51 | 2.57 | 2.59 | 492 | +1.2% |
| | `ph2b` *(Tail-latency)* | 213.6 | 111.2 | 93.4 | 8.99 | 11.03 | 2.59 | 2.65 | 492 | -0.2% |
| | `ph3` *(Hot-path CPU)* | 217.2 | 111.8 | 92.8 | 8.95 | 11.10 | 2.54 | 2.63 | 493 | +1.5% |
| | **`ph4b` *(Final)*** | **218.7** | **114.0** | **93.5** | **8.77** | 12.19 | **2.53** | 2.65 | 493 | **+2.2%** |

- **Phase 1 (`3624c99` — Correctness, Lifecycle & Concurrency):** Fixed `instVsBound`/`lastBoundInstDecl`/`g_lastRsValid` resets, `isRel` register reject & `D3DCAPS9` stream cap, device-reset cache invalidation (`hud_opt`, `overlap_opt`, `sim_phys_nodes`, `od_spatial_cache`, `enqueue_opt`), `light_mgr_opt` publish ordering & NaN guards, main-thread deferral for dirty occluders & `!useQuadMirror` fallback, `overgrowth_lowlod` 16-bit index guard, `sprite_opt` negative wrap, `skel_anim_opt` guards, and `anim_lod_opt` evicted-slot deadline.
- **Phase 2 (`22a8877` — Tail-Latency):** Expanded `InstanceBufferRing` `4 → 16 MB` (`vbDiscards` `164→40`, `219→54`, `68→17`, `120→30`, `58→14`), raised `kMaxWindAffectors`/`kMaxDynamicLights` `32 → 128` (`ascheberg` wind fallbacks **`59,504 → 5,488`, -90.8%**), added `OverGrowth` budgeted nearest-first rebuilds (`max 4/f`) & `ensureCachedLodGeom` pre-warm, 8-bucket staggered non-EB sweep, deficit-only `ThreadPool` wake (retaining `350/250µs` and `150µs` spin windows after shorter spins regressed Wine tail latency), and `hookGeomStreamTick` anti-stacking.
- **Phase 3 (`1f5cff6` — Hot-Path CPU):** Added 128-entry 2-way `terrain_opt` `g_techCache` (`omaha` `techMiss` `19,086 → 16,269`, **-14.8%**), exact `minMargin` camera-delta skip for `OverGrowth` `lowLodDiff` (**`-36%` to `-50%`**, e.g. `vadso` `0.016 → 0.008 ms`), specialized 2-step/3-step `stm` instancing VB packers + `!hasBatchKey` skip, `outBucket0Failed` duplicate-call skip, inline `StaticMesh` occluder record count, `isSorted` fast-path, lazy `sprite_opt` init, and `>=90m`/`>=150m` awake ragdoll stride (`visDist -10% to -14%`). Untested `leafog` allowlist entry was reverted prior to commit.
- **Phase 4 (`ph4b` — Deduplication & Build Hygiene):** Extracted `runtime/common/srw_lock.h` (`SrwSharedGuard`/`SrwExclusiveGuard`), promoted `FlatPtrMap` to `runtime/pr_opti/include/pr_flat_map.h`, added `vc71NextNode` & `kFnv1a64*` to `pr_vc71.h`, gated `ra_inst_probe.cpp` on `PR_OPTI_WITH_INST_PROBE=1`, removed stale `sim_opt.o`/`interp_skel_opt.o`, and removed duplicate `g_sharedTmplRotCache` reset.
  - **Empirical Codegen Guardrail:** Adding extra LTO link-line flags (`-fno-exceptions ... -Wl,-O1`) and `[[gnu::cold]]` attributes in `ph4` shifted `RenderQueue::drawWalkNear` code layout and regressed `beirut` (`1,978 → 2,108 ms`, `-2.1%` Avg) and `ascheberg` (`1,311 → 1,403 ms`, `-2.5%` Avg). Reverting only those flags/attributes (`ph4b`) immediately recovered `omaha` (`151.9` FPS, CPU `3.96 ms`), `vadso` (`212.6` FPS, `+3.5%` vs `base5`), `ascheberg` (`218.7` FPS, `+2.2%` vs `base5`, 1% Low `114.0`, p99 `8.77 ms`), `fallujah` (1% Low `134.3`, p99 `7.44 ms`), and `beirut` (`219.9` FPS on `r2`).
- **Tests:** `python3 -m unittest discover -s offline/tests -v` (**49 OK, 18 skipped**), `cargo test --manifest-path manager/Cargo.toml` (**15/15 passed**).
- **DLL Footprint (`runtime/build/`):** `pr_opti.dll` `834 KB`, `pr_qol.dll` `491 KB`, `d3d9.dll` `52 KB`, `Memory.dll` `22 KB`.

---

## 14. 8 New Battle Hotzone Demos (`1920×1080` High, Locked Clocks, Retail vs `pr_opti + pr_qol + Memory.dll`)

All runs executed via `bench/prbench.py timedemo` with `--width 1920 --height 1080 --quality high --fps 60 --warmup-frames 300 --max-frames 1800 --no-overlay --cpu-profile --load-profile --power-profile performance --lock-clocks` (Wine 11.23 Staging + DXVK 3.2.1, RTX 2060 locked at `1875 MHz`, CPU `performance` governor; `tainted=False`, `unfocused_frames=0`, `present_errors=0`, `vsFail=0`, `fallbacks=0`, `effectFallbackOps=0`, `commitRun=0`, `L10=42/42`, `L11=22/22`, `L7v2 fail=0` across all 16 runs; `assault_on_grozny` + `vung_ro` + V2 `muttrah_city_2`/`yamalia`/`kashan_desert` measured with the 6-slot `ObjectManager` overlap barrier and default `mt_overlap=1`).

| Map (Layer) | Avg FPS (Ret → Opt) | 1% Low (Ret → Opt) | 0.1% Low (Ret → Opt) | p99 (ms) | CPU (ms) | GPU (ms) | Draw Calls (Ret → Opt) | Tris | Warm Load |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`assault_on_grozny`** *(CQ 128)* | 75.4 → **205.0** (+171.9%) | 52.5 → **123.0** (+134.3%) | 48.4 → **97.8** (+102.1%) | 19.05 → 8.13 | 7.98 → 3.15 | 4.67 → 2.71 | 2,715 → **1,040** (-61.7%) | 746K | 82.2 → **21.1s** |
| **`muttrah_city_2`** *(CQ 64, V2 cam)* | 84.4 → **251.8** (+198.4%) | 60.3 → **161.6** (+168.0%) | 52.1 → **122.3** (+134.8%) | 16.59 → 6.19 | 7.08 → 2.27 | 3.59 → 1.93 | 2,396 → **1,240** (-48.3%) | 661K | 78.5 → **19.0s** |
| **`vung_ro`** *(CQ 64)* | 98.0 → **290.5** (+196.3%) | 66.8 → **181.1** (+171.1%) | 59.7 → **103.7** (+73.6%) | 14.97 → 5.52 | 6.22 → 1.98 | 3.44 → 1.59 | 2,911 → **1,021** (-64.9%) | 1,711K | 79.4 → **19.9s** |
| **`albasrah_2`** *(INS 64)* | 108.8 → **311.8** (+186.6%) | 78.8 → **199.5** (+153.3%) | 71.3 → **176.3** (+147.4%) | 12.70 → 5.01 | 4.50 → 1.74 | 2.38 → 1.59 | 1,361 → **732** (-46.2%) | 757K | 78.6 → **19.5s** |
| **`bamyan`** *(INS 64)* | 109.8 → **292.5** (+166.3%) | 73.7 → **177.7** (+141.0%) | 68.3 → **114.8** (+68.0%) | 13.56 → 5.63 | 4.50 → 1.79 | 2.34 → 1.47 | 1,295 → **639** (-50.7%) | 340K | 81.1 → **20.6s** |
| **`saaremaa`** *(CQ 64)* | 125.2 → **355.6** (+184.1%) | 85.0 → **216.2** (+154.3%) | 68.5 → **194.8** (+184.6%) | 11.76 → 4.63 | 4.40 → 1.51 | 2.45 → 2.21 | 1,757 → **769** (-56.2%) | 906K | 78.0 → **18.9s** |
| **`yamalia`** *(CQ 64, V2 cam)* | 130.3 → **360.9** (+176.9%) | 86.9 → **201.5** (+131.9%) | 75.0 → **154.1** (+105.5%) | 11.51 → 4.96 | 3.70 → 1.33 | 1.93 → 0.93 | 1,408 → **450** (-68.0%) | 557K | 77.4 → **19.0s** |
| **`kashan_desert`** *(CQ 64, V2 cam)* | 162.0 → **421.9** (+160.4%) | 105.2 → **237.5** (+125.8%) | 95.3 → **206.0** (+116.0%) | 9.51 → 4.21 | 2.83 → 1.19 | 1.71 → 1.15 | 863 → **391** (-54.7%) | 484K | 78.3 → **19.4s** |

### Ablations (`assault_on_grozny` & `vung_ro`)
- **`assault_on_grozny` (CQ 128):**
  - `mt_overlap=0, instancing=0`: `176.0 FPS` (`1% 98.5`, `2,701 DC`, CPU `3.07 ms`, GPU `2.67 ms`)
  - `mt_overlap=0, instancing=1`: `184.3 FPS` (`+4.7%`, `1% 102.7`, `1,042 DC`, CPU `2.82 ms`, GPU `2.49 ms`)
  - `mt_overlap=1, instancing=1` *(with 6-slot `ObjectManager` barrier, 3/3 clean runs)*: **`203.7 / 205.8 / 205.0 FPS`** (**`+11.2%` Avg / `+15.4%`–`+19.8%` 1% Low** over `mt_overlap=0`, `omJoin[snd=299/302/307]`).
- **`vung_ro` (CQ 64, 1.71M tris):** `mt_overlap=0, instancing=1` = `261.1 FPS` (`1% 143.6`, `0.1% 99.7`) → `mt_overlap=1, instancing=1` = **`290.5–294.3 FPS`** (**`+11–13%` Avg, `+26–32%` 1% Low**); `mt_overlap=1, instancing=0` = `278.0 FPS` (`2,914 DC`, CPU `2.16 ms`, GPU `1.76 ms`) → `instancing=1` **`+5.9%` Avg, `-65.0%` DCs**.

### Key Bugs Fixed & Findings Surfaced
1. **Fixed `g_soundLane` vs `ObjectManager+0x60` data race (`overlap_opt.cpp` + `pr_offsets.h`):**
   - Full binary audit of `BfSound::update` (`PRBF2.exe`) and `RendDX9.dll` confirmed `g_system+0x28/+0x2c` are 1-byte `ret` stubs, sound CVars are read-only, `RendDX9.dll` does not import `BF2Audio.dll`, and the **sole shared mutable resource** during rendering is `ObjectManager`'s embedded scratch `std::vector<Pair>` at `[ObjectManager+0x60]` (`vtable 0x009202E0`), mutated by 6 spatial-query slots (`+0x3C`, `+0x64`, `+0x68`, `+0x6C`, `+0x70`, `+0x74`) and called from multiple `RendDX9.dll` sites (`LightManager::gatherLightsForSphere`, `0x10127890`, `0x101a706e`, `0x101a71ae`).
   - Added a centralized 6-slot `ObjectManager` vtable barrier (`guardObjectManagerScratch()`) that joins any active non-self async lane before touching `[this+0x60]`. Verified **3/3 clean** on `assault_on_grozny` (`omJoin[snd=299..307]`) and caught latent races on every other tested map (`yamalia`: `6`, `muttrah_city_2`: `4`, `vung_ro`: `3`, `kashan_desert`: `1`).
2. **Grozny elevated dynamic lights (`dynLights: frames=1,515 / 2,122`, `maxN=3`):**
   - Telemetry logged `sample=(-65.6, 27.0, 213.9 r=2.0)`, matching a demo `destroy` event at `(-65.4, 29.4, 218.6)` `2.5s` before `cam_start_tick` — a burning destroyed armored vehicle (`e_dstate_land_heavysmoke` → `em_dstate_land_heavySmoke_lightsource`, persistent `r=2.0m` point light) plus active combat explosions/muzzle flashes in the bridge hotzone, not static map lights.
3. **Fixed `bench/analyze_demo.py` yaw sign bug, lowered `--min-3d-dc`, and upgraded 3 cams:**
   - `_look_at_yaw_pitch` used `atan2(+dx, dz)` instead of `atan2(-dx, dz)` for BF2's row-major `Quat::toMat`, mirroring East (`+X`) to West (`-X`) so `muttrah_city_2` looked away from downtown into a mountain cliff (`198` retail DCs), `yamalia` turned away from Romeo Five's trenches (`569` DCs), and `kashan_desert` faced open desert (`403` DCs).
   - Fixed the yaw sign, added `--start-azimuth`, lowered default `--min-3d-dc` in `bench/prbench.py` (`150 → 100` so Muttrah's `107–138` DC overview camera never stalls L4 fast-forward), and regenerated `muttrah_city_2` (`az=320°+55°`, `198 → 2,396` retail DCs), `yamalia` (`az=215°+60°`, `569 → 1,408` retail DCs), and `kashan_desert` (`az=190°+55°`, `403 → 863` retail DCs). All 3 verified visually in `bench/results/n8_shots_v2/`.
4. **Additional optimization signals:**
   - `soundAsync` tail spikes: `maxW`/`maxWait` reaches **19–22 ms** on `albasrah_2`, `yamalia`, `vung_ro`, and `13–15 ms` on `assault_on_grozny`.
   - `OverGrowth` shadow check fallbacks: `yamalia` `skip=30,625 / call=183,293` (**85.7%** retail fallback) and `saaremaa` `skip=581,593 / call=427,610` (**42.4%**); `saaremaa` also shows `acq=0.107 ms`.
   - Occluders: `assault_on_grozny` (`5,048` occluders, `4.87M` tests) and `vung_ro` (`2,740` occluders, `2.84M` tests) both reported **`hidden=0`**.

---

## 15. 5-Map Scene-Aware Cam (`d0a907a`) Retail vs Opti Frametime Jitter & Spike-Attribution Profile (`1920×1080` High, Locked Clocks)

Measured on the regenerated `d0a907a` scene-aware hotzone cams (`--fps 60 --warmup-frames 300 --max-frames 1800 --no-overlay --cpu-profile --power-profile performance --lock-clocks`, Wine 11.23 Staging + DXVK 3.2.1, RTX 2060 locked at `1875 MHz`, `tainted=False`, `unfocused_frames=0` across all 10 runs), using per-frame CPU scope logging (`prbench_cpu_frames.csv`, 67 scopes + `unattrib_ms` per frame).

### 15.1 Headline Performance & Clean In-Game Jitter (`Retail → Opti`)

*(Opti `0.1% Low` / `Max` / `Std` shown excluding the single cold-prefix `wineserver` 30s `.reg` flush artifact at `elapsed_s = 27.51–27.54s`; raw values with that one-shot Wine boot flush in parentheses.)*

| Map (Hotzone) | Avg FPS (Ret → Opt) | 1% Low (Ret → Opt) | 0.1% Low (Ret → Opt) | Frame Std (ms) | `\|d1\|` Med / p99 (ms) | `\|d2\|` Med (ms) | 30Hz Sim Step (ms) | `>6.94ms` / `>8.33ms` / `>16.67ms` (of 1,800) | CPU / GPU (ms) | DCs (Ret → Opt) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(CQ 64)* | 62.6 → **221.9** (+254%) | 46.2 → **140.5** (+204%) | 43.3 → **97.3** *(95.0)* | 2.19 → **0.86** | 3.47/7.37 → **1.27/3.71** | 0.35 → **0.22** | +3.67 → **+1.18** | 1800/1800/637 → **19/7/0** | 2.56 / 1.93 | 2,686 → **1,080** (-60%) |
| **`fallujah_west`** *(INS 64)* | 73.4 → **227.5** (+210%) | 58.8 → **162.4** (+176%) | 54.7 → **114.6** *(105.4)* | 1.61 → **0.74** | 2.86/5.14 → **1.18/2.60** | 0.27 → **0.22** | +2.98 → **+1.15** | 1800/1800/34 → **4/4/0** | 2.73 / 2.19 | 3,011 → **1,057** (-65%) |
| **`assault_on_grozny`** *(CQ 128)* | 66.8 → **184.1** (+176%) | 51.9 → **117.5** (+126%) | 48.3 → **99.5** *(95.8)* | 2.04 → **1.05** | 3.66/6.59 → **1.51/4.35** | 0.31 → **0.33** | +3.82 → **+1.70** | 1800/1800/493 → **153/22/0** | 3.71 / 2.81 | 3,078 → **1,338** (-57%) |
| **`muttrah_city_2`** *(CQ 64)* | 80.8 → **251.6** (+211%) | 57.7 → **168.2** (+192%) | 52.1 → **131.9** *(123.9)* | 2.13 → **0.82** | 3.69/7.30 → **1.31/2.80** | 0.27 → **0.22** | +3.91 → **+1.21** | 1800/1800/34 → **4/1/0** | 2.30 / 1.96 | 2,431 → **1,279** (-47%) |
| **`donbas`** *(CQ 64)* | 70.5 → **237.9** (+237%) | 57.2 → **168.5** (+195%) | 52.4 → **136.0** *(102.6)* | 1.74 → **0.80** | 3.28/5.32 → **1.36/2.62** | 0.27 → **0.18** | +3.28 → **+1.38** | 1800/1800/118 → **4/2/0** | 2.62 / 2.18 | 3,724 → **1,344** (-64%) |

### 15.2 Per-Frame Jitter & Spike Root Causes (Exact Covariance & Spike Attribution)
1. **Cold-prefix Wine `wineserver` 30s registry flush (benchmark artifact, NOT gameplay):** Every single Opti run recorded one `16.97–21.20 ms` spike (`11.5–16.2 ms` inside `unattrib_ms`/`Present`) at **`elapsed_s = 27.51–27.54s`**, matching `system.reg`/`userdef.reg`/`user.reg` `mtime` to within `3 ms`. Retail hides this flush inside its `80s` map load; Opti loads in `16–20s`, placing the one-shot flush mid-recording. Does not recur in warm sessions or occur on native Windows.
2. **`#1` Real In-Game Jitter Source — `BF2Sound::update` tail spikes leaking onto the main thread (`8–11.2 ms` frames):**
   - **`ObjectManager+0x60` barrier (`omJoin`) inside `OverGrowth::render` / `Undergrowth::render`:** Whenever any dynamic light is active (`2,101/2,122` frames on Grozny; `4–12` frames on the other 4 maps), `LightManager::gatherLightsForSphere` touches `ObjectManager+0x60` and stalls `2.0–5.15 ms` on `g_soundLane`. Exact 1:1 count match: `omJoin[snd]` = `430` Grozny (`Undergrowth::render` = `57.4%` of sim-frame variance, `0.498 → 0.847 ms` avg, `4.07 ms` max), `11` Omaha (`OverGrowth` max `5.15 ms`), `7` Fallujah (`3.74 ms`), `5` Muttrah (`2.30 ms`), `4` Donbas (`3.51 ms`).
   - **End-of-frame `geomStreamTick` sound join (`51–72%` of all `NoSim` frame variance on Omaha/Fallujah/Muttrah):** When stock Creative software `BF2OpenAL.dll` (`128` voices) + occlusion raycasts exceed the `~2.2 ms` render overlap window (`3–7 ms` retail bursts, `7–19 ms` async), the remainder blocks `onRenderFrameEndOverlapHook()` (`max 5.62 ms` Omaha, `3.16 ms` Muttrah, `2.28 ms` Fallujah).
3. **`#2` Steady Cadence Jitter — 30Hz Simulation Tick (`+1.15–1.70 ms` every 33.3 ms):** Cut ~65% vs Retail (`+2.98–3.91 ms`); breaks down to `~1.0–1.16 ms/tick` (`updateObjects` `0.35–0.42 ms`, `predictRemote` `0.16–0.27 ms`, `PhysicsNodeMgr` `0.10–0.17 ms`, `stepWorld` `0.09–0.16 ms`, `receive` `0.10–0.13 ms`, `worldCollision` `0.03–0.15 ms`).
4. **`#3` Secondary Micro-Spikes:** `RenderQueues::flushWithArg` (`+0.5–1.8 ms`, max `2.0–3.2 ms`), `RagDoll::update` (`11–27%` of `NoSim` variance on Grozny/Muttrah/Donbas, max `0.87–1.55 ms`), `ParticleMgr::draw` (`max 0.50–1.26 ms`), `ObjectMgr::updateObjects` (`max 1.5–2.0 ms`).

---

## 16. Avg FPS & Jitter Pass (`jp3_opt`) + OpenAL Soft A/B (`jp3_oal`) (`1920×1080` High, Locked Clocks)

Targeted pass implementing only empirically justified, low-risk fixes from Section 15 (skipping zero-gain `leafog`/`trunkog` allowlisting, risky `drawWalkDefault` PS bytecode rewriting, and unsafe post-`Present` sound overlap):

1. **Fixed 20-year-old DICE `UndergrowthSystem::render` light-sphere radius bug (`RendDX9+0x14A65B`, `light_mgr_opt.cpp`):** `BoundingBox::recalculate` (`0x101C6570`) stores the **origin-based** radius (`250–1,500 m`) at `[aabb+0x18]` (`[ebp-0xD8]`) and the **center-based** radius (`~10 m`) at `[aabb+0x1C]` (`[ebp-0xD4]`). Retail passed `[ebp-0xD8]` into `LightManager::gatherLightsForSphere(cellCenter, radius, ...)`, forcing 100% of visible grass cells to overlap every point light and run `ObjectManager::testRay` (blocking on `g_soundLane`). Patching `0x28 → 0x2C` restored true cell-radius testing.
2. **100% lossless per-frame cached `LightManager::visibleLights` bounding-sphere pre-filter (`light_mgr_opt.cpp`):** Eliminated `80,218 / 90,766` (`88.4%`) `gatherLightsForSphere` calls and `2,306 / 8,652` (`26.7%`) `gatherLightsForGeometry` calls on `assault_on_grozny` (preserving exact `out`-clearing semantics and lifecycle resets).
3. **Fixed `RagDoll::update` phase-lock herd spikes (`anim_lod_opt.cpp`):** Fixed `g_ragFrameCounter` underflow (`0 → 1024u`) that clamped 90% of sleeping corpses to `lastFrame = 0`, staggered both awake (`stride > 1`) and sleeping corpses on first sight, capped `maxClientMs` to `[0.15, 0.35] ms`, and added a hard per-frame cap of `2` sleeping `RagDoll::update` calls (`prevAge < stride * 4`).
4. **Main-thread `BfSound::calcRoomRatio` spatial cache (`overlap_opt.cpp`):** Hooked `0x007DEB5E → 0x007DEE40` (`89%` hit rate: `946 hit / 120 miss`), while retaining safe `g_soundLane` barriers because disassembly + self-healing verification proved `BF2Audio.dll` legitimately calls `PRBF2.exe+0x3DF5F7` (`SoundRayCallback` → `ObjectManager::testRay`).
5. **Vehicle-seated passenger `visDist` throttling (`object_drawer_opt.cpp`):** Throttled `rej == 3` non-local seated soldiers at `>= 60 / 110 / 150 m` (`stride 2 / 3 / 4`).

### Results (`jp_opt_* → jp3_opt_* → jp3_oal_*`, clean of one-shot `t=27.5s` Wine `.reg` flush)

| Map | Build | Avg FPS | 1% Low | 0.1% Low *(Raw)* | p99 (ms) | Max Clean | `>6.94` / `>8.33 ms` | CPU / GPU (ms) | `UG` avg (ms) | `RagDoll` max (ms) | `OM` max (ms) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** | `jp_opt` | 221.9 | 140.5 | 97.3 *(95.0)* | 7.12 | 11.18 | 19 / 7 | 2.56 / 1.93 | 0.10 | 0.92 | 2.02 |
| | `jp3_opt` | 220.8 | **151.0** (+7.5%) | **104.6** *(97.6)* | **6.62** | 10.88 | 14 / 5 | 2.61 / 1.96 | 0.10 | **0.49** (-47%) | 1.47 |
| | **`jp3_oal` *(+OpenAL Soft)*** | **230.1** (+3.7%) | **166.9** (+18.8%) | **115.1** *(107.8)* | **5.99** (-15.9%) | **9.37** | **12 / 4** | 2.58 / 1.93 | 0.10 | **0.56** | **1.00** |
| **`fallujah_west`** | `jp_opt` | 227.5 | 162.4 | 114.6 *(105.4)* | 6.16 | 10.54 | 4 / 4 | 2.73 / 2.19 | 0.05 | 1.23 | 1.50 |
| | `jp3_opt` | **229.5** (+0.9%) | 164.3 (+1.2%) | 144.0 *(110.6)* | 6.09 | 11.21 | 3 / 2 | **2.71 / 2.18** | 0.05 | 0.61 (-50%) | 1.22 |
| | **`jp3_oal` *(+OpenAL Soft)*** | 225.7 | **169.0** (+4.1%) | **145.8** *(110.2)* | **5.92** (-3.9%) | **10.15** | **2 / 2** | 2.84 / 2.25 | 0.05 | **0.57** (-54%) | **1.10** |
| **`assault_on_grozny`** | `jp_opt` | 184.1 | 117.5 | 99.5 *(95.8)* | 8.51 | 10.71 | 153 / 22 | 3.71 / 2.81 | 0.67 | 1.55 | 1.73 |
| | `jp3_opt` | **200.9** (+9.1%) | **124.0** (+5.5%) | **104.2** *(99.8)* | **8.07** | **10.10** | **95 / 12** | **3.28 / 2.40** | **0.29** (-57%) | **0.70** (-55%) | **1.18** |
| | **`jp3_oal` *(+OpenAL Soft)*** | **204.5** (+11.1%) | **137.2** (+16.8%) | **118.8** *(108.6)* | **7.29** (-14.3%) | **10.38** | **26 / 4** (-83%) | **3.22 / 2.32** | **0.18** (-74%) | **0.85** | **1.03** |
| **`muttrah_city_2`** | `jp_opt` | 251.6 | 168.2 | 131.9 *(123.9)* | 5.95 | 8.72 | 4 / 1 | 2.30 / 1.96 | 0.04 | 1.53 | 1.70 |
| | `jp3_opt` | 249.0 | 167.6 | 138.3 *(126.7)* | 5.97 | 8.12 | 3 / 0 | 2.32 / 1.94 | 0.04 | 0.74 (-52%) | 1.73 |
| | **`jp3_oal` *(+OpenAL Soft)*** | **252.6** (+0.4%) | **177.7** (+5.6%) | **151.8** *(134.5)* | **5.63** (-5.4%) | **8.04** | **2 / 0** | 2.40 / 2.03 | 0.04 | **0.68** (-56%) | **0.82** |
| **`donbas`** | `jp_opt` | 237.9 | 168.5 | 136.0 *(102.6)* | 5.94 | 10.16 | 4 / 2 | 2.62 / 2.18 | 0.06 | 0.87 | 0.78 |
| | `jp3_opt` | 233.7 | 161.3 | 134.5 *(121.2)* | 6.20 | 9.97 | 7 / 1 | 2.66 / 2.20 | 0.06 | 0.59 (-32%) | 0.95 |
| | **`jp3_oal` *(+OpenAL Soft)*** | **239.8** (+0.8%) | **173.8** (+3.1%) | 130.8 *(**126.4**)* | **5.75** (-3.2%) | **8.09** | **5 / 0** | 2.63 / 2.18 | 0.06 | **0.43** (-51%) | **0.62** |

*Key takeaway:* Across all 5 maps, combining `jp3_opt` with OpenAL Soft (`BF2OpenAL.dll` 1.25.2 — now enabled by default on full installs in PR Opti Manager) improved `1% Low` (+2.9% to +10.6% over `jp3_opt`, +3.1% to +18.8% over `jp_opt`), cut `soundAsync` waits by **-33% to -75%** (`omaha` `274 → 88`, `fallujah` `161 → 40`, `grozny` `415 → 278` with `wait/w 0.88 → 0.53 ms`, `muttrah` `236 → 82`, `donbas` `48 → 15`), reduced `ObjectMgr::updateObjects` peak frame time on 5/5 maps, and eliminated perceptible 144 Hz micro-jitter (`assault_on_grozny` `>6.94 ms` frames **`153 → 26`, -83%**, `>8.33 ms` **`22 → 4`, -82%**; `0` frames >8.33 ms on `muttrah_city_2` and `donbas`). Visual parity verified clean on `jp3_opt_grozny/shot_jp3_opt_grozny_f84614_00.bmp`.


