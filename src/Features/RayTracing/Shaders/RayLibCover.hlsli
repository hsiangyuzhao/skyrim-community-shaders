// (S3.1a C4 / C5, tools\screfrender\s31-definitions.md S31.2) Unanswered-light counters (spec-s31 section 5.2). Compiled only in the
// RT_COUNT_UNANSWERED build (the in-game count variants: TracePointLights{,Alpha,NearSkip,NearSkipAlpha}Count, TraceHairCount,
// TraceReflectMat{,Alpha}Count; the Diagnostics switch "Count Unanswered Lights" swaps them in). Everywhere else RL_UNANSWERED_ADD
// is empty and the count-only locals are under #if defined(RL_UNANSWERED_ON). The includer defines RL_UNANSWERED_BUF (a raw UAV) and RL_UNANSWERED_BASE (its first word); each site adds
// at RL_UNANSWERED_BASE + site (monotonic words; the CPU takes per-frame differences). (S3.1a-fix SF2) Summed per wave first (WaveActiveSum over
// the active lanes, so also inside divergent branches and loops), one lane adds, nothing when the wave's sum is 0: no per-pixel same-address atomics.
#if defined(RT_COUNT_UNANSWERED)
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
