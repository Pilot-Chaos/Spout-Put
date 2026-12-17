@echo off
rem Run a command with the Visual Studio 18 x64 build environment.
rem The repo's build-app.bat still points at a VS2022 path that does not exist on this machine.
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
%*
