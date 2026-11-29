@echo off
rem Game IQ query CLI for Windows: finds a Python 3 and runs gameiq_query.py with the same arguments.
rem Works from cmd.exe (backslash path), PowerShell and Git Bash, from the project root:
rem     Plugins\UnrealGameIQ\scripts\gameiq_query.cmd search "player input" --kind blueprint
rem Interpreter order: %GAMEIQ_PYTHON%, python, python3, py -3, then the Unreal Engine's bundled
rem Python (found by find-engine-python.ps1 from the project's EngineAssociation).
setlocal
set "GAMEIQ_SCRIPT=%~dp0gameiq_query.py"
set "PYCMD="

if defined GAMEIQ_PYTHON call :try "%GAMEIQ_PYTHON%" && goto run
call :try python && goto run
call :try python3 && goto run
call :try py -3 && goto run

set "ENGINE_PYTHON="
for /f "usebackq delims=" %%P in (`powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0find-engine-python.ps1"`) do set "ENGINE_PYTHON=%%P"
if defined ENGINE_PYTHON call :try "%ENGINE_PYTHON%" && goto run

>&2 echo gameiq_query: no Python 3.8+ found (tried GAMEIQ_PYTHON, python, python3, py -3 and the engine's bundled Python).
>&2 echo Set GAMEIQ_PYTHON to a python.exe, e.g. ^<engine^>\Engine\Binaries\ThirdParty\Python3\Win64\python.exe
exit /b 9009

:try
%* -c "import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)" >nul 2>&1 || exit /b 1
set "PYCMD=%*"
exit /b 0

:run
%PYCMD% "%GAMEIQ_SCRIPT%" %*
exit /b %ERRORLEVEL%
