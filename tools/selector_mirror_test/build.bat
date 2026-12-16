@echo off
rem (54i) selector_mirror_test: %1 = a folder that may hold changed copies in Features\RayTracing (searched first); the output goes there.
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set T=%~dp0
set R=%~dp0..\..\src
cd /d "%~1"
set FILES=
for %%f in (PointLights SelectorEngine LegacyPointLights SelectorMirror) do call :pick %%f
cl /nologo /EHsc /O2 /std:c++latest /W4 /WX /MD /permissive- /Zc:preprocessor /utf-8 /fp:fast /fp:except- /DWIN32_LEAN_AND_MEAN /FI"%T%pch.h" /I"%T%shim" /I"%R%" /I"%R%\Features\RayTracing" /external:W0 /external:I"%R%\..\build\ALL\vcpkg_installed\x64-windows-static-md\include" "%T%test.cpp" %FILES% /Fe:test.exe > build.log 2>&1
exit /b %ERRORLEVEL%
:pick
if exist "%~1.cpp" (set FILES=%FILES% "%CD%\%~1.cpp") else (set FILES=%FILES% "%R%\Features\RayTracing\%~1.cpp")
exit /b 0
