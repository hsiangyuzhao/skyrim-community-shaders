#pragma once

/**
 * @brief (54h) The one answer to "should the detail timers run this frame?".
 *
 * Every timer behind a Performance Overlay table (GPU passes, whole-frame GPU markers, engine stages, denoiser passes,
 * Community Shaders' CPU submit, shader types, grass counters, D3D11 driver waits) asks here. They run when the overlay shows
 * their table, and ALWAYS while an F7 trace records or a frame save (F12) is being measured, whatever the overlay, its
 * sections or its measuring switches are set to. No setting is written: when the trace or the save ends, the answer simply
 * goes back to what the overlay asks for. (54k) The exception is the light trace the user can choose: it forces only the driver waits, the
 * per-frame rows and the pass timers (what a 53az trace measured with its overlay hidden; the rest came with 54h).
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
		bool traceLight = false;       ///< (54k) ... in its light mode: driver waits, per-frame rows and pass timers only
		bool capturePending = false;   ///< F12 / Save frame is measuring
	};

	enum class Kind
	{
		Tables,       ///< engine stages, grass counters
		PassTimers,   ///< (54k, out of Tables) GPU passes, GPU frame, CS CPU submit: any trace runs them, 53az's too
		Denoiser,     ///< SSRT denoiser per pass
		ShaderTypes,  ///< CPU time per shader type (runs with the overlay even without the detail tables)
		DriverWaits   ///< D3D11 call timing and the per-frame rows
	};

	/// Everything is measured, whatever the overlay shows.
	constexpr bool Forced(const Inputs& a_in) { return a_in.ready && ((a_in.traceRecording && !a_in.traceLight) || a_in.capturePending); }
	constexpr bool OverlayShown(const Inputs& a_in) { return a_in.ready && a_in.overlayVisible && a_in.showInOverlay; }

	constexpr bool Wanted(Kind a_kind, const Inputs& a_in)
	{
		if (Forced(a_in))
			return true;
		if (a_in.ready && a_in.traceRecording && (a_kind == Kind::DriverWaits || a_kind == Kind::PassTimers))
			return true;
		if (!OverlayShown(a_in))
			return false;
		switch (a_kind) {
		case Kind::Tables:
		case Kind::PassTimers:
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

	/// The timers' shared smoothing (5 % of each new sample), started as a plain average: after n samples the value is their mean,
	/// until the usual weight takes over at 20. A short F12 measurement is then an average of every frame it measured, not mostly
	/// the first one. Restart() when older samples no longer describe the scene.
	class Average
	{
	public:
		static constexpr float kWeight = 0.05f;
		constexpr void Restart() { samples = 0; }
		constexpr bool Started() const { return samples != 0; }
		/// The weight of the next sample: value = value * (1 - w) + sample * w. The first one is 1, which drops the old value.
		constexpr float Take()
		{
			if (samples < 20)
				++samples;
			return samples < 20 ? 1.0f / static_cast<float>(samples) : kWeight;
		}

	private:
		int samples = 0;
	};

	/// The live inputs. Render thread.
	Inputs Current();
	/// Render thread.
	bool Wanted(Kind a_kind);
}
