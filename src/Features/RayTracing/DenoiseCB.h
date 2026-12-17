#pragma once
// (R9 step 2, specs\spec-r9.md 2.2 item 4) Penumbra v2's constant buffer b1 (PointDenoiseCB): its layout and its fill as pure functions of
// named inputs (no engine, no D3D). A pure move out of RayTracing::FinishPointLightsV2 / FillCleanMotion / FillPointMotion, shared by the game
// and the offline dnreplay harness (precedent: S3.2's PointV2Plan.h, shared with plreplay / selftest-pv2plan).
// Proof that the move is exact: RayTracing::FinishPointLightsV2 runs the replaced inline fill once per session next to this one and compares
// the 448 bytes (log line "[RayTracing] (R9) PointDenoiseCB self-test", F12 "r9_cb_selftest"); the recorded-cb1 compare on the pl captures is
// the harness side (spec-r9 2.2 item 4 b).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace RayTracingDenoiseCB
{
	// (46b) Point-light shadows.
	struct alignas(16) PointDenoiseCB
	{
		float Params[4];  // emitter radius, this frame's weight in the history, flags (bits), max filter radius (px)
		float Extra[4];   // K, (46o) window-beam source slots (bits 0-31, 32-63 as uint bits), tan of the beam softness (0 = 46n)
		std::uint32_t Motion[16];  // (46d) per source slot one byte: history dropped this frame (0 keep .. 255 none), 4 slots per uint
		// (46x) Source slots with their own emitter radius (bits 0-31, 32-63; direct fills without a window spot), that radius,
		// (47x) the frame index (Smoother Shadow Edges' tap rotation).
		std::uint32_t Emitter[4];
		// (50a) Soft fill lights: per source slot one byte (4 per uint, as Motion) = the fill's emitter radius / kFillEmitterByteUnits
		// (0 = not a fill: the radius above / Params[0] as before).
		std::uint32_t FillEmitter[16];
		// (50f) Moving Characters: Clean Shadow History's moving test (read only by the PL_CLEAN variants; the others' cbuffer ends above):
		// the last rendered frame's jittered inverse view-projection, its unjittered view-projection and its previous unjittered one (the
		// matrices its motion vectors were written with; the last one translated to take positions relative to that frame's camera), and
		// xyz this frame's camera minus that frame's camera, w flags (bits, kCleanHistIsPrev).
		float CleanPrevInv[16];
		float CleanPrevCur[16];
		float CleanPrevPrev[16];
		float CleanParams[4];
		// (50g) Penumbra v2: Precise Surface Match (read only by PointDenoiseV2CS's PL_MATCH variants, which declare the PL_CLEAN constants
		// above too; every other variant's cbuffer ends earlier): the history frame's (the last denoised frame) jittered inverse view-
		// projection, relative to its camera (prevInvViewProj; Common.hlsli's PrevViewProj / CameraDelta are the same frame's).
		float MatchHistInv[16];
	};
	static_assert(alignof(PointDenoiseCB) == 16 && sizeof(PointDenoiseCB) % 16 == 0);
	static_assert(offsetof(PointDenoiseCB, FillEmitter) == 112 && offsetof(PointDenoiseCB, CleanPrevInv) == 176 && offsetof(PointDenoiseCB, MatchHistInv) == 384 &&
					  sizeof(PointDenoiseCB) == 448,
		"PointDenoiseCB must match PointDenoiseCS.hlsl / PointDenoiseV2CS.hlsl");

	inline constexpr std::uint32_t kSlots = 64;  // RayTracingPointLights::kMaxSources

	// PointDenoiseCB flag bits (Params[2] as uint), as RayTracing.cpp declares them.
	inline constexpr std::uint32_t kFlagHistory = 1u, kFlagDebug = 2u, kFlagMotion = 8u, kFlagWide = 32u, kFlagWideHistory = 64u, kFlagClean = 4096u,
								   kFlagCleanDetect = 8192u, kFlagFractional = 65536u, kFlagV2Off = 131072u, kFlagV2RR = 262144u, kFlagV2LenHistory = 524288u;
	inline constexpr std::uint32_t kCleanHistIsPrev = 2u;  // (50f) PointDenoise*CS PL_CLEAN: HistDist holds the last rendered frame's distances

	// (50f) The matrices the game wrote a frame's motion vectors with (recorded at every Prepass).
	struct MotionFrame
	{
		std::uint32_t frame = 0;  // State::frameCount (0 = empty)
		float invViewProj[16]{};
		float viewProjUnjittered[16]{};
		float prevViewProjUnjittered[16]{};
		double camera[3]{};
		double prevCamera[3]{};
	};

	/// (50f) The moving test's constants from the last rendered frame's record (a_record = null: no record of that frame, no test: false).
	/// a_camera = this frame's camera; a_histIsPrev = HistDist holds that frame's distances (it was denoised).
	inline bool FillCleanMotion(PointDenoiseCB& a_cb, const MotionFrame* a_record, const double (&a_camera)[3], bool a_histIsPrev)
	{
		if (!a_record)
			return false;
		const MotionFrame& r = *a_record;
		std::copy_n(r.invViewProj, 16, a_cb.CleanPrevInv);
		std::copy_n(r.viewProjUnjittered, 16, a_cb.CleanPrevCur);
		// Its previous view-projection takes positions relative to its previous camera: folded in, so it takes positions relative to that frame's
		// camera (position then = position now + camera - previous camera, as the game's previous world positions are for a static surface).
		const double d[3] = { r.camera[0] - r.prevCamera[0], r.camera[1] - r.prevCamera[1], r.camera[2] - r.prevCamera[2] };
		for (int row = 0; row < 4; ++row) {
			const float* m = r.prevViewProjUnjittered + row * 4;
			a_cb.CleanPrevPrev[row * 4 + 0] = m[0];
			a_cb.CleanPrevPrev[row * 4 + 1] = m[1];
			a_cb.CleanPrevPrev[row * 4 + 2] = m[2];
			a_cb.CleanPrevPrev[row * 4 + 3] = static_cast<float>(static_cast<double>(m[3]) + m[0] * d[0] + m[1] * d[1] + m[2] * d[2]);
		}
		for (int i = 0; i < 3; ++i)
			a_cb.CleanParams[i] = static_cast<float>(a_camera[i] - r.camera[i]);
		const std::uint32_t flags = a_histIsPrev ? kCleanHistIsPrev : 0u;
		std::memcpy(&a_cb.CleanParams[3], &flags, sizeof(float));
		return true;
	}

	/// (46d) Moving / new sources drop their history in proportion; (50f) summed (saturating) with the selections made since the last
	/// denoise (a_carry = null: no carry).
	inline void FillPointMotion(PointDenoiseCB& a_cb, const std::uint8_t* a_motion, const std::uint8_t* a_carry)
	{
		for (std::uint32_t s = 0; s < kSlots; ++s) {
			std::uint32_t m = a_motion[s];
			if (a_carry)
				m = std::min(255u, m + a_carry[s]);
			a_cb.Motion[s / 4] |= m << ((s % 4) * 8);
		}
	}

	/// Everything FinishPointLightsV2 put into b1 besides the two helpers above.
	struct PointInputs
	{
		float emitterSize = 0.0f;       // settings.PointLightsSize
		float historyWeight = 0.0f;     // kPointHistoryWeight (not read by PointDenoiseV2CS)
		float maxFilterRadius = 0.0f;   // kPointMaxFilterRadius
		bool history = false, debug = false, motion = false;
		bool clean = false, cleanUsed = false;  // plan.clean / plan.cleanUsed
		const MotionFrame* cleanRecord = nullptr;  // the last rendered frame's record, null = none (FillCleanMotion)
		double camera[3]{};                        // this frame's camera (pending.camera)
		bool cleanHistIsPrev = false;
		bool match = false;                    // plan.match
		const float* matchHistInv = nullptr;  // 16 floats (prevInvViewProj)
		bool fractional = false, wide = false, wideHistory = false, off = false, rr = false, lenHistory = false;
		std::uint32_t switchFlags = 0;  // plan.switchFlags
		std::uint32_t k = 0;            // pointK
		std::uint64_t beamMask = 0;
		float beamTan = 0.0f;  // PointBeamDenoiseTan() (only used with a beam)
		std::uint64_t emitterMask = 0;
		float emitterRadius = 0.0f;
		std::uint32_t frameIndex = 0;
		const std::uint8_t* slotMotion = nullptr;   // 64 bytes (selector SlotMotion)
		const std::uint8_t* motionCarry = nullptr;  // 64 bytes or null (pointMotionCarryOn)
		const std::uint8_t* fillEmitter = nullptr;  // 64 bytes (selector FillEmitterBytes)
	};

	/// The whole b1 of the Penumbra v2 chain (and of the RR / Off decode), byte for byte as the inline fill it replaced.
	inline PointDenoiseCB FillPoint(const PointInputs& a_in)
	{
		PointDenoiseCB cb{};
		cb.Params[0] = a_in.emitterSize;
		cb.Params[1] = a_in.historyWeight;
		std::uint32_t flags = (a_in.history ? kFlagHistory : 0u) | (a_in.debug ? kFlagDebug : 0u) | (a_in.motion ? kFlagMotion : 0u);
		if (a_in.clean)
			flags |= (FillCleanMotion(cb, a_in.cleanRecord, a_in.camera, a_in.cleanHistIsPrev) ? kFlagCleanDetect : 0u) | (a_in.cleanUsed ? kFlagClean : 0u);
		if (a_in.match && a_in.matchHistInv)
			std::copy_n(a_in.matchHistInv, 16, cb.MatchHistInv);
		if (a_in.fractional)
			flags |= kFlagFractional;
		flags |= (a_in.wide ? kFlagWide : 0u) | (a_in.wideHistory ? kFlagWideHistory : 0u);
		flags |= a_in.off ? kFlagV2Off : (a_in.rr ? kFlagV2RR : 0u);
		flags |= a_in.lenHistory ? kFlagV2LenHistory : 0u;
		flags |= a_in.switchFlags;
		std::memcpy(&cb.Params[2], &flags, sizeof(float));
		cb.Params[3] = a_in.maxFilterRadius;
		cb.Extra[0] = static_cast<float>(a_in.k);
		{
			const std::uint32_t lo = static_cast<std::uint32_t>(a_in.beamMask), hi = static_cast<std::uint32_t>(a_in.beamMask >> 32);
			std::memcpy(&cb.Extra[1], &lo, sizeof(float));
			std::memcpy(&cb.Extra[2], &hi, sizeof(float));
			cb.Extra[3] = a_in.beamMask ? a_in.beamTan : 0.0f;
		}
		cb.Emitter[0] = static_cast<std::uint32_t>(a_in.emitterMask);
		cb.Emitter[1] = static_cast<std::uint32_t>(a_in.emitterMask >> 32);
		std::memcpy(&cb.Emitter[2], &a_in.emitterRadius, sizeof(float));
		cb.Emitter[3] = a_in.frameIndex;
		if (a_in.slotMotion)
			FillPointMotion(cb, a_in.slotMotion, a_in.motionCarry);
		if (a_in.fillEmitter)
			for (std::uint32_t s = 0; s < kSlots; ++s)
				cb.FillEmitter[s / 4] |= static_cast<std::uint32_t>(a_in.fillEmitter[s]) << ((s % 4) * 8);
		return cb;
	}
}
