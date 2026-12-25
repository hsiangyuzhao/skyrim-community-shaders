// screfrender crosscheck: the reference vs the 53az outputs a fidelity pair recorded (gate 3; spec-s03 section 6). The 53az side is read
// from the pair's own files (backend\captures.jsonl outputs, backend\stream.bin's recorded ExecuteFrame for the slot -> light table); none
// of it feeds the reference. Never tuned toward 53az.
#include "common.h"
#include "render.h"

#pragma warning(push, 0)
#include <stb_image_write.h>
#pragma warning(pop)

using namespace ref;

namespace
{
	bool ReadAll(const fs::path& a_p, std::vector<std::uint8_t>& o)
	{
		std::ifstream in(a_p, std::ios::binary);
		if (!in)
			return false;
		o.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		return true;
	}

}

BackendSources ref::ReadBackendSources(const fs::path& a_pair)
{
	{  // (one block: the reader as it was in the comparison tool)
		BackendSources s;
		std::ifstream in(a_pair / "backend" / "stream.bin", std::ios::binary);
		char magic[8];
		std::uint32_t version = 0;
		in.read(magic, 8);
		in.read(reinterpret_cast<char*>(&version), 4);
		if (!in || std::memcmp(magic, "CSRTSTRM", 8) != 0 || version != 1) {
			s.error = "not a version-1 Backend stream";
			return s;
		}
		std::vector<std::uint8_t> last, payload;
		while (true) {
			std::uint16_t op = 0;
			std::uint64_t size = 0;
			if (!in.read(reinterpret_cast<char*>(&op), 2) || !in.read(reinterpret_cast<char*>(&size), 8))
				break;
			payload.resize(static_cast<std::size_t>(size));
			if (size && !in.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(size)))
				break;
			if (op == 14)  // RecOp::ExecuteFrame
				last = payload;
			if (op == 202) {  // RecOp::Capture: "outputs" marks the recorded frame
				if (payload.size() >= 4) {
					std::uint32_t n;
					std::memcpy(&n, payload.data(), 4);
					if (std::string(reinterpret_cast<const char*>(payload.data() + 4), std::min<std::size_t>(n, payload.size() - 4)) == "outputs")
						break;
				}
			}
		}
		if (last.empty()) {
			s.error = "no ExecuteFrame record";
			return s;
		}
		std::size_t p = 0;
		auto skip = [&](std::size_t n) { p += n; };
		auto u8 = [&]() { return last[p++]; };
		auto u32 = [&]() {
			std::uint32_t v;
			std::memcpy(&v, &last[p], 4);
			p += 4;
			return v;
		};
		auto u64 = [&]() {
			std::uint64_t v;
			std::memcpy(&v, &last[p], 8);
			p += 8;
			return v;
		};
		std::memcpy(s.sunConstants, &last[p], 52 * 4);  // (S0.4 round 3)
		skip(52 * 4);  // TraceConstants
		skip(8);       // render width, height
		for (double& c : s.camera) {
			std::memcpy(&c, &last[p], 8);
			p += 8;
		}
		skip(4 + 1 + 4 + 4 + 4 + 1 + 1 + 1 + 1 + 1 + 1 + 1);  // budget, validate, maxBuilds, cpu ms x2, deferWait, sun, charProbe, afterReady, reflectTags, materials, characterNormals
		skip(24);                                              // DebugToolsInput
		if (u8()) {                                            // instances: count, change mask, changed records (130 bytes)
			const std::uint32_t count = u32();
			std::size_t changed = 0;
			for (std::uint32_t i = 0; i < count; ++i)
				changed += (last[p + i / 8] >> (i % 8)) & 1;
			skip((count + 7) / 8 + changed * 130);
		}
		if (const auto kind = u8())  // skin draws: 53 bytes; (55c) from 54t on with their deformation versions (2) and the morph's bound (3)
			skip(static_cast<std::size_t>(u64()) * (kind == 1 ? 53 : (kind == 2 ? 69 : 73)));
		if (u8())
			skip(static_cast<std::size_t>(u64()) * 4);  // bones
		if (!u8()) {
			s.error = "the recorded frame has no point-light input";
			return s;
		}
		std::memcpy(s.pointConstants, &last[p], 52 * 4);  // (S0.4 round 3)
		skip(52 * 4);  // PointTraceConstants
		const std::uint32_t bytes = u32();
		for (std::uint32_t i = 0; i + 64 <= bytes; i += 64) {
			std::array<float, 16> g;
			std::memcpy(g.data(), &last[p + i], 64);
			s.gpu.push_back(g);
		}
		skip(bytes);
		s.scan = u32();
		s.ok = p <= last.size();
		return s;
	}
}

namespace
{

	struct Tex
	{
		std::vector<std::uint8_t> bytes;
		std::uint32_t rowBytes = 0;
		bool ok = false;
	};
	Tex Output(const fs::path& a_pair, const json& a_outputs, const char* a_name)
	{
		Tex t;
		for (const auto& r : a_outputs["resources"])
			if (r.value("name", std::string()) == a_name && r.contains("blob")) {
				t.ok = ReadAll(a_pair / r["blob"].get<std::string>(), t.bytes);
				t.rowBytes = r["desc"]["subresources"][0].value("rowBytes", 0u);
			}
		return t;
	}

	/// points_blocker.bin: per light, the closest fully blocking shape per pixel (fully shadowed pixels only), RLE of (value, count).
	struct LightBlockers
	{
		std::uint32_t rect[4]{};
		std::vector<std::uint32_t> v;
	};
	std::map<std::uint32_t, LightBlockers> ReadBlockers(const fs::path& a_file)
	{
		std::map<std::uint32_t, LightBlockers> m;
		std::ifstream in(a_file, std::ios::binary);
		std::uint32_t h[6];
		while (in.read(reinterpret_cast<char*>(h), sizeof(h))) {
			LightBlockers lb;
			std::memcpy(lb.rect, h + 1, 16);
			std::vector<std::uint32_t> runs(static_cast<std::size_t>(h[5]) * 2);
			in.read(reinterpret_cast<char*>(runs.data()), static_cast<std::streamsize>(runs.size() * 4));
			for (std::size_t k = 0; k + 1 < runs.size(); k += 2)
				lb.v.insert(lb.v.end(), runs[k + 1], runs[k]);
			m[h[0]] = std::move(lb);
		}
		return m;
	}
	std::uint32_t BlockerAt(const std::map<std::uint32_t, LightBlockers>& a_m, std::uint32_t a_light, std::uint32_t a_x, std::uint32_t a_y)
	{
		const auto it = a_m.find(a_light);
		if (it == a_m.end())
			return 0xFFFFFFFFu;
		const auto& r = it->second.rect;
		if (a_x < r[0] || a_x >= r[2] || a_y < r[1] || a_y >= r[3])
			return 0xFFFFFFFFu;
		const std::size_t k = static_cast<std::size_t>(a_y - r[1]) * (r[2] - r[0]) + (a_x - r[0]);
		return k < it->second.v.size() ? it->second.v[k] : 0xFFFFFFFFu;
	}

	/// Decodes the reference's points.bin into per-light visibility for its rect.
	struct LightVis
	{
		std::uint32_t rect[4]{};
		std::vector<float> v;
	};
	std::map<std::uint32_t, LightVis> ReadPoints(const fs::path& a_file)
	{
		std::map<std::uint32_t, LightVis> m;
		std::ifstream in(a_file, std::ios::binary);
		std::uint32_t h[6];
		while (in.read(reinterpret_cast<char*>(h), sizeof(h))) {
			LightVis lv;
			std::memcpy(lv.rect, h + 1, 16);
			std::vector<std::uint16_t> rle(static_cast<std::size_t>(h[5]) * 2);
			in.read(reinterpret_cast<char*>(rle.data()), static_cast<std::streamsize>(rle.size() * 2));
			lv.v.reserve(static_cast<std::size_t>(h[3] - h[1]) * (h[4] - h[2]));
			for (std::size_t k = 0; k + 1 < rle.size(); k += 2)
				lv.v.insert(lv.v.end(), static_cast<std::size_t>(rle[k + 1]) + 1, HalfToFloat(rle[k]));
			m[h[0]] = std::move(lv);
		}
		return m;
	}
}

int CrosscheckCommand(int, char** argv)
{
	const fs::path pair = argv[2], refDir = argv[3], out = argv[4];
	if (!fs::exists(refDir / "COMPLETE") || !fs::exists(refDir / "sun_backfacing.u8") || !fs::exists(refDir / "points_backfacing.bin")) {
		std::printf("FAILED: %s is not a complete reference run (COMPLETE / back-facing outputs missing)\n", refDir.string().c_str());
		return 1;
	}
	Scene s;
	std::string error;
	if (!LoadScene(pair, s, 0, error)) {
		std::printf("FAILED %s\n", error.c_str());
		return 1;
	}
	const std::uint32_t W = s.width, H = s.height;
	const std::size_t n = static_cast<std::size_t>(W) * H;
	json outputs;
	{
		std::ifstream in(pair / "backend" / "captures.jsonl");
		std::string line;
		while (std::getline(in, line)) {
			json j = json::parse(line);
			if (j.value("set", std::string()) == "outputs")
				outputs = j;
		}
	}
	if (outputs.is_null()) {
		std::printf("FAILED: no outputs capture\n");
		return 1;
	}
	std::vector<std::uint8_t> cls(n), match(n);
	std::vector<float> refSun(n);
	{
		std::ifstream(refDir / "receiver_class.u8", std::ios::binary).read(reinterpret_cast<char*>(cls.data()), static_cast<std::streamsize>(n));
		std::ifstream(refDir / "receiver_match.u8", std::ios::binary).read(reinterpret_cast<char*>(match.data()), static_cast<std::streamsize>(n));
		std::ifstream(refDir / "sun_vis.f32", std::ios::binary).read(reinterpret_cast<char*>(refSun.data()), static_cast<std::streamsize>(n * 4));
	}
	fs::create_directories(out);
	json report{ { "pair", s.name }, { "reference", refDir.string() } };
	// Disagreement image: red = 53az shadowed where the reference is lit (> 0.99), blue = 53az lit where the reference is shadowed (< 0.01),
	// grey = graded agreement, black = not graded (gap / sky / not lit by the light).
	auto writeMap = [&](const std::string& a_name, const std::vector<std::uint8_t>& a_state) {
		std::vector<std::uint8_t> rgb(n / 4 * 3);
		for (std::uint32_t y = 0; y < H / 2; ++y)
			for (std::uint32_t x = 0; x < W / 2; ++x) {
				const std::uint8_t st = a_state[static_cast<std::size_t>(y * 2) * W + x * 2];
				std::uint8_t* p = &rgb[(static_cast<std::size_t>(y) * (W / 2) + x) * 3];
				p[0] = st == 1 ? 255 : st == 3 ? 70 : 0;
				p[1] = st == 3 ? 70 : 0;
				p[2] = st == 2 ? 255 : st == 3 ? 70 : 0;
			}
		stbi_write_png((out / a_name).string().c_str(), static_cast<int>(W / 2), static_cast<int>(H / 2), 3, rgb.data(), static_cast<int>(W / 2 * 3));
	};
	auto graded = [&](std::size_t i) { return match[i] == 1 && cls[i] >= kClsSkin && cls[i] <= kClsWater; };
	struct Acc
	{
		double refSum = 0, prodSum = 0;
		std::uint64_t px = 0, prodShadowRefLit = 0, prodLitRefShadow = 0, refLit = 0, refShadow = 0;
	};
	auto accJson = [](const std::map<int, Acc>& a_m) {
		json j = json::object();
		for (const auto& [k, a] : a_m) {
			if (!a.px)
				continue;
			j[ClassName(k)] = { { "pixels", a.px }, { "meanReference", a.refSum / a.px }, { "mean53az", a.prodSum / a.px },
				{ "refFullyLit", a.refLit }, { "53azShadowedWhereRefFullyLit", a.prodShadowRefLit }, { "refFullyShadowed", a.refShadow },
				{ "53azLitWhereRefFullyShadowed", a.prodLitRefShadow } };
		}
		return j;
	};

	// ---- sun ----
	const Tex vis = Output(pair, outputs, "Visibility");
	const bool sunTraced = std::any_of(refSun.begin(), refSun.end(), [](float v) { return v >= 0; });
	if (vis.ok && sunTraced) {
		std::map<int, Acc> m;
		std::vector<std::uint8_t> state(n, 0);
		std::vector<std::uint8_t> sunBack(n, 0);
		std::ifstream(refDir / "sun_backfacing.u8", std::ios::binary).read(reinterpret_cast<char*>(sunBack.data()), static_cast<std::streamsize>(n));
		std::map<int, std::uint64_t> backByClass;
		for (std::uint32_t y = 0; y < H; ++y)
			for (std::uint32_t x = 0; x < W; ++x) {
				const std::size_t i = static_cast<std::size_t>(y) * W + x;
				if (!graded(i) || refSun[i] < 0)
					continue;
				if (sunBack[i]) {
					++backByClass[cls[i]];  // back-facing to the sun (G-buffer N.L <= 0): not graded
					continue;
				}
				const float prod = vis.bytes[static_cast<std::size_t>(y) * vis.rowBytes + x * 4] / 255.0f;  // r = visibility (53az TraceShadowsCS Output.x)
				auto& a = m[cls[i]];
				a.px++;
				a.refSum += refSun[i];
				a.prodSum += prod;
				state[i] = 3;
				if (refSun[i] > 0.99f) {
					a.refLit++;
					if (prod < 0.5f) {
						a.prodShadowRefLit++;
						state[i] = 1;
					}
				} else if (refSun[i] < 0.01f) {
					a.refShadow++;
					if (prod > 0.5f) {
						a.prodLitRefShadow++;
						state[i] = 2;
					}
				}
			}
		report["sun"] = accJson(m);
		json bb = json::object();
		for (const auto& [k, v] : backByClass)
			bb[ClassName(k)] = v;
		report["sunBackFacingNotGraded"] = bb;
		writeMap("sun_disagreement.png", state);
	} else
		report["sun"] = vis.ok ? "not traced by the reference (interior / no directional light)" : "Visibility not in the pair's outputs";

	// ---- point lights: 53az slot -> census light(s) by rtSource (production's own slot tag), position as a sanity check ----
	const Tex pvis = Output(pair, outputs, "PointVisibility"), pidx = Output(pair, outputs, "PointSources");
	const BackendSources src = ReadBackendSources(pair);
	json prov;
	LoadJson(refDir / "provenance.json", prov);
	if (pvis.ok && pidx.ok && src.ok) {
		std::map<int, json> refLight;
		if (prov.contains("lights"))
			for (const auto& l : prov["lights"])
				refLight[l.value("index", -1)] = l;
		// Every light carrying a slot's rtSource (several lights can share one slot: each is graded against the slot's value, reported
		// as "shared slot"); window beams (census rtSource -1) by position within 2 units.
		std::vector<std::vector<int>> slotLights(src.gpu.size());
		json slots = json::array();
		for (std::size_t k = 0; k < src.gpu.size(); ++k) {
			const auto& g = src.gpu[k];
			if (g[3] <= 0)
				continue;
			for (std::size_t j = 0; j < s.lights.size(); ++j)
				if (s.lights[j].rtSource == static_cast<int>(k))
					slotLights[k].push_back(static_cast<int>(j));
			std::string by = "rtSource";
			if (slotLights[k].empty())  // (minor 3, D5) a spot / beam light's mask-channel slot
				for (std::size_t j = 0; j < s.lights.size(); ++j)
					if (s.lights[j].rtMaskSource == static_cast<int>(k)) {
						slotLights[k].push_back(static_cast<int>(j));
						by = "rtMaskSource (minor 3)";
					}
			if (slotLights[k].empty()) {
				double best = 4.0;
				int li = -1;
				for (std::size_t j = 0; j < s.lights.size(); ++j) {
					if (s.lights[j].rtSource >= 0)
						continue;
					double d2 = 0;
					for (int c = 0; c < 3; ++c)
						d2 += (s.lights[j].pos[c] - (g[c] + src.camera[c])) * (s.lights[j].pos[c] - (g[c] + src.camera[c]));
					if (d2 < best) {
						best = d2;
						li = static_cast<int>(j);
					}
				}
				if (li >= 0)
					slotLights[k].push_back(li);
				by = li >= 0 ? "position (census rtSource -1)" : "unresolved";
			}
			std::uint32_t flags;
			std::memcpy(&flags, &g[12], 4);
			json lights = json::array();
			for (const int li : slotLights[k]) {
				const auto& L = s.lights[static_cast<std::size_t>(li)];
				double d2 = 0;
				for (int c = 0; c < 3; ++c)
					d2 += (L.pos[c] - (g[c] + src.camera[c])) * (L.pos[c] - (g[c] + src.camera[c]));
				const auto it = refLight.find(li);
				lights.push_back({ { "light", li }, { "name", L.name }, { "category", L.category }, { "positionOffset", std::sqrt(d2) },
					{ "inReference", it != refLight.end() && it->second.value("traced", false) && it->second.value("pixelsInRange", 0) > 0 },
					{ "wholeFrameZero", it != refLight.end() && it->second.value("wholeFrameZero", false) }, { "aimed", L.aimed } });
			}
			slots.push_back({ { "slot", k }, { "flags", flags }, { "resolvedBy", by }, { "shared", slotLights[k].size() > 1 }, { "lights", lights } });
		}
		report["slots"] = slots;
		const auto refPoints = ReadPoints(refDir / "points.bin");
		const auto aimPoints = ReadPoints(refDir / "points_aim.bin");
		const auto backPoints = ReadPoints(refDir / "points_backfacing.bin");
		const auto blockers = ReadBlockers(refDir / "points_blocker.bin");
		std::map<int, Acc> m, shared, bySlot, aimToLamp, aimToAim, beamToSource;
		struct Leak
		{
			std::uint64_t refZero = 0, lit = 0, wallZero = 0, wallLit = 0;
			std::map<int, std::uint64_t> byLight;
		};
		std::map<std::string, Leak> leak;
		constexpr double kWallExtent = 200.0;
		std::vector<std::int8_t> wallCache(s.shapes.size(), -1);
		auto isWall = [&](std::uint32_t a_shape) {
			if (wallCache[a_shape] < 0) {
				const Shape& sh = s.shapes[a_shape];
				float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
				for (std::uint32_t v = 0; v < sh.vertexCount; ++v)
					for (int c = 0; c < 3; ++c) {
						lo[c] = std::min(lo[c], s.positions[(sh.firstVertex + v) * 3 + c]);
						hi[c] = std::max(hi[c], s.positions[(sh.firstVertex + v) * 3 + c]);
					}
				const double ext = std::max({ hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2] });
				wallCache[a_shape] = (sh.cls == kClsStatic || sh.cls == kClsTerrain) && ext >= kWallExtent ? 1 : 0;
			}
			return wallCache[a_shape] == 1;
		};
		auto at = [](const LightVis& a_lv, std::uint32_t a_x, std::uint32_t a_y) {
			return a_lv.v[static_cast<std::size_t>(a_y - a_lv.rect[1]) * (a_lv.rect[2] - a_lv.rect[0]) + (a_x - a_lv.rect[0])];
		};
		std::vector<std::uint8_t> state(n, 0);
		std::map<std::string, std::uint64_t> cat;  // every (53az slot sample, light) on the frame lands in exactly one category
		for (std::uint32_t y = 0; y < H; ++y)
			for (std::uint32_t x = 0; x < W; ++x) {
				const std::size_t i = static_cast<std::size_t>(y) * W + x;
				const bool g = graded(i);
				for (int sl = 0; sl < 4; ++sl) {
					const std::uint32_t slotPlus1 = pidx.bytes[static_cast<std::size_t>(y) * pidx.rowBytes + x * 4 + sl] & 0x7Fu;
					if (slotPlus1 == 0)
						continue;
					if (!g) {
						++cat["not graded (receiver gap / unmatched / sky)"];
						continue;
					}
					if (slotPlus1 - 1 >= slotLights.size()) {
						++cat["slot beyond the recorded source table"];
						continue;
					}
					const auto& lights = slotLights[slotPlus1 - 1];
					if (lights.empty()) {
						++cat["unresolved slot (no census light by rtSource or position)"];
						continue;
					}
					const bool isShared = lights.size() > 1;
					// 53az PLVis: 1 = lit; < 1 = blocked (the value encodes the blocker distance), one ray per pixel and slot.
					const float prod = pvis.bytes[static_cast<std::size_t>(y) * pvis.rowBytes + x * 4 + sl] >= 255 ? 1.0f : 0.0f;
					for (const int li : lights) {
						const auto rl = refLight.find(li);
						const Light& Lc = s.lights[static_cast<std::size_t>(li)];
						auto it = refPoints.find(static_cast<std::uint32_t>(li));
						if (it == refPoints.end()) {
							++cat["resolved, light not in the reference's points.bin (not traced / no pixel in range)"];
							continue;
						}
						const auto& lv = it->second;
						if (x < lv.rect[0] || x >= lv.rect[2] || y < lv.rect[1] || y >= lv.rect[3]) {
							++cat["resolved, pixel outside the reference light's screen rect"];
							continue;
						}
						const float ref = at(lv, x, y);
						if (ref < 0) {
							++cat["resolved, pixel beyond the light's radius in the reference"];
							continue;
						}
						auto bi = backPoints.find(static_cast<std::uint32_t>(li));
						if (bi != backPoints.end() && at(bi->second, x, y) > 0.5f) {
							++cat["back-facing to this light (G-buffer N.L <= 0, not graded)"];
							continue;
						}
						auto add = [&](Acc& a, float r) {
							a.px++;
							a.refSum += r;
							a.prodSum += prod;
							if (r > 0.99f) {
								a.refLit++;
								a.prodShadowRefLit += prod < 0.5f;
							} else if (r < 0.01f) {
								a.refShadow++;
								a.prodLitRefShadow += prod > 0.5f;
							}
						};
						if (Lc.aimed) {
							++cat["aimed fill (ungraded, reported)"];
							add(aimToLamp[cls[i]], ref);
							auto ai = aimPoints.find(static_cast<std::uint32_t>(li));
							if (ai != aimPoints.end()) {
								const float ra = at(ai->second, x, y);
								if (ra >= 0)
									add(aimToAim[cls[i]], ra);
							}
							continue;
						}
						if (Lc.category == "window-beam") {
							// Graded with the window work (aperture / interior-bounds truncation vs the census source position).
							++cat["window beam (ungraded, reported)"];
							add(beamToSource[cls[i]], ref);
							add(bySlot[static_cast<int>(slotPlus1 - 1)], ref);
							continue;
						}
						const bool wfz = rl != refLight.end() && rl->second.value("wholeFrameZero", false);
						if (isShared) {
							++cat["shared slot (several lights carry this rtSource; each graded against the slot)"];
							add(shared[cls[i]], ref);
							continue;
						}
						++cat[wfz ? "graded (light zero over the whole frame in the reference)" : "graded"];
						add(bySlot[static_cast<int>(slotPlus1 - 1)], ref);
						add(m[cls[i]], ref);
						if (state[i] == 0)
							state[i] = 3;
						if (ref > 0.99f && prod < 0.5f)
							state[i] = 1;
						else if (ref < 0.01f && prod > 0.5f)
							state[i] = 2;
						// Leak metric: truth 0 and 53az lit; "behind a wall" = the reference's closest fully blocking shape for this light here is
						// architecture (static / terrain, bounding box >= kWallExtent on its longest side).
						if (ref < 0.01f) {
							auto& lk = leak[Lc.category];
							++lk.refZero;
							lk.lit += prod > 0.5f;
							const std::uint32_t b = BlockerAt(blockers, static_cast<std::uint32_t>(li), x, y);
							if (b < s.shapes.size() && isWall(b)) {
								++lk.wallZero;
								lk.wallLit += prod > 0.5f;
								if (prod > 0.5f)
									++lk.byLight[li];
							}
						}
					}
				}
			}
		report["point"] = accJson(m);
		report["pointSharedSlots"] = accJson(shared);
		report["pointAimedTowardLamp"] = accJson(aimToLamp);
		report["pointAimedTowardAimPoint"] = accJson(aimToAim);
		report["pointWindowBeamTowardSource"] = accJson(beamToSource);
		json lj = json::object();
		for (const auto& [catName, lk] : leak) {
			json top = json::array();
			std::vector<std::pair<int, std::uint64_t>> v(lk.byLight.begin(), lk.byLight.end());
			std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
			for (std::size_t k = 0; k < v.size() && k < 5; ++k)
				top.push_back({ { "light", v[k].first }, { "name", s.lights[static_cast<std::size_t>(v[k].first)].name }, { "samples", v[k].second } });
			lj[catName] = { { "refZeroSamples", lk.refZero }, { "53azLitWhereRefZero", lk.lit }, { "refZeroBehindWall", lk.wallZero },
				{ "53azLitWhereRefZeroBehindWall", lk.wallLit }, { "leakRateBehindWall", lk.wallZero ? static_cast<double>(lk.wallLit) / lk.wallZero : 0.0 },
				{ "topLightsLeakingBehindWall", top } };
		}
		report["leakByLightCategory"] = lj;
		report["leakDefinition"] = "graded samples (window beams, aimed fills, shared slots, back-facing excluded) where the reference is fully shadowed (< 0.01) and 53az's ray is lit; behind a wall = the reference's closest fully blocking shape for that light at that pixel is static / terrain with a bounding box >= 200 units on its longest side";
		json perSlot = json::array();
		for (const auto& [k, a] : bySlot) {
			const int li = slotLights[static_cast<std::size_t>(k)].front();
			perSlot.push_back({ { "slot", k }, { "light", li }, { "name", s.lights[static_cast<std::size_t>(li)].name }, { "category", s.lights[static_cast<std::size_t>(li)].category },
				{ "pixels", a.px }, { "meanReference", a.refSum / std::max<std::uint64_t>(a.px, 1) }, { "mean53az", a.prodSum / std::max<std::uint64_t>(a.px, 1) },
				{ "53azLitWhereRefFullyShadowed", a.prodLitRefShadow }, { "53azShadowedWhereRefFullyLit", a.prodShadowRefLit } });
		}
		report["pointBySlot"] = perSlot;
		report["pointSampleCategories"] = cat;
		report["pointNote"] = "per pixel, 53az slot and light; 53az raw = one ray (lit / blocked); compared where the reference is fully lit / fully shadowed";
		writeMap("point_disagreement.png", state);
	} else
		report["point"] = std::format("not compared: {}", !src.ok ? src.error : "PointVisibility / PointSources missing");
	std::ofstream(out / "crosscheck.json") << report.dump(1);
	std::printf("%s: crosscheck written to %s\n", s.name.c_str(), out.string().c_str());
	return 0;
}

/// phasecompare <phase-1 dir> <phase-2 dir> <out json>: per receiver class, phase 2 (Phong-tessellated characters) minus phase 1 (flat), on
/// pixels matched in both with the same class: sun visibility and the point shadowed / unshadowed ratio. Mean signed, mean |d|, p95, p99.
int PhaseCompareCommand(int, char** argv)
{
	const fs::path a = argv[2], b = argv[3], out = argv[4];
	if (!fs::exists(a / "COMPLETE") || !fs::exists(b / "COMPLETE")) {
		std::printf("FAILED: incomplete reference run (no COMPLETE marker)\n");
		return 1;
	}
	auto read = [](const fs::path& p, std::vector<std::uint8_t>& o) {
		std::ifstream in(p, std::ios::binary);
		o.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		return !o.empty();
	};
	std::vector<std::uint8_t> ca, cb, ma, mb, sa, sb, ia, ib;
	if (!read(a / "receiver_class.u8", ca) || !read(b / "receiver_class.u8", cb) || !read(a / "receiver_match.u8", ma) || !read(b / "receiver_match.u8", mb) ||
		!read(a / "sun_vis.f32", sa) || !read(b / "sun_vis.f32", sb) || !read(a / "irradiance.f16", ia) || !read(b / "irradiance.f16", ib)) {
		std::printf("FAILED: missing outputs\n");
		return 1;
	}
	const std::size_t n = ca.size();
	auto sun = [](const std::vector<std::uint8_t>& v, std::size_t i) {
		float f;
		std::memcpy(&f, &v[i * 4], 4);
		return f;
	};
	auto ratio = [](const std::vector<std::uint8_t>& v, std::size_t i) {
		std::uint16_t h[6];
		std::memcpy(h, &v[i * 12], 12);
		const float un = HalfToFloat(h[0]) + HalfToFloat(h[1]) + HalfToFloat(h[2]);
		return un > 1e-4f ? (HalfToFloat(h[3]) + HalfToFloat(h[4]) + HalfToFloat(h[5])) / un : -1.0f;
	};
	json byClass = json::object();
	std::uint64_t classChanged = 0, matchedBoth = 0;
	for (std::size_t i = 0; i < n; ++i)
		if (ma[i] == 1 && mb[i] == 1) {
			++matchedBoth;
			classChanged += ca[i] != cb[i];
		}
	for (int cl = kClsSkin; cl <= kClsWater; ++cl) {
		json ch = json::object();
		for (int channel = 0; channel < 2; ++channel) {
			std::vector<float> d;
			for (std::size_t i = 0; i < n; ++i) {
				if (ma[i] != 1 || mb[i] != 1 || ca[i] != cl || cb[i] != cl)
					continue;
				const float va = channel == 0 ? sun(sa, i) : ratio(ia, i), vb = channel == 0 ? sun(sb, i) : ratio(ib, i);
				if (va < 0 || vb < 0)
					continue;
				d.push_back(vb - va);
			}
			if (d.empty())
				continue;
			double sum = 0, sabs = 0;
			std::vector<float> ad(d.size());
			for (std::size_t k = 0; k < d.size(); ++k) {
				sum += d[k];
				sabs += std::fabs(d[k]);
				ad[k] = std::fabs(d[k]);
			}
			auto pct = [&](double q) {
				const std::size_t k = std::min(ad.size() - 1, static_cast<std::size_t>(q * ad.size()));
				std::nth_element(ad.begin(), ad.begin() + k, ad.end());
				return ad[k];
			};
			ch[channel == 0 ? "sun" : "point"] = { { "pixels", d.size() }, { "meanSigned", sum / d.size() }, { "meanAbs", sabs / d.size() }, { "p95Abs", pct(0.95) },
				{ "p99Abs", pct(0.99) } };
		}
		if (!ch.empty())
			byClass[ClassName(cl)] = ch;
	}
	json j{ { "phase1", a.string() }, { "phase2", b.string() }, { "matchedInBoth", matchedBoth }, { "classChangedAmongMatched", classChanged }, { "byClass", byClass } };
	fs::create_directories(out.parent_path());
	std::ofstream(out) << j.dump(1);
	return 0;
}
