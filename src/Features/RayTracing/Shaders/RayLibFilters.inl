// (S1.3 C3, specs\spec-s13.md sections 2.4 / 3; decision 1) RayLib's named filters: the rule logic of every character loop, verbatim from the
// S1.2 kernels (TraceShadowsCS, TracePointLightsCS, TraceHairCS, TraceAOCS, Visibility.hlsli). RayLibTrace.inl's filter form includes this file
// at each part of the generated ray function, with RL_FILTER = the filter (RL_F_*, RayLib.hlsli: the S13.3 coverage numbers) and RL_PART =
//   RL_P_PROLOGUE        statements before the RayDesc (gates, output defaults, locals the S1.2 function declared there)
//   RL_P_PRE_QUERY       between the RayDesc and the query
//   RL_P_AFTER_TRACE     after TraceRayInline (the call counter, the loop's locals and budget)
//   RL_P_BODY            the loop body after the candidate-type check (one candidate's decision)
//   RL_P_EPILOGUE        after the loop (the commit counter, the outputs, the return)
//   RL_P_AFTER_TRACE_PLAIN / RL_P_EPILOGUE_PLAIN   the same for the no-loop form (RT_ALPHA off) of the filters that have one
// The call site keeps the function's name, signature and ray (origin, direction, TMin, TMax, flags, mask). Nothing here is unified or changed:
// each filter is its kernel's S1.2 code, with its quirks (spec section 9); the RT_ALPHA / RT_POLICY_* switches sit where they sat.
// No include guard: included many times, each time expanding only the part asked for.
#if RL_FILTER == RL_F_CHARACTER_ANY_HIT  // CharacterAnyHit (TraceShadowsCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(0u, 0u);
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(0u, 1u);
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
		if (VisLayerSkip(sheet, q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT())) {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (54e) a hair layer already counted
			continue;
		}
#endif
		if (budget == 0u ? VisBudgetBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), direction) : VisCutBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(),
								footprint + q.CandidateTriangleRayT() * C.ToSun.w, direction))
		{
			DBG_CAND(q, kVerdictCommitted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
		} else {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);
			budget -= 1u;
		}
#	elif RL_PART == RL_P_EPILOGUE
	RL_COVER_COMMIT(q, 0u);
	DBG_AFTER(q, true);
	tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	elif RL_PART == RL_P_AFTER_TRACE_PLAIN
	RL_COVER_EVENT(0u, 0u);
#	elif RL_PART == RL_P_EPILOGUE_PLAIN
	RL_COVER_COMMIT(q, 0u);
	DBG_AFTER(q, true);
	tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_CHARACTER_CLOSEST_HIT  // CharacterClosestHit (TraceShadowsCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE_PLAIN
	RL_COVER_EVENT(17u, 0u);
#	elif RL_PART == RL_P_EPILOGUE_PLAIN
	RL_COVER_COMMIT(q, 17u);
	tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_CHARACTER_NEAREST_HIT  // CharacterNearestHit (TraceShadowsCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(1u, 0u);
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(1u, 1u);
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
		if (VisLayerSkip(sheet, q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT())) {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (54e) a hair layer already counted
			continue;
		}
#endif
		if (budget == 0u) {
			// (53az) kVisAzBudget: a character cut-out past the budget at its average coverage (closest hit goes on), else solid as before.
			const bool past = (g_visAz & kVisAzBudget) != 0u && q.CandidateInstanceID() != 0u &&
			                  (AlphaInfos[q.CandidateInstanceID() - 1u].Flags & kAlphaFlagCharacter) != 0u;
			if (!past || VisBudgetBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), direction)) {
				DBG_CAND(q, kVerdictCommitted, kRuleNone);
				q.CommitNonOpaqueTriangleHit();
				if (!past)
					q.Abort();
			}
			continue;
		}
		budget -= 1u;
		if (VisCutBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint + q.CandidateTriangleRayT() * C.ToSun.w, direction))
		{
			DBG_CAND(q, kVerdictAccepted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
		} else {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);
		}
#	elif RL_PART == RL_P_EPILOGUE
	RL_COVER_COMMIT(q, 1u);
	DBG_AFTER(q, true);
	tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	elif RL_PART == RL_P_AFTER_TRACE_PLAIN
	RL_COVER_EVENT(1u, 0u);
#	elif RL_PART == RL_P_EPILOGUE_PLAIN
	RL_COVER_COMMIT(q, 1u);
	DBG_AFTER(q, true);
	tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_CHARACTER_SKIP_OWN  // CharacterSkipOwn (TraceShadowsCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(2u, 0u);
#	if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#	endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(2u, 1u);
		if ((q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu) == a_skipKey &&
			!(a_keepNonHair && q.CandidateInstanceID() != 0u && !VisIsHair(q.CandidateInstanceID()))) {
			DBG_CAND(q, kVerdictRejected, kRuleSmooth);
			continue;
		}
		bool blocks = q.CandidateInstanceID() == 0u;
#	if defined(RT_ALPHA)
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
		if (VisLayerSkip(sheet, q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT())) {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (54e) a hair layer already counted
			continue;
		}
#endif
		if (!blocks) {
			if (budget == 0u ? VisBudgetBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), direction) : VisCutBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint + q.CandidateTriangleRayT() * C.ToSun.w, direction))
				blocks = true;
			else {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
				budget -= 1u;
			}
		}
#	else
		blocks = true;  // as the 53aa query (forced opaque); this variant runs only on frames without alpha-tested instances
#	endif
		if (blocks) {
			DBG_CAND(q, a_closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
			if (!a_closest)
				q.Abort();
		}
#	elif RL_PART == RL_P_EPILOGUE
	RL_COVER_COMMIT(q, 2u);
	tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_OWN_BODY_SMOOTH  // OwnBodySmooth (Visibility.hlsli)
#	if RL_PART == RL_P_PROLOGUE
	o_selfT = -1.0;
	const uint receiver = r.code & 0xFFFFFFu;
	const bool side = a_side && (r.code & kBodyFrontKnown) != 0u;
	const bool outerFront = (r.code & kBodyOuterFront) != 0u;
	const bool ownTriSide = (a_rules & kVisOwnTriSide) != 0u && side;
	const bool closest = (a_rules & kVisClosest) != 0u;
	const bool nearRelease = (a_rules & kVisNearRelease) != 0u && dot(r.ns, dir) > 0.0;  // (53ai)
	// (53ay) kVisAyHorizon: a sample below the smooth tangent plane is blocked by the smooth body itself (no ray); kVisAyExit: exits past the facet
	// scale block (no o_selfT discount).
	const bool horizon = (g_visAy & kVisAyHorizon) != 0u;
	const bool exitRule = (g_visAy & kVisAyExit) != 0u;
	[branch] if (horizon && dot(r.ns, dir) < 0.0)
	{
		o_tHit = 0.0;
		return true;
	}
#if defined(RT_ALPHA)
	const bool hairCaster = (a_rules & kVisHairCaster) != 0u;
	const bool hairOnly = (a_rules & kVisHairOnly) != 0u;                       // (53af) B.
	const bool hairStoch = (a_rules & kVisHairStoch) != 0u;                     // (53af) C.
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#endif
	float backMin = 1e30;
#	elif RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(3u, 0u);
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(3u, 1u);
		const uint id = q.CandidateInstanceID();
		if (q.CandidateInstanceContributionToHitGroupIndex() != receiver) {
			DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
			continue;
		}
		if (id != 0u) {
#if defined(RT_ALPHA)
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
			if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT())) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (54e) a hair layer already counted
				continue;
			}
#endif
			// (53al) Own Clothing Cut-outs: Average Coverage: the receiver's non-hair cut-outs (fishnet, lace, sheer fabric) are casters of this
			// ray from the smooth start at their prefiltered coverage (VisClothBlocks): a net lying on the skin darkens all of it by its thread
			// coverage instead of only where a ray happens to reach it past the character TMin (the blotches). The callers leave these parts to
			// this ray (no second test). Footprint: the pixel's (the sun: g_visPixelFootprint) plus the light cone's growth.
			[branch] if (g_visClothCov && !VisIsHair(id))
			{
				const float tc = q.CandidateTriangleRayT();
				if (owner != 0u && receiver == owner && tc >= ownerTMax) {
					DBG_CAND(q, kVerdictRejected, kRuleCarrier);
					continue;
				}
				const float fp = (g_visPixelFootprint > 0.0 ? g_visPixelFootprint : a_footprint) + tc * (a_footprintPerT + g_visConePerT);
				if (budget == 0u ? VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir) : VisClothBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), fp, dir)) {
					DBG_CAND(q, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
					q.CommitNonOpaqueTriangleHit();
					if (!closest)
						q.Abort();
				} else {
					DBG_CAND(q, kVerdictRejected, kRuleAlpha);
					budget -= 1u;
				}
				continue;
			}
			// (53ac) Own hair / cut-outs as ordinary casters: from the smooth start, TMin 0, the alpha test at the footprint mip, committed.
			// (53af) B.: hair class only (other own cut-outs: as 53aa, not candidates of this ray).
			[branch] if (hairCaster)
			{
				if (hairOnly && !VisIsHair(id)) {
					DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
					continue;
				}
				const float tc = q.CandidateTriangleRayT();
				if (owner != 0u && receiver == owner && tc >= ownerTMax) {
					DBG_CAND(q, kVerdictRejected, kRuleCarrier);
					continue;
				}
				if (budget == 0u ? VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir) : VisOwnCutBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), a_footprint + tc * a_footprintPerT, dir, hairStoch)) {
					DBG_CAND(q, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
					q.CommitNonOpaqueTriangleHit();
					if (!closest)
						q.Abort();
				} else {
					DBG_CAND(q, kVerdictRejected, kRuleAlpha);
					budget -= 1u;
				}
				continue;
			}
#endif
			DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
			continue;
		}
		const float t = q.CandidateTriangleRayT();
		if (owner != 0u && receiver == owner && t >= ownerTMax) {
			DBG_CAND(q, kVerdictRejected, kRuleCarrier);
			continue;
		}
		const bool front = q.CandidateTriangleFrontFace();
		if (q.CandidateInstanceIndex() == r.inst && q.CandidateGeometryIndex() == r.geom && q.CandidatePrimitiveIndex() == r.prim) {
			// The receiving triangle. 53v: always skipped (the smooth surface lies above it). (53ac) kVisOwnTriSide: met from its outer side the
			// ray goes below its plane (Ng . dir < 0): it blocks as any outer side does; met from inside (the start lay under the plane, the light
			// above it): skipped -- Cycles' r_skip_self (the own triangle is skipped only when Ng . L > 0).
			if (horizon || !ownTriSide || front != outerFront) {  // (53ay) horizon: always skipped (self by id; Ns decides the terminator)
				DBG_CAND(q, kVerdictRejected, ownTriSide ? VIS_RULE_OWNTRI_INSIDE : kRulePrimitive);
				continue;
			}
		}
		// (53ai) kVisNearRelease: a hit nearer than kRoNearReleaseT on the same sheet of the surface (its smooth normal within
		// acos(kVisNearReleaseCos) of the receiver's: a neighbouring facet or a coincident seam), the smooth surface facing the sample.
		// A fold (the blocker facing the receiver: under the breasts, the jaw over the neck) keeps blocking.
		[branch] if (nearRelease && t < kRoNearReleaseT)
		{
			float3 nh;
			if (VisSmoothNormalAt(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), nh) &&
				dot(nh, r.ns) > kVisNearReleaseCos) {
				DBG_CAND(q, kVerdictRejected, VIS_RULE_NEAR);
				continue;
			}
		}
		// (53ay) kVisAyExit: an entry (or a hit whose side is unknown) blocks; an exit blocks past the facet scale, inside it it is the own sheet.
		[branch] if (exitRule)
		{
			if (!side || front == outerFront || t >= kRoNearReleaseT) {
				DBG_CAND(q, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
				q.CommitNonOpaqueTriangleHit();
				if (!closest)
					q.Abort();
			} else {
				DBG_CAND(q, kVerdictRejected, kRuleInside);
			}
			continue;
		}
		if (!side) {
			DBG_CAND(q, kVerdictNoted, kRuleFacing);
			o_selfT = o_selfT < 0.0 ? t : min(o_selfT, t);
			continue;
		}
		if (front == outerFront) {
			DBG_CAND(q, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
			if (!closest)
				q.Abort();
		} else {
			DBG_CAND(q, kVerdictNoted, kRuleInside);
			backMin = min(backMin, t);
		}
#	elif RL_PART == RL_P_EPILOGUE
	RL_COVER_COMMIT(q, 3u);
	o_tHit = q.CommittedRayT();
	const bool blocked = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	if (!blocked && backMin < 1e30)
		o_selfT = backMin;
	return blocked;
#	endif
#elif RL_FILTER == RL_F_VIS_NEAR_OTHERS  // VisNearOthers (Visibility.hlsli)
#	if RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(4u, 0u);
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(4u, 1u);
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		const float t = q.CandidateTriangleRayT();
		if (a_ownKey != 0u && key == a_ownKey) {
#if defined(RT_POLICY_RECORD3)  // (S0.4 round 7, replay-only) not a TMin release: own instances are not candidates of this query by design
			DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
#else
			DBG_CAND(q, kVerdictRejected, kRuleTMin);  // the receiver's own instances keep the character ray's TMin
#endif
			continue;
		}
		if (a_owner != 0u && key == a_owner && t >= a_ownerTMax) {
			DBG_CAND(q, kVerdictRejected, kRuleCarrier);
			continue;
		}
		const uint id = q.CandidateInstanceID();
		bool blocks;
		if (id == 0u) {
			float3 ns;
			blocks = VisSmoothNormalAt(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), ns) &&
			         dot(ns, a_dir) < 0.0;
			if (!blocks) {
				DBG_CAND(q, kVerdictRejected, kRuleInside);  // leaving the other actor (or no surface record)
			}
		} else {
#if defined(RT_ALPHA)
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
			if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), t)) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (54e) a hair layer already counted
				continue;
			}
#endif
			blocks = budget == 0u ? VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), a_dir) : VisCutBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), a_footprint + t * a_perT, a_dir);
			if (!blocks) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
				budget -= 1u;
			}
#else
			blocks = a_cutoutsBlock;
			if (!blocks) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
			}
#endif
		}
		if (blocks) {
			DBG_CAND(q, kVerdictCommitted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
		}
#	elif RL_PART == RL_P_EPILOGUE
	RL_COVER_COMMIT(q, 4u);
	o_tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_BLOCKED_EXCEPT  // BlockedExcept (TracePointLightsCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(6u, 0u);
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(6u, 1u);
		if (q.CandidateInstanceContributionToHitGroupIndex() == owner && q.CandidateTriangleRayT() >= ownerTMax) {
			DBG_CAND(q, kVerdictRejected, kRuleCarrier);
			continue;
		}
		const uint id = q.CandidateInstanceID();
		bool blocks = id == 0u;
#if defined(RT_ALPHA)
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
		if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT())) {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (54e) a hair layer already counted
			continue;
		}
#endif
		if (!blocks) {
			if (budget == 0u ? VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir) : VisCutBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint, dir))
				blocks = true;
			else {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
				budget -= 1u;
			}
		}
#else
		if (!blocks) {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (53z note) a cut-out instance: not tested without RT_ALPHA (never blocks)
		}
#endif
		if (blocks) {
			DBG_CAND(q, kVerdictCommitted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
		}
#	elif RL_PART == RL_P_EPILOGUE
	RL_COVER_COMMIT(q, 6u);
	tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_BLOCKED_BODY  // BlockedBody (TracePointLightsCS.hlsl)
#	if RL_PART == RL_P_PROLOGUE
	o_selfT = -1.0;
	const uint receiver = receiverCode & 0xFFFFFFu;
	const bool side = (a_rules & kBody2Side) != 0u && (receiverCode & kBodyFrontKnown) != 0u && !a_smoothOwn;
	const bool outerFront = (receiverCode & kBodyOuterFront) != 0u;
	float backMin = 1e30;   // (53t item 1) the nearest own inner-side hit that counts
#	elif RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(7u, 0u);
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(7u, 1u);
		const uint key = q.CandidateInstanceContributionToHitGroupIndex();
		const float t = q.CandidateTriangleRayT();
		if (owner != 0u && key == owner && t >= ownerTMax) {
			DBG_CAND(q, kVerdictRejected, kRuleCarrier);
			continue;
		}
#if defined(RT_ALPHA)
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
		if (VisLayerSkip(sheet, q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), t)) {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (54e) a hair layer already counted
			continue;
		}
#endif
#endif
		const uint id = q.CandidateInstanceID();
		// (53t) The own body's opaque triangles under item 1 (the query starts at 0 for them); (53v) none with the smooth start.
		[branch] if ((side || a_smoothOwn) && key == receiver && id == 0u)
		{
			if (a_smoothOwn || t < tMin) {
				DBG_CAND(q, kVerdictRejected, a_smoothOwn ? kRuleSmooth : kRuleTMin);
				continue;
			}
			if (q.CandidateTriangleFrontFace() == outerFront) {
				DBG_CAND(q, kVerdictCommitted, kRuleNone);
				q.CommitNonOpaqueTriangleHit();  // an outer side: the ray enters a part of the body from outside
				q.Abort();
			} else {
				[branch] if ((g_visAy & kVisAyExit) != 0u)
				{
					DBG_CAND(q, kVerdictCommitted, kRuleNone);  // (53ay) an exit past the TMin blocks (no facing discount)
					q.CommitNonOpaqueTriangleHit();
					q.Abort();
				}
				else
				{
					DBG_CAND(q, kVerdictNoted, kRuleInside);
					backMin = min(backMin, t);
				}
			}
			continue;
		}
		// (53ac) Own hair / cut-outs as ordinary casters (a_hairMode 1), or left to the smooth-start ray (2).
		// (53af) B.: hair class only; other own cut-outs fall through to the 53aa path (TMin, facing rule).
		[branch] if (a_hairMode != 0u && key == receiver && id != 0u && ((a_hairRules & kVisHairOnly) == 0u || VisIsHair(id)))
		{
			if (a_hairMode == 2u) {
				DBG_CAND(q, kVerdictRejected, kRuleSmooth);
				continue;
			}
#if defined(RT_ALPHA)
			if (budget == 0u ? VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir) :
			                     VisOwnCutBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint, dir, (a_hairRules & kVisHairStoch) != 0u)) {
				DBG_CAND(q, kVerdictCommitted, kRuleNone);
				q.CommitNonOpaqueTriangleHit();
				q.Abort();
			} else {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
				budget -= 1u;
			}
#else
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // a cut-out instance: not tested without RT_ALPHA
#endif
			continue;
		}
		// (53al) Own Clothing Cut-outs: Average Coverage with the smooth-start ray running: its parts are that ray's (OwnBodySmooth), not this one's.
		[branch] if (g_clothOnSmooth && key == receiver && id != 0u && !VisIsHair(id))
		{
			DBG_CAND(q, kVerdictRejected, kRuleSmooth);
			continue;
		}
		if (t < tMin) {
			DBG_CAND(q, kVerdictRejected, kRuleTMin);
			continue;  // (53t) a query from 0: everything else from the TMin as before (no alpha budget spent)
		}
		bool blocks = id == 0u;
#if defined(RT_ALPHA)
		if (!blocks) {
			// (53al) Own Clothing Cut-outs: Average Coverage: a non-hair cut-out of the receiver (fishnet, lace) at its coverage prefiltered over
			// the pixel's footprint plus the light cone's growth to the hit (g_visConePerT); other cut-outs as before (hair: VisCutBlocks).
			const bool ownCloth = g_visClothCov && key == receiver && !VisIsHair(id);
			if (budget == 0u ? VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir) : (ownCloth ? VisClothBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint + t * g_visConePerT, dir) :
			                                VisCutBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint, dir)))
				blocks = true;
			else {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
				budget -= 1u;
			}
		}
#endif
		if (!blocks) {
#if !defined(RT_ALPHA)
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (53z note) a cut-out instance: not tested without RT_ALPHA
#endif
			continue;
		}
		if (key == receiver) {
			DBG_CAND(q, kVerdictNoted, kRuleFacing);
			o_selfT = o_selfT < 0.0 ? t : min(o_selfT, t);
			continue;
		}
		DBG_CAND(q, kVerdictCommitted, kRuleNone);
		q.CommitNonOpaqueTriangleHit();
		q.Abort();
#	elif RL_PART == RL_P_EPILOGUE
	// (53t item 1) Every counting inner side (item 2 off: an entry before the TMin may be a part in close contact): the 53r facing rule.
	if (backMin < 1e30)
		o_selfT = o_selfT < 0.0 ? backMin : min(o_selfT, backMin);
	RL_COVER_COMMIT(q, 7u);
	tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_HAIR_CHAR_BLOCKED  // HairCharBlocked (TraceHairCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(8u, 0u);
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(8u, 1u);
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
#if RO_RAY_SEGMENT
		// (U2-3) The receiving card itself, counted before any filter drops a candidate (the carrier's, the identity's).
		if (q.CandidateInstanceIndex() == recvInst && q.CandidateGeometryIndex() == recvGeom && q.CandidatePrimitiveIndex() == recvPrim)
			RO_SEG_SELF_HIT(dir);
#endif
		if (VisCarrierSkip(key, owner, q.CandidateTriangleRayT(), ownerTMax))
			continue;
		if (q.CandidateInstanceIndex() == recvInst && q.CandidateGeometryIndex() == recvGeom && q.CandidatePrimitiveIndex() == recvPrim)
			continue;  // the card the ray leaves
		const uint id = q.CandidateInstanceID();
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
		if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT()))  // (54e) a hair layer already counted
			continue;
#endif
		bool blocks = id == 0u;
		[branch] if (!blocks && budget == 0u)
		{
			blocks = VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir);  // (53az) past the budget: solid only with the switch off
		}
		else if (!blocks)
		{
			const uint prim = q.CandidatePrimitiveIndex();
			const float2 bary = q.CandidateTriangleBarycentrics();
			[branch] if (key == recvKey && VisIsHair(id))
			{
				blocks = VisOwnCutBlocks(id, prim, bary, footprint, dir, a_stoch);
			}
			else
			{
				blocks = VisCutBlocks(id, prim, bary, footprint, dir);  // (53al2) other actors' hair under Hair Shadow Density; else AlphaBlocks
			}
			if (!blocks)
				budget -= 1u;
		}
		if (blocks) {
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
		}
#	elif RL_PART == RL_P_EPILOGUE
	g_hairBudgetRays += g_visRayBudget ? 1u : 0u;  // (53az)
	g_visRayBudget = false;
	o_tHit = q.CommittedRayT();
	RL_COVER_COMMIT(q, 8u);
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_EXT_CHAR_BLOCKED  // ExtCharBlocked (TraceHairCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(9u, 0u);
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(9u, 1u);
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		const uint id = q.CandidateInstanceID();
		const bool own = SameCharacter(key, recvKey);
#if RO_SURFACE_HIT
		// (U2-3) The skin receiver's own triangle (the entry's record), counted before the body's filter drops it.
		if (g_surfHit.valid && q.CandidateInstanceIndex() == g_surfHit.inst && q.CandidateGeometryIndex() == g_surfHit.geom && q.CandidatePrimitiveIndex() == g_surfHit.prim)
			RO_SEG_SELF_HIT(dir);
#endif
		if (own && !VisIsHair(id))
			continue;  // the body itself (and its other cut-outs): crossed
		if (VisCarrierSkip(key, owner, q.CandidateTriangleRayT(), ownerTMax))
			continue;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
		if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT()))  // (54e) a hair layer already counted
			continue;
#endif
		bool blocks = id == 0u;
		[branch] if (!blocks && budget == 0u)
		{
			blocks = VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir);  // (53az) past the budget: solid only with the switch off
		}
		else if (!blocks)
		{
			const uint prim = q.CandidatePrimitiveIndex();
			const float2 bary = q.CandidateTriangleBarycentrics();
			blocks = own ? VisOwnCutBlocks(id, prim, bary, footprint, dir, a_stoch) : VisCutBlocks(id, prim, bary, footprint, dir);  // (53ap) other actors' hair under Hair Shadow Density
			if (!blocks)
				budget -= 1u;
		}
		if (blocks) {
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
		}
#	elif RL_PART == RL_P_EPILOGUE
	g_hairBudgetRays += g_visRayBudget ? 1u : 0u;  // (53az)
	g_visRayBudget = false;
	o_tHit = q.CommittedRayT();
	RL_COVER_COMMIT(q, 9u);
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_AO_CHARACTER_VISIBILITY_SELF  // CharacterVisibilitySelf (TraceAOCS.hlsl)
#	if RL_PART == RL_P_PROLOGUE
	tHit = tMax;
	o_own = false;
	if (!(tStart < tMax))
		return 1.0;
#	elif RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(10u, 0u);
	const float charTMin = RayOriginOldCharTMin(C.Extra.x);  // (A2) RayOriginTable.hlsli: AO's character TMin (its C.Extra.x)
	bool enteredSelf = false;  // an outer-side hit on the own character before the TMin
	float innerT = tMax + 1.0; // the nearest own inner-side hit in [tStart, tMax]
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget;
	bool exceeded = false;
	bool exceededOwn = false;  // (53c)
#endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(10u, 1u);
		// (R1) The receiving triangle by its id; every other hit blocks, entry or exit.
#if RO_RAY_SEGMENT
		// (U2-3) The receiving triangle itself, counted before any filter drops a candidate.
		if (q.CandidateInstanceIndex() == g_roRecvId.x && q.CandidateGeometryIndex() == g_roRecvId.y && q.CandidatePrimitiveIndex() == g_roRecvId.z)
			RO_SEG_SELF_HIT(dir);
#endif
		[branch] if (g_aoRules)
		{
			if (q.CandidateInstanceIndex() == g_roRecvId.x && q.CandidateGeometryIndex() == g_roRecvId.y && q.CandidatePrimitiveIndex() == g_roRecvId.z)
				continue;
		}
		const float t = q.CandidateTriangleRayT();
		const uint id = q.CandidateInstanceID();
		if (id == 0u) {
			const bool own = ((q.CandidateInstanceContributionToHitGroupIndex() ^ self.owner) & kAoKeys) == 0u;
			const bool front = q.CandidateTriangleFrontFace();
			if (own && front == self.outerFront && t < charTMin)
				enteredSelf = true;
			if (t < tStart)
				continue;
			if (own && front != self.outerFront && !g_aoRules) {
				innerT = min(innerT, t);
				continue;
			}
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
			continue;
		}
		if (t < tStart)
			continue;  // the 47g ray started at tStart: not a candidate there, no budget used
		if (AO_OWN_CARD(q, t))
			continue;
#if defined(AO_OWN_SHEER)
		[branch] if (AO_OWN_SHEER(q, id))
		{
			g_aoSheerT *= AoSheerTransmit(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint);  // (fix54m) the own sheer garment: expected transmittance
			continue;
		}
#endif
#if defined(RT_ALPHA)
		if (budget == 0u) {
			if (flags & (kFlagAlphaHalf | kFlagAlphaOpen)) {
				exceeded = true;
				exceededOwn = ((q.CandidateInstanceContributionToHitGroupIndex() ^ self.owner) & kAoKeys) == 0u;
			} else {
				q.CommitNonOpaqueTriangleHit();
			}
			q.Abort();
		} else if (RL_AlphaBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint)) {
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
		} else {
			budget -= 1u;
		}
#endif
#	elif RL_PART == RL_P_EPILOGUE
	RL_COVER_COMMIT(q, 10u);
	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
		tHit = q.CommittedRayT();
		o_own = ((q.CommittedInstanceContributionToHitGroupIndex() ^ self.owner) & kAoKeys) == 0u;
		return 0.0;
	}
	if (enteredSelf && innerT <= tMax) {
		tHit = innerT;
		o_own = true;
		return 0.0;
	}
#if defined(RT_ALPHA)
	o_own = exceeded && exceededOwn;
	return exceeded ? ((flags & kFlagAlphaOpen) ? 1.0 : 0.5) : 1.0;
#else
	return 1.0;
#endif
#	endif
#elif RL_FILTER == RL_F_AO_CHARACTER_CLOSEST_SELF  // CharacterClosestSelf (TraceAOCS.hlsl)
#	if RL_PART == RL_P_PROLOGUE
	o_hit = false;
	o_tHit = tMax;
	o_own = false;
	if (!(tStart < tMax))
		return true;
#	elif RL_PART == RL_P_PRE_QUERY
	bool complete = true;
#	elif RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(11u, 0u);
	const float charTMin = RayOriginOldCharTMin(C.Extra.x);  // (A2) RayOriginTable.hlsli: AO's character TMin (its C.Extra.x)
	bool enteredSelf = false;
	float innerT = tMax + 1.0;
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget * 2u;
#endif
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(11u, 1u);
		// (R1) The receiving triangle by its id; every other hit blocks, entry or exit.
#if RO_RAY_SEGMENT
		// (U2-3) The receiving triangle itself, counted before any filter drops a candidate.
		if (q.CandidateInstanceIndex() == g_roRecvId.x && q.CandidateGeometryIndex() == g_roRecvId.y && q.CandidatePrimitiveIndex() == g_roRecvId.z)
			RO_SEG_SELF_HIT(dir);
#endif
		[branch] if (g_aoRules)
		{
			if (q.CandidateInstanceIndex() == g_roRecvId.x && q.CandidateGeometryIndex() == g_roRecvId.y && q.CandidatePrimitiveIndex() == g_roRecvId.z)
				continue;
		}
		const float t = q.CandidateTriangleRayT();
		const uint id = q.CandidateInstanceID();
		if (id == 0u) {
			const bool own = ((q.CandidateInstanceContributionToHitGroupIndex() ^ self.owner) & kAoKeys) == 0u;
			const bool front = q.CandidateTriangleFrontFace();
			if (own && front == self.outerFront && t < charTMin)
				enteredSelf = true;
			if (t < tStart)
				continue;
			if (own && front != self.outerFront && !g_aoRules)
				innerT = min(innerT, t);
			else
				q.CommitNonOpaqueTriangleHit();  // the search goes on with a shorter ray (closest hit)
			continue;
		}
		if (t < tStart)
			continue;
		if (AO_OWN_CARD(q, t))
			continue;
#if defined(AO_OWN_SHEER)
		[branch] if (AO_OWN_SHEER(q, id))
		{
			g_aoSheerT *= AoSheerTransmit(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint);  // (fix54m) the own sheer garment: expected transmittance
			continue;
		}
#endif
#if defined(RT_ALPHA)
		if (budget == 0u) {
			complete = false;
			q.Abort();
		} else if (RL_AlphaBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), footprint)) {
			q.CommitNonOpaqueTriangleHit();
		} else {
			budget -= 1u;
		}
#endif
#	elif RL_PART == RL_P_EPILOGUE
	RL_COVER_COMMIT(q, 11u);
	if (!complete)
		return false;
	float best = tMax + 1.0;
	bool bestOwn = false;
	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
		best = q.CommittedRayT();
		bestOwn = ((q.CommittedInstanceContributionToHitGroupIndex() ^ self.owner) & kAoKeys) == 0u;
	}
	if (enteredSelf) {
		bestOwn = innerT < best ? true : bestOwn;
		best = min(best, innerT);
	}
	if (best <= tMax) {
		o_hit = true;
		o_tHit = best;
		o_own = bestOwn;
	}
	return true;
#	endif
#elif RL_FILTER == RL_F_VIS_CARD_AT_PIXEL  // VisCardAtPixel (Visibility.hlsli)
#	if RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(13u, 0u);
	bool card = false;
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(13u, 1u);
		const uint id = q.CandidateInstanceID();
		if (id == 0u)
			continue;
		float alpha;
		uint aflags;
		bool drawn = true;
		[branch] if (RL_AlphaCoverage(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), a_footprint, false, alpha, aflags))
		{
			const float raster = float((aflags >> 8u) & 0xFFu) * (1.0 / 255.0);
			drawn = (aflags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
		}
		if (drawn) {
			card = true;
			q.Abort();
		}
#	elif RL_PART == RL_P_EPILOGUE
	return card;
#	endif
#elif RL_FILTER == RL_F_HAIR_PROBE  // HairProbe (TraceHairCS.hlsl)
#	if RL_PART == RL_P_PROLOGUE
	o_t = 0.0;
	o_key = 0u;
	o_inst = 0u;
	o_geom = 0u;
	o_prim = 0u;
#if RO_SURFACE_HIT
	o_bary = 0.0;  // (U2-1) the ray segment's geometric normal (SurfaceNormalsAt)
#endif
#	elif RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(15u, 0u);
	uint budget = kHairProbeBudget;
	bool exhausted = false;
	const float perT = 2.0 * C.RenderSize.w;  // a pixel's size per unit of distance (the traces' footprint)
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(15u, 1u);
		const uint id = q.CandidateInstanceID();
		bool drawn = true;
		[branch] if (id != 0u)
		{
			float alpha;
			uint aflags;
			[branch] if (RL_AlphaCoverage(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), q.CandidateTriangleRayT() * perT, false, alpha, aflags))
			{
				const float raster = float((aflags >> 8u) & 0xFFu) * (1.0 / 255.0);
				drawn = (aflags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
			}
		}
		if (drawn) {
			q.CommitNonOpaqueTriangleHit();  // closest hit: the traversal goes on in front of it only
		} else {
			budget -= 1u;
			if (budget == 0u) {
				exhausted = true;
				q.Abort();
			}
		}
#	elif RL_PART == RL_P_EPILOGUE
	bool hair = false;
	[branch] if (!exhausted && q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
	{
		const uint id = q.CommittedInstanceID();
		hair = id != 0u && VisIsHair(id);
		o_t = q.CommittedRayT();
		o_key = q.CommittedInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		o_inst = q.CommittedInstanceIndex();
		o_geom = q.CommittedGeometryIndex();
		o_prim = q.CommittedPrimitiveIndex();
#if RO_SURFACE_HIT
		o_bary = q.CommittedTriangleBarycentrics();
#endif
	}
	return hair;
#	endif
#elif RL_FILTER == RL_F_SURFACE_KEY  // SurfaceKey (TraceHairCS.hlsl)
#	if RL_PART == RL_P_PROLOGUE
	o_key = 0u;
#	elif RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(16u, 0u);
	const float perT = 2.0 * C.RenderSize.w;
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(16u, 1u);
		const uint id = q.CandidateInstanceID();
		bool drawn = true;
		[branch] if (id != 0u)
		{
			float alpha;
			uint aflags;
			[branch] if (RL_AlphaCoverage(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), q.CandidateTriangleRayT() * perT, false, alpha, aflags))  // (53ap) the raster test keeps the floor, as HairProbe
			{
				const float raster = float((aflags >> 8u) & 0xFFu) * (1.0 / 255.0);
				drawn = (aflags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
			}
		}
		if (drawn)
			q.CommitNonOpaqueTriangleHit();
#	elif RL_PART == RL_P_EPILOGUE
	const bool hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	if (hit)
		o_key = q.CommittedInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
	return hit;
#	endif
#elif RL_FILTER == RL_F_BODY_PROBE  // BodyProbe (Visibility.hlsli)
#	if RL_PART == RL_P_PROLOGUE
	// (53ay) kVisAyProbeWindow: only the window the hit must lie in (a nearer part cannot be the closest hit and fail the test below).
	const bool window = (g_visAy & kVisAyProbeWindow) != 0u && a_tol > 0.0;
#	elif RL_PART == RL_P_PRE_QUERY
	uint alphaKey = 0u;
#	elif RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(12u, 0u);
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(12u, 1u);
		if (q.CandidateInstanceID() == 0u) {
			DBG_CAND(q, kVerdictAccepted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
		} else if (a_alphaKey && alphaKey == 0u && (a_tol <= 0.0 || abs(q.CandidateTriangleRayT() - kBodyProbe) <= a_tol)) {
			DBG_CAND(q, kVerdictNoted, kRuleNone);
			alphaKey = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		} else {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);
		}
#	elif RL_PART == RL_P_EPILOGUE
	const bool opaque = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT && (a_tol <= 0.0 || abs(q.CommittedRayT() - kBodyProbe) <= a_tol);
	if (!opaque) {
		if (alphaKey == 0u)
			return false;
		io_r.code = alphaKey;
		io_r.smooth = 0u;
		io_r.behind = 0.0;
		return true;
	}
	io_r.code = (q.CommittedInstanceContributionToHitGroupIndex() & 0xFFFFFFu) | kBodyFrontKnown | (q.CommittedTriangleFrontFace() ? kBodyOuterFront : 0u);
	io_r.behind = q.CommittedRayT() - kBodyProbe;  // (53af)
	io_r.inst = q.CommittedInstanceIndex();
	io_r.geom = q.CommittedGeometryIndex();
	io_r.prim = q.CommittedPrimitiveIndex();
	io_r.smooth = 0u;
	[branch] if (a_smooth)
	{
		io_r.smooth = SmoothStartAt(io_r.inst, io_r.geom, io_r.prim, q.CommittedTriangleBarycentrics(), origin + dir * q.CommittedRayT(), dir, io_r.origin, io_r.ns) ? 1u : 0u;
		// (53ay) kVisAySelfId: no smooth record -- a flat start on the probe hit (the depth normal, turned to the side the probe met).
		[branch] if (io_r.smooth == 0u && (g_visAy & kVisAySelfId) != 0u)
		{
			const float3 nf = dot(g_visFlatN, dir) > 0.0 ? -g_visFlatN : g_visFlatN;
			io_r.ns = nf;
			io_r.origin = RayOriginProbeHit(origin + dir * q.CommittedRayT(), nf, kBodySmoothEps);  // (A2) RayOriginTable.hlsli
			io_r.smooth = 2u;
		}
	}
	return true;
#	endif
#elif RL_FILTER == RL_F_RECEIVER  // (R1) ReceiverProbe (Visibility.hlsli)
#	if RL_PART == RL_P_AFTER_TRACE
	float best = 1e30;
	uint bestId = 0u, bestContribution = 0u;
	bool bestFront = false;
	float bestT = 0.0;
	float2 bestBary = 0.0;
#	elif RL_PART == RL_P_BODY
		const float t = q.CandidateTriangleRayT();
		const uint id = q.CandidateInstanceID();
#if defined(RT_ALPHA)
		// (R3) A moded hair layer: the receiver is the front-most layer the camera ray meets that passes its record's threshold at mip 0 (the reference's
		// primary hit, tools\screfrender Primary). The depth buffer's mip-filtered test lies up to ~5 u behind the strands in front of it; with A12
		// gone those strands would shade the pixel's own visible layer (spec-r3-r5 section 9, phase 2).
		const bool layerHair = g_visLayersOn && id != 0u && (AlphaInfos[id - 1u].Flags & kAlphaFlagHair) != 0u && (AlphaInfos[id - 1u].Flags & kAlphaModeMask) != 0u;
		// (R3) The dropped draw copy is the same triangles at the same distance as its kept copy, which composes both (spec-r3-r5 section 2.2; the
		// reference maps the copy onto the kept shape, tools\screfrender HairCanon (a)). Were it the receiver (a tie in traversal order), the own-triangle
		// and mate exclusions would name the copy's instance, and the kept copy's own card would shade the pixel (Solitude: shadow rays blocked at t 0).
		if (layerHair && (AlphaInfos[id - 1u].Flags & kAlphaFlagDrop) != 0u) {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);
			continue;
		}
		const float score = layerHair ? t - 1.0e4 : abs(t - kBodyProbe);
#else
		const float score = abs(t - kBodyProbe);
#endif
		if (score >= best)
			continue;
#if defined(RECV_CUT_SOLID)  // the sun without RT_ALPHA: the scene takes cut-outs as solid, so does the receiver
		bool drawn = true;
#else
		bool drawn = id == 0u;
#endif
#if defined(RT_ALPHA)
		[branch] if (id != 0u)
		{
			float alpha;
			uint aflags;
			drawn = true;
			[branch] if (RL_AlphaCoverage(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), layerHair ? 0.0 : a_footprint, false, alpha, aflags))
			{
				const float raster = float((aflags >> 8u) & 0xFFu) * (1.0 / 255.0);
				drawn = (aflags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
			}
		}
#endif
		if (!drawn) {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);
			continue;
		}
		DBG_CAND(q, kVerdictAccepted, kRuleNone);
		best = score;
		bestT = t;
		bestId = id;
		bestContribution = q.CandidateInstanceContributionToHitGroupIndex();
		bestFront = q.CandidateTriangleFrontFace();
		bestBary = q.CandidateTriangleBarycentrics();
		io_r.inst = q.CandidateInstanceIndex();
		io_r.geom = q.CandidateGeometryIndex();
		io_r.prim = q.CandidatePrimitiveIndex();
#	elif RL_PART == RL_P_EPILOGUE
	if (best >= 1e30)
		return false;
	const float3 hitP = origin + dir * bestT;
	io_r.behind = bestT - kBodyProbe;
	io_r.code = bestContribution & 0xFFFFFFu;
	const float3 flatN = dot(g_visFlatN, dir) > 0.0 ? -g_visFlatN : g_visFlatN;
	[branch] if (bestId != 0u)
	{
		io_r.smooth = VisIsHair(bestId) ? kRecvHair : kRecvCard;
#if defined(RT_ALPHA)
		// (R3) The card receiver's texcoord: its front / back mate is told apart by it (Visibility.hlsli VisLayerCounts).
		if (!VisTexcoordAt(bestId, io_r.prim, bestBary, g_visRecvUv, g_visRecvTexel))
			g_visRecvUv = float2(-1.0e6, -1.0e6);
#endif
		io_r.origin = hitP;  // (A2) a recorded hit (the receiver found), not a ray start: the start is made from it by RayOriginCard / ReceiverStart
		io_r.ns = flatN;
		return true;
	}
	io_r.code |= kBodyFrontKnown | (bestFront ? kBodyOuterFront : 0u);
	float3 lifted, ns;
	[branch] if (SmoothStartAt(io_r.inst, io_r.geom, io_r.prim, bestBary, hitP, dir, lifted, ns))
	{
		const float3 lift = lifted - ns * kBodySmoothEps - hitP;
		const float liftLen = length(lift);
		io_r.origin = RayOriginProbeHit(hitP + lift * (liftLen > kTerminatorMaxLift ? kTerminatorMaxLift / liftLen : 1.0), ns, a_err);  // (A2) RayOriginTable.hlsli
		io_r.ns = ns;
		io_r.smooth = 1u;
	}
	else
	{
		io_r.origin = RayOriginProbeHit(hitP, flatN, a_err);  // (A2) RayOrigin.hlsli
		io_r.ns = flatN;
		io_r.smooth = 2u;
	}
	return true;
#	endif
#elif RL_FILTER == RL_F_CHARACTER_TABLE  // (R1 / R2) CharacterTable (Visibility.hlsli)
#	if RL_PART == RL_P_PROLOGUE
#if RO_SURFACE_HIT
	// (U3-1, refout contract "character RT shadow" U3) The candidates are decided by geometry alone (the receiving triangle by its identity) and the
	// material's transmission. Gone from every arm here: the 53ai near release (its bit is never sent while New Rules: Ray Start runs, and this
	// query runs only then). The Skin Facing rule (SkinMap*) runs only in the switch-off arm of New Rules: Character Table (contract E2: g_roSegArm
	// false; its readers are kept there until the old path's cleanup unit); in the segment's arm it has no reader.
#	if defined(VIS_SKIN_MAP)
	const bool skinMapArm = !g_roSegArm;
	if (skinMapArm)
		SkinMapRayBegin();  // (V1 F1) no own entry met, no own exit held on this ray
#	endif
	const uint ownKey = RecvIsCharacter(r) ? (r.code & 0xFFFFFFu) : 0u;
	const bool closest = (a_rules & kVisClosest) != 0u;
	// (F6) The receiver's own skin near-field rules (Visibility.hlsli SelfSkinReach / SelfSkinRelease): whether they apply, and F6-2's reach.
	bool selfSkin = false;
	const float selfReach = ownKey != 0u ? SelfSkinReach(r, selfSkin) : 0.0;
#else
#if defined(VIS_SKIN_MAP)
	SkinMapRayBegin();  // (V1 F1) no own entry met, no own exit held on this ray
#endif
	const uint ownKey = RecvIsCharacter(r) ? (r.code & 0xFFFFFFu) : 0u;
	const bool closest = (a_rules & kVisClosest) != 0u;
#if defined(VIS_SKIN_MAP)
	const bool nearRelease = (a_rules & kVisNearRelease) != 0u && r.smooth == 1u && !SkinMapActive();  // (54p item 5) replaced by SkinMapReleases there
#else
	const bool nearRelease = (a_rules & kVisNearRelease) != 0u && r.smooth == 1u;
#endif
#endif
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget;
	g_visLayers = 0u;  // (R3 / R4)
#if defined(RT_POLICY_HAIR_TWIN)
	VisSheet sheet = VisSheetNew();
#endif
#endif
#	elif RL_PART == RL_P_BODY
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		const float t = q.CandidateTriangleRayT();
		const bool own = ownKey != 0u && SameCharacter(key, ownKey);
#if RO_RAY_SEGMENT
		// (U2-3) The receiving triangle itself, counted before any filter drops a candidate (the own / other cells of a_which, the identity's).
		if (own && q.CandidatePrimitiveIndex() == r.prim && q.CandidateGeometryIndex() == r.geom && q.CandidateInstanceIndex() == r.inst)
			RO_SEG_SELF_HIT(dir);
#endif
		if (a_which != 0u && own != (a_which == 1u)) {
			DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
			continue;
		}
		// Self: the receiving triangle by its id.
		if (own && q.CandidatePrimitiveIndex() == r.prim && q.CandidateGeometryIndex() == r.geom && q.CandidateInstanceIndex() == r.inst) {
			DBG_CAND(q, kVerdictRejected, kRulePrimitive);
			continue;
		}
		// Carried light: the hand and the held item by identity (R2); without R2 the old clearance.
		if (VisCarrierSkip(key, owner, t, ownerTMax)) {
			DBG_CAND(q, kVerdictRejected, kRuleCarrier);
			continue;
		}
		const uint id = q.CandidateInstanceID();
		bool blocks = id == 0u;
#if RO_SURFACE_HIT
		// (F6-1 / F6-2) The receiver's own opaque skin: met from its back face (the start lies inside), or nearer than k x s. Segment's arm only.
		[branch] if (selfSkin && own && blocks)
		{
			const uint selfRule = SelfSkinRelease(r, selfReach, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleFrontFace(), t);
			if (selfRule != kSelfKeep) {
				DBG_CAND(q, kVerdictRejected, selfRule == kSelfInside ? kRuleInside : kRuleNear);
				continue;
			}
		}
#endif
#if defined(VIS_SKIN_MAP)
		// (54p item 5) Skin Facing From the Normal Map: the receiver's own skin shape within the disagreement's release distance (Visibility.hlsli);
		// (V1 F1) its exits beyond it held for the epilogue, (V1 F2) its near entries faded.
#	if RO_SURFACE_HIT
		[branch] if (blocks && own && skinMapArm)  // (U3-1) the switch-off arm only (contract E2)
#	else
		[branch] if (blocks && own)
#	endif
		{
			const uint skin = SkinMapReleases(r, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(),
				q.CandidateTriangleFrontFace(), t, dir, q.CandidateInstanceContributionToHitGroupIndex());
			if (skin != kSkinMapKeep) {
				DBG_CAND(q, kVerdictRejected, skin == kSkinMapFade ? VIS_RULE_SKIN_FADE : VIS_RULE_SKIN_MAP);
				continue;
			}
		}
#endif
#if !RO_SURFACE_HIT  // (U3-1) the near release: gone from the variants with the receiving surface's entry (dead in both of their arms)
		[branch] if (blocks && own && nearRelease && t < kRoNearReleaseT)
		{
			// SC51 (53ai): the receiver's own sheet within the facet scale; settled by the reference (spec-r1-r2 section 7.5).
			float3 nh;
			const bool side = (r.code & kBodyFrontKnown) != 0u && q.CandidateTriangleFrontFace() != ((r.code & kBodyOuterFront) != 0u);
			if (side || (VisSmoothNormalAt(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), nh) &&
							dot(nh, r.ns) > kVisNearReleaseCos)) {
				DBG_CAND(q, kVerdictRejected, VIS_RULE_NEAR);
				continue;
			}
		}
#endif
		[branch] if (id != 0u)
		{
#if defined(RT_ALPHA)
			const uint aflags = AlphaInfos[id - 1u].Flags;
			[branch] if (g_visLayersOn && (aflags & kAlphaModeMask) != 0u)
			{
				// (R3 / R4, spec-r3-r5 sections 1.4 / 2.2) A moded record: its counted layers multiply the ray's light (any order: a product), no
				// candidate budget, no A12 near range (the sheet state and the receiver's mate replace it). The ray ends at an opaque hit, below
				// kVisTransOpaque, or keeps its light after kVisLayerMax counted layers (g_visRayBudget counts that ray).
				const uint prim = q.CandidatePrimitiveIndex();
				const float2 bary = q.CandidateTriangleBarycentrics();
				const bool mate = own && r.smooth == kRecvHair && q.CandidateInstanceIndex() == r.inst;
				if (!VisLayerCounts(aflags, id, prim, bary, q.CandidateTriangleFrontFace(), mate, t)) {
					DBG_CAND(q, kVerdictRejected, kRuleAlpha);
					continue;
				}
				if (g_visLayers >= kVisLayerMax) {
					g_visRayBudget = true;
					DBG_CAND(q, kVerdictRejected, kRuleAlpha);
					continue;
				}
				g_visLayers += 1u;
				const bool hairLayer = (aflags & kAlphaFlagHair) != 0u;
				// Footprint (section 1.3): hair, the light's cone only (2 R t / L; sun 2 t tan); cloth, the receiver's pixel plus that cone.
				const float cone = 2.0 * t * (a_perT + g_visConePerT);
				const float fp = hairLayer ? cone : (g_visPixelFootprint > 0.0 ? g_visPixelFootprint : a_footprint) + cone;
				const float strength = saturate(hairLayer ? (g_visHairDensity >= 0.0 ? g_visHairDensity : 1.0) : g_visClothStrength);
				g_visTrans *= 1.0 - strength * (1.0 - VisLayerT(id, prim, bary, fp, dir));
				blocks = g_visTrans < kVisTransOpaque;
				if (!blocks) {
					DBG_CAND(q, kVerdictRejected, kRuleAlpha);
					continue;
				}
			}
			else
			{
			// Hair on its own hair: the old near range stays until R3 tells the coincident twin and the strand layers apart (spec-r1-r2 A12).
			if (own && r.smooth == kRecvHair && t < kMismatchTMin && VisIsHair(id)) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
				continue;
			}
#if defined(RT_POLICY_HAIR_TWIN)
			if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), t)) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
				continue;
			}
#endif
			const uint prim = q.CandidatePrimitiveIndex();
			const float2 bary = q.CandidateTriangleBarycentrics();
			[branch] if (budget == 0u)
			{
				blocks = VisBudgetBlocks(id, prim, bary, dir);
			}
			else if (own && g_visClothCov && !VisIsHair(id))
			{
				blocks = VisClothBlocks(id, prim, bary, (g_visPixelFootprint > 0.0 ? g_visPixelFootprint : a_footprint) + t * (a_perT + g_visConePerT), dir);
			}
			else if (own)
			{
				blocks = VisOwnCutBlocks(id, prim, bary, a_footprint + t * a_perT, dir, (a_rules & kVisHairStoch) != 0u);
			}
			else
			{
				blocks = VisCutBlocks(id, prim, bary, a_footprint + t * a_perT, dir);
			}
			if (!blocks) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
				budget -= budget != 0u ? 1u : 0u;
			}
			}
#else
			blocks = (a_rules & kTableCutSolid) != 0u;
#endif
		}
		if (blocks) {
			DBG_CAND(q, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
			if (!closest)
				q.Abort();
		}
#	elif RL_PART == RL_P_EPILOGUE
#if defined(VIS_SKIN_MAP)
	// (V1 F1) A held own exit blocks when an own entry lies nearer than it (Visibility.hlsli SkinMapHeldExitBlocks); a nearer committed hit stands.
	float skinExitT;
	uint4 skinExitId;
#	if RO_SURFACE_HIT
	[branch] if (skinMapArm && SkinMapHeldExitBlocks(q.CommittedStatus() == COMMITTED_TRIANGLE_HIT, q.CommittedRayT(), skinExitT, skinExitId))  // (U3-1) contract E2 only
#	else
	[branch] if (SkinMapHeldExitBlocks(q.CommittedStatus() == COMMITTED_TRIANGLE_HIT, q.CommittedRayT(), skinExitT, skinExitId))
#	endif
	{
#	if defined(SUN_DEBUG) || defined(PL_DEBUG)
		DbgCand(skinExitId.x, skinExitId.y, skinExitId.z, skinExitId.w, 0u, skinExitT, (r.code & kBodyOuterFront) == 0u, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
#	endif
		o_tHit = skinExitT;
		return true;
	}
#endif
	o_tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_FLAT_RECEIVER  // (R1) ReceiverProbe (TraceAOCS.hlsl); (A2) ReflectReceiverProbe (TraceReflectCS.hlsl): the probe without surface records
#	if RL_PART == RL_P_PROLOGUE
	o_owner = 0u;
	o_front = true;
	o_hit = 0.0;
#	elif RL_PART == RL_P_AFTER_TRACE
	float best = 1e30;
	float bestT = 0.0;
#	elif RL_PART == RL_P_BODY
		const float t = q.CandidateTriangleRayT();
		if (abs(t - kRoProbeReach) >= best)
			continue;
		const uint id = q.CandidateInstanceID();
		bool drawn = id == 0u;
#if defined(RT_ALPHA)
		[branch] if (id != 0u)
		{
			drawn = RL_AlphaBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), a_footprint);
		}
#endif
		if (!drawn)
			continue;
		best = abs(t - kRoProbeReach);
		bestT = t;
		o_owner = q.CandidateInstanceContributionToHitGroupIndex();
		o_front = q.CandidateTriangleFrontFace();
		g_roRecvId = uint3(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex());
		g_roRecvCard = id != 0u;
#	elif RL_PART == RL_P_EPILOGUE
	o_hit = origin + dir * bestT;
	return best < 1e30;
#	endif
#elif RL_FILTER == RL_F_AO_PROBE_CHARACTER  // ProbeCharacter (TraceAOCS.hlsl)
#	if RL_PART == RL_P_PROLOGUE
	o_owner = 0u;
	o_front = true;
#	elif RL_PART == RL_P_AFTER_TRACE
	RL_COVER_EVENT(14u, 0u);
#	elif RL_PART == RL_P_BODY
		RL_COVER_EVENT(14u, 1u);  // every candidate: the query forces non-opaque and holds characters only
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE && q.CandidateInstanceID() == 0u)
			q.CommitNonOpaqueTriangleHit();  // the nearest from the probe's start (the search goes on with a shorter ray)
#	elif RL_PART == RL_P_EPILOGUE
	if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
		return false;
	o_owner = q.CommittedInstanceContributionToHitGroupIndex();
	o_front = q.CommittedTriangleFrontFace();
	return true;
#	endif
#elif RL_FILTER == RL_F_SURFACE  // (U1-2 / U1-3) SurfaceHitProbe (Visibility.hlsli): the receiving surface's one probe
#	if RL_PART == RL_P_AFTER_TRACE
	float best = 1e30;      // the nearest accepted candidate's distance from the pixel
	float lo = 1e30, hi = -1e30;  // the accepted candidates' span along the probe
	float bestT = 0.0, bestDeform = 0.0, bestAccept = 0.0;
	float spreadErr = a_err;  // (54r F1) the widest error of an accepted candidate's own point (SurfaceAcceptance with the traced error)
	uint bestId = 0u, bestContribution = 0u;
	uint3 bestTri = uint3(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
	uint2 bestFrames = uint2(0u, 0u);
	bool bestFront = false, bestAssumed = false, bestSkin = false;
	float2 bestBary = 0.0;
#	elif RL_PART == RL_P_BODY
		const float t = q.CandidateTriangleRayT();
		const float d = t - a_window;  // from the pixel's own point along the probe (behind it: positive)
		const uint id = q.CandidateInstanceID();
		// Every candidate counts, cut-out or opaque, in every pass and variant: no alpha test, no layer rule (SurfaceHit.hlsli: one rule).
		const uint3 tri = uint3(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex());
		// The diagnostics' note: the nearest drawn character surface of the whole searched interval, accepted or not.
		const bool nearest = abs(d) < abs(io_s.nearAny);
		if (nearest) {
			io_s.nearAny = d;
			io_s.nearInst = tri.x;
			io_s.nearGeom = tri.y;
			io_s.nearKey = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;  // (F2-D) its character: a pixel without an answer's identity
		}
		// Its deformation version decides its tolerance: this frame's geometry none, an older one its bound, no bound no acceptance. (54r F1) And
		// its weight term at its own distance from the camera (SurfaceAcceptance, the one acceptance).
		precise float candDist = length(origin + dir * t);
		const CharVersion version = CharVersionAt(tri.x, tri.y);
		if (nearest)
			io_s.nearSkin = version.skin;  // (F2-D) its geometry's skin bit
		if (!version.current && !version.bounded) {
			io_s.versionRejects += abs(d) <= SurfaceAcceptance(a_tol, 0.0, version.weightErr, candDist) ? 1u : 0u;
			DBG_CAND(q, kVerdictRejected, kRuleNone);
			continue;
		}
		const float accept = SurfaceAcceptance(a_tol, version.bound, version.weightErr, candDist);
		if (abs(d) > accept) {
			DBG_CAND(q, kVerdictRejected, kRuleNone);
			continue;
		}
		DBG_CAND(q, kVerdictAccepted, kRuleNone);
		io_s.accepted += 1u;
		lo = min(lo, d);
		hi = max(hi, d);
		spreadErr = max(spreadErr, SurfaceAcceptance(a_err, version.bound, version.weightErr, candDist));
		// The nearest to the pixel; of equally near ones the smallest identity (the traversal's order must not decide).
		const bool smaller = tri.x != bestTri.x ? tri.x < bestTri.x : (tri.y != bestTri.y ? tri.y < bestTri.y : tri.z < bestTri.z);
		if (abs(d) > best || (abs(d) == best && !smaller))
			continue;
		best = abs(d);
		bestT = t;
		bestDeform = version.bound;
		bestAccept = accept;
		bestId = id;
		bestContribution = q.CandidateInstanceContributionToHitGroupIndex();
		bestTri = tri;
		bestFrames = uint2(version.poseFrame, version.morphFrame);
		bestFront = q.CandidateTriangleFrontFace();
		bestAssumed = version.assumed;
		bestSkin = version.skin;
		bestBary = q.CandidateTriangleBarycentrics();
#	elif RL_PART == RL_P_EPILOGUE
	if (best >= 1e30)
		return false;
	io_h.position = origin + dir * bestT;
	io_h.offset = bestT - a_window;
	io_h.inst = bestTri.x;
	io_h.geom = bestTri.y;
	io_h.prim = bestTri.z;
	io_h.bary = bestBary;
	io_h.surface = (bestContribution & 0xFFFFFFu) | (bestFront ? kSurfFront : 0u);
	io_h.material = bestId;
	io_h.poseFrame = bestFrames.x;
	io_h.morphFrame = bestFrames.y;
	io_h.deform = bestDeform;
	io_h.accept = bestAccept;
	io_h.flags |= (bestAssumed ? kSurfAssumed : 0u) | (bestSkin ? kSurfSkin : 0u);  // (F2-D) skin: the found triangle's geometry
	// (U1-3) One surface: every accepted candidate lies at one point within the traced error (a duplicate, a back-to-back copy: the same
	// physical point). Candidates farther apart are two surfaces that both fit the pixel: the receiver cannot be told. (54r F1) Each candidate's
	// point is known to its own error -- the traced error, its deformation bound and its weight term (the same SurfaceAcceptance, the traced
	// error in place of the pixel's tolerance: the pixel's own terms are common to every candidate) -- so two points closer than twice the
	// widest of them can be one point; no other tolerance is set for this.
	io_h.reason = (hi - lo) > 2.0 * spreadErr ? kSurfAmbiguous : kSurfValid;
	return true;
#	endif
#endif
