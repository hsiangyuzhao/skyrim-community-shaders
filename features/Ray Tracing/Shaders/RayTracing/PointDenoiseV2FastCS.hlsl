// (53aa) "Penumbra v2: Fast Path" (Point Light Shadows > Advanced): the bit-exact twin of PointDenoiseV2CS.hlsl. Same inputs, same outputs,
// same arithmetic per value, less work; with the switch off PointDenoiseV2CS.hlsl runs unchanged. Proven identical bit for bit by replaying
// the same captured inputs through both (tools\plreplay plfast). What differs:
//   F1 packed taps (PointTapPackCS, t11): the 3x3, the probe and the wide pass read one R32G32_UINT texel per tap (ids, the four ray bytes)
//      instead of PLIdx + PLVis, all loads of a tap issued together (no load behind the plane test). The byte goes back to the float the
//      UNORM view returned through a 256-entry table read via an R8_UNORM view (UnormByte: the hardware's own conversion). Precedent: NRD / FidelityFX pack their
//      per-pixel inputs (PackViewZAndHistoryLength, the shadow denoiser's tile bit masks) to cut fetches.
//   F2 (measured, left out) slots 4 - 5 in the same set as slots 0 - 3: bit-exact, but on the replays the six-slot set was slower than two
//      sets (+0.1 .. +0.4 ms on the PL_WIDE variant: twice the live per-slot state, lower occupancy), so slots 4 - 5 stay a second set of four
//      (DenoiseSet6 with kSlots = 4; the per-slot values sit in float4 + float2 pairs, not float[6], which fxc kept in indexable registers).
//   F3 shared gathers: slots whose probe radius (youth) or wide pass (radius, taps) are equal read the same taps once (the tap positions
//      depend only on those and the per-pixel rotation); each slot keeps its own sums, added in the same order as before.
// (53ah) Soft-light cost switches under the Fast Path (Point Light Shadows > Point Lights > Advanced); none defined = the 53ae shader, same
// bytecode. Measured offline (tools\plreplay plsoft) on captured frames with a synthetic Soft fill light:
//   PL_COUNT      "Penumbra v2: Count Filter Work": per-frame counts in PLStats (u11; words 6 / 7 from PointDenoiseV2FixCS PL_COUNT).
//   PL_TILECLASS  "Penumbra v2: Tile Classification" (NRD SIGMA ClassifyTiles, FidelityFX Shadows tile classification): PointTileClassCS's
//                 per 8 x 8 tile and source record (t13, dilated 4 tiles = 32 px): no probe (its blocker ratio = the smallest blocked one
//                 within 32 px), no wide-pass taps where all samples of the source within 32 px are lit or all blocked (the result there is
//                 the 3x3's mean, 1 / 0, exactly; OutRadius unchanged).
//   PL_HISTSCALE  "Penumbra v2: History-Scaled Wide Pass" (REBLUR): see kHistTaps / kHistAgree.
//   PL_ENTRY      "Penumbra v2: Entry Without Double Work": no wide-pass taps on slots PointDenoiseV2FixCS rebuilds (kEntryLen); with
//   PL_TILEROT    one tap rotation per 8 x 8 block (coherent reads).
// (53aa) PL_HPLANE = "Penumbra v2: Fast Plane Test" (default off, not bit-exact): the plane distance of a tap from one homogeneous dot product
//   a . clip / m4 . clip (a = (N, -N.P) x InvViewProj, m4 its last row) instead of unprojecting the tap and dotting with N; equal in exact
//   arithmetic, different rounding. Only the 3x3 / probe / wide-pass weights of this pass use it.
// (53at) PL_WIDEMIP = "Penumbra v2: Half-Resolution Wide Filter" (Point Light Shadows > Point Lights > Advanced, default off): the wide pass of
//   slots 0 - 3 reads PointWideMipCS's 2 x 2 block means (t14) for radii of at least 4 px, with half the taps (see kMipRadius). Without it:
//   the 53aq shader exactly (all its code is inside #if defined(PL_WIDEMIP) blocks).
//
// (50b) Ray-traced point-light shadows: "Penumbra v2", the history-length-aware denoiser (Point Light Shadows > Denoiser), and the
// passes of the Off and DLSS RR choices. The old Penumbra denoiser (PointDenoiseCS.hlsl) is left exactly as it was.
//
// Same inputs as PointDenoiseCS (TracePointLightsCS: up to six slots per pixel, a source id and one ray's result each; the fractional
// encoding of Soft Hand-Off for Weak Lights), same outputs (OutVis / OutIdx / OutDist / OutWide: Lighting's t40 / t41 / t46 and next
// frame's history), plus per pixel and slot the history length n (OutLen, 4 bits per slot, slots 0 - 5; ping-pong with HistLen).
//
// Penumbra v2, per slot (SVGF / ReBLUR idea: the filter knows how many frames each pixel and light has accumulated):
//   - n comes with the history (the bilinear history taps that pass the distance test, the same source id); a slot whose source is new
//     this frame (PLMotion byte 255: a new or reassigned slot, or a light that jumped) has none. n counts up to kLenMax (15);
//   - youth y = 1 - n / kYouthFrames. The spatial pass: radius = min(the physical penumbra width (2 emitter q / (1 - q) for a point
//     light, blocker distance x 2 tan for a soft window beam; q = the blocked samples' distance ratio), lerp(PLParams.w, kYoungMaxRadius,
//     y)), Vogel-disc taps rotated by a per-pixel / per-frame hash (decorrelated from the trace's sampling): kYoungTaps for y >= 0.75,
//     kMidTaps for y >= 0.375, else kOldTaps (12, as the old filter). Never wider than the physical penumbra: contact shadows stay sharp.
//     Where the 3x3 agrees the wide pass runs only for a young slot or a partial history (0.02 .. 0.98); without a blocked sample in the
//     3x3 its blocker distance comes from the probe (kPoissonTaps taps at lerp(kProbeRadiusOld, kProbeRadiusYoung, y) px); none found = no
//     wide pass (the pixel is outside every penumbra). A young slot therefore starts from a wide, smooth estimate (the history fix of
//     RTAOTemporalCS: fading out as n grows, because the radius cap and the tap count shrink with y);
//   - temporal: the history is clamped to m +- kClampK sigma, sigma^2 = (m (1 - m) + 1 / Neff) / Neff (binary samples, m the spatial mean,
//     Neff its effective sample count; the 1 / Neff term keeps a band at m = 0 / 1 so a chance all-lit / all-blocked estimate does not snap
//     a penumbra history); n is decayed by how far the clamp moved the history (moved = |clamped - history| / band, n x (1 - moved));
//     this frame's weight a = max(1 / (n + 1), kMinWeight). This one rule replaces the old filter's HistoryDrop weighting, its 0.5 strong-
//     change rule, the moving-receiver exact snap and its minimum-radius special cases.
// Off (kPLFlagV2Off): the 3x3 plane-weighted mean only, no history (a reference: grainy).
// DLSS RR (kPLFlagV2RR): Lighting gets this frame's decoded rays (OutRaw / OutRawWide, nothing of ours: Ray Reconstruction cleans them);
//   OutVis / OutWide get a cheap filtered copy (the 3x3 mean with the clamped history, no wide pass) for the lit effects (Effect.hlsl reads
//   t40 / t46 there: RayTracing binds this copy for every effect draw and the raw rays again after it).
// Variants: PL_WIDE = slots 4 - 5 (K > 4 this frame), as PointDenoiseCS.
// (50e) PL_CLEAN = "Moving Characters: Clean Shadow History" for v2 (Point Light Shadows page). All its code is inside #if defined(PL_CLEAN)
// blocks: the preprocessed source of the variants without it is the 50d shader. kPLFlagCleanDetect: the moving test runs (motion vectors
// at t6; also for the Moving Pixels view with the switch off); kPLFlagClean: its result is used (48m's moving-receiver handling, fitted to v2):
//   - moving receiver: the motion vector the game wrote last frame where this pixel's surface was (two fixed-point steps from this pixel)
//     differs by more than max(kCleanResidualPx, kCleanResidualShare x the camera's own motion) from the camera's own motion over the same
//     frame interval (50f, CleanMoving; 50e compared it with this frame's camera reprojection). There only the motion-vector candidate (from this pixel)
//     is taken, with the strict distance test (kCleanTolScale x distance + kCleanTolBase) and at least kCleanMinTapWeight of valid taps,
//     else no history (n = 0: v2's young-slot path, wide and smooth); the 3x3, the probe and the wide pass take the strict plane test
//     (kCleanPlaneScale x distance + kCleanPlaneBase: taps of the floor, the background or the other leg do not count); the history length
//     n0 is at most kCleanMovingLen (this frame weighs at least 1 / 2); where the 3x3 agrees the history is clamped to it exactly;
//   - every pixel: the clamp band at most kCleanBandMax (a thin limb's 2 - 3 samples gave a band of +-0.75 .. 1: no clamp at all), and a
//     light that moved (PLMotion byte b < 255, a carried torch) keeps n0 x (1 - b / 255) of its history length (the old filter's HistoryDrop).
// (50g) PL_MATCH = "Penumbra v2: Precise Surface Match" (Point Light Shadows page). All its code is inside #if defined(PL_MATCH) blocks:
// the variants without it are the 50f shaders. With it:
//   - F1 every history tap is placed in space (its HistDist along the history frame's own jittered camera ray, PLMatchHistInv, moved into
//     this frame's camera space by CameraDelta) and must lie within kMatch* plane tolerance of this pixel's tangent plane (camera
//     reprojection), or of the plane through the best tap (motion-vector history: the surface moved along its normal by an amount the 2D
//     vectors do not give; that best tap within kMatchMotionAxes x its own motion of this plane), on top of the 50f distance gate. Where fewer than kMatchResolvedNeighbours of the 8 neighbours lie
//     on this pixel's tangent plane (grass, foliage, hair strands: no plane at pixel scale) only the 50f gate applies, as before;
//   - F2 a slot has history only where at least kMatchMinCoverage of the bilinear footprint passed, and its length n0 is scaled by that
//     share (the failing taps count as length 0);
//   - F3 (with kPLFlagClean) a moving receiver keeps accumulating: n0 <= max(1, its penumbra radius / its own motion, both in px), no exact
//     clamp to an agreeing 3x3; the motion-vector history is taken under the F2 rule instead of kCleanMinTapWeight;
//   - F5 the moving test calls a pixel "uncovered" (not moving) when the surface at its motion vector's source was clearly nearer (the
//     background a moving character has just uncovered): normal path, cyan in the Moving Pixels view, PLCleanCounter word 3.
// (50i) PL_STAB = "Penumbra v2: History Clamp From Filtered Neighbourhood" (Point Light Shadows page). All its code is inside #if defined(PL_STAB)
// blocks (the variants without it are the 50h shaders). This pass then stops before the temporal step and writes this frame's filtered
// result, the reprojected history and its length to scratch textures; PointDenoiseV2StabCS does the temporal step the way NRD's
// SIGMA_TemporalStabilization does it (history clamped to the moments of the filtered results around the pixel, antilag).
// (50i) PL_FILL = "Penumbra v2: Short-History Fill": this pass also writes each slot's wide-pass radius (u10, OutRadius); PointDenoiseV2FixCS
// rebuilds the slots with a history of at most 3 frames from a copy of the result (NRD history fix + anti-firefly), never wider than it.

#include "RayTracing/Common.hlsli"

cbuffer PointDenoiseCB : register(b1)
{
	float4 PLParams;  // x emitter radius, y unused here, z flags (asuint), w max filter radius of a converged slot (px)
	float4 PLExtra;   // x K, y / z window-beam source slots 0-31 / 32-63 (uint bits), w tan of the beams' angular size (0 = none soft)
	uint4 PLMotion[4];  // per source slot one byte: history dropped this frame (255 = new / reassigned / jumped: no history)
	uint4 PLEmitter;  // x / y source slots 0-31 / 32-63 with their own emitter radius (uint bits), z that radius (float bits), w frame
	uint4 PLFillEmitter[4];  // (50a) Soft fill lights: per source slot one byte = emitter radius / 2 units, 0 = none
#if defined(PL_CLEAN) || defined(PL_MATCH)
	// (50f) The moving test's interval: the motion vectors at t6 are the last rendered frame's (its point of view -> the frame before it).
	row_major float4x4 PLCleanPrevInv;   // that frame's CameraViewProjInverse (jittered, relative to its camera: rays through its pixel centres)
	row_major float4x4 PLCleanPrevCur;   // its CameraViewProjUnjittered (the "now" of its motion vectors)
	row_major float4x4 PLCleanPrevPrev;  // its CameraPreviousViewProjUnjittered, taking positions relative to its camera (the "then")
	float4 PLCleanParams;                // xyz this frame's camera - that frame's camera; w flags (asuint): kCleanHistIsPrev
#endif
#if defined(PL_MATCH)
	// (50g) The history frame's (the last denoised frame: it wrote HistDist / HistVis) CameraViewProjInverse, jittered, relative to its camera
	// (the rays through its pixel centres; Common.hlsli's PrevViewProj / CameraDelta are the same frame's).
	row_major float4x4 PLMatchHistInv;
#endif
};

Texture2D<unorm float4> PLVis : register(t0);
Texture2D<unorm float4> PLIdx : register(t1);
Texture2D<float> DepthMask : register(t2);
Texture2D<unorm float4> HistVis : register(t3);
Texture2D<unorm float4> HistIdx : register(t4);
Texture2D<float> HistDist : register(t5);
Texture2D<float2> PrevMotion : register(t6);
Texture2D<unorm float4> PLWide : register(t7);
Texture2D<unorm float4> HistWide : register(t8);
Texture2D<uint> HistLen : register(t9);
// (53s) Extra Lights Where Crowded: per 8 x 8 tile, 1 = some pixel within 32 px holds a source in slot 4 / 5 (PointWideTilesCS), with
// kPLFlagWideTiles; elsewhere this frame's slot 4 - 5 reads are skipped (they would only return empty ids: the same result).
Texture2D<uint> WideNear : register(t10);
// (53aa) F1: PointTapPackCS's per-pixel record of PLIdx / PLVis: x = the four slot ids (7 bits each, one byte per slot), y = the four ray bytes.
Texture2D<uint2> PLPacked : register(t11);
#if defined(PL_TILECLASS)
// (53ah) Penumbra v2: Tile Classification (PointTileClassCS, dilated by 4 tiles = 32 px): per 8 x 8 tile and source one byte (see there).
ByteAddressBuffer TileClass : register(t13);
#endif
#if defined(PL_WIDEMIP)
// (53at) Penumbra v2: Half-Resolution Wide Filter: PointWideMipCS's 2 x 2 block means (see there). The wide pass of slots 0 - 3 reads them
// where its radius is at least kMipRadius (4 px), with taps / kMipTapDiv (2) taps, at least kMipMinTaps (6); each tap counts as its block's pixels
// (the samples it averages). The block holding this pixel is skipped (this pixel's own sample has its centre weight). Measured (tools/plreplay
// plsoft): soft fills error to truth -7 .. -25 %, flicker -2 .. -22 %; synthetic moving shadow edges error +0.8 .. +3.3 % (flicker -16 %);
// main pass -0.1 .. -0.24 ms at 1080p where the wide pass runs. Default off (the moving-edge loss is measurable).
Texture2D<uint4> WideMip : register(t14);
static bool g_mipSet = false;  // the slot 0 - 3 set of this pixel (the slot 4 - 5 set keeps the full-resolution taps)
#	ifndef PL_MIP_RADIUS
#		define PL_MIP_RADIUS 4.0
#	endif
#	ifndef PL_MIP_TAPDIV
#		define PL_MIP_TAPDIV 2u
#	endif
static const float kMipRadius = PL_MIP_RADIUS;
static const uint kMipTapDiv = PL_MIP_TAPDIV;
#	ifndef PL_MIP_MINTAPS
#		define PL_MIP_MINTAPS 6u
#	endif
static const uint kMipMinTaps = PL_MIP_MINTAPS;
int MipSlot(uint a_word, uint a_id)
{
	int slot = -1;
	[unroll] for (int t = 3; t >= 0; --t)
		if (((a_word >> (8u * uint(t))) & 0xFFu) == a_id)
			slot = t;
	return slot;
}
#endif
#if defined(PL_COUNT)
// (53ah) Per frame (cleared before the pass): [0] (pixel, slot) probes, [1] (pixel, slot) wide passes, [2] wide-pass taps read (shared sweeps
// once), [3] wide passes skipped by Tile Classification (fully lit / umbra), [4] skipped by History-Scaled Wide Pass, [5] skipped by Entry
// Without Double Work, [6] / [7] PointDenoiseV2FixCS (PL_COUNT): pixels it rebuilt / slots it rebuilt. F7 rt_pl_dn_* counts, Diagnostics line.
RWByteAddressBuffer PLStats : register(u11);
static uint g_cProbe = 0u, g_cWide = 0u, g_cTaps = 0u, g_cTileSkip = 0u, g_cHistSkip = 0u, g_cEntrySkip = 0u;
#endif

RWTexture2D<unorm float4> OutVis : register(u0);
RWTexture2D<unorm float4> OutIdx : register(u1);
RWTexture2D<float> OutDist : register(u2);
RWTexture2D<unorm float4> DebugColor : register(u3);
RWTexture2D<unorm float4> OutWide : register(u4);
RWTexture2D<uint> OutLen : register(u5);
RWTexture2D<unorm float4> OutRaw : register(u6);
RWTexture2D<unorm float4> OutRawWide : register(u7);
#if defined(PL_CLEAN)
RWByteAddressBuffer PLCleanCounter : register(u8);  // (50f) per frame: [0] pixels with a traced light, [1] moving test run, [2] moving
#endif
#if defined(PL_STAB)
RWTexture2D<unorm float4> OutHist : register(u9);  // (50i) the reprojected history per slot 0 - 3 (PointDenoiseV2StabCS)
#endif
#if defined(PL_FILL)
// (50i) Per slot 5 bits: the radius of v2's wide pass (px, rounded, at most 31; 0 = none: no blocked ray around) -- how wide this pixel may
// be filtered without blurring its shadow edge past its physical penumbra. PointDenoiseV2FixCS limits its history-fix stride with it.
RWTexture2D<uint> OutRadius : register(u10);
#endif

// Flags (PLParams.z; the values PointDenoiseCS uses where they mean the same).
static const uint kPLFlagHistory = 1u;
static const uint kPLFlagDebug = 2u;
static const uint kPLFlagMotion = 8u;          // (47y) last frame's motion vectors at t6 (Keep Shadow History)
static const uint kPLFlagWide = 32u;
static const uint kPLFlagWideHistory = 64u;
static const uint kPLFlagFractional = 65536u;  // (49m) the trace's fractional encoding
static const uint kPLFlagV2Off = 131072u;      // (50b) Off
static const uint kPLFlagV2RR = 262144u;       // (50b) DLSS RR
static const uint kPLFlagLenHistory = 524288u; // (50b) t9 holds last frame's history lengths (else a history found counts kAssumedLen)
static const uint kPLFlagWideTiles = 1048576u; // (53s) t10 holds the slot 4 - 5 tile mask
// (53ax) "Penumbra v2: Follow Opening Softness": a soft window beam's slot (SoftBeam) under Softness From the Opening (53am: the cone up to
// 20 deg, each blocked sample encodes its own tan) gets the spatial kernel of its physical penumbra (blocker distance x 2 x the sample's tan)
// instead of the converged cap PLParams.w (12 px): the cap rises to the physical radius (still at most kYoungMaxRadius, never wider than the
// penumbra: contact shadows stay sharp), the taps to at least kMidTaps where it is wider than the cap, the probe reaches kProbeRadiusYoung,
// and the history-scaled shrink (53ah) shrinks from that radius rather than from the cap. NRD SIGMA's precedent: the blur radius is the
// penumbra estimate from the light's angular size x the blocker distance (here the opening's, per sample). Off: 53aw.
static const uint kPLFlagFollowOpening = 2097152u;
static bool g_wideNear = true;                 // (53s) this pixel's tile mask (true without kPLFlagWideTiles)

static const float kLenMax = 15.0;
static const float kAssumedLen = 4.0;      // a history without its length (the frame after a switch from Penumbra)
static const float kYouthFrames = 8.0;
static const float kYoungMaxRadius = 32.0;
static const uint kYoungTaps = 32u, kMidTaps = 24u, kOldTaps = 12u;
static const float kProbeRadiusOld = 12.0, kProbeRadiusYoung = 24.0;
static const float kClampK = 2.0;
static const float kMinWeight = 0.1;
static const float kHistLo = 0.02, kHistHi = 0.98;
static const float kMotionTryBelow = 0.5;
static const float kMotionTolerance = 8.0;
static const float kBeamBlockerRange = 2048.0;  // TracePointLightsCS: a soft beam's blocked sample is sqrt(blocker distance / this)
static const float2 kGoldenTurn = float2(-0.7373688, 0.6754903);  // cos / sin of the golden angle (2.3999632 rad)
static const uint kPoissonTaps = 12u;
static const float2 kPoisson[12] = {
	float2(-0.326212, -0.405810), float2(-0.840144, -0.073580), float2(-0.695914, 0.457137), float2(-0.203345, 0.620716),
	float2(0.962340, -0.194983), float2(0.473434, -0.480026), float2(0.519456, 0.767022), float2(0.185461, -0.893124),
	float2(0.507431, 0.064425), float2(0.896420, 0.412458), float2(-0.321940, -0.932615), float2(-0.791559, -0.597710)
};
static const uint kViewPLCandidates = 12u;
static const uint kViewPLSources = 13u;
static const uint kViewPLRaw = 14u;
static const uint kViewPLDenoised = 15u;
static const uint kViewPLCharNormal = 20u;  // (53v) RayTracing::DebugView::PLCharNormal: TracePointLightsCS wrote a normal colour into PLVis (PLIdx all 0xFF)
static const uint kViewPLFilterPath = 18u;
#if defined(PL_CLEAN)
static const uint kPLFlagClean = 4096u;        // (50e) the values PointDenoiseCS's PL_CLEAN uses
static const uint kPLFlagCleanDetect = 8192u;
static const float kCleanResidualPx = 1.5;
static const float kCleanResidualShare = 0.25;
static const float kCleanTolScale = 0.005;
static const float kCleanTolBase = 3.0;
static const float kCleanMinTapWeight = 0.75;
static const float kCleanPlaneScale = 0.002;
static const float kCleanPlaneBase = 1.0;
static const float kCleanMovingLen = 1.0;
static const float kCleanBandMax = 0.3;
static const uint kViewPLMoving = 17u;  // RayTracing::DebugView::PLMoving
static const uint kCleanHistIsPrev = 2u;  // (50f) PLCleanParams.w: HistDist holds the last rendered frame's distances (it was denoised)
#endif
#if defined(PL_MATCH)
// (50g) Precise Surface Match. The plane tolerance of a history tap (or a 3x3 neighbour), in units:
//   footprint x (kMatchTapNormalPx / max(|N.V|, kMatchGrazingNoV) + kMatchStaticMotionPx) + distance x kMatchDistPrecision.
// kMatchTapNormalPx = sqrt(2) px x sin(45 deg) = 1: the farthest bilinear tap (or diagonal neighbour) is sqrt(2) px from the point it
//   stands for; a tap of the same surface then lies off this pixel's tangent plane only by that separation times the error of the normal,
//   and a normal from one-sided depth differences at 1-px scale may be off by up to 45 deg (sin 45 deg). Divided by |N.V|: one pixel on
//   screen covers 1 / |N.V| footprints along a tilted surface.
// kMatchGrazingNoV = 0.25 (75.5 deg): below it a pixel spans more than 4 footprints of surface, its depth-derived normal comes from a single
//   depth step that long and the plane test stops being informative; the 50f distance gate, which every tap must pass too, bounds the
//   rest (the SVGF / ReBLUR practice of capping the slope term).
// kMatchStaticMotionPx = 1.5 = the moving test's kCleanResidualPx: a surface whose own motion stays below it counts as static (idle
//   breathing, a swaying arm), so its own displacement up to 1.5 footprints per frame (in any direction) must still pass.
// kMatchDistPrecision = 2^-11: HistDist is R16_FLOAT (11 significant bits: rounding <= 2^-11 of the value); the current depth (R32) is
//   far more precise.
// For scale: 200 units away at 1440p (footprint ~0.16 units), facing the camera: ~0.5 units; at |N.V| = 0.5: ~0.65 units. A strap, an
// armour lip or an arm a few units in front of the torso no longer passes (50f: 2 % + 8 = 12 units).
static const float kMatchTapNormalPx = 1.0;
static const float kMatchGrazingNoV = 0.25;
static const float kMatchStaticMotionPx = 1.5;
static const float kMatchDistPrecision = 1.0 / 2048.0;
// Motion-vector history: the surface's own displacement along its normal is at most its own displacement, of which the motion vectors show
// the lateral part (own motion, px x footprint); kMatchMotionAxes = sqrt(2) allows an equal part towards / away from the camera. Faster
// radial motion (walking straight at the camera) loses that history (young slot, v2's wide estimate) rather than take another surface's.
static const float kMatchMotionAxes = 1.41421356;
// At least 3 of the 8 neighbours on this pixel's tangent plane (same tolerance) = a surface resolved at pixel scale: a straight edge
// leaves 5 on its side, a convex corner 3; a 1-px blade, strand or wire leaves 2 (the two along it). Fewer: the plane test is not
// applied (only the 50f gate: grass and foliage keep their history as in 50f).
static const uint kMatchResolvedNeighbours = 3u;
// F2: the majority of the bilinear reconstruction footprint must belong to this surface for a history to exist; n0 x the passing share.
static const float kMatchMinCoverage = 0.5;
static const uint kMatchViewUncovered = 4u;  // movingState: uncovered (F5)
#endif

#if defined(PL_TILEROT)
#	ifndef PL_ROT_SHIFT
#		define PL_ROT_SHIFT 3
#	endif
static const uint kRotTileShift = PL_ROT_SHIFT;
#endif
#if defined(PL_HISTSCALE)
// (53ah) History-Scaled Wide Pass (REBLUR: the blur shrinks as the history grows). A converged slot (n0 >= kYouthFrames) with a partial
// history: no wide pass where the history lies inside this frame's 3x3 binomial band x kHistAgree (the clamp would not move it: the 3x3
// brings no evidence of change); elsewhere kHistTaps taps at radius min(physical, PLParams.w x kYouthFrames / n0).
#	ifndef PL_HS_TAPS
#		define PL_HS_TAPS 6
#	endif
#	ifndef PL_HS_AGREE
#		define PL_HS_AGREE 1.0
#	endif
#	ifndef PL_HS_RSCALE
#		define PL_HS_RSCALE 1
#	endif
static const uint kHistTaps = PL_HS_TAPS;
static const float kHistAgree = PL_HS_AGREE;
#endif
#if defined(PL_ENTRY)
// (53ah) Entry Without Double Work: a slot PointDenoiseV2FixCS will certainly rebuild (no history, or n0 < kEntryLen: its Stab length
// round(n0' x antilag + 1) <= 3 with n0' = round(2 n0) / 2 <= 2) gets no wide pass here; its radius (OutRadius) is still found.
static const float kEntryLen = 2.25;
#endif

#if defined(PL_WIDE)
static const bool kVariantWide = true;
#else
static const bool kVariantWide = false;
#endif

uint Pcg(uint a_v)
{
	const uint state = a_v * 747796405u + 2891336453u;
	const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}
float Hash(uint2 a_p, uint a_frame)
{
	return float(Pcg(a_p.x + Pcg(a_p.y + Pcg(a_frame))) >> 8) * (1.0 / 16777216.0);
}

uint4 Ids(float4 a_value)
{
	return uint4(a_value * 255.0 + 0.5) & 0x7Fu;
}

float3 Hue(uint a_id)
{
	const float h = frac(float(a_id) * 0.618034);
	return saturate(abs(frac(h + float3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
}

float Lit(float a_raw)
{
	const bool partial = (asuint(PLParams.z) & kPLFlagFractional) != 0u && a_raw >= (127.5 / 255.0);
	return a_raw >= 0.999 ? 1.0 : (partial ? saturate((a_raw * 255.0 - 128.0) / 126.0) : 0.0);
}

bool BlockerT(float a_raw, out float o_t)
{
	const bool fractional = (asuint(PLParams.z) & kPLFlagFractional) != 0u;
	o_t = a_raw * (fractional ? (255.0 / 127.0) : (255.0 / 254.0));
	return a_raw < (fractional ? (127.5 / 255.0) : 0.999);
}

// The slot (0 - 5) of a sample that holds this source, -1 = none. a_wide: its slots 4 - 5 ((0, 0, 1, 1) without them).
int FindSlot(uint4 a_ids, float4 a_wide, uint a_id)
{
	int slot = -1;
	if (a_id != 0u) {
		[unroll] for (int s = 3; s >= 0; --s)
			if (a_ids[s] == a_id)
				slot = s;
		if (kVariantWide && slot < 0) {
			const uint2 wideIds = uint2(a_wide.xy * 255.0 + 0.5) & 0x7Fu;
			slot = wideIds.x == a_id ? 4 : (wideIds.y == a_id ? 5 : -1);
		}
	}
	return slot;
}

float SlotValue(float4 a_vis, float4 a_wide, int a_slot)
{
	return a_slot < 4 ? a_vis[min(a_slot, 3)] : (a_slot == 4 ? a_wide.z : a_wide.w);
}

float4 WideAt(int2 a_q, uint a_flags)
{
	float4 w = float4(0.0, 0.0, 1.0, 1.0);
	[branch] if (kVariantWide && (a_flags & kPLFlagWide) && g_wideNear)
		w = PLWide[a_q];
	return w;
}

// (53aa) The slots of one set: four (slots 4 - 5 are a second set, as in PointDenoiseV2CS; see F2 in the header).
static const uint kSlots = 4u;

// (53aa) F1: the float an R8G8B8A8_UNORM view returns for byte a_b, from a 256-entry table the group reads at its start through an R8_UNORM
// view of the bytes 0 - 255 (UnormRamp, t12): the hardware's own UNORM -> float conversion, so the value is the one PLVis gave, bit for bit,
// whatever that conversion rounds to. (Arithmetic would not do: b x fl(1 / 255) is off by one ulp for 126 of the 256 bytes, and an exact
// correction needs `precise`, which fxc then spreads over the whole shader and changes its other instructions.)
Texture2D<unorm float> UnormRamp : register(t12);
groupshared float gsUnorm[256];

void FillUnormTable(uint a_gi)
{
	[unroll] for (uint j = 0u; j < 4u; ++j)
		gsUnorm[a_gi * 4u + j] = UnormRamp[uint2(a_gi * 4u + j, 0u)];
}

float UnormByte(uint a_b)
{
	return gsUnorm[a_b];
}

#if defined(PL_TILECLASS)
// (53ah) This pixel's tile record of source a_id (PointTileClassCS, after the 4-tile dilation): bits 0 - 4 the smallest blocked sample's
// distance ratio t as floor(t x 31) (31 with none), bit 5 some sample blocked, bit 6 some sample not fully lit, bit 7 some sample not
// blocked. kTileNoRecord for sources past kTileClassSources (no record: the 53ae probe runs for them).
static const uint kTileClassSources = 64u;
static const uint kTileNoRecord = 256u;
static const uint kTileBlocked = 32u, kTileNotLit = 64u, kTileNotBlocked = 128u;
uint TileRecord(int2 a_p, uint a_id)
{
	if (a_id == 0u || a_id > kTileClassSources)
		return kTileNoRecord;
	const uint tw = (Size.x + 7u) >> 3u;
	const uint tile = (uint(a_p.y) >> 3u) * tw + (uint(a_p.x) >> 3u);
	const uint s = a_id - 1u;
	return (TileClass.Load((tile * 16u + (s >> 2u)) * 4u) >> ((s & 3u) * 8u)) & 0xFFu;
}
#endif

uint4 PackedIds(uint a_word)
{
	return uint4(a_word, a_word >> 8u, a_word >> 16u, a_word >> 24u) & 0xFFu;
}

// SlotValue with the four ray bytes of a packed record.
float SlotValueP(uint a_visWord, float4 a_wide, int a_slot)
{
	return a_slot < 4 ? UnormByte((a_visWord >> (8u * uint(min(a_slot, 3)))) & 0xFFu) : (a_slot == 4 ? a_wide.z : a_wide.w);
}

// (53aa) Per-slot values (slots 0 - 3 in a; b unused by the four-slot sets) as vectors, not a float[6]: fxc keeps local arrays in indexable
// registers (x#) even where every index is a constant, which spilled on the PL_WIDE variant; with constant indices (every slot loop is
// unrolled) G / Set / Add pick one component.
struct S6
{
	float4 a;
	float2 b;
};
struct U6
{
	uint4 a;
	uint2 b;
};
S6 Fill6(float a_v)
{
	S6 r;
	r.a = a_v;
	r.b = a_v;
	return r;
}
U6 MakeU6(uint4 a_a, uint2 a_b)
{
	U6 r;
	r.a = a_a;
	r.b = a_b;
	return r;
}
float G(S6 a_v, uint a_s) { return a_s < 4u ? a_v.a[a_s & 3u] : a_v.b[a_s & 1u]; }
uint GU(U6 a_v, uint a_s) { return a_s < 4u ? a_v.a[a_s & 3u] : a_v.b[a_s & 1u]; }
void Set(inout S6 a_v, uint a_s, float a_x)
{
	if (a_s < 4u)
		a_v.a[a_s & 3u] = a_x;
	else
		a_v.b[a_s & 1u] = a_x;
}
void Add(inout S6 a_v, uint a_s, float a_x)
{
	if (a_s < 4u)
		a_v.a[a_s & 3u] += a_x;
	else
		a_v.b[a_s & 1u] += a_x;
}
void SetU(inout U6 a_v, uint a_s, uint a_x)
{
	if (a_s < 4u)
		a_v.a[a_s & 3u] = a_x;
	else
		a_v.b[a_s & 1u] = a_x;
}

uint SourceByte(uint4 a_table[4], uint a_id)
{
	const uint s = a_id - 1u;
	return (a_table[s >> 4u][(s >> 2u) & 3u] >> ((s & 3u) * 8u)) & 0xFFu;
}

bool SoftBeam(uint a_id)
{
	if (a_id == 0u || PLExtra.w <= 0.0)
		return false;
	const uint s = a_id - 1u;
	const uint word = s < 32u ? asuint(PLExtra.y) : asuint(PLExtra.z);
	return ((word >> (s & 31u)) & 1u) != 0u;
}

float SlotEmitter(uint a_id)
{
	const uint s = a_id - 1u;
	const uint word = s < 32u ? PLEmitter.x : PLEmitter.y;
	float emitter = ((word >> (s & 31u)) & 1u) != 0u ? asfloat(PLEmitter.z) : PLParams.x;
	const uint fill = SourceByte(PLFillEmitter, a_id);
	if (fill != 0u)
		emitter = float(fill) * 2.0;
	return emitter;
}

// The physical penumbra radius (px) of a slot from its blocked samples' distance ratio q (sqrt-encoded ratio squared), not capped
// below kYoungMaxRadius.
float PhysicalRadius(uint a_id, float a_q, float a_footprint)
{
	float width;
	[branch] if (SoftBeam(a_id))
		width = saturate(a_q) * kBeamBlockerRange * 2.0 * PLExtra.w;
	else {
		const float q = clamp(a_q, 0.0, 0.95);
		width = 2.0 * SlotEmitter(a_id) * q / (1.0 - q);
	}
	return clamp(0.5 * width / a_footprint, 1.0, kYoungMaxRadius);
}

// The history taps at prevPos: bilinear, each tap checked against the distance it should have; per slot of ids the sum of matching
// values (hv), weights (hw) and history lengths (hn). Returns the weight of the taps that passed the distance test.
// (53aa) Per slot of the set (a_ids; a_wideIds is not read with kSlots = 4) the same sums in the same order as PointDenoiseV2CS.
float HistoryTaps(float2 prevPos, float expected, float tolerance, uint4 a_ids, uint2 a_wideIds, bool a_wideHistory, bool a_len, int2 maxP, out S6 hv,
	out S6 hw, out S6 hn)
{
	const U6 ids = MakeU6(a_ids, a_wideIds);
	hv = Fill6(0.0);
	hw = Fill6(0.0);
	hn = Fill6(0.0);
	float valid = 0.0;
	const int2 base = int2(floor(prevPos));
	const float2 f = prevPos - float2(base);
	[unroll] for (int t = 0; t < 4; ++t)
	{
		const int2 o = int2(t & 1, t >> 1);
		const int2 q = clamp(base + o, int2(0, 0), maxP);
		const float hd = HistDist[q];
		const float bw = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
		[branch] if (hd > 0.0 && abs(hd - expected) <= tolerance && bw > 0.0)
		{
			valid += bw;
			const uint4 hid = Ids(HistIdx[q]);
			const float4 hvis = HistVis[q];
			float4 hwide = float4(0.0, 0.0, 1.0, 1.0);
			[branch] if (kVariantWide && a_wideHistory)
				hwide = HistWide[q];
			const uint lenBits = a_len ? HistLen[q] : 0u;
			[unroll] for (uint s = 0u; s < kSlots; ++s)
			{
				const int slot = FindSlot(hid, hwide, GU(ids, s));
				if (slot >= 0) {
					Add(hv, s, SlotValue(hvis, hwide, slot) * bw);
					Add(hw, s, bw);
					Add(hn, s, (a_len ? float((lenBits >> (4u * uint(slot))) & 15u) : kAssumedLen) * bw);
				}
			}
		}
	}
	return valid;
}

#if defined(PL_MATCH)
// (50g) The surface a history tap shows, in this frame's camera space: its distance from the history frame's camera along that frame's
// (jittered) ray through the tap's pixel centre -- exactly how the history frame's denoiser computed OutDist -- minus the camera's move.
float3 MatchHistPos(int2 a_q, float a_hd)
{
	const float2 uv = (float2(a_q) + 0.5) / float2(Size.xy);
	const float4 h = mul(PLMatchHistInv, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.5, 1.0));
	const float3 ray = h.xyz / h.w;
	return ray * (a_hd / max(length(ray), 1e-6)) - CameraDelta.xyz;
}

// (50g) HistoryTaps with the surface match (F1). Each tap passes the 50f gate (|HistDist - expected| <= tolerance) and, on a resolved surface,
// the plane test: a_anchored = false (camera reprojection: a static surface returns to exactly where it was) |N.(Y - P)| <= a_planeTol;
// a_anchored = true (motion-vector history: the surface moved, by an unknown amount along its normal, motion vectors being 2D) the taps
// must agree with the plane through the gated tap nearest to this pixel's tangent plane, |N.(Y - Y_best)| <= a_planeTol (a tap straddling
// the edge to another limb or the background fails), and that best tap itself must lie within a_anchorMax of this pixel's tangent plane
// (how far the surface can have moved along its normal: a static surface whose taps all show a nearer one -- the torso pixel an arm hid
// last frame -- finds nothing there either).
float HistoryTapsMatch(float2 prevPos, float expected, float tolerance, bool a_anchored, float a_anchorMax, float3 a_P, float3 a_N, float a_planeTol,
	bool a_resolved, uint4 a_ids, uint2 a_wideIds, bool a_wideHistory, bool a_len, int2 maxP, out S6 hv, out S6 hw, out S6 hn)
{
	const U6 ids = MakeU6(a_ids, a_wideIds);
	hv = Fill6(0.0);
	hw = Fill6(0.0);
	hn = Fill6(0.0);
	float valid = 0.0;
	const int2 base = int2(floor(prevPos));
	const float2 f = prevPos - float2(base);
	float planeDist[4] = { 0.0, 0.0, 0.0, 0.0 };
	bool gate[4] = { false, false, false, false };
	float anchor = 0.0, best = 3.4e38;
	[unroll] for (int t0 = 0; t0 < 4; ++t0)
	{
		const int2 o = int2(t0 & 1, t0 >> 1);
		const int2 q = clamp(base + o, int2(0, 0), maxP);
		const float hd = HistDist[q];
		const float bw = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
		gate[t0] = hd > 0.0 && abs(hd - expected) <= tolerance && bw > 0.0;
		[branch] if (gate[t0] && a_resolved)
		{
			planeDist[t0] = dot(a_N, MatchHistPos(q, hd) - a_P);
			if (abs(planeDist[t0]) < best) {
				best = abs(planeDist[t0]);
				anchor = planeDist[t0];
			}
		}
	}
	if (!a_anchored)
		anchor = 0.0;
	const bool anchorOk = abs(anchor) <= a_anchorMax;  // the surface cannot have moved along its normal by more than a_anchorMax
	[unroll] for (int t = 0; t < 4; ++t)
	{
		const int2 o = int2(t & 1, t >> 1);
		const int2 q = clamp(base + o, int2(0, 0), maxP);
		const float bw = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
		[branch] if (gate[t] && (!a_resolved || (anchorOk && abs(planeDist[t] - anchor) <= a_planeTol)))
		{
			valid += bw;
			const uint4 hid = Ids(HistIdx[q]);
			const float4 hvis = HistVis[q];
			float4 hwide = float4(0.0, 0.0, 1.0, 1.0);
			[branch] if (kVariantWide && a_wideHistory)
				hwide = HistWide[q];
			const uint lenBits = a_len ? HistLen[q] : 0u;
			[unroll] for (uint s = 0u; s < kSlots; ++s)
			{
				const int slot = FindSlot(hid, hwide, GU(ids, s));
				if (slot >= 0) {
					Add(hv, s, SlotValue(hvis, hwide, slot) * bw);
					Add(hw, s, bw);
					Add(hn, s, (a_len ? float((lenBits >> (4u * uint(slot))) & 15u) : kAssumedLen) * bw);
				}
			}
		}
	}
	return valid;
}
#endif

#if defined(PL_CLEAN)
// (50f) The moving test, like with like. The motion vectors at t6 belong to the last rendered frame: at its pixel q they hold where that
// frame's surface was one frame earlier (uv then - uv now, unjittered). 50e compared them with THIS frame's camera reprojection (this frame
// -> the last one): two different frame intervals, so uneven frame times or a turning camera made the whole screen "moving". Now q is
// found as before (two fixed-point steps of the vectors from this pixel: the body this pixel shows, also when it moved), and its vector is
// compared with the camera's own motion over the SAME interval, for the surface at q: its distance from last frame's denoiser (HistDist,
// when last frame was denoised; else this pixel's surface moved back by the camera), projected with the very matrices the game wrote the
// vectors with. A static surface then gives exactly the camera's vector whatever the frame times; only the surface's own motion is left.
// o_mc: q's position one frame back (the motion-vector history candidate, as in 50e).
#if defined(PL_MATCH)
// (50g) o_residualPx: the surface's own motion (px per frame), o_uncovered (F5): the surface at the vector's source qc was clearly nearer
// than this pixel's surface can have been (HistDist[qc] below the distance from that frame's camera by more than the motion-vector
// history's own same-surface gate, kCleanTolScale x distance + kCleanTolBase): this pixel was hidden behind it -- the background a moving
// character just uncovered inherits that character's vector at qc. Not moving then (normal path, its own colour in the view).
bool CleanMoving(int2 p, float3 P, out float2 o_mc, out float o_residualPx, out bool o_uncovered)
#else
bool CleanMoving(int2 p, float3 P, out float2 o_mc)
#endif
{
	const float2 size = float2(Size.xy);
	const float2 uvc = (float2(p) + 0.5) / size;
	float2 mc = uvc;
	int2 qc = int2(0, 0);
	[unroll] for (int ic = 0; ic < 2; ++ic)
	{
		qc = int2(clamp(mc, 0.0, 0.999999) * size);
		mc = uvc + PrevMotion[qc];
	}
	o_mc = mc;
	const float2 mv = mc - uvc;  // the game's vector at qc
	float3 Y = P + PLCleanParams.xyz;
	const float hd = (asuint(PLCleanParams.w) & kCleanHistIsPrev) ? HistDist[qc] : -1.0;
#if defined(PL_MATCH)
	{
		const float expectedThen = length(Y);
		o_uncovered = hd > 0.0 && hd < expectedThen - (expectedThen * kCleanTolScale + kCleanTolBase);
	}
#endif
	[branch] if (hd > 0.0)
	{
		const float2 uvq = (float2(qc) + 0.5) / size;
		const float4 h = mul(PLCleanPrevInv, float4(uvq.x * 2.0 - 1.0, 1.0 - uvq.y * 2.0, 0.5, 1.0));
		const float3 ray = h.xyz / h.w;
		const float rayLength = length(ray);
		if (rayLength > 1e-6)
			Y = ray * (hd / rayLength);
	}
	const float4 clipNow = mul(PLCleanPrevCur, float4(Y, 1.0));
	const float4 clipThen = mul(PLCleanPrevPrev, float4(Y, 1.0));
	float2 camera = mv;  // behind either camera: no verdict (not moving)
	if (clipNow.w > 1e-4 && clipThen.w > 1e-4)
		camera = float2(clipThen.x / clipThen.w - clipNow.x / clipNow.w, clipNow.y / clipNow.w - clipThen.y / clipThen.w) * 0.5;
	const float residualPx = length((mv - camera) * size);
	const float cameraPx = length(camera * size);
#if defined(PL_MATCH)
	o_residualPx = residualPx;
	return !o_uncovered && residualPx > max(kCleanResidualPx, kCleanResidualShare * cameraPx);
#else
	return residualPx > max(kCleanResidualPx, kCleanResidualShare * cameraPx);
#endif
}
#endif

struct PixelFrame
{
	int2 p;
	int2 maxP;
	float3 P;
	float3 N;
	float footprint;
	float planeTolerance;
	uint flags;
	float rotation;  // the taps' rotation (radians), per pixel and frame
#if defined(PL_CLEAN)
	bool moving;  // (50e) a moving receiver, used (kPLFlagClean)
#endif
#if defined(PL_MATCH)
	float ownMotion;  // (50g) a moving receiver's own motion (px per frame, CleanMoving's residual; 0 = not moving)
#endif
#if defined(PL_HPLANE)
	float4 planeA;  // (53aa) (N, -N.P) x InvViewProj: a tap's plane distance = planeA . clip / InvViewProj[3] . clip
#endif
};

// (53aa) The plane distance N.(X - P) of the surface at pixel a_q (depth a_d). PL_HPLANE: from the homogeneous form (not bit-exact).
float PlaneDistance(PixelFrame a_px, int2 a_q, float a_d)
{
#if defined(PL_HPLANE)
	const float2 uv = (float2(a_q) + 0.5) / float2(Size.xy);
	const float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, a_d, 1.0);
	return dot(a_px.planeA, clip) / dot(InvViewProj[3], clip);
#else
	return dot(a_px.N, RTPosition(a_q, a_d) - a_px.P);
#endif
}

// (53aa) One set of four slots (a_ids: slots 0 - 3, or slots 4 - 5 with zw = 0; a_wideIds unused with kSlots = 4); per slot
// exactly the steps of PointDenoiseV2CS's DenoiseSet. F3: the probes of slots with the same youth and the wide passes of slots with the same
// (radius, taps) share their taps. Returns per slot the visibility (o_res), the new history length (o_len), the radius / weight for the views.
void DenoiseSet6(PixelFrame a_px, uint4 a_ids, uint2 a_wideIds, S6 raw, S6 hv, S6 hw, S6 hn, out S6 o_res, out S6 o_len,
	out S6 o_radius, out S6 o_weight)
{
	const int2 p = a_px.p;
	const int2 maxP = a_px.maxP;
	const uint flags = a_px.flags;
	const bool offMode = (flags & kPLFlagV2Off) != 0u;
	const bool rrMode = (flags & kPLFlagV2RR) != 0u;
	const U6 ids = MakeU6(a_ids, a_wideIds);
#if defined(PL_CLEAN)
	const bool cleanOn = (flags & kPLFlagClean) != 0u;
	const bool cleanMoving = cleanOn && a_px.moving;  // (50e) the plane tolerance is already the strict one then
#endif
	// Per-slot results (indexable in the slot loops below).
	S6 resA = Fill6(1.0), lenA = Fill6(0.0), radA = Fill6(0.0),
	   wA = Fill6(1.0);

	// 1. 3x3: matching samples (plane weighted), their range and the blocked ones' distance ratio.
	S6 sum = Fill6(0.0), weights = Fill6(0.0), weights2 = Fill6(0.0), lo = Fill6(2.0), hi = Fill6(-1.0), qSum = Fill6(0.0), qCount = Fill6(0.0);
	[unroll] for (int k = 0; k < 9; ++k)
	{
		const int2 o = int2(k % 3 - 1, k / 3 - 1);
		const int2 q = clamp(p + o, int2(0, 0), maxP);
		const float dq = abs(DepthMask[q]);
		const uint2 packed = PLPacked[q];  // F1: issued with the depth read
		float wPlane = 0.0;
		if (!RTIsSky(dq))
			wPlane = exp(-abs(PlaneDistance(a_px, q, dq)) / a_px.planeTolerance);
		[branch] if (wPlane >= 0.05)
		{
			const uint4 idq = PackedIds(packed.x);
			const float4 wq = WideAt(q, flags);
			const float w = wPlane / (1.0 + float(o.x * o.x + o.y * o.y));
			[unroll] for (uint s = 0u; s < kSlots; ++s)
			{
				const int slot = FindSlot(idq, wq, GU(ids, s));
				if (slot >= 0) {
					const float r = SlotValueP(packed.y, wq, slot);
					const float v = Lit(r);
					Add(sum, s, v * w);
					Add(weights, s, w);
					Add(weights2, s, w * w);
					Set(lo, s, min(G(lo, s), v));
					Set(hi, s, max(G(hi, s), v));
					float t;
					if (BlockerT(r, t)) {
						Add(qSum, s, t * t);
						Add(qCount, s, 1.0);
					}
				}
			}
		}
	}

	// 2a. Per slot: the spatial mean of the 3x3, the history, the youth, and whether the wide pass runs (its blocker ratio from the 3x3, or
	// a probe below).
	S6 mA = Fill6(1.0), neffA = Fill6(1.0), hA = Fill6(0.0), n0A = Fill6(0.0), youthA = Fill6(0.0), qA = Fill6(-1.0);
	uint histMask = 0u, probeMask = 0u;
#if defined(PL_TILECLASS) || defined(PL_HISTSCALE) || defined(PL_ENTRY)
	uint noTapMask = 0u, entryMask = 0u, histSkipMask = 0u, histShrinkMask = 0u, tileSkipMask = 0u;  // (53ah)
#endif
	[unroll] for (uint s = 0u; s < kSlots; ++s)
	{
		Set(mA, s, 1.0);
		Set(neffA, s, 1.0);
		Set(hA, s, 0.0);
		Set(n0A, s, 0.0);
		Set(youthA, s, 0.0);
		Set(qA, s, -1.0);
		const uint id = GU(ids, s);
		[branch] if (id != 0u)
		{
			float m = G(weights, s) > 0.0 ? G(sum, s) / G(weights, s) : Lit(G(raw, s));
			float neff = G(weights2, s) > 0.0 ? G(weights, s) * G(weights, s) / G(weights2, s) : 1.0;
			Set(mA, s, m);
			Set(neffA, s, neff);
			[branch] if (offMode)
			{
				Set(resA, s, m);
			}
			else
			{
#if defined(PL_MATCH)
				// (50g) F2: a history only where the majority of the bilinear footprint passed; n0 x the passing share.
				const bool hasHist = (flags & kPLFlagHistory) != 0u && G(hw, s) >= kMatchMinCoverage && SourceByte(PLMotion, id) < 255u;
				const float coverage = saturate(G(hw, s));
#else
				const bool hasHist = (flags & kPLFlagHistory) != 0u && G(hw, s) >= 0.05 && SourceByte(PLMotion, id) < 255u;
#endif
				const float h = hasHist ? G(hv, s) / G(hw, s) : 0.0;
#if defined(PL_CLEAN)
				float n0 = hasHist ? clamp(G(hn, s) / G(hw, s), 0.0, kLenMax) : 0.0;
#if defined(PL_MATCH)
				n0 *= coverage;
#endif
				[branch] if (cleanOn)
				{
					// (50e) A light that moved keeps (1 - its PLMotion byte / 255) of the history length; a moving receiver at most kCleanMovingLen.
					n0 *= 1.0 - float(SourceByte(PLMotion, id)) / 255.0;
#if defined(PL_MATCH)
					// (50g) F3: a moving receiver keeps its history for as many frames as it needs to cross its penumbra (radius from the 3x3's
					// blocked samples, px / own motion, px per frame): an older history would show the shadow where the surface was. No blocked
					// sample in the 3x3: no penumbra to cross here (the binomial clamp handles a shadow edge arriving).
					if (cleanMoving && G(qCount, s) > 0.0)
						n0 = min(n0, max(1.0, PhysicalRadius(id, G(qSum, s) / G(qCount, s), a_px.footprint) / max(a_px.ownMotion, kCleanResidualPx)));
#else
					if (cleanMoving)
						n0 = min(n0, kCleanMovingLen);
#endif
				}
#else
#if defined(PL_MATCH)
				const float n0 = hasHist ? clamp(G(hn, s) / G(hw, s), 0.0, kLenMax) * coverage : 0.0;
#else
				const float n0 = hasHist ? clamp(G(hn, s) / G(hw, s), 0.0, kLenMax) : 0.0;
#endif
#endif
				const float youth = saturate(1.0 - n0 / kYouthFrames);
				histMask |= hasHist ? (1u << s) : 0u;
				Set(hA, s, h);
				Set(n0A, s, n0);
				Set(youthA, s, youth);

				// 2. The wide pass (not in the DLSS RR copy): where the 3x3 disagrees, the history is partial or the slot is young.
				[branch] if (!rrMode)
				{
					const bool disagree = G(hi, s) > G(lo, s);
					const bool partial = hasHist && h > kHistLo && h < kHistHi;
					const bool young = youth > 0.0;
					[branch] if (disagree || partial || young)
					{
#if defined(PL_TILECLASS) || defined(PL_HISTSCALE) || defined(PL_ENTRY)
						// (53ah) Whether the wide pass's taps run (else only its radius is found, for PointDenoiseV2FixCS's stride).
						bool taps = true;
						bool needRadius = true;  // the radius is still wanted without the taps (an entry slot Fix rebuilds)
#	if defined(PL_ENTRY)
						if (!hasHist || n0 < kEntryLen) {
							taps = false;
							entryMask |= 1u << s;
						}
#	endif
#	if defined(PL_HISTSCALE)
						[branch] if (taps && hasHist && n0 >= kYouthFrames && partial)
						{
							const float ne = max(neff, 1.0);
							const float band = kClampK * sqrt(saturate((saturate(m * (1.0 - m)) + 1.0 / ne) / ne)) * kHistAgree;
							if (abs(h - m) <= band) {
								taps = false;
								needRadius = false;
								histSkipMask |= 1u << s;
							} else
								histShrinkMask |= 1u << s;
						}
#	endif
#	if defined(PL_TILECLASS)
						const uint rec = TileRecord(p, id);
						// Every sample of this source within 32 px fully lit, or every one blocked: the wide pass returns the 3x3's mean (1 / 0)
						// exactly; only its taps are skipped (the radius stays: OutRadius is the same).
						if (taps && (rec & kTileNoRecord) == 0u && ((rec & kTileNotLit) == 0u || (rec & kTileNotBlocked) == 0u)) {
							taps = false;
							tileSkipMask |= 1u << s;
						}
#	endif
						if (!taps)
							noTapMask |= 1u << s;
						if (G(qCount, s) > 0.0)
							Set(qA, s, G(qSum, s) / G(qCount, s));
#	if defined(PL_TILECLASS)
						else if ((rec & kTileNoRecord) == 0u) {
							// The probe's answer from the tile record: the smallest blocked distance ratio within 32 px (none: no wide pass).
							const float tMin = float(rec & 31u) * (1.0 / 31.0);
							Set(qA, s, (rec & kTileBlocked) != 0u ? tMin * tMin : -1.0);
						}
#	endif
						else if (taps || needRadius)
							probeMask |= 1u << s;
#else
						if (G(qCount, s) > 0.0)
							Set(qA, s, G(qSum, s) / G(qCount, s));
						else
							probeMask |= 1u << s;  // the probe: below, shared by the slots of the same youth (F3)
#endif
					}
				}
			}
		}
	}

	float sn, cs;
	sincos(a_px.rotation, sn, cs);

	// 2b. The probe: kPoissonTaps taps; the blocked ones' distance ratio gives the radius (none: outside every penumbra). (F3) One sweep per
	// probe radius (= youth): the taps of slots with the same youth are the same pixels.
	// (53ax) Follow Opening Softness: a soft beam's slot probes as far as a young one (its penumbra may be wider than the old probe radius).
	S6 probeYA = youthA;
	[branch] if (flags & kPLFlagFollowOpening)
	{
		[unroll] for (uint fs = 0u; fs < kSlots; ++fs)
			if (((probeMask >> fs) & 1u) != 0u && SoftBeam(GU(ids, fs)))
				Set(probeYA, fs, 1.0);
	}
	uint pending = probeMask;
	[loop] while (pending != 0u)
	{
		const uint lead = firstbitlow(pending);
		float youthLead = 0.0;
		[unroll] for (uint gl = 0u; gl < kSlots; ++gl)
			if (gl == lead)
				youthLead = G(probeYA, gl);  // static indices: the per-slot arrays stay in registers
		uint group = 0u;
		[unroll] for (uint g = 0u; g < kSlots; ++g)
			if (((pending >> g) & 1u) != 0u && G(probeYA, g) == youthLead)
				group |= 1u << g;
		pending &= ~group;
#if defined(PL_COUNT)
		g_cProbe += countbits(group);
#endif
		const float probeRadius = lerp(kProbeRadiusOld, kProbeRadiusYoung, youthLead);
		[branch] if (countbits(group) == 1u)
		{
			// One slot (the common case): the 50b probe as it was, for that slot alone.
			uint id = 0u;
			[unroll] for (uint gi = 0u; gi < kSlots; ++gi)
				if (gi == lead)
					id = GU(ids, gi);
			float pqSum1 = 0.0, pqCount1 = 0.0;
			[loop] for (uint k = 0u; k < kPoissonTaps; ++k)
			{
				const float2 d = kPoisson[k];
				const int2 o = int2(round(float2(d.x * cs - d.y * sn, d.x * sn + d.y * cs) * probeRadius));
				const int2 qp = clamp(p + o, int2(0, 0), maxP);
				const float dq = abs(DepthMask[qp]);
				const uint2 packed = PLPacked[qp];  // F1
				[branch] if (!RTIsSky(dq))
				{
					const float wPlane = exp(-abs(PlaneDistance(a_px, qp, dq)) / a_px.planeTolerance);
					const float4 wq = WideAt(qp, flags);
					const int slot = wPlane >= 0.05 ? FindSlot(PackedIds(packed.x), wq, id) : -1;
					float t;
					if (slot >= 0 && BlockerT(SlotValueP(packed.y, wq, slot), t)) {
						pqSum1 += t * t;
						pqCount1 += 1.0;
					}
				}
			}
			const float q1 = pqCount1 > 0.0 ? pqSum1 / pqCount1 : -1.0;
			[unroll] for (uint go = 0u; go < kSlots; ++go)
				if (go == lead)
					Set(qA, go, q1);
			continue;
		}
		S6 pqSum = Fill6(0.0), pqCount = Fill6(0.0);
		[loop] for (uint k = 0u; k < kPoissonTaps; ++k)
		{
			const float2 d = kPoisson[k];
			const int2 o = int2(round(float2(d.x * cs - d.y * sn, d.x * sn + d.y * cs) * probeRadius));
			const int2 qp = clamp(p + o, int2(0, 0), maxP);
			const float dq = abs(DepthMask[qp]);
			const uint2 packed = PLPacked[qp];  // F1
			[branch] if (!RTIsSky(dq))
			{
				const float wPlane = exp(-abs(PlaneDistance(a_px, qp, dq)) / a_px.planeTolerance);
				const float4 wq = WideAt(qp, flags);
				const uint4 idq = PackedIds(packed.x);
				[unroll] for (uint s = 0u; s < kSlots; ++s)
				{
					[branch] if (((group >> s) & 1u) != 0u)
					{
						const int slot = wPlane >= 0.05 ? FindSlot(idq, wq, GU(ids, s)) : -1;
						float t;
						if (slot >= 0 && BlockerT(SlotValueP(packed.y, wq, slot), t)) {
							Add(pqSum, s, t * t);
							Add(pqCount, s, 1.0);
						}
					}
				}
			}
		}
		[unroll] for (uint s = 0u; s < kSlots; ++s)
			if (((group >> s) & 1u) != 0u)
				Set(qA, s, G(pqCount, s) > 0.0 ? G(pqSum, s) / G(pqCount, s) : -1.0);
	}

	// 2c. The wide pass radius and taps per slot; (F3) one sweep per (radius, taps): the Vogel disc's taps depend only on them and the
	// per-pixel rotation.
	U6 tapsA = MakeU6(uint4(0u, 0u, 0u, 0u), uint2(0u, 0u));
	uint wideMask = 0u;
	[unroll] for (uint sr = 0u; sr < kSlots; ++sr)
	{
		[branch] if (GU(ids, sr) != 0u && G(qA, sr) >= 0.0)
		{
			const float physical = PhysicalRadius(GU(ids, sr), G(qA, sr), a_px.footprint);
			const bool follow = (flags & kPLFlagFollowOpening) && SoftBeam(GU(ids, sr));  // (53ax) the cap rises to the physical penumbra
#if defined(PL_HISTSCALE)
			float cap = lerp(PLParams.w, kYoungMaxRadius, G(youthA, sr));
			if (follow)
				cap = max(cap, physical);
			const bool shrink = ((histShrinkMask >> sr) & 1u) != 0u;
#	if PL_HS_RSCALE
			if (shrink)
				cap = (follow ? max(PLParams.w, physical) : PLParams.w) * kYouthFrames / max(G(n0A, sr), kYouthFrames);  // (53ax) from the opening's penumbra
#	endif
			const float radius = min(physical, cap);
#else
			const float capY = lerp(PLParams.w, kYoungMaxRadius, G(youthA, sr));
			const float radius = min(physical, follow ? max(capY, physical) : capY);
#endif
			Set(radA, sr, radius);
#if defined(PL_TILECLASS) || defined(PL_HISTSCALE) || defined(PL_ENTRY)
			if (radius >= 1.5 && ((noTapMask >> sr) & 1u) == 0u) {
#else
			if (radius >= 1.5) {
#endif
				const float youth = G(youthA, sr);
#if defined(PL_HISTSCALE)
				SetU(tapsA, sr, shrink ? kHistTaps : (youth >= 0.75 ? kYoungTaps : (youth >= 0.375 ? kMidTaps : kOldTaps)));
#else
				SetU(tapsA, sr, youth >= 0.75 ? kYoungTaps : (youth >= 0.375 ? kMidTaps : kOldTaps));
#endif
				if (follow && radius > PLParams.w)
					SetU(tapsA, sr, max(GU(tapsA, sr), kMidTaps));  // (53ax) a kernel wider than the cap: not undersampled
				wideMask |= 1u << sr;
			}
		}
	}
#if defined(PL_COUNT) && (defined(PL_TILECLASS) || defined(PL_HISTSCALE) || defined(PL_ENTRY))
	g_cTileSkip += countbits(tileSkipMask);
	g_cHistSkip += countbits(histSkipMask);
	g_cEntrySkip += countbits(entryMask);
#endif
	pending = wideMask;
	[loop] while (pending != 0u)
	{
		const uint lead = firstbitlow(pending);
		float radius = 0.0;
		uint taps = 0u;
		[unroll] for (uint gl = 0u; gl < kSlots; ++gl)
		{
			if (gl == lead) {
				radius = G(radA, gl);
				taps = GU(tapsA, gl);
			}
		}
		uint group = 0u;
		[unroll] for (uint g = 0u; g < kSlots; ++g)
			if (((pending >> g) & 1u) != 0u && G(radA, g) == radius && GU(tapsA, g) == taps)
				group |= 1u << g;
		pending &= ~group;
#if defined(PL_COUNT)
		g_cWide += countbits(group);
		g_cTaps += taps;
#endif
		const float invR2 = 1.0 / (radius * radius);
#if defined(PL_WIDEMIP)
		const bool mipPass = g_mipSet && radius >= kMipRadius;
#endif
		[branch] if (countbits(group) == 1u)
		{
			// One slot (the common case): the 50b wide pass as it was, for that slot alone.
			uint id = 0u;
			float rawL = 1.0;
			[unroll] for (uint gi = 0u; gi < kSlots; ++gi)
			{
				if (gi == lead) {
					id = GU(ids, gi);
					rawL = G(raw, gi);
				}
			}
#if defined(PL_WIDEMIP)
			[branch] if (mipPass)
			{
				float wsumM = Lit(rawL), wwtM = 1.0, wwt2M = 1.0;
				const uint tapsM = max(taps / kMipTapDiv, kMipMinTaps);
				const int2 ownB = p >> 1;
				float2 dirM = float2(cs, sn);
				[loop] for (uint k = 0u; k < tapsM; ++k)
				{
					const float2 r = dirM * (sqrt((float(k) + 0.5) / float(tapsM)) * radius);
					dirM = float2(dirM.x * kGoldenTurn.x - dirM.y * kGoldenTurn.y, dirM.x * kGoldenTurn.y + dirM.y * kGoldenTurn.x);
					const int2 b = clamp(p + int2(round(r)), int2(0, 0), maxP) >> 1;
					const uint4 mt = WideMip[b];
					const float dq = asfloat(mt.w);
					[branch] if (any(b != ownB) && !RTIsSky(dq))
					{
						const int2 rep = b * 2;
						const float wPlane = exp(-abs(PlaneDistance(a_px, rep, dq)) / a_px.planeTolerance);
						const int slot = wPlane >= 0.05 ? MipSlot(mt.x, id) : -1;
						if (slot >= 0) {
							const float c = float((mt.z >> (8u * uint(slot))) & 0xFFu);
							const float2 rr = float2(rep) + 0.5 - float2(p);
							const float w = wPlane * exp(-1.5 * dot(rr, rr) * invR2) * c;
							wsumM += float((mt.y >> (8u * uint(slot))) & 0xFFu) * (1.0 / 255.0) * w;
							wwtM += w;
							wwt2M += c > 0.0 ? w * w / c : 0.0;
						}
					}
				}
				[unroll] for (uint gm = 0u; gm < kSlots; ++gm)
				{
					if (gm == lead) {
						Set(mA, gm, wsumM / wwtM);
						Set(neffA, gm, wwtM * wwtM / wwt2M);
					}
				}
				continue;
			}
#endif
			float wsum1 = Lit(rawL), wwt1 = 1.0, wwt21 = 1.0;
			float2 dir = float2(cs, sn);
			[loop] for (uint k = 0u; k < taps; ++k)
			{
				const float2 r = dir * (sqrt((float(k) + 0.5) / float(taps)) * radius);
				dir = float2(dir.x * kGoldenTurn.x - dir.y * kGoldenTurn.y, dir.x * kGoldenTurn.y + dir.y * kGoldenTurn.x);
				const int2 o = int2(round(r));
				const int2 qp = clamp(p + o, int2(0, 0), maxP);
				const float dq = abs(DepthMask[qp]);
				const uint2 packed = PLPacked[qp];  // F1
				[branch] if (any(o != 0) && !RTIsSky(dq))
				{
					const float wPlane = exp(-abs(PlaneDistance(a_px, qp, dq)) / a_px.planeTolerance);
					const float4 wq = WideAt(qp, flags);
					const int slot = wPlane >= 0.05 ? FindSlot(PackedIds(packed.x), wq, id) : -1;
					if (slot >= 0) {
						const float w = wPlane * exp(-1.5 * dot(r, r) * invR2);
						wsum1 += Lit(SlotValueP(packed.y, wq, slot)) * w;
						wwt1 += w;
						wwt21 += w * w;
					}
				}
			}
			const float m1 = wsum1 / wwt1;
			const float neff1 = wwt1 * wwt1 / wwt21;
			[unroll] for (uint go = 0u; go < kSlots; ++go)
			{
				if (go == lead) {
					Set(mA, go, m1);
					Set(neffA, go, neff1);
				}
			}
			continue;
		}
#if defined(PL_WIDEMIP)
		[branch] if (mipPass)
		{
			S6 wsumM = Fill6(0.0), wwtM = Fill6(1.0), wwt2M = Fill6(1.0);
			[unroll] for (uint zm = 0u; zm < 6u; ++zm)
				Set(wsumM, zm, Lit(G(raw, zm)));
			const uint tapsM = max(taps / kMipTapDiv, kMipMinTaps);
			const int2 ownB = p >> 1;
			float2 dirM = float2(cs, sn);
			[loop] for (uint k = 0u; k < tapsM; ++k)
			{
				const float2 r = dirM * (sqrt((float(k) + 0.5) / float(tapsM)) * radius);
				dirM = float2(dirM.x * kGoldenTurn.x - dirM.y * kGoldenTurn.y, dirM.x * kGoldenTurn.y + dirM.y * kGoldenTurn.x);
				const int2 b = clamp(p + int2(round(r)), int2(0, 0), maxP) >> 1;
				const uint4 mt = WideMip[b];
				const float dq = asfloat(mt.w);
				[branch] if (any(b != ownB) && !RTIsSky(dq))
				{
					const int2 rep = b * 2;
					const float wPlane = exp(-abs(PlaneDistance(a_px, rep, dq)) / a_px.planeTolerance);
					const float2 rr = float2(rep) + 0.5 - float2(p);
					const float wBase = wPlane * exp(-1.5 * dot(rr, rr) * invR2);
					[unroll] for (uint s = 0u; s < kSlots; ++s)
					{
						[branch] if (((group >> s) & 1u) != 0u)
						{
							const int slot = wPlane >= 0.05 ? MipSlot(mt.x, GU(ids, s)) : -1;
							if (slot >= 0) {
								const float c = float((mt.z >> (8u * uint(slot))) & 0xFFu);
								const float w = wBase * c;
								Add(wsumM, s, float((mt.y >> (8u * uint(slot))) & 0xFFu) * (1.0 / 255.0) * w);
								Add(wwtM, s, w);
								Add(wwt2M, s, c > 0.0 ? w * w / c : 0.0);
							}
						}
					}
				}
			}
			[unroll] for (uint sm = 0u; sm < kSlots; ++sm)
			{
				if (((group >> sm) & 1u) != 0u) {
					Set(mA, sm, G(wsumM, sm) / G(wwtM, sm));
					Set(neffA, sm, G(wwtM, sm) * G(wwtM, sm) / G(wwt2M, sm));
				}
			}
			continue;
		}
#endif
		S6 wsum = Fill6(0.0), wwt = Fill6(1.0), wwt2 = Fill6(1.0);
		[unroll] for (uint z = 0u; z < 6u; ++z)
		{
			Set(wsum, z, Lit(G(raw, z)));
			Set(wwt, z, 1.0);
			Set(wwt2, z, 1.0);
		}
		// Vogel disc: tap k at radius sqrt((k + 0.5) / taps), angle k x the golden angle, the whole disc turned per pixel / frame.
		float2 dir = float2(cs, sn);
		[loop] for (uint k = 0u; k < taps; ++k)
		{
			const float2 r = dir * (sqrt((float(k) + 0.5) / float(taps)) * radius);
			dir = float2(dir.x * kGoldenTurn.x - dir.y * kGoldenTurn.y, dir.x * kGoldenTurn.y + dir.y * kGoldenTurn.x);
			const int2 o = int2(round(r));
			const int2 qp = clamp(p + o, int2(0, 0), maxP);
			const float dq = abs(DepthMask[qp]);
			const uint2 packed = PLPacked[qp];  // F1
			[branch] if (any(o != 0) && !RTIsSky(dq))
			{
				const float wPlane = exp(-abs(PlaneDistance(a_px, qp, dq)) / a_px.planeTolerance);
				const float4 wq = WideAt(qp, flags);
				const uint4 idq = PackedIds(packed.x);
				[unroll] for (uint s = 0u; s < kSlots; ++s)
				{
					[branch] if (((group >> s) & 1u) != 0u)
					{
						const int slot = wPlane >= 0.05 ? FindSlot(idq, wq, GU(ids, s)) : -1;
						if (slot >= 0) {
							const float w = wPlane * exp(-1.5 * dot(r, r) * invR2);
							Add(wsum, s, Lit(SlotValueP(packed.y, wq, slot)) * w);
							Add(wwt, s, w);
							Add(wwt2, s, w * w);
						}
					}
				}
			}
		}
		[unroll] for (uint s = 0u; s < kSlots; ++s)
		{
			if (((group >> s) & 1u) != 0u) {
				Set(mA, s, G(wsum, s) / G(wwt, s));
				Set(neffA, s, G(wwt, s) * G(wwt, s) / G(wwt2, s));
			}
		}
	}

	// 3. Per slot: the temporal step.
	[unroll] for (uint st = 0u; st < kSlots; ++st)
	{
		[branch] if (GU(ids, st) != 0u && !offMode)
		{
			const float m = G(mA, st);
			const float neff = G(neffA, st);
			const bool hasHist = ((histMask >> st) & 1u) != 0u;
			const float h = G(hA, st);
			const float n0 = G(n0A, st);
#if defined(PL_STAB)
			// 3. (50i) PL_STAB: no temporal step in this pass. This frame's spatially filtered result m, the reprojected history h and its length
			// n0 go to PointDenoiseV2StabCS, which clamps h to the 5x5 moments of the FILTERED results (NRD SIGMA_TemporalStabilization: the
			// blur passes first, then the history clamped to the neighbourhood of the blurred signal). o_len = n0 (-1: no history), o_weight = h.
			Set(resA, st, m);
			Set(lenA, st, hasHist ? n0 : -1.0);
			Set(wA, st, h);
#else
			// 3. The history: the binomial clamp; n decayed by how far it moved the history; this frame's weight max(1 / (n + 1), kMinWeight).
			float n = 0.0;
			float value = m;
			[branch] if (hasHist)
			{
				const float ne = max(neff, 1.0);
#if defined(PL_CLEAN)
				float band = kClampK * sqrt(saturate((saturate(m * (1.0 - m)) + 1.0 / ne) / ne));
				float clamped;
				[branch] if (cleanOn)
				{
					// (50e) The band at most kCleanBandMax; a moving receiver whose 3x3 agrees: the history clamped to it exactly.
					band = min(band, kCleanBandMax);
#if defined(PL_MATCH)
					// (50g) F3: no exact clamp to an agreeing 3x3 any more: in a penumbra 9 single rays agree by chance often (at m = 0.9 in 39 % of
					// frames), and snapping a now same-surface history to that is grain; the binomial band (the 3x3's Neff ~ 7.7: +-0.26 at m = 1) stays.
					clamped = clamp(h, m - band, m + band);
#else
					clamped = (cleanMoving && G(weights, st) > 0.0 && G(hi, st) <= G(lo, st)) ? G(lo, st) : clamp(h, m - band, m + band);
#endif
				}
				else
					clamped = clamp(h, m - band, m + band);
#else
				const float band = kClampK * sqrt(saturate((saturate(m * (1.0 - m)) + 1.0 / ne) / ne));
				const float clamped = clamp(h, m - band, m + band);
#endif
				const float moved = abs(clamped - h) / max(band, 1e-3);
				n = n0 * saturate(1.0 - moved);
				const float a = max(1.0 / (n + 1.0), kMinWeight);
				value = lerp(clamped, m, a);
				Set(wA, st, a);
			}
			Set(resA, st, value);
			Set(lenA, st, min(n + 1.0, kLenMax));
#endif
		}
	}
	o_res = resA;
	o_len = lenA;
	o_radius = radA;
	o_weight = wA;
}

#if defined(PL_CLEAN)
// (50f) The per-pixel work; main (end of file) adds the group's counts to PLCleanCounter. o_count: x a traced light here, y the moving test
// ran, z moving; (50g) w uncovered (PL_MATCH).
#if defined(PL_MATCH)
void DenoisePixel(uint3 dtid, inout uint4 o_count) {
#else
void DenoisePixel(uint3 dtid, inout uint3 o_count) {
#endif
#else
void DenoisePixel(uint3 dtid) {  // (53aa) main (end of file) fills the UNORM table first
#endif
	const int2 p = int2(dtid.xy);
	if (any(dtid.xy >= Size.xy))
		return;
	const uint flags = asuint(PLParams.z);
	const bool wide = kVariantWide && (flags & kPLFlagWide) != 0u;
	const bool wideHistory = wide && (flags & kPLFlagWideHistory) != 0u;
	g_wideNear = !wide || (flags & kPLFlagWideTiles) == 0u || WideNear[uint2(p) >> 3] != 0u;  // (53s)
	const bool lenHistory = (flags & kPLFlagLenHistory) != 0u;
	const bool rrMode = (flags & kPLFlagV2RR) != 0u;
	const float4 idxRaw = PLIdx[p];
	const uint4 ids = Ids(idxRaw);
	const float4 wideRaw = WideAt(p, flags);
	const uint4 wideIds = uint4(Ids(float4(wideRaw.xy, 0.0, 0.0)).xy, 0u, 0u);
	const float depth = abs(DepthMask[p]);
	const float4 raw = PLVis[p];
	float4 result = 1.0;
	float2 wideResult = 1.0;
	float4 len = 0.0;
	float2 wideLen = 0.0;
	float dist = -1.0;
	float4 dbgRadius = 0.0, dbgWeight = 1.0;
#if defined(PL_STAB)
	float2 wideHist = 1.0;  // (50i) the wide slots' reprojected history (PointDenoiseV2StabCS)
#endif
#if defined(PL_FILL)
	float2 wideRadius = 0.0;  // (50i) the wide slots' filter radius (PointDenoiseV2FixCS)
#endif
#if defined(PL_CLEAN)
	uint movingState = 0u;  // (50e) Moving Pixels view: 1 moving + history taken, 2 moving + no history, 3 moving (switch off: detection only)
#endif

	[branch] if (!RTIsSky(depth) && (any(ids != 0u) || any(wideIds != 0u)))
	{
		PixelFrame px;
		px.p = p;
		px.flags = flags;
		px.P = RTPosition(p, depth);
		dist = length(px.P);
		px.maxP = int2(Size.xy) - 1;
#if defined(PL_TILEROT)
		// (53ah) Entry Without Double Work: one rotation of the probe / Vogel disc per kRotTile x kRotTile block (neighbouring threads read
		// neighbouring texels: cache coherent), still new every frame.
		px.rotation = 6.2831853 * Hash(uint2(p) >> kRotTileShift, PLEmitter.w);
#else
		px.rotation = 6.2831853 * Hash(uint2(p), PLEmitter.w);
#endif
		const float3 P = px.P;
		const int2 maxP = px.maxP;
		{
			const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
			const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
			const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
			const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - RTPosition(pl, dl) : RTPosition(pr, dr) - P;
			const float3 dy = abs(du - depth) < abs(dd - depth) ? P - RTPosition(pu, du) : RTPosition(pd, dd) - P;
			float3 N = cross(dy, dx);
			const float nl = length(N);
			N = nl > 1e-12 ? N / nl : (dist > 0.0 ? -P / dist : float3(0, 0, 1));
			px.N = N;
			px.footprint = max(length(RTPosition(pr, depth) - P), 1e-3);
		}
		px.planeTolerance = dist * 0.01 + 2.0;
#if defined(PL_HPLANE)
		px.planeA = mul(float4(px.N, -dot(px.N, P)), InvViewProj);  // (53aa) a_j = sum_i (N, -N.P)_i InvViewProj[i][j]
#endif
#if defined(PL_CLEAN)
		px.moving = false;
		o_count.x = 1u;
#endif
#if defined(PL_MATCH)
		px.ownMotion = 0.0;
		// (50g) F1: the history taps' plane tolerance (kMatch* constants) and whether this pixel's tangent plane describes its 3x3 (at least
		// kMatchResolvedNeighbours of the 8 neighbours on it, same tolerance: the neighbours are 1 - sqrt(2) px away like the bilinear taps).
		const float noV = abs(dot(px.N, P)) / max(dist, 1e-6);
		const float matchTol = px.footprint * (kMatchTapNormalPx / max(noV, kMatchGrazingNoV) + kMatchStaticMotionPx) + dist * kMatchDistPrecision;
		uint coplanar = 0u;
		[unroll] for (int kn = 0; kn < 9; ++kn)
		{
			const int2 qn = clamp(p + int2(kn % 3 - 1, kn / 3 - 1), int2(0, 0), maxP);
			const float dqn = abs(DepthMask[qn]);
			[branch] if (any(qn != p) && !RTIsSky(dqn))
			{
				if (abs(dot(px.N, RTPosition(qn, dqn) - P)) <= matchTol)
					++coplanar;
			}
		}
		const bool resolved = coplanar >= kMatchResolvedNeighbours;
		bool histAnchored = false;  // the taken history came from the motion vectors (anchored plane test)
		float histAnchorMax = matchTol;  // ... and the largest plane offset of its surface allowed there
#endif

		// History taps: the camera reprojection, (47y) last frame's motion vectors where it finds (almost) nothing.
		S6 hv = Fill6(0.0), hw = Fill6(0.0), hn = Fill6(0.0);  // (53aa) F2: all slots
		float2 histPos = 0.0;
		float histExpected = 0.0, histTolerance = 0.0;
		bool histTaken = false;
		[branch] if ((flags & kPLFlagHistory) && !(flags & kPLFlagV2Off))
		{
			const float4 prevClip = mul(PrevViewProj, float4(P + CameraDelta.xyz, 1.0));
			const float2 prevUv = prevClip.w > 1e-4 ? float2(prevClip.x / prevClip.w * 0.5 + 0.5, 0.5 - prevClip.y / prevClip.w * 0.5) : float2(-1.0, -1.0);
			const float expected = length(P + CameraDelta.xyz);
			const float tolerance = expected * 0.02 + 8.0;
			histExpected = expected;
			float tapWeight = 0.0;
#if defined(PL_CLEAN)
			// (50e) Moving Characters: Clean Shadow History: is the receiver moving? (50f) Its own motion over the motion vectors' interval
			// (CleanMoving), no longer last frame's vectors against this frame's camera reprojection.
			bool movingClean = false;
			[branch] if ((flags & kPLFlagCleanDetect) && all(prevUv >= 0.0) && all(prevUv < 1.0))
			{
				float2 mc;
#if defined(PL_MATCH)
				float ownMotion;
				bool uncovered;
				const bool moving = CleanMoving(p, P, mc, ownMotion, uncovered);
				movingState = moving ? 3u : (uncovered ? kMatchViewUncovered : 0u);
				o_count.w = uncovered ? 1u : 0u;
#else
				const bool moving = CleanMoving(p, P, mc);
				movingState = moving ? 3u : 0u;
#endif
				o_count.y = 1u;
				o_count.z = moving ? 1u : 0u;
				[branch] if (moving && (flags & kPLFlagClean))
				{
					// Only the motion-vector history, strictly; none otherwise. The strict plane test for the spatial passes.
					movingClean = true;
					px.moving = true;
					px.planeTolerance = dist * kCleanPlaneScale + kCleanPlaneBase;
					movingState = 2u;
#if defined(PL_MATCH)
					px.ownMotion = ownMotion;
#endif
					[branch] if (all(mc >= 0.0) && all(mc < 1.0))
					{
						const float tolc = expected * kCleanTolScale + kCleanTolBase;
						const float2 motionPos = mc * float2(Size.xy) - 0.5;
						S6 mv, mw, mn;
#if defined(PL_MATCH)
						// (50g) F1 anchored to the best tap; F2 replaces kCleanMinTapWeight (the majority of the footprint, then per slot).
						// The surface moved along its normal by at most kMatchMotionAxes x its own motion (CleanMoving residual, px) x footprint.
						const float anchorMax = matchTol + kMatchMotionAxes * ownMotion * px.footprint;
						const float motionWeight = HistoryTapsMatch(motionPos, expected, tolc, true, anchorMax, P, px.N, matchTol, resolved, ids, wideIds.xy, wideHistory,
							lenHistory, maxP, mv, mw, mn);
						if (motionWeight >= kMatchMinCoverage) {
							histAnchored = true;
							histAnchorMax = anchorMax;
#else
						const float motionWeight = HistoryTaps(motionPos, expected, tolc, ids, wideIds.xy, wideHistory, lenHistory, maxP, mv, mw, mn);
						if (motionWeight >= kCleanMinTapWeight) {
#endif
							hv = mv;
							hw = mw;
							hn = mn;
							histPos = motionPos;
							histTolerance = tolc;
							histTaken = true;
							movingState = 1u;
						}
					}
				}
			}
			[branch] if (!movingClean && all(prevUv >= 0.0) && all(prevUv < 1.0))
#else
			[branch] if (all(prevUv >= 0.0) && all(prevUv < 1.0))
#endif
			{
				histPos = prevUv * float2(Size.xy) - 0.5;
				histTolerance = tolerance;
				histTaken = true;
#if defined(PL_MATCH)
				tapWeight = HistoryTapsMatch(histPos, expected, tolerance, false, matchTol, P, px.N, matchTol, resolved, ids, wideIds.xy, wideHistory, lenHistory, maxP, hv, hw,
					hn);
#else
				tapWeight = HistoryTaps(histPos, expected, tolerance, ids, wideIds.xy, wideHistory, lenHistory, maxP, hv, hw, hn);
#endif
			}
#if defined(PL_CLEAN)
			[branch] if (!movingClean && (flags & kPLFlagMotion) && tapWeight < kMotionTryBelow)
#else
			[branch] if ((flags & kPLFlagMotion) && tapWeight < kMotionTryBelow)
#endif
			{
				const float2 uv = (float2(p) + 0.5) / float2(Size.xy);
				float2 m = (all(prevUv >= 0.0) && all(prevUv < 1.0)) ? prevUv : uv;
				[unroll] for (int i = 0; i < 2; ++i)
				{
					const int2 q = int2(clamp(m, 0.0, 0.999999) * float2(Size.xy));
					m = uv + PrevMotion[q];
				}
				[branch] if (all(m >= 0.0) && all(m < 1.0))
				{
					S6 mv, mw, mn;
					const float2 motionPos = m * float2(Size.xy) - 0.5;
#if defined(PL_MATCH)
					// (50g) Own motion here = the vectors' position minus the camera reprojection (px; none known behind the camera: 0, strict).
					const float ownPx = prevClip.w > 1e-4 ? length((m - prevUv) * float2(Size.xy)) : 0.0;
					const float motionAnchorMax = matchTol + kMatchMotionAxes * ownPx * px.footprint;
					const float motionWeight = HistoryTapsMatch(motionPos, expected, tolerance + kMotionTolerance, true, motionAnchorMax, P, px.N, matchTol,
						resolved, ids, wideIds.xy, wideHistory, lenHistory, maxP, mv, mw, mn);
#else
					const float motionWeight = HistoryTaps(motionPos, expected, tolerance + kMotionTolerance, ids, wideIds.xy, wideHistory, lenHistory, maxP, mv, mw, mn);
#endif
					if (motionWeight > tapWeight) {
#if defined(PL_MATCH)
						histAnchored = true;
						histAnchorMax = motionAnchorMax;
#endif
						hv = mv;
						hw = mw;
						hn = mn;
						histPos = motionPos;
						histTolerance = tolerance + kMotionTolerance;
						histTaken = true;
					}
				}
			}
		}

		// (53aa) Slots 0 - 3 (F3: shared gathers within the set); slots 4 - 5 below.
		S6 raw6;
		raw6.a = raw;
		raw6.b = wideRaw.zw;
		S6 res6, len6, rad6, w6;  // (outputs)
#if defined(PL_WIDEMIP)
		g_mipSet = true;
#endif
		DenoiseSet6(px, ids, wideIds.xy, raw6, hv, hw, hn, res6, len6, rad6, w6);
#if defined(PL_WIDE)
		// Slots 4 - 5 as a second set of four (ids zw = 0), their history taps at the history position taken: the 50b order.
		[branch] if (wide && any(wideIds != 0u))
		{
			S6 hv2 = Fill6(0.0), hw2 = Fill6(0.0), hn2 = Fill6(0.0);
			const uint4 wideSet = uint4(wideIds.xy, 0u, 0u);
			[branch] if (histTaken)
#if defined(PL_MATCH)
				HistoryTapsMatch(histPos, histExpected, histTolerance, histAnchored, histAnchorMax, P, px.N, matchTol, resolved, wideSet, uint2(0u, 0u), wideHistory,
					lenHistory, maxP, hv2, hw2, hn2);
#else
				HistoryTaps(histPos, histExpected, histTolerance, wideSet, uint2(0u, 0u), wideHistory, lenHistory, maxP, hv2, hw2, hn2);
#endif
			S6 raw2 = Fill6(1.0);
			raw2.a = float4(wideRaw.zw, 1.0, 1.0);
			S6 r2, l2, d2, w2;
#if defined(PL_WIDEMIP)
			g_mipSet = false;
#endif
			DenoiseSet6(px, wideSet, uint2(0u, 0u), raw2, hv2, hw2, hn2, r2, l2, d2, w2);
			res6.b = r2.a.xy;
			len6.b = l2.a.xy;
			rad6.b = d2.a.xy;
			w6.b = w2.a.xy;
		}
#endif
		result = float4(G(res6, 0), G(res6, 1), G(res6, 2), G(res6, 3));
		len = float4(G(len6, 0), G(len6, 1), G(len6, 2), G(len6, 3));
		dbgRadius = float4(G(rad6, 0), G(rad6, 1), G(rad6, 2), G(rad6, 3));
		dbgWeight = float4(G(w6, 0), G(w6, 1), G(w6, 2), G(w6, 3));
		[branch] if (wide && any(wideIds != 0u))
		{
			wideResult = float2(G(res6, 4), G(res6, 5));
			wideLen = float2(G(len6, 4), G(len6, 5));
#if defined(PL_STAB)
			wideHist = float2(G(w6, 4), G(w6, 5));
#endif
#if defined(PL_FILL)
			wideRadius = float2(G(rad6, 4), G(rad6, 5));
#endif
		}
	}

#if defined(PL_STAB)
	// (50i) PL_STAB: u0 (bound to a scratch texture) = the spatially filtered result per slot, u9 = the reprojected history, u4 (scratch) =
	// slots 4 - 5 (filtered, history), u5 = per slot 5 bits: the history length n0 x 2 rounded (0 - 30; NRD keeps integer lengths too,
	// PackViewZAndHistoryLength), 31 = no history. PointDenoiseV2StabCS writes the real OutVis / OutWide / OutLen from them.
	OutVis[p] = saturate(result);
	OutIdx[p] = idxRaw;
	OutDist[p] = dist;
	OutHist[p] = saturate(dbgWeight);
	[branch] if (wide)
		OutWide[p] = float4(saturate(wideResult), saturate(wideHist));
	{
		const uint4 c4 = len < 0.0 ? 31u : uint4(min(round(len * 2.0), 30.0));
		const uint2 c2 = wideLen < 0.0 ? 31u : uint2(min(round(wideLen * 2.0), 30.0));
		OutLen[p] = c4.x | (c4.y << 5u) | (c4.z << 10u) | (c4.w << 15u) | (c2.x << 20u) | (c2.y << 25u);
	}
#else
	OutVis[p] = saturate(result);
	OutIdx[p] = idxRaw;
	OutDist[p] = dist;
	[branch] if (wide)
		OutWide[p] = float4(wideRaw.xy, saturate(wideResult));
	{
		const uint4 l4 = uint4(round(len));
		const uint2 l2 = uint2(round(wideLen));
		OutLen[p] = (l4.x & 15u) | ((l4.y & 15u) << 4u) | ((l4.z & 15u) << 8u) | ((l4.w & 15u) << 12u) | ((l2.x & 15u) << 16u) | ((l2.y & 15u) << 20u);
	}
#endif
#if defined(PL_FILL)
	{
		const uint4 r4 = uint4(min(round(dbgRadius), 31.0));
		const uint2 r2 = uint2(min(round(wideRadius), 31.0));
		OutRadius[p] = r4.x | (r4.y << 5u) | (r4.z << 10u) | (r4.w << 15u) | (r2.x << 20u) | (r2.y << 25u);
	}
#endif
	// DLSS RR: Lighting reads this frame's decoded rays (empty slots lit).
	[branch] if (rrMode)
	{
		float4 lit = 1.0;
		[unroll] for (uint s = 0u; s < 4u; ++s)
			lit[s] = ids[s] != 0u ? Lit(raw[s]) : 1.0;
		OutRaw[p] = lit;
		[branch] if (wide)
			OutRawWide[p] = float4(wideRaw.xy, wideIds.x != 0u ? Lit(wideRaw.z) : 1.0, wideIds.y != 0u ? Lit(wideRaw.w) : 1.0);
	}

	[branch] if (flags & kPLFlagDebug)
	{
		const uint view = Size.z;
		float4 debug = 0.0;
		if (view == kViewPLCandidates) {
			const uint4 bytes = uint4(idxRaw * 255.0 + 0.5);
			const uint n = ((bytes.x >> 7) & 1u) | (((bytes.y >> 7) & 1u) << 1) | (((bytes.z >> 7) & 1u) << 2);
			if (n == 1u)
				debug = float4(0.1, 1.0, 0.2, 0.45);
			else if (n == 2u)
				debug = float4(1.0, 0.9, 0.1, 0.5);
			else if (n >= 3u && n <= 4u)
				debug = float4(1.0, 0.5, 0.0, 0.55);
			else if (n > 4u)
				debug = float4(1.0, 0.1, 0.05, 0.6);
		} else if (view == kViewPLSources) {
			if (ids.x != 0u) {
				debug = float4(Hue(ids.x), 0.55);
				const uint d = (uint(p.x) + uint(p.y)) % 12u;
				if (ids.y != 0u && d < 3u)
					debug = float4(Hue(ids.y), 0.6);
				else if (ids.z != 0u && d == 6u)
					debug = float4(Hue(ids.z), 0.6);
				else if (ids.w != 0u && d == 9u)
					debug = float4(Hue(ids.w), 0.6);
				else if (wideIds.x != 0u && d == 4u)
					debug = float4(Hue(wideIds.x), 0.6);
				else if (wideIds.y != 0u && d == 11u)
					debug = float4(Hue(wideIds.y), 0.6);
			}
		} else if (view == kViewPLCharNormal) {
			// (53v) Character Smooth Normal: the trace's colour where it marked the pixel (every PLIdx byte 0xFF), nothing elsewhere.
			if (all(uint4(PLIdx[p] * 255.0 + 0.5) == 255u))
				debug = float4(PLVis[p].rgb, 1.0);
		} else if (view == kViewPLRaw || view == kViewPLDenoised) {
			if (any(ids != 0u) || any(wideIds != 0u)) {
				float v = 1.0;
				[unroll] for (uint s = 0u; s < 4u; ++s)
					if (ids[s] != 0u)
						v *= view == kViewPLRaw ? Lit(raw[s]) : saturate(result[s]);
				[unroll] for (uint s2 = 0u; s2 < 2u; ++s2)
					if (wideIds[s2] != 0u)
						v *= view == kViewPLRaw ? Lit(wideRaw[2u + s2]) : saturate(wideResult[s2]);
				debug = float4(v.xxx, 1.0);
			}
		} else if (view == kViewPLFilterPath) {
			// Slot 0. Even rows: green, brighter = wider spatial pass (full at 32 px), blue tint = young (short history); odd rows: this
			// frame's weight in the history blend (dark = 0.1, white = 1 or no history).
			if (ids.x != 0u) {
				if ((p.y & 1) == 0)
					debug = float4(0.1, 0.25 + 0.75 * saturate(dbgRadius.x / kYoungMaxRadius), saturate(1.0 - len.x / kYouthFrames), 1.0);
				else
					debug = float4(saturate(dbgWeight.x).xxx, 1.0);
			}
		}
#if defined(PL_CLEAN)
		if (view == kViewPLMoving) {
			// (50e) Red: moving receiver, motion-vector history taken; yellow: moving, no usable history (this frame only); magenta: moving
			// with Clean Shadow History off (detection only). Nothing: not moving (or nothing traced here).
			if (movingState == 1u)
				debug = float4(1.0, 0.1, 0.1, 0.6);
			else if (movingState == 2u)
				debug = float4(1.0, 0.9, 0.1, 0.6);
			else if (movingState == 3u)
				debug = float4(1.0, 0.2, 1.0, 0.6);
#if defined(PL_MATCH)
			// (50g) Cyan: uncovered (the motion vector's source was a nearer surface: background a moving character just uncovered), not moving.
			else if (movingState == kMatchViewUncovered)
				debug = float4(0.1, 0.9, 1.0, 0.6);
#endif
		}
#endif
		DebugColor[p] = debug;
	}
}

#if defined(PL_COUNT)
// (53ah) The group's counts (DenoiseSet6's per-thread g_c*), then one add per word into PLStats.
groupshared uint gsStats[6];
void StatsInit(uint a_gi)
{
	if (a_gi < 6u)
		gsStats[a_gi] = 0u;
}
void StatsAccumulate()
{
	uint previous;
	if (g_cProbe != 0u)
		InterlockedAdd(gsStats[0], g_cProbe, previous);
	if (g_cWide != 0u)
		InterlockedAdd(gsStats[1], g_cWide, previous);
	if (g_cTaps != 0u)
		InterlockedAdd(gsStats[2], g_cTaps, previous);
	if (g_cTileSkip != 0u)
		InterlockedAdd(gsStats[3], g_cTileSkip, previous);
	if (g_cHistSkip != 0u)
		InterlockedAdd(gsStats[4], g_cHistSkip, previous);
	if (g_cEntrySkip != 0u)
		InterlockedAdd(gsStats[5], g_cEntrySkip, previous);
}
void StatsFlush(uint a_gi)
{
	uint previous;
	if (a_gi < 6u && gsStats[a_gi] != 0u)
		PLStats.InterlockedAdd(a_gi * 4u, gsStats[a_gi], previous);
}
#endif

#if defined(PL_CLEAN)
// (50f) Per group: the counts of DenoisePixel, then one add per word into PLCleanCounter (cleared every frame, read back a few frames late:
// F7 rt_pl_moving_pct, the Diagnostics line). Every thread reaches both barriers (DenoisePixel returns for threads past the edge).
#if defined(PL_MATCH)
// (50g) + word 3: uncovered pixels (F5).
groupshared uint gsCleanCount[4];

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
	if (gi < 4u)
		gsCleanCount[gi] = 0u;
	FillUnormTable(gi);  // (53aa)
#if defined(PL_COUNT)
	StatsInit(gi);
#endif
	GroupMemoryBarrierWithGroupSync();
	uint4 count = 0u;
	DenoisePixel(dtid, count);
#if defined(PL_COUNT)
	StatsAccumulate();
#endif
	uint previous;
	if (count.x != 0u)
		InterlockedAdd(gsCleanCount[0], 1u, previous);
	if (count.y != 0u)
		InterlockedAdd(gsCleanCount[1], 1u, previous);
	if (count.z != 0u)
		InterlockedAdd(gsCleanCount[2], 1u, previous);
	if (count.w != 0u)
		InterlockedAdd(gsCleanCount[3], 1u, previous);
	GroupMemoryBarrierWithGroupSync();
	if (gi < 4u && gsCleanCount[gi] != 0u)
		PLCleanCounter.InterlockedAdd(gi * 4u, gsCleanCount[gi], previous);
#if defined(PL_COUNT)
	StatsFlush(gi);
#endif
}
#else
groupshared uint gsCleanCount[3];

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
	if (gi < 3u)
		gsCleanCount[gi] = 0u;
	FillUnormTable(gi);  // (53aa)
#if defined(PL_COUNT)
	StatsInit(gi);
#endif
	GroupMemoryBarrierWithGroupSync();
	uint3 count = 0u;
	DenoisePixel(dtid, count);
#if defined(PL_COUNT)
	StatsAccumulate();
#endif
	uint previous;
	if (count.x != 0u)
		InterlockedAdd(gsCleanCount[0], 1u, previous);
	if (count.y != 0u)
		InterlockedAdd(gsCleanCount[1], 1u, previous);
	if (count.z != 0u)
		InterlockedAdd(gsCleanCount[2], 1u, previous);
	GroupMemoryBarrierWithGroupSync();
	if (gi < 3u && gsCleanCount[gi] != 0u)
		PLCleanCounter.InterlockedAdd(gi * 4u, gsCleanCount[gi], previous);
#if defined(PL_COUNT)
	StatsFlush(gi);
#endif
}
#endif
#else
// (53aa) The UNORM table (F1) first; every thread reaches the barrier (DenoisePixel returns for threads past the edge).
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
	FillUnormTable(gi);
#if defined(PL_COUNT)
	StatsInit(gi);
#endif
	GroupMemoryBarrierWithGroupSync();
	DenoisePixel(dtid);
#if defined(PL_COUNT)
	StatsAccumulate();
	GroupMemoryBarrierWithGroupSync();
	StatsFlush(gi);
#endif
}
#endif
