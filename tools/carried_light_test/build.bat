@echo off
rem build.bat <source tree> <output directory> [/DCARRIED_54Z]: the tree's PointLights.cpp with test.cpp, the plugin's Release floating-point options.
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set S=D:\community-shader-development\tools\screplay
set B=%~dp0..\..\build\ALL
cd /d "%~2"
del /q *.obj 2>nul
set TABLE=
if exist "%~1\src\Features\RayTracing\SceneTable.cpp" set TABLE="%~1\src\Features\RayTracing\SceneTable.cpp"
cl /nologo /c /EHsc /O2 /std:c++latest /W4 /MD /DNOMINMAX /DWIN32_LEAN_AND_MEAN %~3 /FI"%S%\screplay_pch.h" /permissive- /Zc:preprocessor /utf-8 /fp:fast /fp:except- /I"%S%\include" /I"%~1\src" /I"%B%\generated" /I"%B%\vcpkg_installed\x64-windows-static-md\include" /I"%S%" /I"%~1\src\Features\RayTracing" "%~1\src\Features\RayTracing\PointLights.cpp" "%~dp0test.cpp" %TABLE% > build.log 2>&1
if errorlevel 1 exit /b 1
link /nologo /OUT:test.exe *.obj d3d11.lib d3d12.lib dxgi.lib dxguid.lib >> build.log 2>&1
