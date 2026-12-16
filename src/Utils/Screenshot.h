#pragma once

#include <cstdint>
#include <d3d11.h>
#include <filesystem>
#include <string>

/**
 * @brief (44e, D1) Screenshot of exactly what is presented: the scene, the game's UI, the CS menu
 * (F11) and the overlays (F10), taken at the very end of the frame -- after the HDR composite, on
 * the image that is copied to the swap chain, before Present.
 *
 * The frame is copied to a staging texture on the render thread (one CopyResource), read back a
 * few frames later without stalling, and encoded on a worker thread. HDR (PQ / BT.2020) frames
 * are decoded and tone-mapped to SDR for the PNG; optionally the untouched PQ image is saved too,
 * as a 16-bit PNG (values are the PQ code, BT.2020 primaries; not tagged, so viewers show it
 * flat -- it is for analysis).
 *
 * Files: Documents\My Games\Skyrim Special Edition\SKSE\CommunityShaders\Screenshots\cs-<time>.png
 */
namespace Util::Screenshot
{
	/// Queues a capture of the next presented frame (render thread; several requests for one frame each get a file). a_stamp: file-name stamp ("" = now).
	/// a_companion: (49l) a file saved together with it (the F12 frame JSON), named in the
	/// "saved" notification instead of a plain "Screenshot saved".
	void Request(const std::string& a_stamp = {}, const std::string& a_companion = {});

	/// (54h) The image of the next Present is wanted (screenshot, crop or tap): on-screen messages stay out of it. Render thread.
	bool CapturePending();

	/// Present hooks: the final image of this frame. a_pq = it is HDR10 (PQ, BT.2020).
	/// Called once per frame; does nothing unless a capture is queued.
	void OnFinalImage(ID3D11Texture2D* a_image, bool a_pq);

	/// Once per frame, before OnFinalImage: reads back a finished copy without waiting.
	void Poll();

	/// The D3D11 swap chain path (no D3D12 proxy): capture from its back buffer.
	void OnD3D11Present(IDXGISwapChain* a_swapChain);

	std::string LastFile();

	/// (50h) A second consumer of the final image (Point Light Shadows' pipeline capture): called from OnFinalImage every frame while set
	/// (null = none; render thread). The D3D11 swap chain path fetches its back buffer for it too.
	using FinalImageTap = void (*)(ID3D11Texture2D* a_image, bool a_pq);
	void SetFinalImageTap(FinalImageTap a_tap);

	/// (50h) The formats OnFinalImage can read (the swap chain's and the HDR10 composite's).
	bool IsSupportedFormat(DXGI_FORMAT a_format);

	/// (50h) The screenshot's conversion (HDR10 tone-mapped to SDR as the PNG of a screenshot; SDR formats as they are) written to a_path.
	/// a_pixels: a_desc.Height rows of a_rowPitch bytes. Any thread (COM is initialised by the caller). Returns false with o_error.
	bool SaveSdrPng(const std::uint8_t* a_pixels, std::uint32_t a_rowPitch, const D3D11_TEXTURE2D_DESC& a_desc, bool a_pq, float a_paperWhite, float a_peak,
		const std::filesystem::path& a_path, std::string& o_error);

	/// "cs-YYYYMMDD-HHMMSS-mmm" for now; shared by the F12 JSON and its screenshot.
	std::string MakeStamp();

	/// (53ax) Queues a centre crop (a_size x a_size, at most the image) of the next presented frame, written as an SDR PNG to a_path with
	/// the centre marked by four small brackets (the Ray Probe's crosshair pixel). Independent of Request (both may run on one frame).
	void RequestCrop(const std::filesystem::path& a_path, std::uint32_t a_size);
}
