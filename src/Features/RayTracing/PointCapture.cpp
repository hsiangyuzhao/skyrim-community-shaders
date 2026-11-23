#include "PointCapture.h"

#include "BuildLabel.h"
#include "Features/Upscaling/HDROutput.h"
#include "Menu.h"
#include "State.h"
#include "Utils/Screenshot.h"

#include <fstream>

namespace RayTracingPointCapture
{
	namespace
	{
		constexpr std::size_t kMaxInFlight = 4;                          // frames copied but not read back: more = wait for the oldest
		constexpr std::uint64_t kMaxQueuedBytes = 2ull << 30;             // read back but not written: more = the render thread waits
		constexpr std::uint32_t kWorkers = 3;
		constexpr std::uint32_t kIdleTicksStop = 900;                     // capturing without a single denoised frame for this many frames: stop
		constexpr std::uint32_t kImageWaitTicks = 4;

		Capture* g_tapOwner = nullptr;

		std::int64_t Qpc()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}

		double QpcToMs(std::int64_t a_ticks)
		{
			static const double toMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
			}();
			return static_cast<double>(a_ticks) * toMs;
		}

		void Tap(ID3D11Texture2D* a_image, bool a_pq)
		{
			// (50i) Tick() can end the session (Finish -> UninstallTap clears g_tapOwner): the owner is cached and the image is taken only
			// while it still owns the tap (50h dereferenced the cleared pointer: access violation reading 0x78 in FinalImage).
			Capture* const owner = g_tapOwner;
			if (!owner)
				return;
			owner->Tick(globals::state ? globals::state->frameCount : 0u);
			if (g_tapOwner == owner)
				owner->FinalImage(a_image, a_pq);
		}

		/// Bytes per texel of the formats the pipeline uses (0 = not supported: the texture is listed with an error).
		std::uint32_t TexelBytes(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R8_UNORM:
			case DXGI_FORMAT_R8_UINT:
			case DXGI_FORMAT_R8_TYPELESS:
				return 1;
			case DXGI_FORMAT_R16_FLOAT:
			case DXGI_FORMAT_R16_UNORM:
			case DXGI_FORMAT_R16_UINT:
			case DXGI_FORMAT_R16_TYPELESS:
			case DXGI_FORMAT_R8G8_UNORM:
			case DXGI_FORMAT_R8G8_TYPELESS:
				return 2;
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			case DXGI_FORMAT_R8G8B8A8_UINT:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			case DXGI_FORMAT_B8G8R8X8_UNORM:
			case DXGI_FORMAT_R10G10B10A2_UNORM:
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			case DXGI_FORMAT_R11G11B10_FLOAT:
			case DXGI_FORMAT_R16G16_FLOAT:
			case DXGI_FORMAT_R16G16_UNORM:
			case DXGI_FORMAT_R16G16_SNORM:
			case DXGI_FORMAT_R16G16_TYPELESS:
			case DXGI_FORMAT_R32_FLOAT:
			case DXGI_FORMAT_R32_UINT:
			case DXGI_FORMAT_R32_TYPELESS:
				return 4;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_UNORM:
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			case DXGI_FORMAT_R32G32_FLOAT:
			case DXGI_FORMAT_R32G32_UINT:
			case DXGI_FORMAT_R32G32_TYPELESS:
				return 8;
			case DXGI_FORMAT_R32G32B32A32_FLOAT:
			case DXGI_FORMAT_R32G32B32A32_UINT:
			case DXGI_FORMAT_R32G32B32A32_TYPELESS:
				return 16;
			default:
				return 0;
			}
		}

		const char* FormatName(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R8G8B8A8_UNORM:
				return "R8G8B8A8_UNORM";
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return "R8G8B8A8_TYPELESS";
			case DXGI_FORMAT_B8G8R8A8_UNORM:
				return "B8G8R8A8_UNORM";
			case DXGI_FORMAT_R10G10B10A2_UNORM:
				return "R10G10B10A2_UNORM";
			case DXGI_FORMAT_R16_FLOAT:
				return "R16_FLOAT";
			case DXGI_FORMAT_R16G16_FLOAT:
				return "R16G16_FLOAT";
			case DXGI_FORMAT_R16G16_TYPELESS:
				return "R16G16_TYPELESS";
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
				return "R16G16B16A16_FLOAT";
			case DXGI_FORMAT_R32_FLOAT:
				return "R32_FLOAT";
			case DXGI_FORMAT_R32_UINT:
				return "R32_UINT";
			case DXGI_FORMAT_R32_TYPELESS:
				return "R32_TYPELESS";
			case DXGI_FORMAT_R32G32_FLOAT:
				return "R32G32_FLOAT";
			default:
				return "other";
			}
		}
	}

	Capture::~Capture()
	{
		// At process exit: never join from a static destructor (loader lock); the workers end with the process.
		if (g_tapOwner == this) {
			Util::Screenshot::SetFinalImageTap(nullptr);
			g_tapOwner = nullptr;
		}
		{
			std::scoped_lock lk(queueMutex_);
			stopWorkers_ = true;
		}
		queueCv_.notify_all();
		for (auto& worker : workers_)
			if (worker.joinable())
				worker.detach();
	}

	bool Capture::Start(std::uint32_t a_frames, float a_delaySeconds, std::uint64_t a_bytesPerFrame, json a_header, std::string& o_error, float a_durationSeconds)
	{
		if (Busy()) {
			o_error = "a capture is already running";
			return false;
		}
		if (g_tapOwner && g_tapOwner != this) {  // (50i) one capture at a time (the final-image tap has one owner)
			o_error = "another capture (point lights or sun) is still running";
			return false;
		}
		auto dir = logger::log_directory();
		if (!dir) {
			o_error = "the SKSE log folder was not found";
			return false;
		}
		try {
			const auto root = *dir / "CommunityShaders" / "Capture";
			std::filesystem::create_directories(root);
			const std::uint64_t need = 2ull * ExpectedFrames(a_frames, a_durationSeconds) * a_bytesPerFrame;  // (50k) by the duration when one is set
			const auto space = std::filesystem::space(root);
			if (space.available < need) {
				o_error = std::format("not enough free disk space: {:.1f} GB needed (2x the estimate), {:.1f} GB free", static_cast<double>(need) / 1e9,
					static_cast<double>(space.available) / 1e9);
				return false;
			}
			std::string stamp = Util::Screenshot::MakeStamp();  // YYYYMMDD-HHMMSS-mmm
			stamp = stamp.substr(0, 15);
			folder_ = root / (prefix_ + "-" + stamp);
			for (int i = 2; std::filesystem::exists(folder_); ++i)
				folder_ = root / std::format("{}-{}-{}", prefix_, stamp, i);
			std::filesystem::create_directories(folder_);
			a_header["build"] = BuildLabel::kBuild;
			a_header["frames_requested"] = a_frames;
			a_header["start_delay_s"] = a_delaySeconds;
			a_header["estimate_bytes_per_frame"] = a_bytesPerFrame;
			a_header["disk_free_bytes"] = space.available;
			if (!a_header.contains("format_note"))
				a_header["format_note"] =
					"frameNNN/frame.json lists every texture: file, register (tN before the dispatch, uN after it), DXGI format (resource and shader "
					"view), width x height (cropped to Size.xy), rowPitch (= width x texelBytes, rows tightly packed, top row first). cb0 = RayTracingCB "
					"(Common.hlsli), cb1 = PointDenoiseCB, trace_constants.bin = PointTraceConstants, trace_sources.bin = the trace's source buffer "
					"(64 x 64-byte GpuSource + record 64 = the Stable Light Choice reprojection matrix).";
			std::ofstream(folder_ / "capture.json") << a_header.dump(1);
		} catch (const std::exception& e) {
			o_error = std::format("could not create the capture folder ({})", e.what());
			return false;
		}
		target_ = std::clamp(a_frames, 1u, kMaxFrames);
		durationMs_ = std::clamp(static_cast<double>(a_durationSeconds), 0.0, 10.0) * 1000.0;  // (50k)
		capturedMs_ = 0.0;
		delaySeconds_ = std::clamp(a_delaySeconds, 0.0f, 10.0f);
		armedQpc_ = Qpc();
		closedQpc_ = 0;
		startQpc_ = 0;
		denoisedCount_ = recordCount_ = idleTicks_ = 0;
		current_ = nullptr;
		inFlight_.clear();
		traceFrame_ = 0;
		traceConstants_.clear();
		traceSources_.clear();
		traceInfo_ = json();
		{
			std::scoped_lock lk(tagMutex_);
			tags_.clear();
		}
		written_ = 0;
		writeFailures_ = 0;
		queuedRecords_ = 0;
		lastError_.clear();
		doneLine_.clear();
		{
			std::scoped_lock lk(queueMutex_);
			stopWorkers_ = false;
			queue_.clear();
			queuedBytes_ = 0;
			writersBusy_ = 0;
		}
		for (auto& worker : workers_)
			if (worker.joinable())
				worker.join();
		workers_.clear();
		for (std::uint32_t i = 0; i < kWorkers; ++i)
			workers_.emplace_back([this]() { Worker(); });
		g_tapOwner = this;
		Util::Screenshot::SetFinalImageTap(&Tap);
		state_ = State::Armed;
		logger::info("[RayTracing] {} capture armed: {} frames into {} (about {:.0f} MB per frame); starts {:.1f} s after the menu closes", label_,
			target_, folder_.string(), static_cast<double>(a_bytesPerFrame) / 1e6, delaySeconds_);
		return true;
	}

	void Capture::Stop(const char* a_reason)
	{
		const State s = state_;
		if (s == State::Armed) {
			Finish(true, a_reason ? a_reason : "cancelled");
			return;
		}
		if (s != State::Capturing)
			return;
		lastError_ = a_reason ? a_reason : "";
		if (current_) {
			current_->frameEnded = true;
			current_ = nullptr;
		}
		logger::info("[RayTracing] {} capture stopped after {} denoised frames: {}", label_, denoisedCount_, lastError_);
		state_ = State::Writing;
	}

	void Capture::Tick(std::uint32_t a_frame)
	{
		const State s = state_;
		if (s == State::Idle || s == State::Done || s == State::Failed)
			return;
		if (a_frame == lastTickFrame_)
			return;
		lastTickFrame_ = a_frame;
		++tick_;
		if (s == State::Armed) {
			const bool menuOpen = globals::menu && globals::menu->IsEnabled;
			const std::int64_t now = Qpc();
			if (menuOpen) {
				closedQpc_ = 0;
			} else if (closedQpc_ == 0) {
				closedQpc_ = now;
			} else if (QpcToMs(now - closedQpc_) >= delaySeconds_ * 1000.0) {
				startQpc_ = now;
				state_ = State::Capturing;
				logger::info("[RayTracing] {} capture: capturing", label_);
			}
		} else if (s == State::Capturing) {
			// A frame of the capture that never reached FrameEnd (a path without ReportFrame) ends with its frame.
			if (current_ && current_->frame != a_frame) {
				current_->frameEnded = true;
				current_ = nullptr;
			}
			if (Enough() && !current_) {
				state_ = State::Writing;
				logger::info("[RayTracing] {} capture: {} frames captured, writing", label_, denoisedCount_);
			} else if (++idleTicks_ > kIdleTicksStop) {
				Stop(idleReason_.c_str());
			} else if (recordCount_ > target_ * 4 + 64) {
				Stop(tooManyReason_.c_str());
			}
		}
		for (auto& record : inFlight_) {
			if (record->imagePending && ++record->imageWaitTicks > kImageWaitTicks)
				record->imagePending = false;  // no presented image came for it
		}
		Poll(false);
		if (state_ == State::Writing && inFlight_.empty()) {
			std::unique_lock lk(queueMutex_);
			if (queue_.empty() && writersBusy_ == 0) {
				lk.unlock();
				const bool failed = written_ == 0;
				Finish(failed, failed ? (lastError_.empty() ? std::string("no frame was captured") : lastError_) : std::string());
			}
		}
	}

	winrt::com_ptr<ID3D11Texture2D> Capture::AcquireStaging(const D3D11_TEXTURE2D_DESC& a_desc)
	{
		for (auto it = pool_.begin(); it != pool_.end(); ++it) {
			D3D11_TEXTURE2D_DESC d{};
			(*it)->GetDesc(&d);
			if (d.Width == a_desc.Width && d.Height == a_desc.Height && d.Format == a_desc.Format) {
				auto texture = std::move(*it);
				pool_.erase(it);
				return texture;
			}
		}
		D3D11_TEXTURE2D_DESC d{};
		d.Width = a_desc.Width;
		d.Height = a_desc.Height;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = a_desc.Format;
		d.SampleDesc = { 1, 0 };
		d.Usage = D3D11_USAGE_STAGING;
		d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (FAILED(globals::d3d::device->CreateTexture2D(&d, nullptr, texture.put())))
			return nullptr;
		return texture;
	}

	void Capture::ReleaseStaging(winrt::com_ptr<ID3D11Texture2D>&& a_texture)
	{
		if (a_texture && pool_.size() < 48)
			pool_.push_back(std::move(a_texture));
		a_texture = nullptr;
	}

	bool Capture::CopyView(ID3D11View* a_view, const char* a_name, int a_slot, bool a_uav, std::uint32_t a_width, std::uint32_t a_height, Texture& o_texture)
	{
		o_texture.name = a_name;
		o_texture.slot = a_slot;
		o_texture.uav = a_uav;
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(texture.put()))))
			return false;
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		o_texture.format = desc.Format;
		o_texture.fullWidth = desc.Width;
		o_texture.fullHeight = desc.Height;
		if (a_uav) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC v{};
			static_cast<ID3D11UnorderedAccessView*>(a_view)->GetDesc(&v);
			o_texture.viewFormat = v.Format;
		} else {
			D3D11_SHADER_RESOURCE_VIEW_DESC v{};
			static_cast<ID3D11ShaderResourceView*>(a_view)->GetDesc(&v);
			o_texture.viewFormat = v.Format;
		}
		o_texture.texelBytes = TexelBytes(desc.Format);
		if (o_texture.texelBytes == 0 || desc.SampleDesc.Count != 1)
			return false;
		o_texture.width = std::min(desc.Width, a_width);
		o_texture.height = std::min(desc.Height, a_height);
		if (o_texture.width == 0 || o_texture.height == 0)
			return false;
		D3D11_TEXTURE2D_DESC sd = desc;
		sd.Width = o_texture.width;
		sd.Height = o_texture.height;
		o_texture.staging = AcquireStaging(sd);
		if (!o_texture.staging)
			return false;
		const D3D11_BOX box{ 0, 0, 0, o_texture.width, o_texture.height, 1 };
		globals::d3d::context->CopySubresourceRegion(o_texture.staging.get(), 0, 0, 0, 0, texture.get(), 0, &box);
		return true;
	}

	bool Capture::ReadBack(Texture& a_texture, bool a_wait)
	{
		if (a_texture.read)
			return true;
		if (!a_texture.staging) {
			a_texture.read = true;  // nothing was copied (listed with an error)
			return true;
		}
		auto* context = globals::d3d::context;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (context->Map(a_texture.staging.get(), 0, D3D11_MAP_READ, a_wait ? 0u : static_cast<UINT>(D3D11_MAP_FLAG_DO_NOT_WAIT), &mapped) != S_OK || !mapped.pData)
			return false;
		const std::size_t rowBytes = static_cast<std::size_t>(a_texture.width) * a_texture.texelBytes;
		try {
			a_texture.data.resize(rowBytes * a_texture.height);
			for (std::uint32_t y = 0; y < a_texture.height; ++y)
				std::memcpy(a_texture.data.data() + rowBytes * y, static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(mapped.RowPitch) * y, rowBytes);
		} catch (const std::bad_alloc&) {
			a_texture.data.clear();
			a_texture.data.shrink_to_fit();
		}
		context->Unmap(a_texture.staging.get(), 0);
		ReleaseStaging(std::move(a_texture.staging));
		a_texture.read = true;
		return true;
	}

	void Capture::Poll(bool a_flush)
	{
		for (std::size_t i = 0; i < inFlight_.size();) {
			Record& record = *inFlight_[i];
			if (&record == current_) {  // this frame's: its outputs are not copied yet
				++i;
				continue;
			}
			record.outputsCopied = true;  // (AfterDispatch never came: the outputs are simply missing)
			const bool force = a_flush || (i == 0 && inFlight_.size() > kMaxInFlight);
			bool texturesDone = true;
			for (auto& texture : record.textures) {
				if (texture.read)
					continue;
				if (force || tick_ - record.tick >= 2)
					texturesDone = ReadBack(texture, force) && texturesDone;
				else
					texturesDone = false;
			}
			bool imageDone = !record.imagePending;
			if (record.image.staging) {
				if (force || tick_ - record.imageTick >= 2)
					imageDone = ReadBack(record.image, force) && imageDone;
				else
					imageDone = false;
			}
			if (record.frameEnded && texturesDone && imageDone) {
				auto owned = std::move(inFlight_[i]);
				inFlight_.erase(inFlight_.begin() + static_cast<std::ptrdiff_t>(i));
				Retire(std::move(owned));
				continue;
			}
			++i;
		}
	}

	void Capture::Retire(std::unique_ptr<Record> a_record)
	{
		{
			std::scoped_lock lk(tagMutex_);
			if (auto it = tags_.find(a_record->frame); it != tags_.end()) {
				a_record->tags = std::move(it->second);
				tags_.erase(it);
			}
			while (!tags_.empty() && tags_.begin()->first < a_record->frame)
				tags_.erase(tags_.begin());
		}
		std::uint64_t bytes = a_record->image.data.size();
		for (const auto& texture : a_record->textures)
			bytes += texture.data.size();
		std::unique_lock lk(queueMutex_);
		// The writers are behind: wait (a diagnostic capture may stall; memory must not run away).
		spaceCv_.wait(lk, [&]() { return queuedBytes_ + bytes <= kMaxQueuedBytes || queue_.empty() || stopWorkers_; });
		queuedBytes_ += bytes;
		++queuedRecords_;
		queue_.push_back(std::move(a_record));
		lk.unlock();
		queueCv_.notify_one();
	}

	void Capture::Worker()
	{
		const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // WIC (PNG)
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		for (;;) {
			std::unique_ptr<Record> record;
			{
				std::unique_lock lk(queueMutex_);
				queueCv_.wait(lk, [&]() { return stopWorkers_ || !queue_.empty(); });
				if (queue_.empty())
					break;  // stopping
				record = std::move(queue_.front());
				queue_.pop_front();
				++writersBusy_;
			}
			std::uint64_t bytes = record->image.data.size();
			for (const auto& texture : record->textures)
				bytes += texture.data.size();
			WriteRecord(*record);
			record.reset();
			{
				std::scoped_lock lk(queueMutex_);
				--writersBusy_;
				queuedBytes_ -= std::min(queuedBytes_, bytes);
			}
			++written_;
			spaceCv_.notify_all();
		}
		if (SUCCEEDED(co))
			CoUninitialize();
	}

	void Capture::WriteRecord(Record& a_record)
	{
		const auto dir = folder_ / std::format("frame{:03}", a_record.index);
		json j = a_record.meta.is_object() ? a_record.meta : json::object();
		j["index"] = a_record.index;
		j["frame"] = a_record.frame;
		j["denoised"] = a_record.denoised;
		j["ms_since_start"] = a_record.ms;
		bool ok = true;
		try {
			std::filesystem::create_directories(dir);
			auto writeFile = [&](const std::string& a_name, const void* a_data, std::size_t a_bytes) {
				std::ofstream f(dir / a_name, std::ios::binary);
				f.write(static_cast<const char*>(a_data), static_cast<std::streamsize>(a_bytes));
				if (!f)
					ok = false;
				return a_name;
			};
			json textures = json::array();
			for (const auto& t : a_record.textures) {
				json e;
				e["name"] = t.name;
				e["register"] = t.reg.empty() ? std::format("{}{}", t.uav ? 'u' : 't', t.slot) : t.reg;
				e["format"] = static_cast<int>(t.format);
				e["format_name"] = FormatName(t.format);
				e["view_format"] = static_cast<int>(t.viewFormat);
				e["view_format_name"] = FormatName(t.viewFormat);
				e["width"] = t.width;
				e["height"] = t.height;
				e["full_width"] = t.fullWidth;
				e["full_height"] = t.fullHeight;
				e["texel_bytes"] = t.texelBytes;
				e["row_pitch"] = t.width * t.texelBytes;
				if (!t.data.empty())
					e["file"] = writeFile(t.reg.empty() ? std::format("{}{}_{}.bin", t.uav ? 'u' : 't', t.slot, t.name) : std::format("{}_{}.bin", t.reg, t.name), t.data.data(), t.data.size());
				else
					e["error"] = t.texelBytes == 0 ? "unsupported format (not copied)" : "not copied / read back";
				textures.push_back(std::move(e));
			}
			j["textures"] = std::move(textures);
			if (!a_record.cb0.empty())
				j["cb0_file"] = writeFile(std::format("cb0_{}.bin", a_record.cb0Name), a_record.cb0.data(), a_record.cb0.size());
			if (!a_record.cb1.empty())
				j["cb1_file"] = writeFile(std::format("cb1_{}.bin", a_record.cb1Name), a_record.cb1.data(), a_record.cb1.size());
			if (!a_record.traceConstants.empty())
				j["trace_constants_file"] = writeFile("trace_constants.bin", a_record.traceConstants.data(), a_record.traceConstants.size());
			if (!a_record.traceSources.empty())
				j["trace_sources_file"] = writeFile("trace_sources.bin", a_record.traceSources.data(), a_record.traceSources.size());
			if (!a_record.traceInfo.is_null())
				j["trace"] = a_record.traceInfo;
			j["light_tags"] = a_record.tags;
			if (!a_record.image.data.empty()) {
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = a_record.image.width;
				desc.Height = a_record.image.height;
				desc.Format = a_record.image.format;
				std::string error;
				json img;
				img["width"] = desc.Width;
				img["height"] = desc.Height;
				img["format"] = static_cast<int>(desc.Format);
				img["format_name"] = FormatName(desc.Format);
				img["hdr10_pq"] = a_record.imagePq;
				if (a_record.imagePq) {
					img["paper_white_nits"] = a_record.paperWhite;
					img["peak_nits"] = a_record.peak;
				}
				if (Util::Screenshot::SaveSdrPng(a_record.image.data.data(), a_record.image.width * a_record.image.texelBytes, desc, a_record.imagePq,
						a_record.paperWhite, a_record.peak, dir / "final.png", error))
					img["file"] = "final.png";
				else
					img["error"] = error;
				j["final_image"] = std::move(img);
			} else {
				j["final_image"] = nullptr;
			}
			std::ofstream(dir / "frame.json") << j.dump(1);
		} catch (const std::exception& e) {
			ok = false;
			logger::warn("[RayTracing] {} capture: frame {} not written ({})", label_, a_record.index, e.what());
		}
		if (!ok)
			++writeFailures_;
	}

	void Capture::StopWorkers()
	{
		{
			std::scoped_lock lk(queueMutex_);
			stopWorkers_ = true;
		}
		queueCv_.notify_all();
		spaceCv_.notify_all();
		for (auto& worker : workers_)
			if (worker.joinable())
				worker.join();
		workers_.clear();
	}

	void Capture::UninstallTap()
	{
		if (g_tapOwner == this) {
			Util::Screenshot::SetFinalImageTap(nullptr);
			g_tapOwner = nullptr;
		}
	}

	void Capture::Finish(bool a_failed, std::string a_reason)
	{
		UninstallTap();
		Poll(true);  // (Armed / failed: nothing in flight)
		inFlight_.clear();
		current_ = nullptr;
		StopWorkers();
		pool_.clear();
		traceConstants_.clear();
		traceSources_.clear();
		{
			std::scoped_lock lk(tagMutex_);
			tags_.clear();
		}
		const double seconds = startQpc_ ? QpcToMs(Qpc() - startQpc_) / 1000.0 : 0.0;
		try {
			json header;
			{
				std::ifstream in(folder_ / "capture.json");
				if (in)
					header = json::parse(in, nullptr, false);
			}
			if (!header.is_object())
				header = json::object();
			header["result"] = { { "failed", a_failed }, { "reason", a_reason }, { "denoised_frames", denoisedCount_ }, { "records", recordCount_ },
				{ "written", written_.load() }, { "write_failures", writeFailures_.load() }, { "seconds", seconds } };
			std::ofstream(folder_ / "capture.json") << header.dump(1);
		} catch (...) {
		}
		if (a_failed) {
			doneLine_ = std::format("Failed: {}{}", a_reason, written_ ? std::format(" ({} frames written to {})", written_.load(), folder_.string()) : std::string());
			logger::warn("[RayTracing] {} capture failed: {} (folder {})", label_, a_reason, folder_.string());
			state_ = State::Failed;
		} else {
			doneLine_ = std::format("Done: {} frames ({} with the denoiser) in {}{}", written_.load(), denoisedCount_, folder_.string(),
				writeFailures_ ? std::format(", {} could not be written completely", writeFailures_.load()) : std::string());
			logger::info("[RayTracing] {} capture done: {} frames ({} denoised) written to {}{}", label_, written_.load(), denoisedCount_, folder_.string(),
				a_reason.empty() ? std::string() : " (" + a_reason + ")");
			state_ = State::Done;
		}
	}

	void Capture::BeforeDispatch(std::uint32_t a_frame, const Dispatch& a_dispatch)
	{
		if (state_ != State::Capturing)
			return;
		if (current_ && current_->frame != a_frame) {
			current_->frameEnded = true;
			current_ = nullptr;
		}
		if (current_)
			return;  // a second dispatch in one frame: only the first is recorded
		auto record = std::make_unique<Record>();
		record->index = recordCount_++;
		record->frame = a_frame;
		record->tick = tick_;
		record->denoised = true;
		record->ms = QpcToMs(Qpc() - startQpc_);
		capturedMs_ += static_cast<double>(RE::GetSecondsSinceLastFrame()) * 1000.0;  // (50k) Capture Duration: the game time this record covers
		record->meta = a_dispatch.meta.is_object() ? a_dispatch.meta : json::object();
		record->meta["shader_file"] = a_dispatch.shaderFile;
		record->meta["shader_defines"] = a_dispatch.defines;
		record->meta["size"] = { a_dispatch.width, a_dispatch.height };
		record->meta["dispatch_groups"] = { (a_dispatch.width + 7) / 8, (a_dispatch.height + 7) / 8 };
		if (a_dispatch.cb0 && a_dispatch.cb0Bytes)
			record->cb0.assign(static_cast<const std::uint8_t*>(a_dispatch.cb0), static_cast<const std::uint8_t*>(a_dispatch.cb0) + a_dispatch.cb0Bytes);
		if (a_dispatch.cb1 && a_dispatch.cb1Bytes)
			record->cb1.assign(static_cast<const std::uint8_t*>(a_dispatch.cb1), static_cast<const std::uint8_t*>(a_dispatch.cb1) + a_dispatch.cb1Bytes);
		record->cb0Name = a_dispatch.cb0Name ? a_dispatch.cb0Name : "cb0";  // (50p)
		record->cb1Name = a_dispatch.cb1Name ? a_dispatch.cb1Name : "cb1";
		record->traceConstants = traceConstants_;
		record->traceSources = traceSources_;
		record->traceInfo = traceInfo_.is_object() ? traceInfo_ : json::object();
		record->traceInfo["trace_frame"] = traceFrame_;
		record->traceInfo["traced_this_frame"] = traceFrame_ == a_frame && !traceSources_.empty();
		// (50i) The slot names come with the dispatch (the sun SIGMA capture has its own); the point denoiser's by default.
		const char* const* srvNames = a_dispatch.srvNames ? a_dispatch.srvNames : kSrvNames;
		const char* const* uavNames = a_dispatch.uavNames ? a_dispatch.uavNames : kUavNames;
		const std::uint32_t srvLimit = a_dispatch.srvNames ? a_dispatch.srvCount : kSrvSlots;
		const std::uint32_t uavLimit = a_dispatch.uavNames ? a_dispatch.uavCount : kUavSlots;
		for (std::uint32_t s = 0; s < a_dispatch.srvCount && s < srvLimit; ++s) {
			if (!a_dispatch.srvs[s])
				continue;
			Texture texture;
			CopyView(a_dispatch.srvs[s], srvNames[s], static_cast<int>(s), false, a_dispatch.width, a_dispatch.height, texture);
			record->textures.push_back(std::move(texture));
		}
		for (std::uint32_t u = 0; u < a_dispatch.uavCount && u < uavLimit; ++u) {
			record->uavs.push_back(static_cast<int>(u) == a_dispatch.skipUav ? nullptr : a_dispatch.uavs[u]);  // u3 DebugColor (point): not captured
			record->uavNames.push_back(uavNames[u]);
		}
		record->meta["uav_count"] = a_dispatch.uavCount;
		current_ = record.get();
		inFlight_.push_back(std::move(record));
		++denoisedCount_;
		idleTicks_ = 0;
		currentWidth_ = a_dispatch.width;
		currentHeight_ = a_dispatch.height;
	}

	void Capture::AfterDispatch()
	{
		if (!current_ || current_->outputsCopied || !current_->denoised)
			return;
		for (std::uint32_t u = 0; u < current_->uavs.size(); ++u) {
			if (!current_->uavs[u])
				continue;
			Texture texture;
			CopyView(current_->uavs[u], u < current_->uavNames.size() ? current_->uavNames[u] : "uav", static_cast<int>(u), true, currentWidth_, currentHeight_,
				texture);
			current_->textures.push_back(std::move(texture));
		}
		current_->uavs.clear();
		current_->uavNames.clear();
		current_->outputsCopied = true;
	}

	void Capture::FrameEnd(std::uint32_t a_frame, json a_meta)
	{
		if (state_ != State::Capturing) {
			if (current_ && current_->frame == a_frame) {
				current_->meta["frame_end"] = std::move(a_meta);
				current_->frameEnded = true;
				current_ = nullptr;
			}
			return;
		}
		if (current_ && current_->frame == a_frame) {
			current_->meta["frame_end"] = std::move(a_meta);
			current_->frameEnded = true;
			current_ = nullptr;
		} else {
			if (current_) {
				current_->frameEnded = true;
				current_ = nullptr;
			}
			auto record = std::make_unique<Record>();
			record->index = recordCount_++;
			record->frame = a_frame;
			record->tick = tick_;
			record->denoised = false;
			record->ms = QpcToMs(Qpc() - startQpc_);
			capturedMs_ += static_cast<double>(RE::GetSecondsSinceLastFrame()) * 1000.0;  // (50k)
			record->meta = json::object();
			record->meta["frame_end"] = std::move(a_meta);
			record->traceInfo = json::object();
			record->traceInfo["trace_frame"] = traceFrame_;
			record->traceInfo["traced_this_frame"] = traceFrame_ == a_frame && !traceSources_.empty();
			record->frameEnded = true;
			record->outputsCopied = true;
			inFlight_.push_back(std::move(record));
		}
		if (Enough()) {
			state_ = State::Writing;
			logger::info("[RayTracing] {} capture: {} frames captured, writing", label_, denoisedCount_);
		}
	}

	void Capture::FinalImage(ID3D11Texture2D* a_image, bool a_pq)
	{
		if (!a_image)
			return;
		Record* target = nullptr;
		for (auto& record : inFlight_) {
			if (!record->imagePending)
				continue;
			if (target)
				target->imagePending = false;  // an older frame's image did not come: none
			target = record.get();
		}
		if (!target)
			return;
		target->imagePending = false;
		if (target->index % imageEvery_ != 0)
			return;  // (50p) no image for this record
		D3D11_TEXTURE2D_DESC desc{};
		a_image->GetDesc(&desc);
		Texture& image = target->image;
		image.name = "final";
		image.format = image.viewFormat = desc.Format;
		image.fullWidth = image.width = desc.Width;
		image.fullHeight = image.height = desc.Height;
		image.texelBytes = TexelBytes(desc.Format);
		if (desc.SampleDesc.Count != 1 || image.texelBytes == 0 || !Util::Screenshot::IsSupportedFormat(desc.Format)) {
			image.read = true;
			return;
		}
		image.staging = AcquireStaging(desc);
		if (!image.staging) {
			image.read = true;
			return;
		}
		globals::d3d::context->CopySubresourceRegion(image.staging.get(), 0, 0, 0, 0, a_image, 0, nullptr);
		target->imageTick = tick_;
		target->imagePq = a_pq;
		if (a_pq) {
			const auto levels = HDROutput::GetDisplayLevels();
			if (levels.paperWhiteNits > 0.0f)
				target->paperWhite = levels.paperWhiteNits;
			if (levels.peakNits > 0.0f)
				target->peak = levels.peakNits;
		}
	}

	void Capture::NoteTrace(std::uint32_t a_frame, const void* a_constants, std::uint32_t a_constantBytes, const void* a_sources, std::uint32_t a_sourceBytes,
		json a_info)
	{
		if (!InSession())
			return;
		traceFrame_ = a_frame;
		traceConstants_.assign(static_cast<const std::uint8_t*>(a_constants), static_cast<const std::uint8_t*>(a_constants) + a_constantBytes);
		traceSources_.assign(static_cast<const std::uint8_t*>(a_sources), static_cast<const std::uint8_t*>(a_sources) + a_sourceBytes);
		traceInfo_ = std::move(a_info);
	}

	void Capture::Annotate(std::uint32_t a_frame, const char* a_key, json a_value)
	{
		for (auto it = inFlight_.rbegin(); it != inFlight_.rend(); ++it) {
			if ((*it)->frame == a_frame) {
				(*it)->meta[a_key] = std::move(a_value);
				return;
			}
		}
	}

	void Capture::AttachData(std::uint32_t a_frame, const char* a_name, const char* a_register, DXGI_FORMAT a_format, std::uint32_t a_width,
		std::uint32_t a_height, std::vector<std::uint8_t> a_data)
	{
		// (50i) Data read back elsewhere (the point trace's near-skip record, D3D12): written as one more texture of the record.
		for (auto it = inFlight_.rbegin(); it != inFlight_.rend(); ++it) {
			if ((*it)->frame != a_frame)
				continue;
			Texture texture;
			texture.name = a_name;
			texture.reg = a_register;
			texture.format = texture.viewFormat = a_format;
			texture.width = texture.fullWidth = a_width;
			texture.height = texture.fullHeight = a_height;
			texture.texelBytes = TexelBytes(a_format);
			texture.data = std::move(a_data);
			texture.read = true;
			(*it)->textures.push_back(std::move(texture));
			return;
		}
	}

	void Capture::CopyExtra(ID3D11View* a_view, bool a_uav, const char* a_name, const char* a_register)
	{
		if (state_ != State::Capturing || !current_ || !current_->denoised || !a_view)
			return;
		Texture texture;
		CopyView(a_view, a_name, -1, a_uav, currentWidth_, currentHeight_, texture);  // a failed copy is listed without data
		texture.reg = a_register;
		current_->textures.push_back(std::move(texture));
	}

	void Capture::NoteTag(std::uint32_t a_frame, json a_entry)
	{
		if (!InSession())
			return;
		std::scoped_lock lk(tagMutex_);
		auto& frame = tags_[a_frame];
		if (!frame.is_array())
			frame = json::array();
		// One entry per light (the last call of the frame wins: LightLimitFix, the strict lights and the census may all ask).
		const auto key = a_entry.value("light", std::string());
		for (auto& e : frame)
			if (e.value("light", std::string()) == key) {
				e = std::move(a_entry);
				return;
			}
		frame.push_back(std::move(a_entry));
		while (tags_.size() > 16)
			tags_.erase(tags_.begin());
	}

	std::string Capture::StatusLine() const
	{
		switch (state_.load()) {
		case State::Idle:
			return {};
		case State::Armed:
			return std::format("Armed: close this menu; capturing starts {:.1f} s later (turn the camera then)", delaySeconds_);
		case State::Capturing:
			return durationMs_ > 0.0 ? std::format("Capturing {:.1f} / {:.1f} s ({} frames, cap {})", capturedMs_ / 1000.0, durationMs_ / 1000.0, denoisedCount_, target_) :
			                            std::format("Capturing {} / {} frames", denoisedCount_, target_);
		case State::Writing:
			{
				std::scoped_lock lk(queueMutex_);
				return std::format("Writing: {} of {} frames written", written_.load(), recordCount_);
			}
		case State::Done:
		case State::Failed:
			return doneLine_;
		}
		return {};
	}

	std::filesystem::path Capture::FolderPath() const
	{
		return folder_;
	}
}
