// lampnormal <capture> <AONormalPrepCS RT_LAMP_NORMAL .cso> <out.u32> [runs to time]: the lamps' shading normal (Common/LampNormal.hlsli) of a capture, made by the shipped
// shader on the graphics card from what the game had before its trace: this frame's prepass depth, last frame's DepthMask, G-buffer normals and motion
// vectors, and both cameras. Written tightly, render width x height; the replay puts it into the Backend's LampNormal texture.
// Last frame's view rotation is this frame's (camera.json does not keep it): right for a camera that does not turn between the two, checked by the
// view-projections, else refused.
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

using Microsoft::WRL::ComPtr;
using nlohmann::json;
namespace fs = std::filesystem;
namespace
{
	[[noreturn]] void Fail(const std::string& a_why)
	{
		std::printf("lampnormal: FAILED: %s\n", a_why.c_str());
		std::exit(1);
	}
	std::vector<std::uint8_t> Bytes(const fs::path& a_p)
	{
		std::ifstream in(a_p, std::ios::binary | std::ios::ate);
		if (!in)
			Fail(a_p.string() + " missing");
		std::vector<std::uint8_t> v(static_cast<std::size_t>(in.tellg()));
		in.seekg(0);
		in.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(v.size()));
		return v;
	}
	json Json(const fs::path& a_p)
	{
		std::ifstream in(a_p);
		auto j = json::parse(in, nullptr, false);
		if (!j.is_object())
			Fail(a_p.string() + " unreadable");
		return j;
	}
	using M = std::array<double, 16>;
	M Mat(const json& a_j)
	{
		M m;
		for (int i = 0; i < 16; ++i)
			m[i] = a_j[i].get<double>();
		return m;
	}
	M Inverse(const M& a_m)
	{
		double a[4][8]{};
		for (int r = 0; r < 4; ++r) {
			for (int c = 0; c < 4; ++c)
				a[r][c] = a_m[r * 4 + c];
			a[r][4 + r] = 1.0;
		}
		for (int c = 0; c < 4; ++c) {
			int p = c;
			for (int r = c; r < 4; ++r)
				if (std::fabs(a[r][c]) > std::fabs(a[p][c]))
					p = r;
			std::swap_ranges(a[p], a[p] + 8, a[c]);
			const double d = a[c][c];
			if (!(std::fabs(d) > 1e-300))
				Fail("singular camera matrix");
			for (double& v : a[c])
				v /= d;
			for (int r = 0; r < 4; ++r)
				if (r != c) {
					const double f = a[r][c];
					for (int k = 0; k < 8; ++k)
						a[r][k] -= f * a[c][k];
				}
		}
		M o;
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c)
				o[r * 4 + c] = a[r][4 + c];
		return o;
	}
	void Put(float (&o)[16], const M& a_m)
	{
		for (int i = 0; i < 16; ++i)
			o[i] = static_cast<float>(a_m[i]);
	}
	struct Constants  // RayTracing.cpp AONormalConstants
	{
		float inv[16], prev[16], prevInv[16], prevView[16];
		float delta[4], size[4];
		std::uint32_t flags[4];
		float skipRect[4], skipFade[4], reflect[4];
		std::uint32_t reflectFlags[4];
	};
}

int main(int a_argc, char** a_argv)
{
	if (a_argc < 4) {
		std::printf("usage: lampnormal <capture> <cso> <out.u32>\n");
		return 2;
	}
	const fs::path cap = a_argv[1];
	const json cam = Json(cap / "camera.json"), targets = Json(cap / "screen" / "prepass" / "targets.json"), mask = Json(cap / "ao_prev" / "depthmask_last_frame.json");
	std::map<std::string, json> tex;
	for (const auto& t : targets["targets"])
		tex[t.value("file", "")] = t;
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)))
		Fail("no D3D11 device");
	std::uint32_t W = 0, H = 0;
	const auto load = [&](const std::string& a_file, const json& a_t, DXGI_FORMAT a_format, bool a_depth) {
		auto bytes = Bytes(cap / a_file);
		const auto w = a_t["width"].get<std::uint32_t>(), h = a_t["height"].get<std::uint32_t>();
		std::uint32_t row = w * 4;
		if (a_t.contains("subresources") && !a_t["subresources"].empty())
			row = a_t["subresources"][0].value("rowBytes", row);
		if (bytes.size() < static_cast<std::size_t>(row) * h)
			Fail(a_file + ": too short");
		if (a_depth && a_t.value("formatName", "").rfind("R24G8", 0) == 0)
			for (std::size_t i = 0; i + 4 <= bytes.size(); i += 4) {
				std::uint32_t v;
				std::memcpy(&v, &bytes[i], 4);
				const float f = static_cast<float>(v & 0xFFFFFFu) / 16777215.0f;
				std::memcpy(&bytes[i], &f, 4);
			}
		D3D11_TEXTURE2D_DESC d{ w, h, 1, 1, a_format, { 1, 0 }, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		D3D11_SUBRESOURCE_DATA s{ bytes.data(), row, 0 };
		ComPtr<ID3D11Texture2D> t;
		ComPtr<ID3D11ShaderResourceView> v;
		if (FAILED(device->CreateTexture2D(&d, &s, &t)) || FAILED(device->CreateShaderResourceView(t.Get(), nullptr, &v)))
			Fail(a_file + ": texture");
		return v;
	};
	const std::string base = "screen/prepass/";
	const auto& depthT = tex.at(base + "depth.bin");
	W = depthT["width"].get<std::uint32_t>();
	H = depthT["height"].get<std::uint32_t>();
	const auto depth = load(base + "depth.bin", depthT, DXGI_FORMAT_R32_FLOAT, true);
	const auto prevDepth = load("ao_prev/depthmask_last_frame.bin", mask, DXGI_FORMAT_R32_FLOAT, false);
	const auto normal = load(base + "normals_last_frame.bin", tex.at(base + "normals_last_frame.bin"), static_cast<DXGI_FORMAT>(tex.at(base + "normals_last_frame.bin")["format"].get<int>()), false);
	const auto motion = load(base + "motion_vectors_last_frame.bin", tex.at(base + "motion_vectors_last_frame.bin"),
		static_cast<DXGI_FORMAT>(tex.at(base + "motion_vectors_last_frame.bin")["format"].get<int>()), false);

	const auto& last = cam["motionFrameRing"].back();
	const M now = Mat(cam["viewProjInverse"]), prevInv = Mat(last["invViewProj"]);
	Constants cb{};
	Put(cb.inv, now);
	Put(cb.prevInv, prevInv);
	Put(cb.prev, Inverse(prevInv));
	Put(cb.prevView, Mat(cam["viewInverse"]));
	{
		const M a = Mat(cam["viewProjUnjittered"]), b = Mat(last["viewProjUnjittered"]);
		double turn = 0.0;
		for (int i = 0; i < 12; ++i)
			if (i % 4 != 3)
				turn = std::max(turn, std::fabs(a[i] - b[i]));
		if (turn > 0.002)
			Fail("the camera turned between the two frames (" + std::to_string(turn) + ")");
	}
	for (int i = 0; i < 3; ++i)
		cb.delta[i] = static_cast<float>(cam["posAdjust"][i].get<double>() - last["camera"][i].get<double>());
	cb.size[0] = static_cast<float>(W);
	cb.size[1] = static_cast<float>(H);
	cb.size[2] = 1.0f / static_cast<float>(W);
	cb.size[3] = 1.0f / static_cast<float>(H);
	ComPtr<ID3D11Buffer> buffer;
	{
		D3D11_BUFFER_DESC d{ (sizeof(cb) + 15u) & ~15u, D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
		D3D11_SUBRESOURCE_DATA s{ &cb, 0, 0 };
		if (FAILED(device->CreateBuffer(&d, &s, &buffer)))
			Fail("constants");
	}
	const auto code = Bytes(a_argv[2]);
	ComPtr<ID3D11ComputeShader> shader;
	if (FAILED(device->CreateComputeShader(code.data(), code.size(), nullptr, &shader)))
		Fail("the shader");
	D3D11_TEXTURE2D_DESC od{ W, H, 1, 1, DXGI_FORMAT_R32_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0 };
	ComPtr<ID3D11Texture2D> out, read;
	ComPtr<ID3D11UnorderedAccessView> uav;
	if (FAILED(device->CreateTexture2D(&od, nullptr, &out)) || FAILED(device->CreateUnorderedAccessView(out.Get(), nullptr, &uav)))
		Fail("the output");
	od.Usage = D3D11_USAGE_STAGING;
	od.BindFlags = 0;
	od.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(device->CreateTexture2D(&od, nullptr, &read)))
		Fail("the read-back");
	ID3D11ShaderResourceView* srvs[4] = { depth.Get(), prevDepth.Get(), normal.Get(), motion.Get() };
	context->CSSetConstantBuffers(0, 1, buffer.GetAddressOf());
	context->CSSetShaderResources(0, 4, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
	context->CSSetShader(shader.Get(), nullptr, 0);
	context->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
	if (a_argc > 4) {  // the pass's own time: <runs> of it back to back, the first third left out
		const int runs = std::max(std::atoi(a_argv[4]), 3);
		D3D11_QUERY_DESC stamp{ D3D11_QUERY_TIMESTAMP, 0 }, clock{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
		std::vector<ComPtr<ID3D11Query>> stamps(static_cast<std::size_t>(runs) + 1);
		ComPtr<ID3D11Query> disjoint;
		device->CreateQuery(&clock, &disjoint);
		for (auto& q : stamps)
			device->CreateQuery(&stamp, &q);
		context->Begin(disjoint.Get());
		context->End(stamps[0].Get());
		for (int k = 0; k < runs; ++k) {
			context->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
			context->End(stamps[static_cast<std::size_t>(k) + 1].Get());
		}
		context->End(disjoint.Get());
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d{};
		while (context->GetData(disjoint.Get(), &d, sizeof(d), 0) == S_FALSE) {
		}
		std::vector<double> ms;
		std::uint64_t before = 0;
		for (int k = 0; k <= runs; ++k) {
			std::uint64_t at = 0;
			while (context->GetData(stamps[static_cast<std::size_t>(k)].Get(), &at, sizeof(at), 0) == S_FALSE) {
			}
			if (k > runs / 3)
				ms.push_back(static_cast<double>(at - before) * 1000.0 / static_cast<double>(d.Frequency));
			before = at;
		}
		std::sort(ms.begin(), ms.end());
		std::printf("lampnormal: %.4f ms (median of %zu%s)\n", ms[ms.size() / 2], ms.size(), d.Disjoint ? ", the clock changed" : "");
	}
	context->CopyResource(read.Get(), out.Get());
	D3D11_MAPPED_SUBRESOURCE map{};
	if (FAILED(context->Map(read.Get(), 0, D3D11_MAP_READ, 0, &map)))
		Fail("the read-back");
	std::ofstream file(a_argv[3], std::ios::binary);
	std::size_t none = 0;
	double spread = 0.0;
	for (std::uint32_t y = 0; y < H; ++y) {
		const auto* row = reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(map.pData) + static_cast<std::size_t>(map.RowPitch) * y);
		file.write(reinterpret_cast<const char*>(row), static_cast<std::streamsize>(W) * 4);
		for (std::uint32_t x = 0; x < W; ++x) {
			none += row[x] == 0u;
			spread += (row[x] >> 24) / 127.5;
		}
	}
	const double n = static_cast<double>(W) * H;
	std::printf("lampnormal: %u x %u, no surface last frame %.3f%% of the pixels (sky included), mean spread %.3f\n", W, H, 100.0 * none / n, spread / std::max(1.0, n - none));
	return file ? 0 : 1;
}
