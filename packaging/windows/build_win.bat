@echo off
setlocal
rem ===========================================================================
rem  build_win.bat  -  the Windows build: CMakeLists.txt with MSVC, into work\
rem
rem  CMakeLists.txt is the build, on Windows as on Linux: every source, flag, shader and
rem  fixture is listed there and nowhere else. This file finds MSVC and CMake and runs it
rem  twice:
rem    work\cmake-msvc    x64: libxmx.dll, nr_layer.dll, libnr_image.dll, libnr_alloc.dll,
rem                       nr_vulkan_proxy.dll, coopmat_probe.exe, the shaders, the fixtures,
rem                       NR-Setup.exe
rem    work\cmake-msvc32  x86, with NR_LAYER_ONLY: nr_layer32.dll and nr_vulkan_proxy32.dll, for
rem                       a 32-bit game, if the x86 tools are there
rem
rem  work\mlx-dlss is NOT built here and must NOT be deleted with the artifacts. It is the
rem  extracted MLX-DLSS runtime - `features.py`, `composition.py`, the weights - and
rem  src/ref/nr_frame.py imports it at run time. `rmdir /s work` as a "clean build" therefore
rem  breaks the daemon: it starts, cannot import the network's pure-numpy half, and the layer
rem  reports a daemon that never answers. A clean build is `rmdir /s work\cmake-msvc
rem  work\cmake-msvc32`.
rem
rem  Usage:  build_win.bat            build everything
rem          build_win.bat --layer    only the layers and the Vulkan proxies (what deploy needs)
rem          build_win.bat --shaders  only the shaders
rem ===========================================================================

set "TARGETS="
if /i "%~1"=="--layer"   set "TARGETS=--target nr_layer nr_vulkan_proxy"
if /i "%~1"=="--shaders" set "TARGETS=--target shaders"

set "REPO=%~dp0..\.."
pushd "%REPO%" >nul 2>&1
set "REPO=%CD%"
popd
set "WORK=%REPO%\work"

if not defined VULKAN_SDK (
  echo ERROR: VULKAN_SDK is not set. Install the Vulkan SDK and reopen the prompt.
  exit /b 1
)
if not exist "%WORK%" mkdir "%WORK%"

rem ---- locate MSVC ----
rem Stays OUTSIDE any ( ) block: a variable set inside a block is not visible to a
rem test later in the same block, and redirection inside a block is not performed at
rem all. Both fail silently and leave cl missing.
set "VSROOT="
where cl >nul 2>nul
if not errorlevel 1 goto :have_msvc
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" "%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > "%TEMP%\nr_vsroot.txt" 2>nul
if exist "%TEMP%\nr_vsroot.txt" set /p VSROOT=< "%TEMP%\nr_vsroot.txt"
del /Q "%TEMP%\nr_vsroot.txt" >nul 2>&1
if not defined VSROOT (
  echo ERROR: no MSVC found. Run from a "x64 Native Tools Command Prompt for VS".
  exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul
:have_msvc

rem ---- locate CMake, and Ninja if there is one ----
rem Visual Studio's own CMake and Ninja are on the developer prompt's PATH when its "C++ CMake
rem tools for Windows" component is installed; a CMake of one's own on PATH does as well. NMake,
rem which every developer prompt has, stands in for Ninja, more slowly.
where cmake >nul 2>nul
if errorlevel 1 (
  echo ERROR: no CMake found. Install Visual Studio's "C++ CMake tools for Windows", or CMake 3.21
  echo or newer on PATH.
  exit /b 1
)
set "GENERATOR=NMake Makefiles"
where ninja >nul 2>nul
if not errorlevel 1 set "GENERATOR=Ninja"

rem ---- x64 ----
rem cl named outright: with MinGW's gcc on PATH too, CMake would otherwise take whichever it
rem finds first. The Python CTest runs the checks with is named outright too where NR_PYTHON
rem names it, the interpreter with NumPy that deploy.bat and the daemon take: the configure
rem stops without a Python, and CMake's own search looks only in the registry and on PATH,
rem where python.exe may be the Store's stub.
echo [1/2] x64: configuring and building (%GENERATOR%) ...
set "PYTHON_ARG="
if defined NR_PYTHON set PYTHON_ARG="-DPython3_EXECUTABLE=%NR_PYTHON%"
cmake -S "%REPO%" -B "%WORK%\cmake-msvc" -G "%GENERATOR%" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl %PYTHON_ARG% >nul
if errorlevel 1 ( echo ERROR: the x64 configure failed. With no Python 3 found, set NR_PYTHON. & exit /b 1 )
cmake --build "%WORK%\cmake-msvc" %TARGETS%
if errorlevel 1 ( echo ERROR: the x64 build failed & exit /b 1 )

rem ---- x86 ----
rem A 32-bit game - Dead or Alive 5, through DXVK's 32-bit d3d9.dll - loads a 32-bit layer;
rem the daemon it talks to stays 64-bit, on the same pipe. The x86 cross tools come with the
rem C++ workload; they run in a shell of their own so the x86 environment ends with them.
if /i "%~1"=="--shaders" goto :done
echo [2/2] x86: nr_layer32.dll and nr_vulkan_proxy32.dll ...
set "VCX86=%VCINSTALLDIR%Auxiliary\Build\vcvarsamd64_x86.bat"
rem No parenthesised block here. `%VCX86%` holds the Visual Studio path, and on a machine
rem where that path is "C:\Program Files (x86)\..." the value contains a `)`. cmd substitutes
rem the variable into the block before parsing it, so that bracket closed the `if` early and
rem the rest of the path was read as a command: "\Microsoft was unexpected at this time."
rem Two labels instead of a block.
if exist "%VCX86%" goto :have_x86
echo   skipped: no x86 tools
echo     %VCX86%
goto :done
:have_x86
cmd /c ""%VCX86%" >nul && cmake -S "%REPO%" -B "%WORK%\cmake-msvc32" -G "%GENERATOR%" -DCMAKE_BUILD_TYPE=Release -DNR_LAYER_ONLY=ON -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl >nul && cmake --build "%WORK%\cmake-msvc32""
if errorlevel 1 ( echo ERROR: the x86 build failed & exit /b 1 )

:done
echo.
echo Built into %WORK%
echo   nr_daemon.exe   the native x64 daemon for both game architectures
echo   nr_inproc.dll   the in-process x64 DX12 engine loaded by the DX12 proxies
echo   libxmx.dll      the runtime the daemon loads
echo   nr_layer.dll    the layer a 64-bit game loads
echo   nr_layer32.dll  the layer a 32-bit game loads, with a manifest whose library_arch is 32
echo   libnr_image.dll the host passes around the network
echo   libnr_alloc.dll the daemon's NumPy allocator
echo   *.spv           the compute shaders
echo   NR-Setup.exe    the Windows setup window
echo The checks: ctest --test-dir work\cmake-msvc, and tests\run_tests.py --only cpu,gpu.
echo.
echo Next: packaging\windows\deploy.bat --game ^<game dir^> installs the layer and points the
echo daemon at this checkout, so nothing has to be copied into the game folder.
endlocal
exit /b 0
