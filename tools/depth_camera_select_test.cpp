// (54s F5 fix) Offline check of src/Features/Upscaling/DepthCameraSelect.h, the one rule that picks the depth reconstruction's projection and
// depth range (UpscalingCamera::GetDepthCamera): this test includes that very header, it has no copy of the rule.
// Inputs: the prepass upload sequences of the 54s game log (CommunityShaders.log, "(54r F5) frame N" lines: per upload its projection row 2 and
// the viewport at the moment of the upload) and the cameras of captures 025810 (third person) / 025846 (first person: the arm camera, near 5,
// PosAdjust (0, 0, 117.42)). The draws are modelled on the measured depth clusters of the 54s diagnosis (diag54s cpu\depthrange-clusters.txt:
// 99.7 to 99.9 % of the world and character pixels written at viewport 0..0.999997973, a few world pixels at 0..0.999967992, none at 0..1).
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\depth_camera_select_test.cpp && depth_camera_select_test.exe
#include "Features/Upscaling/DepthCameraSelect.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace
{
	namespace DCS = DepthCameraSelect;
	int g_failures = 0;
	int g_checks = 0;
	void Check(bool a_ok, const std::string& a_what)
	{
		++g_checks;
		if (!a_ok) {
			++g_failures;
			std::printf("FAIL %s\n", a_what.c_str());
		}
	}

	// Viewport depth ranges of the game log (MaxDepth; MinDepth 0 throughout).
	constexpr float kVp1 = 1.0f;
	constexpr float kVpScene = 0.999997973f;  // the viewport the world and character depth was written with (diag54s)
	constexpr float kVpFar = 0.999967992f;
	constexpr float kVpFar2 = 0.999970019f;

	// Capture 025810 (third person): PerFrame CameraView as stored (camera.json "view", HLSL row_major) and PosAdjust.
	constexpr float kView025810[3][3] = { { -0.0820244550704956f, -0.996630251407623f, -3.72529029846191e-09f },
		{ 0.111769944429398f, -0.0091988816857338f, 0.993691504001617f }, { 0.990343034267426f, -0.0815069675445557f, -0.112147845327854f } };
	constexpr float kPos025810[3] = { 20177.20703125f, -7419.38623046875f, -3524.10595703125f };
	// Capture 025846 (first person): the world camera, and the arm camera of its prepass record (PosAdjust (0, 0, 117.42), near 5).
	constexpr float kView025846[3][3] = { { 0.0788273215293884f, -0.996888279914856f, 7.45058059692383e-09f },
		{ 0.128613293170929f, 0.0101698935031891f, 0.991642653942108f }, { 0.988556981086731f, 0.078168511390686f, -0.129014760255814f } };
	constexpr float kPos025846[3] = { 20308.724609375f, -7470.734375f, -3527.98706054688f };
	constexpr float kPosArm[3] = { 0.0f, 0.0f, 117.419921875f };
	// Projection row 2 of the game log: the main camera (near 15) and the first-person arm camera (near 5).
	constexpr float kRow2Main[4] = { 0.0f, 0.0f, 1.00004244f, -15.0006361f };
	constexpr float kRow2Arm[4] = { 0.0f, 0.0f, 1.00001419f, -5.00007057f };

	/// As WorldCamera.cpp UploadOf: the stored CameraView transposed (row-vector), as the camera table's viewMat.
	DCS::Upload MakeUpload(const float (&a_storedView)[3][3], const float (&a_pos)[3], const float (&a_row2)[4], bool a_atEntry = false)
	{
		DCS::Upload u;
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				u.view[r][c] = a_storedView[c][r];
		std::copy_n(a_pos, 3, u.posAdjust);
		std::copy_n(a_row2, 4, u.projRow2);
		u.atEntry = a_atEntry;
		return u;
	}
	DCS::WorldReference MakeWorld(const float (&a_storedView)[3][3], const float (&a_pos)[3])
	{
		DCS::WorldReference w;
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				w.view[r][c] = a_storedView[c][r];
		std::copy_n(a_pos, 3, w.posAdjust);
		w.valid = true;
		return w;
	}
	/// A shadow-cascade-like camera bound at the prepass entry: another rotation, the same position.
	DCS::Upload ShadowCamera()
	{
		const float view[3][3] = { { 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f }, { -1.0f, 0.0f, 0.0f } };
		const float row2[4] = { 0.0f, 0.0f, 0.0001f, 0.5f };
		return MakeUpload(view, kPos025810, row2, true);
	}

	struct Step
	{
		enum Kind
		{
			kUpload,
			kDraws
		} kind;
		DCS::Upload upload{};
		float maxDepth = 1.0f;
		std::uint32_t world = 0, character = 0;
	};
	Step U(const DCS::Upload& a_u) { return Step{ Step::kUpload, a_u }; }
	Step D(float a_max, std::uint32_t a_world, std::uint32_t a_character) { return Step{ Step::kDraws, {}, a_max, a_world, a_character }; }
	DCS::Record Play(const std::vector<Step>& a_steps)
	{
		DCS::Record r;
		for (const auto& s : a_steps) {
			if (s.kind == Step::kUpload) {
				r.AddUpload(s.upload);
				continue;
			}
			for (std::uint32_t i = 0; i < s.world; ++i)
				r.AddDraw(0.0f, s.maxDepth, false);
			for (std::uint32_t i = 0; i < s.character; ++i)
				r.AddDraw(0.0f, s.maxDepth, true);
		}
		return r;
	}

	/// The selection must be the main camera's upload (its PosAdjust and near plane) with the scene viewport 0..0.999997973.
	void ExpectMainScene(const DCS::Record& a_r, const DCS::Selection& a_s, const DCS::WorldReference& a_w, const std::string& a_case)
	{
		Check(a_s.outcome == DCS::Outcome::kSelected, a_case + ": outcome selected (got " + DCS::OutcomeName(a_s.outcome) + ")");
		if (a_s.outcome != DCS::Outcome::kSelected || a_s.upload < 0)
			return;
		const auto& u = a_r.uploads[a_s.upload];
		Check(DCS::IsMainCamera(u, a_w), a_case + ": the chosen upload is the main camera");
		Check(u.posAdjust[0] == a_w.posAdjust[0] && u.posAdjust[1] == a_w.posAdjust[1] && u.posAdjust[2] == a_w.posAdjust[2], a_case + ": PosAdjust is the world camera's");
		Check(std::abs(DCS::NearPlane(u.projRow2) - 15.0f) < 0.01f, a_case + ": near plane 15 (not the arm camera's 5)");
		Check(a_s.minDepth == 0.0f && a_s.maxDepth == kVpScene, a_case + ": depth range 0..0.999997973 (got " + std::to_string(a_s.maxDepth) + ")");
		Check(!a_s.worldCharacterConflict, a_case + ": no world / character conflict");
	}
}

int main()
{
	const DCS::WorldReference w3 = MakeWorld(kView025810, kPos025810);
	const DCS::Upload main3 = MakeUpload(kView025810, kPos025810, kRow2Main);

	// 1. Third person, the three uploads of log frame 3252 (viewport at upload 0..1, 0..0.999997973, 0..0.999967992) in all six orders. The
	//    scene draws (world and characters at 0..0.999997973) follow (a) the upload made at viewport 0.999997973, (b) the last upload of the
	//    order (whatever viewport was bound at that upload: the old rule's "last upload" value is never the answer), (c) the first upload.
	{
		const float uploadViewports[3] = { kVp1, kVpScene, kVpFar };
		int order[3] = { 0, 1, 2 };
		int permutation = 0;
		do {
			for (int placement = 0; placement < 3; ++placement) {
				std::vector<Step> steps{ U(ShadowCamera()) };  // the PerFrame bound at the prepass entry: another camera, no draws
				for (int k = 0; k < 3; ++k) {
					steps.push_back(U(main3));
					const bool scene = placement == 0 ? uploadViewports[order[k]] == kVpScene : placement == 1 ? k == 2 : k == 0;
					if (scene)
						steps.push_back(D(kVpScene, 300, 40));
					else if (uploadViewports[order[k]] == kVpFar)
						steps.push_back(D(kVpFar, 3, 0));  // a few world draws at 0.999967992 (diag54s: 0.04 % of the world pixels)
				}
				const auto r = Play(steps);
				DCS::History h;
				const auto s = DCS::Resolve(&r, w3, h);
				const std::string name = "third person order " + std::to_string(order[0]) + std::to_string(order[1]) + std::to_string(order[2]) + " placement " + std::to_string(placement);
				ExpectMainScene(r, s, w3, name);
				Check(s.mainMask == 0b1110u, name + ": uploads 1-3 main, the entry camera not");
				Check(h.valid && h.maxDepth == kVpScene, name + ": history keeps 0.999997973");
			}
			++permutation;
		} while (std::next_permutation(order, order + 3));
		Check(permutation == 6, "six orders");
	}

	// 2. Third person, log frames 3600 / 7200: four uploads (viewport at upload 0.999970019, 0.999997973, 0.999967992, 0.999997973), the entry
	//    PerFrame already the main camera; scene draws after the second upload, more after the fourth.
	{
		const auto r = Play({ U(MakeUpload(kView025810, kPos025810, kRow2Main, true)), U(main3), D(kVpFar2, 0, 0), U(main3), D(kVpScene, 250, 30), U(main3),
			D(kVpFar, 4, 0), U(main3), D(kVpScene, 60, 10) });
		DCS::History h;
		const auto s = DCS::Resolve(&r, w3, h);
		ExpectMainScene(r, s, w3, "third person frame 7200 sequence");
		Check(s.upload == 2, "frame 7200 sequence: the upload with the most draws (#2), not the last (#4)");
		Check(s.mixedViewports, "frame 7200 sequence: mixed viewports flagged (0.999967992 world draws)");
	}

	// 3. First person (capture 025846): three main uploads and the arm camera (near 5, PosAdjust (0, 0, 117.42), same rotation: only its
	//    position tells it apart), the arm camera at each of the four positions, last included (the 54s failure). Its own draws (first-person
	//    character parts at 0..0.999967992) are excluded; also without any arm draw (diag54s: it wrote no pixel of the read depth).
	{
		const DCS::WorldReference w1 = MakeWorld(kView025846, kPos025846);
		const DCS::Upload main1 = MakeUpload(kView025846, kPos025846, kRow2Main);
		const DCS::Upload arm = MakeUpload(kView025846, kPosArm, kRow2Arm);
		Check(!DCS::IsMainCamera(arm, w1), "first person: the arm camera is not the main camera");
		for (int armDraws = 0; armDraws < 2; ++armDraws)
			for (int position = 0; position < 4; ++position) {
				std::vector<Step> steps{ U(ShadowCamera()) };
				int mainSeen = 0;
				for (int k = 0; k < 4; ++k) {
					if (k == position) {
						steps.push_back(U(arm));
						if (armDraws)
							steps.push_back(D(kVpFar, 0, 12));
						continue;
					}
					steps.push_back(U(main1));
					if (mainSeen == 1)
						steps.push_back(D(kVpScene, 280, 35));
					else if (mainSeen == 2)
						steps.push_back(D(kVpFar, 2, 0));
					++mainSeen;
				}
				const auto r = Play(steps);
				DCS::History h;
				const auto s = DCS::Resolve(&r, w1, h);
				const std::string name = "first person arm camera at " + std::to_string(position) + (armDraws ? " with its draws" : " without draws");
				ExpectMainScene(r, s, w1, name);
				Check(((s.mainMask >> (position + 1)) & 1u) == 0, name + ": the arm upload is not main");
				Check(s.otherDraws == (armDraws ? 12u : 0u), name + ": the arm camera's draws excluded and counted");
			}
	}

	// 4. No main camera: the fallback with the last selected frame's depth range.
	{
		DCS::History h;
		const auto good = Play({ U(main3), D(kVpScene, 100, 10) });
		const auto first = DCS::Resolve(&good, w3, h);
		Check(first.outcome == DCS::Outcome::kSelected && h.maxDepth == kVpScene, "fallback setup: a selected frame first");
		const DCS::Upload arm = MakeUpload(kView025810, kPosArm, kRow2Arm);
		const auto onlyArm = Play({ U(ShadowCamera()), D(kVpScene, 50, 0), U(arm), D(kVpFar, 0, 12) });
		auto s = DCS::Resolve(&onlyArm, w3, h);
		Check(s.outcome == DCS::Outcome::kNoMainUpload, "only other cameras: no main-camera upload");
		Check(s.upload == -1 && s.minDepth == 0.0f && s.maxDepth == kVpScene, "only other cameras: last frame's depth range 0.999997973");
		Check(s.otherDraws == 62u, "only other cameras: their draws counted as excluded");
		s = DCS::Resolve(&good, DCS::WorldReference{}, h);
		Check(s.outcome == DCS::Outcome::kNoMainUpload && s.maxDepth == kVpScene, "no world camera (no table): no main-camera upload, last range");
		const auto noDraws = Play({ U(main3), U(main3), U(arm), D(kVpFar, 0, 12) });
		s = DCS::Resolve(&noDraws, w3, h);
		Check(s.outcome == DCS::Outcome::kNoDraws && s.maxDepth == kVpScene, "main uploads but no draw with them: no draws, last range");
		s = DCS::Resolve(nullptr, w3, h);
		Check(s.outcome == DCS::Outcome::kNoPrepass && s.maxDepth == kVpScene, "nothing recorded: no prepass, last range");
		const DCS::Record empty;
		s = DCS::Resolve(&empty, w3, h);
		Check(s.outcome == DCS::Outcome::kNoPrepass, "empty record: no prepass");
		DCS::History fresh;
		s = DCS::Resolve(&onlyArm, w3, fresh);
		Check(s.outcome == DCS::Outcome::kNoMainUpload && s.minDepth == 0.0f && s.maxDepth == 1.0f && !fresh.valid, "no selected frame yet: 0 to 1, history untouched");
		Check(h.maxDepth == kVpScene, "fallbacks never change the history");
		// Draws before any recorded upload (the record's upload in effect is none): never attributed to a main camera.
		DCS::Record before;
		before.AddDraw(0.0f, kVpFar, false);
		before.AddUpload(main3);
		before.AddDraw(0.0f, kVpScene, true);
		DCS::History hb;
		s = DCS::Resolve(&before, w3, hb);
		Check(s.outcome == DCS::Outcome::kSelected && s.maxDepth == kVpScene && s.otherDraws == 1u && !s.mixedViewports, "draws with no upload recorded are excluded");
	}

	// 5. World and character draws at different viewports: an error (flagged), the most-used viewport taken, never silent.
	{
		const auto r = Play({ U(main3), D(kVpScene, 200, 0), D(kVpFar, 0, 30) });
		DCS::History h;
		const auto s = DCS::Resolve(&r, w3, h);
		Check(s.outcome == DCS::Outcome::kSelected && s.worldCharacterConflict && s.mixedViewports, "conflict: flagged");
		Check(s.worldMax == kVpScene && s.characterMax == kVpFar && s.maxDepth == kVpScene && s.chosenDraws == 200u && s.mainDraws == 230u, "conflict: both viewports reported, most draws taken");
	}

	// 6. Tolerances (DepthCameraSelect.h: view 1e-4 per rotation entry, PosAdjust 0.01 units per axis).
	{
		DCS::Upload u = main3;
		u.posAdjust[0] += 0.005f;
		Check(DCS::IsMainCamera(u, w3), "PosAdjust 0.005 off: main");
		u = main3;
		u.posAdjust[2] += 0.05f;
		Check(!DCS::IsMainCamera(u, w3), "PosAdjust 0.05 off: not main");
		u = main3;
		u.view[1][2] += 5e-5f;
		Check(DCS::IsMainCamera(u, w3), "view 5e-5 off: main");
		u = main3;
		u.view[2][0] += 2e-4f;
		Check(!DCS::IsMainCamera(u, w3), "view 2e-4 off: not main");
		u = main3;
		u.view[0][0] = std::nanf("");
		Check(!DCS::IsMainCamera(u, w3), "NaN view: not main");
	}

	// 7. Record limits: uploads past kMaxUploads and draw groups past kMaxGroups are counted, never misattributed.
	{
		DCS::Record r;
		for (std::uint32_t i = 0; i < DCS::kMaxUploads; ++i)
			r.AddUpload(ShadowCamera());
		r.AddUpload(main3);
		r.AddDraw(0.0f, kVpScene, false);
		Check(r.uploadsDropped == 1 && r.current == -1 && r.groupCount == 1 && r.groups[0].upload == -1, "upload overflow: counted, its draws have no upload");
		DCS::History h;
		const auto s = DCS::Resolve(&r, w3, h);
		Check(s.outcome == DCS::Outcome::kNoMainUpload, "upload overflow: no main upload recorded");
		DCS::Record g;
		g.AddUpload(main3);
		for (std::uint32_t i = 0; i <= DCS::kMaxGroups; ++i)
			g.AddDraw(0.0f, 0.5f + 0.001f * static_cast<float>(i), false);
		Check(g.groupCount == DCS::kMaxGroups && g.drawsDropped == 1, "group overflow: counted");
	}

	std::printf("depth_camera_select_test: %d checks, %d failures: %s\n", g_checks, g_failures, g_failures ? "FAIL" : "PASS");
	return g_failures ? 1 : 0;
}
