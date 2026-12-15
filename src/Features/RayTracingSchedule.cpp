// (S3.3) RT refactor S3.3, the schedule service (spec-s33, s33-definitions): the runtime deadline check of the step table
// (Features/RayTracing/ScheduleSteps.h). Nothing here reorders work: today's order already meets every deadline (the table's
// static_asserts); this counts and reports a step that finished after its consumer, or whose cross-queue wait is missing.
#include "RayTracing.h"

#include "State.h"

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
