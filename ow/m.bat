@echo off
python "%~dp0..\tools\build-watcom-tests.py" --app %1
exit /b %errorlevel%
