#!/bin/bash
# run.sh <source tree> <output directory> [random plays]: a place whose objects get their 3D after it was captured, frame by frame, with the tree's own scene code.
T=$(cd "$1" && pwd); mkdir -p "$2"; O=$(cd "$2" && pwd); H=$(cd "$(dirname "$0")" && pwd)
perl "$H/extract.pl" "$T" "$O" || exit 1
rm -f "$O/test.exe"; MSYS2_ARG_CONV_EXCL='*' cmd /c "$(cygpath -w "$H/build.bat") $(cygpath -w "$T") $(cygpath -w "$O")" > /dev/null 2>&1
[ -x "$O/test.exe" ] || { grep -aE "error|warning" "$O/build.log" | head -${ERRS:-40}; exit 1; }
"$O/test.exe" "${3:-40}"
