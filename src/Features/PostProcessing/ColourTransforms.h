#pragma once
#include "PostProcessFeature.h"

#include "Buffer.h"

struct ColourTransforms : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Colour Transforms"; }
	virtual inline std::string GetDesc() const override { return "Single pixel operators for tonemapping, colour grading and more."; }

	virtual bool SupportsVR() { return true; }

	int transformType = 1;

	// buffers
	std::array<float4, 8> settings;
	std::unique_ptr<ConstantBuffer> tonemapCB = nullptr;

	std::unique_ptr<Texture2D> texTonemap = nullptr;

	bool recompileFlag = true;
	winrt::com_ptr<ID3D11ComputeShader> tonemapCS = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileComputeShaders();
	/// (54o) One transform's defines (the only list), and every selectable transform as tasks of the one compile queue (the game start).
	static std::vector<std::pair<const char*, const char*>> ShaderDefines(int a_transform);
	static void PrecompileAllTransforms();
	static constexpr const wchar_t* kShaderPath = L"Data\\Shaders\\PostProcessing\\ColourTransforms\\transform.cs.hlsl";

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;

	virtual void Draw(TextureInfo&) override;
};