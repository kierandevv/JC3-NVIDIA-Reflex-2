@echo off
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
set "D=%~dp0..\deps"
if not exist "%~dp0..\build" mkdir "%~dp0..\build"
cd /d "%~dp0..\build"
cl /nologo /O2 /MD /EHsc /std:c++20 /DUNICODE /D_UNICODE /I"%D%\Streamline\external\ngx-sdk\include" "%~dp0replay.cpp" /Fe:replay.exe /link d3d11.lib dxgi.lib d3dcompiler.lib advapi32.lib user32.lib "%D%\Streamline\external\ngx-sdk\lib\Windows_x86_64\nvsdk_ngx_d.lib"

