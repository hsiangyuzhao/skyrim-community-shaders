#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/**
 * @brief (50h) Point Light Shadows > Diagnostics > Capture Shadow Pipeline Frames: the point-light shadow pipeline's real data of N
 * consecutive frames, for offline replay (tools\plreplay) and inspection.
 *
 * Per frame that runs the point-light denoiser (S3.2: Penumbra v2 = the PointDenoiseV2FastCS chain, Off / DLSS RR = PointDenoiseV2CS; meta chain_passes):
 *   - every texture bound at t0 - t9 before the dispatch (the trace's PLVis / PLIdx / PLWide, DepthMask, the motion vectors, the history)
 *     and at u0 - u7 after it (except u3 DebugColor), copied GPU -> staging with the D3D11 context, cropped to the render size (Size.xy);
 *   - both constant buffers as the shader saw them (b0 RayTracingCB, b1 PointDenoiseCB, raw bytes);
 *   - the point-light trace that produced this frame's PLVis / PLIdx: its constants and the source table exactly as uploaded (the 64
 *     sources plus the Stable Light Choice reprojection record);
 *   - the light tags handed to Lighting this frame (LightLimitFix -> RayTracing::PointLightTag), what was bound at t40 / t41 / t46;
 *   - the presented frame (full resolution PNG, HDR10 tone-mapped as the screenshot does).
 * A frame without the denoiser is recorded too (frame.json only, with the reason) and the capture goes on.
 *
 * Copies are read back two frames later without waiting (a stall only when more than kMaxInFlight frames are pending or the writer's
 * queue holds more than kMaxQueuedBytes), files are written by worker threads. Nothing runs while no capture is in progress (Wants() is
 * one load; the final-image tap of Util::Screenshot is installed only during a session).
 *
 * Files: <SKSE log folder>\CommunityShaders\Capture\pl-<YYYYMMDD-HHMMSS>\capture.json, frameNNN\frame.json + *.bin + final.png.
 * Render thread only, except NoteTag (any thread, locked) and the workers.
 */
namespace RayTracingPointCapture
{
	inline constexpr std::uint32_t kSrvSlots = 10;
	inline constexpr std::uint32_t kUavSlots = 8;
	inline constexpr const char* kSrvNames[kSrvSlots] = { "PLVis", "PLIdx", "DepthMask", "HistVis", "HistIdx", "HistDist", "PrevMotion", "PLWide",
		"HistWide", "HistLen" };
	inline constexpr const char* kUavNames[kUavSlots] = { "OutVis", "OutIdx", "OutDist", "DebugColor", "OutWide", "OutLen", "OutRaw", "OutRawWide" };

	/// One denoiser dispatch as the caller binds it.
	struct Dispatch
	{
		const char* shaderFile = "";  // the main pass: "PointDenoiseV2FastCS.hlsl" (Penumbra v2 chain) / "PointDenoiseV2CS.hlsl" (S3.2)
		std::string defines;          // the variant's macros, comma separated ("" = plain), as RayTracing::GetShaderDefined gets them
		std::uint32_t width = 0, height = 0;  // the dispatch's Size.xy
		const void* cb0 = nullptr;
		std::uint32_t cb0Bytes = 0;
		const void* cb1 = nullptr;
		std::uint32_t cb1Bytes = 0;
		ID3D11ShaderResourceView* const* srvs = nullptr;  // t0 ..
		std::uint32_t srvCount = 0;
		ID3D11UnorderedAccessView* const* uavs = nullptr;  // u0 ..
		std::uint32_t uavCount = 0;
		json meta;  // mode, flags, camera, light table, ...
		// (50i) Other pipelines (the sun's NRD SIGMA capture): their own slot names (null = the point denoiser's above, counts capped at
		// kSrvSlots / kUavSlots) and the UAV slot left out (-1 = none; the point denoiser's u3 DebugColor).
		const char* const* srvNames = nullptr;
		const char* const* uavNames = nullptr;
		int skipUav = 3;
		// (50p) The constant buffers' file names (cb0_<name>.bin / cb1_<name>.bin; static strings): the RTAO capture's are its own.
		const char* cb0Name = "RayTracingCB";
		const char* cb1Name = "PointDenoiseCB";
	};

	class Capture
	{
	public:
		enum class State
		{
			Idle,
			Armed,      // waiting for the CS menu to close and the start delay
			Capturing,  // copying every denoised frame
			Writing,    // the last frame is captured: read-backs and files still going
			Done,
			Failed
		};

		/// (50i) a_prefix: the folder prefix ("pl", "sun"); a_label: the log name ("Point-light", "Sun SIGMA"); a_what: the denoiser named in the
		/// automatic stop reasons.
		explicit Capture(const char* a_prefix = "pl", const char* a_label = "Point-light", const char* a_what = "the point-light denoiser") :
			prefix_(a_prefix), label_(a_label), idleReason_(std::string(a_what) + " did not run for 900 frames"),
			tooManyReason_(std::string("too many frames without ") + a_what) {}
		~Capture();

		/// Arms a capture of a_frames denoised frames, starting a_delaySeconds after the CS menu is closed. a_bytesPerFrame: the estimate
		/// (the disk must have twice the total free). a_header: written to capture.json. Returns false (o_error) when it cannot start.
		/// (50k) a_durationSeconds > 0: capture until the captured records' engine frame times add up to it (a_frames is then the cap).
		bool Start(std::uint32_t a_frames, float a_delaySeconds, std::uint64_t a_bytesPerFrame, json a_header, std::string& o_error, float a_durationSeconds = 0.0f);
		/// (50k) The frames a capture is expected to take: a_frames, or with a duration the frames that many seconds hold at the current frame
		/// time (at most a_frames).
		static constexpr std::uint32_t kMaxFrames = 300;  // (50k) the cap of a capture (was 64)
		static std::uint32_t ExpectedFrames(std::uint32_t a_frames, float a_durationSeconds)
		{
			const std::uint32_t cap = std::clamp(a_frames, 1u, kMaxFrames);
			if (a_durationSeconds <= 0.0f)
				return cap;
			const float frameSeconds = std::max(RE::GetSecondsSinceLastFrame(), 1.0f / 500.0f);
			return std::clamp(static_cast<std::uint32_t>(std::ceil(a_durationSeconds / frameSeconds)), 1u, cap);
		}
		/// (50p) Only every a_every-th record keeps the presented image (1 = every record; the RTAO capture: 16, the PNG is ~12 MB at 4K).
		void SetImageEvery(std::uint32_t a_every) { imageEvery_ = std::max(a_every, 1u); }
		/// Stops a session (the frames already copied are still written).
		void Stop(const char* a_reason);

		/// While true, the denoiser calls BeforeDispatch / AfterDispatch.
		[[nodiscard]] bool Wants() const { return state_ == State::Capturing; }
		/// Armed or capturing: the trace / tag hooks record.
		[[nodiscard]] bool InSession() const { return state_ == State::Armed || state_ == State::Capturing; }
		[[nodiscard]] State GetState() const { return state_; }
		[[nodiscard]] bool Busy() const { return state_ == State::Armed || state_ == State::Capturing || state_ == State::Writing; }

		/// Once per frame (RayTracing::ReportFrame and the final-image tap; the second call of a frame does nothing).
		void Tick(std::uint32_t a_frame);
		/// Before the dispatch: the inputs. After it: the outputs (the same Dispatch's UAVs).
		void BeforeDispatch(std::uint32_t a_frame, const Dispatch& a_dispatch);
		void AfterDispatch();
		/// The end of RayTracing's frame (ReportFrame): a frame without a dispatch is recorded as skipped (a_meta says why).
		void FrameEnd(std::uint32_t a_frame, json a_meta);
		/// Util::Screenshot's tap: the presented image of the frame just ended.
		void FinalImage(ID3D11Texture2D* a_image, bool a_pq);
		/// The point-light trace submitted this frame (its constants and the uploaded source buffer bytes).
		void NoteTrace(std::uint32_t a_frame, const void* a_constants, std::uint32_t a_constantBytes, const void* a_sources, std::uint32_t a_sourceBytes,
			json a_info);
		/// Adds a_value under a_key to the record of a_frame (still in flight; nothing otherwise).
		void Annotate(std::uint32_t a_frame, const char* a_key, json a_value);
		/// (50i) Data read back elsewhere for a_frame (still in flight), written as a texture of the record (file <a_register>_<a_name>.bin).
		void AttachData(std::uint32_t a_frame, const char* a_name, const char* a_register, DXGI_FORMAT a_format, std::uint32_t a_width, std::uint32_t a_height,
			std::vector<std::uint8_t> a_data);
		/// (50n) One more texture of this frame's record (between BeforeDispatch and FrameEnd of a denoised frame; nothing otherwise), copied now
		/// like the dispatch's views and written as <a_register>_<a_name>.bin (a_name / a_register: static strings). The remainder ray's raw
		/// samples, its denoiser's history input and output.
		void CopyExtra(ID3D11View* a_view, bool a_uav, const char* a_name, const char* a_register);
		/// A light tag handed to Lighting (any thread).
		void NoteTag(std::uint32_t a_frame, json a_entry);

		/// "Capturing 3 / 24", "Writing: 10 of 24 frames written", "Done: <folder>", ...
		[[nodiscard]] std::string StatusLine() const;
		[[nodiscard]] std::filesystem::path FolderPath() const;

	private:
		struct Texture
		{
			std::string name;
			int slot = -1;
			std::string reg;  // (50i) "" = t<slot> / u<slot>; else this register name (AttachData)
			bool uav = false;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;      // the resource's
			DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;  // the shader's view
			std::uint32_t width = 0, height = 0;           // copied (cropped to Size.xy)
			std::uint32_t fullWidth = 0, fullHeight = 0;   // the resource's
			std::uint32_t texelBytes = 0;
			winrt::com_ptr<ID3D11Texture2D> staging;
			std::vector<std::uint8_t> data;  // tightly packed rows once read back
			bool read = false;
		};
		struct Record
		{
			std::uint32_t index = 0;  // order in the capture (folder frameNNN)
			std::uint32_t frame = 0;  // State::frameCount
			std::uint32_t tick = 0;   // the copies' tick
			bool denoised = false;
			bool outputsCopied = false;
			bool frameEnded = false;
			bool imagePending = true;  // waiting for the presented image
			std::uint32_t imageWaitTicks = 0;
			std::uint32_t imageTick = 0;  // the image's copy tick
			double ms = 0.0;           // since the capture started (QPC)
			json meta;
			std::vector<Texture> textures;
			Texture image;  // the presented frame (slot -1)
			bool imagePq = false;
			float paperWhite = 203.0f, peak = 1000.0f;
			std::vector<std::uint8_t> cb0, cb1, traceConstants, traceSources;
			const char* cb0Name = "RayTracingCB";  // (50p)
			const char* cb1Name = "PointDenoiseCB";
			json traceInfo;
			json tags = json::array();
			std::vector<ID3D11UnorderedAccessView*> uavs;  // AfterDispatch's (valid within the frame only)
			std::vector<const char*> uavNames;  // (50i) their names (static strings)
		};

		winrt::com_ptr<ID3D11Texture2D> AcquireStaging(const D3D11_TEXTURE2D_DESC& a_desc);
		void ReleaseStaging(winrt::com_ptr<ID3D11Texture2D>&& a_texture);
		bool CopyView(ID3D11View* a_view, const char* a_name, int a_slot, bool a_uav, std::uint32_t a_width, std::uint32_t a_height, Texture& o_texture);
		bool ReadBack(Texture& a_texture, bool a_wait);
		void Poll(bool a_flush);
		void Retire(std::unique_ptr<Record> a_record);
		void Worker();
		void WriteRecord(Record& a_record);
		void StopWorkers();
		void Finish(bool a_failed, std::string a_reason);
		void UninstallTap();

		std::string prefix_, label_, idleReason_, tooManyReason_;  // (50i)
		std::uint32_t imageEvery_ = 1;  // (50p)
		std::atomic<State> state_{ State::Idle };
		std::uint32_t target_ = 24;
		double durationMs_ = 0.0, capturedMs_ = 0.0;  // (50k) Capture Duration: the game time to cover (0 = by frame count) and covered so far
		[[nodiscard]] bool Enough() const { return denoisedCount_ >= target_ || (durationMs_ > 0.0 && capturedMs_ >= durationMs_); }
		float delaySeconds_ = 1.0f;
		std::int64_t armedQpc_ = 0, closedQpc_ = 0, startQpc_ = 0;
		std::uint32_t lastTickFrame_ = UINT32_MAX;
		std::uint32_t tick_ = 0;
		std::uint32_t denoisedCount_ = 0, recordCount_ = 0, idleTicks_ = 0;
		std::filesystem::path folder_;
		std::deque<std::unique_ptr<Record>> inFlight_;
		Record* current_ = nullptr;  // this frame's (BeforeDispatch .. FrameEnd)
		std::uint32_t currentWidth_ = 0, currentHeight_ = 0;  // its Size.xy (AfterDispatch's crop)
		std::vector<winrt::com_ptr<ID3D11Texture2D>> pool_;
		// The last submitted trace (copied when the next dispatch is recorded).
		std::uint32_t traceFrame_ = 0;
		std::vector<std::uint8_t> traceConstants_, traceSources_;
		json traceInfo_;
		// Light tags per frame (NoteTag; any thread).
		std::mutex tagMutex_;
		std::map<std::uint32_t, json> tags_;
		// Writer.
		mutable std::mutex queueMutex_;
		std::condition_variable queueCv_, spaceCv_;
		std::deque<std::unique_ptr<Record>> queue_;
		std::uint64_t queuedBytes_ = 0;
		std::uint32_t writersBusy_ = 0;
		bool stopWorkers_ = false;
		std::vector<std::thread> workers_;
		std::atomic<std::uint32_t> written_{ 0 }, writeFailures_{ 0 };
		std::uint32_t queuedRecords_ = 0;
		std::string lastError_;
		std::string doneLine_;
	};
}
