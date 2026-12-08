@echo off
setlocal
cd /d "%~dp0"
set "HERE=%~dp0"
echo === Depth Capture for OBS: build ===

if not exist "data\depth_hook.dll" (
    echo.
    echo [!] Copy the NEW depth_hook.dll into this folder's "data" subfolder first:
    echo     %~dp0data\
    echo     ^(rebuild depth_recorder first so the hook has OBS support^)
    goto end
)

if not exist "cmake\common\bootstrap.cmake" (
    echo Getting the OBS plugin template build scripts...
    if exist _template rmdir /s /q _template
    git clone --depth 1 https://github.com/obsproject/obs-plugintemplate _template || goto fail
    xcopy /E /I /Y /Q _template\cmake cmake >nul || goto fail
    rmdir /s /q _template
)

where cmake >nul 2>nul
if errorlevel 1 call :vsenv
cd /d "%HERE%"
where cmake >nul 2>nul
if errorlevel 1 (
    echo [!] Could not find CMake. Run this from "x64 Native Tools Command Prompt for VS 2022" instead.
    goto end
)

echo Configuring (first time downloads OBS sources, takes a while)...
cmake -S . -B build_x64 -G "Visual Studio 17 2022" -A x64 || goto fail
echo Building...
cmake --build build_x64 --config RelWithDebInfo || goto fail

set "DLL=build_x64\RelWithDebInfo\obs-depth-capture.dll"
if not exist "%DLL%" (
    echo Could not find %DLL%
    goto fail
)

set "DEST=%ProgramData%\obs-studio\plugins\obs-depth-capture"
echo Installing to %DEST% ...
mkdir "%DEST%\bin\64bit" 2>nul
mkdir "%DEST%\data" 2>nul
copy /Y "%DLL%" "%DEST%\bin\64bit\" >nul || goto needadmin
copy /Y "data\depth_hook.dll" "%DEST%\data\" >nul || goto needadmin

echo.
echo Done. Restart OBS, then add a "Depth Capture" source.
goto end

:vsenv
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" exit /b 1
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR exit /b 1
echo Setting up Visual Studio tools from %VSDIR% ...
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
exit /b 0

:needadmin
echo.
echo [!] Couldn't write to %DEST%.
echo     Close OBS and run this file again with right-click ^> Run as administrator.
goto end

:fail
echo.
echo [!] Build failed. Scroll up for the first error and send it to Claude.

:end
echo.
pause
