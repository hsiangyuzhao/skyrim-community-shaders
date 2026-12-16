#pragma once
// (S3.1b C11, tools\screfrender\s31b-definitions.md B1 / B3, amendment 2 = B8) The light-input recording, Selector subset (spec-s21 section 10,
// spec-s31 Q8): while a fidelity pair or a scene snapshot records, every Select writes its gathered inputs (FrameIn after Gather and Hooks, the
// Config with the vectors and the reach point it points at, the call's arguments), every QPC value it read and all its outputs and asks into
// <capture>\lightrec\frames.bin; the Selector's state blob is written before the first recorded Select (start) and after the last (end), the
// selection resets (Clear / ForgetHistory) between recorded points and the selector mirror's per-frame result as their own records, and a
// header with the format version, the struct sizes and the build first. tools\screplay's selector-replay reads it back with Read and replays the
// core frame by frame (same serialiser for the outputs: a byte compare names the first differing section). Nothing is recorded while no
// capture runs (one test per Select).

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "SelectorInput.h"

namespace RayTracingPointLights
{
	class Selector;
	struct Config;
	struct GpuSource;
}

namespace RayTracingLightRec
{
	namespace P = RayTracingPointLights;

	/// frames.bin's format (B8): 2 = header, reset, mirror records and the reach point. (54k) 3 = 2 with LightRead::hidden recorded and every
	/// struct's padding written as zero (the same layout and sizes). Read takes 2 and 3; in a 2 the hidden flag is unknown and reads false.
	inline constexpr std::uint32_t kFormatVersion = 3;
	inline constexpr std::uint32_t kFormatVersionOldest = 2;

	/// Starts recording into a_folder\lightrec (created; the header written): the next Select writes `start` (the Selector's state blob) before
	/// its frame. a_maxFrames > 0: no frame is recorded after that many; the recording then closes at the next End or the next Select (end blob
	/// before it). 0: until End.
	bool Begin(const std::filesystem::path& a_folder, std::uint32_t a_maxFrames, std::string& o_error);
	/// Writes the resets since the last recorded point and `end` (a_selector's state blob; none when null: a failed capture), then layout.json,
	/// and closes. Nothing when not recording.
	void End(const P::Selector* a_selector);
	[[nodiscard]] bool Active();
	/// Recording finished (End) since the last Begin.
	[[nodiscard]] bool Finished();
	[[nodiscard]] std::uint32_t Frames();
	[[nodiscard]] std::uint64_t Bytes();
	[[nodiscard]] std::string Error();
	/// The game frames whose outputs the selector mirror replaced (recorded frames only).
	[[nodiscard]] const std::vector<std::uint32_t>& AdoptedFrames();

	// The observer (SelectorGather.h SelectWith, engine source only): after Hooks, before Select (it installs the QPC recorder in a_in),
	// and after Select (before the asks are repeated).
	void BeforeSelect(const P::Selector& a_selector, const P::Config& a_config, const double a_camera[3], const float a_viewProj[16],
		const float a_rect[4], std::uint32_t a_frame, P::FrameIn& io_in);
	void AfterSelect(const P::Selector& a_selector, std::uint32_t a_scan, const P::GpuSource* a_sources, const P::SelectorAsks& a_asks);
	/// (B8.SF2) After SelectorMirror::Run: whether the mirror replaced a_frame's outputs (a `mirror` record when a_frame was just recorded).
	void Mirror(std::uint32_t a_frame, bool a_adopted);

	/// The outputs and asks of one Select, serialised (the recorder and the replay use this one function); o_sections: (name, offset).
	void PutOutputs(std::vector<std::uint8_t>& o_bytes, std::vector<std::pair<const char*, std::size_t>>& o_sections, const P::Selector& a_selector,
		std::uint32_t a_scan, const P::GpuSource* a_sources, const P::SelectorAsks& a_asks);

	/// One recorded frame, read back.
	struct Frame
	{
		std::vector<std::uint8_t> resetsBefore;  // Selector::kResetClear / kResetForgetHistory, in call order, before this Select
		std::uint32_t frame = 0;
		double camera[3]{};
		float viewProj[16]{};
		float rect[4]{};
		std::vector<std::uint8_t> config;  // sizeof(Config) bytes; forced / owners / reachPoint point at the members below when they were set
		bool hasForced = false, hasOwners = false, hasReach = false;
		std::vector<const RE::BSLight*> forced;
		std::vector<std::pair<const void*, std::uint32_t>> owners;
		double reach[3]{};
		P::FrameIn in;  // the function pointers are null; oldClassify says whether a callback ran
		bool oldClassify = false;
		std::vector<std::int64_t> qpc;  // every QPC value Select read, in order
		std::vector<std::uint8_t> outputs;  // PutOutputs' bytes
		bool mirrorRecorded = false, mirrorAdopted = false;
	};
	struct Recording
	{
		std::uint32_t version = 0;
		std::string build;
		std::vector<std::uint8_t> start, end;
		std::vector<Frame> frames;
		std::vector<std::uint8_t> resetsBeforeEnd;
	};
	/// Reads <a_folder>\lightrec\frames.bin. False with o_error when it is missing, malformed, of another format version or written with
	/// other struct sizes (named, with both sizes).
	bool Read(const std::filesystem::path& a_folder, Recording& o_recording, std::string& o_error);
}
