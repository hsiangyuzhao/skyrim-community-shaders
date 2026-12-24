@echo off
rem build.bat <source tree> <output directory>
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set V=%~dp0..\..\build\ALL\vcpkg_installed\x64-windows-static-md\include
cd /d "%~2"
cl /nologo /EHsc /O2 /std:c++latest /W3 /MD /permissive- /Zc:preprocessor /utf-8 /DNOMINMAX /I"%~2" /I"%~dp0." /I"%~dp0..\scene_walk_test" /I"%~1\src" /external:W0 /external:I"%V%" "%~dp0test.cpp" "%~1\src\Features\RayTracing\SceneTable.cpp" /Fe:test.exe > build.log 2>&1
