#pragma once

#include <algorithm>
#include <cmath>

/// (52d) Physical Lighting > Light Meter: the arithmetic of one reading, free of game and D3D types so that an offline harness can
/// feed it numbers (spec-batch52a.md sections 13, 14). Every buffer value here is S-free (already divided by the frame's scene scale S).
///
/// (52g) Spot readings (spec-batch52g.md): the GPU values are means over the N pixels of the spot it used. For pixel i Lighting wrote
///   lit_i = aD_i x (m x C x Tr x vis_i + lamps_i) + amb_i,   amb_i = aG_i x A_i,
/// with aD the albedo direct light was multiplied by (the G-buffer albedo aG, or aG / (1 - R) under Vanilla Fresnel), vis the per-pixel
/// visibility (N.L x shadows), A the ambient irradiance. Over an area the consistent reading is a ratio of sums (= ratio of means):
///   measured  = pi x [sum(lit - amb) / sum(aD) + sum(amb) / sum(aG)] x R0
///   sun       = pi x m x C x Tr x [sum(aD x vis) / sum(aD)] x R0      (each pixel weighted by its albedo, as in the measurement)
///   ambient   = pi x sum(amb) / sum(aG) x R0
/// so that measured - sun - ambient - lamps = 0 exactly when Lighting did what the model says, whatever the texture, normals and shadows
/// across the spot (a plain mean of vis would weight a dark crack like a bright plank). The GPU gives both albedo weightings
/// (visibility = aG-weighted, visibilityVf = aVf-weighted; nl likewise); Compute picks the one the surface model divides by.
namespace PhysicalLightingMeterMath
{
	constexpr float kPi = 3.14159265f;
	/// (52e) Floor of the albedo the measured / ambient / after-AO / emissive terms divide by (52d: 0.04, which read a 0.024 plank 40 % low).
	constexpr float kAlbedoFloor = 0.005f;
	/// (52e) Below this albedo the panel adds a grey "dark surface" note (small lit / albedo values, more relative noise).
	constexpr float kLowAlbedo = 0.03f;

	/// (52e) Luminance weights of the G-buffer ratios: the YCoCg Y that Lighting writes into Masks.z (0.25 R + 0.5 G + 0.25 B), so the
	/// lit, albedo and ambient terms of one reading share one set of weights (52d: Rec. 709 for lit / albedo, YCoCg for Masks.z).
	inline float GBufferY(float r, float g, float b) { return 0.25f * r + 0.5f * g + 0.25f * b; }

	enum class Surface : int
	{
		Vanilla = 0,  // vanilla material: Lighting's direct diffuse = colour x N.L x albedo x vanilla diffuse multiplier (VDM)
		TruePBR = 1,  // True PBR: colour x N.L x albedo / pi (Lambert; Linear Lighting's PBR compensation is 1)
	};

	struct Inputs
	{
		// GPU, window or frame mean (S-free); G-buffer ratios in GBufferY
		float litPreY = 0.f;          // Lighting's deferred output (direct + ambient + lamps + emissive)
		float ambientY = 0.f;         // Masks.z: the ambient part of it (DALC x amount + IBL, x the G-buffer albedo, after skylighting)
		float albedoY = 0.f;          // G-buffer albedo (with Vanilla Fresnel on: base x vertex colour x (1 - R))
		float albedoVfY = 0.f;        // (52e) G-buffer albedo / max(1 - R, 0.05) per pixel: what Lighting multiplied direct light / lamps by
		bool vanillaFresnel = false;  // (52e) Vanilla Fresnel enabled: a vanilla surface's direct terms use albedoVfY
		float litPostY = 0.f;         // the final picture after the composite (Rec. 709 luminance: what the eye sees, before fog / post)
		float restAfterAoY = 0.f;     // (52e) (litPre - Masks.z) x the composite's direct keep (sqrt(MultiBounceAO) or 1)
		float ambientAfterAoY = 0.f;  // (52e) Masks.z x MultiBounceAO
		float nl = 0.f;               // N.L (sun), no shadows; (52g) sum(aG x N.L) / sum(aG) over the spot
		float visibility = 0.f;       // N.L x shadow mask x contact x cloud x terrain x weather fog per pixel; (52g) sum(aG x vis) / sum(aG)
		float nlVf = 0.f;             // (52g) sum(aVf x N.L) / sum(aVf) (Vanilla Fresnel albedo weighting)
		float visibilityVf = 0.f;     // (52g) sum(aVf x vis) / sum(aVf)
		// CPU (unscaled engine values, as Lighting converts them)
		float sunLum = 0.f;    // luminance of the directional light colour after Linear Lighting's conversion, before the atmosphere
		float sunTrLum = 0.f;  // the same colour x the atmosphere's transmittance toward the light (Physical Sky), luminance
		float lampSum = 0.f;   // sum over lights of lum(colour) x attenuation x fade x N.L (no material multiplier)
		float dalcLum = 0.f;   // DALC at the normal (linearised) x IBL's DALC amount
		float vdm = 1.f;       // Linear Lighting's vanilla diffuse multiplier (1 without Linear Lighting)
		bool linearLighting = true;
	};

	struct Outputs
	{
		float eMeasured = 0.f;     // lx: pi x [(litPre - Masks.z) / albedo(direct) + Masks.z / albedo(G-buffer)] x R0
		float eTop = 0.f;          // lx: the directional light x N.L, before the atmosphere and every shadow
		float eDirectional = 0.f;  // lx: x atmosphere x shadow mask x contact x clouds x terrain x fog (mean of the product)
		float eAmbient = 0.f, eDalc = 0.f, eIbl = 0.f, eLamps = 0.f;
		float eSplit = 0.f, residual = 0.f, residualPct = 0.f;
		float residualPctOther = 0.f;  // the same with the other surface model
		float eAfterAo = 0.f;          // lx reaching the picture after the composite's screen AO
		float luminance = 0.f;         // cd/m2 of the final picture at the crosshair
		float emissive = 0.f;          // cd/m2 the surface sends beyond what the listed light explains (Lighting's output)
		float ev100Reflected = 0.f, ev100Incident = 0.f;
		float transmittance = 1.f;  // sunTrLum / sunLum
		float materialMult = 1.f;   // the direct / lamp multiplier of the chosen surface model
		// (52e) albedo
		float albedoDirect = 0.f;   // the albedo the direct / lamp part was divided by (floored)
		float albedoAmbient = 0.f;  // the G-buffer albedo the ambient part was divided by (floored)
		float vfOneMinusR = 1.f;    // G-buffer albedo / albedo(direct): Vanilla Fresnel's 1 - R (1 when not applied)
		bool vfApplied = false;
		bool lowAlbedo = false;
	};

	inline float MaterialMult(Surface a_surface, const Inputs& a_in)
	{
		if (a_surface == Surface::TruePBR)
			return a_in.linearLighting ? 1.0f / kPi : 1.0f;
		return a_in.linearLighting ? a_in.vdm : 1.0f;
	}

	/// (52e) Vanilla Fresnel divides only vanilla materials' G-buffer albedo by (1 - R) (Lighting.hlsl, `outputAlbedo *= 1 - reflectance`
	/// in the VANILLA_FRESNEL branch; True PBR writes its own lobe weight), while their direct light and lamps used the full albedo.
	inline bool VanillaFresnelApplies(Surface a_surface, const Inputs& a_in)
	{
		return a_in.vanillaFresnel && a_surface == Surface::Vanilla && a_in.albedoVfY > 0.f;
	}

	/// Measured illuminance (lx) with one surface model's albedo choice: the direct / lamp part of Lighting's output over the albedo it
	/// was multiplied by, the ambient part (Masks.z) over the G-buffer albedo it was multiplied by.
	inline float Measured(const Inputs& a_in, Surface a_surface, float a_r0)
	{
		const float aG = std::max(a_in.albedoY, kAlbedoFloor);
		const float aD = VanillaFresnelApplies(a_surface, a_in) ? std::max(a_in.albedoVfY, kAlbedoFloor) : aG;
		const float lit = std::max(a_in.litPreY, 0.f);
		const float ambient = std::clamp(a_in.ambientY, 0.f, lit);
		return kPi * ((lit - ambient) / aD + ambient / aG) * a_r0;
	}

	inline Outputs Compute(const Inputs& a_in, Surface a_surface, float a_r0)
	{
		Outputs o;
		const float aG = std::max(a_in.albedoY, kAlbedoFloor);
		o.vfApplied = VanillaFresnelApplies(a_surface, a_in);
		const float aD = o.vfApplied ? std::max(a_in.albedoVfY, kAlbedoFloor) : aG;
		o.albedoDirect = aD;
		o.albedoAmbient = aG;
		o.vfOneMinusR = aG / aD;
		o.lowAlbedo = std::min(a_in.albedoY, o.vfApplied ? a_in.albedoVfY : a_in.albedoY) < kLowAlbedo;
		const float m = MaterialMult(a_surface, a_in);
		o.materialMult = m;
		o.eMeasured = Measured(a_in, a_surface, a_r0);
		// (52g) The visibility / N.L weighted by the albedo the direct part is divided by.
		const float nl = o.vfApplied ? a_in.nlVf : a_in.nl;
		const float visibility = o.vfApplied ? a_in.visibilityVf : a_in.visibility;
		o.eTop = kPi * m * a_in.sunLum * nl * a_r0;
		o.eDirectional = kPi * m * a_in.sunTrLum * visibility * a_r0;
		o.transmittance = a_in.sunLum > 0.f ? a_in.sunTrLum / a_in.sunLum : 1.f;
		o.eAmbient = kPi * std::max(a_in.ambientY, 0.f) / aG * a_r0;
		o.eDalc = kPi * a_in.dalcLum * a_r0;
		o.eIbl = std::max(o.eAmbient - o.eDalc, 0.f);
		o.eLamps = kPi * m * a_in.lampSum * a_r0;
		o.eSplit = o.eDirectional + o.eAmbient + o.eLamps;
		o.residual = o.eMeasured - o.eSplit;
		o.residualPct = o.eMeasured > 0.f ? 100.f * o.residual / o.eMeasured : 0.f;
		{
			const Surface other = a_surface == Surface::Vanilla ? Surface::TruePBR : Surface::Vanilla;
			const float m2 = MaterialMult(other, a_in);
			const float measured2 = Measured(a_in, other, a_r0);
			const float visibility2 = VanillaFresnelApplies(other, a_in) ? a_in.visibilityVf : a_in.visibility;  // (52g)
			const float split2 = kPi * m2 * (a_in.sunTrLum * visibility2 + a_in.lampSum) * a_r0 + o.eAmbient;
			o.residualPctOther = measured2 > 0.f ? 100.f * (measured2 - split2) / measured2 : 0.f;
		}
		o.eAfterAo = kPi * (std::max(a_in.restAfterAoY, 0.f) / aD + std::max(a_in.ambientAfterAoY, 0.f) / aG) * a_r0;
		o.luminance = std::max(a_in.litPostY, 0.f) * a_r0;
		// Lighting's output minus what the listed light explains: direct + lamps x albedo(direct), ambient x the G-buffer albedo.
		o.emissive = std::max(std::max(a_in.litPreY, 0.f) * a_r0 - (aD * (o.eDirectional + o.eLamps) + aG * o.eAmbient) / kPi, 0.f);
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
