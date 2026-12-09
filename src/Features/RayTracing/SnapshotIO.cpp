#include "SnapshotIO.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace SnapshotIO
{
	std::uint64_t Hash(const void* a_data, std::size_t a_bytes)
	{
		Fnv64 h;
		h.Add(a_data, a_bytes);
		return h.value;
	}

	std::string Hex(std::uint64_t a_value)
	{
		char text[17];
		std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(a_value));
		return text;
	}

	bool File::Open(const std::filesystem::path& a_path, std::string a_relative)
	{
		relative_ = std::move(a_relative);
		std::error_code ec;
		std::filesystem::create_directories(a_path.parent_path(), ec);
		out_.open(a_path, std::ios::binary | std::ios::trunc);
		failed_ = !out_.is_open();
		return !failed_;
	}

	bool File::Reopen(const std::filesystem::path& a_path, std::string a_relative, std::uint64_t a_size, std::uint64_t a_hash)
	{
		relative_ = std::move(a_relative);
		out_.open(a_path, std::ios::binary | std::ios::app);
		failed_ = !out_.is_open();
		size_ = a_size;
		hash_.value = a_hash;
		return !failed_;
	}

	std::uint64_t File::Append(const void* a_data, std::size_t a_bytes)
	{
		const std::uint64_t offset = size_;
		if (a_bytes == 0)
			return offset;
		if (!failed_) {
			out_.write(static_cast<const char*>(a_data), static_cast<std::streamsize>(a_bytes));
			failed_ = !out_.good();
		}
		hash_.Add(a_data, a_bytes);
		size_ += a_bytes;
		return offset;
	}

	void File::Close()
	{
		if (out_.is_open()) {
			out_.flush();
			failed_ = failed_ || !out_.good();
			out_.close();
		}
	}

	bool Folder::Create(const std::filesystem::path& a_root, std::string& o_error)
	{
		root_ = a_root;
		std::error_code ec;
		std::filesystem::create_directories(root_, ec);
		if (ec) {
			o_error = "could not create " + root_.string() + ": " + ec.message();
			return false;
		}
		return true;
	}

	File* Folder::Open(const std::string& a_relative)
	{
		if (auto it = open_.find(a_relative); it != open_.end())
			return it->second.get();
		auto file = std::make_unique<File>();
		std::filesystem::path path = root_;
		std::string part;
		for (char c : a_relative) {
			if (c == '/') {
				path /= part;
				part.clear();
			} else {
				part.push_back(c);
			}
		}
		path /= part;
		// A file closed earlier (a later section appends to it): continue it instead of truncating.
		auto closed = std::find_if(closed_.begin(), closed_.end(), [&](const FileRecord& r) { return r.path == a_relative; });
		if (closed != closed_.end()) {
			file->Reopen(path, a_relative, closed->bytes, closed->fnv1a64);
			closed_.erase(closed);
		} else {
			file->Open(path, a_relative);
		}
		auto* raw = file.get();
		open_.emplace(a_relative, std::move(file));
		return raw;
	}

	void Folder::Close(const std::string& a_relative)
	{
		auto it = open_.find(a_relative);
		if (it == open_.end())
			return;
		it->second->Close();
		closed_.push_back(FileRecord{ a_relative, it->second->Size(), it->second->HashValue(), it->second->Failed() });
		open_.erase(it);
	}

	void Folder::CloseAll()
	{
		std::vector<std::string> names;
		for (const auto& [name, file] : open_)
			names.push_back(name);
		for (const auto& name : names)
			Close(name);
	}

	bool Folder::WriteJson(const std::string& a_relative, const json& a_value)
	{
		auto* file = Open(a_relative);
		const std::string text = a_value.dump(1, ' ', false, json::error_handler_t::replace);
		file->Append(text.data(), text.size());
		const bool ok = !file->Failed();
		Close(a_relative);
		return ok;
	}

	bool Folder::WriteLine(const std::string& a_relative, const json& a_value)
	{
		auto* file = Open(a_relative);
		std::string text = a_value.dump(-1, ' ', false, json::error_handler_t::replace);
		text.push_back('\n');
		file->Append(text.data(), text.size());
		return !file->Failed();
	}

	bool Folder::CopyIn(const std::filesystem::path& a_source, const std::string& a_relative, std::string& o_error)
	{
		std::ifstream in(a_source, std::ios::binary);
		if (!in) {
			o_error = "cannot read " + a_source.string();
			return false;
		}
		auto* file = Open(a_relative);
		std::vector<char> buffer(1 << 20);
		while (in) {
			in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
			const auto got = in.gcount();
			if (got > 0)
				file->Append(buffer.data(), static_cast<std::size_t>(got));
		}
		const bool ok = !file->Failed();
		Close(a_relative);
		if (!ok)
			o_error = "write failed: " + a_relative;
		return ok;
	}

	bool Folder::Register(const std::string& a_relative)
	{
		std::filesystem::path path = root_ / std::filesystem::path(a_relative);
		std::ifstream in(path, std::ios::binary);
		if (!in)
			return false;
		Fnv64 hash;
		std::uint64_t bytes = 0;
		std::vector<char> buffer(1 << 20);
		while (in) {
			in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
			const auto got = in.gcount();
			if (got > 0) {
				hash.Add(buffer.data(), static_cast<std::size_t>(got));
				bytes += static_cast<std::uint64_t>(got);
			}
		}
		closed_.push_back(FileRecord{ a_relative, bytes, hash.value, false });
		return true;
	}

	std::uint64_t Folder::BytesWritten() const
	{
		std::uint64_t total = 0;
		for (const auto& r : closed_)
			total += r.bytes;
		for (const auto& [name, file] : open_)
			total += file->Size();
		return total;
	}

	namespace
	{
		/// Bytes per 4x4 block (block-compressed) or per texel; 0 = unknown.
		std::uint32_t BlockBytes(DXGI_FORMAT a_format, bool& o_compressed)
		{
			o_compressed = false;
			switch (a_format) {
			case DXGI_FORMAT_BC1_TYPELESS:
			case DXGI_FORMAT_BC1_UNORM:
			case DXGI_FORMAT_BC1_UNORM_SRGB:
			case DXGI_FORMAT_BC4_TYPELESS:
			case DXGI_FORMAT_BC4_UNORM:
			case DXGI_FORMAT_BC4_SNORM:
				o_compressed = true;
				return 8;
			case DXGI_FORMAT_BC2_TYPELESS:
			case DXGI_FORMAT_BC2_UNORM:
			case DXGI_FORMAT_BC2_UNORM_SRGB:
			case DXGI_FORMAT_BC3_TYPELESS:
			case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC3_UNORM_SRGB:
			case DXGI_FORMAT_BC5_TYPELESS:
			case DXGI_FORMAT_BC5_UNORM:
			case DXGI_FORMAT_BC5_SNORM:
			case DXGI_FORMAT_BC6H_TYPELESS:
			case DXGI_FORMAT_BC6H_UF16:
			case DXGI_FORMAT_BC6H_SF16:
			case DXGI_FORMAT_BC7_TYPELESS:
			case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_BC7_UNORM_SRGB:
				o_compressed = true;
				return 16;
			case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			case DXGI_FORMAT_R32G32B32A32_FLOAT:
			case DXGI_FORMAT_R32G32B32A32_UINT:
				return 16;
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_UNORM:
			case DXGI_FORMAT_R16G16B16A16_UINT:
			case DXGI_FORMAT_R16G16B16A16_SNORM:
			case DXGI_FORMAT_R32G32_TYPELESS:
			case DXGI_FORMAT_R32G32_FLOAT:
			case DXGI_FORMAT_R32G32_UINT:
			case DXGI_FORMAT_R32G8X24_TYPELESS:
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
			case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
				return 8;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			case DXGI_FORMAT_R10G10B10A2_UNORM:
			case DXGI_FORMAT_R10G10B10A2_UINT:
			case DXGI_FORMAT_R11G11B10_FLOAT:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_UINT:
			case DXGI_FORMAT_R8G8B8A8_SNORM:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8X8_UNORM:
			case DXGI_FORMAT_R16G16_TYPELESS:
			case DXGI_FORMAT_R16G16_FLOAT:
			case DXGI_FORMAT_R16G16_UNORM:
			case DXGI_FORMAT_R16G16_UINT:
			case DXGI_FORMAT_R16G16_SNORM:
			case DXGI_FORMAT_R32_TYPELESS:
			case DXGI_FORMAT_D32_FLOAT:
			case DXGI_FORMAT_R32_FLOAT:
			case DXGI_FORMAT_R32_UINT:
			case DXGI_FORMAT_R24G8_TYPELESS:
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
			case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
				return 4;
			case DXGI_FORMAT_R8G8_TYPELESS:
			case DXGI_FORMAT_R8G8_UNORM:
			case DXGI_FORMAT_R8G8_UINT:
			case DXGI_FORMAT_R16_TYPELESS:
			case DXGI_FORMAT_R16_FLOAT:
			case DXGI_FORMAT_R16_UNORM:
			case DXGI_FORMAT_R16_UINT:
			case DXGI_FORMAT_D16_UNORM:
				return 2;
			case DXGI_FORMAT_R8_TYPELESS:
			case DXGI_FORMAT_R8_UNORM:
			case DXGI_FORMAT_R8_UINT:
			case DXGI_FORMAT_A8_UNORM:
				return 1;
			default:
				return 0;
			}
		}
	}

	bool RowLayout(DXGI_FORMAT a_format, std::uint32_t a_width, std::uint32_t a_height, std::uint32_t& o_rowBytes, std::uint32_t& o_rows)
	{
		bool compressed = false;
		const std::uint32_t bytes = BlockBytes(a_format, compressed);
		if (bytes == 0)
			return false;
		if (compressed) {
			o_rowBytes = std::max(1u, (a_width + 3) / 4) * bytes;
			o_rows = std::max(1u, (a_height + 3) / 4);
		} else {
			o_rowBytes = std::max(1u, a_width) * bytes;
			o_rows = std::max(1u, a_height);
		}
		return true;
	}

	const char* FormatName(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_BC1_UNORM:
			return "BC1_UNORM";
		case DXGI_FORMAT_BC1_UNORM_SRGB:
			return "BC1_UNORM_SRGB";
		case DXGI_FORMAT_BC2_UNORM:
			return "BC2_UNORM";
		case DXGI_FORMAT_BC3_UNORM:
			return "BC3_UNORM";
		case DXGI_FORMAT_BC3_UNORM_SRGB:
			return "BC3_UNORM_SRGB";
		case DXGI_FORMAT_BC4_UNORM:
			return "BC4_UNORM";
		case DXGI_FORMAT_BC5_UNORM:
			return "BC5_UNORM";
		case DXGI_FORMAT_BC7_UNORM:
			return "BC7_UNORM";
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return "BC7_UNORM_SRGB";
		case DXGI_FORMAT_R8G8B8A8_UNORM:
			return "R8G8B8A8_UNORM";
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			return "R8G8B8A8_UNORM_SRGB";
		case DXGI_FORMAT_B8G8R8A8_UNORM:
			return "B8G8R8A8_UNORM";
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
			return "R16G16B16A16_FLOAT";
		case DXGI_FORMAT_R16G16_FLOAT:
			return "R16G16_FLOAT";
		case DXGI_FORMAT_R10G10B10A2_UNORM:
			return "R10G10B10A2_UNORM";
		case DXGI_FORMAT_R11G11B10_FLOAT:
			return "R11G11B10_FLOAT";
		case DXGI_FORMAT_R24G8_TYPELESS:
			return "R24G8_TYPELESS";
		case DXGI_FORMAT_R32_TYPELESS:
			return "R32_TYPELESS";
		case DXGI_FORMAT_R32_FLOAT:
			return "R32_FLOAT";
		case DXGI_FORMAT_R8G8_UNORM:
			return "R8G8_UNORM";
		case DXGI_FORMAT_R8_UNORM:
			return "R8_UNORM";
		case DXGI_FORMAT_R16_FLOAT:
			return "R16_FLOAT";
		case DXGI_FORMAT_R32G8X24_TYPELESS:
			return "R32G8X24_TYPELESS";
		default:
			return "other";
		}
	}

	json ReadTexture2D(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11Resource* a_resource, File& a_file, std::uint32_t a_cropWidth,
		std::uint32_t a_cropHeight)
	{
		json d;
		d["file"] = a_file.Relative();
		ID3D11Texture2D* texture = nullptr;
		if (!a_resource || FAILED(a_resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture))) || !texture) {
			d["error"] = "not a 2D texture";
			return d;
		}
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		d["format"] = static_cast<int>(desc.Format);
		d["formatName"] = FormatName(desc.Format);
		d["fullWidth"] = desc.Width;
		d["fullHeight"] = desc.Height;
		d["mips"] = desc.MipLevels;
		d["arraySize"] = desc.ArraySize;
		d["sampleCount"] = desc.SampleDesc.Count;
		if (desc.SampleDesc.Count != 1) {
			texture->Release();
			d["error"] = "multisampled";
			return d;
		}
		const bool crop = a_cropWidth > 0 && a_cropHeight > 0 && desc.MipLevels == 1 && desc.ArraySize == 1 &&
		                  (a_cropWidth < desc.Width || a_cropHeight < desc.Height);
		const std::uint32_t width = crop ? std::min(a_cropWidth, desc.Width) : desc.Width;
		const std::uint32_t height = crop ? std::min(a_cropHeight, desc.Height) : desc.Height;
		d["width"] = width;
		d["height"] = height;
		d["cropped"] = crop;

		// Depth-stencil resources can only be copied whole (D3D11: no source box on depth-stencil / multisampled resources): such a target
		// is copied at full size and only its top-left rectangle is packed below.
		const bool boxCopy = crop && !(desc.BindFlags & D3D11_BIND_DEPTH_STENCIL);
		D3D11_TEXTURE2D_DESC sd = desc;
		sd.Width = boxCopy ? width : desc.Width;
		sd.Height = boxCopy ? height : desc.Height;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.BindFlags = 0;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		sd.MiscFlags = desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE;
		ID3D11Texture2D* staging = nullptr;
		const HRESULT hr = a_device->CreateTexture2D(&sd, nullptr, &staging);
		if (FAILED(hr) || !staging) {
			texture->Release();
			d["error"] = "staging texture not created (hr " + Hex(static_cast<std::uint32_t>(hr)) + ")";
			return d;
		}
		if (boxCopy) {
			const D3D11_BOX box{ 0, 0, 0, width, height, 1 };
			a_context->CopySubresourceRegion(staging, 0, 0, 0, 0, texture, 0, &box);
		} else {
			a_context->CopyResource(staging, texture);
		}
		texture->Release();

		json subs = json::array();
		std::uint64_t first = UINT64_MAX, total = 0;
		std::vector<std::uint8_t> row;
		for (std::uint32_t slice = 0; slice < sd.ArraySize; ++slice) {
			for (std::uint32_t mip = 0; mip < sd.MipLevels; ++mip) {
				const UINT sub = D3D11CalcSubresource(mip, slice, sd.MipLevels);
				const std::uint32_t w = std::max(1u, width >> mip), h = std::max(1u, height >> mip);
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (FAILED(a_context->Map(staging, sub, D3D11_MAP_READ, 0, &mapped))) {
					d["error"] = "map failed";
					staging->Release();
					d["subresources"] = subs;
					return d;
				}
				std::uint32_t rowBytes = 0, rows = 0;
				const bool known = RowLayout(sd.Format, w, h, rowBytes, rows);
				if (!known) {
					rowBytes = mapped.RowPitch;
					rows = h;
				}
				rowBytes = std::min<std::uint32_t>(rowBytes, mapped.RowPitch);
				std::uint64_t offset = a_file.Size();
				for (std::uint32_t r = 0; r < rows; ++r)
					a_file.Append(static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(r) * mapped.RowPitch, rowBytes);
				a_context->Unmap(staging, sub);
				const std::uint64_t bytes = static_cast<std::uint64_t>(rowBytes) * rows;
				first = std::min(first, offset);
				total += bytes;
				subs.push_back(json{ { "mip", mip }, { "slice", slice }, { "width", w }, { "height", h }, { "rowBytes", rowBytes }, { "rows", rows },
					{ "offset", offset }, { "bytes", bytes }, { "layoutKnown", known } });
			}
		}
		staging->Release();
		d["subresources"] = subs;
		d["offset"] = first == UINT64_MAX ? 0 : first;
		d["bytes"] = total;
		if (a_file.Failed())
			d["error"] = "write failed";
		return d;
	}
}

namespace SnapshotIO
{
	json StoreTexture(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11Texture2D* a_texture, const std::filesystem::path& a_storeRoot,
		const std::string& a_path, const std::string& a_tmpTag, std::uint64_t a_minFree)
	{
		D3D11_TEXTURE2D_DESC desc{};
		a_texture->GetDesc(&desc);
		std::string lower = a_path;
		for (auto& c : lower)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		char shape[96];
		std::snprintf(shape, sizeof(shape), "|%d|%u|%u|%u|%u", static_cast<int>(desc.Format), desc.Width, desc.Height, desc.MipLevels, desc.ArraySize);
		std::string key;
		if (!lower.empty()) {
			const std::string text = lower + shape;
			key = Hex(Hash(text.data(), text.size()));
		}
		std::error_code ec;
		if (!key.empty() && std::filesystem::exists(a_storeRoot / (key + ".json"), ec) && std::filesystem::exists(a_storeRoot / (key + ".bin"), ec)) {
			try {
				std::ifstream in(a_storeRoot / (key + ".json"), std::ios::binary);
				json stored = json::parse(in);
				if (std::filesystem::file_size(a_storeRoot / (key + ".bin"), ec) == stored.value("bytes", 0ull) && !ec) {
					stored["reused"] = true;
					return stored;
				}
			} catch (const std::exception&) {
				// unreadable entry: written again below
			}
		}
		std::filesystem::create_directories(a_storeRoot, ec);
		const auto space = std::filesystem::space(a_storeRoot, ec);
		if (ec || space.available < a_minFree) {
			char text[128];
			std::snprintf(text, sizeof(text), "not read back: less than %.0f GB free on the capture drive (path only)", static_cast<double>(a_minFree) / 1e9);
			return json{ { "error", text } };
		}
		const std::string tmpName = "tmp-" + a_tmpTag + ".bin";
		File file;
		file.Open(a_storeRoot / tmpName, tmpName);
		json d = ReadTexture2D(a_device, a_context, a_texture, file);
		file.Close();
		if (d.contains("error") || file.Failed()) {
			std::filesystem::remove(a_storeRoot / tmpName, ec);
			return json{ { "error", d.contains("error") ? d["error"].get<std::string>() : std::string("store write failed") } };
		}
		const std::string hash = Hex(file.HashValue());
		if (key.empty())
			key = "c" + hash;
		const auto bin = a_storeRoot / (key + ".bin");
		std::filesystem::remove(bin, ec);  // a stale entry of the same key (size mismatch) is replaced
		ec.clear();
		std::filesystem::rename(a_storeRoot / tmpName, bin, ec);
		if (ec) {
			std::filesystem::remove(a_storeRoot / tmpName, ec);
			return json{ { "error", "store rename failed" } };
		}
		d["file"] = "../texture-store/" + key + ".bin";
		json stored{ { "key", key }, { "path", a_path }, { "bytes", file.Size() }, { "fnv1a64", hash }, { "data", d } };
		std::ofstream out(a_storeRoot / (key + ".json"), std::ios::binary | std::ios::trunc);
		out << stored.dump(1, ' ', false, json::error_handler_t::replace);
		out.close();
		stored["reused"] = false;
		return stored;
	}
}
