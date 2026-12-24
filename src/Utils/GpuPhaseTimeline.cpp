#include "Utils/GpuPhaseTimeline.h"

#include "Features/PerformanceOverlay.h"
#include "Features/RayTracing/CasterFilter.h"
#include "Features/VariableRateShading.h"
#include "Globals.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/DetailTiming.h"
#include "Utils/Batch39Engine.h"
#include "Utils/EngineTiming.h"
#include "Utils/FrameTrace.h"
#include "Utils/Game.h"
#include "Utils/GpuTimers.h"
#include "Utils/LightShadowCache.h"

namespace Util
{
	namespace
	{
		constexpr size_t kPhaseCount = static_cast<size_t>(GpuPhase::Count);
		static_assert(GpuPhaseTimeline::kShaderTypeCount == static_cast<size_t>(RE::BSShader::Type::Total));

		constexpr GpuPhase InitialPhase(GpuScope a_scope)
		{
			switch (a_scope) {
			case GpuScope::ShadowMaps:
				return GpuPhase::ShadowOther;
			case GpuScope::ShadowSun:
			case GpuScope::ShadowSlice:  // always pushed with an explicit phase
				return GpuPhase::ShadowOther;
			case GpuScope::ShadowLocal:
				return GpuPhase::ShadowLocalLights;
			case GpuScope::ShadowCollect:
				return GpuPhase::ShadowCollect;
			case GpuScope::ShadowCheck:
				return GpuPhase::ShadowCheck;
			case GpuScope::ShadowCopy:
				return GpuPhase::ShadowCopy;
			case GpuScope::ShadowMask:
				return GpuPhase::ShadowMask;
			case GpuScope::WaterPrep:
				return GpuPhase::WaterPrep;
			case GpuScope::DepthPrepass:
				return GpuPhase::DepthPrepass;
			case GpuScope::World:
				return GpuPhase::WorldOther;
			case GpuScope::Opaque:
				return GpuPhase::OpaqueOther;
			case GpuScope::FirstPerson:
				return GpuPhase::FirstPerson;
			case GpuScope::Reflections:
				return GpuPhase::Reflections;
			case GpuScope::Imagespace:
				return GpuPhase::Imagespace;
			case GpuScope::UI:
				return GpuPhase::UI;
			case GpuScope::CsPasses:
				return GpuPhase::CsPasses;
			case GpuScope::CsOther:
				return GpuPhase::CsOther;
			case GpuScope::CsUpscaling:
				return GpuPhase::CsUpscaling;
			case GpuScope::CsOverlay:
				return GpuPhase::CsOverlay;
			default:
				return GpuPhase::Untracked;
			}
		}

		/// Opaque G-buffer draws, by shader type and, for Lighting, by technique.
		/// (perf-matsplit) Terrain and objects are split further by material, read off the same pixel
		/// descriptor the shader cache keys the draw's pixel shader by (technique in bits 24-29, flags below).
		/// Precedence for objects: TruePBR, then the technique, then the ProjectedUV flag.
		GpuPhase ClassifyOpaque(RE::BSShader* a_shader, uint32_t a_vertexDescriptor, uint32_t a_pixelDescriptor)
		{
			using Tech = SIE::ShaderCache::LightingShaderTechniques;
			using LFlag = SIE::ShaderCache::LightingShaderFlags;
			switch (a_shader->shaderType.get()) {
			case RE::BSShader::Type::Lighting:
				{
					const bool pbr = (a_pixelDescriptor & static_cast<uint32_t>(LFlag::TruePbr)) != 0;
					const auto technique = static_cast<Tech>(0x3F & (a_pixelDescriptor >> 24));
					switch (technique) {
					case Tech::MTLand:
					case Tech::MTLandLODBlend:
						return pbr ? GpuPhase::OpaqueTerrainPbr : GpuPhase::OpaqueTerrain;
					case Tech::LODLand:
					case Tech::LODLandNoise:
					case Tech::LODObjects:
					case Tech::LODObjectHD:
						return GpuPhase::OpaqueDistant;
					case Tech::TreeAnim:
						return GpuPhase::OpaqueTrees;
					case Tech::Facegen:
					case Tech::FacegenRGBTint:
					case Tech::Hair:
					case Tech::Eye:
						return GpuPhase::OpaqueCharacters;
					default:
						break;
					}
					if (a_vertexDescriptor & static_cast<uint32_t>(LFlag::Skinned))
						return GpuPhase::OpaqueCharacters;
					if (pbr)
						return GpuPhase::OpaqueObjectsPbr;
					switch (technique) {
					case Tech::Parallax:
						return GpuPhase::OpaqueObjectsParallax;
					case Tech::ParallaxOcc:
						return GpuPhase::OpaqueObjectsParallaxOcc;
					case Tech::MultilayerParallax:
						return GpuPhase::OpaqueObjectsMultiLayer;
					case Tech::Envmap:
						return GpuPhase::OpaqueObjectsEnvmap;
					case Tech::Glowmap:
						return GpuPhase::OpaqueObjectsGlow;
					case Tech::MultiIndexSparkle:
						return GpuPhase::OpaqueObjectsSnowSparkle;
					default:
						break;
					}
					if (a_pixelDescriptor & static_cast<uint32_t>(LFlag::ProjectedUV))
						return GpuPhase::OpaqueObjectsProjected;
					return GpuPhase::OpaqueObjects;
				}
			case RE::BSShader::Type::Grass:
				return GpuPhase::OpaqueGrass;
			case RE::BSShader::Type::DistantTree:
				return GpuPhase::OpaqueDistant;
			default:
				return GpuPhase::OpaqueOther;
			}
		}

		/// (batch 39) What a draw belongs to, read off the render pass being submitted (its shader
		/// property flags), with the shader descriptors as the fallback. Shared by the depth
		/// prepass and the reflection cubemap breakdowns.
		enum class DrawKind
		{
			Terrain,
			Objects,
			Characters,
			Trees,
			Grass,
			LODLand,
			LODObjects,
			LODTrees,
			Sky,
			Other
		};

		DrawKind ClassifyDrawKind(RE::BSShader* a_shader, uint32_t a_vertexDescriptor, uint32_t a_pixelDescriptor)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			const auto type = a_shader->shaderType.get();
			switch (type) {
			case RE::BSShader::Type::Grass:
				return DrawKind::Grass;
			case RE::BSShader::Type::DistantTree:
				return DrawKind::LODTrees;
			case RE::BSShader::Type::Sky:
				return DrawKind::Sky;
			case RE::BSShader::Type::Lighting:
			case RE::BSShader::Type::Utility:
				break;
			default:
				return DrawKind::Other;
			}

			if (const auto* pass = Batch39Engine::CurrentPass(); pass && pass->shaderProperty) {
				const auto& flags = pass->shaderProperty->flags;
				if (flags.any(Flag::kLODLandscape))
					return DrawKind::LODLand;
				if (flags.any(Flag::kLODObjects, Flag::kHDLODObjects))
					return DrawKind::LODObjects;
				if (flags.any(Flag::kMultiTextureLandscape))
					return DrawKind::Terrain;
				if (flags.any(Flag::kTreeAnim))
					return DrawKind::Trees;
				if (flags.any(Flag::kSkinned, Flag::kFace))
					return DrawKind::Characters;
				return DrawKind::Objects;
			}

			if (type == RE::BSShader::Type::Lighting) {
				using Tech = SIE::ShaderCache::LightingShaderTechniques;
				switch (static_cast<Tech>(0x3F & (a_pixelDescriptor >> 24))) {
				case Tech::MTLand:
				case Tech::MTLandLODBlend:
					return DrawKind::Terrain;
				case Tech::LODLand:
				case Tech::LODLandNoise:
					return DrawKind::LODLand;
				case Tech::LODObjects:
				case Tech::LODObjectHD:
					return DrawKind::LODObjects;
				case Tech::TreeAnim:
					return DrawKind::Trees;
				default:
					break;
				}
				return (a_vertexDescriptor & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::Skinned)) ? DrawKind::Characters : DrawKind::Objects;
			}

			using UFlag = SIE::ShaderCache::UtilityShaderFlags;
			const uint64_t vd = a_vertexDescriptor;
			if (vd & static_cast<uint64_t>(UFlag::LodLandscape))
				return DrawKind::LODLand;
			if (vd & static_cast<uint64_t>(UFlag::LodObject))
				return DrawKind::LODObjects;
			if (vd & static_cast<uint64_t>(UFlag::TreeAnim))
				return DrawKind::Trees;
			if (vd & static_cast<uint64_t>(UFlag::Skinned))
				return DrawKind::Characters;
			return DrawKind::Objects;
		}

		GpuPhase ClassifyDepth(RE::BSShader* a_shader, uint32_t a_vertexDescriptor, uint32_t a_pixelDescriptor)
		{
			switch (ClassifyDrawKind(a_shader, a_vertexDescriptor, a_pixelDescriptor)) {
			case DrawKind::Terrain:
				return GpuPhase::DepthTerrain;
			case DrawKind::Objects:
				return GpuPhase::DepthObjects;
			case DrawKind::Characters:
				return GpuPhase::DepthCharacters;
			case DrawKind::Trees:
				return GpuPhase::DepthTrees;
			case DrawKind::Grass:
				return GpuPhase::DepthGrass;
			case DrawKind::LODLand:
				return GpuPhase::DepthLODLand;
			case DrawKind::LODObjects:
				return GpuPhase::DepthLODObjects;
			case DrawKind::LODTrees:
				return GpuPhase::DepthLODTrees;
			default:
				return GpuPhase::DepthPrepass;
			}
		}

		GpuPhase ClassifyReflection(RE::BSShader* a_shader, uint32_t a_vertexDescriptor, uint32_t a_pixelDescriptor)
		{
			switch (ClassifyDrawKind(a_shader, a_vertexDescriptor, a_pixelDescriptor)) {
			case DrawKind::LODLand:
				return GpuPhase::ReflLODLand;
			case DrawKind::LODObjects:
				return GpuPhase::ReflLODObjects;
			case DrawKind::LODTrees:
				return GpuPhase::ReflLODTrees;
			case DrawKind::Sky:
				return GpuPhase::ReflSky;
			default:
				return GpuPhase::Reflections;
			}
		}

		/// World draws outside the opaque pass. Lighting / Effect / Particle draws here are the
		/// alpha-blended pass; they are deliberately not split further, because they are sorted
		/// back to front and would switch type on almost every draw.
		/// (48o) The 47h diagnostic "Split Transparent Pass by Shader" is gone (one Transparent row).
		GpuPhase ClassifyWorld(RE::BSShader* a_shader)
		{
			switch (a_shader->shaderType.get()) {
			case RE::BSShader::Type::Sky:
				return GpuPhase::Sky;
			case RE::BSShader::Type::Water:
				return GpuPhase::Water;
			case RE::BSShader::Type::ImageSpace:
				return GpuPhase::Imagespace;
			default:
				return GpuPhase::Transparent;
			}
		}

		// ---------------------------------------------------------------------------------
		// Engine hooks owned by the timeline. Each one only brackets the original call with
		// a scope. The signatures were checked against SkyrimSE.exe 1.5.97 (and match the
		// ones FrameAnnotations uses for the same functions); the four integer registers are
		// forwarded untouched so a runtime whose variant takes more register arguments
		// still receives exactly what its caller passed.
		// ---------------------------------------------------------------------------------

		// One template instance per hooked function (the scope is the key), so each keeps
		// its own trampoline in `func`.
		template <GpuScope Scope>
		struct ScopedCall
		{
			static void thunk(uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4)
			{
				// (47p) VRS for soft effects: the window ends where the engine's image space starts.
				if constexpr (Scope == GpuScope::Imagespace)
					globals::features::variableRateShading.EndEffectsWindow();
				GpuPhaseScope scope(Scope);
				func(a1, a2, a3, a4);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using Main_RenderWaterEffects = ScopedCall<GpuScope::WaterPrep>;  // void()
		using Main_RenderDepth = ScopedCall<GpuScope::DepthPrepass>;      // void(bool, bool)
		/// The shadow mask (void(bool)) compares with the radius the lights' maps were drawn with.
		struct Main_RenderShadowmasks
		{
			static void thunk(uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4)
			{
				GpuPhaseScope scope(GpuScope::ShadowMask);
				LightShadowCache::SteadyScope steady;
				func(a1, a2, a3, a4);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		using Main_RenderImagespace = ScopedCall<GpuScope::Imagespace>;   // void(uint32_t)
		using MenuManager_DrawInterface = ScopedCall<GpuScope::UI>;       // void(MenuManager*)

		struct BSShadowDirectionalLight_RenderShadowmaps
		{
			static void thunk(RE::BSShadowLight* a_light, void* a2)
			{
				auto* timeline = GpuPhaseTimeline::GetSingleton();
				if (timeline->IsRecording())
					timeline->NoteDirectionalLight(a_light);
				GpuPhaseScope scope(GpuScope::ShadowSun);
				func(a_light, a2);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShadowFrustumLight_RenderShadowmaps
		{
			static void thunk(RE::BSShadowLight* a_light, void* a2)
			{
				GpuPhaseTimeline::GetSingleton()->NoteLocalShadowMap();
				GpuPhaseScope scope(GpuScope::ShadowLocal);
				if (!LightShadowCache::NeedsMap(a_light))
					return;
				GpuPhaseTimeline::LightWorkScope work(a_light, true, false);
				LightShadowCache::SteadyScope steady(a_light);
				func(a_light, a2);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShadowParabolicLight_RenderShadowmaps
		{
			static void thunk(RE::BSShadowLight* a_light, void* a2)
			{
				GpuPhaseTimeline::GetSingleton()->NoteLocalShadowMap();
				GpuPhaseScope scope(GpuScope::ShadowLocal);
				if (!LightShadowCache::NeedsMap(a_light))
					return;
				GpuPhaseTimeline::LightWorkScope work(a_light, false, false);
				LightShadowCache::SteadyScope steady(a_light);
				func(a_light, a2);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/// A light's scene walk: BSShadowFrustumLight / BSShadowParabolicLight::Cull (vfunc 0x09, SE 1.5.97 IDs 101612 / 101623), called once
		/// per light and frame by ID 100419, and by ID 51857 for the scene of a menu. The one hook on it; LightShadowCache decides how far the
		/// walk goes. Its fourth argument is a plain pointer in a register (ID 100419 passes null), its second the running light number the
		/// engine counts on.
		template <bool Spot>
		struct BSShadowLight_Cull
		{
			static void thunk(RE::BSShadowLight* a_light, uint32_t* a_lightNumber, uint32_t a_selected, void* a_objects)
			{
				GpuPhaseScope scope(GpuScope::ShadowCollect);
				GpuPhaseTimeline::LightWorkScope work(a_light, Spot, true);
				LightShadowCache::Collect(a_light, a_lightNumber, a_selected, a_objects,
					[](RE::BSShadowLight* a_l, uint32_t* a_n, uint32_t a_s, void* a_o) { func(a_l, a_n, a_s, a_o); });
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// ---------------------------------------------------------------------------------
		// (batch 37a) The three calls of BSShadowLight::RenderShadowmap (ID 100820) inside
		// BSShadowDirectionalLight::RenderShadowmaps (ID 101495), SE 1.5.97:
		//   +0x6F  god-ray (volumetric) maps, target 3, slice = cascade, flags 0x100
		//   +0xC6  sun cascades,              target 2, slice = cascade
		//   +0x12B character (focus) maps,    target 4
		// Each call clears one shadow map, submits every draw collected for it and writes its
		// light matrix. Bracketing the call bills the clear and the submit to the right row on
		// both clocks. Measurement only: the original always runs with its own arguments.
		// ---------------------------------------------------------------------------------
		enum class SliceKind
		{
			GodRay,
			Sun,
			Focus
		};

		GpuPhase SlicePhase(SliceKind a_kind, uint32_t a_slice)
		{
			const int i = static_cast<int>(std::min<uint32_t>(a_slice, 2u));
			switch (a_kind) {
			case SliceKind::GodRay:
				return static_cast<GpuPhase>(static_cast<int>(GpuPhase::ShadowGodRay1) + i);
			case SliceKind::Sun:
				return static_cast<GpuPhase>(static_cast<int>(GpuPhase::ShadowSun1) + i);
			default:
				return GpuPhase::ShadowFocus;
			}
		}

		template <SliceKind Kind>
		struct RenderShadowmapCall
		{
			static void thunk(RE::BSShadowLight* a_light, RE::BSShadowLight::ShadowmapDescriptor* a_desc, uintptr_t a3, uintptr_t a4)
			{
				// (45) Ray Tracing keeps the casters it covers out of the sun cascades only (CasterFilter.h).
				struct SunCascadeBracket
				{
					explicit SunCascadeBracket(int a_index)
					{
						RayTracingCasterFilter::SetInSunCascade(Kind == SliceKind::Sun);
						Batch39Engine::SetSunCascade(Kind == SliceKind::Sun ? a_index : -1);  // (47p)
					}
					~SunCascadeBracket()
					{
						RayTracingCasterFilter::SetInSunCascade(false);
						Batch39Engine::SetSunCascade(-1);
					}
				} sunCascade{ a_desc ? static_cast<int>(a_desc->shadowmapIndex) : -1 };
				auto* timeline = GpuPhaseTimeline::GetSingleton();
				if (!timeline->IsRecording() || !a_desc) {
					func(a_light, a_desc, a3, a4);
					return;
				}
				if constexpr (Kind == SliceKind::Focus)
					timeline->NoteFocusShadowMap();
				if constexpr (Kind == SliceKind::GodRay)
					timeline->NoteGodRayPass();
				timeline->PushPhase(GpuScope::ShadowSlice, SlicePhase(Kind, a_desc->shadowmapIndex));
				func(a_light, a_desc, a3, a4);
				timeline->Pop(GpuScope::ShadowSlice);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/// True if a_site is a rel32 CALL to a_target (the bytes about to be patched).
		bool IsCallTo(uintptr_t a_site, uintptr_t a_target)
		{
			const auto* p = reinterpret_cast<const uint8_t*>(a_site);
			if (p[0] != 0xE8)
				return false;
			int32_t rel = 0;
			std::memcpy(&rel, p + 1, sizeof(rel));
			return a_site + 5 + static_cast<intptr_t>(rel) == a_target;
		}

		int64_t QpcNow()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}

		double QpcToMs()
		{
			static const double toMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
			}();
			return toMs;
		}
	}

	void GpuPhaseTimeline::InstallHooks()
	{
		// Whole-function detours on functions this repo already hooks the same way
		// (FrameAnnotations, Upscaling); MS Detours chains with those when both are on.
		stl::detour_thunk<Main_RenderWaterEffects>(REL::RelocationID(35561, 36560));
		stl::detour_thunk<Main_RenderDepth>(REL::RelocationID(100421, 107139));
		stl::detour_thunk<Main_RenderShadowmasks>(REL::RelocationID(100422, 107140));
		stl::detour_thunk<Main_RenderImagespace>(REL::RelocationID(100430, 107148));
		stl::detour_thunk<MenuManager_DrawInterface>(REL::RelocationID(79947, 82084));

		stl::write_vfunc<0xA, BSShadowDirectionalLight_RenderShadowmaps>(RE::VTABLE_BSShadowDirectionalLight[0]);
		stl::write_vfunc<0xA, BSShadowFrustumLight_RenderShadowmaps>(RE::VTABLE_BSShadowFrustumLight[0]);
		stl::write_vfunc<0xA, BSShadowParabolicLight_RenderShadowmaps>(RE::VTABLE_BSShadowParabolicLight[0]);

		// The scene walks, on the one version they were read off, while the slots still hold the engine's own functions.
		const char* walksTaken = nullptr;
		if (!REL::Module::IsVR() && REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97) {
			const auto slot = [](REL::VariantID a_table) { return reinterpret_cast<const uintptr_t*>(a_table.address())[0x9]; };
			if (slot(RE::VTABLE_BSShadowFrustumLight[0]) == REL::ID(101612).address() && slot(RE::VTABLE_BSShadowParabolicLight[0]) == REL::ID(101623).address()) {
				stl::write_vfunc<0x9, BSShadowLight_Cull<true>>(RE::VTABLE_BSShadowFrustumLight[0]);
				stl::write_vfunc<0x9, BSShadowLight_Cull<false>>(RE::VTABLE_BSShadowParabolicLight[0]);
				GetSingleton()->lightCollectHooks = true;
			} else {
				walksTaken = "the lights' scene walk is hooked by another plugin";
				logger::warn("[GpuPhaseTimeline] The lights' scene walk is hooked by something else; its time is not measured");
			}
		}
		LightShadowCache::InstallHooks(walksTaken);

		// (batch 37a) Per-shadow-map brackets. The offsets were read off SkyrimSE.exe 1.5.97
		// only, so anything else keeps the per-draw classification (same rows, but the clear
		// before a map's first draw is billed to the map before it).
		bool sliceHooks = false;
		if (REL::Module::IsSE()) {
			const uintptr_t body = REL::ID(101495).address();
			const uintptr_t target = REL::ID(100820).address();
			const uintptr_t godRay = body + 0x6F, sun = body + 0xC6, focus = body + 0x12B;
			if (IsCallTo(godRay, target) && IsCallTo(sun, target) && IsCallTo(focus, target)) {
				stl::write_thunk_call<RenderShadowmapCall<SliceKind::GodRay>>(godRay);
				stl::write_thunk_call<RenderShadowmapCall<SliceKind::Sun>>(sun);
				stl::write_thunk_call<RenderShadowmapCall<SliceKind::Focus>>(focus);
				sliceHooks = true;
			} else {
				logger::warn("[GpuPhaseTimeline] RenderShadowmap call sites do not match SE 1.5.97; per-shadow-map brackets off");
			}
		}
		GetSingleton()->SetSliceHooksInstalled(sliceHooks);

		logger::info("[GpuPhaseTimeline] Installed hooks");
	}

	GpuPhaseTimeline* GpuPhaseTimeline::GetSingleton()
	{
		static GpuPhaseTimeline singleton;
		return &singleton;
	}

	bool GpuPhaseTimeline::OverlayWantsTimings() const
	{
		return globals::d3d::device && globals::d3d::context && DetailTiming::Wanted(DetailTiming::Kind::Tables);
	}

	bool GpuPhaseTimeline::EnsureDisjoint(FrameSlot& a_slot) const
	{
		if (a_slot.disjointBegin && a_slot.disjointEnd)
			return true;
		auto device = globals::d3d::device;
		if (!device)
			return false;
		D3D11_QUERY_DESC desc{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
		if (!a_slot.disjointBegin && FAILED(device->CreateQuery(&desc, a_slot.disjointBegin.put())))
			return false;
		if (!a_slot.disjointEnd && FAILED(device->CreateQuery(&desc, a_slot.disjointEnd.put())))
			return false;
		return true;
	}

	bool GpuPhaseTimeline::EnsureStamp(FrameSlot& a_slot, int a_index) const
	{
		if (a_index < 0 || a_index >= kMaxTimestamps)
			return false;
		if (a_slot.phases.size() < static_cast<size_t>(kMaxTimestamps)) {
			a_slot.phases.resize(kMaxTimestamps, GpuPhase::Untracked);
			a_slot.stamps.reserve(kMaxTimestamps);
		}
		// Created on first use and kept: a frame only ever pays for as many queries as the
		// busiest frame so far needed.
		while (static_cast<int>(a_slot.stamps.size()) <= a_index) {
			auto device = globals::d3d::device;
			if (!device)
				return false;
			D3D11_QUERY_DESC desc{ D3D11_QUERY_TIMESTAMP, 0 };
			winrt::com_ptr<ID3D11Query> query;
			if (FAILED(device->CreateQuery(&desc, query.put())))
				return false;
			a_slot.stamps.push_back(std::move(query));
		}
		return true;
	}

	bool GpuPhaseTimeline::EnsureStats(int a_index)
	{
		if (a_index < 0 || a_index >= kMaxStats || FAILED(statsCreateError))
			return false;
		if (statsPhases.size() < static_cast<size_t>(kMaxStats)) {
			statsPhases.resize(kMaxStats, GpuPhase::Untracked);
			statsPool.reserve(kMaxStats);
		}
		while (static_cast<int>(statsPool.size()) <= a_index) {
			auto device = globals::d3d::device;
			if (!device)
				return false;
			D3D11_QUERY_DESC desc{ D3D11_QUERY_PIPELINE_STATISTICS, 0 };
			winrt::com_ptr<ID3D11Query> query;
			if (const HRESULT hr = device->CreateQuery(&desc, query.put()); FAILED(hr)) {
				statsCreateError = hr;
				logger::warn("[GpuPhaseTimeline] Opaque pixel counts off: CreateQuery(PIPELINE_STATISTICS) failed (hr {:#010x})", static_cast<uint32_t>(hr));
				SetPixelStatus(std::format("off: creating the pixel-count query failed (hr {:#010x})", static_cast<uint32_t>(hr)));
				return false;
			}
			statsPool.push_back(std::move(query));
		}
		return true;
	}

	void GpuPhaseTimeline::SwitchStats(FrameSlot& a_slot, GpuPhase a_phase)
	{
		// (perf-matsplit) Pixel-count frames only: one pipeline-statistics query per stretch of an opaque row.
		// Never more than one open at a time; the timestamps' disjoint windows are another query type.
		auto context = globals::d3d::context;
		if (a_slot.statsOpen) {
			context->End(statsPool[a_slot.statsCount - 1].get());
			a_slot.statsOpen = false;
		}
		if (!IsOpaquePhase(a_phase) || a_slot.statsTruncated)
			return;
		if (a_slot.statsCount >= kMaxStats || !EnsureStats(a_slot.statsCount)) {
			a_slot.statsTruncated = true;
			return;
		}
		context->Begin(statsPool[a_slot.statsCount].get());
		statsPhases[a_slot.statsCount] = a_phase;
		++a_slot.statsCount;
		a_slot.statsOpen = true;
	}

	void GpuPhaseTimeline::SetSplitStatus(std::string a_status)
	{
		if (report.splitStatus == a_status)
			return;
		logger::info("[GpuPhaseTimeline] Opaque material split: {}", a_status);
		report.splitStatus = std::move(a_status);
	}

	void GpuPhaseTimeline::SetPixelStatus(std::string a_status)
	{
		if (report.pixelStatus == a_status)
			return;
		logger::info("[GpuPhaseTimeline] Opaque pixel counts: {}", a_status);
		report.pixelStatus = std::move(a_status);
	}

	void GpuPhaseTimeline::SetPixelCounts(bool a_on)
	{
		if (pixelCountsOn == a_on)
			return;
		pixelCountsOn = a_on;
		reseedPixels = true;
		report.hasPixelSample = false;
		report.psInvocations.fill(0.0f);
		report.lastPsInvocations.fill(0.0f);
		if (a_on)
			SetPixelStatus(FAILED(statsCreateError) ?
			                   std::format("off: creating the pixel-count query failed (hr {:#010x})", static_cast<uint32_t>(statsCreateError)) :
			                   std::string("waiting for the first pixel-count frame"));
		else
			SetPixelStatus(kPixelCountsOffStatus);
	}

	void GpuPhaseTimeline::AdvancePixelMark(bool a_statsFrame)
	{
		// The queries' GPU cost lands in the frame that issues them; its CPU-side frame time (Present to Present,
		// the GPU queue running behind) can show it up to kPixelLagFrames later. All of them are marked.
		if (a_statsFrame)
			framesSinceStats = 0;
		else if (framesSinceStats <= kPixelLagFrames)
			++framesSinceStats;
		pixelMark = framesSinceStats == 0 ? uint8_t{ 1 } : (framesSinceStats <= kPixelLagFrames ? uint8_t{ 2 } : uint8_t{ 0 });
	}

	void GpuPhaseTimeline::Reset()
	{
		for (auto& slot : slots) {
			slot.disjointBegin = nullptr;
			slot.disjointEnd = nullptr;
			slot.stamps.clear();
			slot.phases.clear();
			slot.count = 0;
			slot.pending = false;
			slot.truncated = false;
			slot.statsCount = 0;
			slot.statsFrame = false;
			slot.statsOpen = false;
			slot.statsTruncated = false;
		}
		statsPool.clear();
		statsPhases.clear();
		recordedFrames = 0;
		frameReplayedOpaqueDraws = 0;
		reseedPixels = true;
		statsCreateError = S_OK;
		writeSlot = 0;
		frameActive = false;
		gpuAverage.Restart();
		frameAverage.Restart();
		queryDevice = nullptr;
		depth = 0;
		overflowDepth = 0;
		current = GpuPhase::Untracked;
		frameDraws.fill(0);
		frameUntrackedTypes.fill(0);
		frameCpuTicks.fill(0);
		lastSwitchTicks = 0;
		frameShadow = {};
		report = {};
	}

	void GpuPhaseTimeline::SwitchTo(GpuPhase a_phase)
	{
		if (a_phase == current)
			return;
		// (batch 37a) CPU side: the render thread's wall time since the last switch belongs to
		// the stage that was active, the same exclusive rule as the GPU timestamps.
		const int64_t now = QpcNow();
		frameCpuTicks[static_cast<size_t>(current)] += now - lastSwitchTicks;
		lastSwitchTicks = now;
		current = a_phase;

		auto& slot = slots[writeSlot];
		if (slot.statsFrame)
			SwitchStats(slot, a_phase);
		if (slot.truncated)
			return;
		// The last index is reserved for EndFrame's closing timestamp.
		if (slot.count >= kMaxTimestamps - 1 || !EnsureStamp(slot, slot.count)) {
			slot.truncated = true;
			return;
		}
		globals::d3d::context->End(slot.stamps[slot.count].get());
		slot.phases[slot.count] = a_phase;
		++slot.count;
	}

	void GpuPhaseTimeline::Push(GpuScope a_scope)
	{
		// (44f) The engine CPU split follows the same scopes, whether or not this timeline records.
		EngineTiming::OnPhasePush(static_cast<int>(a_scope));
		if (!frameActive)
			return;
		if (depth >= kMaxDepth) {
			++overflowDepth;
			return;
		}
		const GpuPhase phase = InitialPhase(a_scope);
		stack[depth++] = StackEntry{ a_scope, phase };
		SwitchTo(phase);
	}

	void GpuPhaseTimeline::PushPhase(GpuScope a_scope, GpuPhase a_phase)
	{
		EngineTiming::OnPhasePush(static_cast<int>(a_scope));
		if (!frameActive)
			return;
		if (depth >= kMaxDepth) {
			++overflowDepth;
			return;
		}
		stack[depth++] = StackEntry{ a_scope, a_phase };
		SwitchTo(a_phase);
	}

	void GpuPhaseTimeline::NoteDirectionalLight(void* a_light)
	{
		// Plain reads of the light the engine is about to render. SE/AE layout only: VR's
		// descriptor array differs and is not read.
		if (!a_light || REL::Module::IsVR())
			return;
		auto* light = static_cast<RE::BSShadowDirectionalLight*>(a_light);
		ShadowInfo& s = frameShadow;
		s.valid = true;
		s.sunCascades = light->shadowMapCount;
		s.drawFocusShadows = *reinterpret_cast<const bool*>(reinterpret_cast<const uint8_t*>(light) + 0x558);
		const auto& dir = light->GetShadowDirectionalLightRuntimeData();
		const auto& descs = light->GetRuntimeData().shadowmapDescriptors;
		for (uint32_t i = 0; i < 3; ++i) {
			s.startSplit[i] = dir.startSplitDistances[i];
			s.endSplit[i] = dir.endSplitDistances[i];
			if (i < descs.size() && i < s.sunCascades) {
				const auto& d = descs[i];
				float upt = 0.0f;
				std::memcpy(&upt, &d.unitsPerTexel, sizeof(upt));  // a float in 1.5.97 (reset to 1.0f)
				s.unitsPerTexel[i] = upt;
				std::memcpy(s.port[i], &d.port, sizeof(s.port[i]));  // left, right, top, bottom (protected in NiRect)
			}
		}
	}

	GpuPhaseTimeline::LightWorkScope::LightWorkScope(RE::BSShadowLight* a_light, bool a_spot, bool a_collect) :
		work(nullptr), start(0), collect(a_collect)
	{
		auto* timeline = GetSingleton();
		auto& lights = timeline->frameLights;
		size_t i = 0;
		while (i < timeline->frameLightCount && lights[i].light != a_light)
			++i;
		if (i == lights.size())
			return;
		if (i == timeline->frameLightCount) {
			++timeline->frameLightCount;
			const auto* source = a_light ? a_light->light.get() : nullptr;
			const auto* reference = source ? source->GetUserData() : nullptr;
			lights[i] = { a_light, reference ? reference->GetFormID() : 0u, a_spot };
		}
		work = &lights[i];
		(collect ? timeline->lightWalked : timeline->lightWork) = work;
		start = QpcNow();
	}

	GpuPhaseTimeline::LightWorkScope::~LightWorkScope()
	{
		if (!work)
			return;
		(collect ? work->collectMs : work->drawMs) += static_cast<float>(static_cast<double>(QpcNow() - start) * QpcToMs());
		(collect ? GetSingleton()->lightWalked : GetSingleton()->lightWork) = nullptr;
	}

	void GpuPhaseTimeline::NoteLightCheck(float a_ms, bool a_kept)
	{
		if (!lightWalked)
			return;
		lightWalked->checkMs += a_ms;
		lightWalked->kept = a_kept;
	}

	double GpuPhaseTimeline::LightWindowSeconds() const
	{
		return lightWindowStart ? static_cast<double>(QpcNow() - lightWindowStart) * QpcToMs() * 0.001 : 0.0;
	}

	void GpuPhaseTimeline::RollLightWindow()
	{
		const auto* player = RE::PlayerCharacter::GetSingleton();
		const auto* cell = player ? player->GetParentCell() : nullptr;
		const void* place = !cell ? nullptr : cell->IsInteriorCell() ? static_cast<const void*>(cell) : static_cast<const void*>(player->GetWorldspace());
		const bool moved = place && place != lightWindowPlace;
		if (moved || LightWindowSeconds() >= LightShadowWindow::kSeconds) {
			if (lightWindowStart && lightWindow.Frames()) {
				logger::info("[LightShadows] {}{}", lightWindow.Describe(lightWindowScene, LightWindowSeconds()), lightCollectHooks ? "" : " (collect not measured)");
				if (const auto text = LightShadowCache::TakeWindowText(); !text.empty())
					logger::info("[LightShadows] {}", text);
			}
			lightWindow.Clear();
			lightWindowStart = QpcNow();
		}
		if (moved) {
			lightWindowPlace = place;
			lightWindowScene = FrameTrace::LocationTag(FrameTrace::CurrentLocation());
		}
		if (frameLightCount) {
			lightWindow.Add(frameLights.data(), frameLightCount);
			frameLightCount = 0;
		}
	}

	void GpuPhaseTimeline::Pop(GpuScope a_scope)
	{
		EngineTiming::OnPhasePop(static_cast<int>(a_scope));
		if (!frameActive)
			return;
		if (overflowDepth > 0) {
			--overflowDepth;
			return;
		}
		for (int i = depth - 1; i >= 0; --i) {
			if (stack[i].scope == a_scope) {
				depth = i;
				SwitchTo(depth > 0 ? stack[depth - 1].phase : GpuPhase::Untracked);
				return;
			}
		}
	}

	GpuPhase GpuPhaseTimeline::ClassifyDirectionalShadowDraw() const
	{
		// (batch 37a) The shadow map this draw renders into, read off the engine's render
		// target state: target 3 = god-ray maps, 2 = sun cascades (slice = cascade, 0 nearest),
		// 4 = character maps. Where the per-map call-site hooks are installed they push the
		// same phase first, and this is not consulted.
		auto shadowState = globals::game::shadowState;
		if (!shadowState)
			return GpuPhase::ShadowOther;
		GET_INSTANCE_MEMBER(depthStencil, shadowState)
		GET_INSTANCE_MEMBER(depthStencilSlice, shadowState)
		const uint32_t slice = std::min<uint32_t>(static_cast<uint32_t>(depthStencilSlice), 2u);
		switch (static_cast<int>(depthStencil)) {
		case RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM:
			return static_cast<GpuPhase>(static_cast<int>(GpuPhase::ShadowGodRay1) + slice);
		case RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM:
			return static_cast<GpuPhase>(static_cast<int>(GpuPhase::ShadowSun1) + slice);
		case RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS:
			return GpuPhase::ShadowFocus;
		default:
			return GpuPhase::ShadowOther;
		}
	}

	void GpuPhaseTimeline::OnDrawActive(RE::BSShader* a_shader, uint32_t a_vertexDescriptor, uint32_t a_pixelDescriptor)
	{
		// Same counting rule as the overlay's CPU draw-call table: a draw with a BSShader.
		if (!a_shader)
			return;

		if (overflowDepth == 0 && depth > 0) {
			auto& top = stack[depth - 1];
			switch (top.scope) {
			case GpuScope::ShadowSun:
				top.phase = ClassifyDirectionalShadowDraw();
				break;
			case GpuScope::Opaque:
				top.phase = ClassifyOpaque(a_shader, a_vertexDescriptor, a_pixelDescriptor);
				break;
			case GpuScope::World:
				top.phase = ClassifyWorld(a_shader);
				break;
			case GpuScope::DepthPrepass:
				top.phase = ClassifyDepth(a_shader, a_vertexDescriptor, a_pixelDescriptor);
				break;
			case GpuScope::Reflections:
				top.phase = ClassifyReflection(a_shader, a_vertexDescriptor, a_pixelDescriptor);
				break;
			case GpuScope::CsPasses:
				// (perf-matsplit) Engine draws inside one of our timed passes that is nested in the opaque
				// pass. Terrain Blending queues every landscape draw of the G-buffer pass (and the objects
				// blended into the ground) and replays them at the end of the pass inside its GpuPassTimers
				// interval, so before this they were all billed to "Timed passes" and the Terrain row stayed
				// empty. They are the engine's opaque work: billed to the opaque rows like any other draw.
				// The interval's own setup (no draws) stays in "Timed passes"; the GPU Passes table's
				// Terrain Blending row still times the whole interval, replayed draws included.
				if (depth >= 2 && stack[depth - 2].scope == GpuScope::Opaque) {
					top.phase = ClassifyOpaque(a_shader, a_vertexDescriptor, a_pixelDescriptor);
					++frameReplayedOpaqueDraws;
				}
				break;
			default:
				break;
			}
			SwitchTo(top.phase);
		}

		++frameDraws[static_cast<size_t>(current)];
		if (current == GpuPhase::Untracked) {
			const auto type = static_cast<size_t>(a_shader->shaderType.get());
			if (type < kShaderTypeCount)
				++frameUntrackedTypes[type];
		}
	}

	void GpuPhaseTimeline::Prewarm(int a_queries)
	{
		if (!globals::d3d::device)
			return;
		if (queryDevice != globals::d3d::device) {
			Reset();
			queryDevice = globals::d3d::device;
		}
		for (auto& slot : slots) {
			if (!EnsureDisjoint(slot))
				return;
			const int have = static_cast<int>(slot.stamps.size());
			if (have >= kPrewarmTimestamps)
				continue;
			EnsureStamp(slot, std::min(have + a_queries, kPrewarmTimestamps) - 1);
			return;
		}
	}

	void GpuPhaseTimeline::BeginFrame()
	{
		RollLightWindow();
		if (!OverlayWantsTimings()) {
			// Whatever is still in the ring describes a moment that is long gone by the time
			// the table is opened again; start over from fresh frames.
			frameActive = false;
			gpuAverage.Restart();
			frameAverage.Restart();
			reseedPixels = true;
			recordedFrames = 0;
			AdvancePixelMark(false);
			for (auto& slot : slots)
				slot.pending = false;
			if (report.splitStatus.starts_with("running"))
				SetSplitStatus("off: the overlay's detail tables are not shown, and no F7 trace or F12 save is being measured");
			wasOff = true;
			if (GpuPassTimers::GetSingleton()->Prewarm(kPrewarmPerFrame))
				Prewarm(kPrewarmPerFrame);
			return;
		}
		if (wasOff) {
			// (54h) The last values are from before the pause; until the first results are back there is no sample.
			wasOff = false;
			report.hasSample = false;
			report.hasCpuSample = false;
			report.hasPixelSample = false;
		}

		// Queries belong to the device that created them.
		if (queryDevice != globals::d3d::device) {
			Reset();
			queryDevice = globals::d3d::device;
		}

		Collect();

		auto& slot = slots[writeSlot];
		slot.pending = false;  // never arrived within the ring: dropped, not waited for
		slot.count = 0;
		slot.truncated = false;
		// (perf-matsplit) Pixel counts on one frame in kStatsEveryNthFrame (the first one after the table opens included),
		// only while the overlay's opt-in checkbox is on (review M-1).
		slot.statsFrame = pixelCountsOn && SUCCEEDED(statsCreateError) && (recordedFrames % kStatsEveryNthFrame) == 0;
		AdvancePixelMark(slot.statsFrame);
		slot.statsCount = 0;
		slot.statsOpen = false;
		slot.statsTruncated = false;
		++recordedFrames;
		frameReplayedOpaqueDraws = 0;
		depth = 0;
		overflowDepth = 0;
		current = GpuPhase::Untracked;
		frameDraws.fill(0);
		frameUntrackedTypes.fill(0);
		frameCpuTicks.fill(0);
		lastSwitchTicks = QpcNow();
		frameShadow = {};

		// The opening timestamp gets a degenerate disjoint window, which must not nest inside
		// one of GpuPassTimers'. Nothing of ours is mid-pass at Present; skip the frame if so.
		if (GpuPassTimers::GetSingleton()->HasOpenInterval())
			return;
		if (!EnsureDisjoint(slot) || !EnsureStamp(slot, 0))
			return;

		auto context = globals::d3d::context;
		context->Begin(slot.disjointBegin.get());
		context->End(slot.stamps[0].get());
		context->End(slot.disjointBegin.get());
		slot.phases[0] = GpuPhase::Untracked;
		slot.count = 1;
		frameActive = true;
		SetSplitStatus(std::format("running: {} opaque rows by material, timestamp at every row change (up to {} per frame)",
			std::size(kOpaquePhaseRows), kMaxTimestamps));
	}

	void GpuPhaseTimeline::EndFrame()
	{
		lastFrameRecorded = frameActive;
		if (!frameActive)
			return;
		frameActive = false;

		auto& slot = slots[writeSlot];
		if (slot.statsOpen) {
			globals::d3d::context->End(statsPool[slot.statsCount - 1].get());
			slot.statsOpen = false;
		}
		const float take = frameAverage.Take();
		{
			const float v = static_cast<float>(frameReplayedOpaqueDraws);
			report.replayedOpaqueDraws = report.replayedOpaqueDraws * (1.0f - take) + v * take;
			report.lastReplayedOpaqueDraws = v;
		}
		if (slot.truncated) {
			++report.droppedFrames;
		} else if (!GpuPassTimers::GetSingleton()->HasOpenInterval() && EnsureStamp(slot, slot.count)) {
			auto context = globals::d3d::context;
			context->Begin(slot.disjointEnd.get());
			context->End(slot.stamps[slot.count].get());
			context->End(slot.disjointEnd.get());
			slot.phases[slot.count] = current;
			++slot.count;
			slot.pending = true;
		}

		// Draw counts and CPU times are known now; the GPU times arrive a few frames later.
		{
			const int64_t now = QpcNow();
			frameCpuTicks[static_cast<size_t>(current)] += now - lastSwitchTicks;
			lastSwitchTicks = now;
		}
		const double toMs = QpcToMs();
		for (size_t i = 0; i < kPhaseCount; ++i) {
			const float v = static_cast<float>(frameDraws[i]);
			report.draws[i] = report.draws[i] * (1.0f - take) + v * take;
			report.lastDraws[i] = v;
			const float c = static_cast<float>(static_cast<double>(frameCpuTicks[i]) * toMs);
			report.cpuMs[i] = report.cpuMs[i] * (1.0f - take) + c * take;
			report.lastCpuMs[i] = c;
		}
		report.hasCpuSample = true;
		frameShadow.sliceHooks = sliceHooksInstalled;
		report.shadow = frameShadow;
		for (size_t i = 0; i < kShaderTypeCount; ++i) {
			const float v = static_cast<float>(frameUntrackedTypes[i]);
			report.lastUntrackedDrawsByType[i] = frameUntrackedTypes[i];
			report.untrackedDrawsByType[i] = report.untrackedDrawsByType[i] * (1.0f - take) + v * take;
		}

		writeSlot = (writeSlot + 1) % kFramesInFlight;
		depth = 0;
		overflowDepth = 0;
		current = GpuPhase::Untracked;
	}

	GpuPhaseTimeline::SlotStatus GpuPhaseTimeline::TryRead(FrameSlot& a_slot, std::array<double, kPhaseCount>& a_outMs, double& a_outTotalMs)
	{
		auto context = globals::d3d::context;
		if (!context || a_slot.count < 2)
			return SlotStatus::Invalid;

		const auto poll = [context](ID3D11Query* a_query, void* a_out, UINT a_size) {
			return context->GetData(a_query, a_out, a_size, D3D11_ASYNC_GETDATA_DONOTFLUSH);
		};

		// The closing window was issued last, so it is the one to ask first: if it is not
		// back yet, nothing before it needs polling this frame.
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT endData{}, beginData{};
		HRESULT hr = poll(a_slot.disjointEnd.get(), &endData, sizeof(endData));
		if (hr == S_FALSE)
			return SlotStatus::NotReady;
		if (FAILED(hr))
			return SlotStatus::Invalid;
		hr = poll(a_slot.disjointBegin.get(), &beginData, sizeof(beginData));
		if (hr == S_FALSE)
			return SlotStatus::NotReady;
		if (FAILED(hr))
			return SlotStatus::Invalid;
		if (beginData.Disjoint || endData.Disjoint || beginData.Frequency == 0 || beginData.Frequency != endData.Frequency)
			return SlotStatus::Invalid;

		scratchTicks.resize(a_slot.count);
		for (int i = 0; i < a_slot.count; ++i) {
			hr = poll(a_slot.stamps[i].get(), &scratchTicks[i], sizeof(UINT64));
			if (hr == S_FALSE)
				return SlotStatus::NotReady;
			if (FAILED(hr))
				return SlotStatus::Invalid;
		}

		const double toMs = 1000.0 / static_cast<double>(beginData.Frequency);
		a_outMs.fill(0.0);
		for (int i = 0; i + 1 < a_slot.count; ++i) {
			if (scratchTicks[i + 1] < scratchTicks[i])
				return SlotStatus::Invalid;
			a_outMs[static_cast<size_t>(a_slot.phases[i])] += static_cast<double>(scratchTicks[i + 1] - scratchTicks[i]) * toMs;
		}
		a_outTotalMs = static_cast<double>(scratchTicks[a_slot.count - 1] - scratchTicks[0]) * toMs;
		if (a_outTotalMs < kMinPlausibleMs || a_outTotalMs > kMaxPlausibleMs)
			return SlotStatus::Invalid;
		return SlotStatus::Ready;
	}

	GpuPhaseTimeline::SlotStatus GpuPhaseTimeline::TryReadStats(FrameSlot& a_slot, std::array<double, kPhaseCount>& a_outPixels)
	{
		auto context = globals::d3d::context;
		if (!context)
			return SlotStatus::Invalid;
		a_outPixels.fill(0.0);
		for (int i = 0; i < a_slot.statsCount; ++i) {
			D3D11_QUERY_DATA_PIPELINE_STATISTICS data{};
			const HRESULT hr = context->GetData(statsPool[i].get(), &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (hr == S_FALSE)
				return SlotStatus::NotReady;
			if (FAILED(hr))
				return SlotStatus::Invalid;
			a_outPixels[static_cast<size_t>(statsPhases[i])] += static_cast<double>(data.PSInvocations);
		}
		return SlotStatus::Ready;
	}

	void GpuPhaseTimeline::Collect()
	{
		std::array<double, kPhaseCount> sampleMs{};
		std::array<double, kPhaseCount> samplePixels{};
		// Oldest first, so the smoothing sees frames in order.
		for (int age = 0; age < kFramesInFlight; ++age) {
			auto& slot = slots[(writeSlot + age) % kFramesInFlight];
			if (!slot.pending)
				continue;

			double totalMs = 0.0;
			const SlotStatus status = TryRead(slot, sampleMs, totalMs);
			if (status == SlotStatus::NotReady)
				continue;
			if (slot.statsFrame && status == SlotStatus::Ready) {
				// (perf-matsplit) The pixel counts of this frame; its times are left out (see kStatsEveryNthFrame).
				const SlotStatus stats = TryReadStats(slot, samplePixels);
				if (stats == SlotStatus::NotReady)
					continue;
				slot.pending = false;
				if (stats == SlotStatus::Ready && slot.statsCount > 0 && pixelCountsOn) {  // switched off since: dropped
					constexpr float kPixelOld = 0.7f, kPixelNew = 0.3f;  // one sample per 16 frames: a faster blend
					for (size_t i = 0; i < kPhaseCount; ++i) {
						const float v = static_cast<float>(samplePixels[i]);
						report.psInvocations[i] = reseedPixels ? v : report.psInvocations[i] * kPixelOld + v * kPixelNew;
						report.lastPsInvocations[i] = v;
					}
					reseedPixels = false;
					report.hasPixelSample = true;
					SetPixelStatus(slot.statsTruncated ?
					                   std::format("running, partial: more than {} opaque row changes in a frame", kMaxStats) :
					                   std::format("running: pixel-shader invocations per opaque row, every {}th frame (its times not used)", kStatsEveryNthFrame));
				} else if (stats == SlotStatus::Invalid) {
					SetPixelStatus("off: reading the pixel-count queries failed");
				}
				continue;
			}
			slot.pending = false;
			if (status == SlotStatus::Invalid)
				continue;

			// The same linear smoothing on every row and on the total keeps the rows adding
			// up to the total after smoothing, not just per raw frame.
			const float take = gpuAverage.Take();
			for (size_t i = 0; i < kPhaseCount; ++i) {
				const float v = static_cast<float>(sampleMs[i]);
				report.ms[i] = report.ms[i] * (1.0f - take) + v * take;
				report.lastMs[i] = v;
			}
			const float total = static_cast<float>(totalMs);
			const float stamps = static_cast<float>(slot.count);
			report.totalMs = report.totalMs * (1.0f - take) + total * take;
			report.timestampsPerFrame = report.timestampsPerFrame * (1.0f - take) + stamps * take;
			report.hasSample = true;
			report.sampleTick = std::chrono::steady_clock::now().time_since_epoch().count();
		}
	}
}
