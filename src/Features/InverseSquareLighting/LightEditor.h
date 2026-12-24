#pragma once
#include "Features/InverseSquareLighting/Common.h"
#include "Utils/LightRegistry.h"

struct LightEditor
{
	bool enabled;
	bool disableInvSqLights;
	bool disableRegularLights;

	void DrawSettings();
	/// The page's lights, while it is open; the editor's changes, while it is on and the menu is open.
	void GatherLights();

private:
	struct LightInfo
	{
		bool isSelected = false;
		uint32_t id = 0;
		const void* ptr = nullptr;  ///< the NiLight, only compared and shown
		uint32_t index = 0;
		std::string name;
		std::string on;  ///< what it hangs on
		bool isRef = false;
		bool isAttached = false;
		bool isOther = false;
		bool editable = false;  ///< a point light: the editor's fields apply to it
		RE::NiPoint3 position;
		float distance = 0.0f;
		// What the registry says of it; no pointer of the game is kept from one frame to the next.
		const void* light = nullptr;  ///< the registry's key, never followed
		LightKind::Kind kind = LightKind::Kind::Unknown;
		LightKind::Facts facts;
		LightKind::Verdict::Why why = LightKind::Verdict::Why::On;
		float brightness = 1.0f;
		bool gaveUp = false, listed = false, byHand = false, lasting = false;

		bool operator==(const LightInfo& other) const noexcept
		{
			return id == other.id && index == other.index && (id != 0 || ptr == other.ptr);
		}
	};

	struct LightDisplayInfo
	{
		RE::FormID ownerFormId = 0;
		std::string ownerEditorId;
		RE::FormID baseObjectFormId = 0;
		std::string ownerLastEditedBy;
		std::string cellEditorId;
		RE::FormID lighFormId = 0;
		std::string lighEditorId;
		RE::NiPoint3 pos = {};
	};

	struct LightSettings
	{
		stl::enumeration<ISLCommon::TES_LIGHT_FLAGS_EXT, uint32_t> tesFlags;
		ISLCommon::RuntimeLightDataExt data = {};
		RE::NiPoint3 pos = {};
	};

	int32_t waitFrames = 0;
	uint32_t drawnFrame = UINT32_MAX;  ///< the last frame the page was drawn

	/// 0 = any, 1 = yes, 2 = no.
	struct Filter
	{
		int group = 0;
		int kind = 0;
		int followsSky = 0;
		int flickers = 0;
		int off = 0;
		float reach[2] = { 0.0f, 4096.0f };  ///< the upper end means no limit

		[[nodiscard]] bool Shows(const LightInfo& a_light) const;
	} filter;

	enum class SortOption
	{
		None,
		Distance,
		FormID,
		EditorID,
		Count
	};

	const char* SortOptionLabels[4] = {
		"None",
		"Distance",
		"FormID",
		"EditorID"
	};

	SortOption sortOption = SortOption::Distance;

	std::vector<LightInfo> lights = {};
	std::unordered_map<RE::TESObjectREFR*, uint32_t> lightsAttached = {};

	LightInfo selected = {};
	LightInfo previous = {};

	LightDisplayInfo displayInfo = {};
	LightSettings original = {};
	LightSettings current = {};

	void SortLights();
	void DrawSwitches();
	void DrawPlace();
	void DrawLights(bool a_works);
	void DrawTurnedOff();
	void DrawEditor();

	static std::string GetLightName(const LightInfo& lightInfo);

	void UpdateSelectedLight(RE::TESObjectREFR* refr, RE::TESObjectLIGH* ligh, RE::NiLight* niLight);
};
