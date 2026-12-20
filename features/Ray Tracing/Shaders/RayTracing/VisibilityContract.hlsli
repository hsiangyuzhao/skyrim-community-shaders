#ifndef RT_VISIBILITY_CONTRACT_HLSLI
#define RT_VISIBILITY_CONTRACT_HLSLI

// (S4) The frozen screen-side visibility contract (specs/spec-s4.md section 2; normative bit tables in tools\screfrender\s4-definitions.md).
// Lighting holds ONE visibility interpreter with two arms, selected per draw by Light Limit Fix's strict-flag word (cbuffer b3):
//   - legacy arm (bit 5 clear, "Visibility Rules: Old"): RTPointShadows (PointLightShadows.hlsli), text-unchanged;
//   - contract arm (bit 5 set, "New"): the decoder below of data the RT producers write: the per-light policy word (t57), the 128-bit
//     forward record (t54 + t58), the remainder buckets (t44, t59). Every policy field's 0 is the legacy behaviour, and the D1 records are
//     translated from the legacy hair layer (ContractForwardCS), so New = Old in D1 (gates RE / PO; Diagnostics view "Mirror").
// VISIBILITY_CONTRACT (s4-definitions amendment 9): defined by C++ (GetLightingShaderDefines) only when "Visibility Rules" was New at launch.
// Lighting includes this file only under it (amendment 11: any extra active declaration changes fxc /O3 register allocation, so the Old
// build keeps the pre-S4 text). Without it (a standalone includer) every selector is a compile-time legacy constant.
// Included by Lighting only, after PointLightShadows.hlsli (its RTPointShadows namespace is used as is).

namespace VisContract
{
#if !defined(VISIBILITY_CONTRACT)
	static const bool kProof = true;  // without VISIBILITY_CONTRACT: the legacy arm
#else
	static const bool kProof = false;
#endif
#if defined(HAIR)
	static const bool kHairPermutation = true;
#else
	static const bool kHairPermutation = false;
#endif

	// --- strict-flag bits (LightLimitFix::StrictFlags; C++ LightLimitFix::kStrictFlag*) ---
	static const uint kStrictFlagContract = 1u << 5;               // the contract arm
	static const uint kStrictDebugShift = 6u;                     // bits 6 - 9: debug / term view
	static const uint kStrictFlagRecShell = 1u << 10;              // 53ba "Every Layer": a HAIR fragment within kHairShell takes the record
	static const uint kStrictFlagRecNoBorrow = 1u << 11;           // a fragment with a record never borrows the surface behind
	static const uint kStrictFlagRecNeighbour = 1u << 12;          // 53bb: the nearest 3 x 3 neighbour record within kHairShell
	static const uint kStrictFlagRecExternal = 1u << 13;           // 53bb: a borrowing HAIR fragment takes the pixel's skin-kind record
	static const uint kStrictFlagRemB1 = 1u << 14;                 // remainder bucket 1 (t59) is bound
	static const uint kStrictFlagRecValid = 1u << 15;              // forward records valid this frame (tag in bits 24 - 31)
	static const uint kStrictFlagNoScreenInReflection = 1u << 16;  // engine reflection-pass fragments take no screen answer
	// (L-H1, spec-r3-hair-denoiser 2.5 (b); reserved in A1's Lighting batch, OFF: nothing sets it yet) a HAIR fragment that kinds 1 - 3 left
	// without a record takes the 3 x 3 record (centre included) with the smallest distance gap, no 6-unit limit (kind 4). Shared strict-bit map:
	// 17 - 19 D3 (LightLimitFix.hlsli), 20 free (D3), 21 this, 22 - 23 free.
	static const uint kStrictFlagRecHairWide = 1u << 21;

	// --- views (bits 6 - 9) ---
	static const uint kViewEstimator = 1u;
	static const uint kViewUnanswered = 2u;
	static const uint kViewCoverage = 3u;
	static const uint kViewMirror = 4u;
	static const uint kViewDirectDiffuse = 5u;
	static const uint kViewDirectSpecular = 6u;
	static const uint kViewSunDirect = 7u;
	static const uint kViewPointDirect = 8u;
	static const uint kViewAmbient = 9u;
	static const uint kViewEmission = 10u;
	static const uint kViewAlbedo = 11u;
	static const uint kViewNormal = 12u;

	// --- estimator ids (view 1) ---
	static const uint kEstNone = 0u;
	static const uint kEstSlot = 1u;
	static const uint kEstWide = 2u;
	static const uint kEstRemainder0 = 3u;
	static const uint kEstRemainder1 = 4u;
	static const uint kEstRecordSlot = 5u;
	static const uint kEstRecordRemainder = 6u;
	static const uint kEstNearby = 7u;
	static const uint kEstMap = 8u;
	static const uint kEstRecordExternal = 9u;

	// --- resources (bound by Ray Tracing only under the contract arm; t57 read only with bit 5) ---
	StructuredBuffer<uint> ContractWords : register(t57);  // parallel to LightLimitFix::lights (t35), clustered index
	Texture2D<uint4> RecordA : register(t54);             // record bits 0 - 63 (R16G16B16A16_UINT)
	Texture2D<uint4> RecordB : register(t58);             // record bits 64 - 127
	Texture2D<unorm float4> RemainderB1 : register(t59);  // remainder bucket 1, the t44 layout

	uint Strict() { return LightLimitFix::StrictFlags; }
	bool Arm(uint a_strict) { return !kProof && (a_strict & kStrictFlagContract) != 0u; }
	bool Bit(uint a_strict, uint a_bit) { return !kProof && (a_strict & a_bit) != 0u; }
	uint View(uint a_strict) { return kProof ? 0u : ((a_strict >> kStrictDebugShift) & 15u); }
	/// The full contract decoder runs for forward fragments only. A prepass permutation reads no record, so its contract arm is the legacy
	/// screen answer (the same call) plus the word's policies (PointPolicy): no second copy of the screen reader in the hot permutations.
	bool FullArm(uint a_strict) { return !RTPointShadows::kPrepassSurface && Arm(a_strict); }
	bool PolicyArm(uint a_strict) { return RTPointShadows::kPrepassSurface && Arm(a_strict); }
	/// Views 1 and 2 are counted in the light loop (contract arm only), into one float.
	bool Tracking(uint a_strict)
	{
		const uint v = View(a_strict);
		return Arm(a_strict) && (v == kViewEstimator || v == kViewUnanswered);
	}

	// --- the per-light word (t57; strict lights and every light under the legacy arm: 0) ---
	uint LightWord(uint a_strict, uint a_clusteredIndex)
	{
		uint w = 0u;
		[branch] if (Arm(a_strict))
			w = ContractWords[a_clusteredIndex];
		return w;
	}
	/// The word of Lighting's light loop entry a_lightIndex (re-read where needed, so no word stays live across the loop body).
	uint LightWordAt(uint a_strict, uint a_lightIndex, uint a_lightOffset)
	{
		uint w = 0u;
		[branch] if (Arm(a_strict) && a_lightIndex >= LightLimitFix::NumStrictLights)
			w = ContractWords[LightLimitFix::lightList[a_lightOffset + (a_lightIndex - LightLimitFix::NumStrictLights)]];
		return w;
	}
	uint WordU(uint a_word) { return a_word & 3u; }           // unanswered policy
	uint WordB(uint a_word) { return (a_word >> 2u) & 3u; }    // remainder bucket (0 / 1; 2 - 3 reserved = 0)
	uint WordC(uint a_word) { return (a_word >> 4u) & 3u; }    // map combine
	uint WordW(uint a_word) { return (a_word >> 6u) & 63u; }   // its weight for C = 2
	uint WordS(uint a_word) { return (a_word >> 12u) & 3u; }   // SSPLS policy
	bool WordN(uint a_word) { return (a_word & (1u << 14u)) != 0u; }  // no Nearby
	bool WordO(uint a_word) { return (a_word & (1u << 15u)) != 0u; }  // forward: record only

	// --- the 128-bit forward record ---
	uint RecWord(uint4 a_rec, uint a_index) { return a_index == 0u ? a_rec.x : (a_index == 1u ? a_rec.y : (a_index == 2u ? a_rec.z : a_rec.w)); }
	/// a_width bits from bit a_pos of the record (a_width <= 16).
	uint RecBits(uint4 a_rec, uint a_pos, uint a_width)
	{
		const uint i = a_pos >> 5u;
		const uint o = a_pos & 31u;
		uint v = RecWord(a_rec, i) >> o;
		if (o + a_width > 32u)
			v |= RecWord(a_rec, i + 1u) << (32u - o);
		return v & ((1u << a_width) - 1u);
	}
	static const uint kRecSunPos = 32u;
	static const uint kRecRem0Pos = 38u;
	static const uint kRecRem1Pos = 44u;
	static const uint kRecSlotPos = 50u;  // slot k: id at 50 + 13 k (7 bits), V6 at 57 + 13 k
	static const uint kRecSlots = 6u;
	static const uint kV6None = 63u;
	static const uint kRecOwn = 1u;
	static const uint kRecShell = 2u;
	static const uint kRecNeighbour = 3u;
	static const uint kRecHairWide = 4u;  // (L-H1)

	uint4 RecordLoad(int3 a_pixel)
	{
		const uint4 a = RecordA.Load(a_pixel);
		const uint4 b = RecordB.Load(a_pixel);
		return uint4(a.x | (a.y << 16u), a.z | (a.w << 16u), b.x | (b.y << 16u), b.z | (b.w << 16u));
	}

	bool RecV6(uint a_bits, out float o_visibility)
	{
		o_visibility = a_bits != kV6None ? float(a_bits) / 62.0 : 1.0;
		return a_bits != kV6None;
	}

	/// The forward record of this fragment (o_rec): 1 = it is the recorded receiver (the legacy kHairTolerance rule), 2 = (bit 10) a HAIR fragment
	/// within kHairShell of it, 3 = (bit 12) the nearest 3 x 3 neighbour record within kHairShell. 0 = none.
	uint RecordEntry(uint a_strict, float2 a_position, float3 a_viewPosition, out uint4 o_rec)
	{
		o_rec = uint4(0u, 0u, 0u, 0u);
		uint kind = 0u;
		[branch] if (!RTPointShadows::kPrepassSurface && Bit(a_strict, kStrictFlagRecValid))
		{
			const float own = length(a_viewPosition);
			const uint4 e = RecordLoad(int3(int2(a_position), 0));
			const float recorded = asfloat(e.x & 0xFFFFFF00u);
			[branch] if ((e.x & 0xFFu) == (a_strict >> 24u) && recorded > 0.0)
			{
				const float gap = recorded - own;
				if (HR_AcceptAt(gap, own, 0.0, kHRHairRecord))  // (stage C) the one test
					kind = kRecOwn;
				else if (kHairPermutation && Bit(a_strict, kStrictFlagRecShell) && HR_AcceptAt(gap, own, 0.0, kHRHairShell))
					kind = kRecShell;
				o_rec = e;
			}
			[branch] if (kind == 0u && kHairPermutation && Bit(a_strict, kStrictFlagRecNeighbour))
			{
				float bestGap = HR_Tolerance(own, 0.0, kHRHairShell);  // (stage C) the shell row'"'"'s tolerance: the search limit
				[unroll] for (int dy = -1; dy <= 1; ++dy)
				{
					[unroll] for (int dx = -1; dx <= 1; ++dx)
					{
						if (dx == 0 && dy == 0)
							continue;
						const uint4 n = RecordLoad(int3(int2(a_position) + int2(dx, dy), 0));
						const float nRecorded = asfloat(n.x & 0xFFFFFF00u);
						const float nGap = abs(nRecorded - own);
						[flatten] if ((n.x & 0xFFu) == (a_strict >> 24u) && nRecorded > 0.0 && nGap <= bestGap)
						{
							bestGap = nGap;
							o_rec = n;
							kind = kRecNeighbour;
						}
					}
				}
			}
			// (L-H1, bit 21, OFF until the hair denoiser lands) No record within the shell anywhere in the 3 x 3: the nearest one, no distance limit, so a
			// deep hair layer or a fringe without its own record does not fall back to the skin behind. Point and HairSunContract treat kind 4 like
			// kind 3 (any record). Non-HAIR permutations unchanged (a wig on a plain shader keeps the kind-1 rule).
			[branch] if (kind == 0u && kHairPermutation && Bit(a_strict, kStrictFlagRecHairWide))
			{
				float bestGap = 3.402823466e+38;
				[unroll] for (int wy = -1; wy <= 1; ++wy)
				{
					[unroll] for (int wx = -1; wx <= 1; ++wx)
					{
						const uint4 n = RecordLoad(int3(int2(a_position) + int2(wx, wy), 0));
						const float nRecorded = asfloat(n.x & 0xFFFFFF00u);
						const float nGap = abs(nRecorded - own);
						[flatten] if ((n.x & 0xFFu) == (a_strict >> 24u) && nRecorded > 0.0 && nGap < bestGap)
						{
							bestGap = nGap;
							o_rec = n;
							kind = kRecHairWide;
						}
					}
				}
			}
		}
		return kind;
	}

	/// The skin-kind (transmission) record of a prepass pixel, this frame's tag.
	bool SkinRecord(uint a_strict, int3 a_pixel, out uint4 o_rec)
	{
		o_rec = uint4(0u, 0u, 0u, 0u);
		bool found = false;
		[branch] if (Bit(a_strict, kStrictFlagRecValid))
		{
			const uint4 e = RecordLoad(a_pixel);
			[flatten] if (e.x == (RTPointShadows::kTransEntry | (a_strict >> 24u)))
			{
				o_rec = e;
				found = true;
			}
		}
		return found;
	}

	/// Source a_source in the record's slots; else (the light holds none of them, kRemainder, not native) the record's remainder of bucket a_bucket.
	bool RecordSlotVisibility(uint a_source, uint a_tag, uint4 a_rec, uint a_bucket, out float o_visibility, out bool o_remainder)
	{
		o_visibility = 1.0;
		o_remainder = false;
		bool traced = false;
		bool inSlots = false;
		[unroll] for (uint k = 0u; k < kRecSlots; ++k)
		{
			const uint id = RecBits(a_rec, kRecSlotPos + 13u * k, 7u);
			const uint b = RecBits(a_rec, kRecSlotPos + 7u + 13u * k, 6u);
			inSlots = inSlots || id == a_source;
			[flatten] if (!traced && id == a_source && b != kV6None)
			{
				o_visibility = float(b) / 62.0;
				traced = true;
			}
		}
		[branch] if (!traced && !inSlots && (a_tag & RTPointShadows::kRemainder) && !(a_tag & RTPointShadows::kNative))
		{
			float v;
			[flatten] if (RecV6(RecBits(a_rec, a_bucket == 1u ? kRecRem1Pos : kRecRem0Pos, 6u), v))
			{
				o_visibility = v;
				traced = true;
				o_remainder = true;
			}
		}
		return traced;
	}

	/// RTPointShadows::HairTagVisibility on the record: second source, window fill strength as there.
	bool RecordTagVisibility(uint a_tag, uint4 a_rec, uint a_bucket, out float o_visibility, out bool o_remainder)
	{
		const uint source = a_tag & RTPointShadows::kSourceMask;
		const uint second = (a_tag >> RTPointShadows::kSecondShift) & RTPointShadows::kSourceMask;
		const uint code = RTPointShadows::TagCode(a_tag);
		float v1, v2;
		bool r1, r2;
		const bool t1 = RecordSlotVisibility(source, a_tag, a_rec, a_bucket, v1, r1);
		bool t2 = false;
		v2 = 1.0;
		r2 = false;
		[branch] if (second != 0u)
			t2 = RecordSlotVisibility(second, a_tag, a_rec, a_bucket, v2, r2);
		const float w2 = second != 0u ? float(code + 1u) / 16.0 : 0.0;
		o_visibility = (t1 && t2) ? lerp(v1, v2, w2) : (t1 ? v1 : v2);
		[branch] if (second == 0u && code != 0u)
			o_visibility = 1.0 - (1.0 - o_visibility) * (1.0 - float(code) / 7.0);
		o_remainder = (t1 && r1) || (!t1 && t2 && r2);
		return t1 || t2;
	}

	/// The remainder bucket a_bucket of a prepass pixel: t44 (bucket 0) or t59 (bucket 1, with bit 14).
	bool ScreenRemainder(uint a_strict, int3 a_pixel, uint a_bucket, out float o_visibility)
	{
		float2 rem = float2(1.0, 0.0);
		[branch] if (a_bucket == 0u)
			rem = RTPointShadows::RemainderVisibility.Load(a_pixel).xy;
		else if (Bit(a_strict, kStrictFlagRemB1))
			rem = RemainderB1.Load(a_pixel).xy;
		o_visibility = rem.y > (15.5 / 255.0) ? rem.x : 1.0;
		return rem.y > (15.5 / 255.0);
	}

	/// View 1: which screen estimator RTPointShadows::GetEx answered from (debug only; it re-reads the pixel's slots).
	uint ScreenEstimator(uint a_tag, int3 a_pixel, bool a_here)
	{
		const uint source = a_tag & RTPointShadows::kSourceMask;
		const uint second = (a_tag >> RTPointShadows::kSecondShift) & RTPointShadows::kSourceMask;
		const uint4 ids = uint4(RTPointShadows::Sources.Load(a_pixel) * 255.0 + 0.5) & RTPointShadows::kSourceMask;
		uint est = kEstRemainder0;
		if (!a_here)
			est = kEstNearby;
		else if (any(ids == source.xxxx) || (second != 0u && any(ids == second.xxxx)))
			est = kEstSlot;
		else if (a_tag & RTPointShadows::kWide)
			est = kEstWide;
		return est;
	}

	/// The contract arm of RTPointShadows::GetEx2 (Lighting's point-light visibility). a_hasMap: an engine shadow-map light in a shadowed draw.
	/// o_estimator: kEst* (view 1).
	bool Point(uint a_tag, uint a_word, uint a_strict, bool a_hasMap, bool a_inReflection, float2 a_position, float2 a_screenUV, float3 a_viewPosition, float a_fragmentZ, uint a_eyeIndex, out float o_visibility, out uint o_estimator, inout float io_track)
	{
		o_visibility = 1.0;
		o_estimator = kEstNone;
		bool found = false;
		const uint source = a_tag & RTPointShadows::kSourceMask;
		const bool split = (a_tag & RTPointShadows::kSplit) && a_screenUV.x >= 0.5;
		const bool screen = !split && !(Bit(a_strict, kStrictFlagNoScreenInReflection) && a_inReflection);
		const uint bucket = WordB(a_word) == 1u ? 1u : 0u;
		const int3 pixel = int3(int2(a_position), 0);
		uint4 rec = uint4(0u, 0u, 0u, 0u);
		uint kind = 0u;
		bool remainder = false;
		[branch] if (source != 0u && screen)
		{
			kind = RecordEntry(a_strict, a_position, a_viewPosition, rec);
			[branch] if (kind != 0u)
			{
				found = RecordTagVisibility(a_tag, rec, bucket, o_visibility, remainder);
				o_estimator = found ? (remainder ? kEstRecordRemainder : kEstRecordSlot) : kEstNone;
			}
			const bool skipScreen = (kind != 0u && Bit(a_strict, kStrictFlagRecNoBorrow)) || (WordO(a_word) && !RTPointShadows::kPrepassSurface);
			[branch] if (!found && !skipScreen)
			{
				bool external = false;
				[branch] if (kHairPermutation && Bit(a_strict, kStrictFlagRecExternal))
				{
					uint4 skin;
					[branch] if (SkinRecord(a_strict, pixel, skin))
					{
						external = RecordTagVisibility(a_tag, skin, bucket, o_visibility, remainder);
						found = external;
						o_estimator = external ? kEstRecordExternal : kEstNone;
					}
				}
				[branch] if (!external)
				{
					const bool own = (a_strict & RTPointShadows::kStrictFlagOwnRtOnly) != 0u;
					found = RTPointShadows::GetEx(a_tag, a_position, a_screenUV, a_viewPosition, a_fragmentZ, a_eyeIndex, own,
						(a_strict & RTPointShadows::kStrictFlagNearby) != 0u && !WordN(a_word), o_visibility);
					[branch] if (found && View(a_strict) == kViewEstimator)
					{
						const float sceneDepth = SharedData::GetScreenDepth(a_screenUV, a_eyeIndex);
						const float depth = (own && !RTPointShadows::kPrepassSurface) ? SharedData::GetScreenDepth(a_fragmentZ) : a_viewPosition.z;
						const bool here = (own && !RTPointShadows::kPrepassSurface) ? HR_AcceptAt(sceneDepth - depth, depth, 0.0, kHROwnSurface) : HR_AcceptAt(sceneDepth - depth, depth, 0.0, kHRNear);  // (stage C) the one test
						o_estimator = ScreenEstimator(a_tag, pixel, here);
					}
				}
			}
		}
		// Word U: an unanswered light takes the remainder ratio of bucket B (natives and source-0 lights too; U = 2: not a light with a map).
		const uint u = WordU(a_word);
		[branch] if (!found && screen && (u == 1u || (u == 2u && !a_hasMap)))
		{
			[branch] if (kind != 0u)
				found = RecV6(RecBits(rec, bucket == 1u ? kRecRem1Pos : kRecRem0Pos, 6u), o_visibility);
			else if (RTPointShadows::kPrepassSurface)
				found = ScreenRemainder(a_strict, pixel, bucket, o_visibility);
			o_estimator = found ? (kind != 0u ? kEstRecordRemainder : (bucket == 1u ? kEstRemainder1 : kEstRemainder0)) : kEstNone;
		}
		// View 4 (mirror): the legacy arm on the same frame's data; any difference in (answered, V) marks the fragment.
		[branch] if (View(a_strict) == kViewMirror)
		{
			float legacyVisibility;
			const bool legacy = RTPointShadows::GetEx2(a_tag, a_strict, a_position, a_screenUV, a_viewPosition, a_fragmentZ, a_eyeIndex, legacyVisibility);
			io_track = (legacy != found || (legacy && asuint(legacyVisibility) != asuint(o_visibility))) ? 1.0 : io_track;
		}
		return found;
	}

	/// The contract arm in a prepass permutation: the legacy screen answer (io_found / io_visibility, from RTPointShadows::GetEx2) and the word's
	/// policies that apply to the depth-buffer surface: bit 16 (reflection passes) and U (the remainder bucket for an unanswered light).
	void PointPolicy(uint a_tag, uint a_word, uint a_strict, bool a_hasMap, bool a_inReflection, float2 a_position, float2 a_screenUV, inout bool io_found, inout float io_visibility, inout uint io_estimator)
	{
		const bool split = (a_tag & RTPointShadows::kSplit) && a_screenUV.x >= 0.5;
		const bool screen = !split && !(Bit(a_strict, kStrictFlagNoScreenInReflection) && a_inReflection);
		const int3 pixel = int3(int2(a_position), 0);
		const uint bucket = WordB(a_word) == 1u ? 1u : 0u;
		[flatten] if (!screen)
		{
			io_found = false;
			io_visibility = 1.0;
		}
		io_estimator = (io_found && View(a_strict) == kViewEstimator) ? ScreenEstimator(a_tag, pixel, true) : kEstNone;
		const uint u = WordU(a_word);
		[branch] if (!io_found && screen && (u == 1u || (u == 2u && !a_hasMap)))
		{
			io_found = ScreenRemainder(a_strict, pixel, bucket, io_visibility);
			io_estimator = io_found ? (bucket == 1u ? kEstRemainder1 : kEstRemainder0) : kEstNone;
		}
	}

	/// The contract arm of RTPointShadows::HairSun.
	bool HairSunContract(uint a_strict, float2 a_position, float3 a_viewPosition, out float o_visibility)
	{
		o_visibility = 1.0;
		uint4 rec;
		bool found = RecordEntry(a_strict, a_position, a_viewPosition, rec) != 0u;
		float v;
		found = found && RecV6(RecBits(rec, kRecSunPos, 6u), v);
		[flatten] if (found)
			o_visibility = v;
		return found;
	}

	/// The contract arm of RTPointShadows::TransmissionVisibility / TransmissionSun (prepass skin pixels).
	bool TransmissionContract(uint a_tag, uint a_strict, float2 a_position, out float o_visibility)
	{
		o_visibility = 1.0;
		bool found = false;
		uint4 rec;
		[branch] if (RTPointShadows::kPrepassSurface && (a_tag & RTPointShadows::kSourceMask) != 0u && SkinRecord(a_strict, int3(int2(a_position), 0), rec))
		{
			bool remainder;
			found = RecordTagVisibility(a_tag, rec, 0u, o_visibility, remainder);
		}
		return found;
	}
	bool TransmissionSunContract(uint a_strict, float2 a_position, out float o_visibility)
	{
		o_visibility = 1.0;
		uint4 rec;
		bool found = RTPointShadows::kPrepassSurface && SkinRecord(a_strict, int3(int2(a_position), 0), rec);
		float v;
		found = found && RecV6(RecBits(rec, kRecSunPos, 6u), v);
		[flatten] if (found)
			o_visibility = v;
		return found;
	}

	// --- the call sites' entries: one selector each (the legacy call is the old text) ---
	bool HairSun(uint a_strict, float2 a_position, float3 a_viewPosition, out float o_visibility)
	{
		bool found;
		[branch] if (Arm(a_strict))
			found = HairSunContract(a_strict, a_position, a_viewPosition, o_visibility);
		else
			found = RTPointShadows::HairSun(a_strict, a_position, a_viewPosition, o_visibility);
		return found;
	}
	bool TransmissionVisibility(uint a_tag, float2 a_position, out float o_visibility)
	{
		bool found;
		[branch] if (Arm(Strict()))
			found = TransmissionContract(a_tag, Strict(), a_position, o_visibility);
		else
			found = RTPointShadows::TransmissionVisibility(a_tag, a_position, o_visibility);
		return found;
	}
	bool TransmissionSun(float2 a_position, out float o_visibility)
	{
		bool found;
		[branch] if (Arm(Strict()))
			found = TransmissionSunContract(Strict(), a_position, o_visibility);
		else
			found = RTPointShadows::TransmissionSun(a_position, o_visibility);
		return found;
	}

	/// Word C (shadow-map lights answered by RT): 1 = min(RT, map), 2 = lerp(RT, min(RT, map), W / 63), 3 = the map only.
	void CombineMap(uint a_strict, uint a_lightIndex, uint a_lightOffset, bool a_rtShadow, float a_rtVisibility, bool a_hasMap, float a_map, inout float io_shadowComponent, inout float io_lightShadow, inout bool io_rtApplied)
	{
		const uint a_word = LightWordAt(a_strict, a_lightIndex, a_lightOffset);
		const uint c = WordC(a_word);
		[branch] if (a_hasMap && a_rtShadow && c != 0u)
		{
			const float both = min(a_rtVisibility, a_map);
			io_shadowComponent = c == 1u ? both : (c == 2u ? lerp(a_rtVisibility, both, float(WordW(a_word)) / 63.0) : a_map);
			io_lightShadow = io_shadowComponent;
			io_rtApplied = true;
		}
	}

	/// Word S: 1 = no screen-space light shadows beside an RT answer; 2 = always beside it (the traced casters within the tag's contact length).
	void SsplsPolicy(uint a_strict, uint a_lightIndex, uint a_lightOffset, bool a_rtShadow, inout bool io_nonRT, inout bool io_rtSkip)
	{
		const uint a_word = LightWordAt(a_strict, a_lightIndex, a_lightOffset);
		const uint s = WordS(a_word);
		[flatten] if (s == 1u)
			io_nonRT = false;
		else if (s == 2u)
		{
			io_nonRT = a_rtShadow;
			io_rtSkip = false;
		}
	}

	/// Views 1 and 2 in the light loop, into one float (io_track). View 1: the brightest light's estimator, packed as
	/// floor(min(luminance, 64) x 4096) x 16 + estimator (exact in a float: 22 bits), so max() keeps the brightest. View 2: the count of lights
	/// that reach the fragment with neither an RT answer nor a shadow map.
	void Track(inout float io_track, uint a_strict, bool a_found, uint a_estimator, bool a_hasMap, float3 a_lightColor, float a_lightAngle)
	{
		const uint view = View(a_strict);
		[branch] if (view == kViewEstimator)
		{
			const float lum = dot(a_lightColor, float3(0.2126, 0.7152, 0.0722)) * saturate(a_lightAngle);
			io_track = max(io_track, floor(min(lum, 64.0) * 4096.0) * 16.0 + float(a_found ? a_estimator : (a_hasMap ? kEstMap : kEstNone)));
		}
		else if (view == kViewUnanswered)
			io_track += (!a_found && !a_hasMap && a_lightAngle > 0.0) ? 1.0 : 0.0;
	}

	// --- the light loop's sites (the word re-read at each) ---
	/// Forward fragments: the contract decoder (Point) and views 1 / 2.
	bool PointSite(uint a_tag, uint a_strict, uint a_lightIndex, uint a_lightOffset, bool a_hasMap, bool a_inReflection, float2 a_position, float2 a_screenUV, float3 a_viewPosition, float a_fragmentZ, uint a_eyeIndex,
		float3 a_lightColor, float a_lightAngle, out float o_visibility, inout float io_track)
	{
		uint estimator;
		const bool found = Point(a_tag, LightWordAt(a_strict, a_lightIndex, a_lightOffset), a_strict, a_hasMap, a_inReflection, a_position, a_screenUV, a_viewPosition, a_fragmentZ, a_eyeIndex, o_visibility, estimator, io_track);
		Track(io_track, a_strict, found, estimator, a_hasMap, a_lightColor, a_lightAngle);
		return found;
	}
	/// Prepass fragments: the legacy answer (io_found / io_visibility) + the word's policies, and views 1 / 2.
	void PolicySite(uint a_tag, uint a_strict, uint a_lightIndex, uint a_lightOffset, bool a_hasMap, bool a_inReflection, float2 a_position, float2 a_screenUV,
		float3 a_lightColor, float a_lightAngle, inout bool io_found, inout float io_visibility, inout float io_track)
	{
		const uint word = LightWordAt(a_strict, a_lightIndex, a_lightOffset);
		uint estimator = kEstNone;
		[branch] if (word != 0u || (a_strict & kStrictFlagNoScreenInReflection) != 0u || View(a_strict) == kViewEstimator)
			PointPolicy(a_tag, word, a_strict, a_hasMap, a_inReflection, a_position, a_screenUV, io_found, io_visibility, estimator);
		Track(io_track, a_strict, io_found, estimator, a_hasMap, a_lightColor, a_lightAngle);
	}

	/// The term captured at a Lighting site (views 5 - 10).
	void Capture(inout float3 io_term, uint a_view, float3 a_value)
	{
		[branch] if (View(Strict()) == a_view)
			io_term = a_value;
	}
	void CaptureDirect(inout float3 io_term, float3 a_diffuse, float3 a_specular)
	{
		const uint view = View(Strict());
		[branch] if (view == kViewDirectDiffuse || view == kViewSunDirect || view == kViewPointDirect)
			io_term = a_diffuse;
		else if (view == kViewDirectSpecular)
			io_term = a_specular;
	}

	float3 EstimatorColour(uint a_est)
	{
		static const float3 kColours[10] = {
			float3(1.0, 0.0, 0.0),   // none
			float3(0.0, 1.0, 0.0),   // slot
			float3(0.0, 0.6, 0.0),   // wide
			float3(0.0, 0.0, 1.0),   // remainder bucket 0
			float3(0.5, 0.0, 1.0),   // remainder bucket 1
			float3(0.0, 1.0, 1.0),   // record slot
			float3(0.0, 0.5, 1.0),   // record remainder
			float3(1.0, 1.0, 0.0),   // Nearby
			float3(1.0, 0.5, 0.0),   // engine map
			float3(1.0, 0.0, 1.0)    // record external
		};
		return kColours[min(a_est, 9u)];
	}

	/// The final colour (Lighting's psout.Diffuse.xyz): a_color unless a view is on.
	float3 DebugOut(float3 a_color, float3 a_term, float3 a_albedo, float3 a_normal, float2 a_position, float3 a_viewPosition)
	{
		float3 o = a_color;
		const uint strict = Strict();
		const uint view = View(strict);
		[branch] if (view != 0u)
		{
			if (view == kViewEstimator)
				o = a_term.x > 0.0 ? EstimatorColour(uint(fmod(a_term.x, 16.0))) : float3(0.1, 0.1, 0.1);
			else if (view == kViewUnanswered)
				o = LightLimitFix::TurboColormap(saturate(a_term.x / 8.0));
			else if (view == kViewCoverage)
			{
				uint4 rec;
				const uint kind = RecordEntry(strict, a_position, a_viewPosition, rec);
				uint4 skin;
				if (RTPointShadows::kPrepassSurface)
					o = float3(0.15, 0.15, 0.15);
				else if (kind == kRecOwn)
					o = float3(0.0, 1.0, 0.0);
				else if (kind == kRecShell)
					o = float3(0.0, 1.0, 1.0);
				else if (Bit(strict, kStrictFlagRecHairWide) && kind == kRecHairWide)
					o = float3(0.6, 0.0, 1.0);  // (L-H1) purple: the nearest 3 x 3 record, no shell limit
				else if (kind == kRecNeighbour)
					o = float3(0.0, 0.3, 1.0);
				else if (kHairPermutation && Bit(strict, kStrictFlagRecExternal) && SkinRecord(strict, int3(int2(a_position), 0), skin))
					o = float3(1.0, 1.0, 0.0);
				else
					o = float3(1.0, 0.4, 0.0);
			}
			else if (view == kViewMirror)
				o = a_term.x > 0.0 ? float3(1.0, 0.0, 1.0) : a_color * 0.25;
			else if (view <= kViewEmission)
				o = a_term;
			else if (view == kViewAlbedo)
				o = a_albedo;
			else if (view == kViewNormal)
				o = a_normal * 0.5 + 0.5;
		}
		return o;
	}
}

#endif  // RT_VISIBILITY_CONTRACT_HLSLI
