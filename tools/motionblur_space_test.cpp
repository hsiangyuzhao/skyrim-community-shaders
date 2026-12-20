// (54p, V2) Offline check of the motion blur render space (src/Features/Upscaling/RenderSpace.h, the CPU mirror of
// motionblur_renderspace.hlsli) and of the strength parameters (src/Features/PostProcessing/MotionBlurParams.h), at render scales
// 1 / 0.667 / 0.5 (docs\WORKSPACE_REF.md section 4: resolution-related changes are tested below render scale 1).
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\motionblur_space_test.cpp && motionblur_space_test.exe
// Exit 0 = every check holds.
#include "Features/PostProcessing/MotionBlurParams.h"
#include "Features/Upscaling/RenderSpace.h"
#include "Utils/ViewHistory.h"  // (V2 M4) header-only table: ConsumerMask

#include <cmath>
#include <cstdio>
#include <limits>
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

	// 8. (V2 M1/M3) Strength: the user's exposure time over the real frame time, at most one frame; half on each side; one limit as a share of the width.
	{
		using namespace MotionBlurParams;
		Check(std::fabs(ExposureFraction(2.0f, 1.0f / 60.0f) - 0.12f) < 1e-6f, "2 ms at 60 fps = 0.12 of the frame's motion", 0, 0, 0.0f);
		Check(std::fabs(ReachPerFrameMotion(2.0f, 1.0f / 60.0f) - 0.06f) < 1e-6f, "reach on each side = half the streak", 0, 0, 0.0f);
		Check(ExposureFraction(33.0f, 1.0f / 120.0f) == 1.0f && ExposureFraction(20.0f, 1.0f / 60.0f) == 1.0f, "M3: exposure longer than the frame clamps to 1", 0, 0, 0.0f);
		Check(ExposureFraction(0.0f, 1.0f / 60.0f) == 0.0f && ExposureFraction(-3.0f, 1.0f / 60.0f) == 0.0f, "exposure 0 (or below) = no blur", 0, 0, 0.0f);
		Check(ExposureFraction(2.0f, 0.0f) == 0.0f && ExposureFraction(2.0f, -1.0f) == 0.0f && ExposureFraction(2.0f, std::nanf("")) == 0.0f &&
				  !FrameTimeKnown(0.0f) && !FrameTimeKnown(std::numeric_limits<float>::infinity()) && FrameTimeKnown(1.0f / 60.0f),
			"unknown frame time (0, negative, NaN, inf) = no blur, reported as unknown", 0, 0, 0.0f);
		const float tiny = ExposureFraction(2.0f, 1e-9f);
		Check(std::isfinite(tiny) && tiny == 1.0f, "tiny frame time: no division by zero, clamped to 1", 0, 0, 0.0f);
		Check(ExposureFraction(1000.0f, 1.0f) == ExposureFraction(kMaxExposureMs, 1.0f), "exposure above the menu range counts as the maximum", 0, 0, 0.0f);
		Check(std::fabs(kDefaultExposureMs - 1000.0f / 60.0f / 8.0f) < 0.1f, "default about 1/8 of a frame at 60 fps", 0, 0, 0.0f);
	}
	for (const auto& s : screens) {
		const float r = MotionBlurParams::MaxRadiusPx(static_cast<uint32_t>(s.w));
		Check(std::fabs(2.0f * r / s.w - MotionBlurParams::kMaxStreakWidthFraction) < 1e-6f, "longest streak = the fixed share of the width", s.w, s.h, 0.0f);
		Check(static_cast<float>(MotionBlurParams::TileSize(static_cast<uint32_t>(s.w))) >= r, "tile >= the largest reach", s.w, s.h, 0.0f);
	}

	// 9. (V2 M1/M2/M3) Camera models through a CPU mirror of motionblur_prep's split (relative = reprojection rebased by CameraDelta - PlayerDelta,
	// full = rebased by CameraDelta) and of VelocityToPixels (whole streak = 2 x reach x |velocity| x output size, capped), at render scales
	// 1 / 0.667 / 0.5 and 40 / 60 / 120 fps for the same angular speed. Skyrim's z is up; the camera looks along +y at yaw 0.
	{
		struct Pose
		{
			double yaw, cx, cy, cz;
		};
		// Clip-space NDC of world point p seen from pose c (vertical FOV 65 deg, 16:9; the depth row does not matter for x/y).
		const auto ndc = [](const Pose& c, const double p[3], double o[2]) {
			const double dx = p[0] - c.cx, dy = p[1] - c.cy, dz = p[2] - c.cz;
			const double cs = std::cos(c.yaw), sn = std::sin(c.yaw);
			const double right = cs * dx - sn * dy, fwd = sn * dx + cs * dy, up = dz;
			const double f = 1.0 / std::tan(0.5 * 65.0 * 3.14159265358979 / 180.0);
			o[0] = f / (16.0 / 9.0) * right / fwd;
			o[1] = f * up / fwd;
		};
		struct Model
		{
			const char* name;
			bool firstPerson, orbit, walk;
		};
		const Model models[] = { { "first person turn", true, false, false }, { "third person orbit around the player", false, true, false },
			{ "third person walking, camera following", false, false, true }, { "third person orbit while walking", false, true, true } };
		const double pivot[3] = { 0.0, 300.0, 100.0 };  // the player (third person: the camera's orbit centre)
		const double orbitDistance = 250.0;             // camera behind the player
		const double background[3] = { 400.0, 3000.0, 200.0 };
		std::printf("\n%-40s %-6s %-5s | %-36s | %-28s | %s\n", "camera model", "scale", "fps", "player streak px (relative / full / 54p)", "background streak px (relative)", "check");
		for (const auto& m : models)
			for (const float base : scales)
				for (const double omegaDeg : { 30.0, 90.0 }) {
					double streak[3] = { 0, 0, 0 }, bgStreak[3] = { 0, 0, 0 };
					int fi = 0;
					for (const double fps : { 40.0, 60.0, 120.0 }) {
						const double dyaw = m.orbit || m.firstPerson ? omegaDeg * 3.14159265358979 / 180.0 / fps : 0.0;
						const double walk = m.walk ? 300.0 / fps : 0.0;  // 300 units / s along +x
						const double yawNow = 0.3, yawPrev = yawNow - dyaw;
						const auto poseAt = [&](double yaw, double px) {
							Pose c{ yaw, px, 0.0, 0.0 };
							if (m.firstPerson) {
								c.cx = px;  // the eye at the player
							} else {
								// behind the player, looking along the yaw: eye = pivot - forward x distance
								c.cx = pivot[0] + px - std::sin(yaw) * orbitDistance;
								c.cy = pivot[1] - std::cos(yaw) * orbitDistance;
								c.cz = pivot[2] + 40.0;
							}
							return c;
						};
						const Pose now = poseAt(yawNow, walk), prev = poseAt(yawPrev, 0.0);
						const double cameraDelta[3] = { now.cx - prev.cx, now.cy - prev.cy, now.cz - prev.cz };
						const double playerDelta[3] = { walk, 0.0, 0.0 };
						const int outW = 3840, outH = 2160;
						const int renderW = static_cast<int>(outW * base);
						(void)renderW;  // the velocity is a screen fraction: the render scale changes where it is read, not its value
						const float fraction = MotionBlurParams::ExposureFraction(2.0f, static_cast<float>(1.0 / fps));
						const auto streakOf = [&](const double world[3], bool relativeOnly, bool aboutEye) {
							// positionWS = world - now; previous NDC of the static point rebased by (CameraDelta [- PlayerDelta])
							double pNow[2], pPrev[2];
							ndc(now, world, pNow);
							double rebased[3];
							for (int k = 0; k < 3; ++k) {
								const double rel = world[k] - (k == 0 ? now.cx : (k == 1 ? now.cy : now.cz));
								const double d = aboutEye ? 0.0 : (cameraDelta[k] - (relativeOnly ? playerDelta[k] : 0.0));
								rebased[k] = rel + d + (k == 0 ? prev.cx : (k == 1 ? prev.cy : prev.cz));  // back to world for ndc(prev)
							}
							ndc(prev, rebased, pPrev);
							const double vx = -0.5 * (pNow[0] - pPrev[0]), vy = 0.5 * (pNow[1] - pPrev[1]);
							const double px = 2.0 * 0.5 * fraction * std::hypot(vx * outW, vy * outH);
							return std::min(px, 2.0 * static_cast<double>(MotionBlurParams::MaxRadiusPx(outW)));
						};
						const double playerPoint[3] = { pivot[0] + walk, pivot[1], pivot[2] };
						const double rel = streakOf(m.firstPerson ? background : playerPoint, true, false);
						const double full = streakOf(m.firstPerson ? background : playerPoint, false, false);
						const double old = streakOf(m.firstPerson ? background : playerPoint, false, true);
						streak[fi] = rel;
						bgStreak[fi] = streakOf(background, true, false);
						if (!m.firstPerson)
							Check(rel <= full + 0.5, "M2: third person, the player's streak <= its full camera motion + 0.5 px", outW, outH, base);
						std::printf("%-40s %-6.3f %-5.0f | %7.2f / %7.2f / %7.2f  (%3.0f deg/s)  | %7.2f                       |\n", m.name, base, fps, rel, full, old,
							omegaDeg, bgStreak[fi]);
						++fi;
					}
					// Same angular speed at 40 / 60 / 120 fps: the same streak (M1: within 5 %), unless all are below 0.05 px.
					for (int i = 1; i < 3; ++i) {
						Check(std::fabs(bgStreak[i] - bgStreak[0]) <= std::max(0.05 * bgStreak[0], 0.05), "M1: same turn, 40 / 60 / 120 fps background streak within 5 %",
							3840, 2160, base);
						Check(std::fabs(streak[i] - streak[0]) <= std::max(0.05 * streak[0], 0.05), "M1: same turn, 40 / 60 / 120 fps player streak within 5 %", 3840, 2160, base);
					}
				}
	}

	// 10. (V2 M4) Motion Blur skips the frame on every screen-policy reset and on the end of a pausing menu (Util::ViewHistory's one table).
	{
		using namespace Util::ViewHistory;
		const std::uint32_t mask = ConsumerMask(Consumer::kMotionBlur);
		Check((mask & kCut) && (mask & kTeleport) && (mask & kLoad) && (mask & kPovSwitch) && (mask & kMapContext) && (mask & kResolutionChange) && (mask & kPauseEnd),
			"M4: cut, teleport, load, POV switch, map, render-size change and pause end skip motion blur", 0, 0, 0.0f);
		Check((mask & kScreenMask) == kScreenMask && (mask & ~(kScreenMask | kPauseEnd)) == 0u, "M4: exactly the screen policy plus pause end", 0, 0, 0.0f);
	}

	std::printf("motionblur_space_test: %d checks, %d failures -> %s\n", g_checks, g_failures, g_failures ? "FAIL" : "PASS");
	return g_failures ? 1 : 0;
}
