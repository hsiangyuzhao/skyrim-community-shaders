#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>

#include "PointV2Plan.h"

// (S3.3 C5) The shader prewarm's key table (spec-s33 section 2.4, s33-definitions S33.4): which RT D3D11 compute shaders the current
// settings and failure latches can reach, as a pure function, shared by RayTracing::RunPrewarm (main menu and every loading screen), the
// "n of m ready" count, the miss classifier and tools/schedule_test.cpp. The point chain's keys come from PointV2Plan::Build over the
// runtime part of its input (PointInput): the same function the visible frame plans with.
//
// Precedents: UE PSO precaching (collect the reachable permutations at load, compile before first use, count the misses: r.PSOPrecache and
// its "PSO miss" stats); Unity ShaderVariantCollection.WarmUp; the project rule "load work goes into loading" (CLAUDE.md).
namespace Prewarm
{
	// (stage C) The ray tracer's shaders with a same-surface test that has an HR_ONE_RULE build (History Reset: One Signal for All Effects on):
	// the getters append HR_ONE_RULE last while the switch is on, the game start makes both builds.
	inline bool HistoryRuleFile(std::string_view a_file)
	{
		for (const std::string_view f : { "RTAOFilterCS.hlsl", "RTAOResolveCS.hlsl", "AONormalPrepCS.hlsl", "CombineCS.hlsl", "DenoiseSpatialCS.hlsl",
				 "PointDenoiseV2CS.hlsl", "PointDenoiseV2FastCS.hlsl", "PointDenoiseV2StabCS.hlsl", "PointDenoiseV2FixCS.hlsl", "PointRemainderCS.hlsl", "PrepareCS.hlsl",
				 "RTAOTemporalCS.hlsl", "RTSpecOccCS.hlsl" })
			if (a_file == f)
				return true;
		return false;
	}

	enum class Id : std::uint8_t
	{
		kPrepare,
		kPrepareBody,
		kCombine,
		kForwardMerge,
		kDenoiseTile,
		kDenoiseHalfH,
		kDenoiseH,
		kDenoiseHalfV,
		kDenoiseV,
		kSigmaPrep,      // G-a
		kSigmaPrepThin,  // G-a
		kPointRem,
		kPointRemTemporal,
		kPointRemTemporalLds,
		kPointMask,
		kPointResolve,  // (R6) New Rules: Light Selection: PointResolveCS (keyed with the remainder; a small pass)
		kAOTemporal,
		kAOComposite,
		kAOFFullH,
		kAOFFullV,
		kAOFDown,
		kAOFBlurH,
		kAOFBlurV,
		kAOFUp,
		kAOFDetail,
		kAODetailTemporal,
		kSpecOccH,
		kSpecOccV,
		kAOTemporalV2,
		kAOTileMark,
		kAOTileDistH,
		kAOTileDistV,
		kAOTemporalV2Wide,
		kAOResolve,
		kAONormalPrep,   // G-b
		kWaterPrep,      // G-c
		kSSSCasterTiles,  // G-d
		kAlphaMask,       // (S3.3 review SF4) the alpha copy shader, by the copies' format (Backend::AlphaCopiesRgba)
		kAlphaMaskRgba,
		kCount
	};
	inline constexpr std::size_t kIdCount = static_cast<std::size_t>(Id::kCount);

	/// One key: the file under Data\Shaders\RayTracing, its defines exactly as the getter receives them ("" = none; ',' separated) and the
	/// log label the getter uses.
	struct Row
	{
		Id id;
		std::string_view file;
		std::string_view defines;
		std::string_view label;
	};

	inline constexpr std::array<Row, kIdCount> kRows = { {
		{ Id::kPrepare, "PrepareCS.hlsl", "", "PrepareCS" },
		{ Id::kPrepareBody, "PrepareCS.hlsl", "RT_BODY_MARK", "PrepareCS (body mark)" },
		{ Id::kCombine, "CombineCS.hlsl", "", "CombineCS" },
		{ Id::kForwardMerge, "ForwardShadowMergeCS.hlsl", "", "ForwardShadowMergeCS" },
		{ Id::kDenoiseTile, "DenoiseTileCS.hlsl", "", "DenoiseTileCS" },
		{ Id::kDenoiseHalfH, "DenoiseSpatialCS.hlsl", "DENOISE_HALF", "DenoiseSpatialCS (half)" },
		{ Id::kDenoiseH, "DenoiseSpatialCS.hlsl", "", "DenoiseSpatialCS" },
		{ Id::kDenoiseHalfV, "DenoiseSpatialCS.hlsl", "DENOISE_HALF,DENOISE_VERTICAL", "DenoiseSpatialCS (half, vertical)" },
		{ Id::kDenoiseV, "DenoiseSpatialCS.hlsl", "DENOISE_VERTICAL", "DenoiseSpatialCS (vertical)" },
		{ Id::kSigmaPrep, "SigmaPrepCS.hlsl", "", "SigmaPrepCS" },
		{ Id::kSigmaPrepThin, "SigmaPrepCS.hlsl", "SIGMA_THIN_TRACE", "SigmaPrepCS (shadow from trace only)" },
		{ Id::kPointRem, "PointRemainderCS.hlsl", "", "PointRemainderCS" },
		{ Id::kPointRemTemporal, "PointRemainderCS.hlsl", "REM_TEMPORAL", "PointRemainderCS (temporal)" },
		{ Id::kPointRemTemporalLds, "PointRemainderCS.hlsl", "REM_TEMPORAL,REM_LDS", "PointRemainderCS (temporal, REM_LDS)" },
		{ Id::kPointMask, "PointMaskCS.hlsl", "", "PointMaskCS" },
		{ Id::kPointResolve, "PointResolveCS.hlsl", "", "PointResolveCS" },
		{ Id::kAOTemporal, "RTAOTemporalCS.hlsl", "", "RTAOTemporalCS" },
		{ Id::kAOComposite, "RTAOCompositeCS.hlsl", "", "RTAOCompositeCS" },
		{ Id::kAOFFullH, "RTAOFilterCS.hlsl", "RTAO_FULL", "RTAOFilterCS (full, horizontal)" },
		{ Id::kAOFFullV, "RTAOFilterCS.hlsl", "RTAO_FULL,RTAO_VERTICAL", "RTAOFilterCS (full, vertical)" },
		{ Id::kAOFDown, "RTAOFilterCS.hlsl", "RTAO_DOWN", "RTAOFilterCS (down)" },
		{ Id::kAOFBlurH, "RTAOFilterCS.hlsl", "RTAO_BLUR", "RTAOFilterCS (blur)" },
		{ Id::kAOFBlurV, "RTAOFilterCS.hlsl", "RTAO_BLUR,RTAO_VERTICAL", "RTAOFilterCS (blur, vertical)" },
		{ Id::kAOFUp, "RTAOFilterCS.hlsl", "RTAO_UP", "RTAOFilterCS (up)" },
		{ Id::kAOFDetail, "RTAOFilterCS.hlsl", "RTAO_DETAIL", "RTAOFilterCS (detail)" },
		{ Id::kAODetailTemporal, "RTAOTemporalCS.hlsl", "RTAO_DETAIL_HISTORY", "RTAOTemporalCS (detail)" },
		{ Id::kSpecOccH, "RTSpecOccCS.hlsl", "", "RTSpecOccCS (horizontal)" },
		{ Id::kSpecOccV, "RTSpecOccCS.hlsl", "RTSO_VERTICAL", "RTSpecOccCS (vertical)" },
		{ Id::kAOTemporalV2, "RTAOTemporalCS.hlsl", "RTAO_TEMPORAL_V2", "RTAOTemporalCS (v2)" },
		{ Id::kAOTileMark, "RTAOFilterCS.hlsl", "RTAO_TILE_MARK", "RTAOFilterCS (tile mark)" },
		{ Id::kAOTileDistH, "RTAOFilterCS.hlsl", "RTAO_TILE_DIST", "RTAOFilterCS (tile distance)" },
		{ Id::kAOTileDistV, "RTAOFilterCS.hlsl", "RTAO_TILE_DIST,RTAO_VERTICAL", "RTAOFilterCS (tile distance, vertical)" },
		{ Id::kAOTemporalV2Wide, "RTAOTemporalCS.hlsl", "RTAO_TEMPORAL_V2,RTAO_WIDE", "RTAOTemporalCS (v2, 16x16)" },
		{ Id::kAOResolve, "RTAOResolveCS.hlsl", "", "RTAOResolveCS" },
		{ Id::kAONormalPrep, "AONormalPrepCS.hlsl", "", "AONormalPrepCS" },
		{ Id::kWaterPrep, "WaterPrepCS.hlsl", "", "WaterPrepCS" },
		{ Id::kSSSCasterTiles, "DenoiseTileCS.hlsl", "SSS_CASTER_TILES", "DenoiseTileCS (SSS caster tiles)" },
		{ Id::kAlphaMask, "AlphaMaskCS.hlsl", "", "AlphaMaskCS" },
		{ Id::kAlphaMaskRgba, "AlphaMaskCS.hlsl", "ALPHA_RGBA", "AlphaMaskCS (RGBA)" },
	} };
	[[nodiscard]] constexpr const Row& Get(Id a_id) { return kRows[static_cast<std::size_t>(a_id)]; }
	[[nodiscard]] constexpr bool RowsInOrder()
	{
		for (std::size_t i = 0; i < kIdCount; ++i)
			if (static_cast<std::size_t>(kRows[i].id) != i)
				return false;
		return true;
	}
	static_assert(RowsInOrder(), "Prewarm::kRows must be in Id order");

	/// The RT getters' sites that are not prewarmed, with the reason (the call-site scan of schedule_test accepts these and nothing else).
	struct Excluded
	{
		std::string_view file;
		std::string_view defines;
		std::string_view reason;
	};
	inline constexpr std::array<Excluded, 7> kExcluded = { {
		{ "ContractForwardCS.hlsl", "", "prewarmed outside this table: RayTracing::PrewarmContract, with the forward records, when the contract is in the build" },
		{ "OverlayCS.hlsl", "", "diagnostic: the debug overlay (a debug view, on demand)" },
		{ "OverlayCS.hlsl", "CHAR_VS_SCREEN", "diagnostic: Characters: RT vs Screen view" },
		{ "OverlayCS.hlsl", "CHAR_DEBUG", "diagnostic: character debug views" },
		{ "OverlayCS.hlsl", "REFLECTION_OWNER", "diagnostic: reflection owner view" },
		{ "RTAOCapturePackCS.hlsl", "", "diagnostic: the RTAO capture pack" },
		{ "WaterSurfaceDraw.hlsl", "", "prewarmed outside this table: RayTracing::PrewarmWaterSurface (R8, a VS / PS pair), while Water This Frame is on" },
	} };

	/// The point chain's shader files (PointV2Plan passes; their keys come from Build).
	inline constexpr std::array<std::string_view, 7> kPointFiles = { "PointDenoiseV2CS.hlsl", "PointDenoiseV2FastCS.hlsl", "PointDenoiseV2StabCS.hlsl",
		"PointDenoiseV2FixCS.hlsl", "PointWideTilesCS.hlsl", "PointTapPackCS.hlsl", "PointTileClassCS.hlsl" };

	/// What the prewarm reads from the settings and the session latches (RayTracing::PrewarmViewNow fills it).
	struct View
	{
		bool rtWanted = false;
		bool sunOn = false;
		bool sunPenumbra = false;  // the sun route can reach Penumbra (chosen, or the non-RR choice while RR is selected)
		bool sunSigma = false;     // ... SIGMA
		bool sigmaThin = false;    // SIGMA: Shadow From Trace Only, and its variant not failed
		bool pointLights = false;  // the Point Light Shadows setting
		bool bodyMark = false;     // point lights on, or Characters on Ray traced: PrepareDepthMask makes the marks on any frame with either
		bool pointRemFailed = false;
		bool pointRemLdsFailed = false;  // (53ak) the REM_LDS variant failed: the plain temporal pass
		bool ao = false, aoFullRes = false, aoSpecOcc = false, aoTemporalV2 = false, aoBroad = false;
		bool aoSmoothNormals = false;  // the AO tier smooths normals and that part has not failed
		bool waterPoint = false;       // point lights on water (on unless its resources failed)
		bool sssCasterTiles = false;   // sun on and Screen Space Shadows loaded (its non-RT casters pass reads the tile mask)
		int pointChoice = PointV2Plan::kModeV2, pointNonRR = PointV2Plan::kModeV2;
		bool pointChainFailed = false, pointDecodeFailed = false;
		bool alphaCopies = false, alphaRgba = false;  // (S3.3 review SF4) alpha copies wanted and possible; their format
	};

	struct KeySet
	{
		std::array<Id, kIdCount> ids{};
		std::size_t count = 0;
		constexpr void Add(Id a_id)
		{
			if (!Has(a_id) && count < ids.size())
				ids[count++] = a_id;
		}
		[[nodiscard]] constexpr bool Has(Id a_id) const
		{
			for (std::size_t i = 0; i < count; ++i)
				if (ids[i] == a_id)
					return true;
			return false;
		}
	};

	/// (S3.3 review SF5) What the prewarm reads, as plain values: the settings (validated: RayTracing::ValidDenoiser, DenoiseRoute::ClampPoint),
	/// the session latches and the AO tier. RayTracing::PrewarmInputsNow fills it; ViewOf is the one settings -> prewarm mapping, used by the
	/// prewarm and by tools/schedule_test.cpp (B).
	inline constexpr int kSunPenumbra = 2, kSunRR = 3, kSunSigma = 4;  // RayTracing::DenoiserMode
	struct Inputs
	{
		bool rtWanted = false;
		bool sunOn = false;
		int sunDenoiser = kSunPenumbra, sunNonRR = kSunPenumbra;
		bool sigmaFaulted = false, sigmaThinSetting = false, sigmaThinFailed = false;
		bool pointLights = false;    // the setting
		bool pointLightsOn = false;  // RayTracing::PointLightsOn (the setting and its resources)
		bool characters = false;     // the Characters setting (Ray traced)
		bool pointRemFailed = false, pointRemLdsFailed = false;
		bool pointWaterOn = false;
		int pointChoice = PointV2Plan::kModeV2, pointNonRR = PointV2Plan::kModeV2;
		bool pointChainFailed = false, pointDecodeFailed = false;
		bool ao = false, aoTemporal = false, aoSpecOcc = false;
		bool tierFullRes = false, tierTemporalV2 = false, tierSmoothNormals = false;
		int tierBroadRate = 0;
		bool aoSmoothFaulted = false;
		bool sssLoaded = false;  // Screen Space Shadows is loaded
		bool alphaCopies = false, alphaRgba = false;
	};
	[[nodiscard]] constexpr View ViewOf(const Inputs& a_in)
	{
		View v;
		v.rtWanted = a_in.rtWanted;
		v.sunOn = a_in.sunOn;
		v.sunPenumbra = a_in.sunDenoiser == kSunPenumbra || (a_in.sunDenoiser == kSunRR && a_in.sunNonRR == kSunPenumbra);
#ifndef S33_MUTATE_SIGMA  // (schedule_test mutation: SIGMA as the non-RR choice under DLSS RR forgotten)
		v.sunSigma = !a_in.sigmaFaulted && (a_in.sunDenoiser == kSunSigma || (a_in.sunDenoiser == kSunRR && a_in.sunNonRR == kSunSigma));
#else
		v.sunSigma = !a_in.sigmaFaulted && a_in.sunDenoiser == kSunSigma;
#endif
		v.sigmaThin = a_in.sigmaThinSetting && !a_in.sigmaThinFailed;
		v.pointLights = a_in.pointLights;
#ifndef S33_MUTATE_BODYMARK  // (schedule_test mutation: the frames with characters and no point-light trace forgotten)
		v.bodyMark = a_in.pointLightsOn || a_in.characters;
#else
		v.bodyMark = a_in.pointLightsOn;
#endif
		v.pointRemFailed = a_in.pointRemFailed;
#ifndef S33_MUTATE_REM  // (schedule_test mutation: the REM_LDS latch read as failed)
		v.pointRemLdsFailed = a_in.pointRemLdsFailed;
#else
		v.pointRemLdsFailed = true;
#endif
		v.ao = a_in.ao;
		v.aoFullRes = a_in.tierFullRes;
		v.aoSpecOcc = a_in.aoSpecOcc;
		v.aoTemporalV2 = a_in.aoTemporal && a_in.tierTemporalV2;
		v.aoBroad = a_in.tierBroadRate > 0;
		v.aoSmoothNormals = a_in.tierSmoothNormals && !a_in.aoSmoothFaulted;
		v.waterPoint = a_in.pointLightsOn && a_in.pointWaterOn;
		v.sssCasterTiles = a_in.sunOn && a_in.sssLoaded;
		v.pointChoice = a_in.pointChoice;
		v.pointNonRR = a_in.pointNonRR;
		v.pointChainFailed = a_in.pointChainFailed;
		v.pointDecodeFailed = a_in.pointDecodeFailed;
		v.alphaCopies = a_in.alphaCopies;
		v.alphaRgba = a_in.alphaRgba;
		return v;
	}

	/// (S3.3 review SF5) One traced frame's runtime decisions, and the non-point getters it calls: the call-site conditions of RayTracing.cpp
	/// written down once (each line names its caller). The prewarm's keys are the union over every frame a View can produce (NonPointKeys);
	/// tools/schedule_test.cpp derives the frames from Inputs on its own and checks them against it.
	enum class SunRoute : std::uint8_t
	{
		kPenumbra,  // DenoiseTileCS + DenoiseSpatialCS x 4 (RunDenoiser)
		kSigma,     // SigmaPrepCS, thin or plain (RunSigma)
		kOther      // DLSS RR / Off / SIGMA not available: CombineCS alone
	};
	struct FrameUse
	{
		bool sunOn = false;
		SunRoute sun = SunRoute::kOther;
		bool sigmaThin = false;
		bool pointLights = false, bodyMark = false;
		bool remainder = false, remLds = false;  // DenoisePointRemainder: REM_LDS when the Penumbra v2 chain ran and REM_LDS has not failed
		bool water = false;
		bool ao = false, aoFullRes = false, aoSpecOcc = false, aoTemporalV2 = false, aoBroad = false, aoSmoothNormals = false;
		bool sssCasterTiles = false;
		bool alpha = false, alphaRgba = false;
	};
	[[nodiscard]] constexpr KeySet UsedKeys(const FrameUse& a_f)
	{
		KeySet k;
		k.Add(Id::kPrepare);  // RunFrame: PrepareDepthMask
		if (a_f.bodyMark)
			k.Add(Id::kPrepareBody);  // (53r) RunFrame / RunNoSunFrame / RunInteriorFrame: PrepareDepthMask's body-mark variant
		if (a_f.alpha)
			k.Add(a_f.alphaRgba ? Id::kAlphaMaskRgba : Id::kAlphaMask);  // RunFrame / RunNoSunFrame: the alpha copies
		if (a_f.sunOn) {
			k.Add(Id::kCombine);       // the sun's combine
			k.Add(Id::kForwardMerge);  // (47z) the forward shadow merge
			if (a_f.sun == SunRoute::kPenumbra) {
				k.Add(Id::kDenoiseTile);
				k.Add(Id::kDenoiseHalfH);
				k.Add(Id::kDenoiseH);
				k.Add(Id::kDenoiseHalfV);
				k.Add(Id::kDenoiseV);
			} else if (a_f.sun == SunRoute::kSigma)
				k.Add(a_f.sigmaThin ? Id::kSigmaPrepThin : Id::kSigmaPrep);  // RunSigma
			if (a_f.sssCasterTiles)
				k.Add(Id::kSSSCasterTiles);  // MakeSSSCasterTiles (Screen Space Shadows' non-RT casters pass)
		}
		if (a_f.pointLights) {
			k.Add(Id::kPointMask);
			if (a_f.remainder) {
				k.Add(Id::kPointRem);
				k.Add(Id::kPointResolve);  // (R6) ResolvePointBand (New Rules: Light Selection runs only with the remainder)
				k.Add(a_f.remLds ? Id::kPointRemTemporalLds : Id::kPointRemTemporal);
			}
			if (a_f.water)
				k.Add(Id::kWaterPrep);  // the water draw's hook
		}
		if (a_f.ao) {
			k.Add(Id::kAOTemporal);
			k.Add(Id::kAOComposite);
			if (a_f.aoFullRes) {
				k.Add(Id::kAOFFullH);
				k.Add(Id::kAOFFullV);
			} else {
				k.Add(Id::kAOFDown);
				k.Add(Id::kAOFBlurH);
				k.Add(Id::kAOFBlurV);
				k.Add(Id::kAOFUp);
			}
			k.Add(Id::kAOFDetail);
			k.Add(Id::kAODetailTemporal);
			if (a_f.aoSpecOcc) {
				k.Add(Id::kSpecOccH);
				k.Add(Id::kSpecOccV);
			}
			if (a_f.aoTemporalV2) {
				k.Add(Id::kAOTemporalV2);
				k.Add(Id::kAOTemporalV2Wide);
			}
			k.Add(Id::kAOTileMark);
			k.Add(Id::kAOTileDistH);
			k.Add(Id::kAOTileDistV);
			if (a_f.aoBroad)
				k.Add(Id::kAOResolve);
			if (a_f.aoSmoothNormals)
				k.Add(Id::kAONormalPrep);  // RunAONormalPrep (the plain variant: RTAO's tier smooths normals)
		}
		return k;
	}

	/// Every non-point key the settings reach: the union of UsedKeys over the frames a View can produce (the sun route each way it can run,
	/// the remainder with and without REM_LDS, every feature on).
	[[nodiscard]] constexpr KeySet NonPointKeys(const View& a_v)
	{
		KeySet k;
		if (!a_v.rtWanted)
			return k;
		FrameUse f;
		f.sunOn = a_v.sunOn;
		f.sigmaThin = a_v.sigmaThin;
		f.pointLights = a_v.pointLights;
		f.bodyMark = a_v.bodyMark;
		f.remainder = a_v.pointLights && !a_v.pointRemFailed;
		f.water = a_v.waterPoint;
		f.ao = a_v.ao;
		f.aoFullRes = a_v.aoFullRes;
		f.aoSpecOcc = a_v.aoSpecOcc;
		f.aoTemporalV2 = a_v.aoTemporalV2;
		f.aoBroad = a_v.aoBroad;
		f.aoSmoothNormals = a_v.aoSmoothNormals;
		f.sssCasterTiles = a_v.sssCasterTiles;
		f.alpha = a_v.alphaCopies;
		// (S3.3 follow-up) Both alpha copy formats: the layers' format (Backend::AlphaCopiesRgba) can change when they are first made, after the
		// top-up read it; each variant has its own slot, so neither prewarm evicts the other.
#ifdef S33_MUTATE_ALPHAFMT
		for (const bool rgba : { a_v.alphaRgba })  // (mutation) only the format the top-up read
#else
		for (const bool rgba : { false, true })
#endif
		for (const SunRoute sun : { SunRoute::kPenumbra, SunRoute::kSigma, SunRoute::kOther }) {
			if ((sun == SunRoute::kPenumbra && !a_v.sunPenumbra) || (sun == SunRoute::kSigma && !a_v.sunSigma))
				continue;
			for (const bool lds : { false, true }) {
				if (lds && a_v.pointRemLdsFailed)
					continue;
				f.alphaRgba = rgba;
				f.sun = sun;
				f.remLds = lds;
				const KeySet used = UsedKeys(f);
				for (std::size_t i = 0; i < used.count; ++i)
					k.Add(used.ids[i]);
			}
		}
		return k;
	}

	/// The point denoiser routes the settings reach (DenoiseRoute::PointEffective / PointRun): the choice, and while DLSS RR is selected its
	/// non-RR choice too. The RR decode only when RR is selected (a later switch to RR from F11 compiles under "menu", Q12). Off is not a
	/// route (a saved Off loads as Penumbra v2). A route whose chain / decode failed this session is gone.
	struct Modes
	{
		std::array<int, 2> mode{};
		std::size_t count = 0;
	};
	[[nodiscard]] constexpr Modes PointModes(const View& a_v)
	{
		Modes m;
		if (!a_v.rtWanted || !a_v.pointLights)
			return m;
		auto add = [&](int a_mode) {
			if (a_mode == PointV2Plan::kModeV2 && a_v.pointChainFailed)
				return;
			if (a_mode == PointV2Plan::kModeRR && a_v.pointDecodeFailed)
				return;
			if (a_mode != PointV2Plan::kModeV2 && a_mode != PointV2Plan::kModeRR)
				return;
			for (std::size_t i = 0; i < m.count; ++i)
				if (m.mode[i] == a_mode)
					return;
			m.mode[m.count++] = a_mode;
		};
		add(a_v.pointChoice);
		if (a_v.pointChoice == PointV2Plan::kModeRR)
			add(a_v.pointNonRR);
		return m;
	}

	/// The runtime part of PointV2Plan::In (what the frame decides, not the settings): wide, motion, K <= 4, the wide texture, the beam
	/// opening, history, wide history, length history. Every combination is planned at prewarm (256 per route).
	inline constexpr std::uint32_t kPointRuntimeBits = 8;
	inline constexpr std::uint32_t kPointRuntimeCombos = 1u << kPointRuntimeBits;
	/// a_base: the settings and latches part (RayTracing::PointV2PlanInput); a_wideFailed: 4 lights per pixel are traced (the wide variant
	/// failed this session: the frame never asks for slots 4 - 5 again).
	[[nodiscard]] constexpr PointV2Plan::In PointInput(PointV2Plan::In a_base, int a_mode, std::uint32_t a_bits, bool a_wideFailed)
	{
		PointV2Plan::In in = a_base;
		in.mode = a_mode;
		in.debug = false;
		in.debugMoving = false;
		in.wide = (a_bits & 1u) != 0 && !a_wideFailed;
		in.motion = (a_bits & 2u) != 0;
		in.k4 = (a_bits & 4u) != 0;
		in.wideSRV = (a_bits & 8u) != 0;
		in.beamOpening = (a_bits & 16u) != 0;
		in.history = (a_bits & 32u) != 0;
		in.wideHistoryValid = (a_bits & 64u) != 0;
#ifndef S33_MUTATE_LENVALID  // (schedule_test mutation: a runtime field left out of the prewarm domain)
		in.lenValid = (a_bits & 128u) != 0;
#else
		in.lenValid = false;
#endif
		return in;
	}

	/// (S3.3 review SF5) The point chain's failure ladder for one input, the loop shared by RayTracing::PrewarmPointPlans and
	/// tools/schedule_test.cpp (D): plan with the current latches (a_plan; null = the plan does not fit, the chain fails), each pass's shader
	/// (a_ready), and on a failing one its PointV2Plan::OnShaderFailed rung (a_fail: the latch and its log line; false = the chain / decode
	/// itself), then plan again with the new latch. FinishPointLightsV2 runs the same rungs on a visible frame (with its texture steps).
	enum class LadderEnd : std::uint8_t
	{
		kReady,          // the settled plan's shaders are all there
		kFailed,         // the chain / decode itself: the next rung of the ladder (DenoiseRoute) for the session
		kOutOfAttempts,  // more re-plans than rungs (not reached: each rung is taken once)
	};
	inline constexpr int kLadderAttempts = 16;
	template <class PlanFn, class ReadyFn, class FailFn>
	[[nodiscard]] LadderEnd RunPointLadder(PlanFn&& a_plan, ReadyFn&& a_ready, FailFn&& a_fail)
	{
		for (int attempt = 0; attempt < kLadderAttempts; ++attempt) {
			bool wide = false;
			const PointV2Plan::Plan* plan = a_plan(wide);
			if (!plan)
				return LadderEnd::kFailed;
			bool replan = false;
			for (std::size_t i = 0; i < plan->passes.size(); ++i) {
				if (a_ready(i))
					continue;
#ifndef S33_MUTATE_LADDER  // (schedule_test mutation: the prewarm without the ladder: the chain fails at the first failing shader)
				if (!a_fail(PointV2Plan::OnShaderFailed(*plan, plan->passes[i].shader, wide), plan->passes[i], wide))
					return LadderEnd::kFailed;
				replan = true;
				break;
#else
				(void)a_fail;
				return LadderEnd::kFailed;
#endif
			}
			if (!replan)
				return LadderEnd::kReady;
		}
		return LadderEnd::kOutOfAttempts;
	}

	/// The file name at the end of a getter's path (Data\Shaders\RayTracing\X.hlsl -> X.hlsl).
	[[nodiscard]] constexpr std::string_view FileOf(std::string_view a_path)
	{
		const std::size_t slash = a_path.find_last_of("\\/");
		return slash == std::string_view::npos ? a_path : a_path.substr(slash + 1);
	}
	[[nodiscard]] constexpr bool IsPointFile(std::string_view a_file)
	{
		for (const auto f : kPointFiles)
			if (f == a_file)
				return true;
		return false;
	}
	[[nodiscard]] constexpr std::wstring_view FileOfW(std::wstring_view a_path)
	{
		const std::size_t slash = a_path.find_last_of(L"\\/");
		return slash == std::wstring_view::npos ? a_path : a_path.substr(slash + 1);
	}
	/// A getter's key is one the prewarm can cover (a table row or a point-chain file): its compile outside loading is a miss; anything else
	/// (diagnostics) is not.
	[[nodiscard]] constexpr bool Covers(std::string_view a_file, std::string_view a_defines)
	{
		for (const auto& row : kRows)
			if (row.file == a_file && row.defines == a_defines)
				return true;
		return IsPointFile(a_file);
	}

	/// (54o) A key that is a diagnostic on demand (a kExcluded row whose reason starts "diagnostic:"; a row without defines covers the file).
	/// Only these are counted as diagnostic compiles; any other key that compiles outside the precompile is a miss (visible or menu), table row
	/// or not (before 54o every key outside the table counted as diagnostic, which hid new first-use getters).
	[[nodiscard]] constexpr bool IsDiagnosticKey(std::string_view a_file, std::string_view a_defines)
	{
		for (const auto& e : kExcluded)
			if (e.reason.starts_with("diagnostic:") && e.file == a_file && (e.defines.empty() || a_defines.find(e.defines) != std::string_view::npos))
				return true;
		return false;
	}

	// (54o) A compile's class is Util::RuntimeCompile's (the one compile counter; a frame with F11 open is a visible frame): the RT getters only
	// mark a diagnostic key (IsDiagnosticKey) before the compile it counts.
}
