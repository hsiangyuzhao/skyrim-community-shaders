#pragma once
#include "PostProcessFeature.h"

#include "Buffer.h"

struct ColorGrading : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Color Grading and Tone Mapping"; }
	virtual inline std::string GetDesc() const override { return "Color grading operations and multiple tone mapping options."; }
    virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	virtual bool SupportsVR() { return true; }

    template <size_t N, typename T>
    constexpr auto make_array(T value) -> std::array<T, N>
    {
        std::array<T, N> a{};
        for (auto& x : a)
            x = value;
        return a;
    }

    const std::string outputPath = "SKSE\\Plugins\\CommunityShaders\\PostProcessing\\ColorGrading";

    struct ColorProfile
    {
        // std::array<float4, 3> asccdl = { float4{ 1.f, 1.f, 1.f, 0.f }, float4{ 1.f, 1.f, 1.f, 0.f }, float4{ 0.f, 0.f, 0.f, 0.f } };
        // std::array<float4, 3> liftgammagain = { float4{ 0.f, 0.f, 0.f, 0.f }, float4{ 0.f, 0.f, 0.f, 0.f }, float4{ 1.f, 1.f, 1.f, 1.f } };
        // float4 saturationHueInOutGamma = float4{ 1.f, 1.f, 1.f, 1.f };
        // float4 oklchSaturation = float4{ 1.f, 1.f, 0.f, 0.f };
        // std::array<float4, 7> oklchColorMixer = make_array<7>(float4{ 0.f, 1.f, 0.f, 0.f });
        std::array<float4, 22> params = {
            float4{ 1.f, 1.f, 1.f, 0.f }, float4{ 1.f, 1.f, 1.f, 0.f }, float4{ 0.f, 0.f, 0.f, 0.f },
            float4{ 0.f, 0.f, 0.f, 0.f }, float4{ 0.f, 0.f, 0.f, 0.f }, float4{ 1.f, 1.f, 1.f, 1.f },
            float4{ 1.f, 1.f, 1.f, 1.f }, float4{ 1.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f },
            float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f },
            float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f },
            float4{ 1.f, 1.f, 1.f, 0.f }, float4{ 0.18f, 0.18f, 0.18f, 0.f }, float4{ 1.f, 65.f, 0.f, 0.f },
            float4{ 1.f, 1.f, 1.f, 0.f }, float4{ 1.f, 1.f, 1.f, 0.f }, float4{ 1.f, 1.f, 1.f, 0.f },
            float4{ 0.f, 0.3f, 0.55f, 1.f }
        };
    };

    /// (44a) Per tone mapper HDR behaviour (Tone Mapping page, "HDR Mode"), keyed by the tone
    /// mapper's name. mode 0 = Extend (every curve), 1 = Native (tone mappers with an HDR form).
    struct TonemapHDR
    {
        uint mode = 0;
        float knee = 0.6f;   ///< roll-off start: Extend, fraction of SDR white kept as in SDR; GT7 Native, of the peak
        uint option = 0;     ///< GT7 Native: 1 = upstream reference brightness
    };

    struct Settings
    {
        bool useToDInterior = false;
        bool skipLDR = false;
        std::array<ColorProfile, 8> profiles = {};
        std::string currentTonemapper = "GT7";
        std::array<float4, 2> tonemapParams = { float4{ 1.f, 2.f, 0.f, 0.f }, float4{ 0.f, 0.f, 0.f, 0.f } };
        float3 gameCinematicBlend = { 1.0f, 1.0f, 1.0f };
        float gameFadeBlend = 1.0f;
        float gameTintBlend = 1.0f;
        bool useLog = false;
        uint logType = 0;
        bool invertLog = false;
        bool enableTonemap = true;
        bool enableColorSpaceTransform = false;
        int inputColorSpace = 0;
        int processColorSpace = 0;
        int outputColorSpace = 0;
        std::array<float3, 3> colorSpaceTransform = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
        std::array<float3, 3> invColorSpaceTransform = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
        std::map<std::string, TonemapHDR> tonemapHDR = {};  // (44a)
    } settings;

    int tonemapperType = 11;

	// std::array<float4, 17> profiles[8]; // normal, dawn, sunrise, day, sunset, dusk, night, interior
    const std::array<std::string, 8> profileNames = {
        "Normal", "Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night", "Interior"
    };

    enum class LogType : uint32_t {
        ACEScct = 1 << 0,
        ARRIlogC4 = 1 << 1,
        SonySLog3 = 1 << 2,
        Invert = 1 << 3
    };

    struct alignas(16) ColorCB {
        float4 asccdl[3];
        float4 liftgammagain[3]; // lift，gamma，gain
        float4 saturationHueInOutGamma;
        float4 oklchSaturation;
        float4 oklchColorMixer[7];
        float4 contrast;
        float4 pivot;
        float4 exposureTemperatureTint;
        float4 shadows;
        float4 midtones;
        float4 highlights;
        float4 shadowsHighlightsRange; // shadowBegin, shadowEnd, highlightBegin, highlightEnd

        float4 tonemapParams[2];
        float4 colorSpaceTransform[3];
        float4 invColorSpaceTransform[3];

        // game value
        float4 cinematic; // saturation, brightness, contrast
        float4 fade; // color
        float4 tint; // color

        uint logType;
        uint skipLDR;
        uint enableTonemap;
        uint enableColorSpaceTransform;

        // (batch 43, 44a) Native HDR output: mode (0 SDR, 1 Extend, 2 Native), peak / paper white,
        // roll-off start, display-gamma chain. All zero while HDR output is off.
        float4 hdrParams;
        float4 hdrParams2;             // (44a) x: Native option (GT7 reference), y: BT.2020 output
        float4 hdrOutputTransform[3];  // (44a) processing -> BT.2020
        // (54o, official #3185 idea) White balance built once on the CPU (ComputeWhiteBalance): rows in xyz, [0].w = 1 when it applies.
        float4 whiteBalance[3];
    };

    /// @brief (54o) The white-balance matrix the LUT bake used to rebuild for every texel: Krystek 1985 Planckian locus,
    /// McCamy-style isothermal tint offset, Bradford von Kries adaptation to D65, wrapped in sRGB <-> XYZ. Same formulas and
    /// branch structure as the old colorgrading.cs.hlsl WhiteBalance(), evaluated in double. Temperature 6500 K with tint 0
    /// leaves out[0].w = 0 (the old early-out: no matrix at all).
    static void ComputeWhiteBalance(const float4& a_exposureTemperatureTint, float4 (&a_out)[3]);
	std::unique_ptr<ConstantBuffer> colorCB = nullptr;

    /// @brief The ColorCB contents texLUT was last baked from. CSLUTGen reads nothing but
    /// ColorCB, so an identical buffer bakes an identical LUT and the 64^3 dispatch (plus the
    /// pass boundary between it and the full-screen apply that samples it) can be skipped.
    /// Valid only while lutValid is true.
    ColorCB bakedColorCBData{};

    /// @brief False whenever texLUT's contents cannot be trusted -- before the first bake, and
    /// after the texture or the LUT-gen shader is recreated.
    bool lutValid = false;

	std::unique_ptr<Texture2D> texColor = nullptr;
    std::unique_ptr<Texture3D> texLUT = nullptr;

    static constexpr int LUTDim = 64;

	bool recompileFlag = true;
    bool saveImagesFlag = false;
	winrt::com_ptr<ID3D11ComputeShader> colorgradingCS = nullptr;
    winrt::com_ptr<ID3D11ComputeShader> lutgenCS = nullptr;
    // (batch 43) HDR_OUTPUT variants, compiled only in a native-HDR session and used while HDR output
    // tone-maps the frame. The SDR pair above is the pre-43 code.
    winrt::com_ptr<ID3D11ComputeShader> colorgradingHdrCS = nullptr;
    winrt::com_ptr<ID3D11ComputeShader> lutgenHdrCS = nullptr;
    // (44e) BLOOM_FUSED variants of the apply: COD Bloom's composite added on load.
    winrt::com_ptr<ID3D11ComputeShader> colorgradingFusedCS = nullptr;
    winrt::com_ptr<ID3D11ComputeShader> colorgradingHdrFusedCS = nullptr;
    struct alignas(16) FusedBloomCB
    {
        float px[2];
        float radius;
        float mult;
    };
    std::unique_ptr<ConstantBuffer> fusedBloomCB = nullptr;
    /// (44e) This frame's apply can add the bloom (the variant for the mode it will grade in exists).
    bool CanFuseBloom() const;
    bool HDRGradingThisFrame() const;

    winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;

	virtual void SetupResources() override;
	virtual void SetupShaders() override;
	virtual void ReleaseResources() override;
	virtual void ClearShaderCache() override;
	void CompileComputeShaders();
	/// (54o) The shaders of one tone mapper (slot, defines, entry), and all of them as tasks of the one compile queue (the game start).
	struct ShaderVariant
	{
		int slot;
		std::vector<std::pair<std::string, std::string>> defines;
		const char* entry;
	};
	static std::vector<ShaderVariant> ShaderVariants(int a_tonemapper);
	virtual void PrecompileAllVariants() override;

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;

	virtual void Draw(TextureInfo&) override;

	/// (batch 37b, C-1) texColor, except on the frame "Output Textures" was pressed: that path
	/// captures texColor afterwards, so it has to hold the result.
	virtual ID3D11Texture2D* GetOwnOutputTexture() const override { return (texColor && !saveImagesFlag) ? texColor->resource.get() : nullptr; }

    void OutputTextures();

    /// (44a) The HDR behaviour of a tone mapper (stored, or its default: Neutwo Native, others Extend).
    TonemapHDR GetTonemapHDR(std::string_view a_name) const;
    /// (44a) The tone mapper has a Native HDR form (Lottes, GT7, Neutwo).
    static bool HasNativeHDR(std::string_view a_name);
    /// (47r) The RenoDX tone mappers (ACES, Frostbite, Hermite Spline, PsychoV): TONEMAP_RENODX + TONEMAP_DISPLAY_SPACE.
    static bool UsesRenoDX(std::string_view a_name);
    /// (44a) True when the last bake was the HDR variant writing BT.2020 (DLSS 5 tone match reads it).
    bool LUTIsBT2020() const { return lutValid && bakedColorCBData.hdrParams2.y > 0.5f; }

    // (44a) Curve preview: the LUT's neutral diagonal read back while the preview is open.
    winrt::com_ptr<ID3D11Texture3D> curveStaging = nullptr;
    bool curveCopyPending = false;
    bool curvePreviewOpen = false;
    uint64_t curveCopyFrame = 0;
    std::array<float, 64> curveValues = {};
    std::array<float, 64> curveScale = {};
    bool curveValid = false;
    bool curveHDR = false;
    float curvePeakRel = 1.0f;
    void UpdateCurvePreview();
    int cachedOutputProcessSpace = -2;
    std::array<float4, 3> cachedOutputTransform = {};
    void DrawCurvePreview();
};