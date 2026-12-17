#include "Utils/ContextTiming.h"

#include "Globals.h"
#include "Utils/ContextCalls.h"
#include "Utils/EngineTiming.h"
#include "Utils/WorldTiming.h"

#include <format>
#include <intrin.h>
#include <mutex>

namespace Util::ContextTiming
{
	namespace
	{
		bool g_on = false;
		std::uint64_t g_stallTicks = ~0ull;
		double g_msPerTick = 0.0;
		std::uint64_t g_tsc0 = 0;
		std::int64_t g_qpc0 = 0;

		struct Acc
		{
			std::uint64_t ticks[kKinds]{};
			std::uint64_t worldTicks = 0;
			std::uint32_t calls = 0;
			std::uint64_t discardBytes = 0;
			std::uint32_t discards = 0, noOverwrites = 0;
		};
		Acc g_acc;
		// Long calls: rare, so a lock is fine (the loading-screen thread uses the same context while it presents).
		std::mutex g_stallMutex;
		std::uint32_t g_stalls = 0;
		double g_stallMs = 0.0;
		std::string g_stallText;

		std::int64_t Qpc()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}

		std::string Describe(ID3D11Resource* a_resource)
		{
			if (!a_resource)
				return {};
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			a_resource->GetType(&dimension);
			if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
				D3D11_BUFFER_DESC d{};
				static_cast<ID3D11Buffer*>(a_resource)->GetDesc(&d);
				return std::format(" buffer {} B usage {} bind 0x{:X}", d.ByteWidth, static_cast<int>(d.Usage), d.BindFlags);
			}
			if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
				D3D11_TEXTURE2D_DESC d{};
				static_cast<ID3D11Texture2D*>(a_resource)->GetDesc(&d);
				return std::format(" tex2d {}x{}x{} mips {} fmt {} usage {}", d.Width, d.Height, d.ArraySize, d.MipLevels, static_cast<int>(d.Format), static_cast<int>(d.Usage));
			}
			return std::format(" resource dim {}", static_cast<int>(dimension));
		}

		template <class Method>
		struct Signature;
		template <class R, class... Args>
		struct Signature<R (STDMETHODCALLTYPE ID3D11DeviceContext::*)(Args...)>
		{
			template <std::size_t Slot, Kind K>
			struct Hook
			{
				static inline const char* name = "";
				static R STDMETHODCALLTYPE thunk(ID3D11DeviceContext* This, Args... a_args)
				{
					if (!g_on || This != globals::d3d::context)
						return func(This, a_args...);
					struct Timer
					{
						std::uint64_t start = __rdtsc();
						~Timer()
						{
							const std::uint64_t d = __rdtsc() - start;
							g_acc.ticks[static_cast<int>(K)] += d;
							++g_acc.calls;
							if (WorldTiming::g_on)
								g_acc.worldTicks += d;
							if (d >= g_stallTicks)
								NoteCall(name, static_cast<double>(d) * g_msPerTick);
						}
					} timer;
					return func(This, a_args...);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};
		};

		template <std::size_t Slot, Kind K, class Method>
		void HookCall(ID3D11DeviceContext* a_context, const char* a_name)
		{
			using Hook = typename Signature<Method>::template Hook<Slot, K>;
			Hook::name = a_name;
			stl::detour_vfunc<Slot, Hook>(a_context);
		}
	}

	void Install(ID3D11DeviceContext* a_context)
	{
		if (!a_context || g_tsc0)
			return;
		g_qpc0 = Qpc();
		g_tsc0 = __rdtsc();
#define CS_HOOK(slot, method, kind) HookCall<slot, Kind::kind, decltype(&ID3D11DeviceContext::method)>(a_context, #method);
		CS_CONTEXT_CALLS(CS_HOOK)
#undef CS_HOOK
		logger::info("[ContextTiming] D3D11 state, query and command-list call timers installed (run only while a full frame trace records)");
	}

	void SetOn(bool a_on)
	{
		if (a_on && g_tsc0) {
			// The TSC's rate, over the whole session so far.
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			const double ms = static_cast<double>(Qpc() - g_qpc0) * 1000.0 / static_cast<double>(f.QuadPart);
			const std::uint64_t ticks = __rdtsc() - g_tsc0;
			if (ms > 1.0 && ticks > 0) {
				g_msPerTick = ms / static_cast<double>(ticks);
				g_stallTicks = static_cast<std::uint64_t>(kStallMs / g_msPerTick);
			}
		}
		g_on = a_on && g_msPerTick > 0.0;
		g_acc = {};
		std::scoped_lock lock(g_stallMutex);
		g_stalls = 0;
		g_stallMs = 0.0;
		g_stallText.clear();
	}

	bool On() { return g_on; }

	Frame Take()
	{
		Frame f;
		if (!g_on)
			return f;
		f.valid = true;
		for (int i = 0; i < kKinds; ++i)
			f.ms[i] = static_cast<float>(static_cast<double>(g_acc.ticks[i]) * g_msPerTick);
		f.worldMs = static_cast<float>(static_cast<double>(g_acc.worldTicks) * g_msPerTick);
		f.calls = g_acc.calls;
		f.discardBytes = g_acc.discardBytes;
		f.discards = g_acc.discards;
		f.noOverwrites = g_acc.noOverwrites;
		std::scoped_lock lock(g_stallMutex);
		f.stalls = g_stalls;
		f.stallMs = static_cast<float>(g_stallMs);
		f.stallText = g_stallText;
		return f;
	}

	void NoteCall(const char* a_call, double a_ms, ID3D11Resource* a_resource, const char* a_detail)
	{
		if (!g_on || a_ms < kStallMs)
			return;
		std::string place;
		if (!EngineTiming::IsMainThread()) {
			place = "other thread";
		} else {
			if (const auto world = WorldTiming::CurrentPlace(); !world.empty())
				place = world;
			if (const auto pass = EngineTiming::CurrentPassName(); !pass.empty())
				place += std::format("{}pass {}", place.empty() ? "" : " ", pass);
			if (place.empty())
				place = "outside the world render";
		}
		std::string text = std::format("{}{} {:.2f} ms @ {}{} (discarded so far {:.1f} MB)", a_call, a_detail, a_ms, place, Describe(a_resource),
			static_cast<double>(g_acc.discardBytes) / (1024.0 * 1024.0));
		for (char& c : text)
			if (c == ',' || c == ';' || c == '"' || c == '\n')
				c = ' ';
		std::scoped_lock lock(g_stallMutex);
		g_stallMs += a_ms;
		if (++g_stalls <= kMaxStalls)
			g_stallText += (g_stallText.empty() ? "" : "; ") + text;
	}

	void NoteMapType(ID3D11Resource* a_resource, D3D11_MAP a_type)
	{
		if (!g_on)
			return;
		if (a_type == D3D11_MAP_WRITE_NO_OVERWRITE) {
			++g_acc.noOverwrites;
		} else if (a_type == D3D11_MAP_WRITE_DISCARD && a_resource) {
			++g_acc.discards;
			D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
			a_resource->GetType(&dimension);
			if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {  // (textures: counted, their bytes are not)
				D3D11_BUFFER_DESC d{};
				static_cast<ID3D11Buffer*>(a_resource)->GetDesc(&d);
				g_acc.discardBytes += d.ByteWidth;
			}
		}
	}
}
