#pragma once

#include <cstdint>
#include <d3d11.h>

namespace RE
{
	class BSShader;
}

/**
 * @brief (52f) Water reflections: Stage 1 of reviews/research-water-ssr-2026-12.md (options E + A).
 *
 * Menu: F11 > Water > Water Effects > "Water Reflections" (after "Reflection Cubemap"), debug view under "Diagnostics".
 * Settings live in Batch39Engine::Settings (saved under Advanced."Engine", like the Reflection Cubemap options) and reach
 * the shaders as bits of SharedData::Batch39Flags (no SharedData layout change, no recompile on a flip):
 *  - Fog in Water Reflections (Water.hlsl): the cubemap fallback gets the height / weather fog of the reflected path.
 *  - Tracer Vanilla / SSRT (ISReflectionsRayTracing.hlsl): SSRT's Hi-Z march + hit validation replace the engine's water SSR
 *    march, same slot, same float4(colour, confidence) output. Needs SSRT's Hi-Z (Screen Space Ray Tracing builds it in its
 *    prepass also for this, see WantsHiZ); without it the vanilla tracer runs.
 *  - Sky Counts as a Hit, Angle Fade (Vanilla 45 / Upstream / Fresnel Only), debug view "Water Reflection Source".
 * The ray-traced reflections (frozen) would fill the same colour + confidence slot later (spec-batch52f.md, "the RT door").
 * (53e) Water Reflection Chain (specs/spec-batch53e.md): one fallback chain in the water SSR slot (screen tracer -> Dynamic Cubemaps
 * position-cube march), the rest to Water.hlsl's cubemap chosen by parallax; t115-t117 bound for the water draws and the water SSR
 * draw while it is on; status line, per-layer debug colours, pixel-share readout (u1, Diagnostics only); one-time descriptor census.
 * The ray-traced layer (53f) slots in first (t118, marked insertion point in ISReflectionsRayTracing.hlsl).
 */
namespace WaterReflections
{
	enum class Tracer : uint32_t
	{
		Vanilla = 0,
		SSRT = 1,
	};

	enum class AngleFade : uint32_t
	{
		Vanilla45 = 0,
		Upstream = 1,
		FresnelOnly = 2,
	};

	/// @brief Batch39Flags bits 7-13 (Batch39Engine::ShaderFlag::WaterRefl*) for this frame.
	uint32_t ShaderFlagBits();

	/// @brief True while Screen Space Ray Tracing should build its Hi-Z for the SSRT water tracer even with its own passes off.
	bool WantsHiZ();

	/// @brief The SSRT tracer can run (selected, Dynamic Cubemaps' water SSR on, Screen Space Ray Tracing loaded).
	bool SSRTTracerAvailable();

	/// @brief (53e) The Water Reflection Chain is on (main switch; not in VR): screen tracer -> cubemap march -> cubemap chosen by
	/// parallax (Common/WaterReflectionChain.hlsli, Common/WaterReflectionCapture.hlsli). While on, Angle Fade is forced to Fresnel Only.
	bool ChainActive();

	/// @brief State::Draw, after the engine applied the draw's states: binds the SSRT tracer's inputs for the engine's water SSR
	/// pass, notes the blurred SSR texture binding of the main water pass, and records the one-time diagnostics.
	void OnDraw(RE::BSShader* a_shader, uint32_t a_pixelDescriptor);

	/// @brief Deferred's EndDeferred hook (the opaque pass ended; the "before water" depth copy follows): draw-order diagnostics.
	void NoteEndDeferred();

	/// @brief Water > Water Effects: the "Water Reflections" section (+ its Diagnostics entry).
	void DrawSettings();

	/// @brief (53p) Ray Tracing's "Reflection Owner" view: while a_on, the water shows the source view in the owner palette (debug sub-mode 3),
	/// whatever its own (saved) debug switch says. Called every frame by RayTracing (not saved).
	void SetOwnerView(bool a_on);
}
