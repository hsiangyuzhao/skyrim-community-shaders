#!/bin/bash
# (54j) skin_index_test: bash tools/skin_index_test/run.sh <output folder> <capture folder>...   (Git Bash; CPU only, captures are only read)
# 1. this tree: which shapes the two rules read differently, against the game's depth and the recorded stream (out.txt);
# 2. the old rule gives byte for byte the geometry of batch54i's CharacterCore (exported from git, built beside it).
set -u
HERE=$(cd "$(dirname "$0")" && pwd); OUT=$1; shift
mkdir -p "$OUT/new" "$OUT/i54"; OUT=$(cd "$OUT" && pwd)
git -C "$HERE/../.." archive 1ebfa7472 src | tar -x -C "$OUT/i54"
export MSYS2_ARG_CONV_EXCL='*'
B=$(cygpath -w "$HERE/build.bat")
cmd /c "$B" "$(cygpath -w "$OUT/new")" || { cat "$OUT/new/build.log"; exit 1; }
cmd /c "$B" "$(cygpath -w "$OUT/i54")" "$(cygpath -w "$OUT/i54/src")" "-DSKIN_INDEX_54I" || { cat "$OUT/i54/build.log"; exit 1; }
rc=0
"$OUT/new/test.exe" "$(cygpath -m "$OUT/new/geo.txt")" "$@" > "$OUT/out.txt" || rc=1
"$OUT/i54/test.exe" "$(cygpath -m "$OUT/i54/geo.txt")" "$@" > /dev/null || rc=1
if grep '^old' "$OUT/new/geo.txt" | cmp - "$OUT/i54/geo.txt"; then echo "old rule = 54i: $(wc -l < "$OUT/i54/geo.txt") shapes byte-identical"; else rc=1; fi
changed=$(awk '{ h[$2,$1] = $4 " " $NF; k[$2] = 1 } END { for (s in k) n += h[s,"old"] != h[s,"new"]; print n + 0 }' "$OUT/new/geo.txt")
listed=$(awk '/TOTAL:/ { n += $2 } END { print n + 0 }' "$OUT/out.txt")
echo "shapes whose geometry differs between the rules: $changed, listed: $listed"
[ "$changed" = "$listed" ] || rc=1
grep -E '^==|TOTAL|LEFT|WRONG|WITHOUT|WORSE|NO SKINNED|BOUNDS|NEITHER' "$OUT/out.txt"
exit $rc
