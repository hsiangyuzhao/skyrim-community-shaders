#include "Utils/LightShadowCache.h"

#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/GpuPhaseTimeline.h"
#include "Utils/LightCensus.h"
#include "Utils/LightShadowRecord.h"
#include "Utils/SteadyLight.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace LightShadowCache
{
	namespace
	{
		using namespace LightShadow;

		template <class T>
		T At(const void* a_base, std::size_t a_offset)
		{
			T value;
			std::memcpy(&value, static_cast<const std::uint8_t*>(a_base) + a_offset, sizeof(T));
			return value;
		}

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

		// ---- meshes and textures rewritten in place ------------------------------------------------------------------------------------------

		/// Resources whose contents are in a kept map: one bit per hash, only ever cleared as a whole. A hit is noted; the check then compares
		/// the noted addresses themselves.
		std::array<std::atomic<std::uint64_t>, 1024> g_watchBits{};
		std::mutex g_noteLock;
		std::vector<const void*> g_noted;       // guarded by g_noteLock; TakeNotes() moves them on
		std::atomic<bool> g_anyNoted{ false };
		std::vector<const void*> g_written;     // since the start of this frame's scene walks
		std::vector<const void*> g_writtenOld;  // before that, not seen by every light yet
		std::size_t WatchBit(const void* a_resource) { return static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(a_resource) >> 4) * 0x9E3779B97F4A7C15ull >> 48); }
		void WatchResource(const void* a_resource)
		{
			const std::size_t bit = WatchBit(a_resource);
			g_watchBits[bit >> 6].fetch_or(1ull << (bit & 63), std::memory_order_relaxed);
			detail::watching = true;
		}
		/// Before the scene is compared.
		void TakeNotes()
		{
			if (!g_anyNoted.load(std::memory_order_acquire))
				return;
			const std::scoped_lock lock(g_noteLock);
			g_written.insert(g_written.end(), g_noted.begin(), g_noted.end());
			g_noted.clear();
			g_anyNoted = false;
		}
		bool Written(const void* a_resource)
		{
			const auto in = [a_resource](const std::vector<const void*>& a_list) { return std::find(a_list.begin(), a_list.end(), a_resource) != a_list.end(); };
			return a_resource && (in(g_written) || in(g_writtenOld));
		}

		// ---- the engine's scene, as the record reads it ---------------------------------------------------------------------------------------

		/// Reads of SkyrimSE.exe 1.5.97. What is compared is what decides, in the engine's code, whether a light's scene walk goes to an object
		/// (BSCullingProcess::Process1 140D50C80, BSParabolicCullingProcess::Process1 14132C2B0, the nodes' OnVisible), whether a shadow draw is
		/// made of it (1412CA9C0, BSLightingShaderProperty 1412C7220) and what the draw looks like (Utility.hlsl).
		struct EngineScene
		{
			using Object = RE::NiAVObject*;

			// NiAVObject flags that matter: hidden (0), always draw (11), pre-processed and its answer (12, 20), ignore fade (15), mesh LOD (27).
			static constexpr std::uint32_t kNodeFlags = 1u << 0 | 1u << 11 | 1u << 12 | 1u << 15 | 1u << 20;
			static constexpr std::uint32_t kShapeFlags = kNodeFlags | 1u << 27;

			struct NodeState
			{
				const void* table = nullptr;
				const void* multiBound = nullptr;
				std::uint32_t multiBoundMode = 0;
				std::uint32_t flags = 0;
				std::int32_t active = 0;     ///< NiSwitchNode
				std::uint8_t shown = 1;      ///< BSFadeNode: the walk goes on below it
				std::uint8_t isSwitch = 0, isFade = 0, isMultiBound = 0;

				bool operator==(const NodeState&) const = default;
			};

			struct Look
			{
				const void* table;
				const void* alpha;
				const void* property;
				const void* propertyTable;
				const void* mesh;
				const void* vertices;
				const void* indices;
				const void* material;
				const void* fadeNode;
				const void* effect;
				const void* texture;       ///< alpha tested only, with the next three
				const void* textureData;
				float uv[8];
				std::int32_t clamp;
				std::uint32_t alphaFlags;  ///< and the threshold
				std::uint64_t propertyFlags;
				float world[13];
				Sphere bound;
				std::uint32_t triangles;   ///< and vertices
				std::uint32_t flags;
				std::uint8_t lod;
				std::uint8_t solid;        ///< not faded: only then does it cast
				std::uint8_t effectOn;
				std::uint8_t lighting;     ///< a BSLightingShaderProperty (nothing else casts in a light's map)
			};
			struct ShapeState
			{
				Look look{};
				// Held, so that no other mesh or texture can come to the same address while it is compared by address. (The scene's objects
				// themselves are not held.)
				winrt::com_ptr<ID3D11Buffer> vertices, indices;
				winrt::com_ptr<ID3D11Resource> texture;
			};

			static bool IsShape(Object a_object) { return a_object->AsGeometry() != nullptr; }
			static bool Hidden(Object a_object) { return At<std::uint32_t>(a_object, 0xF4) & 1u; }
			static std::span<const Object> Kids(Object a_object)
			{
				// NiNode::children (+0x110): the array and the count its OnVisible goes through (140C58C70).
				auto* const data = At<const Object*>(a_object, 0x118);
				return { data, data ? At<std::uint16_t>(a_object, 0x122) : std::size_t{ 0 } };
			}
			static Sphere BoundOf(Object a_object) { return At<Sphere>(a_object, 0xE4); }
			static Sphere BoundOf(const ShapeState& a_state) { return a_state.look.bound; }
			/// The space a shape is taken to fill: its bound, with room for one that is too tight. A shape whose bound was never made (radius 0:
			/// under a switch node that was not on it) may be anywhere.
			static Sphere Reach(Sphere a_bound)
			{
				a_bound.r = a_bound.r > 0.0f ? a_bound.r * 1.1f + 16.0f : 1e30f;
				return a_bound;
			}

			/// Drawn every frame whatever it does: what the fields do not tell, and characters.
			static bool AlwaysLive(Object a_object)
			{
				static const std::uintptr_t billboard = RE::VTABLE_NiBillboardNode[0].address();
				auto* const geometry = a_object->AsGeometry();
				if (!geometry) {
					if (At<std::uintptr_t>(a_object, 0) == billboard)
						return true;  // turned towards the camera while the main view is walked, on another thread
					const auto* reference = At<const RE::TESObjectREFR*>(a_object, 0xF8);
					return reference && reference->Is(RE::FormType::ActorCharacter);
				}
				const auto& data = geometry->GetGeometryRuntimeData();
				if (geometry->GetType() != RE::BSGeometry::Type::kTriShape || data.skinInstance)
					return true;
				const auto* property = static_cast<const RE::BSShaderProperty*>(data.properties[RE::BSGeometry::States::kEffect].get());
				if (!property)
					return false;  // the walk does not hand it to the light
				if (!data.rendererData || !data.rendererData->vertexBuffer)
					return true;
				for (auto* buffer : { data.rendererData->vertexBuffer, data.rendererData->indexBuffer })
					if (buffer) {
						D3D11_BUFFER_DESC desc{};
						reinterpret_cast<ID3D11Buffer*>(buffer)->GetDesc(&desc);
						if (desc.Usage == D3D11_USAGE_DYNAMIC || desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
							return true;  // rewritten by ways that are not watched
					}
				using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
				if (property->flags.any(Flag::kSkinned, Flag::kTreeAnim, Flag::kBillboard))
					return true;  // the vertex shader moves it
				if (const auto* texture = AlphaTexture(geometry); texture && texture->rendererTexture && texture->rendererTexture->texture) {
					D3D11_TEXTURE2D_DESC desc{};
					reinterpret_cast<ID3D11Texture2D*>(texture->rendererTexture->texture)->GetDesc(&desc);
					if (desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS))
						return true;  // the GPU may draw on it
				}
				return false;
			}

			static void Read(Object a_object, NodeState& o_state)
			{
				o_state = {};
				o_state.isSwitch = a_object->AsSwitchNode() != nullptr;
				o_state.isFade = a_object->AsFadeNode() != nullptr;
				o_state.isMultiBound = a_object->AsMultiBoundNode() != nullptr;
				ReadNode(a_object, o_state);
			}
			static bool Same(Object a_object, const NodeState& a_state)
			{
				if (At<const void*>(a_object, 0) != a_state.table)
					return false;  // another class: what follows would not be its fields
				NodeState now;
				now.isSwitch = a_state.isSwitch, now.isFade = a_state.isFade, now.isMultiBound = a_state.isMultiBound;
				ReadNode(a_object, now);
				return now == a_state;
			}
			static void Read(Object a_object, ShapeState& o_state)
			{
				ReadLook(a_object, o_state.look);
				const auto* mesh = static_cast<const RE::BSGraphics::TriShape*>(o_state.look.mesh);
				o_state.vertices.copy_from(mesh ? reinterpret_cast<ID3D11Buffer*>(mesh->vertexBuffer) : nullptr);
				o_state.indices.copy_from(mesh ? reinterpret_cast<ID3D11Buffer*>(mesh->indexBuffer) : nullptr);
				o_state.texture.copy_from(static_cast<ID3D11Resource*>(const_cast<void*>(o_state.look.textureData)));
				for (const void* resource : { o_state.look.vertices, o_state.look.indices, o_state.look.textureData })
					if (resource)
						WatchResource(resource);
			}
			static bool Same(Object a_object, const ShapeState& a_state)
			{
				if (At<const void*>(a_object, 0) != a_state.look.table)
					return false;  // another class: what follows would not be its fields
				Look now;
				ReadLook(a_object, now);
				if (std::memcmp(&now, &a_state.look, sizeof(Look)) != 0)
					return false;
				return (g_written.empty() && g_writtenOld.empty()) || !(Written(now.vertices) || Written(now.indices) || Written(now.textureData));
			}
			/// The state of a live node and everything below it that can become still.
			static std::uint64_t Signature(Object a_object)
			{
				std::uint64_t hash = 0;
				Sign(a_object, hash, 0);
				return hash | 1;
			}
			/// What 1412CA110 does for every shape the walk hands to the light.
			static void Mark(Object a_object, std::uint32_t a_bit)
			{
				const auto* property = static_cast<RE::BSGeometry*>(a_object)->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get();
				if (auto* lit = property ? static_cast<const RE::BSShaderProperty*>(property)->lightData : nullptr; lit && (lit->unk1C & a_bit) != a_bit)
					lit->unk1C |= a_bit;
			}

			static void PrefetchNode(Object a_object)
			{
				_mm_prefetch(reinterpret_cast<const char*>(a_object) + 0xE4, _MM_HINT_T0);
				_mm_prefetch(reinterpret_cast<const char*>(a_object) + 0x118, _MM_HINT_T0);
			}
			static void PrefetchShape(Object a_object, const ShapeState& a_state)
			{
				const auto fetch = [](const void* a_base, std::size_t a_offset) { _mm_prefetch(static_cast<const char*>(a_base) + a_offset, _MM_HINT_T0); };
				for (const std::size_t offset : { std::size_t{ 0x7C }, std::size_t{ 0xE4 }, std::size_t{ 0x120 }, std::size_t{ 0x158 } })
					fetch(a_object, offset);
				fetch(a_state.look.property, 0x38);
				fetch(a_state.look.property, 0x70);
				fetch(a_state.look.material, 0x48);
				fetch(a_state.look.fadeNode, 0x130);
			}

		private:
			static const RE::NiSourceTexture* AlphaTexture(const RE::BSGeometry* a_geometry)
			{
				const auto& data = a_geometry->GetGeometryRuntimeData();
				const auto* alpha = data.properties[RE::BSGeometry::States::kProperty].get();
				const auto* property = static_cast<const RE::BSShaderProperty*>(data.properties[RE::BSGeometry::States::kEffect].get());
				if (!alpha || !(At<std::uint16_t>(alpha, 0x30) & 0x200) || !property || !property->material || !IsLighting(property))
					return nullptr;
				return static_cast<const RE::BSLightingShaderMaterialBase*>(property->material)->diffuseTexture.get();
			}
			static bool IsLighting(const RE::BSShaderProperty* a_property)
			{
				// Two classes at most are asked for in a scene; the answer belongs to the class.
				static std::vector<std::pair<const void*, bool>> known;
				const void* table = At<const void*>(a_property, 0);
				for (const auto& [seen, lighting] : known)
					if (seen == table)
						return lighting;
				bool lighting = false;
				for (const auto* rtti = a_property->GetRTTI(); rtti && !lighting; rtti = rtti->GetBaseRTTI())
					lighting = rtti == globals::rtti::BSLightingShaderPropertyRTTI.get();
				known.emplace_back(table, lighting);
				return lighting;
			}

			static void ReadNode(Object a_object, NodeState& io_state)
			{
				io_state.table = At<const void*>(a_object, 0);
				io_state.flags = At<std::uint32_t>(a_object, 0xF4) & kNodeFlags;
				if (io_state.isSwitch)
					io_state.active = At<std::int32_t>(a_object, 0x12C);
				if (io_state.isFade)
					io_state.shown = At<float>(a_object, 0x130) > 0.0f && At<float>(a_object, 0x100) != 0.0f;
				if (io_state.isMultiBound) {
					io_state.multiBound = At<const void*>(a_object, 0x128);
					io_state.multiBoundMode = At<std::uint32_t>(a_object, 0x130);
				}
			}
			static void ReadLook(Object a_object, Look& o_look)
			{
				std::memset(&o_look, 0, sizeof(o_look));
				const auto* geometry = static_cast<const RE::BSGeometry*>(a_object);
				const auto& data = geometry->GetGeometryRuntimeData();
				o_look.table = At<const void*>(a_object, 0);
				o_look.flags = At<std::uint32_t>(a_object, 0xF4) & kShapeFlags;
				std::memcpy(o_look.world, reinterpret_cast<const std::uint8_t*>(a_object) + 0x7C, sizeof(o_look.world));
				o_look.bound = BoundOf(a_object);
				o_look.mesh = data.rendererData;
				if (data.rendererData) {
					o_look.vertices = data.rendererData->vertexBuffer;
					o_look.indices = data.rendererData->indexBuffer;
				}
				o_look.triangles = At<std::uint32_t>(a_object, 0x158);
				const auto* alpha = data.properties[RE::BSGeometry::States::kProperty].get();
				o_look.alpha = alpha;
				if (alpha)
					o_look.alphaFlags = At<std::uint32_t>(alpha, 0x30) & 0x00FFFFFFu;
				const auto* property = static_cast<const RE::BSShaderProperty*>(data.properties[RE::BSGeometry::States::kEffect].get());
				o_look.property = property;
				if (!property)
					return;
				o_look.propertyTable = At<const void*>(property, 0);
				o_look.propertyFlags = property->flags.underlying();
				o_look.lighting = IsLighting(property);
				if (!o_look.lighting)
					return;
				o_look.effect = property->effectData.get();
				o_look.effectOn = property->effectData && At<const void*>(property->effectData.get(), 0x20) != nullptr;
				o_look.fadeNode = property->fadeNode;
				o_look.material = property->material;
				float opacity = 1.0f;
				if (property->fadeNode) {
					opacity = At<float>(property->fadeNode, 0x130);
					if (o_look.flags & 1u << 27)
						o_look.lod = At<std::uint8_t>(property->fadeNode, 0x152) & 0x0F | At<std::uint8_t>(property->fadeNode, 0x153) & 0x80;
				}
				if (const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material)) {
					opacity *= material->materialAlpha;
					if (o_look.alphaFlags & 0x200) {
						std::memcpy(o_look.uv, material->texCoordOffset, sizeof(material->texCoordOffset));
						std::memcpy(o_look.uv + 4, material->texCoordScale, sizeof(material->texCoordScale));
						o_look.clamp = material->textureClampMode;
						o_look.texture = material->diffuseTexture.get();
						if (const auto* texture = material->diffuseTexture.get(); texture && texture->rendererTexture)
							o_look.textureData = texture->rendererTexture->texture;
					}
				}
				o_look.solid = opacity >= 1.0f;
			}

			static void Mix(std::uint64_t& io_hash, const void* a_data, std::size_t a_size)
			{
				const auto* bytes = static_cast<const std::uint8_t*>(a_data);
				for (; a_size >= 8; bytes += 8, a_size -= 8)
					io_hash = std::rotl(io_hash ^ At<std::uint64_t>(bytes, 0) * 0x9E3779B97F4A7C15ull, 31) * 0xC2B2AE3D27D4EB4Full;
				if (a_size) {
					std::uint64_t rest = 0;
					std::memcpy(&rest, bytes, a_size);
					io_hash = std::rotl(io_hash ^ rest * 0x9E3779B97F4A7C15ull, 31) * 0xC2B2AE3D27D4EB4Full;
				}
			}
			static void Sign(Object a_object, std::uint64_t& io_hash, int a_depth)
			{
				Mix(io_hash, &a_object, sizeof(a_object));
				if (a_depth > 64)
					return;
				if (IsShape(a_object)) {
					if (AlwaysLive(a_object))
						return;
					Look look;
					ReadLook(a_object, look);
					Mix(io_hash, &look, sizeof(look));
					const bool written = (!g_written.empty() || !g_writtenOld.empty()) && (Written(look.vertices) || Written(look.indices) || Written(look.textureData));
					Mix(io_hash, &written, sizeof(written));
					return;
				}
				if (a_depth && AlwaysLive(a_object))
					return;
				NodeState state;
				Read(a_object, state);
				Mix(io_hash, &state.table, sizeof(state.table));
				Mix(io_hash, &state.multiBound, sizeof(state.multiBound));
				const std::uint32_t numbers[4] = { state.multiBoundMode, state.flags, static_cast<std::uint32_t>(state.active), state.shown };
				Mix(io_hash, numbers, sizeof(numbers));
				const Sphere bound = BoundOf(a_object);
				Mix(io_hash, &bound, sizeof(bound));
				for (const Object kid : Kids(a_object))
					if (kid)
						Sign(kid, io_hash, a_depth + 1);
			}
		};
		static_assert(std::is_trivially_copyable_v<EngineScene::Look>);

		// ---- a light -------------------------------------------------------------------------------------------------------------------------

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
			const void* texture;
		};
		using Cache = LightCache<EngineScene, ViewKey>;
		using Rec = Cache::Rec;

		struct KeptMap
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11DepthStencilView> target;
			winrt::com_ptr<ID3D11ShaderResourceView> view;
		};

		/// Why a light is drawn the game's way in a frame.
		enum class Plain : std::uint8_t
		{
			kNotInstalled,
			kObjectList,   ///< the engine gave it a list of objects of its own
			kOtherScene,   ///< a menu's 3D
			kUnreadable,   ///< no camera, no scene, an unexpected layout
			kNoMemory,
			kViewChanges,  ///< its position, direction or radius changed within the last moments (always for a carried torch)
			kRoomsChange,  ///< the same, but only what it sees through the doors
			kWatching,     ///< newly recorded
			kContradicted, ///< the walk did not agree with the record
			kCount
		};

		struct Entry
		{
			Cache cache;
			std::unique_ptr<KeptMap> kept;
			std::uint32_t walk = 0;        ///< the last scene walk of it
			std::uint32_t seen = 0;        ///< the last frame it was in the light list
			double seenAt = 0.0;
			bool unpainted = false;        ///< this frame's plan changes the kept map and its draws have not come yet
			bool spot = false;
			ViewKey key{};                 ///< of its last walk
			bool roomsOnly = false;        ///< the last change of it was in the rooms alone
			Plain why = Plain::kCount;     ///< the game's way in its last walk, and why
			const void* niLight = nullptr; ///< compared only
			// steady position and radius of this frame
			Util::SteadyLight::HeldRadius held;
			bool steady = false;
			bool pinned = false;
			RE::NiPoint3 position;
			float radius = 0.0f;
		};

		std::unordered_map<const RE::BSShadowLight*, std::unique_ptr<Entry>> g_lights;
		std::vector<std::unique_ptr<KeptMap>> g_freeMaps;
		std::uint32_t g_frame = 0;  // one per PlayerView
		double g_now = 0.0;
		std::uint32_t g_paintedFrame = 0;  // a whole kept map was drawn in it
		std::uint32_t g_madeMaps = 0;
		bool g_installed = false;

		constexpr std::uint32_t kMostMaps = 6;       ///< the four lights the game draws at a time, and two it drew a moment ago
		constexpr double kForgetSeconds = 10.0;      ///< a light that is not drawn any more

		struct Stats
		{
			std::uint32_t wholeMaps = 0, parts = 0, copies = 0, joins = 0, stillDraws = 0, stillFrames = 0;
			std::array<std::uint32_t, static_cast<std::size_t>(Plain::kCount)> plain{};
		};
		Stats g_window, g_total;
		template <class Change>
		void Count(const Change& a_change)
		{
			a_change(g_window);
			a_change(g_total);
		}

		struct Draw
		{
			Entry* entry = nullptr;  ///< the light whose own map the engine is drawing, if its kept map is part of it
			const RE::BSShadowLight* light = nullptr;
			std::uint32_t part = 0, parts = 1;
			bool paints = false;
			Rec::Target target = Rec::Target::kFrame;
			winrt::com_ptr<ID3D11DepthStencilView> engineTarget;  // bound when the first draw was sent elsewhere
			Map map;
		};
		Draw g_draw;

		winrt::com_ptr<ID3D11VertexShader> g_coverVS;
		winrt::com_ptr<ID3D11PixelShader> g_joinPS;
		winrt::com_ptr<ID3D11DepthStencilState> g_always, g_nearer;
		winrt::com_ptr<ID3D11RasterizerState> g_scissor, g_noScissor;
		bool g_ready = false;

		// ---- maps ------------------------------------------------------------------------------------------------------------------------------

		const RE::BSGraphics::DepthStencilData* EngineMaps()
		{
			auto* renderer = globals::game::renderer;
			return renderer ? &renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS] : nullptr;
		}

		std::unique_ptr<KeptMap> MakeMap()
		{
			const auto* engine = EngineMaps();
			auto* device = globals::d3d::device;
			if (!engine || !engine->texture || !device)
				return nullptr;
			D3D11_TEXTURE2D_DESC desc{};
			reinterpret_cast<ID3D11Texture2D*>(engine->texture)->GetDesc(&desc);
			DXGI_FORMAT target, view;
			switch (desc.Format) {  // formats whose values pass through the pixel shader unchanged
			case DXGI_FORMAT_R16_TYPELESS:
				target = DXGI_FORMAT_D16_UNORM, view = DXGI_FORMAT_R16_UNORM;
				break;
			case DXGI_FORMAT_R32_TYPELESS:
				target = DXGI_FORMAT_D32_FLOAT, view = DXGI_FORMAT_R32_FLOAT;
				break;
			default:
				return nullptr;
			}
			if (desc.SampleDesc.Count != 1 || desc.MipLevels != 1)
				return nullptr;
			desc.ArraySize = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
			desc.CPUAccessFlags = desc.MiscFlags = 0;
			auto map = std::make_unique<KeptMap>();
			const CD3D11_DEPTH_STENCIL_VIEW_DESC targetDesc(D3D11_DSV_DIMENSION_TEXTURE2D, target);
			const CD3D11_SHADER_RESOURCE_VIEW_DESC viewDesc(D3D11_SRV_DIMENSION_TEXTURE2D, view, 0, 1);
			if (FAILED(device->CreateTexture2D(&desc, nullptr, map->texture.put())) || FAILED(device->CreateDepthStencilView(map->texture.get(), &targetDesc, map->target.put())) ||
				FAILED(device->CreateShaderResourceView(map->texture.get(), &viewDesc, map->view.put())))
				return nullptr;
			++g_madeMaps;
			logger::info("[LightShadows] Kept shadow map {} made: {}x{}, format {}", g_madeMaps, desc.Width, desc.Height, static_cast<int>(desc.Format));
			return map;
		}
		void FreeMap(Entry& a_entry)
		{
			if (a_entry.kept)
				g_freeMaps.push_back(std::move(a_entry.kept));
		}
		/// The light gets a map: a free one, a new one, or that of the light drawn longest ago.
		bool GetMap(Entry& a_entry)
		{
			if (a_entry.kept)
				return true;
			if (g_freeMaps.empty() && g_madeMaps >= kMostMaps) {
				Entry* oldest = nullptr;
				for (auto& [light, other] : g_lights)
					if (other->kept && other->walk + 1 < g_frame && (!oldest || other->walk < oldest->walk))
						oldest = other.get();
				if (!oldest)
					return false;
				oldest->cache.Restart(g_now, g_frame);
				FreeMap(*oldest);
			}
			if (g_freeMaps.empty()) {
				a_entry.kept = MakeMap();
			} else {
				a_entry.kept = std::move(g_freeMaps.back());
				g_freeMaps.pop_back();
			}
			return a_entry.kept != nullptr;
		}

		/// The parts of the pipeline the few draws here use, put back as they were.
		class PipelineScope
		{
		public:
			explicit PipelineScope(ID3D11DeviceContext* a_context) :
				context(a_context)
			{
				context->IAGetInputLayout(layout.put());
				context->IAGetPrimitiveTopology(&topology);
				context->VSGetShader(vs.put(), nullptr, nullptr);
				context->PSGetShader(ps.put(), nullptr, nullptr);
				context->PSGetShaderResources(0, 1, texture.put());
				context->RSGetState(raster.put());
				context->RSGetScissorRects(&scissorCount, scissors);
				context->RSGetViewports(&viewportCount, viewports);
				context->OMGetDepthStencilState(depth.put(), &stencilRef);
				context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, target.put());
				context->IASetInputLayout(nullptr);
				context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				context->VSSetShader(g_coverVS.get(), nullptr, 0);
			}
			~PipelineScope()
			{
				context->IASetInputLayout(layout.get());
				context->IASetPrimitiveTopology(topology);
				context->VSSetShader(vs.get(), nullptr, 0);
				context->PSSetShader(ps.get(), nullptr, 0);
				ID3D11ShaderResourceView* const none = nullptr;
				context->PSSetShaderResources(0, 1, &none);
				context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, target.get());
				ID3D11ShaderResourceView* const before = texture.get();
				context->PSSetShaderResources(0, 1, &before);
				context->RSSetState(raster.get());
				context->RSSetScissorRects(scissorCount, scissors);
				context->RSSetViewports(viewportCount, viewports);
				context->OMSetDepthStencilState(depth.get(), stencilRef);
				for (auto* view : targets)
					if (view)
						view->Release();
			}
			PipelineScope(const PipelineScope&) = delete;
			PipelineScope& operator=(const PipelineScope&) = delete;

		private:
			ID3D11DeviceContext* context;
			winrt::com_ptr<ID3D11InputLayout> layout;
			D3D11_PRIMITIVE_TOPOLOGY topology{};
			winrt::com_ptr<ID3D11VertexShader> vs;
			winrt::com_ptr<ID3D11PixelShader> ps;
			winrt::com_ptr<ID3D11ShaderResourceView> texture;
			winrt::com_ptr<ID3D11RasterizerState> raster;
			UINT scissorCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE, viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			winrt::com_ptr<ID3D11DepthStencilState> depth;
			UINT stencilRef = 0;
			ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			winrt::com_ptr<ID3D11DepthStencilView> target;
		};

		void ClearParts(const KeptMap& a_map, const std::vector<Rect>& a_parts, int a_width, int a_height)
		{
			auto* context = globals::d3d::context;
			PipelineScope scope(context);
			const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(a_width), static_cast<float>(a_height), 0.0f, 1.0f };
			context->PSSetShader(nullptr, nullptr, 0);
			context->OMSetRenderTargets(0, nullptr, a_map.target.get());
			context->OMSetDepthStencilState(g_always.get(), 0);
			context->RSSetState(g_scissor.get());
			context->RSSetViewports(1, &viewport);
			for (const auto& part : a_parts) {
				const D3D11_RECT rect{ part.x0, part.y0, part.x1, part.y1 };
				context->RSSetScissorRects(1, &rect);
				context->Draw(3, 0);
			}
		}
		/// The nearer of the kept map and the light's map, into the latter, inside a viewport.
		void Join(const KeptMap& a_map, ID3D11DepthStencilView* a_slice, const float (&a_viewport)[4])
		{
			auto* context = globals::d3d::context;
			PipelineScope scope(context);
			ID3D11ShaderResourceView* const view = a_map.view.get();
			const D3D11_VIEWPORT viewport{ a_viewport[0], a_viewport[1], a_viewport[2], a_viewport[3], 0.0f, 1.0f };
			context->RSSetViewports(1, &viewport);
			context->OMSetRenderTargets(0, nullptr, a_slice);
			context->PSSetShaderResources(0, 1, &view);
			context->PSSetShader(g_joinPS.get(), nullptr, 0);
			context->OMSetDepthStencilState(g_nearer.get(), 0);
			context->RSSetState(g_noScissor.get());
			context->Draw(3, 0);
		}

		// ---- the scene walk --------------------------------------------------------------------------------------------------------------------

		/// The culling process whose walk is being recorded or shortened, set for the length of one call of the engine's function on this
		/// thread. The lights' walks use two processes (1431D28E0, 143202AE0) that one function of the game refers to (1412D6BB0); any other
		/// walk with one of them would be outside that call or on another thread, and is left alone.
		std::atomic<const void*> g_process{ nullptr };
		DWORD g_walkThread = 0;
		Rec* g_record = nullptr;             // null: the light is walked once more, the whole way
		std::vector<const void*> g_handed;  // the shapes the first walk handed to the light; the second leaves them out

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
				if (!g_record) {
					func(a_process, a_object, a_group);
					return;
				}
				const auto step = g_record->Enter(a_object);
				if (step.forward)
					func(a_process, a_object, a_group);
				g_record->Leave(step);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		/// ... ::AppendVirtual (vfunc 0x18): the walk hands a shape over.
		template <bool Parabolic>
		struct CullingProcess_Append
		{
			static void thunk(void* a_process, RE::NiAVObject* a_object, std::uint32_t a_group)
			{
				if (a_process == g_process.load(std::memory_order_relaxed) && GetCurrentThreadId() == g_walkThread) {
					if (g_record) {
						g_record->Append(a_object);
						g_handed.push_back(a_object);
					} else if (std::binary_search(g_handed.begin(), g_handed.end(), static_cast<const void*>(a_object), std::less<const void*>{})) {
						return;  // its passes are registered: once more would reuse them while they are in the light's lists (1412C7220)
					}
				}
				func(a_process, a_object, a_group);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct WalkScope
		{
			WalkScope(Rec* a_record, bool a_spot)
			{
				static const void* const processes[2] = { reinterpret_cast<const void*>(REL::ID(527898).address()), reinterpret_cast<const void*>(REL::ID(527895).address()) };
				g_record = a_record;
				if (a_record)
					g_handed.clear();
				else
					std::sort(g_handed.begin(), g_handed.end(), std::less<const void*>{});
				g_walkThread = GetCurrentThreadId();
				g_process.store(processes[a_spot], std::memory_order_relaxed);
			}
			~WalkScope()
			{
				g_process.store(nullptr, std::memory_order_relaxed);
				g_record = nullptr;
			}
		};

		std::uint64_t Fold(std::uint64_t a_hash, const void* a_data, std::size_t a_size)
		{
			const auto* bytes = static_cast<const std::uint8_t*>(a_data);
			for (std::size_t i = 0; i + 4 <= a_size; i += 4)
				a_hash = (a_hash ^ At<std::uint32_t>(bytes, i)) * 0x100000001B3ull;
			return a_hash;
		}
		/// What a portal-strict light sees of each room (BSCompoundFrustum, tested by 140D5A2B0), as the engine has just made it for this
		/// frame: groups of six planes, 0x70 bytes each with a walk's own marks from 0x60 on, and tests of 12 bytes that refer to them.
		std::uint64_t RoomsOf(const RE::BSCullingProcess* a_process)
		{
			const auto* portals = a_process ? At<const RE::BSPortalGraphEntry*>(a_process, 0x30190) : nullptr;
			if (!portals)
				return 0;
			std::uint64_t all = 1;
			for (const auto& [node, frustum] : portals->nodes) {
				std::uint64_t hash = Fold(0xCBF29CE484222325ull, &node, sizeof(node));
				if (frustum) {
					const auto* planes = reinterpret_cast<const std::uint8_t*>(frustum->unk00.data());
					for (std::uint32_t i = 0; planes && i < std::min<std::uint32_t>(frustum->unk00.size(), frustum->unkB8); ++i)
						hash = Fold(hash, planes + i * std::size_t{ 0x70 }, 0x60);
					if (frustum->unk18.data())
						hash = Fold(hash, frustum->unk18.data(), std::min<std::uint32_t>(frustum->unk18.size(), frustum->unkBC) * std::size_t{ 12 });
					hash = Fold(hash, &frustum->frustumPlanes, 0x60);
					const std::uint32_t numbers[3] = { frustum->unkB8, frustum->unkBC, frustum->unkC4 & 0xFFu };
					hash = Fold(hash, numbers, sizeof(numbers));
				}
				all += hash * (hash | 1);  // in whatever order the table has them
			}
			return all;
		}

		bool ReadKey(RE::BSShadowLight* a_light, const Entry& a_entry, ViewKey& o_key)
		{
			std::memset(&o_key, 0, sizeof(o_key));
			const auto& data = a_light->GetRuntimeData();
			const auto* maps = EngineMaps();
			const std::uint32_t count = a_light->shadowMapCount;
			if (!maps || !maps->texture || count < 1 || count > (a_entry.spot ? 1u : 2u) || data.shadowmapDescriptors.size() < count || !data.shadowmapDescriptors[0].camera ||
				!data.shadowmapDescriptors[0].clearRenderTarget)  // the slice is cleared with the first of its maps
				return false;
			const auto& camera = *data.shadowmapDescriptors[0].camera;
			std::memcpy(o_key.world, &camera.world, sizeof(o_key.world));
			const auto& f = camera.GetRuntimeData2().viewFrustum;
			const float frustum[7] = { f.fLeft, f.fRight, f.fTop, f.fBottom, f.fNear, f.fFar, f.bOrtho ? 1.0f : 0.0f };
			std::memcpy(o_key.frustum, frustum, sizeof(frustum));
			o_key.radius = a_entry.radius;
			o_key.bias = data.shadowBiasScale;
			o_key.maps = count;
			// 141305240 takes the walk's settings from the descriptor's process, 14132E140 the rooms from the light's.
			const auto* process = data.shadowmapDescriptors[0].cullingProcess;
			o_key.strict = a_light->portalStrict ? 1u : 0u;
			if (o_key.strict)
				o_key.rooms = RoomsOf(a_entry.spot ? process : a_light->cullingProcess);
			if (a_entry.spot && process) {
				o_key.strict |= process->ignorePreprocess ? 2u : 0u;
				if (process->doCustomCullPlanes)
					std::memcpy(o_key.planes, &process->customCullPlanes, sizeof(o_key.planes));
			}
			o_key.texture = maps->texture;
			return true;
		}

		RE::NiAVObject* SceneRoot()
		{
			// The third child of the shadow scene node: where 141305240 and 14132E140 start.
			auto* state = globals::game::smState;
			auto* scene = state ? state->shadowSceneNode[0] : nullptr;
			if (!scene)
				return nullptr;
			const auto kids = EngineScene::Kids(scene);
			return kids.size() > 3 ? kids[3] : nullptr;
		}

		void DrawPlain(Plain a_why, Entry* a_entry)
		{
			Count([a_why](Stats& s) { ++s.plain[static_cast<std::size_t>(a_why)]; });
			if (a_entry) {
				a_entry->walk = g_frame;
				a_entry->why = a_why;
			}
		}

		// ---- steady lights ---------------------------------------------------------------------------------------------------------------------

		std::vector<std::pair<RE::NiPointer<RE::NiLight>, std::pair<RE::NiPoint3, float>>> g_pinned;  // what SteadyScopes put aside

		void UpdateSteady(RE::BSShadowLight* a_light, Entry& a_entry)
		{
			const auto* light = a_light->light.get();
			a_entry.steady = false;
			if (!light)
				return;
			a_entry.position = light->world.translate;
			a_entry.pinned = false;
			Util::LightCensus::ClassEntry known;
			if (light->parent && Util::LightCensus::PeekCached(a_light, &known) && known.traits.moveAmplitude > 0.0f) {
				const auto& l = light->local.translate;
				const float local[3] = { l.x, l.y, l.z };
				if (Util::SteadyLight::AtRest(local, true, known.traits.moveAmplitude)) {
					a_entry.position = light->parent->world.translate;
					a_entry.pinned = true;
				}
			}
			a_entry.radius = a_entry.held.Update(light->GetLightRuntimeData().radius.x, g_now);
			a_entry.steady = true;
		}

		/// The start of a frame's work on the lights (Main's PlayerView, before the engine updates them).
		void BeginFrame()
		{
			++g_frame;
			g_now = Seconds();
			auto* state = globals::game::smState;
			if (auto* scene = state ? state->shadowSceneNode[0] : nullptr)
				for (const auto& pointer : scene->GetRuntimeData().activeShadowLights) {
					auto* light = pointer.get();
					if (!light || light->IsDirectionalLight())
						continue;
					auto& entry = g_lights[light];
					if (!entry)
						entry = std::make_unique<Entry>();
					if (entry->niLight != light->light.get() || entry->spot != light->IsSpotLight()) {  // new, or another light at the same address
						entry->niLight = light->light.get();
						entry->spot = light->IsSpotLight();
						entry->held = {};
						entry->cache.Restart(g_now, g_frame);
					}
					entry->seen = g_frame;
					entry->seenAt = g_now;
					UpdateSteady(light, *entry);
				}
			// A light that was not walked last frame did not see what was written before it: its record ends.
			if (!g_writtenOld.empty())
				for (auto& [light, entry] : g_lights)
					if (entry->walk + 1 < g_frame && entry->cache.Now() != Cache::State::kPlain)
						entry->cache.Restart(g_now, g_frame);
			g_writtenOld.swap(g_written);
			g_written.clear();
			TakeNotes();
			std::erase_if(g_lights, [](auto& a_pair) {
				auto& entry = *a_pair.second;
				if (entry.walk + 1 >= g_frame)
					return false;
				if (entry.cache.Now() != Cache::State::kPlain && g_now - entry.cache.lastNow >= kForgetSeconds)
					entry.cache.Restart(g_now, g_frame);
				if (entry.cache.Now() == Cache::State::kPlain)
					FreeMap(entry);
				return entry.seen != g_frame && g_now - entry.seenAt >= kForgetSeconds;
			});
			const bool any = std::any_of(g_lights.begin(), g_lights.end(), [](const auto& a_pair) { return a_pair.second->cache.Now() != Cache::State::kPlain; });
			if (!any && detail::watching) {
				detail::watching = false;
				for (auto& bits : g_watchBits)
					bits.store(0, std::memory_order_relaxed);
				TakeNotes();
				g_written.clear();
				g_writtenOld.clear();
			}
		}

		/// The engine's update of the lights (ID 99703, called by PlayerView +0x194): a portal-strict light's view through the doors is made here.
		struct UpdateLights
		{
			static std::uintptr_t thunk(std::uintptr_t a1, std::uintptr_t a2, std::uintptr_t a3, std::uintptr_t a4)
			{
				BeginFrame();
				SteadyScope steady;
				return func(a1, a2, a3, a4);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		/// BSShadowFrustumLight / BSShadowParabolicLight::SetFrameCamera (vfunc 0x10): places the shadow camera.
		template <bool Spot>
		struct BSShadowLight_SetFrameCamera
		{
			static bool thunk(RE::BSShadowLight* a_light, const RE::NiCamera* a_camera)
			{
				SteadyScope steady(a_light);
				return func(a_light, a_camera);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// ---- the draws -------------------------------------------------------------------------------------------------------------------------

		/// The view the engine drew with: the shader's CameraViewProj and eye, and the viewport, all from RendererShadowState (what is bound in
		/// D3D follows it at the next draw only). False: no footprints can be made of it; the viewport is right all the same.
		bool ReadView(bool a_spot, std::uint32_t a_part, View& o_view)
		{
			std::memset(&o_view, 0, sizeof(o_view));
			auto* state = globals::game::shadowState;
			const D3D11_VIEWPORT viewport = state->GetRuntimeData().viewPort;
			const auto camera = state->GetRuntimeData().cameraData.getEye();
			const auto eye = state->GetRuntimeData().posAdjust.getEye();
			DirectX::XMFLOAT4X4 m;
			DirectX::XMStoreFloat4x4(&m, DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(&camera.viewProjMat)));
			for (int r = 0; r < 4; ++r)
				for (int c = 0; c < 4; ++c)
					o_view.matrix[r][c] = m.m[c][r];  // the engine's row vectors
			o_view.eye[0] = eye.x, o_view.eye[1] = eye.y, o_view.eye[2] = eye.z;
			o_view.viewport[0] = viewport.TopLeftX, o_view.viewport[1] = viewport.TopLeftY, o_view.viewport[2] = viewport.Width, o_view.viewport[3] = viewport.Height;
			o_view.kind = a_spot ? View::Kind::kPerspective : View::Kind::kParaboloid;
			o_view.side = a_part ? -1.0f : 1.0f;
			if (a_spot)
				return true;
			// The paraboloid's bound assumes a rigid view (any uniform scale), and w = 1: the shader hands the matrix' w on, by which the map's
			// coordinates are divided.
			auto& v = o_view.matrix;
			if (v[3][0] != 0.0f || v[3][1] != 0.0f || v[3][2] != 0.0f || !(std::abs(v[3][3] - 1.0f) < 1e-6f))
				return false;
			float length[3];
			for (int r = 0; r < 3; ++r)
				length[r] = std::sqrt(v[r][0] * v[r][0] + v[r][1] * v[r][1] + v[r][2] * v[r][2]);
			const auto dot = [&v](int a, int b) { return v[a][0] * v[b][0] + v[a][1] * v[b][1] + v[a][2] * v[b][2]; };
			const float scale = length[0];
			if (!(scale > 1e-6f) || std::abs(length[1] / scale - 1.0f) > 1e-3f || std::abs(length[2] / scale - 1.0f) > 1e-3f ||
				std::abs(dot(0, 1)) + std::abs(dot(0, 2)) + std::abs(dot(1, 2)) > 3e-3f * scale * scale)
				return false;
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 4; ++c)
					v[r][c] /= scale;
			return true;
		}

		void BeginMap()
		{
			auto& entry = *g_draw.entry;
			auto& cache = entry.cache;
			const auto& plan = cache.ThisFrame();
			auto* context = globals::d3d::context;
			if (g_draw.part == 0) {
				const bool sorts = cache.record.PrepareDraws();
				g_draw.paints = plan.paintAll || !plan.clear.empty() || cache.record.Paints();
				detail::sorting = sorts;
				std::memset(&g_draw.map, 0, sizeof(g_draw.map));
				if (g_draw.paints) {
					Util::GpuPhaseScope scope(Util::GpuScope::ShadowCopy);
					if (plan.paintAll)
						context->ClearDepthStencilView(entry.kept->target.get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
					else if (!plan.clear.empty())
						ClearParts(*entry.kept, plan.clear, cache.Views().width, cache.Views().height);
					Count([&plan](Stats& s) { plan.paintAll ? ++s.wholeMaps : s.parts += static_cast<std::uint32_t>(plan.clear.size()); });
				} else {
					Util::GpuPhaseScope scope(Util::GpuScope::ShadowCopy);
					const std::uint32_t slice = g_draw.light->GetRuntimeData().shadowmapDescriptors[0].shadowmapIndex;
					context->CopySubresourceRegion(reinterpret_cast<ID3D11Resource*>(EngineMaps()->texture), D3D11CalcSubresource(0, slice, 1), 0, 0, 0, entry.kept->texture.get(), 0, nullptr);
					Count([](Stats& s) { ++s.copies; });
				}
			}
			g_draw.target = Rec::Target::kFrame;
		}
		void EndMap()
		{
			auto& entry = *g_draw.entry;
			auto& cache = entry.cache;
			auto* context = globals::d3d::context;
			if (g_draw.engineTarget) {
				context->OMSetRenderTargets(0, nullptr, g_draw.engineTarget.get());
				g_draw.engineTarget = nullptr;
			}
			View view;
			const bool known = ReadView(entry.spot, g_draw.part, view);
			if (known && g_draw.map.count == g_draw.part)
				g_draw.map.views[g_draw.map.count++] = view;
			const auto* maps = EngineMaps();
			if (g_draw.paints) {
				Util::GpuPhaseScope scope(Util::GpuScope::ShadowCopy);
				const std::uint32_t slice = g_draw.light->GetRuntimeData().shadowmapDescriptors[0].shadowmapIndex;
				Join(*entry.kept, reinterpret_cast<ID3D11DepthStencilView*>(maps->views[std::min(slice, 7u)]), view.viewport);
				Count([](Stats& s) { ++s.joins; });
			}
			if (g_draw.part + 1 < g_draw.parts)
				return;
			detail::sorting = false;
			D3D11_TEXTURE2D_DESC desc{};
			reinterpret_cast<ID3D11Texture2D*>(maps->texture)->GetDesc(&desc);
			g_draw.map.width = static_cast<int>(desc.Width), g_draw.map.height = static_cast<int>(desc.Height);
			if (g_draw.map.count != g_draw.parts)
				g_draw.map.count = 0;  // no footprints: a change means the whole map
			cache.SetMap(g_draw.map);
			entry.unpainted = false;
			cache.record.FinishDraws();
		}

		/// BSShadowFrustumLight / BSShadowParabolicLight::RenderShadowmaps -> BSShadowLight::RenderShadowmap (ID 100820), for the light's own map
		/// (a spot light's character maps come from another call).
		template <bool Spot>
		struct RenderOwnMap
		{
			static void thunk(RE::BSShadowLight* a_light, RE::BSShadowLight::ShadowmapDescriptor* a_descriptor, std::uintptr_t a_lightNumber, std::uintptr_t a_flags)
			{
				const auto it = g_lights.find(a_light);
				if (it != g_lights.end() && it->second->walk == g_frame && it->second->cache.ThisFrame().kept) {
					g_draw.entry = it->second.get();
					g_draw.light = a_light;
					g_draw.parts = a_light->shadowMapCount;
					g_draw.part = static_cast<std::uint32_t>(a_descriptor - a_light->GetRuntimeData().shadowmapDescriptors.data());
				}
				func(a_light, a_descriptor, a_lightNumber, a_flags);
				g_draw.entry = nullptr;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		/// RenderShadowmap +0x167: the slice is bound and cleared; this draws the batches of the walk.
		struct DrawBatches
		{
			static void thunk(std::uintptr_t a_camera, std::uintptr_t a_accumulator, std::uintptr_t a_flags, std::uintptr_t a4)
			{
				if (!g_draw.entry) {
					func(a_camera, a_accumulator, a_flags, a4);
					return;
				}
				BeginMap();
				func(a_camera, a_accumulator, a_flags, a4);
				EndMap();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool IsCallTo(std::uintptr_t a_site, std::uintptr_t a_target)
		{
			return At<std::uint8_t>(reinterpret_cast<const void*>(a_site), 0) == 0xE8 &&
			       a_site + 5 + static_cast<std::intptr_t>(At<std::int32_t>(reinterpret_cast<const void*>(a_site), 1)) == a_target;
		}
	}

	void detail::SortPass(const RE::BSRenderPass* a_pass)
	{
		g_draw.target = a_pass && g_draw.entry ? g_draw.entry->cache.record.OnDraw(a_pass->geometry) : Rec::Target::kFrame;
		if (g_draw.target == Rec::Target::kKept)
			Count([](Stats& s) { ++s.stillDraws; });
	}

	void detail::BindTarget(ID3D11DeviceContext* a_context)
	{
		if (!g_draw.entry || a_context != globals::d3d::context)
			return;
		// The engine binds its target lazily, so what is bound is asked for at every draw while draws are being sorted.
		winrt::com_ptr<ID3D11DepthStencilView> bound;
		a_context->OMGetRenderTargets(0, nullptr, bound.put());
		auto* const kept = g_draw.entry->kept->target.get();
		const bool ours = bound.get() == kept;
		if (g_draw.target == Rec::Target::kFrame) {
			if (ours)
				a_context->OMSetRenderTargets(0, nullptr, g_draw.engineTarget.get());
			return;
		}
		if (!ours)
			g_draw.engineTarget = bound;
		if (!ours)
			a_context->OMSetRenderTargets(0, nullptr, kept);
	}

	void detail::NoteWrite(const ID3D11Resource* a_resource)
	{
		const std::size_t bit = WatchBit(a_resource);
		if (!(g_watchBits[bit >> 6].load(std::memory_order_relaxed) >> (bit & 63) & 1))
			return;
		const std::scoped_lock lock(g_noteLock);
		if (std::find(g_noted.begin(), g_noted.end(), a_resource) == g_noted.end())
			g_noted.push_back(a_resource);
		g_anyNoted.store(true, std::memory_order_release);
	}

	SteadyScope::SteadyScope(RE::BSShadowLight* a_light) :
		first(g_pinned.size())
	{
		const auto pin = [](const RE::BSShadowLight* a_shadowLight, const Entry& a_entry) {
			auto* light = a_shadowLight->light.get();
			if (!light || !a_entry.steady || a_entry.seen != g_frame)
				return;
			auto& radius = light->GetLightRuntimeData().radius.x;
			if (!a_entry.pinned && radius == a_entry.radius)
				return;
			g_pinned.emplace_back(RE::NiPointer<RE::NiLight>(light), std::pair{ light->world.translate, radius });
			if (a_entry.pinned)
				light->world.translate = a_entry.position;
			radius = a_entry.radius;
		};
		if (!g_installed)
			return;
		if (a_light) {
			if (const auto it = g_lights.find(a_light); it != g_lights.end())
				pin(a_light, *it->second);
		} else {
			for (const auto& [light, entry] : g_lights)
				if (entry->seen == g_frame)
					pin(light, *entry);
		}
	}
	SteadyScope::~SteadyScope()
	{
		for (; g_pinned.size() > first; g_pinned.pop_back()) {
			const auto& [light, before] = g_pinned.back();
			light->world.translate = before.first;
			light->GetLightRuntimeData().radius.x = before.second;
		}
	}

	void Collect(RE::BSShadowLight* a_light, uint32_t* a_lightNumber, uint32_t a_selected, void* a_objects, Walk a_walk)
	{
		SteadyScope steady(a_light);
		const auto it = g_lights.find(a_light);
		Entry* const entry = it != g_lights.end() && it->second->seen == g_frame ? it->second.get() : nullptr;
		const auto plain = [&](Plain a_why, bool a_forget) {
			if (a_forget && entry && entry->cache.Now() != Cache::State::kPlain)
				entry->cache.Restart(g_now, g_frame);
			DrawPlain(a_why, entry);
			a_walk(a_light, a_lightNumber, a_selected, a_objects);
		};
		if (!g_installed || !g_ready)
			return plain(Plain::kNotInstalled, true);
		if (!entry)  // its first frame
			return plain(Plain::kWatching, true);
		if (!entry->steady)
			return plain(Plain::kUnreadable, true);
		const auto& data = a_light->GetRuntimeData();
		if (a_objects || !data.cullingObjects.empty())
			return plain(Plain::kObjectList, true);
		if (data.shadowSceneNodeIndex != 0)
			return plain(Plain::kOtherScene, true);
		ViewKey key;
		auto* const root = SceneRoot();
		if (!root || !ReadKey(a_light, *entry, key))
			return plain(Plain::kUnreadable, true);
		if (entry->unpainted) {  // planned, but the light was not drawn: the kept map is not what the record says
			entry->unpainted = false;
			entry->cache.Restart(g_now, g_frame);
		}

		if (std::memcmp(&key, &entry->key, sizeof(key)) != 0) {
			auto before = entry->key;
			before.rooms = key.rooms;
			entry->roomsOnly = std::memcmp(&key, &before, sizeof(key)) == 0;
			entry->key = key;
		}

		auto& cache = entry->cache;
		auto* const timeline = Util::GpuPhaseTimeline::GetSingleton();
		const std::uint32_t mark = *a_lightNumber <= 0x1E ? 1u << *a_lightNumber : 0u;  // as 14132CFD0 and 14132E140
		bool noMemory = false;
		{
			Util::GpuPhaseScope scope(Util::GpuScope::ShadowCheck);
			const double start = Seconds();
			TakeNotes();
			const bool mayPaint = cache.Now() == Cache::State::kWatching && g_paintedFrame != g_frame && NeedsMap(a_light);
			noMemory = mayPaint && !GetMap(*entry);
			const auto& plan = cache.Begin(key, root, g_frame, g_now, mark, mayPaint && !noMemory);
			if (plan.kept && plan.paintAll)
				g_paintedFrame = g_frame;
			timeline->NoteLightCheck(static_cast<float>((Seconds() - start) * 1000.0), plan.kept);
		}
		entry->walk = g_frame;
		const auto& plan = cache.ThisFrame();
		const std::uint32_t before = *a_lightNumber;
		if (plan.walk == Cache::Walk::kPlain) {
			DrawPlain(noMemory ? Plain::kNoMemory : cache.Now() == Cache::State::kWatching ? Plain::kWatching : entry->roomsOnly ? Plain::kRoomsChange : Plain::kViewChanges, entry);
			a_walk(a_light, a_lightNumber, a_selected, a_objects);
			return;
		}
		{
			WalkScope walk(&cache.record, entry->spot);
			a_walk(a_light, a_lightNumber, a_selected, a_objects);
		}
		const std::uint32_t missed = cache.record.Missed();
		if (!cache.EndWalk()) {
			// Walked once more, the whole way, for what the first walk passed by. What that one handed over stays registered (nothing at the start
			// of a walk takes it back: 1412CC6A0 is empty, 1412D7200 and 140D51100 touch the culling process only).
			timeline->NoteLightCheck(0.0f, false);
			DrawPlain(Plain::kContradicted, entry);
			*a_lightNumber = before;
			WalkScope walk(nullptr, entry->spot);
			a_walk(a_light, a_lightNumber, a_selected, a_objects);
			return;
		}
		if (!plan.kept) {
			DrawPlain(Plain::kWatching, entry);
			return;
		}
		Count([](Stats& s) { ++s.stillFrames; });
		entry->why = Plain::kCount;
		entry->unpainted = plan.paintAll || !plan.clear.empty() || cache.record.Paints();
		static bool said = false;
		if (missed && !std::exchange(said, true))
			logger::warn("[LightShadows] Light {}: {} objects appeared between the check and the walk (drawn all the same; said once)", fmt::ptr(a_light), missed);
	}

	void SetupResources()
	{
		if (!g_installed || g_ready)
			return;
		auto* device = globals::d3d::device;
		g_coverVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\LightShadowCache.hlsl", {}, "vs_5_0")));
		g_joinPS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\LightShadowCache.hlsl", {}, "ps_5_0")));
		CD3D11_DEPTH_STENCIL_DESC depth(D3D11_DEFAULT);
		depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
		HRESULT result = device->CreateDepthStencilState(&depth, g_always.put());
		depth.DepthFunc = D3D11_COMPARISON_LESS;
		if (SUCCEEDED(result))
			result = device->CreateDepthStencilState(&depth, g_nearer.put());
		CD3D11_RASTERIZER_DESC raster(D3D11_DEFAULT);
		raster.CullMode = D3D11_CULL_NONE;
		if (SUCCEEDED(result))
			result = device->CreateRasterizerState(&raster, g_noScissor.put());
		raster.ScissorEnable = TRUE;
		if (SUCCEEDED(result))
			result = device->CreateRasterizerState(&raster, g_scissor.put());
		g_ready = SUCCEEDED(result) && g_coverVS && g_joinPS;
		if (!g_ready)
			logger::error("[LightShadows] A shader or state could not be made: lights' shadow maps are drawn the game's way");
	}

	bool Installed() { return g_installed; }

	void InstallHooks()
	{
		if (REL::Module::IsVR() || REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
			return;
		const auto slot = [](REL::VariantID a_table, std::size_t a_index) { return reinterpret_cast<const std::uintptr_t*>(a_table.address())[a_index]; };
		const std::uintptr_t updateLights = REL::ID(35560).address() + 0x194, spotMap = REL::ID(101613).address() + 0x16, pointMap = REL::ID(101624).address() + 0x78,
							 batches = REL::ID(100820).address() + 0x167;
		const bool asExpected = IsCallTo(updateLights, REL::ID(99703).address()) && IsCallTo(spotMap, REL::ID(100820).address()) &&
		                        IsCallTo(pointMap, REL::ID(100820).address()) && IsCallTo(batches, REL::ID(99789).address()) &&
		                        slot(RE::VTABLE_BSShadowFrustumLight[0], 0x10) == REL::ID(101615).address() && slot(RE::VTABLE_BSShadowParabolicLight[0], 0x10) == REL::ID(101622).address() &&
		                        slot(RE::VTABLE_BSCullingProcess[0], 0x16) == REL::ID(74804).address() && slot(RE::VTABLE_BSParabolicCullingProcess[0], 0x16) == REL::ID(101597).address() &&
		                        slot(RE::VTABLE_BSCullingProcess[0], 0x18) == REL::ID(74807).address() && slot(RE::VTABLE_BSParabolicCullingProcess[0], 0x18) == REL::ID(74807).address();
		if (!asExpected) {
			logger::warn("[LightShadows] The game's code is not as expected (another plugin?): lights' shadow maps are drawn the game's way");
			return;
		}
		stl::write_thunk_call<UpdateLights>(updateLights);
		stl::write_thunk_call<RenderOwnMap<true>>(spotMap);
		stl::write_thunk_call<RenderOwnMap<false>>(pointMap);
		stl::write_thunk_call<DrawBatches>(batches);
		stl::write_vfunc<0x10, BSShadowLight_SetFrameCamera<true>>(RE::VTABLE_BSShadowFrustumLight[0]);
		stl::write_vfunc<0x10, BSShadowLight_SetFrameCamera<false>>(RE::VTABLE_BSShadowParabolicLight[0]);
		stl::write_vfunc<0x16, CullingProcess_Process1<false>>(RE::VTABLE_BSCullingProcess[0]);
		stl::write_vfunc<0x16, CullingProcess_Process1<true>>(RE::VTABLE_BSParabolicCullingProcess[0]);
		stl::write_vfunc<0x18, CullingProcess_Append<false>>(RE::VTABLE_BSCullingProcess[0]);
		stl::write_vfunc<0x18, CullingProcess_Append<true>>(RE::VTABLE_BSParabolicCullingProcess[0]);
		g_installed = true;
		logger::info("[LightShadows] Installed: still objects stay in the lights' kept shadow maps");
	}

}
