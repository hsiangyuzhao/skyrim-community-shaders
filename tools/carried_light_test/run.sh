#!/bin/bash
# run.sh <source tree> <output directory>: builds the test with the characters' distance rule as the tree's Characters.h has it (none: 0) and runs it.
T=$1; O=$2; H=$(cd "$(dirname "$0")" && pwd); mkdir -p "$O"
value() { local v; v=$(grep -oE "$1 = [0-9.]+f" "$T/src/Features/RayTracing/Characters.h" | grep -oE "[0-9.]+f$"); echo "${v:-0.0f}"; }
MSYS2_ARG_CONV_EXCL='*' cmd /c "$(cygpath -w "$H/build.bat") $(cygpath -w "$(cd "$T" && pwd)") $(cygpath -w "$(cd "$O" && pwd)") $(value kEnterDistance) $(value kLeaveDistance)" || { grep -E "error|LNK" "$O/build.log"; exit 1; }
"$O/test.exe"
