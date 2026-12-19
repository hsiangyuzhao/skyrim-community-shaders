#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "DenoiseRegistry.h"

// (S3.3 C1) The schedule service's step table (spec-s33 sections 1 and 2.1; s33-definitions S33.2): every step of a ray-traced frame with its
// queue, the consumer it must finish before (its deadline), what carries that deadline today (a fence, the queue order, the call order), its
// GPU timestamp scopes and the denoise registry signals it produces. Data only, plus the pure bookkeeping of the runtime deadline check
// (Tracker) and the named D3D12 timestamp layout (TsLayout). Nothing here reorders anything: kFrameOrder is today's recording order,
// transcribed, and the static_asserts prove it already meets every declared deadline.
//
// Precedents: Frostbite FrameGraph (passes declare their dependencies; the order is validated, O'Donnell GDC 2017); Unreal's Render
// Dependency Graph and its validation (a resource read before it is produced is reported); Destiny's job graph (Tatarchuk GDC 2015) and
// Naughty Dog's fiber jobs (Gyrling GDC 2015): explicit dependencies, not implied order. Per-pass GPU timestamps as UE's RHI GPU profiler,
// PIX and Nsight markers place them.
namespace Schedule
{
	using DenoiseRegistry::Signal;

	enum class Step : std::uint8_t
	{
		kEarlyPrep,     // S1  D3D12 PrepareFrame list (builds, skinning, wind ahead of the frame)
		kBuilds,        // S2  D3D12 ExecuteFrame prep list (compaction, BLAS, skinning, wind, TLAS)
		kTrace,         // S3  D3D12 sun trace list
		kPoint,         // S4  D3D12 point list (+ the remainder rays, + hair / skin transmission)
		kAO,            // S5  D3D12 RTAO list + its D3D11 filter / composite
		kReflect,       // S6  D3D12 reflection list
		kFog,           // S7  D3D12 fog list (read one frame late by design)
		kBuildOnly,     // S8  D3D12 build-only list (loading / black screens): no consumer
		kAONormalPrep,  // S9  D3D11 AONormalPrepCS (read by the RTAO / reflection lists on D3D12)
		kSunDenoise,    // S10 D3D11 tiles + Penumbra filter or SIGMA + combine into the shadow mask
		kPointDenoise,  // S11 D3D11 Penumbra v2 chain or the DLSS RR decode
		kRemainder,     // S12 D3D11 remainder denoiser
		kHairBind,      // S13 D3D11 hair layer bind (t56)
		kWaterPrep,     // S14 D3D11 WaterPrepCS (run by the water draw's own hook)
		kReflectShade,  // S15 D3D11 ReflectShadeCS / RT smoothing (inside the SSRT specular acquire)
		kOwnFeature,    // S16 SSRT / SSGI / EHF denoisers (their features schedule them)
		kFogThisFrame,  // S7b (R8) D3D12 fog list right behind the point lights, read by EHF's froxel pass in the same frame (Fog This Frame)
		kCount
	};
	inline constexpr std::size_t kStepCount = static_cast<std::size_t>(Step::kCount);

	/// The deadline: the consumer a step must finish before.
	enum class Consumer : std::uint8_t
	{
		kNone,               // nothing reads it this frame (build-only)
		kTraceList,          // the D3D12 sun trace list (same queue)
		kD3D12AoList,        // the D3D12 RTAO / reflection lists (fence "after ready")
		kOpaqueLighting,     // the opaque pass: shadow mask, Lighting PS t40 / t41 / t44 / t46 / t56 (Deferred::StartDeferred)
		kDeferredComposite,  // the deferred composite (AO); checked at Deferred::DeferredPasses entry
		kSsrtSpecular,       // the SSRT specular ray march (inside AcquireReflectionGapFill)
		kWaterDraw,          // the water draws (OnDrawStatesApplied)
		kFogNextFrame,       // EHF's froxel pass, next frame (AcquireFogTrace)
		kOwnFeature,         // another feature's composite
		kFogThisFrame,       // (R8) EHF's froxel pass after FinishPrepass, this frame (AcquireFogTrace)
		kCount
	};
	inline constexpr std::size_t kConsumerCount = static_cast<std::size_t>(Consumer::kCount);

	/// What guarantees the deadline today.
	enum class Carrier : std::uint8_t
	{
		kNone,
		kSameQueue,   // in order on our one D3D12 queue (+ the barrier before the TLAS)
		kFenceDone,   // fence_ (sun + point; sunFence_ with Split Trace Sync): the D3D11 Wait in FinishFrame
		kFenceAO,     // aoFence_: the D3D11 Wait in DrawAmbientOcclusion
		kFenceAfter,  // afterFence_: D3D11 signals, D3D12 waits before the RTAO / reflection lists
		kCallOrder,   // the one D3D11 immediate context, in recording order
		kByConsumer,  // the consumer's own call waits / runs it (AcquireReflectionGapFill, AcquireFogTrace, OnDrawStatesApplied)
	};

	/// How the deadline is checked: kRuntime = Tracker at the consumer (s33-definitions S33.2); kStatic = the table and kFrameOrder only.
	enum class Check : std::uint8_t
	{
		kStatic,
		kRuntime
	};

	/// The D3D12 timestamp scopes (TsLayout below).
	enum class D3D12Scope : std::uint8_t
	{
		kNone,
		kPrep,
		kTrace,
		kPoint,
		kAO,
		kReflect,
		kBlas,  // S3.3
		kSkin,  // S3.3
		kTlas,  // S3.3
		kHair,  // S3.3 (inside kPoint)
		kFog,   // S3.3
		kCount
	};

	/// The D3D11 GPU buckets the schedule refers to (Schedule.cpp maps them onto Util::GpuBucket; kept here so the table stays pure).
	enum class Bucket : std::uint8_t
	{
		kNone,
		kSunTile,          // RayTracingDenoise
		kSunFilter,        // RayTracingDenoiseFilter
		kSunSigma,         // RayTracingSigma
		kSunCombine,       // RayTracingCombine
		kSunSync,          // RayTracingSync
		kPointSync,        // RayTracingSyncPoint
		kPointMain,        // RayTracingPointDenoise
		kPointStab,        // RayTracingPointStab
		kPointFix,         // RayTracingPointFix
		kRemainder,        // RayTracingPointRemainder
		kAOFilter,         // RayTracingAO
		kAOSync,           // RayTracingAOSync
		kAONormalPrep,     // RayTracingAONormalPrep
		kReflectSync,      // RayTracingReflectSync
		kReflectShade,     // RayTracingReflectShade
		kReflectSmooth,    // RayTracingReflectSmooth
		kWaterPrep,        // RayTracingWaterPrep
		kSsrt,             // SSRTReblur / SSRTSvgf (their feature)
		kSsgi,             // SSGI (its feature)
		kFroxel,           // VolumetricFog* (EHF)
		kCount
	};
	inline constexpr std::size_t kBucketCount = static_cast<std::size_t>(Bucket::kCount);

	inline constexpr Signal kNoSignal = Signal::kCount;

	struct StepRow
	{
		Step id;
		std::string_view name;  // "S10 sun denoise" style, for the status line and the log
		bool d3d12;             // on our D3D12 queue (its QueueAssignment applies); else the D3D11 immediate context
		Consumer deadline;
		Carrier carrier;
		Check check;
		std::array<D3D12Scope, 3> scopes;
		std::array<Bucket, 4> buckets;
		std::array<Signal, 3> signals;  // kNoSignal = unused
	};

	using S = Signal;
	using D = D3D12Scope;
	using B = Bucket;
	inline constexpr Signal N = kNoSignal;

	inline constexpr std::array<StepRow, kStepCount> kSteps = { {
		{ Step::kEarlyPrep, "S1 early prep", true, Consumer::kTraceList, Carrier::kSameQueue, Check::kStatic, { D::kPrep, D::kBlas, D::kSkin }, {}, { N, N, N } },
		{ Step::kBuilds, "S2 builds", true, Consumer::kTraceList, Carrier::kSameQueue, Check::kStatic, { D::kPrep, D::kBlas, D::kSkin }, {}, { N, N, N } },
		{ Step::kTrace, "S3 sun trace", true, Consumer::kOpaqueLighting, Carrier::kFenceDone, Check::kRuntime, { D::kTrace, D::kTlas, D::kNone }, { B::kSunSync },
			{ S::kSun, N, N } },
		{ Step::kPoint, "S4 point trace", true, Consumer::kOpaqueLighting, Carrier::kFenceDone, Check::kRuntime, { D::kPoint, D::kHair, D::kNone }, { B::kPointSync },
			{ S::kPointSlots, S::kRemainder, S::kHair } },
		{ Step::kAO, "S5 RTAO", true, Consumer::kDeferredComposite, Carrier::kFenceAO, Check::kRuntime, { D::kAO, D::kNone, D::kNone }, { B::kAOSync, B::kAOFilter },
			{ S::kRtao, N, N } },
		{ Step::kReflect, "S6 reflections", true, Consumer::kSsrtSpecular, Carrier::kByConsumer, Check::kRuntime, { D::kReflect, D::kNone, D::kNone }, { B::kReflectSync },
			{ S::kReflection, N, N } },
		{ Step::kFog, "S7 fog", true, Consumer::kFogNextFrame, Carrier::kByConsumer, Check::kStatic, { D::kFog, D::kNone, D::kNone }, { B::kFroxel }, { S::kFroxel, N, N } },
		{ Step::kBuildOnly, "S8 build only", true, Consumer::kNone, Carrier::kNone, Check::kStatic, {}, {}, { N, N, N } },
		{ Step::kAONormalPrep, "S9 AO normal prep", false, Consumer::kD3D12AoList, Carrier::kFenceAfter, Check::kStatic, {}, { B::kAONormalPrep }, { S::kRtao, N, N } },
		{ Step::kSunDenoise, "S10 sun denoise", false, Consumer::kOpaqueLighting, Carrier::kCallOrder, Check::kRuntime, {},
			{ B::kSunTile, B::kSunFilter, B::kSunSigma, B::kSunCombine }, { S::kSun, N, N } },
		{ Step::kPointDenoise, "S11 point denoise", false, Consumer::kOpaqueLighting, Carrier::kCallOrder, Check::kRuntime, {},
			{ B::kPointMain, B::kPointStab, B::kPointFix }, { S::kPointSlots, N, N } },
		{ Step::kRemainder, "S12 remainder", false, Consumer::kOpaqueLighting, Carrier::kCallOrder, Check::kRuntime, {}, { B::kRemainder }, { S::kRemainder, N, N } },
		{ Step::kHairBind, "S13 hair bind", false, Consumer::kOpaqueLighting, Carrier::kCallOrder, Check::kRuntime, {}, {}, { S::kHair, S::kSkinTrans, N } },
		{ Step::kWaterPrep, "S14 water prep", false, Consumer::kWaterDraw, Carrier::kByConsumer, Check::kStatic, {}, { B::kWaterPrep }, { N, N, N } },
		{ Step::kReflectShade, "S15 reflection shade", false, Consumer::kSsrtSpecular, Carrier::kByConsumer, Check::kRuntime, {}, { B::kReflectShade, B::kReflectSmooth },
			{ S::kReflection, N, N } },
		{ Step::kOwnFeature, "S16 SSRT / SSGI / fog denoisers", false, Consumer::kOwnFeature, Carrier::kCallOrder, Check::kStatic, {}, { B::kSsrt, B::kSsgi, B::kFroxel },
			{ S::kSsrtSpec, S::kSsrtDiff, S::kSsgi } },
		{ Step::kFogThisFrame, "S7b fog this frame", true, Consumer::kFogThisFrame, Carrier::kByConsumer, Check::kRuntime, { D::kFog, D::kNone, D::kNone }, { B::kFroxel },
			{ S::kFroxel, N, N } },
	} };

	[[nodiscard]] constexpr const StepRow& Get(Step a_step) { return kSteps[static_cast<std::size_t>(a_step)]; }

	/// One node of a frame's recording order: a step finishing, or a consumer reading.
	struct Node
	{
		bool consumer;
		std::uint8_t id;
	};
	[[nodiscard]] constexpr Node StepNode(Step a_s) { return { false, static_cast<std::uint8_t>(a_s) }; }
	[[nodiscard]] constexpr Node ConsumerNode(Consumer a_c) { return { true, static_cast<std::uint8_t>(a_c) }; }

	/// Today's order (LatchFrame -> Prepass -> FinishPrepass -> StartDeferred -> DeferredPasses -> the water draws; the fog is read next frame). (R8) Fog This Frame: its
	/// list right behind the point lights (S7b), read by EHF after FinishPrepass, before the opaque pass. Both fog rows are listed; one runs per frame.
	inline constexpr std::array kFrameOrder = {
		StepNode(Step::kEarlyPrep),
		StepNode(Step::kBuilds),
		ConsumerNode(Consumer::kTraceList),
		StepNode(Step::kTrace),
		StepNode(Step::kPoint),
#ifndef S33_MUTATE_FOG  // (R8; schedule_test mutation: the fog list after the froxel pass)
		StepNode(Step::kFogThisFrame),
#endif
		StepNode(Step::kAONormalPrep),
		ConsumerNode(Consumer::kD3D12AoList),
		StepNode(Step::kAO),
		StepNode(Step::kReflect),
		StepNode(Step::kFog),
		StepNode(Step::kBuildOnly),
#ifndef S33_MUTATE_ORDER  // (schedule_test mutation: the sun denoiser after the opaque pass)
		StepNode(Step::kSunDenoise),
#endif
		StepNode(Step::kPointDenoise),
		StepNode(Step::kRemainder),
		StepNode(Step::kHairBind),
		ConsumerNode(Consumer::kFogThisFrame),
#ifdef S33_MUTATE_FOG
		StepNode(Step::kFogThisFrame),
#endif
		ConsumerNode(Consumer::kOpaqueLighting),
#ifdef S33_MUTATE_ORDER
		StepNode(Step::kSunDenoise),
#endif
		ConsumerNode(Consumer::kDeferredComposite),
		StepNode(Step::kReflectShade),
		ConsumerNode(Consumer::kSsrtSpecular),
		StepNode(Step::kOwnFeature),
		ConsumerNode(Consumer::kOwnFeature),
		StepNode(Step::kWaterPrep),
		ConsumerNode(Consumer::kWaterDraw),
		ConsumerNode(Consumer::kFogNextFrame),
		ConsumerNode(Consumer::kNone),
	};

	[[nodiscard]] constexpr int OrderOf(Node a_n)
	{
		for (std::size_t i = 0; i < kFrameOrder.size(); ++i)
			if (kFrameOrder[i].consumer == a_n.consumer && kFrameOrder[i].id == a_n.id)
				return static_cast<int>(i);
		return -1;
	}

	/// Every step and every consumer appears once in kFrameOrder, and every step comes before its deadline consumer. (The step "kAO" is
	/// two halves, the D3D12 list and the D3D11 filter; the D3D11 half runs in StartDeferred after the opaque consumer's check, before the
	/// composite: the row's deadline is the composite.)
	[[nodiscard]] constexpr bool OrderMeetsDeadlines()
	{
		for (const auto& row : kSteps) {
			const int s = OrderOf(StepNode(row.id));
			const int c = OrderOf(ConsumerNode(row.deadline));
			if (s < 0 || c < 0 || s >= c)
				return false;
		}
		for (std::size_t c = 0; c < kConsumerCount; ++c)
			if (OrderOf(ConsumerNode(static_cast<Consumer>(c))) < 0)
				return false;
		return true;
	}
#if !defined(S33_MUTATE_ORDER) && !defined(S33_MUTATE_FOG)
	static_assert(OrderMeetsDeadlines(), "Schedule::kFrameOrder must meet every step's deadline (no reordering in S3.3)");
#endif

	/// Every row in Step order, and every denoise registry signal produced by at least one step.
	[[nodiscard]] constexpr bool RowsInOrder()
	{
		for (std::size_t i = 0; i < kStepCount; ++i)
			if (static_cast<std::size_t>(kSteps[i].id) != i)
				return false;
		return true;
	}
	static_assert(RowsInOrder(), "Schedule::kSteps must be in Step order");
	[[nodiscard]] constexpr bool EverySignalScheduled()
	{
		for (std::size_t s = 0; s < DenoiseRegistry::kSignalCount; ++s) {
			bool found = false;
			for (const auto& row : kSteps)
				for (const Signal sig : row.signals)
					found = found || static_cast<std::size_t>(sig) == s;
			if (!found)
				return false;
		}
		return true;
	}
	static_assert(EverySignalScheduled(), "every DenoiseRegistry signal must be produced by a schedule step");

	/// (S3.3 C4) The D3D11 buckets whose sum is a registry entry's denoiser cost (F7 dn_*_gpu_ms): the denoiser passes only, not the waits.
	struct EntryCost
	{
		Signal signal;
		std::string_view column;
		std::array<Bucket, 4> buckets;
	};
	inline constexpr std::array<EntryCost, 5> kEntryCosts = { {
		{ S::kSun, "dn_sun_gpu_ms", { B::kSunTile, B::kSunFilter, B::kSunSigma, B::kSunCombine } },
		{ S::kPointSlots, "dn_point_gpu_ms", { B::kPointMain, B::kPointStab, B::kPointFix } },
		{ S::kRemainder, "dn_rem_gpu_ms", { B::kRemainder } },
		{ S::kRtao, "dn_rtao_gpu_ms", { B::kAOFilter } },
		{ S::kReflection, "dn_refl_gpu_ms", { B::kReflectShade, B::kReflectSmooth } },
	} };

	/// (S3.3 C2) The runtime deadline check, pure (s33-definitions S33.2): each runtime-checked consumer stamps the frame it ran in, each
	/// runtime-checked step the frame it finished in. Two rules:
	///  1. a step that finishes after its deadline consumer already ran in the same frame (a reorder);
	///  2. at the consumer, a step that finished this frame whose cross-queue wait is still pending (the D3D11 queue would read before the
	///     D3D12 work; the caller passes what the Backend says, `a_waitPending`).
	/// A step that does not run this frame (a failure path, a setting off) is not a violation: the denoise route reports those. Fixed
	/// arrays only: no allocation (schedule_test (C)).
	struct Tracker
	{
		std::array<std::uint32_t, kConsumerCount> consumerFrame{};  // frame + 1 (0 = never)
		std::array<std::uint32_t, kStepCount> doneFrame{};          // frame + 1 (0 = never)
		std::array<std::uint64_t, kStepCount> violations{};
		std::uint64_t total = 0;
		std::uint32_t frameOfLast = 0;
		std::uint32_t violationsThisFrame = 0;
		Step last = Step::kCount;

		void ConsumerRan(Consumer a_c, std::uint32_t a_frame) { consumerFrame[static_cast<std::size_t>(a_c)] = a_frame + 1u; }
		[[nodiscard]] bool DoneIn(Step a_s, std::uint32_t a_frame) const { return doneFrame[static_cast<std::size_t>(a_s)] == a_frame + 1u; }
		/// Rule 1. True when this finish is a violation (the caller logs it once per step and asserts in Debug).
		bool StepDone(Step a_s, std::uint32_t a_frame)
		{
			const StepRow& row = Get(a_s);
			if (row.check != Check::kRuntime)
				return false;
			doneFrame[static_cast<std::size_t>(a_s)] = a_frame + 1u;
			if (consumerFrame[static_cast<std::size_t>(row.deadline)] != a_frame + 1u)
				return false;
			Count(a_s, a_frame);
			return true;
		}
		/// Rule 2, at the consumer a_c: true when a_s (deadline a_c) finished this frame but its D3D11 wait is still pending.
		bool WaitMissing(Step a_s, Consumer a_c, std::uint32_t a_frame, bool a_waitPending)
		{
			const StepRow& row = Get(a_s);
			if (row.check != Check::kRuntime || row.deadline != a_c || !a_waitPending || !DoneIn(a_s, a_frame))
				return false;
			Count(a_s, a_frame);
			return true;
		}
		[[nodiscard]] std::uint32_t ViolationsIn(std::uint32_t a_frame) const { return frameOfLast == a_frame ? violationsThisFrame : 0u; }
		[[nodiscard]] static constexpr std::size_t RuntimeChecked()
		{
			std::size_t n = 0;
			for (const auto& row : kSteps)
				n += row.check == Check::kRuntime ? 1u : 0u;
			return n;
		}

	private:
		void Count(Step a_s, std::uint32_t a_frame)
		{
			++violations[static_cast<std::size_t>(a_s)];
			++total;
			if (frameOfLast != a_frame)
				violationsThisFrame = 0;
			frameOfLast = a_frame;
			++violationsThisFrame;
			last = a_s;
		}
	};

	/// (S3.3 C3) The D3D12 timestamp heap: the 45l - 48a layout kept in value (10 per context), the S3.3 pairs after it (14 per context:
	/// (D2 cost audit) six pairs now: the water pair took one of the spare ones.
	/// five pairs + 4 spare). Indices are query indices; the readback holds one uint64 per query at the same index.
	struct TsLayout
	{
		static constexpr std::size_t kLegacyPerContext = 10;
		static constexpr std::size_t kNewPerContext = 14;
		static constexpr std::size_t kPerContext = kLegacyPerContext + kNewPerContext;  // 24
		static constexpr std::size_t Total(std::size_t a_contexts) { return a_contexts * kPerContext; }
		static constexpr std::size_t Prep(std::size_t a_i) { return a_i * 4; }       // prep begin / end, then trace begin / end
		static constexpr std::size_t Trace(std::size_t a_i) { return a_i * 4 + 2; }
		static constexpr std::size_t Point(std::size_t a_contexts, std::size_t a_i) { return a_contexts * 4 + a_i * 2; }
		static constexpr std::size_t AO(std::size_t a_contexts, std::size_t a_i) { return a_contexts * 6 + a_i * 2; }
		static constexpr std::size_t Reflect(std::size_t a_contexts, std::size_t a_i) { return a_contexts * 8 + a_i * 2; }
		enum class Pair : std::uint32_t
		{
			kBlas,
			kSkin,
			kTlas,
			kHair,
			kFog,
			kWater,  // (D2 cost audit) Water This Frame: the water's own lights dispatch, inside the fog pair
			kTess,   // (54n E) Smooth Coarse Heads: the two Phong passes, inside the skin pair
			kCount
		};
		static constexpr std::size_t New(std::size_t a_contexts, std::size_t a_i, Pair a_pair)
		{
			return a_contexts * kLegacyPerContext + a_i * kNewPerContext + static_cast<std::size_t>(a_pair) * 2;
		}
	};
	static_assert(static_cast<std::size_t>(TsLayout::Pair::kCount) * 2 <= TsLayout::kNewPerContext);
	static_assert(TsLayout::Total(8) == 192, "S3.3: kContexts x 24 = 192 queries (s33-definitions S33.3)");
	static_assert(TsLayout::New(8, 7, TsLayout::Pair::kWater) + 1 < TsLayout::Total(8));
	static_assert(TsLayout::Reflect(8, 7) + 1 < TsLayout::New(8, 0, TsLayout::Pair::kBlas));
}
