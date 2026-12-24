// (R6 gates, reviews\r6-gates-report.md) r6gate: the job files of the consumer replay (screplay SCREPLAY_CONSUMER) and gates G1 - G3 on its output.
//
//   r6gate job   <pair> <ref> <depth dir> <old|r6> <stats A dir> <src root> <consumer dir> <out dir> [--shw 0|1] [--window N]
//                    the LLF light buffer of the frame (census upload order: Light Limit Fix's own flags, screfrender's rebuilt colour / fade / radius
//                    / ISL terms), the selector tags (old: the recorded lastTag of lights\selection.json; r6: R6Producer tagOf on <stats A>\r6map.json),
//                    the t57 words (old: 0; r6: RayTracing::R6ContractWord), PointMaskCS's channels, the band (<stats A>\PointBand.u32).
//   r6gate g1    <pair> <ref> <depth dir> <arm dir> <out.json>               summed point-light diffuse vs ref-v2, signed, per receiver class
//   r6gate g2    <pair> <ref> <depth dir> <old arm dir> <new arm dir> <out.json>   contract consistency (and the reverse)
//   r6gate g3    <pair> <ref> <base arm dir> <new arm dir> <out.json>        temporal sd / flicker of the normalised shown diffuse
// Fill labels: census categories fill, fixture-shadow, window-fill are "fill" (lights the room, no visible source); window beams and aimed fills
// are "excluded" (decision 6, as alle); everything else is "lamp". Gates are judged on lamps; fills are reported beside them.
#include "s04r6.cpp"

#include <algorithm>
#include <cstdio>
#include <numeric>

namespace gate
{
	constexpr const char* kClsNames[12] = { "none", "skin", "hair", "clothing", "terrain", "foliage", "static", "water", "unknown", "gap9", "gap10", "gap11" };
	constexpr const char* kAnsNames[8] = { "lit-no-answer", "slot", "tag-remainder", "U-remainder", "U-no-sample", "map", "unreached", "none" };
	constexpr std::uint32_t kAnsUnreached = 6, kAnsNone = 7;

	std::string Group(const Light& L)
	{
		if (L.category == "window-beam" || L.aimed)
			return "excluded";
		if (L.category == "fill" || L.category == "fixture-shadow" || L.category == "window-fill")
			return "fill";
		return "lamp";
	}
	const json* FindObj(const json& j, const std::string& a_key)
	{
		if (!j.is_object())
			return nullptr;
		for (auto it = j.begin(); it != j.end(); ++it) {
			if (it.key() == a_key)
				return &it.value();
			if (const json* r = FindObj(it.value(), a_key))
				return r;
		}
		return nullptr;
	}
	struct Plane
	{
		std::string id;
		std::uint32_t index = 0, ref = 0xFFFFFFFFu, rect[4]{};
		std::uint64_t offset = 0;
	};
	struct Arm
	{
		json job;
		std::vector<Plane> planes;
		std::vector<std::uint32_t> data;  // all records
		bool Load(const fs::path& a_dir)
		{
			json pj;
			if (!LoadJson(a_dir / "job.json", job) || !LoadJson(a_dir / "planes.json", pj))
				return false;
			std::ifstream in(a_dir / "planes.bin", std::ios::binary | std::ios::ate);
			if (!in)
				return false;
			const auto bytes = static_cast<std::size_t>(in.tellg());
			data.resize(bytes / 4);
			in.seekg(0);
			in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(bytes));
			for (const auto& p : pj["planes"]) {
				Plane q;
				q.id = p.value("id", "");
				q.index = p.value("index", 0u);
				for (int c = 0; c < 4; ++c)
					q.rect[c] = p["rect"][c].get<std::uint32_t>();
				q.offset = p.value("offset", std::uint64_t(0)) / 4;
				q.ref = job["lights"][q.index].value("ref", 0xFFFFFFFFu);
				planes.push_back(q);
			}
			return true;
		}
		/// The record of plane a_p at pixel (x, y); 0xFFFFFFFF outside its rect.
		std::uint32_t At(const Plane& a_p, std::uint32_t x, std::uint32_t y) const
		{
			if (x < a_p.rect[0] || y < a_p.rect[1] || x >= a_p.rect[2] || y >= a_p.rect[3])
				return 0xFFFFFFFFu;
			return data[a_p.offset + static_cast<std::size_t>(y - a_p.rect[1]) * (a_p.rect[2] - a_p.rect[0]) + (x - a_p.rect[0])];
		}
	};
	inline std::uint32_t Ans(std::uint32_t r) { return (r >> 8) & 7u; }
	inline double F(std::uint32_t r) { return (r & 0xFFu) / 254.0; }
	inline double C(std::uint32_t r) { return HalfToFloat(static_cast<std::uint16_t>(r >> 16)); }
	inline bool WordZero(std::uint32_t r) { return ((r >> 8) & 8u) != 0u; }
	inline bool Usable(std::uint32_t r) { return r != 0xFFFFFFFFu && Ans(r) != kAnsNone && Ans(r) != kAnsUnreached; }

	struct Acc
	{
		double c = 0, s = 0, a = 0;  // sum C, sum C (shown - ref), sum C |shown - ref|
		std::uint64_t n = 0;
		void Add(double a_c, double a_d)
		{
			c += a_c;
			s += a_c * a_d;
			a += a_c * std::fabs(a_d);
			++n;
		}
		json J() const { return { { "samples", n }, { "C", c }, { "signed", c > 0 ? s / c : 0.0 }, { "abs", c > 0 ? a / c : 0.0 } }; }
	};

	bool LoadPair(Pair& P, const fs::path& a_pair, const fs::path& a_ref, const fs::path& a_depth)
	{
		if (!P.Load(a_pair, a_ref)) {
			std::printf("FAILED %s\n", P.error.c_str());
			return false;
		}
		if (!a_depth.empty()) {
			P.depth = LoadDump(a_depth, "DepthMask");
			if (!P.depth.ok) {
				std::printf("FAILED: DepthMask under %s\n", a_depth.string().c_str());
				return false;
			}
		}
		return true;
	}

	// ------------------------------------------------------------------------------------------------------------------------------- job
	int Job(int argc, char** argv)
	{
		if (argc < 10) {
			std::printf("usage: r6gate job <pair> <ref> <depth dir> <old|r6> <stats A dir> <src root> <consumer dir> <out dir> [--shw 0|1] [--fills-off 0|1] [--uword 1|2] [--window N] [--answers 0|1] [--spot-planes 0|1] [--beams-engine 0|1] [--only <category | id prefix>] [--cones <job.json>]\n");
			return 2;
		}
		const fs::path pairDir = argv[2], refDir = argv[3], depthDir = argv[4], statsA = argv[6], srcRoot = argv[7], consumerDir = argv[8], out = argv[9];
		const std::string arm = argv[5];
		auto arg = [&](const char* k, const char* d) { for (int i = 10; i + 1 < argc; ++i) if (std::string(argv[i]) == k) return std::string(argv[i + 1]); return std::string(d); };
		const bool r6 = arm == "r6", shw = arg("--shw", "0") == "1", fillsOff = arg("--fills-off", "0") == "1";  // (r6-fix) Fill Lights Without RT Shadows
		const std::uint32_t uword = static_cast<std::uint32_t>(std::stoul(arg("--uword", "1")));  // (r6-fix) the U of a light with a word: 1 (54l) or 2 (54q: the ratio unless it has an engine map)
		// (55c) --answers 1: the tags, words and mask channels as RayTracingR6::Producer::AnswerOf gives them: no engine-map bit, a spot answered through its
		// mask channel (word 2) with its cone, a light of the group alone with source 0, a light neither holds with word 0.
		// --only: that light, or the lights of that category, alone (their own flicker: g3). --cones: an old arm's spots answered through their mask channel
		// too, as the game does indoors (R3), with the cones of a job made by --answers 1. The census
		// names no table entry for a spot: "oldSource" beside its cone does (its slot id in the old arm's PointSources).
		const std::string only = arg("--only", "");
		json cones;
		if (const std::string file = arg("--cones", ""); !file.empty() && !LoadJson(file, cones)) {
			std::printf("FAILED: --cones %s\n", file.c_str());
			return 1;
		}
		// --beams-engine 1: the window beams keep the engine's mask (as the arms made before --answers), so that flicker is compared on the same lights.
		const bool beamsEngine = arg("--beams-engine", "0") == "1";
		// --spot-planes 1: every spot gets a plane over the whole picture (for `cone`; not for g1 - g3).
		const bool spotPlanes = arg("--spot-planes", "0") == "1";
		const bool answers = r6 && arg("--answers", "0") == "1";
		Pair P;
		if (!LoadPair(P, pairDir, refDir, depthDir))
			return 1;
		json census, selection, meta, r6map, statsJ;
		LoadJson(pairDir / "lights" / "census.json", census);
		LoadJson(pairDir / "lights" / "selection.json", selection);
		LoadJson(pairDir / "meta.json", meta);
		LoadJson(statsA / "stats.json", statsJ);
		if (r6 && !LoadJson(statsA / "r6map.json", r6map)) {
			std::printf("FAILED: %s\\r6map.json\n", statsA.string().c_str());
			return 1;
		}
		struct Cen
		{
			std::uint32_t llf = 0;
			int shadowIndex = -1, rtSource = -1, buffer = -1;
			std::string kind, category;
			bool shadow = false;
		};
		std::map<std::string, Cen> cen;
		for (const auto& l : census["lights"]) {
			Cen c;
			c.llf = l.contains("flags") ? l["flags"].value("llf", 0u) : 0u;
			c.shadowIndex = l.contains("shadowIndex") && l["shadowIndex"].is_number() ? l["shadowIndex"].get<int>() : -1;
			c.rtSource = l.contains("rtSource") && l["rtSource"].is_number() ? l["rtSource"].get<int>() : -1;
			c.buffer = l.value("bufferIndex", -1);
			c.kind = l.value("kind", "");
			c.category = l.value("category", "");
			c.shadow = l.value("shadow", false);
			cen[l.value("id", "")] = c;
		}
		std::map<std::string, std::uint32_t> lastTag;
		for (const auto& s : selection["lights"]) {
			std::string id = s.value("stableId", "");
			std::transform(id.begin(), id.end(), id.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
			if (s.value("tagged", false))
				lastTag[id] = s.value("lastTag", 0u);
		}
		// The selector's frame-wide tag flags (SSPLS non-RT + contact, water bed) as the game set them: from the recorded tags.
		std::uint32_t tagFlags = 0;
		bool tagFlagsKnown = false;
		for (const auto& [id, t] : lastTag)
			if ((t & 0x7Fu) && !tagFlagsKnown) {
				tagFlags = t & ((1u << 11) | (1u << 12) | (0xFFu << 16));
				tagFlagsKnown = true;
			}
		double wfs = 1.0;
		if (const json* w = FindObj(meta, "PointWindowFillStrength"); w && w->is_number())
			wfs = w->get<double>();
		const std::uint32_t windowCode = static_cast<std::uint32_t>(std::clamp(std::lround((1.0 - std::clamp(wfs, 0.0, 1.0)) * 7.0), 0l, 7l));
		const std::uint32_t windowBits = ((windowCode & 1u) ? (1u << 7) : 0u) | ((windowCode & 2u) ? (1u << 9) : 0u) | ((windowCode & 4u) ? (1u << 31) : 0u);
		bool interior = true;
		if (census.contains("scene") && census["scene"].contains("cell"))
			interior = census["scene"]["cell"].value("interior", true);

		json job;
		job["out"] = out.string();
		job["srcRoot"] = srcRoot.string();
		job["consumerDir"] = consumerDir.string();
		job["defines"] = "DEFERRED,RT_POINT_SHADOWS,VISIBILITY_CONTRACT,ISL";
		job["strictFlags"] = 32u;  // the contract arm (Visibility Rules = New); no Own-RT-Only / hair bits matter for a prepass surface
		job["r6"] = r6;
		job["wordsOn"] = r6;
		job["maskRatio"] = answers;
		job["window"] = std::stoi(arg("--window", "16"));
		job["camera"] = { P.src.camera[0], P.src.camera[1], P.src.camera[2] };
		job["view"] = json::array();
		for (int r = 0; r < 3; ++r)
			job["view"].push_back({ P.s.view[r * 4 + 0], P.s.view[r * 4 + 1], P.s.view[r * 4 + 2] });
		if (const json* ll = FindObj(meta, "Linear Lighting"))
			job["linearLighting"] = { { "enableLinearLighting", ll->value("enableLinearLighting", 0) ? 1u : 0u }, { "lightGamma", ll->value("lightGamma", 1.0) },
				{ "lightMult", ll->value("lightMult", 1.0) }, { "pointLightMult", ll->value("pointLightMult", 1.0) } };
		if (r6) {
			const json& f = statsJ["files"]["PointBand"];
			job["band"] = { { "file", (statsA / "PointBand.u32").string() }, { "width", f.value("width", 0u) }, { "height", f.value("height", 0u) } };
		}
		// Lights: the uploaded ones in buffer order (LLF's list t35; lightList = identity).
		std::vector<std::pair<int, std::uint32_t>> order;
		for (std::uint32_t i = 0; i < P.s.lights.size(); ++i) {
			const auto it = cen.find(P.s.lights[i].id);
			if (it != cen.end() && it->second.buffer >= 0)
				order.emplace_back(it->second.buffer, i);
		}
		std::sort(order.begin(), order.end());
		std::uint32_t tagMismatch = 0, tagged = 0, covered = 0, words0 = 0, planesN = 0;
		std::uint64_t records = 0;
		job["lights"] = json::array();
		job["mask"] = json::array();
		for (const auto& [buf, li] : order) {
			const Light& L = P.s.lights[li];
			const Cen& c = cen[L.id];
			if (!only.empty() && L.category != only && L.id.rfind(only, 0) != 0)
				continue;
			json e;
			e["id"] = L.id;
			e["ref"] = li;
			e["category"] = L.category;
			e["group"] = Group(L);
			e["color"] = { L.color[0], L.color[1], L.color[2] };
			e["fade"] = L.fade;
			e["radius"] = L.radius;
			e["fadeZone"] = L.fadeZone;
			e["sizeBias"] = L.sizeBias;
			e["pos"] = { L.pos[0], L.pos[1], L.pos[2] };
			e["flags"] = c.llf;
			e["shadowIndex"] = c.shadowIndex >= 0 ? static_cast<std::uint32_t>(c.shadowIndex) : 255u;
			const bool spot = c.kind.find("spot") != std::string::npos, native = c.shadow;
			std::uint32_t tag = 0, word = 0;
			int source = -1;
			if (!r6) {
				source = c.rtSource;
				if (const auto t = lastTag.find(L.id); t != lastTag.end()) {
					tag = t->second;
					tagMismatch += (static_cast<int>(tag & 0x7Fu) - 1 != source && !(spot && (tag & 0x7Fu) == 0)) ? 1u : 0u;
				} else if (source >= 0) {
					tag = static_cast<std::uint32_t>(source + 1) | (native ? (1u << 8) : 0u) | tagFlags;  // a duplicate not in the selector's list
					++tagMismatch;
				}
			} else {
				const auto m = r6map["lights"].find(L.id);
				const int s = m != r6map["lights"].end() ? m->value("source", -1) : -1;
				const int g = m != r6map["lights"].end() ? m->value("group", -1) : -1;
				source = s;
				if (s >= 0) {
					if (!spot)
						tag = (static_cast<std::uint32_t>(s + 1) & 0x7Fu) | ((native && !answers) ? (1u << 8) : 0u) | tagFlags |
						      ((L.category == "window-fill" && !native) ? windowBits : 0u);
					else if (interior && native && c.shadowIndex >= 0 && c.shadowIndex < 4)
						tag = (static_cast<std::uint32_t>(s + 1) & 0x7Fu) << 24;
				}
				const bool cov = s >= 0 || g >= 0;
				covered += cov ? 1u : 0u;
				word = (shw && !cov) ? 0u : uword;  // RayTracing::R6ContractWord (no user exclusion: Player / Effects knobs on)
				// (r6-fix) Fill Lights Without RT Shadows: the producer excludes census fill / window-fill lights (not native, not spot): word 0.
				if (fillsOff && !native && !spot && (L.category == "fill" || L.category == "window-fill"))
					word = 0u;
				if (answers) {
					word = cov ? (spot ? 2u : 1u) : 0u;
					if (spot)
						tag = (cov && native && c.shadowIndex >= 0 && c.shadowIndex < 4) ? (static_cast<std::uint32_t>(s + 1) & 0x7Fu) << 24 | (1u << 15) : 0u;
					if (cov && native && c.shadowIndex >= 0 && c.shadowIndex < 4 && !(beamsEngine && L.category == "window-beam")) {
						json mask = { { "channel", c.shadowIndex }, { "pos", { L.pos[0], L.pos[1], L.pos[2] } }, { "source", s + 1 }, { "id", L.id } };
						if (spot)
							mask["cone"] = (*m)["cone"];
						job["mask"].push_back(mask);
					}
				}
				words0 += word == 0u ? 1u : 0u;
			}
			tagged += (tag & (0x7Fu | (0x7Fu << 24))) ? 1u : 0u;
			e["tag"] = tag;
			e["word"] = word;
			e["source"] = source;
			// PointMaskCS: an interior engine shadow light (channel < 4) with a traced source; omni only (a spot keeps the engine's channel, report)
			if (!answers && native && interior && c.shadowIndex >= 0 && c.shadowIndex < 4 && source >= 0 && !spot)
				job["mask"].push_back({ { "channel", c.shadowIndex }, { "pos", { L.pos[0], L.pos[1], L.pos[2] } }, { "source", source + 1 }, { "id", L.id } });
			if (!r6 && native && interior && spot && cones.contains("mask"))
				for (const auto& m : cones["mask"])
					if (m.value("id", "") == L.id && m.contains("cone") && m.value("oldSource", 0) > 0)
						job["mask"].push_back({ { "channel", c.shadowIndex }, { "pos", m["pos"] }, { "source", m["oldSource"] }, { "id", L.id }, { "cone", m["cone"] } });
			// The plane rect: the reference's rect of the light (weighted lights only); else none.
			const auto rp = P.refPoints.find(li);
			const auto rl = P.refLight.find(static_cast<int>(li));
			if (spotPlanes) {
				e["rect"] = { 0u, 0u, spot ? P.W : 0u, spot ? P.H : 0u };
				if (spot) {
					records += static_cast<std::uint64_t>(P.W) * P.H;
					++planesN;
				}
			} else if (rp != P.refPoints.end() && rl != P.refLight.end() && rl->second.value("weighted", false)) {
				e["rect"] = { rp->second.rect[0], rp->second.rect[1], rp->second.rect[2], rp->second.rect[3] };
				records += static_cast<std::uint64_t>(rp->second.rect[2] - rp->second.rect[0]) * (rp->second.rect[3] - rp->second.rect[1]);
				++planesN;
			} else
				e["rect"] = { 0, 0, 0, 0 };
			job["lights"].push_back(e);
		}
		// The G-buffer normal transform: screfrender's decode (the same view rows) vs the depth normal over a pixel lattice.
		double agree = 0;
		std::uint64_t probes = 0;
		for (std::uint32_t y = 7; y < P.H; y += 16)
			for (std::uint32_t x = 7; x < P.W; x += 16) {
				const std::size_t i = static_cast<std::size_t>(y) * P.W + x;
				const float* n = &P.screen.normalWS[i * 3];
				if (n[0] * n[0] + n[1] * n[1] + n[2] * n[2] < 0.5f)
					continue;
				const Pair::Geo g = P.Geometry(P.src.pointConstants, x, y, i);
				if (!g.ok && g.dist <= 0)
					continue;
				agree += g.N[0] * n[0] + g.N[1] * n[1] + g.N[2] * n[2];
				++probes;
			}
		fs::create_directories(out);
		std::ofstream(out / "job.json") << job.dump(1);
		std::printf("job %s %s: %zu lights (%u tagged, %u planes, %.1f M records = %.2f GB), mask channels %zu, %s; normal check: mean cos(G-buffer, depth) %.3f over %llu probes; "
		            "tag flags %08X (%s), window code %u\n",
			pairDir.filename().string().c_str(), arm.c_str(), order.size(), tagged, planesN, records / 1e6, records * 4.0 / 1e9, job["mask"].size(),
			r6 ? std::format("covered {} / words 0: {}", covered, words0).c_str() : std::format("OLD tag mismatches vs census rtSource: {}", tagMismatch).c_str(),
			probes ? agree / probes : 0.0, static_cast<unsigned long long>(probes), tagFlags, tagFlagsKnown ? "recorded" : "none recorded", windowCode);
		return 0;
	}

	// ------------------------------------------------------------------------------------------------------------------------------- G1
	int G1(int argc, char** argv)
	{
		if (argc < 7) {
			std::printf("usage: r6gate g1 <pair> <ref> <depth dir> <arm dir> <out.json>\n");
			return 2;
		}
		Pair P;
		if (!LoadPair(P, argv[2], argv[3], argv[4]))
			return 1;
		Arm A;
		if (!A.Load(argv[5])) {
			std::printf("FAILED: arm %s (job / planes)\n", argv[5]);
			return 1;
		}
		const std::size_t n = P.n;
		// per pixel, per group (0 lamp, 1 fill): sum C, sum C f, sum C ref
		std::vector<double> pc[2], ps[2], pr[2];
		for (int g = 0; g < 2; ++g) {
			pc[g].assign(n, 0.0);
			ps[g].assign(n, 0.0);
			pr[g].assign(n, 0.0);
		}
		std::map<std::string, Acc> byAns[2], byStratum[2], byClsSample[2];
		std::map<std::string, Acc> perLight;
		double unrefC[2] = { 0, 0 }, refC[2] = { 0, 0 };
		std::uint64_t backDisagree = 0, backSamples = 0;
		std::vector<float> depthN;  // per pixel the depth normal (3), lazily
		depthN.assign(n * 3, 0.0f);
		std::vector<std::uint8_t> haveN(n, 0);
		std::vector<float> posP(n * 3, 0.0f);
		for (const Plane& pl : A.planes) {
			if (pl.ref >= P.s.lights.size())
				continue;
			const Light& L = P.s.lights[pl.ref];
			const std::string grp = Group(L);
			if (grp == "excluded")
				continue;
			const int gi = grp == "lamp" ? 0 : 1;
			const auto rp = P.refPoints.find(pl.ref);
			if (rp == P.refPoints.end())
				continue;
			const LightVis& lv = rp->second;
			const auto bp = P.backPoints.find(pl.ref);
			const std::uint32_t rwid = lv.rect[2] - lv.rect[0];
			const double lp[3] = { L.pos[0] - P.src.camera[0], L.pos[1] - P.src.camera[1], L.pos[2] - P.src.camera[2] };
			for (std::uint32_t y = lv.rect[1]; y < lv.rect[3]; ++y)
				for (std::uint32_t x = lv.rect[0]; x < lv.rect[2]; ++x) {
					const std::size_t i = static_cast<std::size_t>(y) * P.W + x;
					if (!P.Graded(i))
						continue;
					const std::uint32_t r = A.At(pl, x, y);
					if (!Usable(r))
						continue;
					const double c = C(r);
					if (!(c > 0.0))
						continue;
					const std::size_t k = static_cast<std::size_t>(y - lv.rect[1]) * rwid + (x - lv.rect[0]);
					const double ref = lv.v[k];
					const bool refBack = bp != P.backPoints.end() && k < bp->second.v.size() && bp->second.v[k] > 0.5f;
					++backSamples;
					backDisagree += refBack ? 1u : 0u;  // C > 0 (shading N.L > 0) where the reference calls the pixel back-facing: same normal, should be ~0
					if (ref < 0) {
						unrefC[gi] += c;
						continue;
					}
					refC[gi] += c;
					const double f = F(r), d = f - ref;
					pc[gi][i] += c;
					ps[gi][i] += c * f;
					pr[gi][i] += c * ref;
					byAns[gi][kAnsNames[Ans(r)] + std::string(WordZero(r) ? "+U0" : "")].Add(c, d);
					byClsSample[gi][kClsNames[std::min<int>(P.cls[i], 11)]].Add(c, d);
					perLight[L.id].Add(c, d);
					// the stratum: the depth normal toward the light, or away (the shading normal faces it: C > 0)
					if (!haveN[i]) {
						const Pair::Geo g = P.Geometry(P.src.pointConstants, x, y, i);
						for (int q = 0; q < 3; ++q) {
							depthN[i * 3 + q] = static_cast<float>(g.N[q]);
							posP[i * 3 + q] = static_cast<float>(g.P[q]);
						}
						haveN[i] = 1;
					}
					double ndl = 0;
					for (int q = 0; q < 3; ++q)
						ndl += depthN[i * 3 + q] * (lp[q] - posP[i * 3 + q]);
					byStratum[gi][ndl > 0 ? "depth-front" : "depth-back-shading-front"].Add(c, d);
				}
		}
		json res;
		res["arm"] = argv[5];
		res["backFacingDisagreement"] = { { "samples", backSamples }, { "refBackWithC>0", backDisagree } };
		for (int gi = 0; gi < 2; ++gi) {
			const char* gname = gi == 0 ? "lamp" : "fill";
			json g;
			// per receiver class, per pixel (summed diffuse): signed and absolute error normalised by sum C, and the C-weighted share of pixels
			// whose normalised error is above +0.2 (bright) / below -0.2 (dark).
			struct PixAcc
			{
				double c = 0, s = 0, a = 0, bright = 0, dark = 0;
				std::uint64_t n = 0;
			};
			std::map<std::string, PixAcc> cls;
			PixAcc all;
			for (std::size_t i = 0; i < n; ++i) {
				if (!(pc[gi][i] > 0))
					continue;
				const double e = (ps[gi][i] - pr[gi][i]) / pc[gi][i];
				for (PixAcc* p : { &cls[kClsNames[std::min<int>(P.cls[i], 11)]], &all }) {
					p->c += pc[gi][i];
					p->s += ps[gi][i] - pr[gi][i];
					p->a += std::fabs(ps[gi][i] - pr[gi][i]);
					p->bright += e > 0.2 ? pc[gi][i] : 0.0;
					p->dark += e < -0.2 ? pc[gi][i] : 0.0;
					++p->n;
				}
			}
			auto pj = [](const PixAcc& p) {
				return json{ { "pixels", p.n }, { "C", p.c }, { "signed", p.c > 0 ? p.s / p.c : 0.0 }, { "abs", p.c > 0 ? p.a / p.c : 0.0 },
					{ "brightShare", p.c > 0 ? p.bright / p.c : 0.0 }, { "darkShare", p.c > 0 ? p.dark / p.c : 0.0 } };
			};
			g["all"] = pj(all);
			for (const auto& [k, v] : cls)
				g["byClass"][k] = pj(v);
			for (const auto& [k, v] : byAns[gi])
				g["byAnswer"][k] = v.J();
			for (const auto& [k, v] : byStratum[gi])
				g["byStratum"][k] = v.J();
			g["unreferencedCShare"] = (refC[gi] + unrefC[gi]) > 0 ? unrefC[gi] / (refC[gi] + unrefC[gi]) : 0.0;
			res[gname] = g;
		}
		std::vector<std::pair<double, std::string>> worst;
		for (const auto& [id, a] : perLight)
			worst.emplace_back(a.s, id);
		std::sort(worst.begin(), worst.end(), [](const auto& a, const auto& b) { return std::fabs(a.first) > std::fabs(b.first); });
		for (std::size_t k = 0; k < std::min<std::size_t>(8, worst.size()); ++k) {
			const auto& a = perLight[worst[k].second];
			std::string cat;
			for (const auto& L : P.s.lights)
				if (L.id == worst[k].second)
					cat = L.category;
			res["topLights"].push_back({ { "id", worst[k].second }, { "category", cat }, { "C", a.c }, { "signed", a.c > 0 ? a.s / a.c : 0.0 }, { "signedMass", a.s } });
		}
		std::ofstream(argv[6]) << res.dump(1);
		const auto& L0 = res["lamp"]["all"];
		std::printf("G1 %s: lamps signed %+.4f abs %.4f bright %.4f dark %.4f | fills signed %+.4f | backfacing disagreement %llu / %llu\n", argv[5],
			L0.value("signed", 0.0), L0.value("abs", 0.0), L0.value("brightShare", 0.0), L0.value("darkShare", 0.0), res["fill"]["all"].value("signed", 0.0),
			static_cast<unsigned long long>(backDisagree), static_cast<unsigned long long>(backSamples));
		return 0;
	}

	// ------------------------------------------------------------------------------------------------------------------------------- G2
	int G2(int argc, char** argv)
	{
		if (argc < 8) {
			std::printf("usage: r6gate g2 <pair> <ref> <depth dir> <old arm dir> <new arm dir> <out.json>\n");
			return 2;
		}
		Pair P;
		if (!LoadPair(P, argv[2], argv[3], argv[4]))
			return 1;
		Arm O, N;
		if (!O.Load(argv[5]) || !N.Load(argv[6])) {
			std::printf("FAILED: arms\n");
			return 1;
		}
		std::map<std::string, const Plane*> nByRef;
		for (const auto& p : N.planes)
			nByRef[p.id] = &p;
		struct Cnt
		{
			std::uint64_t n = 0;
			double c = 0;
			void Add(double a_c)
			{
				++n;
				c += a_c;
			}
			json J(double a_den, double a_denN = 0) const { return { { "samples", n }, { "C", c }, { "share", a_den > 0 ? c / a_den : 0.0 }, { "sampleShare", a_denN > 0 ? n / a_denN : 0.0 } }; }
		};
		Cnt base[2], viol[2], rbase[2], rev[2];
		// (r6-fix diag) R6GATE_G2_MASK=<file>: an 8-bit W x H mask of the lamp violation pixels (any light) for the shape of the leak.
		std::vector<std::uint8_t> vmask;
		char maskPath[512]{};
		const bool wantMask = GetEnvironmentVariableA("R6GATE_G2_MASK", maskPath, sizeof(maskPath)) > 0;
		if (wantMask)
			vmask.assign(static_cast<std::size_t>(P.W) * P.H, 0);
		std::map<std::string, Cnt> vMech[2], rMech[2], vLight, rLight;
		for (const Plane& po : O.planes) {
			const auto it = nByRef.find(po.id);
			if (it == nByRef.end() || po.ref >= P.s.lights.size())
				continue;
			const Plane& pn = *it->second;
			const Light& L = P.s.lights[po.ref];
			const std::string grp = Group(L);
			if (grp == "excluded")
				continue;
			const int gi = grp == "lamp" ? 0 : 1;
			const auto rp = P.refPoints.find(po.ref);
			if (rp == P.refPoints.end())
				continue;
			const LightVis& lv = rp->second;
			const std::uint32_t rwid = lv.rect[2] - lv.rect[0];
			for (std::uint32_t y = lv.rect[1]; y < lv.rect[3]; ++y)
				for (std::uint32_t x = lv.rect[0]; x < lv.rect[2]; ++x) {
					const std::size_t i = static_cast<std::size_t>(y) * P.W + x;
					if (!P.Graded(i))
						continue;
					const std::uint32_t ro = O.At(po, x, y), rn = N.At(pn, x, y);
					if (!Usable(ro) || !Usable(rn))
						continue;
					const double c = C(rn);
					const double ref = lv.v[static_cast<std::size_t>(y - lv.rect[1]) * rwid + (x - lv.rect[0])];
					if (!(c > 0) || ref < 0)
						continue;
					const double fo = F(ro), fn = F(rn);
					const std::string mech = std::string(kAnsNames[Ans(rn)]) + (WordZero(rn) ? "+U0" : "") + " (old " + kAnsNames[Ans(ro)] + ")";
					if (fo < 0.5 && ref < 0.5) {
						base[gi].Add(c);
						if (fn > 0.9) {
							viol[gi].Add(c);
							vMech[gi][mech].Add(c);
							if (gi == 0)
								vLight[L.id + " " + L.category].Add(c);
							if (gi == 0 && wantMask)
								vmask[i] = 255;
						}
					}
					if (fo > 0.5 && ref > 0.5) {
						rbase[gi].Add(c);
						if (fn < 0.1) {
							rev[gi].Add(c);
							if (gi == 0 && wantMask && !vmask[i])
								vmask[i] = 128;  // (r6-fix diag) a reverse pixel
							rMech[gi][mech].Add(c);
							if (gi == 0)
								rLight[L.id + " " + L.category].Add(c);
						}
					}
				}
		}
		json res;
		res["old"] = argv[5];
		res["new"] = argv[6];
		for (int gi = 0; gi < 2; ++gi) {
			json g;
			g["oldDarkRefDark"] = base[gi].J(base[gi].c);
			g["violations"] = viol[gi].J(base[gi].c, static_cast<double>(base[gi].n));
			for (const auto& [k, v] : vMech[gi])
				g["violationsByMechanism"][k] = v.J(base[gi].c, static_cast<double>(base[gi].n));
			g["oldLitRefLit"] = rbase[gi].J(rbase[gi].c);
			g["reverse"] = rev[gi].J(rbase[gi].c, static_cast<double>(rbase[gi].n));
			for (const auto& [k, v] : rMech[gi])
				g["reverseByMechanism"][k] = v.J(rbase[gi].c, static_cast<double>(rbase[gi].n));
			res[gi == 0 ? "lamp" : "fill"] = g;
		}
		auto top = [](const std::map<std::string, Cnt>& m, double den) {
			std::vector<std::pair<double, std::string>> v;
			for (const auto& [k, c] : m)
				v.emplace_back(c.c, k);
			std::sort(v.rbegin(), v.rend());
			json a = json::array();
			for (std::size_t k = 0; k < std::min<std::size_t>(8, v.size()); ++k)
				a.push_back({ { "light", v[k].second }, { "share", den > 0 ? v[k].first / den : 0.0 }, { "samples", m.at(v[k].second).n } });
			return a;
		};
		res["lamp"]["topViolatingLights"] = top(vLight, base[0].c);
		if (wantMask) {
			std::ofstream f(maskPath, std::ios::binary);
			f << "P5\n" << P.W << " " << P.H << "\n255\n";
			f.write(reinterpret_cast<const char*>(vmask.data()), static_cast<std::streamsize>(vmask.size()));
		}
		res["lamp"]["topReverseLights"] = top(rLight, rbase[0].c);
		std::ofstream(argv[7]) << res.dump(1);
		std::printf("G2 %s vs %s: lamps violations %.4f of C (%llu samples) reverse %.4f (%llu) | fills violations %.4f reverse %.4f\n", argv[6], argv[5],
			base[0].c > 0 ? viol[0].c / base[0].c : 0.0, static_cast<unsigned long long>(viol[0].n), rbase[0].c > 0 ? rev[0].c / rbase[0].c : 0.0,
			static_cast<unsigned long long>(rev[0].n), base[1].c > 0 ? viol[1].c / base[1].c : 0.0, rbase[1].c > 0 ? rev[1].c / rbase[1].c : 0.0);
		return 0;
	}

	// ------------------------------------------------------------------------------------------------------------------------------- G3
	int G3(int argc, char** argv)
	{
		if (argc < 7) {
			std::printf("usage: r6gate g3 <pair> <ref> <base arm dir> <new arm dir> <out.json>\n");
			return 2;
		}
		Pair P;
		if (!LoadPair(P, argv[2], argv[3], ""))
			return 1;
		auto rd = [&](const fs::path& d, const char* f) {
			std::vector<float> v;
			ReadAllT(d / f, v);
			return v;
		};
		json res;
		res["base"] = argv[4];
		res["new"] = argv[5];
		std::vector<float> wB = rd(argv[4], "sums_last.f32x4"), wN = rd(argv[5], "sums_last.f32x4");
		for (int a = 0; a < 2; ++a) {
			const fs::path d = argv[4 + a];
			const auto sd = rd(d, "g3_sd.f32"), fl = rd(d, "g3_flicker.f32");
			const auto& w = a == 0 ? wB : wN;
			if (sd.size() != P.n || fl.size() != P.n || w.size() != P.n * 4) {
				std::printf("FAILED: %s G3 files missing or of another size\n", d.string().c_str());
				return 1;
			}
			std::map<std::string, std::vector<std::pair<float, float>>> byCls;  // (sd, weight)
			std::map<std::string, std::array<double, 4>> acc;  // sum w, sum w sd, sum w flicker, sum w [sd > 0.02]
			for (std::size_t i = 0; i < P.n; ++i) {
				if (!P.Graded(i) || sd[i] < 0)
					continue;
				const double ww = 0.5 * (wB[i * 4 + 1] + wN[i * 4 + 1]);  // sum C: the same lights in both arms
				if (!(ww > 1e-6))
					continue;
				for (const std::string k : { std::string(kClsNames[std::min<int>(P.cls[i], 11)]), std::string("all") }) {
					auto& q = acc[k];
					q[0] += ww;
					q[1] += ww * sd[i];
					q[2] += ww * fl[i];
					q[3] += sd[i] > 0.02f ? ww : 0.0;
					byCls[k].emplace_back(sd[i], static_cast<float>(ww));
				}
			}
			json arm;
			for (auto& [k, v] : byCls) {
				std::sort(v.begin(), v.end());
				double tot = 0;
				for (const auto& e : v)
					tot += e.second;
				auto pct = [&](double p) {
					double run = 0;
					for (const auto& e : v) {
						run += e.second;
						if (run >= p * tot)
							return static_cast<double>(e.first);
					}
					return v.empty() ? 0.0 : static_cast<double>(v.back().first);
				};
				const auto& q = acc[k];
				arm[k] = { { "pixels", v.size() }, { "meanSd", q[1] / q[0] }, { "meanFlicker", q[2] / q[0] }, { "shareSdAbove0.02", q[3] / q[0] }, { "p95Sd", pct(0.95) }, { "p99Sd", pct(0.99) } };
			}
			res[a == 0 ? "baseArm" : "newArm"] = arm;
		}
		std::ofstream(argv[6]) << res.dump(1);
		std::printf("G3 %s: mean sd %.5f (base %.5f), p99 %.4f (base %.4f), flicker %.5f (base %.5f), share sd > 0.02 %.4f (base %.4f)\n", argv[5],
			res["newArm"]["all"].value("meanSd", 0.0), res["baseArm"]["all"].value("meanSd", 0.0), res["newArm"]["all"].value("p99Sd", 0.0),
			res["baseArm"]["all"].value("p99Sd", 0.0), res["newArm"]["all"].value("meanFlicker", 0.0), res["baseArm"]["all"].value("meanFlicker", 0.0),
			res["newArm"]["all"].value("shareSdAbove0.02", 0.0), res["baseArm"]["all"].value("shareSdAbove0.02", 0.0));
		return 0;
	}

	// ------------------------------------------------------------------------------------------------------------------------------- member
	/// The light that takes the group's ratio although the trace gave it no weight in that group: it is shown the shadow of other lights. By receiver class
	/// (an opaque character weighs lights its own way: skin and clothing are only an upper bound).
	int Member(int argc, char** argv)
	{
		if (argc < 7) {
			std::printf("usage: r6gate member <pair> <ref> <depth dir> <arm dir> <lampnormal.u32 | depth>\n");
			return 2;
		}
		Pair P;
		Arm A;
		if (!LoadPair(P, argv[2], argv[3], argv[4]) || !A.Load(argv[5]))
			return 1;
		std::vector<std::uint32_t> word;
		if (std::string(argv[6]) != "depth") {
			std::ifstream in(argv[6], std::ios::binary);
			word.resize(P.n);
			in.read(reinterpret_cast<char*>(word.data()), static_cast<std::streamsize>(word.size() * 4));
			if (!in) {
				std::printf("FAILED: %s\n", argv[6]);
				return 1;
			}
		}
		struct Sum
		{
			double all = 0, ratio = 0, outside = 0, none = 0;
		};
		std::map<std::string, Sum> by;
		for (const Plane& pl : A.planes) {
			if (pl.ref >= P.s.lights.size())
				continue;
			const Light& L = P.s.lights[pl.ref];
			for (std::uint32_t y = pl.rect[1]; y < pl.rect[3]; ++y)
				for (std::uint32_t x = pl.rect[0]; x < pl.rect[2]; ++x) {
					const std::size_t i = static_cast<std::size_t>(y) * P.W + x;
					const auto r = A.At(pl, x, y);
					if (!P.Graded(i) || !Usable(r) || !(C(r) > 0.0))
						continue;
					auto& s = by[kClsNames[std::min<int>(P.cls[i], 11)]];
					s.all += C(r);
					if (Ans(r) != 2u && Ans(r) != 3u)
						continue;
					s.ratio += C(r);
					const auto g = P.Geometry(P.src.pointConstants, x, y, i);
					double n[3] = { g.N[0], g.N[1], g.N[2] }, spread = 0.0, d = 0, x1 = 0;
					if (!word.empty()) {
						const std::uint32_t w = word[i];
						spread = 0.22;
						if (w >> 24) {  // Common/LampNormal.hlsli
							const double e[2] = { (w & 0xFFF) / 4095.0 * 2 - 1, ((w >> 12) & 0xFFF) / 4095.0 * 2 - 1 };
							n[0] = e[0], n[1] = e[1], n[2] = 1 - std::fabs(e[0]) - std::fabs(e[1]);
							const double t = std::clamp(-n[2], 0.0, 1.0);
							n[0] += n[0] >= 0 ? -t : t;
							n[1] += n[1] >= 0 ? -t : t;
							const double l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
							for (double& v : n)
								v /= l;
							spread = (w >> 24) / 127.5;
						} else
							s.none += C(r);
					}
					for (int k = 0; k < 3; ++k) {
						const double v = L.pos[k] - P.src.camera[k] - g.P[k];
						d += v * v;
						x1 += v * n[k];
					}
					x1 /= std::sqrt(d);
					double facing = std::max(x1, 0.0);
					if (spread > 0) {
						const double z = x1 / spread;
						facing = spread * 0.3989422804 * std::exp(-0.5 * z * z) + x1 * 0.5 * std::erfc(-z * 0.70710678);
					}
					s.outside += facing <= 1e-4 ? C(r) : 0.0;
				}
		}
		Sum t;
		for (const auto& [k, s] : by) {
			t.all += s.all, t.ratio += s.ratio, t.outside += s.outside, t.none += s.none;
			std::printf("  %-9s %6.2f%% of its light takes the ratio, %.4f%% without a weight in it; %.4f%% weighed by the depth normal alone\n", k.c_str(), 100 * s.ratio / std::max(s.all, 1e-9),
				100 * s.outside / std::max(s.all, 1e-9), 100 * s.none / std::max(s.all, 1e-9));
		}
		std::printf("MEMBER %s: %.2f%% of the light takes the ratio, %.4f%% without a weight in it, %.4f%% weighed by the depth normal alone\n", argv[5], 100 * t.ratio / t.all, 100 * t.outside / t.all,
			100 * t.none / t.all);
		return 0;
	}

	// ------------------------------------------------------------------------------------------------------------------------------- steps
	/// The shared ratio where the group's light changes by 8 times or more within the denoiser's reach (4 pixels): how wrong it is there against the
	/// reference, beside everywhere else (does a bright neighbour's shadow reach into a dim one's?).
	int Steps(int argc, char** argv)
	{
		if (argc < 6) {
			std::printf("usage: r6gate steps <pair> <ref> <depth dir> <arm dir>\n");
			return 2;
		}
		Pair P;
		Arm A;
		if (!LoadPair(P, argv[2], argv[3], argv[4]) || !A.Load(argv[5]))
			return 1;
		std::vector<float> c(P.n, 0.0f), shown(P.n, 0.0f), truth(P.n, 0.0f);  // over the lights that show the ratio and have a reference
		for (const Plane& pl : A.planes) {
			const auto rp = P.refPoints.find(pl.ref);
			if (pl.ref >= P.s.lights.size() || rp == P.refPoints.end() || Group(P.s.lights[pl.ref]) == "excluded")
				continue;
			const auto& v = rp->second;
			for (std::uint32_t y = v.rect[1]; y < v.rect[3]; ++y)
				for (std::uint32_t x = v.rect[0]; x < v.rect[2]; ++x) {
					const std::size_t i = static_cast<std::size_t>(y) * P.W + x;
					const auto r = A.At(pl, x, y);
					const double ref = v.v[static_cast<std::size_t>(y - v.rect[1]) * (v.rect[2] - v.rect[0]) + (x - v.rect[0])];
					if (!P.Graded(i) || !Usable(r) || (Ans(r) != 2u && Ans(r) != 3u) || ref < 0 || !(C(r) > 0.0))
						continue;
					c[i] += static_cast<float>(C(r));
					shown[i] += static_cast<float>(C(r) * F(r));
					truth[i] += static_cast<float>(C(r) * ref);
				}
		}
		double sum[2][4]{};
		std::size_t n[2]{};
		for (std::uint32_t y = 4; y + 4 < P.H; ++y)
			for (std::uint32_t x = 4; x + 4 < P.W; ++x) {
				const std::size_t i = static_cast<std::size_t>(y) * P.W + x;
				if (!(c[i] > 0.0f))
					continue;
				bool step = false;
				for (int dy = -4; dy <= 4 && !step; dy += 2)
					for (int dx = -4; dx <= 4 && !step; dx += 2)
						step = c[i + dx + static_cast<std::ptrdiff_t>(dy) * P.W] > 8.0f * c[i];
				auto& s = sum[step ? 1 : 0];
				++n[step ? 1 : 0];
				s[0] += c[i];
				s[1] += std::max(shown[i] - truth[i], 0.0f);
				s[2] += std::max(truth[i] - shown[i], 0.0f);
				s[3] += (truth[i] < 0.1f * c[i] && shown[i] > 0.5f * c[i]) ? c[i] : 0.0f;
			}
		for (int k = 0; k < 2; ++k)
			std::printf("STEPS %s: %zu pixels, %.3f%% of the ratio's light; too bright %.4f, too dark %.4f, lit though dark %.3f%% of it\n", k ? "beside a neighbour of 8 times the light" : "elsewhere", n[k],
				100 * sum[k][0] / std::max(sum[0][0] + sum[1][0], 1e-9), sum[k][1] / std::max(sum[k][0], 1e-9), sum[k][2] / std::max(sum[k][0], 1e-9), 100 * sum[k][3] / std::max(sum[k][0], 1e-9));
		return 0;
	}

	// ------------------------------------------------------------------------------------------------------------------------------- cone
	/// How much light the picture takes from a spot outside its own cone (0 is right: Lighting knows the cone only from the shadow mask).
	int ConeCheck(int argc, char** argv)
	{
		if (argc < 7) {
			std::printf("usage: r6gate cone <pair> <ref> <depth dir> <arm dir (job --spot-planes 1)> <job.json made with --answers 1 (the cones)>\n");
			return 2;
		}
		Pair P;
		Arm A;
		json cones;
		if (!LoadPair(P, argv[2], argv[3], argv[4]) || !A.Load(argv[5]) || !LoadJson(argv[6], cones)) {
			std::printf("FAILED: inputs\n");
			return 1;
		}
		std::size_t spots = 0, wrong = 0;
		for (const Plane& p : A.planes) {
			const json* mask = nullptr;
			for (const auto& m : cones["mask"])
				if (m.value("id", "") == p.id && m.contains("cone") && m["cone"].is_array())
					mask = &m;
			if (!mask)
				continue;
			++spots;
			double axis[3], pos[3];
			for (int k = 0; k < 3; ++k) {
				axis[k] = (*mask)["cone"][k].get<double>();
				pos[k] = (*mask)["pos"][k].get<double>() - P.src.camera[k];
			}
			const double tan = (*mask)["cone"][3].get<double>();
			double inC = 0, inLit = 0, outC = 0, outLit = 0;
			std::uint64_t out = 0, outWrong = 0;
			for (std::uint32_t y = 0; y < P.H; ++y)
				for (std::uint32_t x = 0; x < P.W; ++x) {
					const auto r = A.At(p, x, y);
					const std::size_t i = static_cast<std::size_t>(y) * P.W + x;
					if (!Usable(r) || !(C(r) > 0.0))
						continue;
					const auto g = P.Geometry(P.src.pointConstants, x, y, i);
					double v[3], along = 0, d2 = 0;
					for (int k = 0; k < 3; ++k) {
						v[k] = g.P[k] - pos[k];
						along += v[k] * axis[k];
						d2 += v[k] * v[k];
					}
					const bool inside = along > 0 && std::sqrt(std::max(0.0, d2 - along * along)) < along * tan * 1.002;
					(inside ? inC : outC) += C(r);
					(inside ? inLit : outLit) += C(r) * F(r);
					if (!inside) {
						++out;
						outWrong += F(r) > 0.004;
					}
				}
			const bool bad = outWrong > 0;
			wrong += bad;
			std::printf("CONE %s %s: outside its cone %llu pixels, lit %llu (%.2f%% of the light it would give there); inside lit %.2f%%\n", bad ? "FAIL" : "ok  ", p.id.c_str(),
				static_cast<unsigned long long>(out), static_cast<unsigned long long>(outWrong), outC > 0 ? 100 * outLit / outC : 0.0, inC > 0 ? 100 * inLit / inC : 0.0);
		}
		std::printf("CONE: %zu spots, %zu light outside their cone\n", spots, wrong);
		return spots == 0 || wrong ? 1 : 0;
	}
}

int main(int argc, char** argv)
{
	const std::string cmd = argc > 1 ? argv[1] : "";
	if (cmd == "job")
		return gate::Job(argc, argv);
	if (cmd == "g1")
		return gate::G1(argc, argv);
	if (cmd == "g2")
		return gate::G2(argc, argv);
	if (cmd == "g3")
		return gate::G3(argc, argv);
	if (cmd == "steps")
		return gate::Steps(argc, argv);
	if (cmd == "member")
		return gate::Member(argc, argv);
	if (cmd == "cone")
		return gate::ConeCheck(argc, argv);
	std::printf("usage: r6gate job | g1 | g2 | g3 | member | steps | cone ... (see the header)\n");
	return 2;
}
