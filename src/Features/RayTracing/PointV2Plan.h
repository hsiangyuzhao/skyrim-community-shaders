#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// (S3.2 C4) Penumbra v2 as one chain: the pure plan of FinishPointLightsV2 (no engine, no D3D: tools/pv2plan_test.cpp compares it with
// the b90edf9c6 decision code on the whole input domain, s32-definitions S32.4). The plan says which passes run, in which order, with which
// shader file + macros, which resources are bound to which slots (symbols; RayTracing resolves them), the dispatch size rule and the timer
// bucket; and the switch-dependent constant-buffer flag bits.
//
// The chain (the 53aa Fast Path, now the only Penumbra v2 chain): [PointWideTilesCS + dilate] -> PointTapPackCS -> [PointTileClassCS x3]
// -> PointDenoiseV2FastCS (this frame's result into pointVis / pointWide) -> PointDenoiseV2StabCS (into the scratch) -> PointDenoiseV2FixCS
// (back into pointVis / pointWide). DLSS RR and Off: PointDenoiseV2CS alone (decode + the effects copy).
// Fixed (S3.2, s32-definitions S32.2): Fast Path, Skip Temporal Sweep Without History, Register Sweeps, Shared-Memory Remainder, Extra
// Lights: Skip Where Unused on; Fast Plane, History-Scaled Wide, 3x3 Temporal, Half-Resolution Wide, Light Rebuild off. Kept switches
// (until R9): Tile Classification, Entry Without Double Work, History Fix Performance Mode, Smaller Sparkle Check, Anti-Lag, Follow Opening.
namespace PointV2Plan
{
	/// (S3.2 C7) The macros fixed by S3.2 are resolved in the shader files: the plan no longer passes them.
	inline constexpr bool kMacrosResolved = true;  // (S3.2 C7) the chain's fixed macros are baked into the shader files

	inline constexpr int kModeOff = 0, kModeV2 = 2, kModeRR = 3;
	inline constexpr std::uint32_t kFlagWideTiles = 1048576u, kFlagFollowOpening = 2097152u;  // PointDenoiseCB flag bits (PointDenoiseV2*CS)

	enum class Res : std::uint8_t
	{
		kNone,
		kPLVis,       // the trace's slot rays (backend)
		kPLSources,   // the trace's slot source ids (backend)
		kDepthMask,   // (backend)
		kMotion,      // last frame's game motion vectors
		kPLWide,      // the trace's slots 4 - 5 (backend)
		kVisRead,     // history (pointVis / Idx / Dist / Wide / Len [read])
		kIdxRead,
		kDistRead,
		kWideRead,
		kLenRead,
		kVisWrite,  // this frame (pointVis / Idx / Dist / Wide / Len [write])
		kIdxWrite,
		kDistWrite,
		kWideWrite,
		kLenWrite,
		kDebugColor,
		kRaw,  // DLSS RR: the decoded rays
		kRawWide,
		kCleanCounter,  // the PL_CLEAN twin's per-frame counts
		kWideTileRaw,
		kWideTileNear,
		kTapPacked,
		kUnormRamp,
		kTileClass0,
		kTileClass1,
		kSpatial,  // the scratch textures
		kSpatialWide,
		kHist,
		kRadius,
		kStats,    // b90edf9c6 only (Count Filter Work's counter, removed in S3.2 C6): the oracle
		kWideMip,  // b90edf9c6 only (Half-Resolution Wide Filter): the oracle
		kPv2Tel,   // (R9 telemetry) PointDenoiseV2StabCS PL_TEL's 16-word counter (u4)
		kNaCounter,  // (U1-3) RayTracing::NaCounterUAV: the no-answer fills / fall-backs of the main pass (u11)
		kCount
	};

	enum class Shader : std::uint8_t
	{
		kWideTiles,
		kWideDilate,
		kTapPack,
		kWideMip,  // the oracle only
		kTileClass,
		kTileClassH,
		kTileClassV,
		kMain,
		kStab,
		kFix,
		kCopy  // the oracle only (the 53w chain's copies): srv[0] -> uav[0]
	};
	enum class Dims : std::uint8_t
	{
		kFull8,      // (w + 7) / 8, (h + 7) / 8
		kTiles,      // tw = (w + 7) / 8, th = (h + 7) / 8
		kTilesDiv8,  // (tw + 7) / 8, (th + 7) / 8
		kTilesDiv4X,  // (tw + 3) / 4, th
		kHalf8,      // ((w + 1) / 2 + 7) / 8, ((h + 1) / 2 + 7) / 8
		kCopy
	};
	enum class Bucket : std::uint8_t
	{
		kDenoise,  // RayTracingPointDenoise: tiles, pack, main
		kStab,     // RayTracingPointStab
		kFix       // RayTracingPointFix
	};

	struct Pass
	{
		Shader shader{};
		std::string file;     // under Data\Shaders\RayTracing
		std::string defines;  // comma list ("" = none)
		std::array<Res, 15> srv{};
		std::uint8_t srvCount = 0;
		std::array<Res, 12> uav{};
		std::uint8_t uavCount = 0;
		Dims dims = Dims::kFull8;
		Bucket bucket = Bucket::kDenoise;
		bool setCB = false;  // bind b0 / b1 before this pass
	};

	struct In
	{
		int mode = kModeV2;  // the effective point denoiser (0 Off, 2 Penumbra v2, 3 DLSS RR)
		bool wide = false;   // slots 4 - 5 this frame (after the wide variant's availability)
		bool motion = false;  // last frame's motion vectors exist
		bool debug = false;   // a point-denoiser debug view (and its colour target)
		bool debugMoving = false;  // ... the Moving Pixels view
		bool cleanFailed = false, matchFailed = false;
		bool k4 = true;           // pointK <= 4
		bool wideSRV = true;      // the trace's slot 4 - 5 texture exists
		bool wideTilesFailed = false;
		bool tileClass = true, tileClassFailed = false;  // kept switches + their session latches
		bool entry = true;
		bool antiLag = true, antiLagFailed = false;
		bool fixPerf = true, fixPerfFailed = false;
		bool ringFix = true, ringFixFailed = false;
		bool followOpening = true, beamOpening = false;
		bool history = false, wideHistoryValid = false, lenValid = false;
		bool tel = false, telFailed = false;  // (R9) the G7 counters (PL_TEL in the main pass and Stab; New Rules only) + their session latch
	};

	/// (S3.2 N5) The plan depends on nothing but In: its bits as a cache key (RayTracing keeps the built plans and their shaders by it, so a
	/// frame builds no vector or string). Every field of In is in the key (pv2plan_test checks each one changes it).
	[[nodiscard]] constexpr std::uint64_t Key(const In& a_in)
	{
		std::uint64_t k = static_cast<std::uint64_t>(a_in.mode & 3);
		int bit = 2;
		for (const bool b : { a_in.wide, a_in.motion, a_in.debug, a_in.debugMoving, a_in.cleanFailed, a_in.matchFailed, a_in.k4, a_in.wideSRV,
				 a_in.wideTilesFailed, a_in.tileClass, a_in.tileClassFailed, a_in.entry, a_in.antiLag, a_in.antiLagFailed, a_in.fixPerf, a_in.fixPerfFailed,
				 a_in.ringFix, a_in.ringFixFailed, a_in.followOpening, a_in.beamOpening, a_in.history, a_in.wideHistoryValid, a_in.tel, a_in.telFailed,
#ifndef PV2_MUTATE_N5  // (pv2plan_test mutation: a field left out of the key)
				 a_in.lenValid
#endif
			 })
			k |= static_cast<std::uint64_t>(b) << bit++;
		return k;
	}

	struct Plan
	{
		bool clean = false, cleanUsed = false, match = false;
		bool chain = false;  // the Penumbra v2 chain (else PointDenoiseV2CS alone)
		bool tileClass = false, entry = false, antiLag = false, fixPerf = false, ringFix = false, count = false;  // count: the oracle only (b90edf9c6 Count Filter Work)
		bool wideTiles = false, wideHistory = false, lenHistory = false;
		bool remLds = false;  // the remainder's REM_LDS temporal pass
		bool tel = false;     // (R9) the G7 counters (PL_TEL)
		std::uint32_t switchFlags = 0;  // kFlagWideTiles | kFlagFollowOpening
		std::vector<Pass> passes;
	};

	inline void Append(std::string& a_list, std::string_view a_macro)
	{
		if (!a_list.empty())
			a_list += ',';
		a_list += a_macro;
	}

	/// PointDenoiseV2CS (DLSS RR / Off): PL_WIDE, PL_CLEAN, PL_MATCH as they apply.
	[[nodiscard]] inline std::string DecodeDefines(bool a_wide, bool a_clean, bool a_match)
	{
		std::string d;
		if (a_wide)
			Append(d, "PL_WIDE");
		if (a_clean)
			Append(d, "PL_CLEAN");
		if (a_match)
			Append(d, "PL_MATCH");
		return d;
	}
	/// PointDenoiseV2FastCS (the order of the b90edf9c6 define strings: the same shader cache names).
	[[nodiscard]] inline std::string MainDefines(bool a_wide, bool a_clean, bool a_match, bool a_tileClass, bool a_entry, bool a_tel = false)
	{
		std::string d = DecodeDefines(a_wide, a_clean, a_match);
		if constexpr (!kMacrosResolved) {
			Append(d, "PL_STAB");
			Append(d, "PL_FILL");
		}
		if (a_tileClass)
			Append(d, "PL_TILECLASS");
		if (a_entry) {
			Append(d, "PL_ENTRY");
			Append(d, "PL_TILEROT");
		}
		if (a_tel)
			Append(d, "PL_TEL");  // (R9) the moving bit in OutRadius
		return d;
	}
	[[nodiscard]] inline std::string StabDefines(bool a_antiLag, bool a_tel = false)
	{
		std::string d;
		if constexpr (!kMacrosResolved) {
			Append(d, "PL_LDS");
			Append(d, "PL_STABSKIP");
		}
		if (a_antiLag)
			Append(d, "PL_ANTILAG");
		if constexpr (!kMacrosResolved)
			Append(d, "PL_STABREG");
		if (a_tel)
			Append(d, "PL_TEL");  // (R9) the G7 counters
		return d;
	}
	[[nodiscard]] inline std::string FixDefines(bool a_fixPerf, bool a_ring)
	{
		std::string d;
		if constexpr (!kMacrosResolved)
			Append(d, "PL_NOCOPY");
		if (a_fixPerf)
			Append(d, "PL_FIXPERF");
		if constexpr (!kMacrosResolved)
			Append(d, "PL_FIXREG");
		if (a_ring)
			Append(d, "PL_FIXRING");
		return d;
	}

	[[nodiscard]] inline Plan Build(const In& a_in)
	{
		Plan p;
		const bool off = a_in.mode == kModeOff, rr = a_in.mode == kModeRR, v2 = a_in.mode == kModeV2;
		// Moving Characters: Clean Shadow History (fixed on, 53b): the PL_CLEAN twins with last frame's motion vectors; the Moving Pixels view
		// runs the detection with it too. Precise Surface Match (fixed on, 53b): PL_MATCH (no history to match in Off).
		p.cleanUsed = !off && a_in.motion && !a_in.cleanFailed;
		p.clean = p.cleanUsed || (a_in.debug && a_in.debugMoving && !off && a_in.motion && !a_in.cleanFailed);
		p.match = !off && !a_in.matchFailed;
		p.chain = v2;
		p.wideHistory = a_in.wide && a_in.wideHistoryValid && a_in.history;
		p.lenHistory = a_in.history && a_in.lenValid;
		p.wideTiles = a_in.wide && a_in.k4 && !a_in.wideTilesFailed && a_in.wideSRV;
		p.switchFlags = (p.wideTiles ? kFlagWideTiles : 0u) | (a_in.followOpening && a_in.beamOpening ? kFlagFollowOpening : 0u);
		if (p.chain) {
			p.tileClass = a_in.tileClass && !a_in.tileClassFailed;
			p.entry = a_in.entry;
			p.antiLag = a_in.antiLag && !a_in.antiLagFailed;
			p.fixPerf = a_in.fixPerf && !a_in.fixPerfFailed;
			p.ringFix = a_in.ringFix && !a_in.ringFixFailed;
			p.tel = a_in.tel && !a_in.telFailed;
		}
		p.remLds = p.chain;

		if (p.wideTiles) {
			Pass t;
			t.shader = Shader::kWideTiles;
			t.file = "PointWideTilesCS.hlsl";
			t.srv[0] = Res::kPLWide;
			t.srvCount = 1;
			t.uav[0] = Res::kWideTileRaw;
			t.uavCount = 1;
			t.dims = Dims::kTiles;
			p.passes.push_back(t);
			Pass d;
			d.shader = Shader::kWideDilate;
			d.file = "PointWideTilesCS.hlsl";
			d.defines = "PL_TILE_DILATE";
			d.srv[0] = Res::kWideTileRaw;
			d.srvCount = 1;
			d.uav[0] = Res::kWideTileNear;
			d.uavCount = 1;
			d.dims = Dims::kTilesDiv8;
			p.passes.push_back(d);
		}
		if (p.chain) {
			Pass k;
			k.shader = Shader::kTapPack;
			k.file = "PointTapPackCS.hlsl";
			k.srv[0] = Res::kPLVis;
			k.srv[1] = Res::kPLSources;
			k.srvCount = 2;
			k.uav[0] = Res::kTapPacked;
			k.uavCount = 1;
			k.setCB = true;
			p.passes.push_back(k);
			if (p.tileClass) {
				Pass c;
				c.shader = Shader::kTileClass;
				c.file = "PointTileClassCS.hlsl";
				c.srv[0] = Res::kTapPacked;
				c.srv[1] = a_in.wide ? Res::kPLWide : Res::kNone;
				c.srvCount = 2;
				c.uav[0] = Res::kTileClass0;
				c.uavCount = 1;
				c.dims = Dims::kTiles;
				p.passes.push_back(c);
				for (int pass = 0; pass < 2; ++pass) {
					Pass h;
					h.shader = pass == 0 ? Shader::kTileClassH : Shader::kTileClassV;
					h.file = "PointTileClassCS.hlsl";
					h.defines = pass == 0 ? "PL_TILE_DILATE_H" : "PL_TILE_DILATE_V";
					h.srv[0] = pass == 0 ? Res::kTileClass0 : Res::kTileClass1;
					h.srvCount = 1;
					h.uav[0] = pass == 0 ? Res::kTileClass1 : Res::kTileClass0;
					h.uavCount = 1;
					h.dims = Dims::kTilesDiv4X;
					p.passes.push_back(h);
				}
			}
		}
		{
			Pass m;
			m.shader = Shader::kMain;
			m.file = p.chain ? "PointDenoiseV2FastCS.hlsl" : "PointDenoiseV2CS.hlsl";
			m.defines = p.chain ? MainDefines(a_in.wide, p.clean, p.match, p.tileClass, p.entry, p.tel) : DecodeDefines(a_in.wide, p.clean, p.match);
			m.srv = { Res::kPLVis, Res::kPLSources, Res::kDepthMask, Res::kVisRead, Res::kIdxRead, Res::kDistRead, a_in.motion ? Res::kMotion : Res::kNone,
				a_in.wide ? Res::kPLWide : Res::kNone, p.wideHistory ? Res::kWideRead : Res::kNone, p.lenHistory ? Res::kLenRead : Res::kNone,
				p.wideTiles ? Res::kWideTileNear : Res::kNone, p.chain ? Res::kTapPacked : Res::kNone, p.chain ? Res::kUnormRamp : Res::kNone,
				p.tileClass ? Res::kTileClass0 : Res::kNone, Res::kNone };
			m.srvCount = p.tileClass ? 14 : (p.chain ? 13 : 11);
			m.uav = { Res::kVisWrite, Res::kIdxWrite, Res::kDistWrite, a_in.debug ? Res::kDebugColor : Res::kNone, a_in.wide ? Res::kWideWrite : Res::kNone,
				Res::kLenWrite, rr ? Res::kRaw : Res::kNone, rr && a_in.wide ? Res::kRawWide : Res::kNone, p.clean ? Res::kCleanCounter : Res::kNone,
				Res::kNone, Res::kNone, Res::kNone };
			m.uavCount = p.clean ? 9 : 8;
			if (p.chain) {
				m.uav[9] = Res::kHist;
				m.uav[10] = Res::kRadius;
				m.uavCount = 11;
			}
			// (U1-3) u11: the no-answer counter (RayTracing/PointNoAnswer.hlsli: a pixel without an answer filled from its donor or not).
			m.uav[11] = Res::kNaCounter;
			m.uavCount = 12;
			m.setCB = true;
			p.passes.push_back(m);
		}
		if (p.chain) {
			Pass s;
			s.shader = Shader::kStab;
			s.file = "PointDenoiseV2StabCS.hlsl";
			s.defines = StabDefines(p.antiLag, p.tel);
			s.srv[0] = Res::kVisWrite;
			s.srv[1] = Res::kPLSources;
			s.srv[2] = Res::kDepthMask;
			s.srv[3] = Res::kHist;
			s.srv[4] = a_in.wide ? Res::kWideWrite : Res::kNone;
			s.srv[5] = a_in.wide ? Res::kPLWide : Res::kNone;
			s.srv[6] = p.wideTiles ? Res::kWideTileNear : Res::kNone;
			s.srvCount = 7;
			if (p.tel) {
				s.srv[7] = Res::kRadius;  // (R9) the moving bit
				s.srvCount = 8;
			}
			// (U1-3) t8: the trace's raw PLVis (RayTracing/PointNoAnswer.hlsli: a pixel without an answer takes its donor's slots).
			s.srv[8] = Res::kPLVis;
			s.srvCount = 9;
			s.uav[0] = Res::kSpatial;
			s.uav[1] = Res::kLenWrite;
			s.uav[2] = a_in.wide ? Res::kSpatialWide : Res::kNone;
			s.uav[3] = a_in.debug ? Res::kDebugColor : Res::kNone;
			s.uavCount = 4;
			if (p.tel) {
				s.uav[4] = Res::kPv2Tel;
				s.uavCount = 5;
			}
			s.bucket = Bucket::kStab;
			p.passes.push_back(s);
			Pass f;
			f.shader = Shader::kFix;
			f.file = "PointDenoiseV2FixCS.hlsl";
			f.defines = FixDefines(p.fixPerf, p.ringFix);
			f.srv[0] = Res::kSpatial;
			f.srv[1] = Res::kPLSources;
			f.srv[2] = Res::kDepthMask;
			f.srv[3] = Res::kLenWrite;
			f.srv[4] = a_in.wide ? Res::kSpatialWide : Res::kNone;
			f.srv[5] = Res::kRadius;
			f.srv[6] = Res::kPLVis;  // (U1-3) the trace's raw PLVis: a pixel without an answer is no sample (RayTracing/PointNoAnswer.hlsli)
			f.srvCount = 7;
			f.uav[0] = Res::kVisWrite;
			f.uav[1] = Res::kNone;  // (S3.2 C6) was Count Filter Work's counter
			f.uav[2] = a_in.wide ? Res::kWideWrite : Res::kNone;
			f.uav[3] = a_in.debug ? Res::kDebugColor : Res::kNone;
			f.uavCount = 4;
			f.bucket = Bucket::kFix;
			p.passes.push_back(f);
		}
		return p;
	}

	/// (S3.2 SF1) What a pass whose shader did not compile turns off (spec-s32 section 2.3: the narrow variant fallbacks are kept, in the chain as
	/// in DLSS RR / Off): the main pass drops Tile Classification (the kept switch; chain only), then Precise Surface Match, then Clean Shadow
	/// History, then slots 4 - 5 (K <= 4 from then on); only when its plainest variant fails is it the chain's (or the decode's) failure, i.e.
	/// the ladder's next rung. Stab / Fix: their kept switch, then the chain. Match -> clean -> wide is the DLSS RR / Off decode's order since
	/// 50g (fxc reports only "failed", not which macro). PL_ENTRY has no session latch (none at b90edf9c6 either): its failure is the chain's.
	enum class Fallback : std::uint8_t
	{
		kMatch,      // Precise Surface Match off this session
		kClean,      // Clean Shadow History off this session
		kWide,       // slots 4 - 5 off (pointWideDenoiseFailed: 4 lights per pixel from now on)
		kWideTiles,  // Extra Lights: Skip Where Unused's tile mask off this session
		kTileClass,  // Tile Classification off this session
		kAntiLag,    // Anti-Lag off this session
		kRingFix,    // Smaller Sparkle Check off this session
		kFixPerf,    // History Fix Performance Mode off this session
		kTel,        // (R9) the G7 counters off this session (the plain variants run)
		kFail        // the chain (Penumbra v2) or the decode (DLSS RR / Off) failed: the next rung of DenoiseRoute::PointRun
	};
	[[nodiscard]] inline Fallback OnShaderFailed(const Plan& a_plan, Shader a_shader, bool a_wide)
	{
		switch (a_shader) {
		case Shader::kMain:
			if (a_plan.tel)  // (R9) the counters first: they never decide a picture
				return Fallback::kTel;
#ifndef PV2_MUTATE_SF1
			if (a_plan.tileClass)  // the kept switch first (as Stab / Fix do): PL_TILECLASS
				return Fallback::kTileClass;
			if (a_plan.match)
				return Fallback::kMatch;
			if (a_plan.clean)
				return Fallback::kClean;
			if (a_wide)
				return Fallback::kWide;
#else
			if (!a_plan.chain) {  // (mutation: the C5 - C10 behaviour, the narrow fallbacks only outside the chain)
				if (a_plan.match)
					return Fallback::kMatch;
				if (a_plan.clean)
					return Fallback::kClean;
				if (a_wide)
					return Fallback::kWide;
			}
#endif
			return Fallback::kFail;
		case Shader::kWideTiles:
		case Shader::kWideDilate:
			return a_plan.wideTiles ? Fallback::kWideTiles : Fallback::kFail;
		case Shader::kTileClass:
		case Shader::kTileClassH:
		case Shader::kTileClassV:
			return a_plan.tileClass ? Fallback::kTileClass : Fallback::kFail;
		case Shader::kStab:
			if (a_plan.tel)
				return Fallback::kTel;
			return a_plan.antiLag ? Fallback::kAntiLag : Fallback::kFail;
		case Shader::kFix:
			if (a_plan.ringFix)
				return Fallback::kRingFix;
			return a_plan.fixPerf ? Fallback::kFixPerf : Fallback::kFail;
		default:
			return Fallback::kFail;  // TapPack: the chain itself
		}
	}
	/// The same fallback on the plan's input (RayTracing sets its session latches; tools/pv2plan_test.cpp drives the replanning with this).
	inline void ApplyFallback(In& a_in, Fallback a_f)
	{
		switch (a_f) {
		case Fallback::kMatch:
			a_in.matchFailed = true;
			break;
		case Fallback::kClean:
			a_in.cleanFailed = true;
			break;
		case Fallback::kWide:
			a_in.wide = false;
			break;
		case Fallback::kWideTiles:
			a_in.wideTilesFailed = true;
			break;
		case Fallback::kTileClass:
			a_in.tileClassFailed = true;
			break;
		case Fallback::kAntiLag:
			a_in.antiLagFailed = true;
			break;
		case Fallback::kRingFix:
			a_in.ringFixFailed = true;
			break;
		case Fallback::kFixPerf:
			a_in.fixPerfFailed = true;
			break;
		case Fallback::kTel:
			a_in.telFailed = true;
			break;
		default:
			break;
		}
	}

	/// One line per pass (the golden / capture "chain" description).
	[[nodiscard]] inline std::string Describe(const Plan& a_plan)
	{
		std::string s;
		for (const auto& pass : a_plan.passes) {
			if (!s.empty())
				s += " -> ";
			s += pass.file;
			if (!pass.defines.empty())
				s += "[" + pass.defines + "]";
		}
		return s;
	}
}
