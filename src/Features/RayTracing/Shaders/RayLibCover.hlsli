// (S1.3 C0) Replay-only coverage counters (tools\screfrender\s13-definitions.md S13.3). Compiled only by tools\screplay's cover build
// (-D RT_POLICY_COVER=1, build-cover.sh): without RT_POLICY_COVER every macro below is empty and nothing is declared, so the game's and the
// policy build's DXIL are unchanged.
//
// With it, every character loop counts per lane (InterlockedAdd 1) on word RL_COVER_INDEX(row, filter, event) of RL_COVER_BUF:
//   event 0 = the loop was entered, 1 = a character candidate reached the loop body, 2 = the query committed a character triangle.
// The includer defines RL_COVER_DEFAULT_ROW and either RL_COVER_BUF (an existing raw UAV) or RL_COVER_REG (a register of the debug probe
// record's descriptor range, written by the tool with its own buffer), and optionally RL_COVER_INDEX.
// Rows: 0 kSunPrepass, 1 kSunForward, 2 kPointSlot, 3 kPointRemainder, 4 kPointWater, 5 kHair, 6 kAO, 11 kPointNearSkip, 12 kReflectPrimary.
// Filters: s13-definitions S13.3.

#if defined(RT_POLICY_COVER)
#	if !defined(RL_COVER_BUF)
RWByteAddressBuffer RLCoverWords : register(RL_COVER_REG);
#		define RL_COVER_BUF RLCoverWords
#	endif
#	if !defined(RL_COVER_INDEX)
#		define RL_COVER_INDEX(r, f, e) (8192u + ((r) * 24u + (f)) * 4u + (e))
#	endif
static uint g_coverRow = RL_COVER_DEFAULT_ROW;
static uint g_coverSave = 0u;
void RLCoverEvent(uint a_filter, uint a_event)
{
	uint previous;
	RL_COVER_BUF.InterlockedAdd(RL_COVER_INDEX(g_coverRow, a_filter, a_event) * 4u, 1u, previous);
}
#	define RL_COVER_ROW(r) g_coverRow = (r)
#	define RL_COVER_PUSH(r) \
		g_coverSave = g_coverRow; \
		g_coverRow = (r)
#	define RL_COVER_POP() g_coverRow = g_coverSave
#	define RL_COVER_EVENT(f, e) RLCoverEvent((f), (e))
#	define RL_COVER_EVENT_IF(c, f, e) \
		if (c)                         \
		RLCoverEvent((f), (e))
#	define RL_COVER_COMMIT(q, f)                            \
		if ((q).CommittedStatus() == COMMITTED_TRIANGLE_HIT) \
		RLCoverEvent((f), 2u)
#	define RL_COVER_COMMIT_IF(c, q, f)                                \
		if ((c) && (q).CommittedStatus() == COMMITTED_TRIANGLE_HIT) \
		RLCoverEvent((f), 2u)
#else
#	define RL_COVER_ROW(r)
#	define RL_COVER_PUSH(r)
#	define RL_COVER_POP()
#	define RL_COVER_EVENT(f, e)
#	define RL_COVER_EVENT_IF(c, f, e)
#	define RL_COVER_COMMIT(q, f)
#	define RL_COVER_COMMIT_IF(c, q, f)
#endif

// (S3.1a C4 / C5, tools\screfrender\s31-definitions.md S31.2) Unanswered-light counters (spec-s31 section 5.2). Compiled in two builds only:
// RT_COUNT_UNANSWERED (the in-game count variants: TracePointLights{,Alpha,NearSkip,NearSkipAlpha}Count, TraceHairCount,
// TraceReflectMat{,Alpha}Count; the Diagnostics switch "Count Unanswered Lights" swaps them in) and RT_POLICY_COVER (tools\screplay's cover
// build). Everywhere else RL_UNANSWERED_ADD is empty and the count-only locals are under #if defined(RL_UNANSWERED_ON): the game's and the
// policy build's DXIL are unchanged. The includer defines RL_UNANSWERED_BUF (a raw UAV) and RL_UNANSWERED_BASE (its first word); each site adds
// at RL_UNANSWERED_BASE + site (monotonic words; the CPU takes per-frame differences). (S3.1a-fix SF2) Summed per wave first (WaveActiveSum over
// the active lanes, so also inside divergent branches and loops), one lane adds, nothing when the wave's sum is 0: no per-pixel same-address atomics.
#if defined(RT_COUNT_UNANSWERED) || defined(RT_POLICY_COVER)
#	define RL_UNANSWERED_ON 1
#	define RL_UNANSWERED_ADD(site, n)                                                         \
		{                                                                                                     \
			const uint rlUnansweredWave_ = WaveActiveSum((uint)(n));                                          \
			if (WaveIsFirstLane() && rlUnansweredWave_ > 0u) {                                                \
				uint rlUnansweredPrevious_;                                                                   \
				RL_UNANSWERED_BUF.InterlockedAdd((RL_UNANSWERED_BASE + (site)) * 4u, rlUnansweredWave_, rlUnansweredPrevious_); \
			}                                                                                                 \
		}
#else
#	define RL_UNANSWERED_ADD(site, n)
#endif
