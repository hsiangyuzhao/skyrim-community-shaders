// screfrender: the reference scene, built directly from a snapshot's raw inputs (format: specs\spec-batch54b.md, spec-batch54c.md).
// Nothing here comes from the production CPU half: the decisions (which shapes occlude, classes, alpha) are the reference's own, written
// down in specs\spec-s03.md §2.
#include "common.h"

#include <climits>
#include <cstdlib>

namespace ref
{
	namespace
	{
		struct BlobFiles
		{
			std::map<fs::path, std::unique_ptr<std::ifstream>> open;
			std::ifstream* Get(const fs::path& a_path)
			{
				auto it = open.find(a_path);
				if (it != open.end())
					return it->second.get();
				auto f = std::make_unique<std::ifstream>(a_path, std::ios::binary);
				if (!*f)
					return nullptr;
				auto* p = f.get();
				open.emplace(a_path, std::move(f));
				return p;
			}
		};
		thread_local BlobFiles t_blobs;

		std::uint64_t ParseHex(const std::string& a_s) { return a_s.empty() ? 0 : std::stoull(a_s, nullptr, 16); }

		/// Skyrim SE's BSVertexDesc (64 bits): bits 0-3 vertex size (dwords), then 4-bit dword offsets: 8 uv, 12 uv2, 16 normal, 20 tangent,
		/// 24 colour, 28 skinning, 32 landscape, 36 eye; flags from bit 44: 1 vertex, 2 uv, 4 uv2, 8 normal, 0x10 tangent, 0x20 colours,
		/// 0x40 skinned, 0x80 land, 0x100 eye, 0x200 instance, 0x400 full precision.
		struct VertexDesc
		{
			std::uint32_t stride = 0, uv = 0, normal = 0, color = 0, skin = 0;
			std::uint32_t flags = 0;
			bool fullPrec = true;
			explicit VertexDesc(std::uint64_t a_d)
			{
				stride = static_cast<std::uint32_t>(a_d & 0xF) * 4;
				uv = static_cast<std::uint32_t>((a_d >> 8) & 0xF) * 4;
				normal = static_cast<std::uint32_t>((a_d >> 16) & 0xF) * 4;
				color = static_cast<std::uint32_t>((a_d >> 24) & 0xF) * 4;
				skin = static_cast<std::uint32_t>((a_d >> 28) & 0xF) * 4;
				flags = static_cast<std::uint32_t>(a_d >> 44);
				// Positions are float3 + a float (16 bytes) or half3 + a half (8 bytes): the first attribute after them says which.
				std::uint32_t first = stride;
				for (const std::uint32_t o : { uv, normal, color, skin })
					if (o && o < first)
						first = o;
				fullPrec = (flags & 0x400) || first >= 16;
			}
			bool HasVertex() const { return flags & 1; }
			bool HasUV() const { return flags & 2; }
			bool HasNormal() const { return flags & 8; }
			bool HasColor() const { return flags & 0x20; }
			bool HasSkin() const { return flags & 0x40; }
		};

		struct Decoded
		{
			std::vector<double> pos;     // xyz (mesh space)
			std::vector<float> nrm;      // xyz
			std::vector<float> uv;       // uv
			std::vector<float> alpha;    // vertex colour alpha
			std::vector<float> weights;  // 4 per vertex
			std::vector<std::uint8_t> bones;  // 4 per vertex
		};

		bool Decode(const std::vector<std::uint8_t>& a_bytes, std::uint64_t a_desc, std::uint32_t a_count, Decoded& o_d, std::string& o_error)
		{
			const VertexDesc d(a_desc);
			if (d.stride == 0 || a_bytes.size() < static_cast<std::size_t>(d.stride) * a_count) {
				o_error = std::format("vertex data {} bytes < {} x {}", a_bytes.size(), d.stride, a_count);
				return false;
			}
			o_d.pos.assign(static_cast<std::size_t>(a_count) * 3, 0.0);
			o_d.nrm.assign(static_cast<std::size_t>(a_count) * 3, 0.0f);
			o_d.uv.assign(static_cast<std::size_t>(a_count) * 2, 0.0f);
			o_d.alpha.assign(a_count, 1.0f);
			if (d.HasSkin()) {
				o_d.weights.assign(static_cast<std::size_t>(a_count) * 4, 0.0f);
				o_d.bones.assign(static_cast<std::size_t>(a_count) * 4, 0);
			}
			for (std::uint32_t v = 0; v < a_count; ++v) {
				const std::uint8_t* p = a_bytes.data() + static_cast<std::size_t>(v) * d.stride;
				if (d.HasVertex()) {
					if (d.fullPrec) {
						float f[3];
						std::memcpy(f, p, 12);
						for (int i = 0; i < 3; ++i)
							o_d.pos[v * 3 + i] = f[i];
					} else {
						std::uint16_t h[3];
						std::memcpy(h, p, 6);
						for (int i = 0; i < 3; ++i)
							o_d.pos[v * 3 + i] = HalfToFloat(h[i]);
					}
				}
				if (d.HasUV()) {
					std::uint16_t h[2];
					std::memcpy(h, p + d.uv, 4);
					o_d.uv[v * 2 + 0] = HalfToFloat(h[0]);
					o_d.uv[v * 2 + 1] = HalfToFloat(h[1]);
				}
				if (d.HasNormal())
					for (int i = 0; i < 3; ++i)
						o_d.nrm[v * 3 + i] = static_cast<float>(p[d.normal + i]) / 127.5f - 1.0f;
				if (d.HasColor())
					o_d.alpha[v] = static_cast<float>(p[d.color + 3]) / 255.0f;
				if (d.HasSkin()) {
					std::uint16_t h[4];
					std::memcpy(h, p + d.skin, 8);
					for (int i = 0; i < 4; ++i) {
						o_d.weights[v * 4 + i] = HalfToFloat(h[i]);
						o_d.bones[v * 4 + i] = p[d.skin + 8 + i];
					}
				}
			}
			return true;
		}

		// (accept addendum 4a) refraction: a heat-haze plane (fires' Warp / L2_Plane03): it only bends the picture, it is no surface
		constexpr std::uint64_t kSfRefraction = 1ull << 15;
		constexpr std::uint64_t kSfVertexAlpha = 1ull << 3, kSfCastShadows = 1ull << 9, kSfDecal = 1ull << 26, kSfDynamicDecal = 1ull << 27, kSfLodObjects = 1ull << 34,
								kSfTwoSided = 1ull << 36, kSfVertexColors = 1ull << 37, kSfBillboard = 1ull << 45, kSfTreeAnim = 1ull << 61, kSfHdLod = 1ull << 63;

		void Count(Scene& a_s, const std::string& a_key, std::int64_t a_n = 1) { a_s.stats[a_key] = a_s.stats.value(a_key, std::int64_t(0)) + a_n; }

		/// The reference's occluder rule (spec-s03 §2.2): drawn lit geometry. Returns "" when included, else the reason.
		std::string Exclusion(const json& a_rec, std::uint64_t a_flags)
		{
			const json& in = a_rec.contains("inputs") ? a_rec["inputs"] : json::object();
			if (in.value("hidden", false))
				return "hidden";
			if (in.value("shaderProperty", std::string()) != "BSLightingShaderProperty")
				return "not a Lighting shader (" + in.value("shaderProperty", std::string("none")) + ")";
			if (a_flags & (kSfDecal | kSfDynamicDecal))
				return "decal";
			if (a_flags & kSfBillboard)
				return "billboard (camera-facing at draw time; its world transform is not what is drawn)";
			if (a_flags & kSfRefraction) {
				char haze[8]{};
				std::size_t envLen = 0;
				if (!(getenv_s(&envLen, haze, "SCREF_HAZE_SOLID") == 0 && haze[0] == '1'))  // 1: the answer before addendum 4a (traced as an opaque plane)
					return "refraction (heat haze: no depth, no surface)";
			}
			return {};
		}

		AlphaMat ReadAlpha(Scene& a_s, const json& a_rec, std::uint64_t a_flags, bool a_hasColors)
		{
			AlphaMat m;
			const json& in = a_rec.contains("inputs") ? a_rec["inputs"] : json::object();
			m.test = in.value("alphaTest", false);
			m.blend = in.value("alphaBlend", false);
			m.threshold = static_cast<float>(in.value("alphaThreshold", 0)) / 255.0f;
			m.materialAlpha = in.value("materialAlpha", 1.0f);
			const bool lod = (a_flags & (kSfLodObjects | kSfHdLod)) != 0;
			m.vertexAlpha = a_hasColors && (a_flags & kSfVertexColors) && !(a_flags & kSfTreeAnim) && !lod;
			if (a_rec.contains("material") && a_rec["material"].is_object() && a_rec["material"].contains("uvTransform"))
				for (int i = 0; i < 4; ++i)
					m.uv[i] = a_rec["material"]["uvTransform"][i].get<float>();
			if (!m.test && !m.blend && m.materialAlpha >= 1.0f)
				return m;
			std::string tex;
			if (a_rec.contains("alpha") && a_rec["alpha"].is_object() && a_rec["alpha"].contains("texture") && a_rec["alpha"]["texture"].is_string())
				tex = a_rec["alpha"]["texture"].get<std::string>();
			if (tex.empty() && a_rec.contains("material") && a_rec["material"].is_object() && a_rec["material"].contains("diffuse") &&
				a_rec["material"]["diffuse"].is_string())
				tex = a_rec["material"]["diffuse"].get<std::string>();
			auto it = a_s.textureIndex.find(tex);
			if (it == a_s.textureIndex.end()) {
				m.missing = true;
				return m;
			}
			m.texture = it->second;
			return m;
		}

		std::uint8_t CharacterClass(const json& a_rec)
		{
			const int feature = a_rec.contains("inputs") ? a_rec["inputs"].value("materialFeature", 0) : 0;
			if (a_rec.value("hair", false) || feature == 6)
				return kClsHair;
			if (feature == 4 || feature == 5 || feature == 16)  // FaceGen, FaceGen RGB tint (body skin), eye
				return kClsSkin;
			return kClsClothing;
		}

		std::uint8_t StaticClass(const json& a_rec, std::uint64_t a_flags)
		{
			const int baseType = a_rec.value("baseType", 0);
			if (baseType == 38 || baseType == 39 || (a_flags & kSfTreeAnim))  // TREE, FLOR, tree-animated
				return kClsFoliage;
			return kClsStatic;
		}

		/// (accept amendment 4, 4.1) One plant's pose values (wind.json "current": TreeParams.yzw and the timer of the snapshot frame).
		struct WindValues
		{
			float magnitude = 0, amplitude = 0, frequency = 0, timer = 0;
		};

		/// WindFoliageCS.hlsl mode 1 (= the game's Utility.hlsl / Lighting.hlsl TREE_ANIM), in float, mesh space, on the rest vertices.
		void PoseWind(Scene& o_s, Decoded& io_d, const WindValues& a_w)
		{
			const float t = (a_w.frequency * a_w.magnitude) * a_w.timer;
			auto smooth = [](float v) { return v * v * (3.0f - 2.0f * v); };
			const std::size_t n = io_d.pos.size() / 3;
			for (std::size_t v = 0; v < n; ++v) {
				const float p[3] = { static_cast<float>(io_d.pos[v * 3]), static_cast<float>(io_d.pos[v * 3 + 1]), static_cast<float>(io_d.pos[v * 3 + 2]) };
				const float dotP = p[0] + p[1] + p[2];
				auto wave = [&](float k) {
					const float x = k * t + dotP + 0.5f;
					return smooth(std::fabs(2.0f * (x - std::floor(x)) - 1.0f));
				};
				const float w = (wave(0.1f) + 0.1f * wave(0.25f)) * (io_d.alpha[v] * a_w.amplitude);
				float q[3];
				for (int i = 0; i < 3; ++i)
					q[i] = p[i] + io_d.nrm[v * 3 + i] * w;
				if (!std::isfinite(q[0]) || !std::isfinite(q[1]) || !std::isfinite(q[2]) || (q[0] == p[0] && q[1] == p[1] && q[2] == p[2]))
					continue;
				++o_s.wind.verticesMoved;
				double d2 = 0;
				for (int i = 0; i < 3; ++i) {
					d2 += (double(q[i]) - p[i]) * (double(q[i]) - p[i]);
					io_d.pos[v * 3 + i] = q[i];
				}
				o_s.wind.maxDisplacement = std::max(o_s.wind.maxDisplacement, std::sqrt(d2));
			}
		}

		void AppendShape(Scene& a_s, Shape a_shape, const std::vector<double>& a_worldPos, const std::vector<float>& a_worldNrm, const Decoded& a_d,
			const std::vector<std::uint32_t>& a_idx)
		{
			const std::uint32_t vcount = static_cast<std::uint32_t>(a_worldPos.size() / 3);
			a_shape.firstVertex = static_cast<std::uint32_t>(a_s.positions.size() / 3);
			a_shape.vertexCount = vcount;
			a_shape.firstIndex = static_cast<std::uint32_t>(a_s.indices.size());
			if (a_shape.character && a_shape.maxEdge == 0)
				for (std::size_t t = 0; t + 2 < a_idx.size(); t += 3)
					for (int e = 0; e < 3; ++e) {
						const std::uint32_t p = a_idx[t + e], q = a_idx[t + (e + 1) % 3];
						if (p >= vcount || q >= vcount)
							continue;
						double l2 = 0;
						for (int c = 0; c < 3; ++c)
							l2 += (a_worldPos[p * 3 + c] - a_worldPos[q * 3 + c]) * (a_worldPos[p * 3 + c] - a_worldPos[q * 3 + c]);
						a_shape.maxEdge = std::max(a_shape.maxEdge, std::sqrt(l2));
					}
			for (std::uint32_t v = 0; v < vcount; ++v) {
				for (int i = 0; i < 3; ++i) {
					a_s.positions.push_back(static_cast<float>(a_worldPos[v * 3 + i] - a_s.posAdjust[i]));
					a_s.normals.push_back(v * 3 + i < a_worldNrm.size() ? a_worldNrm[v * 3 + i] : 0.0f);
				}
				a_s.uvs.push_back(v * 2 + 1 < a_d.uv.size() ? a_d.uv[v * 2] : 0.0f);
				a_s.uvs.push_back(v * 2 + 1 < a_d.uv.size() ? a_d.uv[v * 2 + 1] : 0.0f);
				a_s.valpha.push_back(v < a_d.alpha.size() ? a_d.alpha[v] : 1.0f);
			}
			std::uint32_t tris = 0;
			for (std::size_t t = 0; t + 2 < a_idx.size(); t += 3) {
				if (a_idx[t] >= vcount || a_idx[t + 1] >= vcount || a_idx[t + 2] >= vcount)
					continue;
				a_s.indices.push_back(a_idx[t]);
				a_s.indices.push_back(a_idx[t + 1]);
				a_s.indices.push_back(a_idx[t + 2]);
				++tris;
			}
			a_shape.triangleCount = tris;
			if (tris)
				a_s.shapes.push_back(std::move(a_shape));
		}

		void Normalize3(float* a_v)
		{
			const float l = std::sqrt(a_v[0] * a_v[0] + a_v[1] * a_v[1] + a_v[2] * a_v[2]);
			if (l > 0)
				for (int i = 0; i < 3; ++i)
					a_v[i] /= l;
		}

		constexpr double kFrontWinding = 1.0;  // cross(v1 - v0, v2 - v0) points along the recorded normals (measured: spec-s03 §2.3)
		/// One mesh in world space waiting for normal welding / hand split / tessellation (characters are welded per actor, spec-s03 §2.3).
		struct MeshItem
		{
			Shape shape;
			std::vector<double> wp;
			std::vector<float> wn;
			Decoded d;
			std::vector<std::uint32_t> idx;
			bool derive = false;                 // no recorded vertex normals
			std::vector<std::uint8_t> handSide;  // skinned: per vertex 1 = left hand, 2 = right (total weight on that hand's bones > 0.5); empty = none
			std::vector<std::uint8_t> heaviestSide;  // the earlier single-heaviest-bone rule (to log how many triangles the new rule moved)
			std::uint8_t heldSide = 0;           // rigid: 1 / 2 = held in the left / right hand (parents SHIELD / WEAPON / ... Hand)
		};

		constexpr double kWeldTolerance = 0.01;  // units (0.14 mm): positions closer than this are one point (union-find, not grid snapping)
		constexpr double kCreaseCos = 0.5;       // 60 deg crease angle: normals further apart than this stay separate (hard edges)

		/// Smooth vertex normals over a set of meshes (one world shape, or every shape of one actor: neck / wrist / ankle seams weld across
		/// shapes). Per vertex an "own" normal: the recorded one, or (no recorded normals) the area-weighted sum of its faces (Gouraud 1971;
		/// Max 1999), oriented by kFrontWinding. Vertices within kWeldTolerance are one position (union-find over a spatial hash); within a
		/// position the vertices are clustered by the crease angle (greedy seeds, kCreaseCos) and every vertex of a cluster gets the cluster's
		/// normalised mean: identical normals at coincident vertices, so Phong tessellation has no cracks (Boubekeur & Alexa 2008), and creases
		/// sharper than 60 deg stay hard. Recorded normals are only re-averaged when a_weldRecorded (characters).
		void WeldNormals(Scene& o_s, std::vector<MeshItem*>& a_items, bool a_weldRecorded)
		{
			struct V
			{
				std::uint32_t item, v;
			};
			std::vector<V> all;
			std::vector<std::array<double, 3>> own;
			for (std::uint32_t it = 0; it < a_items.size(); ++it) {
				MeshItem& m = *a_items[it];
				const std::size_t n = m.wp.size() / 3;
				std::vector<double> acc(n * 3, 0.0);
				std::int64_t agree = 0, disagree = 0;
				for (std::size_t t = 0; t + 2 < m.idx.size(); t += 3) {
					const std::uint32_t a = m.idx[t], b = m.idx[t + 1], c = m.idx[t + 2];
					if (a >= n || b >= n || c >= n)
						continue;
					double e1[3], e2[3], fn[3];
					for (int k = 0; k < 3; ++k) {
						e1[k] = m.wp[b * 3 + k] - m.wp[a * 3 + k];
						e2[k] = m.wp[c * 3 + k] - m.wp[a * 3 + k];
					}
					fn[0] = e1[1] * e2[2] - e1[2] * e2[1];
					fn[1] = e1[2] * e2[0] - e1[0] * e2[2];
					fn[2] = e1[0] * e2[1] - e1[1] * e2[0];
					for (const std::uint32_t v : { a, b, c })
						for (int k = 0; k < 3; ++k)
							acc[v * 3 + k] += kFrontWinding * fn[k];
					if (!m.derive) {
						double dn = 0;
						for (const std::uint32_t v : { a, b, c })
							for (int k = 0; k < 3; ++k)
								dn += fn[k] * m.wn[v * 3 + k];
						(dn > 0 ? agree : disagree)++;
					}
				}
				if (!m.derive) {
					Count(o_s, "windingVsRecordedNormals: cross(e1, e2) along the normals", agree);
					Count(o_s, "windingVsRecordedNormals: against the normals", disagree);
					if (m.shape.character && agree + disagree > 0 && disagree * 10 > agree + disagree)
						o_s.windingOutliers.push_back({ m.shape.name, static_cast<double>(agree) / static_cast<double>(agree + disagree) });
				}
				for (std::size_t v = 0; v < n; ++v) {
					std::array<double, 3> o{};
					if (m.derive)
						o = { acc[v * 3], acc[v * 3 + 1], acc[v * 3 + 2] };
					else
						o = { m.wn[v * 3], m.wn[v * 3 + 1], m.wn[v * 3 + 2] };
					const double l = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
					if (l > 0)
						for (double& x : o)
							x /= l;
					own.push_back(o);
					all.push_back({ it, static_cast<std::uint32_t>(v) });
				}
				Count(o_s, m.derive ? "normalsDerived (shapes)" : (a_weldRecorded ? "normalsWelded (shapes)" : "normalsRecorded (shapes)"));
			}
			// Union-find over positions within the tolerance (cells of the tolerance size, 27 neighbours).
			std::vector<std::uint32_t> parent(all.size());
			for (std::uint32_t i = 0; i < parent.size(); ++i)
				parent[i] = i;
			auto find = [&](std::uint32_t x) {
				while (parent[x] != x)
					x = parent[x] = parent[parent[x]];
				return x;
			};
			auto pos = [&](std::uint32_t i) { return &a_items[all[i].item]->wp[all[i].v * 3]; };
			auto key = [](std::int64_t x, std::int64_t y, std::int64_t z) {
				return (static_cast<std::uint64_t>(x) * 73856093ull) ^ (static_cast<std::uint64_t>(y) * 19349663ull) ^ (static_cast<std::uint64_t>(z) * 83492791ull);
			};
			std::unordered_multimap<std::uint64_t, std::uint32_t> grid;
			grid.reserve(all.size());
			for (std::uint32_t i = 0; i < all.size(); ++i) {
				const double* p = pos(i);
				const std::int64_t cx = static_cast<std::int64_t>(std::floor(p[0] / kWeldTolerance)), cy = static_cast<std::int64_t>(std::floor(p[1] / kWeldTolerance)),
								   cz = static_cast<std::int64_t>(std::floor(p[2] / kWeldTolerance));
				for (int dx = -1; dx <= 1; ++dx)
					for (int dy = -1; dy <= 1; ++dy)
						for (int dz = -1; dz <= 1; ++dz) {
							auto range = grid.equal_range(key(cx + dx, cy + dy, cz + dz));
							for (auto it = range.first; it != range.second; ++it) {
								const double* q = pos(it->second);
								const double d2 = (p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2]);
								if (d2 <= kWeldTolerance * kWeldTolerance)
									parent[find(i)] = find(it->second);
							}
						}
				grid.emplace(key(cx, cy, cz), i);
			}
			std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> groups;
			for (std::uint32_t i = 0; i < all.size(); ++i)
				groups[find(i)].push_back(i);
			std::int64_t crossShape = 0;
			for (auto& [root, members] : groups) {
				const bool anyDerived = std::any_of(members.begin(), members.end(), [&](std::uint32_t i) { return a_items[all[i].item]->derive; });
				if (!anyDerived && !a_weldRecorded)
					continue;
				std::vector<int> cluster(members.size(), -1);
				int clusters = 0;
				for (std::size_t s = 0; s < members.size(); ++s) {
					if (cluster[s] >= 0)
						continue;
					const auto& seed = own[members[s]];
					for (std::size_t k = s; k < members.size(); ++k) {
						if (cluster[k] >= 0)
							continue;
						const auto& o = own[members[k]];
						if (seed[0] * o[0] + seed[1] * o[1] + seed[2] * o[2] >= kCreaseCos)
							cluster[k] = clusters;
					}
					++clusters;
				}
				for (int c = 0; c < clusters; ++c) {
					double sum[3]{};
					std::set<std::uint32_t> shapes;
					for (std::size_t k = 0; k < members.size(); ++k)
						if (cluster[k] == c) {
							for (int j = 0; j < 3; ++j)
								sum[j] += own[members[k]][j];
							shapes.insert(all[members[k]].item);
						}
					if (shapes.size() > 1)
						++crossShape;
					float nn[3] = { static_cast<float>(sum[0]), static_cast<float>(sum[1]), static_cast<float>(sum[2]) };
					Normalize3(nn);
					for (std::size_t k = 0; k < members.size(); ++k)
						if (cluster[k] == c) {
							MeshItem& m = *a_items[all[members[k]].item];
							if (!m.derive && !a_weldRecorded)
								continue;
							for (int j = 0; j < 3; ++j)
								m.wn[all[members[k]].v * 3 + j] = nn[j];
						}
				}
			}
			if (crossShape)
				Count(o_s, "normalsWeldedAcrossShapes (positions)", crossShape);
		}

		/// Phong tessellation (Boubekeur & Alexa 2008) of one triangle mesh, level a_level (each triangle split into (level+1)^2), alpha 3/4.
		void PhongTessellate(int a_level, std::vector<double>& io_pos, std::vector<float>& io_nrm, Decoded& io_d, std::vector<std::uint32_t>& io_idx, double& io_maxDisplacement)
		{
			if (a_level <= 0)
				return;
			const int n = a_level + 1;  // segments per edge
			std::vector<double> pos;
			std::vector<float> nrm, uv, al;
			std::vector<std::uint32_t> idx;
			const double alphaShape = 0.75;
			for (std::size_t t = 0; t + 2 < io_idx.size(); t += 3) {
				const std::uint32_t v[3] = { io_idx[t], io_idx[t + 1], io_idx[t + 2] };
				const std::uint32_t base = static_cast<std::uint32_t>(pos.size() / 3);
				for (int i = 0; i <= n; ++i)
					for (int j = 0; j <= n - i; ++j) {
						const double w = static_cast<double>(i) / n, u = static_cast<double>(j) / n, ww = 1.0 - w - u;  // barycentrics for v1, v2, v0
						const double b[3] = { ww, w, u };
						double p[3]{}, q[3]{};
						float nn[3]{}, tc[2]{}, a = 0;
						for (int k = 0; k < 3; ++k)
							for (int c = 0; c < 3; ++c)
								p[c] += b[k] * io_pos[v[k] * 3 + c];
						// Project p onto each vertex's tangent plane, blend, then mix with the flat point.
						for (int k = 0; k < 3; ++k) {
							const double nx = io_nrm[v[k] * 3], ny = io_nrm[v[k] * 3 + 1], nz = io_nrm[v[k] * 3 + 2];
							const double d = (p[0] - io_pos[v[k] * 3]) * nx + (p[1] - io_pos[v[k] * 3 + 1]) * ny + (p[2] - io_pos[v[k] * 3 + 2]) * nz;
							q[0] += b[k] * (p[0] - d * nx);
							q[1] += b[k] * (p[1] - d * ny);
							q[2] += b[k] * (p[2] - d * nz);
							for (int c = 0; c < 3; ++c)
								nn[c] += static_cast<float>(b[k]) * io_nrm[v[k] * 3 + c];
							tc[0] += static_cast<float>(b[k]) * io_d.uv[v[k] * 2];
							tc[1] += static_cast<float>(b[k]) * io_d.uv[v[k] * 2 + 1];
							a += static_cast<float>(b[k]) * io_d.alpha[v[k]];
						}
						double disp2 = 0;
						for (int c = 0; c < 3; ++c) {
							pos.push_back((1.0 - alphaShape) * p[c] + alphaShape * q[c]);
							disp2 += alphaShape * alphaShape * (q[c] - p[c]) * (q[c] - p[c]);
						}
						io_maxDisplacement = std::max(io_maxDisplacement, std::sqrt(disp2));
						Normalize3(nn);
						nrm.insert(nrm.end(), nn, nn + 3);
						uv.push_back(tc[0]);
						uv.push_back(tc[1]);
						al.push_back(a);
					}
				auto at = [&](int i, int j) { return base + static_cast<std::uint32_t>(i * (n + 1) - i * (i - 1) / 2 + j); };
				for (int i = 0; i < n; ++i)
					for (int j = 0; j < n - i; ++j) {
						idx.insert(idx.end(), { at(i, j), at(i + 1, j), at(i, j + 1) });
						if (j < n - i - 1)
							idx.insert(idx.end(), { at(i + 1, j), at(i + 1, j + 1), at(i, j + 1) });
					}
			}
			io_pos = std::move(pos);
			io_nrm = std::move(nrm);
			io_d.uv = std::move(uv);
			io_d.alpha = std::move(al);
			io_idx = std::move(idx);
		}
	}

	Xform ReadXform(const json& a_j)
	{
		Xform x;
		if (!a_j.is_object())
			return x;
		if (a_j.contains("rotate"))
			for (int i = 0; i < 9; ++i)
				x.r[i] = a_j["rotate"][i].get<double>();
		if (a_j.contains("translate"))
			for (int i = 0; i < 3; ++i)
				x.t[i] = a_j["translate"][i].get<double>();
		x.s = a_j.value("scale", 1.0);
		return x;
	}

	bool LoadJson(const fs::path& a_path, json& o_value)
	{
		std::ifstream in(a_path);
		if (!in)
			return false;
		try {
			o_value = json::parse(in);
		} catch (...) {
			return false;
		}
		return true;
	}

	void ForEachLine(const fs::path& a_path, const std::function<void(json&)>& a_fn)
	{
		std::ifstream in(a_path);
		std::string line;
		while (std::getline(in, line)) {
			if (line.empty())
				continue;
			json j;
			try {
				j = json::parse(line);
			} catch (...) {
				continue;
			}
			a_fn(j);
		}
	}

	bool ReadBlob(const fs::path& a_base, const json& a_ref, std::vector<std::uint8_t>& o_bytes)
	{
		if (!a_ref.is_object() || !a_ref.contains("file"))
			return false;
		const fs::path file = (a_base / a_ref["file"].get<std::string>()).lexically_normal();
		const auto offset = a_ref.value("offset", std::uint64_t(0));
		const auto bytes = a_ref.value("bytes", std::uint64_t(0));
		auto* f = t_blobs.Get(file);
		if (!f)
			return false;
		o_bytes.resize(static_cast<std::size_t>(bytes));
		f->clear();
		f->seekg(static_cast<std::streamoff>(offset));
		f->read(reinterpret_cast<char*>(o_bytes.data()), static_cast<std::streamsize>(bytes));
		return static_cast<std::uint64_t>(f->gcount()) == bytes;
	}

	bool LoadScene(const fs::path& a_folder, Scene& o_s, int a_tessLevel, std::string& o_error)
	{
		o_s = Scene{};
		o_s.folder = a_folder;
		o_s.name = a_folder.filename().string();
		o_s.fidelityPair = fs::exists(a_folder / "pair.json");
		json manifest, camera, meta;
		if (!LoadJson(a_folder / "manifest.json", manifest) || !LoadJson(a_folder / "camera.json", camera) || !LoadJson(a_folder / "meta.json", meta)) {
			o_error = "manifest / camera / meta missing";
			return false;
		}
		o_s.minorVersion = manifest.value("minorVersion", 0);
		for (int i = 0; i < 3; ++i)
			o_s.posAdjust[i] = camera["posAdjust"][i].get<double>();
		auto mat = [&](const char* a_name, float* o_m) {
			for (int i = 0; i < 16; ++i)
				o_m[i] = camera[a_name][i].get<float>();
		};
		mat("viewProj", o_s.viewProj);
		mat("viewProjInverse", o_s.viewProjInverse);
		// (54d, minor 3) Row D6: the vertex shaders' own ViewProj (VS b12) rasterised the depth; when recorded it replaces camera.json's (CS's
		// cached PS PerFrame) for the receiver rays and the depth decoding, and the empirical z-offset calibration (spec-s03 §3) is not run.
		bool vsViewProj = false;
		if (o_s.minorVersion >= 3) {
			json vs;
			// Only an upload matched to the main view replaces the calibration; the frame-start fallback is no better than camera.json.
			if (LoadJson(a_folder / "camera_vs.json", vs) && vs.value("selection", std::string()) == "main-view-matched" && vs.contains("vsPerFrame") &&
				vs["vsPerFrame"].contains("viewProj") && vs["vsPerFrame"]["viewProj"].size() == 16) {
				for (int i = 0; i < 16; ++i)
					o_s.viewProj[i] = vs["vsPerFrame"]["viewProj"][i].get<float>();
				vsViewProj = true;
				o_s.depthFromVs = true;
				o_s.minor3["D6 VS ViewProj"] = std::string("used (chosen: ") + (vs.contains("chosen") ? vs["chosen"].value("why", std::string("?")) : std::string("?")) + ")";
			} else
				o_s.minor3["D6 VS ViewProj"] = std::string("not used (camera_vs.json selection: ") + (vs.is_object() ? vs.value("selection", std::string("missing")) : std::string("file missing")) + "): z-offset calibration used";
		} else
			o_s.minor3["D6 VS ViewProj"] = "not present (minor 2): z-offset calibration used";
		{
			// The receiver rays use camera.json's viewProjInverse (the engine's); a double inverse of viewProj is only compared with it (float JSON
			// matrices make the recomputed inverse less consistent with the depth buffer: tried, fewer receivers matched).
			double a[4][8];
			for (int i = 0; i < 4; ++i)
				for (int j = 0; j < 8; ++j)
					a[i][j] = j < 4 ? o_s.viewProj[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
			bool ok = true;
			for (int c = 0; c < 4 && ok; ++c) {
				int piv = c;
				for (int r = c + 1; r < 4; ++r)
					if (std::fabs(a[r][c]) > std::fabs(a[piv][c]))
						piv = r;
				if (std::fabs(a[piv][c]) < 1e-30) {
					ok = false;
					break;
				}
				for (int j = 0; j < 8; ++j)
					std::swap(a[c][j], a[piv][j]);
				const double d = a[c][c];
				for (int j = 0; j < 8; ++j)
					a[c][j] /= d;
				for (int r = 0; r < 4; ++r)
					if (r != c) {
						const double m = a[r][c];
						for (int j = 0; j < 8; ++j)
							a[r][j] -= m * a[c][j];
					}
			}
			if (ok) {
				double maxDiff = 0;
				for (int i = 0; i < 4; ++i)
					for (int j = 0; j < 4; ++j) {
						maxDiff = std::max(maxDiff, std::fabs(a[i][j + 4] - o_s.viewProjInverse[i * 4 + j]) / std::max(1e-6, std::fabs(a[i][j + 4])));
					}
				o_s.stats["viewProjInverseRecordedVsComputedMaxRelDiff"] = maxDiff;
				if (vsViewProj)
					for (int i = 0; i < 4; ++i)
						for (int j = 0; j < 4; ++j)
							o_s.viewProjInverse[i * 4 + j] = static_cast<float>(a[i][j + 4]);  // (minor 3) the inverse of the VS ViewProj
			}
		}
		mat("viewInverse", o_s.viewInverse);
		mat("view", o_s.view);
		if (camera.contains("jitter"))
			for (int i = 0; i < 2; ++i)
				o_s.jitter[i] = camera["jitter"][i].get<float>();
		o_s.width = static_cast<std::uint32_t>(meta["renderResolution"][0].get<double>());
		o_s.height = static_cast<std::uint32_t>(meta["renderResolution"][1].get<double>());
		o_s.interior = meta.contains("cell") && meta["cell"].value("interior", false);
		if (meta.contains("sunLight")) {
			for (int i = 0; i < 3; ++i) {
				o_s.toSun[i] = -meta["sunLight"]["direction"][i].get<double>();  // the engine's light travels along "direction"
				o_s.sunDiffuse[i] = meta["sunLight"]["diffuse"][i].get<float>();
			}
		}
		const double l = std::sqrt(o_s.toSun[0] * o_s.toSun[0] + o_s.toSun[1] * o_s.toSun[1] + o_s.toSun[2] * o_s.toSun[2]);
		if (l > 0)
			for (double& c : o_s.toSun)
				c /= l;
		o_s.sunHalfAngleDeg = 0.2666f;
		o_s.stats["sunHalfAngleDegSource"] = "the physical sun's angular radius 0.2666 deg (moon: the same physical value); independent of the RT SunSize setting";
		if (meta.contains("settings") && meta["settings"].contains("Ray Tracing") && meta["settings"]["Ray Tracing"].contains("PointLightsSize"))
			o_s.pointLightsSize = meta["settings"]["Ray Tracing"]["PointLightsSize"].get<float>();
		else
			o_s.warnings.push_back("settings \"Ray Tracing\".PointLightsSize missing: declared emitter size 0 for the lights that use it");
		o_s.firstPerson = meta.value("firstPerson", false);
		// (accept addendum 4a) State.cpp: MipBias = log2(render width / output width), - 1 for DLSS; 0 for none / TAA (Upscaling::UpscaleMethod none, TAA, FSR, DLSS).
		if (meta.contains("upscaler") && meta["upscaler"].contains("method") && meta.contains("renderResolution") && meta.contains("outputResolution")) {
			const int method = meta["upscaler"]["method"].get<int>();
			const float in = meta["renderResolution"][0].get<float>(), outW = meta["outputResolution"][0].get<float>();
			o_s.mipBiasKnown = in > 0 && outW > 0;
			if (o_s.mipBiasKnown && method >= 2)
				o_s.mipBias = std::log2(in / outW) - (method == 3 ? 1.0f : 0.0f);
		}
		// (accept amendment 4, 4.4) RunGrass.hlsl: gloss = saturate(Glossiness * 0.01), stored as a 10-bit UNORM.
		if (meta.contains("settings") && meta["settings"].contains("Grass Lighting") && meta["settings"]["Grass Lighting"].contains("Glossiness"))
			o_s.grassGlossCode = static_cast<int>(std::lround(std::clamp(meta["settings"]["Grass Lighting"]["Glossiness"].get<double>() * 0.01, 0.0, 1.0) * 1023.0));

		// ---- textures ----
		ForEachLine(a_folder / "textures" / "textures.jsonl", [&](json& t) {
			if (t.contains("error") || !t.contains("data") || !t["data"].contains("file")) {
				Count(o_s, "texturesUnavailable");
				return;
			}
			const json& d = t["data"];
			Texture x;
			x.id = t.value("id", std::string());
			x.file = (a_folder / d["file"].get<std::string>()).lexically_normal();
			x.offset = d.value("offset", std::uint64_t(0));
			x.bytes = d.value("bytes", std::uint64_t(0));
			x.format = d.value("format", 0);
			x.width = d.value("width", 0);
			x.height = d.value("height", 0);
			x.mips = d.value("mips", 1);
			x.arraySize = d.value("arraySize", 1);
			if (d.contains("subresources") && !d["subresources"].empty()) {
				x.rowBytes0 = d["subresources"][0].value("rowBytes", 0u);
				x.rows0 = d["subresources"][0].value("rows", 0u);
				for (const auto& m : d["subresources"]) {
					if (m.value("slice", 0) != 0 || m.value("mip", -1) != static_cast<int>(x.mipData.size()) || !m.value("layoutKnown", true))
						break;
					x.mipData.push_back({ m.value("offset", std::uint64_t(0)), m.value("rowBytes", 0u), m.value("rows", 0u) });
				}
			}
			o_s.textureIndex[x.id] = static_cast<int>(o_s.textures.size());
			o_s.textures.push_back(std::move(x));
		});

		// ---- static meshes index ----
		std::unordered_map<std::string, json> meshes;
		ForEachLine(a_folder / "geometry" / "meshes.jsonl", [&](json& m) { meshes[m.value("hash", std::string())] = m; });
		auto loadMesh = [&](const json& a_rec, Decoded& o_d, std::vector<std::uint32_t>& o_idx, std::string& o_why) -> bool {
			if (!a_rec.contains("mesh") || !a_rec["mesh"].is_object() || !a_rec["mesh"].contains("mesh")) {
				o_why = "no mesh";
				if (a_rec.contains("mesh") && a_rec["mesh"].is_object() && a_rec["mesh"].contains("error"))
					o_why = "no mesh (" + a_rec["mesh"]["error"].get<std::string>() + (a_rec.contains("inputs") && a_rec["inputs"].value("skinned", false) ? ", skinned world shape" : "") + ")";
				return false;
			}
			auto it = meshes.find(a_rec["mesh"]["mesh"].get<std::string>());
			if (it == meshes.end() || !it->second.contains("indices")) {
				o_why = "mesh record missing";
				return false;
			}
			const json& m = it->second;
			std::vector<std::uint8_t> vb, ib;
			if (!ReadBlob(a_folder, m["vertices"], vb) || !ReadBlob(a_folder, m["indices"], ib)) {
				o_why = "mesh blob unreadable";
				return false;
			}
			if (!Decode(vb, ParseHex(m.value("vertexDesc", std::string("0"))), m.value("vertexCount", 0u), o_d, o_why))
				return false;
			o_idx.resize(ib.size() / 2);
			for (std::size_t i = 0; i < o_idx.size(); ++i) {
				std::uint16_t v;
				std::memcpy(&v, ib.data() + i * 2, 2);
				o_idx[i] = v;
			}
			return true;
		};
		// ---- wind (accept amendment 4, 4.1) ----
		std::unordered_map<std::string, WindValues> wind;
		{
			char rest[8]{};
			std::size_t envLen = 0;
			o_s.wind.enabled = !(getenv_s(&envLen, rest, "SCREF_REST_FOLIAGE") == 0 && rest[0] == '1');
			json w;
			const std::uint64_t frame = meta.value("frame", std::uint64_t(0));
			if (LoadJson(a_folder / "wind.json", w) && w.contains("instances") && w["instances"].is_array())
				for (const auto& e : w["instances"]) {
					const json* c = e.contains("current") && e["current"].is_object() ? &e["current"] : nullptr;
					if (!c || !c->contains("treeParams") || !(*c)["treeParams"].is_array() || (*c)["treeParams"].size() != 4 || !c->contains("windTimerX")) {
						++o_s.wind.withoutValues;
						continue;
					}
					if (e.value("poseFrame", std::uint64_t(0)) != frame) {
						++o_s.wind.staleFrame;
						continue;
					}
					++o_s.wind.instances;
					wind[e.value("geometry", std::string())] = { (*c)["treeParams"][1].get<float>(), (*c)["treeParams"][2].get<float>(), (*c)["treeParams"][3].get<float>(),
						(*c)["windTimerX"].get<float>() };
				}
		}
		std::set<std::uint32_t> actorRefs;  // every actor with character shapes (carried-light detection from raw data)
		std::vector<MeshItem> pending;  // character meshes: welded per actor, hand-split and tessellated after every character is read
		auto rigid = [&](const json& rec, const Xform& world, Shape shape, std::uint64_t flags, int) {
			Decoded d;
			std::vector<std::uint32_t> idx;
			std::string why;
			if (!loadMesh(rec, d, idx, why)) {
				Count(o_s, "excluded: " + why);
				return;
			}
			const VertexDesc vd(ParseHex(meshes[rec["mesh"]["mesh"].get<std::string>()].value("vertexDesc", std::string("0"))));
			if (!vd.HasVertex()) {
				Count(o_s, "excluded: mesh without positions");
				return;
			}
			shape.alpha = ReadAlpha(o_s, rec, flags, vd.HasColor());
			const std::size_t n = d.pos.size() / 3;
			if (!shape.character && (flags & kSfTreeAnim)) {
				const auto it = wind.find(shape.geometry);
				if (it == wind.end())
					++o_s.wind.treeAnimWithoutRecord;
				else if (o_s.wind.enabled && vd.HasNormal() && vd.HasColor()) {
					++o_s.wind.shapesPosed;
					PoseWind(o_s, d, it->second);
				}
			}
			std::vector<double> wp(n * 3);
			std::vector<float> wn(n * 3);
			for (std::size_t v = 0; v < n; ++v) {
				world.Apply(&d.pos[v * 3], &wp[v * 3]);
				double nd[3] = { d.nrm[v * 3], d.nrm[v * 3 + 1], d.nrm[v * 3 + 2] }, nw[3];
				world.ApplyDir(nd, nw);
				for (int i = 0; i < 3; ++i)
					wn[v * 3 + i] = static_cast<float>(nw[i]);
				Normalize3(&wn[v * 3]);
			}
			if (shape.alpha.missing)
				Count(o_s, "alphaTextureMissing");
			MeshItem m;
			m.derive = !vd.HasNormal();
			if (shape.character) {
				// Held item (rigid, under the hand's attach node): SHIELD / ... L Hand = left, WEAPON / ... R Hand = right.
				if (rec.contains("parents"))
					for (const auto& p : rec["parents"]) {
						const std::string pn = p.is_string() ? p.get<std::string>() : std::string();
						if (!m.heldSide && (pn == "SHIELD" || pn.find("L Hand") != std::string::npos))
							m.heldSide = 1;
						else if (!m.heldSide && (pn == "WEAPON" || pn.find("R Hand") != std::string::npos))
							m.heldSide = 2;
					}
				m.shape = std::move(shape);
				m.wp = std::move(wp);
				m.wn = std::move(wn);
				m.d = std::move(d);
				m.idx = std::move(idx);
				pending.push_back(std::move(m));
				return;
			}
			m.shape = std::move(shape);
			m.wp = std::move(wp);
			m.wn = std::move(wn);
			m.d = std::move(d);
			m.idx = std::move(idx);
			std::vector<MeshItem*> one{ &m };
			WeldNormals(o_s, one, false);
			AppendShape(o_s, std::move(m.shape), m.wp, m.wn, m.d, m.idx);
		};

		// (54d, minor 3) Row D1: the skinned world shapes that have a record of their own (their D1 gap label goes).
		std::set<std::string> d1Geometries;
		if (o_s.minorVersion >= 3)
			ForEachLine(a_folder / "geometry" / "skinned_shapes.jsonl", [&](json& rec) { d1Geometries.insert(rec.value("geometry", std::string())); });
		// ---- world shapes ----
		ForEachLine(a_folder / "geometry" / "shapes.jsonl", [&](json& rec) {
			Count(o_s, "worldShapes");
			const std::uint64_t flags = ParseHex(rec.contains("inputs") ? rec["inputs"].value("shaderFlags", std::string("0")) : std::string("0"));
			const std::string why = Exclusion(rec, flags);
			if (!why.empty()) {
				Count(o_s, "excluded: " + why);
				// (accept_capture A2) the bound of a drawn but excluded shape, for the completeness labels only
				const json& in = rec.contains("inputs") ? rec["inputs"] : json::object();
				if (why != "hidden" && why.rfind("refraction", 0) != 0 && in.contains("worldBound") && in["worldBound"].is_array() && in["worldBound"].size() == 4) {
					Scene::ExcludedBound b;
					for (int i = 0; i < 3; ++i)
						b.centre[i] = static_cast<float>(in["worldBound"][i].get<double>() - o_s.posAdjust[i]);
					b.radius = in["worldBound"][3].get<float>();
					b.kind = why == "decal" ? 1 : why.rfind("not a Lighting shader", 0) == 0 ? 2 : 3;
					o_s.excludedBounds.push_back(b);
				}
				// (accept amendment 4, 4.3) An opaque decal writes depth: its triangles, for the completeness ray test. The hint rule: 2 + (property
				// alpha < 1 || blending); hint 3 (blended) tests only.
				if (why == "decal") {
					if (in.value("alphaBlend", false) || in.value("propertyAlpha", in.value("materialAlpha", 1.0f)) < 1.0f) {
						++o_s.decalsBlended;
						return;
					}
					Decoded d;
					std::vector<std::uint32_t> idx;
					std::string meshWhy;
					if (in.value("skinned", false) || !loadMesh(rec, d, idx, meshWhy)) {
						++o_s.decalsWithoutMesh;
						return;
					}
					Scene::DecalShape ds;
					ds.name = rec.value("shape", std::string());
					ds.owner = static_cast<std::uint32_t>(ParseHex(rec.value("refFormID", std::string("0"))));
					ds.twoSided = (flags & kSfTwoSided) != 0;
					const Xform world = ReadXform(rec["world"]);
					const std::size_t n = d.pos.size() / 3;
					ds.positions.resize(n * 3);
					for (std::size_t v = 0; v < n; ++v) {
						double p[3];
						world.Apply(&d.pos[v * 3], p);
						for (int i = 0; i < 3; ++i)
							ds.positions[v * 3 + i] = static_cast<float>(p[i] - o_s.posAdjust[i]);
					}
					for (std::size_t t = 0; t + 2 < idx.size(); t += 3)
						if (idx[t] < n && idx[t + 1] < n && idx[t + 2] < n)
							ds.indices.insert(ds.indices.end(), { idx[t], idx[t + 1], idx[t + 2] });
					o_s.decals.push_back(std::move(ds));
				}
				return;
			}
			if (rec.contains("mesh") && rec["mesh"].is_object() && rec["mesh"].contains("error") && rec.contains("inputs") && rec["inputs"].value("skinned", false) &&
				rec["inputs"].contains("worldBound") && !d1Geometries.count(rec.value("geometry", std::string()))) {
				Scene::MissingShape m;
				for (int i = 0; i < 3; ++i)
					m.centre[i] = static_cast<float>(rec["inputs"]["worldBound"][i].get<double>() - o_s.posAdjust[i]);
				m.radius = rec["inputs"]["worldBound"][3].get<float>();
				m.name = rec.value("shape", std::string());
				m.model = rec.value("model", std::string());
				o_s.missingShapes.push_back(m);
			}
			Shape s;
			s.cls = StaticClass(rec, flags);
			s.twoSided = (flags & kSfTwoSided) != 0;
			s.name = rec.value("shape", std::string());
			s.model = rec.value("model", std::string());
			s.source = "static";
			s.geometry = rec.value("geometry", std::string());
			s.inRtScene = rec.value("inRtScene", true);
			s.owner = static_cast<std::uint32_t>(ParseHex(rec.value("refFormID", std::string("0"))));
			s.shaderFlags = flags;
			if (!(flags & kSfCastShadows))
				Count(o_s, "includedWithoutCastShadowsFlag");
			rigid(rec, ReadXform(rec["world"]), std::move(s), flags, 0);
		});

		// ---- characters ----
		std::unordered_map<std::string, json> rest;
		ForEachLine(a_folder / "characters" / "rest_vertices.jsonl", [&](json& r) { rest[r.value("hash", std::string())] = r; });
		// kind 0: characters/shapes.jsonl; (54d, minor 3) 1: geometry/skinned_shapes.jsonl (skinned world shapes, D1); 2: characters/first_person.jsonl (D3).
		auto characterRecord = [&](json& rec, int a_kind) {
			Count(o_s, a_kind == 0 ? "characterShapes" : a_kind == 1 ? "skinnedWorldShapes (minor 3, D1)" : "firstPersonShapes (minor 3, D3)");
			const std::uint64_t flags = ParseHex(rec.contains("inputs") ? rec["inputs"].value("shaderFlags", std::string("0")) : std::string("0"));
			std::string why = Exclusion(rec, flags);
			if (why.empty() && rec.contains("drawable") && !rec.value("drawable", true))
				why = "character shape not drawable";
			if (!why.empty()) {
				Count(o_s, "excluded (character): " + why);
				return;
			}
			if (a_kind == 1 && !rec.value("accepted", true)) {
				Count(o_s, "excluded (skinned world shape, minor 3): accepted false (hidden subtree or rejected: " + rec.value("skipReason", std::string("?")) + ")");
				return;
			}
			if (a_kind != 1)
				actorRefs.insert(static_cast<std::uint32_t>(ParseHex(rec.value("refFormID", std::string("0")))));
			Shape s;
			s.cls = a_kind == 1 ? StaticClass(rec, flags) : CharacterClass(rec);
			s.character = a_kind != 1;
			s.firstPerson = a_kind == 2;
			s.twoSided = (flags & kSfTwoSided) != 0;
			s.name = rec.value("shape", std::string());
			s.model = rec.value("model", std::string());
			s.source = a_kind == 1 ? "static" : "character";
			s.owner = static_cast<std::uint32_t>(ParseHex(rec.value("refFormID", std::string("0"))));
			s.shaderFlags = flags;
			if (!rec.contains("skin") || !rec["skin"].contains("partition")) {
				if (rec.contains("mesh")) {
					rigid(rec, ReadXform(rec["world"]), std::move(s), flags, a_tessLevel);
					Count(o_s, "characterRigid");
				} else
					Count(o_s, "excluded (character): no mesh and no skin partition");
				return;
			}
			json& part = rec["skin"]["partition"];
			auto rit = rest.find(part.value("restVertexHash", std::string()));
			if (rit == rest.end()) {
				Count(o_s, "excluded (character): rest vertices missing");
				return;
			}
			std::vector<std::uint8_t> rb;
			Decoded d;
			std::string err;
			const std::uint64_t desc = ParseHex(rit->second.value("vertexDesc", std::string("0")));
			const std::uint32_t count = rit->second.value("vertexCount", 0u);
			if (!ReadBlob(a_folder, rit->second["data"], rb) || !Decode(rb, desc, count, d, err)) {
				Count(o_s, "excluded (character): rest vertices unreadable");
				return;
			}
			const VertexDesc vd(desc);
			if (!vd.HasVertex()) {
				// Dynamic shapes (faces): positions come from the shape's dynamic position copy (float4 per vertex).
				std::vector<std::uint8_t> dp;
				if (!rec.contains("dynamicPositions") || !ReadBlob(a_folder, rec["dynamicPositions"]["data"], dp) || dp.size() < static_cast<std::size_t>(count) * 16) {
					Count(o_s, "excluded (character): no positions (rest without positions, no dynamic copy)");
					return;
				}
				for (std::uint32_t v = 0; v < count; ++v) {
					float f[4];
					std::memcpy(f, dp.data() + static_cast<std::size_t>(v) * 16, 16);
					for (int i = 0; i < 3; ++i)
						d.pos[v * 3 + i] = f[i];
				}
				Count(o_s, "characterDynamicPositions");
			}
			if (!vd.HasSkin()) {
				Count(o_s, "excluded (character): no skin weights");
				return;
			}
			// Bone transforms: world(bone) o skinToBone (NiSkinData), mesh space -> world.
			std::vector<Xform> boneXf;
			for (auto& b : rec["bones"])
				boneXf.push_back(ReadXform(b["world"]).Compose(ReadXform(b["skinToBone"])));
			std::vector<double> wp(static_cast<std::size_t>(count) * 3, 0.0);
			std::vector<float> wn(static_cast<std::size_t>(count) * 3, 0.0f);
			std::vector<std::uint8_t> done(count, 0);
			std::vector<std::uint32_t> idx;
			std::uint64_t badBones = 0;
			std::uint64_t noWeight = 0;
			std::vector<std::uint8_t> weightless(count, 0), handSide(count, 0), heaviestSide(count, 0);
			// Hand chain of each bone (raw bone names): the holding hand's skin must not block its own light (spec §3.4).
			std::vector<std::uint8_t> boneSide;
			for (auto& b : rec["bones"]) {
				const std::string n = b.value("node", std::string());
				const bool l = n.find("L Hand") != std::string::npos || n.find("L Finger") != std::string::npos;
				const bool r = n.find("R Hand") != std::string::npos || n.find("R Finger") != std::string::npos;
				boneSide.push_back(l ? 1 : r ? 2 : 0);
			}
			// (accept addendum 4b) The stored vertex bone indices are skin-wide: the engine binds the whole skin's palette for every partition (engine notes,
			// BoneMatrixSetter). The partition's own bone list is not a remap. SCREF_BONE_REMAP=1: the answer before (remapped through that list).
			char remapEnv[8]{};
			std::size_t remapLen = 0;
			const bool boneRemap = getenv_s(&remapLen, remapEnv, "SCREF_BONE_REMAP") == 0 && remapEnv[0] == '1';
			std::uint64_t remapDiffers = 0;
			for (auto& p : part["partitions"]) {
				if (p.value("triangles", 0u) == 0)
					continue;  // an empty partition (no triangles, no blobs)
				std::vector<std::uint8_t> bb, ib;
				if (!ReadBlob(a_folder, p["bones"], bb) || !ReadBlob(a_folder, p["indices"], ib)) {
					Count(o_s, std::format("characterPartitionUnreadable (bones {}, indices {})", p["bones"].is_object() ? p["bones"].dump() : std::string("none"), p["indices"].is_object() ? "blob" : std::string("none")));
					continue;
				}
				std::vector<std::uint16_t> map(bb.size() / 2);
				std::memcpy(map.data(), bb.data(), map.size() * 2);
				std::vector<std::uint32_t> pidx(ib.size() / 2);
				for (std::size_t i = 0; i < pidx.size(); ++i) {
					std::uint16_t v;
					std::memcpy(&v, ib.data() + i * 2, 2);
					pidx[i] = v;
				}
				for (const std::uint32_t v : pidx) {
					if (v >= count || done[v])
						continue;
					done[v] = 1;
					double acc[3]{}, nacc[3]{};
					double wsum = 0, wmax = 0, wHand[3]{};
					for (int k = 0; k < 4; ++k) {
						const float w = d.weights[v * 4 + k];
						if (w <= 0)
							continue;
						const std::uint32_t local = d.bones[v * 4 + k];
						const std::uint32_t bone = boneRemap && local < map.size() ? map[local] : local;
						remapDiffers += local < map.size() && map[local] != local ? 1 : 0;
						if (bone >= boneXf.size()) {
							++badBones;
							continue;
						}
						double q[3], n[3];
						boneXf[bone].Apply(&d.pos[v * 3], q);
						const double nd[3] = { d.nrm[v * 3], d.nrm[v * 3 + 1], d.nrm[v * 3 + 2] };
						boneXf[bone].ApplyDir(nd, n);
						for (int i = 0; i < 3; ++i) {
							acc[i] += w * q[i];
							nacc[i] += w * n[i];
						}
						wsum += w;
						const std::uint8_t side = bone < boneSide.size() ? boneSide[bone] : 0;
						wHand[side] += w;
						if (w > wmax) {
							wmax = w;
							heaviestSide[v] = side;  // the earlier rule (logged for comparison only)
						}
					}
					// The vertex belongs to a hand when its total skin weight on that hand's bones is > 0.5 (round-3 review N1).
					if (wsum > 0)
						handSide[v] = wHand[1] / wsum > 0.5 ? 1 : wHand[2] / wsum > 0.5 ? 2 : 0;
					if (wsum > 0)
						for (int i = 0; i < 3; ++i) {
							wp[v * 3 + i] = acc[i] / wsum;
							wn[v * 3 + i] = static_cast<float>(nacc[i]);
						}
					else {
						++noWeight;
						weightless[v] = 1;
					}
					Normalize3(&wn[v * 3]);
				}
				idx.insert(idx.end(), pidx.begin(), pidx.end());
			}
			if (remapDiffers)
				Count(o_s, "characterShapesWhosePartitionBoneListIsNotTheIdentity");
			if (badBones)
				Count(o_s, "characterBoneIndexOutOfRange", static_cast<std::int64_t>(badBones));
			if (noWeight) {
				// A vertex whose weights are all zero (or whose bones are all out of range) has no position the snapshot can reproduce (the GPU
				// would put it at the skinning origin, relative to the unrecorded BonesPivot: D6). Its triangles are dropped and counted.
				Count(o_s, "characterVerticesWithoutUsableWeight (" + s.name + ")", static_cast<std::int64_t>(noWeight));
				std::vector<std::uint32_t> kept;
				kept.reserve(idx.size());
				for (std::size_t t = 0; t + 2 < idx.size(); t += 3)
					if (idx[t] < count && idx[t + 1] < count && idx[t + 2] < count && !weightless[idx[t]] && !weightless[idx[t + 1]] && !weightless[idx[t + 2]])
						kept.insert(kept.end(), { idx[t], idx[t + 1], idx[t + 2] });
				Count(o_s, "characterTrianglesDroppedWeightlessVertex", static_cast<std::int64_t>((idx.size() - kept.size()) / 3));
				idx = std::move(kept);
			}
			s.alpha = ReadAlpha(o_s, rec, flags, vd.HasColor());
			if (s.alpha.missing)
				Count(o_s, "alphaTextureMissing");
			s.skinned = true;
			Count(o_s, "characterSkinned");
			MeshItem m;
			m.derive = !vd.HasNormal();
			m.shape = std::move(s);
			m.wp = std::move(wp);
			m.wn = std::move(wn);
			m.d = std::move(d);
			m.idx = std::move(idx);
			m.handSide = std::move(handSide);
			m.heaviestSide = std::move(heaviestSide);
			pending.push_back(std::move(m));
		};
		ForEachLine(a_folder / "characters" / "shapes.jsonl", [&](json& rec) { characterRecord(rec, 0); });
		if (o_s.minorVersion >= 3) {
			const std::int64_t before = o_s.stats.value("shapesInScene", std::int64_t(0));
			ForEachLine(a_folder / "geometry" / "skinned_shapes.jsonl", [&](json& rec) { characterRecord(rec, 1); });
			ForEachLine(a_folder / "characters" / "first_person.jsonl", [&](json& rec) { characterRecord(rec, 2); });
			(void)before;
			o_s.minor3["D1 skinned world shapes"] = d1Geometries.empty() ? "not present (no geometry/skinned_shapes.jsonl records)" : std::format("used ({} shapes)", d1Geometries.size());
			o_s.d3Present = o_s.stats.value("firstPersonShapes (minor 3, D3)", std::int64_t(0)) > 0;
			o_s.minor3["D3 first-person shapes"] = o_s.d3Present ? "used" : "not present (no characters/first_person.jsonl records)";
		} else {
			o_s.minor3["D1 skinned world shapes"] = "not present (minor 2)";
			o_s.minor3["D3 first-person shapes"] = "not present (minor 2)";
		}

		// ---- characters, second step: normals welded per actor (seams across shapes), the holding hand split off, Phong tessellation ----
		{
			std::map<std::uint32_t, std::vector<MeshItem*>> byActor;
			for (auto& m : pending)
				byActor[m.shape.owner].push_back(&m);
			for (auto& [owner, items] : byActor)
				WeldNormals(o_s, items, true);
			auto finish = [&](MeshItem& a_m, Shape a_shape, std::vector<std::uint32_t> a_idx) {
				std::vector<double> wp = a_m.wp;
				std::vector<float> wn = a_m.wn;
				Decoded d = a_m.d;
				double edge = 0;
				for (std::size_t t = 0; t + 2 < a_idx.size(); t += 3)
					for (int e = 0; e < 3; ++e) {
						const std::uint32_t p = a_idx[t + e], q = a_idx[t + (e + 1) % 3];
						double l2 = 0;
						for (int c = 0; c < 3; ++c)
							l2 += (wp[p * 3 + c] - wp[q * 3 + c]) * (wp[p * 3 + c] - wp[q * 3 + c]);
						edge = std::max(edge, std::sqrt(l2));
					}
				a_shape.maxEdge = edge;
				if (a_tessLevel > 0)
					PhongTessellate(a_tessLevel, wp, wn, d, a_idx, a_shape.phongDisplacement);
				if (a_tessLevel > 0)
					o_s.phongDisplacements.push_back({ a_shape.name + (a_shape.model.empty() ? std::string() : " (" + a_shape.model + ")"), a_shape.phongDisplacement, a_shape.maxEdge });
				AppendShape(o_s, std::move(a_shape), wp, wn, d, a_idx);
			};
			for (auto& m : pending) {
				if (m.handSide.empty()) {
					Shape s = m.shape;
					s.derivedNormals = m.derive;
					s.hand = m.heldSide;
					if (m.heldSide)
						Count(o_s, "characterHeldItems (rigid shapes under a hand)");
					finish(m, std::move(s), m.idx);
					continue;
				}
				// Skinned: triangles whose vertices are mostly (2 of 3) dominated by one hand's bones form that hand's part (its own shape).
				std::vector<std::uint32_t> part[3];
				for (std::size_t t = 0; t + 2 < m.idx.size(); t += 3) {
					int votes[3]{};
					for (int k = 0; k < 3; ++k)
						votes[m.idx[t + k] < m.handSide.size() ? m.handSide[m.idx[t + k]] : 0]++;
					const int side = votes[1] >= 2 ? 1 : votes[2] >= 2 ? 2 : 0;
					if (!m.heaviestSide.empty()) {
						int old[3]{};
						for (int k = 0; k < 3; ++k)
							old[m.idx[t + k] < m.heaviestSide.size() ? m.heaviestSide[m.idx[t + k]] : 0]++;
						const int oldSide = old[1] >= 2 ? 1 : old[2] >= 2 ? 2 : 0;
						if (oldSide != side)
							++o_s.handTrianglesMoved[{ m.shape.owner, static_cast<std::uint8_t>(side ? side : oldSide) }];
					}
					part[side].insert(part[side].end(), { m.idx[t], m.idx[t + 1], m.idx[t + 2] });
				}
				for (int side = 0; side < 3; ++side) {
					if (part[side].empty())
						continue;
					Shape s = m.shape;
					s.derivedNormals = m.derive;
					s.hand = static_cast<std::uint8_t>(side);
					if (side) {
						s.name += side == 1 ? " [left hand]" : " [right hand]";
						Count(o_s, "characterHandParts (skinned triangles dominated by a hand's bones)");
					}
					finish(m, std::move(s), std::move(part[side]));
				}
			}
			pending.clear();
		}

		// ---- terrain (land heights; the engine draws the 16 x 16 quad grid of each quadrant) ----
		char diag[4]{};
		const int landDiagonal = GetEnvironmentVariableA("SCREF_LAND_DIAG", diag, sizeof(diag)) ? diag[0] - '0' : 0;
		char tr[4]{};
		const bool landTranspose = GetEnvironmentVariableA("SCREF_LAND_T", tr, sizeof(tr)) && tr[0] == '1';
		ForEachLine(a_folder / "geometry" / "terrain.jsonl", [&](json& cell) {
			if (cell.contains("grid") && cell["grid"].is_array() && cell["grid"].size() == 2)
				o_s.loadedCells.insert({ cell["grid"][0].get<int>(), cell["grid"][1].get<int>() });
			std::vector<std::uint8_t> land;
			if (!cell.contains("landArrays") || !ReadBlob(a_folder, cell["landArrays"]["data"], land) || land.size() < 0x4840) {
				Count(o_s, "terrainCellsWithoutHeights");
				return;
			}
			const double ox = cell["origin"][0].get<double>(), oy = cell["origin"][1].get<double>();
			// The land arrays' heights are relative to the cell's height centre: every cell's heights span exactly +-(extent / 2) and heightExtents (world)
			// = heights + (min + max) / 2 (checked on the library; spec-s03 section 2.3). World z = height + that centre.
			const double zc = cell.contains("heightExtents") ? 0.5 * (cell["heightExtents"][0].get<double>() + cell["heightExtents"][1].get<double>()) : 0.0;
			if (!cell.contains("heightExtents"))
				Count(o_s, "terrainCellsWithoutHeightExtents");
			for (int q = 0; q < 4; ++q) {
				std::vector<double> wp;
				std::vector<float> wn;
				Decoded d;
				for (int j = 0; j < 17; ++j)
					for (int i = 0; i < 17; ++i) {
						float h;
						std::memcpy(&h, land.data() + (static_cast<std::size_t>(q) * 289 + (landTranspose ? i * 17 + j : j * 17 + i)) * 4, 4);
						wp.insert(wp.end(), { ox + (q & 1) * 2048.0 + i * 128.0, oy + (q >> 1) * 2048.0 + j * 128.0, static_cast<double>(h) + zc });
						const std::size_t no = 4624 + 6936 + 3468 + (static_cast<std::size_t>(q) * 289 + j * 17 + i) * 3;
						float nn[3] = { static_cast<std::int8_t>(land[no]) / 127.0f, static_cast<std::int8_t>(land[no + 1]) / 127.0f, static_cast<std::int8_t>(land[no + 2]) / 127.0f };
						Normalize3(nn);
						wn.insert(wn.end(), nn, nn + 3);
						d.uv.insert(d.uv.end(), { 0.0f, 0.0f });
						d.alpha.push_back(1.0f);
					}
				std::vector<std::uint32_t> idx;
				for (int j = 0; j < 16; ++j)
					for (int i = 0; i < 16; ++i) {
						const std::uint32_t a = j * 17 + i, b = a + 1, c = a + 18, e = a + 17;
						if (landDiagonal == 1)
							idx.insert(idx.end(), { a, b, e, b, c, e });  // split along b-e
						else
							idx.insert(idx.end(), { a, b, c, a, c, e });  // split along a-c
					}
				Shape s;
				s.cls = kClsTerrain;
				s.name = std::format("land {} q{}", cell.value("cellFormID", std::string()), q);
				s.source = "terrain";
				AppendShape(o_s, std::move(s), wp, wn, d, idx);
			}
			Count(o_s, "terrainCells");
		});
		// (accept amendment 4, 4.2) Do the recorded cells form the engine's full square around the camera?
		if (o_s.interior)
			o_s.loadedCellsNote = "interior: not applicable";
		else if (o_s.loadedCells.empty())
			o_s.loadedCellsNote = "no terrain records: rule off";
		else {
			int lo[2] = { INT_MAX, INT_MAX }, hi[2] = { INT_MIN, INT_MIN };
			for (const auto& [x, y] : o_s.loadedCells) {
				lo[0] = std::min(lo[0], x), hi[0] = std::max(hi[0], x);
				lo[1] = std::min(lo[1], y), hi[1] = std::max(hi[1], y);
			}
			const int nx = hi[0] - lo[0] + 1, ny = hi[1] - lo[1] + 1;
			const int cx = static_cast<int>(std::floor(o_s.posAdjust[0] / 4096.0)), cy = static_cast<int>(std::floor(o_s.posAdjust[1] / 4096.0));
			o_s.loadedCellsComplete = nx == ny && nx >= 5 && (nx & 1) && o_s.loadedCells.size() == static_cast<std::size_t>(nx) * ny && cx >= lo[0] && cx <= hi[0] && cy >= lo[1] && cy <= hi[1];
			o_s.loadedCellsNote = std::format("{} cells, x {}..{}, y {}..{}, camera cell ({}, {}): {}", o_s.loadedCells.size(), lo[0], hi[0], lo[1], hi[1], cx, cy,
				o_s.loadedCellsComplete ? "complete square, rule on" : "NOT a complete square around the camera, rule off");
		}

		// ---- lights (the census of the frame) ----
		json census;
		std::int64_t m3pos = 0, m3spot = 0, m3aim = 0, m3buffer = 0;
		if (LoadJson(a_folder / "lights" / "census.json", census) && census.contains("lights")) {
			for (auto& c : census["lights"]) {
				Light L;
				L.id = c.value("id", std::string());
				L.kind = c.value("kind", std::string());
				L.category = c.value("category", std::string());
				if (c.contains("base") && c["base"].is_object())
					L.name = c["base"].value("edid", std::string());
				for (int i = 0; i < 3; ++i)
					L.pos[i] = c["pos"][i].get<double>();
				// (54d, minor 3) Row P: the exact float position (the census pos is rounded to whole units).
				if (o_s.minorVersion >= 3 && c.contains("posExact")) {
					for (int i = 0; i < 3; ++i)
						L.pos[i] = c["posExact"][i].get<double>();
					++m3pos;
				}
				// (54d, minor 3) Row D5: spot cone (direction = the rotation's column 0, half angle = LIGH fov / 2), the mask-channel slot of
				// window beams, the aimed fill's aim point.
				if (o_s.minorVersion >= 3) {
					if (c.contains("spot") && c.contains("direction")) {
						const double fov = c["spot"].value("fovDegrees", 0.0);
						if (fov > 0.0 && fov < 360.0) {
							double dl = 0;
							for (int i = 0; i < 3; ++i) {
								L.spotDir[i] = static_cast<float>(c["direction"][i].get<double>());
								dl += double(L.spotDir[i]) * L.spotDir[i];
							}
							if (dl > 1e-12) {
								for (float& v : L.spotDir)
									v = static_cast<float>(v / std::sqrt(dl));
								L.spotCos = static_cast<float>(std::cos(fov * 0.5 * 3.14159265358979 / 180.0));
								L.spot = true;
								++m3spot;
							}
						}
					}
					L.rtMaskSource = c.value("rtMaskSource", -1);
					if (c.contains("aim")) {
						for (int i = 0; i < 3; ++i)
							L.aimTarget[i] = c["aim"][i].get<double>();
						L.aimKnown = true;
						++m3aim;
					}
				}
				if (c.contains("isl") && c["isl"].is_object()) {
					L.isl = c["isl"].value("inverseSquare", false);
					L.disabled = c["isl"].value("disabledByEditor", false);  // ISL's light editor disabled it (LightFlags::Disabled): shaded as zero
					L.islSize = c["isl"].value("size", 0.0f);
					L.islCutoff = c["isl"].value("cutoff", 1.0f);
				}
				L.shadowLight = c.value("shadow", false);
				L.rtSource = c.value("rtSource", -1);
				L.aimed = c.value("rtClass", std::string()) == "fill-direct-aimed";  // production aims its rays at the window spot above it (kSourceAim)
				if (!c.contains("raw") || !c["raw"].is_object() || !c["raw"].contains("diffuse")) {
					Count(o_s, "lights without raw fields (not traced)");
					o_s.lights.push_back(L);
					continue;
				}
				{
					// InverseSquareLighting.cpp:109-118 (ProcessLight) / :179-184 (CalculateRadius); LightLimitFix.cpp:322-339 (colour, fade x lodDimmer).
					constexpr float kScaledUnitsSq = 0.8f * 70.0f * 70.0f, kFadeZoneBase = 4.5f * 0.8f * 70.0f;
					const auto& raw = c["raw"];
					float diffuse[3];
					for (int i = 0; i < 3; ++i)
						diffuse[i] = raw["diffuse"][i].get<float>();
					const float rawFade = raw.value("fade", 0.0f), lodDimmer = raw.value("lodDimmer", 1.0f);
					if (L.isl) {
						const float intensity = rawFade * 4.0f;
						const float cutoff = L.islCutoff == 1.0f ? (L.shadowLight ? 0.022f : 0.05f) : L.islCutoff;
						const float r2 = kScaledUnitsSq * ((2.0f * intensity - cutoff * L.islSize * L.islSize) / (2.0f * cutoff));
						L.radius = r2 >= 0.0f ? std::sqrt(r2) : 1.0f;  // the game: sqrt of a negative = NaN -> 1
						L.sizeBias = kScaledUnitsSq * L.islSize * L.islSize * 0.5f;
						L.fadeZone = 1.0f / (L.radius * std::clamp(kFadeZoneBase / L.radius, 0.0f, 1.0f));
						const float m = std::max(0.001f, std::max({ diffuse[0], diffuse[1], diffuse[2] }));
						for (int i = 0; i < 3; ++i)
							L.color[i] = diffuse[i] / m;
						L.fade = intensity * lodDimmer;
					} else {
						L.radius = raw.value("radius", 0.0f);
						for (int i = 0; i < 3; ++i)
							L.color[i] = diffuse[i];
						L.fade = rawFade * lodDimmer;
					}
					L.intensity = std::max({ L.color[0], L.color[1], L.color[2] }) * L.fade;
					// Self-check against the light buffer the census also recorded (uploaded lights: LLF's own values after ISL).
					if (c.value("bufferIndex", -1) >= 0) {
						auto rel = [](float a, float b) { return std::fabs(a - b) / std::max(1e-6f, std::max(std::fabs(a), std::fabs(b))); };
						float dc = 0;
						for (int i = 0; i < 3; ++i)
							dc = std::max(dc, rel(L.color[i], c["color"][i].get<float>()));
						const float dr = rel(L.radius, c.value("radius", 0.0f)), df = rel(L.fade, c.value("fade", 0.0f));
						Count(o_s, "lightSelfCheck: uploaded lights compared");
						if (dr > 1e-3f)
							Count(o_s, "lightSelfCheck: radius differs from the light buffer by > 0.1 %");
						if (df > 1e-3f)
							Count(o_s, "lightSelfCheck: fade differs from the light buffer by > 0.1 %");
						if (dc > 1e-3f)
							Count(o_s, "lightSelfCheck: colour differs from the light buffer by > 0.1 % (" + L.category + ")");
						// Weights come from the frame's uploaded light set (the light buffer): its fade carries EffectiveLodDimmer ("Keep Lit",
						// LightLimitFix.cpp:420, 440-452), which the raw lodDimmer does not; its colour carries CS's window light for window lights
						// (WindowLight::ApplyToLight, LightLimitFix.cpp:324: a production-derived weight, labelled per light). Radius / sizeBias / fade zone:
						// the rebuild above (equal to the buffer's radius).
						L.uploaded = true;
						// (54d, minor 3) Row L: the buffer's sizeBias / fade zone / radius against the rebuild (§4.0).
						if (o_s.minorVersion >= 3 && c.contains("buffer")) {
							++m3buffer;
							const auto& bf = c["buffer"];
							if (rel(L.radius, bf.value("radius", 0.0f)) > 1e-3f)
								Count(o_s, "lightSelfCheck (minor 3 buffer): radius differs by > 0.1 %");
							if (L.isl && rel(L.sizeBias, bf.value("sizeBias", 0.0f)) > 1e-3f)
								Count(o_s, "lightSelfCheck (minor 3 buffer): ISL sizeBias differs by > 0.1 %");
							if (L.isl && rel(L.fadeZone, bf.value("fadeZone", 0.0f)) > 1e-3f)
								Count(o_s, "lightSelfCheck (minor 3 buffer): ISL fade zone differs by > 0.1 %");
							if (bf.value("falloffBlendBits", 0u) != 0u)
								Count(o_s, "lightSelfCheck (minor 3 buffer): Lamp Falloff / near-lamp cap active on the light (not in the reference curve)");
						}
						L.colorFromWindowLight = dc > 1e-3f;
						if (df > 1e-3f)
							Count(o_s, "lightWeights: buffer fade used where it differs from raw fade x lodDimmer (Keep Lit)");
						for (int i = 0; i < 3; ++i)
							L.color[i] = c["color"][i].get<float>();
						L.fade = c.value("fade", 0.0f);
						L.intensity = std::max({ L.color[0], L.color[1], L.color[2] }) * L.fade;
					}
				}
				if (c.contains("flags") && c["flags"].is_object())
					L.hidden = c["flags"].value("hidden", false);
				if (c.contains("ref") && c["ref"].is_object())
					L.ref = static_cast<std::uint32_t>(ParseHex(c["ref"].value("id", std::string("0"))));
				// Carried (spec §3.4 / SC44): the light's reference is an actor with character shapes in the snapshot (raw data, not production's
				// category). Only the holding hand and the held item do not block; the side comes from the light's node chain.
				L.carried = L.ref != 0 && actorRefs.count(L.ref) > 0;
				if (L.carried && c.contains("nodes"))
					for (const auto& nd : c["nodes"]) {
						const std::string n = nd.is_string() ? nd.get<std::string>() : std::string();
						if (!L.hand && (n == "SHIELD" || n.find("L Hand") != std::string::npos))
							L.hand = 1;
						else if (!L.hand && (n == "WEAPON" || n.find("R Hand") != std::string::npos))
							L.hand = 2;
					}
				if (L.carried)
					Count(o_s, L.hand ? "carriedLights (in a hand)" : "carriedLights (no hand in the node chain: the whole body blocks)");
				// Production's declared emitter radius (a scene input, not an algorithm; PointLights.cpp:1191-1195, RayTracing.cpp:5454 / 6833):
				// window fills: the ISL light size clamped by 0.4 x radius, then to [16, 320]; plugin-only fills: 4 x PointLightsSize (<= 64);
				// every other light: PointLightsSize.
				if (L.category == "window-fill") {
					const float share = 0.4f * std::max(L.radius, 0.0f);
					const float isl = L.isl ? std::sqrt(std::max(L.sizeBias, 0.0f)) : 0.0f;  // production: sqrt(LLF sizeBias)
					L.declaredSize = std::clamp(std::min(isl > 0.0f ? isl : share, share), 16.0f, 320.0f);
					L.sizeRule = "window fill: min(sqrt(sizeBias) or 0.4 r, 0.4 r) clamped to [16, 320]";
				} else if (L.category == "fill") {
					L.declaredSize = std::min(std::max(o_s.pointLightsSize, 0.0f) * 4.0f, 64.0f);
					L.sizeRule = "fill: min(4 x PointLightsSize, 64)";
				} else {
					L.declaredSize = std::max(o_s.pointLightsSize, 0.0f);
					L.sizeRule = "PointLightsSize";
				}
				o_s.lights.push_back(L);
			}
		} else
			o_s.warnings.push_back("lights/census.json missing: no point lights");
		auto m3 = [&](const char* a_row, std::int64_t a_n, const char* a_what) {
			o_s.minor3[a_row] = o_s.minorVersion < 3 ? std::string("not present (minor 2)") : a_n > 0 ? std::format("used ({} {})", a_n, a_what) : std::string("not present (no census field)");
		};
		m3("P exact light positions", m3pos, "lights");
		m3("D5 spot cones", m3spot, "spot lights");
		m3("D5 aim points", m3aim, "aimed lights");
		m3("L light buffer check", m3buffer, "uploaded lights");

		// ---- water planes (receivers only) ----
		json water;
		if (LoadJson(a_folder / "water.json", water) && water.contains("waterObjects"))
			for (auto& w : water["waterObjects"])
				if (w.contains("plane"))
					o_s.waterPlanes.push_back({ w["plane"][0].get<double>(), w["plane"][1].get<double>(), w["plane"][2].get<double>(), w["plane"][3].get<double>() });
		o_s.stats["shapesInScene"] = o_s.shapes.size();
		o_s.stats["triangles"] = o_s.indices.size() / 3;
		o_s.stats["vertices"] = o_s.positions.size() / 3;
		o_s.stats["lights"] = o_s.lights.size();
		o_s.stats["textures"] = o_s.textures.size();
		return true;
	}

	bool LoadScreen(const Scene& a_s, Screen& o_screen, std::string& o_error)
	{
		json targets;
		if (!LoadJson(a_s.folder / "screen" / "final" / "targets.json", targets)) {
			o_error = "screen/final/targets.json missing";
			return false;
		}
		const std::size_t n = static_cast<std::size_t>(a_s.width) * a_s.height;
		const json* depth = nullptr;
		const json* normals = nullptr;
		for (auto& t : targets["targets"]) {
			if (t.value("name", std::string()) == "depth" && !t.contains("error"))
				depth = &t;
			if (t.value("name", std::string()) == "normals" && !t.contains("error"))
				normals = &t;
		}
		if (!depth) {
			o_error = "final depth not captured";
			return false;
		}
		auto read = [&](const json& a_t, std::vector<std::uint8_t>& o_b, std::uint32_t& o_rowBytes) {
			o_rowBytes = a_t["subresources"][0].value("rowBytes", 0u);
			return ReadBlob(a_s.folder, json{ { "file", a_t["file"] }, { "offset", a_t.value("offset", 0) }, { "bytes", a_t.value("bytes", 0) } }, o_b);
		};
		std::vector<std::uint8_t> b;
		std::uint32_t rowBytes = 0;
		if (!read(*depth, b, rowBytes)) {
			o_error = "final depth unreadable";
			return false;
		}
		o_screen.depth.assign(n, 1.0f);
		const int fmt = depth->value("format", 0);
		for (std::uint32_t y = 0; y < a_s.height; ++y)
			for (std::uint32_t x = 0; x < a_s.width; ++x) {
				const std::size_t o = static_cast<std::size_t>(y) * rowBytes + x * 4;
				if (o + 4 > b.size())
					continue;
				std::uint32_t v;
				std::memcpy(&v, b.data() + o, 4);
				if (fmt == 44 || fmt == 45 || fmt == 46)  // R24G8 / D24S8 / R24 X8: depth in the low 24 bits (UNORM)
					o_screen.depth[static_cast<std::size_t>(y) * a_s.width + x] = static_cast<float>(v & 0xFFFFFF) / 16777215.0f;
				else {
					float f;
					std::memcpy(&f, &v, 4);
					o_screen.depth[static_cast<std::size_t>(y) * a_s.width + x] = f;
				}
			}
		// ---- receiver rays (double) ----
		{
			double vp[16];
			json camera;
			LoadJson(a_s.folder / "camera.json", camera);
			for (int i = 0; i < 16; ++i)
				vp[i] = camera["viewProj"][i].get<double>();
			auto row = [&](int r) { return std::array<double, 4>{ vp[r * 4], vp[r * 4 + 1], vp[r * 4 + 2], vp[r * 4 + 3] }; };
			const auto r0 = row(0), r1 = row(1), r2 = row(2), r3 = row(3);
			// Eye: x_clip = y_clip = w_clip = 0.
			double m[3][4] = { { r0[0], r0[1], r0[2], -r0[3] }, { r1[0], r1[1], r1[2], -r1[3] }, { r3[0], r3[1], r3[2], -r3[3] } };
			for (int c = 0; c < 3; ++c) {
				int p = c;
				for (int r = c + 1; r < 3; ++r)
					if (std::fabs(m[r][c]) > std::fabs(m[p][c]))
						p = r;
				for (int j = 0; j < 4; ++j)
					std::swap(m[c][j], m[p][j]);
				for (int r = 0; r < 3; ++r)
					if (r != c && m[c][c] != 0) {
						const double k = m[r][c] / m[c][c];
						for (int j = 0; j < 4; ++j)
							m[r][j] -= k * m[c][j];
					}
			}
			for (int i = 0; i < 3; ++i)
				o_screen.eye[i] = m[i][i] != 0 ? m[i][3] / m[i][i] : 0.0;
			o_screen.rayDirT.assign(n * 4, 0.0f);
			o_screen.zA.assign(n, 0.0);
			o_screen.zB.assign(n, 0.0);
			o_screen.tBound.assign(n, 0.0f);
			auto dot3 = [](const std::array<double, 4>& a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
			for (std::uint32_t y = 0; y < a_s.height; ++y)
				for (std::uint32_t x = 0; x < a_s.width; ++x) {
					const double nx = (x + 0.5) / a_s.width * 2.0 - 1.0, ny = 1.0 - (y + 0.5) / a_s.height * 2.0;
					// x_ndc = r0.p' / r3.p', y_ndc = r1.p' / r3.p' for p' = p - eye: dir = (r0 - nx r3) x (r1 - ny r3).
					const double a[3] = { r0[0] - nx * r3[0], r0[1] - nx * r3[1], r0[2] - nx * r3[2] };
					const double bv[3] = { r1[0] - ny * r3[0], r1[1] - ny * r3[1], r1[2] - ny * r3[2] };
					double d[3] = { a[1] * bv[2] - a[2] * bv[1], a[2] * bv[0] - a[0] * bv[2], a[0] * bv[1] - a[1] * bv[0] };
					const double l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
					for (double& c : d)
						c /= l;
					if (dot3(r3, d) < 0)
						for (double& c : d)
							c = -c;
					const std::size_t i = static_cast<std::size_t>(y) * a_s.width + x;
					const double w = dot3(r3, d);
					// z_ndc(t) = A + B / t with A = (r2.d) / (r3.d), B = (r2.eye + r2[3]) / (r3.d) (r3.eye + r3[3] = 0 at the eye).
					const double A = dot3(r2, d) / w, B = (dot3(r2, o_screen.eye) + r2[3]) / w;
					o_screen.zA[i] = A;
					o_screen.zB[i] = B;
					const double z = o_screen.depth[i];
					double t = -1.0, bound = 0.0;
					if (z < 1.0 && z - A != 0.0) {
						t = B / (z - A);
						const double dz = 2.0 / 16777215.0 + 2.0 * 1.2e-7 * std::fabs(A);  // two depth codes + float32 rounding of the matrix rows
						bound = t * t / std::fabs(B) * dz + 1e-6 * std::fabs(t) + 1e-4;
						if (t <= 0)
							t = -1.0;
					}
					for (int c = 0; c < 3; ++c)
						o_screen.rayDirT[i * 4 + c] = static_cast<float>(d[c]);
					o_screen.rayDirT[i * 4 + 3] = static_cast<float>(t);
					o_screen.tBound[i] = static_cast<float>(bound);
				}
		}
		o_screen.normalWS.assign(n * 3, 0.0f);
		if (normals && read(*normals, b, rowBytes)) {
			o_screen.gloss.assign(n, 0);
			// R10G10B10A2: rg = the G-buffer's octahedral normal (package\Shaders\Common\GBuffer.hlsli EncodeNormal), view space.
			for (std::uint32_t y = 0; y < a_s.height; ++y)
				for (std::uint32_t x = 0; x < a_s.width; ++x) {
					const std::size_t o = static_cast<std::size_t>(y) * rowBytes + x * 4;
					if (o + 4 > b.size())
						continue;
					std::uint32_t v;
					std::memcpy(&v, b.data() + o, 4);
					o_screen.gloss[static_cast<std::size_t>(y) * a_s.width + x] = static_cast<std::uint16_t>((v >> 20) & 1023);
					float fx = static_cast<float>(v & 1023) / 1023.0f * 2.0f - 1.0f, fy = static_cast<float>((v >> 10) & 1023) / 1023.0f * 2.0f - 1.0f;
					float nz = 1.0f - std::fabs(fx) - std::fabs(fy);
					const float t = std::clamp(-nz, 0.0f, 1.0f);
					fx += fx >= 0 ? -t : t;
					fy += fy >= 0 ? -t : t;
					float vn[3] = { -fx, -fy, -nz };
					Normalize3(vn);
					// view -> world: the view matrix's rotation (row-major, world = transpose(R) * view for an orthonormal view rotation).
					float wn[3];
					for (int i = 0; i < 3; ++i)
						wn[i] = a_s.view[0 * 4 + i] * vn[0] + a_s.view[1 * 4 + i] * vn[1] + a_s.view[2 * 4 + i] * vn[2];
					Normalize3(wn);
					std::memcpy(&o_screen.normalWS[(static_cast<std::size_t>(y) * a_s.width + x) * 3], wn, 12);
				}
		} else
			o_error = "final normals not captured (Lambert uses the reference triangle's normal)";
		return true;
	}

	void Screen::ApplyDepthOffset(double a_offset)
	{
		zOffset = a_offset;
		for (std::size_t i = 0; i < depth.size(); ++i) {
			const double z = depth[i], A = zA[i] + a_offset, B = zB[i];
			double t = -1.0, bound = 0.0;
			if (z < 1.0 && z - A != 0.0) {
				t = B / (z - A);
				const double dz = 2.0 / 16777215.0 + 2.0 * 1.2e-7 * std::fabs(A);
				bound = t * t / std::fabs(B) * dz + 1e-6 * std::fabs(t) + 1e-4;
				if (t <= 0)
					t = -1.0;
			}
			rayDirT[i * 4 + 3] = static_cast<float>(t);
			tBound[i] = static_cast<float>(bound);
		}
	}
}
