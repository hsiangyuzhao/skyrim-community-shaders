// The roll of the ray-traced scene (SceneTable.h). Engine-free: compiled into the plugin and into tools\scene_table_test.
#include "SceneTable.h"

namespace RayTracingSceneTable
{
	void Roll::Hold(Id a_shape, Class a_class, Why a_why)
	{
		if (!a_shape)
			return;
		auto& entry = entries_[a_shape];
		++entry.holders;
		entry.cls = a_class;
		entry.why = a_why == Why::None ? Why::Building : a_why;
		changed_ = true;
	}

	void Roll::Drop(Id a_shape, Why a_left)
	{
		const auto it = entries_.find(a_shape);
		if (it == entries_.end() || it->second.holders <= it->second.tracing) {
			faults_ += a_shape ? 1u : 0u;
			return;
		}
		if (--it->second.holders == 0)
			entries_.erase(it);
		else if (a_left != Why::None)
			it->second.why = a_left;
		changed_ = true;
	}

	void Roll::Trace(Id a_shape, std::uint8_t a_also)
	{
		const auto it = entries_.find(a_shape);
		if (it == entries_.end() || it->second.holders <= it->second.tracing) {
			++faults_;
			return;
		}
		traced_ += it->second.tracing++ == 0 ? 1u : 0u;
		it->second.also = it->second.tracing == 1 ? a_also : static_cast<std::uint8_t>(it->second.also | a_also);
		changed_ = true;
	}

	void Roll::Untrace(Id a_shape, Why a_why)
	{
		const auto it = entries_.find(a_shape);
		if (it == entries_.end() || it->second.tracing == 0) {
			++faults_;
			return;
		}
		traced_ -= --it->second.tracing == 0 ? 1u : 0u;
		it->second.why = a_why == Why::None ? Why::Building : a_why;
		changed_ = true;
	}

	void Roll::Set(Id a_shape, Why a_why)
	{
		const auto it = entries_.find(a_shape);
		if (it == entries_.end() || a_why == Why::None) {
			++faults_;
			return;
		}
		// A chunk that still has the shape speaks for it (its shadow is there) until it lets go of it, whatever the shape's other holders wait for.
		if (it->second.why == a_why || (it->second.why == Why::HiddenInChunk && it->second.holders > 1))
			return;
		it->second.why = a_why;
		changed_ = true;
	}

	Standing Roll::Find(Id a_shape) const
	{
		const auto it = entries_.find(a_shape);
		return it != entries_.end() ? NowOf(it->second) : Standing{};
	}

	std::uint32_t Roll::Tracing(Id a_shape) const
	{
		const auto it = entries_.find(a_shape);
		return it != entries_.end() ? it->second.tracing : 0u;
	}

	void Roll::SetLampCutouts(bool a_on)
	{
		changed_ = changed_ || a_on != lampCutouts_;
		lampCutouts_ = a_on;
	}

	void Roll::Publish(std::uint32_t a_frame)
	{
		auto view = std::make_shared<View>();
		if (changed_) {
			auto standings = std::make_shared<View::Map>();
			standings->reserve(entries_.size());
			for (const auto& [shape, entry] : entries_)
				standings->emplace(shape, NowOf(entry));
			view->standings_ = std::move(standings);
			changed_ = false;
		} else
			view->standings_ = current_.load(std::memory_order_relaxed)->standings_;
		view->frame_ = a_frame;
		current_.store(std::move(view), std::memory_order_release);
	}

	Roll& TheRoll()
	{
		// Never destroyed: worker threads may still read a view while the process ends.
		static Roll* roll = new Roll();
		return *roll;
	}
}
