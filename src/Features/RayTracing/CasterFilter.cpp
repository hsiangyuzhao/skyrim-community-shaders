#include "CasterFilter.h"

#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

namespace RayTracingCasterFilter
{
	namespace
	{
		// Geometry -> number of captures holding it (a cell and its replacement can overlap); (47z) keepable by any of them.
		struct Entry
		{
			std::uint32_t count = 0;
			bool keepable = false;
			bool character = false;  // (53w) a traced character's shape (Keep Characters in the forward cascades)
		};
		ankerl::unordered_dense::map<const RE::BSGeometry*, Entry> g_geometries;
		bool g_latched = false;
		bool g_watch = false;
		bool g_keep = false;  // (47z) Keep Buildings in the Game's Sun Shadow Map, this frame
		bool g_keepCharacters = false;  // (53w) See-through Surfaces: Characters in the Sun Shadow Map, this frame
		bool& g_inSunCascade = detail::inSunCascade;
		float g_rect[4]{};
		std::uint32_t g_skipped = 0;
		std::uint32_t g_skippedLast = 0;
		std::uint32_t g_epoch = 1;  // (45i)

		// (45f) Missed casters: seen once each (the set), handed over a few at a time (the queue).
		constexpr std::size_t kMissedSetLimit = 16384;
		constexpr std::size_t kMissedQueueLimit = 64;
		ankerl::unordered_dense::set<const RE::BSGeometry*> g_missed;
		std::vector<RE::NiPointer<RE::BSGeometry>> g_missedQueue;

		// (47z) The forward cascades: a depth array like the engine's sun cascades (kKeepSlices slices at most), holding only the
		// redirected casters of this frame; merged with the engine's in RayTracing::ForwardShadowMap.
		struct Kept
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			winrt::com_ptr<ID3D11DepthStencilView> dsv[kKeepSlices];
			ID3D11Resource* source = nullptr;  // the engine's cascade texture it was made for (identity only, never dereferenced)
			D3D11_TEXTURE2D_DESC sourceDesc{};
			std::uint32_t slices = 0;
			std::uint32_t clearedFrame[kKeepSlices]{};  // g_frame of the last clear (0 = never)
			std::uint64_t bytes = 0;
		} g_kept;
		bool g_keptFailed = false;  // creation failed once: no more tries until ReleaseKept()
		std::uint32_t g_frame = 1;  // Latch() count
		std::uint32_t g_keptDraws = 0, g_keptDrawsLast = 0;
		std::uint32_t g_redirectFailed = 0, g_redirectFailedLast = 0;
		std::uint32_t g_redirectLost = 0, g_redirectLostLast = 0;  // redirected draws that still landed elsewhere (self-check)
		ID3D11DepthStencilView* g_redirectDsv = nullptr;
		// The bound targets of the redirected draw in progress (restored by EndRedirect).
		ID3D11RenderTargetView* g_savedRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		ID3D11DepthStencilView* g_savedDsv = nullptr;
		UINT g_savedRtvCount = 0;

		void ReleaseSaved();

		// (perf-keptgroup) Switches (SetOptions) and the redirect's state between passes.
		bool g_optGroup = true;
		bool g_optLostFix = true;
		bool g_groupNow = false;         // g_optGroup, latched per frame
		bool g_lostFixNow = false;       // g_optLostFix, latched per frame
		bool& g_inKeptPass = detail::inKeptPass;     // between a true BeginRedirect and its EndRedirect
		bool& g_keptBound = detail::keptBound;      // (group) a kept pass left the forward cascade bound; g_saved* is the engine's target to bind again
		std::uint32_t g_keptSlice = 0;   // slice of the kept pass in progress / bound
		bool g_redirectCharacter = false;  // Decide()'s last kRedirect was a character (53w)
		// Diagnostics: this frame / the last completed frame.
		KeptRunStats g_runStats{}, g_runStatsLast{};
		std::uint32_t g_runLength[kKeepSlices]{};  // consecutive kept passes so far (closed by a pass to the engine's map / the slice end)
		constexpr std::size_t kMaxLostEvents = 8;
		std::vector<LostEvent> g_lostEvents, g_lostEventsLast;
		LostEvent g_beginState{};  // what BeginRedirect saw, for an event noted later in the pass

		int RunBin(std::uint32_t a_length)
		{
			int bin = 0;
			for (std::uint32_t edge = 1; bin < KeptRunStats::kBins - 1 && a_length > edge; edge *= 2)
				++bin;
			return bin;  // 1 -> 0, 2 -> 1, 3-4 -> 2, 5-8 -> 3, 9-16 -> 4, 17-32 -> 5, 33+ -> 6
		}

		void CloseRuns()
		{
			for (std::uint32_t s = 0; s < kKeepSlices; ++s) {
				if (g_runLength[s] > 0)
					++g_runStats.runs[s][RunBin(g_runLength[s])];
				g_runLength[s] = 0;
			}
		}

		void NoteLostEvent(bool a_caught)
		{
			if (g_lostEvents.size() >= kMaxLostEvents)
				return;
			LostEvent e = g_beginState;
			e.caught = a_caught;
			g_lostEvents.push_back(e);
		}

		/// Slice of a single-slice depth view (UINT32_MAX: none / not a plain slice view).
		std::uint32_t SliceOf(ID3D11DepthStencilView* a_dsv)
		{
			if (!a_dsv)
				return UINT32_MAX;
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			a_dsv->GetDesc(&desc);
			if (desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY && desc.Texture2DArray.ArraySize == 1 && desc.Texture2DArray.MipSlice == 0)
				return desc.Texture2DArray.FirstArraySlice;
			if (desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D && desc.Texture2D.MipSlice == 0)
				return 0;
			return UINT32_MAX;
		}

		/// (perf-keptgroup, Lost-Draw Fix) The depth target the engine has set (its shadow state), whether or not it is bound yet:
		/// the engine binds it lazily, at its next draw, when DIRTY_RENDERTARGET is pending.
		struct EngineTarget
		{
			bool valid = false;
			std::uint32_t slice = 0;
			ID3D11Texture2D* texture = nullptr;
			ID3D11DepthStencilView* view = nullptr;          // views[slice]
			ID3D11DepthStencilView* readOnlyView = nullptr;  // readOnlyViews[slice]
			bool pending = false;                            // DIRTY_RENDERTARGET set: not bound yet
		};

		EngineTarget ReadEngineTarget()
		{
			EngineTarget t;
			auto* shadowState = globals::game::shadowState;
			auto* renderer = globals::game::renderer;
			if (!shadowState || !renderer)
				return t;
			GET_INSTANCE_MEMBER(depthStencil, shadowState)
			GET_INSTANCE_MEMBER(depthStencilSlice, shadowState)
			if (static_cast<int>(depthStencil) != RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM || depthStencilSlice >= 8)
				return t;
			const auto& data = renderer->GetDepthStencilData().depthStencils[depthStencil];
			t.slice = depthStencilSlice;
			t.texture = data.texture;
			t.view = data.views[depthStencilSlice];
			t.readOnlyView = data.readOnlyViews[depthStencilSlice];
			t.pending = globals::game::stateUpdateFlags && globals::game::stateUpdateFlags->any(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
			t.valid = t.texture && t.view;
			return t;
		}

		/// Binds the saved (engine) targets again and forgets them; the end of a kept pass (no grouping) or of a run (grouping).
		void RestoreSaved(ID3D11DeviceContext* a_context)
		{
			a_context->OMSetRenderTargets(g_savedRtvCount, g_savedRtv, g_savedDsv);
			++g_runStats.switches;
			ReleaseSaved();
			g_keptBound = false;
		}

		/// (group) A run of kept passes ends: the engine's target is bound again, unless the engine has already bound one of its own
		/// (then that one stays: it is what the engine believes is bound).
		void EndRun(ID3D11DeviceContext* a_context)
		{
			if (!g_keptBound)
				return;
			ID3D11DepthStencilView* bound = nullptr;
			a_context->OMGetRenderTargets(0, nullptr, &bound);
			const bool stillKept = bound == g_kept.dsv[g_keptSlice].get();
			if (bound)
				bound->Release();
			if (stillKept) {
				RestoreSaved(a_context);
			} else {
				ReleaseSaved();
				g_keptBound = false;
			}
		}

		bool InsideRect(const RE::NiBound& a_bound)
		{
			return a_bound.center.x - a_bound.radius >= g_rect[0] && a_bound.center.y - a_bound.radius >= g_rect[1] &&
			       a_bound.center.x + a_bound.radius <= g_rect[2] && a_bound.center.y + a_bound.radius <= g_rect[3];
		}

		void NoteMissed(RE::BSGeometry* a_geometry)
		{
			const auto& b = a_geometry->worldBound;
			// A full queue leaves the geometry unmarked: it is noted again on a later frame.
			if (!(b.radius >= kMissedMinRadius) || !InsideRect(b) || g_missed.size() >= kMissedSetLimit || g_missedQueue.size() >= kMissedQueueLimit)
				return;
			if (!g_missed.insert(a_geometry).second)
				return;
			g_missedQueue.emplace_back(a_geometry);
		}

		void ReleaseSaved()
		{
			for (UINT i = 0; i < g_savedRtvCount; ++i) {
				if (g_savedRtv[i])
					g_savedRtv[i]->Release();
				g_savedRtv[i] = nullptr;
			}
			g_savedRtvCount = 0;
			if (g_savedDsv)
				g_savedDsv->Release();
			g_savedDsv = nullptr;
		}

		/// The forward cascades for the engine's cascade texture a_source (DSV a_template's format); created on first use / a change.
		bool EnsureKept(ID3D11Resource* a_source, ID3D11DepthStencilView* a_template)
		{
			winrt::com_ptr<ID3D11Texture2D> source;
			if (FAILED(a_source->QueryInterface(IID_PPV_ARGS(source.put()))))
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			source->GetDesc(&desc);
			if (g_kept.texture && g_kept.source == a_source && g_kept.sourceDesc.Width == desc.Width && g_kept.sourceDesc.Height == desc.Height &&
				g_kept.sourceDesc.ArraySize == desc.ArraySize && g_kept.sourceDesc.Format == desc.Format)
				return true;
			if (g_keptFailed)
				return false;
			ReleaseKept();
			D3D11_DEPTH_STENCIL_VIEW_DESC dsvTemplate{};
			a_template->GetDesc(&dsvTemplate);
			D3D11_TEXTURE2D_DESC keptDesc = desc;
			keptDesc.ArraySize = std::min<UINT>(desc.ArraySize, kKeepSlices);
			keptDesc.MipLevels = 1;
			keptDesc.Usage = D3D11_USAGE_DEFAULT;
			keptDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
			keptDesc.CPUAccessFlags = 0;
			keptDesc.MiscFlags = 0;
			keptDesc.SampleDesc = { 1, 0 };
			// The SRV format of the depth format (the merge reads depth only).
			DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
			switch (dsvTemplate.Format) {
			case DXGI_FORMAT_D32_FLOAT:
				srvFormat = DXGI_FORMAT_R32_FLOAT;
				break;
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
				srvFormat = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
				break;
			case DXGI_FORMAT_D16_UNORM:
				srvFormat = DXGI_FORMAT_R16_UNORM;
				break;
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
				srvFormat = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
				break;
			default:
				break;
			}
			auto* device = globals::d3d::device;
			HRESULT hr = srvFormat == DXGI_FORMAT_UNKNOWN ? E_INVALIDARG : device->CreateTexture2D(&keptDesc, nullptr, g_kept.texture.put());
			if (SUCCEEDED(hr)) {
				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = srvFormat;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
				srvDesc.Texture2DArray.MipLevels = 1;
				srvDesc.Texture2DArray.ArraySize = keptDesc.ArraySize;
				hr = device->CreateShaderResourceView(g_kept.texture.get(), &srvDesc, g_kept.srv.put());
			}
			for (UINT s = 0; SUCCEEDED(hr) && s < keptDesc.ArraySize; ++s) {
				D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
				dsvDesc.Format = dsvTemplate.Format;
				dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
				dsvDesc.Texture2DArray.FirstArraySlice = s;
				dsvDesc.Texture2DArray.ArraySize = 1;
				hr = device->CreateDepthStencilView(g_kept.texture.get(), &dsvDesc, g_kept.dsv[s].put());
			}
			if (FAILED(hr)) {
				logger::warn("[RayTracing] Keep Buildings in the Game's Sun Shadow Map: could not create its cascades ({}x{}, depth format {}, hr {:08X}); "
							 "those casters stay out of the shadow map (as 47y)",
					desc.Width, desc.Height, static_cast<int>(dsvTemplate.Format), static_cast<std::uint32_t>(hr));
				ReleaseKept();
				g_keptFailed = true;
				return false;
			}
			Util::SetResourceName(g_kept.texture.get(), "RayTracing Kept Sun Casters");
			g_kept.source = a_source;
			g_kept.sourceDesc = desc;
			g_kept.slices = keptDesc.ArraySize;
			std::uint32_t texelBytes = 4;
			if (dsvTemplate.Format == DXGI_FORMAT_D16_UNORM)
				texelBytes = 2;
			else if (dsvTemplate.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
				texelBytes = 8;
			g_kept.bytes = static_cast<std::uint64_t>(desc.Width) * desc.Height * keptDesc.ArraySize * texelBytes;
			logger::info("[RayTracing] Keep Buildings in the Game's Sun Shadow Map: {}x{} x {} slices ({:.1f} MB)", desc.Width, desc.Height,
				keptDesc.ArraySize, static_cast<double>(g_kept.bytes) / (1024.0 * 1024.0));
			return true;
		}
	}

	void Latch(bool a_active, const float a_rectMinMax[4], bool a_watch, bool a_keep, bool a_keepCharacters)
	{
		g_skippedLast = g_skipped;
		g_skipped = 0;
		g_keptDrawsLast = g_keptDraws;
		g_keptDraws = 0;
		g_redirectFailedLast = g_redirectFailed;
		g_redirectFailed = 0;
		g_redirectLostLast = g_redirectLost;
		g_redirectLost = 0;
		// (perf-keptgroup) Nothing of a redirect outlives the frame's shadow maps (the cascade bracket ends every run).
		if (g_keptBound)
			EndRun(globals::d3d::context);
		g_inKeptPass = false;
		CloseRuns();
		g_runStatsLast = g_runStats;
		g_runStats = {};
		g_lostEventsLast.swap(g_lostEvents);
		g_lostEvents.clear();
		g_groupNow = g_optGroup;
		g_lostFixNow = g_optLostFix;
		if (++g_frame == 0)
			g_frame = 1;
		g_latched = a_active && !g_geometries.empty();
		g_watch = a_watch;
		g_keep = g_latched && a_keep;
		g_keepCharacters = g_latched && a_keepCharacters;
		if (a_rectMinMax)
			std::copy_n(a_rectMinMax, 4, g_rect);
	}

	bool IsLatched() { return g_latched; }

	void SetInSunCascade(bool a_inside)
	{
		// (perf-keptgroup) A cascade's start and end close any run of kept passes: the engine's target is bound again before the
		// engine goes on (its own state says that target is bound).
		if (g_keptBound)
			EndRun(globals::d3d::context);
		CloseRuns();
		g_inSunCascade = a_inside;
	}

	void SetOptions(bool a_group, bool a_lostFix)
	{
		g_optGroup = a_group;
		g_optLostFix = a_lostFix;
	}

	void BeforeEnginePassSlow()
	{
		// A pass drawn into the engine's map ends the run of kept passes (diagnostics in every mode; the switch back with grouping).
		CloseRuns();
		if (g_keptBound)
			EndRun(globals::d3d::context);
	}

	void OnDrawSlow(ID3D11DeviceContext* a_context)
	{
		if (g_inKeptPass && !g_lostFixNow)
			return;  // without the fix nothing is done inside a kept pass (53az)
		ID3D11DepthStencilView* bound = nullptr;
		a_context->OMGetRenderTargets(0, nullptr, &bound);
		auto* kept = g_kept.dsv[g_keptSlice].get();
		if (g_inKeptPass) {
			// The engine applied a render-target change of its own inside the kept pass (DIRTY_RENDERTARGET was pending, or it set a
			// target mid-pass). With the Lost-Draw Fix that target becomes the one to restore, and the draw still goes where it belongs.
			if (bound != kept && g_lostFixNow) {
				ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
				ID3D11DepthStencilView* dsv = nullptr;
				a_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
				ReleaseSaved();
				for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
					if ((g_savedRtv[i] = rtv[i]) != nullptr)
						g_savedRtvCount = i + 1;
				g_savedDsv = dsv;
				a_context->OMSetRenderTargets(g_savedRtvCount, g_savedRtv, kept);
				++g_runStats.switches;
				++g_runStats.engineRebinds;
				NoteLostEvent(true);
			}
		} else if (bound != kept) {
			// (group) The engine bound its own target since the last kept pass: that one stays.
			ReleaseSaved();
			g_keptBound = false;
		} else {
			// (group) A draw outside any pass while the forward cascade is still bound: the engine's target first.
			RestoreSaved(a_context);
		}
		if (bound)
			bound->Release();
	}

	Decision Decide(const RE::BSRenderPass* a_pass)
	{
		if (!g_inSunCascade || !a_pass || !a_pass->geometry || (!g_latched && !g_watch))
			return Decision::kDraw;
		const auto it = g_geometries.find(a_pass->geometry);
		if (it == g_geometries.end()) {
			if (g_watch)
				NoteMissed(a_pass->geometry);
			return Decision::kDraw;
		}
		if (!g_latched)
			return Decision::kDraw;
		// (45e) The live bound: objects that move (doors, items) are tested where they are now.
		// Whole bound inside the rect: its shadow on anything nearby is traced, not blended.
		const auto& bound = a_pass->geometry->worldBound;
		if (!InsideRect(bound))
			return Decision::kDraw;
		// (53w) A traced character: kept for the forward readers too (any size: a head, an arm), so hair, eyes, glass, water, particles and fog
		// get its sun shadow from the forward cascades; the engine's own cascades (its mask, every opaque surface) stay without it.
		if (g_keepCharacters && it->second.character) {
			g_redirectCharacter = true;  // (perf-keptgroup) diagnostics
			return Decision::kRedirect;
		}
		// (47z) Kept for the forward readers (drawn into the forward cascades, not the engine's).
		if (g_keep && it->second.keepable && bound.radius >= kKeepMinRadius) {
			g_redirectCharacter = false;
			return Decision::kRedirect;
		}
		++g_skipped;
		return Decision::kSkip;
	}

	bool BeginRedirect()
	{
		auto* context = globals::d3d::context;
		// (perf-keptgroup) What the engine has set as its depth target: diagnostics in every mode, the slice with the Lost-Draw Fix.
		const EngineTarget engine = ReadEngineTarget();
		// (perf-keptgroup, group) The previous kept pass left this slice's forward cascade bound and nothing has drawn to the engine's
		// map since (BeforeEnginePass / OnDraw / the cascade bracket end every run): this pass draws into it with no switch at all.
		if (g_keptBound) {
			const std::uint32_t slice = g_lostFixNow && engine.valid ? engine.slice : g_keptSlice;
			ID3D11DepthStencilView* bound = nullptr;
			context->OMGetRenderTargets(0, nullptr, &bound);
			const bool reuse = slice == g_keptSlice && bound == g_kept.dsv[g_keptSlice].get();
			if (bound)
				bound->Release();
			if (reuse) {
				g_keptBound = false;
				g_inKeptPass = true;
				g_redirectDsv = g_kept.dsv[g_keptSlice].get();
				// Diagnostics of this pass: the bound target is our own forward cascade (not another target, so not counted in staleBound).
				g_beginState = LostEvent{ engine.valid ? static_cast<std::int32_t>(engine.slice) : -1, static_cast<std::int32_t>(g_keptSlice), false,
					g_redirectCharacter, engine.valid && engine.pending, false };
				if (engine.valid && engine.pending)
					++g_runStats.pendingAtBegin;
				return true;
			}
			EndRun(context);
		}

		ReleaseSaved();
		context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, g_savedRtv, &g_savedDsv);
		// Only the bound slots are set again (a larger count would also unbind pixel-shader UAVs bound past them).
		g_savedRtvCount = 0;
		for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
			if (g_savedRtv[i])
				g_savedRtvCount = i + 1;
		}

		// (perf-keptgroup) Diagnostics: the engine's target against the bound one.
		const bool boundIsEngine = engine.valid && g_savedDsv && (g_savedDsv == engine.view || g_savedDsv == engine.readOnlyView);
		const std::uint32_t boundSlice = SliceOf(g_savedDsv);
		g_beginState = LostEvent{ engine.valid ? static_cast<std::int32_t>(engine.slice) : -1, boundSlice == UINT32_MAX ? -1 : static_cast<std::int32_t>(boundSlice),
			boundIsEngine, g_redirectCharacter, engine.valid && engine.pending, false };
		if (engine.valid && engine.pending)
			++g_runStats.pendingAtBegin;
		if (engine.valid && !boundIsEngine)
			++g_runStats.staleBound;

		std::uint32_t slice = UINT32_MAX;
		ID3D11Resource* source = nullptr;
		ID3D11DepthStencilView* format = nullptr;
		winrt::com_ptr<ID3D11Resource> resource;
		if (g_lostFixNow && engine.valid && (boundIsEngine || engine.pending)) {
			// (perf-keptgroup, Lost-Draw Fix) 53az took the slice, the cascade texture and the target to restore from the bound DSV. While
			// the engine's target change is pending (bound at its next draw) that is the previous target: the wrong slice, and a stale
			// target restored over the one the engine binds inside the pass. Here they come from the engine's shadow state, and the target
			// to restore is the bound DSV if it is the engine's, else (pending) the view the engine will bind.
			// Not covered here, so the 53az detection below: a shadow state that is not the sun-cascade target, and a DSV that is not the
			// engine's with nothing pending (someone else bound it, e.g. a plugin substituting the cascade target: it is kept, as in 53az;
			// counted in staleBound). So the fix is never worse than 53az.
			slice = engine.slice;
			source = engine.texture;
			format = engine.view;
			if (!boundIsEngine) {
				if (g_savedDsv)
					g_savedDsv->Release();
				g_savedDsv = engine.view;
				g_savedDsv->AddRef();
			}
		} else if (g_savedDsv) {
			slice = boundSlice;
			g_savedDsv->GetResource(resource.put());
			source = resource.get();
			format = g_savedDsv;
		}
		bool ok = false;
		if (slice < kKeepSlices && source && EnsureKept(source, format) && slice < g_kept.slices) {
			auto* dsv = g_kept.dsv[slice].get();
			if (g_kept.clearedFrame[slice] != g_frame) {
				context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
				g_kept.clearedFrame[slice] = g_frame;
			}
			context->OMSetRenderTargets(g_savedRtvCount, g_savedRtv, dsv);
			++g_runStats.switches;
			g_redirectDsv = dsv;
			g_keptSlice = slice;
			g_inKeptPass = true;
			ok = true;
		}
		if (!ok) {
			ReleaseSaved();
			++g_redirectFailed;
			++g_skipped;
		}
		return ok;
	}

	void EndRedirect()
	{
		auto* context = globals::d3d::context;
		// Self-check: the draw went where it was sent (the engine did not re-bind its own target inside it).
		ID3D11DepthStencilView* bound = nullptr;
		context->OMGetRenderTargets(0, nullptr, &bound);
		const bool lost = bound != g_redirectDsv;
		if (bound)
			bound->Release();
		if (lost) {
			++g_redirectLost;
			NoteLostEvent(false);
		}
		g_inKeptPass = false;
		++g_keptDraws;
		++g_runLength[std::min<std::uint32_t>(g_keptSlice, kKeepSlices - 1)];
		if (lost && g_lostFixNow) {
			// (perf-keptgroup, Lost-Draw Fix) The engine bound a target of its own after the pass's last draw (every draw of the pass
			// was sent to the forward cascade by OnDraw): that target is what the engine believes is bound, so it stays.
			ReleaseSaved();
			return;
		}
		if (g_groupNow && !lost) {
			// (perf-keptgroup, group) The forward cascade stays bound; the engine's target comes back before the next pass or draw that
			// goes to the engine's map, or at the end of the cascade, whichever is first.
			g_keptBound = true;
			return;
		}
		RestoreSaved(context);  // 53az: right after every kept pass
	}

	const KeptRunStats& KeptRunStatsLastFrame() { return g_runStatsLast; }

	std::vector<LostEvent> LostEventsLastFrame() { return g_lostEventsLast; }

	std::string DescribeKeptDraws()
	{
		const auto& s = g_runStatsLast;
		static constexpr const char* kBinNames[KeptRunStats::kBins] = { "1", "2", "3-4", "5-8", "9-16", "17-32", "33+" };
		std::string text = std::format("grouping {}, lost-draw fix {}; {} target switches; runs of consecutive kept passes", g_groupNow ? "on" : "off",
			g_lostFixNow ? "on" : "off", s.switches);
		for (std::uint32_t slice = 0; slice < kKeepSlices; ++slice) {
			text += std::format(" | cascade {}:", slice + 1);
			bool any = false;
			for (int b = 0; b < KeptRunStats::kBins; ++b) {
				if (s.runs[slice][b] == 0)
					continue;
				text += std::format(" {}x{}", s.runs[slice][b], kBinNames[b]);
				any = true;
			}
			if (!any)
				text += " none";
		}
		text += std::format(" | engine target changes inside kept passes: {} caught; kept passes started with a change pending {}, with another target bound {}", s.engineRebinds,
			s.pendingAtBegin, s.staleBound);
		for (const auto& e : g_lostEventsLast)
			text += std::format(" | {} {}: engine slice {}, bound slice {}{}{}", e.caught ? "caught" : "lost", e.character ? "character" : "building",
				e.intendedSlice, e.boundSlice, e.boundIsEngineTarget ? " (engine's)" : " (not the engine's)", e.pending ? ", change pending" : "");
		return text;
	}

	ID3D11ShaderResourceView* KeptCascades(ID3D11ShaderResourceView* a_cascades)
	{
		if (!a_cascades || g_keptDraws == 0 || !g_kept.texture)
			return nullptr;
		winrt::com_ptr<ID3D11Resource> resource;
		a_cascades->GetResource(resource.put());
		if (resource.get() != g_kept.source)
			return nullptr;
		for (std::uint32_t s = 0; s < g_kept.slices; ++s) {
			if (g_kept.clearedFrame[s] != g_frame) {
				globals::d3d::context->ClearDepthStencilView(g_kept.dsv[s].get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
				g_kept.clearedFrame[s] = g_frame;
			}
		}
		return g_kept.srv.get();
	}

	std::uint32_t KeptLastFrame() { return g_keptDrawsLast; }

	std::uint32_t RedirectFailedLastFrame() { return g_redirectFailedLast; }

	std::uint32_t RedirectLostLastFrame() { return g_redirectLostLast; }

	std::uint64_t KeptBytes() { return g_kept.texture ? g_kept.bytes : 0; }

	void ReleaseKept()
	{
		if (g_keptBound && globals::d3d::context)  // (perf-keptgroup) never leave a run tracking a view about to be released
			EndRun(globals::d3d::context);
		g_kept = {};
		g_keptFailed = false;
	}

	void Add(const RE::BSGeometry* a_geometry, bool a_keepable, bool a_character)
	{
		if (a_geometry) {
			auto& entry = g_geometries[a_geometry];
			++entry.count;
			entry.keepable = entry.keepable || a_keepable;
			entry.character = entry.character || a_character;
		}
	}

	void Remove(const RE::BSGeometry* a_geometry)
	{
		const auto it = g_geometries.find(a_geometry);
		if (it != g_geometries.end() && --it->second.count == 0)
			g_geometries.erase(it);
	}

	void Clear()
	{
		g_geometries.clear();
		++g_epoch;
		g_latched = false;
		g_watch = false;
		g_keepCharacters = false;
		g_keep = false;
		g_missedQueue.clear();
	}

	std::uint32_t Epoch() { return g_epoch; }

	std::uint32_t RegisteredCount() { return static_cast<std::uint32_t>(g_geometries.size()); }

	std::uint32_t SkippedLastFrame() { return g_skippedLast; }

	std::uint32_t MissedCount() { return static_cast<std::uint32_t>(g_missed.size()); }

	std::vector<RE::NiPointer<RE::BSGeometry>> TakeMissed()
	{
		std::vector<RE::NiPointer<RE::BSGeometry>> out;
		out.swap(g_missedQueue);
		return out;
	}

	void ForgetMissed(const RE::BSGeometry* a_geometry)
	{
		g_missed.erase(a_geometry);
	}

	void ResetMissed()
	{
		g_missed.clear();
		g_missedQueue.clear();
	}
}
