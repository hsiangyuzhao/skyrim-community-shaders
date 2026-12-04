# Brief: batch 52g — water reflection fog done right, light-meter spot area, small fixes (implementing agent, English)

User decision (2026-12-03): 52g = fix 52f's "Fog in Water Reflections" + light-meter spot area, start once the reflection-ownership
research is in (it is). Read FIRST: `D:\community-shader-development\CLAUDE.md`, `reviews\map-reflection-ownership-2026-12.md` (whole
report incl. English appendix: it is the evidence base for part A), `reviews\research-water-ssr-2026-12.md`, `specs\spec-batch52f.md`,
`specs\ssrt-denoise-hard-constraints.md` (mandatory), `specs\spec-batch52a.md` §12–14 (meter), `specs\brief-52e.md`, `specs\brief-52f.md`.

Worktree `D:\community-shader-development\wt-dlssnr`: `git switch -c batch52g batch52f` (336036acb). Build/package in `wt-ui` only; one heavy
job at a time; local commits only (trailer `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`); kBuild 52g; never modify
D:\iniRePather-Skyrim (read-only: overwrite\SKSE\Plugins\CommunityShaders\SettingsUser.json is the live config). **No SharedData struct
change; Lighting.hlsl untouched** (no new #if there). Bump ini Versions of changed features. D3D12 root signature untouched. The game may be
open (not profiling): builds OK.

## A. Fog in Water Reflections — redo (user evidence = premises)
Premises from the user's screenshots: (1) clear day, Hand off to Dynamic Cubemaps ON: with the fog switch on the whole river turns pale
light-blue and the reflected banks/trees wash out (brighter); off = darker natural teal. (2) heavy fog, Hand off OFF, Tracer SSRT, Sky Counts
as Hit on: water still shows saturated blue streaks (reflections of sky gaps between trees, rays leaving the top of the screen → cube
fallback), i.e. the reflected sky is far less fogged than the on-screen sky. Causes verified in code (coordinator + research):
- 52f fogs every cube texel as if it were sky at the far plane, but Dynamic Cubemaps' cubes are the whole scene captured from the screen
  pre-fog (banks/trees at tens of metres).
- 52f's call differs from the on-screen sky's (ISSAOComposite): origin at the water point, `a_useVolume=false` (so no volumetric fog and no
  Physical Sky farFog volume-end colour, which the user has on), vanilla amount/colour from the water vertex FogParam (near amount, no IBL
  fog colour) instead of the composite's far amount / far colour / `ImageBasedLighting::GetFogIBLColor`.
Do:
1. **Sky texels**: fog exactly like an on-screen sky pixel in direction R: same `ExponentialHeightFog::GetFog` call as ISSAOComposite
   (camera origin `CameraPosAdjust`, positionWS = R × far, `a_useVolume = true` — the froxel lookup clamps off-screen directions to the edge;
   invalid behind the camera → handle sensibly), the composite's far vanilla amount and far fog colour incl. the IBL fog colour when IBL
   diffuse is on outdoors, same fade. The water PS lacks these values: pass them in a small water-only CB/SRV bound in
   `WaterReflections::OnDraw` (find where the CPU gets FogNearColor/FogFarColor/FogParam for ISSAOComposite). Goal: reflected sky == on-screen
   sky colour, so "Sky Counts as a Hit" joins seamlessly.
2. **Geometry texels**: distance from Dynamic Cubemaps' reflections position cube (envCapturePositionReflectionsTexture; expose the
   reflections capture eye — today a function-static in UpdateCubemapCapture; bind the position cube to the water draws at a free slot >16).
   Classify per the research: w=1 → geometry within ~146 m, fog the camera-view path of that length (same GetFog with positionWS = R × d, so
   it matches how that object looks on screen); w=0 with xyz≈0 → never captured → treat as sky; w=0 with large xyz → beyond 146 m or sky →
   fog with its stored length (sky → far). Mind the 0.001 scale and the camera-adjust the cube already applies.
3. **Engine cube share** (water beyond ~14.6 m when Hand off is off): no position data and its LOD content is probably already fogged.
   Fog only where the DC position cube says sky; add a sub-option to compare with "fog as sky everywhere" only if cheap — otherwise just do
   the sky-only rule and say so.
4. Keep the switch (Fog in Water Reflections, default on); off = 52f-off = 52e bit-identical. Underwater/LOD water/interiors/VR as in 52f.
5. Verify offline numerically (CPU replica of the analytical part with the user's live EHF / weather-fog numbers from SettingsUser.json,
   clear and a dense-fog preset): reflected-sky colour vs on-screen-sky colour for several elevations (must match up to the volumetric
   froxel term); a 30 m bank in clear weather gets only a few % fog. Report the numbers. If something cannot match, say why.

## B. Light meter spot area (user: "a camera meter would not jump this much when the aim moves slightly")
Today MeterCS reads only the centre 3×3 pixels. Do:
1. Spot = a disk at screen centre, default diameter ~5 % of the render width, slider 1–15 %, drawn as a circle on screen (ImGui foreground
   draw list) while the meter is on. Proper GPU reduction (e.g. one group looping over the disk with groupshared sums) — cost negligible.
2. Exclude pixels: sky (depth = far), water (the pre-composite pass runs before water is drawn — find a reliable water mask; if none, flag
   "water in spot" from depth/stencil heuristics and say what you used), characters/skin/hair if the G-buffer marks them, and depth outliers
   (> ±X % from the spot median depth). Show "N of M pixels used".
3. Estimator consistent over an area: measured = Σ direct-part / Σ albedo-weighted (π or VDM per surface), sun estimate = E_top ×
   Σ(albedo_i × visibility_i) / Σ albedo_i (so per-pixel N·L / shadows weight like the measurement), ambient Σ/Σ likewise; same for the
   Vanilla Fresnel albedo. Work it out cleanly in PhysicalLightingMeterMath.h with comments.
4. Report spatial spread (coefficient of variation of the per-pixel ratio inside the spot) separately from the 1 s temporal spread; > ~15 %
   → grey note "uneven surface in the spot, aim at a flatter area".
5. **Surface model auto**: the user's Riverwood bridge turned out to be True PBR (PGPatcher-patched nif, textures\pbr\clutter\stockade\…)
   and their terrain is Vanaheimr PBR, so "Vanilla material" (the default) gave wrong residuals. Add "Auto" (default) if the G-buffer/
   any bound target reliably tells True PBR from vanilla per pixel (verify in Lighting.hlsl what TRUE_PBR writes); count pixels of each
   kind and use each pixel's own model. If no reliable marker exists, keep the manual combo, make the panel's grey "other model" residual
   more visible, and say so.
6. **JSON save**: the user pressed F12 and only got a `cs-*.png` screenshot; no perf JSON was written today (newest is 2026-11-22), so the
   captured readings were lost. Find why (hotkey assignment — PerformanceOverlay picks among F12/F8/F7/F6/Pause; screenshot hotkey), fix it
   or add a "Save Readings (JSON)" button next to Capture Reading that calls the same JSON writer. Report the actual key in the GUIDE.

## C. Small fixes (switches where they change the picture)
1. 52f leftover: `WaterReflections::ReleaseISBindings` nulls only t98; null t98–t99 (both SRVs bound by BindSSRTTracer).
2. Research finding 7 (DeferredCompositeCS): with SSGI and SSRT both loaded, a line re-adds half the cube's CoCg after the SSGI specular was
   zeroed → ~15–20 % extra tint on the composite's own cube fallback (beyond 80 m / where SSRT returns 0). Verify, then fix behind a
   switch in the owning feature's menu (follow the menu-placement rule), default on; composite-only recompile. Disclose as a default-on
   picture change.
Not in 52g (list in the spec as later): FAKEREFLECTIONS stale sky, the four sky-occlusion formulas / Skylighting double occlusion, SSRT
land hits unfogged on the reflected leg, ambient reinjection double ambient in the DC capture.

## Verify
Build 0 warnings; smoke-compile every changed shader's permutations (SE, real define sets, scratchpad baselines): Water (time it),
MeterCS, DeferredCompositeCS, any DC shader touched. Switch-off identity: Fog in Water Reflections off → Water identical to 52f-off;
composite fix off → identical to 52f. Lighting.hlsl untouched (confirm). Write `specs/spec-batch52g.md` (design, evidence, the numeric check,
later list).

## Package
`dist-test\cs-aio-batch52g.zip` from 52f + changed files (nvngx_dlssnr.dll byte-identical; ini versions vs FeatureVersions.h; stray .7z
removed; 52f stays). Chinese `dist-test\GUIDE-batch52g.md`: replaces 52f (includes 52e/52f); recompile list with times; every default-on
picture change; ≤3 paragraphs; absolute paths; F11 locations verified in code; position table; ≤5-row table 开关位置 | 变化内容 | 如何测试 | 期望行为:
1. clear-day river (Hand off on): Fog in Water Reflections on/off — banks/trees no longer wash out, water not brighter;
2. foggy river: on/off — reflected sky grey like the real sky, no blue streaks (Hand off on and off);
3. meter spot: circle visible; bridge planks, flat stone, a crack — readings stable when the aim moves a little; Auto surface model;
4. composite tint fix on/off at distant reflective surfaces (if verified);
5. saving readings to JSON (the real key/button) and where the file is.
Report in English: commits, per item what changed and why, verification incl. numbers, Water recompile time, package path/size, GUIDE path.

## D. Redo 52e's "Stable Sun Shadow Filter" as a smooth, deterministic PCF (added 2026-12-03, user-approved via coordinator)
User evidence (premises): with Stable Sun Shadow Filter on, characters' skin is covered in big dark blotches; off = clean skin
(Riverwood 14:26 screenshot pair). Foliage flicker "relatively improved" with it on, but shadow edges still carry heavy noise.
Cause (coordinator, verified): `StableShadowFilterRotation` (package\Shaders\Utility.hlsl) gives every shadow-texel-sized world cell its
own Poisson rotation → neighbouring cells filter differently → static texel-sized blotches in every partial-visibility area; the
upscaler cannot average them; edges stay noisy.
Do:
1. Same switch (bit 5, kStableSunShadowFilterFlag): replace the per-cell rotation with a deterministic, rotation-free smooth filter of
   the same footprint (Poisson disk radius × ShadowSampleParam.z × layerIndexRcp in RENDER_SHADOWMASK): tent-weighted grid on
   hardware-bilinear comparison taps (classic optimised PCF, Castaño-style), ≤16 SampleCmp or equivalent GatherCmp.
2. Verify the comparison sampler filters linearly; if point-filtered, do the bilinear weighting manually with GatherCmp.
3. Every SHADOWFILTER==3 RENDER_SHADOWMASK call site using rotationMatrix: main cascade, cascade-1 blend, focus shadows. Check
   grass/RunGrass and any other consumer.
4. Expected: no per-frame noise, no blotches, penumbra softness close to the old average.
5. Off bit-identical to 52e-off (per-frame IGN rotation).
6. Rename if clearer (e.g. "Smooth Sun Shadow Filter"), rewrite tooltip; stays F11 → Lighting → Volumetric Shadows → Sun Shadow Map,
   default on.
7. Bump the owning feature's ini Version; smoke-compile all Utility permutations (SE, real define sets).
8. Remove the old per-cell hash path entirely (no third option).
9. Spec: how the footprint was matched, residual difference in softness.
GUIDE: one table row (sunlit canopy + character skin, on/off: no skin blotches, less flicker, smooth edges). The five rows: two
water-fog rows, meter spot, this shadow row, composite tint. JSON-save instructions move to the position table and prose.

## E. Camera-cut temporal reset + stale grass wind motion vectors (added 2026-12-03, user-approved via coordinator)
User bug: occasionally a region of the picture jumps / shakes once (random, not reproducible on demand). Evidence and fix sketches:
`reviews\diag-screen-jump-2026-12.md` (whole report, esp. appendix F). Two code causes, verified by the coordinator:
E1. No temporal reset on camera cuts: `streamline.RequestTemporalReset()` only on map open/close (Upscaling.cpp ~1272/1278); after an FG
    hold FG resumes without a reset (DX12SwapChain.cpp ~752; ~10 such resumes in today's log). Request the reset for DLSS SR and DLSS-G
    on: end of a load screen; menu close / FG resume after a hold; 1st<->3rd person switch; dialogue / killcam / any camera cut (detect
    generically from a large camera position or rotation delta between frames; thresholds that do not fire on fast mouse turns or
    sprinting, justified). Verify what RequestTemporalReset sets (Streamline reset flag in that frame's constants; does DLSS-G honour it).
    Log one line per reset with its reason ("[Upscaling] temporal reset: <reason>"). Runtime switch on the Upscaling page "Reset Upscaler
    and Frame Generation on Camera Cuts", default on.
E2. Grass wind motion vectors go stale: GrassOptimizations::UpdateGrass runs only on the first grass draw of a frame
    (BSGrassShader_SetupGeometry hook), so prevTimeBase = time of the last frame that drew grass; on the first grass frame after a stretch
    without grass every blade's motion vector is wrong. Give prevTimeBase the previous frame's time even when grass was not drawn (per-frame
    bookkeeping, or frame-count tracking with prev = current when frames were skipped). Switch in the Grass Optimizations menu, default on.
    Check other grass / wind state with the same staleness (collision, previous-frame motion data).
Smoke-compile only shaders actually changed (probably none). No NR model-selection dropdown (user decision).
GUIDE: ≤5 rows: merge the two water-fog rows into one (clear-day + foggy river, on/off); one row for E1+E2 (look at the sky 2-3 s, then
down fast in grass; leave a menu or switch 1st/3rd person; each switch on/off; no one-frame jump; log lines show each reset). Composite
tint item to prose + position table if a sixth row would otherwise be needed.
