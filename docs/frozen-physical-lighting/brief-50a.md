# Brief: batch 50a — redo base + RT fixes (fill lights, particle blocks) + physical lighting redo stage 1 (eye + display)

Coordinator brief, English. User-facing texts (GUIDE, menu tooltips stay English in code) — GUIDE in Chinese, plain language, absolute paths.
User go: 2026-11-21 ("如果明晰则可以开始修复的代码工作，并且正式开始原生的4层物理光照模型"). The RT fixes ship in this package (no separate package).

## Read first (in this order)
1. `D:\community-shader-development\CLAUDE.md` (rules; note the banner: 49h-49j physical lighting is marked unreliable).
2. `specs\redo-base-classification-2026-11.md` — base construction (Option A), KEEP/MIXED/DROP, risks R1-R10.
3. `reviews\redo-design-review-2026-11.md` — architecture (option B: vanilla-anchored scene + physical eye), §4 staging, §6 lessons.
4. `specs\brief-rt-snap-particles-2026-11.md` — the two RT fixes (part 1 fill lights, part 2 particle grid), both APPROVED.
5. `specs\spec-batch49k.md`, the 49l commit message (`cc4ff6b1f`), `specs\spec-batch49m.md`.

## Setup
- Worktree `D:\community-shader-development\wt-ui` only. Branch `batch50a` from `490770416` (49g). Local commits only, no push/tag.
  `src/BuildLabel.h` kBuild = 50a. Commits end with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.
- The user may be in game (not profiling): compiling is allowed; one heavy job (full build or fxc smoke) at a time. If told the user is
  profiling, pause heavy jobs.

## Phase 0 — base (commit series, no new code)
- Follow `redo-base-classification-2026-11.md` §3.1 steps 1-11 with **Option A** (one Lighting recompile on first launch; accepted —
  CLAUDE.md: recompile time is not a reason to cut fixes). Include step 10 (49k `8ea7a3330`).
- Then also pick the non-physical 49l/49m commits: `cc4ff6b1f` (49l screenshot HUD notification), `214f68e39`, `ab33d8f0b` (49m RT
  point-light switches). Skip `f51e55eb8` (kBuild/ini only). Resolve conflicts by hand; they touch RT/overlay files only.
- Verify with §3.2 (expected final state per file) and the post-build grep list (must return nothing). Record any deviation.
- Risks to carry forward, not to fix in this package: R2 (cloud-alpha double application in CloudMoonLight), R3 (S2 night clouds) — they
  belong to stage 2; list them in the spec's "next stages" section.

## Phase 1 — RT fixes
Implement `specs\brief-rt-snap-particles-2026-11.md` parts (1) and (2) exactly as written (fill lights = own position + large emitter,
r_e = distance to the nearest visible emitter; particle grid trilinear + position-based blend with the per-pixel surface visibility; 49m
"Smooth Shadow Edges (extra rays)" default off). Separate commits per part.

## Phase 2 — physical lighting redo, stage 1 (eye + display, no scene change)
Implement `redo-design-review-2026-11.md` §4 "Stage 1" with these amendments:
- **Master switch** (new mode on/off) in the owning post-processing menu; **master off is bit-identical to the base** (Classic AE etc.).
  With master on and the stage-1 defaults the picture must match the base as closely as the design allows (Night Darkness 100 %,
  Minimum Visibility 0, mesopic 0, hue preservation off). No forced overrides of any user setting (lesson §6): Local Exposure stays
  whatever the user has; the eye mode reads the user's existing switches.
- **Hue preservation must be generic** (user flagged the 49j Lottes-only version as ad hoc): one option that wraps WHICHEVER tone curve
  is selected — apply the curve to a scalar norm of the colour (state which: max channel or luminance, and why), scale RGB by
  curve(norm)/norm, and blend towards the per-channel result as the norm approaches the curve's white/peak so very bright colours still
  reach white. Same behaviour for every curve the colour-grading shader offers; default off; off = bit-identical.
- Interiors: stage 1 applies the same eye rule everywhere (no interior special case); its defaults reproduce the base, so the interior
  question (design review Q4) is deferred to stage 3. Do not add interior rules.
- Self-test "Scene Scale Wobble" (Developer section) as specified; it must leave the picture perfectly still.
- AE cbuffer layout: apply R5 (replace `float pad[3]` by `float3 pad` or packoffset, offsetof asserts) if you append fields.
- Recompile: post compute shaders only (seconds). No Lighting change in this phase.

## Out of scope for 50a (list in the spec, do not touch)
Stages 2-4; window-beam day/night colour (`reviews\analysis-window-beam-daycycle-2026-11.md`, to stage 3 tint); SSRT specular (user's
call); Lighting-shader translucent RT depth switch; Water 47i upward-normal assumption; design review open questions Q1-Q9 except where
stage 1 needs a default (use the defaults above).

## Ground rules
- Build `cmake --build build/ALL --config Release`, 0 new warnings (VCPKG_ROOT=D:\community-shader-development\vcpkg; re-run
  `cmake -S . --preset=ALL` when files are added/removed). Smoke every changed shader across all logged permutations, SE only, real define
  sets (tools under `D:\community-shader-development\tools`). Lighting smoke is unavoidable once (Option A): run it, report the result.
- No SharedData.hlsli / Color.hlsli struct changes; no new `#if` blocks in Lighting.hlsl (Option A's Lighting change is the classified
  base content only).
- Bump the ini Version of every feature whose shaders change; after `cmake --install build/ALL --prefix build/aio-stage` check ini
  Versions vs FeatureVersions.h.
- Every new behaviour behind a simple runtime switch in its owning feature menu; default = the fix; off = exact previous behaviour.
- Verify before you claim (file:line); label inferences. Stop and report if something needs a forbidden change, if a GPU cost exceeds
  ~0.5 ms at the user's settings (4K output, DLSS render 1920x1080-2560x1440, RT point lights High), or if Phase 0 diverges from §3.2.

## Delivery
- Package `D:\community-shader-development\dist-test\cs-aio-batch50a.zip` per CLAUDE.md (DLL from this build; `nvngx_dlssnr.dll`
  byte-for-byte from `dist-test\cs-aio-batch49m.zip`; remove stray .7z in dist/). Full smoke in the background after packaging; report.
- GUIDE `D:\community-shader-development\dist-test\GUIDE-batch50a.md` (Chinese, ≤3 sections: 装什么 / 改了什么 / 先看哪条):
  - 装什么: replaces 49m; first launch recompiles Lighting (~25 min) plus post / Effect / RT shaders; nothing to clear.
  - 改了什么: every default-on change, incl. 49m "Smooth Shadow Edges" now off, the combo rename + Snap migration, the base dropping all
    49h-49j physical-lighting code (what the user will see differently vs 49m with Physical Brightness off: should be nothing major —
    say what could differ, per R4).
  - 先看哪条: ≤5 rows, 4 columns 开关位置 | 变化内容 | 如何测试 | 期望行为, each with the full F11 path verified in DrawSettings
    (left category > entry > tab/section > position, neighbours). Use the two RT rows from the RT brief, plus stage 1: (a) master on/off at
    noon = no visible change; (b) night outside a town, Night Darkness 100 % -> 60 %; (c) Scene Scale Wobble = picture still.
  - Plus a location table for every new option.
- Spec `specs\spec-batch50a.md`: phase 0 deviations, per item file:line, switches + locations, costs, next-stage notes (R2, R3, Q1-Q9).
- Report back in English: commits per phase, verified vs inferred, switch locations, costs, smoke results, what to test first.
