#include "EngineFix.h"

#include "EngineFixes/LandscapeSeamsFix.h"
#include "EngineFixes/ShadowmapCascadeCullingFix.h"
#include "EngineFixes/WaterReflectionCubemapFix.h"

const std::vector<EngineFix*>& EngineFix::GetOnPostPostLoadFixesList()
{
	static ShadowmapCascadeCullingFix shadowmapCascadeCullingFix;
	static WaterReflectionCubemapFix waterReflectionCubemapFix;  // (54q-cloudfix3) official #3166

	static std::vector<EngineFix*> fixes = {
		&LandscapeSeamsFix::GetInstance(),
		&shadowmapCascadeCullingFix,
		&waterReflectionCubemapFix
	};

	return fixes;
}

const std::vector<EngineFix*>& EngineFix::GetOnDataLoadedFixesList()
{
	static std::vector<EngineFix*> fixes = {};

	return fixes;
}

void EngineFix::InstallFixes(const std::vector<EngineFix*>& fixes)
{
	for (const auto fix : fixes) {
		fix->Install();
		logger::info("[Engine Fixes] Installed {}", fix->GetName());
	}
}

void EngineFix::InstallOnPostPostLoadFixes()
{
	InstallFixes(GetOnPostPostLoadFixesList());
}

void EngineFix::InstallOnDataLoadedFixes()
{
	InstallFixes(GetOnDataLoadedFixesList());
}

void EngineFix::GenerateAllShaderPermutations(RE::BSShader* a_shader)
{
	for (const auto fix : GetOnPostPostLoadFixesList())
		fix->GenerateShaderPermutations(a_shader);
	for (const auto fix : GetOnDataLoadedFixesList())
		fix->GenerateShaderPermutations(a_shader);
}
