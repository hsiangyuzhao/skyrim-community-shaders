// (54j) skin_index_test: which bones do the stored vertex bone indices of a character shape name? Production's CharacterCore::CaptureSkin run on the
// skinned shapes of fidelity captures with both rules, no device (the Backend calls it makes are stand-ins that keep the geometry).
// Usage: test.exe <geometry out file> <capture folder>...
//   per capture: what the stored indices can mean at all (data facts); why the old rule rejected the partition's bone list where it did; for every
//   shape with a bone list that skips bones, how much of it lies on the game's own depth when posed through that list and with skin-wide indices;
//   every shape the two rules read differently (pose error in units); and, for a fidelity pair, which of the two our plugin used in the
//   game at capture time (the bone words of the recorded Backend stream: what was traced then, not evidence of the engine's rule; that is the depth). The out file holds a hash of every captured geometry per rule (54i builds: the old one).
// Build with -DSKIN_INDEX_54I against 54i's CharacterCore: only the old rule exists there (the out files' "old" lines must be equal).
// Exit 1: a shape the new rule leaves out that the old one traced, a difference in a shape whose bone lists are all 0,1,2,.., a shape on the game's depth for a smaller
// part of its pixels under the new rule than under the old one, or a capture without skinned shapes. The out file's hashes differ between the rules only for
// the shapes listed (run.sh checks it).
#include "Features/RayTracing/CharacterCore.h"
#include "Features/RayTracing/ShapeClassify.h"

#include <DirectXPackedVector.h>

BOOL ScreplayQpc(LARGE_INTEGER* a_counter)  // the forced include's clock
{
	a_counter->QuadPart = 0;
	return TRUE;
}

namespace fs = std::filesystem;
namespace CC = RayTracingCharacterCore;
namespace SC = RayTracingSceneCore;
namespace RT = RayTracingRT;

namespace
{
	std::unique_ptr<RT::SkinGeometry> g_made;
}
// The Backend calls of CharacterCore / SceneCore (CaptureSkin reaches only the skin and alpha ones).
namespace RayTracingRT
{
	BlasHandle Backend::CreateBlasBody(std::unique_ptr<ChunkGeometry>) { std::abort(); }
	void Backend::ReleaseBlas(BlasHandle) {}
	AlphaTexture Backend::AcquireAlphaTextureBody(ID3D11Texture2D*, ID3D11ShaderResourceView*) { return 0; }
	void Backend::ReleaseAlphaTexture(AlphaTexture) {}
	std::uint32_t Backend::CreateAlphaInfoBody(BlasHandle, AlphaTexture, const AlphaMaterial&) { std::abort(); }
	SkinHandle Backend::CreateSkinShapeBody(std::unique_ptr<SkinGeometry> a_geometry)
	{
		g_made = std::move(a_geometry);
		return 1;
	}
	std::uint32_t Backend::CreateSkinAlphaInfoBody(SkinHandle, AlphaTexture, const AlphaMaterial&) { return 0; }
	bool Backend::RetainMaterialBody(std::uint16_t) { return false; }
	std::uint16_t Backend::AcquireMaterialBody(ID3D11Texture2D*, ID3D11ShaderResourceView*, const float[4], const MaterialEmission*, std::uint32_t, bool) { return kNoMaterial; }
	std::uint16_t Backend::AcquireTerrainMaterialBody(const TerrainLayerSource&, std::uint32_t, std::uint32_t) { return kNoMaterial; }
	void Backend::ReleaseMaterial(std::uint16_t) {}
	// The stream recorder: none here (Backend::recorder_ is null), so none of these runs.
	void Recorder::Write(RecOp, const RecWriter&) { std::abort(); }
	void RecScope::Enter(Recorder*) { std::abort(); }
	void RecScope::Leave() { std::abort(); }
	void RecPut(RecWriter&, const std::unique_ptr<SkinGeometry>&) {}
	void RecPut(RecWriter&, const std::unique_ptr<ChunkGeometry>&) {}
	void RecPut(RecWriter&, const AlphaMaterial&) {}
	void RecPut(RecWriter&, const TerrainLayerSource&) {}
	void RecPut(RecWriter&, const MaterialEmission*) {}
	void RecPut(RecWriter&, ID3D11Texture2D*) {}
	void RecPut(RecWriter&, ID3D11ShaderResourceView*) {}
	void RecPut(RecWriter&, const float*) {}
}

namespace
{
	std::uint64_t Hex(const json& a_v) { return std::strtoull(a_v.get<std::string>().c_str(), nullptr, 16); }
	json LoadJson(const fs::path& a_path)
	{
		std::ifstream in(a_path);
		return json::parse(in);
	}
	SC::Xform ReadXform(const json& a_j)
	{
		SC::Xform x;
		for (int i = 0; i < 9; ++i)
			x.rotate[i / 3][i % 3] = a_j["rotate"][i].get<float>();
		for (int i = 0; i < 3; ++i)
			x.translate[i] = a_j["translate"][i].get<float>();
		x.scale = a_j["scale"].get<float>();
		return x;
	}
	SC::Sphere ReadSphere(const json& a_a)
	{
		SC::Sphere s;
		for (int i = 0; i < 3; ++i)
			s.center[i] = a_a[i].get<float>();
		s.radius = a_a[3].get<float>();
		return s;
	}

	struct Capture
	{
		fs::path folder;
		std::uint32_t width = 0, height = 0;
		std::vector<float> depthW;  // view depth (clip w) of the game's depth buffer; 0 = sky
		double vp[16]{}, posAdjust[3]{};
		bool Blob(const json& a_ref, std::vector<std::uint8_t>& o_bytes) const
		{
			if (!a_ref.is_object())
				return false;
			std::ifstream in(folder / a_ref["file"].get<std::string>(), std::ios::binary);
			o_bytes.resize(a_ref["bytes"].get<std::size_t>());
			in.seekg(a_ref.value("offset", std::int64_t(0)));
			in.read(reinterpret_cast<char*>(o_bytes.data()), static_cast<std::streamsize>(o_bytes.size()));
			return in.good();
		}
		void Load(const fs::path& a_folder)
		{
			folder = a_folder;
			const json camera = LoadJson(folder / "camera.json");
			for (int i = 0; i < 16; ++i)
				vp[i] = camera["viewProj"][i].get<double>();
			for (int i = 0; i < 3; ++i)
				posAdjust[i] = camera["posAdjust"][i].get<double>();
			const json targets = LoadJson(folder / "screen" / "final" / "targets.json");
			width = targets["renderWidth"].get<std::uint32_t>();
			height = targets["renderHeight"].get<std::uint32_t>();
			// z / w = A + B / w with row 2 = A x row 3 + (0, 0, 0, B).
			const double A = (vp[8] * vp[12] + vp[9] * vp[13] + vp[10] * vp[14]) / (vp[12] * vp[12] + vp[13] * vp[13] + vp[14] * vp[14]), B = vp[11] - A * vp[15];
			depthW.assign(static_cast<std::size_t>(width) * height, 0.0f);
			for (const auto& t : targets["targets"]) {
				if (t["name"] != "depth")
					continue;
				std::vector<std::uint8_t> b;
				Blob(t, b);
				const std::uint32_t row = t["subresources"][0]["rowBytes"].get<std::uint32_t>();
				for (std::uint32_t y = 0; y < height; ++y)
					for (std::uint32_t x = 0; x < width; ++x) {
						std::uint32_t v;
						std::memcpy(&v, b.data() + static_cast<std::size_t>(y) * row + x * 4, 4);
						const double z = (v & 0xFFFFFF) / 16777215.0;  // R24G8
						depthW[static_cast<std::size_t>(y) * width + x] = z >= 1.0 ? 0.0f : static_cast<float>(B / (z - A));
					}
			}
		}
	};

	struct Posed
	{
		std::vector<float> p;  // relative to the shape's origin
		std::vector<std::uint32_t> words, indices;
	};
	/// SkinCharactersCS: the weighted sum of the bone matrices applied to the rest position.
	Posed Pose(const RT::SkinGeometry& a_g, const std::vector<float>& a_m)
	{
		Posed o;
		o.indices = a_g.indices;
		for (const auto& v : a_g.vertices) {
			float s[3]{};
			for (int i = 0; i < 4; ++i) {
				const float* m = a_m.data() + static_cast<std::size_t>((v.bones >> (8 * i)) & 0xFF) * 12;
				if (v.weights[i] != 0.0f)
					for (int r = 0; r < 3; ++r)
						s[r] += v.weights[i] * (m[r * 4] * v.position[0] + m[r * 4 + 1] * v.position[1] + m[r * 4 + 2] * v.position[2] + m[r * 4 + 3]);
			}
			o.p.insert(o.p.end(), s, s + 3);
			o.words.push_back(v.bones);
		}
		return o;
	}
	/// The bone words production itself gave the Backend, per skin handle (backend\stream.bin: CreateSkinShape records; the last one of a handle).
	std::map<std::uint32_t, std::vector<std::uint32_t>> RecordedWords(const fs::path& a_folder)
	{
		std::map<std::uint32_t, std::vector<std::uint32_t>> words;
		std::ifstream in(a_folder / "backend" / "stream.bin", std::ios::binary);
		in.seekg(sizeof(RT::kRecMagic) + sizeof(RT::kRecVersion));
		std::uint16_t op = 0;
		std::uint64_t size = 0;
		std::vector<std::uint32_t> last;
		bool pending = false;  // the Result record after a CreateSkinShape holds its handle
		while (in.read(reinterpret_cast<char*>(&op), 2) && in.read(reinterpret_cast<char*>(&size), 8)) {
			if (pending && op == static_cast<std::uint16_t>(RT::RecOp::Result) && size == 4) {
				std::uint32_t handle = 0;
				in.read(reinterpret_cast<char*>(&handle), 4);
				words[handle] = last;
				pending = false;
				continue;
			}
			if (op != static_cast<std::uint16_t>(RT::RecOp::CreateSkinShape)) {
				in.seekg(static_cast<std::streamoff>(size), std::ios::cur);
				continue;
			}
			std::vector<std::uint8_t> b(size);
			in.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(size));
			std::uint64_t count = 0;
			std::memcpy(&count, b.data() + 1, 8);
			auto& w = last;
			pending = true;
			w.resize(count);
			for (std::size_t v = 0; v < count; ++v)
				std::memcpy(&w[v], b.data() + 9 + v * sizeof(RT::SkinVertex) + offsetof(RT::SkinVertex, bones), 4);
		}
		return words;
	}
	struct Match
	{
		std::uint32_t front = 0, on = 0;  // pixels where the shape is the nearest opaque character surface and not behind the game's depth; on that depth
	};
	struct Layer
	{
		std::vector<float> w;
		std::vector<std::int32_t> id;
	};
	void Raster(const Capture& a_c, const Posed& a_p, const double a_origin[3], std::int32_t a_id, Layer& io_l)
	{
		struct V
		{
			double x, y, w;
		};
		std::vector<V> s(a_p.p.size() / 3);
		for (std::size_t v = 0; v < s.size(); ++v) {
			double q[4] = { 0, 0, 0, 1 };
			for (int i = 0; i < 3; ++i)
				q[i] = a_p.p[v * 3 + i] + a_origin[i] - a_c.posAdjust[i];
			double c[4]{};
			for (int r = 0; r < 4; ++r)
				for (int i = 0; i < 4; ++i)
					c[r] += a_c.vp[r * 4 + i] * q[i];
			s[v] = { (c[0] / c[3] * 0.5 + 0.5) * a_c.width, (0.5 - c[1] / c[3] * 0.5) * a_c.height, c[3] };
		}
		for (std::size_t t = 0; t + 2 < a_p.indices.size(); t += 3) {
			const V &a = s[a_p.indices[t]], &b = s[a_p.indices[t + 1]], &c = s[a_p.indices[t + 2]];
			if (a.w < 5.0 || b.w < 5.0 || c.w < 5.0)
				continue;
			const double area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
			if (area == 0.0)
				continue;
			const int x0 = std::max(0, static_cast<int>(std::floor(std::min({ a.x, b.x, c.x })))), x1 = std::min<int>(a_c.width - 1, static_cast<int>(std::max({ a.x, b.x, c.x })));
			const int y0 = std::max(0, static_cast<int>(std::floor(std::min({ a.y, b.y, c.y })))), y1 = std::min<int>(a_c.height - 1, static_cast<int>(std::max({ a.y, b.y, c.y })));
			for (int y = y0; y <= y1; ++y)
				for (int x = x0; x <= x1; ++x) {
					const double px = x + 0.5, py = y + 0.5;
					const double u = ((b.x - px) * (c.y - py) - (b.y - py) * (c.x - px)) / area, v = ((c.x - px) * (a.y - py) - (c.y - py) * (a.x - px)) / area, w = 1.0 - u - v;
					if (u < 0.0 || v < 0.0 || w < 0.0)
						continue;
					const float d = static_cast<float>(1.0 / (u / a.w + v / b.w + w / c.w));
					const std::size_t i = static_cast<std::size_t>(y) * a_c.width + x;
					if (io_l.id[i] < 0 || d < io_l.w[i]) {
						io_l.w[i] = d;
						io_l.id[i] = a_id;
					}
				}
		}
	}

	std::uint64_t Fnv(const void* a_p, std::size_t a_n, std::uint64_t a_h)
	{
		for (std::size_t i = 0; i < a_n; ++i)
			a_h = (a_h ^ static_cast<const std::uint8_t*>(a_p)[i]) * 1099511628211ull;
		return a_h;
	}
	std::string Line(const char* a_rule, const std::string& a_key, CC::SkinResult a_r, const CC::SkinStats& a_s, const CC::SkinOut& a_o)
	{
		std::uint64_t h = 1469598103934665603ull;
		if (g_made) {
			const auto& g = *g_made;
			h = Fnv(g.vertices.data(), g.vertices.size() * sizeof(RT::SkinVertex), h);
			h = Fnv(g.indices.data(), g.indices.size() * 4, h);
			h = Fnv(g.normals.data(), g.normals.size() * 4, h);
			h = Fnv(g.alphaUV.data(), g.alphaUV.size() * 4, h);
			h = Fnv(a_o.matrices.data(), a_o.matrices.size() * 4, h);
			h = Fnv(a_o.twinSamples, sizeof(a_o.twinSamples), h);
		}
		return std::format("{} {} result {} list {} wide {} placement {} triangles {} {:016x}\n", a_rule, a_key, static_cast<int>(a_r), a_s.paletteMode, a_s.globalMode, a_s.skipPlacement,
			a_o.triangles, h);
	}
}

int main(int argc, char** argv)
{
	if (argc < 3)
		return 2;
	alignas(RT::Backend) static std::byte storage[sizeof(RT::Backend)]{};  // zeroed, never constructed: only the stand-ins above run
	auto& backend = *reinterpret_cast<RT::Backend*>(storage);
	std::ofstream out(argv[1], std::ios::binary);
	int bad = 0;
	for (int arg = 2; arg < argc; ++arg) {
		Capture cap;
		cap.Load(argv[arg]);
		std::map<std::string, json> rest;
		std::string line;
		for (std::ifstream in(cap.folder / "characters" / "rest_vertices.jsonl"); std::getline(in, line);)
			if (!line.empty()) {
				json r = json::parse(line);
				rest[r["hash"].get<std::string>()] = r;
			}
		std::map<std::uint32_t, SC::Sphere> roots;
		std::map<std::uint32_t, std::string> actors;
		for (std::ifstream in(cap.folder / "characters" / "actors.jsonl"); std::getline(in, line);)
			if (!line.empty()) {
				const json a = json::parse(line);
				actors[a["serial"].get<std::uint32_t>()] = a.value("name", std::string("?"));
				if (a.contains("rootWorldBound"))
					roots[a["serial"].get<std::uint32_t>()] = ReadSphere(a["rootWorldBound"]);
			}
		struct Row
		{
			std::string actor, name;
			bool cutout, made[2]{};
			bool skips = false;    // a drawn partition's bone list is not 0,1,2,..
			Posed posed[3];        // old rule, new rule, always through the bone list
			std::uint32_t held = 0;  // the plugin in the game at capture time: 1 = the old rule's words, 2 = the new rule's, 3 = both (equal), 4 = neither
			double origin[3]{};
			std::uint32_t remapped = 0, vertices = 0, bones = 0;
			float maxError = 0.0f, meanError = 0.0f;
			Match match[3];
		};
		const auto recorded = RecordedWords(cap.folder);
		std::uint32_t pastList = 0, boundsOnly = 0, acceptedWrong = 0, heldCount[5]{};
		std::vector<Row> rows;
		// Data facts: partitions whose own bone list is not 0, 1, 2 ... ; of those, the ones where every stored index of a non-zero weight is an entry
		// of that list (skin-wide numbering), and the ones where some stored index is not below the list's length (cannot be partition-local).
		std::uint32_t skinned = 0, dynamic = 0, dismember = 0, over80 = 0, maxBones = 0, parts = 0, skipping = 0, allInList = 0, notLocal = 0, couldBeLocal = 0, outOfSkin = 0;
		std::map<std::string, int> layouts;
		for (std::ifstream in(cap.folder / "characters" / "shapes.jsonl"); std::getline(in, line);) {
			if (line.empty())
				continue;
			const json s = json::parse(line);
			const json& input = s["inputs"];
			if (!input.value("skinned", false))
				continue;
			CC::SkinFacts f;
			f.skinned = true;
			f.dynamic = input.value("dynamic", false);
			const json& part = s["skin"]["partition"];
			f.refsRead = f.partitionsRead = f.buffer0Read = f.boneListRead = true;
			f.partitionCount = part["numPartitions"].get<std::uint32_t>();
			f.boneCount = static_cast<std::uint32_t>(s["bones"].size());
			f.vertexDesc = Hex(part["restVertexDesc"]);
			f.vertexCount = part["vertexCount"].get<std::uint32_t>();
			const auto r = rest.find(part["restVertexHash"].get<std::string>());
			f.hasRawVertices = r != rest.end();
			f.vertexCopyRead = f.hasRawVertices && cap.Blob(r->second["data"], f.bytes);
			std::vector<std::uint8_t> blob;
			bool hiddenPart = false;
			for (const auto& p : part["partitions"]) {
				auto& slot = f.partitions.emplace_back();
				slot.numBones = p["numBones"].get<std::uint16_t>();
				slot.triangles = p["triangles"].get<std::uint32_t>();
				slot.hasBuffer = slot.bufferRead = true;
				slot.visible = p.value("visible", true);
				hiddenPart = hiddenPart || !slot.visible;
				if (p.contains("bones") && cap.Blob(p["bones"], blob)) {
					slot.palette.resize(slot.numBones);
					std::memcpy(slot.palette.data(), blob.data(), slot.palette.size() * 2);
				}
				if (p.contains("indices") && cap.Blob(p["indices"], blob) && blob.size() >= slot.triangles * 6ull) {
					slot.indices.resize(static_cast<std::size_t>(slot.triangles) * 3);
					std::memcpy(slot.indices.data(), blob.data(), slot.indices.size() * 2);
					slot.indicesRead = true;
				}
			}
			// Snapshots before 54g do not say which partitions were hidden (armour over a body part). The recorded geometry does: production anchors a
			// vertex of no drawn partition to bone 0 (word 0), so a partition all of whose own vertices are held as 0 was hidden.
			const auto held = s.contains("restCaptureSerial") && s["restCaptureSerial"].contains("skinHandle") ?
			                      recorded.find(s["restCaptureSerial"]["skinHandle"].get<std::uint32_t>()) :
			                      recorded.end();
			if (held != recorded.end() && held->second.size() == f.vertexCount && f.vertexCopyRead && !part["partitions"].empty() && !part["partitions"][0].contains("visible")) {
				std::vector<std::uint8_t> users(f.vertexCount, 0);
				for (const auto& p : f.partitions)
					for (const auto v : std::set<std::uint16_t>(p.indices.begin(), p.indices.end()))
						++users[v];
				const std::uint32_t wordAt = SC::Vertex::Offset(f.vertexDesc, SC::Vertex::kSkinning) + 8, size = SC::Vertex::Stride(f.vertexDesc);
				for (auto& p : f.partitions) {
					bool zero = true, stored = false;
					for (const auto v : p.indices)
						if (users[v] == 1) {
							std::uint32_t word;
							std::memcpy(&word, f.bytes.data() + static_cast<std::size_t>(v) * size + wordAt, 4);
							zero = zero && held->second[v] == 0;
							stored = stored || word != 0;
						}
					if (zero && stored && f.partitions.size() > 1) {
						p.visible = false;
						hiddenPart = true;
					}
				}
			}
			for (const auto& b : s["bones"]) {
				auto& bone = f.bones.emplace_back();
				bone.present = b.contains("world");
				bone.world = ReadXform(b["world"]);
				bone.skinToBone = ReadXform(b["skinToBone"]);
			}
			if (f.dynamic && s.contains("dynamicPositions") && cap.Blob(s["dynamicPositions"]["data"], blob) && blob.size() >= f.vertexCount * 16ull) {
				f.morphedRead = true;
				f.morphed.resize(f.vertexCount * 4ull);
				std::memcpy(f.morphed.data(), blob.data(), f.morphed.size() * 4);
			}
			f.shapeBound = ReadSphere(input["worldBound"]);
			f.rootBound = roots.contains(s["actorSerial"].get<std::uint32_t>()) ? roots[s["actorSerial"].get<std::uint32_t>()] : f.shapeBound;
			for (int i = 0; i < 3; ++i)
				f.origin[i] = s["ourOrigin"][i].get<double>();
			f.hasLighting = f.alphaRead = true;
			f.alphaTested = input.value("alphaTest", false);
			f.alphaFlags = input.value("alphaFlags", std::uint16_t(0));
			f.alphaThreshold = input.value("alphaThreshold", std::uint8_t(0));
			f.uv[2] = f.uv[3] = 1.0f;

			bool skips = false;
			++skinned;
			dynamic += f.dynamic;
			dismember += hiddenPart;
			over80 += f.boneCount > 80;
			maxBones = std::max(maxBones, f.boneCount);
			++layouts[std::format("{:016x}", f.vertexDesc)];
			const std::uint32_t stride = SC::Vertex::Stride(f.vertexDesc), skinAt = SC::Vertex::Offset(f.vertexDesc, SC::Vertex::kSkinning);
			for (const auto& p : f.partitions) {
				++parts;
				bool identity = true;
				for (std::size_t i = 0; i < p.palette.size(); ++i)
					identity = identity && p.palette[i] == i;
				const std::set<std::uint32_t> list(p.palette.begin(), p.palette.end());
				bool inList = true, below = true, inSkin = true;
				for (const auto v : p.indices) {
					const std::uint8_t* at = f.bytes.data() + static_cast<std::size_t>(v) * stride + skinAt;
					for (int i = 0; i < 4; ++i) {
						DirectX::PackedVector::HALF h;
						std::memcpy(&h, at + i * 2, 2);
						if (DirectX::PackedVector::XMConvertHalfToFloat(h) <= 0.0f)
							continue;
						inList = inList && list.contains(at[8 + i]);
						below = below && at[8 + i] < p.palette.size();
						inSkin = inSkin && at[8 + i] < f.boneCount;
					}
				}
				outOfSkin += !inSkin;
				if (!identity && !p.indices.empty()) {
					++skipping;
					skips = true;
					allInList += inList;
					notLocal += !below;
					couldBeLocal += below && !inList;
				}
			}

			Row row;
			row.actor = actors[s["actorSerial"].get<std::uint32_t>()];
			row.name = s["shape"].get<std::string>();
			row.cutout = f.alphaTested;
			row.skips = skips;
			row.bones = f.boneCount;
			std::copy_n(f.origin, 3, row.origin);
			const std::string key = cap.folder.filename().string() + "/" + std::to_string(rows.size());
			bool differs = false;
#ifdef SKIN_INDEX_54I
			constexpr int rules = 1;
#else
			constexpr int rules = 2;
#endif
			for (int rule = 0; rule < rules; ++rule) {
				std::uint32_t c[10]{};
				CC::SkinStats stats{ c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9] };
				CC::SkinConfig config;
				config.keepRest = true;
#ifndef SKIN_INDEX_54I
				config.skinWideBones = rule == 1;
#endif
				RayTracingShapeClass::ShapeRecord record;
				record.kind = RayTracingShapeClass::Kind::Character;
				CC::SkinOut made;
				g_made.reset();
				const auto result = CC::CaptureSkin(backend, f, config, {}, 0, record, stats, {}, made);
				out << Line(rule ? "new" : "old", key, result, stats, made);
				row.made[rule] = result == CC::SkinResult::Captured;
				if (!row.made[rule])
					continue;
				row.posed[rule] = Pose(*g_made, made.matrices);
#ifndef SKIN_INDEX_54I
				if (rule == 1 && skips) {
					// The same geometry through the partitions' bone lists, whatever the bounds say (an index past the list: unchanged).
					std::vector<std::uint8_t> done(f.vertexCount, 0);
					for (const auto& p : f.partitions)
						for (const auto v : p.visible ? p.indices : std::vector<std::uint16_t>{}) {
							if (done[v])
								continue;
							auto& word = g_made->vertices[v].bones;
							std::uint32_t list = 0;
							for (int i = 0; i < 4; ++i) {
								const std::uint32_t b = (word >> (8 * i)) & 0xFF;
								list |= (b < p.palette.size() ? p.palette[b] : b) << (8 * i);
							}
							word = list;
							done[v] = 1;
						}
					row.posed[2] = Pose(*g_made, made.matrices);
					// Production's sample (CharacterCore: at most 64 drawn vertices): does one of them hold an index past its partition's list?
					if (c[6]) {
						CC::SkinConfig list = config;
						list.skinWideBones = false;
						CC::SkinFacts open = f;  // no usable bound: the old rule then rejects the list only for an index past it
						open.shapeBound.radius = open.rootBound.radius = 0.0f;
						std::uint32_t k[10]{};
						CC::SkinStats kept{ k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9] };
						CC::SkinOut probe;
						CC::CaptureSkin(backend, open, list, {}, 0, record, kept, {}, probe);
						(k[6] ? pastList : row.remapped ? acceptedWrong : boundsOnly) += 1;
						if (!k[6] && !row.remapped && made.remappedVertices == 0 && probe.remappedVertices == 0)
							--boundsOnly;  // the list names the same bones for every drawn vertex
						else if (!k[6] && !row.remapped)
							std::printf("  REJECTED BY THE BOUNDS ONLY: %s '%s' (%u of %u vertices differ)\n", row.actor.c_str(), row.name.c_str(), probe.remappedVertices, made.vertices);
					}
				}
#endif
				row.vertices = made.vertices;
#ifndef SKIN_INDEX_54I
				row.remapped = made.remappedVertices;
#endif
			}
			if constexpr (rules == 2) {
				if (row.made[0] && !row.made[1]) {
					std::printf("  LEFT OUT BY THE NEW RULE ONLY: %s '%s'\n", row.actor.c_str(), row.name.c_str());
					bad = 1;
				}
				if (row.made[0] && row.made[1]) {
					std::set<std::uint32_t> used(row.posed[0].indices.begin(), row.posed[0].indices.end());
					double sum = 0.0;
					for (const auto v : used) {
						float d2 = 0.0f;
						for (int i = 0; i < 3; ++i)
							d2 += (row.posed[0].p[v * 3 + i] - row.posed[1].p[v * 3 + i]) * (row.posed[0].p[v * 3 + i] - row.posed[1].p[v * 3 + i]);
						row.maxError = std::max(row.maxError, std::sqrt(d2));
						sum += std::sqrt(d2);
						differs = differs || row.posed[0].words[v] != row.posed[1].words[v];
					}
					row.meanError = static_cast<float>(sum / std::max<std::size_t>(used.size(), 1));
					if (differs != (row.remapped > 0)) {
						std::printf("  REPORTED DIFFERENCE WRONG: '%s' words differ %d, reported vertices %u\n", row.name.c_str(), differs, row.remapped);
						bad = 1;
					}
				}
			}
			if (row.made[0] && row.made[1]) {
				const auto w = held;
				if (w != recorded.end() && w->second.size() == row.vertices) {
					bool same[2] = { true, true };
					for (const auto v : row.posed[0].indices)
						for (int rule = 0; rule < 2; ++rule)
							same[rule] = same[rule] && w->second[v] == row.posed[rule].words[v];
					row.held = same[0] ? (same[1] ? 3u : 1u) : (same[1] ? 2u : 4u);
				}
				++heldCount[row.held];
				if (row.held == 4) {
					std::uint32_t n[2]{}, example = 0;
					const std::set<std::uint32_t> used(row.posed[0].indices.begin(), row.posed[0].indices.end());
					for (const auto v : used)
						for (int rule = 0; rule < 2; ++rule)
							if (w->second[v] != row.posed[rule].words[v]) {
								++n[rule];
								example = v;
							}
					std::printf("  NEITHER: %s '%s' bones %u list %d, of %zu drawn vertices %u differ from the old rule, %u from the new; vertex %u held %08x, skin-wide %08x\n", row.actor.c_str(),
						row.name.c_str(), row.bones, row.skips, used.size(), n[0], n[1], example, w->second[example], row.posed[1].words[example]);
				}
			}
			if (!row.skips && row.remapped) {
				std::printf("  DIFFERENCE WITHOUT A SKIPPING LIST: '%s'\n", row.name.c_str());
				bad = 1;
			}
			rows.push_back(std::move(row));
		}
		if (!skinned) {
			std::printf("  NO SKINNED SHAPES\n");
			bad = 1;
		}
		std::printf("== %s (%ux%u)\n", cap.folder.filename().string().c_str(), cap.width, cap.height);
		std::printf("  skinned shapes %u (faces %u, with a hidden partition %u, over 80 bones %u, most bones %u), vertex formats %zu; partitions %u\n", skinned, dynamic, dismember, over80, maxBones,
			layouts.size(), parts);
		std::printf("  partitions whose bone list is not 0,1,2,..: %u; every stored index is an entry of the list (skin-wide): %u; some index past the list's length (cannot be local): %u; "
					"fits local only: %u; an index past the skin: %u\n",
			skipping, allInList, notLocal, couldBeLocal, outOfSkin);
		std::printf("  shapes with such a list: the old rule rejected the list for an index past it: %u, by the bounds only: %u, accepted it and poses the shape wrong: %u\n", pastList, boundsOnly,
			acceptedWrong);
		if (!recorded.empty())
			std::printf("  the plugin in the game at capture time (recorded stream) used: both rules' words (equal) %u, the new rule's only %u, the old rule's only %u, neither %u, no record %u\n", heldCount[3], heldCount[2],
				heldCount[1], heldCount[4], heldCount[0]);
#ifndef SKIN_INDEX_54I
		// The game's depth under each rule: opaque shapes share one depth buffer; a cut-out (holes unknown here) is measured on its own.
		const std::size_t n = static_cast<std::size_t>(cap.width) * cap.height;
		for (int rule = 0; rule < 3; ++rule) {
			auto pose = [&](const Row& a_row) -> const Posed& { return a_row.posed[rule == 2 && !a_row.skips ? 1 : rule]; };
			auto count = [&](const Layer& a_l) {
				for (std::size_t i = 0; i < n; ++i) {
					const float game = cap.depthW[i];
					if (a_l.id[i] < 0 || game == 0.0f)
						continue;
					const float tolerance = std::max(1.0f, 2e-3f * game), d = a_l.w[i] - game;
					if (d > tolerance)
						continue;  // behind what the game drew: hidden by something else
					auto& m = rows[a_l.id[i]].match[rule];
					++m.front;
					m.on += std::abs(d) <= tolerance;
				}
			};
			Layer all{ std::vector<float>(n), std::vector<std::int32_t>(n, -1) };
			for (std::size_t i = 0; i < rows.size(); ++i)
				if (rows[i].made[std::min(rule, 1)] && !rows[i].cutout)
					Raster(cap, pose(rows[i]), rows[i].origin, static_cast<std::int32_t>(i), all);
			count(all);
			for (std::size_t i = 0; i < rows.size(); ++i)
				if (rows[i].made[std::min(rule, 1)] && rows[i].cutout && rows[i].skips) {
					Layer own{ std::vector<float>(n), std::vector<std::int32_t>(n, -1) };
					Raster(cap, pose(rows[i]), rows[i].origin, static_cast<std::int32_t>(i), own);
					count(own);
				}
		}
		char list[8]{};
		std::size_t listLength = 0;
		if (getenv_s(&listLength, list, "SKIN_INDEX_LIST") == 0 && listLength > 1)
			for (const auto& row : rows)
				if (row.skips)
					std::printf("    %-28.28s %-30.30s on depth / in front: through the list %u/%u, old rule %u/%u, new rule %u/%u\n", row.actor.c_str(), row.name.c_str(), row.match[2].on,
						row.match[2].front, row.match[0].on, row.match[0].front, row.match[1].on, row.match[1].front);
		std::uint32_t changed = 0;
		Match sum[2], same, listed[3];
		std::uint32_t listShapes = 0;
		for (const auto& row : rows)
			if (row.skips) {
				++listShapes;
				for (int rule = 0; rule < 3; ++rule) {
					listed[rule].front += row.match[rule].front;
					listed[rule].on += row.match[rule].on;
				}
			}
		std::printf("  the %u shapes with such a list, on depth / in front: always through the list %u/%u, the old rule %u/%u, the new rule %u/%u\n", listShapes, listed[2].on, listed[2].front, listed[0].on,
			listed[0].front, listed[1].on, listed[1].front);
		std::printf("  %-28s %-30s %5s %11s %8s %8s  %-22s %-22s\n", "character", "shape", "bones", "verts", "max u", "mean u", "old: on depth/in front", "new: on depth/in front");
		for (const auto& row : rows) {
			if (!row.remapped) {
				same.front += row.match[1].front;
				same.on += row.match[1].on;
				continue;
			}
			++changed;
			if (row.match[0].front && static_cast<std::uint64_t>(row.match[1].on) * row.match[0].front < static_cast<std::uint64_t>(row.match[0].on) * row.match[1].front) {
				std::printf("  WORSE ON DEPTH: '%s'\n", row.name.c_str());
				bad = 1;
			}
			auto text = [](const Match& m) { return m.front ? std::format("{}/{} {:.1f}%", m.on, m.front, 100.0 * m.on / m.front) : std::string("not in view"); };
			for (int rule = 0; rule < 2; ++rule) {
				sum[rule].front += row.match[rule].front;
				sum[rule].on += row.match[rule].on;
			}
			std::printf("  %-28.28s %-30.30s %5u %5u/%5u %8.2f %8.2f  %-22s %-22s%s\n", row.actor.c_str(), row.name.c_str(), row.bones, row.remapped, row.vertices, row.maxError, row.meanError,
				text(row.match[0]).c_str(), text(row.match[1]).c_str(), row.cutout ? " cut-out" : "");
		}
		std::printf("  TOTAL: %u of %zu shapes read differently; on depth / in front: old %u/%u, new %u/%u; the unchanged shapes %u/%u\n", changed, rows.size(), sum[0].on, sum[0].front, sum[1].on,
			sum[1].front, same.on, same.front);
#endif
	}
	return bad;
}
