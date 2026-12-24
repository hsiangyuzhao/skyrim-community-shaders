#pragma once
// Statics whose 3D comes after their cell was captured. Each has instances of its own at once (nothing waits for its shadow); once the arrivals have
// stopped the cell is captured anew, one time for all of them, and they go into its chunks with the rest. The same indoors and outdoors.
// Engine-free: Scene.cpp counts and acts, tools\static_merge_test runs it.

#include <cstdint>

namespace RayTracingStaticMerge
{
	inline constexpr std::uint32_t kSettledFrames = 90;  // a cell is captured anew at the earliest this long after its last capture (also for other reasons)
	inline constexpr std::uint32_t kQuietFrames = 45;    // no arrival for so long: the loading is over
	inline constexpr std::uint32_t kPatienceFrames = 900;  // arrivals that never stop are merged after this long all the same
	inline constexpr std::uint32_t kMaxMerges = 3;       // per cell, while it stays loaded; each at twice the distance of the one before
	inline constexpr std::uint32_t kApartFrames = 1200;  // still apart this long after the capture: said in the log
	inline constexpr std::uint32_t kApartStatics = 64;   // ... from so many statics on

	/// One captured cell.
	struct State
	{
		std::uint32_t waiting = 0;      // its statics with instances of their own that are to go into its chunks (counted anew every frame)
		std::uint32_t apart = 0;        // all its statics with instances of their own (their parts move, the game hid one of them, or waiting)
		std::uint32_t merges = 0;       // captures for the sake of the waiting ones
		std::uint32_t lastArrival = 0;  // frame
		bool told = false;              // the log line of kApartFrames

		[[nodiscard]] bool Due(std::uint32_t a_frame, std::uint32_t a_capturedFrame) const
		{
			const std::uint32_t since = a_frame - a_capturedFrame;
			return waiting > 0 && merges < kMaxMerges && since >= (kSettledFrames << merges) && (a_frame - lastArrival >= kQuietFrames || since >= kPatienceFrames);
		}
		/// Something is wrong with this cell: most of its statics are not in its chunks, and nothing is about to change that.
		[[nodiscard]] bool StaysApart(std::uint32_t a_frame, std::uint32_t a_capturedFrame, std::uint32_t a_inChunks) const
		{
			return apart >= kApartStatics && apart > a_inChunks && a_frame - a_capturedFrame >= kApartFrames;
		}
	};
}
