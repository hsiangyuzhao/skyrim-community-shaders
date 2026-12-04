# Brief: batch 52e — light-meter fixes, SSS soft shadows, foliage shadow flicker switches (implementing agent, English)

User decision (2026-12-03): build 52e with all five items below in one package. Read `D:\community-shader-development\CLAUDE.md`,
`specs/brief-52d.md`, `specs/spec-batch52a.md` §13 (52d meter), `dist-test\GUIDE-batch52d.md`. Every new behaviour gets a runtime
switch (or a switch that triggers a small recompile — say which) so the user can A/B in one session.

Worktree `D:\community-shader-development\wt-dlssnr`: `git switch -c batch52e batch52d` (1744fbca5). Build/package in `wt-ui` only;
one heavy job at a time; local commits only (trailer `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`); kBuild 52e; never modify
D:\iniRePather-Skyrim (SettingsUser.json in overwrite is the user's live config, read-only). **No SharedData struct change**, no new `#if`
in Lighting.hlsl. Bump the ini Version of every feature whose shaders change. The game may be open (not profiling): builds OK.

## A. Light meter turns the picture white (bug, root cause verified by the coordinator)
`PhysicalLighting::DispatchMeterPre` (runs right before the Deferred Composite in `Deferred::DeferredPasses`) binds CS b12 = PerFrame, b0,
s0, then sets CS **b12, b0, s0 to null**. The composite reads FrameBuffer PerFrame at b12 but never binds it itself (DeferredPasses binds
b12 [+ b13 on VR] once near the top and the composite relies on it). Fix: in DispatchMeterPre and DispatchMeterPost save the previous CS
bindings of every slot the meter touches (CB b0, b12; sampler s0; SRV t0–t7, t25, t45, t60; UAV u0) with CSGet*, restore them afterwards
(Release the Get references). Audit everything else bound once earlier in DeferredPasses and reused later. State in the report which 52d
panel values the bug corrupted (post-composite: luminance/EV100 reflected, emissive estimate, "after screen AO", eye adaptation) and which
were not (pre-pass measured/sun/ambient).

## B. Albedo clamp (bug, proven)
`PhysicalLightingMeterMath.h` divides measured and ambient by `max(albedoY, 0.04)` while emissive uses the unclamped albedo. A plank with
albedo 0.024 read −26 % instead of +18 %. Lower the floor to ~0.005; below ~0.03 show a grey "dark surface — reading less reliable" note;
use the same albedo in every formula (measured, ambient, after-AO, emissive).

## C. Vanilla Fresnel albedo (likely; verify via the user's toggle)
In Lighting.hlsl the deferred MAIN uses the full albedo (`color += diffuseColor*baseColor`, then × vertexColor) but the G-buffer albedo is
`baseColor*vertexColor*(1 − reflectance)` when Vanilla Fresnel is enabled (`#elif defined(VANILLA_FRESNEL) … outputAlbedo *= 1 - reflectance`).
The user has Vanilla Fresnel on. So measured is high by 1/(1−R) (≈ +10–19 % at grazing view on specular-flagged materials); ambient
(Masks.z × outputAlbedo) is unaffected. Fix in the MeterCS pre pass: bind the REFLECTANCE render target, per pixel when
`vanillaFresnelSettings.Enable` and Surface Model = Vanilla: aEff = albedo / max(1 − R, 0.05); measured = π·R0·Y(MAIN)/Y(aEff); ambient keeps
Masks.z / Y(albedo_G). Show "Vanilla Fresnel 1−R = x" as its own line. Caveat: with shore wetness the target holds max(R, wetR) — detect or
flag "near water, Fresnel correction approximate". Optional ≤1 %: compute lit/albedo luminance with the same YCoCg-Y weights as Masks.z.
Offline: re-run the 52d bridge numbers (spots B, C, D in `specs/spec-batch52a.md` / the coordinator's table below) through the new math.
| spot | N·L | measured | sun | ambient | residual | albedo |
| B | 0.72 | 65810 | 44630 | 11320 | +15 % | 0.054 |
| C | 0.71 | 39980 | 43850 | 6600 | −26 % | ≈0.0237 (clamped) |
| D | 0.72 | 63860 | 44170 | 10890 | +14 % | — |

## D. Screen Space Shadows (sun) soft shadows — user request
User: since our SSS fix, SSS can cast very sharp shadows at certain angles (RT-like); because it is screen-space they appear/disappear with the
view, which clashes with the soft shadow map. Add the SSPLS pattern to SSS: `EnableSoftShadows` (default on) + `SoftShadowScale` slider
(SSPLS has `EnableSoftShadows = true`, `SoftShadowScale = 2.5f` — read how SSPLS widens its penumbra with occluder distance and mirror it in
the SSS raymarch / its 3x3 edge blur). Default tuned so the SSS penumbra is close to the shadow map's softness at typical distances; explain
the choice. **If SSS's settings are mirrored into SharedData's FeatureData, do not change the layout** — use the existing
`Unused1`/`Unused2` fields in `ScreenSpaceShadows::Settings` (or another existing spare) and say so; otherwise put the fields in SSS's own
cbuffer. Menu: the Screen Space Shadows page, next to the existing options. SSS shaders only recompile (not Lighting) — verify.

## E. Foliage shadow flicker (sun shadow map path, leaves not ray traced)
User data (premises): flicker over canopies and ground vegetation in sunlight; happens with RT fully off, with Trees and Plants = Shadow map
and Trunks only; gone only with Trunks and leaves; SSS off does not help; Upscale Preset Quality/DLAA, SR preset K, and "Soft Sun Shadow on
Forward Objects" off show **no visible change**; only DLSS SR preset **L** calms it a little (not fully). Read-only research (verified by
coordinator): the deferred shadow mask in `package/Shaders/Utility.hlsl` (~618–660) rotates its 16-tap Poisson filter every frame
(`InterleavedGradientNoise(PositionCS.xy, FrameCount)`), relying on the upscaler to average it; on thin swaying foliage the upscaler keeps
little history, so it shows. Also the shadow-pass cut-out samples `TexBaseSampler.SampleBias(…, SharedData::MipBias)` (~551) — the DLSS
negative mip bias in shadow-map/depth passes (less likely dominant, since the Quality/DLAA change did nothing, but cheap to A/B).
Implement two switches (Shadows-related page where the sun shadow options live — follow the menu-placement rule; no new Developer section):
1. **"Stable Sun Shadow Filter"** (default on): the RENDER_SHADOWMASK filter rotation no longer depends on FrameCount; anchor the
   per-pixel rotation to the surface (e.g. hash of world/light-space position quantised to the shadow texel of the cascade) so the pattern
   sticks to the world when the camera moves instead of crawling. Keep the same tap count/radius. Check grass/RunGrass and any other
   consumer of the same filter.
2. **"Shadow Map Cut-outs Without Upscaler Mip Bias"** (default on): bias 0 under RENDER_SHADOWMAP / RENDER_DEPTH(+shadow) passes for the
   alpha-test sample.
How the switch reaches Utility without a SharedData change: prefer an existing spare field the Utility shader already reads; otherwise a
compile define via GetShaderDefines with a recompile of Utility on flip (then the switch is a "requires recompile" toggle — say how long) and
remember the descriptor→define mapping rule (bump where CLAUDE.md says). Smoke-compile all Utility permutations (SE, real define sets). If the
filter change could alter shadow softness/bias visually beyond the noise, say how.
If neither switch removes the flicker in the user's test, the next step would be a temporal history for the engine sun mask — do NOT build
that now; just note in the spec where it would go.

## Verify
Build 0 warnings; smoke-compile every changed shader (SE, real define sets, scratchpad baselines; Utility, SSS shaders, MeterCS); master-off
identity of Physical Lighting unchanged; Lighting.hlsl untouched (confirm). Append "## 14. § 52e" to `specs/spec-batch52a.md` for A–C and a
short `specs/spec-batch52e.md` for D–E.

## Package
`dist-test\cs-aio-batch52e.zip` from 52d + changed files (nvngx_dlssnr.dll byte-identical; ini versions vs FeatureVersions.h; stray .7z
removed; 52d stays). Chinese `dist-test\GUIDE-batch52e.md`: replaces 52d; recompile: which shaders and how long (Utility, SSS, meter);
list every default-on change that alters the picture (D, E1, E2); ≤3 paragraphs; absolute paths; F11 locations verified in the ImGui code;
≤5-row table 开关位置 | 变化内容 | 如何测试 | 期望行为:
1. E1 + E2 on/off under a sunlit canopy (RT off or Trunks only) — flicker gone/reduced;
2. D: SSS soft shadows on/off and the scale — sharp SSS shadows soften, no pop vs shadow map;
3. A: Light Meter on — picture unchanged;
4. B/C: meter on the bridge planks, Vanilla Fresnel (F11 → Lighting → Vanilla Fresnel → Enable Vanilla Fresnel) on/off — residual within ±5 % both ways;
5. Capture Reading in the scene list → F12 → send JSON.
Report in English: commits, per item what changed and why, verification, package path/size.
