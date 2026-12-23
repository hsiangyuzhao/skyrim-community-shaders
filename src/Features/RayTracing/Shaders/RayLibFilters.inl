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
// each filter is its kernel's S1.2 code, with its quirks (spec section 9); the RT_ALPHA switches sit where they sat.
// No include guard: included many times, each time expanding only the part asked for.
#if RL_FILTER == RL_F_CHARACTER_CLOSEST_HIT  // CharacterClosestHit (TraceShadowsCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE_PLAIN
#	elif RL_PART == RL_P_EPILOGUE_PLAIN
	tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_HAIR_CHAR_BLOCKED  // HairCharBlocked (TraceHairCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE
	uint budget = kAlphaCandidateBudget;
#	elif RL_PART == RL_P_BODY
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		// (U2-3) The receiving card itself, counted before any filter drops a candidate (the carrier's, the identity's).
		if (q.CandidateInstanceIndex() == recvInst && q.CandidateGeometryIndex() == recvGeom && q.CandidatePrimitiveIndex() == recvPrim)
			RO_SEG_SELF_HIT(dir);
		if (VisCarrierSkip(key, owner, q.CandidateTriangleRayT(), ownerTMax))
			continue;
		if (q.CandidateInstanceIndex() == recvInst && q.CandidateGeometryIndex() == recvGeom && q.CandidatePrimitiveIndex() == recvPrim)
			continue;  // the card the ray leaves
		const uint id = q.CandidateInstanceID();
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
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_EXT_CHAR_BLOCKED  // ExtCharBlocked (TraceHairCS.hlsl)
#	if RL_PART == RL_P_AFTER_TRACE
	uint budget = kAlphaCandidateBudget;
#	elif RL_PART == RL_P_BODY
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		const uint id = q.CandidateInstanceID();
		const bool own = SameCharacter(key, recvKey);
		// (U2-3) The skin receiver's own triangle (the entry's record), counted before the body's filter drops it.
		if (g_surfHit.valid && q.CandidateInstanceIndex() == g_surfHit.inst && q.CandidateGeometryIndex() == g_surfHit.geom && q.CandidatePrimitiveIndex() == g_surfHit.prim)
			RO_SEG_SELF_HIT(dir);
		if (own && !VisIsHair(id))
			continue;  // the body itself (and its other cut-outs): crossed
		if (VisCarrierSkip(key, owner, q.CandidateTriangleRayT(), ownerTMax))
			continue;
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
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#	endif
#elif RL_FILTER == RL_F_AO_CHARACTER_VISIBILITY_SELF  // CharacterVisibilitySelf (TraceAOCS.hlsl)
#	if RL_PART == RL_P_PROLOGUE
	tHit = tMax;
	o_own = false;
	if (!(tStart < tMax))
		return 1.0;
#	elif RL_PART == RL_P_AFTER_TRACE
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget;
	bool exceeded = false;
	bool exceededOwn = false;  // (53c)
#endif
#	elif RL_PART == RL_P_BODY
		// (R1) The receiving triangle by its id; every other hit blocks, entry or exit.
		if (q.CandidateInstanceIndex() == g_roRecvId.x && q.CandidateGeometryIndex() == g_roRecvId.y && q.CandidatePrimitiveIndex() == g_roRecvId.z) {
			RO_SEG_SELF_HIT(dir);  // (U2-3) counted before the identity drops it
			continue;
		}
		const float t = q.CandidateTriangleRayT();
		const uint id = q.CandidateInstanceID();
		if (id == 0u) {
			if (t < tStart)
				continue;
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
			continue;
		}
		if (t < tStart)
			continue;  // the 47g ray started at tStart: not a candidate there, no budget used
		if (AO_OWN_CARD(q, t))
			continue;
#if defined(RT_ALPHA)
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
	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
		tHit = q.CommittedRayT();
		o_own = ((q.CommittedInstanceContributionToHitGroupIndex() ^ self.owner) & kAoKeys) == 0u;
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
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget * 2u;
#endif
#	elif RL_PART == RL_P_BODY
		// (R1) The receiving triangle by its id; every other hit blocks, entry or exit.
		if (q.CandidateInstanceIndex() == g_roRecvId.x && q.CandidateGeometryIndex() == g_roRecvId.y && q.CandidatePrimitiveIndex() == g_roRecvId.z) {
			RO_SEG_SELF_HIT(dir);  // (U2-3) counted before the identity drops it
			continue;
		}
		const float t = q.CandidateTriangleRayT();
		const uint id = q.CandidateInstanceID();
		if (id == 0u) {
			if (t < tStart)
				continue;
			q.CommitNonOpaqueTriangleHit();  // the search goes on with a shorter ray (closest hit)
			continue;
		}
		if (t < tStart)
			continue;
		if (AO_OWN_CARD(q, t))
			continue;
#if defined(RT_ALPHA)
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
	if (!complete)
		return false;
	float best = tMax + 1.0;
	bool bestOwn = false;
	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
		best = q.CommittedRayT();
		bestOwn = ((q.CommittedInstanceContributionToHitGroupIndex() ^ self.owner) & kAoKeys) == 0u;
	}
	if (best <= tMax) {
		o_hit = true;
		o_tHit = best;
		o_own = bestOwn;
	}
	return true;
#	endif
#elif RL_FILTER == RL_F_HAIR_PROBE  // HairProbe (TraceHairCS.hlsl)
#	if RL_PART == RL_P_PROLOGUE
	o_t = 0.0;
	o_key = 0u;
	o_inst = 0u;
	o_geom = 0u;
	o_prim = 0u;
	o_bary = 0.0;  // (U2-1) the ray segment's geometric normal (SurfaceNormalsAt)
#	elif RL_PART == RL_P_AFTER_TRACE
	uint budget = kHairProbeBudget;
	bool exhausted = false;
	const float perT = 2.0 * C.RenderSize.w;  // a pixel's size per unit of distance (the traces' footprint)
#	elif RL_PART == RL_P_BODY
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
		o_bary = q.CommittedTriangleBarycentrics();
	}
	return hair;
#	endif
#elif RL_FILTER == RL_F_CHARACTER_TABLE  // CharacterTable (Visibility.hlsli)
#	if RL_PART == RL_P_PROLOGUE
	// (U3-1, refout contract "character RT shadow" U3) The candidates are decided by geometry alone (the receiving triangle by its identity) and the
	// material's transmission.
	const uint ownKey = RecvIsCharacter(r) ? (r.code & 0xFFFFFFu) : 0u;
	const bool closest = (a_rules & kVisClosest) != 0u;
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget;
	g_visLayers = 0u;  // (R3 / R4)
#endif
#	elif RL_PART == RL_P_BODY
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		const float t = q.CandidateTriangleRayT();
		const bool own = ownKey != 0u && SameCharacter(key, ownKey);
		// (U2-3) The receiving triangle itself, counted before any filter drops a candidate (the own / other cells of a_which, the identity's).
		if (own && q.CandidatePrimitiveIndex() == r.prim && q.CandidateGeometryIndex() == r.geom && q.CandidateInstanceIndex() == r.inst)
			RO_SEG_SELF_HIT(dir);
		if (a_which != 0u && own != (a_which == 1u)) {
			DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
			continue;
		}
		// Self: the receiving triangle by its id.
		if (own && q.CandidatePrimitiveIndex() == r.prim && q.CandidateGeometryIndex() == r.geom && q.CandidateInstanceIndex() == r.inst) {
			DBG_CAND(q, kVerdictRejected, kRulePrimitive);
			continue;
		}
		// Carried light: the hand and the held item by identity (R2).
		if (VisCarrierSkip(key, owner, t, ownerTMax)) {
			DBG_CAND(q, kVerdictRejected, kRuleCarrier);
			continue;
		}
		const uint id = q.CandidateInstanceID();
		bool blocks = id == 0u;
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
	o_tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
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
		// The diagnostics' note: the nearest drawn character surface of the whole searched interval, accepted or not, on either side.
		if (abs(d) < abs(io_s.nearAny)) {
			io_s.nearAny = d;
			io_s.nearInst = tri.x;
			io_s.nearGeom = tri.y;
		}
		// Its deformation version decides its tolerance: this frame's geometry none, an older one its bound, no bound no acceptance. (54r F1) And
		// its weight term at its own distance from the camera (SurfaceAcceptance, the one acceptance).
		precise float candDist = length(origin + dir * t);
		const CharVersion version = CharVersionAt(tri.x, tri.y);
		// (F2-D, amendment 1) What may leave the pixel without an answer (SurfaceHitAt decides): on the view ray alone, the nearest surface in
		// front of the pixel, and the nearest one at it whose version has no bound. Of equally near ones the smallest (key, geometry).
		const bool unbounded = !version.current && !version.bounded;
		[branch] if (a_viewRay) {
			SurfaceMet met;
			met.d = d;
			met.geom = tri.y;
			met.key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
			met.skin = version.skin;
			if (d < 0.0 && SurfaceMetNearer(met, io_s.front))
				io_s.front = met;
			if (unbounded && abs(d) <= SurfaceAcceptance(a_tol, 0.0, version.weightErr, candDist) && SurfaceMetNearer(met, io_s.unbounded))
				io_s.unbounded = met;
		}
		if (unbounded) {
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
