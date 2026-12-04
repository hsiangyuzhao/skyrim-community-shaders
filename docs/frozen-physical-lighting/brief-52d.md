# Brief: batch 52d — light meter: time-averaged readings + explain/fix the noon residual (implementing agent, English)

User report (2026-11-29, 52c in game, Riverwood bridge, noon, clear, DLSS on): the meter's numbers jump fast and periodically within a
range. User's underlined jumping values: Illuminance (measured), EV100 incident, sun, Luminance, distance. User's own read: DLSS jitter —
the coordinator agrees from the code (treat as premise, verify): `MeterCS.hlsl` reads one frame of the 3x3 pixels at the centre, and
**normal, depth (distance) and shadow come from the single centre pixel**; DLSS's per-frame sub-pixel jitter (a repeating Halton cycle)
moves these samples over the normal-mapped planks, so N·L (→ sun), distance and the lit/albedo ratio change every frame. Stochastic RT
shadow / RTAO noise in the pre-temporal buffers adds to it. Captures are therefore single-frame snapshots — unusable for package B
calibration. The user approved fixing it.

Same screenshot, second issue (do NOT assume a cause; find it in code and numbers):
```
Illuminance (measured) 5.108e+04 lx   EV100 incident 14.32
sun 7.193e+04 lx | ambient 9619 lx (DALC 2167, IBL and rest 7453) | lamps 0 lx (0)
residual -3.046e+04 lx (-60 %): an unlisted light source here
Luminance 872 cd/m2  EV100 12.77  emissive estimate 0 cd/m2
Eye: adapted 542.3 cd/m2, target 537.3 cd/m2, steady
P 1.414  S 1.414  distance 1005 units  shadow 1.00
Tamriel / RiverwoodBridge  day 178, 12:00  weather 00012F89
Raw: lit 0.04933  albedo 0.042  ambient Y 0.007248  (x S, provisional R0 25000 cd/m2 per unit)
```
Measured (lit − direct specular)/albedo is ~40 % below sun+ambient. Check by arithmetic: π·0.007248/0.042·25000/1.414 ≈ 9.6k = ambient ✓;
π·0.04933/0.042·25000/1.414 ≈ 65k before removing specular, so specular ≈ 0.0107 → 51k. Effective sun in the picture ≈ 41k vs the
estimate 72k (ratio ≈ 0.58). Note albedo 0.042 sits right at the 0.04 clamp. Candidates to check against the actual Lighting/deferred
code path for this surface (do not guess — trace it): Physical Sky transmittance or other shader-side sun multipliers missing from the CPU
estimate (the code comment says "before the atmosphere's transmittance"); Linear Lighting conversions (dir light, vanillaDiffuseMult,
albedo linearisation — is G-buffer albedo the same albedo the shader multiplies with?); TruePBR / PBR diffuse term (energy
conservation, 1/π convention) if this wood is PBR; cloud shadows / terrain shadows / skylighting acting on the sun; N·L from the bump
normal vs what the shader uses; specular subtraction correctness; the ambient term double-counted or not. Outcome: either the meter's
estimate is wrong (fix the estimate so the residual is ~0 on an ordinary sunlit surface) or there is a real multiplier the meter does not
list (list it as its own line, named). Prove it with numbers from this screenshot. A residual >10 % on plain sunlit ground must not ship.

Read `D:\community-shader-development\CLAUDE.md`, `specs/spec-batch52a.md` (meter sections and §11/§12), `dist-test\GUIDE-batch52c.md`.
Code: `src/Features/PhysicalLighting.cpp/.h` (DispatchMeter, ReadMeterResults, ComputeReading, MeterJson, the panel ~line 1066),
`features/Physical Lighting/Shaders/PhysicalLighting/MeterCS.hlsl`.

Worktree `D:\community-shader-development\wt-dlssnr`: `git switch -c batch52d batch52c` (batch52c = 8e88eef6d). Build/package in
`wt-ui` only; one heavy job at a time; local commits only, trailer `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`; kBuild 52d;
never modify D:\iniRePather-Skyrim. Do not touch Lighting.hlsl or any shader-cache-compiled shader. MeterCS (runtime-compiled by
Util::CompileShader, tiny) may change if useful (e.g. average the normal/depth over the 3x3 too) — then bump the Physical Lighting ini
Version. The game may be running (user testing, not profiling): building is allowed; do not run timing experiments.

## Part 1 — time-averaged readings
- Keep a time window (default 1.0 s, by wall-clock, not frame count; frame-generated frames do not exist here) of per-frame readings.
  The panel shows the **window mean** for every number (measured, EV100 incident, sun/moon, ambient, DALC, IBL, lamps, residual,
  luminance, EV100, emissive, distance, shadow), and beside the key ones (measured, sun, ambient, luminance) the spread as ±% (std/mean)
  plus the sample count. Spread > 15 % on measured → a short orange hint "unsteady spot — move the crosshair to a flatter, matte place".
- Reset the window when the aim moves (mean distance or hit position jumps > 5 % / camera rotates noticeably) — show "settling (n/N)"
  until the window is full; Capture Reading during settling waits until full (or captures with a "partial" flag — pick one, say which).
- Capture Reading and the F12 JSON / F7 trace header store the window mean + spread + sample count + window seconds (keep the single-frame
  raw slots too, labelled). JSON field names stable and documented in the spec.
- Prefer averaging the components (lit, albedo, spec, masks, N·L·shadow etc.) before the divisions where that is more correct, and say what
  you chose.

## Part 2 — the residual
As above. Fix or relabel, with the arithmetic shown in the report and in the spec.

## Verify
Build 0 warnings; MeterCS compiles (fxc, SE) if changed; offline: feed the screenshot's raw numbers through the new ComputeReading path (a
small test harness or a worked calculation) and show the residual before/after. Master-off identity unaffected (the meter is debug-only;
say so). Append "## 13. § 52d" to `specs/spec-batch52a.md`.

## Package
`dist-test\cs-aio-batch52d.zip` from 52c + changed files (DLL/PDB, plus MeterCS + ini if changed; nvngx_dlssnr.dll byte-identical copy;
ini versions vs FeatureVersions.h; stray .7z removed). Move 52c's zip+GUIDE to `dist-test\withdrawn\` only if the user has not installed it
— **the user HAS installed 52c**, so keep 52c where it is. Chinese `dist-test\GUIDE-batch52d.md`: replaces 52c; no shader recompile (state
whether the tiny meter shader recompiles, seconds); ≤3 paragraphs; absolute paths; F11 locations verified in code; ≤5-row table
开关位置 | 变化内容 | 如何测试 | 期望行为: (1) numbers steady on the bridge-like spot, spread shown; (2) residual on plain sunlit ground within
±10 % (or the new named line explains it); (3) Capture Reading in the scene list → F12 → send JSON; plus anything else you changed.
Report in English: commits, root cause of the residual with numbers, what the panel shows now, verification, package path/size.
