// Batch 39, items 1-4: water reflection cubemap relief, depth prepass breakdown,
// temporal LOD dither, texture clarity. See Batch39Engine.h for what the engine does and why
// each switch is built the way it is.
#include "Utils/Batch39Engine.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read
#include "Utils/ViewHistory.h"  // (stage C)

#include <array>
#include <atomic>
#include <memory>
#include <vector>
#include <bit>
#include <format>
#include <imgui.h>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>

#include "Deferred.h"
#include "Features/RayTracing/CasterFilter.h"
#include "Features/DynamicCubemaps.h"
#include "Features/RayTracing.h"
#include "Features/TerrainBlending.h"
#include "Features/VolumetricShadows.h"
#include "Features/WaterEffects.h"
#include "Globals.h"
#include "Menu.h"
#include "State.h"
#include "Util.h"
#include "Utils/GpuPhaseTimeline.h"
#include "Utils/GpuTimers.h"
#include "Utils/OcclusionOwners.h"
#include "Utils/PerfOptions.h"
#include "Utils/ShadowCasterCull.h"
#include "Utils/UI.h"
#include "Utils/WaterReflections.h"

namespace Batch39Engine
{
	namespace
	{
		// ---------------------------------------------------------------------------------
		// Engine INI values overridden in memory, restored when the override is switched off.
		// ---------------------------------------------------------------------------------
		struct EngineBool
		{
			const char* name;
			RE::Setting* setting = nullptr;
			bool lookedUp = false;
			bool overridden = false;
			bool original = false;  ///< the value before our override (the user's ini / the engine default)

			RE::Setting* Get()
			{
				if (!lookedUp) {
					setting = RE::GetINISetting(name);
					lookedUp = true;
					if (!setting)
						logger::warn("[Engine] engine setting {} not found", name);
				}
				return setting;
			}

			/// Value the engine reads right now.
			bool Current()
			{
				auto* s = Get();
				return s ? s->data.b : false;
			}

			/// The user's own value (what is restored when our override is off).
			bool UserValue()
			{
				return overridden ? original : Current();
			}

			void Apply(bool a_override, bool a_value)
			{
				auto* s = Get();
				if (!s)
					return;
				if (a_override) {
					if (!overridden) {
						original = s->data.b;
						overridden = true;
					}
					s->data.b = a_value;
				} else if (overridden) {
					s->data.b = original;
					overridden = false;
				}
			}
		};

		EngineBool g_reflectLODTrees{ "bReflectLODTrees:Water" };
		EngineBool g_reflectLODObjects{ "bReflectLODObjects:Water" };
		EngineBool g_reflectLODLand{ "bReflectLODLand:Water" };
		EngineBool g_reflectSky{ "bReflectSky:Water" };
		EngineBool g_stippleFade{ "bEnableStippleFade:Display" };

		float ReadEngineFloat(const char* a_name, float a_fallback)
		{
			auto* s = RE::GetINISetting(a_name);
			return s ? s->data.f : a_fallback;
		}

		// ---------------------------------------------------------------------------------
		// Render pass / depth prepass tracking (always-on hooks).
		// ---------------------------------------------------------------------------------
		RE::BSRenderPass* g_currentPass = nullptr;
		bool g_inDepthPrepass = false;
		bool g_passHookInstalled = false;
		bool g_depthHookInstalled = false;
		bool g_samplerHookInstalled = false;

		// Shadow casters left out of the shadow map being drawn (ShadowCasterCull.h). The brackets (SetSunCascade, BeginLightShadow) choose the rule.
		ShadowCasterCull::Context g_cullRule{};
		bool g_testCasters = false;     // inside a bracket whose casters CullCaster tests or counts
		bool g_inLightShadow = false;   // that bracket is a light's
		// The light's own map, when the light also draws character maps (from another camera); its slice is assigned as the map is begun.
		const RE::BSShadowLight::ShadowmapDescriptor* g_ownMapOnly = nullptr;
		uint32_t g_smallCulled = 0, g_smallCulledLast = 0;
		LightCasterCounts g_lightCasters{}, g_lightCastersLast{};
		// The camera the light rule used this frame, for the comparison with the one the depth prepass draws with.
		ShadowCasterCull::Camera g_cullCamera{};
		uint32_t g_cullCameraFrame = UINT32_MAX;
		CullCameraCheck g_cullCameraCheck{};

		/// Whose part a geometry is. Each node's own reference (CommonLib's GetUserData() falls back to the parents and stops at the first one,
		/// so a reference held under an actor's 3D would hide the actor). o_billboard: a parent turns towards the camera of the moment.
		ShadowCasterCull::Owner OwnerOf(const RE::BSGeometry* a_geometry, bool* o_billboard = nullptr)
		{
			static const std::uintptr_t billboard = RE::VTABLE_NiBillboardNode[0].address();
			return ShadowCasterCull::FindOwner(static_cast<const RE::NiAVObject*>(a_geometry),
				[](const RE::NiAVObject* a_node) { return static_cast<const RE::NiAVObject*>(a_node->parent); },
				[o_billboard](const RE::NiAVObject* a_node) {
					if (o_billboard && *reinterpret_cast<const std::uintptr_t*>(a_node) == billboard)
						*o_billboard = true;
					const auto* ref = REL::RelocateMember<RE::TESObjectREFR*>(a_node, 0x0F8, 0x110);
					return !ref ? 0 : ref->Is(RE::FormType::ActorCharacter) ? 2 : 1;
				});
		}

		/// A character's part: skinned, or anything under an actor's 3D (weapons, shields, torches, hair, worn items).
		bool IsCharacterPart(const RE::BSGeometry* a_geometry)
		{
			return a_geometry->GetGeometryRuntimeData().skinInstance || OwnerOf(a_geometry) == ShadowCasterCull::Owner::kCharacter;
		}

		ShadowCasterCull::Vec3 ToVec3(const RE::NiPoint3& a_point) { return { a_point.x, a_point.y, a_point.z }; }

		/// Why a caster the geometry would leave out is drawn all the same (asked only for those).
		ShadowCasterCull::Keep KeepCaster(const RE::BSRenderPass* a_pass)
		{
			using namespace ShadowCasterCull;
			const auto* geometry = a_pass->geometry;
			if (geometry->GetGeometryRuntimeData().skinInstance)
				return Keep::kCharacter;
			bool billboard = false;
			if (g_cullRule.rule == Rule::kShadowVolume) {
				// Only plain triangle shapes whose vertices stay where the bound was made; wind-animated trees move theirs in the shader.
				using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
				const auto* property = a_pass->shaderProperty;
				if (geometry->GetType() != RE::BSGeometry::Type::kTriShape || !property ||
					property->flags.any(Flag::kSkinned, Flag::kTreeAnim, Flag::kBillboard, Flag::kLODLandscape, Flag::kLODObjects, Flag::kHDLODObjects))
					return Keep::kUncertain;
				if (g_ownMapOnly) {
					auto* shadowState = globals::game::shadowState;
					if (!shadowState)
						return Keep::kUncertain;
					GET_INSTANCE_MEMBER(depthStencilSlice, shadowState)
					if (static_cast<uint32_t>(depthStencilSlice) != g_ownMapOnly->shadowmapIndex)
						return Keep::kUncertain;
				}
			}
			const auto owner = OwnerOf(geometry, &billboard);
			if (owner != Owner::kOther)
				return Keep::kCharacter;  // an actor's, or no telling whose
			return billboard && g_cullRule.rule == Rule::kShadowVolume ? Keep::kUncertain : Keep::kNone;
		}

		/// True: this pass is left out of the shadow map being drawn. The one decision, for the sun's far cascades and for lights.
		bool CullCaster(const RE::BSRenderPass* a_pass)
		{
			using namespace ShadowCasterCull;
			auto verdict = Verdict::kDraw;
			if (a_pass && a_pass->geometry && g_cullRule.rule != Rule::kOff) {
				const auto& bound = a_pass->geometry->worldBound;
				verdict = Judge(g_cullRule, ToVec3(bound.center), bound.radius, [a_pass] { return KeepCaster(a_pass); });
			}
			const bool cull = verdict == Verdict::kCull;
			if (g_inLightShadow) {
				++(cull ? g_lightCasters.culled : g_lightCasters.drawn);
				g_lightCasters.keptCharacter += verdict == Verdict::kDrawCharacter;
			} else {
				g_smallCulled += cull;
			}
			return cull;
		}

		/// (left, right, top, bottom as tangents: how the engine keeps a perspective NiFrustum)
		ShadowCasterCull::Camera ToCullCamera(const RE::NiCamera& a_camera)
		{
			const auto& r = a_camera.world.rotate.entry;
			const auto& f = a_camera.GetRuntimeData2().viewFrustum;
			return { ToVec3(a_camera.world.translate), { r[0][0], r[1][0], r[2][0] }, { r[0][1], r[1][1], r[2][1] }, { r[0][2], r[1][2], r[2][2] }, f.fLeft,
				f.fRight, f.fTop, f.fBottom };
		}

		/// The shadow camera(s), reach and filter of a light about to draw its shadow maps. False: not usable, everything is drawn.
		bool ReadLight(RE::BSShadowLight& a_light, bool a_paraboloid, ShadowCasterCull::Light& o_light)
		{
			static RE::Setting* const poissonSetting = RE::GetINISetting("fPoissonRadiusScale:Display");
			const auto& descriptors = a_light.GetRuntimeData().shadowmapDescriptors;
			const uint32_t maps = a_light.shadowMapCount;
			if (!a_light.light || !poissonSetting || maps < 1 || maps > (a_paraboloid ? 2u : 1u) || descriptors.size() < maps || !descriptors[0].camera)
				return false;
			const RE::NiCamera& camera = *descriptors[0].camera;
			const auto& frustum = camera.GetRuntimeData2().viewFrustum;
			o_light.position = ToVec3(camera.world.translate);
			o_light.axis = ToVec3(camera.world.rotate.GetVectorX());
			o_light.paraboloid = a_paraboloid;
			o_light.bothHalves = maps == 2;
			if (maps == 2) {
				// The second half is drawn from the same place along the same axis (the vertex shader turns it round).
				if (!descriptors[1].camera || !(descriptors[1].camera->world.translate.GetDistance(camera.world.translate) < 0.01f) ||
					!(descriptors[1].camera->world.rotate.GetVectorX().GetDistance(camera.world.rotate.GetVectorX()) < 0.001f))
					return false;
			}
			// Inverse-square lights set their radius after the shadow maps are drawn, so it can grow by a frame's flicker: a quarter more.
			const auto& radius = a_light.light->GetLightRuntimeData().radius;
			o_light.reach = std::max({ radius.x, radius.y, radius.z, frustum.fFar }) * 1.25f;

			// The mask's filter (Utility.hlsl): a disc of fPoissonRadiusScale texels, plus 2 for the comparison's four texels and the rasteriser's
			// texel centres. In the omni variant it is instead a box of fPoissonRadiusScale x 2048 / size units round the receiver.
			int32_t port[4];  // left, right, top, bottom
			static_assert(sizeof(port) == sizeof(descriptors[0].port));
			std::memcpy(port, &descriptors[0].port, sizeof(port));
			const int32_t width = std::abs(port[1] - port[0]), height = std::abs(port[2] - port[3]);
			const float poisson = poissonSetting->data.f;
			if (width < 64 || height < 64 || !(poisson >= 0.0f && poisson <= 64.0f))
				return false;
			// Angle per texel: tangents for a spot light; 2 radians per unit of a paraboloid map, which is 2 units across.
			const float texel = a_paraboloid ? 4.0f / static_cast<float>(std::min(width, height)) :
			                                   std::max((frustum.fRight - frustum.fLeft) / static_cast<float>(width), (frustum.fTop - frustum.fBottom) / static_cast<float>(height));
			if (!a_paraboloid) {
				// The mask fades with (distance from the map's centre)^falloff and is 0 from the circle on that touches its sides (Utility.hlsl).
				const float falloff = REL::RelocateMember<float>(&a_light, 0x568, 0x5C8);  // BSShadowFrustumLight::falloff
				if (!ShadowCasterCull::Finite(falloff) || !(falloff > 0.0f))
					return false;
				o_light.coneTangent = std::max({ std::abs(frustum.fLeft), std::abs(frustum.fRight), std::abs(frustum.fTop), std::abs(frustum.fBottom) });
			}
			o_light.filterAngle = (poisson + 2.0f) * texel;
			o_light.filterOffset = a_paraboloid ? 1.7321f * poisson * 2048.0f / static_cast<float>(std::max(width, height)) : 0.0f;
			return true;
		}

		/// After the depth prepass: is the camera the light rule used this frame the one the prepass drew with?
		void CheckCullCamera()
		{
			if (!globals::state || g_cullCameraFrame != globals::state->frameCount)
				return;
			const auto depthCamera = UpscalingCamera::GetDepthCamera();
			if (!depthCamera.fromPrepass)
				return;
			g_cullCameraFrame = UINT32_MAX;  // once per frame
			const auto& v = depthCamera.frameBuffer->GetCameraView(0);
			const auto& p = depthCamera.frameBuffer->GetCameraProjUnjittered(0);
			const auto& eye = depthCamera.frameBuffer->GetCameraPosAdjust(0);
			const ShadowCasterCull::Camera drawn{ { eye.x, eye.y, eye.z }, { v._31, v._32, v._33 }, { v._21, v._22, v._23 }, { v._11, v._12, v._13 },
				(-1.0f - p._13) / p._11, (1.0f - p._13) / p._11, (1.0f - p._23) / p._22, (-1.0f - p._23) / p._22 };
			++g_cullCameraCheck.compared;
			g_cullCameraCheck.different += ShadowCasterCull::CamerasDiffer(g_cullCamera, drawn);
		}

		struct BSBatchRenderer_RenderPassImmediately
		{
			static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags)
			{
				// (45) Ray Tracing: a caster the ray tracer covers is not drawn into the sun cascades.
				// One branch unless Ray Tracing latched this frame (CasterFilter.h).
				const auto decision = RayTracingCasterFilter::Decide(a_pass);
				if (decision == RayTracingCasterFilter::Decision::kSkip)
					return;
				// A caster whose shadow is not seen (one branch outside the brackets).
				if (g_testCasters && CullCaster(a_pass))
					return;
				// (47z) Keep Buildings in the Game's Sun Shadow Map: drawn into the forward cascades instead (skipped as in 47y when
				// that is not possible).
				const bool redirect = decision == RayTracingCasterFilter::Decision::kRedirect;
				if (redirect && !RayTracingCasterFilter::BeginRedirect())
					return;
				// (perf-keptgroup) A pass drawn into the engine's own map: its target first, if a kept pass left the other one bound.
				if (!redirect)
					RayTracingCasterFilter::BeforeEnginePass();
				RE::BSRenderPass* previous = g_currentPass;
				g_currentPass = a_pass;
				func(a_pass, a_technique, a_alphaTest, a_renderFlags);
				// (54s F5 fix) A prepass draw: the viewport it was made with (bound now, after the draw) and whether it is a character's, for the
				// depth camera's depth range (UpscalingCamera::NotePrepassDraw; DepthCameraSelect::Resolve decides).
				if (g_inDepthPrepass)
					UpscalingCamera::NotePrepassDraw(a_pass && a_pass->geometry && IsCharacterPart(a_pass->geometry));
				g_currentPass = previous;
				if (redirect)
					RayTracingCasterFilter::EndRedirect();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderDepth
		{
			static void thunk(bool a1, bool a2)
			{
				const bool previous = g_inDepthPrepass;
				g_inDepthPrepass = true;
				UpscalingCamera::NotePrepassBegin();  // (54s F5 fix) the PerFrame bound at the entry
				func(a1, a2);
				g_inDepthPrepass = previous;
				UpscalingCamera::NotePrepassEnd();  // (54s F5 fix) this frame's depth camera (DepthCameraSelect::Resolve)
				CheckCullCamera();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// ---------------------------------------------------------------------------------
		// 4. 16x anisotropic filtering: an unclamped twin of every sampler that asked for more
		// than 8x, swapped in at PSSetSamplers while the switch is on.
		// ---------------------------------------------------------------------------------
		std::shared_mutex g_samplerMutex;
		std::unordered_map<ID3D11SamplerState*, winrt::com_ptr<ID3D11SamplerState>> g_samplerTwins;  // clamped -> unclamped
		std::unordered_map<ID3D11SamplerState*, ID3D11SamplerState*> g_samplerOriginals;             // unclamped -> clamped
		std::array<uint32_t, 17> g_samplerRequests{};                                                ///< samplers created, by requested MaxAnisotropy (16 = 16 or more)
		bool g_anisoApplied = false;

		// The hot path (every PSSetSamplers the game makes) reads a published, never-modified
		// snapshot of the pairs without taking a lock. A new snapshot is published after each
		// twin is made (the game makes its samplers once, at start-up); old ones are kept alive.
		struct TwinSnapshot
		{
			std::vector<std::pair<ID3D11SamplerState*, ID3D11SamplerState*>> pairs;  // clamped, unclamped
		};
		std::vector<std::unique_ptr<TwinSnapshot>> g_twinSnapshots;  // guarded by g_samplerMutex
		std::atomic<const TwinSnapshot*> g_twinSnapshot{ nullptr };

		ID3D11SamplerState* FindTwin(const TwinSnapshot* a_snapshot, ID3D11SamplerState* a_sampler)
		{
			for (const auto& [clamped, unclamped] : a_snapshot->pairs)
				if (clamped == a_sampler)
					return unclamped;
			return nullptr;
		}

		bool IsAnisotropicFilter(D3D11_FILTER a_filter)
		{
			return a_filter == D3D11_FILTER_ANISOTROPIC || a_filter == D3D11_FILTER_COMPARISON_ANISOTROPIC ||
			       a_filter == D3D11_FILTER_MINIMUM_ANISOTROPIC || a_filter == D3D11_FILTER_MAXIMUM_ANISOTROPIC;
		}

		struct ID3D11DeviceContext_PSSetSamplers
		{
			static void STDMETHODCALLTYPE thunk(ID3D11DeviceContext* This, UINT StartSlot, UINT NumSamplers, ID3D11SamplerState* const* ppSamplers)
			{
				const TwinSnapshot* snapshot = g_anisoApplied ? g_twinSnapshot.load(std::memory_order_acquire) : nullptr;
				if (snapshot && ppSamplers && NumSamplers > 0 && NumSamplers <= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT) {
					std::array<ID3D11SamplerState*, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> swapped{};
					bool any = false;
					for (UINT i = 0; i < NumSamplers; ++i) {
						swapped[i] = ppSamplers[i];
						if (auto* twin = ppSamplers[i] ? FindTwin(snapshot, ppSamplers[i]) : nullptr) {
							swapped[i] = twin;
							any = true;
						}
					}
					if (any) {
						func(This, StartSlot, NumSamplers, swapped.data());
						return;
					}
				}
				func(This, StartSlot, NumSamplers, ppSamplers);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/// Re-points the pixel shader slots that are bound right now: the engine only rebinds a
		/// slot when its own choice changes, so a switch would otherwise wait for that.
		void RebindPixelSamplers(bool a_toTwins)
		{
			auto* context = globals::d3d::context;
			if (!context)
				return;
			std::array<ID3D11SamplerState*, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> bound{};
			context->PSGetSamplers(0, static_cast<UINT>(bound.size()), bound.data());
			bool any = false;
			{
				std::shared_lock lock(g_samplerMutex);
				for (auto& s : bound) {
					if (!s)
						continue;
					if (a_toTwins) {
						if (auto it = g_samplerTwins.find(s); it != g_samplerTwins.end()) {
							s->Release();
							s = it->second.get();
							s->AddRef();
							any = true;
						}
					} else if (auto it = g_samplerOriginals.find(s); it != g_samplerOriginals.end()) {
						s->Release();
						s = it->second;
						s->AddRef();
						any = true;
					}
				}
			}
			if (any)
				ID3D11DeviceContext_PSSetSamplers::func(context, 0, static_cast<UINT>(bound.size()), bound.data());
			for (auto* s : bound)
				if (s)
					s->Release();
		}

		// ---------------------------------------------------------------------------------
		// 1. Reflection cubemap scheduler and diagnostics.
		// ---------------------------------------------------------------------------------
		struct CubeCamera
		{
			const void* camera = nullptr;
			uint32_t lastFrame = UINT32_MAX;
			uint32_t cursor = 0;
		};
		std::array<CubeCamera, 4> g_cubeCameras{};

		CubeCamera& CameraSlot(const void* a_camera)
		{
			for (auto& c : g_cubeCameras)
				if (c.camera == a_camera)
					return c;
			for (auto& c : g_cubeCameras)
				if (!c.camera) {
					c.camera = a_camera;
					return c;
				}
			// More water cubemaps than slots (uMaxExteriorWaterReflections is 2 by default):
			// reuse the last slot; its faces then advance a little faster, nothing breaks.
			g_cubeCameras.back().camera = a_camera;
			return g_cubeCameras.back();
		}

		struct CubemapFrame
		{
			uint32_t calls = 0;
			uint32_t facesRequested = 0;
			uint32_t facesDrawn = 0;
			uint32_t cameras = 0;
			bool mapMenu = false;
		};
		CubemapFrame g_cubeThis{}, g_cubeLast{};
		float g_cubeCallsAvg = 0.0f, g_cubeRequestedAvg = 0.0f, g_cubeDrawnAvg = 0.0f;
		bool g_cubeSeeded = false;
		const void* g_cubeLastCamera = nullptr;
		uint64_t g_cubeTotalCalls = 0;

	}

	// =====================================================================================
	// Settings
	// =====================================================================================

	NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
		Settings,
		ReflSkipLODObjects,
		ReflHandOffToDynamicCubemaps,
		ReflHandOffCaptureWeight)

	void Load(const json& a_json)
	{
		// Only the three options left in the menu (Water > Water Effects > Reflection Cubemap).
		// Every other batch 39 engine item is permanent (44f, specs/ui-cleanup-44f.md); old keys
		// are ignored.
		if (!a_json.is_object())
			return;
		if (a_json.contains("ReflSkipLODObjects") && a_json["ReflSkipLODObjects"].is_boolean())
			settings.ReflSkipLODObjects = a_json["ReflSkipLODObjects"].get<bool>();
		if (a_json.contains("ReflHandOffToDynamicCubemaps") && a_json["ReflHandOffToDynamicCubemaps"].is_boolean())
			settings.ReflHandOffToDynamicCubemaps = a_json["ReflHandOffToDynamicCubemaps"].get<bool>();
		if (a_json.contains("ReflHandOffCaptureWeight") && a_json["ReflHandOffCaptureWeight"].is_number())
			settings.ReflHandOffCaptureWeight = std::clamp(a_json["ReflHandOffCaptureWeight"].get<float>(), 0.25f, 1.0f);
		// (52f) Water Reflections; missing keys keep the defaults (the fixes on).
		if (a_json.contains("WaterReflFog") && a_json["WaterReflFog"].is_boolean())
			settings.WaterReflFog = a_json["WaterReflFog"].get<bool>();
		if (a_json.contains("WaterReflTracer") && a_json["WaterReflTracer"].is_number_unsigned())
			settings.WaterReflTracer = std::min(a_json["WaterReflTracer"].get<uint32_t>(), 1u);
		if (a_json.contains("WaterReflSkyHit") && a_json["WaterReflSkyHit"].is_boolean())
			settings.WaterReflSkyHit = a_json["WaterReflSkyHit"].get<bool>();
		if (a_json.contains("WaterReflAngleFade") && a_json["WaterReflAngleFade"].is_number_unsigned())
			settings.WaterReflAngleFade = std::min(a_json["WaterReflAngleFade"].get<uint32_t>(), 2u);
		if (a_json.contains("WaterReflEngineSkyOnly") && a_json["WaterReflEngineSkyOnly"].is_boolean())  // (52g)
			settings.WaterReflEngineSkyOnly = a_json["WaterReflEngineSkyOnly"].get<bool>();
		// (53e) Water Reflection Chain; missing keys keep the defaults (on).
		if (a_json.contains("WaterReflChain") && a_json["WaterReflChain"].is_boolean())
			settings.WaterReflChain = a_json["WaterReflChain"].get<bool>();
		if (a_json.contains("WaterReflChainMarch") && a_json["WaterReflChainMarch"].is_boolean())
			settings.WaterReflChainMarch = a_json["WaterReflChainMarch"].get<bool>();
		if (a_json.contains("WaterReflChainParallax") && a_json["WaterReflChainParallax"].is_boolean())
			settings.WaterReflChainParallax = a_json["WaterReflChainParallax"].get<bool>();
		if (a_json.contains("WaterReflChainMarchClean") && a_json["WaterReflChainMarchClean"].is_boolean())  // (53h)
			settings.WaterReflChainMarchClean = a_json["WaterReflChainMarchClean"].get<bool>();
		if (a_json.contains("WaterReflChainDistantCapture") && a_json["WaterReflChainDistantCapture"].is_boolean())  // (53j)
			settings.WaterReflChainDistantCapture = a_json["WaterReflChainDistantCapture"].get<bool>();
	}

	json Save()
	{
		return {
			{ "ReflSkipLODObjects", settings.ReflSkipLODObjects },
			{ "ReflHandOffToDynamicCubemaps", settings.ReflHandOffToDynamicCubemaps },
			{ "ReflHandOffCaptureWeight", settings.ReflHandOffCaptureWeight },
			{ "WaterReflFog", settings.WaterReflFog },
			{ "WaterReflTracer", settings.WaterReflTracer },
			{ "WaterReflSkyHit", settings.WaterReflSkyHit },
			{ "WaterReflAngleFade", settings.WaterReflAngleFade },
			{ "WaterReflEngineSkyOnly", settings.WaterReflEngineSkyOnly },  // (52g)
			{ "WaterReflChain", settings.WaterReflChain },                  // (53e)
			{ "WaterReflChainMarch", settings.WaterReflChainMarch },
			{ "WaterReflChainParallax", settings.WaterReflChainParallax },
			{ "WaterReflChainMarchClean", settings.WaterReflChainMarchClean },  // (53h)
			{ "WaterReflChainDistantCapture", settings.WaterReflChainDistantCapture },  // (53j)
		};
	}

	// =====================================================================================
	// Effective state
	// =====================================================================================

	bool ReflHandOffActive()
	{
		return settings.ReflHandOffToDynamicCubemaps && globals::features::dynamicCubemaps.loaded;
	}
	bool ReflHandOffFastCaptureActive() { return ReflHandOffActive(); }
	float DynamicCubemapCaptureWeight() { return ReflHandOffFastCaptureActive() ? std::clamp(settings.ReflHandOffCaptureWeight, 0.25f, 1.0f) : 0.5f; }
	bool ReflSkipLODObjectsActive() { return settings.ReflSkipLODObjects; }

	uint32_t ShaderFlags()
	{
		// Temporal LOD dither and the mip bias on the remaining material and specular textures are
		// permanent (44f); the shaders still read the bits.
		uint32_t flags = ShaderFlag::TemporalLODDither | ShaderFlag::MipBiasMaterials | ShaderFlag::MipBiasSpecular;
		if (ReflHandOffActive())
			flags |= ShaderFlag::WaterDynamicCubemapOnly;
		// (52e/52g) The engine sun shadow map path (Utility.hlsl): smooth tent filter and shadow-map cut-outs without the upscaler's mip
		// bias. Switches removed in 53a: always on (bits of this existing SharedData word, the shader keeps both paths).
		flags |= ShaderFlag::SmoothSunShadowFilter | ShaderFlag::ShadowMapNoMipBias;
		// (53b) Volumetric Shadows > Sun Shadow Map > Sharp Contact Base Filter: only while Soft Sun Shadows by Blocker Distance runs.
		if (globals::features::volumetricShadows.SharpContactBaseActive())
			flags |= ShaderFlag::SharpContactBaseFilter;
		// (52f) Water > Water Effects > Water Reflections (bits 7-13).
		flags |= WaterReflections::ShaderFlagBits();
		// (W1) Water > Water Effects > Water Body / Ripples and Flow (bits 24-30; 0 while Water Effects is not loaded).
		flags |= globals::features::waterEffects.ShaderFlagBits();
		// (stage C) The one reset signal for the volumetric lighting apply (our replacement ISApplyVolumetricLighting): the screen reset of this
		// frame, with History Reset: One Signal for All Effects on. Before ViewHistory::BeginFrame (the depth prepass update) the frame does not
		// match and the bit stays clear.
		{
			const auto frame = Util::ViewHistory::ThisFrame();
			if (Util::ViewHistory::Enabled() && globals::state && frame.frame == globals::state->frameCount && (frame.bits & Util::ViewHistory::kScreenMask) != 0u)
				flags |= ShaderFlag::ViewHistoryReset;
		}
		// (A1) Direct-light occlusion owners (bits 15 - 23, OcclusionOwners.h).
		flags |= OcclusionOwners::ShaderFlags();
		return flags;
	}

	RE::BSRenderPass* CurrentPass() { return g_currentPass; }
	bool InDepthPrepass() { return g_inDepthPrepass; }

	void SetSunCascade(int a_index)
	{
		g_cullRule = {};
		if (a_index >= 1 && PerfOptions::settings.SmallCasterCull)
			if (const auto worldCamera = UpscalingCamera::GetWorldCamera(); worldCamera.rootCamera)  // (54o) the world camera (off: the root node, as before)
				g_cullRule = ShadowCasterCull::SmallFar(ToVec3(worldCamera.rootPosition), kSmallCasterSlope);
		g_testCasters = g_cullRule.rule != ShadowCasterCull::Rule::kOff;
	}

	void BeginLightShadow(RE::BSShadowLight* a_light, bool a_paraboloid)
	{
		using namespace ShadowCasterCull;
		g_cullRule = {};
		g_testCasters = g_inLightShadow = true;
		g_ownMapOnly = nullptr;
		++g_lightCasters.lights;
		if (!lightCasterCull || !a_light || !globals::state || REL::Module::IsVR())
			return;
		// The root camera object itself: this early in the frame nothing has been uploaded for it yet (UpscalingCamera::GetWorldCamera).
		const auto* camera = UpscalingCamera::GetWorldCamera().rootCamera;
		Light light;
		if (camera && !camera->GetRuntimeData2().viewFrustum.bOrtho && ReadLight(*a_light, a_paraboloid, light)) {
			const Camera view = ToCullCamera(*camera);
			g_cullRule = ShadowVolume(view, light);
			if (g_cullRule.rule != Rule::kOff) {
				g_cullCamera = view;
				g_cullCameraFrame = globals::state->frameCount;
				const auto& data = a_light->GetRuntimeData();
				if (!a_paraboloid && data.drawFocusShadows)
					g_ownMapOnly = &data.shadowmapDescriptors[0];
			}
		}
		g_lightCasters.lightsNotTested += g_cullRule.rule == Rule::kOff;
	}

	void EndLightShadow()
	{
		g_cullRule = {};
		g_ownMapOnly = nullptr;
		g_testCasters = g_inLightShadow = false;
	}

	const LightCasterCounts& LightCastersLastFrame() { return g_lightCastersLast; }
	const CullCameraCheck& CullCameraChecks() { return g_cullCameraCheck; }

	uint32_t SmallCastersCulledLastFrame() { return g_smallCulledLast; }

	// =====================================================================================
	// Hooks
	// =====================================================================================

	void InstallHooks()
	{
		// BSBatchRenderer::RenderPassImmediately (SE ID 100854, checked against SkyrimSE.exe
		// 1.5.97: the call at RenderBatches+0x29E lands on it). On AE and VR the target is read off
		// that same call site, the one Terrain Blending and Interior Sun already hook, before they
		// do, and only used if it points into the game's own code.
		uintptr_t target = 0;
		if (!REL::Module::IsSE()) {
			const uintptr_t site = REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F);
			const auto* p = reinterpret_cast<const uint8_t*>(site);
			if (p[0] == 0xE8) {
				int32_t rel = 0;
				std::memcpy(&rel, p + 1, sizeof(rel));
				const uintptr_t candidate = site + 5 + static_cast<intptr_t>(rel);
				const auto& module = REL::Module::get();
				if (candidate >= module.base() && candidate < module.base() + module.segment(REL::Segment::textx).offset() + module.segment(REL::Segment::textx).size())
					target = candidate;
			}
		} else {
			target = REL::ID(100854).address();
		}
		if (target) {
			BSBatchRenderer_RenderPassImmediately::func = target;
			DetourTransactionBegin();
			DetourUpdateThread(GetCurrentThread());
			DetourAttach(reinterpret_cast<PVOID*>(&BSBatchRenderer_RenderPassImmediately::func), reinterpret_cast<PVOID>(BSBatchRenderer_RenderPassImmediately::thunk));
			g_passHookInstalled = DetourTransactionCommit() == NO_ERROR;
		}
		if (!g_passHookInstalled)
			logger::warn("[Engine] RenderPassImmediately not hooked: no per-object prepass breakdown");

		// Main_RenderDepth (same function the overlay's timeline and Terrain Blending bracket).
		stl::detour_thunk<Main_RenderDepth>(REL::RelocationID(100421, 107139));
		g_depthHookInstalled = true;

		logger::info("[Engine] Installed engine hooks");
	}

	void InstallContextHooks(ID3D11DeviceContext* a_context)
	{
		if (!a_context || g_samplerHookInstalled)
			return;
		stl::detour_vfunc<10, ID3D11DeviceContext_PSSetSamplers>(a_context);
		g_samplerHookInstalled = true;
	}

	void OnSamplerCreated(ID3D11Device* a_device, const D3D11_SAMPLER_DESC& a_requested, ID3D11SamplerState* a_clamped, CreateSamplerFn a_create)
	{
		{
			std::unique_lock lock(g_samplerMutex);
			++g_samplerRequests[std::min<UINT>(a_requested.MaxAnisotropy, 16u)];
		}
		if (!a_clamped || !a_create || !IsAnisotropicFilter(a_requested.Filter) || a_requested.MaxAnisotropy <= 8)
			return;
		{
			std::shared_lock lock(g_samplerMutex);
			if (g_samplerTwins.contains(a_clamped))
				return;  // the runtime handed back an existing object for an identical description
		}
		D3D11_SAMPLER_DESC desc = a_requested;
		desc.MaxAnisotropy = std::min<UINT>(desc.MaxAnisotropy, 16u);
		winrt::com_ptr<ID3D11SamplerState> twin;
		if (FAILED(a_create(a_device, &desc, twin.put())) || !twin)
			return;
		std::unique_lock lock(g_samplerMutex);
		// Hold the clamped object too, so its address can never be reused by an unrelated
		// sampler while it is a key here. The game creates its samplers once and keeps them.
		a_clamped->AddRef();
		g_samplerOriginals[twin.get()] = a_clamped;
		g_samplerTwins.emplace(a_clamped, std::move(twin));

		auto snapshot = std::make_unique<TwinSnapshot>();
		snapshot->pairs.reserve(g_samplerTwins.size());
		for (const auto& [clamped, unclamped] : g_samplerTwins)
			snapshot->pairs.emplace_back(clamped, unclamped.get());
		g_twinSnapshot.store(snapshot.get(), std::memory_order_release);
		g_twinSnapshots.push_back(std::move(snapshot));
	}

	// =====================================================================================
	// Frame boundary
	// =====================================================================================

	void OnFrameStart()
	{
		// Engine INI overrides: read by the engine every frame (see the header).
		// LOD trees never go into the reflection (39b default, permanent since 44f). (39b) While
		// handed off to Dynamic Cubemaps, the game's cubemap holds the sky alone.
		const bool skyOnly = ReflHandOffActive();
		// (47p, A) "Water reflection: leave out LOD objects and terrain": the cubemap keeps only the sky (no hand-off).
		const bool perfSkip = PerfOptions::settings.ReflSkipLodTerrain;
		g_reflectLODTrees.Apply(true, false);
		g_reflectLODObjects.Apply(ReflSkipLODObjectsActive() || skyOnly || perfSkip, false);
		g_reflectLODLand.Apply(skyOnly || perfSkip, false);

		// 16x AF (permanent since 44f): swap what is bound right now once the hook exists.
		const bool aniso = g_samplerHookInstalled;
		if (aniso != g_anisoApplied) {
			g_anisoApplied = aniso;
			RebindPixelSamplers(aniso);
		}

		// Shadow caster count roll-over.
		g_smallCulledLast = g_smallCulled;
		g_smallCulled = 0;
		g_lightCastersLast = g_lightCasters;
		g_lightCasters = {};

		// Reflection cubemap statistics.
		constexpr float kOld = 0.95f, kNew = 0.05f;
		g_cubeLast = g_cubeThis;
		if (!g_cubeSeeded) {
			g_cubeCallsAvg = static_cast<float>(g_cubeLast.calls);
			g_cubeRequestedAvg = static_cast<float>(g_cubeLast.facesRequested);
			g_cubeDrawnAvg = static_cast<float>(g_cubeLast.facesDrawn);
			g_cubeSeeded = true;
		} else {
			g_cubeCallsAvg = g_cubeCallsAvg * kOld + static_cast<float>(g_cubeLast.calls) * kNew;
			g_cubeRequestedAvg = g_cubeRequestedAvg * kOld + static_cast<float>(g_cubeLast.facesRequested) * kNew;
			g_cubeDrawnAvg = g_cubeDrawnAvg * kOld + static_cast<float>(g_cubeLast.facesDrawn) * kNew;
		}
		g_cubeThis = {};
		g_cubeLastCamera = nullptr;

	}

	// =====================================================================================
	// 1. Reflection cubemap
	// =====================================================================================

	int FilterCubemapFaces(RE::NiAVObject* a_camera, int a_faceMask, bool)
	{
		++g_cubeThis.calls;
		++g_cubeTotalCalls;
		g_cubeThis.facesRequested += std::popcount(static_cast<uint32_t>(a_faceMask) & 0x3Fu);
		if (a_camera != g_cubeLastCamera) {
			++g_cubeThis.cameras;
			g_cubeLastCamera = a_camera;
		}

		// The map view draws all six faces at once; leave it to the engine.
		const bool mapMenu = globals::game::ui && globals::game::ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
		g_cubeThis.mapMenu |= mapMenu;
		if (mapMenu)
			return a_faceMask;

		// (39b) While handed off to Dynamic Cubemaps the engine cubemap draws the sky alone
		// (OnFrameStart turns the LOD lists off), in the same round robin, for Dynamic Cubemaps to
		// fill the directions it has not seen.
		if (!globals::state)
			return a_faceMask;

		// Our own round robin, independent of which faces the engine asked for: any face can be
		// drawn from this frame's scene list. The first call of a frame (per camera) draws the
		// faces; the engine's second call of the frame then only clears the scene list. One face
		// per frame (39b default, permanent since 44f).
		auto& cam = CameraSlot(a_camera);
		const uint32_t frame = globals::state->frameCount;
		if (cam.lastFrame == frame)
			return 0;
		cam.lastFrame = frame;
		const int mask = 1 << cam.cursor;
		cam.cursor = (cam.cursor + 1) % 6;
		return mask;
	}

	void NoteCubemapCall(int, int a_drawnMask)
	{
		g_cubeThis.facesDrawn += std::popcount(static_cast<uint32_t>(a_drawnMask) & 0x3Fu);
	}

	// =====================================================================================
	// Diagnostics
	// =====================================================================================

	namespace
	{
		struct PhaseSum
		{
			float ms = 0.0f;
			float draws = 0.0f;
			float lastMs = 0.0f;
			float lastDraws = 0.0f;
		};

		PhaseSum SumPhases(std::initializer_list<Util::GpuPhase> a_phases)
		{
			const auto& r = Util::GpuPhaseTimeline::GetSingleton()->Get();
			PhaseSum s;
			for (auto p : a_phases) {
				const auto i = static_cast<size_t>(p);
				s.ms += r.ms[i];
				s.draws += r.draws[i];
				s.lastMs += r.lastMs[i];
				s.lastDraws += r.lastDraws[i];
			}
			return s;
		}

		constexpr std::initializer_list<Util::GpuPhase> kDepthPhases = {
			Util::GpuPhase::DepthTerrain, Util::GpuPhase::DepthObjects, Util::GpuPhase::DepthCharacters,
			Util::GpuPhase::DepthTrees, Util::GpuPhase::DepthGrass, Util::GpuPhase::DepthLODLand,
			Util::GpuPhase::DepthLODObjects, Util::GpuPhase::DepthLODTrees, Util::GpuPhase::DepthPrepass
		};
		constexpr std::initializer_list<Util::GpuPhase> kReflPhases = {
			Util::GpuPhase::ReflLODLand, Util::GpuPhase::ReflLODObjects, Util::GpuPhase::ReflLODTrees,
			Util::GpuPhase::ReflSky, Util::GpuPhase::Reflections
		};

		json PhaseJson(Util::GpuPhase a_phase)
		{
			const auto& r = Util::GpuPhaseTimeline::GetSingleton()->Get();
			const auto i = static_cast<size_t>(a_phase);
			return { { "gpu_ms", r.ms[i] }, { "draws", r.draws[i] }, { "gpu_ms_last_frame", r.lastMs[i] }, { "draws_last_frame", r.lastDraws[i] }, { "cpu_ms", r.cpuMs[i] } };
		}
	}

	json DiagnosticsJson()
	{
		json j;
		j["settings"] = settings;
		j["active"] = {
			{ "refl_handoff_dynamic_cubemaps", ReflHandOffActive() },
			{ "refl_skip_lod_objects", ReflSkipLODObjectsActive() },
			{ "refl_handoff_fast_capture", ReflHandOffFastCaptureActive() },
			{ "dynamic_cubemaps_capture_weight", DynamicCubemapCaptureWeight() },
			{ "shader_flags", ShaderFlags() },
		};
		j["hooks"] = { { "render_pass", g_passHookInstalled }, { "depth_prepass", g_depthHookInstalled }, { "ps_samplers", g_samplerHookInstalled } };
		j["small_caster_cull"] = { { "culled_last_frame", g_smallCulledLast }, { "slope", kSmallCasterSlope } };  // (47p)
		j["light_caster_cull"] = { { "on", lightCasterCull }, { "lights", g_lightCastersLast.lights }, { "lights_not_tested", g_lightCastersLast.lightsNotTested },
			{ "drawn", g_lightCastersLast.drawn }, { "culled", g_lightCastersLast.culled }, { "kept_character", g_lightCastersLast.keptCharacter },
			{ "camera_frames_compared", g_cullCameraCheck.compared }, { "camera_frames_different", g_cullCameraCheck.different } };

		j["engine_ini"] = {
			{ "fCubeMapRefreshRate:Water_seconds", ReadEngineFloat("fCubeMapRefreshRate:Water", -1.0f) },
			{ "bReflectLODTrees:Water", { { "now", g_reflectLODTrees.Current() }, { "user", g_reflectLODTrees.UserValue() } } },
			{ "bReflectLODObjects:Water", { { "now", g_reflectLODObjects.Current() }, { "user", g_reflectLODObjects.UserValue() } } },
			{ "bReflectLODLand:Water", { { "now", g_reflectLODLand.Current() }, { "user", g_reflectLODLand.UserValue() } } },
			{ "bReflectSky:Water", g_reflectSky.Current() },
			{ "bEnableStippleFade:Display", g_stippleFade.Current() },
		};

		const auto refl = SumPhases(kReflPhases);
		j["reflection_cubemap"] = {
			{ "calls_per_frame", g_cubeCallsAvg },
			{ "faces_requested_per_frame", g_cubeRequestedAvg },
			{ "faces_drawn_per_frame", g_cubeDrawnAvg },
			{ "last_frame", { { "calls", g_cubeLast.calls }, { "faces_requested", g_cubeLast.facesRequested }, { "faces_drawn", g_cubeLast.facesDrawn }, { "cameras", g_cubeLast.cameras }, { "map_menu", g_cubeLast.mapMenu } } },
			{ "gpu_ms", refl.ms },
			{ "draws", refl.draws },
			{ "draws_per_face", g_cubeDrawnAvg > 0.01f ? json(refl.draws / g_cubeDrawnAvg) : json(nullptr) },
			{ "gpu_ms_per_face", g_cubeDrawnAvg > 0.01f ? json(refl.ms / g_cubeDrawnAvg) : json(nullptr) },
			{ "by_type", {
							 { "lod_terrain", PhaseJson(Util::GpuPhase::ReflLODLand) },
							 { "lod_objects", PhaseJson(Util::GpuPhase::ReflLODObjects) },
							 { "lod_trees", PhaseJson(Util::GpuPhase::ReflLODTrees) },
							 { "sky", PhaseJson(Util::GpuPhase::ReflSky) },
							 { "other", PhaseJson(Util::GpuPhase::Reflections) },
						 } },
		};

		const auto depth = SumPhases(kDepthPhases);
		j["depth_prepass"] = {
			{ "gpu_ms", depth.ms },
			{ "draws", depth.draws },
			{ "by_type", {
							 { "terrain", PhaseJson(Util::GpuPhase::DepthTerrain) },
							 { "objects", PhaseJson(Util::GpuPhase::DepthObjects) },
							 { "characters", PhaseJson(Util::GpuPhase::DepthCharacters) },
							 { "trees", PhaseJson(Util::GpuPhase::DepthTrees) },
							 { "grass", PhaseJson(Util::GpuPhase::DepthGrass) },
							 { "lod_terrain", PhaseJson(Util::GpuPhase::DepthLODLand) },
							 { "lod_objects", PhaseJson(Util::GpuPhase::DepthLODObjects) },
							 { "lod_trees", PhaseJson(Util::GpuPhase::DepthLODTrees) },
							 { "other", PhaseJson(Util::GpuPhase::DepthPrepass) },
						 } },
			{ "opaque_grass", PhaseJson(Util::GpuPhase::OpaqueGrass) },
			{ "opaque_distant", PhaseJson(Util::GpuPhase::OpaqueDistant) },
		};

		json samplers = json::object();
		{
			std::shared_lock lock(g_samplerMutex);
			for (size_t i = 0; i < g_samplerRequests.size(); ++i)
				if (g_samplerRequests[i])
					samplers[std::format("{}{}", i, i == 16 ? "+" : "")] = g_samplerRequests[i];
			j["anisotropy"] = { { "samplers_created_by_requested_max", samplers }, { "samplers_with_16x_twin", g_samplerTwins.size() }, { "applied", g_anisoApplied } };
		}
		return j;
	}
}

// =========================================================================================
// Menu: Water > Water Effects > Reflection Cubemap (the options that were not frozen)
// =========================================================================================

namespace Batch39Engine
{
	void DrawWaterReflectionSettings()
	{
		auto& s = settings;
		if (!ImGui::TreeNodeEx("Reflection Cubemap", ImGuiTreeNodeFlags_DefaultOpen))
			return;

		ImGui::TextWrapped(
			"The game redraws a small cubemap around you for the reflections on distant water. It holds only far-away "
			"terrain, objects, trees and the sky. One side is redrawn per frame and distant trees are left out.");

		ImGui::Checkbox("Leave LOD objects out of the reflection", &s.ReflSkipLODObjects);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"LOD objects include distant buildings and many mountain and cliff meshes.\n"
				"Saves time, but visibly hurts the reflections (distant mountains and buildings drop out). Default off.");

		ImGui::BeginDisabled(!globals::features::dynamicCubemaps.loaded);
		ImGui::Checkbox("Hand off to Dynamic Cubemaps", &s.ReflHandOffToDynamicCubemaps);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"The game's cubemap no longer draws distant terrain, objects and trees (only the sky); all water reflects\n"
				"Dynamic Cubemaps' capture instead, which is refreshed every frame while this is on. Saves most of the\n"
				"Reflections cost, but Dynamic Cubemaps builds its picture from what is on screen, so reflections trail\n"
				"behind the view. Default off.");
		ImGui::BeginDisabled(!s.ReflHandOffToDynamicCubemaps);
		ImGui::Indent();
		ImGui::SetNextItemWidth(180.0f);
		ImGui::SliderFloat("New capture weight", &s.ReflHandOffCaptureWeight, 0.25f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"How much each new Dynamic Cubemaps capture counts against the old picture.\n"
				"1.0 = only the newest capture (least lag, may flicker a little); 0.5 = Dynamic Cubemaps' own mix.");
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		if (!globals::features::dynamicCubemaps.loaded)
			ImGui::TextDisabled("(hand-off needs Dynamic Cubemaps)");

		ImGui::TreePop();
	}
}

std::uint32_t OcclusionOwners::ShaderFlags()
{
	// (A1) Each switch only where the feature it acts with is loaded (TerrainBlending for item 8, Ray Tracing for items 3 / 4); items 2, 6
	// and 7 are material / engine-light rules that hold with or without Ray Tracing.
	const auto& s = settings;
	std::uint32_t bits = 0;
	if (s.SpecularAA)
		bits |= Bit::SpecularAA;
	if (s.CharLightNoTexture)
		bits |= Bit::CharLightNoTexture;
	if (s.BuriedTerrainNormal && globals::features::terrainBlending.loaded)
		bits |= Bit::BuriedTerrainNormal;
	if (s.ForwardSunOwner && globals::features::rayTracing.loaded)
		bits |= Bit::ForwardSunOwner;
	if (s.MicroShadows)
		bits |= Bit::MicroShadows;
	if (s.CausticsSun && globals::features::waterEffects.loaded)
		bits |= Bit::CausticsSun;
	if (globals::features::rayTracing.AoDirectOwnerCompiled())  // the same test that binds DIRECT_OWN and selects the composite variant
		bits |= Bit::DirectOwner;
	// Trees' vertex AO is applied inside Lighting (no composite involved): it needs Ray Tracing only (the per-light answers), not SSGI.
	if (s.AoRtOwnsDirect && globals::features::rayTracing.loaded)
		bits |= Bit::VertexAoOwner;
	return bits;
}
