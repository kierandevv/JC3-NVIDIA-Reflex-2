@echo off
rem Fetches the third-party pieces the build needs into deps\ (not kept in this repository):
rem   MinHook, Dear ImGui 1.90.4, NVAPI, ReShade 6.8.0 add-on headers, and the NGX SDK from NVIDIA's public Streamline repository (v2.12.0).
setlocal
set "DEPS=%~dp0..\deps"
where git >nul 2>nul || (echo Git was not found. Install Git for Windows. & exit /b 1)
if not exist "%DEPS%\minhook\include\MinHook.h" (
    git clone --quiet https://github.com/TsudaKageyu/minhook.git "%DEPS%\minhook" || exit /b 1
    git -C "%DEPS%\minhook" -c advice.detachedHead=false checkout --quiet 6c159f4e551edaff1bc00b4dd267fa53bfabca74 || exit /b 1
)
if not exist "%DEPS%\imgui\imgui.h" (
    git clone --quiet --depth 1 --branch v1.90.4 -c advice.detachedHead=false https://github.com/ocornut/imgui.git "%DEPS%\imgui" || exit /b 1
)
if not exist "%DEPS%\nvapi\nvapi.h" (
    git clone --quiet https://github.com/NVIDIA/nvapi.git "%DEPS%\nvapi" || exit /b 1
    git -C "%DEPS%\nvapi" -c advice.detachedHead=false checkout --quiet 51e5aae4bc40c3ccd3fb7d4dfd94256e7bfc496e || exit /b 1
)
if not exist "%DEPS%\reshade\include\reshade.hpp" (
    git clone --quiet --depth 1 --branch v6.8.0 --filter=blob:none --sparse -c advice.detachedHead=false -c core.longpaths=true https://github.com/crosire/reshade.git "%DEPS%\reshade" || exit /b 1
    git -C "%DEPS%\reshade" sparse-checkout set include || exit /b 1
)
set "NGX=%DEPS%\Streamline\external\ngx-sdk"
if not exist "%NGX%\include\nvsdk_ngx.h" (
    git lfs version >nul 2>nul || (echo Git LFS was not found. & exit /b 1)
    git clone --quiet --depth 1 --branch v2.12.0 --filter=blob:none --sparse -c advice.detachedHead=false https://github.com/NVIDIA-RTX/Streamline.git "%DEPS%\Streamline" || exit /b 1
    git -C "%DEPS%\Streamline" sparse-checkout set external/ngx-sdk || exit /b 1
)
exit /b 0
