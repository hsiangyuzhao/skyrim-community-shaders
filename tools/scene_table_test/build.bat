@echo off
rem scene_table_test: %1 = the output folder, %2 = the vcpkg include folder (default: this tree's build).
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set T=%~dp0
set R=%~dp0..\..\src
set V=%~dp0..\..\build\ALL\vcpkg_installed\x64-windows-static-md\include
if not "%~2"=="" set V=%~2
cd /d "%~1"
cl /nologo /EHsc /O2 /std:c++latest /W4 /WX /MD /permissive- /Zc:preprocessor /utf-8 /DNOMINMAX /I"%R%" /external:W0 /external:I"%V%" "%T%test.cpp" "%R%\Features\RayTracing\SceneTable.cpp" "%R%\Features\RayTracing\ShapeClassify.cpp" /Fe:test.exe > build.log 2>&1
exit /b %ERRORLEVEL%
