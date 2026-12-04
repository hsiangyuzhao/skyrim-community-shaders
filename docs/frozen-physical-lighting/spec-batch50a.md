# 50a — redo base + RT fixes (fill lights, particle grid) + physical lighting redo stage 1 (eye + display)

Branch `batch50a` (from `490770416`, 49g), worktree `wt-ui`, local only. kBuild `50a`. Brief: `specs/brief-50a.md`.
File:line below are at the 50a HEAD (`2b4b9b49a`). Labels: **[V]** read / verified in code or by a tool run; **[I]** inference.

**中文摘要**：50a 在 49g 上按方案 A 重建基底（保留 49h–49j 中与光的单位无关的修复，删除全部物理光照代码，并带上 49k/49l/49m），
修了两个光追问题（隐形补光灯造成的人物碎块暗斑；烟/水帘上的 16 像素方块），并开始物理光照重做第 1 步：自动曝光的新"眼睛"
（Eye Model，默认关，关着时着色器字节码与 49g 完全相同）和通用的保色相色调曲线（默认关）。首启重编 Lighting 一次（约 25 分钟）。

## Commits

| Phase | Commit | Item |
|---|---|---|
| 0 | `aff10d873` | 33f68c3cc (49h groups 1-7) |
| 0 | `ed927b9b6` | 05aad5855 minus S1/S2, master relabelled "Lighting Fixes" (§2.1) |
| 0 | `8b7573960`, `268da463a`, `45ab4be43` | 95cbb1b6d, db43af8dc, c144bee48 (clean picks) |
| 0 | `098645c13` | IBL slider order (§2.2, by hand) |
| 0 | `ca8305b60` | 362f0ab3d (clean) |
| 0 | `c5b216fa4` | d8b31a226 KEEP parts 9-2 / 9-3 / 9-4 (§2.3) |
| 0 | `818b50b0d` | 8ea7a3330 (49k VRS) |
| 0 | `eb02af112` | ini Versions + kBuild 50a (§3.3) |
| 0 | `3dac91953`, `68f250ab9`, `b17f566e1` | cc4ff6b1f (49l), 214f68e39, ab33d8f0b (49m) |
| 0 | `636436100` | RayTracing ini 1-3-39 (49m's PointDenoiseCS; f51e55eb8 itself skipped) |
| 1 | `66515c1fa` | (1) Lights Without a Visible Flame: Soft fill lights; 49m Smooth Shadow Edges default off; RayTracing ini 1-3-40 |
| 1 | `55b9d6cf8` | (2) Smooth Shadows on Smoke and Water Sheets |
| 2 | `f37732381` | Eye Model (AE / Local Exposure eye variants), PostProcessing ini 1-3-10 |
| 2 | `2b4b9b49a` | Hue-Preserving Tone Curve |

## Phase 0 — base

Steps 1-11 of `redo-base-classification-2026-11.md` §3.1, Option A. **No divergence from the classification's predictions** [V]:
steps 2, 4-6, 8, 10 picked clean; step 3 / 9 as predicted (step 9 conflicts in UpdateCubemapCS / DynamicCubemaps.{h,cpp} resolved to HEAD,
PhysicalSky.{h,cpp} hand-merged; PhysLightingFlags hand-written as §2.3, `PhysicalSky.cpp:2121-2140`). The 49l pick conflicted only in
`BuildLabel.h` (kept 50a). 49m picked clean.

§3.2 verification [V, `git diff` per file]: Lighting.hlsl, DeferredCompositeCS = 7f7ec64ef; UpdateCubemapCS, DynamicCubemaps.hlsli, IBL.hlsli,
DistantTree, RunGrass = 05aad5855; Water.hlsl, DynamicCubemaps.h = 33f68c3cc; Particle.hlsl, LutGen.cs.hlsl, PhysicalSkyModel.cpp = d8b31a226;
PhysicalSky/Common.hlsli, SkySync.cpp, FeatureBuffer.cpp, LightLimitFix.cpp, LinearLighting.{h,cpp}, State.cpp, FrameTrace.cpp,
PostProcessing.cpp, PostProcessing/* (C++ and shaders), BloodSplatter, ISSAOComposite, ISSnowSSS, IBL.h = 490770416; RayTracing.*, Screenshot.*,
VariableRateShading.*, PointDenoiseCS, PerformanceOverlay.* = 49m; ExponentialHeightFog.cpp = 362f0ab3d minus the hasIBL / PB lines (`:826`).
Only intended extra differences: the five reworded pointer lines ("Lighting Fixes: Sky > Physical Sky > Scene Lighting") and the IBL reorder.
Post-build grep list (`PhysicalBrightness`, `physScene`, `RealSkyRatios`, `PhysicalAmbientActive`, `ApplyPhysicalAmbient`, `kPLFollow`,
`CloudCoverCS`, `PhysMode`, `GameColourFactor`, `GroundBounce`) over src/ package/ features/: empty [V]. Deviations: none. Notes:
`Common/PhysicalLighting.hlsli` lost kDirect / kMoonGrey / kCloudAmbient (bits 0-2 documented as retired); `PhysicalSky.h` PhysLightFlags keeps
bits 0-2 and 11-14 unused, `kPLRainNoColour = 1u << 15`. Sky.hlsl keeps the now-unused PhysicalLighting include (harmless, §2.1).

ini: DynamicCubemaps 2-2-7, PhysicalSky 1-12-7, PostProcessing 1-3-9 → 1-3-10 (phase 2), WaterEffects 1-0-5, EHF 1-6-5, IBL 1-0-3,
LinearLighting 1-0-2, SkySync 1-3-1, RayTracing 1-3-38 → 1-3-39 → 1-3-40. Staged inis = FeatureVersions.h (45 of 45, `tools/iniver50a.ps1`).

What can differ from 49m with Physical Brightness off (R4, not proven line by line): AE / Local Exposure / colour grading / bloom shaders are
49g's (49j rewrote them; PB off was meant to equal the old behaviour); 49i probe forget removed (it was gated on Physical Ambient); 49j PB paths in
Effect / Water / Sky / Particle / LLF / EHF removed (inactive with PB off). User settings: the first save drops `physicalBrightness`, the 49h
stage-2 `physicalLighting.*` keys and the AE `ExposureMode` / `Phys*` keys (§3.4); Lighting Fixes keys and values survive.

## Phase 1 — RT fixes

### (1) Lights Without a Visible Flame: Soft (`66515c1fa`)

Cause: as in `brief-rt-snap-particles-2026-11.md` (verified there; Snap's code unchanged at `PointLights.cpp:1160-1209`, group join `:1397-1410`).

- **Detection (data only)** [V]: census trait `meshlessPlaced` = placed LIGH reference, model "" or marker, not shadow-casting
  (`LightCensus.cpp:1600`), nearest-fixture-mesh scan now run for all of these (`:1601-1605`). Candidate test `fillTest`
  (`PointLights.cpp:736-737`): meshlessPlaced, not native / forced / spot / beam, kind 0, no owner, fixture-like category (`SteadyCategory`:
  Fixture / Standalone / MeshAttached / FixtureShadow, so 46x direct fills (category Fill), windows, player and spell lights never), and no
  fixture mesh within `kOwnMeshTolerance` = 64 units (then it is that mesh's own light; the 46s "flame above the mesh origin" allowance).
  Remaining name element: the mesh scan itself recognises fixture meshes by their model path words (existing 46s scan, `LightCensus.cpp:481-500`).
- **Class change vs the 46s name gate**: counted every frame (`stats.fillLights / fillNewVsName / fillNameOnly`), shown in Point Light
  Shadows > Point Lights > Diagnostics ("Lights without a visible flame (data test) ...") and in the F7 point-selection JSON
  (`flameless*`). Offline estimate from the census dumps (read-only, `Documents\...\CommunityShaders\Perf\`) [I, the capture's category and
  nearest-fixture scan differ from the per-frame classifier]: Solitude 2026-11-21 (683 lights): 11 by the data test vs 11 by name, 1 changes
  each way; Riften 2026-11-20: 0 vs 0. A runtime check is the diagnostics line.
- **Emitter radius** [V] (`PointLights.cpp:1209-1265`): r_e = distance to the nearest visible emitter (the snap's anchorable lights, not
  fills), search radius = snap distance 320 units, last choice kept while within 1.25 x (as the snap); none → 320. Smoothed toward the target
  with time constant 0.5 s of real time (`selectDt`, `:576-578`). Nothing moves; Light Limit Fix untouched.
- **Grouping** [V]: fills merge only with fills (pass 1 `:1327-1328`, `:1343`, pass 2 `:1359`, group memory `fill`), group radius = largest
  member r_e (`joinGroup`). A fill never joins a fixture's group.
- **GPU** [V]: source flags `kSourceEmitter | kSourceFill`, `spot[3]` = r_e clamped to [1, 510] (`:1619-1626`; room-box fills keep
  `spot[0..2]`). Trace: `SourceEmitter` (`TracePointLightsCS.hlsl:199-206`) clamps a fill's disc per pixel to 0.5 x the receiver-light distance
  (every disc point within 26.6 degrees of the centre: a receiver facing the light at N.L >= 0.45 never aims behind its own plane, and a receiver
  closer than r_e does not sample the far side of the disc around itself); used by the main / edge rays and the water trace. Denoiser:
  per-slot radius bytes `PointDenoiseCB.FillEmitter[16]` (C++ `RayTracing.cpp:5996-5999`, static_assert `RayTracing.h`), `SlotEmitter`
  (`PointDenoiseCS.hlsl:323-335`) for both penumbra-width sites; without fills every byte is 0 and both shaders compute exactly the old values.
- **Cap and its visual effect** [I]: r_e ≤ 320 units (the search radius). The denoiser's filter radius is capped at `kPointMaxFilterRadius`
  12 px, so a fill's wide penumbra (hundreds of px by the formula) is a 1-ray soft shadow filtered at 12 px plus the history: broad and soft,
  possibly slightly grainy where the light is weak; the per-pixel disc clamp keeps near receivers' penumbrae consistent with their distance.
- **Combo** (`RayTracing.cpp:9116-9136`): "Lights Without a Visible Flame": Soft (default) / Own / Skip / Snap (old) (stored as selector modes
  3 / 0 / 2 / 1). New key `PointLightsFlameless`; without it a saved 46s `PointLightsMeshless` Snap → Soft once, logged
  ("saved Snap migrated to Soft (50a)", `:2034-2045`). The old key is still written (Soft as Snap) for a rollback to 49m.
- **Deviation**: Skip now uses the data-only test (46s: the name gate); Snap (old) keeps the name gate so it is 49m exactly. Own = 46r.
- **49m switches**: Dark Side Test (Tolerant), Grazing-Angle Offset, Soft Hand-Off, Refresh Changed Character Shapes unchanged. **Smooth Shadow
  Edges (extra rays) default off** (`RayTracing.h:363`; the user's file has no saved value, so it is off for them). The 49m character-patch /
  stair-step rationale for it is superseded: the patches were Snap, the stair-steps the particle grid (2).
- Cost: CPU negligible (one search per fill light over the candidates; the mesh scan once per light at classification) [I]. GPU [I]: the clamp is
  one min per ray; fill slots reach the 12 px filter cap, the denoiser's tap count is unchanged but its wide pass runs in more pixels of a fill's
  slot: ≈ +0.02–0.08 ms with fill lights on screen.

### (2) Smooth Shadows on Smoke and Water Sheets (`55b9d6cf8`)

- Switch `ParticlesSmoothSheets` (default on), RTFogData flag 16 (`ExponentialHeightFog.cpp:768-769`), only with Particles Use RT Shadows.
- `Effect.hlsl:582-702` (`RTFogVis::GatherSmooth`, `SmoothVisibility`), used at `:880-905` / `:916-923` [V]: per fragment the 8 light cells
  around it (texel-centre trilinear, 16 loads), a cell whose slice centre (`VolumetricSliceToDepth(z + 0.5)`) lies behind the opaque surface at
  this pixel is left out; weights renormalised over cells that list the light. Surface sample: the scene depth at this pixel (t17) and the
  denoised per-pixel visibility of the light (t40 / t41, slots 4-5 t46) without Get()'s depth match. Blend `lerp(grid, surface,
  saturate((z_f - z_g) / (z_s - z_g)))`, z_g = deepest contributing slice centre. Grid only without a surface sample; surface only when the
  fragment is within one slice of the surface; neither = not found (as 49b). Off: the 49b nearest-cell code path verbatim (`:896-902`).
- No new permutation define: `RayTracing/PointLightShadows.hlsli` included in the existing `EXP_HEIGHT_FOG` block (`:545`).
- Bindings [V]: t40 / t41 / t46 are bound for the frame's pixel shaders by FinishPointLights (`RayTracing.cpp` `PSSetShaderResources(40 / 46)`)
  and unbound only at frame start / disable / switch-off (UnbindPointLights), so they are bound during the blended effect pass; unbound = zero =
  no match. Register check: Effect declares t3/t4 and t47-t53; no other Effect include uses t40-t46 (smoke: every permutation compiles).
- VRS effects window (49k off): coarse-pixel `SV_Position` stays inside the render target, so `int2(SV_Position)` loads are in bounds [I].
- Cost [I]: +18 loads per lit-effect fragment in the near grid (16 cached 3D loads, 1 depth, 2-3 per-pixel), per light ~32 compares.
  Typical ≈ 0.02–0.05 ms; full-screen dense smoke at 1080p render, overdraw ~5: ≈ 0.2–0.3 ms. Not reduced to the 4-load fallback (estimate at
  the threshold, not above it); listed for the user's F7 check.

Out of scope (record only): Lighting-shader translucent surfaces keep Get()'s 2 % + 4-unit depth switch; Water's 47i trace assumes an upward
normal (`TracePointLightsCS.hlsl` TraceFromWater) — wrong for vertical water-shader sheets.

## Phase 2 — physical lighting redo, stage 1 (eye + display)

Design: `reviews/redo-design-review-2026-11.md` §4 stage 1 with the brief's amendments. All new code sits in `#if defined(EYE_MODE)` /
`HUE_PRESERVE` blocks of the post shaders: **the classic variants compile to the same bytecode as 49g** — 31 of 31 entry/define sets
compared byte for byte against 490770416's post shaders (`tools/classiccmp50a.ps1`, log `tools/classiccmp50a.log`) [V]. So master off (and
hue off) is bit-identical to the base.

### Eye Model (`f37732381`)

- Master `EyeModel` (default off) in Histogram Auto Exposure (`HistogramAutoExposure.cpp:37`). With it on: eye variants of CS_Histogram,
  CS_Average, adapt (`HistogramAutoExposure.cpp` compile list) and Local Exposure's fold setup / fold apply / apply (`LocalExposure.cpp`).
- Metering [V] (`histogram.cs.hlsl:138-223`): histogram −20..+16 log2 (classic −8..+13); darkest 5 % trimmed (fractional in the boundary bin),
  winsorized at the median + 3 EV, log-averaged.
- Adaptation [V] (`:190-205`): log2 domain; deadband (Ignore Small Changes), time constant into bright = 1 / the user's Adaptation Speed, into dark
  = that × Dark Adaptation Slower By, rate limit (Max Exposure Change); snap (state = measured) after a loading screen (while it is up and 3 frames
  after), a game-clock jump > 15 min in one frame (wait / sleep / fast travel), and on switching on (`HistogramAutoExposure.cpp:392-438`), unless
  Keep Adapting After Load (switching on always snaps).
- Key [V] (`histogram.cs.hlsl:208-218`): logD = clamp(L_a, user range) − (1 − Night Darkness) × max(0, range min − L_a). Night Darkness 100 % =
  Classic's divisor (fixed exposure below the range); lower values make up that share of the darkness. No softplus β term: the lift is bounded by
  the slider itself (0 % = fully adapted). L_ref = the user's Adaptation Range minimum (their own switch). Interiors: same rule, no special case.
- Minimum Visibility [V]: soft floor 2^e' = 2^e + MV of the shown level relative to middle grey; on Local Exposure's base when Local Exposure
  runs (`localexposure.cs.hlsl:264-272`, the value via LE's former padding float), else on the global level (`histogram.cs.hlsl:212-217`).
- Mesopic [V] (`exposure.hlsli:104-139`): per pixel L = scene luminance × R_day (stage 1: one constant, kSceneToNits = 25000, clear-noon average
  ≈ 0.15 scene units ≈ 4000 cd/m²), full shift below 0.01 cd/m², none above 3 cd/m², log-linear between; desaturation toward luminance with a cool
  tint of luminance 1. Above 0 it replaces Purkinje; at 0 the user's Purkinje settings apply, keyed on the eye's adapted level as Classic keys
  them on its own. [I] With R constant at R_day the vanilla-unit nights are mostly "photopic": stage 1 mesopic reaches only the darkest pixels.
- Consumers [V]: adaptation buffer 1 → 4 floats ([0] divisor, [1] adapted level, [2] measured, [3] applied lift EV). In eye mode the CB's
  AdaptationRange and `GetExposureParameters` (Neural Rendering's tone curve, `NeuralRendering/Integration.cpp:381-388`, unchanged) return a
  ±60 EV pass-through range, so `0.18 × EC / clamp([0])` is the eye's exposure everywhere (LE fold, NR). `GetUserExposureParameters` keeps the
  user's values for the eye. LE pivot stays 0.18 × compensation (= base; a pivot from the key would change the base look at Night Darkness 100 %).
- AE cbuffer (R5) [V]: eye layout `float3 pad` + 12 eye fields from offset 48 (`common.hlsli`), classic layout keeps `float pad[3]`; C++
  `static_assert(offsetof(EyeLogLo) == 48 && sizeof == 96)` (`HistogramAutoExposure.h`).
- Self-test "Scene Scale Wobble" (Developer, not saved): the histogram reads luma × 2^sin(2πt / 4 s), adaptation instant, the factor divided
  out of the measured level. What it checks [I]: the metering chain (binning, trim, winsor, average) and everything keyed on the eye's level is
  scale-invariant; the exposure itself is applied to the unscaled frame, so any pulsing is a metering / keying error. Passes before the auto
  exposure (none in the user's chain order: AE is first) are not covered.
- Defaults reproduce the base as closely as the design allows: Night Darkness 100 %, Minimum Visibility 0, Mesopic 0, Dark Adaptation ×1, no
  rate limit, no deadband. Remaining differences [I]: the trimmed / winsorized level differs slightly from Classic's plain log mean inside the
  0.9 EV adaptation range (small exposure differences in daylight), adaptation runs in log2 instead of linear luminance, and snaps after loads.
- Cost [I]: the eye average is one thread walking 3 × 255 bins once per frame (≈ 0.01–0.03 ms); adapt / LE eye variants ≈ classic + a few ALU.

### Hue-Preserving Tone Curve (`2b4b9b49a`)

- `colorgrading.cs.hlsl:1088-1118` [V]: `TonemapHuePreserving` wraps the selected `TONEMAP_FUNC` (all three ColorGrading() call sites via
  `TONEMAP_APPLY`). Norm = **max channel** n: the colour is scaled by curve(n) / n, so no channel exceeds curve(n) ≤ the curve's peak (a luminance
  norm would push a saturated colour's largest channel past white and clip it there, shifting hue at the clip). Blend toward the per-channel
  result with weight (curve(n) / peak)^4, peak = the curve's output for 65536 (SDR curves and Native HDR forms alike) — one shape constant.
  Neutral colours unchanged. Display-space tone mappers (RenoDX: ACES, Frostbite, Hermite Spline, PsychoV) return per-channel (their output is
  another colour space); GT7's Native HDR form has its own path (not wrapped). HDR Extend: the wrap replaces the SDR curve; hdrScale still from
  the pre-curve max channel.
- Bake only (HUE_PRESERVE LUT-gen variants, SDR and HDR); switching rebakes (`ColorGrading.cpp:1019-1026`). Default off; off = classic bake
  (bytecode identical). Independent of the Eye Model master (own switch, so it can be A/B'd alone).

## Switches and locations (verified in DrawSettings)

| Switch | F11 path | Default |
|---|---|---|
| Lights Without a Visible Flame | Ray Tracing → Point Light Shadows → Point Lights (tree) → Which Lights → 3rd (after Spell / Effect Lights Cast RT Shadows) | Soft |
| Smooth Shadow Edges (extra rays) | Ray Tracing → Point Light Shadows → Point Lights → Advanced (closed) → after Grazing-Angle Offset | off (was on) |
| Smooth Shadows on Smoke and Water Sheets | Ray Tracing → Fog & Particles → Particles → 2nd (below Particles Use RT Shadows; greyed while it is off) | on |
| Eye Model | Post-Processing → Post Processing → Histogram Auto Exposure row ☰ → "Eye Model (new)" → 1st (right after the page's Enabled box) | off |
| Night Darkness / Minimum Visibility / Mesopic Vision | same section, 2nd / 3rd / 4th | 100 % / 0 / 0 |
| Dark Adaptation Slower By / Max Exposure Change / Ignore Small Changes / Keep Adapting After Load | same section → Eye Adaptation (tree, closed) | ×1 / no limit / off / off |
| Scene Scale Wobble | same section → Developer (tree, closed), not saved | off |
| Hue-Preserving Tone Curve | Post-Processing → Post Processing → Color Grading and Tone Mapping row ☰ → Tonemapping → after the tone mapper's own parameters, before "HDR" | off |
| Lighting Fixes (renamed master) | Sky → Physical Sky → Scene Lighting → 1st | user's value |

New JSON keys: RT `PointLightsFlameless`, `ParticlesSmoothSheets`; AE `EyeModel`, `EyeNightDarkness`, `EyeMinVisibility`, `EyeMesopic`,
`EyeDarkAdaptSlower`, `EyeMaxChangeEVps`, `EyeIgnoreSmallEV`, `EyeKeepAdaptingAfterLoad`; Color Grading `huePreservingCurve`. F7: `lights_without_flame`,
`particles_smooth_sheets`.

## Verification

- Build `cmake --build build/ALL --config Release`: 0 warnings (`tools/build50a-s0..s3.log`, `build50a-final.log`; the trace shader via dxc -WX).
- Targeted smoke (SE, `tools/smoke50a.ps1`, base = the 49m tree): Effect 1296 jobs, 0 failures, warnings identical to 49m (415 × the pre-existing
  ShadowSampling X4000); PointDenoiseCS 13 variants identical warnings to 49m; post (AE / LE / CG incl. every eye variant and the hue bake for all
  19 tone mappers, SDR and HDR) 118 jobs, 0 failures, every eye / hue variant has exactly the warnings of its classic twin.
- Classic post bytecode = 49g: 31 / 31.
- Full smoke after packaging (`tools/smoke50a.ps1 -Mode compile -Tree new`, SE, every logged permutation incl. all Lighting + the compute
  shaders): 3100 compiled, 0 failures; the 3018 jobs shared with the 49m full smoke have identical per-job warning counts; the 82 new jobs
  (eye / hue variants and their classic twins) have the warnings of their classic twins; CloudCoverCS no longer exists (`tools/smoke50a-full.log`).
- Package `D:\community-shader-development\dist-test\cs-aio-batch50a.zip` (273,133,391 bytes, 385 entries; 49m minus CloudCoverCS.hlsl):
  DLL = this build (label 50a, all new strings present, retired PB strings absent, `tools/sanity50a.ps1`); nvngx_dlssnr.dll = the 49m copy
  (E67DEE209320CDAF); unchanged text files keep 49m's bytes (`tools/pack50a.ps1`, log `tools/pack50a.log`); stray .7z in wt-ui\dist deleted.

## Next stages (not in 50a)

- Stage 2 (sky family on one anchor, k_sky): **R2** — 05aad5855's S1 contained a non-unit bug fix dropped with it: CloudMoonLight applies the
  cloud alpha twice (`baseColor.a × baseColor.rgb × light` + blend alpha) and an extra MoonCloudStrength, plus the ground-moon weather visibility
  and the unified −2..3° fade (SkySync). **R3** — night clouds × the near-black weather cloud colour (Sky.hlsl, 49g) remains.
- Stage 3: physical R (ΔK_phys), Weather Brightness Intent, Weather Tint, lamp falloff; window-beam day/night colour
  (`reviews/analysis-window-beam-daycycle-2026-11.md`) goes to stage 3's tint; the interior question (Q4) is decided there.
- Stage 4: absolute vanilla paths (rain, water body, vanilla sky, stars; vanilla fog in Lighting last).
- Open questions Q1–Q9 (design review §5) stay open; stage 1 used: Q1 100 % = 49g darkness; Q3 Minimum Visibility may lift the night sky (no sky
  exclusion); Q4 interiors follow the same rule; Q5 imagespace cinematic brightness left on (user's Cinematic Blend); Q8 Local Exposure stays the
  user's switch; Q9 hue preservation default off. Q2, Q6, Q7 not touched.
- Out of scope, untouched: SSRT specular; Lighting-shader translucent RT depth switch; Water 47i upward-normal assumption; COD Bloom input clamp
  (R6, only needed once a scene unit puts emitters far above white).
