#!/bin/bash
# scene_table_test: bash tools/scene_table_test/run.sh <output folder> <capture folder>...   (Git Bash; CPU only, captures are only read)
# TREE=<source tree>: that tree's rules (default this one).
O=$(realpath -m "$1"); shift; mkdir -p "$O"; H=$(cd "$(dirname "$0")" && pwd); T=$(cd "${TREE:-$H/../..}" && pwd)
D=$(grep -q "struct State" "$T/src/Features/RayTracing/SceneTable.h" || echo /DTABLE_21E)
MSYS2_ARG_CONV_EXCL='*' cmd /c "$(cygpath -w "$H/build.bat") $(cygpath -w "$O") $(cygpath -w "$T") $D" > /dev/null 2>&1 || { tail -20 "$O/build.log"; exit 1; }
C=(); for c in "$@"; do C+=("$(cygpath -m "$c")"); done
"$O/test.exe" "$(cygpath -m "$T")" "${C[@]}"
