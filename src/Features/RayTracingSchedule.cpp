// (S3.3) RT refactor S3.3, the schedule service (spec-s33, s33-definitions): the runtime deadline check of the step table
// (Features/RayTracing/ScheduleSteps.h). Nothing here reorders work: today's order already meets every deadline (the table's
// static_asserts); this counts and reports a step that finished after its consumer, or whose cross-queue wait is missing.
#include "RayTracing.h"

#include "State.h"
#include "Utils/GpuTimers.h"

#include <cassert>

void RayTracing::ScheduleViolation(Schedule::Step a_step, std::string_view a_rule)
{
	const Schedule::StepRow& row = Schedule::Get(a_step);
	auto& logged = scheduleLogged[static_cast<std::size_t>(a_step)];
	if (!logged) {
		logged = true;  // once per step per session; the counter keeps counting (Schedule Status, F7 sched_deadline_violations)
		logger::error("[RayTracing] Schedule: {} {} (frame {}; counted, nothing reordered; s33-definitions S33.2)", row.name, a_rule,
			globals::state ? globals::state->frameCount : 0u);
	}
	[[maybe_unused]] constexpr bool kDeadlineMet = false;
	assert(kDeadlineMet && "Schedule: a ray-tracing step missed its deadline (see the log)");
}

void RayTracing::ScheduleDone(Schedule::Step a_step)
{
	const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
	if (scheduleTracker.StepDone(a_step, frame))
		ScheduleViolation(a_step, "finished after the consumer it must precede had already run this frame");
}

void RayTracing::ScheduleConsumer(Schedule::Consumer a_consumer)
{
	using Schedule::Consumer;
	using Schedule::Step;
	const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
	// Rule 2: a step that finished this frame on the D3D12 queue, whose D3D11 wait is still pending at its consumer.
	auto waitMissing = [&](Step a_step, bool a_pending) {
		if (scheduleTracker.WaitMissing(a_step, a_consumer, frame, a_pending))
			ScheduleViolation(a_step, "was read with its cross-queue wait still pending");
	};
	switch (a_consumer) {
	case Consumer::kOpaqueLighting:
		waitMissing(Step::kTrace, pending.splitSun ? backend.SunWaitPending() : backend.TraceWaitPending());
		waitMissing(Step::kPoint, backend.TraceWaitPending());
		break;
	case Consumer::kDeferredComposite:
		waitMissing(Step::kAO, backend.AOWaitPending());
		break;
	case Consumer::kSsrtSpecular:
		waitMissing(Step::kReflect, backend.ReflectWaitPending());
		break;
	default:
		break;
	}
	scheduleTracker.ConsumerRan(a_consumer, frame);
}

namespace
{
	// (S3.3 C4) The schedule's buckets (ScheduleSteps.h keeps its own enum so the table stays pure) onto the GPU pass timers.
	Util::GpuBucket ToGpuBucket(Schedule::Bucket a_bucket)
	{
		using B = Schedule::Bucket;
		using G = Util::GpuBucket;
		switch (a_bucket) {
		case B::kSunTile:
			return G::RayTracingDenoise;
		case B::kSunFilter:
			return G::RayTracingDenoiseFilter;
		case B::kSunSigma:
			return G::RayTracingSigma;
		case B::kSunCombine:
			return G::RayTracingCombine;
		case B::kSunSync:
			return G::RayTracingSync;
		case B::kPointSync:
			return G::RayTracingSyncPoint;
		case B::kPointMain:
			return G::RayTracingPointDenoise;
		case B::kPointStab:
			return G::RayTracingPointStab;
		case B::kPointFix:
			return G::RayTracingPointFix;
		case B::kRemainder:
			return G::RayTracingPointRemainder;
		case B::kAOFilter:
			return G::RayTracingAO;
		case B::kAOSync:
			return G::RayTracingAOSync;
		case B::kAONormalPrep:
			return G::RayTracingAONormalPrep;
		case B::kReflectSync:
			return G::RayTracingReflectSync;
		case B::kReflectShade:
			return G::RayTracingReflectShade;
		case B::kReflectSmooth:
			return G::RayTracingReflectSmooth;
		case B::kWaterPrep:
			return G::RayTracingWaterPrep;
		case B::kSsrt:
			return G::SSRTReblur;
		case B::kSsgi:
			return G::SSGI;
		case B::kFroxel:
			return G::VolumetricFogNear;
		default:
			return G::Count;
		}
	}
}

void RayTracing::FillScheduleDetail(Util::FrameTrace::RayTracingDetail& a_detail) const
{
	// (S3.3 C4) Per registry entry: the sum of its denoiser buckets that ran (-1 when none did). The timers sample only while F7 records or
	// the GPU table is on screen, as every other bucket column.
	const auto* timers = Util::GpuPassTimers::GetSingleton();
	static_assert(Schedule::kEntryCosts.size() == std::tuple_size_v<decltype(a_detail.dnGpuMs)>);
	for (std::size_t e = 0; e < Schedule::kEntryCosts.size(); ++e) {
		float sum = -1.0f;
		for (const Schedule::Bucket bucket : Schedule::kEntryCosts[e].buckets) {
			if (bucket == Schedule::Bucket::kNone)
				continue;
			const Util::GpuBucket gpu = ToGpuBucket(bucket);
			if (gpu == Util::GpuBucket::Count)
				continue;
			if (const float ms = timers->LastSampleMsIfRan(gpu); ms >= 0.0f)
				sum = std::max(sum, 0.0f) + ms;
		}
		a_detail.dnGpuMs[e] = sum;
	}
}
