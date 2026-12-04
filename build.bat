@echo off
rem ============================================================
rem fcc_pdf_plugin build script
rem Usage:
rem   build.bat            build ONLY the plugin dll (default, fast)
rem   build.bat test       build plugin + all standalone test exes
rem                        (configures with -DFCC_BUILD_TESTS=ON)
rem   build.bat <tgt> ...  build the named cmake target(s), tests ON
rem Output: build\plugins\fcc_pdf_plugin.dll + pdfium.dll + LICENSE-pdfium.txt
rem Release: after build OK, fresh dll is auto-copied to repo root
rem   fcc_pdf_plugin.dll (market download source; commit+push to publish, see README)
rem Version: auto-incremented every build (build\plugin_build_version.txt,
rem   major.minor.build, build 3-digit zero-padded; see CMakeLists.txt)
rem Test in fcc: Settings - Extensions tab - [Add Local Extension]
rem   button - select this repo's build\plugins directory, restart fcc
rem ============================================================
setlocal
cd /d %~dp0

if not exist 3rd\pdfium\include\fpdfview.h (
    echo [!] PDFium not ready, run 3rd\fetch_pdfium.bat first
    exit /b 1
)

set "MODE=%~1"

if "%MODE%"=="" goto :build_plugin
if /i "%MODE%"=="test" goto :build_all
if /i "%MODE%"=="all" goto :build_all

rem ---- 显式目标名: 先确保测试目标已生成, 再逐个构建 ----
cmake -S . -B build -U FCC_BUILD_TEST -DFCC_BUILD_TESTS=ON
if errorlevel 1 exit /b 1
for %%t in (%*) do (
    cmake --build build --config Release --target %%t
    if errorlevel 1 exit /b 1
)
goto :done

:build_plugin
rem ---- 默认只编译插件本体: 测试目标默认不生成, 免去每个测试 exe 重复编译同一批 src ----
cmake -S . -B build -U FCC_BUILD_TEST
if errorlevel 1 exit /b 1
cmake --build build --config Release --target fcc_pdf_plugin
if errorlevel 1 exit /b 1
goto :done

:build_all
cmake -S . -B build -U FCC_BUILD_TEST -DFCC_BUILD_TESTS=ON
if errorlevel 1 exit /b 1
cmake --build build --config Release --target fcc_pdf_plugin
if errorlevel 1 exit /b 1
cmake --build build --config Release
if errorlevel 1 exit /b 1
goto :done

:done
echo.
echo build OK: build\plugins\fcc_pdf_plugin.dll
echo test exes ^(if built^): build\Release\fcc_pdf_*_test.exe  ^| run temp\run_all_tests.cmd
echo test: run fcc, Settings - Extensions - [Add Local Extension], pick build\plugins, restart fcc

rem ---- release sync: publish slot is the repo-root dll (market download source) ----
if exist build\plugins\fcc_pdf_plugin.dll (
    copy /y build\plugins\fcc_pdf_plugin.dll fcc_pdf_plugin.dll
    if errorlevel 1 exit /b 1
    echo release dll synced to repo root -- commit+push to publish
) else (
    echo [!] build\plugins\fcc_pdf_plugin.dll not found, sync skipped
)
endlocal
exit /b 0
