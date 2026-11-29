@echo off
rem ============================================================
rem fcc_pdf_plugin build script
rem Usage: build.bat [fcc-plugins-dir]  (default D:\work\fcc\build\Release\plugins)
rem Output: <plugins-dir>\fcc_pdf_plugin.dll + pdfium.dll
rem ============================================================
setlocal
set FCC_PLUGINS_DIR=%~1
if "%FCC_PLUGINS_DIR%"=="" set FCC_PLUGINS_DIR=D:\work\fcc\build\Release\plugins

if not exist 3rd\pdfium\include\fpdfview.h (
    echo [!] PDFium not ready, run 3rd\fetch_pdfium.bat first
    exit /b 1
)

cmake -S . -B build -DFCC_PLUGINS_DIR="%FCC_PLUGINS_DIR%"
if errorlevel 1 exit /b 1

cmake --build build --config Release
if errorlevel 1 exit /b 1

echo.
echo build OK: %FCC_PLUGINS_DIR%\fcc_pdf_plugin.dll
endlocal
