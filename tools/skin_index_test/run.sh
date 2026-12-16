#!/bin/bash
# (54j) skin_index_test: bash tools/skin_index_test/run.sh <output folder> <capture folder>...   (Git Bash; CPU only, captures are only read)
# 1. this tree: which shapes the two rules read differently, against the game's depth and the recorded stream (out.txt);
# 2. the old rule gives byte for byte the geometry of batch54i's CharacterCore (exported from git, built beside it).
set -u
HERE=$(cd "$(dirname "$0")" && pwd); OUT=$1; shift
mkdir -p "$OUT/new" "$OUT/i54"; OUT=$(cd "$OUT" && pwd)
git -C "$HERE/../.." archive batch54i src | tar -x -C "$OUT/i54"
export MSYS2_ARG_CONV_EXCL='*'
B=$(cygpath -w "$HERE/build.bat")
cmd /c "$B" "$(cygpath -w "$OUT/new")" || { cat "$OUT/new/build.log"; exit 1; }
cmd /c "$B" "$(cygpath -w "$OUT/i54")" "$(cygpath -w "$OUT/i54/src")" "-DSKIN_INDEX_54I" || { cat "$OUT/i54/build.log"; exit 1; }
rc=0
"$OUT/new/test.exe" "$(cygpath -m "$OUT/new/geo.txt")" "$@" > "$OUT/out.txt" || rc=1
"$OUT/i54/test.exe" "$(cygpath -m "$OUT/i54/geo.txt")" "$@" > /dev/null || rc=1
if grep '^old' "$OUT/new/geo.txt" | cmp - "$OUT/i54/geo.txt"; then echo "old rule = 54i: $(wc -l < "$OUT/i54/geo.txt") shapes byte-identical"; else rc=1; fi
grep -E '^==|TOTAL|LEFT|WRONG|BOUNDS|NEITHER' "$OUT/out.txt"
exit $rc
