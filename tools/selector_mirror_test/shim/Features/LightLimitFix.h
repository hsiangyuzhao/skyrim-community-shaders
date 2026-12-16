#pragma once
// (54i) selector_mirror_test: Light Limit Fix as the selectors read it, over the fake lights.
struct float3x { float x = 0, y = 0, z = 0; };
struct LightLimitFix
{
	enum class LightFlags : std::uint32_t { PortalStrict = 1u << 0, Shadow = 1u << 1, InverseSquare = 1u << 10 };
	struct Flags { std::uint32_t v = 0; std::uint32_t underlying() const { return v; } };
	struct LightData
	{
		float3x color;
		float fade = 0, radius = 0, invRadius = 0, fadeZone = 0, sizeBias = 0;
		Flags lightFlags;
		std::uint32_t shadowMaskIndex = 0;
	};
	static constexpr float kPresenceSeconds = 0.28f;
	static void FillLightData(RE::BSLight* a_light, RE::NiLight* a_ni, LightData& o)
	{
		o.color = { a_ni->color.x, a_ni->color.y, a_ni->color.z };
		o.fade = a_ni->fade * a_light->lodDimmer;
		o.radius = a_ni->radius;
		o.invRadius = 1.0f / a_ni->radius;
	}
	static float EffectiveLodDimmer(RE::BSLight* a_light) { return a_light->lodDimmer; }
	static bool KeepSlotlessLitActive();
	static float PresenceShare(const RE::BSLight*) { return -1.0f; }
};
