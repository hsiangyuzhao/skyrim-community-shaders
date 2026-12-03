#pragma once

#include "Buffer.h"
#include "OverlayFeature.h"

/// (52a) Sky > "Physical Lighting": unified physical units, package A (stages 0 + 1 of the X audit,
/// reviews/audit-unified-units-X-2026-11.en.md). Nothing here changes a value: every light carrier gets an explicit per-class
/// factor f(class) = cal(class) x S with cal = 1 (the 50e look), S = P (pre-exposure) x the Scene Scale Wobble self-test, and the eye
/// divides S back out. Master off: every factor is exactly 1.0f, P is not applied, the engine's own light / ambient values are never
/// touched, the shader scalars (FeatureData pads, EffectSceneCB tail, AE CB pad, cubemap CB) are exactly 1.0f.
/// The light meter (crosshair readout) works with the master on or off.
struct PhysicalLighting : OverlayFeature
{
	virtual inline std::string GetName() override { return "Physical Lighting"; }
	virtual inline std::string GetShortName() override { return "PhysicalLighting"; }
	virtual std::string_view GetCategory() const override { return "Sky"; }
	virtual bool IsCore() const override { return true; }
	virtual bool SupportsVR() override { return false; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Unified physical light units, package A: a light meter and the plumbing for physical light values (the picture does not change).",
			{ "Light meter at the crosshair: lux, cd/m2, EV100, split by light source",
				"Every light source goes through one conversion factor per light class",
				"Pre-exposure keeps the frame buffer in range; the eye divides it back out",
				"Self-tests: Scene Scale Wobble, Class Wobble, unit registry" }
		};
	}

	/// Light classes. Each has one factor f = cal x S (cal = 1 in 52a); the Class Wobble self-test pulses one of them.
	enum class Class : uint32_t
	{
		Sun = 0,              // outdoor directional light while the sun is the caster; clouds' sun light
		Moon,                 // outdoor directional light while a moon is the caster; clouds' moon light
		InteriorDirectional,  // interior directional light (lighting template / Interior Sun)
		Ambient,              // directional ambient (DALC) and everything built from it
		Sky,                  // physical sky LUTs (sun / moon glow in-scatter), vanilla dome, cloud vanilla colour, water fallback reflection
		NightGlow,            // physical sky night base light
		SunDisc,              // vanilla sun quad and glare
		MoonDisc,             // moon discs
		Stars,                // stars and Milky Way
		Lamps,                // point lights (Light Limit Fix, engine strict lights, effect point lights)
		LampsISL,             // point lights with the Linear flag (skip Linear Lighting's multipliers)
		Window,               // window lights and window glass (50c)
		Emissive,             // EmitColor (emissive meshes)
		Glow,                 // glow maps (incl. PBR emissive)
		FireMagic,            // fire and magic effects (additive / palette)
		EffectSelfLit,        // self-lit part of other effects, effect lights not following the scene (DLightColor)
		Precipitation,        // rain / snow particles, unlit smoke and mist
		Fog,                  // vanilla fog colours (forward, deferred, effects, water), EHF sky light, volumetric fog weather colours
		Water,                // water body colour
		CharacterLight,       // character rim light
		SnowRim,              // snow rim light
		SnowSparkle,          // snow sparkles
		Count
	};
	static constexpr uint32_t kClassCount = static_cast<uint32_t>(Class::Count);
	static const char* ClassName(Class a_class);

	struct Settings
	{
		bool Enabled = false;  // master "Physical Lighting"
	} settings;

	// ---- per-frame state (BeginFrame) ----
	struct Frame
	{
		bool active = false;       // master on and the prerequisites met and in the world: S applied
		bool prerequisites = false;
		std::string reason;        // why the master is greyed / inactive
		float S = 1.0f;            // P x wobble (1 exactly when inactive)
		float invS = 1.0f;
		float P = 1.0f;            // pre-exposure (smoothed, rate limited)
		float pTarget = 1.0f;      // previous frames' applied exposure / reference exposure
		float wobble = 1.0f;       // Scene Scale Wobble factor this frame
		float classWobble = 1.0f;  // Class Wobble factor this frame (on the selected class)
		uint32_t frame = 0;
		bool snapped = false;      // P snapped this frame (loading screen / time skip / switch-on)
		bool menuExcluded = false; // an item-preview / map / pause menu is open: S = 1
	} frame;

	// ---- self-tests (Debug; not saved) ----
	bool meterOn = false;
	bool sceneWobble = false;
	bool classWobbleOn = false;
	int classWobbleIndex = 0;
	double wobbleStart = 0.0;

	// ---- registry ----
	struct RegistryEntry
	{
		uint32_t lastFrame = UINT32_MAX;
		float lastFactor = 1.0f;
	};
	std::array<RegistryEntry, kClassCount> registry{};

	/// The factor of one light class this frame: cal (1) x S x (Class Wobble if this class). Exactly 1.0f when inactive. Marks the
	/// registry (applied this frame).
	float Scale(Class a_class);
	[[nodiscard]] bool Active() const { return frame.active; }
	[[nodiscard]] float SceneScale() const { return frame.S; }
	[[nodiscard]] float SceneScaleInv() const { return frame.invS; }

	/// Called first thing in State::Reset (once per frame, between Presents): P readback, S, wobble, menu exclusion.
	void BeginFrame();
	/// Top of State::UpdateSharedData: the engine's directional light colour and DALC carry this frame's class factor (written over the
	/// engine's own values, which are kept and put back as soon as the factor is 1 again; nothing is touched while it stays 1).
	void ApplyEngineLights();
	/// After GetFeatureBufferData: the FeatureData-carried light values x their class factor; the shader scalars in unread pad slots.
	void PatchFeatureData(unsigned char* a_data, size_t a_size);

	/// Unscaled engine values for CPU readers (meter, Linear Lighting's unlit scene scale, Ray Tracing's sun gate).
	[[nodiscard]] RE::NiColor EngineDirLightDiffuse(const RE::NiDirectionalLight* a_light) const;
	[[nodiscard]] RE::NiPoint3 EngineDalcTranslate() const;
	[[nodiscard]] const RE::NiTransform& EngineDalc() const;

	/// Light Limit Fix upload (after its culling): linear-flag lights and window lights get their class factor through the fade
	/// (ordinary lights through Linear Lighting's pointLightMult in FeatureData).
	float LightFadeScale(RE::NiLight* a_light, bool a_linear);
	/// Window glass (50c): the emissive colour scale (window / emissive class, through the emissive gamma); 1 at identity.
	float GlassColorScale();
	/// Dynamic cubemap history: S now / S at the previous update of that capture (0 = environment, 1 = reflections). 1 exactly off.
	float CubemapHistoryScale(int a_which);

	// ---- EffectSceneCB tail (Effect.hlsl) ----
	struct EffectScalars
	{
		float selfLit = 1.0f;     // EffectSelfLit
		float fire = 1.0f;        // FireMagic
		float unlit = 1.0f;       // Precipitation (unlit smoke and mist)
		float dLight = 1.0f;      // EffectSelfLit: engine DLightColor (effects not following the scene)
		float fog = 1.0f;         // Fog
		float normDiv = 1.0f;     // IBL effect normalisation x 1 / S (the floor stays absolute)
		float ambientRaw = 1.0f;  // raw (gamma) DALC readers: S / S^(1/ambientGamma)
	};
	EffectScalars GetEffectScalars();

	// ---- light meter (stage 0; 52d: two passes, time window) ----
	void SetupResources() override;
	void ClearShaderCache() override;
	/// (52d) Right before the deferred composite: Lighting's own deferred output, Masks.z, albedo and the sun's per-pixel visibility
	/// terms (shadow mask, contact shadows, cloud / terrain shadows, weather fog) and the composite's screen AO at the crosshair.
	void DispatchMeterPre(ID3D11ShaderResourceView* a_main, ID3D11ShaderResourceView* a_albedo, ID3D11ShaderResourceView* a_normalRoughness,
		ID3D11ShaderResourceView* a_masks, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_shadowMask, ID3D11ShaderResourceView* a_ssgiAo,
		ID3D11ShaderResourceView* a_reflectance);
	/// After the deferred composite: the final picture and the direct specular; then the readback copy. Only while the meter is on,
	/// only in the world, only when the pre pass ran this frame.
	void DispatchMeterPost(ID3D11ShaderResourceView* a_main, ID3D11ShaderResourceView* a_specular);

	/// (52d) Surface model for the direct / lamp estimate (debug, not saved): vanilla materials x VDM, True PBR x 1 / pi.
	int meterSurface = 0;
	static constexpr float kMeterWindowSeconds = 1.0f;
	/// (52g) The spot's diameter in % of the render width (debug, not saved; slider 1-15).
	float meterSpotPercent = 5.0f;
	static constexpr float kMeterDepthTolerance = 0.25f;  ///< (52g) pixels further than this from the spot's median depth are left out
	static constexpr float kMeterUnevenPct = 15.0f;       ///< (52g) spatial spread above this: the "uneven surface" note
	/// (52g) "Save Readings (JSON)": the meter's block (current + captured) into its own file next to the F12 saves.
	void SaveReadingsJson();
	std::string meterSavedFile;  ///< last file written by SaveReadingsJson (name only)

	struct Reading
	{
		bool valid = false;
		uint32_t frame = 0;
		// (52d) window: the numbers below are the mean over the window (components averaged before the divisions)
		float windowSeconds = 0.f;  // configured window length
		float windowSpan = 0.f;     // seconds the samples cover
		int samples = 0;
		bool full = false;          // the window covers its full length since the last reset
		float spreadMeasured = 0.f, spreadSun = 0.f, spreadAmbient = 0.f, spreadLuminance = 0.f;  // std / mean, %
		// raw buffer values: window mean, S removed (x 1 / S per frame before averaging)
		float3 rawLitPre{}, rawAlbedo{}, rawLitPost{}, rawSpecular{}, normalWS{};
		float rawMasksAmbientY = 0.f, rawShadow = 1.f, depth = 1.f, distance = 0.f;
		// raw single frame (the newest sample, x S as the buffers hold them)
		float3 lastLitPre{}, lastAlbedo{}, lastLitPost{}, lastSpecular{};
		float lastMasksAmbientY = 0.f, lastCentreShadow = 1.f, lastS = 1.f;
		float S = 1.f, P = 1.f;
		// the sun's factors (window means)
		float nl = 0.f, shadowMask = 1.f, contact = 1.f, cloud = 1.f, terrain = 1.f, fog = 1.f, visibility = 0.f;
		float aoVisibility = 1.f, aoDirectKeep = 1.f, aoAmbientKeep = 1.f;
		int surface = 0;
		// illuminance in lux (provisional R0), split
		float eMeasured = 0.f, eTop = 0.f, eDirectional = 0.f, eAmbient = 0.f, eDalc = 0.f, eIbl = 0.f, eLamps = 0.f, eSplit = 0.f, residual = 0.f;
		float residualPct = 0.f, residualPctOther = 0.f, transmittance = 1.f, materialMult = 1.f, eAfterAo = 0.f;
		// (52e) albedo: G-buffer vs the one direct light was multiplied by (Vanilla Fresnel), the floors, the wet caveat
		float3 rawAlbedoVf{};
		float rawReflectanceY = 0.f, albedoDirect = 0.f, albedoAmbient = 0.f, vfOneMinusR = 1.f;
		bool vanillaFresnel = false, vfApplied = false, wetPossible = false, lowAlbedo = false;
		int lampCount = 0;
		float luminance = 0.f;   // cd/m2 at the crosshair (the final composite: diffuse + specular + reflections, before fog)
		float emissive = 0.f;    // cd/m2 estimate: Lighting's output - albedo x E_split / pi
		float ev100Reflected = 0.f, ev100Incident = 0.f;
		float aeAdapted = 0.f, aeTarget = 0.f, aeDivisor = 0.f;  // adaptation buffer (cd/m2 of the eye's levels)
		std::string adaptation;  // brighter / darker / steady
		bool directionalIsSun = true;
		// (52g) the spot: pixels used of all in the disk, the ones left out by kind, size, median distance, spread of the per-pixel ratio
		float spotUsed = 0.f, spotTotal = 0.f, spotSky = 0.f, spotWater = 0.f, spotSkin = 0.f, spotOutliers = 0.f;
		float spotPercent = 0.f, spotRadiusPx = 0.f, spotMedianDepth = 0.f, spatialSpread = 0.f;
		// context
		std::string location, cell, time;
		uint32_t weather = 0;
		float sunElevation = 0.f, masserElevation = 0.f, secundaElevation = 0.f;
		int moonPhase = -1;
	};
	Reading current;
	std::deque<Reading> captured;  // "Capture Reading" (last 32)
	bool capturePending = false;   // (52d) Capture Reading waits until the window is full
	static constexpr size_t kMaxCaptured = 32;
	static constexpr float kR0 = 25000.0f;  // provisional: cd/m2 per buffer unit at S = 1 (the 50a eye's kSceneToNits)

	nlohmann::json MeterJson() const;
	std::string DescribeForTrace() const;

	// ---- UI ----
	void DrawSettings() override;
	void DrawOverlay() override;
	bool IsOverlayVisible() const override { return meterOn; }
	void LoadSettings(json& o_json) override;
	void SaveSettings(json& o_json) override;
	void RestoreDefaultSettings() override;

private:
	void UpdatePreExposure(float a_dt);
	/// (52d) One readback: S-free GPU values and the CPU estimate inputs of that frame.
	struct MeterSample
	{
		double time = 0.0;  // wall clock, seconds
		uint32_t frame = 0;
		float S = 1.f, P = 1.f;
		float4 raw[16]{};   // as read (x S where the buffer carries S)
		// S-free GPU values
		float3 litPre{}, albedo{}, litPost{}, spec{}, normal{}, position{};
		float ambientY = 0.f, restAfterAoY = 0.f, ambientAfterAoY = 0.f, depth = 1.f;
		float3 albedoVf{};          // (52e) G-buffer albedo / max(1 - R, 0.05) (slot 11)
		float reflectanceY = 0.f;   // (52e) YCoCg Y of the reflectance target
		bool vanillaFresnel = false;  // (52e) Vanilla Fresnel enabled this frame
		bool wetPossible = false;     // (52e) rain wetness or the hit point within the shore range: R may hold the water film
		float nl = 0.f, shadowMask = 1.f, contact = 1.f, cloud = 1.f, terrain = 1.f, fog = 1.f, visibility = 0.f;
		float ao = 1.f, directKeep = 1.f, ambientKeep = 1.f, centreShadow = 1.f;
		// (52g) the spot (slots 12-15)
		float nlVf = 0.f, visibilityVf = 0.f;
		float spotUsed = 0.f, spotTotal = 0.f, spotSky = 0.f, spotWater = 0.f, spotSkin = 0.f, spotMedianDepth = 0.f, spotRadiusPx = 0.f;
		float spatialSpread = 0.f;  // std / mean of the per-pixel ratio measured / estimated across the spot, %
		// CPU
		float sunLum = 0.f, sunTrLum = 0.f, lampSum = 0.f, dalcLum = 0.f, vdm = 1.f;
		int lampCount = 0;
		bool linearLighting = true, directionalIsSun = true;
	};
	std::deque<MeterSample> meterWindow;
	double meterWindowStart = -1.0;

	void ReadMeterResults();
	bool BuildSample(const float4* a_raw, MeterSample& o_sample) const;
	void AddSample(const MeterSample& a_sample);
	void ComputeWindowReading();
	void FillContext(Reading& a_reading) const;
	bool MenuExcludes() const;
	std::string PrerequisiteReason() const;
	static nlohmann::json ReadingJson(const Reading& a_reading);

	// pre-exposure readback ring (adaptation buffer, 4 floats)
	static constexpr int kRing = 3;
	winrt::com_ptr<ID3D11Buffer> aeStaging[kRing];
	bool aeStagingPending[kRing] = {};
	int aeRingIndex = 0;
	float logP = 0.0f;
	bool pInitialised = false;
	float lastGameHours = -1.0f;
	bool wasActive = false;
	float aeLastRead[4] = {};
	bool aeLastEye = false;

	// engine values kept while ours are written
	RE::NiTransform engineDalc{};
	RE::NiTransform writtenDalc{};
	bool dalcWritten = false;
	const RE::NiDirectionalLight* dirLightObject = nullptr;
	RE::NiColor engineDiffuse{};
	RE::NiColor writtenDiffuse{};
	bool diffuseWritten = false;
	float cubemapLastS[2] = { 1.0f, 1.0f };
	uint32_t cubemapLastFrame[2] = { UINT32_MAX, UINT32_MAX };

	// meter GPU side
	winrt::com_ptr<ID3D11ComputeShader> meterCS;
	bool meterCompileFailed = false;
	std::unique_ptr<StructuredBuffer> meterOut;
	std::unique_ptr<ConstantBuffer> meterCB;
	winrt::com_ptr<ID3D11SamplerState> meterSampler;
	uint32_t meterPreFrame = UINT32_MAX;  // frame of the last pre pass (the post pass copies only after one in the same frame)
	bool EnsureMeterShader();
	winrt::com_ptr<ID3D11Buffer> meterStaging[kRing];
	bool meterPending[kRing] = {};
	uint32_t meterFrameOf[kRing] = {};
	float meterSOf[kRing] = {};
	float meterPOf[kRing] = {};
	int meterRingIndex = 0;
	static constexpr uint32_t kMeterSlots = 16;  // (52g) 12 -> 16: the spot's albedo-weighted visibility, ratio, counts
	// (52g) The last reading's model per unit (S-free buffer units): direct light per unit visibility (m x colour x atmosphere) and lamps
	// (m x lamp sum), for MeterCS's per-pixel ratio (the spot's spatial spread).
	float meterSunScale = 0.f;
	float meterLampScale = 0.f;
	bool meterNoPixels = false;  // the last readback's spot had no usable pixel
};
