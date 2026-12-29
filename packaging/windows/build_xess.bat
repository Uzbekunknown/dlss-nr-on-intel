@echo off
rem build_xess.bat - the XeSS proxy (libxess.dll), the FSR 3.1 proxy (amd_fidelityfx_dx12.dll), their
rem panel's probe, OptiScaler v10's plugin (dlss-nr.asi), and their tests, with MSVC.
rem   packaging\windows\build_xess.bat [out-dir]       default: work\xess
setlocal
set "HERE=%~dp0"
set "REPO=%HERE%..\..\"
set "DX12=%REPO%src\dx12\"
set "LAYER=%REPO%src\layer\"
set "IPC=%REPO%src\ipc\"
set "OVERLAY=%REPO%src\overlay\"
set "TESTS=%REPO%tests\dx12\"
set "IMGUI=%REPO%third_party\imgui\"
set "OPTI=%REPO%third_party\optiscaler\"
set "OUT=%~1"
if "%OUT%"=="" set "OUT=%REPO%work\xess"
if not exist "%OUT%" mkdir "%OUT%"
rem The same search as packaging\windows\build_win.bat, outside any ( ) block for the same reasons.
where cl >nul 2>nul
if not errorlevel 1 goto :have_msvc
set "VSROOT="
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
rem The panel's menu state is src\overlay\nr_menu.c, which declares Vulkan types and links
rem no Vulkan: the SDK's headers are all it needs, as in packaging\windows\build_win.bat.
if not defined VULKAN_SDK (
  echo ERROR: VULKAN_SDK is not set; the panel's nr_menu.c needs the Vulkan SDK's headers.
  exit /b 1
)
rem cs_5_1 carries the root signature written in the shader, so the C side needs no
rem serialiser; fxc is on PATH once vcvars has run.
for %%P in (clear claim track match reduce apply encode motion compose capture depth carrier lay shrink spread shrink_texture spread_texture harvest_async track_async spread_async spread_async_texture) do (
  call :pass %%P
  if errorlevel 1 exit /b 1
)
rem The panel's two passes, each vertex shader with its pass's root signature (nr_menu_ui_d3d12.hlsl).
for %%P in (ui_vs ui_ps over_vs over_ps) do call :panel_pass %%P
if errorlevel 1 exit /b 1
ml64 /nologo /c /Fo"%OUT%\nr_xess_thunks.obj" "%DX12%nr_xess_thunks.asm" >nul
if errorlevel 1 ( echo ERROR: nr_xess_thunks.asm failed & exit /b 1 )
rem The command-list cut is C++, after DLSSNR-AMD's; the rest is C and calls it through nr_xess_split.h.
cl /nologo /O2 /W4 /std:c++17 /EHsc /c /Fo:"%OUT%\nr_xess_split.obj" "%DX12%nr_xess_split.cpp"
if errorlevel 1 ( echo ERROR: nr_xess_split.cpp failed & exit /b 1 )
rem The panel (nr_xess_panel.cpp): DXGI's Present hooked, the Vulkan layer's panel logic and ImGui
rem panel drawn by a Direct3D 12 renderer. The overlay's sources build with the layer's own flags, as
rem CMakeLists.txt builds them for the layer; this tree's new C++ with /W4.
cl /nologo /O2 /TP /utf-8 /EHsc /DNDEBUG /D_WIN32 /DIMGUI_DEFINE_MATH_OPERATORS /I"%IMGUI%." /I"%OVERLAY%." /I"%LAYER%." /I"%IPC%." /Fo"%OUT%\\" /c "%IMGUI%imgui.cpp" "%IMGUI%imgui_draw.cpp" "%IMGUI%imgui_tables.cpp" "%IMGUI%imgui_widgets.cpp" "%OVERLAY%nr_menu_ui.cpp"
if errorlevel 1 ( echo ERROR: the panel's ImGui objects failed & exit /b 1 )
cl /nologo /O2 /W4 /std:c++17 /utf-8 /EHsc /DNDEBUG /D_WIN32 /DIMGUI_DEFINE_MATH_OPERATORS /I"%IMGUI%." /I"%OVERLAY%." /I"%LAYER%." /I"%IPC%." /I"%DX12%." /I"%OUT%" /Fo"%OUT%\\" /c "%OVERLAY%nr_menu_ui_d3d12.cpp" "%DX12%nr_xess_panel.cpp"
if errorlevel 1 ( echo ERROR: the panel's Direct3D 12 objects failed & exit /b 1 )
cl /nologo /O2 /TC /utf-8 /we4013 /D_WIN32 /I"%VULKAN_SDK%\Include" /I"%OVERLAY%." /I"%LAYER%." /I"%IPC%." /Fo"%OUT%\\" /c "%OVERLAY%nr_panel.c" "%OVERLAY%nr_menu.c" "%OVERLAY%nr_menu_font.c" "%OVERLAY%nr_menu_strings.c" "%OVERLAY%nr_menu_strings_lookup.c" "%OVERLAY%nr_menu_bridge.c" "%LAYER%nr_file.c" "%LAYER%nr_focus.c" "%OVERLAY%nr_raw_mouse.c" "%OVERLAY%nr_input_guard.c" "%OVERLAY%nr_menu_floor.c"
if errorlevel 1 ( echo ERROR: the panel's C objects failed & exit /b 1 )
set PANEL=
for %%O in (nr_xess_panel nr_menu_ui_d3d12 nr_menu_ui imgui imgui_draw imgui_tables imgui_widgets nr_panel nr_menu nr_menu_font nr_menu_strings nr_menu_strings_lookup nr_menu_bridge nr_file nr_focus nr_raw_mouse nr_input_guard nr_menu_floor) do call :panel_object %%O
cl /nologo /O2 /W4 /std:c11 /TC /I"%OUT%" /I"%DX12%." /I"%IPC%." /I"%OVERLAY%." /I"%LAYER%." /Fo:"%OUT%\nr_xess.obj" /Fe:"%OUT%\libxess.dll" /LD "%DX12%nr_xess.c" /link /DEF:"%DX12%nr_xess.def" "%OUT%\nr_xess_thunks.obj" "%OUT%\nr_xess_split.obj" %PANEL% d3d12.lib dxguid.lib user32.lib gdi32.lib
if errorlevel 1 ( echo ERROR: libxess.dll failed & exit /b 1 )
rem FSR 3.1's FidelityFX API in front of AMD's (nr_ffx.c, which builds nr_xess.c into it): the same
rem cut, passes and panel in a DLL of FidelityFX's five exports, and OptiScaler's OptiPluginInit for
rem its custom upscalers; a release carries it as nr_ffx.dll.
cl /nologo /O2 /W4 /std:c11 /TC /I"%OUT%" /I"%DX12%." /I"%IPC%." /I"%OVERLAY%." /I"%LAYER%." /Fo:"%OUT%\nr_ffx.obj" /Fe:"%OUT%\amd_fidelityfx_dx12.dll" /LD "%DX12%nr_ffx.c" /link /DEF:"%DX12%nr_ffx.def" "%OUT%\nr_xess_split.obj" %PANEL% d3d12.lib dxguid.lib user32.lib gdi32.lib
if errorlevel 1 ( echo ERROR: amd_fidelityfx_dx12.dll failed & exit /b 1 )
rem NR as a plugin of OptiScaler v10's (nr_opti.c, which builds nr_ffx.c into it): the same cut and
rem passes, with the panel's settings code behind a tab of OptiScaler's menu and no panel of its own.
set SETTINGS=
for %%O in (nr_menu_bridge nr_menu nr_menu_font nr_menu_strings nr_menu_strings_lookup nr_file) do call :settings_object %%O
cl /nologo /O2 /W4 /std:c11 /TC /I"%OUT%" /I"%DX12%." /I"%IPC%." /I"%OVERLAY%." /I"%LAYER%." /I"%OPTI%." /Fo:"%OUT%\nr_opti.obj" /Fe:"%OUT%\dlss-nr.asi" /LD "%DX12%nr_opti.c" /link "%OUT%\nr_xess_split.obj" %SETTINGS% d3d12.lib dxguid.lib user32.lib gdi32.lib
if errorlevel 1 ( echo ERROR: dlss-nr.asi failed & exit /b 1 )
rem The probe that finds DXGI's Present in a process of its own; a release carries it beside nr_xess.dll.
cl /nologo /O2 /W4 /std:c11 /TC /Fo:"%OUT%\nr_present_probe.obj" /Fe:"%OUT%\nr_present_probe.exe" "%DX12%nr_present_probe.c" /link d3d12.lib dxgi.lib dxguid.lib user32.lib
if errorlevel 1 ( echo ERROR: nr_present_probe.exe failed & exit /b 1 )
rem A stand-in for a custom upscaler of OptiScaler v10's, which test_nr_xess puts behind the
rem amd_fidelityfx_dx12.dll above in a custom upscaler's folder, as OptiScaler would find them.
cl /nologo /O2 /W4 /std:c11 /TC /I"%TESTS%." /Fo:"%OUT%\test_ffx_original.obj" /Fe:"%OUT%\test_ffx_original.dll" /LD "%TESTS%test_ffx_original.c"
if errorlevel 1 ( echo ERROR: test_ffx_original.dll failed & exit /b 1 )
rem ... and one for OptiScaler's libxess.dll, which test_nr_opti hands the plugin.
cl /nologo /O2 /W4 /std:c11 /TC /I"%TESTS%." /Fo:"%OUT%\test_xess_original.obj" /Fe:"%OUT%\test_xess_original.dll" /LD "%TESTS%test_xess_original.c"
if errorlevel 1 ( echo ERROR: test_xess_original.dll failed & exit /b 1 )
cl /nologo /O2 /W4 /std:c11 /TC /I"%OUT%" /I"%DX12%." /I"%IPC%." /I"%OVERLAY%." /I"%LAYER%." /I"%TESTS%." /Fo:"%OUT%\test_nr_xess.obj" /Fe:"%OUT%\test_nr_xess.exe" "%TESTS%test_nr_xess.c" /link "%OUT%\nr_xess_split.obj" d3d12.lib dxguid.lib
if errorlevel 1 ( echo ERROR: test_nr_xess.exe failed & exit /b 1 )
rem OptiScaler's part, played to dlss-nr.asi, with the two stand-ins for its upscalers.
cl /nologo /O2 /W4 /std:c11 /TC /I"%OPTI%." /I"%TESTS%." /Fo:"%OUT%\test_nr_opti.obj" /Fe:"%OUT%\test_nr_opti.exe" "%TESTS%test_nr_opti.c" /link d3d12.lib dxguid.lib
if errorlevel 1 ( echo ERROR: test_nr_opti.exe failed & exit /b 1 )
cl /nologo /O2 /W4 /std:c11 /TC /I"%OUT%" /I"%DX12%." /I"%IPC%." /I"%OVERLAY%." /I"%LAYER%." /Fo:"%OUT%\replay_nr_xess.obj" /Fe:"%OUT%\replay_nr_xess.exe" "%TESTS%replay_nr_xess.c" /link "%OUT%\nr_xess_split.obj" d3d12.lib dxguid.lib
if errorlevel 1 ( echo ERROR: replay_nr_xess.exe failed & exit /b 1 )
rem A prototype, offline: the deferred private-XeSS scheme on a recording (not in a release).
cl /nologo /O2 /W4 /std:c11 /TC /I"%OUT%" /I"%DX12%." /I"%IPC%." /I"%OVERLAY%." /I"%LAYER%." /Fo:"%OUT%\proto_deferred_xess.obj" /Fe:"%OUT%\proto_deferred_xess.exe" "%TESTS%proto_deferred_xess.c" /link "%OUT%\nr_xess_split.obj" d3d12.lib dxguid.lib
if errorlevel 1 ( echo ERROR: proto_deferred_xess.exe failed & exit /b 1 )
rem The panel over a swap chain of the test's own, through the probe and the hook, read back.
cl /nologo /O2 /W4 /std:c11 /TC /I"%DX12%." /I"%OVERLAY%." /I"%LAYER%." /Fo:"%OUT%\test_xess_panel.obj" /Fe:"%OUT%\test_xess_panel.exe" "%TESTS%test_xess_panel.c" /link "%OUT%\nr_xess_split.obj" %PANEL% d3d12.lib dxgi.lib dxguid.lib user32.lib gdi32.lib
if errorlevel 1 ( echo ERROR: test_xess_panel.exe failed & exit /b 1 )
echo built %OUT%\libxess.dll, amd_fidelityfx_dx12.dll, dlss-nr.asi, nr_present_probe.exe, test_ffx_original.dll, test_xess_original.dll, test_nr_xess.exe, test_nr_opti.exe, replay_nr_xess.exe and test_xess_panel.exe
exit /b 0

rem One pass: nr_xess.hlsl with the pass's name defined, upper-cased, to nr_xess_<pass>.h.
:pass
set "NAME=%~1"
set "UPPER="
for %%U in (CLEAR CLAIM TRACK MATCH REDUCE APPLY ENCODE MOTION COMPOSE CAPTURE DEPTH CARRIER LAY SHRINK SPREAD SHRINK_TEXTURE SPREAD_TEXTURE HARVEST_ASYNC TRACK_ASYNC SPREAD_ASYNC SPREAD_ASYNC_TEXTURE) do if /i "%%U"=="%NAME%" set "UPPER=%%U"
if not defined UPPER ( echo ERROR: no define for the pass %NAME% & exit /b 1 )
fxc /nologo /T cs_5_1 /E main /O3 /D %UPPER% /Fh "%OUT%\nr_xess_%NAME%.h" /Vn nr_xess_%NAME% "%DX12%nr_xess.hlsl" >nul
if errorlevel 1 ( echo ERROR: nr_xess.hlsl's %UPPER% pass failed & exit /b 1 )
exit /b 0

rem One of the panel's objects onto the list both links take, each quoted.
:panel_object
set PANEL=%PANEL% "%OUT%\%~1.obj"
exit /b 0

rem ... and one of those the plugin takes.
:settings_object
set SETTINGS=%SETTINGS% "%OUT%\%~1.obj"
exit /b 0

rem One of the panel's shaders: nr_menu_ui_d3d12.hlsl with its name defined, upper-cased, to
rem nr_menu_ui_d3d12_<name>.h. The list is fixed, as for the passes above: a name missing from it
rem must stop the build rather than compile another shader under its name.
:panel_pass
set "NAME=%~1"
set "UPPER="
set "PROFILE="
for %%U in (UI_VS UI_PS OVER_VS OVER_PS) do if /i "%%U"=="%NAME%" set "UPPER=%%U"
if not defined UPPER ( echo ERROR: no define for the panel's shader %NAME% & exit /b 1 )
if /i "%NAME:~-2%"=="vs" set "PROFILE=vs_5_1"
if /i "%NAME:~-2%"=="ps" set "PROFILE=ps_5_1"
fxc /nologo /T %PROFILE% /E main /O3 /D %UPPER% /Fh "%OUT%\nr_menu_ui_d3d12_%NAME%.h" /Vn nr_menu_ui_d3d12_%NAME% "%OVERLAY%nr_menu_ui_d3d12.hlsl" >nul
if errorlevel 1 ( echo ERROR: nr_menu_ui_d3d12.hlsl's %UPPER% failed & exit /b 1 )
exit /b 0
