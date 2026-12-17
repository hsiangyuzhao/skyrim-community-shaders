#pragma once

#include "SnapshotIO.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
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
namespace RayTracingRT
{
	class Backend;
}

namespace RayTracingSnapshot
{
	using json = nlohmann::json;
	inline constexpr int kFormatVersion = 1;
	/// (54c) 1: meta cell / worldspace "editorID" only when valid, "name" = the localized name (UTF-8); folder "cell<formID>" without an editor ID.
	/// (54c) 2: + sections rt_frame (RT frame index, rules word), selector_state (the light selection's full state blob), ao_prev_inputs (the
	/// previous-frame depth, normals and motion RTAO's normal prep reads), chunk_membership (static chunk / BLAS membership and order).
	/// (S1.1) 4 (3 is not used: the S1.1 definitions name this v4): geometry\nodes.jsonl (every walked node's child array: capacity, _freeIdx,
	/// _size, null slots), the walk over the full slot range (minor 2 stopped at size() - 1 and missed children after null holes), shapes'
	/// "drawnInputs", geometry\unreachable_from_3d.jsonl (production-held shapes the walk did not reach; expected empty).
	/// (54k) 5: characters\shapes.jsonl "heldRest" (the backend's rest positions and normals of faces refreshed in place), characters\skipped.jsonl
	/// shader sub-rule + flags, the characters config's "skinWideBones" (Character Bones: As the Game Reads Them). Additions only.
	inline constexpr int kFormatMinorVersion = 5;
	inline constexpr double kDelaySeconds = 1.0;
	inline constexpr std::uint64_t kMinFreeBytes = 4ull << 30;          // refused below 4 GiB free
	inline constexpr std::uint64_t kStoreMinFreeBytes = 2ull << 30;     // textures go to the store only while 2 GiB stay free (else path only)
	inline constexpr std::uint32_t kArmTimeoutSeconds = 120;            // an arm that never fires (main menu, paused) is dropped

	/// What the parts (Scene, Characters, the light selector) write through.
	struct Context
	{
		SnapshotIO::Folder* folder = nullptr;
		std::uint32_t frame = 0;
		const RayTracingRT::Backend* backend = nullptr;  // (54k) held rest poses (null: not written)
		// Meshes (geometry/meshes.bin, characters/blobs.bin): de-duplicated by content hash.
		std::unordered_map<std::uint64_t, json> meshes;
		// Textures (alpha cut-outs, reflection materials, landscape layers): per snapshot by resource -> id (textures/textures.jsonl); the data
		// lives once in the shared content store Capture\texture-store\<key>.bin (key = path + format + size + mips; no path: content hash).
		std::filesystem::path storeRoot;
		std::unordered_map<const void*, std::string> textures;
		std::map<std::string, json> storeFiles;  // store key -> {path, bytes, fnv1a64} (manifest externalFiles)
		std::uint64_t textureBytesNew = 0;      // written to the store by this snapshot
		std::uint64_t textureBytesReused = 0;   // already in the store
		std::uint32_t texturesPathOnly = 0;     // disk guard: path only
		std::uint32_t textureErrors = 0;
		// (R3) The engine's update counter this frame (NiAVObject +0x104 of the player's 3D root, updated every frame): a shape whose
		// lastUpdatedFrame equals it was updated this frame, so its previousWorld is the transform before this frame's update.
		std::uint32_t referenceUpdateFrame = 0;
		bool referenceUpdateValid = false;

		/// The raw engine mesh of a BSTriShape (rendererData vertex / index copies), written once per content hash to geometry/meshes.bin
		/// with a line in geometry/meshes.jsonl. Returns {hash, ...} or {error}.
		json WriteMesh(RE::BSGeometry* a_geometry);
		/// A texture (every mip and slice) into the store (once per key) and a line in textures/textures.jsonl; returns its id ("" + o_error).
		/// a_kind: "alpha", "diffuse", "glow", "landscape" (recorded per id).
		std::string WriteTexture(void* a_texture2D, const std::string& a_path, const char* a_kind, std::string& o_error);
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
		/// (54c) A fidelity pair's snapshot: written into a_folder (the pair folder), fired by FirePair() on the pair's recorded frame (no menu wait,
		/// no arm timeout: the pair flow does both).
		bool ArmPair(const std::filesystem::path& a_folder, std::string& o_error);
		void FirePair() { pairFire_ = true; }
		[[nodiscard]] bool PairMode() const { return !pairFolder_.empty(); }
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
		void SetCensusRequested(bool a_requested, std::string a_reason)
		{
			censusRequested_ = a_requested;
			censusReason_ = std::move(a_reason);
			censusRequestTime_ = std::filesystem::file_time_type::clock::now();
		}
		/// The presented-image tap is ours (removed again at the timeout).
		void SetTapInstalled(bool a_on) { tapInstalled_ = a_on; }

		[[nodiscard]] std::string StatusLine() const;

	private:
		void WriteManifest();

		State state_ = State::Idle;
		std::filesystem::path pairFolder_;  // (54c) non-empty: a fidelity pair's snapshot
		bool pairFire_ = false;
		std::uint32_t frame_ = 0;
		std::int64_t armedQpc_ = 0, closedQpc_ = 0, startQpc_ = 0;
		std::uint32_t finishFrames_ = 0;
		bool imagePending_ = false;
		bool traceCaptured_ = false;
		bool censusRequested_ = false;
		bool tapInstalled_ = false;
		std::int64_t censusRequestQpc_ = 0;
		std::filesystem::file_time_type censusRequestTime_{};
		std::string censusReason_;
		SnapshotIO::Folder folder_;
		Context context_;
		json sections_ = json::array();
		std::string lastStatus_;
		std::string error_;
	};
}
