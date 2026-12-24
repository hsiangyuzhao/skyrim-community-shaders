#pragma once

#include "Backend.h"

#include <nlohmann/json.hpp>
#include <unordered_map>

/**
 * @brief (54c) The decoding side of the Backend stream (BackendRecord.h), next to its encoders in BackendRecord.cpp so the two cannot drift.
 * Used by tools\screplay only (the plugin compiles it but never calls it).
 */
namespace RayTracingRT
{
	/// A recorded D3D11 texture / view: the identity it had in the recording process and its description.
	struct RecTexture
	{
		std::uint64_t id = 0;
		D3D11_TEXTURE2D_DESC desc{};
	};
	struct RecView
	{
		std::uint64_t id = 0;
		D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
	};
	struct RecEmission
	{
		bool present = false;
		MaterialEmission emission{};
		std::uint64_t sourceId = 0, regionId = 0;
		float source[3]{};  // the source colour at the call (MaterialEmission::source points here in the replay)
		RecTexture glowTexture;
		RecView glowView;
	};

	/// What a FrameInput points at (the replay keeps it alive across the call; instances persist: the stream stores only changes).
	struct RecFrameStorage
	{
		std::vector<Instance> instances;
		std::vector<SkinDraw> skinDraws;
		std::vector<float> bones;
		PointLightInput point{};
		std::vector<std::uint8_t> sources, pairs, openings, families, group;
		HairInput hair{};
		AOInput ao{};
		ReflectInput reflect{};
		std::vector<std::uint32_t> lamps;
		FogInput fog{};
		bool afterReady = false;  // the recorded frame had an afterReady callback
		// (U1-1) A stream before the deformation versions (RecGetFrameInput states the assumption): the frame number given to the decoded draw
		// lists, the last list (a repeated one is the same frame), and per shape the last frame the stream gave bones for it.
		std::uint32_t assumedSkinFrame = 0;
		std::vector<std::uint8_t> assumedSkinDraws;
		std::unordered_map<std::uint32_t, std::uint32_t> assumedSkinned;
	};

	std::unique_ptr<ChunkGeometry> RecGetChunk(RecReader& a_r);
	std::unique_ptr<SkinGeometry> RecGetSkin(RecReader& a_r);
	std::unique_ptr<WindGeometry> RecGetWind(RecReader& a_r);
	RecTexture RecGetTexture(RecReader& a_r);
	RecView RecGetView(RecReader& a_r);
	RecEmission RecGetEmission(RecReader& a_r);
	/// Decodes a recorded ExecuteFrame / PrepareFrame input into o_input (pointers into io_storage).
	void RecGetFrameInput(RecReader& a_r, FrameInput& o_input, RecFrameStorage& io_storage);
}

namespace RayTracingRT
{
	/// A D3D11 resource read back (blocking), every subresource tightly packed (the recorder's own capture format; o_desc as captures.jsonl).
	bool RecReadBack(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11Resource* a_resource, std::vector<std::uint8_t>& o_bytes, nlohmann::json& o_desc,
		std::string& o_error);
}
