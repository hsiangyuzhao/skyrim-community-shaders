#pragma once

// (S1.4a C3, specs/spec-s14.md §6 S1.4a) Sub-lap timing of the capture work (F7 rt_gather_* / rt_chcap_*): which part of a capture the
// calling thread is in. Timing only (QPC reads); nothing here changes what runs.
//   Read    the engine reads (scene-graph traversal, CPU copies of vertices / indices, property facts) -- the default part of a session
//   Process our own work on copies (placement, classification, chunk / skin layout)
//   Commit  hand-off to the Backend (BLAS / skin shape creation, materials, alpha textures and infos, releases)
// A Session (the capture loop of Scene::Update / Characters::Update) collects; Scopes switch the part for their lifetime and nest (a Commit
// inside a Process scope counts as Commit). Outside a Session a Scope is one thread-local read.

#include <cstdint>  // QueryPerformanceCounter: Windows.h through the forced PCH (plugin and screplay)

namespace RayTracingRT::Laps
{
	enum Part : int
	{
		Read = 0,
		Process = 1,
		Commit = 2,
		Count = 3
	};

	struct State
	{
		std::int64_t ticks[Count]{};
		int part = Read;
		std::int64_t since = 0;
	};

	inline thread_local State* t_state = nullptr;

	inline std::int64_t Now()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart;
	}

	/// Collects into a_state (not reset: the caller sums several sessions per frame) while alive. Not nested.
	class Session
	{
	public:
		explicit Session(State& a_state) :
			state_(a_state)
		{
			state_.part = Read;
			state_.since = Now();
			t_state = &state_;
		}
		~Session() { End(); }
		/// Stops collecting (the destructor then does nothing).
		void End()
		{
			if (ended_)
				return;
			ended_ = true;
			state_.ticks[state_.part] += Now() - state_.since;
			t_state = nullptr;
		}
		Session(const Session&) = delete;
		Session& operator=(const Session&) = delete;

	private:
		State& state_;
		bool ended_ = false;
	};

	/// Switches the current part to a_part for its lifetime (restored after).
	class Scope
	{
	public:
		explicit Scope(Part a_part) :
			state_(t_state)
		{
			if (!state_)
				return;
			const std::int64_t now = Now();
			state_->ticks[state_->part] += now - state_->since;
			previous_ = state_->part;
			state_->part = a_part;
			state_->since = now;
		}
		~Scope()
		{
			if (!state_)
				return;
			const std::int64_t now = Now();
			state_->ticks[state_->part] += now - state_->since;
			state_->part = previous_;
			state_->since = now;
		}
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		State* state_;
		int previous_ = Read;
	};

	/// Milliseconds of a part.
	inline float Ms(const State& a_state, Part a_part)
	{
		static const double perTick = [] {
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			return 1000.0 / static_cast<double>(f.QuadPart);
		}();
		return static_cast<float>(static_cast<double>(a_state.ticks[a_part]) * perTick);
	}
}
