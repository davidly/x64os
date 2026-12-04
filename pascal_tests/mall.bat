@echo off
python "%~dp0..\tools\build-pascal-tests.py" --bits 64 %*
if errorlevel 1 exit /b %errorlevel%
python "%~dp0..\tools\build-pascal-tests.py" --bits 32 %*
exit /b %errorlevel%
