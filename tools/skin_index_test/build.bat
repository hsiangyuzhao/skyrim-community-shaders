@echo off
rem (54j) skin_index_test: %1 = the output folder, %2 = the source tree's src folder (default: this one), %3 = extra cl options (/DSKIN_INDEX_54I).
rem The forced include (Windows / D3D headers, json, a logger) is the replay tool's: tools\screplay beside the worktrees.
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set T=%~dp0
set R=%~dp0..\..\src
set G=%~dp0..\..\build\ALL
set P=%~dp0..\..\..\tools\screplay
if not "%~2"=="" set R=%~2
cd /d "%~1"
cl /nologo /EHsc /O2 /Ob2 /Oi /Ot /Oy /Gy /std:c++latest /W4 /WX /MD /permissive- /Zc:preprocessor /utf-8 /fp:fast /fp:except- /DNOMINMAX /DWIN32_LEAN_AND_MEAN %~3 /FI"%P%\screplay_pch.h" /I"%P%\include" /I"%R%" /I"%R%\Features\RayTracing" /external:W0 /external:I"%G%\generated" /external:I"%G%\vcpkg_installed\x64-windows-static-md\include" "%T%test.cpp" "%R%\Features\RayTracing\CharacterCore.cpp" "%R%\Features\RayTracing\SceneCore.cpp" "%R%\Features\RayTracing\ShapeClassify.cpp" /Fe:test.exe /link /OPT:REF > build.log 2>&1
exit /b %ERRORLEVEL%
