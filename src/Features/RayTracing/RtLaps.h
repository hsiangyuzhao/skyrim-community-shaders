#pragma once

// (S1.4a C3, specs/spec-s14.md §6 S1.4a; definitions fixed by review-s14a SF2 to the §8 cut line) Sub-lap timing of the capture work (F7
// rt_gather_* / rt_chcap_*): which part of a capture the calling thread is in. Timing only (QPC reads); nothing here changes what runs.
//   Process  exactly the work S1.4b / S1.4c would move to a job: cells: PlaceVertices' placement, AppendPlaced, the chunk close (FlushStaged /
//            CloseChunk) without its BLAS creation; characters: CharacterCore::CaptureSkin without its Backend calls
//   Commit   what stays on the render thread after the job: every Backend entry point (RecScope), NewRecord, the cell's lists, IndexGeometry,
//            AddRecord, cut-out shapes inside cells (they stay synchronous, their engine reads excepted), character hair twins
//   Read     the rest of the session: the engine reads (traversal, ReadMesh with MeshLayout / MeshFinish, the world transform and bound,
//            two-sided / colour / material / alpha facts, character facts) and the loop bookkeeping between them (it stays too)
// The gather session spans exactly rt_gather, the character session exactly rt_ch_capture: read + process + commit = the column.
// Scopes switch the part for their lifetime and nest (a Commit inside a Process scope counts as Commit). Outside a session a Scope is one
// thread-local read.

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
