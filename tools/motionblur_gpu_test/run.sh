#!/bin/bash
# (54p) motionblur_gpu_test: bash tools/motionblur_gpu_test/run.sh <output folder> <shader root of this tree> <shader root of 54o>
# (Git Bash; GPU correctness: takes one of refout\GPU.lock.1-.3 inside this one command, refuses while SkyrimSE.exe runs.)
# The shader roots are the installed layout (package/Shaders + every features/*/Shaders merged), e.g. refout\p54-mblur\tools\smoke.sh's smoke-*/root.
set -u
HERE=$(cd "$(dirname "$0")" && pwd); OUT=$1; mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd); NEWROOT=$(cd "$2" && pwd); BASEROOT=$(cd "$3" && pwd)
R=/d/community-shader-development/refout
export MSYS2_ARG_CONV_EXCL='*'
cmd /c "$(cygpath -w "$HERE/build.bat")" "$(cygpath -w "$OUT")" "$(cygpath -w "$NEWROOT")" "$(cygpath -w "$BASEROOT")" || { cat "$OUT/build.log"; exit 2; }
[ -f "$OUT/test.exe" ] || { cat "$OUT/build.log"; exit 2; }
tasklist | grep -qi skyrimse.exe && { echo "REFUSED: the game runs"; exit 3; }
L=""; while [ -z "$L" ]; do for i in 1 2 3; do if mkdir $R/GPU.lock.$i 2>/dev/null; then L=$R/GPU.lock.$i; break; fi; done; [ -z "$L" ] && sleep 5; done
echo "motionblur_gpu_test (p54-mblur), pid $$, $(date -Iseconds)" > $L/owner.txt
trap 'grep -q "pid $$," $L/owner.txt 2>/dev/null && rm -rf $L' EXIT
"$OUT/test.exe" "$(cygpath -w "$OUT")" > "$OUT/out.txt" 2>&1; rc=$?
cat "$OUT/out.txt"; exit $rc
