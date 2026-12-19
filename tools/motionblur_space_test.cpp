// (54p) Offline check of the motion blur render space (src/Features/Upscaling/RenderSpace.h, the CPU mirror of
// motionblur_renderspace.hlsli) and of the strength parameters (src/Features/PostProcessing/MotionBlurParams.h), at render scales
// 1 / 0.667 / 0.5 (docs\WORKSPACE_REF.md section 4: resolution-related changes are tested below render scale 1).
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\motionblur_space_test.cpp && motionblur_space_test.exe
// Exit 0 = every check holds.
#include "Features/PostProcessing/MotionBlurParams.h"
#include "Features/Upscaling/RenderSpace.h"

#include <cmath>
#include <cstdio>
#include <vector>

namespace
{
	int g_failures = 0, g_checks = 0;
	void Check(bool a_ok, const char* a_what, int a_w, int a_h, float a_scale)
	{
		++g_checks;
		if (!a_ok && ++g_failures < 40)
			std::printf("  FAIL: %s (output %dx%d, scale %.3f)\n", a_what, a_w, a_h, a_scale);
	}
}

int main()
{
	struct Screen
	{
		int w, h;
	};
	const Screen screens[] = { { 3840, 2160 }, { 2560, 1440 }, { 1920, 1080 }, { 3440, 1440 }, { 1366, 768 } };
	const float scales[] = { 1.0f, 0.667f, 0.5f };  // native / DLAA, DLSS-FSR Quality, DLSS Performance (the user's setting)

	std::printf("%-10s %-6s %-10s %-28s %-24s %s\n", "output", "scale", "render", "uvScale / outToRender", "54o in render rect (per axis)", "54p in render rect (per axis)");
	for (const auto& s : screens) {
		for (const float base : scales) {
			// Upscaling::ConfigureUpscaling: whole render pixels; resolutionScale = render / screen; Main_PostProcessing hands
			// ConvertToDynamic(screenSize) = screen x resolutionScale (float) to MotionVectors::OnBeforePostProcessing.
			const int renderWInt = static_cast<int>(s.w * base), renderHInt = static_cast<int>(s.h * base);
			const float scaleX = static_cast<float>(renderWInt) / static_cast<float>(s.w), scaleY = static_cast<float>(renderHInt) / static_cast<float>(s.h);
			const float dynW = static_cast<float>(s.w) * scaleX, dynH = static_cast<float>(s.h) * scaleY;
			// kMOTION_VECTOR and the depth targets are output-sized (reviews\motion-blur-dlss-54o-2026-12-20.md section 0).
			const auto space = RenderSpace::Compute(static_cast<float>(s.w), static_cast<float>(s.h), dynW, dynH, static_cast<uint32_t>(s.w), static_cast<uint32_t>(s.h));
			const auto c = RenderSpace::MakeShaderConstants(space);
			const auto check = [&](bool a_ok, const char* a_what) { Check(a_ok, a_what, s.w, s.h, base); };

			// 1. The render size is the upscaler's: Streamline's lowResExtent = lround(screen x resolutionScale).
			check(space.renderWidth == static_cast<uint32_t>(std::lround(s.w * scaleX)) && space.renderHeight == static_cast<uint32_t>(std::lround(s.h * scaleY)),
				"render size = lround(screen x resolutionScale)");
			check(space.renderWidth == static_cast<uint32_t>(renderWInt) && space.renderHeight == static_cast<uint32_t>(renderHInt), "render size = the configured render pixels");
			check(space.Scaled() == (base < 1.0f), "Scaled() exactly below render scale 1");
			if (base == 1.0f) {
				// 2. Render scale 1: the helper is the identity (the old arm stays bit-identical to 54o).
				check(c.RenderUVScale[0] == 1.0f && c.RenderUVScale[1] == 1.0f && c.OutputToRender[0] == 1.0f && c.OutputToRender[1] == 1.0f, "identity constants at scale 1");
			}

			uint64_t inRect54o = 0, inRect54p = 0, total = 0;
			for (int axis = 0; axis < 2; ++axis) {
				const uint32_t out = axis ? space.outputHeight : space.outputWidth;
				const uint32_t ren = axis ? space.renderHeight : space.renderWidth;
				const uint32_t tex = axis ? space.textureHeight : space.textureWidth;
				std::vector<uint32_t> hits(ren, 0);
				uint32_t prev = 0;
				bool monotonic = true, inside = true, identity = true, uvInside = true, uvIdentity = true;
				for (uint32_t p = 0; p < out; ++p) {
					// 3. Output pixel -> render texel (loads: horizontal pass rows; centre texel).
					uint32_t px[2] = { p, p }, t[2];
					RenderSpace::OutputPixelToRenderTexel(c, px, t);
					const uint32_t r = t[axis];
					inside &= r < ren;
					monotonic &= p == 0 || r >= prev;
					identity &= base != 1.0f || r == p;
					prev = r;
					if (r < ren)
						++hits[r];
					// 4. Screen UV of the pixel centre -> texture UV (samples): the point tap lands in the valid rectangle, at least half a
					// texel inside it; at scale 1 the UV is unchanged.
					const float uv[2] = { (p + 0.5f) / out, (p + 0.5f) / out };
					float tuv[2];
					RenderSpace::ScreenUVToRenderUV(c, uv, tuv);
					const float texel = tuv[axis] * static_cast<float>(tex);
					uvInside &= texel >= 0.5f - 1e-3f && texel <= static_cast<float>(ren) - 0.5f + 1e-3f && static_cast<uint32_t>(texel) < ren;
					uvIdentity &= base != 1.0f || tuv[axis] == uv[axis];
					// The 54o addressing: output UV x texture size (VelocitySize = the texture's size), no render scale.
					const uint32_t old = static_cast<uint32_t>(uv[axis] * static_cast<float>(tex));
					inRect54o += old < ren;
					inRect54p += r < ren;
					++total;
				}
				check(inside, "every output pixel maps inside [0, render)");
				check(monotonic, "the map is monotonic");
				check(identity, "scale 1: pixel -> texel is the identity");
				check(uvInside, "every sample UV stays half a texel inside the valid rectangle");
				check(uvIdentity, "scale 1: in-range UVs are unchanged");
				uint32_t first = UINT32_MAX, last = 0;
				{
					uint32_t a[2] = { 0, 0 }, b[2] = { out - 1, out - 1 }, ta[2], tb[2];
					RenderSpace::OutputPixelToRenderTexel(c, a, ta);
					RenderSpace::OutputPixelToRenderTexel(c, b, tb);
					first = ta[axis];
					last = tb[axis];
				}
				check(first == 0 && last == ren - 1, "corners: first output pixel -> texel 0, last -> texel render - 1");
				bool onto = true;
				for (uint32_t r = 0; r < ren; ++r)
					onto &= hits[r] > 0;
				check(onto, "onto: every render texel is under some output pixel");

				// Out-of-range sample UVs (gather offsets past the screen edge) clamp into the valid rectangle (edge leak guard).
				for (float uvOut : { -0.2f, -1e-4f, 1.0f, 1.0f + 1e-4f, 1.3f }) {
					const float uv[2] = { uvOut, uvOut };
					float tuv[2];
					RenderSpace::ScreenUVToRenderUV(c, uv, tuv);
					const float texel = tuv[axis] * static_cast<float>(tex);
					check(texel >= 0.5f - 1e-3f && texel <= static_cast<float>(ren) - 0.5f + 1e-3f, "out-of-screen UV clamps half a texel inside");
				}

				// 5. Tile max: the render texels under each tile's output rectangle cover [0, render) without gaps, each range inside.
				const uint32_t tile = MotionBlurParams::TileSize(space.outputWidth);
				const uint32_t tiles = (out + tile - 1) / tile;
				uint32_t covered = 0;
				bool tileOk = true;
				for (uint32_t i = 0; i < tiles; ++i) {
					const float o0[2] = { static_cast<float>(i * tile), static_cast<float>(i * tile) }, o1[2] = { static_cast<float>((i + 1) * tile), static_cast<float>((i + 1) * tile) };
					uint32_t r0[2], r1[2];
					RenderSpace::OutputRangeToRenderTexels(c, o0, o1, r0, r1);
					tileOk &= r0[axis] <= covered && r1[axis] > r0[axis] && r1[axis] <= ren;
					covered = std::max(covered, r1[axis]);
				}
				check(tileOk && covered == ren, "tile max: tiles cover every render texel, inside the rectangle");

				// 6. The original pass's 20 horizontal strips (x only): the same, with the strip widths in output pixels.
				if (axis == 0) {
					const uint32_t strip = (out + 19) / 20;
					uint32_t cov = 0;
					bool stripOk = true;
					for (uint32_t i = 0; i < 20; ++i) {
						const uint32_t xs = i * strip, xe = std::min(xs + strip, out);
						if (xs >= xe)
							continue;
						const float o0[2] = { static_cast<float>(xs), 0.0f }, o1[2] = { static_cast<float>(xe), 1.0f };
						uint32_t r0[2], r1[2];
						RenderSpace::OutputRangeToRenderTexels(c, o0, o1, r0, r1);
						stripOk &= r0[0] <= cov && r1[0] <= ren && (base != 1.0f || (r0[0] == xs && r1[0] == xe));
						cov = std::max(cov, r1[0]);
					}
					check(stripOk && cov == ren, "horizontal strips: cover every render column; scale 1: exactly the old strip");
				}
				// 7. Dispatch domains: prep one thread per render texel, reconstruct per output pixel, tiles cover the output.
				check(((ren + 7) / 8) * 8 >= ren && tiles * tile >= out, "dispatch domains cover their spaces");
			}
			std::printf("%4dx%-5d %-6.3f %4ux%-5u %.4f,%.4f / %.4f,%.4f   %6.2f %%                  %6.2f %%\n", s.w, s.h, base, space.renderWidth, space.renderHeight,
				c.RenderUVScale[0], c.RenderUVScale[1], c.OutputToRender[0], c.OutputToRender[1], 100.0 * inRect54o / total, 100.0 * inRect54p / total);
		}
	}

	// 8. Strength: presets in shutter terms, half on each side, one limit as a share of the width.
	const float want[5] = { 1.0f / 8.0f, 3.0f / 16.0f, 1.0f / 4.0f, 3.0f / 8.0f, 1.0f / 2.0f };
	for (int i = 0; i < 5; ++i) {
		Check(MotionBlurParams::Shutter(i) == want[i], "preset shutter = 1/8, 3/16, 1/4, 3/8, 1/2", 0, 0, 0.0f);
		Check(MotionBlurParams::ReachPerMotion(i) == 0.5f * want[i], "reach on each side = half the streak", 0, 0, 0.0f);
	}
	for (const auto& s : screens) {
		const float r = MotionBlurParams::MaxRadiusPx(static_cast<uint32_t>(s.w));
		Check(std::fabs(2.0f * r / s.w - MotionBlurParams::kMaxStreakWidthFraction) < 1e-6f, "longest streak = the fixed share of the width", s.w, s.h, 0.0f);
		Check(static_cast<float>(MotionBlurParams::TileSize(static_cast<uint32_t>(s.w))) >= r, "tile >= the largest reach", s.w, s.h, 0.0f);
	}

	std::printf("motionblur_space_test: %d checks, %d failures -> %s\n", g_checks, g_failures, g_failures ? "FAIL" : "PASS");
	return g_failures ? 1 : 0;
}
