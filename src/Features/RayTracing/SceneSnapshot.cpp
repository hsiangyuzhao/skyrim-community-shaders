#include "SceneSnapshot.h"

#include "BuildLabel.h"
#include "Globals.h"
#include "Menu.h"
#include "State.h"
#include "Utils/LightCensus.h"
#include "Utils/Screenshot.h"

#include <format>

namespace RayTracingSnapshot
{
	namespace
	{
		std::int64_t Qpc()
		{
			LARGE_INTEGER v;
			QueryPerformanceCounter(&v);
			return v.QuadPart;
		}
		double QpcMs(std::int64_t a_ticks)
		{
			static LARGE_INTEGER f{};
			if (f.QuadPart == 0)
				QueryPerformanceFrequency(&f);
			return static_cast<double>(a_ticks) * 1000.0 / static_cast<double>(f.QuadPart);
		}
		std::string Hex64(std::uint64_t a_value) { return SnapshotIO::Hex(a_value); }
		std::string Address(const void* a_pointer) { return Hex64(reinterpret_cast<std::uintptr_t>(a_pointer)); }

		/// Pointer read under SEH (no C++ objects in this function).
		template <class T>
		bool ReadField(const void* a_base, std::size_t a_offset, T& o_value)
		{
			return SafeCopy(&o_value, static_cast<const std::uint8_t*>(a_base) + a_offset, sizeof(T));
		}

		const char* SafeCString(const char* a_text, char* o_buffer, std::size_t a_size)
		{
			o_buffer[0] = '\0';
			if (!a_text)
				return o_buffer;
			std::size_t i = 0;
			for (; i + 1 < a_size; ++i) {
				char c = 0;
				if (!SafeCopy(&c, a_text + i, 1) || c == '\0')
					break;
				o_buffer[i] = c;
			}
			o_buffer[i] = '\0';
			return o_buffer;
		}

		std::string Name(const RE::BSFixedString& a_name)
		{
			char buffer[260];
			return SafeCString(a_name.data(), buffer, sizeof(buffer));
		}
	}

	bool SafeCopy(void* a_destination, const void* a_source, std::size_t a_bytes)
	{
		if (!a_source || !a_destination)
			return false;
		__try {
			std::memcpy(a_destination, a_source, a_bytes);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	json TransformJson(const RE::NiTransform& a_t)
	{
		json r = json::array();
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				r.push_back(a_t.rotate.entry[i][j]);
		return json{ { "rotate", r }, { "translate", { a_t.translate.x, a_t.translate.y, a_t.translate.z } }, { "scale", a_t.scale } };
	}

	json GeometryIdentity(RE::BSGeometry* a_geometry, RE::TESObjectREFR* a_ref)
	{
		json id;
		id["geometry"] = Address(a_geometry);
		id["shape"] = Name(a_geometry->name);
		if (a_ref) {
			id["refFormID"] = Hex64(a_ref->GetFormID());
			if (auto* base = a_ref->GetBaseObject()) {
				id["baseFormID"] = Hex64(base->GetFormID());
				id["baseType"] = static_cast<int>(base->GetFormType());
				if (auto* model = base->As<RE::TESModel>()) {
					char buffer[260];
					id["model"] = SafeCString(model->GetModel(), buffer, sizeof(buffer));
				}
			}
		}
		json chain = json::array();
		const RE::NiAVObject* node = a_geometry->parent;
		for (int i = 0; i < 4 && node; ++i) {
			chain.push_back(Name(node->name));
			node = node->parent;
		}
		id["parents"] = chain;
		return id;
	}

	json ShaderInputs(RE::BSGeometry* a_geometry)
	{
		json s;
		const auto type = a_geometry->GetType();
		s["geometryType"] = static_cast<int>(type.get());
		s["dynamic"] = a_geometry->AsDynamicTriShape() != nullptr;
		s["hidden"] = a_geometry->GetFlags().any(RE::NiAVObject::Flag::kHidden);
		s["niFlags"] = static_cast<std::uint32_t>(a_geometry->GetFlags().underlying());
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		s["skinned"] = runtime.skinInstance.get() != nullptr;
		s["worldBound"] = { a_geometry->worldBound.center.x, a_geometry->worldBound.center.y, a_geometry->worldBound.center.z, a_geometry->worldBound.radius };
		auto* effect = runtime.properties[RE::BSGeometry::States::kEffect].get();
		if (auto* property = netimmerse_cast<RE::BSShaderProperty*>(effect)) {
			s["shaderProperty"] = property->GetRTTI() ? property->GetRTTI()->name : "?";
			s["shaderFlags"] = Hex64(property->flags.underlying());
			s["propertyAlpha"] = property->alpha;
			if (auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(property)) {
				if (auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(lighting->material)) {
					float materialAlpha = 1.0f;
					if (ReadField(material, 0x80, materialAlpha))
						s["materialAlpha"] = materialAlpha;
					s["materialFeature"] = static_cast<int>(material->GetFeature());
				}
			}
		} else {
			s["shaderProperty"] = effect ? "other" : "none";
		}
		if (auto* alpha = static_cast<const RE::NiAlphaProperty*>(runtime.properties[RE::BSGeometry::States::kProperty].get())) {
			s["alphaFlags"] = alpha->alphaFlags;
			s["alphaThreshold"] = alpha->alphaThreshold;
			s["alphaBlend"] = alpha->GetAlphaBlending();
			s["alphaTest"] = alpha->GetAlphaTesting();
		}
		return s;
	}

	json AlphaInputs(Context& a_context, RE::BSGeometry* a_geometry)
	{
		json a;
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		std::string path;
		ID3D11Texture2D* texture = nullptr;
		if (property && property->material) {
			auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(property->material);
			RE::NiSourceTexture* source = nullptr;
			if (ReadField(material, 0x48, source) && source) {
				path = Name(source->name);
				RE::BSGraphics::Texture* renderer = nullptr;
				if (ReadField(source, 0x48, renderer) && renderer) {
					ID3D11Texture2D* raw = nullptr;
					if (ReadField(renderer, 0x0, raw))
						texture = raw;
				}
			}
		}
		a["texturePath"] = path;
		if (texture) {
			std::string error;
			const std::string id = a_context.WriteTexture(texture, path, "alpha", error);
			if (!id.empty())
				a["texture"] = id;
			else
				a["textureError"] = error;
		} else {
			a["textureError"] = "no diffuse texture resource";
		}
		return a;
	}

	// ---- Context ----------------------------------------------------------------------------------------------------------------

	json Context::WriteBlob(const std::string& a_relative, const void* a_data, std::size_t a_bytes)
	{
		auto* file = folder->Open(a_relative);
		const std::uint64_t offset = file->Append(a_data, a_bytes);
		return json{ { "file", a_relative }, { "offset", offset }, { "bytes", a_bytes } };
	}

	json Context::WriteMesh(RE::BSGeometry* a_geometry)
	{
		auto* shape = a_geometry->AsTriShape();
		if (!shape)
			return json{ { "error", "not a BSTriShape" } };
		auto* data = a_geometry->GetGeometryRuntimeData().rendererData;
		if (!data)
			return json{ { "error", "no renderer data" } };
		RE::BSGraphics::TriShape tri{};
		if (!SafeCopy(&tri, data, sizeof(tri)) || !tri.rawVertexData)
			return json{ { "error", "the engine kept no CPU copy of the vertices" } };
		const auto& counts = shape->GetTrishapeRuntimeData();
		const std::uint32_t vertexCount = counts.vertexCount, triangleCount = counts.triangleCount;
		std::uint64_t descBits = 0;
		std::memcpy(&descBits, &tri.vertexDesc, sizeof(descBits));
		const std::uint32_t stride = static_cast<std::uint32_t>(descBits & 0xF) * 4;
		if (vertexCount == 0 || stride == 0)
			return json{ { "error", "empty / unknown vertex layout" }, { "vertexDesc", Hex64(descBits) } };
		std::vector<std::uint8_t> bytes(static_cast<std::size_t>(vertexCount) * stride);
		if (!SafeCopy(bytes.data(), tri.rawVertexData, bytes.size()))
			return json{ { "error", "vertex copy unreadable" } };
		std::vector<std::uint16_t> indices;
		bool haveIndices = false;
		if (tri.rawIndexData && triangleCount > 0) {
			indices.resize(static_cast<std::size_t>(triangleCount) * 3);
			haveIndices = SafeCopy(indices.data(), tri.rawIndexData, indices.size() * sizeof(std::uint16_t));
			if (!haveIndices)
				indices.clear();
		}
		SnapshotIO::Fnv64 h;
		h.Add(&descBits, sizeof(descBits));
		h.Add(bytes.data(), bytes.size());
		h.Add(indices.data(), indices.size() * sizeof(std::uint16_t));
		const std::uint64_t hash = h.value;
		if (auto it = meshes.find(hash); it != meshes.end())
			return json{ { "mesh", Hex64(hash) } };
		json m;
		m["hash"] = Hex64(hash);
		m["vertexDesc"] = Hex64(descBits);
		m["stride"] = stride;
		m["vertexCount"] = vertexCount;
		m["triangleCount"] = triangleCount;
		m["vertices"] = WriteBlob("geometry/meshes.bin", bytes.data(), bytes.size());
		if (haveIndices)
			m["indices"] = WriteBlob("geometry/meshes.bin", indices.data(), indices.size() * sizeof(std::uint16_t));
		else
			m["indicesError"] = tri.rawIndexData ? "index copy unreadable" : "no CPU index copy";
		folder->WriteLine("geometry/meshes.jsonl", m);
		meshes.emplace(hash, json{});
		return json{ { "mesh", Hex64(hash) } };
	}

	std::string Context::WriteTexture(void* a_texture2D, const std::string& a_path, const char* a_kind, std::string& o_error)
	{
		if (auto it = textures.find(a_texture2D); it != textures.end())
			return it->second;
		auto* texture = static_cast<ID3D11Texture2D*>(a_texture2D);
		D3D11_TEXTURE2D_DESC desc{};
		texture->GetDesc(&desc);
		const std::string id = std::format("t{:05}", textures.size());
		textures.emplace(a_texture2D, id);
		json line{ { "id", id }, { "path", a_path }, { "kind", a_kind }, { "format", static_cast<int>(desc.Format) }, { "width", desc.Width }, { "height", desc.Height },
			{ "mips", desc.MipLevels }, { "arraySize", desc.ArraySize } };
		json stored = SnapshotIO::StoreTexture(globals::d3d::device, globals::d3d::context, texture, storeRoot, a_path, std::format("{}-{}", frame, id), kStoreMinFreeBytes);
		if (stored.contains("error")) {
			o_error = stored["error"].get<std::string>();
			line["error"] = o_error;
			++textureErrors;
			if (o_error.find("path only") != std::string::npos)
				++texturesPathOnly;
		} else {
			const std::string key = stored.value("key", "");
			const std::uint64_t bytes = stored.value("bytes", 0ull);
			line["key"] = key;
			line["fnv1a64"] = stored.value("fnv1a64", "");
			line["bytes"] = bytes;
			line["data"] = stored["data"];
			line["reused"] = stored.value("reused", false);
			(stored.value("reused", false) ? textureBytesReused : textureBytesNew) += bytes;
			storeFiles[key] = json{ { "path", "../texture-store/" + key + ".bin" }, { "bytes", bytes }, { "fnv1a64", stored.value("fnv1a64", "") } };
		}
		folder->WriteLine("textures/textures.jsonl", line);
		return id;
	}

	// ---- Capture -----------------------------------------------------------------------------------------------------------------

	bool Capture::Arm(std::string& o_error)
	{
		if (Busy()) {
			o_error = "a snapshot is already in progress";
			return false;
		}
		auto dir = logger::log_directory();
		if (!dir) {
			o_error = "the SKSE log folder was not found";
			return false;
		}
		try {
			const auto root = *dir / "CommunityShaders" / "Capture";
			std::filesystem::create_directories(root);
			const auto space = std::filesystem::space(root);
			if (space.available < kMinFreeBytes) {
				o_error = std::format("not enough free disk space: {:.1f} GB free, {:.1f} GB needed", static_cast<double>(space.available) / 1e9,
					static_cast<double>(kMinFreeBytes) / 1e9);
				return false;
			}
		} catch (const std::exception& e) {
			o_error = e.what();
			return false;
		}
		state_ = State::Armed;
		armedQpc_ = Qpc();
		pairFolder_.clear();
		pairFire_ = false;
		closedQpc_ = 0;
		error_.clear();
		lastStatus_ = "armed: close the menu; the snapshot is taken 1 s later";
		logger::info("[RayTracing] Scene snapshot armed");
		return true;
	}

	bool Capture::ArmPair(const std::filesystem::path& a_folder, std::string& o_error)
	{
		// (54c) The pair flow checked the disk space and created the folder; the snapshot only waits for FirePair().
		if (Busy()) {
			o_error = "a snapshot is already in progress";
			return false;
		}
		state_ = State::Armed;
		armedQpc_ = Qpc();
		closedQpc_ = 0;
		error_.clear();
		pairFolder_ = a_folder;
		pairFire_ = false;
		lastStatus_ = "armed for a fidelity pair";
		return true;
	}

	bool Capture::FrameStart(std::uint32_t a_frame, const std::string& a_cellTag)
	{
		if (state_ == State::Armed) {
			const bool pair = !pairFolder_.empty();
			if (pair && !pairFire_)
				return false;  // (54c) a fidelity pair: fired by the pair flow on its recorded frame (it waited for the menu itself)
			const std::int64_t now = Qpc();
			if (!pair) {
				auto* ui = RE::UI::GetSingleton();
				const bool menuOpen = (globals::menu && globals::menu->IsEnabled) || (ui && (ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)));
				if (QpcMs(now - armedQpc_) > kArmTimeoutSeconds * 1000.0) {
					state_ = State::Idle;
					lastStatus_ = std::format("arm timed out: no world frame with the menu closed within {} s (main menu, paused or loading)", kArmTimeoutSeconds);
					logger::info("[RayTracing] Scene snapshot: {}", lastStatus_);
					return false;
				}
				if (menuOpen || !globals::state->inWorld) {
					closedQpc_ = 0;
					return false;
				}
				if (closedQpc_ == 0) {
					closedQpc_ = now;
					return false;
				}
				if (QpcMs(now - closedQpc_) < kDelaySeconds * 1000.0)
					return false;
			}
			// Fire: this frame.
			auto dir = logger::log_directory();
			std::string stamp = Util::Screenshot::MakeStamp().substr(0, 15);  // "YYYYMMDD-HHMMSS-mmm" -> YYYYMMDD-HHMMSS (as PointCapture)
			std::string tag;
			for (char c : a_cellTag)
				tag.push_back(std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
			if (tag.size() > 40)
				tag.resize(40);
			auto folder = *dir / "CommunityShaders" / "Capture" / std::format("scene-{}-{}", stamp, tag.empty() ? "unknown" : tag);
			for (int i = 2; std::filesystem::exists(folder); ++i)
				folder = *dir / "CommunityShaders" / "Capture" / std::format("scene-{}-{}-{}", stamp, tag.empty() ? "unknown" : tag, i);
			if (pair)
				folder = pairFolder_;
			folder_ = SnapshotIO::Folder{};
			std::string error;
			if (!folder_.Create(folder, error)) {
				Fail(error);
				return false;
			}
			context_ = Context{};
			context_.folder = &folder_;
			context_.frame = a_frame;
			context_.storeRoot = *dir / "CommunityShaders" / "Capture" / "texture-store";
			sections_ = json::array();
			traceCaptured_ = false;
			imagePending_ = false;
			censusRequested_ = false;
			censusReason_.clear();
			tapInstalled_ = false;
			frame_ = a_frame;
			startQpc_ = now;
			state_ = State::Firing;
			logger::info("[RayTracing] Scene snapshot: capturing frame {} into {}", a_frame, folder.string());
			return true;
		}
		if (state_ == State::Firing && a_frame != frame_) {
			// The frame ended without its after-G-buffer piece (a path that skips post-processing): finish with what there is.
			Section("screen_final", false, "the frame ended before the post-processing hook ran");
			Section("final_image", false, "the frame ended before the post-processing hook ran");
			EndFiring(false);
		}
		if (state_ == State::Finishing) {
			++finishFrames_;
			const bool censusWaiting = censusRequested_ && Util::LightCensus::Busy() && finishFrames_ < 900;
			const bool imageWaiting = imagePending_ && finishFrames_ < 120;
			if (imageWaiting || censusWaiting)
				return false;
			if (imagePending_) {
				imagePending_ = false;
				Section("final_image", false, "the presented image did not arrive within 120 frames");
				if (tapInstalled_) {
					Util::Screenshot::SetFinalImageTap(nullptr);
					tapInstalled_ = false;
				}
			}
			// The Light Census of the firing frame (Light Limit Fix wrote it on a worker thread).
			if (censusRequested_) {
				const std::string path = Util::LightCensus::LastFilePath();
				std::string error;
				if (Util::LightCensus::Busy())
					Section("lights_census", false, "the Light Census did not finish within 900 frames");
				else if (path.empty() || !std::filesystem::exists(path))
					Section("lights_census", false, "the Light Census of the snapshot frame wrote no file: " + Util::LightCensus::StatusLine());
				else if (std::error_code ec; std::filesystem::last_write_time(path, ec) < censusRequestTime_ || ec)
					Section("lights_census", false, "the only census file is older than the snapshot (the snapshot frame's census failed): " + path);
				else if (folder_.CopyIn(path, "lights/census.json", error))
					Section("lights_census", true, "", json{ { "source", path } });
				else
					Section("lights_census", false, error);
			} else {
				Section("lights_census", false, censusReason_.empty() ? "not requested" : censusReason_);
			}
			WriteManifest();
		}
		return false;
	}

	void Capture::Section(const std::string& a_name, bool a_present, const std::string& a_reason, json a_extra)
	{
		json entry = a_extra.is_object() ? std::move(a_extra) : json::object();
		entry["name"] = a_name;
		entry["present"] = a_present;
		if (!a_present)
			entry["reason"] = a_reason;
		sections_.push_back(std::move(entry));
	}

	bool Capture::HasSection(const std::string& a_name) const
	{
		for (const auto& s : sections_)
			if (s.value("name", "") == a_name)
				return true;
		return false;
	}

	void Capture::EndFiring(bool a_waitImage)
	{
		if (state_ != State::Firing)
			return;
		imagePending_ = a_waitImage;
		finishFrames_ = 0;
		state_ = State::Finishing;
		lastStatus_ = "writing: waiting for the presented image and the Light Census";
	}

	void Capture::ImageDone(bool a_ok, const std::string& a_reason)
	{
		if (!imagePending_)
			return;
		imagePending_ = false;
		Section("final_image", a_ok, a_reason, a_ok ? json{ { "file", "screen/final/final.png" } } : json::object());
	}

	void Capture::Fail(const std::string& a_error)
	{
		error_ = a_error;
		state_ = State::Failed;
		lastStatus_ = "failed: " + a_error;
		logger::warn("[RayTracing] Scene snapshot failed: {}", a_error);
	}

	void Capture::WriteManifest()
	{
		folder_.CloseAll();
		// Every section is listed: anything not reached is missing with that reason.
		for (const char* name : { "meta", "camera", "screen_prepass", "geometry", "terrain", "characters", "wind", "textures", "materials", "lights_selection", "water",
				 "screen_final", "final_image", "lights_census", "rt_frame", "selector_state", "ao_prev_inputs", "chunk_membership" })
			if (!HasSection(name))
				Section(name, false, "not reached (an earlier step failed or the frame took another path; see CommunityShaders.log)");
		json manifest;
		manifest["format"] = "cs-scene-snapshot";
		manifest["version"] = kFormatVersion;
		manifest["minorVersion"] = kFormatMinorVersion;
		manifest["build"] = BuildLabel::kBuild;
		manifest["frame"] = frame_;
		manifest["captureMs"] = QpcMs(Qpc() - startQpc_);
		manifest["sections"] = sections_;
		json files = json::array();
		std::uint64_t total = 0;
		std::uint32_t failedFiles = 0;
		for (const auto& f : folder_.Closed()) {
			files.push_back(json{ { "path", f.path }, { "bytes", f.bytes }, { "fnv1a64", SnapshotIO::Hex(f.fnv1a64) }, { "writeFailed", f.failed } });
			total += f.bytes;
			failedFiles += f.failed ? 1u : 0u;
		}
		manifest["files"] = files;
		json external = json::array();
		for (const auto& [key, f] : context_.storeFiles)
			external.push_back(f);
		manifest["externalFiles"] = external;
		manifest["textureStore"] = json{ { "newBytes", context_.textureBytesNew }, { "reusedBytes", context_.textureBytesReused } };
		manifest["totalBytes"] = total;
		std::string text = manifest.dump(1, ' ', false, json::error_handler_t::replace);
		std::ofstream out(folder_.Root() / "manifest.json", std::ios::binary | std::ios::trunc);
		out << text;
		out.close();
		std::uint32_t present = 0, missing = 0;
		std::string missingNames;
		for (const auto& s : sections_) {
			if (s.value("present", false)) {
				++present;
			} else {
				++missing;
				missingNames += std::format("{}{} ({})", missingNames.empty() ? "" : "; ", s.value("name", "?"), s.value("reason", "?"));
			}
		}
		const double seconds = QpcMs(Qpc() - startQpc_) / 1000.0;
		const bool failed = failedFiles || !out.good();
		lastStatus_ = std::format("{}last snapshot: {}, {:.0f} MB, {:.1f} s; sections present {}, missing {}{}{}{}", failed ? "FAILED: manifest or files not written; " : "", folder_.Root().string(),
			static_cast<double>(total) / (1024.0 * 1024.0), seconds, present, missing, missingNames.empty() ? "" : ": ", missingNames,
			failedFiles ? std::format("; {} file(s) failed to write", failedFiles) : "");
		logger::info("[RayTracing] Scene snapshot written: {}", lastStatus_);
		state_ = failed ? State::Failed : State::Done;
	}

	std::string Capture::StatusLine() const
	{
		switch (state_) {
		case State::Idle:
			return lastStatus_.empty() ? "no snapshot taken this session" : lastStatus_;
		case State::Armed:
			return "armed: close the menu; the snapshot is taken 1 s later (one frame, a short freeze)";
		case State::Firing:
			return "capturing";
		default:
			return lastStatus_;
		}
	}
}
