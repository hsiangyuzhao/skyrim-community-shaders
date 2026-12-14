#pragma once

// (S2.1-fix) The registry's look traits for LightLimitFix::LightData, in their own header so screplay's selftest-lights instantiates the
// presence core with the plugin's own traits (moved unchanged from LightRegistry.h).

#include "Features/LightLimitFix.h"

namespace Util::LightRegistry
{
	/// The look traits for LightLimitFix::LightData (the statements the A2 code used on it).
	struct LookTraits
	{
		static float Distance(const float a[3], const float b[3])
		{
			return RE::NiPoint3(a[0], a[1], a[2]).GetDistance(RE::NiPoint3(b[0], b[1], b[2]));
		}
		static float& Fade(LightLimitFix::LightData& a_light) { return a_light.fade; }
		static bool Shadow(const LightLimitFix::LightData& a_light) { return a_light.lightFlags.any(LightLimitFix::LightFlags::Shadow); }
		static bool PortalStrict(const LightLimitFix::LightData& a_light) { return a_light.lightFlags.any(LightLimitFix::LightFlags::PortalStrict); }
		static void KeepFrame(LightLimitFix::LightData& a_kept, const LightLimitFix::LightData& a_now)
		{
			std::copy_n(a_now.positionWS, 2, a_kept.positionWS);
			a_kept.roomFlags = a_now.roomFlags;
			a_kept.lightFlags = a_now.lightFlags;
			a_kept.shadowMaskIndex = a_now.shadowMaskIndex;
			a_kept.rtShadow = a_now.rtShadow;
		}
	};
}
