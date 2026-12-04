> **⚠ 已标记为不靠谱（用户 2026-11-21）**：49h/49i/49j 的物理光照方案（S 压缩、Physical Ambient、Physical Brightness 实现）全部作废，物理光照将基于四层模型从 49h 之前的代码重做。本文只作历史参考，不要据此做判断或移植代码；其中的现象记录可参考，成因和方案需在新基底上重新核实。

# Design: 49h stage 2 — physical outdoor lighting (weather hue) + Histogram Auto Exposure upgrade

Source: read-only design agent, 2026-11-20, based on branch batch49d (extracted copy in the session scratchpad). Tags: [V] verified, [E] estimated, [U] unverified. Coordinator decisions are marked **[Coord]**.

## 0. One global compression S (key idea)

**Real ratios cannot be used literally.**
- Sun : full moon ≈ 4e5 (18.6 EV); full moon : moonless ≈ 6.6–8 EV.
- kMAIN is R11G11B10 (smallest normal value 6.1e-5), and point lights, emissives, fire/magic and stars are authored in vanilla units.
- Today [V]: the user's sun is 2.0; Masser luminance ≈ 0.194, so sun : moon ≈ 3.4 EV.
  - Moon sky glow ×0.4 (moonGlowStrength, PhysicalSky.cpp:1091).
  - Night base = weather night sky × 0.2 + airglow floor (PhysicalSky.cpp:1286-1291). This makes moonless nights about 10× too bright relative to moonlit ones [E].
- Upstream defaults were roughly physical (sun 1e3, moon 5e-3, day/night exposure 1e-2 / 1e2), but Sky Fixes pins `exposure` to 1 (PhysicalSky.cpp:1676-1683).

**Proposal.**
- Every frame the CPU computes the real total horizontal illuminance E_real: sun × transmittance + sky from the sun + moons at the real 2.5e-6 ratio × phase + airglow, all with clouds applied.
- Map it: E_pipe = E_ref·(E_real/E_ref)^k.
- Multiply EVERY physical source (sun, moons, sky LUT, night base, clouds, ambient) by S = E_pipe/E_real. S is the old `exposure` variable brought back (PhysicalSky.cpp:1676-1755).
- k = 0.3, anchored so a clear sky with the sun at ~30° equals today's sun of 2.0. Resulting E_pipe:

| Scene | E_pipe | Note |
|---|---|---|
| Full moon high | ≈ 0.041 | 2.2 EV below today's 0.194 |
| Moonless | ≈ 0.0096 | |
| Civil twilight end | ≈ 0.088 | |
| Sunset | ≈ 0.43 | |
| Thick overcast day | ≈ 0.6–1.0 | |

- All of these stay at least 3 EV above the format floor.
- **[Coord]** k is NOT a user knob: put it on a slider in a collapsed "Developer" node only.

## A. Physical outdoor ambient with weather hue ("Physical DALC", C++ only)

Ambient consumers today [V]:
- Forward Lighting `Lighting.hlsl:4739-4774`: Color::Ambient(DALC·n) × DALCAmount + IBL (env + sky × skylighting, IBL.hlsli:114-118).
- DeferredComposite `:262-303`.
- RunGrass, DistantTree, Effect (lit), DynamicCubemaps fallback.
- RT ReflectShade `:247`; SSRT normalisation `ssrt_raymarch.hlsl:898,1509`.
- Volumetric fog `VolumetricFogLightScatteringCS.hlsl:231-236` (IBL or DALC).
- Not ambient-lit: water body colour (Water.hlsl:946,962), unlit effects (EffectUnlitSceneScale), cloud ambient (sky-view LUT × weather cloud colour).
- DALC source: `smState->directionalAmbientTransform`, copied at `State.cpp:849-850`. Rotate rows = colour channels, columns = axes; translate = mean of the six colours (Utils/Game.cpp:7-17).

Chosen source: the CPU `PhysicalSkyModel::SkyRay` (PhysicalSkyModel.h:50-55; already used by ComputeFogSkyLight, PhysicalSky.cpp:2124-2163), written into the engine DALC on the CPU. Every DALC consumer follows with zero Lighting/Grass/DistantTree/Effect/Composite recompiles.

Algorithm (every 4th frame, smoothed ~1.5 s):
1. **Sky radiance.** SkyRay over 48–64 upper-hemisphere directions using the S-scaled lights (sun with skyScale 1, moons at the real ratio with glow strength 1), plus the physical night base; project to L0+L1 SH.
2. **Clouds.**
   - Cover c, direct cloud transmission T_c.
   - E_sky = (1−c)·E_clear + c·κ·(E_dir,clear·(1−T_c) + E_clear), κ ≈ 0.25.
   - L1 × (1−c); add a CIE overcast zenith bias c·(1+2 sinθ)/3.
3. **Six axis values.** A(±x,±y,±z) = E(n)/π (sky only; the bounce stays in IBL env).
4. **Weather hue.**
   - Per axis, linearise the engine DALC colour with pow 1.8 and take chroma = c/lum(c).
   - Blend toward the LUT's sky chroma when the DALC is near black (confidence saturate(lum_gamma·255/8)); clamp saturation to ~0.6.
   - A_hue = chroma·lum(A). Same idea as WeatherFog::PhysicalFogColor.
5. **Write back.**
   - Encode ^(1/ambientGamma) when LL is on; rebuild T = mean, R[c][j] = (a₊ⱼ−a₋ⱼ)/2.
   - Write in EarlyPrepass, before reflections and the main pass.
   - Cache the engine value: detect whether the transform still equals our last write [U: engine refresh timing, per-object changes].
6. **IBL value overrides at upload** (FeatureBuffer.cpp:60, values only): DALCAmount := 1, SkyIBLScale := 0, EnvIBLScale := 1 (after stage 1 removes the self-feedback).

Night, twilight, overcast:
- **Moon direct.** hue(masserColor) × lum(sun) × 2.5e-6 × phase. Optional real phase curve: SkySync's crescent at 0.25 is ~10× too bright [V, SkySync.h:196-199].
- **Moon sky.** LUT with the moon at glow strength 1.
- **Airglow.** Weather night-sky hue at full-moon-sky luminance ÷ 25 (horizon ~2× zenith); constant, independent of phase; × S.
- **Under the toggle:** Sky Fixes skyScale (PhysicalSky.cpp:1396-1474) := 1; moon on clouds strength 0.5 → 1 and saturation 0.35 → 1; MoonDayFade no longer needed for brightness.
- **Twilight continuity** follows from S scaling everything. Stage 1 must first remove non-physical residuals: SunResidual 10% below the horizon (SkySync.h:179-181), and any path missing transmittance.
- **Cloud data, best first:**
  - (a) Cloud Shadows cube (R8; CloudShadows.cpp:285-311): one small reduce pass (+Z hemisphere mean, sun and moon taps) and an async readback with 2–3 frames latency;
  - (b) image space sunlightScale (State.cpp:860);
  - (c) moon visibility (Moon Glare colour);
  - (d) weather flags × currentWeatherPct;
  - (e) per-layer cloud alpha [U].
- **Interiors and non-Physical-Sky worldspaces:** no rewrite, S = 1. The AE curve still applies.

Remaining shader edits (cheap):

| Consumer | Change | Values carried in | Recompile |
|---|---|---|---|
| Volumetric fog sky light | Required: use the DALC branch (with SkyIBLScale 0 the IBL branch loses the sky) | Fog cbuffer flag | Seconds |
| Clouds (Sky.hlsl) | Ambient = physical sky irradiance × S × normalised weather cloud hue | Dead fields HorizonFixData.AnchorOffset/Altitude/Flags (SharedData.hlsli:654-660; C++ PhysicalSky.h:503). Reading them changes only the Sky shader; SharedData text untouched | Sky only |
| Stars (Sky.hlsl) | × (night base now ÷ today's reference) | Same dead fields | Sky only |
| Water body colour | × R_amb = lum(physical DALC) ÷ lum(linearised engine DALC) | Dead field | Water only |
| Unlit effects | EffectUnlitSceneScale from the physical now/day ratio | — | C++ only |
| Moon disc | Radiance cap scaled by moon irradiance now ÷ reference | — | C++ only |

Stage 2 recompile total: PP auto-exposure shaders, fog CS, Sky.hlsl, Water.hlsl. No Lighting.hlsl, no SharedData/Color change.

## B. Histogram Auto Exposure upgrade

Today [V]:
- UI EV = log2(L/0.125) (HistogramAutoExposure.cpp:287); histogram log2 L −8..+13 (histogram.cs.hlsl:15-17).
- Geometric mean of all samples (:117-118); linear-domain lerp (:119), AdaptSpeed 0.6.
- User clamp [−0.5, +0.4] means the night is fixed at ×2.04.
- Purkinje uses the unclamped value (exposure.hlsli:91-97, correct); ToD/Interior arrays unused.
- AE runs post-upscale, first in the PP chain, before Bloom / Lottes / HDR.

Design:
- **Range.** MinLogLum −15, range 23 (EV −12..+11), passed in the cbuffer; Classic keeps −8/21.
- **Expected EVs at k = 0.3 [E]:**

| Scene | EV |
|---|---|
| Noon | ≈ 0 (snow/sky +1..+2) |
| Overcast | −1 |
| Sunset | −2.2 |
| Civil twilight end | −4.5 |
| Full moon | −5.6 |
| Quarter moon | −6.6 |
| Moonless | −7.7 (overcast −8.7) |
| Torch interior | −2.6..−1.3 |
| Dungeon | −5..−8 |

  Adaptation clamp [−9.5, +5].
- **Target.**
  - Trimmed log mean between 10% and 95% (256-thread prefix scan in CS_Average).
  - Optional centre weight (Gaussian σ 0.3, centre ×3).
  - Optional sky weight ×0.5 at the far plane [U: render-res depth post-upscale].
- **Stability.**
  - 0.2 s log-domain EMA of the target.
  - Deadband: rate × smoothstep(0.10, 0.35, |ΔEV|).
  - Asymmetric log-domain adaptation: into dark τ ≈ 3.5 s, into bright τ ≈ 0.8 s; slew limits 1.5 / 3 EV/s.
  - Snap on loading screens / fast travel / time skips (SkySync's hours-passed test) and on the first frame; freeze while menus are open.
- **Compensation curve instead of a night knob.**
  - EC(ev) = −α·softplus(EV_ref − ev) + β·softplus(ev − EV_hi) + EC_user; exposure clamped at EV_min (below it the scene darkens 1:1).
  - Defaults: α 0.6, EV_ref −1, EV_min −6.5, β 0.25, EV_hi +1.5.
  - Results: full moon −2.8 EV on screen (today −3.1), moonless −4.5, sunset −0.7, torch interior −0.6, dungeon −2.4 (today ~−4.5).
  - On-screen night darkness ≈ α × k × (real EV difference). α is the only look control.
- **adaptationSB → 4 floats.**
  - [0] effective divisor L_a·2^(−EC_curve) (keeps adapt.cs, Local Exposure's fused path and NR ToneCurveCS.hlsl:116 valid, with Integration.cpp:373-383 returning the wide range in the new mode);
  - [1] raw smoothed L_a (Purkinje, readouts);
  - [2] filtered target;
  - [3] linear EC_curve.
- **Local Exposure pivot** (LocalExposure.cpp:396) includes SB[3].
- **Purkinje** reads SB[1]; new-mode defaults StartEV −3, MaxEV −7.5; the user's strength 0.07 is kept.
- **Cost:** < 0.02 ms GPU; CPU sky integration ~20–50 µs every 4th frame.
- **Menu** (PP > Histogram Auto Exposure page):
  - "Exposure Mode": Auto (follows Physical Lighting) / Classic / Physical.
  - Physical sub-items: Dark Scene Compensation (α), Full Adaptation Above, Darkest Adapted Scene, Bright Scene Boost, Adapt Into Dark / Into Bright, Ignore Darkest % / Brightest %, Centre Weight, Sky Weight, Hold Small Changes.
  - Status line: scene EV, target, EC, final exposure.
  - Classic shows today's controls.
- **Migration.** New JSON keys with defaults; Classic reproduces today bit for bit.

## C. Staging, A/B, risks

**Toggles.**
- Master "Physical Lighting". **[Coord]** Put it on the same Physical Sky "Scene Lighting" tab as stage 1, not the General section.
- Stage-2 checkboxes:
  1. Real sky ratios
  2. Physical ambient
  3. Overcast from measured clouds
  4. Clouds, stars and water follow
- Status lines: S in EV, E, cloud cover, R_amb.
- Off = exactly today: S = 1, no DALC write, the user's IBL values, Classic AE.

**Order.**
0. Stage 1
1. AE upgrade
2. Group 1
3. Group 2 + fog CS
4. Groups 3–4
5. Tune α / EV_min with the user

**Risks.**
1. History of "physically correct" fixes looking worse; mitigated by checkboxes, the day-anchored k, and α as the only look control.
2. Fixed-unit content (torches, emissives, fire/magic, stars, bloom) ~+2 EV brighter on screen at night; the user can lower LL point-light/emissive multipliers.
3. Night noise gets +2–3 EV gain (RT/RTAO/SSGI noise, banding); DLSS-G 3x amplifies it.
4. Engine DALC write timing / per-object DALC [U].
5. NAT storm/fog mood becomes physics + cloud estimate; only the hue is kept.
6. Night shadows darker relative to lit areas: physical sky ≈ 15–25% of the moon vs weather DALC ≈ 40%.
7. Interiors/dungeons ~1–2 EV brighter than today at α 0.6.

**In-game checks.**
1. Clear full-moon field, master off/on.
2. Sunset → night continuity.
3. Torch-lit town, in and out of buildings.
4. Clear vs overcast day.
5. Day ground ↔ sky and snowfield (no pumping, same day look).

Also add the exposure EV and S to the F7 trace header.

## User decisions 2026-11-20 on the extra items
- **IN:** 2 (sun/moon light handover by elevation, 41c), 3 (stars follow the adapted sky brightness), 4 (retire settled old options — per-item consent; inventory agent running).
- **OUT:** 1 (procedural sun: the user never uses it, finds it ugly → a retirement candidate instead), 5 (HDR sun brightness, later).
