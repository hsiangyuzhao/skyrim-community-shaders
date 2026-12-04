# spec-batch52a — unified physical units, package A: light meter + plumbing at identity

Base: batch50f (`b2d1caef9`; rebased 2026-11-22 — originally built on batch50e `be4097675`, kept as branch `batch52a-on50e`, its zip in
`dist-test/withdrawn/cs-aio-batch52a-on50e.zip`; see §10). Branch `batch52a` in wt-ui. User contract: `specs/brief-52a.zh.md`; technical brief `specs/brief-52a.md`;
reference audit `reviews/audit-unified-units-X-2026-11.en.md` (row numbers #1–#70 below are the audit's). `kBuild` = 52a.
Labels: **[V]** verified offline (file:line at 52a, a compile, a listing), **[I]** inferred (needs the in-game self-tests).

Scope = audit stages 0 + 1. No value changes, no RT changes (one RT CPU line keeps its 50e meaning, §6). Master default **off**.

## 1. The feature and the API

New CORE feature **Physical Lighting** (`src/Features/PhysicalLighting.{h,cpp}`, `features/Physical Lighting/` with `CORE`,
`Shaders/Features/PhysicalLighting.ini` 1-0-0, `Shaders/PhysicalLighting/MeterCS.hlsl`), category **Sky**, its own menu entry (sorts before
Physical Sky). JSON: `"Physical Lighting": { "Enabled": false }` — only the master is saved; the self-tests and the meter are not.

- `PhysicalLighting::Scale(Class)` is the single entry point: f(class) = cal(class) × S, cal = 1 for every class in 52a, S = P × wobble;
  the Class Wobble multiplies the selected class by 2^sin(2πt/4 s) on top. Inactive → returns exactly `1.0f`. Every call marks the
  registry (class → last frame, last factor).
- Precision headroom only: SunDisc, MoonDisc, Emissive, Glow, FireMagic, EffectSelfLit are capped at 2^14 / 64 = 256 (never acts with
  P ≤ 2^8 except at the extreme with the wobble) [V code].
- Per frame: `BeginFrame()` at the top of `State::Reset` (Present, between frames) computes `active`, P, S, 1/S, the wobble factors.
  `active` = master && prerequisites && !menu && loaded. Prerequisites: Linear Lighting on, Post Processing loaded and not bypassed,
  Histogram Auto Exposure enabled, Disable Vanilla Tonemapping on (the last one added: with the game's own tone mapping the HDR
  buffer is read absolutely). The switch is greyed with the reason; no user setting is ever changed.
- Menus: Inventory, Magic, Container, Barter, Gift, Map, Crafting, Book, Lockpicking, RaceSex, Main, Loading menus, and any pausing
  menu (`UI::GameIsPaused`) → the whole frame runs at S = 1 (every carrier, the eye, the meter skipped). P keeps its value and is
  re-snapped to the eye on leaving.

### Classes (dropdown order)
Sun, Moon, Interior Directional, Ambient, Sky, Night Sky Glow, Sun Disc, Moon Discs, Stars, Lamps, Lamps (Linear Flag), Window Light,
Emissive, Glow Maps, Fire and Magic, Effects (Self-Lit), Rain/Snow/Unlit Smoke, Fog, Water Body, Character Light, Snow Rim Light,
Snow Sparkles. Sun vs Moon = Sky Sync's dominant caster (new read-only accessor `SkySync::DominantCaster()`).

## 2. Pre-exposure P

- Readback ring (3 staging buffers, 16 B) of the AE adaptation buffer, copied at `BeginFrame` (after the frame's AE ran), read 2 frames
  later with `MAP_FLAG_DO_NOT_WAIT` [V code]. Only while the master or the meter is on.
- Applied exposure E = 0.18 × comp / divisor (Classic: divisor = clamp(adapted, range); Eye Model: buffer[0] is the divisor).
  **Reference** E_ref = 0.18 / 0.125 (Classic's 0 EV point: adapted luminance 0.125, compensation 0 EV) → P_target = 0.125 × comp / divisor.
  P = 1 is today's buffer scale at that reference exposure. With the user's Eye Model range −0.5 … +0.4 EV, P ≈ 0.76 … 1.41 [I].
- log2 P moves toward log2 P_target with τ = 0.5 s, at most 1 EV/s; clamped to ±8 EV; snaps on a loading screen, a game-clock jump
  > 15 min and when the master comes on.
- The AE meters `buffer × (1/S)` and exposes `buffer × (1/S)` with the same frame's S (`AutoExposureCB.SceneScaleInv`, C++ offset 36 =
  HLSL offset 36 in both the Classic and the EYE_MODE layout; `static_assert` on the offset and the 96-byte size) [V]. A stale P
  therefore never changes the image; it only moves the buffer's working range.

## 3. Carriers (C++)

| Audit row | Carrier | Where |
|---|---|---|
| 1, 3–8, 11 | engine directional light diffuse × f^(1/γ_light) (γ = 1 when Physical Sky's override makes it linear); class Sun / Moon / Interior Directional | `PhysicalLighting::ApplyEngineLights`, top of `State::UpdateSharedData` |
| 14, 15 | engine DALC transform (rotate + translate) × f^(1/γ_ambient) (Color::Ambient raises it to γ_ambient); class Ambient | same |
| 2 | imagespace sunlightScale passes through unchanged (it multiplies an already scaled light) | — |
| 12 | `physSkyCloudData` Sun (Sun) / Masser, Secunda (Moon) | `PatchFeatureData` |
| 20 | unlit smoke: the effect's self-lit share x EffectUnlitScale (Precipitation); `ComputeUnlitSceneScale` now reads the engine's own DALC | Effect.hlsl / LinearLighting.cpp |
| 21 | IBL effect normalisation × 1/S in the shader (its floor `MinEffectMult` stays absolute), raw DALC term gamma-corrected | Effect.hlsl |
| 23, 25, 26 | `linearLightingSettings.pointLightMult` × f(Lamps) | `PatchFeatureData` |
| 24 | Linear-flag lights: fade × f(LampsISL) at the LLF upload, after the cull | `LightLimitFix.cpp` (strict + clustered) |
| 27 | window lights: fade × f(Window)/f(Lamps) (linear-flag: × f(Window)) | same |
| 29, 31 | `emitColorMult` × f(Emissive), `glowmapMult` × f(Glow) | `PatchFeatureData` |
| 30 | window glass: emissive colour × (f(Window)/f(Emissive))^(1/γ_emit) (a scratch colour for that one draw; 1 = untouched) | `WindowLight::SetupGlass` |
| 32 | fire/magic via the shader scalar EffectFireScale (works with Effects Follow Scene Light on or off; `EffectFireMagicMult` untouched) | Effect.hlsl |
| 40 | `physSkyData` sunlightColor, masserColor, secundaColor × f(Sky) (LUT in-scatter, AP) | `PatchFeatureData` |
| 41 | `physSkyNightData` BaseUpper/Horizon/Lower × f(NightGlow) | same |
| 43 | `physSkyMoonData` disc scales × f(MoonDisc) after Physical Sky's clamp | same |
| 53 | `horizonFixData.FogSkyLight` × f(Fog) | same |
| 54 | volumetric fog "Match Weather Fog Brightness" colours × f(Fog) | `ExponentialHeightFog.cpp` |
| 55 | UpdateCubemapCS `HistoryScale` = S_now / S at that capture's previous update | `DynamicCubemaps.cpp` |
| 69 | DLSS `preExposure` = S; RR `DLSSDOptions::preExposure` = S (field exists: `sl_dlss_d.h:72`); FSR `preExposure` = S | Streamline.cpp, FidelityFX.cpp |
| 70 | Neural Rendering tone curve: exposure compensation × 1/S (its adaptation input is S-free; its frame is pre-exposed) | NeuralRendering/Integration.cpp |

All FeatureData writes happen in one place, `PhysicalLighting::PatchFeatureData`, right after `GetFeatureBufferData` in
`State::UpdateSharedData` — the settings structs and every CPU reader keep the unscaled values. Offsets come from
`GetFeatureDataUnitOffsets()` (FeatureBuffer.cpp), pinned with `static_assert`s and checked against fxc's reflection listing of the
FeatureData cbuffer (ISSAOComposite /Fc): sunlightColor 1184, masserColor 1216, secundaColor 1248, enabled 1260, _pad5 1324,
Night bases 1744/1760/1776, disc scales 1712/1716, cloud colours 1792/1808/1824, FogSkyLight 1932, pointLightMult 860, emitColorMult 864,
glowmapMult 868, iblSettings.pad 748, postProcessingSettings.pad0 900, cloudShadowsSettings.pad0 532, lodBlendingSettings.pad0 580,
terrainVariationSettings.pad0 680, volumetricLightingSettings.pad0 1496, volumetricShadowsSettings.pad0 1592 — all equal [V].

Engine values: the engine's own transform / colour is kept; ours is written only while the factor ≠ 1; "ours still there" is detected by
an exact compare (the engine rewriting it = a new engine value); the engine's is put back as soon as the factor is 1 again. With the
master off from the start nothing is ever written [V code]. CPU readers that must stay unscaled: `ComputeUnlitSceneScale` and Ray Tracing's
point-light sun gate (`RayTracing.cpp`, `EngineDirLightDiffuse`) [V]; Light Census' `sunLight` dump shows the scaled colour (diagnostic).

## 4. Shader scalars

FeatureData pads (each proven unread: `git grep` over every .hlsl/.hlsli for `.pad*`/`._pad*` reads shows only physSkyNightData.pad0–2,
physSkyMoonData.pad0, dynamicSnowSettings.pad0, volumetricFogSettings.pad0, InverseSquareLighting's light.pad1 [V]). Written every
upload (1.0f off, also when the feature is not loaded). No SharedData.hlsli / Color.hlsli edit, no struct layout change.

| Scalar | Field | Read by | Class |
|---|---|---|---|
| character light (#18) | physSkyData._pad5 | Lighting.hlsl (`charLightMul * charLightColor * _pad5`) | CharacterLight |
| snow rim (#19) | iblSettings.pad | Lighting.hlsl `GetSnowSpecularColor` | SnowRim |
| fog (#50–52) | asfloat(postProcessingSettings.pad0.x) | Lighting (forward), ISSAOComposite, Water ×3 | Fog |
| lens-flare output (#63) | asfloat(postProcessingSettings.pad0.y) = S^(1/1.6) with LL (the composite applies GammaToLinear = pow 1.6), else S | ISIBLensFlare | frame S |
| vanilla dome (#47) | cloudShadowsSettings.pad0.x | Sky (DITHER) | Sky |
| stars (#45) | cloudShadowsSettings.pad0.y | Sky (HORIZFADE) | Stars |
| sun quad + glare (#46) | cloudShadowsSettings.pad0.z | Sky (IsSun / IsSunGlare) | SunDisc |
| moon disc without Physical Sky | lodBlendingSettings.pad0.x (1 when Physical Sky's disc scale carries the class) | Sky (IsMoon) | MoonDisc |
| clouds' own colour, yyy, other sky objects (#48) | lodBlendingSettings.pad0.y | Sky | Sky |
| water glint source (#9) | lodBlendingSettings.pad0.z (1 = SharedData::DirLightColor, 0 = SunColor) | Water `GetSunColor` | Sun / Moon |
| water body (#56) | terrainVariationSettings.pad0.x | Water ×3 | Water |
| water fallback reflection (#58) | terrainVariationSettings.pad0.y | Water | Sky |
| precipitation (#36) | volumetricLightingSettings.pad0.x | Particle | Precipitation |
| snow sparkles (#51) | volumetricLightingSettings.pad0.y | ISSAOComposite | SnowSparkle |
| frame S / 1/S (#62, #63) | asfloat(volumetricShadowsSettings.pad0.x / .y) | ISSnowSSS (dark colour × S, luminance weight × 1/S), ISIBLensFlare (source × 1/S) | frame S |

Lighting.hlsl: exactly the three scalars above; no new `#if`, no struct change [V diff]. Fog and character light touch nearly every
permutation → full Lighting recompile on first start (~25 min).

Sky.hlsl: `SkyUnits::DrawScale()` picks the draw's class from the defines (MOONMASK/OCCLUSION → 1, DITHER, HORIZFADE, CLOUDS) or the
IsSun / IsSunGlare / IsMoon flags; yyy and texture × vertex colour × it; relit clouds: the relight keeps `cloudOriginalMix` of the texture
colour (all of it where alpha ≤ 0), so that share gets `× (k − 1)` added after the relight, the relit light share is already scaled.

EffectSceneCB (b7, CS-owned) grew 32 → 48 bytes: EffectSelfLitScale, EffectFireScale, EffectUnlitScale (old EffectScenePad), +
EffectDLightScale, EffectFogScale, EffectNormDivScale (1/S), EffectAmbientRawScale; read only when `EffectSceneFlags & 8` (else 1, so an
unbound/zero buffer cannot black out effects); C++ `static_assert` size 48 and offsets 20/32 [V]. Self-lit share: `lerp(base × k_cat,
light × base, influence)` with k by category (fire/magic, unlit smoke, others; multiplicative blends 1). DLightColor (#13) × k(Ambient).
Raw DALC readers (EffectShadows ambient without Small Fixes, IBL normalisation) × S^(1−1/γ). #34 (post-fog multipliers) is a unit-free
multiplier of already scaled terms at identity — unchanged.

UpdateCubemapCS: visible texels lerp from `history × HistoryScale`; unseen texels get `Raw × HistoryScale` written back (only when ≠ 1).

## 5. Light meter (stage 0)

`MeterCS` (one 3×3 group) after the deferred composite (`Deferred::DeferredPasses`, after the composite's unbind), only while the meter
is on, in the world and not in an excluded menu: 3×3 average of the composite's main, albedo, masks, direct specular; centre normal (world),
depth, camera-relative position, the engine shadow mask (sun visibility). Readback ring of 3, newest finished slot, no wait.

- R0 = 25000 cd/m² per buffer unit at S = 1 (provisional; the 50a eye's `kSceneToNits`: a clear-noon average scene ~0.15 units ≈ 4000 cd/m²).
  LL convention (audit A4): a vanilla diffuse surface shows L = albedo × E_light × VDM; a real Lambertian one L = albedo × E_lux / π,
  so E_lux = π × VDM × E_light × R0 / S for direct light, π × A × R0 / S for ambient (applied without VDM), and the measured
  E = π × lum(lit − direct specular) / max(lum(albedo), 0.04) × R0 / S. Raw buffer values are logged too (recalibration needs no new capture).
- Split: directional = engine colour (unscaled; LL conversion as Lighting) × N·L × shadow mask, before Physical Sky's transmittance
  (applied in the shader — at low sun the split overestimates and the residual shows it [I]); ambient = Masks.z / albedo (DALC×amount +
  IBL after skylighting); DALC alone at the normal from the engine's transform; IBL and rest = ambient − DALC; lamps = the scene's active
  lights through `LightLimitFix::FillLightData` (ISL included) with Lighting's attenuation (ISL GetAttenuation incl. the 50c falloff
  blend, or 1 − (d/r)²), × N·L, unshadowed; emissive = L − albedo × E_split / π; residual = measured − split, flagged > 10 %.
- EV100 reflected = log2(L·100/12.5), incident = log2(E/2.5); the eye's adapted / target / divisor levels in cd/m² (Classic stores no target).
- Capture Reading keeps the last 32; F12 JSON key `physical_lighting` (master, S, P, P target, registry, current + captured readings with
  location, cell, weather form ID, game time, sun/Masser/Secunda elevation, Masser lit fraction); the F7 trace header's rendering line gets
  `| (52a) physical lighting …; meter …`. No new hotkey.

## 6. Deviations from the brief

1. #32 fire/magic is carried by a shader scalar (EffectFireScale), not `EffectFireMagicMult` — the latter only applies with Effects Follow
   Scene Light on; the scalar works either way.
2. #21: not "EffectNormalization = 0 while on" (that changes the look at identity) but × 1/S on the normalisation with the absolute floor kept.
3. #34 needs no scalar at identity (unit-free multiplier of scaled terms); revisit in package B when values change.
4. Menus excluded by S = 1 for the whole frame (not via the out-of-world buffer: `inWorld = false` uploads also serve the reflection and
   shadow prepasses, so that buffer cannot carry the exclusion).
5. Extra prerequisite: Disable Vanilla Tonemapping on.
6. Ray Tracing: one CPU line (the point lights' sun gate) reads the engine's unscaled sun colour so the gate keeps its 50e meaning — no
   shader, root signature or behaviour change.
7. Precision cap constant L_peak = 64 assumed for all emitter-like classes (no per-class measurement yet).

## 7. Known gaps (the wobble will show them) [I]

- Effects drawn in the reflection pass read last frame's EffectSceneCB (LinearLighting::Prepass runs after the cubemap pass): 1-frame lag.
- Dynamic cubemap: capture / inference / irradiance run round-robin; the filtered textures lag up to a few frames → faint trails in
  reflections and IBL under the wobble. The engine's reflection cubemap may skip faces per frame (batch 39) → same.
- Gamma-space engine light read raw: EHF directional in-scatter and VL with Linearize Color off see f^(1/γ) instead of f when the
  directional light is not linear (interiors / worlds without Physical Sky); IBL fog with FogAmount > 0 and Preserve Fog Luminance off
  reads the raw DALC; EHF with dynamic cubemaps and Far Fog off uses the fog colour as a tint (S²).
- Multiplicative-blend effects with lighting influence > 0: the lit share carries S.
- Membrane effects pulse with the "Rain, Snow, Unlit Smoke" class under Class Wobble (their category is unlit smoke); correct under S.
- Absolute clamps / epsilons in shaders (e.g. cloud moon light min 16, cubemap normalisation max 0.001) act at a slightly different
  relative level under S; with P ≈ 0.76–1.41 invisible.
- A static (asset) water cubemap, if a water type uses one, is not scaled.
- Engine timing: the light / DALC rewrite happens at the frame's first UpdateSharedData; anything the engine draws with them earlier
  would miss S (none known).

## 8. Off-path verification (master off = 50e)

- C++ by construction [V code]: `Scale()` returns 1.0f when inactive; `ApplyEngineLights` writes only when k ≠ 1 (never with the master
  off from the start; with the master turned off it restores the engine's values once); `PatchFeatureData` touches no light value when
  inactive and writes 1.0f into the 16 pad slots; all other carriers multiply by values that are exactly 1.0f (`LightFadeScale`,
  `GlassColorScale` (pointer swap unchanged), `CubemapHistoryScale` = 1/1, preExposure 1, NR × 1, AE SceneScaleInv 1, EffectSceneCB 1).
- Shaders: see §9 "-One" listing comparison.
- Remaining: fxc may schedule `x × 1.0` / `mad` differently, so the GPU result can differ in the last bit where a scalar was inserted.

## 9. Verification results

- Build: `cmake --build build/ALL --config Release`, 0 compiler / linker warnings (first attempt had two C4458 shadowing warnings in the
  new file → fixed before commit) [V]. Staged ini Versions = FeatureVersions.h, 46 / 46 (`tools/iniver52a.ps1`) [V].
- Smoke (`tools/smoke52a.ps1`, fxc as the game: real logged macro sets, SE only, install layout, base = 50d's packaged Shaders = 50e's for
  every touched file — content-checked against `be4097675`) [V]:
  - 1630 / 1630 compile: Lighting PS 493, Effect PS 781 (re-run 781 / 781 after the normalisation fix `75028c36f`), Water PS 303, Sky PS 17,
    Particle PS 6, ISSAOComposite ×6, ISSnowSSS ×2, ISIBLensFlare, UpdateCubemapCS ×3, AE histogram / average / adapt (Classic + Eye),
    Local Exposure (all entries, fold, eye), MeterCS. 0 failures.
  - Warnings: Lighting per permutation identical to 50c's run (493 / 493); Water 258 and Effect 415 warned jobs as in 50c, same messages;
    AE X3203 as 50d. 0 new warnings.
  - VS: 872 / 872 logged vertex permutations of Lighting / Effect / Water / Sky / Particle preprocess identically to 50e (#line dropped)
    (`tools/vspre52a.ps1`) → unchanged blobs, so the PS-only compile covers every changed permutation.
- Master-off identity of the shaders (`smoke52a.ps1 -One -Listing`: every scalar replaced by its master-off literal 1.0 / flag 0, vs 50e,
  instruction listings with comments dropped): 151 / 152 identical (123 also byte-identical .cso; the rest differ only in the
  reflection header: the new cbuffer fields). The one exception, Effect PS #27, differs in fxc's register / component allocation and
  instruction order (same operations by inspection of the first divergence; fxc chooses a different schedule) [I for that one].
- FeatureData offsets: fxc reflection listing = C++ offsets for all 16 pad slots and every patched light field (§3) [V].
- Static audit `tools/xaudit.ps1` (+ `tools/xaudit-allow.txt`): 102 hits, 65 covered (scalar or invariant with a reason), 37 declarations /
  comments skipped, 0 missing, 0 stale entries [V].
- Offline wobble math [V order PostProcessing.h FeaturePipelineIndex: AutoExposure 0 < LocalExposure 1 < CODBloom 4 < LensFlare 5, chain
  built in pipeline order in PostProcessing::PreProcess]: buffer = S·x → histogram on lum(S·x)·(1/S) = lum(x) (adaptation unchanged) →
  exposed (S·x)·(1/S)·E = x·E (adapt pass or Local Exposure's fold) → Local Exposure, bloom, lens flare, grading on x·E: invariant up to the
  rounding of one multiply. DLSS / RR / FSR get preExposure = S (their history in S-free units) [I: NVIDIA / AMD semantics].
- Package (`tools/pack52a.ps1`, log `tools/pack52a.log`): `dist-test/cs-aio-batch52a.zip` 273,575,511 bytes, 388 entries; vs 50e: 19 shader /
  ini files changed or new (exactly the intended list), DLL + PDB; 25 text files given 50e's bytes back, 6 changed files given 50e's
  line-end style (Lighting.hlsl LF as in 50e); nvngx_dlssnr.dll = 50e's (E67DEE209320CDAF); stray `.7z` in wt-ui\dist deleted.
- Commits (local, `batch52a`): `70305f7a1` feat(52a): physical lighting package A, meter and plumbing; `75028c36f` fix(52a): effect IBL
  normalisation folds exactly at 1.
- (The package line above is the withdrawn on-50e build; the current package is in §10. "50e" in §8 = the shader / off-path baseline,
  still valid: no shader 52a touches changed between 50e and 50f.)

## 10. Rebase onto 50f

- `batch52a` = `batch50f` (`b2d1caef9`) + cherry-picks `75e56713a` (of `70305f7a1`) and `e400d5cf6` (of `75028c36f`). One conflict:
  `src/BuildLabel.h` (50f vs 52a) → `kBuild = "52a"`. `RayTracing.cpp` and `FrameTrace.cpp` (both touched by 50f and 52a) merged
  without conflict; `git range-diff` shows both patches identical to the originals except that BuildLabel context line [V]. The 52a hunks
  there (sun-gate colour, F7 header suffix) are independent of 50f's changes.
- RayTracing ini stays 1-3-43 (= 50f): 52a changes no Ray Tracing shader, so no bump (a bump would only force a needless RT recompile).
  Staged ini versions = FeatureVersions.h, 46 features [V].
- Shaders: the package/ + features/ tree equals the on-50e 52a tree except the three 50f RT files, which equal 50f's (git diff); the RT
  denoisers include only `RayTracing/Common.hlsli` (unchanged by 52a) → nothing new to smoke; Lighting.hlsl identical to the smoked 52a
  content [V].
- Build (`tools/b52a.bat rebase configure`, logs `tools/config52a-rebase.log`, `tools/build52a-rebase.log`): 0 compiler / linker
  warnings [V]. `tools/xaudit.ps1`: 102 hits, 65 covered, 37 skipped, 0 missing, 0 stale [V].
- Package (`tools/pack52a-r.ps1`, log `tools/pack52a-r.log`): `dist-test/cs-aio-batch52a.zip` 273,726,031 bytes, 388 entries, reference =
  the 50f zip; vs 50f: the same 19 shader / ini files + DLL / PDB as the on-50e package had vs 50e; vs the withdrawn on-50e 52a zip:
  exactly DLL, PDB, RayTracing.ini, PointDenoiseCS.hlsl, PointDenoiseV2CS.hlsl differ (all three text files byte-identical to 50f's
  package; Lighting.hlsl byte-identical to the on-50e package, LF); nvngx_dlssnr.dll E67DEE209320CDAF; DLL label "52a" [V].

## 11. § 52b re-base (52a onto 50r)

Brief `specs/brief-52b.md`. Branch `batch52b` (wt-dlssnr; built in wt-ui detached at the same commit) = `batch50r` (`fc65ac65a`, tag
baseline-50r) + `d2d729632` chore(52b): remove the stray empty `src/Features/RayTracing/Shaders/TraceAOCS.hlsl.new` (added by 50q
`1dfba9e3b`; no CMake / source reference, not in the 50r zip) + `e9c04f63e` (cherry-pick of `75e56713a`) + `b0fd064e4` (of `e400d5cf6`).
kBuild = 52b (the cherry-picked commit message still says 52a). The earlier on-50g attempt is kept as branch `batch52b-on50g`, its zip / GUIDE
in `dist-test/withdrawn/*-on50g.*`. Content of every 52a file is unchanged; §1–§8 stay the contract.

**Conflicts.** One text conflict, `src/BuildLabel.h` (50r vs 52a) → `kBuild = "52b"`. `RayTracing.cpp`, `FrameTrace.cpp`, `Lighting.hlsl`
merged without conflict; `git range-diff b2d1caef9..e400d5cf6 d2d729632..b0fd064e4`: patch 2 identical, patch 1 identical except the
BuildLabel line [V]. Lighting.hlsl vs 50r = exactly 52a's three scalar lines (snow rim, character light, forward fog); 50p's SSPLS ranking
hunks untouched; no new `#if`, no SharedData / struct change [V diff]. FeatureData layout unchanged 50f → 50r (no settings struct in it
changed; the SSPLS header change is comments + one accessor); no 50r .hlsl / .hlsli / .cpp / .h reads or writes any of the 16 pad slots
(`git grep` at fc65ac65a empty) [V]. fxc reflection of FeatureData (ISSAOComposite APPLY_FOG, 50r tree) = §3's offsets for all 21 listed
fields [V]. Ini bumps = 52a's (PostProcessing 1-3-11, DynamicCubemaps 2-2-8, LinearLighting 1-0-3, PhysicalSky 1-12-9, PhysicalLighting
1-0-0; 50r still had the 50f values). RayTracing ini stays 50r's: no RT shader / root signature change → no serialize check needed.

**The RT CPU line (§6.6) against 50r.** Still the only CPU read of the engine sun light in Ray Tracing (`RayTracing.cpp` RunFrame, sun gate,
`EngineDirLightDiffuse`) [V grep]. Its GPU partner `C.Sun.w` (TracePointLightsCS: threshold, sticky threshold, 50n per-pixel sum test) is
compared with point-light records RT builds itself via `LightLimitFix::FillLightData` (`PointLights.cpp` `ReadLightUnsafe`), which do not
contain 52a's fade factor (applied only afterwards in LLF's strict / clustered upload) [V]. Both sides S-free → the gate keeps its 50e meaning;
the same holds for 50n Steady Light Selection, the remainder ray's p = C / ΣC and 50o's merged-group emitter radius [V code].

**Light paths added 50g–50r (carrier re-check).** None adds light; all are visibility terms = unit-free ratios, not scaled [V code]:
- 50g/50i/50k/50l point-light denoising (PointDenoiseV2 + Fix / Stab, SigmaPrep, SIGMA inputs, beam no-soft-cut flag): visibility.
- 50n/50o remainder ray (PointRemainderCS, Lighting t44 via `RTPointShadows::Get`, tag bit 15), selection redesign, merge without history /
  area emitters: visibility and selection from S-free records.
- 50m/50q RTAO checkerboard resolve and traced-grid noise (RTAOResolveCS, TraceAOCS): AO ratio. 50p RTAO capture pack: diagnostic.
- 50p characters keep RT shadows while rebuilding: TLAS scheduling.
- 50p SSPLS "only where RT has no answer" (R1–R3; Lighting ranking + SSPLS.hlsli `RtSkips`): shadow choice. The ranking (`LightScore`,
  `BudgetWeight`, the skipped-strongest reference) is relative between lights → invariant under a uniform S; under Class Wobble the
  order can change (diagnostic only); absolute epsilons as §7 [I].
- 50j VRS off under RR: no light.
- No new RT shader reads a light colour (grep of the new files) [V]; ReflectShadeCS (reads DirLightColor) is unchanged since before 50f and
  RT reflections stay frozen / forced off.
`tools/xaudit.ps1 -Tree wt-dlssnr`: 102 hits, 65 covered, 37 skipped, 0 missing, 0 stale (`tools/xaudit52b.log`) [V].

**Verification.**
- Build (`tools/b52b.bat r1 configure`, `tools/config52b-r1.log`, `tools/build52b-r1.log`): full rebuild, 0 compiler / linker warnings [V].
  Staged ini Versions = FeatureVersions.h, 46 / 46 (`tools/iniver52a.ps1`) [V].
- Smoke (`tools/smoke52b.ps1`, base = the Shaders of the 50r zip, new = base + the 52b changed files; SE, logged macro sets, install layout;
  same 1630-job set as §9): 1630 / 1630 compile, 0 failures, 1150 s (`tools/smoke52b.log`) [V]. Warned jobs: 750 (Lighting 73, Water 258,
  Effect 415, AE 4) — each re-compiled on the 50r base tree (865-job base run incl. the identity sample, 447 s): warning set identical
  per tag for 750 / 750, 0 new warnings (`tools/warncmp52b.ps1`, `tools/warncmp52b.log`) [V].
- VS: 872 / 872 logged vertex permutations of Lighting / Effect / Water / Sky / Particle preprocess identically to 50r (#line dropped)
  (`tools/vspre52b.ps1`, `tools/vspre52b.log`) [V].
- Master-off identity (`smoke52b.ps1 -One -Listing -Keep` vs `-Tree base -Listing -Keep` over the §9 sample: Lighting p0000–0029, Effect
  p0000–0039, Water p0000–0029, Sky ×17, Particle ×6, IS* ×9, UpdateCubemap ×3, AE ×6, LE ×11; `tools/onecmp52b.ps1`): 151 / 152 listings
  identical (123 also byte-identical .cso), the same as on 50e. The exception is again Effect PS #27: fxc allocates registers / orders
  differently (5794 vs 5800 slots; 9 fewer mul, 2 more add, one ieq / max / mov difference) — both listings are identical to the 52a run's
  (Effect.hlsl and the base Effect are byte-identical to 52a's), so nothing new from the re-base; [I] for that permutation as in §9. Lighting
  p0000–0029 (50p ranking included) identical [V].
- Offline wobble order unchanged (PostProcessing untouched 50f → 50r) [V].
- Package (`tools/i52b.bat`, `tools/pack52b-r.ps1`, `tools/pack52b-r.log`; aio-stage deleted before the install):
  `dist-test/cs-aio-batch52b.zip` 274,682,391 bytes, 393 entries. vs 50r: exactly the 19 intended shader / ini files (2 new) + DLL / PDB,
  nothing missing [V]. vs the 52a zip: exactly the 50f → 50r RT / SSPLS files, Lighting.hlsl, DLL / PDB (`tools/cmp52b-52a.ps1`,
  `tools/cmp52b-52a.log`) — every other 52a shader byte-identical to what §9 smoked [V]. Lighting.hlsl / Water.hlsl LF as 50r;
  nvngx_dlssnr.dll = 50r's (E67DEE209320CDAF); DLL label "52b"; stray `.7z` in wt-ui\dist deleted [V].

## 12. § 52c (52b + upstream #3196 + #3233)

Brief `specs/brief-52c.md`. Branch `batch52c` (wt-dlssnr; built in wt-ui detached at the same commit) = `batch52b` (`b0fd064e4`) +
`8f6a9b3e1` perf(52c): compile Lighting PS without fxc opt (#3196) + `8e88eef6d` fix(52c): guard collision scenegraph walks (#3233).
kBuild = 52c. C++ only: no .hlsl / .hlsli / .ini change, no SharedData change, no D3D12 / RT / root-signature change; §1–§11 unchanged.
52b's zip and GUIDE moved to `dist-test/withdrawn/` (never installed).

**Ported.**
- #3196 (`d8885e36`, official dev): `src/Utils/ShaderCompileFlags.h` verbatim (`SkipsOptimization(lightingPixel, debug, partialPrecision,
  avoidFlowControl)`), applied in our `GetCompileFlags` (ShaderCache.cpp:1499, now `(useDiskCache, class, type)`): Pixel && Lighting &&
  !Developer Mode && no PARTIAL_PRECISION && no AVOID_FLOW_CONTROL (we never set the last two; kept for parity) → `flags & ~O3 | SKIP_OPTIMIZATION`,
  before the release disk-cache `SKIP_VALIDATION`. Upstream's `ENABLE_STRICTNESS` is not ours and was not added (it would re-key everything).
  Lighting VS, Effect, Water, Sky, every other type and every compute shader (Utils/D3D CompileShader untouched) keep /O3 [V diff].
- Runtime switch (ours): `State::lightingPSSkipOptimization` (atomic, default true); menu F11 → General → Shaders tab → 4th checkbox
  "Compile Lighting Pixel Shaders Without Optimization" (after Use Custom Shaders / Enable Disk Cache / Enable Async; SettingsTabRenderer.cpp:104).
  JSON `General."Compile Lighting PS Without Optimization"`, read only when present and boolean (old settings → default on) [V code].
  `State::SetLightingPSSkipOptimization` (State.cpp:604): on a change, `ShaderCache::Clear(Lighting)` (the call LLF's visualisation switch
  already uses at runtime). Load uses the setter too, so a settings reload / A/B test config that differs flips it the same way.
- Per-shader fallback (ours, ShaderCache.cpp ~2180–2209): if the owning compile fails and the flags carry SKIP_OPTIMIZATION, the same
  source / snapshot is compiled once more with `flags & ~SKIP_OPTIMIZATION | O3` and one warning is logged: `<class> shader <type>::<descriptor>
  failed to compile without optimization, compiled|also failed with /O3: <first error line>`. The fallback blob is stripped, published on the
  dedupe ticket, put in the content store and written to the disk path under the /Od-flag keys: it is the deterministic result of these
  inputs under the rule, so the next start loads it instead of failing again. Dedupe waiters receive the owner's (fallback) blob.
- #3233 (`24f9dce5`): `Util::TraverseCollision` (ActorUtils.cpp) verbatim: `NiPointer` on the root and on each child, iterate
  `[0, capacity)` like CommonLib's `TraverseScenegraphCollision`, break when the child array has a capacity but no storage. Callers switched
  (all three; `git grep TraverseScenegraphCollision src` now empty): GrassCollision.cpp:74, `Util::GetRagdollCenter` (ActorUtils.h:71),
  DynamicSnow.cpp:1706 (ours: body / object trench stamps). Diff review [V]: same visit order (collision object, then children in array
  order), same null handling, same stop / continue semantics and return value; the only additions are IncRef / DecRef pairs around each
  visited node and the null-storage break, so nothing changes while nothing is being torn down. Other BSVisit walks (TraverseScenegraphObjects
  in DynamicSnow, TraverseScenegraphGeometries in Skin / TruePBR) are not collision walks and were left alone (upstream left them too).

**Cache-key proof [V code].**
- In memory: `shaderMap` key = `GetShaderString(class, shader, descriptor, hashkey)` = file:class:defines, **no flags**; the created shader
  objects live in `pixelShaders[type][descriptor]`. Hence the switch clears Lighting (`Clear(type)`: PS + VS objects, the type's shaderMap
  entries, compilationSet and the dedupe registry). The next Lighting draws re-request their shaders; with Async on (the user's setting) the
  game draws vanilla Lighting until they arrive. Lighting VS come straight back from disk (flags unchanged).
- Disk cache: file name `<descriptor>-<DiskInputsHash>.pso`; the hash is SHA-256 over profile, `std::format("{:X}", flags)`
  (ShaderCache.cpp:1523), compiler identity and every define. /O3 = 0x8002, /Od = 0x0006 (both with SKIP_VALIDATION) → different file
  names in the same `Data/ShaderCache/Lighting/` folder. The 46j per-type stamp records source fingerprints only, not flags, so a flip
  never invalidates the folder; type folders have no size cap (only `CompileShader/` is capped). **/O3 and /Od blobs coexist on disk**: the
  first use of each setting compiles the Lighting PS that get drawn (in the background); every later flip is a disk load.
  `GetDiskCachePath` (Developer Mode active-shader list) passes class and type, so it names the same file.
- Dedupe: `CompileDedupe::MakeKey({ preprocessed text, "main", profile, flags })` (ShaderCache.cpp:2052) → separate. Content store:
  `StoreKey(dedupe key)` → separate; no schema bump needed (flags already in the key). The store's LRU cap (default 4 GB) may evict the
  other variant's store copy, but the disk-cache file is looked up first.
- First start after installing 52c (user on 50r): Lighting.hlsl differs from 50r → the Lighting folder's stamp fails → folder dropped; even
  without that no /Od-keyed file or store entry exists → every Lighting PS compiles under /Od automatically; Lighting VS (preprocess identical
  to 50r, §11) are restored from the content store. No Clear Disk Cache needed.
- Known edge (pre-existing pattern, as with LLF's switch): a Lighting compile already running when the switch flips finishes with the old
  flags and can enter the memory cache for that session; the next flip or start corrects it. Disk entries are always keyed correctly.

**Offline proof** (`tools/smoke52c.ps1` = 52b's harness: shader-validation.yaml logged Lighting PS defines + the full feature set, SE only,
install layout; base = s52b's extracted 50r Shaders, new = base + 52b's changed files (= 52c: no shader change); fxc 10.0.26100; 14 parallel
jobs; `/Vd` in both runs = the game's release SKIP_VALIDATION). SkyrimSE.exe was not running.
- /O3 /Vd, all 493 Lighting PS: 493 / 493, **905.4 s** wall clock (`tools/smoke52c-O3.log`, `s52c/full-O3-vd.txt`). Per-tag warning sets
  equal 52b's /O3 run (73 / 73 warned tags identical, `tools/warncmp52c.ps1`).
- /Od /Vd, all 493 Lighting PS, fallback on: 493 / 493 compile, **0 needed the /O3 fallback** (none listed), **99.7 s** wall clock (9.1× less;
  upstream's 8-permutation sample: 3.9×) (`tools/smoke52c-Od.log`, `s52c/full-Od-vd.txt`). 73 warned tags, warning set per tag identical to
  the /O3 run → 0 new warnings. Unstripped /Od blobs average 337 KB; on the 11 spot permutations /Od = 1.74× the /O3 size.
- First-start estimate (GUIDE): Lighting ~25 min × 99.7 / 905.4 ≈ 3 min (stated 3–5 min) + Effect ~10 min + small ones ~5 min ≈ 20 min.

**Switch OFF identity** (= 52b's flags). `smoke52c.ps1 -Opt O3 -One -Listing -Keep` over §11's sample (152 tags) vs s52b's 50r base
listings (`tools/onecmp52c.ps1`, `tools/onecmp52c.log`): 151 / 152 listings identical (123 .cso byte-identical), the exception again Effect
PS #27 — exactly §11's result [V]. With the switch off every Lighting PS compiles with 52b's flags, so 52b's identity holds unchanged.

**/Od spot check** (`tools/spot52c.ps1`, `tools/spot52c.log`; /O3 vs /Od listings, both /Vd). Tags: p0101 deferred PBR, p0001 forward
alpha-test, p0190 deferred landscape, p0163 deferred landscape LOD_LAND_BLEND, p0199 deferred facegen (skin), p0127 deferred skinned PBR,
p0195 deferred hair, p0165 deferred eye, p0216 deferred LOD landscape + noise, p0035 forward TREE_ANIM (grass-adjacent foliage), p0175
deferred snow sparkle (MULTI_INDEX SPARKLE).
- Every pair has the same set of distinct (sampling opcode, texture, sampler) tuples (sample / sample_b / sample_l / gather4 / ld / lod /
  resinfo) [V]; fine derivatives, discard and loop counts equal. Where counts differ (sample_l 51→53 in p0001, sample 6→9 in p0175, coarse
  ddx / ddy +2…+5) the same sample / derivative is issued again: /Od does no common-subexpression elimination.
- `precise`: 0 precise-marked instructions in both listings of every PS (Lighting.hlsl's only `precise` is in the VS tree-wind / position
  code, which stays /O3) → nothing can be dropped. globalFlags `refactoringAllowed` in both (+ `skipOptimization` under /Od).
- Expanded differently under /Od (value-equivalent, last bit at most): no mul+add → `mad` fusion (e.g. mad 851 → 0, mul / add up); `_sat`
  modifiers become explicit max(·,0) / min(·,1) (same result, NaN → 0 too); `sin` + `cos` of one argument become two `sincos` instead of
  one; integer constants converted at run time (itof up); repeated `div` / `rcp` / `rsq` not shared; loop exits test `breakc_z` instead of
  `breakc_nz`; fewer `else` / `movc` (branches kept instead of flattened). Instructions ≈ 2.0–2.3×, temps equal or fewer except p0216
  (18 → 27). Upstream measured faster GPU time despite +4…8 % executed instructions.
- Numerics can therefore differ only in the last bits where /O3 fused a `mad`; upstream's screenshot diff showed differences only on
  wind-moving foliage.

**Build / package.** `tools/b52c.bat r1 configure` (new header → configure): 0 compiler / linker warnings (`tools/build52c-r1.log`).
Staged ini Versions = FeatureVersions.h 46 / 46 (`tools/iniver52a.ps1`). `tools/pack52c.ps1` (`tools/pack52c.log`):
`dist-test/cs-aio-batch52c.zip` 274,596,935 bytes, 393 entries; vs 50r exactly 52b's 19 intended shader / ini files + DLL / PDB; vs 52b
only DLL and PDB differ; nvngx_dlssnr.dll = 50r's (E67DEE209320CDAF); stray .7z in wt-ui\dist deleted. GUIDE `dist-test/GUIDE-batch52c.md`.

## 13. § 52d (52c + light meter: time window, sun factors, residual root cause)

Brief `specs/brief-52d.md`. Branch `batch52d` (wt-dlssnr; built in wt-ui detached at the same commit) = `batch52c` (`8e88eef6d`) + the 52d
commits (13.6). kBuild = 52d. Changed: `src/Features/PhysicalLighting.{h,cpp}`, new `src/Features/PhysicalLightingMeterMath.h` (the
reading's arithmetic, no game / D3D types), `src/Deferred.cpp` (the meter's pre pass before the composite), `MeterCS.hlsl` (runtime-compiled
by `Util::CompileShader`, not shader-cache compiled), PhysicalLighting ini 1-0-0 → 1-0-1. No Lighting / composite / SharedData / RT change.
The meter is debug-only (not saved, off by default, dispatched only while it is on), so the master-off identity of §8 is untouched: with
the meter off nothing new runs (both dispatches and the readback are behind `meterOn`) [V code].

### 13.1 Root cause of the noon residual (52c screenshot, Riverwood bridge, 12:00, clear 00012F89)

Screenshot numbers (single frame, ×S, S = 1.414): lit 0.04933, albedo 0.042, ambient Y 0.007248; measured 5.108e4, sun 7.193e4 (shadow
1.00), ambient 9619, lamps 0, residual −3.046e4 (−60 %). Offline harness (`tools/resid52d.cpp`: the new
`PhysicalLightingMeterMath.h` + Physical Sky's own CPU model `PhysicalSkyModel.cpp`, compiled with cl /W4):

- 52c reconstruction: lum(lit − direct specular) = 0.03862 (specular 0.01071); lum(sun colour) × N·L = 3.2709. The 52c arithmetic gives
  measured 51080, split 81549, residual −30469 (−59.6 %) = the screenshot [V].
- **Missing multiplier 1 (proven, exact): the atmosphere's transmittance.** Deferred Lighting multiplies the directional light by
  `PhysSky::SampleTr(DirLightDirection)` (Lighting.hlsl, `dirLightColorMultiplier`, while `physSkyData.enabled`); the 52a–52c estimate did not
  (its own comment said "before the atmosphere's transmittance"). With the user's Physical Sky settings (SettingsUser.json in overwrite:
  Rayleigh 6.60 / 12.35 / 29.41 ×1e-3 km⁻¹, falloff 0.11; aerosol scatter 39.96, absorption 4.44 ×1e-3 km⁻¹, falloff 0.833; ozone
  2.29 / 1.54 / 0 × 35.66 / 30 moved to 25 km / 30 km as uploaded; Sky Precision on) and the noon sun of Sky Sync's Southern path (tilt 55° →
  peak elevation 55°) at Riverwood's height above the Tamriel zBottom (−14500 → ~0.2 km): **Tr(luminance) = 0.801** (50° 0.789, 60° 0.811;
  0 km 0.791, 0.4 km 0.810). The sun colour is white (sunlightColor 2, 2, 2), so lum(c × Tr) / lum(c) = lum(Tr). Sun 71930 → 57613; residual
  −16152 (**−31.6 %**) [V harness].
- **Structural mismatch 2: the measured side was after the composite, the estimate before it.** 52a–52c measured (final composite − direct
  specular) / albedo. The composite (DeferredCompositeCS, `COMPOSITE_AMBIENT_SEPARATION` with SSGI loaded; the user has SSGI on, RTAO
  overriding its AO, "AO Spares Direct" off) multiplies the ambient by MultiBounceAO(albedo, AO) and the rest of MAIN (direct + lamps) by
  sqrt(MultiBounceAO), then adds reflections (reflectance × cubemap / SSR) and aerial perspective — while Masks.z (the ambient) and the sun
  estimate are before all of it. The remaining −31.6 % cannot be split further from one screenshot (AO, contact-shadow and cloud values at
  that pixel were not recorded): a screen AO of 0.615 alone closes it exactly (direct × 0.784, ambient × 0.615; no other term) [V harness];
  any contact / cloud shadow at that pixel (52c's estimate had only N·L × shadow mask) takes part of it [I which share is which — the 52d
  panel shows each].
- Not the cause (checked in code): Linear Lighting's directional conversion (the meter's conversion = Lighting's `Color::DirectionalLight`
  with `llDirLightMult`; with Physical Sky's Override Directional Light the light is linear on both sides) [V]; G-buffer albedo vs the albedo
  the shader multiplies (vanilla: `outputAlbedo = baseColor × vertexColor` = the factor of `color`; with Vanilla Fresnel the G-buffer albedo is
  × (1 − reflectance), 2–5 % smaller → measured 2–5 % high, the wrong sign) [V]; ambient double-counted (Masks.z = Y(DALC part + IBL, × albedo,
  after skylighting) is exactly the ambient part of Lighting's output) [V]; a PBR surface (would make the measured higher: 1/(π·VDM) = 1.137
  with VDM 0.28) [V]; the specular subtraction (direct specular is its own G-buffer target) [V]; the albedo clamp (0.042 > 0.04) [V].

### 13.2 What 52d measures (the fix)

- **Measured** = Lighting's own deferred output read *before* the composite (MeterCS pass 0 in `Deferred::DeferredPasses`, right before the
  composite binds MAIN as its UAV): π × lum(MAIN) / lum(albedo) × R0. MAIN there = (direct + ambient + lamps + emissive) × albedo; no specular
  (own target), no reflections, no screen AO, no aerial perspective [V code]. The residual now compares like with like.
- **Sun estimate** = π × m × lum(colour × Tr) × mean₃ₓ₃(N·L × shadow mask × contact × cloud × terrain × fog) × R0. Per pixel in MeterCS, with
  the headers / registers deferred Lighting uses, only for loaded features (defines SCREEN_SPACE_SHADOWS, TERRAIN_SHADOWS, CLOUD_SHADOWS,
  EXP_HEIGHT_FOG): shadow mask = kSHADOW_MASK.x; contact = `ScreenSpaceShadowsTexture` (t45: SSS or RT's combined contact term; outdoors only);
  terrain = `TerrainShadows::GetTerrainShadow(pos + CameraPosAdjust)`; cloud = `CloudShadows::GetCloudShadowMult(pos)` (not in interiors /
  HideSky / map menu); fog = `WeatherFog::SunlightAttenuation(pos.z)` (1 unless "CS Fog Takes Over"). Exactly the multiplicands of
  `dirLightColorMultiplier` / `dirDetailShadow` in Lighting.hlsl except Tr (CPU), parallax and caustics (13.2 last bullet). The textures are the
  ones deferred Lighting had bound (PSGetShaderResources t25 / t45 / t60 at the pre pass; the CS bindings are restored afterwards). Tr =
  `PhysicalSky::ComputeLightTransmittance(toLight)` (Physical Sky's CPU copy of its LUT, "as PhysSky::SampleTr"; 1 when off / interiors). The
  product is averaged per pixel (mean of the product, not product of the means) [V code]. The sampler is a linear clamp (Lighting samples with
  the material's colour sampler; differs only outside the terrain-shadow map) [I].
- **m** = surface model: vanilla m = VDM (Lighting: `dirLightColor × N·L × VanillaDiffuseMult`), True PBR m = 1/π (Lambert; Linear Lighting's PBR
  compensation is 1); without Linear Lighting both 1. The G-buffer carries no PBR flag, so the model is a menu choice ("Surface Model", default
  vanilla) and the panel always shows the other model's residual in grey; captures store both.
- Ambient = π × Masks.z / albedo × R0 and DALC at the normal, as 52a; lamps as 52a × m. **After screen AO** (display only, not in the residual):
  per pixel (lit − Masks.z) × sqrt(MultiBounceAO) + Masks.z × MultiBounceAO where the composite does that (SSGI loaded, not "AO Spares
  Direct"), AO = 1 − t10.x — the composite's formula at luminance level.
- **Luminance** (cd/m², EV100 reflected) = the final composite (pass 1, after the composite), as before. Emissive estimate = lum(Lighting's
  output) × R0 − albedo × E_split / π.
- Still not measured (they show up in the residual): parallax self-shadow (Extended Materials, incl. PBR terrain with displacement while
  Parallax is on), water caustics (only under water), soft / rim / back lighting (foliage), tree vertex AO, Vanilla Fresnel's (1 − R) on the
  G-buffer albedo (+2–5 %), the PBR diffuse lobe weight; forward-rendered surfaces (water, alpha-blended) are not in MAIN before the composite.
- Worked check (harness case D): the screenshot's spot as its numbers imply it (Lighting output = albedo × (sun × VDM × Tr + ambient)) through
  the new path: measured 67198, sun 71930 × atmosphere 0.801 = 57613, ambient 9585, **residual 0 (+0.0 %)**; as True PBR −11.7 %. Case E (new
  estimate vs the 52c-style post-composite measured): −31.6 % — the share the pre-composite read removes.

### 13.3 Time window

- Every processed readback (newest finished ring slot per frame, no wait) is a sample stamped with wall-clock time (`steady_clock`). Window
  `kMeterWindowSeconds` = 1.0 s; older samples are dropped. A sample keeps its raw slots, its S-free values (lit, Masks.z, after-AO, final,
  specular × 1/S of that frame before averaging, so a moving P cannot bias the mean) and that frame's CPU inputs (lum(colour), lum(colour ×
  Tr), lamp sum, DALC, VDM).
- **Averaging: components first.** The reading is computed once from the window mean of every component (lit, albedo, Masks.z, visibility
  product, N·L, colour, Tr, lamps): ratios of means, not means of ratios. Per-frame readings are computed only for the spread: std / mean
  (population) of measured, sun, ambient, luminance.
- Reset: readings stopped > 0.5 s (menu, loading), or — against the window's mean camera-relative hit point — the direction turned > 1° or
  the hit point / distance moved > 5 % of the distance. Full = 0.95 × 1.0 s since the last reset; until then "Settling (n/N)" (N = n × 1 s / span).
- **Capture Reading during settling waits until the window is full** (never a partial capture): `capturePending`, pushed by the first full
  window; the line beside the button says "waiting for the window to fill"; Clear Captured cancels it.
- Panel: every number is the window mean; ±% beside measured, sun, ambient, luminance; measured spread > 15 % → orange "Unsteady spot - move
  the crosshair to a flatter, matte place"; |residual| > 10 % orange.
- MeterCS now also averages normal, position / depth and the shadow mask over the 3×3 (52a: the centre pixel only).

### 13.4 JSON (F12 `physical_lighting.current`, each `captured[]` entry) and F7 header

Stable names; numbers are window means unless noted:
`valid`, `frame`, `window {seconds, span_s, samples, full}`, `spread_pct {measured, sun, ambient, luminance}` (std / mean, %), context as 52a
(`location`, `cell`, `weather_form_id`, `game_time`, `sun_elevation_deg`, `masser_elevation_deg`, `secunda_elevation_deg`,
`masser_phase_lit_pct`), `S`, `P`, `R0_cd_per_unit`, `surface_model` ("vanilla" | "true_pbr"),
`lux {measured, split_sum, directional, directional_top, directional_is_sun, ambient, dalc, ibl_and_rest, lamps, lamp_count, residual,
residual_pct, residual_pct_other_surface_model, after_screen_ao}`,
`sun_factors {material_mult, n_dot_l, atmosphere_transmittance, shadow_mask, contact_shadow, cloud_shadow, terrain_shadow, weather_fog,
visibility_product}` (directional = π × material_mult × lum(colour × Tr) × visibility_product × R0; directional_top = before Tr and every
shadow, × mean N·L),
`screen_ao {visibility, direct_keep, ambient_keep}`, `luminance_cd_m2`, `emissive_estimate_cd_m2`, `ev100_reflected`, `ev100_incident`,
`eye {adapted_cd_m2, target_cd_m2, divisor_cd_m2, state}`,
`raw {lit_pre_composite, lit, albedo, specular, normal_ws, masks_ambient_y, shadow, depth, distance_units, s_removed: true}` (window mean, S
removed; `lit` = the final composite),
`raw_last_frame {lit_pre_composite, lit, albedo, specular, masks_ambient_y, centre_shadow, S}` (newest single frame, ×S as in the buffers).
Changed meaning vs 52a–52c: `lux.measured` is now the pre-composite measurement; `raw.lit` is still the composite (now an S-free mean).
F7 header: `meter (mean of N frames over T s[, partial]) … lx measured +-% (sun/moon … +-%, ambient … +-%, lamps …, residual +-%), …
cd/m2 +-%, EV100 …, at …`.

### 13.5 Verification

- Build (`tools/b52d.bat r1`, `tools/build52d-r1.log`; CMake re-ran its configure step itself for the ini change and the new header — only
  the pre-existing FidelityFX deprecation notice): **0 compiler / linker warnings** [V]. Staged ini Versions = FeatureVersions.h, 46 / 46
  (`tools/iniver52a.ps1`) [V].
- MeterCS (fxc 10.0.26100, cs_5_0 /O3 /Ges, COMPUTESHADER / WINPC / DX11 as `Util::CompileShader`, install layout = the staged
  `aio-stage/Shaders`): all 16 combinations of the four feature defines compile, 0 warnings, 1.3 s for all 16 (≈ 0.1 s each — the first
  meter use compiles one, then the CompileShader disk cache). Reflection (all defines): t0–t7, t25 (cube), t45 (unorm), t60, s0, u0 (16 B
  stride), b0, b5, b6, b12 — b5 / b6 / b12 are bound for CS during the deferred passes (Deferred.cpp, `CSSetConstantBuffers(5, 2, …)`, 12) [V].
  A first draft failed X4026 (an early `return` before the second barrier made the sync varying); fixed before commit.
- Offline residual arithmetic: 13.1 / 13.2 (harness output reproduced the screenshot's −3.047e4 / −59.6 % exactly from its raw numbers).
- Master-off identity: unaffected — the meter is debug-only and off by default; with it off neither dispatch nor the readback runs and no
  shader other than MeterCS changed (package diff below) [V].
- Not verifiable offline: the in-game values of contact / cloud / AO at the bridge pixel, hence the ±10 % on plain ground (GUIDE rows 1–2).

### 13.6 Commits, package

- `1744fbca5` feat(52d): light meter time window, sun factors (local only).
- Package (`tools/i52d.bat` after deleting aio-stage, `tools/pack52d.ps1`, `tools/pack52d.log`; reference = the 52c zip, read only):
  `dist-test/cs-aio-batch52d.zip` 274,721,512 bytes, 393 entries; **vs 52c exactly 4 entries differ: CommunityShaders.dll, .pdb,
  Shaders/PhysicalLighting/MeterCS.hlsl, Shaders/Features/PhysicalLighting.ini** (40 text files given 52c's bytes back, MeterCS given 52c's
  line-end style); nvngx_dlssnr.dll = 52c's (E67DEE209320CDAF); DLL label "52d"; stray .7z in wt-ui\dist deleted. 52c's zip / GUIDE stay in
  `dist-test` (installed by the user). GUIDE `dist-test/GUIDE-batch52d.md`.

## 14. § 52e (52d + light meter: bindings restored, albedo floor, Vanilla Fresnel albedo)

Brief `specs/brief-52e.md` (items A–C here; D–E in `specs/spec-batch52e.md`). Branch `batch52e` (wt-dlssnr) = `batch52d` (`1744fbca5`) +
the 52e commit (14.6); built in wt-ui detached at the same commit. Changed for A–C: `src/Features/PhysicalLighting.{h,cpp}`,
`src/Features/PhysicalLightingMeterMath.h`, `src/Deferred.cpp` (one argument), `MeterCS.hlsl` (runtime-compiled), PhysicalLighting ini
1-0-1 → 1-0-2. No Lighting / composite / SharedData change. The meter is still debug-only (off, not saved); with it off nothing new runs.

### 14.1 A — the meter turned the picture white (root cause, fix, binding audit)

- Cause [V code]: `Deferred::DeferredPasses` binds CS b12 = PerFrame (+ b13 on VR) once at its top; `DeferredCompositeCS` reads
  `FrameBuffer` (b12) and never binds it itself. 52d's `DispatchMeterPre` (between the reflection census and the composite) ended with
  `CSSetConstantBuffers(12, 1, null)` (and b0, s0) → the composite ran with a null PerFrame (all camera / resolution constants read 0).
- Fix: `MeterCsBindings` (RAII, PhysicalLighting.cpp) saves with CSGet* and puts back on scope exit every CS slot either meter pass
  touches: CB b0, b12; sampler s0; SRV t0–t8, t25, t45, t60; UAV u0 (initial count kept); the CS shader. Get references are Released.
  Restore order: our SRVs nulled, previous UAV, previous SRVs (no SRV/UAV hazard). Used by both `DispatchMeterPre` and
  `DispatchMeterPost` (the post pass runs after the composite's Clear, where b12 is already null — it is put back to whatever it was).
- Audit of everything bound once earlier and reused later in DeferredPasses [V code]: b12 / b13 (top of DeferredPasses; the composite
  relies on b12 — the only casualty); b5 SharedData / b6 FeatureData (Renderer_ResetState; the meter never touched them); the composite's
  b1 / b2 / b3, s0 / s1, t0–t21, u0–u2 and its shader are bound by the composite block itself right before its dispatch; CS t25 / t45 /
  t60 were already restored in 52d; the reflection census before the meter nulls CS b0 / t0–t3 / u0 / shader, none of which the composite
  reads unbound (it has no b0). Nothing after the composite's Clear relies on CS state from before it (the Clear nulls b12, t0–t21, u0–u2).
- What the bug corrupted in the 52d panel (first order): everything read from the composite's output — **luminance / EV100 reflected**
  (post pass) and the **eye** line (the adaptation reads the final picture; P follows the eye). Not corrupted: the pre-pass values —
  **measured, sun, ambient (DALC / IBL), lamps, residual**, the **emissive estimate** (it uses Lighting's pre-composite output, not the
  composite — the brief listed it among the corrupted ones; the code says otherwise) and **"after screen AO"** (computed in the pre pass
  from MAIN and the AO texture). Second order [I]: while the meter was on, anything that feeds on earlier frames' final picture (SSGI
  radiance history, Dynamic Cubemaps' capture, auto exposure → P / S) saw the white frames, so the IBL / ambient part could have drifted
  too; measured and ambient share that IBL, so the residual is the most robust number of the 52d captures.

### 14.2 B — albedo floor and one albedo everywhere

- `kAlbedoFloor` 0.04 → **0.005**; below `kLowAlbedo` 0.03 the panel adds a grey "Dark surface (albedo below 0.03) - reading less
  reliable" (JSON `albedo.low_albedo`). The same floored albedo choice is used in measured, ambient, after-AO and emissive (52d's emissive
  used the unfloored albedo).
- G-buffer ratios (lit, albedo, Masks.z) now share one luminance: the YCoCg Y that Lighting writes into Masks.z (0.25 R + 0.5 G + 0.25 B,
  `GBufferY`); 52d mixed Rec. 709 for lit / albedo with YCoCg for Masks.z (≤ ~1–2 % on coloured surfaces). The final picture (cd/m²)
  stays Rec. 709. MeterCS's after-AO split is computed in the same Y.

### 14.3 C — Vanilla Fresnel's (1 − R) on the G-buffer albedo

- Lighting.hlsl [V code, read only]: the deferred MAIN multiplies direct light / lamps by `baseColor × vertexColor`; the G-buffer albedo
  is `baseColor × vertexColor × (1 − reflectance)` under `VANILLA_FRESNEL` with `vanillaFresnelSettings.Enable` (non-PBR materials; True
  PBR and CS skin / hair write their own lobe weight); `directionalAmbientColor` (→ Masks.z and the ambient part of MAIN) is multiplied by
  that reduced albedo. The reflectance target holds the same `reflectance` (deferred: horizon × (F0·A + B) × specular strength), or
  max(R, the water film's R) with Wetness Effects.
- MeterCS pre pass binds REFLECTANCE at t8 (flag bit 2) and writes per pixel, averaged over the 3×3, `albedo / max(1 − R, 0.05)` (slot 11
  rgb) and Y(R) (slot 11 w); slot 6 now carries the direct part × direct keep and the ambient part × ambient keep separately.
- Arithmetic (`PhysicalLightingMeterMath::Measured`): **measured = π·R0·[(Y(MAIN) − Masks.z) / Y(a_direct) + Masks.z / Y(a_G)]** with
  a_direct = albedo / (1 − R) when Vanilla Fresnel is enabled and Surface Model = Vanilla, else a_G (the G-buffer albedo). After-AO and
  emissive use the same split. **Deviation from the brief**: the brief's measured = π·R0·Y(MAIN) / Y(a_eff) would also divide the ambient
  part of MAIN (which Lighting multiplied by the reduced albedo) by a_eff, under-reading it by (1 − R); splitting MAIN at Masks.z is exact.
  Without Vanilla Fresnel (or as True PBR) it reduces to 52d's π·lit / albedo (with the new floor and Y).
- Panel: grey "Vanilla Fresnel 1-R = x (direct light / lamps divided by albedo a_d, ambient by the G-buffer albedo a_G)" (x = Y(a_G) /
  Y(a_direct)); "Vanilla Fresnel: not applied (True PBR surface model)" when it is on but the model is PBR. Wet caveat: orange "Wet or near
  water: the reflectance holds the water film too, so the Fresnel correction is approximate" when Wetness Effects is on and either the
  rain wetness > 0 or the hit point is within `ShoreRange` above the cell's water height (or below it) — CPU-side, per sample; any sample in
  the window sets it.
- JSON additions: `albedo {gbuffer, direct, vanilla_fresnel_enabled, vanilla_fresnel_applied, vanilla_fresnel_one_minus_r, wet_possible,
  low_albedo, floor, luma_weights: "ycocg_y"}`; `raw.albedo_vanilla_fresnel_removed` (rgb), `raw.reflectance_y`. `raw.albedo` stays the
  G-buffer albedo. All 52d names unchanged.

### 14.4 The bridge spots through the new arithmetic (offline; `tools/resid52e.cpp`, cl /W4 clean)

Coordinator's 52d table (window means): B N·L 0.72, measured 65810, sun 44630, ambient 11320, +15 %, albedo 0.054; C 0.71, 39980, 43850,
6600, −26 %, albedo ≈ 0.0237 (clamped to 0.04); D 0.72, 63860, 44170, 10890, +14 %.

- **B (floor)**: only spot C was below the old floor. Undoing the clamp (× 0.04 / 0.0237 on measured and ambient): measured 67477,
  ambient 11139 → residual **+12488 lx (+18.5 %)** instead of −26 % — now the same sign and size as B (+15.0 %) and D (+13.8 %).
- **C (Vanilla Fresnel)**: residual_new = (measured − ambient)·(1 − R) − sun (ambient unchanged). Break-even 1 − R: B 0.819 (R 0.18),
  C 0.778 (R 0.22), D 0.834 (R 0.17). By R:

  | R | B | C | D |
  |---|---|---|---|
  | 0.05 | +11.3 % | +15.0 % | +10.0 % |
  | 0.10 | +7.3 % | +11.1 % | +6.0 % |
  | 0.15 | +2.9 % | +6.8 % | +1.5 % |
  | 0.20 | −1.9 % | +2.2 % | −3.4 % |

- Expected R on these planks [I]: with the user's Vanilla Fresnel (MinF0 0.03) and the env-BRDF approximation, R ≈ 0.02 (roughness 0.8)
  … 0.12 (roughness 0.4) at N·V ≈ 0.37 (standing, deck 3 m ahead), up to ~0.28 at grazing view on a smooth plank; × the material's
  specular strength where it has one. So Vanilla Fresnel explains the whole +14–18 % only if the planks read R ≈ 0.17–0.22 (smooth and
  grazing); at R ≈ 0.1 about half of it stays. The new panel line shows the actual 1 − R: if it reads ≥ 0.9 with a residual still > +5 %,
  the remainder is something else (candidates, not checked in this batch: parallax self-shadow lowering the effective N·L, a light term
  in MAIN the split does not list).
- Synthetic check (pixels built the way Lighting builds them, `resid52e.cpp`): with Vanilla Fresnel R 0 / 0.05 / 0.10 / 0.20 and albedo
  0.0237 / 0.054 the new arithmetic gives residual +0.00 % in every case (52d: −57…−59 % on the 0.0237 plank from the clamp, +4 / +8 /
  +17 % on 0.054 from (1 − R)); below the floor (albedo 0.004) −21 % with the "dark surface" note.

### 14.5 Verification (A–C)

- Build (`tools/b52e.bat r1`, `tools/build52e-r1.log`): 0 compiler / linker warnings (only the pre-existing FidelityFX CMake deprecation
  notice). MeterCS: 16 / 16 feature-define combinations compile, 0 warnings (`tools/smoke52e.ps1`, scratch `s52e`).
- Master-off identity of Physical Lighting: unchanged (meter-only changes; the meter is off by default and its dispatches / readback stay
  behind `meterOn`). Lighting.hlsl and SharedData.hlsli: no diff vs 52d [V `git diff 1744fbca5`].
- Not verifiable offline: the in-game R at the bridge (GUIDE row 4); that the picture stays unchanged with the meter on (GUIDE row 3).

### 14.6 Commit, package

See `specs/spec-batch52e.md` § 4 (one commit for A–E, one package).
