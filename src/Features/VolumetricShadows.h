#pragma once

#include "Buffer.h"

/**
 * @brief (batch 38, item A2) Variance shadow map of the sun for transparent things.
 *
 * Ported from upstream Volumetric Shadows (0f79d567a, fixes df08ea281, e214c451f, 7d3e6a7c7).
 * The sun's two near cascades are downsampled into one 512x512 R16G16 moment texture (mip 0 =
 * cascade 1 at 512, mip 1 = cascade 0 at 256), blurred 11x11, and bound at PS t23. Smoke,
 * steam and other lit effects then march a short segment along the view ray through it, so a
 * puff darkens where it passes into a shadow instead of glowing at full sunlight.
 *
 * Built from the shared capture in Deferred::CopyShadowData (the engine's shadow-mask draw),
 * which Volumetric Fog also reads. Unlike upstream we keep our own SharedShadowData (t19)
 * cascade matrices (VR-aware, camera-relative, per eye) rather than upstream's t98 buffer.
 *
 * (53b) Also owns "Soft Sun Shadows by Blocker Distance" (Sun Shadow Map section): Ray Tracing's Penumbra filter over the engine's
 * sun shadow mask, the blocker distance read from the engine's cascades (SoftSunPrepass, VolumetricShadows/SoftSunShadowsCS.hlsl).

 */
struct VolumetricShadows : Feature
{
public:
	virtual inline std::string GetName() override { return "Volumetric Shadows"; }
	virtual inline std::string GetShortName() override { return "VolumetricShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "VOLUMETRIC_SHADOWS"; }
	virtual std::string_view GetCategory() const override { return "Lighting"; }
	virtual bool IsCore() const override { return true; }
	virtual bool SupportsVR() override { return true; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Lets smoke, steam, mist and other see-through effects receive the sun's shadow.\n"
			"A small blurred copy of the sun shadow map is made each frame and effects sample it.",
			{ "Smoke and steam darken in shadow",
				"Soft, cheap shadow lookups (variance shadow map)",
				"Optional soft sun shadow for forward-rendered objects" }
		};
	}

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	struct Settings
	{
		/// Lit effects and particles sample the VSM along the view ray (default on).
		bool ParticleShadows = true;
		/// Forward-rendered objects without a shadow mask use the VSM instead of the 16-tap
		/// Poisson PCF (default off; see DrawSettings for why).
		bool ForwardSoftShadows = false;
		/// Also take the vanilla god-ray shadow maps into account (upstream does, min() of both).
		/// Only used while vanilla Volumetric Lighting is running, since the maps are not
		/// re-rendered otherwise.
		bool MergeGodRayMaps = true;
		/// (53b) Sun Shadow Map: "Soft Sun Shadows by Blocker Distance" (default on). The engine's sun shadow mask gets Ray Tracing's
		/// Penumbra filter: the penumbra widens with the distance to the blocker (read from the engine's cascades), sized by Ray
		/// Tracing's "Shadow Edge Softness (sun size)". Runs with Ray Tracing on or off (on: before its merge, for the casters left to
		/// the shadow map).
		bool SoftSunShadows = true;
		/// (53b) Under it: Screen Space Shadows keep only contact shadows (occluders within Ray Tracing's RT Caster Contact Length) while
		/// the sun is not merged with Ray Tracing (default on). (53d) Only where the sun mask is in shadow (full length where it says lit),
		/// and multiplied with the mask as always (53b: min()).
		bool SssContactOnly = true;
		/// (53g) Under Contact Only: which occluders keep only their contact shadow is decided per occluder by the engine's sun cascades
		/// (default on): one the shadow map holds shadows only within the contact length that map loses at the receiver (its bias plus
		/// filter footprint, per cascade); occluders the map does not hold keep full Screen Space Shadows. Off: 53d's gate by the mask value.
		bool SssMapCasters = true;
		/// (53b) Under it: the mask's smooth filter keeps a narrow half-width in the sun cascades (Utility.hlsl, Batch39Flags bit 14), so
		/// contacts stay sharp (default on). (53d) 2 texels (53b: 1.25, which shimmered); focus maps keep their own width.
		bool SharpContactBaseFilter = true;
		/// (53d) Under it: the penumbra as wide as Ray Tracing's whole sun-disc penumbra plus its denoiser (default on); off = 53b's width
		/// (the denoiser stage only, at most the tier's denoiser radius).
		bool RtMatchedPenumbraWidth = true;
	} settings;

	// ---- (53b) Soft Sun Shadows by Blocker Distance ----
	/// Deferred::PrepassPasses, before every other prepass: the penumbra pass over the engine's sun shadow mask (red channel).
	void SoftSunPrepass();
	/// Deferred, after the deferred composite: Diagnostics > Show Penumbra Radius over the lit scene (no-op unless ticked).
	void DrawSoftSunDebugOverlay();
	/// The switch is on and the pass can run (loaded, not VR, its shaders compiled).
	[[nodiscard]] bool SoftSunWanted() const;
	/// The pass wrote this frame's mask.
	[[nodiscard]] bool SoftSunRanThisFrame() const;
	/// Screen Space Shadows: Contact Only applies to this frame's ray march (the caller checks that Ray Tracing does not merge the sun).
	[[nodiscard]] bool SssContactOnlyThisFrame() const;
	/// Batch39Engine::ShaderFlag::SharpContactBaseFilter: the sub-switch is on and the pass is running (not after it was skipped).
	[[nodiscard]] bool SharpContactBaseActive() const;
	/// (53g) Contact Only decides by shadow-map casters (the sub-switch; the caller checks the engine capture is this frame's).
	[[nodiscard]] bool SssMapCastersWanted() const { return settings.SssMapCasters; }
	/// (53g) Screen Space Shadows reports this frame's Contact Only ray march (diagnostics): a_mapCasters = decided by the cascades.
	void ReportSssContact(bool a_mapCasters);
	/// The F12 snapshot's "soft_sun_shadows" section.
	[[nodiscard]] nlohmann::json SoftSunJson() const;
	bool softSunDebugView = false;  ///< Diagnostics > Show Penumbra Radius (not saved)

	/// Mirrors SharedData::VolumetricShadowsSettings (HLSL), appended to FeatureData.
	struct alignas(16) CommonBufferData
	{
		uint ParticleShadows;     ///< effective: master && setting && VSM valid
		uint ForwardSoftShadows;  ///< effective: master && setting && VSM valid
		uint pad0;
		uint pad1;
	};
	STATIC_ASSERT_ALIGNAS_16(CommonBufferData);

	[[nodiscard]] CommonBufferData GetCommonBufferData() const;

	/// Whether any consumer wants the VSM this frame (master && a switch on).
	[[nodiscard]] bool WantsVsm() const;
	[[nodiscard]] bool ParticleShadowsActive() const;
	[[nodiscard]] bool ForwardSoftShadowsActive() const;
	/// True if the VSM was rebuilt this frame or the previous one.
	[[nodiscard]] bool VsmValid() const;

	/// Called from Deferred::CopyShadowData with the captured cascade array.
	void OnShadowCapture(ID3D11ShaderResourceView* a_shadowMap);

	virtual void DrawSettings() override;
	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void PrecompileAllVariants() override;  ///< (A2 + stage C) the soft-sun variants (the blur's depth-normal twin), both History Reset builds
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	static constexpr uint32_t kVsmSlot = 23;  ///< PS register of the VSM (t23)
	static constexpr uint32_t kVsmSize = 512;

	// Diagnostics
	uint32_t lastBuildFrame = UINT32_MAX;
	uint32_t sourceWidth = 0;
	bool usedGodRayMaps = false;

private:
	void EnsureTextures();
	void CompileShaders();
	void BindVsm(ID3D11ShaderResourceView* a_srv);

	ID3D11ComputeShader* downsampleMip0CS = nullptr;
	ID3D11ComputeShader* downsampleMip1CS = nullptr;
	ID3D11ComputeShader* blurHCS = nullptr;
	ID3D11ComputeShader* blurVCS = nullptr;

	winrt::com_ptr<ID3D11Texture2D> vsmTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> vsmSRV;
	winrt::com_ptr<ID3D11ShaderResourceView> vsmMipSRV[2];
	winrt::com_ptr<ID3D11UnorderedAccessView> vsmMipUAV[2];
	winrt::com_ptr<ID3D11Texture2D> blurTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> blurMipSRV[2];
	winrt::com_ptr<ID3D11UnorderedAccessView> blurMipUAV[2];
	winrt::com_ptr<ID3D11SamplerState> linearSampler;

	// ---- (53b) Soft Sun Shadows by Blocker Distance ----
	/// Mirrors SoftSunCB in VolumetricShadows/SoftSunShadowsCS.hlsl.
	struct alignas(16) SoftSunCB
	{
		float InvViewProj[16];  ///< row-major, camera-relative (FrameBuffer::CameraViewProjInverse)
		uint32_t Size[4];       ///< render width, height, flags, (53d) dilation radius in tiles
		float Penumbra[4];      ///< tan(sun cone), denoiser max radius (full px), max taps per side, max blocker distance
		float Falloff[4];       ///< distance fall-off start, end, radius scale beyond the end, (53d) RT-matched blur cap (full px)
	};
	static_assert(sizeof(SoftSunCB) == 112);

	struct SoftSunTexture
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	};
	void CompileSoftSunShaders();
	void ReleaseSoftSunShaders();
	bool EnsureSoftSunResources(uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_maskFormat);
	bool EnsureSoftSunDebug();
	void ReadSoftSunDiagnostics();
	/// Skipped this frame: the reason (status line / F12) and whether the Sharp Contact Base Filter bit stays on.
	void SkipSoftSun(const char* a_reason, bool a_keepSharpBase);

	ID3D11ComputeShader* softTilesCS = nullptr;
	ID3D11ComputeShader* softBlurHCS = nullptr;
	ID3D11ComputeShader* softBlurVCS = nullptr;
	ID3D11ComputeShader* softUpsampleCS = nullptr;
	ID3D11ComputeShader* softOverlayCS = nullptr;
	ID3D11ComputeShader* softDilateHCS = nullptr;  ///< (53d) RT-Matched Penumbra Width: the tiles over +-Size.w tiles
	ID3D11ComputeShader* softDilateVCS = nullptr;
	bool softSunCompileFailed = false;
	bool softSunOneRule = false;  ///< (stage C) the soft sun passes are the HR_ONE_RULE build
	std::unique_ptr<ConstantBuffer> softSunCB;
	winrt::com_ptr<ID3D11SamplerState> pointSampler;
	SoftSunTexture softTiles, softHalf, softHalfH, softHalfOut, softMaskTemp, softDebug;
	SoftSunTexture softWideH, softWide;  ///< (53d) the dilated tiles (horizontal pass, final)
	uint32_t softAllocWidth = 0, softAllocHeight = 0;
	DXGI_FORMAT softMaskFormat = DXGI_FORMAT_UNKNOWN;
	uint64_t softBytes = 0;
	winrt::com_ptr<ID3D11Buffer> softDiagBuffer;
	winrt::com_ptr<ID3D11UnorderedAccessView> softDiagUAV;
	static constexpr uint32_t kDiagReadback = 3;
	winrt::com_ptr<ID3D11Buffer> softDiagStaging[kDiagReadback];
	uint32_t softDiagWrite = 0;
	uint32_t softDiagPending = 0;  ///< bit per staging slot holding a copy not read yet
	float softDiag[16]{};          ///< last read: per cascade texel x / y, units per depth unit, -; cascades, size, slices, Poisson radius (texels)
	bool softDiagValid = false;
	/// (53g) Copies of the mask draw's constants (Deferred::perShadow) with each diagnostics slot: the cascades' depth thresholds.
	winrt::com_ptr<ID3D11Buffer> softShadowDataStaging[kDiagReadback];
	float softAlphaTestRef[4]{};  ///< last read: the mask draw's AlphaTestRef (y: cascade 0 threshold, z: the others)
	bool softShadowDataValid = false;
	uint32_t sssContactFrame = UINT32_MAX;  ///< (53g) State::frameCount of the last Contact Only ray march
	bool sssContactMapCasters = false;      ///< (53g) ... decided by the cascades (else the 53d gate)
	/// (53g) Per cascade: depth bias in game units and Contact Only's contact length (from the last diagnostics read); false if not known.
	bool CascadeContactNumbers(int a_cascade, float& o_biasUnits, float& o_contactLength) const;
	uint32_t softSunFrame = UINT32_MAX;       ///< State::frameCount of the last run
	uint32_t softDebugFrame = UINT32_MAX;     ///< ... in which the debug colour was written
	uint64_t softSunRuns = 0;
	bool softSunLastOk = true;                ///< the last attempt ran (or was skipped only for want of a sun mask)
	const char* softSunSkipReason = "not run yet";
	uint32_t softLastWidth = 0, softLastHeight = 0;
	float softLastConeDegrees = 0.0f, softLastMaxRadius = 0.0f;  ///< Ray Tracing's sun size and denoiser radius used last
	uint32_t softLastTaps = 0;
	bool softLastRtMatched = false;  ///< (53d) the last run used the RT-matched width
};
