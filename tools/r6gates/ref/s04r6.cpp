// screfrender S0.4 round 6 (tools\screfrender\s04-definitions.md "Round 6"; spec-s04 §14): round 5's expectations and blind exam with the round-6
// definitions (own-body TMin, record words 3 / 4, the D6 partial-shadow line, receiver filters), the three-stage case judgement (qualification,
// label exam, oracle substitution), the shifted-reference decoy, and s06total (D8 on the statistics). Same build-time provenance guard.
#include "common.h"
#include "render.h"
#include "s04common.h"
#include "gitinfo.h"

#include "Features/RayTracing/DecidingFamily.h"

using namespace ref;
using namespace s04;

namespace
{
	// ---------------------------------------------------------------------------------------------------------------------------- prereg
	std::string RunCapture(const std::string& a_cmd, int& o_rc)
	{
		std::string out;
		FILE* p = _popen(a_cmd.c_str(), "r");
		if (!p) {
			o_rc = -1;
			return out;
		}
		char buf[512];
		while (std::fgets(buf, sizeof(buf), p))
			out += buf;
		o_rc = _pclose(p);
		while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
			out.pop_back();
		return out;
	}
	struct Prereg
	{
		bool ok = false;
		std::string definitionsCommit, buildHead, error;
	};
	/// R5.6: the binary's own build commit and dirty flag (gitinfo.h, written by build.bat), compared with the definitions at HEAD.
	Prereg CheckDefinitions()
	{
		Prereg r;
		std::string repo = "D:/community-shader-development/tools/screfrender";
		r.buildHead = SCREF_GIT_HEAD;
		if (SCREF_GIT_DIRTY) {
			r.error = "this binary was built from a dirty tree (" + r.buildHead + "): commit, rebuild, then run";
			return r;
		}
		int rc = 0;
		RunCapture("git -C \"" + repo + "\" diff --quiet " + r.buildHead + " HEAD -- s04-definitions.md", rc);
		if (rc != 0) {
			r.error = "s04-definitions.md at the binary's build commit " + r.buildHead + " differs from HEAD";
			return r;
		}
		RunCapture("git -C \"" + repo + "\" diff --quiet HEAD -- s04-definitions.md", rc);
		if (rc != 0) {
			r.error = "s04-definitions.md has uncommitted changes";
			return r;
		}
		r.definitionsCommit = RunCapture("git -C \"" + repo + "\" log -1 --format=%H " + r.buildHead + " -- s04-definitions.md", rc);
		r.ok = !r.definitionsCommit.empty();
		if (!r.ok)
			r.error = "no commit of s04-definitions.md at the build commit";
		return r;
	}

	// ---------------------------------------------------------------------------------------------------------------------- configuration
	/// A lattice configuration T S N H C P (s04-definitions D3). Index order of the Tier-1 players: 0 T (R1a), 1 S (R1b), 2 N (R2n), 3 H (R3t), 4 C (R4c).
	struct Code
	{
		int v[6]{ 0, 0, 0, 0, 1, 0 };
		static constexpr const char* kLetters = "TSNHCP";
		static bool Parse(const std::string& a_s, Code& o_c)
		{
			if (a_s.size() != 12)
				return false;
			for (int k = 0; k < 6; ++k) {
				if (a_s[2 * k] != kLetters[k] || (a_s[2 * k + 1] != '0' && a_s[2 * k + 1] != '1'))
					return false;
				o_c.v[k] = a_s[2 * k + 1] - '0';
			}
			return true;
		}
		[[nodiscard]] std::string Str() const
		{
			std::string s;
			for (int k = 0; k < 6; ++k) {
				s += kLetters[k];
				s += static_cast<char>('0' + v[k]);
			}
			return s;
		}
	};
	constexpr int kPlayers = 5;
	constexpr const char* kTier1Names[kPlayers] = { "R1a character TMin", "R1b scene-ray offset", "R2n own-body facet release", "R3s hair sheet counted once",
		"R4c own-clothing average coverage" };
	// Tier-2 members (s04-definitions D4).
	enum Tier2 : int
	{
		kT2R1,
		kT2R2,
		kT2R3,
		kT2R4,
		kT2R5,
		kT2R6,
		kT2R6s,
		kT2R7,
		kT2R8,
		kT2RN,
		kTier2Count
	};
	constexpr const char* kTier2Names[kTier2Count] = { "R1 origin (labels)", "R2 character table", "R3 hair", "R4 cut-out clothing", "R5 fixture parts",
		"R6 selection (record)", "R6s scene membership", "R7 foliage / world alpha", "R8 water", "RN normal tests (no ray)" };

	// ------------------------------------------------------------------------------------------------------- production (K-frame statistics)
	/// One configuration's K-frame statistics (screplay --frames K --stats): mean / variance per channel of the decoded values, slot ids of the
	/// first frame and whether they stayed the same over the K frames.
	struct Prod
	{
		std::vector<std::uint16_t> sunM, sunV, pM, pV, wM, wV;  // (R6.5) half floats
		std::vector<std::uint8_t> ids, wIds, idStable, wStable;
		std::uint32_t W = 0, H = 0, K = 0;
		bool ok = false;
	};
	template <class T>
	bool ReadAllT(const fs::path& a_p, std::vector<T>& o_v)
	{
		std::ifstream in(a_p, std::ios::binary | std::ios::ate);
		if (!in)
			return false;
		const auto size = static_cast<std::size_t>(in.tellg());
		o_v.resize(size / sizeof(T));
		in.seekg(0);
		in.read(reinterpret_cast<char*>(o_v.data()), static_cast<std::streamsize>(o_v.size() * sizeof(T)));
		return true;
	}
	Prod LoadProd(const fs::path& a_dir, bool a_sun, bool a_points)
	{
		Prod p;
		json meta;
		if (!LoadJson(a_dir / "stats.json", meta))
			return p;
		p.K = meta.value("frames", 0u);
		bool ok = p.K > 0;
		if (a_sun)
			ok = ok && ReadAllT(a_dir / "Visibility.mean.f16", p.sunM) && ReadAllT(a_dir / "Visibility.var.f16", p.sunV);
		if (a_points) {
			ok = ok && ReadAllT(a_dir / "PointVisibility.mean.f16", p.pM) && ReadAllT(a_dir / "PointVisibility.var.f16", p.pV) &&
			     ReadAllT(a_dir / "PointSources.ids.u8", p.ids) && ReadAllT(a_dir / "PointSources.stable.u8", p.idStable);
			ReadAllT(a_dir / "PointWide.mean.f16", p.wM);
			ReadAllT(a_dir / "PointWide.var.f16", p.wV);
			ReadAllT(a_dir / "PointWide.ids.u8", p.wIds);
			ReadAllT(a_dir / "PointWide.stable.u8", p.wStable);
		}
		if (meta.contains("files")) {
			for (auto it = meta["files"].begin(); it != meta["files"].end(); ++it) {
				p.W = it.value().value("width", 0u);
				p.H = it.value().value("height", 0u);
			}
		}
		p.ok = ok && p.W > 0;
		return p;
	}
	/// The light's K-frame value at the pixel: mean and variance of its slot (0 - 3 or wide 4 - 5); false when not in a slot (T2 - T4), or
	/// o_unstable when its slot id changed over the K frames.
	bool FindSlot(const Prod& a_p, std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_source, double& o_m, double& o_v, int& o_slot, bool& o_unstable)
	{
		const std::size_t px = static_cast<std::size_t>(a_y) * a_p.W + a_x;
		o_unstable = false;
		for (int k = 0; k < 4; ++k)
			if ((a_p.ids[px * 4 + static_cast<std::size_t>(k)] & 0x7Fu) == a_source + 1) {
				o_m = HalfToFloat(a_p.pM[px * 4 + static_cast<std::size_t>(k)]);
				o_v = HalfToFloat(a_p.pV[px * 4 + static_cast<std::size_t>(k)]);
				o_slot = k;
				o_unstable = (a_p.idStable[px] & (1u << k)) == 0u;
				return true;
			}
		if (!a_p.wIds.empty())
			for (int k = 0; k < 2; ++k)
				if ((a_p.wIds[px * 2 + static_cast<std::size_t>(k)] & 0x7Fu) == a_source + 1) {
					o_m = HalfToFloat(a_p.wM[px * 2 + static_cast<std::size_t>(k)]);
					o_v = HalfToFloat(a_p.wV[px * 2 + static_cast<std::size_t>(k)]);
					o_slot = 4 + k;
					o_unstable = (a_p.wStable[px] & (1u << k)) == 0u;
					return true;
				}
		return false;
	}

	// ------------------------------------------------------------------------------------------------------------------- shared context
	/// Everything one pair needs: the reference, the recorded constants, the frozen origin geometry (D5).
	struct Pair
	{
		fs::path pair, refDir;
		Scene s;
		Screen screen;
		BackendSources src;
		std::uint32_t W = 0, H = 0;
		std::size_t n = 0;
		std::vector<std::uint8_t> cls, match, sunBack;
		std::vector<float> refSun;
		std::vector<std::uint32_t> recvHit;
		std::map<std::uint32_t, LightVis> refPoints, backPoints, aimPoints;
		std::map<std::uint32_t, std::pair<std::array<std::uint32_t, 4>, std::vector<std::uint32_t>>> refBlockers;
		std::map<std::uint32_t, std::unordered_map<std::uint32_t, float>> refT;
		std::map<std::uint32_t, std::unordered_map<std::uint32_t, std::array<float, 3>>> refPos;
		struct SunHit
		{
			std::uint32_t shape = 0xFFFFFFFFu;
			float t = -1.0f;
			float x[3]{};
		};
		std::unordered_map<std::uint32_t, SunHit> sunHits;
		std::map<int, json> refLight;
		json camera, meta;
		double posAdjust[3]{};
		double p11 = 1.0;
		bool sunTraced = false, softCut = false, remainder = false, ssplsOn = false, horizon = false, sunOwnBody = false, curved = false, closeContact = false, graze = false,
			 stableNormal = false;
		std::string error;

		bool Load(const fs::path& a_pair, const fs::path& a_ref)
		{
			pair = a_pair;
			refDir = a_ref;
			if (!fs::exists(refDir / "COMPLETE") || !fs::exists(refDir / "receiver_hit.u32") || !fs::exists(refDir / "points_blocker_pos.bin")) {
				error = refDir.string() + " is not a complete reference run";
				return false;
			}
			if (!LoadScene(pair, s, 0, error) || !LoadScreen(s, screen, error))
				return false;
			W = s.width;
			H = s.height;
			n = static_cast<std::size_t>(W) * H;
			auto readRaw = [&](const fs::path& p, auto& v, std::size_t count) {
				v.resize(count);
				std::ifstream(p, std::ios::binary).read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(count * sizeof(v[0])));
			};
			readRaw(refDir / "receiver_class.u8", cls, n);
			readRaw(refDir / "receiver_match.u8", match, n);
			readRaw(refDir / "sun_backfacing.u8", sunBack, n);
			readRaw(refDir / "sun_vis.f32", refSun, n);
			readRaw(refDir / "receiver_hit.u32", recvHit, n * 7);
			refPoints = ReadRle(refDir / "points.bin");
			backPoints = ReadRle(refDir / "points_backfacing.bin");
			aimPoints = ReadRle(refDir / "points_aim.bin");
			refBlockers = ReadBlockerRle(refDir / "points_blocker.bin");
			{
				std::ifstream in(refDir / "points_blocker_hit.bin", std::ios::binary);
				std::uint32_t h[6];
				while (in.read(reinterpret_cast<char*>(h), sizeof(h))) {
					std::vector<std::uint32_t> r(static_cast<std::size_t>(h[5]) * 3);
					in.read(reinterpret_cast<char*>(r.data()), static_cast<std::streamsize>(r.size() * 4));
					auto& m = refT[h[0]];
					for (std::size_t k = 0; k + 2 < r.size(); k += 3)
						m[r[k]] = std::bit_cast<float>(r[k + 2]);
				}
			}
			{
				std::ifstream in(refDir / "points_blocker_pos.bin", std::ios::binary);
				std::uint32_t h[6];
				while (in.read(reinterpret_cast<char*>(h), sizeof(h))) {
					std::vector<std::uint32_t> r(static_cast<std::size_t>(h[5]) * 4);
					in.read(reinterpret_cast<char*>(r.data()), static_cast<std::streamsize>(r.size() * 4));
					auto& m = refPos[h[0]];
					for (std::size_t k = 0; k + 3 < r.size(); k += 4)
						m[r[k]] = { std::bit_cast<float>(r[k + 1]), std::bit_cast<float>(r[k + 2]), std::bit_cast<float>(r[k + 3]) };
				}
			}
			{
				std::ifstream in(refDir / "sun_blocker_hit.bin", std::ios::binary);
				std::uint32_t count = 0;
				if (in.read(reinterpret_cast<char*>(&count), 4)) {
					std::vector<std::uint32_t> r(static_cast<std::size_t>(count) * 7);
					in.read(reinterpret_cast<char*>(r.data()), static_cast<std::streamsize>(r.size() * 4));
					for (std::size_t k = 0; k + 6 < r.size(); k += 7) {
						SunHit hit;
						hit.shape = r[k + 1];
						hit.t = std::bit_cast<float>(r[k + 3]);
						for (int c = 0; c < 3; ++c)
							hit.x[c] = std::bit_cast<float>(r[k + 4 + c]);
						sunHits[r[k]] = hit;
					}
				}
			}
			json prov;
			LoadJson(refDir / "provenance.json", prov);
			if (prov.contains("lights"))
				for (const auto& l : prov["lights"])
					refLight[l.value("index", -1)] = l;
			LoadJson(pair / "camera.json", camera);
			LoadJson(pair / "meta.json", meta);
			if (camera.contains("posAdjust"))
				for (int c = 0; c < 3; ++c)
					posAdjust[c] = camera["posAdjust"][c].get<double>();
			p11 = camera.contains("proj") ? std::fabs(camera["proj"][5].get<double>()) : 1.0;
			src = ReadBackendSources(pair);
			sunTraced = std::any_of(refSun.begin(), refSun.end(), [](float v) { return v >= 0.0f; });
			const std::uint32_t pf = std::bit_cast<std::uint32_t>(src.pointConstants[26]), sf = std::bit_cast<std::uint32_t>(src.sunConstants[22]);
			softCut = (pf & 8388608u) != 0u;
			remainder = (pf & 1073741824u) != 0u;
			curved = (pf & 1024u) != 0u;
			closeContact = (pf & 2048u) != 0u;
			graze = (pf & 2097152u) != 0u;
			stableNormal = (sf & 16u) != 0u;
			sunOwnBody = (sf & 262144u) != 0u;
			const std::uint32_t pointRules = static_cast<std::uint32_t>(src.pointConstants[25]) >> 10;
			horizon = (pointRules & 1u) != 0u;  // Visibility.hlsli kVisAyHorizon
			// SSPLS Enable anywhere in the settings tree.
			std::function<void(const json&)> find = [&](const json& j) {
				if (!j.is_object())
					return;
				for (auto it = j.begin(); it != j.end(); ++it) {
					if (it.key() == "Screen Space Point Light Shadows" && it.value().is_object() && it.value().contains("Enable"))
						ssplsOn = it.value()["Enable"].is_boolean() ? it.value()["Enable"].get<bool>() : it.value()["Enable"].get<double>() != 0.0;
					find(it.value());
				}
			};
			find(meta);
			return src.ok || !sunTraced;
		}
		[[nodiscard]] bool Graded(std::size_t i) const { return match[i] == 1 && cls[i] >= kClsSkin && cls[i] <= kClsWater; }
		[[nodiscard]] double Band(std::size_t i) const { return std::max(2.0, 4.0 * screen.rayDirT[i * 4 + 3] * 2.0 / (H * std::max(p11, 1e-6))); }
		[[nodiscard]] static double Sigma(double a_ref) { return std::sqrt(std::max(a_ref * (1.0 - a_ref), 1.0 / 256.0) / 256.0); }

		// --- D5 frozen origin geometry
		Img depth;
		struct Geo
		{
			double P[3]{}, N[3]{}, NRank[3]{}, NSun[3]{}, dist = 0;
			double SP[3]{}, SN[3]{};  // the origin base / normal of the scene ray (the smooth start on a character receiver)
			bool smooth = false, ok = false;
		};
		float D(int a_x, int a_y) const
		{
			a_x = std::clamp(a_x, 0, static_cast<int>(W) - 1);
			a_y = std::clamp(a_y, 0, static_cast<int>(H) - 1);
			float d;
			std::memcpy(&d, &depth.bytes[static_cast<std::size_t>(a_y) * depth.rowBytes + static_cast<std::size_t>(a_x) * 4], 4);
			return std::fabs(d);
		}
		void PositionAt(const float* a_c, int a_x, int a_y, double a_depth, double* o_p) const
		{
			const float* rs = a_c == src.sunConstants ? src.sunConstants + 24 : src.pointConstants + 16;
			const double u = (a_x + 0.5) * rs[2], v = (a_y + 0.5) * rs[3];
			const double clip[4] = { u * 2.0 - 1.0, 1.0 - v * 2.0, a_depth, 1.0 };
			double q[4];
			for (int r = 0; r < 4; ++r) {
				q[r] = 0;
				for (int c = 0; c < 4; ++c)
					q[r] += static_cast<double>(a_c[r * 4 + c]) * clip[c];
			}
			for (int c = 0; c < 3; ++c)
				o_p[c] = q[c] / q[3];
		}
		static void Normalize(double* v)
		{
			const double l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
			if (l > 1e-12)
				for (int c = 0; c < 3; ++c)
					v[c] /= l;
		}
		/// The depth normal with the neighbours at offset a_o (1 or 2 pixels), flipped toward the eye; false = degenerate.
		bool DepthNormal(const float* a_c, int x, int y, double a_depth, const double* P, int a_o, double* o_n, double o_side[4][3]) const
		{
			const int mx = static_cast<int>(W) - 1, my = static_cast<int>(H) - 1;
			const int xl = std::max(x - a_o, 0), xr = std::min(x + a_o, mx), yu = std::max(y - a_o, 0), yd = std::min(y + a_o, my);
			const double dl = D(xl, y), dr = D(xr, y), du = D(x, yu), dd = D(x, yd);
			double pl[3], pr[3], pu[3], pd[3], dx[3], dy[3];
			PositionAt(a_c, xl, y, dl, pl);
			PositionAt(a_c, xr, y, dr, pr);
			PositionAt(a_c, x, yu, du, pu);
			PositionAt(a_c, x, yd, dd, pd);
			for (int c = 0; c < 3; ++c) {
				dx[c] = std::fabs(dl - a_depth) < std::fabs(dr - a_depth) ? P[c] - pl[c] : pr[c] - P[c];
				dy[c] = std::fabs(du - a_depth) < std::fabs(dd - a_depth) ? P[c] - pu[c] : pd[c] - P[c];
				if (o_side) {
					o_side[0][c] = pl[c];
					o_side[1][c] = pr[c];
					o_side[2][c] = pu[c];
					o_side[3][c] = pd[c];
				}
			}
			o_n[0] = dy[1] * dx[2] - dy[2] * dx[1];
			o_n[1] = dy[2] * dx[0] - dy[0] * dx[2];
			o_n[2] = dy[0] * dx[1] - dy[1] * dx[0];
			const double l = std::sqrt(o_n[0] * o_n[0] + o_n[1] * o_n[1] + o_n[2] * o_n[2]);
			if (l <= 1e-12)
				return false;
			for (int c = 0; c < 3; ++c)
				o_n[c] /= l;
			if (-(o_n[0] * P[0] + o_n[1] * P[1] + o_n[2] * P[2]) < 0.0)
				for (int c = 0; c < 3; ++c)
					o_n[c] = -o_n[c];
			return true;
		}
		Geo Geometry(const float* a_c, std::uint32_t a_x, std::uint32_t a_y, std::size_t i) const
		{
			Geo g;
			if (!depth.ok)
				return g;
			const int x = static_cast<int>(a_x), y = static_cast<int>(a_y);
			const double d0 = D(x, y);
			if (!(d0 > 0.0))
				return g;
			PositionAt(a_c, x, y, d0, g.P);
			g.dist = std::sqrt(g.P[0] * g.P[0] + g.P[1] * g.P[1] + g.P[2] * g.P[2]);
			double side[4][3];
			if (!DepthNormal(a_c, x, y, d0, g.P, 1, g.N, side))
				for (int c = 0; c < 3; ++c)
					g.N[c] = g.dist > 0 ? -g.P[c] / g.dist : 0.0;
			// NRank (TracePointLightsCS.hlsl:1903-1924): the 2-pixel normal averaged in when within 60 degrees.
			std::copy_n(g.N, 3, g.NRank);
			if (curved) {
				double n2[3];
				if (DepthNormal(a_c, x, y, d0, g.P, 2, n2, nullptr) && n2[0] * g.N[0] + n2[1] * g.N[1] + n2[2] * g.N[2] > 0.5) {
					for (int c = 0; c < 3; ++c)
						g.NRank[c] = g.N[c] + n2[c];
					Normalize(g.NRank);
				}
			}
			// The sun's stable normal (TraceShadowsCS.hlsl:1000-1005).
			std::copy_n(g.N, 3, g.NSun);
			if (stableNormal) {
				auto len = [](const double* p) { return std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]); };
				const double tol = g.dist * 0.02 + 4.0;
				const bool ex = std::fabs(len(side[0]) - g.dist) > tol && std::fabs(len(side[1]) - g.dist) > tol;
				const bool ey = std::fabs(len(side[2]) - g.dist) > tol && std::fabs(len(side[3]) - g.dist) > tol;
				if (ex || ey)
					for (int c = 0; c < 3; ++c)
						g.NSun[c] = g.dist > 0 ? -g.P[c] / g.dist : 0.0;
			}
			std::copy_n(g.P, 3, g.SP);
			std::copy_n(g.N, 3, g.SN);
			// The character smooth start (D5): an opaque character receiver of the reference, its point and interpolated vertex normal.
			const std::uint32_t shape = recvHit[i * 7];
			if (horizon && match[i] == 1 && shape < s.shapes.size()) {
				const Shape& sh = s.shapes[shape];
				const bool opaqueChar = sh.character && (sh.cls == kClsSkin || (sh.cls == kClsClothing && !sh.alpha.test && !sh.alpha.blend));
				if (opaqueChar) {
					const std::uint32_t prim = recvHit[i * 7 + 1], bcBits = recvHit[i * 7 + 2];
					const double b1 = HalfToFloat(static_cast<std::uint16_t>(bcBits & 0xFFFFu)), b2 = HalfToFloat(static_cast<std::uint16_t>(bcBits >> 16));
					double nrm[3]{};
					for (int v = 0; v < 3; ++v) {
						const std::uint32_t idx = s.indices[sh.firstIndex + prim * 3 + static_cast<std::uint32_t>(v)];
						const double w = v == 0 ? 1.0 - b1 - b2 : (v == 1 ? b1 : b2);
						for (int c = 0; c < 3; ++c)
							nrm[c] += w * s.normals[(static_cast<std::size_t>(sh.firstVertex) + idx) * 3 + c];
					}
					Normalize(nrm);
					double toEye = 0;
					float rp[3];
					std::memcpy(rp, &recvHit[i * 7 + 4], 12);
					for (int c = 0; c < 3; ++c) {
						g.SP[c] = rp[c] + posAdjust[c] - src.camera[c];
						toEye += nrm[c] * -g.SP[c];
					}
					if (toEye < 0)
						for (double& c : nrm)
							c = -c;
					std::copy_n(nrm, 3, g.SN);
					g.smooth = true;
				}
			}
			g.ok = true;
			return g;
		}
		/// Frozen slab h and character TMin for a point source (D5), with ndl from NRank toward the target.
		void PointSlab(const Geo& g, std::uint32_t a_source, double& o_h, double& o_charTMin, double* o_dir, double* o_origin) const
		{
			const auto& gs = src.gpu[a_source];
			const std::uint32_t info = std::bit_cast<std::uint32_t>(gs[12]);
			const bool beamLike = (info & 16u) != 0u || (info & 64u) != 0u;
			const float* target = (info & 64u) != 0u ? &gs[8] : &gs[0];
			double L[3], len = 0;
			for (int c = 0; c < 3; ++c) {
				L[c] = target[c] - g.P[c];
				len += L[c] * L[c];
			}
			len = std::sqrt(std::max(len, 1e-12));
			const double ndl = (g.NRank[0] * L[0] + g.NRank[1] * L[1] + g.NRank[2] * L[2]) / len;
			const double bias = 2.0 + 0.0015 * g.dist;  // frozen: 53az's recorded Bias.x / Bias.y
			o_h = !beamLike ? bias * (1.0 + std::clamp(1.0 - ndl / 0.5, 0.0, 1.0)) : bias;  // frozen: grazing on
			o_charTMin = 6.0;
			if (closeContact)
				o_charTMin = graze ? std::clamp(2.0 / std::max(ndl, 1e-3), 2.0, 6.0) : 6.0 + (2.0 - 6.0) * std::clamp(ndl / 0.3, 0.0, 1.0);
			double ol = 0;
			for (int c = 0; c < 3; ++c) {
				o_origin[c] = g.SP[c] + g.SN[c] * o_h;
				o_dir[c] = target[c] - o_origin[c];
				ol += o_dir[c] * o_dir[c];
			}
			ol = std::sqrt(std::max(ol, 1e-12));
			for (int c = 0; c < 3; ++c)
				o_dir[c] /= ol;
		}
		void SunSlab(const Geo& g, double& o_h, double* o_dir, double* o_origin) const
		{
			const float* L = src.sunConstants + 16;
			const double* N = g.smooth ? g.SN : g.NSun;
			const double nl = N[0] * L[0] + N[1] * L[1] + N[2] * L[2];
			const double bias = 2.0 + 0.0015 * g.dist;
			o_h = bias * (1.0 + 0.5 * nl);
			for (int c = 0; c < 3; ++c) {
				o_origin[c] = (g.smooth ? g.SP[c] : g.P[c]) + N[c] * bias + L[c] * bias * 0.5;
				o_dir[c] = L[c];
			}
		}
		/// The reference hit (snapshot camera-relative) in production's camera-relative space.
		void ToProd(const float* a_x, double* o_x) const
		{
			for (int c = 0; c < 3; ++c)
				o_x[c] = static_cast<double>(a_x[c]) + posAdjust[c] - src.camera[c];
		}
	};

	// ----------------------------------------------------------------------------------------------------------------- Tier-1 Shapley
	/// Exact Shapley over the present players (s04-definitions D3). a_value(mask) = out of the base with those players' switches (NaN = no value:
	/// the light changed treatment there). Missing players are removed (phi 0, counted); then every subset of the rest must have a value.
	struct Tier1Result
	{
		double phi[kPlayers]{};
		bool missing[kPlayers]{};
		double residual = 0;  // e0 - v(D)
		double alone[kPlayers]{};
		bool present[kPlayers]{};
	};
	Tier1Result Tier1(const bool a_players[kPlayers], double a_e0, double a_ref, const std::function<double(unsigned)>& a_value)
	{
		Tier1Result r;
		std::vector<int> pl;
		for (int f = 0; f < kPlayers; ++f)
			if (a_players[f])
				pl.push_back(f);
		auto full = [&](const std::vector<int>& a_pl, unsigned a_sub) {
			unsigned m = 0;
			for (std::size_t k = 0; k < a_pl.size(); ++k)
				if (a_sub & (1u << k))
					m |= 1u << a_pl[k];
			return m;
		};
		// Drop players until every subset has a value (a player whose own switch has no value goes first).
		bool changed = true;
		while (changed && !pl.empty()) {
			changed = false;
			for (unsigned sub = 1; sub < (1u << pl.size()) && !changed; ++sub)
				if (std::isnan(a_value(full(pl, sub)))) {
					// the highest player in this subset
					for (int k = static_cast<int>(pl.size()) - 1; k >= 0; --k)
						if (sub & (1u << k)) {
							r.missing[pl[static_cast<std::size_t>(k)]] = true;
							pl.erase(pl.begin() + k);
							changed = true;
							break;
						}
				}
		}
		const int k = static_cast<int>(pl.size());
		std::vector<double> v(std::size_t{ 1 } << k, 0.0);
		for (unsigned sub = 1; sub < (1u << k); ++sub)
			v[sub] = a_e0 - std::fabs(a_value(full(pl, sub)) - a_ref);
		const double fact[6] = { 1, 1, 2, 6, 24, 120 };
		for (int a = 0; a < k; ++a) {
			double p = 0;
			for (unsigned t = 0; t < (1u << k); ++t) {
				if (t & (1u << a))
					continue;
				const int sz = std::popcount(t);
				p += fact[sz] * fact[k - sz - 1] / fact[k] * (v[t | (1u << a)] - v[t]);
			}
			r.phi[pl[static_cast<std::size_t>(a)]] = p;
			r.present[pl[static_cast<std::size_t>(a)]] = true;
			r.alone[pl[static_cast<std::size_t>(a)]] = v[std::size_t{ 1 } << a];
		}
		r.residual = a_e0 - (k ? v[(1u << k) - 1] : 0.0);
		return r;
	}


	// ------------------------------------------------------------------------------------------------------------------- round-5 pieces
	/// The families an exam or diff attributes to: Tier-1 players 0..4, Tier-2 labels 5..14, unattributed 15.
	constexpr int kAll = kPlayers + kTier2Count + 1;
	const char* AllName(int a_i)
	{
		if (a_i < kPlayers)
			return kTier1Names[a_i];
		if (a_i < kPlayers + kTier2Count)
			return kTier2Names[a_i - kPlayers];
		return "unattributed";
	}
	struct Attr
	{
		double a[kAll]{};
		double e0 = 0;
		bool ok = false;
	};
	struct Sums
	{
		double a[kAll]{};
		double total = 0, sumAbs = 0;
		std::uint64_t samples = 0;
		void Add(const Attr& a_on, const Attr* a_off, double a_w)
		{
			for (int k = 0; k < kAll; ++k)
				a[k] += a_on.a[k] - (a_off ? a_off->a[k] : 0.0);
			total += a_w;
			sumAbs += std::fabs(a_w);
			++samples;
		}
		[[nodiscard]] json Json() const
		{
			json j = json::object();
			for (int k = 0; k < kAll; ++k)
				j[AllName(k)] = a[k];
			return json{ { "attribution", j }, { "sumDF", total }, { "sumAbsDF", sumAbs }, { "samples", samples } };
		}
	};

	/// The sample-level inputs shared by s06diff and s06total: the graded point lights of a pair (R5 / R6 rules) and the D6 line.
	bool PointLightGraded(const Pair& a_p, int a_li, const Light*& o_l)
	{
		if (a_li < 0 || static_cast<std::size_t>(a_li) >= a_p.s.lights.size())
			return false;
		o_l = &a_p.s.lights[static_cast<std::size_t>(a_li)];
		const auto rl = a_p.refLight.find(a_li);
		return rl != a_p.refLight.end() && rl->second.value("weighted", false) && o_l->category != "window-beam" && !o_l->aimed;
	}
	/// R6.4 (user D6): a window-fill sample that production lights while the reference is partial: the separate, ungraded line.
	bool PartialNoBlocker(const Light& a_l, double a_m, double a_sigma, double a_ref, double a_sigmaRef)
	{
		return a_l.category == "window-fill" && a_m >= 1.0 - 3.0 * a_sigma && 1.0 - a_ref > 3.0 * a_sigmaRef && a_ref > 3.0 * a_sigmaRef;
	}
}

/// s06diff <pair> <ref dir> <out json> --on-root <dir> --on <code> [--off-root <dir> --off <code>] --players <letters> [--dbg-on <dir>] [--dbg-off <dir>]
///   [--expect R2|R3|R4] [--case <name>] [--receivers all|skin|nonhair] [--decoy-labels] [--decoy-shift <px>]   (s04-definitions Round 6)
int S06DiffCommand(int argc, char** argv)
{
	const Prereg pre = CheckDefinitions();
	if (!pre.ok) {
		std::printf("REFUSED: %s\n", pre.error.c_str());
		return 3;
	}
	const fs::path pairDir = argv[2], refDir = argv[3], outFile = argv[4];
	fs::path roots[2], dbgRoots[2];
	Code codes[2];
	bool exam = false, decoyLabels = false;
	int decoyShift = 0;
	bool players[kPlayers]{};
	int expect = -1;
	std::string caseName = "diff", receivers = "all";
	for (int i = 5; i < argc; ++i) {
		const std::string a = argv[i];
		const bool hasNext = i + 1 < argc;
		if (a == "--on-root" && hasNext)
			roots[0] = argv[++i];
		else if (a == "--off-root" && hasNext)
			roots[1] = argv[++i];
		else if (a == "--on" && hasNext) {
			if (!Code::Parse(argv[++i], codes[0]))
				return 2;
		} else if (a == "--off" && hasNext) {
			if (!Code::Parse(argv[++i], codes[1]))
				return 2;
			exam = true;
		} else if (a == "--players" && hasNext) {
			for (const char c : std::string(argv[++i])) {
				const char* p = std::strchr(Code::kLetters, c);
				if (p && p - Code::kLetters < kPlayers)
					players[p - Code::kLetters] = true;
			}
		} else if (a == "--dbg-on" && hasNext)
			dbgRoots[0] = argv[++i];
		else if (a == "--dbg-off" && hasNext)
			dbgRoots[1] = argv[++i];
		else if (a == "--expect" && hasNext) {
			const std::string e = argv[++i];
			expect = e == "R2" ? kPlayers + kT2R2 : e == "R3" ? kPlayers + kT2R3 : e == "R4" ? kPlayers + kT2R4 : -1;
		} else if (a == "--case" && hasNext)
			caseName = argv[++i];
		else if (a == "--receivers" && hasNext)
			receivers = argv[++i];
		else if (a == "--decoy-labels")
			decoyLabels = true;
		else if (a == "--decoy-shift" && hasNext)
			decoyShift = std::stoi(argv[++i]);
	}
	Pair P;
	if (!P.Load(pairDir, refDir)) {
		std::printf("FAILED %s\n", P.error.c_str());
		return 1;
	}
	const auto pairName = pairDir.filename();
	const bool doSun = P.sunTraced, doPoints = !P.refPoints.empty();
	const int nCfg = exam ? 2 : 1;
	std::map<unsigned, Prod> prods[2];
	for (int c = 0; c < nCfg; ++c)
		for (unsigned m = 0; m < (1u << kPlayers); ++m) {
			bool sub = true;
			for (int f = 0; f < kPlayers; ++f)
				if ((m & (1u << f)) && !players[f])
					sub = false;
			if (!sub)
				continue;
			Code cd = codes[c];
			for (int f = 0; f < kPlayers; ++f)
				if (m & (1u << f))
					cd.v[f] = 1;
			prods[c][m] = LoadProd(roots[c] / cd.Str() / pairName, doSun, doPoints);
			if (!prods[c][m].ok) {
				std::printf("FAILED: statistics %s missing under %s\n", cd.Str().c_str(), roots[c].string().c_str());
				return 1;
			}
		}
	const std::uint32_t K = prods[0][0].K;
	P.depth = LoadDump(roots[0] / "depth" / pairName, "DepthMask");
	if (!P.depth.ok && exam)
		P.depth = LoadDump(roots[1] / "depth" / pairName, "DepthMask");  // the placebo: frames B on, frames A off (one DepthMask per pair, R6.5)
	if (!P.depth.ok) {
		std::printf("FAILED: DepthMask missing under %s\n", (roots[0] / "depth" / pairName).string().c_str());
		return 1;
	}
	Img dbg[2][7];
	std::uint32_t dbgLoaded = 0;
	for (int c = 0; c < nCfg; ++c)
		if (!dbgRoots[c].empty())
			for (int k = 0; k < 7; ++k) {
				dbg[c][k] = LoadDump(dbgRoots[c] / (k == 0 ? std::string("sun") : std::to_string(k)) / pairName, "DebugPixel");
				dbgLoaded += dbg[c][k].ok ? 1u : 0u;
			}
	// --- membership (D4 with R6.4)
	struct Rec
	{
		std::uint32_t rx = 0, ry = 0, w3 = 0, w4 = 0;
		bool four = false;
	};
	auto recordOf = [&](const Img& a_dbg, std::uint32_t x, std::uint32_t y, Rec& o_r) {
		if (!a_dbg.ok)
			return false;
		const std::uint32_t texel = a_dbg.rowBytes / std::max(a_dbg.w, 1u);
		const std::size_t at = static_cast<std::size_t>(y) * a_dbg.rowBytes + x * texel;
		std::memcpy(&o_r.rx, &a_dbg.bytes[at], 4);
		std::memcpy(&o_r.ry, &a_dbg.bytes[at + 4], 4);
		o_r.four = texel >= 16;
		if (o_r.four) {
			std::memcpy(&o_r.w3, &a_dbg.bytes[at + 8], 4);
			std::memcpy(&o_r.w4, &a_dbg.bytes[at + 12], 4);
		}
		return (o_r.rx & 0x80000000u) != 0u;
	};
	auto classMember = [&](std::uint32_t a_c, bool a_cut, std::uint32_t& io_set) {
		if (a_c == 3u)
			io_set |= 1u << kT2R3;
		else if (a_c == 7u)
			io_set |= 1u << (a_cut ? kT2R4 : kT2R2);
		else if (a_c == 1u || a_c == 2u || a_c == 4u || a_c == 5u || a_c == 6u || a_c == 8u || a_c == 9u)
			io_set |= 1u << kT2R2;
		else if (a_c == 11u)
			io_set |= 1u << kT2R7;
	};
	auto ruleMember = [&](std::uint32_t a_rule, std::uint32_t& io_set) {
		if (a_rule == 5u)
			io_set |= 1u << kT2R1;
		else if (a_rule == 1u || a_rule == 2u || a_rule == 4u || a_rule == 6u || a_rule == 7u || a_rule == 8u || a_rule == 9u || a_rule == 10u || a_rule == 11u)
			io_set |= 1u << kT2R2;
	};
	std::uint64_t word3Added = 0;
	auto recordMembers = [&](const Rec& r, double a_slabAlong, std::uint32_t& io_set) {
		const std::uint32_t rx = r.rx, ry = r.ry;
		const std::uint32_t st = (rx >> 16) & 3u, cc = rx & 0xFu, rule = ry & 0xFu, rc = (ry >> 4) & 0xFu;
		const bool hitCut = (rx & (1u << 18)) != 0u, relCut = (ry & (1u << 28)) != 0u;
		const std::uint32_t before = io_set;
		if (st == 0u)
			io_set |= 1u << kT2R6;
		else if (st == 3u)
			io_set |= 1u << kT2R5;
		else if (st == 2u) {
			if (cc == 10u) {
				const double code = static_cast<double>((rx >> 4) & 0xFFu), step = 140.0 / 255.0;
				if (code < 255.0 && (code - 0.5) * step < a_slabAlong)
					io_set |= 1u << kT2R1;
			} else if (cc == 12u)
				io_set |= 1u << kT2RN;
			else if (cc == 15u)
				io_set |= 1u << kT2R2;
			else if (cc == 14u) {
				const std::uint32_t m = (ry >> 24) & 0xFu;
				if (m & 1u)
					io_set |= 1u << kT2R3;
				if (m & 2u)
					io_set |= 1u << kT2R4;
				if (m & 4u)
					io_set |= 1u << kT2R7;
			} else
				classMember(cc, hitCut, io_set);
		} else if (st == 1u && rule != 0u) {
			ruleMember(rule, io_set);
			if (rule == 3u && (rc == 10u || rc == 11u))
				io_set |= 1u << kT2R7;
			classMember(rc, relCut || rule == 3u, io_set);
		}
		// R6.4 / R6.9: every release rule along the rays (lit samples), every committed class (blocked samples); the Alpha rule adds the
		// class family of every class it released (word 4 bits 16 - 31).
		const std::uint32_t members0 = io_set;
		if (r.four && st == 1u) {
			for (std::uint32_t b = 1; b < 12; ++b)
				if (r.w3 & (1u << b))
					ruleMember(b, io_set);
			if (r.w3 & (1u << 3u))
				for (std::uint32_t c = 0; c < 16; ++c)
					if (r.w4 & (1u << (16u + c))) {
						classMember(c, true, io_set);
						if (c == 10u || c == 11u)
							io_set |= 1u << kT2R7;
					}
		} else if (r.four && st == 2u) {
			for (std::uint32_t c = 0; c < 16; ++c)
				if (r.w3 & (1u << (16u + c)))
					classMember(c, false, io_set);
		}
		if (io_set != members0)
			++word3Added;
		(void)before;
	};
	auto refMembers = [&](std::size_t i, std::uint32_t a_shape, const float* a_x, const Light* a_light, const Pair::Geo& g, double a_h, double a_charTMin,
						  const double* a_origin, const double* a_dir, std::uint32_t& io_set) {
		if (a_shape >= P.s.shapes.size())
			return;
		const Shape& sh = P.s.shapes[a_shape];
		if (a_light && a_light->ref != 0 && !sh.character && sh.owner == a_light->ref)
			io_set |= 1u << kT2R5;
		if (!sh.inRtScene && !sh.character)
			io_set |= 1u << kT2R6s;
		if (a_x && g.ok) {
			double X[3], y = 0, along = 0;
			P.ToProd(a_x, X);
			for (int c = 0; c < 3; ++c) {
				y += g.SN[c] * (X[c] - g.SP[c]);
				along += a_dir[c] * (X[c] - a_origin[c]);
			}
			if (!sh.character && y < a_h)
				io_set |= 1u << kT2R1;
			// R6.4: the character TMin rule is about OTHER characters; the receiver's own body is decided by the record alone.
			const std::uint32_t rs = P.recvHit[i * 7];
			const bool ownBody = P.match[i] == 1 && rs < P.s.shapes.size() && P.s.shapes[rs].character && P.s.shapes[rs].owner == sh.owner;
			if (sh.character && !ownBody && a_charTMin > 0.0 && along < a_charTMin)
				io_set |= 1u << kT2R1;
		}
		if (sh.cls == kClsHair)
			io_set |= 1u << kT2R3;
		else if (sh.cls == kClsClothing)
			io_set |= 1u << ((sh.alpha.test || sh.alpha.blend) ? kT2R4 : kT2R2);
		else if (sh.cls == kClsSkin)
			io_set |= 1u << kT2R2;
		else if (sh.cls == kClsFoliage || (sh.cls == kClsStatic && (sh.alpha.test || sh.alpha.blend)))
			io_set |= 1u << kT2R7;
	};
	auto rotate = [&](std::uint32_t a_set) {
		if (!decoyLabels)
			return a_set;
		const bool r2 = a_set & (1u << kT2R2), r3 = a_set & (1u << kT2R3), r4 = a_set & (1u << kT2R4);
		a_set &= ~((1u << kT2R2) | (1u << kT2R3) | (1u << kT2R4));
		if (r2)
			a_set |= 1u << kT2R3;
		if (r3)
			a_set |= 1u << kT2R4;
		if (r4)
			a_set |= 1u << kT2R2;
		return a_set;
	};
	auto attributeCfg = [&](double a_e0, double a_ref, const std::function<double(unsigned)>& a_value, std::uint32_t a_t2) {
		Attr r;
		r.e0 = a_e0;
		r.ok = true;
		const Tier1Result t = Tier1(players, a_e0, a_ref, a_value);
		for (int f = 0; f < kPlayers; ++f)
			r.a[f] = players[f] && !t.missing[f] ? t.phi[f] : 0.0;
		const std::uint32_t set = rotate(a_t2);
		const int k = std::popcount(set);
		if (k == 0)
			r.a[kAll - 1] = t.residual;
		else
			for (int f = 0; f < kTier2Count; ++f)
				if (set & (1u << f))
					r.a[kPlayers + f] = t.residual / k;
		return r;
	};
	// ------------------------------------------------------------------------------------------------------------- accumulators
	Sums diffSums[2], caseSums, allSums[2], hairRecvSums;
	std::uint64_t graded = 0, unstable = 0, noSlotChange = 0, filtered = 0, shiftNoRef = 0;
	std::uint64_t acneEligible = 0, acne = 0;
	std::uint64_t d6Samples = 0;
	double d6SumAbs = 0;
	// Qualification (R6.6 a / R6.9) and oracle substitution (R6.6 c) over the case's selected samples.
	double qSum = 0, qSq = 0;
	std::uint64_t qN = 0;
	double oracleTotal = 0, oracleRed[kTier2Count + 1]{};
	std::map<std::string, std::uint64_t> r6;
	const float* sc = P.src.sunConstants;
	auto receiverOk = [&](std::size_t i) {
		if (receivers == "skin")
			return P.cls[i] == kClsSkin;
		if (receivers == "nonhair")
			return P.cls[i] != kClsHair;
		return true;
	};
	auto handle = [&](std::size_t i, double a_ref, double a_sigmaRef, const double* a_m, const double* a_var, const std::function<double(int, unsigned)>& a_value,
					  const std::function<std::uint32_t(int)>& a_members, const Light* a_light) {
		const double sigma[2] = { std::sqrt(a_sigmaRef * a_sigmaRef + a_var[0] / K), std::sqrt(a_sigmaRef * a_sigmaRef + a_var[1] / K) };
		// R6.4 (D6): the partial-shadow line, judged on configuration 0, outside every sum.
		if (a_light && PartialNoBlocker(*a_light, a_m[0], std::sqrt(a_var[0] / K), a_ref, a_sigmaRef)) {
			++d6Samples;
			d6SumAbs += std::fabs(a_m[0] - a_ref);
			return;
		}
		const bool inCase = receiverOk(i);
		const bool hairRecvLine = exam && receivers == "nonhair" && P.cls[i] == kClsHair;
		if (!inCase && !hairRecvLine) {
			++filtered;
			return;
		}
		++graded;
		Attr at[2];
		std::uint32_t mem[2]{};
		for (int c = 0; c < nCfg; ++c) {
			mem[c] = a_members(c);
			const double e0 = std::fabs(a_m[c] - a_ref);
			if (e0 > 3.0 * sigma[c]) {
				at[c] = attributeCfg(e0, a_ref, [&, c](unsigned m) { return a_value(c, m); }, mem[c]);
				if (inCase)
					diffSums[c].Add(at[c], nullptr, e0);
			}
		}
		if (!exam && players[1] && a_ref >= 0.99 && a_m[0] >= 0.99 - 3.0 * sigma[0]) {
			++acneEligible;
			const double mS = a_value(0, 1u << 1);
			if (!std::isnan(mS) && mS < a_m[0] - 3.0 * std::sqrt(2.0 * a_var[0] / K))
				++acne;
		}
		if (!exam)
			return;
		if (inCase)
			for (int c = 0; c < 2; ++c)
				if (at[c].ok)
					allSums[c].Add(at[c], nullptr, at[c].e0);
		if (std::fabs(a_m[0] - a_m[1]) <= 3.0 * std::sqrt((a_var[0] + a_var[1]) / K))
			return;
		const double dF = std::fabs(a_m[0] - a_ref) - std::fabs(a_m[1] - a_ref);
		if (hairRecvLine) {
			hairRecvSums.Add(at[0], &at[1], dF);
			return;
		}
		caseSums.Add(at[0], &at[1], dF);
		qSum += dF;
		qSq += dF * dF;
		++qN;
		const double e = std::fabs(a_m[0] - a_ref);
		oracleTotal += e;
		const std::uint32_t set = rotate(mem[0]);
		if (set == 0u)
			oracleRed[kTier2Count] += e;
		for (int f = 0; f < kTier2Count; ++f)
			if (set & (1u << f))
				oracleRed[f] += e;
	};
	// The decoy's reference value (R6.9): the same light at (x - shift, y), graded there; NaN = no value.
	auto shiftedSun = [&](std::uint32_t x, std::uint32_t y) -> double {
		if (static_cast<int>(x) - decoyShift < 0 || static_cast<int>(x) - decoyShift >= static_cast<int>(P.W))
			return std::numeric_limits<double>::quiet_NaN();
		const std::size_t j = static_cast<std::size_t>(y) * P.W + static_cast<std::size_t>(static_cast<int>(x) - decoyShift);
		if (!P.Graded(j) || P.refSun[j] < 0 || P.sunBack[j])
			return std::numeric_limits<double>::quiet_NaN();
		return P.refSun[j];
	};
	// ------------------------------------------------------------------------------------------------------------------------- sun
	if (doSun)
		for (std::uint32_t y = 0; y < P.H; ++y)
			for (std::uint32_t x = 0; x < P.W; ++x) {
				const std::size_t i = static_cast<std::size_t>(y) * P.W + x;
				if (!P.Graded(i) || P.refSun[i] < 0 || P.sunBack[i])
					continue;
				double ref = P.refSun[i];
				if (decoyShift != 0) {
					ref = shiftedSun(x, y);
					if (std::isnan(ref)) {
						++shiftNoRef;
						continue;
					}
				}
				double m[2]{}, v[2]{};
				for (int c = 0; c < nCfg; ++c) {
					m[c] = HalfToFloat(prods[c].at(0).sunM[i]);
					v[c] = HalfToFloat(prods[c].at(0).sunV[i]);
				}
				const double sigmaRef = Pair::Sigma(ref);
				const Pair::Geo g = P.Geometry(sc, x, y, i);
				double h = 0, origin[3]{}, dir[3]{};
				if (g.ok)
					P.SunSlab(g, h, dir, origin);
				const double* Nn = g.smooth ? g.SN : g.NSun;
				const double nl = g.ok ? Nn[0] * sc[16] + Nn[1] * sc[17] + Nn[2] * sc[18] : 1.0;
				auto members = [&](int c) {
					std::uint32_t t2 = 0;
					Rec r;
					if (recordOf(dbg[c][0], x, y, r))
						recordMembers(r, h / std::max(nl, 0.05), t2);
					if (m[c] > ref) {
						auto it = P.sunHits.find(static_cast<std::uint32_t>(i));
						if (it != P.sunHits.end())
							refMembers(i, it->second.shape, it->second.x, nullptr, g, h, 6.0, origin, dir, t2);
					}
					if (P.cls[i] == kClsWater)
						t2 |= 1u << kT2R8;
					return t2;
				};
				auto value = [&](int c, unsigned mk) -> double { return HalfToFloat(prods[c].at(mk).sunM[i]); };
				handle(i, ref, sigmaRef, m, v, value, members, nullptr);
			}
	// ---------------------------------------------------------------------------------------------------------------------- points
	if (doPoints)
		for (const auto& [liU, lv] : P.refPoints) {
			const int li = static_cast<int>(liU);
			const Light* Lp = nullptr;
			if (!PointLightGraded(P, li, Lp))
				continue;
			const Light& L = *Lp;
			const auto bi = P.backPoints.find(liU);
			const auto rb = P.refBlockers.find(liU);
			const auto rp = P.refPos.find(liU);
			const std::uint32_t rw = lv.rect[2] - lv.rect[0];
			auto refAt = [&](int a_x, int a_y) -> double {
				if (a_x < static_cast<int>(lv.rect[0]) || a_x >= static_cast<int>(lv.rect[2]))
					return std::numeric_limits<double>::quiet_NaN();
				const std::size_t j = static_cast<std::size_t>(a_y) * P.W + static_cast<std::size_t>(a_x);
				const std::size_t kk = static_cast<std::size_t>(a_y - static_cast<int>(lv.rect[1])) * rw + static_cast<std::size_t>(a_x - static_cast<int>(lv.rect[0]));
				if (!P.Graded(j) || lv.v[kk] < 0 || (bi != P.backPoints.end() && kk < bi->second.v.size() && bi->second.v[kk] > 0.5f))
					return std::numeric_limits<double>::quiet_NaN();
				return lv.v[kk];
			};
			for (std::uint32_t y = lv.rect[1]; y < lv.rect[3]; ++y)
				for (std::uint32_t x = lv.rect[0]; x < lv.rect[2]; ++x) {
					const std::size_t i = static_cast<std::size_t>(y) * P.W + x;
					if (!P.Graded(i))
						continue;
					const std::size_t k = static_cast<std::size_t>(y - lv.rect[1]) * rw + (x - lv.rect[0]);
					double ref = lv.v[k];
					if (ref < 0 || (bi != P.backPoints.end() && k < bi->second.v.size() && bi->second.v[k] > 0.5f))
						continue;
					double m[2]{ 1.0, 1.0 }, v[2]{};
					int slot[2]{ -1, -1 };
					bool t1[2]{}, unst = false;
					for (int c = 0; c < nCfg; ++c) {
						bool u = false;
						t1[c] = L.rtSource >= 0 && FindSlot(prods[c].at(0), x, y, static_cast<std::uint32_t>(L.rtSource), m[c], v[c], slot[c], u);
						unst = unst || u;
					}
					if (!t1[0]) {
						if (!exam)
							++r6[P.remainder ? "T2 remainder ratio (not graded)" : L.shadowLight ? "T3 engine shadow map (not graded)" : P.ssplsOn ? "T4 SSPLS (not graded)" : "T4 unshadowed"];
						if (P.remainder || L.shadowLight || P.ssplsOn)
							continue;
					}
					if (exam && t1[0] != t1[1]) {
						++noSlotChange;
						continue;
					}
					if (unst) {
						++unstable;
						continue;
					}
					if (decoyShift != 0) {
						ref = refAt(static_cast<int>(x) - decoyShift, static_cast<int>(y));
						if (std::isnan(ref)) {
							++shiftNoRef;
							continue;
						}
					}
					const double sigmaRef = Pair::Sigma(ref);
					const Pair::Geo g = P.Geometry(P.src.pointConstants, x, y, i);
					double h = 0, ct = 0, origin[3]{}, dir[3]{};
					if (g.ok && t1[0])
						P.PointSlab(g, static_cast<std::uint32_t>(L.rtSource), h, ct, dir, origin);
					const double nl = g.ok && t1[0] ? g.SN[0] * dir[0] + g.SN[1] * dir[1] + g.SN[2] * dir[2] : 1.0;
					auto members = [&](int c) {
						std::uint32_t t2 = 0;
						Rec r;
						if (!t1[c])
							t2 |= 1u << kT2R6;
						else if (slot[c] >= 0 && slot[c] < 6 && recordOf(dbg[c][slot[c] + 1], x, y, r))
							recordMembers(r, h / std::max(nl, 0.05), t2);
						if (m[c] > ref && rb != P.refBlockers.end() && k < rb->second.second.size()) {
							const float* X = nullptr;
							if (rp != P.refPos.end()) {
								auto pk = rp->second.find(static_cast<std::uint32_t>(k));
								if (pk != rp->second.end())
									X = pk->second.data();
							}
							refMembers(i, rb->second.second[k], X, &L, g, h, ct, origin, dir, t2);
						}
						if (P.cls[i] == kClsWater)
							t2 |= 1u << kT2R8;
						return t2;
					};
					const std::uint32_t source = L.rtSource >= 0 ? static_cast<std::uint32_t>(L.rtSource) : 0u;
					auto value = [&](int c, unsigned mk) -> double {
						if (!t1[c])
							return 1.0;
						double mm, vv;
						int sl;
						bool u;
						return FindSlot(prods[c].at(mk), x, y, source, mm, vv, sl, u) && !u ? mm : std::numeric_limits<double>::quiet_NaN();
					};
					handle(i, ref, sigmaRef, m, v, value, members, &L);
				}
		}
	// -------------------------------------------------------------------------------------------------------------------- report
	json jp = json::array();
	for (int f = 0; f < kPlayers; ++f)
		if (players[f])
			jp.push_back(kTier1Names[f]);
	json report{ { "definitionsCommit", pre.definitionsCommit }, { "buildHead", pre.buildHead }, { "pair", P.s.name }, { "case", caseName }, { "mode", exam ? "exam" : "diff" },
		{ "on", codes[0].Str() }, { "onRoot", roots[0].string() }, { "off", exam ? codes[1].Str() : "" }, { "offRoot", roots[1].string() }, { "K", K }, { "players", jp },
		{ "receivers", receivers }, { "decoyLabels", decoyLabels }, { "decoyShift", decoyShift }, { "gradedSamples", graded }, { "filteredReceivers", filtered },
		{ "shiftNoReference", shiftNoRef }, { "unstableSlot", unstable }, { "treatmentChanged", noSlotChange }, { "debugRecordsLoaded", dbgLoaded },
		{ "word3or4AddedMembers", word3Added }, { "diffOn", diffSums[0].Json() }, { "r6Line", r6 },
		{ "partialShadowNoReferenceBlocker", { { "samples", d6Samples }, { "sumAbs", d6SumAbs } } } };
	if (exam) {
		report["diffOff"] = diffSums[1].Json();
		report["caseSums"] = caseSums.Json();
		report["allOn"] = allSums[0].Json();
		report["allOff"] = allSums[1].Json();
		if (receivers == "nonhair")
			report["hairReceivers"] = hairRecvSums.Json();
		const double mean = qN ? qSum / static_cast<double>(qN) : 0.0;
		const double var = qN > 1 ? std::max(0.0, (qSq - static_cast<double>(qN) * mean * mean) / static_cast<double>(qN - 1)) : 0.0;
		const double se = qN ? std::sqrt(var / static_cast<double>(qN)) : 0.0;
		report["qualification"] = { { "samples", qN }, { "sumDF", qSum }, { "meanDF", mean }, { "seMean", se },
			{ "qualified", qN >= 50 && mean > 3.0 * se }, { "tooFew", qN < 50 } };
		json oj = json::object();
		for (int f = 0; f < kTier2Count; ++f)
			oj[kTier2Names[f]] = oracleRed[f];
		oj["unattributed (no member)"] = oracleRed[kTier2Count];
		int best = -1;
		for (int f = 0; f < kTier2Count; ++f)
			if (best < 0 || oracleRed[f] > oracleRed[best])
				best = f;
		json oracle{ { "reduction", oj }, { "sumAbsOn", oracleTotal }, { "largest", best >= 0 ? kTier2Names[best] : "" } };
		if (expect >= 0) {
			report["expect"] = AllName(expect);
			const int ef = expect - kPlayers;
			bool largest = true;
			for (int f = 0; f < kTier2Count; ++f)
				if (f != ef && oracleRed[f] >= oracleRed[ef])
					largest = false;
			oracle["expectedShare"] = oracleTotal > 0 ? oracleRed[ef] / oracleTotal : 0.0;
			oracle["pass"] = largest && oracleTotal > 0 && oracleRed[ef] >= 0.5 * oracleTotal;
		}
		report["oracle"] = oracle;
	} else if (players[1])
		report["acneTest"] = { { "eligible", acneEligible }, { "acne", acne }, { "rate", acneEligible ? static_cast<double>(acne) / acneEligible : 0.0 },
			{ "pass", acneEligible > 0 && static_cast<double>(acne) / acneEligible <= 0.01 } };
	fs::create_directories(outFile.parent_path());
	std::ofstream(outFile) << report.dump(1, ' ', false, json::error_handler_t::replace);
	std::printf("%s [%s %s on %s%s] K %u definitions %s build %s: graded %llu (unstable %llu, D6 line %llu)\n", P.s.name.c_str(), caseName.c_str(), exam ? "exam" : "diff",
		codes[0].Str().c_str(), exam ? (" off " + codes[1].Str()).c_str() : "", K, pre.definitionsCommit.substr(0, 10).c_str(), pre.buildHead.substr(0, 10).c_str(),
		static_cast<unsigned long long>(graded), static_cast<unsigned long long>(unstable), static_cast<unsigned long long>(d6Samples));
	auto print = [&](const char* a_what, const Sums& a_s, double a_norm) {
		std::printf("   %s: %llu samples, sum %.3f (abs %.3f):", a_what, static_cast<unsigned long long>(a_s.samples), a_s.total, a_s.sumAbs);
		for (int kk = 0; kk < kAll; ++kk)
			if (std::fabs(a_s.a[kk]) > 1e-9)
				std::printf(" %s %.1f%%;", AllName(kk), 100.0 * a_s.a[kk] / std::max(1e-12, a_norm));
		std::printf("\n");
	};
	print("diff (on)", diffSums[0], diffSums[0].total);
	if (exam) {
		print("case [A(on)-A(off)] / sum dF", caseSums, caseSums.total);
		std::printf("   qualification: n %llu, mean dF %.5f, SE %.5f -> %s\n", static_cast<unsigned long long>(qN), report["qualification"]["meanDF"].get<double>(),
			report["qualification"]["seMean"].get<double>(), report["qualification"]["qualified"].get<bool>() ? "qualified" : "premise rejected / too few");
	}
	if (report.contains("acneTest"))
		std::printf("   R1b acne test: %llu of %llu eligible (%.3f %%) -> %s\n", static_cast<unsigned long long>(acne), static_cast<unsigned long long>(acneEligible),
			acneEligible ? 100.0 * acne / acneEligible : 0.0, report["acneTest"]["pass"].get<bool>() ? "PASS" : "FAIL");
	return 0;
}

/// s06total <pair> <ref dir> <stats dir> <depth dir> <s06diff json>: D8 on the statistics (R6.7). Its own loops re-derive the diff mode's attributed
/// sample count and sum |m - ref| on one configuration (the study's s05dump.pl / s05diffagg.pl are the specification) and compare with s06diff.
int S06TotalCommand(int, char** argv)
{
	const Prereg pre = CheckDefinitions();
	if (!pre.ok) {
		std::printf("REFUSED: %s\n", pre.error.c_str());
		return 3;
	}
	const fs::path pairDir = argv[2], refDir = argv[3], statsDir = argv[4], diffJson = argv[5];
	Pair P;
	if (!P.Load(pairDir, refDir)) {
		std::printf("FAILED %s\n", P.error.c_str());
		return 1;
	}
	const Prod pr = LoadProd(statsDir, P.sunTraced, !P.refPoints.empty());
	if (!pr.ok) {
		std::printf("FAILED: no statistics in %s\n", statsDir.string().c_str());
		return 1;
	}
	const double K = pr.K;
	std::uint64_t n = 0;
	double sum = 0;
	auto attributed = [&](double a_m, double a_v, double a_ref) {
		const double sr = Pair::Sigma(a_ref);
		const double sig = std::sqrt(sr * sr + a_v / K);
		const double e = std::fabs(a_m - a_ref);
		if (e > 3.0 * sig) {
			++n;
			sum += e;
		}
	};
	if (P.sunTraced)
		for (std::size_t i = 0; i < P.n; ++i)
			if (P.Graded(i) && P.refSun[i] >= 0 && !P.sunBack[i])
				attributed(HalfToFloat(pr.sunM[i]), HalfToFloat(pr.sunV[i]), P.refSun[i]);
	for (const auto& [liU, lv] : P.refPoints) {
		const Light* L = nullptr;
		if (!PointLightGraded(P, static_cast<int>(liU), L))
			continue;
		const auto bi = P.backPoints.find(liU);
		const std::uint32_t rw = lv.rect[2] - lv.rect[0];
		for (std::uint32_t y = lv.rect[1]; y < lv.rect[3]; ++y)
			for (std::uint32_t x = lv.rect[0]; x < lv.rect[2]; ++x) {
				const std::size_t i = static_cast<std::size_t>(y) * P.W + x, k = static_cast<std::size_t>(y - lv.rect[1]) * rw + (x - lv.rect[0]);
				if (!P.Graded(i) || lv.v[k] < 0 || (bi != P.backPoints.end() && k < bi->second.v.size() && bi->second.v[k] > 0.5f))
					continue;
				double m = 1.0, v = 0.0;
				int sl = -1;
				bool u = false;
				const bool t1 = L->rtSource >= 0 && FindSlot(pr, x, y, static_cast<std::uint32_t>(L->rtSource), m, v, sl, u);
				if (!t1 && (P.remainder || L->shadowLight || P.ssplsOn))
					continue;
				if (u)
					continue;
				const double sr = Pair::Sigma(lv.v[k]);
				if (PartialNoBlocker(*L, m, std::sqrt(v / K), lv.v[k], sr))
					continue;
				attributed(m, v, lv.v[k]);
			}
	}
	json d;
	LoadJson(diffJson, d);
	const std::uint64_t dn = d.contains("diffOn") ? d["diffOn"].value("samples", 0ull) : 0ull;
	const double ds = d.contains("diffOn") ? d["diffOn"].value("sumAbsDF", 0.0) : 0.0;
	const bool same = dn == n && ds == sum;
	std::printf("%s D8: s06total %llu samples, sum %.6f; s06diff %llu, %.6f -> %s\n", P.s.name.c_str(), static_cast<unsigned long long>(n), sum, static_cast<unsigned long long>(dn), ds,
		same ? "SAME" : "DIFFERENT");
	return same ? 0 : 4;
}
