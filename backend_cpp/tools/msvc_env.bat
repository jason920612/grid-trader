@echo off
rem GridTrader route C - run a command inside the MSVC x64 developer environment (win-msvc preset).
rem Usage (from backend_cpp\):  tools\msvc_env.bat cmake --build --preset win-msvc
rem The working directory is inherited from the caller (no "cd" here: CJK paths break cmd's OEM code page).
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
%*
