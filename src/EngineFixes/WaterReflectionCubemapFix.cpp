#include "WaterReflectionCubemapFix.h"

#include "Globals.h"
#include "State.h"

namespace
{
	/// TESWaterReflections::Flags::kDynamicCubemap (official CommonLib; this CommonLib keeps the flags as a plain uint32 at 0x10).
	constexpr std::uint32_t kDynamicCubemapFlag = 1u << 2;

	/** @brief TESWaterReflections::UpdateActor (SE 31373, AE 32160; the official CommonLib's relocation). */
	bool UpdateReflectionsActor(RE::TESWaterReflections* a_reflections)
	{
		using func_t = bool (*)(RE::TESWaterReflections*);
		static REL::Relocation<func_t> func{ REL::RelocationID(31373, 32160) };
		return func(a_reflections);
	}

	/** @brief Builds a dynamic cubemap reflection the way TESWaterReflections' constructor builds an exterior water's, with no water material. */
	RE::TESWaterReflections* CreateDynamicReflections()
	{
		auto* reflections = RE::malloc<RE::TESWaterReflections>();
		if (!reflections)
			return nullptr;
		std::memset(static_cast<void*>(reflections), 0, sizeof(RE::TESWaterReflections));
		*reinterpret_cast<std::uintptr_t*>(reflections) = RE::VTABLE_TESWaterReflections[0].address();
		stl::atomic_ref objectCount{ *RE::NiRefObject::GetTotalObjectCount() };
		++objectCount;

		reflections->flags |= kDynamicCubemapFlag;
		for (std::uint32_t side = 0; side < std::size(reflections->cubeMapSides); ++side)
			reflections->cubeMapSides[side] = { side, 0.0f };
		reflections->IncRefCount();
		return reflections;
	}
}

void WaterReflectionCubemapFix::Install()
{
	if (REL::Module::IsVR()) {
		logger::info("[Water Reflection Cubemap Fix] VR: not installed");
		return;
	}
	stl::detour_thunk<Main_RenderWaterEffects>(REL::RelocationID(35561, 36560));
	stl::write_vfunc<0x35, BSCubeMapCamera_RenderCubemap>(RE::VTABLE_BSCubeMapCamera[0]);
	installed = true;
}

void WaterReflectionCubemapFix::RenderExteriorCubemap()
{
	// Cloud Shadows captures the clouds from the reflection cube, but the engine renders it only for dynamic-cubemap water
	const auto sky = globals::game::sky;
	const auto state = globals::state;
	lastExteriorCheckFrame = state->frameCount;
	if (lastCubemapFrame == state->frameCount) {
		lastExteriorResult = ExteriorResult::kWaterRendered;
		return;
	}
	if (!sky || sky->mode.get() != RE::Sky::Mode::kFull) {
		lastExteriorResult = ExteriorResult::kNoFullSky;
		return;
	}
	if (globals::game::ui && globals::game::ui->IsMenuOpen(RE::MapMenu::MENU_NAME)) {
		lastExteriorResult = ExteriorResult::kMapMenu;
		return;
	}

	const auto player = RE::PlayerCharacter::GetSingleton();
	const auto waterSystem = RE::TESWaterSystem::GetSingleton();
	if (!player || !player->GetParentCell() || !waterSystem) {
		lastExteriorResult = ExteriorResult::kNoPlayerOrWater;
		return;
	}

	if (!exteriorReflections)
		exteriorReflections = CreateDynamicReflections();
	if (!exteriorReflections) {
		lastExteriorResult = ExteriorResult::kCreateFailed;
		return;
	}

	// Dynamic Cubemaps picks its mode from activeReflections (set by the reflection pass): CS's own update leaves it as the
	// engine's water reflections left it, so Dynamic Cubemaps and IBL read exactly what they read before.
	const bool engineReflections = state->activeReflections;
	{
		// TESWaterSystem::Update holds this lock while it updates the water's own reflections
		RE::BSSpinLockGuard guard(waterSystem->lock);
		renderingExterior = true;
		UpdateReflectionsActor(exteriorReflections);
		renderingExterior = false;
	}
	state->activeReflections = engineReflections;
	lastExteriorFrame = state->frameCount;
	lastExteriorResult = ExteriorResult::kRendered;
}

void WaterReflectionCubemapFix::Main_RenderWaterEffects::thunk()
{
	func();
	RenderExteriorCubemap();
}

void WaterReflectionCubemapFix::BSCubeMapCamera_RenderCubemap::thunk(RE::NiAVObject* camera, int faces, bool a3, bool a4, bool a5)
{
	lastCubemapFrame = globals::state->frameCount;
	func(camera, faces, a3, a4, a5);
}
