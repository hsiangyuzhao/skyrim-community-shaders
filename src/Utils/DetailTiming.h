#pragma once

/**
 * @brief (54h) The one answer to "should the detail timers run this frame?".
 *
 * Every timer behind a Performance Overlay table (GPU passes, whole-frame GPU markers, engine stages, denoiser passes,
 * Community Shaders' CPU submit, shader types, grass counters, D3D11 driver waits) asks here. They run when the overlay shows
 * their table, and ALWAYS while an F7 trace records or a frame save (F12) is being measured, whatever the overlay, its
 * sections or its measuring switches are set to. No setting is written: when the trace or the save ends, the answer simply
 * goes back to what the overlay asks for.
 *
 * Everything above the non-constexpr functions is pure (tools/frame_capture_test.cpp).
 */
namespace Util::DetailTiming
{
	struct Inputs
	{
		bool ready = false;            ///< State exists and the Performance Overlay feature is loaded
		bool overlayVisible = false;   ///< the overlay key's show / hide state
		bool showInOverlay = false;    ///< "Show in Overlay"
		bool measurePerEffect = false;  ///< "Measure time per effect (detail tables)"
		bool denoiserSection = false;  ///< Advanced and "SSRT denoiser per pass" are both open
		bool driverWaitTiming = false;  ///< "Driver wait timing"
		bool traceRecording = false;   ///< F7
		bool capturePending = false;   ///< F12 / Save frame is measuring
	};

	enum class Kind
	{
		Tables,       ///< GPU passes, GPU frame, engine stages, CS CPU submit, grass counters
		Denoiser,     ///< SSRT denoiser per pass
		ShaderTypes,  ///< CPU time per shader type (runs with the overlay even without the detail tables)
		DriverWaits   ///< D3D11 call timing and the per-frame rows
	};

	constexpr bool Forced(const Inputs& a_in) { return a_in.ready && (a_in.traceRecording || a_in.capturePending); }
	constexpr bool OverlayShown(const Inputs& a_in) { return a_in.ready && a_in.overlayVisible && a_in.showInOverlay; }

	constexpr bool Wanted(Kind a_kind, const Inputs& a_in)
	{
		if (Forced(a_in))
			return true;
		if (!OverlayShown(a_in))
			return false;
		switch (a_kind) {
		case Kind::Tables:
			return a_in.measurePerEffect;
		case Kind::Denoiser:
			return a_in.measurePerEffect && a_in.denoiserSection;
		case Kind::ShaderTypes:
			return true;
		case Kind::DriverWaits:
			return a_in.driverWaitTiming;
		}
		return false;
	}

	/// The live inputs. Render thread.
	Inputs Current();
	/// Render thread.
	bool Wanted(Kind a_kind);
}
