#pragma once

#include <cstdint>
#include <string>

#include <d3d11.h>

/**
 * @brief (54k) The D3D11 immediate-context calls that had no timer, by kind; every single context call that held the render thread for half a
 * millisecond or more, with the pass, the place in the world render and the resource; and the bytes renamed by WRITE_DISCARD maps.
 *
 * Why: Whiterun frames stand 5 - 19 ms inside a world pass in a D3D11 call none of the timers covered (54j "World spike" lines). The driver can
 * make any call wait (its command queue is full, a renamed buffer needs memory), state setters included.
 *
 * Runs only while an F7 trace records every detail (not in the light mode, not for the overlay): two TSC reads per call. Otherwise one jump
 * and one branch per call. Measurement only.
 */
namespace Util::ContextTiming
{
	enum class Kind : int
	{
		Shaders,
		Constants,
		Resources,  ///< shader resource views, compute UAVs
		Samplers,
		InputAssembler,
		OutputMerger,
		Rasterizer,  ///< state, viewports, scissors, stream output
		Queries,     ///< Begin, End, SetPredication
		Other,
		Count
	};
	inline constexpr int kKinds = static_cast<int>(Kind::Count);
	inline constexpr double kStallMs = 0.5;  ///< a call that long is listed
	inline constexpr int kMaxStalls = 8;     ///< listed per frame (all are counted)

	/// One frame's result.
	struct Frame
	{
		bool valid = false;
		float ms[kKinds]{};
		float worldMs = 0.0f;  ///< of which inside the world render (world_driver_ms does not contain it)
		std::uint32_t calls = 0;
		std::uint64_t discardBytes = 0;
		std::uint32_t discards = 0, noOverwrites = 0;
		std::uint32_t stalls = 0;  ///< context and device calls of kStallMs or more, the ones timed elsewhere included
		float stallMs = 0.0f;
		std::string stallText;  ///< "<call> <ms> @ <place> <resource>; ..." (no commas)
	};

	void Install(ID3D11DeviceContext* a_context);
	/// Latched once per frame, right after Present (render thread): starts the next frame empty.
	void SetOn(bool a_on);
	[[nodiscard]] bool On();
	/// The frame since the last SetOn. Render thread, before SetOn.
	Frame Take();

	/// A call timed elsewhere that took a_ms (listed when long enough). Any thread; only the main thread's are listed with a place.
	void NoteCall(const char* a_call, double a_ms, ID3D11Resource* a_resource = nullptr, const char* a_detail = "");
	/// A Map of the immediate context (its type decides what is counted).
	void NoteMapType(ID3D11Resource* a_resource, D3D11_MAP a_type);
}
