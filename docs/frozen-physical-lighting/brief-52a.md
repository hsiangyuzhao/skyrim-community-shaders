# Brief: batch 52a — unified physical units, package A (light meter + plumbing at identity) — implementing agent, English

User contract: `specs\brief-52a.zh.md` (Chinese). Where they differ, stop and ask the coordinator.
Primary reference: `reviews\audit-unified-units-X-2026-11.en.md` (path inventory rows #1-#70 with file:line at 50d `641e06b71`,
precision table, pre-exposure definition, metering design, calibration classes, stage plan, guardrails). Chinese summary:
`reviews\audit-unified-units-X-2026-11.md`. Context: `reviews\research-aaa-physics-vs-art-2026-11.md`.
This package = audit stages 0 + 1 ONLY. No value changes (stages 2-6 are packages B/C). No RT changes (those shipped in 50e).

## Setup
- Worktree `D:\community-shader-development\wt-ui`, branch `batch52a` from `batch50e` (`be4097675`). Line numbers in the audit are at 50d;
  50e only touched RayTracing/Upscaling/Streamline/PointDenoiseV2CS, so re-locate where needed.
- Local commits only, no push/tag. kBuild = 52a. Commits end with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.
- Read first: `CLAUDE.md` (workspace rules), `specs\brief-52a.zh.md`, the audit (en), memory-derived rules below.
- The user may be in game but not profiling: compiling allowed; one heavy job at a time (Lighting smoke is the heavy one — run it alone).

## Master switch and UI
- New page **Sky → "Physical Lighting"** (its own entry in the Sky category, not under Physical Sky). Top: master switch "Physical Lighting"
  (default OFF; JSON key in the feature's settings), status line (prerequisites: Linear Lighting ON and CS auto exposure ON — otherwise the
  switch is greyed with the reason; never force any user setting; current EV100, P, adaptation state).
- Section **Physics**: "Unit Registry" (per class: constant, S, applied-this-frame ✓/✗), and a **Debug** subsection: Light Meter, Scene
  Scale Wobble, Class Wobble (class dropdown). No Art section in 52a (arrives with package B). Follow `menu-placement` rules: no new
  Developer fold.
- **Master OFF must be exactly 50e**: every factor exactly 1.0f, P not applied, every new shader scalar = 1.0 (multiplication by 1.0f is
  exact), classic C++ uploads bit-identical. Verify by dumping the relevant CB/upload values with X off vs a 50e build (or by construction
  + a debug assert) and say how you verified.

## Stage 0 — Light meter (works with the master ON or OFF)
Per audit A5 stage 0. Crosshair readout, on-screen overlay (reuse the existing overlay/perf-panel drawing path) + a small crosshair mark:
- E split at the crosshair pixel: directional (SkySync caster colour × N·L × shadow visibility from the existing shadow/RT mask), DALC
  (6-direction ambient evaluated at the normal), IBL × skylighting, lamps (CPU LLF list, unshadowed, with the same falloff Lighting uses),
  emissive estimate (L − albedo·E/π).
- E measured = π·lum(lit diffuse) / max(lum(albedo), 0.04) from the deferred composite buffers (tiny GPU readback of a few pixels around
  the crosshair; only while the meter is on), and residual = measured − Σ split; flag > 10 %.
- Surface luminance, EV100, AE adapted/target level, P, adaptation state.
- Units: today's buffer units converted to lux/cd·m⁻² by ONE provisional constant R0 (derive it from the LL convention in audit A4:
  L = albedo × E × VDM, read VDM from settings; document the derivation in the spec). Show raw buffer values too, so calibration can be
  redone later without new captures.
- Reference-values panel (audit A4 real-world column: clear noon ground ~1e5 lx, overcast, full moon 0.1-0.3 lx, moonless ~1e-3 lx,
  candle 1 cd at 1 m, torch, tavern 20-100 lx near hearth, etc.).
- "Capture Reading" button stores the last N readings; every F12 JSON dump includes captured + current readings with location, cell,
  weather form ID, game time, sun/moon elevation, moon phase; the F7 trace header gets the current reading. Do not add a new hotkey.
- Exclude menus/item previews from the readback (in-world only).

## Stage 1 — plumbing at identity
- **SceneUnits module (single API)**: every C++ light upload goes through `SceneUnits::Scale(Class)` (name free). f(class) = cal(class) × S,
  S = P × wobble. In 52a cal(class) is chosen so the final image equals 50e (i.e. scene values = 50e values × S).
- **P (pre-exposure)**: previous frame's applied exposure from an adaptation-buffer readback ring (1-3 frames old), smoothed, rate-limited to
  ~1 EV/s, normalised so P = 1 corresponds to today's buffer scale at a reference exposure (document the reference); snaps with the eye on
  loading screens / time skips. Active when the master is ON. AE meters `buffer / S_thisFrame` (same S the uploads used, carried in the AE
  CB — static_assert every new CB field and the CB size) and applies `exposure / S`. A stale P must never change the image.
- **C++ carriers** (audit A1 rows): 1, 2 (imagespace sunlightScale passes through unchanged in 52a — only routed through the API), 11, 12,
  14/15 (DALC: route through the API at identity; the rewrite itself is package B), 20, 21, 23-27, 29-32, 40, 41, 43, 53, 54. Row 69:
  DLSS/RR/FSR pre-exposure = S (check the RR field exists in our Streamline headers; otherwise state what you did). Row 70: Neural
  Rendering — check how it reads the AE buffer/params and keep it correct under S (document).
- **Shader scalars** (all computed in C++, = 1 × S in 52a, exactly 1.0 with the master OFF):
  - Lighting ×3: character light (#18), snow rim (#19), forward vanilla fog (#50). Read from fields that are VERIFIED unread
    (`physSkyData._pad5` SharedData.hlsli:425, `IBLSettings.pad` :257 per audit; grep every reader of the containing struct before use;
    a third must also be proven unread). **No SharedData/Color struct layout change, no new `#if` blocks in Lighting.hlsl** (attach to
    existing code paths; adding an `#if` changes the cache key for every permutation). If Lighting cannot be done this way: STOP and report.
  - Effect (#13 DLightColor, #33 self-lit part via `EffectScenePad`, #34 post-fog multipliers → scale self-lit before fog, #52 fog).
  - Sky (#45 stars, #46 vanilla sun quad + glare, #47 vanilla dome/dither, #48 cloud `yyy`).
  - Water (#9 sun glint → read `SharedData::DirLightColor` path instead of engine `SunColor`, behind the master; #52 fog, #56 body colour,
    #58 fallback reflection).
  - Particle (#36), ISSAOComposite (#51 fog + sparkles as separate scalars), ISSnowSSS (#62: colour × s, luminance weight ÷ s),
    ISIBLensFlare (#63 threshold × s), UpdateCubemapCS (#55: history × P_now/P_prev every frame; IBL SH follows).
  - Put new scalars in each feature's own cbuffer or existing free fields; never in SharedData's layout.
- **Precision caps**: only `min(f, 2^14 / L_peak)` style headroom caps on emitter/sun-quad/moon-disc classes; no look-driven clamps.
- **Menus / item previews / !inWorld**: excluded (out-of-world buffer, S = 1).
- **Interiors and non-physical-sky worldspaces**: plumbed identically at identity.

## Self-tests
- **Scene Scale Wobble v2**: S × 2^sin(2πt/4 s); the eye divides exactly (no adaptation lag). Image must be still. Pulsing = missed path;
  trails = unrescaled history.
- **Class Wobble**: wobble one class at a time (the eye divides out the global part only), so exactly that class's contribution pulses.
- **Unit Registry** ✓/✗ per class per frame.
- **Static audit script** `tools\xaudit` (PowerShell or bash): greps shaders for engine colour constants (FogNearColor/FogFarColor,
  ShallowColor/DeepColor/ReflectionColor, SunColor, CharacterLightParams, SnowRimLightParameters, g_SSSDarkColor, ColorScale, PParams,
  Sky vertex colour, DLightColor, VolumetricLightingColor, Sparkles, lightsRangeDownshift, …) and checks each hit against an allow-list
  file mapping hit → scalar or "invariant: reason". Run it before packaging; include its output in the report.
- Offline: run the wobble math through the AE/LE/bloom order (confirm AE comes before bloom/lens flare in our chain; if not, report).

## Rules
- Build `cmake --build build/ALL --config Release`, 0 new warnings (VCPKG_ROOT=D:\community-shader-development\vcpkg; run
  `cmake -S . --preset=ALL` if files are added).
- Bump the Version of every feature ini whose shaders changed; staged versions must match FeatureVersions.h. Do not bump
  SHADER_CACHE_VERSION unless a descriptor→define mapping changes.
- Smoke every changed shader across the logged permutations (SE only, real macro sets, install layout; reuse baseline caches in the
  scratchpad). Lighting smoke is the heavy job — run it alone. Compare with only `#line` stripped.
- No D3D12 root-signature changes planned; if any appear, the 64-DWORD static asserts + offline serialize check apply.
- Packaging: from 50e's zip + changed files; unchanged files byte-identical (line endings LF as in 50e's packaged copies — check
  Lighting.hlsl's endings match the previous package's convention); nvngx_dlssnr.dll byte-for-byte from 50e's zip; delete stray `.7z`.
- Label every claim verified (file:line) vs inferred.

## Delivery
`dist-test\cs-aio-batch52a.zip`, `dist-test\GUIDE-batch52a.md` (Chinese, self-contained, ≤3 sections: what to install incl. the
~25 min Lighting recompile warning, what changed (master off = 50e; on = same look + pre-exposure; meter), the 5-row test table from the
Chinese brief with full verified F11 paths and a location table), `specs\spec-batch52a.md` (class list, carriers, scalars and the fields
they occupy, P definition, R0 derivation, audit script results, off-path verification). Report in English: commits, verified vs inferred,
switches + paths, costs, smoke, deviations, what to test first. If a file write is refused, put the full text in the final message.
