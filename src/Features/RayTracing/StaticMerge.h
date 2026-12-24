#pragma once
// Statics whose 3D comes after their cell was captured. Each has instances of its own at once (nothing waits for its shadow); once the arrivals have
// stopped the cell is captured anew, one time for all of them, and they go into its chunks with the rest. The same indoors and outdoors.
// Engine-free: Scene.cpp counts and acts, tools\late_statics_test runs it.

#include <algorithm>
#include <cstdint>

namespace RayTracingStaticMerge
{
	inline constexpr std::uint32_t kSettledFrames = 90;  // a cell is captured anew at the earliest this long after its last capture (also for other reasons)
	inline constexpr std::uint32_t kQuietFrames = 45;    // no arrival for so long: the loading is over
	inline constexpr std::uint32_t kPatienceFrames = 900;  // arrivals that never stop are merged after this long all the same
	inline constexpr std::uint32_t kMaxMerges = 3;       // per cell, while it stays loaded; each at twice the distance of the one before
	inline constexpr std::uint32_t kApartFrames = 1200;  // many still apart this long after the capture: said in the log and the menu
	inline constexpr std::uint32_t kApartStatics = 64;   // ... many: so many, and a quarter of those in the chunks

	/// One captured cell. late and apart are counted anew every frame.
	struct State
	{
		std::uint32_t late = 0;         // its statics with instances of their own only because they came after its capture
		std::uint32_t apart = 0;        // all its statics with instances of their own (also those whose parts move, or that the game hides and shows)
		std::uint32_t merges = 0;       // captures for the sake of the late ones
		std::uint32_t lastArrival = 0;  // frame
		bool told = false;              // the log line of kApartFrames

		/// The late ones still to be merged; past the last merge they stay as they are.
		[[nodiscard]] std::uint32_t Waiting() const { return merges < kMaxMerges ? late : 0u; }
		[[nodiscard]] bool Due(std::uint32_t a_frame, std::uint32_t a_capturedFrame) const
		{
			const std::uint32_t since = a_frame - a_capturedFrame;
			return Waiting() > 0 && since >= (kSettledFrames << merges) && (a_frame - lastArrival >= kQuietFrames || since >= kPatienceFrames);
		}
		/// More of its statics are apart than there should be, and nothing is about to change that.
		[[nodiscard]] bool StaysApart(std::uint32_t a_frame, std::uint32_t a_capturedFrame, std::uint32_t a_inChunks) const
		{
			return apart >= std::max(kApartStatics, a_inChunks / 4) && a_frame - a_capturedFrame >= kApartFrames;
		}
	};
}
