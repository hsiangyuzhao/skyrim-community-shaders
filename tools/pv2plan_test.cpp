// (S3.2 C4) Plan golden for Penumbra v2 as one chain (s32-definitions S32.4).
// Build: cl /std:c++20 /EHsc /O2 /nologo /I src\Features tools\pv2plan_test.cpp && pv2plan_test.exe [--mutate N] [--user out.txt]
// The oracle is the b90edf9c6 decision code of RayTracing::FinishPointLightsV2 (RayTracing.cpp:7491-7905), transcribed: every shader
// compile and Ensure* call succeeds; the session latches are inputs. The new side is PointV2Plan::Build (src/Features/RayTracing/PointV2Plan.h).
// (A) the subdomain (deleted switches at their fixed values, Count Filter Work either way, the deleted latches off, no capture): new must
// equal the oracle on every input (3 x 2^24). (B) outside it: every combination of the deleted switches x the deleted latches x capture x
// the modes over 4 fixed rest combinations, + random inputs: every difference must belong to an S32.2 row (counted per row).
// Mutations 1..7 (each must FAIL): StabSkip resolved off; RegSweep off; REM_LDS in RR mode; Stab and Fix swapped; COUNT still bound;
// wide tiles at K > 4; Follow Opening flag ignored.
#include "RayTracing/PointV2Plan.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <thread>

using namespace PointV2Plan;

namespace
{
	int g_mut = 0;

	// ---------------------------------------------------------------------------------------------
	// The oracle: b90edf9c6.
	// ---------------------------------------------------------------------------------------------
	struct OldIn
	{
		In k;  // the inputs the new plan also has (mode, wide, motion, debug, kept switches / latches, history ...)
		// The deleted switches (S32.2) and their b90edf9c6 values.
		bool fastPath = true, fastPlane = false, countWork = true, histScale = false, stabSkip = true, stab3x3 = false, halfWide = false, regSweep = true,
			 liteFix = false, remShared = true, extraTileSkip = true;
		// The deleted latches (+ stabVar: Skip / 3x3 / Anti-Lag together in b90edf9c6).
		bool stabFailed = false, fillFailed = false, fastFailed = false, wideMipFailed = false, statsFailed = false, stabVarFailed = false,
			 regSweepFailed = false, liteFixFailed = false, remSharedFailed = false;
		bool capture = false;
	};

	enum class Rebuild
	{
		kFull,
		kLight,
		kRing
	};

	// PointDenoiseV2Shader (RayTracing.cpp:2194-2238): the 8 plain variants (no defines = GetShader), + PL_STAB / PL_FILL (index order).
	std::string OldV2Defines(bool w, bool c, bool m, bool st, bool fi)
	{
		std::string d;
		for (const auto& [on, name] : { std::pair{ w, "PL_WIDE" }, std::pair{ c, "PL_CLEAN" }, std::pair{ m, "PL_MATCH" }, std::pair{ st, "PL_STAB" }, std::pair{ fi, "PL_FILL" } })
			if (on)
				d += (d.empty() ? "" : ",") + std::string(name);
		return d;
	}
	// PointDenoiseV2FastShader (RayTracing.cpp:2255).
	std::string OldFastDefines(bool w, bool c, bool m, bool hplane, bool count, bool tileClass, bool histScale, bool entry, bool mip)
	{
		std::string d;
		for (const auto& [on, name] : { std::pair{ w, "PL_WIDE" }, std::pair{ c, "PL_CLEAN" }, std::pair{ m, "PL_MATCH" } })
			if (on)
				d += std::string(name) + ",";
		d += "PL_STAB,PL_FILL";
		for (const auto& [on, name] : { std::pair{ hplane, "PL_HPLANE" }, std::pair{ count, "PL_COUNT" }, std::pair{ tileClass, "PL_TILECLASS" },
				 std::pair{ histScale, "PL_HISTSCALE" }, std::pair{ entry, "PL_ENTRY,PL_TILEROT" }, std::pair{ mip, "PL_WIDEMIP" } })
			if (on)
				d += "," + std::string(name);
		return d;
	}
	// PointV2FastStabShader (RayTracing.cpp:2281).
	std::string OldStabDefines(bool skip, bool s3, bool antiLag, bool reg)
	{
		std::string d = "PL_LDS";
		if (skip)
			d += ",PL_STABSKIP";
		if (s3)
			d += ",PL_STAB3X3";
		if (antiLag)
			d += ",PL_ANTILAG";
		if (reg)
			d += ",PL_STABREG";
		return d;
	}
	// PointV2FastFixShader (RayTracing.cpp:2310).
	std::string OldFixDefines(bool count, bool perf, bool reg, Rebuild rebuild)
	{
		std::string d = "PL_NOCOPY";
		if (count)
			d += ",PL_COUNT";
		if (perf)
			d += ",PL_FIXPERF";
		if (reg)
			d += ",PL_FIXREG";
		if (rebuild == Rebuild::kLight)
			d += ",PL_FIXLITE";
		else if (rebuild == Rebuild::kRing)
			d += ",PL_FIXRING";
		return d;
	}

	Plan Oracle(const OldIn& o)
	{
		const In& in = o.k;
		Plan p;
		const int a_mode = in.mode;
		bool wide = in.wide;
		const bool plDebug = in.debug;
		const bool cleanUsed = true /*PointV2CleanHistory*/ && a_mode != kModeOff && in.motion && !in.cleanFailed;
		bool clean = cleanUsed || (plDebug && in.debugMoving && a_mode != kModeOff && in.motion && !in.cleanFailed);
		bool match = true /*PointV2PreciseMatch*/ && a_mode != kModeOff && !in.matchFailed;
		const bool rr = a_mode == kModeRR;
		bool v2Stab = true /*PointV2FilteredClamp*/ && a_mode == kModeV2 && !o.stabFailed;
		bool v2Fill = true /*PointV2ShortHistoryFill*/ && a_mode == kModeV2 && !o.fillFailed;
		std::string mainDefines = OldV2Defines(wide, clean, match, v2Stab, v2Fill);
		bool fast = o.fastPath && v2Stab && v2Fill && !o.fastFailed && !o.capture;
		bool tileClass = false, histScale = false, entry = false, count = false;
		bool stabSkip = false, stab3x3 = false, fixPerf = false, antiLag = false;
		bool halfWide = false, regSweep = false, liteFix = false, ringFix = false;
		std::string stabDefines, fixDefines;
		if (fast) {
			halfWide = o.halfWide && !o.wideMipFailed;
			histScale = o.histScale;
			entry = in.entry;
			tileClass = in.tileClass && !in.tileClassFailed;
			count = o.countWork && !o.statsFailed;
			mainDefines = OldFastDefines(wide, clean, match, o.fastPlane, count, tileClass, histScale, entry, halfWide);
			stabSkip = o.stabSkip && !o.stabVarFailed;
			stab3x3 = o.stab3x3 && !o.stabVarFailed;
			antiLag = in.antiLag && !o.stabVarFailed;
			fixPerf = in.fixPerf && !in.fixPerfFailed;
			regSweep = o.regSweep && !o.regSweepFailed;
			if (regSweep) {
				stabDefines = OldStabDefines(stabSkip, stab3x3, antiLag, true);
				fixDefines = OldFixDefines(count, fixPerf, true, Rebuild::kFull);
			} else {
				stabDefines = OldStabDefines(stabSkip, stab3x3, antiLag, false);
				fixDefines = OldFixDefines(count, fixPerf, false, Rebuild::kFull);
			}
			liteFix = o.liteFix && !o.liteFixFailed;
			if (liteFix)
				fixDefines = OldFixDefines(count, fixPerf, regSweep, Rebuild::kLight);
			ringFix = !liteFix && in.ringFix && !in.ringFixFailed;
			if (ringFix)
				fixDefines = OldFixDefines(count, fixPerf, regSweep, Rebuild::kRing);
		}
		const bool history = in.history;
		const bool wideHistory = wide && in.wideHistoryValid && history;
		const bool lenHistory = history && in.lenValid;
		std::uint32_t flags = 0;
		if (in.followOpening && in.beamOpening)
			flags |= kFlagFollowOpening;
		const bool wideTiles = wide && in.k4 && o.extraTileSkip && !in.wideTilesFailed && in.wideSRV;
		if (wideTiles)
			flags |= kFlagWideTiles;
		p.switchFlags = flags;
		if (wideTiles) {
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
		if (fast) {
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
			if (halfWide) {
				Pass w;
				w.shader = Shader::kWideMip;
				w.file = "PointWideMipCS.hlsl";
				w.srv[0] = Res::kTapPacked;
				w.srv[1] = Res::kDepthMask;
				w.srvCount = 2;
				w.uav[0] = Res::kWideMip;
				w.uavCount = 1;
				w.dims = Dims::kHalf8;
				p.passes.push_back(w);
			}
			if (tileClass) {
				Pass c;
				c.shader = Shader::kTileClass;
				c.file = "PointTileClassCS.hlsl";
				c.srv[0] = Res::kTapPacked;
				c.srv[1] = wide ? Res::kPLWide : Res::kNone;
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
			m.file = fast ? "PointDenoiseV2FastCS.hlsl" : "PointDenoiseV2CS.hlsl";
			m.defines = mainDefines;
			m.srv = { Res::kPLVis, Res::kPLSources, Res::kDepthMask, Res::kVisRead, Res::kIdxRead, Res::kDistRead, in.motion ? Res::kMotion : Res::kNone,
				wide ? Res::kPLWide : Res::kNone, wideHistory ? Res::kWideRead : Res::kNone, lenHistory ? Res::kLenRead : Res::kNone,
				wideTiles ? Res::kWideTileNear : Res::kNone, fast ? Res::kTapPacked : Res::kNone, fast ? Res::kUnormRamp : Res::kNone,
				tileClass ? Res::kTileClass0 : Res::kNone, halfWide ? Res::kWideMip : Res::kNone };
			m.srvCount = static_cast<std::uint8_t>(halfWide ? 15u : (tileClass ? 14u : (fast ? 13u : 11u)));
			std::array<Res, 11> uavs = { Res::kVisWrite, Res::kIdxWrite, Res::kDistWrite, plDebug ? Res::kDebugColor : Res::kNone, wide ? Res::kWideWrite : Res::kNone,
				Res::kLenWrite, rr ? Res::kRaw : Res::kNone, rr && wide ? Res::kRawWide : Res::kNone, clean ? Res::kCleanCounter : Res::kNone, Res::kNone, Res::kNone };
			const std::uint8_t uavCount = clean ? 9u : 8u;
			std::array<Res, 12> passUavs{};
			std::copy_n(uavs.begin(), 11, passUavs.begin());
			std::uint8_t passUavCount = uavCount;
			if (v2Stab) {
				if (!fast) {
					passUavs[0] = Res::kSpatial;
					passUavs[4] = wide ? Res::kSpatialWide : Res::kNone;
				}
				passUavs[9] = Res::kHist;
				passUavCount = 10u;
			}
			if (v2Fill) {
				passUavs[10] = Res::kRadius;
				passUavCount = 11u;
			}
			if (count) {
				passUavs[11] = Res::kStats;
				passUavCount = 12u;
			}
			m.uav = passUavs;
			m.uavCount = passUavCount;
			m.setCB = true;
			p.passes.push_back(m);
		}
		if (v2Stab) {
			Pass s;
			s.shader = Shader::kStab;
			s.file = "PointDenoiseV2StabCS.hlsl";
			s.defines = fast ? stabDefines : std::string();
			s.srv = { fast ? Res::kVisWrite : Res::kSpatial, Res::kPLSources, Res::kDepthMask, Res::kHist,
				wide ? (fast ? Res::kWideWrite : Res::kSpatialWide) : Res::kNone, wide ? Res::kPLWide : Res::kNone, wideTiles ? Res::kWideTileNear : Res::kNone };
			s.srvCount = 7;
			s.uav = { fast ? Res::kSpatial : Res::kVisWrite, Res::kLenWrite, wide ? (fast ? Res::kSpatialWide : Res::kWideWrite) : Res::kNone,
				plDebug ? Res::kDebugColor : Res::kNone };
			s.uavCount = 4;
			s.bucket = Bucket::kStab;
			p.passes.push_back(s);
		}
		if (v2Fill) {
			if (!fast) {
				Pass c;
				c.shader = Shader::kCopy;
				c.srv[0] = Res::kVisWrite;
				c.uav[0] = Res::kSpatial;
				c.dims = Dims::kCopy;
				c.bucket = Bucket::kFix;
				p.passes.push_back(c);
				if (wide) {
					c.srv[0] = Res::kWideWrite;
					c.uav[0] = Res::kSpatialWide;
					p.passes.push_back(c);
				}
			}
			Pass f;
			f.shader = Shader::kFix;
			f.file = "PointDenoiseV2FixCS.hlsl";
			f.defines = fast ? fixDefines : std::string();
			f.srv = { Res::kSpatial, Res::kPLSources, Res::kDepthMask, Res::kLenWrite, wide ? Res::kSpatialWide : Res::kNone, Res::kRadius };
			f.srvCount = 6;
			f.uav = { Res::kVisWrite, count ? Res::kStats : Res::kNone, wide ? Res::kWideWrite : Res::kNone, plDebug ? Res::kDebugColor : Res::kNone };
			f.uavCount = 4;
			f.bucket = Bucket::kFix;
			p.passes.push_back(f);
		}
		// DenoisePointRemainder (RayTracing.cpp:6350): REM_LDS on Fast Path frames in v2 mode with the switch.
		p.remLds = fast && a_mode == kModeV2 && o.remShared && !o.remSharedFailed;
		p.clean = clean;
		p.cleanUsed = cleanUsed;
		p.match = match;
		p.chain = fast;
		p.tileClass = tileClass;
		p.entry = entry;
		p.antiLag = antiLag;
		p.fixPerf = fixPerf;
		p.ringFix = ringFix;
		p.count = count;
		p.wideTiles = wideTiles;
		p.wideHistory = wideHistory;
		p.lenHistory = lenHistory;
		return p;
	}

	// ---------------------------------------------------------------------------------------------
	// Normalisation and comparison.
	// ---------------------------------------------------------------------------------------------
	/// The macro set the shader is compiled under: the define string's tokens, + (when the plan has resolved them) the macros baked into
	/// that file; PL_COUNT removed (the Count Filter Work twin, S32.6 / S32.7). Sorted.
	std::string EffectiveMacros(const Pass& a_pass, bool a_new)
	{
		std::set<std::string> s;
		std::stringstream ss(a_pass.defines);
		for (std::string t; std::getline(ss, t, ',');)
			if (!t.empty())
				s.insert(t);
		if (a_new && kMacrosResolved) {
			if (a_pass.file == "PointDenoiseV2FastCS.hlsl")
				s.insert({ "PL_STAB", "PL_FILL" });
			else if (a_pass.file == "PointDenoiseV2StabCS.hlsl")
				s.insert({ "PL_LDS", "PL_STABSKIP", "PL_STABREG" });
			else if (a_pass.file == "PointDenoiseV2FixCS.hlsl")
				s.insert({ "PL_NOCOPY", "PL_FIXREG" });
		}
		s.erase("PL_COUNT");
		std::string out;
		for (const auto& t : s)
			out += (out.empty() ? "" : ",") + t;
		return out;
	}
	void NormaliseCount(Plan& a_p)
	{
		for (auto& pass : a_p.passes) {
			for (auto& r : pass.uav)
				if (r == Res::kStats)
					r = Res::kNone;
			if (pass.shader == Shader::kMain && pass.uavCount == 12)
				pass.uavCount = 11;
		}
		a_p.count = false;
	}

	/// (U1-3, contract "character RT shadow" U1-3) The no-answer fill's bindings, added to every plan after the oracle (PointV2Plan.h): the main
	/// pass's u11 counter (kNaCounter), the trace's raw PLVis at the Stab pass's t8 and the Fix pass's t6 (RayTracing/PointNoAnswer.hlsli).
	/// Normalised away on the new side; returns false when a plan lacks one of them (the fill must run on every chain).
	bool NormaliseNoAnswer(Plan& a_p)
	{
		bool ok = true;
		for (auto& pass : a_p.passes) {
			if (pass.shader == Shader::kMain) {
				ok = ok && pass.uavCount == 12 && pass.uav[11] == Res::kNaCounter;
				if (pass.uav[11] == Res::kNaCounter) {
					pass.uav[11] = Res::kNone;
					pass.uavCount = pass.uav[10] == Res::kRadius ? 11 : (pass.uav[8] == Res::kCleanCounter ? 9 : 8);  // the count before (U1-3)
				}
			} else if (pass.shader == Shader::kStab) {
				ok = ok && pass.srvCount == 9 && pass.srv[8] == Res::kPLVis;
				if (pass.srv[8] == Res::kPLVis) {
					pass.srv[8] = Res::kNone;
					pass.srvCount = pass.srv[7] == Res::kRadius ? 8 : 7;
				}
			} else if (pass.shader == Shader::kFix) {
				ok = ok && pass.srvCount == 7 && pass.srv[6] == Res::kPLVis;
				if (pass.srv[6] == Res::kPLVis) {
					pass.srv[6] = Res::kNone;
					pass.srvCount = 6;
				}
			}
		}
		return ok;
	}

	std::string Diff(const Plan& a_old, const Plan& a_new)
	{
		Plan o = a_old, n = a_new;
		const bool noAnswerBound = NormaliseNoAnswer(n);
		NormaliseCount(o);
		NormaliseCount(n);
		auto flag = [](const char* a_name, bool a_a, bool a_b) { return a_a != a_b ? std::string(a_name) + " " : std::string(); };
		std::string d = flag("chain", o.chain, n.chain) + flag("clean", o.clean, n.clean) + flag("cleanUsed", o.cleanUsed, n.cleanUsed) +
		                flag("match", o.match, n.match) + flag("tileClass", o.tileClass, n.tileClass) + flag("entry", o.entry, n.entry) +
		                flag("antiLag", o.antiLag, n.antiLag) + flag("fixPerf", o.fixPerf, n.fixPerf) + flag("ringFix", o.ringFix, n.ringFix) +
		                flag("wideTiles", o.wideTiles, n.wideTiles) + flag("wideHistory", o.wideHistory, n.wideHistory) +
		                flag("lenHistory", o.lenHistory, n.lenHistory) + flag("remLds", o.remLds, n.remLds);
		if (o.switchFlags != n.switchFlags)
			d += "switchFlags ";
		if (!noAnswerBound)
			d += "noAnswerBindings ";  // (U1-3)
		if (o.passes.size() != n.passes.size())
			return d + "passCount";
		for (std::size_t i = 0; i < o.passes.size(); ++i) {
			const Pass &a = o.passes[i], &b = n.passes[i];
			if (a.shader != b.shader || a.file != b.file)
				d += "pass" + std::to_string(i) + ".shader ";
			if (EffectiveMacros(a, false) != EffectiveMacros(b, true))
				d += "pass" + std::to_string(i) + ".macros ";
			if (a.srv != b.srv || a.srvCount != b.srvCount)
				d += "pass" + std::to_string(i) + ".srv ";
			if (a.uav != b.uav || a.uavCount != b.uavCount)
				d += "pass" + std::to_string(i) + ".uav ";
			if (a.dims != b.dims || a.bucket != b.bucket || a.setCB != b.setCB)
				d += "pass" + std::to_string(i) + ".dispatch ";
		}
		return d;
	}

	/// Absolute rule (C6): without Count Filter Work no pass binds the counter or defines PL_COUNT.
	bool CountLeak(const Plan& a_p, bool a_count)
	{
		if (a_count)
			return false;
		for (const auto& pass : a_p.passes) {
			if (pass.defines.find("PL_COUNT") != std::string::npos)
				return true;
			for (auto r : pass.uav)
				if (r == Res::kStats)
					return true;
		}
		return false;
	}

	Plan NewPlan(const In& a_in)
	{
		Plan p = Build(a_in);
		switch (g_mut) {
		case 1:
		case 2:
			for (auto& pass : p.passes)
				if (pass.shader == Shader::kStab) {
					// The plan's view of the shader: a fixed-on macro missing (resolved off). Expressed on the effective set.
					std::string drop = g_mut == 1 ? "PL_STABSKIP" : "PL_STABREG";
					if constexpr (kMacrosResolved)
						pass.file = pass.file + "#without-" + drop;  // the baked-in macro gone: a different shader
					else {
						const auto at = pass.defines.find(drop);
						if (at != std::string::npos)
							pass.defines.erase(at, drop.size());
					}
				}
			break;
		case 3:
			if (a_in.mode == kModeRR)
				p.remLds = true;
			break;
		case 4:
			for (std::size_t i = 0; i + 1 < p.passes.size(); ++i)
				if (p.passes[i].shader == Shader::kStab && p.passes[i + 1].shader == Shader::kFix)
					std::swap(p.passes[i], p.passes[i + 1]);
			break;
		case 5:
			for (auto& pass : p.passes)
				if (pass.shader == Shader::kFix)
					pass.uav[1] = Res::kStats;
			break;
		case 6:
			if (a_in.wide && !a_in.k4 && !a_in.wideTilesFailed && a_in.wideSRV)
				p.switchFlags |= kFlagWideTiles;
			break;
		case 7:
			p.switchFlags &= ~kFlagFollowOpening;
			break;
		default:
			break;
		}
		return p;
	}

	In Rest(std::uint32_t a_bits, int a_mode)
	{
		In k;
		k.mode = a_mode;
		int b = 0;
		auto next = [&]() { return ((a_bits >> b++) & 1u) != 0u; };
		k.wide = next();
		k.motion = next();
		k.debug = next();
		k.debugMoving = next();
		k.k4 = next();
		k.wideSRV = next();
		k.beamOpening = next();
		k.history = next();
		k.wideHistoryValid = next();
		k.lenValid = next();
		// kept switches + latches
		k.tileClass = next();
		k.entry = next();
		k.antiLag = next();
		k.fixPerf = next();
		k.ringFix = next();
		k.followOpening = next();
		k.cleanFailed = next();
		k.matchFailed = next();
		k.tileClassFailed = next();
		k.fixPerfFailed = next();
		k.ringFixFailed = next();
		k.wideTilesFailed = next();
		return k;
	}
	constexpr int kRestBits = 22;

	// The new side's inputs from the oracle's (the plugin's In builder): antiLagFailed = the stabVar latch (S32.2 row 4). (C6: no Count
	// Filter Work: the oracle's PL_COUNT / counter are normalised away, S32.4 rule 2.)
	In ToNew(const OldIn& o)
	{
		In k = o.k;
		k.antiLagFailed = o.stabVarFailed;
		return k;
	}

	std::string Dump(const Plan& a_p)
	{
		static const char* kRes[] = { "-", "PLVis", "PLSources", "DepthMask", "Motion", "PLWide", "VisRead", "IdxRead", "DistRead", "WideRead", "LenRead",
			"VisWrite", "IdxWrite", "DistWrite", "WideWrite", "LenWrite", "DebugColor", "Raw", "RawWide", "CleanCounter", "WideTileRaw", "WideTileNear",
			"TapPacked", "UnormRamp", "TileClass0", "TileClass1", "Spatial", "SpatialWide", "Hist", "Radius", "Stats", "WideMip" };
		static const char* kBucket[] = { "Denoise", "Stab", "Fix" };
		static const char* kDims[] = { "full/8", "tiles", "tiles/8", "tiles/4 x", "half/8", "copy" };
		std::string s = "chain: " + Describe(a_p) + "\n";
		s += std::string("flags:") + (a_p.switchFlags & kFlagWideTiles ? " kV2WideTiles" : "") + (a_p.switchFlags & kFlagFollowOpening ? " kV2FollowOpening" : "") +
		     "; remainder REM_LDS " + (a_p.remLds ? "on" : "off") + "\n";
		for (const auto& pass : a_p.passes) {
			s += "  " + pass.file + " [" + pass.defines + "] " + kDims[static_cast<int>(pass.dims)] + ", bucket " + kBucket[static_cast<int>(pass.bucket)] +
			     (pass.setCB ? ", b0/b1" : "") + "\n    t:";
			for (int i = 0; i < pass.srvCount; ++i)
				s += " " + std::to_string(i) + "=" + kRes[static_cast<int>(pass.srv[i])];
			s += "\n    u:";
			for (int i = 0; i < pass.uavCount; ++i)
				s += " " + std::to_string(i) + "=" + kRes[static_cast<int>(pass.uav[i])];
			s += "\n";
		}
		return s;
	}
}

int main(int argc, char** argv)
{
	std::string userOut;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::string(argv[i]) == "--mutate")
			g_mut = std::atoi(argv[i + 1]);
		if (std::string(argv[i]) == "--user")
			userOut = argv[i + 1];
	}
	if (g_mut)
		std::printf("MUTATION m%d\n", g_mut);
	std::printf("PointV2Plan golden (S32.4): kMacrosResolved %s\n", kMacrosResolved ? "true" : "false");
	int failures = 0;

	// (A) the subdomain, exhaustive: 3 modes x 2^22 rest x Count Filter Work x its latch.
	{
		std::atomic<std::uint64_t> checked{ 0 }, bad{ 0 };
		std::atomic<int> printed{ 0 };
		const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
		std::vector<std::thread> pool;
		const std::uint32_t total = 3u << (kRestBits + 2);
		for (unsigned t = 0; t < threads; ++t)
			pool.emplace_back([&, t]() {
				for (std::uint32_t i = t; i < total; i += threads) {
					static constexpr int kModes[3] = { kModeOff, kModeV2, kModeRR };
					OldIn o;
					o.k = Rest(i & ((1u << kRestBits) - 1u), kModes[i >> (kRestBits + 2)]);
					o.countWork = ((i >> kRestBits) & 1u) != 0u;
					o.statsFailed = ((i >> (kRestBits + 1)) & 1u) != 0u;
					const In n = ToNew(o);
					const Plan a = Oracle(o), b = NewPlan(n);
					std::string d = Diff(a, b);
					if (CountLeak(b, false))
						d += "countLeak ";
					checked.fetch_add(1, std::memory_order_relaxed);
					if (!d.empty()) {
						bad.fetch_add(1, std::memory_order_relaxed);
						if (printed.fetch_add(1) < 8)
							std::printf("  FAIL (A) input %u mode %d: %s\n", i, n.mode, d.c_str());
					}
				}
			});
		for (auto& th : pool)
			th.join();
		std::printf("  (A) subdomain: %llu inputs, %llu differing\n", static_cast<unsigned long long>(checked.load()), static_cast<unsigned long long>(bad.load()));
		failures += bad.load() ? 1 : 0;
	}

	// (B) outside the subdomain: every difference must come from an S32.2 row.
	{
		// The rows (an input may sit in several).
		static const char* kRows[] = { "deleted switch not at its fixed value", "deleted latch set (failure path)", "capture (records the chain now)",
			"Anti-Lag latch = the old Skip / 3x3 / Anti-Lag latch" };
		std::uint64_t perRow[4]{}, inputs = 0, differing = 0, unexplained = 0;
		auto classify = [&](const OldIn& o) {
			const In n = ToNew(o);
			const Plan a = Oracle(o), b = NewPlan(n);
			++inputs;
			std::string d = Diff(a, b);
			if (CountLeak(b, false))
				d += "countLeak ";
			if (d.empty())
				return;
			++differing;
			const bool sw = !o.fastPath || o.fastPlane || o.histScale || !o.stabSkip || o.stab3x3 || o.halfWide || !o.regSweep || o.liteFix || !o.remShared ||
			                !o.extraTileSkip;
			const bool latch = o.stabFailed || o.fillFailed || o.fastFailed || o.wideMipFailed || o.regSweepFailed || o.liteFixFailed || o.remSharedFailed;
			const bool rows[4] = { sw, latch, o.capture, o.stabVarFailed };
			bool any = false;
			for (int r = 0; r < 4; ++r)
				if (rows[r]) {
					++perRow[r];
					any = true;
				}
			if (!any) {
				if (++unexplained <= 8)
					std::printf("  FAIL (B) unexplained difference, mode %d: %s\n", o.k.mode, d.c_str());
			}
		};
		static constexpr std::uint32_t kRestSamples[4] = { 0x0u, 0x3FFFFFu & 0x0FF7Fu, 0x0F0B3u, 0x3FFFFFu };
		static constexpr int kModes[3] = { kModeOff, kModeV2, kModeRR };
		for (int mi = 0; mi < 3; ++mi)
			for (std::uint32_t rs : kRestSamples)
				for (std::uint32_t bits = 0; bits < (1u << 21); ++bits) {
					OldIn o;
					o.k = Rest(rs, kModes[mi]);
					int b = 0;
					auto next = [&]() { return ((bits >> b++) & 1u) != 0u; };
					o.fastPath = !next();
					o.fastPlane = next();
					o.histScale = next();
					o.stabSkip = !next();
					o.stab3x3 = next();
					o.halfWide = next();
					o.regSweep = !next();
					o.liteFix = next();
					o.remShared = !next();
					o.extraTileSkip = !next();
					o.stabFailed = next();
					o.fillFailed = next();
					o.fastFailed = next();
					o.wideMipFailed = next();
					o.regSweepFailed = next();
					o.liteFixFailed = next();
					o.remSharedFailed = next();
					o.stabVarFailed = next();
					o.capture = next();
					o.countWork = next();
					o.statsFailed = next();
					classify(o);
				}
		std::uint64_t rng = 0x243F6A8885A308D3ull;
		auto rnd = [&]() {
			rng ^= rng << 13;
			rng ^= rng >> 7;
			rng ^= rng << 17;
			return rng;
		};
		for (int r = 0; r < 2000000; ++r) {
			const std::uint64_t x = rnd(), y = rnd();
			OldIn o;
			o.k = Rest(static_cast<std::uint32_t>(x) & ((1u << kRestBits) - 1u), kModes[(x >> 40) % 3]);
			int b = 0;
			auto next = [&]() { return ((y >> b++) & 1u) != 0u; };
			o.fastPath = next();
			o.fastPlane = next();
			o.histScale = next();
			o.stabSkip = next();
			o.stab3x3 = next();
			o.halfWide = next();
			o.regSweep = next();
			o.liteFix = next();
			o.remShared = next();
			o.extraTileSkip = next();
			o.stabFailed = next();
			o.fillFailed = next();
			o.fastFailed = next();
			o.wideMipFailed = next();
			o.regSweepFailed = next();
			o.liteFixFailed = next();
			o.remSharedFailed = next();
			o.stabVarFailed = next();
			o.capture = next();
			o.countWork = next();
			o.statsFailed = next();
			classify(o);
		}
		std::printf("  (B) outside: %llu inputs, %llu differing; unexplained %llu\n", static_cast<unsigned long long>(inputs),
			static_cast<unsigned long long>(differing), static_cast<unsigned long long>(unexplained));
		for (int r = 0; r < 4; ++r)
			std::printf("      row \"%s\": %llu\n", kRows[r], static_cast<unsigned long long>(perRow[r]));
		failures += unexplained ? 1 : 0;
	}

	// (C) (S3.2 SF1) The narrow fallbacks on a shader-compile failure (spec-s32 section 2.3), the chain included: a simulated compiler that
	// refuses the variants matching up to 3 rules; FinishPointLightsV2's replanning loop driven by OnShaderFailed / ApplyFallback.
	// Invariant: the denoiser fails (the ladder's next rung) exactly when its plainest plan (every optional part off) does not compile;
	// otherwise it keeps its mode with a plan that compiles. The replanning always ends (16 attempts). Build with /DPV2_MUTATE_SF1 (the C5 -
	// C10 behaviour: no narrow fallback inside the chain): must FAIL.
	{
		struct Rule
		{
			const char* file;
			const char* macro;  // "" = every variant of the file
		};
		static const Rule kRules[] = { { "PointDenoiseV2FastCS.hlsl", "PL_WIDE" }, { "PointDenoiseV2FastCS.hlsl", "PL_MATCH" },
			{ "PointDenoiseV2FastCS.hlsl", "PL_CLEAN" }, { "PointDenoiseV2FastCS.hlsl", "PL_TILECLASS" }, { "PointDenoiseV2FastCS.hlsl", "" },
			{ "PointDenoiseV2CS.hlsl", "PL_WIDE" }, { "PointDenoiseV2CS.hlsl", "PL_MATCH" }, { "PointDenoiseV2CS.hlsl", "PL_CLEAN" },
			{ "PointDenoiseV2CS.hlsl", "" }, { "PointDenoiseV2StabCS.hlsl", "PL_ANTILAG" }, { "PointDenoiseV2StabCS.hlsl", "" },
			{ "PointDenoiseV2FixCS.hlsl", "PL_FIXRING" }, { "PointDenoiseV2FixCS.hlsl", "PL_FIXPERF" }, { "PointDenoiseV2FixCS.hlsl", "" },
			{ "PointTapPackCS.hlsl", "" }, { "PointTileClassCS.hlsl", "" }, { "PointWideTilesCS.hlsl", "" } };
		constexpr int kRuleCount = static_cast<int>(sizeof(kRules) / sizeof(kRules[0]));
		auto hasToken = [](const std::string& a_list, const char* a_macro) {
			std::stringstream ss(a_list);
			std::string t;
			while (std::getline(ss, t, ','))
				if (t == a_macro)
					return true;
			return false;
		};
		auto compiles = [&](const Pass& a_pass, const std::vector<int>& a_rules) {
			for (int r : a_rules)
				if (a_pass.file == kRules[r].file && (!*kRules[r].macro || hasToken(a_pass.defines, kRules[r].macro)))
					return false;
			return true;
		};
		auto planCompiles = [&](const Plan& a_p, const std::vector<int>& a_rules) {
			for (const auto& pass : a_p.passes)
				if (!compiles(pass, a_rules))
					return false;
			return true;
		};
		struct Outcome
		{
			bool ok = false, exhausted = false;
			Plan plan;
		};
		auto simulate = [&](In a_in, const std::vector<int>& a_rules) {
			Outcome o;
			for (int attempt = 0; attempt < 16; ++attempt) {
				o.plan = Build(a_in);
				bool replan = false;
				for (const auto& pass : o.plan.passes) {
					if (compiles(pass, a_rules))
						continue;
					const Fallback f = OnShaderFailed(o.plan, pass.shader, a_in.wide);
					if (f == Fallback::kFail)
						return o;  // the chain / decode failed
					ApplyFallback(a_in, f);
					replan = true;
					break;
				}
				if (!replan) {
					o.ok = true;
					return o;
				}
			}
			o.exhausted = true;
			return o;
		};
		std::uint64_t sims = 0, bad = 0, kept = 0, failed = 0, narrowed = 0;
		int printed = 0;
		std::vector<std::vector<int>> sets{ {} };
		for (int a = 0; a < kRuleCount; ++a) {
			sets.push_back({ a });
			for (int b = a + 1; b < kRuleCount; ++b) {
				sets.push_back({ a, b });
				for (int c = b + 1; c < kRuleCount; ++c)
					sets.push_back({ a, b, c });
			}
		}
		static constexpr int kModes[3] = { kModeOff, kModeV2, kModeRR };
		for (int mi = 0; mi < 3; ++mi)
			for (std::uint32_t bits = 0; bits < (1u << 9); ++bits)
				for (const auto& rules : sets) {
					In in;
					in.mode = kModes[mi];
					in.wide = (bits & 1u) != 0u;
					in.motion = (bits & 2u) != 0u;
					in.k4 = (bits & 4u) != 0u;
					in.wideSRV = (bits & 8u) != 0u;
					in.tileClass = (bits & 16u) != 0u;
					in.antiLag = (bits & 32u) != 0u;
					in.fixPerf = (bits & 64u) != 0u;
					in.ringFix = (bits & 128u) != 0u;
					in.entry = (bits & 256u) != 0u;
					in.history = in.wideHistoryValid = in.lenValid = true;
					In plain = in;
					plain.matchFailed = plain.cleanFailed = plain.wideTilesFailed = plain.tileClassFailed = true;
					plain.antiLagFailed = plain.fixPerfFailed = plain.ringFixFailed = true;
					plain.wide = false;
					const bool plainOk = planCompiles(Build(plain), rules);
					const Outcome o = simulate(in, rules);
					++sims;
					std::string why;
					if (o.exhausted)
						why = "replanning did not end";
					else if (o.ok != plainOk)
						why = o.ok ? "ran although its plainest plan does not compile" : "failed although its plainest plan compiles";
					else if (o.ok && (o.plan.chain != (in.mode == kModeV2) || !planCompiles(o.plan, rules)))
						why = "changed mode or kept a failing pass";
					if (!why.empty()) {
						++bad;
						if (printed++ < 8) {
							std::string r;
							for (int x : rules)
								r += std::string(" ") + kRules[x].file + ":" + kRules[x].macro;
							std::printf("  FAIL (C) mode %d bits 0x%03X rules%s: %s\n", in.mode, bits, r.c_str(), why.c_str());
						}
					}
					if (o.ok)
						++kept, narrowed += rules.empty() ? 0u : 1u;
					else
						++failed;
				}
		// The spec's own examples (Penumbra v2 with every part on, slots 4 - 5 in use).
		In u;
		u.mode = kModeV2;
		u.wide = u.motion = u.k4 = u.wideSRV = true;
		u.history = u.wideHistoryValid = u.lenValid = true;
		struct Example
		{
			const char* name;
			std::vector<int> rules;
			bool ok;
			bool (*check)(const Plan&);
		};
		const Example kExamples[] = {
			{ "wide variant fails -> Penumbra v2 with K <= 4", { 0 }, true,
				[](const Plan& p) { return p.chain && p.passes.size() > 2 && p.passes[0].file != "PointWideTilesCS.hlsl" && !p.wideTiles; } },
			{ "match variant fails -> Penumbra v2 without Precise Surface Match", { 1 }, true, [](const Plan& p) { return p.chain && !p.match && p.clean; } },
			{ "clean variant fails -> Penumbra v2 without Clean Shadow History", { 2 }, true, [](const Plan& p) { return p.chain && !p.clean; } },
			{ "every PointDenoiseV2FastCS variant fails -> the ladder", { 4 }, false, nullptr },
			{ "PointTapPackCS fails -> the ladder", { 14 }, false, nullptr },
		};
		int exampleBad = 0;
		for (const auto& e : kExamples) {
			const Outcome o = simulate(u, e.rules);
			const bool good = o.ok == e.ok && (!e.ok || e.check(o.plan));
			std::printf("  (C) example \"%s\": %s%s\n", e.name, good ? "ok" : "WRONG", o.ok ? (" (" + Describe(o.plan) + ")").c_str() : "");
			exampleBad += good ? 0 : 1;
		}
		std::printf("  (C) fallbacks: %llu simulations (%zu rule sets), %llu kept their mode (%llu of them with refusal rules), %llu took the ladder; "
					"%llu wrong, %d examples wrong\n",
			static_cast<unsigned long long>(sims), sets.size(), static_cast<unsigned long long>(kept), static_cast<unsigned long long>(narrowed),
			static_cast<unsigned long long>(failed), static_cast<unsigned long long>(bad), exampleBad);
		failures += (bad || exampleBad) ? 1 : 0;
	}

	// (D) (S3.2 N5) The plan cache key: RayTracing reuses a built plan (and its shaders) for an equal PointV2Plan::Key, so every field of In
	// must change the key (else two inputs with different plans would share one). 1,000,000 random inputs x every field and the 3 modes.
	// Build with /DPV2_MUTATE_N5 (lenValid left out of the key): must FAIL.
	{
		static constexpr bool In::* kFields[] = { &In::wide, &In::motion, &In::debug, &In::debugMoving, &In::cleanFailed, &In::matchFailed, &In::k4,
			&In::wideSRV, &In::wideTilesFailed, &In::tileClass, &In::tileClassFailed, &In::entry, &In::antiLag, &In::antiLagFailed, &In::fixPerf,
			&In::fixPerfFailed, &In::ringFix, &In::ringFixFailed, &In::followOpening, &In::beamOpening, &In::history, &In::wideHistoryValid, &In::lenValid, &In::tel, &In::telFailed };  // (R9) tel, telFailed
		static_assert(sizeof(kFields) / sizeof(kFields[0]) == 25 && sizeof(In) == 32,  // mode (int) + 25 bools, padded to 4: pinned (R9 review 7)
			"In gained or lost a field: add it to Key and to this list, then update the two numbers");
		static constexpr int kModes[3] = { kModeOff, kModeV2, kModeRR };
		std::uint64_t rng = 0x9E3779B97F4A7C15ull, checks = 0, same = 0;
		for (int r = 0; r < 1000000; ++r) {
			rng ^= rng << 13;
			rng ^= rng >> 7;
			rng ^= rng << 17;
			In a;
			a.mode = kModes[rng % 3];
			for (std::size_t f = 0; f < std::size(kFields); ++f)
				a.*kFields[f] = ((rng >> (f + 8)) & 1u) != 0u;
			const std::uint64_t k = Key(a);
			for (std::size_t f = 0; f < std::size(kFields); ++f) {
				In b = a;
				b.*kFields[f] = !(b.*kFields[f]);
				++checks;
				same += Key(b) == k;
			}
			for (int m : kModes) {
				In b = a;
				b.mode = m;
				++checks;
				same += m != a.mode && Key(b) == k;
			}
		}
		std::printf("  (D) plan cache key: %llu field changes, %llu left the key unchanged\n", static_cast<unsigned long long>(checks),
			static_cast<unsigned long long>(same));
		failures += same ? 1 : 0;
	}

	// The user's plan (S32.1): readable, for the record (refout\s32\pv2plan-user.txt).
	{
		std::string s;
		for (const bool wide : { false, true }) {
			OldIn o;
			o.k.mode = kModeV2;
			o.k.wide = wide;
			o.k.motion = true;
			o.k.k4 = true;
			o.k.history = o.k.wideHistoryValid = o.k.lenValid = true;
			const In n = ToNew(o);
			s += std::string("== user settings, ") + (wide ? "slots 4-5 in use (K <= 4)" : "K <= 4, no slots 4-5") + " ==\n";
			s += "-- b90edf9c6 (oracle) --\n" + Dump(Oracle(o));
			s += "-- S3.2 (PointV2Plan) --\n" + Dump(NewPlan(n));
			const std::string d = Diff(Oracle(o), NewPlan(n));
			s += "difference after the S32.4 normalisation: " + (d.empty() ? std::string("none") : d) + "\n\n";
		}
		if (!userOut.empty())
			std::ofstream(userOut) << s;
		else
			std::printf("%s", s.c_str());
	}

	std::printf(failures ? "\nFAIL\n" : "\nPASS\n");
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
