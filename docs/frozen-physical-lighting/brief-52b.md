# Brief: batch 52b — physical lighting package A (52a) carried onto the 50r baseline (implementing agent, English)

User decision (2026-11-29): 50r is the new baseline; resume the unified-physical-units plan by carrying package A (52a, never
installed by the user) onto 50r unchanged in content. Read `D:\community-shader-development\CLAUDE.md`, `specs/spec-batch52a.md`
(the full technical contract of 52a — it stays the contract), `specs/brief-52a.md`, and `dist-test\GUIDE-batch52a.md` (user-facing tests).

52a = two commits on batch50f (b2d1caef9): `75e56713a feat(52a): physical lighting package A, meter and plumbing` and
`e400d5cf6 fix(52a): effect IBL normalisation folds exactly at 1` (branch `batch52a`).

Worktree `D:\community-shader-development\wt-dlssnr`: `git switch -c batch52b batch50r` (50r = the cleanup baseline, the commit the
coordinator names when dispatching), then `git cherry-pick 75e56713a e400d5cf6`. Build/package in `wt-ui` only; one heavy job at a time;
local commits only (trailer `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`); kBuild 52b; never modify D:\iniRePather-Skyrim.

50r = `fc65ac65a` (tag baseline-50r). Also delete the stray empty file `src/Features/RayTracing/Shaders/TraceAOCS.hlsl.new`
(committed by accident during 50b–50q; check nothing references it) in a separate small commit.

## Conflicts / re-verification
- 50f → 50r changed RayTracing.cpp heavily, Lighting.hlsl (SSPLS ranking, 50p/50q), SSPLS.hlsli, BackendSkin, PointLights, the RTAO
  passes, capture code. Resolve keeping **every 50r behaviour** and **every 52a carrier** exactly. 52a's single RT CPU line (spec §6,
  "keeps its 50e meaning") must be re-checked against 50r's code.
- Re-check spec-batch52a's carrier list (the audit rows #1–#70) against 50r: any light path added or changed after 50f (50g–50q:
  e.g. RTPLS remainder ray / Lighting t44, area emitters of merged groups, window beams, RTAO capture, SSPLS changes) that adds light to the
  picture must go through `PhysicalLighting::Scale(class)` like the rest, or be listed in the spec as not needing it with the reason.
  RT shadow / AO visibility terms are ratios (no unit) — state that, do not scale them.
- Rules: no new `#if` in Lighting.hlsl beyond what 52a already had (hang onto existing #elif chains); SharedData changes exactly as 52a
  (no new ones); bump the ini Version of every feature whose shaders changed relative to 50r (at least those 52a bumped); D3D12 root
  signature: if anything RT-side changed, serialize offline (≤ 64 DWORDs; tool `tools\aocap\aorootsig.exe`).

## Verify
- Build 0 warnings; smoke-compile every changed shader's permutations (SE only, game's real define sets, scratchpad baseline caches).
- Identity proof as in 52a: master off → bit-identical shaders' math to 50r where 52a promised it (the spec's identity arguments), master
  on → factors exactly 1 except P handled by the eye. Re-run whatever offline self-checks 52a's spec lists.
- Append a "§ 52b re-base" section to `specs/spec-batch52a.md` (conflicts, re-checked carriers, new carriers, verdicts [V]/[I]).

## Package
`dist-test\cs-aio-batch52b.zip` from 50r + changed files; nvngx_dlssnr.dll byte-identical copy; ini versions vs FeatureVersions.h; stray
.7z removed. Chinese `dist-test\GUIDE-batch52b.md` based on GUIDE-batch52a.md: replaces 50r; first start recompiles Lighting (~25 min)
+ Effect (~10 min) + small ones (state the total); ≤3 paragraphs; ≤5-row table 开关位置 | 变化内容 | 如何测试 | 期望行为 (first: master on/off
shows no difference; second: Scene Scale Wobble motionless; then the meter use); F11 locations verified in the ImGui code; absolute paths;
list everything that is on by default and could change the picture (expected: nothing).
Report in English: commits, conflicts and how resolved, carriers added after 50f, verification results, package path/size.
