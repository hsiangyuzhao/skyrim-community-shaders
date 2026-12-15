#pragma once
// (S3.1a C7, tools\screfrender\s31-definitions.md S31.3) TEMPORARY (one package: delete with LegacyPointLights.cpp): the Light Registry Mirror
// Check's kind "selector". The frozen Selector of the S2.2a-fix HEAD (LegacyPointLights) runs beside the live one on every frame of the
// session while the check runs in new classify mode, and their outputs are compared bit for bit.

#include "PointLights.h"

#include <string>

namespace RayTracingSelectorMirror
{
	/// After the live Select: runs the frozen copy with the same arguments and compares (GpuSource[64] with kSourceOpening masked, the scan, tags,
	/// mask entries, slot motion, slot beams, fill emitter bytes, emitter slots, decisions, stats without cpuMs). On a difference the frozen
	/// copy's sources and scan are this frame's (legacy wins) and the comparison stops for the session (the two states have diverged).
	/// Returns the scan to use.
	std::uint32_t Run(const RayTracingPointLights::Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4],
		std::uint32_t a_frame, RayTracingPointLights::GpuSource* io_sources, const RayTracingPointLights::Selector& a_live, std::uint32_t a_liveScan);
	/// The live Selector's Clear / ForgetHistory, repeated on the frozen copy.
	void Clear();
	void ForgetHistory();
	/// Whether it runs and, if not, why; frames compared; the first difference.
	std::string Status();
}
