// The shared estimate's encodings (package\Shaders\Common\RemainderSample.hlsli, LampNormal.hlsli) as the shaders run them, on the software device.
//   cl /std:c++20 /EHsc /O2 /W4 encoding_test.cpp /link d3d11.lib d3dcompiler.lib        encoding_test.exe <package\Shaders>
#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <filesystem>
#include <string>
#include <vector>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

namespace
{
	int g_failed = 0;
	void Check(bool a_ok, const char* a_what, double a_value)
	{
		std::printf("%s %s (%.5g)\n", a_ok ? "ok  " : "FAIL", a_what, a_value);
		g_failed += a_ok ? 0 : 1;
	}
	// Per element: in x, y, z, w -> out[0]: the radius after a byte, the weight ratio after bytes, sampled?, the ratio; out[1]: the normal read back, its
	// spread; out[2]: the encoded radius as a byte, the word's validity, the zero word's validity, 0.
	constexpr const char* kShader = R"(
#include "Common/OctNormal.hlsli"
#include "Common/RemainderSample.hlsli"
#include "Common/LampNormal.hlsli"
StructuredBuffer<float4> In : register(t0);
RWStructuredBuffer<float4> Out : register(u0);
float Byte(float v) { return round(saturate(v) * 255.0) / 255.0; }
[numthreads(64, 1, 1)] void main(uint i : SV_DispatchThreadID)
{
	const float4 a = In[i * 2], b = In[i * 2 + 1];
	float ratio;
	const bool sampled = RemRatio(float2(0.25, b.w), ratio);
	Out[i * 3] = float4(RemDecodeRadius(Byte(RemEncodeRadius(a.x))), RemWeightRatioOf(Byte(RemEncodeWeight(a.y)), Byte(RemEncodeWeight(a.z))), sampled ? 1.0 : 0.0, ratio);
	float3 n = b.xyz / (abs(b.x) + abs(b.y) + abs(b.z));
	float2 o = n.xy;
	if (n.z < 0.0) o = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	float3 m; float s;
	const uint word = LampNormalPack(o, a.w);
	const bool known = LampNormalUnpack(word, m, s);
	Out[i * 3 + 1] = float4(m, s);
	float3 m0; float s0;
	Out[i * 3 + 2] = float4(RemEncodeRadius(a.x) * 255.0, known ? 1.0 : 0.0, LampNormalUnpack(0u, m0, s0) ? 1.0 : 0.0, LampSpreadOf(a.x));
}
)";
	struct Include : ID3DInclude
	{
		std::filesystem::path root;
		std::vector<std::string> texts;
		HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR a_name, LPCVOID, LPCVOID* o_data, UINT* o_size) override
		{
			FILE* f = nullptr;
			if (fopen_s(&f, (root / a_name).string().c_str(), "rb") || !f)
				return E_FAIL;
			std::string t;
			char b[4096];
			for (std::size_t n; (n = std::fread(b, 1, sizeof(b), f)) > 0;)
				t.append(b, n);
			std::fclose(f);
			auto* copy = new char[t.size()];
			std::memcpy(copy, t.data(), t.size());
			*o_data = copy;
			*o_size = static_cast<UINT>(t.size());
			return S_OK;
		}
		HRESULT __stdcall Close(LPCVOID a_data) override
		{
			delete[] static_cast<const char*>(a_data);
			return S_OK;
		}
	};
	struct F4
	{
		float x, y, z, w;
	};
}

int main(int a_argc, char** a_argv)
{
	if (a_argc < 2)
		return 2;
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	Include include;
	include.root = a_argv[1];
	ComPtr<ID3DBlob> code, errors;
	ComPtr<ID3D11ComputeShader> shader;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)) ||
		FAILED(D3DCompile(kShader, std::strlen(kShader), "encoding_test", nullptr, &include, "main", "cs_5_0", D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &code, &errors)) ||
		FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader))) {
		std::printf("FAILED: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "device");
		return 1;
	}
	constexpr std::uint32_t kN = 64 * 1024;
	std::vector<F4> in(kN * 2), out(kN * 3);
	std::uint32_t seed = 1;
	const auto rnd = [&] { return static_cast<float>((seed = seed * 1664525u + 1013904223u) >> 8) / 16777216.0f; };
	for (std::uint32_t i = 0; i < kN; ++i) {
		const float t = static_cast<float>(i) / (kN - 1);
		in[i * 2] = { std::exp2(-6.0f + 13.0f * t), std::exp2(-20.0f + 40.0f * rnd()), std::exp2(-20.0f + 40.0f * rnd()), 2.0f * rnd() };
		in[i * 2 + 1] = { rnd() - 0.5f, rnd() - 0.5f, rnd() - 0.5f, static_cast<float>(i % 256) / 255.0f };
	}
	const auto buffer = [&](const void* a_data, std::uint32_t a_count, UINT a_bind, D3D11_USAGE a_usage, UINT a_cpu) {
		D3D11_BUFFER_DESC d{ a_count * 16u, a_usage, a_bind, a_cpu, a_usage == D3D11_USAGE_STAGING ? 0u : static_cast<UINT>(D3D11_RESOURCE_MISC_BUFFER_STRUCTURED), 16u };
		D3D11_SUBRESOURCE_DATA s{ a_data, 0, 0 };
		ComPtr<ID3D11Buffer> b;
		device->CreateBuffer(&d, a_data ? &s : nullptr, &b);
		return b;
	};
	const auto src = buffer(in.data(), kN * 2, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0), dst = buffer(nullptr, kN * 3, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0),
			   back = buffer(nullptr, kN * 3, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
	ComPtr<ID3D11ShaderResourceView> srv;
	ComPtr<ID3D11UnorderedAccessView> uav;
	device->CreateShaderResourceView(src.Get(), nullptr, &srv);
	device->CreateUnorderedAccessView(dst.Get(), nullptr, &uav);
	context->CSSetShader(shader.Get(), nullptr, 0);
	context->CSSetShaderResources(0, 1, srv.GetAddressOf());
	context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
	context->Dispatch(kN / 64, 1, 1);
	context->CopyResource(back.Get(), dst.Get());
	D3D11_MAPPED_SUBRESOURCE map{};
	if (FAILED(context->Map(back.Get(), 0, D3D11_MAP_READ, 0, &map)))
		return 1;
	std::memcpy(out.data(), map.pData, out.size() * 16);

	double radius = 0, top = 0, weight = 0, angle = 0, spread = 0, wrong = 0, invalid = 0, zero = 0, toksvig = 0;
	for (std::uint32_t i = 0; i < kN; ++i) {
		const auto &a = in[i * 2], &b = in[i * 2 + 1], &o = out[i * 3], &n = out[i * 3 + 1], &q = out[i * 3 + 2];
		radius = std::max(radius, std::abs(static_cast<double>(o.x) / a.x - 1.0));
		top = std::max(top, static_cast<double>(q.x));
		weight = std::max(weight, std::abs(std::log2(static_cast<double>(o.y) / (static_cast<double>(a.y) / a.z))));
		const double l = std::sqrt(static_cast<double>(b.x) * b.x + b.y * b.y + b.z * b.z);
		angle = std::max(angle, std::acos(std::min(1.0, (n.x * b.x + n.y * b.y + n.z * b.z) / l)) * 57.29577951308232);
		spread = std::max(spread, std::abs(static_cast<double>(n.w) - std::max(a.w, 1.0f / 127.5f)));
		const bool sampled = i % 256 >= 16;
		wrong += (o.z > 0.5f) != sampled || o.w != (sampled ? 0.25f : 1.0f);
		invalid += q.y < 0.5f;
		zero += q.z > 0.5f;
		const double len = std::clamp(static_cast<double>(a.x), 0.2, 1.0);
		toksvig = std::max(toksvig, std::abs(q.w - std::sqrt((1.0 - len) / len)));
	}
	Check(radius < 0.019, "an edge radius of 1/64 - 128 units comes back within half a step (1.8 %)", radius);
	Check(top < 254.5, "none is written as `not blocked` (255)", top);
	Check(weight < 0.19, "two groups' weights keep their ratio within one step (log2 48 / 255)", weight);
	Check(wrong == 0, "a sample is a byte y of 16 or more; without one the ratio is 1", wrong);
	Check(angle < 0.07, "a mean normal comes back within 0.07 degrees (12 bits an axis)", angle);
	Check(spread < 0.005, "and its spread within half a step", spread);
	Check(toksvig < 1e-3, "the spread of a mean of length l is sqrt((1 - l) / l)", toksvig);
	Check(invalid == 0 && zero == 0, "a written word always says it is there, 0 that it is not", invalid + zero);
	{
		// What the encoding is for: a fixture of 16 units, its light blocked half way. The former reading knew only the global Light Size (1).
		const double q = 0.5, truth = 16.0 * q / (1.0 - q), former = 0.5 * (2.0 * 1.0 * q / (1.0 - q));
		const auto at = static_cast<std::uint32_t>(std::lround((std::log2(truth) + 6.0) / 13.0 * (kN - 1)));
		Check(std::abs(out[at * 3].x / truth - 1.0) < 0.02 && former < truth / 15.0, "a 16 unit fixture blocked half way: 16 units, where the former reading said 1", out[at * 3].x);
	}
	std::printf("%s\n", g_failed ? "FAILED" : "all passed");
	return g_failed ? 1 : 0;
}
