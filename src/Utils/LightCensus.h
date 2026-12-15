#pragma once

#include <cstdint>
#include <d3d11.h>
#include <string>
#include <utility>
#include <vector>

namespace RE
{
	class BSLight;
	class NiLight;
	class TESObjectREFR;
}

/**
 * @brief (45o) Light Census: a one-shot snapshot of every light the renderer used this frame.
 *
 * Diagnostic only, default off, nothing changes what the game or the GPU draws.
 *
 * One capture = one JSON in Documents/My Games/Skyrim Special Edition/SKSE/CommunityShaders/Perf/
 * light-census-<time>-<location>.json with:
 *  - every light Light Limit Fix gathered from ShadowSceneNode::activeLights / activeShadowLights
 *    (the list the renderer really uses: placed lights, Light Placer mesh lights, player and
 *    actor lights, magic and effect lights), plus the ones it skipped and why;
 *  - per light: kind, radius / colour / fade (raw and as LLF uploads them), ISL data, flags,
 *    position and distance, provenance (node name chain, owning reference and base form with
 *    plugins, the LIGH base), and a category: player / actor / fixture / fill / window /
 *    effect / standalone, with the reasons that decided it, and a stable ID for matching captures;
 *  - scene context (cell, weather, hour, interior lighting, sun light, relevant CS settings);
 *  - distribution from LLF's cluster grid (read back from the GPU once): per cluster, per screen
 *    tile and per pixel (sampled through the depth buffer) light counts, and each light's share
 *    of the screen;
 *  - cost: LLF GPU time, engine shadow-map times and counts when they are being measured.
 *
 * Capture: render thread, inside Light Limit Fix's prepass. The CPU walk and the GPU copies
 * happen in the frame of the request; the read-back is polled on the following frames (a
 * blocking map after a few frames), then the file is written on a worker thread.
 *
 * While an F7 frame trace records, the census also hands the trace a few cheap per-frame
 * numbers (light totals, shadow lights, a fill-light estimate, player lights, the max lights in
 * one cluster from a small ring of grid read-backs). Nothing of this runs otherwise.
 */
namespace Util::LightCensus
{
	/// Why Light Limit Fix left a light out of its buffer.
	enum class DropReason : std::uint8_t
	{
		None = 0,
		NoNiLight,
		Hidden,
		InactiveShadow,  ///< shadow light without a shadow-map slot this frame (index 255)
		FadedOut,        ///< colour * fade or radius ~0: almost always lodDimmer 0 (faded by distance / room); (46a) was ZeroIntensity
		OverLimit,       ///< beyond LLF's 1024-light buffer
	};

	/// Queues a capture for the next frame (any thread).
	void RequestCapture();
	/// True from the request until the file has been written.
	bool Busy();
	/// Last file written or last error, for the menu.
	std::string StatusLine();
	/// (54b) The path of the last census file written ("" = none yet).
	std::string LastFilePath();

	/// Render thread, per frame: Light Limit Fix should hand over the light pointers this frame.
	bool WantsSources();

	/// Render thread: the lights LLF gathered (a_used[i] produced a_data[i]) and the ones it skipped.
	/// a_data points at LightLimitFix::LightData; a_uploaded = how many of them went to the GPU.
	void OnLightsGathered(const std::vector<RE::BSLight*>& a_used, const std::vector<std::pair<RE::BSLight*, DropReason>>& a_dropped,
		const void* a_data, std::size_t a_dataStride, std::uint32_t a_uploaded);

	struct ClusterInputs
	{
		ID3D11Buffer* grid = nullptr;       ///< LightGrid per cluster (offset, count, pad, pad)
		ID3D11Buffer* indexList = nullptr;  ///< light indices
		ID3D11Buffer* counter = nullptr;    ///< used entries of indexList
		std::uint32_t clusterSize[3]{};
		float renderWidth = 0.0f;
		float renderHeight = 0.0f;
		std::uint32_t lightCount = 0;
	};
	/// Render thread, after LLF's culling dispatch: GPU copies for a capture or the trace ring, and polling.
	void OnClustersCulled(const ClusterInputs& a_inputs);

	/// The "Diagnostics" node contents (Light Limit Fix page). a_key / a_capturingKey: the hotkey setting.
	void DrawSettings(std::uint32_t& a_key, bool& a_capturingKey);

	// ---- (46b) shared per-frame classifier ------------------------------------------------------------

	/// The census categories (the same decision as a capture's "category" field).
	enum class Category : std::uint8_t
	{
		Unknown = 0,
		Player,
		Actor,
		Effect,
		WindowBeam,     ///< Window Shadows Ultimate's shadowed sun spot through a window
		WindowGlow,     ///< the glow of a lit pane seen from outside
		WindowFill,     ///< the light a window spreads indoors
		FixtureShadow,  ///< placed shadow-casting light without a mesh: a fixture's shadow stand-in
		Fill,
		Fixture,
		Standalone,
		MeshAttached,
		Count
	};
	const char* CategoryName(Category a_category);
	/// (53z) The capture's stable ID of one light (as a census file lists it, without the numbering of exact duplicates); 0 when unreadable.
	/// Render thread (the Ray Probe).
	std::uint64_t StableIdOf(RE::BSLight* a_light);

	/// (46s) Radius of the fixture-mesh scan around a meshless "torch" light (Traits::nearMeshDistance).
	inline constexpr float kMeshScanRadius = 400.0f;

	/// (46s) More of the classifier's cached read, for the shadow selection (RT point-light shadows).
	struct Traits
	{
		/// The LIGH's flicker movement amplitude (units; 0 when the LIGH does not flicker / pulse or could not be resolved). Resolved
		/// as the census does: the placed reference's base, else Inverse Square Lighting's LIGH form ID (Light Placer, NIF lights).
		float moveAmplitude = 0.0f;
		bool lighResolved = false;
		/// (50n) The LIGH has a flicker / pulse flag (only meaningful with lighResolved): its runtime fade (and an Inverse Square Lighting
		/// radius derived from it) varies frame to frame. Steady Light Selection takes the runtime value as it is for a resolved LIGH without one.
		bool flickers = false;
		/// A placed LIGH reference without a mesh (model "" or a marker), classified a fixture by its editor ID only (a vanilla
		/// "...Torch..." light that is not at any visible fire), not shadow-casting.
		bool meshlessNamedFixture = false;
		/// For a meshlessNamedFixture: distance from its reference to the nearest fixture mesh (candle, torch, brazier, fire ...)
		/// within kMeshScanRadius; -1 = none (or not scanned).
		float nearMeshDistance = -1.0f;
		/// (50a) A placed LIGH reference without a mesh (model "" or a marker), not shadow-casting, whatever its name / category (the data-only
		/// part of the "Lights Without a Visible Flame" test; nearMeshDistance is scanned for these too).
		bool meshlessPlaced = false;
		/// A light of a visible fixture: Light Placer, a light inside a fixture's model, or a LIGH with a mesh of its own.
		bool visibleFixture = false;
		bool lightPlacer = false;
		char label[40]{};  ///< LIGH (else base) editor ID, for the diagnostics
		// (46x) Fill lights and window spots, for the shadow selection's fill classes.
		bool negative = false;         ///< the LIGH is a negative light (flag 0x4)
		bool fillPluginOnly = false;   ///< category Fill only through an "ambient" plugin: the LIGH editor ID has no fill / omni word
		bool fillFixtureWord = false;  ///< the LIGH editor ID names a fire, candle, torch, brazier, hearth ... (kFixtureWords)
		bool fillDirectName = false;   ///< the LIGH editor ID says sun / shaft / beam / ray, and not bounce / amb
		bool wsu = false;              ///< the reference or its LIGH comes from Window Shadows Ultimate (or its Supplement)
	};

	/// (46x) Wider Window Beam Detection (always, 47m): a window spot shadow light over kWindowBeamRadiusWide units is a window
	/// beam (46w: over 10000), and a spot shadow light from Window Shadows Ultimate / its Supplement counts as a window light by
	/// its plugin for that rule too.
	inline constexpr float kWindowBeamRadiusWide = 4096.0f;

	/// (S2.2 C1) One classifier-cache entry (moved unchanged from LightCensus.cpp; the container is the light registry's TraitCache).
	struct ClassEntry
	{
		RE::NiLight* niLight = nullptr;      ///< validation: the same BSLight address with another NiLight is another light
		RE::TESObjectREFR* owner = nullptr;  ///< ... or another owner
		Category category = Category::Unknown;
		bool window = false;                 ///< a window light: re-split by the radius on every call
		bool spot = false;
		bool wsuSpot = false;                ///< (46x) a spot shadow light of Window Shadows Ultimate not named like a window
		std::uint32_t lastFrame = 0;
		Traits traits;                       ///< (46s)
	};
	/// (S2.2 C1) The Mirror Check's comparison of two entries (every field).
	bool SameEntry(const ClassEntry& a_a, const ClassEntry& a_b);
	/// (S3.1a C6) A cached entry's category for a light of radius a_radius (ClassifyCached's rule, moved here unchanged so the Selector core applies
	/// it to a peeked entry): window lights re-split by the radius (46x); Window Shadows Ultimate's other spot shadow lights are beams over
	/// kWindowBeamRadiusWide units (the wider rule, always, 47m). The cached decision is the one without it (46w).
	inline Category CachedCategory(const ClassEntry& a_entry, float a_radius)
	{
		constexpr float kWindowGlowSplit = 128.0f;  // LightCensus.cpp kWindowGlowRadius (46a; static_assert there)
		if (a_entry.window) {
			if (a_entry.spot && a_radius > kWindowBeamRadiusWide)  // (46x) the wider rule (always, 47m)
				return Category::WindowBeam;
			if (a_radius < kWindowGlowSplit)
				return Category::WindowGlow;
			return Category::WindowFill;
		}
		if (a_entry.wsuSpot && a_radius > kWindowBeamRadiusWide)
			return Category::WindowBeam;
		return a_entry.category;
	}
	/// (S3.1a C6) ClassifyCached's answer for a cached light without marking it asked or counting a Mirror Check disagreement (the Selector's
	/// Gather; the asks Select made are repeated through ClassifyCached after it). While the Mirror Check runs, the legacy container's entry
	/// decides, as in ClassifyCached. False (o_entry untouched): not cached, or the light's identity does not read.
	bool PeekCached(RE::BSLight* a_light, ClassEntry* o_entry);

	/**
	 * (46b) The census classifier for every frame (RT point-light shadows): one census-style read of the
	 * light's engine data (owner, LIGH, node chain, glowing neighbours; SEH-protected) the first time a light
	 * is asked for, cached per light (validated by its NiLight and owner on every lookup). Window lights are
	 * re-split by the current radius on each call. The nearby-fixture scan of a capture is not run: a placed
	 * light without a mesh that is not named like a fill light comes out as Standalone (a capture may call it
	 * Fixture); both are lit fixtures for the shadow selection.
	 *
	 * Render thread only. a_budget: new lights that may be read this call (decremented); a light that is not
	 * cached and finds no budget returns false (asked again next frame).
	 */
	/// (S2.2a-fix F4) o_deferred (the light registry's passes only): a meshless placed light next to a fixture without 3D is not read now
	/// (true; the budget is not spent).
	bool ClassifyCached(RE::BSLight* a_light, float a_radius, std::uint32_t a_frame, std::uint32_t& a_budget, Category& o_category,
		Traits* o_traits = nullptr, bool* o_deferred = nullptr);
	/// (S2.2a-fix F2) While the Mirror Check runs: the legacy container's entry of a light the registry's walk found cached is marked asked
	/// this frame, as the registry's own (TEMPORARY, S2.2b: delete with g_classCache).
	void TouchLegacy(const void* a_light, const void* a_niLight, const void* a_owner, std::uint32_t a_frame);
	/// Drops cache entries not asked for since a_maxAge frames (call once per frame; cheap when nothing is old).
	void TrimClassifierCache(std::uint32_t a_frame, std::uint32_t a_maxAge);
	/// Lights in the cache, and lights read so far (for the page).
	std::uint32_t ClassifierCacheSize();
	std::uint64_t ClassifierReads();
}
