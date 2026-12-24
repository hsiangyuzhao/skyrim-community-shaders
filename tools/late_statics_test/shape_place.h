// What late_statics_test needs of a shape beyond scene_walk_test's engine.h: a place and a bound.
#pragma once
namespace RE
{
	struct NiPoint3
	{
		float x = 0, y = 0, z = 0;
	};
	struct NiMatrix3
	{
		float entry[3][3]{};
	};
	struct NiTransform
	{
		NiMatrix3 rotate;
		NiPoint3 translate;
		float scale = 1.0f;
	};
	struct NiBound
	{
		NiPoint3 center;
		float radius = 0;
	};
	struct Placed
	{
		NiTransform world;
		NiBound worldBound;
	};
}
#define SHAPE_IS_PLACED
