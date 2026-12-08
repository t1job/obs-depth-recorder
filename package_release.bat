@echo off
setlocal
cd /d "%~dp0"
set "HERE=%~dp0"
set "VERSION=0.1.0"
set "PLUGIN=obs-depth-capture"
set "STAGE=release\%PLUGIN%"
set "ZIP=%PLUGIN%-%VERSION%-windows-x64.zip"

echo === Packaging %PLUGIN% %VERSION% ===

REM --- make sure the plugin DLL is built ---
set "DLL=build_x64\RelWithDebInfo\%PLUGIN%.dll"
if not exist "%DLL%" (
    echo Plugin not built yet. Building...
    where cmake >nul 2>nul || call :vsenv
    cd /d "%HERE%"
    cmake --build build_x64 --config RelWithDebInfo || goto fail
)
if not exist "data\depth_hook.dll" (
    echo [!] data\depth_hook.dll is missing. Build depth_recorder and copy the hook into data\ first.
    goto end
)

REM --- assemble the OBS plugin folder layout ---
if exist release rmdir /s /q release
mkdir "%STAGE%\bin\64bit"
mkdir "%STAGE%\data"
copy /Y "%DLL%" "%STAGE%\bin\64bit\" >nul || goto fail
copy /Y "data\depth_hook.dll" "%STAGE%\data\" >nul || goto fail
if exist LICENSE copy /Y "LICENSE" "%STAGE%\" >nul
if exist README.md copy /Y "README.md" "%STAGE%\" >nul

REM --- zip it ---
if exist "%ZIP%" del "%ZIP%"
powershell -NoProfile -Command "Compress-Archive -Path 'release\%PLUGIN%' -DestinationPath '%ZIP%' -Force" || goto fail

echo.
echo Done. Upload this to your GitHub release:
echo     %HERE%%ZIP%
echo.
echo Users extract it into:  C:\ProgramData\obs-studio\plugins\
goto end

:vsenv
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" exit /b 1
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR exit /b 1
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
exit /b 0

:fail
echo.
echo [!] Packaging failed. Scroll up for the first error.

:end
echo.
pause
