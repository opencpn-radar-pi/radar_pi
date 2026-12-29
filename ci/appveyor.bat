:: Build script for appveyor, https://www.appveyor.com
:: PLATFORM=x64 builds the 64-bit plugin (msvc-64) against wxWidgets 3.4,
:: anything else the 32-bit one (msvc-wx32) against wxWidgets 3.2.

@echo off
setlocal enabledelayedexpansion

set "SCRIPTDIR=%~dp0"
set "GIT_HOME=C:\Program Files\Git"

:: %CONFIGURATION% comes from appveyor.yml, set a default if invoked elsewise.
if "%CONFIGURATION%" == "" set "CONFIGURATION=RelWithDebInfo"

if /I "%PLATFORM%" == "x64" (
  set "CMAKE_PLATFORM=x64"
  set "TARGET_TUPLE=msvc-64;10;x86_64"
  set "VSDEVCMD_ARCH=-arch=amd64"
) else (
  set "CMAKE_PLATFORM=Win32"
  set "TARGET_TUPLE=msvc-wx32;10;x86_64"
  set "VSDEVCMD_ARCH="
)

call %SCRIPTDIR%..\buildwin\win_deps.bat %CMAKE_PLATFORM%
if errorlevel 1 exit /b 1
echo USING wxWidgets_LIB_DIR: !wxWidgets_LIB_DIR!
echo USING wxWidgets_ROOT_DIR: !wxWidgets_ROOT_DIR!

if not defined VCINSTALLDIR (
  for /f "tokens=* USEBACKQ" %%p in (
    `"%programfiles(x86)%\Microsoft Visual Studio\Installer\vswhere" ^
    -latest -property installationPath`
  ) do call "%%p\Common7\Tools\vsDevCmd.bat" !VSDEVCMD_ARCH!
)

if exist build (rmdir /s /q build)
mkdir build && cd build

cmake -A !CMAKE_PLATFORM! -G "Visual Studio 17 2022" ^
    -DCMAKE_GENERATOR_PLATFORM=!CMAKE_PLATFORM! ^
    -DCMAKE_BUILD_TYPE=%CONFIGURATION% ^
    -DwxWidgets_LIB_DIR=!wxWidgets_LIB_DIR! ^
    -DwxWidgets_ROOT_DIR=!wxWidgets_ROOT_DIR! ^
    "-DOCPN_TARGET_TUPLE=!TARGET_TUPLE!" ^
    ..
cmake --build . --target tarball --config %CONFIGURATION%

:: Display dependencies debug info
echo import glob; import subprocess > ldd.py
echo lib = glob.glob("app/*/plugins/*.dll")[0] >> ldd.py
echo subprocess.call(['dumpbin', '/dependents', lib], shell=True) >> ldd.py
python ldd.py

echo Uploading artifact
call upload.bat
if errorlevel 1 (
  echo Upload to cloudsmith failed
  exit /b 1
)

echo Pushing updates to catalog
python %SCRIPTDIR%..\ci\git-push
if errorlevel 1 (
  echo Push to catalog failed
  exit /b 1
)
cd ..
