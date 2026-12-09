#pragma once

#ifndef NOMINMAX
#	define NOMINMAX  // (the harness compiles this without the plugin's PCH)
#endif
#include <d3d11.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

/**
 * @brief (54b) Scene snapshot I/O, independent of the game: streamed files with their size and FNV-1a 64 hash, and the read-back of a
 * D3D11 texture (every mip / slice, tightly packed rows) into such a file. Used by RayTracingSnapshot (SceneSnapshot.h) and by
 * tools\harness54b (the real-GPU check). Format: specs\spec-batch54b.md.
 */
namespace SnapshotIO
{
	using json = nlohmann::json;

	/// FNV-1a 64 (incremental).
	struct Fnv64
	{
		std::uint64_t value = 14695981039346656037ull;
		void Add(const void* a_data, std::size_t a_bytes)
		{
			const auto* p = static_cast<const std::uint8_t*>(a_data);
			std::uint64_t h = value;
			for (std::size_t i = 0; i < a_bytes; ++i) {
				h ^= p[i];
				h *= 1099511628211ull;
			}
			value = h;
		}
	};
	std::uint64_t Hash(const void* a_data, std::size_t a_bytes);
	std::string Hex(std::uint64_t a_value);

	/// One output file, appended to in order.
	class File
	{
	public:
		bool Open(const std::filesystem::path& a_path, std::string a_relative);
		/// Re-opens a closed file for appending, continuing its size and hash.
		bool Reopen(const std::filesystem::path& a_path, std::string a_relative, std::uint64_t a_size, std::uint64_t a_hash);
		/// Appends; returns the offset of the first byte (the file's size before the call).
		std::uint64_t Append(const void* a_data, std::size_t a_bytes);
		void Close();
		[[nodiscard]] std::uint64_t Size() const { return size_; }
		[[nodiscard]] std::uint64_t HashValue() const { return hash_.value; }
		[[nodiscard]] const std::string& Relative() const { return relative_; }
		[[nodiscard]] bool Failed() const { return failed_; }

	private:
		std::ofstream out_;
		std::string relative_;
		std::uint64_t size_ = 0;
		Fnv64 hash_;
		bool failed_ = false;
	};

	struct FileRecord
	{
		std::string path;  // relative to the snapshot folder, '/' separated
		std::uint64_t bytes = 0;
		std::uint64_t fnv1a64 = 0;
		bool failed = false;
	};

	/// The snapshot folder: files by relative path; closed files are recorded for the manifest.
	class Folder
	{
	public:
		bool Create(const std::filesystem::path& a_root, std::string& o_error);
		[[nodiscard]] const std::filesystem::path& Root() const { return root_; }
		/// Opens (or returns the open) file a_relative ("geometry/meshes.bin").
		File* Open(const std::string& a_relative);
		void Close(const std::string& a_relative);
		void CloseAll();
		/// Writes a whole JSON file (UTF-8, indented by one space).
		bool WriteJson(const std::string& a_relative, const json& a_value);
		/// Appends one JSON object as a line ("JSON Lines").
		bool WriteLine(const std::string& a_relative, const json& a_value);
		/// Copies an existing file in (read whole, then written through File).
		bool CopyIn(const std::filesystem::path& a_source, const std::string& a_relative, std::string& o_error);
		/// Records a file written by someone else (the presented image's PNG) with its size and hash.
		bool Register(const std::string& a_relative);
		[[nodiscard]] const std::vector<FileRecord>& Closed() const { return closed_; }
		[[nodiscard]] std::uint64_t BytesWritten() const;

	private:
		std::filesystem::path root_;
		std::map<std::string, std::unique_ptr<File>> open_;
		std::vector<FileRecord> closed_;
	};

	/// Bytes of one row and number of rows of a mip (block-compressed formats: rows of 4x4 blocks). False when the format is unknown.
	bool RowLayout(DXGI_FORMAT a_format, std::uint32_t a_width, std::uint32_t a_height, std::uint32_t& o_rowBytes, std::uint32_t& o_rows);
	const char* FormatName(DXGI_FORMAT a_format);

	/**
	 * @brief Reads a 2D texture back (blocking: copy to a staging texture, Map every subresource) and appends it to a_file, tightly packed:
	 * subresource order D3D11 (slice major, then mip), each subresource rowBytes x rows. a_cropWidth / a_cropHeight (> 0): only the top-left
	 * rectangle of a single-mip, single-slice texture (render-resolution content in an output-sized target).
	 * @return the descriptor (format, sizes, per-subresource offset / bytes / rowBytes / rows, the file); "error" set when it failed.
	 */
	json ReadTexture2D(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11Resource* a_resource, File& a_file, std::uint32_t a_cropWidth = 0,
		std::uint32_t a_cropHeight = 0);
}

namespace SnapshotIO
{
	/**
	 * @brief (54b) The shared texture store (Capture\texture-store): a texture's data written once and referenced by every snapshot.
	 * Key = FNV-1a 64 of (lower-case path | format | width | height | mips | arraySize); without a path the content hash ("c<hash>"), known
	 * only after the read-back. An existing key is reused without reading the texture back. Files: <key>.bin (the packed subresources) and
	 * <key>.json ({key, path, bytes, fnv1a64, data: descriptor with file "../texture-store/<key>.bin"}).
	 * @param a_minFree below this many free bytes nothing is read back (error "...path only").
	 * @return {key, fnv1a64, bytes, data, reused} or {error}.
	 */
	json StoreTexture(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11Texture2D* a_texture, const std::filesystem::path& a_storeRoot,
		const std::string& a_path, const std::string& a_tmpTag, std::uint64_t a_minFree);
}
