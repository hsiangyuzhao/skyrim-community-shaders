#pragma once
// (S3.1a C6, specs\spec-s31.md section 4.2 option A; tools\screfrender\s31-definitions.md S31.3) The Selector's inputs as plain data:
// one LightIn per listed light (in list order, duplicates kept) and a FrameIn per frame, filled before Select by Gather (SelectorGather.h)
// from a source: the engine (SelectorEngine.cpp: the SEH readers, the light registry, the census through Peek, Light Limit Fix) or
// tools\screplay's synthetic source. Select (PointLights.cpp) reads only these. The reads it made with side effects (the census marks an entry
// asked; the Mirror Check counts disagreements) are logged in SelectorAsks and repeated by the adapter after Select, in Select's order. Old
// classify mode (the census reads new lights inside Select, in rule order) passes a callback instead (spec-s31 Q11). No RE:: type is used
// beyond opaque pointers (forward declarations).

#include <cstdint>
#include <vector>

#include "Utils/LightCensus.h"

namespace RE
{
	class BSLight;
	class NiLight;
	class NiNode;
}

namespace RayTracingPointLights
{
	class Selector;
	struct Config;
	struct GpuSource;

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
		// (54k) The NiLight is there but hidden (read for the light-input recording only: nothing else is filled and niLight stays null, so the
		// selection skips it as before). In the struct's tail padding: its size is unchanged.
		bool hidden = false;
	};

	/// (46x) The rooms (BSMultiBoundRoom) and portal shared nodes a portal-strict light lights (Light Limit Fix's room nodes).
	struct RoomRead
	{
		RE::NiNode* nodes[32]{};
		std::uint32_t count = 0;
		bool overflow = false;
	};

	/// (46x) A room's world box (its multibound's AABB), read once per frame per room node.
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

	/// Light Limit Fix's constants the selection uses (LightLimitFix.h; static_asserts in SelectorEngine.cpp keep them equal).
	inline constexpr std::uint32_t kLightFlagInverseSquare = 1u << 10;
	inline constexpr float kPresenceSeconds = 0.28f;

	/// One listed light, in list order (duplicates kept), as Select reads it.
	struct LightIn
	{
		RE::BSLight* light = nullptr;  // the key (an opaque pointer value: hashing and pointer sorts unchanged)
		bool readOk = false;           // the SEH light read succeeded
		LightRead read;
		bool roomsAsked = false;  // the rooms were read (interior frames, a portal-strict light with a portal graph)
		bool roomsOk = false;
		RoomRead rooms;
		// The census cache's entry as ClassifyCached would find it (new classify mode; read by PeekCached, not marked): Select applies
		// CachedCategory with the radius of each ask.
		bool censusHit = false;
		Util::LightCensus::ClassEntry censusEntry;
		std::uint32_t registrySerial = 0;  // the light registry's serial (SerialOf)
		float presence = -1.0f;            // Light Limit Fix's presence share (PresenceShare; < 0: Lights Fade In and Out off)
	};

	/// Old classify mode: the census asked inside Select (ClassifyCached with a budget: it reads new lights and fills the cache in rule order).
	using ClassifyFn = bool (*)(RE::BSLight* a_light, float a_radius, std::uint32_t a_frame, std::uint32_t& a_budget, Util::LightCensus::Category& o_category,
		Util::LightCensus::Traits* o_traits);

	/// One frame's inputs.
	struct FrameIn
	{
		bool sceneReady = false;       // the shadow scene node exists
		bool listOk = false;           // the light registry gave this frame's list
		bool keepSlotlessLit = false;  // LightLimitFix::KeepSlotlessLitActive
		bool mirror = false;           // the Light Registry Mirror Check runs this frame (its answers: legacy wins)
		std::uint32_t classifyBudget = 0;  // ConsumerClassifyBudget (0 in new classify mode)
		ClassifyFn classify = nullptr;     // old classify mode (null: the census answers are LightIn's)
		std::vector<LightIn> lights;
		std::vector<RoomBox> roomBoxes;  // every room node of the gathered rooms
		const void* player = nullptr;    // the player reference (third-person carrier)
		// Diagnostics only (no output depends on them but Stats::cpuMs and the probe frame's census ids).
		std::int64_t (*qpc)() = nullptr;
		double msPerTick = 0.0;
		void (*logSpot)(const RE::BSLight*, const LightRead&, bool) = nullptr;
		std::uint64_t (*stableId)(RE::BSLight*) = nullptr;
	};

	/// The registry / census reads Select made, in its order, for the adapter to repeat with their side effects after Select (the census
	/// marks an entry asked; while the Mirror Check runs, the registry counts its disagreements). Repeating gives the same answers: nothing
	/// between the reads changes what they read.
	struct SelectorAsks
	{
		struct Classify
		{
			RE::BSLight* light;
			float radius;
		};
		struct History
		{
			const RE::BSLight* light;
			const void* historyNiLight;
			std::uint32_t historySerial;
			const void* niLight;
		};
		std::vector<Classify> classify;              // new classify mode, every ask
		std::vector<History> history;                // Mirror Check frames only
		std::vector<const RE::BSLight*> presence;    // Mirror Check frames only
		void Clear()
		{
			classify.clear();
			history.clear();
			presence.clear();
		}
	};

	/// (SelectorGather.h) The engine's source of FrameIn: Gather + the side effects around Select, then the asks repeated (SelectorEngine.cpp).
	struct SelectorRun
	{
		FrameIn in;
		SelectorAsks asks;
	};
	/// Runs one selection on the engine: SetHolder, Gather, Select, the asks repeated, the census trim (the order of PointLights.cpp at
	/// the S2.2a-fix HEAD relative to every read and side effect).
	std::uint32_t SelectOnEngine(Selector& a_selector, const Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4],
		std::uint32_t a_frame, GpuSource* o_sources);
	/// (54g) The last SelectOnEngine's run (its gathered inputs and the asks Select made), on this thread; and a fresh SEH read of one light (as
	/// Gather reads it). For the Mirror Check's mismatch dump (SelectorMirror.cpp, TEMPORARY with it). Engine build only.
	const SelectorRun& LastEngineRun();
	bool FreshReadLight(RE::BSLight* a_light, LightRead* o_read);
}
