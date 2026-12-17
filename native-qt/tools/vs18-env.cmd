@echo off
rem Run a command with the Visual Studio 18 x64 build environment.
rem The path below is this machine's install. Anywhere else, vswhere finds the instance that has the
rem VC tools: on a contributor machine or a CI image VS18 may be Build Tools, Professional or
rem Enterprise, and a hardcoded Community path would silently fall through to "not found".
setlocal
set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
if exist "%VCVARS%" goto :run

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto :missing
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL goto :missing
set "VCVARS=%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" goto :missing

:run
call "%VCVARS%" >nul
if errorlevel 1 exit /b 1
%*
exit /b %ERRORLEVEL%

:missing
echo vs18-env: no Visual Studio installation with the VC x64 tools was found. >&2
echo   Looked for: C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat >&2
echo   and vswhere's latest instance that requires VC.Tools.x86.x64. >&2
exit /b 1