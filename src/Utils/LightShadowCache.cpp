#include "Utils/LightShadowCache.h"

#include "Features/RayTracing/SceneCoreEngine.h"
#include "Features/RayTracing/SceneSnapshot.h"
#include "Globals.h"
#include "Utils/Batch39Engine.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/GpuPhaseTimeline.h"
#include "Utils/LightCensus.h"
#include "Utils/LightShadowFlow.h"
#include "Utils/LightShadowGpu.h"
#include "Utils/LightShadowScene.h"
#include "Utils/LightShadowSteady.h"
#include "Utils/SteadyLight.h"

#include <nlohmann/json.hpp>

namespace LightShadowCache
{
	namespace
	{
		using namespace LightShadow;

		// ---- the layouts of LightShadowScene.h, where the engine headers name them ------------------------------------------------------------

		static_assert(offsetof(RE::BSLightingShaderMaterialBase, texCoordOffset) == 0x0C && offsetof(RE::BSLightingShaderMaterialBase, texCoordScale) == 0x1C &&
					  offsetof(RE::BSLightingShaderMaterialBase, diffuseTexture) == 0x48 && offsetof(RE::BSLightingShaderMaterialBase, textureClampMode) == 0x70 &&
					  offsetof(RE::BSLightingShaderMaterialBase, materialAlpha) == 0x80);
		static_assert(offsetof(RE::BSShaderProperty, flags) == 0x38 && offsetof(RE::BSShaderProperty, fadeNode) == 0x60 && offsetof(RE::BSShaderProperty, effectData) == 0x68 &&
					  offsetof(RE::BSShaderProperty, lightData) == 0x70 && offsetof(RE::BSShaderProperty, material) == 0x78);
		static_assert(offsetof(RE::BSShaderPropertyLightData, unk1C) == 0x1C && offsetof(RE::NiAlphaProperty, alphaFlags) == 0x30 && offsetof(RE::NiAlphaProperty, alphaThreshold) == 0x32);
		static_assert(offsetof(RE::NiSourceTexture, rendererTexture) == 0x48 && offsetof(RE::BSGraphics::Texture, texture) == 0x00);
		static_assert(offsetof(RE::BSGraphics::TriShape, vertexBuffer) == 0x00 && offsetof(RE::BSGraphics::TriShape, indexBuffer) == 0x08 &&
					  offsetof(RE::BSGraphics::TriShape, vertexDesc) == 0x10 && offsetof(RE::BSGraphics::TriShape, rawVertexData) == 0x20);
		static_assert(offsetof(RE::NiRTTI, baseRTTI) == 0x08 && offsetof(RE::TESForm, formID) == 0x14 && offsetof(RE::TESForm, formType) == 0x1A &&
					  static_cast<int>(RE::FormType::ActorCharacter) == 62);
		static_assert(offsetof(RE::BSMultiBoundAABB, center) == 0x1C && offsetof(RE::BSMultiBoundAABB, size) == 0x2C);

		double Seconds()
		{
			static const double toSeconds = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return 1.0 / static_cast<double>(f.QuadPart);
			}();
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return static_cast<double>(t.QuadPart) * toSeconds;
		}

		// ---- the lights ------------------------------------------------------------------------------------------------------------------------

		/// Everything a light's map depends on besides the objects (compared bytewise; made in zeroed memory).
		struct ViewKey
		{
			float world[13];    ///< the shadow camera's transform
			float frustum[7];
			float radius;
			float bias;
			float planes[28];   ///< the walk's own clip planes, if it has any
			std::uint32_t maps;
			std::uint32_t strict;
			std::uint64_t rooms;  ///< what a portal-strict light sees through the doors
		};
		/// A light's steady position and radius in this frame.
		struct Steady
		{
			Util::SteadyLight::HeldRadius held;
			bool known = false;
			bool pinned = false;  ///< it stands at its rest point
			bool spot = false;
			std::uint32_t reference = 0;         ///< the placed light's form ID (0: none), to name it by
			RE::NiPointer<RE::NiLight> niLight;  ///< held: no other light can come to its address, so the same address is the same light
			RE::NiPoint3 position;
			float radius = 0.0f;
		};
		using Lights = Flow<EngineScene, ViewKey, MapGpu, Steady>;
		/// A light's name in the log and the overlay.
		std::string NameOf(const Steady& a_steady) { return std::format("{:08X} {}", a_steady.reference, a_steady.spot ? "spot" : "point"); }
		Lights& g_flow = *new Lights;  // never destroyed: it holds objects of the game and of D3D, which are gone first when the game ends
		std::string g_notRunning = "the game's code was not looked at yet";  ///< why nothing is kept; empty: installed

		const RE::BSGraphics::DepthStencilData* EngineMaps()
		{
			auto* renderer = globals::game::renderer;
			return renderer ? &renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS] : nullptr;
		}

		const void* Place()
		{
			const auto* player = RE::PlayerCharacter::GetSingleton();
			const auto* cell = player ? player->GetParentCell() : nullptr;
			return !cell ? nullptr : cell->IsInteriorCell() ? static_cast<const void*>(cell) : static_cast<const void*>(player->GetWorldspace());
		}

		Lights::LightId IdOf(const RE::BSShadowLight* a_light) { return LightShadow::IdOf(g_flow, a_light); }
		Lights::Light* Known(const RE::BSShadowLight* a_light) { return KnownLight(g_flow, a_light); }
		/// The engine's list of shadow lights, as it is now.
		template <class Visit>
		void ForEachShadowLight(const Visit& a_visit)
		{
			auto* const state = globals::game::smState;
			if (auto* const scene = state ? state->shadowSceneNode[0] : nullptr)
				for (const auto& pointer : scene->GetRuntimeData().activeShadowLights)
					if (auto* const light = pointer.get(); light && !light->IsDirectionalLight())
						a_visit(light);
		}
		struct EngineLights
		{
			using Light = RE::BSShadowLight;
			using Hold = RE::NiPointer<RE::NiLight>;
			struct Pose
			{
				RE::NiPoint3 position;
				float radius;
				bool operator==(const Pose& a_other) const { return position == a_other.position && radius == a_other.radius; }
			};
			static Hold Of(Light* a_light) { return a_light->light; }
			static Pose Read(const Hold& a_light) { return { a_light->world.translate, a_light->GetLightRuntimeData().radius.x }; }
			static void Write(const Hold& a_light, const Pose& a_pose)
			{
				a_light->world.translate = a_pose.position;
				a_light->GetLightRuntimeData().radius.x = a_pose.radius;
			}
			template <class Visit>
			static void ForEachCurrent(const Visit& a_visit)
			{
				ForEachShadowLight(a_visit);
			}
		};
		SteadyPins<EngineLights> g_pins;

		void UpdateSteady(RE::BSShadowLight* a_light, Steady& io_steady)
		{
			const auto* light = a_light->light.get();
			io_steady.known = false;
			if (!light)
				return;
			io_steady.position = light->world.translate;
			io_steady.pinned = false;
			Util::LightCensus::ClassEntry census;
			if (light->parent && Util::LightCensus::PeekCached(a_light, &census) && census.traits.moveAmplitude > 0.0f) {
				const auto& l = light->local.translate;
				const float local[3] = { l.x, l.y, l.z };
				if (Util::SteadyLight::AtRest(local, true, census.traits.moveAmplitude)) {
					io_steady.position = light->parent->world.translate;
					io_steady.pinned = true;
				}
			}
			io_steady.radius = io_steady.held.Update(light->GetLightRuntimeData().radius.x, g_flow.Time());
			io_steady.known = true;
		}

		/// The start of a frame's work on the lights (Main's PlayerView, before the engine updates them).
		void BeginFrame()
		{
			g_flow.BeginFrame(Seconds(), Place(), RewrittenResources::NextFrame());
			if (const auto* maps = EngineMaps())
				g_flow.gpu.SetEngine(reinterpret_cast<ID3D11Texture2D*>(maps->texture), reinterpret_cast<ID3D11DepthStencilView* const*>(maps->views), std::size(maps->views));
			ForEachShadowLight([](RE::BSShadowLight* a_light) {
				auto& entry = g_flow.See(IdOf(a_light));
				auto& steady = entry.user;
				if (steady.niLight != a_light->light || steady.spot != a_light->IsSpotLight()) {  // new, or another light at the same address
					g_flow.Renew(entry);
					steady = {};
					steady.niLight = a_light->light;
					steady.spot = a_light->IsSpotLight();
					const auto* reference = steady.niLight ? steady.niLight->GetUserData() : nullptr;
					steady.reference = reference ? reference->GetFormID() : 0u;
				}
				UpdateSteady(a_light, steady);
			});
			if (!g_flow.AnyRecord())
				RewrittenResources::Forget();
		}

		/// The engine's update of the lights (ID 99703, called by PlayerView +0x194): the first thing done with them in a frame.
		struct UpdateLights
		{
			static std::uintptr_t thunk(std::uintptr_t a1, std::uintptr_t a2, std::uintptr_t a3, std::uintptr_t a4)
			{
				BeginFrame();
				return func(a1, a2, a3, a4);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		/// BSShadowFrustumLight / BSShadowParabolicLight::SetFrameCamera (vfunc 0x10): whether the light is in the picture, and its shadow camera.
		/// The game's answer (the return value, BSLight +0x5C and +0x14) is of the light as it is; a light in the picture gets its camera once
		/// more as it stands steady. Its shadow camera is made from nothing each time (14132D210, 14132DE3A).
		template <bool Spot>
		struct BSShadowLight_SetFrameCamera
		{
			static bool thunk(RE::BSShadowLight* a_light, const RE::NiCamera* a_camera)
			{
				if (!func(a_light, a_camera))
					return false;
				const SteadyScope steady(a_light);
				if (steady.Changes()) {
					const auto cull = a_light->frustrumCull;
					const auto dimmer = a_light->lodDimmer;
					func(a_light, a_camera);
					a_light->frustrumCull = cull;
					a_light->lodDimmer = dimmer;
				}
				return true;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		/// What a light sees through the doors (ID 99708), made again for a light that is going to be drawn, before its walk (ID 100419 +0x259).
		/// The one made in UpdateLights, by which the game decides whether the light is drawn at all, is of the light as it is.
		struct UpdateRooms
		{
			static std::uintptr_t thunk(std::uintptr_t a_scene, RE::BSShadowLight* a_light, std::uintptr_t a3, std::uintptr_t a4)
			{
				const SteadyScope steady(a_light);
				return func(a_scene, a_light, a3, a4);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// ---- the scene walk --------------------------------------------------------------------------------------------------------------------

		/// The culling process whose walk is being recorded or shortened, set for the length of one call of the engine's function on this
		/// thread. The lights' walks use two processes (1431D28E0, 143202AE0) that one function of the game refers to (1412D6BB0); any other
		/// walk with one of them would be outside that call or on another thread, and is left alone.
		std::atomic<const void*> g_process{ nullptr };
		DWORD g_walkThread = 0;

		/// BSCullingProcess / BSParabolicCullingProcess::Process1 (vfunc 0x16): called for every object a walk comes to.
		template <bool Parabolic>
		struct CullingProcess_Process1
		{
			static void thunk(void* a_process, RE::NiAVObject* a_object, std::uint32_t a_group)
			{
				if (a_process != g_process.load(std::memory_order_relaxed) || GetCurrentThreadId() != g_walkThread) [[likely]] {
					func(a_process, a_object, a_group);
					return;
				}
				const auto step = g_flow.Enter(a_object);
				if (step.forward)
					func(a_process, a_object, a_group);
				g_flow.Leave(step);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		/// ... ::AppendVirtual (vfunc 0x18): the walk hands a shape over.
		template <bool Parabolic>
		struct CullingProcess_Append
		{
			static void thunk(void* a_process, RE::NiAVObject* a_object, std::uint32_t a_group)
			{
				if (a_process == g_process.load(std::memory_order_relaxed) && GetCurrentThreadId() == g_walkThread && !g_flow.Append(a_object))
					return;
				func(a_process, a_object, a_group);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct WalkScope
		{
			explicit WalkScope(bool a_spot)
			{
				static const void* const processes[2] = { reinterpret_cast<const void*>(REL::ID(527898).address()), reinterpret_cast<const void*>(REL::ID(527895).address()) };
				g_walkThread = GetCurrentThreadId();
				g_process.store(processes[a_spot], std::memory_order_relaxed);
			}
			~WalkScope() { g_process.store(nullptr, std::memory_order_relaxed); }
			WalkScope(const WalkScope&) = delete;
			WalkScope& operator=(const WalkScope&) = delete;
		};

		/// What a portal-strict light sees of each room, as the engine has just made it for this frame.
		std::uint64_t RoomsOf(const RE::BSCullingProcess* a_process)
		{
			const auto* portals = a_process ? At<const RE::BSPortalGraphEntry*>(a_process, 0x30190) : nullptr;
			if (!portals)
				return 0;
			std::uint64_t all = 1;
			for (const auto& [node, volume] : portals->nodes) {
				const std::uint64_t hash = (reinterpret_cast<std::uintptr_t>(node) ^ (volume ? EngineScene::VolumeHash(volume) : 0)) * 0x9E3779B97F4A7C15ull;
				all += hash * (hash | 1);  // in whatever order the table has them
			}
			return all;
		}

		bool ReadKey(RE::BSShadowLight* a_light, const Steady& a_steady, ViewKey& o_key, bool& o_preprocess)
		{
			std::memset(&o_key, 0, sizeof(o_key));
			const auto& data = a_light->GetRuntimeData();
			const auto* maps = EngineMaps();
			const std::uint32_t count = a_light->shadowMapCount;
			if (!maps || !maps->texture || count < 1 || count > (a_steady.spot ? 1u : 2u) || data.shadowmapDescriptors.size() < count || !data.shadowmapDescriptors[0].camera ||
				!data.shadowmapDescriptors[0].clearRenderTarget)  // the slice is cleared with the first of its maps
				return false;
			const auto& camera = *data.shadowmapDescriptors[0].camera;
			std::memcpy(o_key.world, &camera.world, sizeof(o_key.world));
			const auto& f = camera.GetRuntimeData2().viewFrustum;
			const float frustum[7] = { f.fLeft, f.fRight, f.fTop, f.fBottom, f.fNear, f.fFar, f.bOrtho ? 1.0f : 0.0f };
			std::memcpy(o_key.frustum, frustum, sizeof(frustum));
			o_key.radius = a_steady.radius;
			o_key.bias = data.shadowBiasScale;
			o_key.maps = count;
			// 141305240 takes the walk's settings from the descriptor's process, 14132E140 the rooms from the light's. Hemisphere and omni lights
			// ignore the pre-processed flags (14132E41C).
			const auto* process = data.shadowmapDescriptors[0].cullingProcess;
			o_preprocess = a_steady.spot && process && !process->ignorePreprocess;
			o_key.strict = (a_light->portalStrict ? 1u : 0u) | (o_preprocess ? 2u : 0u);
			if (a_light->portalStrict)
				o_key.rooms = RoomsOf(a_steady.spot ? process : a_light->cullingProcess);
			if (a_steady.spot && process && process->doCustomCullPlanes)
				std::memcpy(o_key.planes, &process->customCullPlanes, sizeof(o_key.planes));
			return true;
		}

		/// Flow::Collect asks this of the game.
		struct WalkCall
		{
			RE::BSShadowLight* light;
			uint32_t* number;
			uint32_t selected;
			void* objects;
			LightShadowCache::Walk walk;
			const Lights::Light* known;
			uint32_t first;  ///< the light's number: a walk leaves the next light's

			bool ReadKey(ViewKey& o_key, bool& o_preprocess) const { return LightShadowCache::ReadKey(light, known->user, o_key, o_preprocess); }
			template <class What>
			float Check(const What& a_what) const
			{
				Util::GpuPhaseScope scope(Util::GpuScope::ShadowCheck);
				const double start = Seconds();
				RewrittenResources::Take();
				a_what();
				const auto ms = static_cast<float>((Seconds() - start) * 1000.0);
				Util::GpuPhaseTimeline::GetSingleton()->NoteLightCheck(ms, known->cache.ThisFrame().kept);
				return ms;
			}
			void Walk(bool a_recorded) const
			{
				*number = first;
				std::optional<WalkScope> scope;
				if (a_recorded)
					scope.emplace(known->user.spot);
				walk(light, number, selected, objects);
			}
		};

		RE::NiAVObject* SceneRoot()
		{
			// The third child of the shadow scene node: where 141305240 and 14132E140 start.
			auto* state = globals::game::smState;
			auto* scene = state ? state->shadowSceneNode[0] : nullptr;
			if (!scene)
				return nullptr;
			const auto kids = EngineScene::Kids(scene);
			return kids.size() > 3 ? static_cast<RE::NiAVObject*>(const_cast<void*>(kids[3])) : nullptr;
		}

		// ---- the draws -------------------------------------------------------------------------------------------------------------------------

		struct Drawing
		{
			Lights::Light* light = nullptr;  ///< whose own map the engine is drawing, if its kept map is part of it
			const RE::BSShadowLight* shadowLight = nullptr;  ///< the engine's, for the length of its call
			std::uint32_t part = 0;
		};
		Drawing g_drawing;

		/// The view the engine drew with: the shader's CameraViewProj and eye, and the viewport, all from RendererShadowState (what is bound in
		/// D3D follows it at the next draw only).
		bool ReadView(float a_side, View& o_view)
		{
			const auto& state = globals::game::shadowState->GetRuntimeData();
			const auto camera = globals::game::shadowState->GetRuntimeData().cameraData.getEye();
			const auto eye = globals::game::shadowState->GetRuntimeData().posAdjust.getEye();
			float viewProj[4][4];
			static_assert(sizeof(camera.viewProjMat) == sizeof(viewProj));
			std::memcpy(viewProj, &camera.viewProjMat, sizeof(viewProj));
			return MakeView(viewProj, { eye.x, eye.y, eye.z }, { state.viewPort.TopLeftX, state.viewPort.TopLeftY, state.viewPort.Width, state.viewPort.Height }, a_side, o_view);
		}

		/// BSShadowFrustumLight / BSShadowParabolicLight::RenderShadowmaps -> BSShadowLight::RenderShadowmap (ID 100820), for the light's own map
		/// (a spot light's character maps come from another call).
		template <bool Spot>
		struct RenderOwnMap
		{
			static void thunk(RE::BSShadowLight* a_light, RE::BSShadowLight::ShadowmapDescriptor* a_descriptor, std::uintptr_t a_lightNumber, std::uintptr_t a_flags)
			{
				if (auto* light = Known(a_light); light && g_flow.UsesKeptMap(*light))
					g_drawing = { light, a_light, static_cast<std::uint32_t>(a_descriptor - a_light->GetRuntimeData().shadowmapDescriptors.data()) };
				func(a_light, a_descriptor, a_lightNumber, a_flags);
				g_drawing = {};
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		/// RenderShadowmap +0x167: the slice is bound and cleared (141305762); this draws the batches of the walk.
		struct DrawBatches
		{
			static void thunk(std::uintptr_t a_camera, std::uintptr_t a_accumulator, std::uintptr_t a_flags, std::uintptr_t a4)
			{
				if (!g_drawing.light) {
					func(a_camera, a_accumulator, a_flags, a4);
					return;
				}
				const auto drawing = g_drawing;
				{
					Util::GpuPhaseScope scope(Util::GpuScope::ShadowCopy);
					g_flow.BeginMap(IdOf(drawing.shadowLight), *drawing.light, drawing.part, drawing.shadowLight->shadowMapCount,
						drawing.shadowLight->GetRuntimeData().shadowmapDescriptors[0].shadowmapIndex);
				}
				detail::sorting = g_flow.Sorting();
				func(a_camera, a_accumulator, a_flags, a4);
				detail::sorting = false;
				View view;
				const bool known = ReadView(drawing.light->user.spot ? 0.0f : drawing.part ? -1.0f : 1.0f, view);
				Util::GpuPhaseScope scope(Util::GpuScope::ShadowCopy);
				g_flow.EndMap(view, known);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/// EngineClasses::positions: read and decoded as ray tracing's meshes are, with the same check against the shape's bound.
		bool Positions(const void* a_shape, std::vector<float>& o_positions)
		{
			auto* const shape = const_cast<RE::NiAVObject*>(static_cast<const RE::NiAVObject*>(a_shape))->AsGeometry();
			const auto* const mesh = shape ? shape->GetGeometryRuntimeData().rendererData : nullptr;
			const std::uint32_t count = At<std::uint16_t>(a_shape, 0x15A);
			static RayTracingSceneCore::RawMesh raw;
			if (!mesh || !mesh->rawVertexData || !count || RayTracingSceneCore::MeshLayout(RayTracingSceneCore::DescBits(mesh->vertexDesc), raw) != RayTracingSceneCore::MeshSkip::None)
				return false;
			raw.vertexBytes.resize(static_cast<std::size_t>(count) * raw.stride);
			RayTracingSceneCore::PlaceResult placed;
			return RayTracingSnapshot::SafeCopy(raw.vertexBytes.data(), mesh->rawVertexData, raw.vertexBytes.size()) &&
			       RayTracingSceneCore::PlaceVertices(raw.vertexBytes.data(), count, raw.stride, raw.positionOffset, raw.fullPrecision, RayTracingSceneCore::ToXform(shape->world),
					   RayTracingSceneCore::ToSphere(shape->worldBound), 0.0, 0.0, o_positions, true, placed);
		}

		bool IsCallTo(std::uintptr_t a_site, std::uintptr_t a_target)
		{
			return At<std::uint8_t>(reinterpret_cast<const void*>(a_site), 0) == 0xE8 &&
			       a_site + 5 + static_cast<std::intptr_t>(At<std::int32_t>(reinterpret_cast<const void*>(a_site), 1)) == a_target;
		}
	}

	void detail::SortPass(const RE::BSRenderPass* a_pass) { g_flow.SortPass(a_pass ? a_pass->geometry : nullptr); }

	void detail::BindTarget(ID3D11DeviceContext* a_context)
	{
		if (a_context == globals::d3d::context)
			g_flow.BindTarget();
	}

	void OnResourceWritten(const ID3D11Resource* a_resource) { RewrittenResources::Note(a_resource); }

	SteadyScope::SteadyScope(RE::BSShadowLight* a_light) :
		first(g_pins.Count())
	{
		if (!Installed() || !enabled)
			return;
		EngineLights::Pose pose;
		const auto wanted = [&pose](const RE::BSShadowLight* a_shadowLight) -> const EngineLights::Pose* {
			const auto* const light = Known(a_shadowLight);
			if (!light || !light->user.known)
				return nullptr;
			pose = { light->user.pinned ? light->user.position : a_shadowLight->light->world.translate, light->user.radius };
			return &pose;
		};
		if (a_light)
			g_pins.Pin(a_light, wanted);
		else
			g_pins.PinAll(wanted);
	}
	SteadyScope::~SteadyScope() { g_pins.Release(first); }
	bool SteadyScope::Changes() const { return g_pins.Count() > first; }

	void Collect(RE::BSShadowLight* a_light, uint32_t* a_lightNumber, uint32_t a_selected, void* a_objects, Walk a_walk)
	{
		const SteadyScope steady(a_light);
		auto* const light = Known(a_light);
		const auto& data = a_light->GetRuntimeData();
		static_assert(sizeof(data.cullingObjects[0]) == sizeof(EngineScene::Object));
		const Lights::Call call{ .standing = StandingOf(Installed() && g_flow.gpu.Ready(), enabled, data.shadowSceneNodeIndex, a_objects != nullptr, light != nullptr, light && light->user.known),
			.list = { reinterpret_cast<const EngineScene::Object*>(data.cullingObjects.data()), data.cullingObjects.size() }, .sceneRoot = SceneRoot(), .number = *a_lightNumber, .mayKeep = NeedsMap(a_light) };
		g_flow.Collect(IdOf(a_light), light, call, WalkCall{ a_light, a_lightNumber, a_selected, a_objects, a_walk, light, *a_lightNumber });
		if (light)
			Util::GpuPhaseTimeline::GetSingleton()->NoteLightCheck(0.0f, g_flow.UsesKeptMap(*light));
	}

	void SetupResources()
	{
		if (!Installed() || g_flow.gpu.Ready())
			return;
		winrt::com_ptr<ID3D11VertexShader> cover;
		winrt::com_ptr<ID3D11PixelShader> join;
		winrt::com_ptr<ID3D11ComputeShader> count;
		cover.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\LightShadowCache.hlsl", {}, "vs_5_0")));
		join.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\LightShadowCache.hlsl", {}, "ps_5_0")));
		count.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\LightShadowCacheCS.hlsl", {}, "cs_5_0")));
		if (!g_flow.gpu.SetUp(globals::d3d::device, globals::d3d::context, std::move(cover), std::move(join), std::move(count))) {
			g_notRunning = "a shader or state could not be made";
			logger::error("[LightShadows] {}: lights' shadow maps are drawn the game's way", g_notRunning);
		}
	}

	bool Installed() { return g_notRunning.empty(); }

	void InstallHooks(const char* a_obstacle)
	{
		const auto refuse = [](const char* a_why) {
			g_notRunning = a_why;
			logger::warn("[LightShadows] {}: lights' shadow maps are drawn the game's way", g_notRunning);
		};
		if (REL::Module::IsVR() || REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
			return refuse("not Skyrim SE 1.5.97");
		if (a_obstacle)
			return refuse(a_obstacle);
		if (!Batch39Engine::PassHookInstalled())
			return refuse("the hook on the game's render passes is not in place");
		const auto slot = [](REL::VariantID a_table, std::size_t a_index) { return reinterpret_cast<const std::uintptr_t*>(a_table.address())[a_index]; };
		const std::uintptr_t updateLights = REL::ID(35560).address() + 0x194, updateRooms = REL::ID(100419).address() + 0x259, spotMap = REL::ID(101613).address() + 0x16,
							 pointMap = REL::ID(101624).address() + 0x78, batches = REL::ID(100820).address() + 0x167;
		const bool asExpected = IsCallTo(updateLights, REL::ID(99703).address()) && IsCallTo(updateRooms, REL::ID(99708).address()) && IsCallTo(spotMap, REL::ID(100820).address()) &&
		                        IsCallTo(pointMap, REL::ID(100820).address()) && IsCallTo(batches, REL::ID(99789).address()) &&
		                        slot(RE::VTABLE_BSShadowFrustumLight[0], 0x10) == REL::ID(101615).address() && slot(RE::VTABLE_BSShadowParabolicLight[0], 0x10) == REL::ID(101622).address() &&
		                        slot(RE::VTABLE_BSCullingProcess[0], 0x16) == REL::ID(74804).address() && slot(RE::VTABLE_BSParabolicCullingProcess[0], 0x16) == REL::ID(101597).address() &&
		                        slot(RE::VTABLE_BSCullingProcess[0], 0x18) == REL::ID(74807).address() && slot(RE::VTABLE_BSParabolicCullingProcess[0], 0x18) == REL::ID(74807).address();
		if (!asExpected)
			return refuse("the game's code is not as expected (another plugin?)");

		auto& classes = EngineScene::classes;
		// NiNode, NiSwitchNode, BSFadeNode, BSLeafAnimNode, BSTreeNode, BSPortalSharedNode, BSMultiBoundRoom, BSMultiBoundNode, BSOrderedNode, BSClearZNode, NiBSPNode
		constexpr std::uint64_t nodeWalks[] = { 68956, 69227, 98848, 98937, 98953, 74713, 74147, 74931, 101139, 100929, 69945 };
		static_assert(std::size(nodeWalks) < std::tuple_size_v<decltype(classes.nodeWalks)>);
		std::transform(std::begin(nodeWalks), std::end(nodeWalks), classes.nodeWalks.begin(), [](std::uint64_t a_id) { return REL::ID(a_id).address(); });
		classes.bspWalk = REL::ID(69945).address();
		classes.billboardWalk = REL::ID(69683).address();
		classes.shapeWalk = REL::ID(69542).address();
		classes.segmentsWalk = REL::ID(75030).address();
		classes.meshLodWalk = REL::ID(101664).address();
		classes.lodPartsWalk = REL::ID(101673).address();
		classes.lightingRtti = REL::Relocation<const RE::NiRTTI*>{ RE::BSLightingShaderProperty::Ni_RTTI }.get();
		classes.positions = &Positions;
		g_flow.nameOf = &NameOf;
		g_flow.log = [](bool a_error, const std::string& a_text) {
			if (a_error)
				logger::error("[LightShadows] {}", a_text);
			else
				logger::info("[LightShadows] {}", a_text);
		};

		stl::write_thunk_call<UpdateLights>(updateLights);
		stl::write_thunk_call<UpdateRooms>(updateRooms);
		stl::write_thunk_call<RenderOwnMap<true>>(spotMap);
		stl::write_thunk_call<RenderOwnMap<false>>(pointMap);
		stl::write_thunk_call<DrawBatches>(batches);
		stl::write_vfunc<0x10, BSShadowLight_SetFrameCamera<true>>(RE::VTABLE_BSShadowFrustumLight[0]);
		stl::write_vfunc<0x10, BSShadowLight_SetFrameCamera<false>>(RE::VTABLE_BSShadowParabolicLight[0]);
		stl::write_vfunc<0x16, CullingProcess_Process1<false>>(RE::VTABLE_BSCullingProcess[0]);
		stl::write_vfunc<0x16, CullingProcess_Process1<true>>(RE::VTABLE_BSParabolicCullingProcess[0]);
		stl::write_vfunc<0x18, CullingProcess_Append<false>>(RE::VTABLE_BSCullingProcess[0]);
		stl::write_vfunc<0x18, CullingProcess_Append<true>>(RE::VTABLE_BSParabolicCullingProcess[0]);
		g_notRunning.clear();
		logger::info("[LightShadows] Installed: still objects stay in the lights' kept shadow maps");
	}

	namespace
	{
		double Megabytes(const Lights::Now& a_now) { return static_cast<double>(a_now.maps * g_flow.gpu.BytesPerMap()) / 1048576.0; }
		/// "name count" of everything that is not 0.
		template <class Names, class Numbers>
		std::string List(const Names& a_names, const Numbers& a_numbers)
		{
			std::string text;
			for (std::size_t i = 0; i < a_names.size(); ++i)
				if (a_numbers[i])
					text += std::format(" {} {}", a_names[i], a_numbers[i]);
			return text.empty() ? " none" : text;
		}
		/// What the self-check found in this session, or why it is not running.
		std::string SelfCheckText(const Lights::Now& a_now)
		{
			return Lights::Report(g_flow.total, a_now, g_notRunning, enabled);
		}
		/// Of a light: whether its kept map is used, or why not (a_effect); how much of what it reaches is in it; what its walk started from; what
		/// the comparison took; how many rounds of the self-check its present record passed.
		std::string PerLight(const char* a_between, const std::string& a_name, const std::string& a_effect, const std::string& a_objects, const Lights::Starts& a_starts, std::uint32_t a_rounds)
		{
			return std::format("{}{}: {}; {}; {} roots, {} listed again, {} nested; check {:.2f} ms; {} rounds passed", a_between, a_name, a_effect, a_objects, a_starts.roots, a_starts.again,
				a_starts.nested, a_starts.checkMs, a_rounds);
		}
		template <class Names, class Numbers>
		nlohmann::json Table(const Names& a_names, const Numbers& a_numbers)
		{
			nlohmann::json table = nlohmann::json::object();
			for (std::size_t i = 0; i < a_names.size(); ++i)
				if (*a_names[i])
					table[a_names[i]] = a_numbers[i];
			return table;
		}
	}

	std::string TakeWindowText()
	{
		const auto s = std::exchange(g_flow.window, {});
		if (!Installed())
			return std::format("kept maps and their self-check are not running: {}", g_notRunning);
		const auto now = g_flow.Look();
		const auto lights = g_flow.TakeTallies();
		std::string perLight;
		for (const auto& light : lights)
			perLight += PerLight(" | ", light.name, Lights::Effect(light.shares), Lights::Holds(light.objects, light.shares.kept != 0), light.starts, light.rounds);
		return std::format("kept maps {}{}; at this moment {}; {} still objects ({} of unknown size), {} moving or just moved, never kept:{}; {} maps drawn whole, {} parts drawn again, "
						   "{} still draws, {} second walks; self-check in this session: {}; since the last line: {} rounds passed, {} inconsistencies, rounds that say nothing:{}{}; {} draws; {:.0f} MB",
			Lights::Effect(lights), perLight, Lights::Effect(now), now.still, now.unmeasured, now.moving, List(EngineScene::kWhyNames, now.unkept),
			s.wholeMaps, s.parts, s.stillDraws, s.secondWalks, SelfCheckText(now), s.rounds, s.unexplained, List(kVoidNames, s.voided),
			s.voided[static_cast<std::size_t>(Void::kObjectChanged)] ? " (last: " + g_flow.lastVoid + ")" : "", s.probeDraws, Megabytes(now));
	}

	std::string StatusLine(bool& o_wrong)
	{
		const auto& total = g_flow.total;
		o_wrong = total.unexplained != 0;
		if (!Installed())
			return std::format("Kept light shadow maps: not running. Self-check: {}", SelfCheckText({}));
		const auto now = g_flow.Look();
		std::string text = std::format("Kept light shadow maps: {}", Lights::Effect(now));
		for (const auto& [id, light] : g_flow.Lights())
			if (light->walk + 1 >= g_flow.Frame())
				text += PerLight("\n    ", NameOf(light->user), light->why == Reason::kCount ? "in effect" : std::format("not in effect: {}", kReasonNames[static_cast<std::size_t>(light->why)]), Lights::Holds(light->objects, light->why == Reason::kCount),
					light->starts, light->Rounds());
		text += std::format("\n  {} still objects, {} moving or just moved, drawn every frame:{}", now.still, now.moving, List(EngineScene::kWhyNames, now.unkept));
		text += std::format("\n  lights drawn the game's way:{}", List(kReasonNames, now.plain));
		text += std::format("\n  self-check: {}", SelfCheckText(now));
		if (o_wrong)
			text += std::format("\n    last (more in CommunityShaders.log): {}", g_flow.lastUnexplained);
		text += std::format("\n  {} of {} lights' present maps checked", now.checked, now.lights);
		return text + std::format("\n  rounds that say nothing:{}", List(kVoidNames, total.voided));
	}

	nlohmann::json ToJson()
	{
		const auto now = g_flow.Look();
		const auto& total = g_flow.total;
		nlohmann::json lights = nlohmann::json::array();
		std::uint32_t pinned = 0;
		for (const auto& [id, light] : g_flow.Lights()) {
			if (light->walk + 1 < g_flow.Frame())
				continue;
			pinned += light->user.pinned;
			const auto held = light->why == Reason::kCount ? light->objects : Lights::Objects{};  // else there is no kept map now
			lights.push_back({ { "light", std::format("{:X}", static_cast<std::uintptr_t>(id)) }, { "reference", std::format("{:08X}", light->user.reference) }, { "spot", light->user.spot },
				{ "kept", light->why == Reason::kCount }, { "why_not", light->why == Reason::kCount ? "" : kReasonNames[static_cast<std::size_t>(light->why)] },
				{ "since_the_last_log_line", Lights::Effect(light->shares) }, { "roots", light->starts.roots }, { "roots_listed_again", light->starts.again },
				{ "nested_roots", light->starts.nested }, { "check_ms", light->starts.checkMs }, { "self_check_rounds", light->Rounds() }, { "objects_cast_from_the_kept_map", held.casting }, { "objects_still_that_cast_nothing", held.idle },
				{ "objects_moving_or_just_moved", held.moving }, { "objects_never_kept", held.never }, { "objects_below_nested_roots", held.nested }, { "foreign_fade_objects", light->named } });
		}
		return {
			{ "installed", Installed() },
			{ "not_running", g_notRunning },
			{ "enabled", enabled },
			{ "lights_with_a_shadow_map", now.All() },
			{ "lights_kept", now.lights },
			{ "still_objects", now.still },
			{ "still_objects_of_unknown_size", now.unmeasured },
			{ "moving_or_just_moved", now.moving },
			{ "never_kept", Table(EngineScene::kWhyNames, now.unkept) },
			{ "nodes", now.nodes },
			{ "flicker_pinned_lights", pinned },
			{ "megabytes", Megabytes(now) },
			{ "lights", lights },
			{ "lights_drawn_the_games_way", Table(kReasonNames, now.plain) },
			{ "session",
				{
					{ "light_frames_kept", total.keptFrames },
					{ "light_frames_plain", Table(kReasonNames, total.plain) },
					{ "maps_drawn_whole", total.wholeMaps },
					{ "parts_drawn_again", total.parts },
					{ "still_draws", total.stillDraws },
					{ "copies", total.copies },
					{ "joins", total.joins },
					{ "second_walks", total.secondWalks },
				} },
			{ "self_check",
				{
					{ "running", Installed() && enabled && now.lights },
					{ "verdict", SelfCheckText(now) },
					{ "rounds_passed", total.rounds },
					{ "unexplained", total.unexplained },
					{ "last_unexplained", g_flow.lastUnexplained },
					{ "lights_given_up", total.failures },
					{ "rounds_that_say_nothing", Table(kVoidNames, total.voided) },
					{ "last_object_changed", g_flow.lastVoid },
					{ "lights_checked", now.checked },
					{ "draws", total.probeDraws },
				} },
		};
	}
}
