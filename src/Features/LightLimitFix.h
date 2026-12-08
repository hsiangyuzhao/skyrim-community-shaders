#pragma once

#include "Buffer.h"

#include <array>
#include <chrono>
#include <unordered_map>
#include <unordered_set>

struct LightLimitFix : Feature
{
private:
	static constexpr std::string_view MOD_ID = "99548";

public:
	virtual inline std::string GetName() override { return "Light Limit Fix"; }
	virtual inline std::string GetShortName() override { return "LightLimitFix"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
	virtual std::string_view GetCategory() const override { return "Lighting"; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Light Limit Fix removes the vanilla game's 4-light limit, allowing unlimited dynamic lights in scenes.\n"
			"This dramatically improves lighting quality and enables more realistic illumination scenarios.",
			{ "Removes 4-light limit",
				"Unlimited dynamic lights",
				"Improved lighting quality",
				"Enhanced visual realism",
				"Enhanced visual realism" }
		};
	}

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	enum class LightFlags : std::uint32_t
	{
		PortalStrict = (1 << 0),
		Shadow = (1 << 1),
		Simple = (1 << 2),

		Initialised = (1 << 8),
		Disabled = (1 << 9),
		InverseSquare = (1 << 10),
		Linear = (1 << 11),
	};

	struct PositionOpt
	{
		float3 data;
		uint pad0;
	};

	struct alignas(16) LightData
	{
		float3 color;
		float fade = 1.0f;
		float radius;
		float invRadius;
		float fadeZone;
		float sizeBias;
		PositionOpt positionWS[2];
		uint128_t roomFlags = uint32_t(0);
		stl::enumeration<LightFlags> lightFlags;
		uint32_t shadowMaskIndex = 0;
		uint32_t rtShadow = 0;  ///< (46b) Ray Tracing point-light shadow tag (RayTracing::PointLightTag; 0 = none); was pad0
		uint falloffBlend = 0;  ///< (50c) Lamp Falloff: half floats (blend t << 16 | t x calibration k); 0 = the light's own curve (hlsli: pad1)
	};
	STATIC_ASSERT_ALIGNAS_16(LightData);
	static_assert(sizeof(LightData) == 96);  // LightLimitFix/Common.hlsli Light

	struct ClusterAABB
	{
		float4 minPoint;
		float4 maxPoint;
	};

	struct alignas(16) LightGrid
	{
		uint offset;
		uint lightCount;
		uint pad0[2];
	};
	STATIC_ASSERT_ALIGNAS_16(LightGrid);

	struct alignas(16) LightBuildingCB
	{
		float LightsNear;
		float LightsFar;
		uint pad0[2];
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(LightBuildingCB);

	struct alignas(16) LightCullingCB
	{
		uint LightCount;
		uint pad[3];
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(LightCullingCB);

	struct alignas(16) PerFrame
	{
		uint EnableLightsVisualisation;
		uint LightsVisualisationMode;
		float pad0[2];
		uint ClusterSize[4];
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	PerFrame GetCommonBufferData();

	struct alignas(16) StrictLightDataCB
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint Flags;  // (47h) was pad0. kStrictFlagSunDepthCheck: RayTracing::SunMaskDepthCheckActive() (Lighting.hlsl, forward draws)
		LightData StrictLights[15];
	};
	STATIC_ASSERT_ALIGNAS_16(StrictLightDataCB);

	static constexpr uint kStrictFlagSunDepthCheck = 1u;  // (47h) LightLimitFix.hlsli kStrictFlagSunDepthCheck
	static constexpr uint kStrictFlagSkipWaterSpecular = 2u;  // (47i) LightLimitFix.hlsli kStrictFlagSkipWaterSpecular
	static constexpr uint kStrictFlagOwnRtOnly = 4u;  // (53p) LightLimitFix.hlsli kStrictFlagOwnRtOnly (RayTracing::OwnRtShadowOnly)
	static constexpr uint kStrictFlagNearby = 8u;    // (53w) PointLightShadows.hlsli kStrictFlagNearby (RayTracing::OwnRtNearby; Lighting tests 4 + 8)
	static constexpr uint kStrictFlagHairOwn = 16u;  // (53aj) PointLightShadows.hlsli kStrictFlagHairOwn; bits 24 - 31: the hair-layer tag (RayTracing::HairOwnStrictBits)
	uint previousStrictFlags = 0;
	StrictLightDataCB strictLightDataTemp;

	std::unique_ptr<ConstantBuffer> strictLightDataCB;

	int eyeCount = !REL::Module::IsVR() ? 1 : 2;
	bool previousEnableLightsVisualisation = settings.EnableLightsVisualisation;
	bool currentEnableLightsVisualisation = settings.EnableLightsVisualisation;

	ID3D11ComputeShader* clusterBuildingCS = nullptr;
	ID3D11ComputeShader* clusterCullingCS = nullptr;

	std::unique_ptr<ConstantBuffer> lightBuildingCB;
	std::unique_ptr<ConstantBuffer> lightCullingCB;

	eastl::unique_ptr<Buffer> lights = nullptr;
	eastl::unique_ptr<Buffer> fogLightIds = nullptr;  // (49b) RT fog / particles: Ray Tracing source id per light (t53)
	eastl::vector<uint32_t> fogIdsData;
	eastl::unique_ptr<Buffer> clusters = nullptr;
	eastl::unique_ptr<Buffer> lightIndexCounter = nullptr;
	eastl::unique_ptr<Buffer> lightIndexList = nullptr;
	eastl::unique_ptr<Buffer> lightGrid = nullptr;

	std::uint32_t lightCount = 0;
	// (53h) The lights last uploaded (lights buffer order) and the eye they are relative to: Ray Tracing's reflection lamp list (Shadows
	// for Off-screen Hits) is built from the same numbers ReflectShadeCS reads.
	eastl::vector<LightData> lastLights;
	RE::NiPoint3 lastLightsEye{};
	float lightsNear = 1;
	float lightsFar = 16384;

	RE::NiPoint3 eyePositionCached[2]{};
	bool wasEmpty = false;
	bool wasWorld = false;
	int previousRoomIndex = -1;
	uint previousShadowBitMask = 0;

	Util::FrameChecker frameChecker;

	virtual void SetupResources() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void RestoreDefaultSettings() override;

	virtual void DrawSettings() override;

	virtual void PostPostLoad() override;
	virtual void DataLoaded() override;
	virtual void ClearShaderCache() override;

	float CalculateLightDistance(float3 a_lightPosition, float a_radius);
	/// (46b) The light as LLF uploads it, without position and rooms: colour, flags, ISL radius / fade, lodDimmer,
	/// shadow-map slot. Shared with Ray Tracing's point-light selection (the same numbers for the same light).
	static void FillLightData(RE::BSLight* a_bsLight, RE::NiLight* a_niLight, LightData& o_light);
	void SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition, bool a_cached = true);
	void UpdateLights();
	void UpdateStructure();
	virtual void Prepass() override;

	static inline float3 Saturation(float3 color, float saturation);
	static inline bool IsValidLight(RE::BSLight* a_light);
	static inline bool IsGlobalLight(RE::BSLight* a_light);

	struct Settings
	{
		bool EnableContactShadows = false;
		bool EnableLightsVisualisation = false;
		uint LightsVisualisationMode = 0;
		uint32_t LightCensusKey = VK_F6;  ///< (45o) Diagnostics > Light Census capture key; 0 = none
		// (53q) "Lights Without a Shadow Slot: Keep Lit": an omni / hemi engine shadow light the engine gave no shadow-map slot this frame
		// (shadowLightIndex 255) is uploaded as an ordinary light (no Shadow flag) instead of being dropped; Ray Tracing traces it as a
		// non-native source. Spot / window-beam / directional shadow lights keep 53p's rule (their cone exists only in the mask). Off = 53p.
		bool KeepSlotlessLit = true;
		// (53s) "Keep Lit: Also Beyond Shadow Distance" (with KeepSlotlessLit; off = 53r): an omni / hemi engine shadow light takes the larger of
		// the engine's lodDimmer and the ordinary-light distance fade (EffectiveLodDimmer): the engine dims a slotless shadow light to 0 past
		// fInteriorShadowDistance / fShadowDistance while ordinary lights at that distance stay at 1.
		bool KeepLitBeyondShadowDistance = true;
		// (53q) "Lights Fade In and Out": per light a smoothed lodDimmer (time constant kPresenceSeconds): a static light fades in when it
		// appears or its lodDimmer jumps, and a copy of it fades out when it leaves the engine's lists. Actor / player / effect / window-beam
		// lights and lights that move pass through. Cleared on interior / worldspace changes and after pauses. Off = 53p.
		bool PresenceFade = true;
		// (47i) (47m) "Skip Engine Water Point-Light Highlights" is permanent: the engine's own water point-light highlight passes
		// (NUM_SPECULAR_LIGHTS) are not drawn; the clustered water loop lights the water with every light (Water.hlsl). Old key
		// SkipEngineWaterHighlights is ignored.
	};

	/// (53q) KeepSlotlessLit while Light Limit Fix is loaded (FillLightData, Ray Tracing's selection).
	[[nodiscard]] static bool KeepSlotlessLitActive();
	/// (53s) Lights Fade In and Out: how far a light had faded in at the last UpdateLights (smoothed level / its target, 0 - 1; 0 for a light
	/// not tracked: new to the lists); -1 when Lights Fade In and Out is off (Ray Tracing's Fade Without Flashes then has nothing to follow).
	[[nodiscard]] static float PresenceShare(const RE::BSLight* a_light);
	/// (53s) The lodDimmer Light Limit Fix (and Ray Tracing's selection) uses for a light: the engine's, or for an omni / hemi shadow light with
	/// Keep Lit: Also Beyond Shadow Distance, max(engine, OrdinaryLodDimmer). Render thread.
	[[nodiscard]] static float EffectiveLodDimmer(RE::BSLight* a_light);
	/// (53s) The fade an ordinary (non-shadow) light gets at this light's distance from the camera: indoors the cell's light fade distances
	/// (its lighting template's when it inherits them): 1 before Light Fade Begin, linear to 0 at Light Fade End; outdoors the game's
	/// fLightLODStartFade / fLightLODRange (read at run time): 1 - ((d - start) / range)^2 past start.
	[[nodiscard]] static float OrdinaryLodDimmer(const RE::BSLight* a_light);

	// (53q) Lights Fade In and Out: per light (BSLight address; the NiLight tells a new light at an old address apart).
	static constexpr float kPresenceSeconds = 0.28f;    // time constant of the smoothed lodDimmer
	static constexpr float kPresenceDrop = 0.02f;       // a copy of a light that left fades out to this level, then goes
	static constexpr float kPresenceMoveUnits = 4.0f;   // the light's node moved more than this since last frame: passes through
	static constexpr double kPresenceGapSeconds = 0.2;  // a longer gap between frames (pause, loading): no fades, copies cleared
	static constexpr float kPresenceJumpUnits = 4096.0f;  // the player moved farther than this since last frame (fast travel): no fades
	static constexpr std::uint32_t kPresenceClassifyBudget = 4;  // new lights the census classifier reads per frame for it (cached, shared with RT)
#pragma warning(push)
#pragma warning(disable: 4324)  // LightData is alignas(16)
	struct Presence
	{
		const void* niLight = nullptr;
		LightData data{};                    // the last upload without lodDimmer (fade = before lodDimmer); no position / rooms
		RE::NiPoint3 pos{};                  // its world position (the copy's)
		RE::NiPoint3 anchor{};               // its node's parent world position (the movement test)
		std::array<RE::NiNode*, 8> rooms{};  // its room / portal nodes (pointers only, never read: the copy's room bits)
		std::uint8_t roomCount = 0;
		bool roomsOverflow = false;  // more rooms than kept: no copy
		bool portalStrict = false;
		bool hasData = false;
		bool dynamic = false;     // by its census category (actor / player / effect / window beam)
		bool classified = false;
		bool shadowFlag = false;  // uploaded with its engine shadow map last frame: no copy (the slot is someone else's next)
		float level = 0.0f;       // the smoothed lodDimmer
		float target = 0.0f;      // (53s) the lodDimmer it moves toward (PresenceShare)
		std::uint32_t frame = 0;  // last UpdateLights it was in the engine's lists
	};
#pragma warning(pop)
	std::unordered_map<const RE::BSLight*, Presence> presence;
	std::unordered_set<const RE::BSLight*> seenLights;  // (53q) A1's de-duplication across the two engine lists
	std::chrono::steady_clock::time_point presenceLast{};
	std::uint32_t presenceFrame = 0;
	const void* presenceCell = nullptr;
	const void* presenceWorld = nullptr;
	bool presenceInterior = false;
	bool presenceWasOn = false;
	RE::NiPoint3 presencePlayer{};
	std::uint32_t presenceCopies = 0;  // copies of lights that left, uploaded this frame (Statistics)
	std::uint32_t presenceFading = 0;  // lights uploaded below their lodDimmer this frame (Statistics)
	std::uint32_t slotlessKept = 0;    // (53q) A1: slotless shadow lights uploaded this frame (Statistics)

	bool capturingLightCensusKey = false;  ///< (45o) the menu is waiting for the new census key
	bool censusRingActive = false;         ///< (45o) the census trace ring holds staging buffers (released the frame after a trace)

	uint clusterSize[3] = { 16 };

	Settings settings;

	void BSLightingShader_SetupGeometry_Before(RE::BSRenderPass* a_pass);

	void BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(RE::BSRenderPass* a_pass);

	void BSLightingShader_SetupGeometry_After(RE::BSRenderPass* a_pass);

	eastl::hash_map<RE::NiNode*, uint8_t> roomNodes;

	struct Hooks
	{
		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSEffectShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSWaterShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <int N>
		struct ValidLight
		{
			static bool thunk(RE::BSShaderProperty* a_property, RE::BSLight* a_light)
			{
				return func(a_property, a_light) && (a_light->portalStrict || !a_light->portalGraph || a_light->IsShadowLight());
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using ValidLight1 = ValidLight<1>;
		using ValidLight2 = ValidLight<2>;
		using ValidLight3 = ValidLight<3>;

		static void Install()
		{
			stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
			stl::write_vfunc<0x6, BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
			stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);

			stl::write_thunk_call<ValidLight1>(REL::RelocationID(100994, 107781).address() + 0x92);
			stl::write_thunk_call<ValidLight2>(REL::RelocationID(100997, 107784).address() + REL::Relocate(0x139, 0x12A));
			stl::write_thunk_call<ValidLight3>(REL::RelocationID(101296, 108283).address() + REL::Relocate(0xB7, 0x7E));

			logger::info("[LLF] Installed hooks");
		}
	};

	virtual bool SupportsVR() override { return true; };
	virtual bool IsCore() const override { return true; }
};

template <>
struct fmt::formatter<LightLimitFix::LightData>
{
	// Presentation format: 'f' - fixed.
	char presentation = 'f';

	// Parses format specifications of the form ['f'].
	constexpr auto parse(format_parse_context& ctx) -> format_parse_context::iterator
	{
		auto it = ctx.begin(), end = ctx.end();
		if (it != end && (*it == 'f'))
			presentation = *it++;

		// Check if reached the end of the range:
		if (it != end && *it != '}')
			throw format_error("invalid format");

		// Return an iterator past the end of the parsed range:
		return it;
	}

	// Formats the point p using the parsed format specification (presentation)
	// stored in this formatter.
	auto format(const LightLimitFix::LightData& l, format_context& ctx) const -> format_context::iterator
	{
		// ctx.out() is an output iterator to write to.
		return fmt::format_to(ctx.out(), "{{address {:x} color {} radius {} posWS {} {}}}",
			reinterpret_cast<uintptr_t>(&l),
			(Vector3)l.color,
			l.radius,
			(Vector3)l.positionWS[0].data, (Vector3)l.positionWS[1].data);
	}
};