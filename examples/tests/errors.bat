@echo off
rem Checks that the compiler rejects every script in errors\ with a clear message.
rem Each script is wrong on purpose; a script that compiles is reported as a problem.
rem Read the messages to judge them: they should name the line, show it, and say what to do.
setlocal
cd /d "%~dp0"

set "MSISC=%~dp0..\..\compiler\msisc.exe"
if not exist "%MSISC%" (
    echo ERROR: %MSISC% not found. Run compiler\build.bat first.
    exit /b 1
)

set "PATTERN=%~1"
if "%PATTERN%"=="" set "PATTERN=*"
set /a OK=0, BAD=0
set "BADLIST="

for %%F in (errors\%PATTERN%.msis) do call :check "%%~nF" "%%F"

echo.
echo ========================================
echo Rejected as expected: %OK%   Compiled by mistake: %BAD%
if defined BADLIST echo Should have failed:%BADLIST%
echo ========================================
if %BAD% gtr 0 exit /b 1
exit /b 0

:check
echo.
echo ---- %~1
"%MSISC%" build "%~2" --out "%~dp0out\errors" 2>&1
if errorlevel 1 (
    set /a OK+=1
) else (
    echo   ^^^^ this script was expected to fail but compiled
    set /a BAD+=1
    set "BADLIST=%BADLIST% %~1"
)
exit /b 0
