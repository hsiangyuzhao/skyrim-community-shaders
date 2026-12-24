#pragma once

#include <cstdint>
#include <nlohmann/json_fwd.hpp>
#include <string>

struct ID3D11DeviceContext;
struct ID3D11Resource;

namespace RE
{
	class BSRenderPass;
	class BSShadowLight;
}

/**
 * @brief The game's light shadow maps without drawing again what has not changed (spot, hemisphere and omni lights; SkyrimSE.exe 1.5.97).
 *
 * The game walks the scene for every shadow-casting light in every frame and draws everything the light reaches. Here each light has a kept map
 * with the image of everything that stands still. In a frame:
 *  - Collect() (the one hook on the light's scene walk, BSShadowLight vfunc 0x09) compares what is in the kept map with the scene, shape by
 *    shape and field by field (LightShadowRecord.h), and lets the engine's walk pass by what has not changed. The engine's walk also marks each
 *    object as lit by the light (BSShaderPropertyLightData +0x1C, read by the main view's light selection); shapes it passes by get the mark
 *    from here, after the walk.
 *  - The draws that come (RenderPassImmediately, OnPass) are of what moves; they go to the light's map as ever. The kept map is copied under
 *    them. If something in it changed, the area is cleared and drawn again in this same frame, together with everything else that touches it.
 * In a cell with rooms the engine walks a list it makes for the light in every frame, of the rooms the light sees and what they share, instead
 * of the scene's root; both are what a walk starts from (LightShadow::RootsOf), and nothing else is different there.
 * Nothing is spread over frames or refreshed by age: the light's map is the one the game would draw from the same position with the same
 * radius, texel for texel. What another thread of the game changes between the comparison and the draw is caught up with in the next frame.
 *
 * A flickering light's map is drawn from its rest point and with a held radius (SteadyLight.h), so the flicker does not change its view. The
 * game decides with the light as it is whether to draw it, and how bright it is. Its rest point is its parent node: a light that is placed
 * further from that than its flicker reaches has none, and stays where the flicker puts it. How far that is comes from the light census, which
 * is filled by Classify Lights During Loading or by ray tracing; with both off, no flickering light has a rest point.
 *
 * Lights whose view changes all the time (a carried torch, a flickering light without a rest point) are drawn the game's way, as is everything
 * when something is not as expected; the reasons are counted (LightShadow::Reason).
 *
 * Self-check: without being asked, still objects are drawn once more, a few per frame, into a map of their own, which is then compared with the
 * kept one; so is the light's map after the copy, and a tile of every map the kept one joined. What nothing explains is counted and logged
 * from the first time on, with the objects and the fields that changed, and shown as long as the session lasts; the light is then drawn the
 * game's way until the player is somewhere else (LightShadowFlow.h). A round that something disturbed says nothing and is counted apart.
 *
 * Parts: LightShadowRecord.h (what stands still, what to draw again), LightShadowScene.h (reading the game's scene), LightShadowGpu.h (the
 * maps), LightShadowFlow.h (the lights through a frame, the self-check), LightShadowSteady.h (lights held at rest for a while). This file and
 * its .cpp: the hooks, the lights' views, the report.
 *
 * Render thread only, but for OnResourceWritten.
 */
namespace LightShadowCache
{
	/// Temporary switch (Performance Overlay, not saved). Off: every light is drawn the game's way.
	inline bool enabled = true;

	/// Once, with GpuPhaseTimeline's hooks. Nothing is installed on another version or if a site does not look as expected.
	/// a_obstacle: why it cannot be done, if the caller knows.
	void InstallHooks(const char* a_obstacle = nullptr);
	/// Compiles the shaders (load time).
	void SetupResources();
	[[nodiscard]] bool Installed();

	/// A light's scene walk (GpuPhaseTimeline's vfunc 0x09 hook): calls a_walk, the engine's function, with the engine's arguments.
	using Walk = void (*)(RE::BSShadowLight*, uint32_t*, uint32_t, void*);
	void Collect(RE::BSShadowLight* a_light, uint32_t* a_lightNumber, uint32_t a_selected, void* a_objects, Walk a_walk);

	/// Whether a light's map is drawn in this frame: asked before its map is drawn and before a kept map is begun. Collect() alone completes the
	/// marks (which objects the light lights) and the light's number, so a light that needs no map is walked and just not drawn.
	[[nodiscard]] constexpr bool NeedsMap(const RE::BSShadowLight*) { return true; }

	/// While one lives, the light (null: every shadow light) stands at its rest point with its held radius: around whatever makes or reads its
	/// shadow map.
	class SteadyScope
	{
	public:
		explicit SteadyScope(RE::BSShadowLight* a_light = nullptr);
		~SteadyScope();
		/// The light, or one of them, was not standing there already.
		[[nodiscard]] bool Changes() const;
		SteadyScope(const SteadyScope&) = delete;
		SteadyScope& operator=(const SteadyScope&) = delete;

	private:
		size_t first;
	};

	namespace detail
	{
		inline bool sorting = false;   // this light's draws go to different maps
		void SortPass(const RE::BSRenderPass* a_pass);
		void BindTarget(ID3D11DeviceContext* a_context);
	}
	/// BSBatchRenderer::RenderPassImmediately, before the pass is drawn.
	inline void OnPass(const RE::BSRenderPass* a_pass)
	{
		if (detail::sorting)
			detail::SortPass(a_pass);
	}
	/// Every engine draw, after the engine applied its states (State::Draw).
	inline void OnDraw(ID3D11DeviceContext* a_context)
	{
		if (detail::sorting)
			detail::BindTarget(a_context);
	}
	/// UpdateSubresource / CopyResource / CopySubresourceRegion on the immediate context: a mesh or texture rewritten in place. Any thread.
	void OnResourceWritten(const ID3D11Resource* a_resource);

	/// What happened since the last call, for the log line that ends a LightShadowWindow; empty if there is nothing to say. First of all for how
	/// many of the lights with a shadow map the kept maps are in effect, and for each light what stands in the way.
	[[nodiscard]] std::string TakeWindowText();
	[[nodiscard]] nlohmann::json ToJson();
	/// The overlay's text; o_wrong: the self-check has found a difference in this session.
	[[nodiscard]] std::string StatusLine(bool& o_wrong);
}
