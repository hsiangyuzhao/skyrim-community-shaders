#!/bin/bash
# run.sh <source tree> <output directory>: the changes after a capture, with the tree's own questions.
T=$(cd "$1" && pwd); mkdir -p "$2"; O=$(cd "$2" && pwd); H=$(cd "$(dirname "$0")" && pwd)
D=$(grep -q "class Drawn" "$T/src/Features/RayTracing/SceneWalk.h" || echo /DWALK_16E)
rm -f "$O/test.exe"; MSYS2_ARG_CONV_EXCL='*' cmd /c "$(cygpath -w "$H/build.bat") $(cygpath -w "$T") $(cygpath -w "$O") $D" > /dev/null 2>&1
[ -x "$O/test.exe" ] || { grep -aE "error|warning" "$O/build.log"; exit 1; }
"$O/test.exe"
