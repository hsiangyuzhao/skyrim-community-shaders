// (54o E2d) The one character vertex-normal rule, written once and compiled by both languages (contract "角色顶点法线单一实现", clause 4,
// user 2026-12-20: one rule, two execution sites). C++: CharacterVertexNormals.h (the CPU builder: capture, face rest updates). HLSL:
// SkinTessCS.hlsl TESS_NORMALS (a smoothed head's dense Phong mesh, recomputed every frame it is skinned, as the offline reference's tess5).
//
// The rule:
//   VN_FaceWeighted  a triangle's contribution to each of its corners: cross(p1 - p0, p2 - p0) (area-weighted, winding-signed);
//                    a vertex's normal is the sum over the triangles of its weld cluster.
//   VN_CanSeed       a vertex whose own fan has length 0 never seeds a crease cluster.
//   VN_SameSide      a vertex joins a seed's cluster when its fan is within 60 degrees of the seed's (cos 0.5, inclusive): the offline
//                    reference's crease angle (spec-s03 section 2.3; Boubekeur & Alexa 2008).
//   VN_Normalized    the cluster sum as a unit vector (0 when degenerate).
//   VN_Oriented      the cluster sum turned by the shape's sign (flip: its normals point against the winding as a whole).
// The clusters are made once on the CPU (RayTracingVertexNormals::MakeTopology: welded by position round(x * 100), split by VN_SameSide
// with VN_CanSeed seeds); the dense mesh's clusters are the coarse corners' clusters and, for an edge point, the pair of its corners'.

#ifndef VERTEX_NORMAL_RULE_HLSLI
#define VERTEX_NORMAL_RULE_HLSLI

#ifdef __cplusplus
#	include <cmath>
namespace RayTracingVertexNormalRule
{
	struct float3
	{
		float x, y, z;
		float3() = default;
		constexpr float3(float a_x, float a_y, float a_z) : x(a_x), y(a_y), z(a_z) {}
	};
	inline float3 operator-(const float3& a_a, const float3& a_b) { return { a_a.x - a_b.x, a_a.y - a_b.y, a_a.z - a_b.z }; }
	inline float3 operator-(const float3& a_a) { return { -a_a.x, -a_a.y, -a_a.z }; }
	inline float3 cross(const float3& a_a, const float3& a_b) { return { a_a.y * a_b.z - a_a.z * a_b.y, a_a.z * a_b.x - a_a.x * a_b.z, a_a.x * a_b.y - a_a.y * a_b.x }; }
	inline float dot(const float3& a_a, const float3& a_b) { return a_a.x * a_b.x + a_a.y * a_b.y + a_a.z * a_b.z; }
	inline float length(const float3& a_a) { return std::sqrt(dot(a_a, a_a)); }
#	define VN_FUNC inline
#	define VN_CONST constexpr float
#else
#	define VN_FUNC
#	define VN_CONST static const float
#endif

	// 60 degrees. An edge of exactly 60 (a six-sided post) falls to either side by the rounding of its positions. A tolerance here, even 1e-6, changes
	// normals of the game's characters, which have such edges.
	VN_CONST kVnCreaseCos = 0.5f;

	VN_FUNC float3 VN_FaceWeighted(float3 a_p0, float3 a_p1, float3 a_p2) { return cross(a_p1 - a_p0, a_p2 - a_p0); }

	VN_FUNC bool VN_CanSeed(float3 a_fan) { return length(a_fan) > 0.0f; }

	// With the two lengths at hand.
	VN_FUNC bool VN_SameSideL(float3 a_fan, float a_fanLength, float3 a_seed, float a_seedLength) { return dot(a_fan, a_seed) >= kVnCreaseCos * a_fanLength * a_seedLength; }
	VN_FUNC bool VN_SameSide(float3 a_fan, float3 a_seed) { return VN_SameSideL(a_fan, length(a_fan), a_seed, length(a_seed)); }

	// The cluster sum as a unit vector; 0 when its length is at most 1e-20 (degenerate: no normal of its own).
	VN_FUNC float3 VN_Normalized(float3 a_sum)
	{
		const float len = length(a_sum);
		return !(len <= 1e-20f) ? float3(a_sum.x / len, a_sum.y / len, a_sum.z / len) : float3(0.0f, 0.0f, 0.0f);
	}

	VN_FUNC float3 VN_Oriented(float3 a_sum, bool a_flip) { return a_flip ? -a_sum : a_sum; }

#ifdef __cplusplus
}
#endif
#undef VN_FUNC
#undef VN_CONST

#endif  // VERTEX_NORMAL_RULE_HLSLI
