::
:: Install build dependencies. Requires a working choco installation,
:: see https://docs.chocolatey.org/en-us/choco/setup.
::
:: Initial run will do choco installs requiring administrative
:: privileges.
::
:: Argument: x64 installs the 64-bit wxWidgets 3.4 that 64-bit OpenCPN links;
:: anything else the 32-bit wxWidgets 3.2.
::

:: Install the pathman tool: https://github.com/therootcompany/pathman
:: Fix PATH so it can be used in this script.
:: The regular installation using webi is broken since long, the root
:: cause (pun intended) is broken https setup at https://rootprojects.org.
::
set localbin="%HomeDrive%%HomePath%\.local\bin"
set pathman_path="buildwin\pathman.exe"
if not "%APPVEYOR_BUILD_FOLDER%" == "" (
    set pathman_path="%APPVEYOR_BUILD_FOLDER%\%pathman_path%"
)
if not exist "%HomeDrive%%HomePath%\.local\bin\pathman.exe" (
    if not exist %localbin% mkdir %localbin%
    copy %pathman_path%  %localbin%
)
pathman list > nul 2>&1
if errorlevel 1 set PATH=%PATH%;%HomeDrive%\%HomePath%\.local\bin
pathman add %HomeDrive%%HomePath%\.local\bin >nul

:: Install choco cmake and add it's persistent user path element
::
set CMAKE_HOME=C:\Program Files\CMake
if not exist "%CMAKE_HOME%\bin\cmake.exe" choco install --no-progress -y cmake
pathman add "%CMAKE_HOME%\bin" > nul

:: Install choco poedit and add it's persistent user path element
::
set POEDIT_HOME=C:\Program Files (x86)\Poedit\Gettexttools
if not exist "%POEDIT_HOME%" (
    choco install --version 2.4.2 --no-progress -y poedit
)
pathman add "%POEDIT_HOME%\bin" > nul

:: Update required python stuff
::
python --version > nul 2>&1 && python -m ensurepip > nul 2>&1
if errorlevel 1 choco install --no-progress -y python
python --version
python -m ensurepip
python -m pip install --upgrade pip
python -m pip install -q setuptools wheel

:: cloudsmith-cli needs cryptography through PyJWT[crypto], ci\git-push imports
:: it directly. cryptography stopped shipping 32 bit Windows wheels in 49.0.0
:: and building it from source requires a Rust toolchain, so pin it below that
:: as long as this is a Win32 build.
python -m pip install -q cloudsmith-cli "cryptography<49"
if errorlevel 1 (
    echo Failed to install cloudsmith-cli / cryptography
    exit /b 1
)

:: Install pre-compiled wxWidgets and other DLL; add required paths.
::
set SCRIPTDIR=%~dp0
if /I "%~1" == "x64" (
  set "WX_VERSION=3.4.0"
  set "WX_DLL_ARCHIVE=wxMSW-3.4.0_vc14x_x64_ReleaseDLL.7z"
  set "WX_DEV_ARCHIVE=wxMSW-3.4.0_vc14x_x64_Dev.7z"
  set "WX_LIB_SUBDIR=vc14x_x64_dll"
  set "WXWIN=%SCRIPTDIR%..\cache\wxWidgets-x64"
) else (
  set "WX_VERSION=3.2.6"
  set "WX_DLL_ARCHIVE=wxMSW-3.2.6_vc14x_ReleaseDLL.7z"
  set "WX_DEV_ARCHIVE=wxMSW-3.2.6_vc14x_Dev.7z"
  set "WX_LIB_SUBDIR=vc14x_dll"
  set "WXWIN=%SCRIPTDIR%..\cache\wxWidgets"
)
set "WX_DL=https://github.com/wxWidgets/wxWidgets/releases/download/v%WX_VERSION%"
set wxWidgets_ROOT_DIR=%WXWIN%
set wxWidgets_LIB_DIR=%WXWIN%\lib\vc_dll
if not exist "%WXWIN%" (
  wget --version > nul 2>&1 || choco install --no-progress -y wget
  wget -q %WX_DL%/wxWidgets-%WX_VERSION%-headers.7z -O wxWidgetsHeaders.7z
  wget -q %WX_DL%/%WX_DLL_ARCHIVE% -O wxWidgetsDLL.7z
  wget -q %WX_DL%/%WX_DEV_ARCHIVE% -O wxWidgetsDev.7z
  7z i > nul 2>&1 || choco install -y 7zip
  7z x -aoa wxWidgetsHeaders.7z -o%WXWIN%
  7z x -aoa wxWidgetsDLL.7z -o%WXWIN%
  7z x -aoa wxWidgetsDev.7z -o%WXWIN%
  ren "%WXWIN%\lib\%WX_LIB_SUBDIR%" vc_dll
)
pathman add "%WXWIN%" > nul
pathman add "%wxWidgets_LIB_DIR%" > nul

if not exist %SCRIPTDIR%\..\cache ( mkdir %SCRIPTDIR%\..\cache )
set "CONFIG_FILE=%SCRIPTDIR%\..\cache\wx-config.bat"
echo set "wxWidgets_ROOT_DIR=%wxWidgets_ROOT_DIR%" > %CONFIG_FILE%
echo set "wxWidgets_LIB_DIR=%wxWidgets_LIB_DIR%" >> %CONFIG_FILE%


refreshenv
