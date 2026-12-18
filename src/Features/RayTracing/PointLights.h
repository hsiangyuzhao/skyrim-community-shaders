#pragma once

#include <array>
#include <cstdint>
#include <cstring>      // (S3.1a-fix SF1) AdoptOutputs
#include <type_traits>  // (S3.1a-fix SF1) AdoptOutputs
#include <unordered_map>
#include <vector>

namespace RE
{
	class BSLight;
}

namespace RayTracingR6
{
	class Producer;  // (R6) R6Producer.h: writes the Selector's per-frame outputs while New Rules: Light Selection runs
}

/**
 * @brief (46b) Ray-traced point-light shadows: the per-frame CPU selection of shadow sources.
 *
 * Every frame (Ray Tracing's Prepass, before Light Limit Fix gathers its lights) the lights the
 * renderer uses this frame (ShadowSceneNode activeLights / activeShadowLights, read the way Light
 * Limit Fix reads them) are filtered (LLF would upload it, lodDimmer, radius, intensity, distance,
 * inside the traced area, the census category), lights within the merge distance become one shadow
 * source (intensity-weighted centre, largest radius), and the sources are ranked by their influence
 * on the screen and capped. Each source keeps its slot (0..63) from frame to frame while it exists,
 * so the denoiser's history can follow it.
 *
 * The trace (TracePointLightsCS) picks, per pixel, the K sources that light it most and traces one
 * ray toward each; Light Limit Fix writes each light's tag (TagFor) into its buffer entry, and the
 * Lighting / Water shaders use the traced visibility for a light whose source is in the pixel's slots.
 *
 * Designed for 46c (interiors, Window Shadows Ultimate's window spots): a source has a kind (point /
 * spot with a cone) and a ray end of its own; the interior bounds and portal-strict lights only need
 * new rules in Select().
 *
 * Render thread only. Engine reads are SEH-protected; the work per frame is bounded.
 */
namespace RayTracingPointLights
{
	struct FrameIn;  // (S3.1a C6) SelectorInput.h
	struct SelectorAsks;
	inline constexpr std::uint32_t kMaxSources = 64;     // slots (TracePointLightsCS: one bit each in a uint2 mask)
	inline constexpr std::uint32_t kMaxSlotsPerPixel = 4;
	/// (46d) A source that moved this far (world units) since last frame drops all of its denoiser history.
	inline constexpr double kMotionFullUnits = 24.0;
	/// (50l) InverseSquareLighting::FadeZoneBase (4.5 m x Scale 0.8 x 70 units; private there), ISL's fade-zone formula.
	inline constexpr float kIslFadeZoneBase = 4.5f * 0.8f * 70.0f;

	// LightLimitFix::LightData::rtShadow (RayTracing/PointLightShadows.hlsli).
	inline constexpr std::uint32_t kTagSourceMask = 0x7Fu;  // source slot + 1 (0 = none)
	inline constexpr std::uint32_t kTagNative = 1u << 8;    // the engine's shadow-map light: RT replaces its shadow map
	// 1u << 9: (47o) reserved (was kTagKeepSSPLS, "Keep Screen-Space Contact Shadows", removed)
	inline constexpr std::uint32_t kTagSplit = 1u << 10;    // debug A/B: RT on the left half of the screen only ((48o) never set: the Split Screen tool is gone)
	// (46y) Screen-Space Shadows for Non-RT Casters: Screen Space Point Light Shadows run beside RT for this light, but an occluder
	// sample that is a ray-traced caster (TracePointLightsCS marks those pixels) shadows only within the contact length; bits 16-23
	// = that length in eighths of the ray tracer's start offset (RT Caster Contact Length x 8).
	inline constexpr std::uint32_t kTagSSPLSNonRT = 1u << 11;
	inline constexpr std::uint32_t kTagContactShift = 16u;
	// (47h) "Point Light Shadows on Water": the water above a shallow bed takes the bed's traced visibility (PointLightShadows.hlsli GetWater).
	inline constexpr std::uint32_t kTagWaterBed = 1u << 12;
	// (47z) The light's engine shadow map was left out this frame (Skip the Game's Shadow Maps): set by RayTracing::PointLightTag, also
	// without a source; read only by Lighting.hlsl's SSPLS Coverage debug view (where the pixel did not trace it: red, not orange).
	inline constexpr std::uint32_t kTagMapSkipped = 1u << 13;
	// (48a) Lights per pixel 5 - 6 this frame: set by RayTracing::PointLightTag on every light with a source; PointLightShadows.hlsli then
	// also looks in slots 4 - 5 (t46). Never set with K <= 4 (the shader's branch is not taken, t46 is null).
	inline constexpr std::uint32_t kTagWide = 1u << 14;
	// (50n) Remainder Ray this frame: set by RayTracing::PointLightTag on every light with a source while the remainder ratio is bound (t44);
	// PointLightShadows.hlsli then gives a non-native light that is not in the pixel's slots the remainder ratio.
	inline constexpr std::uint32_t kTagRemainder = 1u << 15;
	// (50p) SSPLS: Only Where Ray Tracing Has No Answer (R3): an engine spot shadow light / window beam whose shadow mask channel Ray Tracing
	// writes this frame (a MaskEntry; spots get no source in the low bits) carries its source + 1 here (bits 24-30), so Lighting can tell
	// where that channel holds the traced visibility (the pixel traced the source: SSPLS.hlsli RtSkips) and march no SSPLS there. Only set
	// while that switch is on (Config::maskSourceTags).
	inline constexpr std::uint32_t kTagMaskSourceShift = 24u;
	inline constexpr std::uint32_t kTagMaskSourceMask = kTagSourceMask << kTagMaskSourceShift;
	// (53p) A light with a source in the low bits never carries a mask source (only spots do, and they have no low source), so for it
	// bits 24-30 are free: "Lights Without a Visible Flame: Give to Nearby Fires" puts a SECOND source + 1 there (kTagSecondShift), and
	// the 3-bit code in bits 7 / 9 / 31 is that source's weight: w2 = (code + 1) / 16 (0.0625 .. 0.5; the low source takes 1 - w2).
	// Without a second source the code is the shadow strength of a window fill light (Window Fill Shadow Strength): strength =
	// 1 - code / 7 (code 0 = full strength, as before). PointLightShadows.hlsli Get / GetWater decode both; a tag without them is 53o's.
	inline constexpr std::uint32_t kTagSecondShift = 24u;
	inline constexpr std::uint32_t kTagCodeBit0 = 1u << 7, kTagCodeBit1 = 1u << 9, kTagCodeBit2 = 1u << 31;
	inline constexpr std::uint32_t EncodeTagCode(std::uint32_t a_code)
	{
		return ((a_code & 1u) ? kTagCodeBit0 : 0u) | ((a_code & 2u) ? kTagCodeBit1 : 0u) | ((a_code & 4u) ? kTagCodeBit2 : 0u);
	}

	// GpuSource::info[0] bits (TracePointLightsCS).
	inline constexpr std::uint32_t kSourceISL = 1u;     // inverse-square attenuation (InverseSquareLighting)
	inline constexpr std::uint32_t kSourceNative = 4u;  // holds an engine shadow-map light
	inline constexpr std::uint32_t kSourceSpot = 8u;    // (46c) spot: spot[] = direction, tan of the larger half width; info[2] = falloff
	inline constexpr std::uint32_t kSourceBeam = 16u;   // (46c) window beam: no attenuation in the ranking, ray ends at the interior's bounds
	inline constexpr std::uint32_t kSourceNoPlayer = 32u;  // (46d) the player's own light: the player's body is not tested (character mask 0x04 only)
	// (46x) A direct fill light (the floor patch of a light shaft) paired with the window spot shadow light above it: spot[0..2] = the
	// ray target (the spot's camera-relative position); its rays go there like a window beam's (no clearance, they end where they
	// leave the interior, the beam culling, the beam softness). Ranked by its own attenuation (it lights the floor patch).
	inline constexpr std::uint32_t kSourceAim = 64u;
	// (46x) spot[3] = this source's emitter radius (a direct fill without a window spot: a larger, softer light).
	inline constexpr std::uint32_t kSourceEmitter = 128u;
	// (46x) Portal-strict light with rooms: spot[0..2] (uint bits) = its rooms' box, camera-relative, as half floats (lo.x | lo.y << 16,
	// lo.z | hi.x << 16, hi.y | hi.z << 16): pixels outside it do not rank it (Light Limit Fix does not light them with it).
	inline constexpr std::uint32_t kSourceRoomBox = 256u;
	// (50a) A Soft fill light (Lights Without a Visible Flame: Soft), with kSourceEmitter: spot[3] = its emitter radius; the trace
	// clamps the disc per pixel to kFillDiscFraction x the receiver-light distance (TracePointLightsCS).
	inline constexpr std::uint32_t kSourceFill = 512u;
	// (53p) A window fill light traced as a soft source (Window Fill Lights: Trace Soft; with kSourceEmitter | kSourceFill): the trace counts
	// the pixels where it holds a slot while a non-window light ranked just past the pixel's K (the displacement readout).
	inline constexpr std::uint32_t kSourceWindowFill = 1024u;
	// 2048u: (53p) kSourceShaft (Light Shafts: Soft), deleted in 53r; (53am) kSourceOpening.
	// (53am) Window Beams: Softness From the Opening: this beam (or an aimed fill aiming at it) has an opening record at the trace's
	// kPointOpeningRecord + its slot (BeamOpening.h); with the trace's kFlagBeamOpening its cone follows the opening's solid angle per receiver.
	inline constexpr std::uint32_t kSourceOpening = 2048u;

	/// (46x) What the selection decided for a light of the 46x classes this frame (Light Census "rtClass" / "rtWhy").
	enum class Decision : std::uint8_t
	{
		None = 0,
		Negative,         // why: 0 LIGH flag, 1 negative colour, 2 negative fade
		FillAmbient,      // why: 0 not direct light by name / place, 1 too dim (< 1.0 before the fade), 2 tinted, 3 Trace Direct Fill Lights off
		FillDirectAimed,  // why: 0 named like direct light, 1 on the axis of a window spot shadow light, 2 both
		FillDirectPoint,  // why: 0 named like direct light, no window spot above it
		FillFixture,      // why: 0 named like a fire / candle / torch ..., 1 within 128 units of a fixture light
		WiderBeam,        // why: 0 window spot with radius 4096 - 10000 (or a Window Shadows Ultimate spot by its plugin)
		PortalBoxed,      // why: 0 its rooms hold the camera, 1 behind a portal (its rooms do not hold the camera)
		PortalDropped,    // why: 0 behind a portal, its rooms' box off screen, 1 behind a portal (per-pixel room box off)
		Count
	};
	const char* DecisionName(Decision a_decision);
	const char* DecisionWhy(Decision a_decision, std::uint8_t a_why);

	/// One shadow source as the trace reads it (StructuredBuffer, 64 bytes).
	struct GpuSource
	{
		float posRadius[4];  // camera-relative position, radius (attenuation range)
		float atten[4];      // inverse radius, ISL fade zone, ISL size bias, intensity (brightest channel x fade)
		float spot[4];       // (46c) spot: direction (light to surface), tan of the larger half width; unused for points
		std::uint32_t info[4];  // flags, ray end clearance (float bits), (46c) spot falloff exponent (float bits),
		                        // (46e) owner key: the character whose TLAS instances its rays ignore (0 = none)
	};
	static_assert(sizeof(GpuSource) == 64);

	/// (46c) An engine shadow-map light with a source this frame (interiors): Ray Tracing writes its shadow mask
	/// channel (RayTracing/PointMaskCS.hlsl) -- the traced visibility times the spot's cone where the pixel traced
	/// the source; else the engine's value (or, when its shadow map was not drawn, the cone / 1).
	struct MaskEntry
	{
		const RE::BSLight* light = nullptr;
		std::uint32_t channel = 0;    // shadow mask channel (BSShadowLight::shadowLightIndex)
		std::uint32_t source = 0;     // source slot + 1
		bool spot = false;
		float pos[3]{};               // camera-relative position of the light
		double world[3]{};            // (46e) world position (the next frame's fallback cone of a skipped shadow map)
		float dir[3]{}, right[3]{}, up[3]{};  // spot axes (world)
		float semiWidth = 1.0f, semiHeight = 1.0f, falloff = 1.0f;  // spot: tan of the half widths, mask falloff exponent
	};

	struct Config
	{
		// (47m) The engine's shadow-map lights are always included (RT replaces their shadow map in Lighting).
		bool ssplsNonRT = false;    // (46y) tag: SSPLS beside RT for occluders the ray tracer does not see
		bool waterBed = false;      // (47h) tag: Point Light Shadows on Water
		bool maskSourceTags = false;  // (50p) R3: spot / beam lights with a written mask channel carry their source in kTagMaskSourceShift
		float ssplsContact = 8.0f;  // (46y) their contact length for traced occluders, x the ray start offset (0 - 31.875)
		std::uint32_t maxSources = 64;
		float maxDistance = 4000.0f;  // light centre to camera
		float mergeDistance = 64.0f;
		float minRadius = 128.0f, maxRadius = 4096.0f;
		float minIntensity = 0.5f;    // brightest channel x fade, before lodDimmer
		float minLodDimmer = 0.3f;
		float clearance = 32.0f;      // ray end short of the light (its own fixture must not shadow it)
		std::uint32_t classifyBudget = 6;   // new lights read by the classifier per frame (about 20-50 us each)
		// (46c) Interiors: the engine's spot shadow lights take part (with their cone), and Window Shadows Ultimate's
		// window beams when beams is on (no radius / distance / area limits: their light stands far outside).
		bool interior = false;
		bool beams = true;
		// (46c) Engine shadow lights whose shadow map was not drawn this frame: always a source (sorted by pointer).
		const std::vector<const RE::BSLight*>* forced = nullptr;
		// (46d) The player's own lights (census "player") and ownerless spell / effect lights (census "effect").
		bool player = true;
		bool effects = true;
		float ownClearance = 8.0f;  // their ray end clearance: no fixture of theirs is in the scene (the torch is the player's, excluded)
		// (46e) The characters in this frame's TLAS (owner reference -> key, sorted by pointer, Characters::Owners): a light
		// carried by one of them (a torch in an NPC's hand) does not test that character's own body and gear.
		const std::vector<std::pair<const void*, std::uint32_t>>* owners = nullptr;
		// (46q) Carrier Casts Shadows from Its Own Light, third person: the player's own lights take the player's key as their carrier
		// (the body blocks except near the light, TracePointLightsCS) instead of skipping the player (kSourceNoPlayer).
		bool playerCarrier = false;
		// (47m) Always on: (46g) Stable selection: per light a smoothed intensity (EMA 0.1 per frame) and radius (rises at once,
		// shrinks 2 % per frame) drive the rules, the merge and the GPU source; a light tagged last frame stays while it is above 80 %
		// of the cuts. (46s) Steady Flickering Lights: static world lights (fixtures, standalone, mesh-attached; not carried, not the
		// player's, not spells / effects, not spots) take a steady position instead of the engine's flicker-jittered one: their parent
		// node's when the light's local offset is within 2 x its LIGH's movement amplitude + 1, else a per-light average (EMA 0.05 per
		// frame, snaps on a jump over 128 units). Used for the rules, the merge, the slots (and so the denoiser's motion), the GPU
		// source. (46s) Merge hysteresis; (47w) keyed on membership: a light stays in last frame's group (the same group identity,
		// whichever member is brightest now) while it is within 1.5 x the merge distance of that group's last centre; the centre is
		// the unweighted mean of the members (flicker does not move it); a group keeps its identity and slot while any member stays.
		// (46s) Meshless lights near fires (placed LIGH without a mesh, classified a fixture by its name only, not shadow-casting):
		// MeshlessOwn = a source of its own (46r), MeshlessSnap = its tag goes to the nearest visible fixture's source within
		// snapDistance (its intensity added, no weight in the centre; none in range: own), MeshlessSkip = no RT source.
		// (50a) MeshlessSoft "Lights Without a Visible Flame: Soft": a FILL light (placed LIGH without a mesh / with a marker, not
		// shadow-casting, a static world light of a fixture-like category, no fixture mesh within kOwnMeshTolerance; no name test) keeps
		// its own position as the shadow origin (= its shading position) but casts from a large emitter: radius = the distance to the
		// nearest visible emitter (the snap search: snapDistance, sticky), snapDistance when none, smoothed over ~0.5 s. Fills merge only
		// with fills (the group takes the largest radius). Skip uses the same data-only test; Snap (old) keeps the 46s name gate.
		std::uint32_t meshless = 3;
		float snapDistance = 320.0f;
		// (53p) "Lights Without a Visible Flame: Give to Nearby Fires" (with Soft): a fill light with one or two visible fire / flame emitters
		// within snapDistance (sticky to 1.25 x) casts from those fires' sources instead of its own disc: its tag names their slots with
		// inverse-distance weights (smoothed over kFillEmitterSeconds; the disc fades out / in when fires come or go), its intensity counts
		// for their ranking by the same weights, their reach grows to cover its sphere. No fire near: the Soft disc as before. Off = 53o.
		bool giveToFires = false;
		// (53u) "Give to Nearby Fires: Smooth Hand-overs" (with giveToFires; false = 53t): the tag's weights live on slots (History::giveEff, the
		// effective weights; a member moving to another slot is a hand-over between the two) and move toward the members' targets only into slots
		// that show at least the strength of the slots giving the weight up (within one fade step), no faster than lets the shown shadow rise by
		// one fade step a frame: a fire whose new slot is still fading in never takes the weight of a fully shown source (53t read it at once at
		// its full weight: the light went unshadowed while that slot faded in -- the re-flash). A slot that fades out (or stops serving the
		// source: Slot::gen) hands its weight on before it is gone. A free fire place prefers a fire it gave to within kGiveRecallSeconds, and
		// the disc stays in its fill group while its effective weight needs it.
		bool giveSmooth = false;
		// (53u) "Lights Joining a Group Fade In" (with shadowFade and fadeNoFlash; false = 53t): a light that joins a group whose slot shows more
		// than the light showed (Remembered) fades its shadow in from there on a carrier of its own (from the group's position, ramping at the B1
		// rate) and moves to the group's slot once the two match within a fade step; a light that read another source moves over only when the
		// new one is no stronger either (53t: at once when the new source was at least as strong: the shadow jumped darker). A light still fading
		// in through Light Limit Fix (or not in the lists last frame) keeps 53s's rule (its shadow appears with its light, N3).
		bool joinFade = false;
		// (53p) "Window Fill Lights: Trace Soft": category window-fill (not native, not spot) lights become candidates, traced as soft fill
		// sources (emitter radius from the ISL size / radius, kWindowFillMin..kWindowFillMax); windowFillStrength (0 - 1) their shadow strength
		// (tag code; 0 = not traced). (53r) Light Shafts: Soft (53p) deleted.
		bool windowFill = false;
		float windowFillStrength = 1.0f;
		// (53s) "Window Fills After Candles" (with windowFill; false = 53r): at the cap every non-window group ranks first; window-fill groups take
		// only the cap space left (their own cap hold among themselves). "Window Fill Lights: Only Strong Ones" (false = 53r): only window fills
		// whose power intensity (before the fade) x (radius / 100)^2 reaches kWindowStrongEnter are traced (held in History until it falls under
		// kWindowStrongLeave); the rest stay untraced, as with Trace Soft off.
		bool windowFillAfter = false;
		bool windowFillStrong = false;
		// (46s) Diagnostics: the sources whose range covers this point (world; the player's chest). Not used when null.
		const double* reachPoint = nullptr;
		// (53z) The Ray Probe: every source slot's strongest light this frame (SlotLabels). Only on a probe frame.
		bool labelSlots = false;
		// (46x, always since 47m) Fill lights (placed, no mesh, named / from a plugin like fill lights; 46w: never traced). Trace Direct Fill Lights: a fill
		// named like direct light (sun / shaft / beam / ray) or lying on the axis of a window spot shadow light (within 128 units
		// horizontally, the spot above it), at least 1.0 before the fade and near-neutral (max / min channel <= 1.3), is traced: aimed
		// at that spot (kSourceAim), or without one as a soft point light of emitter radius directEmitter. Plugin-only fills (an
		// "ambient" plugin made them fills) named like a fire / candle / torch, or within 128 units of a fixture light, are fixtures
		// (the meshless rules: Snap / Own / Skip).
		float directEmitter = 24.0f;
		// (50p) (50l) "Steady Light Range" and "Keep Light Choice Through Turns" removed (superseded by Steady Light Selection).
		// (50n) "Steady Light Selection (CPU)" (research-rtpls-light-selection-2026-11 option 1). Off: exactly as before.
		//   - Steady inputs: each light's radius and intensity (brightest channel x fade, lodDimmer included) are its runtime values held at their
		//     peak (kSteadyHoldSeconds; then decaying toward the current value with time constant kSteadyDecaySeconds; a sample within
		//     kSteadyRefreshShare of the peak renews the hold), so a flickering light reads as its flicker ceiling, a steady number; a light whose
		//     LIGH resolves without a flicker / pulse flag (authored data: Util::LightCensus Traits::flickers, the classifier's cache) takes its
		//     runtime value as it is. Every rule (radius / intensity cuts), the score, the cap, the snap anchors, the merge and the GPU source
		//     (reach, ISL fade zone, intensity) use them. Spot shadow lights keep the engine's radius (their cone and range do not flicker).
		//   - Memoryless admission: no 80 % cuts for recently traced lights, (the 50l Keep Through Turns / Steady Light Range: removed in 50p). A hard cut; with the
		//     remainder (below) the cuts are kBandShare x lower (the band [kBandShare x cut, cut) is admitted so the remainder ray covers it).
		//   - No view dependence: no frustum test (the trace's per-8x8-tile sphere test drops off-screen sources for nothing; they keep their slot
		//     and denoiser history through a turn), so lights in range are classified whichever way the camera faces.
		//   - Time-based constants (seconds of real time, not frames): the history's reset, the steady position's average, the snap / fill
		//     anchors' memory, the direct fills' aim memory, and a tie hysteresis on the cap only (kCapHoldSeconds, x kCapHoldBonus).
		bool steadySelection = false;
		// (50n) Remainder Ray (Ratio Estimator) this frame (with steadySelection: the admission band).
		bool remainder = false;
		// (50o) With the remainder ray (every light outside a pixel's top K still gets a shadow, the source cap is far from reached): distinct
		// fixtures are no longer merged. Merge distance remainderMergeDistance (default 16 units: flames on the same plate are a few units apart,
		// separate plates >= ~40); no history in the grouping (no 1.5 x membership hysteresis, no kept representative): candidates in a fixed
		// order (light pointer), each joins the nearest compatible group seed within that distance, else seeds a new group, so the same light
		// positions always give the same groups. A merged group is an area light: its emitter radius = max(emitter, the distance from the group
		// centre to its farthest member) (kSourceEmitter / spot[3]; the denoiser gets it per slot in FillEmitterBytes). Off: mergeDistance and the
		// 47w membership merge exactly as before.
		float remainderMergeDistance = 16.0f;
		float emitter = 0.0f;  // (50o) Light Size (the trace's Bias.w): a merged group's emitter radius is at least this
		// (53q) "Steady Light Shadows" (RayTracing::Settings::PointSteadyShadows; each false = 53p): steadyShadows = the master (A3: a static group
		// that made the cap ranks x kCapHoldBonusSteady for kCapHoldSecondsSteady); shadowFade = B1 Fade Shadows In and Out (per-slot strength
		// ramp, slots fade out before they are given up); noHardCut = B2 No Hard Distance Cut (the distance band); (B3 Merge Far Lights:
		// deleted in S2.2 C7). ssplsFraction: Screen Space Point Light Shadows' ray length as a
		// share of the light distance (0 = SSPLS off): while a source fades, occluders that close keep their full shadow (B1).
		bool steadyShadows = false;
		bool shadowFade = false;
		bool noHardCut = false;
		float ssplsFraction = 0.0f;
		// (53s) "Fade Without Flashes" (with shadowFade; false = 53r): a light that shows a traced shadow never loses it at once. Its group split
		// off on approach and fell under the cap, or the rules left it out while its source stays with other lights: it keeps that source's
		// shadow on a carrier that only fades out (no free slot: on that source itself). A split-off group holds the cap like its old group;
		// nearest-slot reuse never takes a slot other lights still show; a new slot starts from each light's remembered shown strength (decayed at
		// the fade rate, kShownMemorySeconds); groups that showed a shadow get new slots first; an engine shadow-map light in a new slot fades in
		// like the others; the strength sent changes by at most one fade step a frame (the distance band at the traced, gliding position); a light
		// Light Limit Fix fades in never gets more unshadowed light on occluded surfaces than it had (LightLimitFix::PresenceShare).
		bool fadeNoFlash = false;
		// (46x, always since 47m) The window-beam radius is Util::LightCensus::kWindowBeamRadiusWide (Wider Window Beam Detection).
		// Skip Lights Behind Portals (interiors with room bounds) with the per-pixel room box: a portal-strict light none of whose
		// rooms (or portals) holds the camera takes no source when its rooms' box is off screen; every portal-strict light with
		// readable rooms is ranked only at pixels inside its rooms' box (kSourceRoomBox). The camera in no known room: nothing changes.
	};
	inline constexpr std::uint32_t kMeshlessOwn = 0, kMeshlessSnap = 1, kMeshlessSkip = 2, kMeshlessSoft = 3;
	/// (50n) Steady Light Selection: the peak hold (covers a candle's flicker cycles of 0.2 - 1 s several times), its decay time constant
	/// afterwards, the share of the peak that renews the hold, and how long a light may go unseen before its history starts over.
	inline constexpr double kSteadyHoldSeconds = 2.0;
	inline constexpr double kSteadyDecaySeconds = 1.0;
	inline constexpr float kSteadyRefreshShare = 0.97f;
	inline constexpr double kSteadyForgetSeconds = 5.0;
	/// (50n) With the remainder ray: the admission cuts (radius, intensity) x this (128 -> 96 units; UE's distance / screen-size fade band and
	/// Cyberpunk's separate steady shadow radius: a band below the hard limit, here handed to the remainder ray instead of fading).
	inline constexpr float kBandShare = 0.75f;
	/// (50n) Cap tie hysteresis (the only memory of the steady selection): a group that made the cap within this long ranks x kCapHoldBonus.
	inline constexpr double kCapHoldSeconds = 0.5;
	inline constexpr float kCapHoldBonus = 1.25f;
	/// (53q) Steady Light Shadows (A3): the cap tie hysteresis for static groups (world lights, not carried).
	inline constexpr double kCapHoldSecondsSteady = 2.0;
	inline constexpr float kCapHoldBonusSteady = 1.5f;
	/// (53q) B1 Fade Shadows In and Out: the ramp time (0 -> 1 and back), the slots kept for sources fading out (the cap is at most
	/// kMaxSources - kFadeReserve), the GpuSource info[0] bytes (24 - 31: (1 - strength) x 255, 0 = full = 53p; 16 - 23: the SSPLS share x 255).
	inline constexpr double kFadeSeconds = 0.5;
	inline constexpr std::uint32_t kFadeReserve = 4;
	inline constexpr std::uint32_t kSourceStrengthShift = 24u;
	inline constexpr std::uint32_t kSourceKeepShift = 16u;
	/// (53q) B2 No Hard Distance Cut: admitted up to kNoCutBandHi x the distance limit, strength smoothstep(kNoCutBandHi, kNoCutBandLo, d / limit).
	inline constexpr double kNoCutBandLo = 0.9;
	inline constexpr double kNoCutBandHi = 1.15;
	/// (53s; S2.2 C7) The wall-test record area of the trace upload (TracePointLightsCS kPairRecords): Merge Far Lights: Not Through Walls is
	/// deleted, the records stay zero (the shader treats them as none; DXIL unchanged).
	inline constexpr std::uint32_t kPairRays = 64;
	/// (53q) B1: a static group's traced position follows its members' own motion at once and closes the rest of the way to its centre (a
	/// merge regrouped, a group split off) at most this fast, as an angle seen from the camera (0.25 deg per frame at 60 fps).
	inline constexpr double kGlideDegPerSecond = 15.0;
	/// (53q) B1 Retag Without a Jump: a light whose group changed keeps the source it read last frame until its new group's source is within
	/// kRetagDegrees of it (seen from the camera; and at least as strong), else a carrier (a slot of its own, starting where its shadow came
	/// from) moves there at most kCarrierDegPerSecond (0.4 deg per frame at 60 fps). Its shadow direction never changes by more than 0.45 deg.
	inline constexpr double kCarrierDegPerSecond = 24.0;
	inline constexpr double kRetagDegrees = 0.45;
	/// (53s) Fade Without Flashes: how long a light's shown shadow strength is remembered (decaying at the fade rate) for a new slot of its group.
	inline constexpr double kShownMemorySeconds = 3.0;
	/// (53q) The kept tags' identity: a light seen more than this far from where it was last seen gets a new serial (another light).
	inline constexpr double kIdentityJump = 256.0;
	/// (50n) The 46s steady position's average: 0.05 per frame at 60 fps as a time constant (-1 / (60 ln 0.95) = 0.325 s).
	inline constexpr double kSteadyPositionSeconds = 0.325;
	/// (50a) A fixture mesh this close to a meshless light (its reference) makes the light that mesh's own (not a fill): the 46s
	/// "flame sits above the mesh's origin" allowance.
	inline constexpr float kOwnMeshTolerance = 64.0f;
	/// (50o) The slider range of Config::remainderMergeDistance (units).
	inline constexpr float kRemainderMergeMax = 64.0f;
	/// (50a) Fill emitter radius smoothing time constant (seconds) and its encoding for the denoiser (one byte per slot, x this many units).
	inline constexpr float kFillEmitterSeconds = 0.5f;
	inline constexpr float kFillEmitterByteUnits = 2.0f;
	/// (53p) Window Fill Lights: Trace Soft: emitter radius = min(sqrt(ISL size bias) (the light's own size: ISL's softening distance),
	/// kWindowFillRadiusShare x its radius), within [kWindowFillMin, kWindowFillMax] units.
	inline constexpr float kWindowFillRadiusShare = 0.4f;
	inline constexpr float kWindowFillMin = 16.0f;
	inline constexpr float kWindowFillMax = 320.0f;
	/// (53p) Give to Nearby Fires: at most this many fires per light (the tag holds two sources); a weight under kGiveMinWeight is dropped.
	inline constexpr float kGiveMinWeight = 1.0f / 32.0f;
	/// (53u) Smooth Hand-overs: a free fire place prefers a fire this light gave to within this long (no back-and-forth between two fires).
	inline constexpr double kGiveRecallSeconds = 2.0;
	/// (53s) Window Fill Lights: Only Strong Ones: the power test's thresholds (enter / leave). Censuses: Blue Palace dome fills 1336, its other
	/// 49 window fills 26 - 127; Dragonsreach's great window 216 - 3575 with the time of day; other window fills <= 57.
	inline constexpr float kWindowStrongEnter = 400.0f;
	inline constexpr float kWindowStrongLeave = 300.0f;
	/// (53s) Window Fills After Candles: window-fill groups that may use physical slots past the Max Lights cap (unused by any other group).
	inline constexpr std::uint32_t kWindowExtraSlots = 4;

	/// (46s) A source whose range covers the player this frame (diagnostics).
	struct Reach
	{
		std::uint32_t slot = 0;
		std::uint8_t kind = 0;      // 0 world light, 1 the player's, 2 spell / effect
		std::uint8_t category = 0;  // Util::LightCensus::Category of its strongest light
		bool native = false;
		bool spot = false;
		bool steady = false;        // its strongest light has a steady position
		std::uint16_t members = 0;  // lights sharing it (merged + snapped)
		std::uint16_t snapped = 0;  // of which meshless lights snapped to it
		float distance = 0.0f, radius = 0.0f, intensity = 0.0f;
		char label[40]{};           // strongest light's LIGH / base editor ID
	};

	/// (53z) A source slot's strongest light, for the Ray Probe's light list.
	struct SlotLabel
	{
		std::uint32_t slot = 0;
		std::uint8_t kind = 0;      // 0 world light, 1 the player's, 2 spell / effect
		std::uint8_t category = 0;  // Util::LightCensus::Category
		bool native = false, spot = false;
		std::uint16_t members = 0;
		float radius = 0.0f, intensity = 0.0f;
		double pos[3]{};
		std::uint64_t censusId = 0;  // Util::LightCensus::StableIdOf the strongest light (no duplicate numbering)
		char label[40]{};
	};

	struct Stats
	{
		std::uint32_t lights = 0;        // in the engine's lists this frame
		std::uint32_t used = 0;          // of which LLF uploads (valid, not faded out, shadow slot)
		std::uint32_t candidates = 0;    // passed every rule
		std::uint32_t sources = 0;       // after merging and the cap
		std::uint32_t merged = 0;        // lights folded into another source
		std::uint32_t capped = 0;        // sources dropped by the cap
		std::uint32_t native = 0;        // engine shadow-map lights among the candidates
		std::uint32_t pending = 0;       // not classified yet (budget): skipped this frame
		std::uint32_t readErrors = 0;
		std::uint32_t slotChanges = 0;   // sources that took a new slot this frame
		std::uint32_t byReason[8]{};     // rejected: lodDimmer, radius, intensity, distance, outside, category, frustum, other
		std::uint32_t beams = 0;         // (46c) window beams among the sources
		std::uint32_t spots = 0;         // (46c) spot shadow lights among the sources (beams included)
		std::uint32_t spotsInvalid = 0;  // (46c) spot shadow lights left to the engine: their cone could not be read
		std::uint32_t forced = 0;        // (46c) lights whose shadow map was not drawn (always sources)
		std::uint32_t forcedMissing = 0; // (46c) ... of which got no source (their mask channel gets the fallback)
		std::uint32_t player = 0;        // (46d) the player's own lights among the sources
		std::uint32_t effects = 0;       // (46d) spell / effect lights among the sources
		std::uint32_t carried = 0;       // (46e) sources carried by a traced character (its own body is not tested)
		std::uint32_t kept = 0;          // (46g) lights kept by the hysteresis (below the cut, tagged last frame)
		std::uint32_t steadyParent = 0;  // (46s) candidates at their parent node's position
		std::uint32_t steadyAverage = 0; // (46s) candidates at their averaged position
		std::uint32_t mergeKept = 0;     // (46s) lights kept in last frame's group by the merge hysteresis
		std::uint32_t snapped = 0;       // (46s) meshless lights tagged to a visible fixture's source
		std::uint32_t meshlessOwn = 0;   // (46s) meshless lights with a source of their own (Own, or Snap with no fixture in range)
		std::uint32_t meshlessSkipped = 0;  // (46s) meshless lights left without a source (Skip)
		// (50a) Lights Without a Visible Flame: candidates the data-only fill test picks (whatever the mode), of which the 46s name gate
		// did not pick (new) / picked lights the fill test does not (old only); Soft: fill sources with an emitter in range / without.
		std::uint32_t fillLights = 0;
		std::uint32_t fillNewVsName = 0;
		std::uint32_t fillNameOnly = 0;
		std::uint32_t fillSoftNear = 0;
		std::uint32_t fillSoftFar = 0;
		float fillEmitterMax = 0.0f;  // the largest fill emitter radius in use (units)
		// (53p) Give to Nearby Fires: fill lights casting from fires (one / two fires), of which still fading their own disc; window fills:
		// candidates, sources, the largest emitter radius; fixture groups that lost their source to window fill groups at the cap (the source
		// list); soft shafts.
		std::uint32_t giveLights = 0;
		std::uint32_t giveTwo = 0;
		std::uint32_t giveFading = 0;
		std::uint32_t giveHeld = 0;    // (53u) Smooth Hand-overs: give lights whose weights wait for a member's slot (or keep a fading member)
		std::uint32_t joinFading = 0;  // (53u) Lights Joining a Group Fade In: lights fading in on a join carrier this frame
		std::uint32_t windowFillCandidates = 0;
		std::uint32_t windowFillSources = 0;
		std::uint32_t windowFillDisplaced = 0;
		std::uint32_t windowExtra = 0;  // (53s) window-fill sources on slots past the Max Lights cap (Window Fills After Candles)
		float windowEmitterMax = 0.0f;
		// (50o) With the remainder ray: whether the history-free merge ran and its distance (off: the 64-unit membership merge), the
		// sources that are a merged group traced as an area light, and the largest such emitter radius (units).
		bool fixedMerge = false;
		float fixedMergeDistance = 0.0f;
		std::uint32_t areaGroups = 0;
		float areaEmitterMax = 0.0f;
		// (46x) Fill lights and negative lights (at the category rule: past the radius / intensity / distance / area rules).
		std::uint32_t negative = 0;         // negative lights (never traced)
		std::uint32_t fillAmbient = 0;      // fill lights left untraced
		std::uint32_t fillDirectAimed = 0;  // direct fills traced toward their window spot
		std::uint32_t fillDirectPoint = 0;  // direct fills traced as a soft point light
		std::uint32_t fillFixture = 0;      // plugin-only fills taken as fixtures
		std::uint32_t beamsWider = 0;       // window beams by the wider rule only (radius 4096 - 10000)
		// (46x) Portals (indoors): candidates that are portal-strict with readable rooms; of which none of whose rooms holds the camera;
		// dropped; ranked only inside their rooms' box; rooms unreadable / not around the light (left as 46w). cameraInRoom: false = the
		// camera is in none of the rooms seen (portal rules not applied this frame).
		std::uint32_t portalStrict = 0;
		std::uint32_t portalAway = 0;
		std::uint32_t portalDropped = 0;
		std::uint32_t portalBoxed = 0;
		std::uint32_t portalBadRooms = 0;
		bool cameraInRoom = false;
		// (53q) Steady Light Shadows: slots fading out, sources waiting for a free slot (every free slot fading), lights merged by the far rule only.
		std::uint32_t fading = 0;
		std::uint32_t fadeWaiting = 0;
		// (53q) Retag Without a Jump: lights still on an old source (of which with no free slot for a carrier: on their old group's), carriers.
		std::uint32_t retagHeld = 0;
		std::uint32_t retagDelayed = 0;
		std::uint32_t carriers = 0;
		// (53s) Fade Without Flashes: lights keeping a source that only fades out (their group under the cap, or left out by the rules).
		std::uint32_t fadeOutHeld = 0;
		// (53s) Not Through Walls: far merges refused (a wall between the pair / no result yet), wall-test rays sent this frame, pairs cached.
		float cpuMs = 0.0f;
	};
	inline constexpr const char* kRejectNames[8] = { "faded (lodDimmer)", "radius", "intensity", "distance", "outside traced area", "category",
		"off screen", "unused by LLF" };

	class Selector
	{
	public:
		/// Builds this frame's sources. a_camera: world camera position; a_viewProj: FrameBuffer::CameraViewProj
		/// (camera-relative, row-major as HLSL row_major); a_rect: world xy min / max of the traced area.
		/// o_sources: kMaxSources entries (unused slots zero). Returns the number of slots to scan (highest
		/// live slot + 1, 0 = none). The tags are not published until Publish(true).
		std::uint32_t Select(const Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4], std::uint32_t a_frame,
			GpuSource* o_sources);
		/// (S3.1a C6) The selection on gathered inputs (SelectorInput.h): reads only a_in; the registry / census reads with side effects are
		/// logged in o_asks (cleared here) for the caller to repeat. The overload above runs it on the engine (SelectOnEngine).
		std::uint32_t Select(const Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4], std::uint32_t a_frame,
			GpuSource* o_sources, const FrameIn& a_in, SelectorAsks& o_asks);
		/// (S3.1a C6) The adapter's whole-selection time (Gather, Select, the repeated asks) replaces Select's own in Stats::cpuMs.
		void SetCpuMs(float a_ms) { stats_.cpuMs = a_ms; }
		/// This frame's trace was submitted (true) or not (false: every tag reads 0).
		void Publish(bool a_valid) { published_ = a_valid; }
		[[nodiscard]] bool Published() const { return published_; }
		/// LightLimitFix: the tag of a light it uploads (0 = no source this frame).
		[[nodiscard]] std::uint32_t TagFor(const RE::BSLight* a_light) const;
		/// (S3.1a C3, s31-definitions S31.2) The unanswered-light count (spec-s31 N5): of the lights this Select read as lit (in use, not
		/// directional, radius > 0), those a_present(light) keeps (presence > 0) that got no source this frame (their tag has no source slot).
		/// Returns {count, of which native (the engine's shadow map answers them)}. Reads the tags whether or not they are published.
		template <class Present>
		[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> CountUnanswered(Present&& a_present) const
		{
			std::uint32_t count = 0, native = 0;
			const RE::BSLight* previous = nullptr;  // a light in both engine lists counts once (litListed_ sorted copy)
			static thread_local std::vector<const RE::BSLight*> sorted;
			sorted.assign(litListed_.begin(), litListed_.end());
			std::sort(sorted.begin(), sorted.end());
			for (const auto* light : sorted) {
				if (light == previous)
					continue;
				previous = light;
				if (!a_present(light))
					continue;
				const auto it = std::lower_bound(tags_.begin(), tags_.end(), light, [](const auto& a_entry, const RE::BSLight* a_key) { return a_entry.first < a_key; });
				const std::uint32_t tag = (it != tags_.end() && it->first == light) ? it->second : 0u;
				if ((tag & kTagSourceMask) == 0u) {
					++count;
					native += (tag & kTagNative) ? 1u : 0u;
				}
			}
			return { count, native };
		}
		/// Forget every slot (feature off, loading screen, error).
		void Clear();
		/// (S3.1b B8.SF1) The resets so far (Clear = kResetClear, ForgetHistory = kResetForgetHistory) and the kind of reset number a_serial
		/// (the last 16 are kept), for the light-input recording.
		static constexpr std::uint8_t kResetClear = 1, kResetForgetHistory = 2;
		[[nodiscard]] std::uint32_t ResetSerial() const { return resetSerial_; }
		[[nodiscard]] std::uint8_t ResetKind(std::uint32_t a_serial) const { return resetKinds_[a_serial & 15u]; }
		/// (53s) Forget every wall-test result (a transition: the scene is rebuilt). (S2.2 C7: the containers stay empty; kept for the StateBlob.)
		void ClearPairs()
		{
			pairs_.clear();
			pairTokens_.clear();
			pairRequests_.clear();
		}
		[[nodiscard]] const Stats& GetStats() const { return stats_; }
		/// (S3.1a-fix B1) The start tick of the last Select (SelectorMirror hands it to the frozen copy, so both take the same time step).
		[[nodiscard]] std::int64_t LastSelectQpc() const { return lastSelectQpc_; }
		/// (46c) This frame's engine shadow lights with a source (interiors only; empty outdoors).
		[[nodiscard]] const std::vector<MaskEntry>& MaskEntries() const { return maskEntries_; }
		/// (46d) Per slot, how much of the denoiser's history to drop this frame (0 = keep it, 255 = none: a new source
		/// in the slot, or a source that moved a long way since last frame -- a carried torch, a flying spell).
		[[nodiscard]] const std::array<std::uint8_t, kMaxSources>& SlotMotion() const { return motion_; }
		/// (46g) Per slot: the window beam light it holds this frame (null = none / not a beam).
		[[nodiscard]] const std::array<const RE::BSLight*, kMaxSources>& SlotBeams() const { return slotBeams_; }
		/// (46s) This frame's sources whose range covers Config::reachPoint (nearest first, at most 8).
		[[nodiscard]] const std::vector<Reach>& Reaching() const { return reach_; }
		/// (53z) The probe frame's source slots (Config::labelSlots; empty otherwise).
		[[nodiscard]] const std::vector<SlotLabel>& SlotLabels() const { return slotLabels_; }
		/// (S2.1-fix SF1) Whether the selection memory holds this address (the light registry never trims an identity it holds).
		[[nodiscard]] bool HoldsHistory(const void* a_light) const { return history_.contains(static_cast<const RE::BSLight*>(a_light)); }
		/// (46s) A transition (loading screen): the per-light history belongs to the place left behind.
		void ForgetHistory()
		{
			history_.clear();
			reach_.clear();
			decisions_.clear();
			groupMemory_.clear();  // (47w)
			ClearPairs();          // (53s) the scene is rebuilt
			NoteReset(kResetForgetHistory);  // (S3.1b B8.SF1)
		}
		/// (46x) This frame's decision for a light of the 46x classes (Decision | why << 8; 0 = none). Render thread.
		[[nodiscard]] std::uint16_t DecisionFor(const RE::BSLight* a_light) const;
		/// (S3.1a C7) The last Select's tags and 46x decisions (sorted by pointer), for the Mirror Check's kind "selector".
		[[nodiscard]] const std::vector<std::pair<const RE::BSLight*, std::uint32_t>>& Tags() const { return tags_; }
		[[nodiscard]] const std::vector<std::pair<const RE::BSLight*, std::uint16_t>>& Decisions() const { return decisions_; }
		/// (54b) Scene snapshot: this frame's selection as a diagnostic (slots, per-light smoothed / steady values, tags).
		[[nodiscard]] json SnapshotJson(std::uint32_t a_frame) const;
		/// (54c) Fidelity pair "CPU section": the complete selection state (slots, per-light history: smoothing, peaks, steady positions, groups,
		/// fades; group memory, wall-test pairs, clocks, counters) as one deterministic blob (maps in key order; layout in o_layout).
		void StateBlob(std::vector<std::uint8_t>& o_blob, json& o_layout, bool a_order = true) const;  // (S3.1b B8.N7) a_order false: without the order section (warm-state comparisons)
		/// (S3.1b C10, tools\screfrender\s31b-definitions.md B2) StateBlob read back into this Selector (SelectorState.cpp): every section, the
		/// unordered maps rebuilt with the recorded bucket count and iteration order, that order proved (o_orderReproduced; false for a v2
		/// blob, which loads with registrySerial 0). False with o_error on a malformed blob. For the selector replay (tools\screplay).
		bool LoadStateBlob(const std::uint8_t* a_data, std::size_t a_size, std::string& o_error, bool* o_orderReproduced = nullptr);
		/// (46x) Slots of this frame's sources with their own emitter radius (kSourceEmitter), for the denoiser.
		[[nodiscard]] std::uint64_t EmitterSlots() const { return emitterSlots_; }
		/// (50a) Per slot the fill emitter radius / kFillEmitterByteUnits (0 = not a fill source), for the denoiser's penumbra width.
		/// (50o) + with the remainder ray, a merged group's area emitter radius (same encoding).
		[[nodiscard]] const std::array<std::uint8_t, kMaxSources>& FillEmitterBytes() const { return fillEmitter_; }
		/// (S3.1a-fix SF1) TEMPORARY (SelectorMirror only; delete with LegacyPointLights): on a divergence the frozen copy's result wins
		/// completely for that frame (the control result is the one returned): every per-frame output a consumer reads -- tags, 46x decisions,
		/// mask entries, slot motion, slot beams, fill emitter bytes, emitter slots, reach list, probe labels, stats (cpuMs kept) -- is replaced
		/// by the frozen copy's; the sources and the scan are swapped by the caller. The selection memory (slots, history) stays the live one.
		template <class Frozen>
		void AdoptOutputs(const Frozen& a_frozen)
		{
			const auto copyPods = [](auto& o_to, const auto& a_from) {
				using To = typename std::remove_reference_t<decltype(o_to)>::value_type;
				using From = typename std::remove_cvref_t<decltype(a_from)>::value_type;
				static_assert(sizeof(To) == sizeof(From) && std::is_trivially_copyable_v<To> && std::is_trivially_copyable_v<From>);
				o_to.resize(a_from.size());
				if (!a_from.empty())
					std::memcpy(o_to.data(), a_from.data(), sizeof(To) * a_from.size());
			};
			tags_.assign(a_frozen.Tags().begin(), a_frozen.Tags().end());
			decisions_.assign(a_frozen.Decisions().begin(), a_frozen.Decisions().end());
			copyPods(maskEntries_, a_frozen.MaskEntries());
			copyPods(reach_, a_frozen.Reaching());
			copyPods(slotLabels_, a_frozen.SlotLabels());
			motion_ = a_frozen.SlotMotion();
			slotBeams_ = a_frozen.SlotBeams();
			fillEmitter_ = a_frozen.FillEmitterBytes();
			emitterSlots_ = a_frozen.EmitterSlots();
			static_assert(sizeof(stats_) == sizeof(a_frozen.GetStats()) && std::is_trivially_copyable_v<Stats>);
			const float cpuMs = stats_.cpuMs;
			std::memcpy(&stats_, &a_frozen.GetStats(), sizeof(stats_));
			stats_.cpuMs = cpuMs;
		}

	private:
		/// (R6, specs\spec-r6-r8.md 2.2) New Rules: Light Selection fills this Selector's per-frame outputs (tags, mask entries, slot motion, beams,
		/// fill emitter bytes, emitter slots, stats) in place of Select, so every consumer reads them unchanged. Engine build only (R6Producer.cpp).
		friend class RayTracingR6::Producer;
		std::vector<MaskEntry> maskEntries_;
		struct Slot
		{
			bool live = false;
			double pos[3]{};
			std::uint32_t freedFrame = 0;
			std::uint8_t kind = 0;  // (46d) 0 world light, 1 the player's, 2 spell / effect: a slot keeps its kind
			// (53q) B1: the strength ramp; fading out (still live, its last record and tags kept); its group; never faded (native / spot).
			float strength = 1.0f;
			bool fading = false;
			bool noFade = false;
			std::uint32_t groupId = 0;
			GpuSource frozen{};
			double frozenCamera[3]{};
			std::uint8_t frozenFill = 0;
			bool frozenEmitter = false;
			// (53q) The kept tags with their light's serial (History::serial): lent only to that same light, never to another at its address.
			struct KeptTag
			{
				const RE::BSLight* light;
				std::uint32_t tag;
				std::uint32_t serial;
			};
			std::vector<KeptTag> tags;
			// (53q) B1 glide: the traced position (world: shown; moved: this frame's share of it that followed the members' motion); fresh:
			// taken this frame (it starts at glideFrom when it inherits a shadow: inherit).
			bool fresh = false;
			bool inherit = false;
			double glideFrom[3]{};
			double shown[3]{};
			double moved[3]{};
			// (53q) Retag Without a Jump: a carrier (no group; lights moving to another group read it) moving toward carrierTarget's position;
			// holders: the lights reading it this frame.
			bool carrier = false;
			std::uint32_t carrierTarget = UINT32_MAX;
			std::uint32_t holders = 0;
			// (53q) Its rooms' box (world), kept while it fades out (repacked camera-relative each frame).
			// (53s) Fade Without Flashes: a carrier that only fades out where it is (no target); the strength sent last (ramp x band, the GPU value).
			bool fadeOut = false;
			float sent = 1.0f;
			// (53u) A new number each time the slot is freed (Selector::nextSlotGen_): a light that read it remembers the number (History::readGen)
			// and never holds it again once it serves another source (Lights Joining a Group Fade In).
			std::uint32_t gen = 0;
			bool frozenBoxed = false;
			double frozenBoxLo[3]{};
			double frozenBoxHi[3]{};
		};
		std::array<Slot, kMaxSources> slots_{};
		std::array<std::uint8_t, kMaxSources> motion_{};
		std::array<const RE::BSLight*, kMaxSources> slotBeams_{};  // (46g)
		std::vector<std::pair<const RE::BSLight*, std::uint32_t>> tags_;  // sorted by pointer
		std::vector<const RE::BSLight*> litListed_;  // (S3.1a C3) this Select's lights read as lit (CountUnanswered), list order, once each
		// (46g) Per light: smoothed intensity / radius, the last frame it was seen and whether it was tagged then.
		struct History
		{
			const void* niLight = nullptr;  // (46s) the same BSLight address with another NiLight is another light
			std::uint32_t registrySerial = 0;  // (S2.1) the light registry's serial it was made with (another serial = another light)
			std::uint32_t seen = 0;         // (46s) last frame it was looked at (the clean-up)
			float intensity = 0.0f;
			float radius = 0.0f;
			std::uint32_t frame = 0;        // (46g) last frame of the smoothed intensity / radius (0 = none)
			bool tagged = false;
			// (50n) Steady Light Selection: the held peaks, when the hold was last renewed and when they were last updated (Selector clock).
			float peakRadius = 0.0f;
			float peakIntensity = 0.0f;
			double peakClock = 0.0;
			double peakUpdated = 0.0;
			// (46s) Steady position.
			bool steadyValid = false;
			bool steadyParent = false;
			std::uint32_t steadyFrame = 0;
			double steady[3]{};
			// (46s) Merge hysteresis; (47w) the identity of the group it was in (seed or member; 0 = none, snapped).
			std::uint32_t groupId = 0;
			std::uint32_t groupFrame = 0;
			// (46s) Snap: the visible fixture its tag went to last time (kept while in range).
			const RE::BSLight* anchor = nullptr;
			std::uint32_t anchorFrame = 0;
			// (46x) A direct fill's window spot (world position; kept 120 frames while the spot is not in this frame's lights).
			double aim[3]{};
			std::uint32_t aimFrame = 0;
			// (50a) Soft fill: the nearest visible emitter (sticky, as the snap's anchor) and the smoothed emitter radius.
			const RE::BSLight* fillAnchor = nullptr;
			std::uint32_t fillAnchorFrame = 0;
			float fillEmitter = 0.0f;
			std::uint32_t fillEmitterFrame = 0;  // 0 = none yet
			// (53p) Give to Nearby Fires: the (at most two) fires it gives to (sticky), the smoothed weights (own disc, fire 0, fire 1), the
			// last frame they were updated (0 = none yet: the targets at once).
			const RE::BSLight* giveFire[2]{};
			float giveW[3]{ 1.0f, 0.0f, 0.0f };
			std::uint32_t giveFrame = 0;
			// (53u) Smooth Hand-overs: the tag's effective weights per slot (the three largest: slot, its Slot::gen, weight), the disc's share of
			// them, the frame they were made (0 = none); the fires that left a place lately (recall).
			float giveEff[3]{ 0.0f, 0.0f, 0.0f };
			float giveEffDisc = 0.0f;
			float giveShown = 0.0f;  // (53u) what its tag showed (sum of weight x slot strength)
			std::uint32_t giveEffSlot[3]{ UINT32_MAX, UINT32_MAX, UINT32_MAX };
			std::uint32_t giveEffGen[3]{ 0, 0, 0 };
			std::uint32_t giveEffFrame = 0;
			std::uint32_t giveJoinSlot = UINT32_MAX;  // (53u) Lights Joining a Group Fade In: its join carrier (and that slot's Slot::gen)
			std::uint32_t giveJoinGen = 0;
			const RE::BSLight* giveRecent[2]{};
			double giveRecentClock[2]{ -1.0, -1.0 };
			std::uint32_t prevSeen = 0;  // (53u) the frame it was looked at before this one (Lights Joining a Group Fade In: in the lists last frame)
			// (53q) B3 Merge Far Lights: the merge level kept by the hysteresis (-1 = none yet).
			int farLevel = -1;  // (S2.2 C7: Merge Far Lights deleted, always -1; kept for the StateBlob layout)
			// (53q) B1: the strength of the source its tag pointed to last time (a new slot of its group starts there: a split group does not pop).
			float shown = 0.0f;
			std::uint32_t shownFrame = 0;
			double shownPos[3]{};  // (53q) where that source was (a new slot inherits only from a source at about its place)
			// (53q) The kept tags' identity: a new serial for another light at this address (another NiLight, or seen far from its last place).
			std::uint32_t serial = 0;
			double lastPos[3]{};
			bool lastPosValid = false;
			// (53q) Retag Without a Jump: the slot its tag read last time (and when), its position then (its group's motion).
			std::uint32_t readSlot = UINT32_MAX;
			std::uint32_t readFrame = 0;
			std::uint32_t readGen = 0;  // (53u) that slot's Slot::gen then
			double prevPos[3]{};
			std::uint32_t prevPosFrame = 0;
			// (53s) Fade Without Flashes: when `shown` was last set (Selector clock; -1 never; 0 is written for a light looked at without a source),
			// the last frame it was a candidate, its group index then, whether a carrier may hold it (world light, not native / spot / carried /
			// player / spell / giving to fires), and its last tag (flags for a tag it keeps on a fading carrier).
			double shownClock = -1.0;
			std::uint32_t candFrame = 0;
			std::uint32_t candGroup = UINT32_MAX;
			bool fadeEligible = false;
			std::uint32_t lastTag = 0;
			std::int8_t windowStrong = -1;  // (53s) Only Strong Ones: -1 not decided yet, 0 weak, 1 strong (hysteresis)
		};
		std::unordered_map<const RE::BSLight*, History> history_;
		// (47w) Merge groups by identity: last frame's centre (the members' unweighted mean, world), representative light (the GPU
		// source's fade / size terms), slot, kind and carrier. Entries not seen for a few frames are dropped.
		struct GroupMemory
		{
			double centre[3]{};
			const RE::BSLight* representative = nullptr;
			std::uint32_t slot = UINT32_MAX;
			std::uint32_t frame = 0;
			std::uint32_t owner = 0;
			std::uint8_t kind = 0;
			bool fill = false;  // (50a) a Soft fill group (fills merge only with fills)
			double capClock = -1.0;  // (50n) Steady Light Selection: the Selector clock when it last made the cap (-1 = never)
		};
		std::unordered_map<std::uint32_t, GroupMemory> groupMemory_;
		std::array<std::uint8_t, kMaxSources> fillEmitter_{};  // (50a)
		std::int64_t lastSelectQpc_ = 0;                        // (50a) the fill radius smoothing's clock
		// (50n) Steady Light Selection's clock: real seconds summed over the selections (each step at most 0.25 s: pauses, loading screens),
		// and per frame (a_frame & mask) the clock of that frame's selection, for the time-based windows (SecondsSince).
		double clock_ = 0.0;
		static constexpr std::uint32_t kFrameClockSize = 4096;
		std::array<std::pair<std::uint32_t, double>, kFrameClockSize> frameClock_{};
		/// Seconds between the selection of frame a_frame and the current one (+inf when unknown: never, or older than the table).
		[[nodiscard]] double SecondsSince(std::uint32_t a_frame) const;
		std::uint32_t nextGroupId_ = 1;
		std::uint32_t nextSerial_ = 1;  // (53q) History::serial (0 = none)
		std::uint32_t nextSlotGen_ = 1;  // (53u) Slot::gen
		// (S2.2 C7) Merge Far Lights and its wall test are deleted: these stay empty (kept so the StateBlob layout, SnapshotParts.cpp, is unchanged).
		// (53s) Not Through Walls: per light pair (pointers in address order) the wall-test result for these positions (world, in key order).
		struct PairKey
		{
			const RE::BSLight* a;
			const RE::BSLight* b;
			bool operator==(const PairKey& o) const { return a == o.a && b == o.b; }
		};
		struct PairKeyHash
		{
			std::size_t operator()(const PairKey& k) const { return std::hash<const void*>{}(k.a) * 31u ^ std::hash<const void*>{}(k.b); }
		};
		struct PairEntry
		{
			double pa[3]{}, pb[3]{};
			std::uint8_t state = 0;     // 0 unknown, 1 open, 2 blocked
			std::uint32_t token = 0;    // a request in flight (0 = none)
			double requestClock = -1.0, resultClock = -1.0, usedClock = 0.0;
		};
		struct PairRequest
		{
			std::uint32_t token;
			double pa[3], pb[3];
			float ca, cb;
		};
		std::unordered_map<PairKey, PairEntry, PairKeyHash> pairs_;
		std::unordered_map<std::uint32_t, PairKey> pairTokens_;
		std::vector<PairRequest> pairRequests_;
		std::uint32_t nextPairToken_ = 1;
		std::uint64_t pairSceneKey_ = 0;
		double pairCamera_[3]{};
		std::vector<Reach> reach_;  // (46s)
		std::vector<SlotLabel> slotLabels_;  // (53z)
		std::vector<std::pair<const RE::BSLight*, std::uint16_t>> decisions_;  // (46x) sorted by pointer
		std::uint64_t emitterSlots_ = 0;                                        // (46x)
		bool published_ = false;
		// (S3.1b B8.SF1) Selection resets (Clear / ForgetHistory) as the light-input recording replays them: a serial and the last 16 kinds
		// (not selection state: Clear keeps them, the state blob does not hold them).
		std::uint32_t resetSerial_ = 0;
		std::array<std::uint8_t, 16> resetKinds_{};
		void NoteReset(std::uint8_t a_kind) { resetKinds_[resetSerial_++ & 15u] = a_kind; }
		Stats stats_{};
	};
}
