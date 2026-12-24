// Offline check of CharacterCore::CaptureSkin (the plugin's own file) on made-up parts: a skin that lists bones its model does not have, an alpha test
// with any function, a world object's part. The Backend calls it makes are stand-ins that keep what they are given; no device, no capture.
//   build.bat <output folder>, then test.exe
#include "Features/RayTracing/CharacterCore.h"
#include "Features/RayTracing/ShapeClassify.h"

#include <DirectXPackedVector.h>

BOOL ScreplayQpc(LARGE_INTEGER* a_counter)  // the forced include's clock
{
	a_counter->QuadPart = 0;
	return TRUE;
}

namespace CC = RayTracingCharacterCore;
namespace SC = RayTracingSceneCore;
namespace RT = RayTracingRT;
using RayTracingSceneTable::Why;

namespace
{
	std::unique_ptr<RT::SkinGeometry> g_made;
	RT::AlphaMaterial g_alpha;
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
	std::uint32_t Backend::CreateSkinAlphaInfoBody(SkinHandle, AlphaTexture, const AlphaMaterial& a_material)
	{
		g_alpha = a_material;
		return 0;
	}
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
	int g_failures = 0;
	void Check(bool a_ok, const char* a_what)
	{
		if (!a_ok) {
			++g_failures;
			std::printf("FAIL %s\n", a_what);
		}
	}

	constexpr std::uint32_t kStride = 32;  // position 16, texcoord 4, weights and bones 12
	std::uint64_t Desc()
	{
		const std::uint64_t flags = SC::Vertex::VF_VERTEX | SC::Vertex::VF_UV | SC::Vertex::VF_SKINNED;
		return (kStride / 4) | (4ull << 8) | (5ull << 28) | (flags << 44);
	}

	/// A square of two triangles, 10 units wide; every corner on bone 0, a_extra (when given) with half its weight on bone a_bone.
	CC::SkinFacts Part(int a_extra = -1, std::uint8_t a_bone = 0, bool a_drawn = true)
	{
		CC::SkinFacts f;
		f.skinned = f.refsRead = f.partitionsRead = f.buffer0Read = f.boneListRead = f.hasRawVertices = f.vertexCopyRead = true;
		f.partitionCount = 1;
		f.boneCount = 3;
		f.vertexDesc = Desc();
		f.vertexCount = 5;  // the fifth is in no triangle unless a_drawn
		f.bytes.assign(f.vertexCount * kStride, 0);
		for (std::uint32_t v = 0; v < f.vertexCount; ++v) {
			const float p[3] = { v & 1 ? 10.0f : 0.0f, v & 2 ? 10.0f : 0.0f, v == 4 ? 5.0f : 0.0f };
			std::memcpy(f.bytes.data() + v * kStride, p, sizeof(p));
			const bool split = static_cast<int>(v) == a_extra;
			const DirectX::PackedVector::HALF w[4] = { DirectX::PackedVector::XMConvertFloatToHalf(split ? 0.5f : 1.0f), DirectX::PackedVector::XMConvertFloatToHalf(split ? 0.5f : 0.0f), 0, 0 };
			std::memcpy(f.bytes.data() + v * kStride + 20, w, sizeof(w));
			f.bytes[v * kStride + 28 + 1] = split ? a_bone : 2;  // an index of no weight names the bone that is not there
		}
		CC::PartitionFacts part;
		part.numBones = 3;
		part.palette = { 0, 1, 2 };
		part.indices = { 0, 1, 2, 2, 1, 3 };
		if (a_drawn)
			part.indices.insert(part.indices.end(), { 2, 3, 4 });
		part.triangles = static_cast<std::uint32_t>(part.indices.size() / 3);
		part.hasBuffer = part.bufferRead = part.indicesRead = true;
		f.partitions.push_back(part);
		f.bones.resize(3);
		f.bones[0].present = f.bones[1].present = true;  // the third is listed and not there
		f.shapeBound = f.rootBound = SC::Sphere{ { 5.0f, 5.0f, 0.0f }, 12.0f };
		f.hasLighting = f.alphaRead = true;
		return f;
	}

	struct Made
	{
		CC::SkinResult result;
		CC::SkinOut out;
	};
	Made Capture(RT::Backend& a_backend, const CC::SkinFacts& a_facts)
	{
		std::uint32_t n[10]{};
		RayTracingShapeClass::ShapeRecord record;
		record.kind = RayTracingShapeClass::Kind::Character;
		Made made;
		g_made.reset();
		g_alpha = {};
		made.result = CC::CaptureSkin(a_backend, a_facts, CC::SkinConfig{}, CC::InheritFacts{}, 1, record,
			CC::SkinStats{ n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7], n[8], n[9] }, CC::SkinLog{}, made.out);
		return made;
	}
}

int main()
{
	alignas(RT::Backend) static std::byte storage[sizeof(RT::Backend)]{};  // zeroed, never constructed: only the stand-ins above run
	auto& backend = *reinterpret_cast<RT::Backend*>(storage);

	// A listed bone that is not there: no matter while no drawn vertex has weight on it, by name when one does.
	auto made = Capture(backend, Part());
	Check(made.result == CC::SkinResult::Captured && made.out.why == Why::None && g_made, "a skin with a bone that is not there and no weight on it is captured");
	Check(made.out.matrices.size() == 36 && std::all_of(made.out.matrices.begin() + 24, made.out.matrices.end(), [](float v) { return v == 0.0f; }), "its matrix is zero");
	made = Capture(backend, Part(3, 1));
	Check(made.result == CC::SkinResult::Captured, "weight on a second bone that is there");
	made = Capture(backend, Part(3, 2));
	Check(made.result == CC::SkinResult::Skipped && made.out.why == Why::MissingBone && !g_made, "a drawn vertex with weight on it: left out, by name");
	made = Capture(backend, Part(4, 2, false));
	Check(made.result == CC::SkinResult::Captured, "the same weight on a vertex of no triangle does not matter");

	// The alpha test's function: the threshold decides whatever it is.
	for (std::uint16_t function = 0; function < 8; ++function) {
		auto f = Part();
		f.alphaTested = true;
		f.alphaFlags = static_cast<std::uint16_t>((1u << 9) | (function << 10));
		f.alphaThreshold = 100;
		made = Capture(backend, f);
		Check(made.result == CC::SkinResult::Captured && made.out.alpha && std::abs(g_alpha.threshold - 100.0f / 255.0f) < 1.0e-6f, "a cut-out with any test function keeps alpha >= its threshold");
		Check((g_alpha.flags & RT::kAlphaFlagCharacter) != 0u, "a character's cut-out record says so");
		f.world = true;
		made = Capture(backend, f);
		Check(made.result == CC::SkinResult::Captured && g_alpha.flags == 0u, "a world object's record is a world record");
	}

	// Solid parts: a character's share one BLAS, a world object's has its own.
	Check(Capture(backend, Part()).out.grouped, "a character's solid part is merged");
	auto world = Part();
	world.world = true;
	Check(!Capture(backend, world).out.grouped && g_made && !g_made->grouped, "a world object's has a BLAS of its own");

	// The draw: a world object's carries no character key.
	std::vector<float> matrices(36, 0.0f);
	CC::DrawShape shape;
	shape.handle = 1;
	shape.matrices = &matrices;
	shape.boneCount = 3;
	shape.drawable = shape.world = true;
	std::vector<RT::SkinDraw> draws;
	std::vector<float> bones;
	CC::AddDraw(shape, CC::DrawActor{ 7, {} }, false, 0, draws, bones);
	Check(draws.size() == 1 && draws[0].world && !draws[0].npc && draws[0].owner == 0 && draws[0].group == 0 && bones.size() == 36, "a world object's draw");
	std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
	return g_failures != 0;
}
