@echo off
rem Builds msisc.exe and msisui.dll.
rem Requires Visual Studio C++ Build Tools and Windows SDK.
rem Run from a Developer Command Prompt.

setlocal
cd /d "%~dp0"

echo.
echo ========================================
echo          Building MSIS Compiler
echo ========================================
echo.

rem ----------------------------------------
rem Build msisc.exe
rem ----------------------------------------
echo [1/2] Building msisc.exe...

cl /nologo /std:c++17 /EHsc /O2 /utf-8 /DUNICODE /D_UNICODE msisc.cpp /Fe:msisc.exe

if errorlevel 1 (
    echo ERROR: Failed to build msisc.exe
    exit /b 1
)

if exist msisc.obj del /q msisc.obj

echo.
echo Successfully built msisc.exe.
echo.

rem ----------------------------------------
rem Build msisui.dll
rem ----------------------------------------
echo [2/2] Building msisui.dll...

set "UI_DIR=%~dp0..\ui"
set "OUT=%UI_DIR%\msisui.dll"

cl /nologo /std:c++17 /O2 /GL /MT /EHsc /utf-8 /DUNICODE /D_UNICODE /DNDEBUG /LD ^
   "%UI_DIR%\session.cpp" ^
   "%UI_DIR%\window.cpp" ^
   "%UI_DIR%\wizard.cpp" ^
   "%UI_DIR%\ui.cpp" ^
   "%UI_DIR%\platform.cpp" ^
   "%UI_DIR%\ca.cpp" ^
   /Fe:"%OUT%" ^
   /link /DEF:"%UI_DIR%\msisui.def" /OPT:REF /OPT:ICF /LTCG ^
   msi.lib d2d1.lib d3d11.lib dxgi.lib dcomp.lib dwrite.lib dwmapi.lib windowscodecs.lib ^
   ole32.lib shell32.lib shlwapi.lib user32.lib gdi32.lib ^
   advapi32.lib crypt32.lib uuid.lib

if errorlevel 1 (
    echo ERROR: Failed to build msisui.dll
    exit /b 1
)

rem ----------------------------------------
rem Copy DLL into compiler folder
rem ----------------------------------------
echo.
echo Copying msisui.dll to compiler folder...

copy /y "%OUT%" "%~dp0msisui.dll" >nul

if errorlevel 1 (
    echo ERROR: Failed to copy msisui.dll
    exit /b 1
)

rem ----------------------------------------
rem Cleanup
rem ----------------------------------------
del /q "%UI_DIR%\*.obj" 2>nul
del /q *.obj 2>nul

echo.
echo ========================================
echo          BUILD SUCCESSFUL
echo ========================================
echo.
echo Output files:
echo   %~dp0msisc.exe
echo   %~dp0msisui.dll
echo.

endlocal
exit /b 0