// (54k) src/Utils/ContextCalls.h: every listed slot against the SDK's own vtable struct, no slot listed twice or hooked elsewhere, and the cost of
// a timed call (two TSC reads, the branch) on this machine, with and without the timer on.
// cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\context_calls_test.cpp d3d11.lib
#define CINTERFACE
#define COBJMACROS
#define D3D11_NO_HELPERS
#include <windows.h>
#include <d3d11.h>

#include <cstddef>
#include <cstdio>
#include <intrin.h>
#include <iterator>

#include "Utils/ContextCalls.h"

#define CHECK_SLOT(slot, method, kind) static_assert(offsetof(ID3D11DeviceContextVtbl, method) == (slot) * sizeof(void*), #method);
CS_CONTEXT_CALLS(CHECK_SLOT)

namespace
{
	constexpr int kElsewhere[] = { 12, 13, 14, 15, 20, 21, 39, 40, 41, 42, 46, 47, 48, 111, 29, 50, 51, 52, 53, 54, 57 };
#define SLOT(slot, method, kind) slot,
	constexpr int kSlots[] = { CS_CONTEXT_CALLS(SLOT) };
	volatile bool g_on = false;
	volatile unsigned long long g_ticks = 0;
	ID3D11DeviceContext* g_context = nullptr;
	using SetBuffers = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);
	SetBuffers g_real = nullptr;
	__declspec(noinline) void STDMETHODCALLTYPE Thunk(ID3D11DeviceContext* This, UINT a, UINT b, ID3D11Buffer* const* c)
	{
		if (!g_on || This != g_context)
			return g_real(This, a, b, c);
		const unsigned long long t = __rdtsc();
		g_real(This, a, b, c);
		g_ticks = g_ticks + (__rdtsc() - t);
	}
	double Ns(SetBuffers a_fn, ID3D11DeviceContext* a_context, ID3D11Buffer* const* a_buffers)
	{
		LARGE_INTEGER f, t0, t1;
		QueryPerformanceFrequency(&f);
		double best = 1e9;
		for (int r = 0; r < 20; ++r) {
			QueryPerformanceCounter(&t0);
			for (int i = 0; i < 100000; ++i)
				a_fn(a_context, 0, 1, a_buffers + (i & 1));
			QueryPerformanceCounter(&t1);
			const double ns = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e9 / static_cast<double>(f.QuadPart) / 100000.0;
			best = ns < best ? ns : best;
			ID3D11DeviceContext_Flush(a_context);
		}
		return best;
	}
}

int main()
{
	int bad = 0;
	for (std::size_t i = 0; i < std::size(kSlots); ++i) {
		for (std::size_t k = i + 1; k < std::size(kSlots); ++k)
			bad += kSlots[i] == kSlots[k];
		for (const int e : kElsewhere)
			bad += kSlots[i] == e;
	}
	// Every non-Get slot of ID3D11DeviceContext is in one list or the other: 7 - 71 and 110, 111, 114 (72 - 109 are Get*, 112 / 113 GetType / GetContextFlags, 56 GetResourceMinLOD).
	int missing = 0;
	for (int s = 7; s <= 114; ++s) {
		if (s == 56 || (s >= 72 && s <= 109) || s == 112 || s == 113)
			continue;
		bool found = false;
		for (const int v : kSlots)
			found = found || v == s;
		for (const int v : kElsewhere)
			found = found || v == s;
		if (!found) {
			std::printf("slot %d in neither list\n", s);
			++missing;
		}
	}
	std::printf("%zu slots match the SDK vtable; duplicates %d, missing %d\n", std::size(kSlots), bad, missing);

	ID3D11Device* device = nullptr;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &g_context))) {
		std::puts("no device: cost not measured");
		return bad || missing;
	}
	D3D11_BUFFER_DESC d{ 256, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
	ID3D11Buffer* buffers[2]{};
	for (auto& b : buffers)
		if (FAILED(ID3D11Device_CreateBuffer(device, &d, nullptr, &b)))
			return 1;
	g_real = g_context->lpVtbl->VSSetConstantBuffers;
	const double plain = Ns(g_real, g_context, buffers);
	const double off = Ns(&Thunk, g_context, buffers);
	g_on = true;
	const double on = Ns(&Thunk, g_context, buffers);
	LARGE_INTEGER f, t0, t1;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t0);
	UINT sum = 0;
	for (int i = 0; i < 1000000; ++i) {
		D3D11_RESOURCE_DIMENSION dim;
		ID3D11Buffer_GetType(buffers[i & 1], &dim);
		D3D11_BUFFER_DESC x;
		ID3D11Buffer_GetDesc(buffers[i & 1], &x);
		sum += x.ByteWidth;
	}
	QueryPerformanceCounter(&t1);
	std::printf("VSSetConstantBuffers: plain %.1f ns, hooked and off %.1f ns (+%.1f), timed %.1f ns (+%.1f); GetType + GetDesc per discard map %.1f ns (%u)\n", plain, off,
		off - plain, on, on - plain, static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e3 / static_cast<double>(f.QuadPart), sum & 1);
	return bad || missing;
}
