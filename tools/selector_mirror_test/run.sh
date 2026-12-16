#!/bin/bash
# (54i) selector_mirror_test: the mirror on the plugin's sources, then the same run on changed copies, which must be noticed.
# Usage: run.sh <outdir>
set -u
H=$(cd "$(dirname "$0")" && pwd); S=$H/../../src/Features/RayTracing; OUT=$1; bad=0
run() {  # name file perl-expr arguments
	local d="$OUT/$1"; rm -rf "$d"; mkdir -p "$d"
	if [ -n "$2" ]; then
		perl -0pe "$3" "$S/$2" > "$d/$2"
		cmp -s "$d/$2" "$S/$2" && { echo "$1: NOT APPLIED"; bad=1; return; }
	fi
	cmd //c "$(cygpath -w "$H/build.bat")" "$(cygpath -w "$d")" || { echo "$1: BUILD FAILED ($d/build.log)"; bad=1; return; }
	echo "$1:"; "$d/test.exe" $4 | cut -c1-420 || true
	[ "${PIPESTATUS[0]}" = 0 ] || bad=1
}
run unchanged "" "" ""
run feed-taken-out SelectorMirror.cpp 's/\t\tg_legacy\.UseGathered\(&gathered\);\r?\n//' --differs
run live-tiebreak-reversed PointLights.cpp 's/\(a\.intensity == b\.intensity && a\.light < b\.light\)/(a.intensity == b.intensity \&\& a.light > b.light)/' --differs
run live-cap-one-less PointLights.cpp 's/std::clamp<std::uint32_t>\(a_config\.maxSources, 1u, fade \? kMaxSources - kFadeReserve : kMaxSources\)/std::clamp<std::uint32_t>(a_config.maxSources, 1u, fade ? kMaxSources - kFadeReserve - 1 : kMaxSources)/' --differs
run live-doubled-time-step PointLights.cpp 's/a_in\.msPerTick\) \* 1e-3, 0\.0, 0\.25\)/a_in.msPerTick) * 2e-3, 0.0, 0.25)/' --differs
[ $bad = 0 ] && echo "ALL AS EXPECTED" || echo "FAILED"
exit $bad
