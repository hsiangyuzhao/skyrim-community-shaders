#pragma once

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <d3d11.h>

#include "RtLaps.h"  // (S1.4a C3) every Backend entry point inside a capture session counts as the capture's commit

/**
 * @brief (54c) RT refactor S0.2: the Backend input recorder of a fidelity pair (specs\spec-batch54c.md "Backend stream").
 *
 * While a pair is armed, Backend::SetRecorder() points the Backend at a Recorder and every public call that changes the Backend's state
 * (creation and release of BLASes, alpha / skin / wind / material objects, the texture Ensure / Release calls, the per-frame calls and
 * their FrameInput) is appended, with its arguments and handle results, to backend\stream.bin in the pair folder. On the pair's two
 * capture frames the D3D11 side of every Backend-owned resource the D3D12 passes can read is copied out (frame entry, after the
 * afterReady callback) and, on the recorded frame, every output after the GPU is done. tools\screplay replays the stream into a fresh
 * Backend built from the same sources and compares the outputs bit for bit.
 *
 * With no recorder (every frame without an armed pair) each hook is one null-pointer test: RecScope's constructor returns at once and
 * ExecuteFrame / PrepareFrame / the handle-returning calls go straight to their bodies (nothing else of the Backend changes).
 * Render thread only (the hooks of nested Backend calls -- a public call made from inside another -- are not recorded: thread-local depth).
 */
namespace RayTracingRT
{
	class Backend;
	struct ChunkGeometry;
	struct SkinGeometry;
	struct WindGeometry;
	struct AlphaMaterial;
	struct FrameInput;
	struct MaterialEmission;
	struct TerrainLayerSource;

	/// Every recorded call. The numbers are the stream format: append only, never renumber.
	enum class RecOp : std::uint16_t
	{
		Initialize = 1,
		Shutdown,
		EnsureTextures,
		EnsureAfterReadyFence,
		OnSwitchedOff,
		ReleaseIdleResources,
		SetResidencyHigh,
		SetTransition,
		BeginFrame,
		Tick,
		Prewarm,
		BuildOnly,
		WaitSubmitted,
		ExecuteFrame,
		PrepareFrame,
		AbandonPrepared,
		WaitForTrace,
		WaitForSun,
		WaitForAO,
		WaitForReflections,
		WaitForFog,
		TakeSubmitSample,
		ResetGpuReadings,
		ResetTlasCheck,
		CreateBlas,
		ReleaseBlas,
		ReleaseAllBlas,
		AcquireAlphaTexture,
		ReleaseAlphaTexture,
		CreateAlphaInfo,
		ReleaseAlphaInfo,
		RecordAlphaCopies,
		ReleaseAlphaResources,
		ClearAlphaFault,
		SetAlphaPrealloc,
		PreallocateAlphaInfoBuffers,
		CreateSkinShape,
		ReleaseSkinShape,
		CreateSkinAlphaInfo,
		UpdateSkinRest,
		RetainMaterial,
		ReleaseSkinResources,
		ClearSkinFault,
		SetSkinKeep,
		TakeSkinGroupEvents,
		CreateWindSource,
		ReleaseWindSource,
		CreateWindBlas,
		SetWindPose,
		SetWindCull,
		SetWindLate,
		ReleaseWindResources,
		ClearWindFault,
		EnsurePointTextures,
		ReleasePointResources,
		ClearPointFault,
		EnsureHairLayer,
		ReleaseHairLayer,
		ResetHairLayerFailure,
		EnsurePointWaterTextures,
		ReleasePointWaterTextures,
		EnsurePointWideTextures,
		ReleasePointWideTextures,
		RetiredCaptureRead,  // no call: its number stays taken (older recordings carry it, with two std::uint32_t arguments)
		TakeProbeResult,
		ReleaseDebugTools,
		EnsurePointDepthPrev,   // no call: its number stays taken (older recordings carry it, without arguments)
		ReleasePointDepthPrev,  // likewise
		EnsurePointRemainderTexture,
		ReleasePointRemainderTexture,
		EnsurePointBlueNoise,
		EnsureAOTextures,
		ReleaseAOResources,
		EnsureAONormalTexture,
		ReleaseAONormalTexture,
		EnsureAOBentTexture,
		ReleaseAOBentTexture,
		ClearAOFault,
		EnsureReflectTextures,
		ReleaseReflectResources,
		EnsureReflectWaterTexture,
		ReleaseReflectWaterTexture,
		ClearReflectFault,
		EnsureReflectSurfaceTextures,
		ReleaseReflectSurfaceTextures,
		EnsureFogTextures,
		ReleaseFogTextures,
		SetMaterialsEnabled,
		PrepareMaterialResources,
		AcquireMaterial,
		AcquireTerrainMaterial,
		ReleaseMaterial,
		UpdateMaterials,
		MaterialHousekeeping,
		SetAttrCap,
		SetAttrAdaptive,
		SetMergedSkin,  // (S1.4a C4) a bool; in recordings up to 54w only (no Backend call any more): the value must keep its number
		// Not Backend calls: markers written by the recorder itself.
		CarriedState = 200,  // the Backend members a Shutdown keeps (written when the recorder is attached to a stopped Backend)
		Result,              // the result of the record before it (handles, bools)
		Capture,             // a capture frame: which resource set was written (entry / afterReady / outputs) and where
		End                  // the stream is complete
	};
	[[nodiscard]] const char* RecOpName(RecOp a_op);

	inline constexpr char kRecMagic[8] = { 'C', 'S', 'R', 'T', 'S', 'T', 'R', 'M' };
	inline constexpr std::uint32_t kRecVersion = 1;

	/// The little-endian byte writer of a record's payload.
	struct RecWriter
	{
		std::vector<std::uint8_t> bytes;
		void Raw(const void* a_data, std::size_t a_size)
		{
			const auto* p = static_cast<const std::uint8_t*>(a_data);
			bytes.insert(bytes.end(), p, p + a_size);
		}
		template <class T>
		void Pod(const T& a_value)
		{
			static_assert(std::is_trivially_copyable_v<T>);
			Raw(&a_value, sizeof(T));
		}
		template <class T>
		void Vec(const std::vector<T>& a_values)
		{
			Pod(static_cast<std::uint64_t>(a_values.size()));
			if (!a_values.empty())
				Raw(a_values.data(), a_values.size() * sizeof(T));
		}
		template <class T>
		void Span(std::span<const T> a_values)
		{
			Pod(static_cast<std::uint64_t>(a_values.size()));
			if (!a_values.empty())
				Raw(a_values.data(), a_values.size() * sizeof(T));
		}
		void Str(std::string_view a_text)
		{
			Pod(static_cast<std::uint32_t>(a_text.size()));
			Raw(a_text.data(), a_text.size());
		}
	};

	/// The reader of the same (tools\screplay). Reads past the end throw.
	struct RecReader
	{
		const std::uint8_t* p = nullptr;
		const std::uint8_t* end = nullptr;
		void Raw(void* a_out, std::size_t a_size)
		{
			if (static_cast<std::size_t>(end - p) < a_size)
				throw std::runtime_error("record payload too short");
			std::memcpy(a_out, p, a_size);
			p += a_size;
		}
		template <class T>
		T Pod()
		{
			T v{};
			Raw(&v, sizeof(T));
			return v;
		}
		template <class T>
		std::vector<T> Vec()
		{
			const auto n = Pod<std::uint64_t>();
			if (n > static_cast<std::uint64_t>(end - p) / sizeof(T))
				throw std::runtime_error("record vector too long");
			std::vector<T> v(static_cast<std::size_t>(n));
			if (n)
				Raw(v.data(), static_cast<std::size_t>(n) * sizeof(T));
			return v;
		}
		std::string Str()
		{
			const auto n = Pod<std::uint32_t>();
			if (n > static_cast<std::uint64_t>(end - p))
				throw std::runtime_error("record string too long");
			std::string s(reinterpret_cast<const char*>(p), n);
			p += n;
			return s;
		}
		[[nodiscard]] bool Done() const { return p == end; }
	};

	// ---- Argument encoders (BackendRecord.cpp). The identity of a D3D11 object is its address in the recording process; textures and
	// views also carry their descriptions (the replay makes stand-ins of the same shape: their content is restored from the capture). ----
	void RecPut(RecWriter& a_w, const std::unique_ptr<ChunkGeometry>& a_geometry);
	void RecPut(RecWriter& a_w, const std::unique_ptr<SkinGeometry>& a_geometry);
	void RecPut(RecWriter& a_w, const std::unique_ptr<WindGeometry>& a_geometry);
	void RecPut(RecWriter& a_w, const AlphaMaterial& a_material);
	void RecPut(RecWriter& a_w, ID3D11Texture2D* a_texture);
	void RecPut(RecWriter& a_w, ID3D11ShaderResourceView* a_view);
	void RecPut(RecWriter& a_w, ID3D11ComputeShader* a_shader);
	void RecPut(RecWriter& a_w, const MaterialEmission* a_emission);
	void RecPut(RecWriter& a_w, const TerrainLayerSource& a_layers);
	void RecPut(RecWriter& a_w, std::span<const float> a_values);
	void RecPut(RecWriter& a_w, const float* a_four);  // AcquireMaterial's uvTransform[4]
	template <class T>
		requires(std::is_arithmetic_v<T> || std::is_enum_v<T>)
	void RecPut(RecWriter& a_w, const T& a_value)
	{
		a_w.Pod(a_value);
	}

	class Recorder
	{
	public:
		/// Opens backend\stream.bin under a_folder (created). a_backend: the one it records (for the resource captures).
		bool Open(const std::filesystem::path& a_folder, Backend* a_backend, std::string& o_error);
		/// Writes the End marker and closes the stream (also on failure: a_error then goes into the stream's End record).
		void Close(const std::string& a_error = {});
		[[nodiscard]] bool IsOpen() const { return out_.is_open(); }
		[[nodiscard]] const std::filesystem::path& Folder() const { return folder_; }

		void Write(RecOp a_op, const RecWriter& a_payload);
		template <class T>
		void Result(const T& a_value)
		{
			RecWriter w;
			w.Pod(a_value);
			Write(RecOp::Result, w);
		}

		// ---- Counters the pair flow reads (the "rebuilt and stable" test) ----
		[[nodiscard]] std::uint64_t Records() const { return records_; }
		[[nodiscard]] std::uint64_t CreationRecords() const { return creations_; }  // object creations (BLAS, skin, wind, alpha, material)
		[[nodiscard]] std::uint64_t Bytes() const { return bytes_; }
		[[nodiscard]] std::uint32_t Frames() const { return frames_; }  // ExecuteFrame calls recorded
		[[nodiscard]] const std::string& Error() const { return error_; }

		// ---- Capture frames ----
		/// The next ExecuteFrame is the frame before the recorded one: its DepthMask is written at entry (the Backend copies it into the
		/// point trace's previous-depth texture after the trace: the only Backend state one frame's D3D11 inputs leave behind besides PLIdx).
		void ArmPreviousFrame() { capturePrev_ = true; }
		/// The next ExecuteFrame is the recorded frame: every Backend D3D11 resource at entry and after afterReady, and after the frame (GPU
		/// done) every one again (the outputs).
		void ArmRecordedFrame() { captureNext_ = true; }
		/// The previous frame is captured: the next successful ExecuteFrame is the recorded one.
		[[nodiscard]] bool RecordedFrameNext() const { return captureNext_ && !recordedDone_; }
		/// Re-armed after a recorded frame that did not run (the two capture frames start again).
		[[nodiscard]] bool CaptureRestarted() const { return capturePrev_ && captureRestarts_ > 0; }
		[[nodiscard]] bool RecordedFrameDone() const { return recordedDone_; }
		[[nodiscard]] std::uint32_t RecordedFrameIndex() const { return recordedFrame_; }  // ExecuteFrame count of the recorded frame
		[[nodiscard]] const std::string& CaptureSummary() const { return captureSummary_; }

		// Backend side (BackendRecord.cpp).
		bool ExecuteFrameHook(Backend& a_backend, const FrameInput& a_input, bool a_prepare, bool& o_result);
		void WriteFrameInput(RecWriter& a_w, const FrameInput& a_input, bool a_afterReady);
		/// Every Backend D3D11 resource (name -> copy into the pair's content store); a_only: just that name. Returns the set's JSON line.
		std::string CaptureResources(Backend& a_backend, const char* a_set, const char* a_only);

	private:
		std::string StoreBlob(const void* a_data, std::size_t a_bytes);

		std::mutex mutex_;
		std::ofstream out_;
		std::filesystem::path folder_;
		Backend* backend_ = nullptr;
		std::uint64_t records_ = 0, creations_ = 0, bytes_ = 0;
		std::uint32_t frames_ = 0;
		bool capturePrev_ = false, captureNext_ = false, recordedDone_ = false;
		std::uint32_t recordedFrame_ = 0;
		std::uint32_t captureRestarts_ = 0;
		std::string captureSummary_;
		std::string error_;
		std::map<std::uint64_t, std::string> blobs_;  // content hash -> file (the store de-duplicates identical resources across sets)
		// Instances: the last frame's (the stream stores per frame only the instances that changed).
		std::vector<std::uint8_t> lastInstances_;
		std::uint32_t lastInstanceCount_ = 0;
	};

	/// The hook of one Backend call (see the file comment). Arguments are encoded only when a recorder is attached and the call is the
	/// outermost Backend call on this thread.
	class RecScope
	{
	public:
		template <class... A>
		RecScope(Recorder* a_recorder, RecOp a_op, const A&... a_args)
		{
			if (!a_recorder) [[likely]]
				return;
			Enter(a_recorder);
			if (top_) {
				RecWriter w;
				(RecPut(w, a_args), ...);
				recorder_->Write(a_op, w);
			}
		}
		~RecScope()
		{
			if (recorder_)
				Leave();
		}
		RecScope(const RecScope&) = delete;
		RecScope& operator=(const RecScope&) = delete;
		template <class T>
		T Ret(T a_value)
		{
			if (top_)
				recorder_->Result(a_value);
			return a_value;
		}
		[[nodiscard]] bool Top() const { return top_; }

	private:
		// (S1.4a C3) Sub-lap timing: time in a Backend entry point during a capture session (RtLaps.h) is Commit. Timing only; first, so the
		// recording itself is inside it.
		Laps::Scope lap_{ Laps::Commit };
		void Enter(Recorder* a_recorder);
		void Leave();
		Recorder* recorder_ = nullptr;
		bool top_ = false;
	};
}
