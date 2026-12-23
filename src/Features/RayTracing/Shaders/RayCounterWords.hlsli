#ifndef RAY_COUNTER_WORDS_HLSLI
#define RAY_COUNTER_WORDS_HLSLI
// The words of the trace kernels' five counter buffers: one table per buffer, compiled by the trace shaders and by the C++ (Backend.h). No other file
// states a word number.
// A row is X(name, first word, words): it defines <name> (its first word) and <name>Count. Rows stand in ascending order; words between two rows are
// free. A table becomes constants only through RCW_BUFFER, which checks it, so a new row is checked by being there:
//   both compilers  <name>Above is an enumerator without a value, so the compiler makes it the word after the row written before it (whichever that is);
//                   a row must start there or later, and the word after the last row must not pass the buffer.
//   C++             also every row against every other row and against the buffer (RowsApart).
// So no word belongs to two rows, and a plugin build compiles both.
// The counts are monotonic (InterlockedAdd, wrapping): a reader takes differences. The rows marked "token" are written with Store, and their reader
// takes them by the token in them.
#if defined(__cplusplus)
#	include <cstddef>
#	include <cstdint>
#	define RCW_CONST inline constexpr std::uint32_t
#	define RCW_ASSERT static_assert
#	define RCW_UINT std::uint32_t
namespace RayTracingRT::RayCounterWords
{
	struct Row
	{
		std::uint64_t first, words;
	};
	/// Every row holds a word, lies in the buffer and shares no word with any other.
	template <std::size_t N>
	constexpr bool RowsApart(const Row (&a_rows)[N], std::uint64_t a_bufferWords)
	{
		for (std::size_t i = 0; i < N; ++i) {
			if (a_rows[i].words == 0 || a_rows[i].first + a_rows[i].words > a_bufferWords)
				return false;
			for (std::size_t j = 0; j < i; ++j)
				if (a_rows[i].first < a_rows[j].first + a_rows[j].words && a_rows[j].first < a_rows[i].first + a_rows[i].words)
					return false;
		}
		return true;
	}
#	define RCW_LIST(a_name, a_first, a_words) Row{ a_first, a_words },
#	define RCW_APART(a_table, a_buffer)                                \
		inline constexpr Row a_buffer##List[] = { a_table(RCW_LIST) }; \
		static_assert(RowsApart(a_buffer##List, a_buffer), "RayCounter: rows of " #a_buffer " share a word or leave the buffer");
#else
#	define RCW_CONST static const uint
#	define RCW_ASSERT _Static_assert
#	define RCW_UINT uint
#	define RCW_APART(a_table, a_buffer)
#endif
#define RCW_ENUM(a_name, a_first, a_words) a_name##Above, a_name##First = a_first, a_name##Last = (a_first) + (a_words) - 1u,
#define RCW_ROW(a_name, a_first, a_words)                \
	RCW_CONST a_name = a_first, a_name##Count = a_words; \
	RCW_ASSERT((a_words) > 0u && (a_first) < 65536u && (a_words) < 65536u && RCW_UINT(a_name##Above) <= (a_first), "RayCounter: " #a_name " starts before the end of the row above it");
/// a_buffer: the buffer's words; <a_buffer>End: the word after its last row.
#define RCW_BUFFER(a_table, a_buffer, a_bufferWords)                                           \
	RCW_CONST a_buffer = a_bufferWords;                                                        \
	enum a_buffer##Rows : RCW_UINT{ a_table(RCW_ENUM) a_buffer##End };                         \
	a_table(RCW_ROW)                                                                           \
	RCW_ASSERT(RCW_UINT(a_buffer##End) <= a_buffer, "RayCounter: a row ends past " #a_buffer); \
	RCW_APART(a_table, a_buffer)

// (53am) The opening probe's answers: kOpeningProbeSlots probes, each a token and 22 words of three 10-bit ray codes (BeamOpening.h Unpack).
RCW_CONST kOpeningProbeSlots = 2u, kOpeningWordsPerProbe = 23u;

// ---- The point-light trace and the hair pass (TracePointLightsCS u2, TraceHairCS the same buffer; Backend pointCounter_) ----
//   kRayWord                rays of the point trace (the water's included)
//   kChurnWord              pixels whose source set changed
//   kWaterRayWord           of the rays, those traced from the water surface
//   kTracedPixelWord        pixels with a traced light
//   kExtraPixelWord         of which with at least one extra rank traced
//   kExtraWideWantWord      pixels where an extra rank 4 - 5 passed its cut (traced, or not for want of PLWide)
//   kWindowPixelWord        pixels with a window fill traced
//   kWindowDisplaceWord     of which it displaced a light that is no window fill
//   kHairRayWord            rays of the hair pass (not in kRayWord)
//   kHairPixelWord          its hair receivers
//   kAzHairBudgetWord       hair-pass rays past the cut-out budget
//   kAzBudgetWord           point samples past it
//   kAzUnreadWord           cut-out records met whose alpha could not be read (point trace + hair pass)
//   kUnansweredWord         the unanswered-light counters, + site (TracePointLightsCS lists the sites; only the count variants)
//   kBeamWordBase           per source slot: sampled beam cone pixels traced, blocked
//   kPairWordBase           token: the wall tests' answers, one word per test
//   kCoverageWordBase       per source slot: lit pixels, of which not in the pixel's top K
//   kNoAnswerWord           pixels of the point trace without an answer
//   kHairNoAnswerWord       the hair pass's skin receivers without one
//   kHairFilledWord         of them filled from the group
//   kHairFallbackWord       of them fallen back
//   kHairLampFallbackWord   of the filled ones, those with lamps at the pixel (their lamp fields stay "none")
//   kPointSegWord           the point trace's ray segment counters (RayOriginTable.hlsli RO_SEG_COUNTERS_FLUSH)
//   kHairSegWord            the hair pass's
//   kOpeningWordBase        token: the opening probe's answers
#define RCW_POINT_TABLE(X)             \
	X(kRayWord, 0u, 1u)                \
	X(kChurnWord, 1u, 1u)              \
	X(kWaterRayWord, 2u, 1u)           \
	X(kTracedPixelWord, 3u, 1u)        \
	X(kExtraPixelWord, 4u, 1u)         \
	X(kExtraWideWantWord, 5u, 1u)      \
	X(kWindowPixelWord, 6u, 1u)        \
	X(kWindowDisplaceWord, 7u, 1u)     \
	X(kHairRayWord, 8u, 1u)            \
	X(kHairPixelWord, 9u, 1u)          \
	X(kAzHairBudgetWord, 12u, 1u)      \
	X(kAzBudgetWord, 13u, 1u)          \
	X(kAzUnreadWord, 14u, 1u)          \
	X(kUnansweredWord, 56u, 8u)        \
	X(kBeamWordBase, 64u, 128u)        \
	X(kPairWordBase, 192u, 64u)        \
	X(kCoverageWordBase, 256u, 128u)   \
	X(kNoAnswerWord, 384u, 1u)         \
	X(kHairNoAnswerWord, 385u, 1u)     \
	X(kHairFilledWord, 386u, 1u)       \
	X(kHairFallbackWord, 387u, 1u)     \
	X(kHairLampFallbackWord, 388u, 1u) \
	X(kPointSegWord, 389u, 5u)         \
	X(kHairSegWord, 394u, 5u)          \
	X(kOpeningWordBase, 399u, kOpeningProbeSlots * kOpeningWordsPerProbe)
RCW_BUFFER(RCW_POINT_TABLE, kPointCounterWords, 445u)  // read back whole

// ---- RTAO (TraceAOCS u1; Backend aoCounter_) ----
//   kAoRayWord        rays
//   kAoNoAnswerWord   pixels without an answer
//   kAoSegWord        the ray segment's counters
#define RCW_AO_TABLE(X)        \
	X(kAoRayWord, 0u, 1u)      \
	X(kAoNoAnswerWord, 1u, 1u) \
	X(kAoSegWord, 2u, 5u)
RCW_BUFFER(RCW_AO_TABLE, kAoCounterWords, 64u)

// ---- Reflections (TraceReflectCS u1; Backend reflectCounter_) ----
//   kReflectPixelWord        pixels traced
//   kReflectUnansweredWord   the unanswered-light counters, + site (TraceReflectCS lists the sites; only the count variants)
//   kReflectNoAnswerWord     pixels without an answer
//   kReflectSegWord          the ray segment's counters
#define RCW_REFLECT_TABLE(X)          \
	X(kReflectPixelWord, 0u, 1u)      \
	X(kReflectUnansweredWord, 1u, 8u) \
	X(kReflectNoAnswerWord, 9u, 1u)   \
	X(kReflectSegWord, 10u, 5u)
RCW_BUFFER(RCW_REFLECT_TABLE, kReflectCounterWords, 64u)

// ---- The sun trace (TraceShadowsCS SunCounter u3; Backend sunCounter_) ----
//   kSunNoAnswerWord   pixels without an answer (the character variants)
//   kSunFilledWord     of them filled from the group
//   kSunFallbackWord   of them fallen back
//   kSunSegWord        the ray segment's counters
#define RCW_SUN_TABLE(X)        \
	X(kSunNoAnswerWord, 0u, 1u) \
	X(kSunFilledWord, 1u, 1u)   \
	X(kSunFallbackWord, 2u, 1u) \
	X(kSunSegWord, 3u, 5u)
RCW_BUFFER(RCW_SUN_TABLE, kSunCounterWords, 64u)

// ---- The fog and water lamps (TraceFogCS FogCount u4; Backend fogCounter_) ----
//   kFogLitCellWord             fog cells with a light
//   kFogRestCellWord            of them with the rest ratio
//   kFogFrameWord               fog frames counted (with kFlagRest only)
//   kWaterLitPixelWord          water pixels with a light
//   kWaterUnansweredWord        water lights left without a ray (past the four)
//   kWaterUnansweredPixelWord   water pixels with such a light
//   kWaterFrameWord             water frames counted (FOG_WATER only)
//   kFogSegWord                 the ray segment's counters, of either
#define RCW_FOG_TABLE(X)                 \
	X(kFogLitCellWord, 0u, 1u)           \
	X(kFogRestCellWord, 1u, 1u)          \
	X(kFogFrameWord, 2u, 1u)             \
	X(kWaterLitPixelWord, 3u, 1u)        \
	X(kWaterUnansweredWord, 4u, 1u)      \
	X(kWaterUnansweredPixelWord, 5u, 1u) \
	X(kWaterFrameWord, 6u, 1u)           \
	X(kFogSegWord, 8u, 5u)
RCW_BUFFER(RCW_FOG_TABLE, kFogCounterWords, 64u)

#if defined(__cplusplus)
}
#endif
#endif  // RAY_COUNTER_WORDS_HLSLI
