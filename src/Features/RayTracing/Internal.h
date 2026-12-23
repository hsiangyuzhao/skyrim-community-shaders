#pragma once

// (53ae) R1: constants and helpers shared by RayTracing.cpp and the files split out of it (Settings.cpp, Menu*.cpp, Telemetry.cpp),
// moved verbatim from RayTracing.cpp's anonymous namespace (internal linkage per translation unit, as before).

#include "Features/RayTracing.h"

namespace
{
	// Quality tiers (rays, distance fall-off, denoiser size). (47q) The sun's cone is a look slider of its own (Settings::SunSize), the
	// small Combine filter follows it; the fall-off of Very Low - High is closer; NPCs beyond npcFull: body only, refit every other frame.
	struct QualityTier
	{
		const char* name;
		std::uint32_t baseRays, extraRays;
		std::uint32_t tracePattern, farPattern;  // 0 full, 1 checkerboard, 2 half (one pixel of each 2x2)
		float falloffStart, falloffEnd;          // units (70 per metre); end <= start: none
		bool npcReduced;
		float denoiseRadius;
		std::uint32_t denoiseTaps;
		bool denoiseHalf;
		float farDenoiseScale;
		float npcFull;  // (47q) units; 0 = no limit
		const char* tooltip;
	};

	constexpr QualityTier kTiers[5] = {
		{ "Very Low", 1, 0, 1, 2, 560.0f, 2100.0f, true, 8.0f, 3, true, 0.5f, 700.0f,
			"Half the pixels traced each frame (checkerboard), a quarter beyond 30 m; no extra rays; other characters at reduced quality, beyond "
			"10 m their body only; half-resolution denoiser. Cheapest." },
		{ "Low", 1, 0, 0, 1, 1050.0f, 3150.0f, true, 12.0f, 4, true, 0.5f, 1400.0f,
			"1 ray per pixel, checkerboard beyond 45 m; no extra rays; other characters at reduced quality, beyond 20 m their body only; "
			"half-resolution denoiser." },
		{ "Medium", 1, 1, 0, 0, 2100.0f, 6300.0f, true, 16.0f, 4, true, 0.75f, 2450.0f,
			"1 ray per pixel (+1 at shadow edges, fading out between 30 and 90 m); other characters at reduced quality, beyond 35 m their "
			"body only; half-resolution denoiser." },
		{ "High", 1, 3, 0, 0, 4200.0f, 10500.0f, false, 16.0f, 6, false, 1.0f, 3150.0f,
			"1 ray per pixel (+3 at shadow edges, fading out between 60 and 150 m); other characters beyond 45 m their body only; "
			"full-resolution denoiser." },
		{ "Ultra", 2, 4, 0, 0, 0.0f, 0.0f, false, 16.0f, 6, false, 1.0f, 0.0f,
			"2 rays per pixel (+4 at shadow edges, no fall-off); every character with all its parts, every frame; full-resolution denoiser. "
			"Cleanest." },
	};
	constexpr float kSunSizeMin = 0.1f, kSunSizeMax = 2.0f, kSunSizeDefault = 0.27f;
	constexpr const char* kQualityNames[6] = { "Very Low", "Low", "Medium", "High", "Ultra", "Custom" };
	constexpr const char* kPatternNames[3] = { "Full", "Checkerboard", "Half" };
	// (47n) The sun's dropdown: Off first (SunShadows false), then the tiers and Custom (QualityLevel 0 - 5).
	constexpr const char* kSunQualityNames[7] = { "Off", "Very Low", "Low", "Medium", "High", "Ultra", "Custom" };
	// (47n) Point-light and RTAO tiers (PointQuality / AOQuality 0 - 3; 4 = Custom), the dropdowns with Off first.
	constexpr int kTierCustom = 4;
	constexpr const char* kTierNames[6] = { "Off", "Low", "Medium", "High", "Ultra", "Custom" };
	struct PointTier
	{
		int k, kInterior, maxSources;
		float distance;
		bool alphaOutdoors;
		bool player, effects;  // (47q)
		const char* tooltip;
	};
	// (47q) Low 1/1/16/20 m, Medium 1/2/24/35 m, High 2/3/48/50 m (plants block), Ultra as 47n. The player's own lights are ray traced from
	// Medium up, spell / effect lights in High and Ultra. (48a) Indoors Medium 3, High 4, Ultra 6 (outdoors unchanged).
	constexpr PointTier kPointTiers[4] = {
		{ 1, 1, 16, 1400.0f, false, false, false,
			"1 light per pixel (indoors too), at most 16 lights, up to about 20 m; plants and cut-outs do not block point lights outdoors; "
			"your own lights and spell / effect lights keep their old shadows." },
		{ 1, 3, 24, 2450.0f, false, true, false,
			"1 light per pixel (3 indoors), at most 24 lights, up to about 35 m; plants and cut-outs do not block point lights outdoors; "
			"spell / effect lights keep their old shadows." },
		// (53aa) 53x: High's 64-light cap is its own (before: 48, raised to 64 only with Merge Far Lights on).
		{ 2, 4, 64, 3500.0f, true, true, true, "2 lights per pixel (4 indoors), at most 64 lights, up to about 50 m; plants and cut-outs block point lights." },
		{ 4, 6, 64, 6000.0f, true, true, true, "4 lights per pixel (6 indoors), at most 64 lights, up to about 86 m." },
	};
	struct AOTier
	{
		int detailRays;
		float distance;
		int broadRate;  // (47q) 0 every pixel, 1 half, 2 one in four
		bool fullResFilter, temporalV2, smoothNormals;
		const char* tooltip;
	};
	constexpr AOTier kAOTiers[4] = {
		{ 1, 2100.0f, 2, false, false, false,
			"1 detail ray, up to about 30 m, the broad AO on one pixel in four (rotating); the 47k history, facet normals. Cheapest." },
		{ 1, 4200.0f, 1, false, true, true, "1 detail ray, up to about 60 m, the broad AO on half the pixels; Temporal v2 and Smooth Normals." },
		{ 1, 7000.0f, 1, false, true, true, "1 detail ray, up to about 100 m, the broad AO on half the pixels; Temporal v2 and Smooth Normals." },
		{ 3, 8192.0f, 0, true, true, true, "3 detail rays, up to about 117 m, every pixel, the broad AO filtered at full resolution. Cleanest." },
	};
	constexpr const char* kBroadRateNames[3] = { "Every pixel", "Half (checkerboard)", "One in four (rotating)" };
	// (48i) RT reflection quality presets (ReflectionsQuality 0 - 3; 4 = Custom). Order of the values: terrain, full roughness range, rough
	// fade start, end, beyond SSR distance, rough rays leaves solid, capture materials, characters, off-screen hit color (0 Cubemap Approx,
	// 1 Material), sun shadow ray, lamps, glow, prefer brighter cubemap. High = the 48h defaults (RayTracing::ReflectionPresetValues{}).
	constexpr const char* kReflectionQualityNames[5] = { "Low", "Medium", "High", "Ultra", "Custom" };
	constexpr RayTracing::ReflectionPresetValues kReflectionPresets[4] = {
		{ true, false, 0.15f, 0.35f, false, true, false, false, 0, false, false, false, false },
		{ true, false, 0.25f, 0.50f, false, true, true, false, 1, false, true, true, true },
		{ true, false, 0.30f, 0.65f, false, true, true, true, 1, true, true, true, true },
		{ true, false, 0.40f, 0.80f, true, true, true, true, 1, true, true, true, true },
	};
	// One line per row of the preset tooltip (printed with "%s").
	constexpr const char* kReflectionPresetTooltips[4][2] = {
		{ "Low: only mirror-like surfaces trace (roughness fade 0.15-0.35: polished floors, calm water, metal); off-screen hits use",
			"  the cubemap guess (no material capture, no texture copies, no shading pass). Cheapest (estimate: a third to half of High's cost)." },
		{ "Medium: roughness fade 0.25-0.50; off-screen hits shaded with their own texture, lights and glow, but no reflected characters",
			"  and no sun shadow ray (reflected shadows are lit). Estimate: 60-75 % of High's cost." },
		{ "High (the 48h defaults): roughness fade 0.30-0.65; everything on, including reflected characters and the sun shadow ray.", "" },
		{ "Ultra: High plus a wider roughness fade (0.40-0.80: satin and worn surfaces too) and rays past the SSR distance limit.",
			"  Estimate: 1.4-2x High's cost, most in the rain." },
	};
	constexpr float kRayBiasConstant = 2.0f, kRayBiasPerUnit = 0.0015f;  // the contact base: 2 units + 0.15 % of the distance (scaled by the screen-space contact ranges; also the coverage probe's match tolerance)
	std::string Megabytes(std::uint64_t a_bytes) { return std::format("{:.1f} MB", static_cast<double>(a_bytes) / (1024.0 * 1024.0)); }
	// (47q) 3 too (High indoors); (48a) up to 6: slots 4 - 5 in a second texture set, allocated only while K > 4.
	int ValidPointK(int a_value) { return std::clamp(a_value, 1, 6); }
	constexpr float kAORayLengthMin = 35.0f, kAORayLengthMax = 210.0f;  // 0.5 - 3 m
	constexpr float kAODetailLengthMin = 8.0f, kAODetailLengthMax = 48.0f;
	constexpr int kAODetailRaysMax = 4;
	/// (48i) Two sets of preset values equal (a_tolerance: for the saved roughness floats).
	bool SameReflectionValues(const RayTracing::ReflectionPresetValues& a, const RayTracing::ReflectionPresetValues& b, float a_tolerance)
	{
		return a.terrain == b.terrain && a.fullRange == b.fullRange && std::abs(a.roughStart - b.roughStart) <= a_tolerance &&
		       std::abs(a.roughEnd - b.roughEnd) <= a_tolerance && a.beyondSSR == b.beyondSSR && a.roughSolid == b.roughSolid &&
		       a.materials == b.materials && a.characters == b.characters && a.offscreenColor == b.offscreenColor && a.sunRay == b.sunRay &&
		       a.lamps == b.lamps && a.glow == b.glow && a.preferBright == b.preferBright;
	}
}
