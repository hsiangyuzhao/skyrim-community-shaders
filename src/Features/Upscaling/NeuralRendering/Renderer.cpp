// Ported from https://github.com/YtzyFvra/skyrim-community-shaders (branch feature/dlssnr-vr),
// an experimental DLSS Neural Rendering integration on the Open Shaders dev branch. Both that
// tree and this one are forks of Community Shaders. See NOTICE.md in this directory for the
// list of changes made during the port.
#include "Renderer.h"

#include "D3D12Interop.h"
#include "Utils/D3D.h"
#include "Utils/GpuTimers.h"
#include "Utils/HistoryRegistry.h"  // (stage C)
#include "Utils/ViewHistory.h"  // (stage C)

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <utility>
#include <vector>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

namespace NeuralRendering
{
	namespace
	{
		// (port) Open Shaders' Util::LazyShader has no counterpart in this tree. Same contract --
		// compile on first use, hold the result, drop it on Reset -- expressed through
		// Util::CompileShader, which is how every other feature here builds its compute shaders.
		// The failure latch matters because Get() is called every frame the pass runs: without it
		// a missing or broken shader file would attempt a fresh D3DCompileFromFile per frame.
		class LazyComputeShader
		{
		public:
			ID3D11ComputeShader* Get(const wchar_t* path,
				const std::vector<std::pair<const char*, const char*>>& defines,
				const char* profile, const char* entry, const char*)
			{
				if (!shader_ && !failed_) {
					auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path, defines, profile, entry));
					if (raw)
						shader_.Attach(raw);
					else
						failed_ = true;
				}
				return shader_.Get();
			}

			void Reset()
			{
				shader_.Reset();
				failed_ = false;
			}

		private:
			Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader_;
			bool failed_ = false;
		};

		/// (batch 42a) One GPU timer row for a stretch of the pass; closes on any early return too
		/// (an interval left open would keep every other bucket from opening one).
		class GpuBucketScope
		{
		public:
			explicit GpuBucketScope(Util::GpuBucket bucket) : bucket_(bucket) { Util::GpuPassTimers::GetSingleton()->Begin(bucket_); }
			~GpuBucketScope() { Close(); }
			GpuBucketScope(const GpuBucketScope&) = delete;
			GpuBucketScope& operator=(const GpuBucketScope&) = delete;
			void Close()
			{
				if (open_) {
					Util::GpuPassTimers::GetSingleton()->End(bucket_);
					open_ = false;
				}
			}

		private:
			Util::GpuBucket bucket_;
			bool open_ = true;
		};
	}

	namespace
	{
		bool GetTextureDesc(ID3D11Resource* resource, D3D11_TEXTURE2D_DESC& desc)
		{
			Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
			if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture))))
				return false;
			texture->GetDesc(&desc);
			return true;
		}

		bool Matches(const SharedTexture& texture, const D3D11_TEXTURE2D_DESC& desc)
		{
			return texture.resource11 && texture.desc.Width == desc.Width && texture.desc.Height == desc.Height &&
			       texture.desc.Format == desc.Format && texture.desc.ArraySize == desc.ArraySize &&
			       texture.desc.MipLevels == desc.MipLevels && texture.desc.SampleDesc.Count == desc.SampleDesc.Count;
		}

		D3D11_TEXTURE2D_DESC MakeSharedDesc(const D3D11_TEXTURE2D_DESC& source, std::uint32_t width,
			std::uint32_t height, UINT bindFlags)
		{
			auto desc = source;
			desc.Width = width;
			desc.Height = height;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.SampleDesc.Count = 1;
			desc.SampleDesc.Quality = 0;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = bindFlags;
			desc.CPUAccessFlags = 0;
			desc.MiscFlags = 0;
			return desc;
		}
	}

	class Renderer::State
	{
	public:
		struct EyeResources
		{
			SharedTexture color;
			SharedTexture depth;
			SharedTexture motionVectors;
			SharedTexture output;
		};

		bool Apply(ID3D11Device* device, ID3D11DeviceContext* context, std::uint32_t eyeIndex,
			ID3D11Resource* color, ID3D11Resource* depth, ID3D11ShaderResourceView* depthSRV,
			ID3D11Resource* motionVectors,
			std::uint32_t guideWidth, std::uint32_t guideHeight,
			std::uint32_t colorWidth, std::uint32_t colorHeight,
			float motionVectorScaleX, float motionVectorScaleY, const Tuning& tuning)
		{
			if (failureLatched || !device || !context || eyeIndex >= eyes.size() || !color || !depth || !depthSRV || !motionVectors)
				return false;
			Util::CpuPassScope evaluateScope("NeuralRendering::Evaluate");

			if (!interop.IsInitialized() && !InitializeInterop(device, context))
				return false;
			if (Runtime::Instance().Status() != RuntimeStatus::Initialized && !InitializeRuntime())
				return false;
			if (!EnsureResources(eyeIndex, color, depth, motionVectors, guideWidth, guideHeight, colorWidth, colorHeight))
				return LatchFailure("shared resource creation", interop.LastError());

			auto& eye = eyes[eyeIndex];
			context->CopyResource(eye.color.resource11.Get(), color);
			if (!CopyDepthGuide(context, depthSRV, eye.depth.uav11.Get(), guideWidth, guideHeight))
				return LatchFailure("depth guide conversion", E_FAIL);
			context->CopyResource(eye.motionVectors.resource11.Get(), motionVectors);

			ID3D12GraphicsCommandList* commandList = nullptr;
			if (!interop.BeginD3D12(&commandList))
				return LatchFailure("BeginD3D12", interop.LastError());
			D3D12_RESOURCE_BARRIER barriers[4]{};
			ID3D12Resource* resources[4]{
				eye.color.resource12.Get(), eye.depth.resource12.Get(),
				eye.motionVectors.resource12.Get(), eye.output.resource12.Get()
			};
			for (std::size_t index = 0; index < std::size(barriers); ++index) {
				barriers[index].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				barriers[index].Transition.pResource = resources[index];
				barriers[index].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				barriers[index].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
				barriers[index].Transition.StateAfter = index == 3 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
				                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			}
			commandList->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
			const bool succeeded = Runtime::Instance().Execute(commandList, eyeIndex,
				eye.color.resource12.Get(), eye.depth.resource12.Get(), eye.motionVectors.resource12.Get(),
				eye.output.resource12.Get(), guideWidth, guideHeight, colorWidth, colorHeight,
				motionVectorScaleX, motionVectorScaleY, tuning, resetPending[eyeIndex]);
			Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kNeuralNetwork, resetPending[eyeIndex]);  // (stage C) legacy route
			for (auto& barrier : barriers)
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			commandList->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
			if (!interop.EndD3D12())
				return LatchFailure("EndD3D12", interop.LastError());
			if (!succeeded)
				return LatchFailure("Feature 18", static_cast<HRESULT>(Runtime::Instance().NgxResult()));

			context->CopyResource(color, eye.output.resource11.Get());
			resetPending[eyeIndex] = false;
			return true;
		}

		bool ApplyStereo(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Resource* color,
			const std::array<StereoEyeInput, 2>& inputs,
			std::uint32_t guideWidth, std::uint32_t guideHeight,
			std::uint32_t colorWidth, std::uint32_t colorHeight, const Tuning& tuning)
		{
			if (failureLatched || !device || !context || !color)
				return false;
			Util::CpuPassScope evaluateScope("NeuralRendering::EvaluateStereo");

			if (!interop.IsInitialized() && !InitializeInterop(device, context))
				return false;
			if (Runtime::Instance().Status() != RuntimeStatus::Initialized && !InitializeRuntime())
				return false;

			D3D11_TEXTURE2D_DESC colorDesc{};
			if (!GetTextureDesc(color, colorDesc))
				return false;
			for (std::uint32_t eyeIndex = 0; eyeIndex < inputs.size(); ++eyeIndex) {
				const auto& input = inputs[eyeIndex];
				if (!input.depth || !input.depthSRV || !input.motionVectors)
					return false;
				if (!EnsureResources(eyeIndex, color, input.depth, input.motionVectors,
						guideWidth, guideHeight, colorWidth, colorHeight))
					return LatchFailure("shared resource creation", interop.LastError());

				D3D11_BOX sourceBox{
					input.sourceX, input.sourceY, 0,
					input.sourceX + colorWidth, input.sourceY + colorHeight, 1
				};
				auto& eye = eyes[eyeIndex];
				context->CopySubresourceRegion(eye.color.resource11.Get(), 0, 0, 0, 0, color, 0, &sourceBox);
				if (!CopyDepthGuide(context, input.depthSRV, eye.depth.uav11.Get(), guideWidth, guideHeight))
					return LatchFailure("depth guide conversion", E_FAIL);
				context->CopyResource(eye.motionVectors.resource11.Get(), input.motionVectors);
			}

			ID3D12GraphicsCommandList* commandList = nullptr;
			if (!interop.BeginD3D12(&commandList))
				return LatchFailure("BeginD3D12 stereo", interop.LastError());

			bool succeeded = true;
			for (std::uint32_t eyeIndex = 0; eyeIndex < inputs.size(); ++eyeIndex) {
				auto& eye = eyes[eyeIndex];
				D3D12_RESOURCE_BARRIER barriers[4]{};
				ID3D12Resource* resources[4]{
					eye.color.resource12.Get(), eye.depth.resource12.Get(),
					eye.motionVectors.resource12.Get(), eye.output.resource12.Get()
				};
				for (std::size_t index = 0; index < std::size(barriers); ++index) {
					barriers[index].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
					barriers[index].Transition.pResource = resources[index];
					barriers[index].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
					barriers[index].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
					barriers[index].Transition.StateAfter = index == 3 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
					                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				}
				commandList->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
				const auto& input = inputs[eyeIndex];
				const bool eyeSucceeded = Runtime::Instance().Execute(commandList, eyeIndex,
					eye.color.resource12.Get(), eye.depth.resource12.Get(), eye.motionVectors.resource12.Get(),
					eye.output.resource12.Get(), guideWidth, guideHeight, colorWidth, colorHeight,
					input.motionVectorScaleX, input.motionVectorScaleY, tuning, resetPending[eyeIndex]);
				for (auto& barrier : barriers)
					std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
				commandList->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
				if (!eyeSucceeded) {
					succeeded = false;
					break;
				}
			}

			if (!interop.EndD3D12())
				return LatchFailure("EndD3D12 stereo", interop.LastError());
			if (!succeeded)
				return LatchFailure("Feature 18 stereo", static_cast<HRESULT>(Runtime::Instance().NgxResult()));

			D3D11_BOX outputBox{ 0, 0, 0, colorWidth, colorHeight, 1 };
			for (std::uint32_t eyeIndex = 0; eyeIndex < inputs.size(); ++eyeIndex) {
				const auto& input = inputs[eyeIndex];
				context->CopySubresourceRegion(color, 0, input.sourceX, input.sourceY, 0,
					eyes[eyeIndex].output.resource11.Get(), 0, &outputBox);
				resetPending[eyeIndex] = false;
			}
			return true;
		}

		void Reset(bool unloadRuntime = true)
		{
			interop.WaitForIdle();
			Runtime::Instance().Shutdown(unloadRuntime);
			// (batch 38a) Textures before the device, so what is left holding the device is not ours.
			eyes = {};
			workingSet = {};
			const bool hadDevice = interop.IsInitialized();
			interop.Shutdown();
			// (49h) D3D11 destroys released objects lazily (at its next flush): the shared textures made on the D3D11 side would
			// otherwise still hold their video memory when the "released" figure is taken (and until the game flushes).
			if (auto* context = globals::d3d::context)
				context->Flush();
			// (49h) D3D12CreateDevice hands out one device per adapter: Ray Tracing, frame generation and this pass share it, so the
			// references left are theirs (not a leak of ours); the 49g wording read as one.
			if (hadDevice)
				logger::info("[DLSSNR] D3D12 teardown: our objects released; the adapter's shared D3D12 device keeps {} reference(s) of other users "
							 "(Ray Tracing, frame generation: expected, not ours)",
					interop.LastShutdownOtherReferences());
			resetPending = { true, true };
			failureLatched = false;
			copyDepthGuideCS.Reset();
			prepareGuidesCS.Reset();
			prepareColorCS.Reset();
			finalizeCS.Reset();
			toneStatsCS.Reset();
			ratioCS.Reset();
			finalizeOneCS.Reset();  // (stage C)
			toneStatsOneCS.Reset();
			ratioOneCS.Reset();
			stabilizeCS.Reset();  // (49h)
			stabilizeOneCS.Reset();  // (stage C)
			toneCurveCS.Reset();
			linearClamp.Reset();
			lastRoute = "";
		}

		void ResetHistory()
		{
			interop.WaitForIdle();
			Runtime::Instance().ResetFeatures();
			resetPending = { true, true };
		}

		void RequestHistoryReset() { resetPending = { true, true }; }  // (stage C)

		// ---- (batch 38a) ------------------------------------------------------------------

		bool Run(ID3D11Device* device, ID3D11DeviceContext* context, const Renderer::PassInput& in)
		{
			const bool before = in.placement == Renderer::Placement::BeforeUpscaling;
			if (failureLatched || !device || !context || !in.sceneColor || !in.depthSRV || !in.motionSRV ||
				in.width == 0 || in.height == 0 || in.motionSourceWidth == 0 || in.motionSourceHeight == 0 ||
				in.workWidth == 0 || in.workHeight == 0 || in.workWidth > in.width || in.workHeight > in.height ||
				in.paddedWidth < in.workWidth || in.paddedHeight < in.workHeight ||
				(before && !in.sceneColorSRV))
				return false;
			Util::CpuPassScope evaluateScope("NeuralRendering::Evaluate");

			if (!interop.IsInitialized() && !InitializeInterop(device, context))
				return false;
			if (Runtime::Instance().Status() != RuntimeStatus::Initialized && !InitializeRuntime())
				return false;

			D3D11_TEXTURE2D_DESC sceneDesc{}, motionDesc{};
			Microsoft::WRL::ComPtr<ID3D11Resource> motionResource;
			in.motionSRV->GetResource(&motionResource);
			if (!GetTextureDesc(in.sceneColor, sceneDesc) || !GetTextureDesc(motionResource.Get(), motionDesc))
				return LatchFailure("texture description", E_INVALIDARG);
			if (in.width > sceneDesc.Width || in.height > sceneDesc.Height)
				return LatchFailure("extent larger than the scene", E_INVALIDARG);

			// (batch 38c) After upscaling, at the frame's own size, unpadded and without tone
			// preservation, the colour goes in and out by plain copies exactly as in 37c / 38a.
			// Everything else goes through PrepareColorCS and FinalizeCS.
			const bool direct = !before && in.workWidth == in.width && in.workHeight == in.height &&
			                    in.paddedWidth == in.width && in.paddedHeight == in.height && in.toneStrength <= 0.0f;
			if (!EnsureWorkingSet(in, sceneDesc, motionDesc.Format, direct))
				return LatchFailure("shared resource creation", interop.LastError());

			// A feature that has to be replaced -- one 38a made with a model-resolution ratio, or (batch
			// 38c) one whose tuning, read only at creation, is no longer what the menu says -- is
			// released here, once the queue has drained, rather than by Runtime::Execute from inside a
			// command list while earlier frames may still be using it on the GPU.
			auto& runtime = Runtime::Instance();
			const float liveScale = runtime.FeatureScalingRatio(0);
			const bool tuningStale = !runtime.FeatureTuningMatches(0, in.tuning, in.tuningAtCreate);
			if ((liveScale > 0.0f && liveScale != 1.0f) || tuningStale) {
				if (!interop.WaitForIdle())
					return LatchFailure("WaitForIdle before rebuilding the feature", interop.LastError());
				runtime.ResetFeature(0);
				resetPending[0] = true;
				if (tuningStale)
					logger::info("[DLSSNR] tuning changed (intensity {:.2f}, local tone {:.2f}, local structure {:.2f}, skin {:.2f}, style {}): rebuilding the feature",
						in.tuning.intensity, in.tuning.localToneStrength, in.tuning.localStructureStrength,
						in.tuning.skinStructureStrength, in.tuning.style);
			}

			auto& ws = workingSet;
			// (batch 42a) Three disjoint timer rows: prepare, model (the D3D11 queue waiting on the
			// network's D3D12 submission), finalize.
			GpuBucketScope prepareTimer(Util::GpuBucket::NeuralRendering);
			if (!PrepareGuides(context, in))
				return LatchFailure("guide preparation", E_FAIL);

			const D3D11_BOX box{ 0, 0, 0, in.width, in.height, 1 };
			ID3D11ShaderResourceView* originalSRV = before ? in.sceneColorSRV : ws.sceneCopySRV.Get();
			if (direct) {
				context->CopySubresourceRegion(ws.color.resource11.Get(), 0, 0, 0, 0, in.sceneColor, 0, &box);
			} else {
				if (!before)
					context->CopySubresourceRegion(ws.sceneCopy.Get(), 0, 0, 0, 0, in.sceneColor, 0, &box);
				if (in.encode == Renderer::Encode::Curve && !BuildToneCurve(context, in.toneCurve))
					return LatchFailure("tone curve", E_FAIL);
				const std::uint32_t sourceWidth = before ? sceneDesc.Width : in.width;
				const std::uint32_t sourceHeight = before ? sceneDesc.Height : in.height;
				if (!PrepareColor(context, in, originalSRV, sourceWidth, sourceHeight))
					return LatchFailure("colour preparation", E_FAIL);
			}

			prepareTimer.Close();
			GpuBucketScope modelTimer(Util::GpuBucket::NeuralRenderingModel);

			ID3D12GraphicsCommandList* commandList = nullptr;
			if (!interop.BeginD3D12(&commandList, D3D12Interop::kCommandContextCount))
				return LatchFailure("BeginD3D12", interop.LastError());
			// (batch 42a) The control mask, when Protect Sky is on, is a fifth input.
			ID3D12Resource* controlMask = in.protectSky ? ws.controlMask.resource12.Get() : nullptr;
			D3D12_RESOURCE_BARRIER barriers[5]{};
			ID3D12Resource* resources[5]{
				ws.color.resource12.Get(), ws.depth.resource12.Get(),
				ws.motionVectors.resource12.Get(), ws.output.resource12.Get(), controlMask
			};
			const UINT barrierCount = controlMask ? 5u : 4u;
			for (std::size_t index = 0; index < barrierCount; ++index) {
				barriers[index].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				barriers[index].Transition.pResource = resources[index];
				barriers[index].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				barriers[index].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
				barriers[index].Transition.StateAfter = index == 3 ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
				                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			}
			commandList->ResourceBarrier(barrierCount, barriers);
			// Colour and guides share the network extent, padding included, so the network reads no
			// margin it was not given. The vectors are in normalised screen units and the model wants
			// pixels of the content it is looking at: the content extent, not the padded one.
			// (batch 42a, checked) Below 100% this is the shrunken extent: the shared textures are made
			// at paddedWidth x paddedHeight (EnsureWorkingSet) and the same numbers reach CreateFeature as
			// Width/Height and every subrect, so the network itself runs smaller (logged at creation).
			const bool succeeded = runtime.Execute(commandList, 0,
				ws.color.resource12.Get(), ws.depth.resource12.Get(), ws.motionVectors.resource12.Get(),
				ws.output.resource12.Get(), in.paddedWidth, in.paddedHeight, in.paddedWidth, in.paddedHeight,
				static_cast<float>(in.workWidth), static_cast<float>(in.workHeight), in.tuning,
				in.reset || resetPending[0], 1.0f, in.tuningAtCreate, controlMask, in.maskSkyValue);
			Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kNeuralNetwork, in.reset || resetPending[0]);  // (stage C)
			for (UINT index = 0; index < barrierCount; ++index)
				std::swap(barriers[index].Transition.StateBefore, barriers[index].Transition.StateAfter);
			commandList->ResourceBarrier(barrierCount, barriers);
			if (!interop.EndD3D12())
				return LatchFailure("EndD3D12", interop.LastError());
			if (!succeeded)
				return LatchFailure("Feature 18", static_cast<HRESULT>(runtime.NgxResult()));
			modelTimer.Close();
			GpuBucketScope finalizeTimer(Util::GpuBucket::NeuralRenderingFinalize);

			// EndD3D12 queued a GPU-side wait on the D3D11 timeline, so everything below -- and
			// everything the frame does after it: DLSS super resolution, the HUD-less copy frame
			// generation reads, the backbuffer -- sees the finished network output.
			if (direct) {
				context->CopySubresourceRegion(in.sceneColor, 0, 0, 0, 0, ws.output.resource11.Get(), 0, &box);
				lastRoute = "direct copy";
			} else {
				// (batch 42a) Log-ratio split below 100%: the per-model-texel ratio first.
				if (UsesRatio(in) && !Finalize(context, in, originalSRV, FinalizePass::Ratio))
					return LatchFailure("log-ratio edit", E_FAIL);
				if (in.toneStrength > 0.0f && !Finalize(context, in, originalSRV, FinalizePass::Stats))
					return LatchFailure("tone statistics", E_FAIL);
				if (!Finalize(context, in, originalSRV, FinalizePass::Frame))
					return LatchFailure("finalize", E_FAIL);
				// (49h) Stabilise Neural Rendering: the result blended with last frame's edit; a failure only turns it off (logged once).
				ID3D11Resource* finished = ws.finalScratch.Get();
				if (in.stabilize && Stabilize(context, in, originalSRV))
					finished = ws.stableResult.Get();
				else
					ws.stableHistoryValid = false;
				context->CopySubresourceRegion(in.sceneColor, 0, 0, 0, 0, finished, 0, &box);
				lastRoute = "prepare + finalize";
			}
			resetPending[0] = false;
			return true;
		}

		void ReleaseWorkingSet()
		{
			interop.WaitForIdle();
			Runtime::Instance().ResetFeature(0);
			workingSet = {};
			// The 37c path's textures too: whichever path runs next rebuilds what it needs.
			eyes = {};
			resetPending = { true, true };
		}

		[[nodiscard]] bool IsInitialized() const { return interop.IsInitialized(); }
		[[nodiscard]] float ModelGpuMs() const { return interop.SmoothedGpuMs(); }
		[[nodiscard]] float LastModelGpuMs() const { return interop.LastGpuMs(); }
		[[nodiscard]] std::uint32_t MaxInFlight() const { return interop.MaxInFlight(); }
		[[nodiscard]] std::uint32_t BackpressureWaits() const { return interop.BackpressureWaits(); }
		[[nodiscard]] const char* LastRoute() const { return lastRoute; }

		[[nodiscard]] bool IsFailureLatched() const { return failureLatched; }

	private:
		// (batch 38c) Grid the tone statistics are averaged over: 18 cells high, as many wide as keeps
		// them square.
		static constexpr std::uint32_t kToneGridHeight = 18;
		static constexpr std::uint32_t kToneCurveEntries = 257;  // Common.hlsli: kCurveSize + 1

		// (batch 38a) Everything the Batch 38 pass owns. Kept apart from `eyes`, which stays the 37c
		// path's, so the master switch can flip between the two without either one reusing a
		// texture the other sized.
		struct WorkingSet
		{
			// Shared with the network, at the network extent (padded).
			SharedTexture color;
			SharedTexture depth;
			SharedTexture motionVectors;
			SharedTexture output;
			// (batch 42a) DLSSNR.ControlMask (Protect Sky), network extent, R8; only while it is on.
			SharedTexture controlMask;
			// (batch 38c) Frame extent, scene format: FinalizeCS writes here, then it is copied into the
			// scene (38a's decode scratch).
			Microsoft::WRL::ComPtr<ID3D11Texture2D> finalScratch;
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> finalScratchUAV;
			// (49h) Stabilise Neural Rendering: finalScratch readable, the stabilised result (scene format) and the edit history
			// (RGBA16F: log2 ratio rgb, linear depth a; ping-pong), made on first use.
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> finalScratchSRV;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> stableResult;
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> stableResultUAV;
			std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 2> stableHistory;
			std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 2> stableHistorySRV;
			std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, 2> stableHistoryUAV;
			std::uint32_t stableHistoryIndex = 0;
			bool stableHistoryValid = false;
			bool stableFailed = false;
			// (batch 38c) After upscaling, shader route: the frame as it was, readable (the bound target
			// may not be).
			Microsoft::WRL::ComPtr<ID3D11Texture2D> sceneCopy;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sceneCopySRV;
			// (batch 38c) The tone curve (ToneCurveCS.hlsl) and the tone statistics grid.
			Microsoft::WRL::ComPtr<ID3D11Buffer> curve;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> curveSRV;
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> curveUAV;
			std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, 2> stats;
			std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 2> statsSRV;
			std::array<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>, 2> statsUAV;
			// (batch 42a) Log-ratio split: the edit per model texel (FinalizeCS.hlsl, RATIO).
			Microsoft::WRL::ComPtr<ID3D11Texture2D> ratio;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> ratioSRV;
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> ratioUAV;
			std::uint32_t ratioWidth = 0;
			std::uint32_t ratioHeight = 0;
			std::uint32_t gridWidth = 0;
			std::uint32_t gridHeight = 0;

			Renderer::Placement placement = Renderer::Placement::AfterUpscaling;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t workWidth = 0;
			std::uint32_t workHeight = 0;
			std::uint32_t paddedWidth = 0;
			std::uint32_t paddedHeight = 0;
			bool direct = false;
			bool protectSky = false;  // (batch 42a)
			DXGI_FORMAT sceneFormat = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT motionFormat = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT networkFormat = DXGI_FORMAT_UNKNOWN;
		};

		// Layouts match the cbuffers in PrepareGuidesCS.hlsl, PrepareColorCS.hlsl, ToneCurveCS.hlsl
		// and FinalizeCS.hlsl.
		struct PrepareGuidesConstants
		{
			float motionSourceScale[2];
			float motionOffset[2];
			std::uint32_t extent[2];
			std::uint32_t motionSourceMax[2];
			float depthSourceScale[2];
			std::uint32_t contentExtent[2];
			std::uint32_t depthSourceMax[2];
			std::uint32_t maskMode;  // (batch 42a) 0 none, 1 sky = 1, 2 sky = 0
			std::uint32_t pad;
		};

		struct PrepareColorConstants
		{
			std::uint32_t destinationExtent[2];
			std::uint32_t contentExtent[2];
			std::uint32_t sourceExtent[2];
			float sourceTexelSize[2];
			std::uint32_t encodeMode;
			std::uint32_t resample;
			std::uint32_t pad[2];
		};

		struct ToneCurveConstants
		{
			float tint[4];
			float inputGamma;
			float outputGamma;
			float cinematicBrightness;
			float cinematicContrast;
			float exposureCompensation;
			float adaptationMin;
			float adaptationMax;
			float fixedExposure;
			std::uint32_t useGrading;
			std::uint32_t useAutoExposure;
			std::uint32_t gammaCorrect;
			std::uint32_t lutBT2020;  // (44a)
		};

		struct FinalizeConstants
		{
			std::uint32_t fullExtent[2];
			std::uint32_t workExtent[2];
			std::uint32_t encodeMode;
			std::uint32_t scaled;
			std::uint32_t toneEnabled;
			std::uint32_t displayEncoded;
			float toneStrength;
			float depthSigma;
			float cameraNear;
			float cameraFar;
			std::uint32_t grid[2];
			float gridTexel[2];
			// (batch 42a)
			std::uint32_t residualMode;
			float detailSigma;
			float guideSigma;
			float ratioClamp;
		};

		static_assert(sizeof(PrepareGuidesConstants) % 16 == 0);
		static_assert(sizeof(PrepareColorConstants) % 16 == 0);
		static_assert(sizeof(ToneCurveConstants) % 16 == 0);
		static_assert(sizeof(FinalizeConstants) % 16 == 0);

		// (49h) StabilizeCS.hlsl.
		struct StabilizeConstants
		{
			std::uint32_t extent[2];
			std::uint32_t motionSourceMax[2];
			float motionSourceScale[2];
			float motionOffset[2];
			std::uint32_t displayEncoded;
			std::uint32_t historyValid;
			float cameraNear;
			float cameraFar;
			float maxWeight;
			float motionPixels;
			float depthTolerance;
			float ratioClamp;
		};
		static_assert(sizeof(StabilizeConstants) == 64);

		bool CreatePlainTexture(const D3D11_TEXTURE2D_DESC& desc, Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture, const char* name)
		{
			const HRESULT result = interop.device11_->CreateTexture2D(&desc, nullptr, &texture);
			if (FAILED(result)) {
				interop.RecordFailure(result);
				return false;
			}
			Util::SetResourceName(texture.Get(), name);
			return true;
		}

		/// (batch 42a) The Protect Sky mask: one channel, network extent, written by PrepareGuidesCS.
		bool CreateControlMask(const Renderer::PassInput& in, const D3D11_TEXTURE2D_DESC& sceneDesc)
		{
			auto desc = MakeSharedDesc(sceneDesc, in.paddedWidth, in.paddedHeight, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
			desc.Format = DXGI_FORMAT_R8_UNORM;
			return interop.CreateSharedTexture(desc, workingSet.controlMask, "NeuralRendering::ControlMask") && workingSet.controlMask.uav11;
		}

		bool EnsureWorkingSet(const Renderer::PassInput& in, const D3D11_TEXTURE2D_DESC& sceneDesc, DXGI_FORMAT motionFormat, bool direct)
		{
			const bool before = in.placement == Renderer::Placement::BeforeUpscaling;
			// Before upscaling the network reads the wrapped HDR image in the chosen format. After
			// upscaling it reads the finished frame in the target's own format, as in 37c.
			const DXGI_FORMAT networkFormat = before ? in.networkFormat : sceneDesc.Format;
			auto& ws = workingSet;
			if (ws.color.resource11 && ws.placement == in.placement && ws.width == in.width && ws.height == in.height &&
				ws.workWidth == in.workWidth && ws.workHeight == in.workHeight && ws.paddedWidth == in.paddedWidth &&
				ws.paddedHeight == in.paddedHeight && ws.direct == direct && ws.sceneFormat == sceneDesc.Format &&
				ws.motionFormat == motionFormat && ws.networkFormat == networkFormat && ws.protectSky == in.protectSky)
				return true;

			if (!interop.WaitForIdle())
				return false;
			Runtime::Instance().ResetFeature(0);
			ws = {};

			const UINT sharedFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			auto colorDesc = MakeSharedDesc(sceneDesc, in.paddedWidth, in.paddedHeight, sharedFlags);
			colorDesc.Format = networkFormat;
			auto depthDesc = MakeSharedDesc(sceneDesc, in.paddedWidth, in.paddedHeight, sharedFlags);
			depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
			auto motionDesc = MakeSharedDesc(sceneDesc, in.paddedWidth, in.paddedHeight, sharedFlags);
			motionDesc.Format = motionFormat;
			if (!interop.CreateSharedTexture(colorDesc, ws.color, "NeuralRendering::Color") ||
				!interop.CreateSharedTexture(colorDesc, ws.output, "NeuralRendering::Output") ||
				!interop.CreateSharedTexture(depthDesc, ws.depth, "NeuralRendering::Depth") ||
				!interop.CreateSharedTexture(motionDesc, ws.motionVectors, "NeuralRendering::Motion") ||
				(in.protectSky && !CreateControlMask(in, sceneDesc))) {
				ws = {};
				return false;
			}

			if (!direct) {
				ID3D11Device* device11 = interop.device11_.Get();
				if (!ws.color.srv11 || !ws.output.srv11 || !ws.depth.srv11) {
					ws = {};
					interop.RecordFailure(E_FAIL);
					return false;
				}

				// The finished result, in the scene's own format so it copies straight back. Before
				// upscaling the view takes the format the scene's own SRV reads it as, in case the
				// texture is typeless.
				DXGI_FORMAT viewFormat = sceneDesc.Format;
				if (before) {
					D3D11_SHADER_RESOURCE_VIEW_DESC sceneViewDesc{};
					in.sceneColorSRV->GetDesc(&sceneViewDesc);
					viewFormat = sceneViewDesc.Format;
				}
				auto scratchDesc = MakeSharedDesc(sceneDesc, in.width, in.height, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);  // (49h) + SRV (Stabilise)
				D3D11_UNORDERED_ACCESS_VIEW_DESC scratchViewDesc{};
				scratchViewDesc.Format = viewFormat;
				scratchViewDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				HRESULT result = S_OK;
				if (!CreatePlainTexture(scratchDesc, ws.finalScratch, "NeuralRendering::FinalScratch") ||
					FAILED(result = device11->CreateUnorderedAccessView(ws.finalScratch.Get(), &scratchViewDesc, &ws.finalScratchUAV))) {
					if (FAILED(result))
						interop.RecordFailure(result);
					ws = {};
					return false;
				}
				{
					// (49h) Best effort: without it Stabilise Neural Rendering stays off (logged once).
					D3D11_SHADER_RESOURCE_VIEW_DESC scratchSRVDesc{};
					scratchSRVDesc.Format = viewFormat;
					scratchSRVDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					scratchSRVDesc.Texture2D.MipLevels = 1;
					if (FAILED(device11->CreateShaderResourceView(ws.finalScratch.Get(), &scratchSRVDesc, &ws.finalScratchSRV)))
						ws.finalScratchSRV.Reset();
				}

				if (!before) {
					auto copyDesc = MakeSharedDesc(sceneDesc, in.width, in.height, D3D11_BIND_SHADER_RESOURCE);
					if (!CreatePlainTexture(copyDesc, ws.sceneCopy, "NeuralRendering::SceneCopy") ||
						FAILED(result = device11->CreateShaderResourceView(ws.sceneCopy.Get(), nullptr, &ws.sceneCopySRV))) {
						if (FAILED(result))
							interop.RecordFailure(result);
						ws = {};
						return false;
					}
				}

				D3D11_BUFFER_DESC curveDesc{};
				curveDesc.ByteWidth = static_cast<UINT>(sizeof(float) * 4 * kToneCurveEntries);
				curveDesc.Usage = D3D11_USAGE_DEFAULT;
				curveDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				curveDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				curveDesc.StructureByteStride = sizeof(float) * 4;
				D3D11_SHADER_RESOURCE_VIEW_DESC curveSRVDesc{};
				curveSRVDesc.Format = DXGI_FORMAT_UNKNOWN;
				curveSRVDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				curveSRVDesc.Buffer.NumElements = kToneCurveEntries;
				D3D11_UNORDERED_ACCESS_VIEW_DESC curveUAVDesc{};
				curveUAVDesc.Format = DXGI_FORMAT_UNKNOWN;
				curveUAVDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				curveUAVDesc.Buffer.NumElements = kToneCurveEntries;
				if (FAILED(result = device11->CreateBuffer(&curveDesc, nullptr, &ws.curve)) ||
					FAILED(result = device11->CreateShaderResourceView(ws.curve.Get(), &curveSRVDesc, &ws.curveSRV)) ||
					FAILED(result = device11->CreateUnorderedAccessView(ws.curve.Get(), &curveUAVDesc, &ws.curveUAV))) {
					interop.RecordFailure(result);
					ws = {};
					return false;
				}
				Util::SetResourceName(ws.curve.Get(), "NeuralRendering::ToneCurve");

				ws.gridHeight = kToneGridHeight;
				ws.gridWidth = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::lround(
															 static_cast<double>(kToneGridHeight) * in.width / in.height)),
					1u, 64u);
				D3D11_TEXTURE2D_DESC statsDesc = MakeSharedDesc(sceneDesc, ws.gridWidth, ws.gridHeight, sharedFlags);
				statsDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				for (std::size_t index = 0; index < ws.stats.size(); ++index) {
					if (!CreatePlainTexture(statsDesc, ws.stats[index], index == 0 ? "NeuralRendering::ToneStatsOriginal" : "NeuralRendering::ToneStatsResult") ||
						FAILED(result = device11->CreateShaderResourceView(ws.stats[index].Get(), nullptr, &ws.statsSRV[index])) ||
						FAILED(result = device11->CreateUnorderedAccessView(ws.stats[index].Get(), nullptr, &ws.statsUAV[index]))) {
						if (FAILED(result))
							interop.RecordFailure(result);
						ws = {};
						return false;
					}
				}
			}

			ws.placement = in.placement;
			ws.width = in.width;
			ws.height = in.height;
			ws.workWidth = in.workWidth;
			ws.workHeight = in.workHeight;
			ws.paddedWidth = in.paddedWidth;
			ws.paddedHeight = in.paddedHeight;
			ws.direct = direct;
			ws.sceneFormat = sceneDesc.Format;
			ws.motionFormat = motionFormat;
			ws.networkFormat = networkFormat;
			ws.protectSky = in.protectSky;
			resetPending = { true, true };
			// (batch 38c) The exact extents, every rebuild: frame, model content, network (with the
			// padding), and the scale the motion vectors are given in.
			logger::info("[DLSSNR] extents: placement={} frame={}x{} model={}x{} ({}%) network={}x{} (padding +{} +{}) "
						 "mvScale={}x{} route={} sceneFormat={} networkInputFormat={} controlMask={}",
				before ? "before-upscaling" : "after-upscaling", in.width, in.height, in.workWidth, in.workHeight,
				std::lround(100.0 * in.workWidth / in.width), in.paddedWidth, in.paddedHeight,
				in.paddedWidth - in.workWidth, in.paddedHeight - in.workHeight, in.workWidth, in.workHeight,
				direct ? "direct copy" : "prepare + finalize", static_cast<std::uint32_t>(sceneDesc.Format),
				static_cast<std::uint32_t>(networkFormat), in.protectSky ? "R8 (Protect Sky)" : "none");
			return true;
		}

		/// Binds and unbinds one compute dispatch. Up to 9 SRVs and 3 UAVs, one sampler, one cbuffer.
		void Dispatch(ID3D11DeviceContext* context, ID3D11ComputeShader* shader, ID3D11Buffer* cb,
			std::initializer_list<ID3D11ShaderResourceView*> srvs, std::initializer_list<ID3D11UnorderedAccessView*> uavs,
			bool sampler, UINT groupsX, UINT groupsY)
		{
			ID3D11ShaderResourceView* srvArray[9]{};
			ID3D11UnorderedAccessView* uavArray[3]{};
			UINT srvCount = 0;
			UINT uavCount = 0;
			for (auto* srv : srvs)
				srvArray[srvCount++] = srv;
			for (auto* uav : uavs)
				uavArray[uavCount++] = uav;
			ID3D11SamplerState* samplerState = sampler ? linearClamp.Get() : nullptr;
			context->CSSetShader(shader, nullptr, 0);
			context->CSSetConstantBuffers(0, 1, &cb);
			if (srvCount)
				context->CSSetShaderResources(0, srvCount, srvArray);
			context->CSSetUnorderedAccessViews(0, uavCount, uavArray, nullptr);
			if (sampler)
				context->CSSetSamplers(0, 1, &samplerState);
			context->Dispatch(groupsX, groupsY, 1);
			ID3D11ShaderResourceView* nullSRVs[9]{};
			ID3D11UnorderedAccessView* nullUAVs[3]{};
			ID3D11Buffer* nullCB = nullptr;
			ID3D11SamplerState* nullSampler = nullptr;
			if (srvCount)
				context->CSSetShaderResources(0, srvCount, nullSRVs);
			context->CSSetUnorderedAccessViews(0, uavCount, nullUAVs, nullptr);
			context->CSSetConstantBuffers(0, 1, &nullCB);
			if (sampler)
				context->CSSetSamplers(0, 1, &nullSampler);
			context->CSSetShader(nullptr, nullptr, 0);
		}

		bool EnsureSampler()
		{
			if (linearClamp)
				return true;
			D3D11_SAMPLER_DESC desc{};
			desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			desc.MaxLOD = D3D11_FLOAT32_MAX;
			desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
			return SUCCEEDED(interop.device11_->CreateSamplerState(&desc, &linearClamp));
		}

		bool PrepareGuides(ID3D11DeviceContext* context, const Renderer::PassInput& in)
		{
			auto* shader = prepareGuidesCS.Get(L"Data\\Shaders\\Upscaling\\NeuralRendering\\PrepareGuidesCS.hlsl", {}, "cs_5_0",
				"main", "NeuralRendering::PrepareGuidesCS");
			if (!shader)
				return false;
			if (!guidesCB)
				guidesCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PrepareGuidesConstants>());
			// Content texel centre -> source texel. Depth sits 1:1 with the frame; the vectors at render
			// resolution. At 100% the depth scale is 1 and the read is 38a's 1:1.
			PrepareGuidesConstants constants{};
			constants.motionSourceScale[0] = static_cast<float>(in.motionSourceWidth) / static_cast<float>(in.workWidth);
			constants.motionSourceScale[1] = static_cast<float>(in.motionSourceHeight) / static_cast<float>(in.workHeight);
			constants.motionOffset[0] = in.motionOffsetX;
			constants.motionOffset[1] = in.motionOffsetY;
			constants.extent[0] = in.paddedWidth;
			constants.extent[1] = in.paddedHeight;
			constants.motionSourceMax[0] = in.motionSourceWidth - 1;
			constants.motionSourceMax[1] = in.motionSourceHeight - 1;
			constants.depthSourceScale[0] = static_cast<float>(in.width) / static_cast<float>(in.workWidth);
			constants.depthSourceScale[1] = static_cast<float>(in.height) / static_cast<float>(in.workHeight);
			constants.contentExtent[0] = in.workWidth;
			constants.contentExtent[1] = in.workHeight;
			constants.depthSourceMax[0] = in.width - 1;
			constants.depthSourceMax[1] = in.height - 1;
			const bool mask = in.protectSky && workingSet.controlMask.uav11;
			constants.maskMode = mask ? (in.maskSkyValue ? 1u : 2u) : 0u;
			guidesCB->Update(constants);

			Dispatch(context, shader, guidesCB->CB(), { in.depthSRV, in.motionSRV },
				{ workingSet.depth.uav11.Get(), workingSet.motionVectors.uav11.Get(), mask ? workingSet.controlMask.uav11.Get() : nullptr }, false,
				(in.paddedWidth + 7) / 8, (in.paddedHeight + 7) / 8);
			return true;
		}

		bool BuildToneCurve(ID3D11DeviceContext* context, const Renderer::ToneCurveSource& source)
		{
			auto* shader = toneCurveCS.Get(L"Data\\Shaders\\Upscaling\\NeuralRendering\\ToneCurveCS.hlsl", {}, "cs_5_0",
				"main", "NeuralRendering::ToneCurveCS");
			if (!shader || !workingSet.curveUAV || !EnsureSampler())
				return false;
			if (!curveCB)
				curveCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ToneCurveConstants>());
			ToneCurveConstants constants{};
			std::copy(std::begin(source.tint), std::end(source.tint), constants.tint);
			constants.inputGamma = source.inputGamma;
			constants.outputGamma = source.outputGamma;
			constants.cinematicBrightness = source.cinematicBrightness;
			constants.cinematicContrast = source.cinematicContrast;
			constants.exposureCompensation = source.exposureCompensation;
			constants.adaptationMin = source.adaptationMin;
			constants.adaptationMax = source.adaptationMax;
			constants.fixedExposure = source.fixedExposure;
			constants.useGrading = source.gradingLUT ? 1u : 0u;
			constants.useAutoExposure = source.adaptation ? 1u : 0u;
			constants.gammaCorrect = source.gammaCorrect ? 1u : 0u;
			constants.lutBT2020 = source.lutBT2020 ? 1u : 0u;
			curveCB->Update(constants);

			Dispatch(context, shader, curveCB->CB(), { source.gradingLUT, source.adaptation }, { workingSet.curveUAV.Get() }, true, 1, 1);
			return true;
		}

		bool PrepareColor(ID3D11DeviceContext* context, const Renderer::PassInput& in, ID3D11ShaderResourceView* source,
			std::uint32_t sourceTextureWidth, std::uint32_t sourceTextureHeight)
		{
			auto* shader = prepareColorCS.Get(L"Data\\Shaders\\Upscaling\\NeuralRendering\\PrepareColorCS.hlsl", {}, "cs_5_0",
				"main", "NeuralRendering::PrepareColorCS");
			if (!shader || !source || !EnsureSampler())
				return false;
			if (!colorCB)
				colorCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PrepareColorConstants>());
			PrepareColorConstants constants{};
			constants.destinationExtent[0] = in.paddedWidth;
			constants.destinationExtent[1] = in.paddedHeight;
			constants.contentExtent[0] = in.workWidth;
			constants.contentExtent[1] = in.workHeight;
			constants.sourceExtent[0] = in.width;
			constants.sourceExtent[1] = in.height;
			constants.sourceTexelSize[0] = 1.0f / static_cast<float>(sourceTextureWidth);
			constants.sourceTexelSize[1] = 1.0f / static_cast<float>(sourceTextureHeight);
			constants.encodeMode = static_cast<std::uint32_t>(in.encode);
			constants.resample = (in.workWidth != in.width || in.workHeight != in.height) ? 1u : 0u;
			colorCB->Update(constants);

			Dispatch(context, shader, colorCB->CB(), { source, workingSet.curveSRV.Get() }, { workingSet.color.uav11.Get() }, true,
				(in.paddedWidth + 7) / 8, (in.paddedHeight + 7) / 8);
			return true;
		}

		enum class FinalizePass
		{
			Ratio,  ///< (batch 42a) RATIO variant: the edit as a log2 ratio per model texel
			Stats,  ///< STATS variant: tone statistics grid
			Frame,  ///< the frame pass
		};

		/// (batch 42a) The log-ratio split runs below 100% only; at 100% the frame pass is 41b's.
		static bool UsesRatio(const Renderer::PassInput& in)
		{
			return in.residualMode == 1 && (in.workWidth != in.width || in.workHeight != in.height);
		}

		bool Finalize(ID3D11DeviceContext* context, const Renderer::PassInput& in, ID3D11ShaderResourceView* original, FinalizePass pass)
		{
			// (stage C) The HR_ONE_RULE build (the guide's depth weight through the one same-surface weight) while History Reset: One Signal for
			// All Effects is on; both are made at the game start (Upscaling::PrecompileAllVariants).
			const bool oneRule = Util::ViewHistory::Enabled();
			auto& lazy = pass == FinalizePass::Ratio ? (oneRule ? ratioOneCS : ratioCS) : pass == FinalizePass::Stats ? (oneRule ? toneStatsOneCS : toneStatsCS) : (oneRule ? finalizeOneCS : finalizeCS);
			std::vector<std::pair<const char*, const char*>> defines;
			if (pass == FinalizePass::Stats)
				defines.emplace_back("STATS", "");
			else if (pass == FinalizePass::Ratio)
				defines.emplace_back("RATIO", "");
			if (oneRule)
				defines.emplace_back("HR_ONE_RULE", "");
			auto* shader = lazy.Get(L"Data\\Shaders\\Upscaling\\NeuralRendering\\FinalizeCS.hlsl", defines, "cs_5_0",
				"main", pass == FinalizePass::Ratio ? "NeuralRendering::RatioCS" : pass == FinalizePass::Stats ? "NeuralRendering::ToneStatsCS" : "NeuralRendering::FinalizeCS");
			auto& ws = workingSet;
			if (!shader || !original || !ws.finalScratchUAV || !ws.curveSRV || !ws.statsSRV[0] || !EnsureSampler())
				return false;
			const bool ratio = UsesRatio(in);
			if (ratio && !EnsureRatioTexture(in))
				return false;
			if (!finalizeCB)
				finalizeCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<FinalizeConstants>());
			FinalizeConstants constants{};
			constants.fullExtent[0] = in.width;
			constants.fullExtent[1] = in.height;
			constants.workExtent[0] = in.workWidth;
			constants.workExtent[1] = in.workHeight;
			constants.encodeMode = static_cast<std::uint32_t>(in.encode);
			constants.scaled = (in.workWidth != in.width || in.workHeight != in.height) ? 1u : 0u;
			constants.toneEnabled = in.toneStrength > 0.0f ? 1u : 0u;
			constants.displayEncoded = in.placement == Renderer::Placement::AfterUpscaling ? 1u : 0u;
			constants.toneStrength = std::clamp(in.toneStrength, 0.0f, 1.0f);
			constants.depthSigma = 0.05f;
			constants.cameraNear = in.cameraNear;
			constants.cameraFar = std::max(in.cameraFar, in.cameraNear + 1.0f);
			constants.grid[0] = ws.gridWidth;
			constants.grid[1] = ws.gridHeight;
			constants.gridTexel[0] = 1.0f / static_cast<float>(ws.gridWidth);
			constants.gridTexel[1] = 1.0f / static_cast<float>(ws.gridHeight);
			constants.residualMode = ratio ? 1u : 0u;
			constants.detailSigma = 0.2f;  // stops: detail fades out where the small and the full picture differ by more
			constants.guideSigma = 0.5f;   // stops: colour similarity of the broad part's joint-bilateral weights
			constants.ratioClamp = 3.0f;   // stops: the most the edit may brighten or darken a pixel
			finalizeCB->Update(constants);

			ID3D11ShaderResourceView* ratioSRV = ratio ? ws.ratioSRV.Get() : nullptr;
			switch (pass) {
			case FinalizePass::Ratio:
				Dispatch(context, shader, finalizeCB->CB(), { nullptr, ws.color.srv11.Get(), ws.output.srv11.Get() },
					{ ws.ratioUAV.Get() }, false, (in.workWidth + 7) / 8, (in.workHeight + 7) / 8);
				break;
			case FinalizePass::Stats:
				Dispatch(context, shader, finalizeCB->CB(),
					{ original, ws.color.srv11.Get(), ws.output.srv11.Get(), ws.curveSRV.Get(), in.depthSRV, ws.depth.srv11.Get(),
						nullptr, nullptr, ratioSRV },
					{ ws.statsUAV[0].Get(), ws.statsUAV[1].Get() }, false, ws.gridWidth, ws.gridHeight);
				break;
			case FinalizePass::Frame:
				Dispatch(context, shader, finalizeCB->CB(),
					{ original, ws.color.srv11.Get(), ws.output.srv11.Get(), ws.curveSRV.Get(), in.depthSRV, ws.depth.srv11.Get(),
						ws.statsSRV[0].Get(), ws.statsSRV[1].Get(), ratioSRV },
					{ ws.finalScratchUAV.Get() }, true, (in.width + 7) / 8, (in.height + 7) / 8);
				break;
			}
			return true;
		}

		/// (49h) Stabilise Neural Rendering (StabilizeCS.hlsl): finalScratch -> stableResult, with the edit history ping-ponged.
		/// False (and the plain result is used) when it cannot run; the reason is logged once per working set.
		bool Stabilize(ID3D11DeviceContext* context, const Renderer::PassInput& in, ID3D11ShaderResourceView* original)
		{
			auto& ws = workingSet;
			auto fail = [&](const char* a_why) {
				if (!ws.stableFailed)
					logger::warn("[DLSSNR] Stabilise Neural Rendering is off for now: {}", a_why);
				ws.stableFailed = true;
				return false;
			};
			if (ws.stableFailed)
				return false;
			if (!original || !ws.finalScratchSRV || !in.depthSRV || !in.motionSRV || !EnsureSampler())
				return fail("a view it reads is missing");
			// (stage C) The HR_ONE_RULE build (the one same-surface test) while History Reset: One Signal for All Effects is on; both are made at the
			// game start (Upscaling::PrecompileAllVariants), so the switch only takes the other made object.
			auto* shader = Util::ViewHistory::Enabled() ?
			                   stabilizeOneCS.Get(L"Data\\Shaders\\Upscaling\\NeuralRendering\\StabilizeCS.hlsl", { { "HR_ONE_RULE", "" } }, "cs_5_0", "main",
								   "NeuralRendering::StabilizeCS (HR_ONE_RULE)") :
			                   stabilizeCS.Get(L"Data\\Shaders\\Upscaling\\NeuralRendering\\StabilizeCS.hlsl", {}, "cs_5_0", "main", "NeuralRendering::StabilizeCS");
			if (!shader)
				return fail("StabilizeCS.hlsl did not compile");
			ID3D11Device* device11 = interop.device11_.Get();
			if (!ws.stableResult) {
				D3D11_TEXTURE2D_DESC scratchDesc{};
				ws.finalScratch->GetDesc(&scratchDesc);
				D3D11_UNORDERED_ACCESS_VIEW_DESC scratchUAVDesc{};
				ws.finalScratchUAV->GetDesc(&scratchUAVDesc);
				scratchDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				D3D11_TEXTURE2D_DESC historyDesc = scratchDesc;
				historyDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				historyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				HRESULT result = S_OK;
				bool ok = CreatePlainTexture(scratchDesc, ws.stableResult, "NeuralRendering::StableResult") &&
				          SUCCEEDED(result = device11->CreateUnorderedAccessView(ws.stableResult.Get(), &scratchUAVDesc, &ws.stableResultUAV));
				for (std::size_t index = 0; ok && index < ws.stableHistory.size(); ++index)
					ok = CreatePlainTexture(historyDesc, ws.stableHistory[index], "NeuralRendering::StableHistory") &&
					     SUCCEEDED(result = device11->CreateShaderResourceView(ws.stableHistory[index].Get(), nullptr, &ws.stableHistorySRV[index])) &&
					     SUCCEEDED(result = device11->CreateUnorderedAccessView(ws.stableHistory[index].Get(), nullptr, &ws.stableHistoryUAV[index]));
				if (!ok) {
					ws.stableResult.Reset();
					ws.stableResultUAV.Reset();
					ws.stableHistory = {};
					ws.stableHistorySRV = {};
					ws.stableHistoryUAV = {};
					return fail(std::format("its textures could not be made (0x{:08X})", static_cast<std::uint32_t>(result)).c_str());
				}
				ws.stableHistoryValid = false;
				logger::info("[DLSSNR] Stabilise Neural Rendering: textures made ({}x{})", in.width, in.height);
			}
			if (!stabilizeCB)
				stabilizeCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<StabilizeConstants>());
			StabilizeConstants constants{};
			constants.extent[0] = in.width;
			constants.extent[1] = in.height;
			constants.motionSourceMax[0] = in.motionSourceWidth - 1;
			constants.motionSourceMax[1] = in.motionSourceHeight - 1;
			constants.motionSourceScale[0] = static_cast<float>(in.motionSourceWidth) / static_cast<float>(in.width);
			constants.motionSourceScale[1] = static_cast<float>(in.motionSourceHeight) / static_cast<float>(in.height);
			constants.motionOffset[0] = in.motionOffsetX;
			constants.motionOffset[1] = in.motionOffsetY;
			constants.displayEncoded = in.placement == Renderer::Placement::AfterUpscaling ? 1u : 0u;
			constants.historyValid = ws.stableHistoryValid && !resetPending[0] && !in.viewHistoryReset ? 1u : 0u;  // (stage C) + ViewHistory
			Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kNeuralStable, constants.historyValid == 0u);
			constants.cameraNear = in.cameraNear;
			constants.cameraFar = std::max(in.cameraFar, in.cameraNear + 1.0f);
			constants.maxWeight = 0.65f;
			constants.motionPixels = 12.0f;
			constants.depthTolerance = 0.05f;
			constants.ratioClamp = 3.0f;
			stabilizeCB->Update(constants);
			const std::uint32_t read = ws.stableHistoryIndex, write = ws.stableHistoryIndex ^ 1u;
			Dispatch(context, shader, stabilizeCB->CB(), { original, ws.finalScratchSRV.Get(), in.depthSRV, in.motionSRV, ws.stableHistorySRV[read].Get() },
				{ ws.stableResultUAV.Get(), ws.stableHistoryUAV[write].Get() }, true, (in.width + 7) / 8, (in.height + 7) / 8);
			ws.stableHistoryIndex = write;
			ws.stableHistoryValid = true;
			return true;
		}

		/// (batch 42a) The RATIO variant's target: model extent, RGBA16F (log2 ratio rgb, input log luma a).
		/// Made on first use, kept with the working set.
		bool EnsureRatioTexture(const Renderer::PassInput& in)
		{
			auto& ws = workingSet;
			if (ws.ratio && ws.ratioWidth == in.workWidth && ws.ratioHeight == in.workHeight)
				return true;
			ws.ratio.Reset();
			ws.ratioSRV.Reset();
			ws.ratioUAV.Reset();
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = in.workWidth;
			desc.Height = in.workHeight;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			HRESULT result = S_OK;
			if (!CreatePlainTexture(desc, ws.ratio, "NeuralRendering::LogRatio") ||
				FAILED(result = interop.device11_->CreateShaderResourceView(ws.ratio.Get(), nullptr, &ws.ratioSRV)) ||
				FAILED(result = interop.device11_->CreateUnorderedAccessView(ws.ratio.Get(), nullptr, &ws.ratioUAV))) {
				if (FAILED(result))
					interop.RecordFailure(result);
				ws.ratio.Reset();
				ws.ratioSRV.Reset();
				ws.ratioUAV.Reset();
				return false;
			}
			ws.ratioWidth = in.workWidth;
			ws.ratioHeight = in.workHeight;
			return true;
		}

		bool CopyDepthGuide(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source,
			ID3D11UnorderedAccessView* destination, std::uint32_t width, std::uint32_t height)
		{
			auto* shader = copyDepthGuideCS.Get(
				L"Data\\Shaders\\Upscaling\\NeuralRendering\\CopyDepthGuideCS.hlsl", {}, "cs_5_0",
				"main", "NeuralRendering::CopyDepthGuideCS");
			if (!shader || !destination)
				return false;
			context->CSSetShader(shader, nullptr, 0);
			context->CSSetShaderResources(0, 1, &source);
			context->CSSetUnorderedAccessViews(0, 1, &destination, nullptr);
			context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
			ID3D11ShaderResourceView* nullSRV = nullptr;
			ID3D11UnorderedAccessView* nullUAV = nullptr;
			context->CSSetShaderResources(0, 1, &nullSRV);
			context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
			context->CSSetShader(nullptr, nullptr, 0);
			return true;
		}

		bool InitializeInterop(ID3D11Device* device, ID3D11DeviceContext* context)
		{
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			HRESULT result = device->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
			if (SUCCEEDED(result)) result = dxgiDevice->GetAdapter(&adapter);
			if (FAILED(result) || !interop.Initialize(adapter.Get(), device, context))
				return LatchFailure("D3D12 interop initialization", FAILED(result) ? result : interop.LastError());
			return true;
		}

		bool InitializeRuntime()
		{
			auto& runtime = Runtime::Instance();
			// (batch 38a) A runtime still mapped from an earlier probe or a keep-module shutdown is reused
			// rather than unloaded and mapped again.
			if ((runtime.Status() != RuntimeStatus::Ready && !runtime.Probe()) || !runtime.Initialize(interop.Device()))
				return LatchFailure("runtime initialization", static_cast<HRESULT>(runtime.NgxResult()));
			logger::info("[DLSSNR] initialized version={} appId=0x{:08X} api=0x{:X}",
				runtime.Version(), runtime.ApplicationId(), runtime.ApiVersion());
			return true;
		}

		bool EnsureResources(std::uint32_t eyeIndex, ID3D11Resource* color, ID3D11Resource* depth,
			ID3D11Resource* motionVectors, std::uint32_t guideWidth, std::uint32_t guideHeight,
			std::uint32_t colorWidth, std::uint32_t colorHeight)
		{
			D3D11_TEXTURE2D_DESC colorSource{}, depthSource{}, motionSource{};
			if (!GetTextureDesc(color, colorSource) || !GetTextureDesc(depth, depthSource) ||
				!GetTextureDesc(motionVectors, motionSource))
				return false;
			const UINT sharedFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			auto colorDesc = MakeSharedDesc(colorSource, colorWidth, colorHeight, sharedFlags);
			auto outputDesc = MakeSharedDesc(colorSource, colorWidth, colorHeight, D3D11_BIND_UNORDERED_ACCESS);
			auto depthDesc = MakeSharedDesc(depthSource, guideWidth, guideHeight, sharedFlags);
			depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
			auto motionDesc = MakeSharedDesc(motionSource, guideWidth, guideHeight, sharedFlags);
			auto& eye = eyes[eyeIndex];
			if (Matches(eye.color, colorDesc) && Matches(eye.output, outputDesc) &&
				Matches(eye.depth, depthDesc) && Matches(eye.motionVectors, motionDesc))
				return true;

			if (!interop.WaitForIdle())
				return false;
			Runtime::Instance().ResetFeature(eyeIndex);
			eye = {};
			const std::string suffix = eyeIndex == 0 ? "Left" : "Right";
			if (!interop.CreateSharedTexture(colorDesc, eye.color, ("NeuralRendering::Color" + suffix).c_str()) ||
				!interop.CreateSharedTexture(outputDesc, eye.output, ("NeuralRendering::Output" + suffix).c_str()) ||
				!interop.CreateSharedTexture(depthDesc, eye.depth, ("NeuralRendering::Depth" + suffix).c_str()) ||
				!interop.CreateSharedTexture(motionDesc, eye.motionVectors, ("NeuralRendering::Motion" + suffix).c_str()))
				return false;
			resetPending = { true, true };
			logger::info("[DLSSNR] resources eye={} guides={}x{} color={}x{}", eyeIndex, guideWidth, guideHeight, colorWidth, colorHeight);
			return true;
		}

		bool LatchFailure(const char* operation, HRESULT error)
		{
			failureLatched = true;
			logger::error("[DLSSNR] {} failed hr/ngx=0x{:08X} status={} detail={}",
				operation, static_cast<std::uint32_t>(error), ToString(Runtime::Instance().Status()), Runtime::Instance().Detail());
			return false;
		}

		D3D12Interop interop;
		LazyComputeShader copyDepthGuideCS;
		LazyComputeShader prepareGuidesCS;
		LazyComputeShader prepareColorCS;
		LazyComputeShader finalizeCS;
		LazyComputeShader toneStatsCS;
		LazyComputeShader ratioCS;  // (batch 42a)
		LazyComputeShader finalizeOneCS, toneStatsOneCS, ratioOneCS;  // (stage C) their HR_ONE_RULE builds
		LazyComputeShader stabilizeCS;  // (49h)
		LazyComputeShader stabilizeOneCS;  // (stage C) its HR_ONE_RULE build
		std::unique_ptr<ConstantBuffer> stabilizeCB;  // (49h)
		LazyComputeShader toneCurveCS;
		Microsoft::WRL::ComPtr<ID3D11SamplerState> linearClamp;
		std::unique_ptr<ConstantBuffer> guidesCB;
		std::unique_ptr<ConstantBuffer> colorCB;
		std::unique_ptr<ConstantBuffer> curveCB;
		std::unique_ptr<ConstantBuffer> finalizeCB;
		const char* lastRoute = "";
		WorkingSet workingSet;
		std::array<EyeResources, 2> eyes;
		std::array<bool, 2> resetPending{ true, true };
		bool failureLatched = false;
	};

	Renderer::Renderer() : state_(new State()) {}
	Renderer::~Renderer() { delete state_; }
	Renderer& Renderer::Instance() { static Renderer instance; return instance; }

	bool Renderer::Apply(ID3D11Device* device, ID3D11DeviceContext* context, std::uint32_t eyeIndex,
		ID3D11Resource* color, ID3D11Resource* depth, ID3D11ShaderResourceView* depthSRV,
		ID3D11Resource* motionVectors,
		std::uint32_t guideWidth, std::uint32_t guideHeight, std::uint32_t colorWidth, std::uint32_t colorHeight,
		float motionVectorScaleX, float motionVectorScaleY, const Tuning& tuning)
	{
		return state_->Apply(device, context, eyeIndex, color, depth, depthSRV, motionVectors,
			guideWidth, guideHeight, colorWidth, colorHeight, motionVectorScaleX, motionVectorScaleY, tuning);
	}

	bool Renderer::ApplyStereo(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Resource* color,
		const std::array<StereoEyeInput, 2>& eyes,
		std::uint32_t guideWidth, std::uint32_t guideHeight,
		std::uint32_t colorWidth, std::uint32_t colorHeight, const Tuning& tuning)
	{
		return state_->ApplyStereo(device, context, color, eyes,
			guideWidth, guideHeight, colorWidth, colorHeight, tuning);
	}

	bool Renderer::Run(ID3D11Device* device, ID3D11DeviceContext* context, const PassInput& input) { return state_->Run(device, context, input); }
	void Renderer::ReleaseWorkingSet() { state_->ReleaseWorkingSet(); }
	bool Renderer::IsInitialized() const { return state_->IsInitialized(); }
	float Renderer::ModelGpuMs() const { return state_->ModelGpuMs(); }
	float Renderer::LastModelGpuMs() const { return state_->LastModelGpuMs(); }
	std::uint32_t Renderer::MaxInFlight() const { return state_->MaxInFlight(); }
	std::uint32_t Renderer::BackpressureWaits() const { return state_->BackpressureWaits(); }
	void Renderer::Reset(bool unloadRuntime) { state_->Reset(unloadRuntime); }
	void Renderer::ResetHistory() { state_->ResetHistory(); }
	void Renderer::RequestHistoryReset() { state_->RequestHistoryReset(); }
	const char* Renderer::LastRoute() const { return state_->LastRoute(); }
	bool Renderer::IsFailureLatched() const { return state_->IsFailureLatched(); }
	std::uint32_t Renderer::NgxResult() const { return Runtime::Instance().NgxResult(); }
	std::uint64_t Renderer::SuccessfulFrames() const { return Runtime::Instance().SuccessfulFrames(); }
	const char* Renderer::StatusText() const { return ToString(Runtime::Instance().Status()); }
}