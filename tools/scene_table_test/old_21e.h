// 21e7a0459's rules as its callers asked them (Scene::Meet / Settle, Characters::Update / Capture), for scene_table_test on that tree.
struct State
{
	bool buildings = true, objects = true, trees = false, foliage = false, foliageBoth = false, cutouts = false, windowMasks = false, edgesAsSolid = true, characters = true,
		 hair = false, physics = false, characterCutouts = false, dropFaceParts = false, skinning = true;
};
struct Answer : T::Answer
{
	std::uint8_t also = 0;
};
/// Characters::Update did not run without the skinning, and took no character with Characters off.
inline bool Skins(const State& a_on, const T::Kind& a_owner) { return a_owner.follow != Follow::Actor || (a_on.characters && a_on.skinning); }
template <class R>
Answer Judge(T::Facts a_facts, const T::Kind& a_owner, const State& a_on, const R& a_reads)
{
	Answer out;
	a_facts.character = a_owner.follow == Follow::Actor;
	if (!Skins(a_on, a_owner)) {
		out.why = Why::NotSeen;
		return out;
	}
	const T::Switches switches{ a_on.foliage, a_on.cutouts, a_on.windowMasks, a_on.edgesAsSolid, a_on.hair, a_on.physics, a_on.characterCutouts, a_on.dropFaceParts };
	static_cast<T::Answer&>(out) = T::Classify(a_facts, switches, a_reads);
	if (a_facts.character) {
		out.also = out.Traced() ? T::Also::kCharacter : std::uint8_t{ 0 };
		return out;
	}
	static_cast<T::Answer&>(out) = T::WithKind(out, a_owner, { a_on.buildings, a_on.objects, a_on.trees });
	if (T::OnSkinPath(out)) {
		out.also = T::Also::kForward;
		if (!a_on.skinning) {
			out.why = Why::SkinningOff;
			out.also = 0;
		}
	} else if (out.Traced()) {
		const bool leaves = out.Cutout() && out.plant;
		out.also = static_cast<std::uint8_t>((leaves && a_on.foliageBoth ? T::Also::kCascades : 0) | (!leaves && a_owner.follow != Follow::Plant ? T::Also::kForward : 0));
	}
	return out;
}
/// The check of today (SceneTable.h Unanswered); that tree had none.
template <class Shapes, class Find, class Changing>
std::vector<const void*> Unanswered(const Shapes& a_shapes, Find&& a_find, Changing&&)
{
	std::vector<const void*> out;
	for (const void* shape : a_shapes)
		if (const auto why = a_find(shape).why; why == Why::NotSeen || why == Why::Hidden || why == Why::InactiveBranch || why == Why::Building || why == Why::HeldBack)
			out.push_back(shape);
	return out;
}
