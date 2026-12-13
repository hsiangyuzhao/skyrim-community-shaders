#pragma once

// (S1.4a C1, specs/spec-s14.md §2.2) RtJobs: the ray tracer's CPU worker pool, the character read pool (46m) generalised.
//   - Fork-join (Run): a_job(a_context, i) for every i < a_count on the workers and the calling thread; returns once all are done (the
//     46m contract: the caller takes part, then waits only for items a worker is still working on).
//   - Frame-tagged async jobs (Submit): run on the workers beside the calling thread. Each job carries a generation; Poll() reports it;
//     Cancel(g) drops queued jobs of generations below g; Drain() waits (bounded) for running ones. A job owns its input and writes only
//     its own result slot, which the submitter keeps alive until Poll() is not Pending (or until Cancel + Drain).
// No engine data may be touched by a job (workers run beside the render thread): inputs are copies made by the submitter.
// Workers = clamp(hardware_concurrency / 4, 1, 3) (coordinator 2026-12-14, spec-s14 §7.3), an internal constant logged on start.
// The pool lives until the process ends (as the 46m read pool); no engine include, so screplay compiles it for selftest-jobs.

#include <cstdint>
#include <functional>

namespace RayTracingRT::Jobs
{
	using Job = void (*)(void*, std::uint32_t);

	/// The worker count (without the calling thread): clamp(hardware_concurrency / 4, 1, 3).
	std::uint32_t WorkerCount();
	/// Starts the workers now (plugin start: logs the count); Run / Submit start them on first use otherwise.
	void Start();

	/// Fork-join: a_job(a_context, i) for every i < a_count; returns once all are done. Returns the lanes that took part (1 = the caller alone).
	std::uint32_t Run(std::uint32_t a_count, Job a_job, void* a_context);

	/// Async: queues a_work under a_generation; returns its ticket (0 = not queued: run it yourself).
	std::uint64_t Submit(std::uint64_t a_generation, std::function<void()> a_work);
	enum class Status
	{
		Pending,   // queued or running
		Finished,  // ran to the end (its result slot is written)
		Cancelled  // dropped before it ran (its result slot is untouched)
	};
	/// The ticket's state. The first Finished / Cancelled answer forgets the ticket (poll each ticket until it is not Pending, once);
	/// an unknown ticket answers Finished.
	Status Poll(std::uint64_t a_ticket);
	/// Drops every queued (not yet running) job with a generation below a_generation; returns how many.
	std::uint32_t Cancel(std::uint64_t a_generation);
	/// Waits until no async job is queued or running, at most a_maxMs; false on timeout.
	bool Drain(double a_maxMs);

	/// Counters for the log / selftest.
	struct Stats
	{
		std::uint64_t forkJoins = 0, asyncDone = 0, asyncCancelled = 0;
	};
	Stats GetStats();
}
