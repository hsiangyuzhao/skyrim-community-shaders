// (53z) The Ray Probe's decoder and writer (RayProbe.h). Pure CPU code: no game or D3D calls (tools/harness53z unit-tests it).

#include "RayProbe.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <optional>

namespace RayProbe
{
	namespace
	{
		using json = nlohmann::json;

		struct Words
		{
			const std::vector<std::uint32_t>& w;
			[[nodiscard]] std::uint32_t U(std::uint32_t a_index) const { return a_index < w.size() ? w[a_index] : 0u; }
			[[nodiscard]] float F(std::uint32_t a_index) const { return std::bit_cast<float>(U(a_index)); }
			[[nodiscard]] std::array<float, 3> V(std::uint32_t a_index) const { return { F(a_index), F(a_index + 1), F(a_index + 2) }; }
		};

		json Vec(const std::array<float, 3>& a_v) { return json::array({ a_v[0], a_v[1], a_v[2] }); }
		std::string VecText(const std::array<float, 3>& a_v) { return std::format("({:.2f}, {:.2f}, {:.2f})", a_v[0], a_v[1], a_v[2]); }
		std::string NumText(float a_v) { return std::isfinite(a_v) ? std::format("{:.2f}", a_v) : std::string("n/a"); }

		/// (54n E) Smooth Coarse Heads: the hit shape is the Phong 1->4 copy (its primitive is sub-triangle prim & 3 of parent prim >> 2).
		bool Tessellated(const Capture& a_capture, std::uint32_t a_inst, std::uint32_t a_geom)
		{
			if (a_inst >= a_capture.instances.size())
				return false;
			const auto& inst = a_capture.instances[a_inst];
			return !inst.memberTess.empty() ? (a_geom < inst.memberTess.size() && inst.memberTess[a_geom] != 0) : inst.tess;
		}
		std::string PrimText(const Capture& a_capture, std::uint32_t a_inst, std::uint32_t a_geom, std::uint32_t a_prim)
		{
			return Tessellated(a_capture, a_inst, a_geom) ? std::format("{}, sub-triangle {} of parent {} (smoothed head)", a_prim, a_prim & 3u, a_prim >> 2) : std::to_string(a_prim);
		}

		std::string ShapeName(const Capture& a_capture, std::uint32_t a_inst, std::uint32_t a_geom)
		{
			if (a_inst >= a_capture.instances.size())
				return std::format("instance {} (not in the name list)", a_inst);
			const auto& inst = a_capture.instances[a_inst];
			std::string name;
			if (!inst.members.empty() && a_geom < inst.members.size())
				name = inst.members[a_geom];
			else
				name = inst.name;
			if (name.empty())
				name = "(unnamed)";
			if (inst.refID != 0)
				name += std::format(" [ref {:08X}]", inst.refID);
			if (!inst.category.empty())
				name += std::format(" <{}>", inst.category);
			return name;
		}

		/// (54n D2) The part class of a TLAS instance's geometry (a merged character's member, else the instance's own).
		std::uint32_t ShapeClass(const Capture& a_capture, std::uint32_t a_inst, std::uint32_t a_geom)
		{
			if (a_inst >= a_capture.instances.size())
				return kPartNone;
			const auto& inst = a_capture.instances[a_inst];
			return a_geom < inst.memberClasses.size() ? inst.memberClasses[a_geom] : inst.partClass;
		}

		/// (54n D2) The sun record's receiver (header words 40 - 57: code, flags, smooth origin and normal, triangle, soft terminator), as text lines.
		void SunReceiverLines(const Capture& a_capture, const Words& a_w, std::uint32_t S, json& a_out, std::vector<std::string>& a_lines)
		{
			const std::uint32_t code = a_w.U(S + 40), flags56 = a_w.U(S + 56);
			const bool body = code != 0u && code != 0xFFFFFFFFu && (code & 0x40000000u) != 0u;
			const std::uint32_t smooth = (flags56 >> 8) & 0xFFu;
			const std::uint32_t inst = a_w.U(S + 50), geom = a_w.U(S + 51), prim = a_w.U(S + 52);
			a_out["receiverCharacter"] = body;
			if (!body) {
				a_lines.push_back("  receiver: not a ray-traced character (the sun's receiver probe found none)");
				return;
			}
			const auto ns = a_w.V(S + 45);
			a_out["receiverShape"] = ShapeName(a_capture, inst, geom);
			a_out["receiverPartClass"] = PartClassName(ShapeClass(a_capture, inst, geom));
			a_out["receiverPrimitive"] = prim;
			a_out["receiverSmoothKind"] = smooth;
			a_out["receiverSmoothNormal"] = Vec(ns);
			a_lines.push_back(std::format("  receiver: {} -- {} (primitive {}), character key {:06X}", PartClassName(ShapeClass(a_capture, inst, geom)),
				ShapeName(a_capture, inst, geom), prim, code & 0xFFFFFFu));
			const char* kind = smooth == 1u ? "smooth (skinned vertex) normal" : smooth == 2u ? "flat start normal (no surface record)" :
			                   smooth == 3u || smooth == 5u ? "cut-out card side" : "no smooth start";
			a_lines.push_back(std::format("  receiver {}: {}{}", kind, VecText(ns), smooth == 0u ? " (unused)" : ""));
		}

		struct Candidate
		{
			std::uint32_t order = 0;
			std::uint32_t light = 0, ray = 0, verdict = 0, rule = 0;
			std::uint32_t inst = 0, geom = 0, prim = 0, key = 0, id = 0, cls = 0;
			bool front = false;
			float t = 0.0f, alpha = -1.0f, threshold = 0.0f;
		};

		Candidate ReadCandidate(const Words& a_w, std::uint32_t a_base, std::uint32_t a_order)
		{
			Candidate c;
			c.order = a_order;
			const std::uint32_t w0 = a_w.U(a_base);
			c.light = w0 & 0xFFu;
			c.ray = (w0 >> 8) & 0xFFu;
			c.verdict = (w0 >> 16) & 0xFFu;
			c.rule = (w0 >> 24) & 0xFFu;
			c.inst = a_w.U(a_base + 1);
			c.geom = a_w.U(a_base + 2);
			c.prim = a_w.U(a_base + 3);
			c.t = a_w.F(a_base + 4);
			c.key = a_w.U(a_base + 5);
			c.id = a_w.U(a_base + 6);
			const std::uint32_t w7 = a_w.U(a_base + 7);
			c.front = (w7 & 1u) != 0u;
			c.cls = (w7 >> 8) & 0xFFu;
			c.alpha = a_w.F(a_base + 8);
			c.threshold = a_w.F(a_base + 9);
			return c;
		}

		json CandidateJson(const Capture& a_capture, const Candidate& c)
		{
			json j{ { "order", c.order }, { "distance", c.t }, { "ray", RayKindName(c.ray) }, { "verdict", VerdictName(c.verdict) },
				{ "rule", RuleName(c.rule) }, { "shape", ShapeName(a_capture, c.inst, c.geom) }, { "partClass", PartClassName(c.cls) },
				{ "face", c.front ? "front" : "back" }, { "instance", c.inst }, { "geometry", c.geom }, { "primitive", c.prim },
				{ "characterKey", c.key & 0xFFFFFFu }, { "alphaTested", c.id != 0u } };
			if (Tessellated(a_capture, c.inst, c.geom))
				j["parentPrimitive"] = c.prim >> 2;  // (54n E)
			if (c.alpha >= 0.0f) {
				j["alpha"] = c.alpha;
				j["alphaThreshold"] = c.threshold;
			}
			return j;
		}

		std::string CandidateText(const Capture& a_capture, const Candidate& c)
		{
			std::string s = std::format("      #{:<2} t={:>8} {:<6} {:<34} | {:<28} | {} | {}", c.order, NumText(c.t), c.front ? "front" : "back", VerdictName(c.verdict),
				PartClassName(c.cls), RayKindName(c.ray), ShapeName(a_capture, c.inst, c.geom));
			if (c.rule != kRuleNone)
				s += std::format(" | rule: {}", RuleName(c.rule));
			if (c.alpha >= 0.0f)
				s += std::format(" | alpha {:.3f} vs {:.3f}", c.alpha, c.threshold);
			return s;
		}

		std::vector<Candidate> ReadList(const Words& a_w, std::uint32_t a_base, std::uint32_t a_count)
		{
			std::vector<Candidate> list;
			for (std::uint32_t n = 0; n < a_count; ++n)
				list.push_back(ReadCandidate(a_w, a_base + n * kProbeCandWords, n));
			std::stable_sort(list.begin(), list.end(), [](const Candidate& a, const Candidate& b) { return a.t < b.t; });
			return list;
		}

		std::string StatusText(std::uint32_t s)
		{
			std::string out;
			auto add = [&](std::uint32_t a_bit, const char* a_name) {
				if (s & a_bit)
					out += out.empty() ? std::string(a_name) : std::string(", ") + a_name;
			};
			add(kStatusCut, "below the light cut (not traced)");
			add(kStatusFirst, "first-ranked lamp (skips the cuts)");
			add(kStatusTraced, "traced");
			add(kStatusSkip, "inside the fixture clearance (lit, no ray)");
			add(kStatusInto, "into the surface / dark side (blocked, no ray)");
			add(kStatusBeam, "beam-like ray");
			add(kStatusOwn, "own-body rule");
			add(kStatusCloth, "cloth rule");
			add(kStatusBody, "body rules");
			add(kStatusCharTest, "character ray traced");
			add(kStatusCharCulled, "character ray culled (bounds)");
			add(kStatusOwnLight, "the light is carried by the receiver");
			add(kStatusSmoothOwn, "own body tested from the smooth start");
			add(kStatusSmoothRay, "smooth-start ray ran");
			add(kStatusBelowSmooth, "below the smooth surface (own body not tested)");
			add(kStatusBelowTested, "below the smooth surface, own body tested anyway (53ac)");
			add(kStatusShadeOffset, "shading offset applied (53ai)");
			add(kStatusSoftTerm, "soft terminator applied (54n, Chiang 2019)");
			add(kStatusBlocked, "BLOCKED");
			return out.empty() ? std::string("-") : out;
		}

		std::string StartRule(const Words& a_w, std::uint32_t a_status)
		{
			const bool smooth = a_w.U(23) == 1u;  // header: recv.smooth
			const float lift = a_w.F(55);
			const char* below = (a_status & kStatusBelowTested) ? ", sample below the smooth surface (tested, 53ac)" : "";
			if (a_status & kStatusSmoothRay)
				return lift > 0.01f ? std::format("smooth start (convex: lifted {:.2f} units off the triangle){}", lift, below) :
				                      std::format("smooth start (concave / flat: no lift){}", below);
			if (a_status & kStatusBelowSmooth)
				return "smooth start not used: the sample is below the smooth surface";
			if ((a_status & kStatusSmoothOwn) || smooth)
				return "normal offset (smooth start available, not used for this ray)";
			return "normal offset only (no smooth start)";
		}
	}

	Result Decode(const Capture& a_capture, const Header& a_header)
	{
		Result r;
		json& j = r.json;
		std::vector<std::string> lines;
		auto& bad = r.mismatches;
		const Words w{ a_capture.words };

		j["header"] = { { "tool", "Ray Probe (53z)" }, { "build", a_header.build }, { "time", a_header.time }, { "location", a_header.location },
			{ "rayTracing", a_header.rayTracing }, { "settings", a_header.settings } };
		j["pixel"] = { { "x", a_capture.pixelX }, { "y", a_capture.pixelY }, { "renderWidth", a_capture.renderWidth }, { "renderHeight", a_capture.renderHeight },
			{ "serial", a_capture.serial } };
		lines.push_back(std::format("Ray Probe -- build {} -- {}", a_header.build, a_header.time));
		lines.push_back(std::format("Location: {}", a_header.location));
		lines.push_back(std::format("RT: {}", a_header.rayTracing));
		lines.push_back(std::format("Pixel ({}, {}) of {}x{} (render resolution; the screen centre), probe #{}", a_capture.pixelX, a_capture.pixelY,
			a_capture.renderWidth, a_capture.renderHeight, a_capture.serial));
		lines.push_back("");

		auto world = [&](const std::array<float, 3>& a_rel) {
			return std::array<float, 3>{ static_cast<float>(a_rel[0] + a_capture.camera[0]), static_cast<float>(a_rel[1] + a_capture.camera[1]),
				static_cast<float>(a_rel[2] + a_capture.camera[2]) };
		};

		// ---- Point lights (and the receiver as the point trace saw it).
		const bool pointValid = a_capture.pointTraced && w.U(0) == kProbeMagic && w.U(1) == a_capture.serial;
		json point{ { "traced", a_capture.pointTraced }, { "recordValid", pointValid } };
		if (a_capture.pointTraced && !pointValid)
			bad.push_back(std::format("point trace: the probe pixel's record is missing or stale (magic {:08X}, serial {} vs {}): the trace did not reach the pixel",
				w.U(0), w.U(1), a_capture.serial));
		if (pointValid) {
			const std::uint32_t hflags = w.U(3);
			const auto P = w.V(4);
			const std::uint32_t recvCode = w.U(19);
			const bool recvKnown = recvCode != 0xFFFFFFFFu && recvCode != 0u && (recvCode & 0x40000000u) != 0u;
			const std::uint32_t recvClass = w.U(59);
			json recv{ { "worldPosition", Vec(world(P)) }, { "cameraRelative", Vec(P) }, { "rasterDepth", w.F(7) }, { "distance", w.F(8) },
				{ "geometricNormal", Vec(w.V(9)) }, { "rankingNormal", Vec(w.V(12)) }, { "bodyNormal", Vec(w.V(15)) }, { "bodyPixel", (hflags & 2u) != 0u },
				{ "clothCandidate", (hflags & 4u) != 0u }, { "charactersInScene", (hflags & 8u) != 0u }, { "rtSurface", (hflags & 16u) != 0u },
				{ "partClass", recvKnown ? PartClassName(recvClass) : "not a ray-traced character (or unknown)" } };
			if (recvKnown) {
				recv["shape"] = ShapeName(a_capture, w.U(20), w.U(21));
				recv["characterKey"] = recvCode & 0xFFFFFFu;
				recv["primitive"] = w.U(22);
				if (Tessellated(a_capture, w.U(20), w.U(21)))
					recv["parentPrimitive"] = w.U(22) >> 2;  // (54n E)
				recv["outerSideFront"] = (recvCode & 0x80000000u) != 0u;
			}
			if (w.U(23) == 1u) {
				recv["smoothNormal"] = Vec(w.V(27));
				recv["smoothStartOrigin"] = Vec(w.V(24));
				recv["smoothLift"] = w.F(55);
				recv["triangleVertexNormals"] = json::array({ Vec(w.V(72)), Vec(w.V(75)), Vec(w.V(78)) });
				recv["barycentrics"] = Vec(w.V(81));
			}
			// (54n D2) The point trace stops before its receiver analysis where no lamp reaches the pixel (header flag 256, or an invalid pixel):
			// its receiver words are not written then, so the receiver comes from the sun trace's record (same pixel, same frame).
			const bool pointEarly = (hflags & 256u) != 0u || (hflags & 1u) == 0u;
			const std::uint32_t SR = kProbeSun;
			const bool sunRecord = a_capture.sunTraced && w.U(SR) == kProbeMagic && w.U(SR + 1) == a_capture.serial;
			if (pointEarly) {
				recv = json{ { "worldPosition", Vec(world(P)) }, { "cameraRelative", Vec(P) }, { "rasterDepth", w.F(7) }, { "distance", w.F(8) },
					{ "pointTraceStoppedEarly", true }, { "source", sunRecord ? "sun trace" : "none" } };
				lines.push_back("RECEIVER");
				lines.push_back(std::format("  world {} (camera-relative {}), raster depth {:.6f}, distance {:.1f}", VecText(world(P)), VecText(P), w.F(7), w.F(8)));
				lines.push_back(std::format("  the point trace stopped early here ({}): receiver from the sun trace's record",
					(hflags & 1u) == 0u ? "not a traced pixel" : "no lamp reaches this pixel"));
				if (sunRecord) {
					lines.push_back(std::format("  geometric normal {}", VecText(w.V(SR + 8))));
					recv["geometricNormal"] = Vec(w.V(SR + 8));
					SunReceiverLines(a_capture, w, SR, recv, lines);
				} else
					lines.push_back("  (no sun record this frame either)");
				j["receiver"] = recv;
				lines.push_back("");
			}
			if (!pointEarly) {
			j["receiver"] = recv;
			lines.push_back("RECEIVER");
			lines.push_back(std::format("  world {} (camera-relative {}), raster depth {:.6f}, distance {:.1f}", VecText(world(P)), VecText(P), w.F(7), w.F(8)));
			lines.push_back(std::format("  geometric normal {}, ranking normal {}, body normal {}", VecText(w.V(9)), VecText(w.V(12)), VecText(w.V(15))));
			lines.push_back(std::format("  part class: {}{}", recvKnown ? PartClassName(recvClass) : "not a ray-traced character (or unknown)",
				recvKnown ? std::format(" -- shape {} (primitive {})", ShapeName(a_capture, w.U(20), w.U(21)), PrimText(a_capture, w.U(20), w.U(21), w.U(22))) : std::string()));
			if (w.U(23) == 1u)
				lines.push_back(std::format("  smooth (skinned vertex) normal {}, smooth-start origin {}, lift {:.2f}", VecText(w.V(27)), VecText(w.V(24)), w.F(55)));
			else
				lines.push_back("  smooth normal: none (no smooth start for this pixel)");
			// The receiver probe's own candidates (light record 7).
			{
				const std::uint32_t count = std::min(w.U(kProbeLightBase + kProbeRecvLight * kProbeLightWords + 32), kProbeCandMax);
				const auto list = ReadList(w, kProbeCandBase + kProbeRecvLight * kProbeCandPerLight * kProbeCandWords, count);
				json cands = json::array();
				lines.push_back(std::format("  receiver probe candidates: {}", count));
				for (const auto& c : list) {
					cands.push_back(CandidateJson(a_capture, c));
					lines.push_back(CandidateText(a_capture, c));
				}
				j["receiver"]["probeCandidates"] = cands;
			}
			lines.push_back("");
			}

			point["flags"] = std::format("{:08X}", w.U(30));
			// (53ac) The shared Visibility rules in this frame's second flag word (TracePointLightsCS kBody2NoGate / OwnTriSide / HairCaster / WaterTMin0).
			{
				const std::uint32_t body2 = w.U(31);
				point["sharedRules"] = { { "ownBodyBelowSmoothTested", (body2 & 128u) != 0u }, { "receivingTriangleBySide", (body2 & 256u) != 0u },
					{ "ownHairOrdinaryCaster", (body2 & 512u) != 0u }, { "waterCharactersFromSurface", (body2 & 1024u) != 0u },
					{ "facetScaleHitsIgnored", (body2 & 16384u) != 0u }, { "shadingOffset", (body2 & 32768u) != 0u } };  // (53ai)
				lines.push_back(std::format("  shared rules (53ac): below the smooth surface tested {}, receiving triangle by its side {}, own hair as caster {}, water from the surface {}",
					(body2 & 128u) ? "on" : "off", (body2 & 256u) ? "on" : "off", (body2 & 512u) ? "on" : "off", (body2 & 1024u) ? "on" : "off"));
				lines.push_back(std::format("  terminator rules (53ai): facet-scale hits ignored {}, shading offset {}", (body2 & 16384u) ? "on" : "off", (body2 & 32768u) ? "on" : "off"));
			}
			point["K"] = w.U(32);
			point["threshold"] = w.F(33);
			point["total"] = w.F(34);
			point["sunGate"] = w.F(35);
			point["sourceCount"] = w.U(54);
			point["rays"] = w.U(61);
			point["frame"] = w.U(62);
			point["bias"] = w.F(63);
			point["remainderEnabled"] = (hflags & 512u) != 0u;
			point["wide"] = (hflags & 1024u) != 0u;
			point["softHandOff"] = (hflags & 2048u) != 0u;
			const bool softCut = (hflags & 2048u) != 0u;
			lines.push_back(std::format("POINT LIGHTS -- K {}, cut {:.4f}, total {:.4f}, rays at this pixel {}", w.U(32), w.F(33), w.F(34), w.U(61)));

			json slots = json::array();
			for (std::uint32_t k = 0; k < kProbeLights; ++k) {
				const std::uint32_t L = kProbeLightBase + k * kProbeLightWords;
				const std::uint32_t src = w.U(L);
				if (src == 0u)
					continue;
				const std::uint32_t status = w.U(L + 1);
				json s{ { "record", k < 6 ? std::format("slot {}", k + 1) : std::string("remainder ray") }, { "sourceIndex", src } };
				const LightLabel* label = nullptr;
				for (const auto& l : a_capture.lights)
					if (l.slot + 1 == src)
						label = &l;
				std::string lightText = std::format("source {}", src);
				if (label) {
					s["light"] = { { "label", label->label }, { "censusId", label->censusId ? std::format("{:016X}", label->censusId) : std::string() },
						{ "kind", label->kind }, { "category", label->category }, { "native", label->native }, { "spot", label->spot }, { "members", label->members },
						{ "radius", label->radius }, { "intensity", label->intensity }, { "worldPosition", json::array({ label->pos[0], label->pos[1], label->pos[2] }) } };
					lightText += std::format(" '{}' census {:016X} ({}, {})", label->label, label->censusId, label->category, label->kind);
				}
				const auto lpos = w.V(L + 45);
				s["position"] = Vec(world(lpos));
				s["radius"] = w.F(L + 48);
				s["contribution"] = w.F(L + 35);
				s["status"] = StatusText(status);
				lines.push_back(std::format("  [{}] {} -- at {} radius {:.0f} -- contribution {:.4f}", k < 6 ? std::format("slot {}", k + 1) : std::string("remainder"),
					lightText, VecText(world(lpos)), w.F(L + 48), w.F(L + 35)));
				lines.push_back(std::format("    status: {}", StatusText(status)));
				if (status & kStatusShadeOffset) {  // (53ai)
					s["shadingOffsetFactor"] = w.F(L + 50);
					lines.push_back(std::format("    shading offset (53ai): the sample's lit share x {:.3f} (the smooth skin turns away from this light)", w.F(L + 50)));
				}
				// (U3) The segment's arm (word 56 = 0xFFFFFFFF): word 52 the reference normal's N.L toward this sample, 53 the reference
				// normal's source (1 smooth, 2 flat with Ng, 3 flat without a record), (contract T) 54 how far the start is raised (Skin: Shallow
				// Relief Tolerance), 55 the reference normal written for Lighting.
				const bool segArm = w.U(L + 56) == 0xFFFFFFFFu;
				if (segArm) {
					const std::uint32_t surfSrc = w.U(L + 53) & 3u;
					const char* srcText = surfSrc == 1u ? "the smooth surface (Ns)" : (surfSrc == 2u ? "the flat triangle (record point, Ng)" : (surfSrc == 3u ? "the flat triangle without a record (no reference normal)" : "none"));
					s["receiverSurface"] = { { "source", surfSrc }, { "skinReliefTolerance", w.F(L + 54) }, { "referenceNdotL", w.F(L + 52) }, { "referenceNormalWritten", w.U(L + 55) != 0u } };
					lines.push_back(std::format("    reference normal (U3): {}; start raised {:.4f} (Skin: Shallow Relief Tolerance); reference N.L = {:.3f}, the rays decide; reference normal for Lighting {}", srcText, w.F(L + 54),
						w.F(L + 52), w.U(L + 55) != 0u ? "written" : "not written"));
				}
				// (54n D2) The horizon decision (new rules: words 52 / 53, written by the new-rules ray start; 0 / 0 in the old arm).
				if (!segArm && (w.U(L + 52) != 0u || w.U(L + 53) != 0u)) {
					const float nlSmooth = w.F(L + 52), nlShade = w.F(L + 53);
					s["smoothNdotL"] = nlSmooth;
					if (nlShade > -1.5f)
						s["shadingNdotL"] = nlShade;
					const std::string shadeText = nlShade > -1.5f ? std::format(", shading N.L = {:.3f}", nlShade) : std::string(", no shading normal read");
					if (status & kStatusInto)
						lines.push_back(std::format("    horizon: dark side by the smooth normal, N.L = {:.3f}{}: no ray", nlSmooth, shadeText));
					else
						lines.push_back(std::format("    horizon: lit side by the smooth normal, N.L = {:.3f}{}: the ray decides", nlSmooth, shadeText));
				}
				// (54p item 5) Skin Facing From the Normal Map (words 54 - 56): the horizon above already shows its decision (status "into" = no ray).
				if (!segArm && (w.U(L + 54) & 1u) != 0u) {
					const bool ran = (w.U(L + 54) & 2u) != 0u;
					s["skinFacingFromNormalMap"] = { { "ran", ran }, { "releaseDistance", w.F(L + 55) }, { "smoothDotShading", w.F(L + 56) }, { "fadeNearOwnBumps", (w.U(L + 54) & 4u) != 0u } };  // (V1 F2) bit 2
					lines.push_back(ran ? std::format("    skin facing from the normal map: runs here (no ray only where both normals face away; own-skin hits nearer than {:.2f} u released; own exits with no own entry nearer released; near own bumps {})", w.F(L + 55), (w.U(L + 54) & 4u) != 0u ? "faded (V1 F2)" : "block") :
										  std::string("    skin facing from the normal map: not at this pixel"));
				}
				if (status & kStatusSoftTerm) {  // (54n D1)
					s["softTerminatorFactor"] = w.F(L + 51);
					lines.push_back(std::format("    soft terminator (Chiang 2019): the sample's lit share x {:.3f}", w.F(L + 51)));
				}
				if (status & kStatusTraced) {
					const auto origin = w.V(L + 2);
					s["ray"] = { { "origin", Vec(world(origin)) }, { "offset", Vec(w.V(L + 5)) }, { "offsetLength", w.F(L + 8) }, { "tMin", 0.0f },
						{ "tMax", w.F(L + 9) }, { "characterTMin", w.F(L + 10) }, { "lengthToLight", w.F(L + 11) }, { "target", Vec(world(w.V(L + 12))) },
						{ "direction", Vec(w.V(L + 15)) }, { "emitterRadius", w.F(L + 42) }, { "discSample", json::array({ w.F(L + 40), w.F(L + 41) }) },
						{ "startRule", StartRule(w, status) }, { "bodyFacing", w.F(L + 20) }, { "bodyBack", w.F(L + 22) } };
					if (status & kStatusSmoothRay)
						s["smoothRay"] = { { "origin", Vec(world(w.V(L + 24))) }, { "direction", Vec(w.V(L + 28)) }, { "tMax", w.F(L + 31) } };
					lines.push_back(std::format("    ray: origin {} offset {} (|{:.2f}|), tMin 0 / character tMin {:.2f}, tMax {:.1f} of {:.1f} to the light",
						VecText(world(origin)), VecText(w.V(L + 5)), w.F(L + 8), w.F(L + 10), w.F(L + 9), w.F(L + 11)));
					lines.push_back(std::format("    start rule: {}", StartRule(w, status)));
					// (U2) The ray segment's arm: word 8 is the start's offset off the receiving surface, words 57 / 58 the pixel's
					// receiving-triangle hits and hits behind the light so far, word 15 the direction.
					// (contract S) Words 59 / 60: the receiving-triangle hits from an opaque character's outer side, staying there / across its own plane.
					s["segment"] = { { "direction", Vec(w.V(L + 15)) }, { "receivingTriangleHits", w.U(L + 57) }, { "hitsBehindLight", w.U(L + 58) },
						{ "outerSideHits", w.U(L + 59) }, { "acrossOwnPlaneHits", w.U(L + 60) } };
					lines.push_back(std::format("    ray segment (U2 arm): direction {}, receiving-triangle hits {} (from a character's outer side: {} staying there, {} across its own plane), hits behind the light {}",
						VecText(w.V(L + 15)), w.U(L + 57), w.U(L + 59), w.U(L + 60), w.U(L + 58)));
				}
				const std::uint32_t count = std::min(w.U(L + 32), kProbeCandMax), listed = std::min(w.U(L + 33), kProbeCandMax), lost = w.U(L + 34);
				const auto prod = ReadList(w, kProbeCandBase + k * kProbeCandPerLight * kProbeCandWords, count);
				const auto list = ReadList(w, kProbeCandBase + (k * kProbeCandPerLight + kProbeCandMax) * kProbeCandWords, listed);
				json pj = json::array(), lj = json::array();
				bool committed = false;
				lines.push_back(std::format("    candidates judged by the production loop: {}{}", count, lost ? std::format(" (+{} past the cap)", lost) : std::string()));
				for (const auto& c : prod) {
					pj.push_back(CandidateJson(a_capture, c));
					lines.push_back(CandidateText(a_capture, c));
					committed = committed || c.verdict == kVerdictCommitted;
				}
				if (listed) {
					lines.push_back(std::format("    every surface along the ray (listing, no rule applied): {}", listed));
					for (const auto& c : list) {
						lj.push_back(CandidateJson(a_capture, c));
						lines.push_back(CandidateText(a_capture, c));
					}
				}
				s["candidates"] = pj;
				s["alongRay"] = lj;
				s["candidatesLost"] = lost;
				const bool blocked = (status & kStatusBlocked) != 0u;
				const bool skip = (status & kStatusSkip) != 0u;
				const float shadow = w.F(L + 19);
				const std::uint32_t visByte = w.U(L + 39), fade = w.U(L + 37);
				std::string verdict = (status & kStatusCut) ? "not traced (below the cut)" :
				                      skip                  ? "lit (inside the fixture clearance)" :
				                      blocked               ? std::format("BLOCKED at t={:.2f} (shadow amount {:.2f})", w.F(L + 18), shadow) :
				                                              std::string("lit");
				s["verdict"] = verdict;
				s["shaderVisByte"] = visByte;
				s["fadeByte"] = fade;
				lines.push_back(std::format("    VERDICT: {}{}", verdict, k < 6 ? std::format(" -- written visibility byte {} (fade {})", visByte, fade) : std::string()));
				// Self-check against the production outputs (slots 1 - 6).
				if (k < 6) {
					std::uint32_t expectIdx = (status & kStatusCut) ? 0u : src;
					std::optional<std::uint32_t> texIdx, texVis;
					if (k < 4) {
						if (a_capture.plIdx.valid)
							texIdx = a_capture.plIdx.rgba[k] & 0x7Fu;
						if (a_capture.plVis.valid)
							texVis = a_capture.plVis.rgba[k];
					} else if (a_capture.plWide.valid) {
						texIdx = a_capture.plWide.rgba[k - 4] & 0x7Fu;
						texVis = a_capture.plWide.rgba[2 + (k - 4)];
					}
					json check{ { "expectedSource", expectIdx } };
					if (texIdx) {
						check["textureSource"] = *texIdx;
						if (*texIdx != expectIdx)
							bad.push_back(std::format("slot {}: PLIdx holds source {} but the probe traced source {}", k + 1, *texIdx, expectIdx));
					}
					if (texVis && expectIdx != 0u) {
						check["textureVisByte"] = *texVis;
						const int diff = static_cast<int>(*texVis) - static_cast<int>(visByte);
						if (std::abs(diff) > 1)
							bad.push_back(std::format("slot {}: production raw visibility byte {} != probe's written byte {}", k + 1, *texVis, visByte));
						const bool texShadowed = *texVis < 255u;
						if (texShadowed && !blocked && !(status & kStatusInto))
							bad.push_back(std::format("slot {}: production shows shadow (byte {}) but the probe's verdict is lit", k + 1, *texVis));
						if (!texShadowed && blocked && !skip && (!softCut || (fade > 0u && shadow > 0.0f)) && w.F(L + 18) >= 0.0f) {
							// Blocked, not faded out: a lit texel is a disagreement unless the light's strength scaled the shadow to nothing.
							check["note"] = "blocked but the written byte is lit: strength / fade scaled the shadow to zero, or a mismatch";
						}
					}
					if (blocked && !committed && !(status & kStatusInto) && lost == 0u && !(status & kStatusOwn) && !(status & kStatusBody))
						bad.push_back(std::format("slot {}: blocked without a logged committed hit", k + 1));
					s["selfCheck"] = check;
				}
				slots.push_back(s);
			}
			point["slots"] = slots;
			if (hflags & 512u) {
				point["remainderSample"] = { { "x", w.F(70) }, { "y", w.F(71) } };
				if (a_capture.plRem.valid) {
					point["remainderTexture"] = { a_capture.plRem.rgba[0], a_capture.plRem.rgba[1], a_capture.plRem.rgba[2], a_capture.plRem.rgba[3] };
					const int expect = static_cast<int>(std::lround(std::clamp(w.F(70), 0.0f, 1.0f) * 255.0f));
					if (std::abs(expect - static_cast<int>(a_capture.plRem.rgba[0])) > 1)
						bad.push_back(std::format("remainder ray: production texture x byte {} != probe's {} ", a_capture.plRem.rgba[0], expect));
				}
			}
			lines.push_back("");
		}
		j["pointLights"] = point;

		// ---- Sun.
		const std::uint32_t S = kProbeSun;
		const bool sunValid = a_capture.sunTraced && w.U(S) == kProbeMagic && w.U(S + 1) == a_capture.serial;
		json sun{ { "traced", a_capture.sunTraced }, { "recordValid", sunValid } };
		if (a_capture.sunTraced && !sunValid)
			bad.push_back(std::format("sun trace: the probe pixel's record is missing or stale (magic {:08X}, serial {} vs {})", w.U(S), w.U(S + 1), a_capture.serial));
		if (sunValid) {
			const std::uint32_t f = w.U(S + 3);
			const float vis = w.F(S + 18);
			sun["sunOff"] = (f & 64u) != 0u;
			sun["pixelValid"] = (f & 1u) != 0u;
			sun["tracedThisFrame"] = (f & 2u) != 0u;
			sun["filledFromNeighbours"] = (f & 4u) != 0u;
			sun["leftToShadowMap"] = (f & 8u) != 0u;
			sun["characterRay"] = (f & 16u) != 0u;
			sun["rtSurface"] = (f & 32u) != 0u;
			sun["worldPosition"] = Vec(world(w.V(S + 4)));
			sun["distance"] = w.F(S + 7);
			sun["normal"] = Vec(w.V(S + 8));
			sun["toSun"] = Vec(w.V(S + 11));
			sun["rays"] = w.U(S + 14);
			sun["extraRays"] = w.U(S + 15);
			sun["hits"] = w.U(S + 16);
			sun["visibility"] = vis;
			sun["nearestBlocker"] = w.F(S + 19);
			sun["characterMask"] = w.U(S + 20);
			sun["characterTMin"] = w.F(S + 21);
			sun["maxRayLength"] = w.F(S + 22);
			sun["rayOrigin"] = Vec(world(w.V(S + 23)));
			sun["coneTan"] = w.F(S + 32);
			// (53ac) Sun: Own Body From the Smooth Surface: the receiver (words 40 - 47).
			const std::uint32_t sunRecv = w.U(S + 40), sunRecvFlags = w.U(S + 41);
			const bool sunOwnRule = (sunRecvFlags & 2u) != 0u;
			const bool sunRecvBody = sunRecv != 0u && sunRecv != 0xFFFFFFFFu && (sunRecv & 0x40000000u) != 0u;
			sun["ownBodyRule"] = sunOwnRule;
			sun["ownBodyReceiver"] = sunRecvBody;
			sun["ownBodySmoothStart"] = (sunRecvFlags & 1u) != 0u;
			if (sunRecvBody && (sunRecvFlags & 1u))
				sun["ownBodyOrigin"] = Vec(world(w.V(S + 42)));
			if (!(f & 64u)) {
				lines.push_back(std::format("SUN -- {} rays ({} extra), {} blocked, visibility {:.3f}{}{}", w.U(S + 14), w.U(S + 15), w.U(S + 16), vis,
					(f & 4u) ? " (filled from neighbours: not traced at this pixel this frame)" : "", (f & 8u) ? " (left to the engine shadow map)" : ""));
				lines.push_back(std::format("  ray origin {}, to the sun {}, character tMin {:.2f}, character mask {}", VecText(world(w.V(S + 23))), VecText(w.V(S + 11)),
					w.F(S + 21), w.U(S + 20)));
				// (U2) The ray segment of the new rules (words 33 - 39: the first ray's start offset off the receiving surface along Ng, its direction and
				// TMax; this pixel's receiving-triangle hits and hits behind the light). Zero words: the switched-off arm (no segment).
				const bool sunSegArm = w.U(S + 33) != 0u || w.U(S + 37) != 0u;
				if (sunSegArm) {
					// (contract S) Words 61 / 62: the receiving-triangle hits from an opaque character's outer side, staying there / across its own plane.
					sun["segment"] = { { "startOffset", w.F(S + 33) }, { "direction", Vec(w.V(S + 34)) }, { "tMax", w.F(S + 37) }, { "receivingTriangleHits", w.U(S + 38) },
						{ "hitsBehindLight", w.U(S + 39) }, { "outerSideHits", w.U(S + 61) }, { "acrossOwnPlaneHits", w.U(S + 62) } };
					lines.push_back(std::format("  ray segment (U2): start offset {:.6f}, direction {}, TMin 0, TMax {:.1f}; receiving-triangle hits {} (from a character's outer side: {} staying there, {} across its own plane), hits behind the light {}",
						w.F(S + 33), VecText(w.V(S + 34)), w.F(S + 37), w.U(S + 38), w.U(S + 61), w.U(S + 62), w.U(S + 39)));
				}
				lines.push_back(std::format("  own body: {}", !sunOwnRule ? "53aa rule (own hits nearer than the character tMin ignored)" :
					(!sunRecvBody ? "rule on, the pixel is not on an opaque ray-traced character (53aa rays)" :
					((sunRecvFlags & 1u) ? std::format("tested from the smooth start {} (53ac shared rules)", VecText(world(w.V(S + 42)))) :
										   std::string("rule on, no smooth start (no surface record): 53aa rays")))));
				// (53ai) Own Body: Shading Offset (header word 48, written with the receiver; 1 = not applied).
				if (sunOwnRule && sunRecvBody && (sunRecvFlags & 1u) && w.F(S + 48) < 1.0f) {
					sun["shadingOffsetFactor"] = w.F(S + 48);
					lines.push_back(std::format("  shading offset (53ai): visibility x {:.3f} (the smooth skin turns away from the sun)", w.F(S + 48)));
				}
				// (54n D2) The receiver (shape, part class, smooth normal: words 45 - 47, 50 - 52) and the horizon decision; (54n D1) the soft
				// terminator (words 49, 53 - 57).
				{
					json sunRecvJson;
					SunReceiverLines(a_capture, w, S, sunRecvJson, lines);
					sun["receiver"] = sunRecvJson;
					const std::uint32_t f56 = w.U(S + 56);
					const bool newRules = (f56 & 4u) != 0u, horizon = (f56 & 8u) != 0u;
					const auto toSun = w.V(S + 11), ns = w.V(S + 45), nsh = w.V(S + 53);
					const float nlSmooth = ns[0] * toSun[0] + ns[1] * toSun[1] + ns[2] * toSun[2];
					const bool haveNsh = (f56 & 2u) != 0u;
					const float nlShade = nsh[0] * toSun[0] + nsh[1] * toSun[1] + nsh[2] * toSun[2];
					sun["horizon"] = { { "newRules", newRules }, { "receiverHasHorizon", horizon }, { "smoothNdotL", nlSmooth }, { "raysDecidedByHorizon", w.U(S + 57) } };
					if (sunSegArm) {
						// (U3) The segment's arm: words 45 - 47 the reference normal (its continuous surface's), 58 its source | 4 the reference normal
						// written for Lighting | 8, (contract T) 59 how far the start is raised (Skin: Shallow Relief Tolerance), 60 the reference N.L toward
						// this sun sample.
						const std::uint32_t f58 = w.U(S + 58), src = f58 & 3u;
						const char* srcText = src == 1u ? "the smooth surface (Ns)" : (src == 2u ? "the flat triangle (record point, Ng)" : (src == 3u ? "the flat triangle without a record (no reference normal)" : "none (not an opaque character receiver)"));
						sun["receiverSurface"] = { { "source", src }, { "skinReliefTolerance", w.F(S + 59) }, { "referenceNormal", Vec(ns) }, { "referenceNdotL", w.F(S + 60) },
							{ "referenceNormalWritten", (f58 & 4u) != 0u } };
						if (src != 0u)
							lines.push_back(std::format("  reference normal (U3): {} {}; start raised {:.4f} (Skin: Shallow Relief Tolerance); reference N.L = {:.3f}, the rays decide; reference normal for Lighting {}",
								srcText, VecText(ns), w.F(S + 59), w.F(S + 60), (f58 & 4u) != 0u ? "written" : "not written"));
					} else if (!sunRecvBody)
						{}  // not a character: SunReceiverLines said so
					else if (!newRules)
						lines.push_back("  horizon: old rules (no smooth-normal horizon)");
					else if (!horizon)
						lines.push_back("  horizon: none (the receiver has no smooth normal)");
					else if ((w.U(S + 58) & 2u) != 0u && (nlSmooth <= 0.0f) != (nlShade <= 0.0f))  // (54p item 5) the two normals disagree: the rays decide
						lines.push_back(std::format("  horizon: smooth N.L = {:.3f} and shading N.L = {:.3f} disagree: the rays decide (Skin Facing From the Normal Map)", nlSmooth, nlShade));
					else if ((w.U(S + 58) & 2u) != 0u && nlSmooth <= 0.0f)
						lines.push_back(std::format("  horizon: dark side by both the smooth normal (N.L = {:.3f}) and the normal map (N.L = {:.3f}), no ray ({} of {} rays decided this way)",
							nlSmooth, nlShade, w.U(S + 57), w.U(S + 14)));
					else if (nlSmooth <= 0.0f)
						lines.push_back(std::format("  horizon: dark side by the smooth normal, N.L = {:.3f}, no ray ({} of {} rays decided this way){}", nlSmooth, w.U(S + 57),
							w.U(S + 14), haveNsh ? std::format("; shading N.L = {:.3f}", nlShade) : std::string()));
					else
						lines.push_back(std::format("  horizon: lit side by the smooth normal, N.L = {:.3f}: the rays decide ({} decided by the horizon: the cone's edge){}",
							nlSmooth, w.U(S + 57), haveNsh ? std::format("; shading N.L = {:.3f}", nlShade) : std::string()));
					const float soft = w.F(S + 49);
					sun["softTerminator"] = { { "on", (f56 & 1u) != 0u }, { "shadingNormalRead", haveNsh }, { "factor", soft } };
					if (haveNsh)
						sun["softTerminator"]["shadingNormal"] = Vec(nsh);
					if ((f56 & 1u) != 0u && sunSegArm)
						lines.push_back("  soft terminator (Chiang 2019): Lighting's term (U3-3: with the reference normal above), not in the ray visibility");
					else if ((f56 & 1u) != 0u)
						lines.push_back(std::format("  soft terminator (Chiang 2019): {}", !haveNsh ? std::string("no shading normal at this pixel this frame (hard edge kept)") :
							std::format("shading normal {}, visibility x {:.3f}", VecText(nsh), soft)));
					// (54p item 5) Skin Facing From the Normal Map (words 58 - 60; the switch-off arm of Character Table only, U3).
					if (!sunSegArm) {
						const std::uint32_t f58 = w.U(S + 58);
						const float cosNs = w.F(S + 59), release = w.F(S + 60);
						sun["skinFacingFromNormalMap"] = { { "switchReachedKernel", (f58 & 1u) != 0u }, { "ran", (f58 & 2u) != 0u }, { "skinMark", (f58 & 4u) != 0u }, { "fadeNearOwnBumps", (f58 & 8u) != 0u },  // (V1 F2)
							{ "smoothDotShading", cosNs }, { "releaseDistance", release } };
						if ((f58 & 1u) != 0u)
							lines.push_back((f58 & 2u) != 0u ?
								std::format("  skin facing from the normal map: runs here; smooth vs shading normal {:.1f} degrees, own-skin hits nearer than {:.2f} u on the same stretch of skin released; soft terminator not applied; own exits with no own entry nearer released (V1 F1); near own bumps {}",
									std::acos(std::clamp(cosNs, -1.0f, 1.0f)) * 57.29578f, release, (f58 & 8u) != 0u ? "faded by the disagreement (V1 F2)" : "block (fade off)") :
								std::format("  skin facing from the normal map: not at this pixel ({})", (f58 & 4u) == 0u ? "no skin mark" :
									!haveNsh ? "no shading normal" : "not an opaque traced skin triangle with a surface record, or the normals more than 87 degrees apart"));
					}
				}
			} else {
				lines.push_back("SUN -- not traced (no sun this frame: the trace ran for the RT Geometry view only)");
			}
			const std::uint32_t count = std::min(w.U(S + 26), kProbeSunCandMax);
			std::vector<Candidate> all;
			for (std::uint32_t n = 0; n < count; ++n)
				all.push_back(ReadCandidate(w, S + kProbeSunCandBase + n * kProbeCandWords, n));
			json rays = json::array();
			std::uint32_t blockedRays = 0;
			for (std::uint32_t i = 0; i < kProbeSunRays; ++i) {
				const std::uint32_t R = S + 64 + i * kProbeSunRayWords;
				if (w.U(R) != i + 1)
					continue;
				const bool blocked = w.U(R + 1) != 0u;
				blockedRays += blocked ? 1u : 0u;
				std::vector<Candidate> mine;
				for (const auto& c : all)
					if (c.light == i)
						mine.push_back(c);
				std::stable_sort(mine.begin(), mine.end(), [](const Candidate& a, const Candidate& b) { return a.t < b.t; });
				json cj = json::array();
				lines.push_back(std::format("  ray {}: {}{} dir {} -- {} candidates", i + 1, blocked ? "BLOCKED" : "lit", blocked ? std::format(" at t={:.1f}", w.F(R + 2)) : std::string(),
					VecText(w.V(R + 4)), mine.size()));
				for (const auto& c : mine) {
					cj.push_back(CandidateJson(a_capture, c));
					lines.push_back(CandidateText(a_capture, c));
				}
				rays.push_back({ { "ray", i + 1 }, { "blocked", blocked }, { "tHit", w.F(R + 2) }, { "closestHit", w.U(R + 3) != 0u }, { "direction", Vec(w.V(R + 4)) },
					{ "characterMask", w.U(R + 7) }, { "candidates", cj } });
			}
			sun["rayList"] = rays;
			sun["candidatesLost"] = w.U(S + 27);
			if (!(f & 64u)) {
				if ((f & 2u) && !(f & 4u) && w.U(S + 14) <= kProbeSunRays && blockedRays != w.U(S + 16))
					bad.push_back(std::format("sun: {} rays logged blocked but the trace counted {} hits", blockedRays, w.U(S + 16)));
				if (a_capture.sunVis.valid) {
					const int expect = static_cast<int>(std::lround(std::clamp(vis, 0.0f, 1.0f) * 255.0f));
					sun["textureVisByte"] = a_capture.sunVis.rgba[0];
					if ((f & 1u) && std::abs(expect - static_cast<int>(a_capture.sunVis.rgba[0])) > 1)
						bad.push_back(std::format("sun: production raw visibility byte {} != probe's {:.3f} (byte {})", a_capture.sunVis.rgba[0], vis, expect));
				}
			}
			lines.push_back("");
		}
		j["sun"] = sun;

		j["selfCheck"] = { { "ok", bad.empty() }, { "mismatches", bad } };
		if (!a_capture.pointTraced && !a_capture.sunTraced)
			lines.push_back("Nothing was traced on the probe frame (Ray Tracing off here, or no light reached the pixel).");
		lines.push_back(bad.empty() ? "SELF-CHECK: OK -- the probe agrees with the production outputs at this pixel." :
		                              std::format("SELF-CHECK: *** {} MISMATCH(ES) *** -- the probe does not match the production outputs:", bad.size()));
		for (const auto& m : bad)
			lines.push_back("  *** " + m);
		r.summary = bad.empty() ? std::format("probe #{} OK", a_capture.serial) : std::format("probe #{}: {} MISMATCH(ES)", a_capture.serial, bad.size());
		for (const auto& l : lines) {
			r.text += l;
			r.text += '\n';
		}
		return r;
	}

	bool WriteFiles(const Result& a_result, const std::filesystem::path& a_dir, const std::string& a_stamp, std::string& o_error, std::filesystem::path* o_json)
	{
		std::error_code ec;
		std::filesystem::create_directories(a_dir, ec);
		const auto jsonPath = a_dir / std::format("ray-probe-{}.json", a_stamp);
		const auto textPath = a_dir / std::format("ray-probe-{}.txt", a_stamp);
		{
			std::ofstream out(jsonPath, std::ios::binary | std::ios::trunc);
			if (!out) {
				o_error = std::format("cannot write {}", jsonPath.string());
				return false;
			}
			out << a_result.json.dump(1, '\t', false, nlohmann::json::error_handler_t::replace);
		}
		{
			std::ofstream out(textPath, std::ios::binary | std::ios::trunc);
			if (!out) {
				o_error = std::format("cannot write {}", textPath.string());
				return false;
			}
			out << a_result.text;
		}
		if (o_json)
			*o_json = jsonPath;
		return true;
	}
}
