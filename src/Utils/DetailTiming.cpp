#include "Utils/DetailTiming.h"

#include "Features/PerformanceOverlay.h"
#include "Globals.h"
#include "Menu.h"
#include "State.h"
#include "Utils/FrameTrace.h"

namespace Util::DetailTiming
{
	Inputs Current()
	{
		const auto& overlay = globals::features::performanceOverlay;
		Inputs in;
		in.ready = globals::state && overlay.loaded;
		in.overlayVisible = globals::menu && globals::menu->overlayVisible;
		in.showInOverlay = overlay.settings.ShowInOverlay;
		in.measurePerEffect = overlay.settings.ShowDrawCalls;
		in.denoiserSection = overlay.IsDenoiserSectionOpen();
		in.driverWaitTiming = overlay.settings.DriverWaitTiming;
		in.traceRecording = FrameTrace::IsRecording();
		in.traceLight = FrameTrace::IsLightRecording();
		in.capturePending = overlay.frameCapture.Pending();
		return in;
	}

	bool Wanted(Kind a_kind)
	{
		return Wanted(a_kind, Current());
	}
}
