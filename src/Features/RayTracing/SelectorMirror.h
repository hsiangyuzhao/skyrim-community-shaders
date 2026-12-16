#pragma once
// (S3.1a C7, tools\screfrender\s31-definitions.md S31.3) TEMPORARY (one package: delete with LegacyPointLights.cpp): the Light Registry Mirror
// Check's kind "selector". The frozen Selector of the S2.2a-fix HEAD (LegacyPointLights) runs beside the live one on every frame of the
// session while the check runs in new classify mode, and their outputs are compared bit for bit.

#include "PointLights.h"

#include <string>

namespace RayTracingSelectorMirror
{
	/// After the live Select: runs the frozen copy with the same arguments and compares (GpuSource[64] with kSourceOpening masked, the scan, tags,
	/// mask entries, slot motion, slot beams, fill emitter bytes, emitter slots, decisions, stats without cpuMs), both copies on the live Select's start
	/// tick (S3.1a-fix B1) and (54i) on the inputs the live copy gathered this frame: a difference is one of the selection's logic. A light the
	/// engine changed while the check ran is counted on its own (Status) and replaces nothing. On a difference the frozen copy's result wins completely for that frame (S3.1a-fix SF1: its sources and scan here,
	/// every other output through Selector::AdoptOutputs). (54g, GitHub Scientist) The comparison then goes on every frame (it stopped after the
	/// first difference before): each differing frame uses the frozen copy's result, is counted (status, F7 sel_mirror_mismatch), and the first
	/// frame of each of the first 8 runs of differing frames is logged field by field (54g review SF2). Returns the scan to use.
	std::uint32_t Run(const RayTracingPointLights::Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4],
		std::uint32_t a_frame, RayTracingPointLights::GpuSource* io_sources, RayTracingPointLights::Selector& io_live, std::uint32_t a_liveScan);
	/// The live Selector's Clear / ForgetHistory, repeated on the frozen copy.
	void Clear();
	void ForgetHistory();
	/// Whether it runs and, if not, why; frames compared; the first difference.
	std::string Status();
	/// (S3.1b B8.SF2) The game frame whose outputs the frozen copy replaced (0 = none this session).
	std::uint32_t AdoptedFrame();
	/// (54g) F7 sel_mirror_mismatch: differing frames since the previous trace row ((54i) same inputs, different result; frames on which the
	/// engine changed a light during the check are not in it).
	std::uint32_t TakeTraceMismatchFrames();
}
