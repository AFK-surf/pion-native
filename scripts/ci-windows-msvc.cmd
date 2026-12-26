@echo off
rem Compiles packages/gpu with MSVC's default C, as hosts do, into %OUT% (see ci-windows.sh).
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1
cl /nologo /c /O2 /MP "/Fo%OUT%\full\\" packages\gpu\native\pion_gpu.c packages\gpu\native\pion_gpu_d3d11.c || exit /b 1
cl /nologo /c /O2 /MP /DPION_GPU_HOST_ONLY "/Fo%OUT%\host\\" packages\gpu\native\pion_gpu.c packages\gpu\native\pion_gpu_d3d11.c || exit /b 1
