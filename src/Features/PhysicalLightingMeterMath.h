#pragma once

#include <algorithm>
#include <cmath>

/// (52d) Physical Lighting > Light Meter: the arithmetic of one reading, free of game and D3D types so that an offline harness can
/// feed it numbers (spec-batch52a.md section 13). Every buffer value here is S-free (already divided by the frame's scene scale S).
namespace PhysicalLightingMeterMath
{
	constexpr float kPi = 3.14159265f;

	enum class Surface : int
	{
		Vanilla = 0,  // vanilla material: Lighting's direct diffuse = colour x N.L x albedo x vanilla diffuse multiplier (VDM)
		TruePBR = 1,  // True PBR: colour x N.L x albedo / pi (Lambert; Linear Lighting's PBR compensation is 1)
	};

	struct Inputs
	{
		// GPU, window or frame mean (S-free)
		float litPreY = 0.f;     // luminance of Lighting's deferred output (direct + ambient + lamps + emissive, x albedo)
		float ambientY = 0.f;    // Masks.z: the ambient part of it (DALC x amount + IBL, x albedo, after skylighting)
		float albedoY = 0.f;     // G-buffer albedo luminance
		float litPostY = 0.f;    // the final picture after the composite (what the eye sees, before fog / post)
		float afterAoY = 0.f;    // litPre with the composite's screen AO applied (rest x sqrt(AO), ambient x AO)
		float nl = 0.f;          // mean N.L (sun), no shadows
		float visibility = 0.f;  // mean of N.L x shadow mask x contact x cloud x terrain x weather fog, per pixel
		// CPU (unscaled engine values, as Lighting converts them)
		float sunLum = 0.f;      // luminance of the directional light colour after Linear Lighting's conversion, before the atmosphere
		float sunTrLum = 0.f;    // the same colour x the atmosphere's transmittance toward the light (Physical Sky), luminance
		float lampSum = 0.f;     // sum over lights of lum(colour) x attenuation x fade x N.L (no material multiplier)
		float dalcLum = 0.f;     // DALC at the normal (linearised) x IBL's DALC amount
		float vdm = 1.f;         // Linear Lighting's vanilla diffuse multiplier (1 without Linear Lighting)
		bool linearLighting = true;
	};

	struct Outputs
	{
		float eMeasured = 0.f;     // lx: pi x litPre / albedo x R0
		float eTop = 0.f;          // lx: the directional light x N.L, before the atmosphere and every shadow
		float eDirectional = 0.f;  // lx: x atmosphere x shadow mask x contact x clouds x terrain x fog (mean of the product)
		float eAmbient = 0.f, eDalc = 0.f, eIbl = 0.f, eLamps = 0.f;
		float eSplit = 0.f, residual = 0.f, residualPct = 0.f;
		float residualPctOther = 0.f;  // the same with the other surface model
		float eAfterAo = 0.f;      // lx reaching the picture after the composite's screen AO
		float luminance = 0.f;     // cd/m2 of the final picture at the crosshair
		float emissive = 0.f;      // cd/m2 the surface sends beyond albedo x E_split / pi (Lighting's output)
		float ev100Reflected = 0.f, ev100Incident = 0.f;
		float transmittance = 1.f; // sunTrLum / sunLum
		float materialMult = 1.f;  // the direct / lamp multiplier of the chosen surface model
	};

	inline float MaterialMult(Surface a_surface, const Inputs& a_in)
	{
		if (a_surface == Surface::TruePBR)
			return a_in.linearLighting ? 1.0f / kPi : 1.0f;
		return a_in.linearLighting ? a_in.vdm : 1.0f;
	}

	inline Outputs Compute(const Inputs& a_in, Surface a_surface, float a_r0)
	{
		Outputs o;
		const float albedoY = std::max(a_in.albedoY, 0.04f);
		const float m = MaterialMult(a_surface, a_in);
		o.materialMult = m;
		o.eMeasured = kPi * std::max(a_in.litPreY, 0.f) / albedoY * a_r0;
		o.eTop = kPi * m * a_in.sunLum * a_in.nl * a_r0;
		o.eDirectional = kPi * m * a_in.sunTrLum * a_in.visibility * a_r0;
		o.transmittance = a_in.sunLum > 0.f ? a_in.sunTrLum / a_in.sunLum : 1.f;
		o.eAmbient = kPi * std::max(a_in.ambientY, 0.f) / albedoY * a_r0;
		o.eDalc = kPi * a_in.dalcLum * a_r0;
		o.eIbl = std::max(o.eAmbient - o.eDalc, 0.f);
		o.eLamps = kPi * m * a_in.lampSum * a_r0;
		o.eSplit = o.eDirectional + o.eAmbient + o.eLamps;
		o.residual = o.eMeasured - o.eSplit;
		o.residualPct = o.eMeasured > 0.f ? 100.f * o.residual / o.eMeasured : 0.f;
		{
			const Surface other = a_surface == Surface::Vanilla ? Surface::TruePBR : Surface::Vanilla;
			const float m2 = MaterialMult(other, a_in);
			const float split2 = kPi * m2 * (a_in.sunTrLum * a_in.visibility + a_in.lampSum) * a_r0 + o.eAmbient;
			o.residualPctOther = o.eMeasured > 0.f ? 100.f * (o.eMeasured - split2) / o.eMeasured : 0.f;
		}
		o.eAfterAo = kPi * std::max(a_in.afterAoY, 0.f) / albedoY * a_r0;
		o.luminance = std::max(a_in.litPostY, 0.f) * a_r0;
		o.emissive = std::max(std::max(a_in.litPreY, 0.f) * a_r0 - a_in.albedoY * o.eSplit / kPi, 0.f);
		o.ev100Reflected = o.luminance > 0.f ? std::log2(o.luminance * 100.f / 12.5f) : -99.f;
		o.ev100Incident = o.eMeasured > 0.f ? std::log2(o.eMeasured / 2.5f) : -99.f;
		return o;
	}

	/// Running mean / spread of one quantity over the window.
	struct Spread
	{
		double sum = 0.0, sumSq = 0.0;
		int n = 0;
		void Add(float a_v)
		{
			sum += a_v;
			sumSq += double(a_v) * a_v;
			++n;
		}
		[[nodiscard]] float Mean() const { return n ? static_cast<float>(sum / n) : 0.f; }
		/// std / |mean| in percent (population std); 0 for fewer than 2 samples.
		[[nodiscard]] float Pct() const
		{
			if (n < 2)
				return 0.f;
			const double mean = sum / n;
			const double var = std::max(sumSq / n - mean * mean, 0.0);
			return std::abs(mean) > 1e-12 ? static_cast<float>(100.0 * std::sqrt(var) / std::abs(mean)) : 0.f;
		}
	};
}
