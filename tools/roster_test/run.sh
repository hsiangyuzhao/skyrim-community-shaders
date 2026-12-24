#!/bin/bash
# run.sh <source tree> <output directory>: the crowds with the tree's own rules.
T=$(cd "$1" && pwd); mkdir -p "$2"; O=$(cd "$2" && pwd); H=$(cd "$(dirname "$0")" && pwd)
D=$(grep -q "void Admit(" "$T/src/Features/RayTracing/SceneTable.h" || echo /DROSTER_59D)
MSYS2_ARG_CONV_EXCL='*' cmd /c "$(cygpath -w "$H/build.bat") $(cygpath -w "$T") $(cygpath -w "$O") $D" 2> /dev/null || { grep -aE "error|warning" "$O/build.log"; exit 1; }
"$O/test.exe"
