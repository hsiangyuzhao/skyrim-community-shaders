#!/bin/bash
# build_lamp_answers.sh <source tree> <out exe> [cl options]: lamp_answers_test.cpp against that tree (run it under a build lock)
R=/d/community-shader-development; S=$(cygpath -w "$(realpath "$1")"); O=$(cygpath -w "$(dirname "$(realpath -m "$2")")"); E=$(basename "$2" .exe); shift 2; mkdir -p "$(cygpath "$O")"
T=$(cygpath -w "$(cd "$(dirname "$0")" && pwd)"); K='D:\community-shader-development\tools\screplay'
cat > "$(cygpath "$O")/$E.bat" <<B
@echo off
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
cd /d "$O"
cl /nologo /EHsc /O2 /std:c++latest /MD /DNOMINMAX /DWIN32_LEAN_AND_MEAN /FI"$K\screplay_pch.h" /permissive- /Zc:preprocessor /utf-8 /fp:fast /fp:except- $@ /I"$K\include" /I"$S\src" /I"${GEN:-D:\\community-shader-development\\wt-m54p\\build\\ALL\\generated}" /I"D:\community-shader-development\wt-ui\build\ALL\vcpkg_installed\x64-windows-static-md\include" /I"$K" "$T\lamp_answers_test.cpp" "$S\src\Features\RayTracing\R6Producer.cpp" "$S\src\Features\RayTracing\PointLights.cpp" "$S\src\Features\RayTracing\LightRec.cpp" "$S\src\Features\RayTracing\SelectorState.cpp" "$S\src\Features\RayTracing\SnapshotIO.cpp" "$K\shims.cpp" /Fe$E.exe /link d3d11.lib d3d12.lib dxgi.lib dxguid.lib > $E.log 2>&1
B
MSYS2_ARG_CONV_EXCL='*' cmd /c "$O\\$E.bat"; grep -E " error |fatal|unresolved" "$(cygpath "$O")/$E.log" | sort -u | head -${ERR:-20} | cut -c1-260; ls -la "$(cygpath "$O")/$E.exe"
