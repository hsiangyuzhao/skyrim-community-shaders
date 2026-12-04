# Spec batch 52g — water reflection fog done right (A), light-meter spot (B), small fixes (C), smooth sun shadow filter (D), camera-cut reset + grass wind (E)

Brief `specs/brief-52g.md` (A–C; D and E appended 2026-12-03 by the coordinator). Branch `batch52g` (wt-dlssnr) = `batch52f`
(`336036acb`) + the 52g commits (§ 9); kBuild 52g. 52g contains 52e and 52f. Every new behaviour is a runtime switch (no recompile on a
flip). **SharedData.hlsli and Lighting.hlsl untouched**, D3D12 root signature untouched [V `git diff 336036acb -- package/Shaders/Lighting.hlsl
package/Shaders/Common/SharedData.hlsli src/Features/RayTracing` = 0 lines]. [V] = verified in code or by a tool run, [I] = inferred, [G] = needs
the game.

## 0. A premise of 52f / the brief that the code and the 52f log disprove

52f assumed the water SSR (ISReflectionsRayTracing) reads the fogged scene, so its screen hits and "Sky Counts as a Hit" were left unfogged.
The 52f first-run log (CommunityShaders.log 2026-12-03 22:46:57, `[52f water SSR] draw order in frame 9395`) gives the draw ordinals
**water stencil 3404 < ISReflectionsRayTracing 3421 < ISSAOComposite (the fog) 3456 < main water surface 3458**: the SSR runs **before**
the fog, so its ColorTex (kMAIN) is the unfogged scene [V log + `WaterReflections.cpp` ordinal code]. Consequences: 52f's screen hits
showed banks without their fog, and its sky hits returned the **unfogged blue sky** — the user's "saturated blue streaks of sky gaps between
trees" in heavy fog with the SSRT tracer are at least partly these sky hits, not only the cubemap fallback. 52g therefore also fogs the SSR's
hits (A.4), with ISSAOComposite's own call for the hit pixel.

## 1. A — Fog in Water Reflections (redo)

Rule (research report § 7.1): every reflected colour gets **the fog it has on screen** (camera origin, ISSAOComposite's call), so screen
hits, sky hits, Dynamic Cubemaps and the engine cubemap join without seams. Shared code: new `package/Shaders/Common/WaterReflectionFog.hlsli`
(included by Water.hlsl and ISReflectionsRayTracing.hlsl only; not by Lighting).

### 1.1 The game's fog constants of the on-screen sky (CPU → GPU, exact)
ISSAOComposite's colour and amount come from its own PS b2 (FogParam, FogNearColor (w = fade), FogFarColor, CameraNearFar), which the water
does not have (its b1 FogParam is the water form's). `WaterReflections::OnDraw` copies the first 64 bytes of the bound ISSAOComposite b2
(PSGetConstantBuffers1 → offset, `CopySubresourceRegion` into a 64-byte DEFAULT buffer, SRV `Buffer<float4>` t113) at the ISSAOComposite
draw [V code]. The water surfaces (after ISSAOComposite) read this frame's copy, the SSR pass (before it) the previous frame's. Valid when
copied within the last 2 frames (flag bit 0 of t114); otherwise the water's own fog values are used (52f's), and SSR hits stay unfogged.
`CompositeVanillaFog(depth)` then rebuilds exactly ISSAOComposite's fogDistanceFactor / fogFactor / colour (× fog class factor,
`ImageBasedLighting::GetFogIBLColor` when IBL diffuse is on outdoors) / FogAlpha / fade.

### 1.2 Sky texels: the on-screen sky's fog in direction R
`WaterReflectionFog::SkyFog(R)`: positionWS = R × far / max(dot(R, forward), 0.25) (forward and the far distance from the same
CameraViewProjInverse ISSAOComposite unprojects with; = ISSAOComposite's sky positionWS for every on-screen direction, whose dot is ≥ 0.66),
vanilla amount / colour at depth 1, `a_useVolume = true`. The volume part is ExponentialHeightFog's chain copied with one change: the froxel
volume and Physical Sky's far-fog volume-end colour (`PhysLight::kFarFog`, user on) are looked up at a "lookup position" that equals positionWS
whenever dot(R, forward) ≥ 0.25 (all on-screen and the near off-screen directions: SampleVolumetricFog clamps their uv to the screen edge),
and for directions behind the camera is R turned toward the view axis until dot = 0.25 (so the lookup stays valid instead of dropping the
volume and the far-end colour). With lookup = position the copied functions are line by line `GetExponentialHeightFog` / `GetTakeoverFog` /
`GetFog` (`HeightFogLookup`, `TakeoverFogLookup`, `GetFogLookup`). Note: ISSAOComposite's EHF chain is compiled without Physical Sky's
transmittance in the directional in-scattering (`ISSAO_COMPOSITE` is never defined, so `COMMON_PHYS_SKY_HLSLI` is not set when the EHF header
is included) and so is the water's — the same functions, so the same result [V code].

### 1.3 Geometry texels (Dynamic Cubemaps' reflections capture positions)
- C++: `DynamicCubemaps::reflectionsCaptureEye / reflectionsCaptureValid` (was a function-static in UpdateCubemapCapture); t112 =
  `envCapturePositionReflectionsTexture` SRV (cube, mip 0 read); t114 = {CaptureOffset = eye now − capture eye, flags}. Bound for water draws
  and the water SSR draw, unbound on the next other draw.
- Shader (`CapturedGeometry`): P = pos × 1000 − CaptureOffset (the capture shader stores camera-relative positions × 0.001, re-based to the
  capture eye). Geometry if w ≥ 0.5 (within 10240 units) or (|stored| > 1 unit and |P| < 0.9 × far: beyond 146 m, not sky). Sky otherwise:
  sky texels sit on the far plane; never-captured texels hold 0 (the capture shows the engine cubemap's sky / distant land there).
- Geometry fog = `GeometryFog(R, |P|)`: the same chain at positionWS = R × |P| (camera origin; how the object looks on screen), vanilla
  amount at the NDC depth of the lookup position.

### 1.4 Engine cubemap share (water beyond ~14.6 m while Hand off is off)
No positions; its LOD land was fogged by forward Lighting when the engine drew the cube [I, research]. Rule: it gets the sky fog only where
the Dynamic Cubemaps capture shows sky in direction R; nothing where it shows geometry. Sub-option (cheap: one flag bit) **"Engine Cubemap:
Fog Only Its Sky"** (default on); off = fogged as sky everywhere (52f's treatment of that share).

### 1.5 The water SSR's hits (ISReflectionsRayTracing)
`WaterReflFogHit`: screen hits (both tracers: SSRT tracer at the validated hit, vanilla tracer at its bisected hit) and SSRT sky hits get
`FogScreenColor(colour, uv, depth)` = ISSAOComposite's GetFog for that pixel (camera origin, positionWS unprojected from uv / depth,
volume on, constants of the previous frame) before the engine's alpha-history term is added. The sky hit therefore equals the fogged on-screen
sky pixel it took its colour from, and the cubemap sky next to it uses the same function → "Sky Counts as a Hit" joins without a seam.
Gates (both shaders): Fog in Water Reflections on, EHF enabled (else ISSAOComposite does not fog the sky either), not interior (water
Interior flag too), not underwater; LOD water included (same branch); VR compiles (eye index used throughout).

### 1.6 Switch / identity
Fog in Water Reflections (default on) unchanged; bit 7 of Batch39Flags as in 52f. All new code sits inside the fog branch. Identity proof §8.

### 1.7 Numeric check (tools/fog52g.cpp, cl /W4)
User EHF (SettingsUser.json in overwrite): density 0.003, falloff 0.2, height 0, start 0, second layer 0, directional in-scattering 0.98;
"CS Fog Takes Over" (ClearFogFar 120000, FullFogFar 15000, TakeoverScaleHeight 21000), Linear Lighting fogAlphaGamma 1.8. Weathers: clear (fog
far 150000 → layer weight 0) and dense (near 0, far 6000, power 1, clamp 1 → sigma 1.698e-4 /unit, cap 1). Camera 300 / 2000 units above
the fog height, pitch −20°, far plane 353,840 units, water point 150 units below the eye. Fog opacity (analytical part; colour and the
froxel volume use the same functions / lookup, so they match by construction and are not modelled) — full table `tools/fog52g.log`:

| case (camera 300) | on-screen sky | 52g reflected sky | 52f reflected sky |
|---|---|---|---|
| clear, elev 0° ahead / behind (az 150°) | 0.406 / 0.859 | 0.406 / 0.859 | 0.393 / 0.393 |
| clear, elev 2° / 5° / 10° / 45° / 80° | 0.214 / 0.107 / 0.056 / 0.014 / 0.010 | identical | 0.213 / 0.109 / 0.057 / 0.014 / 0.010 |
| dense, elev 0°–20° / 45° / 80° | 1.000 / 0.994 / 0.974 | identical | 1.000 / 0.994 / 0.974 |
| **bank 30 m (2100 u), clear** | — | **0.0029 (0.29 %)** geometry fog | 0.213 (as sky) |
| bank 100 m, clear | — | 0.0095 (0.95 %) | 0.213 |
| bank 30 m / 100 m, dense | — | 0.302 / 0.696 (= the on-screen bank) | 1.000 / 1.000 |

- Reflected sky = on-screen sky, difference 0 at every elevation / azimuth (the same function with the same positionWS; in game also the
  same froxel lookup for on-screen directions). 52f's sky opacity was close (its fault was the colour: no volume, no Physical Sky far-end
  colour, the water vertex's vanilla colour / amount, no IBL fog colour — not modelled here) except that it ignored the far-plane geometry
  (behind the camera 0.39 vs 0.86: 52g extends the screen's far plane, capped at 4 × far for directions behind the camera).
- A 30 m bank on a clear day: 0.3 % fog (brief: "only a few %") instead of 21 % — the "banks / trees wash out" premise. In dense fog the bank's
  reflection carries the 30 % its on-screen self has, instead of being fully replaced by fog.
- Camera 2000 units: the same picture (clear sky 0.337 / 0.173 / 0.086 …, bank 0.23 %).

## 2. B — Light meter spot

### 2.1 GPU (MeterCS, runtime-compiled; PhysicalLighting ini 1-0-2 → 1-0-3)
- One group of 64 threads loops over a disk at the render centre: diameter = Spot Size (slider 1–15 %, default 5 %) of the render width,
  grid step = ceil(radius / 64) px (≤ 129 × 129 points; 5 % at 1920 = 48 px radius, step 1 = about 7,240 pixels).
- Exclusions, counted separately: sky (depth ≥ 0.999999); water: last frame's water SSR normal / mask target
  (kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED, z > 0 on water — the test ISReflectionsRayTracing itself uses; it is rebuilt after the water
  stencil, so at the pre pass it holds the previous frame) **or** below the cell's exterior water height at the last reading's point (the
  pre pass runs before water is drawn, so the depth there is the river bed); skin: Masks.xy (Lighting writes baseColor.a / !beast for
  `SSS && SKIN` only, so only with Subsurface Scattering loaded; no hair / character mark exists); depth outliers: |view depth − median| >
  25 % of the median (median from a 256-bin log2 histogram over 16…1M units, refined linearly within the bin).
- Every slot = mean over the N used pixels (ratios of means = ratios of sums). New slots: 12 = sum(aG·vis)/sum(aG), sum(aVf·vis)/sum(aVf),
  same for N·L; 13 = N, M, mean and mean square of the per-pixel ratio; 14 = sky / water / skin counts, median depth; 15 = radius, step.
  Post pass: final picture and specular over the same disk (sky left out). fxc: ~2 s for the first compile (was 0.1 s; a 12-wide unrolled
  tree reduction took 10 s and was replaced by thread 0 summing).

### 2.2 Estimator (PhysicalLightingMeterMath.h, documented there)
lit_i = aD_i (m C Tr vis_i + lamps) + aG_i A_i. Consistent over an area: measured = π[Σ(lit−amb)/ΣaD + Σamb/ΣaG]R0, sun = π m C Tr
[Σ(aD vis)/ΣaD] R0, ambient = π Σamb/ΣaG R0 (aD = aVf under Vanilla Fresnel with the vanilla model, else aG) → residual 0 exactly when
Lighting did what the model says, whatever the texture / normals / shadows inside the spot. Lamps stay a CPU estimate at the mean point.

### 2.3 Spread, panel, reset
- Spatial spread = std / mean of the per-pixel ratio measured_i / estimated_i (estimated_i = last reading's m C Tr × vis_i + m lamps +
  A_i), reported apart from the 1 s temporal spread; > 15 % → grey "Uneven surface in the spot, aim at a flatter area".
- Panel: "spot x % (r px radius): N of M pixels used (left out: sky, water, skin, depth), median d units".
- The window starts over only when the aim turns by more than max(1°, ¼ of the spot's angular diameter) or the distance changes by 5 %
  (10 % for large spots) — a small aim movement no longer restarts the settling.
- Circle drawn on the foreground draw list while the meter is on.

### 2.4 Surface model: no Auto (no per-pixel PBR mark exists)
Lighting.hlsl deferred outputs [V, read only]: TRUE_PBR writes Albedo = indirectDiffuseLobeWeight, Reflectance = indirectSpecularLobeWeight,
NormalGlossiness.z = pbrGlossiness, Masks = (0, 0, ambient, α) exactly like vanilla materials (Masks.xy are skin-only), Parameters
(SV_Target7) only in SNOW permutations. Nothing distinguishes a True PBR pixel. So the manual combo stays; the other model's residual is now a
full-size line, and an orange hint names the model whose residual is ≥ 3 points closer to 0.

### 2.5 JSON save
The "F12 only gave a cs-*.png" observation: in SettingsUser.json FreezeKey = 123 (F12) = Performance Overlay freeze + save (perf-*.json +
perf-*.png) and ScreenshotKey = 119 (F8) = picture only (cs-*.png). The log shows 23:17:27 a plain `cs-` screenshot (F8) and 23:19:55 an F12
save `perf-20261203-231955-457.json` whose `physical_lighting.captured` holds 2 RiverwoodBridge readings [V files]. So F12 works; the
`cs-*.png` came from F8. Added: **Save Readings (JSON)** button next to Clear Captured → `...\SKSE\CommunityShaders\Perf\meter-<date>-<time>.json`
(build, time, the same `physical_lighting` block as F12).

## 3. C — small fixes
1. `ReleaseISBindings` now nulls t98–t99 (both bound by BindSSRTTracer) and t103.
2. Composite chroma residue [V code]: `SampleSSGISpecular` returns il = 0 when `SSRT` is defined; the next lines add
   `max(0, YCoCgToRGB(0, lerp(0, CoCg(finalIrradiance), 0.5)))` — a pure chroma vector clamped per channel — to the composite's cubemap
   reflection. New **Reflection Tint Fix** (F11 → Materials → Dynamic Cubemaps → Reflections, 2nd item, default on; composite b3 bit 1, next to
   Reflection Brightness Fix's bit 0): in SSRT builds the recombination is skipped. Default-on picture change: distant (past SSRT's 80 m) or
   SSRT-missed cubemap reflections lose the extra tint of their own dominant colour. DynamicCubemaps ini 2-2-8 → 2-2-9.

## 4. D — Smooth Sun Shadow Filter (replaces 52e's Stable Sun Shadow Filter)
- Cause [V code, as the coordinator]: 52e hashed a rotation per shadow-texel world cell → neighbouring cells filtered differently → static
  texel-sized blotches in every partial-visibility area (skin), and noisy edges.
- New `GetSmoothShadowVisibility` (Utility.hlsl, RENDER_SHADOWMASK && SHADOWFILTER == 3): 16 `GatherCmpRed` = the depth comparisons of the
  8 × 8 shadow texels around the lookup, weighted by a separable tent centred on the exact lookup point; weights continuous in the position →
  no noise, no blotches. GatherCmp makes it independent of the comparison sampler's filter mode (so the "is s4 linear?" question does not
  matter; the engine's sampler state could not be read offline).
- Footprint: Poisson taps = offsets × ShadowSampleParam.z × 1/(1+layer) (uv) = a disk of radius R texels; rotation-averaged per-axis variance
  of the 16 offsets = 0.2838 R² (computed from Random::PoissonSampleOffsets16) + 1/6 for each tap's bilinear PCF; a tent of half-width h has
  h²/6 → h = sqrt(1.703 R² + 1). The window covers every texel within 4 texels of the lookup → h ≤ 4 (R ≤ 2.97 texels exact; the shader comment rounds it to 2.99). Residual
  softness difference: none in the second moment up to R = 2.97 texels; the tent is a little more peaked than the disk (kurtosis 2.4 vs
  2.0 for the disk), i.e. the penumbra's core is the same width and its outer 10 % fades slightly earlier; beyond R ≈ 3 texels (only if
  fPoissonRadiusScale > 3 at 2048) the penumbra stops widening. The same function at all three call sites (cascade, cascade-1 blend, focus
  shadows; focus layers use 1/(1+layer) as before). The per-cell hash is removed.
- Switch "Smooth Sun Shadow Filter" (F11 → Lighting → Volumetric Shadows → Sun Shadow Map, 1st item, default on, bit 5 as before). **New JSON
  key `SmoothSunShadowFilter`** (52e's `StableSunShadowFilter`, which the user had turned off after the blotches, is ignored, so the new filter
  starts on). VolumetricShadows ini 1-0-0 → 1-0-1. RunGrass reads the mask (unchanged consumer); forward ShadowSampling (Lighting) untouched;
  spot / point masks keep their filter.

## 5. E — camera-cut temporal reset, grass wind
### 5.1 E1
- What the reset is [V code]: `Streamline::RequestTemporalReset` sets a flag that `SubmitFrameConstants` writes as `sl::Constants::reset`
  of that frame token (once per frame, from Deferred::DeferredPasses), the common constants DLSS SR / RR and DLSS-G consume (Streamline's
  DLSS-G guide asks for `reset` on camera cuts) [I: DLSS-G behaviour from the SL documentation, not observable offline].
- Triggers (switch **"Reset Upscaler and Frame Generation on Camera Cuts"**, F11 → Display → Upscaling → Frame Generation, after "Frame
  Generation in Menus", default on; JSON `resetOnCameraCuts`): loading screen ended, menu closed (game un-paused), first ↔ third person
  (`Upscaling::ConfigureUpscaling`, before this frame's constants); camera jump in `SubmitFrameConstants` itself (this frame): > 300 units
  or > 50° view turn between two submitted frames (sprint 10–20 u/frame, horse ~30, fast third-person orbit 100–150, mouse flick 10–30° at the
  user's 45–55 real fps; teleports / dialogue / kill cameras exceed them); frame generation resuming after a hold
  (`UpdateDLSSGPresentationState`: the hold's end now goes through the map's one-Present warm-up, reset in the next frame's constants).
  Map open / close keep their resets. One log line per reset: `[Upscaling] temporal reset: <reason> (DLSS SR / DLSS-G history, frame n)`.
### 5.2 E2
- `GrassOptimizations::UpdateGrass` (first grass draw of a frame only) now checks the frame counter: if the last update was not the previous
  frame, prevTimeBase = timeBase − the last consecutive pair's wind advance (one frame of sway instead of seconds). Switch **"Fresh Wind Motion
  After Grass Was Off Screen"** (F11 → Grass → Grass Optimizations, 2nd item, default on).
- Other state checked: GrassCollision::Update has the same "grass frames only" cadence, but its CameraHeightDelta is relative to the last
  update (the stored heights are relative to that eye height) → correct, not stale; its decay uses the current frame's delta only, so
  collisions do not fade while no grass is drawn (no motion-vector effect). `timeAccum` (fade-in clock) also pauses then (cosmetic). The
  non-optimized path uses the engine's per-frame PreviousWindTimer.

## 6. Menu / positions
(see GUIDE position table; verified in DrawSettings code)

## 7. Later (not in 52g)
FAKEREFLECTIONS stale sky (Dynamic Cubemaps' "with sky" chain without an engine cube render); the four sky-occlusion formulas / Skylighting
double occlusion; SSRT land hits unfogged on the reflected leg (composite); ambient reinjection double ambient in the DC capture; a debug view
"reflection fog distance" (research § 7.2.4; not built to keep all new code inside the fog branch for the identity proof); parallax-corrected
water DC lookup via the position cube.

## 8. Verification
- Build (`tools/b52g.bat`, wt-ui at 184be8e03): full C++ build r2 **0 warnings, 0 errors** (`tools/build52g-r2.log`; r1 failed on two
  errors fixed before r2), final incremental r3 0 warnings. ini Versions = FeatureVersions.h 46 / 46 (`tools/iniver52a.ps1`): WaterEffects
  1-0-6 → 1-0-7, DynamicCubemaps 2-2-8 → 2-2-9, PhysicalLighting 1-0-2 → 1-0-3, VolumetricShadows 1-0-0 → 1-0-1.
- Smoke (`tools/smoke52g.ps1`, fxc 10.0.26100, SE, /O3, real define sets; base = 52f's shaders): **1099 / 1099 compile in new and base, 0
  failures** — 619 logged Water permutations + 4 extra (bare, no DC, LOD bare, VR), ISReflectionsRayTracing × ±ENABLESSR × ±VR × features /
  bare (8), 438 logged Utility + 5 synthetic SHADOWFILTER=3 sun masks, DeferredCompositeCS 13 define sets, MeterCS 16. **Warning sets per tag
  identical new vs base (1835 / 1835 lines; 0 new warnings)**; DeferredCompositeCS / IS / MeterCS / sun-mask permutations 0 warnings.
- **Switch-off identity** (`tools/cmp52g.ps1`, byte for byte): every switch at its 52f position (WaterReflFlags → 0, Smooth Sun Shadow
  Filter bit → 0, Reflection Tint Fix → false) vs 52f with the same: **Water 619 / 619, IS 8 / 8, Utility 443 / 443, DeferredCompositeCS
  13 / 13 identical**. **Fog in Water Reflections off only** (bit 7 masked, every other bit live) vs 52f with the same: **Water 619 / 619, IS 8 / 8
  identical** → fog off = 52f-off = 52e (52f's proof). Smooth filter off = 52e/52f IGN path; tint fix off = 52f.
- Lighting.hlsl, SharedData.hlsli, RayTracing: no diff vs 52f [V git diff].
- Water recompile time (game closed, this machine): all 619 logged Water permutations **453 s of fxc time on 2 jobs (240.8 s wall)**; 52f
  measured the same way 218 s (123 s wall) → ×2.1 per permutation (at 14 jobs: 52g 120 s / 52f 48 s wall). In game only the water types
  met compile, in the background: estimated 2–4 minutes over the first water scenes [I]. IS < 1 s, composite and MeterCS seconds (MeterCS
  about 2 s at the first meter use, then the disk cache), Utility < 1 min in the background.
- Not verifiable offline (RenderDoc unusable): the picture; DLSS-G's handling of `reset`; whether RT 6 holds last frame's water mask at the
  meter's pre pass (the panel's "water" count shows it); the comparison sampler's filter (made irrelevant by GatherCmp).

## 9. Commits, package
- `184be8e03` feat(52g): water reflection fog redo, meter spot, fixes (local only; the WIP commits were squashed into it).
- Package (`tools/i52g.bat` after deleting aio-stage, `tools/pack52g.ps1`, log `tools/pack52g.log`; reference = the 52f zip, read only):
  `dist-test/cs-aio-batch52g.zip` **274,899,769 bytes**, 395 entries; vs 52f exactly 12 entries differ: CommunityShaders.dll / .pdb,
  Shaders/Water.hlsl, ISReflectionsRayTracing.hlsl, Utility.hlsl, DeferredCompositeCS.hlsl, PhysicalLighting/MeterCS.hlsl,
  Common/WaterReflectionFog.hlsli (new), Features/{WaterEffects, DynamicCubemaps, PhysicalLighting, VolumetricShadows}.ini; nvngx_dlssnr.dll =
  52f's (E67DEE209320CDAF); DLL label "52g"; 35 stray .7z in wt-ui\dist deleted. 52f's zip / GUIDE stay. GUIDE `dist-test/GUIDE-batch52g.md`.
