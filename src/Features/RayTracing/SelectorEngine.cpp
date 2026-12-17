// (S3.1a C6, specs\spec-s31.md section 4.2 option A; tools\screfrender\s31-definitions.md S31.3) The Selector's engine adapter: the SEH readers
// (moved unchanged from PointLights.cpp: the light, its rooms, a room's box, the spot cone), the engine source of Gather (the light registry,
// the census through PeekCached, Light Limit Fix), and SelectOnEngine: SetHolder, Gather, Select on the gathered inputs, Select's asks
// repeated with their side effects, the census trim.

#include "SelectorGather.h"

#include "Features/LightLimitFix.h"
#include "LightRec.h"
#include "PointLights.h"
#include "R6Producer.h"
#include "State.h"
#include "Utils/LightCensus.h"
#include "Utils/LightRegistry.h"

#include <algorithm>
#include <cmath>

namespace RayTracingPointLights
{
	static_assert(kLightFlagInverseSquare == static_cast<std::uint32_t>(LightLimitFix::LightFlags::InverseSquare), "SelectorInput.h: Light Limit Fix's flag");
	static_assert(kPresenceSeconds == LightLimitFix::kPresenceSeconds, "SelectorInput.h: Light Limit Fix's presence time constant");

	namespace
	{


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
			if (!niLight)
				return;
			if (niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden)) {
				o.hidden = true;  // (54k) recorded only; niLight and the position stay empty
				return;
			}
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

	namespace
	{
		bool ClassifyOld(RE::BSLight* a_light, float a_radius, std::uint32_t a_frame, std::uint32_t& a_budget, Util::LightCensus::Category& o_category,
			Util::LightCensus::Traits* o_traits)
		{
			return Util::LightCensus::ClassifyCached(a_light, a_radius, a_frame, a_budget, o_category, o_traits);
		}

		std::uint64_t CensusStableId(RE::BSLight* a_light) { return Util::LightCensus::StableIdOf(a_light); }

		double MsPerTick()
		{
			static const double toMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
			}();
			return toMs;
		}

		/// The engine source of Gather / SelectWith (SelectorGather.h).
		struct EngineSource
		{
			bool SceneReady()
			{
				auto* smState = globals::game::smState;
				return smState && smState->shadowSceneNode[0];
			}
			bool ListLights(std::vector<RE::BSLight*>& o_lights) { return Util::LightRegistry::Get().ConsumerLights("Ray Tracing", o_lights); }
			bool KeepSlotlessLit() { return LightLimitFix::KeepSlotlessLitActive(); }
			bool Mirror() { return Util::LightRegistry::Get().MirrorActive(); }
			std::uint32_t ClassifyBudget(std::uint32_t a_config) { return Util::LightRegistry::Get().ConsumerClassifyBudget(a_config); }
			const void* Player() { return RE::PlayerCharacter::GetSingleton(); }
			bool ReadLight(RE::BSLight* a_light, LightRead* o_read) { return RayTracingPointLights::ReadLight(a_light, o_read); }
			std::uint32_t SerialOf(const RE::BSLight* a_light) { return Util::LightRegistry::Get().SerialOf(a_light); }
			float PeekPresence(const RE::BSLight* a_light) { return Util::LightRegistry::Get().PeekPresenceShare(a_light); }
			bool PeekCensus(RE::BSLight* a_light, Util::LightCensus::ClassEntry* o_entry) { return Util::LightCensus::PeekCached(a_light, o_entry); }
			bool FindCensus(RE::BSLight* a_light, std::uint32_t a_frame, Util::LightCensus::ClassEntry* o_entry)
			{
				if (!Util::LightCensus::PeekCached(a_light, o_entry))
					return false;
				AskClassify(a_light, 0.0f, a_frame);  // marks it asked
				return true;
			}
			bool ReadRooms(RE::BSLight* a_light, RoomRead* o_read) { return RayTracingPointLights::ReadRooms(a_light, o_read); }
			bool ReadRoomBox(RE::NiNode* a_node, RoomBox* o_box) { return RayTracingPointLights::ReadRoomBox(a_node, o_box); }

			void SetHolder(Selector& a_selector)
			{
				Util::LightRegistry::Get().SetHolder(Util::LightRegistry::Holder::RayTracing, [&a_selector](const void* a_light) { return a_selector.HoldsHistory(a_light); });
			}
			void Hooks(FrameIn& io_in)
			{
				io_in.classify = io_in.classifyBudget > 0 ? &ClassifyOld : nullptr;  // old classify mode (Q11)
				io_in.qpc = &Qpc;
				io_in.msPerTick = MsPerTick();
				io_in.logSpot = &LogSpot;
				io_in.stableId = &CensusStableId;
			}
			// (S3.1b C11) The light-input recording (LightRec.h): nothing unless a capture records.
			void BeforeSelect(const Selector& a_selector, const Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4],
				std::uint32_t a_frame, FrameIn& io_in)
			{
				if (RayTracingLightRec::Active())
					RayTracingLightRec::BeforeSelect(a_selector, a_config, a_camera, a_viewProj, a_rect, a_frame, io_in);
			}
			void AfterSelect(const Selector& a_selector, std::uint32_t a_scan, const GpuSource* a_sources, const SelectorAsks& a_asks)
			{
				if (RayTracingLightRec::Active())
					RayTracingLightRec::AfterSelect(a_selector, a_scan, a_sources, a_asks);
			}
			void AskClassify(RE::BSLight* a_light, float a_radius, std::uint32_t a_frame)
			{
				std::uint32_t noBudget = 0;
				Util::LightCensus::Category category;
				Util::LightCensus::ClassifyCached(a_light, a_radius, a_frame, noBudget, category);
			}
			void AskHistory(const SelectorAsks::History& a_ask) { Util::LightRegistry::Get().HistoryReset(a_ask.light, a_ask.historyNiLight, a_ask.historySerial, a_ask.niLight); }
			void AskPresence(const RE::BSLight* a_light) { Util::LightRegistry::Get().PresenceShare(a_light); }
			void TrimCensus(std::uint32_t a_frame) { Util::LightCensus::TrimClassifierCache(a_frame, 600); }
		};
	}

	namespace
	{
		thread_local SelectorRun g_engineRun;  // (54g) the last SelectOnEngine's gathered inputs and asks (the Mirror Check's mismatch dump)
	}

	const SelectorRun& LastEngineRun() { return g_engineRun; }

	bool FreshReadLight(RE::BSLight* a_light, LightRead* o_read) { return ReadLight(a_light, o_read); }

	std::uint32_t SelectOnEngine(Selector& a_selector, const Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4],
		std::uint32_t a_frame, GpuSource* o_sources)
	{
		const std::int64_t start = Qpc();
		auto& run = g_engineRun;
		EngineSource source;
		const std::uint32_t scan = SelectWith(source, a_selector, a_config, a_camera, a_viewProj, a_rect, a_frame, o_sources, run);
		a_selector.SetCpuMs(static_cast<float>(QpcToMs(Qpc() - start)));  // the whole selection (Gather, Select, the repeated asks)
		return scan;
	}

	std::uint32_t Selector::Select(const Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4], std::uint32_t a_frame,
		GpuSource* o_sources)
	{
		return SelectOnEngine(*this, a_config, a_camera, a_viewProj, a_rect, a_frame, o_sources);
	}

	std::uint32_t SelectOnEngineR6(Selector& a_selector, RayTracingR6::Producer& a_producer, const Config& a_config, const double a_camera[3], const float a_rect[4],
		std::uint32_t a_frame, GpuSource* o_sources)
	{
		const std::int64_t start = Qpc();
		auto& run = g_engineRun;
		EngineSource source;
		// The registry never trims an identity a table entry holds (as SetHolder for the old Selector's history).
		Util::LightRegistry::Get().SetHolder(Util::LightRegistry::Holder::RayTracing, [&a_producer](const void* a_light) { return a_producer.Holds(a_light); });
		Gather(source, a_config.interior, a_frame, a_config.classifyBudget, run.in);
		source.Hooks(run.in);
		const std::uint32_t scan = a_producer.Select(a_selector, a_config, a_camera, a_rect, a_frame, o_sources, run.in, run.asks);
		for (const auto& a : run.asks.classify)
			source.AskClassify(a.light, a.radius, a_frame);
		if (run.in.listOk)
			source.TrimCensus(a_frame);
		a_selector.SetCpuMs(static_cast<float>(QpcToMs(Qpc() - start)));
		return scan;
	}
}
