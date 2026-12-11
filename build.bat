@echo off
rem Builds JC3Reflex2.asi (x64). Needs Visual Studio (Build Tools) with C++, and Git.
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
call "%~dp0scripts\fetch-deps.bat" || exit /b 1
set "D=%~dp0deps"
set "IM=%D%\imgui"
if not exist "%~dp0build\obj" mkdir "%~dp0build\obj"
cd /d "%~dp0build"
cl /nologo /O2 /MD /EHsc /std:c++20 /LD /W3 /w14456 /w14457 /w14458 /w14459 /DUNICODE /D_UNICODE /DNDEBUG /Fo"obj\\" ^
  /I"%~dp0src" /I"%D%\minhook\include" /I"%IM%" /I"%IM%\backends" /I"%D%\nvapi" /I"%D%\Streamline\external\ngx-sdk\include" ^
  "%~dp0src\jc3reflex2.cpp" ^
  "%IM%\imgui.cpp" "%IM%\imgui_draw.cpp" "%IM%\imgui_tables.cpp" "%IM%\imgui_widgets.cpp" "%IM%\backends\imgui_impl_dx11.cpp" ^
  "%D%\minhook\src\buffer.c" "%D%\minhook\src\hook.c" "%D%\minhook\src\trampoline.c" "%D%\minhook\src\hde\hde64.c" ^
  /Fe:JC3Reflex2.asi /link d3d11.lib dxgi.lib dxguid.lib d3dcompiler.lib user32.lib advapi32.lib ^
  "%D%\nvapi\amd64\nvapi64.lib" "%D%\Streamline\external\ngx-sdk\lib\Windows_x86_64\nvsdk_ngx_d.lib" || exit /b 1
if not exist "%~dp0build\obj_addon" mkdir "%~dp0build\obj_addon"
cl /nologo /O2 /MD /EHsc /std:c++20 /LD /W3 /w14456 /w14457 /w14458 /w14459 /DUNICODE /D_UNICODE /DNDEBUG /DJC3_RESHADE /Fo"obj_addon\\" ^
  /I"%~dp0src" /I"%D%\reshade\include" /I"%D%\minhook\include" /I"%IM%" /I"%IM%\backends" /I"%D%\nvapi" /I"%D%\Streamline\external\ngx-sdk\include" ^
  "%~dp0src\addon.cpp" "%~dp0src\jc3reflex2.cpp" ^
  "%IM%\imgui.cpp" "%IM%\imgui_draw.cpp" "%IM%\imgui_tables.cpp" "%IM%\imgui_widgets.cpp" "%IM%\backends\imgui_impl_dx11.cpp" ^
  "%D%\minhook\src\buffer.c" "%D%\minhook\src\hook.c" "%D%\minhook\src\trampoline.c" "%D%\minhook\src\hde\hde64.c" ^
  /Fe:JC3Reflex2.addon64 /link d3d11.lib dxgi.lib dxguid.lib d3dcompiler.lib user32.lib advapi32.lib ^
  "%D%\nvapi\amd64\nvapi64.lib" "%D%\Streamline\external\ngx-sdk\lib\Windows_x86_64\nvsdk_ngx_d.lib" || exit /b 1
echo BUILD OK
