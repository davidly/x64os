@echo off
setlocal
where py >nul 2>nul
if errorlevel 1 (
    python "%~dp0build-host.py" --windows-launcher x64os %*
) else (
    py -3 "%~dp0build-host.py" --windows-launcher x64os %*
)
exit /b %errorlevel%
