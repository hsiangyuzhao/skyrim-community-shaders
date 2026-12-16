#pragma once
// (54i) selector_mirror_test: the light registry's answers (one list per frame, identities that do not change within a frame).
namespace Util::LightRegistry
{
	enum class Kind { Selector };
	enum class Holder { RayTracing };
	class Registry
	{
	public:
		struct MirrorTimer { explicit MirrorTimer(bool) {} ~MirrorTimer() {} };
		std::vector<RE::BSLight*> list;
		std::uint64_t mismatches = 0;
		bool listOk = true;
		bool ConsumerLights(const char*, std::vector<RE::BSLight*>& o_lights) { o_lights = list; return listOk; }
		std::uint32_t ConsumerClassifyBudget(std::uint32_t) { return 0; }
		std::uint32_t SerialOf(const RE::BSLight* a_light) const { return serials.contains(a_light) ? serials.at(a_light) : 1u; }
		bool HistoryReset(const RE::BSLight* a_light, const void* a_historyNiLight, std::uint32_t, const void* a_niLight) { (void)a_light; return a_historyNiLight != a_niLight; }
		float PresenceShare(const RE::BSLight*) { return -1.0f; }
		float PeekPresenceShare(const RE::BSLight*) { return -1.0f; }
		bool MirrorActive() { return true; }
		template <class F>
		void SetHolder(Holder, F&&) {}
		template <class F>
		void Mismatch(Kind, F&& a_f) { ++mismatches; (void)a_f(); }
		std::unordered_map<const RE::BSLight*, std::uint32_t> serials;
	};
	Registry& Get();
}
