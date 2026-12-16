// (54i) Offline check of src/Features/RayTracing/ContractSize.h: the prewarm's record size against RunFrame's render size.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\contract_size_test.cpp && contract_size_test.exe
#include "Features/RayTracing/ContractSize.h"

#include <cstdio>
#include <initializer_list>
#include <utility>

using namespace RayTracingContractSize;

int main()
{
	int failures = 0, checks = 0;
	const auto check = [&](bool a_ok, const char* a_what) {
		++checks;
		if (!a_ok && ++failures < 20)
			std::printf("  FAIL: %s\n", a_what);
	};
	// Upscaling::ConfigureUpscaling makes the scale from whole render pixels; RunFrame truncates screen x scale: the prewarm must agree for any
	// screen and quality, and Ready must hold for exactly that size.
	for (const auto& [sw, sh] : { std::pair{ 3840, 2160 }, { 2560, 1440 }, { 1920, 1080 }, { 3440, 1440 }, { 5120, 1440 } })
		for (int pct = 33; pct <= 100; ++pct) {
			const int rw = sw * pct / 100, rh = sh * pct / 100;
			const float sx = static_cast<float>(rw) / static_cast<float>(sw), sy = static_cast<float>(rh) / static_cast<float>(sh);
			const float x = static_cast<float>(sw) * sx, y = static_cast<float>(sh) * sy;  // ConvertToDynamic without the lock
			const Size run{ static_cast<unsigned>(x), static_cast<unsigned>(y) };          // RunFrame
			const Size wanted = Wanted({}, FromScale(static_cast<float>(sw), static_cast<float>(sh), sx, sy));
			check(wanted == run, "no hair layer: RunFrame's size");
			check(Wanted(run, run) == run && Ready(true, wanted, run), "ready at that size");
			if (pct < 100)
				check(!Ready(true, { static_cast<unsigned>(sw), static_cast<unsigned>(sh) }, wanted), "the output size is not ready (the 54g fault)");
		}
	check(Wanted({ 1921, 1080 }, { 1920, 1080 }) == Size{ 1921, 1080 }, "a layer a texel off decides");
	check(Wanted({ 2560, 1440 }, { 1920, 1080 }) == Size{ 1920, 1080 }, "a layer of another quality mode does not");
	check(!Wanted({ 1920, 1080 }, {}).Valid(), "render size unknown: nothing to prepare");
	check(!Ready(true, { 1920, 1080 }, {}) && !Ready(false, { 1920, 1080 }, { 1920, 1080 }), "not ready without a size or a texture");
	std::printf("contract_size_test: %d checks, %d failure(s)\n", checks, failures);
	return failures ? 1 : 0;
}
