@echo off
setlocal
pushd "%~dp0" || exit /b 1
set "PATH=%~dp0w64devkit\bin;%PATH%"
set "NAME=%~n0"
set "T=%~dp0temp"
set "GP=https://cdn.gpsoft.com.au"

if not exist "w64devkit\bin\g++.exe" (
    mkdir "%T%" 2>nul
    for /f "tokens=1,* delims=|" %%A in ('powershell -NoProfile -Command "$a = (Invoke-RestMethod 'https://api.github.com/repos/skeeto/w64devkit/releases/latest').assets | Where-Object name -Match '^w64devkit-x64-.*\.7z\.exe$' | Select-Object -First 1; if ($a) { $a.name + '|' + $a.browser_download_url }"') do (
        curl -fLsS -o "%T%\%%A" "%%B" && "%T%\%%A" -y -o"%~dp0"
    )
)

if not exist "headers\viewer plugins.h" (
    mkdir "%T%" 2>nul
    curl -fLsS -o "%T%\opus_sdk.zip" "%GP%/files/Misc/opus_sdk.zip" && powershell -NoProfile -Command "Expand-Archive -Force '%T%\opus_sdk.zip' '%T%\opus_sdk'; $h = Get-ChildItem '%T%\opus_sdk' -Recurse -Directory -Filter 'headers' | Select-Object -First 1; if ($h) { Copy-Item $h.FullName '%~dp0' -Recurse -Force }"
)

"%~dp0w64devkit\bin\g++.exe" -shared -O2 -s -static -std=c++20 -Iheaders -o "%NAME%.dll" "%NAME%.cpp" -lgdi32 -lshlwapi -lole32 -loleaut32 -luuid -Wl,--kill-at

set "E=%errorlevel%"
if exist "%T%" rmdir /s /q "%T%" 2>nul
if %E% neq 0 exit /b %E%

echo Built %~dp0%NAME%.dll