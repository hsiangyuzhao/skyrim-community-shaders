#ifndef RAY_COUNTER_WORDS_HLSLI
#define RAY_COUNTER_WORDS_HLSLI
// The words of the three RayCounter buffers: one table per buffer, compiled by the trace shaders and by the C++ (Backend.h). No other file states a word number.
// A row is X(the row above it, name, first word, words): it defines <name> (its first word) and <name>Count. RCW_ROW asserts, in both compilers, that a row
// starts at or after the end of the row above it; the assert after each table keeps its last row inside the buffer. So no word belongs to two rows.
// Words between two rows are free. The counts are monotonic (InterlockedAdd, wrapping): a reader takes differences. The rows marked "token" are
// written with Store, and their reader takes them by the token in them.
#if defined(__cplusplus)
#	include <cstdint>
#	define RCW_CONST inline constexpr std::uint32_t
#	define RCW_ASSERT static_assert
namespace RayTracingRT::RayCounterWords
{
#else
#	define RCW_CONST static const uint
#	define RCW_ASSERT _Static_assert
#endif
#define RCW_ROW(a_above, a_name, a_first, a_words)            \
	RCW_CONST a_name = a_first, a_name##Count = a_words;       \
	RCW_ASSERT(a_words > 0u && a_above + a_above##Count <= a_name, "RayCounter: " #a_name " overlaps " #a_above);

RCW_CONST kRcwStart = 0u, kRcwStartCount = 0u;  // the row above a table's first row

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
#define RCW_POINT_TABLE(X)                                                       \
	X(kRcwStart, kRayWord, 0u, 1u)                                               \
	X(kRayWord, kChurnWord, 1u, 1u)                                              \
	X(kChurnWord, kWaterRayWord, 2u, 1u)                                         \
	X(kWaterRayWord, kTracedPixelWord, 3u, 1u)                                   \
	X(kTracedPixelWord, kExtraPixelWord, 4u, 1u)                                 \
	X(kExtraPixelWord, kExtraWideWantWord, 5u, 1u)                               \
	X(kExtraWideWantWord, kWindowPixelWord, 6u, 1u)                              \
	X(kWindowPixelWord, kWindowDisplaceWord, 7u, 1u)                             \
	X(kWindowDisplaceWord, kHairRayWord, 8u, 1u)                                 \
	X(kHairRayWord, kHairPixelWord, 9u, 1u)                                      \
	X(kHairPixelWord, kAzHairBudgetWord, 12u, 1u)                                \
	X(kAzHairBudgetWord, kAzBudgetWord, 13u, 1u)                                 \
	X(kAzBudgetWord, kAzUnreadWord, 14u, 1u)                                     \
	X(kAzUnreadWord, kUnansweredWord, 56u, 8u)                                   \
	X(kUnansweredWord, kBeamWordBase, 64u, 128u)                                 \
	X(kBeamWordBase, kPairWordBase, 192u, 64u)                                   \
	X(kPairWordBase, kCoverageWordBase, 256u, 128u)                              \
	X(kCoverageWordBase, kNoAnswerWord, 384u, 1u)                                \
	X(kNoAnswerWord, kHairNoAnswerWord, 385u, 1u)                                \
	X(kHairNoAnswerWord, kHairFilledWord, 386u, 1u)                              \
	X(kHairFilledWord, kHairFallbackWord, 387u, 1u)                              \
	X(kHairFallbackWord, kHairLampFallbackWord, 388u, 1u)                        \
	X(kHairLampFallbackWord, kPointSegWord, 389u, 5u)                            \
	X(kPointSegWord, kHairSegWord, 394u, 5u)                                     \
	X(kHairSegWord, kOpeningWordBase, 399u, kOpeningProbeSlots * kOpeningWordsPerProbe)
RCW_POINT_TABLE(RCW_ROW)
RCW_CONST kPointCounterWords = 445u;  // the buffer; read back whole
RCW_ASSERT(kOpeningWordBase + kOpeningWordBaseCount <= kPointCounterWords, "RayCounter: the point table ends past its buffer");

// ---- RTAO (TraceAOCS u1; Backend aoCounter_) ----
//   kAoRayWord        rays
//   kAoNoAnswerWord   pixels without an answer
//   kAoSegWord        the ray segment's counters
#define RCW_AO_TABLE(X)                      \
	X(kRcwStart, kAoRayWord, 0u, 1u)         \
	X(kAoRayWord, kAoNoAnswerWord, 1u, 1u)   \
	X(kAoNoAnswerWord, kAoSegWord, 2u, 5u)
RCW_AO_TABLE(RCW_ROW)
RCW_CONST kAoCounterWords = 64u;  // the buffer
RCW_ASSERT(kAoSegWord + kAoSegWordCount <= kAoCounterWords, "RayCounter: the RTAO table ends past its buffer");

// ---- Reflections (TraceReflectCS u1; Backend reflectCounter_) ----
//   kReflectPixelWord        pixels traced
//   kReflectUnansweredWord   the unanswered-light counters, + site (TraceReflectCS lists the sites; only the count variants)
//   kReflectNoAnswerWord     pixels without an answer
//   kReflectSegWord          the ray segment's counters
#define RCW_REFLECT_TABLE(X)                                     \
	X(kRcwStart, kReflectPixelWord, 0u, 1u)                      \
	X(kReflectPixelWord, kReflectUnansweredWord, 1u, 8u)         \
	X(kReflectUnansweredWord, kReflectNoAnswerWord, 9u, 1u)      \
	X(kReflectNoAnswerWord, kReflectSegWord, 10u, 5u)
RCW_REFLECT_TABLE(RCW_ROW)
RCW_CONST kReflectCounterWords = 64u;  // the buffer
RCW_ASSERT(kReflectSegWord + kReflectSegWordCount <= kReflectCounterWords, "RayCounter: the reflection table ends past its buffer");

#if defined(__cplusplus)
}
#endif
#endif  // RAY_COUNTER_WORDS_HLSLI
