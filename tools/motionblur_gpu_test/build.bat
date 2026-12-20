@echo off
rem (54p) motionblur_gpu_test: %1 = output folder, %2 = shader include root of this tree, %3 = shader include root of 54o (279104752).
rem Compiles the 8 motion blur shaders of both trees with fxc as the plugin does (cs_5_0, /O3 /Ges, no defines) into %1\new and %1\base, and test.exe.
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set T=%~dp0
set R=%~dp0..\..\src
set FXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe"
cd /d "%~1" || exit /b 2
if not exist new mkdir new
if not exist base mkdir base
echo build > build.log
for %%f in (horizontalpass verticalpass neighborpass blurpass prep tilemax neighbormax reconstruct) do (
  %FXC% /nologo /T cs_5_0 /E main /Ges /O3 /I "%~2" /DCOMPUTESHADER=1 /DWINPC=1 /DDX11=1 /Fo new\mb_%%f.cso "%~2\PostProcessing\MotionBlur\motionblur_%%f.cs.hlsl" >> build.log 2>&1 || exit /b 1
  %FXC% /nologo /T cs_5_0 /E main /Ges /O3 /I "%~3" /DCOMPUTESHADER=1 /DWINPC=1 /DDX11=1 /Fo base\mb_%%f.cso "%~3\PostProcessing\MotionBlur\motionblur_%%f.cs.hlsl" >> build.log 2>&1 || exit /b 1
)
cl /nologo /EHsc /O2 /std:c++20 /W4 /WX /permissive- /utf-8 /MD /DNOMINMAX /I"%R%" "%T%test.cpp" /Fe:"%~1\test.exe" /Fo:"%~1\test.obj" /link d3d11.lib dxgi.lib >> build.log 2>&1
exit /b %ERRORLEVEL%
