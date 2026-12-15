#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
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
		{ "OverlayCS.hlsl", "", "diagnostic: the debug overlay (a debug view, on demand)" },
		{ "OverlayCS.hlsl", "CHAR_VS_SCREEN", "diagnostic: Characters: RT vs Screen view" },
		{ "OverlayCS.hlsl", "CHAR_DEBUG", "diagnostic: character debug views" },
		{ "OverlayCS.hlsl", "REFLECTION_OWNER", "diagnostic: reflection owner view" },
		{ "RTAOCapturePackCS.hlsl", "", "diagnostic: the RTAO capture pack" },
		{ "AlphaMaskCS.hlsl", "", "loading-time: the transition frames' alpha copies (49c), not a visible frame" },
		{ "AlphaMaskCS.hlsl", "ALPHA_RGBA", "loading-time: the transition frames' alpha copies (49c), not a visible frame" },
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
		bool bodyMark = false;     // point lights on and a body beam / lamp rule on (53r)
		bool pointRemFailed = false;
		bool pointRemLdsFailed = false;  // (53ak) the REM_LDS variant failed: the plain temporal pass
		bool ao = false, aoFullRes = false, aoSpecOcc = false, aoTemporalV2 = false, aoBroad = false;
		bool aoSmoothNormals = false;  // the AO tier smooths normals and that part has not failed
		bool waterPoint = false;       // point lights on water (on unless its resources failed)
		bool sssCasterTiles = false;   // sun on and Screen Space Shadows loaded (its non-RT casters pass reads the tile mask)
		int pointChoice = PointV2Plan::kModeV2, pointNonRR = PointV2Plan::kModeV2;
		bool pointChainFailed = false, pointDecodeFailed = false;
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

	/// Every non-point key the settings reach (the 46p list of PrecompileShaders, plus G-a ... G-d).
	[[nodiscard]] constexpr KeySet NonPointKeys(const View& a_v)
	{
		KeySet k;
		if (!a_v.rtWanted)
			return k;
		k.Add(Id::kPrepare);
		if (a_v.bodyMark)
			k.Add(Id::kPrepareBody);
		if (a_v.sunOn) {
			k.Add(Id::kCombine);
			k.Add(Id::kForwardMerge);
			if (a_v.sunPenumbra) {
				k.Add(Id::kDenoiseTile);
				k.Add(Id::kDenoiseHalfH);
				k.Add(Id::kDenoiseH);
				k.Add(Id::kDenoiseHalfV);
				k.Add(Id::kDenoiseV);
			}
			if (a_v.sunSigma) {
#ifndef S33_MUTATE_SIGMA  // (schedule_test mutation: a SIGMA key dropped)
				k.Add(a_v.sigmaThin ? Id::kSigmaPrepThin : Id::kSigmaPrep);
#endif
			}
			if (a_v.sssCasterTiles)
				k.Add(Id::kSSSCasterTiles);
		}
		if (a_v.pointLights) {
			k.Add(Id::kPointMask);
			if (!a_v.pointRemFailed) {
#ifndef S33_MUTATE_REM  // (schedule_test mutation: the remainder's temporal key dropped)
				if (!a_v.pointRemLdsFailed)
					k.Add(Id::kPointRemTemporalLds);
#endif
				k.Add(Id::kPointRem);
				k.Add(Id::kPointRemTemporal);
			}
			if (a_v.waterPoint)
				k.Add(Id::kWaterPrep);
		}
		if (a_v.ao) {
			k.Add(Id::kAOTemporal);
			k.Add(Id::kAOComposite);
			if (a_v.aoFullRes) {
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
			if (a_v.aoSpecOcc) {
				k.Add(Id::kSpecOccH);
				k.Add(Id::kSpecOccV);
			}
			if (a_v.aoTemporalV2) {
				k.Add(Id::kAOTemporalV2);
				k.Add(Id::kAOTemporalV2Wide);
			}
			k.Add(Id::kAOTileMark);
			k.Add(Id::kAOTileDistH);
			k.Add(Id::kAOTileDistV);
			if (a_v.aoBroad)
				k.Add(Id::kAOResolve);
			if (a_v.aoSmoothNormals)
				k.Add(Id::kAONormalPrep);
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

	/// (S3.3 C7) A compile's class (s33-definitions S33.4).
	enum class CompileClass : std::uint8_t
	{
		kPrewarm,     // inside RunPrewarm
		kLoading,     // a loading screen or the main menu (not a miss)
		kDiagnostic,  // a key the prewarm does not cover (diagnostics, on demand)
		kMenu,        // with F11 open (a settings change by the user)
		kVisible,     // a visible frame: the miss the prewarm exists to prevent
		kCount
	};
	[[nodiscard]] constexpr CompileClass Classify(bool a_inPrewarm, bool a_loading, bool a_covered, bool a_menuOpen)
	{
		if (a_inPrewarm)
			return CompileClass::kPrewarm;
		if (a_loading)
			return CompileClass::kLoading;
		if (!a_covered)
			return CompileClass::kDiagnostic;
		return a_menuOpen ? CompileClass::kMenu : CompileClass::kVisible;
	}
}
