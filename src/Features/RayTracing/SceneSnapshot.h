#pragma once

#include "SnapshotIO.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

/**
 * @brief (54b) RT refactor S0.1: the static scene snapshot. One frame of everything the RT services consume from the game, as raw inputs
 * (engine vertex / index copies, bone palettes, alpha textures with every mip, the light table, screen targets, camera), written once per
 * library scene so that S0.2 can rebuild the BVH and replay any trace offline. Format: specs\spec-batch54b.md (version kFormatVersion).
 *
 * Ray Tracing > Diagnostics > "Capture Scene Snapshot": armed from the menu, it fires on the first world frame at least kDelaySeconds
 * after the menu closed (one frame, a visible hitch on that frame), never a sequence. Pieces of that frame:
 *   - frame start (RayTracing::Prepass): folder, meta, camera; the Light Census is asked for this very frame (Light Limit Fix gathers after);
 *   - trace time (before the backend's ExecuteFrame): screen targets as the trace sees them, geometry, characters, wind, lights, water;
 *   - after the G-buffer (Upscaling's post-processing hook, before upscaling): the final screen targets; then the presented image (PNG);
 *   - the following frames: the census file is copied in, the manifest is written.
 * Without a trace on that frame (Ray Tracing off / not running) the CPU sections are written after the G-buffer and the trace-time screen
 * section is missing with the reason. Render thread only.
 */
namespace RayTracingSnapshot
{
	using json = nlohmann::json;
	inline constexpr int kFormatVersion = 1;
	inline constexpr double kDelaySeconds = 1.0;
	inline constexpr std::uint64_t kMinFreeBytes = 4ull << 30;          // refused below 4 GiB free
	inline constexpr std::uint64_t kAlphaTextureBudget = 2ull << 30;    // alpha textures read back at most (then path only)

	/// What the parts (Scene, Characters, the light selector) write through.
	struct Context
	{
		SnapshotIO::Folder* folder = nullptr;
		std::uint32_t frame = 0;
		// Meshes (geometry/meshes.bin, characters/blobs.bin): de-duplicated by content hash.
		std::unordered_map<std::uint64_t, json> meshes;
		// Alpha textures (alpha/textures.bin): by resource, then by content of the first subresource.
		std::unordered_map<const void*, std::string> textures;
		std::uint64_t textureBytes = 0;
		std::uint32_t texturesSkippedBudget = 0;

		/// The raw engine mesh of a BSTriShape (rendererData vertex / index copies), written once per content hash to geometry/meshes.bin
		/// with a line in geometry/meshes.jsonl. Returns {hash, ...} or {error}.
		json WriteMesh(RE::BSGeometry* a_geometry);
		/// An alpha texture (every mip and slice) written once to alpha/textures.bin + alpha/textures.jsonl; returns its id ("" + o_error).
		std::string WriteAlphaTexture(void* a_texture2D, const std::string& a_path, std::string& o_error);
		/// Bytes appended to a blob file: {file, offset, bytes}.
		json WriteBlob(const std::string& a_relative, const void* a_data, std::size_t a_bytes);
	};

	// ---- Engine reads shared by the parts (SEH-guarded where they chase pointers) ---------------------------------------------------
	bool SafeCopy(void* a_destination, const void* a_source, std::size_t a_bytes);
	json TransformJson(const RE::NiTransform& a_transform);
	/// Shape name, geometry address, reference / base form, model path, parent chain (4 names).
	json GeometryIdentity(RE::BSGeometry* a_geometry, RE::TESObjectREFR* a_ref);
	/// The raw classification inputs: geometry type, shader property type and flags, alpha property, material alpha, skin, hidden, ...
	json ShaderInputs(RE::BSGeometry* a_geometry);
	/// For an alpha-tested / blended shape: texture path, NiAlphaProperty, the RT alpha material, the texture (read back via a_context).
	json AlphaInputs(Context& a_context, RE::BSGeometry* a_geometry);

	class Capture
	{
	public:
		enum class State
		{
			Idle,
			Armed,      // waiting for the menu to close and the delay
			Firing,     // this frame is the snapshot frame
			Finishing,  // waiting for the census and the image, then the manifest
			Done,
			Failed
		};

		/// The menu button. False (o_error) when it cannot start (busy, disk space).
		bool Arm(std::string& o_error);
		/// Frame start: Armed -> Firing when due (returns true on the firing frame); Finishing -> the manifest when everything is in.
		bool FrameStart(std::uint32_t a_frame, const std::string& a_cellTag);
		[[nodiscard]] bool Firing(std::uint32_t a_frame) const { return state_ == State::Firing && frame_ == a_frame; }
		[[nodiscard]] State GetState() const { return state_; }
		[[nodiscard]] bool Busy() const { return state_ == State::Armed || state_ == State::Firing || state_ == State::Finishing; }
		Context& Ctx() { return context_; }
		SnapshotIO::Folder& Out() { return folder_; }

		/// Records a section for the manifest (present, or missing with the reason); extra fields merged into its entry.
		void Section(const std::string& a_name, bool a_present, const std::string& a_reason, json a_extra = json::object());
		[[nodiscard]] bool HasSection(const std::string& a_name) const;
		/// The firing frame's last piece ran: Finishing (the census / image wait), or Failed with a_error.
		void EndFiring(bool a_waitImage);
		void Fail(const std::string& a_error);
		/// The presented image of the firing frame was written (or not: a_reason).
		void ImageDone(bool a_ok, const std::string& a_reason);
		void NoteTraceTime(bool a_on) { traceCaptured_ = a_on; }
		[[nodiscard]] bool TraceCaptured() const { return traceCaptured_; }
		void SetCensusRequested(bool a_requested, std::string a_reason) { censusRequested_ = a_requested, censusReason_ = std::move(a_reason); }

		[[nodiscard]] std::string StatusLine() const;

	private:
		void WriteManifest();

		State state_ = State::Idle;
		std::uint32_t frame_ = 0;
		std::int64_t armedQpc_ = 0, closedQpc_ = 0, startQpc_ = 0;
		std::uint32_t finishFrames_ = 0;
		bool imagePending_ = false;
		bool traceCaptured_ = false;
		bool censusRequested_ = false;
		std::string censusReason_;
		SnapshotIO::Folder folder_;
		Context context_;
		json sections_ = json::array();
		std::string lastStatus_;
		std::string error_;
	};
}
