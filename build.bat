@echo off
rem ============================================================
rem fcc_pdf_plugin build script
rem Usage: build.bat    (no arguments)
rem Output: build\plugins\fcc_pdf_plugin.dll + pdfium.dll + LICENSE-pdfium.txt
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

cmake -S . -B build
if errorlevel 1 exit /b 1

cmake --build build --config Release
if errorlevel 1 exit /b 1

echo.
echo build OK: build\plugins\fcc_pdf_plugin.dll
echo test: run fcc, Settings - Extensions - [Add Local Extension], pick build\plugins, restart fcc
endlocal
