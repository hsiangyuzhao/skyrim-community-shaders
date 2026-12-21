#pragma once

#include "CloudCaptureWindow.h"

// TODO: consider cam height in cloud intersection

struct CloudShadows : Feature
{
private:
	static constexpr std::string_view MOD_ID = "139185";

public:
	struct alignas(16) Settings
	{
		float Opacity = 0.8f;
		float pad[3];
	};

	Settings settings;

	virtual inline std::string GetName() override { return "Cloud Shadows"; }
	virtual inline std::string GetShortName() override { return "CloudShadows"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual std::string_view GetCategory() const override { return "Sky"; }
	virtual inline std::string_view GetShaderDefineName() override { return "CLOUD_SHADOWS"; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Adds realistic cloud shadows that move across the landscape, creating dynamic lighting changes as clouds pass overhead, enhancing atmospheric immersion.",
			{ "Dynamic cloud shadow projection on terrain and objects",
				"Configurable shadow opacity for artistic control",
				"Real-time shadow movement synchronized with cloud motion",
				"Cubemap-based shadow calculation for accurate projection",
				"Enhanced sky rendering integration" }
		};
	}
	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	bool overrideSky = false;
	void SkyShaderHacks();

	// ---- (54q-cloudfix3) The occlusion is captured only in the reflection cube pass (official CS #2872, #3331, #3166) ----
	// The cube renders outdoors every frame, with or without water (WaterReflectionCubemapFix). Each cloud layer of the current
	// weather drawn into a reflection face also writes the occlusion of that face (fourth render target).
	static constexpr int kMaxCloudLayers = RE::Clouds::kTotalLayers;
	/// Faces the reflection cube draws per frame: the engine asks for 2, Batch39Engine::FilterCubemapFaces draws 1 (permanent
	/// since 44f), so a whole cube takes 6 frames.
	static constexpr uint32_t kCaptureFacesPerFrame = 1;
	static constexpr uint32_t kCaptureFramesPerCube = 6 / kCaptureFacesPerFrame;
	/** @brief (#3331) The occlusion is bound at t25 only while this reports it current. */
	CloudCaptureWindow captureWindow{ .framesPerCube = kCaptureFramesPerCube };
	/** @brief (#3166) Set when a face of the occlusion was written since it was last copied for binding. */
	bool occlusionChanged = true;
	/** @brief (#2872) Set once the occlusion has been cleared for a weather without cloud layers. */
	bool occlusionClearedWithoutClouds = false;

	/** @brief (#2872) The index of the current weather's cloud layer this pass draws, or -1 (slots past numLayers can hold a previous weather's geometry). */
	int FindCloudLayer(RE::BSRenderPass* Pass) const;
	/** @brief The occlusion copy this frame's draws read, or null (not loaded, no full sky, or the capture window is not current). The one decision every reader uses. */
	ID3D11ShaderResourceView* ReflectionShadowSRV() const;
	/** @brief (#3331) The one t25 binding: binds ReflectionShadowSRV() for pixel and compute shaders. */
	void BindOcclusion();

	std::unique_ptr<Texture2D> texCubemapCloudOcc;
	std::unique_ptr<Texture2D> texCubemapCloudOccCopy;

	ID3D11RenderTargetView* cubemapCloudOccRTVs[6] = { nullptr };
	ID3D11RenderTargetView* cubemapCloudOccCopyRTVs[6] = { nullptr };

	ID3D11BlendState* cloudShadowBlendState = nullptr;

	virtual void SetupResources() override;

	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void RestoreDefaultSettings() override;

	void CheckResourcesSide(int side);
	void ModifySky(RE::BSRenderPass* Pass);

	// ---- (54q-clouddiag) Observation only: per-frame record of the occlusion cube's writers and readers, and a session-only freeze ----
	/// Session-only (never saved): the cube is neither cleared nor written and the capture window is ignored by the readers.
	bool diagFreezeOcc = false;
	/// (54q-cloudfix4, contract "云影拍摄点") One capture-point decision of the GetLOSPosition hook (Hooks.cpp, the one entry).
	struct CaptureOrigin
	{
		uint32_t frame = UINT32_MAX;
		RE::NiPoint3 eye{};       ///< the camera's eye (world camera; off: the camera node)
		RE::NiPoint3 dome{};      ///< the sky dome's centre (sky->root->world.translate; the eye when there is no sky root)
		RE::NiPoint3 returned{};  ///< the capture point the hook returned
		bool haveDome = false;    ///< a sky root existed
		bool fromDome = false;    ///< returned = dome (full sky); false = eye fallback
		float EyeDomeDistance() const { return haveDome ? eye.GetDistance(dome) : 0.0f; }
	};
	/** @brief Observation only, called by the GetLOSPosition hook for every reflection update: remembers the capture point it decided. */
	void DiagNoteCaptureOrigin(const RE::NiPoint3& a_eye, const RE::NiPoint3& a_dome, bool a_haveDome, const RE::NiPoint3& a_returned, bool a_fromDome);
	CaptureOrigin diagLastOrigin;            ///< the hook's last decision
	CaptureOrigin diagFaceOriginLast[6] = {};  ///< capture point of the last write of each face (the cube as it is now)
	static constexpr float kOriginOffsetUnits = 10.0f;  ///< eye-to-dome distance flagged ORIGIN_OFFSET
	struct DiagFrame
	{
		uint32_t frame = UINT32_MAX;
		// main view (reference only: the main view writes nothing)
		uint32_t mainLayers = 0;     ///< main-view cloud passes of the current weather (FindCloudLayer >= 0)
		uint32_t mainUnmatched = 0;  ///< main-view SO_CLOUDS passes not in the current weather's layers
		// reflection cube (SkyShaderHacks)
		uint32_t reflSkyLayers = 0;  ///< reflection cloud passes of the current weather
		uint32_t reflUnmatched = 0;  ///< reflection SO_CLOUDS passes not in the current weather's layers
		uint32_t reflNoSide = 0;
		uint32_t reflClearedMask = 0;
		uint32_t reflDrawn[6] = {};    ///< cloud layers drawn into each face this frame
		uint32_t reflExterior = 0;     ///< of those, drawn while CS's own reflection rendered (WaterReflectionCubemapFix)
		uint32_t frozenSkip = 0;
		bool clearedNoClouds = false;  ///< (#2872) cleared this frame for a weather without cloud layers
		// snapshot at EarlyPrepass
		bool snapped = false;
		bool fullSky = false;
		uint32_t numLayers = 0;  ///< sky->clouds->numLayers
		uint32_t age = UINT32_MAX;
		bool windowCurrent = false;
		bool copied = false;
		int bound = 0;  ///< 0 not applicable (no full sky), 1 bound, 2 null (capture window not current)
		uint32_t exteriorResult = 0;  ///< WaterReflectionCubemapFix::ExteriorResult of this frame (0 not checked)
		bool waterCube = false;       ///< a water reflection rendered the cube this frame
		bool exteriorCube = false;    ///< CS's own reflection rendered the cube this frame
		uint32_t vhBits = 0;
		std::string vhReasons;
		float turnDeg = 0.0f;
		float movedUnits = 0.0f;
		// (54q-cloudfix4) Capture point of each face drawn this frame (the GetLOSPosition hook's decision before the face's draw)
		uint32_t originFaceMask = 0;      ///< faces drawn this frame with a capture point noted in the same frame
		CaptureOrigin faceOrigin[6] = {};
	};
	struct DiagTotals
	{
		uint64_t frames = 0, anomalyFrames = 0, fastTurnFrames = 0, linesWritten = 0;
		uint64_t clearNoDraw = 0, layerChange = 0, timeoutOff = 0, timeoutOn = 0, cuts = 0, srcSwitch = 0, staleFace = 0;
		uint64_t mainLayersSum = 0, reflDrawSum = 0, reflFrames = 0, exteriorFrames = 0, waterFrames = 0, noCaptureFrames = 0;
		uint64_t lostLayers = 0, lostFaces = 0, unmatched = 0, currentFrames = 0, clearedNoClouds = 0;
		// (54q-cloudfix4) capture points, per 300-frame window (reset after each summary)
		uint64_t originFaces = 0, originFromDome = 0, originFromEye = 0, originOffsetFaces = 0, originNoNote = 0;
		double originDistSum = 0.0;
		float originDistMax = 0.0f;
		float originSpreadMax = 0.0f;     ///< max spread of the 6 faces' capture points (world)
		float originRelSpreadMax = 0.0f;  ///< max spread of the 6 faces' capture points relative to the dome at their capture
		float originOffDomeMax = 0.0f;    ///< max distance of a returned point from the dome centre (0 when every face uses the dome)
		bool truncated = false;
	};
	DiagFrame diagCur;
	DiagTotals diagTotals;
	uint32_t diagFaceWritten[6] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
	int diagFaceSource[6] = {};  ///< 1 water reflection, 2 CS's own reflection (last writer of each face)
	uint32_t diagPrevMainLayers = UINT32_MAX;
	int diagPrevSource = -1;
	int diagPrevBound = 0;
	float diagPrevFwd[3] = {};
	float diagPrevPos[3] = {};
	bool diagPrevCamValid = false;
	std::mutex diagSummaryLock;
	std::string diagLastSummary;
	DiagFrame& DiagCur();
	void DiagBeginFrame();
	void DiagSettle(const DiagFrame& f);
	/** @brief Frames since the last face capture, or UINT32_MAX before the first. */
	uint32_t FramesSinceCapture() const;

	/// (54q-cloudfix2, kept as a diagnostic) Sampled readback of the live occlusion cube: about every kDiagReadbackInterval frames one
	/// face (in turn) is copied to a staging texture created once in SetupResources, mapped with DO_NOT_WAIT kDiagReadbackDelay or more
	/// frames later (never blocks), and its mean / max occlusion logged.
	static constexpr uint32_t kDiagReadbackInterval = 60;
	static constexpr uint32_t kDiagReadbackDelay = 2;
	winrt::com_ptr<ID3D11Texture2D> diagReadbackStaging;
	uint32_t diagReadbackMips = 1;  ///< the cube's mip count (subresource index)
	uint32_t diagReadbackMip = 0;   ///< the mip the capture writes
	bool diagReadbackPending = false;
	uint32_t diagReadbackIssuedFrame = 0;
	uint32_t diagReadbackLastIssue = UINT32_MAX;
	uint32_t diagReadbackFace = 0;
	uint32_t diagReadbackNextFace = 0;
	int diagReadbackSource = 0;    ///< diagFaceSource of the face when the copy was issued
	bool diagReadbackCurrent = false;  ///< capture window current when the copy was issued
	std::string diagReadbackLast;  ///< menu status line (guarded by diagSummaryLock)
	void DiagReadback();

	virtual void ReflectionsPrepass() override;
	virtual void EarlyPrepass() override;

	virtual inline void PostPostLoad() override { Hooks::Install(); }

	struct Hooks
	{
		struct BSSkyShader_SetupMaterial
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_vfunc<0x6, BSSkyShader_SetupMaterial>(RE::VTABLE_BSSkyShader[0]);
			logger::info("[Cloud Shadows] Installed hooks");
		}
	};
	virtual bool SupportsVR() override { return true; };

private:
	/** @brief (#2978) Once per frame: ReflectionsPrepass runs before every reflection cube call. */
	Util::FrameChecker reflectionsPrepassFrame;
};
