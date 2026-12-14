#include "PointLights.h"

#include "Features/LightLimitFix.h"
#include "State.h"
#include "Utils/LightCensus.h"
#include "Utils/LightRegistry.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace RayTracingPointLights
{
	namespace
	{
		enum Reject : std::uint32_t
		{
			kRejectFaded = 0,
			kRejectRadius,
			kRejectIntensity,
			kRejectDistance,
			kRejectOutside,
			kRejectCategory,
			kRejectFrustum,
			kRejectUnused
		};

		/// What the selection needs of one light (plain data: filled under SEH).
		struct LightRead
		{
			RE::NiLight* niLight = nullptr;
			const void* owner = nullptr;  // (46e) the light's reference (GetUserData: its own, or a parent node's)
			float pos[3]{};
			float color[3]{};
			float fade = 0.0f;  // with lodDimmer, as LLF uploads it
			float radius = 0.0f, invRadius = 0.0f, fadeZone = 0.0f, sizeBias = 0.0f;
			float lodDimmer = 0.0f;
			std::uint32_t flags = 0;  // LightLimitFix::LightFlags
			std::uint32_t shadowIndex = 0;
			bool shadow = false;
			bool directional = false;
			bool used = false;  // LLF uploads it
			// (46c) Spot shadow lights: the cone of their shadow map (the engine's spot mask: 1 - r^falloff, r = the
			// projected distance from the axis, 1 at the frustum's half width).
			bool spot = false;
			bool spotValid = false;
			bool spotFromCamera = false;
			float dir[3]{}, right[3]{}, up[3]{};
			float semiWidth = 0.0f, semiHeight = 0.0f, falloff = 1.0f;
			// (46s) Steady position: the light's local offset (the engine's flicker moves it) and its parent node's world position.
			float local[3]{};
			float parentPos[3]{};
			bool hasParent = false;
			// (46x) Light Limit Fix's room rule (IsGlobalLight): portal-strict with a portal graph = only the geometry of its rooms.
			bool portalStrict = false;
			bool portalGraph = false;
		};

		/// (46x) The rooms (BSMultiBoundRoom) and portal shared nodes a portal-strict light lights (Light Limit Fix's room nodes).
		struct RoomRead
		{
			RE::NiNode* nodes[32]{};
			std::uint32_t count = 0;
			bool overflow = false;
		};

		__declspec(noinline) void ReadRoomsUnsafe(RE::BSLight* a_light, RoomRead& o)
		{
			for (auto* room : a_light->rooms) {
				if (!room)
					continue;
				if (o.count >= std::size(o.nodes)) {
					o.overflow = true;
					return;
				}
				// BSMultiBoundRoom : BSMultiBoundNode : NiNode (single inheritance; CommonLib only declares the class).
				o.nodes[o.count++] = reinterpret_cast<RE::NiNode*>(room);
			}
			for (auto* portal : a_light->portals) {
				auto* shared = portal ? portal->portalSharedNode.get() : nullptr;
				if (!shared)
					continue;
				if (o.count >= std::size(o.nodes)) {
					o.overflow = true;
					return;
				}
				o.nodes[o.count++] = shared;
			}
		}

		bool ReadRooms(RE::BSLight* a_light, RoomRead* o_read)
		{
			__try {
				ReadRoomsUnsafe(a_light, *o_read);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// (46x) A room node's world box (axis-aligned, conservative): its multi-bound (AABB, or OBB: the box around it for either
		/// reading of the rotation), else the node's bounding sphere. Empty = no bound at all (a portal without geometry): ignored.
		struct RoomBox
		{
			const RE::NiNode* node = nullptr;
			double lo[3]{}, hi[3]{};
			enum : std::uint8_t
			{
				kInvalid = 0,
				kValid,
				kEmpty
			} state = kInvalid;
		};

		bool IsKindOf(const RE::NiRTTI* a_rtti, const RE::NiRTTI* a_base)
		{
			for (int depth = 0; a_rtti && a_base && depth < 16; ++depth, a_rtti = a_rtti->GetBaseRTTI())
				if (a_rtti == a_base)
					return true;
			return false;
		}

		__declspec(noinline) void RoomBoxUnsafe(RE::NiNode* a_node, RoomBox& o)
		{
			static const auto* multiBoundNodeRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSMultiBoundNode }.get();
			static const auto* aabbRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSMultiBoundAABB }.get();
			static const auto* obbRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSMultiBoundOBB }.get();
			double center[3]{}, extent[3]{};
			bool have = false;
			if (IsKindOf(a_node->GetRTTI(), multiBoundNodeRtti)) {
				auto* multiBound = static_cast<RE::BSMultiBoundNode*>(a_node)->GetRuntimeData().multiBound.get();
				auto* shape = multiBound ? multiBound->data.get() : nullptr;
				const auto* rtti = shape ? shape->GetRTTI() : nullptr;
				if (rtti && (rtti == aabbRtti || rtti == obbRtti)) {
					const auto* box = static_cast<const RE::BSMultiBoundAABB*>(shape);
					const double size[3] = { std::abs(box->size.x), std::abs(box->size.y), std::abs(box->size.z) };
					center[0] = box->center.x;
					center[1] = box->center.y;
					center[2] = box->center.z;
					if (rtti == obbRtti) {
						const auto& m = static_cast<const RE::BSMultiBoundOBB*>(shape)->rotation;
						for (int i = 0; i < 3; ++i) {
							double rows = 0.0, cols = 0.0;
							for (int j = 0; j < 3; ++j) {
								rows += std::abs(static_cast<double>(m.entry[i][j])) * size[j];
								cols += std::abs(static_cast<double>(m.entry[j][i])) * size[j];
							}
							extent[i] = std::max(rows, cols);
						}
					} else {
						std::copy_n(size, 3, extent);
					}
					have = true;
				}
			}
			if (!have) {
				const auto& bound = a_node->worldBound;
				if (!(bound.radius > 0.0f)) {
					o.state = std::isfinite(bound.radius) ? RoomBox::kEmpty : RoomBox::kInvalid;
					return;
				}
				center[0] = bound.center.x;
				center[1] = bound.center.y;
				center[2] = bound.center.z;
				extent[0] = extent[1] = extent[2] = bound.radius;
			}
			for (int i = 0; i < 3; ++i) {
				if (!std::isfinite(center[i]) || !std::isfinite(extent[i]) || std::abs(center[i]) > 1e7 || extent[i] > 65536.0)
					return;  // invalid
				o.lo[i] = center[i] - extent[i];
				o.hi[i] = center[i] + extent[i];
			}
			o.state = RoomBox::kValid;
		}

		bool ReadRoomBox(RE::NiNode* a_node, RoomBox* o_box)
		{
			__try {
				RoomBoxUnsafe(a_node, *o_box);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				o_box->state = RoomBox::kInvalid;
				return false;
			}
		}

		bool InBox(const double a_lo[3], const double a_hi[3], const double a_p[3], double a_margin)
		{
			for (int i = 0; i < 3; ++i)
				if (a_p[i] < a_lo[i] - a_margin || a_p[i] > a_hi[i] + a_margin)
					return false;
			return true;
		}

		bool Normalize3(float (&v)[3])
		{
			const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
			if (!std::isfinite(len) || len < 1e-4f)
				return false;
			for (auto& c : v)
				c /= len;
			return true;
		}

		/// (46c) The cone of a spot shadow light (BSShadowFrustumLight). Preferred: the camera its shadow map was
		/// rendered with (axes: Gamebryo's x forward, y up, z right; frustum extents at unit distance); otherwise
		/// the light's own axes and BSShadowFrustumLight's semi width / height. Falloff: BSShadowFrustumLight::falloff
		/// (0x568, VR 0x5C8), 1 when unusable. SE/AE layout only (Ray Tracing is not available in VR).
		void ReadSpotUnsafe(RE::BSShadowLight* a_light, RE::NiLight* a_niLight, LightRead& o)
		{
			const RE::NiMatrix3* rotate = &a_niLight->world.rotate;
			float semiW = REL::RelocateMember<float>(a_light, 0x560, 0x5C0);
			float semiH = REL::RelocateMember<float>(a_light, 0x564, 0x5C4);
			const float falloff = REL::RelocateMember<float>(a_light, 0x568, 0x5C8);
			if (!REL::Module::IsVR()) {
				auto& descriptors = a_light->GetRuntimeData().shadowmapDescriptors;
				if (!descriptors.empty()) {
					if (auto* camera = descriptors[0].camera.get()) {
						const auto& frustum = camera->GetRuntimeData2().viewFrustum;
						const float w = std::max(std::abs(frustum.fLeft), std::abs(frustum.fRight));
						const float h = std::max(std::abs(frustum.fTop), std::abs(frustum.fBottom));
						if (!frustum.bOrtho && std::isfinite(w) && std::isfinite(h) && w > 0.01f && h > 0.01f && w < 50.0f && h < 50.0f) {
							semiW = w;
							semiH = h;
							rotate = &camera->world.rotate;
							o.spotFromCamera = true;
						}
					}
				}
			}
			for (int r = 0; r < 3; ++r) {
				o.dir[r] = rotate->entry[r][0];
				o.up[r] = rotate->entry[r][1];
				o.right[r] = rotate->entry[r][2];
			}
			o.semiWidth = semiW;
			o.semiHeight = semiH;
			o.falloff = (std::isfinite(falloff) && falloff > 0.0f && falloff <= 64.0f) ? falloff : 1.0f;
			o.spotValid = std::isfinite(semiW) && std::isfinite(semiH) && semiW > 0.01f && semiH > 0.01f && semiW < 50.0f && semiH < 50.0f &&
			              Normalize3(o.dir) && Normalize3(o.up) && Normalize3(o.right);
		}

		__declspec(noinline) void ReadLightUnsafe(RE::BSLight* a_light, LightRead& o)
		{
			auto* niLight = a_light->light.get();
			if (!niLight || niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return;
			o.niLight = niLight;
			o.owner = niLight->GetUserData();
			LightLimitFix::LightData d{};
			LightLimitFix::FillLightData(a_light, niLight, d);
			o.color[0] = d.color.x;
			o.color[1] = d.color.y;
			o.color[2] = d.color.z;
			o.fade = d.fade;
			o.radius = d.radius;
			o.invRadius = d.invRadius;
			o.fadeZone = d.fadeZone;
			o.sizeBias = d.sizeBias;
			o.flags = d.lightFlags.underlying();
			o.shadowIndex = d.shadowMaskIndex;
			o.lodDimmer = LightLimitFix::EffectiveLodDimmer(a_light);  // (53s) Keep Lit: Also Beyond Shadow Distance (as FillLightData)
			o.portalStrict = a_light->portalStrict;          // (46x)
			o.portalGraph = a_light->portalGraph != nullptr;
			o.shadow = a_light->IsShadowLight();
			if (o.shadow) {
				auto* shadowLight = static_cast<RE::BSShadowLight*>(a_light);
				o.directional = shadowLight->IsDirectionalLight();
				o.spot = !o.directional && shadowLight->IsSpotLight();
				if (o.spot)
					ReadSpotUnsafe(shadowLight, niLight, o);
			}
			const auto& p = niLight->world.translate;
			o.pos[0] = p.x;
			o.pos[1] = p.y;
			o.pos[2] = p.z;
			// (46s) Flicker moves the light's local translate around its rest point (a placed light's root node, a Light Placer node).
			const auto& l = niLight->local.translate;
			o.local[0] = l.x;
			o.local[1] = l.y;
			o.local[2] = l.z;
			if (const auto* parent = niLight->parent) {
				const auto& pp = parent->world.translate;
				o.parentPos[0] = pp.x;
				o.parentPos[1] = pp.y;
				o.parentPos[2] = pp.z;
				o.hasParent = std::isfinite(pp.x) && std::isfinite(pp.y) && std::isfinite(pp.z) && std::isfinite(l.x) && std::isfinite(l.y) && std::isfinite(l.z);
			}
			// Light Limit Fix's own test (UpdateLights): an active shadow slot, some colour, some radius. (53q) Lights Without a Shadow Slot: Keep
			// Lit: a slotless omni / hemi shadow light has no Shadow flag (FillLightData): LLF uploads it as an ordinary light, so it is used too.
			o.used = !(o.shadowIndex == 255 && (o.flags & static_cast<std::uint32_t>(LightLimitFix::LightFlags::Shadow))) && (o.color[0] + o.color[1] + o.color[2]) * o.fade > 1e-4f && o.radius > 1e-4f;
		}

		bool ReadLight(RE::BSLight* a_light, LightRead* o_read)
		{
			__try {
				ReadLightUnsafe(a_light, *o_read);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		// (S2.1) The engine-list walk (Collect) moved to the light registry (Utils/LightRegistry.cpp; the frozen copy in Utils/LegacyLights.cpp).

		bool IncludedCategory(Util::LightCensus::Category a_category)
		{
			using C = Util::LightCensus::Category;
			switch (a_category) {
			case C::Fixture:
			case C::Actor:
			case C::Standalone:
			case C::MeshAttached:
			case C::FixtureShadow:
				return true;
			default:
				return false;  // windows, fill, effect, player (46d), unknown
			}
		}

		struct Candidate
		{
			RE::BSLight* light;
			double pos[3];
			LightRead read;
			float intensity;  // brightest channel x fade (with lodDimmer)
			float score;
			bool native;
			bool spot;   // (46c) a spot shadow light (own group, its cone)
			bool beam;   // (46c) a window beam
			std::uint8_t kind;  // (46d) 0 world light, 1 the player's, 2 spell / effect
			std::uint32_t owner;  // (46e) key of the traced character carrying it (0 = none)
			// (46s)
			Util::LightCensus::Category category;
			Util::LightCensus::Traits traits;
			void* hist;            // Selector::History of the light (null = none)
			bool steady;           // pos is the steady position
			bool meshless;         // a meshless placed light named like a fixture (Config::meshless applies)
			std::uint32_t anchor;  // Snap: index (sorted order) of the visible fixture it is tagged to (UINT32_MAX = none)
			// (50a) The data-only "Lights Without a Visible Flame" test (any mode); Soft: a fill source of its own, emitter radius below.
			bool fillTest;
			bool fill;
			float fillEmitter;
			// (53p) Give to Nearby Fires: the fires (candidate indices, UINT32_MAX none) and their weights (the disc's share is discW),
			// giveOnly: the disc has faded out (not grouped: its tag goes to the fires' slots). windowFill: a window fill traced soft.
			std::uint32_t give[2];
			float giveW[2];
			float discW;
			float giveI, giveS;  // its full intensity / score (the fires get them x their weights)
			bool giveOnly;
			bool windowFill;
			// (46x)
			bool forced;           // its shadow map was not drawn (always a source)
			bool direct;           // a direct fill light (a source of its own)
			bool aimed;            // ... aimed at a window spot (aim = its world position)
			double aim[3];
			bool boxed;            // ranked only inside its rooms' box (lo / hi, world)
			bool dropped;          // left out by the portal rule
			double boxLo[3], boxHi[3];
		};

		/// (46s) Categories of static world lights (Steady Flickering Lights): the rest move with someone or are not traced.
		bool SteadyCategory(Util::LightCensus::Category a_category)
		{
			using C = Util::LightCensus::Category;
			return a_category == C::Fixture || a_category == C::Standalone || a_category == C::MeshAttached || a_category == C::FixtureShadow;
		}

		double DistSq(const double a[3], const double b[3])
		{
			const double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
			return x * x + y * y + z * z;
		}

		struct Group
		{
			double pos[3]{};
			double weight = 0.0;
			float radius = 0.0f;
			// (46t) The reach of the source (coverage + the trace's ranking range): the radius, extended to cover every member's
			// sphere around the group centre (snapped lights; merged ones with Merge Hysteresis). The clearance keeps radius.
			float reach = 0.0f;
			float intensity = 0.0f;
			float score = 0.0f;
			const Candidate* strongest = nullptr;
			bool native = false;
			bool spot = false;  // (46c) never merged with anything
			bool fill = false;  // (50a) a Soft fill group: merged only with fills, the largest member's emitter radius
			float fillEmitter = 0.0f;
			bool window = false;  // (53p) holds a window fill traced soft
			std::uint8_t kind = 0;  // (46d) merged only with lights of the same kind
			std::uint32_t owner = 0;  // (46e) merged only with lights of the same carrier (or none)
			std::uint32_t first = 0;  // first member in the member list
			std::uint32_t slot = UINT32_MAX;
			int farLevel = -1;  // (53q) B3: its seed's far merge level (-1: none)
			// (46x) A direct fill (never merged), its aim; the rooms' box (every member boxed: the union; else none).
			bool direct = false;
			bool aimed = false;
			double aim[3]{};
			bool boxed = false;
			double boxLo[3]{}, boxHi[3]{};
			// (47w) Identity across frames (Selector::groupMemory_), the fixed point lights join against this frame (last frame's centre,
			// or a new group's first light), and the members' position sum (the centre is their unweighted mean).
			std::uint32_t id = 0;
			double anchor[3]{};
			double sum[3]{};
			std::uint32_t count = 0;
			// (50o) Remainder ray merge: the distance from the centre to its farthest merged (not snapped) member (its area emitter).
			float spread = 0.0f;
		};

		/// (46x) Grows a group's room box by a member's (a member without one: the group has none).
		void JoinBox(Group& a_group, const Candidate& a_member)
		{
			if (!a_group.boxed || !a_member.boxed) {
				a_group.boxed = false;
				return;
			}
			for (int k = 0; k < 3; ++k) {
				a_group.boxLo[k] = std::min(a_group.boxLo[k], a_member.boxLo[k]);
				a_group.boxHi[k] = std::max(a_group.boxHi[k], a_member.boxHi[k]);
			}
		}

		/// (46x) Float to half (IEEE binary16), rounded toward -infinity (a_down) or +infinity, finite range (+-65504).
		std::uint16_t HalfDirected(float a_value, bool a_down)
		{
			const float v = std::clamp(a_value, -65504.0f, 65504.0f);
			std::uint16_t h = DirectX::PackedVector::XMConvertFloatToHalf(v);
			const float back = DirectX::PackedVector::XMConvertHalfToFloat(h);
			// One step outward when the rounding went the wrong way (|h| grows: +1 on the magnitude bits keeps the sign).
			const bool wrong = a_down ? back > v : back < v;
			if (wrong) {
				const bool negative = (h & 0x8000u) != 0;
				const bool magnitudeUp = a_down != negative ? false : true;  // down on a positive value shrinks the magnitude
				if ((h & 0x7FFFu) == 0) {
					h = a_down ? 0x8001u : 0x0001u;  // the smallest subnormal past zero
				} else if (magnitudeUp) {
					if ((h & 0x7FFFu) < 0x7BFFu)
						++h;
				} else {
					--h;
				}
			}
			return h;
		}

		/// (46c) Spot parameters logged once per light (the first 32): the cone has to match the engine's.
		void LogSpot(const RE::BSLight* a_light, const LightRead& a_read, bool a_beam)
		{
			static std::vector<const RE::BSLight*> logged;
			if (logged.size() >= 32 || std::find(logged.begin(), logged.end(), a_light) != logged.end())
				return;
			logged.push_back(a_light);
			logger::info("[RayTracing] Spot shadow light {}{}: position ({:.0f} {:.0f} {:.0f}), radius {:.0f}, direction ({:.3f} {:.3f} {:.3f}), half widths tan {:.3f} x {:.3f} ({:.1f} x {:.1f} deg), "
						 "falloff {:.2f}, from {}{}",
				static_cast<const void*>(a_light), a_beam ? " (window beam)" : "", a_read.pos[0], a_read.pos[1], a_read.pos[2], a_read.radius, a_read.dir[0], a_read.dir[1], a_read.dir[2], a_read.semiWidth,
				a_read.semiHeight, std::atan(a_read.semiWidth) * 57.29578f, std::atan(a_read.semiHeight) * 57.29578f, a_read.falloff,
				a_read.spotFromCamera ? "its shadow-map camera" : "the light's axes", a_read.spotValid ? "" : " -- invalid, left to the engine");
		}

		std::int64_t Qpc()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}

		double QpcToMs(std::int64_t a_ticks)
		{
			static const double toMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
			}();
			return static_cast<double>(a_ticks) * toMs;
		}
	}

	const char* DecisionName(Decision a_decision)
	{
		static constexpr const char* kNames[] = { "none", "negative", "fill-ambient", "fill-direct-aimed", "fill-direct-point", "fill-fixture",
			"window-beam-wider", "portal-boxed", "portal-dropped" };
		static_assert(std::size(kNames) == static_cast<std::size_t>(Decision::Count));
		const auto i = static_cast<std::size_t>(a_decision);
		return i < std::size(kNames) ? kNames[i] : "none";
	}

	const char* DecisionWhy(Decision a_decision, std::uint8_t a_why)
	{
		switch (a_decision) {
		case Decision::Negative:
			return a_why == 0 ? "negative light (LIGH flag)" : (a_why == 1 ? "negative colour" : "negative fade");
		case Decision::FillAmbient:
			switch (a_why) {
			case 1:
				return "named / placed like direct light but dimmer than 1.0 before the fade";
			case 2:
				return "named / placed like direct light but tinted (brightest / dimmest channel > 1.3)";
			case 3:
				return "Trace Direct Fill Lights is off";
			default:
				return "bounce / omni / ambient fill: not named like direct light, no window spot above it";
			}
		case Decision::FillDirectAimed:
			return a_why == 0 ? "named like direct light; rays aimed at the window spot shadow light above it" :
			                    (a_why == 1 ? "on the axis of the window spot shadow light above it; rays aimed at that spot" :
			                                  "named like direct light and on the axis of the window spot above it; rays aimed at that spot");
		case Decision::FillDirectPoint:
			return "named like direct light (sun / shaft / beam / ray), no window spot above it: a soft point light";
		case Decision::FillFixture:
			return a_why == 0 ? "a fill only by its 'ambient' plugin, named like a fire / candle / torch: a fixture's light" :
			                    "a fill only by its 'ambient' plugin, within 128 units of a fixture light: that fixture's light";
		case Decision::WiderBeam:
			return "window spot of radius 4096 - 10000 (or a Window Shadows Ultimate spot by its plugin): a beam by the wider rule";
		case Decision::PortalBoxed:
			return a_why == 0 ? "portal-strict, its rooms hold the camera: ranked only inside its rooms' box" :
			                    "portal-strict behind a portal (its rooms do not hold the camera): ranked only inside its rooms' box";
		case Decision::PortalDropped:
			return a_why == 0 ? "portal-strict behind a portal, its rooms' box is off screen" : "portal-strict behind a portal (Per-Pixel Room Box off)";
		default:
			return "";
		}
	}

	void Selector::Clear()
	{
		slots_ = {};
		motion_.fill(255);
		slotBeams_.fill(nullptr);
		tags_.clear();
		maskEntries_.clear();
		history_.clear();    // (46g)
		groupMemory_.clear();  // (47w)
		nextGroupId_ = 1;
		reach_.clear();      // (46s)
		decisions_.clear();  // (46x)
		emitterSlots_ = 0;
		fillEmitter_.fill(0);  // (50a)
		published_ = false;
		ClearPairs();  // (53s)
	}

	void Selector::FeedPairResults(const std::uint32_t* a_words, std::uint32_t a_count)
	{
		// (53s) Not Through Walls: a word holds the token of the request it answers (stale words of earlier frames name answered tokens: ignored).
		if (!a_words)
			return;
		for (std::uint32_t i = 0; i < a_count; ++i) {
			const std::uint32_t token = a_words[i] >> 2, result = a_words[i] & 3u;
			if (token == 0 || (result != 1u && result != 2u))
				continue;
			const auto t = pairTokens_.find(token);
			if (t == pairTokens_.end())
				continue;
			const auto e = pairs_.find(t->second);
			if (e != pairs_.end() && e->second.token == token) {
				e->second.state = static_cast<std::uint8_t>(result);
				e->second.token = 0;
				e->second.resultClock = clock_;
			}
			pairTokens_.erase(t);
		}
	}

	std::uint32_t Selector::PairRecords(GpuSource* o_records) const
	{
		std::fill_n(o_records, kPairRays, GpuSource{});
		const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(pairRequests_.size(), kPairRays));
		for (std::uint32_t i = 0; i < n; ++i) {
			const auto& r = pairRequests_[i];
			auto& o = o_records[i];
			for (int k = 0; k < 3; ++k) {
				o.posRadius[k] = static_cast<float>(r.pa[k] - pairCamera_[k]);
				o.atten[k] = static_cast<float>(r.pb[k] - pairCamera_[k]);
			}
			o.posRadius[3] = r.ca;
			o.atten[3] = r.cb;
			o.info[0] = r.token;
		}
		return n;
	}

	std::uint8_t Selector::PairState(const RE::BSLight* a_light0, const double a_pos0[3], float a_clear0, const RE::BSLight* a_light1, const double a_pos1[3], float a_clear1)
	{
		const bool swap = a_light1 < a_light0;
		const PairKey key{ swap ? a_light1 : a_light0, swap ? a_light0 : a_light1 };
		const double* pa = swap ? a_pos1 : a_pos0;
		const double* pb = swap ? a_pos0 : a_pos1;
		auto& e = pairs_[key];
		e.usedClock = clock_;
		// The lights moved (another light at the address, a carried lamp): the result is for other positions.
		if (e.state != 0 || e.token != 0) {
			if (DistSq(e.pa, pa) > kPairMoveUnits * kPairMoveUnits || DistSq(e.pb, pb) > kPairMoveUnits * kPairMoveUnits) {
				e.state = 0;
				e.token = 0;
			}
		}
		const bool inFlight = e.token != 0 && clock_ - e.requestClock <= kPairRetrySeconds;
		const bool retest = e.state != 0 && clock_ - e.resultClock > kPairRetestSeconds;
		if ((e.state == 0 || retest) && !inFlight && pairRequests_.size() < kPairRays) {
			if (nextPairToken_ == 0 || nextPairToken_ >= (1u << 30))
				nextPairToken_ = 1;
			const std::uint32_t token = nextPairToken_++;
			if (e.token != 0)
				pairTokens_.erase(e.token);
			e.token = token;
			e.requestClock = clock_;
			std::copy_n(pa, 3, e.pa);
			std::copy_n(pb, 3, e.pb);
			pairTokens_[token] = key;
			PairRequest r{};
			r.token = token;
			std::copy_n(pa, 3, r.pa);
			std::copy_n(pb, 3, r.pb);
			r.ca = swap ? a_clear1 : a_clear0;
			r.cb = swap ? a_clear0 : a_clear1;
			pairRequests_.push_back(r);
		}
		return e.state;
	}

	std::uint16_t Selector::DecisionFor(const RE::BSLight* a_light) const
	{
		if (decisions_.empty() || !a_light)
			return 0;
		const auto it = std::lower_bound(decisions_.begin(), decisions_.end(), a_light, [](const auto& a_entry, const RE::BSLight* a_key) { return a_entry.first < a_key; });
		return (it != decisions_.end() && it->first == a_light) ? it->second : 0u;
	}

	double Selector::SecondsSince(std::uint32_t a_frame) const
	{
		if (a_frame == 0)
			return std::numeric_limits<double>::infinity();
		const auto& e = frameClock_[a_frame & (kFrameClockSize - 1)];
		return e.first == a_frame ? std::max(clock_ - e.second, 0.0) : std::numeric_limits<double>::infinity();
	}

	std::uint32_t Selector::TagFor(const RE::BSLight* a_light) const
	{
		if (!published_ || tags_.empty() || !a_light)
			return 0;
		const auto it = std::lower_bound(tags_.begin(), tags_.end(), a_light, [](const auto& a_entry, const RE::BSLight* a_key) { return a_entry.first < a_key; });
		return (it != tags_.end() && it->first == a_light) ? it->second : 0u;
	}

	std::uint32_t Selector::Select(const Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4], std::uint32_t a_frame,
		GpuSource* o_sources)
	{
		const std::int64_t start = Qpc();
		published_ = false;
		tags_.clear();
		maskEntries_.clear();
		reach_.clear();  // (46s)
		decisions_.clear();  // (46x)
		emitterSlots_ = 0;
		fillEmitter_.fill(0);  // (50a)
		// (50a) Real time since the last selection, for the fill radius smoothing (0.25 s at most: a pause / loading screen).
		const double selectDt = lastSelectQpc_ != 0 ? std::clamp(QpcToMs(start - lastSelectQpc_) * 1e-3, 0.0, 0.25) : 0.0;
		lastSelectQpc_ = start;
		stats_ = {};
		std::fill_n(o_sources, kMaxSources, GpuSource{});
		// (50n) Steady Light Selection: its clock (real time), this frame's entry for the time-based windows.
		clock_ += selectDt;
		frameClock_[a_frame & (kFrameClockSize - 1)] = { a_frame, clock_ };
		// (53s) Merge Far Lights: Not Through Walls: this frame's wall-test requests; the results go when the scene changes.
		pairRequests_.clear();
		std::copy_n(a_camera, 3, pairCamera_);
		if (a_config.pairSceneKey != pairSceneKey_) {
			pairs_.clear();
			pairTokens_.clear();
			pairSceneKey_ = a_config.pairSceneKey;
		}
		if (a_frame % 300u == 0u && !pairs_.empty()) {
			for (auto it = pairs_.begin(); it != pairs_.end();) {
				if (clock_ - it->second.usedClock > kPairForgetSeconds) {
					if (it->second.token != 0)
						pairTokens_.erase(it->second.token);
					it = pairs_.erase(it);
				} else {
					++it;
				}
			}
		}
		const bool steadySelection = a_config.steadySelection;
		// (53s) Fade Without Flashes (under Fade Shadows In and Out; off = 53r).
		const bool noFlash = a_config.shadowFade && a_config.fadeNoFlash;
		// (53u) Lights Joining a Group Fade In (with Fade Without Flashes).
		const bool joinFadeOn = noFlash && a_config.joinFade;
		// A window since frame a_then: a_frames frames (off: exactly as before) or a_seconds of real time (Steady Light Selection).
		const auto within = [&](std::uint32_t a_then, std::uint32_t a_frames, double a_seconds) {
			return steadySelection ? SecondsSince(a_then) <= a_seconds : a_frame - a_then <= a_frames;
		};
		// (46s) The steady position's average: 0.05 per frame; (50n) Steady Light Selection: the same as a time constant.
		const double steadyAlpha = steadySelection ? 1.0 - std::exp(-selectDt / kSteadyPositionSeconds) : 0.05;

		// (46s) Steady Flickering Lights: the light's rest point (its parent node) when its local offset is within the LIGH's flicker
		// movement (2 x amplitude + 1); else an average of its position (EMA 0.05 per frame, snapping on a jump over 128 units).
		const auto updateSteady = [a_frame, steadyAlpha](History& h, const LightRead& r, const Util::LightCensus::Traits& t) {
			const double limit = 2.0 * static_cast<double>(t.moveAmplitude) + 1.0;
			const double local2 = static_cast<double>(r.local[0]) * r.local[0] + static_cast<double>(r.local[1]) * r.local[1] +
			                      static_cast<double>(r.local[2]) * r.local[2];
			if (r.hasParent && local2 <= limit * limit) {
				for (int k = 0; k < 3; ++k)
					h.steady[k] = r.parentPos[k];
				h.steadyParent = true;
			} else {
				const double raw[3] = { r.pos[0], r.pos[1], r.pos[2] };
				if (!h.steadyValid || DistSq(raw, h.steady) > 128.0 * 128.0) {
					std::copy_n(raw, 3, h.steady);
				} else {
					for (int k = 0; k < 3; ++k)
						h.steady[k] += (raw[k] - h.steady[k]) * steadyAlpha;
				}
				h.steadyParent = false;
			}
			h.steadyValid = true;
			h.steadyFrame = a_frame;
		};

		auto* smState = globals::game::smState;
		auto* node = smState ? smState->shadowSceneNode[0] : nullptr;
		static thread_local std::vector<RE::BSLight*> lights;
		static thread_local std::vector<Candidate> candidates;
		static thread_local std::vector<Group> groups;
		static thread_local std::vector<std::uint32_t> members;  // candidate index per group, chained by group order
		static thread_local std::vector<std::uint32_t> memberGroup;
		lights.clear();
		candidates.clear();
		groups.clear();
		members.clear();
		memberGroup.clear();
		// (S2.1) The frame's light list from the light registry (verified against this walk while the Mirror Check runs).
		// (S2.1-fix SF1) The registry asks this table before it trims an identity (RT trims History on its own clock).
		Util::LightRegistry::Get().SetHolder(Util::LightRegistry::Holder::RayTracing, [this](const void* a_light) { return HoldsHistory(a_light); });
		if (!node || !Util::LightRegistry::Get().ConsumerLights("Ray Tracing", lights)) {
			stats_.readErrors += node ? 1 : 0;
			for (auto& slot : slots_)
				if (slot.live) {
					slot.live = false;
					slot.fading = false;  // (53q)
					slot.freedFrame = a_frame;
					slot.gen = nextSlotGen_++;  // (53u)
				}
			stats_.cpuMs = static_cast<float>(QpcToMs(Qpc() - start));
			return 0;
		}
		// (53q) Lights Without a Shadow Slot: Keep Lit: one entry per light, as Light Limit Fix uploads them (a light in both engine lists once).
		if (LightLimitFix::KeepSlotlessLitActive()) {
			static thread_local std::unordered_set<const RE::BSLight*> seen;
			seen.clear();
			std::erase_if(lights, [](const RE::BSLight* a_light) { return !seen.insert(a_light).second; });
		}
		stats_.lights = static_cast<std::uint32_t>(lights.size());

		// Frustum planes (camera-relative): rows of the view-projection (clip = M * p, row-major).
		const float* m = a_viewProj;
		float planes[5][4];
		for (int i = 0; i < 4; ++i) {
			planes[0][i] = m[12 + i] + m[0 + i];  // left
			planes[1][i] = m[12 + i] - m[0 + i];  // right
			planes[2][i] = m[12 + i] + m[4 + i];  // bottom
			planes[3][i] = m[12 + i] - m[4 + i];  // top
			planes[4][i] = m[8 + i];              // near (D3D: z >= 0)
		}
		for (auto& p : planes) {
			const float len = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
			if (len > 1e-12f)
				for (auto& v : p)
					v /= len;
		}

		// (S2.2 C2) Classify Lights During Loading (new): the registry reads new lights; this selection only uses the cache.
		std::uint32_t classifyBudget = Util::LightRegistry::Get().ConsumerClassifyBudget(a_config.classifyBudget);
		// (53q) B2 No Hard Distance Cut: admitted up to kNoCutBandHi x the limit (their strength fades over the band, GPU records below).
		const double cutDistance = static_cast<double>(a_config.maxDistance) * (a_config.noHardCut ? kNoCutBandHi : 1.0);
		const double maxDistSq = cutDistance * cutDistance;
		using C = Util::LightCensus::Category;
		// (46x) The census's view of the 46x rules: one decision per light (a later one replaces an earlier one).
		const auto decide = [this](const RE::BSLight* a_light, Decision a_decision, std::uint8_t a_why) {
			const auto code = static_cast<std::uint16_t>(static_cast<std::uint32_t>(a_decision) | (static_cast<std::uint32_t>(a_why) << 8));
			for (auto& e : decisions_) {
				if (e.first == a_light) {
					e.second = code;
					return;
				}
			}
			decisions_.emplace_back(a_light, code);
		};
		// (46x) This frame's window spot shadow lights (world positions): a direct fill under one aims its rays at it.
		struct WindowSpot
		{
			double pos[3];
		};
		static thread_local std::vector<WindowSpot> windowSpots;
		windowSpots.clear();
		const auto addWindowSpot = [](const LightRead& r) { windowSpots.push_back({ { r.pos[0], r.pos[1], r.pos[2] } }); };
		// (46x) Fill lights past the generic rules: decided after the loop, once the frame's fixtures and window spots are known.
		struct DeferredFill
		{
			RE::BSLight* light;
			LightRead read;
			double pos[3];
			History* hist;
			Util::LightCensus::Traits traits;
			float intensity;
			float intensityBeforeFade;
			bool wasTagged;
		};
		static thread_local std::vector<DeferredFill> fills;
		fills.clear();

		// A light that passed every rule becomes a candidate (46x: also the deferred fills). Null: none (Meshless Lights Near Fires: Skip).
		const auto addCandidate = [&](RE::BSLight* light, const LightRead& r, const double (&a_pos)[3], History* hist, C category, const Util::LightCensus::Traits& traits,
									  float intensity, float intensityBeforeFade, bool wasTagged, bool forced, bool native, bool spot, bool beam) -> Candidate* {
			double pos[3] = { a_pos[0], a_pos[1], a_pos[2] };
			Candidate c;
			c.light = light;
			c.read = r;
			c.intensity = intensity;
			c.native = native;
			c.spot = spot;
			c.beam = beam;
			c.kind = (forced || beam) ? 0 : (category == C::Player ? 1 : (category == C::Effect ? 2 : 0));
			c.category = category;
			c.traits = traits;
			c.hist = hist;
			c.steady = false;
			c.meshless = false;
			c.anchor = UINT32_MAX;
			c.fillTest = false;
			c.fill = false;
			c.fillEmitter = 0.0f;
			c.give[0] = c.give[1] = UINT32_MAX;  // (53p)
			c.giveW[0] = c.giveW[1] = 0.0f;
			c.discW = 1.0f;
			c.giveI = c.giveS = 0.0f;
			c.giveOnly = false;
			c.windowFill = false;
			c.forced = forced;  // (46x)
			c.direct = false;
			c.aimed = false;
			std::fill_n(c.aim, 3, 0.0);
			c.boxed = false;
			c.dropped = false;
			std::fill_n(c.boxLo, 3, 0.0);
			std::fill_n(c.boxHi, 3, 0.0);
			// (46e) Carried by a traced character (an NPC's torch): its rays do not test that character (the player's own
			// lights skip the player's body through kSourceNoPlayer already).
			c.owner = 0;
			if (a_config.owners && r.owner && c.kind != 1) {
				const auto it = std::lower_bound(a_config.owners->begin(), a_config.owners->end(), r.owner,
					[](const auto& a_entry, const void* a_key) { return a_entry.first < a_key; });
				if (it != a_config.owners->end() && it->first == r.owner)
					c.owner = it->second;
			} else if (a_config.owners && c.kind == 1 && a_config.playerCarrier) {
				// (46q) The player's own light in third person: the player is its carrier (by the player reference; a light whose
				// reference is another node of the player is still the player's). Not traced: as 46p (kSourceNoPlayer).
				const void* player = RE::PlayerCharacter::GetSingleton();
				const auto it = std::lower_bound(a_config.owners->begin(), a_config.owners->end(), player,
					[](const auto& a_entry, const void* a_key) { return a_entry.first < a_key; });
				if (player && it != a_config.owners->end() && it->first == player)
					c.owner = it->second;
			}
			// (46s) Meshless placed lights named like a fixture (a vanilla "torch" light that is at no visible fire).
			c.meshless = traits.meshlessNamedFixture && !native && !forced && !spot && category == C::Fixture && c.kind == 0 && c.owner == 0;
			// (50a) Lights Without a Visible Flame, data only (no name): a placed static world light without a mesh (traits.meshlessPlaced:
			// a LIGH reference whose model is "" or a marker, not shadow-casting), of a fixture-like category (not a window, fill, spell or
			// the player's), not native / forced / spot / beam / carried, and no fixture mesh within kOwnMeshTolerance (then it is that
			// mesh's own light). The 46x direct fills are added with category Fill: never. Counted against the 46s name gate.
			c.fillTest = traits.meshlessPlaced && !native && !forced && !spot && !beam && c.kind == 0 && c.owner == 0 && SteadyCategory(category) &&
			             !(traits.nearMeshDistance >= 0.0f && traits.nearMeshDistance <= kOwnMeshTolerance);
			stats_.fillLights += c.fillTest ? 1 : 0;
			stats_.fillNewVsName += (c.fillTest && !c.meshless) ? 1 : 0;
			stats_.fillNameOnly += (!c.fillTest && c.meshless) ? 1 : 0;
			// Skip: 46s gated it by the name (c.meshless); (50a) by the data-only test. Snap (old) keeps the name gate below.
			if (a_config.meshless == kMeshlessSkip && c.fillTest) {
				++stats_.meshlessSkipped;
				++stats_.byReason[kRejectCategory];
				return nullptr;
			}
			c.fill = c.fillTest && a_config.meshless == kMeshlessSoft;
			// (46s) Steady Flickering Lights: static world lights take their steady position.
			if (hist && !spot && !beam && c.kind == 0 && c.owner == 0 && SteadyCategory(category)) {
				updateSteady(*hist, r, traits);
				std::copy_n(hist->steady, 3, pos);
				c.steady = true;
				stats_.steadyParent += hist->steadyParent ? 1 : 0;
				stats_.steadyAverage += hist->steadyParent ? 0 : 1;
			} else if (hist) {
				hist->steadyValid = false;
			}
			std::copy_n(pos, 3, c.pos);
			// Screen influence: brightness x the light sphere's share of the view (capped where it fills it).
			const float dist = static_cast<float>(std::sqrt(DistSq(pos, a_camera)));
			const float cover = r.radius / std::max(dist, 1.0f);
			c.score = intensity * std::min(cover * cover, 4.0f);
			if (forced)
				c.score = FLT_MAX;  // never capped
			if (wasTagged && (r.radius < a_config.minRadius || intensityBeforeFade < a_config.minIntensity))
				++stats_.kept;
			candidates.push_back(c);
			stats_.native += native ? 1 : 0;
			stats_.forced += forced ? 1 : 0;
			return &candidates.back();
		};

		for (auto* light : lights) {
			LightRead r;
			if (!ReadLight(light, &r)) {
				++stats_.readErrors;
				continue;
			}
			if (!r.niLight || !r.used || r.directional) {
				// (53s) Fade Without Flashes (N1): a light whose fade dropped to 0 at once (Light Limit Fix still shows its fading copy) is still the
				// light it was: looked at (its kept tags and fading carrier reach it), not a stranger at its address.
				if (noFlash && r.niLight && !r.directional) {
					if (const auto it = history_.find(light); it != history_.end() && it->second.niLight == r.niLight)
						it->second.seen = a_frame;
				}
				++stats_.byReason[kRejectUnused];
				continue;
			}
			// (46e) Engine data that is not a number (a broken light) never reaches the ranking: NaN breaks std::sort.
			if (!std::isfinite(r.pos[0]) || !std::isfinite(r.pos[1]) || !std::isfinite(r.pos[2]) || !std::isfinite(r.radius) || !std::isfinite(r.fade) ||
				!std::isfinite(r.lodDimmer) || !std::isfinite(r.color[0]) || !std::isfinite(r.color[1]) || !std::isfinite(r.color[2])) {
				++stats_.readErrors;
				continue;
			}
			++stats_.used;
			// (46x) Negative lights take light away: never a shadow source (their LIGH flag is tested with the category below).
			if (r.fade < 0.0f || r.color[0] < 0.0f || r.color[1] < 0.0f || r.color[2] < 0.0f) {
				++stats_.negative;
				++stats_.byReason[kRejectCategory];
				decide(light, Decision::Negative, r.fade < 0.0f ? 2 : 1);
				continue;
			}
			// (46c) An engine shadow light whose shadow map was not drawn this frame: always a source (no other rule).
			const bool forced = a_config.forced && r.shadow &&
			                    std::binary_search(a_config.forced->begin(), a_config.forced->end(), static_cast<const RE::BSLight*>(light));
			// (46c) Spot shadow lights: only indoors and only with a readable cone (outdoors they keep the engine's).
			const bool spot = r.shadow && r.spot;
			if (spot && a_config.interior)
				LogSpot(light, r, r.radius > Util::LightCensus::kWindowBeamRadiusWide);
			if (spot && (!a_config.interior || !r.spotValid)) {
				stats_.spotsInvalid += a_config.interior ? 1 : 0;
				++stats_.byReason[kRejectCategory];
				continue;
			}
			// (46c) Window beams (Window Shadows Ultimate): huge spots outside the windows. Classified first: the
			// radius / distance / area rules below do not apply to them.
			Util::LightCensus::Category category = Util::LightCensus::Category::Unknown;
			Util::LightCensus::Traits traits;
			bool classified = false;
			bool beam = false;
			if (spot && r.radius > std::min(a_config.maxRadius, Util::LightCensus::kWindowBeamRadiusWide)) {
				if (!Util::LightCensus::ClassifyCached(light, r.radius, a_frame, classifyBudget, category, &traits)) {
					++stats_.pending;
					continue;
				}
				classified = true;
				beam = category == C::WindowBeam;
				// (46x) A window spot shadow light: the aim of the direct fill under it.
				if (beam || category == C::WindowFill || category == C::WindowGlow || traits.wsu)
					addWindowSpot(r);
				if (!beam || !a_config.beams) {
					++stats_.byReason[kRejectCategory];
					continue;
				}
				// (46x) A beam only by the wider rule (46w: radius over 10000 only).
				if (r.radius <= 10000.0f) {
					++stats_.beamsWider;
					decide(light, Decision::WiderBeam, 0);
				}
			} else if (spot) {
				// (46x) The other spot shadow lights indoors: the window ones are aims of direct fills (classified now; cached).
				if (Util::LightCensus::ClassifyCached(light, r.radius, a_frame, classifyBudget, category, &traits)) {
					classified = true;
					if (category == C::WindowBeam || category == C::WindowFill || category == C::WindowGlow || traits.wsu)
						addWindowSpot(r);
				}
			}
			// (46g) Stable selection: the smoothed intensity / radius decide (flickering candles, Inverse Square Lighting's radius
			// following the fade), with hysteresis for a light that was tagged last frame.
			const float rawIntensity = std::max({ r.color[0], r.color[1], r.color[2] }) * r.fade;
			float smoothIntensity = rawIntensity;
			bool wasTagged = false;
			// (46s) The per-light history serves the stable selection, the steady position, the merge hysteresis and the snap.
			History* hist = nullptr;
			if (!beam) {
				hist = &history_[light];
				// (S2.1) "Another light at this address" is the light registry's identity (its serial). While the Mirror Check runs, the pre-S2.1
				// test (another NiLight) decides when the two disagree.
				auto& registry = Util::LightRegistry::Get();
				if (registry.HistoryReset(light, hist->niLight, hist->registrySerial, r.niLight)) {
					*hist = History{};  // a new light at the address of an old one
					hist->niLight = r.niLight;
				}
				hist->registrySerial = registry.SerialOf(light);
				// (53q) The kept tags' identity: a new serial for a new history, or for a light seen far from where it was last seen.
				{
					const double here[3] = { static_cast<double>(r.pos[0]), static_cast<double>(r.pos[1]), static_cast<double>(r.pos[2]) };
					if (hist->serial == 0 || (hist->lastPosValid && DistSq(hist->lastPos, here) > kIdentityJump * kIdentityJump)) {
						hist->serial = nextSerial_++;
						if (nextSerial_ == 0)
							nextSerial_ = 1;
					}
					std::copy_n(here, 3, hist->lastPos);
					hist->lastPosValid = true;
				}
				if (hist->seen != a_frame)
					hist->prevSeen = hist->seen;  // (53u)
				hist->seen = a_frame;
			}
			if (hist && steadySelection) {
				// (50n) Steady Light Selection: the held flicker ceiling (see Config::steadySelection); no "was traced" memory.
				auto& h = *hist;
				const bool fresh = h.frame == 0 || SecondsSince(h.frame) > kSteadyForgetSeconds;
				// Authored data where it is known (the classifier's cache, no new read): a LIGH without a flicker / pulse flag is steady as it is.
				bool authoredSteady = false;
				{
					std::uint32_t noBudget = 0;
					Util::LightCensus::Category cachedCategory;
					Util::LightCensus::Traits cachedTraits;
					if (Util::LightCensus::ClassifyCached(light, r.radius, a_frame, noBudget, cachedCategory, &cachedTraits))
						authoredSteady = cachedTraits.lighResolved && !cachedTraits.flickers;
				}
				const float rawRadius = r.radius;
				// Spot shadow lights: the engine's values (their cone and range do not flicker).
				if (fresh || authoredSteady || spot) {
					h.peakRadius = rawRadius;
					h.peakIntensity = rawIntensity;
					h.peakClock = clock_;
				} else if (h.frame != a_frame) {
					if (rawRadius >= h.peakRadius * kSteadyRefreshShare || rawIntensity >= h.peakIntensity * kSteadyRefreshShare)
						h.peakClock = clock_;  // at (or near) the ceiling: the hold is renewed
					if (rawRadius > h.peakRadius)
						h.peakRadius = rawRadius;
					if (rawIntensity > h.peakIntensity)
						h.peakIntensity = rawIntensity;
					if (clock_ - h.peakClock > kSteadyHoldSeconds) {
						// Past the hold: toward the current value (a light that really dimmed, or moved away: lodDimmer).
						const float decay = static_cast<float>(1.0 - std::exp(-std::clamp(clock_ - h.peakUpdated, 0.0, 0.25) / kSteadyDecaySeconds));
						h.peakRadius += (rawRadius - h.peakRadius) * decay;
						h.peakIntensity += (rawIntensity - h.peakIntensity) * decay;
					}
				}
				h.peakUpdated = clock_;
				// The 46g / 50l values follow the light too, so switching Steady Light Selection off starts from now, not from stale numbers.
				h.intensity = rawIntensity;
				h.radius = rawRadius;
				h.frame = a_frame;
				h.tagged = false;
				smoothIntensity = h.peakIntensity;
				if (!spot) {
					r.radius = h.peakRadius;
					r.invRadius = 1.0f / std::max(r.radius, 1.0f);
					if (r.flags & static_cast<std::uint32_t>(LightLimitFix::LightFlags::InverseSquare))
						r.fadeZone = 1.0f / (r.radius * std::clamp(kIslFadeZoneBase / r.radius, 0.0f, 1.0f));
				}
			} else if (hist) {
				auto& h = *hist;
				if (h.frame == 0 || a_frame - h.frame > 30u) {
					h.intensity = rawIntensity;
					h.radius = r.radius;
					h.tagged = false;
				} else if (h.frame != a_frame) {
					h.intensity += (rawIntensity - h.intensity) * 0.1f;
					h.radius = std::max(r.radius, h.radius * 0.98f);
				}
				wasTagged = h.tagged && a_frame - h.frame <= 2u;  // (50p) (50l) Keep Light Choice Through Turns removed
				h.frame = a_frame;
				h.tagged = false;
				smoothIntensity = h.intensity;
				r.radius = h.radius;
				r.invRadius = 1.0f / std::max(r.radius, 1.0f);
			}
			// (46s) The position the rules test: last frame's steady position while there is one (this frame's comes with the category).
			double pos[3] = { r.pos[0], r.pos[1], r.pos[2] };
			if (hist && hist->steadyValid && a_frame - hist->steadyFrame <= 2u)
				std::copy_n(hist->steady, 3, pos);
			// (50n) Steady Light Selection: no memory in the cuts (wasTagged stays false); with the remainder ray the band below them is admitted.
			const float cutScale = steadySelection ? (a_config.remainder ? kBandShare : 1.0f) : (wasTagged ? 0.8f : 1.0f);
			// (53q) A slotless shadow light (Keep Lit) has no engine shadow map: an ordinary light for the trace (not native).
			const bool native = r.shadow && r.shadowIndex != 255;
			// (53q) Steady Light Shadows: a light holding an engine shadow slot (omni / hemi / spot) is traced for as long as it holds it, as a
			// forced one (no fade, distance, size, brightness, frustum or portal rule, never capped): its shadow never hands over from the
			// trace to its shadow map while it holds the slot (at most a few lights; their shadow maps are left out while traced).
			const bool nativeHold = native && a_config.steadyShadows;
			const bool limits = !forced && !beam && !nativeHold;
			if (limits && r.lodDimmer < a_config.minLodDimmer) {
				++stats_.byReason[kRejectFaded];
				continue;
			}
			if (limits && (r.radius < a_config.minRadius * cutScale || r.radius > a_config.maxRadius)) {
				++stats_.byReason[kRejectRadius];
				continue;
			}
			const float intensity = smoothIntensity;
			const float intensityBeforeFade = r.lodDimmer > 1e-4f ? intensity / r.lodDimmer : intensity;
			if (limits && !forced && intensityBeforeFade < a_config.minIntensity * cutScale) {
				++stats_.byReason[kRejectIntensity];
				continue;
			}
			const double dx = pos[0] - a_camera[0], dy = pos[1] - a_camera[1], dz = pos[2] - a_camera[2];
			const double distSq = dx * dx + dy * dy + dz * dz;
			if (limits && distSq > maxDistSq) {
				++stats_.byReason[kRejectDistance];
				continue;
			}
			// (53q) The traced area (the loaded cells; indoors the whole cell) applies to engine shadow lights too: outside it there is no
			// geometry to trace (the game gives its shadow slots to lights near the camera, inside it).
			if ((limits || nativeHold) && (pos[0] < a_rect[0] || pos[1] < a_rect[1] || pos[0] > a_rect[2] || pos[1] > a_rect[3])) {
				++stats_.byReason[kRejectOutside];
				continue;
			}
			// Off screen: its whole sphere outside one of the side / near planes. (50n) Not with Steady Light Selection (no view dependence).
			if (limits && !steadySelection) {
				bool outside = false;
				for (const auto& p : planes) {
					const float d = p[0] * static_cast<float>(dx) + p[1] * static_cast<float>(dy) + p[2] * static_cast<float>(dz) + p[3];
					if (d < -r.radius) {
						outside = true;
						break;
					}
				}
				if (outside) {
					++stats_.byReason[kRejectFrustum];
					continue;
				}
			}
			// The census category (cached per light; a few new lights read per frame, nearest first is not needed:
			// the filters above leave only lit fixtures near the camera).
			bool include = false;
			if (!classified && !Util::LightCensus::ClassifyCached(light, r.radius, a_frame, classifyBudget, category, &traits)) {
				if (!forced) {
					++stats_.pending;
					continue;
				}
				category = Util::LightCensus::Category::Unknown;
			}
			// (46x) A negative LIGH: never traced.
			if (traits.negative && !forced) {
				++stats_.negative;
				++stats_.byReason[kRejectCategory];
				decide(light, Decision::Negative, 0);
				continue;
			}
			// (50p) (50l) Steady Light Range removed (superseded by Steady Light Selection, now always on).
			const bool window = category == C::WindowBeam || category == C::WindowGlow || category == C::WindowFill;
			// (46d) The player's own lights and ownerless spell / effect lights, each with its switch.
			const bool own = category == C::Player || category == C::Effect;
			const bool ownWanted = category == C::Player ? a_config.player : (category == C::Effect ? a_config.effects : false);
			if (forced || beam)
				include = true;
			else if (native)
				include = !window && (!own || ownWanted);  // omni / hemi / spot shadow lights
			else
				include = own ? ownWanted : IncludedCategory(category);
			// (53p) Window Fill Lights: Trace Soft (not native, not a spot: those keep the rules above). Strength 0: not traced at all.
			bool windowFillHere = !include && !native && !spot && !forced && category == C::WindowFill && a_config.windowFill &&
			                      a_config.windowFillStrength >= 1.0f / 14.0f;  // below: the strength code rounds to 7 (no shadow), so not traced
			if (windowFillHere && a_config.windowFillStrong) {
				// (53s) Only Strong Ones: the light's power, intensity before the fade x (radius / 100)^2 (the dome / sun fills, not the many small
				// window lights); entered at kWindowStrongEnter, left under kWindowStrongLeave (a light near the threshold never toggles).
				const float power = intensityBeforeFade * (r.radius / 100.0f) * (r.radius / 100.0f);
				bool strong = std::isfinite(power) && power >= kWindowStrongEnter;
				if (hist) {
					if (hist->windowStrong == 1 && std::isfinite(power) && power >= kWindowStrongLeave)
						strong = true;
					hist->windowStrong = strong ? 1 : 0;
				}
				windowFillHere = strong;
			}
			if (windowFillHere) {
				if (auto* c = addCandidate(light, r, pos, hist, category, traits, intensity, intensityBeforeFade, wasTagged, false, false, false, false)) {
					c->windowFill = true;
					c->fill = true;  // soft fill machinery (merged only with fills, the per-pixel disc clamp, the denoiser's per-slot radius)
					const bool isl = (r.flags & static_cast<std::uint32_t>(LightLimitFix::LightFlags::InverseSquare)) != 0u;  // Lamp Falloff's size on non-ISL lights is not an emitter size
					const float islSize = isl ? std::sqrt(std::max(r.sizeBias, 0.0f)) : 0.0f;
					const float radiusShare = kWindowFillRadiusShare * std::max(r.radius, 0.0f);
					const float e = std::min(islSize > 0.0f ? islSize : radiusShare, radiusShare);
					c->fillEmitter = std::isfinite(e) ? std::clamp(e, kWindowFillMin, kWindowFillMax) : kWindowFillMin;
					++stats_.windowFillCandidates;
				}
				continue;
			}
			if (!include) {
				// (46x) Fill lights: decided after the loop (direct light, a fixture's light, or left as they are).
				if (category == C::Fill && !native && !forced) {
					fills.push_back({ light, r, { pos[0], pos[1], pos[2] }, hist, traits, intensity, intensityBeforeFade, wasTagged });
					continue;
				}
				++stats_.byReason[kRejectCategory];
				continue;
			}
			if (auto* c = addCandidate(light, r, pos, hist, category, traits, intensity, intensityBeforeFade, wasTagged, forced, native, spot, beam); c && nativeHold)
				c->score = FLT_MAX;  // (53q) never capped while it holds its engine shadow slot
		}

		// (46x) Fill lights, in the order of the rules: (b) a fill only by its "ambient" plugin, named like a fire / candle / torch or
		// within 128 units of a fixture light, is that fixture's light (the meshless rules); (c) a fill named like direct light or on
		// the axis of a window spot shadow light, bright and near-neutral, is direct light: traced (aimed at the spot when there is
		// one); (d) every other fill stays untraced.
		for (auto& f : fills) {
			auto traits = f.traits;
			if (traits.fillPluginOnly) {
				bool fixture = traits.fillFixtureWord;
				std::uint8_t why = 0;
				if (!fixture) {
					for (const auto& c : candidates) {
						const bool fixtureLight = c.kind == 0 && c.owner == 0 && !c.spot && !c.beam && !c.direct && !c.meshless &&
						                          (c.category == C::Fixture || c.category == C::FixtureShadow || c.traits.visibleFixture);
						if (fixtureLight && DistSq(c.pos, f.pos) <= 128.0 * 128.0) {
							fixture = true;
							why = 1;
							break;
						}
					}
				}
				if (fixture) {
					traits.meshlessNamedFixture = true;
					traits.nearMeshDistance = -1.0f;
					if (addCandidate(f.light, f.read, f.pos, f.hist, C::Fixture, traits, f.intensity, f.intensityBeforeFade, f.wasTagged, false, false, false, false))
						++stats_.fillFixture;
					decide(f.light, Decision::FillFixture, why);
					continue;
				}
			}
			std::uint8_t ambientWhy = 0;
			// (46x) Trace Direct Fill Lights (always, 47m). The window spot above it: within 128 units horizontally, at least 64 units
			// higher (the nearest horizontally).
			const WindowSpot* spot = nullptr;
			double bestSq = 128.0 * 128.0;
			for (const auto& s : windowSpots) {
				const double ex = s.pos[0] - f.pos[0], ey = s.pos[1] - f.pos[1];
				const double h2 = ex * ex + ey * ey;
				if (s.pos[2] > f.pos[2] + 64.0 && h2 <= bestSq) {
					bestSq = h2;
					spot = &s;
				}
			}
			double aim[3]{};
			bool paired = false;
			if (spot) {
				std::copy_n(spot->pos, 3, aim);
				paired = true;
				if (f.hist) {
					std::copy_n(spot->pos, 3, f.hist->aim);
					f.hist->aimFrame = a_frame;
				}
			} else if (f.hist && f.hist->aimFrame && within(f.hist->aimFrame, 120u, 2.0)) {
				std::copy_n(f.hist->aim, 3, aim);  // its spot is not in this frame's lights: the last one seen
				paired = true;
			}
			if (traits.fillDirectName || paired) {
				const float mx = std::max({ f.read.color[0], f.read.color[1], f.read.color[2] });
				const float mn = std::min({ f.read.color[0], f.read.color[1], f.read.color[2] });
				if (f.intensityBeforeFade < 1.0f) {
					ambientWhy = 1;
				} else if (!(mn > 1e-4f) || mx > mn * 1.3f) {
					ambientWhy = 2;
				} else if (auto* c = addCandidate(f.light, f.read, f.pos, f.hist, C::Fill, traits, f.intensity, f.intensityBeforeFade, f.wasTagged, false, false, false,
							   false)) {
					c->direct = true;
					c->aimed = paired;
					std::copy_n(aim, 3, c->aim);
					if (paired) {
						++stats_.fillDirectAimed;
						decide(f.light, Decision::FillDirectAimed, traits.fillDirectName ? 2 : 1);
					} else {
						++stats_.fillDirectPoint;
						decide(f.light, Decision::FillDirectPoint, 0);
					}
					continue;
				}
			}
			++stats_.fillAmbient;
			++stats_.byReason[kRejectCategory];
			decide(f.light, Decision::FillAmbient, ambientWhy);
		}

		// (46x) Skip Lights Behind Portals: Light Limit Fix lights a portal-strict light's pixels only on the geometry of its rooms (and
		// portals). Each such light's rooms' box (world, conservative); a light whose rooms do not hold the camera is behind a portal.
		// Only when its rooms read well (every room box valid, the light inside them) and the camera is in some known room.
		if (a_config.interior && !candidates.empty()) {
			static thread_local std::vector<RoomBox> roomBoxes;
			roomBoxes.clear();
			const auto boxOf = [](RE::NiNode* a_node) -> RoomBox {
				for (const auto& b : roomBoxes)
					if (b.node == a_node)
						return b;
				RoomBox b;
				b.node = a_node;
				ReadRoomBox(a_node, &b);
				if (roomBoxes.size() < 512)
					roomBoxes.push_back(b);
				return b;
			};
			struct PortalState
			{
				bool rooms = false;     // portal-strict with rooms / portals (Light Limit Fix's room rule applies)
				bool readable = false;  // every room box valid, the light inside them
				bool reaches = false;   // one of its rooms holds the camera
				double lo[3]{}, hi[3]{};
			};
			static thread_local std::vector<PortalState> states;
			states.assign(candidates.size(), PortalState{});
			bool cameraInRoom = false;
			for (std::size_t i = 0; i < candidates.size(); ++i) {
				const auto& c = candidates[i];
				if (c.forced || c.spot || c.beam || !c.read.portalStrict || !c.read.portalGraph)
					continue;
				RoomRead rooms;
				const bool read = ReadRooms(c.light, &rooms);
				if (read && rooms.count == 0)
					continue;  // no rooms: not limited by Light Limit Fix's room rule here
				auto& s = states[i];
				s.rooms = true;
				s.readable = read && !rooms.overflow;
				bool any = false;
				for (std::uint32_t k = 0; k < rooms.count && s.readable; ++k) {
					const RoomBox b = boxOf(rooms.nodes[k]);
					if (b.state == RoomBox::kEmpty)
						continue;
					if (b.state != RoomBox::kValid) {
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
				const double lightPos[3] = { c.read.pos[0], c.read.pos[1], c.read.pos[2] };
				if (s.readable && (!any || !InBox(s.lo, s.hi, lightPos, 64.0)))
					s.readable = false;
				if (s.readable && s.reaches)
					cameraInRoom = true;
			}
			stats_.cameraInRoom = cameraInRoom;
			if (cameraInRoom) {
				for (std::size_t i = 0; i < candidates.size(); ++i) {
					auto& c = candidates[i];
					const auto& s = states[i];
					if (!s.rooms)
						continue;
					if (!s.readable) {
						++stats_.portalBadRooms;
						continue;
					}
					++stats_.portalStrict;
					if (!s.reaches) {
						++stats_.portalAway;
						// Behind a portal and its rooms' box wholly outside the view: no source. (47m) Per-Pixel Room Box always on (the
						// drop-all-behind-portal path is gone). (50n) Steady Light Selection: never (no view dependence; the per-pixel room box
						// below keeps it to its rooms' pixels on the GPU).
						bool drop = false;
						for (const auto& p : planes) {
							if (steadySelection || (c.native && a_config.steadyShadows))  // (53q) an engine shadow light: kept while it holds its slot
								break;
							double d = p[3];
							for (int a = 0; a < 3; ++a)
								d += static_cast<double>(p[a]) * ((p[a] >= 0.0f ? s.hi[a] : s.lo[a]) - a_camera[a]);
							if (d < 0.0) {
								drop = true;
								break;
							}
						}
						if (drop) {
							c.dropped = true;
							++stats_.portalDropped;
							stats_.native -= c.native ? 1 : 0;
							decide(c.light, Decision::PortalDropped, 0);
							continue;
						}
					}
					if (!c.direct) {
						c.boxed = true;
						std::copy_n(s.lo, 3, c.boxLo);
						std::copy_n(s.hi, 3, c.boxHi);
						++stats_.portalBoxed;
						decide(c.light, Decision::PortalBoxed, s.reaches ? 0 : 1);
					}
				}
				std::erase_if(candidates, [](const Candidate& a_candidate) { return a_candidate.dropped; });
			}
		}
		std::sort(decisions_.begin(), decisions_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		stats_.candidates = static_cast<std::uint32_t>(candidates.size());
		Util::LightCensus::TrimClassifierCache(a_frame, 600);

		// Merge: brightest first; a light within the merge distance of a group's centre joins it.
		std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
			return a.intensity > b.intensity || (a.intensity == b.intensity && a.light < b.light);  // (46g) a stable seed order
		});
		// (50o) With the remainder ray: the history-free merge within remainderMergeDistance (below). The slots keep matching last frame's
		// sources within the old merge distance (slotSq: the denoiser's history, not the grouping).
		const bool fixedMerge = a_config.remainder;
		const double slotSq = static_cast<double>(a_config.mergeDistance) * a_config.mergeDistance;
		const double fixedMergeDistance = std::isfinite(a_config.remainderMergeDistance) ?
		                                      std::clamp(static_cast<double>(a_config.remainderMergeDistance), 0.0, static_cast<double>(kRemainderMergeMax)) :
		                                      16.0;
		const double mergeSq = fixedMerge ? fixedMergeDistance * fixedMergeDistance : slotSq;
		stats_.fixedMerge = fixedMerge;
		stats_.fixedMergeDistance = fixedMerge ? static_cast<float>(fixedMergeDistance) : 0.0f;
		memberGroup.assign(candidates.size(), UINT32_MAX);

		// (46s) Snap: a meshless light named like a fixture takes the source of the nearest visible fixture (Light Placer, a light in a
		// fixture's model, a LIGH with a mesh) within the snap distance; last frame's choice is kept while it stays within 1.25 x.
		if (a_config.meshless == kMeshlessSnap) {
			const double snapSq = static_cast<double>(a_config.snapDistance) * a_config.snapDistance;
			const double keepSq = snapSq * 1.5625;
			const auto anchorable = [](const Candidate& a) {
				return a.traits.visibleFixture && !a.meshless && a.kind == 0 && a.owner == 0 && !a.spot && !a.beam && !a.direct;
			};
			for (std::uint32_t i = 0; i < candidates.size(); ++i) {
				auto& c = candidates[i];
				if (!c.meshless)
					continue;
				// A fixture mesh (a sconce, a candle) clearly nearer than any lit fixture: the light is that mesh's own, it keeps its
				// source. The snap only reaches as far as the nearest fixture mesh + 64 units (the flame sits above the mesh's origin).
				double limitSq = snapSq, keepLimitSq = keepSq;
				if (c.traits.nearMeshDistance >= 0.0f) {
					const double reach = static_cast<double>(c.traits.nearMeshDistance) + 64.0;
					limitSq = std::min(limitSq, reach * reach);
					keepLimitSq = std::min(keepLimitSq, reach * reach * 1.5625);
				}
				auto* h = static_cast<History*>(c.hist);
				std::uint32_t best = UINT32_MAX;
				if (h && h->anchor && within(h->anchorFrame, 30u, 0.5)) {
					for (std::uint32_t j = 0; j < candidates.size(); ++j) {
						if (candidates[j].light != h->anchor)
							continue;
						if (anchorable(candidates[j]) && DistSq(candidates[j].pos, c.pos) <= keepLimitSq)
							best = j;
						break;
					}
				}
				if (best == UINT32_MAX) {
					double bestSq = limitSq;
					for (std::uint32_t j = 0; j < candidates.size(); ++j) {
						if (j == i || !anchorable(candidates[j]))
							continue;
						const double d = DistSq(candidates[j].pos, c.pos);
						if (d < bestSq || (d == bestSq && best != UINT32_MAX && candidates[j].light < candidates[best].light)) {
							bestSq = d;
							best = j;
						}
					}
				}
				c.anchor = best;
				if (h) {
					h->anchor = best != UINT32_MAX ? candidates[best].light : nullptr;
					h->anchorFrame = a_frame;
				}
			}
		}

		// (50a) Soft: a fill light's emitter radius = the distance to the nearest visible emitter (the snap's anchorable lights, within the
		// snap distance; last frame's choice kept while within 1.25 x), the snap distance when none; nothing moves. Smoothed toward that
		// target with time constant kFillEmitterSeconds (real time), so the softness never jumps when the nearest emitter changes.
		if (a_config.meshless == kMeshlessSoft) {
			const double searchSq = static_cast<double>(a_config.snapDistance) * a_config.snapDistance;
			const double keepSq = searchSq * 1.5625;
			const auto emitterLike = [](const Candidate& a) {
				return a.traits.visibleFixture && !a.meshless && !a.fill && a.kind == 0 && a.owner == 0 && !a.spot && !a.beam && !a.direct;
			};
			const float alpha = static_cast<float>(1.0 - std::exp(-selectDt / static_cast<double>(kFillEmitterSeconds)));
			for (std::uint32_t i = 0; i < candidates.size(); ++i) {
				auto& c = candidates[i];
				if (!c.fill || c.windowFill)  // (53p) a window fill keeps the emitter of its own size
					continue;
				auto* h = static_cast<History*>(c.hist);
				std::uint32_t best = UINT32_MAX;
				double bestSq = searchSq;
				if (h && h->fillAnchor && within(h->fillAnchorFrame, 30u, 0.5)) {
					for (std::uint32_t j = 0; j < candidates.size(); ++j) {
						if (candidates[j].light != h->fillAnchor)
							continue;
						const double d = DistSq(candidates[j].pos, c.pos);
						if (emitterLike(candidates[j]) && d <= keepSq) {
							best = j;
							bestSq = d;
						}
						break;
					}
				}
				if (best == UINT32_MAX) {
					for (std::uint32_t j = 0; j < candidates.size(); ++j) {
						if (j == i || !emitterLike(candidates[j]))
							continue;
						const double d = DistSq(candidates[j].pos, c.pos);
						if (d < bestSq || (d == bestSq && best != UINT32_MAX && candidates[j].light < candidates[best].light)) {
							bestSq = d;
							best = j;
						}
					}
				}
				const float target = best != UINT32_MAX ? static_cast<float>(std::sqrt(bestSq)) : a_config.snapDistance;
				float radius = target;
				if (h) {
					h->fillAnchor = best != UINT32_MAX ? candidates[best].light : nullptr;
					h->fillAnchorFrame = a_frame;
					if (h->fillEmitterFrame != 0 && within(h->fillEmitterFrame, 30u, 0.5) && std::isfinite(h->fillEmitter))
						radius = h->fillEmitter + (target - h->fillEmitter) * alpha;
					h->fillEmitter = radius;
					h->fillEmitterFrame = a_frame;
				}
				c.fillEmitter = std::isfinite(radius) ? std::clamp(radius, 1.0f, a_config.snapDistance) : a_config.snapDistance;
				stats_.fillSoftNear += best != UINT32_MAX ? 1 : 0;
				stats_.fillSoftFar += best != UINT32_MAX ? 0 : 1;
			}
		}

		// (53p) Lights Without a Visible Flame: Give to Nearby Fires. A Soft fill light with visible fire / flame emitters (the Soft block's
		// emitterLike lights) within the snap distance casts from those fires' sources: up to two fires (the tag holds two sources), sticky
		// (last frame's fires kept while they are candidates within 1.25 x the snap distance; free places filled nearest first, ties by
		// pointer), target weights by inverse distance (normalised), the own disc's target 0 with fires and 1 without. The weights move toward
		// their targets with time constant kFillEmitterSeconds (real time): a fire coming or going fades the shadow over, never a jump. A fire
		// that is no longer a candidate (its light is gone) drops out at once and the rest are renormalised. While the disc's weight is above
		// kGiveMinWeight the light stays in its fill group (its intensity there x that weight); below, it is ungrouped (giveOnly) and only the
		// fires carry it. Their ranking gets its intensity x their weights and their reach covers its sphere (below, with the snapped lights).
		if (a_config.meshless == kMeshlessSoft && a_config.giveToFires) {
			const double searchSq = static_cast<double>(a_config.snapDistance) * a_config.snapDistance;
			const double keepSq = searchSq * 1.5625;
			// A flame: its editor ID names a fire / candle / torch ... (the census's fixture words; magic glows on tables do not); no label = accepted.
			const auto flameName = [](const char* a_label) {
				char lower[sizeof(Util::LightCensus::Traits::label)]{};
				std::size_t n = 0;
				for (; n + 1 < sizeof(lower) && a_label[n]; ++n)
					lower[n] = static_cast<char>(std::tolower(static_cast<unsigned char>(a_label[n])));
				if (n == 0)
					return true;
				const std::string_view s(lower, n);
				for (const std::string_view w : { "candle", "torch", "brazier", "lantern", "sconce", "chandelier", "fire", "flame", "hearth", "lamp", "forge",
						 "smelter", "ember", "cookpot" })
					if (s.find(w) != std::string_view::npos)
						return true;
				return false;
			};
			const auto fireLike = [&](const Candidate& a) {
				return a.traits.visibleFixture && !a.meshless && !a.fill && a.kind == 0 && a.owner == 0 && !a.spot && !a.beam && !a.direct && flameName(a.traits.label);
			};
			const float alpha = static_cast<float>(1.0 - std::exp(-selectDt / static_cast<double>(kFillEmitterSeconds)));
			for (std::uint32_t i = 0; i < candidates.size(); ++i) {
				auto& c = candidates[i];
				if (!c.fill || c.windowFill)
					continue;
				auto* h = static_cast<History*>(c.hist);
				std::uint32_t fire[2] = { UINT32_MAX, UINT32_MAX };
				bool leaving[2] = { false, false };  // still a fire, but out of reach: fades out (target 0) instead of dropping at once
				float prevW[3] = { 1.0f, 0.0f, 0.0f };
				const bool fresh = !h || h->giveFrame == 0 || !within(h->giveFrame, 30u, 0.5);
				// (53u) Smooth Hand-overs: last frame's effective weights (the tag stage below).
				const bool smooth = a_config.giveSmooth && h;
				const bool effValid = smooth && h->giveEffFrame != 0 && a_frame - h->giveEffFrame <= 2u;
				if (h && !fresh) {
					std::copy_n(h->giveW, 3, prevW);
					for (int k = 0; k < 2; ++k) {
						if (!h->giveFire[k])
							continue;
						for (std::uint32_t j = 0; j < candidates.size(); ++j) {
							if (candidates[j].light != h->giveFire[k])
								continue;
							if (fireLike(candidates[j])) {
								fire[k] = j;
								leaving[k] = DistSq(candidates[j].pos, c.pos) > keepSq;
							}
							break;
						}
						if (fire[k] == UINT32_MAX)
							prevW[1 + k] = 0.0f;  // gone (its light is no longer a candidate): dropped at once
					}
				}
				// Free places: the nearest new fires within the snap distance.
				for (int k = 0; k < 2; ++k) {
					if (fire[k] != UINT32_MAX)
						continue;
					std::uint32_t best = UINT32_MAX;
					double bestSq = searchSq;
					// (53u) Smooth Hand-overs: a fire this light gave to lately (within kGiveRecallSeconds, still within the keep distance) takes the
					// place back before any other: walking about never swaps two fires back and forth.
					if (smooth) {
						for (int r = 0; r < 2 && best == UINT32_MAX; ++r) {
							if (!h->giveRecent[r] || !(h->giveRecentClock[r] >= 0.0) || clock_ - h->giveRecentClock[r] > kGiveRecallSeconds)
								continue;
							for (std::uint32_t j = 0; j < candidates.size(); ++j) {
								if (candidates[j].light != h->giveRecent[r])
									continue;
								if (j != i && j != fire[0] && j != fire[1] && fireLike(candidates[j]) && DistSq(candidates[j].pos, c.pos) <= keepSq)
									best = j;
								break;
							}
						}
					}
					for (std::uint32_t j = 0; j < candidates.size() && !(smooth && best != UINT32_MAX); ++j) {  // (53u) a recalled fire stands
						if (j == i || j == fire[0] || j == fire[1] || !fireLike(candidates[j]))
							continue;
						const double d = DistSq(candidates[j].pos, c.pos);
						if (d < bestSq || (d == bestSq && best != UINT32_MAX && candidates[j].light < candidates[best].light)) {
							bestSq = d;
							best = j;
						}
					}
					fire[k] = best;
					prevW[1 + k] = 0.0f;  // a new fire fades in
				}
				// Targets.
				float target[3] = { 1.0f, 0.0f, 0.0f };
				float inv[2] = { 0.0f, 0.0f };
				for (int k = 0; k < 2; ++k)
					if (fire[k] != UINT32_MAX && !leaving[k])
						inv[k] = 1.0f / std::max(static_cast<float>(std::sqrt(DistSq(candidates[fire[k]].pos, c.pos))), 16.0f);
				const float invSum = inv[0] + inv[1];
				if (invSum > 0.0f) {
					target[0] = 0.0f;
					target[1] = inv[0] / invSum;
					target[2] = inv[1] / invSum;
				}
				float w[3];
				for (int k = 0; k < 3; ++k)
					w[k] = fresh ? target[k] : prevW[k] + (target[k] - prevW[k]) * alpha;
				// A fire that just left took its share away: renormalise what remains (the disc keeps at least its own smoothed share).
				const float sum = w[0] + w[1] + w[2];
				if (sum > 1e-6f)
					for (auto& v : w)
						v /= sum;
				else
					w[0] = 1.0f, w[1] = w[2] = 0.0f;
				for (int k = 0; k < 2; ++k)
					if (w[1 + k] < kGiveMinWeight * 0.5f && target[1 + k] == 0.0f)
						fire[k] = UINT32_MAX, w[1 + k] = 0.0f;
				if (h) {
					for (int k = 0; k < 2; ++k) {
						const RE::BSLight* now = fire[k] != UINT32_MAX ? candidates[fire[k]].light : nullptr;
						// (53u) Smooth Hand-overs: a fire that leaves its place is remembered for the recall above.
						if (smooth && h->giveFire[k] && h->giveFire[k] != now) {
							const int r = (h->giveRecent[0] && (!h->giveRecent[1] || h->giveRecentClock[1] < h->giveRecentClock[0])) ? 1 : 0;
							h->giveRecent[r] = h->giveFire[k];
							h->giveRecentClock[r] = clock_;
						}
						h->giveFire[k] = now;
					}
					std::copy_n(w, 3, h->giveW);
					h->giveFrame = a_frame;
				}
				if (fire[0] == UINT32_MAX && fire[1] == UINT32_MAX)
					continue;  // the Soft disc as before
				c.give[0] = fire[0];
				c.give[1] = fire[1];
				c.giveW[0] = fire[0] != UINT32_MAX ? w[1] : 0.0f;
				c.giveW[1] = fire[1] != UINT32_MAX ? w[2] : 0.0f;
				c.discW = w[0];
				c.giveI = c.intensity;
				c.giveS = c.score;
				++stats_.giveLights;
				stats_.giveTwo += (fire[0] != UINT32_MAX && fire[1] != UINT32_MAX) ? 1 : 0;
				// (53u) Smooth Hand-overs: the disc keeps its fill group (and its share of the ranking) while its effective weight needs it.
				const float discShare = effValid ? std::max(c.discW, h->giveEffDisc) : c.discW;
				if (discShare < kGiveMinWeight && (fire[0] != UINT32_MAX || fire[1] != UINT32_MAX)) {
					c.giveOnly = true;
					c.anchor = fire[0] != UINT32_MAX ? fire[0] : fire[1];  // ungrouped like a snapped light (joined below)
				} else {
					++stats_.giveFading;
					c.intensity *= discShare;  // its share in the fill group's ranking ((53u) its effective share)
					c.score *= discShare;
				}
			}
		}

		// (47w) Merge by membership. 47v keyed the hysteresis on the seed (the brightest member): flickering candles of about the same
		// brightness swapped order, the seed changed, the hysteresis no longer applied and the groups (and their count, slots and the
		// per-pixel selection) flipped from frame to frame. Now: pass 1 keeps every light in last frame's group (by identity) while it
		// is within 1.5 x the merge distance of that group's last centre, whichever member is brightest; pass 2 places the rest
		// (brightest first, as before) into a group whose anchor (last centre, or a new group's first light) is within the merge
		// distance, else a new group. The centre is the members' unweighted mean, so flicker no longer moves it.
		const double keepMergeSq = mergeSq * 2.25;  // (46s) merge hysteresis: 1.5 x the merge distance
		const auto newGroup = [&](std::uint32_t a_index, std::uint32_t a_id, const double (&a_anchor)[3]) {
			const auto& c = candidates[a_index];
			Group group;
			std::copy_n(c.pos, 3, group.pos);
			group.weight = std::max(c.intensity, 1e-4f);
			group.radius = c.read.radius;
			group.intensity = c.intensity;
			group.score = c.score;
			group.strongest = &c;
			group.native = c.native;
			group.spot = c.spot;
			group.fill = c.fill;  // (50a)
			group.fillEmitter = c.fillEmitter;
			group.window = c.windowFill;  // (53p)
			group.kind = c.kind;
			group.owner = c.owner;
			group.direct = c.direct;  // (46x)
			group.aimed = c.aimed;
			std::copy_n(c.aim, 3, group.aim);
			group.boxed = c.boxed;
			std::copy_n(c.boxLo, 3, group.boxLo);
			std::copy_n(c.boxHi, 3, group.boxHi);
			group.id = a_id != 0 ? a_id : nextGroupId_++;
			if (nextGroupId_ == 0)
				nextGroupId_ = 1;  // 0 means "none"
			std::copy_n(a_anchor, 3, group.anchor);
			std::copy_n(c.pos, 3, group.sum);
			group.count = 1;
			groups.push_back(group);
			memberGroup[a_index] = static_cast<std::uint32_t>(groups.size() - 1);
		};
		const auto joinGroup = [&](std::uint32_t a_index, std::uint32_t a_group) {
			const auto& c = candidates[a_index];
			auto& group = groups[a_group];
			group.weight += std::max(c.intensity, 1e-4f);
			for (int k = 0; k < 3; ++k)
				group.sum[k] += c.pos[k];
			++group.count;
			group.radius = std::max(group.radius, c.read.radius);
			group.intensity += c.intensity;
			group.score += c.score;
			group.native = group.native || c.native;
			group.fillEmitter = std::max(group.fillEmitter, c.fillEmitter);  // (50a) fills only join fills
			group.window = group.window || c.windowFill;  // (53p)
			JoinBox(group, c);  // (46x)
			memberGroup[a_index] = a_group;
			++stats_.merged;
		};
		if (fixedMerge) {
			// (50o) Remainder ray on: no history in the grouping. The membership merge above kept two candle plates 52 units apart as one
			// source at their mean (behind a post: a false hard shadow band) and chained three plates 39 - 43 units apart one way or the other
			// depending on what came before. Now the candidates go in a fixed order (light pointer: stable while the light exists, unlike the
			// brightness order), each joins the nearest compatible group seed (its first light) within the merge distance, else seeds a new
			// group: the same light positions always give the same groups, whatever the history or the camera path. Members are within the
			// merge distance of the seed; the centre is their mean (an area emitter of the members' spread, below).
			static constexpr std::uint32_t kPendingId = UINT32_MAX;
			static thread_local std::vector<std::uint32_t> keyOrder;
			keyOrder.clear();
			for (std::uint32_t i = 0; i < candidates.size(); ++i) {
				if (candidates[i].anchor == UINT32_MAX)  // (46s) snapped: after the groups exist
					keyOrder.push_back(i);
			}
			std::sort(keyOrder.begin(), keyOrder.end(), [](std::uint32_t a, std::uint32_t b) { return candidates[a].light < candidates[b].light; });
			// (53q) B3 Merge Far Lights: per static candidate (world light, not carried, not a spot / direct / fill, not an engine shadow-map
			// light) its far merge radius clamp(k x d, kFarMergeMin, kFarMergeMax) (k: Far Light Merge Strength) as a half-octave level
			// x = 2 log2(radius / 16), held while x stays within kFarLevelHold of it (no regrouping while the camera moves a little: the radius
			// changes in steps of 1.41 x, each only after the distance changed by about 1.68 x half a step). A pair merges within
			// max(the merge distance, the smaller of the two radii). Off (or not eligible): level -1, the merge distance alone.
			static thread_local std::vector<int> farLevel;
			farLevel.assign(candidates.size(), -1);
			if (a_config.mergeFar) {
				const double k = std::isfinite(a_config.mergeFarStrength) ? std::clamp(static_cast<double>(a_config.mergeFarStrength), static_cast<double>(kFarMergeStrengthMin), static_cast<double>(kFarMergeStrengthMax)) : static_cast<double>(kFarMergeStrengthDefault);
				for (const std::uint32_t i : keyOrder) {
					const auto& c = candidates[i];
					if (c.kind != 0 || c.owner != 0 || c.spot || c.direct || c.fill || c.native)
						continue;
					const double radius = std::clamp(k * std::sqrt(DistSq(c.pos, a_camera)), kFarMergeMin, kFarMergeMax);
					const double x = std::clamp(2.0 * std::log2(radius / kFarMergeMin), 0.0, static_cast<double>(kFarLevels));
					if (!std::isfinite(x))
						continue;
					auto* h = static_cast<History*>(c.hist);
					int level = static_cast<int>(std::lround(x));
					if (h && h->farLevel >= 0 && std::abs(x - h->farLevel) < kFarLevelHold)
						level = h->farLevel;
					level = std::clamp(level, 0, kFarLevels);
					if (h)
						h->farLevel = level;
					farLevel[i] = level;
				}
			}
			const auto farRadius = [](int a_level) { return std::min(kFarMergeMin * std::exp2(0.5 * static_cast<double>(a_level)), kFarMergeMax); };
			// (53s) Not Through Walls: each fixed-merge group's members so far (a far join needs the candidate to see every member farther than the
			// fixed merge distance from it; unknown = not yet).
			static thread_local std::vector<std::vector<std::uint32_t>> farMembers;
			const bool wallTest = a_config.mergeFar && a_config.mergeFarVisible;
			if (wallTest) {
				for (auto& memberList : farMembers)
					memberList.clear();
			}
			const auto clearanceOf = [&](const Candidate& a_c) { return std::min(a_config.clearance, a_c.read.radius * 0.5f); };
			const auto SeesMembers = [&](std::uint32_t a_index, std::uint32_t a_group, bool& o_unknown) {
				const auto& c = candidates[a_index];
				for (const std::uint32_t j : farMembers[a_group]) {
					const auto& other = candidates[j];
					if (DistSq(other.pos, c.pos) <= mergeSq)
						continue;  // within the fixed merge distance: merged as before
					const std::uint8_t st = PairState(c.light, c.pos, clearanceOf(c), other.light, other.pos, clearanceOf(other));
					if (st != 1u) {
						o_unknown = st == 0u;
						return false;
					}
				}
				return true;
			};
			for (const std::uint32_t i : keyOrder) {
				const auto& c = candidates[i];
				std::uint32_t found = UINT32_MAX;
				double best = mergeSq;
				bool farOnly = false;
				bool refusedWall = false, refusedUnknown = false;
				for (std::uint32_t g = 0; g < groups.size() && !c.spot && !c.direct; ++g) {
					const auto& group = groups[g];
					if (group.spot || group.direct || group.kind != c.kind || group.owner != c.owner || group.fill != c.fill)
						continue;
					const double d = DistSq(group.anchor, c.pos);
					if (farLevel[i] >= 0 && group.farLevel >= 0) {
						const double r = std::max(fixedMergeDistance, farRadius(std::min(farLevel[i], group.farLevel)));
						if (d <= r * r && (found == UINT32_MAX || d < best) && wallTest) {
							bool unknown = false;
							if (!SeesMembers(i, g, unknown)) {
								(unknown ? refusedUnknown : refusedWall) = true;
								continue;  // (53s) a wall between them (or no answer yet): not this group
							}
						}
						if (d <= r * r && (found == UINT32_MAX || d < best)) {
							best = d;
							found = g;
							farOnly = d > mergeSq;
						}
						continue;
					}
					if (d <= mergeSq && (found == UINT32_MAX || d < best)) {  // 53p: the nearest seed within the merge distance (ties: the first)
						best = d;
						found = g;
						farOnly = false;
					}
				}
				if (found == UINT32_MAX) {
					newGroup(i, kPendingId, c.pos);
					groups.back().farLevel = farLevel[i];
				} else {
					joinGroup(i, found);
					stats_.farMerged += farOnly ? 1 : 0;
				}
				if (wallTest) {
					const std::uint32_t g = memberGroup[i];
					if (farMembers.size() <= g)
						farMembers.resize(g + 1);
					farMembers[g].push_back(i);
					stats_.farRefusedWall += refusedWall ? 1 : 0;
					stats_.farRefusedUnknown += (refusedUnknown && !refusedWall) ? 1 : 0;
				}
			}
			stats_.pairRays = static_cast<std::uint32_t>(std::min<std::size_t>(pairRequests_.size(), kPairRays));
			stats_.pairCached = static_cast<std::uint32_t>(pairs_.size());
			// Identities (only the slots, the cap's tie hysteresis and the denoiser's history follow them, not the grouping): the first member
			// (pointer order) whose last-frame group is still known and not yet claimed this frame lends its identity, else a new one.
			static thread_local std::vector<std::uint32_t> claimed;
			claimed.clear();
			for (std::uint32_t g = 0; g < groups.size(); ++g) {
				auto& group = groups[g];
				std::uint32_t id = 0;
				for (const std::uint32_t i : keyOrder) {
					if (memberGroup[i] != g)
						continue;
					const auto* h = static_cast<const History*>(candidates[i].hist);
					if (!h || h->groupId == 0 || h->groupId == kPendingId || a_frame - h->groupFrame > 2u)
						continue;
					const auto mem = groupMemory_.find(h->groupId);
					if (mem == groupMemory_.end() || a_frame - mem->second.frame > 2u || mem->second.kind != group.kind ||
						mem->second.owner != group.owner || mem->second.fill != group.fill)
						continue;
					if (std::find(claimed.begin(), claimed.end(), h->groupId) != claimed.end())
						continue;
					id = h->groupId;
					break;
				}
				if (id == 0) {
					id = nextGroupId_++;
					if (nextGroupId_ == 0 || nextGroupId_ == kPendingId)
						nextGroupId_ = 1;  // 0 means "none"
				}
				group.id = id;
				claimed.push_back(id);
			}
		}
		// Pass 1: last frame's groups, by identity.
		for (std::uint32_t i = 0; i < candidates.size() && !fixedMerge; ++i) {
			const auto& c = candidates[i];
			if (c.anchor != UINT32_MAX)
				continue;  // (46s) snapped: after the groups exist
			const auto* h = static_cast<const History*>(c.hist);
			if (!h || h->groupId == 0 || a_frame - h->groupFrame > 2u)
				continue;
			const auto mem = groupMemory_.find(h->groupId);
			if (mem == groupMemory_.end() || a_frame - mem->second.frame > 2u || mem->second.kind != c.kind || mem->second.owner != c.owner ||
				mem->second.fill != c.fill)  // (50a)
				continue;
			const double d = DistSq(mem->second.centre, c.pos);
			if (d > keepMergeSq)
				continue;
			std::uint32_t found = UINT32_MAX;
			for (std::uint32_t g = 0; g < groups.size(); ++g) {
				if (groups[g].id == h->groupId) {
					found = g;
					break;
				}
			}
			if (found == UINT32_MAX) {
				newGroup(i, h->groupId, mem->second.centre);
			} else {
				// (46c) Spot lights keep a source of their own (their cone and direction are theirs). (46x) Direct fills too (their aim).
				// (A spot or direct fill was alone in its group: a second light under the same identity cannot happen; defensive.)
				if (c.spot || c.direct || groups[found].spot || groups[found].direct || groups[found].fill != c.fill)
					continue;
				joinGroup(i, found);
			}
			stats_.mergeKept += d > mergeSq ? 1 : 0;
		}
		// Pass 2: the rest, brightest first.
		for (std::uint32_t i = 0; i < candidates.size() && !fixedMerge; ++i) {
			const auto& c = candidates[i];
			if (c.anchor != UINT32_MAX || memberGroup[i] != UINT32_MAX)
				continue;
			std::uint32_t found = UINT32_MAX;
			for (std::uint32_t g = 0; g < groups.size() && !c.spot && !c.direct; ++g) {
				const auto& group = groups[g];
				if (group.spot || group.direct || group.kind != c.kind || group.owner != c.owner || group.fill != c.fill)  // (50a) fills with fills
					continue;
				if (DistSq(group.anchor, c.pos) <= mergeSq) {
					found = g;
					break;
				}
			}
			if (found == UINT32_MAX)
				newGroup(i, 0, c.pos);
			else
				joinGroup(i, found);
		}
		// The centres (unweighted means) and the representative light: last frame's while it is still a member and within 80 % of the
		// brightest member's (smoothed) intensity, else the brightest. It gives the GPU source its fade / size terms and the label.
		for (auto& group : groups) {
			if (group.count > 1) {
				for (int k = 0; k < 3; ++k)
					group.pos[k] = group.sum[k] / static_cast<double>(group.count);
			}
		}
		if (fixedMerge) {
			// (50o) A merged group is an area light covering its members (many-light methods never collapse near lights into one point for
			// visibility: Lightcuts clusters only within an error bound; here the cluster casts as an emitter of its members' spread): the
			// distance from the centre to the farthest merged member. A Soft fill group takes the larger of that and its own radius.
			for (std::uint32_t i = 0; i < candidates.size(); ++i) {
				const std::uint32_t g = memberGroup[i];
				if (g == UINT32_MAX || candidates[i].anchor != UINT32_MAX || groups[g].count < 2)
					continue;
				const float d = static_cast<float>(std::sqrt(DistSq(groups[g].pos, candidates[i].pos)));
				if (std::isfinite(d))
					groups[g].spread = std::max(groups[g].spread, d);
			}
			for (auto& group : groups) {
				if (group.fill)
					group.fillEmitter = std::max(group.fillEmitter, group.spread);
			}
		}
		for (std::uint32_t i = 0; i < candidates.size(); ++i) {
			const std::uint32_t g = memberGroup[i];
			if (g == UINT32_MAX || candidates[i].anchor != UINT32_MAX)
				continue;
			auto& group = groups[g];
			if (group.strongest && candidates[i].intensity > group.strongest->intensity)
				group.strongest = &candidates[i];
		}
		for (std::uint32_t i = 0; i < candidates.size() && !fixedMerge; ++i) {  // (50o) no kept representative with the remainder ray
			const std::uint32_t g = memberGroup[i];
			if (g == UINT32_MAX || candidates[i].anchor != UINT32_MAX)
				continue;
			auto& group = groups[g];
			const auto mem = groupMemory_.find(group.id);
			if (mem != groupMemory_.end() && mem->second.representative == candidates[i].light && group.strongest &&
				candidates[i].intensity >= group.strongest->intensity * 0.8f)
				group.strongest = &candidates[i];
		}
		// (46s) Snapped lights join their fixture's group: their intensity counts, the centre stays the fixture's.
		for (std::uint32_t i = 0; i < candidates.size(); ++i) {
			const auto& c = candidates[i];
			if (c.anchor == UINT32_MAX || c.giveOnly)  // (53p) giving lights below
				continue;
			const std::uint32_t g = memberGroup[c.anchor];
			if (g == UINT32_MAX)
				continue;  // cannot happen (an anchor is never snapped itself)
			groups[g].intensity += c.intensity;
			groups[g].score += c.score;
			JoinBox(groups[g], c);  // (46x)
			memberGroup[i] = g;
			++stats_.snapped;
		}
		// (53p) Give to Nearby Fires: each fire's group ranks with the light's intensity x that fire's weight (the disc's share stayed in its
		// fill group); a light whose disc has faded out is tagged through its first fire's group (memberGroup), both fires below (the tags).
		for (std::uint32_t i = 0; i < candidates.size(); ++i) {
			const auto& c = candidates[i];
			if (c.give[0] == UINT32_MAX && c.give[1] == UINT32_MAX)
				continue;
			for (int k = 0; k < 2; ++k) {
				if (c.give[k] == UINT32_MAX)
					continue;
				const std::uint32_t g = memberGroup[c.give[k]];
				if (g == UINT32_MAX)
					continue;
				groups[g].intensity += c.giveI * c.giveW[k];
				groups[g].score += c.giveS * c.giveW[k];
				JoinBox(groups[g], c);
			}
			if (c.giveOnly)
				memberGroup[i] = memberGroup[c.anchor];
		}
		// (46t) Reach, once the centres are final: a snapped light (up to the snap distance away, its own radius) lit pixels
		// outside its fixture's sphere, which then got no traced shadow -- the shadow ended in a hard line at the fixture's
		// radius. Each snapped or merged member (Merge Hysteresis, always since 47m: the centre moves off the seed) widens
		// the source's reach to cover its sphere.
		for (auto& group : groups)
			group.reach = group.radius;
		for (std::uint32_t i = 0; i < candidates.size(); ++i) {
			const std::uint32_t g = memberGroup[i];
			if (g == UINT32_MAX)
				continue;
			const auto& c = candidates[i];
			auto& group = groups[g];
			if (group.spot)
				continue;
			const float cover = static_cast<float>(std::sqrt(DistSq(group.pos, c.pos))) + c.read.radius;
			if (std::isfinite(cover))
				group.reach = std::max(group.reach, cover);
		}
		// (53p) Give to Nearby Fires: every fire it gives to covers its sphere (the pixels it lights get that fire's traced shadow).
		for (std::uint32_t i = 0; i < candidates.size(); ++i) {
			const auto& c = candidates[i];
			for (int k = 0; k < 2; ++k) {
				if (c.give[k] == UINT32_MAX)
					continue;
				const std::uint32_t g = memberGroup[c.give[k]];
				if (g == UINT32_MAX || groups[g].spot)
					continue;
				const float cover = static_cast<float>(std::sqrt(DistSq(groups[g].pos, c.pos))) + c.read.radius;
				if (std::isfinite(cover))
					groups[g].reach = std::max(groups[g].reach, cover);
			}
		}
		// (53s) Fade Without Flashes: each candidate's group of last frame (the split-off part of a group that made the cap holds like it).
		static thread_local std::vector<std::uint32_t> prevGroupId;
		prevGroupId.assign(noFlash ? candidates.size() : 0, 0u);
		for (std::uint32_t i = 0; i < candidates.size(); ++i) {
			const auto& c = candidates[i];
			if (c.meshless && c.anchor == UINT32_MAX && !c.fill)  // (50a) not a Soft fill
				++stats_.meshlessOwn;
			if (noFlash) {
				if (auto* h = static_cast<History*>(c.hist)) {
					if (h->groupFrame != 0 && a_frame - h->groupFrame <= 2u)
						prevGroupId[i] = h->groupId;
					h->candFrame = a_frame;
					h->candGroup = memberGroup[i];
					// (53u) Smooth Hand-overs: a light giving to fires too (left out by the rules -- past the distance limit -- it fades out on a carrier
					// from its first source instead of losing its shadow at once).
					h->fadeEligible = !c.spot && !c.native && c.kind == 0 && c.owner == 0 &&
					                  (a_config.giveSmooth || (c.give[0] == UINT32_MAX && c.give[1] == UINT32_MAX));
				}
			}
			// (46s) Merge hysteresis; (47w) the identity of the group each light is in (seeds too; none for snapped lights).
			if (auto* h = static_cast<History*>(c.hist)) {
				const std::uint32_t g = memberGroup[i];
				h->groupId = (g != UINT32_MAX && c.anchor == UINT32_MAX) ? groups[g].id : 0u;
				h->groupFrame = a_frame;
			}
		}

		// Cap by screen influence.
		static thread_local std::vector<std::uint32_t> order;
		order.resize(groups.size());
		for (std::uint32_t g = 0; g < groups.size(); ++g)
			order[g] = g;
		// (53q) B1 Fade Shadows In and Out: kFadeReserve slots stay for sources fading out.
		const bool fade = a_config.shadowFade;
		const float fadeStep = static_cast<float>(selectDt / kFadeSeconds);
		const std::uint32_t cap = std::clamp<std::uint32_t>(a_config.maxSources, 1u, fade ? kMaxSources - kFadeReserve : kMaxSources);
		const bool windowAfter = a_config.windowFill && a_config.windowFillAfter;  // (53s)
		if (steadySelection && order.size() > cap) {
			// (50n) Steady Light Selection: the steady score, with a time-based tie hysteresis on the cap only (a group that made the cap within
			// kCapHoldSeconds ranks x kCapHoldBonus: two groups of about the same score do not swap places at the cap from frame to frame).
			static thread_local std::vector<float> capKey;
			capKey.assign(groups.size(), 0.0f);
			// (53s) Fade Without Flashes: the latest cap clock of the groups its members were in last frame (a group split off on approach holds
			// like the group it came from, instead of falling under the cap at once: its lights' shadow would go with it).
			static thread_local std::vector<double> inheritedCap;
			inheritedCap.assign(noFlash ? groups.size() : 0, -1.0);
			if (noFlash) {
				for (std::uint32_t i = 0; i < candidates.size(); ++i) {
					const std::uint32_t g = memberGroup[i];
					if (g == UINT32_MAX || prevGroupId[i] == 0 || prevGroupId[i] == groups[g].id)
						continue;
					if (const auto pm = groupMemory_.find(prevGroupId[i]); pm != groupMemory_.end())
						inheritedCap[g] = std::max(inheritedCap[g], pm->second.capClock);
				}
			}
			for (std::uint32_t g = 0; g < groups.size(); ++g) {
				const auto mem = groupMemory_.find(groups[g].id);
				// (53q) Steady Light Shadows (A3): static groups (world lights, not carried) hold longer and stronger.
				const bool steadyHold = a_config.steadyShadows && groups[g].kind == 0 && groups[g].owner == 0;
				const double holdSeconds = steadyHold ? kCapHoldSecondsSteady : kCapHoldSeconds;
				const float holdBonus = steadyHold ? kCapHoldBonusSteady : kCapHoldBonus;
				const bool held = (mem != groupMemory_.end() && mem->second.capClock >= 0.0 && clock_ - mem->second.capClock <= holdSeconds) ||
				                  (noFlash && inheritedCap[g] >= 0.0 && clock_ - inheritedCap[g] <= holdSeconds);
				capKey[g] = groups[g].score * (held && groups[g].score < FLT_MAX ? holdBonus : 1.0f);
			}
			// (53s) Window Fills After Candles: every non-window group first (a window fill never pushes a candle out of the cap).
			std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
				if (windowAfter && groups[a].window != groups[b].window)
					return !groups[a].window;
				return capKey[a] > capKey[b] || (capKey[a] == capKey[b] && groups[a].id < groups[b].id);
			});
		} else {
			std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
				if (windowAfter && groups[a].window != groups[b].window)
					return !groups[a].window;
				return groups[a].score > groups[b].score;
			});
		}
		if (order.size() > cap) {
			stats_.capped = static_cast<std::uint32_t>(order.size() - cap);
			// (53p) Window fills displacing fixtures at the cap: a non-window group past the cap that would have made it without the window
			// groups (its rank among the non-window groups is under the cap).
			std::uint32_t nonWindowRank = 0;
			for (std::size_t r = 0; r < order.size(); ++r) {
				if (groups[order[r]].window)
					continue;
				if (r >= cap && nonWindowRank < cap)
					++stats_.windowFillDisplaced;
				++nonWindowRank;
			}
			// (53s) Window Fills After Candles: up to kWindowExtraSlots window-fill groups past the cap (the strongest by their own ranking and
			// hold) take physical slots the cap leaves unused (below kMaxSources - kFadeReserve with fades): a window fill never displaces a candle
			// and still keeps its traced shadow at a low Max Lights. No spare slot (the cap already at that limit): only the space left, as above.
			const std::uint32_t slotLimit = fade ? kMaxSources - kFadeReserve : kMaxSources;
			const std::uint32_t extra = windowAfter && slotLimit > cap ? std::min(kWindowExtraSlots, slotLimit - cap) : 0u;
			std::uint32_t kept = cap;
			for (std::size_t r = cap; r < order.size() && kept < cap + extra; ++r) {
				if (groups[order[r]].window)
					order[kept++] = order[r];
			}
			stats_.windowExtra = kept - cap;
			order.resize(kept);
		}

		// Slots: a source keeps the slot of last frame's source nearest to it (within the merge distance);
		// new ones take a slot freed at least two frames ago when there is one (the denoiser's history of the
		// old source is gone by then).
		// (46d) Only a slot of the same kind (a carried torch never takes over a lantern's history), and the distance the
		// source moved since last frame goes to the denoiser (SlotMotion): a moving light drops its history in proportion.
		std::array<bool, kMaxSources> taken{};
		motion_.fill(255);
		// (53q) B1: a static faded group's traced position glides over kFadeSeconds when its centre jumps (a merge regrouped, a group split
		// off): its shadow moves instead of jumping. Carried / player / spell lights, engine shadow-map lights, spots and aimed fills: as 53p.
		const auto Glides = [fade](const Group& a_group) { return fade && a_group.kind == 0 && a_group.owner == 0 && !a_group.native && !a_group.spot && !a_group.direct; };
		// (53q) B1 glide: each group's own motion this frame (its members' mean move since last frame; 0 for a light new this frame), which
		// its traced position follows at once (a carried-along fixture keeps up); only the rest of the way (a regroup) is speed-capped.
		static thread_local std::vector<std::array<double, 3>> groupMotion;
		static thread_local std::vector<std::uint32_t> motionCount;
		groupMotion.assign(groups.size(), { 0.0, 0.0, 0.0 });
		motionCount.assign(groups.size(), 0u);
		for (std::uint32_t i = 0; i < candidates.size(); ++i) {
			auto* h = static_cast<History*>(candidates[i].hist);
			if (!h)
				continue;
			const std::uint32_t g = memberGroup[i];
			if (g != UINT32_MAX && h->prevPosFrame != 0 && h->prevPosFrame + 1u == a_frame) {
				for (int k = 0; k < 3; ++k)
					groupMotion[g][k] += candidates[i].pos[k] - h->prevPos[k];
				++motionCount[g];
			}
			std::copy_n(candidates[i].pos, 3, h->prevPos);
			h->prevPosFrame = a_frame;
		}
		for (std::uint32_t g = 0; g < groups.size(); ++g) {
			for (int k = 0; k < 3; ++k)
				groupMotion[g][k] = motionCount[g] ? groupMotion[g][k] / motionCount[g] : 0.0;
		}
		// (53q) B1 Retag Without a Jump: a world light (not a spot, an engine shadow-map light, a carried / player / spell light or a Give to
		// Nearby Fires light) whose group changed keeps the source it read last frame (its group within the cap: else it fades out as
		// before) until its new group's source is where that shadow came from: within kRetagDegrees seen from the camera and from anything
		// farther away (and at least as strong: it never lightens); meanwhile a carrier (a free slot starting where its shadow came from)
		// moves there at most kCarrierDegPerSecond, or (no free slot) it stays on its old group's source (delayed). One source at a time:
		// never doubled, never a jump. Last frame's slot of such a light stays live as a carrier when its own group is gone.
		static thread_local std::vector<char> inCap;
		inCap.assign(groups.size(), 0);
		for (const std::uint32_t g : order)
			inCap[g] = 1;
		const auto HoldEligible = [&](std::uint32_t a_index) {
			const auto& c = candidates[a_index];
			return fade && c.hist && !c.spot && !c.native && c.kind == 0 && c.owner == 0 && c.give[0] == UINT32_MAX && c.give[1] == UINT32_MAX &&
			       memberGroup[a_index] != UINT32_MAX && inCap[memberGroup[a_index]];
		};
		const auto PrevRead = [&](const History* a_hist) -> std::uint32_t {
			if (!a_hist || a_hist->readSlot >= kMaxSources || a_hist->readFrame + 1u != a_frame || a_hist->shownFrame != a_hist->readFrame)
				return UINT32_MAX;
			const auto& s = slots_[a_hist->readSlot];
			// (53s) Fade Without Flashes: also a slot fading out (the light was lent its kept tag): a weaker new source waits on a carrier from there.
			// (53u) Lights Joining a Group Fade In: and the slot still serves the source it read (not freed and given to another source since).
			return (s.live && (!s.fading || noFlash) && !s.noFade && s.kind == 0 && (!joinFadeOn || s.gen == a_hist->readGen)) ? a_hist->readSlot : UINT32_MAX;
		};
		// (53s) Fade Without Flashes: what a light's last shown strength has decayed to by now at the fade rate (0 past kShownMemorySeconds;
		// a light looked at without a source remembers 0, so a new slot never starts darker than what it showed).
		const auto Remembered = [&](const History* a_hist) -> float {
			if (!a_hist || a_hist->shownClock < 0.0 || !(a_hist->shown > 0.0f))
				return 0.0f;
			const double age = clock_ - a_hist->shownClock;
			if (!(age >= 0.0) || age > kShownMemorySeconds)
				return 0.0f;
			return std::clamp(a_hist->shown - static_cast<float>(std::max(age - selectDt, 0.0) / kFadeSeconds), 0.0f, 1.0f);
		};
		constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
		// Moves a_pos toward a_to by at most a_degrees seen from the camera (and from anything farther away).
		const auto Toward = [&](double* a_pos, const double* a_to, double a_degrees) {
			const double rem = std::sqrt(DistSq(a_pos, a_to));
			const double step = std::sin(std::clamp(a_degrees, 0.0, 10.0) * kDegToRad) * std::max(std::sqrt(DistSq(a_pos, a_camera)), 1.0);
			if (!std::isfinite(rem) || !std::isfinite(step) || rem <= step) {
				std::copy_n(a_to, 3, a_pos);
				return;
			}
			for (int k = 0; k < 3; ++k)
				a_pos[k] += (a_to[k] - a_pos[k]) * (step / rem);
		};
		const auto Close = [&](const double* a_from, const double* a_to) {
			const double r = std::max(std::sqrt(DistSq(a_to, a_camera)), 1.0) * std::sin(kRetagDegrees * kDegToRad);
			return DistSq(a_from, a_to) <= r * r;
		};
		std::uint64_t readLast = 0;
		for (std::uint32_t i = 0; i < candidates.size(); ++i) {
			if (!HoldEligible(i))
				continue;
			const std::uint32_t p = PrevRead(static_cast<const History*>(candidates[i].hist));
			if (p != UINT32_MAX)
				readLast |= 1ull << p;
		}
		// (53u) Lights Joining a Group Fade In: a Give to Nearby Fires light's join carrier stays a carrier while the light fades in on it.
		for (std::uint32_t i = 0; i < candidates.size() && joinFadeOn; ++i) {
			const auto* gh = static_cast<const History*>(candidates[i].hist);
			if (!gh || (candidates[i].give[0] == UINT32_MAX && candidates[i].give[1] == UINT32_MAX) || gh->giveJoinSlot >= kMaxSources)
				continue;
			const auto& js = slots_[gh->giveJoinSlot];
			if (js.live && js.carrier && js.gen == gh->giveJoinGen)
				readLast |= 1ull << gh->giveJoinSlot;
		}
		// (47w) First a group's own slot from last frame (same identity: a member stayed), so membership changes do not move it to a
		// new slot (the denoiser's history goes with the slot); the motion of its centre goes to the denoiser as below.
		for (const std::uint32_t g : order) {
			auto& group = groups[g];
			const auto mem = groupMemory_.find(group.id);
			std::uint32_t s = (mem == groupMemory_.end() || a_frame - mem->second.frame > 2u) ? UINT32_MAX : mem->second.slot;
			if (fade && s >= kMaxSources) {
				// (53q) B1: a group back within the cap takes its slot that is still fading out (its strength ramps up from where it is).
				for (std::uint32_t f = 0; f < kMaxSources; ++f) {
					if (slots_[f].live && slots_[f].fading && slots_[f].groupId == group.id && !taken[f]) {
						s = f;
						break;
					}
				}
			}
			if (s >= kMaxSources || !slots_[s].live || taken[s] || slots_[s].kind != group.kind)
				continue;
			group.slot = s;
			taken[s] = true;
			const double moved = std::sqrt(DistSq(slots_[s].pos, group.pos));
			motion_[s] = static_cast<std::uint8_t>(std::clamp(moved / kMotionFullUnits * 255.0, 0.0, 255.0));
		}
		// (53s) Fade Without Flashes: per slot, the group of the lights that showed its shadow last frame (none, one group, or several / a light
		// in no group this frame): the nearest-slot reuse below never takes a slot other lights still show (it fades out for them instead).
		static constexpr std::uint32_t kReadersNone = UINT32_MAX, kReadersMixed = UINT32_MAX - 1;
		std::array<std::uint32_t, kMaxSources> slotReaders;
		slotReaders.fill(kReadersNone);
		if (noFlash) {
			for (const auto& [light, h] : history_) {
				if (h.readSlot >= kMaxSources || h.readFrame + 1u != a_frame)
					continue;
				const std::uint32_t g = h.candFrame == a_frame ? h.candGroup : UINT32_MAX;
				auto& r = slotReaders[h.readSlot];
				r = g == UINT32_MAX ? kReadersMixed : (r == kReadersNone || r == g ? g : kReadersMixed);
			}
		}
		for (const std::uint32_t g : order) {
			auto& group = groups[g];
			if (group.slot != UINT32_MAX)
				continue;  // (47w) kept its own slot
			double best = slotSq;  // (50o) the old merge distance (= mergeSq without the remainder ray)
			std::uint32_t bestSlot = UINT32_MAX;
			for (std::uint32_t s = 0; s < kMaxSources; ++s) {
				if (!slots_[s].live || taken[s] || slots_[s].kind != group.kind)
					continue;
				if (noFlash && slotReaders[s] != kReadersNone && slotReaders[s] != g)
					continue;  // (53s) still showing other lights' shadow
				const double ex = slots_[s].pos[0] - group.pos[0], ey = slots_[s].pos[1] - group.pos[1], ez = slots_[s].pos[2] - group.pos[2];
				const double d = ex * ex + ey * ey + ez * ez;
				if (d <= best) {
					best = d;
					bestSlot = s;
				}
			}
			if (bestSlot != UINT32_MAX) {
				group.slot = bestSlot;
				taken[bestSlot] = true;
				const double moved = std::sqrt(best);
				motion_[bestSlot] = static_cast<std::uint8_t>(std::clamp(moved / kMotionFullUnits * 255.0, 0.0, 255.0));
			}
		}
		// Last frame's slots that found no source are free from now on. (53q) B1: unless it fades out first (still live with its last
		// record and tags, the strength ramping down); free once at 0. Engine shadow-map lights and spots are given up at once (as 53p).
		for (std::uint32_t s = 0; s < kMaxSources; ++s) {
			auto& slot = slots_[s];
			if (!slot.live || taken[s])
				continue;
			if (fade && !slot.noFade && !slot.fading && ((readLast >> s) & 1ull)) {
				slot.carrier = true;  // (53q) a light of it moves to another group: it stays (a carrier) while that light reads it
				slot.groupId = 0;
				taken[s] = true;
				continue;
			}
			slot.carrier = false;
			slot.fadeOut = false;
			if (fade && !slot.noFade) {
				slot.fading = true;
				slot.strength -= fadeStep;
				if (slot.strength > 0.0f) {
					taken[s] = true;  // reserved while it fades
					continue;
				}
			}
			slot.live = false;
			slot.fading = false;
			slot.strength = 1.0f;
			slot.tags.clear();
			slot.freedFrame = a_frame;
			slot.gen = nextSlotGen_++;  // (53u)
		}
		// (53s) Fade Without Flashes: groups whose lights show a shadow (remembered) take the free slots first; a group new to the trace waits.
		static thread_local std::vector<std::uint32_t> newOrder;
		newOrder.assign(order.begin(), order.end());
		if (noFlash) {
			static thread_local std::vector<char> shows;
			shows.assign(groups.size(), 0);
			for (std::uint32_t i = 0; i < candidates.size(); ++i)
				if (memberGroup[i] != UINT32_MAX && groups[memberGroup[i]].slot == UINT32_MAX && Remembered(static_cast<const History*>(candidates[i].hist)) > 0.0f)
					shows[memberGroup[i]] = 1;
			std::stable_sort(newOrder.begin(), newOrder.end(), [&](std::uint32_t a, std::uint32_t b) { return shows[a] > shows[b]; });
		}
		for (const std::uint32_t g : newOrder) {
			auto& group = groups[g];
			if (group.slot != UINT32_MAX)
				continue;
			std::uint32_t pick = UINT32_MAX, fallback = UINT32_MAX;
			for (std::uint32_t s = 0; s < kMaxSources; ++s) {
				if (taken[s] || slots_[s].live)
					continue;
				if (a_frame - slots_[s].freedFrame >= 2u || slots_[s].freedFrame == 0) {
					pick = s;
					break;
				}
				if (fallback == UINT32_MAX)
					fallback = s;
			}
			if (pick == UINT32_MAX)
				pick = fallback;
			if (pick == UINT32_MAX) {
				stats_.fadeWaiting += 1;  // (53q) B1: every free slot is still fading out: it waits (no source, no tag); else cannot happen
				continue;
			}
			group.slot = pick;
			taken[pick] = true;
			// (53q) B1: a new source fades in (raised below; 1 at once without the fade) from the strongest shadow its lights showed last
			// frame (0 for new lights; a group that split off keeps its lights' shadow instead of dropping to 0), and its position glides from
			// where that shadow came from (the old source) to its own centre (no jump of the shadow's direction).
			float inherit = 0.0f;
			const double* inheritPos = nullptr;
			if (fade) {
				for (std::uint32_t i = 0; i < candidates.size(); ++i) {
					if (memberGroup[i] != g)
						continue;
					const auto* h = static_cast<const History*>(candidates[i].hist);
					// (53s) Fade Without Flashes: the remembered shown strength (time-stamped, decayed), not only the last two frames' (53r: a
					// light without a source for three frames started again from 0).
					const float v = noFlash ? Remembered(h) : ((h && h->shownFrame != 0 && a_frame - h->shownFrame <= 2u) ? h->shown : 0.0f);
					if (h && v > inherit) {
						inherit = v;
						inheritPos = h->shownPos;
					}
				}
			}
			slots_[pick].strength = std::clamp(inherit, 0.0f, 1.0f);
			slots_[pick].fresh = true;
			slots_[pick].carrier = false;
			slots_[pick].fadeOut = false;
			slots_[pick].inherit = false;
			if (inheritPos && Glides(group)) {
				std::copy_n(inheritPos, 3, slots_[pick].glideFrom);
				slots_[pick].inherit = true;
			}
			++stats_.slotChanges;
		}

		// (47w) This frame's groups for the next frame's merge and slots (capped ones too: no slot); groups not seen for a few frames go.
		for (const auto& group : groups) {
			auto& mem = groupMemory_[group.id];
			std::copy_n(group.pos, 3, mem.centre);
			mem.representative = group.strongest ? group.strongest->light : nullptr;
			mem.slot = group.slot;
			mem.frame = a_frame;
			mem.owner = group.owner;
			mem.kind = group.kind;
			mem.fill = group.fill;  // (50a)
			if (group.slot != UINT32_MAX)
				mem.capClock = clock_;  // (50n) made the cap (the cap's tie hysteresis)
		}
		std::erase_if(groupMemory_, [&](const auto& a_entry) { return a_frame - a_entry.second.frame > 2u; });

		// GPU records and tags.
		slotBeams_.fill(nullptr);  // (46g)
		std::uint32_t scan = 0;
		// (46y) Non-RT casters mode: SSPLS for the occluders the trace does not see, its contact length in bits 16-23.
		const std::uint32_t contactBits = a_config.ssplsNonRT ? static_cast<std::uint32_t>(std::lround(std::clamp(std::isfinite(a_config.ssplsContact) ? a_config.ssplsContact : 0.0f, 0.0f, 31.875f) * 8.0f)) : 0u;
		const std::uint32_t tagFlags = (a_config.ssplsNonRT ? (kTagSSPLSNonRT | (contactBits << kTagContactShift)) : 0u) |
		                               (a_config.waterBed ? kTagWaterBed : 0u);
		std::uint32_t clearanceBits;
		// (53q) B2 No Hard Distance Cut: 1 inside kNoCutBandLo x the limit, smoothstep to 0 at kNoCutBandHi x (off: 1).
		const auto distanceBand = [&](const double* a_pos) -> float {
			if (!a_config.noHardCut || !(a_config.maxDistance > 1.0f))
				return 1.0f;
			const double x = std::sqrt(DistSq(a_pos, a_camera)) / a_config.maxDistance;
			const double t = std::isfinite(x) ? std::clamp((kNoCutBandHi - x) / (kNoCutBandHi - kNoCutBandLo), 0.0, 1.0) : 1.0;
			return static_cast<float>(t * t * (3.0 - 2.0 * t));
		};
		// (53q) B1 / B2: (1 - strength) x 255 in bits 24 - 31 and, with it, the SSPLS share in bits 16 - 23 (full strength: 0, as 53p).
		const std::uint32_t keepByte = static_cast<std::uint32_t>(std::lround(std::clamp(std::isfinite(a_config.ssplsFraction) ? a_config.ssplsFraction : 0.0f, 0.0f, 1.0f) * 255.0f));
		const auto strengthBits = [keepByte](float a_strength) -> std::uint32_t {
			const float s = std::isfinite(a_strength) ? std::clamp(a_strength, 0.0f, 1.0f) : 1.0f;
			const std::uint32_t weak = static_cast<std::uint32_t>(std::lround((1.0f - s) * 255.0f));
			return weak == 0u ? 0u : ((weak << kSourceStrengthShift) | (keepByte << kSourceKeepShift));
		};
		// (46x) A room box (world) as the trace reads it: camera-relative half floats rounded outward, 48 units more on each side, in spot[0..2].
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
		// (53s) Fade Without Flashes: the strength sent to the trace (ramp x band) changes by at most one fade step a frame (a band step from a
		// regroup, a carrier crossing the band: no jump), except upward to a_floor (N3 below). Always kept (slot.sent), limited only with noFlash.
		const auto SentStrength = [&](Slot& a_slot, float a_target, bool a_limit, float a_floor) -> float {
			float v = std::isfinite(a_target) ? std::clamp(a_target, 0.0f, 1.0f) : 1.0f;
			if (noFlash && a_limit && std::isfinite(a_slot.sent))
				v = std::clamp(v, a_slot.sent - fadeStep, std::max(a_slot.sent + fadeStep, a_floor));
			a_slot.sent = v;
			return v;
		};
		// (53s) Fade Without Flashes (N3): Light Limit Fix fades a light in (Lights Fade In and Out, kPresenceSeconds) faster than the 0.5 s shadow
		// ramp, so occluded surfaces got up to ~30 % of its light unshadowed. The unshadowed light a light gives occluded surfaces (its presence
		// share x (1 - its shown strength)) must not grow while its share rises: floor = 1 - share' x (1 - shown') / share (' = last frame;
		// share = this frame's step of Light Limit Fix's fade). A light new to the lists (share' 0) casts its full shadow at once (light and shadow
		// appear together); a light long present (share 1) keeps the gradual first-trace darkening (floor = what it showed).
		static thread_local std::vector<float> groupFloor;
		groupFloor.assign(groups.size(), 0.0f);
		if (noFlash) {
			const float alpha = static_cast<float>(1.0 - std::exp(-selectDt / static_cast<double>(LightLimitFix::kPresenceSeconds)));
			for (std::uint32_t i = 0; i < candidates.size(); ++i) {
				const auto& c = candidates[i];
				const std::uint32_t g = memberGroup[i];
				if (g == UINT32_MAX || c.spot || groups[g].slot == UINT32_MAX)
					continue;
				const float sPrev = LightLimitFix::PresenceShare(c.light);  // < 0: Lights Fade In and Out off (nothing to follow)
				if (!(sPrev >= 0.0f) || !(sPrev < 0.999f))
					continue;
				const float sNow = sPrev + (1.0f - sPrev) * alpha;
				const auto* h = static_cast<const History*>(c.hist);
				const float shownPrev = (h && h->shownClock >= 0.0 && clock_ - h->shownClock <= selectDt * 1.5 + 1e-6) ? h->shown : 0.0f;
				const float f = std::clamp(1.0f - sPrev * (1.0f - shownPrev) / std::max(sNow, 1e-3f), 0.0f, 1.0f);
				if (std::isfinite(f))
					groupFloor[g] = std::max(groupFloor[g], f);
			}
		}
		for (const std::uint32_t g : order) {
			const auto& group = groups[g];
			if (group.slot == UINT32_MAX || !group.strongest)
				continue;
			auto& slot = slots_[group.slot];
			slot.live = true;
			std::copy_n(group.pos, 3, slot.pos);
			slot.kind = group.kind;
			// (53q) B1: the strength ramp. Spots never fade (their fallback is the engine's spot shadow map); a group holding an engine
			// shadow-map light never fades out and starts at full strength in a new slot (as 53p), but keeps a ramp already under way (the
			// hearth that gets its engine shadow slot while its source fades in: no jump).
			slot.fading = false;
			slot.groupId = group.id;
			slot.noFade = group.native || group.spot;
			// (53s) Fade Without Flashes (N6): an engine shadow-map light in a NEW slot starts from what its lights showed (0 if they had no traced
			// shadow: the Keep Lit light that gains its engine slot fades its traced shadow in) instead of at full strength at once.
			const bool freshSlot = slot.fresh;
			slot.strength = (!fade || group.spot || (group.native && slot.strength <= 0.0f && !(noFlash && freshSlot))) ? 1.0f : std::min(slot.strength + fadeStep, 1.0f);
			if (!std::isfinite(slot.strength))
				slot.strength = 1.0f;
			if (!group.spot && groupFloor[g] > slot.strength)
				slot.strength = groupFloor[g];  // (53s) N3
			// (53q) B1 glide: the traced position. A new slot starts where its inherited shadow came from (else at its centre); a kept slot
			// follows its members' own motion at once and closes the rest of the way to its centre at most kGlideDegPerSecond (seen from the
			// camera): a regroup moves its shadow slowly instead of at once. moved: the share a carrier heading here follows too.
			slot.carrier = false;
			slot.fadeOut = false;
			for (int k = 0; k < 3; ++k)
				slot.moved[k] = slot.fresh ? 0.0 : groupMotion[g][k];
			if (!Glides(group)) {
				std::copy_n(group.pos, 3, slot.shown);
			} else {
				if (slot.fresh) {
					std::copy_n(slot.inherit ? slot.glideFrom : group.pos, 3, slot.shown);
				} else {
					for (int k = 0; k < 3; ++k)
						slot.shown[k] += slot.moved[k];
				}
				Toward(slot.shown, group.pos, kGlideDegPerSecond * selectDt);
			}
			slot.fresh = false;
			const auto& s = *group.strongest;
			auto& out = o_sources[group.slot];
			out.posRadius[0] = static_cast<float>(slot.shown[0] - a_camera[0]);
			out.posRadius[1] = static_cast<float>(slot.shown[1] - a_camera[1]);
			out.posRadius[2] = static_cast<float>(slot.shown[2] - a_camera[2]);
			// (46t) The reach: the trace's per-pixel source test and its ranking range (the shading of the engine's lights is
			// their own; the trace only picks which sources to shadow-test at a pixel and returns a visibility mask).
			out.posRadius[3] = group.reach;
			out.atten[0] = 1.0f / std::max(group.reach, 1.0f);
			out.atten[1] = s.read.fadeZone;
			out.atten[2] = s.read.sizeBias;
			out.atten[3] = group.intensity;
			const bool isl = (s.read.flags & static_cast<std::uint32_t>(LightLimitFix::LightFlags::InverseSquare)) != 0;
			out.info[0] = (isl ? kSourceISL : 0u) | (group.native ? kSourceNative : 0u);
			float clearance = std::min(a_config.clearance, group.radius * 0.5f);
			if (group.kind != 0) {
				// (46d) The player's lights: the player's body is not tested (the torch, the arm, the torso); their own
				// fixture is part of the player (excluded) or does not exist (spells): a small clearance only.
				if (group.kind == 1 && group.owner == 0)  // (46q) with a carrier key the body blocks except near the light
					out.info[0] |= kSourceNoPlayer;
				clearance = std::min(a_config.ownClearance, group.radius * 0.5f);
				stats_.player += group.kind == 1 ? 1 : 0;
				stats_.effects += group.kind == 2 ? 1 : 0;
			}
			if (group.spot) {
				// (46c) Spot: its cone (the trace takes the larger half width: the engine's mask is 0 beyond it).
				out.info[0] |= kSourceSpot | (s.beam ? kSourceBeam : 0u);
				std::copy_n(s.read.dir, 3, out.spot);
				out.spot[3] = std::max(s.read.semiWidth, s.read.semiHeight);
				std::memcpy(&out.info[2], &s.read.falloff, sizeof(float));
				if (s.beam)
					slotBeams_[group.slot] = s.light;  // (46g)
				if (s.beam)
					clearance = 0.0f;  // the light is outside the interior: nothing of its own is in the way
				++stats_.spots;
				stats_.beams += s.beam ? 1 : 0;
			} else if (group.direct) {
				// (46x) A direct fill: aimed at its window spot (beam-like rays, no clearance: the spot is outside), or a larger soft light.
				if (group.aimed) {
					out.info[0] |= kSourceAim;
					for (int k = 0; k < 3; ++k)
						out.spot[k] = static_cast<float>(group.aim[k] - a_camera[k]);
					clearance = 0.0f;
					// (53r) Light Shafts: Soft (53p) deleted: the shaft's rays go to the aim with the window beams' cone (the 53q path with it off).
				} else {
					out.info[0] |= kSourceEmitter;
					out.spot[3] = std::clamp(a_config.directEmitter, 0.0f, 64.0f);
					emitterSlots_ |= 1ull << group.slot;
				}
			} else if (group.boxed) {
				// (46x) Ranked only inside its rooms' box (camera-relative, half floats rounded outward, 48 units more on each side).
				packRoomBox(group.boxLo, group.boxHi, out.spot);
				out.info[0] |= kSourceRoomBox;
			}
			// (50o) Remainder ray merge: a merged group wider than the Light Size casts from an emitter of its members' spread (spot[3]; a room
			// box keeps spot[0..2]); the denoiser gets that radius per slot (its penumbra width), as for a Soft fill. Fills: below.
			if (fixedMerge && group.count > 1 && !group.fill && !group.spot && !group.direct) {
				const float lightSize = std::isfinite(a_config.emitter) ? std::max(a_config.emitter, 0.0f) : 0.0f;
				if (std::isfinite(group.spread) && group.spread > lightSize) {
					const float radius = std::clamp(group.spread, 1.0f, 255.0f * kFillEmitterByteUnits);
					out.info[0] |= kSourceEmitter;
					out.spot[3] = radius;
					fillEmitter_[group.slot] = static_cast<std::uint8_t>(std::clamp(std::lround(radius / kFillEmitterByteUnits), 1l, 255l));
					++stats_.areaGroups;
					stats_.areaEmitterMax = std::max(stats_.areaEmitterMax, radius);
				}
			}
			// (50a) A Soft fill: its own emitter (spot[3]; a room box keeps spot[0..2]); the denoiser gets the radius per slot.
			if (group.fill && !group.spot && !group.direct) {
				const float radius = std::clamp(std::isfinite(group.fillEmitter) ? group.fillEmitter : a_config.snapDistance, 1.0f, 255.0f * kFillEmitterByteUnits);
				out.info[0] |= kSourceEmitter | kSourceFill | (group.window ? kSourceWindowFill : 0u);
				out.spot[3] = radius;
				fillEmitter_[group.slot] = static_cast<std::uint8_t>(std::clamp(std::lround(radius / kFillEmitterByteUnits), 1l, 255l));
				if (group.window) {
					++stats_.windowFillSources;
					stats_.windowEmitterMax = std::max(stats_.windowEmitterMax, radius);
				} else {
					stats_.fillEmitterMax = std::max(stats_.fillEmitterMax, radius);
				}
			}
			std::memcpy(&clearanceBits, &clearance, sizeof(clearanceBits));
			out.info[1] = clearanceBits;
			out.info[3] = group.owner & 0xFFFFFFu;  // (46e) TracePointLightsCS: instances of this character are not tested
			// (53q) B1 / B2: the strength (fade ramp x distance band) and the SSPLS share in info[0]'s high bytes (0 = full = 53p).
			// (53s) Fade Without Flashes: the band at the traced (gliding) position, the sent value rate-limited.
			{
				const float band = slot.noFade ? 1.0f : distanceBand(noFlash ? slot.shown : group.pos);
				out.info[0] |= strengthBits(SentStrength(slot, slot.strength * band, !freshSlot && !group.spot, groupFloor[g] * band));
			}
			slot.frozen = out;
			std::copy_n(a_camera, 3, slot.frozenCamera);
			slot.frozenBoxed = (out.info[0] & kSourceRoomBox) != 0u;
			std::copy_n(group.boxLo, 3, slot.frozenBoxLo);
			std::copy_n(group.boxHi, 3, slot.frozenBoxHi);
			slot.frozenFill = fillEmitter_[group.slot];
			slot.frozenEmitter = ((emitterSlots_ >> group.slot) & 1ull) != 0;
			stats_.carried += group.owner ? 1 : 0;
			scan = std::max(scan, group.slot + 1);
			++stats_.sources;
		}
		// (53q) B1 Retag Without a Jump (above): the source each light reads; carriers move and write their record (as a fading slot's, at
		// its own position and strength); a carrier nobody reads any more fades out.
		static thread_local std::vector<std::uint32_t> readSlot;
		readSlot.assign(candidates.size(), UINT32_MAX);
		static thread_local std::vector<std::uint32_t> giveJoin;  // (53u) a Give to Nearby Fires light's join carrier this frame (UINT32_MAX none)
		giveJoin.assign(candidates.size(), UINT32_MAX);
		static constexpr std::uint32_t kGiveWait = UINT32_MAX - 2;  // (53u) no free slot for its join carrier yet: no tag
		// (53s) Fade Without Flashes: lights the rules left out this frame that keep a fading carrier (light, slot, their last tag's flags).
		struct ExtraRead
		{
			const RE::BSLight* light;
			std::uint32_t slot;
			std::uint32_t tag;
		};
		static thread_local std::vector<ExtraRead> extraReads;
		extraReads.clear();
		static thread_local std::vector<const RE::BSLight*> present;  // this frame's lights, sorted (the kept tags' identity rule)
		present.clear();
		for (std::uint32_t i = 0; i < candidates.size(); ++i)
			if (memberGroup[i] != UINT32_MAX)
				readSlot[i] = groups[memberGroup[i]].slot;
		if (fade) {
			for (auto& slot : slots_) {
				slot.holders = 0;
				if (slot.carrier)
					slot.carrierTarget = UINT32_MAX;
			}
			struct NewCarrier
			{
				std::uint32_t from, to, slot;
			};
			// (53u) Lights Joining a Group Fade In (with Fade Without Flashes: its carriers need the 53s copy).
			const bool joinFade = joinFadeOn;
			static constexpr std::uint32_t kJoinFrom = UINT32_MAX - 1;  // a join carrier's "from" (no old source)
			static thread_local std::vector<NewCarrier> newCarriers;
			newCarriers.clear();
			// (53s) Fade Without Flashes: a free slot for a carrier (as below), and a carrier copied from slot a_from (its last record, wherever it was
			// written: a group's this frame, a fading slot's or a carrier's last frame) starting where a_hist's shadow came from.
			const auto FreeSlot = [&]() -> std::uint32_t {
				std::uint32_t fallback = UINT32_MAX;
				for (std::uint32_t s = 0; s < kMaxSources; ++s) {
					if (taken[s] || slots_[s].live)
						continue;
					if (a_frame - slots_[s].freedFrame >= 2u || slots_[s].freedFrame == 0)
						return s;
					if (fallback == UINT32_MAX)
						fallback = s;
				}
				return fallback;
			};
			const auto CopyCarrier = [&](std::uint32_t a_slot, std::uint32_t a_from, const History* a_hist, bool a_fadeOut) {
				taken[a_slot] = true;
				auto& n = slots_[a_slot];
				const auto& from = slots_[a_from];
				n.live = true;
				n.carrier = true;
				n.fadeOut = a_fadeOut;
				n.fading = false;
				n.noFade = false;
				n.fresh = false;
				n.inherit = false;
				n.kind = 0;
				n.groupId = 0;
				n.strength = from.strength;
				n.sent = from.sent;
				n.tags.clear();
				std::copy_n(a_hist->shownPos, 3, n.shown);
				std::copy_n(a_hist->shownPos, 3, n.pos);
				n.frozen = from.frozen;
				std::copy_n(from.frozenCamera, 3, n.frozenCamera);
				n.frozenBoxed = from.frozenBoxed;
				std::copy_n(from.frozenBoxLo, 3, n.frozenBoxLo);
				std::copy_n(from.frozenBoxHi, 3, n.frozenBoxHi);
				n.frozenFill = from.frozenFill;
				n.frozenEmitter = from.frozenEmitter;
			};
			// (53s) The source a light keeps when nothing else would show its shadow this frame (its group under the cap, or the rules left it out,
			// while the source it read stays with other lights: no kept tag would reach it): a carrier copied from that source that only fades
			// out where it is, shared by the lights that read the same source; no free slot: that source itself (no drop) until one is free.
			const auto FadeOutRead = [&](const History* a_hist, std::uint32_t a_prev) -> std::uint32_t {
				std::uint32_t read = a_prev;
				if (!slots_[a_prev].fadeOut) {
					std::uint32_t cs = UINT32_MAX;
					for (const auto& n : newCarriers) {
						if (n.from == a_prev && n.to == UINT32_MAX) {
							cs = n.slot;
							break;
						}
					}
					if (cs == UINT32_MAX && (cs = FreeSlot()) != UINT32_MAX) {
						CopyCarrier(cs, a_prev, a_hist, true);
						newCarriers.push_back({ a_prev, UINT32_MAX, cs });
					}
					if (cs != UINT32_MAX)
						read = cs;
					else
						++stats_.retagDelayed;
				}
				++stats_.fadeOutHeld;
				++slots_[read].holders;
				return read;
			};
			for (std::uint32_t i = 0; i < candidates.size(); ++i) {
				// (53u) Lights Joining a Group Fade In, for a Give to Nearby Fires light: one that had no tag last frame and appears on member slots that
				// show more than it showed fades in on a join carrier of its own (from its strongest member's slot, ramping at the B1 rate) until the
				// carrier shows what its tag will (the members' weights x their strengths); meanwhile its tag reads the carrier. (Give lights are never
				// held otherwise: HoldEligible and the 53s fade-out hold leave them out.)
				if (joinFade && (candidates[i].give[0] != UINT32_MAX || candidates[i].give[1] != UINT32_MAX) && candidates[i].hist) {
					auto* gh = static_cast<History*>(candidates[i].hist);
					const auto& gc = candidates[i];
					std::uint32_t ms[3] = { (!gc.giveOnly && memberGroup[i] != UINT32_MAX) ? groups[memberGroup[i]].slot : UINT32_MAX, UINT32_MAX, UINT32_MAX };
					for (int k = 0; k < 2; ++k)
						if (gc.give[k] != UINT32_MAX && memberGroup[gc.give[k]] != UINT32_MAX)
							ms[1 + k] = groups[memberGroup[gc.give[k]]].slot;
					const float mw[3] = { gc.giveOnly ? 0.0f : gc.discW, gc.giveW[0], gc.giveW[1] };
					float wSum = 0.0f, shownT = 0.0f, sBest = -1.0f;
					std::uint32_t best = UINT32_MAX;
					for (int q = 0; q < 3; ++q) {
						if (ms[q] >= kMaxSources || !(mw[q] > 0.0f))
							continue;
						wSum += mw[q];
						shownT += mw[q] * slots_[ms[q]].sent;
						if (slots_[ms[q]].sent > sBest) {
							sBest = slots_[ms[q]].sent;
							best = ms[q];
						}
					}
					if (wSum > 1e-6f)
						shownT /= wSum;
					const std::uint32_t js = gh->giveJoinSlot;
					if (js < kMaxSources && slots_[js].live && slots_[js].carrier && slots_[js].gen == gh->giveJoinGen && best != UINT32_MAX) {
						if (slots_[js].sent < shownT - fadeStep) {
							++slots_[js].holders;
							if (slots_[js].carrierTarget == UINT32_MAX)
								slots_[js].carrierTarget = best;
							giveJoin[i] = js;
							++stats_.joinFading;
						} else {
							gh->giveJoinSlot = UINT32_MAX;
						}
					} else {
						gh->giveJoinSlot = UINT32_MAX;
						const float presence = LightLimitFix::PresenceShare(gc.light);
						const bool inLists = presence >= 0.0f ? presence >= 0.999f : (gh->prevSeen != 0 && gh->prevSeen + 1u == a_frame);
						const float showed = Remembered(gh);
						if (best != UINT32_MAX && gh->readFrame + 1u != a_frame && inLists && shownT > showed + fadeStep) {
							const std::uint32_t cs = FreeSlot();
							if (cs != UINT32_MAX) {
								CopyCarrier(cs, best, gh, false);
								auto& n = slots_[cs];
								std::copy_n(slots_[best].shown, 3, n.shown);
								std::copy_n(slots_[best].shown, 3, n.pos);
								n.strength = std::clamp(showed, 0.0f, 1.0f);
								n.sent = std::min(n.strength, slots_[best].sent);
								++n.holders;
								n.carrierTarget = best;
								newCarriers.push_back({ kJoinFrom, best, cs });
								gh->giveJoinSlot = cs;
								gh->giveJoinGen = n.gen;
								giveJoin[i] = cs;
								++stats_.joinFading;
							} else {
								giveJoin[i] = kGiveWait;
								++stats_.retagDelayed;
							}
						}
					}
					continue;
				}
				const bool inCapHold = HoldEligible(i);
				// (53s) Its group under the cap (split off on approach with a new identity, or capped out while its source stays with others).
				const bool outHold = !inCapHold && noFlash && memberGroup[i] != UINT32_MAX && !inCap[memberGroup[i]] && candidates[i].hist &&
				                     static_cast<const History*>(candidates[i].hist)->fadeEligible && candidates[i].give[0] == UINT32_MAX && candidates[i].give[1] == UINT32_MAX;
				if (!inCapHold && !outHold)
					continue;
				const auto* h = static_cast<const History*>(candidates[i].hist);
				const std::uint32_t prev = PrevRead(h);
				const std::uint32_t target = inCapHold ? groups[memberGroup[i]].slot : UINT32_MAX;
				// (53u) Lights Joining a Group Fade In: a light that read nothing last frame and joins a group whose slot shows more than it showed
				// fades in from there on a join carrier (from the group's position, ramping at the B1 rate; shared by the lights joining the same slot);
				// next frame it holds that carrier like any old source until the group's slot matches it. Not for a light Light Limit Fix is still
				// fading in, or one not in the lists last frame: its shadow appears with its light (N3). No free slot: no shadow yet (as before it joined).
				if (joinFade && inCapHold && prev == UINT32_MAX && target != UINT32_MAX) {
					const float showed = Remembered(h);
					const float presence = LightLimitFix::PresenceShare(candidates[i].light);
					const bool inLists = presence >= 0.0f ? presence >= 0.999f : (h->prevSeen != 0 && h->prevSeen + 1u == a_frame);
					if (inLists && slots_[target].sent > showed + fadeStep) {
						std::uint32_t cs = UINT32_MAX;
						for (const auto& n : newCarriers) {
							if (n.from == kJoinFrom && n.to == target) {
								cs = n.slot;
								break;
							}
						}
						if (cs == UINT32_MAX && (cs = FreeSlot()) != UINT32_MAX) {
							CopyCarrier(cs, target, h, false);
							auto& n = slots_[cs];
							std::copy_n(slots_[target].shown, 3, n.shown);  // where the group's shadow is
							std::copy_n(slots_[target].shown, 3, n.pos);
							n.strength = std::clamp(showed, 0.0f, 1.0f);
							n.sent = std::min(n.strength, slots_[target].sent);
							newCarriers.push_back({ kJoinFrom, target, cs });
						}
						if (cs != UINT32_MAX) {
							auto& rs = slots_[cs];
							++rs.holders;
							if (rs.carrierTarget == UINT32_MAX)
								rs.carrierTarget = target;
							++stats_.joinFading;
						} else {
							++stats_.retagDelayed;
						}
						readSlot[i] = cs;  // UINT32_MAX: no tag this frame (it showed ~nothing before either)
						continue;
					}
				}
				if (prev == UINT32_MAX || prev == target)
					continue;
				if (outHold) {
					if (!slots_[prev].fading)  // a fading source lends it its kept tag below
						readSlot[i] = FadeOutRead(h, prev);
					continue;
				}
				if (noFlash && slots_[prev].fadeOut)
					slots_[prev].fadeOut = false;  // (53s) back within the cap: the carrier holds (and moves to its group's slot when it has one)
				// (53s) Fade Without Flashes: "at least as strong" by what the trace gets (ramp x band; the source it read: last frame's value), within
				// one fade step (53r compared the ramps only: a band difference showed as a jump).
				// (53u) Lights Joining a Group Fade In: and no stronger either (a weaker old source ramps up on its carrier first).
				if (target != UINT32_MAX && Close(h->shownPos, slots_[target].shown) &&
					(noFlash ? slots_[target].sent >= slots_[prev].sent - fadeStep : slots_[target].strength >= slots_[prev].strength - 1e-3f) &&
					(!joinFade || slots_[prev].sent >= slots_[target].sent - fadeStep))
					continue;  // its new source is where its shadow was: over at once (no visible change)
				if (joinFade && target != UINT32_MAX && slots_[prev].carrier && slots_[prev].sent < slots_[target].sent - fadeStep)
					++stats_.joinFading;
				++stats_.retagHeld;
				std::uint32_t read = prev;
				if (target != UINT32_MAX && !slots_[prev].carrier) {
					// Its old group's source stays with that group: a carrier of its own, shared with others from the same source to the same one.
					std::uint32_t cs = UINT32_MAX;
					for (const auto& n : newCarriers) {
						if (n.from == prev && n.to == target) {
							cs = n.slot;
							break;
						}
					}
					if (cs == UINT32_MAX && noFlash && (cs = FreeSlot()) != UINT32_MAX) {
						CopyCarrier(cs, prev, h, false);  // (53s) prev may be a fading slot: its own last record
						newCarriers.push_back({ prev, target, cs });
					} else if (cs == UINT32_MAX && !noFlash) {
						std::uint32_t fallback = UINT32_MAX;
						for (std::uint32_t s = 0; s < kMaxSources; ++s) {
							if (taken[s] || slots_[s].live)
								continue;
							if (a_frame - slots_[s].freedFrame >= 2u || slots_[s].freedFrame == 0) {
								cs = s;
								break;
							}
							if (fallback == UINT32_MAX)
								fallback = s;
						}
						if (cs == UINT32_MAX)
							cs = fallback;
						if (cs != UINT32_MAX) {
							taken[cs] = true;
							auto& n = slots_[cs];
							const auto& from = slots_[prev];
							n.live = true;
							n.carrier = true;
							n.fading = false;
							n.noFade = false;
							n.fresh = false;
							n.inherit = false;
							n.kind = 0;
							n.groupId = 0;
							n.strength = from.strength;
							n.tags.clear();
							std::copy_n(h->shownPos, 3, n.shown);  // where its shadow came from last frame
							std::copy_n(h->shownPos, 3, n.pos);
							n.frozen = o_sources[prev];  // the old source's record (this frame's), at the carrier's own position below
							std::copy_n(a_camera, 3, n.frozenCamera);
							n.frozenBoxed = from.frozenBoxed;
							std::copy_n(from.frozenBoxLo, 3, n.frozenBoxLo);
							std::copy_n(from.frozenBoxHi, 3, n.frozenBoxHi);
							n.frozenFill = fillEmitter_[prev];
							n.frozenEmitter = ((emitterSlots_ >> prev) & 1ull) != 0;
							newCarriers.push_back({ prev, target, cs });
						}
					}
					if (cs != UINT32_MAX)
						read = cs;
					else
						++stats_.retagDelayed;  // no free slot: it stays on its old group's source (which keeps moving smoothly)
				}
				auto& rs = slots_[read];
				++rs.holders;
				if (rs.carrier && rs.carrierTarget == UINT32_MAX)
					rs.carrierTarget = target;  // UINT32_MAX while its group waits for a slot: the carrier stays where it is
				readSlot[i] = read;
			}
			// (53s) Fade Without Flashes: a light the rules left out this frame (past the distance limit, its fade at 0 at once, gone from the lists
			// while Light Limit Fix fades its copy out) that read a source still showing other lights' shadow keeps it, fading out.
			extraReads.clear();
			if (noFlash) {
				present.assign(lights.begin(), lights.end());
				std::sort(present.begin(), present.end());
				for (const auto& [light, h] : history_) {
					if (h.candFrame == a_frame || !h.fadeEligible || h.readFrame + 1u != a_frame)
						continue;
					if (h.seen != a_frame && std::binary_search(present.begin(), present.end(), light))
						continue;  // in the lists but not looked at: its identity is not confirmed (as the kept tags)
					const std::uint32_t prev = PrevRead(&h);
					if (prev != UINT32_MAX && !slots_[prev].fading)
						extraReads.push_back({ light, FadeOutRead(&h, prev), h.lastTag });
				}
			}
			for (std::uint32_t s = 0; s < kMaxSources; ++s) {
				auto& slot = slots_[s];
				if (!slot.live || !slot.carrier)
					continue;
				if (slot.holders == 0) {
					// Nobody reads it any more: it fades out from here (its kept tags lent as any fading slot's).
					slot.carrier = false;
					slot.fadeOut = false;
					slot.fading = true;
					slot.strength -= fadeStep;
					if (!(slot.strength > 0.0f)) {
						slot.live = false;
						slot.fading = false;
						slot.strength = 1.0f;
						slot.tags.clear();
						slot.freedFrame = a_frame;
						slot.gen = nextSlotGen_++;  // (53u)
					}
					continue;
				}
				const double before[3] = { slot.shown[0], slot.shown[1], slot.shown[2] };
				if (slot.carrierTarget < kMaxSources) {
					const auto& to = slots_[slot.carrierTarget];
					for (int k = 0; k < 3; ++k)
						slot.shown[k] += to.moved[k];
					Toward(slot.shown, to.shown, kCarrierDegPerSecond * selectDt);
				}
				std::copy_n(slot.shown, 3, slot.pos);
				if (slot.fadeOut) {
					// (53s) Fade Without Flashes: it fades out where it is; at 0 it is free and its lights have no source (they showed ~0).
					slot.strength -= fadeStep;
					if (!(slot.strength > 0.0f)) {
						slot.live = false;
						slot.carrier = false;
						slot.fadeOut = false;
						slot.strength = 1.0f;
						slot.tags.clear();
						slot.freedFrame = a_frame;
						slot.gen = nextSlotGen_++;  // (53u)
						for (auto& r : readSlot)
							if (r == s)
								r = UINT32_MAX;
						for (auto& e : extraReads)
							if (e.slot == s)
								e.slot = UINT32_MAX;
						continue;
					}
				} else {
					slot.strength = std::isfinite(slot.strength) ? std::min(slot.strength + fadeStep, 1.0f) : 1.0f;
				}
				auto& out = o_sources[s];
				out = slot.frozen;
				for (int k = 0; k < 3; ++k)
					out.posRadius[k] = static_cast<float>(slot.shown[k] - a_camera[k]);
				if (out.info[0] & kSourceAim) {
					for (int k = 0; k < 3; ++k)
						out.spot[k] = static_cast<float>(out.spot[k] + (slot.frozenCamera[k] - a_camera[k]));
				}
				std::copy_n(a_camera, 3, slot.frozenCamera);
				out.info[0] &= ~(kSourceRoomBox | 0xFFFF0000u);
				if (slot.frozenBoxed) {
					packRoomBox(slot.frozenBoxLo, slot.frozenBoxHi, out.spot);
					out.info[0] |= kSourceRoomBox;
				}
				out.info[0] |= strengthBits(SentStrength(slot, slot.strength * distanceBand(slot.shown), true, 0.0f));
				slot.frozen = out;
				fillEmitter_[s] = slot.frozenFill;
				if (slot.frozenEmitter)
					emitterSlots_ |= 1ull << s;
				motion_[s] = static_cast<std::uint8_t>(std::clamp(std::sqrt(DistSq(before, slot.shown)) / kMotionFullUnits * 255.0, 0.0, 255.0));
				scan = std::max(scan, s + 1);
				++stats_.carriers;
			}
		}
		// (53q) B1: slots fading out trace their last record (moved with the camera; the room box dropped: its packed bounds were
		// camera-relative), the strength ramping down, the denoiser's history kept.
		for (std::uint32_t s = 0; s < kMaxSources; ++s) {
			auto& slot = slots_[s];
			if (!slot.live || !slot.fading)
				continue;
			auto& out = o_sources[s];
			out = slot.frozen;
			const double shift[3] = { slot.frozenCamera[0] - a_camera[0], slot.frozenCamera[1] - a_camera[1], slot.frozenCamera[2] - a_camera[2] };
			for (int k = 0; k < 3; ++k)
				out.posRadius[k] = static_cast<float>(out.posRadius[k] + shift[k]);
			if (out.info[0] & kSourceAim) {
				for (int k = 0; k < 3; ++k)
					out.spot[k] = static_cast<float>(out.spot[k] + shift[k]);
			}
			std::copy_n(a_camera, 3, slot.frozenCamera);
			out.info[0] &= ~(kSourceRoomBox | 0xFFFF0000u);
			// (53q) Its rooms' box stays (repacked camera-relative as above): a fading shadow is ranked only inside its rooms, as before.
			if (slot.frozenBoxed) {
				packRoomBox(slot.frozenBoxLo, slot.frozenBoxHi, out.spot);
				out.info[0] |= kSourceRoomBox;
			}
			// (53s) Fade Without Flashes: the band at its traced position (= its record's), the sent value rate-limited.
			out.info[0] |= strengthBits(SentStrength(slot, slot.strength * distanceBand(noFlash ? slot.shown : slot.pos), true, 0.0f));
			slot.frozen = out;
			fillEmitter_[s] = slot.frozenFill;
			if (slot.frozenEmitter)
				emitterSlots_ |= 1ull << s;
			motion_[s] = 0;
			scan = std::max(scan, s + 1);
			++stats_.fading;
		}
		// (53p) Window Fill Shadow Strength as the tag's code (1 - code / 7; 0 = full strength = no code).
		const std::uint32_t windowCode = static_cast<std::uint32_t>(std::clamp(std::lround((1.0f - std::clamp(std::isfinite(a_config.windowFillStrength) ? a_config.windowFillStrength : 1.0f, 0.0f, 1.0f)) * 7.0f), 0l, 7l));
		// (53u) Give to Nearby Fires: Smooth Hand-overs. In: a_slot the members' slots this frame (disc, place 0, place 1; UINT32_MAX none), a_w their
		// target weights (the smoothed inverse-distance weights). Out: up to three slots with the effective weights for the tag (largest first).
		// The effective weights live on slots: last frame's weight on a slot stays there while the slot serves the same source (Slot::gen) and moves
		// toward this frame's targets only into slots that show at least what the slots giving it up show (a fading slot: what it will show next
		// frame), within what is left of one fade step of rise this frame: the shadow the light shows never drops through a hand-over (a fire whose
		// new slot is still fading in waits until it is shown) and never rises faster than a fade. A fading slot (or a carrier that only fades out)
		// hands its weight on before it is gone; weight on a slot gone at once goes to the slots showing the most. The first frame (or after a frame
		// with nothing shown): the targets at once, as 53t (Lights Joining a Group Fade In fades a newly shown light in on a join carrier).
		const auto GiveSmoothWeights = [&](std::uint32_t a_index, std::uint32_t (&a_slot)[3], float (&a_w)[3]) {
			const auto& c = candidates[a_index];
			auto* h = static_cast<History*>(c.hist);
			if (!h)
				return;
			for (int k = 0; k < 2; ++k)
				if (a_slot[1 + k] == UINT32_MAX && c.give[k] != UINT32_MAX && readSlot[c.give[k]] < kMaxSources)
					a_slot[1 + k] = readSlot[c.give[k]];  // a fire without a slot of its own: the source it shows (a carrier)
			const std::uint32_t discSlot = a_slot[0];
			// The weights live on slots (a member moving to another slot is a hand-over between the two): this frame's targets per slot, last
			// frame's effective weights per slot (a slot still serving the source it served: its number unchanged).
			struct Entry
			{
				std::uint32_t slot;
				float t, e, S;
			};
			Entry ent[6];
			int n = 0;
			const auto find = [&](std::uint32_t a_s) {
				for (int q = 0; q < n; ++q)
					if (ent[q].slot == a_s)
						return q;
				return -1;
			};
			for (int m = 0; m < 3; ++m) {
				if (a_slot[m] >= kMaxSources || !std::isfinite(a_w[m]) || !(a_w[m] > 0.0f))
					continue;
				int q = find(a_slot[m]);
				if (q < 0) {
					q = n++;
					ent[q] = { a_slot[m], 0.0f, 0.0f, slots_[a_slot[m]].sent };
				}
				ent[q].t += a_w[m];
			}
			const bool valid = h->giveEffFrame != 0 && a_frame - h->giveEffFrame <= 2u;
			float kept = 0.0f, lost = 0.0f;
			for (int r = 0; r < 3 && valid; ++r) {
				const std::uint32_t s = h->giveEffSlot[r];
				const float v = std::isfinite(h->giveEff[r]) ? std::max(h->giveEff[r], 0.0f) : 0.0f;
				if (s >= kMaxSources || !(v > 0.0f))
					continue;
				if (!slots_[s].live || slots_[s].gen != h->giveEffGen[r]) {
					lost += v;  // its slot is gone (or serves another source now)
					continue;
				}
				int q = find(s);
				if (q < 0) {
					q = n++;
					ent[q] = { s, 0.0f, 0.0f, slots_[s].sent };
				}
				ent[q].e += v;
				kept += v;
			}
			// A slot fading out (or a carrier that only fades out) takes no new weight and hands its weight to the others.
			float tSum = 0.0f;
			for (int q = 0; q < n; ++q) {
				const auto& s = slots_[ent[q].slot];
				if (s.fading || (s.carrier && s.fadeOut))
					ent[q].t = 0.0f;
				tSum += ent[q].t;
			}
			if (!(kept + lost > 1e-6f)) {
				for (int q = 0; q < n; ++q)
					ent[q].e = tSum > 1e-6f ? ent[q].t / tSum : 0.0f;  // nothing shown before: the targets at once (53t)
			} else {
				const float total = kept + lost;
				for (int q = 0; q < n; ++q)
					ent[q].t = tSum > 1e-6f ? ent[q].t * (total / tSum) : 0.0f;
				// Moves toward the targets, only into slots at least as strong as those giving weight up (a slot fading out: as strong as it will be
				// next frame; one GPU byte of slack), within what is left of one fade step of rise this frame (equal strengths: at once).
				float sRef = 0.0f, sLose = 2.0f, sGain = 0.0f, give = 0.0f, gain = 0.0f;
				for (int q = 0; q < n; ++q) {
					if (ent[q].e > ent[q].t) {
						const auto& s = slots_[ent[q].slot];
						const bool fadingOut = s.fading || (s.carrier && s.fadeOut);
						give += ent[q].e - ent[q].t;
						sRef = std::max(sRef, fadingOut ? ent[q].S - fadeStep : ent[q].S);
						sLose = std::min(sLose, ent[q].S);
					}
				}
				bool ready[6];
				for (int q = 0; q < n; ++q) {
					ready[q] = ent[q].t > ent[q].e && ent[q].S >= sRef - 0.5f / 255.0f;
					if (ready[q]) {
						gain += ent[q].t - ent[q].e;
						sGain = std::max(sGain, ent[q].S);
					}
				}
				// What the old weights show now (their slots' own fades) against what the tag showed last frame: the moves may add at most what is
				// left of one fade step of rise this frame (the shown shadow never rises faster than a fade, never drops through a move).
				float natural = 0.0f;
				for (int q = 0; q < n; ++q)
					natural += ent[q].e * ent[q].S;
				const float shownPrev = std::isfinite(h->giveShown) ? h->giveShown : natural;
				const float budget = std::max(0.7f * fadeStep - (natural - shownPrev), 0.0f);  // (0.3 of a step for the tag code's 1/16 rounding)
				const float cap = budget / std::max(sGain - std::min(sLose, sGain), 1e-3f);
				const float moved = std::min({ give, gain, cap });
				if (moved > 0.0f) {
					for (int q = 0; q < n; ++q) {
						if (ent[q].e > ent[q].t)
							ent[q].e -= (ent[q].e - ent[q].t) * (moved / give);
						else if (ready[q])
							ent[q].e += (ent[q].t - ent[q].e) * (moved / gain);
					}
				}
				// Weight whose slot is gone: to the slots showing the most.
				if (lost > 0.0f) {
					float sMax = -1.0f;
					for (int q = 0; q < n; ++q)
						sMax = std::max(sMax, ent[q].S);
					float poolSum = 0.0f;
					for (int q = 0; q < n; ++q)
						if (ent[q].S >= sMax - fadeStep)
							poolSum += ent[q].t + 1e-3f;
					for (int q = 0; q < n; ++q)
						if (ent[q].S >= sMax - fadeStep && poolSum > 0.0f)
							ent[q].e += lost * (ent[q].t + 1e-3f) / poolSum;
				}
				float off = 0.0f;
				for (int q = 0; q < n; ++q)
					off += std::abs(ent[q].e - ent[q].t);
				stats_.giveHeld += off > 0.01f ? 1 : 0;
			}
			// The three largest (the tag holds two; a third keeps its weight in the record).
			std::sort(ent, ent + n, [](const Entry& a, const Entry& b) { return a.e > b.e || (a.e == b.e && a.slot < b.slot); });
			float sum = 0.0f;
			for (int q = 0; q < n && q < 3; ++q)
				sum += ent[q].e;
			for (int r = 0; r < 3; ++r) {
				const bool has = r < n && sum > 1e-6f && ent[r].e > 0.0f;
				a_slot[r] = has ? ent[r].slot : UINT32_MAX;
				a_w[r] = has ? ent[r].e / sum : 0.0f;
				h->giveEffSlot[r] = a_slot[r];
				h->giveEff[r] = a_w[r];
				h->giveEffGen[r] = has ? slots_[ent[r].slot].gen : 0u;
			}
			// What the tag will show (an occluded receiver): the two largest, the second's weight in the code's 1/16 steps (as the tag below).
			h->giveShown = a_slot[0] < kMaxSources ? slots_[a_slot[0]].sent : 0.0f;
			if (a_slot[0] < kMaxSources && a_slot[1] < kMaxSources && a_w[0] + a_w[1] > 1e-6f) {
				const float w2 = a_w[1] / (a_w[0] + a_w[1]);
				if (w2 >= kGiveMinWeight) {
					const float w2q = static_cast<float>(std::clamp(std::lround(w2 * 16.0f) - 1l, 0l, 7l) + 1) / 16.0f;
					h->giveShown = (1.0f - w2q) * slots_[a_slot[0]].sent + w2q * slots_[a_slot[1]].sent;
				}
			}
			h->giveEffDisc = 0.0f;  // the disc's effective weight (its fill group's slot): the give block keeps it grouped while it matters
			for (int r = 0; r < 3; ++r)
				if (discSlot < kMaxSources && a_slot[r] == discSlot)
					h->giveEffDisc += a_w[r];
			h->giveEffFrame = a_frame;
		};
		for (std::uint32_t i = 0; i < candidates.size(); ++i) {
			// (53p) Give to Nearby Fires: the light's members (its disc's fill group while it fades, its fires' groups) with their weights;
			// those without a slot leave, the rest are renormalised; the two largest go into the tag (ties: the lower slot), the second's weight
			// as the code. None with a slot: no tag (as a capped light). (53u) Smooth Hand-overs: the effective weights (GiveSmoothWeights).
			if (candidates[i].give[0] != UINT32_MAX || candidates[i].give[1] != UINT32_MAX) {
				const auto& c = candidates[i];
				std::uint32_t slot[3] = { UINT32_MAX, UINT32_MAX, UINT32_MAX };
				float w[3] = { c.giveOnly ? 0.0f : c.discW, c.giveW[0], c.giveW[1] };
				if (!c.giveOnly && memberGroup[i] != UINT32_MAX)
					slot[0] = groups[memberGroup[i]].slot;
				for (int k = 0; k < 2; ++k)
					if (c.give[k] != UINT32_MAX && memberGroup[c.give[k]] != UINT32_MAX)
						slot[1 + k] = groups[memberGroup[c.give[k]]].slot;
				if (a_config.giveSmooth)
					GiveSmoothWeights(i, slot, w);
				if (giveJoin[i] == kGiveWait)
					continue;  // (53u) waiting for a free slot for its join carrier: no tag yet (it showed nothing before either)
				float sum = 0.0f;
				for (int k = 0; k < 3; ++k) {
					if (slot[k] == UINT32_MAX)
						w[k] = 0.0f;
					sum += w[k];
				}
				if (!(sum > 1e-6f))
					continue;
				int a = -1, b = -1;
				for (int k = 0; k < 3; ++k) {
					if (w[k] <= 0.0f)
						continue;
					if (a < 0 || w[k] > w[a] || (w[k] == w[a] && slot[k] < slot[a])) {
						b = a;
						a = k;
					} else if (b < 0 || w[k] > w[b] || (w[k] == w[b] && slot[k] < slot[b])) {
						b = k;
					}
				}
				if (a < 0)
					continue;
				if (const auto it = history_.find(c.light); it != history_.end())
					it->second.tagged = true;
				std::uint32_t tag = ((slot[a] + 1) & kTagSourceMask) | tagFlags;
				if (b >= 0 && slot[b] != slot[a]) {
					const float w2 = w[b] / (w[a] + w[b]);
					if (w2 >= kGiveMinWeight) {
						const std::uint32_t code = static_cast<std::uint32_t>(std::clamp(std::lround(w2 * 16.0f) - 1l, 0l, 7l));
						tag |= (((slot[b] + 1) & kTagSourceMask) << kTagSecondShift) | EncodeTagCode(code);
					}
				}
				if (giveJoin[i] < kMaxSources)
					tag = ((giveJoin[i] + 1) & kTagSourceMask) | tagFlags;  // (53u) fading in on its join carrier
				tags_.emplace_back(c.light, tag);
				continue;
			}
			// Capped groups never got a slot. (53q) src: the source it reads (its group's, or the one it holds: Retag Without a Jump).
			const std::uint32_t g = memberGroup[i];
			const std::uint32_t src = readSlot[i];
			if (g == UINT32_MAX || src == UINT32_MAX)
				continue;
			if (const auto it = history_.find(candidates[i].light); it != history_.end()) {
				it->second.tagged = true;  // (46g) hysteresis next frame
			}
			const auto& c = candidates[i];
			// (46c) Spot lights are not tagged: Lighting reads their shadow mask channel, which Ray Tracing writes (with the cone).
			if (!c.spot) {
				const std::uint32_t tag = ((src + 1) & kTagSourceMask) | (c.native ? kTagNative : 0u) | tagFlags |
				                          (c.windowFill && windowCode ? EncodeTagCode(windowCode) : 0u);  // (53p)
				tags_.emplace_back(c.light, tag);
			} else if (a_config.maskSourceTags && a_config.interior && c.native && c.read.shadowIndex < 4) {
				// (50p) R3: its mask channel is written below (the same condition as its MaskEntry): Lighting learns its source.
				tags_.emplace_back(c.light, ((src + 1) & kTagSourceMask) << kTagMaskSourceShift);
			}
			// (46c) Interiors: every engine shadow light with a source gets its mask channel written.
			if (a_config.interior && c.native && c.read.shadowIndex < 4) {
				MaskEntry e;
				e.light = c.light;
				e.channel = c.read.shadowIndex;
				e.source = src + 1;
				e.spot = c.spot;
				for (int k = 0; k < 3; ++k) {
					e.pos[k] = static_cast<float>(c.pos[k] - a_camera[k]);
					e.world[k] = c.pos[k];
				}
				std::copy_n(c.read.dir, 3, e.dir);
				std::copy_n(c.read.right, 3, e.right);
				std::copy_n(c.read.up, 3, e.up);
				e.semiWidth = c.read.semiWidth;
				e.semiHeight = c.read.semiHeight;
				e.falloff = c.read.falloff;
				maskEntries_.push_back(e);
			}
		}
		// (53s) Fade Without Flashes: lights left out by the rules on their fading carrier (their last tag's flags, the carrier's slot).
		for (const auto& e : extraReads) {
			if (e.slot >= kMaxSources)
				continue;
			std::uint32_t tag = (e.tag & ~(kTagSourceMask | kTagMaskSourceMask | kTagNative)) | ((e.slot + 1) & kTagSourceMask);
			if ((tag >> kTagSecondShift) & kTagSourceMask)
				tag &= ~((kTagSourceMask << kTagSecondShift) | EncodeTagCode(7u));  // (53u) a giving light's second source and its weight: one source now
			tags_.emplace_back(e.light, tag);
		}
		std::sort(tags_.begin(), tags_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		// (53q) B1: each active slot keeps this frame's tags of its lights (by their own source); a slot fading out lends its kept tags to
		// those of its lights without a tag this frame (capped, out of range, gone), so their traced shadow fades instead of vanishing.
		for (std::uint32_t s = 0; s < kMaxSources; ++s)
			if (!slots_[s].fading)
				slots_[s].tags.clear();
		if (fade) {
			// Each kept tag carries its light's serial (History::serial).
			for (const auto& t : tags_) {
				const std::uint32_t src = t.second & kTagSourceMask;
				if (src == 0 || src > kMaxSources || !slots_[src - 1].live || slots_[src - 1].fading || slots_[src - 1].noFade)
					continue;
				const auto h = history_.find(t.first);
				if (h != history_.end() && h->second.serial != 0)
					slots_[src - 1].tags.push_back({ t.first, t.second, h->second.serial });
			}
			// (53q) A kept tag goes only to the light it was taken from, never to another light at the same address: its history must still
			// have that serial (a new NiLight or a light seen far from the old one's place starts a new serial), and the address is either a
			// light this frame looked at (its serial is current) or in none of this frame's lists (Light Limit Fix's copy of a gone light,
			// fading out: no other light holds the address this frame). A light in the lists that the rules did not look at gets none.
			present.assign(lights.begin(), lights.end());
			std::sort(present.begin(), present.end());
			const std::size_t own = tags_.size();
			for (std::uint32_t s = 0; s < kMaxSources; ++s) {
				if (!slots_[s].live || !slots_[s].fading)
					continue;
				for (const auto& t : slots_[s].tags) {
					const auto it = std::lower_bound(tags_.begin(), tags_.begin() + own, t.light, [](const auto& a_entry, const RE::BSLight* a_key) { return a_entry.first < a_key; });
					if (it != tags_.begin() + own && it->first == t.light)
						continue;  // tagged this frame (its new source wins)
					const auto h = history_.find(t.light);
					if (h == history_.end() || h->second.serial != t.serial)
						continue;  // another light now (or forgotten)
					if (h->second.seen != a_frame && std::binary_search(present.begin(), present.end(), t.light))
						continue;  // in the lists but not looked at: its identity is not confirmed
					tags_.emplace_back(t.light, t.tag);
				}
			}
			if (tags_.size() != own) {
				std::sort(tags_.begin(), tags_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
				if (noFlash) {
					// (53s) Fade Without Flashes: a light two fading slots lend to keeps the one it read last frame, else the stronger (no switch
					// between two fading shadows of different strength).
					const auto pref = [&](const std::pair<const RE::BSLight*, std::uint32_t>& a_tag) -> float {
						const std::uint32_t src = a_tag.second & kTagSourceMask;
						if (src == 0 || src > kMaxSources)
							return -1.0f;
						const auto h = history_.find(a_tag.first);
						const bool same = h != history_.end() && h->second.readSlot == src - 1 && h->second.readFrame + 1u == a_frame;
						return (same ? 2.0f : 0.0f) + slots_[src - 1].sent;
					};
					std::stable_sort(tags_.begin(), tags_.end(), [&](const auto& a, const auto& b) { return a.first < b.first || (a.first == b.first && pref(a) > pref(b)); });
				}
				// Two fading slots holding the same light: one tag (the first).
				tags_.erase(std::unique(tags_.begin(), tags_.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), tags_.end());
			}
			// What each tagged light shows this frame (its source's strength), for a new slot of its group next frame.
			for (const auto& t : tags_) {
				const std::uint32_t src = t.second & kTagSourceMask;
				if (src == 0 || src > kMaxSources || !slots_[src - 1].live)
					continue;
				if (const auto it = history_.find(t.first); it != history_.end()) {
					it->second.shown = slots_[src - 1].strength;
					it->second.shownFrame = a_frame;
					std::copy_n(slots_[src - 1].shown, 3, it->second.shownPos);  // (53q) where that shadow came from (a new slot glides from there)
					it->second.readSlot = src - 1;  // (53q) Retag Without a Jump: the source it read
					it->second.readGen = slots_[src - 1].gen;  // (53u)
					it->second.readFrame = a_frame;
					it->second.shownClock = clock_;  // (53s)
					it->second.lastTag = t.second;
				}
			}
			if (noFlash) {
				// (53s) Fade Without Flashes: a light looked at this frame without a source shows no traced shadow now: it remembers 0 (a new slot of
				// its group then never starts darker than what was on screen).
				for (auto& [light, h] : history_) {
					if (h.seen == a_frame && h.shownClock != clock_) {
						h.shown = 0.0f;
						h.shownClock = clock_;
					}
				}
			}
		}
		// (46s) Diagnostics: the sources whose range covers the player.
		if (a_config.reachPoint) {
			const double* p = a_config.reachPoint;
			for (const std::uint32_t g : order) {
				const auto& group = groups[g];
				if (group.slot == UINT32_MAX || !group.strongest)
					continue;
				const double d = std::sqrt(DistSq(group.pos, p));
				if (!(d <= group.reach))  // (46t) the reach (radius before)
					continue;
				const auto& s = *group.strongest;
				Reach e;
				e.slot = group.slot;
				e.kind = group.kind;
				e.category = static_cast<std::uint8_t>(s.category);
				e.native = group.native;
				e.spot = group.spot;
				e.steady = s.steady;
				e.distance = static_cast<float>(d);
				e.radius = group.reach;  // (46t)
				e.intensity = group.intensity;
				std::memcpy(e.label, s.traits.label, sizeof(e.label));
				e.label[sizeof(e.label) - 1] = '\0';
				for (std::uint32_t i = 0; i < candidates.size(); ++i) {
					if (memberGroup[i] != g)
						continue;
					++e.members;
					e.snapped += candidates[i].anchor != UINT32_MAX ? 1 : 0;
				}
				reach_.push_back(e);
			}
			std::sort(reach_.begin(), reach_.end(), [](const Reach& a, const Reach& b) { return a.distance < b.distance || (a.distance == b.distance && a.slot < b.slot); });
			if (reach_.size() > 8)
				reach_.resize(8);
		}
		// (53z) The Ray Probe: every slotted group's strongest light (the probe frame only).
		slotLabels_.clear();
		if (a_config.labelSlots) {
			for (const std::uint32_t g : order) {
				const auto& group = groups[g];
				if (group.slot == UINT32_MAX || !group.strongest)
					continue;
				const auto& s = *group.strongest;
				SlotLabel e;
				e.slot = group.slot;
				e.kind = group.kind;
				e.category = static_cast<std::uint8_t>(s.category);
				e.native = group.native;
				e.spot = group.spot;
				e.radius = group.reach;
				e.intensity = group.intensity;
				std::copy_n(group.pos, 3, e.pos);
				e.censusId = Util::LightCensus::StableIdOf(s.light);
				std::memcpy(e.label, s.traits.label, sizeof(e.label));
				e.label[sizeof(e.label) - 1] = '\0';
				for (std::uint32_t i = 0; i < candidates.size(); ++i)
					e.members += memberGroup[i] == g ? 1 : 0;
				slotLabels_.push_back(e);
			}
		}
		// (46g) Lights not seen for a while leave the history. (46s) By the last frame any rule looked at them.
		if (a_frame % 300u == 0u)
			std::erase_if(history_, [&](const auto& a_entry) { return !within(a_entry.second.seen, 600u, 10.0); });  // (50n) 10 s with Steady Light Selection
		if (a_config.forced) {
			for (const auto* light : *a_config.forced)
				if (std::none_of(maskEntries_.begin(), maskEntries_.end(), [&](const MaskEntry& a_entry) { return a_entry.light == light; }))
					++stats_.forcedMissing;
		}
		stats_.cpuMs = static_cast<float>(QpcToMs(Qpc() - start));
		return scan;
	}
}
