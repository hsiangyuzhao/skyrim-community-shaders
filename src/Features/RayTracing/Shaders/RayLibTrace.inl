// (S1.3 C2, specs\spec-s13.md section 3) RayLib's traversal: one visibility ray function of one policy row (RayLib.hlsli), generated from
// this one text (spec decision 4: per-row functions from #define columns). The generated function carries the S1.2 function's name and
// signature (no wrapper layer: a wrapper calling a TraceVisibility_<row> entry changed dxc's phi and declaration order, measured on the
// RTAO kernel; this form keeps every kernel's DXIL identical). Include this file once per ray function, after defining:
//   RL_ROW              the row: its columns <row>_TEMPLATE / _NOALPHA / _LOOP / _EXHAUST / _BUDGET / _ALPHA / _EXHAUST_TEST
//   RL_SIGNATURE        the function's return type, name and parameters (the S1.2 declaration)
//   RL_ORIGIN, RL_DIR, RL_TMIN, RL_TMAX, RL_FLAGS, RL_MASK, RL_FOOTPRINT   the ray: expressions of the parameters
// and optionally the call site's parts (each defaults to nothing / the plain form; all are undefined again at the end of this file):
//   RL_PROLOGUE         statements before the RayDesc (gates, output defaults)
//   RL_PRE_QUERY        after the RayDesc, before the query (a gate on the ray)
//   RL_AFTER_TRACE      after TraceRayInline (both forms)
//   RL_LOCALS           after the budget's initialisation (loop form)
//   RL_ON_CANDIDATE     after the candidate-type check (may `continue`)
//   RL_ON_COMMIT / RL_ON_ACCEPT / RL_ON_REJECT   at the decision's commit / accept (closest form) / reject
//   RL_ALL_CANDIDATES   (filter form) the filter sees every candidate: no candidate-type check (the S1.2 RTAO ProbeCharacter)
//   RL_PLAIN_DRAIN      the plain form drains the query (`while (q.Proceed()) {}`, the S1.2 closest-hit form) instead of one Proceed
//   RL_EPILOGUE_LOOP / RL_EPILOGUE_PLAIN         after the traversal of each form, ending in a return (default RL_EPILOGUE: tHit = the
//                       committed t; return committed-triangle-hit)
// The loop runs when the row's _LOOP is 2, or 1 and the kernel variant tests cut-outs (RT_ALPHA); else one Proceed under _NOALPHA.

#if !defined(RL_PROLOGUE)
#	define RL_PROLOGUE
#endif
#if !defined(RL_PRE_QUERY)
#	define RL_PRE_QUERY
#endif
#if !defined(RL_AFTER_TRACE)
#	define RL_AFTER_TRACE
#endif
#if !defined(RL_LOCALS)
#	define RL_LOCALS
#endif
#if !defined(RL_ON_CANDIDATE)
#	define RL_ON_CANDIDATE
#endif
#if !defined(RL_ON_COMMIT)
#	define RL_ON_COMMIT
#endif
#if !defined(RL_ON_ACCEPT)
#	define RL_ON_ACCEPT
#endif
#if !defined(RL_ON_REJECT)
#	define RL_ON_REJECT
#endif
#if !defined(RL_EPILOGUE)
#	define RL_EPILOGUE           \
		tHit = q.CommittedRayT(); \
		return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#endif
#if !defined(RL_EPILOGUE_LOOP)
#	define RL_EPILOGUE_LOOP RL_EPILOGUE
#endif
#if !defined(RL_EPILOGUE_PLAIN)
#	define RL_EPILOGUE_PLAIN RL_EPILOGUE
#endif

#if RL_COL(_LOOP) == 2 || (RL_COL(_LOOP) == 1 && defined(RT_ALPHA))
#	define RL_LOOP_FORM 1
#else
#	define RL_LOOP_FORM 0
#endif

#if defined(RL_FILTER)
// (S1.3 C3) Filter form: the loop body, the locals and the epilogue are the named filter's (RayLibFilters.inl, its parts selected by
// RL_PART); the skeleton (query, candidate-type check, plain form) is this one.
RL_SIGNATURE
{
#	define RL_PART RL_P_PROLOGUE
#	include "RayLibFilters.inl"
#	undef RL_PART
	RayDesc ray;
	ray.Origin = RL_ORIGIN;
	ray.Direction = RL_DIR;
	ray.TMin = RL_TMIN;
	ray.TMax = RL_TMAX;
#	define RL_PART RL_P_PRE_QUERY
#	include "RayLibFilters.inl"
#	undef RL_PART
#	if RL_LOOP_FORM
	RayQuery<RL_COL(_TEMPLATE)> q;
	q.TraceRayInline(Scene, RL_FLAGS, RL_MASK, ray);
#		define RL_PART RL_P_AFTER_TRACE
#		include "RayLibFilters.inl"
#		undef RL_PART
	while (q.Proceed()) {
#		if !defined(RL_ALL_CANDIDATES)
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
#		endif
#		define RL_PART RL_P_BODY
#		include "RayLibFilters.inl"
#		undef RL_PART
	}
#		define RL_PART RL_P_EPILOGUE
#		include "RayLibFilters.inl"
#		undef RL_PART
#	else
	RayQuery<RL_COL(_NOALPHA)> q;
	q.TraceRayInline(Scene, RL_FLAGS, RL_MASK, ray);
#		define RL_PART RL_P_AFTER_TRACE_PLAIN
#		include "RayLibFilters.inl"
#		undef RL_PART
#		if defined(RL_PLAIN_DRAIN)
	while (q.Proceed()) {
	}
#		else
	q.Proceed();
#		endif
#		define RL_PART RL_P_EPILOGUE_PLAIN
#		include "RayLibFilters.inl"
#		undef RL_PART
#	endif
}
#else

RL_SIGNATURE
{
	RL_PROLOGUE
	RayDesc ray;
	ray.Origin = RL_ORIGIN;
	ray.Direction = RL_DIR;
	ray.TMin = RL_TMIN;
	ray.TMax = RL_TMAX;
	RL_PRE_QUERY
#if RL_LOOP_FORM
	RayQuery<RL_COL(_TEMPLATE)> q;
	q.TraceRayInline(Scene, RL_FLAGS, RL_MASK, ray);
	RL_AFTER_TRACE
	uint budget = RL_COL(_BUDGET);
	uint r7Left = RL_R7_LIMIT;  // (R7) the binary tests left for records under the new rule (RayLibAlpha.hlsli kRLAlphaR7)
	RL_LOCALS
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		RL_ON_CANDIDATE
		// (R7, spec-r6-r8 3.1 "one budget") A record under the new rule: at most RL_R7_LIMIT binary tests per ray, then blocked (counted:
		// g_rlR7Limit); it never spends the kernel's own budget. Records without the bit keep the row's budget and ending below.
		// The test is RL_AlphaBlocks itself at the row's footprint (no light term: the rays already sample the emitter, so a cone of the light's size
		// would blur twice; spec-r3-r5 1.3); an unreadable record is solid there.
		[branch] if (RL_IsR7(q.CandidateInstanceID()))
		{
#	if RL_COL(_R7CONE)
			const float r7Footprint = (RL_FOOTPRINT) * saturate(1.0 - q.CandidateTriangleRayT() / max(RL_TMAX, 1e-3));  // RayLib.hlsli kPointSlot_R7CONE
#	else
			const float r7Footprint = RL_FOOTPRINT;
#	endif
			if (r7Left == 0u) {
				g_rlR7Limit = true;
				RL_ON_COMMIT
				q.CommitNonOpaqueTriangleHit();
				q.Abort();
			} else if (RL_AlphaBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), r7Footprint)) {
#	if RL_COL(_EXHAUST) == RL_EXHAUST_COMMIT_ABORT
				RL_ON_ACCEPT
#	else
				RL_ON_COMMIT
#	endif
				q.CommitNonOpaqueTriangleHit();
			} else {
				RL_ON_REJECT
				r7Left -= 1u;
			}
			continue;
		}
#	if RL_COL(_EXHAUST) == RL_EXHAUST_COMMIT
		// A kept cut-out (or any candidate past the budget) commits; a released one spends the budget.
		if (budget == 0u || RL_COL(_ALPHA)(q, RL_FOOTPRINT)) {
			RL_ON_COMMIT
			q.CommitNonOpaqueTriangleHit();
		} else {
			RL_ON_REJECT
			budget -= 1u;
		}
#	elif RL_COL(_EXHAUST) == RL_EXHAUST_BUDGET_BLOCKS
		// Past the budget the row's _EXHAUST_TEST decides; a released candidate spends even then (the budget wraps: spec section 0.8, kept).
		if (budget == 0u ? RL_COL(_EXHAUST_TEST)(q) : RL_COL(_ALPHA)(q, RL_FOOTPRINT)) {
			RL_ON_COMMIT
			q.CommitNonOpaqueTriangleHit();
		} else {
			RL_ON_REJECT
			budget -= 1u;
		}
#	elif RL_COL(_EXHAUST) == RL_EXHAUST_COMMIT_ABORT
		// Closest hit: every tested candidate spends; past the budget the candidate commits and the search ends (traversal-order tHit, kept).
		if (budget == 0u) {
			RL_ON_COMMIT
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
			continue;
		}
		budget -= 1u;
		if (RL_COL(_ALPHA)(q, RL_FOOTPRINT)) {
			RL_ON_ACCEPT
			q.CommitNonOpaqueTriangleHit();
		} else {
			RL_ON_REJECT
		}
#	elif RL_COL(_EXHAUST) == RL_EXHAUST_AO_HALF_OPEN
		if (budget == 0u) {
			// Past the budget: blocked (46s), or (46t) stop here and count the ray as half open / open.
			if (flags & (kFlagAlphaHalf | kFlagAlphaOpen)) {
				exceeded = true;
				q.Abort();
			} else {
				q.CommitNonOpaqueTriangleHit();
			}
		} else if (RL_COL(_ALPHA)(q, RL_FOOTPRINT)) {
			q.CommitNonOpaqueTriangleHit();
		} else {
			budget -= 1u;
		}
#	elif RL_COL(_EXHAUST) == RL_EXHAUST_ABORT_INCOMPLETE
		if (budget == 0u) {
			complete = false;
			q.Abort();
		} else if (RL_COL(_ALPHA)(q, RL_FOOTPRINT)) {
			q.CommitNonOpaqueTriangleHit();
		} else {
			budget -= 1u;
		}
#	else
#		error "RayLibTrace.inl: unknown _EXHAUST column"
#	endif
	}
	RL_EPILOGUE_LOOP
#else
	RayQuery<RL_COL(_NOALPHA)> q;
	q.TraceRayInline(Scene, RL_FLAGS, RL_MASK, ray);
	RL_AFTER_TRACE
#	if defined(RL_PLAIN_DRAIN)
	while (q.Proceed()) {
	}
#	else
	q.Proceed();
#	endif
	RL_EPILOGUE_PLAIN
#endif
}
#endif

#undef RL_LOOP_FORM
#undef RL_PLAIN_DRAIN
#undef RL_FILTER
#undef RL_ALL_CANDIDATES
#undef RL_ROW
#undef RL_SIGNATURE
#undef RL_ORIGIN
#undef RL_DIR
#undef RL_TMIN
#undef RL_TMAX
#undef RL_FLAGS
#undef RL_MASK
#undef RL_FOOTPRINT
#undef RL_PROLOGUE
#undef RL_PRE_QUERY
#undef RL_AFTER_TRACE
#undef RL_LOCALS
#undef RL_ON_CANDIDATE
#undef RL_ON_COMMIT
#undef RL_ON_ACCEPT
#undef RL_ON_REJECT
#undef RL_EPILOGUE
#undef RL_EPILOGUE_LOOP
#undef RL_EPILOGUE_PLAIN
