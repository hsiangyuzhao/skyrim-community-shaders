// The reflections' attribute buffer (src/Features/RayTracing/MaterialAttributes.h: the plugin's own allocator and rules): a place is captured behind the
// loading screen, the buffer gets its size there (Backend::ReserveAttributes), and then its largest cell is captured once more while playing, beside the old
// capture. In the game the buffer neither grows nor refuses a range, unless its limit is reached.
// cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\attr_reserve_test.cpp
#include "Features/RayTracing/MaterialAttributes.h"

#include <cstdio>
#include <vector>

namespace A = RayTracingRT;

namespace
{
	constexpr std::uint64_t kMB = 1ull << 20, kStep = 32 * kMB;
	int failures = 0;

	struct Buffer
	{
		std::uint64_t bytes = 64 * kMB, most;
		A::AttrRangeAllocator ranges;
		int growths = 0, refused = 0;
		explicit Buffer(std::uint64_t a_most) : most(a_most) { ranges.Reset(static_cast<std::uint32_t>(bytes / 16)); }
		void Grow(std::uint64_t a_bytes)
		{
			bytes = a_bytes < most ? a_bytes : most;
			ranges.Grow(static_cast<std::uint32_t>(bytes / 16));
			++growths;
		}
		// Chunks of at most 2 MB. (as Backend::AllocateAttributes)
		void Capture(std::uint64_t a_bytes, bool a_mayGrow)
		{
			for (std::uint64_t left = a_bytes; left > 0;) {
				const std::uint64_t part = left < 2 * kMB ? left : 2 * kMB;
				left -= part;
				std::uint32_t offset = 0;
				if (!ranges.Allocate(static_cast<std::uint32_t>(part / 16), offset)) {
					if (a_mayGrow && bytes < most)
						Grow(bytes + kStep);
					if (!ranges.Allocate(static_cast<std::uint32_t>(part / 16), offset))
						++refused;
				}
				if (a_mayGrow && bytes < most && A::AttrOverFull(ranges.Used() * 16, bytes))
					Grow(bytes + kStep);
			}
		}
	};

	void Play(const char* a_name, std::uint64_t a_cellMB, int a_cells, std::uint64_t a_restMB, std::uint64_t a_mostMB, bool a_reserve, bool a_enough)
	{
		Buffer buffer(a_mostMB * kMB);
		for (int i = 0; i < a_cells; ++i)
			buffer.Capture(a_cellMB * kMB, true);
		buffer.Capture(a_restMB * kMB, true);
		if (a_reserve)
			if (const auto bytes = A::AttrBytesFor(buffer.ranges.Used() * 16, a_cellMB * kMB, buffer.bytes, kStep, buffer.most); bytes > buffer.bytes)
				buffer.Grow(bytes);
		const int before = buffer.growths, refusedBefore = buffer.refused;
		buffer.Capture(a_cellMB * kMB, false);
		const bool wouldGrow = buffer.bytes < buffer.most && A::AttrOverFull(buffer.ranges.Used() * 16, buffer.bytes);
		const bool enough = buffer.growths == before && buffer.refused == refusedBefore && !wouldGrow;
		const bool ok = enough == a_enough && buffer.bytes <= buffer.most;
		failures += ok ? 0 : 1;
		std::printf("%s  %-66s %3llu MB, %3llu used with the cell twice, refused %d%s\n", ok ? "PASS" : "FAIL", a_name, static_cast<unsigned long long>(buffer.bytes / kMB),
			static_cast<unsigned long long>(buffer.ranges.Used() * 16 / kMB), buffer.refused - refusedBefore, wouldGrow ? ", would grow in the game" : "");
	}
}

int main()
{
	Play("the Blue Palace: one cell of 41 MB, 19 MB beside it", 41, 1, 19, 256, true, true);
	Play("... without the reservation (55b2), for comparison", 41, 1, 19, 256, false, false);
	Play("a town: 25 cells of 3 MB, 20 MB beside them", 3, 25, 20, 256, true, true);
	Play("a small room", 4, 1, 6, 128, true, true);
	Play("... needs nothing reserved", 4, 1, 6, 128, false, true);
	Play("the limit of 128 MB holds", 60, 1, 30, 128, true, false);
	for (std::uint64_t cell = 1; cell <= 60; ++cell)
		for (std::uint64_t rest = 0; rest <= 60; rest += 5) {
			const auto bytes = A::AttrBytesFor((cell + rest) * kMB, cell * kMB, 64 * kMB, kStep, 256 * kMB);
			if (bytes > 256 * kMB || bytes < 64 * kMB || (bytes < 256 * kMB && A::AttrOverFull((2 * cell + rest) * kMB, bytes)) ||
				(bytes > 64 * kMB && !A::AttrOverFull((2 * cell + rest) * kMB, bytes - kStep))) {
				++failures;
				std::printf("FAIL  cell %llu, rest %llu: %llu MB\n", static_cast<unsigned long long>(cell), static_cast<unsigned long long>(rest), static_cast<unsigned long long>(bytes / kMB));
			}
		}
	std::printf("%s\n", failures ? "FAILED" : "all passed");
	return failures ? 1 : 0;
}
