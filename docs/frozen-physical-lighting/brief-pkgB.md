# Brief: unified physical units, package B: plan B1–B5, with B1 (batch 52h) ready to dispatch. For implementing agents, English.

User contract: `specs\brief-pkgB.zh.md` (Chinese). If the two differ, stop and ask the coordinator. Nothing starts until the user approves the Chinese brief.

Base: batch52g `184be8e03`, which contains package A (52a–52g).

Labels used below:
- **[V]**: verified by reading the 52g tree (worktree `D:\community-shader-development\wt-dlssnr`, read-only for this design), a meter JSON, or the user's settings. file:line references are at 52g.
- **[I]**: inferred; must be confirmed during implementation.

Package A = audit stages 0 + 1. Package B = audit stages 2–5, re-ordered and split as described below. Package C = corrections from B's feedback. Interiors and window lights come after C.

---

## 0. Is B the riskiest package? (the answer the zh brief gives the user)

Yes. Five reasons:

1. Values change from here on. A was identity by construction.
2. At night about 13 EV moves from "baked into the scene" to "physical scene, compensated by the eye". The meter shows night 4–5 EV below noon today; real is about 18 EV.
3. Every earlier attempt failed at exactly this stage:
   - 49j: plumbing and values in one package, with missed paths;
   - 49i: mixed units, lamps 3.2 EV hot against a physical ambient;
   - 50b: per-frame anchoring;
   - 51a: eye and sky together, dusk sky above noon.
4. Eye and night sky are coupled: neither is watchable alone at night.
5. There is no frame capture (RenderDoc unusable).

Containment:
- small separately accepted steps;
- master default off, 52g when off;
- **held paths**, so that any step or toggle combination is unit-consistent;
- the eye ships first in shadow mode behind an offline gate with constraints that hold by construction;
- physically meaningful values validated against the meter and real-world references;
- known-defect checks block delivery;
- an upstream alignment table for every physical-sky change;
- interiors held throughout B;
- STOP rules.

---

## 1. Facts the plan rests on

### 1.1 Meter calibration data (user, 2026-12-04, build 52g)

Source: 11 files `C:\Users\hsian\Documents\My Games\Skyrim Special Edition\SKSE\CommunityShaders\Perf\meter-20261204-*.json` [V, re-extracted]. Lux values use the provisional R0 = 25000 cd/m² per buffer unit at S = 1 (`PhysicalLighting.h:209`). All readings: master off, S = 1, surface model vanilla.

| file (time) | scene | weather | sun elevation | measured | directional | ambient (DALC / IBL+rest) | lamps est. | residual vanilla / PBR |
|---|---|---|---|---|---|---|---|---|
| 011446 | clear noon 13:06 | 0000081A | 55.0° | 67 658 | 48 559 (top 60 606, Tr 0.801) | 10 200 (2 991 / 7 209) | 0 | +13.2 % / +5.3 % |
| 011508 | fog noon | 000C821E | 54.8° | 12 475 | 2 593 (weather fog 0.19) | 9 337 | 0 | +4.4 / +2.1 |
| 011525 | cloudy noon | 000C821F | 54.7° | 19 646 | 9 721 (fog 0.81) | 8 248 | 0 | +8.5 / +4.6 |
| 011609 | 17:37, shade | 0000081A | 11.6° | 7 264 | 0 | 7 232 | 0 | +0.4 / +0.4 |
| 011632 | 08:34, shade | 00012F89 | 14.3° | 6 383 | 0 | 6 356 | 0 | +0.4 / +0.4 |
| 011657 | night bridge, moon 25 % | 0000081A | −13.6° | 2 111 | moon 557 (top 760) | 1 411 | 0 | +6.7 / +3.8 |
| 011732 | night bridge, full moon | 0000081A | −11.8° | 4 144 | moon 2 028 (top 2 906) | 1 618 | 0 | +12.0 / +6.4 |
| 011812 | Riverwood street lamp | 0000081A | −14.9° | 4 465 | 0 | 1 711 | 1 876 (1 light) | +19.7 / +14.8 |
| 011821 | Riverwood street | 0000081A | −15.6° | 2 018 | 0 | 1 679 | 0 | +16.8 / +17.1 |
| 011847 | inn, by the hearth | — | — | 13 057 | 0 | 755 | 20 099 (11 lights) | −59.7 / −78.1 |
| 011920 | inn corner | — | — | 917 | 0 | 904 | 19 917 (3 lights) | −2170 / −2467 |

Derived:
- Sun:sky at clear noon = 48.6k / 10.2k = 4.8.
- Overcast below clear noon: fog −2.44 EV, cloudy −1.79 EV. The coordinator's summary said 2–2.4; cloudy is 1.8.
- Night below noon: −4.0 to −5.0 EV (real ≈ −18.6 EV for a full moon).
- Inn hearth −2.37 EV (real ≈ −9); inn corner −6.2 EV.
- True PBR residuals on terrain and bridge: +0.4 % to +6.4 %. The coordinator said +1 to +5; the full-moon bridge reading is +6.4.

**The current eye is pinned.**
- In all 11 readings `eye.divisor_cd_m2` = 2209.7 = 0.125 × 2^−0.5 × 25000, i.e. the user's Adaptation Range minimum (−0.5 EV), with P = P_target = √2.
- `eye.adapted_cd_m2` spans 681 (noon) … 12.6 (inn corner). Even clear noon meters below the range floor.
- So 52g's picture is a fixed camera plus Local Exposure: every on-screen brightness difference comes straight from the scene [V JSON + `histogram.cs.hlsl` eye CS_Average: `clamp(state, EyeLogLo, EyeLogHi)`, Night Darkness 1, Minimum Visibility goes to LE's local base because LE is on].

**The lamp estimate is unusable.**
- It ignores shadows and portals (`PhysicalLighting.cpp:1017` "unshadowed, x N.L").
- For lamp calibration use **measured − ambient − directional** at the spot. In the street-lamp reading this gives 2 754 lx at R0 vs the estimate 1 876 (an under-estimate outdoors, an over-estimate indoors).

**Real-world placement at R0** [I; R0 is provisional]:
- Sun TOA normal = directional_top / N·L = 60 606 / 0.7655 = 79.2k lx, vs a real ≈ 1.27e5. The sun sits about 0.7 EV low at R0.
- Relative to the sun scale, today's full moon is about 13.5 EV too bright and the inn hearth about 6–7 EV too bright.

### 1.2 User settings that matter

Source: `D:\iniRePather-Skyrim\overwrite\SKSE\Plugins\CommunityShaders\SettingsUser.json`, read-only [V].

- Histogram Auto Exposure: enabled; EyeModel true; AdaptationRange [−0.5, +0.4]; AdaptSpeed 0.6; EyeMesopic 1.0; EyeMinVisibility 0.02; EyeNightDarkness 1.0; ExposureCompensation 0; AdaptArea [1, 1]; Purkinje 0.05.
- Local Exposure: enabled, Strength 0.5.
- Linear Lighting: VDM 0.28; pointLightMult 1.25; emitColorMult / glowmapMult 1.25; fireMagicEffectMult 1.5; lightGamma / ambientGamma 1.8.
- IBL: DALCAmount 0.15, SkyIBLScale 1.5, EnvIBLScale 1.5. At noon IBL is about 70 % of the ambient: dalc 2 991 vs ibl+rest 7 209.
- Physical Sky: sunlightColor 2.0, overrideDirLight true; `lightingStage2.enabled` false (the 50b k_sky anchor is off).
- HDR on, paper white 203.
- Neural Rendering disabled.
- Physical Lighting `Enabled` false.

### 1.3 The 51b offline eye harness already showed that "match the old picture within 1 EV" is not reachable

- Harness: `C:\Users\hsian\AppData\Local\Temp\claude\c5bb4ef0045e4c05\f7842b3a-234c-419a-aaa0-8465c1380ca9\scratchpad\b51b\` (`Eye.cs`, `Tab.cs`, `run1..11.txt`, 2026-11-22).
- Scope: 349 regions of the 24 h reference frames, perception-grounded candidates (local TVI, classic AE modes, LE on and off).
- The best run still had **71 regions with |err| > 1 EV, max 2.75 EV**; typical runs 92–141 regions over, max 4–5 EV [V `grep regions: run*.txt`].
- The old picture is not physical (fixed night ambient floor, weather DALC, art grading), so it cannot be the eye's acceptance target. See user decision Q1, §8.

### 1.4 What exists in 52g (data flow)

- `State::Reset` → `PhysicalLighting::BeginFrame` (`State.cpp:206`, `PhysicalLighting.cpp:388`):
  - meter readback;
  - prerequisites (`:284`: Linear Lighting, Post Processing, CS AE, Disable Vanilla Tonemapping);
  - menu exclusion (`:300`);
  - `UpdatePreExposure` (`:315`). It reads a 3-slot staging ring of the AE adaptation buffer (16 B, 2 frames old, `MAP_FLAG_DO_NOT_WAIT`) and computes P_target = 0.125 × comp / divisor. log2 P is smoothed with τ 0.5 s, limited to 1 EV/s and ±8 EV, and snaps on loading screens, clock jumps > 0.25 h and master-on.
  - S = P × wobble.
- `Scale(Class)` (`:426`):
  - f = S (cal = 1), × the Class Wobble, × the precision cap (2^14 / 64) on SunDisc / MoonDisc / Emissive / Glow / FireMagic / EffectSelfLit;
  - marks the registry.
- Carriers:
  - `ApplyEngineLights` (`State.cpp:875` → `PhysicalLighting.cpp:460`): directional light and DALC transform;
  - `PatchFeatureData` (`State.cpp:952` → `:557`): FeatureData light fields + 16 pad scalars, see spec-batch52a §3/§4;
  - LLF fade (`LightFadeScale` `:618`);
  - window glass (`:634`);
  - cubemap history (`:648`);
  - EffectSceneCB (`:657`);
  - DLSS / RR / FSR `preExposure` = S (Streamline.cpp, FidelityFX.cpp; spec-batch52a §3 row 69);
  - Neural Rendering × 1/S.
- AE (`HistogramAutoExposure.cpp:373` Draw):
  - CB fill `:382–390` with `SceneScaleInv` = 1/S; the eye block `:395–447`; histogram dispatch `:471–496`; average `:498–500`; LE fold `:503–517`; adapt `:520–536`.
  - The histogram meters `luma × SceneScaleInv` (`histogram.cs.hlsl`, 8-px spacing, stride 16, jitter `hash2D`, AdaptArea box). The exposure applies `rgb × SceneScaleInv` (adapt.cs.hlsl / LE fold).
  - Adaptation buffer = 4 floats (`HistogramAutoExposure.cpp:239`): [0] divisor, [1] adapted, [2] measured, [3] lift.
  - Classic histogram range is log2 −8 … +13 of buffer/S (2^−8 × R0 = 98 cd/m²: it saturates at night). The eye variant uses −20 … +16 (`common.hlsli`).
  - 50a eye metering: darkest 5 % trimmed, winsorized at median + 3 EV, log-average (`histogram.cs.hlsl:130–233`).
  - Mesopic per pixel uses `buffer × SceneScaleInv × kSceneToNits` (25000, `exposure.hlsli:110`).
  - The AE shaders are runtime-compiled (`CompileComputeShaders` `:309`).
- Meter:
  - `DispatchMeterPre` / `DispatchMeterPost` (`Deferred.cpp:633` / `:734`); `MeterCS` runtime-compiled via `Util::CompileShader` (`PhysicalLighting.cpp:706–719`);
  - CS bindings saved and restored by `MeterCsBindings` (`:67`, the 52e lesson: never leave b12 null);
  - pure arithmetic in `PhysicalLightingMeterMath.h` (no game / D3D types; compiled by offline harnesses `tools\resid52d.cpp`, `resid52e.cpp`);
  - JSON `MeterJson` `:1393` (F12 via `PerformanceOverlay.cpp:5377`, Save Readings `:1417`); F7 header `FrameTrace.cpp:2842` ← `DescribeForTrace` `:1456`;
  - UI `DrawSettings` `:1473` (status line `:1488–1497`, then Physics → Unit Registry, Physics → Debug: Light Meter, Scene Scale Wobble, Class Wobble).
- Lighting.hlsl reads exactly three C++-driven scalars:
  - character light `physSkyData._pad5`;
  - snow rim `iblSettings.pad`;
  - forward fog `asfloat(postProcessingSettings.pad0.x)`.
  - Every later value change is C++-only for Lighting [V spec-batch52a §4, A's diff].
- `PhysicalLighting.ini` Version 1-0-3 (`features/Physical Lighting/Shaders/Features/PhysicalLighting.ini`). FeatureVersions.h is generated from the inis at configure time (`CMakeLists.txt:546`, `cmake/FeatureVersions.h.in`). `kBuild` in `src/BuildLabel.h:7`.
- Reusable 51a code (branch `batch51a`, reference only, withdrawn):
  - `3a2e0466c` Smooth Sun Below Horizon (SunWarp cap);
  - `a5fe33d19` Real Ozone;
  - `176853520` weather reference / gloominess R1, R4 moon visibility, moon day fade, snap-on-jump, CS night glow, DALC rewrite;
  - `0414ed059` clouds lit by CS light (Sky.hlsl);
  - `74c0e2db3` calibration retry;
  - `941023f64` physical moon formula. Its single-S eye must **not** be reused.

---

## 2. Global constraints (every B step)

- **No SharedData struct change** (SharedData.hlsli layout untouched). New per-feature values go into feature cbuffers, proven-unread pads (grep every reader first), or runtime-compiled CS cbuffers.
- **No new `#if` / `#endif` block in Lighting.hlsl.** Lighting is not touched at all by the plan. If a step finds it must change Lighting: STOP and report; the coordinator asks the user. recompile-not-a-reason applies: a real fix is not dropped for compile time, but the user is told first.
- D3D12 root signature ≤ 64 DWORDs. B plans no RT change. If one appears: static_assert + offline serialize check.
- Bump the ini Version of every feature whose shaders change; staged inis must equal FeatureVersions.h (`tools\iniver52a.ps1`). No `SHADER_CACHE_VERSION` bump unless a descriptor→define mapping changes.
- Build and package only in `D:\community-shader-development\wt-ui` (detached at the step's commit). Code on branch `batch52X` in `wt-dlssnr`.
- One heavy job at a time (full build or a large fxc smoke). The user may be in game but not profiling: compiling is allowed; never while they profile.
- Local commits only (no push, no tag). Every commit message ends with:
  `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`
- Never modify anything under `D:\iniRePather-Skyrim` (read SettingsUser.json only).
- **Every value has a physical meaning and a documented source.** No per-mod, per-weather or per-time-of-day constant or branch. Weather data enters only through generic rules (gloominess, ambient hue, moon visibility). Per-class constants (sun, moon, lamp, exposure weights) are allowed and documented.
- Master **off = 52g exactly**: no new code path runs except the meter while it is on. Every group toggle off = that group held (52g look on screen). Every combination of toggles must give a consistent picture.
- Menus / item previews / pause: excluded as in A (whole frame at S = 1, Φ = 1).
- Interiors and non-physical-sky worldspaces: every class held throughout B (user decision ④).
- Precision caps only for headroom (`min(f, 2^14 / L_peak)`), never for looks. L_peak per class from its physical peak (sun disc 1.6e9 cd/m², moon disc ~2.5e3, flame 1e4) once that class is physical.
- 0 new warnings (C++ and fxc).
- Delivery: zip + GUIDE (Chinese, ≤3 sections, ≤5-row 4-column test table with full verified F11 paths, position table, all default-on visible changes listed) + `specs\spec-batch52X.md`. Absolute paths in every deliverable.

---

## 3. The mechanism every B step uses: paths, Φ, metering convention

### 3.1 Paths per light class

Every class is in exactly one path per frame:

| Path | Factor (upload) | Shows on screen as |
|---|---|---|
| **Held (display)**: emitters not yet physical | `S` (A's identity) | 52g's look exactly: x × X_old, the AE applies X_old / S |
| **Held (ambient ratio)**: lit media not yet physical | `S × ρ`, ρ = on-screen ambient brightness now ÷ 52g's ambient brightness at the same place and time (mean of the six DALC faces after the class factors; ρ = 1 while Ambient is held) | 52g's ratio to the surrounding ambient. A held fog cannot glow on a night that became darker. |
| **Physical** | `cal_k × S × Φ` | y × X_eye (cd/m² × the physical eye) |

- `X_old` = the exposure the user's existing AE (Classic or the 50a Eye Model) applies per buffer unit at S = 1: 0.18 × comp / divisor.
- `X_eye` = the physical eye's exposure per cd/m², user Exposure Compensation included.
- **Φ = X_eye × R0 / X_old_lag**, where X_old_lag is read back with the same frame tag as the eye's stats.
- The AE keeps dividing by S and applying X_old. So for a physical class the display is y × X_eye × (X_old_now / X_old_lag): the old eye's *level* cancels, and only its 2-frame change remains (0 for this user, whose old eye is pinned).
- Consequences:
  - the user's AE page settings (Adaptation Range, Night Darkness, global Minimum Visibility) act on held lights only;
  - LE, the LE-base Minimum Visibility, bloom and tone map act on everything, after exposure as today.
- Snap frames (loading screen end, clock jump > 0.25 h, master on): every class goes held until the first post-snap stats readback has arrived (2–3 frames). Then physical. The switch happens during the game's fade-in [I: verify it is invisible in the fast-travel test].

Default path per class once its group is on:

| Class (A registry) | Path in B1 | Physical in | Held kind before that |
|---|---|---|---|
| Sun, Sky, Sun Disc, Ambient (outdoor physical-sky worlds) | held | B2 | display / display / display / — |
| Fog, Rain-Snow-Unlit Smoke, Water Body, Character Light, Snow Rim Light, Snow Sparkles | held | B5 (fog, rain, water, sparkles); never (character light, snow rim: Art) | ambient ratio from B2 |
| Moon, Moon Discs, Night Sky Glow, Stars | held | B3 | display |
| Lamps, Lamps (Linear Flag), Fire and Magic, Emissive, Glow Maps, Effects (Self-Lit) | held | B4 (exterior only) | display |
| Window Light, Interior Directional, every class indoors | held | after C (interiors) | display |

### 3.2 Metering convention ("carried exposure")

- The physical eye and the meter convert buffer values with the exposure the physical path carried that frame: L = v × X_old / X_carried, with v = buffer × (1/S).
- X_carried = X_eye when any class is on the physical path, else X_old / R0. In B1 (nothing physical), L = v × R0, i.e. today's scene at the provisional scale.
- With physical classes present, held content is metered at its display-equivalent physical value (what the eye sees).
- Loop analysis:
  - the eye ↔ held-content loop has gain a < 1, so it is stable;
  - the fixed point is physically coherent: a held light behaves like a physical light of the intensity that displays as 52g;
  - prove stability in B1's offline phase (H7).

### 3.3 Histories and upscalers (from B2 on)

- `preExposure` (DLSS / RR / FSR) and the cubemap `HistoryScale` follow the dominant content: S × Φ while the natural-light group is physical outdoors, else S.
- Held emitters see a history mismatch of at most the eye's per-frame change (≤ 1 EV/s ⇒ ≤ 2 % per frame at 50 fps) [I: acceptable, verify with the Physical Path Wobble].
- SSGI / SSRT / NRD / volumetric fog histories rely on the eye's rate limit (as A's P did).

---

## 4. Step plan

Each step is separately briefed, shipped and accepted. B2+ briefs are written after the previous step's acceptance.

### B1: physical eye, shadow mode (52h). See §5 for the dispatchable brief.

- Content:
  - the eye model selected and accepted offline (gate);
  - a stats pass on the AE's input;
  - the eye in a pure-math header shared with the offline harness;
  - CPU eye state;
  - Φ computed and logged, **not applied**;
  - registry path column;
  - meter additions: eye readout, lamps by subtraction, nearest lights.
- Picture: identical to 52g (master on or off).
- Recompile: none (two runtime CSs, ~1–2 s at first use).

### B2: sun, sky and ambient physical; the eye drives them (52i)

- **Sun**: cal_Sun such that the meter's directional_top = E_TOA = 1361 W/m² × ~93 lm/W ≈ 1.27e5 lx (state the source). The atmosphere's transmittance is already applied by Lighting (`dirLightColorMultiplier`, PhysSky::SampleTr).
- **Imagespace sunlightScale** neutralised (σref / σnow, audit row 2, 51a).
- **Weather gloominess** g = clamp(E_day(w) / E_ref, 0.03, 1) from the weather's authored day key against the worldspace's Pleasant weathers (51a R1, chance-weighted). Applied to the sun-family only, constant over the day.
- **Sky LUT**: follows the sun (class Sky); the Sky Fixes zenith `skyScale` and the 50b anchor stay inactive under the group.
- **Ambient** from the CPU sky model: sky irradiance on six faces (sun-lit sky + moon-lit sky from the *physical* moon + night glow) + Lambertian ground bounce.
  - No calibration constant, no floor.
  - Hue from the weather DALC by sun elevation (51a R2/R3), chromaticity within 0.02 Duv of the Planckian locus.
  - **One write site**: merge 51a `ApplyOutdoorDalc` into A's `ApplyEngineLights`.
  - **Open design item**: the user's IBL (DALCAmount 0.15, SkyIBL 1.5, EnvIBL 1.5) puts most of today's ambient in IBL. The physical sky irradiance must be counted exactly once (DALC × 1 with the IBL sky term 0, or IBL sky × 1 with DALC = ground bounce only), without silently overriding user settings.
  - B2's brief must settle this with upstream alignment and possibly a user question.
- **Clouds** lit by CS light only (port 51a `0414ed059`; Sky.hlsl, PhysicalSky ini bump).
- **Lit media**: held (ambient ratio).
- **Sub-fixes** (own checkboxes):
  - Smooth Sun Below Horizon (SunWarp slope cap; 51a measured the slowest 0.26 → 1.89 °/h);
  - Real Ozone.
  - Both need the upstream alignment table (改动 | 上游怎么做 | 我们怎么做 | 结论).
- **Eye**: Φ applied to the physical classes. Knobs appear: Eye Adaptation, Darkest Adaptation (EV100, default −6).
- **Art section appears**:
  - Weather Picture Brightness and Contrast (ColorGrading cinematic, audit row 68);
  - Weather Gloominess strength;
  - Character Light;
  - Snow Rim Light.
- **Debug**: Physical Path Wobble (physical classes × 2^sin(2πt / 4 s), nothing else): only the physical set pulses.
- **Gates**:
  - sun-elevation sweep 60° → −20° (clear / cloudy / overcast / rain classes, LE off and on): every region ≤ its clear-noon on-screen level, dusk sky ≤ noon sky;
  - night < day per region;
  - cloudy ≤ clear (ground, frame) at the same elevation;
  - clear noon on screen within 0.1 EV of 52g;
  - same-time sky/ground consistency;
  - SunWarp max step per game minute;
  - xaudit 0 missing;
  - Class Wobble per newly physical class;
  - upstream table.
- **Meter targets**:
  - clear noon (55°) 0.9–1.1e5 lx;
  - overcast 1–3e4;
  - sky-only shade 1.5–2.5e4;
  - sun:sky 4–8;
  - full-moon shade (ambient only) 0.02–0.05 lx;
  - interiors unchanged.
- **Recompile**: Sky (minutes).
- **Expected look** (disclose):
  - clear noon unchanged;
  - overcast about 1.7 EV brighter than today (eye compensation, a ≈ 0.77 candidate);
  - sunset exposed for the sky;
  - full-moon shadows about 1–1.5 EV darker (moon shadows visible);
  - moonless / overcast nights 4–5 EV darker (floor at −6).

### B3: moon and night sky physical (52j)

- **Moon (Masser)**: 0.26 lx full at zenith × the standard lunar phase law (magnitude–phase curve with opposition surge: quarter ≈ 0.08–0.1 of full) × atmospheric transmittance × weather visibility (51a R4, the engine's black-moon test kept).
- **Secunda**: Masser × an Art ratio (no physical counterpart).
- **Moon discs**: physical luminance (~2.5e3 cd/m² full, × phase) with a precision cap. Moon day fade.
- **Night glow**: 1.7–2.7e-4 cd/m² (21.5–22 mag/arcsec²); pick and cite a value. 51a used 4.8e-4. Applied in the sky dome; the ambient already includes it from B2.
- **Stars**: physical order (total starlight 2e-4–1e-3 lx) × an exposure weight (0.5–0.7).
- **Volumetric Lighting**: the Night Strength time rule → 1.
- **Art**:
  - Moon Brightness (× real, default 1);
  - Secunda ratio;
  - Night Sky Glow (× physical, default 1).
- **Gates**:
  - phase sweep monotone;
  - full 0.1–0.3 lx, quarter 0.01–0.03, moonless ~1e-3 lx;
  - clear full moon: lit ground ≥ 3 × shadow on screen;
  - moonless < full moon; cloudy night < clear night;
  - no night region above civil twilight (sun −6°).
- **Recompile**: none expected (C++). A stars change in Sky.hlsl would cost minutes.

### B4: exterior lamps, fire, emissive (52k)

- **Lamps**: one constant (vanilla-authored intensity → lux at distance). Calibrated from the 52h readings (lamps by subtraction + nearest-light attribution, indoor readings included because the constant is global) against real candela: candle ~1 cd, lantern 5–10, torch 15–60, brazier / campfire 150–500, hearth 100–400.
- **ISL lights**: own constant.
- Split the Lamps / LampsISL classes by interior vs exterior cell; interior stays held (④).
- **Fire / magic**: 1e3–1e4 cd/m² per effect unit.
- **Emissive / glow**: exposure weights (emissive 0.6–0.8, glowmaps 0.3–0.5, magic 0.8).
- **Mesopic** keyed on real luminance: pass X_eye / Φ to the AE CB pad; EYE_MODE `ExposeColorEye` uses buffer × (1/S) × X_old / X_eye instead of × 25000. PostProcessing ini bump; seconds to compile.
- **Window class** stays held (portal plan after C).
- **Art**:
  - Lamps at Night (lamp exposure weight, 0 = 52g-like, 1 = physical);
  - Emissive / Magic exposure weight.
- **Gates**:
  - every calibrated fixture within ±1 EV of its real range;
  - near a torch (≤ 2 m) lamp light 3–5 EV above moonlit ground;
  - no emitter above the precision cap;
  - Class Wobble per class.
- **Meter targets**:
  - candle 1 m ≈ 1 lx;
  - torch 3 m ≈ 2–6 lx;
  - hearth 2 m ≈ 20–100 lx (indoor readings calibrate but the picture stays held).

### B5: fog, rain, snow, water as lit media (52l)

- Replace the ambient-ratio hold with albedo semantics: radiance = albedo × local physical illuminance / π, including sun / moon forward scattering.
- Carriers (existing C++ scalars):
  - vanilla fog luminance via `postProcessingSettings.pad0.x` (forward Lighting, ISSAOComposite, Effect, Water);
  - EHF FogSkyLight;
  - Particle (precipitation);
  - Water body / fallback reflection;
  - EffectUnlitScale;
  - snow sparkles;
  - ISSnowSSS.
- Weather fog colour gives the hue only.
- **Gates**:
  - no medium brighter than albedo × E / π allows;
  - no glowing fog on moonless nights;
  - the sweep stays monotone.
- **Recompile**: none expected. If per-channel fog colour proves necessary: Water / Particle / ISSAOComposite (minutes); Lighting's forward fog is a scalar, so STOP before touching Lighting.

### Order rationale (also in the zh brief)

- **Eye first, in shadow mode.**
  - Every physical value needs it, and 51a failed on it.
  - Sky-first gives black nights; eye-driving-old-scene gives day-bright nights. Both are known defects that cannot be shipped.
  - Shadow mode lets the game-side eye be checked against the offline model on live frames before it can change a pixel.
- **Sun / sky / ambient next.**
  - Biggest share of the frame.
  - The night ambient floor is the main cause of "night too bright".
  - Day ratios are already plausible (meter), so the day changes least.
  - Lit media must follow at once (ambient-ratio hold) or fog glows at night.
- **Moon third.**
  - Moon shadows only appear once the ambient floor is gone (B2).
  - The full-moon on-screen level barely changes: real moon + a ≈ 0.77 ⇒ −4.3 EV vs today −4.6 EV.
  - The large change is at crescent / new moon.
- **Lamps fourth.**
  - Held lamps are a valid state.
  - Calibration needs the 52h readings and a physical night to judge against.
  - Real-luminance mesopic needs all outdoor night light physical.
- **Media refinement last.** They already follow the ambient from B2, so it carries the lowest visual risk.

---

## 5. B1 = batch 52h, ready to dispatch

### 5.1 Setup

- Branch `batch52h` from `batch52g` (`184be8e03`) in `D:\community-shader-development\wt-dlssnr`. Build in `wt-ui` detached at the commit.
- `kBuild = "52h"` (`src/BuildLabel.h:7`).
- Read first:
  - `D:\community-shader-development\CLAUDE.md`;
  - `specs\brief-pkgB.zh.md`;
  - this brief;
  - `specs\spec-batch52a.md` §1–§14 and `specs\spec-batch52g.md` §2 (meter);
  - `reviews\audit-unified-units-X-2026-11.en.md` A2 / A5;
  - `reviews\validation-eye-adaptation-fit-2026-11.md`;
  - `reviews\research-aaa-physics-vs-art-2026-11.md`;
  - `specs\brief-51b.md` (phase A design; its acceptance target is superseded, §7).
- Two phases: **Phase 1 (offline gate) must pass before Phase 2 code is written.** If Phase 1 fails: STOP and return the tables and options.

### 5.2 Phase 1: eye model selection and acceptance (offline only)

Tools go in `D:\community-shader-development\tools\eye52h\` (C++, cl /W4 clean; reuse the 52d/52e harness pattern).

**Code = model.** Write the eye as `src/Features/PhysicalEyeMath.h`:
- pure math, no game / D3D / ImGui types, like `PhysicalLightingMeterMath.h`;
- `struct Params`, `struct Stats` (log2 levels), `struct State`, `struct Output`;
- `Output Update(const Params&, State&, const Stats&, float dt, bool snap)`.

The harness compiles this same header (committed on the branch in Phase 1; no game code uses it yet).

**Scene input:**
- `src/Features/PhysicalSkyModel.cpp` (52g CPU copy of the sky LUTs, incl. fp16 behaviour), compiled as in `tools\resid52d.cpp`;
- the user's atmosphere from SettingsUser.json (read-only);
- the sun TOA 1.27e5 lx;
- the real moon (0.26 lx full, phase law);
- night glow 2.5e-4 cd/m²; starlight ~3e-4 lx;
- ground albedo from the Physical Sky setting.

**Regions** as 51b (sky away from sun, sky toward sun, horizon, sunlit ground, shaded ground, frame). Weather classes clear / cloudy / overcast / rain via g (51a values: clear 0.97–0.98, cloudy 0.82, overcast 0.44, rain 0.30 [V spec-batch51a]).
- Build per-view synthetic luminance histograms from the region solid angles (views level / 20° up / 20° down, toward and away from the sun).
- Run them through the same `Stats` the game will produce (trimmed log-average, percentiles), so the harness exercises the real metering path.

**Display chain to model:** exposure, then the user's LE (port `localexposure.cs.hlsl` at the large-area level as 51b did; Strength 0.5), with LE off and on. The tone map is monotone, so ordering constraints are checked before it.

**Candidates** (each must cite its perceptual basis; no time / elevation / weather rules; no tuned clamps):

- **E1 (recommended starting point)**: incomplete adaptation, darkest-adaptation floor and highlight ceiling.

  ```
  L_a     = metered adaptation level (cd/m², trimmed log-average of the view)
  X_t     = X_noon × (max(L_a, L_floor) / L_noon)^(−a)
  X_t     = min(X_t, X_noon × L_hi,noon / L_hi)
  X_eye  ← log2-smoothed toward X_t
  ```

  - L_hi = the view's 98th-percentile luminance; L_hi,noon / L_noon = the same statistics at the clear-noon reference view (computed by the harness from the physical model; no hand constant).
  - `L_floor` = luminance at EV100 −6 for the reflected-light meter: 12.5 × 2^−6 / 100 cd/m² ≈ 2.0e-3 cd/m² (user: "最暗限位从 −6 档起试").
  - The ceiling makes H1 hold by construction for every region not brighter than the view's p98. Prove the residual case (regions above p98: disc-adjacent sky) separately.
  - a: start from the literature / fit band 0.75–0.8.
  - Smoothing: τ_bright = 1 / AdaptSpeed (user 0.6 ⇒ 1.67 s), τ_dark = τ_bright × EyeDarkAdaptSlower, rate ≤ 1 EV/s (history safety) unless EyeMaxChangeEVps is set lower; snap as P.
- **E2**: UE-style EV100 compensation curve. Audit A5 stage 2 starting points: ΔEV ≥8 → 0, 4 → −0.5, 1 → −1, −2 → −2, −4 → −2.7, −6 → −3.3. Same floor and ceiling.
- **E3**: 51b's split (global level from surfaces, sky via LE), with the floor.
- **Metering variants**:
  - M1: frame luminance, trimmed log-average exactly as the 50a eye: darkest 5 % trimmed, winsor median + 3 EV.
  - M2: illuminance from the deferred buffers (π · lum(MAIN pre-composite) / albedo; sky pixels π · L × weight).
  - M1 is the implementation default (no new G-buffer pass). M2 must justify its extra GPU pass by passing a gate M1 fails. Note the albedo issue: Skyrim G-buffer albedo 0.035–0.054 at the metered spots.

**Hard constraints** (prove from the formula, then check numerically; LE off **and** LE on):
- H1: as the sun descends (60° → −20°, clear and cloudy), no region is shown above its clear-noon level.
- H2: every night region (sun < −12°) below every day region of the same weather.
- H3: cloudy / overcast ≤ clear at the same sun elevation (ground regions and frame; sky regions are exempt, since an overcast sky can be brighter than a blue zenith).
- H4: moon phase monotone (brighter moon ⇒ brighter screen).
- H5: moonless at least 1 EV darker than full moon on screen.
- H6: clear noon: Φ = 1 by calibration (Q2).
- H7: no oscillation or drift. The held-content loop gain is < 1; static camera ⇒ |dΦ/dt| < 0.05 EV/min after settling.

**Targets** (per Q1, recommended):
- display darkening vs clear noon per phase within bands from perception models: Krawczyk et al. 2005 key value; Ferwerda et al. 1996 TVI. Cite the papers; check the numbers online if the harness author cannot from memory.
- Example band to verify: clear full moon frame −3.5 … −5.5 EV.
- Report max |error| per region × phase × weather, never averages; > 1 EV outside a band = fail.
- Also report the old-frame regression table (`reviews\ref24h-2026-11\stats.tsv`, day phases) as information.

**Outputs:**
- `tools\eye52h.log` (candidate comparison, H1–H7 proofs and numbers, tables LE off / on);
- the chosen Params defaults written into `PhysicalEyeMath.h`;
- a short Phase 1 report to the coordinator **before** Phase 2.

### 5.3 Phase 2: implementation (shadow mode)

**New files:**
- `src/Features/PhysicalEyeMath.h` (from Phase 1).
- `features/Physical Lighting/Shaders/PhysicalLighting/EyeStatsCS.hlsl`, runtime-compiled with `Util::CompileShader(L"Data\\Shaders\\PhysicalLighting\\EyeStatsCS.hlsl", …, "cs_5_0")` like MeterCS. Two entries:
  - `CS_Histogram`:
    - the **same sampling** as the AE's `CS_Histogram`: SAMPLE_SPACING 8, stride 16, `hash2D` jitter, AdaptArea box from the AE settings (copy, do not include, the AE file);
    - luma = Rec. 709 of the frame × `SceneScaleInv` (the AE CB's value this frame);
    - 256 uint bins over log2 v ∈ [−24, +16]; bin 0 = zero / below range (counted, reported);
    - **own buffers**, independent of the user's AE mode. The classic AE range saturates at night (2^−8 × R0 = 98 cd/m²).
  - `CS_Stats` (1 group; thread 0 walks the bins as the 50a eye does):
    - total;
    - trimmed log-average (5 % / median + 3 EV);
    - median, p90, p95, p98, p99, bin-0 share;
    - writes 16 floats;
    - clears the histogram.
- Run `cmake -S . --preset=ALL` (new shader file in the install list, new header) with `VCPKG_ROOT=D:\community-shader-development\vcpkg`.

**Hook:**
- In `HistogramAutoExposure::Draw` (`HistogramAutoExposure.cpp:373`), after `timers->Begin(Util::GpuBucket::PPAutoExposure)` (≈`:465`) and before "Calculate Histogram" (`:471`): `globals::features::physicalLighting.DispatchEyeStats(inout_tex.srv, autoExposureCB->CB())`. This is before the fold branch, so it also runs when LE folds the exposure.
- Only when `PhysicalLighting::EyeStatsWanted()` = (master on && prerequisites && in world && !menuExcluded) || meterOn.
- Save / restore every CS binding it touches with a RAII class like `MeterCsBindings` (`PhysicalLighting.cpp:67`).
- No change to `histogram.cs.hlsl`, `adapt.cs.hlsl`, `exposure.hlsli`, `common.hlsli`, `localexposure.cs.hlsl`. `git diff 184be8e03 -- "features/Post Processing"` must be empty, so the PostProcessing ini is not bumped.

**Readback and pairing:**
- Extend `UpdatePreExposure` (`PhysicalLighting.cpp:315`): copy the stats buffer into a second 3-slot staging ring at the **same ring index** as the adaptation buffer copy. Each slot then pairs frame n's stats with frame n's adaptation buffer.
- Tag each slot with frame index, S, X_old (computed as `UpdatePreExposure` does: eye ⇒ divisor = buffer[0]; classic ⇒ clamp to the range), and X_carried (§3.2; in 52h always X_old / R0).
- Read 2 frames later with `MAP_FLAG_DO_NOT_WAIT`, as now.

**CPU eye:**
- New `PhysicalLighting::UpdateEye(dt)` called from `BeginFrame` after `UpdatePreExposure`:
  - Stats → `PhysicalEyeMath::Update`;
  - snap = the same conditions as P (loading menu, clock jump > 0.25 h, master switched on) + "first valid post-snap stats";
  - outputs X_eye, Φ = X_eye × R0 / X_old_lag, flags (floor active, ceiling active, adapting brighter / darker / steady).
- Store them in `Frame` (new fields `eyeX`, `phi`, `eyeFlags`, `eyeValid`).
- **Φ is not used by `Scale()` in 52h.** Add a comment and a one-line assert-style guard: `Scale` must not read `frame.phi` until a class has path Physical.

**Registry:**
- Add a static per-class table `{path, heldKind}` (§3.1) and a `Path` column in the Unit Registry table (`DrawSettings`, after the factor column).
- JSON registry entries gain `"path"`. All classes `"held (display)"` / `"held (ambient ratio)"` per the table; none physical in 52h.

**Meter additions** (debug only; nothing runs with the meter off):
- `Reading` / JSON `physical_lighting.current.eye` (and in every `captured[]`):
  - `mode: "shadow"`;
  - `stats {log2_avg, log2_median, log2_p90, log2_p95, log2_p98, log2_p99, count, below_range_share}` (raw, today-units);
  - `L_a_cd_m2`, `L_hi_cd_m2`, `ev100_adaptation`;
  - `exposure_ev_vs_clear_noon`;
  - `phi_ev` (= log2 Φ);
  - `floor_active`, `ceiling_active`, `state`;
  - `X_old`, `X_carried`;
  - `params {a, darkest_ev100, tau_bright_s, tau_dark_s, max_rate_evps, L_noon_cd_m2, L_hi_noon_cd_m2}`.
  - The panel shows three lines: "New eye (calculating only): scene EV100 …, would expose … EV vs today, floor / ceiling …, state …".
- `lux.lamps_by_subtraction` = measured − directional − ambient (signed). Panel: "Lamps (measured − sun/moon − ambient): … lx". The old estimate stays as `lux.lamps` (stable name) with `lamps_estimate_is_upper_bound: true`; panel label "Lamps estimate (upper bound: no shadows, no rooms)".
- `nearest_lights[]` (≤ 3) whose radius contains the spot's mean point, sorted by the existing unshadowed contribution. Each entry:
  - form ID (hex) and editor ID if the form has one;
  - distance in units and metres (× 0.01428);
  - radius;
  - flags (ISL / Linear, portal-strict, shadow caster, disabled);
  - lum(colour) × fade in today's units.
  - Use the visit already in `BuildSample` (`:1017–1060`). Panel: one line per light.
- F7 header (`DescribeForTrace` `:1456`): append `eye(shadow) phi … EV, EV100 …, floor|ceiling`.
- Keep every existing JSON name unchanged (52d–52g names are stable contracts).

**UI** (menu-placement rules: no new Developer fold; this page's existing Physics → Debug subsection):
- Status line (`:1490`): append `| new eye (calculating only): phi %+.2f EV`.
- Unit Registry: the `Path` column.
- No new checkbox, no new slider, no saved setting in 52h. Eye Params are constexpr defaults in `PhysicalEyeMath.h`, printed in the readout. The knobs arrive in 52i under Physics → Eye.

**Identity proof (master off = 52g; master on = 52g's master on):**
- by construction: no carrier, `Scale()`, AE shader, Lighting, SharedData or RT change;
- EyeStats dispatch and readback only behind `EyeStatsWanted()`;
- `git diff 184be8e03 --stat` limited to: PhysicalLighting.{h,cpp}, PhysicalEyeMath.h, HistogramAutoExposure.cpp (one hook), MeterCS.hlsl only if needed, EyeStatsCS.hlsl, PhysicalLighting.ini, BuildLabel.h, CMake listings;
- state in the spec how each was verified.

### 5.4 Validation tools to write / run

- `tools\eye52h\eye52h.cpp` (Phase 1 harness, cl /W4) → `tools\eye52h.log`.
- `tools\eye52h\replay52h.cpp`: reads meter JSON files (`meter-*.json`, F12 `perf-*.json`), recomputes `PhysicalEyeMath::Update` from each logged `eye.stats` + params, and reports the max difference of `exposure_ev_vs_clear_noon` / `phi_ev`. Target ≤ 0.01 EV. Run it on the agent's own synthetic JSON before delivery; the coordinator reruns it on the user's 52h captures.
- `tools\xaudit.ps1` (unchanged hits expected: 102 / 65 / 37 / 0 / 0) and `tools\iniver52a.ps1`.
- `tools\smoke52h.ps1`:
  - fxc 10.0.26100, `cs_5_0 /O3 /Ges` and the defines exactly as `Util::CompileShader`, install layout (staged `aio-stage\Shaders`);
  - EyeStatsCS (both entries) + MeterCS (all 16 feature-define combinations, as 52g);
  - 0 warnings.
  - No other shader is in scope (confirm with git diff).

### 5.5 Build, package, deliver

- Build: `tools\b52h.bat` in wt-ui: configure, then `cmake --build build/ALL --config Release`, 0 warnings. Then `cmake --install build/ALL --prefix build/aio-stage` (delete aio-stage first; never delete `build/ALL/aio`).
- Ini: `PhysicalLighting.ini` 1-0-3 → **1-0-4** (new shader file in its folder). Staged inis = FeatureVersions.h.
- Package `tools\pack52h.ps1`:
  - reference = `dist-test\cs-aio-batch52g.zip` (read only);
  - expected changed entries: CommunityShaders.dll, .pdb, Shaders/PhysicalLighting/EyeStatsCS.hlsl (new), Shaders/Features/PhysicalLighting.ini, plus MeterCS.hlsl only if it changed;
  - every other entry byte-identical (line endings as 52g's packaged copies);
  - `nvngx_dlssnr.dll` from 52g's zip (E67DEE209320CDAF);
  - delete stray `.7z` in `wt-ui\dist`.
  - Output `D:\community-shader-development\dist-test\cs-aio-batch52h.zip`.
- GUIDE `D:\community-shader-development\dist-test\GUIDE-batch52h.md`, Chinese, ≤3 sections:
  - what to install ("no recompile");
  - what changed: picture unchanged; new eye calculating only; meter lines;
  - the 5-row table from the zh brief §9 with verified F11 paths and a position table;
  - Phase 1's acceptance tables (LE off / on) in plain Chinese.
- Spec: `D:\community-shader-development\specs\spec-batch52h.md`:
  - Phase 1 results and proofs;
  - the Params with their meaning;
  - hook and binding audit;
  - pairing;
  - JSON schema;
  - identity proof;
  - smoke, build and package logs;
  - [V] / [I] labels.
- Report (English):
  - Phase 1 summary (chosen model, H1–H7, tables);
  - commits;
  - verified vs inferred;
  - menu paths;
  - costs (GPU time of EyeStatsCS from the PPAutoExposure timer bucket [I until measured]);
  - smoke;
  - deviations;
  - what the user should test first.
  - If a file write is refused, put the full text in the final message.

### 5.6 B1 acceptance and blocking defects

Accept 52h only if all of the following hold:
- Phase 1 passed H1–H7 with LE off and on.
- No error outside the agreed target bands > 1 EV (Q1).
- `replay52h` ≤ 0.01 EV.
- Master off and on look identical to 52g (user rows 1–2).
- No NaN / inf in any eye field across fast travel, menus, interiors, time skips.
- Static camera drift < 0.05 EV/min.
- 0 warnings; package diff exactly as listed.

---

## 6. Acceptance criteria and "known defects block delivery" (all steps)

A step is not delivered when any of these shows in the offline numbers or the self-tests. Fix it as a defect; never lean on LE or another switchable feature.

1. Any region shown above its clear-noon level while the sun descends (dusk sky brighter than noon included), LE off or on.
2. Any night region brighter than a day region of the same weather; any night region brighter than civil twilight.
3. Cloudy / overcast ground or frame brighter than clear at the same time.
4. Moon phase non-monotone; moonless not darker than full moon.
5. Clear noon on screen changed by > 0.1 EV (calibration anchor, Q2) without the user's agreement.
6. Max error vs the step's target bands > 1 EV in any region × phase × weather cell, unless it is a listed user-agreed style change. Never judged by averages.
7. Interiors, menus or item previews changed.
8. Any class not on its intended path (registry / Class Wobble / Physical Path Wobble), xaudit "missing" > 0.
9. Overflow (a class above its precision cap at its physical peak), NaN / inf, eye drift, oscillation.
10. Any reasonable toggle combination producing a defect above. Every group off must give 52g's look for that group.
11. Physical-sky change without an upstream alignment row.
12. Any per-mod / per-weather / per-time constant or branch.

---

## 7. Document conflicts and how this brief resolves them (latest user decision wins)

1. **51b acceptance** (max error vs the old reference frames ≤ 0.5 EV target, > 1 EV fail) vs **X (2026-11-22)**: meter-based validation against real references; night not anchored to the current picture.
   - The 51b harness also showed that no principled eye meets the old-frame target (§1.3).
   - Resolution: hard constraints + perception bands + meter; old-frame table is information only. Q1 confirms.
2. **51a / 51b moon = real × art factor (default 8)** vs **X: real moon (~0.26 lx)** so that moon shadows appear once the ambient floor is gone. Resolution: real moon; Art knob default 1.
3. **51a / 51b D2(a): "the eye acts only on natural light; lamps, fire, windows, emissive, stars, fog, rain, water untouched"** vs **X: all light physical**. Resolution: the held paths reproduce D2(a) only as a transition; every class becomes physical by B5 except Art fills and interiors.
4. **Night glow**: 51a 4.8e-4 cd/m² vs audit 2.5e-4 (range 1.7–2.7e-4). Resolution: cite and use a value in the literature range (B3).
5. **50a Night Darkness 100 % = "keep Classic's look"** (anchored to today) vs **2026-11-22 "night darkness not anchored to today"**. Resolution: under the master the physical eye's floor (EV100 −6) governs physical classes; the AE page's 50a settings keep governing held classes only.
6. **Audit A3 / A5**: illuminance metering as the eye's default input vs this plan's luminance-histogram default (M1, reuse; human adaptation follows field luminance). Resolution: Phase 1 evaluates both; M2 only if it passes a gate M1 fails.
7. **Audit A5 stage order** (stage 2 eye visible on its own; stage 3 sky + lamps together; stage 4 emitters including interiors) vs the small-steps rule and ④. Resolution: eye in shadow mode, then sun / sky / ambient, moon, exterior lamps, media; interiors never in B.
8. **Audit A4**: "interior ambient + Interior Sun = lamp constant" (interiors in stage 4) vs ④. Resolution: interiors held throughout B.
9. **Audit row 27 / A4**: window light driven by the CPU sky model × daylight factor vs **2026-11-24**: WSU untouched now; later windows as light portals for the real sun / moon. Resolution: Window class held in B; portal plan after C.
10. **brief-52a.zh** Art content mentions "各类灯强度这些旋钮" vs the AAA practice of one constant per class + exposure weight (and the no-per-mod rule: per-type intensities would need per-mod data). Resolution: B4 "Lamps at Night" exposure weight, not per-type sliders.
11. **51a "clear noon unchanged"** (one global sun constant chosen to keep noon) vs **X real sun constant**. Resolution: the sun is physical; the eye's calibration keeps clear noon unchanged on screen (Q2).
12. **physsky-skepticism** ("观感为准", 2026-10-16) vs **X** ("验收以测光表为主", 2026-11-22). Resolution: the meter and the constraints gate delivery; the user's visual A/B decides the Art knobs and defaults.
13. **A's P** is smoothed and rate-limited (fine in A, since the AE divides by the same S). Resolution: B uses the old eye's lagged exposure X_old_lag, unsmoothed, in Φ (§3.1). Not a document conflict; noted so nobody reuses P for Φ.
14. **The coordinator's summary vs the JSONs**: overcast "2–2.4 EV below clear" (cloudy reading is 1.8 EV); PBR residuals "+1 to +5 %" (measured +0.4 to +6.4 %). Minor; the numbers in §1.1 are the re-extracted ones.
15. **IBL vs "ambient from the physical sky, counted once"**: the user's IBL settings make IBL ~70 % of today's ambient. A's rule is "never force a user setting". Resolution deferred to B2's brief (open design item, §4 B2); possibly a user question then.
16. **CLAUDE.md** "Lighting 552 PS" vs spec-batch52a "Lighting PS 493" (logged permutations). Informational; irrelevant to B (no Lighting recompile).

---

## 8. User decisions needed before B1 starts (as asked in the zh brief §8)

1. **Eye acceptance target.** Recommended: hard constraints H1–H7 (by construction) + perception-model bands per phase + meter vs real references. Old-frame table as information only. (51b: best eye still 71 / 349 regions > 1 EV vs the old picture, max 2.75.)
2. **Clear-noon anchor.** Recommended: keep 52g's clear-noon picture (eye calibrated so Φ = 1 at clear noon). Alternative: a textbook sunny-16 camera, about 1 EV different; the exact size is known only after B2's sun calibration.
3. **B1 in shadow mode** (calculates, does not drive the picture). Recommended: yes. Alternative: fold B1 into B2: one package fewer, but eye errors and scene errors can no longer be told apart.
4. **Sunset exposed for the sky** (the highlight ceiling that makes "never brighter than clear noon" hold by construction): the ground at sunset darker, as in real sunset photos, LE lifting it. Recommended: accept. The alternative relaxes the 51b hard rule (sky may exceed noon).
