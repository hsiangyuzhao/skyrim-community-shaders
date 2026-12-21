#pragma once

// (53z) Ray-tracing occluder diagnostics: the CPU side of the debug output path (Shaders/DebugTools.hlsli; change both together).
//
// The debug variants of the production traces (TracePointLightsCS PL_DEBUG, TraceShadowsCS SUN_DEBUG) write what THEY decided into a
// per-pixel record (Debug Views "Characters: Shadow Blockers" / "Characters: RT Geometry") and, for one pixel, a probe record (the Ray
// Probe). This header holds the shared layouts, the part classes, and the probe decoder / writer. It has no game or D3D dependency, so
// tools/harness53z compiles it on its own for the unit test (synthetic record -> JSON / text).
//
// Precedent: UE5's ray-tracing debug view modes (Instances / Triangles / Hit Kind), NVIDIA Nsight Graphics' acceleration-structure viewer,
// PIX pixel history. None of them attaches to this hybrid D3D11 + D3D12 game; these are the in-engine equivalents.

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace RayProbe
{
	// --- Part classes (DebugTools.hlsli kPart*).
	enum PartClass : std::uint8_t
	{
		kPartNone = 0,
		kPartBody = 1,
		kPartHead = 2,
		kPartHair = 3,
		kPartEyes = 4,
		kPartBrows = 5,
		kPartHands = 6,
		kPartClothing = 7,
		kPartPhysics = 8,
		kPartOtherActor = 9,
		kPartStatic = 10,
		kPartFoliage = 11,
		kPartNoRay = 12,
		kPartUnknown = 13,
		kPartTransmit = 14,     // (54e) DebugTools.hlsli kPartTransmit: coverage transmittance, no single blocking hit (was kPartNoRay)
		kPartShadeOffset = 15,  // (54e) Own Body: Shading Offset (was kPartNoRay)
		kPartClasses
	};
	inline constexpr const char* kPartClassNames[kPartClasses] = { "none", "body skin", "head / face", "hair", "eyes", "brows / lashes / facial hair", "hands",
		"clothing / armour", "physics part", "other actor", "static world", "tree / foliage", "no ray (blocked by a rule)", "unknown (not in the table)", "coverage transmittance (no single hit)", "shading offset (no ray)" };
	[[nodiscard]] inline const char* PartClassName(std::uint32_t a_class) { return a_class < kPartClasses ? kPartClassNames[a_class] : "?"; }

	// --- Why a candidate did not block (DebugTools.hlsli kRule*).
	enum ReleaseRule : std::uint8_t
	{
		kRuleNone = 0,
		kRuleInside = 1,
		kRulePrimitive = 2,
		kRuleAlpha = 3,
		kRuleSmooth = 4,
		kRuleTMin = 5,
		kRuleCarrier = 6,
		kRuleFacing = 7,
		kRuleBelowSmooth = 8,
		kRuleNotOwn = 9,
		kRuleOwnTriInside = 10,  // (53ac)
		kRuleNear = 11,          // (53ai)
		kRuleSkinMap = 12,       // (54p item 5)
		kRuleSkinFade = 13,      // (V1 F2)
		kRules
	};
	inline constexpr const char* kRuleNames[kRules] = { "none", "inside hit (own body, leaving the body it entered; F6-1: own skin met from its back face, the start inside)", "primitive exclusion (the receiving triangle)",
		"alpha / faint strand (cut-out test let it through)", "left to the smooth-start ray", "nearer than the ray start (TMin / close contact)",
		"the light's carrier (carrier clearance)", "own-body facing rule (released or partial)", "below the smooth surface (own body not tested)",
		"not this query's (another actor / cut-out in the own-body query)",
		"the receiving triangle met from inside (the light above it: skipped, 53ac)",
		"the same stretch of skin within the facet scale (Own Body: Facet-Scale Hits Ignored, 53ai; F6-2: own skin nearer than 2 x the receiving triangle's longest edge)",
		"the receiver's own skin shape within the normal-map disagreement's release distance (Skin Facing From the Normal Map, 54p)",
		"the receiver's own skin: a near bump on the same stretch of skin, faded by the normal-map disagreement (Skin Facing: Fade Near Own Bumps, V1)" };
	[[nodiscard]] inline const char* RuleName(std::uint32_t a_rule) { return a_rule < kRules ? kRuleNames[a_rule] : "?"; }

	enum Verdict : std::uint8_t
	{
		kVerdictRejected = 0,
		kVerdictCommitted = 1,
		kVerdictNoted = 2,
		kVerdictListed = 3,
		kVerdictAccepted = 4,
		kVerdicts
	};
	inline constexpr const char* kVerdictNames[kVerdicts] = { "rejected", "COMMITTED (blocks)", "noted (kept for a later rule)", "listed (along-ray listing only)",
		"accepted (closest-hit query)" };
	[[nodiscard]] inline const char* VerdictName(std::uint32_t a_verdict) { return a_verdict < kVerdicts ? kVerdictNames[a_verdict] : "?"; }

	enum RayKind : std::uint8_t
	{
		kRayScene = 0,
		kRayCharacter = 1,
		kRayBody = 2,
		kRayOwnSmooth = 3,
		kRayReceiver = 4,
		kRayListScene = 5,
		kRayListChar = 6,
		kRaySunScene = 7,
		kRaySunChar = 8,
		kRayNear = 9,
		kRayKinds
	};
	inline constexpr const char* kRayKindNames[kRayKinds] = { "scene ray", "character ray", "own-body ray", "own-body smooth-start ray", "receiver probe",
		"listing: scene", "listing: characters", "sun scene ray", "sun character ray", "near-skip check" };
	[[nodiscard]] inline const char* RayKindName(std::uint32_t a_kind) { return a_kind < kRayKinds ? kRayKindNames[a_kind] : "?"; }

	// --- The class table (DebugTools.hlsli DbgTable): header words, then per TLAS instance uint2, then per member geometry one word.
	inline constexpr std::uint32_t kTableHeaderWords = 16;
	inline constexpr std::uint32_t kTableWordMode = 0, kTableWordPixel = 1, kTableWordSerial = 2, kTableWordCount = 3;
	inline constexpr std::uint32_t kViewNone = 0, kViewBlockers = 1, kViewGeometry = 2;
	inline constexpr std::uint32_t kViewReceiver = 3;  // (U1-2) Characters: Receiver Match (DebugTools.hlsli kDbgViewReceiver: the record's layout)
	inline constexpr std::uint32_t kLightStrongest = 0, kLightSun = 7;  // 1..6 = traced slot 1..6
	inline constexpr std::uint32_t kInstCharacter = 1, kInstNpc = 2, kInstMembers = 4;
	/// The table's mode word: view (bits 0-3), light (4-7), probe (bit 8), class filter (16-23, 0 = all).
	[[nodiscard]] constexpr std::uint32_t MakeMode(std::uint32_t a_view, std::uint32_t a_light, bool a_probe, std::uint32_t a_classFilter)
	{
		return (a_view & 0xFu) | ((a_light & 0xFu) << 4) | (a_probe ? 0x100u : 0u) | ((a_classFilter & 0xFFu) << 16);
	}
	[[nodiscard]] constexpr std::uint32_t InstanceWord(std::uint32_t a_class, std::uint32_t a_flags, std::uint32_t a_members)
	{
		return (a_class & 0xFFu) | ((a_flags & 0xFFu) << 8) | ((a_members & 0xFFFFu) << 16);
	}

	// --- The probe record (words).
	inline constexpr std::uint32_t kProbeMagic = 0x31425250u;  // "PRB1"
	inline constexpr std::uint32_t kProbeLights = 7;            // slots 0 - 5, the remainder ray (6)
	inline constexpr std::uint32_t kProbeLightBase = 128;
	inline constexpr std::uint32_t kProbeLightWords = 64;
	inline constexpr std::uint32_t kProbeCandBase = 1024;
	inline constexpr std::uint32_t kProbeCandPerLight = 64;
	inline constexpr std::uint32_t kProbeCandMax = 32;
	inline constexpr std::uint32_t kProbeCandWords = 12;
	inline constexpr std::uint32_t kProbeRecvLight = 7;
	inline constexpr std::uint32_t kProbeSun = 8192;
	inline constexpr std::uint32_t kProbeSunRays = 16;
	inline constexpr std::uint32_t kProbeSunRayWords = 16;
	inline constexpr std::uint32_t kProbeSunCandBase = 512;
	inline constexpr std::uint32_t kProbeSunCandMax = 96;
	inline constexpr std::uint32_t kProbeWords = 16384;
	inline constexpr std::uint32_t kProbeBytes = kProbeWords * 4;
	// The point record's per-light status bits (TracePointLightsCS kPLStatus*).
	inline constexpr std::uint32_t kStatusTraced = 1, kStatusSkip = 2, kStatusInto = 4, kStatusOwn = 8, kStatusCloth = 16, kStatusBody = 32, kStatusSmoothOwn = 64,
								   kStatusBeam = 128, kStatusCharTest = 256, kStatusCharCulled = 512, kStatusOwnLight = 1024, kStatusBelowSmooth = 2048,
								   kStatusSmoothRay = 4096, kStatusBlocked = 8192, kStatusCut = 16384, kStatusFirst = 32768,
								   kStatusBelowTested = 65536,  // (53ac) below the smooth surface, tested from the smooth start anyway
								   kStatusShadeOffset = 131072,  // (53ai) Own Body: Shading Offset scaled the sample (light word 50: the factor)
								   kStatusSoftTerm = 262144;  // (54n D1) Soft Terminator on Characters scaled the sample (light word 51: the factor)

	/// A TLAS instance as the probe frame wrote it (names copied on that frame only).
	struct InstanceName
	{
		std::string name;              // shape / static label ("" = unknown)
		std::uint32_t refID = 0;       // owning reference (statics)
		std::string category;          // Backend instance category name
		std::uint8_t partClass = kPartNone;
		bool character = false, npc = false;
		std::uint32_t owner = 0;       // character key
		std::vector<std::string> members;           // merged character BLAS: per geometry (GeometryIndex order)
		std::vector<std::uint8_t> memberClasses;
		// (54n E) Smooth Coarse Heads: the shape (own BLAS) / member is the Phong 1->4 copy: its primitive ids are sub-triangles, parent = prim >> 2.
		bool tess = false;
		std::vector<std::uint8_t> memberTess;
	};
	/// A traced point-light source slot (the selector's group), for the probe's light list.
	struct LightLabel
	{
		std::uint32_t slot = 0;        // source index - 1 (the shader's index is slot + 1)
		std::string label;             // strongest light's LIGH / base editor ID
		std::uint64_t censusId = 0;    // Light Census stable ID of the strongest light (0 = not available)
		std::string kind, category;
		bool native = false, spot = false;
		std::uint32_t members = 0;
		float radius = 0.0f, intensity = 0.0f;
		double pos[3]{};               // world
	};
	struct PixelReadback
	{
		bool valid = false;
		std::array<std::uint8_t, 4> rgba{};
	};
	/// Everything one probe frame produced (Backend::TakeProbeResult + RayTracing's labels).
	struct Capture
	{
		std::uint32_t serial = 0;
		std::uint32_t pixelX = 0, pixelY = 0, renderWidth = 0, renderHeight = 0;
		bool pointTraced = false, sunTraced = false;  // the debug variant of that trace ran on the probe frame
		std::vector<std::uint32_t> words;             // kProbeWords (missing = zeros)
		PixelReadback plVis, plIdx, plWide, plRem, sunVis;  // production outputs at the pixel (copied after the trace)
		std::vector<InstanceName> instances;          // TLAS order
		std::vector<LightLabel> lights;
		double camera[3]{};                           // world camera position (the record's positions are camera-relative)
	};
	struct Header
	{
		std::string build, time, location, rayTracing;
		nlohmann::json settings;  // free-form
	};
	struct Result
	{
		nlohmann::json json;
		std::string text;
		std::vector<std::string> mismatches;  // self-check failures (empty = the probe agrees with the production outputs)
		std::string summary;                  // one line for the status display
	};

	/// Decodes a probe frame. Never throws on a malformed record (it reports what it could not read).
	[[nodiscard]] Result Decode(const Capture& a_capture, const Header& a_header);
	/// Writes <dir>/ray-probe-<stamp>.json and .txt. False (o_error set) on an I/O failure.
	bool WriteFiles(const Result& a_result, const std::filesystem::path& a_dir, const std::string& a_stamp, std::string& o_error,
		std::filesystem::path* o_json = nullptr);
}
