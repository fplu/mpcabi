@echo off
rem Runs the given command line inside a VS 2022 x64 developer environment with Ninja on PATH.
set "PATH=C:\Program Files (x86)\Microsoft Visual Studio\Installer;%LOCALAPPDATA%\Microsoft\WinGet\Links;%PATH%"
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo vcvars64.bat failed
    exit /b 1
)
%*
exit /b %errorlevel%
