@echo off
rem The 32-bit MSVC compiler for the small tools (audio_meter, audio_where):
rem   tools\cl32.bat tools\audio_where.c /Fe:tools\audio_where.exe ole32.lib
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (echo Visual Studio 2022 not found & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x86 >nul || exit /b 1
cl /nologo /O1 %*
