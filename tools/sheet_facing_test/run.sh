#!/bin/bash
# (R3 step 2) sheet_facing_test: bash tools/sheet_facing_test/run.sh <output folder>   (Git Bash; GPU: takes refout\HEAVY.lock, refuses while SkyrimSE.exe runs)
set -u
HERE=$(cd "$(dirname "$0")" && pwd); OUT=$1; mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
L=/d/community-shader-development/refout/HEAVY.lock
export MSYS2_ARG_CONV_EXCL='*'
cmd /c "$(cygpath -w "$HERE/build.bat")" "$(cygpath -w "$OUT")" || { cat "$OUT/build.log"; exit 2; }
tasklist | grep -qi skyrimse.exe && { echo "REFUSED: the game runs"; exit 3; }
while ! mkdir $L 2>/dev/null; do sleep 5; done
echo "sheet_facing_test, pid $$, $(date -Iseconds)" > $L/owner.txt
"$OUT/test.exe" > "$OUT/out.txt" 2>&1; rc=$?
rm -rf $L
cat "$OUT/out.txt"; exit $rc
