#pragma once
// (S3.1b C11, tools\screfrender\s31b-definitions.md B1 / B3) The light-input recording, Selector subset (spec-s21 section 10, spec-s31 Q8):
// while a fidelity pair or a scene snapshot records, every Select writes its gathered inputs (FrameIn after Gather and Hooks, the Config,
// the call's arguments), every QPC value it read and all its outputs and asks into <capture>\lightrec\frames.bin; the Selector's state blob
// is written before the first recorded Select (start) and after the last (end). tools\screplay's selector-replay reads it back with Read
// and replays the core frame by frame (same serialiser for the outputs: a byte compare names the first differing section).
// Nothing is recorded while no capture runs (one test per Select).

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

	/// Starts recording into a_folder\lightrec (created): the next Select writes `start` (the Selector's state blob) before its frame.
	/// a_maxFrames > 0: recording ends by itself after that many frames (the end blob written); 0: until End.
	bool Begin(const std::filesystem::path& a_folder, std::uint32_t a_maxFrames, std::string& o_error);
	/// Writes `end` (a_selector's state blob; none when null) and layout.json, then closes. Nothing when not recording.
	void End(const P::Selector* a_selector);
	[[nodiscard]] bool Active();
	/// Recording finished (End, or a_maxFrames reached) since the last Begin.
	[[nodiscard]] bool Finished();
	[[nodiscard]] std::uint32_t Frames();
	[[nodiscard]] std::uint64_t Bytes();
	[[nodiscard]] std::string Error();

	// The observer (SelectorGather.h SelectWith, engine source only): after Hooks, before Select (it installs the QPC recorder in a_in),
	// and after Select (before the asks are repeated).
	void BeforeSelect(const P::Selector& a_selector, const P::Config& a_config, const double a_camera[3], const float a_viewProj[16],
		const float a_rect[4], std::uint32_t a_frame, P::FrameIn& io_in);
	void AfterSelect(const P::Selector& a_selector, std::uint32_t a_scan, const P::GpuSource* a_sources, const P::SelectorAsks& a_asks);

	/// The outputs and asks of one Select, serialised (the recorder and the replay use this one function); o_sections: (name, offset).
	void PutOutputs(std::vector<std::uint8_t>& o_bytes, std::vector<std::pair<const char*, std::size_t>>& o_sections, const P::Selector& a_selector,
		std::uint32_t a_scan, const P::GpuSource* a_sources, const P::SelectorAsks& a_asks);

	/// One recorded frame, read back.
	struct Frame
	{
		std::uint32_t frame = 0;
		double camera[3]{};
		float viewProj[16]{};
		float rect[4]{};
		std::vector<std::uint8_t> config;  // sizeof(Config) bytes; forced / owners point at the vectors below when they were set
		bool hasForced = false, hasOwners = false;
		std::vector<const RE::BSLight*> forced;
		std::vector<std::pair<const void*, std::uint32_t>> owners;
		P::FrameIn in;  // the function pointers are null; oldClassify says whether a callback ran
		bool oldClassify = false;
		std::vector<std::int64_t> qpc;  // every QPC value Select read, in order
		std::vector<std::uint8_t> outputs;  // PutOutputs' bytes
	};
	struct Recording
	{
		std::vector<std::uint8_t> start, end;
		std::vector<Frame> frames;
	};
	/// Reads <a_folder>\lightrec\frames.bin. False with o_error when it is missing or malformed.
	bool Read(const std::filesystem::path& a_folder, Recording& o_recording, std::string& o_error);
}
