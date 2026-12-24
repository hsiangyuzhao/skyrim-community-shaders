// (R6, specs\spec-r6-r8.md 2.2 / 2.4) New Rules: Light Selection, the plugin's producer (R6Producer.h). Engine build only: the replay builds its own
// table from the census (tools\screplay\r6_table.h); this file uses the real per-light data the old Selector reads (FrameIn).

#include "R6Producer.h"

#include "Backend.h"
#include "SelectorInput.h"
#include "Utils/LightCensus.h"
#include "Utils/SteadyLight.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace RayTracingR6
{
	namespace P = RayTracingPointLights;
	using C = Util::LightCensus::Category;

	static_assert(kGroupRecords == RayTracingRT::kPointGroupRecords, "R6Producer.h kGroupRecords: Backend.h kPointGroupRecords");
	static_assert(kMaxEntries == P::kMaxSources, "R6Core.h kMaxEntries: the trace's source slots");
	static_assert(static_cast<double>(kFadeSeconds) == P::kFadeSeconds, "one fade time (spec 2.2.2: the old kFadeSeconds)");

	namespace
	{
		/// (46s) Static world lights (the steady position and the glide apply): fixtures, standalone, mesh-attached (PointLights.cpp SteadyCategory).
		bool SteadyCategory(C a_category) { return a_category == C::Fixture || a_category == C::Standalone || a_category == C::MeshAttached || a_category == C::FixtureShadow; }

		double DistSq(const double a[3], const double b[3])
		{
			const double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
			return x * x + y * y + z * z;
		}

		bool InBox(const double a_lo[3], const double a_hi[3], const double a_p[3], double a_margin)
		{
			for (int i = 0; i < 3; ++i)
				if (a_p[i] < a_lo[i] - a_margin || a_p[i] > a_hi[i] + a_margin)
					return false;
			return true;
		}

		/// (46x) Float to half rounded outward (PointLights.cpp HalfDirected, same rule).
		std::uint16_t HalfDirected(float a_value, bool a_down)
		{
			const float v = std::clamp(a_value, -65504.0f, 65504.0f);
			std::uint16_t h = DirectX::PackedVector::XMConvertFloatToHalf(v);
			const float back = DirectX::PackedVector::XMConvertHalfToFloat(h);
			const bool wrong = a_down ? back > v : back < v;
			if (wrong) {
				const bool negative = (h & 0x8000u) != 0;
				const bool magnitudeUp = a_down != negative ? false : true;
				if ((h & 0x7FFFu) == 0) {
					h = a_down ? 0x8001u : 0x0001u;
				} else if (magnitudeUp) {
					if ((h & 0x7FFFu) < 0x7BFFu)
						++h;
				} else {
					--h;
				}
			}
			return h;
		}

		/// One valid light of the frame, with everything its record needs.
		struct Light
		{
			const P::LightIn* in = nullptr;
			P::LightRead r;
			C category = C::Unknown;
			Util::LightCensus::Traits traits;
			double pos[3]{};  // the traced target: the steady position for a static world light, else its position
			double raw[3]{};  // this frame's position
			float radius = 0.0f, intensity = 0.0f;  // peak-held with Steady Light Selection (50n), else this frame's
			std::uint32_t serial = 0;
			float importance = 0.0f;
			std::uint8_t kind = 0;  // 0 world light, 1 the player's, 2 spell / effect (46d)
			std::uint32_t owner = 0;  // the carrier key (46e)
			bool native = false;  // the engine draws a shadow map for it: only where its mask channel is written, never how it is traced or ranked
			bool spot = false, beam = false, windowFill = false, softFill = false, direct = false, aimed = false, boxed = false,
				 staticWorld = false;
			bool distant = false;    // past Max Distance: no table entry, a group-only record
			bool forced = false;  // its engine shadow map was left out this frame (Stop Engine Shadow Maps): a guaranteed table entry
			double aim[3]{}, boxLo[3]{}, boxHi[3]{};
			float fillEmitter = 0.0f;
			// (R6 fix 54m) Merged Emitters: the cluster's mean minus this light's traced position, and the cluster's spread (0: not merged).
			double clusterOffset[3]{};
			float clusterSpread = 0.0f;
			std::uint64_t clusterMembers = 0;  // which lights the emitter stands for (0: its own)
		};
	}

	bool Producer::Holds(const void* a_light) const { return std::binary_search(held_.begin(), held_.end(), a_light, std::less<const void*>()); }

	void Producer::Clear()
	{
		core_.Clear();
		lights_.clear();
		entries_ = {};
		group_ = {};
		groupCount_ = 0;
		counts_ = {};
		clock_ = 0.0;
		lastQpc_ = 0;
		held_.clear();
		answers_.clear();
		mergedClusters_ = mergedLights_ = 0;
		clusterMembers_.clear();
		clusters_.clear();
	}

	std::uint32_t Producer::Select(P::Selector& io_sel, const P::Config& a_config, const double a_camera[3], const float a_rect[4], std::uint32_t a_frame,
		P::GpuSource* o_sources, const P::FrameIn& a_in, P::SelectorAsks& o_asks)
	{
		const std::int64_t start = a_in.qpc ? a_in.qpc() : 0;
		o_asks.Clear();
		// The Selector's per-frame outputs, as Select starts them.
		io_sel.published_ = false;
		io_sel.tags_.clear();
		io_sel.maskEntries_.clear();
		io_sel.reach_.clear();
		io_sel.decisions_.clear();
		io_sel.slotLabels_.clear();
		io_sel.emitterSlots_ = 0;
		io_sel.fillEmitter_.fill(0);
		io_sel.motion_.fill(0);
		io_sel.slotBeams_.fill(nullptr);
		io_sel.litListed_.clear();
		io_sel.stats_ = {};
		auto& stats = io_sel.stats_;
		std::fill_n(o_sources, P::kMaxSources, P::GpuSource{});
		group_ = {};
		groupCount_ = 0;
		counts_ = {};
		answers_.clear();
		// One clock (spec 2.2.5, D-4): real time between selections, at most 0.25 s a step (pauses, loading screens).
		const double dt = (lastQpc_ != 0 && a_in.qpc) ? std::clamp(static_cast<double>(start - lastQpc_) * a_in.msPerTick * 1e-3, 0.0, 0.25) : 0.0;
		lastQpc_ = start;
		clock_ += dt;
		mergedClusters_ = mergedLights_ = 0;
		auto finish = [&](std::uint32_t a_scan) {
			held_.clear();
			for (const auto& e : core_.Entries())
				if (e.serial != 0u && e.key)
					held_.push_back(e.key);
			std::sort(held_.begin(), held_.end(), std::less<const void*>());
			// One answer per address: a table entry's or a record's before any other (LampAnswer in its order).
			std::sort(answers_.begin(), answers_.end(), [](const auto& a, const auto& b) { return a.first != b.first ? std::less<const void*>()(a.first, b.first) : a.second.by < b.second.by; });
			answers_.erase(std::unique(answers_.begin(), answers_.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), answers_.end());
			stats.cpuMs = a_in.qpc ? static_cast<float>(static_cast<double>(a_in.qpc() - start) * a_in.msPerTick) : 0.0f;
			return a_scan;
		};
		if (!a_in.sceneReady || !a_in.listOk) {
			stats.readErrors += a_in.sceneReady ? 1 : 0;
			Counters ctr;
			core_.Step({}, a_config.maxSources, static_cast<float>(dt), ctr);  // every entry fades out (no light this frame)
			counts_.leave = ctr.leave;
			entries_ = {};
			return finish(0);
		}

		// The census (as Select: old classify mode asks it here; new mode answers from the peeked entry and logs the ask for the adapter).
		std::uint32_t classifyBudget = a_in.classifyBudget;
		const auto census = [&](const P::LightIn& a_light, float a_radius, C& o_category, Util::LightCensus::Traits& o_traits) {
			if (a_in.classify)
				return a_in.classify(a_light.light, a_radius, a_frame, classifyBudget, o_category, &o_traits);
			o_asks.classify.push_back({ a_light.light, a_radius });
			o_category = a_light.censusHit ? Util::LightCensus::CachedCategory(a_light.censusEntry, a_radius) : C::Unknown;
			o_traits = a_light.censusHit ? a_light.censusEntry.traits : Util::LightCensus::Traits{};
			return a_light.censusHit;
		};

		// --- Pass 1: validity, census, steady position, peak hold, score ---
		static thread_local std::vector<Light> lights;
		static thread_local std::vector<const P::LightIn*> order;
		lights.clear();
		order.clear();
		{
			static thread_local std::vector<const RE::BSLight*> seen;
			seen.clear();
			for (const auto& in : a_in.lights) {
				// One entry per light (a light in both engine lists once), the first listing.
				if (std::find(seen.begin(), seen.end(), in.light) != seen.end())
					continue;
				seen.push_back(in.light);
				order.push_back(&in);
			}
		}
		stats.lights = static_cast<std::uint32_t>(order.size());
		struct WindowSpot
		{
			double pos[3];
		};
		static thread_local std::vector<WindowSpot> windowSpots;
		windowSpots.clear();
		const double steadyAlpha = 1.0 - std::exp(-dt / P::kSteadyPositionSeconds);  // (50n) the 46s average as a time constant
		for (const P::LightIn* in : order) {
			if (!in->readOk) {
				++stats.readErrors;
				continue;
			}
			const P::LightRead& r = in->read;
			if (!r.niLight || !r.used || r.directional)
				continue;
			if (!std::isfinite(r.pos[0]) || !std::isfinite(r.pos[1]) || !std::isfinite(r.pos[2]) || !std::isfinite(r.radius) || !std::isfinite(r.fade) ||
				!std::isfinite(r.lodDimmer) || !std::isfinite(r.color[0]) || !std::isfinite(r.color[1]) || !std::isfinite(r.color[2])) {
				++stats.readErrors;
				continue;
			}
			++stats.used;
			if (!(r.radius > 0.0f))
				continue;
			io_sel.litListed_.push_back(in->light);
			// Negative lights take light away: never a shadow source.
			if (r.fade < 0.0f || r.color[0] < 0.0f || r.color[1] < 0.0f || r.color[2] < 0.0f) {
				++stats.negative;
				continue;
			}
			Light L;
			L.in = in;
			L.r = r;
			L.spot = r.shadow && r.spot;
			L.native = r.shadow && r.shadowIndex != 255;
			C category = C::Unknown;
			Util::LightCensus::Traits traits;
			census(*in, r.radius, category, traits);
			if (L.spot && a_config.interior && (category == C::WindowBeam || category == C::WindowFill || category == C::WindowGlow || traits.wsu))
				windowSpots.push_back({ { r.pos[0], r.pos[1], r.pos[2] } });  // (46x) the aim of a direct fill under it
			// A spot whose cone cannot be read keeps its engine shadow map: its shape is known nowhere else, and as a round light it would shine
			// outside its cone (its range sphere: 133695 units for a window beam).
			if (L.spot && !r.spotValid) {
				++counts_.spotNoCone;
				++stats.spotsInvalid;
				answers_.push_back({ in->light, { LampAnswer::NoCone, true } });
				continue;
			}
			if (traits.negative) {
				++stats.negative;
				continue;
			}
			L.category = category;
			L.traits = traits;
			L.beam = L.spot && category == C::WindowBeam;
			if (L.beam && !a_config.beams) {  // the user's Window Beams switch
				answers_.push_back({ in->light, { LampAnswer::UserExcluded, true } });
				continue;
			}
			// (53p) Window fills: the user's Trace Soft switch and strength (0: not traced) still decide whether they are traced at all.
			L.windowFill = category == C::WindowFill && !L.spot;
			if (L.windowFill && !(a_config.windowFill && a_config.windowFillStrength >= 1.0f / 14.0f)) {
				answers_.push_back({ in->light, { LampAnswer::UserExcluded, false } });
				continue;
			}
			const bool forced = a_config.forced && r.shadow && std::binary_search(a_config.forced->begin(), a_config.forced->end(), static_cast<const RE::BSLight*>(in->light));
			L.kind = (forced || L.beam) ? 0 : (category == C::Player ? 1 : (category == C::Effect ? 2 : 0));
			L.forced = forced;
			// (R6 settings) Player Lights / Spell / Effect Lights Cast RT Shadows (the tier knobs; Custom: PointLightsPlayer / PointLightsEffects), as the old
			// Select: off = the light is not traced at all and keeps the old shadows (its t57 word stays 0: AnswerOf). Forced lights
			// and window beams are always traced (kind 0).
			if ((L.kind == 1 && !a_config.player) || (L.kind == 2 && !a_config.effects)) {
				++counts_.userExcluded;
				answers_.push_back({ in->light, { LampAnswer::UserExcluded, L.spot } });
				continue;
			}
			// (46e) / (46q) The carrier key (as Select).
			if (a_config.owners && r.owner && L.kind != 1) {
				const auto it = std::lower_bound(a_config.owners->begin(), a_config.owners->end(), r.owner, [](const auto& a_entry, const void* a_key) { return a_entry.first < a_key; });
				if (it != a_config.owners->end() && it->first == r.owner)
					L.owner = it->second;
			} else if (a_config.owners && L.kind == 1 && a_config.playerCarrier && a_in.player) {
				const auto it = std::lower_bound(a_config.owners->begin(), a_config.owners->end(), a_in.player, [](const auto& a_entry, const void* a_key) { return a_entry.first < a_key; });
				if (it != a_config.owners->end() && it->first == a_in.player)
					L.owner = it->second;
			}
			// (50a) Lights Without a Visible Flame (the data-only test): Skip = no source (the user's setting), Soft = a soft fill source.
			const bool fillTest = traits.meshlessPlaced && !forced && !L.spot && !L.beam && L.kind == 0 && L.owner == 0 && SteadyCategory(category) &&
			                      !(traits.nearMeshDistance >= 0.0f && traits.nearMeshDistance <= P::kOwnMeshTolerance);
			if (fillTest && a_config.meshless == P::kMeshlessSkip) {
				answers_.push_back({ in->light, { LampAnswer::UserExcluded, false } });
				continue;
			}
			L.softFill = fillTest && a_config.meshless == P::kMeshlessSoft;
			L.serial = in->registrySerial;
			if (L.serial == 0u) {
				++counts_.noSerial;  // no identity: no presence can be kept for it
				continue;
			}
			auto& st = lights_[L.serial];
			st.seen = a_frame;
			L.raw[0] = r.pos[0];
			L.raw[1] = r.pos[1];
			L.raw[2] = r.pos[2];
			// (46s) Steady Flickering Lights: the light's rest point, else an average of its position (Utils/SteadyLight.h).
			L.staticWorld = !L.spot && !L.beam && L.kind == 0 && L.owner == 0 && SteadyCategory(category);
			if (L.staticWorld) {
				st.steadyParent = Util::SteadyLight::Follow(st.steady, st.steadyValid, r.pos, r.local, r.parentPos, r.hasParent, traits.moveAmplitude, steadyAlpha);
				st.steadyValid = true;
				std::copy_n(st.steady, 3, L.pos);
				stats.steadyParent += st.steadyParent ? 1 : 0;
				stats.steadyAverage += st.steadyParent ? 0 : 1;
			} else {
				st.steadyValid = false;
				std::copy_n(L.raw, 3, L.pos);
			}
			// (50n) Steady Light Selection (the user's setting): radius and intensity held at their flicker ceiling (authored steady LIGHs and spots as
			// they are), as the old Select reads them for its rules and records.
			const float rawIntensity = std::max({ r.color[0], r.color[1], r.color[2] }) * r.fade;
			L.radius = r.radius;
			L.intensity = rawIntensity;
			if (a_config.steadySelection) {
				const bool authoredSteady = traits.lighResolved && !traits.flickers;
				const bool fresh = !st.peakValid || clock_ - st.peakUpdated > P::kSteadyForgetSeconds;
				if (fresh || authoredSteady || L.spot) {
					st.peakRadius = r.radius;
					st.peakIntensity = rawIntensity;
					st.peakClock = clock_;
				} else if (st.peakUpdated != clock_) {
					if (r.radius >= st.peakRadius * P::kSteadyRefreshShare || rawIntensity >= st.peakIntensity * P::kSteadyRefreshShare)
						st.peakClock = clock_;
					st.peakRadius = std::max(st.peakRadius, r.radius);
					st.peakIntensity = std::max(st.peakIntensity, rawIntensity);
					if (clock_ - st.peakClock > P::kSteadyHoldSeconds) {
						const float decay = static_cast<float>(1.0 - std::exp(-std::clamp(clock_ - st.peakUpdated, 0.0, 0.25) / P::kSteadyDecaySeconds));
						st.peakRadius += (r.radius - st.peakRadius) * decay;
						st.peakIntensity += (rawIntensity - st.peakIntensity) * decay;
					}
				}
				st.peakValid = true;
				st.peakUpdated = clock_;
				L.intensity = st.peakIntensity;
				if (!L.spot) {
					L.radius = st.peakRadius;
					if (r.flags & P::kLightFlagInverseSquare)
						L.r.fadeZone = 1.0f / (L.radius * std::clamp(P::kIslFadeZoneBase / L.radius, 0.0f, 1.0f));
				}
			} else {
				st.peakValid = false;
			}
			if (!(L.radius > 0.0f) || !std::isfinite(L.radius) || !std::isfinite(L.intensity))
				continue;
			// (R6 settings) Max Distance (the tier value; Custom: PointLightsDistance), as the old Select's distance rule (forced lights and window beams
			// exempt): a light farther from the camera is no candidate for the table, so it gets no ray of its own; it stays in the shared estimate like a
			// light past Max Lights, behind the near ones. A table light that moves past it hands over as its presence falls.
			if (!L.forced && !L.beam && std::isfinite(a_config.maxDistance) && a_config.maxDistance > 0.0f &&
				DistSq(L.pos, a_camera) > static_cast<double>(a_config.maxDistance) * a_config.maxDistance) {
				++counts_.beyondDistance;
				L.distant = true;
			}
			// The traced area (the loaded cells; indoors the whole cell): outside it there is no geometry to trace.
			if (L.pos[0] < a_rect[0] || L.pos[1] < a_rect[1] || L.pos[0] > a_rect[2] || L.pos[1] > a_rect[3])
				continue;
			// R6's score (R6Core.h BoundedImportance: intensity x min(cover^2, 4), a spot's cover bounded by its cone).
			ScoreGeom g;
			g.rgb[0] = L.intensity;  // max(rgb) x fade = the (peak-held) intensity
			g.fade = 1.0f;
			g.radius = L.radius;
			for (int k = 0; k < 3; ++k)
				g.toLight[k] = static_cast<float>(L.pos[k] - a_camera[k]);
			if (L.spot) {
				g.cone = true;
				std::copy_n(r.dir, 3, g.dir);
				g.tanHalf = std::max(r.semiWidth, r.semiHeight);
			}
			L.importance = BoundedImportance(g);
			lights.push_back(L);
		}

		// --- Pass 2: the fill classes (46x), the soft fills' emitters (50a), the rooms' boxes (46x) ---
		const auto intensityBeforeFade = [](const Light& a) { return a.r.lodDimmer > 1e-4f ? a.intensity / a.r.lodDimmer : a.intensity; };
		for (auto& L : lights) {
			if (L.category != C::Fill || L.spot)
				continue;
			auto& st = lights_[L.serial];
			if (L.traits.fillPluginOnly) {
				bool fixture = L.traits.fillFixtureWord;
				for (std::size_t j = 0; j < lights.size() && !fixture; ++j) {
					const auto& c = lights[j];
					const bool fixtureLight = c.kind == 0 && c.owner == 0 && !c.spot && !c.beam && c.category != C::Fill &&
					                          (c.category == C::Fixture || c.category == C::FixtureShadow || c.traits.visibleFixture);
					fixture = fixtureLight && DistSq(c.pos, L.pos) <= 128.0 * 128.0;
				}
				if (fixture)
					continue;  // a fixture's light: a point source
			}
			// The window spot above it (within 128 u horizontally, at least 64 u higher; the nearest), else the last one seen within 2 s.
			const WindowSpot* above = nullptr;
			double bestSq = 128.0 * 128.0;
			for (const auto& s : windowSpots) {
				const double ex = s.pos[0] - L.pos[0], ey = s.pos[1] - L.pos[1];
				const double h2 = ex * ex + ey * ey;
				if (s.pos[2] > L.pos[2] + 64.0 && h2 <= bestSq) {
					bestSq = h2;
					above = &s;
				}
			}
			bool paired = false;
			if (above) {
				std::copy_n(above->pos, 3, L.aim);
				std::copy_n(above->pos, 3, st.aim);
				st.aimValid = true;
				st.aimClock = clock_;
				paired = true;
			} else if (st.aimValid && clock_ - st.aimClock <= 2.0) {
				std::copy_n(st.aim, 3, L.aim);
				paired = true;
			}
			if (!(L.traits.fillDirectName || paired))
				continue;  // an ambient fill: a point source (one list: its score decides)
			const float mx = std::max({ L.r.color[0], L.r.color[1], L.r.color[2] });
			const float mn = std::min({ L.r.color[0], L.r.color[1], L.r.color[2] });
			if (intensityBeforeFade(L) < 1.0f || !(mn > 1e-4f) || mx > mn * 1.3f)
				continue;
			L.direct = true;
			L.aimed = paired;
			L.softFill = false;
		}
		if (a_config.meshless == P::kMeshlessSoft) {
			// (50a) Soft: the emitter radius = the distance to the nearest visible emitter within the snap distance (the snap distance when none),
			// smoothed with time constant kFillEmitterSeconds.
			const double searchSq = static_cast<double>(a_config.snapDistance) * a_config.snapDistance;
			const float alpha = static_cast<float>(1.0 - std::exp(-dt / static_cast<double>(P::kFillEmitterSeconds)));
			for (auto& L : lights) {
				if (!L.softFill)
					continue;
				double bestSq = searchSq;
				bool any = false;
				for (const auto& c : lights) {
					if (&c == &L || !c.traits.visibleFixture || c.softFill || c.kind != 0 || c.owner != 0 || c.spot || c.direct || c.windowFill)
						continue;
					const double d = DistSq(c.pos, L.pos);
					if (d < bestSq) {
						bestSq = d;
						any = true;
					}
				}
				const float target = any ? static_cast<float>(std::sqrt(bestSq)) : a_config.snapDistance;
				auto& st = lights_[L.serial];
				const float radius = (st.fillValid && std::isfinite(st.fillEmitter)) ? st.fillEmitter + (target - st.fillEmitter) * alpha : target;
				st.fillEmitter = radius;
				st.fillValid = true;
				L.fillEmitter = std::isfinite(radius) ? std::clamp(radius, 1.0f, a_config.snapDistance) : a_config.snapDistance;
				stats.fillSoftNear += any ? 1 : 0;
				stats.fillSoftFar += any ? 0 : 1;
			}
		}
		for (auto& L : lights) {
			if (!L.windowFill)
				continue;
			// (53p) A window fill's emitter: min(sqrt(ISL size bias), 0.4 x radius) within [16, 320] u.
			const bool isl = (L.r.flags & P::kLightFlagInverseSquare) != 0u;
			const float islSize = isl ? std::sqrt(std::max(L.r.sizeBias, 0.0f)) : 0.0f;
			const float radiusShare = P::kWindowFillRadiusShare * std::max(L.radius, 0.0f);
			const float e = std::min(islSize > 0.0f ? islSize : radiusShare, radiusShare);
			L.fillEmitter = std::isfinite(e) ? std::clamp(e, P::kWindowFillMin, P::kWindowFillMax) : P::kWindowFillMin;
			++stats.windowFillCandidates;
		}
		if (a_config.interior && !lights.empty()) {
			// (46x) Portal-strict lights: ranked only inside their rooms' box (Light Limit Fix lights only their rooms' geometry), when their rooms read well
			// and the camera is in some known room. (The old rule that dropped such a light behind a portal was a view-dependent cut: gone.)
			const auto boxOf = [&a_in](RE::NiNode* a_node) -> P::RoomBox {
				for (const auto& b : a_in.roomBoxes)
					if (b.node == a_node)
						return b;
				P::RoomBox b;
				b.node = a_node;
				return b;
			};
			struct PortalState
			{
				bool rooms = false, readable = false, reaches = false;
				double lo[3]{}, hi[3]{};
			};
			static thread_local std::vector<PortalState> states;
			states.assign(lights.size(), PortalState{});
			bool cameraInRoom = false;
			for (std::size_t i = 0; i < lights.size(); ++i) {
				const auto& L = lights[i];
				if (L.spot || L.beam || !L.r.portalStrict || !L.r.portalGraph)
					continue;
				const P::RoomRead rooms = L.in->rooms;
				const bool read = L.in->roomsAsked && L.in->roomsOk;
				if (read && rooms.count == 0)
					continue;
				auto& s = states[i];
				s.rooms = true;
				s.readable = read && !rooms.overflow;
				bool any = false;
				for (std::uint32_t k = 0; k < rooms.count && s.readable; ++k) {
					const P::RoomBox b = boxOf(rooms.nodes[k]);
					if (b.state == P::RoomBox::kEmpty)
						continue;
					if (b.state != P::RoomBox::kValid) {
						s.readable = false;
						break;
					}
					for (int a = 0; a < 3; ++a) {
						s.lo[a] = any ? std::min(s.lo[a], b.lo[a]) : b.lo[a];
						s.hi[a] = any ? std::max(s.hi[a], b.hi[a]) : b.hi[a];
					}
					any = true;
					if (InBox(b.lo, b.hi, a_camera, 32.0))
						s.reaches = true;
				}
				const double lightPos[3] = { L.r.pos[0], L.r.pos[1], L.r.pos[2] };
				if (s.readable && (!any || !InBox(s.lo, s.hi, lightPos, 64.0)))
					s.readable = false;
				if (s.readable && s.reaches)
					cameraInRoom = true;
			}
			stats.cameraInRoom = cameraInRoom;
			for (std::size_t i = 0; cameraInRoom && i < lights.size(); ++i) {
				auto& L = lights[i];
				const auto& s = states[i];
				if (!s.rooms)
					continue;
				if (!s.readable) {
					++stats.portalBadRooms;
					continue;
				}
				++stats.portalStrict;
				stats.portalAway += s.reaches ? 0 : 1;
				if (L.direct || L.softFill || L.windowFill)
					continue;  // spot[] holds their aim / emitter (as the old records: a box only for plain lights)
				L.boxed = true;
				std::copy_n(s.lo, 3, L.boxLo);
				std::copy_n(s.hi, 3, L.boxHi);
				++stats.portalBoxed;
			}
		}
		stats.candidates = static_cast<std::uint32_t>(lights.size());
		counts_.candidates = stats.candidates;

		// --- (R6 fix 54m) Merged Emitters: lights of one fixture cast from one emitter, their cluster's (Lightcuts, Walter et al. 2005: a cluster's
		// representative stands in for its members' visibility): a disc at the members' mean with radius = the distance to the farthest, when that is
		// wider than the Light Size. Plain point lights of the same kind and carrier only (no spot, beam, aimed / direct fill, window fill or soft fill:
		// their emitters are their own). Each light keeps its own entry, presence, ranking and group weight; only its rays' target changes. A light of the
		// candelabra no longer casts from a 4-unit point inside its own fixture (the cups and arms as a stencil: hard star / claw shapes).
		// The clusters are kept from frame to frame, so the list changing with the view does not reshuffle them and make their emitters jump:
		//  1. a light stays in its cluster while it lies within kHold x Light Merge Distance of the centre; else it joins the nearest cluster within Light
		//     Merge Distance, else it starts one;
		//  2. centre and spread are of the members listed within the last kRemember seconds, so a member briefly gone still counts;
		//  3. a table entry whose cluster changed members drops its denoiser history like a new light's (below): it casts from another emitter.
		if (mergedEmitters_ && std::isfinite(a_config.remainderMergeDistance) && a_config.remainderMergeDistance > 0.0f) {
			constexpr double kHold = 1.5;
			constexpr double kRemember = 2.0;
			const double mergeSq = static_cast<double>(a_config.remainderMergeDistance) * a_config.remainderMergeDistance;
			const float lightSize = std::isfinite(a_config.emitter) ? std::max(a_config.emitter, 0.0f) : 0.0f;
			static thread_local std::vector<Light*> bySerialOrder;  // by serial: neither the lists' order nor an address decides
			bySerialOrder.clear();
			for (auto& L : lights)
				if (!L.spot && !L.beam && !L.direct && !L.windowFill && !L.softFill)
					bySerialOrder.push_back(&L);
			std::sort(bySerialOrder.begin(), bySerialOrder.end(), [](const Light* a, const Light* b) { return a->serial < b->serial; });
			for (Light* L : bySerialOrder) {
				const auto fits = [&](const Cluster& a_c, double a_reachSq) { return a_c.kind == L->kind && a_c.owner == L->owner && DistSq(a_c.centre, L->pos) <= a_reachSq; };
				std::uint32_t id = 0;
				const auto member = clusterMembers_.find(L->serial);
				if (member != clusterMembers_.end())
					if (const auto own = clusters_.find(member->second.cluster); own != clusters_.end() && fits(own->second, mergeSq * kHold * kHold))
						id = own->first;
				if (id == 0) {
					double best = 0.0;
					for (const auto& [cid, cluster] : clusters_)
						if (fits(cluster, mergeSq))
							if (const double d = DistSq(cluster.centre, L->pos); id == 0 || d < best) {
								best = d;
								id = cid;
							}
				}
				if (id == 0) {
					id = nextCluster_++;
					Cluster cluster;
					std::copy_n(L->pos, 3, cluster.centre);
					cluster.kind = L->kind;
					cluster.owner = L->owner;
					clusters_.emplace(id, cluster);
				}
				auto& m = clusterMembers_[L->serial];
				m.cluster = id;
				std::copy_n(L->pos, 3, m.pos);
				m.seen = clock_;
			}
			for (auto& [id, cluster] : clusters_) {
				std::fill_n(cluster.sum, 3, 0.0);
				cluster.members = 0;
				cluster.listed = 0;
				cluster.memberHash = 0;
				cluster.spread = 0.0f;
			}
			std::erase_if(clusterMembers_, [&](const auto& a_m) { return clock_ - a_m.second.seen > kRemember; });
			for (const auto& [serial, m] : clusterMembers_) {
				auto& cluster = clusters_.at(m.cluster);
				for (int k = 0; k < 3; ++k)
					cluster.sum[k] += m.pos[k];
				++cluster.members;
				cluster.listed += m.seen == clock_ ? 1u : 0u;
				cluster.memberHash = cluster.memberHash * 0x100000001B3ull + serial;  // in serial order
			}
			std::erase_if(clusters_, [](const auto& a_c) { return a_c.second.members == 0; });
			for (auto& [id, cluster] : clusters_)
				for (int k = 0; k < 3; ++k)
					cluster.centre[k] = cluster.sum[k] / cluster.members;
			for (const auto& [serial, m] : clusterMembers_) {
				auto& cluster = clusters_.at(m.cluster);
				if (const float d = static_cast<float>(std::sqrt(DistSq(cluster.centre, m.pos))); std::isfinite(d))
					cluster.spread = std::max(cluster.spread, d);
			}
			for (const auto& [id, cluster] : clusters_)
				if (cluster.members >= 2 && cluster.listed > 0 && cluster.spread > lightSize) {
					++mergedClusters_;
					mergedLights_ += cluster.listed;
				}
			for (Light* L : bySerialOrder) {
				const auto& cluster = clusters_.at(clusterMembers_.at(L->serial).cluster);
				if (cluster.members < 2 || !(cluster.spread > lightSize))
					continue;
				for (int k = 0; k < 3; ++k)
					L->clusterOffset[k] = cluster.centre[k] - L->pos[k];
				L->clusterSpread = cluster.spread;
				L->clusterMembers = cluster.memberHash;
			}
		} else {
			clusterMembers_.clear();
			clusters_.clear();
		}

		// --- The core: one list, one score, presence per entry ---
		static thread_local std::vector<Candidate> cands;
		cands.clear();
		for (const auto& L : lights) {
			if (L.distant)
				continue;
			Candidate c;
			c.serial = L.serial;
			// (R6 settings) A forced light (its engine shadow map was left out this frame: without a ray it has no shadow at all) ranks above every
			// other light, as its infinite score in the old Select: a guaranteed table entry (never capped). At most 4 such lights (SkipShadowMap).
			c.importance = L.forced ? std::numeric_limits<float>::max() : L.importance;
			c.key = L.in->light;
			c.owner = L.r.owner;
			for (int k = 0; k < 3; ++k)
				c.pos[k] = static_cast<float>(L.pos[k]);
			cands.push_back(c);
		}
		Counters ctr;
		core_.Step(cands, a_config.maxSources, static_cast<float>(dt), ctr);
		counts_.enter = ctr.enter;
		counts_.leave = ctr.leave;
		counts_.fadeDropped = ctr.fadeDropped;
		stats.slotChanges = ctr.enter;

		// --- Records, tags, mask entries ---
		const std::uint32_t contactBits = a_config.ssplsNonRT ?
		                                      static_cast<std::uint32_t>(std::lround(std::clamp(std::isfinite(a_config.ssplsContact) ? a_config.ssplsContact : 0.0f, 0.0f, 31.875f) * 8.0f)) :
		                                      0u;
		const std::uint32_t tagFlags = (a_config.ssplsNonRT ? (P::kTagSSPLSNonRT | (contactBits << P::kTagContactShift)) : 0u) | (a_config.waterBed ? P::kTagWaterBed : 0u);
		const std::uint32_t windowCode = static_cast<std::uint32_t>(
			std::clamp(std::lround((1.0f - std::clamp(std::isfinite(a_config.windowFillStrength) ? a_config.windowFillStrength : 1.0f, 0.0f, 1.0f)) * 7.0f), 0l, 7l));
		const auto packRoomBox = [&](const double (&a_lo)[3], const double (&a_hi)[3], float* o_spot) {
			std::uint16_t h[6];
			for (int k = 0; k < 3; ++k) {
				h[k] = HalfDirected(static_cast<float>(a_lo[k] - a_camera[k] - 48.0), true);
				h[3 + k] = HalfDirected(static_cast<float>(a_hi[k] - a_camera[k] + 48.0), false);
			}
			const std::uint32_t packed[3] = { h[0] | (static_cast<std::uint32_t>(h[1]) << 16), h[2] | (static_cast<std::uint32_t>(h[3]) << 16),
				h[4] | (static_cast<std::uint32_t>(h[5]) << 16) };
			std::memcpy(o_spot, packed, sizeof(packed));
		};
		// A light's record (PointLights.cpp's record rules for a group of one light). o_fill: the denoiser's fill emitter byte; o_emitter: kSourceEmitter.
		const auto buildRecord = [&](const Light& L, const double (&a_shown)[3], P::GpuSource& out, std::uint8_t& o_fill, bool& o_emitter) {
			out = {};
			o_fill = 0;
			o_emitter = false;
			for (int k = 0; k < 3; ++k)
				out.posRadius[k] = static_cast<float>(a_shown[k] + L.clusterOffset[k] - a_camera[k]);  // (54m) a merged light: its cluster's mean
			out.posRadius[3] = L.radius;
			out.atten[0] = 1.0f / std::max(L.radius, 1.0f);
			out.atten[1] = L.r.fadeZone;
			out.atten[2] = L.r.sizeBias;
			out.atten[3] = L.intensity;
			const bool isl = (L.r.flags & P::kLightFlagInverseSquare) != 0;
			out.info[0] = (isl ? P::kSourceISL : 0u) | (L.native ? P::kSourceNative : 0u);
			float clearance = std::min(a_config.clearance, L.radius * 0.5f);
			if (L.kind != 0) {
				if (L.kind == 1 && L.owner == 0)
					out.info[0] |= P::kSourceNoPlayer;
				clearance = std::min(a_config.ownClearance, L.radius * 0.5f);
			}
			if (L.spot) {
				out.info[0] |= P::kSourceSpot | (L.beam ? P::kSourceBeam : 0u);
				std::copy_n(L.r.dir, 3, out.spot);
				out.spot[3] = std::max(L.r.semiWidth, L.r.semiHeight);
				std::memcpy(&out.info[2], &L.r.falloff, sizeof(float));
				if (L.beam)
					clearance = 0.0f;  // the light is outside the interior
			} else if (L.direct) {
				if (L.aimed) {
					out.info[0] |= P::kSourceAim;
					for (int k = 0; k < 3; ++k)
						out.spot[k] = static_cast<float>(L.aim[k] - a_camera[k]);
					clearance = 0.0f;
				} else {
					out.info[0] |= P::kSourceEmitter;
					out.spot[3] = std::clamp(a_config.directEmitter, 0.0f, 64.0f);
					o_emitter = true;
				}
			} else if (L.windowFill || L.softFill) {
				const float radius = std::clamp(std::isfinite(L.fillEmitter) ? L.fillEmitter : a_config.snapDistance, 1.0f, 255.0f * P::kFillEmitterByteUnits);
				out.info[0] |= P::kSourceEmitter | P::kSourceFill | (L.windowFill ? P::kSourceWindowFill : 0u);
				out.spot[3] = radius;
				o_fill = static_cast<std::uint8_t>(std::clamp(std::lround(radius / P::kFillEmitterByteUnits), 1l, 255l));
			} else if (L.boxed) {
				packRoomBox(L.boxLo, L.boxHi, out.spot);
				out.info[0] |= P::kSourceRoomBox;
			}
			// (R6 fix 54m) Merged Emitters: the cluster's disc (spot[3]; a room box keeps spot[0..2]); the denoiser gets its radius per slot (its
			// penumbra width), as the old 50o merge emitter.
			if (L.clusterSpread > 0.0f && !L.spot && !L.direct && !L.windowFill && !L.softFill) {
				const float radius = std::clamp(L.clusterSpread, 1.0f, 255.0f * P::kFillEmitterByteUnits);
				out.info[0] |= P::kSourceEmitter;
				out.spot[3] = radius;
				o_fill = static_cast<std::uint8_t>(std::clamp(std::lround(radius / P::kFillEmitterByteUnits), 1l, 255l));
			}
			std::uint32_t clearanceBits;
			std::memcpy(&clearanceBits, &clearance, sizeof(clearanceBits));
			out.info[1] = clearanceBits;
			out.info[3] = L.owner & 0xFFFFFFu;
		};
		const auto presenceBits = [](float a_p) {
			return static_cast<std::uint32_t>(std::lround(std::clamp(std::isfinite(a_p) ? a_p : 0.0f, 0.0f, 1.0f) * 255.0f)) << P::kSourceKeepShift;
		};
		// The listed lights by serial (the core's entries name their light by serial).
		static thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> bySerial;
		bySerial.clear();
		for (std::uint32_t i = 0; i < lights.size(); ++i)
			bySerial.emplace_back(lights[i].serial, i);
		std::sort(bySerial.begin(), bySerial.end());
		const auto lightOf = [&](std::uint32_t a_serial) -> Light* {
			const auto it = std::lower_bound(bySerial.begin(), bySerial.end(), std::make_pair(a_serial, 0u));
			return (it != bySerial.end() && it->first == a_serial) ? &lights[it->second] : nullptr;
		};
		static thread_local std::vector<const RE::BSLight*> listed;  // every light of this frame's lists (sorted)
		listed.clear();
		for (const P::LightIn* in : order)
			listed.push_back(in->light);
		std::sort(listed.begin(), listed.end(), std::less<const void*>());
		constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
		std::uint32_t scan = 0;
		std::array<std::int32_t, kMaxEntries> entryLight;  // index into lights (-1: its light is not listed / valid this frame)
		entryLight.fill(-1);
		for (std::uint32_t s = 0; s < kMaxEntries; ++s) {
			const Entry& e = core_.Entries()[s];
			auto& es = entries_[s];
			if (e.serial == 0u) {
				es = {};  // freed: its glide and record go with it
				continue;
			}
			Light* L = lightOf(e.serial);
			const bool fresh = es.serial != e.serial;
			auto& out = o_sources[s];
			if (L) {
				entryLight[s] = static_cast<std::int32_t>(L - lights.data());
				double before[3];
				std::copy_n(es.shown, 3, before);
				es.glides = L->staticWorld && !L->direct;
				if (fresh || !es.glides) {
					std::copy_n(L->pos, 3, es.shown);
				} else {
					// (53q) B1 glide: follow the light's own motion at once, close the rest of the way to the steady position at most
					// kGlideDegPerSecond seen from the camera (the steady position's snap moves the shadow slowly instead of at once).
					for (int k = 0; k < 3; ++k)
						es.shown[k] += L->raw[k] - es.raw[k];
					const double rem = std::sqrt(DistSq(es.shown, L->pos));
					const double step = std::sin(std::clamp(P::kGlideDegPerSecond * dt, 0.0, 10.0) * kDegToRad) * std::max(std::sqrt(DistSq(es.shown, a_camera)), 1.0);
					if (!std::isfinite(rem) || !std::isfinite(step) || rem <= step)
						std::copy_n(L->pos, 3, es.shown);
					else
						for (int k = 0; k < 3; ++k)
							es.shown[k] += (L->pos[k] - es.shown[k]) * (step / rem);
				}
				std::copy_n(L->raw, 3, es.raw);
				// (46d) Slot motion: a new light in the entry drops the denoiser's whole history; else the distance its shadow origin moved.
				// What moved is the emitter its rays aim at; one that stands for other lights now is another emitter.
				double emitter[3];
				for (int k = 0; k < 3; ++k) {
					before[k] += es.clusterOffset[k];
					emitter[k] = es.shown[k] + L->clusterOffset[k];
				}
				const double moved = std::max(std::sqrt(DistSq(before, emitter)), static_cast<double>(std::abs(L->clusterSpread - es.clusterSpread)));
				io_sel.motion_[s] = (fresh || es.clusterMembers != L->clusterMembers) ? 255 : static_cast<std::uint8_t>(std::clamp(moved / P::kMotionFullUnits * 255.0, 0.0, 255.0));
				std::copy_n(L->clusterOffset, 3, es.clusterOffset);
				es.clusterSpread = L->clusterSpread;
				es.clusterMembers = L->clusterMembers;
				buildRecord(*L, es.shown, out, es.fillByte, es.emitter);
				es.serial = e.serial;
				es.record = out;
				std::copy_n(a_camera, 3, es.recordCamera);
				es.boxed = (out.info[0] & P::kSourceRoomBox) != 0u;
				std::copy_n(L->boxLo, 3, es.boxLo);
				std::copy_n(L->boxHi, 3, es.boxHi);
				es.beam = L->beam ? L->in->light : nullptr;
			} else if (!fresh) {
				// Its light left the lists (or the floor) while the entry fades out: its last record, at its world position, presence falling.
				out = es.record;
				for (int k = 0; k < 3; ++k)
					out.posRadius[k] = static_cast<float>(out.posRadius[k] + (es.recordCamera[k] - a_camera[k]));
				if (es.boxed)
					packRoomBox(es.boxLo, es.boxHi, out.spot);
				if (out.info[0] & P::kSourceAim)
					for (int k = 0; k < 3; ++k)
						out.spot[k] = static_cast<float>(out.spot[k] + (es.recordCamera[k] - a_camera[k]));
				es.record = out;
				std::copy_n(a_camera, 3, es.recordCamera);
				io_sel.motion_[s] = 0;
			} else {
				continue;  // (not reached: a new entry is always a listed light)
			}
			out.info[0] = (out.info[0] & 0x0000FFFFu) | presenceBits(e.presence);  // presence in the keep byte; strength byte 0 (full)
			if (!L)
				out.info[0] |= P::kSourceLeaving;
			io_sel.fillEmitter_[s] = es.fillByte;
			if (es.emitter)
				io_sel.emitterSlots_ |= 1ull << s;
			io_sel.slotBeams_[s] = es.beam;
			scan = std::max(scan, s + 1);
			++stats.sources;
			stats.spots += (out.info[0] & P::kSourceSpot) ? 1 : 0;
			stats.beams += (out.info[0] & P::kSourceBeam) ? 1 : 0;
			stats.native += (out.info[0] & P::kSourceNative) ? 1 : 0;
			stats.carried += out.info[3] ? 1 : 0;
			stats.windowFillSources += (out.info[0] & P::kSourceWindowFill) ? 1 : 0;
			++counts_.table;
		}
		// Tags: each table light its entry's source. No kTagNative: whether the engine also draws a shadow map for a light changes nothing here. A spot has
		// no source of its own in Lighting (its cone is only in the engine's mask): its mask source, and that its channel holds the answer (kTagRemainder).
		const auto hasMask = [](const Light& L) { return L.native && L.r.shadowIndex < 4; };
		const auto tagOf = [&](const Light& L, std::uint32_t s) -> std::uint32_t {
			if (!L.spot)
				return ((s + 1) & P::kTagSourceMask) | tagFlags | (L.windowFill && windowCode ? P::EncodeTagCode(windowCode) : 0u);
			return hasMask(L) ? (((s + 1) & P::kTagSourceMask) << P::kTagMaskSourceShift) | P::kTagRemainder : 0u;
		};
		const auto maskOf = [&](const Light& L, std::uint32_t s) {
			P::MaskEntry m;
			m.light = L.in->light;
			m.channel = L.r.shadowIndex;
			m.source = s < kMaxEntries ? s + 1 : 0u;  // kMaxEntries: a group-only light (the ratio alone)
			m.spot = L.spot;
			for (int k = 0; k < 3; ++k) {
				m.pos[k] = static_cast<float>(L.pos[k] - a_camera[k]);
				m.world[k] = L.pos[k];
			}
			std::copy_n(L.r.dir, 3, m.dir);
			std::copy_n(L.r.right, 3, m.right);
			std::copy_n(L.r.up, 3, m.up);
			m.semiWidth = L.r.semiWidth;
			m.semiHeight = L.r.semiHeight;
			m.falloff = L.r.falloff;
			return m;
		};
		std::array<bool, kMaxEntries> tagged{};
		for (std::uint32_t s = 0; s < kMaxEntries; ++s) {
			auto& es = entries_[s];
			if (core_.Entries()[s].serial == 0u)
				continue;
			if (entryLight[s] >= 0) {
				const Light& L = lights[static_cast<std::size_t>(entryLight[s])];
				es.tag = tagOf(L, s);
				es.mask = hasMask(L);
				if (es.mask)
					es.maskEntry = maskOf(L, s);
				answers_.push_back({ L.in->light, { LampAnswer::Table, L.spot } });
				if (es.tag)
					io_sel.tags_.emplace_back(L.in->light, es.tag);
				if (es.mask)
					io_sel.maskEntries_.push_back(es.maskEntry);
				tagged[s] = true;
			} else {
				// Gone from the lists: Light Limit Fix's fading copy of it (PointLightTagGone) keeps its tag while the entry fades, unless another light
				// now holds the address (then that light is listed: no tag to a stranger).
				const void* key = core_.Entries()[s].key;
				if (es.tag && key && !std::binary_search(listed.begin(), listed.end(), static_cast<const RE::BSLight*>(key), std::less<const void*>())) {
					io_sel.tags_.emplace_back(static_cast<const RE::BSLight*>(key), es.tag);
					answers_.push_back({ key, { LampAnswer::Table, (es.record.info[0] & P::kSourceSpot) != 0u } });
				}
			}
		}
		// Exact duplicates (the core merged them into their entry): the same light listed under another address reads the same entry.
		for (const auto& L : lights) {
			if (core_.EntryOf(L.serial) >= 0 || !L.r.owner)
				continue;
			for (std::uint32_t s = 0; s < kMaxEntries; ++s) {
				if (!tagged[s] || entryLight[s] < 0)
					continue;
				const Light& E = lights[static_cast<std::size_t>(entryLight[s])];
				Candidate a, b;
				a.serial = L.serial;
				a.owner = L.r.owner;
				b.serial = E.serial;
				b.owner = E.r.owner;
				for (int k = 0; k < 3; ++k) {
					a.pos[k] = static_cast<float>(L.pos[k]);
					b.pos[k] = static_cast<float>(E.pos[k]);
				}
				if (SameLight(a, b)) {
					if (const std::uint32_t t = tagOf(L, s))
						io_sel.tags_.emplace_back(L.in->light, t);
					answers_.push_back({ L.in->light, { LampAnswer::Table, L.spot } });
					break;
				}
			}
		}

		// --- Group-only records (spec 2.3 "lights past the table also read R"): the next valid lights, strongest first, those past Max
		// Distance last, ties by serial ---
		{
			static thread_local std::vector<std::uint32_t> rest;
			rest.clear();
			for (std::uint32_t i = 0; i < lights.size(); ++i)
				if (core_.EntryOf(lights[i].serial) < 0 && std::isfinite(lights[i].importance) && lights[i].importance > 0.0f)  // also those too small on screen for the table: they light what is near them
					rest.push_back(i);
			std::sort(rest.begin(), rest.end(), [&](std::uint32_t a, std::uint32_t b) {
				const auto& la = lights[a];
				const auto& lb = lights[b];
				if (la.distant != lb.distant)
					return lb.distant;
				return la.importance != lb.importance ? la.importance > lb.importance : la.serial < lb.serial;
			});
			const auto candidateOf = [](const Light& L) {
				Candidate c;
				c.serial = L.serial;
				c.owner = L.r.owner;
				for (int k = 0; k < 3; ++k)
					c.pos[k] = static_cast<float>(L.pos[k]);
				return c;
			};
			static thread_local std::vector<std::uint32_t> chosen;
			chosen.clear();
			std::uint32_t valid = 0;
			for (const std::uint32_t i : rest) {
				const Candidate ci = candidateOf(lights[i]);
				bool duplicate = false;
				for (std::uint32_t s = 0; s < kMaxEntries && !duplicate; ++s)
					duplicate = entryLight[s] >= 0 && SameLight(ci, candidateOf(lights[static_cast<std::size_t>(entryLight[s])]));
				for (std::size_t c = 0; c < chosen.size() && !duplicate; ++c)
					duplicate = SameLight(ci, candidateOf(lights[chosen[c]]));
				if (duplicate) {
					answers_.push_back({ lights[i].in->light, { LampAnswer::Group, lights[i].spot } });  // as the light it doubles
					continue;
				}
				++valid;
				if (chosen.size() < kGroupRecords)
					chosen.push_back(i);
				else
					answers_.push_back({ lights[i].in->light, { LampAnswer::PastCapacity, lights[i].spot } });
			}
			for (std::size_t c = 0; c < chosen.size(); ++c) {
				const Light& L = lights[chosen[c]];
				std::uint8_t fill;
				bool emitter;
				buildRecord(L, L.pos, group_[c], fill, emitter);
				group_[c].info[0] = (group_[c].info[0] & 0x0000FFFFu) | presenceBits(1.0f);  // past the table: the whole light joins the group
				answers_.push_back({ L.in->light, { LampAnswer::Group, L.spot } });
				if (hasMask(L)) {  // the game's mask channel of a light without a slot: the ratio (and a spot's cone)
					io_sel.maskEntries_.push_back(maskOf(L, kMaxEntries));
					if (L.spot)
						io_sel.tags_.emplace_back(L.in->light, P::kTagRemainder);
				}
			}
			groupCount_ = static_cast<std::uint32_t>(chosen.size());
			counts_.groupOnly = groupCount_;
			counts_.capLights = valid - groupCount_;
			stats.capped = counts_.capLights;
		}

		std::sort(io_sel.tags_.begin(), io_sel.tags_.end(), [](const auto& a, const auto& b) { return a.first < b.first || (a.first == b.first && a.second < b.second); });
		io_sel.tags_.erase(std::unique(io_sel.tags_.begin(), io_sel.tags_.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), io_sel.tags_.end());

		// Diagnostics: the sources whose range covers the reach point (46s); the probe frame's slot labels (53z).
		if (a_config.reachPoint || a_config.labelSlots) {
			for (std::uint32_t s = 0; s < kMaxEntries; ++s) {
				if (entryLight[s] < 0)
					continue;
				const Light& L = lights[static_cast<std::size_t>(entryLight[s])];
				if (a_config.reachPoint) {
					const double d = std::sqrt(DistSq(L.pos, a_config.reachPoint));
					if (d <= L.radius) {
						P::Reach e;
						e.slot = s;
						e.kind = L.kind;
						e.category = static_cast<std::uint8_t>(L.category);
						e.native = L.native;
						e.spot = L.spot;
						e.steady = L.staticWorld;
						e.distance = static_cast<float>(d);
						e.radius = L.radius;
						e.intensity = L.intensity;
						e.members = 1;
						std::memcpy(e.label, L.traits.label, sizeof(e.label));
						e.label[sizeof(e.label) - 1] = '\0';
						io_sel.reach_.push_back(e);
					}
				}
				if (a_config.labelSlots) {
					P::SlotLabel e;
					e.slot = s;
					e.kind = L.kind;
					e.category = static_cast<std::uint8_t>(L.category);
					e.native = L.native;
					e.spot = L.spot;
					e.radius = L.radius;
					e.intensity = L.intensity;
					std::copy_n(L.pos, 3, e.pos);
					e.censusId = a_in.stableId ? a_in.stableId(L.in->light) : 0;
					e.members = 1;
					std::memcpy(e.label, L.traits.label, sizeof(e.label));
					e.label[sizeof(e.label) - 1] = '\0';
					io_sel.slotLabels_.push_back(e);
				}
			}
			std::sort(io_sel.reach_.begin(), io_sel.reach_.end(), [](const P::Reach& a, const P::Reach& b) { return a.distance < b.distance || (a.distance == b.distance && a.slot < b.slot); });
			if (io_sel.reach_.size() > 8)
				io_sel.reach_.resize(8);
		}
		// Forced lights (their shadow map was not drawn) without an entry read the ratio now (counted, as before).
		if (a_config.forced)
			for (const auto* light : *a_config.forced)
				if (std::none_of(io_sel.maskEntries_.begin(), io_sel.maskEntries_.end(), [&](const P::MaskEntry& a_entry) { return a_entry.light == light; }))
					++stats.forcedMissing;
		// Per-light state: dropped once the light is gone from the lists for 600 frames and holds no entry.
		if (a_frame % 300u == 0u)
			std::erase_if(lights_, [&](const auto& a_entry) { return a_frame - a_entry.second.seen > 600u && core_.EntryOf(a_entry.first) < 0; });
		return finish(scan);
	}
}
