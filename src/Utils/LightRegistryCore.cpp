#include "LightRegistryCore.h"

// (S2.1) The identity table (LightRegistryCore.h). Pure: compiled by the plugin and by tools\screplay (selftest-lights).

namespace LightRegistryCore
{
	void IdentityTable::Observe(std::uint32_t a_frame, double a_seconds, const std::vector<ListItem>& a_list, const std::function<bool(const void*)>& a_held)
	{
		const bool consecutive = lastFrame_ != 0 && lastFrame_ + 1u == a_frame;
		const std::uint32_t prevCount = static_cast<std::uint32_t>(currentToPrev_.size());
		currentToPrev_.clear();
		prevToCurrent_.assign(prevCount, UINT32_MAX);
		carried_ = fresh_ = 0;
		for (const auto& item : a_list) {
			if (!item.light)
				continue;
			auto [it, inserted] = entries_.try_emplace(item.light);
			auto& e = it->second;
			if (inserted) {
				e.serial = nextSerial_++;
				if (nextSerial_ == 0)
					nextSerial_ = kFirstListedSerial;
				e.firstFrame = a_frame;
				e.niLight = item.niLight;
				++fresh_;
			} else if (item.niLight && item.niLight != e.niLight) {
				// Another light at this address (the rule LLF's A2 and RT's History apply: another NiLight). A null NiLight is ignored: neither
				// consumer looks at a light without one, so it must not split the identity of the light before and after it.
				const bool hadOne = e.niLight != nullptr;
				e.niLight = item.niLight;
				if (hadOne) {
					e.serial = nextSerial_++;
					if (nextSerial_ == 0)
						nextSerial_ = kFirstListedSerial;
					e.firstFrame = a_frame;
					++fresh_;
				}
			}
			if (item.niLight)
				e.owner = item.owner;
			if (e.listedFrame == a_frame)
				continue;  // a duplicate (in both engine lists): indexed at its first occurrence
			e.prevIndex = (consecutive && e.listedFrame == lastFrame_) ? e.index : UINT32_MAX;
			e.index = static_cast<std::uint32_t>(currentToPrev_.size());
			e.prevListedFrame = e.listedFrame;
			e.listedFrame = a_frame;
			e.listedSeconds = a_seconds;
			currentToPrev_.push_back(e.prevIndex);
			if (e.prevIndex != UINT32_MAX) {
				if (e.prevIndex < prevToCurrent_.size())
					prevToCurrent_[e.prevIndex] = e.index;
				++carried_;
			}
		}
		lastFrame_ = a_frame;
		// Entries not listed this frame have no current index.
		if (a_frame - lastTrim_ >= 64u) {
			lastTrim_ = a_frame;
			for (auto it = entries_.begin(); it != entries_.end();) {
				auto& e = it->second;
				if (a_frame - e.listedFrame > kTrimFrames && a_seconds - e.listedSeconds > kTrimSeconds && !(a_held && a_held(it->first))) {
					it = entries_.erase(it);
					continue;
				}
				++it;
			}
		}
		for (auto& [light, e] : entries_)
			if (e.listedFrame != a_frame)
				e.index = UINT32_MAX;
	}

	const IdentityEntry* IdentityTable::Find(const void* a_light) const
	{
		const auto it = entries_.find(a_light);
		return it == entries_.end() ? nullptr : &it->second;
	}

	std::uint32_t IdentityTable::SerialOf(const void* a_light) const
	{
		const auto* e = Find(a_light);
		return e ? e->serial : 0u;
	}

	void IdentityTable::Clear()
	{
		entries_.clear();
		prevToCurrent_.clear();
		currentToPrev_.clear();
		lastFrame_ = 0;
		carried_ = fresh_ = 0;
	}
}
