#!/bin/bash
# build.sh <out dir> [tool ...]: the gate tools of the lamps' rule, from this folder alone. Tools: r6gate lampnormal answered froxel encoding_test (default: all)
#   r6gate      job files of the consumer replay, gates G1 - G3 on its output (needs ref/: the offline reference's scene reader and its frozen geometry)
#   lampnormal  the lamps' shading normal of a capture, by the shipped shader; answered: a lit pixel without an answer?
#   froxel      the fog's and the water's lights: answered, right, steady?
# lamp_answers_test.cpp has its own script (build_lamp_answers.sh).
# INC: a vcpkg include folder with nlohmann-json (default: the first configured tree beside this one); VCVARS: vcvars64.bat. Run it under a build lock.
set -e; T=$(cd "$(dirname "$0")" && pwd); W=$(cd "$T/../.." && pwd); mkdir -p "$1"; O=$(cd "$1" && pwd); shift
INC=${INC:-$(ls -d "$W"/build/ALL/vcpkg_installed/x64-windows-static-md/include "$W"/../*/build/ALL/vcpkg_installed/x64-windows-static-md/include 2>/dev/null | head -1)}
[ -n "$INC" ] || { echo "no vcpkg include folder: give INC"; exit 2; }
VCVARS=${VCVARS:-'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'}; w() { cygpath -w "$1"; }
printf '#pragma once\n#define SCREF_GIT_HEAD "%s"\n#define SCREF_GIT_DIRTY %s\n' "$(git -C "$W" rev-parse HEAD)" "$([ -z "$(git -C "$W" status --porcelain -- tools/r6gates 2>/dev/null)" ] && echo 0 || echo 1)" > "$O/gitinfo.h"
C="cl /nologo /EHsc /O2 /std:c++latest /permissive- /utf-8 /MD /DNOMINMAX /I\"$(w "$O")\" /I\"$(w "$T/ref")\" /I\"$(w "$INC")\" /I\"$(w "$W/src")\" /I\"$(w "$W/package/Shaders")\""
for t in ${@:-r6gate lampnormal answered froxel encoding_test}; do
 case $t in r6gate) X="/W4 \"$(w "$T/r6gate.cpp")\" \"$(w "$T/ref/scene.cpp")\" \"$(w "$T/ref/crosscheck.cpp")\" \"$(w "$T/ref/render.cpp")\" /Fe:r6gate.exe /link d3d12.lib dxgi.lib dxguid.lib";;
  *) X="/W4 /WX \"$(w "$T/$t.cpp")\" /Fe:$t.exe /link d3d11.lib d3dcompiler.lib";; esac
 printf '@echo off\r\ncall "%s" >nul 2>&1\r\ncd /d "%s"\r\n%s %s > %s.log 2>&1\r\n' "$VCVARS" "$(w "$O")" "$C" "$X" "$t" > "$O/$t.bat"
 rm -f "$O/$t.exe"; MSYS2_ARG_CONV_EXCL='*' cmd /c "$(w "$O/$t.bat")" || true; grep -hE " error |fatal|unresolved" "$O/$t.log" | sort -u | head -20 | cut -c1-240 || true; ls -la "$O/$t.exe"; done
