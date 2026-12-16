// (54i) selector_mirror_test: the forced include standing in for the plugin's PCH, with a fake engine (only what the four sources read) and a clock
// the test drives.
#pragma once
#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>

BOOL TestQpc(LARGE_INTEGER* a_counter);
BOOL TestQpf(LARGE_INTEGER* a_frequency);
#define QueryPerformanceCounter TestQpc
#define QueryPerformanceFrequency TestQpf

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <d3d11_4.h>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
using json = nlohmann::json;

extern bool g_printLog;
namespace logger
{
	template <class... A>
	void info(std::format_string<A...> a_f, A&&... a) { if (g_printLog) std::printf("    [I] %s\n", std::format(a_f, std::forward<A>(a)...).c_str()); }
	template <class... A>
	void warn(std::format_string<A...> a_f, A&&... a) { if (g_printLog) std::printf("    [W] %s\n", std::format(a_f, std::forward<A>(a)...).c_str()); }
	template <class... A>
	void error(std::format_string<A...> a_f, A&&... a) { std::printf("    [E] %s\n", std::format(a_f, std::forward<A>(a)...).c_str()); }
}

namespace RE
{
	struct NiPoint3 { float x = 0, y = 0, z = 0; };
	struct NiMatrix3 { float entry[3][3]{ { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } }; };
	struct NiTransform { NiMatrix3 rotate; NiPoint3 translate; };
	struct NiBound { NiPoint3 center; float radius = 0; };
	struct NiRTTI
	{
		const NiRTTI* base = nullptr;
		const NiRTTI* GetBaseRTTI() const { return base; }
	};
	inline NiRTTI NiRTTI_NiNode, NiRTTI_BSMultiBoundNode, NiRTTI_BSMultiBoundAABB, NiRTTI_BSMultiBoundOBB;
	template <class T>
	struct NiPointer
	{
		T* p = nullptr;
		T* get() const { return p; }
		explicit operator bool() const { return p != nullptr; }
	};
	class TESObjectREFR
	{
	public:
		std::uint32_t GetFormID() const { return 0x14; }
	};
	class NiNode;
	class NiAVObject
	{
	public:
		enum class Flag { kHidden = 1 };
		struct Flags
		{
			std::uint32_t v = 0;
			bool any(Flag a_f) const { return (v & static_cast<std::uint32_t>(a_f)) != 0; }
		};
		NiTransform world, local;
		NiBound worldBound;
		NiNode* parent = nullptr;
		Flags flags;
		const NiRTTI* rtti = &NiRTTI_NiNode;
		TESObjectREFR* owner = nullptr;
		const Flags& GetFlags() const { return flags; }
		const NiRTTI* GetRTTI() const { return rtti; }
		TESObjectREFR* GetUserData() const { return owner; }
	};
	class NiNode : public NiAVObject {};
	class BSMultiBoundShape
	{
	public:
		const NiRTTI* rtti = &NiRTTI_BSMultiBoundAABB;
		const NiRTTI* GetRTTI() const { return rtti; }
	};
	class BSMultiBoundAABB : public BSMultiBoundShape { public: NiPoint3 center, size; };
	class BSMultiBoundOBB : public BSMultiBoundAABB { public: NiMatrix3 rotation; };
	struct BSMultiBound { NiPointer<BSMultiBoundShape> data; };
	class BSMultiBoundNode : public NiNode
	{
	public:
		struct RD { NiPointer<BSMultiBound> multiBound; } rd;
		RD& GetRuntimeData() { return rd; }
	};
	class BSMultiBoundRoom;
	class NiLight : public NiAVObject
	{
	public:
		NiPoint3 color{ 1, 1, 1 };
		float fade = 1, radius = 512;
	};
	struct BSPortalSharedNodeHolder { NiPointer<NiNode> portalSharedNode; };
	struct NiFrustum { float fLeft = -1, fRight = 1, fTop = 1, fBottom = -1; bool bOrtho = false; };
	class NiCamera : public NiAVObject
	{
	public:
		struct RD2 { NiFrustum viewFrustum; } rd2;
		RD2& GetRuntimeData2() { return rd2; }
	};
	class BSLight
	{
	public:
		NiPointer<NiLight> light;
		std::vector<BSMultiBoundRoom*> rooms;
		std::vector<BSPortalSharedNodeHolder*> portals;
		float lodDimmer = 1;
		bool portalStrict = false;
		void* portalGraph = nullptr;
		bool IsShadowLight() const { return false; }
	};
	class BSShadowLight : public BSLight
	{
	public:
		struct Descriptor { NiPointer<NiCamera> camera; };
		struct RD { std::vector<Descriptor> shadowmapDescriptors; } rd;
		RD& GetRuntimeData() { return rd; }
		bool IsDirectionalLight() const { return false; }
		bool IsSpotLight() const { return false; }
		std::uint8_t pad[0x700]{};
	};
	struct ShadowSceneNode {};
	class PlayerCharacter
	{
	public:
		static PlayerCharacter* GetSingleton() { return nullptr; }
	};
}

namespace REL
{
	struct Module { static constexpr bool IsVR() { return false; } };
	template <class T>
	struct Relocation
	{
		T v;
		explicit Relocation(const RE::NiRTTI& a_r) : v(&a_r) {}
		T get() const { return v; }
	};
	template <class T, class S>
	T& RelocateMember(S* a_s, std::ptrdiff_t a_o, std::ptrdiff_t) { return *reinterpret_cast<T*>(reinterpret_cast<std::uint8_t*>(a_s) + a_o); }
}

struct FakeSmState { RE::ShadowSceneNode* shadowSceneNode[1]{}; };
namespace globals::game { extern FakeSmState* smState; }
