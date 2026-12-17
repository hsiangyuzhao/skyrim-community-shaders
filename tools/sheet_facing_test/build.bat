@echo off
rem (R3 step 2) sheet_facing_test: %1 = the output folder. Builds kernel.cso (dxc) and test.exe beside it.
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set T=%~dp0
set R=%~dp0..\..\src
set DXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\dxc.exe"
cd /d "%~1"
%DXC% -nologo -T cs_6_5 -E main -O3 -WX "%T%kernel.hlsl" -Fo kernel.cso > build.log 2>&1
if errorlevel 1 exit /b 1
cl /nologo /EHsc /O2 /std:c++20 /W4 /WX /permissive- /utf-8 /MD /DNOMINMAX /I"%R%" "%T%test.cpp" /Fe:test.exe /link d3d12.lib dxgi.lib dxguid.lib >> build.log 2>&1
exit /b %ERRORLEVEL%
