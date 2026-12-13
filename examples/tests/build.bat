@echo off
rem Builds every test installer in this folder into out\.
rem Usage: build.bat            all tests
rem        build.bat style-*    only the matching tests
setlocal
cd /d "%~dp0"

set "MSISC=%~dp0..\..\compiler\msisc.exe"
if not exist "%MSISC%" (
    echo ERROR: %MSISC% not found. Run compiler\build.bat first.
    exit /b 1
)

set "PATTERN=%~1"
if "%PATTERN%"=="" set "PATTERN=*"
set /a PASSED=0, FAILED=0
set "FAILEDLIST="

for %%F in (%PATTERN%.msis) do call :build "%%~nF"

echo.
echo ========================================
echo Built: %PASSED%   Failed: %FAILED%
if defined FAILEDLIST echo Failed tests:%FAILEDLIST%
echo ========================================
if %FAILED% gtr 0 exit /b 1
if %PASSED%==0 (
    echo No tests matched "%PATTERN%".
    exit /b 1
)
exit /b 0

:build
echo.
echo [%~1]
set "EXTRA="
if /i "%~1"=="silent" set "EXTRA=--silent"
"%MSISC%" build "%~1.msis" %EXTRA%
if errorlevel 1 (
    set /a FAILED+=1
    set "FAILEDLIST=%FAILEDLIST% %~1"
) else (
    set /a PASSED+=1
)
exit /b 0
