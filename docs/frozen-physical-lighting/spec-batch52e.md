# Spec batch 52e — Screen Space Shadows soft shadows (D), sun shadow-map flicker switches (E)

Brief `specs/brief-52e.md`. Items A–C (light meter) are in `specs/spec-batch52a.md` § 14. Branch `batch52e` (wt-dlssnr) = `batch52d`
(`1744fbca5`) + `6c01bbbe4`; kBuild 52e. Every new behaviour is a runtime switch (no recompile on a flip). [V] = verified in code or by a
tool run, [I] = inferred / estimated.

## 1. D — Screen Space Shadows: Enable Soft Shadows + Soft Shadow Scale

User report: since the SSS fix, Screen Space Shadows can cast razor-sharp sun shadows at some angles (RT-like); being screen-space they
appear / vanish with the view and clash with the soft shadow map.

### 1.1 Layout decision

`ScreenSpaceShadows::BendSettings` is **not** mirrored into SharedData / FeatureData: it is copied into SSS's own constant buffer
(`RaymarchCB`, b1, shared by RaymarchCS and EdgeSmoothCS) [V: no SharedData field, `common.settings = bendSettings`]. The two new
settings still take the existing spare slots so the 48-byte struct and both static_asserts stay: `Unused1` → `float SoftShadowScale`
(default 6.0), `Unused2` → `uint EnableSoftShadows` (default 1). Saved in the SSS JSON (`EnableSoftShadows`, `SoftShadowScale`;
missing keys → the defaults, so existing setups get Soft Shadows on). ScreenSpaceShadows ini 2-1-7 → 2-1-8. Only SSS's runtime-compiled
compute shaders change; nothing Lighting includes (Lighting includes `ScreenSpaceShadows/ScreenSpaceShadows.hlsli`, unchanged) [V grep].

### 1.2 How it widens the penumbra (SSPLS pattern for the sun)

SSPLS: penumbra at the receiver = source size × (receiver − blocker) / (blocker − light), capped at 8 px, sampled with 4 rotated taps per
step. For the sun (light at infinity) that is **occluder distance along the light × the sun's angular diameter**; SSS's scale multiplies
the real sun disc (0.53° = 0.00925 rad). The Bend ray march cannot take perpendicular taps (its samples are a 1-D line in LDS), so the
work is split:

- **RaymarchCS / bend_sss_gpu.hlsli** (uniform `[branch]` on Soft Shadows; the old loop is kept verbatim for off): the march also records
  the first sample whose shadow after the contrast is ≥ 0.5 (`depth_delta < (C − 0.5) / C`), i.e. the nearest occluder. Its distance on
  screen: (first_hit + 1) × pixels per sample; the penumbra width on screen = that × angle / screen_rate, where screen_rate =
  |L.xy − s·L.z| (the same term RT_CASTER_MASK uses for world units per sample; the view distance cancels). Radius = width / 2, capped at
  `SSS_MAX_PENUMBRA_PIXELS` = 8 render px (as SSPLS), written / 8 into a new R8_UNORM texture (u1; 0 = lit / no occluder), created on
  first use at the size of the SSS textures and cleared each frame while Soft Shadows is on.
- **EdgeSmoothCS** (runs every frame anyway; per frame and spatial only — the hard-constraints rule 3 for visibility terms): with Soft
  Shadows on, a blocker search (12 Vogel-disc taps over the 8 px disc, reading the penumbra texture, shadow and depth only where a radius
  is stored) gives the darkness- and same-surface-weighted mean radius around the pixel (lit pixels next to a shadow need it too); if it
  is ≥ 1 px, a 16-tap depth-aware disc blur of that radius replaces the 3×3 smoothing, else the 3×3 smoothing runs as before. The disc is
  turned by a fixed per-pixel IGN angle (no frame term, nothing to crawl). Thin shadows of distant occluders get lighter as they widen
  (physically right).

### 1.3 Default (6) — why

Shadow maps here are PCF: their soft edge has a constant width in world units (16-tap Poisson disk of a fixed radius in cascade texels),
independent of the occluder distance. With the user's SkyrimPrefs (fShadowDistance 6000, iShadowMapResolution 2048, iNumSplits 2) the
first cascade is roughly 1.5–2 world units per texel and the Poisson disk a few texels in radius, so the shadow-map edge is ≈ 5–10 units
(7–14 cm) wide [I: cascade extents and fPoissonRadiusScale are engine values not in the user's ini]. SSS with scale S gives
width = d × 0.00925 × S: at S = 6, 2.8 units for an occluder 50 units (0.7 m) away, 5.5 at 100 (1.4 m), 11 at 200 (2.8 m) — about the
shadow map's softness for casters 1–2 m away, where the sharp SSS shadows of posts, railings and branches stood out, while staying sharp
where an object touches the ground (feet, rocks). The 8 px radius cap bounds the far end. The slider (0–20) lets the user match it.

### 1.4 Cost [I, not measured]

March: +3 ALU per sample in the soft loop (the loop is unrolled twice in the binary: 61.9 KB vs 26.8 KB at SAMPLE_COUNT 160; first-use
compile 0.48 s vs 0.17 s); smoothing: 12 R8 loads per pixel, + the 16-tap blur only near shadows. Estimate +0.05–0.15 ms at 2560×1440;
the Performance Overlay's Screen Space Shadows row shows it (A/B with the checkbox).

### 1.5 Menu

F11 → Lighting → Screen Space Shadows → General (open by default), after Shadow Contrast: **Enable Soft Shadows**, **Soft Shadow Scale**
(disabled while Soft Shadows is off). [V `ScreenSpaceShadows::DrawSettings`]

## 2. E — sun shadow-map flicker on foliage (two runtime switches)

User premises: flicker on canopies and ground plants in sunlight with RT off / Trees and Plants = Shadow map or Trunks only; SSS off,
Quality / DLAA, preset K and Soft Sun Shadow on Forward Objects change nothing; DLSS preset L calms it a little.

### 2.1 How the switches reach Utility.hlsl (no SharedData change, no recompile on a flip)

`SharedData::Batch39Flags` is an existing uint in the SharedData cbuffer (b5) that Utility.hlsl already reads (LODStippleThreshold) [V].
Two free bits: **bit 5 = Stable Sun Shadow Filter**, **bit 6 = Shadow Map Cut-outs Without Upscaler Mip Bias**
(`Batch39Engine::ShaderFlag::StableSunShadowFilter / ShadowMapNoMipBias`; `Batch39Engine::ShaderFlags()` sets them from
`VolumetricShadows::Settings`, written by `State::UpdateSharedData` every time SharedData is updated). The bit constants are local
`static const uint`s in Utility.hlsl (`kStableSunShadowFilterFlag`, `kShadowMapNoMipBiasFlag`), **not** in SharedData.hlsli, which
Lighting includes (no Lighting cache-key change). A flip costs nothing: the next SharedData update carries it; the shader branches on it
(uniform `[branch]`). The only recompile is the one-time rebuild of the Utility permutations after installing 52e (its source changed;
the cache invalidates by content): Utility shaders are small (fxc ≈ 0.1–0.3 s each; 438 logged permutations took ~8 s on 14 jobs
offline) — in game well under a minute in the background, only for the permutations actually used. No GetShaderDefines mapping changed,
so no cache-version bump.

### 2.2 E1 — Stable Sun Shadow Filter (default on)

`RENDER_SHADOWMASK` with `SHADOWFILTER == 3` (the engine's 16-tap Poisson; the user's setup): 52d rotated the disk per pixel by
`InterleavedGradientNoise(PositionCS.xy, FrameCount)` — a new rotation every frame, left for the upscaler to average. With the bit set
the rotation comes from `StableShadowFilterRotation`: pcg3d hash of the position quantised to **one shadow texel of the cascade in use**
(texel size = 1 / (|linear part of ShadowMapProj along the map's axes| × shadow-map width)). Position: full-screen mask (RENDER_DEPTH)
= camera-relative position + `CameraPosAdjust` (world); per-object mask = its model-space position (static objects: world-fixed; skinned:
camera-relative world, so their pattern can drift with the camera — rare in this pass). The same rotation feeds the cascade-1 blend and
the focus shadows. Same tap count (16), radius and compare values as before.

- Visual effect beyond the noise: the average softness is unchanged; the temporally averaged disk (smooth) becomes a fixed per-texel
  pattern — a fine still grain along penumbrae, texel-sized up close where a texel covers several pixels (stable, world-locked, so DLSS
  keeps it as surface detail instead of flicker). No bias / threshold change, so no shadow acne / peter-panning change.
- Other consumers [V grep]: RunGrass reads the shadow mask texture (t1 Load) → grass gets the stable mask automatically. Forward objects
  (ShadowSampling.hlsli in Lighting / "Soft Sun Shadow on Forward Objects") are untouched (Lighting not touched); spot / point-light shadow
  masks (RENDER_SHADOWMASKSPOT / PB / DPB) keep their per-frame rotation (lamp shadows, outside this item).

### 2.3 E2 — Shadow Map Cut-outs Without Upscaler Mip Bias (default on)

Utility.hlsl `TexBaseSampler.SampleBias(…, SharedData::MipBias)`: under `RENDER_SHADOWMAP` (every shadow-map pass: sun cascades,
clamped, parabolic / PB lamps; also the RENDER_DEPTH + RENDER_SHADOWMAP combinations the yaml logs) the bias is 0 while bit 6 is set.
MipBias = log2(render / output) (− 1 more for DLSS) — e.g. ≈ −1.6 at DLSS Quality — sharpens the alpha-tested leaf texture for the
camera; in a shadow map (its own texel density, cascades moving with the camera) it picks sharper mips than needed → more aliased,
flickering cut-outs. Visual effect beyond the noise: leaf / grass shadow cut-outs come from a blurrier mip — their alpha-test coverage
can shift slightly (canopy shadows a touch lighter or fuller at distance) [I]. The camera's depth prepass (RENDER_DEPTH without
RENDER_SHADOWMAP) keeps the bias (it must keep the same pixels as the main pass).

### 2.4 Menu

F11 → Lighting → Volumetric Shadows → new section **"Sun Shadow Map"** (below "Sun Shadow on Effects", above Advanced): **Stable Sun
Shadow Filter**, **Shadow Map Cut-outs Without Upscaler Mip Bias**. Volumetric Shadows is the page that already holds the sun-shadow
options the user tested ("Soft Sun Shadow on Forward Objects"); it is a core feature (always present). No Developer section.

### 2.5 If neither switch removes the flicker — next step (not built)

A temporal history for the engine sun mask: a compute pass after the engine's RENDER_SHADOWMASK writes `kSHADOW_MASK` and before deferred
Lighting reads it — the same place Ray Tracing merges its sun visibility into the mask (`RayTracing::FinishPrepass`, the last of
`Deferred::PrepassPasses`) — reprojecting last frame's mask by depth and the previous camera matrices (motion vectors of the frame are not
written yet there), with a neighbourhood clamp; it would have to respect specs/ssrt-denoise-hard-constraints.md rule 3 (visibility terms
per frame + spatial) as an explicit, switchable exception, which is why it is not done here.

## 3. Verification

- Build (`tools/b52e.bat r1`, log `tools/build52e-r1.log`): 0 compiler / linker warnings (the pre-existing FidelityFX CMake deprecation
  notice only) [V].
- Smoke (`tools/smoke52e.ps1`, fxc 10.0.26100, SE, /O3, real define sets; base = 52d's packaged Shaders, new = base + the 52e files;
  scratch `s52e`): **489 / 489 compile, 0 warnings, new and base** [V]: every Utility.hlsl permutation of shader-validation.yaml (438: PS
  + VS, SHADOWSPLITCOUNT=3 + the feature set of smoke52a) + 5 synthetic SHADOWFILTER=3 sun-mask permutations (full screen ± FOCUS_SHADOW,
  per object, TREE_ANIM, SKINNED); RaymarchCS at SAMPLE_COUNT 80 / 120 / 160 / 240 / 320 / 360 / 480 × ± TERRAIN_BLENDING × ±
  RT_CASTER_MASK (28); EdgeSmoothCS ± TERRAIN_BLENDING; MeterCS × 16.
- Lighting.hlsl, SharedData.hlsli, everything Lighting includes: no diff vs 52d [V `git diff 1744fbca5 -- package/Shaders/Lighting.hlsl
  package/Shaders/Common` = 0 lines; RaymarchCB / bend / EdgeSmooth not included by any Lighting file].
- Staged ini Versions = FeatureVersions.h, 46 / 46 (`tools/iniver52a.ps1`) [V].
- Not verifiable offline (RenderDoc unusable): the flicker and the SSS softness in game → GUIDE rows 1–2.

## 4. Commit, package

- `6c01bbbe4` feat(52e): meter bindings, albedo; SSS soft; sun shadow flicker switches (local only; A–E).
- Package (`tools/i52e.bat` after deleting aio-stage, `tools/pack52e.ps1`, log `tools/pack52e.log`; reference = the 52d zip, read only):
  `dist-test/cs-aio-batch52e.zip` **274,782,205 bytes**, 393 entries; vs 52d exactly 10 entries differ: CommunityShaders.dll / .pdb,
  Shaders/Utility.hlsl, Shaders/PhysicalLighting/MeterCS.hlsl, Shaders/ScreenSpaceShadows/{RaymarchCS.hlsl, RaymarchCB.hlsli,
  EdgeSmoothCS.hlsl, bend_sss_gpu.hlsli}, Shaders/Features/{PhysicalLighting.ini, ScreenSpaceShadows.ini} (40 text files given 52d's
  bytes back; changed files given 52d's line-end style); nvngx_dlssnr.dll = 52d's (E67DEE209320CDAF); DLL label "52e"; stray .7z in
  wt-ui\dist deleted. 52d's zip / GUIDE stay in `dist-test`. GUIDE `dist-test/GUIDE-batch52e.md`.
