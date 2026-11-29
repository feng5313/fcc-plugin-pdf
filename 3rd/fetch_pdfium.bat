@echo off
rem ============================================================
rem Fetch prebuilt PDFium (bblanchon/pdfium-binaries, chromium/8179)
rem Output: 3rd\pdfium\{include,lib,bin,LICENSE,...}
rem Falls back to local SOCKS proxy 127.0.0.1:10808 if direct fails
rem ============================================================
setlocal
set URL=https://github.com/bblanchon/pdfium-binaries/releases/download/chromium/8179/pdfium-win-x64.tgz
set TGZ=%~dp0pdfium-win-x64.tgz
set OUT=%~dp0pdfium

curl -L --connect-timeout 30 --retry 3 -o "%TGZ%" "%URL%" 2>nul
if not exist "%TGZ%" goto proxy
tar -tf "%TGZ%" >nul 2>&1
if errorlevel 1 goto proxy
goto extract

:proxy
echo [i] direct download failed, trying SOCKS proxy 127.0.0.1:10808 ...
curl -L --proxy socks5h://127.0.0.1:10808 --connect-timeout 30 --retry 5 -o "%TGZ%" "%URL%"
if errorlevel 1 exit /b 1

:extract
tar -tf "%TGZ%" >nul 2>&1
if errorlevel 1 (
    echo [!] downloaded archive is corrupt, retry
    exit /b 1
)
if exist "%OUT%" rmdir /s /q "%OUT%"
mkdir "%OUT%"
tar -xzf "%TGZ%" -C "%OUT%"
del /f "%TGZ%" 2>nul
echo [OK] PDFium ready at: %OUT%
endlocal
