#!/bin/bash
# run.sh <source tree> <output directory> [seeds]: the crowds with the tree's own rules.
T=$(cd "$1" && pwd); mkdir -p "$2"; O=$(cd "$2" && pwd); H=$(cd "$(dirname "$0")" && pwd)
D=$(grep -q "class Intake" "$T/src/Features/RayTracing/SceneTable.h" || echo /DROSTER_21E)
MSYS2_ARG_CONV_EXCL='*' cmd /c "$(cygpath -w "$H/build.bat") $(cygpath -w "$T") $(cygpath -w "$O") $D" 2> /dev/null || { grep -aE "error|warning" "$O/build.log"; exit 1; }
"$O/test.exe" "$(cygpath -m "$H/people.txt")" ${3:-20}
