#pragma once

// (S2.2 C5) The light registry's GPU light table (D3D11): its entry layout and resource descriptions, shared by the plugin (LightRegistry.cpp)
// and screplay's selftest-lighttable (which creates them on the real GPU). Precedent: Remix LightManager (light table, previous-frame index
// mapping); RTXDI light index mapping (RAB_TranslateLightIndex: previous <-> current buffers). Nothing binds the table in S2.2.

#include <cstdint>
#include <d3d11.h>

namespace LightRegistryGpu
{
	/// One entry per listed light in the frame list's order (index = the identity table's index), then the directional entries.
	struct alignas(16) Entry
	{
		std::uint32_t serial;     // identity serial (1 = sun, 2 = moon; listed lights from 3; 0 = none)
		std::uint32_t prevIndex;  // last frame's index, 0xFFFFFFFF = new (directional: its own index)
		std::uint32_t kindFlags;  // bits 0-1 Kind, then the Flag bits; 16-31 reserved (the 7-bit Lighting tag, R6)
		float importance;
		float posRadius[4];   // position relative to eye 0 (Lighting's convention), radius (directional: direction, 0)
		float colorLevel[4];  // diffuse rgb, presence level
	};
	static_assert(sizeof(Entry) == 48);

	enum Kind : std::uint32_t
	{
		kPoint = 0,
		kSpot = 1,
		kBeam = 2,
		kDirectional = 3,
	};
	enum Flag : std::uint32_t
	{
		kShadowLight = 1u << 2,   // an engine shadow light (attribute only)
		kCarried = 1u << 3,       // census: player / actor light
		kWindowBeam = 1u << 4,    // census: window beam
		kMeshless = 1u << 5,      // census trait meshlessPlaced
		kDynamic = 1u << 7,       // census: passes through Lights Fade In and Out (LightLimitFix PresenceDynamicCategory)
		kFollowsWeather = 1u << 8,  // Window Light region tie (this frame)
		kClassified = 1u << 9,      // the census has an entry
		kDominant = 1u << 10,       // directional: the body the sun light points at
	};

	inline constexpr std::uint32_t kInitialCapacity = 1024;
	inline constexpr std::uint32_t kNone = 0xFFFFFFFFu;

	/// Capacity for a_needed entries: a power of two, at least kInitialCapacity, never shrinking below a_current.
	[[nodiscard]] inline std::uint32_t GrowCapacity(std::uint32_t a_current, std::uint32_t a_needed)
	{
		std::uint32_t c = a_current < kInitialCapacity ? kInitialCapacity : a_current;
		while (c < a_needed && c < 0x40000000u)
			c *= 2;
		return c;
	}

	[[nodiscard]] inline D3D11_BUFFER_DESC StructuredDesc(std::uint32_t a_count, std::uint32_t a_stride)
	{
		D3D11_BUFFER_DESC d{};
		d.ByteWidth = a_count * a_stride;
		d.Usage = D3D11_USAGE_DYNAMIC;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		d.StructureByteStride = a_stride;
		return d;
	}
	/// The light table (stride 48) and the previous -> current index map (stride 4, kNone = gone).
	[[nodiscard]] inline D3D11_BUFFER_DESC TableDesc(std::uint32_t a_capacity) { return StructuredDesc(a_capacity, static_cast<std::uint32_t>(sizeof(Entry))); }
	[[nodiscard]] inline D3D11_BUFFER_DESC MapDesc(std::uint32_t a_capacity) { return StructuredDesc(a_capacity, 4u); }
	[[nodiscard]] inline D3D11_SHADER_RESOURCE_VIEW_DESC SrvDesc(std::uint32_t a_capacity)
	{
		D3D11_SHADER_RESOURCE_VIEW_DESC d{};
		d.Format = DXGI_FORMAT_UNKNOWN;
		d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		d.Buffer.FirstElement = 0;
		d.Buffer.NumElements = a_capacity;
		return d;
	}
}
