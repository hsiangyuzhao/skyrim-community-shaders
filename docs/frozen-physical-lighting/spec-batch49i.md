> **⚠ 已标记为不靠谱（用户 2026-11-21）**：49h/49i/49j 的物理光照方案（S 压缩、Physical Ambient、Physical Brightness 实现）全部作废，物理光照将基于四层模型从 49h 之前的代码重做。本文只作历史参考，不要据此做判断或移植代码；其中的现象记录可参考，成因和方案需在新基底上重新核实。

# 49i

Branch `batch49i` (from `batch49h` @ `db43af8dc`), worktree `wt-ui`, local only. kBuild `49i`. Brief: `specs/brief-49i.md`.
File:line below are at `7f7ec64ef` (HEAD of the branch at packaging).

## Commits

| Commit | Item |
|---|---|
| `f3416d4dd` | 1 auto exposure constant buffer layout |
| `c144bee48` | 2 RT point-light shadows: Smooth Hard Edges / Steady Edges |
| `dc783ddbf` | 3 Physical Ambient ground bounce, direction fit, readouts, Env IBL Scale override removed; 7 / 8 IBL page |
| `a00c60699` | 4 S1 lit-smoke cap without BaseColorScale |
| `362f0ab3d` | 5 S6 far-end fog colour texture |
| `49e8aa87e` | 6 bounce probe: sky = no bounce, out-of-view fade |
| `8f2a470bb` | 3c Accurate Ambient Directions default off |
| `7f7ec64ef` | kBuild 49i, ini Versions |

## Items

### 1. Auto exposure (C++ only)
- Root cause (verified): NOT the Classic adaptation range. `HistogramAutoExposure.cpp` GetExposureParameters already returns +-40 EV in Physical mode
  (49h `:416-418`), so the clamp in `exposure.hlsli:86` is a no-op there. The real bug: `common.hlsli` declares `float pad[3]` before the Phys*
  fields; HLSL packs each cbuffer array element in its own register, so the array occupies bytes 48-84 and PhysMinLogLum sits at 84 (fxc /Fc
  listing of histogram.cs.hlsl: PhysMinLogLum 84, PhysMode 92, PhysFlags 160). The C++ struct had `float pad[3]` at 36-48 (Phys* from 48,
  `static_assert(sizeof == 128)`). Every Phys* value was read 9 floats early: PhysMode = bits of PhysSlewBright (3.0, non-zero, so the
  Physical branch ran), PhysAdaptMinEV / MaxEV / Alpha / EVMin / Beta read past the 128-byte buffer (0). In `histogram.cs.hlsl` PhysicalAverage
  the adapted value is then clamped to [log2(0.125) + 0, log2(0.125) + 0], ev = max(0, 0) = 0, compensation 0: SB[0] = 0.125 always, a fixed
  exposure of 0.18 / 0.125 (+0.53 EV) with no adaptation and no Dark Scene Compensation.
- Fix: `HistogramAutoExposure.h:110-111` padAlign[3] + padHlslArray[9]; offsetof asserts `:137-141`, size 176. The "Now" line / F7 report the
  exposure actually applied: `HistogramAutoExposure.cpp:50-58` (clamp by the range in effect, compensation in effect, stored at `:508-510`).
- No switch (a layout bug). A/B: Exposure Mode Classic vs Auto.

### 2. RT point-light shadow edges
- Mechanism (from the code; the visual symptom is the user's report): the running variant is PL_FIX + PL_CLEAN (Noise Fix and Clean Shadow
  History fixed on since 48o, `RayTracing.cpp` FinishPointLights). Stable Penumbra filters a slot only where its 3x3 disagrees or its history is
  partial; a pixel whose 3x3 agrees gets the 0/1 value and the history clamp `m +- max(2 sigma, 0.05)` (`PointDenoiseCS.hlsl` history blend)
  snaps it; with the camera jitter the 1-spp edge moves up to half a pixel per frame, so edge pixels alternate between snapped and filtered.
  The 2-px Poisson pass rounds 12 taps to whole pixels with a per-frame rotation. For close blockers the formula radius is < 1 px, the
  2 px minimum dominates, which is why Light Size 3 -> 8 changed nothing.
- Fix (`PointDenoiseCS.hlsl`): constants `:136-155`; 5x5 block `:535-608` (only for Stable Penumbra slots, not on a moving receiver, where
  the 3x3 disagrees or the history is partial); neff `:764-767`; Steady band and weight `:804-826`.
  - Smooth Hard Edges (flag 16384): 5x5 with lit and blocked samples and FixPointRadius <= 2.5 px -> spatial = fixed 5x5 Gaussian (sigma 1 px,
    plane-weighted), no Poisson pass / probe for that slot.
  - Steady Edges (flag 32768): on such edge pixels the clamp = 5x5 Gaussian mean +- max(2 sigma of it, 0.25), static weight 0.1. Clean Shadow
    History's strong-change rule still overrides (history > 0.5 from the 3x3 mean -> 3x3 clamp, weight 0.35).
- C++: `RayTracing.h` settings PointSmoothHardEdges / PointSteadyEdges (default on), keys PointSmoothHardEdges / PointSteadyEdges, F7 keys
  point_smooth_hard_edges / point_steady_edges; flags only with the noise-fix variant (`RayTracing.cpp:5920-5925`); UI `:9152-9165`.
- Cost: not measurable offline. Static: PL_FIX,PL_CLEAN variant 5241 -> 5687 instruction slots (+8.5 %, includes the branches not taken).
  The 5x5 (25 x depth / ids / visibility loads) runs only on edge / partial-history pixels; on hard edges it replaces the 12-tap Poisson pass
  and the 12-tap probe. Estimate (inference): a few % of the denoise pass, far below 5 % of trace + denoise. F7 column pl_denoise_ms reads it.

### 3. Physical Ambient
- (a) Ground Bounce (`PhysicalSky.cpp:3013-3035`): bounce = albedo x (horizontal direct sun / moons through the clouds + sky on an upward face
  after clouds), added as albedo E_h (1 - n.z) / 2 (down 1, sides 1/2, up 0). Albedo = settings.groundAlbedo (0.2; no slider), toward 0.7 by
  Dynamic Snow's accumulated snow at the player (`GroundBounceAlbedo`, `:3157`). With Real Sky Ratios off the sun alone is used for the bounce
  (direct[] is not filled there in 49h). The bounce does not enter E_real / S (it is not on the up axis). Switch `groundBounce` (on).
- (b) `FeatureBuffer.cpp:60-68`: EnvIBLScale no longer forced to 1 (DALCAmount 1 / SkyIBLScale 0 kept).
- (c) Evaluated. The ambient is now computed at 26 normals (6 axes in engine order, 12 edges, 8 corners; `FitNormals`, `AddToNormals`,
  `OvercastShape` reproducing 49h's axis shape); the diagonals take the weather hue blended from the axes by n_axis^2. Offline test (synthetic
  clear sky, the real 60-direction integration, ambientGamma 1.8; scratchpad `s49i\fit\fit.cpp`): the 49h encoded-space construction errs
  +17..+30 % up and -18..-29 % on the shaded side WITHOUT a bounce (the shape 0 below / large above is not representable by
  pow(linear, 1.8)); WITH Ground Bounce 2-7 % (sun 60 / 30 deg), 15 % at sun 5 deg. A Gauss-Newton fit in decoded space (`FitAmbientChannel`)
  did not lower the largest error. So the error was the missing bounce; the fit is kept as "Accurate Ambient Directions (experimental)",
  default OFF; the readout shows both errors in game.
- (d) Readouts on Scene Lighting (`PhysicalSky.cpp:2415-2440`): "Sky / direct on a horizontal surface" (sky after clouds / direct after
  clouds, unscaled); "Ground bounce: albedo"; "Ambient direction error"; "CPU sky vs the IBL sky probe" = CPU sky irradiance on an upward face
  x S / pi vs IBL.hlsli GetSkyDiffuseIBL(-up) evaluated on the CPU (`IBL.cpp:267`, the SHHallucinateZH3Irradiance port) from an async
  readback of DiffuseSkyIBLTexture (`IBL.cpp:210`, every 8 frames while the readout is drawn, DO_NOT_WAIT).

### 4. S1 lit-smoke cap (`Effect.hlsl:1168-1170`, `:1198-1204`)
- Verified: `BaseColorScale.x` enters the colour only in the GrayscaleToColor branch (`baseColor.xyz = Color::Effect(baseColorScale * lookup)`,
  inside the pow 1.8 of Color::Effect with Linear Lighting) and the membrane path; the 49h division (`baseColorScale > 1.0` -> baseColor /=
  scale) therefore left scale^0.8 in the grayscale path, divided a colour that never contained the scale in the plain path, and switched on at
  1.0. If the scale is animated (inference: emissive-multiple controllers on fire smoke, not visible in our code) the division injects it.
- Engine premultiply: NOT determinable from our code. CommonLib `BSEffectShaderMaterial` holds baseColor (0x48) and baseColorScale (0x6C)
  separately; our C++ never fills the BaseColor / BaseColorScale constants (`ShaderCache.cpp:990-991` only maps the names to registers); the
  engine's effect-shader setup that does is not in our code.
- Fix: no division; for followLit effects with S1: `lightColor = min(lightColor, propertyColor * saturate(baseColor.xyz))` (never brighter
  than a lit matte surface with albedo <= 1; only lowers, no per-frame material constant). Partly self-lit lit smoke (Lighting Influence < 1)
  ends at the matte brightness too (night mountain clouds). Switch = S1 itself (user has it off).

### 5. S6 far fog (`VolumetricFogIntegrationCS.hlsl:1-13, 54-60`; `ExponentialHeightFog.hlsli:24-26, 257-299, 316-324, 398-405`;
`ExponentialHeightFog.cpp` volumeEnd / volumeEndFar, u1 of the integration, PS t24 `:626-632`, `volumeEndUseFar` `:1142`)
- Root cause (verified in code): 49h derived the far-end colour as (L_N - L_N-1) / (T_N-1 - T_N) from the fp16 integrated volume (a small
  difference of large fp16 values) behind a hard dT > 1e-4 test.
- Fix: the integration writes scattering / extinction of the last layer (fp32) and a smoothstep weight on that layer's optical depth
  (0 .. 1e-3) to an RGBA16F 2D texture per grid; consumers lerp(analytical colour, end colour, weight). Consumers: Lighting, Effect, Water,
  ISSAOComposite (all through the hlsli). t24: no `register(t24)` anywhere else in package/ or features/, no PSSetShaderResources(24) in src/
  (fxc would reject an overlap inside a shader). The old path is gone (switch = S6 itself; user has it off).

### 5b. Mountain-cloud mosaic edges (not fixed: cause not confirmed in code)
Candidates, from code read:
1. Volumetric fog Upsample Jitter (user 1.0) on effects: `SampleVolumetricFog` jitters the lookup by up to one froxel per pixel per frame
   (IGN); the far grid is 64 px froxels; distant clouds use the last slice. For a transparent effect DLSS may not average it.
   Discriminator: Lighting > Exponential Height Fog > "Volumetric Fog" > Advanced > Upsample Jitter 1.0 -> 0 (or Enable Volumetric Fog off).
2. The effect's second output `psout.Normal = float4(shadowVariance, ...)` (`Effect.hlsl:1339`), shadowVariance from ddx/ddy (2x2 quads,
   `ComputeShadowVariance`). Which render target the engine binds there for effects is not visible in our code; the DLSS reactive mask is
   built from kTEMPORAL_AA_MASK as `x * 0.1 + y` (`EncodeTexturesCS.hlsl:77`). If that target is the TAA mask, the reactive hint is 2x2-blocky
   over shadowed cloud parts (inference). Discriminator: Display > Upscaling: DLAA / another preset (no switch exists for the mask).
3. Alpha test / soft-particle cut: `discard` at `alpha * fogMul.w < AlphaTestRefRS` uses the alpha before Linear Lighting's effect alpha gamma
   (1.8); soft particles at `baseColor.w - 0.003`. Discriminator: Lighting > Linear Lighting > Effect Transparency Gamma 1.8 -> 1.0.
4. Texture (DXT 4x4 blocks / low mips at distance): not code; discriminator: none in-game except a texture mod.

### 6. Bounce probe (`UpdateCubemapCS.hlsl:81-83, 124-133, 161-167`; `DynamicCubemaps.h` ProbeForget; `DynamicCubemaps.cpp:385-399`)
- Verified: the plain capture skips sky pixels (`depth != 1.0`); out-of-view texels keep Raw x distanceFactor until a load clears them;
  `InferCubemapCS` fills alpha < 1 texels from coarser mips (x 1.5^mip brightness).
- Fix (plain capture only, while Physical Ambient is in effect and the switch is on): sky in view -> (0, 0, 0, 1) in Raw and the capture
  (position 10 km out); out-of-view texels' colour x exp(-dt / 3 s) per capture (alpha kept). distanceFactor (peak at 1 km, 0 at 2 km)
  unchanged: torch-lit surfaces are near (< 0.3 km, factor <= 0.46), the peak is not what keeps them. (c) "only sun / moon / sky radiance"
  deferred: MAIN holds every light summed; the G-buffer has no separate direct-sun term to rebuild it from.
- Side effects: glossy reflections of the sky under cover are darker (composite exterior: no-sky + (sky - no-sky) x skylightingSpecular, with
  no-sky now black toward the sky); the bounce in a direction changes within 3 s after it leaves the view.
- Switch: Physical Ambient > "Probe Forgets Out-of-View Light" (key probeForget, on).

### 7 / 8. IBL page (`IBL.cpp:35-85`)
Order: (pointer line), Enable Diffuse IBL, Diffuse IBL Scale, Env IBL Scale, Sky IBL Scale, Diffuse IBL Saturation, Env IBL Saturation, Sky IBL
Saturation, DALC Amount, then as before (Enable Interior ...). Sky IBL Scale / Saturation and DALC Amount disabled with the grey note
"Taken over by Sky > Physical Sky > Scene Lighting > Physical Ambient" while Physical Ambient is in effect (PhysicalAmbientActive: outdoors).
Saved keys unchanged.

## Menu locations (verified in DrawSettings)
- F11 > Ray Tracing > Point Light Shadows > Point Lights > Advanced (closed): ... Non-RT Casters: RT Caster Contact Length, Close-Contact Shadows on
  Characters, **Smooth Hard Edges**, **Steady Edges** (last; then the Diagnostics tree).
- F11 > Sky > Physical Sky > Scene Lighting: Real Sky Ratios, Physical Ambient, indented: **Ground Bounce**, **Accurate Ambient Directions
  (experimental)**, **Probe Forgets Out-of-View Light**; then Overcast From Measured Clouds. Readouts: grey lines after Clouds, Stars and Water
  Follow (after the R_amb line).
- F11 > Post-Processing > Post Processing > Histogram Auto Exposure (edit button): Exposure Mode, the "Now" line.
- F11 > Lighting > Image Based Lighting: see 7 / 8.

## ini Versions
PostProcessing 1-3-7, RayTracing 1-3-38, ImageBasedLighting 1-0-3, PhysicalSky 1-12-5, ExponentialHeightFog 1-6-5, DynamicCubemaps 2-2-5
(45 of 45 = FeatureVersions.h after install). Effect.hlsl: core (no ini).

## Verification
- Build: 0 warnings (three builds).
- Lighting preprocess vs 49h (#line stripped, `tools/smoke49i.ps1 -Mode pre`): 30 of 523 identical, 493 differ (ExponentialHeightFog.hlsli): one
  full Lighting recompile on first launch.
- Targeted smoke (SE): PointDenoiseCS 13 variants, volumetric fog passes, ISSAOComposite 6, UpdateCubemap / Infer 5, Lighting / Effect / Water
  samples: 0 failures.
- Package: `dist-test\cs-aio-batch49i.zip` 273,032,734 bytes, 386 entries; changed vs 49h: the 11 intended shader / ini files + DLL / PDB;
  nvngx_dlssnr.dll = 49h copy (E67DEE209320CDAF); DLL = build, label 49i, new menu strings present (`tools/sanity49i.ps1`).
- Full smoke after packaging (`tools/smoke49i.ps1 -Mode compile`, SE, 49h package Shaders + every wt-ui shader at 7f7ec64ef): 2986 compiled, 0 failures. Warnings vs the 49h tree on 2073 of those jobs (PointDenoiseCS, volumetric fog, cubemap capture / inference, ISSAOComposite, every Effect and Water permutation, Lighting p00xx / v00xx): 0 new warnings.
