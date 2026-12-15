#pragma once
// (S3.1a C6, specs\spec-s31.md section 4.2; tools\screfrender\s31-definitions.md S31.3) Gather: one frame's FrameIn from a source, in the order
// Select read it before (the list, then per listed light its read, the registry serial, the presence share, the census entry, its rooms and
// their boxes). Every source read is read-only (spec-s31 4.2 equivalence argument), so reading each listed light up front equals reading it
// inside Select's loop. The census is read with PeekCensus (not marked asked): Select logs the asks it makes and the adapter repeats them,
// so an entry Select would not have asked keeps its age (the census trim drops entries not asked for 600 frames).
//
// A Source provides (engine: SelectorEngine.cpp; synthetic: tools\screplay):
//   bool SceneReady(); bool ListLights(std::vector<RE::BSLight*>&); bool KeepSlotlessLit(); bool Mirror(); std::uint32_t ClassifyBudget(std::uint32_t);
//   const void* Player(); bool ReadLight(RE::BSLight*, LightRead*); std::uint32_t SerialOf(const RE::BSLight*); float PeekPresence(const RE::BSLight*);
//   bool PeekCensus(RE::BSLight*, Util::LightCensus::ClassEntry*); bool FindCensus(RE::BSLight*, std::uint32_t frame, Util::LightCensus::ClassEntry*)
//   (FindCensus marks the entry asked: not used by Gather; there for the gather-find-not-peek mutation);
//   bool ReadRooms(RE::BSLight*, RoomRead*); bool ReadRoomBox(RE::NiNode*, RoomBox*);
// and for SelectWith: void SetHolder(Selector&); void Hooks(FrameIn&) (classify for old mode, qpc, msPerTick, logSpot, stableId);
//   void AskClassify(RE::BSLight*, float radius, std::uint32_t frame); void AskHistory(const SelectorAsks::History&); void AskPresence(const RE::BSLight*);
//   void TrimCensus(std::uint32_t frame).

#include "PointLights.h"
#include "SelectorInput.h"

#include <algorithm>

namespace RayTracingPointLights
{
	template <class Source>
	void Gather(Source& a_source, bool a_interior, std::uint32_t a_frame, std::uint32_t a_configBudget, FrameIn& o_in)
	{
		static thread_local std::vector<RE::BSLight*> list;
		list.clear();
		o_in.lights.clear();
		o_in.roomBoxes.clear();
		o_in.listOk = false;
		o_in.keepSlotlessLit = false;
		o_in.mirror = false;
		o_in.classifyBudget = 0;
		o_in.player = nullptr;
		o_in.sceneReady = a_source.SceneReady();
		if (!o_in.sceneReady || !a_source.ListLights(list))
			return;
		o_in.listOk = true;
		o_in.keepSlotlessLit = a_source.KeepSlotlessLit();
		o_in.classifyBudget = a_source.ClassifyBudget(a_configBudget);
		o_in.mirror = a_source.Mirror();
		o_in.player = a_source.Player();
		(void)a_frame;  // FindCensus's argument (the mutation)
		o_in.lights.resize(list.size());
		for (std::size_t i = 0; i < list.size(); ++i) {
			LightIn& in = o_in.lights[i];
			in.light = list[i];
			in.readOk = a_source.ReadLight(in.light, &in.read);
			if (!in.readOk)
				continue;
			in.registrySerial = a_source.SerialOf(in.light);
			in.presence = a_source.PeekPresence(in.light);
			if (o_in.classifyBudget == 0)
				in.censusHit = a_source.PeekCensus(in.light, &in.censusEntry);
			// (46x) Skip Lights Behind Portals reads the rooms of portal-strict lights with a portal graph on interior frames.
			if (a_interior && in.read.portalStrict && in.read.portalGraph) {
				in.roomsAsked = true;
				in.roomsOk = a_source.ReadRooms(in.light, &in.rooms);
				if (!in.roomsOk || in.rooms.overflow)
					continue;
				const std::uint32_t count = std::min<std::uint32_t>(in.rooms.count, 32u);
				for (std::uint32_t k = 0; k < count; ++k) {
					RE::NiNode* node = in.rooms.nodes[k];
					if (std::any_of(o_in.roomBoxes.begin(), o_in.roomBoxes.end(), [node](const RoomBox& a_box) { return a_box.node == node; }))
						continue;
					RoomBox b;
					b.node = node;
					a_source.ReadRoomBox(node, &b);
					o_in.roomBoxes.push_back(b);
				}
			}
		}
	}

	/// One selection: the registry's holder, Gather, Select on the gathered inputs, then Select's asks repeated through the source in Select's
	/// order (the census marks each entry asked; the Mirror Check counts its disagreements; the answers are those Select used: nothing in
	/// between changes what they read), then the census trim (inside Select before, after its last census read; nothing after it there read
	/// the census). The engine adapter (SelectOnEngine) and tools\screplay's selftest-selector both run this.
	template <class Source>
	std::uint32_t SelectWith(Source& a_source, Selector& a_selector, const Config& a_config, const double a_camera[3], const float a_viewProj[16],
		const float a_rect[4], std::uint32_t a_frame, GpuSource* o_sources, SelectorRun& io_run)
	{
		a_source.SetHolder(a_selector);  // (S2.1-fix SF1) before the list is read, as Select did
		Gather(a_source, a_config.interior, a_frame, a_config.classifyBudget, io_run.in);
		a_source.Hooks(io_run.in);
		// (S3.1b C11) The light-input recording's observer (LightRec.h), when the source has one: inputs before Select (it installs the QPC
		// recorder in the FrameIn), outputs and asks after it.
		if constexpr (requires { a_source.BeforeSelect(a_selector, a_config, a_camera, a_viewProj, a_rect, a_frame, io_run.in); })
			a_source.BeforeSelect(a_selector, a_config, a_camera, a_viewProj, a_rect, a_frame, io_run.in);
		const std::uint32_t scan = a_selector.Select(a_config, a_camera, a_viewProj, a_rect, a_frame, o_sources, io_run.in, io_run.asks);
		if constexpr (requires { a_source.AfterSelect(a_selector, scan, o_sources, io_run.asks); })
			a_source.AfterSelect(a_selector, scan, o_sources, io_run.asks);
		for (const auto& a : io_run.asks.classify)
			a_source.AskClassify(a.light, a.radius, a_frame);
		for (const auto& a : io_run.asks.history)
			a_source.AskHistory(a);
		for (const auto* light : io_run.asks.presence)
			a_source.AskPresence(light);
		if (io_run.in.listOk)
			a_source.TrimCensus(a_frame);
		return scan;
	}
}
