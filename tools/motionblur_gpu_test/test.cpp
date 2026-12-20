// (54p) motionblur_gpu_test: the motion blur passes on the real driver with synthetic motion vectors, depth and colour
// (contract specs\contracts\motion-blur-render-space.zh.md; the replay tool has no motion blur, so this is the GPU check the contract asks for).
// The shaders are the shipped files, compiled by build.bat with fxc as the plugin compiles them (cs_5_0, /O3 /Ges, no defines); the constants
// come from the plugin's own headers (RenderSpace.h, MotionBlurParams.h); the dispatch sequence mirrors MotionBlur::Draw / DrawRework.
//
//   T1  render scale 1: the original passes ("Camera Motion: All" + "Edge Reconstruction: Original") of this tree against 54o (279104752):
//       every intermediate texture and the output bit-identical (sizes 1920x1080, 3840x2160, 1366x768; all five original lengths (VelocityScale 100 ... 500); 16 and 32 samples).
//   T2  render scale 1: the camera split (motionblur_prep) of this tree against 54o with the camera carried by the player (PlayerDelta =
//       CameraDelta, first person: V2 M2's relative motion is then 54o's rotation exactly): bit-identical without the pre-forward copies; with
//       them, bit-identical outside the depthless band, and inside it the same split up to rounding (the epipolar test now solves the near
//       surface's distance exactly instead of 54o's linear step along the line).
//   T3  render scale 0.5 (DLSS Performance at 4K): every switch combination; the texture outside the render rectangle is NaN (a sentinel):
//       no NaN may reach the output, and blur must be present in all four corners and quadrants. A second motion field moves only the
//       bottom-right screen quadrant: blur must appear there and nowhere else (catches "output pixel reads the wrong screen point").
//       The 54o shaders under the 54o addressing are run on the same input to show what the check catches.
//   T4  (V2 M1/M3) streak lengths of a 1-pixel line under uniform horizontal screen speed, at 40 / 60 / 120 fps (per-frame motion = speed /
//       fps) and exposure times 2 / 8.33 / 16.7 ms, at 4K and 1080p output, render scale 1 and 0.5: measured streak against exposure fraction x
//       per-frame motion (capped), the same streak at every frame rate when no frame clamps (within 5 %), and the 0.5-vs-1.0 equality.
//
// Usage: test.exe <cso folder> [--warp]. Exit 0 = every check holds, 1 = a check failed, 2 = harness failure.
#include "Features/PostProcessing/MotionBlurParams.h"
#include "Features/Upscaling/RenderSpace.h"

#pragma warning(disable: 4324)  // the original passes' constant structs are padded to 16 bytes on purpose (MotionBlur.h)
#include <DirectXPackedVector.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using DirectX::PackedVector::HALF;
using DirectX::PackedVector::XMConvertFloatToHalf;
using DirectX::PackedVector::XMConvertHalfToFloat;
using Microsoft::WRL::ComPtr;

#define CHECK_HR(x)                                                                                                \
	do {                                                                                                           \
		const HRESULT hr_ = (x);                                                                                   \
		if (FAILED(hr_)) {                                                                                         \
			std::printf("HARNESS FAILED 0x%08lx at line %d: %s\n", static_cast<unsigned long>(hr_), __LINE__, #x); \
			std::exit(2);                                                                                          \
		}                                                                                                          \
	} while (0)

namespace
{
	ComPtr<ID3D11Device> g_dev;
	ComPtr<ID3D11DeviceContext> g_ctx;
	std::string g_csoDir;
	int g_failures = 0, g_checks = 0;

	void Check(bool a_ok, const std::string& a_what)
	{
		++g_checks;
		if (!a_ok) {
			++g_failures;
			std::printf("  FAIL: %s\n", a_what.c_str());
		}
	}

	ComPtr<ID3D11ComputeShader> LoadCS(const std::string& a_name)
	{
		std::ifstream f(g_csoDir + "\\" + a_name + ".cso", std::ios::binary);
		if (!f) {
			std::printf("HARNESS: missing %s.cso\n", a_name.c_str());
			std::exit(2);
		}
		std::vector<char> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		ComPtr<ID3D11ComputeShader> cs;
		CHECK_HR(g_dev->CreateComputeShader(bytes.data(), bytes.size(), nullptr, &cs));
		return cs;
	}

	struct Tex
	{
		ComPtr<ID3D11Texture2D> tex;
		ComPtr<ID3D11ShaderResourceView> srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
		uint32_t w = 0, h = 0;
		DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
	};

	uint32_t BytesPerTexel(DXGI_FORMAT a_fmt)
	{
		switch (a_fmt) {
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
			return 8;
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
			return 4;
		default:
			std::exit(2);
		}
	}

	Tex MakeTex(uint32_t a_w, uint32_t a_h, DXGI_FORMAT a_fmt, const void* a_data, bool a_uav)
	{
		Tex t;
		t.w = a_w;
		t.h = a_h;
		t.fmt = a_fmt;
		D3D11_TEXTURE2D_DESC d{};
		d.Width = a_w;
		d.Height = a_h;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = a_fmt;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
		D3D11_SUBRESOURCE_DATA init{ a_data, a_w * BytesPerTexel(a_fmt), 0 };
		CHECK_HR(g_dev->CreateTexture2D(&d, a_data ? &init : nullptr, &t.tex));
		CHECK_HR(g_dev->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv));
		if (a_uav)
			CHECK_HR(g_dev->CreateUnorderedAccessView(t.tex.Get(), nullptr, &t.uav));
		return t;
	}

	std::vector<uint8_t> Read(const Tex& a_t)
	{
		D3D11_TEXTURE2D_DESC d{};
		a_t.tex->GetDesc(&d);
		d.Usage = D3D11_USAGE_STAGING;
		d.BindFlags = 0;
		d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ComPtr<ID3D11Texture2D> staging;
		CHECK_HR(g_dev->CreateTexture2D(&d, nullptr, &staging));
		g_ctx->CopyResource(staging.Get(), a_t.tex.Get());
		D3D11_MAPPED_SUBRESOURCE m{};
		CHECK_HR(g_ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m));
		const uint32_t row = a_t.w * BytesPerTexel(a_t.fmt);
		std::vector<uint8_t> out(static_cast<size_t>(row) * a_t.h);
		for (uint32_t y = 0; y < a_t.h; ++y)
			std::memcpy(out.data() + static_cast<size_t>(y) * row, static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, row);
		g_ctx->Unmap(staging.Get(), 0);
		return out;
	}

	ComPtr<ID3D11Buffer> MakeCB(const void* a_data, uint32_t a_size)
	{
		D3D11_BUFFER_DESC d{};
		d.ByteWidth = (a_size + 15u) & ~15u;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		std::vector<uint8_t> padded(d.ByteWidth, 0);
		std::memcpy(padded.data(), a_data, a_size);
		D3D11_SUBRESOURCE_DATA init{ padded.data(), 0, 0 };
		ComPtr<ID3D11Buffer> b;
		CHECK_HR(g_dev->CreateBuffer(&d, &init, &b));
		return b;
	}

	ComPtr<ID3D11SamplerState> g_linear, g_point;

	void Run(ID3D11ComputeShader* a_cs, std::initializer_list<ID3D11ShaderResourceView*> a_srvs, ID3D11UnorderedAccessView* a_uav, ID3D11Buffer* a_cb0,
		ID3D11Buffer* a_cb1, uint32_t a_x, uint32_t a_y)
	{
		std::vector<ID3D11ShaderResourceView*> srvs(a_srvs);
		g_ctx->CSSetShader(a_cs, nullptr, 0);
		g_ctx->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
		g_ctx->CSSetUnorderedAccessViews(0, 1, &a_uav, nullptr);
		ID3D11Buffer* cbs[2] = { a_cb0, a_cb1 };
		g_ctx->CSSetConstantBuffers(0, 2, cbs);
		ID3D11SamplerState* samplers[2] = { g_linear.Get(), g_point.Get() };
		g_ctx->CSSetSamplers(0, 2, samplers);
		g_ctx->Dispatch(a_x, a_y, 1);
		ID3D11ShaderResourceView* nullSrv[4]{};
		ID3D11UnorderedAccessView* nullUav = nullptr;
		g_ctx->CSSetShaderResources(0, 4, nullSrv);
		g_ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	}

	// ---- The shader sets ----------------------------------------------------------------------------------------------------------
	struct Shaders
	{
		ComPtr<ID3D11ComputeShader> horizontal, vertical, neighbor, blur, prep, tileMax, neighborMax, reconstruct;
	};
	Shaders LoadSet(const std::string& a_prefix)
	{
		Shaders s;
		s.horizontal = LoadCS(a_prefix + "mb_horizontalpass");
		s.vertical = LoadCS(a_prefix + "mb_verticalpass");
		s.neighbor = LoadCS(a_prefix + "mb_neighborpass");
		s.blur = LoadCS(a_prefix + "mb_blurpass");
		s.prep = LoadCS(a_prefix + "mb_prep");
		s.tileMax = LoadCS(a_prefix + "mb_tilemax");
		s.neighborMax = LoadCS(a_prefix + "mb_neighbormax");
		s.reconstruct = LoadCS(a_prefix + "mb_reconstruct");
		return s;
	}

	// The original passes' constants (MotionBlur.h, unchanged since 54o).
	struct alignas(16) BlurCB
	{
		float VelocityScale;
		int32_t SampleCount;
	};
	struct alignas(16) ReductionCB
	{
		float VelocityScale;
	};
	// The 54o rework constants (MotionBlur.h at 279104752), for T2 / T3's 54o runs.
	struct alignas(16) V2Constants54o
	{
		float InvViewProj[16];
		float ViewProjUnjittered[16];
		float PrevViewProjUnjittered[16];
		float CameraDelta[4];
		float Strengths[4];
		float DepthParams[4];
		float OutputSize[2];
		float VelocitySize[2];
		float ShutterFraction;
		float MaxRadiusPx;
		uint32_t SampleCount;
		uint32_t TileSize;
		uint32_t TileCount[2];
		float SoftZ;
		uint32_t Flags;
	};
	static_assert(sizeof(V2Constants54o) == 18 * 16);

	float OldVelocityScale(int a_length)
	{
		const float k[5] = { 100.0f, 200.0f, 300.0f, 400.0f, 500.0f };  // the 54o-era preset table (removed in V2): the original passes now read Settings::VelocityScale
		return k[a_length];
	}

	// ---- The scene ---------------------------------------------------------------------------------------------------------------
	/// Output-size inputs: colour (output), motion vectors / depth (texture = output size, valid in the render rectangle).
	struct Scene
	{
		uint32_t outW = 0, outH = 0, renW = 0, renH = 0;
		Tex color, mv, depth, mvPre, depthPre;
	};

	struct Camera
	{
		float invViewProj[16], viewProj[16], prevViewProj[16], delta[4];
		float playerDelta[4];  ///< (V2 M2) the player's move over the same frame
	};
	Camera IdentityCamera()
	{
		Camera c{};
		for (int i = 0; i < 4; ++i)
			c.invViewProj[i * 5] = c.viewProj[i * 5] = c.prevViewProj[i * 5] = 1.0f;
		return c;
	}

	/// (V2) A perspective world camera (the view-projection of capture fidelity-20261220-155637, as refout m0 used) that turned by a_yaw radians
	/// about world up and stepped by a_step units along x since last frame: the epipolar test needs a real projection (with the identity camera
	/// clip.w is 1 at every depth, an orthographic camera, where "in front by 2 % of the inverse distance" has no meaning).
	Camera PerspectiveCamera(double a_yaw, float a_step)
	{
		const double inv[16] = { 0.6775907278060913, 0.028330251574516296, -0.0, 0.5869099497795105, -0.4949333667755127, 0.0387856587767601, 0.0, 0.803233802318573,
			-3.1473854633645715e-09, 0.4695432782173157, -0.0, -0.1017448827624321, -0.0, -0.0, -0.06666383892297745, 0.06666667014360428 };
		const double vp[16] = { 0.9623662829399109, -0.7029422521591187, -4.439628220609393e-09, 0.0, 0.1271681934595108, 0.17410019040107727, 2.107675075531006, 0.0,
			0.5868015885353088, 0.8033633232116699, -0.10176530480384827, -15.000636100769043, 0.5867766737937927, 0.8033292293548584, -0.10176098346710205, 0.0 };
		const double cs = std::cos(a_yaw), sn = std::sin(a_yaw);
		const double rzT[16] = { cs, sn, 0, 0, -sn, cs, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
		Camera c{};
		for (int r = 0; r < 4; ++r)
			for (int k = 0; k < 4; ++k) {
				double s = 0.0;
				for (int j = 0; j < 4; ++j)
					s += vp[r * 4 + j] * rzT[j * 4 + k];
				c.prevViewProj[r * 4 + k] = static_cast<float>(s);
				c.invViewProj[r * 4 + k] = static_cast<float>(inv[r * 4 + k]);
				c.viewProj[r * 4 + k] = static_cast<float>(vp[r * 4 + k]);
			}
		c.delta[0] = a_step;
		return c;
	}

	struct Settings
	{
		bool split = false, fixed = false;
		int legacyLength = 0;                                     // the original passes' VelocityScale index (100 ... 500) and 54o's shutter preset, for the runs that use them
		float exposureMs = MotionBlurParams::kDefaultExposureMs;  // (V2 M1) this tree's fixed reconstruction
		float frameSeconds = 1.0f / 60.0f;                        // (V2 M3) the real frame time
		int samples = 8;                                          // the menu value (doubled for the shader)
		uint32_t flags = 0;
		float strengths[3] = { 1.0f, 0.0f, 1.0f };
		Camera camera = IdentityCamera();
	};

	const float kDepthParams[4] = { 353840.0f, 15.0f, 353840.0f - 15.0f, 353840.0f * 15.0f };

	struct Result
	{
		std::vector<uint8_t> output, horizontal, vertical, neighbor, prep, tileMax, tileNeighbor;
	};

	/// MotionBlur::Draw / DrawRework of this tree (54p): render space at b1 for every pass.
	Result RunNew(const Shaders& a_s, const Scene& a_sc, const Settings& a_set)
	{
		const auto space = RenderSpace::Compute(static_cast<float>(a_sc.outW), static_cast<float>(a_sc.outH), static_cast<float>(a_sc.renW), static_cast<float>(a_sc.renH),
			a_sc.mv.w, a_sc.mv.h);
		const auto spaceConstants = RenderSpace::MakeShaderConstants(space);
		auto cb1 = MakeCB(&spaceConstants, sizeof(spaceConstants));
		Result r;
		Tex out = MakeTex(a_sc.outW, a_sc.outH, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, true);
		ID3D11ShaderResourceView* velocity = a_sc.mv.srv.Get();
		ID3D11ShaderResourceView* finalDepth = a_sc.depth.srv.Get();  // kMAIN_COPY (scaled) / kMAIN (scale 1): the pre-upscale final depth
		Tex prep, tileMax, tileNeighbor;

		MotionBlurParams::V2Constants cb{};
		std::memcpy(cb.InvViewProj, a_set.camera.invViewProj, sizeof(cb.InvViewProj));
		std::memcpy(cb.ViewProjUnjittered, a_set.camera.viewProj, sizeof(cb.ViewProjUnjittered));
		std::memcpy(cb.PrevViewProjUnjittered, a_set.camera.prevViewProj, sizeof(cb.PrevViewProjUnjittered));
		std::memcpy(cb.CameraDelta, a_set.camera.delta, sizeof(cb.CameraDelta));
		std::memcpy(cb.PlayerDelta, a_set.camera.playerDelta, sizeof(cb.PlayerDelta));
		cb.Strengths[0] = a_set.strengths[0];
		cb.Strengths[1] = a_set.strengths[1];
		cb.Strengths[2] = a_set.strengths[2];
		std::memcpy(cb.DepthParams, kDepthParams, sizeof(cb.DepthParams));
		cb.ReachPerFrameMotion = MotionBlurParams::ReachPerFrameMotion(a_set.exposureMs, a_set.frameSeconds);
		const uint32_t tile = MotionBlurParams::TileSize(a_sc.outW);
		cb.MaxRadiusPx = MotionBlurParams::MaxRadiusPx(a_sc.outW);
		cb.SampleCount = static_cast<uint32_t>((a_set.samples * 2) & ~1);
		cb.TileSize = tile;
		cb.TileCount[0] = (a_sc.outW + tile - 1) / tile;
		cb.TileCount[1] = (a_sc.outH + tile - 1) / tile;
		cb.SoftZ = 1.0f / 0.5625f;
		cb.Flags = a_set.flags;
		auto cb0 = MakeCB(&cb, sizeof(cb));

		if (a_set.split) {
			prep = MakeTex(a_sc.mv.w, a_sc.mv.h, DXGI_FORMAT_R16G16_FLOAT, nullptr, true);
			Run(a_s.prep.Get(), { a_sc.mv.srv.Get(), finalDepth, a_set.flags & 1 ? a_sc.mvPre.srv.Get() : nullptr, a_set.flags & 1 ? a_sc.depthPre.srv.Get() : nullptr },
				prep.uav.Get(), cb0.Get(), cb1.Get(), (space.renderWidth + 7) / 8, (space.renderHeight + 7) / 8);
			velocity = prep.srv.Get();
			r.prep = Read(prep);
		}
		if (a_set.fixed) {
			tileMax = MakeTex(cb.TileCount[0], cb.TileCount[1], DXGI_FORMAT_R16G16_FLOAT, nullptr, true);
			tileNeighbor = MakeTex(cb.TileCount[0], cb.TileCount[1], DXGI_FORMAT_R16G16_FLOAT, nullptr, true);
			Run(a_s.tileMax.Get(), { velocity }, tileMax.uav.Get(), cb0.Get(), cb1.Get(), cb.TileCount[0], cb.TileCount[1]);
			Run(a_s.neighborMax.Get(), { tileMax.srv.Get() }, tileNeighbor.uav.Get(), cb0.Get(), cb1.Get(), (cb.TileCount[0] + 7) / 8, (cb.TileCount[1] + 7) / 8);
			Run(a_s.reconstruct.Get(), { a_sc.color.srv.Get(), velocity, tileNeighbor.srv.Get(), finalDepth }, out.uav.Get(), cb0.Get(), cb1.Get(), (a_sc.outW + 7) / 8,
				(a_sc.outH + 7) / 8);
			r.tileMax = Read(tileMax);
			r.tileNeighbor = Read(tileNeighbor);
		} else {
			const ReductionCB red{ OldVelocityScale(a_set.legacyLength) };
			const BlurCB blur{ OldVelocityScale(a_set.legacyLength), (a_set.samples * 2) & ~1 };
			auto redCB = MakeCB(&red, sizeof(red));
			auto blurCB = MakeCB(&blur, sizeof(blur));
			Tex horizontal = MakeTex(20, a_sc.outH, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, true);
			Tex vertical = MakeTex(20, 20, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, true);
			Tex neighbor = MakeTex(20, 20, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, true);
			Run(a_s.horizontal.Get(), { velocity }, horizontal.uav.Get(), redCB.Get(), cb1.Get(), (20 + 7) / 8, (a_sc.outH + 7) / 8);
			Run(a_s.vertical.Get(), { horizontal.srv.Get() }, vertical.uav.Get(), redCB.Get(), cb1.Get(), (20 + 7) / 8, (20 + 7) / 8);
			Run(a_s.neighbor.Get(), { vertical.srv.Get() }, neighbor.uav.Get(), redCB.Get(), cb1.Get(), (20 + 7) / 8, (20 + 7) / 8);
			// The original blur reads kPOST_ZPREPASS_COPY (pre-upscale, render space).
			Run(a_s.blur.Get(), { a_sc.color.srv.Get(), velocity, neighbor.srv.Get(), a_sc.depthPre.srv.Get() }, out.uav.Get(), blurCB.Get(), cb1.Get(), (a_sc.outW + 7) / 8,
				(a_sc.outH + 7) / 8);
			r.horizontal = Read(horizontal);
			r.vertical = Read(vertical);
			r.neighbor = Read(neighbor);
		}
		r.output = Read(out);
		return r;
	}

	/// MotionBlur::Draw / DrawRework at 54o (279104752): no render space; VelocitySize = the motion-vector texture; the rework's depth is kMAIN.
	Result Run54o(const Shaders& a_s, const Scene& a_sc, const Settings& a_set, const Tex* a_finalDepth54o)
	{
		Result r;
		Tex out = MakeTex(a_sc.outW, a_sc.outH, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, true);
		ID3D11ShaderResourceView* velocity = a_sc.mv.srv.Get();
		ID3D11ShaderResourceView* finalDepth = a_finalDepth54o ? a_finalDepth54o->srv.Get() : a_sc.depth.srv.Get();
		Tex prep, tileMax, tileNeighbor;
		V2Constants54o cb{};
		std::memcpy(cb.InvViewProj, a_set.camera.invViewProj, sizeof(cb.InvViewProj));
		std::memcpy(cb.ViewProjUnjittered, a_set.camera.viewProj, sizeof(cb.ViewProjUnjittered));
		std::memcpy(cb.PrevViewProjUnjittered, a_set.camera.prevViewProj, sizeof(cb.PrevViewProjUnjittered));
		std::memcpy(cb.CameraDelta, a_set.camera.delta, sizeof(cb.CameraDelta));
		cb.Strengths[0] = a_set.strengths[0];
		cb.Strengths[1] = a_set.strengths[1];
		cb.Strengths[2] = a_set.strengths[2];
		std::memcpy(cb.DepthParams, kDepthParams, sizeof(cb.DepthParams));
		cb.OutputSize[0] = static_cast<float>(a_sc.outW);
		cb.OutputSize[1] = static_cast<float>(a_sc.outH);
		cb.VelocitySize[0] = static_cast<float>(a_sc.mv.w);
		cb.VelocitySize[1] = static_cast<float>(a_sc.mv.h);
		const float shutter54o[5] = { 0.25f, 0.375f, 0.5f, 0.75f, 1.0f };
		cb.ShutterFraction = shutter54o[a_set.legacyLength];
		const uint32_t tile = static_cast<uint32_t>(std::clamp(std::round(a_sc.outH * (32.0f / 1080.0f)), 16.0f, 64.0f));
		cb.MaxRadiusPx = static_cast<float>(tile);
		cb.SampleCount = static_cast<uint32_t>((a_set.samples * 2) & ~1);
		cb.TileSize = tile;
		cb.TileCount[0] = (a_sc.outW + tile - 1) / tile;
		cb.TileCount[1] = (a_sc.outH + tile - 1) / tile;
		cb.SoftZ = 1.0f / 0.5625f;
		cb.Flags = a_set.flags;
		auto cb0 = MakeCB(&cb, sizeof(cb));
		if (a_set.split) {
			prep = MakeTex(a_sc.mv.w, a_sc.mv.h, DXGI_FORMAT_R16G16_FLOAT, nullptr, true);
			Run(a_s.prep.Get(), { a_sc.mv.srv.Get(), finalDepth, a_set.flags & 1 ? a_sc.mvPre.srv.Get() : nullptr, a_set.flags & 1 ? a_sc.depthPre.srv.Get() : nullptr },
				prep.uav.Get(), cb0.Get(), nullptr, (a_sc.mv.w + 7) / 8, (a_sc.mv.h + 7) / 8);
			velocity = prep.srv.Get();
			r.prep = Read(prep);
		}
		if (a_set.fixed) {
			tileMax = MakeTex(cb.TileCount[0], cb.TileCount[1], DXGI_FORMAT_R16G16_FLOAT, nullptr, true);
			tileNeighbor = MakeTex(cb.TileCount[0], cb.TileCount[1], DXGI_FORMAT_R16G16_FLOAT, nullptr, true);
			Run(a_s.tileMax.Get(), { velocity }, tileMax.uav.Get(), cb0.Get(), nullptr, cb.TileCount[0], cb.TileCount[1]);
			Run(a_s.neighborMax.Get(), { tileMax.srv.Get() }, tileNeighbor.uav.Get(), cb0.Get(), nullptr, (cb.TileCount[0] + 7) / 8, (cb.TileCount[1] + 7) / 8);
			Run(a_s.reconstruct.Get(), { a_sc.color.srv.Get(), velocity, tileNeighbor.srv.Get(), finalDepth }, out.uav.Get(), cb0.Get(), nullptr, (a_sc.outW + 7) / 8,
				(a_sc.outH + 7) / 8);
		} else {
			const ReductionCB red{ OldVelocityScale(a_set.legacyLength) };
			const BlurCB blur{ OldVelocityScale(a_set.legacyLength), (a_set.samples * 2) & ~1 };
			auto redCB = MakeCB(&red, sizeof(red));
			auto blurCB = MakeCB(&blur, sizeof(blur));
			Tex horizontal = MakeTex(20, a_sc.outH, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, true);
			Tex vertical = MakeTex(20, 20, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, true);
			Tex neighbor = MakeTex(20, 20, DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, true);
			Run(a_s.horizontal.Get(), { velocity }, horizontal.uav.Get(), redCB.Get(), nullptr, (20 + 7) / 8, (a_sc.outH + 7) / 8);
			Run(a_s.vertical.Get(), { horizontal.srv.Get() }, vertical.uav.Get(), redCB.Get(), nullptr, (20 + 7) / 8, (20 + 7) / 8);
			Run(a_s.neighbor.Get(), { vertical.srv.Get() }, neighbor.uav.Get(), redCB.Get(), nullptr, (20 + 7) / 8, (20 + 7) / 8);
			Run(a_s.blur.Get(), { a_sc.color.srv.Get(), velocity, neighbor.srv.Get(), a_sc.depthPre.srv.Get() }, out.uav.Get(), blurCB.Get(), nullptr, (a_sc.outW + 7) / 8,
				(a_sc.outH + 7) / 8);
			r.horizontal = Read(horizontal);
			r.vertical = Read(vertical);
			r.neighbor = Read(neighbor);
		}
		r.output = Read(out);
		return r;
	}

	// ---- Scene builders ----------------------------------------------------------------------------------------------------------
	using MotionField = float (*)(float u, float v, int c);  // screen UV -> UV per frame (c: 0 x, 1 y)

	/// a_motion: screen-space motion; written into the render rectangle of an output-size texture, NaN outside it (sentinel).
	Scene BuildScene(uint32_t a_outW, uint32_t a_outH, float a_scale, const std::vector<HALF>& a_color, MotionField a_motion, float a_depth, bool a_randomDepth,
		std::mt19937* a_rng, bool a_randomMotion)
	{
		Scene s;
		s.outW = a_outW;
		s.outH = a_outH;
		const int rw = static_cast<int>(a_outW * a_scale), rh = static_cast<int>(a_outH * a_scale);  // Upscaling::ConfigureUpscaling
		s.renW = static_cast<uint32_t>(rw);
		s.renH = static_cast<uint32_t>(rh);
		const HALF nanHalf = 0x7E00;
		std::vector<HALF> mv(static_cast<size_t>(a_outW) * a_outH * 2, nanHalf), mvPre;
		std::vector<float> depth(static_cast<size_t>(a_outW) * a_outH, std::nanf("")), depthPre;
		std::uniform_real_distribution<float> mvDist(-0.03f, 0.03f), dDist(0.0f, 1.0f);
		for (uint32_t y = 0; y < s.renH; ++y)
			for (uint32_t x = 0; x < s.renW; ++x) {
				const size_t i = static_cast<size_t>(y) * a_outW + x;
				const float u = (x + 0.5f) / s.renW, v = (y + 0.5f) / s.renH;
				float mx, my;
				if (a_randomMotion) {
					// Blocks of 37 x 23 texels share a vector (real motion fields are piecewise smooth), some blocks still.
					std::mt19937 blockRng(static_cast<uint32_t>((x / 37) * 7919u + (y / 23) * 104729u));
					mx = mvDist(blockRng);
					my = mvDist(blockRng);
					if (((x / 37) + (y / 23)) % 5 == 0)
						mx = my = 0.0f;
				} else {
					mx = a_motion(u, v, 0);
					my = a_motion(u, v, 1);
				}
				mv[i * 2] = XMConvertFloatToHalf(mx);
				mv[i * 2 + 1] = XMConvertFloatToHalf(my);
				depth[i] = a_randomDepth ? dDist(*a_rng) : a_depth;
			}
		// The pre-forward copies: the same as the final ones except a band (a "depthless" effect: motion changed later, depth not).
		mvPre = mv;
		depthPre = depth;
		for (uint32_t y = s.renH / 3; y < s.renH / 2; ++y)
			for (uint32_t x = 0; x < s.renW; ++x) {
				const size_t i = static_cast<size_t>(y) * a_outW + x;
				mvPre[i * 2] = XMConvertFloatToHalf(0.0f);
				if (y % 7 == 0)
					depthPre[i] = 0.99f;  // a surface drawn after the copy
			}
		s.color = MakeTex(a_outW, a_outH, DXGI_FORMAT_R16G16B16A16_FLOAT, a_color.data(), false);
		s.mv = MakeTex(a_outW, a_outH, DXGI_FORMAT_R16G16_FLOAT, mv.data(), false);
		s.mvPre = MakeTex(a_outW, a_outH, DXGI_FORMAT_R16G16_FLOAT, mvPre.data(), false);
		s.depth = MakeTex(a_outW, a_outH, DXGI_FORMAT_R32_FLOAT, depth.data(), false);
		s.depthPre = MakeTex(a_outW, a_outH, DXGI_FORMAT_R32_FLOAT, depthPre.data(), false);
		return s;
	}

	std::vector<HALF> RandomColor(uint32_t a_w, uint32_t a_h, std::mt19937& a_rng)
	{
		std::uniform_real_distribution<float> d(0.0f, 4.0f);
		std::vector<HALF> c(static_cast<size_t>(a_w) * a_h * 4);
		for (size_t i = 0; i < c.size(); ++i)
			c[i] = XMConvertFloatToHalf((i % 4) == 3 ? 1.0f : d(a_rng));
		return c;
	}

	/// High-contrast checker of 4-pixel squares: any blur changes most pixels.
	std::vector<HALF> CheckerColor(uint32_t a_w, uint32_t a_h)
	{
		std::vector<HALF> c(static_cast<size_t>(a_w) * a_h * 4);
		for (uint32_t y = 0; y < a_h; ++y)
			for (uint32_t x = 0; x < a_w; ++x) {
				const float v = (((x / 4) + (y / 4)) & 1) ? 1.0f : 0.0f;
				const size_t i = (static_cast<size_t>(y) * a_w + x) * 4;
				c[i] = c[i + 1] = c[i + 2] = XMConvertFloatToHalf(v);
				c[i + 3] = XMConvertFloatToHalf(1.0f);
			}
		return c;
	}

	float H(const std::vector<uint8_t>& a_bytes, size_t a_index)
	{
		HALF h;
		std::memcpy(&h, a_bytes.data() + a_index * 2, 2);
		return XMConvertHalfToFloat(h);
	}

	bool Same(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, size_t* a_diffs = nullptr)
	{
		if (a.size() != b.size())
			return false;
		size_t n = 0;
		for (size_t i = 0; i < a.size(); ++i)
			n += a[i] != b[i];
		if (a_diffs)
			*a_diffs = n;
		return n == 0;
	}

	// ---- T1 / T2: render scale 1 against 54o ----------------------------------------------------------------------------------------
	void TestNative(const Shaders& a_new, const Shaders& a_old)
	{
		std::printf("\nT1/T2: render scale 1, this tree against 54o (bit-identical)\n");
		std::mt19937 rng(54);
		struct Size
		{
			uint32_t w, h;
		};
		for (const Size sz : { Size{ 1920, 1080 }, Size{ 3840, 2160 }, Size{ 1366, 768 } }) {
			const auto color = RandomColor(sz.w, sz.h, rng);
			Scene sc = BuildScene(sz.w, sz.h, 1.0f, color, nullptr, 0.0f, true, &rng, true);
			int t1 = 0, t1ok = 0, t2 = 0, t2ok = 0;
			for (int length = 0; length < 5; ++length)
				for (int samples : { 8, 16 }) {
					Settings set;
					set.legacyLength = length;
					set.samples = samples;
					const Result a = RunNew(a_new, sc, set), b = Run54o(a_old, sc, set, nullptr);
					size_t diffs = 0;
					const bool ok = Same(a.horizontal, b.horizontal) && Same(a.vertical, b.vertical) && Same(a.neighbor, b.neighbor) && Same(a.output, b.output, &diffs);
					++t1;
					t1ok += ok;
					Check(ok, "T1 original passes, " + std::to_string(sz.w) + "x" + std::to_string(sz.h) + " length " + std::to_string(length) + " samples " +
								  std::to_string(samples) + ": " + std::to_string(diffs) + " output bytes differ");
				}
			// T2: the camera split at scale 1 (54o's prep read kMAIN, as this tree does at scale 1), flags none / pre-forward / both, a rotating camera.
			// (V2 M2) The camera is carried by the player (PlayerDelta = CameraDelta): the motion relative to the player is 54o's rotation.
			for (uint32_t flags : { 0u, 1u, 3u }) {
				Settings set;
				set.split = true;
				set.flags = flags;
				set.camera = PerspectiveCamera(0.004, 5.0f);  // a turn of 0.23 deg and a 5-unit step since last frame (V2: a perspective camera)
				set.camera.playerDelta[0] = 5.0f;             // the step is the player's
				const Result a = RunNew(a_new, sc, set), b = Run54o(a_old, sc, set, nullptr);
				// Outside the depthless band (BuildScene: rows h/3 .. h/2 changed after the pre-forward copy) bit-identical; inside it (flags 1, 3)
				// 54o's linear step along the epipolar line vs this tree's exact solve: the same split up to rounding, so the velocities may differ by
				// a sliver of a pixel, and a texel right at the 2 % in-front threshold may switch side (counted, at most 0.1 % of the band).
				size_t outside = 0, inside = 0, flipped = 0, bandTexels = 0;
				double maxInside = 0.0;
				for (uint32_t y = 0; y < sc.renH; ++y)
					for (uint32_t x = 0; x < sc.renW; ++x) {
						const size_t i = (static_cast<size_t>(y) * sc.mv.w + x) * 2;
						const bool band = y >= sc.renH / 3 && y < sc.renH / 2;
						bandTexels += band;
						const double dx = (H(a.prep, i) - H(b.prep, i)) * sc.outW, dy = (H(a.prep, i + 1) - H(b.prep, i + 1)) * sc.outH;
						const double d = std::hypot(dx, dy);
						const bool differs = std::memcmp(a.prep.data() + i * 2, b.prep.data() + i * 2, 4) != 0;
						if (!band)
							outside += differs;
						else if (differs) {
							++inside;
							if (d > 0.05)
								++flipped;
							else
								maxInside = std::max(maxInside, d);
						}
					}
				const bool ok = outside == 0 && (flags == 0u ? inside == 0 : flipped * 1000 <= bandTexels);
				++t2;
				t2ok += ok;
				Check(ok, "T2 camera split, " + std::to_string(sz.w) + "x" + std::to_string(sz.h) + " flags " + std::to_string(flags) + ": " + std::to_string(outside) +
							  " texels differ outside the depthless band, " + std::to_string(inside) + " inside (" + std::to_string(flipped) + " by more than 0.05 px)");
				std::printf("  %4ux%-4u  T2 flags %u: outside the band %zu differ; inside %zu differ, %zu by > 0.05 px (of %zu), others at most %.4f px\n", sz.w, sz.h,
					flags, outside, inside, flipped, bandTexels, maxInside);
				// The split's output through the original passes ("Rotation Only" + "Original"): identical when the split is.
				if (flags == 0u) {
					const bool ok2 = Same(a.output, b.output);
					++t2;
					t2ok += ok2;
					Check(ok2, "T2 camera split + original passes, " + std::to_string(sz.w) + "x" + std::to_string(sz.h) + " flags " + std::to_string(flags));
				}
			}
			std::printf("  %4ux%-4u  original passes %d/%d bit-identical (horizontal, vertical, neighbour, output); camera split checks %d/%d passed\n", sz.w, sz.h, t1ok,
				t1, t2ok, t2);
		}
	}

	// ---- T3: render scale 0.5, four corners, sentinel ------------------------------------------------------------------------------
	float UniformMotion(float, float, int c) { return c == 0 ? 0.012f : 0.005f; }
	float QuadrantMotion(float u, float v, int c) { return (u >= 0.5f && v >= 0.5f) ? (c == 0 ? 0.012f : 0.005f) : 0.0f; }

	struct Region
	{
		const char* name;
		uint32_t x0, y0, x1, y1;
	};

	/// Share of pixels in the region whose colour changed by more than 0.02, and whether any output is NaN.
	double ChangedShare(const std::vector<uint8_t>& a_out, const std::vector<HALF>& a_in, uint32_t a_w, const Region& a_r)
	{
		size_t changed = 0, n = 0;
		for (uint32_t y = a_r.y0; y < a_r.y1; ++y)
			for (uint32_t x = a_r.x0; x < a_r.x1; ++x) {
				const size_t i = (static_cast<size_t>(y) * a_w + x) * 4;
				changed += std::fabs(H(a_out, i) - XMConvertHalfToFloat(a_in[i])) > 0.02f;
				++n;
			}
		return n ? static_cast<double>(changed) / n : 0.0;
	}
	size_t NaNs(const std::vector<uint8_t>& a_out)
	{
		size_t n = 0;
		for (size_t i = 0; i + 1 < a_out.size(); i += 2) {
			uint16_t h;
			std::memcpy(&h, a_out.data() + i, 2);
			n += (h & 0x7C00) == 0x7C00;  // NaN or infinity
		}
		return n;
	}

	void TestCorners(const Shaders& a_new, const Shaders& a_old)
	{
		std::printf("\nT3: 3840x2160 output, render scale 0.5 (1920x1080 in the top-left of 3840x2160 textures, NaN outside)\n");
		const uint32_t W = 3840, Hh = 2160, m = 256;
		const auto color = CheckerColor(W, Hh);
		const Region corners[] = { { "top-left", 0, 0, m, m }, { "top-right", W - m, 0, W, m }, { "bottom-left", 0, Hh - m, m, Hh }, { "bottom-right", W - m, Hh - m, W, Hh } };
		const Region quadrants[] = { { "TL", 0, 0, W / 2, Hh / 2 }, { "TR", W / 2, 0, W, Hh / 2 }, { "BL", 0, Hh / 2, W / 2, Hh }, { "BR", W / 2, Hh / 2, W, Hh } };
		// Interiors of the quadrants, away from the moving quadrant's edge by more than the longest reach + a tile (for the quadrant field).
		const uint32_t g = 2 * MotionBlurParams::TileSize(W) + 64;
		const Region interiors[] = { { "TL", 0, 0, W / 2 - g, Hh / 2 - g }, { "TR", W / 2 + g, 0, W, Hh / 2 - g }, { "BL", 0, Hh / 2 + g, W / 2 - g, Hh },
			{ "BR", W / 2 + g, Hh / 2 + g, W, Hh } };

		Camera turning = IdentityCamera();  // last frame's view shifted so that a static point moves by UniformMotion: a pure camera turn
		turning.prevViewProj[3] = 2.0f * 0.012f;
		turning.prevViewProj[7] = -2.0f * 0.005f;

		for (const char* tree : { "54p", "54o" }) {
			const bool is54o = tree[1] == '4' && tree[2] == 'o';
			for (int combo = 0; combo < 4; ++combo) {
				Settings set;
				set.split = combo & 1;
				set.fixed = (combo & 2) != 0;
				set.legacyLength = 4;                     // 54o: Very Long (1/2 of a frame)
				set.exposureMs = 0.5f * 1000.0f / 60.0f;  // this tree: the same half frame at 60 fps
				set.camera = turning;
				Scene uniform = BuildScene(W, Hh, 0.5f, color, UniformMotion, 0.5f, false, nullptr, false);
				Scene quadrant = BuildScene(W, Hh, 0.5f, color, QuadrantMotion, 0.5f, false, nullptr, false);
				// 54o read kMAIN for the rework: output-res after UpscaleDepth (valid everywhere).
				std::vector<float> upscaled(static_cast<size_t>(W) * Hh, 0.5f);
				Tex kMain = MakeTex(W, Hh, DXGI_FORMAT_R32_FLOAT, upscaled.data(), false);
				Settings setQ = set;
				setQ.camera = IdentityCamera();  // the quadrant moves by itself (object motion), the camera is still
				const Result ru = is54o ? Run54o(a_old, uniform, set, &kMain) : RunNew(a_new, uniform, set);
				const Result rq = is54o ? Run54o(a_old, quadrant, setQ, &kMain) : RunNew(a_new, quadrant, setQ);
				const char* name[4] = { "All + Original", "Rotation Only + Original", "All + Fixed", "Rotation Only + Fixed" };
				std::printf("  %s %-26s corners blurred:", tree, name[combo]);
				bool cornersOk = true;
				for (const auto& r : corners) {
					const double share = ChangedShare(ru.output, color, W, r);
					std::printf(" %s %3.0f%%", r.name, 100.0 * share);
					cornersOk &= share > 0.5;
				}
				bool quadOk = true;
				std::printf(" | quadrants:");
				for (const auto& r : quadrants) {
					const double share = ChangedShare(ru.output, color, W, r);
					std::printf(" %s %3.0f%%", r.name, 100.0 * share);
					quadOk &= share > 0.5;
				}
				const size_t nan = NaNs(ru.output) + NaNs(rq.output);
				std::printf(" | NaN %zu\n", nan);
				std::printf("      bottom-right-only motion, blurred share of each quadrant interior:");
				bool placeOk = true;
				for (const auto& r : interiors) {
					const double share = ChangedShare(rq.output, color, W, r);
					std::printf(" %s %3.0f%%", r.name, 100.0 * share);
					placeOk &= (r.name[0] == 'B' && r.name[1] == 'R') ? share > 0.5 : share < 0.01;
				}
				std::printf("\n");
				if (!is54o) {
					Check(cornersOk && quadOk, std::string("T3 ") + name[combo] + ": blur in all four corners and quadrants");
					Check(nan == 0, std::string("T3 ") + name[combo] + ": no sentinel (NaN outside the render rectangle) reaches the output");
					Check(placeOk, std::string("T3 ") + name[combo] + ": bottom-right motion blurs the bottom-right quadrant only");
				}
			}
		}
	}

	// ---- T4: streak lengths -------------------------------------------------------------------------------------------------------
	struct Streak
	{
		double extent = 0.0, boxLength = 0.0;
	};
	/// The streak of a 1-pixel vertical line at x = a_lineX on row a_row: extent (pixels above 1e-3) and box-equivalent length (sum^2 / sum of squares).
	Streak MeasureStreak(const std::vector<uint8_t>& a_out, uint32_t a_w, uint32_t a_row)
	{
		double sum = 0.0, sum2 = 0.0;
		int first = -1, last = -1;
		for (uint32_t x = 0; x < a_w; ++x) {
			const double v = H(a_out, (static_cast<size_t>(a_row) * a_w + x) * 4);
			sum += v;
			sum2 += v * v;
			if (v > 1e-3) {
				if (first < 0)
					first = static_cast<int>(x);
				last = static_cast<int>(x);
			}
		}
		Streak s;
		s.extent = first < 0 ? 0.0 : static_cast<double>(last - first + 1);
		s.boxLength = sum2 > 0.0 ? sum * sum / sum2 : 0.0;
		return s;
	}

	float g_streakMotion = 0.0f;
	float StreakMotion(float, float, int c) { return c == 0 ? g_streakMotion : 0.0f; }

	void TestStreaks(const Shaders& a_new, const Shaders& /*a_old*/)
	{
		std::printf("\nT4 (V2 M1/M3): streak length of a 1-pixel line under uniform horizontal screen speed (Camera Motion All, Edge Reconstruction Fixed, 16 samples)\n");
		std::printf(
			"    per-frame motion = speed / fps; expected = exposure fraction (exposure / frame time, at most 1) x per-frame motion, capped at %.0f%% of the width.\n"
			"    extent = first to last pixel of the row above 1e-3 (criterion: within 3 px or 10%%: the 1 px line + a 1 px bilinear footprint at each end).\n"
			"    box = (sum)^2 / sum of squares, information only. Same speed at 40 / 60 / 120 fps: the same streak within 5%% (1 px floor: extents are whole pixels)\n"
			"    whenever no frame rate clamps the exposure (M3) or hits the cap.\n",
			MotionBlurParams::kMaxStreakWidthFraction * 100.0f);
		struct Out
		{
			uint32_t w, h;
		};
		for (const Out o : { Out{ 3840, 2160 }, Out{ 1920, 1080 } }) {
			std::vector<HALF> color(static_cast<size_t>(o.w) * o.h * 4, XMConvertFloatToHalf(0.0f));
			const uint32_t lineX = o.w / 2;
			for (uint32_t y = 0; y < o.h; ++y) {
				const size_t i = (static_cast<size_t>(y) * o.w + lineX) * 4;
				color[i] = color[i + 1] = color[i + 2] = XMConvertFloatToHalf(1.0f);
				color[i + 3] = XMConvertFloatToHalf(1.0f);
			}
			// Screen speed, widths per second: 0.84 = a 90 deg/s turn (0.014 of the width per frame at 60 fps), 2.4, and 6 (a fast flick: the cap).
			int cappedRows = 0, clampedRows = 0;
			for (const float speed : { 0.84f, 2.4f, 6.0f })
				for (const float exposureMs : { 2.0f, 1000.0f / 120.0f, 1000.0f / 60.0f }) {
					std::printf("  output %ux%u, speed %.2f widths/s, exposure %.2f ms:\n", o.w, o.h, speed, exposureMs);
					std::printf("    %-5s %-9s %-10s | %-28s | %-28s | %s\n", "fps", "fraction", "expected", "scale 1.0: extent / box (ratio)", "scale 0.5: extent / box (ratio)",
						"extent/width 1.0 vs 0.5");
					double extent[3][2]{};
					bool anyClamp = false, anyCap = false;
					int fi = 0;
					for (const float fps : { 40.0f, 60.0f, 120.0f }) {
						Settings set;
						set.fixed = true;
						set.exposureMs = exposureMs;
						set.frameSeconds = 1.0f / fps;
						g_streakMotion = speed / fps;
						const float fraction = MotionBlurParams::ExposureFraction(exposureMs, set.frameSeconds);
						const double uncapped = static_cast<double>(fraction) * g_streakMotion * o.w;
						const double cap = static_cast<double>(MotionBlurParams::kMaxStreakWidthFraction) * o.w;
						const bool capped = uncapped > cap;
						const bool clamped = fraction >= 1.0f;
						anyClamp |= clamped;
						anyCap |= capped;
						const double expected = capped ? cap : uncapped;
						Streak s[2];
						int k = 0;
						for (float scale : { 1.0f, 0.5f }) {
							Scene sc = BuildScene(o.w, o.h, scale, color, StreakMotion, 0.5f, false, nullptr, false);
							const Result r = RunNew(a_new, sc, set);
							s[k++] = MeasureStreak(r.output, o.w, o.h / 2);
						}
						extent[fi][0] = s[0].extent;
						extent[fi][1] = s[1].extent;
						std::printf("    %-5.0f %-9.4f %6.2f px  | %5.0f px / %6.2f px (%5.3f)   | %5.0f px / %6.2f px (%5.3f)   | %.5f vs %.5f%s%s\n", fps, fraction, expected,
							s[0].extent, s[0].boxLength, expected > 0 ? s[0].extent / expected : 0.0, s[1].extent, s[1].boxLength, expected > 0 ? s[1].extent / expected : 0.0,
							s[0].extent / o.w, s[1].extent / o.w, capped ? "  (capped)" : "", clamped ? "  (exposure >= frame: clamped to 1)" : "");
						const std::string tag = std::to_string(o.w) + "x" + std::to_string(o.h) + " speed " + std::to_string(speed) + " exposure " +
						                        std::to_string(exposureMs) + " fps " + std::to_string(fps);
						for (int i = 0; i < 2; ++i)
							Check(std::fabs(s[i].extent - expected) <= std::max(3.0, 0.10 * expected),
								"T4 streak length = exposure fraction x motion (" + tag + (i ? ", scale 0.5)" : ", scale 1)"));
						Check(std::fabs(s[0].extent - s[1].extent) <= 1.0 && std::fabs(s[0].boxLength - s[1].boxLength) <= std::max(1.0, 0.05 * s[0].boxLength),
							"T4 the same share of the width at scale 0.5 and 1 (" + tag + ")");
						Check(fraction <= 1.0f, "T4 M3: the exposure fraction is at most 1 (" + tag + ")");
						if (capped) {
							++cappedRows;
							for (int i = 0; i < 2; ++i)
								Check(s[i].extent <= cap + 2.5, "T4 cap: the streak stops at the cap (" + tag + (i ? ", scale 0.5)" : ", scale 1)"));
						}
						clampedRows += clamped;
						++fi;
					}
					if (!anyClamp && !anyCap) {
						for (int f = 1; f < 3; ++f)
							for (int i = 0; i < 2; ++i)
								Check(std::fabs(extent[f][i] - extent[1][i]) <= std::max(1.0, 0.05 * extent[1][i]),
									"T4 M1: the same speed gives the same streak at 40 / 60 / 120 fps (" + std::to_string(o.w) + "x" + std::to_string(o.h) + " speed " +
										std::to_string(speed) + " exposure " + std::to_string(exposureMs) + (i ? ", scale 0.5)" : ", scale 1)"));
						std::printf("    40 / 60 / 120 fps extents at scale 1: %.0f / %.0f / %.0f px (M1: within 5%%)\n", extent[0][0], extent[1][0], extent[2][0]);
					}
				}
			Check(cappedRows >= 2, "T4 cap: at least two rows exceed the cap at " + std::to_string(o.w) + "x" + std::to_string(o.h));
			Check(clampedRows >= 1, "T4 M3: at least one row clamps the exposure at " + std::to_string(o.w) + "x" + std::to_string(o.h));
		}
	}
}

int main(int argc, char** argv)
{
	if (argc < 2) {
		std::printf("usage: test.exe <cso folder> [--warp]\n");
		return 2;
	}
	g_csoDir = argv[1];
	const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
	// (V2) --warp: the CPU rasteriser, for a development run while the game holds the GPU; run.sh (the acceptance run) always uses the hardware.
	const bool warp = argc > 2 && std::strcmp(argv[2], "--warp") == 0;
	CHECK_HR(D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 1, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx));
	{
		ComPtr<IDXGIDevice> dxgi;
		ComPtr<IDXGIAdapter> adapter;
		DXGI_ADAPTER_DESC desc{};
		if (SUCCEEDED(g_dev.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)))
			std::printf("motionblur_gpu_test on %ls\n", desc.Description);
	}
	D3D11_SAMPLER_DESC sd{};  // MotionBlur::SetupResources
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
	sd.MaxLOD = D3D11_FLOAT32_MAX;
	CHECK_HR(g_dev->CreateSamplerState(&sd, &g_linear));
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	CHECK_HR(g_dev->CreateSamplerState(&sd, &g_point));

	const Shaders now = LoadSet("new\\"), old = LoadSet("base\\");
	TestNative(now, old);
	TestCorners(now, old);
	TestStreaks(now, old);

	std::printf("\nmotionblur_gpu_test: %d checks, %d failures -> %s\n", g_checks, g_failures, g_failures ? "FAIL" : "PASS");
	return g_failures ? 1 : 0;
}
