#pragma once

#include "Buffer.h"

class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
{
public:
	virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>* a_eventSource);
	static bool Register();
};

struct DynamicCubemaps : Feature
{
public:
	const std::string defaultDynamicCubeMapSavePath = "Data\\textures\\DynamicCubemaps";

	// Specular irradiance

	ID3D11SamplerState* computeSampler = nullptr;

	struct alignas(16) SpecularMapFilterSettingsCB
	{
		float roughness;
		float pad[3];
	};
	STATIC_ASSERT_ALIGNAS_16(SpecularMapFilterSettingsCB);

	ID3D11ComputeShader* specularIrradianceCS = nullptr;
	std::unique_ptr<ConstantBuffer> spmapCB;
	std::unique_ptr<Texture2D> envTexture;
	std::unique_ptr<Texture2D> envReflectionsTexture;
	/// @brief Per-mip UAVs onto envTexture / envReflectionsTexture.
	///
	/// (batch 16, item 3) These were bare `ID3D11UnorderedAccessView*[7]`: uninitialised, and
	/// overwritten without a Release whenever SetupResources re-ran. The twelve descriptors
	/// themselves are negligible, but each one holds a COM reference on the cubemap it views,
	/// so they were what kept the *previous* set of cubemaps alive after the unique_ptrs above
	/// let go of them. com_ptr's assignment releases the old view, which is what actually lets
	/// the old cubemaps die.
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 7> uavArray = {};
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, 7> uavReflectionsArray = {};

	// Reflection capture

	struct alignas(16) UpdateCubemapCB
	{
		float3 CameraPreviousPosAdjust;
		float CaptureWeight;  ///< (batch 39b) share of a new capture (was a fixed 0.5 in the shader)
		float3 CaptureAnchor;  ///< (53y) the player's world position (envCaptureValidity*Texture.xyz)
		float CaptureClock;    ///< (53y) captureClock (envCaptureValidity*Texture.w)
		float3 CaptureEye;       ///< (53ab) the eye position (the capture's positions are relative to it)
		float LocalResetRatio;   ///< (53ab) envCaptureLocal*Texture: history restarts beyond this x the stored hit distance
		float LocalMinDistance;  ///< (53ab) hit distances below this count as this far
		float3 UpdatePad;
	};
	STATIC_ASSERT_ALIGNAS_16(UpdateCubemapCB);

	ID3D11ComputeShader* updateCubemapCS = nullptr;
	ID3D11ComputeShader* updateCubemapReflectionsCS = nullptr;
	ID3D11ComputeShader* updateCubemapFakeReflectionsCS = nullptr;

	std::unique_ptr<ConstantBuffer> updateCubemapCB;

	ID3D11ComputeShader* inferCubemapCS = nullptr;
	ID3D11ComputeShader* inferCubemapReflectionsCS = nullptr;
	ID3D11ComputeShader* inferCubemapFakeReflectionsCS = nullptr;

	std::unique_ptr<Texture2D> envCaptureTexture;
	std::unique_ptr<Texture2D> envCaptureRawTexture;
	std::unique_ptr<Texture2D> envCapturePositionTexture;
	/// (48d) The eye position (CameraPosAdjust) of the last plain (no-sky) capture: envCapturePositionTexture holds positions relative to it
	/// (RT reflections gap fill: the off-screen hit's cubemap lookup and position check). False until a capture ran / after a reset.
	float3 plainCaptureEye{ 0.0f, 0.0f, 0.0f };
	bool plainCaptureValid = false;
	/// (52g) The same for the "with sky" (reflections) capture: envCapturePositionReflectionsTexture is relative to it (water reflection fog:
	/// the distance of what each cube texel shows). Was a function-static in UpdateCubemapCapture.
	float3 reflectionsCaptureEye{ 0.0f, 0.0f, 0.0f };
	bool reflectionsCaptureValid = false;

	std::unique_ptr<Texture2D> envCaptureReflectionsTexture;
	std::unique_ptr<Texture2D> envCaptureRawReflectionsTexture;
	std::unique_ptr<Texture2D> envCapturePositionReflectionsTexture;
	/// (53y) Per texel: where it was captured from (xyz = the player's world position then, w = captureClock; -w = seen as sky by a
	/// capture without sky; 0 = not captured since the last reset). R32G32B32A32, one mip. Read by IBL's "Ambient Follows Position, Not View".
	std::unique_ptr<Texture2D> envCaptureValidityTexture;
	std::unique_ptr<Texture2D> envCaptureValidityReflectionsTexture;
	/// (53ab) Per texel: the capture's colour (linear) whose history restarts when the capture position moved (rgb), and the exact distance
	/// from that capture's anchor to the hit (a, game units). R16G16B16A16, one mip. Read by IBL's "Forget Colour From Other Rooms".
	std::unique_ptr<Texture2D> envCaptureLocalTexture;
	std::unique_ptr<Texture2D> envCaptureLocalReflectionsTexture;
	/// (53y) Paused-aware seconds (starts at 1; advanced in UpdateCubemap) and capture clears per chain (IBL resets its history on a change).
	double captureClock = 1.0;
	uint32_t captureResetCount[2] = { 0, 0 };
	/// (53y) The anchor of the capture validity: the player's world position (the eye when there is no player).
	[[nodiscard]] static float3 CaptureAnchor();

	std::unique_ptr<Texture2D> envInferredTexture;

	ID3D11ShaderResourceView* defaultCubemap = nullptr;

	bool activeReflections = false;
	bool fakeReflections = false;

	bool resetCapture[2] = { true, true };
	bool recompileFlag = false;

	enum class NextTask
	{
		kCapture,
		kInferrence,
		kIrradiance,
		kCapture2,
		kInferrence2,
		kIrradiance2
	};

	NextTask nextTask = NextTask::kCapture;
	uint32_t fastPlainCounter = 0;  ///< (batch 39b) frames since the plain chain last ran in the fast-capture schedule

	// Editor window

	struct Settings
	{
		uint EnabledCreator = false;
		uint EnabledSSR = true;
		uint pad0[2];
		float4 CubemapColor{ 1.0f, 1.0f, 1.0f, 0.0f };
	};

	Settings settings;
	bool enabledAtBoot = false;

	/// (49h) "Reflection Brightness Fix" (this page, Reflections): the composite's cubemap reflection at the cubemap's own
	/// brightness, as SSRT's miss fallback reads it, instead of its colour at 0.5 x weather ambient + IBL brightness (and the
	/// weather ambient converted for Linear Lighting in that old formula). (53b) Switch removed: always on (key ignored).
	static constexpr bool reflectionBrightnessFix = true;
	bool reflectionTintFix = true;  ///< (52g) composite b3 bit 1: no SSGI chroma residue on the cubemap reflection in SSRT builds
	/// (49h) Warm-up of the composite's raw cubemap brightness: irradiance passes of each chain since the capture was cleared
	/// (loading screen) or the weather changed in one step (console / script); CubemapTrust() ramps 0 -> 1 from the 1st to the 5th.
	uint32_t irradianceSinceReset[2] = { 0, 0 };
	const RE::TESWeather* trustWeather = nullptr;
	[[nodiscard]] float CubemapTrust() const;
	struct alignas(16) CompositeFixCB
	{
		uint flags = 0;  // bit 0 = Reflection Brightness Fix, bit 1 = (52g) Reflection Tint Fix
		float cubemapTrust = 0.0f;
		float pad[2]{};
	};
	STATIC_ASSERT_ALIGNAS_16(CompositeFixCB);
	std::unique_ptr<ConstantBuffer> compositeFixCB;
	/// (49h) Updates and binds DeferredCompositeCS's b3 (flags, cubemap trust).
	void BindCompositeConstants(ID3D11DeviceContext* a_context);

	/// (53i) Diagnostics (this page, Diagnostics node; F12 meta "sky_light"): read back while the node is open, about twice a second.
	/// Index 0 = the plain probe (no sky, envTexture), 1 = the reflections probe (with sky, envReflectionsTexture; IBL's sky probe).
	struct DiagProbe
	{
		bool valid = false;
		/// Texel classes of the last capture: the sky (or past ~146 m), geometry within ~146 m, and texels no capture reached (filled by
		/// InferCubemapCS from the engine's reflection cube / the default cubemap).
		float share[3] = {};        ///< sky, geometry, filled: share of the cube's texels
		float captureMean[2] = {};  ///< mean luminance of the raw capture: sky, geometry
		float probeMean[3] = {};    ///< mean luminance of the final probe (what IBL samples) over the same classes
		float probeAll = 0.0f;      ///< mean luminance of the final probe, all directions
		float probeUpper = 0.0f;    ///< ... directions above the horizon
		float probeLower = 0.0f;    ///< ... directions below the horizon
	};
	DiagProbe diagProbe[2];
	/// The engine's water-reflection cube (cubemapRenderTargets[kREFLECTIONS], what InferCubemapCS fills off-screen directions of the
	/// reflections probe from), read with Dynamic Cubemaps' convention ((53j) the texel at sampling vector v shows the world towards v).
	struct DiagCube
	{
		bool valid = false;
		float all = 0.0f, upper = 0.0f, lower = 0.0f;  ///< mean luminance: all directions, above / below the horizon
		float band[3] = {};  ///< (53j) mean luminance above the horizon by elevation: 0-10, 10-45, 45-90 degrees
	} diagEngine;
	uint32_t diagFrame = 0;               ///< frames counted by UpdateCubemap
	uint32_t diagWantedUntil = 0;         ///< the node was drawn recently (readback and preview run until this frame)
	uint32_t diagLastReadback = 0;        ///< frame of the last finished readback
	bool diagPending = false;             ///< copies issued, waiting to map
	bool diagKeepMeasuring = false;       ///< "Keep Measuring With the Menu Closed" (not saved)
	std::string diagStatus = "not read yet (open this node)";
	/// raw, position, final for plain then reflections, then the engine cube (mip 0, 6 faces)
	std::array<winrt::com_ptr<ID3D11Texture2D>, 7> diagStaging = {};
	/// Face preview: two 3 x 2 atlases (left: the chosen Dynamic Cubemaps cube, right: the engine cube), PreviewCubeCS.
	std::array<std::unique_ptr<Texture2D>, 2> diagAtlas = {};
	ID3D11ComputeShader* previewCubeCS = nullptr;
	std::unique_ptr<ConstantBuffer> previewCubeCB;
	int diagPreviewSource = 1;            ///< 0 plain probe, 1 reflections probe, 2 plain capture, 3 reflections capture
	bool diagPreviewAuto = true;          ///< exposure from the reflections probe's mean (0.18 / mean)
	float diagPreviewEV = 0.0f;           ///< exposure offset in stops (on top of auto, or alone)
	bool diagPreviewAlpha = false;        ///< show alpha (capture coverage) instead of colour
	float diagPreviewScale = 1.0f;        ///< the factor used this frame (readout)
	const char* rebuildReason = "loading screen";  ///< why CubemapTrust last dropped (weather change in one step / loading screen)

	/// (53i) Sky draw census ("Count Sky Draws for 1 Frame", this node): every BSSkyShader draw of one frame (all targets), then, if that
	/// frame drew nothing into the engine reflection cube, its next frame that does (up to 120 frames). Logged and shown as a table.
	struct SkyDraw
	{
		uint32_t frame = 0;
		std::string target;     ///< "main", "reflection cube", or "other WxH"
		int object = -1;        ///< BSSkyShaderProperty::SkyObject
		int cloudLayer = -1;    ///< usCloudLayer (clouds only)
		uint32_t pixelDescriptor = 0;
		bool csShader = false;  ///< the Community Shaders pixel shader was bound (else the game's); (53j) compared with the bound PS (PSGetShader)
		bool blend = false;
		int srcBlend = -1, dstBlend = -1;
		float color[4] = {};    ///< kBlendColor (the layer's colour and alpha as the engine set them)
		float blendValue = 0.0f;
		std::string texture;
		std::string geometry;
		/// (53j) The engine's constants of this draw (GPU copies of the bound PS / VS b2 right after SetupGeometry, read back after the frame):
		/// PParams (x texture fade / lerp, y the flat glow: 0.833 x the image space's HDR Sky Scale), VParams (0.833), BlendColor[0..2].
		bool constantsValid = false;
		float pparams[2] = {};
		float vparams = 0.0f;
		float blendColor[3][4] = {};
		int constantSlot = -1;  ///< 80-byte slot in skyCensusStaging (-1 = not copied)
	};
	std::atomic<bool> skyCensusArmed = false;  ///< checked first by the hook (cheap while off)
	int skyCensusPhase = 0;                    ///< 1 = the whole first frame, 2 = waiting for a reflection-cube frame
	uint32_t skyCensusStartFrame = 0;
	uint32_t skyCensusArmFrame = 0;
	uint32_t skyCensusLastCubeFrame = 0;
	bool skyCensusCubeSeen = false;
	std::vector<SkyDraw> skyCensus;
	std::string skyCensusStatus = "not run";
	/// (53j) Staging buffer for the census' constant copies (512 slots x 80 bytes: PS b2 c0, VS b2 c12..c15) and the readback state.
	winrt::com_ptr<ID3D11Buffer> skyCensusStaging;
	bool skyCensusReadbackPending = false;
	uint32_t skyCensusReadbackFrame = 0;
	std::string skyCensusWhy;
	void ReadSkyCensusConstants();
	void LogSkyCensus();
	void OnSkyDraw(RE::BSShader* a_shader, RE::BSRenderPass* a_pass);
	void UpdateSkyCensus();  ///< frame boundary (UpdateDiagnostics)
	void FinishSkyCensus(const char* a_why);
	void UpdateDiagnostics();
	void DrawDiagnostics();
	[[nodiscard]] nlohmann::json DiagnosticsJson() const;

	void UpdateCubemap();

	void PostDeferred();

	virtual inline std::string GetName() override { return "Dynamic Cubemaps"; }
	virtual inline std::string GetShortName() override { return "DynamicCubemaps"; }
	virtual inline std::string_view GetShaderDefineName() override { return "DYNAMIC_CUBEMAPS"; }
	virtual std::string_view GetCategory() const override { return "Materials"; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Provides real-time environment mapping and reflections by generating dynamic cube maps that capture the surrounding environment, enabling realistic reflections on surfaces.",
			{ "Real-time environment capture for realistic reflections",
				"Dynamic cube map generation based on camera position",
				"Enhanced water reflections with environmental details",
				"Support for both standard and VR rendering modes",
				"Optimized cubemap inference and irradiance calculation" }
		};
	}
	virtual std::vector<std::pair<std::string_view, std::string_view>> GetShaderDefineOptions() override;

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	virtual void SetupResources() override;
	virtual void Reset() override;

	virtual void SaveSettings(json&) override;
	virtual void LoadSettings(json&) override;
	virtual void RestoreDefaultSettings() override;
	virtual void DrawSettings() override;
	virtual void DataLoaded() override;
	virtual void PostPostLoad() override;

	std::map<std::string, Util::GameSetting> iniVRCubeMapSettings{
		{ "bAutoWaterSilhouetteReflections:Water", { "Auto Water Silhouette Reflections", "Automatically reflects silhouettes on water surfaces.", 0, true, false, true } },
		{ "bForceHighDetailReflections:Water", { "Force High Detail Reflections", "Forces the use of high-detail reflections on water surfaces.", 0, true, false, true } }
	};

	std::map<std::string, Util::GameSetting> hiddenVRCubeMapSettings{
		{ "bReflectExplosions:Water", { "Reflect Explosions", "Enables reflection of explosions on water surfaces.", 0x1eaa000, true, false, true } },
		{ "bReflectLODLand:Water", { "Reflect LOD Land", "Enables reflection of low-detail (LOD) terrain on water surfaces.", 0x1eaa060, true, false, true } },
		{ "bReflectLODObjects:Water", { "Reflect LOD Objects", "Enables reflection of low-detail (LOD) objects on water surfaces.", 0x1eaa078, true, false, true } },
		{ "bReflectLODTrees:Water", { "Reflect LOD Trees", "Enables reflection of low-detail (LOD) trees on water surfaces.", 0x1eaa090, true, false, true } },
		{ "bReflectSky:Water", { "Reflect Sky", "Enables reflection of the sky on water surfaces.", 0x1eaa0a8, true, false, true } },
		{ "bUseWaterRefractions:Water", { "Use Water Refractions", "Enables refractions for water surfaces, affecting how light bends through water.", 0x1eaa0c0, true, false, true } }
	};

	virtual void ClearShaderCache() override;
	virtual void PrecompileLazy() override;  // (54o) the fake-reflection update and inference passes
	virtual void PrecompileAllVariants() override;  // (54o) the diagnostics' face preview
	ID3D11ComputeShader* GetComputeShaderUpdate();
	ID3D11ComputeShader* GetComputeShaderUpdateReflections();
	ID3D11ComputeShader* GetComputeShaderUpdateFakeReflections();

	ID3D11ComputeShader* GetComputeShaderInferrence();
	ID3D11ComputeShader* GetComputeShaderInferrenceReflections();
	ID3D11ComputeShader* GetComputeShaderInferrenceFakeReflections();

	ID3D11ComputeShader* GetComputeShaderSpecularIrradiance();

	void UpdateCubemapCapture(bool a_reflections);

	void Inferrence(bool a_reflections);

	void Irradiance(bool a_reflections);

	virtual bool SupportsVR() override { return true; };
	virtual bool IsCore() const override { return true; };
};
