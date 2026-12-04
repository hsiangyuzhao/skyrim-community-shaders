> **⚠ 已标记为不靠谱（用户 2026-11-21）**：49h/49i/49j 的物理光照方案（S 压缩、Physical Ambient、Physical Brightness 实现）全部作废，物理光照将基于四层模型从 49h 之前的代码重做。本文只作历史参考，不要据此做判断或移植代码；其中的现象记录可参考，成因和方案需在新基底上重新核实。

# 49j — Physical Brightness (exposure model, design-exposure-model-2026-11.md steps 0–6)

Branch `batch49j` (from `batch49i` @ `7f7ec64ef`), worktree `wt-ui`, local only. kBuild `49j`. Brief: `specs/brief-49j.md`.

**中文摘要**：新增独立模块 "Physical Brightness"（物理亮度，`src/Features/PhysicalBrightness.*`，设置键 `physicalBrightness`，界面在
F11 → Sky → Physical Sky → Scene Lighting 标签）。总开关默认关（关 = 49h 之前的亮度：不乘 S、原版光源单位、Classic 自动曝光）。开时所有光源统一用
物理单位 × 预曝光 P；自动曝光按"物理亮度 ÷ P"测光并按夜间暗度曲线显示；Local Exposure 当作局部适应（最低可见度底线、逐像素夜视色）；
Lottes 色相保持；室内和非白名单世界空间也在模型里。49h 的 Physical Lighting 总开关改名 "Lighting Fixes"，只管 S3a–S8；S1/S2/Real Sky
Ratios/Physical Ambient/Follow 并入物理亮度。第 0 步的独立修复：探针按位移遗忘、多次散射 LUT 精度、月亮暗面、雨不带彩色、拟合权重。
Lighting 全量重编一次（第 6 步：地面反弹不被天空可见度遮挡、原版雾/雪地边缘光/人物补光 × 游戏颜色系数）。

File:line below are at the step-6 commit (see "Commits").

## Commits

| Commit | Step |
|---|---|
| `d8b31a226` | 0 independent fixes |
| `a4b34ee26` | 1 P plumbing |
| `c8240e6b0` | 2 vanilla reference, relative tint, weather brightness |
| `d074a0982` | 3 local adaptation, night vision |
| `e4666e4a7` | 4 hue-preserving Lottes |
| `1e1433c8a` | 5 interiors, other worldspaces |
| `a7b0d8baf` | 6 Lighting batch: ground bounce, game-colour factor in Lighting / blood / snow SSS |
| `1837be59b` | kBuild 49j, ini Versions (PhysicalSky 1-12-6, DynamicCubemaps 2-2-6, PostProcessing 1-3-8; 45 of 45 = FeatureVersions.h) |

## Step 0 — independent fixes (design §9)

- **9-1 probe forget by displacement** (`UpdateCubemapCS.hlsl` BounceEstimate / HistoryRescale / out-of-view block; `DynamicCubemaps.cpp`
  UpdateCubemapCapture). Out of view, r = sideways offset of the stored point from the texel direction / its distance (positions are rebased to
  the camera every capture, ×0.001 units); r 0.3→0.8 blends to the estimate 0.2 × (DALC at −dir + 0.5 × directional light × VDM × N·L). Not
  written back: coming back restores the texel. The 49i time decay (exp(−dt/3 s), black) is gone. Gate: physical ambient in effect and "Probe
  Forgets Out-of-View Light" (now a Physical Brightness setting).
- **9-2 multiscatter LUT** (`LutGen.cs.hlsl` kMsLutScale, LUTGEN 1 loop; `PhysicalSkyModel.cpp` BuildMs): stored × 2^14 (fp16), read × 2^−14,
  64 directions (8×8, `[loop]`). CPU replica: same direction count, ToHalf(out × 2^14) / 2^14. Pre-existing difference kept: the CPU MsAt
  uses TrLutUv while the GPU uses MsLutUvPlanet with Sky Precision.
- **9-3 earthshine** (`PhysicalSky.cpp` UpdateMoonSky planetshine; `Sky.hlsl` MoonSky::PlanetshineRatio and the fill block): value =
  strength/0.1 × (1 − picture phase) × night; the dark side is opaque (saturate(4 × value)), edge smoothstep(0.955, 0.975), grey = lit disc
  (vertex colour × DiskScale × picture mean 0.26) × 1e-3 × value × markings (the picture's own unlit-side colour / 0.26, half strength) × limb.
  Source of 1e-3: astronomy order of magnitude (earthshine 1e-3..1e-4 of the lit side), not code. Tooltip updated.
- **9-4 Rain Without Colour** (`Particle.hlsl` ENVCUBE: texture rgb → its luminance; flag `PhysLightFlags::kPLRainNoColour` = bit 15, set in
  PhysLightingFlags independent of every master). Setting `rainNoColour` (default **on**). F11 → Sky → Physical Sky → Scene Lighting →
  "Related (own switches)" → 2nd item (after "Sun Highlight on Water Follows the Atmosphere").
- **9-7 short term** (`PhysicalSky.cpp` FitAmbientChannel): weight × (1 − 0.75 × max(−n.z, 0)); tooltip states the form's limit at dusk.
- **9-8**: in step 0 S2 was gated on physical ambient; from step 1 S2 belongs to Physical Brightness only (no mixed state possible).

## Step 1 — P plumbing (design §3)

Module `PhysicalBrightness` (`PhysicalBrightness.h/.cpp`). `BeginFrame` (`PhysicalBrightness.cpp:99`, called first in `State::Reset`) decides the
scene (None / OutdoorPhysical / OutdoorVanilla / Interior) and P for the whole frame:
- L_a from the auto exposure's readback slot [1] when it is in Physical Brightness mode (readback slot mode stored per copy,
  `HistogramAutoExposure` readbackSlotPhysical), else a CPU estimate. P = 0.18 / L_a with the auto exposure; without it P = 0.18·2^dK / L_a
  (the eye runs on the CPU: deviation from design §5.1 "P fixed", so nights are not black with AE off). Clamp 2^−20..2^14.
- **P Wobble Test** (Developer, not saved): P × 2^sin(2πt/4 s). Deviation: a smooth sine instead of ×2 steps once per second, because every
  temporal history (DLSS, SSGI, volumetric fog, SSRT) would flash on a step without a path being missing; the sine's rate (≈1.6 EV/s) is
  near the auto exposure's own slew limit.

Paths (design §3.2 rows; verification by a read-only agent plus my reads):
- 1–6 Physical Sky (`PhysicalSky.cpp` Reset / UpdatePhysicalScene): S = P × sunLux / lum(sun colour) × weather factor (no compression,
  `:3027`); the direct light colour / (π × VDM) (`:1848`); clouds' light / (π × VDM) so S1's ×2×VDM ends at 2/π (`:1576`); ambient
  toShader = Sky Ambient Strength / π; moons, airglow, LUTs via S. Override Directional Light forced on.
- 7 interior DALC: step 5. 8 lamps: pointLightMult = Lamp Strength × calLamp × P / (π × VDM) (FeatureBuffer, in-world uploads only);
  Linear-flagged LLF lamps: fade × the same (`AdjustLight`, LightLimitFix both fill sites). Agent finding: every point-light consumer uses
  Color::PointLight, so pointLightMult reaches them linearly (engine 7-light, Effect, grass, water, RT reflections, fog local lights).
- 9 emissive: emitColorMult = glowmapMult = strength × calEmissive × min(P, 2^14 / (4 × calEmissive)).
- 10–12 effects (`Effect.hlsl` EffectScene::Brightness / SelfLitScale; LinearLighting Prepass): flags 1|2|4|8 forced; the lerp(selfLit,
  lit, influence) self-lit part × (fire: calFire × min(P, cap) in EffectScenePad.x; others: the game-colour factor); 1 for MULTBLEND and for
  !InWorld draws. Multipliers become art (Fire and Magic Strength; lit/unlit 1). Not done: MinEffectMult floor (EffectNormalization, user off).
- 13 precipitation (`Particle.hlsl`): × horizonFixData.Altitude when bit 14.
- 14 stars: AnchorOffset = Lz × S / stage-1 night base (clamp widened 1e-6..1e6). 15 moon disc: MasserDiskScale = calMoonDisc / 0.26 ×
  min(P, cap) (`:1169`).
- 16 vanilla sky pieces (`Sky.hlsl` PhysFollow::VanillaScale): vanilla dome + dither, sun / glare quads, clouds without the physical relight,
  moons outside the physical sky, the additive yyy term on relit clouds; cloudOriginalMix × factor (C++).
- 17/19/20 water (`Water.hlsl` GameColourFactor): body colour, fallback ReflectionColor, all three fog colours; clamp 100 removed.
- 20 vanilla fog: route a (write sky fog colours from C++) **not verifiable** (the engine copies them into BSFogProperty, whose layout is not
  in CommonLib; when is unknown) → shader route: Effect / Water / ISSAOComposite in step 1, Lighting in step 6.
- 21 volumetric fog weather colours × factor^(1/fogGamma) (`ExponentialHeightFog.cpp`); fogSkyLight follows S.
- 22 cubemap history: ProbeForget.z = P / P at the chain's last capture; reset when the model switches on/off.
- 24/25/26/27: no change (from the frame / follow the light colour; VL colour is the linear direct light under PB).
- 29: menus and item previews excluded (FeatureBuffer a_inWorld, Effect InWorld).
- AE "Physical Brightness" mode (`histogram.cs.hlsl` PhysicalAverage; `common.hlsli`; `HistogramAutoExposure.*`): histogram of luminance/P over
  log2 −18..+16, median, winsorize at median + W (3 EV), dark trim 5 %, same temporal response as 49h (0.2 s prefilter, τ 3.5/0.8 s, slew
  1.5/3 EV/s, deadband, snap/hold), dK as design §2.2.2 on the GPU, SB[0] = L_a·P·2^−dK, SB[1] = L_a (cd/m²), SB[2] target, SB[3] = 2^dK.
  49h's Physical mode and the Exposure Mode combo are retired (saved key ignored). "Keep Adapting" skips the loading-screen snap.
- **COD Bloom input clamp** (`bloom.cs.hlsl` InputClamp, CB 16 → 32 bytes): luminance clamped at 64 (after exposure) while PB is on.
  Deviation (addition): the design keeps P_cap = 2^14 / L_max for precision only; a real-unit moon or flame at 2^14 in the buffer floods the
  wide-blur bloom. The clamp is after the exposure, so it is P-invariant.
- 49h master "Physical Lighting" → **"Lighting Fixes"** (same key `physicalLighting.enabled`), gating S3a–S8 only.

## Step 2 — calibration, vanilla reference, Night Darkness, tint, weather brightness (design §2.2.5, §4, §7)

- `ComputeVanillaReference` (`PhysicalBrightness.cpp:555`): L_v = 0.18 × (mean decoded game ambient (Sky::directionalAmbientColors,
  ambientGamma) + sunlight colour (skyColor[kSunlight] = index 4; the design's "[17]" is the array size) ^lightGamma × VDM × 0.5 × (1 − cover));
  day = the weather's kDay keys, blended like the game. dK_vanilla = clamp(log2(now/day), −8, 0) → AE PhysKeyVanilla.
- Weather Brightness Strength: factor (A_w / A_phys)^s, A_w = L_v(day) / clearDayReference (0.12), A_phys = physical light with/without
  clouds (`PhysicalSky.cpp:2992`), clamp 1/16..4, smoothed; multiplies S. Default **0.5** (design left it to the user).
- Weather Tint Strength (`:3046`): ambient hue = physical hue × (weather ambient hue / weather sky hue (0.5 upper + 0.25 lower + 0.25 horizon))^t,
  per direction; black has no hue (weight lum/1e-4). Saturation cap 0.6 kept. Clouds: same rule in Sky.hlsl S2 on the physical ambient rgb.
  Fog keeps the weather's own colour (not done: fog relative to the horizon colour).

### Calibration table (Developer sliders; sources)

| Constant | Value | Source / reasoning |
|---|---|---|
| sunLux | 1.28e5 lux | solar constant 1361 W/m² × ~94 lm/W (sun above the atmosphere; the sky model applies transmittance) |
| calLamp | 8 lux per lamp unit | F6 census (25 files, Oct 2026): fixture median c^1.8 × fade = 0.286, × 0.75 at r/2 = 0.21; a 150 lm torch (12 cd) at r/2 ≈ 2.5 m gives ~1.9 lx → 8.9; rounded to 8. A torch at 2.5 m ≈ 8× full-moon illuminance |
| interior ambient | game ambient × calLamp / (π × VDM) | same units as the lamps: the game's own lamp : ambient ratio is kept (typical 0.03 decoded → ~0.9 lx) |
| calEmissive | 10 cd/m² per unit | real lit windows 10–50 cd/m²; the low end because the game's emissives also cover small glowing objects |
| calFire | 200 cd/m² per unit | real flames 1e3–2e4; chosen low so default fire is bright white-orange, not a bloom flood (art slider) |
| calMoonDisc | 2500 cd/m² | full moon mean luminance; picture mean 0.26 (Sky.hlsl PlanetshineGrey) |
| calSunVanilla | 1e5 lux per unit | vanilla clear noon sun colour^1.8 ≈ 1 |
| calAmbientVanilla | 1e4 cd/m² per unit | clear-day sun : ambient ≈ 6 : 1 with vanilla day ambient ≈ 0.5 decoded |
| clearDayReference | 0.12 | 0.18 × (0.53 + 0.13): a typical vanilla clear-weather day key (estimate) |
| s, L_full, β, L_bright, W, trim | 0.30, 64 cd/m², 0.15, 2000 cd/m², 3 EV, 5 % | design §2.2 |
| bloom clamp | 64 | after exposure (display white ≈ 1–8) |
| P_cap | 2^14 / (4 × cal) per emitter class | design §3.4 |

## Step 3 — local adaptation and night vision (design §5.2–5.4)

`localexposure.cs.hlsl`, `LocalExposure.*`, `PostProcessFeature::EnabledOverride`, `PostProcessing.cpp` (3 sites use EffectiveEnabled):
Local Exposure runs while PB is on and Local Adaptation Strength > 0 (its own checkbox is ignored then); Strength = that slider, Highlight
Contrast ≤ 0.6 from +1 EV; pivot 0.18 × SB[3] on the GPU (t4, also without the fold); Minimum Visibility: the displayed base is lifted to
log2(f × 0.18) + dK_vanilla, ≤ 4 EV, not for sky pixels (render-resolution prepass depth at t5, UV × ConvertToDynamic(1,1), far plane =
sky; the UV scale under DLSS is an assumption); without Local Exposure the AE applies max(dK, log2 f + dK_vanilla). Night vision: L =
exposed × SB[1] / (0.18 × SB[3]); rods = 1 − smoothstep over log10 0.005..5 cd/m² of the local base; Cao shift fed L × pupil area (d = 4.9 −
3 tanh(0.4 log10 L_a) mm); desaturation toward a bluish grey (0.86, 0.96, 1.25), strength = Night Vision Colour. Only while Local Exposure
runs (deviation: no night vision without it). The AE's global Purkinje is off in PB mode.

## Step 4 — display (design §6.2)

`colorgrading.cs.hlsl` LottesFilmic: hue-preserving form (curve on max(R,G,B), × curve/N, toward white over 70–100 % of the peak) baked into
the LUT, flag in ColorCB cinematic.w (the shader never read it). One curve evaluation: two overflowed fxc's stack in the HDR LUT variant.
Deviation: a switch on the PB page ("Hue-Preserving Tone Curve", default on while PB is on), not a new Tonemapper entry. HDR page untouched.

## Step 5 — interiors and other worldspaces (design §5.1, §9)

Interiors: game ambient × interiorAmbient × calLamp × P / (π VDM) written as engine transform × k^(1/γ) (`ApplyPhysicalAmbient`,
`PhysicalSky.cpp:3223`), the game's directional light (Interior Sun) in lamp units (directionalLightMult); game-colour factor = the same k;
reference from the interior ambient vs the last exterior day. Other exteriors: sun × calSunVanilla / (π VDM) × P, ambient × calAmbientVanilla
× P, vanilla sky / fog / water / rain × k. CPU L_a estimates per scene.

## Step 6 — Lighting batch

- Ground Bounce out of the sky-visibility occlusion (`Lighting.hlsl` before applySkylighting; `DeferredCompositeCS.hlsl` dalcPart): bounce
  rgb (rho E_h / π × P on a downward face) packed as halves in physSkyData._pad5 (r, g) and physSkyExtData.SunGlowIntensity (b | tint); the
  clouds' sky hue moved to physSkyData.sunDiskCos (halves). `PhysicalLighting.hlsli` GroundBounce / GameColourFactor.
- Lighting fog colour, snow rim light, character light × the game-colour factor; BloodSplatter FLARE × factor; ISSnowSSS dark colour × factor
  and its luminance weight in factor-normalised units.
- No new `#if` blocks in Lighting.hlsl; SharedData / Color structs unchanged (only fields no shader read are reused, Sky / Lighting read them
  by their existing names).

## Not done / known risks

- Water SunColor (engine constant) is assumed to be the Sky Sync light: if the sun glint on water pulses in the wobble test, it is not.
- Temporal histories (SSGI, volumetric fog, DLSS) are not rescaled (design §3.3); DLSS preExposure stays 1.
- Fog relative tint; optional SH ambient channel (brief: skipped); DLSS preExposure toggle.
- Engine imagespace sunlight scale still multiplies the direct light (as before).
- Calibration values are first estimates: lamps / emissive / fire are adjustable on the page.

## Verification

- Build: `cmake --build build/ALL --config Release`, 0 warnings (every step).
- Targeted smoke per step (`tools/smoke49j.ps1`, SE, base = `cs-aio-batch49i.zip` Shaders, new = base + every wt-ui shader): 0 failures.
  Step 4: the first hue-preserving form crashed fxc (stack overflow, exit 0xC00000FD) in the HDR LUT variant; rewritten with one curve
  evaluation.
- Full smoke before the final commit (3019 jobs: all logged permutations of Lighting, Effect, Water, Sky, Particle, Utility, RunGrass,
  DistantTree, BloodSplatter, plus composite, cubemap, fog, SSRT, SSGI, RT, ISSAOComposite, census, NR, Physical Sky LUTs, cloud cover,
  auto exposure, Local Exposure, COD Bloom, colour grading): 0 failures. New warning found and fixed: PhysLight::GroundBounce X4000 (single
  exit). Every other warning predates 49j (checked against the base tree: ShadowSampling X4000, Water GetWaterSpecularColor X4000,
  histogram X3203, ShadowAccum X4000, colour grading X3556 / X3571, Lighting X3206 / X3595, SSRT X3203 / X3557, the fog X4714).
- Package: `D:\community-shader-development\dist-test\cs-aio-batch49j.zip`, 273,121,210 bytes, 386 entries; DLL = build, label 49j, new menu
  strings present, "Exposure Mode" gone (`tools/sanity49j.ps1`); nvngx_dlssnr.dll = the 49i copy (E67DEE209320CDAF); only the intended
  shader / ini files differ from 49i (`tools/pack49j.ps1`, log `tools/pack49j.log`); stray .7z deleted.
- Lighting: one full recompile on first launch (PhysicalLighting.hlsli and Lighting.hlsl changed).

- Full smoke after packaging (same 3019 jobs on the packaged shader tree, `tools/smoke49j-full-post.log`): 3019 compiled, 0 failures; only the pre-existing warnings listed above (the GroundBounce one is gone).
