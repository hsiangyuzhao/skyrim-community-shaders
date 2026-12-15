// (S3.1b C10, tools\screfrender\s31b-definitions.md B2) The Selector's state blob: the writer (moved unchanged from SnapshotParts.cpp so that
// tools\screplay links it without the snapshot code) and its reader, LoadStateBlob. v3 appends history2 (registrySerial) and order (the
// unordered maps' bucket counts and iteration orders).
#include "PointLights.h"
#include "SnapshotIO.h"

#include <algorithm>
#include <cstring>
#include <format>

using json = nlohmann::json;

namespace RayTracingPointLights
{
	namespace
	{
		struct Blob
		{
			std::vector<std::uint8_t>& out;
			template <class T>
			void Pod(const T& a_value)
			{
				static_assert(std::is_trivially_copyable_v<T>);
				const auto* p = reinterpret_cast<const std::uint8_t*>(&a_value);
				out.insert(out.end(), p, p + sizeof(T));
			}
			void Ptr(const void* a_pointer) { Pod(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_pointer))); }
			void Tag(const char* a_tag, std::uint64_t a_count)
			{
				char tag[8]{};
				std::memcpy(tag, a_tag, std::min<std::size_t>(std::strlen(a_tag), 8));
				Pod(tag);
				Pod(a_count);
			}
		};
	}

	void Selector::StateBlob(std::vector<std::uint8_t>& o_blob, json& o_layout, bool a_order) const
	{
		// (S3.1b B8.N8) A member added to Slot, History or GroupMemory must be written here and read back in LoadStateBlob (below): update both,
		// then these sizes.
		static_assert(sizeof(Slot) == 336, "Slot changed: update StateBlob and LoadStateBlob, then this size");
		static_assert(sizeof(History) == 440, "History changed: update StateBlob and LoadStateBlob, then this size");
		static_assert(sizeof(GroupMemory) == 56, "GroupMemory changed: update StateBlob and LoadStateBlob, then this size");
		// (54c) Every member that carries state from one selection to the next, in a fixed order; unordered maps sorted by key so two equal states
		// give equal bytes (the future "warm-up to steady state" check compares these blobs). Pointers are identities in the recording process.
		o_blob.clear();
		Blob b{ o_blob };
		json sections = json::array();
		auto mark = [&](const char* a_name, std::uint64_t a_count, std::size_t a_recordBytes, const char* a_fields) {
			sections.push_back(json{ { "name", a_name }, { "offset", o_blob.size() }, { "count", a_count }, { "recordBytes", a_recordBytes }, { "fields", a_fields } });
			b.Tag(a_name, a_count);
		};
		mark("slots", kMaxSources, 0,
			"per slot: live u8, pos 3xf64, freedFrame u32, kind u8, strength f32, fading u8, noFade u8, groupId u32, frozen GpuSource (64 B), frozenCamera 3xf64, "
			"frozenFill u8, frozenEmitter u8, tags count u64 + (light ptr u64, tag u32, serial u32) each, fresh u8, inherit u8, glideFrom / shown / moved 3xf64 each, "
			"carrier u8, carrierTarget u32, holders u32, fadeOut u8, sent f32, gen u32, frozenBoxed u8, frozenBoxLo / Hi 3xf64");
		for (const auto& s : slots_) {
			b.Pod<std::uint8_t>(s.live);
			b.Pod(s.pos);
			b.Pod(s.freedFrame);
			b.Pod(s.kind);
			b.Pod(s.strength);
			b.Pod<std::uint8_t>(s.fading);
			b.Pod<std::uint8_t>(s.noFade);
			b.Pod(s.groupId);
			b.Pod(s.frozen);
			b.Pod(s.frozenCamera);
			b.Pod(s.frozenFill);
			b.Pod<std::uint8_t>(s.frozenEmitter);
			b.Pod<std::uint64_t>(s.tags.size());
			for (const auto& t : s.tags) {
				b.Ptr(t.light);
				b.Pod(t.tag);
				b.Pod(t.serial);
			}
			b.Pod<std::uint8_t>(s.fresh);
			b.Pod<std::uint8_t>(s.inherit);
			b.Pod(s.glideFrom);
			b.Pod(s.shown);
			b.Pod(s.moved);
			b.Pod<std::uint8_t>(s.carrier);
			b.Pod(s.carrierTarget);
			b.Pod(s.holders);
			b.Pod<std::uint8_t>(s.fadeOut);
			b.Pod(s.sent);
			b.Pod(s.gen);
			b.Pod<std::uint8_t>(s.frozenBoxed);
			b.Pod(s.frozenBoxLo);
			b.Pod(s.frozenBoxHi);
		}
		mark("motion", kMaxSources, 1, "per slot u8");
		b.Pod(motion_);
		mark("beams", kMaxSources, 8, "per slot: window beam light ptr u64");
		for (const auto* l : slotBeams_)
			b.Ptr(l);
		mark("tags", tags_.size(), 12, "light ptr u64, tag u32 (sorted by pointer)");
		for (const auto& [l, t] : tags_) {
			b.Ptr(l);
			b.Pod(t);
		}
		// (54c review) Field by field (no padding bytes in the blob: equal states give equal bytes); bools u8, pointers u64.
		auto history1 = [&](const History& h) {
			b.Ptr(h.niLight);
			b.Pod(h.seen);
			b.Pod(h.intensity);
			b.Pod(h.radius);
			b.Pod(h.frame);
			b.Pod<std::uint8_t>(h.tagged ? 1 : 0);
			b.Pod(h.peakRadius);
			b.Pod(h.peakIntensity);
			b.Pod(h.peakClock);
			b.Pod(h.peakUpdated);
			b.Pod<std::uint8_t>(h.steadyValid ? 1 : 0);
			b.Pod<std::uint8_t>(h.steadyParent ? 1 : 0);
			b.Pod(h.steadyFrame);
			b.Pod(h.steady);
			b.Pod(h.groupId);
			b.Pod(h.groupFrame);
			b.Ptr(h.anchor);
			b.Pod(h.anchorFrame);
			b.Pod(h.aim);
			b.Pod(h.aimFrame);
			b.Ptr(h.fillAnchor);
			b.Pod(h.fillAnchorFrame);
			b.Pod(h.fillEmitter);
			b.Pod(h.fillEmitterFrame);
			b.Ptr(h.giveFire[0]);
			b.Ptr(h.giveFire[1]);
			b.Pod(h.giveW);
			b.Pod(h.giveFrame);
			b.Pod(h.giveEff);
			b.Pod(h.giveEffDisc);
			b.Pod(h.giveShown);
			b.Pod(h.giveEffSlot);
			b.Pod(h.giveEffGen);
			b.Pod(h.giveEffFrame);
			b.Pod(h.giveJoinSlot);
			b.Pod(h.giveJoinGen);
			b.Ptr(h.giveRecent[0]);
			b.Ptr(h.giveRecent[1]);
			b.Pod(h.giveRecentClock);
			b.Pod(h.prevSeen);
			b.Pod(h.farLevel);
			b.Pod(h.shown);
			b.Pod(h.shownFrame);
			b.Pod(h.shownPos);
			b.Pod(h.serial);
			b.Pod(h.lastPos);
			b.Pod<std::uint8_t>(h.lastPosValid ? 1 : 0);
			b.Pod(h.readSlot);
			b.Pod(h.readFrame);
			b.Pod(h.readGen);
			b.Pod(h.prevPos);
			b.Pod(h.prevPosFrame);
			b.Pod(h.shownClock);
			b.Pod(h.candFrame);
			b.Pod(h.candGroup);
			b.Pod<std::uint8_t>(h.fadeEligible ? 1 : 0);
			b.Pod(h.lastTag);
			b.Pod(h.windowStrong);
		};
		std::vector<std::pair<std::uintptr_t, const History*>> history;
		history.reserve(history_.size());
		for (const auto& [l, h] : history_)
			history.emplace_back(reinterpret_cast<std::uintptr_t>(l), &h);
		std::sort(history.begin(), history.end(), [](const auto& a, const auto& c) { return a.first < c.first; });
		mark("history", history.size(), 0,
			"light ptr u64, then Selector::History field by field in this order (arrays whole, natural sizes): niLight ptr, seen, intensity, radius, frame, tagged u8, peakRadius, peakIntensity, peakClock, peakUpdated, steadyValid u8, steadyParent u8, steadyFrame, steady, groupId, groupFrame, anchor ptr, anchorFrame, aim, aimFrame, fillAnchor ptr, fillAnchorFrame, fillEmitter, fillEmitterFrame, giveFire 2xptr, giveW, giveFrame, giveEff, giveEffDisc, giveShown, giveEffSlot, giveEffGen, giveEffFrame, giveJoinSlot, giveJoinGen, giveRecent 2xptr, giveRecentClock, prevSeen, farLevel, shown, shownFrame, shownPos, serial, lastPos, lastPosValid u8, readSlot, readFrame, readGen, prevPos, prevPosFrame, shownClock, candFrame, candGroup, fadeEligible u8, lastTag, windowStrong");
		for (const auto& [l, h] : history) {
			b.Pod<std::uint64_t>(l);
			history1(*h);
		}
		std::vector<std::pair<std::uint32_t, const GroupMemory*>> groups;
		for (const auto& [id, g] : groupMemory_)
			groups.emplace_back(id, &g);
		std::sort(groups.begin(), groups.end(), [](const auto& a, const auto& c) { return a.first < c.first; });
		mark("groups", groups.size(), 58, "group id u32, centre 3xf64, representative ptr u64, slot u32, frame u32, owner u32, kind u8, fill u8, capClock f64");
		for (const auto& [id, g] : groups) {
			b.Pod(id);
			b.Pod(g->centre);
			b.Ptr(g->representative);
			b.Pod(g->slot);
			b.Pod(g->frame);
			b.Pod(g->owner);
			b.Pod(g->kind);
			b.Pod<std::uint8_t>(g->fill ? 1 : 0);
			b.Pod(g->capClock);
		}
		mark("fill", kMaxSources, 1, "per slot emitter fill u8");
		b.Pod(fillEmitter_);
		mark("clocks", 1, 0, "lastSelectQpc i64, clock f64, frameClock 4096 x (frame u32, pad, clock f64), nextGroupId u32, nextSerial u32, nextSlotGen u32");
		b.Pod(lastSelectQpc_);
		b.Pod(clock_);
		for (const auto& [frame, clock] : frameClock_) {
			b.Pod(frame);
			b.Pod<std::uint32_t>(0);
			b.Pod(clock);
		}
		b.Pod(nextGroupId_);
		b.Pod(nextSerial_);
		b.Pod(nextSlotGen_);
		std::vector<std::pair<std::pair<std::uintptr_t, std::uintptr_t>, const PairEntry*>> pairs;
		for (const auto& [k, e] : pairs_)
			pairs.push_back({ { reinterpret_cast<std::uintptr_t>(k.a), reinterpret_cast<std::uintptr_t>(k.b) }, &e });
		std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& c) { return a.first < c.first; });
		mark("pairs", pairs.size(), 93, "light a ptr u64, light b ptr u64, pa 3xf64, pb 3xf64, state u8, token u32, requestClock f64, resultClock f64, usedClock f64 (sorted by key)");
		for (const auto& [k, e] : pairs) {
			b.Pod<std::uint64_t>(k.first);
			b.Pod<std::uint64_t>(k.second);
			b.Pod(e->pa);
			b.Pod(e->pb);
			b.Pod(e->state);
			b.Pod(e->token);
			b.Pod(e->requestClock);
			b.Pod(e->resultClock);
			b.Pod(e->usedClock);
		}
		std::vector<std::pair<std::uint32_t, PairKey>> tokens(pairTokens_.begin(), pairTokens_.end());
		std::sort(tokens.begin(), tokens.end(), [](const auto& a, const auto& c) { return a.first < c.first; });
		mark("tokens", tokens.size(), 20, "token u32, light a ptr u64, light b ptr u64 (sorted by token)");
		for (const auto& [t, k] : tokens) {
			b.Pod(t);
			b.Ptr(k.a);
			b.Ptr(k.b);
		}
		mark("requests", pairRequests_.size(), 60, "token u32, pa 3xf64, pb 3xf64, ca f32, cb f32 (in order)");
		for (const auto& r : pairRequests_) {
			b.Pod(r.token);
			b.Pod(r.pa);
			b.Pod(r.pb);
			b.Pod(r.ca);
			b.Pod(r.cb);
		}
		mark("pairmisc", 1, 0, "nextPairToken u32, pairSceneKey u64, pairCamera 3xf64");
		b.Pod(nextPairToken_);
		b.Pod(pairSceneKey_);
		b.Pod(pairCamera_);
		mark("decision", decisions_.size(), 10, "light ptr u64, decision u16 (sorted by pointer)");
		for (const auto& [l, d] : decisions_) {
			b.Ptr(l);
			b.Pod(d);
		}
		mark("misc", 1, 0, "emitterSlots u64, published u8");
		b.Pod(emitterSlots_);
		b.Pod<std::uint8_t>(published_);
		// (S3.1b C10, s31b-definitions B2) v3, appended (the v2 sections above are unchanged): history2 and order.
		mark("history2", history.size(), 4, "registrySerial u32 per history entry, in the history section's order");
		for (const auto& [l, h] : history)
			b.Pod(h->registrySerial);
		// (S3.1b B8.N7) a_order false: without the order section (a warm-state comparison of equal states).
		if (a_order) {
			mark("order", 1, 0,
				"history_ bucket_count u64, size u64, light ptr u64 each (iteration order); groupMemory_ bucket_count u64, size u64, group id u32 each (iteration "
				"order); pairs_ bucket_count u64, size u64; pairTokens_ bucket_count u64, size u64");
			b.Pod<std::uint64_t>(history_.bucket_count());
			b.Pod<std::uint64_t>(history_.size());
			for (const auto& [l, h] : history_)
				b.Ptr(l);
			b.Pod<std::uint64_t>(groupMemory_.bucket_count());
			b.Pod<std::uint64_t>(groupMemory_.size());
			for (const auto& [id, g] : groupMemory_)
				b.Pod(id);
			b.Pod<std::uint64_t>(pairs_.bucket_count());
			b.Pod<std::uint64_t>(pairs_.size());
			b.Pod<std::uint64_t>(pairTokens_.bucket_count());
			b.Pod<std::uint64_t>(pairTokens_.size());
		}
		o_layout = json{ { "format", "Selector state blob v3 (S3.1b: v2 + history2 + order; 54c review: every record field by field, no padding): sections, each an 8-byte tag + u64 count, then the records" }, { "bytes", o_blob.size() },
			{ "fnv1a64", SnapshotIO::Hex(SnapshotIO::Hash(o_blob.data(), o_blob.size())) }, { "sections", sections },
			{ "notInBlob", "the per-frame outputs rebuilt each selection (maskEntries, reach, slotLabels, stats): not carried to the next frame" } };
	}
	namespace
	{
		/// LoadStateBlob's cursor: the writer's Blob read back (bounds checked; the first overrun sets ok = false and reads zeros).
		struct BlobReader
		{
			const std::uint8_t* p;
			const std::uint8_t* end;
			bool ok = true;
			template <class T>
			void Pod(T& o_value)
			{
				static_assert(std::is_trivially_copyable_v<T>);
				if (!ok || static_cast<std::size_t>(end - p) < sizeof(T)) {
					ok = false;
					std::memset(&o_value, 0, sizeof(T));
					return;
				}
				std::memcpy(&o_value, p, sizeof(T));
				p += sizeof(T);
			}
			template <class T>
			T Get()
			{
				T v{};
				Pod(v);
				return v;
			}
			bool Bool() { return Get<std::uint8_t>() != 0; }
			template <class P>
			void Ptr(P*& o_pointer)
			{
				o_pointer = reinterpret_cast<P*>(static_cast<std::uintptr_t>(Get<std::uint64_t>()));
			}
			/// The next section's tag: its count when it is a_name; false (cursor unchanged) otherwise.
			bool Section(const char* a_name, std::uint64_t& o_count)
			{
				if (!ok || static_cast<std::size_t>(end - p) < 16)
					return false;
				char tag[8]{};
				std::memcpy(tag, a_name, std::min<std::size_t>(std::strlen(a_name), 8));
				if (std::memcmp(tag, p, 8) != 0)
					return false;
				p += 8;
				o_count = Get<std::uint64_t>();
				return ok;
			}
		};
	}

	bool Selector::LoadStateBlob(const std::uint8_t* a_data, std::size_t a_size, std::string& o_error, bool* o_orderReproduced)
	{
		// (S3.1b C10, s31b-definitions B2) Every section of StateBlob read back in the writer's order and field order. The unordered maps are
		// rebuilt with the recorded bucket count and iteration order, and that order is proved (o_orderReproduced); a v2 blob (no history2 /
		// order) loads with registrySerial 0 and pointer order, not proved.
		Clear();
		if (o_orderReproduced)
			*o_orderReproduced = false;
		BlobReader r{ a_data, a_data + a_size };
		std::uint64_t n = 0;
		auto need = [&](const char* a_name, std::uint64_t& o_count) {
			if (!r.Section(a_name, o_count)) {
				o_error = std::format("state blob: section {} missing or truncated at byte {}", a_name, r.p - a_data);
				return false;
			}
			return true;
		};
		if (!need("slots", n) || n != kMaxSources)
			return o_error.empty() ? (o_error = "state blob: slots count", false) : false;
		for (auto& s : slots_) {
			s.live = r.Bool();
			r.Pod(s.pos);
			r.Pod(s.freedFrame);
			r.Pod(s.kind);
			r.Pod(s.strength);
			s.fading = r.Bool();
			s.noFade = r.Bool();
			r.Pod(s.groupId);
			r.Pod(s.frozen);
			r.Pod(s.frozenCamera);
			r.Pod(s.frozenFill);
			s.frozenEmitter = r.Bool();
			const auto tagCount = r.Get<std::uint64_t>();
			s.tags.clear();
			for (std::uint64_t i = 0; r.ok && i < tagCount; ++i) {
				Slot::KeptTag t{};
				r.Ptr(t.light);
				r.Pod(t.tag);
				r.Pod(t.serial);
				s.tags.push_back(t);
			}
			s.fresh = r.Bool();
			s.inherit = r.Bool();
			r.Pod(s.glideFrom);
			r.Pod(s.shown);
			r.Pod(s.moved);
			s.carrier = r.Bool();
			r.Pod(s.carrierTarget);
			r.Pod(s.holders);
			s.fadeOut = r.Bool();
			r.Pod(s.sent);
			r.Pod(s.gen);
			s.frozenBoxed = r.Bool();
			r.Pod(s.frozenBoxLo);
			r.Pod(s.frozenBoxHi);
		}
		if (!need("motion", n))
			return false;
		r.Pod(motion_);
		if (!need("beams", n))
			return false;
		for (auto& l : slotBeams_)
			r.Ptr(l);
		if (!need("tags", n))
			return false;
		tags_.resize(static_cast<std::size_t>(r.ok ? n : 0));
		for (auto& [l, t] : tags_) {
			r.Ptr(l);
			r.Pod(t);
		}
		if (!need("history", n))
			return false;
		std::vector<std::pair<const RE::BSLight*, History>> history(static_cast<std::size_t>(r.ok ? n : 0));
		for (auto& [l, h] : history) {
			r.Ptr(l);
			r.Ptr(h.niLight);
			r.Pod(h.seen);
			r.Pod(h.intensity);
			r.Pod(h.radius);
			r.Pod(h.frame);
			h.tagged = r.Bool();
			r.Pod(h.peakRadius);
			r.Pod(h.peakIntensity);
			r.Pod(h.peakClock);
			r.Pod(h.peakUpdated);
			h.steadyValid = r.Bool();
			h.steadyParent = r.Bool();
			r.Pod(h.steadyFrame);
			r.Pod(h.steady);
			r.Pod(h.groupId);
			r.Pod(h.groupFrame);
			r.Ptr(h.anchor);
			r.Pod(h.anchorFrame);
			r.Pod(h.aim);
			r.Pod(h.aimFrame);
			r.Ptr(h.fillAnchor);
			r.Pod(h.fillAnchorFrame);
			r.Pod(h.fillEmitter);
			r.Pod(h.fillEmitterFrame);
			r.Ptr(h.giveFire[0]);
			r.Ptr(h.giveFire[1]);
			r.Pod(h.giveW);
			r.Pod(h.giveFrame);
			r.Pod(h.giveEff);
			r.Pod(h.giveEffDisc);
			r.Pod(h.giveShown);
			r.Pod(h.giveEffSlot);
			r.Pod(h.giveEffGen);
			r.Pod(h.giveEffFrame);
			r.Pod(h.giveJoinSlot);
			r.Pod(h.giveJoinGen);
			r.Ptr(h.giveRecent[0]);
			r.Ptr(h.giveRecent[1]);
			r.Pod(h.giveRecentClock);
			r.Pod(h.prevSeen);
			r.Pod(h.farLevel);
			r.Pod(h.shown);
			r.Pod(h.shownFrame);
			r.Pod(h.shownPos);
			r.Pod(h.serial);
			r.Pod(h.lastPos);
			h.lastPosValid = r.Bool();
			r.Pod(h.readSlot);
			r.Pod(h.readFrame);
			r.Pod(h.readGen);
			r.Pod(h.prevPos);
			r.Pod(h.prevPosFrame);
			r.Pod(h.shownClock);
			r.Pod(h.candFrame);
			r.Pod(h.candGroup);
			h.fadeEligible = r.Bool();
			r.Pod(h.lastTag);
			r.Pod(h.windowStrong);
		}
		if (!need("groups", n))
			return false;
		std::vector<std::pair<std::uint32_t, GroupMemory>> groups(static_cast<std::size_t>(r.ok ? n : 0));
		for (auto& [id, g] : groups) {
			r.Pod(id);
			r.Pod(g.centre);
			r.Ptr(g.representative);
			r.Pod(g.slot);
			r.Pod(g.frame);
			r.Pod(g.owner);
			r.Pod(g.kind);
			g.fill = r.Bool();
			r.Pod(g.capClock);
		}
		if (!need("fill", n))
			return false;
		r.Pod(fillEmitter_);
		if (!need("clocks", n))
			return false;
		r.Pod(lastSelectQpc_);
		r.Pod(clock_);
		for (auto& [frame, clock] : frameClock_) {
			r.Pod(frame);
			(void)r.Get<std::uint32_t>();
			r.Pod(clock);
		}
		r.Pod(nextGroupId_);
		r.Pod(nextSerial_);
		r.Pod(nextSlotGen_);
		if (!need("pairs", n))
			return false;
		std::vector<std::pair<PairKey, PairEntry>> pairs(static_cast<std::size_t>(r.ok ? n : 0));
		for (auto& [k, e] : pairs) {
			r.Ptr(k.a);
			r.Ptr(k.b);
			r.Pod(e.pa);
			r.Pod(e.pb);
			r.Pod(e.state);
			r.Pod(e.token);
			r.Pod(e.requestClock);
			r.Pod(e.resultClock);
			r.Pod(e.usedClock);
		}
		if (!need("tokens", n))
			return false;
		std::vector<std::pair<std::uint32_t, PairKey>> tokens(static_cast<std::size_t>(r.ok ? n : 0));
		for (auto& [t, k] : tokens) {
			r.Pod(t);
			r.Ptr(k.a);
			r.Ptr(k.b);
		}
		if (!need("requests", n))
			return false;
		pairRequests_.resize(static_cast<std::size_t>(r.ok ? n : 0));
		for (auto& q : pairRequests_) {
			r.Pod(q.token);
			r.Pod(q.pa);
			r.Pod(q.pb);
			r.Pod(q.ca);
			r.Pod(q.cb);
		}
		if (!need("pairmisc", n))
			return false;
		r.Pod(nextPairToken_);
		r.Pod(pairSceneKey_);
		r.Pod(pairCamera_);
		if (!need("decision", n))
			return false;
		decisions_.resize(static_cast<std::size_t>(r.ok ? n : 0));
		for (auto& [l, d] : decisions_) {
			r.Ptr(l);
			r.Pod(d);
		}
		if (!need("misc", n))
			return false;
		r.Pod(emitterSlots_);
		published_ = r.Bool();
		// v3: history2 (registrySerial; absent in v2: 0, every entry resets once) and order.
		if (r.Section("history2", n)) {
			if (n != history.size()) {
				o_error = "state blob: history2 count differs from history";
				return false;
			}
			for (auto& [l, h] : history)
				r.Pod(h.registrySerial);
		}
		std::uint64_t historyBuckets = 0, groupBuckets = 0, pairBuckets = 0, tokenBuckets = 0;
		std::vector<const RE::BSLight*> historyOrder;
		std::vector<std::uint32_t> groupOrder;
		const bool ordered = r.Section("order", n);
		if (ordered) {
			r.Pod(historyBuckets);
			historyOrder.resize(static_cast<std::size_t>(r.Get<std::uint64_t>()));
			for (auto& l : historyOrder)
				r.Ptr(l);
			r.Pod(groupBuckets);
			groupOrder.resize(static_cast<std::size_t>(r.Get<std::uint64_t>()));
			for (auto& id : groupOrder)
				r.Pod(id);
			r.Pod(pairBuckets);
			(void)r.Get<std::uint64_t>();
			r.Pod(tokenBuckets);
			(void)r.Get<std::uint64_t>();
		}
		if (!r.ok || r.p != r.end) {
			o_error = std::format("state blob: {} ({} of {} bytes read)", r.ok ? "trailing bytes" : "truncated", r.p - a_data, a_size);
			return false;
		}
		// The unordered maps: the recorded bucket count, then the recorded iteration order (pointer / id order without one); proved below.
		if (ordered) {
			if (historyOrder.size() != history.size() || groupOrder.size() != groups.size()) {
				o_error = "state blob: order sizes differ from history / groups";
				return false;
			}
			history_.rehash(static_cast<std::size_t>(historyBuckets));
			groupMemory_.rehash(static_cast<std::size_t>(groupBuckets));
			pairs_.rehash(static_cast<std::size_t>(pairBuckets));
			pairTokens_.rehash(static_cast<std::size_t>(tokenBuckets));
			const auto byLight = [&](const RE::BSLight* a_light) {
				return std::lower_bound(history.begin(), history.end(), a_light, [](const auto& a_entry, const RE::BSLight* a_key) { return a_entry.first < a_key; });
			};
			for (const auto* l : historyOrder) {
				const auto it = byLight(l);
				if (it == history.end() || it->first != l) {
					o_error = "state blob: order names a light not in history";
					return false;
				}
				history_.emplace(it->first, it->second);
			}
			for (const auto id : groupOrder) {
				const auto it = std::lower_bound(groups.begin(), groups.end(), id, [](const auto& a_entry, std::uint32_t a_key) { return a_entry.first < a_key; });
				if (it == groups.end() || it->first != id) {
					o_error = "state blob: order names a group not in groups";
					return false;
				}
				groupMemory_.emplace(it->first, it->second);
			}
		} else {
			for (const auto& [l, h] : history)
				history_.emplace(l, h);
			for (const auto& [id, g] : groups)
				groupMemory_.emplace(id, g);
		}
		for (const auto& [k, e] : pairs)
			pairs_.emplace(k, e);
		for (const auto& [t, k] : tokens)
			pairTokens_.emplace(t, k);
		if (o_orderReproduced && ordered) {
			bool same = history_.bucket_count() == historyBuckets && groupMemory_.bucket_count() == groupBuckets;
			std::size_t i = 0;
			for (const auto& [l, h] : history_)
				same = same && i < historyOrder.size() && historyOrder[i++] == l;
			i = 0;
			for (const auto& [id, g] : groupMemory_)
				same = same && i < groupOrder.size() && groupOrder[i++] == id;
			*o_orderReproduced = same;
		}
		return true;
	}

}
