#include "RtJobs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace RayTracingRT::Jobs
{
	namespace
	{
		class Pool
		{
		public:
			static Pool& Get()
			{
				static Pool* pool = new Pool();  // never destroyed: its threads live until the process ends (as the 46m read pool)
				return *pool;
			}

			std::uint32_t Run(std::uint32_t a_count, Job a_job, void* a_context)
			{
				if (a_count <= 1 || !Start()) {
					for (std::uint32_t i = 0; i < a_count; ++i)
						a_job(a_context, i);
					return 1;
				}
				std::uint32_t generation = 0;
				{
					std::scoped_lock lock(mutex_);
					generation = ++forkGeneration_;
					job_ = a_job;
					context_ = a_context;
					count_ = a_count;
					done_.store(0, std::memory_order_relaxed);
					helpers_.store(0, std::memory_order_relaxed);
					next_.store(static_cast<std::uint64_t>(generation) << 32, std::memory_order_release);
					++stats_.forkJoins;
				}
				cv_.notify_all();
				std::uint32_t index = 0;
				while (Take(generation, a_count, index)) {
					a_job(a_context, index);
					done_.fetch_add(1, std::memory_order_acq_rel);
				}
				for (std::uint32_t spin = 0; done_.load(std::memory_order_acquire) < a_count; ++spin) {
					if (spin < 4096)
						YieldProcessor();
					else
						SwitchToThread();
				}
				return 1 + helpers_.load(std::memory_order_relaxed);
			}

			std::uint64_t Submit(std::uint64_t a_generation, std::function<void()> a_work)
			{
				if (!a_work || !Start())
					return 0;
				std::uint64_t ticket = 0;
				{
					std::scoped_lock lock(mutex_);
					ticket = ++nextTicket_;
					queue_.push_back(Async{ ticket, a_generation, std::move(a_work) });
					state_[ticket] = State::Queued;
				}
				cv_.notify_one();
				return ticket;
			}

			Status Poll(std::uint64_t a_ticket)
			{
				std::scoped_lock lock(mutex_);
				const auto it = state_.find(a_ticket);
				if (it == state_.end())
					return Status::Finished;
				if (it->second == State::Queued || it->second == State::Running)
					return Status::Pending;
				const Status s = it->second == State::Cancelled ? Status::Cancelled : Status::Finished;
				state_.erase(it);
				return s;
			}

			std::uint32_t Cancel(std::uint64_t a_generation)
			{
				std::scoped_lock lock(mutex_);
				std::uint32_t n = 0;
				std::erase_if(queue_, [&](const Async& a_job) {
					if (a_job.generation >= a_generation)
						return false;
					state_[a_job.ticket] = State::Cancelled;
					++n;
					return true;
				});
				stats_.asyncCancelled += n;
				return n;
			}

			bool Drain(double a_maxMs)
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(static_cast<std::int64_t>(a_maxMs * 1000.0));
				std::unique_lock lock(mutex_);
				return idleCv_.wait_until(lock, deadline, [&] { return queue_.empty() && running_ == 0; });
			}

			Stats GetStats()
			{
				std::scoped_lock lock(mutex_);
				return stats_;
			}

		private:
			enum class State
			{
				Queued,
				Running,
				Finished,
				Cancelled
			};
			struct Async
			{
				std::uint64_t ticket;
				std::uint64_t generation;
				std::function<void()> work;
			};

			bool Take(std::uint32_t a_generation, std::uint32_t a_count, std::uint32_t& o_index)
			{
				std::uint64_t value = next_.load(std::memory_order_acquire);
				for (;;) {
					if (static_cast<std::uint32_t>(value >> 32) != a_generation || static_cast<std::uint32_t>(value) >= a_count)
						return false;
					if (next_.compare_exchange_weak(value, value + 1, std::memory_order_acq_rel)) {
						o_index = static_cast<std::uint32_t>(value);
						return true;
					}
				}
			}

		public:
			bool Start()
			{
				std::scoped_lock lock(startMutex_);
				if (started_)
					return workers_ > 0;
				started_ = true;
				const std::uint32_t want = WorkerCount();
				for (std::uint32_t i = 0; i < want; ++i) {
					try {
						std::thread worker([this] { Worker(); });
						SetThreadPriority(worker.native_handle(), THREAD_PRIORITY_HIGHEST);  // short bursts the render thread waits for (46m)
						SetThreadDescription(worker.native_handle(), L"CS RayTracing jobs");
						worker.detach();
						++workers_;
					} catch (...) {
						break;
					}
				}
				logger::info("[RayTracing] RtJobs: {} worker thread(s) started (wanted {} = clamp(hardware threads {} / 4, 1, 3))", workers_, want, std::thread::hardware_concurrency());
				return workers_ > 0;
			}

		private:
			void Worker()
			{
				std::uint32_t seen = 0;
				for (;;) {
					std::uint32_t generation = 0, count = 0;
					Job job = nullptr;
					void* context = nullptr;
					Async async{};
					bool haveAsync = false;
					{
						std::unique_lock lock(mutex_);
						cv_.wait(lock, [&] { return forkGeneration_ != seen || !queue_.empty(); });
						if (forkGeneration_ != seen) {
							// Fork-join first (the render thread waits for it).
							seen = generation = forkGeneration_;
							job = job_;
							context = context_;
							count = count_;
						} else {
							async = std::move(queue_.front());
							queue_.pop_front();
							state_[async.ticket] = State::Running;
							++running_;
							haveAsync = true;
						}
					}
					if (job) {
						bool took = false;
						std::uint32_t index = 0;
						while (Take(generation, count, index)) {
							if (!took) {
								took = true;
								helpers_.fetch_add(1, std::memory_order_relaxed);
							}
							job(context, index);
							done_.fetch_add(1, std::memory_order_acq_rel);
						}
					}
					if (haveAsync) {
						async.work();
						{
							std::scoped_lock lock(mutex_);
							state_[async.ticket] = State::Finished;
							--running_;
							++stats_.asyncDone;
						}
						idleCv_.notify_all();
					}
				}
			}

			std::mutex startMutex_;
			bool started_ = false;
			std::uint32_t workers_ = 0;

			std::mutex mutex_;
			std::condition_variable cv_, idleCv_;
			// Fork-join (the 46m read pool's state).
			std::uint32_t forkGeneration_ = 0;
			Job job_ = nullptr;
			void* context_ = nullptr;
			std::uint32_t count_ = 0;
			std::atomic<std::uint64_t> next_{ 0 };  // generation << 32 | next item
			std::atomic<std::uint32_t> done_{ 0 };
			std::atomic<std::uint32_t> helpers_{ 0 };
			// Async.
			std::deque<Async> queue_;
			std::unordered_map<std::uint64_t, State> state_;
			std::uint64_t nextTicket_ = 0;
			std::uint32_t running_ = 0;
			Stats stats_;
		};
	}

	std::uint32_t WorkerCount()
	{
		const std::uint32_t hw = std::thread::hardware_concurrency();
		return std::clamp<std::uint32_t>(hw / 4u, 1u, 3u);
	}

	std::uint32_t Run(std::uint32_t a_count, Job a_job, void* a_context) { return Pool::Get().Run(a_count, a_job, a_context); }
	std::uint64_t Submit(std::uint64_t a_generation, std::function<void()> a_work) { return Pool::Get().Submit(a_generation, std::move(a_work)); }
	Status Poll(std::uint64_t a_ticket) { return Pool::Get().Poll(a_ticket); }
	void Start() { Pool::Get().Start(); }
	std::uint32_t Cancel(std::uint64_t a_generation) { return Pool::Get().Cancel(a_generation); }
	bool Drain(double a_maxMs) { return Pool::Get().Drain(a_maxMs); }
	Stats GetStats() { return Pool::Get().GetStats(); }
}
