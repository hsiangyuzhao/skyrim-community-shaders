#pragma once

// (54s F5 fix) THE rule that picks the depth reconstruction's projection and depth range (UpscalingCamera::GetDepthCamera), engine-free so the
// CPU unit test (tools/depth_camera_select_test.cpp) runs this very source. WorldCamera.cpp fills a Record during the depth prepass and calls
// Resolve; nothing else decides which upload or which viewport the reconstruction uses.
//
// The rule (user-confirmed 54s fix of F5; contract text unchanged: "only the projection the prepass actually used to write the depth"):
//  1. The matrices: only a PerFrame upload of the MAIN camera: its view rotation and PosAdjust equal the world camera's of this frame
//     (IsMainCamera, tolerances below). Any other camera (the first-person arm camera, a shadow camera) is never taken, whatever its position
//     in the sequence; the choice is never "the last upload" or "the n-th upload". Among main-camera uploads: the one most world and character
//     draws were made with (the depth the trace reads was written by those draws).
//  2. The depth range: the viewport bound at the world and character draws made with a main-camera upload (recorded at the draw), never the
//     viewport at the moment of an upload. Several viewports among those draws: the one with the most draws, and the frame is flagged
//     (mixedViewports; worldCharacterConflict when the world draws' and the character draws' most-used viewports differ: an error, counted).
//  3. No main-camera upload, or no world / character draw made with one: the world camera with the last selected frame's depth range
//     (fallback, counted with its reason).
#include <cmath>
#include <cstdint>

namespace DepthCameraSelect
{
	inline constexpr std::uint32_t kMaxUploads = 16;  ///< uploads (and the PerFrame bound at a prepass entry) recorded per frame
	inline constexpr std::uint32_t kMaxGroups = 32;   ///< distinct (upload, viewport) draw groups recorded per frame

	/// Tolerances of the main-camera test. The same camera in the same frame gives bit-identical values (captures 025810 / 201750: the prepass
	/// upload's PosAdjust and the rows of its view-projection that carry only the view are bit-identical to the world camera's), so these only
	/// absorb a re-derivation of the same floats. The nearest other camera of the prepass, the first-person arm camera, has PosAdjust
	/// (0, 0, 117.42) against a world position of tens of thousands of units; a shadow camera looks along the sun: rotation entries O(1) apart.
	/// View: 1e-4 per rotation entry (about 0.006 degrees). PosAdjust: 0.01 units per axis (about 0.14 mm), the world camera's own IsCamera values.
	inline constexpr float kViewTolerance = 1e-4f;
	inline constexpr float kPosAdjustTolerance = 0.01f;

	struct Upload
	{
		float view[3][3]{};      ///< the camera's view rotation, row-vector convention (PerFrame CameraView transposed; the camera table's viewMat)
		float posAdjust[3]{};    ///< CameraPosAdjust.xyz
		float projRow2[4]{};     ///< CameraProj row 2 (HLSL row_major): logs and the near plane only
		bool atEntry = false;    ///< the PerFrame already bound when a prepass began (draws before the prepass's first own upload were made with it)
	};

	struct DrawGroup
	{
		std::int32_t upload = -1;  ///< the upload in effect at the draws (index into Record::uploads); -1: none recorded (never main)
		float minDepth = 0.0f, maxDepth = 1.0f;  ///< the viewport bound at the draws
		std::uint32_t world = 0, character = 0;  ///< draws of the static world / of characters (skinned or under an actor)
	};

	struct Record
	{
		Upload uploads[kMaxUploads]{};
		std::uint32_t uploadCount = 0;
		std::uint32_t uploadsDropped = 0;  ///< uploads past kMaxUploads (their draws count as "no upload recorded")
		DrawGroup groups[kMaxGroups]{};
		std::uint32_t groupCount = 0;
		std::uint32_t drawsDropped = 0;  ///< draws in a group past kMaxGroups
		std::int32_t current = -1;       ///< the upload in effect now (recording state)

		void Clear() { *this = Record{}; }
		/// A PerFrame upload (or the PerFrame bound at a prepass entry): becomes the upload in effect.
		void AddUpload(const Upload& a_upload)
		{
			if (uploadCount == kMaxUploads) {
				++uploadsDropped;
				current = -1;
				return;
			}
			uploads[uploadCount] = a_upload;
			current = static_cast<std::int32_t>(uploadCount++);
		}
		/// A world or character draw with the viewport bound at it, under the upload in effect.
		void AddDraw(float a_minDepth, float a_maxDepth, bool a_character)
		{
			for (std::uint32_t i = 0; i < groupCount; ++i) {
				auto& g = groups[i];
				if (g.upload == current && g.minDepth == a_minDepth && g.maxDepth == a_maxDepth) {
					++(a_character ? g.character : g.world);
					return;
				}
			}
			if (groupCount == kMaxGroups) {
				++drawsDropped;
				return;
			}
			auto& g = groups[groupCount++];
			g.upload = current;
			g.minDepth = a_minDepth;
			g.maxDepth = a_maxDepth;
			++(a_character ? g.character : g.world);
		}
	};

	/// The world camera of this frame (the camera table's entry), the reference of the main-camera test.
	struct WorldReference
	{
		bool valid = false;
		float view[3][3]{};
		float posAdjust[3]{};
	};

	[[nodiscard]] inline bool IsMainCamera(const Upload& a_upload, const WorldReference& a_world)
	{
		if (!a_world.valid)
			return false;
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				if (!(std::abs(a_upload.view[r][c] - a_world.view[r][c]) <= kViewTolerance))
					return false;
		for (int i = 0; i < 3; ++i)
			if (!(std::abs(a_upload.posAdjust[i] - a_world.posAdjust[i]) <= kPosAdjustTolerance))
				return false;
		return true;
	}

	/// The near plane of a projection row 2 (z_clip = A z + B, w = z, depth 0 at the near plane): -B / A; 0 when A is 0.
	[[nodiscard]] inline float NearPlane(const float a_row2[4]) { return a_row2[2] != 0.0f ? -a_row2[3] / a_row2[2] : 0.0f; }

	enum class Outcome : std::uint8_t
	{
		kSelected,       ///< a main-camera upload and the viewport of its world / character draws
		kNoMainUpload,   ///< fallback: no recorded upload is the main camera (or no world camera to compare with)
		kNoDraws,        ///< fallback: main-camera uploads, but no world or character draw made with one
		kNoPrepass,      ///< fallback: nothing recorded this frame (GetDepthCamera before the prepass, a frame without one)
	};
	[[nodiscard]] inline const char* OutcomeName(Outcome a_outcome)
	{
		switch (a_outcome) {
		case Outcome::kSelected:
			return "selected";
		case Outcome::kNoMainUpload:
			return "fallback: no main-camera upload";
		case Outcome::kNoDraws:
			return "fallback: no world or character draw with a main-camera upload";
		default:
			return "fallback: no prepass recorded this frame";
		}
	}

	struct Selection
	{
		Outcome outcome = Outcome::kNoPrepass;
		std::int32_t upload = -1;                ///< the chosen upload (kSelected), else -1
		float minDepth = 0.0f, maxDepth = 1.0f;  ///< the depth range to fold (kSelected: the draws'; fallback: the last selected frame's)
		std::uint32_t mainMask = 0;              ///< bit i: upload i is the main camera
		std::uint32_t mainDraws = 0;             ///< world + character draws made with main-camera uploads
		std::uint32_t chosenDraws = 0;           ///< of those, at the chosen viewport
		std::uint32_t otherDraws = 0;            ///< world + character draws made with no main-camera upload (excluded)
		bool mixedViewports = false;             ///< main-camera world / character draws at more than one viewport
		bool worldCharacterConflict = false;     ///< the world draws' and the character draws' most-used viewports differ (error)
		float worldMin = 0.0f, worldMax = 1.0f, characterMin = 0.0f, characterMax = 1.0f;  ///< those two viewports (when there are such draws)
		std::uint32_t worldDraws = 0, characterDraws = 0;  ///< main-camera draws of each kind
	};

	/// The fallback's depth range: the last selected frame's (0 to 1 before any).
	struct History
	{
		bool valid = false;
		float minDepth = 0.0f, maxDepth = 1.0f;
	};

	namespace detail
	{
		struct Tally
		{
			float minDepth = 0.0f, maxDepth = 1.0f;
			std::uint32_t world = 0, character = 0;
		};
		/// Most-used viewport by a weight (ties: the first one recorded, so the result never depends on which upload came last).
		template <class Weight>
		std::int32_t MostUsed(const Tally* a_tallies, std::uint32_t a_count, Weight a_weight)
		{
			std::int32_t best = -1;
			std::uint32_t bestWeight = 0;
			for (std::uint32_t i = 0; i < a_count; ++i) {
				const std::uint32_t w = a_weight(a_tallies[i]);
				if (w > bestWeight) {
					bestWeight = w;
					best = static_cast<std::int32_t>(i);
				}
			}
			return best;
		}
	}

	/// The rule (see the top of this file). a_record null: nothing recorded this frame. Updates a_history on a selection.
	[[nodiscard]] inline Selection Resolve(const Record* a_record, const WorldReference& a_world, History& a_history)
	{
		Selection s;
		s.minDepth = a_history.valid ? a_history.minDepth : 0.0f;
		s.maxDepth = a_history.valid ? a_history.maxDepth : 1.0f;
		if (!a_record || (a_record->uploadCount == 0 && a_record->groupCount == 0)) {
			s.outcome = Outcome::kNoPrepass;
			return s;
		}
		const Record& r = *a_record;
		for (std::uint32_t i = 0; i < r.uploadCount; ++i)
			if (IsMainCamera(r.uploads[i], a_world))
				s.mainMask |= 1u << i;
		const auto isMain = [&](std::int32_t a_upload) { return a_upload >= 0 && (s.mainMask >> a_upload) & 1u; };
		// Viewports of the main-camera draws, and draws per main upload.
		detail::Tally tallies[kMaxGroups]{};
		std::uint32_t tallyCount = 0;
		std::uint32_t perUpload[kMaxUploads]{};
		for (std::uint32_t i = 0; i < r.groupCount; ++i) {
			const auto& g = r.groups[i];
			const std::uint32_t n = g.world + g.character;
			if (!isMain(g.upload)) {
				s.otherDraws += n;
				continue;
			}
			s.mainDraws += n;
			s.worldDraws += g.world;
			s.characterDraws += g.character;
			perUpload[g.upload] += n;
			std::uint32_t t = 0;
			while (t < tallyCount && !(tallies[t].minDepth == g.minDepth && tallies[t].maxDepth == g.maxDepth))
				++t;
			if (t == tallyCount) {
				tallies[tallyCount].minDepth = g.minDepth;
				tallies[tallyCount].maxDepth = g.maxDepth;
				++tallyCount;
			}
			tallies[t].world += g.world;
			tallies[t].character += g.character;
		}
		if (s.mainMask == 0) {
			s.outcome = Outcome::kNoMainUpload;
			return s;
		}
		if (s.mainDraws == 0) {
			s.outcome = Outcome::kNoDraws;
			return s;
		}
		// The upload: the main-camera upload with the most world and character draws (ties: the first recorded).
		std::uint32_t best = 0;
		for (std::uint32_t i = 0; i < r.uploadCount; ++i)
			if (isMain(static_cast<std::int32_t>(i)) && perUpload[i] > best) {
				best = perUpload[i];
				s.upload = static_cast<std::int32_t>(i);
			}
		// The viewport: the most-used one among the main-camera world and character draws.
		const std::int32_t all = detail::MostUsed(tallies, tallyCount, [](const detail::Tally& t) { return t.world + t.character; });
		const std::int32_t world = detail::MostUsed(tallies, tallyCount, [](const detail::Tally& t) { return t.world; });
		const std::int32_t character = detail::MostUsed(tallies, tallyCount, [](const detail::Tally& t) { return t.character; });
		s.mixedViewports = tallyCount > 1;
		if (world >= 0) {
			s.worldMin = tallies[world].minDepth;
			s.worldMax = tallies[world].maxDepth;
		}
		if (character >= 0) {
			s.characterMin = tallies[character].minDepth;
			s.characterMax = tallies[character].maxDepth;
		}
		s.worldCharacterConflict = world >= 0 && character >= 0 && world != character;
		s.minDepth = tallies[all].minDepth;
		s.maxDepth = tallies[all].maxDepth;
		s.chosenDraws = tallies[all].world + tallies[all].character;
		s.outcome = Outcome::kSelected;
		a_history.valid = true;
		a_history.minDepth = s.minDepth;
		a_history.maxDepth = s.maxDepth;
		return s;
	}
}
