#pragma once
// (S3.1a C1, specs\spec-s31.md section 2; tools\screfrender\s31-definitions.md) The receiver classes of light visibility, as data: who receives
// a light's visibility answer, by which estimators (in order), what answers when they do not, and what an unanswered light becomes today.
// The table describes the code as it is at the S2.2a-fix HEAD; it changes no behaviour. The menu's status lines and the F7 column names
// read it. Shaders/RayLibLight.hlsli carries the same numbers (kRc*, kLv*, kEst*) and the same table as a comment.
//
// Rule columns that later packages change are marked "later:" and not acted on here: unanswered -> remainder (R6), continuous selection (R6),
// fog in the same frame (R8), top-N lamps (F2).

#include <array>
#include <cstdint>
#include <string_view>

namespace RayTracingReceivers
{
	enum class Class : std::uint32_t
	{
		kPrepassPoints = 0,  // prepass opaque pixels, point / spot / beam lights
		kPrepassSun = 1,     // prepass opaque pixels, the sun / moon
		kForward = 2,        // forward / hair / eyes
		kSkin = 3,           // skin transmission (B5)
		kWater = 4,
		kFroxel = 5,
		kReflectHit = 6,
		kCount = 7,
	};

	struct ClassRow
	{
		Class id;
		std::string_view name;        // menu / status text
		std::string_view estimators;  // the chain, in order
		std::string_view fallback;    // what answers outside the chain
		std::string_view unanswered;  // what an unanswered light becomes today
		std::string_view denoise;     // the denoise signal
		std::string_view contract;    // where the answer is handed over
		std::string_view later;       // rule columns later packages change (not acted on)
		std::string_view f7Column;    // the unanswered count's F7 column ("" = none)
		bool proxy;                   // the in-game count is a proxy, not the exact definition
	};

	inline constexpr std::array<ClassRow, static_cast<std::size_t>(Class::kCount)> kClasses{ {
		{ Class::kPrepassPoints, "Prepass, point lights",
			"slot rays (top-K by the Selector) -> remainder ratio (non-native, non-spot) -> engine map (natives) -> contact shadows",
			"no source reaches the pixel; source cut; remainder gate failed", "unshadowed (non-native) / engine map / cone (engine map skipped)",
			"point_slots, remainder", "tag, t40 / t41 / t46, t44, engine mask channels", "later: unanswered -> remainder (R6), continuous selection (R6)",
			"vis_unanswered_prepass", false },
		{ Class::kPrepassSun, "Prepass, sun and moon", "sun rays, min with the engine mask", "engine map outside the trace rectangle / sky",
			"engine map (answered by the engine, not unanswered)", "sun", "sun mask", "", "", false },
		{ Class::kForward, "Forward, hair and eyes",
			"hair rays (slots 0-3 of the pixel behind; sun) -> own-depth slots -> Nearby -> remainder", "engine map, contact shadows; sun: cascades",
			"unshadowed for non-natives", "hair (no denoiser)", "t56 (+ t40 / t41 / t44 through the chain)", "exact count: S4 (Lighting batch)",
			"vis_unanswered_hair", true },
		{ Class::kSkin, "Skin transmission", "skin rays (hair kernel)", "no entry -> the shadowed path", "shadowed path", "-", "t56 field", "", "",
			false },
		{ Class::kWater, "Water", "slot rays 0-3 from last frame's water depth", "-", "unshadowed", "-", "t42 / t43", "", "vis_unanswered_water",
			false },
		{ Class::kFroxel, "Volumetric fog", "sun ray (characters in); top-4 light rays (no characters); one frame late",
			"shadow map for the sun (trust 0)", "unshadowed for lights", "froxel (own temporal)", "t48, t49 / t52", "later: same frame (R8)", "",
			false },
		{ Class::kReflectHit, "Reflection hits", "sun ray (material variants); one ray to the strongest light", "-", "unshadowed", "reflection",
			"reflection colour (ReflectOut bits)", "later: top-N lights (F2)", "vis_unanswered_reflect", false },
	} };

	// The light rows of LightVisibility (Shaders/RayLibLight.hlsli kLv*): which receiver class, which kernel, which S1.3 ray rows.
	enum class LightRow : std::uint32_t
	{
		kSunPrepass = 1,
		kPointSlot = 2,
		kPointRemainder = 3,
		kPointWater = 4,
		kHairPoint = 5,
		kHairSun = 6,
		kFroxelSun = 7,
		kFroxelLight = 8,
		kReflectSun = 9,
		kReflectLamp = 10,
	};

	struct LightRowInfo
	{
		LightRow id;
		std::string_view name;
		Class receiver;
		std::string_view kernel;
		std::string_view rayRows;
	};

	inline constexpr std::array<LightRowInfo, 10> kLightRows{ {
		{ LightRow::kSunPrepass, "kLvSunPrepass", Class::kPrepassSun, "TraceShadowsCS", "kSunPrepass_Any / _Closest, kSunChar_*" },
		{ LightRow::kPointSlot, "kLvPointSlot", Class::kPrepassPoints, "TracePointLightsCS", "kPointSlot (+ character filters)" },
		{ LightRow::kPointRemainder, "kLvPointRemainder", Class::kPrepassPoints, "TracePointLightsCS", "kPointSlot" },
		{ LightRow::kPointWater, "kLvPointWater", Class::kWater, "TracePointLightsCS", "kPointSlot" },
		{ LightRow::kHairPoint, "kLvHairPoint", Class::kForward, "TraceHairCS", "kPointSlot, HAIR_CHAR_BLOCKED / EXT_CHAR_BLOCKED" },
		{ LightRow::kHairSun, "kLvHairSun", Class::kForward, "TraceHairCS", "kSunForward" },
		{ LightRow::kFroxelSun, "kLvFroxelSun", Class::kFroxel, "TraceFogCS", "kFroxel" },
		{ LightRow::kFroxelLight, "kLvFroxelLight", Class::kFroxel, "TraceFogCS", "kFroxel" },
		// The two reflection rows have no kLv define in RayLibLight.hlsli: TraceReflectCS traces their ray rows from its own ray segment.
		{ LightRow::kReflectSun, "kLvReflectSun", Class::kReflectHit, "TraceReflectCS", "kReflectSun_Plain / _Alpha" },
		{ LightRow::kReflectLamp, "kLvReflectLamp", Class::kReflectHit, "TraceReflectCS", "kReflectLamp" },
	} };

	constexpr const ClassRow& Of(Class a_class) { return kClasses[static_cast<std::size_t>(a_class)]; }

	// The table's ids are its indices (checked at compile time).
	constexpr bool IdsInOrder()
	{
		for (std::size_t i = 0; i < kClasses.size(); ++i)
			if (static_cast<std::size_t>(kClasses[i].id) != i)
				return false;
		for (std::size_t i = 0; i < kLightRows.size(); ++i)
			if (static_cast<std::size_t>(kLightRows[i].id) != i + 1)
				return false;
		return true;
	}
	static_assert(IdsInOrder(), "ReceiverClasses.h: table ids must equal their positions");
}
