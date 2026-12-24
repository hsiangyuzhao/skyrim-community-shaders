#!/bin/bash
# run.sh <source tree> <output directory>: the test with the tree's light selection and its rule for who is in the ray-traced scene.
T=$1; O=$2; H=$(cd "$(dirname "$0")" && pwd); mkdir -p "$O"
D=$([ -f "$T/src/Features/RayTracing/SceneTable.h" ] || echo /DCARRIED_54Z)
MSYS2_ARG_CONV_EXCL='*' cmd /c "$(cygpath -w "$H/build.bat") $(cygpath -w "$(cd "$T" && pwd)") $(cygpath -w "$(cd "$O" && pwd)") $D" 2> /dev/null || { grep -aE "error|LNK" "$O/build.log"; exit 1; }
"$O/test.exe"
