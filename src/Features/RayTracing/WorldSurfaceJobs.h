#pragma once
// The world surface blocks (WorldSurfaceLayout::BuildBlock) made beside the render thread: a full block of 131072 triangles takes 15 - 30 ms, and cells
// are captured on visible frames too. A BLAS that asks for one is queued for its build as before, but its build waits until the block is there
// (Backend::BuildQueued): a shape is shown once it is built, as ever, so nothing else has to know.
//   - Add: at CreateBlas. The job owns its result and shares the BLAS's geometry, which is a copy of the engine's data and is not written after CreateBlas.
//   - Drop: at ReleaseBlas. A job not begun is not run; one that runs ends into its own slot, which goes away with it. Nothing waits for it.
//   - Destroying the queue (device shut down, ray tracing restarted) drops all that has not begun.
// The jobs run in order on the ray tracer's worker pool (RtJobs), one lane while playing (the other workers stay free for the character reads), every
// worker while nothing is seen. Without workers, or in place (the replay tools, which are built without SKYRIM: the same order on every run), Add makes the
// block itself.

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>

#ifdef _WIN32
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <Windows.h>
#endif

#include "RtJobs.h"
#include "WorldSurfaceLayout.h"

namespace WorldSurfaceLayout
{
	template <class Geometry>
	struct SurfaceJob
	{
		std::shared_ptr<const Geometry> geometry;
		std::vector<std::uint32_t> words;  // empty: no curved triangle
		BlockStats stats;
		std::atomic<bool> done{ false };
		std::atomic<bool> dropped{ false };

		void Make()
		{
			if (!dropped.load(std::memory_order_relaxed)) {
				try {
					words = BuildBlock(geometry->positions, geometry->indices, &stats);
				} catch (const std::bad_alloc&) {
					words = {};  // no records: its triangles start flat
					stats = {};
				}
			}
			geometry.reset();
			done.store(true, std::memory_order_release);
		}
	};

	template <class Geometry>
	class SurfaceQueue
	{
	public:
		using Job = SurfaceJob<Geometry>;

		SurfaceQueue() = default;
		SurfaceQueue(const SurfaceQueue&) = delete;
		SurfaceQueue& operator=(const SurfaceQueue&) = delete;
		~SurfaceQueue() { Clear(); }

		void SetInPlace(bool a_inPlace) { inPlace_ = a_inPlace; }

		/// a_lanes: how many workers may take part (at least one).
		std::shared_ptr<Job> Add(std::shared_ptr<const Geometry> a_geometry, std::uint32_t a_lanes)
		{
			auto job = std::make_shared<Job>();
			job->geometry = std::move(a_geometry);
			if (inPlace_) {
				job->Make();
				return job;
			}
			bool lane = false;
			{
				std::scoped_lock lock(shared_->mutex);
				shared_->jobs.push_back(job);
				if (shared_->lanes < std::max(a_lanes, 1u)) {
					++shared_->lanes;
					lane = true;
				}
			}
			if (lane) {
				if (const auto ticket = RayTracingRT::Jobs::Submit(0, [shared = shared_] { Lane(*shared); }))
					tickets_.push_back(ticket);
				else
					Lane(*shared_);  // no worker: here and now
			}
			return job;
		}

		static void Drop(const std::shared_ptr<Job>& a_job)
		{
			if (a_job)
				a_job->dropped.store(true, std::memory_order_relaxed);
		}

		/// Lets the pool forget the lanes that ended. Once a frame is enough.
		void Tidy()
		{
			std::erase_if(tickets_, [](std::uint64_t a_ticket) { return RayTracingRT::Jobs::Poll(a_ticket) != RayTracingRT::Jobs::Status::Pending; });
		}

		void Clear()
		{
			std::scoped_lock lock(shared_->mutex);
			for (const auto& job : shared_->jobs)
				job->dropped.store(true, std::memory_order_relaxed);
			shared_->jobs.clear();
		}

	private:
		struct Shared
		{
			std::mutex mutex;
			std::deque<std::shared_ptr<Job>> jobs;
			std::uint32_t lanes = 0;
		};
		static void Lane(Shared& io_shared)
		{
#ifdef _WIN32
			// The pool's workers run above normal for the bursts the render thread waits for; nothing waits for this.
			const int priority = GetThreadPriority(GetCurrentThread());
			if (priority > THREAD_PRIORITY_NORMAL)
				SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
#endif
			for (;;) {
				std::shared_ptr<Job> job;
				{
					std::scoped_lock lock(io_shared.mutex);
					if (io_shared.jobs.empty()) {
						--io_shared.lanes;  // under the lock: the next Add starts a new lane
						break;
					}
					job = std::move(io_shared.jobs.front());
					io_shared.jobs.pop_front();
				}
				job->Make();
			}
#ifdef _WIN32
			if (priority > THREAD_PRIORITY_NORMAL)
				SetThreadPriority(GetCurrentThread(), priority);
#endif
		}

		std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
		std::vector<std::uint64_t> tickets_;
#ifdef SKYRIM
		bool inPlace_ = false;
#else
		bool inPlace_ = true;
#endif
	};
}
