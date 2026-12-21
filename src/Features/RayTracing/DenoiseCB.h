#pragma once
// (R9 step 2, specs\spec-r9.md 2.2 item 4) Penumbra v2's constant buffer b1 (PointDenoiseCB): its layout and its fill as pure functions of
// named inputs (no engine, no D3D). A pure move out of RayTracing::FinishPointLightsV2 / FillCleanMotion / FillPointMotion, shared by the game
// and the offline dnreplay harness (precedent: S3.2's PointV2Plan.h, shared with plreplay / selftest-pv2plan).
// Proof that the move is exact: the once-per-session self-test against the replaced inline fill (R9, 20cb7efc1; removed
// after D2 with that inline copy, D2 cost audit) and the recorded-cb1 compare on the pl captures (the harness side, spec-r9 2.2 item 4 b).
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
	// (U1-3) (F2-D) RayTracing/PointNoAnswer.hlsli kPLFlagNaIdentity: the entry's surface identity (t28) was written this frame (the no-answer donor search reads it).
	inline constexpr std::uint32_t kFlagNaIdentity = 4194304u;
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
		bool naIdentity = false;        // (U1-3) (F2-D) Backend SurfIdSRV: the surface identity was written this frame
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
		flags |= a_in.naIdentity ? kFlagNaIdentity : 0u;  // (U1-3) (F2-D)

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

	// ---------------------------------------------------------------------------------------------------------------------------------
	// (R9 step 2, spec-r9 2.2 item 4) RayTracingCB b0 (CombineCB, Common.hlsli): its layout and the fills of every upload site of
	// RayTracing.cpp, as pure functions of named inputs. The sun's Penumbra chain (DenoiseTileCS, DenoiseSpatialCS, CombineCS's temporal part)
	// reads the sun fill; PrepareCS and the point-light denoisers read the point fill. Proof: R9 (20cb7efc1) ran the replaced inline fill once
	// per session and site next to these and compared the bytes; that self-test and the inline copies were removed after D2 (D2 cost audit).
	struct alignas(16) CombineCB
	{
		float InvViewProj[16];
		float Rect[4];          // camera-relative xy min / max of the ray-traced area
		float Band[4];          // x hand-off band width, y filter radius (px), z flags (bits), w temporal blend
		std::uint32_t Size[4];  // render width, height, debug view, frame
		float PrevViewProj[16];  // (45j) last combined frame's CameraViewProj
		float CameraDelta[4];    // (45j) camera position now minus then
		float Denoise[4];        // (45k) tan(cone), max radius px, max history, clamp sigmas
		float Extra[4];          // (45k) fade-in, blocker range, unused, (45l) max filter taps per side
		float Falloff[4];        // (45l) fall-off start, end, filter radius scale beyond the end, far pattern
		float ViewProjUnjittered[16];      // (45l) SIGMA motion vectors
		float PrevViewProjUnjittered[16];  // (45l)
		float CameraData[4];     // (45l) SIGMA viewZ (Util::GetCameraData)
		float SunDirection[4];   // (45l) to the sun, tan(cone)
	};
	static_assert(alignof(CombineCB) == 16 && sizeof(CombineCB) == 400 && offsetof(CombineCB, Size) == 96 && offsetof(CombineCB, SunDirection) == 384,
		"CombineCB must match Common.hlsli");

	// CombineCB flag bits (Band[2] as uint), as RayTracing.cpp declares them (tied there by static_assert).
	inline constexpr std::uint32_t kCombineDebug = 2u, kCombineSSS = 4u, kCombineHistoryValid = 32u, kCombineTraceSkipped = 64u, kCombinePenumbra = 128u,
								   kCombineBlockerDist = 256u, kCombineSpatial = 512u, kCombineDenoiseHalf = 1024u, kCombineSigma = 2048u,
								   kCombineFalloffDenoise = 4096u, kCombineMotionHistory = 16384u, kCombineNoHistorySmooth = 32768u,
								   kCombineSmoothTileRadius = 65536u;
	inline constexpr float kHandOffBand = 2048.0f;   // RayTracing.cpp kHandOffBand
	inline constexpr float kBlockerRange = 4096.0f;  // RayTracing.cpp kBlockerRange

	/// The camera part shared by the sun and the point fills: this frame's rays, the traced rect, last combined frame's view-projection and
	/// the camera delta (no history: this frame's view-projection, delta 0).
	struct CombineCamera
	{
		const float* invViewProj = nullptr;  // 16 (jittered, camera-relative)
		const float* rect = nullptr;         // 4
		bool prevValid = false;              // prevCameraValid
		const float* prevViewProj = nullptr;  // 16 (read when prevValid)
		const float* viewProj = nullptr;      // 16 this frame's CameraViewProj (read when !prevValid)
		double camera[3]{};
		double prevCamera[3]{};
	};

	inline void FillCombineCamera(CombineCB& a_cb, const CombineCamera& a_in)
	{
		std::memcpy(a_cb.InvViewProj, a_in.invViewProj, sizeof(a_cb.InvViewProj));
		std::copy_n(a_in.rect, 4, a_cb.Rect);
		if (a_in.prevValid) {
			std::copy_n(a_in.prevViewProj, 16, a_cb.PrevViewProj);
			a_cb.CameraDelta[0] = static_cast<float>(a_in.camera[0] - a_in.prevCamera[0]);
			a_cb.CameraDelta[1] = static_cast<float>(a_in.camera[1] - a_in.prevCamera[1]);
			a_cb.CameraDelta[2] = static_cast<float>(a_in.camera[2] - a_in.prevCamera[2]);
		} else {
			std::memcpy(a_cb.PrevViewProj, a_in.viewProj, sizeof(a_cb.PrevViewProj));
		}
	}

	inline void SetCombineFlags(CombineCB& a_cb, std::uint32_t a_flags) { std::memcpy(&a_cb.Band[2], &a_flags, sizeof(float)); }
	inline std::uint32_t CombineFlags(const CombineCB& a_cb)
	{
		std::uint32_t f;
		std::memcpy(&f, &a_cb.Band[2], sizeof(f));
		return f;
	}

	/// The point-light / interior frames' b0 (RayTracing::FinishPointLights' exterior path and the interior path): PrepareCS and the
	/// point-light denoisers read it (Common.hlsli).
	struct CombinePointInputs
	{
		CombineCamera camera;
		std::uint32_t width = 0, height = 0, debugView = 0, frame = 0;
	};

	inline CombineCB FillCombinePoint(const CombinePointInputs& a_in)
	{
		CombineCB cb{};
		FillCombineCamera(cb, a_in.camera);
		cb.Size[0] = a_in.width;
		cb.Size[1] = a_in.height;
		cb.Size[2] = a_in.debugView;
		cb.Size[3] = a_in.frame;
		return cb;
	}

	/// The sun frame's b0: Combine, the Penumbra denoiser (DenoiseTileCS / DenoiseSpatialCS / CombineCS's history) and SIGMA.
	struct CombineSunInputs
	{
		CombineCamera camera;
		const float* viewProjUnjittered = nullptr;      // 16 (fb.GetCameraViewProjUnjittered(0))
		const float* prevViewProjUnjittered = nullptr;  // 16 (read when camera.prevValid)
		bool rr = false, sigma = false;
		std::uint32_t smallFilterRadius = 0;  // quality.smallFilterRadius
		bool debug = false, combineSSS = false, traceSkipped = false, blockerDist = false;
		bool historyStage = false;  // Penumbra with its denoiser resources
		bool historyValid = false;  // history4Valid && prevCameraValid
		bool denoiseHalf = false, falloff = false;
		float coneTan = 0.0f;  // input.constants.toSun[3]
		float denoiseRadius = 0.0f, history = 0.0f, clampSigma = 0.0f;
		float fade = 0.0f;
		std::uint32_t denoiseTaps = 0;
		float falloffStart = 0.0f, falloffEnd = 0.0f, farDenoiseScale = 0.0f;
		std::uint32_t farPattern = 0;
		float cameraData[4]{};  // Util::GetCameraData()
		float toSun[3]{};
		std::uint32_t width = 0, height = 0, debugView = 0, frame = 0;
	};

	inline std::uint32_t CombineSunFlags(const CombineSunInputs& a_in)
	{
		std::uint32_t f = (a_in.debug ? kCombineDebug : 0u) | (a_in.combineSSS ? kCombineSSS : 0u) | (a_in.traceSkipped ? kCombineTraceSkipped : 0u) |
		                  (a_in.blockerDist ? kCombineBlockerDist : 0u);
		if (a_in.historyStage)
			f |= kCombinePenumbra | (a_in.historyValid ? kCombineHistoryValid : 0u) | kCombineSpatial | (a_in.denoiseHalf ? kCombineDenoiseHalf : 0u) |
			     (a_in.falloff ? kCombineFalloffDenoise : 0u) | kCombineMotionHistory | kCombineNoHistorySmooth | kCombineSmoothTileRadius;  // (47y) always on (48o)
		if (a_in.sigma)
			f |= kCombineSigma;
		return f;
	}

	inline CombineCB FillCombineSun(const CombineSunInputs& a_in)
	{
		CombineCB cb{};
		FillCombineCamera(cb, a_in.camera);
		cb.Band[0] = kHandOffBand;
		cb.Band[1] = (a_in.rr || a_in.sigma) ? 0.0f : static_cast<float>(a_in.smallFilterRadius);  // (45k) DLSS RR: no filter of ours at all
		std::memcpy(cb.ViewProjUnjittered, a_in.viewProjUnjittered, sizeof(cb.ViewProjUnjittered));
		if (a_in.camera.prevValid)
			std::copy_n(a_in.prevViewProjUnjittered, 16, cb.PrevViewProjUnjittered);
		else
			std::memcpy(cb.PrevViewProjUnjittered, a_in.viewProjUnjittered, sizeof(cb.PrevViewProjUnjittered));
		cb.Denoise[0] = a_in.coneTan;
		cb.Denoise[1] = a_in.denoiseRadius;
		cb.Denoise[2] = a_in.history;
		cb.Denoise[3] = a_in.clampSigma;
		cb.Extra[0] = a_in.fade;
		cb.Extra[1] = kBlockerRange;
		cb.Extra[3] = static_cast<float>(a_in.denoiseTaps);
		cb.Falloff[0] = a_in.falloff ? a_in.falloffStart : 0.0f;
		cb.Falloff[1] = a_in.falloff ? a_in.falloffEnd : 0.0f;
		cb.Falloff[2] = a_in.farDenoiseScale;
		cb.Falloff[3] = static_cast<float>(a_in.farPattern);
		std::copy_n(a_in.cameraData, 4, cb.CameraData);
		cb.SunDirection[0] = a_in.toSun[0];
		cb.SunDirection[1] = a_in.toSun[1];
		cb.SunDirection[2] = a_in.toSun[2];
		cb.SunDirection[3] = a_in.coneTan;
		SetCombineFlags(cb, CombineSunFlags(a_in));
		cb.Size[0] = a_in.width;
		cb.Size[1] = a_in.height;
		cb.Size[2] = a_in.debugView;
		cb.Size[3] = a_in.frame;
		return cb;
	}

	/// A later pass's b0 from the last uploaded one with this pass's render size (OverlayCS CHAR_VS_SCREEN).
	inline CombineCB WithRenderSize(const CombineCB& a_last, std::uint32_t a_width, std::uint32_t a_height)
	{
		CombineCB cb = a_last;
		cb.Size[0] = a_width;
		cb.Size[1] = a_height;
		return cb;
	}

	/// OverlayCS REFLECTION_OWNER: the render size, Size.z the composite's fallback is the dynamic cubemap, Size.w the owner texture exists.
	inline CombineCB FillReflectionOwner(const CombineCB& a_last, std::uint32_t a_width, std::uint32_t a_height, bool a_cubemap, bool a_owner)
	{
		CombineCB cb = WithRenderSize(a_last, a_width, a_height);
		cb.Size[2] = a_cubemap ? 1u : 0u;
		cb.Size[3] = a_owner ? 1u : 0u;
		return cb;
	}

	/// A b0 of its own for a pass outside the trace frame (the point-mask overlay): this frame's rays and the size only.
	inline CombineCB FillOverlayOnly(const float* a_invViewProj, std::uint32_t a_width, std::uint32_t a_height, std::uint32_t a_debugView, std::uint32_t a_frame)
	{
		CombineCB cb{};
		std::memcpy(cb.InvViewProj, a_invViewProj, sizeof(cb.InvViewProj));
		cb.Size[0] = a_width;
		cb.Size[1] = a_height;
		cb.Size[2] = a_debugView;
		cb.Size[3] = a_frame;
		return cb;
	}
}
