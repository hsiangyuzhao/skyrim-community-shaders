#pragma once
// The world surface blocks (WorldSurfaceLayout::BuildBlock) made beside the render thread: a full block of 131072 triangles takes 15 - 30 ms, and cells
// are captured on visible frames too. A BLAS that asks for one is queued for its build as before, but its build waits until the block is there
// (Backend::BuildQueued): a shape is shown once it is built, as ever, so nothing else has to know.
//   - Add: at CreateBlas. The job owns its result and shares the BLAS's geometry, which is a copy of the engine's data and is not written after CreateBlas.
//   - Drop: at ReleaseBlas. A job not begun is not run; one that runs ends into its own slot, which goes away with it. Nothing waits for it.
//   - Clear (device shut down, ray tracing restarted) drops all that has not begun.
//   - Abandon: at process exit, where a worker may have been ended while it held the lock. The lock is not taken again.
// Under the lock only list nodes change hands (nothing is made or freed there), and a worker holds it at its own, higher priority.
// The jobs run in order on the ray tracer's worker pool (RtJobs), one lane while playing (the other workers stay free for the character reads), every
// worker while nothing is seen. Without workers, or in place (the replay tools, which are built without SKYRIM: the same order on every run), Add makes the
// block itself.

#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <tuple>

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

		void Make() noexcept
		{
			if (!dropped.load(std::memory_order_relaxed)) {
				try {
					words = BuildBlock(geometry->positions, geometry->indices, &stats);
				} catch (...) {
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
			if (inPlace_ || !shared_) {
				job->Make();
				return job;
			}
			std::list<std::shared_ptr<Job>> node{ job };
			bool lane = false;
			{
				std::scoped_lock lock(shared_->mutex);
				shared_->jobs.splice(shared_->jobs.end(), node);
				if (shared_->lanes < std::max(a_lanes, 1u)) {
					++shared_->lanes;
					lane = true;
				}
			}
			if (lane) {
				std::uint64_t ticket = 0;
				try {
					tickets_.reserve(tickets_.size() + 1);
					ticket = RayTracingRT::Jobs::Submit(0, [shared = shared_] { Lane(*shared); });
				} catch (...) {
				}
				if (ticket)
					tickets_.push_back(ticket);
				else
					Lane(*shared_);  // no worker: here and now (and the lane is given back)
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
			if (!shared_)
				return;
			std::list<std::shared_ptr<Job>> gone;
			{
				std::scoped_lock lock(shared_->mutex);
				gone.swap(shared_->jobs);
			}
			for (const auto& job : gone)
				job->dropped.store(true, std::memory_order_relaxed);
		}

		/// Process exit: the workers may be gone already, one of them with the lock. What they share is never freed.
		void Abandon()
		{
			if (shared_)
				std::ignore = new std::shared_ptr<Shared>(std::move(shared_));
			shared_ = nullptr;
			tickets_.clear();
		}

	private:
		struct Shared
		{
			std::mutex mutex;
			std::list<std::shared_ptr<Job>> jobs;
			std::uint32_t lanes = 0;
		};
		/// The pool's workers run above normal, for the bursts the render thread waits for. Nothing waits for a block.
		struct NormalPriority
		{
#ifdef _WIN32
			const int before = GetThreadPriority(GetCurrentThread());
			NormalPriority()
			{
				if (before > THREAD_PRIORITY_NORMAL)
					SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
			}
			~NormalPriority()
			{
				if (before > THREAD_PRIORITY_NORMAL)
					SetThreadPriority(GetCurrentThread(), before);
			}
#endif
		};
		static void Lane(Shared& io_shared) noexcept
		{
			// The lane is given back in the same hold of the lock that finds the queue empty, so an Add either is seen here or starts a lane itself. There is
			// no other way out: Make throws nothing.
			for (;;) {
				std::list<std::shared_ptr<Job>> job;
				{
					std::scoped_lock lock(io_shared.mutex);
					if (io_shared.jobs.empty()) {
						--io_shared.lanes;
						return;
					}
					job.splice(job.end(), io_shared.jobs, io_shared.jobs.begin());
				}
				const NormalPriority priority;
				job.front()->Make();
				job.clear();
			}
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
