// screfrender: the S0.3 brute-force reference renderer (specs\spec-s03.md). Independent of the production RT path: it shares only the
// snapshot format readers' conventions (SnapshotIO's layouts, scenesnap's parsing) and generic D3D12; no Backend / HLSL ray kernel, rule,
// offset, cap, selection or denoiser is linked or copied.
#pragma once

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace ref
{
	using json = nlohmann::json;
	namespace fs = std::filesystem;

	// ---- Receiver / blocker classes (stored as u8 in the class maps) ----
	enum Class : std::uint8_t
	{
		kClsNone = 0,       // no receiver (sky) / no blocker
		kClsSkin = 1,       // character skin (skin tint / face materials)
		kClsHair = 2,       // character hair (hair tint material or the hair flag of the shape record)
		kClsClothing = 3,   // other character shapes (worn equipment, the character's own clothing)
		kClsTerrain = 4,    // land
		kClsFoliage = 5,    // trees / flora / tree-animated shapes
		kClsStatic = 6,     // every other world shape
		kClsWater = 7,      // a water plane (receiver only)
		kClsUnknown = 8,    // a depth pixel the reference scene does not explain (receiver-match failure)
		// Known data gaps (receiver labels of unexplained pixels; not graded):
		kClsGapSkinnedWorld = 9,  // D1: inside the bound of a skinned world shape the snapshot has no geometry for
		kClsGapFirstPerson = 10,  // D3: a first-person frame's pixel near the camera (first-person arms / weapon / torch, not captured)
		kClsGapGrass = 11,        // D2 (out of scope): an exterior pixel just above the land the reference sees (grass / ground cover)
		kClassCount
	};
	inline const char* ClassName(int a_c)
	{
		static const char* n[] = { "none", "skin", "hair", "clothing", "terrain", "foliage", "static", "water", "unknown", "gap-skinned-world", "gap-first-person", "grass/unknown" };
		return a_c >= 0 && a_c < kClassCount ? n[a_c] : "?";
	}

	struct Xform
	{
		double r[9]{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
		double t[3]{};
		double s = 1.0;
		void Apply(const double a_p[3], double o_p[3]) const
		{
			const double x = a_p[0] * s, y = a_p[1] * s, z = a_p[2] * s;
			for (int i = 0; i < 3; ++i)
				o_p[i] = r[i * 3 + 0] * x + r[i * 3 + 1] * y + r[i * 3 + 2] * z + t[i];
		}
		void ApplyDir(const double a_d[3], double o_d[3]) const
		{
			for (int i = 0; i < 3; ++i)
				o_d[i] = r[i * 3 + 0] * a_d[0] + r[i * 3 + 1] * a_d[1] + r[i * 3 + 2] * a_d[2];
		}
		/// this ∘ a_b (apply a_b first)
		Xform Compose(const Xform& a_b) const
		{
			Xform c;
			for (int i = 0; i < 3; ++i)
				for (int j = 0; j < 3; ++j) {
					double v = 0;
					for (int k = 0; k < 3; ++k)
						v += r[i * 3 + k] * a_b.r[k * 3 + j];
					c.r[i * 3 + j] = v;
				}
			c.s = s * a_b.s;
			double bt[3];
			for (int i = 0; i < 3; ++i)
				bt[i] = a_b.t[i] * s;
			for (int i = 0; i < 3; ++i)
				c.t[i] = r[i * 3 + 0] * bt[0] + r[i * 3 + 1] * bt[1] + r[i * 3 + 2] * bt[2] + t[i];
			return c;
		}
	};
	Xform ReadXform(const json& a_j);

	/// The alpha a shape's surface has, as the game's Lighting shader computes it (package\Shaders\Lighting.hlsl: alpha = diffuse.a x material
	/// alpha x vertex alpha (not for tree-animated / LOD shapes); alpha test: discard when alpha < threshold / 255).
	struct AlphaMat
	{
		int texture = -1;           // index into Scene::textures (-1 = none)
		float threshold = 0.0f;     // 0..1
		bool test = false;          // alpha-tested
		bool blend = false;         // alpha-blended (transmittance 1 - alpha)
		float materialAlpha = 1.0f;
		bool vertexAlpha = false;   // multiply the vertex colour alpha
		float uv[4]{ 0, 0, 1, 1 };  // offset xy, scale zw
		bool missing = false;       // alpha shape whose texture is not in the snapshot (reported; traced opaque? no: see Scene::missingAlpha)
	};

	struct Shape
	{
		std::uint32_t firstVertex = 0, vertexCount = 0;
		std::uint32_t firstIndex = 0, triangleCount = 0;
		std::uint8_t cls = kClsStatic;
		bool character = false;
		bool skinned = false;   // skinned on the CPU from the frame's bone transforms (receiver match: + the skinning reproduction term)
		bool twoSided = false;
		AlphaMat alpha;
		std::string name, model;
		std::string source;  // "static", "character", "terrain"
		std::string geometry;  // (S0.4 round 3) the snapshot record's geometry id (shape lookups; never used by the renderer)
		bool inRtScene = true;  // (S0.4 round 4) the snapshot record's inRtScene (production's RT scene membership; comparison tools only)
		std::uint32_t owner = 0;  // the reference (refFormID, low 32 bits) the shape belongs to (carrier rule)
		std::uint64_t shaderFlags = 0;
		double phongDisplacement = 0;  // phase 2: the largest distance of this shape's tessellated vertices from its flat triangles
		double maxEdge = 0;            // the longest triangle edge (data check: broken skinning shows as huge edges)
		bool firstPerson = false;      // (minor 3, D3) a first-person shape
		bool derivedNormals = false;   // no recorded vertex normals: derived (spec-s03 §2.3)
		std::uint8_t hand = 0;         // 1 / 2: part of the left / right hand (skinned triangles dominated by its bones) or an item held in it
	};

	struct Texture
	{
		std::string id;       // snapshot texture id (t00000)
		fs::path file;        // store .bin
		std::uint64_t offset = 0, bytes = 0;
		int format = 0, width = 0, height = 0, mips = 1, arraySize = 1;
		std::uint32_t rowBytes0 = 0, rows0 = 0;  // mip 0
		struct Mip
		{
			std::uint64_t offset = 0;  // in the texture's data
			std::uint32_t rowBytes = 0, rows = 0;
		};
		std::vector<Mip> mipData;  // (accept addendum 4a) every captured mip of slice 0, in order
	};

	struct Light
	{
		std::string id, kind, category, name;
		double pos[3]{};
		// The game's light as Lighting shades it (LightLimitFix + InverseSquareLighting::ProcessLight), rebuilt from the census raw fields
		// (spec-s03 §4.0): colour x fade x attenuation(d; radius, sizeBias, fadeZone).
		float color[3]{};       // raw diffuse; ISL: divided by its brightest channel
		float fade = 1;         // raw fade x lodDimmer; ISL: raw fade x 4 x lodDimmer
		float radius = 0;       // raw radius; ISL: CalculateRadius(raw fade x 4, shadow light, cutoff, size)
		float sizeBias = 0;     // ISL: ScaledUnitsSq x size^2 / 2
		float fadeZone = 0;     // ISL: 1 / (r x clamp(FadeZoneBase / r, 0, 1))
		float intensity = 0;    // brightest channel of colour x fade (> 0 = traced)
		bool isl = false;       // Inverse Square Lighting curve
		bool shadowLight = false;
		bool uploaded = false;          // in the frame's uploaded light set (census bufferIndex >= 0): weights from the light buffer
		bool disabled = false;          // ISL light editor disabled it: weight 0
		bool colorFromWindowLight = false;  // the buffer colour differs from the raw diffuse: CS's window light (a production-derived weight)
		float islSize = 0;      // census isl.size: ISL's light size (runtimeData->size; clamp(fov or sqrt 2, 0.01, 50))
		float islCutoff = 0;    // census isl.cutoff: the cutoff override (1 = the default cutoff)
		bool aimed = false;     // production aims this light's rays at another point (window spot: kSourceAim; spec-s03 §10)
		int rtMaskSource = -1;  // (minor 3, D5) census rtMaskSource: a spot / beam light's mask-channel slot (window beams)
		bool spot = false;      // (minor 3, D5) a spot light: lit only inside the cone
		float spotDir[3]{};
		float spotCos = -1.0f;  // cos of the half angle (LIGH fov / 2)
		int rtSource = -1;      // census rtSource: production's source slot this frame (-1 none); comparison tools only
		double aimTarget[3]{};  // aimed fills on fidelity pairs: production's aim point (world), from the recorded GpuSource spot[0..2]
		bool aimKnown = false;
		bool linear = false;
		bool hidden = false;
		std::uint32_t ref = 0;          // census ref.id: the reference that owns the light (an actor for carried lights)
		bool carried = false;           // the light's reference is an actor in the snapshot (raw data)
		std::uint8_t hand = 0;          // carried: 1 / 2 = held in the left / right hand (census node chain); its hand part and held item do not block
		float declaredSize = 0;         // production's declared emitter radius for this light (scene input; spec-s03 section 4)
		std::string sizeRule;
	};

	/// A fidelity pair's recorded production frame (backend\stream.bin, the last ExecuteFrame before the "outputs" capture; BackendRecord.cpp
	/// WriteFrameInput, stream version 1): the trace camera and the GpuSource table (64 bytes per slot: posRadius, atten, spot, info).
	/// Used by the comparison tools and for the aim points of aimed fills (spec-s03 §10); never as a reference input otherwise.
	struct BackendSources
	{
		double camera[3]{};
		std::vector<std::array<float, 16>> gpu;
		float sunConstants[52]{};    // (S0.4 round 3) the recorded TraceConstants (InvViewProj, toSun, params, renderSize, rect, bias, ...)
		float pointConstants[52]{};  // (S0.4 round 3) the recorded PointTraceConstants
		std::uint32_t scan = 0;
		bool ok = false;
		std::string error;
	};
	BackendSources ReadBackendSources(const fs::path& a_pair);

	struct Scene
	{
		fs::path folder;
		std::string name;
		int minorVersion = 0;
		bool fidelityPair = false;
		std::uint32_t width = 0, height = 0;
		double posAdjust[3]{};
		float viewProj[16]{}, viewProjInverse[16]{}, viewInverse[16]{}, view[16]{};
		float jitter[2]{};
		bool interior = false;
		double toSun[3]{};
		float sunDiffuse[3]{};
		float sunHalfAngleDeg = 0.2666f;  // the physical sun's angular radius (also used for the moon; coordinator 2026-12-10), not a setting
		float pointLightsSize = 0;        // meta settings "Ray Tracing".PointLightsSize (production's declared emitter size, scene input)
		bool firstPerson = false;
		bool d3Present = false;      // (minor 3) first-person shapes recorded: no D3 gap label
		bool depthFromVs = false;    // (minor 3, D6) receiver rays from the recorded VS b12 ViewProj: no empirical z-offset calibration
		json minor3 = json::object();  // per minor-3 row: "used" / "not present (...)"
		double phongMaxDisplacement = 0;  // phase 2: the largest distance of a tessellated vertex from the game's flat triangle (receiver-match bound)
		std::vector<std::pair<std::string, double>> windingOutliers;  // character shapes whose winding disagrees with their recorded normals for > 10 % of triangles
		struct PhongLog
		{
			std::string shape;
			double displacement = 0, maxEdge = 0;
		};
		std::vector<PhongLog> phongDisplacements;
		std::map<std::pair<std::uint32_t, std::uint8_t>, std::uint64_t> handTrianglesMoved;  // (actor, hand side): triangles the total-weight rule moved vs the heaviest bone
		/// D1: skinned world shapes without geometry: their world bound (camera-relative centre, radius) and name, to label the pixels.
		struct MissingShape
		{
			float centre[3]{};
			float radius = 0;
			std::string name, model;
		};
		std::vector<MissingShape> missingShapes;
		/// (accept_capture A2) World shapes the reference excludes (decal, not a Lighting shader, billboard): their world bound (camera-relative
		/// centre, radius) and the kind, only to label unexplained depth pixels in the completeness report. Hidden shapes are not kept (not drawn).
		struct ExcludedBound
		{
			float centre[3]{};
			float radius = 0;
			std::uint8_t kind = 0;  // 1 decal, 2 particles / effects (not a Lighting shader), 3 billboard
		};
		std::vector<ExcludedBound> excludedBounds;
		/// (accept amendment 4, 4.3) Opaque decals (accumulation hint 2: no blending, property alpha >= 1): the engine draws them with depth write and a
		/// depth bias. Not part of the reference scene; their triangles only explain depth pixels in the completeness report.
		struct DecalShape
		{
			std::string name;
			std::uint32_t owner = 0;
			bool twoSided = false;
			std::vector<float> positions;  // camera-relative, 3 per vertex
			std::vector<std::uint32_t> indices;
		};
		std::vector<DecalShape> decals;
		std::uint32_t decalsBlended = 0, decalsWithoutMesh = 0;  // blended decals write no depth; opaque ones without recorded geometry stay unexplained
		/// (accept amendment 4, 4.2 / D4) the loaded cells' grid coordinates (terrain.jsonl); loadedCellsComplete: they form a full n x n square (n odd,
		/// >= 5) that contains the camera's cell, so a cell not in the set is an unloaded one and not a lost record.
		std::set<std::pair<int, int>> loadedCells;
		bool loadedCellsComplete = false;
		std::string loadedCellsNote;
		/// (accept amendment 4, 4.4) Grass Lighting's glossiness code in the 10-bit G-buffer channel (RunGrass.hlsl: gloss = Glossiness / 100); -1: unknown.
		int grassGlossCode = -1;
		/// (accept addendum 4a) the game's texture MipBias of this frame (State.cpp); mipBiasKnown: the capture records the upscaler and both resolutions.
		float mipBias = 0;
		bool mipBiasKnown = false;
		/// (accept amendment 4, 4.1) The wind pose of the tree-animated shapes (production's / the game's formula, from wind.json).
		struct WindPose
		{
			bool enabled = true;              // false: SCREF_REST_FOLIAGE=1 (the answer before amendment 4)
			std::uint32_t instances = 0;      // wind.json instances with pose values of the snapshot frame
			std::uint32_t withoutValues = 0;  // instances without pose values
			std::uint32_t staleFrame = 0;     // pose values of another frame (not used)
			std::uint32_t shapesPosed = 0;    // scene shapes posed
			std::uint32_t treeAnimWithoutRecord = 0;  // tree-animated scene shapes without an instance (at rest)
			std::uint64_t verticesMoved = 0;  // vertices whose position changed
			double maxDisplacement = 0;       // mesh units
		};
		WindPose wind;
		std::vector<Light> lights;
		std::vector<Texture> textures;
		std::unordered_map<std::string, int> textureIndex;
		// Geometry (camera-relative, float).
		std::vector<float> positions;   // xyz
		std::vector<float> normals;     // xyz (vertex normals; terrain: from heights)
		std::vector<float> uvs;         // uv
		std::vector<float> valpha;      // vertex colour alpha
		std::vector<std::uint32_t> indices;
		std::vector<Shape> shapes;
		std::vector<std::array<double, 4>> waterPlanes;  // world NiPlane: n.p = constant (xyz n, w constant)
		// Counters for provenance / the audit.
		json stats = json::object();
		std::vector<std::string> warnings;
	};

	/// Loads a snapshot (or a fidelity pair's snapshot part) and builds the reference scene from its raw inputs. a_tessLevel > 0: Phong
	/// tessellation of character shapes (phase 2).
	bool LoadScene(const fs::path& a_folder, Scene& o_scene, int a_tessLevel, std::string& o_error);

	// Screen inputs.
	struct Screen
	{
		std::vector<float> depth;         // [0,1] device depth (final kMAIN)
		std::vector<float> normalWS;      // xyz world-space normal (G-buffer, decoded); zero where none
		std::vector<std::uint8_t> masks;  // raw masks target bytes (if any)
		std::vector<std::uint16_t> gloss;  // (accept amendment 4) the G-buffer's 10-bit gloss code (normals target, bits 20-29); empty: not captured
		// Receiver rays, in double from camera.json's viewProj (column vectors: clip = VP x (p, 1)): per pixel the unit direction from the eye and the
		// distance to the depth sample (-1 = sky), and the float-error bound of that distance (24-bit depth code and float32 matrix rounding).
		std::vector<float> rayDirT;      // 4 per pixel
		std::vector<float> tBound;
		double eye[3]{};
		std::vector<double> zA, zB;  // per pixel: z_ndc(t) = A + B / t along the pixel ray
		double zOffset = 0.0;        // depth calibration (see CalibrateDepth)
		/// Distance and bound of every depth sample for a z mapping offset by a_offset (z_ndc = A + a_offset + B / t).
		void ApplyDepthOffset(double a_offset);
	};
	bool LoadScreen(const Scene& a_scene, Screen& o_screen, std::string& o_error);

	// Blob reading (files kept open).
	bool ReadBlob(const fs::path& a_base, const json& a_ref, std::vector<std::uint8_t>& o_bytes);
	inline float HalfToFloat(std::uint16_t h)
	{
		const std::uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
		std::uint32_t f;
		if (e == 0) {
			if (m == 0)
				f = s << 31;
			else {
				int ee = -1;
				std::uint32_t mm = m;
				do {
					++ee;
					mm <<= 1;
				} while (!(mm & 1024));
				f = (s << 31) | ((127 - 15 - ee) << 23) | ((mm & 1023) << 13);
			}
		} else if (e == 31)
			f = (s << 31) | 0x7F800000 | (m << 13);
		else
			f = (s << 31) | ((e - 15 + 127) << 23) | (m << 13);
		float r;
		std::memcpy(&r, &f, 4);
		return r;
	}
	inline std::uint16_t FloatToHalf(float a_f)
	{
		std::uint32_t x;
		std::memcpy(&x, &a_f, 4);
		const std::uint32_t s = (x >> 16) & 0x8000;
		int e = static_cast<int>((x >> 23) & 0xFF) - 127 + 15;
		std::uint32_t m = x & 0x7FFFFF;
		if (((x >> 23) & 0xFF) == 0xFF)
			return static_cast<std::uint16_t>(s | 0x7C00 | (m ? 0x200 : 0));
		if (e <= 0) {
			if (e < -10)
				return static_cast<std::uint16_t>(s);
			m |= 0x800000;
			const int shift = 14 - e;
			std::uint32_t hm = m >> shift;
			if ((m >> (shift - 1)) & 1)
				++hm;
			return static_cast<std::uint16_t>(s | hm);
		}
		if (e >= 31)
			return static_cast<std::uint16_t>(s | 0x7C00);
		std::uint32_t h = s | (static_cast<std::uint32_t>(e) << 10) | (m >> 13);
		if (m & 0x1000)
			++h;
		return static_cast<std::uint16_t>(h);
	}
	bool LoadJson(const fs::path& a_path, json& o_value);
	void ForEachLine(const fs::path& a_path, const std::function<void(json&)>& a_fn);
}
