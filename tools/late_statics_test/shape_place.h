// What late_statics_test needs of a shape beyond scene_walk_test's engine.h: a place, a bound, a name, and what the stand-ins make of it.
#pragma once
namespace RE
{
	struct BSTriShape;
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
	struct Name
	{
		const char* c_str() const { return ""; }
	};
	struct Placed
	{
		NiTransform world;
		NiBound worldBound;
		Name name;
		unsigned mesh = 0;     // shapes of one mesh share its memory
		bool cutout = false;   // an instance of its own also in a cell's capture
		bool sways = false;
		BSTriShape* AsTriShape();
	};
}
#define SHAPE_IS_PLACED
