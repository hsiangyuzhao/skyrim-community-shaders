> **⚠ 已标记为不靠谱（用户 2026-11-21）**：49h/49i/49j 的物理光照方案（S 压缩、Physical Ambient、Physical Brightness 实现）全部作废，物理光照将基于四层模型从 49h 之前的代码重做。本文只作历史参考，不要据此做判断或移植代码；其中的现象记录可参考，成因和方案需在新基底上重新核实。

# Batch 49h — groups 1-7 + Physical Lighting stages 1-2 + auto exposure (packaged)

Branch `batch49h` (from 49g `490770416`), worktree `wt-ui`. Commit `33f68c3cc`. kBuild `49h`.
Status: groups 1-7 built (0 warnings) and smoke-tested; packaging and GUIDE deferred (coordinator: unified-lighting stages will be
appended on the same branch first). Sources of the fixes: `reviews/report-2026-11-20-full.md` tier 1 items 1-7,
`reviews/notes-consolidated-2026-11-20.md`, `reviews/analysis-cubemap-specular-fallback-2026-11.md`,
`reviews/analysis-night-lighting-2026-11.md` (fog section).

## Toggles (all new visible changes behind one switch per group)

| Group | Switch (default) | Menu location (verified in DrawSettings) | Off = |
|---|---|---|---|
| 1 Fog | Stable Fog Colour (on) | F11 > Lighting > Exponential Height Fog > "Volumetric Fog" separator (only while Enable Volumetric Fog is on) > after Local Light Scattering Intensity, before the "At screen centre ..." readout; Volumetric Albedo follows | 49g |
| 2 Reflections | Reflection Brightness Fix (on) | F11 > Materials > Dynamic Cubemaps > new "Reflections" tree (first, open) > 1st item; grey "Cubemap warm-up: N%" below; then "Screen Space Reflections" tree | 49g |
| 3 RT faces | Hair: Ignore Faint Strands in RT (on) | F11 > Ray Tracing > Ray Tracing > Objects in Ray Tracing > Characters (indented) > below Hair (indented one more), above Player in first person | 49g |
| 3 RT faces | Close-Contact Shadows on Characters (on = 48o-49g behaviour) | F11 > Ray Tracing > Point Light Shadows > Point Lights > Advanced (closed) > last, after Non-RT Casters: RT Caster Contact Length | 6-unit start (as the sun) |
| 4a Skin | Skin AO on Direct Light (on = before 49a) | F11 > Characters > Advanced Skin > after Body Tiling Multiplier, before the Tools tree | 49b-49g (NoDirectLightAO) |
| 4b Contact AO | Smooth Contact AO (on) | F11 > Lighting > Screen Space GI > "Contact AO" separator > after Contact Strength, before "Denoising" | 49g |
| 4c RTAO | Count Contact Once (on) | F11 > Ray Tracing > Ambient Occlusion > Ambient Occlusion > Advanced (closed) > after Mode Indoors, before Temporal | 49g |
| 5 Water | Sun Highlight on Water Follows the Atmosphere (on) | F11 > Sky > Physical Sky > Celestials tab > after Transmittance Mix, before the "Sun" separator | 49g |
| 6 NR | Stabilise Neural Rendering (off) | F11 > Display > Upscaling > Neural Rendering (DLSS 5, experimental) (closed) > after Tone Preservation, before the "Now:" status | 49g |
| 7a | (grey pointer line) | F11 > Grass > Grass Optimizations > below the status lines under Enable Optimized Grass Rendering, above "Culling & LOD" | — |

No switch (clear bugs): DistantTree transmittance x3 -> x1; Advanced Skin "remember missing _wet / _rfaos" always on (was under RT
Reserve Shaders and Memory Up Front); NR runtime accepts 310.9.16; NR teardown flush and log wording.

## Group details (file:line at 33f68c3cc)

1. `VolumetricFogLightScatteringCS.hlsl`, `VolumetricFogCSCommon.hlsli` (+float4 `VolumetricFogStableColour`, cbuffer 656 -> 672 B),
   `ExponentialHeightFog.{h,cpp}`, `PhysicalSky{,Model}.{h,cpp}`.
   - a) top-up = hue(W) x max(lum(W) - lum(sun + sky), 0): no single channel can be topped up.
   - b) subtracted terms = the drawn single scatter: sun x Sun Scattering Intensity x HG(L.v, g) x weather-layer Tr; sky x Sky
     Lighting Scattering Intensity.
   - c) sky light = lerp(up-facing lookup, directional lookup, |g|) (up lookup once per thread, `gSkyUp`).
   - d) fog sun x Physical Sky transmittance toward the directional light: CPU model `PhysicalSkyModel::Model::Transmittance`
     (= `TrAt`, as SampleTr incl. Sky Precision planet visibility), trMix applied, `PhysicalSky::ComputeLightTransmittance`,
     pushed in `stableColour.rgb`; 1 without Physical Sky.
   - e) volumetric-only `PhysicalLuminanceStable`: sun x VanillaDiffuseMult x Tr (WeatherFog.hlsli untouched).
   - Readout: debug buffer 3 -> 4 float4; line shows weather / sun / sky / added colour, "[stable]".
2. `DeferredCompositeCS.hlsl` (b3 `CompositeFixCB`), `DynamicCubemaps.{h,cpp}`, `Deferred.cpp` (bind / clear b3).
   Raw = interior: EnvTexture(R, level); exterior + Skylighting: noSky + max(sky - noSky, 0) x skylightingSpecular (mixSpecular);
   exterior without Skylighting: EnvReflectionsTexture. Old formula keeps DALC but through Color::Ambient while the fix is on.
   finalIrradiance = lerp(old, raw, CubemapTrust); trust = clamp((irradiance passes since reset - 1) / 4) per chain (min of the
   chains in use); reset on capture clear (loading screen) and on a weather that arrives at > 90 % share in one step.
   Deviation: the 48d warm-up (rgb / alpha) cannot be reused on the prefiltered cubemaps (alpha = 1 after SpecularIrradianceCS);
   the same idea is implemented as a capture-count ramp. DynamicCubemaps.hlsli:170 (forward) not touched: deferred (Lighting).
3. `RayTracing/Characters.cpp` (threshold block after `material.threshold`, `TinyFacePart(..., a_lashes)`), `Characters.h`
   (`SetStrictAlpha`, flush on change), `Scene.{h,cpp}` (`SceneConfig::strictAlpha`, `strictAlphaStatic` for the static
   `GetAlphaSource`; scene re-capture on change), `RayTracing.{h,cpp}` (settings `HairFaintStrands`, `PointCloseContact`, JSON keys,
   F7 header keys `hair_faint_strands`, `point_close_contact`). kGreater -> (t + 0.5) / 255; hair -> max(threshold, 0.5). Statics: the
   picture keeps alpha >= ref, so the strict test only drops alpha-0 texels where the threshold is 0: no visible change expected.
   Eyelashes ("lash") join the tiny face parts (only with RT "leave out tiny parts" on).
4. a) `Skin.{h,cpp}`: `SkinAOOnDirectLight` (key new), writes kFix49aNoDirectAO = !switch; C++ only (runtime per-geometry value).
   b) `contactAo.cs.hlsl` ContactFlags bit 2; `ScreenSpaceGI.{h,cpp}`. c) `RTAOCommon.hlsli` kFlagContactOnce 4096,
   `RTAOCompositeCS.hlsl`, `RayTracing.cpp` (cb flag only with contact AO bound). d) microshadow: SKIPPED — the composite only sees
   direct light as MAIN minus reconstructed ambient, i.e. sun + every point light summed; a sun N.L microshadow there would darken
   lamp light with the sun's angle, and there is no skin mask in the composite G-buffer. Doing it right needs Lighting.
5. `Water.hlsl` (sun highlight block, PhysicalSky NightFlags bit 8 `kNightWaterSunTr`), `DistantTree.hlsl` (two copies per branch removed).
6. `NeuralRendering/Runtime.{h,cpp}` (310.9.16 accepted, `FileSha256`, `Is310916`), `Renderer.{h,cpp}` (`Stabilize`, flush, log),
   `Integration.cpp` (per-cycle VRAM log + 3-cycle growth warning, `stabilize` input / trace key), `Upscaling.{h,cpp}`, new
   `features/Upscaling/Shaders/Upscaling/NeuralRendering/StabilizeCS.hlsl`.
   Leak finding: D3D12CreateDevice returns the adapter's one device (shared with RT and frame generation), so "518 other references"
   is not ours. The user's four switch-off readings (10917, 10838, 11029, 10902 MB) do not grow per cycle; the ~50 MB gap of the first
   cycle is most likely D3D11 lazy destruction / driver caches. Fix: D3D11 Flush after teardown, honest log, per-cycle net log with a
   warning after 3 growing cycles. Stabilise: log2-ratio residual vs the frame the model was given, reprojected history (depth
   tolerance 5 %), 3x3 clamp, weight 0.65 (1 - |mv| / 12 px); shader route only (not the after-upscaling direct copy).
7. a) `GrassOptimizations.cpp` grey line. b) `Skin.cpp` always skips known-missing paths; `RayTracing.h` `RememberMissingSkin` removed.

## ini Versions (= FeatureVersions.h after configure)

ExponentialHeightFog 1-6-2 -> 1-6-3; ScreenSpaceGI 4-1-3 -> 4-1-4; RayTracing 1-3-36 -> 1-3-37; Upscaling 1-2-0 -> 1-2-1.
DeferredCompositeCS / Water / DistantTree are core package shaders (no ini; content-keyed cache).

## Verification

- Build: `cmake --build build/ALL --config Release`, 0 warnings.
- Smoke (`tools/smoke49h.ps1`, SE, 49g package layout + 49h files): 362 compiles, 0 failures. Against the same jobs on the 49g tree
  the only warning change is X4714 (temp registers) on VolumetricFogLightScattering near grid without ISL (64 -> 66 temps; the ISL
  variant the user runs had it already, 67 -> 68). Water X4000 warnings are pre-existing.
- Lighting: 523 / 523 logged permutations preprocess-identical to 49g (#line stripped): no Lighting recompile.
- First launch recompiles: DeferredComposite (2), volumetric fog CS, contact AO, RTAO passes, StabilizeCS (when used), Water and
  DistantTree permutations. No Lighting, Effect, Sky or grass.

## Deferred / not done

- DynamicCubemaps.hlsli:170 forward cubemap LL conversion (Lighting full recompile).
- 4d microshadow (see above). F2b live face BLAS. NR 310.9.16 parameter scan (no DLL available).

---

# Stage 1 — Physical Lighting (unified lighting, shared fixes) + retirements + S9 census

Brief: `specs/brief-49h-stage1.md` plus the coordinator's retirement addition (item 3, hair Kajiya-Kay, withdrawn by the user and untouched).
On branch `batch49h` after `33f68c3cc`. Build 0 warnings. Packaging still deferred (stage 2 follows).

## Plumbing

- Master "Physical Lighting" + one checkbox per rule: F11 > Sky > Physical Sky > new tab **Scene Lighting** (after Clouds, before Debug).
  Saved under the key `physicalLighting` (object) in the Physical Sky JSON, outside the NLOHMANN macro.
- Rule bits travel in `SharedData::horizonFixData.Flags` (HLSL) / `HorizonFixCbData::flags` (C++), unused since 47m: no SharedData layout or
  text change. `PhysicalSky::PhysLightingFlags()` is written in both `Reset()` paths (also when the physical sky is not drawn, i.e. interiors),
  so S3 / S4b / S5 / S7 / S8 work indoors; S1 / S2 / S6 also check `physSkyData.enabled` in the shaders.
- New include `package/Shaders/Common/PhysicalLighting.hlsli` (bits, `PhysLight::On`, `DirLightMultApplies`, `LodLandDirectMult`; vertex shaders
  get `On() == false`). Included by Lighting.hlsl (one unconditional `#include` line; no new #if block in Lighting.hlsl), IBL.hlsli,
  Skylighting.hlsli, DynamicCubemaps.hlsli, ExponentialHeightFog.hlsli, PhysicalSky/Common.hlsli, Effect, Sky, RunGrass, DistantTree,
  DeferredComposite and UpdateCubemapCS.
- Grey pointer "Unified with the sky: Sky > Physical Sky > Scene Lighting" at the top of the IBL, Skylighting, LOD Blending, Exponential Height Fog
  and Dynamic Cubemaps pages.
- `TruePBR::lastPbrLandFrame` (set when a True PBR land block is drawn) gives bit kLandPbr (seen within the last 240 frames).
- The water switch of group 5 moved from Celestials to Scene Lighting, section "Related (own switches)"; it stays independent of the master.

## Scene Lighting tab (order as drawn; default on unless noted)

1. Physical Lighting (master)
2. Same Sun and Moon Light Everywhere (S1); indented under it: Greyer Moonlight on Clouds (default off)
3. Clouds Get the Sky's Ambient Light (S2)
4. Screen Light Probe Without Feedback (S3a)
5. Canopies Block the Surroundings' Light (S3b)
6. Far Objects Keep Their Shadows (S4a)
7. Far Skylight Is Not Open Sky (S4b)
8. Far Land in the Near Land's Light (S5)
9. Far Fog Continues the Near Fog (S6)
10. Forward Reflections at the Cubemap's Brightness (S7)
11. Small Lighting Fixes (S8)
12. Separator "Related (own switches)": Sun Highlight on Water Follows the Atmosphere; a grey line naming Stable Fog Colour and Reflection
    Brightness Fix; grey status "PBR land seen: yes / no".
Stage 2's checkboxes go between item 11 and the separator.

## Rules (file and function at the stage-1 commit)

- **S1** `PhysicalSky/Common.hlsli` `CloudGroundUnits()`: x 2 x VanillaDiffuseMult on the cloud phase (RelightCloud and CloudPhase, so
  RelightCloudMulti's sun and both moons); `CloudMoonLight`: no Moonlight Strength factor, no extra alpha, saturation 1 unless Greyer.
  `Effect.hlsl`: lit smoke / mist that follows the scene light divides by BaseColorScale.x when it is above 1 (the emissive multiple).
  `SkySync.cpp` UpdateCombined: the ground's moon strength is `PhysicalSky::MoonHorizonVisibility` (the weather's Moon Glare visibility x
  smoothstep(-2, 3 deg)); it was smoothstep(-1, 3) without the weather.
- **S2** `Sky.hlsl` clouds: + cloud albedo x lum(Color::Ambient(DALC mean)) x the weather cloud colour's hue x "Sky Light on Clouds", added
  after the weather colour multiply; RelightCloudMulti skips its sky-view LUT term while S2 is on. The DALC mean, not IBL: IBL is not bound for
  the sky shader (documented approximation).
- **S3a** `UpdateCubemapCS.hlsl` `RemoveIblFeedback`: the captured colour minus albedo x (Masks.z - lum(DALC mean x DALCAmount x albedo)), i.e.
  the IBL share of the forward ambient; `DynamicCubemaps.cpp` binds the G-buffer albedo (kINDIRECT, t2) and masks (kRAWINDIRECT_PREVIOUS, t3).
- **S3b** `IBL.hlsli` GetIBLColor (the SKYLIGHTING && !INTERIOR overload): env term x lerp(1, skylighting, saturate(0.5 - 0.5 rayDir.z)) (callers
  pass minus the direction of interest). Every consumer (Lighting, composite, grass, distant trees, effects, fog, SSRT) goes through it.
- **S4a** `UpstreamEngineFixes.cpp` `sunBitsDistance`: max(fShadowDistance, uGridsToLoad / 2 x 4096 units) while RT sun shadows are drawn
  (`RayTracing::SunTracingActive`). CombineCS is unchanged: the extra objects read the RT-written mask; beyond the cascades only RT has data.
  Cost: more geometry takes the sun shadow bits (not measurable offline).
- **S4b** `Skylighting.hlsli`: `FarVisibilitySH()` = f(d) = 0.5 + 0.5 d.z (cosine-convolved 0.83 up / 0.5 sideways / 0.17 down), blended in over
  the volume's last 5 % (`getFadeOutFactorRaw`) and returned outside the volume instead of the full-sky SH; `getFadeOutFactor()` returns 1 while
  on. Lighting.hlsl and RunGrass.hlsl use the raw fade for the vertex-AO hand-off and skip the fade for the visibility. The per-class constant
  for LOD trees / objects is NOT done (the class is unknown in the shared sample; beyond the volume the baked vertex AO comes back through the
  raw fade instead).
- **S4c** (statistical far canopy darkening): deferred, no switch. It needs per-class LOD data that the LODOBJECTS path does not carry.
- **S5** The technique, from the user's logged permutations (`.github/configs/shader-validation.yaml`): both LOD land techniques are used, LODLAND
  (Lighting:Pixel:9000015, LODLANDSCAPE) and LODLANDNOISE (12000005, LODLANDSCAPE + LODLANDNOISE). Both already reach the LOD Blending gamma
  branch (the noise permutations define LODLANDSCAPE too); the real inconsistency is the noise / blend-ring multiplier (0.37-1.2, mean ~0.79).
  Fix in `Lighting.hlsl`: lodLandNoiseMultiplier and lodLandFadeFactor divided by their value at the noise mean (0.5), so the variation stays and
  the darkening goes; the generic direct diffuse uses `PhysLight::LodLandDirectMult()` (1/pi on LOD land when True PBR land was drawn and Linear
  Lighting is on; else VanillaDiffuseMult). No C++ log line: the logged yaml already answers which technique is used.
- **S6** `ExponentialHeightFog.hlsli` `GetVolumeEndColor`: S = (L_N - L_N-1) / (T_N-1 - T_N) from the integrated volume's last two slices (the far
  grid when it is on), the medium's source radiance at the volume's end (sun x phase x shadow, sky light, the weather top-up: group 1 included).
  It becomes the analytical and weather-layer colour beyond the volume (GetExponentialHeightFog, GetTakeoverFog). Without volumetric fog the
  cubemap colour path is off (the weather hue at physical brightness). The "off" path is the cubemap mode, as before.
- **S7** `DynamicCubemaps.hlsli` GetDynamicCubemap (forward): the DALC through Color::Ambient, and finalIrradiance = the raw cubemap (interior:
  EnvTexture; with Skylighting: no-sky + (sky - no-sky) x skylightingSpecular; else EnvReflectionsTexture), as group 2's composite path. No warm-up
  blend in forward (Lighting has no trust value); the old formula went black on a black cubemap too.
- **S8** Effect.hlsl: EstimateEffectDirectionalPart and the non-follow EffectShadows ambient go through Color::Ambient, the sun x VanillaDiffuseMult
  (was 0.5), the second IBL addition skipped. DistantTree.hlsl: Ambient(max(0, DALC)) in both branches, DALC x the tree's skylighting.
  DeferredCompositeCS ambient reconstruction: the real normal and no upward boost, as forward Lighting. RunGrass (x2), Effect (x2) and the
  volumetric fog: Linear Lighting's dirLightMult not indoors (`PhysLight::DirLightMultApplies`). Not done: WeatherFog::SunLightLinear (the weather
  layer is never active indoors) and the optional 45-60 m AO hand-off.

## S9 Reflection census (separate from Physical Lighting)

- `src/Utils/ReflectionCensus.{h,cpp}`, `package/Shaders/ReflectionCensusCS.hlsl`. `PerformanceOverlay`: setting `ReflectionCensus` (default on),
  checkbox "Reflection census with every saved frame (F12)" right below "Screenshot with every saved frame (F12)" in the overlay options'
  screenshot / frame-trace block; a summary line under the save message. `Deferred.cpp`: Poll + Dispatch right before the deferred composite.
- The save requests it; the next frame's G-buffer is classified (one pass in 16x16 groups with groupshared counts), copied to a staging buffer, read
  3+ frames later with DO_NOT_WAIT, and a `reflection_census` block is added to that JSON: shares (sky / no specular / smooth < 0.30 / semi /
  rough > 0.65), the 48d "needs a ray" share (importance >= 1/32, weighted), the takeover plan (smooth at full resolution, semi + rough at quarter
  resolution, 0.8-1.15 ms per million traced pixels, labelled an estimate), context (interior, rain, SSRT specular, distance limit, Specular Max
  Roughness) and, with SSRT specular, its outcomes: hit / miss-or-left-screen (SSRT writes 65536 for both) / beyond the limit / skipped by max
  roughness / not traced. No PNG. The census measures the frame after the saved one (the save happens at UI time). No Lighting or SSRT shader
  change.

## Retirements (user-approved addition; item 3 hair Kajiya-Kay withdrawn: untouched)

1. SSPLS Coverage debug view: removed from Lighting.hlsl (declaration, accumulation, overlay, the `!ssplsCoverageView` term). The SSPLS Enable bit 8 is
   no longer set; the Ray Tracing Debug View list skips "Point Lights: SSPLS Coverage" (the enum value is kept; a saved pick falls back to Off).
2. Character Wetness Legacy (pre-42c): in Lighting the `_wet` sample and decode, the GetWetness film strength, the Legacy Perlin film, the Legacy wet
   normal, the hair / gear Legacy arm and the `wetFilmInSkin && !skinWetNew` arm; in Skin.hlsli PerlinNoise / FBM / FBMFootprint / GetWetness and
   the original-film arms of the direct and indirect skin BRDF. C++: the WetSkin model combo and the Legacy UI removed, `IsOriginal()` always false,
   every saved model loads as Physical (logged), WetnessEffects EnableWetFilm / EnableWetDarkening always 1, Skin.cpp no longer loads or binds
   `_wet` (`_rfaos` kept). Kept: the generic wet arms at the remaining `!skinWetNew` sites for skin with Advanced Skin OFF (Wetness Effects' rain on
   vanilla skin, not Legacy). Left: the CPU legacy timers (skinPerGeometry.x/y) are still computed (unused). Behaviour: with Advanced Skin on but
   Character Wetness absent, skin gets no wetness (it was Legacy).
5. "Debug: Tint by Material Class": the Lighting block and the checkbox removed; the GPU value is written 0; the key still loads.
8. Hygiene: eyes are Vanilla Phong only (the GGX Gated / GGX Raw arms and the EyeDirectRoughness use removed); `Perf47p::On()` returns true (fxc drops
   the off arms; they only skipped work whose result is zero); `Skin::Fix49a()` returns true for Pore / Shading (the NoDirectAO bit, a real switch
   since group 4a, is still read); the Env Mask Apply Once off arm removed.
9. Procedural sun: Sky.hlsl GetProceduralSunGlow, the disc / replace block and the hide-glare block removed (the Sky Fixes vanilla-sun halo kept).
   C++: `proceduralSun` constexpr false, `sunAlignToVanilla` constexpr true (`if constexpr`), their keys ignored on load; sunDiskCos and
   sunGlowIntensity written 0; the Sun Look combo, Procedural Sun, Sun Disk Angular Radius and the procedural group removed from Celestials;
   `ApplySunLook` / `SunLook` removed.
10. `Common/Random.hlsli` perlinGradient: the 16-case switch became `static const float3 kPerlinGradients[16]` with the same literals in case order
   (bit-identical by construction).

## ini Versions (stage 1)

PhysicalSky 1-12-3, Skylighting 1-3-1, ImageBasedLighting 1-0-2, DynamicCubemaps 2-2-4, Skin 1-0-22, WetSkin 1-1-12, LODBlending 1-2-1,
VanillaFresnel 1-2-2, WetnessEffects 3-1-6, ScreenSpacePointLightShadows 1-1-5 (groups 1-7: EHF 1-6-3, SSGI 4-1-4, RayTracing 1-3-37, Upscaling
1-2-1). Hair Specular not bumped (item 3 withdrawn).

## Stage 1 verification

- Build: 0 warnings (C++). Commits: `05aad5855` (stage 1) + `fix(49h)` warning cleanup (below).
- Smoke (`tools/smoke49h-s1.ps1`, SE, 49g package layout + every wt-ui shader file): all logged permutations of the nine logged shaders
  (Lighting 523, Effect 1296, Water 615, Utility 438, Sky 26, Particle 12, DistantTree 9, BloodSplatter 4, RunGrass 3) plus 47 compute /
  image-space jobs: 2973 compiled, 0 failures.
- Warnings vs the 49g tree (same jobs, subsets of 547 + 249): three new warnings appeared and were fixed (GetVolumeEndColor and
  Skylighting::sampleNoBias "potentially uninitialized" -> single exit, initialised samples; SSPLS BudgetWeight X4008 after the hair-SSPLS
  arm became constant -> max(a_next, 1e-30) inside the already-guarded arm). After the fix the new tree has no warning the 49g tree lacks;
  it has fewer (the Skin pow X3571 and the procedural-sun X4000 went with the retired code). The X4714 on the no-ISL near fog scatter
  (groups 1-7) remains.
- Lighting cache keys (#line-stripped preprocess vs 49g): 0 of 523 identical — one full Lighting recompile (about 25 min on first launch),
  as planned. Every other shader that includes Random.hlsli / Color-adjacent includes (Effect, Water, grass, sky, distant trees, the
  compute passes) recompiles too (minutes).

# Stage 2: physical outdoor lighting + Histogram Auto Exposure upgrade

Per `specs/design-49h-stage2.md` with the coordinator decisions of 2026-11-20 (they win where they differ). No Lighting.hlsl, SharedData.hlsli,
Color.hlsli or PhysicalLighting.hlsli change (Lighting: 523 of 523 permutations preprocess-identical to stage 1, #line stripped).

## Toggles and menu locations (verified in DrawSettings)

F11 > Sky > Physical Sky > tab "Scene Lighting", under the "Physical Lighting" master, after "Small Lighting Fixes", before "Related (own
switches)"; all default on, all greyed out with the master off:
1. **Real Sky Ratios** (`physicalLighting.realSkyRatios`). Needs Override Directional Light (the direct light must be Physical Sky's).
2. **Physical Ambient** (`physicalAmbient`).
3. **Overcast From Measured Clouds** (`measuredClouds`). Off or no cube: weather-flag estimate.
4. **Clouds, Stars and Water Follow** (`cloudsStarsWaterFollow`).

Status lines under them: S in EV and the scene light vs the anchor (EV); cloud cover (measured / estimate) and the cloud in front of the
sun; R_amb, star scale, unlit smoke scale. Collapsed **Developer** node at the very bottom of the tab: Compression k (0.3), Overcast
Pass-Through kappa (0.25), Full Moon Sky / Airglow (25), Smoothing (1.5 s), Weather Hue Saturation Cap (0.6).

F11 > Post-Processing > Post Processing > pipeline row "Histogram Auto Exposure" > edit button (bars icon): first item **Exposure Mode**
(Auto (follows Physical Lighting) default / Classic / Physical) and a status line (scene EV, target, compensation, final exposure). Physical
shows Exposure Compensation, Dark Scene Compensation (alpha 0.6), Full Adaptation Above (-1 EV), Darkest Adapted Scene (-6.5 EV), Bright Scene
Boost (0.25, above +1.5 EV), Adapt Into Dark (3.5 s), Adapt Into Bright (0.8 s), Ignore Darkest % (10), Ignore Brightest % (5), Centre Weight
(0), Hold Small Changes (on), Purkinje (strength shared; Fade In -3 EV, Max -7.5 EV of this mode). Classic shows the old page unchanged.

Off = stage 1: master off (or each box off) -> S = 1, no DALC write, the user's IBL values; Auto exposure -> Classic with the master off.
Interiors and non-Physical-Sky worldspaces: S = 1, no DALC write, follow off (PhysicalSky::Reset's !allGood branch); the auto exposure stays
Physical in Auto (curve everywhere).

## Implementation (file:function)

- **S (Real Sky Ratios)**: `PhysicalSky::UpdatePhysicalScene` (end of PhysicalSky.cpp). Every 4th frame (and on snaps): 60 upper-hemisphere
  SkyRay directions with the sun, both moons at the real ratio (hue of the user's moon colour x lum(sun) x 2.5e-6 x `RealMoonPhase` x
  `MoonHorizonVisibility`), plus the physical airglow (weather night hue, zenith Lz = full-moon zenith sky / 25, horizon 2 Lz); direct sun x
  transmittance x sin(el) x smoothstep(-0.5, 0.5 deg); moons likewise (Secunda x0.67). Clouds: E_dir x T_c, E_sky = (1-c) E_clear +
  c kappa (blocked direct + E_clear) with a CIE overcast shape (sides 0.396). E_ref = clear sky, sun 30 deg same azimuth (cached ~4 s).
  S = (E_real / E_ref)^(k-1), clamped [1e-3, 2e5], smoothed in log over 1.5 s; snap on time skips (hours jump >= 0.01), sun-warp changes and
  after being inactive. Reset: `exposure = physScene.S` (the retired exposure variable) -> cbData.sunlightColor, moon glow, clouds, Sky Sync's
  light colours all get S. `MoonLightBase()` gives the real-ratio moon colour; `UpdateMoonData` glow strength 1 and real phase; disc scale =
  the old disc at exposure 1 x (moon now / user colour) (moon disc cap); `UpdateCloudData` real phase, no day fade, moon-on-clouds strength 1
  and saturation 1; `UpdateNightBaseLight` physical airglow x S (constant, fade 1; the Night Sky Base Light slider only enables it);
  `UpdateSkyFixes` no brightness factor (skyScale 1).
- **Sun/moon handover by elevation (41c) / twilight continuity**: `SkySync::UpdateCombined` under Real Sky Ratios: sun strength =
  smoothstep(-0.5, 0.5 deg) (SunResidual's 10% below the horizon dropped), moons = weather visibility x real phase, no MoonDayFade (the real
  ratio hides the moon by day). The direction pick (brightest, hysteresis, turn/fade handover) is unchanged; the twilight light itself comes
  from the physical sky (LUT + ambient) in the same S, so dusk is continuous.
- **Physical Ambient**: same function: six axis irradiances (+x -x +y -y +z -z; -z = 0, the bounce stays in IBL env) x VanillaDiffuseMult /
  PBR compensation (the direct light's units), smoothed 1.5 s, x S; per axis the weather hue (engine `Sky::directionalAmbientColors`, linearised
  with the ambient gamma; confidence saturate(lum x 255 / 8) toward the sky's own hue; saturation cap 0.6); encoded ^(1/ambientGamma);
  T = mean of six, R[c][j] = (a+j - a-j) / 2. `PhysicalSky::ApplyPhysicalAmbient` writes it into `smState->directionalAmbientTransform` at
  the top of `State::UpdateSharedData` (reflections, early prepass and main SharedData updates), caches the engine value whenever the
  transform differs from our last write, and puts it back once when switched off / indoors. IBL overrides at upload (`FeatureBuffer.cpp`
  lambda): DALCAmount 1, SkyIBLScale 0, EnvIBLScale 1. Volumetric fog: `ExponentialHeightFog.cpp` clears its hasIBL flag -> the DALC branch of
  SkyLightFrom (C++ only, no fog shader change). Unlit effects: `LinearLighting::ComputeUnlitSceneScaleWithPhysical` = physical ambient now /
  clear-sky anchor (clamped 0.05-1). S3a RemoveIblFeedback reads the uploaded (overridden) DALCAmount, so it subtracts what forward Lighting
  actually added.
- **Measured clouds**: `PhysicalSky::DispatchCloudCover` (from Prepass, after Cloud Shadows' EarlyPrepass copy) runs
  `PhysicalSky/CloudCoverCS.hlsl` (64 cosine-weighted taps of the occlusion cube -> cover; 5-tap cones at the sun / Masser / Secunda) into a
  4-float buffer, copied into a 3-deep staging ring and mapped with DO_NOT_WAIT (2-3 frames late). Used while fresh (< 60 frames) and the cube is
  current; else `WeatherCloudCover` (rain 0.95, snow 0.9, cloudy 0.7, pleasant 0.15, else 0.4, blended through transitions; T_c = 1 - 0.85 c).
- **Follow**: kPLFollow (bit 14 of horizonFixData.Flags) with the star scale in horizonFixData.AnchorOffset and R_amb in
  horizonFixData.Altitude (both padding since 47m). Sky.hlsl `PhysFollow::StarScale` on the HORIZFADE (star layer) colour; Water.hlsl
  `WaterAmbientFollow` on the body colour (refraction diffuse colour; the no-refraction colour). Star scale = Lz x S / (weather night zenith x
  Night Sky Base Light) (the stage-1 night base the stars were set against), clamped 0.05-20; R_amb = lum(physical DALC mean) / lum(linearised
  engine DALC mean), clamped 0.01-100. Clouds follow through items 1 and 2 (their direct light carries S, the S2 cloud ambient reads the DALC,
  which is physical with item 2).
- **Flags**: kPLRealRatios 11, kPLPhysAmbient 12, kPLMeasuredClouds 13, kPLFollow 14 (information; only 14 is read, through local constants
  in Sky.hlsl / Water.hlsl).
- **Auto exposure** (design B): `histogram.cs.hlsl` Classic path untouched inside `[branch] PhysMode == 0u` (same constants, same math; it
  now also writes SB[1] = SB[0], SB[2] = average, SB[3] = 1). Physical: bins over log2 L -15..+8 from the cbuffer, black into bin 1, optional
  centre weight; `PhysicalAverage`: 256-thread prefix scan, trimmed log mean (10%..95%), 0.2 s log EMA of the target, deadband smoothstep(0.10,
  0.35, |dEV|), asymmetric log adaptation (tau 3.5 s dark / 0.8 s bright; slew 1.5 / 3 EV/s), adaptation clamp [-9.5, +5] EV, compensation
  EC = -alpha softplus(EVref - ev) + beta softplus(ev - 1.5) on ev held at EV_min; SB[0] = 2^(ev - 3 - EC) (the divisor every consumer
  divides by), SB[1] adapted luminance, SB[2] filtered target, SB[3] 2^EC. adaptationSB 1 -> 4 floats. `ExposeColor` takes the Purkinje
  luminance separately (adapt.cs and Local Exposure's fold pass pass SB[1]). C++: snap 4 frames after loading / main menu, 1 frame on time
  skips and mode switches, first frame; hold while `UI::GameIsPaused`; `GetExposureParameters` returns a +-40 EV range in Physical (NR
  ToneCurveCS and the adapt clamp become no-ops, the curve is in SB[0]); Local Exposure's pivot = user EC x SB[3] (read back); readback ring
  for the status line and the F7 header.
- **F7 trace header**: `PhysicalSky::DescribeForTrace` adds the four boxes, S (EV), scene light vs anchor, cover, R_amb, star scale;
  `FrameTrace.cpp` adds the auto exposure line (mode, scene EV, compensation, exposure EV, alpha, darkest).

## Not done / deviations

- Sky weight (x0.5 at the far plane) in the auto exposure: skipped (the PP chain runs post-upscale without a matching depth; design [U]).
- Clouds' weather-colour part (cloudOriginalMix, 0 in the user's config) not scaled (PhysicalSky/Common.hlsli is included by Lighting).
- Real Sky Ratios with Physical Ambient off: the weather DALC is not scaled by S (works, but night shade is relatively bright then).
- No procedural-sun cloud transmission, no HDR sun brightness (coordinator: out).

## Unverified assumptions

- The engine refreshes `directionalAmbientTransform` before rendering and sets each Lighting draw's DirectionalAmbient from it (per-object
  ambient, e.g. actors, unknown). The write happens at every SharedData update, so a refresh between them would be overwritten again.
- `Sky::directionalAmbientColors[axis][0]` is the + side ([1] the - side), as the weather keyframes' max/min.
- Cloud Shadows' cube holds cloud opacity per camera-centred world direction (0 clear .. 1 opaque), as CloudShadows.hlsli samples it.
- Real phase curve values (crescent 0.025, quarter 0.09, gibbous 0.35) from Allen's lunar phase table (opposition surge included).

## ini Versions (stage 2)

PhysicalSky 1-12-4, PostProcessing 1-3-6, ExponentialHeightFog 1-6-4 (C++ only), WaterEffects 1-0-4 (Water.hlsl), SkySync 1-3-1,
LinearLighting 1-0-2.

## Stage 2 verification

- Build: 0 C++ warnings.
- Smoke (`tools/smoke49h-s2.ps1`, SE): every logged Sky (26) and Water (615) permutation, auto exposure histogram / average / adapt, Local
  Exposure setup / apply (fold and plain), CloudCoverCS, the volumetric fog scatter: 649 compiled, 0 failures; against the stage-1 tree (same
  jobs) no new warning (histogram.cs's X3203 at the box test predates 49h; the fog X4714 is the accepted groups-1-7 one).
- Recompile on first launch: Sky and Water shaders (Water: a few minutes), the auto exposure / Local Exposure / cloud cover compute
  shaders (seconds). No Lighting recompile.

# Package 49h

- Commits on `batch49h` (local only): `33f68c3cc` groups 1-7, `05aad5855` stage 1 + retirements + census, `95cbb1b6d` stage-1 warning
  fixes, `699d55d06` stage 2, `db43af8dc` packaging fix (the group-5 water switch was still drawn in Celestials as well as in Scene
  Lighting > Related; Celestials now shows a grey pointer line instead). kBuild `49h`.
- Zip: `D:\community-shader-development\dist-test\cs-aio-batch49h.zip`, 273,077,363 bytes, 386 entries (49g: 382).
- Guide: `D:\community-shader-development\dist-test\GUIDE-batch49h.md` (Chinese; install, first-launch recompile, how to go back, every
  default-on visual change, risks, 5 tests, full position table incl. retired items).
- Tools: `tools\pack49h.ps1` (intended-file list = git diff 490770416..HEAD under package/ and features/*/Shaders: 48 shader / ini files;
  every staged shader must have the content of the stage-2 smoke tree), `tools\sanity49h.ps1` (DLL = build, label, 20 new menu strings, two
  retired strings absent), `tools\smoke49h-s2.ps1`, `tools\iniver49h.ps1`.
- Diff vs 49g (pack49h.log):
  - NEW (4): `Shaders\Common\PhysicalLighting.hlsli`, `Shaders\ReflectionCensusCS.hlsl`, `Shaders\PhysicalSky\CloudCoverCS.hlsl`,
    `Shaders\Upscaling\NeuralRendering\StabilizeCS.hlsl`.
  - CHG shaders (26): Lighting, Effect, Water, Sky, RunGrass, DistantTree, DeferredCompositeCS, Random.hlsli, DynamicCubemaps.hlsli,
    UpdateCubemapCS, ExponentialHeightFog.hlsli, VolumetricFogCSCommon.hlsli, VolumetricFogLightScatteringCS, IBL.hlsli, PhysicalSky/Common.hlsli,
    HistogramAutoExposure adapt / common / exposure / histogram, LocalExposure localexposure.cs, RTAOCommon.hlsli, RTAOCompositeCS,
    contactAo.cs, SSPLS.hlsli, Skin.hlsli, Skylighting.hlsli.
  - CHG ini (18): DynamicCubemaps 2-2-4, ExponentialHeightFog 1-6-4, ImageBasedLighting 1-0-2, LODBlending 1-2-1, LinearLighting 1-0-2,
    PhysicalSky 1-12-4, PostProcessing 1-3-6, RayTracing 1-3-37, ScreenSpaceGI 4-1-4, ScreenSpacePointLightShadows 1-1-5, Skin 1-0-22,
    SkySync 1-3-1, Skylighting 1-3-1, Upscaling 1-2-1, VanillaFresnel 1-2-2, WaterEffects 1-0-4, WetSkin 1-1-12, WetnessEffects 3-1-6
    (all 45 = FeatureVersions.h).
  - CHG binaries: `SKSE\Plugins\CommunityShaders.dll` (= the build, sanity), `CommunityShaders.pdb`. No third-party DLL differs;
    `nvngx_dlssnr.dll` = the 49g copy (E67DEE209320CDAF).
  - Line ends: 3 files with content equal to 49g took 49g's bytes (LandscapeSeams.hlsli, RTSpecOcc.hlsli, RTSpecOccCS.hlsl); 12 changed files
    were given 49g's line-end style. Nothing only in 49g. Stray wt-ui\dist\*.7z deleted.
- Sanity: zip DLL = build (D35676…EFA0), label 49h present, 20 of 20 new strings present, "Procedural Sun" and "Tint by Material Class"
  absent.
- Full smoke after packaging (`tools/smoke49h-s1.ps1 -Mode compile`, SE, 49g layout + every wt-ui shader at db43af8dc): all logged permutations
  of the nine logged shaders plus the composite / cubemap / fog / SSRT / SSGI / RT / ISSAOComposite / census / NR jobs: 2973 compiled, 0
  failures. The stage-2 compute shaders (auto exposure, Local Exposure fold, CloudCoverCS) were compiled by smoke49h-s2.ps1 (0 failures).
