#include "PhysicalLighting.h"

#include "FeatureBuffer.h"
#include "Features/CloudShadows.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/IBL.h"
#include "Features/InverseSquareLighting.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/PhysicalLightingMeterMath.h"
#include "Features/PhysicalSky.h"
#include "Features/PostProcessing.h"
#include "Features/PostProcessing/HistogramAutoExposure.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/SubsurfaceScattering.h"
#include "Features/SkySync.h"
#include "Features/TerrainShadows.h"
#include "Features/VanillaFresnel.h"
#include "Features/WetnessEffects.h"
#include "Features/WindowLight.h"
#include "State.h"
#include "Util.h"
#include "Utils/Batch37b.h"
#include "Utils/FrameTrace.h"
#include "BuildLabel.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	PhysicalLighting::Settings,
	Enabled)

namespace
{
	constexpr double kWobblePeriodSeconds = 4.0;
	constexpr float kPRateEVps = 1.0f;     // pre-exposure: at most 1 EV per second
	constexpr float kPSmoothSeconds = 0.5f;
	constexpr float kPLogLimit = 8.0f;     // P within 2^-8 .. 2^8
	// Reference exposure: Classic's exposure at an adapted luminance of 0.125 (log2 = -3, its "0 EV") and 0 EV compensation:
	// 0.18 / 0.125. P = applied exposure / this, i.e. 0.125 x compensation / the eye's divisor.
	constexpr float kReferenceDivisor = 0.125f;
	constexpr float kPrecisionCeiling = 16384.0f;  // 2^14
	constexpr float kEmitterPeak = 64.0f;          // assumed peak buffer value of an emitter / sun quad / moon disc at f = 1

	float Lum(float r, float g, float b) { return 0.2126f * r + 0.7152f * g + 0.0722f * b; }
	float Lum(const float3& c) { return Lum(c.x, c.y, c.z); }

	/// (52d) MeterCS b0. (52g) + the spot.
	struct MeterCBData
	{
		uint32_t mode = 0;   // 0 = pre (before the composite), 1 = post
		uint32_t flags = 0;  // bit 0: AO texture bound; bit 1: the composite darkens direct light by sqrt(AO); bit 2: t8 bound;
		                     // (52g) bit 3: t9 water mask bound; bit 4: Masks.xy mark skin; bit 5: direct part / Vanilla Fresnel albedo;
		                     // bit 6: waterHeight valid
		float spotRadius = 0.f;      // render pixels
		uint32_t sampleStep = 1;     // pixels between grid points
		float depthTolerance = 0.f;  // relative to the median view depth
		float waterHeight = 0.f;     // absolute world z
		float sunScale = 0.f;        // x S
		float lampScale = 0.f;       // x S
	};
	static_assert(sizeof(MeterCBData) == 32);

	/// (52e) Every compute-stage binding the meter's passes touch, saved on construction and put back on destruction. The meter runs
	/// between passes of Deferred::DeferredPasses that rely on bindings made once earlier in it: the deferred composite reads the
	/// FrameBuffer (PerFrame, CS b12) that DeferredPasses binds at its top and never binds itself; 52d's pre pass set b12 to null after
	/// its dispatch, so the composite ran without its frame constants (white picture). Nothing is left changed now.
	class MeterCsBindings
	{
	public:
		static constexpr UINT kSrvLow = 10;  // t0..t9 ((52g) t9: the water mask)
		static constexpr UINT kSrvHigh[3] = { 25, 45, 60 };

		explicit MeterCsBindings(ID3D11DeviceContext* a_context) :
			context(a_context)
		{
			context->CSGetConstantBuffers(0, 1, &cb0);
			context->CSGetConstantBuffers(12, 1, &cb12);
			context->CSGetSamplers(0, 1, &sampler0);
			context->CSGetShaderResources(0, kSrvLow, srvLow);
			for (UINT i = 0; i < 3; ++i)
				context->CSGetShaderResources(kSrvHigh[i], 1, &srvHigh[i]);
			context->CSGetUnorderedAccessViews(0, 1, &uav0);
			context->CSGetShader(&shader, nullptr, nullptr);
		}
		~MeterCsBindings()
		{
			// Ours off first (no SRV / UAV hazard while the previous views come back), then the previous UAV (initial count kept), SRVs.
			ID3D11ShaderResourceView* nullSrvs[kSrvLow] = {};
			context->CSSetShaderResources(0, kSrvLow, nullSrvs);
			const UINT keep = static_cast<UINT>(-1);
			context->CSSetUnorderedAccessViews(0, 1, &uav0, &keep);
			context->CSSetShaderResources(0, kSrvLow, srvLow);
			for (UINT i = 0; i < 3; ++i)
				context->CSSetShaderResources(kSrvHigh[i], 1, &srvHigh[i]);
			context->CSSetConstantBuffers(0, 1, &cb0);
			context->CSSetConstantBuffers(12, 1, &cb12);
			context->CSSetSamplers(0, 1, &sampler0);
			context->CSSetShader(shader, nullptr, 0);
			// The Get calls AddRef'd every non-null object; the bindings keep their own references.
			for (IUnknown* object : std::initializer_list<IUnknown*>{ cb0, cb12, sampler0, uav0, shader })
				if (object)
					object->Release();
			for (auto* view : srvLow)
				if (view)
					view->Release();
			for (auto* view : srvHigh)
				if (view)
					view->Release();
		}
		MeterCsBindings(const MeterCsBindings&) = delete;
		MeterCsBindings& operator=(const MeterCsBindings&) = delete;

	private:
		ID3D11DeviceContext* context;
		ID3D11Buffer* cb0 = nullptr;
		ID3D11Buffer* cb12 = nullptr;
		ID3D11SamplerState* sampler0 = nullptr;
		ID3D11ShaderResourceView* srvLow[kSrvLow] = {};
		ID3D11ShaderResourceView* srvHigh[3] = {};
		ID3D11UnorderedAccessView* uav0 = nullptr;
		ID3D11ComputeShader* shader = nullptr;
	};

	bool SameTransform(const RE::NiTransform& a, const RE::NiTransform& b)
	{
		return std::memcmp(a.rotate.entry, b.rotate.entry, sizeof(a.rotate.entry)) == 0 && a.translate.x == b.translate.x &&
		       a.translate.y == b.translate.y && a.translate.z == b.translate.z;
	}

	bool SameColor(const RE::NiColor& a, const RE::NiColor& b)
	{
		return a.red == b.red && a.green == b.green && a.blue == b.blue;
	}

	float SafePow(float a_base, float a_exponent)
	{
		if (!(a_base > 0.0f) || !std::isfinite(a_base))
			return a_base == 0.0f ? 0.0f : 1.0f;
		return std::pow(a_base, a_exponent);
	}

	HistogramAutoExposure* AutoExposure()
	{
		auto& pp = globals::features::postProcessing;
		if (!pp.loaded)
			return nullptr;
		return static_cast<HistogramAutoExposure*>(pp.pipeline[static_cast<size_t>(PostProcessing::FeaturePipelineIndex::AutoExposure)].get());
	}

	RE::NiDirectionalLight* SunLight()
	{
		auto* sm = globals::game::smState;
		if (!sm)
			return nullptr;
		auto* ssn = sm->shadowSceneNode[0];
		if (!ssn || !ssn->GetRuntimeData().sunLight)
			return nullptr;
		return skyrim_cast<RE::NiDirectionalLight*>(ssn->GetRuntimeData().sunLight->light.get());
	}

	void WriteFloat(unsigned char* a_data, size_t a_size, size_t a_offset, float a_value)
	{
		if (a_offset + sizeof(float) <= a_size)
			std::memcpy(a_data + a_offset, &a_value, sizeof(float));
	}

	void ScaleFloat(unsigned char* a_data, size_t a_size, size_t a_offset, float a_factor)
	{
		if (a_offset + sizeof(float) > a_size)
			return;
		float v;
		std::memcpy(&v, a_data + a_offset, sizeof(float));
		v *= a_factor;
		std::memcpy(a_data + a_offset, &v, sizeof(float));
	}

	void ScaleFloat3(unsigned char* a_data, size_t a_size, size_t a_offset, float a_factor)
	{
		for (size_t i = 0; i < 3; ++i)
			ScaleFloat(a_data, a_size, a_offset + i * sizeof(float), a_factor);
	}

	/// The real-world reference column of the audit (A4), for the meter's panel.
	struct ReferenceValue
	{
		const char* what;
		const char* value;
	};
	constexpr ReferenceValue kReferences[] = {
		{ "Clear noon, ground in the sun", "~100000 lx (sun at the top of the atmosphere 127000 lx)" },
		{ "Clear sky (luminance)", "3000 - 8000 cd/m2" },
		{ "Overcast day", "1000 - 20000 lx" },
		{ "Sunset / sunrise", "~400 lx" },
		{ "Civil twilight end (sun -6 deg)", "~3 lx" },
		{ "Full moon at the zenith", "0.1 - 0.3 lx (0.26 lx)" },
		{ "Quarter moon", "0.02 - 0.03 lx" },
		{ "Moonless clear night", "~0.001 lx (starlight 0.0002 - 0.001 lx)" },
		{ "Natural dark night sky (luminance)", "0.00017 - 0.00027 cd/m2" },
		{ "Candle (1 cd) at 1 m", "~1 lx; flame ~5000 cd/m2" },
		{ "Torch (~25 cd) at 1 m / 3 m", "~25 lx / ~3 lx" },
		{ "Campfire / brazier (150 - 500 cd) at 2 m", "40 - 125 lx" },
		{ "Tavern near the hearth / in a corner", "20 - 100 lx / 1 - 5 lx" },
		{ "Indoors near a window (daylight factor 2-5 %)", "~300 lx overcast, up to ~3000 lx sunny" },
		{ "Lit window at night seen from outside", "10 - 50 cd/m2" },
		{ "Sunlit snow (luminance)", "~30000 cd/m2" },
	};
}

const char* PhysicalLighting::ClassName(Class a_class)
{
	switch (a_class) {
	case Class::Sun:
		return "Sun";
	case Class::Moon:
		return "Moon";
	case Class::InteriorDirectional:
		return "Interior Directional";
	case Class::Ambient:
		return "Ambient";
	case Class::Sky:
		return "Sky";
	case Class::NightGlow:
		return "Night Sky Glow";
	case Class::SunDisc:
		return "Sun Disc";
	case Class::MoonDisc:
		return "Moon Discs";
	case Class::Stars:
		return "Stars";
	case Class::Lamps:
		return "Lamps";
	case Class::LampsISL:
		return "Lamps (Linear Flag)";
	case Class::Window:
		return "Window Light";
	case Class::Emissive:
		return "Emissive";
	case Class::Glow:
		return "Glow Maps";
	case Class::FireMagic:
		return "Fire and Magic";
	case Class::EffectSelfLit:
		return "Effects (Self-Lit)";
	case Class::Precipitation:
		return "Rain, Snow, Unlit Smoke";
	case Class::Fog:
		return "Fog";
	case Class::Water:
		return "Water Body";
	case Class::CharacterLight:
		return "Character Light";
	case Class::SnowRim:
		return "Snow Rim Light";
	case Class::SnowSparkle:
		return "Snow Sparkles";
	default:
		return "?";
	}
}

// ------------------------------------------------------------------------------------------------
// Settings
// ------------------------------------------------------------------------------------------------

void PhysicalLighting::LoadSettings(json& o_json)
{
	settings = o_json;
}

void PhysicalLighting::SaveSettings(json& o_json)
{
	o_json = settings;
}

void PhysicalLighting::RestoreDefaultSettings()
{
	settings = {};
}

// ------------------------------------------------------------------------------------------------
// Per frame
// ------------------------------------------------------------------------------------------------

std::string PhysicalLighting::PrerequisiteReason() const
{
	auto& ll = globals::features::linearLighting;
	if (!ll.loaded || !ll.settings.enableLinearLighting)
		return "Linear Lighting is off (Lighting > Linear Lighting)";
	auto& pp = globals::features::postProcessing;
	if (!pp.loaded || pp.bypass)
		return "Post Processing is off";
	auto* ae = AutoExposure();
	if (!ae || !ae->enabled || !ae->adaptationSB)
		return "CS auto exposure is off (Post Processing > Histogram Auto Exposure)";
	if (!pp.settings.DisableVanillaTonemapping)
		return "the game's own tone mapping is on (Post Processing > Disable Vanilla Tonemapping)";
	return {};
}

bool PhysicalLighting::MenuExcludes() const
{
	auto* ui = globals::game::ui;
	if (!ui)
		return true;
	// Item previews, the map and every pausing menu: the frame is drawn at S = 1 (the classic values).
	static const std::string_view kMenus[] = { RE::InventoryMenu::MENU_NAME, RE::MagicMenu::MENU_NAME, RE::ContainerMenu::MENU_NAME,
		RE::BarterMenu::MENU_NAME, RE::GiftMenu::MENU_NAME, RE::MapMenu::MENU_NAME, RE::CraftingMenu::MENU_NAME, RE::MainMenu::MENU_NAME,
		RE::LoadingMenu::MENU_NAME, RE::BookMenu::MENU_NAME, RE::LockpickingMenu::MENU_NAME, RE::RaceSexMenu::MENU_NAME };
	for (const auto& m : kMenus)
		if (ui->IsMenuOpen(m))
			return true;
	return ui->GameIsPaused();
}

void PhysicalLighting::UpdatePreExposure(float a_dt)
{
	// Readback ring of the adaptation buffer (4 floats): copy this frame's (the AE of the frame that just ended), read the oldest one.
	auto* ae = AutoExposure();
	auto context = globals::d3d::context;
	if (!ae || !ae->adaptationSB || !context)
		return;
	if (!aeStaging[0]) {
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = 16;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		for (auto& b : aeStaging)
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, nullptr, b.put())))
				return;
	}
	winrt::com_ptr<ID3D11Resource> source;
	if (auto* srv = ae->adaptationSB->SRV())
		srv->GetResource(source.put());
	if (!source)
		return;

	// Read the oldest slot first (two frames old).
	const int readIndex = (aeRingIndex + 1) % kRing;
	if (aeStagingPending[readIndex]) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(aeStaging[readIndex].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
			std::memcpy(aeLastRead, mapped.pData, sizeof(aeLastRead));
			context->Unmap(aeStaging[readIndex].get(), 0);
			aeStagingPending[readIndex] = false;
			aeLastEye = ae->EyeActive();
		}
	}
	context->CopyResource(aeStaging[aeRingIndex].get(), source.get());
	aeStagingPending[aeRingIndex] = true;
	aeRingIndex = (aeRingIndex + 1) % kRing;

	// The exposure the eye applied (S-free: the AE meters buffer / S).
	float compensation = 0.f;
	float2 range{};
	ae->GetUserExposureParameters(compensation, range);
	const float comp = std::exp2(compensation);
	float divisor = aeLastRead[0];
	if (!aeLastEye) {
		const float lo = std::exp2(range.x) * 0.125f, hi = std::exp2(std::max(range.y, range.x)) * 0.125f;
		divisor = std::clamp(divisor, lo, hi);
	}
	if (std::isfinite(divisor) && divisor > 0.0f)
		frame.pTarget = std::clamp(kReferenceDivisor * comp / divisor, std::exp2(-kPLogLimit), std::exp2(kPLogLimit));

	// Snap on loading screens, time skips and when the master comes on; otherwise smoothed and rate limited.
	bool snap = !pInitialised;
	if (auto* ui = globals::game::ui; ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME))
		snap = true;
	float hours = -1.0f;
	if (auto* calendar = RE::Calendar::GetSingleton())
		hours = calendar->GetCurrentGameTime() * 24.0f;
	if (lastGameHours >= 0.0f && hours >= 0.0f && std::abs(hours - lastGameHours) > 0.25f)
		snap = true;
	lastGameHours = hours;
	const float target = std::log2(frame.pTarget);
	if (snap) {
		logP = target;
		pInitialised = true;
	} else {
		float step = (target - logP) * (1.0f - std::exp(-a_dt / kPSmoothSeconds));
		step = std::clamp(step, -kPRateEVps * a_dt, kPRateEVps * a_dt);
		logP += step;
	}
	logP = std::clamp(logP, -kPLogLimit, kPLogLimit);
	frame.snapped = snap;
}

void PhysicalLighting::BeginFrame()
{
	++frame.frame;
	const float dt = std::clamp(RE::BSTimer::GetSingleton()->realTimeDelta, 0.0f, 0.25f);

	if (meterOn)
		ReadMeterResults();

	const std::string reason = PrerequisiteReason();
	frame.prerequisites = reason.empty();
	frame.reason = reason;
	frame.menuExcluded = MenuExcludes();

	if ((settings.Enabled || meterOn) && frame.prerequisites)
		UpdatePreExposure(dt);
	if (settings.Enabled && frame.prerequisites && !wasActive)
		pInitialised = false;  // the master came on: snap P to the eye

	const bool active = settings.Enabled && frame.prerequisites && !frame.menuExcluded && loaded;
	if (active && !wasActive)
		wobbleStart = static_cast<double>(GetTickCount64()) * 1e-3;
	wasActive = active;
	frame.active = active;
	frame.P = std::exp2(logP);

	const double t = static_cast<double>(GetTickCount64()) * 1e-3 - wobbleStart;
	const float pulse = static_cast<float>(std::exp2(std::sin(2.0 * 3.14159265358979 * t / kWobblePeriodSeconds)));
	frame.wobble = (active && sceneWobble) ? pulse : 1.0f;
	frame.classWobble = (active && classWobbleOn) ? pulse : 1.0f;
	if (active) {
		frame.S = frame.P * frame.wobble;
		frame.invS = 1.0f / frame.S;
	} else {
		frame.S = 1.0f;
		frame.invS = 1.0f;
	}
}

float PhysicalLighting::Scale(Class a_class)
{
	const auto index = static_cast<uint32_t>(a_class);
	if (index >= kClassCount)
		return 1.0f;
	float f = 1.0f;
	if (frame.active) {
		f = frame.S;  // cal(class) = 1 in 52a
		if (classWobbleOn && static_cast<uint32_t>(classWobbleIndex) == index)
			f *= frame.classWobble;
		// Precision headroom only (never a look clamp): emitter, sun-quad and moon-disc classes stay below 2^14 / their peak buffer value at
		// f = 1 (half-float / R11G11B10 headroom). With 52a's values (P within 2^-8 .. 2^8, peaks <= 64) this never acts.
		switch (a_class) {
		case Class::SunDisc:
		case Class::MoonDisc:
		case Class::Emissive:
		case Class::Glow:
		case Class::FireMagic:
		case Class::EffectSelfLit:
			f = std::min(f, kPrecisionCeiling / kEmitterPeak);
			break;
		default:
			break;
		}
	}
	registry[index].lastFrame = frame.frame;
	registry[index].lastFactor = f;
	return f;
}

// ------------------------------------------------------------------------------------------------
// Engine light / ambient (written over the engine's values; the engine's kept and put back)
// ------------------------------------------------------------------------------------------------

void PhysicalLighting::ApplyEngineLights()
{
	auto* sm = globals::game::smState;
	if (!sm)
		return;
	const auto ll = globals::features::linearLighting.GetCommonBufferData();
	const bool linearOn = ll.enableLinearLighting != 0;

	// DALC: Color::Ambient raises it to ambientGamma, so the engine's (gamma-space) transform is scaled by f^(1 / ambientGamma).
	{
		const float f = Scale(Class::Ambient);
		const float gamma = linearOn && ll.ambientGamma > 1e-3f ? ll.ambientGamma : 1.0f;
		const float k = f == 1.0f ? 1.0f : SafePow(f, 1.0f / gamma);
		RE::NiTransform& engineTransform = sm->directionalAmbientTransform;
		const bool holdsOurs = dalcWritten && SameTransform(engineTransform, writtenDalc);
		if (!holdsOurs) {
			engineDalc = engineTransform;
			dalcWritten = false;
		}
		if (k != 1.0f) {
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					engineTransform.rotate.entry[r][c] = engineDalc.rotate.entry[r][c] * k;
			engineTransform.translate = engineDalc.translate * k;
			writtenDalc = engineTransform;
			dalcWritten = true;
		} else if (holdsOurs) {
			std::memcpy(engineTransform.rotate.entry, engineDalc.rotate.entry, sizeof(engineTransform.rotate.entry));
			engineTransform.translate = engineDalc.translate;
			dalcWritten = false;
		}
	}

	// Directional light: linear (Physical Sky's override) or gamma (Color::DirectionalLight raises it to lightGamma).
	if (auto* light = SunLight()) {
		Class cls = Class::InteriorDirectional;
		if (!Util::IsInterior()) {
			const int dominant = globals::features::skySync.loaded ? globals::features::skySync.DominantCaster() : 0;
			cls = (dominant == 1 || dominant == 2) ? Class::Moon : Class::Sun;
		}
		const float f = Scale(cls);
		const bool linearLight = ll.isDirLightLinear != 0;
		const float gamma = (!linearLight && linearOn && ll.lightGamma > 1e-3f) ? ll.lightGamma : 1.0f;
		const float k = f == 1.0f ? 1.0f : SafePow(f, 1.0f / gamma);
		auto& diffuse = light->GetLightRuntimeData().diffuse;
		const bool holdsOurs = diffuseWritten && dirLightObject == light && SameColor(diffuse, writtenDiffuse);
		if (!holdsOurs) {
			if (diffuseWritten && dirLightObject && dirLightObject != light) {
				// A different light object now: the old one is not ours to restore any more (it may be gone).
			}
			engineDiffuse = diffuse;
			dirLightObject = light;
			diffuseWritten = false;
		}
		if (k != 1.0f) {
			diffuse = RE::NiColor(engineDiffuse.red * k, engineDiffuse.green * k, engineDiffuse.blue * k);
			writtenDiffuse = diffuse;
			diffuseWritten = true;
		} else if (holdsOurs) {
			diffuse = engineDiffuse;
			diffuseWritten = false;
		}
	}
}

RE::NiColor PhysicalLighting::EngineDirLightDiffuse(const RE::NiDirectionalLight* a_light) const
{
	if (!a_light)
		return {};
	auto* light = const_cast<RE::NiDirectionalLight*>(a_light);
	const auto& diffuse = light->GetLightRuntimeData().diffuse;
	if (diffuseWritten && dirLightObject == a_light && SameColor(diffuse, writtenDiffuse))
		return engineDiffuse;
	return diffuse;
}

const RE::NiTransform& PhysicalLighting::EngineDalc() const
{
	static RE::NiTransform empty{};
	auto* sm = globals::game::smState;
	if (!sm)
		return empty;
	const RE::NiTransform& engineTransform = sm->directionalAmbientTransform;
	if (dalcWritten && SameTransform(engineTransform, writtenDalc))
		return engineDalc;
	return engineTransform;
}

RE::NiPoint3 PhysicalLighting::EngineDalcTranslate() const
{
	return EngineDalc().translate;
}

// ------------------------------------------------------------------------------------------------
// FeatureData
// ------------------------------------------------------------------------------------------------

void PhysicalLighting::PatchFeatureData(unsigned char* a_data, size_t a_size)
{
	const auto& o = GetFeatureDataUnitOffsets();
	if (!a_data || a_size < o.total)
		return;

	// Light values carried in FeatureData.
	if (frame.active) {
		const float sky = Scale(Class::Sky);
		ScaleFloat3(a_data, a_size, o.sunlightColor, sky);
		ScaleFloat3(a_data, a_size, o.masserColor, sky);
		ScaleFloat3(a_data, a_size, o.secundaColor, sky);
		const float glow = Scale(Class::NightGlow);
		ScaleFloat3(a_data, a_size, o.nightBaseUpper, glow);
		ScaleFloat3(a_data, a_size, o.nightBaseHorizon, glow);
		ScaleFloat3(a_data, a_size, o.nightBaseLower, glow);
		const float moonDisc = Scale(Class::MoonDisc);  // after Physical Sky's [1, cap] clamp of the disc scale (precision only)
		ScaleFloat(a_data, a_size, o.masserDiskScale, moonDisc);
		ScaleFloat(a_data, a_size, o.secundaDiskScale, moonDisc);
		ScaleFloat3(a_data, a_size, o.cloudSunColor, Scale(Class::Sun));
		const float moon = Scale(Class::Moon);
		ScaleFloat3(a_data, a_size, o.cloudMasserColor, moon);
		ScaleFloat3(a_data, a_size, o.cloudSecundaColor, moon);
		ScaleFloat(a_data, a_size, o.fogSkyLight, Scale(Class::Fog));
		ScaleFloat(a_data, a_size, o.pointLightMult, Scale(Class::Lamps));
		ScaleFloat(a_data, a_size, o.emitColorMult, Scale(Class::Emissive));
		ScaleFloat(a_data, a_size, o.glowmapMult, Scale(Class::Glow));
	}

	// Shader scalars (exactly 1.0f while inactive).
	uint32_t physSkyEnabled = 0;
	std::memcpy(&physSkyEnabled, a_data + o.physSkyEnabled, sizeof(physSkyEnabled));
	const auto ll = globals::features::linearLighting.GetCommonBufferData();
	const bool linearOn = ll.enableLinearLighting != 0;
	WriteFloat(a_data, a_size, o.padCharacterLight, Scale(Class::CharacterLight));
	WriteFloat(a_data, a_size, o.padSnowRim, Scale(Class::SnowRim));
	WriteFloat(a_data, a_size, o.padFog, Scale(Class::Fog));
	WriteFloat(a_data, a_size, o.padSkyDome, Scale(Class::Sky));
	WriteFloat(a_data, a_size, o.padSkyStars, Scale(Class::Stars));
	WriteFloat(a_data, a_size, o.padSkySunDisc, Scale(Class::SunDisc));
	// Moon discs: with Physical Sky the disc scale above carries the class; without it the shader scales the disc itself.
	{
		const float moonDisc = Scale(Class::MoonDisc);
		WriteFloat(a_data, a_size, o.padSkyMoonBase, physSkyEnabled ? 1.0f : moonDisc);
	}
	WriteFloat(a_data, a_size, o.padSkyCloud, Scale(Class::Sky));
	WriteFloat(a_data, a_size, o.padWaterGlint, frame.active ? 1.0f : 0.0f);
	WriteFloat(a_data, a_size, o.padWaterBody, Scale(Class::Water));
	WriteFloat(a_data, a_size, o.padWaterFallback, Scale(Class::Sky));
	WriteFloat(a_data, a_size, o.padPrecipitation, Scale(Class::Precipitation));
	WriteFloat(a_data, a_size, o.padSparkle, Scale(Class::SnowSparkle));
	WriteFloat(a_data, a_size, o.padFrameS, frame.S);
	WriteFloat(a_data, a_size, o.padFrameInvS, frame.invS);
	// The vanilla lens flare is composited through Color::GammaToLinear (pow 1.6) with Linear Lighting: its output carries S^(1 / 1.6).
	WriteFloat(a_data, a_size, o.padFlareOut, frame.S == 1.0f ? 1.0f : (linearOn ? SafePow(frame.S, 1.0f / 1.6f) : frame.S));
}

// ------------------------------------------------------------------------------------------------
// Other carriers
// ------------------------------------------------------------------------------------------------

float PhysicalLighting::LightFadeScale(RE::NiLight* a_light, bool a_linear)
{
	if (!frame.active)
		return 1.0f;
	if (a_light && WindowLight::IsWindowLight(a_light)) {
		const float window = Scale(Class::Window);
		if (a_linear)
			return window;
		const float lamps = Scale(Class::Lamps);  // already in pointLightMult
		return lamps > 0.0f ? window / lamps : 1.0f;
	}
	if (a_linear)
		return Scale(Class::LampsISL);
	return 1.0f;
}

float PhysicalLighting::GlassColorScale()
{
	if (!frame.active)
		return 1.0f;
	const float window = Scale(Class::Window);
	const float emissive = Scale(Class::Emissive);  // already in emitColorMult
	const float ratio = emissive > 0.0f ? window / emissive : 1.0f;
	if (ratio == 1.0f)
		return 1.0f;
	const auto ll = globals::features::linearLighting.GetCommonBufferData();
	const float gamma = ll.enableLinearLighting && ll.emitColorGamma > 1e-3f ? ll.emitColorGamma : 1.0f;
	return SafePow(ratio, 1.0f / gamma);
}

float PhysicalLighting::CubemapHistoryScale(int a_which)
{
	const int i = std::clamp(a_which, 0, 1);
	const float ratio = frame.S / cubemapLastS[i];
	cubemapLastS[i] = frame.S;
	cubemapLastFrame[i] = frame.frame;
	return std::isfinite(ratio) && ratio > 0.0f ? ratio : 1.0f;
}

PhysicalLighting::EffectScalars PhysicalLighting::GetEffectScalars()
{
	EffectScalars s{};
	s.selfLit = Scale(Class::EffectSelfLit);
	s.fire = Scale(Class::FireMagic);
	s.unlit = Scale(Class::Precipitation);
	s.dLight = Scale(Class::Ambient);
	s.fog = Scale(Class::Fog);
	s.normDiv = frame.invS;  // multiplied in the shader (x 1.0f exactly off)
	if (frame.active) {
		const auto ll = globals::features::linearLighting.GetCommonBufferData();
		const float gamma = ll.enableLinearLighting && ll.ambientGamma > 1e-3f ? ll.ambientGamma : 1.0f;
		const float f = s.dLight;
		s.ambientRaw = f == 1.0f ? 1.0f : f / SafePow(f, 1.0f / gamma);  // raw DALC readers get f^(1/gamma) from the engine transform
	}
	return s;
}

// ------------------------------------------------------------------------------------------------
// Light meter
// ------------------------------------------------------------------------------------------------

void PhysicalLighting::SetupResources()
{
	meterOut = std::make_unique<StructuredBuffer>(StructuredBufferDesc<float4>(kMeterSlots, false), kMeterSlots);
	meterOut->CreateUAV();
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(float4) * kMeterSlots;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (auto& b : meterStaging)
		DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, b.put()));
	meterCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<MeterCBData>());
	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxAnisotropy = 1;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&samplerDesc, meterSampler.put()));
}

void PhysicalLighting::ClearShaderCache()
{
	meterCS = nullptr;
	meterCompileFailed = false;
}

bool PhysicalLighting::EnsureMeterShader()
{
	if (!meterCS && !meterCompileFailed) {
		// (52d) The sun's visibility terms exactly as deferred Lighting has them: the same headers, only for the loaded features.
		std::vector<std::pair<const char*, const char*>> defines;
		if (globals::features::screenSpaceShadows.loaded)
			defines.push_back({ "SCREEN_SPACE_SHADOWS", nullptr });
		if (globals::features::terrainShadows.loaded)
			defines.push_back({ "TERRAIN_SHADOWS", nullptr });
		if (globals::features::cloudShadows.loaded)
			defines.push_back({ "CLOUD_SHADOWS", nullptr });
		if (globals::features::exponentialHeightFog.loaded)
			defines.push_back({ "EXP_HEIGHT_FOG", nullptr });
		meterCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\PhysicalLighting\\MeterCS.hlsl", defines, "cs_5_0")));
		if (!meterCS) {
			meterCompileFailed = true;
			logger::warn("[Physical Lighting] MeterCS failed to compile; the light meter is unavailable");
		}
	}
	return meterCS != nullptr;
}

void PhysicalLighting::DispatchMeterPre(ID3D11ShaderResourceView* a_main, ID3D11ShaderResourceView* a_albedo, ID3D11ShaderResourceView* a_normalRoughness,
	ID3D11ShaderResourceView* a_masks, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_shadowMask, ID3D11ShaderResourceView* a_ssgiAo,
	ID3D11ShaderResourceView* a_reflectance)
{
	if (!meterOn || !meterOut || !meterCB || frame.menuExcluded || !globals::state->inWorld)
		return;
	if (!EnsureMeterShader())
		return;
	auto context = globals::d3d::context;
	// (52e) Every CS slot this pass touches comes back as it was (the composite right after relies on b12 bound at the top of
	// DeferredPasses; 52d nulled it).
	const MeterCsBindings saved(context);

	MeterCBData cb{};
	cb.mode = 0;
	if (a_ssgiAo)
		cb.flags |= 1u;
	if (globals::features::screenSpaceGI.loaded && !Batch37b::SsgiAoSparesDirectActive())
		cb.flags |= 2u;  // DeferredCompositeCS: SSGI && !SSGI_AO_SPARES_DIRECT -> the rest of MAIN x sqrt(MultiBounceAO)
	if (a_reflectance)
		cb.flags |= 4u;  // (52e) t8 = the reflectance target (Vanilla Fresnel's 1 - R on the G-buffer albedo)
	// (52g) The spot: a disk of meterSpotPercent of the render width, read on a grid of at most 129 x 129 points.
	auto renderer = globals::game::renderer;
	ID3D11ShaderResourceView* waterMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kNORMAL_TAAMASK_SSRMASK_DOWNSAMPLED].SRV;
	if (waterMask)
		cb.flags |= 8u;  // last frame's water SSR normal / mask target: z > 0 on water (ISReflectionsRayTracing's own test)
	if (globals::features::subsurfaceScattering.loaded)
		cb.flags |= 16u;  // Lighting writes Masks.xy for skin only with Subsurface Scattering
	if (globals::features::vanillaFresnel.loaded && globals::features::vanillaFresnel.settings.Enable && meterSurface == 0)
		cb.flags |= 32u;
	{
		const float renderWidth = static_cast<float>(Util::ConvertToDynamic(globals::state->screenSize).x);
		cb.spotRadius = std::max(0.5f * std::clamp(meterSpotPercent, 1.0f, 15.0f) * 0.01f * renderWidth, 1.0f);
		cb.sampleStep = static_cast<uint32_t>(std::max(1.0f, std::ceil(cb.spotRadius / 64.0f)));
		cb.depthTolerance = kMeterDepthTolerance;
		cb.sunScale = meterSunScale * frame.S;
		cb.lampScale = meterLampScale * frame.S;
		// The cell's water height at the spot (the last reading's point, else the camera): what lies below it is under water.
		if (!Util::IsInterior()) {
			RE::NiPoint3 cam{};
			if (auto* pc = RE::PlayerCamera::GetSingleton(); pc && pc->cameraRoot)
				cam = pc->cameraRoot->world.translate;
			RE::NiPoint3 at = cam;
			if (!meterWindow.empty()) {
				const auto& p = meterWindow.back().position;
				at = { cam.x + p.x, cam.y + p.y, cam.z + p.z };
			}
			if (auto* tes = RE::TES::GetSingleton()) {
				if (auto* cell = tes->GetCell(at)) {
					const float waterHeight = cell->GetExteriorWaterHeight();
					if (std::isfinite(waterHeight) && waterHeight > -1e6f && waterHeight < 1e6f) {
						cb.waterHeight = waterHeight;
						cb.flags |= 64u;
					}
				}
			}
		}
	}
	meterCB->Update(cb);

	// What deferred Lighting read for its contact (t45), cloud (t25) and terrain (t60) shadows: the pixel-shader bindings of this frame.
	ID3D11ShaderResourceView* sss = nullptr;
	ID3D11ShaderResourceView* cloud = nullptr;
	ID3D11ShaderResourceView* terrain = nullptr;
	context->PSGetShaderResources(45, 1, &sss);
	context->PSGetShaderResources(25, 1, &cloud);
	context->PSGetShaderResources(60, 1, &terrain);

	ID3D11Buffer* perFrame = *globals::game::perFrame;
	context->CSSetConstantBuffers(12, 1, &perFrame);
	ID3D11Buffer* cbBuffer = meterCB->CB();
	context->CSSetConstantBuffers(0, 1, &cbBuffer);
	ID3D11SamplerState* sampler = meterSampler.get();
	context->CSSetSamplers(0, 1, &sampler);
	ID3D11ShaderResourceView* srvs[10] = { a_main, a_albedo, a_normalRoughness, a_masks, nullptr, a_depth, a_shadowMask, a_ssgiAo, a_reflectance, waterMask };
	context->CSSetShaderResources(0, 10, srvs);
	context->CSSetShaderResources(25, 1, &cloud);
	context->CSSetShaderResources(45, 1, &sss);
	context->CSSetShaderResources(60, 1, &terrain);
	ID3D11UnorderedAccessView* uav = meterOut->UAV();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(meterCS.get(), nullptr, 0);
	context->Dispatch(1, 1, 1);

	for (auto* view : { sss, cloud, terrain })
		if (view)
			view->Release();  // the Get calls AddRef'd them; the bindings keep their own references
	meterPreFrame = frame.frame;
}  // `saved` puts back CB b0 / b12, s0, t0-t8, t25, t45, t60, u0 and the CS shader

void PhysicalLighting::DispatchMeterPost(ID3D11ShaderResourceView* a_main, ID3D11ShaderResourceView* a_specular)
{
	if (!meterOn || !meterOut || !meterCB || frame.menuExcluded || !globals::state->inWorld || meterPreFrame != frame.frame)
		return;
	if (!EnsureMeterShader())
		return;
	auto context = globals::d3d::context;
	ID3D11UnorderedAccessView* uav = meterOut->UAV();
	{
		const MeterCsBindings saved(context);  // (52e) as the pre pass: nothing the passes after it rely on is changed
		MeterCBData cb{};
		cb.mode = 1;
		// (52g) the same spot as the pre pass (sky left out)
		const float renderWidth = static_cast<float>(Util::ConvertToDynamic(globals::state->screenSize).x);
		cb.spotRadius = std::max(0.5f * std::clamp(meterSpotPercent, 1.0f, 15.0f) * 0.01f * renderWidth, 1.0f);
		cb.sampleStep = static_cast<uint32_t>(std::max(1.0f, std::ceil(cb.spotRadius / 64.0f)));
		meterCB->Update(cb);
		ID3D11Buffer* perFrame = *globals::game::perFrame;
		context->CSSetConstantBuffers(12, 1, &perFrame);
		ID3D11Buffer* cbBuffer = meterCB->CB();
		context->CSSetConstantBuffers(0, 1, &cbBuffer);
		ID3D11ShaderResourceView* depth = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV;
		ID3D11ShaderResourceView* srvs[6] = { a_main, nullptr, nullptr, nullptr, a_specular, depth };
		context->CSSetShaderResources(0, 6, srvs);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(meterCS.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
	}

	winrt::com_ptr<ID3D11Resource> source;
	uav->GetResource(source.put());
	context->CopyResource(meterStaging[meterRingIndex].get(), source.get());
	meterPending[meterRingIndex] = true;
	meterFrameOf[meterRingIndex] = frame.frame;
	meterSOf[meterRingIndex] = frame.S;
	meterPOf[meterRingIndex] = frame.P;
	meterRingIndex = (meterRingIndex + 1) % kRing;
}

void PhysicalLighting::ReadMeterResults()
{
	auto context = globals::d3d::context;
	// Newest finished slot, without waiting.
	for (int age = 1; age <= kRing; ++age) {
		const int index = (meterRingIndex - age + kRing * 2) % kRing;
		if (!meterPending[index])
			continue;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(context->Map(meterStaging[index].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
			continue;
		float4 raw[kMeterSlots];
		std::memcpy(raw, mapped.pData, sizeof(raw));
		context->Unmap(meterStaging[index].get(), 0);
		// Older pending slots are superseded.
		for (int k = 0; k < kRing; ++k)
			if (meterFrameOf[k] <= meterFrameOf[index])
				meterPending[k] = false;
		// (52g) A spot with no usable pixel (all sky / water / skin) gives no sample; the panel says so.
		meterNoPixels = !(raw[13].x >= 0.5f);
		if (meterNoPixels)
			return;
		MeterSample sample;
		sample.S = meterSOf[index] > 0.f ? meterSOf[index] : 1.f;
		sample.P = meterPOf[index];
		sample.frame = meterFrameOf[index];
		sample.time = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		if (BuildSample(raw, sample))
			AddSample(sample);
		return;
	}
}

bool PhysicalLighting::BuildSample(const float4* a_raw, MeterSample& s) const
{
	static_assert(sizeof(MeterSample::raw) / sizeof(float4) == kMeterSlots);
	for (uint32_t i = 0; i < kMeterSlots; ++i)
		s.raw[i] = a_raw[i];
	const float invS = 1.0f / s.S;
	auto f3 = [](const float4& v) { return float3{ v.x, v.y, v.z }; };
	// S-free GPU values (lit, Masks.z, the after-AO luminance, the final picture and the direct specular carry S).
	s.litPre = f3(a_raw[0]) * invS;
	s.ambientY = a_raw[0].w * invS;
	s.albedo = f3(a_raw[1]);
	s.ao = a_raw[1].w;
	s.normal = f3(a_raw[2]);
	s.position = f3(a_raw[3]);
	s.depth = a_raw[3].w;
	s.nl = a_raw[4].x;
	s.shadowMask = a_raw[4].y;
	s.contact = a_raw[4].z;
	s.cloud = a_raw[4].w;
	s.terrain = a_raw[5].x;
	s.fog = a_raw[5].y;
	s.visibility = a_raw[5].z;
	s.restAfterAoY = a_raw[6].x * invS;
	s.directKeep = a_raw[6].y;
	s.ambientKeep = a_raw[6].z;
	s.ambientAfterAoY = a_raw[6].w * invS;
	s.albedoVf = f3(a_raw[11]);  // (52e)
	s.reflectanceY = a_raw[11].w;
	s.litPost = f3(a_raw[8]) * invS;
	s.spec = f3(a_raw[9]) * invS;
	s.centreShadow = std::clamp(a_raw[10].x, 0.f, 1.f);
	// (52g) The spot: albedo-weighted visibility / N.L (slot 12), counts and the per-pixel ratio (13-15).
	s.visibility = a_raw[12].x;
	s.visibilityVf = a_raw[12].y;
	s.nl = a_raw[12].z;
	s.nlVf = a_raw[12].w;
	s.spotUsed = a_raw[13].x;
	s.spotTotal = a_raw[13].y;
	{
		const float mean = a_raw[13].z, meanSq = a_raw[13].w;
		s.spatialSpread = mean > 1e-6f ? 100.f * std::sqrt(std::max(meanSq - mean * mean, 0.f)) / mean : 0.f;
	}
	s.spotSky = a_raw[14].x;
	s.spotWater = a_raw[14].y;
	s.spotSkin = a_raw[14].z;
	s.spotMedianDepth = a_raw[14].w;
	s.spotRadiusPx = a_raw[15].x;
	for (const float v : { s.litPre.x, s.ambientY, s.albedo.y, s.position.x, s.visibility, s.visibilityVf, s.litPost.y, s.albedoVf.y, s.spatialSpread })
		if (!std::isfinite(v))
			return false;

	float3 n = s.normal;
	const float nLen = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
	n = nLen > 1e-6f ? n / nLen : float3{ 0.f, 0.f, 1.f };
	const float3 rel = s.position;

	const auto ll = globals::features::linearLighting.GetCommonBufferData();
	s.linearLighting = ll.enableLinearLighting != 0;
	s.vdm = ll.enableLinearLighting ? ll.vanillaDiffuseMult : 1.0f;

	// (52e) Vanilla Fresnel on (its G-buffer albedo carries 1 - R); wet surfaces: the reflectance target holds max(R, the water film's R).
	{
		auto& vf = globals::features::vanillaFresnel;
		s.vanillaFresnel = vf.loaded && vf.settings.Enable;
		auto& wet = globals::features::wetnessEffects;
		if (s.vanillaFresnel && wet.loaded && wet.settings.EnableWetnessEffects) {
			bool wetPossible = wet.GetCharacterRainIntensity() > 0.001f;
			if (!wetPossible && !Util::IsInterior()) {
				RE::NiPoint3 cam{};
				if (auto* pc = RE::PlayerCamera::GetSingleton(); pc && pc->cameraRoot)
					cam = pc->cameraRoot->world.translate;
				const RE::NiPoint3 hit = { cam.x + s.position.x, cam.y + s.position.y, cam.z + s.position.z };
				if (auto* tes = RE::TES::GetSingleton()) {
					if (auto* cell = tes->GetCell(hit)) {
						const float waterHeight = cell->GetExteriorWaterHeight();
						// Lighting: shore wetness within ShoreRange of the water height (and everything below it).
						wetPossible = std::isfinite(waterHeight) && waterHeight > -1e6f && hit.z - waterHeight < static_cast<float>(wet.settings.ShoreRange);
					}
				}
			}
			s.wetPossible = wetPossible;
		}
	}

	// Directional: engine colour (unscaled) as Lighting converts it; the atmosphere's transmittance toward the light as PhysSky::SampleTr
	// (Physical Sky's CPU copy of its transmittance LUT; 1 while Physical Sky is off). Shadows / N.L come per pixel from the GPU.
	if (auto* light = SunLight()) {
		const RE::NiColor c0 = EngineDirLightDiffuse(light);
		const float fade = light->GetLightRuntimeData().fade;
		float sunlightScale = 1.f;
		if (auto* ism = RE::ImageSpaceManager::GetSingleton())
			sunlightScale = !globals::game::isVR ? ism->GetRuntimeData().data.baseData.hdr.sunlightScale : ism->GetVRRuntimeData().data.baseData.hdr.sunlightScale;
		float3 c = { c0.red * fade * sunlightScale, c0.green * fade * sunlightScale, c0.blue * fade * sunlightScale };
		if (ll.enableLinearLighting && !ll.isDirLightLinear) {
			const float llm = (!Util::IsInterior() && ll.dirLightMult > 1e-5f) ? ll.dirLightMult : 1.f;
			auto conv = [&](float v) { return SafePow(std::max(v / llm, 0.f), ll.lightGamma) * ll.lightMult * ll.directionalLightMult * llm; };
			c = { conv(c.x), conv(c.y), conv(c.z) };
		}
		const auto& d = light->GetWorldDirection();
		float3 toLight = { -d.x, -d.y, -d.z };
		const float len = std::sqrt(toLight.x * toLight.x + toLight.y * toLight.y + toLight.z * toLight.z);
		if (len > 1e-6f)
			toLight = toLight / len;
		float3 tr = { 1.f, 1.f, 1.f };
		if (auto& physSky = globals::features::physicalSky; physSky.loaded && !Util::IsInterior())
			tr = physSky.ComputeLightTransmittance(toLight);
		s.sunLum = Lum(c);
		s.sunTrLum = Lum(c.x * tr.x, c.y * tr.y, c.z * tr.z);
		const int dominant = globals::features::skySync.loaded ? globals::features::skySync.DominantCaster() : 0;
		s.directionalIsSun = !(dominant == 1 || dominant == 2);
	}

	// DALC on its own at the normal (engine, unscaled).
	{
		const auto& t = EngineDalc();
		float3 a = {
			t.rotate.entry[0][0] * n.x + t.rotate.entry[0][1] * n.y + t.rotate.entry[0][2] * n.z + t.translate.x,
			t.rotate.entry[1][0] * n.x + t.rotate.entry[1][1] * n.y + t.rotate.entry[1][2] * n.z + t.translate.y,
			t.rotate.entry[2][0] * n.x + t.rotate.entry[2][1] * n.y + t.rotate.entry[2][2] * n.z + t.translate.z,
		};
		const float g = ll.enableLinearLighting ? ll.ambientGamma : 1.f;
		a = { SafePow(std::max(a.x, 0.f), g), SafePow(std::max(a.y, 0.f), g), SafePow(std::max(a.z, 0.f), g) };
		auto& ibl = globals::features::ibl;
		const float amount = (ibl.loaded && ibl.settings.EnableDiffuseIBL && (!Util::IsInterior() || ibl.settings.EnableInterior)) ? ibl.settings.DALCAmount : 1.f;
		s.dalcLum = Lum(a) * amount;
	}

	// Lamps: the scene's point lights as Light Limit Fix fills them (Inverse Square Lighting included), unshadowed, x N.L.
	{
		float sum = 0.f;
		int count = 0;
		RE::NiPoint3 cam{};
		if (auto* pc = RE::PlayerCamera::GetSingleton(); pc && pc->cameraRoot)
			cam = pc->cameraRoot->world.translate;
		const RE::NiPoint3 pos = { cam.x + rel.x, cam.y + rel.y, cam.z + rel.z };
		auto visit = [&](const RE::NiPointer<RE::BSLight>& e) {
			auto* bsLight = e.get();
			auto* niLight = bsLight ? bsLight->light.get() : nullptr;
			if (!niLight)
				return;
			LightLimitFix::LightData d{};
			LightLimitFix::FillLightData(bsLight, niLight, d);
			const RE::NiPoint3 lp = niLight->world.translate;
			float3 toL = { lp.x - pos.x, lp.y - pos.y, lp.z - pos.z };
			const float dist = std::sqrt(toL.x * toL.x + toL.y * toL.y + toL.z * toL.z);
			if (dist >= d.radius || d.radius <= 0.f)
				return;
			float att;
			if (globals::features::inverseSquareLighting.loaded) {
				const bool enabled = !d.lightFlags.any(LightLimitFix::LightFlags::Disabled);
				const bool invSqFlag = d.lightFlags.any(LightLimitFix::LightFlags::InverseSquare);
				constexpr float kScaledUnitsSq = 0.8f * 70.f * 70.f;
				float invSq = kScaledUnitsSq / (dist * dist + d.sizeBias);
				const float tt = std::clamp((d.radius - dist) * d.fadeZone, 0.f, 1.f);
				invSq *= tt * tt * (3.f - 2.f * tt);
				const float fi = std::clamp(dist * d.invRadius, 0.f, 1.f);
				const float reg = 1.f - fi * fi;
				const DirectX::PackedVector::HALF hx = static_cast<DirectX::PackedVector::HALF>(d.falloffBlend >> 16);
				const DirectX::PackedVector::HALF hy = static_cast<DirectX::PackedVector::HALF>(d.falloffBlend & 0xFFFF);
				const float fx = DirectX::PackedVector::XMConvertHalfToFloat(hx), fy = DirectX::PackedVector::XMConvertHalfToFloat(hy);
				att = enabled ? ((invSqFlag ? invSq : reg) + (fy * invSq - fx * reg)) : 0.f;
			} else {
				const float fi = std::clamp(dist / d.radius, 0.f, 1.f);
				att = 1.f - fi * fi;
			}
			if (att <= 1e-5f)
				return;
			const bool linear = d.lightFlags.any(LightLimitFix::LightFlags::Linear);
			float3 c = d.color;
			if (ll.enableLinearLighting && !linear) {
				auto conv = [&](float v) { return SafePow(std::max(v, 0.f), ll.lightGamma) * ll.lightMult * ll.pointLightMult; };
				c = { conv(c.x), conv(c.y), conv(c.z) };
			}
			const float nl = dist > 1e-3f ? std::max((n.x * toL.x + n.y * toL.y + n.z * toL.z) / dist, 0.f) : 1.f;
			sum += Lum(c) * att * d.fade * nl;
			++count;
		};
		if (auto* ssn = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr) {
			for (auto& e : ssn->GetRuntimeData().activeLights)
				visit(e);
			for (auto& e : ssn->GetRuntimeData().activeShadowLights)
				visit(e);
		}
		s.lampSum = sum;
		s.lampCount = count;
	}
	return true;
}

void PhysicalLighting::AddSample(const MeterSample& a_sample)
{
	// Reset when the aim moves: against the window's mean hit point (camera-relative), the direction turned by more than 1 degree or
	// the hit point / distance moved by more than 5 % of the distance; also when the readings stopped for half a second (menu, loading).
	auto length = [](const float3& v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); };
	bool reset = meterWindow.empty() || a_sample.time - meterWindow.back().time > 0.5;
	if (!reset) {
		float3 meanRel{};
		for (const auto& w : meterWindow)
			meanRel += w.position;
		meanRel = meanRel / static_cast<float>(meterWindow.size());
		const float dMean = length(meanRel), dNow = length(a_sample.position);
		if (dMean > 1e-3f && dNow > 1e-3f) {
			const float cosAngle = (meanRel.x * a_sample.position.x + meanRel.y * a_sample.position.y + meanRel.z * a_sample.position.z) / (dMean * dNow);
			// (52g) With a spot the reading barely changes for a small aim movement: the window starts over only once the aim moved by more
			// than a quarter of the spot's diameter (at least 1 degree), or the distance by more than 5 % (10 % with a large spot).
			float fovDeg = 75.f;
			if (auto* pc = RE::PlayerCamera::GetSingleton(); pc && pc->GetRuntimeData2().worldFOV > 1.f)
				fovDeg = pc->GetRuntimeData2().worldFOV;
			const float turnDeg = std::max(1.0f, 0.25f * std::clamp(meterSpotPercent, 1.0f, 15.0f) * 0.01f * fovDeg);
			const float cosTurn = std::cos(turnDeg * 0.0174533f);
			const float move = turnDeg > 1.5f ? 0.10f : 0.05f;
			reset = cosAngle < cosTurn || length(a_sample.position - meanRel) > std::max(move, std::tan(turnDeg * 0.0174533f)) * dMean ||
			        std::abs(dNow - dMean) > move * dMean;
		}
	}
	if (reset) {
		meterWindow.clear();
		meterWindowStart = a_sample.time;
	}
	meterWindow.push_back(a_sample);
	while (meterWindow.size() > 1 && a_sample.time - meterWindow.front().time > kMeterWindowSeconds)
		meterWindow.pop_front();
	ComputeWindowReading();
}

void PhysicalLighting::ComputeWindowReading()
{
	namespace M = PhysicalLightingMeterMath;
	if (meterWindow.empty())
		return;
	const auto surface = meterSurface == 1 ? M::Surface::TruePBR : M::Surface::Vanilla;
	auto inputs = [](const MeterSample& s) {
		M::Inputs in;
		// (52e) G-buffer ratios in the YCoCg Y of Masks.z; the final picture stays Rec. 709 luminance.
		in.litPreY = M::GBufferY(s.litPre.x, s.litPre.y, s.litPre.z);
		in.ambientY = s.ambientY;
		in.albedoY = M::GBufferY(s.albedo.x, s.albedo.y, s.albedo.z);
		in.albedoVfY = M::GBufferY(s.albedoVf.x, s.albedoVf.y, s.albedoVf.z);
		in.vanillaFresnel = s.vanillaFresnel;
		in.litPostY = Lum(s.litPost);
		in.restAfterAoY = s.restAfterAoY;
		in.ambientAfterAoY = s.ambientAfterAoY;
		in.nl = s.nl;
		in.visibility = s.visibility;
		in.nlVf = s.nlVf;  // (52g)
		in.visibilityVf = s.visibilityVf;
		in.sunLum = s.sunLum;
		in.sunTrLum = s.sunTrLum;
		in.lampSum = s.lampSum;
		in.dalcLum = s.dalcLum;
		in.vdm = s.vdm;
		in.linearLighting = s.linearLighting;
		return in;
	};

	// Window mean of every component (before the divisions); the per-frame readings only give the spread.
	M::Spread spMeasured, spSun, spAmbient, spLuminance;
	MeterSample mean;
	mean.S = mean.P = 0.f;
	mean.depth = mean.shadowMask = mean.contact = mean.cloud = mean.terrain = mean.fog = 0.f;
	mean.ao = mean.directKeep = mean.ambientKeep = mean.centreShadow = mean.vdm = 0.f;
	mean.nlVf = mean.visibilityVf = mean.spotUsed = mean.spotTotal = mean.spotSky = mean.spotWater = mean.spotSkin = 0.f;  // (52g)
	mean.spotMedianDepth = mean.spotRadiusPx = mean.spatialSpread = 0.f;
	int lampCount = 0;
	bool wetPossible = false;
	for (const auto& s : meterWindow) {
		mean.litPre += s.litPre;
		mean.albedo += s.albedo;
		mean.albedoVf += s.albedoVf;
		mean.litPost += s.litPost;
		mean.spec += s.spec;
		mean.normal += s.normal;
		mean.position += s.position;
		using Item = std::pair<float*, float>;
		const Item items[] = { { &mean.ambientY, s.ambientY }, { &mean.restAfterAoY, s.restAfterAoY }, { &mean.ambientAfterAoY, s.ambientAfterAoY },
				 { &mean.reflectanceY, s.reflectanceY }, { &mean.depth, s.depth }, { &mean.nl, s.nl },
				 { &mean.shadowMask, s.shadowMask }, { &mean.contact, s.contact }, { &mean.cloud, s.cloud }, { &mean.terrain, s.terrain },
				 { &mean.fog, s.fog }, { &mean.visibility, s.visibility }, { &mean.ao, s.ao }, { &mean.directKeep, s.directKeep },
				 { &mean.ambientKeep, s.ambientKeep }, { &mean.centreShadow, s.centreShadow }, { &mean.sunLum, s.sunLum },
				 { &mean.sunTrLum, s.sunTrLum }, { &mean.lampSum, s.lampSum }, { &mean.dalcLum, s.dalcLum }, { &mean.vdm, s.vdm },
					 { &mean.S, s.S }, { &mean.P, s.P }, { &mean.nlVf, s.nlVf }, { &mean.visibilityVf, s.visibilityVf },
					 { &mean.spotUsed, s.spotUsed }, { &mean.spotTotal, s.spotTotal }, { &mean.spotSky, s.spotSky }, { &mean.spotWater, s.spotWater },
					 { &mean.spotSkin, s.spotSkin }, { &mean.spotMedianDepth, s.spotMedianDepth }, { &mean.spotRadiusPx, s.spotRadiusPx },
					 { &mean.spatialSpread, s.spatialSpread } };
		for (const auto& [dst, src] : items)
			*dst += src;
		lampCount = std::max(lampCount, s.lampCount);
		wetPossible = wetPossible || s.wetPossible;
		const auto o = M::Compute(inputs(s), surface, kR0);
		spMeasured.Add(o.eMeasured);
		spSun.Add(o.eDirectional);
		spAmbient.Add(o.eAmbient);
		spLuminance.Add(o.luminance);
	}
	const float inv = 1.0f / static_cast<float>(meterWindow.size());
	for (float3* v : { &mean.litPre, &mean.albedo, &mean.albedoVf, &mean.litPost, &mean.spec, &mean.normal, &mean.position })
		*v = *v * inv;
	for (float* v : { &mean.ambientY, &mean.restAfterAoY, &mean.ambientAfterAoY, &mean.reflectanceY, &mean.depth, &mean.nl, &mean.shadowMask, &mean.contact, &mean.cloud, &mean.terrain, &mean.fog,
			 &mean.visibility, &mean.ao, &mean.directKeep, &mean.ambientKeep, &mean.centreShadow, &mean.sunLum, &mean.sunTrLum, &mean.lampSum,
			 &mean.dalcLum, &mean.vdm, &mean.S, &mean.P, &mean.nlVf, &mean.visibilityVf, &mean.spotUsed, &mean.spotTotal, &mean.spotSky,
			 &mean.spotWater, &mean.spotSkin, &mean.spotMedianDepth, &mean.spotRadiusPx, &mean.spatialSpread })
		*v *= inv;
	const auto& last = meterWindow.back();
	mean.linearLighting = last.linearLighting;
	mean.vanillaFresnel = last.vanillaFresnel;
	mean.directionalIsSun = last.directionalIsSun;

	const auto o = M::Compute(inputs(mean), surface, kR0);
	Reading r;
	r.valid = true;
	r.frame = last.frame;
	r.windowSeconds = kMeterWindowSeconds;
	r.samples = static_cast<int>(meterWindow.size());
	r.windowSpan = static_cast<float>(last.time - meterWindow.front().time);
	r.full = meterWindowStart >= 0.0 && last.time - meterWindowStart >= kMeterWindowSeconds * 0.95;
	r.spreadMeasured = spMeasured.Pct();
	r.spreadSun = spSun.Pct();
	r.spreadAmbient = spAmbient.Pct();
	r.spreadLuminance = spLuminance.Pct();
	r.rawLitPre = mean.litPre;
	r.rawAlbedo = mean.albedo;
	r.rawLitPost = mean.litPost;
	r.rawSpecular = mean.spec;
	{
		const float3 n = mean.normal;
		const float l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
		r.normalWS = l > 1e-6f ? n / l : n;
	}
	r.rawMasksAmbientY = mean.ambientY;
	r.rawShadow = mean.shadowMask;
	r.depth = mean.depth;
	r.distance = std::sqrt(mean.position.x * mean.position.x + mean.position.y * mean.position.y + mean.position.z * mean.position.z);
	r.lastLitPre = { last.raw[0].x, last.raw[0].y, last.raw[0].z };
	r.lastAlbedo = { last.raw[1].x, last.raw[1].y, last.raw[1].z };
	r.lastLitPost = { last.raw[8].x, last.raw[8].y, last.raw[8].z };
	r.lastSpecular = { last.raw[9].x, last.raw[9].y, last.raw[9].z };
	r.lastMasksAmbientY = last.raw[0].w;
	r.lastCentreShadow = last.centreShadow;
	r.lastS = last.S;
	r.S = mean.S;
	r.P = mean.P;
	r.nl = o.vfApplied ? mean.nlVf : mean.nl;  // (52g) albedo-weighted over the spot, as the estimate uses it
	r.shadowMask = mean.shadowMask;
	r.contact = mean.contact;
	r.cloud = mean.cloud;
	r.terrain = mean.terrain;
	r.fog = mean.fog;
	r.visibility = o.vfApplied ? mean.visibilityVf : mean.visibility;
	// (52g) The spot.
	r.spotUsed = mean.spotUsed;
	r.spotTotal = mean.spotTotal;
	r.spotSky = mean.spotSky;
	r.spotWater = mean.spotWater;
	r.spotSkin = mean.spotSkin;
	r.spotOutliers = std::max(mean.spotTotal - mean.spotUsed - mean.spotSky - mean.spotWater - mean.spotSkin, 0.f);
	r.spotPercent = meterSpotPercent;
	r.spotRadiusPx = mean.spotRadiusPx;
	r.spotMedianDepth = mean.spotMedianDepth;
	r.spatialSpread = mean.spatialSpread;
	// The model per unit for the next frames' per-pixel ratio (S-free): direct light per unit visibility and the lamps.
	meterSunScale = o.materialMult * mean.sunTrLum;
	meterLampScale = o.materialMult * mean.lampSum;
	r.aoVisibility = mean.ao;
	r.aoDirectKeep = mean.directKeep;
	r.aoAmbientKeep = mean.ambientKeep;
	r.surface = static_cast<int>(surface);
	r.eMeasured = o.eMeasured;
	r.eTop = o.eTop;
	r.eDirectional = o.eDirectional;
	r.eAmbient = o.eAmbient;
	r.eDalc = o.eDalc;
	r.eIbl = o.eIbl;
	r.eLamps = o.eLamps;
	r.eSplit = o.eSplit;
	r.residual = o.residual;
	r.residualPct = o.residualPct;
	r.residualPctOther = o.residualPctOther;
	r.transmittance = o.transmittance;
	r.materialMult = o.materialMult;
	r.eAfterAo = o.eAfterAo;
	r.rawAlbedoVf = mean.albedoVf;
	r.rawReflectanceY = mean.reflectanceY;
	r.albedoDirect = o.albedoDirect;
	r.albedoAmbient = o.albedoAmbient;
	r.vfOneMinusR = o.vfOneMinusR;
	r.vanillaFresnel = mean.vanillaFresnel;
	r.vfApplied = o.vfApplied;
	r.wetPossible = wetPossible && o.vfApplied;
	r.lowAlbedo = o.lowAlbedo;
	r.lampCount = lampCount;
	r.luminance = o.luminance;
	r.emissive = o.emissive;
	r.ev100Reflected = o.ev100Reflected;
	r.ev100Incident = o.ev100Incident;
	r.directionalIsSun = mean.directionalIsSun;

	// The eye's levels (adaptation buffer, S-free) in cd/m2.
	if (aeLastEye) {
		r.aeDivisor = aeLastRead[0] * kR0;
		r.aeAdapted = aeLastRead[1] * kR0;
		r.aeTarget = aeLastRead[2] * kR0;
	} else {
		r.aeAdapted = aeLastRead[0] * kR0;
		r.aeDivisor = r.aeAdapted;
		r.aeTarget = 0.f;
	}
	if (r.aeTarget > 0.f && r.aeAdapted > 0.f) {
		const float d = std::log2(r.aeTarget / r.aeAdapted);
		r.adaptation = d > 0.1f ? "adapting brighter" : (d < -0.1f ? "adapting darker" : "steady");
	} else {
		r.adaptation = "steady (Classic: no target stored)";
	}
	FillContext(r);
	current = std::move(r);

	// Capture Reading waits until the window is full (never a partial window).
	if (capturePending && current.full) {
		captured.push_back(current);
		while (captured.size() > kMaxCaptured)
			captured.pop_front();
		capturePending = false;
	}
}

void PhysicalLighting::FillContext(Reading& r) const
{
	const auto location = Util::FrameTrace::CurrentLocation();
	r.location = location.world.empty() ? (location.interior ? "interior" : "-") : location.world;
	r.cell = location.cell.empty() ? "-" : location.cell;
	if (auto* sky = globals::game::sky) {
		r.weather = sky->currentWeather ? sky->currentWeather->GetFormID() : 0;
		if (sky->masser)
			r.moonPhase = static_cast<int>(std::lround(SkySync::PhaseFactorFromTexture(sky->masser) * 100.0f));
	}
	if (auto* calendar = RE::Calendar::GetSingleton()) {
		const float hours = calendar->GetHour();
		const int h = static_cast<int>(hours);
		r.time = std::format("day {:.0f}, {:02}:{:02}", calendar->GetDaysPassed(), h, static_cast<int>((hours - h) * 60.0f));
	}
	auto& skySync = globals::features::skySync;
	if (skySync.loaded) {
		auto elevation = [&](int i) { return std::asin(std::clamp(skySync.RawDirection(i).z, -1.f, 1.f)) * 57.29578f; };
		r.sunElevation = elevation(0);
		r.masserElevation = elevation(1);
		r.secundaElevation = elevation(2);
	}
}



nlohmann::json PhysicalLighting::ReadingJson(const Reading& r)
{
	// (52d) Every number here is the window mean (components averaged over the window before the divisions); "window" says how many
	// frames over how long, "spread_pct" the frame-to-frame std / mean. "raw" = window mean with S removed; "raw_last_frame" = the newest
	// single frame as the buffers hold it (x S). Field names are listed in spec-batch52a.md section 13.
	auto v3 = [](const float3& v) { return nlohmann::json::array({ v.x, v.y, v.z }); };
	return {
		{ "valid", r.valid },
		{ "frame", r.frame },
		{ "window", { { "seconds", r.windowSeconds }, { "span_s", r.windowSpan }, { "samples", r.samples }, { "full", r.full } } },
		{ "spread_pct", { { "measured", r.spreadMeasured }, { "sun", r.spreadSun }, { "ambient", r.spreadAmbient }, { "luminance", r.spreadLuminance } } },
		{ "location", r.location },
		{ "cell", r.cell },
		{ "weather_form_id", std::format("{:08X}", r.weather) },
		{ "game_time", r.time },
		{ "sun_elevation_deg", r.sunElevation },
		{ "masser_elevation_deg", r.masserElevation },
		{ "secunda_elevation_deg", r.secundaElevation },
		{ "masser_phase_lit_pct", r.moonPhase },
		{ "S", r.S },
		{ "P", r.P },
		{ "R0_cd_per_unit", kR0 },
		{ "surface_model", r.surface == 1 ? "true_pbr" : "vanilla" },
		{ "lux", { { "measured", r.eMeasured }, { "split_sum", r.eSplit }, { "directional", r.eDirectional }, { "directional_top", r.eTop },
					 { "directional_is_sun", r.directionalIsSun }, { "ambient", r.eAmbient }, { "dalc", r.eDalc }, { "ibl_and_rest", r.eIbl },
					 { "lamps", r.eLamps }, { "lamp_count", r.lampCount }, { "residual", r.residual }, { "residual_pct", r.residualPct },
					 { "residual_pct_other_surface_model", r.residualPctOther }, { "after_screen_ao", r.eAfterAo } } },
		{ "sun_factors", { { "material_mult", r.materialMult }, { "n_dot_l", r.nl }, { "atmosphere_transmittance", r.transmittance },
							 { "shadow_mask", r.shadowMask }, { "contact_shadow", r.contact }, { "cloud_shadow", r.cloud }, { "terrain_shadow", r.terrain },
							 { "weather_fog", r.fog }, { "visibility_product", r.visibility } } },
		{ "screen_ao", { { "visibility", r.aoVisibility }, { "direct_keep", r.aoDirectKeep }, { "ambient_keep", r.aoAmbientKeep } } },
		{ "albedo", { { "gbuffer", r.albedoAmbient }, { "direct", r.albedoDirect }, { "vanilla_fresnel_enabled", r.vanillaFresnel },
						{ "vanilla_fresnel_applied", r.vfApplied }, { "vanilla_fresnel_one_minus_r", r.vfOneMinusR }, { "wet_possible", r.wetPossible },
						{ "low_albedo", r.lowAlbedo }, { "floor", PhysicalLightingMeterMath::kAlbedoFloor }, { "luma_weights", "ycocg_y" } } },
		{ "luminance_cd_m2", r.luminance },
		{ "emissive_estimate_cd_m2", r.emissive },
		{ "ev100_reflected", r.ev100Reflected },
		{ "ev100_incident", r.ev100Incident },
		{ "eye", { { "adapted_cd_m2", r.aeAdapted }, { "target_cd_m2", r.aeTarget }, { "divisor_cd_m2", r.aeDivisor }, { "state", r.adaptation } } },
		{ "raw", { { "lit_pre_composite", v3(r.rawLitPre) }, { "lit", v3(r.rawLitPost) }, { "albedo", v3(r.rawAlbedo) }, { "specular", v3(r.rawSpecular) },
					 { "albedo_vanilla_fresnel_removed", v3(r.rawAlbedoVf) }, { "reflectance_y", r.rawReflectanceY },
					 { "normal_ws", v3(r.normalWS) }, { "masks_ambient_y", r.rawMasksAmbientY }, { "shadow", r.rawShadow }, { "depth", r.depth },
					 { "distance_units", r.distance }, { "s_removed", true } } },
		{ "spot", { { "diameter_pct_of_render_width", r.spotPercent }, { "radius_px", r.spotRadiusPx }, { "pixels_used", r.spotUsed },
					  { "pixels_total", r.spotTotal }, { "left_out_sky", r.spotSky }, { "left_out_water", r.spotWater }, { "left_out_skin", r.spotSkin },
					  { "left_out_depth", r.spotOutliers }, { "median_view_depth_units", r.spotMedianDepth }, { "spatial_spread_pct", r.spatialSpread },
					  { "depth_tolerance", kMeterDepthTolerance } } },
		{ "raw_last_frame", { { "lit_pre_composite", v3(r.lastLitPre) }, { "lit", v3(r.lastLitPost) }, { "albedo", v3(r.lastAlbedo) },
								{ "specular", v3(r.lastSpecular) }, { "masks_ambient_y", r.lastMasksAmbientY }, { "centre_shadow", r.lastCentreShadow },
								{ "S", r.lastS } } },
	};
}

nlohmann::json PhysicalLighting::MeterJson() const
{
	nlohmann::json j;
	j["master"] = settings.Enabled;
	j["active"] = frame.active;
	j["reason"] = frame.reason;
	j["S"] = frame.S;
	j["P"] = frame.P;
	j["P_target"] = frame.pTarget;
	j["scene_wobble"] = sceneWobble;
	j["class_wobble"] = classWobbleOn ? ClassName(static_cast<Class>(classWobbleIndex)) : "off";
	j["meter_on"] = meterOn;
	j["current"] = ReadingJson(current);
	auto arr = nlohmann::json::array();
	for (const auto& r : captured)
		arr.push_back(ReadingJson(r));
	j["captured"] = std::move(arr);
	auto reg = nlohmann::json::object();
	for (uint32_t i = 0; i < kClassCount; ++i)
		reg[ClassName(static_cast<Class>(i))] = { { "factor", registry[i].lastFactor }, { "applied_recently", registry[i].lastFrame != UINT32_MAX && registry[i].lastFrame + 2 >= frame.frame } };
	j["registry"] = std::move(reg);
	return j;
}

void PhysicalLighting::SaveReadingsJson()
{
	// (52g) The meter's own file (the same block the F12 frame save writes as "physical_lighting"), next to the F12 saves.
	try {
		auto dir = logger::log_directory();
		if (!dir) {
			meterSavedFile = "failed: SKSE log folder not found";
			return;
		}
		std::filesystem::path path = *dir / "CommunityShaders" / "Perf";
		std::filesystem::create_directories(path);
		const auto now = std::chrono::system_clock::now();
		const std::time_t t = std::chrono::system_clock::to_time_t(now);
		std::tm local{};
		localtime_s(&local, &t);
		char stamp[32];
		std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
		const std::string name = std::format("meter-{}-{:03}.json", stamp, ms);
		path /= name;
		nlohmann::json j;
		j["build"] = BuildLabel::kBuild;
		j["saved"] = std::format("{}-{:03}", stamp, ms);
		j["physical_lighting"] = MeterJson();
		std::ofstream out(path, std::ios::binary | std::ios::trunc);
		if (!out) {
			meterSavedFile = "failed: cannot write " + name;
			return;
		}
		out << j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
		out.close();
		meterSavedFile = name;
		logger::info("[Physical Lighting] Light meter readings saved: {}", path.string());
	} catch (const std::exception& e) {
		meterSavedFile = std::string("failed: ") + e.what();
		logger::error("[Physical Lighting] Saving the light meter readings failed: {}", e.what());
	}
}

std::string PhysicalLighting::DescribeForTrace() const
{
	std::string s = std::format("physical lighting {} (S {:.4g}, P {:.4g}{})", settings.Enabled ? (frame.active ? "on" : "on, inactive") : "off", frame.S, frame.P,
		frame.reason.empty() ? "" : ", " + frame.reason);
	if (current.valid)
		s += std::format("; meter (mean of {} frames over {:.2f} s{}) {:.4g} lx measured +-{:.0f}% (sun/moon {:.4g} +-{:.0f}%, ambient {:.4g} +-{:.0f}%, lamps {:.4g}, "
						 "residual {:+.0f}%), {:.4g} cd/m2 +-{:.0f}%, EV100 {:.2f}, at {} / {} {}",
			current.samples, current.windowSpan, current.full ? "" : ", partial", current.eMeasured, current.spreadMeasured, current.eDirectional, current.spreadSun,
			current.eAmbient, current.spreadAmbient, current.eLamps, current.residualPct, current.luminance, current.spreadLuminance, current.ev100Reflected,
			current.location, current.cell, current.time);
	return s;
}

// ------------------------------------------------------------------------------------------------
// UI
// ------------------------------------------------------------------------------------------------

void PhysicalLighting::DrawSettings()
{
	const std::string reason = PrerequisiteReason();
	ImGui::BeginDisabled(!reason.empty());
	ImGui::Checkbox("Physical Lighting", &settings.Enabled);
	ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"Master switch (default off). Package A (52a): every light goes through one conversion factor per light class and the frame\n"
			"buffer is pre-exposed (multiplied by about the previous frame's exposure, at most 1 EV per second); the eye divides it back out.\n"
			"The picture should look exactly the same as with the switch off. Needs Linear Lighting and CS auto exposure; never changes them.");
	}
	if (!reason.empty())
		ImGui::TextColored(ImVec4(1.f, 0.6f, 0.3f, 1.f), "Unavailable: %s", reason.c_str());
	{
		const char* state = !settings.Enabled ? "off" : (frame.active ? "active" : (frame.menuExcluded ? "on (paused in this menu: S = 1)" : "on, inactive"));
		const float ev = frame.pTarget > 0.f ? std::log2(frame.pTarget) : 0.f;
		ImGui::Text("Status: %s | pre-exposure P %.3f (%+.2f EV) | applied S %.3f | eye exposure %+.2f EV from the reference | %s", state, frame.P,
			std::log2(std::max(frame.P, 1e-6f)), frame.S, ev, current.valid ? current.adaptation.c_str() : "meter off");
		// The eye's adapted level as EV100 (provisional R0; the adaptation buffer is read back while the master or the meter is on).
		const float adapted = (aeLastEye ? aeLastRead[1] : aeLastRead[0]) * kR0;
		if ((settings.Enabled || meterOn) && adapted > 0.f)
			ImGui::Text("Eye: adapted to EV100 %.2f (%.4g cd/m2, provisional units)", std::log2(adapted * 100.f / 12.5f), adapted);
		if (current.valid)
			ImGui::Text("Meter: EV100 %.2f at the crosshair, %.4g cd/m2", current.ev100Reflected, current.luminance);
	}

	ImGui::Spacing();
	if (ImGui::TreeNodeEx("Physics", ImGuiTreeNodeFlags_DefaultOpen)) {
		if (ImGui::TreeNodeEx("Unit Registry", ImGuiTreeNodeFlags_DefaultOpen)) {
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Every light class, its calibration constant (1 = the 50e value in 52a), its factor this frame and whether it went\n"
							"through the conversion this frame (a class that never shows a tick has no carrier in this scene).");
			}
			if (ImGui::BeginTable("##registry", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
				ImGui::TableSetupColumn("Class");
				ImGui::TableSetupColumn("Constant");
				ImGui::TableSetupColumn("Factor");
				ImGui::TableSetupColumn("Applied");
				ImGui::TableHeadersRow();
				for (uint32_t i = 0; i < kClassCount; ++i) {
					ImGui::TableNextRow();
					ImGui::TableNextColumn();
					ImGui::TextUnformatted(ClassName(static_cast<Class>(i)));
					ImGui::TableNextColumn();
					ImGui::TextUnformatted("1 (identity)");
					ImGui::TableNextColumn();
					ImGui::Text("%.4f", registry[i].lastFactor);
					ImGui::TableNextColumn();
					const bool applied = registry[i].lastFrame + 2 >= frame.frame && registry[i].lastFrame != UINT32_MAX;
					ImGui::TextUnformatted(applied ? "yes" : "no");
				}
				ImGui::EndTable();
			}
			ImGui::TreePop();
		}

		if (ImGui::TreeNodeEx("Debug", ImGuiTreeNodeFlags_DefaultOpen)) {
			ImGui::Checkbox("Light Meter", &meterOn);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("A crosshair and a reading of the spot it points at: how much light reaches it (lux, split by source), how bright it\n"
							"looks (cd/m2, EV100) and the eye's state. Works with the master on or off. Values use one provisional constant\n"
							"(%.0f cd/m2 per buffer unit), so read them relative to each other. Not saved.",
					kR0);
			}
			if (meterOn) {
				ImGui::SameLine();
				if (ImGui::Button("Capture Reading") && current.valid) {
					// (52d) The window mean; while the window is still settling the capture waits until it is full.
					if (current.full) {
						captured.push_back(current);
						while (captured.size() > kMaxCaptured)
							captured.pop_front();
					} else
						capturePending = true;
				}
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("Stores the reading averaged over the last %.0f s (every number is a window mean, with its spread). If the window is\n"
								"still settling (the aim just moved), the capture waits until it is full.",
						kMeterWindowSeconds);
				ImGui::SameLine();
				ImGui::Text("%d captured%s", static_cast<int>(captured.size()), capturePending ? "; waiting for the window to fill" : "");
				if (ImGui::Button("Clear Captured")) {
					captured.clear();
					capturePending = false;
				}
				// (52g) The readings into their own file (the F12 frame save writes them too: F12 = Performance Overlay "freeze + save";
				// the Screenshot key, F8 by default, saves only a picture).
				ImGui::SameLine();
				if (ImGui::Button("Save Readings (JSON)"))
					SaveReadingsJson();
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("Writes the current reading and every captured one into\n"
								"Documents\\My Games\\Skyrim Special Edition\\SKSE\\CommunityShaders\\Perf\\meter-<date>-<time>.json.\n"
								"The Performance Overlay's freeze + save key (F12 by default) also writes them, inside perf-<date>-<time>.json;\n"
								"the Screenshot key (F8 by default) saves only a picture (cs-<date>-<time>.png).");
				if (!meterSavedFile.empty()) {
					ImGui::SameLine();
					ImGui::TextDisabled("saved %s", meterSavedFile.c_str());
				}
				// (52g) The spot.
				ImGui::SetNextItemWidth(220.f);
				ImGui::SliderFloat("Spot Size", &meterSpotPercent, 1.0f, 15.0f, "%.0f %% of the width");
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("Diameter of the metered spot (the circle at the screen centre), in %% of the render width. Every pixel in it counts,\n"
								"except sky, water, skin and pixels much nearer or farther than the spot's middle depth (the edge of another object).\n"
								"Larger = steadier when the aim moves; smaller = one object only. Not saved.");
				// (52d) The surface model of the direct / lamp estimate.
				ImGui::SetNextItemWidth(220.f);
				const char* surfaces[] = { "Vanilla material", "True PBR material" };
				ImGui::Combo("Surface Model", &meterSurface, surfaces, 2);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("How the estimate expects the surface under the crosshair to turn light into brightness. Vanilla textures: light x the\n"
								"vanilla diffuse multiplier of Linear Lighting; True PBR textures (PBR terrain such as Vanaheimr, PBR retextures, PGPatcher\n"
								"patched meshes): light / pi. The G-buffer has no per-pixel PBR mark, so this stays a choice; the meter panel shows the\n"
								"residual for both models and says which one fits. Not saved.");
				if (ImGui::TreeNode("Reference Values")) {
					if (ImGui::BeginTable("##refs", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
						for (const auto& ref : kReferences) {
							ImGui::TableNextRow();
							ImGui::TableNextColumn();
							ImGui::TextUnformatted(ref.what);
							ImGui::TableNextColumn();
							ImGui::TextUnformatted(ref.value);
						}
						ImGui::EndTable();
					}
					ImGui::TreePop();
				}
			}

			ImGui::BeginDisabled(!settings.Enabled || !frame.prerequisites);
			ImGui::Checkbox("Scene Scale Wobble", &sceneWobble);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Self-test (needs the master on): every light gets x 2^sin(2 pi t / 4 s) (+-1 EV over 4 seconds) and the eye divides\n"
							"exactly the same factor out. The picture must stay perfectly still. Anything that pulses missed its conversion;\n"
							"trails mean a history (reflection probe, temporal filter) was not rescaled. Not saved.");
			}
			ImGui::Checkbox("Class Wobble", &classWobbleOn);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Self-test (needs the master on): only the light class chosen below pulses (+-1 EV over 4 seconds); the eye does not\n"
							"divide it out. Exactly what that class lights should pulse, nothing else. Not saved.");
			}
			ImGui::SameLine();
			ImGui::SetNextItemWidth(220.f);
			if (ImGui::BeginCombo("##classWobble", ClassName(static_cast<Class>(classWobbleIndex)))) {
				for (uint32_t i = 0; i < kClassCount; ++i) {
					const bool selected = static_cast<uint32_t>(classWobbleIndex) == i;
					if (ImGui::Selectable(ClassName(static_cast<Class>(i)), selected))
						classWobbleIndex = static_cast<int>(i);
				}
				ImGui::EndCombo();
			}
			ImGui::EndDisabled();
			ImGui::TreePop();
		}
		ImGui::TreePop();
	}
}

void PhysicalLighting::DrawOverlay()
{
	if (!meterOn || !loaded)
		return;
	auto* ui = globals::game::ui;
	if (ui && (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)))
		return;

	// Crosshair mark at the screen centre.
	const ImVec2 size = ImGui::GetIO().DisplaySize;
	const ImVec2 c = { size.x * 0.5f, size.y * 0.5f };
	auto* fg = ImGui::GetForegroundDrawList();
	const ImU32 col = IM_COL32(255, 220, 64, 230);
	fg->AddLine({ c.x - 14.f, c.y }, { c.x - 4.f, c.y }, col, 2.f);
	fg->AddLine({ c.x + 4.f, c.y }, { c.x + 14.f, c.y }, col, 2.f);
	fg->AddLine({ c.x, c.y - 14.f }, { c.x, c.y - 4.f }, col, 2.f);
	fg->AddLine({ c.x, c.y + 4.f }, { c.x, c.y + 14.f }, col, 2.f);
	// (52g) The spot (its diameter in % of the render width, which fills the display width).
	fg->AddCircle(c, std::max(0.5f * std::clamp(meterSpotPercent, 1.0f, 15.0f) * 0.01f * size.x, 4.f), col, 64, 1.5f);

	const ImVec4 orange(1.f, 0.5f, 0.3f, 1.f);
	ImGui::SetNextWindowPos({ c.x + 40.f, c.y + 40.f }, ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowBgAlpha(0.75f);
	if (ImGui::Begin("Physical Lighting: Light Meter", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing)) {
		if (meterNoPixels)
			ImGui::TextColored(orange, "No usable pixel in the spot (sky, water or skin only) - aim at a surface");
		if (!current.valid) {
			ImGui::TextUnformatted(frame.menuExcluded ? "Paused in this menu" : "Waiting for a reading...");
		} else {
			const auto& r = current;
			// (52d) Every number is the mean over the last second (frames x 3x3 pixels); +-% = frame-to-frame spread (std / mean).
			if (r.full) {
				ImGui::TextDisabled("Mean of %d frames over %.1f s", r.samples, r.windowSpan);
			} else {
				const int expected = r.windowSpan > 0.05f ? std::max(r.samples, static_cast<int>(std::lround(r.samples * r.windowSeconds / r.windowSpan))) : 0;
				ImGui::TextColored(orange, "Settling (%d/%d)%s", r.samples, expected, capturePending ? " - capture waits" : "");
			}
			ImGui::Text("Illuminance (measured) %.4g lx +-%.0f%%   EV100 incident %.2f", r.eMeasured, r.spreadMeasured, r.ev100Incident);
			ImGui::Text("  %s %.4g lx +-%.0f%% = %.4g at N.L %.2f x atmosphere %.2f x shadow %.2f x contact %.2f x clouds %.2f x terrain %.2f x fog %.2f",
				r.directionalIsSun ? "sun" : "moon", r.eDirectional, r.spreadSun, r.eTop, r.nl, r.transmittance, r.shadowMask, r.contact, r.cloud, r.terrain, r.fog);
			ImGui::Text("  ambient %.4g lx +-%.0f%% (DALC %.4g, IBL and rest %.4g) | lamps %.4g lx (%d)", r.eAmbient, r.spreadAmbient, r.eDalc, r.eIbl, r.eLamps,
				r.lampCount);
			const char* model = r.surface == 1 ? "True PBR" : "vanilla";
			const char* other = r.surface == 1 ? "vanilla" : "True PBR";
			if (std::abs(r.residualPct) > 10.f)
				ImGui::TextColored(orange, "  residual %.4g lx (%+.0f %% as a %s surface): an unlisted light or shadow here", r.residual, r.residualPct, model);
			else
				ImGui::Text("  residual %.4g lx (%+.0f %% as a %s surface)", r.residual, r.residualPct, model);
			// (52g) No per-pixel PBR mark exists: both models, and which one fits better, in full view.
			ImGui::Text("  as a %s surface: residual %+.0f %%", other, r.residualPctOther);
			if (std::abs(r.residualPctOther) + 3.f < std::abs(r.residualPct))
				ImGui::TextColored(orange, "  the %s model fits this spot better - is it a %s surface? (Surface Model in the meter's settings)", other, other);
			ImGui::TextDisabled("  after the composite's screen AO: %.4g lx (direct x %.2f, ambient x %.2f)", r.eAfterAo, r.aoDirectKeep, r.aoAmbientKeep);
			// (52e) The albedo the reading divides by: Vanilla Fresnel took (1 - R) out of the G-buffer albedo, not out of what lit the surface.
			if (r.vfApplied) {
				ImGui::TextDisabled("  Vanilla Fresnel 1-R = %.3f (direct light / lamps divided by albedo %.3f, ambient by the G-buffer albedo %.3f)", r.vfOneMinusR,
					r.albedoDirect, r.albedoAmbient);
				if (r.wetPossible)
					ImGui::TextColored(orange, "  Wet or near water: the reflectance holds the water film too, so the Fresnel correction is approximate");
			} else if (r.vanillaFresnel) {
				ImGui::TextDisabled("  Vanilla Fresnel: not applied (True PBR surface model)");
			}
			if (r.lowAlbedo)
				ImGui::TextDisabled("  Dark surface (albedo below 0.03) - reading less reliable");
			// (52g) The spot: what it used, and how evenly lit / well modelled it is (spatial), apart from the 1 s spread (temporal).
			ImGui::TextDisabled("  spot %.0f %% (%.0f px radius): %.0f of %.0f pixels used (left out: sky %.0f, water %.0f, skin %.0f, depth %.0f), median %.0f units",
				r.spotPercent, r.spotRadiusPx, r.spotUsed, r.spotTotal, r.spotSky, r.spotWater, r.spotSkin, r.spotOutliers, r.spotMedianDepth);
			ImGui::TextDisabled("  spread across the spot %.0f %% (per-pixel measured / estimated), over time %.0f %%", r.spatialSpread, r.spreadMeasured);
			if (r.spatialSpread > kMeterUnevenPct)
				ImGui::TextDisabled("  Uneven surface in the spot, aim at a flatter area");
			if (r.spreadMeasured > 15.f)
				ImGui::TextColored(orange, "Unsteady over time - move the crosshair to a flatter, matte place");
			ImGui::Text("Luminance %.4g cd/m2 +-%.0f%%   EV100 %.2f   emissive estimate %.4g cd/m2", r.luminance, r.spreadLuminance, r.ev100Reflected, r.emissive);
			ImGui::Text("Eye: adapted %.4g cd/m2, target %.4g cd/m2, %s", r.aeAdapted, r.aeTarget, r.adaptation.c_str());
			ImGui::Text("P %.3f  S %.3f  distance %.0f units  shadow %.2f", r.P, r.S, r.distance, r.rawShadow);
			ImGui::Text("%s / %s  %s  weather %08X", r.location.c_str(), r.cell.c_str(), r.time.c_str(), r.weather);
			ImGui::TextDisabled("Raw (mean, S removed; YCoCg Y as Masks.z): lit %.4g (composite %.4g)  albedo %.4f  ambient Y %.4g  R %.3f  (provisional R0 %.0f cd/m2 per unit)",
				PhysicalLightingMeterMath::GBufferY(r.rawLitPre.x, r.rawLitPre.y, r.rawLitPre.z), Lum(r.rawLitPost),
				PhysicalLightingMeterMath::GBufferY(r.rawAlbedo.x, r.rawAlbedo.y, r.rawAlbedo.z), r.rawMasksAmbientY, r.rawReflectanceY, kR0);
			ImGui::TextDisabled("Captured %d (F11 > Sky > Physical Lighting > Physics > Debug > Capture Reading)", static_cast<int>(captured.size()));
		}
	}
	ImGui::End();
}
